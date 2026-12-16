# Linux 系统机制、POSIX 接口与 Sanitizer 实战（Week 1 / M0）

本文梳理 MiniAccel Week 1 涉及的 Linux 进程/线程底层概念、POSIX 对齐内存分配、Sanitizer 运行时检测机制及 GDB 多线程调试方法。

---

## 1. Linux 进程与线程模型

### 1.1 Linux 内核视角：轻量级进程（`task_struct`）与 `clone()`
在 Linux 内核中，进程与线程统一以 `struct task_struct` 表示，线程通过 `clone()` 系统调用并携带一组共享标志创建（例如 `CLONE_VM | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_FS`）：

| 资源项 | 独立进程（`fork`） | 同进程多线程（`std::thread` / NPTL `pthread`） | 对 MiniAccel 的影响 |
|---|---|---|---|
| 虚拟地址空间（`mm_struct`） | 独立（写时复制 COW） | **共享**（代码段、堆、全局/静态变量） | 生产者与 Worker 可直接通过 `shared_ptr<Buffer>` 共享数据，也必须同步避免 Data Race |
| 文件描述符表（`files_struct`） | 独立副本 | **共享**（打开的 fd 全线程可见） | 后续 M1/M2 中多进程各自 `open("/dev/mini_accel")` 创建独立 `Client`，同进程多线程共享同一 `Client` |
| 栈（Stack）与寄存器上下文 | 独立 | **各自独立** | 局部变量线程私有；Worker 闭包不可悬空引用已析构调用栈上的局部变量 |
| 线程局部存储（TLS） | 独立 | **各自独立** | `errno`（实为宏展开的 TLS 变量）在每个线程独立，互不干扰 |

### 1.2 `std::thread` 与 `-lpthread` / `Threads::Threads`
在 Linux GCC/libstdc++ 下，`std::thread`、`std::mutex`、`std::condition_variable` 底层调用 NPTL（Native POSIX Thread Library）。
- 硬件并发度查询：`ThreadPool::default_workers()` 使用 `std::thread::hardware_concurrency()`（Linux 下通常读取 sysfs/sched_getaffinity 信息）；因为标准允许其返回 `0`（未知），代码强制兜底 `std::max(1u, std::min(4u, ...))`。
- 线程创建失败处理：`std::thread` 构造底层 `pthread_create` 失败时抛出 `std::system_error`（[cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp) 第 38 行将其捕获并映射为 `StatusCode::BackendUnavailable`）。

---

## 2. 为什么 Runtime 必须采用异步线程模型

Week 1 Day 1 核心问题：为什么不在 `submit()` 中同步直接算完？
1. **不阻塞调用线程**：应用（Host CPU）可以持续提交多个任务或处理其他业务/I/O，通过 `TaskToken` / `TaskRecord` 在需要结果时再 `wait()` 或 `query()`。
2. **模拟真实异构硬件流水线**：真实 NPU/GPU 通过命令队列 + 驱动/硬件异步执行 + 中断/轮询上报完成；`submit()` 成功只表示任务通过校验并入队（Accepted），而非执行完成（Completed）。
3. **支持超时、背压与多流并行**：为后续 Week 2 的多 `Stream` 并发提交、`Event` 跨流依赖与有界 `max_inflight` 调度建立基础设施。

---

## 3. POSIX 对齐内存分配（`posix_memalign`）

在 [cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp) 第 89～101 行，CPU Buffer 分配采用 POSIX 接口 `posix_memalign`：

```cpp
if (!size || alignment < sizeof(void*) || (alignment & (alignment - 1)))
  return Status{StatusCode::InvalidArgument, "invalid size or alignment"};
void* data = nullptr;
if (posix_memalign(&data, alignment, size) != 0)
  return Status{StatusCode::OutOfMemory, "buffer allocation failed"};
```

### 必须掌握的四个细节
1. **对齐参数前置约束**：POSIX 规定 `posix_memalign` 的 `alignment` 必须是 **`sizeof(void*)` 的倍数** 且是 **2 的幂**。
   - 判断 2 的幂位运算技巧：`(alignment & (alignment - 1)) == 0`（对非零整数，二进制中仅有一个 `1`）。
   - 相比 C++17 `std::aligned_alloc(alignment, size)`，标准 C++17 要求 `size` 必须是 `alignment` 的整数倍，而 `posix_memalign` 允许任意 `size >= 1`（例如 `size = 64` 甚至 `size = 1` 配合 `alignment = 64`），更符合驱动 Buffer 接口习惯。
2. **返回值语义**：`posix_memalign` 成功返回 `0`，失败直接返回错误码（如 `EINVAL` / `ENOMEM`），**不一定设置 `errno`**。
3. **配对释放**：`posix_memalign` 分配的指针必须使用 `std::free(data)` 释放（绝不可用 `delete` / `delete[]`）。
4. **默认 64 字节对齐的意义**：64 字节是现代 x86_64 CPU 的典型 Cache Line 大小（同时覆盖 AVX2/AVX-512 向量对齐要求），避免伪共享（False Sharing）并为后续内存池分桶和内核页对齐做好准备。

