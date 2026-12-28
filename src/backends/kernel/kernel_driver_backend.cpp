#include "backends/kernel/kernel_driver_backend.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <limits>
#include <new>
#include <utility>

#include "miniaccel_uapi.h"

namespace miniaccel::internal {
namespace {

Status DriverError(const char* operation, int error, bool opening = false) {
  StatusCode code = StatusCode::IoError;
  switch (error) {
    case ENOENT:
      code =
          opening ? StatusCode::BackendUnavailable : StatusCode::InvalidHandle;
      break;
    case ENODEV:
    case ENXIO:
    case EBADF:
    case ESHUTDOWN:
      code = StatusCode::BackendUnavailable;
      break;
    case EBUSY:
      code = StatusCode::Busy;
      break;
    case EINVAL:
      code = StatusCode::InvalidArgument;
      break;
    case ENOMEM:
      code = StatusCode::OutOfMemory;
      break;
    case EOPNOTSUPP:
      code = StatusCode::Unsupported;
      break;
  }
  return {code, std::string(operation) + " errno=" + std::to_string(error)};
}

Status Unsupported() {
  return {StatusCode::Unsupported, "unsupported kernel operation"};
}

}  // namespace

KernelDriverBackend::File::~File() {
  if (fd >= 0) close(fd);
}

KernelDriverBackend::KernelDriverBackend(std::string path)
    : path_(std::move(path)) {}

KernelDriverBackend::~KernelDriverBackend() noexcept { shutdown(); }

int KernelDriverBackend::QueryDevice(int fd, Query* out) {
  ma_device_query req{};
  if (ioctl(fd, MA_IOCTL_DEVICE_QUERY, &req) < 0) return errno;
  if (req.reserved[0] || req.reserved[1]) return EPROTO;
  *out = {req.abi_version, req.max_contexts, req.max_inflight,
          req.max_queue_depth, req.capability_bits};
  return 0;
}

int KernelDriverBackend::OpenDevice() {
  return open(path_.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK);
}

Status KernelDriverBackend::initialize() {
  std::lock_guard<std::mutex> lifecycle(lifecycle_);
  std::lock_guard<std::mutex> lock(mutex_);
  if (file_.fd >= 0) return {};
  File pending(OpenDevice());
  if (pending.fd < 0) return DriverError("open", errno, true);
  Query query{};
  if (int error = QueryDevice(pending.fd, &query))
    return DriverError("DEVICE_QUERY", error);
  if (query.version != MA_UAPI_VERSION)
    return {StatusCode::BackendUnavailable, "incompatible driver ABI"};
  if (!query.contexts || !query.inflight || query.inflight > 16 ||
      !query.depth || query.depth > 256 || query.inflight > query.depth)
    return {StatusCode::IoError, "invalid driver capacity"};
  // Never expose an unknown driver bit as a CPU opcode.
  BackendCapabilities caps{};
  if (query.bits & MA_CAP_NOP)
    caps.opcode_bits |= opcodeCapabilityBit(Opcode::Nop);
  if (query.bits & MA_CAP_DELAY)
    caps.opcode_bits |= opcodeCapabilityBit(Opcode::Delay);
  if (!caps.supports(Opcode::Nop) || !caps.supports(Opcode::Delay))
    return {StatusCode::BackendUnavailable, "missing v1 NOP/DELAY capability"};
  File wake(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  if (wake.fd < 0) return DriverError("eventfd", errno);
  std::swap(wake_.fd, wake.fd);
  stopping_ = faulted_ = false;
  limits_ = query;
  capabilities_ = caps;
  std::swap(file_.fd, pending.fd);
  return {};
}

BackendCapabilities KernelDriverBackend::capabilities() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return capabilities_;
}

int KernelDriverBackend::Create(int fd, uint32_t inflight, uint32_t* handle) {
  ma_context_create req{};
  req.requested_max_inflight = inflight;
  if (ioctl(fd, MA_IOCTL_CREATE_CONTEXT, &req) < 0) return errno;
  *handle = req.context_handle;
  return 0;
}

int KernelDriverBackend::Destroy(int fd, uint32_t handle) {
  ma_context_destroy req{};
  req.context_handle = handle;
  return ioctl(fd, MA_IOCTL_DESTROY_CONTEXT, &req) < 0 ? errno : 0;
}

Result<BackendContextHandle> KernelDriverBackend::createContext(
    const ContextConfig& config) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (file_.fd < 0 || stopping_)
    return Status{StatusCode::Closed, "backend closed"};
  if (faulted_)
    return Status{StatusCode::BackendUnavailable, "completion fault"};
  if (!config.max_pending_tasks || !config.max_inflight ||
      config.max_inflight > limits_.inflight)
    return Status{StatusCode::InvalidArgument, "invalid context limits"};

