# Week 5 异步路径验收

本轮在 HEAD `4f14096bfefc0d74c7d5354e6e748d59c3e5ac5e` 之上的未提交控制路径继续开发。驱动沿用 Week 4 的 Linux 字符设备，仅用有序工作线程模拟 NOP、DELAY。验证范围是 M3 Runtime 连接 M2 的任务子集。公开 API、UAPI v1、驱动和正式规范均未改动。

## 验证了哪条链路

```text
应用的 Stream::submit
  → Runtime 先登记 TaskRecord，调度器选中就绪任务
  → KernelDriverBackend::submit → ioctl(SUBMIT_TASK)
  → 驱动排队 → worker 执行 → 写入 Client 完成队列
  → 唯一 dispatcher 从 poll 醒来，按 read 返回的记录数解析
  → 匹配 BackendTaskId 与 Stream 队首，发布 Task 最终状态
  → acknowledgeCompletion → ioctl(REAP_TASK)
  → Context 等待确认结束后才销毁
```

[设备与任务的身份、锁、生命周期详解](async-design.md) · [后端实现](../../../src/backends/kernel/kernel_driver_backend.cpp) · [分发与关闭](../../../src/runtime/runtime.cpp) · [公开路径测试](../../../tests/integration/test_runtime_kernel.cpp) · [可控测试](../../../tests/integration/test_kernel_routing.cpp)

| 检查范围 | 验收方法 | 已观察结果 |
|---|---|---|
| RT-01/02、KT-001/002 | 主机 absent，客体 present，原生 ioctl 和公开控制回归 | 设备能力、Context 创建销毁、Busy 重试均通过 |
| RT-03、RT-12 | 显式打开 Kernel，提交 200 ms DELAY 和另一 Context 的 NOP；拒绝非法参数及 CPU 专属计算 | 首次 1 ms 等待超时，原任务后来成功，两个 Context 首项序号均为 1 |
| RT-07 | 同 Context 的两条 Stream 经 Event 标记和等待屏障关联 | 后续 NOP 成功，标记和屏障均未产生多余的内核确认 |
| RT-10 | 真驱动下 8 条 Stream 轮流提交，每批 100 个，共 100 批 | 10000 个连续 Token，逐条校验终态与身份，关闭后统计恰好 10000 次成功确认 |
| 关闭与取消 | 等 DELAY 进入 Submitted，再向同一 Stream 投递 NOP，立即 shutdown | 已提交 DELAY 正常结束，后继在 Runtime 取消，仅一次驱动确认 |
| RT-04 CPU 回归 | 主机 CTest 及独立 VectorAdd | 1024 个元素计算通过 |

`active=0 canceled=0` 反映驱动已排空。上表有一个 Runtime 取消的 NOP，它从未送入驱动，因此驱动取消数仍为 0。普通客体的内核日志显示提交者来自 test_runtime_ke，执行者来自 kworker。串口开头的 strace 来自原生控制测试，异步链路由公开测试、内核日志、确认返回值和计数共同验证。

## 四项可控试验

| 用例 | 控制点 | 实际检查 |
|---|---|---|
| routing_early | 驱动记录已读，Backend 尚未发布；Backend 已解析，Runtime 尚未登记 | 只确认一次，额外的陌生记录触发故障 |
| routing_reverse | 两个 Context 的驱动序号都是 1，强制 B 先于 A 完成 | Backend ID 不同，B 返回时 A 未完成，时间戳各归其主 |
| routing_pressure | 模拟两次 EAGAIN，第三次暂停。pending 限额为 1 | 原 Token 保持，后端序号未消耗，额外提交被拒绝，下一次成功序号连续 |
| routing_reap | 暂停在 REAP 入口，依次测试 EBUSY、持续 EIO 和未知 ENOENT | 入口前已可查询终态，EBUSY 后先 QUERY，持续错误交给关闭方，恢复后安全销毁 |

后端替身只控制驱动边界，运行真实 Runtime、注册表、轮询和确认逻辑。B 先完成和注入 errno 属于可控测试，真实驱动有序执行。不能把故障注入说成物理设备发生故障。背压覆盖 SCH-08 与 RT-13 的相应子场景，不据此认定整个 G3 通过。

## 从仓库根目录复现

依赖、镜像和两个模块的准备见 [Week 3 环境](../week3/acceptance.md)。本次沿用现有同版模块和镜像。仅在 QEMU 隔离客体内装卸，宿主不需要加载驱动。使用 Debug 构建才能生成注入测试和确认计数。脚本会拒绝缺少可执行文件的构建目录。两轮共享 initrd 和串口临时文件，应依次运行。

```bash
cmake -S . -B build/week5 -DCMAKE_BUILD_TYPE=Debug
cmake --build build/week5 -j 4
ctest --test-dir build/week5 --output-on-failure -j 3
ctest --test-dir build/week5 -R '^routing_' --repeat until-fail:50 --output-on-failure
scripts/run_week5_vm.sh build/week5 async
```

```bash
cmake -S . -B build/week5-vm -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_VM_TESTS=ON -DMINIACCEL_SANITIZER=address-undefined
cmake --build build/week5-vm -j 3 --target test_kernel_control test_kernel_backend test_runtime test_runtime_kernel test_kernel_routing test_kernel_async
ctest --test-dir build/week5-vm -N -L kernel
scripts/run_week5_vm.sh build/week5-vm async
```

