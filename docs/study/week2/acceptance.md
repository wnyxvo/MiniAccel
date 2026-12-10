# Week 2 实测与验收记录

## 范围和结论

学习计划的 P0 CPU Runtime 流程已实现并通过以下测试；P1 的 Event、Buffer、并发、生命周期与 Linux 实验也有针对性证据。**内核模块只编译，未加载/卸载**：VM 当前账号需要 sudo 密码；不能把它记为 VM 运行通过。学习计划中的“M1”是 CPU MVP 的名称，正式 Spec 的 G1（Driver）和 G3（双 Backend）仍未通过。

测试所用源码为基线 `f461ad8850cac5af5976980238796dba58478d13` 加本次 Week 2 工作树变更；日志运行时工作树尚未提交，因此基线 SHA 不是被测变更的最终提交 SHA。提交后可用 `git show --stat HEAD` 确认最终版本。正式规范：索引/测试 v1.0.1，Architecture/Runtime/Driver/Scheduler v1.0。

实测环境：Ubuntu 24.04.4 LTS，Linux `7.0.0-44-generic` x86_64，VMware 虚拟环境，`nproc` 可见 16 个逻辑 CPU，`MemTotal` 3,956,044 kB，CPU 标识 Intel Core i9-13900HX；GCC 13.3.0、CMake 3.28.3，CPU Backend 默认最多 4 Worker，默认 Context pending 256、inflight 16，专项测试另有 2/1 和 256/4 配置。VM 快照状态未知。功能测试不产生 Benchmark 数据。

## 构建和测试

| 配置及命令 | 实测结果 | 原始记录 |
|---|---|---|
| `cmake --build build/week2-debug -j 6`；`ctest --test-dir build/week2-debug --output-on-failure` | 构建和 CTest 退出码均 0；19/19 通过 | [Debug](evidence/debug.log) |
| `cmake --build build/week2-release -j 6`；`ctest --test-dir build/week2-release --output-on-failure` | 退出码均 0；17 通过、2 跳过；故障注入和 Worker 暂停仅在 Debug 构建提供 | [Release](evidence/release.log) |
| `cmake --build build/week2-asan -j 4`；沙箱外 `ctest --test-dir build/week2-asan --output-on-failure` | ASan+UBSan+LSan，退出码均 0；19/19 通过，未关闭泄漏检测 | [ASan/UBSan/LSan](evidence/asan.log) |
| `cmake --build build/week2-tsan -j 4`；`setarch $(uname -m) -R ctest --test-dir build/week2-tsan --output-on-failure` | 退出码均 0；19/19 通过 | [TSan](evidence/tsan.log) |
| `clang-format --dry-run --Werror` 检查本次修改的 C++/UAPI 文件 | 退出码 0，采用仓库 `.clang-format` 的 Google C++17 格式；规范约定的公开 API 名称保持原签名 | 可按下述文件清单重现 |
| `make -C /lib/modules/$(uname -r)/build M=/tmp/miniaccel-week2/hello modules` | 退出码 0，生成 `.ko`；缺少 `vmlinux`，BTF 跳过，编译器命令名/pahole 有 warning | [模块构建](evidence/kernel-build.log) |
| `gcc -std=c11 -Wall -Wextra -Werror -Iuapi ...` | C11 头文件和 `ma_task_submit.task_sequence` 偏移断言编译、运行，退出码 0；CTest 另覆盖 C++ 布局 | [C11 检查](evidence/uapi-c.log) |
| `linux_process_mmap` 与沙箱外 `strace -f` | fork/execve/waitpid、普通文件 shared/private mmap 检查通过，strace 退出码 0 | 可执行实验位于 `examples/week2/` |

默认受限沙箱 ASan 运行中 LSan 报 `LeakSanitizer does not work under ptrace`，19 项均失败；默认地址布局 TSan 多项报 `unexpected memory mapping`，退出码 8。这两次失败分别记录于 [默认 ASan](evidence/asan-sandbox-failed.log) 和 [默认 TSan](evidence/tsan-default-failed.log)。后来分别在沙箱外和关闭 ASLR 条件下完整重跑，结果见上表。默认沙箱的 `strace` 同样被禁止；沙箱外重跑通过。

