# 软件模拟基准

在仓库根目录运行。输出目录须全新，防止覆盖原始记录。Release 保留 NDEBUG，通过 src/runtime/measurement.hpp 读取已终态的 TaskRecord。只有 Debug 有暂停、失败注入等控制。

```bash
cmake -S . -B build/w6-release -DCMAKE_BUILD_TYPE=Release -DMINIACCEL_VM_TESTS=OFF
cmake --build build/w6-release -j4
build/w6-release/miniaccel_bench --backend cpu --workload nop \
  --contexts 1 --producers 1 --streams 32 --max-pending 256 --max-inflight 16 \
  --warmup 200 --iterations 10000 --runs 5 --output build/w6-results/cpu-s32
python3 benchmarks/summary.py --test
python3 benchmarks/summary.py build/w6-results/cpu-s32
```

每轮重建 Runtime，预热后等所有任务终态。每个生产者最多持有 max(1, pending / producers) 个尚未等待的任务，按投递次序等最老任务。多生产者共同起跑，按下标交错投递，不能用线程返回次序推断 TaskToken。每轮序号从 warmup + 1 开始逐一查重，截断或校验失败的轮次保留日志并判 INVALID。CSV 的 run_cpu_ns 和 run_queue_full 是各轮总数，重复写入每行，汇总只取一次。进程 CPU 时间用 std::clock，起跑至 join，含等待处理。全程不在采样窗口输出任务记录。

延迟单位 ns。submit 取成功调用的返回减入口，E2E 取 terminal 减 accepted。吞吐为成功数除以最晚 terminal 与最早 accepted 的时间跨度。依赖、派发分别止于 ready、backend_submit。CPU 以 steady_clock 的 backend_complete 切分后端和收尾。Kernel 的 backend_complete 是 ktime_get_ns 原值，后端执行与收尾两段不可直接计算。改列从 submit 到用户态 pollCompletions 返回的 to_receive 及此后至终态的 after_receive，前者含读取和批处理，后者含路由锁等待。分位用升序第 ceil(p×N) 项，中位数取中间两项平均或中项。跨轮按每轮指标等权求算术平均和样本标准差。

主组 64 流单生产者，以吞吐为主，检查收尾均值、P99 和进程 CPU。另看单流代价与 32 流 4 生产者。用独立 Release 目录加 -DMINIACCEL_SCAN_STATS=ON 记录两处扫描的访问次数和耗时，包含预热和读钟开销。正式样本关闭该选项。对照脚本的三个位置参数依次为 A、B 可执行文件和新输出目录。每组交替 AB/BA，每版 5 次独立进程，单轮 10000 次 NOP。

可选工作负载使用 --workload delay --delay-ms 1 或 10 或 100，以及 --streams 1 --workload copy 或 vector-add 配合 --bytes。计算组在预热后清零输出，同流串行写，最后核对整块结果。100 ms 时每轮可降至 100 个正式任务。Kernel 只在隔离客体测量，脚本经串口带回压缩 CSV 并校验后汇总。

## 2026-12-27 宿主对照

**结论为未达成稳定优化**。最终保留 A。两个候选单独对比 A，第二轮重测 A，避免跨时段混合。环境为 Linux 7.0.0-44-generic x86_64，Intel Core i9-13900HX，4 个 CPU worker，Release，软件模拟。运行在受限开发环境中，未固定频率或隔离物理核心。宿主绝对值不代表裸机或加速器。基准、容量、worker 数、预热、等待和投递策略相同，正式计时与 QEMU 长测分开。

|版本|Git SHA|改动|
|---|---|---|
|A|b0a658729f6c67738291cf32d01c835e2480ef3f|逐条获取两把锁，扫描 Stream 队首|
|B|15a4ac14ebd83f574fc4e17012d2c7c47456972f|按 BackendTaskId 低位分 1024 桶，用每条 Stream 已有对象中的弱引用串联冲突，提前分配，不改变 REAP|
|B2|2267c23726bd669ce685bc86450784b61e18cf2f|回到 A 的匹配算法，复用同批路由锁，每次至多 32 条，遇到 Buffer 或 REAP 就退出锁区|

