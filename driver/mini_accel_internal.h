/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MINI_ACCEL_INTERNAL_H
#define MINI_ACCEL_INTERNAL_H

#include <linux/fs.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/xarray.h>

#include "miniaccel_uapi.h"

#define MA_NAME "mini_accel"
#define MA_QUEUE_DEPTH 256
#define MA_FIFO_SIZE 1024
#define MA_HISTORY_SIZE 65536

struct ma_client {
	/* submit/read serialize user copies independently, always outside lock. */
	struct mutex submit_lock;
	struct mutex read_lock;
	struct mutex lock;
	struct xarray contexts;
	struct list_head buffers;
	unsigned int count;
	size_t bytes;
	bool closing;
	wait_queue_head_t readable;
	struct ma_completion_record *fifo;
	unsigned int head, ready, reserved, history;
};

struct ma_context {
	struct kref ref;
	u32 max_inflight;
	bool published;
	struct xarray jobs;
	unsigned long last_sequence;
	unsigned int inflight;
	unsigned int buffers;
};

long ma_buffer_ioctl(struct ma_client *c, unsigned int cmd, void __user *arg);
int ma_mmap(struct file *file, struct vm_area_struct *vma);
void ma_drop_buffers(struct ma_client *c);
void ma_buffer_report(void);
int ma_jobs_init(void);
void ma_jobs_exit(void);
void ma_drop_jobs(struct ma_client *client, struct ma_context *ctx);
long ma_job_ioctl(struct ma_client *client, unsigned int cmd, void __user *arg);
ssize_t ma_read(struct file *file, char __user *buf, size_t count, loff_t *pos);
__poll_t ma_poll(struct file *file, poll_table *wait);

#endif
