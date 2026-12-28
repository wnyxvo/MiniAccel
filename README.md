# MiniAccel

面向 **AI 芯片 Runtime 与 Linux 驱动框架**的 C++17 / Linux Kernel 异构计算原型工程。正式规范见 [docs/specs/README.md](docs/specs/README.md)（v1.0.1）。

## 春招面试终版

[面试讲解与短演示](docs/study/week6/final/README.md) · [验收报告](docs/study/week6/final/acceptance.md) · [A3/C 性能对照](docs/study/week6/final/performance.md)

运行版本 `30e2b44` 保留 CPU 扫描实现。候选 C 主组只赢 6/10 对且 32 流单生产者吞吐下降 7.40%，已撤回，未取得稳定提速。ST-005 在 QEMU 真实字符驱动上验证 1、4、16 三档提交背压。终版 19 组矩阵完成 4736 笔，随后单流逐笔等待 DELAY 1800.09 秒完成 76528 笔。下面旧版实验与验收记录按原范围保留。

## Week 6 面试演示

C++17 异步 Runtime 支持两种软件模拟后端。字符设备为应用提供共享映射，内核工作线程只执行 NOP 和 DELAY。没有真实设备、DMA、推理或硬件性能数据。

|能力|CPU|Kernel|
|---|---|---|
|任务|NOP、DELAY、FILL、COPY、VectorAdd|NOP、DELAY，其他计算同步返回 Unsupported|
|调度|线程池|单条 ordered workqueue|
|内存|主机 Buffer|vmalloc_user + MAP_SHARED，应用读写|
|公共语义|同流 FIFO、跨流 Event、TaskToken|相同，缺设备时显式失败|

```bash
cmake -S . -B build/w6-debug -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_VM_TESTS=OFF
cmake --build build/w6-debug --target runtime_vector_add -j4
./build/w6-debug/runtime_vector_add
```

历史 Week 6 候选版 QEMU 实测完成 1000 次 Context 循环和 10000 次 Buffer 映射读写循环。另有 8 流累计 10000 次 NOP 与 10000 次 REAP，独立 30 分钟长测完成 77924 次 DELAY。64 流 CPU NOP 的两个候选分别仅赢 3/5、1/5 轮，均已撤下，未取得稳定提速。[验收和复跑条件](docs/study/week6/acceptance.md) · [架构与关闭时序](docs/study/week6/README.md) · [性能对照](benchmarks/README.md) · [面试讲解](docs/study/week6/interview.md)

**3～5 分钟演示**。预先构建并验证客体环境。先跑上面的 CPU 示例，再用 `bash scripts/run_week6_vm.sh build/w6-vm functional` 展示 4097 字节图案校验、DELAY → Event → NOP 和 Busy → unmap → close。等待压力组时对照性能表，最后确认串口归零和本模式成功标志。没有匹配镜像、模块及 QEMU 时，只现场运行 CPU 部分，客体部分展示本轮已归档记录。不在宿主装卸模块。

## 历史里程碑

Week 5 已接入可选的 Linux Kernel Backend，支持 Context 管理、异步 NOP/DELAY、完成分发和回收。当周 Kernel Buffer 与 mmap 尚未实现。见[学习笔记](docs/study/week5/README.md)、[异步设计](docs/study/week5/async-design.md)和[验收记录](docs/study/week5/async-acceptance.md)。

Week 4 已实现独立驱动的异步 NOP/DELAY、WAIT/QUERY/REAP 和 poll/read。见[分日学习笔记](docs/study/week4/README.md)和[虚拟机验收与重跑步骤](docs/study/week4/acceptance.md)。

Week 3 已实现 Linux 字符设备 `/dev/mini_accel` 的设备查询和 Context 创建、销毁。见[零基础学习笔记](docs/study/week3/README.md)和[QEMU 验收记录](docs/study/week3/acceptance.md)。

项目还包含 Week 1 的 M0 基础设施，以及 Week 2 的 **CPU Runtime 子集**：公开的 `Runtime`、`Device`、`Context`、`Stream`、`Event`、`Buffer` 和 `Task` 已连接 CPU Backend。学习计划将此称为 Week 2 M1，但正式规范将 Runtime 归入 M3；当周完整 Kernel Backend 尚未实现。学习笔记与真实验收记录见 [docs/study/week2](docs/study/week2/README.md)。

## 目录结构

