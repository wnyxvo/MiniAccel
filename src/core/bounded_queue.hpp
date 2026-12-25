#pragma once

#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "miniaccel/status.hpp"

namespace miniaccel::internal {

/**
 * @brief 线程安全的有界阻塞队列（多生产者 / 多消费者）
 *
 * 行为语义：
 * - push()：非阻塞入队，队列满时立即返回 StatusCode::QueueFull 实现显式背压；
 * - pop() ：阻塞出队，队列为空时休眠等待，直到有新元素或队列关闭；
 * - close()：幂等关闭（排空模式 / DRAIN），关闭后拒绝新入队，但允许消费者继续取完队列中已有的积压元素。
 */
template <class T>
class BoundedQueue {
  // 编译期契约：要求元素类型支持 noexcept 移动构造，
  // 确保 pop() 移出队首元素时不会抛异常，避免元素丢失或状态不一致
  static_assert(std::is_nothrow_move_constructible<T>::value,
                "Queue values must move without throwing");

 public:
  /**
   * @brief 构造指定容量的有界队列
   * @param capacity 队列最大元素容量（必须大于 0）
   * @throws std::invalid_argument 当 capacity 为 0 时抛出
   */
  explicit BoundedQueue(size_t capacity) : capacity_(capacity) {
    if (!capacity) throw std::invalid_argument("zero queue capacity");
  }

  /**
   * @brief 非阻塞入队（支持显式背压与 OOM 保护）
   *
   * @return Ok 表示入队成功；
   *         Closed 表示队列已关闭；
   *         QueueFull 表示队列已满（背压）；
   *         OutOfMemory 表示底层 std::deque 扩容分配失败
   */
  Status push(T value) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) return {StatusCode::Closed, "queue closed"};
    if (queue_.size() == capacity_)
      return {StatusCode::QueueFull, "queue full"};
    try {
      queue_.push_back(std::move(value));
    } catch (const std::bad_alloc&) {
      return {StatusCode::OutOfMemory, "queue allocation failed"};
    }
    // 唤醒一个正在 pop() 上休眠的消费者线程
    cv_.notify_one();
    return {};
  }

  /**
   * @brief 阻塞出队（排空语义）
   *
   * 队列为空且未关闭时阻塞等待；若队列已关闭但仍有积压元素，继续正常取出，
   * 直到队列彻底排空后返回 StatusCode::Closed。
   */
  Result<T> pop() {
    std::unique_lock<std::mutex> lock(mutex_);
    // 使用谓词防止虚假唤醒（Spurious Wakeup）
    cv_.wait(lock, [this] { return closed_ || !queue_.empty(); });
    // 仅在队列已关闭且完全为空时返回 Closed
    if (queue_.empty()) return Status{StatusCode::Closed, "queue drained"};
    T item = std::move(queue_.front());
    queue_.pop_front();
    return item;
  }

  /**
   * @brief 幂等、线程安全地关闭队列
   *
   * 标记关闭状态并广播唤醒所有阻塞在 pop() 上的消费者线程，使其在排空队列后优雅退出。
   */
  void close() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    cv_.notify_all();
  }

  /// 线程安全地查询当前队列中的元素数量快照
  size_t size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
  }

 private:
  size_t capacity_;             ///< 队列最大容量上限
  mutable std::mutex mutex_;    ///< 保护 queue_ 与 closed_ 的互斥锁（mutable 允许 const 方法加锁）
  std::condition_variable cv_;  ///< 用于在入队或关闭时唤醒阻塞的消费者线程
  std::deque<T> queue_;         ///< 底层 FIFO 存储容器
  bool closed_{false};          ///< 队列关闭标志位
};

}  // namespace miniaccel::internal