`-N` 只列出注册的 6 个 kernel 标签测试。精简客体按脚本执行控制回归、四个 routing 场景和公开异步测试，不在宿主运行这些内核用例。宿主脚本必须匹配独立一行 `WEEK5 ASYNC PASS`。只有控制标记时不能判定异步通过。

## 实测记录与边界

以本机 UTC 采集日期 2026-12-25 归档，原始文件在 `results/2026-12-25/4f14096bfefc0d74c7d5354e6e748d59c3e5ac5e/week5-async/`。测试基于工作区文件，HEAD 只是起点。绝对构建路径在文档副本中以 `<repo>` 代替。仅做功能试验，不提供物理硬件指标。

| 命令或入口 | 退出码 | 输出 |
|---|---:|---|
| Debug 配置和构建 | 0 | [命令清单](evidence/async/commands.tsv) |
| 主机 CTest | 0 | [25/25](evidence/async/debug-ctest.log)，含四项可控用例 |
| 四项单独运行、各重复 50 次 | 0 | [4/4 详细输出](evidence/async/routing.log)，重复测试共 200 次通过，原始记录 stress.log |
| absent、CPU VectorAdd、指定文件 clang-format、脚本语法及 git diff --check | 0 | 逐条命令和退出码见清单 |
| Debug QEMU | 0 | [串口和 dmesg](evidence/async/vm-debug.log) · [环境](evidence/async/environment.json) |
| ASan/UBSan 配置、构建与 QEMU | 0 | [串口和 dmesg](evidence/async/vm-asan.log) · [环境](evidence/async/environment-asan.json) |

两轮最终客体分别执行四项可控测试与真实驱动调用，均出现 `PASS 10000 REAP acknowledgments`、`WEEK5 ASYNC PASS`。卸载时 active、canceled、live_contexts 均是 0，脚本检查了设备节点、模块、设备类和新增的内核日志。检测版覆盖 C++ 进程；原有受 strace 跟踪的控制 smoke 关闭泄漏检测，异步用例未设置该例外。

相对上一步保留的工作区快照，涉及 CMake、私有后端与 Runtime、测试和脚本共 12 个非文档文件。增加结果确认与唤醒入口；控制期临时拒绝 NOP、DELAY 和 Event 的测试改为正向验证，同时保留 CPU 专属命令拒绝和非法 NOP、越界 DELAY 检查。fd 数量断言包含新增的 eventfd。控制阶段原始日志未替换。

**NOT_RUN** 本轮未跑 TSan、内核 KASAN/KCSAN、非 Linux 和 32 位构建，未完整重跑 Week 4 的 100 次装卸或原生压力矩阵。真实驱动只模拟 NOP 和 DELAY，未在内核制造持续 EIO、丢失设备或反序完成。Backend 使用至多 1024 项的线性表，未测吞吐极限。受控试验覆盖指定交错，不能推断不存在其他竞态。Kernel Buffer、mmap、DMA 和完整 G2/G3 验收均不在本轮范围。

## 提交前复核

按仓库的 Google C++17 格式配置复核全部 9 个改动的 C++ 文件，保持已有公开 API 和 IBackend 覆写方法的命名。首次检查因 Runtime 的一处中文行尾注释换行退出 1，保留[原始诊断](evidence/review/format.log)。精简注释后全量格式检查退出 0。三个脚本的语法检查通过。暂存检查另发现 Week 5 首页末尾多一行空白，已删除。

本次补上了应用放弃 Context 后的关闭检查。过去在 REAP 持续失败时，如果所有上层对象都已析构，Runtime 的弱引用列表可能为空。现在关闭前还会核对后端句柄表。扩展后的 routing_reap 验证故障期间 shutdown 返回 IoError，未销毁上下文。恢复后重试成功，只提交一次、只销毁一次。详见[关闭与资源寿命](async-design.md)。

[复核命令和退出码](evidence/review/commands.tsv)对应本机原始目录 `results/2026-12-25/4f14096bfefc0d74c7d5354e6e748d59c3e5ac5e/week5-review/`。下表各项最终退出码均为 0，前文的 NOT_RUN 仅针对异步开发阶段。

| 构建或场景 | 最终结果 |
|---|---|
| [Debug 主机](evidence/review/ctest-final.log) | 25/25，另跑 absent、1024 元素 VectorAdd，四项 routing 各重复 50 次共 200/200 |
| [Release 主机](evidence/review/release-test.log) | 3/3，覆盖 absent、basic 和 kernel_backend_unit |
| [ASan/UBSan 主机](evidence/review/asan-host.log) | 5/5，沙箱外运行后端单测及四项受控测试，未复现早期 ptrace 环境错误 |
| [TSan 主机](evidence/review/tsan.log) | 13/13，覆盖 Runtime、VectorAdd、后端单测和四项受控测试。沿用 Week 2 的 setarch x86_64 -R，仅本次测试进程及其子进程关闭地址随机化 |
| [Debug 客体](evidence/review/vm-final.log)及 [ASan/UBSan 客体](evidence/review/asan-vm.log) | 两轮均通过控制和异步验收。各完成 10000 个 NOP、10000 次 REAP，卸载时 active、canceled 和 live_contexts 均为 0 |

复核仅在隔离客体内装卸驱动。仍未运行内核 KASAN/KCSAN、非 Linux、32 位和完整 Week 4 压力矩阵。以上数据不代表完整 G2 或 G3 验收。
