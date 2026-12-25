# Day 5 用 Context 和序号定位一次任务

## 读懂一次 C++ 调用

[测试](../../../tests/integration/test_kernel_async.cpp) 把系统调用封装成几个小函数。展开 SUBMIT 就是下面的写法。假设 fd 和 ctx 已经由 Open 和 Create 返回。

```cpp
ma_task_submit req{};
req.context_handle = ctx;
req.opcode = MA_OP_DELAY;
req.delay_ms = 500;
CHECK(ioctl(fd, MA_IOCTL_SUBMIT_TASK, &req) == 0);
uint64_t id = req.task_sequence;
```

空花括号把整数成员清零，保证 flags 和 reserved 满足协议。`&req` 传递一个可读写地址。ioctl 成功时返回 0，序号在 req 里面。`uint64_t` 是 64 位无符号整数。这里最多延迟 1000 毫秒，使用 MA_OP_NOP 时把 delay_ms 设成 0。驱动不能信任请求中原有的 task_sequence。

| 操作 | 宏编号 | 输入与成功输出 | 可重复吗 |
|---|---|---|---|
| SUBMIT_TASK | 0x05 | Context、操作码、参数 → 正序号 | 再调用会新建任务 |
| WAIT_TASK | 0x06 | Context、序号、超时 → 终态和结果 | 查询记录仍在时可重复 |
| QUERY_TASK | 0x07 | Context、序号 → 当前状态和结果 | 可重复，非终态的结果字段不表示执行成功 |
| REAP_TASK | 0x08 | Context、序号 → 删除终态查询记录 | 再调用得到 ENOENT |

序号从每个 Context 的 1 开始。A 的 1 与 B 的 1 可以同时存在。先通过 fd 找 Client，在它的 Context 表查 Handle，然后在 Context 的 jobs 表查序号。向另一个 Client 传相同号码不能访问原来的对象。用户拿到的编号不能直接当作内核地址。

## 沿 [ma_submit](../../../driver/mini_accel_job.c) 手算一次提交

把额度分成四类。括号是本实现或 v1 的上限。

| 账目 | 接受时 | 进入终态 | read | REAP |
|---|---|---|---|---|
| Context 在途（请求值 1～16） | +1 | −1 | 不变 | 不变 |
| 设备在途（256） | +1 | −1 | 不变 | 不变 |
| Client 通知（1024） | reserved +1 | reserved −1，ready +1 | ready 减去取走条数 | 不变 |
| Client 查询记录（65536） | +1 | 保留 | 不变 | −1 |

1. 驱动一次复制请求，验证保留位、flags、延迟和操作码。零初始化 Job，建立 work 和 completion。这时尚未对外可见。
2. 持有 submit_lock，再取 Client 锁。查找已发布的 Context，检查历史记录和序号是否还有空间，检查 Context 和通知容量，再以原子操作竞争设备名额。C 的逻辑或有短路规则，只要前面已判断满，就不会执行最后的原子加一。
3. 预留额度，取 last_sequence + 1 作为候选。把 Job 放入 XArray，此时 published 仍是假。其他线程即使猜中编号也查不到。inflight 已经增加，这时销毁 Context 会得到 EBUSY。
4. 放开 Client 主锁向用户写回，保留 submit_lock 防止同时分配同一候选值。若 XArray 分配失败或写回失败，撤销已取得的资源。写回失败还要摘除临时表项。序号计数器仍是旧值。
5. 成功后取回主锁，更新 last_sequence，发布并将新工作排队。工作线程也要取该锁，因此不会读取半初始化状态。排队后它可能很快结束，调用者不能假设第一次查询一定是 QUEUED。

例如上一个有效序号为 8，通知已经满了。此时提交失败得到 EAGAIN，没有分到 9。消费一条记录，其他额度也都可用时，下一次成功的编号才是 9。前一次被拒绝无需等完成。

## 错误码怎么读

ioctl 返回 -1 时立刻查看 errno。只有系统调用成功，才解读返回结构中的 state 和 result_errno。后者是任务结果，失败或取消时使用正的错误码。

| errno | 检查位置或恢复方法 |
|---|---|
| EINVAL / EOPNOTSUPP | 先检查保留位和参数范围，再检查操作码是否支持 |
| EFAULT | 请求不可读或结果不可写。失败时不得使用残缺输出 |
| ENOENT | Context 不属于当前 Client、编号错误、已经 REAP 或 Context 已销毁 |
| EAGAIN | SUBMIT 时没有可用额度，或零超时 WAIT 时任务还没完成 |
| ETIMEDOUT / EINTR | 仍用原编号等待或查询，信号中断时还要检查程序是否要求退出 |
| EBUSY | 对运行中任务 REAP，或销毁仍有在途任务的 Context |
| ENOSPC | 历史记录满需回收，或序号空间已用尽。实现按 unsigned long 索引上限拒绝回绕 |

**练习**　应用每次 WAIT 后立即 REAP，却从不 read，为什么第 1025 次可能失败？被释放的是查询表位置，未读通知仍在。反过来，只读不回收会持续占用历史记录。
