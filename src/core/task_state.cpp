#include "core/task_state.hpp"

#include <chrono>
#include <limits>

namespace miniaccel::internal {

/**
 * @brief 获取单调递增时钟的当前时间戳（单位：纳秒）
 *
 * 使用单调时钟 steady_clock 保证时间严格单调，不受系统校时或 NTP 跳变影响，
 * 用于统计任务各阶段的精确耗时。
 */
uint64_t steadyNowNs() noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

/**
 * @brief 线程安全地分配下一个任务凭证（TaskToken）
 *
 * 将 0 保留为非法/已耗尽哨兵值：
 * - 若 context_ / generation_ 为 0，或序号已耗尽（next_ == 0），返回 InvalidArgument；
 * - 当分配到最后一个合法序号 UINT64_MAX 后，将 next_ 置 0 以防止无符号整数回绕冲突。
 */
Result<TaskToken> TokenAllocator::allocate() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!context_ || !generation_ || !next_)
    return Status{StatusCode::InvalidArgument,
                  "invalid or exhausted token allocator"};
  const TaskToken token{context_, generation_, next_};
  next_ = next_ == UINT64_MAX ? 0 : next_ + 1;
  return token;
}

/// 判断指定状态是否为不可逆的终态（Completed / Failed / Canceled）
static bool terminal(TaskState s) {
  return s == TaskState::Completed || s == TaskState::Failed ||
         s == TaskState::Canceled;
}

/**
 * @brief 执行严格的状态机合法性校验并推进任务状态
 *
 * 校验分为两层：
 * 1. 状态迁移白名单（禁止终态逆转、非法跨步，以及未获后端确认的 Submitted -> Canceled）；
 * 2. 状态与错误码一致性不变量（例如 Failed 必须携带非 Ok 状态，Completed 必须为 Ok）。
 *
 * 当迁移进入终态时，记录 terminal_ns 并广播唤醒所有 wait() 线程。
 */
Status TaskRecord::transition(TaskState next, Status status, bool confirmed) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto current = result_.state;

  // 第一层校验：仅允许符合生命周期有向图的状态跳转
  bool valid = (current == TaskState::Created &&
                next == TaskState::WaitingDependencies) ||
               (current == TaskState::WaitingDependencies &&
                (next == TaskState::Ready || next == TaskState::Failed)) ||
               (current == TaskState::Ready &&
                (next == TaskState::Submitted || next == TaskState::Failed)) ||
               (current == TaskState::Submitted &&
                (next == TaskState::Completed || next == TaskState::Failed ||
                 (next == TaskState::Canceled && confirmed))) ||
               ((current == TaskState::Created ||
                 current == TaskState::WaitingDependencies ||
                 current == TaskState::Ready) &&
                next == TaskState::Canceled);

  // 第二层校验：确保目标状态与附带的 Status 语义严格一致
  if (!valid || (next == TaskState::Completed && !status.ok()) ||
      (next == TaskState::Failed && status.ok()) ||
      (next == TaskState::Canceled && status.code != StatusCode::Canceled) ||
      (!terminal(next) && !status.ok()))
    return {StatusCode::InvalidArgument, "invalid task transition or status"};

  result_.state = next;
  result_.status = std::move(status);

  // 进入终态时打点并唤醒所有阻塞等待者
  if (terminal(next)) {
    times_.terminal_ns = steadyNowNs();
    cv_.notify_all();
  }
  return {};
}

/**
 * @brief 完成纯用户态调度标记任务（如 Event::record 节点）
 *
 * 该类节点不提交至底层后端，在依赖全部满足（Ready）后直接跃迁至 Completed 终态。
 */
Status TaskRecord::completeMarker() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (result_.state != TaskState::Ready)
    return {StatusCode::InvalidArgument, "marker is not ready"};
  result_.state = TaskState::Completed;
  times_.terminal_ns = steadyNowNs();
  cv_.notify_all();
  return {};
}

/// 记录任务被 Runtime 接收的时刻
void TaskRecord::markAccepted() {
  std::lock_guard<std::mutex> lock(mutex_);
  times_.accepted_ns = steadyNowNs();
}

/// 记录任务前置依赖满足、进入就绪态的时刻
void TaskRecord::markReady() {
  std::lock_guard<std::mutex> lock(mutex_);
  times_.ready_ns = steadyNowNs();
}

/// 记录任务下发至底层后端的时刻（由调用方传入采样时间戳）
void TaskRecord::markBackendSubmit(uint64_t timestamp) {
  std::lock_guard<std::mutex> lock(mutex_);
  times_.backend_submit_ns = timestamp;
}

/// 记录底层后端完成执行的时刻（由调用方传入采样时间戳）
void TaskRecord::markBackendComplete(uint64_t timestamp, uint64_t received) {
  std::lock_guard<std::mutex> lock(mutex_);
  times_.received_ns = received;
  times_.backend_complete_ns = timestamp;
}

/// 线程安全地获取全链路时间戳快照
TaskTimes TaskRecord::times() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return times_;
}

/// 非阻塞、线程安全地查询任务当前状态与结果
TaskResult TaskRecord::query() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return result_;
}

/**
 * @brief 阻塞等待任务到达终态
 *
 * @param timeout_ms 等待超时（毫秒）；传入 UINT32_MAX 表示无限等待
 * @return 到达终态则返回 TaskResult；超时仅返回 StatusCode::Timeout，不会自动取消任务
 */
Result<TaskResult> TaskRecord::wait(uint32_t timeout_ms) {
  std::unique_lock<std::mutex> lock(mutex_);
  // 使用谓词防止虚假唤醒（Spurious Wakeup）以及任务在 wait 前已完成导致的死等
  auto done = [this] { return terminal(result_.state); };
  if (timeout_ms == UINT32_MAX)
    cv_.wait(lock, done);
  else if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), done))
    return Status{StatusCode::Timeout, "task wait timed out"};
  return result_;
}

}  // namespace miniaccel::internal