// agentflow/runtime/actor_scheduler.cc
#include "agentflow/runtime/actor_scheduler.h"

#include <algorithm>
#include <thread>
#include <utility>

#include <asio/post.hpp>

namespace agentflow::runtime {

std::size_t ActorScheduler::ResolveIoThreads(std::size_t requested) noexcept {
  if (requested > 0) return requested;
  const unsigned hw = std::thread::hardware_concurrency();
  return hw > 0 ? static_cast<std::size_t>(hw) : 1;
}

std::size_t ActorScheduler::ResolveBlockingThreads(
    std::size_t requested) noexcept {
  return requested > 0 ? requested : 1;
}

ActorScheduler::ActorScheduler(ActorSchedulerOptions options)
    : options_(options),
      resolved_io_threads_(ResolveIoThreads(options.io_threads)),
      resolved_blocking_threads_(
          ResolveBlockingThreads(options.blocking_threads)),
      io_context_(static_cast<int>(resolved_io_threads_)) {}

ActorScheduler::~ActorScheduler() { Stop(); }

absl::Status ActorScheduler::Start() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  const LifecycleState current = state_.load(std::memory_order_acquire);
  if (current == LifecycleState::kRunning) {
    return absl::FailedPreconditionError("ActorScheduler is already running");
  }
  if (current != LifecycleState::kIdle) {
    return absl::FailedPreconditionError(
        "ActorScheduler cannot be restarted after shutdown");
  }

  {
    std::lock_guard<std::mutex> submit_lock(blocking_submit_mu_);
    io_work_guard_.emplace(asio::make_work_guard(io_context_));
    blocking_pool_ =
        std::make_unique<asio::thread_pool>(resolved_blocking_threads_);
    state_.store(LifecycleState::kRunning, std::memory_order_release);
  }

  io_workers_.reserve(resolved_io_threads_);
  for (std::size_t i = 0; i < resolved_io_threads_; ++i) {
    io_workers_.emplace_back([this]() {
      for (;;) {
        try {
          io_context_.run();
          break;
        } catch (...) {
          if (io_context_.stopped()) break;
        }
      }
    });
  }

  return absl::OkStatus();
}

void ActorScheduler::Drain() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  const LifecycleState current = state_.load(std::memory_order_acquire);
  if (current == LifecycleState::kStopped) return;
  if (current == LifecycleState::kIdle) {
    state_.store(LifecycleState::kStopped, std::memory_order_release);
    return;
  }

  // Stop accepting new RunBlocking submissions before draining blocking_pool_.
  {
    std::lock_guard<std::mutex> submit_lock(blocking_submit_mu_);
    state_.store(LifecycleState::kDraining, std::memory_order_release);
  }

  // Drain blocking_pool_ first while io_work_guard_ is still alive so any
  // completed blocking tasks can post their continuations back to io_context_.
  if (blocking_pool_) {
    blocking_pool_->join();
  }

  // Release the work guard so io_context_ exits once all pending IO work
  // (including coroutines resumed by drained blocking tasks) finishes.
  io_work_guard_.reset();
  JoinIoWorkers(io_workers_);

  {
    std::lock_guard<std::mutex> submit_lock(blocking_submit_mu_);
    blocking_pool_.reset();
    state_.store(LifecycleState::kStopped, std::memory_order_release);
  }
}

void ActorScheduler::Stop() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  const LifecycleState current = state_.load(std::memory_order_acquire);
  if (current == LifecycleState::kStopped) return;
  if (current == LifecycleState::kIdle) {
    state_.store(LifecycleState::kStopped, std::memory_order_release);
    return;
  }

  {
    std::lock_guard<std::mutex> submit_lock(blocking_submit_mu_);
    state_.store(LifecycleState::kStopped, std::memory_order_release);
  }

  io_work_guard_.reset();
  io_context_.stop();
  if (blocking_pool_) {
    blocking_pool_->stop();
    blocking_pool_->join();
  }
  JoinIoWorkers(io_workers_);

  {
    std::lock_guard<std::mutex> submit_lock(blocking_submit_mu_);
    blocking_pool_.reset();
  }
}

bool ActorScheduler::IsRunning() const noexcept {
  return state_.load(std::memory_order_acquire) == LifecycleState::kRunning;
}

SchedulerStats ActorScheduler::Stats() const noexcept {
  return SchedulerStats{
      .io_threads = resolved_io_threads_,
      .blocking_threads = resolved_blocking_threads_,
      .pending_blocking_tasks =
          pending_blocking_tasks_.load(std::memory_order_relaxed),
      .active_blocking_tasks =
          active_blocking_tasks_.load(std::memory_order_relaxed),
      .rejected_blocking_tasks =
          rejected_blocking_tasks_.load(std::memory_order_relaxed),
      .running = IsRunning(),
  };
}

ActorStrand ActorScheduler::MakeStrand() {
  return asio::make_strand(io_context_);
}

absl::Status ActorScheduler::TrySubmitBlocking(std::function<void()> task) {
  std::lock_guard<std::mutex> submit_lock(blocking_submit_mu_);
  if (state_.load(std::memory_order_acquire) != LifecycleState::kRunning ||
      !blocking_pool_) {
    return absl::UnavailableError("ActorScheduler is not running");
  }

  const std::size_t in_flight =
      in_flight_blocking_tasks_.load(std::memory_order_acquire);
  if (options_.max_pending_blocking_tasks > 0 &&
      in_flight >= options_.max_pending_blocking_tasks) {
    rejected_blocking_tasks_.fetch_add(1, std::memory_order_relaxed);
    return absl::ResourceExhaustedError(
        "ActorScheduler BlockingPool queue limit reached");
  }

  in_flight_blocking_tasks_.fetch_add(1, std::memory_order_acq_rel);
  pending_blocking_tasks_.fetch_add(1, std::memory_order_relaxed);
  asio::post(*blocking_pool_, std::move(task));
  return absl::OkStatus();
}

void ActorScheduler::JoinIoWorkers(std::vector<std::thread>& workers) {
  const auto self_id = std::this_thread::get_id();
  for (auto& worker : workers) {
    if (!worker.joinable()) continue;
    if (worker.get_id() == self_id) {
      worker.detach();
    } else {
      worker.join();
    }
  }
  workers.clear();
}

}  // namespace agentflow::runtime
