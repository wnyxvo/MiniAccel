#include "miniaccel/runtime.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include "backends/backend.hpp"
#include "backends/cpu/cpu_backend.hpp"
#include "core/task_state.hpp"

namespace miniaccel::internal {

struct Node;
struct DeviceState;

struct ContextState {
  std::shared_ptr<DeviceState> device;
  BackendContextHandle backend_context{};
  uint64_t id{};
  uint32_t generation{};
  uint64_t next_sequence{1};
  size_t max_pending{};
  size_t pending{};
  size_t operations{};
  size_t maps{};
  bool closing{};
  bool closed{};
  bool finalizing{};
  std::vector<std::weak_ptr<StreamState>> streams;
  std::vector<std::weak_ptr<BufferState>> buffers;
  std::unordered_map<uint64_t, std::shared_ptr<Node>> tasks;
  ~ContextState() noexcept;
};

struct BufferState {
  std::shared_ptr<ContextState> context;
  BackendBufferHandle handle{};
  size_t size{};
  size_t maps{};
  ~BufferState() noexcept;
};

struct Node {
  enum class Phase { Waiting, Ready, Dispatching, Submitted, Finished };
  std::shared_ptr<TaskRecord> record;
  std::vector<std::shared_ptr<Node>> dependencies;
  std::vector<std::shared_ptr<Buffer>> buffers;
  BackendCommand command;
  BackendTaskId backend_id{};
  Phase phase{Phase::Waiting};
  bool marker{};
  Status result;
};

struct StreamState {
  std::shared_ptr<ContextState> context;
  std::deque<std::shared_ptr<Node>> queue;
  std::shared_ptr<Node> tail;
  Status first_error;
  uint64_t first_error_sequence{};
  bool closing{};
};

struct EventState {
  std::shared_ptr<ContextState> context;
  std::shared_ptr<Node> marker;
  uint64_t generation{};
};

struct DeviceState {
  explicit DeviceState(uint32_t generation_in)
      : backend(std::make_shared<CpuBackend>()), generation(generation_in) {}
  ~DeviceState() noexcept;
  Status start();
  void stop() noexcept;
  void schedulerLoop();
  void completionLoop();
  void finishLocked(const std::shared_ptr<StreamState>& stream,
                    const std::shared_ptr<Node>& node, TaskState terminal,
                    Status status, std::vector<std::shared_ptr<Buffer>>& refs);

