// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/core/cancel.h
#ifndef AGENTFLOW_CORE_CANCEL_H_
#define AGENTFLOW_CORE_CANCEL_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include <asio/awaitable.hpp>

namespace agentflow {

class CancelSource;
class CancelToken;

// Move-only RAII guard that automatically deregisters a callback installed via
// CancelToken::OnCancelScoped when destroyed or Reset().
class CancelRegistration {
 public:
  CancelRegistration() = default;
  ~CancelRegistration();

  CancelRegistration(const CancelRegistration&) = delete;
  CancelRegistration& operator=(const CancelRegistration&) = delete;
  CancelRegistration(CancelRegistration&& other) noexcept;
  CancelRegistration& operator=(CancelRegistration&& other) noexcept;

  void Reset() noexcept;

 private:
  friend class CancelToken;
  CancelRegistration(std::weak_ptr<void> state_ref, std::uint64_t id) noexcept;

  std::weak_ptr<void> state_ref_;
  std::uint64_t id_ = 0;
};

class CancelToken {
 public:
  CancelToken() = default;
  // Returns true if this token is attached to a CancelSource.
  [[nodiscard]] bool IsCancellable() const noexcept { return state_ != nullptr; }
  [[nodiscard]] bool IsCancelled() const noexcept;
  void OnCancel(std::function<void()> cb) const;
  [[nodiscard]] CancelRegistration OnCancelScoped(
      std::function<void()> cb) const;
  asio::awaitable<void> WaitCancelled() const;

 private:
  friend class CancelSource;
  friend class CancelRegistration;
  struct CallbackEntry {
    std::uint64_t id = 0;
    std::function<void()> cb;
  };
  struct State {
    std::atomic<bool> cancelled{false};
    std::mutex mu;
    std::uint64_t next_id = 1;
    std::vector<CallbackEntry> on_cancel_cbs;
  };
  explicit CancelToken(std::shared_ptr<State> state) : state_(std::move(state)) {}
  std::shared_ptr<State> state_;
};

class CancelSource {
 public:
  CancelSource();
  [[nodiscard]] CancelToken Token() const { return CancelToken(state_); }
  void Cancel();
  [[nodiscard]] bool IsCancelled() const noexcept;

 private:
  std::shared_ptr<CancelToken::State> state_;
};

}  // namespace agentflow

#endif  // AGENTFLOW_CORE_CANCEL_H_
