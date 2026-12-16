# C++17 语言特性与工程惯用法（Week 1 / M0）

本文总结 MiniAccel Week 1 源码中实际使用的 C++17 语言特性、内存安全规则与接口设计技巧。

---

## 1. 强类型枚举 `enum class` 与编译期位图（`constexpr`）

### 1.1 为什么用 `enum class` 替代传统 `enum`
在 [include/miniaccel/status.hpp](../../../include/miniaccel/status.hpp)、[include/miniaccel/task.hpp](../../../include/miniaccel/task.hpp) 和 [src/backends/backend.hpp](../../../src/backends/backend.hpp) 中，所有状态与操作码均采用指定底层类型的 `enum class`：

```cpp
enum class StatusCode : uint32_t { Ok = 0, InvalidArgument, ... };
enum class TaskState : uint32_t { Created, WaitingDependencies, ... };
enum class Opcode : uint32_t { Nop = 1, Delay = 2, Fill = 3, Copy = 4, VectorAdd = 5 };
```

核心收益：
1. **作用域隔离**：枚举成员不污染外层命名空间（不会与 Windows/POSIX 宏冲突）。
2. **禁止隐式转整数**：避免将 `TaskState` 与 `StatusCode` 或裸整数混传。
3. **固定 ABI 宽度（`: uint32_t`）**：明确占 4 字节无符号整数，避免不同编译器对未指定底层类型的枚举选择不同宽度。

### 1.2 `constexpr` 位图转换与未知枚举值防御
在 [src/backends/backend.hpp](../../../src/backends/backend.hpp) 中，能力查询使用位图，将 `Opcode` 映射为 `uint64_t` bit 位：

```cpp
constexpr uint64_t opcodeCapabilityBit(Opcode opcode) noexcept {
  switch (opcode) {
    case Opcode::Nop:       return uint64_t{1} << 0;
    case Opcode::Delay:     return uint64_t{1} << 1;
    // ...
  }
  return 0;
}
```

**关键工程细节**：
- 绝不要直接写 `1ULL << (static_cast<uint32_t>(op) - 1)` 而不做边界校验！当测试传入 `static_cast<Opcode>(999)` 或 `0`、`64`、`65` 时（见 [test_cpu_backend.cpp](../../../tests/integration/test_cpu_backend.cpp) `ut006()`/`ut010()`），位移数 `>= 64` 或无符号下溢属于 **C++ 未定义行为（UBSan 会直接捕获报错）**。通过显式 `switch` 对未知值返回 `0`，保证任何枚举整数强转都不会触发 UB。
- `constexpr` 允许在编译期完成常量求值，同时在运行期也可作为普通内联函数调用。

---

## 2. `std::optional<T>` 与 `Result<T>` 显式错误处理

系统软件/Runtime 通常不以 C++ 异常作为正常业务控制流，但又需要在函数成功时返回值、失败时返回详细错误原因。MiniAccel 在 [include/miniaccel/status.hpp](../../../include/miniaccel/status.hpp) 实现了轻量级 `Result<T>`（类似 C++23 `std::expected` 的 C++17 子集）：

```cpp
template <class T>
class Result {
 public:
  Result(T value) : value_(std::move(value)) {}
  Result(Status status) : status_(std::move(status)) {
    if (status_.ok())
      throw std::invalid_argument("Result error must not be Ok");
  }
  bool ok() const noexcept { return value_.has_value(); }
  const Status& status() const noexcept { return status_; }
  T& value() & { return value_.value(); }
  const T& value() const& { return value_.value(); }
  T&& value() && { return return_value(); }

 private:
  T&& return_value() { return std::move(value_.value()); }
  Status status_{};
  std::optional<T> value_;
};
```

### 学到的关键点
1. **`std::optional<T>` 的语义**：相比裸指针或“魔数错误值”（如 `-1`），`std::optional<T>` 延迟构造 `T`（不要求 `T` 必须默认构造），并通过 `.value()` 在空值时强制抛出 `std::bad_optional_access`，杜绝错误路径误读未初始化值（由 [test_status.cpp](../../../tests/unit/test_status.cpp) `UT-001` 强制验证）。
2. **禁止 `Ok` 作为错误分支构造**：`Result(Status)` 在 `status_.ok()` 时主动抛异常，防止调用方写出 `return Status{Ok};` 导致 `!res.ok()` 且 `res.status().ok()` 的自相矛盾状态。
3. **成员函数引用限定符（Ref-qualifiers: `&` / `const&` / `&&`）**：
   - 当 `item` 是左值时，`item.value()` 返回 `T&`（可读写引用）；
   - 当对右值或 `std::move(item).value()` 调用时（见 [thread_pool.cpp](../../../src/core/thread_pool.cpp) 第 21 行 `auto job = std::move(item).value();`），匹配 `value() &&`，直接将 `Job` 从 `optional` 内部移动出来，避免拷贝不可拷贝的或昂贵的对象。
