# C++17 多线程并发与同步模型（Week 1 / M0）

本文系统梳理 MiniAccel Week 1 中用到的 `std::mutex`、`std::condition_variable`、`std::atomic`、有界队列、线程池关闭协议与异步完成竞态处理。

---

## 1. 互斥锁与锁粒度设计

### 1.1 `std::lock_guard` vs `std::unique_lock`
- **`std::lock_guard<std::mutex>`**：最轻量的 RAII 锁守卫，构造加锁、析构解锁，不支持中途 `unlock()` 或移交给 `condition_variable`。用于短小临界区（如 `TokenAllocator::allocate()`、`TaskRecord::transition()`、`BoundedQueue::push()`、`CpuBackend::submit()`）。
- **`std::unique_lock<std::mutex>`**：支持在等待条件变量时由 `wait()` 原子释放锁并在唤醒后重新加锁。用于 `BoundedQueue::pop()`、`TaskRecord::wait()`、`CpuBackend::pollCompletions()`。

### 1.2 `mutable std::mutex` 与逻辑常量性（Logical Constness）
在 [bounded_queue.hpp](../../../src/core/bounded_queue.hpp) 的 `size() const`、[task_state.hpp](../../../src/core/task_state.hpp) 的 `query() const` 以及 [cpu_backend.hpp](../../../src/backends/cpu/cpu_backend.hpp) 中：

```cpp
mutable std::mutex mutex_;
```

`query()` 与 `size()` 在语义上是只读方法（`const`），但线程安全读取必须对互斥锁执行加/解锁（修改锁状态）。`mutable` 允许在 `const` 成员函数内锁定互斥量，既保持接口语义清晰，又避免使用危险的 `const_cast`。

---

## 2. 条件变量、虚假唤醒与唤醒丢失

### 2.1 为什么 `wait()` 必须带谓词（Predicate）
在 [bounded_queue.hpp](../../../src/core/bounded_queue.hpp) 第 35 行：

```cpp
cv_.wait(lock, [this] { return closed_ || !queue_.empty(); });
```

等价于：

```cpp
while (!(closed_ || !queue_.empty())) {
  cv_.wait(lock);
}
```

必须使用谓词循环的两个独立原因：
1. **虚假唤醒（Spurious Wakeup）**：操作系统/POSIX `pthread_cond_wait` 允许线程在没有任何线程调用 `notify` 时醒来（例如内核信号中断后恢复）。如果只用 `if` 判断一次，醒来后 `queue_` 仍为空就会越界访问。
2. **被唤醒抢占（Stolen Wakeup）**：MPMC 多消费者场景中，生产者 `notify_one()` 唤醒消费者 A 后，A 重新抢锁前，刚进入的消费者 B 可能先把唯一元素取走，导致 A 拿锁时队列再次变空。

### 2.2 唤醒丢失（Lost Wakeup）的根本成因与规避
如果生产者在**不持有同一把 `mutex_`** 的情况下修改 `closed_` 或入队并 `notify`，消费者可能在“检查条件为假”之后、“真正进入 `wait` 休眠”之前错过通知，造成永久阻塞。

正确做法：
- 状态变更（`closed_ = true;` 或 `queue_.push_back(...)`）**必须在持有 `mutex_` 期间完成**，与消费者 `cv_.wait(lock, pred)` 的检查-休眠原子衔接。
- **单播 vs 广播**：
  - `BoundedQueue::push()` 每次只增加 1 个元素，使用 `cv_.notify_one()` 唤醒 1 个消费者即可（避免惊群效应）。
  - `BoundedQueue::close()`、`TaskRecord::transition(terminal)`、`CpuBackend::complete()` 与 `CpuBackend::shutdown()` 使用 `cv_.notify_all()`：因为可能有多个线程同时等待同一任务完成或等待队列关闭，使用 `notify_one()` 会使其余等待者发生唤醒丢失（由 `test_bounded_queue.cpp` 的 `testCloseWakesBlockedConsumers()` 验证）。

### 2.3 `wait_for()` 与超时语义
在 [task_state.cpp](../../../src/core/task_state.cpp) 第 49～57 行与 [cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp) 第 309～313 行：
- `timeout_ms == UINT32_MAX`（或 `pollCompletions` 中 `timeout_ms < 0`）使用无界 `wait()`。
- 其他情况使用 `wait_for(lock, std::chrono::milliseconds(timeout_ms), pred)`。
- **核心不变量**：`wait_for` 返回 `false` 仅代表超时期间谓词未满足，绝不能顺手修改 `TaskState` 为 `Failed` 或 `Canceled`。

---

## 3. `std::atomic` 与互斥锁的边界

