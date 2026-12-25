/**
 * \file drm_os_freebsd.h
 * OS abstraction macros.
 */

#ifndef _DRM_OS_FREEBSD_H_
#define	_DRM_OS_FREEBSD_H_

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/malloc.h>

#include <linux/types.h>

#define DRM_DEV_MODE	(S_IRUSR|S_IWUSR|S_IRGRP|S_IWGRP)
#define DRM_DEV_UID	UID_ROOT
#define DRM_DEV_GID	GID_VIDEO

/* XXXKIB what is the right code for the FreeBSD ? */
/* kib@ used ENXIO here -- dumbbell@ */
#define	EREMOTEIO	EIO

#define	KTR_DRM		KTR_DEV

struct drm_minor;
struct device;

MALLOC_DECLARE(DRM_MEM_DRIVER);

int drm_dev_alias(struct device *dev, struct drm_minor *minor, const char *minor_str);
void drm_dev_alias_free(struct drm_minor *minor);
void cancel_reset_debug_log(void);

struct drm_device;
int register_fictitious_range(struct drm_device *ddev, vm_paddr_t start, vm_paddr_t end);
void unregister_fictitious_range(struct drm_device *ddev, vm_paddr_t start, vm_paddr_t end);
void set_fake_pages(struct drm_device *ddev, unsigned long smem_start, bool enable);

#endif /* _DRM_OS_FREEBSD_H_ */