4. **`Result<void*>` 兼容性**：`CpuBackend::mapBuffer()` 返回 `Result<void*>`。`std::optional<void*>` 在 C++17 中合法，且 `nullptr` 转换到 `void*` 不会与 `Result(Status)` 发生隐式构造二义性。

---

## 3. `noexcept`、编译期断言 `static_assert` 与异常安全

在并发队列和线程池中，**错误恢复路径绝对不能再抛出未捕获异常**，否则会导致任务丢失终态、锁泄漏或工作线程异常终止。

### 3.1 编译期移动不抛异常约束
- [bounded_queue.hpp](../../../src/core/bounded_queue.hpp)：
  ```cpp
  static_assert(std::is_nothrow_move_constructible<T>::value,
                "Queue values must move without throwing");
  ```
  原因：`BoundedQueue::pop()` 在出队时先将队首元素移动到局部变量 `T item = std::move(queue_.front());`，再执行 `queue_.pop_front()`。如果移动构造函数可能抛异常，元素就会在 `pop_front` 前后陷入“已部分移出却仍在队列中”的破坏状态。
- [thread_pool.cpp](../../../src/core/thread_pool.cpp)：
  ```cpp
  static_assert(std::is_nothrow_move_constructible<Status>::value,
                "Failure delivery must not allocate when moving Status");
  ```
  原因：在 C++17 中，`std::string` 的移动构造通常标记为 `noexcept`。如果 `Status`（包含 `StatusCode` 与 `std::string message`）不能无异常移动，Worker 在 `catch (...)` 中转移 `failure_status` 就可能二次触发内存分配或异常。

### 3.2 在“准入阶段”预构造错误对象（Pre-allocation on Admission）
在 [thread_pool.hpp](../../../src/core/thread_pool.hpp) 中，`ThreadPool::Job` 预先持有 `Status failure_status{StatusCode::InternalError, "worker task threw an exception"};`；在 [cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp) 中，失败回调为 `noexcept`：

```cpp
job.failure = [this, index, ctx](Status status) noexcept {
  complete(index, ctx, std::move(status));
};
```

**为什么这样做**：如果等到 Worker 执行 `job.work()` 抛出异常（甚至可能是系统内存紧张导致的 `std::bad_alloc`）后再去构造诊断字符串 `"..."`，构造 `std::string` 可能会再次抛 `bad_alloc`，导致 `complete()` 无法归还 `inflight` 配额与 `Slot` 槽位。把错误对象准备前移到 `submit()` 准入阶段，失败路径只做 `noexcept` 移动，实现了强异常安全（Strong Exception Safety）。

### 3.3 析构函数 `noexcept` 与资源回滚
- 现代 C++ 中所有析构函数默认且应当保持 `noexcept`（如 `~CpuBackend() noexcept`、`~ThreadPool() noexcept`、`~Buffer() noexcept`、`~M0CompletionRouter() noexcept`）。若在栈展开过程中析构函数抛异常，程序会直接 `std::terminate()`。
- **构造函数异常回滚**：`ThreadPool` 构造函数循环创建 `workers_` 线程时，若第 $k$ 个线程 `emplace_back` 抛出 `std::system_error` 或 `std::bad_alloc`（此时析构函数不会被自动调用），`catch (...)` 块必须主动 `queue_.close()` 并 `join()` 已创建的前 $k-1$ 个线程，再 `throw;` 重新抛出，防止产生 detached 悬空线程访问已销毁的 `this`。

---

## 4. RAII、智能指针所有权与异步保活

MiniAccel 严格区分**调用方句柄**与**底层资源生命周期**：

1. **`std::unique_ptr` 表达独占所有权**：
   `CpuBackend` 持有 `std::unique_ptr<ThreadPool> pool_;`，支持在 `CpuBackend::initialize()` 时延迟构造（构造期间失败可返回 `Status` 错误码而不污染 `CpuBackend` 构造），在 `shutdown()` 中安全排空。
2. **`std::shared_ptr` 异步保活（Lifetime Extension across Async Calls）**：
   在 [cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp) 中：
   - `buffers_` 保存 `std::unordered_map<uint64_t, std::shared_ptr<Buffer>>`。
   - `submit()` 校验通过后，将目标 `std::shared_ptr<Buffer>` 存入局部 `std::vector<std::shared_ptr<Buffer>> refs`，再通过 C++14/17 **Lambda 初始化捕获（Init-capture）** `refs = std::move(refs)` 移入 `job.work` 闭包。
   - **效果**：即使用户在 `submit()` 返回后立刻调用 `releaseBuffer()` 从 `buffers_` 表中删除句柄，只要 Worker 尚未执行完毕，`job.work` 闭包内的 `refs` 依然使引用计数 $\ge 1$，`Buffer::~Buffer()` 不会提前 `std::free(data)`，从而彻底杜绝异步执行期间的 Use-After-Free（见 `UT-010` 末尾保活测试）。
