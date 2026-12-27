#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "backends/kernel/kernel_driver_backend.hpp"
#include "miniaccel/runtime.hpp"
#include "runtime/testing.hpp"
#include "test.hpp"

namespace {
namespace internal = miniaccel::internal;
using miniaccel::Status;
using miniaccel::StatusCode;
using miniaccel::TaskState;

template <class T>
T Get(miniaccel::Result<T> value) {
  if (!value.ok()) std::cerr << value.status().message << '\n';
  CHECK(value.ok());
  return std::move(value).value();
}

class Gate {
 public:
  void Signal() {
    std::lock_guard<std::mutex> lock(mutex_);
    open_ = true;
    ready_.notify_all();
  }
  void Wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    CHECK(
        ready_.wait_for(lock, std::chrono::seconds(10), [&] { return open_; }));
  }

 private:
  std::mutex mutex_;
  std::condition_variable ready_;
  bool open_ = false;
};

enum class Mode {
  kEarly,
  kReverse,
  kPressure,
  kReap,
  kUnknown,
  kAlloc,
  kMap,
  kUnmap,
  kDrop,
  kSubmitError
};

// Only replace the driver boundary. The real backend still polls a real fd,
// reserves IDs, resolves the two-part key and handles acknowledgment retries.
class Driver final : public internal::KernelDriverBackend {
 public:
  explicit Driver(Mode mode) : mode_(mode) {}
  ~Driver() override {
    shutdown();
    if (writer_ >= 0) close(writer_);
  }
  // In a second reverse-order trial force IDs 1 and 1025 into one bucket.
  std::atomic<bool> collide{false};
  Gate polling, consumed, resolved, submitted, third, allow_third, reaping,
      allow_reap;
  std::atomic<int> attempts{0}, reaps{0}, checks{0}, destroyed{0};
  Gate entered, resume;
  std::atomic<int> frees{}, free_error{};
  alignas(64) unsigned char storage[64];
  std::atomic<int> reap_error{0};
  std::array<uint64_t, 3> ids{};
  std::array<uint64_t, 3> sequences{};

  void Emit(uint32_t handle, uint64_t sequence, uint64_t timestamp) {
    Record record{handle, sequence, TaskState::Completed, 0, timestamp};
    CHECK(write(writer_, &record, sizeof(record)) == sizeof(record));
  }

  Status submit(uint64_t handle, const internal::BackendCommand& cmd,
                uint64_t* id) override {
    auto status = KernelDriverBackend::submit(handle, cmd, id);
    if (!status.ok()) {
      CHECK(*id == 0);
      return status;
    }
    if (collide && *id == 2) *id = 1025;
    ids[handle] = *id;
    if (mode_ == Mode::kEarly) resolved.Wait();
    if (mode_ != Mode::kReverse || (ids[1] && ids[2])) submitted.Signal();
    return status;
  }

  Status pollCompletions(std::vector<internal::BackendCompletion>& out,
                         int timeout) override {
    auto status = KernelDriverBackend::pollCompletions(out, timeout);
    if (status.ok()) {
      for (auto& c : out)
        if (collide && c.id == 2) c.id = 1025;
      resolved.Signal();
    }
    return status;
  }

  Status acknowledgeCompletion(uint64_t id) override {
    return KernelDriverBackend::acknowledgeCompletion(
        collide && id == 1025 ? 2 : id);
  }

