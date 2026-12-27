#include <fcntl.h>
#include <sys/eventfd.h>

#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string_view>
#include <thread>
#include <vector>

#include "backends/kernel/kernel_driver_backend.hpp"
#include "test.hpp"

namespace {
using miniaccel::StatusCode;
using miniaccel::internal::BackendCompletion;
using miniaccel::internal::KernelDriverBackend;

class FakeDriver final : public KernelDriverBackend {
 public:
  FakeDriver() : KernelDriverBackend("/dev/null") {}
  int OpenDevice() override { return eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); }
  alignas(64) char memory[64];
  int frees = 0;
  int Allocate(int, Allocation& b) override {
    b.handle = 9;
    b.offset = error == EPROTO ? 1 : 65536;
    return error == EPROTO ? 0 : error;
  }
  int Free(int, const Allocation&) override {
    ++frees;
    return error == EPROTO ? 0 : error;
  }
  int Map(int, Allocation& b) override {
    b.address = memory;
    return error;
  }
  int Unmap(const Allocation&) override { return error; }
  Query reply{1, 64, 16, 256, 3};
  int error = 0;
  int queries = 0;
  int creates = 0;
  int destroys = 0;
  uint32_t next = 41;
  int Create(int, uint32_t inflight, uint32_t* handle) override {
    CHECK(inflight == 4);
    ++creates;
    *handle = next;
    return error;
  }
  int Destroy(int, uint32_t handle) override {
    CHECK(handle == 41);
    ++destroys;
    return error;
  }
  int QueryDevice(int fd, Query* out) override {
    CHECK((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
    ++queries;
    *out = reply;
    return error;
  }
};

int CountFds() {
  int count = 0;
  for (const auto& entry :
       std::filesystem::directory_iterator("/proc/self/fd")) {
    (void)entry;
    ++count;
  }
  return count;
}

void Discovery() {
  const int before = CountFds();
  KernelDriverBackend missing("/proc/self/fd/miniaccel-missing");
  CHECK(missing.initialize().code == StatusCode::BackendUnavailable);
  KernelDriverBackend wrong("/dev/null");
  auto status = wrong.initialize();
  CHECK(status.code == StatusCode::IoError);
  CHECK(status.message.find(std::to_string(ENOTTY)) != std::string::npos);
  FakeDriver driver;
  for (int i = 0; i < 32; ++i) {
    driver.reply.version = 2;
    CHECK(driver.initialize().code == StatusCode::BackendUnavailable);
    driver.reply.version = 1;
    driver.error = ENODEV;
    CHECK(driver.initialize().code == StatusCode::BackendUnavailable);
    driver.error = 0;
  }
  for (auto* field :
       {&driver.reply.contexts, &driver.reply.inflight, &driver.reply.depth}) {
    auto saved = *field;
    *field = 0;
    CHECK(driver.initialize().code == StatusCode::IoError);
    *field = saved;
  }
  driver.reply.inflight = 17;
  CHECK(driver.initialize().code == StatusCode::IoError);
  driver.reply.inflight = 16;
  driver.reply.depth = 257;
  CHECK(driver.initialize().code == StatusCode::IoError);
  driver.reply.depth = 256;
  driver.reply.bits = 4;
  CHECK(driver.initialize().code == StatusCode::BackendUnavailable);
  CHECK(driver.capabilities().opcode_bits == 0);
  CHECK(CountFds() == before);
  driver.reply.bits = (1ULL << 63) | 31;
  CHECK(driver.initialize().ok());
  int queries = driver.queries;
  CHECK(driver.initialize().ok() && driver.queries == queries);
  CHECK(CountFds() == before + 2);
  CHECK(driver.capabilities().opcode_bits == 3);
  uint64_t id = 777;
  CHECK(driver.submit(1, {miniaccel::internal::Opcode::Fill, {}}, &id).code ==
            StatusCode::Unsupported &&
        id == 777);
  CHECK(driver.allocateBuffer(1, 64, 64).status().code ==
        StatusCode::InvalidHandle);
  CHECK(driver.createContext({256, 4}).ok());
  driver.error = ENOTTY;
  CHECK(driver.allocateBuffer(41, 64, 64).status().code ==
        StatusCode::Unsupported);
  driver.error = ENOSPC;
  CHECK(driver.allocateBuffer(41, 64, 64).status().code ==
        StatusCode::OutOfMemory);
  driver.error = EPROTO;
  CHECK(!driver.allocateBuffer(41, 64, 64).ok() && driver.frees == 1);
  driver.error = 0;
  CHECK(driver.allocateBuffer(41, 64, 64).ok());
  driver.error = EIO;
  CHECK(!driver.mapBuffer(9).ok());
  driver.error = 0;
  CHECK(driver.mapBuffer(9).value() == driver.memory);
  CHECK(driver.mapBuffer(9).value() == driver.memory);
  driver.error = EIO;
  CHECK(driver.unmapBuffer(9).ok());
  CHECK(!driver.unmapBuffer(9).ok());
  CHECK(driver.releaseBuffer(9).code == StatusCode::Busy);
  driver.error = 0;
  CHECK(driver.unmapBuffer(9).ok());
  driver.error = EIO;
  CHECK(!driver.releaseBuffer(9).ok());
  driver.error = 0;
  CHECK(driver.releaseBuffer(9).ok());
  CHECK(!driver.releaseBuffer(9).ok());
  CHECK(driver.allocateBuffer(41, 64, 64).ok());
  CHECK(driver.mapBuffer(9).ok());
  driver.error = EIO;
  driver.abandonBuffer(9, 1);
  CHECK(driver.prepareShutdown().code == StatusCode::IoError);
  driver.error = 0;
  CHECK(driver.destroyContext(41).ok());
  std::vector<BackendCompletion> out;
  CHECK(driver.pollCompletions(out, 1).code == StatusCode::Timeout &&
        out.empty());
  std::thread waiter([&] {
    CHECK(driver.pollCompletions(out, -1).code == StatusCode::Closed);
  });
  driver.shutdown();
  waiter.join();
  driver.shutdown();
  CHECK(CountFds() == before && out.empty());
  CHECK(driver.initialize().ok());
}
void ContextErrors() {
  FakeDriver driver;
  driver.reply.inflight = 4;
  CHECK(driver.createContext({}).status().code == StatusCode::Closed);
  CHECK(driver.initialize().ok());
  for (auto limit : {0u, 5u, 17u})
    CHECK(driver.createContext({256, limit}).status().code ==
          StatusCode::InvalidArgument);
  CHECK(driver.createContext({0, 4}).status().code ==
        StatusCode::InvalidArgument);
  CHECK(driver.creates == 0);
  driver.error = EINVAL;
  CHECK(driver.createContext({256, 4}).status().code ==
        StatusCode::InvalidArgument);
  driver.error = ENOMEM;
  CHECK(driver.createContext({256, 4}).status().code ==
        StatusCode::OutOfMemory);
  driver.error = ENOSPC;
  CHECK(driver.createContext({256, 4}).status().code == StatusCode::IoError);
  driver.error = 0;
  driver.next = 0;
  CHECK(driver.createContext({256, 4}).status().code == StatusCode::IoError);
  driver.next = 41;
  auto created = driver.createContext({256, 4});
  CHECK(created.ok() && created.value() == 41);
  CHECK(driver.createContext({256, 4}).status().code == StatusCode::IoError);
  CHECK(driver.destroyContext(0).code == StatusCode::InvalidHandle);
  CHECK(driver.destroyContext((1ULL << 32) + 41).code ==
        StatusCode::InvalidHandle);
  CHECK(driver.destroys == 0);
  driver.error = EBUSY;
  CHECK(driver.destroyContext(41).code == StatusCode::Busy);
  driver.error = ENOENT;
  CHECK(driver.destroyContext(41).code == StatusCode::InvalidHandle);
  driver.error = 0;
  CHECK(driver.destroyContext(41).ok());
  CHECK(driver.destroyContext(41).code == StatusCode::InvalidHandle);
  CHECK(driver.destroys == 3);
  driver.shutdown();
  CHECK(driver.destroyContext(41).code == StatusCode::Closed);
  std::cout
      << "PASS context validation, rollback, EINVAL, ENOENT, EBUSY retry\n";
}

void NativeControl() {
  KernelDriverBackend first, second;
  CHECK(first.initialize().ok() && second.initialize().ok());
  CHECK(first.capabilities().opcode_bits == 3);
  CHECK(first.createContext({256, 17}).status().code ==
        StatusCode::InvalidArgument);
  auto a = first.createContext({256, 1});
  auto b = second.createContext({256, 16});
  CHECK(a.ok() && b.ok() && a.value() && b.value());
  CHECK(second.destroyContext(a.value()).code == StatusCode::InvalidHandle);
  CHECK(first.destroyContext(a.value()).ok());
  CHECK(first.destroyContext(a.value()).code == StatusCode::InvalidHandle);
  CHECK(second.destroyContext(b.value()).ok());
  CHECK(first.createContext({}).ok());
  first.shutdown();
  first.shutdown();
  std::cout << "PASS kernel backend real QUERY CREATE DESTROY and fd cleanup\n";
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "native") {
    NativeControl();
    return 0;
  }
  CHECK(argc == 1);
  ContextErrors();
  int before = CountFds();
  Discovery();
  CHECK(CountFds() == before);
  std::cout << "PASS discovery, ABI, capacity, capability mask, fd lifetime "
               "and shutdown\n";
}