### 3.1 MiniAccel 中 `std::atomic` 的真实使用场景
1. **单标量单调故障计数**：[thread_pool.hpp](../../../src/core/thread_pool.hpp) 中 `std::atomic<uint64_t> failure_callback_errors_{0}`，在 Worker 捕获失败回调异常时调用 `.fetch_add(1)`，外部调用方无锁读取 `.load()`。
2. **单次测试故障注入开关**：[cpu_backend.hpp](../../../src/backends/cpu/cpu_backend.hpp) 中 `std::atomic<bool> fail_next_{false}`，通过 `.exchange(false)` 原子地“读取并清零”，保证多个并发 Worker 中恰好只有一个任务触发一次注入异常。
3. **测试并发计数与屏障**：在单元测试与压测中用 `std::vector<std::atomic<int>>` 验证 `4 × 2500 = 10000` 任务恰好执行一次、以及多生产者同时起跑（`std::atomic<bool> start`）。

### 3.2 为什么队列和任务状态机不用纯 `atomic` 而是用 `mutex`
- `std::atomic` 仅能原子化单个字长变量（或无锁 CAS 操作单个整数状态）。
- `BoundedQueue` 需要同时保持 `queue_` 内部双端队列结构、`capacity_` 约束、`closed_` 标志及条件变量唤醒的一致性。
- `TaskRecord` 需要同时保持 `TaskState`、`Status message`（`std::string` 非 trivially copyable，不能直接放进 `std::atomic<TaskResult>`）和条件变量通知的原子一致性。
- 因此，在状态包含复杂对象或多变量不变量时，使用短临界区 `std::mutex` 更简单、安全且容易在 TSan 下验证。

---

## 4. 有界队列与非阻塞背压设计

[bounded_queue.hpp](../../../src/core/bounded_queue.hpp) 实现了 MPMC（多生产者多消费者）有界队列，但与教材中“满时也阻塞”的阻塞队列有一处关键工程差异：

| 操作 | 队满 / 队空行为 | 设计原因 |
|---|---|---|
| `push(T)` | 队满**立即返回 `StatusCode::QueueFull`**（不阻塞） | 遵循 [ARCHITECTURE.md](../../specs/ARCHITECTURE.md) §8 与 `UT-004`/`UT-010`：让提交层感知背压并可回滚槽位/配额或切换队列，防止调用方线程被隐式卡死 |
| `pop()` | 队空时阻塞等待；`close()` 后排空现有元素再返回 `StatusCode::Closed` | Worker 线程空闲时休眠不空转 CPU；关闭时绝不丢弃已经进入队列的任务 |

**MPSC vs MPMC**：如果只支持单消费者（MPSC），线程池只能启动 1 个 Worker，无法利用多核并发执行。通过 `mutex_` 同步多个 Worker 对 `queue_.pop_front()` 的访问，使 `BoundedQueue` 天然支持 MPMC 线程池模型。

---

## 5. 线程池异常边界与安全关闭

分析 [thread_pool.hpp](../../../src/core/thread_pool.hpp) 与 [thread_pool.cpp](../../../src/core/thread_pool.cpp)：

### 5.1 两层 `try/catch` 隔离 Worker 异常
```cpp
try {
  job.work();
} catch (...) {
  try {
    job.failure(std::move(job.failure_status));
  } catch (...) {
    failure_callback_errors_.fetch_add(1);
  }
}
```
1. 任意用户任务抛出异常（无论是 `std::exception` 还是 `throw 42;` 等非标准异常）都不会导致 Worker 线程退出或触发 `std::terminate()`。
2. 如果通用调用方传入的 `job.failure` 自己也抛了异常，Worker 捕获后递增 `failureCallbackErrors()`，继续处理队列中后续任务（绝不重试可能带副作用的失败回调）。
3. `CpuBackend` 自身提供的 `job.failure` 标记为 `noexcept`，保证将预留的 `Slot` 置为 `TaskState::Failed` 并归还 `inflight` 配额。

### 5.2 `ThreadPool::shutdown()` 并发与幂等性
- 使用独立 `shutdown_mutex_` 串行化多次并发调用 `shutdown()`。
- 先调用 `queue_.close()`，使阻塞在 `pop()` 的空闲 Worker 醒来并在排空剩余已入队任务后退出循环；再对所有 `worker.joinable()` 执行 `worker.join()`。
- **关键禁忌**：不能从 Worker 线程内部同步调用 `ThreadPool::shutdown()`，否则线程尝试 `join()` 自己会触发 `std::system_error`（`resource_deadlock_would_occur`）。

---

## 6. 任务状态机与唯一终态