  std::shared_ptr<IBackend> backend;
  BackendCapabilities capabilities;
  std::mutex mutex;
  std::condition_variable changed;
  // Serializes the short submit-to-ID-publication window with consumption.
  std::mutex routing_mutex;
  std::mutex stop_mutex;
  std::vector<std::weak_ptr<ContextState>> contexts;
  std::vector<std::weak_ptr<StreamState>> streams;
  size_t next_stream{};
  size_t opening_contexts{};
  uint64_t next_context{1};
  uint32_t generation;
  bool accepting{true};
  bool stopping{};
  bool stopped{};
  bool faulted{};
  std::thread scheduler;
  std::thread dispatcher;
};

struct RuntimeState {
  std::mutex mutex;
  std::mutex shutdown_mutex;
  std::shared_ptr<DeviceState> device;
  uint32_t generation{};
  bool closing{};
};

struct Factory {
  static std::shared_ptr<Task> task(const std::shared_ptr<TaskRecord>& record) {
    return std::shared_ptr<Task>(new Task(record));
  }
  static std::shared_ptr<Buffer> buffer(const std::shared_ptr<BufferState>& s) {
    return std::shared_ptr<Buffer>(new Buffer(s));
  }
  static std::shared_ptr<Event> event(const std::shared_ptr<EventState>& s) {
    return std::shared_ptr<Event>(new Event(s));
  }
  static std::shared_ptr<Stream> stream(const std::shared_ptr<StreamState>& s) {
    return std::shared_ptr<Stream>(new Stream(s));
  }
  static std::shared_ptr<Context> context(
      const std::shared_ptr<ContextState>& s) {
    return std::shared_ptr<Context>(new Context(s));
  }
  static std::shared_ptr<Device> device(const std::shared_ptr<DeviceState>& s) {
    return std::shared_ptr<Device>(new Device(s));
  }
  static const std::shared_ptr<BufferState>& bufferState(const Buffer& buffer) {
    return buffer.state_;
  }
#ifndef NDEBUG
  static std::shared_ptr<CpuBackend> cpuBackend(const Device& device) {
    return std::static_pointer_cast<CpuBackend>(device.state_->backend);
  }
  static TaskTimes taskTimes(const Task& task) { return task.record_->times(); }
#endif
};

namespace {
constexpr uint32_t kInfinite = std::numeric_limits<uint32_t>::max();

Status closed() { return {StatusCode::Closed, "object is closing or closed"}; }
Status outOfMemory() { return {StatusCode::OutOfMemory, "allocation failed"}; }

bool isTerminal(TaskState state) {
  return state == TaskState::Completed || state == TaskState::Failed ||
         state == TaskState::Canceled;
}

// Caller holds device.mutex. Each edge points to an already accepted node
// with a smaller Context sequence, so the explicit topological check proves
// that insertion cannot create a cycle.
Result<std::shared_ptr<Node>> admitLocked(
    const std::shared_ptr<StreamState>& stream, bool marker,
    const BackendCommand& command,
    const std::vector<std::shared_ptr<Buffer>>& refs,
    const std::shared_ptr<Node>& dependency, std::shared_ptr<Task>* task) {
  auto& ctx = *stream->context;
  if (ctx.closing || stream->closing) return closed();
  if (ctx.pending >= ctx.max_pending)
    return Status{StatusCode::QueueFull, "context pending queue full"};
  if (!ctx.next_sequence)
    return Status{StatusCode::InternalError, "task sequence exhausted"};
  const uint64_t sequence = ctx.next_sequence;
  for (const auto& predecessor : {stream->tail, dependency}) {
    if (predecessor && predecessor->record->query().token.sequence >= sequence)
      return Status{StatusCode::InvalidArgument, "cyclic dependency"};
  }
  try {
    auto node = std::make_shared<Node>();
    node->record = std::make_shared<TaskRecord>(
        TaskToken{ctx.id, ctx.generation, sequence});
    node->marker = marker;
    node->command = command;
    node->buffers = refs;
    if (stream->tail) node->dependencies.push_back(stream->tail);
    if (dependency && dependency != stream->tail)
      node->dependencies.push_back(dependency);
    std::shared_ptr<Task> result;
    if (task) result = Factory::task(node->record);
    stream->queue.push_back(node);
    try {
      ctx.tasks.emplace(sequence, node);
    } catch (...) {
      stream->queue.pop_back();
      throw;
    }
    (void)node->record->transition(TaskState::WaitingDependencies);
    node->record->markAccepted();
    ++ctx.pending;
    ctx.next_sequence = sequence == UINT64_MAX ? 0 : sequence + 1;
    stream->tail = node;
    if (task) *task = std::move(result);
    return node;
  } catch (const std::bad_alloc&) {
    return outOfMemory();
  }
}

Status validateLocked(const ContextState& ctx, const Command& command,
                      BackendCommand* converted) {
  const auto opcode = static_cast<internal::Opcode>(command.opcode);
  if (!ctx.device->capabilities.supports(opcode))
    return {StatusCode::Unsupported, "unsupported opcode"};
  size_t count = 0;
  switch (command.opcode) {
    case miniaccel::Opcode::Nop:
      if (command.bytes || command.delay_ms)
        return {StatusCode::InvalidArgument, "invalid nop"};
      break;
    case miniaccel::Opcode::Delay:
      if (command.delay_ms > 1000)
        return {StatusCode::InvalidArgument, "invalid delay"};
      break;
    case miniaccel::Opcode::Fill:
      count = 1;
      if (command.fill_byte > 255)
        return {StatusCode::InvalidArgument, "invalid fill byte"};
      break;
    case miniaccel::Opcode::Copy:
      count = 2;
      break;
    case miniaccel::Opcode::VectorAdd:
      count = 3;
      if ((command.src_offset | command.dst_offset | command.bytes) & 3)
        return {StatusCode::InvalidArgument, "unaligned vector"};
      break;
    default:
      return {StatusCode::Unsupported, "unsupported opcode"};
  }
  if (command.buffers.size() != count)
    return {StatusCode::InvalidArgument, "wrong buffer count"};
  converted->opcode = opcode;
  converted->src_offset = command.src_offset;
  converted->dst_offset = command.dst_offset;
  converted->bytes = command.bytes;
  converted->delay_ms = command.delay_ms;
  converted->fill_byte = command.fill_byte;
  try {
    converted->buffers.reserve(count);
    for (const auto& buffer : command.buffers) {
      if (!buffer) return {StatusCode::InvalidHandle, "null buffer"};
      const auto& state = Factory::bufferState(*buffer);
      if (state->context.get() != &ctx)
        return {StatusCode::WrongContext, "buffer belongs to another context"};
      if (!state->handle) return {StatusCode::InvalidHandle, "buffer released"};
      converted->buffers.push_back(state->handle);
    }
  } catch (const std::bad_alloc&) {
    return outOfMemory();
  }
  const auto valid = [&](size_t index, uint64_t offset) {
    const size_t size = command.buffers[index]->size();
    return offset <= size && command.bytes <= size - offset;
  };
  if ((command.opcode == miniaccel::Opcode::Fill &&
       !valid(0, command.dst_offset)) ||
      (command.opcode == miniaccel::Opcode::Copy &&
       (!valid(0, command.src_offset) || !valid(1, command.dst_offset))) ||
      (command.opcode == miniaccel::Opcode::VectorAdd &&
       (!valid(0, command.src_offset) || !valid(1, command.src_offset) ||
        !valid(2, command.dst_offset))))
    return {StatusCode::InvalidArgument, "buffer range invalid"};
  if (command.opcode == miniaccel::Opcode::VectorAdd &&
      (converted->buffers[0] == converted->buffers[2] ||
       converted->buffers[1] == converted->buffers[2]))
    return {StatusCode::InvalidArgument, "vector input/output alias"};
  return {};
}
}  // namespace

Status DeviceState::start() {
  auto status = backend->initialize();
  if (!status.ok()) return status;
  capabilities = backend->capabilities();
  try {
    scheduler = std::thread([this] { schedulerLoop(); });
    dispatcher = std::thread([this] { completionLoop(); });
  } catch (const std::system_error&) {
    stop();
    return {StatusCode::BackendUnavailable, "runtime thread creation failed"};
  }
  return {};
}

DeviceState::~DeviceState() noexcept { stop(); }

void DeviceState::stop() noexcept {
  std::lock_guard<std::mutex> stop_lock(stop_mutex);
  if (stopped) return;
  {
    std::lock_guard<std::mutex> lock(mutex);
    accepting = false;
    stopping = true;
    changed.notify_all();
  }
  if (scheduler.joinable()) scheduler.join();
  backend->shutdown();
  if (dispatcher.joinable()) dispatcher.join();
  stopped = true;
}

void DeviceState::finishLocked(const std::shared_ptr<StreamState>& stream,
                               const std::shared_ptr<Node>& node,
                               TaskState terminal, Status status,
                               std::vector<std::shared_ptr<Buffer>>& refs) {
  auto& ctx = *stream->context;
  const auto token = node->record->query().token;
  if (node->phase == Node::Phase::Finished || stream->queue.empty() ||
      stream->queue.front() != node || !ctx.pending)
    std::terminate();
  node->phase = Node::Phase::Finished;
  node->result = status;
  if (!status.ok() && !stream->first_error_sequence) {
    stream->first_error = status;
    stream->first_error_sequence = token.sequence;
  }
  refs.swap(node->buffers);
  node->dependencies.clear();
  ctx.tasks.erase(token.sequence);
  stream->queue.pop_front();
  --ctx.pending;
  Status transition;
  if (node->marker && terminal == TaskState::Completed)
    transition = node->record->completeMarker();
  else
    transition = node->record->transition(
        terminal, std::move(status),
        terminal == TaskState::Canceled && node->backend_id != 0);
  if (!transition.ok()) std::terminate();
  changed.notify_all();
}

void DeviceState::schedulerLoop() {
  std::unique_lock<std::mutex> lock(mutex);
  while (!stopping) {
    std::shared_ptr<StreamState> selected;
    std::shared_ptr<Node> node;
    const size_t count = streams.size();
    for (size_t i = 0; i < count; ++i) {
      const size_t index = (next_stream + i) % count;
      auto stream = streams[index].lock();
      if (!stream || stream->queue.empty()) continue;
      auto candidate = stream->queue.front();
      if (candidate->phase == Node::Phase::Submitted ||
          candidate->phase == Node::Phase::Dispatching)
        continue;
      bool ready = stream->closing || stream->context->closing;
      if (!ready) {
        ready = std::all_of(candidate->dependencies.begin(),
                            candidate->dependencies.end(), [](const auto& dep) {
                              return dep->phase == Node::Phase::Finished;
                            });
      }
      if (!ready) continue;
      selected = std::move(stream);
      node = std::move(candidate);
      next_stream = (index + 1) % count;
      break;
    }
    if (!selected) {
      changed.wait(lock);
      continue;
    }
    std::vector<std::shared_ptr<Buffer>> release;
    if (selected->closing || selected->context->closing) {
      finishLocked(selected, node, TaskState::Canceled,
                   {StatusCode::Canceled, "stream or context closed"}, release);
      lock.unlock();
      release.clear();
      lock.lock();
      continue;
    }
    auto failed =
        std::find_if(node->dependencies.begin(), node->dependencies.end(),
                     [](const auto& dep) { return !dep->result.ok(); });
    if (failed != node->dependencies.end()) {
      const auto token = (*failed)->record->query().token;
      Status error{StatusCode::DependencyFailed,
                   "dependency sequence " + std::to_string(token.sequence) +
                       " failed: " + (*failed)->result.message};
      finishLocked(selected, node, TaskState::Failed, std::move(error),
                   release);
      lock.unlock();
      release.clear();
      lock.lock();
      continue;
    }
    if (node->phase == Node::Phase::Waiting) {
      if (!node->record->transition(TaskState::Ready).ok()) std::terminate();
      node->record->markReady();
      node->phase = Node::Phase::Ready;
    }
    if (node->marker) {
      finishLocked(selected, node, TaskState::Completed, {}, release);
      lock.unlock();
      release.clear();
      lock.lock();
      continue;
    }
    node->phase = Node::Phase::Dispatching;
    const auto backend_context = selected->context->backend_context;
    lock.unlock();
    BackendTaskId backend_id{};
    std::unique_lock<std::mutex> route_lock(routing_mutex);
    const auto submitted_ns = steadyNowNs();
    auto status = backend->submit(backend_context, node->command, &backend_id);
    lock.lock();
    if (status.ok()) {
      node->backend_id = backend_id;
      node->phase = Node::Phase::Submitted;
      node->record->markBackendSubmit(submitted_ns);
      if (!node->record->transition(TaskState::Submitted).ok())
        std::terminate();
    } else if (status.code == StatusCode::QueueFull) {
      node->phase = Node::Phase::Ready;
    } else {
      finishLocked(selected, node, TaskState::Failed, std::move(status),
                   release);
    }
    route_lock.unlock();
    if (!release.empty()) {
      lock.unlock();
      release.clear();
      lock.lock();
    }
    if (node->phase == Node::Phase::Ready)
      changed.wait_for(lock, std::chrono::milliseconds(10));
  }
}

void DeviceState::completionLoop() {
  std::vector<BackendCompletion> completions;
  for (;;) {
    completions.clear();
    const auto status = backend->pollCompletions(completions, 50);
    if (status.code == StatusCode::Timeout) continue;
    if (status.code == StatusCode::Closed) break;
    if (!status.ok()) {
      std::lock_guard<std::mutex> lock(mutex);
      faulted = true;
      changed.notify_all();
      break;
    }
    for (auto& completion : completions) {
      std::vector<std::shared_ptr<Buffer>> release;
      std::lock_guard<std::mutex> route_lock(routing_mutex);
      {
        std::lock_guard<std::mutex> lock(mutex);
        std::shared_ptr<StreamState> found;
        std::shared_ptr<Node> node;
        for (const auto& weak : streams) {
          auto stream = weak.lock();
          if (!stream || stream->queue.empty()) continue;
          auto candidate = stream->queue.front();
          if (candidate->phase == Node::Phase::Submitted &&
              candidate->backend_id == completion.id) {
            found = std::move(stream);
            node = std::move(candidate);
            break;
          }
        }
        if (!found || !isTerminal(completion.state)) {
          faulted = true;
          changed.notify_all();
          continue;
        }
        node->record->markBackendComplete(completion.completed_ns);
        finishLocked(found, node, completion.state,
                     std::move(completion.status), release);
      }
      release.clear();
    }
  }
}

namespace {
Status closeStream(const std::shared_ptr<StreamState>& stream) {
  auto& device = *stream->context->device;
  std::unique_lock<std::mutex> lock(device.mutex);
  stream->closing = true;
  device.changed.notify_all();
  device.changed.wait(lock,
                      [&] { return stream->queue.empty() || device.faulted; });
  if (!stream->queue.empty())
    return {StatusCode::BackendUnavailable, "backend completion unavailable"};
  return {};
}

Status closeContext(const std::shared_ptr<ContextState>& context) {
  auto& device = *context->device;
  std::vector<std::shared_ptr<BufferState>> buffers;
  std::unique_lock<std::mutex> lock(device.mutex);
  if (context->closed) return {};
  context->closing = true;
  device.changed.notify_all();
  device.changed.wait(lock, [&] {
    return (!context->pending && !context->operations &&
            !context->finalizing) ||
           device.faulted;
  });
  if (context->closed) return {};
  if (device.faulted)
    return {StatusCode::BackendUnavailable, "backend completion unavailable"};
  if (context->pending || context->operations)
    return {StatusCode::BackendUnavailable, "backend completion unavailable"};
  if (context->maps) return {StatusCode::Busy, "buffer mappings remain"};
  try {
    for (const auto& weak : context->buffers)
      if (auto buffer = weak.lock()) buffers.push_back(std::move(buffer));
  } catch (const std::bad_alloc&) {
    return outOfMemory();
  }
  context->finalizing = true;
  lock.unlock();
  Status status;
  for (const auto& buffer : buffers) {
    lock.lock();
    const auto handle = buffer->handle;
    lock.unlock();
    if (!handle) continue;
    status = device.backend->releaseBuffer(handle);
    if (!status.ok()) break;
    // Closing prevents map, allocation and submission; unmap is already
    // drained.
    lock.lock();
    buffer->handle = 0;
    lock.unlock();
  }
  if (status.ok())
    status = device.backend->destroyContext(context->backend_context);
  lock.lock();
  if (status.ok()) context->closed = true;
  context->finalizing = false;
  device.changed.notify_all();
  lock.unlock();
  buffers.clear();
  return status;
}
}  // namespace

ContextState::~ContextState() noexcept {
  // All children have gone away before their last Context reference. This also
  // handles a Context wrapper destroyed while a mapped Buffer remained alive.
  if (!closed && device) (void)device->backend->destroyContext(backend_context);
}

BufferState::~BufferState() noexcept {
  if (!context || !handle) return;
  auto& device = *context->device;
  size_t old_maps;
  BackendBufferHandle old_handle;
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    old_maps = maps;
    old_handle = handle;
    maps = 0;
    handle = 0;
    context->maps -= old_maps;
    ++context->operations;
  }
  for (size_t i = 0; i < old_maps; ++i)
    (void)device.backend->unmapBuffer(old_handle);
  (void)device.backend->releaseBuffer(old_handle);
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    --context->operations;
    device.changed.notify_all();
  }
}

