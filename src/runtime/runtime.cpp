#include "miniaccel/runtime.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include "backends/backend.hpp"
#include "backends/cpu/cpu_backend.hpp"
#ifdef __linux__
#include "backends/kernel/kernel_driver_backend.hpp"
#endif
#include "runtime/measurement.hpp"
#ifdef MINIACCEL_SCAN_STATS
#include <cstdio>
#endif

namespace miniaccel::internal {

struct Node;
struct DeviceState;
#ifndef NDEBUG
thread_local std::shared_ptr<IBackend> next_kernel_for_test;
void injectKernelForTest(std::shared_ptr<IBackend> backend) {
  next_kernel_for_test = std::move(backend);
}
#endif

/**
 * @brief Context 的内部状态（PIMPL 实体）
 *
 * 维护上下文的并发水位（pending/max_pending）、在途无锁后端操作计数（operations）、
 * 活跃内存映射计数（maps），以及下属 Stream/Buffer 的弱引用和任务索引。
 */
struct ContextState {
  Status acknowledgment_error;
#ifndef NDEBUG
  uint64_t acknowledgments{};
#endif
  std::shared_ptr<DeviceState>
      device;  ///< 强引用父级 Device，防止子对象存活时设备提前析构
  BackendContextHandle backend_context{};  ///< 底层后端分配的上下文句柄
  uint64_t id{};                           ///< Runtime 内唯一的 Context ID
  uint32_t generation{};  ///< 所属 Runtime 代际版本号（用于 TaskToken 防 ABA）
  uint64_t next_sequence{1};  ///< Context 内单调递增，0 表示耗尽
  size_t max_pending{};       ///< 允许排队与在途的最大任务数上限
  size_t pending{};           ///< 当前尚未进入终态的任务数量
  size_t operations{};        ///< 锁外后端操作计数（含 REAP）
  size_t maps{};              ///< 当前上下文中所有 Buffer 累计的活跃 map 次数
  bool closing{};             ///< 正在关闭标志：置位后拒绝新提交/新分配/新映射
  bool closed{};              ///< 已彻底关闭标志（后端上下文已销毁）
  bool finalizing{};  ///< 正在锁外销毁后端资源标志，防止并发 closeContext 重入
  std::vector<std::weak_ptr<StreamState>>
      streams;  ///< 下属 Stream 弱引用集合（避免循环引用）
  std::vector<std::weak_ptr<BufferState>> buffers;  ///< 下属 Buffer 弱引用集合
  std::unordered_map<uint64_t, std::shared_ptr<Node>>
      tasks;  ///< 活跃任务表：sequence -> Node
  ~ContextState() noexcept;
};

/**
 * @brief Buffer 的内部状态（PIMPL 实体）
 */
struct BufferState {
  std::shared_ptr<ContextState>
      context;  ///< 强引用所属 Context，保证 Buffer 存活期间上下文有效
  BackendBufferHandle handle{};  ///< 后端缓冲区句柄（0 表示已释放）
  size_t size{};                 ///< 缓冲区字节大小
  size_t maps{};  ///< 当前 Buffer 的活跃 map 引用计数（支持嵌套 map/unmap）
  ~BufferState() noexcept;
};

/**
 * @brief 用户态 DAG 调度节点（统一抽象普通命令任务与 Event 同步标记）
 */
struct Node {
  /// 调度器内部阶段状态
  enum class Phase {
    Waiting,      ///< 等待前置依赖完成
    Ready,        ///< 依赖已满足，等待下发后端
    Dispatching,  ///< 正在锁外调用 backend->submit() 的过渡态
    Submitted,    ///< 已成功提交至后端，等待完成分派线程回收
    Finished      ///< 已进入终态（Completed / Failed / Canceled）
  };

  std::shared_ptr<TaskRecord> record;  ///< 对应的任务状态机与埋点记录
  std::vector<std::shared_ptr<Node>>
      dependencies;  ///< 前置依赖节点列表（同 Stream 前驱 + Event 标记）
  std::vector<std::shared_ptr<Buffer>>
      buffers;             ///< 持有任务关联 Buffer 的强引用，防止异步执行期 UAF
  BackendCommand command;  ///< 校验转换后的后端命令参数
  BackendTaskId backend_id{};   ///< 后端返回的在途任务 ID（用于匹配完成事件）
  Phase phase{Phase::Waiting};  ///< 当前调度阶段
  bool marker{};                ///< Event 同步节点只在用户态处理
  Status result;  ///< 节点终态结果（供下游依赖检查是否触发 DependencyFailed）
};

/**
 * @brief Stream 的内部状态（FIFO 异步命令队列）
 */
struct StreamState {
  // Each Stream has at most one Submitted head. The chain link exists
  // before submit, so installing an accepted ID never allocates.
  std::weak_ptr<StreamState> next_route;
  std::shared_ptr<ContextState> context;  ///< 强引用所属 Context
  std::deque<std::shared_ptr<Node>>
      queue;  ///< 未完成节点的 FIFO 队列（调度器只推进队首节点）
  std::shared_ptr<Node>
      tail;  ///< 当前流最新入队的尾节点（用于串联同流 FIFO 依赖与快照同步）
  Status first_error;  ///< 本流历史上记录的首个错误状态
  uint64_t
      first_error_sequence{};  ///< 首个错误对应的任务序号（0 表示尚未出错）
  bool closing{};              ///< 流正在关闭标志
};

/**
 * @brief Event 的内部状态（跨 Stream 同步原语）
 */
struct EventState {
  std::shared_ptr<ContextState> context;  ///< 强引用所属 Context
  std::shared_ptr<Node>
      marker;             ///< 最近一次 record() 在目标 Stream 中插入的标记节点
  uint64_t generation{};  ///< 记录代际计数（每次 record 递增）
};

// Shared by all devices and generations of one Runtime. Zero means exhausted.
struct ContextIds {
  std::mutex mutex;
  uint64_t next{1};

  uint64_t take() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!next) return 0;
    return next++;
  }
};

/**
 * @brief Device 的内部状态（持有后端实例与双后台引擎线程）
 *
 * 全局锁序约定（严禁颠倒，防止死锁）：
 *   stop_mutex -> routing_mutex -> mutex
 */
struct DeviceState {
  DeviceState(std::shared_ptr<IBackend> impl, BackendKind kind,
              const char* name, std::shared_ptr<ContextIds> ids,
              uint32_t generation_in)
      : backend(std::move(impl)),
        info{0, kind, name, 0},
        context_ids(std::move(ids)),
        generation(generation_in) {}
  ~DeviceState() noexcept;

  /// 初始化后端并启动 scheduler / dispatcher 两根后台线程
  Status start();

  /// 幂等停止后台线程并关闭后端
  void stop() noexcept;

  /// 调度线程主循环：多流轮询检查依赖、传播失败、下发后端与处理背压
  void schedulerLoop();

  /// 完成分派线程主循环：轮询后端完成事件并推进任务终态
  void completionLoop();

  /// 统一终态收尾函数（调用方必须持有 mutex；通过 refs 把 Buffer
  /// 移出到锁外释放）
  void finishLocked(const std::shared_ptr<StreamState>& stream,
                    const std::shared_ptr<Node>& node, TaskState terminal,
                    Status status, std::vector<std::shared_ptr<Buffer>>& refs);