```text
MiniAccel/
├── CMakeLists.txt                     # C++17 构建与 CTest/Sanitizer 配置
├── README.md
├── include/miniaccel/                 # 公共头文件（不暴露内部 Backend / UAPI）
│   ├── status.hpp                     # StatusCode / Status / Result<T>
│   ├── task.hpp                       # TaskState / TaskToken / TaskResult
│   └── runtime.hpp                    # CPU Runtime 公共对象与命令
├── src/
│   ├── core/                          # 有界队列、TaskRecord/TokenAllocator、线程池
│   ├── backends/                      # IBackend 内部抽象与 CpuBackend 实现
│   └── runtime/                       # 调度、完成、对象生命周期
├── uapi/                              # 按 Driver Spec 编写的 C ABI 草案
├── examples/
│   ├── vector_add.cpp                 # Week 1 Backend Demo
│   └── week2/                         # 公共 Runtime Demo、Linux 实验
├── tests/
│   ├── unit/                          # UT-001 ~ UT-005 单元测试
│   └── integration/                   # UT-006 ~ UT-010 CPU Backend 集成与压测
└── docs/
    ├── PROJECT.md                     # Week 1 学习、验收与 Week 2 规划
    ├── ARCHITECTURE.md                # M0 实现架构与 XRT ishim 映射说明
    ├── TEST_REPORT.md                 # Week 1 编译、测试与 Sanitizer 实测报告
    ├── specs/                         # 正式设计规范 v1.0.1
    └── research/                      # Ethos-U / AMD XDNA / XRT 上游源码研究
```

## 快速构建、测试与运行 Demo

```sh
# 1. Debug 构建与全套测试（含 Demo）
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug -j
ctest --test-dir build/debug --output-on-failure
./build/debug/vector_add_demo
./build/debug/runtime_vector_add
./build/debug/linux_process_mmap

# 2. Release 构建与测试
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release
cmake --build build/release -j
ctest --test-dir build/release --output-on-failure

# 3. ASan + UBSan + LSan 检查
cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_SANITIZER=address-undefined
cmake --build build/asan -j
ctest --test-dir build/asan --output-on-failure

# 4. ThreadSanitizer 数据竞争检查
cmake -S . -B build/tsan -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_SANITIZER=thread
cmake --build build/tsan -j
setarch "$(uname -m)" -R ctest --test-dir build/tsan --output-on-failure
```

> 说明：部分容器或较新内核（如 `Linux 7.0.0`）的内存布局与 TSan 默认 ASLR 冲突，需使用 `setarch "$(uname -m)" -R` 运行 TSan；若 LeakSanitizer 在受限容器内被 `ptrace` 策略阻断，需在支持完整 `ptrace` 的环境中重跑 ASan，仅关闭泄漏检测不能证明无内存泄漏。

## M0 架构与实现约定

- **内部 Backend 边界（`IBackend`）**：接口位于 [src/backends/backend.hpp](src/backends/backend.hpp)，借鉴 XRT `ishim`（见 [docs/research/xrt/README.md](docs/research/xrt/README.md)）隔离上层调度与底层执行，并非公开 Runtime API。
- **准入与完成槽位**：`CpuBackend` 提交前验证全部参数、Context 与 Buffer 归属及 Context `max_inflight` 额度，并为每次接受预留有限 Completion 槽位；记录被 `pollCompletions` 消费后归还。任务持有 Buffer 强引用直到完成，不要求调用方在提交后保留句柄。
- **关闭与排空**：`CpuBackend::shutdown()` 拒绝新提交并排空已接受任务，已完成但尚未消费的记录仍可被 `pollCompletions` 读出，排空后 `pollCompletions` 返回 `StatusCode::Closed`。
- **队列与异常边界**：`BoundedQueue<T>::push()` 满时返回 `StatusCode::QueueFull`，`close()` 拒绝新入队并唤醒所有阻塞等待的消费者以排空剩余元素。线程池任务抛异常时使用入队前准备好的 `Status` 调用失败处理器；若失败处理器本身抛异常，Worker 捕获该异常并递增 `failureCallbackErrors()`，继续服务后续任务。`CpuBackend` 失败处理器为 `noexcept`，将预留槽转为 `Failed` 完成记录。不能从 Worker 线程调用同步 `shutdown()`。Debug 构建提供内部单次故障注入（`failNextExecutionForTest`），Release 不提供。
- **能力位图约定**：内部能力位图使用 `Opcode` 数值减 1 作为位索引（`Nop`、`Delay`、`Fill`、`Copy`、`VectorAdd` 对应 bit 0～4），未知值返回 `0`/`false`。该约定仅属内部 Backend 表示，不改变 Driver UAPI。
- **阶段边界（DEC-G0-001）**：M0 的 `TokenAllocator` 和 Backend 测试不能证明 M3 级准入。Week 2 新增的 CPU Runtime 对身份和原子准入提供针对性测试；完整 RT-13 与 G3 仍需双 Backend 和规定的全部场景，见 [Week 2 验收记录](docs/study/week2/acceptance.md)。
