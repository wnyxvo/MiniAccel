# 第 1 天上半节 · 从空白终端到第一行输出

目标是亲眼看到程序输出，再弄懂它是怎么生成的。以下命令以本机 Ubuntu 和已经下载好的仓库为例。每输入一行按一次回车。命令运行结束、提示符重新出现后再输入下一行。

## 1. 找到项目

```sh
pwd
cd /home/w/MiniAccel
pwd
ls
```

`pwd` 打印当前所在的文件夹，Linux 里通常叫目录。`cd` 切换目录，成功时一般没有输出。`ls` 列出其中的文件。第二次 `pwd` 应显示 `/home/w/MiniAccel`，并且 `ls` 应能看到 `CMakeLists.txt`、`include`、`src` 和 `examples`。如果项目放在别处，把第二行换成自己的路径。

从 `/` 开头的是绝对路径。`.` 代表当前目录，`..` 代表上一级。位于项目根目录时，`examples/week2` 和 `./examples/week2` 指向同一个地方。Linux 区分大小写。输入 `cd /home/w/Min` 后按 Tab 可以尝试补全。

```sh
ls examples/week2
head -n 12 examples/week2/runtime_vector_add.cpp
```

`head -n 12` 只显示开头 12 行。看到 `#include` 就找对了。这里是在查看程序文本，还没有执行它。

## 2. 准备工具

```sh
g++ --version
cmake --version
ctest --version
```

每条命令应打印版本。项目使用 C++17。下面采用本机 CMake 3.28 支持的命令。如果 Ubuntu 报 `command not found`，可以在有安装权限的机器上运行下面两行，已经装好的读者直接跳过。

```sh
sudo apt update
sudo apt install build-essential cmake
```

`sudo` 让这一条命令以管理员权限运行。输入密码时通常连星号也没有，输入完按回车即可。后续构建都用普通账号，便于修改生成的文件。

## 3. 生成并运行程序

回到有 `CMakeLists.txt` 的目录。这里单独使用 `build/week2-learn`，方便和以前的构建区分。

```sh
cmake -S . -B build/week2-learn -DCMAKE_BUILD_TYPE=Debug
cmake --build build/week2-learn -j 2
./build/week2-learn/runtime_vector_add
echo $?
```

| 操作 | 发生了什么 | 怎样判断成功 |
|---|---|---|
| 配置 | CMake 读取当前目录的构建说明，寻找编译器，向 `-B` 指定的目录写构建文件 | 末尾有 `Build files have been written to` |
| 构建 | 编译器把各个 `.cpp` 翻译成目标文件，链接器将目标文件和库组合成可执行程序。`-j 2` 最多并行做两项工作 | 出现 `Built target runtime_vector_add`，没有构建错误 |
| 运行 | `./` 明确告诉 Shell 从当前目录寻找程序 | 看到下面的输出 |
| 看退出码 | `$?` 保存上一条命令的退出码，`echo` 把它显示出来 | 这里应为 0，必须紧接着运行程序查看 |

```text
CPU Runtime VectorAdd passed; task sequence=3, elements=1024
0
```

程序对两组各 1024 个数逐项求和，并逐项比较。`sequence=3` 指加法任务排在两次输入复制之后。实际还有第 4 项工作负责把结果复制出来。第 5 天会手算其中一个元素。

`Debug` 让这份工程保留调试信息和控制后台任务的测试代码。第一次构建较慢。以后只改了 `.cpp`，重新运行构建和执行两行即可。只改 Markdown 学习笔记不用编译。

## 4. 让测试工具替你检查

```sh
ctest --test-dir build/week2-learn -N
ctest --test-dir build/week2-learn -R '^runtime_basic$' --output-on-failure
```

`-N` 只列名字。`-R` 后面是名字的匹配规则，`^` 和 `$` 限定开头和结尾，单引号让 Shell 原样传递它。第二行只跑一个测试，应该看到 `1/1` 和 `Passed`。`--output-on-failure` 会在失败时显示程序输出。

## 5. 遇到错误从哪里查

| 第一条提示 | 先做的事 |
|---|---|
| `does not appear to contain CMakeLists.txt` | 用 `pwd`、`ls` 检查是否在项目根目录 |
| `No such file or directory` | 看清报错说的是目录还是程序。检查拼写，再确认构建成功 |
| `No tests were found` | 核对 `--test-dir` 与 `-B` 的值是否一致，再用 `-N` 查看实际名字 |
| `Killed` 出现在编译期间 | 内存不足是可能原因之一。用 `-j 1` 重试并检查系统资源 |

**小练习**　在终端执行 `cd examples/week2`，再执行 `pwd`。怎样回到刚才的根目录？答案是 `cd ../..`，因为要依次退回 `examples` 和 `MiniAccel`。下文的命令都从项目根目录开始。

[下一节 · 写第一个 C++ 程序](cpp_basics.md)
