# 第一课 从一行 submit 读懂 C++ Runtime

[回到目录](README.md) · [下一课，跟踪驱动和线程](concurrency-lab.md)

面试官给你一行 `auto task = stream->submit(cmd);`，问“执行这行代码的线程，会一直等到设备做完吗？”先给结论。**成功返回表示 Runtime 接收了任务。调用者可以继续工作，之后通过 Task 取结果。** 这行代码也可能因为抢锁、内存分配短暂等待。异步接口并不承诺无锁，更不承诺返回时任务一定还没完成。

本课用 `cdfe838` 的源码定位。行号随代码变化时请搜索函数名。先打开[公开接口](../../../include/miniaccel/runtime.hpp)和[实现](../../../src/runtime/runtime.cpp)，读到跨层调用再跳转。建议每读一节就在纸上写下三个答案。谁持有对象？谁可以改变状态？失败时谁负责撤销？

## 1. 先在没有驱动的主机上做一次实验

CPU 和 Kernel 共用应用层、准入、调度和 TaskRecord。显式选 CPU 可以独立练习这一段。下面是完整程序，保存为 `/tmp/week5_nop.cpp`。主机不需要安装或加载模块。

```cpp
#include <iostream>

#include "miniaccel/runtime.hpp"

int main() {
  miniaccel::Runtime runtime;
  if (!runtime.initialize().ok()) return 1;
  auto device = runtime.openDevice(miniaccel::BackendKind::Cpu);
  if (!device.ok()) return 2;
  auto context = device.value()->createContext();
  if (!context.ok()) return 3;
  auto stream = context.value()->createStream();
  if (!stream.ok()) return 4;

  miniaccel::Command bad{};
  bad.delay_ms = 1;
  auto rejected = stream.value()->submit(bad);
  if (rejected.status().code != miniaccel::StatusCode::InvalidArgument) {
    return 5;
  }

  auto accepted = stream.value()->submit({});
  if (!accepted.ok()) return 6;
  auto task = accepted.value();
  auto result = task->wait(5000);
  if (!result.ok()) return 7;
  if (result.value().state != miniaccel::TaskState::Completed ||
      !result.value().status.ok()) {
    return 8;
  }
  std::cout << "sequence=" << task->token().sequence << '\n';
  if (!context.value()->close().ok()) return 9;
  if (!runtime.shutdown().ok()) return 10;
  return 0;
}
```

在仓库根目录运行。`-Iinclude` 指示编译器寻找公开头，`.a` 是构建出的静态库，`-pthread` 启用线程支持。

```bash
cmake -S . -B build/week5 -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_VM_TESTS=OFF
cmake --build build/week5 --target miniaccel -j 4
c++ -std=c++17 -Wall -Wextra -Wpedantic -Iinclude /tmp/week5_nop.cpp \
  build/week5/libminiaccel.a -pthread -o /tmp/week5_nop
/tmp/week5_nop
echo $?
```

预期打印 `sequence=1`，退出码 0。第一个命令的默认操作是 NOP，带非零 delay_ms 会被拒绝。第二次提交才是第一次成功准入。把 `bad.delay_ms = 1;` 去掉会发生什么？现在第一个 NOP 合法，程序在检查拒绝原因处返回 5。这个反向练习能帮你确认自己真的读懂了断言。

### 读懂这一行的类型

```cpp
auto accepted = stream.value()->submit({});
```

1. `auto` 让编译器推导静态类型。把鼠标移到 `stream`，它包含一次创建操作的结果。`.value()` 仅应在 `.ok()` 通过后调用。见 [Result 的实现](../../../include/miniaccel/status.hpp)。
2. 取出的 `std::shared_ptr<Stream>` 是共享所有权指针。`->` 通过指针访问成员函数，`{}` 在这里构造默认 Command。`Command` 的默认成员值决定了 opcode。
3. `accepted` 的完整类型是 `Result<std::shared_ptr<Task>>`。调用 `accepted.value()` 得到任务对象的智能指针。复制这个指针会共享同一个 Task，设备不会多执行一次命令。
4. `task->wait(5000)` 返回 `Result<TaskResult>`。外层成功表示拿到终态快照，内层的 `state` 和 `status` 才说明执行成败。对一个已经 Failed 的任务，等待操作本身完全可能成功。

