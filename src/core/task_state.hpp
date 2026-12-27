#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>

#include "miniaccel/task.hpp"

namespace miniaccel::internal {

/**
 * @brief 任务全链路时间戳埋点（单位：纳秒，基于单调时钟 steady_clock）
 *
 * 用于拆解异步任务在各阶段的耗时：
 * - 依赖等待耗时 = ready_ns - accepted_ns
 * - 队列排队耗时 = backend_submit_ns - ready_ns
 * - 仅 CPU 后端执行耗时 = backend_complete_ns - backend_submit_ns
 * - 端到端总延迟 = terminal_ns - accepted_ns
 */
struct TaskTimes {
  uint64_t accepted_ns{};          ///< 用户态 Runtime 接收任务的时间点
  uint64_t ready_ns{};             ///< 前置依赖全部满足、进入就绪状态的时间点
  uint64_t backend_submit_ns{};    ///< 实际下发至底层后端（CPU/内核）的时间点
  uint64_t backend_complete_ns{};  ///< 底层后端执行完毕回报的时间点
  uint64_t received_ns{};          ///< 用户态 pollCompletions 成功返回
  uint64_t terminal_ns{};          ///< 任务进入终态（Completed/Failed/Canceled）的时间点
};

/// 获取当前单调时钟时间戳（纳秒），不受系统时间跳变影响
uint64_t steadyNowNs() noexcept;

/**
 * @brief 线程安全的任务凭证（TaskToken）分配器
 *
 * 每个 Context 独立持有一个实例，用于在当前上下文内单调递增生成任务序号。
 */
class TokenAllocator {
 public:
  /**
   * @param context    所属 Context 的唯一标识
   * @param generation 上下文代际版本号（用于防复用导致的 ABA 问题）
   * @param first      起始序号，默认为 1（保留 0 作为无效/未初始化哨兵值）
   */
  TokenAllocator(uint64_t context, uint32_t generation, uint64_t first = 1)
      : context_(context), generation_(generation), next_(first) {}

  /// 线程安全地分配下一个 TaskToken（若序号溢出则返回错误状态）
  Result<TaskToken> allocate();

 private:
  std::mutex mutex_;     ///< 保护 next_ 并发递增的互斥锁
  uint64_t context_;     ///< 绑定的 Context ID
  uint32_t generation_;  ///< 绑定的代际版本号
  uint64_t next_;        ///< 下一个待分配的任务序号
};

/**
 * @brief 异步任务的内部共享状态记录（对外 Task 句柄的 PIMPL 实体）
 *
 * 由用户调用线程、用户态调度线程与后端完成线程并发访问，负责：
 * 1. 维护线程安全的任务状态机流转；
 * 2. 提供基于条件变量的阻塞等待与唤醒；
 * 3. 记录各阶段延迟时间戳。
 */
class TaskRecord {
 public:
  explicit TaskRecord(TaskToken token)
      : result_{token, TaskState::Created, {}} {}

  /**
   * @brief 执行合法性校验并推进任务状态机
   *
   * @param next                     目标状态
   * @param status                   附带的执行状态/错误信息（默认 Ok）
   * @param backend_cancel_confirmed 仅当任务已处于 Submitted 且后端明确确认已中止时为 true，
   *                                 防止用户态在后端仍在执行时单方面取消导致资源提前释放
   */
  Status transition(TaskState next, Status status = {},
                    bool backend_cancel_confirmed = false);

  /// 完成纯调度标记任务（如 Event::record 节点），跳过后端提交直接进入 Completed 终态
  Status completeMarker();

  /// 记录任务被 Runtime 接收的时间戳（内部采样 steadyNowNs）
  void markAccepted();

  /// 记录任务依赖满足、进入就绪态的时间戳（内部采样 steadyNowNs）
  void markReady();

  /// 记录任务下发至后端的时间戳（由调用方传入最贴近提交动作的采样值）
  void markBackendSubmit(uint64_t timestamp);

  /// 记录后端完成执行的时间戳（由调用方传入后端回报或采样的时间值）
  void markBackendComplete(uint64_t timestamp, uint64_t received);

  /// 线程安全地读取当前全链路时间戳快照
  TaskTimes times() const;

  /// 非阻塞、线程安全地查询任务当前状态与结果
  TaskResult query() const;

  /// 阻塞等待任务到达终态；若超过 timeout_ms 仍未完成则返回 StatusCode::Timeout
  Result<TaskResult> wait(uint32_t timeout_ms);

 private:
  mutable std::mutex mutex_;    ///< 保护 result_ 与 times_ 的互斥锁（mutable 允许 const 方法加锁）
  std::condition_variable cv_;  ///< 用于在任务进入终态时唤醒所有 wait() 阻塞线程
  TaskResult result_;           ///< 任务当前状态与最终结果
  TaskTimes times_;             ///< 任务各阶段性能埋点时间戳
};

}  // namespace miniaccel::internal