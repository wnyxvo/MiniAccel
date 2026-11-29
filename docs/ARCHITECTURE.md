# MiniAccel Week 1 / M0 架构说明

> 说明：本文档描述 **Week 1 已实现的 M0 用户态基础设施与 CPU Backend 架构**。完整跨层系统（含 Public Runtime SDK、`RuntimeScheduler`、`KernelDriverBackend` 与 Linux Character Driver）的权威规范见 [docs/specs/ARCHITECTURE.md](./specs/ARCHITECTURE.md) 与 [docs/specs/RUNTIME_SPEC.md](./specs/RUNTIME_SPEC.md)。

## 1. M0 已实现逻辑层次

```text
+-------------------------------------------------------------------+
| Examples & Tests (M0)                                             |
|  - examples/vector_add.cpp (vector_add_demo)                      |
|  - tests/unit/* (UT-001 ~ UT-005)                                 |
|  - tests/integration/test_cpu_backend.cpp (UT-006 ~ UT-010)       |
+---------------------------------+---------------------------------+
                                  |
                                  v
+-------------------------------------------------------------------+
| Public Types & M0 Core Primitives                                 |
|  - include/miniaccel/status.hpp : StatusCode, Status, Result<T>   |
|  - include/miniaccel/task.hpp   : TaskState, TaskToken, TaskResult|
|  - src/core/task_state.{hpp,cpp}: TokenAllocator, TaskRecord      |
|  - src/core/bounded_queue.hpp   : BoundedQueue<T>                 |
|  - src/core/thread_pool.{hpp,cpp}: ThreadPool (MPMC Worker Pool)  |
+---------------------------------+---------------------------------+
                                  |
                                  v
+-------------------------------------------------------------------+
| Internal Backend Abstraction (src/backends/backend.hpp)           |
|  - IBackend, Opcode, BackendCapabilities, BackendCommand,         |
|    BackendCompletion, BackendContextHandle, BackendBufferHandle   |
+---------------------------------+---------------------------------+
                                  |
                                  v
+-------------------------------------------------------------------+
| CpuBackend (src/backends/cpu/cpu_backend.{hpp,cpp})               |
|  - Context/Buffer/Map/Slot Tables (mutex_ protected)              |
|  - Pre-reserved Completion Slots (capacity = 1024 default)        |
|  - Context max_inflight Accounting (default = 16)                 |
|  - ThreadPool Workers -> Nop/Delay/Fill/Copy/VectorAdd Execution  |
+-------------------------------------------------------------------+
```

## 2. 异步提交与完成闭环（M0 数据流）

```text
Caller / Demo
  │
  ├─1. TokenAllocator::allocate() ──► TaskToken{ctx_id, gen, seq}
  ├─2. TaskRecord(Created -> WaitingDependencies -> Ready)
  ├─3. CpuBackend::submit(ctx, cmd, &backend_id)
  │      ├─ 校验 initialized_ / !stopping_ / ctx / Opcode 能力 / 参数 & 对齐 / 越界 / 别名
  │      ├─ 检查 context.inflight < max_inflight 与空闲 Completion Slot
  │      ├─ 预留 Slot (used=true, done=false) & ++inflight
  │      └─ ThreadPool::submit(job) -> BoundedQueue::push() (满则返回 QueueFull 并回滚槽位)
  │
  ├─4. TaskRecord -> Submitted，并向 CompletionRouter 登记 backend_id -> TaskRecord
  │      (若 Worker 已先完成并由 poller 放入 early_，则当场取出并立即完成状态转换)
  │
  ├─5. ThreadPool Worker 后台执行
  │      ├─ 成功 -> CpuBackend::complete(..., Ok) -> Slot{done=true, Completed} -> --inflight -> notify_all()
  │      └─ 异常 -> job.failure(status) noexcept -> Slot{done=true, Failed}    -> --inflight -> notify_all()
  │
  └─6. Poller Thread -> CpuBackend::pollCompletions(batch, timeout_ms)
         └─ 消费 done Slot 并释放 used=false -> TaskRecord::transition(Completed/Failed) -> notify_all()
              └─ TaskRecord::wait(timeout_ms) / query() 观测唯一终态
```

