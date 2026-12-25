#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace miniaccel {

/// @brief 系统状态码枚举，底层使用 32 位无符号整型存储
enum class StatusCode : uint32_t {
  Ok = 0,               ///< 操作成功
  InvalidArgument,      ///< 无效参数
  InvalidHandle,        ///< 无效句柄
  WrongContext,         ///< 执行上下文不匹配
  Unsupported,          ///< 不支持的操作或特性
  QueueFull,            ///< 任务队列已满
  Timeout,              ///< 操作超时
  Closed,               ///< 资源或通道已关闭
  Busy,                 ///< 设备或资源正忙
  DependencyFailed,     ///< 前置依赖任务失败
  Canceled,             ///< 操作被取消
  BackendUnavailable,   ///< 后端设备不可用
  IoError,              ///< 输入/输出错误
  InternalError,        ///< 内部未知错误
  OutOfMemory,          ///< 内存或显存不足
};

/// @brief 操作状态结构体，包含状态码及可选的错误描述信息
struct Status {
  StatusCode code = StatusCode::Ok;  ///< 状态码，默认为成功 (Ok)
  std::string message;               ///< 错误详细信息（成功时通常为空）
  
  /// @brief 检查当前状态是否为成功
  /// @return 若状态码为 Ok 返回 true，否则返回 false
  bool ok() const noexcept {
    return code == StatusCode::Ok;
  }
};

/// @brief 泛型结果包装类（类似 std::expected），用于同时承载“返回值”或“错误状态”
/// @tparam T 成功时返回的数据类型
template <class T>
class Result {
public:
  /// @brief 成功路径构造函数：接收并移动有效值（允许隐式转换，方便直接 return T）
  /// @param value 成功的计算结果
  Result(T value) : value_(std::move(value)) {}

  /// @brief 失败路径构造函数：接收错误状态（允许隐式转换，方便直接 return Status）
  /// @param status 错误状态对象
  /// @throws std::invalid_argument 若传入的 status 为 Ok 则抛出异常（成功必须提供返回值）
  Result(Status status) : status_(std::move(status)) {
    if (status_.ok()) {
      throw std::invalid_argument("Result error must not be Ok");
    }
  }

    /// @brief 检查结果是否有效（包含正常返回值）
    /// @return 包含值返回 true，包含错误状态返回 false
    bool ok() const noexcept {
      return value_.has_value();
    }

    /// @brief 获取状态信息（若结果成功，返回默认的 Ok 状态）
    /// @return 常量状态引用
    const Status& status() const noexcept {
      return status_;
    }

    /// @brief 获取内部存储值的左值引用（适用于非常量左值对象）
    /// @throws std::bad_optional_access 若当前 Result 为错误状态时调用
    T& value() & {
      return value_.value();
    }

    /// @brief 获取内部存储值的常量左值引用（适用于常量左值对象）
    /// @throws std::bad_optional_access 若当前 Result 为错误状态时调用
    const T& value() const& {
      return value_.value();
    }

    /// @brief 获取内部存储值的右值引用（适用于临时对象或 std::move 后的对象，支持移动语义提取）
    /// @throws std::bad_optional_access 若当前 Result 为错误状态时调用
    T&& value() && {
      return return_value();
    }

private:
  /// @brief 辅助方法：将 optional 内部的值转为右值并移出
  T&& return_value() {
    return std::move(value_.value());
  }

  Status status_;               ///< 状态信息，成功时默认保持为 StatusCode::Ok
  std::optional<T> value_;      ///< 延迟构造的可选值容器，失败时为 std::nullopt
};

} // namespace miniaccel
