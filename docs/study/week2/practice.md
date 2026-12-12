# 第 7 天 · 用测试回答“我怎么知道它做对了”

今天的目标是独立说清一项测试安排了什么、检查了什么、还有什么不能确定。先完成[第一天的 Debug 构建](getting_started.md)。如果之前已经完成，直接运行下面的命令。

## 1. 从单项到全套

```sh
ctest --test-dir build/week2-learn -R '^runtime_lifetime$' -V
ctest --test-dir build/week2-learn --output-on-failure
```

第一条命令详细显示一个测试。第二条运行整个目录中登记的测试。看到 `Start` 表示开始，`Passed` 表示该测试的检查通过。`Failed` 表示运行失败，`Timeout` 表示测试进程超出了 CTest 的时间限制。`Skipped` 表示跳过，不能算它通过了。测试进程超时与程序主动调用 `task->wait(0)` 得到 Timeout 是两回事，后者有时正是断言期望的行为。

在本次 Debug 版本中应有 19 个 CTest 条目。一个条目可以检查很多情况，例如 `runtime_stress` 组合了 4 种提交线程数和 4 种 Stream 数。正式规范里的 RT、ST、KT 分别用于标识 Runtime 场景、压力场景和内核场景。一个 CTest 条目可能同时覆盖几个编号的一部分。

## 2. 跟读一次关闭测试

打开 [test_runtime.cpp](../../../tests/integration/test_runtime.cpp)，搜索 `AdmissionAndLifetime`，再找到 `auto closing =`。先读这一小段，暂时忽略其他场景。花括号里的 `{2, 1}` 对应最多两项未完成的 Runtime 任务、最多一项后台在途任务。

| 先做什么 | 此时为什么不会碰巧通过 |
|---|---|
| 暂停后台执行，提交 running | 先用 `WaitSubmitted` 确认后台已接收，任务还没有结束 |
| 同一条流再提交 queued | 它排在 running 后面，不能越过前驱 |
| 新建一个线程执行 close | 主线程仍可以检查系统是否已经开始关闭 |
| 继续尝试提交，直到返回 Closed | 关闭开始前容量已满，应得到 QueueFull。看到 Closed 才能确定关闭流程已接管 |
| 恢复后台，等待关闭线程退出 | `join()` 等这个线程执行结束，之后再检查它写入的 close_status |
| 核对两个 Task | running 应完成，queued 应取消。两项都能取回各自的最终结果 |

`std::thread closer([&] { ... });` 里的 `[&]` 表示这段匿名函数通过引用使用外面的局部变量。被引用的变量必须活到线程不再使用它们。这里主线程在离开函数前调用 join。

再往下看 `orphan_context.reset()`。即使 Context 的外层对象已经销毁，Buffer 仍保留映射。第一次 shutdown 返回 Busy，原来写入的字节仍可读取。unmap 后再次 shutdown 才成功。这个测试解释了为什么资源关闭有时分成两次调用。

## 3. 给每个结论找证据

下面的名字都能放入 `ctest --test-dir build/week2-learn -R '名字' -V`。若需要直接运行测试程序，使用 `./build/week2-learn/test_runtime event`，最后一个参数是程序自己的场景名。

| CTest 名字 | 源码里搜索 | 重点看哪个结果 |
|---|---|---|
| `runtime_basic` | `Basic()` | 错误归属、越界和不支持的命令被拒绝，首次合法复制仍拿到序号 1 |
| `runtime_event` | `OrderAndEvents` | 旧屏障的后继已完成，最新标记仍能返回 Timeout |
| `runtime_lifetime` | `AdmissionAndLifetime` | 满额重试使用原编号，关闭时映射保活 |
| `runtime_failure` | `FailurePropagation` | 人为让第一项失败，后继报告依赖失败，字节保持 0x31 |
| `runtime_stress` | `Stress()` | 各组合中每个提交线程提交 32 项。收集序号排序后应从 1 连续递增 |
| `runtime_fast` | `FastCompletions` | 10,000 项 NOP 都能等到完成，序号逐项匹配 |
| `runtime_vector_add` | [示例的 main](../../../examples/week2/runtime_vector_add.cpp) | 从输入复制到输出校验的整条路径可用 |

