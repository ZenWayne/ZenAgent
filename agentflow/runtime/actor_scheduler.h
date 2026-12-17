// agentflow/runtime/actor_scheduler.h
//
// Simplified GMP-style session scheduler built directly on standalone Asio
// 1.30.2 (zero new third-party dependencies):
//
//   - M + P (IO Worker Pool): N worker threads driving a shared
//     asio::io_context (leveraging Asio's per-thread local op_queue + shared
//     reactor for dynamic multi-core load balancing).
//   - Syscall / Heavy-CPU Bypass (BlockingPool): Dedicated small-capacity
//     asio::thread_pool for offloading synchronous CPU work or on-device
//     LiteRT-LM synchronous inference without stalling IO workers.
//   - G (Floating Serial Actor): Per-session asio::strand (ActorStrand)
//     guaranteeing at most one thread executes a session's handlers/coroutines
//     at any instant (0 std::mutex for per-session state), while resuming on
//     any idle IO worker after suspension.
#ifndef AGENTFLOW_RUNTIME_ACTOR_SCHEDULER_H_
#define AGENTFLOW_RUNTIME_ACTOR_SCHEDULER_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/any_io_executor.hpp>
#include <asio/as_tuple.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/error_code.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/strand.hpp>
#include <asio/this_coro.hpp>
#include <asio/thread_pool.hpp>
#include <asio/use_awaitable.hpp>

#include "agentflow/core/cancel.h"

namespace agentflow::runtime {

// Floating serial actor executor bound to ActorScheduler's io_context.
using ActorStrand = asio::strand<asio::io_context::executor_type>;

struct ActorSchedulerOptions {
  // Number of IO worker threads (M + P). 0 = auto (max(1, hardware_concurrency)).
  std::size_t io_threads = 0;
  // Number of BlockingPool threads for synchronous/CPU-heavy offload. 0 -> 1.
  std::size_t blocking_threads = 2;
  // Maximum concurrent pending + active tasks in BlockingPool. 0 = unbounded.
  std::size_t max_pending_blocking_tasks = 0;
};

struct SchedulerStats {
  std::size_t io_threads = 0;
  std::size_t blocking_threads = 0;
  std::size_t pending_blocking_tasks = 0;
  std::size_t active_blocking_tasks = 0;
  std::uint64_t rejected_blocking_tasks = 0;
  bool running = false;
};

namespace detail {

template <typename T>
struct IsStatusOr : std::false_type {};

template <typename U>
struct IsStatusOr<absl::StatusOr<U>> : std::true_type {};

template <typename R>
struct BlockingResultTrait {
  using Decayed = std::decay_t<R>;
  using ReturnType = std::conditional_t<
      std::is_void_v<Decayed> || std::is_same_v<Decayed, absl::Status>,
      absl::Status,
      std::conditional_t<IsStatusOr<Decayed>::value, Decayed,
                         absl::StatusOr<Decayed>>>;
};

template <typename ResultType>
ResultType MakeBlockingError(absl::Status status) {
  if constexpr (std::is_same_v<ResultType, absl::Status>) {
    return status;
  } else {
    return ResultType(std::move(status));
  }
}

}  // namespace detail

class ActorScheduler {
 public:
  explicit ActorScheduler(ActorSchedulerOptions options = {});
  ~ActorScheduler();

  ActorScheduler(const ActorScheduler&) = delete;
  ActorScheduler& operator=(const ActorScheduler&) = delete;
  ActorScheduler(ActorScheduler&&) = delete;
  ActorScheduler& operator=(ActorScheduler&&) = delete;

  // Starts the IO worker threads and BlockingPool.
  // Returns FailedPreconditionError if already started or already stopped.
  absl::Status Start();

  // Graceful shutdown: stops accepting new RunBlocking submissions, waits for
  // in-flight blocking tasks to post completions back to io_context, releases
  // the IO work guard so remaining IO coroutines drain naturally, and joins all
  // worker threads. Safe to call multiple times or before Start().
  void Drain();

  // Immediate shutdown: stops io_context and BlockingPool immediately and joins
  // all worker threads. Safe to call multiple times or before Start().
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept;
  [[nodiscard]] SchedulerStats Stats() const noexcept;

  asio::io_context& io_context() noexcept { return io_context_; }
  asio::io_context::executor_type io_executor() noexcept {
    return io_context_.get_executor();
  }

  // Creates a new independent floating serial ActorStrand.
  [[nodiscard]] ActorStrand MakeStrand();

  // Spawns a coroutine bound to `strand`. Unhandled exceptions are routed to
  // `on_done` (or safely swallowed if `on_done` is empty) so they never terminate
  // an IO worker thread.
  template <typename CoroFactory>
  void SpawnOnStrand(ActorStrand strand, CoroFactory&& factory,
                     std::function<void(std::exception_ptr)> on_done = {}) {
    asio::co_spawn(
        std::move(strand), std::forward<CoroFactory>(factory),
        [cb = std::move(on_done)](std::exception_ptr eptr) {
          if (cb) {
            cb(eptr);
          }
        });
  }

