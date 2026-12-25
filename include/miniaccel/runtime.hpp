#ifndef MINIACCEL_RUNTIME_HPP_
#define MINIACCEL_RUNTIME_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "miniaccel/status.hpp"
#include "miniaccel/task.hpp"

namespace miniaccel {

/**
 *  Runtime (全局入口)
 *  └── Device (物理/虚拟设备抽象，区分 Cpu / Kernel 后端)
 *        └── Context (资源与并发隔离边界，控制 max_inflight / max_pending)
 *              ├── Buffer (共享/设备内存，支持 map 与显式同步)
 *              ├── Stream (异步命令队列，负责 submit 与 waitEvent)
 *              │     └── Task (单次异步任务句柄，支持 wait / query)
 *              └── Event (跨 Stream 同步点，支持 record / wait)
 */
/**
 * @brief 内部实现前向声明（PIMPL 模式）
 *
 * 将底层状态结构隐藏在编译单元内部，彻底隔离平台相关细节（如 Linux IOCTL、
 * 线程池与锁机制），避免头文件污染并保持 ABI 稳定。
 */
namespace internal {
struct Factory;       ///< 内部对象工厂，统一受控创建对外句柄
struct RuntimeState;  ///< Runtime 内部状态
struct DeviceState;   ///< Device 内部状态
struct ContextState;  ///< Context 内部状态
struct StreamState;   ///< Stream 内部状态
struct EventState;    ///< Event 内部状态
struct BufferState;   ///< Buffer 内部状态
class TaskRecord;     ///< Task 内部状态与生命周期记录
}  // namespace internal

/**
 * @brief 执行后端类型
 */
enum class BackendKind : uint32_t {
  Cpu = 1,    ///< CPU 软件模拟器后端（支持全部算子与完整语义验证）
  Kernel = 2  ///< Linux 字符设备驱动后端（基于 IOCTL / mmap / Workqueue 模拟）
};

/**
 * @brief 支持的命令操作码
 *
 * 注：Cpu 后端支持全部操作；Kernel 后端仅支持 Nop 与 Delay，用于验证提交与完成链路。
 */
enum class Opcode : uint32_t {
  Nop = 1,       ///< 空操作，用于测试最小提交与完成开销
  Delay = 2,     ///< 延时模拟操作（由 Command::delay_ms 指定时长）
  Fill = 3,      ///< 内存填充操作（由 Command::fill_byte 指定填充字节）
  Copy = 4,      ///< 缓冲区拷贝操作
  VectorAdd = 5  ///< 向量加法操作
};

/**
 * @brief 设备静态属性与能力描述
 */
struct DeviceInfo {
  uint32_t ordinal{};          ///< 同类后端下的设备序号（从 0 开始）
  BackendKind backend{};       ///< 所属后端类型
  std::string name;            ///< 设备可读名称
  uint64_t capability_bits{};  ///< 能力位掩码，用于暴露不同后端的特性支持
};

/**
 * @brief Context 创建配置参数（用于有界资源与背压控制）
 */
struct ContextConfig {
  uint32_t max_pending_tasks{256};  ///< 最大排队任务数上限（超限时返回 QueueFull）
  uint32_t max_inflight{16};        ///< 允许同时下发至后端的最大在途任务数
};

class Buffer;
class Stream;

/**
 * @brief 异步执行命令描述符
 *
 * 持有输入/输出 Buffer 的强引用（shared_ptr），确保异步任务在排队或执行期间，
 * 即使调用方释放了局部变量，底层内存也不会被提前回收。
 */
struct Command {
  Opcode opcode{Opcode::Nop};                    ///< 操作类型
  std::vector<std::shared_ptr<Buffer>> buffers;  ///< 参与计算的输入/输出缓冲区列表
  uint64_t src_offset{};                         ///< 源缓冲区字节偏移
  uint64_t dst_offset{};                         ///< 目标缓冲区字节偏移
  uint64_t bytes{};                              ///< 操作的字节长度
  uint32_t delay_ms{};                           ///< Delay 操作的模拟耗时（毫秒）
  uint32_t fill_byte{};                          ///< Fill 操作的填充字节值（取低 8 位）
};

/**
 * @brief 异步任务句柄
 *
 * 代表一次提交到 Stream 的异步操作，用于查询状态或阻塞等待完成。
 */
class Task {
 public:
  /// 获取该任务的全局唯一凭证
  TaskToken token() const;

  /// 阻塞等待任务到达终态；超时返回 StatusCode::Timeout（不会自动取消任务）
  Result<TaskResult> wait(uint32_t timeout_ms);

  /// 非阻塞查询任务当前状态与结果
  Result<TaskResult> query() const;

 private:
  explicit Task(std::shared_ptr<internal::TaskRecord> record);
  std::shared_ptr<internal::TaskRecord> record_;
  friend struct internal::Factory;
};

/**
 * @brief 设备/共享内存缓冲区抽象
 *
 * 封装 CPU 堆内存或内核驱动通过 mmap 映射的共享页，支持主机端显式映射与数据同步。
 */
class Buffer {
 public:
  ~Buffer() noexcept;

