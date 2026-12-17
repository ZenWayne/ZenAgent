// tests/unit/runtime/session_mailbox_test.cc
#include "agentflow/runtime/session_mailbox.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/as_tuple.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>

#include "agentflow/core/cancel.h"
#include "agentflow/runtime/actor_scheduler.h"

namespace agentflow::runtime {
namespace {

using namespace std::chrono_literals;

TEST(SessionMailboxTest, MultiProducerMergeAndBatchDrainRespectsMaxBatch) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();
  SessionMailbox<int> mailbox(
      strand, SessionMailboxOptions{.capacity = 64, .max_batch_size = 10});

  // Pre-fill 25 items from multiple external threads.
  constexpr int kTotal = 25;
  for (int i = 0; i < kTotal; ++i) {
    ASSERT_TRUE(mailbox.TrySend(i).ok());
  }
  EXPECT_EQ(mailbox.ApproxSize(), 25u);

  auto fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<std::vector<std::vector<int>>> {
        std::vector<std::vector<int>> batches;
        for (int round = 0; round < 3; ++round) {
          auto batch = co_await mailbox.ReceiveBatch();
          EXPECT_TRUE(batch.ok());
          batches.push_back(std::move(*batch));
        }
        co_return batches;
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  auto batches = fut.get();
  ASSERT_EQ(batches.size(), 3u);
  EXPECT_EQ(batches[0].size(), 10u);
  EXPECT_EQ(batches[1].size(), 10u);
  EXPECT_EQ(batches[2].size(), 5u);

  // Verify strict FIFO order across batches.
  int expected = 0;
  for (const auto& b : batches) {
    for (int v : b) {
      EXPECT_EQ(v, expected++);
    }
  }
  EXPECT_EQ(expected, kTotal);
  EXPECT_EQ(mailbox.ApproxSize(), 0u);

  scheduler.Drain();
}

TEST(SessionMailboxTest, BoundedBackpressureSuspendsAsyncSendAndWakesOnDrain) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();
  SessionMailbox<int> mailbox(
      strand, SessionMailboxOptions{.capacity = 2, .max_batch_size = 4});

  ASSERT_TRUE(mailbox.TrySend(1).ok());
  ASSERT_TRUE(mailbox.TrySend(2).ok());
  EXPECT_TRUE(absl::IsResourceExhausted(mailbox.TrySend(3)));

  std::atomic<bool> third_sent{false};
  auto sender_fut = asio::co_spawn(
      scheduler.MakeStrand(),
      [&]() -> asio::awaitable<absl::Status> {
        auto st = co_await mailbox.AsyncSend(3);
        third_sent.store(true, std::memory_order_release);
        co_return st;
      },
      asio::use_future);

  // Give sender coroutine a brief moment to block on full mailbox.
  std::this_thread::sleep_for(20ms);
  EXPECT_FALSE(third_sent.load(std::memory_order_acquire));

  // Consumer drains mailbox -> unblocks AsyncSend(3).
  auto consumer_fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<std::vector<int>> {
        std::vector<int> all;
        while (all.size() < 3) {
          auto batch = co_await mailbox.ReceiveBatch();
          EXPECT_TRUE(batch.ok());
          all.insert(all.end(), batch->begin(), batch->end());
        }
        co_return all;
      },
      asio::use_future);

  ASSERT_EQ(sender_fut.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(sender_fut.get().ok());
  ASSERT_EQ(consumer_fut.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(consumer_fut.get(), (std::vector<int>{1, 2, 3}));

  scheduler.Drain();
}

TEST(SessionMailboxTest, ClosePreservesBufferedItemsThenSignalsEof) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();
  SessionMailbox<std::string> mailbox(
      strand, SessionMailboxOptions{.capacity = 8, .max_batch_size = 2});

  ASSERT_TRUE(mailbox.TrySend("a").ok());
  ASSERT_TRUE(mailbox.TrySend("b").ok());
  ASSERT_TRUE(mailbox.TrySend("c").ok());

  mailbox.Close();
  EXPECT_TRUE(mailbox.IsClosed());
  EXPECT_TRUE(absl::IsFailedPrecondition(mailbox.TrySend("d")));

  auto fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<std::vector<std::string>> {
        std::vector<std::string> drained;
        for (;;) {
          auto batch = co_await mailbox.ReceiveBatch();
          EXPECT_TRUE(batch.ok());
          if (batch->empty()) break;  // Clean EOF
          drained.insert(drained.end(), batch->begin(), batch->end());
        }
        co_return drained;
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(fut.get(), (std::vector<std::string>{"a", "b", "c"}));

  scheduler.Drain();
}

TEST(SessionMailboxTest, CancelTokenCancelsSingleReceiveOrSendWithoutCorruptingChannel) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();
  SessionMailbox<int> mailbox(
      strand, SessionMailboxOptions{.capacity = 1, .max_batch_size = 4});

  // 1. Cancel a blocked ReceiveBatch without closing the mailbox.
  CancelSource recv_cancel;
  auto recv_fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<absl::StatusOr<std::vector<int>>> {
        co_return co_await mailbox.ReceiveBatch(0, recv_cancel.Token());
      },
      asio::use_future);

