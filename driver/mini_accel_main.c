// SPDX-License-Identifier: GPL-2.0
#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/xarray.h>

#include "mini_accel_internal.h"

#define MA_MAX_CONTEXTS 64
#define MA_MAX_INFLIGHT 16

static dev_t ma_dev;
static struct cdev ma_cdev;
static struct class *ma_class;

/* Device-wide IDs prevent numeric collisions across independent opens. */
static DEFINE_MUTEX(ma_id_lock);
static u64 ma_next_id = 1;
static unsigned int ma_live;

static void ma_free_context(struct kref *ref)
{
	struct ma_context *ctx = container_of(ref, struct ma_context, ref);

	mutex_lock(&ma_id_lock);
	ma_live--;
	mutex_unlock(&ma_id_lock);
	kfree(ctx);
}

static int ma_open(struct inode *inode, struct file *file)
{
	struct ma_client *client = kzalloc(sizeof(*client), GFP_KERNEL);

	if (!client)
		return -ENOMEM;
	client->fifo = kvcalloc(MA_FIFO_SIZE, sizeof(*client->fifo),
				GFP_KERNEL_ACCOUNT);
	if (!client->fifo) {
		kfree(client);
		return -ENOMEM;
	}
	mutex_init(&client->read_lock);
	mutex_init(&client->submit_lock);
	init_waitqueue_head(&client->readable);
	mutex_init(&client->lock);
	INIT_LIST_HEAD(&client->buffers);
	xa_init(&client->contexts);
	file->private_data = client;
	return 0;
}

static int ma_release(struct inode *inode, struct file *file)
{
	struct ma_client *client = file->private_data;
	struct ma_context *ctx;
	unsigned long index;

	/* The final file reference is gone. No ioctl can still use this table. */
	mutex_lock(&client->lock);
	client->closing = true;
	mutex_unlock(&client->lock);
	wake_up_interruptible(&client->readable);
	ma_drop_buffers(client);
	xa_for_each(&client->contexts, index, ctx) {
		xa_erase(&client->contexts, index);
		ma_drop_jobs(client, ctx);
		kref_put(&ctx->ref, ma_free_context);
	}
	xa_destroy(&client->contexts);
	kvfree(client->fifo);
	kfree(client);
	return 0;
}