namespace {
struct Snapshot {
  std::shared_ptr<StreamState> stream;
  std::shared_ptr<Node> tail;
};

Status waitSnapshots(const std::vector<Snapshot>& snapshots,
                     uint32_t timeout_ms) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (const auto& snapshot : snapshots) {
    uint32_t remaining = timeout_ms;
    if (timeout_ms != kInfinite) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        remaining = 0;
      } else {
        const auto duration = deadline - now;
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(duration);
        remaining = static_cast<uint32_t>(ms.count() + (ms < duration ? 1 : 0));
      }
    }
    auto result = snapshot.tail->record->wait(remaining);
    if (!result.ok()) return result.status();
  }
  Status first;
  uint64_t earliest = UINT64_MAX;
  for (const auto& snapshot : snapshots) {
    auto& device = *snapshot.stream->context->device;
    std::lock_guard<std::mutex> lock(device.mutex);
    const auto sequence = snapshot.tail->record->query().token.sequence;
    const auto error_sequence = snapshot.stream->first_error_sequence;
    if (error_sequence && error_sequence <= sequence &&
        error_sequence <= earliest) {
      earliest = error_sequence;
      first = snapshot.stream->first_error;
    }
  }
  return first;
}
}  // namespace
}  // namespace miniaccel::internal

