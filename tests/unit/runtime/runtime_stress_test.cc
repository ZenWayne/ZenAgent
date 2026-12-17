// tests/unit/runtime/runtime_stress_test.cc
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/as_tuple.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>

#include "agentflow/core/cancel.h"
#include "agentflow/runtime/actor_scheduler.h"
#include "agentflow/runtime/session_mailbox.h"

namespace agentflow::runtime {
namespace {

using namespace std::chrono_literals;

TEST(RuntimeStressTest, ManySessionsMixedBatchingFanOutBlockingAndCancellation) {
  constexpr std::size_t kIoThreads = 4;
  constexpr std::size_t kBlockingThreads = 2;
  constexpr std::size_t kSessions = 128;
  constexpr int kMessagesPerSession = 20;

  ActorScheduler scheduler(ActorSchedulerOptions{
      .io_threads = kIoThreads,
      .blocking_threads = kBlockingThreads,
      .max_pending_blocking_tasks = 0,
  });
  ASSERT_TRUE(scheduler.Start().ok());

  struct SessionContext {
    std::unique_ptr<SessionPipeline<int, int>> pipeline;
    CancelSource cancel;
    std::atomic<int> in_flight{0};
    std::atomic<int> max_overlap{0};
    int unguarded_processed = 0;  // 0 std::mutex
    std::vector<int> received_out;
    bool will_cancel = false;
  };

  std::vector<std::unique_ptr<SessionContext>> sessions;
  sessions.reserve(kSessions);

  std::vector<std::future<void>> actor_futs;
  std::vector<std::future<void>> writer_futs;
  std::vector<std::future<void>> producer_futs;
  actor_futs.reserve(kSessions);
  writer_futs.reserve(kSessions);
  producer_futs.reserve(kSessions);

  for (std::size_t s = 0; s < kSessions; ++s) {
    auto ctx = std::make_unique<SessionContext>();
    ctx->pipeline = std::make_unique<SessionPipeline<int, int>>(
        scheduler.MakeStrand(),
        SessionPipelineOptions{
            .inbound = {.capacity = 8, .max_batch_size = 6},
            .outbound = {.capacity = 8, .max_batch_size = 6},
        });
    // Cancel every 8th session mid-flight to exercise cancellation boundaries.
    ctx->will_cancel = (s % 8 == 7);
    SessionContext* raw = ctx.get();
    sessions.push_back(std::move(ctx));

    // Session Actor coroutine on its own ActorStrand.
    actor_futs.push_back(asio::co_spawn(
        raw->pipeline->strand(),
        [raw, &scheduler, s]() -> asio::awaitable<void> {
          const auto check_serial = [raw]() {
            const int c =
                raw->in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
            int prev = raw->max_overlap.load(std::memory_order_relaxed);
            while (c > prev &&
                   !raw->max_overlap.compare_exchange_weak(prev, c)) {
            }
          };

          for (;;) {
            auto batch =
                co_await raw->pipeline->inbound().ReceiveBatch(0, raw->cancel.Token());
            if (!batch.ok() || batch->empty()) break;

            check_serial();
            for (int v : *batch) {
              raw->unguarded_processed += 1;

              // Every 10th event, exercise FanOutGather + RunBlocking on this strand.
              int out_val = v;
              if (v % 10 == 0 && !raw->will_cancel) {
                std::vector<FanOutTask<int>> sub_tasks;
                sub_tasks.push_back(
                    [v](CancelToken) -> asio::awaitable<absl::StatusOr<int>> {
                      co_return v;
                    });
                sub_tasks.push_back(
                    [&scheduler, v](CancelToken tok)
                        -> asio::awaitable<absl::StatusOr<int>> {
                      co_return co_await scheduler.RunBlocking(
                          [v]() { return v * 2; }, tok);
                    });
                auto gathered = co_await FanOutGather(
                    std::move(sub_tasks), FanOutOptions{}, raw->cancel.Token());
                if (gathered.size() == 2 && gathered[0].ok() &&
                    gathered[1].ok()) {
                  out_val = *gathered[0] + (*gathered[1] - v * 2);
                }
              }

              auto st = co_await raw->pipeline->outbound().AsyncSend(
                  out_val, raw->cancel.Token());
              if (!st.ok()) {
                raw->in_flight.fetch_sub(1, std::memory_order_acq_rel);
                raw->pipeline->CloseOutbound();
                co_return;
              }
            }
            raw->in_flight.fetch_sub(1, std::memory_order_acq_rel);
          }

          (void)s;
          raw->pipeline->CloseOutbound();
        },
        asio::use_future));

    // Downstream outbound batch consumer.
    writer_futs.push_back(asio::co_spawn(
        scheduler.MakeStrand(),
        [raw]() -> asio::awaitable<void> {
          for (;;) {
            auto batch = co_await raw->pipeline->outbound().ReceiveBatch(
                0, raw->cancel.Token());
            if (!batch.ok() || batch->empty()) break;
            raw->received_out.insert(raw->received_out.end(), batch->begin(),
                                     batch->end());
          }
        },
        asio::use_future));

    // Upstream producer pushing events with backpressure.
    producer_futs.push_back(asio::co_spawn(
        scheduler.MakeStrand(),
        [raw]() -> asio::awaitable<void> {
          for (int i = 0; i < kMessagesPerSession; ++i) {
            if (raw->will_cancel && i == 5) {
              raw->cancel.Cancel();
              break;
            }
            auto st =
                co_await raw->pipeline->inbound().AsyncSend(i, raw->cancel.Token());
            if (!st.ok()) break;
          }
          raw->pipeline->CloseInbound();
        },
        asio::use_future));
  }

  for (std::size_t s = 0; s < kSessions; ++s) {
    ASSERT_EQ(producer_futs[s].wait_for(15s), std::future_status::ready)
        << "producer " << s;
    ASSERT_EQ(actor_futs[s].wait_for(15s), std::future_status::ready)
        << "actor " << s;
    ASSERT_EQ(writer_futs[s].wait_for(15s), std::future_status::ready)
        << "writer " << s;
  }

  for (std::size_t s = 0; s < kSessions; ++s) {
    EXPECT_LE(sessions[s]->max_overlap.load(), 1) << "session " << s;
    if (!sessions[s]->will_cancel) {
      EXPECT_EQ(sessions[s]->unguarded_processed, kMessagesPerSession)
          << "session " << s;
      ASSERT_EQ(sessions[s]->received_out.size(),
                static_cast<std::size_t>(kMessagesPerSession))
          << "session " << s;
      for (int i = 0; i < kMessagesPerSession; ++i) {
        EXPECT_EQ(sessions[s]->received_out[i], i) << "session " << s;
      }
    }
  }

  scheduler.Drain();
  EXPECT_FALSE(scheduler.IsRunning());
}

}  // namespace
}  // namespace agentflow::runtime
