# MiniAccel Week 1 项目说明与验收记录

> 说明：本文档记录 MiniAccel 第 1 周（2026.11.23–11.29）学习路线、M0 里程碑实施映射、技术自测总结与 Week 2 规划。**项目规范性设计基线以 [docs/specs/README.md](./specs/README.md)（v1.0.1）为准**，本文档不覆盖或修改正式 Spec。

## 1. 项目定位与阶段路线（M0–M5）

MiniAccel 是面向 AI 芯片 Runtime 与 Linux 驱动框架的可运行异构计算原型，目标是在软件模拟环境中验证 `Application -> C++17 Runtime -> IBackend -> CpuBackend / KernelDriverBackend -> Character Driver` 全栈任务与资源生命周期闭环。

| 阶段 | 目标 | Gate | 当前状态 |
|---|---|---|---|
| **M0** | 公共 `Status`/`Result`/`TaskToken`/`TaskState`、`BoundedQueue`、`ThreadPool`、`IBackend`、`CpuBackend`、Demo 与压测 | **G0** | **已完成（Week 1）** |
| M1 | Linux Character Device + `DEVICE_QUERY` + UAPI + Workqueue 基础 | G1 | 计划中（12.07 起） |
| M2 | Kernel Client / Context / Buffer / `mmap` / Job / Completion | G2 | 计划中 |
| M3 | 统一 C++17 Public Runtime API（`Device`/`Context`/`Stream`/`Event`/`Buffer`/`Task`）与双 Backend | G3 | **Week 2 起步** |
| M4 | 两级调度、跨 Stream 依赖、背压重试、生命周期压测与故障注入 | G4 | 计划中 |
| M5 | Benchmark、结果归档与系统性文档总结 | G5 | 计划中 |

## 2. Week 1（11.23–11.29）任务与实际交付映射

| 日期 | 主题 | 仓库交付物 | 验证入口 |
|---|---|---|---|
| 11.23 周一 | Linux 线程模型、CMake、项目骨架 | [CMakeLists.txt](../CMakeLists.txt)、[docs/specs/](./specs/README.md)、[docs/PROJECT.md](./PROJECT.md) | `cmake -S . -B build/debug` |
| 11.24 周二 | Mutex、Condition Variable、有界队列 | [src/core/bounded_queue.hpp](../src/core/bounded_queue.hpp) | `ctest -R bounded_queue`（UT-004） |
| 11.25 周三 | Atomic、生产者消费者、线程池与状态机 | [src/core/thread_pool.hpp](../src/core/thread_pool.hpp)、[src/core/task_state.hpp](../src/core/task_state.hpp) | `ctest -R "task_state\|thread_pool"`（UT-002/003/005） |
| 11.26 周四 | 异步执行、`IBackend` 与 CPU Backend | [src/backends/backend.hpp](../src/backends/backend.hpp)、[src/backends/cpu/cpu_backend.cpp](../src/backends/cpu/cpu_backend.cpp) | `ctest -R "UT-00[6-9]"` |
| 11.27 周五 | 生命周期、Timeout、异常与安全 Shutdown | `TaskRecord::wait`/`query`、`CpuBackend::shutdown`、`ThreadPool::shutdown` | `ctest -R "task_state\|thread_pool\|UT-010"` |
| 11.28 周六 | 并发压测、TSan/ASan/UBSan 检查 | [tests/unit/](../tests/unit/)、[tests/integration/](../tests/integration/)、[docs/TEST_REPORT.md](./TEST_REPORT.md) | 4 组构建配置下 `10/10 PASS` |
| 11.29 周日 | VectorAdd Demo、XRT `ishim` 对照与 Week 1 验收 | [examples/vector_add.cpp](../examples/vector_add.cpp)、[README.md](../README.md)、[docs/ARCHITECTURE.md](./ARCHITECTURE.md) | `./build/debug/vector_add_demo`（`example_vector_add`） |

