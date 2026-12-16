# CMake 工具链、测试组织与架构解耦（Week 1 / M0）

本文逐项拆解 MiniAccel [CMakeLists.txt](../../../CMakeLists.txt)、多配置构建习惯、CTest 参数化、`.clang-format` 与基于 XRT `ishim.h` 的分层解耦设计。

---

## 1. `CMakeLists.txt` 逐行深度解析

仓库根目录 [CMakeLists.txt](../../../CMakeLists.txt) 共 52 行，体现了现代 **Target-based CMake** 规范：

1. **版本与语言要求**：
   ```cmake
   cmake_minimum_required(VERSION 3.16)
   project(MiniAccel LANGUAGES CXX)
   set(CMAKE_CXX_STANDARD 17)
   set(CMAKE_CXX_STANDARD_REQUIRED ON)
   set(CMAKE_CXX_EXTENSIONS OFF)
   set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
   ```
   - `LANGUAGES CXX`：M0 仅启用 C++ 编译器检查，加快配置速度（M1/M2 内核驱动使用独立的 Kbuild `Makefile`）。
   - `CMAKE_CXX_STANDARD_REQUIRED ON`：若编译器不支持 C++17 则立即报错，避免静默回退到旧标准。
   - `CMAKE_CXX_EXTENSIONS OFF`：传给编译器 `-std=c++17` 而非 `-std=gnu++17`，禁用非标准 GNU 扩展，确保代码可移植。
   - `CMAKE_EXPORT_COMPILE_COMMANDS ON`：在构建目录生成 `compile_commands.json`（根目录软链接到 `build/compile_commands.json`），供 `clangd` / VS Code 准确跳转头文件与宏定义。

2. **Sanitizer Cache 变量与互斥校验**：
   ```cmake
   set(MINIACCEL_SANITIZER "" CACHE STRING "Sanitizer: address-undefined or thread")
   if(MINIACCEL_SANITIZER STREQUAL "address-undefined")
     add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
     add_link_options(-fsanitize=address,undefined)
   elseif(MINIACCEL_SANITIZER STREQUAL "thread")
     add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
     add_link_options(-fsanitize=thread)
   elseif(NOT MINIACCEL_SANITIZER STREQUAL "")
     message(FATAL_ERROR "Unknown sanitizer")
   endif()
   ```
   - `CACHE STRING` 允许通过 `-DMINIACCEL_SANITIZER=...` 从命令行配置。
   - Sanitizer 既需要编译插桩选项（`add_compile_options`），也必须把对应运行时库链接进每个目标（`add_link_options`），因此放在目标定义前全局生效。
   - 未知值直接 `FATAL_ERROR` 快速失败，防止静默误拼写导致“以为跑了 Sanitizer 实际没开”。

3. **库目标与传递性依赖**：
   ```cmake
   find_package(Threads REQUIRED)
   add_library(miniaccel src/core/task_state.cpp src/core/thread_pool.cpp src/backends/cpu/cpu_backend.cpp)
   target_include_directories(miniaccel PUBLIC include PRIVATE src)
   target_link_libraries(miniaccel PUBLIC Threads::Threads)
   target_compile_options(miniaccel PRIVATE -Wall -Wextra -Wpedantic)
   ```
   - `find_package(Threads REQUIRED)` 与 `Threads::Threads` 是 CMake 跨平台链接线程库的标准写法（在 Linux 下自动映射 `-pthread`）。
   - `target_link_libraries(... PUBLIC Threads::Threads)` 表示所有链接 `miniaccel` 的测试与 Demo 可执行文件也会自动继承线程库链接属性。
   - `-Wall -Wextra -Wpedantic` 仅对本项目目标启用（`PRIVATE`），保持代码零警告严谨度。

---

## 2. 头文件可见性隔离与多配置构建

### 2.1 `PUBLIC include` vs `PRIVATE src` 的架构意义
这是 CMake 最能体现软件边界的特性：
- `include/miniaccel/`（`status.hpp`、`task.hpp`）通过 `PUBLIC` 暴露给所有使用 `miniaccel` 静态库的外部用户。
- `src/`（`bounded_queue.hpp`、`thread_pool.hpp`、`backend.hpp`、`cpu_backend.hpp`）以 `PRIVATE` 声明，**对普通外部库使用者默认不可见**。
- 在 M0 阶段，白盒单元测试、集成测试和内部 Demo 需要直接验证内部类，因此在 `tests` 与 `vector_add_demo` 上显式补加 `target_include_directories(... PRIVATE src)`。到 M3 上线公开 `Runtime`/`Stream`/`Device` 后，应用与端到端测试只需包含 `include/miniaccel/`，彻底隔离后续 Linux UAPI 私有结构。

