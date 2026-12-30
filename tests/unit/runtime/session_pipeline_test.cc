// tests/unit/runtime/session_pipeline_test.cc
//
// Verifies that agentflow/runtime/session_pipeline.h compiles and works when
// included directly without including session_mailbox.h.
#include "agentflow/runtime/session_pipeline.h"

#include <chrono>
#include <future>
#include <string>
#include <vector>

#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>

#include "agentflow/runtime/actor_scheduler.h"

namespace agentflow::runtime {
namespace {

using namespace std::chrono_literals;

TEST(SessionPipelineStandaloneTest, DirectIncludeSupportsBidirectionalFlowAndCloseAll) {
  ActorScheduler scheduler(
      ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(scheduler.Start().ok());

  SessionPipeline<int, std::string> pipeline(
      scheduler.MakeStrand(),
      SessionPipelineOptions{
          .inbound = {.capacity = 4, .max_batch_size = 4},
          .outbound = {.capacity = 4, .max_batch_size = 4},
      });

  ASSERT_TRUE(pipeline.inbound().TrySend(1).ok());
  ASSERT_TRUE(pipeline.inbound().TrySend(2).ok());
  pipeline.CloseInbound();

  auto fut = asio::co_spawn(
      pipeline.strand(),
      [&]() -> asio::awaitable<std::vector<std::string>> {
        auto in_batch = co_await pipeline.inbound().ReceiveBatch();
        EXPECT_TRUE(in_batch.ok());
        if (in_batch.ok()) {
          for (int v : *in_batch) {
            EXPECT_TRUE(
                (co_await pipeline.outbound().AsyncSend("f:" + std::to_string(v)))
                    .ok());
          }
        }
        auto eof = co_await pipeline.inbound().ReceiveBatch();
        EXPECT_TRUE(eof.ok());
        if (eof.ok()) {
          EXPECT_TRUE(eof->empty());
        }
        pipeline.CloseAll();
        EXPECT_TRUE(pipeline.inbound().IsClosed());
        EXPECT_TRUE(pipeline.outbound().IsClosed());

        auto out_batch = co_await pipeline.outbound().ReceiveBatch();
        EXPECT_TRUE(out_batch.ok());
        co_return out_batch.ok() ? std::move(*out_batch)
                                 : std::vector<std::string>{};
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(fut.get(), (std::vector<std::string>{"f:1", "f:2"}));

  scheduler.Drain();
}

}  // namespace
}  // namespace agentflow::runtime