## 3. M0 验收清单（12 / 12）

1. **CMake 工程能正常构建**：Debug、Release、ASan+UBSan+LSan、TSan 四套构建零警告编译通过。
2. **项目目录与最小 Spec 已完成**：`include/miniaccel/`、`src/`、`examples/`、`tests/` 与 `docs/specs/`（v1.0.1）均就位。
3. **独立的 CPU 异步执行 Demo 可运行**：[examples/vector_add.cpp](../examples/vector_add.cpp) 编译为 `vector_add_demo`，完整跑通异步 `Delay` 超时探测 + `VectorAdd` 校验。
4. **有界队列支持多生产者与正确关闭**：`BoundedQueue<T>` 支持多线程并发 `push`/`pop`、`QueueFull` 背压及 `close()` 全员唤醒排空。
5. **ThreadPool 能执行任务并安全回收 Worker**：`ThreadPool` 支持多 Worker 并发执行、异常捕获回调与幂等排空 `shutdown()`。
6. **CPU Backend 能执行 VectorAdd**：`CpuBackend` 实现 `Nop`、`Delay`、`Fill`、`Copy`、`VectorAdd`，含对齐、越界与别名检查。
7. **TaskToken 与完成状态查询/等待**：`TokenAllocator` 构造并验证 Context 范围内非零唯一 `TaskToken`；`TaskRecord` 支持 `query()` 与 `wait(timeout_ms)`。
8. **支持超时与 Shutdown 语义**：`wait(0)` / `wait(timeout_ms > 0)` 返回 `Timeout` 且不误改任务状态；`shutdown()` 停止新任务并排空已接收任务。
9. **多线程提交测试无任务丢失或重复执行**：`test_bounded_queue` 与 `test_thread_pool` 均覆盖 `4 × 2500 = 10000` 恰好执行一次；`test_cpu_backend` 覆盖 4 生产者 × 500 `VectorAdd` 并发与早到完成缓冲。
10. **队列满、超时、异常与关闭测试通过**：`capacity = 1 / 8 / 64`、超时不失败、Worker 抛异常转 `Failed`、并发 `shutdown()` 无死锁全部验证通过。
11. **完成 TSan 数据竞争检查**：`setarch x86_64 -R ctest --test-dir build/tsan --output-on-failure` `10/10 PASS`，无数据竞争报告。
12. **提交 README、架构图、测试记录与 Git Commit**：见 [README.md](../README.md)、[docs/ARCHITECTURE.md](./ARCHITECTURE.md)、[docs/TEST_REPORT.md](./TEST_REPORT.md) 与主分支提交记录。

## 4. Week 1 技术自测要点总结

