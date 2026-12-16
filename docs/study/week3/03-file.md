# Day 3 为什么 close 了还能销毁 Context

## 从一行 C++ 开始

```cpp
int fd = open("/dev/mini_accel", O_RDWR | O_CLOEXEC);
```

`int` 是整数类型，`fd` 是变量名，等号把函数的返回值保存下来。双引号包围的是设备路径。`O_RDWR` 请求读写权限。`O_CLOEXEC` 让进程成功执行新程序时自动关闭该描述符。竖线是按位或，把两个标志合在一起。成功值可以是 0，因此判断失败要用 `fd < 0`。

[串口记录](evidence/vm.log)里有 `openat(-100, "/dev/mini_accel", 0x80002) = 3`。这里 libc 用 openat 实现了 open。-100 表示 AT_FDCWD，这次使用绝对路径，目录参数不参与定位。通常 0、1、2 已经分别用于标准输入、输出、错误，所以这次拿到了 3。内核可以在关闭后重新分配这个数字。

## 沿着 3 找到驱动

1. VFS 解析路径，找到代表这个节点的 inode。字符设备 inode 带有设备号，供内核查找 cdev。
2. 本次打开得到一个 `struct file` 对象，用于保存这一次打开的状态。内核找到 cdev 的 `ma_fops` 操作表，把相应操作交给驱动。
3. 表里的 `.open = ma_open` 把函数地址放进指定字段，内核随后才调用它。`.owner = THIS_MODULE` 使操作表在使用期间有模块引用，防止代码已卸载还被调用。
4. `ma_open` 用 `kzalloc(sizeof(*client), GFP_KERNEL)` 分配并清零一个 Client。`sizeof(*client)` 取得对象大小，`GFP_KERNEL` 允许这个分配过程睡眠。没能分配时返回 `-ENOMEM`。
5. 初始化互斥锁和 XArray 后，`file->private_data = client` 把指针保存起来。箭头取指针指向对象的成员。后续 ioctl 可直接取回这个 Client，无需按进程号搜索。
6. 打开成功后，用户空间得到 fd。后续用 fd 找到 file，沿 `file->f_op->unlocked_ioctl` 进入 `ma_ioctl`。unlocked 表示驱动必须自己处理并发。

## 用两次打开和一次复制做对比

```text
open 第一次 → fd 3 ─┬→ file A → Client A → {句柄 1}
dup(3)     → fd 4 ─┘
open 第二次 → fd 5 ──→ file B → Client B → {句柄 2}
```

数字仅用于演算。现在关闭 3，4 仍能销毁句柄 1。5 即使知道 1 也会在 B 表查找，得到 ENOENT。同一进程能拥有多个 Client。`fork` 创建子进程时，继承的描述符仍引用原来的 file，所以测试让子进程先关继承来的 fd，再自己 open。父子碰巧得到相同的 fd 数值也无妨。

`close` 移除一个描述符引用。当所有相关引用（包括正在执行操作的引用）释放后，内核才会调用 `.release`。本周没有异步后台用户，`ma_release` 可以遍历所有剩下的条目，先移除再放下引用，最后销毁 XArray 并释放 Client。只销毁容器不能替你释放其中指针指向的对象。

**动手读测试**　找到 [CheckOwnership](../../../tests/integration/test_kernel_control.cpp)。`fork` 对子进程返回 0，对父进程返回子进程号。`waitpid` 让父进程收集子进程的退出结果。试着预测如果子进程直接使用继承来的 fd，哪条断言会失效。它本可销毁父进程的句柄，所以期望 ENOENT 的断言会失效。
