# 面试讲解卡

## 90 秒

MiniAccel 把一次异步提交从 C++17 API 一直跟到 Linux 字符设备。CPU 模拟器能跑 VectorAdd，内核用有序工作队列模拟 NOP 和 DELAY。两者共用 Stream、Event 和 Task。先演示 CPU 结果，再看客体中的共享映射。我会重点解释两个很容易弄混的时刻。第一，任务已经完成时，Runtime 可能仍在驱动里回收查询记录，所以关闭需要等待。第二，FREE 撤销了 Handle，已经建立的 VMA 仍能读写，配额要等最后一个引用释放才归还。原生测试会在这个窗口验证 Destroy 返回 EBUSY，公开 API 示例则演示先 unmap 再重试 close。最后我会用相同负载展示完成查找实验，把扫描次数、实际吞吐和尾延迟分开报告。

## 5 分钟

|时段|操作和讲法|
|---|---|
|0～1 分钟|运行 runtime_vector_add。输入、软件拷贝、计算和读回按流内 FIFO 排序。CPU 用线程池，Kernel 能力位只允许两种模拟命令。|
|1～2 分钟|打开 runtime.cpp 的 admitLocked。用非法参数、前端 QueueFull 和后端 EAGAIN 讲三个准入分支。前两个同步拒绝，第三个保留已登记的 Token。|
|2～3 分钟|沿 schedulerLoop、ma_submit、ma_finish、completionLoop 走一遍。给两个驱动 Context 各发第一笔任务，再让第二个先完成，说明为什么路由键里要有 Context。|
|3～4 分钟|看 kernel_buffer 和 test_kernel_mmap。对比公开 API 保留映射导致 Busy，和原生 FREE 后 VMA 仍活着。指出第一次 mmap 取引用的行、拆分触发的 open 和最终 vfree。|
|4～5 分钟|打开[性能报告](../../../benchmarks/README.md)。先报环境与总完成任务数，再展示单流和多流、均值与波动。解释为什么不能跨内核和用户态时钟相减。|

## 常见追问

1. **两个 open 能互用 token 吗？** 每次 open 有独立 Client，查找只在本 Client 内。设备级单调分发避免两个 Client 的已分配 token 撞号。dup 共享 file。
2. **Handle 是地址吗？** Handle 和页号都来自计数器，用户只拿到整数。ma_mmap 用页号查找，remap 的对象内偏移从 0 开始。
3. **为什么逻辑大小和映射长度不同？** Linux 可先按页取整。公开 size 仍限制访问语义，驱动只看得到 VMA 的实际范围。不能靠这个协议保护最后一页内逻辑尾部的填充字节。
4. **FREE 为什么不能立即退额度？** 否则不断分配、映射、释放 Handle 就能无限保留页。最终 put 后 vfree，才扣除计费大小。
5. **用户写回失败怎么处理？** 预留计数先阻止 Destroy，copy_to_user 前对象不可查。失败走同一最终释放路径，不回退可能已部分写回的 ID。
6. **close(fd) 后能否立即卸载？** VMA 还可能持有 file。最后一次文件引用释放才会进入 .release，fd 数量不能替代引用计数。
7. **为什么不在设备主锁下发 ioctl？** ioctl 可能阻塞，完成线程又要拿主锁。Runtime 用 operations 跨越锁外工作窗口，发布 ID 用 routing_mutex 串行化。
8. **早到完成会丢吗？** 先登记 Task，再提交。dispatcher 可以先读完记录，但只有发布 BackendTaskId 后才能进入匹配区。未知和重复记录触发故障，不能猜测归属。
9. **一笔 Event 会产生几次 REAP？** marker 不发内核 Job，零次。实际下发的 Job 需要一次成功确认。重试可能有多次系统调用。
10. **Event 重录会修改旧依赖吗？** waitEvent 保存当时的 marker 引用。新边只能指向较小序号。等待未记录的 Event 会同步报错。
11. **多流一定并行吗？** 多流提供独立顺序。Kernel 的 ordered workqueue 串行执行，CPU 并行度还受线程池和在途上限约束。
12. **线程数增加时为什么看 P99？** 平均吞吐很难反映少数等待很久的任务。要同时看最早接受至最后终态的吞吐窗口、每笔 E2E 和同步拒绝数。
13. **还有哪些证据缺口？** 用户态 ASan 不能检查内核的 UAF。软件共享映射不验证 DMA 或硬件缓存一致性。未池化基线无法评价 trim。

## 三个调试实验

- **最后一个引用**。在隔离客体运行原生测试。在 ma_vclose、ma_buffer_release 和 ma_destroy 临时按 Buffer ID 打印计数，重新构建 Kbuild 和 functional 客体。跟踪同一对象的两次映射、fork、拆分和最后 unmap。只输出整数 ID，避免打印地址。诊断输出不用于性能计时。
- **早到完成**。Debug 构建后运行 `build/w6-debug/test_kernel_routing early`。在 Driver::SubmitJob 的 consumed.Wait 和 Driver::submit 的 resolved.Wait 处观察，读线程会先取走记录，然后等待 ID 发布。再运行 reverse 检查跨 Context 反序及同桶冲突。
- **热点**。在 A 和 B 的干净归档中各配一次 Release 并启用 MINIACCEL_SCAN_STATS，分别跑 1 和 64 流。比较标准错误中的 scheduler_visits 和 completion_visits。预热也计入诊断，正式计时另建关闭计数的目录。

## 简历候选表述

以下数字对应[验收矩阵](acceptance.md)的本轮运行，按自己实际参与的部分选用。

- 基于 C++17 实现双后端异步任务提交、跨流 Event 快照和完成回收，在 QEMU 中验证 8 流累计 10000 次 NOP 与 10000 次 REAP（RT-10）。
- 实现 Linux 字符设备 Buffer 共享映射与引用计费，验证 1000 次 Context 和 10000 次 Buffer 生命周期循环（KT-002～007、012）。
- 为快速完成、跨 Context 反序、背压和回收重试建立可控测试，在 Debug 下每场景连续运行 50 次，并以独立 Release 实验比较完成查找成本（RT-13、BM-01/06）。
