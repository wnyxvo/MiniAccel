// SPDX-License-Identifier: GPL-2.0
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "mini_accel_internal.h"

struct ma_job {
	struct work_struct work;
	struct completion done;
	struct kref ref;
	struct ma_client *client;
	struct ma_context *ctx;
	struct ma_task_submit request;
	u32 state, result;
	bool published;
};

static struct workqueue_struct *ma_queue;
static atomic_t ma_active_jobs = ATOMIC_INIT(0);
static atomic_t ma_canceled = ATOMIC_INIT(0);

int ma_jobs_init(void)
{
	ma_queue = alloc_ordered_workqueue(MA_NAME, 0);
	return ma_queue ? 0 : -ENOMEM;
}

void ma_jobs_exit(void)
{
	destroy_workqueue(ma_queue);
	pr_info(MA_NAME ": active=%d canceled=%d\n",
		atomic_read(&ma_active_jobs), atomic_read(&ma_canceled));
}

static void ma_free_job(struct kref *ref)
{
	kfree(container_of(ref, struct ma_job, ref));
}

/* One reservation becomes one record. No allocation on the completion path. */
static void ma_finish(struct ma_job *job, u32 state, u32 result)
{
	struct ma_client *client = job->client;
	unsigned int tail;

	lockdep_assert_held(&client->lock);
	if (completion_done(&job->done))
		return;
	job->state = state;
	job->result = result;
	job->ctx->inflight--;
	atomic_dec(&ma_active_jobs);
	if (state == MA_TASK_CANCELED)
		atomic_inc(&ma_canceled);

	tail = (client->head + client->ready) % MA_FIFO_SIZE;
	client->fifo[tail] = (struct ma_completion_record) {
		.context_handle = job->request.context_handle,
		.task_sequence = job->request.task_sequence,
		.state = state,
		.result_errno = result,
		.completed_ns = ktime_get_ns(),
	};
	client->reserved--;
	WRITE_ONCE(client->ready, client->ready + 1);
	complete_all(&job->done);
	wake_up_interruptible(&client->readable);
}

static void ma_execute(struct work_struct *work)
{
	struct ma_job *job = container_of(work, struct ma_job, work);
	struct ma_client *client = job->client;

	mutex_lock(&client->lock);
	if (client->closing) {
		ma_finish(job, MA_TASK_CANCELED, ECANCELED);
		goto out;
	}
	job->state = MA_TASK_RUNNING;
	mutex_unlock(&client->lock);

	pr_info_once(MA_NAME ": worker=%s pid=%d sequence=%llu\n",
		     current->comm, current->pid, job->request.task_sequence);
	if (job->request.delay_ms)
		msleep(job->request.delay_ms);

	mutex_lock(&client->lock);
	ma_finish(job, MA_TASK_COMPLETED, 0);
out:
	/* Once unlocked, REAP may drop the registry's last reference. */
	mutex_unlock(&client->lock);
}

/* Detached context: no new lookups. Final release also owns all pending work. */
void ma_drop_jobs(struct ma_client *client, struct ma_context *ctx)
{
	struct ma_job *job;
	unsigned long index;
	unsigned int count = 0;

	xa_for_each(&ctx->jobs, index, job) {
		if (client->closing && cancel_work_sync(&job->work)) {
			mutex_lock(&client->lock);
			ma_finish(job, MA_TASK_CANCELED, ECANCELED);
			mutex_unlock(&client->lock);
		}
		xa_erase(&ctx->jobs, index);
		kref_put(&job->ref, ma_free_job);
		count++;
		cond_resched();
	}
	xa_destroy(&ctx->jobs);
	mutex_lock(&client->lock);
	client->history -= count;
	mutex_unlock(&client->lock);
}

static struct ma_context *ma_lookup(struct ma_client *client, u32 handle)
{
	struct ma_context *ctx = xa_load(&client->contexts, handle);

	return ctx && ctx->published ? ctx : NULL;
}

