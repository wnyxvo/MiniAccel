#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <string_view>
#include <thread>

#include "miniaccel/runtime.hpp"
#include "runtime/testing.hpp"
#include "test.hpp"
using namespace miniaccel;
using Clock = std::chrono::steady_clock;
template <class T>
T get(Result<T> r) {
  if (!r.ok()) std::cerr << r.status().message;
  CHECK(r.ok());
  return std::move(r).value();
}
int main(int argc, char** argv) {
  const bool matrix = argc == 2 && std::string_view(argv[1]) == "matrix";
  CHECK(argc == 1 || matrix);
  Runtime runtime;
  CHECK(runtime.initialize().ok());
  auto device = get(runtime.openDevice(BackendKind::Kernel));
  uint64_t previous = 0;
  int group = 0;
  auto trial = [&](int p, int s, int n) {
    unsigned limits[] = {1, 16, 256}, depths[] = {1, 4, 16};
    unsigned pending = limits[group % 3], depth = depths[group++ % 3];

    std::vector<std::shared_ptr<Context>> contexts;
    std::vector<std::shared_ptr<Stream>> streams;
    for (int i = 0; i < n; i++) {
      auto c = get(device->createContext({pending, depth}));
      contexts.push_back(c);
      for (int j = 0; j < s; j++) streams.push_back(get(c->createStream()));
    }
    std::vector<std::thread> threads;
    std::vector<std::vector<TaskToken>> tokens(p);
    std::atomic<int> ready{}, full{};
    auto deadline = Clock::now() + std::chrono::seconds(120);
    for (int i = 0; i < p; i++)
      threads.emplace_back([&, i] {
        ++ready;
        while (ready != p) {
          CHECK(Clock::now() < deadline);
          std::this_thread::yield();
        }
        std::vector<std::shared_ptr<Task>> jobs;
        for (int j = 0; j < 64;) {
          CHECK(Clock::now() < deadline);
          auto r = streams[i % n * s + j % s]->submit({});
          if (!r.ok() && r.status().code == StatusCode::QueueFull) {
            ++full;
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            continue;
          }
          jobs.push_back(get(std::move(r)));
          ++j;
        }
        for (auto& t : jobs) {
          CHECK(get(t->wait(30000)).state == TaskState::Completed);
          tokens[i].push_back(t->token());
        }
      });
    for (auto& t : threads) t.join();
    for (int k = 0; k < n; k++) {
      std::vector<uint64_t> seq;
      auto id = tokens[k][0].context_id;
      CHECK(id > previous);
      previous = id;
      for (int i = k; i < p; i += n)
        for (auto t : tokens[i]) {
          CHECK(t.context_id == id && t.generation);
          seq.push_back(t.sequence);
        }
      std::sort(seq.begin(), seq.end());
      for (size_t j = 0; j < seq.size(); j++) CHECK(seq[j] == j + 1);
      CHECK(contexts[k]->close().ok());
#ifndef NDEBUG
      CHECK(internal::acknowledgmentsForTest(*contexts[k]) == seq.size());
#endif
    }
    std::cout << "group p=" << p << " streams/context=" << s
              << " contexts=" << n << " pending=" << pending
              << " depth=" << depth << " accepted=terminal=" << p * 64
              << " full=retries=" << full << std::endl;
  };
  for (int p : {1, 2, 4, 8})
    for (int s : {1, 2, 4, 8}) trial(p, s, 1);
  for (int p : {2, 4, 8}) trial(p, 8, p);
  auto c = get(device->createContext());
  auto stream = get(c->createStream());
  Command delay{};
  delay.opcode = Opcode::Delay;
  delay.delay_ms = 10;
  auto start = Clock::now();
  uint64_t count = 0;
  do {
    auto t = get(stream->submit(delay));
    CHECK(t->token().sequence == ++count);
    CHECK(get(t->wait(30000)).state == TaskState::Completed);
    if (count % 1000 == 0) {
      std::ifstream f("/proc/self/status");
      std::string line;
      while (std::getline(f, line))
        if (line.find("VmHWM") == 0)
          std::cout << count << " " << line << std::endl;
    }
  } while (count < 1000 ||
           (!matrix && Clock::now() - start < std::chrono::minutes(30)));
  CHECK(c->close().ok());
#ifndef NDEBUG
  CHECK(internal::acknowledgmentsForTest(*c) == count);
#endif
  CHECK(runtime.shutdown().ok());
  std::cout << "DELAY completed=" << count << " seconds="
            << std::chrono::duration<double>(Clock::now() - start).count()
            << std::endl;
}
