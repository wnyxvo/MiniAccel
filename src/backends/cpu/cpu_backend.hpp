#pragma once
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "backends/backend.hpp"
#include "core/thread_pool.hpp"
namespace miniaccel::internal {
class CpuBackend final : public IBackend {
 public:
  explicit CpuBackend(size_t workers = ThreadPool::default_workers(),
                      size_t queue_capacity = 256,
                      size_t completion_capacity = 1024);
  ~CpuBackend() noexcept override;
  Status initialize() override;
  BackendCapabilities capabilities() const override;
  Result<BackendContextHandle> createContext(const ContextConfig&) override;
  Status destroyContext(BackendContextHandle) override;
  Result<BackendBuffer> allocateBuffer(BackendContextHandle, size_t,
                                       size_t) override;
  Status releaseBuffer(BackendBufferHandle) override;
  Result<void*> mapBuffer(BackendBufferHandle) override;
  Status unmapBuffer(BackendBufferHandle) override;
  Status submit(BackendContextHandle, const BackendCommand&,
                BackendTaskId*) override;
  Status pollCompletions(std::vector<BackendCompletion>&,
                         int timeout_ms) override;
  void shutdown() noexcept override;
#ifndef NDEBUG
  void failNextExecutionForTest() noexcept { fail_next_.store(true); }
  void pauseExecutionsForTest();
  void resumeExecutionsForTest();
  void pauseDelaysForTest();
  void resumeDelaysForTest();
  uint64_t queueFullCountForTest() const noexcept {
    return queue_full_count_.load();
  }
#endif
 private:
  struct Context {
    size_t inflight{};
    size_t limit{};
  };
  struct Buffer;
  struct Slot {
    bool used{}, done{};
    BackendCompletion completion{};
  };
  void complete(size_t, BackendContextHandle, Status) noexcept;
  size_t worker_count_, queue_capacity_;
  mutable std::mutex mutex_;
  std::mutex shutdown_mutex_;
  std::condition_variable completion_cv_;
  std::unique_ptr<ThreadPool> pool_;
  std::vector<Slot> slots_;
  // Under mutex_: each slot is on the free stack, reserved, or in the FIFO.
  std::vector<size_t> free_, ready_;
  size_t free_count_, head_{}, tail_{}, ready_count_{};
#ifdef MINIACCEL_SLOT_STATS
  uint64_t probes_{}, batches_{}, drained_{}, service_ns_{};
#endif
  std::unordered_map<uint64_t, Context> contexts_;
  std::unordered_map<uint64_t, std::shared_ptr<Buffer>> buffers_;
  uint64_t next_context_{1}, next_buffer_{1}, next_task_{1};
  bool initialized_{false}, stopping_{false}, stopped_{false};
#ifndef NDEBUG
  std::atomic<bool> fail_next_{false};
  std::atomic<uint64_t> queue_full_count_{0};
  std::mutex test_mutex_;
  std::condition_variable test_cv_;
  bool test_paused_{false};
  bool test_delays_paused_{false};
#endif
};
}  // namespace miniaccel::internal
