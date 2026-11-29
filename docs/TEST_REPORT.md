# MiniAccel Week 1 / M0 测试与并发验证报告

> 对应源码提交：`2578a7f07a0070e47f4a4c10dbe07f9fd61e5f6a`  
> 规范基线：[docs/specs/TEST_AND_BENCHMARK.md](./specs/TEST_AND_BENCHMARK.md)（v1.0.1）  
> 原始日志归档：`results/2026-11-29/2578a7f07a0070e47f4a4c10dbe07f9fd61e5f6a/`（本地归档，未提交至 Git 仓库）

## 1. 测试环境（实测采集）

| 项目 | 实测值 |
|---|---|
| OS | Ubuntu 24.04.4 LTS |
| Kernel | `7.0.0-43-generic` (x86_64) |
| Compiler | `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`（C++17） |
| CMake | `cmake version 3.28.3` |
| CPU | `13th Gen Intel(R) Core(TM) i9-13900HX`（16 logical CPUs） |
| Memory (`MemTotal`) | `3956112 kB`（约 `3.77 GiB`） |
| Backend | CPU 软件模拟后端（`CpuBackend`） |
| Kernel Driver / VM | 不适用（Week 1 / M0 不含内核驱动，未运行 Kernel VM 测试） |

## 2. 编译与测试命令与实测结果

### 2.1 Debug / Release / ASan+UBSan+LSan / TSan 总览

| 构建配置 | 构建命令 | 测试命令 | 退出码 | 结果 | 耗时 |
|---|---|---|---|---|---|
| Debug | `cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug && cmake --build build/debug -j` | `ctest --test-dir build/debug --output-on-failure` | `0 / 0` | **10/10 PASS** | 8.03s |
| Release | `cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release && cmake --build build/release -j` | `ctest --test-dir build/release --output-on-failure` | `0 / 0` | **10/10 PASS** | 6.54s |
| ASan+UBSan+LSan | `cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_SANITIZER=address-undefined && cmake --build build/asan -j` | `ctest --test-dir build/asan --output-on-failure` | `0 / 0` | **10/10 PASS** | 18.78s |
| TSan | `cmake -S . -B build/tsan -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_SANITIZER=thread && cmake --build build/tsan -j` | `setarch x86_64 -R ctest --test-dir build/tsan --output-on-failure` | `0 / 0` | **10/10 PASS** | 22.13s |

所有 4 组构建均开启 `-Wall -Wextra -Wpedantic`，编译过程 **0 warnings**。

### 2.2 CTest 分项实测耗时

| Test # | CTest 名称 | Spec ID | Debug | Release | ASan+UBSan+LSan | TSan |
|---|---|---|---|---|---|---|
| 1 | `status` | UT-001 | 0.02s | 0.02s | 0.07s | 0.08s |
| 2 | `task_state` | UT-002 / UT-003 | 0.10s | 0.08s | 0.17s | 0.16s |
| 3 | `bounded_queue` | UT-004 | 2.36s | 2.34s | 5.07s | 8.14s |
| 4 | `thread_pool` | UT-005 | 3.52s | 2.37s | 8.30s | 7.85s |
| 5 | `UT-006` | UT-006 | 1.02s | 1.03s | 1.13s | 1.11s |
| 6 | `UT-007` | UT-007 | 0.03s | 0.02s | 0.10s | 0.11s |
| 7 | `UT-008` | UT-008 | 0.04s | 0.02s | 0.08s | 0.11s |
| 8 | `UT-009` | UT-009 | 0.03s | 0.03s | 0.08s | 0.12s |
| 9 | `UT-010` | UT-010 | 0.84s | 0.56s | 3.64s | 4.27s |
| 10 | `example_vector_add` | M0 Demo | 0.05s | 0.05s | 0.12s | 0.15s |

### 2.3 独立 Demo 实测输出

执行 `./build/debug/vector_add_demo`（退出码 `0`）：

```text
Hello MiniAccel! (Week 1 / M0 CPU Async VectorAdd Demo)
Note: Using M0 internal CpuBackend + TaskRecord (Public Stream/Event Runtime API is M3).
[Delay] wait(0) returned Timeout; state stays Submitted
[Delay] token={1,1,1} state=Completed
[VectorAdd] token={1,1,2} backend_id=2 state=Completed elements=1024 max_abs_err=0 elapsed_us=2102 completed_ns=1302957461529517
VectorAdd demo PASSED.
```