### 2.2 Out-of-source 多构建目录实践
CMake 强烈建议源码树与构建树完全分离（全部在 `.gitignore` 中忽略 `/build/`）：
- `build/debug`：`-DCMAKE_BUILD_TYPE=Debug`（含 `-g`，关闭优化，启用 `#ifndef NDEBUG` 故障注入测试接口 `failNextExecutionForTest()`）
- `build/release`：`-DCMAKE_BUILD_TYPE=Release`（`-O3 -DNDEBUG`，验证真实优化下无严格别名/竞态问题，且自动剔除故障注入后门）
- `build/asan`：Debug + ASan + UBSan + LSan
- `build/tsan`：Debug + TSan

---

## 3. CTest 测试组织与 JUnit 归档

在 [CMakeLists.txt](../../../CMakeLists.txt) 第 25～52 行：
1. `enable_testing()` 开启 CTest 支持（必须位于根目录 `CMakeLists.txt`）。
2. 使用 `foreach` 循环统一注册单元测试与集成测试二进制。
3. **单一可执行文件映射多个 Spec 用例**：
   ```cmake
   foreach(id 006 007 008 009 010)
     add_test(NAME UT-${id} COMMAND test_cpu_backend ${id})
     set_tests_properties(UT-${id} PROPERTIES TIMEOUT 60)
   endforeach()
   ```
   将 `UT-006`～`UT-010` 独立注册为 5 个 CTest 用例（传参 `"006"`～`"010"`），既共享 `test_cpu_backend` 公共测试 Fixture 避免重复编译链接，又能在 `ctest` 报告中单独计时、单独失败定位；配合 `TIMEOUT 60` 防止并发死锁用例无限挂起 CI/测试终端。
4. **结构化报告输出**：
   - 正常排查：`ctest --test-dir build/debug --output-on-failure`
   - 归档测试产物：`ctest --test-dir build/debug --output-junit results/.../debug.xml`

---

## 4. 代码格式化与仓库卫生

1. [`.clang-format`](../../../.clang-format)：
   ```yaml
   BasedOnStyle: Google
   Language: Cpp
   Standard: c++17
   ```
   统一使用 `clang-format -i <files>` 维持团队/AI 协作一致的缩进、换行、include 排序与头文件卫士风格。
2. [`.gitignore`](../../../.gitignore)：
   屏蔽 `/build/`、`/results/`、`compile_commands.json`、`.vscode/`，确保大体积编译产物与本地实验日志不会污染 Git 提交历史，而正式测试报告摘要保留在 `docs/TEST_REPORT.md`。

---

## 5. 架构解耦：从 XRT `ishim.h` 到 `IBackend`

结合 Week 1 Day 7 对 [Xilinx XRT 研究文档](../../research/xrt/README.md) 的学习：
- **XRT `ishim` 解决了什么问题**：在 XRT 中，用户可见的 `xrt::device` / `xrt::hw_context` / `xrt::bo` 与 `xrt_core::device` 并不直接耦合具体平台（FPGA XOCL KDS 还是 AMD XDNA NPU SHIM），而是面向稳定抽象接口 `ishim`（提供设备关闭、BO 分配、HW Context 创建、命令提交、等待完成等能力）。不同平台只需实现各自的 SHIM 适配层。
- **在 MiniAccel 中的落地映射**：
  - `IBackend`（[src/backends/backend.hpp](../../../src/backends/backend.hpp)）即 MiniAccel 的 `ishim`：声明 `initialize`、`capabilities`、`createContext`/`destroyContext`、`allocateBuffer`/`releaseBuffer`、`submit`、`pollCompletions`、`shutdown`。
  - **替换 Backend 时哪些保持不变**：Week 2 起步的公共 C++17 Runtime API（`Runtime`、`Device`、`Context`、`Stream`、`Event`、`Buffer`、`Task`、`Status`、`TaskToken`）与上层 `RuntimeScheduler`/`CompletionDispatcher` 在未来从 `CpuBackend` 切换到 `KernelDriverBackend` 时**签名与语义完全不变**。
  - **差异如何透明表达**：通过 `IBackend::capabilities()` 显式查询；当使用 `KernelDriverBackend`（仅支持 `Nop` 与 `Delay`）提交 `VectorAdd` 时，Runtime 按能力表同步拒绝 `StatusCode::Unsupported`，绝不静默降级回 CPU 执行（遵循 `RUNTIME_SPEC.md` §1、§5）。