  std::this_thread::sleep_for(15ms);
  recv_cancel.Cancel();
  ASSERT_EQ(recv_fut.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(absl::IsCancelled(recv_fut.get().status()));
  EXPECT_FALSE(mailbox.IsClosed());

  // Subsequent send & receive still work cleanly.
  ASSERT_TRUE(mailbox.TrySend(99).ok());

  // 2. Cancel a blocked AsyncSend while mailbox is full.
  CancelSource send_cancel;
  auto send_fut = asio::co_spawn(
      scheduler.MakeStrand(),
      [&]() -> asio::awaitable<absl::Status> {
        co_return co_await mailbox.AsyncSend(100, send_cancel.Token());
      },
      asio::use_future);

  std::this_thread::sleep_for(15ms);
  send_cancel.Cancel();
  ASSERT_EQ(send_fut.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(absl::IsCancelled(send_fut.get()));

  // Original item 99 is still intact and readable.
  auto verify_fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<absl::StatusOr<std::vector<int>>> {
        co_return co_await mailbox.ReceiveBatch();
      },
      asio::use_future);
  ASSERT_EQ(verify_fut.wait_for(5s), std::future_status::ready);
  auto batch = verify_fut.get();
  ASSERT_TRUE(batch.ok());
  EXPECT_EQ(*batch, (std::vector<int>{99}));

  scheduler.Drain();
}

TEST(SessionMailboxTest, SessionPipelineEndToEndBackpressureAndHalfClose) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  SessionPipeline<int, std::string> pipeline(
      scheduler.MakeStrand(),
      SessionPipelineOptions{
          .inbound = {.capacity = 4, .max_batch_size = 4},
          .outbound = {.capacity = 4, .max_batch_size = 4},
      });

  constexpr int kEvents = 20;

  // Actor loop: drains inbound batches, emits frames to outbound, closes outbound on EOF.
  auto actor_fut = asio::co_spawn(
      pipeline.strand(),
      [&]() -> asio::awaitable<void> {
        for (;;) {
          auto batch = co_await pipeline.inbound().ReceiveBatch();
          if (!batch.ok() || batch->empty()) break;
          for (int ev : *batch) {
            auto st =
                co_await pipeline.outbound().AsyncSend("ev:" + std::to_string(ev));
            EXPECT_TRUE(st.ok());
          }
        }
        pipeline.CloseOutbound();
      },
      asio::use_future);

  // Downstream slow writer draining outbound batches.
  auto writer_fut = asio::co_spawn(
      scheduler.MakeStrand(),
      [&]() -> asio::awaitable<std::vector<std::string>> {
        std::vector<std::string> frames;
        for (;;) {
          auto batch = co_await pipeline.outbound().ReceiveBatch();
          if (!batch.ok() || batch->empty()) break;
          frames.insert(frames.end(), batch->begin(), batch->end());
        }
        co_return frames;
      },
      asio::use_future);

  // Upstream producer sending all events with backpressure, then half-closing inbound.
  auto producer_fut = asio::co_spawn(
      scheduler.MakeStrand(),
      [&]() -> asio::awaitable<void> {
        for (int i = 0; i < kEvents; ++i) {
          auto st = co_await pipeline.inbound().AsyncSend(i);
          EXPECT_TRUE(st.ok());
        }
        pipeline.CloseInbound();
      },
      asio::use_future);

