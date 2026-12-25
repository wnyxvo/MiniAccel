# Kernel 异步提交、完成分发与确认

第一次读代码可先看[从公开 API 到后端](source-walk.md)和[并发时序推演](concurrency-lab.md)。复习时用[模拟面试](interview.md)检查自己能否解释这些设计。

控制阶段之后增加了私有 [IBackend](../../../src/backends/backend.hpp) 确认接口与 [KernelDriverBackend](../../../src/backends/kernel/kernel_driver_backend.cpp) 的异步路径。继续使用 UAPI v1 和每设备一条完成线程。本文把原设计与实际落点放在一起，实验命令及结果见[异步验收](async-acceptance.md)。

## 一个任务的五种身份

| 名称 | 作用域 | 谁保存它 |
|---|---|---|
| Client | 一个已打开的文件实例，dup 共享。fd 整数关掉后可被复用 | KernelDriverBackend 持有该实例，重开必须区分代际 |
| Context Handle | 当前 Client 表内的非零 u32 | BackendContextHandle 在本实现里零扩展保存，销毁前检查本地归属 |
| task_sequence | 每个驱动 Context 独立计数，从 1 开始 | 驱动的任务表和完成记录 |
| BackendTaskId | 一台设备的 Backend 生命周期内唯一 | 同一打开实例内的 jobs_ 用 (Handle, sequence) 匹配该 ID，跨实例由表的生命周期隔离 |
| TaskToken | Runtime 内的 (context_id, generation, sequence) | TaskRecord 保存业务身份，Context 的 tasks 表按序号登记活跃节点，完成线程按 BackendTaskId 匹配设备上的流队首 |

例如 Context A、B 的首个驱动任务都叫 1，键分别为 (本次打开, A, 1) 和 (本次打开, B, 1)。先映射到不同 BackendTaskId，再路由到各自的 TaskToken。Runtime 的 Event 标记也占用 Runtime 序号，驱动序号不能代替它。

## 两处可能先到的完成

1. **驱动到 Backend**。先预分配 BackendTaskId、记录位置及映射存储，再触发 SUBMIT。用 Backend 内部短锁串行化提交和完成记录的身份解析。提交成功后在释放该锁前补齐驱动序号并发布映射。不可在此锁内阻塞 poll/read。即使唯一 dispatcher 已从 fd 读出记录，也要在取得该锁后才能查映射。失败撤销候选，不写 out_id。已接受后禁止因分配失败丢弃身份。
2. **Backend 到 Runtime**。Runtime 先登记 TaskRecord 并保活资源。[当前 Runtime](../../../src/runtime/runtime.cpp) 的 scheduler 在提交与写入 backend_id 之间持有每台设备自己的 routing_mutex，dispatcher 也经此锁消费。沿用 routing_mutex → Device 锁，调用 Backend 时释放 Device 主锁。先到的完成可以留在 dispatcher 的批次中等待发布。越过发布屏障仍无法匹配、错误 Context、非法终态必须报告故障并保留诊断，不能默默跳过或假定成功。

## 通知、确认与回收

每设备复用现有 CompletionDispatcher，一个 Client 只有这一个完成读取者。使用非阻塞设备 fd 加独立 eventfd 一起 poll，允许关闭唤醒。read 只按实际完整记录数解析，消费通知不删除查询记录。

内部后端结果确认操作为 `acknowledgeCompletion(BackendTaskId)`，CPU 为空操作，公开 API 不变。先查映射、校验终态，在 Device 锁内唯一更新 TaskRegistry 和配额，并保留一份待回收引用。之后在锁外确认，Kernel 后端按保存的 Handle 和驱动序号 REAP。成功后释放映射和待回收引用。销毁 Context 要等所有确认结束。不要在 read 后立即 REAP，也不要把 REAP 失败解释为执行失败。CPU 保留原来的完成路径。