- **Day 1（进程/线程与异步意义）**：Linux 进程拥有独立虚拟地址空间和资源表，同进程线程通过 `clone()` 共享地址空间、文件描述符表、堆与全局变量，各自独立拥有栈、寄存器上下文与 TLS。Runtime 若在 `submit()` 内同步执行计算，将阻塞应用线程、无法重叠多任务排队与硬件/后台执行，也无法建立 Stream/Event 异步编排。
- **Day 2（条件变量与原子/互斥锁）**：`condition_variable::wait()` 必须配合谓词循环，以同时防止操作系统调度引起的**虚假唤醒**以及多线程竞争时状态在唤醒与重新加锁之间被他人消费。`std::atomic` 适合单个标量状态的无锁读写/CAS，而有界队列涉及容器结构与条件通知多个共享不变量，必须由 `mutex` + `condition_variable` 共同保护；`BoundedQueue::push` 采用非阻塞 `QueueFull` 返回而非阻塞生产者，以契合 Spec 中准入层显式背压语义。
- **Day 3（MPSC/MPMC 与状态同步）**：MPSC 只允许单消费者，无法扩展到多 Worker 线程池并行执行；MPMC 通过互斥锁保护队头/队尾支持多生产者和多消费者。`TaskState` 迁移涉及状态检查、终态唯一性与条件变量唤醒，必须受锁保护；`Queued -> Running`（或 M0 中的 `Ready -> Submitted` / 后台执行）状态推进分别归属消费调度者与执行者，终态只能进入一次。
- **Day 4（`submit` 语义与分层职责）**：`submit()` 返回 `Ok` 仅代表任务通过校验并被接受入队，不代表计算完成。Runtime 中 `Stream` 负责用户态提交线性化与前后依赖，Queue 承载有界缓冲，Backend（`IBackend`）屏蔽 CPU 线程池与内核驱动差异。
- **Day 5（超时语义与并发关闭）**：`wait_for()` 超时只表明调用方等待超时，绝不能将其误转为任务失败或擅自硬取消已提交的后台任务（`RUNTIME_SPEC.md` §3、`SCHEDULER_SPEC.md` §8.2）。`submit()` 与 `shutdown()` 并发时，由队列同一互斥锁保护 `closed_` 检查与入队：关闭前已入队的元素在 `close()` 后仍被 Worker 排空执行，关闭之后的提交统一返回 `Closed`。
- **Day 6（并发缺陷与 TSan 边界）**：Data Race 是两线程未同步地并发访问同一内存且至少一写；Deadlock 是多锁/多等待形成循环等待；Lost Wakeup 是状态改变发生在消费者检查条件与进入等待之间（或未在锁保护下配合谓词唤醒）。TSan 通过插桩与 happen-before 追踪只能发现**实际运行路径**中的已知数据竞争，不能代替状态机逻辑验证、死锁证明或穷举所有交织路径。
- **Day 7（XRT `ishim` 与 Backend 替换边界）**：参考 [XRT 研究文档](./research/xrt/README.md)，XRT 的 `ishim`（`core/common/ishim.h`）定义了 Runtime Core 与平台后端之间的稳定抽象边界（设备关闭、BO 分配、Context 创建、命令提交、等待完成）。MiniAccel 的 `IBackend` 借鉴该思想：当从 `CpuBackend` 切换到未来的 `KernelDriverBackend` 时，上层公共 C++17 API（`Runtime`/`Device`/`Context`/`Stream`/`Event`/`Buffer`/`Task`）保持不变，仅底层通过 `IBackend::capabilities()` 暴露操作差异（例如 Kernel 不支持 `VectorAdd` 时同步返回 `Unsupported`）。

## 5. Week 2 规划（M3 用户态 Runtime 基础，11.30–12.06）

按照 [RUNTIME_SPEC.md](./specs/RUNTIME_SPEC.md) 与 [SCHEDULER_SPEC.md](./specs/SCHEDULER_SPEC.md)，Week 2 聚焦在 `CpuBackend` 之上补齐用户态 Runtime 对象层，为 12 月 7 日起进入 Linux Character Driver（M1/M2）做好接口与调度准备：

1. **公共对象模型**：在 `include/miniaccel/` 完善 `Runtime`、`Device`、`Context`、`Stream`、`Event`、`Buffer`、`Command`、`Task` 公开接口（PImpl 或隔离内部实现，绝不暴露 UAPI）。
2. **身份与提交原子性（RT-13）**：实现全局单调 `context_id` 分配、`TaskRegistry`、`Context` 级 `max_pending_tasks` 配额，确保非法提交不消耗 `sequence` 与额度。
3. **Stream 顺序与 Event DAG（RT-05/06/07/08）**：实现同 Stream FIFO 串行、前驱失败传播（`DependencyFailed`）、`Event::record()` 不可变代际快照及环路检测。
4. **双层执行循环**：实现 `RuntimeScheduler`（Ready Stream Round-Robin）与 `CompletionDispatcher`（早到完成暂存 + 唯一终态转化），并以 `RT-01`～`RT-13` 验证。