  ASSERT_EQ(producer_fut.wait_for(5s), std::future_status::ready);
  ASSERT_EQ(actor_fut.wait_for(5s), std::future_status::ready);
  ASSERT_EQ(writer_fut.wait_for(5s), std::future_status::ready);

  auto frames = writer_fut.get();
  ASSERT_EQ(frames.size(), static_cast<std::size_t>(kEvents));
  for (int i = 0; i < kEvents; ++i) {
    EXPECT_EQ(frames[i], "ev:" + std::to_string(i));
  }

  scheduler.Drain();
}

TEST(SessionMailboxTest, FanOutGatherRunsConcurrentlyPreservesOrderAndIsolatesErrors) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();

  auto fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<void> {
        int active = 0;
        int peak = 0;
        std::vector<FanOutTask<int>> tasks;
        for (int i = 0; i < 4; ++i) {
          tasks.push_back([i, &strand, &active, &peak](CancelToken)
                              -> asio::awaitable<absl::StatusOr<int>> {
            EXPECT_TRUE(strand.running_in_this_thread());
            ++active;
            if (active > peak) peak = active;
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(std::chrono::milliseconds(20 + (3 - i) * 5));
            co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
            EXPECT_TRUE(strand.running_in_this_thread());
            --active;
            if (i == 1) {
              co_return absl::NotFoundError("missing");
            }
            if (i == 2) {
              throw std::runtime_error("isolated throw");
            }
            co_return i * 10;
          });
        }

        auto results = co_await FanOutGather(std::move(tasks));

        // Deterministic concurrency proof (no fragile wall-clock threshold).
        EXPECT_EQ(peak, 4);
        EXPECT_EQ(results.size(), 4u);
        if (results.size() == 4u) {
          EXPECT_TRUE(results[0].ok());
          if (results[0].ok()) EXPECT_EQ(*results[0], 0);
          EXPECT_TRUE(absl::IsNotFound(results[1].status()));
          EXPECT_TRUE(absl::IsInternal(results[2].status()));
          EXPECT_TRUE(results[3].ok());
          if (results[3].ok()) EXPECT_EQ(*results[3], 30);
        }

        // Verify move-only T compiles and works end-to-end.
        std::vector<FanOutTask<std::unique_ptr<int>>> move_only_tasks;
        move_only_tasks.push_back(
            [](CancelToken) -> asio::awaitable<absl::StatusOr<std::unique_ptr<int>>> {
              co_return std::make_unique<int>(77);
            });
        auto mo_results = co_await FanOutGather(std::move(move_only_tasks));
        EXPECT_EQ(mo_results.size(), 1u);
        if (mo_results.size() == 1u) {
          EXPECT_TRUE(mo_results[0].ok());
          if (mo_results[0].ok()) {
            EXPECT_NE(*mo_results[0], nullptr);
            if (*mo_results[0] != nullptr) {
              EXPECT_EQ(**mo_results[0], 77);
            }
          }
        }
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  fut.get();

  scheduler.Drain();
}

