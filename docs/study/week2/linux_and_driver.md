# 第 4 天 · 看懂一个 Linux 程序中的两次实验

打开 [linux_process_mmap.cpp](../../../examples/week2/linux_process_mmap.cpp)。今天只需要运行这一个程序。它先创建子进程，再对一个临时文件做两种映射。每一步都用 `Require` 检查条件，失败就提前退出。

```sh
./build/week2-learn/linux_process_mmap
echo $?
```

预期看到 `fork/execve/waitpid and file mmap experiment passed` 和 0。程序只打印总结果。下面的数字来自源码里的赋值和判断，可以在编辑器内搜索对应变量。

## 1. 操作系统为什么给文件发一个整数

程序平时在用户态运行。打开文件、创建进程等工作需要内核参与。程序向内核请求服务的入口叫系统调用。C++ 常通过库函数发出请求，所以源码里的函数名和内核日志中显示的名字可能略有不同。

打开一个文件时，`open` 成功会返回非负整数，叫文件描述符，简称 fd。它是当前进程表中的一个编号。通常 0、1、2 分别指向标准输入、标准输出和标准错误。昨天用的 `std::cout` 和 `std::cerr` 通常分别写到 1 和 2。

| 操作 | 如何理解 | 返回值里容易忽略的地方 |
|---|---|---|
| `open` | 请内核打开某个路径 | 0 也可能是成功的 fd，失败通常为 -1 |
| `write` | 从程序内存取出若干字节，送到 fd | 返回实际写入的字节数，可能比请求的少 |
| `read` | 从 fd 取字节放进指定内存 | 对普通文件请求非零长度时，返回 0 通常表示已读到末尾 |
| `close` | 释放当前进程的这个编号 | 以后同一个数字可能被分配给别的文件 |

两个进程里的 fd 3 可以指向不同文件。反过来，`dup` 复制的两个 fd 可以指向同一份内核打开记录，共享当前文件位置。MiniAccel 驱动设计利用这个区别，把每次独立打开设备建立的资源组叫 Client。这个设计可以在[驱动规范](../../specs/DRIVER_SPEC.md)中找到。

## 2. 实验一，父进程为什么仍然看到 7

先找 `int fds[2]`。这是两个整数的位置。`pipe(fds)` 创建一个单向管道，内核把读端编号写入 `fds[0]`，把写端编号写入 `fds[1]`。接着把 `private_value` 设成 7，再调用 `fork()`。

```text
                       fork()
                         │
           ┌─────────────┴─────────────┐
        父进程                       子进程
    child 是子进程编号              child 等于 0
    关闭自己的写端                  关闭自己的读端
    read 等待数据        ← 管道 ←    修改为 99，写出这个整数
    child_value 收到 99             关闭写端，执行 execve
    waitpid 等子进程退出             新程序返回 0
    private_value 仍是 7
```

`fork` 成功后两边都从调用的下一行继续。父进程得到子进程编号，子进程得到 0，失败时原进程得到 -1。父子拥有独立的虚拟地址空间，可以把它理解为各自用于查找内存的地址表。内核通常先让两边共享物理页，发生写入时再为写入方复制需要的页。这叫写时复制。于是子进程的 99 不会自动出现在父进程的变量中。

看子进程的 `write(fds[1], &private_value, sizeof(private_value))`。三个参数分别是往哪写、从哪个地址取、取多少字节。传过去的是整数的字节。父进程把收到的字节放在另一个变量 `child_value` 中。因此父进程可以同时检查 `private_value == 7` 和 `child_value == 99`。

为什么先关掉不用的一端？管道中的数据读完后，只有所有写端都关闭，读取者才会看到文件结束。如果父进程自己还留着一个写端，就可能在本该结束时继续等待。示例只传一个小整数，直接检查长度。通用程序还要考虑分多次读写和调用被信号打断。

## 3. 子进程为什么又执行了自己