 private:
  void Block(Mode m) {
    if (mode_ == m) {
      entered.Signal();
      resume.Wait();
    }
  }
  int Allocate(int, Allocation& a) override {
    Block(Mode::kAlloc);
    a.handle = 12;
    a.offset = 65536;
    return 0;
  }
  int Map(int, Allocation& a) override {
    Block(Mode::kMap);
    a.address = storage;
    return 0;
  }
  int Unmap(const Allocation&) override {
    Block(Mode::kUnmap);
    return 0;
  }
  int Free(int, const Allocation&) override {
    Block(Mode::kDrop);
    if (free_error) return free_error;
    ++frees;
    return 0;
  }
  int OpenDevice() override {
    int fds[2];
    CHECK(pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0);
    writer_ = fds[1];
    return fds[0];
  }
  int QueryDevice(int, Query* out) override {
    *out = {1, 64, 16, 256, 3};
    return 0;
  }
  int Create(int, uint32_t, uint32_t* handle) override {
    *handle = ++contexts_;
    return 0;
  }
  int Destroy(int, uint32_t) override {
    ++destroyed;
    return 0;
  }
  int WaitReadable(int fd, int wake, int timeout) override {
    polling.Signal();
    if (mode_ == Mode::kEarly && !std::exchange(poll_interrupted, true))
      return EINTR;
    return KernelDriverBackend::WaitReadable(fd, wake, timeout);
  }
  int ReadRecords(int fd, Batch* records, size_t* count) override {
    if (mode_ == Mode::kEarly && !std::exchange(read_interrupted, true))
      return EINTR;
    auto n = read(fd, records->data(), sizeof(*records));
    if (n < 0) return errno;
    CHECK(n > 0 && n % sizeof(Record) == 0);
    *count = n / sizeof(Record);
    consumed.Signal();
    return 0;
  }
  int SubmitJob(int, uint32_t handle, const internal::BackendCommand&,
                uint64_t* sequence) override {
    int attempt = ++attempts;
    if (mode_ == Mode::kSubmitError) return EIO;
    if (mode_ == Mode::kPressure) {
      if (attempt < 3) return EAGAIN;
      if (attempt == 3) {
        third.Signal();
        allow_third.Wait();
      }
    }
    *sequence = ++sequences.at(handle);
    if (mode_ != Mode::kReverse) Emit(handle, *sequence, 100 + handle);
    if (mode_ == Mode::kEarly) consumed.Wait();
    return 0;
  }
  int Reap(int, uint32_t handle, uint64_t sequence) override {
    CHECK(sequence && sequence <= sequences.at(handle));
    ++reaps;
    if (mode_ == Mode::kReap) {
      reaping.Signal();
      allow_reap.Wait();
    }
    int error = reap_error.load();
    if (error == EBUSY) reap_error = 0;
    return error;
  }
  int CheckTerminal(int, uint32_t, uint64_t) override {
    ++checks;
    return 0;
  }
  const Mode mode_;
  int writer_ = -1;
  bool poll_interrupted = false, read_interrupted = false;
  uint32_t contexts_ = 0;
};

struct Fixture {
  explicit Fixture(Mode mode) : driver(std::make_shared<Driver>(mode)) {
    internal::injectKernelForTest(driver);
    CHECK(runtime.initialize().ok());
    device = Get(runtime.openDevice(miniaccel::BackendKind::Kernel));
    driver->polling.Wait();
  }
  std::shared_ptr<Driver> driver;
  miniaccel::Runtime runtime;
  std::shared_ptr<miniaccel::Device> device;
};

void Early() {
  Fixture f(Mode::kEarly);
  auto ctx = Get(f.device->createContext());
  auto stream = Get(ctx->createStream());
  auto t = Get(stream->submit({}));
  CHECK(Get(t->wait(5000)).state == TaskState::Completed);
  CHECK(ctx->close().ok());
  CHECK(f.driver->reaps == 1 && internal::acknowledgmentsForTest(*ctx) == 1);
  CHECK(f.runtime.shutdown().ok());

  Driver duplicate(Mode::kUnknown);
  CHECK(duplicate.initialize().ok());
  auto handle = Get(duplicate.createContext({}));
  uint64_t id{};
  CHECK(duplicate.submit(handle, {}, &id).ok());
  std::vector<internal::BackendCompletion> first;
  CHECK(duplicate.pollCompletions(first, 1000).ok() && first.size() == 1);
  duplicate.Emit(handle, 1, 101);
  CHECK(duplicate.pollCompletions(first, 1000).code == StatusCode::IoError);
  CHECK(first.size() == 1 && duplicate.reaps == 0);
  CHECK(duplicate.acknowledgeCompletion(id).ok() && duplicate.reaps == 1);
  CHECK(duplicate.destroyContext(handle).ok());
  Driver orphan(Mode::kUnknown);
  CHECK(orphan.initialize().ok());
  orphan.Emit(42, 1, 100);
  std::vector<internal::BackendCompletion> out;
  CHECK(orphan.pollCompletions(out, 1000).code == StatusCode::IoError);
  CHECK(out.empty() && orphan.reaps == 0);
  CHECK(orphan.createContext({}).status().code ==
        StatusCode::BackendUnavailable);
  std::cout
      << "PASS early read before both publications, unknown completion fault\n";
}