static int ma_submit(struct ma_client *client, void __user *arg)
{
	struct ma_task_submit req;
	struct ma_context *ctx;
	struct ma_job *job;
	int ret;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (req.reserved[0] || req.reserved[1] || req.flags ||
	    req.delay_ms > 1000 || (req.opcode == MA_OP_NOP && req.delay_ms))
		return -EINVAL;
	if (req.opcode != MA_OP_NOP && req.opcode != MA_OP_DELAY)
		return -EOPNOTSUPP;
	job = kzalloc(sizeof(*job), GFP_KERNEL_ACCOUNT);
	if (!job)
		return -ENOMEM;
	INIT_WORK(&job->work, ma_execute);
	init_completion(&job->done);
	kref_init(&job->ref);
	job->client = client;
	job->state = MA_TASK_QUEUED;

	/* Serialize provisional sequence numbers, but let the worker progress. */
	mutex_lock(&client->submit_lock);
	mutex_lock(&client->lock);
	ret = -ESHUTDOWN;
	if (client->closing)
		goto out;
	ctx = ma_lookup(client, req.context_handle);
	ret = -ENOENT;
	if (!ctx)
		goto out;
	ret = -ENOSPC;
	if (client->history >= MA_HISTORY_SIZE || ctx->last_sequence == ULONG_MAX)
		goto out;
	ret = -EAGAIN;
	if (ctx->inflight >= ctx->max_inflight ||
	    client->ready + client->reserved >= MA_FIFO_SIZE ||
	    !atomic_add_unless(&ma_active_jobs, 1, MA_QUEUE_DEPTH))
		goto out;
	ctx->inflight++;
	client->reserved++;
	client->history++;
	req.task_sequence = ctx->last_sequence + 1;
	job->request = req;
	job->ctx = ctx;
	ret = xa_insert(&ctx->jobs, req.task_sequence, job, GFP_KERNEL_ACCOUNT);
	if (ret)
		goto rollback;

	mutex_unlock(&client->lock);
	ret = copy_to_user(arg, &req, sizeof(req)) ? -EFAULT : 0;
	mutex_lock(&client->lock);
	if (ret) {
		xa_erase(&ctx->jobs, req.task_sequence);
		goto rollback;
	}
	ctx->last_sequence = req.task_sequence;
	job->published = true;
	pr_info_once(MA_NAME ": submitter=%s pid=%d sequence=%llu\n",
		     current->comm, current->pid, req.task_sequence);
	/* Fresh work item, queued exactly once while the file pins the module. */
	queue_work(ma_queue, &job->work);
	goto out;
rollback:
	ctx->inflight--;
	client->reserved--;
	client->history--;
	atomic_dec(&ma_active_jobs);
out:
	mutex_unlock(&client->lock);
	mutex_unlock(&client->submit_lock);
	if (ret)
		kref_put(&job->ref, ma_free_job);
	return ret;
}

static int ma_wait(struct ma_job *job, u32 timeout)
{
	long left;

	if (!timeout)
		return completion_done(&job->done) ? 0 : -EAGAIN;
	if (timeout == U32_MAX)
		return wait_for_completion_interruptible(&job->done);
	left = wait_for_completion_interruptible_timeout(&job->done,
							msecs_to_jiffies(timeout));
	if (left < 0)
		return left;
	return left ? 0 : -ETIMEDOUT;
}