namespace miniaccel {

Task::Task(std::shared_ptr<internal::TaskRecord> record)
    : record_(std::move(record)) {}
TaskToken Task::token() const { return record_->query().token; }
Result<TaskResult> Task::wait(uint32_t timeout_ms) {
  return record_->wait(timeout_ms);
}
Result<TaskResult> Task::query() const { return record_->query(); }

Buffer::Buffer(std::shared_ptr<internal::BufferState> state)
    : state_(std::move(state)) {}
Buffer::~Buffer() noexcept = default;
size_t Buffer::size() const noexcept { return state_->size; }
Result<void*> Buffer::map() {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  internal::BackendBufferHandle handle;
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (ctx.closing) return internal::closed();
    if (!state_->handle)
      return Status{StatusCode::InvalidHandle, "buffer released"};
    if (state_->maps == SIZE_MAX || ctx.maps == SIZE_MAX)
      return Status{StatusCode::InternalError, "mapping count exhausted"};
    handle = state_->handle;
    ++ctx.operations;
  }
  auto result = device.backend->mapBuffer(handle);
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (result.ok()) {
      ++state_->maps;
      ++ctx.maps;
    }
    --ctx.operations;
    device.changed.notify_all();
  }
  return result;
}
Status Buffer::unmap() {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  internal::BackendBufferHandle handle;
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (!state_->maps && ctx.closing) return internal::closed();
    if (!state_->maps)
      return {StatusCode::InvalidArgument, "buffer is not mapped"};
    handle = state_->handle;
    --state_->maps;
    --ctx.maps;
    ++ctx.operations;
  }
  auto status = device.backend->unmapBuffer(handle);
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (!status.ok()) {
      ++state_->maps;
      ++ctx.maps;
    }
    --ctx.operations;
    device.changed.notify_all();
  }
  return status;
}
Status Buffer::syncToDevice() {
  auto& ctx = *state_->context;
  std::lock_guard<std::mutex> lock(ctx.device->mutex);
  if (ctx.closing) return internal::closed();
  if (!state_->handle) return {StatusCode::InvalidHandle, "buffer released"};
  return {};
}
Status Buffer::syncFromDevice() { return syncToDevice(); }

