// agentflow/runtime/session_mailbox.cc
#include "agentflow/runtime/session_mailbox.h"

#include <string>

#include <asio/error.hpp>
#include <asio/experimental/channel_error.hpp>

namespace agentflow::runtime::detail {

SessionMailboxOptions NormalizeMailboxOptions(
    SessionMailboxOptions options) noexcept {
  if (options.capacity == 0) {
    options.capacity = 1;
  }
  if (options.max_batch_size == 0) {
    options.max_batch_size = 1;
  }
  return options;
}

std::size_t ResolveBatchLimit(std::size_t requested,
                              std::size_t default_limit) noexcept {
  if (requested > 0) return requested;
  return default_limit > 0 ? default_limit : 1;
}

bool IsChannelClosedError(const asio::error_code& ec) noexcept {
  return ec == asio::experimental::error::channel_closed;
}

absl::Status MapChannelSendError(const asio::error_code& ec) noexcept {
  if (!ec) return absl::OkStatus();
  if (ec == asio::experimental::error::channel_closed) {
    return absl::FailedPreconditionError("session mailbox is closed");
  }
  if (ec == asio::experimental::error::channel_cancelled ||
      ec == asio::error::operation_aborted) {
    return absl::CancelledError("mailbox send cancelled");
  }
  return absl::InternalError("mailbox send failed: " + ec.message());
}

absl::Status MapChannelReceiveError(const asio::error_code& ec) noexcept {
  if (!ec) return absl::OkStatus();
  if (ec == asio::experimental::error::channel_closed) {
    return absl::FailedPreconditionError("session mailbox is closed");
  }
  if (ec == asio::experimental::error::channel_cancelled ||
      ec == asio::error::operation_aborted) {
    return absl::CancelledError("mailbox receive cancelled");
  }
  return absl::InternalError("mailbox receive failed: " + ec.message());
}

}  // namespace agentflow::runtime::detail
