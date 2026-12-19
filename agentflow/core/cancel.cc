// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/core/cancel.cc
#include "agentflow/core/cancel.h"

#include <chrono>
#include <utility>

#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

namespace agentflow {

CancelRegistration::CancelRegistration(std::weak_ptr<void> state_ref,
                                       std::uint64_t id) noexcept
    : state_ref_(std::move(state_ref)), id_(id) {}

CancelRegistration::~CancelRegistration() { Reset(); }

CancelRegistration::CancelRegistration(CancelRegistration&& other) noexcept
    : state_ref_(std::move(other.state_ref_)), id_(other.id_) {
  other.id_ = 0;
}

CancelRegistration& CancelRegistration::operator=(
    CancelRegistration&& other) noexcept {
  if (this != &other) {
    Reset();
    state_ref_ = std::move(other.state_ref_);
    id_ = other.id_;
    other.id_ = 0;
  }
  return *this;
}

void CancelRegistration::Reset() noexcept {
  if (id_ == 0) return;
  const std::uint64_t target_id = id_;
  id_ = 0;
  auto locked_void = state_ref_.lock();
  state_ref_.reset();
  if (!locked_void) return;
  auto state = std::static_pointer_cast<CancelToken::State>(locked_void);
  // Destroy the removed callback outside state->mu to prevent reentrancy
  // deadlocks if the callback's captures touch this CancelToken/CancelSource.
  std::function<void()> removed_cb;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    auto& cbs = state->on_cancel_cbs;
    for (auto it = cbs.begin(); it != cbs.end(); ++it) {
      if (it->id == target_id) {
        removed_cb = std::move(it->cb);
        cbs.erase(it);
        break;
      }
    }
  }
}

CancelSource::CancelSource() : state_(std::make_shared<CancelToken::State>()) {}

void CancelSource::Cancel() {
  std::vector<CancelToken::CallbackEntry> to_fire;
  {
    std::lock_guard<std::mutex> lock(state_->mu);
    bool already = state_->cancelled.exchange(true);
    if (already) return;
    to_fire = std::move(state_->on_cancel_cbs);
    state_->on_cancel_cbs.clear();
  }
  for (auto& entry : to_fire) {
    if (entry.cb) entry.cb();
  }
}

bool CancelSource::IsCancelled() const noexcept {
  return state_->cancelled.load();
}

bool CancelToken::IsCancelled() const noexcept {
  return state_ && state_->cancelled.load();
}

void CancelToken::OnCancel(std::function<void()> cb) const {
  if (!state_) return;
  bool already = false;
  {
    std::lock_guard<std::mutex> lock(state_->mu);
    if (state_->cancelled.load()) {
      already = true;
    } else {
      const std::uint64_t id = state_->next_id++;
      state_->on_cancel_cbs.push_back(
          CallbackEntry{.id = id, .cb = std::move(cb)});
    }
  }
  if (already && cb) cb();
}

CancelRegistration CancelToken::OnCancelScoped(std::function<void()> cb) const {
  if (!state_) return {};
  bool already = false;
  std::uint64_t id = 0;
  {
    std::lock_guard<std::mutex> lock(state_->mu);
    if (state_->cancelled.load()) {
      already = true;
    } else {
      id = state_->next_id++;
      state_->on_cancel_cbs.push_back(
          CallbackEntry{.id = id, .cb = std::move(cb)});
    }
  }
  if (already) {
    if (cb) cb();
    return {};
  }
  return CancelRegistration(std::static_pointer_cast<void>(state_), id);
}

// Polling implementation: lightweight and avoids cross-executor wakeup
// complexity in P1. Refined to event-driven in a later iteration if the 50 ms
// latency becomes a problem.
asio::awaitable<void> CancelToken::WaitCancelled() const {
  if (!state_) co_return;
  auto executor = co_await asio::this_coro::executor;
  asio::steady_timer timer(executor);
  while (!state_->cancelled.load()) {
    timer.expires_after(std::chrono::milliseconds(50));
    co_await timer.async_wait(asio::use_awaitable);
  }
  co_return;
}

}  // namespace agentflow