Event::Event(std::shared_ptr<internal::EventState> state)
    : state_(std::move(state)) {}
Event::~Event() noexcept = default;
Status Event::record(Stream& stream) {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  if (stream.state_->context != state_->context)
    return {StatusCode::WrongContext,
            "event and stream belong to different contexts"};
  std::lock_guard<std::mutex> lock(device.mutex);
  if (ctx.closing || stream.state_->closing) return internal::closed();
  if (state_->generation == UINT64_MAX)
    return {StatusCode::InternalError, "event generation exhausted"};
  auto marker =
      internal::admitLocked(stream.state_, true, {}, {}, nullptr, nullptr);
  if (!marker.ok()) return marker.status();
  state_->marker = std::move(marker).value();
  ++state_->generation;
  device.changed.notify_all();
  return {};
}
Result<TaskResult> Event::wait(uint32_t timeout_ms) {
  std::shared_ptr<internal::Node> marker;
  {
    auto& ctx = *state_->context;
    std::lock_guard<std::mutex> lock(ctx.device->mutex);
    if (ctx.closing) return internal::closed();
    marker = state_->marker;
    if (!marker)
      return Status{StatusCode::InvalidArgument, "event is unrecorded"};
  }
  return marker->record->wait(timeout_ms);
}

Stream::Stream(std::shared_ptr<internal::StreamState> state)
    : state_(std::move(state)) {}