- SUBMIT 的 EAGAIN 表示未接受，保留 Runtime 原任务及配额，等待通知或限时唤醒后重试，不另造 TaskToken。确定性拒绝不重试。结果不明时禁止盲目重提。
- 非阻塞 read 的 EAGAIN 回到 poll，EINTR 重新检查停止条件和剩余期限。WAIT 超时不取消任务。设备失联时停止新接收，不能确认安全停止时保留引用并报告 BackendUnavailable。
- REAP 暂时失败进入有界重试，保持同一身份，不能重新上报完成。EBUSY 先重新核对终态。ENOENT 需要核实是否已有成功确认或合法销毁，否则报告映射异常。持续故障保留待回收记录并向关闭方报错。
- 关闭顺序为禁新建和提交，取消未派发工作，排空已接受任务，等待通知写入与回收确认，销毁 Context，停止调度线程，唤醒并退出唯一 dispatcher，最后释放 Client fd。不得靠其他线程 close 解除阻塞，也不得持 Device 锁等待 worker。现在 interruptPoll 写 eventfd，先唤醒 poll，再由 stop 等 dispatcher 退出。

## 四个确定性试验

| 场景 | 控制交错的方法 | 必须断言 |
|---|---|---|
| 早到完成 RT-10 | 测试闸门分别停在驱动返回后映射发布前、Backend 返回后 Runtime 发布前。确认读取者拿到记录再放行，随后跑 10000 次 NOP | 每次一个终态、一次归还、一次确认，未知 ID 故障可见 |
| 同序号双 Context | 两个 Context 各投首项，假驱动按 B、A 次序返回 sequence=1，另验 VM 真驱动的完成时间戳顺序 | 两个独立 BackendTaskId，各自命中正确 Token，结果和时间戳不串用 |
| 背压 SCH-08 / RT-13 | 固定闸门让首两次提交返回 EAGAIN，记录 token 和 pending，释放条件允许第三次接受 | 重试期间无新 Task 或驱动序号，无忙转，最终只有一次完成 |
| 回收失败 | 确认入口记录调用顺序，第一次模拟 EBUSY 再成功，另做持续 EIO 和未知 ENOENT | REAP 前终态已可查，重试无重复通知或额度归还，未确认时不提前销毁 |


## 跟着一个 NOP 读源码

第一次阅读建议同时打开 [Runtime](../../../src/runtime/runtime.cpp)、[后端](../../../src/backends/kernel/kernel_driver_backend.cpp)和 [Week 4 驱动](../../../driver/mini_accel_job.c)。NOP 表示不访问 Buffer 的空操作。程序看似没做运算，但排队、系统调用、后台执行、通知、回收都要经过。因为它可能极快结束，最适合暴露“还没记下号码就收到了结果”的问题。

```text
应用线程                调度线程                   内核与完成线程
Stream::submit
  validateLocked
  admitLocked
  返回 Task             schedulerLoop
                         选中 READY 的队首
                         取 routing_mutex
                         KernelDriverBackend::submit
                           预留 jobs_ 表项
                           ioctl(SUBMIT) ──────────→ ordered worker
                           填入驱动序号                写入完成 FIFO
                         发布 backend_id              poll 唤醒，read 取出记录
                         标为 Submitted              按 handle + sequence 查表
                         放开 routing_mutex           取 routing_mutex 和 Device 锁
                                                   finishLocked 发布终态
Task::wait 返回    ←──────────────────────────────── 唤醒 Task 和依赖
                                                   锁外 acknowledgeCompletion
Context::close 等待 ←─────────────────────────────── REAP 后释放 operations
```

图中左右两条线可以交错。后端读取线程可能先读到记录，等随后获取后端注册表锁时才看到对应条目。第二道保护由 routing_mutex 提供，拿到 BackendTaskId 的线程也必须等 Runtime 写完节点。两道保护分别覆盖两个映射窗口，不能只保留其中一道。

### 1. 应用拿到的 Task 表示什么

下面是 [公开测试](../../../tests/integration/test_runtime_kernel.cpp) 的简化读法，Get 是测试辅助函数，出错会打印状态后终止。

```cpp
Runtime runtime;
CHECK(runtime.initialize().ok());
auto device = Get(runtime.openDevice(BackendKind::Kernel));
auto context = Get(device->createContext());
auto stream = Get(context->createStream());
Command cmd{};
cmd.opcode = Opcode::Delay;
cmd.delay_ms = 200;
auto task = Get(stream->submit(cmd));
auto result = Get(task->wait(5000));
CHECK(result.state == TaskState::Completed && result.status.ok());
CHECK(context->close().ok());
CHECK(runtime.shutdown().ok());
```

