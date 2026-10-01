/*-
 * Copyright (c) 2022 Beckhoff Automation GmbH & Co. KG
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <linux/export.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/anon_inodes.h>
#include <linux/sync_file.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-unwrap.h>
#include <uapi/linux/sync_file.h>

static int sync_file_release(struct inode *inode, struct file *file);
static __poll_t sync_file_poll(struct file *file, poll_table *wait);
static long sync_file_ioctl(struct file *file, unsigned int cmd,
    unsigned long arg);

static const struct file_operations sync_file_fops = {
	.release = sync_file_release,
	.poll = sync_file_poll,
	.unlocked_ioctl = sync_file_ioctl,
	.compat_ioctl = sync_file_ioctl,
};

static int
sync_file_release(struct inode *inode, struct file *file)
{
	struct sync_file *sf;

	sf = file->private_data;
	if (test_bit(POLL_ENABLED, &sf->flags))
		dma_fence_remove_callback(sf->fence, &sf->cb);
	dma_fence_put(sf->fence);
	kfree(sf);
	return (0);
}

static void
fence_check_cb_func(struct dma_fence *f, struct dma_fence_cb *cb)
{
	struct sync_file *sf;

	sf = container_of(cb, struct sync_file, cb);
	wake_up_all(&sf->wq);
}

static __poll_t
sync_file_poll(struct file *file, poll_table *wait)
{
	struct sync_file *sf;

	sf = file->private_data;
	poll_wait(file, &sf->wq, wait);
	if (list_empty(&sf->cb.node) &&
	    !test_and_set_bit(POLL_ENABLED, &sf->flags)) {
		if (dma_fence_add_callback(sf->fence, &sf->cb,
		    fence_check_cb_func) < 0)
			wake_up_all(&sf->wq);
	}
	return (dma_fence_is_signaled(sf->fence) ? POLLIN : 0);
}

/* Alloc a new sync_file */
static struct sync_file *
sf_alloc(void)
{
	struct sync_file *sf;

	sf = kzalloc(sizeof(struct sync_file), GFP_KERNEL);
	if (sf == NULL)
		goto err;

	sf->file = anon_inode_getfile("sync_file",
	    &sync_file_fops,
	    sf, 0);
	if (IS_ERR(sf->file))
		goto err;
	init_waitqueue_head(&sf->wq);
	INIT_LIST_HEAD(&sf->cb.node);
	return (sf);

err:
	kfree(sf);
	return (NULL);
}

/*
 * Get a sync_file from a file descriptor.  The reference on the file is kept
 * (the caller does fput(sf->file)), so that the sync_file cannot go away while
 * it is used.  NULL when fd is not open or is not a sync_file.
 */
static struct sync_file *
sf_from_fd(int fd)
{
	struct file *file;

	if ((file = fget(fd)) == NULL)
		return (NULL);
	if (file->f_op != &sync_file_fops) {
		fput(file);
		return (NULL);
	}
	return ((struct sync_file *)file->private_data);
}

/* Merge two sync_file into a new one */
static struct sync_file *
sf_merge(const char *name, struct sync_file *sf1, struct sync_file *sf2)
{
	struct sync_file *sf;
	struct dma_fence *fence;

	if ((sf = sf_alloc()) == NULL)
		return (NULL);
	fence = dma_fence_unwrap_merge(sf1->fence, sf2->fence);
	if (fence == NULL) {
		fput(sf->file);
		return (NULL);
	}
	sf->fence = fence;
	strlcpy(sf->user_name, name, sizeof(sf->user_name));
	return (sf);
}

static long
sync_file_ioctl_merge(struct sync_file *sf, unsigned long arg)
{
	struct sync_file *sf2, *sf3;
	struct sync_merge_data data;
	int fd, rv;

	rv = 0;
	if ((fd = get_unused_fd_flags(O_CLOEXEC)) < 0)
		return (fd);
	if (copy_from_user(&data, (void __user *)arg, sizeof(data))) {
		rv = -EFAULT;
		goto err;
	}
	if (data.flags || data.pad) {
		rv = -EINVAL;
		goto err;
	}
	if ((sf2 = sf_from_fd(data.fd2)) == NULL) {
		rv = -ENOENT;
		goto err;
	}
	data.name[sizeof(data.name) - 1] = '\0';
	if ((sf3 = sf_merge(data.name, sf, sf2)) == NULL) {
		rv = -ENOMEM;
		fput(sf2->file);
		goto err;
	}
	data.fence = fd;
	if (copy_to_user((void __user *)arg, &data, sizeof(data))) {
		rv = -EFAULT;
		fput(sf3->file);
		fput(sf2->file);
		goto err;
	}

	fd_install(fd, sf3->file);
	fput(sf2->file);

	return (0);

err:
	put_unused_fd(fd);
	return (rv);
}