  // Reserve storage before CREATE. Publishing a valid handle cannot allocate.
  if (contexts_.size() >= limits_.contexts)
    return DriverError("CREATE_CONTEXT", ENOSPC);
  try {
    contexts_.push_back(0);
  } catch (const std::bad_alloc&) {
    return Status{StatusCode::OutOfMemory, "context registry allocation"};
  }
  uint32_t handle = 0;
  int error = Create(file_.fd, config.max_inflight, &handle);
  if (!error && (!handle || std::find(contexts_.begin(), contexts_.end(),
                                      handle) != contexts_.end()))
    error = EPROTO;
  if (error) {
    contexts_.pop_back();
    return DriverError("CREATE_CONTEXT", error);
  }
  contexts_.back() = handle;
  return static_cast<BackendContextHandle>(handle);
}

Status KernelDriverBackend::destroyContext(BackendContextHandle handle) {
  std::lock_guard<std::mutex> lock(mutex_);
  return DestroyLocked(handle);
}

Status KernelDriverBackend::prepareShutdown() {
  std::lock_guard<std::mutex> lock(mutex_);
  // A Context destructor cannot report failed cleanup. Its weak registration
  // can expire, but the driver handle stays here until DESTROY succeeds.
  while (!contexts_.empty()) {
    auto status = DestroyLocked(contexts_.back());
    if (!status.ok()) return status;
  }
  return {};
}

Status KernelDriverBackend::DestroyLocked(BackendContextHandle handle) {
  if (file_.fd < 0) return {StatusCode::Closed, "backend closed"};
  auto it = std::find(contexts_.begin(), contexts_.end(), handle);
  if (it == contexts_.end())
    return {StatusCode::InvalidHandle, "unknown context"};
  for (auto job = jobs_.begin(); job != jobs_.end();) {
    if (job->handle != handle) {
      ++job;
      continue;
    }
    if (!job->retry) return {StatusCode::Busy, "unacknowledged job"};
    auto status = ReapLocked(*job);
    if (!status.ok()) return status;
    job = jobs_.erase(job);
  }
  for (auto i = buffers_.begin(); i != buffers_.end();) {
    if (i->context != handle) {
      ++i;
      continue;
    }
    if (!i->retry) return {StatusCode::Busy, "live buffer"};
    if (i->maps) {
      if (int e = Unmap(*i)) return DriverError("munmap", e);
      i->maps = 0;
      i->address = nullptr;
    }
    if (int e = Free(file_.fd, *i)) return DriverError("FREE_BUFFER", e);
    i = buffers_.erase(i);
  }
  if (int error = Destroy(file_.fd, *it))
    return DriverError("DESTROY_CONTEXT", error);
  contexts_.erase(it);
  return {};
}