void Reverse() {
  Fixture f(Mode::kReverse);
  auto a = Get(f.device->createContext());
  auto b = Get(f.device->createContext());
  auto sa = Get(a->createStream());
  auto sb = Get(b->createStream());
  auto ta = Get(sa->submit({}));
  auto tb = Get(sb->submit({}));
  f.driver->submitted.Wait();
  CHECK(f.driver->ids[1] && f.driver->ids[2] &&
        f.driver->ids[1] != f.driver->ids[2]);
  CHECK(f.driver->sequences[1] == 1 && f.driver->sequences[2] == 1);
  f.driver->Emit(2, 1, 201);
  CHECK(Get(tb->wait(5000)).token == tb->token());
  CHECK(ta->wait(0).status().code == StatusCode::Timeout);
  f.driver->Emit(1, 1, 301);
  CHECK(Get(ta->wait(5000)).token == ta->token());
  CHECK(internal::taskTimesForTest(*tb).backend_complete_ns == 201);
  CHECK(internal::taskTimesForTest(*ta).backend_complete_ns == 301);
  CHECK(f.runtime.shutdown().ok() && f.driver->reaps == 2);
  std::cout << "PASS two contexts sequence=1, B then A, distinct IDs and "
               "timestamps\n";
}

void Collision() {
  Fixture f(Mode::kReverse);
  f.driver->collide = true;
  auto a = Get(f.device->createContext());
  auto b = Get(f.device->createContext());
  auto sa = Get(a->createStream()), sb = Get(b->createStream());
  auto first = Get(sa->submit({})), second = Get(sb->submit({}));
  f.driver->submitted.Wait();
  uint32_t old = f.driver->ids[1] == 1 ? 1 : 2;
  CHECK(f.driver->ids[old] == 1 && f.driver->ids[3 - old] == 1025);
  f.driver->Emit(old, 1, 200);
  CHECK(Get((old == 1 ? first : second)->wait(5000)).state ==
        TaskState::Completed);
  CHECK((old == 1 ? second : first)->wait(0).status().code ==
        StatusCode::Timeout);
  f.driver->Emit(3 - old, 1, 300);
  CHECK(Get((old == 1 ? second : first)->wait(5000)).state ==
        TaskState::Completed);
  CHECK(f.runtime.shutdown().ok() && f.driver->reaps == 2);
  std::cout << "PASS remove older of colliding backend IDs first\n";
}

void Pressure() {
  Fixture f(Mode::kPressure);
  auto ctx = Get(f.device->createContext({1, 1}));
  auto stream = Get(ctx->createStream());
  auto task = Get(stream->submit({}));
  auto token = task->token();
  f.driver->third.Wait();
  CHECK(f.driver->attempts == 3 && !f.driver->sequences[1]);
  CHECK(Get(task->query()).state == TaskState::Ready);
  CHECK(stream->submit({}).status().code == StatusCode::QueueFull);
  f.driver->allow_third.Signal();
  CHECK(Get(task->wait(5000)).token == token);
  CHECK(f.driver->sequences[1] == 1 && f.driver->ids[1] == 1);
  auto next = Get(stream->submit({}));
  CHECK(next->token().sequence == token.sequence + 1);
  CHECK(Get(next->wait(5000)).state == TaskState::Completed);
  CHECK(f.runtime.shutdown().ok() && f.driver->reaps == 2);
  std::cout
      << "PASS EAGAIN twice, stable token, one pending slot, continuous IDs\n";
}