### 热点与决策

A 的独立诊断中，64 流下含预热 10200 个任务。调度器访问 14661 个队首，扫描耗时 11.59 ms，背压重试 266 次。完成匹配访问 330892 个队首，扫描耗时 38.25 ms。B 分别为 12438 次、11.00 ms、404 次，以及 10200 次、7.07 ms。缩短了一处锁内扫描并未稳定缩短整条路径。单流两版均访问 10200 个完成队首，扫描耗时由 13.07 增至 14.71 ms。这里是带读钟开销的一次诊断，不能用这些数字计算正式吞吐增益。

A 的独立 strace -f -c 采样中，1000 个正式任务另加预热，记录 9778 次 futex，占跟踪系统调用累计时间 97.35%。该比例不等于运行时间占比，也不能归因到某一把锁。补充计数发现 64 流 10200 条完成由 753 批返回，最大 43 条，单流则每批 1 条。因此 B2 尝试减少重复加锁。批量持锁也会延迟调度线程和生产者获得主锁。

下表为每组 5 轮独立进程的均值 ± 样本标准差，每版每组 50000 个正式样本。P99 列是各轮 P99 的均值。吞吐变化按 (B−A)/A，P99 降幅按 (A−B)/A，负降幅表示变慢。胜轮按相同轮号的吞吐比较。每轮的各段统计见本地 benchmark-summary.json。

### B 对 A

64 流仅 3 轮吞吐上升，32 流有 4 轮下降且 P99 变差，撤下索引。

|流/生产者|A task/s|B task/s|吞吐变化|A P99 ms|B P99 ms|P99 降幅|A 收尾 µs|B 收尾 µs|A CPU µs/任务|B CPU µs/任务|吞吐胜轮|
|---|---|---|---|---|---|---|---|---|---|---|---|
|1/1|1023.48 ± 86.70|1026.62 ± 51.97|+0.31%|314.31 ± 19.26|316.66 ± 19.92|-0.75%|266.75 ± 19.22|270.12 ± 15.35|652.14 ± 12.11|661.36 ± 8.14|3/5|
|4/1|2656.16 ± 84.06|2646.09 ± 154.32|-0.38%|109.25 ± 1.79|109.21 ± 4.17|+0.04%|485.75 ± 28.57|477.08 ± 35.98|331.82 ± 11.82|346.13 ± 19.72|3/5|
|8/1|3999.02 ± 87.10|4078.37 ± 140.50|+1.98%|73.05 ± 2.97|70.43 ± 3.32|+3.58%|682.38 ± 8.77|672.63 ± 26.38|227.28 ± 19.60|219.04 ± 28.40|5/5|
|16/1|6887.63 ± 268.25|6870.64 ± 303.21|-0.25%|44.89 ± 3.67|47.55 ± 4.70|-5.92%|749.18 ± 22.81|754.18 ± 40.97|127.97 ± 7.36|128.63 ± 9.74|2/5|
|32/1|7824.85 ± 526.55|7420.12 ± 921.19|-5.17%|39.84 ± 4.91|43.23 ± 7.35|-8.48%|876.77 ± 154.12|1055.60 ± 333.44|120.75 ± 27.38|138.50 ± 43.94|1/5|
|64/1|8045.54 ± 365.32|8255.36 ± 253.35|+2.61%|38.78 ± 4.90|36.83 ± 4.12|+5.03%|956.70 ± 132.07|901.41 ± 159.72|113.17 ± 10.81|110.05 ± 8.31|3/5|
|32/4|6915.80 ± 306.63|6826.62 ± 378.06|-1.29%|48.15 ± 6.83|47.11 ± 4.60|+2.18%|1105.77 ± 62.27|1066.65 ± 116.64|148.42 ± 12.51|149.75 ± 18.25|3/5|

### B2 对重新测量的 A

64 流平均收益只有 0.26%，5 轮中仅 1 轮上升。32 流 4 生产者组有所改善，但单生产者 4、16、32 流吞吐和 P99 均退化。按预先确定的主组判断，撤下该候选。