  const std::shared_ptr<IBackend> backend;
  DeviceInfo info;
  const std::shared_ptr<ContextIds> context_ids;
  BackendCapabilities capabilities;  ///< 后端支持的操作码能力位快照
  std::mutex mutex;  ///< 保护设备内所有 Context/Stream/Node 状态的主锁
  std::condition_variable
      changed;  ///< 状态变更条件变量（唤醒调度线程或等待关闭的线程）
  // 串行化“提交后端 -> 发布 backend_id”短窗口与完成事件消费，防止任务完成先于
  // ID 写入
  std::mutex routing_mutex;
  // Both production backends have 1024 completion slots. CPU can also
  // have a drained batch awaiting dispatch. Collisions share a bucket.
  std::array<std::weak_ptr<StreamState>, 1024> routes;
  std::mutex stop_mutex;  ///< 保证 stop() 并发调用的幂等性
  std::vector<std::weak_ptr<ContextState>>
      contexts;  ///< 已注册的 Context 弱引用列表
  std::vector<std::weak_ptr<StreamState>>
      streams;                ///< 已注册的 Stream 弱引用列表（供轮询调度）
#ifdef MINIACCEL_SCAN_STATS
  size_t scheduler_visits{}, completion_visits{}, retries{};
  uint64_t scheduler_ns{}, completion_ns{};
#endif
  size_t next_stream{};       ///< Round-Robin 轮询游标
  size_t opening_contexts{};  ///< 正在锁外创建后端 Context 的在途计数
  uint32_t generation;        ///< 当前设备实例所属的 Runtime 代际
  bool accepting{true};       ///< 是否允许创建新 Context（shutdown 时置 false）
  bool stopping{};            ///< 通知 schedulerLoop 退出的标志
  bool stopped{};             ///< stop() 已完成的幂等标志
  Status completion_error;
  bool faulted{};          ///< 完成通道故障时唤醒等待关闭的线程
  std::thread scheduler;   ///< 用户态依赖调度与下发线程
  std::thread dispatcher;  ///< 后端完成事件轮询与分派线程
};

/**
 * @brief 每个 Runtime 独立管理的设备与生命周期
 */
struct RuntimeState {
  std::mutex mutex;
  std::mutex lifecycle;
  Status kernel_error;
  std::vector<std::shared_ptr<DeviceState>> devices;
  std::shared_ptr<ContextIds> ids = std::make_shared<ContextIds>();
  uint32_t generation{};
  bool closing{};
};

/**
 * @brief 内部对象工厂（作为对外类的友元，受控构造 PIMPL 句柄与提取内部状态）
 */
struct Factory {
  static std::shared_ptr<Task> task(const std::shared_ptr<TaskRecord>& record) {
    return std::shared_ptr<Task>(new Task(record));
  }
  static std::shared_ptr<Buffer> buffer(const std::shared_ptr<BufferState>& s) {
    return std::shared_ptr<Buffer>(new Buffer(s));
  }
  static std::shared_ptr<Event> event(const std::shared_ptr<EventState>& s) {
    return std::shared_ptr<Event>(new Event(s));
  }
  static std::shared_ptr<Stream> stream(const std::shared_ptr<StreamState>& s) {
    return std::shared_ptr<Stream>(new Stream(s));
  }
  static std::shared_ptr<Context> context(
      const std::shared_ptr<ContextState>& s) {
    return std::shared_ptr<Context>(new Context(s));
  }
  static std::shared_ptr<Device> device(const std::shared_ptr<DeviceState>& s) {
    return std::shared_ptr<Device>(new Device(s));
  }
  static const std::shared_ptr<BufferState>& bufferState(const Buffer& buffer) {
    return buffer.state_;
  }
  static TaskTimes taskTimes(const Task& task) { return task.record_->times(); }
#ifndef NDEBUG
  /// Debug 构建专用：提取底层 CpuBackend 与 TaskTimes 供确定性测试使用
  static std::shared_ptr<CpuBackend> cpuBackend(const Device& device) {
    return std::dynamic_pointer_cast<CpuBackend>(device.state_->backend);
  }
  static uint64_t contextId(const Context& context) {
    return context.state_->id;
  }
  static uint64_t acknowledgments(const Context& context) {
    std::lock_guard<std::mutex> lock(context.state_->device->mutex);
    return context.state_->acknowledgments;
  }
#endif
};

TaskTimes snapshotTimes(const Task& task) { return Factory::taskTimes(task); }