## 3. Week 1 Day 6 并发压测矩阵验证映射

| 测试场景 | 代码位置 | 实际验证内容 | 结论 |
|---|---|---|---|
| 4 生产者 × 2500 Task = 10000 任务 | `tests/unit/test_bounded_queue.cpp`<br>`tests/unit/test_thread_pool.cpp` | `BoundedQueue` 与 `ThreadPool`（4 Worker）各自在 4 生产者并发下提交 10000 个任务并全部完成 | **PASS**（4 套配置全通过） |
| 队列容量 = 1 / 8 / 64 | `tests/unit/test_bounded_queue.cpp`<br>`tests/unit/test_thread_pool.cpp` | 对 `capacity = 1, 8, 64` 均检查 `q.size() <= capacity`、`QueueFull` 背压及完整排空 | **PASS** |
| 多 Worker 并发恰好执行一次 | `tests/unit/test_thread_pool.cpp`<br>`tests/integration/test_cpu_backend.cpp` | `exec_count[i] == 1`（10000 任务）；`CpuBackend` 4 生产者 × 500 `VectorAdd` 并发执行与参考结果逐元素一致 | **PASS** |
| 等待超时不误报失败 | `tests/unit/test_task_state.cpp`<br>`tests/integration/test_cpu_backend.cpp` | `TaskRecord::wait(15)` 与 `Delay(80ms)` + `wait(10)` 均返回 `Timeout` 且保持 `Submitted`，随后正常转为 `Completed`；阻塞消费者被 `close()` 全部唤醒 | **PASS** |
| 并发 Shutdown 无死锁 | `tests/unit/test_thread_pool.cpp`<br>`tests/integration/test_cpu_backend.cpp` | 多线程 `submit()`、`pollCompletions()` 与 `shutdown()` 并发竞争多轮压测，已接受任务全量完成、未发生死锁或遗漏 | **PASS** |
| Worker 抛异常转 Failed | `tests/unit/test_thread_pool.cpp`<br>`tests/integration/test_cpu_backend.cpp` | 注入任务异常转为 `Failed`（Debug 下由 `failNextExecutionForTest` 验证 `CpuBackend` 路径），失败回调自身抛异常由 `failureCallbackErrors()` 捕获且不杀死 Worker | **PASS** |
| TSan 数据竞争检测 | `build/tsan`（`setarch x86_64 -R`） | 10/10 单元测试、集成压测与 `VectorAdd` Demo 全部在 TSan 下通过，无 Data Race 报告 | **PASS** |

## 4. 已知限制、环境差异与边界说明

1. **TSan ASLR 兼容性**：在 `Linux 7.0.0-43-generic` 下直接运行 TSan 二进制会触发 glibc/kernel 高熵 ASLR 导致的 `unexpected memory mapping` 退出码 66（见历史记录 `docs/reviews/m0-pr1-round1/tsan-default.log`），因此 TSan 必须使用 `setarch x86_64 -R` 关闭 ASLR 后运行。
2. **Release 构建故障注入 Hook**：`CpuBackend::failNextExecutionForTest()` 仅在 `#ifndef NDEBUG` 中启用，因此 Release 构建不执行故障注入分支（符合 `TEST_AND_BENCHMARK.md` §7.2）。
3. **非阻塞队列入队语义**：`BoundedQueue::push()` 在队满时立即返回 `StatusCode::QueueFull`，而不是在队列锁上阻塞生产者线程；这与 `ARCHITECTURE.md` §8 及 `UT-004`/`UT-010` 的非阻塞准入契约一致。
4. **M0 范围边界（DEC-G0-001）**：当前仓库仅覆盖 M0（内部 `IBackend`/`CpuBackend`、`BoundedQueue`、`ThreadPool`、`TaskRecord`、`TokenAllocator`）。全局 Context ID 分配、`Runtime`/`Device`/`Context`/`Stream`/`Event` 公共 API、`Stream::submit` 原子准入（`RT-13`）及 Linux Kernel Driver（`KT-001`～`KT-017`）均尚未实现，不能将 M0 测试结果替代后续阶段门禁。
5. **未运行项**：Kernel Driver VM 测试（M1/M2）及 M5 Benchmark 均尚未到阶段，未运行。
