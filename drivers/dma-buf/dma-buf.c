/*-
 * Copyright (c) 2016 Matt Macy (mmacy@nextbsd.org)
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <sys/cdefs.h>
__FBSDID("$FreeBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/kernel.h>
#include <sys/sysctl.h>
#include <sys/proc.h>
#include <sys/sglist.h>
#include <sys/sleepqueue.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/mman.h>
#include <sys/bus.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filio.h>
#include <sys/unistd.h>
#include <sys/capsicum.h>

#include <vm/vm.h>
#include <vm/pmap.h>

#if __FreeBSD_version < 1403503 || \
    (__FreeBSD_version >= 1500000 && __FreeBSD_version < 1500047)
#include <machine/stdarg.h>
#else
#include <sys/stdarg.h>
#endif

#include <linux/list.h>
#include <linux/dma-buf.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/dma-resv.h>
#include <linux/sync_file.h>

#include <uapi/linux/dma-buf.h>

#undef file
#undef fget

#ifdef NOT_YET
#define	CONFIG_DMABUF_MOVE_NOTIFY
#endif

struct db_list {
	struct list_head head;
	struct sx lock;
};

static struct db_list db_list;
MALLOC_DEFINE(M_DMABUF, "dmabuf", "dmabuf allocator");

static fo_close_t dma_buf_close;
static fo_stat_t dma_buf_stat;
static fo_fill_kinfo_t dma_buf_fill_kinfo;
static fo_mmap_t dma_buf_mmap_fileops;
static fo_poll_t dma_buf_poll;
static fo_seek_t dma_buf_seek;
static fo_ioctl_t dma_buf_ioctl;

struct fileops dma_buf_fileops  = {
	.fo_read = invfo_rdwr,
	.fo_write = invfo_rdwr,
	.fo_truncate = invfo_truncate,
	.fo_ioctl = dma_buf_ioctl,
	.fo_poll = dma_buf_poll,
	.fo_kqfilter = invfo_kqfilter,
	.fo_stat = dma_buf_stat,
	.fo_close = dma_buf_close,
	.fo_chmod = invfo_chmod,
	.fo_chown = invfo_chown,
	.fo_sendfile = invfo_sendfile,
	.fo_seek = dma_buf_seek,
	.fo_fill_kinfo = dma_buf_fill_kinfo,
	.fo_mmap = dma_buf_mmap_fileops,
	.fo_flags = DFLAG_PASSABLE|DFLAG_SEEKABLE,
};

/* To upstream */
#ifndef DTYPE_DMABUF
#define	DTYPE_DMABUF	100
#endif

#define fp_is_db(fp) ((fp)->f_ops == &dma_buf_fileops)

static int
dma_buf_close(struct file *fp, struct thread *td)
{
	struct dma_buf *db;

	if (!fp_is_db(fp))
		return (EINVAL);

	db = fp->f_data;

	MPASS(db->cb_shared.active == 0);
	MPASS(db->cb_excl.active == 0);

	/* release DMA buffer */
	db->ops->release(db);

	sx_xlock(&db_list.lock);
	list_del(&db->list_node);
	sx_xunlock(&db_list.lock);

	if (db->resv == (struct dma_resv *)&db[1])
		dma_resv_fini(db->resv);

	free(db, M_DMABUF);
	return (0);
}

static int
dma_buf_stat(struct file *fp, struct stat *sb,
	     struct ucred *active_cred __unused)
{

	/* XXX need to define flags for st_mode */
	memset(sb, 0, sizeof(*sb));
	return (0);
}


static int
dma_buf_fill_kinfo(struct file *fp, struct kinfo_file *kif,
		   struct filedesc *fdp __unused)
{

	/* XXX pass this on to stat */
	return (0);
}