namespace {
constexpr uint32_t kInfinite = std::numeric_limits<uint32_t>::max();

Status closed() { return {StatusCode::Closed, "object is closing or closed"}; }
Status outOfMemory() { return {StatusCode::OutOfMemory, "allocation failed"}; }

bool isTerminal(TaskState state) {
  return state == TaskState::Completed || state == TaskState::Failed ||
         state == TaskState::Canceled;
}

/**
 * @brief 将新节点（普通任务或同步标记）准入指定 Stream 队列
 *
 * 前置条件：调用方必须持有 device.mutex。
 * 防环证明：每条依赖边都指向同一个 Context 中序号严格更小的已准入节点，
 * 显式拓扑序检查确保插入操作绝不会在 DAG 中形成环路。
 */
Result<std::shared_ptr<Node>> admitLocked(
    const std::shared_ptr<StreamState>& stream, bool marker,
    const BackendCommand& command,
    const std::vector<std::shared_ptr<Buffer>>& refs,
    const std::shared_ptr<Node>& dependency, std::shared_ptr<Task>* task) {
  auto& ctx = *stream->context;
  if (ctx.closing || stream->closing) return closed();
  if (ctx.device->faulted)
    return Status{StatusCode::BackendUnavailable, "completion fault"};
  if (ctx.pending >= ctx.max_pending)
    return Status{StatusCode::QueueFull, "context pending queue full"};
  if (!ctx.next_sequence)
    return Status{StatusCode::InternalError, "task sequence exhausted"};

  const uint64_t sequence = ctx.next_sequence;
  // 拓扑序守卫：确保所有前驱节点序号严格小于当前节点，从数学上杜绝循环依赖
  for (const auto& predecessor : {stream->tail, dependency}) {
    if (predecessor && predecessor->record->query().token.sequence >= sequence)
      return Status{StatusCode::InvalidArgument, "cyclic dependency"};
  }

  try {
    auto node = std::make_shared<Node>();
    node->record = std::make_shared<TaskRecord>(
        TaskToken{ctx.id, ctx.generation, sequence});
    node->marker = marker;
    node->command = command;
    node->buffers = refs;  // 强引用保活所有输入/输出 Buffer

    // 串联同 Stream 前驱与跨 Stream 依赖（去重）
    if (stream->tail) node->dependencies.push_back(stream->tail);
    if (dependency && dependency != stream->tail)
      node->dependencies.push_back(dependency);

    std::shared_ptr<Task> result;
    if (task) result = Factory::task(node->record);

    // 强异常安全入队：若 ctx.tasks.emplace 抛 bad_alloc，自动回滚 stream->queue
    stream->queue.push_back(node);
    try {
      ctx.tasks.emplace(sequence, node);
    } catch (...) {
      stream->queue.pop_back();
      throw;
    }

    (void)node->record->transition(TaskState::WaitingDependencies);
    node->record->markAccepted();
    ++ctx.pending;
    ctx.next_sequence = sequence == UINT64_MAX ? 0 : sequence + 1;
    stream->tail = node;
    if (task) *task = std::move(result);
    return node;
  } catch (const std::bad_alloc&) {
    return outOfMemory();
  }
}

/**
 * @brief 校验用户态 Command 合法性并转换为 BackendCommand
 *
 * 检查项包括：后端能力位、操作码专属参数范围、Buffer 数量与非空性、
 * 跨 Context 隔离校验、偏移/长度防溢出越界检查，以及 VectorAdd
 * 输入输出别名冲突检查。
 */
Status validateLocked(const ContextState& ctx, const Command& command,
                      BackendCommand* converted) {
  const auto opcode = static_cast<internal::Opcode>(command.opcode);
  if (!ctx.device->capabilities.supports(opcode))
    return {StatusCode::Unsupported, "unsupported opcode"};

  size_t count = 0;
  switch (command.opcode) {
    case miniaccel::Opcode::Nop:
      if (command.bytes || command.delay_ms)
        return {StatusCode::InvalidArgument, "invalid nop"};
      break;
    case miniaccel::Opcode::Delay:
      if (command.delay_ms > 1000)
        return {StatusCode::InvalidArgument, "invalid delay"};
      break;
    case miniaccel::Opcode::Fill:
      count = 1;
      if (command.fill_byte > 255)
        return {StatusCode::InvalidArgument, "invalid fill byte"};
      break;
    case miniaccel::Opcode::Copy:
      count = 2;
      break;
    case miniaccel::Opcode::VectorAdd:
      count = 3;
      // VectorAdd 按 32 位元素（4 字节）操作，要求偏移与长度均 4 字节对齐
      if ((command.src_offset | command.dst_offset | command.bytes) & 3)
        return {StatusCode::InvalidArgument, "unaligned vector"};
      break;
    default:
      return {StatusCode::Unsupported, "unsupported opcode"};
  }

  if (command.buffers.size() != count)
    return {StatusCode::InvalidArgument, "wrong buffer count"};

  converted->opcode = opcode;
  converted->src_offset = command.src_offset;
  converted->dst_offset = command.dst_offset;
  converted->bytes = command.bytes;
  converted->delay_ms = command.delay_ms;
  converted->fill_byte = command.fill_byte;

  // 校验所有 Buffer 归属同一 Context 且尚未释放，并提取底层句柄
  try {
    converted->buffers.reserve(count);
    for (const auto& buffer : command.buffers) {
      if (!buffer) return {StatusCode::InvalidHandle, "null buffer"};
      const auto& state = Factory::bufferState(*buffer);
      if (state->context.get() != &ctx)
        return {StatusCode::WrongContext, "buffer belongs to another context"};
      if (!state->handle) return {StatusCode::InvalidHandle, "buffer released"};
      converted->buffers.push_back(state->handle);
    }
  } catch (const std::bad_alloc&) {
    return outOfMemory();
  }

  // 采用减法防整数溢出的区间越界检查：offset <= size && bytes <= size - offset
  const auto valid = [&](size_t index, uint64_t offset) {
    const size_t size = command.buffers[index]->size();
    return offset <= size && command.bytes <= size - offset;
  };
  if ((command.opcode == miniaccel::Opcode::Fill &&
       !valid(0, command.dst_offset)) ||
      (command.opcode == miniaccel::Opcode::Copy &&
       (!valid(0, command.src_offset) || !valid(1, command.dst_offset))) ||
      (command.opcode == miniaccel::Opcode::VectorAdd &&
       (!valid(0, command.src_offset) || !valid(1, command.src_offset) ||
        !valid(2, command.dst_offset))))
    return {StatusCode::InvalidArgument, "buffer range invalid"};

  // 禁止 VectorAdd
  // 的输出缓冲区与任一输入缓冲区指向同一底层句柄（防原地读写别名问题）
  if (command.opcode == miniaccel::Opcode::VectorAdd &&
      (converted->buffers[0] == converted->buffers[2] ||
       converted->buffers[1] == converted->buffers[2]))
    return {StatusCode::InvalidArgument, "vector input/output alias"};

  return {};
}
}  // namespace

Status DeviceState::start() {
  auto status = backend->initialize();
  if (!status.ok()) return status;
  capabilities = backend->capabilities();
  info.capability_bits = capabilities.opcode_bits;
  try {
    scheduler = std::thread([this] { schedulerLoop(); });
    dispatcher = std::thread([this] { completionLoop(); });
  } catch (const std::system_error&) {
    // 任一线程启动失败时立即调用 stop() 回收已启动的线程与后端
    stop();
    return {StatusCode::BackendUnavailable, "runtime thread creation failed"};
  }
  return {};
}

DeviceState::~DeviceState() noexcept {
  stop();
#ifdef MINIACCEL_SCAN_STATS
  std::fprintf(stderr,
               "scheduler_visits=%zu scheduler_ns=%llu completion_visits=%zu "
               "completion_ns=%llu retries=%zu\n",
               scheduler_visits, static_cast<unsigned long long>(scheduler_ns),
               completion_visits,
               static_cast<unsigned long long>(completion_ns), retries);
#endif
}

/**
 * @brief 幂等停止设备引擎
 *
 * 关闭顺序严格编排：
 * 1. 先停 scheduler 线程（不再有新任务下发后端）；
 * 2. 唤醒阻塞在 pollCompletions 上的 dispatcher；
 * 3. 回收 dispatcher 线程，最后释放设备 fd。
 */
void DeviceState::stop() noexcept {
  std::lock_guard<std::mutex> stop_lock(stop_mutex);
  if (stopped) return;
  {
    std::lock_guard<std::mutex> lock(mutex);
    accepting = false;
    stopping = true;
    changed.notify_all();
  }
  if (scheduler.joinable()) scheduler.join();
  backend->interruptPoll();
  if (dispatcher.joinable()) dispatcher.join();
  backend->shutdown();
  stopped = true;
}

/**
 * @brief 将流队首节点推进至终态并清理内部跟踪状态（调用方必须持有
 * device.mutex）
 *
 * 关键细节：不在此函数内直接清空 node->buffers，而是 swap 到外部传入的 refs，
 * 由调用方在释放 device.mutex 后再销毁，避免 ~BufferState() 再次请求
 * device.mutex 引发自死锁。
 */
