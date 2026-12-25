# Week 5 从控制路径到异步执行

**春招复习从这里开始。** 本周要讲清楚一个问题。应用把命令交给 Runtime 后，即使内核很快完成，为什么结果仍能交到正确的 Task 手里，关闭设备时又怎样确认资源已收回？

当前版本支持 CPU 和可选的 Linux 字符设备。Kernel 开放 NOP、DELAY，Event 依赖由 Runtime 处理。Kernel Buffer、mmap、DMA 和真实硬件不在本周范围。下面的源码导航以 `cdfe838` 为准。

## 三轮复习路线

| 顺序 | 打开笔记与代码 | 合上资料后应该能做到 |
|---|---|---|
| 第一次，先会用 | [第一课，C++ 与控制路径](source-walk.md) · [公开头文件](../../../include/miniaccel/runtime.hpp) | 跑通零驱动示例，区分提交、等待、执行和关闭四种结果，用 GDB 找到提交者和完成者 |
| 第二次，跟踪一次真实请求 | [第二课，线程与驱动推演](concurrency-lab.md) · [公开路径测试](../../../tests/integration/test_runtime_kernel.cpp#L97) | 手算两个 Context、三条流的序号和配额，画出两个早到窗口，解释为什么 read 后还要 REAP |
| 第三次，做模拟面试 | [第三课，12 组追问与排障复盘](interview.md) · [四项受控测试](../../../tests/integration/test_kernel_routing.cpp) | 半分钟介绍项目，两分钟画调用链，一分钟复盘一次关闭失败，并说清证据边界 |

如果只剩一晚，先跑第一课的 NOP，亲手画第二课的计数表与双锁时序，再让同学按第三课提问。遇到陌生词，先按下表找它在本项目中的具体位置。

| 读到的词 | 先这样理解 | 打开哪里验证 |
|---|---|---|
| Runtime 和 Backend | 前者给应用统一接口，后者负责与某种执行环境交互 | [IBackend](../../../src/backends/backend.hpp) |
| Context 和 Stream | 前者管理一组资源与配额，后者规定这组资源中一条命令队列的顺序 | [ContextState 与 StreamState](../../../src/runtime/runtime.cpp#L39) |
| Task 和 Job | 应用用 Task 查询结果，驱动用 Job 管理收到的工作。Event 标记不会创建 Job | [TaskRecord](../../../src/core/task_state.cpp) · [ma_job](../../../driver/mini_accel_job.c#L11) |
| UAPI 和 ioctl | UAPI 规定跨用户态与内核的命令及字节布局，ioctl 是传递这些请求的系统调用 | [协议头](../../../uapi/miniaccel_uapi.h) · [私有适配层](../../../src/backends/kernel/kernel_driver_backend.cpp) |
| 背压 | 下游容量不足时，限制上游继续投入工作。先判断任务有没有被接受 | [Pressure](../../../tests/integration/test_kernel_routing.cpp#L221) |
| 完成与回收 | 任务有最终结果和释放查询记录发生在不同时间 | [ReapFailure](../../../tests/integration/test_kernel_routing.cpp#L242) |

## 怎样核实自己的说法

- 问“系统应该保证什么”，查 [Runtime §3～7](../../specs/RUNTIME_SPEC.md)、[Driver §3～8](../../specs/DRIVER_SPEC.md)、[Scheduler §3～9](../../specs/SCHEDULER_SPEC.md)。
- 问“这一版如何实现”，查[异步设计与错误恢复](async-design.md)，再点到具体函数。
- 问“凭什么说测试通过”，查[验收报告和原始日志](async-acceptance.md)，结合[正式测试矩阵](../../specs/TEST_AND_BENCHMARK.md)区分已覆盖子场景与完整阶段验收。

以下保留控制阶段的历史基线。当时尚未接入异步任务，文中的临时限制、注册数量和测试结果只描述那个阶段。

## 第一阶段公开控制路径验收

规划基线 `3b21cb7`，实际起点 `4f14096bfefc0d74c7d5354e6e748d59c3e5ac5e`。起点工作区干净。新增的一个本地提交涉及九个文件，保留其公共头、CPU 和 Runtime 改动。按 M3 对接 M2 控制子集，未改变正式规范和 UAPI。

## 基线表

| 阶段 | Debug 配置、构建、CTest 退出码 | 通过数 | 独立检查 |
|---|---|---|---|
| 未改代码 | 0 / 0 / 0 | 19/19 | 主机没有 /dev/mini_accel |
| 1 拆分契约 | 0 / 0 / 0 | 20/20 | absent 和 CPU VectorAdd 各 0。接入前 VM present 退出 1，符合预期缺口 |
| 2 Device 注入 | 0 / 0 / 0 | 20/20 | absent、VectorAdd、basic、lifetime 均退出 0。覆盖重复初始化、跨代 ID 不复用和 Busy 重试 |
| 3 fd 和 QUERY | 0 / 0 / 0 | 21/21 | absent、VectorAdd、后端单测、VM 原生控制脚本均退出 0 |
| 4 Context | 0 / 0 / 0 | 21/21 | 同上，另在 VM 运行后端 native，验证两次独立打开和实际创建销毁 |
| 5 公开控制 | 0 / 0 / 0 | 21/21 | absent、VectorAdd、basic、lifetime、单测均退出 0，VM control 退出 0 |

通用 Fixture 始终验证 CPU。期望直接从参数 absent 或 present 传入。接入前使用 Week 3 脚本的临时副本，在客体原生控制测试成功后调用 `/bin/test_runtime present`。首次失败是 `test_runtime.cpp:84` 的双设备数量断言，完整保留在 `step1/present-gap.log`，未纳入主机通过数。

## 设备发布和关闭

[Runtime 内部实现](../../../src/runtime/runtime.cpp)中，DeviceState 接收 IBackend、设备种类和名称。每台设备拥有自己的 scheduler、dispatcher 和 routing_mutex。启动时从后端取得能力快照，此后枚举和 Device::info 读取同一份数据。CPU 专用调试钩子先 dynamic_pointer_cast，遇到其他后端不会调用 CPU 方法。

- initialize 与 shutdown 使用生命周期互斥量尝试进入，冲突返回 Busy。Runtime 注册表锁只用于发布或访问设备列表及 closing 标记。启动时先把新设备放在局部列表，全部准备好才交换到注册表，枚举不会读到半套设备。启动第二条线程失败时 stop 会通知并 join 第一条线程，未发布对象析构负责停止后端。
- 不持注册表锁调用后端或等待线程。每台设备按 routing_mutex → Device 主锁的顺序保护任务路由。Context 创建在设备锁内计入 opening_contexts，再解锁调用后端。登记时持 Device 锁再取共享 ID 锁，ID 分配器不会反向取 Device 锁。所有设备和重新 initialize 的代际共用一个 Runtime 级分配器，0 为耗尽哨兵。允许创建失败留下 Context ID 空洞，不允许复用。任务 sequence 有单独的连续性要求。
- 创建完成前如果设备已拒绝新 Context，或本地对象构建失败，撤销已取得的后端 Context 后再归还 opening_contexts。shutdown 先禁用所有设备的新建入口，再等在途创建，收集所有 Context 的强引用并逐个关闭，最后统一停止各设备。已映射 Buffer 导致 Busy 时保留 closing 和后端，允许 unmap 后重试。旧设备对象仍关闭。

## Linux 控制后端

[KernelDriverBackend](../../../src/backends/kernel/kernel_driver_backend.cpp) 使用 O_RDWR、O_CLOEXEC、O_NONBLOCK 打开设备。局部 File 对象先持有候选 fd，只有 QUERY 和校验全部成功才交换给成员。失败时局部对象自动关闭 fd，重复 shutdown 不会二次关闭。重新打开时等待者通过代际变化识别上一次关闭。条件变量让当前的 pollCompletions 等待超时或关闭，既不制造记录，也没有第二条设备读取线程。

[驱动的查询与创建代码](../../../driver/mini_accel_main.c)要求保留字段为零。本版本只接受 ABI 1、非零 Context 容量、1 至 16 的 inflight 以及能容纳该 inflight 且不超过 256 的设备深度。要求设备具备 NOP 和 DELAY，逐位转换并忽略未知位。缺必需位拒绝初始化。DeviceInfo 反映硬件接口报告的模拟指令集，当前适配器尚不能下发。Linux 驱动缺失时 CPU 仍可用，指定 Kernel 会返回探测错误，不会切换到 CPU。

[受控测试](../../../tests/unit/test_kernel_backend.cpp)用真实 /dev/null 文件与可替换的查询、创建、销毁响应分离系统资源和协议测试。检查无节点、真实 ENOTTY、错误版本、无效限额、未知位、重复失败前后 /proc/self/fd 数量、析构、重复 shutdown、无假完成。实际使用真实 ioctl 的只有后端实现和原生测试。

| 错误来源 | 处理 |
|---|---|
| open 的 ENOENT、ENODEV、ENXIO、EBADF、ESHUTDOWN | BackendUnavailable，保留操作和 errno |
| 已打开后销毁收到 ENOENT | InvalidHandle |
| EINVAL、EBUSY、ENOMEM、EOPNOTSUPP | InvalidArgument、Busy、OutOfMemory、Unsupported |
| 其他系统调用错误，包括本阶段 Context 资源耗尽 ENOSPC | IoError，保留 errno，不按任务队列背压重投 |

创建时同时检查 Runtime pending 非零和驱动 inflight 上限。先预留本地表项再调用 CREATE，写回失败撤掉占位，拒绝零号和重复号。销毁前按完整的 64 位后端句柄查本 Client 的 32 位值，避免截断误删。DESTROY 失败保留登记，Busy 可重试，成功才擦除。未释放的 Context 最终由关闭 fd 触发驱动 release 兜底。模拟 EBUSY 用于覆盖后端错误映射，本阶段未通过 Runtime 制造在途 Kernel Job。

## 复验命令

以下命令在仓库根目录执行。每步重新配置 Debug、构建、运行全部默认 CTest。Linux 主机默认显式期望 absent。已加载模块的独立客体才用 `MINIACCEL_VM_TESTS=ON` 注册 present。脚本复用 [Week 3 的镜像准备和启动方式](../week3/acceptance.md)，本次沿用同版已构建的两个 .ko 和只读来源的镜像副本。若从新工作区开始，先按该文档构建模块并准备匹配的 KERNEL 文件。

```bash
cmake -S . -B build/week5 -DCMAKE_BUILD_TYPE=Debug
cmake --build build/week5 -j 4
ctest --test-dir build/week5 --output-on-failure -j 3
build/week5/test_runtime absent
build/week5/runtime_vector_add
build/week5/test_runtime basic
build/week5/test_runtime lifetime
build/week5/test_kernel_backend
scripts/run_week5_vm.sh build/week5 control
```

[启动脚本](../../../scripts/run_week5_vm.sh)检查可执行文件，打包到 initrd。在 QEMU 快照内，先装载模块，再依次执行原生控制、后端单测、真实后端 native、Runtime present、[公开 API control](../../../tests/integration/test_runtime_kernel.cpp)，卸载并检查 dmesg，最终要求整行 `WEEK5 CONTROL PASS`。CPU 和 Kernel 交错创建的 Context ID 依次为 1、2、3、4。CPU 映射阻止首次 shutdown 后仍检查另一个设备已拒绝新资源。unmap 后重试及重开均成功。Kernel 命令和事件标记在登记任务前同步返回 Unsupported。CPU 提交仍能成功。

```bash
cmake -S . -B build/week5-vm -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_VM_TESTS=ON -DMINIACCEL_SANITIZER=address-undefined
cmake --build build/week5-vm -j 4 --target test_kernel_control test_runtime test_kernel_backend test_runtime_kernel test_kernel_async
ctest --test-dir build/week5-vm -N -L kernel
scripts/run_week5_vm.sh build/week5-vm control
```

`ctest -N` 仅核对五项 kernel 标签注册，不表示五项均执行。精简客体直接调用二进制。两个脚本负例均退出 1。先在 build/week5-negative 只链接 test_kernel_control、test_kernel_backend、test_runtime，运行 `scripts/run_week5_vm.sh build/week5-negative control`，发现缺少 test_runtime_kernel。再将该名字链接到 /usr/bin/false，重跑同一命令，客体在 present 成功后失败，未出现专用 PASS。


## 证据、范围和剩余风险

- 本地原始日志目录为 `results/2026-12-25/4f14096bfefc0d74c7d5354e6e748d59c3e5ac5e/week5/`，包含 baseline、step1 至 step5。每步 commands.tsv 依次记录日志名、退出码、完整命令。各步 source.patch 相对于起始 HEAD 累计，包含新增文件。step1 和 step4 还留有当时使用的临时 VM 脚本。结果目录被 Git 忽略，关键输出另附在此。
- [逐步命令和退出码](evidence/commands.tsv) · [首次 present 缺口](evidence/present-gap.log) · [原生对照](evidence/native.log) · [最终主机 21/21](evidence/final-ctest.log) · [普通 VM](evidence/vm-final.log) · [ASan/UBSan VM](evidence/vm-asan.log)。两轮最终控制脚本均退出 0，均出现专用 PASS，卸载时 active、canceled、live_contexts 都为 0。
- 额外运行 `build/week5-vm/test_kernel_backend` 时，宿主的 [LeakSanitizer](evidence/asan-unit.log) 报 ptrace 环境错误，退出 1。沙箱外重跑自动审批因额度耗尽未执行。已在隔离客体执行同一检测版单测并通过，保留宿主原错误。只有原生 strace smoke 按原脚本关闭泄漏检测，新增各项保留默认检测。
- 直接覆盖测试规范 RT-01 和 RT-02 控制部分、RT-04 CPU、RT-12 拒绝路径、RT-13 身份部分，以及 KT-001/002/006/007/010 控制子集。依据 Architecture 第3～8、Runtime 第1～5/7/9/10、Driver 第3～5/7～9、Scheduler 第2/5～8、Test 第3～6。正式 G2、G3 均不在本轮验收范围。
- **NOT_RUN** 本轮未跑 TSan、内核检测器、非 Linux 和 32 位构建、线程启动失败及内存耗尽的真实故障注入。未验证 Kernel 异步任务、Buffer/mmap 或硬件功能。下一步应先按[异步设计](async-design.md)解决终态确认和 REAP 的内部接口与四组可控试验，再开放 Kernel 提交。