  /// 返回缓冲区大小（字节）
  size_t size() const noexcept;

  /// 将底层缓冲区映射到主机虚拟地址空间
  Result<void*> map();

  /// 解除主机虚拟地址映射
  Status unmap();

  /// 将主机端写入的数据同步至设备侧（保证缓存一致性/DMA 可见性）
  Status syncToDevice();

  /// 将设备侧产出的数据同步回主机侧
  Status syncFromDevice();

 private:
  explicit Buffer(std::shared_ptr<internal::BufferState> state);
  std::shared_ptr<internal::BufferState> state_;
  friend struct internal::Factory;
};

/**
 * @brief 跨 Stream 同步事件原语
 *
 * 用于捕获某一 Stream 在特定时刻的执行进度，并供主机端或其他 Stream 等待。
 */
class Event {
 public:
  ~Event() noexcept;

  /// 在指定 Stream 的当前队列尾部记录一个同步点
  Status record(Stream& stream);

  /// 主机端阻塞等待该事件被触发（或超时）
  Result<TaskResult> wait(uint32_t timeout_ms);

 private:
  explicit Event(std::shared_ptr<internal::EventState> state);
  std::shared_ptr<internal::EventState> state_;
  friend struct internal::Factory;
  friend class Stream;  // 允许 Stream::waitEvent() 直接访问内部依赖状态
};

/**
 * @brief 异步命令执行流（FIFO 队列）
 *
 * 同一 Stream 内提交的任务按 FIFO 顺序执行；跨 Stream 顺序通过 Event 建立 DAG 依赖。
 */
class Stream {
 public:
  ~Stream() noexcept;

  /// 异步提交命令至当前流，立即返回 Task 句柄（不等待执行完成）
  Result<std::shared_ptr<Task>> submit(const Command& command);

  /// 插入跨流依赖：后续提交到本流的任务需等待指定 Event 完成后才能就绪
  Status waitEvent(const Event& event);

  /// 阻塞等待当前流中所有已提交任务执行完毕
  Status synchronize(uint32_t timeout_ms);

  /// 显式关闭流并回收资源，允许调用方捕获清理阶段的错误状态
  Status close();

 private:
  explicit Stream(std::shared_ptr<internal::StreamState> state);
  std::shared_ptr<internal::StreamState> state_;
  friend struct internal::Factory;
  friend class Event;  // 允许 Event::record() 直接捕获流的当前尾任务
};

/**
 * @brief 执行上下文（资源与并发隔离边界）
 *
 * 负责管理隶属于自身的 Stream、Event 和 Buffer，并维护独立的在途任务水位与序列号。
 */
class Context {
 public:
  ~Context() noexcept;

  /// 在当前上下文中创建一个新的异步执行流
  Result<std::shared_ptr<Stream>> createStream();

  /// 在当前上下文中创建一个新的同步事件
  Result<std::shared_ptr<Event>> createEvent();

  /// 分配指定大小与字节对齐（默认 64 字节对齐）的缓冲区
  Result<std::shared_ptr<Buffer>> allocateBuffer(size_t size,
                                                 size_t alignment = 64);

  /// 阻塞等待当前上下文内所有 Stream 的任务全部完成
  Status synchronize(uint32_t timeout_ms);

  /// 显式关闭上下文，排空或中止未完成任务并释放关联资源
  Status close();

 private:
  explicit Context(std::shared_ptr<internal::ContextState> state);
  std::shared_ptr<internal::ContextState> state_;
  friend struct internal::Factory;
};

/**
 * @brief 计算设备抽象
 *
 * 代表一个已打开的物理或虚拟加速器实例（CPU 模拟器或内核驱动设备）。
 */
class Device {
 public:
  ~Device() noexcept;

  /// 查询设备静态信息与能力位
  DeviceInfo info() const;

  /// 在该设备上创建隔离的执行上下文
  Result<std::shared_ptr<Context>> createContext(
      const ContextConfig& config = {});

 private:
  explicit Device(std::shared_ptr<internal::DeviceState> state);
  std::shared_ptr<internal::DeviceState> state_;
  friend struct internal::Factory;
};

/**
 * @brief MiniAccel 运行时全局入口
 *
 * 负责初始化各后端、枚举与打开设备，以及全局退出清理。不可拷贝。
 */
class Runtime {
 public:
  Runtime();
  ~Runtime() noexcept;
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  /// 初始化运行时与底层后端环境
  Status initialize();

  /// 枚举当前可用的所有设备信息
  std::vector<DeviceInfo> enumerateDevices() const;

  /// 按后端类型与序号打开指定设备
  Result<std::shared_ptr<Device>> openDevice(BackendKind kind,
                                             uint32_t ordinal = 0);

  /// 关闭运行时，释放所有后端与全局资源
  Status shutdown();

 private:
  std::unique_ptr<internal::RuntimeState> state_;
};

}  // namespace miniaccel

#endif  // MINIACCEL_RUNTIME_HPP_