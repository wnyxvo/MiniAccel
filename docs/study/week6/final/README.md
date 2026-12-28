# MiniAccel 春招面试终版

本轮从 ef5333b 隔离开发，保留 A3 扫描算法，未取得稳定提速。运行代码冻结在 30e2b4429e96a59f8f53785b33b95e60f59fa091。后续只更新材料。项目为 C++17 Runtime 和 Linux 字符设备软件模拟器。

[性能与逐轮数据](performance.md) · [验收与证据](acceptance.md) · [进度](progress.md) · [历史 Week 6](../README.md) · [复现配对](../../../../benchmarks/README.md)

## CPU 完成记录归谁

```mermaid
flowchart TD
  A["CpuBackend::submit 持 mutex_ 校验和准备 Job"] --> B["Free → Reserved，inflight 加一"]
  B --> C{"ThreadPool::submit 入队"}
  C -->|拒绝或分配失败| D["归还原槽和额度，ID 与输出不变"]
  C -->|接受| E["Worker 执行或 failure 回调"]
  E --> F["complete 持 mutex_ 写入 Ready，inflight 减一"]
  F --> G["completion_cv_ 唤醒 Dispatcher"]
  G --> H["pollCompletions 先 reserve 再追加，Ready → Free"]
  H --> I["completionLoop 按 BackendTaskId 匹配"]
  H -->|排空后已停止| J["Closed"]
```

最终 A3 用 find_if 找空槽，any_of 检查就绪，再扫描计数、取出。已撤回的 C 改用空闲索引栈和发布顺序 FIFO，额外 2 × 1024 × sizeof(size_t)，64 位约 16 KiB 加容器与计数元数据。free + reserved + ready 等于容量，Worker 手里的 Reserved 保证环里必有位置。预留在工作可见前完成，快速 Worker 也需取得同一把锁。complete 不扩容，消费 k 项用 O(k)。跨流无按槽号排序的承诺，同流只发队首。

计算完成即归还 Context 在途额度，但槽仍是未读结果的唯一存储。一起释放会让下次提交覆盖结果。销毁 Context 后读槽无需重新访问 Context。shutdown_mutex_ 串行关闭，释放 mutex_ 后才 join，停止后仍能排空。C 对追加溢出先检查，reserve 成功才执行静态断言保证的无抛移动。分配失败仅源码审查，未确定性注入。最终扫描路径沿用原有 reserve 处理。

## 背压和确认

```mermaid
sequenceDiagram
  participant App as 应用
  participant S as DeviceState::schedulerLoop
  participant K as KernelDriverBackend
  participant D as mini_accel_job.c
  participant R as completionLoop
  App->>S: Stream::submit 准入一次，生成 Token 与 TaskRecord
  S->>K: routing_mutex 下 submit
  K->>D: SubmitJob 调用 SUBMIT_TASK
  D-->>K: EAGAIN
  K-->>S: 撤销 jobs_ 临时项，返回 QueueFull
  S->>S: 原 Node 从 Dispatching 回 Ready
  S->>K: 同一 TaskRecord 重试
  K->>D: SUBMIT_TASK
  D-->>K: 接受并分配驱动 sequence
  K-->>S: BackendTaskId
  D-->>R: poll/read 返回完成
  R->>R: 按 ID 匹配，发布唯一终态
  R->>K: 释放 Runtime 锁后 acknowledgeCompletion
  K->>D: REAP_TASK
  App->>S: Context::close 等待确认完成
```

read 消费 Client FIFO 记录，REAP 才删除驱动查询历史。等待 Task 返回时确认可能尚未结束，所以在 close 后核查计数。Debug 观察器在 initialize 所在线程一次性注入，仍调用基类真实 fd、SubmitJob、ReadRecords 和 Reap。调度线程用固定 33 项数组保存 TaskRecord 身份，关闭后与应用持有的 Task 对照。原 routing_pressure 仅验证替身重试。原 19 组把 pending 与 inflight 绑定且最多 8 个队首，无法覆盖全部驱动边界。