[task_state.cpp](../../../src/core/task_state.cpp) 中的 `TaskRecord` 实现了强约束状态机：

```text
Created -> WaitingDependencies -> Ready -> Submitted -> Completed
   │              │                 │          │
   │              ├────────────────►│          ├────────► Failed
   │              │                 ▼          │
   └──────────────┴────────────────►Canceled   └────────► Canceled (仅 backend_cancel_confirmed=true)
```

关键规则：
1. **单次终态**：一旦进入 `Completed`、`Failed`、`Canceled`，所有后续迁移全部返回 `InvalidArgument`（由 `test_task_state.cpp` 遍历全 $7 \times 7$ 状态对及 16 线程并发竞态完成验证）。
2. **状态与错误码耦合校验**：`Completed` 与非终态必须配 `status.ok()`；`Failed` 必须配 `!status.ok()`；`Canceled` 必须配 `StatusCode::Canceled`。
3. **Token 身份构造（`TokenAllocator`）**：拒绝 `context_id == 0`、`generation == 0` 或 `sequence == 0`，当 `sequence` 达到 `UINT64_MAX` 后置 `next_ = 0`，后续分配返回错误而不允许溢出回绕复用。

---

## 7. 早到完成竞态与反死锁关闭

### 7.1 “先放锁再 join”的反死锁原则（`CpuBackend::shutdown()`）
在 [cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp) 第 331～344 行，存在两把锁：`shutdown_mutex_` 和 `mutex_`。Worker 执行完任务进入 `complete()` 时必须获取 `mutex_` 来写入完成槽和扣减 `inflight`：

```cpp
void CpuBackend::shutdown() noexcept {
  std::lock_guard<std::mutex> shutdown_lock(shutdown_mutex_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) return;
    stopping_ = true;
  } // 必须在这里释放 mutex_！
  if (pool_) pool_->shutdown(); // 等待 Worker 退出，期间 Worker 会获取 mutex_
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    completion_cv_.notify_all();
  }
}
```

**如果持有 `mutex_` 调用 `pool_->shutdown()`**：主线程等 Worker 退出，Worker 在 `complete()` 中等主线程释放 `mutex_`，形成**经典 AB-BA / 锁-等待环路死锁**。缩小临界区、在调用 `pool_->shutdown()` 前释放 `mutex_` 彻底消除了这一死锁风险。

### 7.2 “完成先于映射登记”竞态（Early Completion Race）
在 [examples/vector_add.cpp](../../../examples/vector_add.cpp)（`M0CompletionRouter`）与 [test_cpu_backend.cpp](../../../tests/integration/test_cpu_backend.cpp) 中演示了一个典型异构运行时竞态：
1. 生产者线程调用 `backend.submit(ctx, cmd, &backend_id)`。
2. 后台 Worker 极快地执行完 `Nop`/`VectorAdd` 并写入完成槽，独立轮询线程 `pollCompletions` 在生产者从 `submit()` 返回并登记 `pending_[backend_id] = record` **之前**就读到了该完成记录！
3. 如果轮询线程因为查不到 `backend_id` 就丢弃通知，调用方将永久死等（Lost Completion）。

**解决办法（对应 `RUNTIME_SPEC.md` §7 与 `SCHEDULER_SPEC.md` §6）**：
- 生产者收到 `submit` 返回的 `backend_id` 后，**先将 `TaskRecord` 推进到 `Submitted`**（使状态机做好接受终态准备）。
- 再在 `dispatch_mutex` 下查询 `early_` 缓冲表：
  - 若 `early_` 中已有该 `backend_id`，立即取出 `BackendCompletion` 在锁外完成 `TaskRecord` 终态转换；
  - 若尚未到达，则写入 `pending_[backend_id] = record`，由轮询线程收到后取出并在锁外完成转换。
- 整个过程不在 `dispatch_mutex` 内阻塞调用 `submit()`、`pollCompletions()` 或 `TaskRecord::transition()`，既无锁嵌套也零丢失。

---

## 8. 单调时钟计时（`std::chrono::steady_clock`）

在 `CpuBackend::complete()` 与 `examples/vector_add.cpp` 中，所有延时测量与完成时间戳均采用 `std::chrono::steady_clock`（而非 `system_clock`）：
- `system_clock` 会受 NTP 对时、夏令时或系统时间跳变影响，出现时间倒退或突跳。
- `steady_clock` 保证单调非降，适合与内核态后续 `ktime_get_ns()`（`DRIVER_SPEC.md` §7）一样做局部区间耗时测量；同时需注意不同进程或用户态/内核态单调时钟域不直接相减对齐。
