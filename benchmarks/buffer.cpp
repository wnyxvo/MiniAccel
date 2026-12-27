// BM-07 unpooled baseline. No Task is created on this path.
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "miniaccel/runtime.hpp"

namespace {
using namespace miniaccel;
uint64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
template <class T>
T get(Result<T> r) {
  if (!r.ok()) throw std::runtime_error(r.status().message);
  return std::move(r).value();
}
struct Times {
  uint64_t start, allocated, released;
};
void trial(BackendKind backend, const char* name, int run) {
  Runtime runtime;
  if (!runtime.initialize().ok()) throw std::runtime_error("initialization");
  auto device = get(runtime.openDevice(backend));
  auto ctx = get(device->createContext());
  std::vector<Times> rows(1000);
  for (int i = -200; i < 1000; ++i) {
    auto begin = now();
    auto b = get(ctx->allocateBuffer(4096));
    auto allocated = now();
    b.reset();
    auto released = now();
    if (i >= 0) rows[i] = {begin, allocated, released};
  }
  if (!ctx->close().ok() || !runtime.shutdown().ok())
    throw std::runtime_error("cleanup");
  for (auto sample : rows)
    std::cout << run << ',' << name << ",4096," << sample.start << ','
              << sample.allocated << ',' << sample.released << '\n';
}
}  // namespace
int main(int argc, char** argv) try {
  if (argc != 2) return 2;
  std::string_view name = argv[1];
  if (name != "kernel" && name != "cpu") return 2;
  auto kind = name == "cpu" ? BackendKind::Cpu : BackendKind::Kernel;
  std::cout.exceptions(std::ios::badbit | std::ios::failbit);
  std::cout << "run_id,backend,bytes,enter_ns,allocated_ns,released_ns\n";
  for (int run = 1; run <= 5; ++run) trial(kind, argv[1], run);
  std::cout.flush();
} catch (const std::exception& error) {
  std::cerr << "INVALID " << error.what() << '\n';
  return 1;
}