void DeviceState::finishLocked(const std::shared_ptr<StreamState>& stream,
                               const std::shared_ptr<Node>& node,
                               TaskState terminal, Status status,
                               std::vector<std::shared_ptr<Buffer>>& refs) {
  auto& ctx = *stream->context;
  const auto token = node->record->query().token;
  // 内部不变量断言：只能按 FIFO 顺序完成队首节点，异常状态直接终止防止静默损坏
  if (node->phase == Node::Phase::Finished || stream->queue.empty() ||
      stream->queue.front() != node || !ctx.pending)
    std::terminate();

  node->phase = Node::Phase::Finished;
  node->result = status;
  // 记录本流首次出现的错误（供 Stream/Context::synchronize 上报最早错误）
  if (!status.ok() && !stream->first_error_sequence) {
    stream->first_error = status;
    stream->first_error_sequence = token.sequence;
  }

  // 将 Buffer 强引用转移到调用方局部变量，延迟到锁外释放
  refs.swap(node->buffers);
  node->dependencies.clear();  // 断开对前驱节点的引用，避免长链条内存累积
  ctx.tasks.erase(token.sequence);
  stream->queue.pop_front();
  --ctx.pending;

  Status transition;
  if (node->marker && terminal == TaskState::Completed)
    transition = node->record->completeMarker();
  else
    transition = node->record->transition(
        terminal, std::move(status),
        terminal == TaskState::Canceled && node->backend_id != 0);
  if (!transition.ok()) std::terminate();

  changed.notify_all();
}

/**
 * @brief 用户态调度线程主循环
 *
 * 职责：
 * 1. 对所有活跃 Stream 做 Round-Robin 公平轮询，仅考察各流队首节点（保证单流
 * FIFO）；
 * 2. 若 Stream/Context 正在关闭，立即取消未下发节点；
 * 3. 若前置依赖存在失败，跳过后端直接触发 DependencyFailed 级联失败；
 * 4. 若为纯调度标记节点（Event），直接就地完成；
 * 5. 普通任务则释放主锁、持 routing_mutex 下发后端；若遇 QueueFull 则退回 Ready
 * 短暂退避重试。
 */
void DeviceState::schedulerLoop() {
  std::unique_lock<std::mutex> lock(mutex);
  while (!stopping && !faulted) {
    std::shared_ptr<StreamState> selected;
    std::shared_ptr<Node> node;
    const size_t count = streams.size();

#ifdef MINIACCEL_SCAN_STATS
    const auto scan_start = steadyNowNs();
#endif
    // Round-Robin 扫描所有流，寻找第一个可执行/可取消的队首节点
    for (size_t i = 0; i < count; ++i) {
#ifdef MINIACCEL_SCAN_STATS
      ++scheduler_visits;
#endif
      const size_t index = (next_stream + i) % count;
      auto stream = streams[index].lock();
      if (!stream || stream->queue.empty()) continue;
      auto candidate = stream->queue.front();
      // 已在途或正在下发的队首节点跳过，继续推进其他流
      if (candidate->phase == Node::Phase::Submitted ||
          candidate->phase == Node::Phase::Dispatching)
        continue;

      bool ready = stream->closing || stream->context->closing;
      if (!ready) {
        ready = std::all_of(candidate->dependencies.begin(),
                            candidate->dependencies.end(), [](const auto& dep) {
                              return dep->phase == Node::Phase::Finished;
                            });
      }
      if (!ready) continue;

      selected = std::move(stream);
      node = std::move(candidate);
      next_stream = (index + 1) % count;
      break;
    }

#ifdef MINIACCEL_SCAN_STATS
    scheduler_ns += steadyNowNs() - scan_start;
#endif
    if (!selected) {
      changed.wait(lock);
      continue;
    }

    std::vector<std::shared_ptr<Buffer>> release;

    // 路径 1：流或上下文正在关闭，直接取消未下发节点
    if (selected->closing || selected->context->closing) {
      finishLocked(selected, node, TaskState::Canceled,
                   {StatusCode::Canceled, "stream or context closed"}, release);
      lock.unlock();
      release.clear();  // 锁外释放 Buffer，防自死锁
      lock.lock();
      continue;
    }

    // 路径 2：检查前置依赖是否出错，若有则执行失败级联传播
    auto failed =
        std::find_if(node->dependencies.begin(), node->dependencies.end(),
                     [](const auto& dep) { return !dep->result.ok(); });
    if (failed != node->dependencies.end()) {
      const auto token = (*failed)->record->query().token;
      Status error{StatusCode::DependencyFailed,
                   "dependency sequence " + std::to_string(token.sequence) +
                       " failed: " + (*failed)->result.message};
      finishLocked(selected, node, TaskState::Failed, std::move(error),
                   release);
      lock.unlock();
      release.clear();
      lock.lock();
      continue;
    }

    // 所有依赖成功满足，推进任务状态机至 Ready 并打点
    if (node->phase == Node::Phase::Waiting) {
      if (!node->record->transition(TaskState::Ready).ok()) std::terminate();
      node->record->markReady();
      node->phase = Node::Phase::Ready;
    }

    // 路径 3：纯调度标记节点（Event::record / waitEvent），无需下发后端
    if (node->marker) {
      finishLocked(selected, node, TaskState::Completed, {}, release);
      lock.unlock();
      release.clear();
      lock.lock();
      continue;
    }

    // 路径 4：普通任务下发后端
    // 先标记为 Dispatching 并释放主锁，避免 backend->submit() 阻塞其他线程访问
    // Runtime
    node->phase = Node::Phase::Dispatching;
    const auto backend_context = selected->context->backend_context;
    lock.unlock();

    BackendTaskId backend_id{};
    // 加 routing_mutex 锁住“提交 -> 发布 backend_id”窗口，确保 completionLoop
    // 不会抢先消费
    std::unique_lock<std::mutex> route_lock(routing_mutex);
    const auto submitted_ns = steadyNowNs();
    auto status = backend->submit(backend_context, node->command, &backend_id);

    lock.lock();
    if (status.ok()) {
      auto& bucket = routes[backend_id % routes.size()];
      selected->next_route = std::move(bucket);
      bucket = selected;
      node->backend_id = backend_id;
      node->phase = Node::Phase::Submitted;
      node->record->markBackendSubmit(submitted_ns);
      if (!node->record->transition(TaskState::Submitted).ok())
        std::terminate();
    } else if (status.code == StatusCode::QueueFull) {
#ifdef MINIACCEL_SCAN_STATS
      ++retries;
#endif
      // 后端队列/在途窗口满（背压）：回退至 Ready，稍后重试
      node->phase = Node::Phase::Ready;
    } else {
      finishLocked(selected, node, TaskState::Failed, std::move(status),
                   release);
    }
    route_lock.unlock();

    if (!release.empty()) {
      lock.unlock();
      release.clear();
      lock.lock();
    }

    // 遭遇后端背压时短休眠（或等待其他任务完成提前唤醒），避免空转占满 CPU
    if (node->phase == Node::Phase::Ready)
      changed.wait_for(lock, std::chrono::milliseconds(10));
  }
}

/**
 * @brief 完成分派线程主循环（Completion Dispatcher）
 *
 * 批量拉取底层后端的完成事件，按 backend_id 匹配对应的 Submitted 队首节点，
 * 记录后端完成时间戳并推进任务进入终态。
 */
