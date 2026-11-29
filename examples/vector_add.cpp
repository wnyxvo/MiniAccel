#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "backends/cpu/cpu_backend.hpp"
#include "core/task_state.hpp"

using miniaccel::Status;
using miniaccel::StatusCode;
using miniaccel::TaskState;
using miniaccel::TaskToken;
using miniaccel::internal::BackendCommand;
using miniaccel::internal::BackendCompletion;
using miniaccel::internal::BackendContextHandle;
using miniaccel::internal::BackendTaskId;
using miniaccel::internal::CpuBackend;
using miniaccel::internal::Opcode;
using miniaccel::internal::TaskRecord;
using miniaccel::internal::TokenAllocator;

namespace {

const char* stateName(TaskState state) noexcept {
  switch (state) {
    case TaskState::Created:
      return "Created";
    case TaskState::WaitingDependencies:
      return "WaitingDependencies";
    case TaskState::Ready:
      return "Ready";
    case TaskState::Submitted:
      return "Submitted";
    case TaskState::Completed:
      return "Completed";
    case TaskState::Failed:
      return "Failed";
    case TaskState::Canceled:
      return "Canceled";
  }
  return "Unknown";
}

class M0CompletionRouter {
 public:
  explicit M0CompletionRouter(CpuBackend& backend)
      : backend_(backend), poller_([this] { run(); }) {}

  ~M0CompletionRouter() noexcept { stop(); }

  Status registerSubmitted(BackendTaskId id,
                           std::shared_ptr<TaskRecord> record) {
    auto s = record->transition(TaskState::Submitted);
    if (!s.ok()) return s;

    BackendCompletion comp;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = early_.find(id);
      if (it == early_.end()) {
        pending_.emplace(id, std::move(record));
        return {};
      }
      comp = std::move(it->second);
      early_.erase(it);
      completed_ns_[id] = comp.completed_ns;
    }
    return record->transition(comp.state, std::move(comp.status));
  }

  uint64_t completedNs(BackendTaskId id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = completed_ns_.find(id);
    return it == completed_ns_.end() ? 0 : it->second;
  }

  void stop() noexcept {
    backend_.shutdown();
    if (poller_.joinable()) poller_.join();
  }

 private:
  void run() {
    std::vector<BackendCompletion> batch;
    for (;;) {
      batch.clear();
      auto status = backend_.pollCompletions(batch, 20);
      if (status.code == StatusCode::Timeout) continue;
      if (status.code == StatusCode::Closed || !status.ok()) break;

      std::vector<std::pair<std::shared_ptr<TaskRecord>, BackendCompletion>>
          ready;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& item : batch) {
          auto it = pending_.find(item.id);
          if (it != pending_.end()) {
            completed_ns_[item.id] = item.completed_ns;
            ready.emplace_back(std::move(it->second), std::move(item));
            pending_.erase(it);
          } else {
            early_.emplace(item.id, std::move(item));
          }
        }
      }
      for (auto& entry : ready) {
        (void)entry.first->transition(entry.second.state,
                                      std::move(entry.second.status));
      }
    }
  }

  CpuBackend& backend_;
  mutable std::mutex mutex_;
  std::unordered_map<BackendTaskId, std::shared_ptr<TaskRecord>> pending_;
  std::unordered_map<BackendTaskId, BackendCompletion> early_;
  std::unordered_map<BackendTaskId, uint64_t> completed_ns_;
  std::thread poller_;
};

}  // namespace

