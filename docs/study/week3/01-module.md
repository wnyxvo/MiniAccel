# Day 1 从源文件到内核模块

## 先分清程序运行在哪里

打开终端，输入 `pwd` 会显示当前目录，`ls` 会列出文件。运行这些命令时，Linux 为进程提供虚拟地址空间。程序在用户态运行，访问设备要通过系统调用请求内核服务。内核态可以操作系统管理的内存和设备。用户程序写错地址时常见结果是进程退出，驱动写错地址可能影响整台机器。因此所有加载实验只在可丢弃的 VM 内做。

先在仓库根目录执行下面的只读命令。`#` 后面是解释，`$()` 表示先执行括号中的命令，再把输出放回当前位置。

```bash
pwd
ls driver
uname -r                          # 当前运行的内核版本
ls -ld /lib/modules/$(uname -r)/build
gcc --version
g++ --version
```

本次内核是 `7.0.0-44-generic`。build 通常指向这版内核准备好的构建树，含生成的头文件和配置。编译时要和**将要加载模块的内核**匹配。本次虚拟机使用同版镜像，才可以直接用宿主的 `uname -r`。版本不同时先换目标构建树和镜像。

## 读最小例子

打开 [hello_miniaccel.c](../../../examples/week2/hello_module/hello_miniaccel.c)。把 `static int __init hello_miniaccel_init(void)` 拆开读。

- `static` 在这里限制函数名只在本源文件内可见。`int` 是返回的整数类型，括号内 `void` 表示不接收参数。
- `__init` 标记初始化阶段使用的代码，初始化结束后相关内存可被回收。正常运行的 ioctl 不应再调用它。
- `pr_info` 把信息写入内核日志缓冲区。字符串里的 `\n` 表示换行。查看日志用 `dmesg`，普通程序的 `std::cout` 则写到标准输出。
- `module_init` 告诉内核加载时调用谁。返回 0 表示成功，负错误码表示失败。失败时初始化函数自己撤销已做的工作。
- `module_exit` 指定卸载函数。它返回 `void`，卸载时完成清理。`MODULE_LICENSE` 声明模块许可证。

这里没有用户程序的 `main`。驱动由内核调用，内核没有为它提供用户态的 libc、C++ 标准库和异常运行时。项目用 C 写驱动，C++17 写应用和测试。

## 在宿主构建，进虚拟机验证

```bash
make -C /lib/modules/$(uname -r)/build M="$PWD/examples/week2/hello_module" modules
make -C /lib/modules/$(uname -r)/build M="$PWD/driver" W=1 modules
modinfo driver/mini_accel.ko
```

`-C` 让 make 进入内核构建树。`M=` 给出外部模块目录的绝对路径，`$PWD` 是启动命令时的目录。`W=1` 增加编译警告。Kbuild 读取 [Makefile](../../../driver/Makefile)，`obj-m += mini_accel.o` 指定模块目标，`ccflags-y` 把共享头文件目录加入搜索路径。源文件编成 .o，MODPOST 检查模块符号等信息，链接生成 .ko。`modinfo` 只读取元数据，可以检查 vermagic 中的版本信息。

[复现步骤](acceptance.md)会自动在客体执行下面的操作。`insmod` 接收具体文件路径，`modprobe` 通常按模块名查安装目录及依赖关系。`rmmod` 使用模块名。无需在宿主执行这段。

```sh
insmod /hello_miniaccel.ko
rmmod hello_miniaccel
dmesg | grep 'miniaccel week2'
```

竖线把前一个命令的输出传给下一个命令。找到 loaded 和 unloaded 两行后，再看主驱动多做了哪些事。如果看到 `Invalid module format`，先在客体核对 `uname -r`、日志和模块版本。若看到签名或权限拒绝，请使用获准加载实验模块的隔离测试镜像。