long ma_job_ioctl(struct ma_client *client, unsigned int cmd, void __user *arg)
{
	struct ma_task_query query;
	struct ma_task_wait wait;
	struct ma_task_reap reap;
	struct ma_context *ctx;
	struct ma_job *job;
	u64 sequence;
	u32 handle;
	int ret = 0;

	switch (cmd) {
	case MA_IOCTL_SUBMIT_TASK:
		return ma_submit(client, arg);
	case MA_IOCTL_WAIT_TASK:
		if (copy_from_user(&wait, arg, sizeof(wait)))
			return -EFAULT;
		if (wait.reserved[0] || wait.reserved[1])
			return -EINVAL;
		handle = wait.context_handle;
		sequence = wait.task_sequence;
		break;
	case MA_IOCTL_QUERY_TASK:
		if (copy_from_user(&query, arg, sizeof(query)))
			return -EFAULT;
		if (query.reserved0 || query.reserved[0] || query.reserved[1])
			return -EINVAL;
		handle = query.context_handle;
		sequence = query.task_sequence;
		break;
	case MA_IOCTL_REAP_TASK:
		if (copy_from_user(&reap, arg, sizeof(reap)))
			return -EFAULT;
		if (reap.reserved0 || reap.reserved[0] || reap.reserved[1])
			return -EINVAL;
		handle = reap.context_handle;
		sequence = reap.task_sequence;
		break;
	default:
		return -ENOTTY;
	}

	mutex_lock(&client->lock);
	ctx = ma_lookup(client, handle);
	job = ctx && sequence <= ULONG_MAX ? xa_load(&ctx->jobs, sequence) : NULL;
	if (!job || !job->published) {
		mutex_unlock(&client->lock);
		return -ENOENT;
	}
	if (cmd == MA_IOCTL_REAP_TASK) {
		if (!completion_done(&job->done)) {
			mutex_unlock(&client->lock);
			return -EBUSY;
		}
		xa_erase(&ctx->jobs, sequence);
		client->history--;
		mutex_unlock(&client->lock);
		kref_put(&job->ref, ma_free_job);
		return 0;
	}
	if (cmd == MA_IOCTL_QUERY_TASK) {
		query.state = job->state;
		query.result_errno = job->result;
		mutex_unlock(&client->lock);
		return copy_to_user(arg, &query, sizeof(query)) ? -EFAULT : 0;
	}

	/* A concurrent REAP or destroy cannot free an already waiting Job. */
	kref_get(&job->ref);
	mutex_unlock(&client->lock);
	ret = ma_wait(job, wait.timeout_ms);
	if (!ret) {
		wait.state = job->state;
		wait.result_errno = job->result;
		if (copy_to_user(arg, &wait, sizeof(wait)))
			ret = -EFAULT;
	}
	kref_put(&job->ref, ma_free_job);
	return ret;
}

__poll_t ma_poll(struct file *file, poll_table *wait)
{
	struct ma_client *client = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &client->readable, wait);
	mutex_lock(&client->lock);
	if (client->ready)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (client->closing)
		mask |= EPOLLHUP | EPOLLERR;
	mutex_unlock(&client->lock);
	return mask;
}

ssize_t ma_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	struct ma_client *client = file->private_data;
	const size_t size = sizeof(*client->fifo);
	unsigned int n, head;
	ssize_t ret;

	if (count < size || count % size)
		return -EINVAL;
	for (;;) {
		if (mutex_lock_interruptible(&client->read_lock))
			return -ERESTARTSYS;
		mutex_lock(&client->lock);
		if (client->ready)
			break;
		mutex_unlock(&client->lock);
		mutex_unlock(&client->read_lock);
		if (READ_ONCE(client->closing))
			return 0;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(client->readable,
			READ_ONCE(client->ready) || READ_ONCE(client->closing));
		if (ret)
			return ret;
	}
	/* One contiguous prefix. While copying, the unread slots remain charged. */
	head = client->head;
	n = min_t(size_t, count / size, min(client->ready, MA_FIFO_SIZE - head));
	mutex_unlock(&client->lock);
	ret = -EFAULT;
	if (!copy_to_user(buf, &client->fifo[head], n * size)) {
		mutex_lock(&client->lock);
		client->head = (head + n) % MA_FIFO_SIZE;
		WRITE_ONCE(client->ready, client->ready - n);
		mutex_unlock(&client->lock);
		ret = n * size;
	}
	mutex_unlock(&client->read_lock);
	return ret;
}
