# 从同步控制走向异步任务

以下是基于 [Driver Spec](../../specs/DRIVER_SPEC.md) 的下一阶段设计。本周没有实现这些任务命令。继续沿用 [UAPI v1](../../../uapi/miniaccel_uapi.h)，无需再设计一套命令号。

## 用一个延迟任务梳理接口

假设一个 Context 的 max_inflight 为 1。用户请求延迟 20 毫秒。提交成功后立刻提交第二个任务，如果第一个尚未结束，应得到 EAGAIN。第一次 WAIT 即使超时也不能自动销毁任务，用户仍能再次查询。

| 接口 | 建议内部行为 |
|---|---|
| SUBMIT_TASK | 校验 Client、Context、reserved、flags、操作码和延迟范围，返回任务 sequence |
| 有序 Workqueue | 从设备 FIFO 取出 Job，执行模拟 NOP 或 0 到 1000 毫秒 DELAY，不占用全局锁等待 |
| WAIT_TASK / QUERY_TASK | 按所属 Context 和序号查状态，WAIT 在条件满足或超时时返回 |
| poll / read | poll 报告是否可读，read 消费完整的 32 字节完成记录 |
| REAP_TASK | 删除终态查询记录，保留尚未被 read 的通知 |

设备队列管理等待执行的次序，Workqueue 提供在系统调用返回后继续运行的内核线程，Completion 记录负责告诉用户哪个任务结束及结果。FIFO 顺序不能保证多个 Context 间的公平性。

## 三个必须一起设计的时刻

1. **准入**。设备容量 256、Context 在途额度、每 Client 查询记录上限 65536 和通知槽位都要检查。每个 Client 的已预留加未读记录最多 1024 条。先取得引用和资源、预留通知位置，再分配序号。写回失败时撤销临时状态，不能让 worker 执行一个提交失败的任务。
2. **终态**。正常路径是 QUEUED → RUNNING → COMPLETED 或 FAILED。尚未执行的任务可转 CANCELED。用同一个受保护的终态转换处理执行结束、故障、取消。只有赢得转换的路径归还在途额度、把预留转成一条通知并唤醒等待者。等待者重新检查条件。read 和 REAP 应能按任一顺序调用。
3. **关闭**。存在在途任务、活跃 Buffer 或映射引用时显式 Destroy 返回 EBUSY。最后关闭时阻止新提交，取消未开始项，让已运行的延迟任务安全结束。异步任务需要保活 Client 和 Context，不能照搬本周 release 中直接释放 Client 的做法。等待 worker 前释放它需要的锁。

建议先用 KT-008/009 验证提交与消费，再覆盖通知槽位耗尽、WAIT 超时后重试、read 与 REAP 顺序互换、运行中关闭和取消竞争。Buffer/mmap 仍是规范 D2 的独立交付项，异步实验不能替代它。
