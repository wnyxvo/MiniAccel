#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <string_view>
#include <thread>

#include "backends/kernel/kernel_driver_backend.hpp"
#include "miniaccel/runtime.hpp"
#include "miniaccel_uapi.h"
#include "runtime/testing.hpp"
#include "test.hpp"

namespace {
using namespace miniaccel;
using namespace miniaccel::internal;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
struct Cycle {
  unsigned d, attempt;
  Clock::time_point end = Clock::now() + 60s;
  unsigned calls{}, accepted{}, again{}, reads{}, reap_calls{}, reaped{},
      refill{}, streams{}, front{}, local{}, other{}, admitted{}, terminal{};
  TaskToken sample{};
  uint64_t backend{}, driver{}, retries{};
  int remaining() const {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  end - Clock::now())
                  .count();
    CHECK(ms > 0);
    return static_cast<int>(ms);
  }
  void result(bool valid) const {
    CHECK(calls == accepted + again + other && !other && accepted == reads &&
          reads == reaped);
    std::cout << "ST005," << (streams ? "runtime" : "native") << ',' << d << ','
              << attempt << ',' << valid << ',' << streams << ',' << calls
              << ',' << accepted << ',' << again << ',' << other << ',' << front
              << ',' << local << ',' << reads << ',' << reap_calls << ','
              << reaped << ',' << refill << ',' << sample.context_id << ':'
              << sample.generation << ':' << sample.sequence << ',' << retries
              << ',' << backend << ',' << driver << ',' << 60000 - remaining()
              << ",60,1,1,0,0," << admitted << "," << terminal << std::endl;
  }
};

bool native(Cycle& c) {
  int fd = open("/dev/mini_accel", O_RDWR | O_NONBLOCK | O_CLOEXEC);
  CHECK(fd >= 0);
  ma_device_query caps{};
  CHECK(ioctl(fd, MA_IOCTL_DEVICE_QUERY, &caps) == 0);
  std::cout << "caps " << caps.abi_version << ' ' << caps.max_contexts << ' '
            << caps.max_inflight << ' ' << caps.max_queue_depth << std::endl;
  CHECK(caps.abi_version == MA_UAPI_VERSION && caps.max_contexts == 64 &&
        caps.max_inflight == 16 && caps.max_queue_depth == 256);
  ma_context_create create{};
  create.requested_max_inflight = c.d;
  CHECK(ioctl(fd, MA_IOCTL_CREATE_CONTEXT, &create) == 0);
  auto h = create.context_handle;
  auto send = [&](unsigned ms) {
    ma_task_submit req{};
    req.context_handle = h;
    req.opcode = ms ? MA_OP_DELAY : MA_OP_NOP;
    req.delay_ms = ms;
    req.task_sequence = UINT64_MAX;
    ++c.calls;
    int ret = ioctl(fd, MA_IOCTL_SUBMIT_TASK, &req);
    int error = errno;
    if (ret == -1 && error == EAGAIN) {
      CHECK(req.task_sequence == UINT64_MAX);
      ++c.again;
      return false;
    }
    CHECK(!ret && req.task_sequence == ++c.accepted);
    return true;
  };
  std::array<bool, 35> seen{};
  bool valid = true;
  for (unsigned pass = 0; pass < 2; ++pass) {
    for (unsigned i = 0; i < c.d; ++i) CHECK(send(i ? 0 : 800));
    if (pass) c.refill = c.d;
    // A slow guest may already have completed the head. Drain even that extra
    // job.
    if (send(0)) valid = false;
    pollfd p{fd, POLLIN, 0};
    while (c.reads < c.accepted) {
      CHECK(poll(&p, 1, c.remaining()) == 1 && (p.revents & POLLIN));
      ma_completion_record r{};
      CHECK(read(fd, &r, sizeof r) == sizeof r);
      auto seq = r.task_sequence;
      CHECK(r.context_handle == h && seq && seq <= c.accepted && !seen[seq]);
      CHECK(r.state == MA_TASK_COMPLETED && !r.result_errno && r.completed_ns);
      seen[seq] = true;
      ++c.reads;
      ma_task_reap reap{};
      reap.context_handle = h;
      reap.task_sequence = seq;
      ++c.reap_calls;
      CHECK(ioctl(fd, MA_IOCTL_REAP_TASK, &reap) == 0);
      ++c.reaped;
    }
    CHECK(poll(&p, 1, 0) == 0);
    if (!valid) break;
  }
  ma_context_destroy destroy{};
  destroy.context_handle = h;
  CHECK(ioctl(fd, MA_IOCTL_DESTROY_CONTEXT, &destroy) == 0 && close(fd) == 0);
  return valid;
}