`auto` 让编译器推导类型，`->` 访问指针所指对象的成员。`Command cmd{}` 用默认值建立请求，DELAY 的单位是毫秒。Task 是可查询的用户态对象。wait 等待 TaskRecord 的状态变化。这里没有每个应用线程都向内核发一次 WAIT 的做法，多个等待者共享同一个终态。超时后仍可用原来的 task 再等。

`validateLocked` 先检查设备能力和参数。Fill、Copy、VectorAdd 在 Kernel 同步返回 Unsupported，非法延迟返回 InvalidArgument。通过校验后，`admitLocked` 检查 pending、创建记录、加入 Stream 和 Context 表并建立依赖，成功才推进序号。Event 的 record 和 waitEvent 也会生成 Runtime 节点，但这些标记由调度器就地完成，不调用内核，不需要 REAP。

### 2. 在不同层分别看容量

| 所在位置 | 何时占用 | 何时释放 | 满时谁重试 |
|---|---|---|---|
| Context pending | 应用提交被 Runtime 接受 | Runtime 唯一终态 | 未接受时由应用决定 |
| 驱动 inflight 与设备额度 | ioctl 接受 | 内核 Job 终态 | Backend 返回 QueueFull，Runtime 保留节点 |
| 驱动通知位置 | 提交预留，终态变成未读记录 | read 成功 | 同上 |
| Backend 关联表 | SUBMIT 前临时预留 | 提交失败马上撤销，成功后等 REAP | 达到 1024 项上限时也回到 Ready |

`jobs_` 是按打开实例隔离的有界表，用线性查找匹配小规模在途任务。每个元素保存候选 BackendTaskId、句柄、驱动序号、是否已分发、是否等待重新回收。首个 ID 从 1 开始，0 保留，回绕后拒绝新提交。新实例启动前先退出旧读取者并清空旧表，fd 数字被复用也不会沿用旧任务。

以 pending=1 举例。第一个应用任务被接受，驱动却先后两次 EAGAIN。调度器把同一节点从 Dispatching 退回 Ready，等待容量通知或最多 10 毫秒后再试。此时应用再提交得到 QueueFull。第三次 ioctl 成功才发布 BackendTaskId。完成之后应用下一个合法任务拿到紧随原任务的序号。这里的 10 毫秒是重试等待上限，测试不会用它猜测其他线程何时运行。

### 3. 非阻塞 fd 为什么还能阻塞等待

O_NONBLOCK 控制的是 read。poll 可以先一直等待设备或停止事件变得可读，空闲时线程不需要循环检查。设备 fd 提供通知，eventfd 是另一条仅用来请求退出的内核计数器。停机线程向后者写入 1，poll 返回，读取者结束。写入停止事件不制造任何 BackendCompletion。

一次最多读取 32 条，每条 32 字节。比如请求 1024 字节只读到 96 字节，就处理 3 条。空读、非整条、未知状态、错误保留位、零时间戳、状态与错误码不一致、重复或陌生身份都会触发故障处理。已消费的同批有效记录仍先交给 Runtime，下一次轮询报告已锁存的故障。EINTR 或竞争造成的 EAGAIN 则回到 poll；限时轮询按单调时钟截止点计算剩余时间。

### 4. 锁和关闭顺序

| 保护手段 | 一次实际用途 |
|---|---|
| 后端生命周期锁 | 防止重新初始化与最终关闭相互穿插 |
| reader_ | 串行读取，保持设备 fd 和 eventfd 在 poll/read 期间有效 |
| 后端 mutex_ | 同步表项预留、发布、解析、回收和 Context 表操作。阻塞 poll/read 时不持有 |
| routing_mutex → Device 主锁 | 提交线程登记 BackendTaskId，完成线程查找已提交队首 |
| Context operations | 在发布任务终态前加一，确认操作完成后减一，阻止 close 抢先销毁 |

读者不拿着后端表锁去等 routing_mutex。调度器调用 Backend 前会释放 Device 主锁。完成线程在锁内写入 TaskRecord、移除活跃索引、减少 pending，锁外执行确认。Task 仍持有 TaskRecord，调用者可以在通知被回收后继续查询原结果。

