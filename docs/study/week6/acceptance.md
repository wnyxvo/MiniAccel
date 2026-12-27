# Week 6 验收记录

测试编号均取自 [TEST_AND_BENCHMARK v1.0.1](../../specs/TEST_AND_BENCHMARK.md)。RUNTIME_SPEC §11 的旧编号不作为此处的测试 ID。证据按[本地索引](evidence/index.tsv)的步骤号对应同目录下的日志，原始大文件不入库。[校验值](evidence/manifest.txt)对应本地 results/week6-sha256.txt。初始工作区有两处用户修改，保留未提交；本轮 Runtime 差异单独暂存。对照从 Git 归档构建。

## 宿主复跑

在仓库根目录分别运行下列命令。脚本保存构建、清单、CTest XML、编译选项和独立退出码。Debug 另跑四项 routing 各 50 次。单个场景可用 `ctest --test-dir build/w6-debug --no-tests=error -R '^runtime_basic$' --output-on-failure`，替换测试名即可。宿主没有 /dev/mini_accel。

```bash
bash scripts/run_week6_host.sh debug
bash scripts/run_week6_host.sh release
bash scripts/run_week6_host.sh asan
bash scripts/run_week6_host.sh tsan
git diff --check aaa0ff6 HEAD
```

## 隔离客体复跑

安装静态 BusyBox、strace、cpio、gzip、kmod、QEMU 和匹配的 Kbuild。此处镜像、两个模块 vermagic 和客体 uname 均为 7.0.0-44-generic。若使用其他内核，同时覆盖 KERNEL 和 KDIR。QEMU 8.2.2，TCG、2 vCPU、768 MiB，临时 initramfs，无盘无网。旧入口可使用 build/week3-vm/pkg/usr 的缓存。只有客体 PID 1 加载模块。

```bash
set -euo pipefail
export KERNEL="${KERNEL:-$PWD/build/week3-vm/vmlinuz}"
KDIR="${KDIR:-/lib/modules/$(uname -r)/build}"
file "$KERNEL"
make -C "$KDIR" M="$PWD/examples/week2/hello_module" modules
make -C "$KDIR" M="$PWD/driver" W=1 modules
modinfo -F vermagic driver/mini_accel.ko
modinfo -F vermagic examples/week2/hello_module/hello_miniaccel.ko
cmake -S . -B build/w6-vm -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_VM_TESTS=ON
cmake --build build/w6-vm -j4
ctest --test-dir build/w6-vm -N -L kernel
VM_ARCHIVE=$(mktemp -d) bash scripts/run_week4_vm.sh build/w6-vm
VM_ARCHIVE=$(mktemp -d) bash scripts/run_week5_vm.sh build/w6-vm async
bash scripts/run_week6_vm.sh build/w6-vm functional
bash scripts/run_week6_vm.sh build/w6-vm stress
cmake -S . -B build/w6-vm-asan -DCMAKE_BUILD_TYPE=Debug -DMINIACCEL_VM_TESTS=ON -DMINIACCEL_SANITIZER=address-undefined
cmake --build build/w6-vm-asan -j4
bash scripts/run_week6_vm.sh build/w6-vm-asan functional
cmake -S . -B build/w6-vm-release -DCMAKE_BUILD_TYPE=Release -DMINIACCEL_VM_TESTS=ON
cmake --build build/w6-vm-release -j4
bash scripts/run_week6_vm.sh build/w6-vm-release bench
```

下表 W4、W5、F、S、K 分别指上述 Week 4、Week 5 async、Week 6 functional、stress 和 bench。只列举 9 个 kernel 标签用例不计成功。W4 和 W5 分开启动，分别期望取消 15 和 0。F 中 matrix 只跑短矩阵，不能替代 S。VM-ASan 检测用户态。未跑内核 KASAN、lockdep、kmemleak，未测 32 位、非 Linux 或真实硬件。卸载计数和 dmesg 只能说明观测范围内的情况。

## 驱动

|ID|入口与检查|结果|
|---|---|---|
|KT-001|W4 加载、open、QUERY、close、卸载|PASS|
|KT-002|W4 错归属、竞争销毁，F 循环 1000 次|PASS|
|KT-003|F 两个共享映射、页边界、10000 次完整循环|PASS|
|KT-004|F FREE 后 fork 读写、旧 token 失效|PASS|
|KT-005|F 私有、过长、未知页号拒绝，零长和未对齐 offset 可由系统调用层拒绝|PASS|
|KT-006|F 两次 open 各有自己的 Buffer，交叉 FREE 和 mmap 失败|PASS|
|KT-007|F dup 映射与释放|PASS|
|KT-008|W4 NOP/DELAY、重复 WAIT、QUERY、REAP|PASS|
|KT-009|W4 阻塞与非阻塞 read、poll、记录次序|PASS|
|KT-010|W4 + F reserved、错误指针、只读写回页、大小与配额|PASS|
|KT-011|W4 执行中 Destroy 返回 EBUSY|PASS|
|KT-012|F 最后一个 VMA 存活时 Busy，解除后销毁|PASS|
|KT-013|W4 队列 256、Context 限额及拒绝后的序号|PASS|
|KT-014|W4 运行中关闭，15 个排队 Job 被取消|PASS|
|KT-015|W4 FIFO 1024 满、回绕后核对 1025 条|PASS|
|KT-016|W4 额外 100 次装卸并核对节点与日志|PASS|
|KT-017|W4 + F 错 magic、size、字段、reserved，固定畸形输入集|PASS，未做无界随机模糊测试|

