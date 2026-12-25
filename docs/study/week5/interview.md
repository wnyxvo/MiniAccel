# 第三课 春招模拟面试，如何用代码证明自己的回答

[目录](README.md) · [第一课](source-walk.md) · [第二课](concurrency-lab.md) · [验收记录](async-acceptance.md)

建议让同学只读粗体问题。回答时先说结论，再举一条会出错的具体执行顺序，最后指向一个函数和一项测试。卡住就把没讲清的变量写在纸上，下一轮专门补它。下文使用项目事实，面试时按自己实际承担的工作描述，区分亲手实现、参与验证和阅读理解。

## 一、开场和白板

**用半分钟介绍项目。**

> MiniAccel 是一个 C++17 异步 Runtime 原型。应用通过同一套 Device、Context、Stream、Task 接口选择 CPU 模拟器或 Linux 字符设备。驱动用有序工作队列模拟 NOP 和 DELAY，计算命令留在 CPU。Week 5 重点解决两件事，一是很快返回的完成通知如何找到原任务，二是应用看到任务完成后，驱动资源还能否正确回收。验证用到了受控线程交错和隔离 QEMU 中的真实模块。

**再给两分钟，能画出执行路径吗？**

先画三条竖线，分别代表应用线程、调度线程、完成线程。下面横着画用户态与内核态的边界，在边界下写驱动和 kworker。按顺序补这六条箭头。

1. 应用提交 → Device 主锁内校验与登记 → 返回 Task。这里圈出 pending 和 Runtime sequence。
2. 调度线程 → 选中就绪队首 → 后端预留 Job → SUBMIT。这里圈出 routing_mutex 和后端表锁。
3. ioctl → 驱动保存 Job、写回序号、排队 → kworker 执行。这里写上 `(handle, sequence)`。
4. kworker → 完成 FIFO → poll/read → BackendTaskId。这里提问“读出结果时，提交线程是否一定已返回？”
5. 完成线程 → 队首 Node → TaskRecord → 唤醒 wait。把“应用已知结果”用虚线圈起来。
6. 完成线程 → 锁外 REAP → 允许销毁 Context。再画一条从 shutdown 到 eventfd 的唤醒箭头。

如果只能讲一个细节，建议选择第 4 步。它能同时展示内核通知、用户态并发、身份和可复现测试。详见[第二课的双锁推演](concurrency-lab.md)。

## 二、C++ 岗位常见追问

**1. 用虚函数会多一次间接调用，为什么还要 IBackend？**

Runtime 关心提交是否被接受、完成对应哪个任务、如何关闭。CPU 和 Linux 获取这些结果的机制不同。DeviceState 依赖 [IBackend](../../../src/backends/backend.hpp)，公开头不用暴露 ioctl 结构，也能给 Debug 测试注入可控后端。代价包括一次动态分派和必须明确的接口语义。没有单独测量开销，不能凭印象给出占比。

