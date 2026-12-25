#pragma once

#include <cstdint>

#include "miniaccel/status.hpp"

namespace miniaccel {

/**
 * @brief 异步任务的生命周期状态机
 *
 * 状态流转路径：
 * Created -> WaitingDependencies -> Ready -> Submitted -> Completed / Failed / Canceled
 */
enum class TaskState : uint32_t {
  Created,              ///< 任务已创建，尚未进入调度流程
  WaitingDependencies,  ///< 正在用户态等待前置依赖（同 Stream 前序任务或 Event）完成
  Ready,                ///< 所有依赖已满足，具备下发至后端的条件
  Submitted,            ///< 已提交至底层后端（CPU 模拟器或内核驱动），处于在途执行中
  Completed,            ///< 终态：任务执行成功
  Failed,               ///< 终态：任务因自身或上游依赖错误而失败
  Canceled              ///< 终态：任务在完成前被取消（如上下文销毁或队列中止）
};

/**
 * @brief 全局唯一的异步任务凭证（轻量级值类型句柄）
 *
 * 用于在不暴露内部指针的情况下追踪、查询或等待任务。
 * 通过 (context_id, generation, sequence) 三元组确保并发安全与防复用冲突。
 */
struct TaskToken {
  uint64_t context_id{};  ///< 任务所属的 Context 标识，用于多上下文隔离
  uint32_t generation{};  ///< 代际版本号，防止 Context ID/槽位复用导致的 ABA 问题
  uint64_t sequence{};    ///< 当前 Context 内单调递增的任务序号

  bool operator==(const TaskToken& rhs) const noexcept {
    return context_id == rhs.context_id && generation == rhs.generation &&
           sequence == rhs.sequence;
  }

  bool operator!=(const TaskToken& rhs) const noexcept {
    return !(*this == rhs);
  }
};

/**
 * @brief 任务完成后的结果载体
 *
 * 由后端执行器或完成分派器（Completion Dispatcher）回传给等待方。
 */
struct TaskResult {
  TaskToken token{};   ///< 对应的任务唯一凭证
  TaskState state{};   ///< 任务的最终生命周期状态（通常为 Completed / Failed / Canceled）
  Status status{};     ///< 具体的执行状态码与错误信息（如 Timeout、DependencyFailed）
};

}  // namespace miniaccel