# Day 6 在并发和关闭时保持对象有效

## 先分清谁拥有谁

```text
打开文件 file ── private_data ── Client
                                ├─ 通知环形数组（保存值）
                                └─ Context 表
                                    └─ jobs 表 ── Job（内嵌 work、done）
                                                   ↑
                                           WAIT 暂时增加引用
```

图上的箭头不都代表同一种引用。理解寿命时，要问“谁能删掉对象，删之前要等什么”。

- file 的引用和操作表的 THIS_MODULE 保护正在使用的模块。dup 与 fork 可能让同一打开实例仍然被引用，最后一个文件引用消失才进入 ma_release。
- Client 持有 Context 表。提交从预留到完成都占用 inflight，显式 DESTROY 检查这个数，非零就拒绝。因此正常执行中，Job 可以借用 Context 和 Client 的指针。最终关闭走另一条路径，先同步所有工作再释放所属对象。
- Job 建立时有一份注册表引用。未到终态不能 REAP。等待者在锁内执行 kref_get，解锁后睡眠。即使终态刚发布就被另一个线程 REAP，等待者持有的引用仍可让它读取终态字段。最后 kref_put 才可能真正释放内存。等待者在解锁后不再查原 Context。
- 通知记录中只存数值，没有指向 Job 的裸指针。正常销毁 Context 后已产生的通知仍可读。Client 最终关闭时则一并丢弃未读记录。

## 关闭时的两种竞争

打开 [ma_release](../../../driver/mini_accel_main.c) 和 [ma_drop_jobs](../../../driver/mini_accel_job.c)。先在 Client 锁内置 closing，随后放开锁。最后一次 release 到来时，普通文件操作已结束，但后台线程可能还在执行。

| 关闭与 worker 谁先取得锁 | 结果 |
|---|---|
| worker 已标为 RUNNING | 让模拟延迟执行完，关闭路径同步等待回调返回 |
| 关闭先设置 closing | 排队项可能被 cancel_work_sync 摘除，也可能已由 worker 取走，后者看到 closing 会自行取消 |

`cancel_work_sync` 成功取消排队项时，关闭路径负责调用 ma_finish 生成取消结果。若 worker 已经接手，由它完成状态更新。共同的终态检查防止重复归还。即使最终关闭会丢弃通知，仍先完成计数和状态清理。

`flush_work` 等待工作执行结束，已排队的操作仍有机会运行。`cancel_work_sync` 尝试取消尚未开始的项，并同步已在运行的回调。两者都可能等待。**不能拿着 Client 锁调用同步取消**，否则关闭线程等 worker 返回，worker 却等同一把锁，谁也无法前进。模块卸载时 destroy_workqueue 清理队列，再移除设备注册资源。

## 如何从测试判断行为

1. [Concurrent](../../../tests/integration/test_kernel_async.cpp) 使用四个 std::thread，每个提交 250 个任务，并查询、等待、回收。`[=]` 按值捕获 fd 和 Context 数字，四条线程实际操作同一个 Client。join 等待线程结束。先积累 1000 条未读记录，再补 24 条。满时下一次提交必须失败。读出第 1 条后提交 1025，随后按每批最多 73 条检查序号连续性、返回字节数和时间戳，最后检查队列为空。
2. DeviceCapacity 让一个 1000 毫秒 DELAY 暂时占住 worker，在 16 个 Context 各投 16 个任务。另一个独立打开的 Client 仍有本地额度，却拿不到第 257 个设备位置。全部完成后它第一次成功提交的序号必须为 1。还要核对原来的 256 条通知顺序。
3. CloseRunning 先提交一项 500 毫秒 DELAY 和 15 项排队工作。通过有截止时间的 QUERY 确认首项 RUNNING、末项 QUEUED 后关闭 fd。卸载日志应出现 active=0、canceled=15、live_contexts=0。这里的查询循环仅用于观察特定测试状态，正常应用通过 WAIT 或 poll 等待。
4. Errors 中的子进程独立 open，使用父进程的 Handle 请求查询和提交，均应失败。子进程自己创建 Context 后可以正常完成任务。父进程随后还可查询自己的任务。

**测试边界**　设备满载和关闭测试需要在模拟延迟结束前完成准备，极慢或被长时间暂停的虚拟机可能错过观察窗口。应检查失败时实际状态，不能用固定 sleep 代替状态检查。压力测试能发现真实交错中的错误，不能证明所有交错都安全。