static long
sync_file_ioctl_fence_info(struct sync_file *sf, unsigned long arg)
{
	struct sync_file_info info;
	struct sync_fence_info *fence_info = NULL;
	struct dma_fence **fences;
	int nfences, rv, i;

	rv = 0;
	if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
		return (-EFAULT);
	if (info.flags || info.pad)
		return (-EINVAL);

	if (dma_fence_is_array(sf->fence)) {
		struct dma_fence_array *array = to_dma_fence_array(sf->fence);

		nfences = array->num_fences;
		fences = array->fences;
	} else {
		nfences = 1;
		fences = &sf->fence;
	}

	/*
	 * For num_fences == 0 it means that the user only
	 * wants the actual number of fences and not the info
	 */
	if (info.num_fences == 0) {
		info.status = dma_fence_get_status(sf->fence);
		goto no_fences;
	} else {
		if (info.num_fences < nfences)
			return (-EINVAL);
		info.status = 1;
	}

	if ((fence_info = kzalloc(nfences * sizeof(struct sync_fence_info),
	      GFP_KERNEL)) == NULL)
		return (-ENOMEM);

	for (i = 0; i < nfences; i++) {
		strlcpy(fence_info[i].obj_name,
		    fences[i]->ops->get_timeline_name(fences[i]),
		    sizeof(fence_info[i].obj_name));
		strlcpy(fence_info[i].driver_name,
		    fences[i]->ops->get_driver_name(fences[i]),
		    sizeof(fence_info[i].driver_name));
		fence_info[i].status = dma_fence_get_status(fences[i]);
		while (test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &fences[i]->flags) &&
		    !test_bit(DMA_FENCE_FLAG_TIMESTAMP_BIT, &fences[i]->flags))
			cpu_relax();
		fence_info[i].timestamp_ns =
			test_bit(DMA_FENCE_FLAG_TIMESTAMP_BIT, &fences[i]->flags) ?
			ktime_to_ns(fences[i]->timestamp) : ktime_set(0, 0);
		info.status = info.status <= 0 ?
			info.status : fence_info[i].status;
	}
	if (copy_to_user(u64_to_user_ptr(info.sync_fence_info), fence_info,
	    nfences * sizeof(struct sync_fence_info))) {
		rv = -EFAULT;
		goto out;
	}

no_fences:
	sync_file_get_name(sf, info.name, sizeof(info.name));
	info.num_fences = nfences;
	if (copy_to_user((void __user *)arg, &info, sizeof(info)))
		rv = -EFAULT;
out:
	kfree(fence_info);
	return (rv);
}

static long
sync_file_ioctl(struct file *file, unsigned int cmd,
    unsigned long arg)
{
	struct sync_file *sf = file->private_data;

	switch (cmd) {
	case SYNC_IOC_MERGE:
		return (sync_file_ioctl_merge(sf, arg));
	case SYNC_IOC_FILE_INFO:
		return (sync_file_ioctl_fence_info(sf, arg));
	default:
		return (-ENOTTY);
	}
}

/*
 * Create a sync_file for a given fence
 */
struct sync_file *
sync_file_create(struct dma_fence *fence)
{
	struct sync_file *sf;

	sf = sf_alloc();
	if (sf == NULL)
		return (NULL);
	sf->fence = dma_fence_get(fence);
	return (sf);
}

/*
 * Get a fence based on a sync_file fd
 */
struct dma_fence *
sync_file_get_fence(int fd)
{
	struct sync_file *sf;
	struct dma_fence *fence;

	sf = sf_from_fd(fd);
	if (sf == NULL)
		return (NULL);
	fence = dma_fence_get(sf->fence);
	fput(sf->file);
	return (fence);
}

/*
 * Get the name of a sync_file
 */
char *
sync_file_get_name(struct sync_file *sf, char *buf, int len)
{

	if (sf == NULL || buf == NULL)
		return (NULL);
	if (sf->user_name[0] != '\0') {
		strlcpy(buf, sf->user_name, len);
		goto out;
	}
	snprintf(buf, len, "%s-%s%ju-%ju",
	    sf->fence->ops->get_driver_name(sf->fence),
	    sf->fence->ops->get_timeline_name(sf->fence),
	    (uintmax_t)sf->fence->context,
	    (uintmax_t)sf->fence->seqno);
out:
	return(buf);
}