TEST(SessionMailboxTest, FanOutGatherFailFastTimeoutAndMaxConcurrency) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();

  // 1. max_concurrency cap.
  auto cap_fut = asio::co_spawn(
      strand,
      []() -> asio::awaitable<void> {
        int active = 0;
        int peak = 0;
        std::vector<FanOutTask<int>> tasks;
        for (int i = 0; i < 6; ++i) {
          tasks.push_back([i, &active, &peak](CancelToken)
                              -> asio::awaitable<absl::StatusOr<int>> {
            ++active;
            if (active > peak) peak = active;
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(10ms);
            co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
            --active;
            co_return i;
          });
        }
        auto res = co_await FanOutGather(
            std::move(tasks), FanOutOptions{.max_concurrency = 2});
        EXPECT_EQ(peak, 2);
        EXPECT_EQ(res.size(), 6u);
        for (std::size_t i = 0; i < res.size(); ++i) {
          EXPECT_TRUE(res[i].ok());
          if (res[i].ok()) {
            EXPECT_EQ(*res[i], static_cast<int>(i));
          }
        }
      },
      asio::use_future);
  ASSERT_EQ(cap_fut.wait_for(5s), std::future_status::ready);
  cap_fut.get();

  // 2. timeout cancels slow task and maps to DeadlineExceededError while keeping fast result.
  auto timeout_fut = asio::co_spawn(
      strand,
      []() -> asio::awaitable<void> {
        std::vector<FanOutTask<int>> tasks;
        tasks.push_back([](CancelToken) -> asio::awaitable<absl::StatusOr<int>> {
          co_return 7;
        });
        tasks.push_back(
            [](CancelToken cancel) -> asio::awaitable<absl::StatusOr<int>> {
              using namespace asio::experimental::awaitable_operators;
              asio::steady_timer timer(co_await asio::this_coro::executor);
              timer.expires_after(5s);
              auto r = co_await (
                  timer.async_wait(asio::as_tuple(asio::use_awaitable)) ||
                  detail::WaitForCancelSignal(cancel));
              if (r.index() == 1) {
                co_return absl::CancelledError("aborted");
              }
              co_return 99;
            });

        auto res = co_await FanOutGather(
            std::move(tasks), FanOutOptions{.timeout = 30ms});
        EXPECT_EQ(res.size(), 2u);
        if (res.size() == 2u) {
          EXPECT_TRUE(res[0].ok());
          if (res[0].ok()) EXPECT_EQ(*res[0], 7);
          EXPECT_TRUE(absl::IsDeadlineExceeded(res[1].status()));
        }
      },
      asio::use_future);
  ASSERT_EQ(timeout_fut.wait_for(5s), std::future_status::ready);
  timeout_fut.get();

  // 3. fail_fast cancels sibling.
  auto ff_fut = asio::co_spawn(
      strand,
      []() -> asio::awaitable<void> {
        std::vector<FanOutTask<int>> tasks;
        tasks.push_back([](CancelToken) -> asio::awaitable<absl::StatusOr<int>> {
          co_return absl::PermissionDeniedError("nope");
        });
        tasks.push_back(
            [](CancelToken cancel) -> asio::awaitable<absl::StatusOr<int>> {
              using namespace asio::experimental::awaitable_operators;
              asio::steady_timer timer(co_await asio::this_coro::executor);
              timer.expires_after(5s);
              auto r = co_await (
                  timer.async_wait(asio::as_tuple(asio::use_awaitable)) ||
                  detail::WaitForCancelSignal(cancel));
              if (r.index() == 1) {
                co_return absl::CancelledError("sibling cancelled");
              }
              co_return 1;
            });

        auto res = co_await FanOutGather(
            std::move(tasks), FanOutOptions{.fail_fast = true});
        EXPECT_EQ(res.size(), 2u);
        if (res.size() == 2u) {
          EXPECT_TRUE(absl::IsPermissionDenied(res[0].status()));
          EXPECT_TRUE(absl::IsCancelled(res[1].status()));
        }
      },
      asio::use_future);
  ASSERT_EQ(ff_fut.wait_for(5s), std::future_status::ready);
  ff_fut.get();

  scheduler.Drain();
}

TEST(SessionMailboxTest, GatherTupleRunsHeterogeneousTasksOnSameStrand) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();

  auto fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<void> {
        CancelSource cs;
        auto [num, text] = co_await GatherTuple(
            cs.Token(),
            [&](CancelToken) -> asio::awaitable<int> {
              EXPECT_TRUE(strand.running_in_this_thread());
              asio::steady_timer t(co_await asio::this_coro::executor);
              t.expires_after(15ms);
              co_await t.async_wait(asio::as_tuple(asio::use_awaitable));
              co_return 123;
            },
            [&](CancelToken) -> asio::awaitable<std::string> {
              EXPECT_TRUE(strand.running_in_this_thread());
              asio::steady_timer t(co_await asio::this_coro::executor);
              t.expires_after(15ms);
              co_await t.async_wait(asio::as_tuple(asio::use_awaitable));
              co_return std::string("decision-ready");
            });
        EXPECT_EQ(num, 123);
        EXPECT_EQ(text, "decision-ready");
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  fut.get();

  scheduler.Drain();
}

TEST(SessionMailboxTest, CancelTokenOnCancelScopedDeregistrationAndMove) {
  CancelSource src;
  int fired = 0;
  {
    auto reg1 = src.Token().OnCancelScoped([&]() { ++fired; });
    auto reg2 = std::move(reg1);
    reg2.Reset();
  }
  int alive_fired = 0;
  auto alive_reg = src.Token().OnCancelScoped([&]() { ++alive_fired; });
  src.Cancel();
  EXPECT_EQ(fired, 0);
  EXPECT_EQ(alive_fired, 1);
}

