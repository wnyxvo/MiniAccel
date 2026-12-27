// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/sizes.h>
#include <linux/version.h>
#include <linux/vmalloc.h>
#include "mini_accel_internal.h"

struct ma_buffer {
	struct list_head link;
	struct kref ref;
	struct ma_client *client;
	struct ma_context *ctx;
	void *mem;
	size_t size;
	u32 id;
	unsigned long token;
};

static DEFINE_MUTEX(ids);
static u64 next_id = 1, next_page = 1;
static atomic_long_t live, maps, charged;

static void ma_buffer_release(struct kref *ref)
{
	struct ma_buffer *b = container_of(ref, struct ma_buffer, ref);
	struct ma_client *c = b->client;

	vfree(b->mem);
	mutex_lock(&c->lock);
	c->count--;
	c->bytes -= b->size;
	b->ctx->buffers--;
	mutex_unlock(&c->lock);
	atomic_long_dec(&live);
	atomic_long_sub(b->size, &charged);
	kfree(b);
}

static long ma_alloc(struct ma_client *c, void __user *arg)
{
	struct ma_buffer_alloc r;
	struct ma_buffer *b;
	struct ma_context *ctx;
	int err = -ENOENT;

	if (copy_from_user(&r, arg, sizeof(r)))
		return -EFAULT;
	if (r.reserved[0] || r.reserved[1] || !r.bytes || r.bytes > SZ_16M)
		return -EINVAL;
	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->size = PAGE_ALIGN((size_t)r.bytes);
	mutex_lock(&c->lock);
	ctx = xa_load(&c->contexts, r.context_handle);
	if (!ctx || !ctx->published || c->closing)
		goto reject;
	err = -ENOSPC;
	if (c->count >= 64 || c->bytes > SZ_64M - b->size)
		goto reject;
	mutex_lock(&ids);
	if (next_id > U32_MAX ||
	    next_page > min_t(u64, ULONG_MAX, S64_MAX >> PAGE_SHIFT) -
			 (b->size >> PAGE_SHIFT)) {
		mutex_unlock(&ids);
		goto reject;
	}
	r.buffer_handle = b->id = next_id++;
	b->token = next_page;
	next_page += b->size >> PAGE_SHIFT;
	r.mmap_offset = (u64)b->token << PAGE_SHIFT;
	mutex_unlock(&ids);
	kref_init(&b->ref);
	b->client = c;
	b->ctx = ctx;
	ctx->buffers++;
	c->count++;
	c->bytes += b->size;
	atomic_long_inc(&live);
	atomic_long_add(b->size, &charged);
	mutex_unlock(&c->lock);

	b->mem = vmalloc_user(b->size);
	err = -ENOMEM;
	if (b->mem) {
		err = -EFAULT;
		if (!copy_to_user(arg, &r, sizeof(r))) {
			mutex_lock(&c->lock);
			list_add(&b->link, &c->buffers);
			mutex_unlock(&c->lock);
			return 0;
		}
	}
	kref_put(&b->ref, ma_buffer_release);
	return err;
reject:
	mutex_unlock(&c->lock);
	kfree(b);
	return err;
}

long ma_buffer_ioctl(struct ma_client *c, unsigned int cmd, void __user *arg)
{
	struct ma_buffer_free r;
	struct ma_buffer *b;

	if (cmd == MA_IOCTL_ALLOC_BUFFER)
		return ma_alloc(c, arg);
	if (copy_from_user(&r, arg, sizeof(r)))
		return -EFAULT;
	if (r.reserved[0] || r.reserved[1])
		return -EINVAL;
	mutex_lock(&c->lock);
	list_for_each_entry(b, &c->buffers, link) {
		if (b->id == r.buffer_handle &&
		    b->ctx == xa_load(&c->contexts, r.context_handle)) {
			list_del(&b->link);
			mutex_unlock(&c->lock);
			kref_put(&b->ref, ma_buffer_release);
			return 0;
		}
	}
	mutex_unlock(&c->lock);
	return -ENOENT;
}

static void ma_vopen(struct vm_area_struct *vma)
{
	struct ma_buffer *b = vma->vm_private_data;

	kref_get(&b->ref);
	atomic_long_inc(&maps);
}

static void ma_vclose(struct vm_area_struct *vma)
{
	struct ma_buffer *b = vma->vm_private_data;

	atomic_long_dec(&maps);
	kref_put(&b->ref, ma_buffer_release);
}

static const struct vm_operations_struct ma_vm_ops = {
	.open = ma_vopen,
	.close = ma_vclose,
};

int ma_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct ma_client *c = file->private_data;
	struct ma_buffer *b;
	unsigned long len = vma->vm_end - vma->vm_start;
	int ret = -ENOENT;

	if (!(vma->vm_flags & VM_SHARED) || !len || !PAGE_ALIGNED(len))
		return -EINVAL;
	mutex_lock(&c->lock);
	list_for_each_entry(b, &c->buffers, link) {
		if (vma->vm_pgoff != b->token)
			continue;
		if (len > b->size) {
			ret = -EINVAL;
			break;
		}
		kref_get(&b->ref);
		mutex_unlock(&c->lock);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
		vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
#else
		vma->vm_flags |= VM_DONTEXPAND | VM_DONTDUMP;
#endif
		ret = remap_vmalloc_range(vma, b->mem, 0);
		if (ret) {
			kref_put(&b->ref, ma_buffer_release);
			return ret;
		}
		/* Initial VMA consumes the lookup reference. */
		vma->vm_private_data = b;
		vma->vm_ops = &ma_vm_ops;
		atomic_long_inc(&maps);
		return 0;
	}
	mutex_unlock(&c->lock);
	return ret;
}

void ma_drop_buffers(struct ma_client *c)
{
	struct ma_buffer *b, *tmp;

	/* Final file release excludes all operations and VMAs. */
	list_for_each_entry_safe(b, tmp, &c->buffers, link) {
		list_del(&b->link);
		kref_put(&b->ref, ma_buffer_release);
	}
}

void ma_buffer_report(void)
{
	pr_info("mini_accel: buffers=%ld maps=%ld bytes=%ld\n",
		atomic_long_read(&live), atomic_long_read(&maps),
		atomic_long_read(&charged));
}