static long ma_query(void __user *arg)
{
	struct ma_device_query req;
	struct ma_device_query info = {
		.abi_version = MA_UAPI_VERSION,
		.max_contexts = MA_MAX_CONTEXTS,
		.max_inflight = MA_MAX_INFLIGHT,
		.max_queue_depth = MA_QUEUE_DEPTH,
		.capability_bits = MA_CAP_NOP | MA_CAP_DELAY,
	};

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (req.reserved[0] || req.reserved[1])
		return -EINVAL;
	return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static long ma_create(struct ma_client *client, void __user *arg)
{
	struct ma_context_create req;
	struct ma_context *ctx;
	int ret;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (req.reserved[0] || req.reserved[1] ||
	    !req.requested_max_inflight ||
	    req.requested_max_inflight > MA_MAX_INFLIGHT)
		return -EINVAL;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	kref_init(&ctx->ref);
	xa_init(&ctx->jobs);
	ctx->max_inflight = req.requested_max_inflight;
	mutex_lock(&ma_id_lock);
	if (ma_live >= MA_MAX_CONTEXTS || ma_next_id > U32_MAX) {
		mutex_unlock(&ma_id_lock);
		kfree(ctx);
		return -ENOSPC;
	}
	req.context_handle = ma_next_id++;
	ma_live++;
	mutex_unlock(&ma_id_lock);

	/* Reserve storage before copyout. A partially copied ID is never reusable. */
	ret = xa_insert(&client->contexts, req.context_handle, ctx, GFP_KERNEL);
	if (ret)
		goto put;
	if (copy_to_user(arg, &req, sizeof(req)))
		ret = -EFAULT;

	mutex_lock(&client->lock);
	if (ret)
		xa_erase(&client->contexts, req.context_handle);
	else
		ctx->published = true;
	mutex_unlock(&client->lock);
	if (!ret)
		return 0;
put:
	kref_put(&ctx->ref, ma_free_context);
	return ret;
}

static long ma_destroy(struct ma_client *client, void __user *arg)
{
	struct ma_context_destroy req;
	struct ma_context *ctx;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (req.reserved0 || req.reserved[0] || req.reserved[1])
		return -EINVAL;

	mutex_lock(&client->lock);
	ctx = xa_load(&client->contexts, req.context_handle);
	if (!ctx || !ctx->published) {
		mutex_unlock(&client->lock);
		return -ENOENT;
	}
	if (ctx->inflight || ctx->buffers) {
		mutex_unlock(&client->lock);
		return -EBUSY;
	}
	xa_erase(&client->contexts, req.context_handle);
	mutex_unlock(&client->lock);
	ma_drop_jobs(client, ctx);
	kref_put(&ctx->ref, ma_free_context);
	return 0;
}

static long ma_ioctl(struct file *file, unsigned int cmd, unsigned long addr)
{
	void __user *arg = (void __user *)addr;

	/* Match the complete ioctl encoding, including direction and size. */
	switch (cmd) {
	case MA_IOCTL_DEVICE_QUERY:
		return ma_query(arg);
	case MA_IOCTL_CREATE_CONTEXT:
		return ma_create(file->private_data, arg);
	case MA_IOCTL_DESTROY_CONTEXT:
		return ma_destroy(file->private_data, arg);
	case MA_IOCTL_ALLOC_BUFFER:
	case MA_IOCTL_FREE_BUFFER:
		return ma_buffer_ioctl(file->private_data, cmd, arg);
	default:
		return ma_job_ioctl(file->private_data, cmd, arg);
	}
}

static const struct file_operations ma_fops = {
	.owner = THIS_MODULE,
	.open = ma_open,
	.release = ma_release,
	.mmap = ma_mmap,
	.read = ma_read,
	.poll = ma_poll,
	.unlocked_ioctl = ma_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = compat_ptr_ioctl,
#endif
};

static int __init ma_init(void)
{
	struct device *dev;
	int ret;

	/* cdev_add makes callbacks reachable, so prepare the worker first. */
	ret = ma_jobs_init();
	if (ret)
		return ret;
	ret = alloc_chrdev_region(&ma_dev, 0, 1, MA_NAME);
	if (ret)
		goto jobs;
	cdev_init(&ma_cdev, &ma_fops);
	ma_cdev.owner = THIS_MODULE;
	ret = cdev_add(&ma_cdev, ma_dev, 1);
	if (ret)
		goto unregister;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
	ma_class = class_create(THIS_MODULE, MA_NAME);
#else
	ma_class = class_create(MA_NAME);
#endif
	if (IS_ERR(ma_class)) {
		ret = PTR_ERR(ma_class);
		goto del;
	}
	dev = device_create(ma_class, NULL, ma_dev, NULL, MA_NAME);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto destroy;
	}
	pr_info(MA_NAME ": loaded %u:%u\n", MAJOR(ma_dev), MINOR(ma_dev));
	return 0;
destroy:
	class_destroy(ma_class);
del:
	cdev_del(&ma_cdev);
unregister:
	unregister_chrdev_region(ma_dev, 1);
jobs:
	ma_jobs_exit();
	return ret;
}

static void __exit ma_exit(void)
{
	ma_jobs_exit();
	device_destroy(ma_class, ma_dev);
	class_destroy(ma_class);
	cdev_del(&ma_cdev);
	unregister_chrdev_region(ma_dev, 1);
	ma_buffer_report();
	pr_info(MA_NAME ": unloaded, live_contexts=%u\n", ma_live);
}

module_init(ma_init);
module_exit(ma_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MiniAccel context control and asynchronous NOP/DELAY execution");