| 应用观察 | 现在知道什么 | 接下来做什么 |
|---|---|---|
| submit 返回 InvalidArgument | 命令在准入前被拒绝 | 修正命令，无 Task 可等 |
| submit 成功，query 返回 Ready | 已有身份，尚无已发布的 Submitted 状态 | 保留 Task，继续等待 |
| wait 返回 Timeout | 本次等待期限到了 | 对原 Task 再等或查询，直接重提可能重复执行 |
| wait 成功，结果为 Failed | 已经获得执行失败的终态 | 查看内层 status，分析依赖或后端错误 |
| 结果为 Completed，close 返回 IoError | 计算与清理有各自的结果 | 检查回收错误，按关闭协议重试 |

## 2. 先画对象关系，再读构造函数

读 [runtime.cpp 第 39～215 行](../../../src/runtime/runtime.cpp#L39)。公开类只保留指向内部状态的指针。把实现细节藏在内部类型里，应用就不需要知道线程、互斥量和 Linux 结构体的布局。

```text
Runtime → RuntimeState → devices[] → DeviceState → IBackend
                                      ↑
Stream → StreamState → ContextState ──┘
           │              │
           │ queue        │ tasks[sequence]
           └──────────→ Node ←────┘
                         │
Task ───────────────→ TaskRecord
```

图里只画主要强引用。DeviceState 还通过弱引用登记 Context 和 Stream。ContextState 也登记其 Stream、Buffer 的弱引用。

- **为什么有 Node 和 TaskRecord 两个对象？** Node 要记住依赖、命令、Buffer 和调度阶段。执行结束后，这些资源应尽早释放。应用仍可能拿着 Task 查询结果，所以让 Task 单独持有体积更小的 TaskRecord。观察 `finishLocked` 如何清依赖、移除活跃索引，随后再调用 `Task::query`。
- **为什么子对象要持有父状态？** 使用 Stream 时仍需访问 Context 的配额和 Device 的锁。强引用保障内存仍有效。父对象显式 close 后，子对象即使仍然活着也会遇到 Closed。内存存活与业务可用是两项独立条件。
- **为什么父对象反向登记用 weak_ptr？** 两端都持有强引用可能使引用计数永远无法归零。遍历时用 `weak.lock()` 临时取得强引用；若返回空，说明对象已消失。这里的 lock 与锁住互斥量是两个不同操作。
- **shared_ptr 能保护 pending 吗？** 不能。引用计数管理对象寿命，多个线程同时读写对象成员还需要同步。去 `admitLocked` 和 `finishLocked` 的调用处找 Device 主锁。

**小练习**　删除应用手里的 Task 指针，为什么不能把这当成取消？任务仍由 Stream 队列和 Context 的活跃表持有。删除一个观察结果的句柄不会撤销已经发生的提交。

## 3. 初始化时为什么可以没有驱动

阅读顺序为 [Runtime::initialize](../../../src/runtime/runtime.cpp#L1319) → [DeviceState::start](../../../src/runtime/runtime.cpp#L422) → [KernelDriverBackend::initialize](../../../src/backends/kernel/kernel_driver_backend.cpp#L77) → [Runtime::openDevice](../../../src/runtime/runtime.cpp#L1372)。

| 源码动作 | 为什么这么做 | 失败时观察什么 |
|---|---|---|
| 获取 lifecycle，检查 closing 和已有设备 | 串行化 initialize 与 shutdown。try_to_lock 允许并发调用者收到 Busy | 正常重复初始化不会再创建线程 |
| 在局部 devices 中构造 CPU 设备 | 发布前完成后端初始化和两条线程启动 | CPU 启动失败不能发布半台设备 |
| Linux 上尝试启动 Kernel 设备 | 同一套 DeviceState 通过 IBackend 虚函数调用不同实现 | 失败信息存入 kernel_error，CPU 可继续工作 |
| 在注册表锁内交换 devices | 枚举者看到成组发布的设备 | 成功后才切换 Runtime 代际 |
| 显式 openDevice(Kernel) | 按种类和 ordinal 查找真实设备 | 无节点时返回 BackendUnavailable，绝不改发 CPU |

**注意两个 open。** 应用调用 `Runtime::openDevice` 是查找已发布对象。实际 Linux `open("/dev/mini_accel", …)` 发生在初始化后端时。多次调用公开 openDevice 不意味着内核创建了多个 Client。要验证两个独立 Client 的隔离，去看 [NativeControl](../../../tests/unit/test_kernel_backend.cpp) 如何创建两个后端实例。

### 从 C++ 到 Linux 的第一跳

把 [后端查询代码](../../../src/backends/kernel/kernel_driver_backend.cpp#L64)、[UAPI](../../../uapi/miniaccel_uapi.h) 和 [ma_open、ma_query](../../../driver/mini_accel_main.c#L38) 并排打开。

1. 用户进程得到 fd，一个进程内的整数索引。驱动为本次打开分配 ma_client，指针挂在 `file->private_data` 上。两个独立 open 有各自的表；dup 出来的描述符共享同一打开实例。关闭后相同整数可能被再次分配。
2. `ma_device_query req{}` 先零初始化。ioctl 把操作编号和参数地址交给内核。UAPI 用固定宽度字段约定两侧如何理解字节，驱动通过用户内存复制接口传递数据。C++ 的 vector 和 shared_ptr 都不适合跨此边界。
3. 后端检查 ABI 版本、保留字段、容量和已知能力位。当前要求 NOP、DELAY 齐全。CPU 五种命令对应掩码 `0b11111`，Kernel 两种对应 `0b00011`。未知位不能凭数字碰巧相同就开放计算命令。
4. `File pending` 把 fd 生命周期绑定到局部对象。中途 return 时析构关闭 fd；验证成功并创建唤醒用的 eventfd 后，才用 swap 把所有权转入成员。这是 RAII 的实际用途。查看 [Discovery](../../../tests/unit/test_kernel_backend.cpp#L59) 如何比较打开文件数量。

**追问**　为什么不能只检查设备文件存在？文件可能无法打开，也可能对应不兼容的驱动。节点存在、open 成功、协议可用分别是三件事。

## 4. 创建 Context 时恰逢 shutdown

打开 [Device::createContext](../../../src/runtime/runtime.cpp#L1236) 和 [Runtime::shutdown](../../../src/runtime/runtime.cpp#L1399)。遮住注释，先自己找出两次检查 accepting 的位置。

| 时刻 | 创建线程 | 关闭线程 |
|---|---|---|
| 1 | 主锁内检查 accepting，opening_contexts 从 0 变 1 | |
| 2 | 释放主锁，进入后端 CREATE | 将 accepting 置 false |
| 3 | 驱动已经分配 handle | 发现 opening_contexts 为 1，条件等待并释放主锁 |
| 4 | 再次拿主锁，发现不能发布，锁外销毁临时 handle | 仍在等待 |
| 5 | opening_contexts 减回 0，通知等待者，返回 Closed | 重新获得锁，继续收集存活 Context |

这是人为挑选的一种交错。若第 4 步创建方先完成注册，关闭方就会通过注册表找到它。关键是**创建操作必须被关闭线程看见，结果要么已登记，要么已走回滚**。回滚销毁若仍失败，Kernel 后端的句柄表还能在关闭前再次检查。

额外找两行。第一行把临时 ContextState 标为 closed，避免未发布时析构和显式回滚各销毁一次。第二行用 `context_ids->take()` 取得 Runtime 共享的 ID。CPU、Kernel 共享同一个分配器，重新初始化时也不会把它重置为 1。这里保证唯一和不复用，注册途中失败可能留下空号。不要把它与任务同步拒绝时的序号连续性混为一谈。

## 5. 用单步调试确认第一课

若已安装 GDB，可在 Debug 构建上做这个练习。它只跑 CPU 用例。断点会改变原来的线程时序，不能用单步结果证明没有竞态。

```bash
cmake --build build/week5 --target test_runtime -j 4
gdb --args build/week5/test_runtime basic
```

```text
(gdb) break miniaccel::Stream::submit
(gdb) run
(gdb) print command.opcode
(gdb) print state_->context->pending
(gdb) print state_->context->next_sequence
(gdb) info threads
(gdb) disable 1
(gdb) break miniaccel::internal::DeviceState::finishLocked
(gdb) continue
(gdb) bt 2
```

本次 Debug 实测中，basic 用例首次命中的是 Fill，pending 为 0，next_sequence 为 1。这里调试的是仓库的 basic 用例，与第一节单独编写的 NOP 示例不同。disable 1 暂时关闭第一个断点，避免下一次 submit 抢先停住。第二次停在 finishLocked 时，终态参数为 Completed，上一层调用是 completionLoop。

在第一个断点找应用线程，在第二个断点看调用栈。普通后端完成一般从 completionLoop 进入，标记、依赖失败和未派发取消等路径可以从 schedulerLoop 进入。观察调用者比背线程编号有用。下一课把这两条路径连到 Linux 驱动。
