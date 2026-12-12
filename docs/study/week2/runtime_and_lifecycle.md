# 第 2 天 · 把一件事交给后台

昨天的加法在 `main` 中一步步完成。今天让 `main` 只提出请求，由其他线程执行。先提交一个 NOP。NOP 是“无需计算”的命令，仍要经历登记、排队、派发和完成，适合观察程序的基本流程。

## 1. 哪些对象必须先创建

想象你要在这一台计算机上同时运行两个互不干扰的计算。它们可以共用 CPU，又各自拥有一组内存和任务。MiniAccel 把这种关系写成了对象。

```text
Runtime  管理本次运行的设备
└── Device  选择 CPU 模拟设备
    ├── Context A  保存自己的任务编号、内存和容量限制
    │   ├── Stream 1  按顺序执行这里提交的任务
    │   ├── Stream 2  可以独立推进
    │   ├── Buffer  保存数据
    │   └── Event  记录某条 Stream 走到了哪里
    └── Context B  有另一组独立的资源
```

这张图表示“从哪里创建、归谁管理”。Context 是程序里的资源分组。它与 Linux 进程不同，同一进程就能创建多个 Context。设备背后真正负责执行命令的代码叫 Backend，当前选择的是 CpuBackend。应用通过公开接口使用它，这组接口也叫 API。

## 2. 自己提交一项任务

将下面的完整程序保存为 `build/week2-learn/first_task.cpp`。这里把每一步的错误检查都展开，目的是看清哪一步返回什么。

```cpp
#include <iostream>

#include "miniaccel/runtime.hpp"

int Fail(const miniaccel::Status& status) {
  std::cerr << status.message << '\n';
  return 1;
}

int main() {
  miniaccel::Runtime runtime;
  auto status = runtime.initialize();
  if (!status.ok()) return Fail(status);

  auto device = runtime.openDevice(miniaccel::BackendKind::Cpu);
  if (!device.ok()) return Fail(device.status());
  auto context = device.value()->createContext();
  if (!context.ok()) return Fail(context.status());
  auto stream = context.value()->createStream();
  if (!stream.ok()) return Fail(stream.status());

  miniaccel::Command command;
  auto task = stream.value()->submit(command);
  if (!task.ok()) return Fail(task.status());
  std::cout << "accepted " << task.value()->token().sequence << '\n';

  auto result = task.value()->wait(5000);
  if (!result.ok()) return Fail(result.status());
  if (!result.value().status.ok()) return Fail(result.value().status);
  std::cout << "completed\n";

  status = context.value()->close();
  if (!status.ok()) return Fail(status);
  status = runtime.shutdown();
  if (!status.ok()) return Fail(status);
  return 0;
}
```

从项目根目录执行。第一天构建生成的 `libminiaccel.a` 包含这些方法的实现。

```sh
g++ -std=c++17 -Iinclude build/week2-learn/first_task.cpp build/week2-learn/libminiaccel.a -pthread -o build/week2-learn/first_task
./build/week2-learn/first_task
```

`-Iinclude` 让编译器到 `include` 目录寻找头文件。`-pthread` 启用线程支持。若报 `undefined reference`，先检查链接命令有没有把 `libminiaccel.a` 放在源文件之后。预期输出如下。

```text
accepted 1
completed
```

这两行由主线程打印。任务很短，第一行打印时后台可能已经算完。因此打印顺序只能说明程序先检查了提交、再检查了结果，无法量出后台花的时间。

## 3. 为什么要检查三次成功

打开 [status.hpp](../../../include/miniaccel/status.hpp)。`Status` 保存错误码和可读信息。只关心是否成功的操作，如 `close()`，返回它就够了。成功时还要带回一个值的操作用 `Result<T>`，其中 T 是成功时得到的类型。`Result` 内部用 `optional` 表示有没有值，失败时直接取 `value()` 会抛出异常。

把 `Result<std::shared_ptr<Task>>` 从里向外读。Task 是获准执行的任务，`shared_ptr<Task>` 是可以持有它的智能指针，最外层 Result 告诉你这次有没有拿到指针。

| 检查 | 它回答的问题 | 失败实例 |
|---|---|---|
| `task.ok()` | Runtime 接受请求了吗 | 参数越界，连任务编号都没有 |
| `result.ok()` | 这次等待拿到最终结果了吗 | 期限到了，任务可能仍在排队 |
| `result.value().status.ok()` | 拿到的结果表明工作成功了吗 | 后台执行抛出异常，成功取回了失败结果 |

`Command command;` 使用默认操作 NOP。Command 只描述想做什么。Task 保存这一次执行的身份和状态。Completion 是后台执行完后发给 Runtime 的一条结果记录。重复提交同一份 Command 可以得到两个不同的 Task。

## 4. 改两行，观察拒绝和超时

在 `miniaccel::Command command;` 后、`submit` 前插入下面两行。每次修改后重新运行上面的编译和执行命令。

```cpp
command.opcode = miniaccel::Opcode::Delay;
command.delay_ms = 1001;
```

本项目允许的延迟为 0 到 1000 毫秒。1001 会让提交当场返回 `invalid delay`，程序走到 `Fail` 并退出，连 `accepted` 都不会打印。再把 1001 改成 100，保留 `wait(5000)`，任务应成功。最后把等待改为 `wait(0)`，只检查此刻的状态。若还没完成，就会看到 `task wait timed out`。若线程调度使任务已经完成，立即成功也合法。

1000 毫秒等于 1 秒。`wait(5000)` 最多等约 5 秒，提前完成就提前返回。`UINT32_MAX` 是这种整数能表示的最大值，项目约定它代表无限等待。超时后可以对**同一个 Task** 再次等待。重新提交会多做一次工作。此练习的错误分支会提前离开 main，析构时的清理仍可能等待已派发工作。

## 5. 如何读任务编号

在 [task.hpp](../../../include/miniaccel/task.hpp) 找到 `TaskToken`。其中 `context_id` 区分资源组，`generation` 区分创建代际，`sequence` 是组内的接收顺序。本实现重新初始化同一个 Runtime 时会增加 generation。任务号只在相应范围内有意义。

假设同一 Context 里，A 提交一项工作，B 提交一项工作，A 又提交一项。它们可能依次拿到 1、2、3。A 的第 3 项要等第 1 项成功。它是否要等 B 的第 2 项，取决于有没有显式依赖。仅看编号无法推断跨流完成顺序。

[下一课 · 多个线程和 Event](scheduling_and_testing.md)
