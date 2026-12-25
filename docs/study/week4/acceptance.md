# Day 7 Week 4 验收与下一阶段接口

2026-12-25，代码 [54c91b9 对应的驱动入口](../../../driver/mini_accel_main.c)。**学习计划 P0 八项、P1 五项均有实测或文档证据**。本次目标为独立驱动异步闭环。学习计划称为 M3，仓库正式分期归入 M2 的 D3/D4 和部分 D5。P2 的 Buffer/mmap、DMA、抢占及 Runtime Kernel Backend 没有实现，不代表正式 G2 或 G3 通过。

依据 [Driver Spec `3～5、7～11](../../specs/DRIVER_SPEC.md)、[Scheduler Spec `6～8](../../specs/SCHEDULER_SPEC.md)、[测试规范 `3、5、7](../../specs/TEST_AND_BENCHMARK.md)。共用 v1 结构、命令号和状态值，未改正式规范或公开 Runtime API。

## 1. 可核对的结果

| 计划 | 做了什么 | 证据与用例 |
|---|---|---|
| P0 构建、加载、卸载 | 干净 Kbuild，检查设备节点，主流程卸载后额外装卸 100 次 | [编译日志](evidence/module.log)、KT-001/016 |
| P0 提交 | 同一 Context 的 DELAY 和 NOP 分到 1、2，拒绝后下次成功为 3 | Demo、KT-008/013 |
| P0 后台执行 | 普通版首次提交来自 PID 103，执行来自 kworker PID 12 | [普通版 dmesg 摘录](evidence/vm.log) |
| P0 状态 | 观察到 QUEUED、RUNNING、COMPLETED，关闭产生 15 个 CANCELED | Demo、CloseRunning、KT-008/014 |
| P0 等待 | 有限等待、无限等待、零超时重查，核对终态与 result_errno | KT-008 |
| P0 就绪 | 无记录不可读，重复 poll 仍可读，读取后恢复空。写入坏地址失败后保留记录 | KT-009 |
| P0 寿命 | 运行中 REAP 和 DESTROY 返回 EBUSY，销毁后仍能读取旧记录，最终无在途任务或 Context | KT-011/014 |
| P0 复现 | 独立 demo、完整测试、两份串口和环境记录 | [C++ 程序](../../../tests/integration/test_kernel_async.cpp)、[启动脚本](../../../scripts/run_week4_vm.sh) |
| P1 并发 | 4 × 250 次提交，按序检查 1025 条记录并穿过环形边界，跨 Client 验证设备上限 256 | KT-013/015 |
| P1 超时与恢复 | 0 ms 得 EAGAIN、10 ms 得 ETIMEDOUT，之后成功。信号打断 read、poll 和 WAIT 后重试成功 | KT-008、ST-009 |
| P1 非法参数 | 无效序号、跨 Context、跨进程、保留位、错误地址、写回失败、超界延迟与未知操作码 | KT-006/010，KT-017 定向输入子集 |
| P1 关闭 | 在首项 RUNNING 且末项 QUEUED 时关闭，active=0、canceled=15、live_contexts=0 | KT-014 |
| P1 所有权 | 逐项说明锁序、引用、摘除和取消 | [状态保护](03-state.md)、[关闭流程](06-close.md) |

[普通版环境](evidence/environment.json) · [检测版环境](evidence/environment-asan.json) · [ASan/UBSan 串口](evidence/vm-asan.log) · [独立导出代码的 CTest](evidence/ctest.log)。两台一次性客体每台运行一轮功能测试、100 次附加装卸。无性能采样。日志只保留相关 dmesg 行，用户地址和构建根目录已替换。串口中 strace 的三个命令来自 Week 3 回归。异步部分以应用断言和内核日志验证。输出中 `delay=1 nop=2` 是两个任务的编号，模拟延迟为 500 毫秒。

## 2. 从仓库根目录重跑

主机为 Ubuntu x86_64。依赖和同版可读内核镜像的准备见 [Week 3 VM 环境](../week3/acceptance.md)。本机镜像在 `build/week3-vm/vmlinuz`，与构建树版本均为 7.0.0-44-generic。也可设置环境变量 KERNEL 指向同版镜像。QEMU 使用 TCG、两个虚拟 CPU、768 MiB、快照模式、内存根文件系统，无硬盘和网卡。宿主只编译和启动 VM，所有加载卸载均在客体执行。

```bash
cmake -S . -B build/week4 -DCMAKE_BUILD_TYPE=Debug
cmake --build build/week4 -j 4
ctest --test-dir build/week4 --output-on-failure
clang-format -style=Google --dry-run --Werror tests/integration/test_kernel_async.cpp
make -C /lib/modules/$(uname -r)/build M="$PWD/examples/week2/hello_module" modules
make -C /lib/modules/$(uname -r)/build M="$PWD/driver" clean
make -C /lib/modules/$(uname -r)/build M="$PWD/driver" W=1 modules
bash scripts/run_week4_vm.sh
cp build/week3-vm/serial.log build/week4/vm.log
```

Hello 模块用于兼容上周的控制链路回归，本次沿用同版已构建的 Hello。主驱动由 Kbuild 将 mini_accel_main.o 和 mini_accel_job.o 链接成同一个 mini_accel.ko。脚本复用 [Week 3 打包逻辑](../../../scripts/run_week3_vm.sh)，[客体初始化程序](../../../scripts/week3_init.sh) 在检测到异步二进制时自动追加测试。每次覆盖同一份 serial.log，所以要先保存。完整通过要看到 WEEK4 PASS 和正常关机。

```bash
cmake -S . -B build/week4-asan -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_SANITIZER=address-undefined
cmake --build build/week4-asan -j 3 --target test_kernel_async test_kernel_control
bash scripts/run_week4_vm.sh build/week4-asan
```

如果已在独立客体加载模块并有可执行文件，单独运行 `./test_kernel_async demo` 可以只看主链路，去掉 demo 则包含压力测试。另有 CTest 入口，客体内配置 `-DMINIACCEL_VM_TESTS=ON` 并构建后用 `ctest --test-dir build/week4 -L kernel --output-on-failure`。本次精简 VM 直接运行二进制。容量和装卸试验假设没有其他人同时占用这台模拟设备。

## 3. 结果边界与问题记录

- 首次编译遇到符号 ma_active 与内核 maple_tree.h 枚举重名，已改为 ma_active_jobs。最终 W=1 编译退出 0，仍提示编译器包修订号和 pahole 与内核构建环境不同，缺少 vmlinux 导致跳过 BTF。Google 格式检查、两次 VM 脚本均退出 0，未匹配脚本检查的内核异常。
- 原工作区存在用户态未提交改动。工作区 CTest 19/19，另用 `git archive 54c91b9` 导出到 build/week4-committed/src 并单独配置 Debug、构建和运行 CTest，仍为 19/19。只有后者作为提交回归证据。默认 19 项不含 VM 测试。
- ASan/UBSan 检测 C++ 测试进程。只有受 strace 跟踪的 Week 3 smoke 关闭泄漏检测。客体内核未启用 KASAN、KCSAN、DEBUG_KMEMLEAK 和 PROVE_LOCKING。未运行 TSan、32 位兼容、65536 条查询表上限实填、随机模糊测试、内存分配故障注入或 FAILED 执行故障。计数归零没有覆盖所有可能的泄漏。
- 初始化时先建工作队列再注册 cdev，防止外部打开入口时尚无队列。对合法模拟操作只产生正常完成或关闭取消，能力位限 NOP 和 DELAY。测试结果不代表真实硬件性能。

## 4. Week 5 沿用的接口

沿用 [UAPI v1](../../../uapi/miniaccel_uapi.h)。Kernel Backend 自己管理设备 fd，查询版本能力并创建 Context。每次成功提交把 Client、Context、task_sequence 映射到原 Runtime Task，处理极快完成可能早于映射登记的竞争。不要把内核序号直接当作全局 TaskToken。

由一个分发线程 poll/read，按实际字节数逐条解析完成记录。先原子写入 Runtime TaskRegistry 并通知等待者，再 REAP。若提交得到 EAGAIN，要保留已接受的 Runtime 任务和资源引用，等可用额度后重试。WAIT 超时不取消任务。停止接收、排空工作、停止分发线程之后再销毁 Context 和关闭 fd。分发线程需有显式退出机制，例如可唤醒的控制 fd，不能靠另一个线程 close 保证中断阻塞调用。
