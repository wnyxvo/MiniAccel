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
