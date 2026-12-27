# Week 6 恢复记录

起点 aaa0ff6，另有用户 runtime.cpp 与 runtime_vector_add.cpp 修改，保留在工作区。M2 修改 driver 和原生测试，DRIVER §5–6，KT-003～007/010/012，不改 ABI。

|所有者|获取|释放与失败补偿|同步|
|---|---|---|---|
|file|open|最终 release 先清 Handle 再清 Context|VMA 持 file|
|Context 存活计数|分配预留|最后 put 在 vfree 后归还，阻止 Destroy|client lock|
|Handle|初始 kref 写回后转交链表|失败 put，FREE 摘链后 put|client lock|
|VMA|首次查找 get，复制 open|get 后 remap 失败 put，否则 close put|查找持锁，put 在锁外|

M3 修改 kernel backend、替身与示例，Runtime §8/10，RT-01～13，关注关闭重试和 fd。
M4 修改 VM 入口与压力测试，Scheduler §6–9，ST-001～012，关注准入顺序与回收。
M5 增加 benchmarks 与内部时间读取，Test §8–10，BM-01/02/06，先测扫描再决定，关注锁序与时钟域。

- 基线 25/25，示例成功。远端 main 一致。7.0.0-44-generic W=1 及 Week4 PASS，100 次额外装卸。缓存 build/week3-vm/pkg/usr 的 QEMU 可运行。
- M3 在 ioctl 前 reserve，避免接受后分配失败。畸形回复触发 FREE。模拟故障加入后 Debug 25/25。M4 独立压力客体已启动，待取完整退出码。VM 标签只在客体执行。
- M3 补上析构后 orphan 映射的重试，Debug 25/25，无驱动示例 exit 1。M4 新增 EINTR 和重复记录，四组 routing 各 50 次通过。首次 VM-ASan 编译时接口在变化导致旧对象链接失败，需重建。
- Week5 async 和首轮 Debug、VM-ASan functional 均 exit 0。后者只检查用户态。追加配额并发、孤儿映射、非法长度和首序号，等待复跑。
- M5 主组事先定为 64 流单生产者，主指标 task/s，次指标收尾均值与 E2E P99。检查 1 流、32 流 4 生产者及 CPU ns/task。独立编译诊断计数，不计入主实验。

- A b0a6587，B 15a4ac1，分别从 git archive 构建。A 64 流诊断访问 330892 次，B 为 10200 次（含预热），未据此判定吞吐。A 26 个 Debug 测试全过，Release 19 过 2 跳过。ASan 受 ptrace 限制，重新执行启用泄漏检测 26/26。TSan 初测布局失败，本进程 setarch -R 26/26。
- B 加入冲突桶和 DAG 测试后 Debug 27/27。客体新增 matrix 模式走 16 组单 Context + 3 组多 Context 与 1000 DELAY，stress 仍要求至少 30 分钟。新增独立 BM-07 未池化分配释放采样。一次旧脚本执行中改动宿主打包代码导致宿主 exit 127，保留该日志并重跑。
- 结论更新。早期中间态的构建、脚本和 VM-ASan 失败已留档。固定脚本后 W4 和 W5 均返回 0。B 主组只有 3/5 轮吞吐更高，撤回。额外诊断中 64 流 10200 条记录由 753 批返回，改测 B2 的批量路由锁。B2 只有 1/5 轮胜出，也撤回。提交 82631ee 的运行路径与 A 一致。未实现可信提速。
- 82631ee 正式回归。Debug 与宿主 ASan/UBSan 各 27/27，TSan 进程级重跑 27/27，Release 20 PASS、2 SKIP。长测 1800.12 秒、77924 次 DELAY，成功确认数量一致。性能 140 轮 A/B 的摘要和补充基准见 benchmarks/README.md。以 [验收记录](acceptance.md) 和 [退出码](evidence/index.tsv) 为最终状态。
- 固定版本长测、Week5、Debug F、VM-ASan F 以及 Release K 均完成，宿主脚本保留非布局类失败的原始退出码。860 个本地证据文件完成校验。正式 G4 和 G5 未判通过。无推送、无 PR 或发布标签。