void DeviceState::completionLoop() {
  std::vector<BackendCompletion> completions;
  for (;;) {
    completions.clear();
    const auto status = backend->pollCompletions(
        completions, info.backend == BackendKind::Kernel ? -1 : 50);
    if (status.code == StatusCode::Timeout) continue;
    if (!status.ok()) {
      // 后端完成通道发生不可恢复故障：标记 faulted 唤醒所有等待关闭的线程
      std::lock_guard<std::mutex> lock(mutex);
      if (status.code == StatusCode::Closed && stopping) break;
      completion_error = status;
      faulted = true;
      changed.notify_all();
      break;
    }

    const auto received_ns = steadyNowNs();
    for (auto& completion : completions) {
      std::vector<std::shared_ptr<Buffer>> release;
      // 严格遵守锁序：先 routing_mutex，再 device.mutex
      std::shared_ptr<ContextState> confirming;
      {
        std::lock_guard<std::mutex> route_lock(routing_mutex);
        std::lock_guard<std::mutex> lock(mutex);
        std::shared_ptr<StreamState> found;
        std::shared_ptr<Node> node;
#ifdef MINIACCEL_SCAN_STATS
        const auto scan_start = steadyNowNs();
#endif
        auto& bucket = routes[completion.id % routes.size()];
        std::shared_ptr<StreamState> previous;
        for (auto stream = bucket.lock(); stream;
             stream = stream->next_route.lock()) {
#ifdef MINIACCEL_SCAN_STATS
          ++completion_visits;
#endif
          if (stream->queue.empty()) break;
          const auto& candidate = stream->queue.front();
          if (candidate->phase != Node::Phase::Submitted) break;
          if (candidate->backend_id == completion.id) {
            node = candidate;
            found = std::move(stream);
            break;
          }
          previous = stream;
        }
#ifdef MINIACCEL_SCAN_STATS
        completion_ns += steadyNowNs() - scan_start;
#endif
        // 收到未知任务 ID 或非终态回报，视为后端协议异常
        if (!found || !isTerminal(completion.state)) {
          completion_error = {StatusCode::IoError,
                              "unmatched or nonterminal completion"};
          faulted = true;
          changed.notify_all();
          continue;
        }
        auto& link = previous ? previous->next_route : bucket;
        link = std::move(found->next_route);
        if (info.backend == BackendKind::Kernel) {
          confirming = found->context;
          ++confirming->operations;
        }
        node->record->markBackendComplete(completion.completed_ns, received_ns);
        finishLocked(found, node, completion.state,
                     std::move(completion.status), release);
      }
      // 锁外销毁已完成的任务持有的 Buffer 引用
      release.clear();
      if (confirming) {
        // TaskRecord is terminal. Keep closeContext behind operations until
        // the driver has confirmed REAP, without holding either Runtime lock.
        auto ack = backend->acknowledgeCompletion(completion.id);
        std::lock_guard<std::mutex> lock(mutex);
        if (!ack.ok()) {
          confirming->closing = true;
          if (confirming->acknowledgment_error.ok())
            confirming->acknowledgment_error = std::move(ack);
        }
#ifndef NDEBUG
        if (ack.ok()) ++confirming->acknowledgments;
#endif
        --confirming->operations;
        changed.notify_all();
      }
    }
  }
}

namespace {
/// 关闭指定 Stream：标记 closing 并等待队内未下发任务被取消、在途任务完成
Status closeStream(const std::shared_ptr<StreamState>& stream) {
  auto& device = *stream->context->device;
  std::unique_lock<std::mutex> lock(device.mutex);
  stream->closing = true;
  device.changed.notify_all();
  device.changed.wait(lock,
                      [&] { return stream->queue.empty() || device.faulted; });
  if (!stream->queue.empty())
    return {StatusCode::BackendUnavailable, "backend completion unavailable"};
  return {};
}

/**
 * @brief 安全关闭 Context 并释放关联的所有后端资源
 *
 * 执行流程：
 * 1. 置 closing=true 拦截新操作，等待所有 pending 任务、在途 operations 与并发
 * finalizing 归零；
 * 2. 若仍有未解除的 Buffer 映射（context->maps > 0），返回 Busy
 * 拒绝销毁底层内存；
 * 3. 置 finalizing=true 后在锁外逐一释放所有 Buffer 句柄并销毁后端 Context。
 */
Status closeContext(const std::shared_ptr<ContextState>& context) {
  auto& device = *context->device;
  std::vector<std::shared_ptr<BufferState>> buffers;
  std::unique_lock<std::mutex> lock(device.mutex);
  if (context->closed) return {};
  context->closing = true;
  device.changed.notify_all();
  device.changed.wait(lock, [&] {
    return (!context->pending && !context->operations &&
            !context->finalizing) ||
           device.faulted;
  });
  if (context->closed) return {};
  if (device.faulted)
    return {StatusCode::BackendUnavailable, device.completion_error.message};
  if (!context->acknowledgment_error.ok())
    return std::exchange(context->acknowledgment_error, Status{});
  if (context->pending || context->operations)
    return {StatusCode::BackendUnavailable, "backend completion unavailable"};
  if (context->maps) return {StatusCode::Busy, "buffer mappings remain"};

  // 提升弱引用为强引用快照，防止锁外遍历释放时对象失效
  try {
    for (const auto& weak : context->buffers)
      if (auto buffer = weak.lock()) buffers.push_back(std::move(buffer));
  } catch (const std::bad_alloc&) {
    return outOfMemory();
  }

  context->finalizing = true;
  lock.unlock();

  Status status;
  for (const auto& buffer : buffers) {
    lock.lock();
    const auto handle = buffer->handle;
    lock.unlock();
    if (!handle) continue;
    status = device.backend->releaseBuffer(handle);
    if (!status.ok()) break;
    // closing 状态已阻断新 map/alloc/submit，且所有 unmap
    // 均已排空，可安全清零句柄
    lock.lock();
    buffer->handle = 0;
    lock.unlock();
  }
  if (status.ok())
    status = device.backend->destroyContext(context->backend_context);

  lock.lock();
  if (status.ok()) context->closed = true;
  context->finalizing = false;
  device.changed.notify_all();
  lock.unlock();
  buffers.clear();
  return status;
}
}  // namespace

ContextState::~ContextState() noexcept {
  // 兜底析构：由于子对象均强引用 ContextState，执行到此处时所有子对象已销毁
  // （也覆盖了 Context 包装类销毁时仍有已映射 Buffer 存活的场景）
  if (!closed && device) (void)device->backend->destroyContext(backend_context);
}

BufferState::~BufferState() noexcept {
  if (!context || !handle) return;
  auto& device = *context->device;
  size_t old_maps;
  BackendBufferHandle old_handle;
  {
    // 在锁内原子摘除句柄与映射计数，并递增 operations 阻止并发 closeContext
    // 提前销毁后端上下文
    std::lock_guard<std::mutex> lock(device.mutex);
    old_maps = maps;
    old_handle = handle;
    maps = 0;
    handle = 0;
    context->maps -= old_maps;
    ++context->operations;
  }
  // 锁外补齐所有未释放的 unmap 与 releaseBuffer
  device.backend->abandonBuffer(old_handle, old_maps);
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    --context->operations;
    device.changed.notify_all();
  }
}