static int
dma_buf_mmap_single(struct file* fp, vm_ooffset_t *off, vm_size_t size,
    struct vm_object **obj, int prot, struct thread *td)
{
	struct task_struct *task;
	struct mm_struct *mm;
	struct dma_buf *db;
	struct vm_area_struct *vma;
	vm_memattr_t attr;
	int ret = 0;

	db = fp->f_data;

	linux_set_current(td);

	/*
	 * The same VM object might be shared by multiple processes
	 * and the mm_struct is usually freed when a process exits.
	 *
	 * The atomic reference below makes sure the mm_struct is
	 * available as long as the vmap is in the linux_vma_head.
	 */
	task = current;
	mm = task->mm;
	if (atomic_inc_not_zero(&mm->mm_users) == 0)
		return (EINVAL);

	vma = malloc(sizeof(struct vm_area_struct), M_DMABUF, M_ZERO|M_NOWAIT);
	if (vma == NULL){
		ret = ENOMEM;
		goto out;
	}

	vma->vm_start = 0;
	vma->vm_end = size;
	vma->vm_pgoff = *off / PAGE_SIZE;
	vma->vm_mm = mm;
	vma->vm_flags = vma->vm_page_prot = (prot & VM_PROT_ALL);
	vma->vm_flags |= VM_SHARED;
	vma->vm_ops = NULL;
	vma->vm_pfn = 0;
	/* XXX: No linux file available to assign to vma->vm_file. */

	if (unlikely(down_write_killable(&vma->vm_mm->mmap_sem))){
		ret = EINTR;
		goto out;
	}

	ret = -db->ops->mmap(db, vma);
	up_write(&vma->vm_mm->mmap_sem);
	if (ret != 0)
		goto out;

	attr = pgprot2cachemode(vma->vm_page_prot);

	/* Reuse the vm_obj field to allow the driver to create its own object. */
	if (vma->vm_obj != NULL) {
		*obj = vma->vm_obj;
		mmput(mm);
		free(vma, M_DMABUF);
	} else if (vma->vm_ops != NULL) {
		/*
		 * Linux drivers set the vm_ops and vm_private_data fields
		 * during a mmap() call to indicate that the driver wants to use
		 * the LinuxKPI VM operations.  Therefore, we must store the vma
		 * and create an OBJT_DEVICE or OBJT_MGTDEVICE for it.
		 *
		 * See sys/compat/linuxkpi/common/src/linux_compat.c
		 */
		panic("TODO:implement this when we need it");
	} else {
		/*
		 * If the Linux driver sets neither vm_obj nor vm_ops, we assume
		 * it sets vma->vm_pfn and that the memory region is contiguous.
		 * Consequently, we create an OBJT_SGT for it.
		 *
		 * See sys/compat/linuxkpi/common/src/linux_compat.c
		 */
		panic("TODO:implement this when we need it");
	}

	if (attr != VM_MEMATTR_DEFAULT) {
		VM_OBJECT_WLOCK(*obj);
		vm_object_set_memattr(*obj, attr);
		VM_OBJECT_WUNLOCK(*obj);
	}
	*off = 0;
	return (ret);

out:
	mmput(mm);
	free(vma, M_DMABUF);
	return (ret);
}

static int
dma_buf_mmap_fileops(struct file *fp, vm_map_t map, vm_offset_t *addr,
	     vm_size_t size, vm_prot_t prot, vm_prot_t cap_maxprot,
	     int flags, vm_ooffset_t foff, struct thread *td)
{
	struct dma_buf *db;
	vm_object_t object;
	int maxprot;
	int ret = 0;

	if (!fp_is_db(fp))
		return (EINVAL);

	db = fp->f_data;
	if (foff + size > db->size)
		return (EINVAL);

	if (db->ops->mmap == NULL)
		return (EINVAL);

	maxprot = VM_PROT_NONE;

	/* dma_buf do not provide private mapping */
	if ((flags & MAP_PRIVATE) != 0)
		return (EACCES);

	/*
	 * Ensure that file and memory protections are
	 * compatible.
	 */
	if ((fp->f_flag & FREAD) != 0)
		maxprot |= VM_PROT_READ;
	else if ((prot & VM_PROT_READ) != 0)
		return (EACCES);
	if ((fp->f_flag & FWRITE) != 0)
		maxprot |= VM_PROT_WRITE;
	else if ((prot & VM_PROT_WRITE) != 0)
		return (EACCES);

	maxprot &= cap_maxprot;

	ret = dma_buf_mmap_single(fp, &foff, size, &object, prot, td);
	if (ret != 0)
		return (ret);

	ret = vm_mmap_object(map, addr, size, prot, maxprot, flags, object,
	    foff, FALSE, td);
	if (ret != 0)
		vm_object_deallocate(object);

	return (ret);
}

