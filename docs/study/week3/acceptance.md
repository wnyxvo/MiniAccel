# Day 7 Week 3 控制链路验收

2026-12-16 在独立 QEMU 客体上验证代码提交 `a806940`。**学习计划 P0 七项全部通过**。实现覆盖正式阶段 M1 及 M2 的 Context 子集（D0/D1）。依据 [Driver Spec v1.0](../../specs/DRIVER_SPEC.md) 第 3 至 5、9 至 11 节和[测试规范 v1.0.1](../../specs/TEST_AND_BENCHMARK.md)。KT-010 只覆盖已实现的控制命令，未宣称正式 G1 或 G2 全量通过。

| 检查 | 实测结果 | 对照 |
|---|---|---|
| 干净构建 | 生成 mini_accel.ko，[构建输出](evidence/module.log) | P0 构建 |
| Hello 与主模块加载和卸载 | 两对日志。主设备号 240、次号 0，卸载后 live_contexts=0 | KT-001 / DRV-01 |
| 节点与文件操作 | 字符节点、sysfs 号码一致。openat 得到 3，close 返回 0。另做 100 次开关 | KT-001 |
| 查询 | ABI 1，容量 64，上限 16，深度 256，能力位 3 | KT-001 |
| 创建与销毁 | 首次句柄 1，销毁成功。0 和重复销毁返回 ENOENT | KT-002 |
| 父子进程与 dup | 子进程独立打开无法销毁父句柄，父进程关闭原 fd 后用副本成功销毁 | KT-006/007 / DRV-03 |
| 参数拒绝 | 命令族、尺寸、方向错误返回 ENOTTY。空地址返回 EFAULT。所有保留字段及额度 0、17 返回 EINVAL | KT-010 / DRV-02 子集 |
| 回滚与释放 | 只读写回失败后仍能分配 64 个，另一 Client 再创建返回 ENOSPC。最后关闭后可重新分配 64 个 | P1 |
| 并发 | 同一句柄只有一次销毁成功。双线程共完成 1000 对创建和销毁 | DRV-04 的 Context 部分 |
| 卸载检查 | 节点、设备类、模块目录和 /proc/devices 注册名消失。增量日志未匹配脚本列出的 BUG、Oops、WARNING 等异常 | P1 |

[普通版串口、strace 与 dmesg 摘录](evidence/vm.log) · [普通环境](evidence/environment.json) · [ASan/UBSan 版输出](evidence/vm-asan.log) · [对应环境](evidence/environment-asan.json) · [宿主 CTest 19/19](evidence/ctest.log)。两轮各启动一台全新客体，每轮运行一次 smoke 和一次完整测试，无预热。这里是功能验证，不提供硬件性能结论。日志中用户地址已替换，构建路径写作 `<repo>`。

## 从仓库根目录复现

宿主为 Ubuntu 24.04.4 x86_64。需要 GCC/G++、CMake、make、匹配镜像的内核 headers、静态 BusyBox、strace、cpio、gzip、QEMU x86 和 SeaBIOS。先用 `file "$(command -v busybox)"` 确认静态链接。执行以下命令只在宿主构建，模块加载由客体完成。

```bash
cmake -S . -B build/week3 -DCMAKE_BUILD_TYPE=Debug
cmake --build build/week3 -j 4
ctest --test-dir build/week3 --output-on-failure
clang-format -style=Google --dry-run --Werror tests/integration/test_kernel_control.cpp tests/integration/test_uapi.cpp
make -C /lib/modules/$(uname -r)/build M="$PWD/examples/week2/hello_module" modules
make -C /lib/modules/$(uname -r)/build M="$PWD/driver" clean
make -C /lib/modules/$(uname -r)/build M="$PWD/driver" W=1 modules
```

CMake 生成构建规则，build 编译，CTest 执行用户态回归。默认不运行需要设备节点的测试。已有隔离 VM 且加载驱动时可在客体单独配置 `-DMINIACCEL_VM_TESTS=ON` 后构建，再运行 `ctest --test-dir build/week3 -L kernel --output-on-failure`。本次精简客体直接执行同一测试二进制。

[启动脚本](../../../scripts/run_week3_vm.sh) 默认读取 `build/week3-vm/vmlinuz`。本机使用运行内核 `7.0.0-44-generic` 的镜像副本，权限 600。若已有同版可读镜像，可把 `KERNEL` 设为其路径。以下复制步骤仅在需要准备本地副本且有权限时执行。

```bash
mkdir -p build/week3-vm
sudo install -m 600 -o "$(id -u)" -g "$(id -g)" "/boot/vmlinuz-$(uname -r)" build/week3-vm/vmlinuz
```

```bash
bash scripts/run_week3_vm.sh
cp build/week3-vm/serial.log build/week3-vm/debug.log
cmake -S . -B build/week3-asan -DMINIACCEL_SANITIZER=address-undefined -DCMAKE_BUILD_TYPE=Debug
cmake --build build/week3-asan --target test_kernel_control -j 2
TEST_BIN=build/week3-asan/test_kernel_control bash scripts/run_week3_vm.sh
```

脚本把测试、共享库、两个模块和 [PID 1 初始化程序](../../../scripts/week3_init.sh) 打包成内存根文件系统。QEMU 使用 TCG、2 个虚拟 CPU、768 MiB、快照模式，无磁盘和网卡。关机后丢弃客体状态。优先使用系统 QEMU。本机使用解压在 `build/week3-vm/pkg` 的 Ubuntu 软件包，首次尝试未定位到 TCG 模块，启动失败。补齐 QEMU_MODULE_DIR 后普通和检测版最终复跑均退出 0。等待串口打印 `WEEK3 PASS` 和关机。每次都会覆盖 serial.log。

## 读日志时别跳过这些细节

- Kbuild、CMake、格式检查和最终 CTest 均退出 0。Kbuild 提示 GCC 的 Ubuntu 包修订号与构建内核时不同，主版本均为 13.3.0。pahole 版本不同且缺 vmlinux，跳过 BTF 调试信息生成。
- `strace -X raw` 显示命令数字，避免通用解码器把自定义命令显示成别的设备命令。查找 openat 后的三个 ioctl 和 close。它能观察系统调用，不能直接看到内核内部 release，需结合自动回收测试。两个 QUERY 分别来自 smoke 和完整回归。
- 客体在加载前保存 dmesg 行数，卸载后筛查新增行并打印相关模块信息。若日志大量滚动可能丢失早期内容。本轮未见匹配异常，计数与额度验证不能替代完整内核泄漏检测。
- ASan/UBSan 仅覆盖 C++ 测试程序。strace 跟踪的 smoke 关闭 LeakSanitizer，完整测试不在跟踪下运行，未关闭默认泄漏检测。未运行 TSan、内核 KASAN、kmemleak、32 位兼容、注册和内存分配失败注入或长时间压力测试。初始化回滚只做了[分支推演](02-device.md)。
- 未实现 Buffer、Job、poll/read、Kernel Backend 或真实硬件操作。参见[下一阶段设计](week4.md)。口头自测可尝试解释为什么向只读页面回写失败后还应能创建 64 个 Context，以及为什么关闭一个 dup 描述符不应触发整体清理。
