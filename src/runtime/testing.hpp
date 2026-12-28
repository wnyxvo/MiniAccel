#ifndef MINIACCEL_RUNTIME_TESTING_HPP_
#define MINIACCEL_RUNTIME_TESTING_HPP_

#ifndef NDEBUG
#include <cstdint>
#include <memory>

#include "core/task_state.hpp"

namespace miniaccel {
class Context;
class Device;
class Task;
namespace internal {
class IBackend;
const TaskRecord* dispatchRecordForTest() noexcept;
const TaskRecord* recordForTest(const Task& task) noexcept;
void injectKernelForTest(std::shared_ptr<IBackend> backend);
// Test-build-only controls; a paused backend must be resumed before shutdown.
void pauseCpuExecutionsForTest(const Device& device);
void resumeCpuExecutionsForTest(const Device& device);
void pauseCpuDelaysForTest(const Device& device);
void resumeCpuDelaysForTest(const Device& device);
void failNextCpuExecutionForTest(const Device& device);
uint64_t contextIdForTest(const Context& context);
uint64_t acknowledgmentsForTest(const Context& context);
TaskTimes taskTimesForTest(const Task& task);
uint64_t cpuQueueFullCountForTest(const Device& device);
}  // namespace internal
}  // namespace miniaccel
#endif

#endif  // MINIACCEL_RUNTIME_TESTING_HPP_
