# 面试版验收与归档

运行 SHA 为 `30e2b4429e96a59f8f53785b33b95e60f59fa091`，以下记为 F。源代码以该版本为准，文档提交独立。正式规范未改。起点及 A3/C 撤回见[进度](progress.md)。

## ST-005 通过

单元格中的两数依次为 Debug、用户态 ASan/UBSan。每行每配置三个有效周期，均尝试三次。按层分开相加，无跳过或无效周期。每个 Runtime 周期 pending=256，前端 QueueFull 和无 ioctl 的 Backend 拒绝均 0。原生无前端。其他提交错误、重复或缺失均 0。

|层|D|流|提交尝试|提交 EAGAIN|成功=唯一完成=REAP 调用=成功 REAP|同 Context 回填|
|---|---|---|---|---|---|---|
|原生|1|无|12 / 12|6 / 6|6|每次 1|
|原生|4|无|30 / 30|6 / 6|24|每次 4|
|原生|16|无|102 / 102|6 / 6|96|每次 16|
|Runtime|1|4|223 / 197|208 / 182|15|每次尾部 1|
|Runtime|4|16|264 / 229|213 / 178|51|每次尾部 1|
|Runtime|16|32|301 / 258|202 / 159|99|每次尾部 1|

[Debug 明细](evidence/debug.csv) · [汇总](evidence/debug.json) · [ASan 明细](evidence/asan.csv) · [汇总](evidence/asan.json)。原生每次完整回填首序号 D+1，探测失败输出保持哨兵。Runtime 每周期准入数等于唯一终态数与驱动成功数，尾部序号为流数加一。原生行中的应用专属计数 0 表示不适用。各周期均关闭、序号连续。CSV 中 retries 仅指样例 Token 的拒绝次数。

## 宿主回归

按 `bash scripts/run_week6_host.sh debug` 运行，另将末参依次换成 release、asan、tsan。下列配置均为 VM_TESTS=OFF。宿主缺设备，未装载任何模块。

|项目|结果|
|---|---|
|Debug|28/28，历史 27 项加 cpu_slots|
|Release|注册 23，通过 21，runtime_lifetime、runtime_failure 按设计跳过。无调试专属 backend_close_races 和 routing 四项|
|ASan/UBSan|28/28，泄漏检测开启|
|TSan|首轮退出 8，24 个映射错误、kernel_backend_unit 段错误，setarch x86_64 -R 重跑 28/28，退出 0。无数据竞争报告|
|重复|Debug 四项 routing 各 50 次、cpu_slots 20 次，全部 0|
|示例和工具|summary.py --test、runtime_vector_add 退出 0。kernel_buffer 预期退出 1，open errno=2，无回退|

status、task_state、bounded_queue、thread_pool 对应 UT-001～005，另含 UT-006～010、Runtime absent/basic/event/dag/lifetime/failure/stress/fast、Kernel Backend、关闭竞争、early/reverse/pressure/reap、UAPI layout、Linux 进程映射和两项 VectorAdd。TSan 首次 GDB 搜索 32 次未命中段错误，返回 1。后续复现栈为 _dl_init → __tsan::InitializeAllocator → internal_mmap，发生在 main 之前。固定进程布局后单独重复该项 20 次通过。无全局参数改动。

## QEMU 实际执行

两套模块均从 F 清理后重建，匹配 Linux 7.0.0-44-generic。Kbuild 提示编译器、pahole 与内核构建环境不同，缺 vmlinux 跳过 BTF。TCG 双 vCPU，768 MiB，串行启动。kernel 标签 11 项只在宿主列举。客体 PID 1 逐项执行、检查新增 dmesg、卸载及节点、类、注册清理。客体 ASan/UBSan 仅覆盖用户态，未执行内核 KASAN、lockdep、kmemleak。

|入口|实际结果|
|---|---|
|W4|原生异步通过，取消 15，另 100 次装卸，101 次检查清零|
|W5 async|8 流累计 NOP 10000，REAP 10000，取消 0|
|functional|1000 Context、10000 Buffer、共享映射和 FREE 后存活、4097 字节验证、Busy 后 unmap 重试。19 组 4736 笔，前端拒绝并重投 44146 次，另 1000 DELAY|
|ASan functional|相同覆盖，19 组 4736 笔，前端拒绝并重投 48214 次，另 1000 DELAY|
|st005 与 ASan st005|均通过上述两层三档和卸载校验|
|Release bench|8 流单生产者 Kernel NOP 5 × 1000，1003.35 ± 60.88 task/s，完整任务与 Buffer CSV 已回传并汇总|
|宿主 Release 复核|64/1 CPU NOP 5 × 10000，8133.02 ± 302.08 task/s。extra.sh 三种 COPY、两种 VectorAdd、三种 DELAY 和 Buffer 汇总通过|

独立复核与先前配对时间和负载环境不同，未同步跑对照，绝对值差异不能归因于优化。A3 和 F 的 Release runtime.cpp.o、cpu_backend.cpp.o 分别逐字节一致。Release 不含注入符号。仅旧 strace smoke 命令局部关闭泄漏检测，宿主 ASan 和客体专项保留默认检测。

### 长测通过

