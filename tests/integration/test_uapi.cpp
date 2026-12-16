#include <cstddef>

#include "miniaccel_uapi.h"

static_assert(offsetof(ma_device_query, capability_bits) == 16);
static_assert(offsetof(ma_device_query, reserved) == 24);
static_assert(offsetof(ma_context_create, context_handle) == 4);
static_assert(offsetof(ma_context_create, reserved) == 8);
static_assert(offsetof(ma_context_destroy, reserved0) == 4);
static_assert(offsetof(ma_context_destroy, reserved) == 8);
static_assert(offsetof(ma_buffer_alloc, mmap_offset) == 16);
static_assert(offsetof(ma_task_submit, task_sequence) == 16);
static_assert(offsetof(ma_task_wait, task_sequence) == 8);
static_assert(offsetof(ma_task_query, reserved) == 24);
static_assert(offsetof(ma_completion_record, completed_ns) == 24);
static_assert(_IOC_TYPE(MA_IOCTL_DEVICE_QUERY) == MA_IOC_MAGIC);
static_assert(_IOC_NR(MA_IOCTL_REAP_TASK) == 0x08);
static_assert(_IOC_SIZE(MA_IOCTL_SUBMIT_TASK) == sizeof(ma_task_submit));
static_assert(_IOC_DIR(MA_IOCTL_SUBMIT_TASK) == (_IOC_READ | _IOC_WRITE));
int main() { return 0; }