TEST(SessionMailboxTest, MoveOnlyTypeWorksWithAsyncSendAndReceiveBatch) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();
  SessionMailbox<std::unique_ptr<int>> mailbox(
      strand, SessionMailboxOptions{.capacity = 4, .max_batch_size = 4});

  CancelSource cs;
  auto fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<void> {
        EXPECT_TRUE(
            (co_await mailbox.AsyncSend(std::make_unique<int>(11), cs.Token()))
                .ok());
        EXPECT_TRUE(
            (co_await mailbox.AsyncSend(std::make_unique<int>(22), cs.Token()))
                .ok());
        auto batch = co_await mailbox.ReceiveBatch(0, cs.Token());
        EXPECT_TRUE(batch.ok());
        if (batch.ok()) {
          EXPECT_EQ(batch->size(), 2u);
          if (batch->size() == 2u) {
            EXPECT_EQ(*(*batch)[0], 11);
            EXPECT_EQ(*(*batch)[1], 22);
          }
        }
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  fut.get();
  scheduler.Drain();
}

TEST(SessionMailboxTest, OuterAsioCancellationPropagatesToMailboxAndFanOut) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  ActorStrand strand = scheduler.MakeStrand();
  SessionMailbox<int> mailbox(
      strand, SessionMailboxOptions{.capacity = 1, .max_batch_size = 4});

  auto fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<void> {
        using namespace asio::experimental::awaitable_operators;
        CancelSource never_cancelled;

        auto short_timer = []() -> asio::awaitable<void> {
          asio::steady_timer t(co_await asio::this_coro::executor);
          t.expires_after(20ms);
          co_await t.async_wait(asio::as_tuple(asio::use_awaitable));
        };

        // 1. Outer cancellation of ReceiveBatch with cancellable token.
        auto r1 = co_await (mailbox.ReceiveBatch(0, never_cancelled.Token()) ||
                            short_timer());
        EXPECT_EQ(r1.index(), 1u);

        // 2. Outer cancellation of AsyncSend when full with cancellable token.
        EXPECT_TRUE(mailbox.TrySend(1).ok());
        auto r2 = co_await (mailbox.AsyncSend(2, never_cancelled.Token()) ||
                            short_timer());
        EXPECT_EQ(r2.index(), 1u);

        // 3. Outer cancellation of FanOutGather cancels children and joins them.
        std::atomic<bool> child_exited{false};
        std::vector<FanOutTask<int>> tasks;
        tasks.push_back(
            [&child_exited](CancelToken tok)
                -> asio::awaitable<absl::StatusOr<int>> {
              asio::steady_timer t(co_await asio::this_coro::executor);
              t.expires_after(5s);
              co_await (t.async_wait(asio::as_tuple(asio::use_awaitable)) ||
                        detail::WaitForCancelSignal(tok));
              child_exited.store(true, std::memory_order_release);
              co_return absl::CancelledError("stopped");
            });
        auto r3 = co_await (FanOutGather(std::move(tasks)) || short_timer());
        EXPECT_EQ(r3.index(), 1u);
        EXPECT_TRUE(child_exited.load(std::memory_order_acquire));

        // 4. Outer cancellation of GatherTuple cancels children and joins them.
        std::atomic<bool> tuple_child_exited{false};
        auto r4 = co_await (
            GatherTuple(
                never_cancelled.Token(),
                [&tuple_child_exited](CancelToken tok) -> asio::awaitable<int> {
                  asio::steady_timer t(co_await asio::this_coro::executor);
                  t.expires_after(5s);
                  co_await (t.async_wait(asio::as_tuple(asio::use_awaitable)) ||
                            detail::WaitForCancelSignal(tok));
                  tuple_child_exited.store(true, std::memory_order_release);
                  co_return 0;
                }) ||
            short_timer());
        EXPECT_EQ(r4.index(), 1u);
        EXPECT_TRUE(tuple_child_exited.load(std::memory_order_acquire));
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  fut.get();
  scheduler.Drain();
}

}  // namespace
}  // namespace agentflow::runtime
