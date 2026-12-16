# MiniAccel Week 1 知识点学习笔记（C++17 / 并发 / Linux / CMake）

> 本目录系统梳理 **MiniAccel Week 1（M0：Linux 并发与 CPU 异步执行原型）** 实际用到的全部核心知识点，所有示例、符号与设计权衡均直接对应仓库源码。  
> 关联文档：[Week 1 项目总结](../../PROJECT.md) · [M0 架构说明](../../ARCHITECTURE.md) · [Week 1 测试报告](../../TEST_REPORT.md) · [正式规范索引](../../specs/README.md)

## 1. 专题文档索引

| 文档 | 核心覆盖内容 | 对应源码 / 配置 |
|---|---|---|
| [C++17 语言特性与工程惯用法](./cpp17_language_and_idioms.md) | `enum class` 位图、`std::optional` 与 `Result<T>`、左/右值引用限定符、`noexcept` 与 `static_assert`、RAII 与 `shared_ptr` 保活、Strict Aliasing 与 `std::memcpy`、整数溢出防护、C++17 边界 | [status.hpp](../../../include/miniaccel/status.hpp)、[task.hpp](../../../include/miniaccel/task.hpp)、[backend.hpp](../../../src/backends/backend.hpp)、[cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp) |
| [C++17 多线程并发与同步模型](./cpp_concurrency_and_sync.md) | `std::mutex` / `mutable` / `lock_guard` vs `unique_lock`、`condition_variable` 虚假唤醒与谓词、`std::atomic` 边界、MPMC 有界队列与非阻塞背压、线程池异常与反死锁关闭、`TaskRecord` 状态机与早到完成缓冲、`steady_clock` | [bounded_queue.hpp](../../../src/core/bounded_queue.hpp)、[task_state.cpp](../../../src/core/task_state.cpp)、[thread_pool.cpp](../../../src/core/thread_pool.cpp)、[cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp)、[vector_add.cpp](../../../examples/vector_add.cpp) |
| [Linux 系统机制、POSIX 接口与 Sanitizer](./linux_system_and_sanitizers.md) | 进程 vs 线程（`clone()` 与共享资源）、`pthread` 与 `Threads::Threads`、`posix_memalign` 对齐分配与 `std::free`、ASan/UBSan/LSan 原理、TSan Happen-Before 与 `Linux 7.0` ASLR（`setarch x86_64 -R`）、GDB 多线程调试命令 | [cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp)、[TEST_REPORT.md](../../TEST_REPORT.md)、[docs/reviews/m0-pr1-round1/](../../reviews/m0-pr1-round1/README.md) |
| [CMake 工具链、测试框架与架构解耦](./cmake_toolchain_and_engineering.md) | `CMakeLists.txt` 逐行解析、C++17 标准与扩展控制、`PUBLIC`/`PRIVATE` 头文件隔离、Sanitizer 构建切换、Out-of-source 多目录、CTest 参数化与 JUnit 输出、`.clang-format`、XRT `ishim.h` 到 `IBackend` | [CMakeLists.txt](../../../CMakeLists.txt)、[.clang-format](../../../.clang-format)、[.gitignore](../../../.gitignore)、[xrt/README.md](../../research/xrt/README.md) |

## 2. 按 Week 1 日程快速定位知识点

| 日程 | 主题 | 本目录重点章节 |
|---|---|---|
| Day 1（11.23） | Linux 进程/线程、CMake 骨架 | [Linux 进程与线程](./linux_system_and_sanitizers.md#1-linux-进程与线程模型)、[CMakeLists.txt 逐行拆解](./cmake_toolchain_and_engineering.md#1-cmakeliststxt-逐行深度解析) |
| Day 2（11.24） | Mutex、Condition Variable、有界队列 | [锁与条件变量](./cpp_concurrency_and_sync.md#1-互斥锁与锁粒度设计)、[BoundedQueue 设计](./cpp_concurrency_and_sync.md#4-有界队列与非阻塞背压设计) |
| Day 3（11.25） | Atomic、ThreadPool、TaskState | [std::atomic 与 CAS](./cpp_concurrency_and_sync.md#3-stdatomic-与互斥锁的边界)、[ThreadPool 生命周期](./cpp_concurrency_and_sync.md#5-线程池异常边界与安全关闭)、[TaskState 状态机](./cpp_concurrency_and_sync.md#6-任务状态机与唯一终态) |
| Day 4（11.26） | 异步执行、`IBackend`、CPU VectorAdd | [Strict Aliasing 与 memcpy](./cpp17_language_and_idioms.md#5-严格别名内存对齐与安全拷贝)、[IBackend 与 XRT ishim](./cmake_toolchain_and_engineering.md#5-架构解耦从-xrt-ishim-到-ibackend) |
| Day 5（11.27） | Timeout、异常传播、Shutdown、保活 | [Result 与异常安全](./cpp17_language_and_idioms.md#2-stdoptional-与-resultt-显式错误处理)、[反死锁关闭与早到完成](./cpp_concurrency_and_sync.md#7-早到完成竞态与反死锁关闭) |
| Day 6（11.28） | 数据竞争、死锁、Sanitizer 压测 | [ASan/UBSan/LSan 与 TSan 实战](./linux_system_and_sanitizers.md#4-sanitizer-调试工具链实战)、[CTest 压测组织](./cmake_toolchain_and_engineering.md#3-ctest-测试组织与-junit-归档) |
| Day 7（11.29） | Demo、架构梳理与 Week 2 衔接 | [C++17 头文件隔离](./cmake_toolchain_and_engineering.md#2-头文件可见性隔离与多配置构建)、[Week 2 知识延伸](#3-衔接-week-2m3-runtime--m1-driver的待预习知识点) |

## 3. 衔接 Week 2（M3 Runtime / M1 Driver）的待预习知识点

1. **C++17 侧**：PImpl 惯用法（隐藏内部 `TaskRecord`/`RuntimeScheduler`/`IBackend`）、`std::weak_ptr` 与资源注册表防循环引用、DAG 拓扑/环路检测（`Stream::waitEvent` 防自环与跨 Stream 死锁环）。
2. **Linux 系统侧**：`open()` / `close()` / `dup()` 与文件描述符 `struct file` 引用计数、`unlocked_ioctl` 参数拷贝（`copy_from_user` / `copy_to_user`）、`mmap()` VMA 生命周期、`poll()`/`EPOLLIN` 等待队列与 `O_NONBLOCK` 非阻塞 I/O。
