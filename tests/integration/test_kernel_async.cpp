#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <new>
#include <string_view>
#include <thread>

#include "miniaccel_uapi.h"
#include "test.hpp"

namespace {
int Open(int flags = 0) {
  int fd = open("/dev/mini_accel", O_RDWR | O_CLOEXEC | flags);
  CHECK(fd >= 0);
  return fd;
}

void Reject(int fd, unsigned long cmd, void* req, int error) {
  CHECK(ioctl(fd, cmd, req) == -1 && errno == error);
}

uint32_t Create(int fd, uint32_t limit = 16) {
  ma_context_create req{};
  req.requested_max_inflight = limit;
  CHECK(ioctl(fd, MA_IOCTL_CREATE_CONTEXT, &req) == 0);
  return req.context_handle;
}

ma_task_submit Request(uint32_t ctx, uint32_t delay = 0) {
  ma_task_submit req{};
  req.context_handle = ctx;
  req.opcode = delay ? MA_OP_DELAY : MA_OP_NOP;
  req.delay_ms = delay;
  return req;
}

uint64_t Submit(int fd, uint32_t ctx, uint32_t delay = 0) {
  auto req = Request(ctx, delay);
  CHECK(ioctl(fd, MA_IOCTL_SUBMIT_TASK, &req) == 0);
  CHECK(req.task_sequence > 0);
  return req.task_sequence;
}

ma_task_query Query(int fd, uint32_t ctx, uint64_t id) {
  ma_task_query q{};
  q.context_handle = ctx;
  q.task_sequence = id;
  CHECK(ioctl(fd, MA_IOCTL_QUERY_TASK, &q) == 0);
  CHECK(q.result_errno == 0);
  return q;
}

void Wait(int fd, uint32_t ctx, uint64_t id, uint32_t timeout = 10000) {
  ma_task_wait req{};
  req.context_handle = ctx;
  req.task_sequence = id;
  req.timeout_ms = timeout;
  CHECK(ioctl(fd, MA_IOCTL_WAIT_TASK, &req) == 0);
  CHECK(req.state == MA_TASK_COMPLETED && req.result_errno == 0);
}

void Reap(int fd, uint32_t ctx, uint64_t id) {
  ma_task_reap req{};
  req.context_handle = ctx;
  req.task_sequence = id;
  CHECK(ioctl(fd, MA_IOCTL_REAP_TASK, &req) == 0);
}

bool Ready(int fd, int timeout = 0) {
  pollfd p{fd, POLLIN, 0};
  int n = poll(&p, 1, timeout);
  CHECK(n >= 0 && (!n || (p.revents & POLLIN)));
  return n == 1;
}

ma_completion_record ReadOne(int fd) {
  ma_completion_record r{};
  CHECK(read(fd, &r, sizeof(r)) == sizeof(r));
  CHECK(r.state == MA_TASK_COMPLETED && !r.result_errno && r.completed_ns);
  return r;
}

void Demo() {
  int fd = Open(O_NONBLOCK);
  uint32_t ctx = Create(fd, 2);
  ma_completion_record r{};
  CHECK(!Ready(fd));
  CHECK(read(fd, &r, sizeof(r)) == -1 && errno == EAGAIN);
  CHECK(read(fd, &r, sizeof(r) - 1) == -1 && errno == EINVAL);
  auto first = Submit(fd, ctx, 500);
  auto second = Submit(fd, ctx);
  CHECK(second == first + 1);
  auto queued = Query(fd, ctx, second);
  CHECK(queued.state == MA_TASK_QUEUED);
  auto extra = Request(ctx);
  Reject(fd, MA_IOCTL_SUBMIT_TASK, &extra, EAGAIN);
  ma_context_destroy destroy{};
  destroy.context_handle = ctx;
  Reject(fd, MA_IOCTL_DESTROY_CONTEXT, &destroy, EBUSY);
  ma_task_reap reap{};
  reap.context_handle = ctx;
  reap.task_sequence = second;
  Reject(fd, MA_IOCTL_REAP_TASK, &reap, EBUSY);
  ma_task_wait wait{};
  wait.context_handle = ctx;
  wait.task_sequence = first;
  Reject(fd, MA_IOCTL_WAIT_TASK, &wait, EAGAIN);
  wait.timeout_ms = 10;
  Reject(fd, MA_IOCTL_WAIT_TASK, &wait, ETIMEDOUT);
  CHECK(!Ready(fd));
  std::cout << "SUBMIT ctx=" << ctx << " delay=" << first << " nop=" << second
            << " QUEUED; WAIT(0)=EAGAIN WAIT(10)=ETIMEDOUT\n";
  std::thread waiter([=] { Wait(fd, ctx, first, UINT32_MAX); });
  CHECK(Ready(fd, 10000) && Ready(fd));
  Wait(fd, ctx, first);
  waiter.join();
  Wait(fd, ctx, second);
  Wait(fd, ctx, second, 0);
  Reap(fd, ctx, second);
  Reject(fd, MA_IOCTL_QUERY_TASK, &queued, ENOENT);
  void* bad =
      mmap(nullptr, sizeof(r), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(bad != MAP_FAILED);
  CHECK(read(fd, bad, sizeof(r)) == -1 && errno == EFAULT);
  CHECK(munmap(bad, sizeof(r)) == 0);
  r = ReadOne(fd);
  CHECK(r.context_handle == ctx && r.task_sequence == first);
  CHECK(Query(fd, ctx, first).state == MA_TASK_COMPLETED);
  auto third = Submit(fd, ctx);
  CHECK(third == second + 1);
  Wait(fd, ctx, third);
  CHECK(ioctl(fd, MA_IOCTL_DESTROY_CONTEXT, &destroy) == 0);
  Reject(fd, MA_IOCTL_WAIT_TASK, &wait, ENOENT);
  CHECK(ReadOne(fd).task_sequence == second);
  CHECK(ReadOne(fd).task_sequence == third);
  CHECK(!Ready(fd));
  std::cout << "PASS poll/read FIFO ids=" << first << "," << second << ","
            << third << " completed_ns=" << r.completed_ns
            << " repeated WAIT, REAP and destroy\n";
  CHECK(close(fd) == 0);
}

void Errors() {
  int fd = Open();
  auto ctx = Create(fd);
  for (auto cmd : {MA_IOCTL_SUBMIT_TASK, MA_IOCTL_QUERY_TASK,
                   MA_IOCTL_WAIT_TASK, MA_IOCTL_REAP_TASK})
    Reject(fd, cmd, nullptr, EFAULT);
  auto req = Request(ctx);
  req.opcode = 99;
  Reject(fd, MA_IOCTL_SUBMIT_TASK, &req, EOPNOTSUPP);
  req = Request(ctx, 1001);
  Reject(fd, MA_IOCTL_SUBMIT_TASK, &req, EINVAL);
  req = Request(ctx);
  req.flags = 1;
  Reject(fd, MA_IOCTL_SUBMIT_TASK, &req, EINVAL);
  req.flags = 0;
  req.delay_ms = 1;
  Reject(fd, MA_IOCTL_SUBMIT_TASK, &req, EINVAL);
  req = Request(ctx);
  ma_task_wait wait{};
  ma_task_query q{};
  ma_task_reap reap{};
  for (int i = 0; i < 2; ++i) {
    req.reserved[i] = wait.reserved[i] = q.reserved[i] = reap.reserved[i] = 1;
    Reject(fd, MA_IOCTL_SUBMIT_TASK, &req, EINVAL);
    Reject(fd, MA_IOCTL_WAIT_TASK, &wait, EINVAL);
    Reject(fd, MA_IOCTL_QUERY_TASK, &q, EINVAL);
    Reject(fd, MA_IOCTL_REAP_TASK, &reap, EINVAL);
    req.reserved[i] = wait.reserved[i] = q.reserved[i] = reap.reserved[i] = 0;
  }
  q.reserved0 = reap.reserved0 = 1;
  Reject(fd, MA_IOCTL_QUERY_TASK, &q, EINVAL);
  Reject(fd, MA_IOCTL_REAP_TASK, &reap, EINVAL);
  q.reserved0 = 0;
  void* page = mmap(nullptr, sizeof(req), PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(page != MAP_FAILED);
  new (page) ma_task_submit(req);
  CHECK(mprotect(page, sizeof(req), PROT_READ) == 0);
  Reject(fd, MA_IOCTL_SUBMIT_TASK, page, EFAULT);
  CHECK(munmap(page, sizeof(req)) == 0);
  CHECK(Submit(fd, ctx) == 1);
  CHECK(ReadOne(fd).task_sequence == 1);
  q.context_handle = ctx;
  q.task_sequence = UINT64_MAX;
  Reject(fd, MA_IOCTL_QUERY_TASK, &q, ENOENT);
  q.context_handle = Create(fd);
  q.task_sequence = 1;
  Reject(fd, MA_IOCTL_QUERY_TASK, &q, ENOENT);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (!pid) {
    int other = Open();
    q.context_handle = ctx;
    Reject(other, MA_IOCTL_QUERY_TASK, &q, ENOENT);
    Reject(other, MA_IOCTL_SUBMIT_TASK, &req, ENOENT);
    auto own = Create(other);
    Wait(other, own, Submit(other, own));
    CHECK(ReadOne(other).context_handle == own);
    CHECK(close(other) == 0);
    _exit(0);
  }
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0);
  CHECK(Query(fd, ctx, 1).state == MA_TASK_COMPLETED);
  CHECK(close(fd) == 0);
  std::cout << "PASS bad inputs, rollback, invalid ID, foreign context and "
               "process isolation\n";
}

void HandleAlarm(int) {}

void InterruptWaits() {
  int fd = Open();
  auto ctx = Create(fd);
  struct sigaction action{}, old{};
  action.sa_handler = HandleAlarm;
  sigemptyset(&action.sa_mask);
  CHECK(sigaction(SIGALRM, &action, &old) == 0);
  itimerval timer{};
  timer.it_interval.tv_usec = 20000;
  timer.it_value = timer.it_interval;
  ma_completion_record r{};
  pollfd p{fd, POLLIN, 0};
  ma_task_wait wait{};
  wait.context_handle = ctx;
  wait.timeout_ms = UINT32_MAX;
  wait.task_sequence = Submit(fd, ctx, 500);
  CHECK(setitimer(ITIMER_REAL, &timer, nullptr) == 0);
  CHECK(read(fd, &r, sizeof(r)) == -1 && errno == EINTR);
  CHECK(poll(&p, 1, 5000) == -1 && errno == EINTR);
  Reject(fd, MA_IOCTL_WAIT_TASK, &wait, EINTR);
  timer = {};
  CHECK(setitimer(ITIMER_REAL, &timer, nullptr) == 0);
  CHECK(sigaction(SIGALRM, &old, nullptr) == 0);
  CHECK(ReadOne(fd).task_sequence == wait.task_sequence);
  Wait(fd, ctx, wait.task_sequence, 0);
  CHECK(!Ready(fd));
  CHECK(close(fd) == 0);
  std::cout
      << "PASS EINTR read, poll, WAIT then blocking read and WAIT retry\n";
}

void Concurrent() {
  int fd = Open();
  auto ctx = Create(fd);
  std::array<std::thread, 4> threads;
  for (auto& t : threads) {
    t = std::thread([=] {
      for (int i = 0; i < 250; ++i) {
        auto id = Submit(fd, ctx, i % 50 == 0 ? 1 : 0);
        auto s = Query(fd, ctx, id).state;
        CHECK(s == MA_TASK_QUEUED || s == MA_TASK_RUNNING ||
              s == MA_TASK_COMPLETED);
        Wait(fd, ctx, id);
        Reap(fd, ctx, id);
      }
    });
  }
  for (auto& t : threads) t.join();
  for (int i = 0; i < 24; ++i) Wait(fd, ctx, Submit(fd, ctx));
  auto extra = Request(ctx);
  Reject(fd, MA_IOCTL_SUBMIT_TASK, &extra, EAGAIN);
  CHECK(ReadOne(fd).task_sequence == 1);
  CHECK(Submit(fd, ctx) == 1025);
  Wait(fd, ctx, 1025);
  uint64_t next = 2;
  while (next <= 1025) {
    ma_completion_record records[73];
    auto bytes = read(fd, records, sizeof(records));
    CHECK(bytes > 0 && bytes % sizeof(records[0]) == 0);
    for (size_t i = 0; i < static_cast<size_t>(bytes) / sizeof(records[0]);
         ++i) {
      const auto& r = records[i];
      CHECK(r.context_handle == ctx && r.task_sequence == next++);
      CHECK(r.state == MA_TASK_COMPLETED && !r.result_errno && r.completed_ns);
    }
  }
  CHECK(next == 1026 && !Ready(fd));
  CHECK(close(fd) == 0);
  std::cout
      << "PASS 4 threads x 250, FIFO 1024 full + wrap, 1025 ordered records\n";
}

void DeviceCapacity() {
  int fd = Open();
  std::array<uint32_t, 16> contexts;
  for (auto& ctx : contexts) ctx = Create(fd);
  int other = Open();
  auto spare = Create(other);
  for (auto ctx : contexts) {
    for (int i = 1; i <= 16; ++i) {
      auto id = Submit(fd, ctx, i == 1 && ctx == contexts.front() ? 1000 : 0);
      CHECK(id == static_cast<uint64_t>(i));
    }
  }
  auto extra = Request(spare);
  Reject(other, MA_IOCTL_SUBMIT_TASK, &extra, EAGAIN);
  Wait(fd, contexts.back(), 16);
  CHECK(Submit(other, spare) == 1);
  CHECK(ReadOne(other).task_sequence == 1);
  for (auto ctx : contexts) {
    for (uint64_t i = 1; i <= 16; ++i) {
      auto r = ReadOne(fd);
      CHECK(r.context_handle == ctx && r.task_sequence == i);
    }
  }
  CHECK(!Ready(fd));
  CHECK(close(other) == 0 && close(fd) == 0);
  std::cout
      << "PASS device capacity 256 across clients, no sequence consumed\n";
}

void CloseRunning() {
  int fd = Open();
  auto ctx = Create(fd);
  auto id = Submit(fd, ctx, 500);
  for (int i = 0; i < 15; ++i) Submit(fd, ctx, 100);
  auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (Query(fd, ctx, id).state == MA_TASK_QUEUED) {
    CHECK(std::chrono::steady_clock::now() < limit);
    std::this_thread::yield();
  }
  CHECK(Query(fd, ctx, id).state == MA_TASK_RUNNING);
  CHECK(Query(fd, ctx, 16).state == MA_TASK_QUEUED);
  CHECK(close(fd) == 0);
  std::cout << "PASS close during RUNNING with 15 queued jobs\n";
}
}  // namespace

int main(int argc, char** argv) {
  std::cout << std::unitbuf;
  Demo();
  if (argc == 2 && std::string_view(argv[1]) == "demo") return 0;
  Errors();
  InterruptWaits();
  Concurrent();
  DeviceCapacity();
  CloseRunning();
}
