#include "core/thread_pool.hpp"

#include <algorithm>
#include <type_traits>

namespace miniaccel::internal {

// 编译期契约：确保 Status 移动构造不抛异常，从而保证异常回调路径不会触发二次堆分配或 std::terminate
static_assert(std::is_nothrow_move_constructible<Status>::value,
              "Failure delivery must not allocate when moving Status");

/**
 * @brief 计算默认工作线程数
 *
 * 将线程数钳制在 [1, 4] 区间内：
 * - 下限 1：防止容器或虚拟化环境下 hardware_concurrency() 返回 0；
 * - 上限 4：避免在高核数宿主机上默认拉起过多线程造成调度抖动。
 */
unsigned ThreadPool::default_workers() noexcept {
  return std::max(1u, std::min(4u, std::thread::hardware_concurrency()));
}

/**
 * @brief 构造有界线程池并启动工作线程
 *
 * @param workers  工作线程数量，允许范围 (0, 1024]
 * @param capacity 内部有界队列容量
 * @throws std::invalid_argument 当 workers 非法时抛出
 *
 * 强异常安全保证：若中途创建线程失败（如系统资源不足），catch 块会先关闭队列并
 * join 已启动的线程，防止栈展开时析构 joinable 的 std::thread 触发 std::terminate。
 */
ThreadPool::ThreadPool(size_t workers, size_t capacity) : queue_(capacity) {
  if (!workers || workers > 1024)
    throw std::invalid_argument("invalid worker count");

  try {
    workers_.reserve(workers);
    for (size_t i = 0; i < workers; ++i)
      workers_.emplace_back([this] {
        // 工作线程主循环：持续从有界队列消费，直到队列关闭且排空
        for (;;) {
          auto item = queue_.pop();
          if (!item.ok()) break;  // 队列已关闭且无剩余任务，优雅退出

          // 触发 Result::value() && 右值重载，零拷贝移出 Job
          auto job = std::move(item).value();

          // 双层异常隔离防火墙：确保任何业务异常或回调异常都不会杀死工作线程
          try {
            job.work();
          } catch (...) {
            try {
              // 使用入队前预构造好的 failure_status（noexcept 移动）通知上层
              job.failure(std::move(job.failure_status));
            } catch (...) {
              // failure 回调自身抛异常时仅记录诊断计数，保护线程继续运行
              failure_callback_errors_.fetch_add(1);
            }
          }
        }
      });
  } catch (...) {
    // 构造中途失败时的回滚清理：唤醒并回收已创建的半成品线程
    queue_.close();
    for (auto& worker : workers_) worker.join();
    throw;
  }
}

/// 析构函数：自动兜底执行 shutdown()，确保所有线程安全退出
ThreadPool::~ThreadPool() noexcept { shutdown(); }

/**
 * @brief 异步提交作业到有界队列
 *
 * 入口处强制校验 work 与 failure 均非空，防止异常路径调用空 std::function 抛出 bad_function_call。
 */
Status ThreadPool::submit(Job job) {
  if (!job.work || !job.failure)
    return {StatusCode::InvalidArgument, "work and failure handler required"};
  return queue_.push(std::move(job));
}

/**
 * @brief 幂等、线程安全地关闭线程池（排空模式 / DRAIN）
 *
 * 关闭队列后不再接受新任务，但允许工作线程消费完队列中已积压的任务再退出。
 * 注意：禁止在工作线程内部调用此方法，否则会触发自 join 死锁并导致 std::terminate。
 */
void ThreadPool::shutdown() noexcept {
  std::lock_guard<std::mutex> lock(shutdown_mutex_);
  queue_.close();
  for (auto& worker : workers_)
    if (worker.joinable()) worker.join();
}

}  // namespace miniaccel::internal