#ifndef MINIACCEL_SRC_BACKENDS_KERNEL_KERNEL_DRIVER_BACKEND_HPP_
#define MINIACCEL_SRC_BACKENDS_KERNEL_KERNEL_DRIVER_BACKEND_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "backends/backend.hpp"

namespace miniaccel::internal {

class KernelDriverBackend : public IBackend {
 public:
  explicit KernelDriverBackend(std::string path = "/dev/mini_accel");
  ~KernelDriverBackend() noexcept override;

  Status initialize() override;
  BackendCapabilities capabilities() const override;
  Result<BackendContextHandle> createContext(const ContextConfig&) override;
  Status destroyContext(BackendContextHandle) override;
  Result<BackendBuffer> allocateBuffer(BackendContextHandle, size_t,
                                       size_t) override;
  void abandonBuffer(BackendBufferHandle, size_t) override;
  Status releaseBuffer(BackendBufferHandle) override;
  Result<void*> mapBuffer(BackendBufferHandle) override;
  Status unmapBuffer(BackendBufferHandle) override;
  Status submit(BackendContextHandle, const BackendCommand&,
                BackendTaskId*) override;
  Status pollCompletions(std::vector<BackendCompletion>&,
                         int timeout_ms) override;
  Status acknowledgeCompletion(BackendTaskId id) override;
  Status prepareShutdown() override;
  void interruptPoll() noexcept override;
  void shutdown() noexcept override;

 protected:
  // Test doubles can supply driver responses without Linux ABI types.
  struct Allocation {
    uint32_t context, handle;
    size_t size, length;
    uint64_t offset{};
    void* address{};
    size_t maps{};
    bool retry{};
  };
  virtual int Allocate(int, Allocation&);
  virtual int Free(int, const Allocation&);
  virtual int Map(int, Allocation&);
  virtual int Unmap(const Allocation&);
  struct Query {
    uint32_t version, contexts, inflight, depth;
    uint64_t bits;
  };
  struct Record {
    uint32_t handle;
    uint64_t sequence;
    TaskState state;
    uint32_t error;
    uint64_t timestamp;
  };
  using Batch = std::array<Record, 32>;
  virtual int OpenDevice();
  virtual int WaitReadable(int fd, int wake, int timeout);
  virtual int SubmitJob(int fd, uint32_t handle, const BackendCommand& command,
                        uint64_t* sequence);
  virtual int ReadRecords(int fd, Batch* records, size_t* count);
  virtual int Reap(int fd, uint32_t handle, uint64_t sequence);
  virtual int CheckTerminal(int fd, uint32_t handle, uint64_t sequence);
  virtual int QueryDevice(int fd, Query* out);
  virtual int Create(int fd, uint32_t inflight, uint32_t* handle);
  virtual int Destroy(int fd, uint32_t handle);

 private:
  std::vector<Allocation> buffers_;
  struct File {
    explicit File(int value = -1) : fd(value) {}
    ~File();
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    int fd;
  };

  struct Job {
    BackendTaskId id;
    uint32_t handle;
    uint64_t sequence;
    bool delivered;
    bool retry;
  };
  Status DestroyLocked(BackendContextHandle handle);
  Status ReapLocked(const Job& job);

  const std::string path_;
  mutable std::mutex mutex_;
  std::vector<Job> jobs_;
  BackendTaskId next_id_ = 1;
  // Serialize fd replacement with shutdown. reader_ pins this open instance
  // across blocking poll/read; mutex_ is only used for registry operations.
  std::mutex lifecycle_;
  std::mutex reader_;
  File wake_;
  bool stopping_ = false;
  bool faulted_ = false;
  File file_;
  Query limits_{};
  std::vector<uint32_t> contexts_;
  BackendCapabilities capabilities_{};
};

}  // namespace miniaccel::internal

#endif  // MINIACCEL_SRC_BACKENDS_KERNEL_KERNEL_DRIVER_BACKEND_HPP_