**追问，如何防止把 Kernel 当作 CPU？** 查看 [Debug 钩子](../../../src/runtime/runtime.cpp#L1445) 对后端类型的检查，再看 [Control](../../../tests/integration/test_runtime_kernel.cpp#L26) 对 Kernel 调用 CPU 统计钩子的断言。接口指针可以指向不同实现，向下转换必须先确认实际类型。

**2. lock_guard、unique_lock、条件变量各解决什么问题？**

lock_guard 适合拿锁后一直保护到离开作用域，例如 Stream::submit。unique_lock 允许中途释放再加锁，适合 schedulerLoop 跨后端调用，或者交给条件变量等待。wait 会在等待期间释放锁，被唤醒后重新持锁检查条件。若等待时一直持着生产者必须拿的锁，生产者连改变条件的机会都没有。

**追问，notify_all 先于 wait 会丢结果吗？** 查看 [TaskRecord::wait](../../../src/core/task_state.cpp#L145)。终态保存在 result_，进入 wait 先检查谓词。通知早到也能看到已完成状态。虚假唤醒时谓词为假，就继续等。若只等一个通知而不保存状态，早到通知才会造成死等。

**3. 为什么不能在析构函数里解决全部资源错误？**

析构适合自动释放资源，调用者却拿不到析构函数的返回值。Context::close 允许显式处理 Busy、IoError 等失败。即使上层对象全部离开作用域，Kernel 后端仍能通过句柄表发现残留资源。对照 [prepareShutdown](../../../src/backends/kernel/kernel_driver_backend.cpp#L165) 和 [ReapFailure](../../../tests/integration/test_kernel_routing.cpp#L242)。

**追问，测试怎样防止“第二次提交成功”冒充“回收重试成功”？** 假驱动同时记录 attempts 和 destroyed。注入持续 EIO 后销毁数必须仍为 0，故障解除后两者各为 1。只检查 shutdown 返回成功会漏掉重复执行。

**4. 为什么用 vector 做查找？规模扩大后怎么改？**

当前 jobs_ 有 1024 项上限。按复合键查找、按 ID 查找和中间删除最坏都随表长线性增长；Runtime 分发还要扫描设备登记的流。一批 B 条完成、J 个后端条目、S 个登记流时，仅看这两类查找，最坏量级可写作 O(B × (J + S))。这不是端到端耗时模型，还没计入锁、系统调用和调度。

候选改进是按复合键与后端 ID 建索引。追问通常是“加两张哈希表就够了吗？”还要保证提交前准备好可能失败的分配、两个索引同时发布、失败撤销、REAP 后同步删除。否则性能优化可能重新引入身份丢失。动手前先量不同在途数下的查找耗时和锁等待。

## 三、Linux 和驱动岗位常见追问

**5. fd、Client、Context handle 可以互换吗？**

fd 是进程描述符表中的编号，Client 是驱动保存在 file 私有数据中的对象，一个 Client 可以拥有多个 Context。handle 只有在对应 Client 的表里查到、且对象已经发布时才能使用。跨 Client 传一个数字不能取得另一方资源。对照 [ma_open](../../../driver/mini_accel_main.c#L38)、[ma_destroy](../../../driver/mini_accel_main.c#L148) 和[原生控制测试](../../../tests/integration/test_kernel_control.cpp)。

**追问，看到 InvalidHandle 就证明驱动返回 ENOENT 吗？** 不一定。后端可能先在自己的 contexts_ 表拒绝它。要证明内核分支，应查看原生测试是否真的发出了 ioctl。测试层次要和结论一致。

**6. 为什么既要 poll/read 又要 QUERY、WAIT、REAP？**

poll 等待可读，read 批量取走通知，QUERY 查询指定任务，驱动 WAIT 等待指定 Job，REAP 删除已完成任务的查询记录。应用层 Task::wait 走用户态 TaskRecord 条件变量。若每个应用等待线程都抢读共享 FIFO，就需要额外处理“读到别人的结果”。当前用一条完成线程集中分发。

**现场算题**　一次请求读 32 条，每条 32 字节，返回 96 字节怎么办？处理 3 条，剩余数组不能解析。若返回 95 字节，不能截断当作 2 条成功，现有后端把非整条返回判为协议异常。环形队列到物理末尾时短读可以合法发生。

**7. 为什么关闭时要有 eventfd？可以让 dispatcher 每毫秒醒一次吗？**

空闲时 Kernel 完成线程可以无限期睡在 poll。周期性超时会带来无任务时的唤醒。当前 [interruptPoll](../../../src/backends/kernel/kernel_driver_backend.cpp#L424) 写入专用 eventfd，使 poll 明确因停机返回。随后 join 读取线程，最后释放 fd。过早关闭设备 fd 还会增加描述符复用和并发读取期间的生命周期问题。eventfd 在这里仅用于控制停机，不携带任务完成记录。

**8. 用户态已经检查过参数，驱动为什么还要检查？**

任何能访问设备的进程都可能自行构造请求。驱动必须检查保留字段、操作码、时长、归属和容量。copy_from_user 处理不可直接信任的用户地址，copy_to_user 也可能失败。用 [ma_submit 的 rollback](../../../driver/mini_accel_job.c#L130) 说明失败时要撤销哪些计数、为什么写回成功前不排队。

## 四、Runtime 岗位常见追问

**9. 同一个 QueueFull 为什么有两种处理？**

先判断谁已经接受任务。Context pending 已满时，应用没有得到 Task，可以稍后自行重试。若 Runtime 已接受，后端 SUBMIT 返回 EAGAIN，调度器把原 Node 退回 Ready，保留原 Token 和 pending。应用再发一次就是另一项任务。读 [Pressure](../../../tests/integration/test_kernel_routing.cpp#L221)，找出第三次尝试暂停时的四个证据，即原状态 Ready、驱动序号尚未消耗、额外提交被拒、恢复后序号连续。

**10. 为什么两条 Stream 也可能看起来串行？**

同流只推进队首，不同流可以独立就绪。Runtime 可以把多个工作交到后端，但设备是否同时执行还受后端约束。当前驱动有序工作队列会使后来的 NOP 等前面的 DELAY。B 先于 A 返回的实验由受控替身制造，用来验证乱序路由能力。不能用它证明真驱动并行执行。

**11. 超时、取消、失败怎么区分？**

- Timeout 描述一次等待。原任务可能还在执行。
- Canceled 是任务终态。尚未派发的节点可因关闭被取消。已经 Submitted 的任务需要后端确认，不能由等待超时自行推断。
- Failed 是带错误的终态。例如前驱失败导致后继 DependencyFailed，后继完全可能没进驱动。

去 [Async 末尾](../../../tests/integration/test_runtime_kernel.cpp#L162) 看为什么先等 DELAY 进入 Submitted，再向同一 Stream 提交 NOP。这样 NOP 在其后排队。关闭实验检查前者完成、后者取消，驱动只确认一次。取消发生在 Runtime，因此驱动日志 canceled=0 合理。

**12. 测试跑过一万次，能证明没有竞态吗？**

不能。大量快速 NOP 能覆盖实际系统中的许多交错，仍可能一次都没碰到某个临界窗口。受控测试用 Gate 制造特定交错，TSan 检查执行到的用户态路径，VM 测试验证真实驱动协议。它们各自有边界。例如两个线程按错误顺序持锁读写，可能没有数据竞争，却仍然把完成路由给了错误任务。

## 五、把一个修复讲成完整的排障经历

**题目**　应用已看到 Completed，但 close 报错。调用者把所有对象释放后，为什么 shutdown 还需要检查后端？

先用 60 秒回答，再对照下面的顺序。这里复盘的是代码审查发现的风险和故障注入验证，不要描述成真实硬件线上事故。

1. **现象与条件**　任务已进入终态，REAP 持续返回 EIO。任务执行结果与资源回收结果出现分离。
2. **缩小范围**　查看 [completionLoop](../../../src/runtime/runtime.cpp#L653) 确认先终态、后回收。检查 [closeContext](../../../src/runtime/runtime.cpp#L752) 和 ContextState 析构，找到一个显式返回错误、另一个无法返回错误的区别。
3. **根因**　Device 通过 weak_ptr 登记 Context。最后一个强引用消失后，遍历存活 Context 可能什么都找不到。此时后端仍留有句柄和待回收 Job。
4. **修复**　停止创建并关闭存活 Context 之后，在停止任何设备线程之前让后端检查句柄表。持续失败则保留可重试状态并上报，恢复后只重试清理。
5. **验证**　用 Gate 停在 REAP 入口，先确认 Task 已经 Completed。释放上层对象后，要求首次 shutdown 仍返回 IoError，恢复后再成功。最后检查提交恰好一次、销毁恰好一次。

**加分追问**　为什么不把 Task 从 Completed 改成 Failed？等待者可能已经拿到成功结果，倒改终态会让两个观察者得到矛盾结论。资源清理失败应该沿关闭路径上报。

## 六、主机练习与证据边界

先按[第一课](source-walk.md)配置 Debug，然后运行以下命令。`-V` 输出每个测试的具体命令和断言摘要。

```bash
cmake --build build/week5 -j 4
ctest --test-dir build/week5 -V -R '^routing_'
ctest --test-dir build/week5 --output-on-failure -R '^(runtime_absent|runtime_basic|runtime_event|kernel_backend_unit)$'
```

| 阅读入口 | 先预测再运行 | 这项证据的局限 |
|---|---|---|
| [Early](../../../tests/integration/test_kernel_routing.cpp#L175) | 两个发布窗口都被命中时，仍只确认一次 | 替身控制时序，无法穷尽所有调度 |
| [Reverse](../../../tests/integration/test_kernel_routing.cpp#L197) | B 完成时 A 的零超时等待仍超时 | 201、301 是注入的时间戳，不能算性能 |
| [Pressure](../../../tests/integration/test_kernel_routing.cpp#L221) | 两次 EAGAIN 后仍是原 Token | 不代表测出了真实设备极限 |
| [ReapFailure](../../../tests/integration/test_kernel_routing.cpp#L242) | EBUSY 会先查终态，持续错误可在关闭时看到 | EIO 和 ENOENT 来自故障注入 |
| [VM 串口](evidence/review/vm-final.log) | 找到 present、10000 次确认、卸载和最终标记 | 是 QEMU 中的工作队列模拟，未测芯片吞吐 |

模块只在隔离 VM 中加载。需要复跑时按[验收记录](async-acceptance.md)准备镜像。主机上的四个 routing 测试不需要装载模块。

### 面试前最后五分钟

合上答案，完成下面三项练习。每题给自己 0～2 分。只能说术语得 0 分，能说清原因得 1 分，能举出失败交错并指出代码或测试得 2 分。

1. 画出从 Stream::submit 到 REAP 的路径，标出两个可能早到的窗口。
2. 给定一个 Event 记录和一次跨流等待，写出 Runtime 和驱动各自消耗的序号。
3. 解释 pending=0、history=1 为什么可以同时成立，随后演示持续 EIO 时的关闭重试。

若答错第一题，重读第二课第 4 节。若答错第二题，重做开头的 A、B 表。若答错第三题，先默写计数表，再从 ReapFailure 反推关闭顺序。