static int
dma_buf_seek(struct file *fp, off_t offset, int whence, struct thread *td)
{
	struct dma_buf *db;
	off_t base;
	
	if (!fp_is_db(fp))
		return (EINVAL);

	db = fp->f_data;

	if (offset != 0)
		return (EINVAL);
	
	if (whence == SEEK_END)
		base = db->size;
	else if (whence == SEEK_SET)
		base = 0;
	else
		return (EINVAL);

	td->td_retval[0] = fp->f_offset = base;
	return (0);
}

static int
dma_buf_poll(struct file *fp, int events,
	     struct ucred *active_cred, struct thread *td)
{
	// TODO: implement this when we need it (mostly used for cross-device fence sync)
	return (ENOTSUP);
}

static long
dma_buf_export_sync_file(struct dma_buf *db, void *data)
{
	struct dma_buf_export_sync_file *arg;
	enum dma_resv_usage usage;
	struct dma_fence *fence;
	struct sync_file *sync_file;
	int fd, ret;

	arg = data;

	/*
	 * Only DMA_BUF_SYNC_READ and/or DMA_BUF_SYNC_WRITE must be specified
	 * in the flags.
	 */
	if ((arg->flags & ~DMA_BUF_SYNC_RW) != 0 ||
	    (arg->flags & DMA_BUF_SYNC_RW) == 0)
		return (EINVAL);

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return (-fd);

	fence = NULL;
	usage = dma_resv_usage_rw(arg->flags & DMA_BUF_SYNC_WRITE);
	ret = -dma_resv_get_singleton(db->resv, usage, &fence);
	if (ret) {
		put_unused_fd(fd);
		return (ret);
	}

	if (!fence)
		fence = dma_fence_get_stub();

	sync_file = sync_file_create(fence);
	dma_fence_put(fence);

	if (sync_file == NULL)
		return (ENOMEM);

	arg->fd = fd;

	/*
	 * `struct sync_file` field is named `file`. However, linuxkpi
	 * redefines `file` to `linux_file` to work around the conflict with
	 * FreeBSD's own `struct file`. As a side effect, `struct sync_file`
	 * member is also renamed.
	 */
	fd_install(fd, sync_file->linux_file);

	return (0);
}

static long
dma_buf_import_sync_file(struct dma_buf *db, const void *data)
{
	const struct dma_buf_import_sync_file *arg;
	enum dma_resv_usage usage;
	struct dma_fence *fence, *f;
	struct dma_fence_unwrap iter;
	unsigned int num_fences;
	int ret;

	arg = data;

	/*
	 * Only DMA_BUF_SYNC_READ and/or DMA_BUF_SYNC_WRITE must be specified
	 * in the flags.
	 */
	if ((arg->flags & ~DMA_BUF_SYNC_RW) != 0 ||
	    (arg->flags & DMA_BUF_SYNC_RW) == 0)
		return (EINVAL);

	fence = sync_file_get_fence(arg->fd);
	if (fence == NULL)
		return (EINVAL);

	usage = arg->flags & DMA_BUF_SYNC_WRITE ?
		DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ;

	ret = 0;
	num_fences = 0;
	dma_fence_unwrap_for_each(f, &iter, fence) {
		++num_fences;
	}

	if (num_fences > 0) {
		dma_resv_lock(db->resv, NULL);

		ret = -dma_resv_reserve_fences(db->resv, num_fences);
		if (!ret) {
			dma_fence_unwrap_for_each(f, &iter, fence) {
				dma_resv_add_fence(db->resv, f, usage);
			}
		}

		dma_resv_unlock(db->resv);
	}

	dma_fence_put(fence);

	return (ret);
}

