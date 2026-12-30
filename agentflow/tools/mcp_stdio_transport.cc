// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/tools/mcp_stdio_transport.cc
#include "agentflow/tools/mcp_stdio_transport.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <istream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"
#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/experimental/channel_error.hpp>
#include <asio/post.hpp>
#include <asio/read_until.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include "agentflow/core/json_text.h"

namespace agentflow::mcp {

namespace {

using json = nlohmann::json;

void ClosePipePair(int fds[2]) {
  if (fds[0] >= 0) ::close(fds[0]);
  if (fds[1] >= 0) ::close(fds[1]);
  fds[0] = -1;
  fds[1] = -1;
}

[[noreturn]] void ExecChildProcess(const char* cmd, char* const* argv,
                                   int to_child[2], int from_child[2]) {
  ::dup2(to_child[0], STDIN_FILENO);
  ::dup2(from_child[1], STDOUT_FILENO);
  ClosePipePair(to_child);
  ClosePipePair(from_child);

  ::execvp(cmd, argv);
  // execvp only returns on failure. Stay strictly async-signal-safe after
  // fork() (no heap allocation or mutexes).
  static constexpr char kExecErrJson[] =
      "{\"level\":\"error\",\"service\":\"agentflow\","
      "\"event\":\"mcp.attach\",\"msg\":\"MCP stdio execvp failed\"}\n";
  const ssize_t ignored =
      ::write(STDERR_FILENO, kExecErrJson, sizeof(kExecErrJson) - 1);
  (void)ignored;
  ::_exit(127);
}

}  // namespace

McpStdioTransport::McpStdioTransport(const proto::McpServerSpec& spec,
                                     asio::io_context& io,
                                     BrokenCallback on_broken)
    : spec_(spec), io_(io), on_broken_(std::move(on_broken)) {}

McpStdioTransport::~McpStdioTransport() { Shutdown(/*permanent=*/true); }

asio::awaitable<absl::Status> McpStdioTransport::Start() {
  if (spec_.command_or_url().empty()) {
    co_return absl::InvalidArgumentError(
        "STDIO McpServerSpec.command_or_url is empty");
  }

  int to_child[2] = {-1, -1};
  int from_child[2] = {-1, -1};
  if (::pipe(to_child) < 0 || ::pipe(from_child) < 0) {
    const int err = errno;
    ClosePipePair(to_child);
    ClosePipePair(from_child);
    co_return absl::InternalError(
        absl::StrCat("pipe() failed: ", std::strerror(err)));
  }

  // Prepare argv before fork() so the child performs zero heap allocations.
  std::vector<std::string> argv_storage;
  argv_storage.reserve(static_cast<std::size_t>(spec_.args_size()) + 1);
  argv_storage.push_back(spec_.command_or_url());
  for (const auto& arg : spec_.args()) {
    argv_storage.push_back(arg);
  }
  std::vector<char*> argv;
  argv.reserve(argv_storage.size() + 1);
  for (auto& s : argv_storage) {
    argv.push_back(s.data());
  }
  argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    const int err = errno;
    ClosePipePair(to_child);
    ClosePipePair(from_child);
    co_return absl::InternalError(
        absl::StrCat("fork() failed: ", std::strerror(err)));
  }
  if (pid == 0) {
    ExecChildProcess(argv_storage[0].c_str(), argv.data(), to_child,
                     from_child);
  }

  // Parent: close child's ends of the pipes and bind descriptors to io_context.
  ::close(to_child[0]);
  ::close(from_child[1]);
  child_pid_ = pid;
  child_in_ =
      std::make_unique<asio::posix::stream_descriptor>(io_, to_child[1]);
  child_out_ =
      std::make_unique<asio::posix::stream_descriptor>(io_, from_child[0]);

  const uint64_t gen = ++generation_;
  asio::co_spawn(
      io_,
      [self = shared_from_this(), gen]() -> asio::awaitable<void> {
        co_await self->ReadLoop(gen);
      },
      asio::detached);
  co_return absl::OkStatus();
}

