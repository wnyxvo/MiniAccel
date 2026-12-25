# Week 4 从提交任务到收到完成通知

上周程序调用一次 ioctl 就能得到设备信息。这周假设有一项需要 500 毫秒的工作。程序先取回编号，可以马上提交第二项工作，也可以关心某一个编号，或者等下一条完成通知。驱动使用 Linux 后台线程模拟耗时。这里没有物理加速器。

## 先跑一次，再沿着两条线读

先看[复现命令和串口输出](acceptance.md)。不熟悉文件描述符 fd、指针或结构体时，可以回看 [Week 3](../week3/README.md)。示意图中向下代表时间经过，左右代表不同执行者。

```text
应用线程                  驱动在调用线程内                  有序 worker
Submit(DELAY 500) ────→ 检查归属、预留、写回序号 1 ─────→ 取出 1，进入 RUNNING
Submit(NOP)       ────→ 接受序号 2，排在 1 后面             │
Query(2)          ←──── QUEUED                             │
Wait(1, 10 ms)    ←──── ETIMEDOUT                          │
poll(fd)          ────→ 等待可读                            │
                  ←──── 有未读记录 ←─────────────────────── 完成 1，接着执行 2
read(fd)          ←──── 取出记录，得到 Context 和序号
Reap(1)           ────→ 回收查询表里的 1
```

左线是 [C++ 测试 Demo](../../../tests/integration/test_kernel_async.cpp)。右线是 [C 驱动](../../../driver/mini_accel_job.c)。对照两边看，先回答一个问题：如果第一个任务已经完成，为什么应用还能再等它一次？

| 天 | 学完应能解释 | 建议在源码中搜索 |
|---|---|---|
| 1 | [ioctl 返回后谁在工作](01-workqueue.md) | ma_jobs_init、ma_execute |
| 2 | [先完成后等待为什么也能成功](02-wait.md) | ma_wait、ma_read |
| 3 | [谁能改变状态，为什么只完成一次](03-state.md) | ma_finish、ma_client |
| 4 | [如何用 poll 和 read 收到完整结果](04-poll.md) | ma_poll、Ready、ReadOne |
| 5 | [任务编号、准入、回滚和错误码](05-uapi.md) | ma_submit、ma_job_ioctl |
| 6 | [多线程、取消、关闭和引用寿命](06-close.md) | Concurrent、ma_drop_jobs |
| 7 | [实测证据与 Week 5 接口约定](acceptance.md) | scripts/run_week4_vm.sh |

**解题提示**　完成时有两份信息。查询表保留该任务的结果，直到 REAP 或 Context 销毁。完成队列另存一份值拷贝，直到 read 消费或最终关闭。重复 WAIT 使用第一份。即使先 REAP，第二份也能读到。