F-stress 先执行 19 组，成功 4736，前端同步 QueueFull 40218 次，每次重投，唯一终态与 REAP 各 4736。随后用单 Context、单流逐笔等待 10 ms DELAY，1800.09 秒完成 76528 笔，无拒绝和重投，关闭后确认数 76528。两段合计 81264 次确认。每千次记录 VmHWM，首次 5060 KiB，随后 75 次均为 5064 KiB。没有持续多流满载 30 分钟的结论。两段均按 Debug 断言核对确认数。

八次客体命令均退出 0。所有卸载检查活动任务、Buffer、映射、字节、Context 归零，节点、设备类、模块与注册项消失。新增内核日志无未解释的 BUG、Oops 或 WARNING。原生 W4 的取消与其他场景分开。两种专项的原始日志均重新提取比对，另分别删除原生行、Runtime 行、成功标志或余额行，八个不完整输入全部遭拒。

[客体关键日志](evidence/guest.txt) · [复核与补充负载](evidence/review.csv) · [CPU Buffer](evidence/cpu-buffer.json) · [Kernel Buffer](evidence/kernel-buffer.json)

## 复跑

在 F 根目录执行。先准备匹配的 KERNEL 和 KDIR，若系统未安装 QEMU 则设置 QEMU_PKG 指向包含 bin、lib、share 的缓存目录。以下脚本仅在客体装卸驱动。

```bash
set -eu
for mode in debug release asan tsan; do bash scripts/run_week6_host.sh "$mode"; done
ctest --test-dir build/w6-debug -R '^cpu_slots$' --repeat until-fail:20 --output-on-failure
python3 benchmarks/summary.py --test
./build/w6-debug/runtime_vector_add
export KERNEL="${KERNEL:-$PWD/build/week3-vm/vmlinuz}"
KDIR="${KDIR:-/lib/modules/$(uname -r)/build}"
file "$KERNEL"
make -C "$KDIR" M="$PWD/examples/week2/hello_module" modules
make -C "$KDIR" M="$PWD/driver" W=1 modules
modinfo -F vermagic driver/mini_accel.ko
modinfo -F vermagic examples/week2/hello_module/hello_miniaccel.ko
for dir in build/w6-vm build/w6-vm-asan build/w6-vm-release; do
  type=Debug
  san=
  case "$dir" in *asan) san=address-undefined ;; *release) type=Release ;; esac
  cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE="$type" -DMINIACCEL_VM_TESTS=ON -DMINIACCEL_SANITIZER="$san"
  cmake --build "$dir" -j4
done
ctest --test-dir build/w6-vm -N -L kernel
VM_ARCHIVE=$(mktemp -d) bash scripts/run_week4_vm.sh build/w6-vm
VM_ARCHIVE=$(mktemp -d) bash scripts/run_week5_vm.sh build/w6-vm async
for dir in build/w6-vm build/w6-vm-asan; do
  bash scripts/run_week6_vm.sh "$dir" functional
  bash scripts/run_week6_vm.sh "$dir" st005
done
bash scripts/run_week6_vm.sh build/w6-vm-release bench
out=$(mktemp -d)
build/w6-release/miniaccel_bench --backend cpu --workload nop --streams 64 --contexts 1 --producers 1 --max-pending 256 --max-inflight 16 --iterations 10000 --warmup 200 --runs 5 --output "$out/main"
python3 benchmarks/summary.py "$out/main"
bash benchmarks/extra.sh build/w6-release/miniaccel_bench "$out/extra"
build/w6-release/miniaccel_buffer_bench cpu > "$out/buffer-raw.csv"
python3 -B benchmarks/buffers.py "$out"
bash scripts/run_week6_vm.sh build/w6-vm stress
```

## 本地原始归档

本轮文件均在独立工作树 results/2026-12-28/完整源码SHA/ 下。各级 commands.tsv 记录命令与实际退出码，environment.json 记录环境。F 下有 CTest XML、编译命令、串口、模块、压力与原始 CSV。大文件仅保存在本机。仓库根执行 `sha256sum --quiet -c results/week6-final-sha256.txt`。

|SHA 前缀|内容与子目录|
|---|---|
|ef5333b|initial/debug|
|6a1c8f1|A3 perf-build、diagnostic|
|3246d43|C perf-build、candidate、diagnostic、formal/run.Wm7nGqNC/pairs。A 为 6a1c8f16dc2c91f04725a8628721f3725e0e8922，B 为 3246d43a628f7bd452d381e74200739fd21dbe26|
|26adf80|tsan-diagnosis、preflight 工作中预检，非正式数据|
|30e2b44|final 四种宿主配置、F-host、F-asan、F-tsan-diagnosis、F-tsan-followup、F-build|
|30e2b44|F-VM/run.EsF9v6Yy 的 1～7 日志按 W4、W5、functional、st005.JBVrBpQ3、ASan functional、st005.x2xh6Wy0、bench 排列|
|30e2b44|F-extra/run.2SQZzOi8 和 F-stress/run.qATzo3I3|

## 冻结边界

G2、G3 延续[前次验收](../acceptance.md)规定范围，模块生命周期、双后端、路由和确认经 F 复核。ST-005 补齐，G4 仍缺 ST-007 非法反向环直接证据。G5 仍缺 BM-03 Kernel DELAY 曲线、BM-06 多 Context 与 Kernel 扩展曲线、BM-07 池化及 trim。可以冻结面试版，不能宣称 v1.0 正式验收通过。
