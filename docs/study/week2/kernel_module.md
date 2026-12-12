# 第 6 天 · 从两行日志理解内核模块

今天可以只读代码和[上次 VMware 实验的日志](evidence/hello-vm.log)。完成前五天的用户态计算不依赖这项实验。

## 1. 哪段代码在什么地方运行

到目前为止，`main` 和后台线程都在普通应用进程中运行。内核负责管理整台系统的资源。Linux 允许在运行时向内核加入一段编译好的代码，称为可加载内核模块，文件通常以 `.ko` 结尾。模块错误可能影响整个系统，所以本仓库要求在单独的虚拟机快照中进行加载测试。快照是可以用来恢复虚拟机原有状态的保存点。

打开 [Hello 模块源码](../../../examples/week2/hello_module/hello_miniaccel.c)。这里使用 C 语言，和 C++ 示例有三个明显区别。

| 源码 | 在实验里做什么 |
|---|---|
| `module_init(hello_miniaccel_init)` | 注册加载入口。内核调用它，函数打印 loaded 并返回 0 表示初始化成功 |
| `module_exit(hello_miniaccel_exit)` | 注册卸载入口。内核卸载时调用它，打印 unloaded |
| `pr_info(...)` | 写入内核日志缓冲区，所以要通过 `dmesg` 查看消息 |

源码里的 `static` 让这两个函数名只在当前源文件中使用。`void` 放在参数列表表示不需要参数，放在函数名前面表示没有返回值。`__init` 和 `__exit` 是内核给相应阶段代码的标记。Hello 模块没有设备节点，也没有负责执行加法的函数。

## 2. 读一次真实验证

在 [hello-vm.log](evidence/hello-vm.log) 中从上往下找下面的内容。

1. `initial_module_state=absent` 说明测试开始前没有加载同名模块。
2. `insmod=0` 表示加载命令成功。`lsmod` 行的三个字段是模块名、模块大小和使用计数。当时记录为 `hello_miniaccel 12288 0`。
3. `miniaccel week2: hello module loaded` 是初始化函数写出的消息。日志行开头的 `<6>` 表示信息级别，方括号里是内核时间戳。
4. `rmmod=0`、`module_state_after_rmmod=absent` 和 `hello module unloaded` 分别验证卸载命令、模块状态和退出函数。
5. `taint_after=12288` 是内核状态位的总和。这里 4096 表示外部模块，8192 表示未签名模块。它和第 2 步的模块大小碰巧数值相同，含义完全不同。

此次内核允许加载，同时记下了外部模块警告和签名验证通知。卸载后状态位仍在。测试窗口里没有发现其他警告或错误。记录无法确认当时的快照状态，也无法说明驱动并发或资源回收已经通过验证。

## 3. 可选实验，理解构建与加载

先在 Linux 中查看内核版本和配套的构建文件。`$(uname -r)` 表示先执行括号里的命令，把结果填进路径。`$PWD` 是当前目录的绝对路径。

```sh
uname -r
ls -ld /lib/modules/$(uname -r)/build
cat examples/week2/hello_module/Makefile
```

[Makefile](../../../examples/week2/hello_module/Makefile) 只有 `obj-m += hello_miniaccel.o`，告诉 Linux 的构建系统 Kbuild 把这个目标编译成可加载模块。下面把源文件复制到练习目录，构建产物也留在那里。

```sh
mkdir -p build/week2-learn/hello
cp examples/week2/hello_module/Makefile examples/week2/hello_module/hello_miniaccel.c build/week2-learn/hello/
make -C /lib/modules/$(uname -r)/build M="$PWD/build/week2-learn/hello" modules
modinfo build/week2-learn/hello/hello_miniaccel.ko
```

`-C` 指定内核构建目录，`M=` 指定外部模块所在目录。检查 `modinfo` 输出里的模块名、许可证、`vermagic` 的内核版本。找不到 build 路径通常要先检查是否装有当前内核对应的 headers。构建成功只能说明生成了模块文件。

