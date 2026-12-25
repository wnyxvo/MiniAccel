# 第二课 在纸上跑一次异步任务

[上一课，C++ 和控制路径](source-walk.md) · [下一课，模拟面试](interview.md) · [锁与回收规则](async-design.md)

这次用 [Async 测试](../../../tests/integration/test_runtime_kernel.cpp#L97) 做主线。先遮住测试里的 CHECK，预测每个 Task 的编号和最后的确认次数，再看代码。面试时能算对这个例子，比背出五个结构体的定义更有用。

## 1. 一道贯穿全课的题

创建 Context A 和 B。在 A 的流 S1 提交 200 ms 的 DELAY，等它进入 Submitted，再在 B 的流 S2 提交 NOP。两者完成后，在 S1 上记录 Event，让 A 的另一条流 S3 等它，再在 S3 提交 NOP。期间没有其他提交。

**问题**　应用得到几个 Task？Runtime 准入几次？驱动收到几个 Job？为什么 A 最后一个 NOP 的两种序号不同？

| 操作 | Runtime 序号，按 Context 计 | 驱动序号，按驱动 Context 计 | 返回给应用的 Task | 需要 REAP |
|---|---|---|---|---|
| A，S1 提交 DELAY | A 1 | A 1 | 有 | 有 |
| B，S2 提交 NOP | B 1 | B 1 | 有 | 有 |
| A，S1 记录 Event | A 2 | 无 | 无 | 无 |
| A，S3 等待 Event | A 3 | 无 | 无 | 无 |
| A，S3 提交 NOP | A 4 | A 2 | 有 | 有 |

答案是 3 个应用 Task、5 次 Runtime 准入、3 个驱动 Job。测试直接检查两条首任务的 Token、Context ID 和关闭后的 A 两次、B 一次确认。表中 A 4 和驱动 A 2 由下面的代码推导，不能说串口打印了这两个号码。

**再往下问一步**　A 和 B 的驱动序号都是 1，谁知道记录属于谁？在同一打开实例中，后端按 `(context_handle, task_sequence)` 匹配 Job，得到设备内部 BackendTaskId。完成线程再到这台设备的各 Stream 队首寻找该 ID。最终更新的 TaskRecord 带有 `(context_id, generation, sequence)`。客户端范围由后端持有的文件实例和本次打开期间的表隔离，Job 中没有额外的 Client 代际字段。

## 2. 从应用线程到调度线程

### 2.1 一次成功的准入为什么要分好几行

在 [Stream::submit](../../../src/runtime/runtime.cpp#L1030) 找到 `lock_guard`。沿着 [validateLocked](../../../src/runtime/runtime.cpp#L339) 和 [admitLocked](../../../src/runtime/runtime.cpp#L273) 往下走。函数名中的 Locked 提醒调用方已经持锁，函数自身不会再锁同一把互斥量。

假设 A 还没提交过任务，pending=0、next_sequence=1。执行顺序如下。

1. 校验能力、参数和资源归属。把 VectorAdd 发给 Kernel 会在这里返回 Unsupported。既没有后端调用，也不会创建 Task。
2. 检查关闭、通道故障、pending 限额和序号耗尽。读取候选序号 1，尚未对外消耗它。
3. 构造 Node 和 TaskRecord，复制命令和需要保活的资源，记录流尾与显式依赖。这里有可能发生内存分配失败。
4. 先放入 Stream 队列，再登记到 `ctx.tasks`。若第二次插入抛异常，先 pop_back 撤销队列尾。否则调度器以后可能执行一个调用者根本没拿到的任务。
5. 状态进入 WaitingDependencies，pending 变 1、next_sequence 变 2，更新流尾并交出 Task。锁让其他遵守协议的线程看不到中间的半成品。

**面试陷阱**　把 next_sequence 换成原子自增就够了吗？原子操作只解决分配一个整数的竞争。队列、索引、流尾和配额之间的一致性仍未解决。若先自增再发现队列满，还会给同步拒绝留下序号空洞。

### 2.2 两个状态机有什么区别

打开 [Node::Phase](../../../src/runtime/runtime.cpp#L80) 和 [TaskRecord::transition](../../../src/core/task_state.cpp#L51)。前者帮助调度器决定下一步做什么，后者是应用可以观察的任务状态。

| 时刻 | Node 内部阶段 | Task 查询结果 | 谁推动它 |
|---|---|---|---|
| 已接收，等前驱 | Waiting | WaitingDependencies | 应用提交线程 |
| 前驱都成功 | Ready | Ready | schedulerLoop |
| 释放主锁，正在调用后端 | Dispatching | Ready | schedulerLoop |
| 后端明确拒绝，稍后重试 | Ready | Ready | schedulerLoop |
| 后端成功，已登记 ID | Submitted | Submitted | schedulerLoop |
| 通过后端完成通知结束 | Finished | Completed、Failed 或经确认的 Canceled | completionLoop |

表中状态按锁保护下的稳定观察点列出。marker 可由 Ready 直接完成。未下发节点还可能因关闭取消，或因前驱出错而 Failed。内核的 RUNNING 也不会自动变成公开 Task 的一个新状态。

**为什么需要 Dispatching？** 后端提交期间要释放 Device 主锁。如果其他逻辑仅凭 Ready 判断“还没发出去”，就可能在 ioctl 已被内核接受时把它当作可取消任务。内部阶段记录正在交接，外部状态只在已知结果后推进。沿 [schedulerLoop](../../../src/runtime/runtime.cpp#L522) 搜索 Dispatching、QueueFull 和 Submitted 验证。

### 2.3 Event 到底让谁等待

```text
S1   DELAY ──→ record 标记 M1 ──→ 下一项
                       │
S3                     └──→ waitEvent 屏障 W1 ──→ NOP
```

箭头表示左侧是右侧的前驱。每条流只调度队首，跨流由依赖边关联。`Event::record` 在 S1 尾部准入 M1。`Stream::waitEvent` 把当前 M1 的强引用放进 W1 的依赖，调用线程成功插入屏障后就能继续。`Event::wait` 则取出当前 marker，在锁外等待这个 marker 的 TaskRecord，调用线程可能阻塞。见[三个入口](../../../src/runtime/runtime.cpp#L986)。

假设在 W1 插入后又 record 得到 M2。Event 的当前指针改指 M2，W1 保存的引用仍指 M1。这是等待旧代不会被新一代延长的原因。Event 的代数和 Runtime 重新初始化的 generation 分属不同对象。

**为什么依赖不会形成环？** 同一 Context 中，admitLocked 要求前驱的序号严格小于新节点的序号。沿前驱方向走，每一步序号都严格下降，不能绕回原点。跨 Context 的 Event 会先返回 WrongContext，避免使用不同序号空间作比较。若前驱失败，调度器用 DependencyFailed 结束后继，避免继续执行依赖错误结果的命令。

## 3. 从 ioctl 走到 kworker

初学 Linux 时，先分清三种执行位置。调度线程进入 ioctl 后，驱动提交代码仍在这次系统调用的进程上下文中执行。queue_work 把后续工作交给内核工作队列。用户态另有完成线程，它可能睡在 poll 中，驱动不会直接调用用户态 C++ 函数。

### 3.1 内核怎样避免接下无法通知的任务

对照 [KernelDriverBackend::submit](../../../src/backends/kernel/kernel_driver_backend.cpp#L222) 和 [ma_submit](../../../driver/mini_accel_job.c#L130)。后端先预留 jobs_ 表项，再发 ioctl。驱动复制请求、校验保留位和命令，检查 handle 属于当前 Client。即使用户态已检查过，其他进程仍可绕过 Runtime 直接调用驱动，内核必须独立校验。

在 ma_submit 找 `submit_lock` 和 `client->lock`。前者串行化临时序号分配与返回，后者保护 Client 表和计数。驱动暂时放开 client 锁执行 copy_to_user，允许其他工作推进。此时临时 Job 已在 XArray 中，published 仍为假，查询看不见它。

- 写回用户内存失败时，驱动移除临时索引，回滚 inflight、reserved、history、全局活跃计数，释放 Job。last_sequence 没有前进，也没有 queue_work。
- 写回成功后才更新 last_sequence、设置 published 并排队。这让调用者能够用拿到的序号追踪已接受的工作。

### 3.2 用数字解释背压

设整个系统最初为空，只提交一个普通 NOP，不存在其他并发。每行表示这一步结束后的计数快照。容量定义见 [驱动内部头](../../../driver/mini_accel_internal.h)。

| 动作 | Runtime pending | Context inflight | Client reserved | Client ready | Client history | 后端 jobs_ |
|---|---:|---:|---:|---:|---:|---:|
| Runtime 接收，尚未派发 | 1 | 0 | 0 | 0 | 0 | 0 |
| 后端登记并成功提交，假定 worker 尚未开始 | 1 | 1 | 1 | 0 | 1 | 1 |
| ma_finish 写好通知 | 1 | 0 | 0 | 1 | 1 | 1 |
| read 取走完整记录 | 1 | 0 | 0 | 0 | 1 | 1 |
| finishLocked 发布结果，尚未确认 | 0 | 0 | 0 | 0 | 1 | 1 |
| REAP 成功且后端移除映射 | 0 | 0 | 0 | 0 | 0 | 0 |

**自己算一遍**　FIFO 共 1024 格。ready=1023、reserved=1，当前只有 1023 条可读记录，能再收一个任务吗？不能。剩下的格子已经承诺给在途的任务。完成时 reserved 减一，ready 加一，总占用保持不变。只有成功读取才释放通知空间。若只检查 ready，多个在途任务完成时就可能无处写结果。

另外还有每 Context 的 max_inflight、全局活跃上限 256、每 Client 历史上限 65536 和本后端最多 1024 条 jobs_。这些数约束不同阶段，不能相加当作吞吐量。驱动历史空间用尽会返回 ENOSPC，当前提交路径把 EAGAIN 作为可重试背压。不要假设所有资源错误都能无限重试。

### 3.3 worker、poll、read、REAP 分别完成什么

1. [ma_execute](../../../driver/mini_accel_job.c#L74) 从 work 找到外层 ma_job。DELAY 的 msleep 在 client 锁外执行。若睡眠时持有它，同一个 Client 的查询、提交和读通知都会受到阻塞。当前 `alloc_ordered_workqueue` 有序执行，8 条 Stream 不代表 8 个内核任务并行计算。
2. [ma_finish](../../../driver/mini_accel_job.c#L45) 在 client 锁内检查 done，更新状态、写 FIFO、变更计数。complete_all 唤醒该 Job 的内核等待者，wake_up_interruptible 通知等待 Client 可读的线程。两种等待对象不同。
3. [ma_poll](../../../driver/mini_accel_job.c#L304) 先登记等待队列，再检查当前 ready。若先检查为空、随后才登记，完成通知可能恰好落在中间。poll 返回可读表示有机会读取数据，不能替代实际 read。
4. [ma_read](../../../driver/mini_accel_job.c#L319) 返回字节数。环形 FIFO 到物理尾部时可能只复制连续的一段。拷贝成功才移动 head、减少 ready。用户态 [ReadRecords](../../../src/backends/kernel/kernel_driver_backend.cpp#L267) 每批至多 32 条，按实际字节数解析，拒绝残缺记录。
5. [pollCompletions](../../../src/backends/kernel/kernel_driver_backend.cpp#L306) 检查身份、终态、时间戳和结果，设置 delivered。再由 [completionLoop](../../../src/runtime/runtime.cpp#L653) 确认队首、发布终态、锁外回收。驱动 [REAP 分支](../../../driver/mini_accel_job.c#L268) 才移除查询记录并归还 history。

现在能解释为什么 `O_NONBLOCK` 和阻塞 poll 可以同时使用了。fd 暂时无数据时，read 可以立即给出 EAGAIN。poll 负责让线程睡到设备可读或停机用的 eventfd 有信号。这样空闲时不用不停 read，关机时也有明确的唤醒途径。

## 4. 面试白板题，为什么需要两把锁

先自己画一个失败时序。极快 NOP 的完成线程可能已经从 read 取到通知，提交线程还没有来得及在用户态写回驱动序号。内核执行正确，用户态却可能把合法完成当成陌生记录。即使解决这一点，后端返回 ID 与 Runtime 存入 Node 之间还有另一个窗口。

| 步骤 | scheduler 线程 | dispatcher 线程 |
|---|---|---|
| 1 | 放开 Device 主锁，持 routing_mutex，进入后端并持表锁 | 在 poll 中睡眠，未持表锁 |
| 2 | 预留 Job，发出 SUBMIT | 已能 read 到记录，尝试取得表锁 |
| 3 | 填好 sequence 和 BackendTaskId，释放表锁 | 取得表锁，解析记录，释放表锁 |
| 4 | 仍持 routing_mutex，重新取得 Device 主锁，写 Node ID 和 Submitted | 等待 routing_mutex |
| 5 | 释放 routing_mutex，随后释放或在等待时让出 Device 主锁 | 依次取得 routing_mutex 和 Device 主锁，匹配队首并完成 |

**反例一**　让 dispatcher 拿着后端表锁阻塞在 poll。空队列时它等第一份通知，而 scheduler 拿不到表锁，连第一次 SUBMIT 都发不出去。

**反例二**　让 scheduler 拿着 Device 主锁等待 routing_mutex。dispatcher 已持 routing_mutex，又需要 Device 主锁。二者互等。因此遇到两个锁都要拿的路径，按 routing_mutex → Device 主锁获取。代码里先取得主锁选任务，再明确解锁，正是为了断开反向等待。

**反例三**　只用 sleep 给提交线程“留足时间”。线程调度和机器负载都能改变实际交错。读 [Early](../../../tests/integration/test_kernel_routing.cpp#L175)，在测试替身里找 consumed 和 resolved 两个 Gate。前者要求 read 已发生，后者要求后端解析已发生。Gate 通过谓词记录事件，超时用于报卡死。这样才能反复制造两个窗口。

## 5. 任务成功了，为什么还要等关闭

把 [finishLocked](../../../src/runtime/runtime.cpp#L472)、[TaskRecord::wait](../../../src/core/task_state.cpp#L145) 和 [closeContext](../../../src/runtime/runtime.cpp#L752) 排成三列。

- 发布终态前，完成线程持有 Context 强引用，并增加 operations。finishLocked 清任务索引、出队、减少 pending，推进 TaskRecord 并通知等待者。
- 等待线程通过谓词检查终态。若结果已先到，谓词第一次检查就为真。若发生虚假唤醒，谓词仍为假，线程继续等待。条件变量负责通知，真正可重复查询的事实存在 TaskRecord 中。
- 此时应用可能已经从 wait 返回。关闭线程即使看到 pending=0，仍需等 operations=0。完成线程释放 Runtime 锁后做 REAP，记录错误或确认成功，再减少 operations 并通知关闭线程。

**为什么不让最后一个 Buffer 在锁内析构？** 查看 `refs.swap(node->buffers)` 和 [BufferState 析构](../../../src/runtime/runtime.cpp#L817)。最后一个 shared_ptr 被清掉时，析构代码会同步运行，可能再次获取 Device 主锁。把引用转移到局部容器，解锁后再 clear，可以避免同一线程重入普通互斥量。这是 CPU Buffer 的例子，当前 Kernel 后端没有 Buffer 服务。

最后合上代码。从“应用已经拿到 Completed”开始，说明为什么历史表可能还非空，为什么 close 能失败，为什么不能重发原命令。答不全时回看上面的计数表和[关闭失败后的恢复](async-design.md)。