Stream::~Stream() noexcept {
  try {
    (void)close();
  } catch (...) {
  }
}
Result<std::shared_ptr<Task>> Stream::submit(const Command& command) {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  std::lock_guard<std::mutex> lock(device.mutex);
  if (ctx.closing || state_->closing) return internal::closed();
  internal::BackendCommand converted;
  auto status = internal::validateLocked(ctx, command, &converted);
  if (!status.ok()) return status;
  std::shared_ptr<Task> task;
  auto result = internal::admitLocked(state_, false, converted, command.buffers,
                                      nullptr, &task);
  if (!result.ok()) return result.status();
  device.changed.notify_all();
  return task;
}
Status Stream::waitEvent(const Event& event) {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  if (event.state_->context != state_->context)
    return {StatusCode::WrongContext, "event belongs to another context"};
  std::lock_guard<std::mutex> lock(device.mutex);
  if (ctx.closing || state_->closing) return internal::closed();
  if (!event.state_->marker)
    return {StatusCode::InvalidArgument, "event is unrecorded"};
  auto barrier = internal::admitLocked(state_, true, {}, {},
                                       event.state_->marker, nullptr);
  if (!barrier.ok()) return barrier.status();
  device.changed.notify_all();
  return {};
}
Status Stream::synchronize(uint32_t timeout_ms) {
  std::vector<internal::Snapshot> snapshots;
  {
    auto& ctx = *state_->context;
    std::lock_guard<std::mutex> lock(ctx.device->mutex);
    if (ctx.closing || state_->closing) return internal::closed();
    if (state_->tail) {
      try {
        snapshots.push_back({state_, state_->tail});
      } catch (const std::bad_alloc&) {
        return internal::outOfMemory();
      }
    }
  }
  return internal::waitSnapshots(snapshots, timeout_ms);
}
Status Stream::close() { return internal::closeStream(state_); }

Context::Context(std::shared_ptr<internal::ContextState> state)
    : state_(std::move(state)) {}