`execve` 用另一个程序映像替换当前进程正在执行的代码。这里 `/proc/self/exe` 指向当前可执行文件，子进程再次启动它，并带上参数 `--exec-child`。看 main 的第一行，`argc` 表示参数数量，`argv[0]` 是程序名，`argv[1]` 是第一个额外参数。新程序认出这个参数后直接返回 0，因此不会再次 fork。

成功的 `execve` 不会回到原来的下一行。若看见代码走到 `_exit(127)`，说明替换失败。父进程用 `waitpid` 取回退出信息并回收子进程，再用 `WIFEXITED` 判断是否正常退出、`WEXITSTATUS` 取退出码。

**可以试一下**　执行 `./build/week2-learn/linux_process_mmap --exec-child`，再执行 `echo $?`。应当没有原来的成功提示，退出码仍为 0。你刚才直接走了子进程第二次进入 main 的分支。

## 4. 实验二，同一文件为什么能读到两种内容

先弄清“映射”。通常我们用 `read` 把文件中的字节读进一个数组。`mmap` 则让进程中的一段虚拟地址与文件内容建立关联，以后用 `shared[0]` 就能访问映射的第一个字节。建立映射并不要求立即复制整个文件。

1. `mkstemp` 创建临时文件并返回已经打开的 fd。`unlink` 随即移除文件名。此时程序还持有 fd，所以仍能访问文件。
2. 内核按固定大小的“页”管理映射。`sysconf(_SC_PAGESIZE)` 查询本机一页有多少字节，`ftruncate` 把空文件扩展到一页。只建立映射却访问文件末尾以外的整页，可能触发 `SIGBUS`，程序会异常终止。
3. 同一 fd 分别建立共享和私有映射。对照下面的源码节选，竖线 `|` 把读权限和写权限组合在一起。

```cpp
mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
```

六个参数依次指定由内核选择地址、映射长度、访问权限、共享方式、文件编号、起始字节偏移。这里从文件开头映射。失败要检查 `MAP_FAILED`。成功后代码把通用地址转成 `char*`，便于一次观察一个字节。

| 操作 | 程序接下来检查什么 | 原因 |
|---|---|---|
| 共享映射写入字符 S，执行 `msync` | `pread` 从文件偏移 0 读出 S | 共享修改作用于文件，`MS_SYNC` 请求同步写回 |
| 私有映射写入字符 P | `pread` 再次读文件仍为 S | 私有写入触发写时复制，P 留在私有页面 |
| 两次 `munmap`，最后 `close` | 三次调用都要成功 | 映射和文件描述符各自有生命周期 |

`pread` 的最后一个参数直接指定文件偏移，不会推进普通读取所用的当前位置。关闭 fd 通常也不会自动撤销已有映射。解除映射以后，原来的地址就不能再用于访问那块内存。

## 5. 可选实验，观察实际系统调用

```sh
strace -f -e trace=process,pipe,pipe2,read,write,close,openat,unlink,ftruncate,mmap,msync,pread64,munmap -o build/week2-learn/linux.trace ./build/week2-learn/linux_process_mmap
grep -E 'exec-child|wait4|MAP_SHARED|msync|miniaccel-week2' build/week2-learn/linux.trace
```

`strace` 记录系统调用，`-f` 跟踪子进程，`-o` 将记录保存到文件。`grep` 只显示包含指定词的行。启动程序时加载库也会产生很多 mmap，先找临时文件名，再跟踪它返回的 fd。可能看到 `clone` 和 `wait4`，它们是这台 Linux 上相关库函数可能使用的底层调用。进程号和地址每次都可能变化。

若系统没有安装 strace，可在 Ubuntu 用 `sudo apt install strace` 安装。若提示 `ptrace ... Operation not permitted`，说明环境限制跟踪。先看不带 strace 的实验能否成功，分别记录两个结果。

[下一课 · 回到 CPU Buffer 和 VectorAdd](vector_add.md)
