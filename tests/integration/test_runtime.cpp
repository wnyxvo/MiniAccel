#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "miniaccel/runtime.hpp"
#include "runtime/testing.hpp"
#include "test.hpp"

using miniaccel::BackendKind;
using miniaccel::Buffer;
using miniaccel::Command;
using miniaccel::Context;
using miniaccel::Device;
using miniaccel::Opcode;
using miniaccel::Result;
using miniaccel::Runtime;
using miniaccel::Status;
using miniaccel::StatusCode;
using miniaccel::Stream;
using miniaccel::Task;
using miniaccel::TaskState;
namespace internal = miniaccel::internal;

namespace {
template <class T>
T Get(Result<T> result) {
  if (!result.ok()) {
    std::cerr << "unexpected status " << static_cast<int>(result.status().code)
              << ": " << result.status().message << '\n';
    std::abort();
  }
  return std::move(result).value();
}

void CheckCompleted(const std::shared_ptr<Task>& task) {
  auto result = Get(task->wait(5000));
  CHECK(result.state == TaskState::Completed);
  CHECK(result.status.ok());
}

Command Nop() { return {}; }
Command Fill(const std::shared_ptr<Buffer>& buffer, uint32_t value) {
  Command command;
  command.opcode = Opcode::Fill;
  command.buffers = {buffer};
  command.bytes = buffer->size();
  command.fill_byte = value;
  return command;
}

struct Fixture {
  Runtime runtime;
  std::shared_ptr<Device> device;
  Fixture() {
    CHECK(runtime.initialize().ok());
    CHECK(runtime.initialize().ok());
    const auto devices = runtime.enumerateDevices();
    const auto cpu =
        std::find_if(devices.begin(), devices.end(), [](const auto& d) {
          return d.backend == BackendKind::Cpu && d.ordinal == 0;
        });
    CHECK(cpu != devices.end());
    CHECK((cpu->capability_bits & 0x1f) == 0x1f);
    device = Get(runtime.openDevice(BackendKind::Cpu));
    const auto info = device->info();
    CHECK(info.backend == cpu->backend && info.ordinal == cpu->ordinal);
    CHECK(info.name == cpu->name &&
          info.capability_bits == cpu->capability_bits);
  }
};

void DeviceContract(bool present) {
  Fixture f;
  const auto devices = f.runtime.enumerateDevices();
  CHECK(devices.size() == (present ? 2u : 1u));
  if (!present) {
    CHECK(devices[0].backend == BackendKind::Cpu);
    CHECK(f.runtime.openDevice(BackendKind::Kernel).status().code ==
          StatusCode::BackendUnavailable);
    return;
  }
  auto kernel = Get(f.runtime.openDevice(BackendKind::Kernel));
  const auto info = kernel->info();
  CHECK(info.backend == BackendKind::Kernel && info.ordinal == 0);
  CHECK(!info.name.empty() && info.capability_bits == 3);
  CHECK(std::count_if(devices.begin(), devices.end(), [&](const auto& d) {
          return d.backend == info.backend && d.ordinal == info.ordinal &&
                 d.capability_bits == info.capability_bits &&
                 d.name == info.name;
        }) == 1);
}

#ifndef NDEBUG
void WaitSubmitted(const std::shared_ptr<Task>& task) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (Get(task->query()).state != TaskState::Submitted) {
    CHECK(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
}
#endif

void Basic() {
  Fixture f;
  auto context = Get(f.device->createContext());
  auto other = Get(f.device->createContext());
  auto stream = Get(context->createStream());
  auto other_stream = Get(other->createStream());
  auto other_event = Get(other->createEvent());
  auto unrecorded = Get(context->createEvent());
  CHECK(unrecorded->wait(0).status().code == StatusCode::InvalidArgument);
  CHECK(stream->waitEvent(*unrecorded).code == StatusCode::InvalidArgument);
  CHECK(stream->waitEvent(*other_event).code == StatusCode::WrongContext);
  CHECK(other_event->record(*stream).code == StatusCode::WrongContext);

  constexpr size_t kCount = 32;
  auto a = Get(context->allocateBuffer(kCount * sizeof(float)));
  auto b = Get(context->allocateBuffer(kCount * sizeof(float)));
  auto temp = Get(context->allocateBuffer(kCount * sizeof(float)));
  auto output = Get(context->allocateBuffer(kCount * sizeof(float)));
  auto foreign = Get(other->allocateBuffer(16));
  CHECK(stream->submit(Fill(foreign, 1)).status().code ==
        StatusCode::WrongContext);
  auto invalid = Fill(output, 256);
  CHECK(stream->submit(invalid).status().code == StatusCode::InvalidArgument);
  invalid = Fill(output, 0);
  invalid.dst_offset = UINT64_MAX;
  CHECK(stream->submit(invalid).status().code == StatusCode::InvalidArgument);
  Command unknown;
  unknown.opcode = static_cast<Opcode>(99);
  CHECK(stream->submit(unknown).status().code == StatusCode::Unsupported);

  auto* input_a = static_cast<float*>(Get(a->map()));
  auto* input_b = static_cast<float*>(Get(b->map()));
  for (size_t i = 0; i < kCount; ++i) {
    input_a[i] = static_cast<float>(i) * 0.25f;
    input_b[i] = static_cast<float>(i) * -0.125f + 2.0f;
  }
  CHECK(a->unmap().ok());
  CHECK(b->unmap().ok());
  CHECK(a->syncToDevice().ok());

  Command copy;
  copy.opcode = Opcode::Copy;
  copy.buffers = {a, temp};
  copy.bytes = a->size();
  auto copied = Get(stream->submit(copy));
  CHECK(copied->token().sequence == 1);
  Command add;
  add.opcode = Opcode::VectorAdd;
  add.buffers = {temp, b, output};
  add.bytes = output->size();
  auto sum = Get(stream->submit(add));
  CHECK(sum->token().sequence == 2);
  auto alias = add;
  alias.buffers[2] = temp;
  CHECK(stream->submit(alias).status().code == StatusCode::InvalidArgument);
  CHECK(context->synchronize(5000).ok());
  CheckCompleted(sum);
  CHECK(output->syncFromDevice().ok());
  auto* result = static_cast<float*>(Get(output->map()));
  for (size_t i = 0; i < kCount; ++i) {
    const float expected = static_cast<float>(i) * 0.125f + 2.0f;
    CHECK(std::fabs(result[i] - expected) <=
          1e-6f + 1e-5f * std::fabs(expected));
  }
  CHECK(output->unmap().ok());
  auto other_task = Get(other_stream->submit(Nop()));
  CheckCompleted(other_task);
  CHECK(other_task->token().context_id != sum->token().context_id);
  const auto previous_context_id = other_task->token().context_id;
  CHECK(context->close().ok());
  CHECK(output->map().status().code == StatusCode::Closed);
  CHECK(other->close().ok());
  auto next_context = Get(f.device->createContext());
  auto next_stream = Get(next_context->createStream());
  auto next_task = Get(next_stream->submit(Nop()));
  CHECK(next_task->token().context_id > previous_context_id);
  CheckCompleted(next_task);
  CHECK(next_context->close().ok());
  CHECK(f.runtime.shutdown().ok());
  CHECK(f.runtime.initialize().ok());
  CHECK(f.device->createContext().status().code == StatusCode::Closed);
  auto new_device = Get(f.runtime.openDevice(BackendKind::Cpu));
  auto new_context = Get(new_device->createContext());
  auto new_stream = Get(new_context->createStream());
  auto new_task = Get(new_stream->submit(Nop()));
  CHECK(new_task->token().generation != next_task->token().generation);
  CHECK(new_task->token().context_id > next_task->token().context_id);
  CheckCompleted(new_task);
  CHECK(new_context->close().ok());
  CHECK(f.runtime.shutdown().ok());
  CHECK(f.runtime.shutdown().ok());
}

void OrderAndEvents() {
  Fixture f;
  auto context = Get(f.device->createContext());
  auto a = Get(context->createStream());
  auto b = Get(context->createStream());
  auto c = Get(context->createStream());
  auto buffer = Get(context->allocateBuffer(64));
  auto event = Get(context->createEvent());
  for (uint32_t i = 0; i < 100; ++i) Get(a->submit(Fill(buffer, i)));
  CHECK(a->synchronize(5000).ok());
  auto* bytes = static_cast<unsigned char*>(Get(buffer->map()));
  for (size_t i = 0; i < buffer->size(); ++i) CHECK(bytes[i] == 99);
  CHECK(buffer->unmap().ok());

#ifndef NDEBUG
  // Both the original and the new generation exist before anything executes.
  // The new generation remains blocked while the old wait and successor finish.
  internal::pauseCpuExecutionsForTest(*f.device);
  internal::pauseCpuDelaysForTest(*f.device);
  auto predecessor = Get(a->submit(Fill(buffer, 0x21)));
  WaitSubmitted(predecessor);
  CHECK(event->record(*a).ok());
  CHECK(b->waitEvent(*event).ok());
  auto successor = Get(b->submit(Fill(buffer, 0x42)));
  Command delay;
  delay.opcode = Opcode::Delay;
  auto later = Get(c->submit(delay));
  WaitSubmitted(later);
  CHECK(event->record(*c).ok());
  internal::resumeCpuExecutionsForTest(*f.device);
  CheckCompleted(successor);
  const auto before = internal::taskTimesForTest(*predecessor);
  const auto after = internal::taskTimesForTest(*successor);
  CHECK(before.accepted_ns && before.accepted_ns <= before.ready_ns);
  CHECK(before.ready_ns <= before.backend_submit_ns);
  CHECK(before.backend_submit_ns <= before.backend_complete_ns);
  CHECK(before.backend_complete_ns <= before.terminal_ns);
  CHECK(before.terminal_ns <= after.backend_submit_ns);
  CHECK(event->wait(0).status().code == StatusCode::Timeout);
  bytes = static_cast<unsigned char*>(Get(buffer->map()));
  for (size_t i = 0; i < buffer->size(); ++i) CHECK(bytes[i] == 0x42);
  CHECK(buffer->unmap().ok());
  internal::resumeCpuDelaysForTest(*f.device);
  CHECK(Get(event->wait(5000)).state == TaskState::Completed);
#else
  auto predecessor = Get(a->submit(Fill(buffer, 0x21)));
  CHECK(event->record(*a).ok());
  CHECK(b->waitEvent(*event).ok());
  auto successor = Get(b->submit(Fill(buffer, 0x42)));
  CheckCompleted(successor);
#endif
  CHECK(context->synchronize(5000).ok());
  CHECK(context->close().ok());
}

#ifndef NDEBUG
void AdmissionAndLifetime() {
  Fixture f;
  auto context = Get(f.device->createContext({2, 1}));
  auto stream = Get(context->createStream());
  auto buffer = Get(context->allocateBuffer(128));
  std::weak_ptr<Buffer> weak = buffer;
  internal::pauseCpuExecutionsForTest(*f.device);
  Command fill = Fill(buffer, 7);
  auto first = Get(stream->submit(fill));
  WaitSubmitted(first);
  auto second = Get(stream->submit(Nop()));
  CHECK(first->token().sequence == 1 && second->token().sequence == 2);
  CHECK(stream->submit(Nop()).status().code == StatusCode::QueueFull);
  fill.buffers.clear();
  buffer.reset();
  CHECK(!weak.expired());
  CHECK(first->wait(0).status().code == StatusCode::Timeout);
  internal::resumeCpuExecutionsForTest(*f.device);
  CheckCompleted(first);
  CheckCompleted(second);
  auto third = Get(stream->submit(Nop()));
  CHECK(third->token().sequence == 3);
  CheckCompleted(third);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!weak.expired()) {
    CHECK(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
  CHECK(context->close().ok());

  auto retry_context = Get(f.device->createContext({2, 1}));
  auto retry_a = Get(retry_context->createStream());
  auto retry_b = Get(retry_context->createStream());
  internal::pauseCpuExecutionsForTest(*f.device);
  const auto retries_before = internal::cpuQueueFullCountForTest(*f.device);
  auto inflight = Get(retry_a->submit(Nop()));
  WaitSubmitted(inflight);
  auto retried = Get(retry_b->submit(Nop()));
  const auto retry_token = retried->token();
  const auto retry_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (internal::cpuQueueFullCountForTest(*f.device) == retries_before) {
    CHECK(std::chrono::steady_clock::now() < retry_deadline);
    std::this_thread::yield();
  }
  CHECK(retry_token.sequence == 2);
  internal::resumeCpuExecutionsForTest(*f.device);
  CheckCompleted(inflight);
  CheckCompleted(retried);
  CHECK(retried->token() == retry_token);
  CHECK(retry_context->close().ok());

  auto mapped_context = Get(f.device->createContext());
  auto mapped = Get(mapped_context->allocateBuffer(64));
  auto* address = static_cast<unsigned char*>(Get(mapped->map()));
  address[0] = 0x55;
  CHECK(mapped_context->close().code == StatusCode::Busy);
  CHECK(address[0] == 0x55);
  CHECK(mapped->map().status().code == StatusCode::Closed);
  CHECK(mapped->unmap().ok());
  CHECK(mapped_context->close().ok());
  CHECK(mapped_context->close().ok());

  for (bool close_stream : {true, false}) {
    auto closing = Get(f.device->createContext({2, 1}));
    auto closing_stream = Get(closing->createStream());
    internal::pauseCpuExecutionsForTest(*f.device);
    auto running = Get(closing_stream->submit(Nop()));
    WaitSubmitted(running);
    auto queued = Get(closing_stream->submit(Nop()));
    Status close_status;
    std::thread closer([&] {
      close_status = close_stream ? closing_stream->close() : closing->close();
    });
    std::thread waiter([&] {
      CHECK(Get(running->wait(10000)).state == TaskState::Completed);
    });
    const auto closing_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
      const auto attempt = closing_stream->submit(Nop());
      CHECK(!attempt.ok());
      if (attempt.status().code == StatusCode::Closed) break;
      CHECK(attempt.status().code == StatusCode::QueueFull);
      CHECK(std::chrono::steady_clock::now() < closing_deadline);
      std::this_thread::yield();
    }
    internal::resumeCpuExecutionsForTest(*f.device);
    closer.join();
    waiter.join();
    CHECK(close_status.ok());
    CHECK(Get(running->wait(5000)).state == TaskState::Completed);
    CHECK(Get(queued->wait(5000)).state == TaskState::Canceled);

    CHECK(closing->close().ok());
  }

  auto orphan_context = Get(f.device->createContext());
  auto orphan_buffer = Get(orphan_context->allocateBuffer(32));
  auto* orphan_map = static_cast<unsigned char*>(Get(orphan_buffer->map()));
  orphan_map[0] = 0x73;
  orphan_context.reset();  // Destructor leaves mapped storage alive.
  CHECK(f.runtime.shutdown().code == StatusCode::Busy);
  CHECK(f.runtime.initialize().code == StatusCode::Busy);
  CHECK(f.runtime.enumerateDevices().empty());
  CHECK(f.device->createContext().status().code == StatusCode::Closed);
  CHECK(orphan_map[0] == 0x73);
  CHECK(orphan_buffer->unmap().ok());
  CHECK(f.runtime.shutdown().ok());
}

void FailurePropagation() {
  Fixture f;
  auto context = Get(f.device->createContext());
  auto a = Get(context->createStream());
  auto b = Get(context->createStream());
  auto buffer = Get(context->allocateBuffer(16));
  auto* data = static_cast<unsigned char*>(Get(buffer->map()));
  std::memset(data, 0x31, buffer->size());
  CHECK(buffer->unmap().ok());
  auto event = Get(context->createEvent());
  internal::pauseCpuExecutionsForTest(*f.device);
  auto first = Get(a->submit(Nop()));
  WaitSubmitted(first);
  CHECK(event->record(*a).ok());
  CHECK(b->waitEvent(*event).ok());
  auto dependent = Get(b->submit(Fill(buffer, 0xff)));
  internal::failNextCpuExecutionForTest(*f.device);
  internal::resumeCpuExecutionsForTest(*f.device);
  CHECK(Get(first->wait(5000)).state == TaskState::Failed);
  const auto result = Get(dependent->wait(5000));
  CHECK(result.state == TaskState::Failed);
  CHECK(result.status.code == StatusCode::DependencyFailed);
  CHECK(a->synchronize(5000).code == StatusCode::InternalError);
  CHECK(b->synchronize(5000).code == StatusCode::DependencyFailed);
  data = static_cast<unsigned char*>(Get(buffer->map()));
  for (size_t i = 0; i < buffer->size(); ++i) CHECK(data[i] == 0x31);
  CHECK(buffer->unmap().ok());
  CHECK(context->close().ok());
}
#endif

void Stress() {
  Fixture f;
  for (int producers : {1, 2, 4, 8}) {
    for (int stream_count : {1, 2, 4, 8}) {
      auto context = Get(f.device->createContext({256, 4}));
      std::vector<std::shared_ptr<Stream>> streams;
      for (int i = 0; i < stream_count; ++i)
        streams.push_back(Get(context->createStream()));
      std::vector<std::vector<std::shared_ptr<Task>>> tasks(producers);
      std::atomic<int> ready{0};
      std::atomic<bool> go{false};
      std::vector<std::thread> threads;
      for (int p = 0; p < producers; ++p) {
        threads.emplace_back([&, p] {
          ++ready;
          while (!go.load()) std::this_thread::yield();
          for (int n = 0; n < 32; ++n) {
            auto& stream = streams[(p + n) % stream_count];
            for (;;) {
              auto submitted = stream->submit(Nop());
              if (submitted.ok()) {
                tasks[p].push_back(std::move(submitted).value());
                break;
              }
              CHECK(submitted.status().code == StatusCode::QueueFull);
              std::this_thread::yield();
            }
          }
        });
      }
      while (ready.load() != producers) std::this_thread::yield();
      go = true;
      for (auto& thread : threads) thread.join();
      std::vector<uint64_t> sequences;
      for (const auto& producer : tasks)
        for (const auto& task : producer) {
          CheckCompleted(task);
          sequences.push_back(task->token().sequence);
        }
      std::sort(sequences.begin(), sequences.end());
      for (size_t i = 0; i < sequences.size(); ++i)
        CHECK(sequences[i] == i + 1);
      CHECK(context->synchronize(5000).ok());
      CHECK(context->close().ok());
    }
  }
}

void FastCompletions() {
  Fixture f;
  auto context = Get(f.device->createContext());
  auto stream = Get(context->createStream());
  std::vector<std::shared_ptr<Task>> tasks;
  tasks.reserve(10000);
  while (tasks.size() < 10000) {
    auto result = stream->submit(Nop());
    if (result.ok())
      tasks.push_back(std::move(result).value());
    else {
      CHECK(result.status().code == StatusCode::QueueFull);
      std::this_thread::yield();
    }
  }
  for (size_t i = 0; i < tasks.size(); ++i) {
    CheckCompleted(tasks[i]);
    CHECK(tasks[i]->token().sequence == i + 1);
  }
  CHECK(context->close().ok());
}
// A re-recorded Event may point back to a different Stream, but every
// concrete edge must refer to an earlier generation.
void LargeDag() {
  Runtime runtime;
  CHECK(runtime.initialize().ok());
  auto device = Get(runtime.openDevice(BackendKind::Cpu));
  auto ctx = Get(device->createContext({4096, 16}));
  std::vector<std::shared_ptr<miniaccel::Stream>> streams;
  for (int i = 0; i < 8; i++) streams.push_back(Get(ctx->createStream()));
  auto event = Get(ctx->createEvent());
  std::vector<std::shared_ptr<miniaccel::Task>> tasks;
  for (unsigned i = 0; i < 1024; ++i) {
    auto& current = streams[i % 8];
    if (i) CHECK(current->waitEvent(*event).ok());
    auto task = Get(current->submit({}));
    CHECK(task->token().sequence == 3 * i + 1);
    tasks.push_back(task);
    CHECK(event->record(*current).ok());
  }
  CHECK(ctx->synchronize(30000).ok());
  uint64_t previous = 0;
  for (auto& task : tasks) {
    CHECK(Get(task->wait(0)).state == TaskState::Completed);
#ifndef NDEBUG
    auto times = miniaccel::internal::taskTimesForTest(*task);
    CHECK(times.backend_submit_ns >= previous);
    previous = times.terminal_ns;
#endif
  }
  (void)previous;
  CHECK(runtime.shutdown().ok());
}
}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::string name = argv[1];
  if (name == "absent" || name == "present")
    DeviceContract(name == "present");
  else if (name == "basic")
    Basic();
  else if (name == "event")
    OrderAndEvents();
#ifndef NDEBUG
  else if (name == "lifetime")
    AdmissionAndLifetime();
  else if (name == "failure")
    FailurePropagation();
#else
  else if (name == "lifetime" || name == "failure")
    return 77;  // Fault controls are deliberately absent from release builds.
#endif
  else if (name == "dag")
    LargeDag();
  else if (name == "stress")
    Stress();
  else if (name == "fast")
    FastCompletions();
  else
    CHECK(false);
  std::cout << "runtime " << name << " passed\n";
}