|流/生产者|A task/s|B task/s|吞吐变化|A P99 ms|B P99 ms|P99 降幅|A 收尾 µs|B 收尾 µs|A CPU µs/任务|B CPU µs/任务|吞吐胜轮|
|---|---|---|---|---|---|---|---|---|---|---|---|
|1/1|1107.96 ± 95.99|1138.65 ± 86.80|+2.77%|286.98 ± 93.15|254.10 ± 24.63|+11.46%|250.42 ± 25.09|246.40 ± 14.77|686.20 ± 21.74|662.28 ± 17.67|5/5|
|4/1|2429.16 ± 204.88|2384.85 ± 219.53|-1.82%|161.48 ± 53.85|177.59 ± 66.89|-9.98%|491.14 ± 35.83|484.58 ± 47.25|438.46 ± 52.87|459.99 ± 58.11|1/5|
|8/1|3694.45 ± 262.91|3885.45 ± 373.30|+5.17%|138.78 ± 107.44|84.57 ± 13.15|+39.06%|737.83 ± 56.64|685.92 ± 84.35|296.15 ± 19.26|298.47 ± 58.93|4/5|
|16/1|6554.36 ± 351.65|6339.29 ± 646.21|-3.28%|49.35 ± 10.63|51.02 ± 4.63|-3.39%|796.69 ± 69.04|819.85 ± 113.64|151.26 ± 16.15|170.78 ± 41.38|2/5|
|32/1|7696.28 ± 260.12|7593.95 ± 681.05|-1.33%|38.76 ± 2.43|44.11 ± 5.37|-13.80%|929.07 ± 89.17|931.14 ± 179.22|123.15 ± 13.70|130.14 ± 29.72|3/5|
|64/1|8104.88 ± 358.47|8126.26 ± 597.97|+0.26%|36.00 ± 3.04|35.80 ± 3.46|+0.57%|927.45 ± 217.35|876.20 ± 76.84|110.42 ± 10.71|112.49 ± 12.76|1/5|
|32/4|6590.54 ± 525.72|6877.37 ± 135.03|+4.35%|48.72 ± 5.59|46.58 ± 3.64|+4.39%|1234.97 ± 166.58|981.94 ± 34.85|166.02 ± 28.50|145.26 ± 5.67|4/5|

### 从提交复跑

```bash
set -euo pipefail
root=$(mktemp -d)
for sha in b0a6587 15a4ac1 2267c23; do
  mkdir "$root/$sha"
  git archive "$sha" | tar -x -C "$root/$sha"
  cmake -S "$root/$sha" -B "$root/$sha-build" -DCMAKE_BUILD_TYPE=Release -DMINIACCEL_VM_TESTS=OFF
  cmake --build "$root/$sha-build" --target miniaccel_bench -j4
done
for candidate in 15a4ac1 2267c23; do
  bash benchmarks/compare.sh "$root/b0a6587-build/miniaccel_bench" \
    "$root/$candidate-build/miniaccel_bench" "$root/ab-$candidate"
  python3 benchmarks/report.py "$root/ab-$candidate"
done
```

运行日志、逐轮数据及校验方法见[索引](../docs/study/week6/evidence/index.tsv)。两版 B 的目录分别为 candidate/compare 和 candidate/B2-fixed，内部 ab 目录均按组名、A 或 B、独立轮号存放。诊断轮单独保留。B2 与 A 除验证、打包工具及注释空格外，参与 NOP 计时的实现只有 completionLoop 改动。

## 保留版本的补充实测

主机编译器为 GCC 13.3.0。每行 5 轮。除 100 ms DELAY 因总时长采用每轮 100 次外，每轮 1000 次，另有 200 次预热。CPU 计算组用 1 流，COPY 的尺寸为字节，ADD 的尺寸为两个 float32 输入各自的字节数。Kernel 数据来自单独的 QEMU 客体，8 流 1 生产者。

