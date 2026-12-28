#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "miniaccel_uapi.h"
#include "test.hpp"

namespace {
const size_t page = sysconf(_SC_PAGESIZE), limit = 16 << 20;
int openDevice() {
  int fd = open("/dev/mini_accel", O_RDWR);
  CHECK(fd >= 0);
  return fd;
}
unsigned create(int fd) {
  ma_context_create r{1, 0, {}};
  CHECK(!ioctl(fd, MA_IOCTL_CREATE_CONTEXT, &r));
  return r.context_handle;
}
void destroy(int fd, unsigned ctx, int err = 0) {
  ma_context_destroy r{ctx, 0, {}};
  int n = ioctl(fd, MA_IOCTL_DESTROY_CONTEXT, &r);
  CHECK(err ? n == -1 && errno == err : n == 0);
}
ma_buffer_alloc alloc(int fd, unsigned ctx, uint64_t size, int err = 0) {
  ma_buffer_alloc r{ctx, 0, size, 0, {}};
  int n = ioctl(fd, MA_IOCTL_ALLOC_BUFFER, &r);
  CHECK(err ? n == -1 && errno == err
            : n == 0 && r.buffer_handle && r.mmap_offset &&
                  !(r.mmap_offset % page));
  return r;
}
void drop(int fd, ma_buffer_alloc b, int err = 0) {
  ma_buffer_free r{b.context_handle, b.buffer_handle, {}};
  int n = ioctl(fd, MA_IOCTL_FREE_BUFFER, &r);
  CHECK(err ? n == -1 && errno == err : n == 0);
}
char* map(int fd, ma_buffer_alloc b, size_t len = page,
          int flags = MAP_SHARED) {
  return static_cast<char*>(
      mmap(nullptr, len, PROT_READ | PROT_WRITE, flags, fd, b.mmap_offset));
}
void arrive(std::atomic<int>& gate, int expected) {
  ++gate;
  auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (gate != expected) {
    CHECK(std::chrono::steady_clock::now() < end);
    std::this_thread::yield();
  }
}
void quotaRace(int fd, unsigned ctx) {
  std::vector<ma_buffer_alloc> held;
  for (int i = 0; i < 60; i++) held.push_back(alloc(fd, ctx, 1));
  std::thread threads[8];
  ma_buffer_alloc results[8]{};
  std::atomic<int> gate{};
  for (auto& r : results) {
    auto i = &r - results;
    threads[i] = std::thread([&, i] {
      arrive(gate, 8);
      ma_buffer_alloc req{ctx, 0, 1, 0, {}};
      if (!ioctl(fd, MA_IOCTL_ALLOC_BUFFER, &req))
        results[i] = req;
      else
        CHECK(errno == ENOSPC);
    });
  }
  for (auto& t : threads) t.join();
  for (auto r : results)
    if (r.buffer_handle) held.push_back(r);
  CHECK(held.size() == 64);
  alloc(fd, ctx, 1, ENOSPC);
  for (auto b : held) drop(fd, b);
}
}  // namespace
int main() {
  int fd = openDevice(), other = openDevice(), copy = dup(fd);
  auto ctx = create(fd), foreign = create(other);
  auto a = alloc(fd, ctx, 3 * page), b = alloc(other, foreign, 1);
  CHECK(a.buffer_handle != b.buffer_handle && a.mmap_offset != b.mmap_offset);
  destroy(fd, ctx, EBUSY);
  auto sibling = create(fd);
  auto misplaced = a;
  misplaced.context_handle = sibling;
  drop(fd, misplaced, ENOENT);
  destroy(fd, sibling);
  CHECK(map(fd, a, 0) == MAP_FAILED && errno == EINVAL);
  auto unaligned = a;
  ++unaligned.mmap_offset;
  CHECK(map(fd, unaligned) == MAP_FAILED && errno == EINVAL);
  CHECK(ioctl(fd, MA_IOCTL_ALLOC_BUFFER ^ (1u << _IOC_SIZESHIFT), &a) == -1 &&
        errno == ENOTTY);
  alloc(other, ctx, 1, ENOENT);
  drop(other, a, ENOENT);
  CHECK(map(other, a) == MAP_FAILED && map(fd, b) == MAP_FAILED);
  CHECK(map(fd, a, 4 * page) == MAP_FAILED &&
        map(fd, a, page, MAP_PRIVATE) == MAP_FAILED);
  auto bad = a;
  bad.mmap_offset += page;
  CHECK(map(fd, bad) == MAP_FAILED);
  bad.context_handle = foreign;
  drop(fd, bad, ENOENT);
  bad.reserved[1] = 1;
  CHECK(ioctl(fd, MA_IOCTL_ALLOC_BUFFER, &bad) == -1 && errno == EINVAL);
  ma_buffer_free invalid{ctx, a.buffer_handle, {1}};
  CHECK(ioctl(fd, MA_IOCTL_FREE_BUFFER, &invalid) == -1 && errno == EINVAL);
  auto ptr = static_cast<ma_buffer_alloc*>(
      mmap(nullptr, page, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  CHECK(ptr != MAP_FAILED);
  *ptr = {ctx, 0, 1, 0, {}};
  CHECK(!mprotect(ptr, page, PROT_READ));
  CHECK(ioctl(fd, MA_IOCTL_ALLOC_BUFFER, ptr) == -1 && errno == EFAULT);
  CHECK(!munmap(ptr, page));
  auto x = map(copy, a, 3 * page), y = map(fd, a);
  CHECK(x != MAP_FAILED && y != MAP_FAILED);
  x[0] = 7;
  CHECK(y[0] == 7);
  drop(copy, a);
  drop(fd, a, ENOENT);
  CHECK(map(fd, a) == MAP_FAILED);
  CHECK(!munmap(x + page, page));
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (!pid) {
    y[0] = 8;
    _exit(0);
  }
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && status == 0 && x[0] == 8);
  CHECK(!munmap(y, page) && !munmap(x, page));
  x[2 * page] = 9;
  destroy(fd, ctx, EBUSY);
  CHECK(!munmap(x + 2 * page, page));
  destroy(fd, ctx);
  auto z = map(other, b);
  CHECK(z != MAP_FAILED && !close(other));
  z[0] = 3;
  CHECK(!munmap(z, page));
  std::cout << "KT-003..007/010/012 shared split fork stale close PASS"
            << std::endl;
  ctx = create(fd);
  quotaRace(fd, ctx);
  alloc(fd, ctx, 0, EINVAL);
  alloc(fd, ctx, limit + 1, EINVAL);
  alloc(fd, ctx, UINT64_MAX, EINVAL);
  for (size_t size : {page - 1, page, page + 1, limit})
    drop(fd, alloc(fd, ctx, size));
  for (auto size : {size_t(1), limit}) {
    std::vector<char*> held;
    for (int i = 0; i < (size == 1 ? 64 : 4); i++) {
      auto r = alloc(fd, ctx, size);
      auto p = map(fd, r);
      CHECK(p != MAP_FAILED);
      held.push_back(p);
      drop(fd, r);
    }
    alloc(fd, ctx, 1, ENOSPC);
    for (auto p : held) CHECK(!munmap(p, page));
    drop(fd, alloc(fd, ctx, size));
  }
  for (int i = 0; i < 64; i++) {
    auto r = alloc(fd, ctx, 1);
    std::atomic<int> gate{};
    std::thread t([&] {
      arrive(gate, 2);
      auto p = map(fd, r);
      if (p == MAP_FAILED) {
        CHECK(errno == ENOENT);
      } else {
        *p = 42;
        CHECK(!munmap(p, page));
      }
    });
    arrive(gate, 2);
    drop(fd, r);
    t.join();
  }
  destroy(fd, ctx);
  for (int i = 0; i < 1000; i++) {
    ctx = create(fd);
    for (int j = 0; j < 10; j++) {
      auto r = alloc(fd, ctx, page + 1);
      auto p = map(fd, r, page + 1);
      CHECK(p != MAP_FAILED && p[page] == 0);
      p[page] = 42;
      CHECK(p[page] == 42 && !munmap(p, page + 1));
      drop(fd, r);
    }
    destroy(fd, ctx);
  }
  CHECK(!close(copy) && !close(fd));
  pid = fork();
  CHECK(pid >= 0);
  if (!pid) {
    int tmp = openDevice();
    auto orphan = alloc(tmp, create(tmp), page);
    CHECK(map(tmp, orphan) != MAP_FAILED);
    _exit(0);
  }
  CHECK(waitpid(pid, &status, 0) == pid && status == 0);
  std::cout << "quota race PASS contexts=1000 buffers=10000" << std::endl;
}