asio::awaitable<absl::StatusOr<json>> McpStdioTransport::SendRequest(
    std::string method, json params, const CancelToken& cancel,
    const McpCallContext& /*context*/) {
  if (!child_in_) {
    co_return absl::FailedPreconditionError("MCP client not connected");
  }

  const int64_t id = next_id_++;
  const uint64_t gen = generation_;
  auto ch = std::make_shared<RespChannel>(io_, 1);
  pending_[id] = ch;

  // Wire cancellation to closing the per-request channel + best-effort
  // notify the server. The OnCancel callback may run on any thread (per
  // CancelSource semantics), so post onto our io_context. Scoped registration
  // prevents completed calls from pinning the transport on a shared token.
  auto cancel_reg = cancel.OnCancelScoped([weak = weak_from_this(), id, gen]() {
    if (auto self = weak.lock()) {
      asio::post(self->io_, [self, id, gen]() {
        if (self->generation_ != gen) return;
        auto it = self->pending_.find(id);
        if (it == self->pending_.end()) return;
        auto resp_ch = std::move(it->second);
        self->pending_.erase(it);
        resp_ch->close();
        self->SendNotificationNow(
            "notifications/cancelled",
            {{"requestId", id}, {"reason", "client cancelled"}});
      });
    }
  });

  json msg = {
      {"jsonrpc", kMcpJsonRpcVersion},
      {"id", id},
      {"method", std::move(method)},
      {"params", std::move(params)},
  };
  WriteLine(msg.dump());

  auto [ec, payload] =
      co_await ch->async_receive(asio::as_tuple(asio::use_awaitable));
  cancel_reg.Reset();
  if (ec) {
    if (generation_ == gen) {
      pending_.erase(id);
    }
    if (ec == asio::error::operation_aborted ||
        ec == asio::experimental::error::channel_cancelled ||
        cancel.IsCancelled() || shutdown_) {
      co_return absl::CancelledError("MCP call cancelled");
    }
    co_return absl::UnavailableError(
        absl::StrCat("MCP transport error: ", ec.message()));
  }
  if (const auto* err = JsonField(payload, "error")) {
    if (!err->is_object()) {
      co_return absl::InternalError(
          absl::StrCat("MCP error field is not an object: ", err->dump()));
    }
    co_return absl::InternalError(
        absl::StrCat("MCP error ", JsonInt64Opt(*err, "code").value_or(-1),
                     ": ", JsonStringView(*err, "message")));
  }
  if (const auto* result = JsonField(payload, "result")) {
    co_return *result;
  }
  co_return json::object();
}

asio::awaitable<absl::Status> McpStdioTransport::SendNotification(
    std::string method, json params, const CancelToken& /*cancel*/) {
  SendNotificationNow(std::move(method), std::move(params));
  co_return absl::OkStatus();
}

void McpStdioTransport::SetInboundEventHandler(InboundEventHandler handler) {
  inbound_event_handler_ = std::move(handler);
}

void McpStdioTransport::Shutdown(bool permanent) {
  if (permanent) shutdown_ = true;
  ++generation_;
  if (child_in_) {
    child_in_->close();
    child_in_.reset();
  }
  if (child_out_) {
    child_out_->close();
    child_out_.reset();
  }
  read_buf_.consume(read_buf_.size());
  write_queue_.clear();
  write_active_ = false;
  FailPending();
  ReapChild();
}

void McpStdioTransport::SendNotificationNow(std::string method, json params) {
  if (!child_in_) return;
  json msg = {
      {"jsonrpc", kMcpJsonRpcVersion},
      {"method", std::move(method)},
      {"params", std::move(params)},
  };
  WriteLine(msg.dump());
}

void McpStdioTransport::WriteLine(std::string line) {
  line.push_back('\n');
  write_queue_.push_back(std::move(line));
  if (!write_active_) PumpWriter(generation_);
}

void McpStdioTransport::PumpWriter(uint64_t generation) {
  if (generation != generation_ || write_queue_.empty() || !child_in_) {
    write_active_ = false;
    return;
  }
  write_active_ = true;
  auto self = shared_from_this();
  auto& front = write_queue_.front();
  asio::async_write(
      *child_in_, asio::buffer(front),
      [self, generation](const asio::error_code& ec, std::size_t) {
        if (generation != self->generation_) return;
        self->write_queue_.pop_front();
        if (ec) {
          self->write_active_ = false;
          self->FailPending();
          if (self->on_broken_) self->on_broken_();
          return;
        }
        self->PumpWriter(generation);
      });
}

asio::awaitable<void> McpStdioTransport::ReadLoop(uint64_t generation) {
  while (generation == generation_ && child_out_) {
    auto [ec, n] = co_await asio::async_read_until(
        *child_out_, read_buf_, '\n', asio::as_tuple(asio::use_awaitable));
    (void)n;
    if (generation != generation_) co_return;
    if (ec) {
      FailPending();
      if (on_broken_) on_broken_();
      co_return;
    }
    std::istream is(&read_buf_);
    std::string line;
    std::getline(is, line);
    if (line.empty()) continue;
    auto parsed = json::parse(line, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_discarded()) {
      DispatchInbound(parsed);
    }
  }
}

void McpStdioTransport::DispatchInbound(const json& msg) {
  if (!msg.is_object()) return;
  const auto* id_field = JsonField(msg, "id");
  if (id_field == nullptr || id_field->is_null()) {
    DispatchMcpNotification(msg, inbound_event_handler_);
    return;
  }
  const auto id = JsonInt64Opt(msg, "id");
  if (!id.has_value()) return;  // protocol violation; drop
  auto it = pending_.find(*id);
  if (it == pending_.end()) return;
  auto ch = std::move(it->second);
  pending_.erase(it);
  asio::error_code ec;
  ch->try_send(ec, msg);
}

void McpStdioTransport::FailPending() {
  for (auto& [_, ch] : pending_) {
    ch->close();
  }
  pending_.clear();
}

void McpStdioTransport::ReapChild() {
  if (child_pid_ <= 0) return;
  ::kill(child_pid_, SIGTERM);
  int status = 0;
  const pid_t r = ::waitpid(child_pid_, &status, WNOHANG);
  if (r == 0) {
    ::kill(child_pid_, SIGKILL);
    ::waitpid(child_pid_, &status, 0);
  }
  child_pid_ = -1;
}

}  // namespace agentflow::mcp