namespace {
/// 同步点快照：记录某一时刻指定流的尾节点
struct Snapshot {
  std::shared_ptr<StreamState> stream;
  std::shared_ptr<Node> tail;
};

/**
 * @brief 基于统一截止时间等待一组流快照全部完成，并返回最早发生的错误
 *
 * 剩余超时时间向上取整到毫秒，避免微秒级截断导致提前误报 Timeout。
 */
Status waitSnapshots(const std::vector<Snapshot>& snapshots,
                     uint32_t timeout_ms) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (const auto& snapshot : snapshots) {
    uint32_t remaining = timeout_ms;
    if (timeout_ms != kInfinite) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        remaining = 0;
      } else {
        const auto duration = deadline - now;
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(duration);
        remaining = static_cast<uint32_t>(ms.count() + (ms < duration ? 1 : 0));
      }
    }
    auto result = snapshot.tail->record->wait(remaining);
    if (!result.ok()) return result.status();
  }

  // 所有快照均已到达终态后，汇总快照序号及之前各流中序号最早的错误
  Status first;
  uint64_t earliest = UINT64_MAX;
  for (const auto& snapshot : snapshots) {
    auto& device = *snapshot.stream->context->device;
    std::lock_guard<std::mutex> lock(device.mutex);
    const auto sequence = snapshot.tail->record->query().token.sequence;
    const auto error_sequence = snapshot.stream->first_error_sequence;
    if (error_sequence && error_sequence <= sequence &&
        error_sequence <= earliest) {
      earliest = error_sequence;
      first = snapshot.stream->first_error;
    }
  }
  return first;
}
}  // namespace
}  // namespace miniaccel::internal

// ============================================================================
// 对外公开 API 实现（miniaccel 命名空间）
// ============================================================================
namespace miniaccel {

// --- Task ---
Task::Task(std::shared_ptr<internal::TaskRecord> record)
    : record_(std::move(record)) {}
TaskToken Task::token() const { return record_->query().token; }
Result<TaskResult> Task::wait(uint32_t timeout_ms) {
  return record_->wait(timeout_ms);
}
Result<TaskResult> Task::query() const { return record_->query(); }

// --- Buffer ---
Buffer::Buffer(std::shared_ptr<internal::BufferState> state)
    : state_(std::move(state)) {}
Buffer::~Buffer() noexcept = default;
size_t Buffer::size() const noexcept { return state_->size; }

Result<void*> Buffer::map() {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  internal::BackendBufferHandle handle;
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (ctx.closing) return internal::closed();
    if (!state_->handle)
      return Status{StatusCode::InvalidHandle, "buffer released"};
    if (state_->maps == SIZE_MAX || ctx.maps == SIZE_MAX)
      return Status{StatusCode::InternalError, "mapping count exhausted"};
    handle = state_->handle;
    ++ctx.operations;  // 登记在途后端操作，防止并发 closeContext
  }
  auto result = device.backend->mapBuffer(handle);
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (result.ok()) {
      ++state_->maps;
      ++ctx.maps;
    }
    --ctx.operations;
    device.changed.notify_all();
  }
  return result;
}

Status Buffer::unmap() {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  internal::BackendBufferHandle handle;
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (!state_->maps && ctx.closing) return internal::closed();
    if (!state_->maps)
      return {StatusCode::InvalidArgument, "buffer is not mapped"};
    handle = state_->handle;
    // 先扣减映射计数（若后端 unmap 失败再回滚）并登记在途操作
    --state_->maps;
    --ctx.maps;
    ++ctx.operations;
  }
  auto status = device.backend->unmapBuffer(handle);
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (!status.ok()) {
      ++state_->maps;
      ++ctx.maps;
    }
    --ctx.operations;
    device.changed.notify_all();
  }
  return status;
}

Status Buffer::syncToDevice() {
  auto& ctx = *state_->context;
  std::lock_guard<std::mutex> lock(ctx.device->mutex);
  if (ctx.closing) return internal::closed();
  if (!state_->handle) return {StatusCode::InvalidHandle, "buffer released"};
  // 当前 CPU 后端为共享主机内存，校验状态有效后直接返回成功
  return {};
}
Status Buffer::syncFromDevice() { return syncToDevice(); }

// --- Event ---
Event::Event(std::shared_ptr<internal::EventState> state)
    : state_(std::move(state)) {}
Event::~Event() noexcept = default;

Status Event::record(Stream& stream) {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  if (stream.state_->context != state_->context)
    return {StatusCode::WrongContext,
            "event and stream belong to different contexts"};
  std::lock_guard<std::mutex> lock(device.mutex);
  if (ctx.closing || stream.state_->closing) return internal::closed();
  if (state_->generation == UINT64_MAX)
    return {StatusCode::InternalError, "event generation exhausted"};
  // 在目标流队尾插入一个纯调度 marker 节点，捕获此刻的执行进度
  auto marker =
      internal::admitLocked(stream.state_, true, {}, {}, nullptr, nullptr);
  if (!marker.ok()) return marker.status();
  state_->marker = std::move(marker).value();
  ++state_->generation;
  device.changed.notify_all();
  return {};
}

Result<TaskResult> Event::wait(uint32_t timeout_ms) {
  std::shared_ptr<internal::Node> marker;
  {
    auto& ctx = *state_->context;
    std::lock_guard<std::mutex> lock(ctx.device->mutex);
    if (ctx.closing) return internal::closed();
    marker = state_->marker;
    if (!marker)
      return Status{StatusCode::InvalidArgument, "event is unrecorded"};
  }
  // 锁外阻塞等待对应 marker 节点到达终态
  return marker->record->wait(timeout_ms);
}

// --- Stream ---
Stream::Stream(std::shared_ptr<internal::StreamState> state)
    : state_(std::move(state)) {}
Stream::~Stream() noexcept {
  try {
    (void)close();
  } catch (...) {
  }
}

Result<std::shared_ptr<Task>> Stream::submit(const Command& command) {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  std::lock_guard<std::mutex> lock(device.mutex);
  if (ctx.closing || state_->closing) return internal::closed();
  internal::BackendCommand converted;
  auto status = internal::validateLocked(ctx, command, &converted);
  if (!status.ok()) return status;
  std::shared_ptr<Task> task;
  auto result = internal::admitLocked(state_, false, converted, command.buffers,
                                      nullptr, &task);
  if (!result.ok()) return result.status();
  device.changed.notify_all();
  return task;
}

Status Stream::waitEvent(const Event& event) {
  auto& ctx = *state_->context;
  auto& device = *ctx.device;
  if (event.state_->context != state_->context)
    return {StatusCode::WrongContext, "event belongs to another context"};
  std::lock_guard<std::mutex> lock(device.mutex);
  if (ctx.closing || state_->closing) return internal::closed();
  if (!event.state_->marker)
    return {StatusCode::InvalidArgument, "event is unrecorded"};
  // 在本流插入一个依赖 event->marker 的屏障 marker
  // 节点，阻断本流后续任务直到事件完成
  auto barrier = internal::admitLocked(state_, true, {}, {},
                                       event.state_->marker, nullptr);
  if (!barrier.ok()) return barrier.status();
  device.changed.notify_all();
  return {};
}