3. **自定义资源类封装 C 堆内存（RAII）**：
   `CpuBackend::Buffer` 在析构函数 `~Buffer() noexcept { std::free(data); }` 中自动释放 `posix_memalign` 分配的内存。注意：构造 `std::make_shared<Buffer>(ctx, size, data)` 本身若抛出 `std::bad_alloc`，`Buffer` 尚未构造成功，因此 `catch (const std::bad_alloc&)` 中必须显式调用 `std::free(data)` 防止泄漏。

---

## 5. 严格别名（Strict Aliasing）、内存对齐与安全拷贝

在 [cpu_backend.cpp](../../../src/backends/cpu/cpu_backend.cpp) 实现 `Fill`、`Copy` 和 `VectorAdd` 时，有三个 C++ 底层系统编程高频陷阱：

1. **Strict Aliasing（严格别名规则）与 `std::memcpy` 读写 `float`**：
   - 错误写法：`float* fa = reinterpret_cast<float*>(raw_ptr + src);`，对 `posix_memalign` 分配的无类型/字节缓冲区若在不同路径以不同指针类型直接解引用读写，可能触犯 C++ Strict Aliasing 规则（或在不同偏移量时触犯未对齐访问 UB）。
   - MiniAccel 正确写法（`cpu_backend.cpp` 248～254 行）：
     ```cpp
     float x, y, z;
     std::memcpy(&x, a + i, 4);
     std::memcpy(&y, b + i, 4);
     z = x + y;
     std::memcpy(c + i, &z, 4);
     ```
     在现代 GCC/Clang `-O2` 优化下，定长 4 字节 `std::memcpy` 会被编译为单条寄存器加载/存储指令（无函数调用开销），同时 100% 合法规避 Strict Aliasing 与潜在未对齐加载 UB。
2. **`std::memmove` vs `std::memcpy`**：
   - `Copy` 命令支持同 Buffer 内源区间与目的区间重叠（见 `RUNTIME_SPEC.md` §5 与 `UT-008`）。C/C++ 标准规定 `std::memcpy` 遇到内存重叠属未定义行为，必须使用 `std::memmove`。
3. **无符号整数溢出安全的边界校验**：
   - 错误写法：`if (offset + bytes > size)` —— 当 `offset = UINT64_MAX, bytes = 8` 时（`UT-007` 专门测试此用例），`offset + bytes` 会无符号回绕为 `7`，绕过边界检查造成越界写！
   - MiniAccel 正确写法（`cpu_backend.cpp` 196 行）：
     ```cpp
     return off <= size && cmd.bytes <= size - off;
     ```
     仅做减法且先保证 `off <= size`，数学上完全消除整数溢出可能。
4. **`bytes == 0` 边界**：
   `std::memset(..., 0)` / `std::memmove(..., 0)` 若传入空指针或越界指针仍可能引发争议或误判，因此前移检查保留全套 Handle/offset 校验，仅在 `bytes > 0` 时调用内存操作。

---

## 6. C++17 语言规范边界与值类别细节

1. **严格遵守 C++17（拒绝 C++20 特性）**：
   - [task.hpp](../../../include/miniaccel/task.hpp) 中 `TaskToken` 显式手写了 `operator==` 和 `operator!=`（而不是 C++20 的 `= default` 或 `operator<=>`），保证 `CMAKE_CXX_STANDARD 17` + `-Wpedantic` 下零警告编译。
2. **`std::function` 的类型擦除与移动约束**：
   - `ThreadPool::Job` 使用 `std::function<void()>` 存储任务闭包。需注意：**`std::function` 要求其包裹的可调用对象必须可拷贝构造（CopyConstructible）**，即使我们用 `std::move` 传递闭包。在 `cpu_backend.cpp` 中，捕获 `std::vector<std::shared_ptr<Buffer>>`（可拷贝）恰好满足 `std::function` 要求；如果未来需要捕获 `std::unique_ptr` 等仅移动对象，则需要自定义 move-only task wrapper（或 C++23 `std::move_only_function`）。
3. **无名命名空间（Anonymous Namespace）与内部链接**：
   - [examples/vector_add.cpp](../../../examples/vector_add.cpp) 中 `namespace { ... }` 与测试文件中 `static void` 将辅助类型与函数限制在当前翻译单元内部，避免多文件链接符号冲突。