每周期独占 Client 与 Context，60 秒截止，每档最多五次取三次有效结果。原生两批各用 800 ms 队首和 D−1 个 NOP，分别探测 D+1 并完整排空。Runtime 用 900 ms 队首，确认 Submitted 后向其余流发独立 NOP，再统一等待并补一笔。实测查询上限为设备全局最多 64 Context、每 Context 最多 16 在途、全局 256。最大单周期 33 次成功提交远低于 FIFO 1024 和 Backend jobs_ 1024，且无其他设备负载。只计提交 ioctl 的 EAGAIN，排除 read、WAIT、未调用 ioctl 的拒绝和前端拒绝。

[Debug 周期原始计数](evidence/debug.csv)中，D=4 首周期 Token `1:1:5` 遭 7 次提交拒绝，重试成功后 BackendTaskId=14、驱动序号 14，读出 Completed 并确认一次。该周期 92 次真实提交尝试 = 17 次成功 + 75 次 EAGAIN。另两档首周期分别是 D=1 的 `1:1:2` 拒绝 22 次后序号 2，D=16 的 `1:1:17` 拒绝 5 次后序号 30。Token 和驱动序号分属不同命名空间。

## 90 秒讲解

我用 C++17 做了一个异步 Runtime，同一套 Stream、Event、Task 可以接 CPU 线程池和 Linux 字符设备。CPU 可以做向量加，内核只用有序工作队列模拟 NOP 和延时。最难验证的是应用拿到 Task 以后驱动还可能拒绝下发。这时调度器必须保留任务身份，等有额度再试。

我先看原压力矩阵，发现单流只有一个可下发队首，8 条流填不满 16 个在途槽。于是分两层验证。先在虚拟机用原生 ioctl 填满、拒绝、排空、再填满，然后用多个独立流追踪实际提交。比如第 5 个 Task 被拒 7 次，后来拿到驱动序号 14，只产生一条完成和一次确认。这样可以区分前端排队、驱动背压和历史记录回收。

最后我测试了预分配完成环。局部扫描确实减少了，但主组只赢六对，另一组退化超过门槛。我撤回算法，留下测试和原始数据。这里验证的是软件并发和资源管理，吞吐不能外推到芯片。

## 3～5 分钟演示

1. 约一分钟。仓库根目录执行以下命令，解释 CPU 示例如何通过 Buffer、Stream 和 Task 得到 1024 个元素的结果。没有构建目录时先执行 `bash scripts/run_week6_host.sh debug`。
2. 约两分钟。展示 D=4 首周期，按上图解释原 Token、序号、read 与 REAP。对照原生两次 EAGAIN 和完整额度回填。无需现场装载模块。
3. 约一分钟。展示 64/1 和 32/1 数据，说明主组胜轮、退化保护和撤回理由。最后指向验收表的长测和清零记录。

```bash
./build/w6-debug/runtime_vector_add
ctest --test-dir build/w6-debug -R '^(cpu_slots|routing_pressure)$' --output-on-failure
grep '^runtime,4,1,' docs/study/week6/final/evidence/debug.csv
grep -E '^\|(64|32)/1' docs/study/week6/final/performance.md
```

## 简历候选表述

按实际参与范围选用，能解释实现和复现数据后再使用。

- 参与 C++17 双后端异步 Runtime 开发，验证同流 FIFO、跨流 Event 和任务唯一终态，在 QEMU 字符设备上完成 8 流累计 10000 个 NOP 与 10000 次 REAP。
- 设计两层驱动背压测试，覆盖单 Context 最大在途 1、4、16 三档，追踪真实 EAGAIN 到原 Token 重试和唯一确认，Debug 下 18 个独立周期全部通过。
- 参与 Linux 共享映射与关闭路径验证，覆盖 1000 次 Context、10000 次 Buffer 生命周期以及 4097 字节映射、FREE 后 VMA 保活和 Busy 重试。

数字是累计量。每 Context 峰值上限 16，原生填满过 16 个槽。设备全局上限 256，未据此声称实测达到全局峰值。无真实芯片、DMA、Kernel COPY、硬件推理、生产安全或稳定提速结论。