Status Stream::synchronize(uint32_t timeout_ms) {
  std::vector<internal::Snapshot> snapshots;
  {
    auto& ctx = *state_->context;
    std::lock_guard<std::mutex> lock(ctx.device->mutex);
    if (ctx.closing || state_->closing) return internal::closed();
    if (state_->tail) {
      try {
        snapshots.push_back({state_, state_->tail});
      } catch (const std::bad_alloc&) {
        return internal::outOfMemory();
      }
    }
  }
  return internal::waitSnapshots(snapshots, timeout_ms);
}

Status Stream::close() { return internal::closeStream(state_); }

// --- Context ---
Context::Context(std::shared_ptr<internal::ContextState> state)
    : state_(std::move(state)) {}
Context::~Context() noexcept {
  try {
    (void)close();
  } catch (...) {
  }
}

Result<std::shared_ptr<Stream>> Context::createStream() {
  auto& device = *state_->device;
  std::shared_ptr<internal::StreamState> stream;
  std::shared_ptr<Stream> result;
  try {
    stream = std::make_shared<internal::StreamState>();
    stream->context = state_;
    result = internal::Factory::stream(stream);
    std::lock_guard<std::mutex> lock(device.mutex);
    if (state_->closing) return internal::closed();

    // 惰性清理已销毁的弱引用，防止 streams 列表随长周期运行无限增长
    state_->streams.erase(
        std::remove_if(state_->streams.begin(), state_->streams.end(),
                       [](const auto& s) { return s.expired(); }),
        state_->streams.end());
    device.streams.erase(
        std::remove_if(device.streams.begin(), device.streams.end(),
                       [](const auto& s) { return s.expired(); }),
        device.streams.end());
    if (!device.streams.empty())
      device.next_stream %= device.streams.size();
    else
      device.next_stream = 0;

    // 强异常安全注册到 Context 与 Device 双列表
    state_->streams.push_back(stream);
    try {
      device.streams.push_back(stream);
    } catch (...) {
      state_->streams.pop_back();
      throw;
    }
    return result;
  } catch (const std::bad_alloc&) {
    return internal::outOfMemory();
  }
}

Result<std::shared_ptr<Event>> Context::createEvent() {
  try {
    auto event = std::make_shared<internal::EventState>();
    event->context = state_;
    auto result = internal::Factory::event(event);
    std::lock_guard<std::mutex> lock(state_->device->mutex);
    if (state_->closing) return internal::closed();
    return result;
  } catch (const std::bad_alloc&) {
    return internal::outOfMemory();
  }
}

Result<std::shared_ptr<Buffer>> Context::allocateBuffer(size_t size,
                                                        size_t alignment) {
  // 校验大小非零，且 alignment 至少为指针大小并为 2 的幂
  if (!size || alignment < sizeof(void*) || (alignment & (alignment - 1)))
    return Status{StatusCode::InvalidArgument, "invalid size or alignment"};

  auto& device = *state_->device;
  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (state_->closing) return internal::closed();
    ++state_->operations;  // 锁外分配期间阻止并发 closeContext
  }

  auto allocated =
      device.backend->allocateBuffer(state_->backend_context, size, alignment);
  std::shared_ptr<internal::BufferState> buffer;
  std::shared_ptr<Buffer> result;
  Status status;
  if (!allocated.ok()) {
    status = allocated.status();
  } else {
    try {
      buffer = std::make_shared<internal::BufferState>();
      buffer->context = state_;
      buffer->size = size;
      result = internal::Factory::buffer(buffer);
    } catch (const std::bad_alloc&) {
      status = internal::outOfMemory();
    }
  }

  {
    std::lock_guard<std::mutex> lock(device.mutex);
    if (status.ok() && state_->closing) status = internal::closed();
    if (status.ok()) {
      try {
        // 惰性清理过期 Buffer 弱引用并注册新缓冲区句柄
        state_->buffers.erase(
            std::remove_if(state_->buffers.begin(), state_->buffers.end(),
                           [](const auto& b) { return b.expired(); }),
            state_->buffers.end());
        state_->buffers.push_back(buffer);
        buffer->handle = allocated.value().handle;
      } catch (const std::bad_alloc&) {
        status = internal::outOfMemory();
      }
    }
  }

  // 注册失败或中途关闭时，在锁外回滚释放已分配的后端 Buffer，避免泄漏
  if (!status.ok()) {
    if (allocated.ok())
      (void)device.backend->releaseBuffer(allocated.value().handle);
  }

  {
    std::lock_guard<std::mutex> lock(device.mutex);
    --state_->operations;
    device.changed.notify_all();
  }
  if (!status.ok()) return status;
  return result;
}

Status Context::synchronize(uint32_t timeout_ms) {
  std::vector<internal::Snapshot> snapshots;
  {
    auto& device = *state_->device;
    std::lock_guard<std::mutex> lock(device.mutex);
    if (state_->closing) return internal::closed();
    try {
      // 为上下文内所有活跃 Stream 拍摄尾节点快照
      for (const auto& weak : state_->streams) {
        auto stream = weak.lock();
        if (stream && stream->tail) snapshots.push_back({stream, stream->tail});
      }
    } catch (const std::bad_alloc&) {
      return internal::outOfMemory();
    }
  }
  return internal::waitSnapshots(snapshots, timeout_ms);
}

Status Context::close() { return internal::closeContext(state_); }

// --- Device ---
Device::Device(std::shared_ptr<internal::DeviceState> state)
    : state_(std::move(state)) {}
Device::~Device() noexcept = default;
DeviceInfo Device::info() const { return state_->info; }

Result<std::shared_ptr<Context>> Device::createContext(
    const ContextConfig& config) {
  if (!config.max_pending_tasks || !config.max_inflight)
    return Status{StatusCode::InvalidArgument, "invalid context capacity"};
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->accepting) return internal::closed();
    if (state_->faulted)
      return Status{StatusCode::BackendUnavailable,
                    state_->completion_error.message};
    ++state_->opening_contexts;  // 登记在途创建，防止 Runtime::shutdown
                                 // 漏掉正在创建的 Context
  }

  auto backend_context = state_->backend->createContext(
      {config.max_pending_tasks, config.max_inflight});
  std::shared_ptr<internal::ContextState> context;
  Status status;
  if (!backend_context.ok()) {
    status = backend_context.status();
  } else {
    try {
      context = std::make_shared<internal::ContextState>();
      context->device = state_;
      // 在正式注册前先标为 closed=true，确保若注册失败由下方显式回滚销毁，避免
      // ~ContextState 双重释放
      context->closed = true;
      context->backend_context = backend_context.value();
      context->max_pending = config.max_pending_tasks;
    } catch (const std::bad_alloc&) {
      status = internal::outOfMemory();
    }
  }

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (status.ok() && !state_->accepting) status = internal::closed();
    if (status.ok()) context->id = state_->context_ids->take();
    if (status.ok() && !context->id)
      status = {StatusCode::InternalError, "context ids exhausted"};
    if (status.ok()) {
      try {
        state_->contexts.erase(
            std::remove_if(state_->contexts.begin(), state_->contexts.end(),
                           [](const auto& c) { return c.expired(); }),
            state_->contexts.end());
        state_->contexts.push_back(context);
        context->generation = state_->generation;
        context->closed =
            false;  // 注册成功，所有权移交给 ContextState 生命周期
      } catch (const std::bad_alloc&) {
        status = internal::outOfMemory();
      }
    }
  }

  if (!status.ok() && backend_context.ok())
    (void)state_->backend->destroyContext(backend_context.value());

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    --state_->opening_contexts;
    state_->changed.notify_all();
  }
  if (!status.ok()) return status;

  try {
    return internal::Factory::context(context);
  } catch (const std::bad_alloc&) {
    (void)internal::closeContext(context);
    return internal::outOfMemory();
  }
}