  // Offloads a synchronous / CPU-heavy callable `fn` onto BlockingPool and
  // resumes the awaiting coroutine on its original executor (e.g. ActorStrand).
  //
  // Return type mapping:
  //   - void or absl::Status       -> asio::awaitable<absl::Status>
  //   - absl::StatusOr<U>          -> asio::awaitable<absl::StatusOr<U>>
  //   - T (other)                  -> asio::awaitable<absl::StatusOr<T>>
  template <typename Fn>
  auto RunBlocking(Fn&& fn, CancelToken cancel = {})
      -> asio::awaitable<
          typename detail::BlockingResultTrait<std::invoke_result_t<Fn>>::ReturnType> {
    using RawResult = std::invoke_result_t<Fn>;
    using ResultType =
        typename detail::BlockingResultTrait<RawResult>::ReturnType;

    auto caller_exec = co_await asio::this_coro::executor;
    if (cancel.IsCancelled()) {
      co_return detail::MakeBlockingError<ResultType>(
          absl::CancelledError("blocking task cancelled before dispatch"));
    }

    using Channel = asio::experimental::concurrent_channel<void(
        asio::error_code, ResultType)>;
    struct SharedState {
      Channel ch;
      std::atomic<bool> completed{false};
      explicit SharedState(asio::any_io_executor exec)
          : ch(std::move(exec), 1) {}
      void Complete(ResultType value) {
        if (!completed.exchange(true, std::memory_order_acq_rel)) {
          ch.try_send(asio::error_code{}, std::move(value));
        }
      }
    };

    auto shared = std::make_shared<SharedState>(caller_exec);
    auto fn_holder = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));

    absl::Status submit_status = TrySubmitBlocking(
        [this, shared, fn_holder = std::move(fn_holder), cancel]() mutable {
          pending_blocking_tasks_.fetch_sub(1, std::memory_order_relaxed);
          active_blocking_tasks_.fetch_add(1, std::memory_order_relaxed);
          struct ActiveGuard {
            ActorScheduler* self;
            ~ActiveGuard() {
              self->active_blocking_tasks_.fetch_sub(1,
                                                     std::memory_order_relaxed);
              self->in_flight_blocking_tasks_.fetch_sub(
                  1, std::memory_order_acq_rel);
            }
          } guard{this};

          if (shared->completed.load(std::memory_order_acquire) ||
              cancel.IsCancelled()) {
            shared->Complete(detail::MakeBlockingError<ResultType>(
                absl::CancelledError("blocking task cancelled")));
            return;
          }

          try {
            if constexpr (std::is_void_v<RawResult>) {
              (*fn_holder)();
              shared->Complete(absl::OkStatus());
            } else {
              shared->Complete((*fn_holder)());
            }
          } catch (const std::exception& e) {
            shared->Complete(detail::MakeBlockingError<ResultType>(
                absl::InternalError(e.what())));
          } catch (...) {
            shared->Complete(detail::MakeBlockingError<ResultType>(
                absl::InternalError("unknown exception in blocking task")));
          }
        });

    if (!submit_status.ok()) {
      co_return detail::MakeBlockingError<ResultType>(std::move(submit_status));
    }

    auto cancel_reg = cancel.OnCancelScoped(
        [w = std::weak_ptr<SharedState>(shared)]() {
          if (auto s = w.lock()) {
            s->Complete(detail::MakeBlockingError<ResultType>(
                absl::CancelledError("blocking task cancelled")));
          }
        });

    auto [ec, result] = co_await shared->ch.async_receive(
        asio::as_tuple(asio::use_awaitable));
    if (ec) {
      shared->completed.store(true, std::memory_order_release);
      co_return detail::MakeBlockingError<ResultType>(
          absl::CancelledError("blocking task wait aborted: " + ec.message()));
    }
    co_return std::move(result);
  }

 private:
  enum class LifecycleState : int {
    kIdle = 0,
    kRunning = 1,
    kDraining = 2,
    kStopped = 3,
  };

  static std::size_t ResolveIoThreads(std::size_t requested) noexcept;
  static std::size_t ResolveBlockingThreads(std::size_t requested) noexcept;

  absl::Status TrySubmitBlocking(std::function<void()> task);
  void JoinIoWorkers(std::vector<std::thread>& workers);

  ActorSchedulerOptions options_;
  std::size_t resolved_io_threads_;
  std::size_t resolved_blocking_threads_;

  asio::io_context io_context_;
  std::optional<asio::executor_work_guard<asio::io_context::executor_type>>
      io_work_guard_;
  std::unique_ptr<asio::thread_pool> blocking_pool_;
  std::vector<std::thread> io_workers_;

  mutable std::mutex lifecycle_mu_;
  mutable std::mutex blocking_submit_mu_;
  std::atomic<LifecycleState> state_{LifecycleState::kIdle};

  std::atomic<std::size_t> in_flight_blocking_tasks_{0};
  std::atomic<std::size_t> pending_blocking_tasks_{0};
  std::atomic<std::size_t> active_blocking_tasks_{0};
  std::atomic<std::uint64_t> rejected_blocking_tasks_{0};
};

}  // namespace agentflow::runtime

#endif  // AGENTFLOW_RUNTIME_ACTOR_SCHEDULER_H_
