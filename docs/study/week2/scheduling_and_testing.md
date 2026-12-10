# Stream、Event、并发与测试方法

## FIFO 为什么不够

FIFO 只约束**出队**次序；多个 Worker 的执行时间不同，后出队的任务仍可能先完成。因此 Stream 不等于线程，也不是“把任务放进同一个 FIFO”即可：调度器只在 Stream 队首的前驱成功终态后派发下一项。不同 Stream 默认没有先后关系，允许多个 Worker 并发。

实现用 Device 级调度线程在可执行 Stream 之间轮询；CPU Backend 的 Worker 才运行 NOP、DELAY、FILL、COPY、VECTOR_ADD。另一个线程消费 Completion。调度器发现 Backend 暂时 `QueueFull` 时保留原 Task 和 Token，等待通知或有限时间后重试；Context pending 满则在 API 同步拒绝，不创建 Task。轮询机会不等于跨 Context 的严格公平或延迟保证。

TaskRecord 按单调时钟保存接受、就绪、Backend 提交、Backend 完成与 Runtime 终态时间；marker 没有 Backend 时间。Debug 测试读取这些时间，断言依赖前驱的终态不晚于后继的 Backend 提交。这里不输出性能数字，也不将 CPU 时间解释成硬件加速器性能。

## Event 是代际快照

`event.record(a)` 在 A 尾部接入不调用 Backend 的 marker；`b.waitEvent(event)` 捕获**调用时**的 marker 并在 B 插入 barrier。B 的后继依赖 barrier，而 barrier 同时依赖 B 原尾节点和捕获的 A marker。之后再次 record 创建新 marker，不改变旧 barrier 绑定的版本。未 record 的 Event 不可等待；跨 Context 的 Event 不可使用。Marker/barrier 也占 pending 和 sequence，因此不能绕过背压。

依赖边只指向同 Context 已接受、sequence 更小的节点。新节点插入前检查这一拓扑顺序；边只能由新到旧，故不可能形成有向环。前驱 Failed/Canceled 时，后继以 `DependencyFailed` 终结，不能提交 Backend。CPU 任务可能非常快，完成分发和提交到 Backend ID 发布之间使用单独的路由互斥锁；Backend 调用期间不持有设备注册表锁，完成在 ID 发布后消费，避免早到完成丢失。

## 锁与等待

Device 状态锁线性化准入、任务/依赖图和关闭状态。禁止持锁等待任务或调用 Backend；`map`/`unmap`/分配通过在途操作计数阻止 close 提前释放。状态机自己的锁保护查询与唯一终态。涉及多个 Stream 或可写 Buffer 的应用必须有清晰的依赖关系；固定 `sleep()` 并不能建立 happens-before。

## 有意义的测试

- `runtime_event` 提交 100 次同流写入，检查最后结果。Debug 测试钩子暂挂 Worker，并单独挂起 Delay：旧 generation 的 wait 和后继完成时，新 generation 仍被挂起；这不是依赖固定 sleep 碰巧通过。
- `runtime_lifetime` 让已提交任务停在可控位置，验证 Runtime 满额拒绝后 sequence 连续、两个 Stream 触发 Backend `QueueFull` 后以原 Token 重试、任务持有 Buffer、close 等待已派发任务并取消未派发任务，以及映射导致 `Busy` 后 unmap/重试。
- `runtime_failure` 在 Debug Backend 注入一次执行异常，检查原任务 Failed、Event/后继传播 `DependencyFailed`，以及后继并未修改 Buffer。钩子不进入 Release。
- `runtime_stress` 覆盖 1/2/4/8 个生产者 × 1/2/4/8 个 Stream，每生产者提交 32 个 NOP，断言任务完成、Token 不重复且无序号缺口。
- `runtime_fast` 验证 10,000 个快速 NOP 都有可等待的唯一 Token 和终态；这针对完成早于映射可见的竞态。
- `runtime_basic` 检查能力、跨 Context 对象、越界、别名拒绝和软件向量结果；`runtime_vector_add` 覆盖完整公开 API 调用链。

这些是指定场景的证据，不能代替正式 RT-01～13 的全部双 Backend 场景或 ST-001～12 的完整门禁。ASan 检查越界/UAF，UBSan 检查未定义行为，LSan 检查泄漏，TSan 检查数据竞争；四者与测试输入共同决定覆盖范围。运行环境不支持某工具时必须保留失败原因，不可改称通过。
