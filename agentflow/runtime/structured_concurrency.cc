// agentflow/runtime/structured_concurrency.cc
#include "agentflow/runtime/structured_concurrency.h"

#include <asio/as_tuple.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

namespace agentflow::runtime::detail {

asio::awaitable<void> WaitForCancelSignal(CancelToken cancel) {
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

CancelRegistration LinkParentCancel(
    CancelToken parent_cancel,
    const std::shared_ptr<CancelSource>& child_cancel) {
  if (parent_cancel.IsCancelled()) {
    child_cancel->Cancel();
    return {};
  }
  return parent_cancel.OnCancelScoped(
      [w = std::weak_ptr<CancelSource>(child_cancel)]() {
        if (auto c = w.lock()) c->Cancel();
      });
}

absl::Status FanOutCancelReason(const std::atomic<bool>& timed_out) {
  return timed_out.load(std::memory_order_acquire)
             ? absl::DeadlineExceededError("fan-out timed out")
             : absl::CancelledError("fan-out cancelled");
}

std::shared_ptr<asio::steady_timer> StartDeadlineTimer(
    asio::any_io_executor exec, std::chrono::milliseconds timeout,
    std::shared_ptr<std::atomic<bool>> timed_out,
    std::shared_ptr<CancelSource> child_cancel) {
  if (timeout <= std::chrono::milliseconds::zero()) {
    return nullptr;
  }
  auto timer = std::make_shared<asio::steady_timer>(std::move(exec));
  timer->expires_after(timeout);
  timer->async_wait([timed_out = std::move(timed_out),
                     child_cancel = std::move(child_cancel)](
                        const asio::error_code& ec) {
    if (!ec) {
      timed_out->store(true, std::memory_order_release);
      child_cancel->Cancel();
    }
  });
  return timer;
}

asio::awaitable<bool> DrainRemainingCompletions(
    const std::shared_ptr<CompletionChannel>& done_ch, std::size_t remaining) {
  while (remaining > 0) {
    auto [drain_ec, drained_idx] =
        co_await done_ch->async_receive(asio::as_tuple(asio::use_awaitable));
    (void)drained_idx;
    if (drain_ec) {
      co_return false;
    }
    --remaining;
  }
  co_return true;
}

void GatherErrorBox::Record(std::exception_ptr err) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!first_error_) {
    first_error_ = std::move(err);
  }
}

std::exception_ptr GatherErrorBox::Take() {
  std::lock_guard<std::mutex> lock(mu_);
  return first_error_;
}

}  // namespace agentflow::runtime::detail
