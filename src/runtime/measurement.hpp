#pragma once

#include "core/task_state.hpp"

namespace miniaccel {
class Task;
namespace internal {
TaskTimes snapshotTimes(const Task& task);
}  // namespace internal
}  // namespace miniaccel
