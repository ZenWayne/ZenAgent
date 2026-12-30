// agentflow/runtime/structured_concurrency.h
//
// Structured-concurrency primitives built on standalone Asio 1.30.2:
//   - FanOutGather<T>: homogeneous concurrent fan-out & ordered gather.
//   - GatherTuple<TaskFns...>: heterogeneous concurrent fan-out returning tuple.
#ifndef AGENTFLOW_RUNTIME_STRUCTURED_CONCURRENCY_H_
#define AGENTFLOW_RUNTIME_STRUCTURED_CONCURRENCY_H_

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
#include <asio/cancellation_state.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error_code.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include "agentflow/core/cancel.h"

namespace agentflow::runtime {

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

template <typename T>
using FanOutTask =
    std::function<asio::awaitable<absl::StatusOr<T>>(CancelToken)>;

namespace detail {

// Event-driven (non-polling) wait for CancelToken using a 1-slot
// concurrent_channel and RAII CancelRegistration (zero callback accumulation).
asio::awaitable<void> WaitForCancelSignal(CancelToken cancel);

template <typename Awaitable>
struct AwaitableValueType;

template <typename T>
struct AwaitableValueType<asio::awaitable<T>> {
  using type = T;
};

CancelRegistration LinkParentCancel(
    CancelToken parent_cancel,
    const std::shared_ptr<CancelSource>& child_cancel);

absl::Status FanOutCancelReason(const std::atomic<bool>& timed_out);

std::shared_ptr<asio::steady_timer> StartDeadlineTimer(
    asio::any_io_executor exec, std::chrono::milliseconds timeout,
    std::shared_ptr<std::atomic<bool>> timed_out,
    std::shared_ptr<CancelSource> child_cancel);

using CompletionChannel =
    asio::experimental::concurrent_channel<void(asio::error_code, std::size_t)>;

// Drains `remaining` in-flight completions from `done_ch`. Callers must cancel
// children and disable coroutine cancellation before awaiting this helper.
asio::awaitable<bool> DrainRemainingCompletions(
    const std::shared_ptr<CompletionChannel>& done_ch, std::size_t remaining);

class GatherErrorBox {
 public:
  void Record(std::exception_ptr err);
  std::exception_ptr Take();