---

## 4. Sanitizer 调试工具链实战

MiniAccel 在 [CMakeLists.txt](../../../CMakeLists.txt) 中集成了两大彼此互斥的动态分析构建配置。

### 4.1 ASan + UBSan + LSan（`-fsanitize=address,undefined`）

| 检测器 | 捕获的典型缺陷 | MiniAccel 实际覆盖场景 |
|---|---|---|
| **AddressSanitizer (ASan)** | 堆/栈缓冲区越界读写、Use-After-Free（释放后使用）、Double Free | `Fill`/`Copy`/`VectorAdd` 越界校验、`releaseBuffer` 后 Worker 异步保活（`UT-010`）、`std::memmove` 重叠复制 |
| **UndefinedBehaviorSanitizer (UBSan)** | 有符号整数溢出、空指针解引用、未对齐访存、移位位数越界（`>= 64`）、枚举/布尔非法值 | `opcodeCapabilityBit(static_cast<Opcode>(999))` 防移位 UB、`std::memcpy` 防 `float*` 未对齐读写、`offset <= size && bytes <= size - off` |
| **LeakSanitizer (LSan)** | 程序退出前不可达的堆内存泄漏（含 `malloc`/`posix_memalign`/`new`） | 验证 `CpuBackend::Buffer`、`TaskRecord`、`ThreadPool` 在正常及异常/关闭路径下均无泄漏 |

**重要工程注意**：
- 必须加 `-fno-omit-frame-pointer` 以获得完整可读的调用栈。
- 在部分受限 Docker/沙箱容器中，LSan 启动时可能因缺少 `ptrace` 权限而直接报错失败（见 [docs/reviews/m0-pr1-round1/README.md](../../reviews/m0-pr1-round1/README.md) 记录）；遇到该限制时**不能靠关闭 `detect_leaks=0` 宣称“无泄漏”**，必须在允许 LSan 的正常环境下运行完整检测。

### 4.2 ThreadSanitizer（`-fsanitize=thread`）

1. **为什么不能与 ASan 同时启用**：ASan 与 TSan 各自重写了虚地址空间映射布局与内存访问插桩运行时，链接器层面互斥，因此本工程使用独立的 `build/asan` 与 `build/tsan` 目录分别验证。
2. **TSan 检测原理与局限**：
   - TSan 基于动态 **Happens-Before** 关系（监控 `pthread_mutex`、`pthread_cond`、`std::atomic` 等同步原语）与影子内存（Shadow Memory）记录每次读写线程号、锁集合与时钟向量，从而精确定位“多线程无同步并发读写同一地址且至少一方为写”的数据竞争（Data Race）。
   - **局限性**（Week 1 Day 6 自测核心）：TSan **只检测实际运行过程中走到的线程交织路径**，无法代替状态机逻辑完备性测试，也不自动证明没有逻辑错误、业务级饿死或未触发到的死锁路径。
3. **Linux 高熵 ASLR 兼容性问题与 `setarch x86_64 -R`**：
   - 在本机 `Linux 7.0.0-43-generic` 环境下直接运行 `./build/tsan/...` 会触发 `FATAL: ThreadSanitizer: unexpected memory mapping` 并以退出码 `66` 终止（见 [tsan-default.log](../../reviews/m0-pr1-round1/tsan-default.log)）。
   - **原因**：较新 Linux 内核提高了地址空间随机化（ASLR）熵位/栈与 PIE 映射范围，超出了 GCC 13 配套 TSan 运行时预设的固定影子内存地址段。
   - **解决方案**：使用 `setarch x86_64 -R <cmd>`（底层设置进程 personality 标志 `ADDR_NO_RANDOMIZE`）临时关闭当前子进程树的 ASLR，使虚拟地址布局落回 TSan 兼容区间，从而完成完整 TSan 验证。

---

## 5. GDB 多线程与死锁排查常用命令

使用 `build/debug`（含完整调试符号 `-g`）配合 GDB 排查并发卡死或崩溃时的核心命令：

```sh
gdb ./build/debug/test_cpu_backend
(gdb) set args 010          # 设置命令行参数（如 UT-010）
(gdb) run                   # 运行程序
# 若发生挂起（疑似死锁），按 Ctrl+C 中断，然后：
(gdb) info threads          # 查看所有活跃线程 ID 与当前阻塞位置
(gdb) thread apply all bt   # 打印全部线程完整调用栈，定位哪两把锁互相等待
(gdb) thread 2              # 切换到 2 号线程
(gdb) frame 3               # 切换到指定栈帧查看局部变量
(gdb) p *this               # 打印当前对象成员变量
```