Context::~Context() noexcept {
  try {
    (void)close();
  } catch (...) {
  }
}
Result<std::shared_ptr<Stream>> Context::createStream() {
  auto& device = *state_->device;
  std::shared_ptr<internal::StreamState> stream;
  std::shared_ptr<Stream> result;
  try {
    stream = std::make_shared<internal::StreamState>();
    stream->context = state_;
    result = internal::Factory::stream(stream);
    std::lock_guard<std::mutex> lock(device.mutex);
    if (state_->closing) return internal::closed();
    state_->streams.erase(
        std::remove_if(state_->streams.begin(), state_->streams.end(),
                       [](const auto& s) { return s.expired(); }),
        state_->streams.end());
    device.streams.erase(
        std::remove_if(device.streams.begin(), device.streams.end(),
                       [](const auto& s) { return s.expired(); }),
        device.streams.end());
    if (!device.streams.empty())
      device.next_stream %= device.streams.size();
    else
      device.next_stream = 0;
    state_->streams.push_back(stream);
    try {
      device.streams.push_back(stream);
    } catch (...) {
      state_->streams.pop_back();
      throw;
    }
    return result;
  } catch (const std::bad_alloc&) {
    return internal::outOfMemory();
  }
}
Result<std::shared_ptr<Event>> Context::createEvent() {
  try {
    auto event = std::make_shared<internal::EventState>();
    event->context = state_;
    auto result = internal::Factory::event(event);
    std::lock_guard<std::mutex> lock(state_->device->mutex);
    if (state_->closing) return internal::closed();
    return result;
  } catch (const std::bad_alloc&) {
    return internal::outOfMemory();
  }
}
Result<std::shared_ptr<Buffer>> Context::allocateBuffer(size_t size,
                                                        size_t alignment) {
  if (!size || alignment < sizeof(void*) || (alignment & (alignment - 1)))
    return Status{StatusCode::InvalidArgument, "invalid size or alignment"};
  auto& device = *state_->device;
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (state_->closing) return internal::closed();
    ++state_->operations;
  }
  auto allocated =
      device.backend->allocateBuffer(state_->backend_context, size, alignment);
  std::shared_ptr<internal::BufferState> buffer;
  std::shared_ptr<Buffer> result;
  Status status;
  if (!allocated.ok()) {
    status = allocated.status();
  } else {
    try {
      buffer = std::make_shared<internal::BufferState>();
      buffer->context = state_;
      buffer->size = size;
      result = internal::Factory::buffer(buffer);
    } catch (const std::bad_alloc&) {
      status = internal::outOfMemory();
    }
  }
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (status.ok() && state_->closing) status = internal::closed();
    if (status.ok()) {
      try {
        state_->buffers.erase(
            std::remove_if(state_->buffers.begin(), state_->buffers.end(),
                           [](const auto& b) { return b.expired(); }),
            state_->buffers.end());
        state_->buffers.push_back(buffer);
        buffer->handle = allocated.value().handle;
      } catch (const std::bad_alloc&) {
        status = internal::outOfMemory();
      }
    }
  }
  if (!status.ok()) {
    if (allocated.ok())
      (void)device.backend->releaseBuffer(allocated.value().handle);
  }
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    --state_->operations;
    device.changed.notify_all();
  }
  if (!status.ok()) return status;
  return result;
}
Status Context::synchronize(uint32_t timeout_ms) {
  std::vector<internal::Snapshot> snapshots;
  {
    auto& device = *state_->device;
    std::lock_guard<std::mutex> lock(device.mutex);
    if (state_->closing) return internal::closed();
    try {
      for (const auto& weak : state_->streams) {
        auto stream = weak.lock();
        if (stream && stream->tail) snapshots.push_back({stream, stream->tail});
      }
    } catch (const std::bad_alloc&) {
      return internal::outOfMemory();
    }
  }
  return internal::waitSnapshots(snapshots, timeout_ms);
}
Status Context::close() { return internal::closeContext(state_); }

Device::Device(std::shared_ptr<internal::DeviceState> state)
    : state_(std::move(state)) {}
Device::~Device() noexcept = default;
DeviceInfo Device::info() const {
  return {0, BackendKind::Cpu, "MiniAccel CPU Simulator",
          state_->capabilities.opcode_bits};
}
Result<std::shared_ptr<Context>> Device::createContext(
    const ContextConfig& config) {
  if (!config.max_pending_tasks || !config.max_inflight)
    return Status{StatusCode::InvalidArgument, "invalid context capacity"};
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->accepting) return internal::closed();
    ++state_->opening_contexts;
  }
  auto backend_context = state_->backend->createContext(
      {config.max_pending_tasks, config.max_inflight});
  std::shared_ptr<internal::ContextState> context;
  Status status;
  if (!backend_context.ok()) {
    status = backend_context.status();
  } else {
    try {
      context = std::make_shared<internal::ContextState>();
      context->device = state_;
      context->closed = true;  // Admission owns rollback until registration.
      context->backend_context = backend_context.value();
      context->max_pending = config.max_pending_tasks;
    } catch (const std::bad_alloc&) {
      status = internal::outOfMemory();
    }
  }
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (status.ok() && !state_->accepting) status = internal::closed();
    if (status.ok() && !state_->next_context)
      status = {StatusCode::InternalError, "context ids exhausted"};
    if (status.ok()) {
      try {
        state_->contexts.erase(
            std::remove_if(state_->contexts.begin(), state_->contexts.end(),
                           [](const auto& c) { return c.expired(); }),
            state_->contexts.end());
        state_->contexts.push_back(context);
        context->id = state_->next_context;
        context->generation = state_->generation;
        state_->next_context =
            state_->next_context == UINT64_MAX ? 0 : state_->next_context + 1;
        context->closed = false;
      } catch (const std::bad_alloc&) {
        status = internal::outOfMemory();
      }
    }
  }
  if (!status.ok() && backend_context.ok())
    (void)state_->backend->destroyContext(backend_context.value());
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    --state_->opening_contexts;
    state_->changed.notify_all();
  }
  if (!status.ok()) return status;
  try {
    return internal::Factory::context(context);
  } catch (const std::bad_alloc&) {
    (void)internal::closeContext(context);
    return internal::outOfMemory();
  }
}