int KernelDriverBackend::Allocate(int fd, Allocation& b) {
  ma_buffer_alloc r{b.context, 0, b.size, 0, {}};
  if (ioctl(fd, MA_IOCTL_ALLOC_BUFFER, &r) < 0) return errno;
  b.handle = r.buffer_handle;
  b.offset = r.mmap_offset;
  return 0;
}
int KernelDriverBackend::Free(int fd, const Allocation& b) {
  ma_buffer_free r{b.context, b.handle, {}};
  return ioctl(fd, MA_IOCTL_FREE_BUFFER, &r) < 0 ? errno : 0;
}
int KernelDriverBackend::Map(int fd, Allocation& b) {
  void* p =
      mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.offset);
  if (p == MAP_FAILED) return errno;
  b.address = p;
  return 0;
}
int KernelDriverBackend::Unmap(const Allocation& b) {
  return munmap(b.address, b.length) < 0 ? errno : 0;
}
Result<BackendBuffer> KernelDriverBackend::allocateBuffer(
    BackendContextHandle ctx, size_t size, size_t alignment) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (file_.fd < 0 || stopping_)
    return Status{StatusCode::Closed, "backend closed"};
  if (std::find(contexts_.begin(), contexts_.end(), ctx) == contexts_.end())
    return Status{StatusCode::InvalidHandle, "unknown context"};
  long page = sysconf(_SC_PAGESIZE);
  if (page <= 0 || !size || size > (16u << 20) || alignment < sizeof(void*) ||
      (alignment & (alignment - 1)) || page % alignment)
    return Status{StatusCode::InvalidArgument, "invalid size or alignment"};
  // Reserve before ioctl. Allocation is trivially copyable.
  try {
    buffers_.reserve(buffers_.size() + 1);
  } catch (const std::bad_alloc&) {
    return Status{StatusCode::OutOfMemory, "buffer registry"};
  }
  Allocation b{static_cast<uint32_t>(ctx), 0, size,
               (size + page - 1) / page * page};
  if (int e = Allocate(file_.fd, b)) {
    auto status = DriverError("ALLOC_BUFFER", e);
    if (e == ENOSPC) status.code = StatusCode::OutOfMemory;
    if (e == ENOTTY) status.code = StatusCode::Unsupported;
    return status;
  }
  if (!b.handle || !b.offset || b.offset % page ||
      b.offset > uint64_t(std::numeric_limits<off_t>::max()) - b.length) {
    if (int e = Free(file_.fd, b)) {
      b.retry = true;
      buffers_.push_back(b);
      return DriverError("FREE_BUFFER", e);
    }
    return Status{StatusCode::IoError, "invalid allocation reply"};
  }
  buffers_.push_back(b);
  return BackendBuffer{b.handle, size};
}
void KernelDriverBackend::abandonBuffer(BackendBufferHandle id, size_t) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto i = buffers_.begin(); i != buffers_.end(); ++i) {
    if (i->handle != id) continue;
    // DestroyLocked retries if the last owner's cleanup fails.
    i->retry = true;
    if (i->maps && Unmap(*i)) return;
    i->maps = 0;
    i->address = nullptr;
    if (!Free(file_.fd, *i)) buffers_.erase(i);
    return;
  }
}
Status KernelDriverBackend::releaseBuffer(BackendBufferHandle id) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto i = buffers_.begin(); i != buffers_.end(); ++i)
    if (i->handle == id) {
      if (i->maps) return {StatusCode::Busy, "mapped"};
      if (int e = Free(file_.fd, *i)) {
        i->retry = true;
        return DriverError("FREE_BUFFER", e);
      }
      buffers_.erase(i);
      return {};
    }
  return {StatusCode::InvalidHandle, "unknown buffer"};
}
Result<void*> KernelDriverBackend::mapBuffer(BackendBufferHandle id) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& b : buffers_)
    if (b.handle == id && !b.retry) {
      if (b.maps == SIZE_MAX) return Status{StatusCode::Busy, "mapping limit"};
      if (!b.maps)
        if (int e = Map(file_.fd, b))
          return Status{StatusCode::IoError, "mmap errno=" + std::to_string(e)};
      ++b.maps;
      return b.address;
    }
  return Status{StatusCode::InvalidHandle, "unknown buffer"};
}
Status KernelDriverBackend::unmapBuffer(BackendBufferHandle id) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& b : buffers_)
    if (b.handle == id) {
      if (!b.maps) return {StatusCode::InvalidArgument, "unmapped"};
      if (b.maps == 1) {
        if (int e = Unmap(b))
          return {StatusCode::IoError, "munmap errno=" + std::to_string(e)};
        b.address = nullptr;
      }
      --b.maps;
      return {};
    }
  return {StatusCode::InvalidHandle, "unknown buffer"};
}
int KernelDriverBackend::SubmitJob(int fd, uint32_t handle,
                                   const BackendCommand& cmd, uint64_t* seq) {
  ma_task_submit req{};
  req.context_handle = handle;
  req.opcode = cmd.opcode == Opcode::Nop ? MA_OP_NOP : MA_OP_DELAY;
  req.delay_ms = cmd.delay_ms;
  if (ioctl(fd, MA_IOCTL_SUBMIT_TASK, &req) < 0) return errno;
  *seq = req.task_sequence;
  return 0;
}

