# Day 2 等待的是条件，唤醒只是提醒

## 先看两种顺序

假设读者要等第 7 个任务。最直观的错误写法是检查一次状态，发现未完成就直接睡眠。如果 worker 在检查之后、正式睡眠之前发出唤醒，读者可能永远等不到下一次唤醒。

正确方法需要一个能够留下来的条件。下面两条时间线都要成立。

```text
先等  读者登记等待 → 睡眠 → worker 写入结果并唤醒 → 读者再次检查 → 返回
后等  worker 写入结果并唤醒 → 读者发现条件已成立 → 直接返回
```

等待队列 Wait Queue 用来登记等某个条件的线程。Workqueue 接收待执行的工作。即使英文都带 queue，两边装的东西也不同。

## 本周有两个等待对象

**等指定 Job**　每个 Job 有一个 `struct completion done`。`init_completion` 初始化为未完成，`complete_all` 发布完成并允许所有等待者继续。`wait_for_completion` 是不可中断的基本等待方式。本实现用可中断版本，让程序可以处理信号。普通 `complete` 提供一次完成机会，多个线程反复等同一任务时不能只依赖一次 complete。这里每个 Job 独立创建，终态之后不会重新初始化 done。

| 用户传入 timeout_ms | 内核动作 | 未完成时的结果 |
|---|---|---|
| 0 | completion_done 立即检查 | EAGAIN |
| 1 到 UINT32_MAX−1 | 毫秒换算为 jiffies 后限时等待 | ETIMEDOUT |
| UINT32_MAX | 可中断地一直等 | 信号可打断 |

jiffy 是内核计时单位。超时版等待函数正值表示成功且返回剩余节拍，0 表示时间用尽，负值表示中断等错误。[ma_wait](../../../driver/mini_accel_job.c) 把成功统一翻译成 ioctl 返回 0。超时只是本次等待结束，它不更改 Job 的状态、序号和额度。

**等任意通知**　Client 的 `readable` 是等待队列头。阻塞 read 在没有记录时先释放锁，再执行下面的逻辑。

```c
wait_event_interruptible(client->readable,
    READ_ONCE(client->ready) || READ_ONCE(client->closing));
```

双竖线是逻辑或。只要有未读记录或 Client 进入关闭状态，就有理由重新检查。`READ_ONCE` 约束编译器对该字段的访问，不能给整个结构提供互斥。真正取队头时还要加锁。另一个读者可能已经先取走了记录，所以 ma_read 外层有循环。`wait_event` 不响应普通信号，可中断版本则允许提前返回。更新条件后执行 `wake_up_interruptible` 通知等待者。

## 在 C++ 里观察中断

[InterruptWaits](../../../tests/integration/test_kernel_async.cpp) 安装不带 SA_RESTART 的 SIGALRM 处理函数。定时器每 20 毫秒触发信号，依次打断 read、poll 和无限 WAIT。内核的可重启错误通常由系统调用返回路径处理，本次用户程序看到 -1 和 EINTR。停掉定时器后，阻塞 read 仍能收到原来的记录，随后零超时 WAIT 成功。

**练习**　如果把重试写成重新 SUBMIT，会发生什么？原任务还在运行，新的提交又创建了一项工作。要沿用原来的 Context 和序号。带总截止时间的调用还应按剩余时间重试，避免每次中断都把等待时间重新算满。