## Runtime

|ID|入口与检查|结果|
|---|---|---|
|RT-01|runtime_absent、W5 present 及能力位|PASS|
|RT-02|runtime_basic、W5 control，Context/Stream/Event 关闭和重开|PASS|
|RT-03|runtime_event、W5 async，DELAY 超时后最终成功|PASS|
|RT-04|runtime_basic、runtime_vector_add，边界与独立结果校验|PASS|
|RT-05|runtime_event，同流后继不越过前驱|PASS|
|RT-06|routing_reverse、runtime_event，跨流无隐式依赖|PASS|
|RT-07|W5 async、runtime_dag，跨流 record/waitEvent|PASS|
|RT-08|runtime_event 重录不改变旧 wait|PASS|
|RT-09|runtime_lifetime，CPU 任务持有 Buffer 至终态|PASS|
|RT-10|runtime_fast、W5 累计 10000 NOP 和 10000 次成功 REAP、routing_early|PASS|
|RT-11|runtime_basic，外域 Buffer 和 Event 同步拒绝|PASS|
|RT-12|F control，合法形状的三种计算均 Unsupported，下一 NOP 序号 1|PASS|
|RT-13|runtime_basic、runtime_stress、runtime_lifetime、routing_pressure、F，排序查重、拒绝不耗号、重试保留 Token|PASS，登记次数另核对 admitLocked 的唯一插入路径|

## 并发与故障

|ID|入口与断言|结果|
|---|---|---|
|ST-001|runtime_stress，CPU 16 组，排序无缺口，配合 TSan|PASS|
|ST-002|F matrix 同一 Context 的 1/2/4/8 生产者 × 1/2/4/8 流，起跑屏障，每生产者 64 笔|PASS|
|ST-003|F 另跑 2/4/8 Context，每个 Context 8 流，按归属检查终态、REAP|PASS|
|ST-004|F pending 1/16/256，full 仅统计同步拒绝，逐笔重投，按 Context 排序验证|PASS|
|ST-005|F inflight 1/4/16，W4 原生 EAGAIN，routing_pressure 注入两次 EAGAIN|部分，未逐组测到驱动 EAGAIN 次数|
|ST-006|runtime_lifetime 分别关闭 Stream 和 Context，同时 wait，W5 shutdown，backend_close_races|PASS|
|ST-007|runtime_dag 的 1024 次 record 和 1023 次跨流 wait，加上 runtime_event|部分，公开 API 无法构造反向依赖环|
|ST-008|backend_close_races 注入 SUBMIT EIO，根失败、后继 DependencyFailed、无 REAP|PASS|
|ST-009|W4 中断，routing_early 替身 poll 和 read 分别返回 EINTR|PASS|
|ST-010|W4 FIFO 预留槽满后拒绝，读出回绕、核对序号|PASS|
|ST-011|W5 10000 个 NOP，F 另跑 1000 个 DELAY，Debug 核对成功 REAP|PASS|
|ST-012|S 在最终代码上连续运行 1800.12 秒，77924 个 DELAY，逐笔等待，成功 REAP 数相同|PASS，限此负载|

S 的 19 组并发阶段累计完成 4736 个 NOP，同步拒绝再投 50259 次，见[分组计数](evidence/stress.csv)。随后单流 DELAY 循环的应用等待窗口为 1，进程 VmHWM 每千笔采样，首样 5168 KiB，从第 2000 至 77000 次均为 5172 KiB。最终 active、buffers、maps、bytes、live_contexts 均为 0。计数与 [checks.txt](evidence/checks.txt) 对应，不能推断内核绝对无泄漏。

ST-007 的可构造边只引用旧 marker。测试验证了未 record 拒绝、旧代际和跨流顺序。admitLocked 的前驱序号守卫靠源码复核，未为触发守卫而伪造公共对象。

### 构建和失败记录

