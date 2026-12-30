// tests/unit/runtime/structured_concurrency_test.cc
//
// Verifies that agentflow/runtime/structured_concurrency.h compiles and works
// standalone (without including session_mailbox.h or actor_scheduler.h).
#include "agentflow/runtime/structured_concurrency.h"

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
#include <asio/executor_work_guard.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/io_context.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>

#include "agentflow/core/cancel.h"

namespace agentflow::runtime {
namespace {

using namespace std::chrono_literals;

TEST(StructuredConcurrencyStandaloneTest, FanOutGatherWorksWithoutMailboxHeader) {
  asio::io_context ioc;
  auto work = asio::make_work_guard(ioc);
  std::thread worker([&]() { ioc.run(); });

  auto strand = asio::make_strand(ioc.get_executor());
  auto fut = asio::co_spawn(
      strand,
      []() -> asio::awaitable<std::vector<absl::StatusOr<std::unique_ptr<int>>>> {
        std::vector<FanOutTask<std::unique_ptr<int>>> tasks;
        for (int i = 0; i < 3; ++i) {
          tasks.push_back(
              [i](CancelToken)
                  -> asio::awaitable<absl::StatusOr<std::unique_ptr<int>>> {
                if (i == 1) {
                  co_return absl::NotFoundError("missing");
                }
                co_return std::make_unique<int>(i * 100);
              });
        }
        co_return co_await FanOutGather(std::move(tasks),
                                        FanOutOptions{.max_concurrency = 2});
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  auto res = fut.get();
  ASSERT_EQ(res.size(), 3u);
  ASSERT_TRUE(res[0].ok());
  EXPECT_EQ(**res[0], 0);
  EXPECT_TRUE(absl::IsNotFound(res[1].status()));
  ASSERT_TRUE(res[2].ok());
  EXPECT_EQ(**res[2], 200);

  work.reset();
  worker.join();
}

TEST(StructuredConcurrencyStandaloneTest, GatherTupleAndCancelWorkStandalone) {
  asio::io_context ioc;
  auto work = asio::make_work_guard(ioc);
  std::thread worker([&]() { ioc.run(); });

  auto strand = asio::make_strand(ioc.get_executor());
  auto fut = asio::co_spawn(
      strand,
      []() -> asio::awaitable<void> {
        CancelSource cs;
        auto [a, b] = co_await GatherTuple(
            cs.Token(),
            [](CancelToken) -> asio::awaitable<int> { co_return 42; },
            [](CancelToken) -> asio::awaitable<std::string> {
              co_return std::string("standalone");
            });
        EXPECT_EQ(a, 42);
        EXPECT_EQ(b, "standalone");

        // Verify exception propagation cancels sibling and rethrows.
        EXPECT_THROW(
            (co_await GatherTuple(
                cs.Token(),
                [](CancelToken) -> asio::awaitable<int> {
                  throw std::runtime_error("boom");
                },
                [](CancelToken cancel) -> asio::awaitable<int> {
                  using namespace asio::experimental::awaitable_operators;
                  asio::steady_timer t(co_await asio::this_coro::executor);
                  t.expires_after(5s);
                  co_await (t.async_wait(asio::as_tuple(asio::use_awaitable)) ||
                            detail::WaitForCancelSignal(cancel));
                  co_return 0;
                })),
            std::runtime_error);
      },
      asio::use_future);

  ASSERT_EQ(fut.wait_for(5s), std::future_status::ready);
  fut.get();

  work.reset();
  worker.join();
}

}  // namespace
}  // namespace agentflow::runtime