int main() {
  std::cout << "Hello MiniAccel! (Week 1 / M0 CPU Async VectorAdd Demo)\n";
  std::cout << "Note: Using M0 internal CpuBackend + TaskRecord "
               "(Public Stream/Event Runtime API is M3).\n";

  CpuBackend backend;
  if (auto s = backend.initialize(); !s.ok()) {
    std::cerr << "Backend initialize failed: " << s.message << "\n";
    return 1;
  }

  const auto caps = backend.capabilities();
  if (!caps.supports(Opcode::Delay) || !caps.supports(Opcode::VectorAdd)) {
    std::cerr << "CpuBackend missing required capabilities\n";
    return 1;
  }

  auto ctx_res = backend.createContext({256, 16});
  if (!ctx_res.ok()) {
    std::cerr << "createContext failed: " << ctx_res.status().message << "\n";
    return 1;
  }
  const BackendContextHandle ctx = ctx_res.value();

  constexpr size_t kElements = 1024;
  constexpr size_t kBytes = kElements * sizeof(float);

  auto buf_a = backend.allocateBuffer(ctx, kBytes, 64);
  auto buf_b = backend.allocateBuffer(ctx, kBytes, 64);
  auto buf_c = backend.allocateBuffer(ctx, kBytes, 64);
  if (!buf_a.ok() || !buf_b.ok() || !buf_c.ok()) {
    std::cerr << "allocateBuffer failed\n";
    return 1;
  }

  std::vector<float> expected(kElements);
  {
    auto map_a = backend.mapBuffer(buf_a.value().handle);
    auto map_b = backend.mapBuffer(buf_b.value().handle);
    if (!map_a.ok() || !map_b.ok()) {
      std::cerr << "mapBuffer failed\n";
      return 1;
    }
    auto* a = static_cast<float*>(map_a.value());
    auto* b = static_cast<float*>(map_b.value());
    for (size_t i = 0; i < kElements; ++i) {
      a[i] = static_cast<float>(i) * 0.25f + 1.0f;
      b[i] = static_cast<float>(i) * -0.125f + 2.5f;
      expected[i] = a[i] + b[i];
    }
    (void)backend.unmapBuffer(buf_a.value().handle);
    (void)backend.unmapBuffer(buf_b.value().handle);
  }

  TokenAllocator tokens(1, 1);
  M0CompletionRouter router(backend);

  // 1. Submit an asynchronous Delay task to observe non-blocking Timeout.
  {
    auto token = tokens.allocate().value();
    auto delay_record = std::make_shared<TaskRecord>(token);
    (void)delay_record->transition(TaskState::WaitingDependencies);
    (void)delay_record->transition(TaskState::Ready);

    BackendCommand delay_cmd;
    delay_cmd.opcode = Opcode::Delay;
    delay_cmd.delay_ms = 20;
    BackendTaskId delay_id = 0;
    if (auto s = backend.submit(ctx, delay_cmd, &delay_id); !s.ok()) {
      std::cerr << "Delay submit failed: " << s.message << "\n";
      return 1;
    }
    if (auto s = router.registerSubmitted(delay_id, delay_record); !s.ok()) {
      std::cerr << "Delay register failed: " << s.message << "\n";
      return 1;
    }

    auto probe = delay_record->wait(0);
    if (!probe.ok() && probe.status().code == StatusCode::Timeout) {
      std::cout << "[Delay] wait(0) returned Timeout; state stays "
                << stateName(delay_record->query().state) << "\n";
    }
    auto done = delay_record->wait(5000);
    if (!done.ok() || done.value().state != TaskState::Completed) {
      std::cerr << "Delay did not complete\n";
      return 1;
    }
    std::cout << "[Delay] token={" << done.value().token.context_id << ","
              << done.value().token.generation << ","
              << done.value().token.sequence
              << "} state=" << stateName(done.value().state) << "\n";
  }

  // 2. Submit asynchronous VectorAdd task and wait for completion.
  auto vec_token = tokens.allocate().value();
  auto vec_record = std::make_shared<TaskRecord>(vec_token);
  (void)vec_record->transition(TaskState::WaitingDependencies);
  (void)vec_record->transition(TaskState::Ready);

  BackendCommand vec_cmd;
  vec_cmd.opcode = Opcode::VectorAdd;
  vec_cmd.buffers = {buf_a.value().handle, buf_b.value().handle,
                     buf_c.value().handle};
  vec_cmd.bytes = kBytes;

  const auto submit_start = std::chrono::steady_clock::now();
  BackendTaskId vec_id = 0;
  if (auto s = backend.submit(ctx, vec_cmd, &vec_id); !s.ok()) {
    std::cerr << "VectorAdd submit failed: " << s.message << "\n";
    return 1;
  }
  if (auto s = router.registerSubmitted(vec_id, vec_record); !s.ok()) {
    std::cerr << "VectorAdd register failed: " << s.message << "\n";
    return 1;
  }

  auto vec_result = vec_record->wait(5000);
  const auto wait_done = std::chrono::steady_clock::now();
  if (!vec_result.ok() || vec_result.value().state != TaskState::Completed) {
    std::cerr << "VectorAdd failed\n";
    return 1;
  }

  // 3. Verify output against CPU reference implementation.
  auto map_c = backend.mapBuffer(buf_c.value().handle);
  if (!map_c.ok()) {
    std::cerr << "mapBuffer(C) failed: " << map_c.status().message << "\n";
    return 1;
  }
  const auto* c = static_cast<const float*>(map_c.value());
  float max_abs_err = 0.0f;
  for (size_t i = 0; i < kElements; ++i) {
    const float err = std::fabs(c[i] - expected[i]);
    const float tol = 1e-6f + 1e-5f * std::fabs(expected[i]);
    if (err > tol) {
      std::cerr << "Mismatch at index " << i << ": actual=" << c[i]
                << " expected=" << expected[i] << "\n";
      (void)backend.unmapBuffer(buf_c.value().handle);
      return 1;
    }
    if (err > max_abs_err) max_abs_err = err;
  }
  (void)backend.unmapBuffer(buf_c.value().handle);

  const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                              wait_done - submit_start)
                              .count();
  std::cout << "[VectorAdd] token={" << vec_result.value().token.context_id
            << "," << vec_result.value().token.generation << ","
            << vec_result.value().token.sequence << "} backend_id=" << vec_id
            << " state=" << stateName(vec_record->query().state)
            << " elements=" << kElements << " max_abs_err=" << max_abs_err
            << " elapsed_us=" << elapsed_us
            << " completed_ns=" << router.completedNs(vec_id) << "\n";

  // 4. Release resources and shut down cleanly.
  if (!backend.releaseBuffer(buf_a.value().handle).ok() ||
      !backend.releaseBuffer(buf_b.value().handle).ok() ||
      !backend.releaseBuffer(buf_c.value().handle).ok() ||
      !backend.destroyContext(ctx).ok()) {
    std::cerr << "Cleanup failed\n";
    return 1;
  }
  router.stop();
  std::cout << "VectorAdd demo PASSED.\n";
  return 0;
}
