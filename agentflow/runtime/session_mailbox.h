// agentflow/runtime/session_mailbox.h
//
// Per-session bounded event queue built on standalone Asio 1.30.2:
//
//   SessionMailbox<T>: Thread-safe multi-producer bounded mailbox backed by
//   asio::experimental::concurrent_channel, supporting fast-path + wakeup
//   batch draining via ReceiveBatch(), bounded backpressure via AsyncSend(),
//   graceful Close-and-Drain EOF semantics, and per-operation CancelToken
//   isolation with zero message loss.
//
// For backward compatibility, this header also re-exports SessionPipeline
// (session_pipeline.h) and FanOutGather / GatherTuple
// (structured_concurrency.h). New callers should include the focused header
// directly.
#ifndef AGENTFLOW_RUNTIME_SESSION_MAILBOX_H_
#define AGENTFLOW_RUNTIME_SESSION_MAILBOX_H_

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/any_io_executor.hpp>
#include <asio/as_tuple.hpp>
#include <asio/awaitable.hpp>
#include <asio/bind_cancellation_slot.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/cancellation_state.hpp>
#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/error_code.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/post.hpp>
#include <asio/strand.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include "agentflow/core/cancel.h"

namespace agentflow::runtime {

struct SessionMailboxOptions {
  // Bounded buffer capacity (clamped to >= 1).
  std::size_t capacity = 256;
  // Default upper bound on items drained per ReceiveBatch() call (clamped >= 1)
  // to prevent a single hot session from starving peer sessions on the pool.
  std::size_t max_batch_size = 64;
};

namespace detail {

SessionMailboxOptions NormalizeMailboxOptions(
    SessionMailboxOptions options) noexcept;

std::size_t ResolveBatchLimit(std::size_t requested,
                              std::size_t default_limit) noexcept;

absl::Status MapChannelSendError(const asio::error_code& ec);

absl::Status MapChannelReceiveError(const asio::error_code& ec);

bool IsChannelClosedError(const asio::error_code& ec) noexcept;

// Serializes cancellation_signal::slot() installation and emit() on a
// dedicated strand so bridging CancelToken and coroutine cancellation_state
// is TSan-clean even when awaited on a raw multi-threaded io_context executor.
template <typename Result, typename OpFn, typename CancelledFn>
asio::awaitable<Result> RunCancellableOnStrand(CancelToken cancel, OpFn op,
                                               CancelledFn cancelled_result) {
  auto caller_exec = co_await asio::this_coro::executor;
  auto op_strand = asio::make_strand(caller_exec);
  co_return co_await asio::co_spawn(
      op_strand,
      [op_strand, cancel, op = std::move(op),
       cancelled_result = std::move(cancelled_result)]() mutable
          -> asio::awaitable<Result> {
        if (cancel.IsCancelled()) {
          co_return cancelled_result();
        }
        auto coro_cs = co_await asio::this_coro::cancellation_state;
        if (coro_cs.cancelled() != asio::cancellation_type::none) {
          co_return cancelled_result();
        }
        auto sig = std::make_shared<asio::cancellation_signal>();
        auto done = std::make_shared<std::atomic<bool>>(false);
        if (coro_cs.slot().is_connected()) {
          coro_cs.slot().assign(
              [op_strand, sig, done](asio::cancellation_type type) {
                if (done->load(std::memory_order_acquire)) return;
                asio::post(op_strand, [sig, done, type]() {
                  if (!done->load(std::memory_order_acquire)) {
                    sig->emit(type);
                  }
                });
              });
        }
        auto reg = cancel.OnCancelScoped([op_strand, sig, done]() {
          if (done->load(std::memory_order_acquire)) return;
          asio::post(op_strand, [sig, done]() {
            if (!done->load(std::memory_order_acquire)) {
              sig->emit(asio::cancellation_type::terminal);
            }
          });
        });
        Result result = co_await op(sig->slot());
        done->store(true, std::memory_order_release);
        if (coro_cs.slot().is_connected()) {
          coro_cs.slot().clear();
        }
        co_return result;
      },
      asio::use_awaitable);
}

}  // namespace detail

template <typename T>
class SessionMailbox {
 public:
  explicit SessionMailbox(asio::any_io_executor executor,
                          SessionMailboxOptions options = {})
      : options_(detail::NormalizeMailboxOptions(options)),
        channel_(std::move(executor), options_.capacity) {}