Status KernelDriverBackend::submit(BackendContextHandle handle,
                                   const BackendCommand& cmd,
                                   BackendTaskId* out) {
  if (!out) return {StatusCode::InvalidArgument, "missing output ID"};
  if (cmd.opcode != Opcode::Nop && cmd.opcode != Opcode::Delay)
    return Unsupported();
  if (!cmd.buffers.empty() || cmd.delay_ms > 1000 ||
      (cmd.opcode == Opcode::Nop && (cmd.delay_ms || cmd.bytes)))
    return {StatusCode::InvalidArgument, "invalid kernel command"};

  std::lock_guard<std::mutex> lock(mutex_);
  if (file_.fd < 0 || stopping_) return {StatusCode::Closed, "backend closed"};
  if (faulted_) return {StatusCode::BackendUnavailable, "completion fault"};
  auto it = std::find(contexts_.begin(), contexts_.end(), handle);
  if (it == contexts_.end())
    return {StatusCode::InvalidHandle, "unknown context"};
  if (!next_id_) return {StatusCode::InternalError, "backend IDs exhausted"};
  // Also bound records already read but awaiting Runtime confirmation.
  if (jobs_.size() >= 1024)
    return {StatusCode::QueueFull, "completion capacity"};
  try {
    jobs_.push_back({next_id_, *it, 0, false, false});
  } catch (const std::bad_alloc&) {
    return {StatusCode::OutOfMemory, "job registry"};
  }
  auto& pending = jobs_.back();
  if (int error = SubmitJob(file_.fd, *it, cmd, &pending.sequence)) {
    jobs_.pop_back();
    if (error == EAGAIN)
      return {StatusCode::QueueFull,
              "SUBMIT_TASK errno=" + std::to_string(error)};
    return DriverError("SUBMIT_TASK", error);
  }
  // No allocation after acceptance. A reader resolving the key takes mutex_.
  if (!pending.sequence ||
      std::any_of(jobs_.begin(), jobs_.end() - 1, [&](const Job& j) {
        return j.handle == handle && j.sequence == pending.sequence;
      })) {
    faulted_ = true;
    return {StatusCode::BackendUnavailable, "invalid accepted sequence"};
  }
  *out = next_id_++;
  return {};
}

int KernelDriverBackend::ReadRecords(int fd, Batch* records, size_t* count) {
  ma_completion_record raw[std::tuple_size<Batch>::value];
  ssize_t bytes = read(fd, raw, sizeof(raw));
  if (bytes < 0) return errno;
  if (!bytes || bytes % sizeof(raw[0])) return EPROTO;
  *count = bytes / sizeof(raw[0]);
  for (size_t i = 0; i < *count; ++i) {
    const auto& r = raw[i];
    TaskState state;
    switch (r.state) {
      case MA_TASK_COMPLETED:
        state = TaskState::Completed;
        break;
      case MA_TASK_FAILED:
        state = TaskState::Failed;
        break;
      case MA_TASK_CANCELED:
        state = TaskState::Canceled;
        break;
      default:
        state = TaskState::Created;  // Invalid on the completion channel.
    }
    if (r.reserved0) state = TaskState::Created;
    (*records)[i] = {r.context_handle, r.task_sequence, state, r.result_errno,
                     r.completed_ns};
  }
  return 0;
}

int KernelDriverBackend::WaitReadable(int fd, int wake, int timeout) {
  pollfd fds[] = {{fd, POLLIN, 0}, {wake, POLLIN, 0}};
  int n = poll(fds, 2, timeout);
  if (n < 0) return errno;
  if (!n) return ETIMEDOUT;
  if (fds[1].revents) return ESHUTDOWN;
  if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) return ENODEV;
  return (fds[0].revents & POLLIN) ? 0 : EIO;
}

