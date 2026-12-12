# 第 5 天 · 跟着第 8 号元素走完 VectorAdd

打开 [runtime_vector_add.cpp](../../../examples/week2/runtime_vector_add.cpp)，先找到 `int main()`。今天追踪下标 8，也就是从头数第 9 个数。先拿纸算出它应该等于多少，再跟着它从输入走到输出。

## 1. 读懂输入和单位

```cpp
constexpr size_t kElements = 1024;
constexpr size_t kBytes = kElements * sizeof(float);
```

`constexpr` 表示这里的值在编译时就能确定。`kElements` 计的是数，`kBytes` 计的是字节。这个项目使用 32 位浮点数，一个字节有 8 位，每个数占 4 字节。因此一个数组需要 1024 × 4 = 4096 字节。若把 1024 直接传给命令的 `bytes`，它只会处理前 256 个数。

循环中 `static_cast<float>(i)` 将整数下标转成浮点数，常量后面的 `f` 表示 float。按照源文件的公式代入即可。

| 下标 i | A = i × 0.25 | B = 2 − i × 0.125 | A + B |
|---|---|---|---|
| 0 | 0 | 2 | 2 |
| 1 | 0.25 | 1.875 | 2.125 |
| 8 | 2 | 1 | 3 |

下标 8 的值从第 32 字节偏移处开始，占用偏移 32、33、34、35。所谓偏移，就是相对一段内存开头要跳过多少字节。

## 2. 为什么示例里写了这么多 Require

第 2 天我们每调用一次就写一次 `if (!result.ok())`。示例把重复的判断放到两个同名的辅助函数中，编译器根据参数类型选择调用哪一个，这叫重载。

- 传给 `Require` 一个 Status，成功就继续，失败就用 `throw` 抛出错误。
- 传入 `Result<T>`，成功就取出 T 并返回。例如 `Require(context->createStream())` 得到的是可以直接使用的 Stream 智能指针。`std::move` 允许把临时结果中的值移交给调用者。
- `try` 包住主要步骤，`catch` 负责接住异常并打印错误。这个写法是示例自己选择的错误处理方式，公开接口仍然用 Status 和 Result 报告常规失败。

## 3. 六块 Buffer 分别装什么

Buffer 是一块由 Context 管理、大小明确的内存。调用者得到一个能操作它的对象，称为句柄。CPU 后端在主机内存中分配空间。示例用三块暂存区来展示输入、计算和输出的边界，所有复制都发生在 CPU 上。

```text
host_a → stage_a ──任务 1──→ input_a ─┐
                                      ├─任务 3─→ output ─任务 4─→ stage_result
host_b → stage_b ──任务 2──→ input_b ─┘
```

`host_a` 和 `host_b` 是普通 C++ 数组容器。图中从 stage_a 到 stage_result 的六块才是 Runtime Buffer。箭头表示数据流，四项任务在同一条 Stream 上依次执行。

先读写入第一块暂存区的语句。

```cpp
std::memcpy(Require(stage_a->map()), host_a.data(), kBytes);
```

从括号里面往外读。`stage_a->map()` 取得 CPU 可以访问的地址，`Require` 确认成功。`host_a.data()` 取得输入数组开头的地址。`memcpy` 的三个参数按“目的地址、源地址、字节数”排列。主线程执行完这句时复制已经结束。随后示例调用 `unmap()` 结束这次访问。CPU Buffer 的 map 返回已有内存的地址，和昨天对文件调用 Linux 的 `mmap` 实现不同。

## 4. 从提交追到结果

| 序号 | 示例中的动作 | 该任务成功后，下标 8 的数据在哪里 |
|---|---|---|
| 1 | `Copy(stage_a, input_a)` | input_a 中为 2 |
| 2 | `Copy(stage_b, input_b)` | input_b 中为 1 |
| 3 | `VectorAdd` 读取两个输入，写入 output | output 中为 3 |
| 4 | `Copy(output, stage_result)` | stage_result 中为 3 |

`Copy` 是示例定义的函数，只构造命令。`stream->submit` 才把命令交给 Runtime。这里的 Copy 把源放在前、目标放在后，顺序与刚才的 `memcpy` 相反。`VectorAdd` 的 `buffers` 顺序则是两个输入、一个输出。

**现在可以回答开篇的问题了。** 示例用变量 task 记住的是第三次提交返回的对象，所以打印 3。即使 `task->wait(5000)` 已经等到加法成功，第四项仍可能尚未完成。程序用 `stream->synchronize(5000)` 等到第四项结束，之后才读取 stage_result。

`static_cast<const float*>` 表示把地址按只读浮点数数组来使用。示例用 `std::fabs` 取误差的绝对值。参考值为 3 时，允许误差为 `0.000001 + 0.00001 × 3 = 0.000031`。循环验证全部 1024 项，程序只输出总结果。想亲眼看到 3，可以在示例副本的 result 取得地址之后、解除映射之前插入 `std::cout << result[8] << std::endl;`，用第 2 天的链接命令替换源文件和输出文件名后编译。

## 5. 三种常见内存错误

**范围错误。** 一块 16 字节的 Buffer，有效偏移从 0 到 15。从偏移 12 开始复制 4 字节刚好合适，复制 5 字节则越界。程序先检查 `offset <= size`，再检查 `bytes <= size - offset`，以免先把两个很大的无符号整数相加发生回绕。VectorAdd 还要求偏移和长度是 4 的倍数，并拒绝输入与输出使用同一 Buffer。

**过早释放。** 主线程提交后立即释放自己持有的 Buffer 指针，工作线程可能还没有开始。Runtime 在接受任务时保存强引用，直到任务到达最终状态才放手。即使调用者不保存 Task，队列也会继续管理这项工作。若想测试最后一份引用何时消失，还要记得 `command.buffers` 自己也保存了智能指针。

**映射没有配对。** 对同一个 Buffer 连续成功 map 两次，就要 unmap 两次。假设只解除一次就关闭 Context，关闭过程会拒绝新工作，排空任务后发现还有映射，返回 `Busy`。已有的地址仍要用原 Buffer 解除映射，然后重试 close。已经解除的地址不要继续读写。

## 6. 关闭时还有任务怎么办

`synchronize` 适用于需要结果的场景。`close` 开始收尾，尚未派发的工作可能取消，已经派发的工作需要等后台停止访问资源。想拿到完整结果，先同步并检查成功，再关闭。最后调用 `runtime.shutdown()` 结束后台线程。析构函数会尝试清理，显式关闭还能让调用者检查错误。

**自测**　一块 64 字节的 Buffer 最多装多少个本项目的 float？若跳过开头 8 字节，最多还能处理多少个？答案是 16 个和 14 个。先减去偏移，剩余 56 字节，再除以 4。

[下一课 · 读懂内核模块和驱动接口](kernel_module.md)
