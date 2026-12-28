/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Olivier Cochard <olivier@FreeBSD.org>
 */

/*
 * Glue for the FreeBSD AMD ISP 4.1 camera driver (amdisp.ko): register
 * access, GPU buffers, SMU messages and interrupts.  In Linux the camera
 * driver gets these through child devices that FreeBSD's LinuxKPI does not
 * create.
 */

#include "amdgpu.h"
#include "amdgpu_isp.h"
#include "ivsrcid/isp/irqsrcs_isp_4_1.h"
#include "soc15_ih_clientid.h"
/* smu_cmn.h exposes its helpers only to the SMU layers. */
#define	SWSMU_CODE_LAYER_L2
#include "amdgpu_smu.h"
#include "smu_cmn.h"

#include <sys/types.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/sx.h>

#include "amdgpu_isp_freebsd.h"

MODULE_VERSION(amdgpu_isp, AMDGPU_ISP_FBSD_VERSION);

static struct amdgpu_device *isp_adev;

/* isp_client_sx: registration and stop; isp_intr_mtx: the interrupt hook. */
static struct sx isp_client_sx;
SX_SYSINIT(amdgpu_isp_client, &isp_client_sx, "amdgpu isp client");
static struct mtx isp_intr_mtx;
MTX_SYSINIT(amdgpu_isp_intr, &isp_intr_mtx, "amdgpu isp intr", MTX_DEF);
static void (*isp_intr_fn)(void *);
static void (*isp_stop_fn)(void *);
static void *isp_client_arg;

int
amdgpu_isp_fbsd_present(void)
{
	return (isp_adev != NULL ? 0 : ENXIO);
}

uint32_t
amdgpu_isp_fbsd_rd(uint32_t off)
{
	struct amdgpu_device *adev = isp_adev;

	return (RREG32(off >> 2));
}

void
amdgpu_isp_fbsd_wr(uint32_t off, uint32_t val)
{
	struct amdgpu_device *adev = isp_adev;

	WREG32(off >> 2, val);
}

int
amdgpu_isp_fbsd_alloc(size_t size, void **handle, uint64_t *gpu, void **cpu)
{
	int r;

	if (isp_adev == NULL)
		return (ENXIO);
	r = amdgpu_bo_create_kernel(isp_adev, size, PAGE_SIZE,
	    AMDGPU_GEM_DOMAIN_GTT, (struct amdgpu_bo **)handle, gpu, cpu);
	return (-r);
}

void
amdgpu_isp_fbsd_free(void **handle, uint64_t *gpu, void **cpu)
{
	amdgpu_bo_free_kernel((struct amdgpu_bo **)handle, gpu, cpu);
}

int
amdgpu_isp_fbsd_smu(int req, uint32_t arg)
{
	static const enum smu_message_type msg[] = {
		[AMDGPU_ISP_FBSD_POWER_UP] = SMU_MSG_PowerUpIspByTile,
		[AMDGPU_ISP_FBSD_POWER_DOWN] = SMU_MSG_PowerDownIspByTile,
		[AMDGPU_ISP_FBSD_XCLK] = SMU_MSG_SetHardMinIspxclkByFreq,
		[AMDGPU_ISP_FBSD_ICLK] = SMU_MSG_SetHardMinIspiclkByFreq,
	};

	if (isp_adev == NULL)
		return (ENXIO);
	if (req < 0 || req >= nitems(msg))
		return (EINVAL);
	return (-smu_cmn_send_smc_msg_with_param(isp_adev->powerplay.pp_handle,
	    msg[req], arg, NULL));
}

void
amdgpu_isp_fbsd_register(void (*intr)(void *), void (*stop)(void *),
    void *arg)
{
	sx_xlock(&isp_client_sx);
	mtx_lock(&isp_intr_mtx);
	isp_intr_fn = intr;
	isp_stop_fn = stop;
	isp_client_arg = arg;
	mtx_unlock(&isp_intr_mtx);
	sx_xunlock(&isp_client_sx);
}

void
amdgpu_isp_fbsd_unregister(void)
{
	amdgpu_isp_fbsd_register(NULL, NULL, NULL);
}

static int
isp_irq_set(struct amdgpu_device *adev, struct amdgpu_irq_src *src,
    unsigned type, enum amdgpu_interrupt_state state)
{
	return (0);	/* the camera driver enables its interrupts itself */
}

static int
isp_irq_process(struct amdgpu_device *adev, struct amdgpu_irq_src *src,
    struct amdgpu_iv_entry *entry)
{
	mtx_lock(&isp_intr_mtx);
	if (isp_intr_fn != NULL)
		isp_intr_fn(isp_client_arg);
	mtx_unlock(&isp_intr_mtx);
	return (1);
}

static const struct amdgpu_irq_src_funcs isp_irq_funcs = {
	.set = isp_irq_set,
	.process = isp_irq_process,
};

static struct amdgpu_irq_src isp_irq_src = {
	.funcs = &isp_irq_funcs,
};

void
amdgpu_isp_freebsd_attach(struct amdgpu_device *adev)
{
	static const unsigned int srcid[] = {
		ISP_4_1__SRCID__ISP_RINGBUFFER_WPT9,
		ISP_4_1__SRCID__ISP_RINGBUFFER_WPT10,
		ISP_4_1__SRCID__ISP_RINGBUFFER_WPT11,
		ISP_4_1__SRCID__ISP_RINGBUFFER_WPT12,
		ISP_4_1__SRCID__ISP_RINGBUFFER_WPT13,
		ISP_4_1__SRCID__ISP_RINGBUFFER_WPT14,
		ISP_4_1__SRCID__ISP_RINGBUFFER_WPT15,
		ISP_4_1__SRCID__ISP_RINGBUFFER_WPT16,
	};
	int i, r;

	/* amdisp drives the 4.1.1 register layout only. */
	if (amdgpu_ip_version(adev, ISP_HWIP, 0) != IP_VERSION(4, 1, 1))
		return;
	isp_adev = adev;
	for (i = 0; i < nitems(srcid); i++) {
		r = amdgpu_irq_add_id(adev, SOC15_IH_CLIENTID_ISP, srcid[i],
		    &isp_irq_src);
		if (r != 0)
			DRM_ERROR("ISP: interrupt source %u: error %d\n",
			    srcid[i], r);
	}
}

void
amdgpu_isp_freebsd_detach(struct amdgpu_device *adev)
{
	sx_xlock(&isp_client_sx);
	if (isp_stop_fn != NULL)
		isp_stop_fn(isp_client_arg);
	isp_adev = NULL;
	sx_xunlock(&isp_client_sx);
}