// Only the scheduler writes entries. The dispatcher owns reads and reaps.
// Inspect both sets only after close and shutdown have joined the threads.
struct Trace final : KernelDriverBackend {
  explicit Trace(Cycle& cycle) : c(cycle) {}
  Cycle& c;
  struct Entry {
    const TaskRecord* record{};
    uint64_t sequence{}, id{}, rejects{};
  };
  std::array<Entry, 33> entries{};
  std::array<unsigned, 34> read_count{}, acks{};
  Entry* current{};
  Entry* first{};
  bool invalid{};
  Status submit(BackendContextHandle h, const BackendCommand& cmd,
                BackendTaskId* id) override {
    auto record = dispatchRecordForTest();
    current = nullptr;
    for (auto& e : entries)
      if (!e.record || e.record == record) {
        current = &e;
        e.record = record;
        break;
      }
    auto before = c.calls;
    auto s = KernelDriverBackend::submit(h, cmd, id);
    if (!record || !current || current->id)
      invalid = true;
    else if (s.ok()) {
      current->id = *id;
      if (!current->sequence) invalid = true;
    } else if (s.code == StatusCode::QueueFull) {
      if (before == c.calls)
        ++c.local;
      else if (!current->rejects || *id)
        invalid = true;
    } else
      invalid = true;
    return s;
  }
  int SubmitJob(int fd, uint32_t h, const BackendCommand& cmd,
                uint64_t* seq) override {
    int rc = KernelDriverBackend::SubmitJob(fd, h, cmd, seq);
    ++c.calls;
    if (rc == EAGAIN) {
      ++c.again;
      if (!first) first = current;
      if (current) ++current->rejects;
    } else if (rc)
      ++c.other;
    else {
      ++c.accepted;
      if (*seq != c.accepted || !current)
        invalid = true;
      else
        current->sequence = *seq;
    }
    return rc;
  }
  int ReadRecords(int fd, Batch* batch, size_t* n) override {
    int rc = KernelDriverBackend::ReadRecords(fd, batch, n);
    if (!rc)
      for (size_t i = 0; i < *n; ++i) {
        auto& r = (*batch)[i];
        ++c.reads;
        if (r.sequence < read_count.size() && r.state == TaskState::Completed &&
            !r.error)
          ++read_count[r.sequence];
      }
    return rc;
  }
  int Reap(int fd, uint32_t h, uint64_t seq) override {
    int rc = KernelDriverBackend::Reap(fd, h, seq);
    ++c.reap_calls;
    if (!rc) {
      ++c.reaped;
      if (seq < acks.size()) ++acks[seq];
    }
    return rc;
  }
};

template <class T>
T get(Result<T> r) {
  if (!r.ok()) std::cerr << r.status().message;
  CHECK(r.ok());
  return std::move(r).value();
}
bool runtimeCycle(Cycle& c) {
  c.streams = c.d == 1 ? 4 : c.d == 4 ? 16 : 32;
  auto trace = std::make_shared<Trace>(c);
  injectKernelForTest(trace);
  Runtime rt;
  CHECK(rt.initialize().ok());
  auto dev = get(rt.openDevice(BackendKind::Kernel));
  auto ctx = get(dev->createContext({256, c.d}));
  std::vector<std::shared_ptr<Stream>> streams;
  for (unsigned i = 0; i < c.streams; ++i)
    streams.push_back(get(ctx->createStream()));
  std::vector<std::shared_ptr<Task>> tasks;
  std::vector<TaskToken> tokens;
  auto issue = [&](unsigned i, Command cmd) {
    auto r = streams[i]->submit(cmd);
    if (!r.ok() && r.status().code == StatusCode::QueueFull) ++c.front;
    auto t = get(std::move(r));
    tasks.push_back(t);
    ++c.admitted;
    tokens.push_back(t->token());
    CHECK(tokens.back().sequence == tasks.size());
  };
  Command delay{};
  delay.opcode = miniaccel::Opcode::Delay;
  delay.delay_ms = 900;
  issue(0, delay);
  bool observed = false;
  for (;;) {
    c.remaining();
    auto state = get(tasks[0]->query()).state;
    if (state == TaskState::Submitted) {
      observed = true;
      break;
    }
    if (state == TaskState::Completed) break;
    CHECK(state != TaskState::Failed && state != TaskState::Canceled);
    std::this_thread::yield();
  }
  for (unsigned i = 1; i < c.streams; ++i) issue(i, {});
  auto wait = [&](unsigned i) {
    auto result = get(tasks[i]->wait(c.remaining()));
    CHECK(result.token == tokens[i] && result.state == TaskState::Completed &&
          result.status.ok());
    ++c.terminal;
  };
  for (unsigned i = 0; i < c.streams; ++i) wait(i);
  issue(0, {});
  wait(c.streams);
  CHECK(ctx->close().ok());
  CHECK(acknowledgmentsForTest(*ctx) == tasks.size());
  CHECK(rt.shutdown().ok());
  CHECK(!trace->invalid && !c.local && !c.front && c.accepted == tasks.size());
  std::array<bool, 34> ids{};
  for (unsigned i = 0; i < tasks.size(); ++i) {
    auto& e = trace->entries[i];
    CHECK(e.record == recordForTest(*tasks[i]) &&
          tasks[i]->token() == tokens[i]);
    CHECK(e.id && e.id <= tasks.size() && !ids[e.id]);
    ids[e.id] = true;
    CHECK(e.sequence && e.sequence <= tasks.size() &&
          trace->read_count[e.sequence] == 1 && trace->acks[e.sequence] == 1);
    if (i == c.streams) {
      CHECK(e.sequence == tasks.size());
      c.refill = 1;
    }
    if (trace->first == &e) {
      c.sample = tokens[i];
      c.driver = e.sequence;
      c.backend = e.id;
      c.retries = e.rejects;
    }
  }
  CHECK(!c.again || c.retries);
  return observed && c.again;
}
}  // namespace
int main(int argc, char** argv) {
  CHECK(argc == 2);
  std::string_view layer = argv[1];
  CHECK(layer == "native" || layer == "runtime");
  for (unsigned d : {1, 4, 16}) {
    unsigned good = 0;
    for (unsigned a = 1; a <= 5 && good < 3; ++a) {
      std::cout << "cycle " << layer << " D=" << d << " attempt=" << a
                << std::endl;
      Cycle c{d, a};
      bool valid = layer == "native" ? native(c) : runtimeCycle(c);
      c.result(valid);
      good += valid;
    }
    CHECK(good == 3);
  }
}
