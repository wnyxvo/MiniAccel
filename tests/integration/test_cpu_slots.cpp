#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

#include "backends/cpu/cpu_backend.hpp"
#include "test.hpp"
using namespace miniaccel;
using namespace miniaccel::internal;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Batch = std::vector<BackendCompletion>;
BackendCommand nop() {
  BackendCommand c{};
  c.opcode = Opcode::Nop;
  return c;
}
void ordered(Batch& b, size_t n, uint64_t first) {
  CHECK(b.size() == n);
  std::sort(b.begin(), b.end(), [](auto& a, auto& b) { return a.id < b.id; });
  for (auto& x : b) {
    CHECK(x.id == first++);
    CHECK(x.state == TaskState::Completed && x.status.ok());
  }
}
void fill(CpuBackend& b, unsigned n, uint64_t first) {
  auto ctx = b.createContext({n, n}).value();
  BackendTaskId id = 0;
  for (unsigned i = 0; i < n; ++i) {
    auto deadline = Clock::now() + 5s;
    while (true) {
      auto s = b.submit(ctx, nop(), &id);
      if (s.ok()) break;
      CHECK(s.code == StatusCode::QueueFull && Clock::now() < deadline);
      std::this_thread::yield();
    }
    CHECK(id == first + i);
  }
  auto end = Clock::now() + 5s;
  while (true) {
    auto s = b.destroyContext(ctx);
    if (s.ok()) break;
    CHECK(s.code == StatusCode::Busy && Clock::now() < end);
    std::this_thread::yield();
  }
  // All workers returned inflight. A fresh context can only hit slot pressure.
  ctx = b.createContext({1, 1}).value();
  id = 99999;
  CHECK(b.submit(ctx, nop(), &id).code == StatusCode::QueueFull && id == 99999);
  CHECK(b.destroyContext(ctx).ok());
  Batch out(1);
  out.front().id = 123456;
  CHECK(b.pollCompletions(out, 0).ok() && out.front().id == 123456);
  out.erase(out.begin());
  ordered(out, n, first);
  CHECK(b.pollCompletions(out, 0).code == StatusCode::Timeout);
}
void race(bool close) {
  CpuBackend b(4, 16, 7);
  CHECK(b.initialize().ok());
  Batch got;
  std::atomic<int> started{0};
  std::thread reader([&] {
    for (;;) {
      auto s = b.pollCompletions(got, -1);
      if (s.code == StatusCode::Closed) return;
      CHECK(s.ok());
    }
  });
  std::vector<std::thread> writers;
  std::vector<std::vector<uint64_t>> ids(4);
  for (auto& v : ids)
    writers.emplace_back([&b, &v, &started] {
      auto c = b.createContext({256, 7}).value();
      auto end = Clock::now() + 10s;
      while (v.size() < 500) {
        CHECK(Clock::now() < end);
        BackendTaskId id = 0;
        auto s = b.submit(c, nop(), &id);
        if (s.ok()) {
          v.push_back(id);
          if (v.size() == 1) ++started;
        } else {
          CHECK(!id);
          if (s.code == StatusCode::Closed) return;
          CHECK(s.code == StatusCode::QueueFull);
          std::this_thread::yield();
        }
      }
    });
  auto end = Clock::now() + 10s;
  while (started != 4) {
    CHECK(Clock::now() < end);
    std::this_thread::yield();
  }
  if (close) b.shutdown();
  for (auto& t : writers) t.join();
  b.shutdown();
  reader.join();
  size_t count = 0;
  for (auto& v : ids) {
    if (!close) CHECK(v.size() == 500);
    for (auto id : v) CHECK(id && id <= got.size());
    count += v.size();
  }
  ordered(got, count, 1);
  std::vector<bool> seen(count + 1);
  for (auto& v : ids)
    for (auto id : v) {
      CHECK(!seen[id]);
      seen[id] = true;
    }
}
int main() {
  for (unsigned n : {1, 2, 3, 7, 1024}) {
    CpuBackend b(3, n, n);
    CHECK(b.initialize().ok());
    Batch out;
    CHECK(b.pollCompletions(out, -2).code == StatusCode::InvalidArgument);
    CHECK(b.pollCompletions(out, 1).code == StatusCode::Timeout);
    for (unsigned r = 0; r < 8; ++r) fill(b, n, 1 + r * n);
    auto c = b.createContext({n, n}).value();
    BackendTaskId id;
    for (unsigned i = 0; i < n; i++) CHECK(b.submit(c, nop(), &id).ok());
    b.shutdown();
    b.shutdown();
    CHECK(b.pollCompletions(out, -1).ok());
    ordered(out, n, 1 + 8 * n);
    CHECK(b.pollCompletions(out, 0).code == StatusCode::Closed);
  }
#ifndef NDEBUG
  {
    CpuBackend b(1, 1, 3);
    CHECK(b.initialize().ok());
    auto c = b.createContext({4, 3}).value();
    b.pauseExecutionsForTest();
    b.failNextExecutionForTest();
    BackendTaskId id = 0;
    CHECK(b.submit(c, nop(), &id).ok() && id == 1);
    auto end = Clock::now() + 5s;
    while (true) {
      auto s = b.submit(c, nop(), &id);
      if (s.ok()) break;
      CHECK(id == 1 && s.code == StatusCode::QueueFull && Clock::now() < end);
      std::this_thread::yield();
    }
    CHECK(id == 2);
    CHECK(b.submit(c, nop(), &id).code == StatusCode::QueueFull && id == 2);
    b.resumeExecutionsForTest();
    Batch out;
    while (out.size() < 2) CHECK(b.pollCompletions(out, 5000).ok());
    CHECK(out.size() == 2);
    for (auto& x : out)
      CHECK(x.id == 1 ? (x.state == TaskState::Failed && !x.status.ok())
                      : (x.id == 2 && x.status.ok()));
    CHECK(out[0].id != out[1].id);
    fill(b, 3, 3);
  }
#endif
  race(false);
  race(true);
  CpuBackend b(1, 1, 1);
  CHECK(b.initialize().ok());
  std::atomic<bool> entered{false};
  std::thread waiter([&] {
    Batch out;
    entered = true;
    CHECK(b.pollCompletions(out, -1).code == StatusCode::Closed);
  });
  while (!entered) std::this_thread::yield();
  b.shutdown();
  waiter.join();
}
