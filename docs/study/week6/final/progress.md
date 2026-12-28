# 面试终版进度

从 ef5333bf9f2b1d45f6f89141b72831567cc230f2 独立建树，排除原 runtime 和示例未提交修改。STAGE=initial bash scripts/run_week6_host.sh debug 返回 0，见 results/2026-12-28/ef5333*/initial/debug/host.Rrx3gww9。以下路径以 results/UTC日期/SHA 为根。

采样前锁定 A3 原扫描与 C。CPU NOP 1 Context，pending 256、inflight 16，200 预热 + 10000 正式，单进程单轮。64 流单生产者 10 对交替 AB/BA 各五，吞吐均值至少 +3%，至少 8 胜，P99 与 CPU/task 均值各最多 +5%。1/1、32/1、32/4 吞吐最多 -5%、P99 最多 +10%。非主组含 4/1、8/1、16/1 各五对。另 1/1 窗口 1、16 各五对只作解释。要求数据完整、正确性全过、无不可解释回归，否则恢复扫描。工程门槛，不作显著性推断。不再试其他优化。

A3 前置测试首次运行 test_cpu_slots 返回 134，因工作队列容量 1 先拒绝。填充改用有限重试，保留满槽精确断言。cmake --build build/w6-debug --target test_cpu_slots -j4 与 ctest --test-dir build/w6-debug -R cpu_slots --repeat until-fail:20 返回 0。

A3 6a1c8f16dc2c91f04725a8628721f3725e0e8922 → C 3246d43a628f7bd452d381e74200739fd21dbe26，差异仅 cpu_backend.{hpp,cpp}。两个 git archive 各自 perf-build 下 CMake Release 和独立诊断构建、summary.py --test、test_cpu_slots 均 0。C 的 STAGE=candidate bash scripts/run_week6_host.sh debug/release/asan/tsan 均返回 0，TSan 首轮 8（21 条地址映射冲突、4 个段错误），setarch x86_64 -R 后 28/28。详见 candidate 各 commands.tsv。

FINAL_PAIRS=1 bash benchmarks/compare.sh build/{A3,C}/build/perf/miniaccel_bench OUT，report.py、decision.py 均 0，C/formal/run.Wm7nGqNC/pairs 共 100 轮。各版 diagnostic 下 1 和 64 流各五轮也返回 0。64/1 +3.42% 仅 6/10，32/1 -7.40%，否决。git revert --no-edit 3246d43 得 26adf80587e5a78bf836680af924c02edd1533c3，与 A3 整树 diff 为空。性能开发结束。

26adf80 上 M4 专项预检。tsan-diagnosis/run.KmJH5oDF 的 gdb 捕获 test_task_state 在 _dl_init → __tsan::InitializeAllocator → internal_mmap 段错误。preflight/run.SwSkteIa 编译歧义返回 2，限定 miniaccel::Opcode 后重新构建并执行 bash scripts/run_week6_vm.sh build/pre st005 返回 0（preflight/run.Kq9wNqa4），两层三档 18 个有效周期，随后增加显式 admitted、terminal 字段。以下冻结 F，重新构建核对全部证据。

F = 30e2b4429e96a59f8f53785b33b95e60f59fa091。全新目录 bash scripts/run_week6_host.sh debug/release/asan/tsan 结束均 0，TSan 初次 8，重跑 0。F-host 各命令返回 0，唯 kernel_buffer 缺设备预期 1。F-build 重新构建模块及 VM Debug、ASan、Release 全部 0。A3/F 的 runtime.cpp.o 与 cpu_backend.cpp.o Release 哈希一致。F-VM 从 W4 开始串行运行，后接 F-extra、F-stress。原始日志以各目录 commands.tsv 为准。

F-VM/run.EsF9v6Yy 七个入口全 0，含 Debug 和 ASan 专项各 18 个有效周期。F-extra/run.2SQZzOi8 三条命令全 0。F-stress/run.qATzo3I3 返回 0，19 组后 1800.09 秒单流完成 76528，清零。TSan 独立复现和预检失败详见验收报告。F 之后仅文档及脱敏证据。原树 diff SHA-256 保持 3efe9b969af023685d1a029637f82a20415b909cbbf12d4fd24c044443b1f8fd，暂存为空。

终检通过。539 个原始文件经 sha256sum --quiet -c results/week6-final-sha256.txt 校验，清单摘要 bb410c17c68e3b87e562850215e131377cb6b7efcca17ff193c38ecbca225614。复跑短演示、脚本语法、文档链接、改动行格式、公开头与规范差异检查均通过。