**以下操作只在已经准备好独立快照的实验 VM 中执行。** 在项目根目录逐行操作。先运行 `lsmod | grep '^hello_miniaccel '`，竖线把左边的输出交给右边筛选。如果已有同名模块，停止本次实验，避免卸载别人的模块。确认是自己的构建产物后再继续。

```sh
sudo dmesg --raw | grep -F 'miniaccel week2'
sudo insmod build/week2-learn/hello/hello_miniaccel.ko
lsmod | grep '^hello_miniaccel '
sudo dmesg --raw | grep -E 'hello_miniaccel|miniaccel week2'
```

第一次筛选没有输出可能只是没有历史消息。若 insmod 失败，先看错误信息，不能把旧日志当成本次加载成功的证据。仅在本次加载成功后执行下面的卸载步骤，即使上面的日志筛选没有匹配也要完成清理。

```sh
sudo rmmod hello_miniaccel
lsmod | grep '^hello_miniaccel '
sudo dmesg --raw | grep -E 'hello_miniaccel|miniaccel week2'
```

卸载使用模块名，不带文件后缀。卸载后的 grep 应找不到模块，日志仍能保留历史消息。比较前后的时间戳。上面筛选只用于学习，正式检查还需比较完整增量，否则漏掉不含模块名的异常。上次[第一次尝试](evidence/hello-vm-first-attempt.log)因 dmesg 的两个参数互斥而中止，修正参数后才实际加载。

## 4. 从 Hello 到真正的设备接口

接下来是[驱动规范](../../specs/DRIVER_SPEC.md)中规划的流程。现有 [UAPI 头文件](../../../uapi/miniaccel_uapi.h) 定义了两边交换的数据格式。可以把 UAPI 理解为用户程序与内核约定好的操作名和参数，把 ABI 理解为这些参数在内存中具体占几个字节、放在哪个位置。

| 将来的操作 | 作用 |
|---|---|
| `open` | 打开设备节点，得到 fd，建立 Client |
| `ioctl` 查询、创建 | 查询设备能力，申请执行环境，取得内核分配的句柄 |
| `ioctl` 提交 | 发送 NOP 或 DELAY，取得任务序号。此时只表示内核接收了任务 |
| `poll` 和 `read` | 等待有可读记录，再取出完成结果 |
| `REAP_TASK` 和资源销毁 | 消费结果后回收任务查询记录，按实际持有情况解除映射、释放资源 |
| `close` | 关闭 fd，最后一个相关引用释放时由驱动收尾 |

`file_operations` 是驱动提供的一组操作函数，指定打开、读取、控制和关闭时调用哪些代码。`miscdevice` 是注册杂项设备的辅助机制。本仓库的正式设计选择用 `cdev` 注册字符设备。Hello 示例没有执行这些注册步骤。

以 `MA_IOCTL_SUBMIT_TASK` 为例。`_IOWR` 把方向、类别、序号和结构大小编码为命令号。方向以用户程序为参照，`_IOW` 表示向内核写入，`_IOR` 表示从内核读回，`_IOWR` 表示两者都有，`_IO` 通常不携带数据结构。编码本身不会复制数据。驱动还要用 `copy_from_user` 取入参数，检查句柄归属、操作码和保留字段，再用 `copy_to_user` 写回结果。

`ma_task_submit` 开头有四个 32 位整数，合计 16 字节。接着是 8 字节的任务序号和 16 字节的保留空间，总共 40 字节。因此 [布局测试](../../../tests/integration/test_uapi.cpp) 检查序号的起始偏移为 16。C++ 的 vector 内部可能带着进程地址，两个程序的对象布局也可能不同。使用固定宽度数字和内核分配的句柄能让双方明确知道要解释哪些字节。

**自测**　为什么不能把 `map()` 得到的指针填成设备地址？这是当前进程使用的虚拟地址。物理地址描述实际内存位置，设备通过直接内存访问（DMA）使用的地址还可能经过另一层映射。这个项目的 CPU 示例只用主机内存，没有做设备 DMA。

[下一课 · 看懂测试和验收结论](practice.md)
