// tests/unit/runtime/actor_scheduler_test.cc
#include "agentflow/runtime/actor_scheduler.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/as_tuple.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>

#include "agentflow/core/cancel.h"

namespace agentflow::runtime {
namespace {

using namespace std::chrono_literals;

TEST(ActorSchedulerTest, LifecycleStartDrainStopAndRestartRejected) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 2});
  EXPECT_FALSE(scheduler.IsRunning());

  ASSERT_TRUE(scheduler.Start().ok());
  EXPECT_TRUE(scheduler.IsRunning());

  // Duplicate Start() is rejected.
  EXPECT_TRUE(absl::IsFailedPrecondition(scheduler.Start()));

  const auto stats = scheduler.Stats();
  EXPECT_EQ(stats.io_threads, 2u);
  EXPECT_EQ(stats.blocking_threads, 2u);
  EXPECT_TRUE(stats.running);

  scheduler.Drain();
  EXPECT_FALSE(scheduler.IsRunning());

  // Idempotent Drain / Stop after shutdown.
  scheduler.Drain();
  scheduler.Stop();

  // Restarting a stopped scheduler is rejected.
  EXPECT_TRUE(absl::IsFailedPrecondition(scheduler.Start()));
}

TEST(ActorSchedulerTest, StopWithoutStartIsSafe) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 1, .blocking_threads = 1});
  EXPECT_FALSE(scheduler.IsRunning());
  scheduler.Drain();
  scheduler.Stop();
  EXPECT_FALSE(scheduler.IsRunning());
}

TEST(ActorSchedulerTest, PerSessionStrandGuaranteesZeroOverlapAndFloatsAcrossWorkers) {
  constexpr std::size_t kIoThreads = 4;
  constexpr std::size_t kSessions = 64;
  constexpr int kOpsPerSession = 60;

  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = kIoThreads, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  struct SessionState {
    std::atomic<int> active{0};
    std::atomic<int> max_overlap{0};
    int unguarded_counter = 0;  // Mutated without any mutex!
    std::set<std::thread::id> seen_threads;
  };

  std::vector<std::unique_ptr<SessionState>> states;
  states.reserve(kSessions);
  for (std::size_t i = 0; i < kSessions; ++i) {
    states.push_back(std::make_unique<SessionState>());
  }

  std::atomic<int> completed_ops{0};
  std::promise<void> all_done;
  const int total_ops = static_cast<int>(kSessions * kOpsPerSession);

  for (std::size_t s = 0; s < kSessions; ++s) {
    ActorStrand strand = scheduler.MakeStrand();
    SessionState* st = states[s].get();
    for (int op = 0; op < kOpsPerSession; ++op) {
      asio::post(strand, [st, &completed_ops, &all_done, total_ops]() {
        const int cur = st->active.fetch_add(1, std::memory_order_acq_rel) + 1;
        int prev_max = st->max_overlap.load(std::memory_order_relaxed);
        while (cur > prev_max &&
               !st->max_overlap.compare_exchange_weak(prev_max, cur)) {
        }
        // Mutate plain non-atomic state without a mutex.
        st->unguarded_counter += 1;
        st->seen_threads.insert(std::this_thread::get_id());
        // Yield briefly to encourage cross-thread contention on the strand.
        std::this_thread::yield();
        st->active.fetch_sub(1, std::memory_order_acq_rel);

        if (completed_ops.fetch_add(1, std::memory_order_acq_rel) + 1 ==
            total_ops) {
          all_done.set_value();
        }
      });
    }
  }

  ASSERT_EQ(all_done.get_future().wait_for(10s), std::future_status::ready);

  std::set<std::thread::id> all_worker_threads;
  for (std::size_t s = 0; s < kSessions; ++s) {
    EXPECT_EQ(states[s]->max_overlap.load(), 1) << "session " << s;
    EXPECT_EQ(states[s]->unguarded_counter, kOpsPerSession) << "session " << s;
    all_worker_threads.insert(states[s]->seen_threads.begin(),
                              states[s]->seen_threads.end());
  }
  // Across 64 sessions on 4 IO workers, work must distribute across >1 thread.
  EXPECT_GT(all_worker_threads.size(), 1u);

  scheduler.Drain();
}

TEST(ActorSchedulerTest, RunBlockingOffloadsOffIoThreadsAndResumesOnStrand) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 2});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();

  // Record IO worker thread IDs by probing on io_executor.
  std::mutex ids_mu;
  std::set<std::thread::id> io_thread_ids;
  {
    std::atomic<int> probes{0};
    std::promise<void> probe_done;
    for (int i = 0; i < 16; ++i) {
      asio::post(scheduler.io_executor(), [&]() {
        {
          std::lock_guard<std::mutex> lk(ids_mu);
          io_thread_ids.insert(std::this_thread::get_id());
        }
        std::this_thread::sleep_for(2ms);
        if (probes.fetch_add(1) + 1 == 16) probe_done.set_value();
      });
    }
    ASSERT_EQ(probe_done.get_future().wait_for(5s), std::future_status::ready);
  }

  auto fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<void> {
        std::thread::id blocking_tid;
        auto res = co_await scheduler.RunBlocking([&]() -> int {
          blocking_tid = std::this_thread::get_id();
          return 42;
        });
        EXPECT_TRUE(res.ok());
        EXPECT_EQ(*res, 42);
        EXPECT_TRUE(strand.running_in_this_thread());
        {
          std::lock_guard<std::mutex> lk(ids_mu);
          EXPECT_EQ(io_thread_ids.count(blocking_tid), 0u);
        }

        // Void return specialization.
        auto void_status = co_await scheduler.RunBlocking([]() {});
        EXPECT_TRUE(void_status.ok());
        EXPECT_TRUE(strand.running_in_this_thread());

        // Move-only lambda returning absl::StatusOr<std::string>.
        auto ptr = std::make_unique<std::string>("litert-ok");
        auto status_or_res = co_await scheduler.RunBlocking(
            [p = std::move(ptr)]() -> absl::StatusOr<std::string> {
              return *p;
            });
        EXPECT_TRUE(status_or_res.ok());
        if (status_or_res.ok()) {
          EXPECT_EQ(*status_or_res, "litert-ok");
        }

        // Exception propagation -> InternalError.
        auto err_res = co_await scheduler.RunBlocking([]() -> int {
          throw std::runtime_error("boom");
        });
        EXPECT_TRUE(absl::IsInternal(err_res.status()));
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  fut.get();

  scheduler.Drain();
}