// --- Runtime ---
Runtime::Runtime() : state_(std::make_unique<internal::RuntimeState>()) {}
Runtime::~Runtime() noexcept {
  try {
    (void)shutdown();
  } catch (...) {
  }
}

Status Runtime::initialize() {
  std::unique_lock<std::mutex> lifecycle(state_->lifecycle, std::try_to_lock);
  if (!lifecycle || state_->closing)
    return {StatusCode::Busy, "runtime lifecycle change in progress"};
  if (!state_->devices.empty()) return {};
  if (state_->generation == UINT32_MAX)
    return {StatusCode::InternalError, "runtime generation exhausted"};

  // Build privately. Unpublished DeviceState destructors stop partially
  // started threads and backends without holding the registry mutex.
  try {
    std::vector<std::shared_ptr<internal::DeviceState>> devices;
    auto cpu = std::make_shared<internal::DeviceState>(
        std::make_shared<internal::CpuBackend>(), BackendKind::Cpu,
        "MiniAccel CPU Simulator", state_->ids, state_->generation + 1);
    auto status = cpu->start();
    if (!status.ok()) return status;
    devices.push_back(std::move(cpu));

    Status kernel_error{StatusCode::BackendUnavailable,
                        "Linux driver unavailable"};
#ifdef __linux__
    std::shared_ptr<internal::IBackend> adapter;
#ifndef NDEBUG
    adapter = std::move(internal::next_kernel_for_test);
#endif
    if (!adapter) adapter = std::make_shared<internal::KernelDriverBackend>();
    auto kernel = std::make_shared<internal::DeviceState>(
        std::move(adapter), BackendKind::Kernel, "MiniAccel Kernel Driver",
        state_->ids, state_->generation + 1);
    kernel_error = kernel->start();
    if (kernel_error.ok()) devices.push_back(std::move(kernel));
#endif

    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->kernel_error = std::move(kernel_error);
    ++state_->generation;
    state_->devices.swap(devices);
    return {};
  } catch (const std::bad_alloc&) {
    return internal::outOfMemory();
  }
}

std::vector<DeviceInfo> Runtime::enumerateDevices() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  std::vector<DeviceInfo> result;
  if (!state_->closing) {
    for (const auto& device : state_->devices) result.push_back(device->info);
  }
  return result;
}

Result<std::shared_ptr<Device>> Runtime::openDevice(BackendKind kind,
                                                    uint32_t ordinal) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->devices.empty() || state_->closing) return internal::closed();
  if (ordinal || (kind != BackendKind::Cpu && kind != BackendKind::Kernel))
    return Status{StatusCode::InvalidArgument, "unknown device"};
  try {
    for (const auto& device : state_->devices) {
      if (device->info.backend == kind)
        return internal::Factory::device(device);
    }
    if (kind == BackendKind::Kernel) return state_->kernel_error;
    return Status{StatusCode::BackendUnavailable, "device unavailable"};
  } catch (const std::bad_alloc&) {
    return internal::outOfMemory();
  }
}

/**
 * @brief 有序关闭整个 Runtime
 *
 * 1. 置 closing=true 并停止接收新 Context（accepting=false）；
 * 2. 等待所有在途 createContext 完成；
 * 3. 逐一关闭所有存活 Context（若存在未 unmap 的 Buffer 会返回 Busy
 * 并中止关闭）；
 * 4. 全部 Context 关闭成功后，停止 Device 后台引擎线程并重置设备指针。
 */
Status Runtime::shutdown() {
  std::unique_lock<std::mutex> lifecycle(state_->lifecycle, std::try_to_lock);
  if (!lifecycle)
    return {StatusCode::Busy, "runtime lifecycle change in progress"};
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->devices.empty()) return {};
    state_->closing = true;
  }
  // The lifecycle guard prevents replacement of the device list. No registry
  // lock is held while waiting for constructors, draining or joining.
  for (const auto& device : state_->devices) {
    std::lock_guard<std::mutex> lock(device->mutex);
    device->accepting = false;
  }
  std::vector<std::shared_ptr<internal::ContextState>> contexts;
  for (const auto& device : state_->devices) {
    std::unique_lock<std::mutex> lock(device->mutex);
    device->changed.wait(lock, [&] { return !device->opening_contexts; });
    try {
      contexts.reserve(contexts.size() + device->contexts.size());
      for (const auto& weak : device->contexts) {
        if (auto context = weak.lock()) contexts.push_back(std::move(context));
      }
    } catch (const std::bad_alloc&) {
      return internal::outOfMemory();
    }
  }
  Status first;
  for (const auto& context : contexts) {
    auto status = internal::closeContext(context);
    if (first.ok() && !status.ok()) first = std::move(status);
  }
  if (!first.ok()) return first;

  for (const auto& device : state_->devices) {
    auto status = device->backend->prepareShutdown();
    if (!status.ok()) return status;
  }
  for (const auto& device : state_->devices) device->stop();
  std::vector<std::shared_ptr<internal::DeviceState>> retired;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->devices.swap(retired);
    state_->closing = false;
  }
  return {};
}
}  // namespace miniaccel

#ifndef NDEBUG
// ============================================================================
// Debug 构建专用测试钩子（用于构造确定性延迟、故障注入与背压统计单元测试）
// ============================================================================
namespace miniaccel::internal {
void pauseCpuExecutionsForTest(const Device& device) {
  if (auto cpu = Factory::cpuBackend(device)) cpu->pauseExecutionsForTest();
}
void resumeCpuExecutionsForTest(const Device& device) {
  if (auto cpu = Factory::cpuBackend(device)) cpu->resumeExecutionsForTest();
}
void pauseCpuDelaysForTest(const Device& device) {
  if (auto cpu = Factory::cpuBackend(device)) cpu->pauseDelaysForTest();
}
void resumeCpuDelaysForTest(const Device& device) {
  if (auto cpu = Factory::cpuBackend(device)) cpu->resumeDelaysForTest();
}
void failNextCpuExecutionForTest(const Device& device) {
  if (auto cpu = Factory::cpuBackend(device)) cpu->failNextExecutionForTest();
}
uint64_t contextIdForTest(const Context& context) {
  return Factory::contextId(context);
}
uint64_t acknowledgmentsForTest(const Context& context) {
  return Factory::acknowledgments(context);
}
TaskTimes taskTimesForTest(const Task& task) {
  return Factory::taskTimes(task);
}
uint64_t cpuQueueFullCountForTest(const Device& device) {
  auto cpu = Factory::cpuBackend(device);
  return cpu ? cpu->queueFullCountForTest() : 0;
}
}  // namespace miniaccel::internal
#endif
