#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <iostream>
#include <new>
#include <string_view>
#include <thread>

#include "miniaccel_uapi.h"
#include "test.hpp"

namespace {
int OpenDevice() {
  int fd = open("/dev/mini_accel", O_RDWR | O_CLOEXEC);
  CHECK(fd >= 0);
  return fd;
}

uint32_t Create(int fd, uint32_t limit = 1) {
  ma_context_create req{};
  req.requested_max_inflight = limit;
  CHECK(ioctl(fd, MA_IOCTL_CREATE_CONTEXT, &req) == 0);
  CHECK(req.context_handle != 0);
  return req.context_handle;
}

int Destroy(int fd, uint32_t handle) {
  ma_context_destroy req{};
  req.context_handle = handle;
  return ioctl(fd, MA_IOCTL_DESTROY_CONTEXT, &req) == 0 ? 0 : errno;
}

void ExpectError(int fd, unsigned long cmd, void* arg, int error) {
  CHECK(ioctl(fd, cmd, arg) == -1 && errno == error);
}

ma_device_query Smoke() {
  int fd = OpenDevice();
  ma_device_query info{};
  CHECK(ioctl(fd, MA_IOCTL_DEVICE_QUERY, &info) == 0);
  CHECK(info.abi_version == MA_UAPI_VERSION && info.max_contexts > 0);
  CHECK(info.max_inflight == 16 && info.max_queue_depth == 256);
  CHECK(info.capability_bits == (MA_CAP_NOP | MA_CAP_DELAY));
  CHECK(!info.reserved[0] && !info.reserved[1]);
  uint32_t handle = Create(fd, info.max_inflight);
  CHECK(Destroy(fd, handle) == 0);
  CHECK(close(fd) == 0);
  std::cout << "QUERY abi=" << info.abi_version
            << " contexts=" << info.max_contexts
            << " inflight=" << info.max_inflight
            << " depth=" << info.max_queue_depth
            << " caps=" << info.capability_bits
            << " CREATE/DESTROY handle=" << handle << '\n';
  return info;
}

void CheckErrors(uint32_t limit) {
  int fd = OpenDevice();
  ExpectError(fd, _IO('Z', 0), nullptr, ENOTTY);
  ExpectError(fd, _IOWR(MA_IOC_MAGIC, 0, int), nullptr, ENOTTY);
  ExpectError(fd, _IOW(MA_IOC_MAGIC, 0, ma_device_query), nullptr, ENOTTY);
  for (auto cmd : {MA_IOCTL_DEVICE_QUERY, MA_IOCTL_CREATE_CONTEXT,
                   MA_IOCTL_DESTROY_CONTEXT})
    ExpectError(fd, cmd, nullptr, EFAULT);
  ma_context_create create{};
  ExpectError(fd, MA_IOCTL_CREATE_CONTEXT, &create, EINVAL);
  create.requested_max_inflight = limit + 1;
  ExpectError(fd, MA_IOCTL_CREATE_CONTEXT, &create, EINVAL);
  create.requested_max_inflight = 1;
  ma_context_destroy destroy{};
  destroy.context_handle = Create(fd);
  ma_device_query query{};
  for (int i = 0; i < 2; ++i) {
    query.reserved[i] = create.reserved[i] = destroy.reserved[i] = 1;
    ExpectError(fd, MA_IOCTL_DEVICE_QUERY, &query, EINVAL);
    ExpectError(fd, MA_IOCTL_CREATE_CONTEXT, &create, EINVAL);
    ExpectError(fd, MA_IOCTL_DESTROY_CONTEXT, &destroy, EINVAL);
    query.reserved[i] = create.reserved[i] = destroy.reserved[i] = 0;
  }
  destroy.reserved0 = 1;
  ExpectError(fd, MA_IOCTL_DESTROY_CONTEXT, &destroy, EINVAL);
  CHECK(Destroy(fd, 0) == ENOENT);
  CHECK(Destroy(fd, destroy.context_handle) == 0);
  CHECK(Destroy(fd, destroy.context_handle) == ENOENT);
  CHECK(close(fd) == 0);
  std::cout << "PASS command, pointer, reserved, limits, invalid and duplicate "
               "handle\n";
}

void CheckQuota(uint32_t capacity) {
  int fd = OpenDevice();
  // Allow copy_from_user but force copy_to_user to fail.
  const auto size = sizeof(ma_context_create);
  void* page = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(page != MAP_FAILED);
  auto* req = new (page) ma_context_create{};
  req->requested_max_inflight = 1;
  CHECK(mprotect(page, size, PROT_READ) == 0);
  ExpectError(fd, MA_IOCTL_CREATE_CONTEXT, req, EFAULT);
  CHECK(munmap(page, size) == 0);
  int other = OpenDevice();
  for (uint32_t i = 0; i < capacity; ++i) Create(fd);
  ma_context_create extra{};
  extra.requested_max_inflight = 1;
  ExpectError(other, MA_IOCTL_CREATE_CONTEXT, &extra, ENOSPC);
  CHECK(close(fd) == 0);
  for (uint32_t i = 0; i < capacity; ++i) Create(other);
  CHECK(close(other) == 0);
  std::cout << "PASS copyout rollback, global quota, final close and refill\n";
}

void CheckOwnership() {
  int fd = OpenDevice();
  uint32_t handle = Create(fd);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    CHECK(close(fd) == 0);
    int other = OpenDevice();
    uint32_t own = Create(other);
    CHECK(Destroy(other, handle) == ENOENT);
    CHECK(Destroy(other, own) == 0);
    CHECK(close(other) == 0);
    _exit(0);
  }
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  int alias = dup(fd);
  CHECK(alias >= 0);
  CHECK(close(fd) == 0);
  CHECK(Destroy(alias, handle) == 0);
  CHECK(close(alias) == 0);
  std::cout << "PASS fork independent open, dup shared ownership\n";
}

void CheckConcurrency() {
  int fd = OpenDevice();
  uint32_t handle = Create(fd);
  int first = 0;
  std::thread worker([&] { first = Destroy(fd, handle); });
  int second = Destroy(fd, handle);
  worker.join();
  CHECK((first == 0 && second == ENOENT) || (first == ENOENT && second == 0));
  auto repeat = [fd] {
    for (int i = 0; i < 500; ++i) CHECK(Destroy(fd, Create(fd)) == 0);
  };
  std::thread peer(repeat);
  repeat();
  peer.join();
  CHECK(close(fd) == 0);
  for (int i = 0; i < 100; ++i) CHECK(close(OpenDevice()) == 0);
  std::cout << "PASS competing destroy, 1000 create/destroy, 100 open/close\n";
}
}  // namespace

int main(int argc, char** argv) {
  std::cout << std::unitbuf;
  auto info = Smoke();
  if (argc == 2 && std::string_view(argv[1]) == "smoke") return 0;
  CheckErrors(info.max_inflight);
  CheckOwnership();
  CheckConcurrency();
  CheckQuota(info.max_contexts);
}