`#ifndef NDEBUG` 表示只有编译时未定义 NDEBUG 才保留这段代码。这里的 Release 构建禁用了暂停和故障注入开关，`runtime_lifetime` 与 `runtime_failure` 会跳过。读[历史 Release 日志](evidence/release.log)时，即使看见 100%，也要继续往下找跳过项。

## 4. 初学者怎样读一条失败信息

假设你在第 2 天看见 `invalid delay`。先确认它出现在哪个阶段。若连 accepted 都没打印，优先检查提交参数。若已经打印 accepted，接下来却看到 `task wait timed out`，先核对毫秒单位、等待时限和前置任务。若已经取回结果但状态是 Failed，再查任务本身和它的依赖。每次只改一个条件，重新编译再试。

如果 CTest 打印类似 `test_runtime.cpp:某行: 条件 failed`，打开对应行，圈出条件中期望的值，再往上找实际值来自哪个调用。先运行失败的单项，修正后再跑全套。对于偶发的顺序问题，优先找缺失的依赖和同步条件。简单增加 sleep 只能改变本次执行时机。

## 5. 为什么有了测试还需要 Sanitizer

普通断言能检查程序员明确写出的条件。另一些错误可能碰巧没有改变最终数字，例如释放内存后又读了一次旧地址。Sanitizer 是编译时加入额外检查、运行时报告异常的工具。

| 工具 | 本项目里值得检查的例子 |
|---|---|
| ASan，地址检查 | 访问数组末尾之外，或任务还在读已经释放的 Buffer |
| UBSan，未定义行为检查 | 有符号整数溢出或不符合要求的对齐访问 |
| LSan，泄漏检查 | 程序结束时仍有失去可达引用的分配 |
| TSan，线程竞争检查 | 两个线程未经同步访问同一变量，而且至少一方写入 |

[验收记录](acceptance.md)列出了各自的配置、构建和运行命令。第一次阅读可以只比较[默认 TSan 失败日志](evidence/tsan-default-failed.log)和[重跑日志](evidence/tsan.log)。前者出现 `unexpected memory mapping`，说明检查工具在部分进程启动时就遇到地址布局问题。后者在调整该次进程的地址随机化设置后完成了测试。默认沙箱中的 LSan 也因跟踪权限受限而失败，后来在沙箱外保留泄漏检查重跑。工具没有启动成功时，不能据此判断程序有没有错误。

## 6. 合上笔记试着回答

1. 程序打印加法任务序号 3，此时一共提交了几项？如果只等第 3 项，读哪块内存有风险？
2. A 记录 E，B 等 E，C 再次记录 E。B 的后继是否一定要等 C？主线程此时调用 Event 的 wait 呢？
3. 两次 map 成功，只 unmap 一次。close 返回 Busy 以后，应该再 map 一次吗？
4. 子进程把局部变量从 7 改为 99，父进程怎样知道 99？它自己的变量是多少？
5. Hello 模块打印 loaded 并成功卸载，能否据此声称设备能响应查询？

**对照答案**

1. 打印时四项都已提交，示例还完成了同步。单等第 3 项只能保证成功时 output 已写好，stage_result 仍可能在复制。
2. B 保存的是 A 那次记录。主线程等待调用瞬间最新的记录，即 C 的那次。
3. 关闭中禁止新映射。解除剩下的一次映射，再重试关闭。
4. 子进程通过管道写入整数的字节，父进程用另一个变量接收 99，原变量仍为 7。
5. 不能。Hello 只注册加载与卸载函数。还需要实际字符设备、打开设备和查询接口的测试。

最后试着不用源码讲一遍自己的程序。说清楚谁接收命令、谁真正执行、谁通知等待者，以及最后一个使用者何时可以释放内存。再回到[学习目录](README.md)，复习还讲不清楚的那一节。
