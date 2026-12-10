# Week 2：Linux 系统编程与 CPU Runtime

本目录按 Week 2 七天学习计划整理概念、代码路径、实验与验收证据。学习计划中的“Week 2 M1”指纯用户态 CPU MVP；仓库正式规范的 **M1/G1 是内核驱动**，统一 Runtime 位于 M3/G3。这里交付 M3 的 CPU 子集，不能据此称 G1/G3 通过。正式约束始终以 [Spec 索引](../../specs/README.md) 为准。

| 学习日 | 问题 | 阅读与可运行材料 |
|---|---|---|
| 1 | Device、Context、Backend 如何分工，进程如何创建？ | [对象与生命周期](runtime_and_lifecycle.md)、[Linux 实验](linux_and_driver.md) |
| 2 | Stream 顺序能否仅靠 FIFO 保证？fd 是什么？ | [调度与同步](scheduling_and_testing.md)、[Linux 实验](linux_and_driver.md) |
| 3 | Event 如何绑定一次记录，跨 Stream 如何建依赖？ | [调度与同步](scheduling_and_testing.md) |
| 4 | Buffer 映射、异步引用、mmap 和 DMA 的区别？ | [对象与生命周期](runtime_and_lifecycle.md)、[Linux 实验](linux_and_driver.md) |
| 5 | 如何从公开 API 走到 CPU Worker 再回到完成通知？ | [对象与生命周期](runtime_and_lifecycle.md)、`examples/week2/runtime_vector_add.cpp` |
| 6 | Kbuild、模块生命周期、UAPI 和用户指针边界？ | [Linux 与驱动预研](linux_and_driver.md)、`uapi/miniaccel_uapi.h` |
| 7 | 如何确定性验证顺序、失败、并发和清理？ | [调度与测试](scheduling_and_testing.md)、[验收记录](acceptance.md) |

快速重现：

```sh
cmake -S . -B build/week2-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build/week2-debug -j
ctest --test-dir build/week2-debug --output-on-failure
./build/week2-debug/runtime_vector_add
./build/week2-debug/linux_process_mmap
```

CPU Demo 中的 staging Buffer 和 `COPY` 是**软件内存拷贝**；没有真实 DMA、设备内存或加速器硬件。`uapi/` 是契约草案和布局检查，并不意味着驱动已存在。系统调用与内核环境的运行条件、Sanitizer 限制和未完成的正式门禁见验收记录。
