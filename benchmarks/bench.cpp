#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "core/thread_pool.hpp"
#include "miniaccel/runtime.hpp"
#include "runtime/measurement.hpp"

namespace {
using namespace miniaccel;
using internal::steadyNowNs;
struct Config {
  std::string backend, output, workload;
  unsigned bytes, delay;
  unsigned streams, producers, pending, depth, warmup, count, runs;
};
void require(bool ok, const char* why) {
  if (!ok) throw std::runtime_error(why);
}
Config parse(int argc, char** argv) {
  std::map<std::string, std::string> opts{
      {"--backend", "cpu"},      {"--workload", "nop"},
      {"--contexts", "1"},       {"--streams", "32"},
      {"--producers", "1"},      {"--max-pending", "256"},
      {"--max-inflight", "16"},  {"--warmup", "200"},
      {"--iterations", "10000"}, {"--runs", "5"},
      {"--output", ""},          {"--bytes", "0"},
      {"--delay-ms", "0"}};
  for (int i = 1; i < argc; i += 2) {
    require(i + 1 < argc && opts.count(argv[i]),
            "unknown or incomplete argument");
    opts[argv[i]] = argv[i + 1];
  }
  auto number = [&](const char* k, unsigned min, unsigned max) {
    size_t n;
    auto x = std::stoul(opts[k], &n);
    require(n == opts[k].size() && x >= min && x <= max, k);
    return unsigned(x);
  };
  const auto& op = opts["--workload"];
  bool buffers = op == "copy" || op == "vector-add";
  unsigned bytes = number("--bytes", 0, 8 << 20),
           delay = number("--delay-ms", 0, 100);
  require((opts["--backend"] == "cpu" || opts["--backend"] == "kernel") &&
              (op == "nop" || op == "delay" || buffers) &&
              opts["--contexts"] == "1" && !opts["--output"].empty(),
          "invalid backend, workload, context count or output");
  require((op == "delay") == bool(delay) && buffers == bool(bytes),
          "invalid bytes or delay");
  if (buffers)
    require(opts["--backend"] == "cpu" && opts["--streams"] == "1" &&
                bytes % 4 == 0,
            "use one CPU stream and whole floats");
  return {opts["--backend"],
          opts["--output"],
          op,
          bytes,
          delay,
          number("--streams", 1, 1024),
          number("--producers", 1, 64),
          number("--max-pending", 1, 65536),
          number("--max-inflight", 1, 16),
          number("--warmup", 200, 1000000),
          number("--iterations", delay == 100 ? 100 : 1000, 1000000),
          number("--runs", 1, 100)};
}
void check(Status s) {
  if (!s.ok()) throw std::runtime_error(s.message);
}
template <class T>
T get(Result<T> r) {
  check(r.status());
  return std::move(r).value();
}
struct Sample {
  uint64_t enter, returned;
  std::shared_ptr<Task> task;
};
using Streams = std::vector<std::shared_ptr<Stream>>;
struct Batch {
  std::vector<Sample> samples;
  unsigned full{};
  uint64_t cpu_ns{};
};
Batch measure(const Config& cfg, const Streams& streams, const Command& command,
              unsigned count) {
  Batch batch;
  batch.samples.resize(count);
  std::vector<std::thread> threads;
  std::atomic<unsigned> ready{}, full{};
  std::atomic<bool> go{}, stop{};
  std::exception_ptr error;
  std::mutex mutex;
  const auto deadline = steadyNowNs() + 180000000000ull;
  const unsigned window = std::max(1u, cfg.pending / cfg.producers);
  auto wait = [&](unsigned i) {
    auto r = get(batch.samples[i].task->wait(30000));
    require(r.state == TaskState::Completed &&
                r.token == batch.samples[i].task->token(),
            r.state == TaskState::Canceled ? "cancelled"
                                           : "failed or mismatched task");
  };
  auto worker = [&](unsigned rank) {
    try {
      ++ready;
      while (!go && !stop) {
        require(steadyNowNs() < deadline, "start timeout");
        std::this_thread::yield();
      }
      unsigned oldest = rank;
      for (unsigned i = rank; i < count && !stop; i += cfg.producers) {
        if ((i - oldest) / cfg.producers >= window) {
          wait(oldest);
          oldest += cfg.producers;
        }
        auto& s = batch.samples[i];
        for (;;) {
          require(steadyNowNs() < deadline && !stop, "admission timeout");
          s.enter = steadyNowNs();
          auto result = streams[i % cfg.streams]->submit(command);
          s.returned = steadyNowNs();
          if (result.ok()) {
            s.task = get(std::move(result));
            break;
          }
          if (result.status().code != StatusCode::QueueFull)
            check(result.status());
          ++full;
          std::this_thread::yield();
        }
      }
      for (; oldest < count && !stop; oldest += cfg.producers) wait(oldest);
    } catch (...) {
      std::lock_guard<std::mutex> guard(mutex);
      if (!error) error = std::current_exception();
      stop = true;
    }
  };
  try {
    for (unsigned i = 0; i < cfg.producers; i++)
      threads.emplace_back(worker, i);
    while (ready != cfg.producers) {
      require(steadyNowNs() < deadline, "start timeout");
      std::this_thread::yield();
    }
  } catch (...) {
    stop = true;
    for (auto& t : threads) t.join();
    throw;
  }
  auto start = std::clock();
  go = true;
  for (auto& t : threads) t.join();
  batch.cpu_ns = uint64_t((std::clock() - start) * 1e9 / CLOCKS_PER_SEC);
  if (error) std::rethrow_exception(error);
  batch.full = full;
  return batch;
}

void run(const Config& cfg, unsigned round, std::ostream& out) {
  Runtime runtime;
  check(runtime.initialize());
  bool kernel = cfg.backend == "kernel";
  auto device =
      get(runtime.openDevice(kernel ? BackendKind::Kernel : BackendKind::Cpu));
  auto ctx = get(device->createContext({cfg.pending, cfg.depth}));
  Streams streams;
  for (unsigned i = 0; i < cfg.streams; i++)
    streams.push_back(get(ctx->createStream()));
  Command command{};
  command.bytes = cfg.bytes;
  command.delay_ms = cfg.delay;
  if (cfg.delay) command.opcode = Opcode::Delay;
  const bool add = cfg.workload == "vector-add";
  if (cfg.bytes) {
    command.opcode = add ? Opcode::VectorAdd : Opcode::Copy;
    for (int i = 0; i < (add ? 3 : 2); ++i) {
      auto buffer = get(ctx->allocateBuffer(cfg.bytes));
      auto data = get(buffer->map());
      if (add)
        std::fill_n(static_cast<float*>(data), cfg.bytes / 4,
                    float(i + 1) * 2 - 1);
      else
        std::memset(data, i ? 0 : 0x5a, cfg.bytes);
      check(buffer->unmap());
      command.buffers.push_back(buffer);
    }
  }
  measure(cfg, streams, command, cfg.warmup);
  if (cfg.bytes) {
    auto& output = command.buffers.back();
    std::memset(get(output->map()), 0, cfg.bytes);
    check(output->unmap());
  }
  auto batch = measure(cfg, streams, command, cfg.count);
  if (cfg.bytes) {
    auto& output = command.buffers.back();
    auto data = get(output->map());
    if (add) {
      auto f = static_cast<const float*>(data);
      require(
          std::all_of(f, f + cfg.bytes / 4, [](float v) { return v == 4.f; }),
          "vector mismatch");
    } else {
      auto p = static_cast<const unsigned char*>(data);
      require(std::all_of(p, p + cfg.bytes,
                          [](unsigned char v) { return v == 0x5a; }),
              "copy mismatch");
    }
    check(output->unmap());
  }
  check(ctx->close());
  check(runtime.shutdown());
  std::vector<bool> seen(cfg.count);
  auto first = batch.samples.front().task->token();
  for (const auto& s : batch.samples) {
    auto token = s.task->token();
    auto index = token.sequence - cfg.warmup - 1;
    require(token.context_id && token.context_id == first.context_id &&
                token.generation && token.generation == first.generation &&
                index < cfg.count && !seen[index],
            "token gap or duplicate");
    seen[index] = true;
    auto t = internal::snapshotTimes(*s.task);
    auto end = kernel ? t.received_ns : t.backend_complete_ns;
    require(s.enter <= t.accepted_ns && t.accepted_ns <= s.returned &&
                t.accepted_ns <= t.ready_ns &&
                t.ready_ns <= t.backend_submit_ns &&
                t.backend_submit_ns <= end && end <= t.terminal_ns &&
                t.backend_complete_ns,
            "timestamp violation");
    out << round << ',' << cfg.backend << "," << cfg.workload << ",1,"
        << cfg.streams << ',' << cfg.producers << ",256,"
        << (kernel ? 1 : internal::ThreadPool::default_workers()) << ','
        << t.accepted_ns << ',' << t.ready_ns << ',' << t.backend_submit_ns
        << ',' << t.backend_complete_ns << ',' << t.terminal_ns
        << ",Completed,0," << token.context_id << ':' << token.generation << ':'
        << token.sequence << ',' << s.enter << ',' << s.returned << ','
        << t.received_ns << ',' << cfg.pending << ',' << cfg.depth << ','
        << cfg.warmup << ',' << batch.full << ',' << batch.cpu_ns << ','
        << cfg.count << ',' << cfg.bytes << ',' << cfg.delay << '\n';
  }
  out.flush();
  std::cerr << "run=" << round << " completed=" << cfg.count
            << " rejected_queue_full=" << batch.full
            << " failed=0 canceled=0\n";
}
}  // namespace
int main(int argc, char** argv) try {
  const auto cfg = parse(argc, argv);
  std::filesystem::create_directories(cfg.output);
  auto path = cfg.output + "/benchmark-raw.csv";
  require(!std::filesystem::exists(path), "output exists");
  std::ofstream out(path);
  out.exceptions(std::ios::badbit | std::ios::failbit);
  out << "run_id,backend,opcode,context_count,stream_count,producer_count,"
         "queue_capacity,worker_count,accepted_ns,ready_ns,backend_submit_ns,"
         "backend_complete_ns,terminal_ns,terminal_state,error_code,task_token,"
         "enter_ns,return_ns,received_ns,max_pending,max_inflight,warmup,run_"
         "queue_full,run_cpu_ns,iterations,bytes,delay_ms\n";
  for (unsigned r = 1; r <= cfg.runs; r++) run(cfg, r, out);
  out.close();
} catch (const std::exception& e) {
  std::cerr << "INVALID " << e.what() << '\n';
  return 1;
}