static int
dma_buf_begin_cpu_access(struct dma_buf *db, enum dma_data_direction dir)
{

	MPASS(db != NULL);
	if (db->ops->begin_cpu_access)
		return (db->ops->begin_cpu_access(db, dir));
	return (0);
}

static int
dma_buf_end_cpu_access(struct dma_buf *db, enum dma_data_direction dir)
{
	MPASS(db != NULL);
	if (db->ops->end_cpu_access)
		return (db->ops->end_cpu_access(db, dir));
	return (0);
}

static int
dma_buf_ioctl(struct file *fp, u_long com, void *data,
	      struct ucred *active_cred, struct thread *td)
{
	struct dma_buf *db;
	struct dma_buf_sync *sync;
	enum dma_data_direction dir;
	int rc;

	if (!fp_is_db(fp))
		return (EINVAL);

	db = fp->f_data;
	rc = 0;

	switch (com) {
	case DMA_BUF_IOCTL_SYNC:
		sync = data;
		if (sync->flags & ~DMA_BUF_SYNC_VALID_FLAGS_MASK)
			return (EINVAL);

		switch (sync->flags & DMA_BUF_SYNC_RW) {
		case DMA_BUF_SYNC_READ:
			dir = DMA_FROM_DEVICE;
			break;
		case DMA_BUF_SYNC_WRITE:
			dir = DMA_TO_DEVICE;
			break;
		case DMA_BUF_SYNC_RW:
			dir = DMA_BIDIRECTIONAL;
			break;
		default:
			return (EINVAL);
		}
		if (sync->flags & DMA_BUF_SYNC_END)
			rc = dma_buf_end_cpu_access(db, dir);
		else
			rc = dma_buf_begin_cpu_access(db, dir);
		return (-rc);

	case DMA_BUF_IOCTL_EXPORT_SYNC_FILE:
		return (dma_buf_export_sync_file(db, (void *)data));
	case DMA_BUF_IOCTL_IMPORT_SYNC_FILE:
		return (dma_buf_import_sync_file(db, (const void *)data));

	default:
		return (ENOTTY);
	}
	/* UNREACHED */
	return (0);
}


struct dma_buf_attachment *
dma_buf_dynamic_attach(struct dma_buf *db, struct device *dev,
    const struct dma_buf_attach_ops *iops, void *ipriv)
{
	struct dma_buf_attachment *dba;
	struct sg_table *sgt;
	int rc;

	MPASS(db != NULL);
	MPASS(dev != NULL);
	MPASS(iops == NULL || iops->move_notify != NULL);
	if (db == NULL || dev == NULL ||
	    (iops != NULL && iops->move_notify == NULL))
		return (ERR_PTR(-EINVAL));

	if ((dba = malloc(sizeof(*dba), M_DMABUF, M_NOWAIT|M_ZERO)) == NULL)
		return (ERR_PTR(-ENOMEM));
	
	dba->dev = dev;
	dba->dmabuf = db;
	if (iops != NULL)
		dba->peer2peer = iops->allow_peer2peer;
	dba->importer_ops = iops;
	dba->importer_priv = ipriv;

	if (db->ops->attach) {
		if ((rc = db->ops->attach(db, dba)) != 0) {
			free(dba, M_DMABUF);
			return (ERR_PTR(rc));
		}
	}
	dma_resv_lock(db->resv, NULL);
	list_add(&dba->node, &db->attachments);
	dma_resv_unlock(db->resv);

	if ((iops != NULL) != (db->ops->pin != NULL)) {
		if (dba->dmabuf->ops->pin != NULL) {
			dma_resv_lock(dba->dmabuf->resv, NULL);
			rc = dma_buf_pin(dba);
			if (rc != 0) {
				dma_resv_unlock(dba->dmabuf->resv);
				return (ERR_PTR(rc));
			}
		}
		sgt = db->ops->map_dma_buf(dba, DMA_BIDIRECTIONAL);
		if (sgt == NULL)
			sgt = ERR_PTR(-ENOMEM);
		if (IS_ERR(sgt) && dba->dmabuf->ops->pin != NULL)
			dma_buf_unpin(dba);
		if (dba->dmabuf->ops->pin != NULL)
			dma_resv_unlock(dba->dmabuf->resv);
		if (IS_ERR(sgt)) {
			dma_buf_detach(db, dba);
			return (ERR_CAST(sgt));
		}
		dba->sgt = sgt;
		dba->dir = DMA_BIDIRECTIONAL;
	}

	return (dba);
}

