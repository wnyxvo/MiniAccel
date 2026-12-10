#pragma once
#include <condition_variable>
#include <cstdint>
#include <mutex>

#include "miniaccel/task.hpp"
namespace miniaccel::internal {
struct TaskTimes {
  uint64_t accepted_ns{};
  uint64_t ready_ns{};
  uint64_t backend_submit_ns{};
  uint64_t backend_complete_ns{};
  uint64_t terminal_ns{};
};

uint64_t steadyNowNs() noexcept;

class TokenAllocator {
 public:
  TokenAllocator(uint64_t context, uint32_t generation, uint64_t first = 1)
      : context_(context), generation_(generation), next_(first) {}
  Result<TaskToken> allocate();

 private:
  std::mutex mutex_;
  uint64_t context_;
  uint32_t generation_;
  uint64_t next_;
};
class TaskRecord {
 public:
  explicit TaskRecord(TaskToken token)
      : result_{token, TaskState::Created, {}} {}
  Status transition(TaskState next, Status status = {},
                    bool backend_cancel_confirmed = false);
  // A scheduler-only marker has no Backend submission.
  Status completeMarker();
  void markAccepted();
  void markReady();
  void markBackendSubmit(uint64_t timestamp);
  void markBackendComplete(uint64_t timestamp);
  TaskTimes times() const;
  TaskResult query() const;
  Result<TaskResult> wait(uint32_t timeout_ms);

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  TaskResult result_;
  TaskTimes times_;
};
}  // namespace miniaccel::internal
