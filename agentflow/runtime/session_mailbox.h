// agentflow/runtime/session_mailbox.h
//
// Per-session bounded event queue IO pipeline built on standalone Asio 1.30.2:
//
//   1. SessionMailbox<T>: Thread-safe multi-producer bounded mailbox backed by
//      asio::experimental::concurrent_channel, supporting fast-path + wakeup
//      batch draining via ReceiveBatch(), bounded backpressure via AsyncSend(),
//      graceful Close-and-Drain EOF semantics, and per-operation CancelToken
//      isolation with zero message loss.
//   2. SessionPipeline<InEvent, OutFrame>: Inbound + outbound bounded channel
//      pair bound to a session's ActorStrand, decoupling upstream event ingest
//      from downstream client batch flushing with end-to-end backpressure.
//   3. FanOutGather / GatherTuple: Structured-concurrency helpers that dispatch
//      multiple read-only async IO operations concurrently on the caller's
//      ActorStrand and gather results in input order with 0 std::mutex.
#ifndef AGENTFLOW_RUNTIME_SESSION_MAILBOX_H_
#define AGENTFLOW_RUNTIME_SESSION_MAILBOX_H_

#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <type_traits>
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
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/error_code.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/runtime/actor_scheduler.h"

namespace agentflow::runtime {

struct SessionMailboxOptions {
  // Bounded buffer capacity (clamped to >= 1).
  std::size_t capacity = 256;
  // Default upper bound on items drained per ReceiveBatch() call (clamped >= 1)
  // to prevent a single hot session from starving peer sessions on the pool.
  std::size_t max_batch_size = 64;
};

struct SessionPipelineOptions {
  SessionMailboxOptions inbound;
  SessionMailboxOptions outbound;
};

struct FanOutOptions {
  // Maximum concurrent in-flight child tasks. 0 = launch all tasks concurrently.
  std::size_t max_concurrency = 0;
  // Overall deadline budget. 0ms = no timeout. On expiry, unfinished tasks
  // receive cancellation and report absl::DeadlineExceededError.
  std::chrono::milliseconds timeout{0};
  // false (default, Fail-Open): per-task failure does not cancel siblings.
  // true: first non-OK task cancels all remaining unfinished sibling tasks.
  bool fail_fast = false;
};

namespace detail {

SessionMailboxOptions NormalizeMailboxOptions(
    SessionMailboxOptions options) noexcept;

std::size_t ResolveBatchLimit(std::size_t requested,
                              std::size_t default_limit) noexcept;

absl::Status MapChannelSendError(const asio::error_code& ec);

absl::Status MapChannelReceiveError(const asio::error_code& ec);

bool IsChannelClosedError(const asio::error_code& ec) noexcept;

// Event-driven (non-polling) wait for CancelToken using a 1-slot
// concurrent_channel and RAII CancelRegistration (zero callback accumulation).
inline asio::awaitable<void> WaitForCancelSignal(CancelToken cancel) {
  if (cancel.IsCancelled()) co_return;
  auto exec = co_await asio::this_coro::executor;
  auto ch = std::make_shared<
      asio::experimental::concurrent_channel<void(asio::error_code)>>(exec, 1);
  auto reg = cancel.OnCancelScoped(
      [w = std::weak_ptr<
           asio::experimental::concurrent_channel<void(asio::error_code)>>(
           ch)]() {
        if (auto c = w.lock()) {
          c->try_send(asio::error_code{});
        }
      });
  co_await ch->async_receive(asio::as_tuple(asio::use_awaitable));
  co_return;
}

template <typename Awaitable>
struct AwaitableValueType;

template <typename T>
struct AwaitableValueType<asio::awaitable<T>> {
  using type = T;
};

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
      // Serialize cancellation_signal::slot() installation and emit() on a
      // dedicated strand so AsyncSend is TSan-clean even when awaited on a
      // raw multi-threaded io_context executor.
      auto caller_exec = co_await asio::this_coro::executor;
      auto op_strand = asio::make_strand(caller_exec);
      ec = co_await asio::co_spawn(
          op_strand,
          [this, op_strand, item = std::move(item), cancel]() mutable
              -> asio::awaitable<asio::error_code> {
            if (cancel.IsCancelled()) {
              co_return asio::error::operation_aborted;
            }
            auto coro_cs = co_await asio::this_coro::cancellation_state;
            if (coro_cs.cancelled() != asio::cancellation_type::none) {
              co_return asio::error::operation_aborted;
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
            auto [send_ec] = co_await channel_.async_send(
                asio::error_code{}, std::move(item),
                asio::bind_cancellation_slot(
                    sig->slot(), asio::as_tuple(asio::use_awaitable)));
            done->store(true, std::memory_order_release);
            if (coro_cs.slot().is_connected()) {
              coro_cs.slot().clear();
            }
            co_return send_ec;
          },
          asio::use_awaitable);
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
      auto caller_exec = co_await asio::this_coro::executor;
      auto op_strand = asio::make_strand(caller_exec);
      auto [recv_ec, value] = co_await asio::co_spawn(
          op_strand,
          [this, op_strand, cancel]()
              -> asio::awaitable<std::pair<asio::error_code, std::optional<T>>> {
            if (cancel.IsCancelled()) {
              co_return std::pair<asio::error_code, std::optional<T>>{
                  asio::error::operation_aborted, std::nullopt};
            }
            auto coro_cs = co_await asio::this_coro::cancellation_state;
            if (coro_cs.cancelled() != asio::cancellation_type::none) {
              co_return std::pair<asio::error_code, std::optional<T>>{
                  asio::error::operation_aborted, std::nullopt};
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
            auto [inner_ec, val] = co_await channel_.async_receive(
                asio::bind_cancellation_slot(
                    sig->slot(), asio::as_tuple(asio::use_awaitable)));
            done->store(true, std::memory_order_release);
            if (coro_cs.slot().is_connected()) {
              coro_cs.slot().clear();
            }
            if (inner_ec) {
              co_return std::pair<asio::error_code, std::optional<T>>{
                  inner_ec, std::nullopt};
            }
            co_return std::pair<asio::error_code, std::optional<T>>{
                inner_ec, std::optional<T>(std::move(val))};
          },
          asio::use_awaitable);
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

// Bidirectional bounded session IO pipeline pairing an inbound event mailbox
// and an outbound streaming frame mailbox on the session's ActorStrand.
template <typename InEvent, typename OutFrame>
class SessionPipeline {
 public:
  explicit SessionPipeline(ActorStrand strand,
                           SessionPipelineOptions options = {})
      : strand_(std::move(strand)),
        inbound_(strand_, options.inbound),
        outbound_(strand_, options.outbound) {}

  SessionPipeline(const SessionPipeline&) = delete;
  SessionPipeline& operator=(const SessionPipeline&) = delete;

  [[nodiscard]] ActorStrand strand() const noexcept { return strand_; }
  SessionMailbox<InEvent>& inbound() noexcept { return inbound_; }
  const SessionMailbox<InEvent>& inbound() const noexcept { return inbound_; }
  SessionMailbox<OutFrame>& outbound() noexcept { return outbound_; }
  const SessionMailbox<OutFrame>& outbound() const noexcept {
    return outbound_;
  }

  void CloseInbound() { inbound_.Close(); }
  void CloseOutbound() { outbound_.Close(); }
  void CloseAll() {
    inbound_.Close();
    outbound_.Close();
  }

 private:
  ActorStrand strand_;
  SessionMailbox<InEvent> inbound_;
  SessionMailbox<OutFrame> outbound_;
};

template <typename T>
using FanOutTask =
    std::function<asio::awaitable<absl::StatusOr<T>>(CancelToken)>;

// Dispatches `tasks` concurrently on the caller's current executor (typically
// a session's ActorStrand) and gathers results in input order.
//
// Guarantees:
//   - All child coroutines resume on the caller's executor (0 std::mutex).
//   - Works with both copyable and move-only T.
//   - Structured concurrency: never returns until every launched child
//     coroutine has exited (even under outer Asio cancellation).
//   - Per-task exception/error isolation (unless options.fail_fast == true).
template <typename T>
asio::awaitable<std::vector<absl::StatusOr<T>>> FanOutGather(
    std::vector<FanOutTask<T>> tasks, FanOutOptions options = {},
    CancelToken parent_cancel = {}) {
  const std::size_t total = tasks.size();
  if (total == 0) {
    co_return std::vector<absl::StatusOr<T>>{};
  }

  auto exec = co_await asio::this_coro::executor;
  auto results = std::make_shared<std::vector<absl::StatusOr<T>>>();
  results->reserve(total);
  for (std::size_t i = 0; i < total; ++i) {
    results->emplace_back(absl::CancelledError("fan-out task not started"));
  }

  auto child_cancel = std::make_shared<CancelSource>();
  auto timed_out = std::make_shared<std::atomic<bool>>(false);
  auto done_ch = std::make_shared<
      asio::experimental::concurrent_channel<void(asio::error_code,
                                                  std::size_t)>>(exec, total);

  CancelRegistration parent_reg;
  if (parent_cancel.IsCancelled()) {
    child_cancel->Cancel();
  } else {
    parent_reg = parent_cancel.OnCancelScoped(
        [w = std::weak_ptr<CancelSource>(child_cancel)]() {
          if (auto c = w.lock()) c->Cancel();
        });
  }

  std::shared_ptr<asio::steady_timer> deadline_timer;
  if (options.timeout > std::chrono::milliseconds::zero()) {
    deadline_timer = std::make_shared<asio::steady_timer>(exec);
    deadline_timer->expires_after(options.timeout);
    deadline_timer->async_wait(
        [timed_out, child_cancel](const asio::error_code& ec) {
          if (!ec) {
            timed_out->store(true, std::memory_order_release);
            child_cancel->Cancel();
          }
        });
  }

  const std::size_t concurrency_limit =
      (options.max_concurrency == 0 || options.max_concurrency > total)
          ? total
          : options.max_concurrency;
  const bool fail_fast = options.fail_fast;

  auto launch = [&](std::size_t idx) {
    auto task_fn = std::move(tasks[idx]);
    asio::co_spawn(
        exec,
        [idx, task_fn = std::move(task_fn), results, child_cancel, timed_out,
         fail_fast, done_ch]() mutable -> asio::awaitable<void> {
          absl::StatusOr<T> outcome = absl::InternalError("uninitialized");
          if (!task_fn) {
            outcome = absl::InvalidArgumentError("null fan-out task");
          } else if (child_cancel->IsCancelled()) {
            outcome = timed_out->load(std::memory_order_acquire)
                          ? absl::DeadlineExceededError("fan-out timed out")
                          : absl::CancelledError("fan-out cancelled");
          } else {
            try {
              outcome = co_await task_fn(child_cancel->Token());
              if (!outcome.ok() && absl::IsCancelled(outcome.status()) &&
                  timed_out->load(std::memory_order_acquire)) {
                outcome = absl::DeadlineExceededError("fan-out timed out");
              }
            } catch (const std::exception& e) {
              outcome = absl::InternalError(e.what());
            } catch (...) {
              outcome =
                  absl::InternalError("unknown exception in fan-out task");
            }
          }

          (*results)[idx] = std::move(outcome);
          if (fail_fast && !(*results)[idx].ok()) {
            child_cancel->Cancel();
          }
          done_ch->try_send(asio::error_code{}, idx);
          co_return;
        },
        asio::detached);
  };

  std::size_t next_idx = 0;
  std::size_t in_flight = 0;
  std::size_t completed = 0;

  if (child_cancel->IsCancelled()) {
    const absl::Status reason =
        timed_out->load(std::memory_order_acquire)
            ? absl::DeadlineExceededError("fan-out timed out")
            : absl::CancelledError("fan-out cancelled");
    for (std::size_t i = 0; i < total; ++i) {
      (*results)[i] = reason;
    }
    if (deadline_timer) deadline_timer->cancel();
    co_return std::move(*results);
  }

  while (in_flight < concurrency_limit && next_idx < total) {
    launch(next_idx++);
    ++in_flight;
  }

  bool aborted_unjoined = false;
  while (completed < total) {
    if (in_flight == 0) {
      const absl::Status reason =
          timed_out->load(std::memory_order_acquire)
              ? absl::DeadlineExceededError("fan-out timed out")
              : absl::CancelledError("fan-out cancelled");
      while (next_idx < total) {
        (*results)[next_idx++] = reason;
        ++completed;
      }
      break;
    }

    auto [ec, finished_idx] =
        co_await done_ch->async_receive(asio::as_tuple(asio::use_awaitable));
    (void)finished_idx;
    if (ec) {
      // Outer Asio cancellation: propagate to children, reset & disable
      // cancellation state on this coroutine, and drain all in-flight children
      // so structured concurrency holds.
      child_cancel->Cancel();
      co_await asio::this_coro::reset_cancellation_state(
          asio::disable_cancellation());
      while (in_flight > 0) {
        auto [drain_ec, drained_idx] = co_await done_ch->async_receive(
            asio::as_tuple(asio::use_awaitable));
        (void)drained_idx;
        if (drain_ec) {
          aborted_unjoined = true;
          break;
        }
        --in_flight;
        ++completed;
      }
      if (!aborted_unjoined) {
        while (next_idx < total) {
          (*results)[next_idx++] = absl::CancelledError("fan-out cancelled");
          ++completed;
        }
      }
      break;
    }

    ++completed;
    --in_flight;

    while (in_flight < concurrency_limit && next_idx < total) {
      if (child_cancel->IsCancelled()) {
        const absl::Status reason =
            timed_out->load(std::memory_order_acquire)
                ? absl::DeadlineExceededError("fan-out timed out")
                : absl::CancelledError("fan-out cancelled");
        (*results)[next_idx++] = reason;
        ++completed;
      } else {
        launch(next_idx++);
        ++in_flight;
      }
    }
  }

  if (deadline_timer) {
    deadline_timer->cancel();
  }

  if (aborted_unjoined) {
    // Do not move *results while unjoined child coroutines may still reference
    // the shared vector on force-stopped io_context teardown.
    std::vector<absl::StatusOr<T>> fallback;
    fallback.reserve(total);
    for (std::size_t i = 0; i < total; ++i) {
      fallback.emplace_back(absl::CancelledError("fan-out aborted"));
    }
    co_return fallback;
  }

  co_return std::move(*results);
}

// Dispatches heterogeneous read-only async tasks concurrently on the caller's
// current executor (e.g. ActorStrand) and returns their results as a tuple.
// Each callable has signature `asio::awaitable<R_i>(CancelToken)`.
template <typename... TaskFns>
auto GatherTuple(CancelToken parent_cancel, TaskFns&&... fns)
    -> asio::awaitable<std::tuple<typename detail::AwaitableValueType<
        std::invoke_result_t<TaskFns&, CancelToken>>::type...>> {
  static_assert(sizeof...(TaskFns) > 0,
                "GatherTuple requires at least one task");
  using TupleType = std::tuple<typename detail::AwaitableValueType<
      std::invoke_result_t<TaskFns&, CancelToken>>::type...>;
  using OptTupleType = std::tuple<std::optional<
      typename detail::AwaitableValueType<
          std::invoke_result_t<TaskFns&, CancelToken>>::type>...>;

  constexpr std::size_t kCount = sizeof...(TaskFns);
  auto exec = co_await asio::this_coro::executor;
  auto results = std::make_shared<OptTupleType>();
  struct ErrorBox {
    std::mutex mu;
    std::exception_ptr first_error;
  };
  auto error_box = std::make_shared<ErrorBox>();
  auto child_cancel = std::make_shared<CancelSource>();
  CancelRegistration parent_reg;
  if (parent_cancel.IsCancelled()) {
    child_cancel->Cancel();
  } else {
    parent_reg = parent_cancel.OnCancelScoped(
        [w = std::weak_ptr<CancelSource>(child_cancel)]() {
          if (auto c = w.lock()) c->Cancel();
        });
  }

  auto done_ch = std::make_shared<
      asio::experimental::concurrent_channel<void(asio::error_code,
                                                  std::size_t)>>(exec, kCount);
  auto fn_tuple = std::make_shared<std::tuple<std::decay_t<TaskFns>...>>(
      std::forward<TaskFns>(fns)...);

  auto spawn_all = [&]<std::size_t... Is>(std::index_sequence<Is...>) {
    (asio::co_spawn(
         exec,
         [fn_tuple, results, error_box, done_ch,
          child_cancel]() -> asio::awaitable<void> {
           try {
             auto val =
                 co_await std::get<Is>(*fn_tuple)(child_cancel->Token());
             std::get<Is>(*results).emplace(std::move(val));
           } catch (...) {
             {
               std::lock_guard<std::mutex> lock(error_box->mu);
               if (!error_box->first_error) {
                 error_box->first_error = std::current_exception();
               }
             }
             child_cancel->Cancel();
           }
           done_ch->try_send(asio::error_code{}, Is);
           co_return;
         },
         asio::detached),
     ...);
  };
  spawn_all(std::make_index_sequence<kCount>{});

  std::size_t completed = 0;
  bool aborted_unjoined = false;
  while (completed < kCount) {
    auto [ec, idx] =
        co_await done_ch->async_receive(asio::as_tuple(asio::use_awaitable));
    (void)idx;
    if (ec) {
      child_cancel->Cancel();
      co_await asio::this_coro::reset_cancellation_state(
          asio::disable_cancellation());
      while (completed < kCount) {
        auto [drain_ec, drained_idx] = co_await done_ch->async_receive(
            asio::as_tuple(asio::use_awaitable));
        (void)drained_idx;
        if (drain_ec) {
          aborted_unjoined = true;
          break;
        }
        ++completed;
      }
      break;
    }
    ++completed;
  }

  if (aborted_unjoined) {
    throw std::runtime_error("GatherTuple aborted before all tasks completed");
  }

  std::exception_ptr err;
  {
    std::lock_guard<std::mutex> lock(error_box->mu);
    err = error_box->first_error;
  }
  if (err) {
    std::rethrow_exception(err);
  }

  auto unwrap = [&]<std::size_t... Is>(std::index_sequence<Is...>) {
    return TupleType(std::move(*std::get<Is>(*results))...);
  };
  co_return unwrap(std::make_index_sequence<kCount>{});
}

}  // namespace agentflow::runtime

#endif  // AGENTFLOW_RUNTIME_SESSION_MAILBOX_H_
