# Runtime 对象模型、内存与生命周期

## 从 API 到完成的实际路径

`examples/week2/runtime_vector_add.cpp` 使用 [公开头文件](../../../include/miniaccel/runtime.hpp)。各类的实现位于 [runtime.cpp](../../../src/runtime/runtime.cpp)：

```text
Runtime.initialize -> openDevice(Cpu) -> Device.createContext
 -> Context.createStream / allocateBuffer
 -> Stream.submit(Command)
    -> 校验能力、Buffer 归属、范围及 pending 配额
    -> 原子登记 TaskToken / TaskRecord 与 Stream 队列
    -> Device 调度线程选择一个就绪 Stream
    -> IBackend.submit -> CpuBackend 有界线程池执行
    -> pollCompletions -> 完成分发线程 -> Task 唯一终态
 -> Task.wait 或 Stream/Context.synchronize
 -> Context.close -> Runtime.shutdown
```

`Device` 表示逻辑设备及其能力；`Context` 是该 Device 下的资源、任务序号和额度的所有权域。一个 Device 可以建立多个 Context，从而隔离 Buffer、Event 与任务身份。Context 内可创建多个 Stream；跨 Context 的 Buffer/Event 会同步报 `WrongContext`。`Backend` 是执行和资源接口，不是应用的对象所有者；未来 Kernel Backend 应将本层接口映射到 UAPI，而不是将 ioctl 放进 Stream 或暴露给应用。

每个 Context 的任务身份为 `{context_id, generation, sequence}`。Context ID 在一个 Runtime 生命周期内单调分配，初始化新生命周期时 generation 变化。所有接受的 Command、Event marker 与 barrier 共享 Context 的 sequence；拒绝的非法请求及 `QueueFull` 不消耗 sequence。Backend 的 `BackendTaskId` 是另一套身份，不能当作公开 Token。

## Task、等待与错误

Command 是输入参数；Task 是成功接收后的状态及结果；Completion 是 Backend 对一个已派发任务的终态通知。状态变化受 `TaskRecord` 互斥锁保护，终态只能写入一次。`Task::wait(0)` 是即时观察，`UINT32_MAX` 表示无限等待；`Timeout` 只结束这次等待，不取消工作。`query()` 即使任务还未完成也返回当前状态。

Stream 的 `synchronize` 取调用瞬间的尾节点；Context 取各 Stream 当时的尾节点，用同一个超时预算等待，不把后来提交的任务算入本次快照。Stream 保存首个失败：即使尾节点只报告依赖失败，Stream 同步仍可返回最早的根因。正常错误经 `Status`/`Result<T>` 返回，而不靠日志代替。

## Buffer：句柄、映射和异步引用

1. `allocateBuffer(size, alignment)` 检查非零大小、对齐并创建 Context 所属的 Backend Buffer；默认 64 字节对齐。
2. CPU Buffer 可 `map()` 得到 host 可访问地址，配对 `unmap()`。多次 map 要多次 unmap。调用方负责同步对同一内存的并发访问；跨 Stream 写同一 Buffer 必须显式建立 Event 依赖。
3. 成功提交时 Task 保持 Buffer 强引用。调用者删除自己的 `shared_ptr` 只释放一个引用，任务终态和 Backend 停止访问之前不能回收内存。仅有 RAII 并不能自动保护异步任务，必须让任务也持有引用。
4. `Context::close()` 禁止新工作，取消尚未派发的节点，等待已派发工作终态；仍有映射时返回 `Busy` 并保持 Closing。此时允许 `unmap()`，之后可重试 close。已接受的 Task 仍可查询和等待。`Stream::close()` 同理只作用于本 Stream。
5. CPU 的 `syncToDevice`/`syncFromDevice` 是验证性 no-op，不做 DMA 或缓存维护。Demo 把主机数组写入映射 staging Buffer，再提交 Buffer 间 COPY、VectorAdd 和 COPY；这是 CPU 软件模拟，并非真实设备的 H2D/D2H。

Context 析构会尝试关闭，但返回值无法从析构函数取回；应用需要处理错误时，应显式调用 `close()` 并处理 `Busy`。若仍映射，不能把原始地址当作在所有对象释放后仍有效的资源。

## 检查点

- 为什么 Context 关闭不能立即 free？Worker 可能仍访问 Buffer；先禁止提交并排空，才能释放其持有的底层资源。
- `shared_ptr` 是生命周期工具，不提供内容访问的同步；共享可写 Buffer 还需要 Stream/Event 或应用自己的同步。
- 为什么 Backend 分层？任务模型、顺序和错误传播无需知道 ioctl；不同 Backend 必须公开真实能力，不支持的操作同步报 `Unsupported`，不可静默切换 CPU。