 private:
  std::mutex mu_;
  std::exception_ptr first_error_;
};

template <typename T>
std::vector<absl::StatusOr<T>> MakeStatusVector(std::size_t count,
                                                const absl::Status& status) {
  std::vector<absl::StatusOr<T>> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) out.emplace_back(status);
  return out;
}

template <typename T>
struct FanOutContext {
  std::shared_ptr<std::vector<absl::StatusOr<T>>> results;
  std::shared_ptr<CancelSource> child_cancel;
  std::shared_ptr<std::atomic<bool>> timed_out;
  std::shared_ptr<CompletionChannel> done_ch;
  bool fail_fast = false;
};

template <typename T, typename Executor>
void SpawnFanOutChild(const Executor& exec, std::size_t idx,
                      FanOutTask<T> task_fn, FanOutContext<T> ctx) {
  asio::co_spawn(
      exec,
      [idx, task_fn = std::move(task_fn),
       ctx = std::move(ctx)]() mutable -> asio::awaitable<void> {
        absl::StatusOr<T> outcome = absl::InternalError("uninitialized");
        if (!task_fn) {
          outcome = absl::InvalidArgumentError("null fan-out task");
        } else if (ctx.child_cancel->IsCancelled()) {
          outcome = FanOutCancelReason(*ctx.timed_out);
        } else {
          try {
            outcome = co_await task_fn(ctx.child_cancel->Token());
            if (!outcome.ok() && absl::IsCancelled(outcome.status()) &&
                ctx.timed_out->load(std::memory_order_acquire)) {
              outcome = absl::DeadlineExceededError("fan-out timed out");
            }
          } catch (const std::exception& e) {
            outcome = absl::InternalError(e.what());
          } catch (...) {
            outcome = absl::InternalError("unknown exception in fan-out task");
          }
        }

        (*ctx.results)[idx] = std::move(outcome);
        if (ctx.fail_fast && !(*ctx.results)[idx].ok()) {
          ctx.child_cancel->Cancel();
        }
        ctx.done_ch->try_send(asio::error_code{}, idx);
        co_return;
      },
      asio::detached);
}

}  // namespace detail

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
  if (total == 0) co_return std::vector<absl::StatusOr<T>>{};

  auto exec = co_await asio::this_coro::executor;
  detail::FanOutContext<T> ctx{
      .results = std::make_shared<std::vector<absl::StatusOr<T>>>(
          detail::MakeStatusVector<T>(
              total, absl::CancelledError("fan-out task not started"))),
      .child_cancel = std::make_shared<CancelSource>(),
      .timed_out = std::make_shared<std::atomic<bool>>(false),
      .done_ch = std::make_shared<detail::CompletionChannel>(exec, total),
      .fail_fast = options.fail_fast,
  };

  auto parent_reg = detail::LinkParentCancel(parent_cancel, ctx.child_cancel);
  auto deadline_timer = detail::StartDeadlineTimer(
      exec, options.timeout, ctx.timed_out, ctx.child_cancel);

  const std::size_t concurrency_limit =
      (options.max_concurrency == 0 || options.max_concurrency > total)
          ? total
          : options.max_concurrency;

  if (ctx.child_cancel->IsCancelled()) {
    const absl::Status reason = detail::FanOutCancelReason(*ctx.timed_out);
    for (std::size_t i = 0; i < total; ++i) (*ctx.results)[i] = reason;
    if (deadline_timer) deadline_timer->cancel();
    co_return std::move(*ctx.results);
  }

  std::size_t next_idx = 0;
  std::size_t in_flight = 0;
  std::size_t completed = 0;
  while (in_flight < concurrency_limit && next_idx < total) {
    detail::SpawnFanOutChild(exec, next_idx, std::move(tasks[next_idx]), ctx);
    ++next_idx;
    ++in_flight;
  }

  bool aborted_unjoined = false;
  while (completed < total) {
    if (in_flight == 0) {
      const absl::Status reason = detail::FanOutCancelReason(*ctx.timed_out);
      while (next_idx < total) {
        (*ctx.results)[next_idx++] = reason;
        ++completed;
      }
      break;
    }

    auto [ec, finished_idx] = co_await ctx.done_ch->async_receive(
        asio::as_tuple(asio::use_awaitable));
    (void)finished_idx;
    if (ec) {
      ctx.child_cancel->Cancel();
      co_await asio::this_coro::reset_cancellation_state(
          asio::disable_cancellation());
      const bool joined =
          co_await detail::DrainRemainingCompletions(ctx.done_ch, in_flight);
      if (!joined) {
        aborted_unjoined = true;
      } else {
        while (next_idx < total) {
          (*ctx.results)[next_idx++] = absl::CancelledError("fan-out cancelled");
        }
      }
      break;
    }

    ++completed;
    --in_flight;
    while (in_flight < concurrency_limit && next_idx < total) {
      if (ctx.child_cancel->IsCancelled()) {
        (*ctx.results)[next_idx++] = detail::FanOutCancelReason(*ctx.timed_out);
        ++completed;
      } else {
        detail::SpawnFanOutChild(exec, next_idx, std::move(tasks[next_idx]),
                                 ctx);
        ++next_idx;
        ++in_flight;
      }
    }
  }

  if (deadline_timer) deadline_timer->cancel();

  if (aborted_unjoined) {
    // Do not move *results while unjoined child coroutines may still reference
    // the shared vector on force-stopped io_context teardown.
    co_return detail::MakeStatusVector<T>(
        total, absl::CancelledError("fan-out aborted"));
  }

  co_return std::move(*ctx.results);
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
  auto error_box = std::make_shared<detail::GatherErrorBox>();
  auto child_cancel = std::make_shared<CancelSource>();
  auto parent_reg = detail::LinkParentCancel(parent_cancel, child_cancel);

  auto done_ch = std::make_shared<detail::CompletionChannel>(exec, kCount);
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
             error_box->Record(std::current_exception());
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
      const bool joined = co_await detail::DrainRemainingCompletions(
          done_ch, kCount - completed);
      aborted_unjoined = !joined;
      break;
    }
    ++completed;
  }

  if (aborted_unjoined) {
    throw std::runtime_error("GatherTuple aborted before all tasks completed");
  }

  if (auto err = error_box->Take()) {
    std::rethrow_exception(err);
  }

  auto unwrap = [&]<std::size_t... Is>(std::index_sequence<Is...>) {
    return TupleType(std::move(*std::get<Is>(*results))...);
  };
  co_return unwrap(std::make_index_sequence<kCount>{});
}

}  // namespace agentflow::runtime

#endif  // AGENTFLOW_RUNTIME_STRUCTURED_CONCURRENCY_H_