### 5. 为什么完成成功后 close 还会失败

执行结果和驱动查询记录的回收是两个不同结果。`acknowledgeCompletion` 只对已分发的任务执行 REAP。每次确认最多尝试 3 次，EBUSY 先 QUERY 确认终态，EINTR、EAGAIN 和 EIO 做有界重试。未知 ENOENT 没有先前成功确认的依据，直接报告 InvalidHandle。失败时保留表项，Context 停止接收新任务，并记录首次回收错误。首次 close 将错误交给调用者。之后显式重试 close 时，后端只对保留项重试 REAP，全部成功才 DESTROY。不可通过重复发布 Task 结果来处理清理失败。

这里用的是同步、有界的回收尝试。持续故障需要调用者检查 close 或 shutdown 的返回值。任务已完成也不能据此推断 Context 已销毁。若通知通道本身已失效，Runtime 报告 BackendUnavailable，不把失联任务当作成功。

### 6. 如果调用者已经释放了 Context 怎么办

假设应用提交一个 NOP，任务成功了，但 REAP 持续返回 EIO。调用者看见 close 报错后离开函数，局部变量 Task、Stream、Context 都随之析构。Device 只保存 Context 的弱引用，最后一个强引用消失时，弱引用就无法再找到它。析构函数也无法向已经离开的调用者返回错误。因此，仅遍历仍然存活的 Context 不能证明驱动资源已排空。

后端有一份独立的句柄表。只有 DESTROY 成功后才从中删除句柄。Runtime 停止接纳新 Context、等待创建结束、关闭存活的 Context 之后，在停止任一设备线程前调用各后端的 `prepareShutdown()`。Kernel 后端在表锁下处理剩余句柄，复用显式关闭的检查与回收逻辑。没有收到终态确认的任务会阻止销毁。已经确认但回收失败的任务可以再尝试 REAP。

如果此时 EIO 仍然存在，shutdown 返回 IoError，保留 fd 和表项。故障恢复后再次 shutdown，可以完成 REAP 和 DESTROY，再唤醒 poll、等待线程退出并释放 fd。这个流程不会重新提交任务。应用应显式检查 shutdown 的返回值，Runtime 自身的析构函数无法把失败返回给调用者。

### 7. 如何看懂四个可控实验

[测试替身](../../../tests/integration/test_kernel_routing.cpp)只在 Debug 使用。测试为当前初始化线程注入一台后端，管道模拟驱动的可读事件。注册表、调度器、poll、BackendTaskId 匹配和确认重试仍走生产代码。假驱动不依赖 Linux UAPI 结构。每个 Gate 都用条件变量和谓词记住是否已放行，10 秒超时仅用于识别卡死。

- **early**。在 SubmitJob 返回前要求 ReadRecords 已读到通知，在后端 submit 回到调度器前要求 pollCompletions 已生成映射结果。若把 read 放在提交持有的同一把锁里，第一处会卡住。另送一条没有注册过的记录，验证故障可见。
- **reverse**。等待两个 Context 各自的首项都提交，再手动发送 B 的记录。B 可等待成功，A 的零超时等待必须仍然超时。发送 A 后分别核对 201 和 301 两个测试时间戳。这两个数是人为输入，不能用于性能分析。
- **pressure**。前两次返回 EAGAIN，第三次进入驱动前停住，检查 Backend 尚未消费序号、原 Task 仍为 Ready、唯一 pending 名额仍在。放行后检查原 token 和下一个序号。
- **reap**。在回收入口暂停，直接查询 Task，必须已完成。然后分别返回一次 EBUSY、持续 EIO、未知 ENOENT。后两种错误在恢复前不能销毁 Context，恢复后同一 Task 仍然只有原来的执行结果。另一次持续 EIO 试验释放所有子对象，确认首次 shutdown 仍会报告错误。清除故障后重试成功，提交和销毁各一次。

**自测**　如果先 REAP 再写 TaskRecord，写入失败时还能靠什么恢复结果？如果只按 sequence 匹配，两个 Context 的第一条记录会怎样？若等待线程从未获知停机请求，join 为什么无法返回？分别回看确认顺序、双键匹配和 eventfd 的作用。