struct dma_buf_attachment *
dma_buf_attach(struct dma_buf *db, struct device *dev)
{
	return (dma_buf_dynamic_attach(db, dev, NULL, NULL));
}

void
dma_buf_detach(struct dma_buf *db, struct dma_buf_attachment *dba)
{
	MPASS(db != NULL);
	MPASS(dba != NULL);
	
	if (db == NULL || dba == NULL)
		return;

	if (dba->sgt != NULL) {
		if (dba->dmabuf->ops->pin != NULL)
			dma_resv_lock(dba->dmabuf->resv, NULL);
		db->ops->unmap_dma_buf(dba, dba->sgt, dba->dir);
		if (dba->dmabuf->ops->pin != NULL) {
			dma_buf_unpin(dba);
			dma_resv_unlock(dba->dmabuf->resv);
		}
	}

	dma_resv_lock(db->resv, NULL);
	list_del(&dba->node);
	dma_resv_unlock(db->resv);
	if (db->ops->detach)
		db->ops->detach(db, dba);
	free(dba, M_DMABUF);
}

int
dma_buf_pin(struct dma_buf_attachment *dba)
{
	dma_resv_assert_held(dba->dmabuf->resv);
	return (dba->dmabuf->ops->pin != NULL ? dba->dmabuf->ops->pin(dba) :0);
}

void
dma_buf_unpin(struct dma_buf_attachment *dba)
{
	dma_resv_assert_held(dba->dmabuf->resv);
	if (dba->dmabuf->ops->unpin != NULL)
		dba->dmabuf->ops->unpin(dba);
}

struct dma_buf *
dma_buf_get(int fd)
{
	struct file *fp;
	int rc;
	cap_rights_t rights;

	CAP_ALL(&rights);
	if ((rc = fget(curthread, fd, &rights, &fp)) != 0)
		return (ERR_PTR(-rc));

	if (!fp_is_db(fp)) {
		fdrop(fp, curthread);
		return (ERR_PTR(-EINVAL));
	}
	return (fp->f_data);
}

void
dma_buf_put(struct dma_buf *db)
{

	MPASS(db != NULL);
	MPASS(db->linux_file != NULL);

	fdrop(db->linux_file, curthread);
}

int
dma_buf_fd(struct dma_buf *db, int flags)
{
	int err, fd;

	if (db == NULL || db->linux_file == NULL)
		return (-EINVAL);

	flags &= O_CLOEXEC;
	err = finstall(curthread, db->linux_file, &fd, flags, NULL);
	if (err != 0)
		return (-err);

	/* drop extra reference */
	fdrop(db->linux_file, curthread);

	return (fd);
}

