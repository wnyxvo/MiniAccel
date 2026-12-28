# 面试终版进度

从 ef5333bf9f2b1d45f6f89141b72831567cc230f2 独立建树，排除原 runtime 和示例未提交修改。STAGE=initial bash scripts/run_week6_host.sh debug 返回 0，见 results/2026-12-28/ef5333*/initial/debug/host.Rrx3gww9。以下路径以 results/UTC日期/SHA 为根。

采样前锁定 A3 原扫描与 C。CPU NOP 1 Context，pending 256、inflight 16，200 预热 + 10000 正式，单进程单轮。64 流单生产者 10 对交替 AB/BA 各五，吞吐均值至少 +3%，至少 8 胜，P99 与 CPU/task 均值各最多 +5%。1/1、32/1、32/4 吞吐最多 -5%、P99 最多 +10%。非主组含 4/1、8/1、16/1 各五对。另 1/1 窗口 1、16 各五对只作解释。要求数据完整、正确性全过、无不可解释回归，否则恢复扫描。工程门槛，不作显著性推断。不再试其他优化。

A3 前置测试首次运行 test_cpu_slots 返回 134，因工作队列容量 1 先拒绝。填充改用有限重试，保留满槽精确断言。cmake --build build/w6-debug --target test_cpu_slots -j4 与 ctest --test-dir build/w6-debug -R cpu_slots --repeat until-fail:20 返回 0。
