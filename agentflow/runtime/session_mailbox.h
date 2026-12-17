// agentflow/runtime/session_mailbox.h
//
// Per-session bounded event queue IO pipeline built on standalone Asio 1.30.2:
//
//   1. SessionMailbox<T>: Thread-safe multi-producer bounded mailbox backed by
//      asio::experimental::concurrent_channel, supporting fast-path + wakeup
//      batch draining via ReceiveBatch(), bounded backpressure via AsyncSend(),
//      graceful Close-and-Drain EOF semantics, and per-operation CancelToken
//      isolation.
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
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/any_io_executor.hpp>
#include <asio/as_tuple.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error_code.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/steady_timer.hpp>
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

absl::Status MapChannelSendError(const asio::error_code& ec) noexcept;

absl::Status MapChannelReceiveError(const asio::error_code& ec) noexcept;

bool IsChannelClosedError(const asio::error_code& ec) noexcept;

// Event-driven (non-polling) wait for CancelToken using a 1-slot
// concurrent_channel and weak_ptr callback to avoid dangling closures.
inline asio::awaitable<void> WaitForCancelSignal(CancelToken cancel) {
  if (cancel.IsCancelled()) co_return;
  auto exec = co_await asio::this_coro::executor;
  auto ch = std::make_shared<
      asio::experimental::concurrent_channel<void(asio::error_code)>>(exec, 1);
  cancel.OnCancel([w = std::weak_ptr<
                       asio::experimental::concurrent_channel<void(
                           asio::error_code)>>(ch)]() {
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
  // (CancelledError). Cancelling one send never closes or cancels peer ops.
  asio::awaitable<absl::Status> AsyncSend(T item, CancelToken cancel = {}) {
    if (cancel.IsCancelled()) {
      co_return absl::CancelledError("mailbox send cancelled");
    }
    if (closed_.load(std::memory_order_acquire) || !channel_.is_open()) {
      co_return absl::FailedPreconditionError("session mailbox is closed");
    }

    using namespace asio::experimental::awaitable_operators;
    auto send_op = [&]() -> asio::awaitable<asio::error_code> {
      auto [ec] = co_await channel_.async_send(
          asio::error_code{}, std::move(item),
          asio::as_tuple(asio::use_awaitable));
      co_return ec;
    };

    auto raced =
        co_await (send_op() || detail::WaitForCancelSignal(cancel));
    if (raced.index() == 1) {
      co_return absl::CancelledError("mailbox send cancelled");
    }

    const asio::error_code ec = std::get<0>(raced);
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
  //   - Non-empty vector: received batch in FIFO order.
  //   - Empty vector (ok() && empty()): clean EOF (closed and fully drained).
  //   - CancelledError: `cancel` triggered before an item was received.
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

    using namespace asio::experimental::awaitable_operators;
    auto recv_op = [&]() -> asio::awaitable<std::pair<asio::error_code, T>> {
      auto [ec, value] =
          co_await channel_.async_receive(asio::as_tuple(asio::use_awaitable));
      co_return std::pair<asio::error_code, T>{ec, std::move(value)};
    };

    auto raced =
        co_await (recv_op() || detail::WaitForCancelSignal(cancel));
    if (raced.index() == 1) {
      co_return absl::CancelledError("mailbox receive cancelled");
    }

    auto& [ec, first_item] = std::get<0>(raced);
    if (ec) {
      if (detail::IsChannelClosedError(ec) ||
          closed_.load(std::memory_order_acquire)) {
        // Return empty vector to signal clean EOF.
        co_return batch;
      }
      co_return detail::MapChannelReceiveError(ec);
    }

    DecrementApproxSize();
    batch.push_back(std::move(first_item));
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
    return approx_size_.load(std::memory_order_relaxed);
  }

 private:
  void DrainAvailable(std::vector<T>& out, std::size_t limit) {
    while (out.size() < limit) {
      bool got_item = channel_.try_receive(
          [&](asio::error_code ec, T value) {
            if (!ec) {
              out.push_back(std::move(value));
              DecrementApproxSize();
            }
          });
      if (!got_item) break;
    }
  }

  void DecrementApproxSize() noexcept {
    std::size_t cur = approx_size_.load(std::memory_order_relaxed);
    while (cur > 0 && !approx_size_.compare_exchange_weak(
                          cur, cur - 1, std::memory_order_relaxed)) {
    }
  }

  SessionMailboxOptions options_;
  asio::experimental::concurrent_channel<void(asio::error_code, T)> channel_;
  std::atomic<bool> closed_{false};
  std::atomic<std::size_t> approx_size_{0};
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
//   - Structured concurrency: never returns until every launched child
//     coroutine has exited.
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
  auto results = std::make_shared<std::vector<absl::StatusOr<T>>>(
      total, absl::CancelledError("fan-out task not started"));
  auto child_cancel = std::make_shared<CancelSource>();
  auto timed_out = std::make_shared<std::atomic<bool>>(false);
  auto done_ch = std::make_shared<
      asio::experimental::concurrent_channel<void(asio::error_code,
                                                  std::size_t)>>(exec, total);

  if (parent_cancel.IsCancelled()) {
    child_cancel->Cancel();
  } else {
    parent_cancel.OnCancel([w = std::weak_ptr<CancelSource>(child_cancel)]() {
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

  // If already cancelled before launching anything, short-circuit cleanly.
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

  while (completed < total) {
    if (in_flight == 0) {
      // Remaining tasks were not started because cancellation triggered.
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
  auto done_ch = std::make_shared<
      asio::experimental::concurrent_channel<void(asio::error_code,
                                                  std::size_t)>>(exec, kCount);
  auto fn_tuple = std::make_shared<std::tuple<std::decay_t<TaskFns>...>>(
      std::forward<TaskFns>(fns)...);

  auto spawn_all = [&]<std::size_t... Is>(std::index_sequence<Is...>) {
    (asio::co_spawn(
         exec,
         [fn_tuple, results, error_box, done_ch,
          parent_cancel]() -> asio::awaitable<void> {
           try {
             auto val = co_await std::get<Is>(*fn_tuple)(parent_cancel);
             std::get<Is>(*results).emplace(std::move(val));
           } catch (...) {
             std::lock_guard<std::mutex> lock(error_box->mu);
             if (!error_box->first_error) {
               error_box->first_error = std::current_exception();
             }
           }
           done_ch->try_send(asio::error_code{}, Is);
           co_return;
         },
         asio::detached),
     ...);
  };
  spawn_all(std::make_index_sequence<kCount>{});

  for (std::size_t completed = 0; completed < kCount; ++completed) {
    auto [ec, idx] =
        co_await done_ch->async_receive(asio::as_tuple(asio::use_awaitable));
    (void)idx;
    if (ec) {
      break;
    }
  }

  if (error_box->first_error) {
    std::rethrow_exception(error_box->first_error);
  }

  auto unwrap = [&]<std::size_t... Is>(std::index_sequence<Is...>) {
    return TupleType(std::move(*std::get<Is>(*results))...);
  };
  co_return unwrap(std::make_index_sequence<kCount>{});
}

}  // namespace agentflow::runtime

#endif  // AGENTFLOW_RUNTIME_SESSION_MAILBOX_H_