  SessionMailbox(const SessionMailbox&) = delete;
  SessionMailbox& operator=(const SessionMailbox&) = delete;
  SessionMailbox(SessionMailbox&&) = delete;
  SessionMailbox& operator=(SessionMailbox&&) = delete;

  // Non-blocking, thread-safe enqueue from any thread.
  // Returns OkStatus() on success, FailedPreconditionError if closed, or
  // ResourceExhaustedError if full.
  absl::Status TrySend(T item) {
    if (closed_.load(std::memory_order_acquire)) {
      return absl::FailedPreconditionError("session mailbox is closed");
    }
    if (channel_.try_send(asio::error_code{}, std::move(item))) {
      approx_size_.fetch_add(1, std::memory_order_relaxed);
      return absl::OkStatus();
    }
    if (closed_.load(std::memory_order_acquire) || !channel_.is_open()) {
      return absl::FailedPreconditionError("session mailbox is closed");
    }
    return absl::ResourceExhaustedError("session mailbox is full");
  }

  // Backpressure-aware async enqueue. Suspends when full until space opens,
  // mailbox is closed (FailedPreconditionError), or `cancel` fires
  // (CancelledError). Cancelling one send never closes or cancels peer ops,
  // and never misreports a completed enqueue as cancelled.
  asio::awaitable<absl::Status> AsyncSend(T item, CancelToken cancel = {}) {
    if (cancel.IsCancelled()) {
      co_return absl::CancelledError("mailbox send cancelled");
    }
    if (closed_.load(std::memory_order_acquire) || !channel_.is_open()) {
      co_return absl::FailedPreconditionError("session mailbox is closed");
    }

    asio::error_code ec;
    if (!cancel.IsCancellable()) {
      auto [send_ec] = co_await channel_.async_send(
          asio::error_code{}, std::move(item),
          asio::as_tuple(asio::use_awaitable));
      ec = send_ec;
    } else {
      ec = co_await detail::RunCancellableOnStrand<asio::error_code>(
          cancel,
          [this, item = std::move(item)](
              asio::cancellation_slot slot) mutable
              -> asio::awaitable<asio::error_code> {
            auto [send_ec] = co_await channel_.async_send(
                asio::error_code{}, std::move(item),
                asio::bind_cancellation_slot(
                    slot, asio::as_tuple(asio::use_awaitable)));
            co_return send_ec;
          },
          []() { return asio::error::operation_aborted; });
    }

    if (!ec) {
      approx_size_.fetch_add(1, std::memory_order_relaxed);
      co_return absl::OkStatus();
    }
    co_return detail::MapChannelSendError(ec);
  }

  // Synchronous non-blocking batch drain (up to `max_batch` or default limit).
  std::vector<T> TryReceiveBatch(std::size_t max_batch = 0) {
    const std::size_t limit =
        detail::ResolveBatchLimit(max_batch, options_.max_batch_size);
    std::vector<T> batch;
    DrainAvailable(batch, limit);
    return batch;
  }

