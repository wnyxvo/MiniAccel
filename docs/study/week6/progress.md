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
