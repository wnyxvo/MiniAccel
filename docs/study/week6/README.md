# 从异步提交到最后一次 munmap

MiniAccel 用两个软件后端练习异步 Runtime 与 Linux 字符设备。读代码时可以沿着两条路径走。任务路径关心哪个操作可以执行、完成应该交给谁。内存路径关心谁还持有引用、何时可以退还额度。两条路径都通过 Context 关闭协调。

```mermaid
flowchart TD
  app[应用线程] -->|Stream::submit| admission[validateLocked / admitLocked]
  admission --> queue[Stream FIFO + Context tasks]
  queue --> rr[DeviceState::schedulerLoop]
  rr --> cpu[CpuBackend + ThreadPool]
  rr --> kb[KernelDriverBackend]
  kb -->|SUBMIT_TASK| job[ma_submit / ordered workqueue]
  job -->|ma_finish| fifo[Client completion FIFO]
  fifo -->|poll + read| kb
  cpu --> completion[DeviceState::completionLoop]
  kb --> completion
  completion -->|finishLocked| terminal[TaskRecord + waiters]
  completion -->|锁外 REAP| kb
  app -->|Context::allocateBuffer| mem[KernelDriverBackend::allocateBuffer]
  mem -->|ALLOC_BUFFER| region[vmalloc_user]
  app -->|Buffer::map| vma[ma_mmap]
  vma -->|remap_vmalloc_range| region
```

## 跟一笔提交

1. 在 [runtime.cpp](../../../src/runtime/runtime.cpp) 看 Stream::submit。设备主锁保护参数检查、Context pending、流尾和 tasks。admitLocked 先构建对象，入队后若登记失败就回滚队尾。只有成功才增加 next_sequence 和 pending。TaskToken 的三个字段是 Runtime 分配的 Context ID、代际和 Context 内序号。
2. 每条流只能推进队首。Event::record 创建 marker，waitEvent 绑定当时的 marker，重录只改变以后看到的对象。新节点的前驱序号必须更小，所以两条流交替等待旧快照不会形成环。未记录的 Event 不能当作指向未来的边。
3. schedulerLoop 轮询流，对依赖失败传播 DependencyFailed，对未派发的关闭任务执行取消。marker 不进入驱动。普通任务标记 Dispatching，释放主锁，拿 routing_mutex 后调用 Backend。若后端 QueueFull，原节点退回 Ready，10 ms 条件等待可被通知提前唤醒。
4. [kernel_driver_backend.cpp](../../../src/backends/kernel/kernel_driver_backend.cpp) 将 BackendTaskId 与同一 fd 下的驱动 Context Handle、任务序号配对。两个 Context 都能有 sequence 1。不能只拿序号匹配，也不能把 Runtime 的 marker 序号当作驱动序号。
5. [mini_accel_job.c](../../../driver/mini_accel_job.c) 的 ma_submit 为终态通知预留容量。ma_execute 所在的 ordered workqueue 一次执行一笔，流之间没有 API 层隐式依赖，但长 DELAY 会阻塞其后入队的其他流。ma_finish 将预留槽变成完成记录。read 消费通知，REAP 删除查询历史。
6. completionLoop 取回批次后依次拿 routing_mutex 和设备主锁。快速完成即使先被 read，也要等调度线程发布 ID 后才能进入匹配区。finishLocked 推进唯一终态，锁外释放 Buffer 强引用。Kernel 路径先增加 operations，退出两把锁再 REAP。wait 已成功时，close 仍可能等待 REAP 或报告清理失败。

## 跟一个映射

```mermaid
sequenceDiagram
  participant A as 原生应用
  participant C as Client / Context
  participant B as ma_buffer
  participant V as VMA
  A->>C: ALLOC，预留个数和页对齐字节
  C->>B: vmalloc_user + 初始引用
  C-->>A: 写回 Handle 与字节 offset，发布后返回
  A->>C: MAP_SHARED
  C->>B: 持锁查 token 并 get
  C->>V: remap 内部偏移 0，转交查找引用
  A->>C: FREE
  C->>B: 撤销查找并 put
  A->>V: 原映射继续读写
  A->>C: DESTROY
  C-->>A: EBUSY
  A->>V: 最后一次 munmap
  V->>B: close / put
  B->>C: vfree 后归还计费和 Context 计数
  A->>C: DESTROY 成功
```

[mini_accel_buffer.c](../../../driver/mini_accel_buffer.c) 用每 Client 至多 64 项的链表查找。设备级单调计数器只分发 ID，不参与权限校验。client->lock 保护 Context 存活计数、配额和可查对象，分配时再取 ids 锁。预留时就阻止 Destroy，写回失败不复用标识。用户拷贝、页映射及可能触发最终释放的 put 都在 Client 锁外。首次映射直接转交查找引用，fork 与拆分由 vm_ops.open 增加引用。VMA 还持有 file，所以 close(fd) 后 .release 可能尚未运行。

原生 FREE 与公开 API 的 Busy 场景有区别。公开 API 保存逻辑长度，后端按系统页大小计算映射长度，重复 map 共享同一地址，最后一次 unmap 才调用 munmap。closeContext 禁止新准入并等待 pending 和 operations，仍有映射就返回 Busy。unmap 失败会恢复计数，最后一个包装对象析构时 abandonBuffer 会把清理失败留给 DestroyLocked 重试。后端互斥锁串行化 fd 与登记表操作，读取线程等 poll 时释放此锁。长期系统调用失败仍须检查关闭返回值。

[示例](../../../examples/kernel_buffer.cpp) 由应用写入 4097 字节后重映射验证。NOP、DELAY 没有 Buffer 参数。syncToDevice 与 syncFromDevice 只检查生命周期，无 DMA、缓存维护或硬件加速。

## 证据与阅读顺序

先看[验收矩阵](acceptance.md)，再按[基准方法与对照](../../../benchmarks/README.md)检查完成查找的改动与代价。[讲解和调试练习](interview.md)提供按时间组织的演示。阶段性记录及所有权表见[进度](progress.md)。

## 为什么保留原完成分发

|路径|锁内做什么|证据|
|---|---|---|
|A，最终保留|每条完成依次拿 routing_mutex、device.mutex，扫描弱引用，核对 Submitted 队首的 BackendTaskId|无需额外索引，查找随流数增长|
|B，已撤下|发布时放入 1024 个桶之一，冲突用 Stream 内预置的弱引用链接。命中仍核对队首，先摘链再结束任务|64 流诊断扫描数下降，正式吞吐只赢 3/5 轮，32 流平均退化|
|B2，已撤下|沿用 A 的查找，在一批里复用两把锁，最多 32 条。遇到 Buffer 销毁或 Kernel 确认立即离开锁区|64 流吞吐只赢 1/5 轮，32 流 P99 退化|

B 里的桶数对应两个后端各自的 1024 个完成槽。CPU 已经读走的一批也可能尚未匹配，槽数无法保证无冲突。链路在 Stream 创建时就存在，每条流最多一个已提交队首，不会在后端接受后因分配失败丢任务。QueueFull 和提交失败不登记。反序测试强制制造 ID 1 和 1025 同桶，再先取出较早的记录。最终代码仍保留这个测试，在 A 上验证间隔较大的合法 ID 同样能准确路由。
