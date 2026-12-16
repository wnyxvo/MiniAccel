# Day 5 用一个命令号读懂 UAPI

UAPI 是内核提供给用户程序的接口约定。ABI 描述双方编译后真正交换的内容，包括整数宽度、字段偏移、命令数值和返回方式。把一份 [C 头文件](../../../uapi/miniaccel_uapi.h) 同时交给两边编译，能减少手工复制定义造成的偏差。Runtime 的公开 API 另有职责，不需要把这些结构暴露给应用。

## 按字节画出请求

一字节有 8 位，`__u32` 是 4 字节无符号整数，`__u64` 占 8 字节。下表左边的数表示字段距离结构起点有多少字节。数组 `reserved[2]` 有两个元素，下标为 0 和 1。

| 命令 | 0 至 3 | 4 至 7 | 后续字段 | 总字节 |
|---|---|---|---|---|
| DEVICE_QUERY | abi_version | max_contexts | 8 max_inflight，12 max_queue_depth，16 capability_bits，24 reserved | 40 |
| CREATE_CONTEXT | requested_max_inflight | context_handle | 8 reserved | 24 |
| DESTROY_CONTEXT | context_handle | reserved0 | 8 reserved | 24 |

编译器为了让整数在合适的边界开始，可能在字段间插入空白。DESTROY 中显式的 reserved0 占据 4 字节，后续 64 位字段从偏移 8 开始。保留字段现在必须清零，让将来可以识别新语义。不同架构的 long、指针和 size_t 可能不同宽，结构体里不放这些类型。头文件断言总大小，[test_uapi.cpp](../../../tests/integration/test_uapi.cpp) 用 `offsetof` 检查关键偏移，`static_assert` 不满足时编译就会失败。

## 解码真实的 0xc0184d01

0x 表示十六进制，每一位对应 4 个二进制位。这里按本次 x86_64 环境解读。跨平台代码请用宏生成命令值。

- 最高两位都置 1，表示用户既写入又读取。`_IO` 通常无数据，`_IOW` 表示用户给内核写数据，`_IOR` 表示用户从内核读数据，`_IOWR` 双向。
- 接下来的 14 位给出大小 `0x18`，即 1 × 16 + 8 = 24。宏参数写结构体类型，写成指针类型会把大小编码错。
- `0x4d` 对应字符 M，选择命令族。末尾 `01` 是族内创建操作的编号。仅凭编号无法分辨不同大小和方向的请求。
- 驱动按完整 cmd 做 switch。改错大小、方向或类型都会进入默认分支。编码方向本身不负责移动数据，真正搬运仍靠上一章的 copy 函数。

## 自己走一次 Smoke

以下是 [测试程序](../../../tests/integration/test_kernel_control.cpp) 中几段操作的合并写法，使用仓库的 CHECK 和 OpenDevice，便于对照阅读。CHECK 在条件失败时终止测试，不适合直接用作应用的错误恢复策略。

```cpp
int fd = OpenDevice();
ma_device_query info{};
CHECK(ioctl(fd, MA_IOCTL_DEVICE_QUERY, &info) == 0);
CHECK(info.abi_version == MA_UAPI_VERSION);

ma_context_create create{};
create.requested_max_inflight = info.max_inflight;
CHECK(ioctl(fd, MA_IOCTL_CREATE_CONTEXT, &create) == 0);

ma_context_destroy destroy{};
destroy.context_handle = create.context_handle;
CHECK(ioctl(fd, MA_IOCTL_DESTROY_CONTEXT, &destroy) == 0);
CHECK(close(fd) == 0);
```

1. `0xc0284d00` 查询设备。输入包含保留字段，因此采用双向命令。返回版本 1、设备上限 64 个 Context、每个最多 16 个在途任务、队列深度 256。能力位 3 等于二进制 11，按规范分别代表 NOP 与 DELAY。这里返回 v1 目标值，当前驱动只实现三个控制命令，提交任务仍会得到 ENOTTY。
2. `0xc0184d01` 申请一个 Context，指定未来任务并发额度。本周内核保存这个值。成功后从请求对象读出非零句柄。句柄是查表用的整数，不暴露内核地址，也不自动授予访问权。
3. `0x40184d02` 只需送入句柄，无需回写，采用 `_IOW`。成功移除后同一个数再次销毁得到 ENOENT。

## 把内核错误翻译回应用

例如驱动 `return -ENOENT;` 时，用户的 ioctl 通常返回 -1，libc 把正的 ENOENT 放进当前线程的 errno。测试里的 Destroy 辅助函数又将这个值返回给断言。不要把这三种返回约定混在一起。

| 用户看到的 errno | 本周触发条件 |
|---|---|
| ENOTTY | 该文件不支持这一完整命令，名字里虽有 TTY，这里和终端无关 |
| EFAULT | 读用户请求或写回失败 |
| EINVAL | 保留位非零，或创建额度为 0、超过 16 |
| ENOENT | 句柄无效、已销毁或不属于当前 Client |
| ENOSPC | 全设备 Context 名额用完，或句柄空间耗尽 |
| ENOMEM | 内核分配对象或表存储失败，未做故障注入 |

**自测**　能否把创建改成返回值直接传递句柄？现有 ABI 规定成功返回 0，句柄放在结构内。改变这条约定会破坏已经编译好的调用者。
