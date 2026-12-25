# Day 4 让文件描述符报告可读

## 从三行 C++ 看 poll

```cpp
pollfd p{fd, POLLIN, 0};
int n = poll(&p, 1, 10000);
bool readable = n == 1 && (p.revents & POLLIN);
```

第一行初始化一个结构，依次填入要观察的描述符、感兴趣的事件和初始返回事件。第二行传入数组首地址，这里只有一个元素，最多等 10000 毫秒。第三行的 `&&` 是逻辑与，`&` 是按位与，保留我们关心的事件位。

poll 返回正数表示有事件的描述符数量，0 表示等待到期，-1 要检查 errno。返回 1 不能说明完成了几个 Job。实际应用还要检查 POLLERR、POLLHUP、POLLNVAL。超时参数 0 立即检查，负值可一直等待。select 也能等多个描述符，需要管理位集合和最高编号。ppoll 支持 timespec 时间和等待期间的信号掩码。

## 驱动如何配合

[ma_poll](../../../driver/mini_accel_job.c) 先调用 `poll_wait` 将当前等待者关联到 Client 的 readable 队列，再加锁看 ready。poll_wait 本身做登记，真正决定是否睡眠的是上层轮询逻辑。若先检查再登记，中间到来的通知可能赶在登记前发出。

当队列非空，驱动返回 EPOLLIN 和 EPOLLRDNORM。只要没有读走记录，再 poll 仍可读，这叫电平触发。关闭标记对应 HUP 和 ERR。实际 fd 的最终 release 需等现有文件引用离开，不能依靠另一个线程 close 来打断正在阻塞的 read。

## 画一个只有四格的环形队列

真实容量是 1024。为方便计算，下面假设只有 4 个格子，head 是下一次读取的索引，ready 是有效记录数。

```text
索引                 0    1    2    3
先有 A、B、C         A    B    C    .    head=0 ready=3
读走 A、B            .    .    C    .    head=2 ready=1
再完成 D、E          E    .    C    D    head=2 ready=3
```

队尾是 `(head + ready) % 容量`，百分号求余。最后一行逻辑顺序为 C、D、E。一次 read 请求三条时，驱动可以先复制内存连续的 C 和 D，下次再从 0 取 E。返回值按**字节**计算，每条 32 字节，所以先返回 64，后返回 32。调用者必须按实际返回值循环。

- 传入不足 32 字节或非整数倍的长度会得到 EINVAL。没有通知时，O_NONBLOCK 返回 EAGAIN，普通 read 睡眠等待。
- 读者先保留队头，再放开主锁复制给用户。写回成功才移动 head 并减少 ready。若写回失败，返回 EFAULT，队头保持原样。用户不能消费本次可能被部分写入的缓冲区。
- 复制时生产者可以继续从尾部追加，因为未成功读取的槽位依然计入容量。另一个读者受 read_lock 约束。
- read 会消费记录，WAIT 和 QUERY 不消费。共用一个 fd 的多个读者会分走记录。Week 5 应安排一个完成分发线程。

**练习**　[Demo](../../../tests/integration/test_kernel_async.cpp) 先连续检查两次可读，再向 PROT_NONE 的映射读取，最后换正确地址重试。第一次成功读出的序号应该是多少？仍然是 1。若变为 2，说明失败路径已经丢掉了队头。