struct dma_buf *
dma_buf_export(const struct dma_buf_export_info *exp_info)
{
	const struct dma_buf_ops *ops = exp_info->ops;
	struct dma_buf *db;
	struct file *fp;
	struct dma_resv *ro;
	int size, err;

	MPASS(!(ops->cache_sgt_mapping &&
		(ops->pin != NULL || ops->unpin != NULL)));
	MPASS((ops->pin == NULL) == (ops->unpin == NULL));

	ro = exp_info->resv;
	size = (ro == NULL) ? sizeof(*db) + sizeof(*ro) : sizeof(*db) + 1;
	db = malloc(size, M_DMABUF, M_NOWAIT|M_ZERO);
	err = 0;
	if (db == NULL)
		return (ERR_PTR(-ENOENT));

	db->priv = exp_info->priv;
	db->ops = ops;
	db->size = exp_info->size;
	db->exp_name = exp_info->exp_name;
	db->owner = exp_info->owner;
	init_waitqueue_head(&db->poll);
	db->cb_excl.poll = db->cb_shared.poll = &db->poll;
	db->cb_excl.active = db->cb_shared.active = 0;

	if (ro == NULL) {
		ro = (struct dma_resv *)&db[1];
		dma_resv_init(ro);
	}
	db->resv = ro;
	if ((err = falloc_noinstall(curthread, &fp)) != 0)
		goto err;

	finit(fp, FFLAGS(exp_info->flags), DTYPE_DMABUF, db, &dma_buf_fileops);

	db->linux_file = fp;
	mutex_init(&db->lock);
	INIT_LIST_HEAD(&db->attachments);

	sx_xlock(&db_list.lock);
	list_add(&db->list_node, &db_list.head);
	sx_xunlock(&db_list.lock);

	return (db);
err:	
	free(db, M_DMABUF);
	return (ERR_PTR(-err));
}

struct sg_table *
dma_buf_map_attachment(struct dma_buf_attachment *dba, enum dma_data_direction dir)
{
	struct sg_table *sgt;
	int rc;

	MPASS(dba != NULL);
	MPASS(dba->dmabuf != NULL);
		
	if (dba == NULL || dba->dmabuf == NULL)
		return (ERR_PTR(-EINVAL));

	if (dba->importer_ops != NULL)
		dma_resv_assert_held(dba->dmabuf->resv);

	if (dba->sgt != NULL) {
		if (dba->dir != dir && dba->dir != DMA_BIDIRECTIONAL)
			return (ERR_PTR(-EBUSY));
		return (dba->sgt);
	}

	if (dba->dmabuf->ops->pin != NULL) {
		dma_resv_assert_held(dba->dmabuf->resv);
#ifndef CONFIG_DMABUF_MOVE_NOTIFY
		rc = dma_buf_pin(dba);
		if (rc != 0)
			return ERR_PTR(rc);
#endif
	}

	sgt = dba->dmabuf->ops->map_dma_buf(dba, dir);
	if (sgt == NULL)
		return (ERR_PTR(-ENOMEM));

#ifndef CONFIG_DMABUF_MOVE_NOTIFY
	if (IS_ERR(sgt) && dba->dmabuf->ops->pin != NULL)
		dma_buf_unpin(dba);
#endif

	if (!IS_ERR(sgt) && dba->dmabuf->ops->cache_sgt_mapping) {
		dba->sgt = sgt;
		dba->dir = dir;
	}

	return (sgt);
}

struct sg_table *
dma_buf_map_attachment_unlocked(struct dma_buf_attachment *dba,
    enum dma_data_direction dir)
{
	struct sg_table *sgt;

	if (dba == NULL || dba->dmabuf == NULL)
		return ERR_PTR(-EINVAL);

	dma_resv_lock(dba->dmabuf->resv, NULL);
	sgt = dma_buf_map_attachment(dba, dir);
	dma_resv_unlock(dba->dmabuf->resv);

	return (sgt);
}

