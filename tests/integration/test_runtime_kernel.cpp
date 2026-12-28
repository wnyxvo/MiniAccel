#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "miniaccel/runtime.hpp"
#include "runtime/testing.hpp"
#include "test.hpp"

namespace {
using miniaccel::BackendKind;
using miniaccel::Command;
using miniaccel::Opcode;
using miniaccel::Runtime;
using miniaccel::StatusCode;

template <class T>
T Get(miniaccel::Result<T> result) {
  if (!result.ok()) std::cerr << result.status().message << '\n';
  CHECK(result.ok());
  return std::move(result).value();
}

void Control() {
  Runtime runtime;
  CHECK(runtime.initialize().ok() && runtime.initialize().ok());
  auto cpu = Get(runtime.openDevice(BackendKind::Cpu));
  auto kernel = Get(runtime.openDevice(BackendKind::Kernel));
  CHECK(cpu->info().capability_bits == 31);
  CHECK(kernel->info().capability_bits == 3);
  CHECK(runtime.openDevice(BackendKind::Kernel, 1).status().code ==
        StatusCode::InvalidArgument);
  CHECK(kernel->createContext({256, 17}).status().code ==
        StatusCode::InvalidArgument);
  auto a = Get(cpu->createContext());
  auto b = Get(kernel->createContext({1, 1}));
  auto c = Get(cpu->createContext());
  auto d = Get(kernel->createContext());
#ifndef NDEBUG
  using miniaccel::internal::contextIdForTest;
  CHECK(contextIdForTest(*a) > 0 &&
        contextIdForTest(*a) < contextIdForTest(*b));
  CHECK(contextIdForTest(*b) < contextIdForTest(*c));
  CHECK(contextIdForTest(*c) < contextIdForTest(*d));
  CHECK(miniaccel::internal::cpuQueueFullCountForTest(*kernel) == 0);
  std::cout << "CPU/Kernel/CPU/Kernel Context IDs " << contextIdForTest(*a)
            << " " << contextIdForTest(*b) << " " << contextIdForTest(*c) << " "
            << contextIdForTest(*d) << '\n';
#endif
  auto stream = Get(b->createStream());
  for (auto op : {Opcode::Fill, Opcode::Copy, Opcode::VectorAdd}) {
    Command cmd{};
    cmd.opcode = op;
    cmd.bytes = 64;
    for (int i = 0; i < (op == Opcode::Fill   ? 1
                         : op == Opcode::Copy ? 2
                                              : 3);
         ++i)
      cmd.buffers.push_back(Get(b->allocateBuffer(64)));
    CHECK(stream->submit(cmd).status().code == StatusCode::Unsupported);
  }
  auto event = Get(b->createEvent());
  Command invalid{};
  invalid.delay_ms = 1;
  CHECK(stream->submit(invalid).status().code == StatusCode::InvalidArgument);
  invalid.opcode = Opcode::Delay;
  invalid.delay_ms = 1001;
  CHECK(stream->submit(invalid).status().code == StatusCode::InvalidArgument);
  auto first_nop = Get(stream->submit({}));
  CHECK(first_nop->token().sequence == 1);
  CHECK(Get(first_nop->wait(5000)).state == miniaccel::TaskState::Completed);
  CHECK(event->record(*stream).ok());
  CHECK(Get(event->wait(5000)).state == miniaccel::TaskState::Completed);
  auto buf = Get(b->allocateBuffer(65));
  auto addr = Get(buf->map());
  CHECK(addr == Get(buf->map()) && uintptr_t(addr) % 64 == 0);
  CHECK(buf->unmap().ok());
  CHECK(stream->synchronize(0).ok());
  CHECK(b->close().code == StatusCode::Busy);
  CHECK(buf->map().status().code == StatusCode::Closed);
  CHECK(buf->unmap().ok());
  CHECK(b->close().ok() && b->close().ok());
  CHECK(stream->submit({}).status().code == StatusCode::Closed);
  CHECK(c->close().ok());
  auto cpu_stream = Get(a->createStream());
  auto task = Get(cpu_stream->submit({}));
  CHECK(Get(task->wait(5000)).state == miniaccel::TaskState::Completed);
  auto mapped = Get(a->allocateBuffer(64));
  CHECK(Get(mapped->map()) != nullptr);
  CHECK(runtime.shutdown().code == StatusCode::Busy);
  CHECK(runtime.initialize().code == StatusCode::Busy);
  CHECK(d->createStream().status().code == StatusCode::Closed);
  CHECK(kernel->createContext().status().code == StatusCode::Closed);
  CHECK(mapped->unmap().ok());
  CHECK(runtime.shutdown().ok() && runtime.shutdown().ok());
  CHECK(runtime.initialize().ok());
  CHECK(kernel->createContext().status().code == StatusCode::Closed);
  auto reopened = Get(runtime.openDevice(BackendKind::Kernel));
  auto last = Get(reopened->createContext());
#ifndef NDEBUG
  CHECK(contextIdForTest(*last) > contextIdForTest(*d));
#endif
  CHECK(runtime.shutdown().ok());
  CHECK(last->createEvent().status().code == StatusCode::Closed);
  std::cout << "PASS dual-device control, synchronous rejection, Busy retry "
               "and reopen\n";
}
void Async() {
  Runtime runtime;
  CHECK(runtime.initialize().ok());
  auto kernel = Get(runtime.openDevice(BackendKind::Kernel));
  auto a = Get(kernel->createContext());
  auto b = Get(kernel->createContext());
  auto first = Get(a->createStream());
  auto second = Get(b->createStream());
  Command delay{};
  delay.opcode = Opcode::Delay;
  delay.delay_ms = 200;
  auto delayed = Get(first->submit(delay));
#ifndef NDEBUG
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (Get(delayed->query()).state != miniaccel::TaskState::Submitted) {
    CHECK(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
#endif
  auto nop = Get(second->submit({}));
  CHECK(delayed->token().sequence == 1 && nop->token().sequence == 1);
  CHECK(delayed->token().context_id != nop->token().context_id);
  CHECK(delayed->wait(1).status().code == StatusCode::Timeout);
  CHECK(Get(nop->wait(10000)).state == miniaccel::TaskState::Completed);
  CHECK(Get(delayed->wait(10000)).state == miniaccel::TaskState::Completed);
#ifndef NDEBUG
  auto t1 = miniaccel::internal::taskTimesForTest(*delayed);
  auto t2 = miniaccel::internal::taskTimesForTest(*nop);
  CHECK(t1.backend_complete_ns &&
        t1.backend_complete_ns <= t2.backend_complete_ns);
#endif
  auto event = Get(a->createEvent());
  auto dependent = Get(a->createStream());
  CHECK(event->record(*first).ok());
  CHECK(dependent->waitEvent(*event).ok());
  auto after = Get(dependent->submit({}));
  CHECK(Get(after->wait(10000)).state == miniaccel::TaskState::Completed);
  CHECK(a->close().ok() && b->close().ok());
#ifndef NDEBUG
  CHECK(miniaccel::internal::acknowledgmentsForTest(*a) == 2);
  CHECK(miniaccel::internal::acknowledgmentsForTest(*b) == 1);
#endif
  std::cout
      << "PASS dual context sequence=1, DELAY timeout, NOP, Event barrier\n";

  auto ctx = Get(kernel->createContext());
  std::vector<std::shared_ptr<miniaccel::Stream>> streams;
  for (int i = 0; i < 8; ++i) streams.push_back(Get(ctx->createStream()));
  uint64_t sequence = 0;
  for (int batch = 0; batch < 100; ++batch) {
    std::vector<std::shared_ptr<miniaccel::Task>> tasks;
    for (int i = 0; i < 100; ++i) {
      auto t = Get(streams[i % streams.size()]->submit({}));
      CHECK(t->token().sequence == ++sequence);
      tasks.push_back(std::move(t));
    }
    for (const auto& task : tasks) {
      auto result = Get(task->wait(30000));
      CHECK(result.token == task->token());
      CHECK(result.state == miniaccel::TaskState::Completed &&
            result.status.ok());
    }
  }
  CHECK(ctx->close().ok());
#ifndef NDEBUG
  CHECK(miniaccel::internal::acknowledgmentsForTest(*ctx) == 10000);
  std::cout << "PASS 10000 REAP acknowledgments\n";
#endif
  auto draining = Get(kernel->createContext());
  auto live = Get(draining->createStream());
  auto active = Get(live->submit(delay));
  auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (Get(active->query()).state != miniaccel::TaskState::Submitted) {
    CHECK(std::chrono::steady_clock::now() < until);
    std::this_thread::yield();
  }
  auto queued = Get(live->submit({}));
  CHECK(runtime.shutdown().ok());
  CHECK(Get(active->wait(0)).state == miniaccel::TaskState::Completed);
  CHECK(Get(queued->wait(0)).state == miniaccel::TaskState::Canceled);
#ifndef NDEBUG
  CHECK(miniaccel::internal::acknowledgmentsForTest(*draining) == 1);
#endif
  std::cout << "PASS shutdown drains accepted DELAY, cancels waiting NOP\n";
  std::cout << "PASS 10000 NOP on 8 streams, continuous tokens and terminal "
               "results\n";
}
}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  if (std::string_view(argv[1]) == "control")
    Control();
  else if (std::string_view(argv[1]) == "async")
    Async();
  else
    CHECK(false);
}