TEST(ActorSchedulerTest, RunBlockingDoesNotStallIoTimers) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 1, .blocking_threads = 2});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand blocking_strand = scheduler.MakeStrand();
  ActorStrand io_strand = scheduler.MakeStrand();

  std::promise<void> blocking_started;
  std::promise<void> release_blocking;
  auto release_fut = release_blocking.get_future().share();

  auto blocking_coro = asio::co_spawn(
      blocking_strand,
      [&]() -> asio::awaitable<absl::Status> {
        co_return co_await scheduler.RunBlocking([&]() {
          blocking_started.set_value();
          release_fut.wait_for(5s);
        });
      },
      asio::use_future);

  ASSERT_EQ(blocking_started.get_future().wait_for(5s),
            std::future_status::ready);

  // Even with only 1 IO thread and a blocked BlockingPool task, an IO timer on
  // another strand must fire promptly.
  auto timer_coro = asio::co_spawn(
      io_strand,
      []() -> asio::awaitable<bool> {
        asio::steady_timer timer(co_await asio::this_coro::executor);
        timer.expires_after(15ms);
        auto [ec] = co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
        co_return !ec;
      },
      asio::use_future);

  ASSERT_EQ(timer_coro.wait_for(2s), std::future_status::ready);
  EXPECT_TRUE(timer_coro.get());

  release_blocking.set_value();
  ASSERT_EQ(blocking_coro.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(blocking_coro.get().ok());

  scheduler.Drain();
}

TEST(ActorSchedulerTest, RunBlockingBackpressureAndCancellation) {
  ActorScheduler scheduler(ActorSchedulerOptions{
      .io_threads = 2,
      .blocking_threads = 1,
      .max_pending_blocking_tasks = 1,
  });
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand1 = scheduler.MakeStrand();
  ActorStrand strand2 = scheduler.MakeStrand();

  std::promise<void> first_entered;
  std::promise<void> allow_finish;
  auto allow_fut = allow_finish.get_future().share();

  CancelSource cancel_first;
  auto first_fut = asio::co_spawn(
      strand1,
      [&]() -> asio::awaitable<absl::Status> {
        co_return co_await scheduler.RunBlocking(
            [&]() {
              first_entered.set_value();
              allow_fut.wait_for(5s);
            },
            cancel_first.Token());
      },
      asio::use_future);

  ASSERT_EQ(first_entered.get_future().wait_for(5s), std::future_status::ready);

  // Second submission hits max_pending_blocking_tasks == 1 -> ResourceExhausted.
  auto second_fut = asio::co_spawn(
      strand2,
      [&]() -> asio::awaitable<absl::Status> {
        co_return co_await scheduler.RunBlocking([]() {});
      },
      asio::use_future);

  ASSERT_EQ(second_fut.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(absl::IsResourceExhausted(second_fut.get()));
  EXPECT_GE(scheduler.Stats().rejected_blocking_tasks, 1u);

  // Cancelling the in-flight blocking task wakes the coroutine promptly without
  // waiting for the blocking thread to exit (and without UAF when it finishes).
  cancel_first.Cancel();
  ASSERT_EQ(first_fut.wait_for(2s), std::future_status::ready);
  EXPECT_TRUE(absl::IsCancelled(first_fut.get()));

  // Pre-cancelled token never even submits to BlockingPool.
  CancelSource pre_cancelled;
  pre_cancelled.Cancel();
  auto pre_fut = asio::co_spawn(
      strand2,
      [&]() -> asio::awaitable<absl::Status> {
        co_return co_await scheduler.RunBlocking([]() {}, pre_cancelled.Token());
      },
      asio::use_future);
  ASSERT_EQ(pre_fut.wait_for(2s), std::future_status::ready);
  EXPECT_TRUE(absl::IsCancelled(pre_fut.get()));

  // Release background blocking thread cleanly before Drain().
  allow_finish.set_value();
  scheduler.Drain();
}

TEST(ActorSchedulerTest, SpawnOnStrandRoutesExceptionsToCallback) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  std::promise<std::string> caught;
  scheduler.SpawnOnStrand(
      scheduler.MakeStrand(),
      []() -> asio::awaitable<void> {
        throw std::runtime_error("actor failure");
        co_return;
      },
      [&](std::exception_ptr eptr) {
        try {
          if (eptr) std::rethrow_exception(eptr);
        } catch (const std::exception& e) {
          caught.set_value(e.what());
        }
      });

  auto fut = caught.get_future();
  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(fut.get(), "actor failure");

  scheduler.Drain();
}

}  // namespace
}  // namespace agentflow::runtime