void BufferRace() {
  for (auto mode : {Mode::kAlloc, Mode::kMap, Mode::kUnmap, Mode::kDrop}) {
    Fixture f(mode);
    auto c = Get(f.device->createContext());
    auto stream = Get(c->createStream());
    std::shared_ptr<miniaccel::Buffer> b;
    if (mode != Mode::kAlloc) b = Get(c->allocateBuffer(64));
    if (mode == Mode::kUnmap) Get(b->map());
    std::thread op([&] {
      if (mode == Mode::kAlloc)
        CHECK(c->allocateBuffer(64).status().code == StatusCode::Closed);
      if (mode == Mode::kMap) CHECK(Get(b->map()) == f.driver->storage);
      if (mode == Mode::kUnmap) CHECK(b->unmap().ok());
      if (mode == Mode::kDrop) b.reset();
    });
    f.driver->entered.Wait();
    Status close;
    std::thread closer([&] { close = c->close(); });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (c->createEvent().ok()) {
      CHECK(std::chrono::steady_clock::now() < deadline);
      std::this_thread::yield();
    }
    CHECK(stream->submit({}).status().code == StatusCode::Closed);
    CHECK(!f.driver->destroyed);
    f.driver->resume.Signal();
    op.join();
    closer.join();
    if (mode == Mode::kMap) {
      CHECK(close.code == StatusCode::Busy && b->unmap().ok());
      f.driver->free_error = EIO;
      CHECK(c->close().code == StatusCode::IoError);
      f.driver->free_error = 0;
      CHECK(c->close().ok());
    } else
      CHECK(close.ok());
    CHECK(f.driver->frees == 1 && f.driver->destroyed == 1);
    CHECK(f.runtime.shutdown().ok());
  }
  Fixture f(Mode::kSubmitError);
  auto c = Get(f.device->createContext());
  auto a = Get(c->createStream()), b = Get(c->createStream());
  auto event = Get(c->createEvent());
  auto failed = Get(a->submit({}));
  CHECK(event->record(*a).ok() && b->waitEvent(*event).ok());
  auto child = Get(b->submit({}));
  CHECK(Get(failed->wait(5000)).state == TaskState::Failed);
  CHECK(Get(child->wait(5000)).status.code == StatusCode::DependencyFailed);
  CHECK(f.runtime.shutdown().ok() && f.driver->attempts == 1 &&
        !f.driver->reaps);
  std::cout
      << "PASS close interleavings, retry, submit EIO and dependency failure\n";
}
void ReapFailure() {
  for (int error : {EBUSY, EIO, ENOENT}) {
    Fixture f(Mode::kReap);
    f.driver->reap_error = error;
    auto ctx = Get(f.device->createContext());
    auto stream = Get(ctx->createStream());
    auto t = Get(stream->submit({}));
    f.driver->reaping.Wait();
    CHECK(Get(t->query()).state == TaskState::Completed);
    CHECK(f.driver->destroyed == 0);
    f.driver->allow_reap.Signal();
    if (error == EBUSY) {
      CHECK(ctx->close().ok());
      CHECK(f.driver->checks == 1 && f.driver->reaps == 2);
    } else {
      auto expected =
          error == EIO ? StatusCode::IoError : StatusCode::InvalidHandle;
      CHECK(ctx->close().code == expected);
      CHECK(f.driver->reaps == (error == EIO ? 3 : 1));
      CHECK(ctx->close().code == expected && f.driver->destroyed == 0);
      CHECK(stream->submit({}).status().code == StatusCode::Closed);
      f.driver->reap_error = 0;
      CHECK(ctx->close().ok());
    }
    CHECK(Get(t->wait(0)).state == TaskState::Completed);
    CHECK(f.driver->destroyed == 1 && f.driver->attempts == 1);
    CHECK(f.runtime.shutdown().ok());
  }
  {
    Fixture f(Mode::kReap);
    f.driver->reap_error = EIO;
    {
      auto ctx = Get(f.device->createContext());
      auto stream = Get(ctx->createStream());
      auto task = Get(stream->submit({}));
      f.driver->reaping.Wait();
      f.driver->allow_reap.Signal();
      CHECK(ctx->close().code == StatusCode::IoError);
      CHECK(Get(task->wait(0)).state == TaskState::Completed);
    }
    CHECK(f.runtime.shutdown().code == StatusCode::IoError);
    CHECK(f.driver->destroyed == 0);
    f.driver->reap_error = 0;
    CHECK(f.runtime.shutdown().ok());
    CHECK(f.driver->destroyed == 1 && f.driver->attempts == 1);
  }
  std::cout << "PASS shutdown retry after dropping Context and Stream\n";
  std::cout << "PASS terminal before REAP, EBUSY query, persistent EIO/ENOENT, "
               "close retry\n";
}
}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  std::string_view mode(argv[1]);
  if (mode == "buffers")
    BufferRace();
  else if (mode == "early")
    Early();
  else if (mode == "reverse") {
    Reverse();
    Collision();
  } else if (mode == "pressure")
    Pressure();
  else if (mode == "reap")
    ReapFailure();
  else
    CHECK(false);
}