Runtime::Runtime() : state_(std::make_unique<internal::RuntimeState>()) {}
Runtime::~Runtime() noexcept {
  try {
    (void)shutdown();
  } catch (...) {
  }
}
Status Runtime::initialize() {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->closing)
    return {StatusCode::Busy, "runtime shutdown in progress"};
  if (state_->device) return {};
  if (state_->generation == UINT32_MAX)
    return {StatusCode::InternalError, "runtime generation exhausted"};
  try {
    auto device =
        std::make_shared<internal::DeviceState>(state_->generation + 1);
    auto status = device->start();
    if (!status.ok()) return status;
    ++state_->generation;
    state_->device = std::move(device);
    return {};
  } catch (const std::bad_alloc&) {
    return internal::outOfMemory();
  }
}
std::vector<DeviceInfo> Runtime::enumerateDevices() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (!state_->device || state_->closing) return {};
  return {{0, BackendKind::Cpu, "MiniAccel CPU Simulator",
           state_->device->capabilities.opcode_bits}};
}
Result<std::shared_ptr<Device>> Runtime::openDevice(BackendKind kind,
                                                    uint32_t ordinal) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (!state_->device || state_->closing) return internal::closed();
  if (kind == BackendKind::Kernel)
    return Status{StatusCode::BackendUnavailable,
                  "kernel backend is not available"};
  if (kind != BackendKind::Cpu || ordinal != 0)
    return Status{StatusCode::InvalidArgument, "unknown device"};
  try {
    return internal::Factory::device(state_->device);
  } catch (const std::bad_alloc&) {
    return internal::outOfMemory();
  }
}
Status Runtime::shutdown() {
  std::lock_guard<std::mutex> shutdown_lock(state_->shutdown_mutex);
  std::shared_ptr<internal::DeviceState> device;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->device) return {};
    state_->closing = true;
    device = state_->device;
  }
  std::vector<std::shared_ptr<internal::ContextState>> contexts;
  {
    std::unique_lock<std::mutex> lock(device->mutex);
    device->accepting = false;
    device->changed.wait(lock, [&] { return !device->opening_contexts; });
    try {
      for (const auto& weak : device->contexts)
        if (auto context = weak.lock()) contexts.push_back(std::move(context));
    } catch (const std::bad_alloc&) {
      return internal::outOfMemory();
    }
  }
  Status first;
  for (const auto& context : contexts) {
    auto status = internal::closeContext(context);
    if (first.ok() && !status.ok()) first = std::move(status);
  }
  if (!first.ok()) return first;
  device->stop();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->device.reset();
    state_->closing = false;
  }
  return {};
}
}  // namespace miniaccel

#ifndef NDEBUG
namespace miniaccel::internal {
void pauseCpuExecutionsForTest(const Device& device) {
  Factory::cpuBackend(device)->pauseExecutionsForTest();
}
void resumeCpuExecutionsForTest(const Device& device) {
  Factory::cpuBackend(device)->resumeExecutionsForTest();
}
void pauseCpuDelaysForTest(const Device& device) {
  Factory::cpuBackend(device)->pauseDelaysForTest();
}
void resumeCpuDelaysForTest(const Device& device) {
  Factory::cpuBackend(device)->resumeDelaysForTest();
}
void failNextCpuExecutionForTest(const Device& device) {
  Factory::cpuBackend(device)->failNextExecutionForTest();
}
TaskTimes taskTimesForTest(const Task& task) {
  return Factory::taskTimes(task);
}
uint64_t cpuQueueFullCountForTest(const Device& device) {
  return Factory::cpuBackend(device)->queueFullCountForTest();
}
}  // namespace miniaccel::internal
#endif