- 起点 aaa0ff6，初次 Debug 配置、构建、CTest 25/25、runtime_vector_add 均返回 0。原有两处工作区差异见本地 local.diff。初次直接构建新 stress 目标未刷新 CMake，返回 2，重新配置后构建成功。一次并行修改接口期间 VM-ASan 链接旧对象失败，清洁重建返回 0。
- 新增测试使 A 有 26 个 Debug 测试，候选有 27 个。碰撞替身第一次把覆盖方法声明为 private，测试编译失败，已调整访问级别。候选 Release 22 项中 20 PASS，runtime_lifetime 和 runtime_failure 依赖调试注入，2 SKIP。Release 的注入入口未开放。
- A 的 LeakSanitizer 因沙箱禁止 ptrace 初测失败，移至支持 ptrace 的环境重跑通过，未关闭泄漏检测。宿主 TSan 首轮因地址布局失败，仅在测试进程执行 setarch x86_64 -R 后重跑。沙箱内 strace 退出 1，外部重试返回 0。一次 W4 宿主打包脚本在运行时被编辑，客体虽报成功但宿主退出 127，计 FAIL，固定脚本后完整重跑 0。
- 额外生命周期复跑使用 `ctest --test-dir build/w6-debug -R '^runtime_lifetime$' --repeat until-fail:10 --output-on-failure`。asan 同命令替换目录，tsan 前加 setarch x86_64 -R。三组均 10/10。格式检查覆盖新增文件和旧文件改动行。旧 task_state.cpp 原有长注释整文件格式检查不通过，保留无关内容。

## 性能矩阵

详见[基准方法、所有组均值及波动](../../../benchmarks/README.md)和[逐轮代表性证据](evidence/rounds.csv)。

|ID|入口|结论|
|---|---|---|
|BM-01|compare.sh，两次独立 A/B，每版每组 5 × 10000 CPU NOP|PASS，优化目标未达成|
|BM-02|K，8 流 5 × 1000 Kernel NOP，串口压缩回传|PASS|
|BM-03|extra.sh，CPU DELAY 1/10/100 ms|部分，Kernel 只跑功能与长测|
|BM-04|extra.sh，CPU COPY 4 KiB/1 MiB/8 MiB|PASS|
|BM-05|extra.sh，CPU VectorAdd 1024/1048576 个 float|PASS|
|BM-06|compare.sh，CPU 1/4/8/16/32/64 流，另有 32 流四生产者|部分，未测多 Context 和 Kernel 扩展曲线|
|BM-07|miniaccel_buffer_bench，CPU 与 K 各 5 × 1000，4 KiB|部分，无 MemoryPool 或 trim|

A 与两个候选来自独立 git archive。B2 把循环变量移入批处理块后最初的锁外确认编译失败，改为锁内记录 ID，修复版才进入对照。所有正式轮的有效性与受限诊断分开判定。最早一次 stress 在宿主脚本被修改后返回 127，虽然客体完成了 82283 个 DELAY，仍计整轮 FAIL，不据此认定长测通过。

## 交付判断

运行代码 82631ee。最终命令与逐步退出码见 [commands.tsv](evidence/commands.tsv)，成功标志和诊断摘录见 [checks.txt](evidence/checks.txt)。后续改动只涉及文档、归档和宿主脚本返回码。Kbuild 只在宿主构建，提示 GCC 包修订不同（均为 13.3.0）和 pahole 版本不一致。BTF 因没有 vmlinux 跳过，不影响模块加载实测。两个模块的构建信息保存在本地 kbuild/3.log。正式 Spec、UAPI 与公开 C++ 头相对 aaa0ff6 无差异。

|门禁|本轮判断|依据或缺口|
|---|---|---|
|G2|通过本轮规定范围|KT-002～017、有界配额与回收、1000/10000 次循环及 100 次额外装卸。仅对应指定内核配置和测试输入|
|G3|通过本轮规定范围|RT-01～13，双后端运行、拒绝后连续序号、同流与跨流并发、EAGAIN 原 Token 与唯一确认|
|G4|未判通过|ST-005 缺每个在途上限的驱动级 EAGAIN 计数，ST-007 未直接注入反向环|
|G5|未判通过|缺 BM-03 的 Kernel 曲线、完整 BM-06、BM-07 池化与 trim。两个候选均无可信的主组优化收益|

本次为面试展示版本，不作正式 v1.0 发布结论。没有对驱动运行中拔除、丢失中断或真实硬件进行验证。

### 最终复跑摘要

Ubuntu 24.04.4，GCC 13.3.0，CMake/CTest 3.28.3。Debug 27/27、路由 200/200、VectorAdd、Release 20 PASS 和 2 SKIP、ASan/UBSan 含泄漏检测 27/27，均返回 0。TSan 初次 8，进程级重跑 27/27 返回 0。W4 的驱动和原生异步测试在相同模块下返回 0。运行路径恢复 A 后，S、W5、F、VM-ASan F、K 均返回 0。两个 F 各完成 4736 个矩阵任务和 1000 个 DELAY，同步 QueueFull 再投次数分别为 41497 和 49499。测试机本地校验可在根目录运行以下两步。

```bash
sha256sum -c docs/study/week6/evidence/manifest.txt
sha256sum --quiet -c results/week6-sha256.txt
```

新克隆没有原始大文件，请按复跑命令产生自己的记录。记录中的时间和重试次数随调度而异。
