#ifndef MINIACCEL_RUNTIME_HPP_
#define MINIACCEL_RUNTIME_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "miniaccel/status.hpp"
#include "miniaccel/task.hpp"

namespace miniaccel {
namespace internal {
struct Factory;
struct RuntimeState;
struct DeviceState;
struct ContextState;
struct StreamState;
struct EventState;
struct BufferState;
class TaskRecord;
}  // namespace internal

enum class BackendKind : uint32_t { Cpu = 1, Kernel = 2 };
enum class Opcode : uint32_t {
  Nop = 1,
  Delay = 2,
  Fill = 3,
  Copy = 4,
  VectorAdd = 5
};

struct DeviceInfo {
  uint32_t ordinal{};
  BackendKind backend{};
  std::string name;
  uint64_t capability_bits{};
};

struct ContextConfig {
  uint32_t max_pending_tasks{256};
  uint32_t max_inflight{16};
};

class Buffer;
class Stream;
struct Command {
  Opcode opcode{Opcode::Nop};
  std::vector<std::shared_ptr<Buffer>> buffers;
  uint64_t src_offset{}, dst_offset{}, bytes{};
  uint32_t delay_ms{}, fill_byte{};
};

class Task {
 public:
  TaskToken token() const;
  Result<TaskResult> wait(uint32_t timeout_ms);
  Result<TaskResult> query() const;

 private:
  explicit Task(std::shared_ptr<internal::TaskRecord> record);
  std::shared_ptr<internal::TaskRecord> record_;
  friend struct internal::Factory;
};

class Buffer {
 public:
  ~Buffer() noexcept;
  size_t size() const noexcept;
  Result<void*> map();
  Status unmap();
  Status syncToDevice();
  Status syncFromDevice();

 private:
  explicit Buffer(std::shared_ptr<internal::BufferState> state);
  std::shared_ptr<internal::BufferState> state_;
  friend struct internal::Factory;
};

class Event {
 public:
  ~Event() noexcept;
  Status record(Stream& stream);
  Result<TaskResult> wait(uint32_t timeout_ms);

 private:
  explicit Event(std::shared_ptr<internal::EventState> state);
  std::shared_ptr<internal::EventState> state_;
  friend struct internal::Factory;
  friend class Stream;
};

class Stream {
 public:
  ~Stream() noexcept;
  Result<std::shared_ptr<Task>> submit(const Command& command);
  Status waitEvent(const Event& event);
  Status synchronize(uint32_t timeout_ms);
  Status close();

 private:
  explicit Stream(std::shared_ptr<internal::StreamState> state);
  std::shared_ptr<internal::StreamState> state_;
  friend struct internal::Factory;
  friend class Event;
};

class Context {
 public:
  ~Context() noexcept;
  Result<std::shared_ptr<Stream>> createStream();
  Result<std::shared_ptr<Event>> createEvent();
  Result<std::shared_ptr<Buffer>> allocateBuffer(size_t size,
                                                 size_t alignment = 64);
  Status synchronize(uint32_t timeout_ms);
  Status close();

 private:
  explicit Context(std::shared_ptr<internal::ContextState> state);
  std::shared_ptr<internal::ContextState> state_;
  friend struct internal::Factory;
};

class Device {
 public:
  ~Device() noexcept;
  DeviceInfo info() const;
  Result<std::shared_ptr<Context>> createContext(
      const ContextConfig& config = {});

 private:
  explicit Device(std::shared_ptr<internal::DeviceState> state);
  std::shared_ptr<internal::DeviceState> state_;
  friend struct internal::Factory;
};

class Runtime {
 public:
  Runtime();
  ~Runtime() noexcept;
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;
  Status initialize();
  std::vector<DeviceInfo> enumerateDevices() const;
  Result<std::shared_ptr<Device>> openDevice(BackendKind kind,
                                             uint32_t ordinal = 0);
  Status shutdown();

 private:
  std::unique_ptr<internal::RuntimeState> state_;
};
}  // namespace miniaccel

#endif  // MINIACCEL_RUNTIME_HPP_