Status KernelDriverBackend::pollCompletions(std::vector<BackendCompletion>& out,
                                            int timeout_ms) {
  using Clock = std::chrono::steady_clock;
  using Millis = std::chrono::milliseconds;
  std::lock_guard<std::mutex> reader(reader_);
  std::unique_lock<std::mutex> lock(mutex_);
  if (file_.fd < 0 || stopping_) return {StatusCode::Closed, "backend closed"};
  if (faulted_) return {StatusCode::BackendUnavailable, "completion fault"};
  const int fd = file_.fd;
  const int wake = wake_.fd;
  lock.unlock();

  Batch batch;
  try {
    out.reserve(out.size() + batch.size());
  } catch (const std::bad_alloc&) {
    return {StatusCode::OutOfMemory, "completion batch"};
  }
  const auto deadline = Clock::now() + Millis(timeout_ms);
  int timeout = timeout_ms;
  size_t count = 0;
  for (;;) {
    int error = WaitReadable(fd, wake, timeout);
    if (!error) error = ReadRecords(fd, &batch, &count);
    if (!error) break;
    if (error == ESHUTDOWN) return {StatusCode::Closed, "backend stopping"};
    if (error == ETIMEDOUT) return {StatusCode::Timeout, {}};
    if (error != EINTR && error != EAGAIN) {
      lock.lock();
      faulted_ = true;
      return DriverError("poll/read", error);
    }
    if (timeout_ms >= 0) {
      auto remaining = std::chrono::ceil<Millis>(deadline - Clock::now());
      if (remaining.count() <= 0) return {StatusCode::Timeout, {}};
      timeout = static_cast<int>(remaining.count());
    }
  }
  lock.lock();
  if (!count || count > batch.size()) {
    faulted_ = true;
    return {StatusCode::IoError, "invalid completion batch"};
  }
  const size_t original_size = out.size();
  for (size_t i = 0; i < count; ++i) {
    const auto& r = batch[i];
    auto job = std::find_if(jobs_.begin(), jobs_.end(), [&](const Job& j) {
      return j.handle == r.handle && j.sequence == r.sequence;
    });
    if (job == jobs_.end() || job->delivered || !r.timestamp ||
        (r.state != TaskState::Completed && r.state != TaskState::Canceled &&
         r.state != TaskState::Failed) ||
        ((r.state == TaskState::Completed) != (r.error == 0))) {
      faulted_ = true;
      // Still deliver other verified records consumed by the same read.
      // The next poll reports the latched fault after those confirmations.
      continue;
    }
    Status result;
    if (r.state == TaskState::Canceled)
      result = {StatusCode::Canceled, "job canceled"};
    if (r.state == TaskState::Failed) result = DriverError("job", r.error);
    job->delivered = true;
    out.push_back({job->id, r.state, std::move(result), r.timestamp});
  }
  if (faulted_ && original_size == out.size())
    return {StatusCode::IoError, "unknown, duplicate or invalid completion"};
  return {};
}

int KernelDriverBackend::Reap(int fd, uint32_t handle, uint64_t sequence) {
  ma_task_reap req{};
  req.context_handle = handle;
  req.task_sequence = sequence;
  return ioctl(fd, MA_IOCTL_REAP_TASK, &req) < 0 ? errno : 0;
}

int KernelDriverBackend::CheckTerminal(int fd, uint32_t handle,
                                       uint64_t sequence) {
  ma_task_query req{};
  req.context_handle = handle;
  req.task_sequence = sequence;
  if (ioctl(fd, MA_IOCTL_QUERY_TASK, &req) < 0) return errno;
  return req.state == MA_TASK_COMPLETED || req.state == MA_TASK_FAILED ||
                 req.state == MA_TASK_CANCELED
             ? 0
             : EPROTO;
}

Status KernelDriverBackend::ReapLocked(const Job& job) {
  int error = 0;
  for (int attempt = 0; attempt < 3; ++attempt) {
    error = Reap(file_.fd, job.handle, job.sequence);
    if (!error) return {};
    if (error == EBUSY) {
      if (int check = CheckTerminal(file_.fd, job.handle, job.sequence))
        return DriverError("QUERY before REAP", check);
    } else if (error != EINTR && error != EAGAIN && error != EIO) {
      break;
    }
  }
  return DriverError("REAP_TASK", error);
}

Status KernelDriverBackend::acknowledgeCompletion(BackendTaskId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = std::find_if(jobs_.begin(), jobs_.end(),
                         [id](const Job& j) { return j.id == id; });
  if (it == jobs_.end() || !it->delivered)
    return {StatusCode::InvalidHandle, "unconfirmed completion"};
  auto status = ReapLocked(*it);
  if (status.ok())
    jobs_.erase(it);
  else
    it->retry = true;
  return status;
}

void KernelDriverBackend::interruptPoll() noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  if (file_.fd < 0 || stopping_) return;
  stopping_ = true;
  while (eventfd_write(wake_.fd, 1) < 0 && errno == EINTR) {
  }
}

void KernelDriverBackend::shutdown() noexcept {
  std::lock_guard<std::mutex> lifecycle(lifecycle_);
  interruptPoll();
  std::lock_guard<std::mutex> reader(reader_);
  std::lock_guard<std::mutex> lock(mutex_);
  File closing(std::exchange(file_.fd, -1));
  File wake(std::exchange(wake_.fd, -1));
  for (auto& b : buffers_)
    if (b.maps) (void)Unmap(b);
  buffers_.clear();
  jobs_.clear();
  contexts_.clear();
  limits_ = {};
  capabilities_ = {};
}

}  // namespace miniaccel::internal
