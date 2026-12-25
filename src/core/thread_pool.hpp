#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "core/bounded_queue.hpp"

namespace miniaccel::internal {

/**
 * @brief 有界工作线程池（CPU 模拟器后端的核心并发执行引擎）
 *
 * 结合 BoundedQueue 实现多生产者提交与多消费者执行，具备以下工程特性：
 * 1. 有界背压：队列满时显式返回错误，防止任务无限堆积；
 * 2. 异常隔离：工作函数抛出异常时通过 failure 回调向上传播，不导致工作线程崩溃；
 * 3. 安全关闭：支持幂等、线程安全的 shutdown()，析构时自动兜底回收所有线程。
 */
class ThreadPool {
 public:
  using Work = std::function<void()>;           ///< 正常执行的任务闭包
  using Failure = std::function<void(Status)>;  ///< 异常或中止时的失败通知回调

  /**
   * @brief 提交至线程池的单个作业单元
   */
  struct Job {
    Work work;        ///< 实际执行的业务逻辑
    Failure failure;  ///< 当 work 抛出异常或任务被中止时触发的回调

    /**
     * @brief 预先构造的异常状态对象
     *
     * 在任务准入（入队）前提前构造好，避免在 catch 异常路径中临时构造 std::string
     * 触发堆分配失败（如 std::bad_alloc）；错误路径仅需 noexcept 移动即可传递状态。
     */
    Status failure_status{StatusCode::InternalError,
                          "worker task threw an exception"};
  };

  /// 返回默认工作线程数（通常基于 hardware_concurrency 并提供最小保底值）
  static unsigned default_workers() noexcept;

  /**
   * @brief 构造并启动指定数量的工作线程
   *
   * @param workers  工作线程数量
   * @param capacity 内部有界任务队列的最大容量
   */
  ThreadPool(size_t workers, size_t capacity);

  /// 析构函数：自动调用 shutdown() 确保所有工作线程安全 join，防止 std::terminate
  ~ThreadPool() noexcept;

  /**
   * @brief 异步提交作业到有界队列
   *
   * @return 成功返回 Ok；队列满返回 QueueFull，线程池已关闭返回 Closed
   */
  Status submit(Job job);

  /**
   * @brief 查询 failure 回调自身抛出异常的累计次数
   *
   * 若上层传入的 failure 回调在执行时也抛出异常，工作线程会捕获该异常并递增此计数器，
   * 以防止线程意外终止；该作业的最终状态由回调持有者自行兜底。
   * 计数器单调递增，在 shutdown() 之后仍可安全读取（常用于测试断言与诊断）。
   */
  uint64_t failureCallbackErrors() const noexcept {
    return failure_callback_errors_.load();
  }

  /// 幂等、线程安全地关闭队列并等待所有工作线程退出
  void shutdown() noexcept;

 private:
  BoundedQueue<Job> queue_;                          ///< 有界任务队列（声明在 workers_ 之前，保证析构顺序安全）
  std::vector<std::thread> workers_;                 ///< 工作线程集合
  std::mutex shutdown_mutex_;                        ///< 保证 shutdown() 并发调用与析构兜底的幂等性
  std::atomic<uint64_t> failure_callback_errors_{0}; ///< failure 回调抛异常的原子诊断计数
};

}  // namespace miniaccel::internal