|环境与负载|task/s|各轮 E2E P99，ms|同步 QueueFull 总数|
|---|---|---|---|
|Kernel NOP|882.46 ± 50.32|334.41 ± 23.94|0|
|CPU add-4096|874.58 ± 40.08|312.24 ± 20.56|0|
|CPU add-4194304|243.73 ± 2.16|1085.32 ± 20.01|0|
|CPU copy-1048576|682.62 ± 7.11|392.38 ± 5.53|0|
|CPU copy-4096|930.51 ± 66.33|295.79 ± 7.30|0|
|CPU copy-8388608|258.02 ± 8.81|1024.51 ± 39.08|0|
|CPU delay-1|346.66 ± 36.50|814.46 ± 106.47|0|
|CPU delay-10|82.87 ± 2.68|3202.43 ± 137.57|0|
|CPU delay-100|9.81 ± 0.03|10093.94 ± 33.45|0|

Kernel NOP 从下发到用户态收到通知的均值为 3.30 ms，之后至终态为 2.40 ms。E2E 还包括此前的依赖与排队。所有正式轮成功完成，失败和取消为零。

### BM-07 未池化对照起点

每轮分配再释放 4096 字节 Buffer，预热 200 次后采 1000 次，独立运行 5 轮。统计 allocateBuffer 和最后一个 shared_ptr reset 的调用时长，无映射、无 TaskToken。内核分配包括 ioctl 和 vmalloc_user。未实现池化、复用或 trim，BM-07 仅部分覆盖。

|环境|分配均值 µs|释放均值 µs|
|---|---|---|
|CPU|1.86 ± 0.41|1.17 ± 0.30|
|Kernel|303.35 ± 59.88|166.18 ± 39.96|

复跑 CPU 补充实验使用以下命令。Kernel 两组由 [bench 客体入口](../scripts/run_week6_vm.sh) 一次采集，输出放在脚本打印的独立 archive 路径。解码、校验或样本数不正确均返回失败。

```bash
cmake --build build/w6-release --target miniaccel_buffer_bench miniaccel_bench -j4
out=$(mktemp -d)
bash benchmarks/extra.sh build/w6-release/miniaccel_bench "$out/extra"
build/w6-release/miniaccel_buffer_bench cpu > "$out/buffer-raw.csv"
python3 -B benchmarks/buffers.py "$out"
```

两轮 A/B 的可审查逐轮结果见 [rounds.csv](../docs/study/week6/evidence/rounds.csv)。CSV 中比较标签 index、batch 对应两次独立试验，B 列分别代表索引版和批量版。

## 终版 A3/C 独立复现

[本轮报告](../docs/study/week6/final/performance.md)使用 80 个正式进程和 20 个低窗口进程。上文及原 Week 6 文档中 B、B2 的 140 轮属于历史实验。以下在包含本地实验提交的仓库根目录执行。先确保没有 QEMU、编译或 Sanitizer 负载。

```bash
set -eu -o pipefail
root=$(mktemp -d)
for v in A3 C; do
  sha=6a1c8f16dc2c91f04725a8628721f3725e0e8922
  if [ "$v" = C ]; then sha=3246d43a628f7bd452d381e74200739fd21dbe26; fi
  mkdir "$root/$v"
  git archive "$sha" | tar -x -C "$root/$v"
  (cd "$root/$v"
   cmake -S . -B build/perf -DCMAKE_BUILD_TYPE=Release -DMINIACCEL_VM_TESTS=OFF -DMINIACCEL_SCAN_STATS=OFF -DMINIACCEL_SANITIZER=
   cmake --build build/perf --target miniaccel_bench -j4
   python3 benchmarks/summary.py --test)
done
FINAL_PAIRS=1 bash benchmarks/compare.sh "$root/A3/build/perf/miniaccel_bench" "$root/C/build/perf/miniaccel_bench" "$root/pairs"
python3 benchmarks/report.py "$root/pairs"
python3 benchmarks/decision.py "$root/pairs"
```

目录 A 对应 A3，B 对应 C。decision.json 中 performance_pass 只评估性能，另需独立评估正确性。去掉 FINAL_PAIRS 保留旧七组五对。诊断时另建 build/stats，加 `-DCMAKE_CXX_FLAGS=-DMINIACCEL_SLOT_STATS`，分别跑 1、64 流，其他参数同正式组，改为 `--runs 5`，保存 stderr。不得混入配对。