void
dma_buf_unmap_attachment(struct dma_buf_attachment *dba,
			 struct sg_table *sg_table,
			 enum dma_data_direction dir)
{
	MPASS(dba != NULL);
	MPASS(dba->dmabuf != NULL);
	MPASS(sg_table != NULL);

	if (dba == NULL || dba->dmabuf == NULL || sg_table == NULL)
		return;

	if (dba->importer_ops != NULL)
		dma_resv_assert_held(dba->dmabuf->resv);
	if (dba->sgt == sg_table)
		return;
	if (dba->dmabuf->ops->pin != NULL)
		dma_resv_assert_held(dba->dmabuf->resv);

	dba->dmabuf->ops->unmap_dma_buf(dba, sg_table, dir);

#ifndef CONFIG_DMABUF_MOVE_NOTIFY
	if (dba->dmabuf->ops->pin != NULL)
		dma_buf_unpin(dba);
#endif
}

void
dma_buf_unmap_attachment_unlocked(struct dma_buf_attachment *dba,
    struct sg_table *sgt, enum dma_data_direction dir)
{
	if (dba == NULL || dba->dmabuf == NULL || sgt == NULL)
		return;

	dma_resv_lock(dba->dmabuf->resv, NULL);
	dma_buf_unmap_attachment(dba, sgt, dir);
	dma_resv_unlock(dba->dmabuf->resv);
}

void
dma_buf_move_notify(struct dma_buf *db)
{
	struct dma_buf_attachment *dba;

	dma_resv_assert_held(db->resv);

	list_for_each_entry(dba, &db->attachments, node)
		if (dba->importer_ops != NULL &&
		    dba->importer_ops->move_notify != NULL)
			dba->importer_ops->move_notify(dba);
}

int
dma_buf_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct iosys_map ptr;
	int ret = 0;

	iosys_map_clear(map);

	if (WARN_ON(!dmabuf))
		return -EINVAL;

	if (!dmabuf->ops->vmap)
		return -EINVAL;

	mutex_lock(&dmabuf->lock);
	if (dmabuf->vmapping_counter) {
		dmabuf->vmapping_counter++;
		BUG_ON(iosys_map_is_null(&dmabuf->vmap_ptr));
		*map = dmabuf->vmap_ptr;
		goto out_unlock;
	}

	BUG_ON(iosys_map_is_set(&dmabuf->vmap_ptr));

	ret = dmabuf->ops->vmap(dmabuf, &ptr);
	if (WARN_ON_ONCE(ret))
		goto out_unlock;

	dmabuf->vmap_ptr = ptr;
	dmabuf->vmapping_counter = 1;

	*map = dmabuf->vmap_ptr;

out_unlock:
	mutex_unlock(&dmabuf->lock);
	return ret;
}

void dma_buf_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	if (WARN_ON(!dmabuf))
		return;

	BUG_ON(iosys_map_is_null(&dmabuf->vmap_ptr));
	BUG_ON(dmabuf->vmapping_counter == 0);
	BUG_ON(!iosys_map_is_equal(&dmabuf->vmap_ptr, map));

	mutex_lock(&dmabuf->lock);
	if (--dmabuf->vmapping_counter == 0) {
		if (dmabuf->ops->vunmap)
			dmabuf->ops->vunmap(dmabuf, map);
		iosys_map_clear(&dmabuf->vmap_ptr);
	}
	mutex_unlock(&dmabuf->lock);
}

static void
dma_buf_init(void *arg __unused)
{
	sx_init(&db_list.lock, "db_list_lock");
	INIT_LIST_HEAD(&db_list.head);
}

static void
dma_buf_uninit(void *arg __unused)
{
	sx_destroy(&db_list.lock);
}

SYSINIT(dma_buf, SI_SUB_DRIVERS, SI_ORDER_SECOND, dma_buf_init, NULL);
SYSUNINIT(dma_buf, SI_SUB_DRIVERS, SI_ORDER_SECOND, dma_buf_uninit, NULL);
