#ifndef MINIACCEL_UAPI_H_
#define MINIACCEL_UAPI_H_

#include <linux/ioctl.h>
#include <linux/types.h>

/* v1 layout follows docs/specs/DRIVER_SPEC.md. Reserved inputs must be zero. */
#define MA_UAPI_VERSION 1u
#define MA_IOC_MAGIC 'M'
#define MA_CAP_NOP (1ULL << 0)
#define MA_CAP_DELAY (1ULL << 1)
#define MA_OP_NOP 1u
#define MA_OP_DELAY 2u
#define MA_TASK_QUEUED 0u
#define MA_TASK_COMPLETED 1u
#define MA_TASK_FAILED 2u
#define MA_TASK_CANCELED 3u
#define MA_TASK_RUNNING 4u

struct ma_device_query {
  __u32 abi_version, max_contexts, max_inflight, max_queue_depth;
  __u64 capability_bits;
  __u64 reserved[2];
};
struct ma_context_create {
  __u32 requested_max_inflight, context_handle;
  __u64 reserved[2];
};
struct ma_context_destroy {
  __u32 context_handle, reserved0;
  __u64 reserved[2];
};
struct ma_buffer_alloc {
  __u32 context_handle, buffer_handle;
  __u64 bytes, mmap_offset;
  __u64 reserved[2];
};
struct ma_buffer_free {
  __u32 context_handle, buffer_handle;
  __u64 reserved[2];
};
struct ma_task_submit {
  __u32 context_handle, opcode, delay_ms, flags;
  __u64 task_sequence;
  __u64 reserved[2];
};
struct ma_task_wait {
  __u32 context_handle, timeout_ms;
  __u64 task_sequence;
  __u32 state, result_errno;
  __u64 reserved[2];
};
struct ma_task_reap {
  __u32 context_handle, reserved0;
  __u64 task_sequence;
  __u64 reserved[2];
};
struct ma_task_query {
  __u32 context_handle, state;
  __u64 task_sequence;
  __u32 result_errno, reserved0;
  __u64 reserved[2];
};
struct ma_completion_record {
  __u32 context_handle, state;
  __u64 task_sequence;
  __u32 result_errno, reserved0;
  __u64 completed_ns;
};

#define MA_IOCTL_DEVICE_QUERY _IOWR(MA_IOC_MAGIC, 0x00, struct ma_device_query)
#define MA_IOCTL_CREATE_CONTEXT \
  _IOWR(MA_IOC_MAGIC, 0x01, struct ma_context_create)
#define MA_IOCTL_DESTROY_CONTEXT \
  _IOW(MA_IOC_MAGIC, 0x02, struct ma_context_destroy)
#define MA_IOCTL_ALLOC_BUFFER _IOWR(MA_IOC_MAGIC, 0x03, struct ma_buffer_alloc)
#define MA_IOCTL_FREE_BUFFER _IOW(MA_IOC_MAGIC, 0x04, struct ma_buffer_free)
#define MA_IOCTL_SUBMIT_TASK _IOWR(MA_IOC_MAGIC, 0x05, struct ma_task_submit)
#define MA_IOCTL_WAIT_TASK _IOWR(MA_IOC_MAGIC, 0x06, struct ma_task_wait)
#define MA_IOCTL_QUERY_TASK _IOWR(MA_IOC_MAGIC, 0x07, struct ma_task_query)
#define MA_IOCTL_REAP_TASK _IOW(MA_IOC_MAGIC, 0x08, struct ma_task_reap)

#if defined(__cplusplus)
#define MA_STATIC_ASSERT(condition, message) static_assert(condition, message)
#else
#define MA_STATIC_ASSERT(condition, message) _Static_assert(condition, message)
#endif
MA_STATIC_ASSERT(sizeof(struct ma_device_query) == 40, "ma_device_query ABI");
MA_STATIC_ASSERT(sizeof(struct ma_context_create) == 24,
                 "ma_context_create ABI");
MA_STATIC_ASSERT(sizeof(struct ma_context_destroy) == 24,
                 "ma_context_destroy ABI");
MA_STATIC_ASSERT(sizeof(struct ma_buffer_alloc) == 40, "ma_buffer_alloc ABI");
MA_STATIC_ASSERT(sizeof(struct ma_buffer_free) == 24, "ma_buffer_free ABI");
MA_STATIC_ASSERT(sizeof(struct ma_task_submit) == 40, "ma_task_submit ABI");
MA_STATIC_ASSERT(sizeof(struct ma_task_wait) == 40, "ma_task_wait ABI");
MA_STATIC_ASSERT(sizeof(struct ma_task_reap) == 32, "ma_task_reap ABI");
MA_STATIC_ASSERT(sizeof(struct ma_task_query) == 40, "ma_task_query ABI");
MA_STATIC_ASSERT(sizeof(struct ma_completion_record) == 32,
                 "ma_completion_record ABI");
#undef MA_STATIC_ASSERT
#endif /* MINIACCEL_UAPI_H_ */
