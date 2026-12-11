# Linux 进程、文件描述符、mmap 与驱动预研

## 进程与地址空间

`fork()` 创建子进程。父子进程有独立的虚拟地址空间：初始内容相同，通常由内核按需写时复制物理页，子进程写自己的变量不会改父进程的同一变量。文件描述符表被复制，但相应 fd 可指向同一个 open file description，因而文件偏移和状态标志可能共享。`execve()` 用新程序映像替换**当前进程**，成功后不会返回；未设置 `FD_CLOEXEC` 的 fd 可继承。`waitpid()` 回收子进程状态，用 `WIFEXITED` / `WEXITSTATUS` 判断结果。

`examples/week2/linux_process_mmap.cpp` 建管道、fork，子进程修改局部变量并通过管道发给父进程，然后 `execve` 自身并退出；父进程读到子值且自身仍为原值，再 `waitpid`。可运行：

```sh
./build/week2-debug/linux_process_mmap
strace -f -e trace=process,openat,close,read,write,mmap,munmap,msync \
  ./build/week2-debug/linux_process_mmap
```

在当前受限沙箱，`strace` 的 `ptrace` 被拒绝；沙箱外同一命令实际成功。不要在多线程进程 fork 后、exec 前任意调用可能依赖旧锁状态的库函数。

## fd 与设备调用

`open` 返回进程 fd 表索引；`read` / `write` 在文件或设备支持时传输字节；`close` 释放本 fd。`dup` 创建指向同一 open file description 的另一个 fd，最后一个引用关闭时才释放其资源。独立 `open` 通常产生独立 open file description，因此规范中的 Driver 用每次独立 open 对应一个 Client，`dup` 共享 Client。fd 是受内核管理的进程局部引用，不是可信的内核地址，也不能拿作其他 Context 的 Buffer Handle。

Driver Backend 的边界预计是 `open -> ioctl(query/create/submit) -> poll/read completion -> close`；对 Driver Buffer 使用 `mmap/munmap`。提交 ioctl 成功仅表示接受入队，不能等同任务已执行完成。

## mmap 与地址

`mmap` 建立虚拟地址到文件或设备内存对象的映射，`munmap` 移除该映射；`memcpy` 则从已有地址范围复制字节。`MAP_SHARED` 的修改可见于同一底层对象，`msync(MS_SYNC)` 可要求同步文件映射；`MAP_PRIVATE` 的写入是私有写时复制，不回写文件。示例创建临时普通文件，验证 shared 写入被 `pread` 看到，private 写入不改变文件。Demo 的 CPU Buffer `map()` 是 Backend 管理的主机指针，不是 Driver 的 mmap 验证。

CPU 虚拟地址、物理地址和设备 DMA/I/O 虚拟地址属于不同地址空间；虚拟地址不能直接当成真实 DMA 地址。当前工程没有真实 DMA、IOMMU 映射或硬件缓存一致性实现。

## ioctl 与 v1 UAPI

`_IO` / `_IOR` / `_IOW` / `_IOWR` 将类型、序号、方向和结构大小编码进 ioctl 命令；从内核视角 `_IOW` 表示用户写入、`_IOR` 表示用户读取。编码本身**不会**替驱动完成数据复制或校验；驱动必须使用 `copy_from_user` / `copy_to_user` 等接口，处理复制失败、大小、范围、溢出、归属、状态和所有 reserved 字段。

草案 [miniaccel_uapi.h](../../../uapi/miniaccel_uapi.h) 按正式 Driver Spec 给出固定宽度字段和以下接口：DEVICE_QUERY、CREATE/DESTROY_CONTEXT、ALLOC/FREE_BUFFER、SUBMIT/WAIT/QUERY/REAP_TASK；Completion Record 用于后续 read/poll。它没有 STL 类型、用户虚拟指针或物理地址。`_Static_assert` / `static_assert` 检查结构大小，`test_uapi.cpp` 检查重要偏移和 ioctl 编码，另外实测了 C11 编译。当前测试为 x86_64，不代表已完成 32 位兼容验证，也不代表 Driver 已执行参数检查。

## Kernel Module 与 Kbuild

`module_init` 注册加载入口，`module_exit` 注册卸载清理；示例仅使用 `pr_info`，并不注册设备。正式 Driver Spec 选择 `cdev` + character device；`miscdevice` 是另一种可管理杂项设备号的 Linux 辅助机制，不能把学习计划中的建议当作正式架构变更。`file_operations` 描述 open/read/poll/ioctl/release 等操作，`miscdevice` 与之处于不同层次。

本机 VMware 客体的当前内核有匹配 headers，Hello 模块已实际编译并用 `modinfo` 检查 vermagic。2026-12-11 使用 sudo 成功加载和卸载一次：加载后 `/sys/module/hello_miniaccel` 存在，卸载后不存在，`dmesg` 增量中分别出现 init 和 exit 消息，详见 [模块运行记录](evidence/hello-vm.log)。这只验证 Hello 模块的基本生命周期，不能证明驱动的并发安全或 KT-001 已通过；当前无法确认 VM 快照状态。

内核同时记录了外部模块 taint 警告和签名验证通知，`/proc/sys/kernel/tainted` 从 0 变为 12288（外部和未签名两位），卸载后仍保留。测试窗口没有其他 warning/error，也没有发现 BUG/Oops/WARNING/KASAN 标记。可在专用、可回滚的 VM 中复现：

```sh
make -C /lib/modules/"$(uname -r)"/build M="$PWD/examples/week2/hello_module" modules
sudo insmod examples/week2/hello_module/hello_miniaccel.ko
sudo dmesg | tail -n 30
sudo rmmod hello_miniaccel
sudo dmesg | tail -n 30
make -C /lib/modules/"$(uname -r)"/build M="$PWD/examples/week2/hello_module" clean
```

后续正式 G1 还需要实际 Character Driver 的 open/query/close 和 KT-001/KT-010；Hello 模块并不能替代这些测试。