## 3. 关键并发、生命周期与架构决策

### 3.1 `IBackend` 与 XRT `ishim` 边界映射

借鉴 [Xilinx XRT 研究](./research/xrt/README.md) 中 `ishim.h` 将上层 Runtime 与平台驱动隔离的思想，MiniAccel 定义内部接口 `miniaccel::internal::IBackend`（[src/backends/backend.hpp](../src/backends/backend.hpp)）：

- **能力不隐式降级**：`IBackend::capabilities()` 通过位图（`Opcode` 值减 1 作为 bit 索引）声明支持的操作；不支持的操作在 `submit()` 同步返回 `StatusCode::Unsupported`。
- **不透明句柄**：`BackendContextHandle`、`BackendBufferHandle`、`BackendTaskId` 均为 `uint64_t` 逻辑编号，不暴露内核指针或 UAPI 结构。
- **完成预留槽位**：`CpuBackend` 在提交准入阶段预留有限 `Slot`，防止快速完成的任务丢失通知或无界内存增长。

### 3.2 核心不变量

1. **有界背压**：`BoundedQueue<T>::push()` 满时立即返回 `StatusCode::QueueFull`，不阻塞生产者线程；`pop()` 在队列空时条件变量等待，并在 `close()` 后唤醒所有阻塞消费者并排空已有元素。
2. **任务唯一终态**：`TaskRecord::transition()` 由互斥锁保护，只允许 `Created -> WaitingDependencies -> Ready -> Submitted -> Completed/Failed`（以及未启动任务 `Canceled`）；一旦进入终态不可再被覆盖或重复通知。
3. **超时语义**：`TaskRecord::wait(timeout_ms)` 与 `CpuBackend::pollCompletions(out, timeout_ms)` 超时仅返回 `StatusCode::Timeout`，不修改任务状态，也不取消后台任务。
4. **异步 Buffer 保活**：`CpuBackend::submit()` 在校验后将 `std::shared_ptr<Buffer>` 移入 Worker 闭包；即使调用方在提交后立即 `releaseBuffer()`，底层内存也会延迟至任务执行完成后安全释放。
5. **异常安全**：`ThreadPool` Worker 捕获任务异常并使用入队前准备好的 `Status`（移动构造 `noexcept`）调用失败处理器；`CpuBackend` 失败处理器为 `noexcept`，避免异常路径二次分配或遗失槽位归还。若通用调用方自定义回调抛异常，Worker 捕获并递增 `failureCallbackErrors()`，继续服务后续任务。
6. **无锁嵌套安全关闭**：`CpuBackend::shutdown()` 通过 `shutdown_mutex_` 串行化，先在 `mutex_` 下设置 `stopping_ = true`，**释放 `mutex_` 后**调用 `pool_->shutdown()` 等待 Worker 退出（Worker 内 `complete()` 需获取 `mutex_`），最后置 `stopped_ = true` 并唤醒所有 `pollCompletions` 等待者。已完成的未消费记录仍可由 `pollCompletions` 读出，排空后返回 `StatusCode::Closed`。

## 4. M0 与后续阶段边界（DEC-G0-001）

依据 [docs/specs/README.md](./specs/README.md) §4.1 裁决 `DEC-G0-001`：
- **M0 已提供**：`Status`/`Result`、`TaskToken`/`TaskState`/`TaskRecord`、`TokenAllocator`（单 Context 范围）、`BoundedQueue`、`ThreadPool`、`IBackend` 与 `CpuBackend`。
- **M3（Week 2+）实现**：公开 `Runtime`、`Device`、`Context`、`Stream`、`Event`、`Buffer`、`Task` API、全局单调 Context ID 分配、`Stream::submit` 原子准入事务（`RT-13`）、`RuntimeScheduler` 与 `CompletionDispatcher`。
- **M1/M2（12.07 起）实现**：Linux Character Driver（`/dev/mini_accel`）、UAPI（`uapi/miniaccel_uapi.h`）与 `KernelDriverBackend`。