`runtime_lifetime` 包含 Context 包装对象先析构、映射仍存活、解除映射后成功关闭的断言。Release 构建不提供控制 Worker 的测试钩子，因此这项测试及故障注入测试只在 Debug 和上述 Sanitizer 配置中运行。

各构建目录的配置命令如下；ASan 全套需要能使用 LSan 所需系统调用的环境。

```sh
cmake -S . -B build/week2-debug -DCMAKE_BUILD_TYPE=Debug
cmake -S . -B build/week2-release -DCMAKE_BUILD_TYPE=Release
cmake -S . -B build/week2-asan -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_SANITIZER=address-undefined
cmake -S . -B build/week2-tsan -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_SANITIZER=thread
```

C11 检查对应的临时源文件为：

```c
#include "miniaccel_uapi.h"
#include <stddef.h>
_Static_assert(offsetof(struct ma_task_submit, task_sequence) == 16, "submit offset");
int main(void) { return 0; }
```

## 测试 ID 对照

| 正式测试 ID | 本次实际证据和边界 |
|---|---|
| UT-001～UT-010 | Debug 及上述 Sanitizer 构建中的现有 Status、状态机、队列、线程池与 CPU Backend 测试通过；UT-010 仍按 DEC-G0-001 限定为 Backend 准入。 |
| RT-01、RT-02 | CPU 设备发现/能力，Context、Stream、Event 创建与关闭；Kernel 设备不存在的返回路径。双 Backend 的完整 RT-01/02 未验收。 |
| RT-03、RT-04 | CPU NOP/DELAY（含 Backend 测试）、COPY、FILL、VECTOR_ADD 和公开 API Demo；Kernel 半边未运行。 |
| RT-05～RT-08 | 100 个同 Stream 顺序写入、跨 Stream barrier、重录后旧代际快照；Debug 测试还核对前驱终态和后继派发时间。 |
| RT-09、RT-10、RT-11 | 调用方释放 Buffer 后的任务保活、10,000 个快速 NOP、跨 Context Buffer/Event 拒绝；覆盖范围见测试源码。 |
| RT-12 | 未运行：尚无 Kernel Backend，因此不能证明其对计算命令返回 Unsupported。 |
| RT-13 | CPU 针对性覆盖 Context ID 单调非复用、新生命周期 generation、并发提交 Token、非法命令和 pending 满的序号保全、Backend QueueFull 后同一 Token 重试；不是完整双 Backend G3 门禁证明。 |
| ST-001、ST-004、ST-006 | 覆盖 1/2/4/8 Producer × 1/2/4/8 Stream 的 CPU 矩阵、指定容量拒绝和一次可控 close 竞态；不是所有 ST 场景或长时压力通过的证明。 |
| KT-001～KT-017、ST-002/005/009/010/012、BM-01～07 | 未运行：Driver/Kernel Backend 尚未实现或本次未开展性能测试。未测任何真实硬件性能。 |

## 变更、风险与后续

- 公开 Runtime 在 `include/miniaccel/runtime.hpp`，调度/完成/关闭在 `src/runtime/`；扩展了 Backend map/unmap 内部接口和任务时间记录，新增 CPU 示例、UAPI 草案、Linux 实验及集成测试。
- 仍需评审和覆盖更多 close/submit/map 竞态、异常及 Backend 故障；本次有限测试和 Sanitizer 通过不能证明不存在 UAF、死锁、重复释放或其他竞态。Buffer 内容并发访问仍由应用建立同步。
- UAPI 是按现行 Spec 写出的草案，仅验证本机 x86_64 布局；32 位兼容、内核参数验证、Client 隔离、mmap/VMA 保活和驱动安全尚未验证。没有引入真实 DMA、DRM、硬件或 Firmware。
- 内核 Hello 模块的加载、卸载和 dmesg 需要具备权限的专用 VM；下一阶段实现并验证 G1/G2，之后完成双 Backend RT-01～13 和 G3。高级内存池、公平调度与性能测试按正式阶段后续处理。