  // Awaits at least one item, then drains all immediately available buffered
  // items up to `max_batch` (or options.max_batch_size when 0).
  //
  // Contract:
  //   - Non-empty vector: received batch in FIFO order (zero message loss).
  //   - Empty vector (ok() && empty()): clean EOF (closed and fully drained).
  //   - CancelledError: `cancel` triggered before an item was dequeued.
  asio::awaitable<absl::StatusOr<std::vector<T>>> ReceiveBatch(
      std::size_t max_batch = 0, CancelToken cancel = {}) {
    if (cancel.IsCancelled()) {
      co_return absl::CancelledError("mailbox receive cancelled");
    }

    const std::size_t limit =
        detail::ResolveBatchLimit(max_batch, options_.max_batch_size);
    std::vector<T> batch;
    DrainAvailable(batch, limit);
    if (!batch.empty()) {
      co_return batch;
    }

    if (closed_.load(std::memory_order_acquire)) {
      // Re-check buffer once after observing closed_ to ensure zero loss.
      DrainAvailable(batch, limit);
      co_return batch;
    }

    asio::error_code ec;
    std::optional<T> first_item;

    if (!cancel.IsCancellable()) {
      auto [recv_ec, value] =
          co_await channel_.async_receive(asio::as_tuple(asio::use_awaitable));
      ec = recv_ec;
      if (!ec) {
        first_item.emplace(std::move(value));
      }
    } else {
      using RecvResult = std::pair<asio::error_code, std::optional<T>>;
      auto [recv_ec, value] =
          co_await detail::RunCancellableOnStrand<RecvResult>(
              cancel,
              [this](asio::cancellation_slot slot)
                  -> asio::awaitable<RecvResult> {
                auto [inner_ec, val] = co_await channel_.async_receive(
                    asio::bind_cancellation_slot(
                        slot, asio::as_tuple(asio::use_awaitable)));
                if (inner_ec) {
                  co_return RecvResult{inner_ec, std::nullopt};
                }
                co_return RecvResult{inner_ec,
                                     std::optional<T>(std::move(val))};
              },
              []() {
                return RecvResult{asio::error::operation_aborted, std::nullopt};
              });
      ec = recv_ec;
      first_item = std::move(value);
    }

    if (ec) {
      if (detail::IsChannelClosedError(ec)) {
        // Return empty vector to signal clean EOF.
        co_return batch;
      }
      co_return detail::MapChannelReceiveError(ec);
    }

    approx_size_.fetch_sub(1, std::memory_order_relaxed);
    batch.push_back(std::move(*first_item));
    if (batch.size() < limit) {
      DrainAvailable(batch, limit);
    }
    co_return batch;
  }

  // Graceful idempotent close: buffered items remain readable by ReceiveBatch
  // until drained, after which ReceiveBatch returns an empty batch (EOF).
  void Close() {
    if (!closed_.exchange(true, std::memory_order_acq_rel)) {
      channel_.close();
    }
  }

  [[nodiscard]] bool IsClosed() const noexcept {
    return closed_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::size_t Capacity() const noexcept {
    return options_.capacity;
  }

  [[nodiscard]] std::size_t DefaultMaxBatchSize() const noexcept {
    return options_.max_batch_size;
  }

  [[nodiscard]] std::size_t ApproxSize() const noexcept {
    const std::ptrdiff_t val = approx_size_.load(std::memory_order_relaxed);
    return val > 0 ? static_cast<std::size_t>(val) : 0u;
  }

 private:
  void DrainAvailable(std::vector<T>& out, std::size_t limit) {
    while (out.size() < limit) {
      bool got_item = channel_.try_receive(
          [&](asio::error_code ec, T value) {
            if (!ec) {
              out.push_back(std::move(value));
              approx_size_.fetch_sub(1, std::memory_order_relaxed);
            }
          });
      if (!got_item) break;
    }
  }

  SessionMailboxOptions options_;
  asio::experimental::concurrent_channel<void(asio::error_code, T)> channel_;
  std::atomic<bool> closed_{false};
  std::atomic<std::ptrdiff_t> approx_size_{0};
};

}  // namespace agentflow::runtime

// Backward-compatibility re-exports for callers including session_mailbox.h.
#include "agentflow/runtime/session_pipeline.h"
#include "agentflow/runtime/structured_concurrency.h"

#endif  // AGENTFLOW_RUNTIME_SESSION_MAILBOX_H_
