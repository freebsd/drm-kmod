/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Olivier Cochard <olivier@FreeBSD.org>
 */

/*
 * amdisp: video(4) driver for the camera behind the AMD ISP 4.1 (Strix
 * Halo), on top of the services amdgpu exports (amdgpu_isp_freebsd.h).
 * The ISP firmware drives the sensor; this driver boots the firmware,
 * sends it the stream set-up and copies each finished frame into a
 * video(4) buffer.  The register and command sequences were measured on
 * Linux, not taken from its code.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/gpio.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/sx.h>
#include <sys/time.h>
#include <contrib/dev/acpica/include/acpi.h>
#include <dev/acpica/acpivar.h>
#include <dev/video/video.h>

#include "amdgpu_isp_freebsd.h"
#include "gpio_if.h"
#include "video_if.h"

#define	ISP_RD(off)		amdgpu_isp_fbsd_rd(off)
#define	ISP_WR(off, v)		amdgpu_isp_fbsd_wr((off), (v))
#define	LO32(x)			((uint32_t)(x))
#define	HI32(x)			((uint32_t)((uint64_t)(x) >> 32))
#define	MSLEEP(ms)		pause_sbt("amdisp", mstosbt(ms), 0, 0)

#define	ISP_TILES		0x60000
#define	ISP_CCPU_RUN		0x62000	/* bit 0: processor held in reset */
#define	ISP_INT_ENABLE		0x62010
#define	ISP_INT_STATUS		0x62014
#define	ISP_INT_ACK		0x62018
#define	ISP_CCPU_CTRL		0x62054	/* bit 18: processor halted */
#define	ISP_BOOT_STATUS		0x62058
#define	ISP_BOOT_READY		0x2402
#define	ISP_LOG_RING		0x62148

/*
 * Ring registers: base address (low, high), size, then the read (+0xc) and
 * write (+0x10) pointers.  The rings share one 16 MB buffer, slot n at
 * n * ISP_RING_SLOT.
 */
#define	ISP_RING_BUF		(16 * 1024 * 1024)
#define	ISP_RING_SLOT		0xaaa80	/* 16 MB / 24, 64-byte aligned */
#define	ISP_RING_SIZE		0xa00
#define	ISP_CMD_RING		0x62170	/* slot 0 */
#define	ISP_CMD_SLOT		0
#define	ISP_RESP_RING		0x62210	/* slot 8 */
#define	ISP_RESP_SLOT		8
#define	ISP_RPTR(ring)		((ring) + 0xc)
#define	ISP_WPTR(ring)		((ring) + 0x10)

#define	ISP_LOG_SIZE		0x200000
#define	ISP_POOL_SIZE		(100 * 1024 * 1024)
#define	ISP_ENTRY_SIZE		64	/* command and response entries */

#define	ISP_CMD_SET_STREAM_CONFIG 0x02010001
#define	ISP_CMD_SET_OUT_CHAN_PROP 0x02010003
#define	ISP_CMD_ENABLE_OUT_CHAN	0x02010005
#define	ISP_CMD_START_STREAM	0x02010007
#define	ISP_CMD_STOP_STREAM	0x02010008
#define	ISP_CMD_SEND_BUFFER	0x02040001
#define	ISP_BUF_TYPE_POOL	0xf
#define	ISP_BUF_TYPE_META	0xa
#define	ISP_BUF_TYPE_FRAME	0x8
#define	ISP_RESP_CMD_DONE	0x00010001
#define	ISP_RESP_FRAME_DONE	0x00030001
#define	ISP_CMD_TIMEOUT		2000	/* ms */

/* Meta info: one per frame, it tells which frame buffer is done. */
#define	ISP_NMETA		8
#define	ISP_META_SIZE		0x8000
#define	ISP_META_ENABLED	(0x10 / 4)	/* preview channel */
#define	ISP_META_STATUS		(0x14 / 4)
#define	ISP_META_STATUS_DONE	3
#define	ISP_META_Y_LO		(0x50 / 4)
#define	ISP_META_Y_HI		(0x54 / 4)

#define	ISP_NFRAME		8
#define	ISP_FRAME_ALLOC		(2888 * 1808 * 2)	/* largest size, YUYV */
/* Firmware image formats (SET_OUT_CHAN_PROP word 1). */
#define	ISP_FW_FMT_NV12		1
#define	ISP_FW_FMT_YUYV		7

#define	ISP_FOURCC_NV12		0x3231564e	/* 'NV12' */
#define	ISP_FOURCC_YUYV		0x56595559	/* 'YUYV' */

/*
 * AMD GPIO 85 enables the camera module (Linux amdgpu's "enable_isp"
 * lookup, not described in ACPI).  Linux raises it at each stream start and
 * drops it at each stop; left high between streams, the next
 * SET_STREAM_CONFIG gets no answer.
 */
#define	ISP_GPIO_HID		"AMDI0030"
#define	ISP_ENABLE_GPIO		85
#define	ISP_SENSOR_HID		"OMNI5C10"	/* OmniVision OV05C module */

/*
 * Frame sizes the Linux driver offers, each at 30 fps in NV12 and YUYV.
 * The firmware takes any of them in SET_OUT_CHAN_PROP.
 */
static const struct {
	uint32_t	w, h;
} amdisp_sizes[] = {
	{ 640, 360 }, { 640, 480 }, { 1280, 720 }, { 1280, 960 },
	{ 1920, 1080 }, { 1920, 1440 }, { 2560, 1440 }, { 2880, 1620 },
	{ 2880, 1624 }, { 2888, 1808 },
};
#define	AMDISP_DEFAULT_SIZE	4	/* 1920x1080 */

/* Ring base registers and their slots: commands 0-3, responses 8-11. */
static const struct {
	uint32_t	reg;
	uint32_t	slot;
} amdisp_rings[] = {
	{ 0x62170, 0 }, { 0x62184, 1 }, { 0x62198, 2 }, { 0x621ac, 3 },
	{ 0x62210, 8 }, { 0x62224, 9 }, { 0x62238, 10 }, { 0x6224c, 11 },
};

struct amdisp_buf {
	void		*bo;
	uint64_t	gpu;
	void		*cpu;
};

/*
 * sc_lock serializes stream start and stop, format changes, suspend and
 * amdgpu's stop request.  While streaming, only the service thread
 * touches the rings; stopping waits for it to exit first.  sc_mtx protects
 * sc_pending and sc_thread; sc_streaming changes with both locks held.
 */
struct amdisp_softc {
	device_t		sc_dev;
	struct video_device	*sc_vd;
	struct sx		sc_lock;
	struct mtx		sc_mtx;
	struct proc		*sc_thread;
	bool			sc_streaming;
	bool			sc_pending;	/* interrupt since last read */
	bool			sc_gpio_on;
	bool			sc_powered;
	bool			sc_resume;	/* streaming at suspend */
	bool			sc_stopping;	/* no more re-queues */
	struct amdisp_buf	sc_ring, sc_log, sc_pool;
	struct amdisp_buf	sc_meta[ISP_NMETA];
	struct amdisp_buf	sc_frame[ISP_NFRAME];
	uint32_t		sc_cmd_seq;
	uint32_t		sc_video_seq;
	uint32_t		sc_width, sc_height;
	bool			sc_yuyv;
};

static int
amdisp_y_size(struct amdisp_softc *sc)
{
	return (sc->sc_width * sc->sc_height);
}

static int
amdisp_image_size(struct amdisp_softc *sc)
{
	return (sc->sc_yuyv ? amdisp_y_size(sc) * 2 :
	    amdisp_y_size(sc) * 3 / 2);
}

static int
amdisp_alloc(struct amdisp_buf *b, size_t size)
{
	int error;

	if (b->bo == NULL) {
		error = amdgpu_isp_fbsd_alloc(size, &b->bo, &b->gpu, &b->cpu);
		if (error != 0)
			return (error);
	}
	memset(b->cpu, 0, size);
	return (0);
}

static void
amdisp_free(struct amdisp_buf *b)
{
	if (b->bo != NULL)
		amdgpu_isp_fbsd_free(&b->bo, &b->gpu, &b->cpu);
}

static void
amdisp_free_all(struct amdisp_softc *sc)
{
	amdisp_free(&sc->sc_ring);
	amdisp_free(&sc->sc_log);
	amdisp_free(&sc->sc_pool);
	for (int i = 0; i < ISP_NMETA; i++)
		amdisp_free(&sc->sc_meta[i]);
	for (int i = 0; i < ISP_NFRAME; i++)
		amdisp_free(&sc->sc_frame[i]);
}

static void
amdisp_smu(int req, uint32_t arg)
{
	int error;

	error = amdgpu_isp_fbsd_smu(req, arg);
	if (error != 0)
		printf("amdisp: SMU request %d failed: %d\n", req, error);
}

static void
amdisp_ring_set(uint32_t reg, uint64_t gpu, uint32_t size)
{
	ISP_WR(ISP_RPTR(reg), 0);
	ISP_WR(ISP_WPTR(reg), 0);
	ISP_WR(reg, LO32(gpu));
	ISP_WR(reg + 0x4, HI32(gpu));
	ISP_WR(reg + 0x8, size);
}

/* A ring pointer read back from the ISP must point at a whole entry. */
static bool
amdisp_ring_ptr_ok(uint32_t ptr)
{
	return (ptr < ISP_RING_SIZE && ptr % ISP_ENTRY_SIZE == 0);
}

static uint32_t
amdisp_entry_sum(const uint32_t *e)
{
	uint32_t sum;

	sum = 0;
	for (int i = 0; i < 15; i++)
		sum += e[i];
	return (sum);
}

/*
 * A command or response entry is 16 32-bit words: sequence number,
 * identifier, 12 payload words, a zero word and a checksum, the 32-bit sum
 * of the first 15 words.
 */
static int
amdisp_send_cmd(struct amdisp_softc *sc, uint32_t id, const uint32_t *payload,
    int nwords)
{
	uint32_t e[ISP_ENTRY_SIZE / 4], rptr, wptr;
	uint8_t *ring;
	int i;

	if (nwords > 12)
		return (EINVAL);
	memset(e, 0, sizeof(e));
	e[0] = ++sc->sc_cmd_seq;
	e[1] = id;
	for (i = 0; i < nwords; i++)
		e[2 + i] = payload[i];
	e[15] = amdisp_entry_sum(e);

	rptr = ISP_RD(ISP_RPTR(ISP_CMD_RING));
	wptr = ISP_RD(ISP_WPTR(ISP_CMD_RING));
	if (!amdisp_ring_ptr_ok(rptr) || !amdisp_ring_ptr_ok(wptr))
		return (EIO);
	if ((wptr + ISP_ENTRY_SIZE) % ISP_RING_SIZE == rptr)
		return (ENOSPC);
	ring = (uint8_t *)sc->sc_ring.cpu + ISP_CMD_SLOT * ISP_RING_SLOT;
	memcpy(ring + wptr, e, sizeof(e));
	wmb();
	ISP_WR(ISP_WPTR(ISP_CMD_RING), (wptr + ISP_ENTRY_SIZE) % ISP_RING_SIZE);
	return (0);
}

static int amdisp_cmd_wait(struct amdisp_softc *, uint32_t, const uint32_t *,
    int);

/* Hand the firmware an empty meta info or frame buffer. */
static int
amdisp_queue_buf(struct amdisp_softc *sc, uint32_t type, uint64_t gpu,
    bool wait)
{
	uint32_t p[9];
	uint64_t uv;
	int n;

	memset(p, 0, sizeof(p));
	p[0] = type;
	p[2] = 4;
	p[3] = LO32(gpu);
	p[4] = HI32(gpu);
	n = 9;
	if (type == ISP_BUF_TYPE_META) {
		p[5] = ISP_META_SIZE;
		n = 6;
	} else if (sc->sc_yuyv) {
		p[5] = amdisp_y_size(sc) * 2;
	} else {
		uv = gpu + amdisp_y_size(sc);
		p[5] = amdisp_y_size(sc);
		p[6] = LO32(uv);
		p[7] = HI32(uv);
		p[8] = amdisp_y_size(sc) / 2;
	}
	if (wait)
		return (amdisp_cmd_wait(sc, ISP_CMD_SEND_BUFFER, p, n));
	return (amdisp_send_cmd(sc, ISP_CMD_SEND_BUFFER, p, n));
}

/*
 * A finished frame: the meta info gives the frame buffer.  Copy a good
 * frame into a video(4) buffer, then give both buffers back.
 */
static void
amdisp_frame_done(struct amdisp_softc *sc, uint64_t meta_gpu)
{
	struct video_buf *vb;
	uint32_t *m;
	uint64_t y;
	int i, j;

	if (sc->sc_stopping)
		return;
	for (i = 0; i < ISP_NMETA; i++)
		if (sc->sc_meta[i].bo != NULL && sc->sc_meta[i].gpu == meta_gpu)
			break;
	if (i == ISP_NMETA)
		return;
	m = sc->sc_meta[i].cpu;
	y = (uint64_t)m[ISP_META_Y_HI] << 32 | m[ISP_META_Y_LO];
	for (j = 0; j < ISP_NFRAME; j++)
		if (m[ISP_META_ENABLED] != 0 && sc->sc_frame[j].bo != NULL &&
		    sc->sc_frame[j].gpu == y)
			break;
	if (j < ISP_NFRAME && m[ISP_META_STATUS] == ISP_META_STATUS_DONE &&
	    (vb = video_buf_acquire(sc->sc_vd)) != NULL) {
		if (video_buf_write(vb, 0, sc->sc_frame[j].cpu,
		    amdisp_image_size(sc)) != 0)
			video_buf_error(vb);
		else
			video_buf_done(vb, amdisp_image_size(sc),
			    sc->sc_video_seq++);
	}
	/*
	 * Meta info also comes back without a frame (no frame buffer queued):
	 * clear the preview flag so its old frame address is never matched.
	 */
	m[ISP_META_ENABLED] = 0;
	amdisp_queue_buf(sc, ISP_BUF_TYPE_META, sc->sc_meta[i].gpu, false);
	if (j < ISP_NFRAME)
		amdisp_queue_buf(sc, ISP_BUF_TYPE_FRAME, sc->sc_frame[j].gpu,
		    false);
}

/*
 * Read the responses in the ring.  Returns true when one of them is the
 * "command done" of command seq (0: none awaited).
 */
static bool
amdisp_read_resp(struct amdisp_softc *sc, uint32_t seq)
{
	uint32_t e[ISP_ENTRY_SIZE / 4], rptr, wptr, st;
	uint8_t *ring;
	bool done;

	done = false;
	ring = (uint8_t *)sc->sc_ring.cpu + ISP_RESP_SLOT * ISP_RING_SLOT;
	st = ISP_RD(ISP_INT_STATUS);
	if (st != 0)
		ISP_WR(ISP_INT_ACK, st);
	rptr = ISP_RD(ISP_RPTR(ISP_RESP_RING));
	wptr = ISP_RD(ISP_WPTR(ISP_RESP_RING));
	if (!amdisp_ring_ptr_ok(rptr) || !amdisp_ring_ptr_ok(wptr))
		return (false);
	while (rptr != wptr) {
		rmb();
		memcpy(e, ring + rptr, sizeof(e));
		rptr = (rptr + ISP_ENTRY_SIZE) % ISP_RING_SIZE;
		ISP_WR(ISP_RPTR(ISP_RESP_RING), rptr);
		if (e[15] != amdisp_entry_sum(e))
			continue;
		if (e[1] == ISP_RESP_FRAME_DONE)
			amdisp_frame_done(sc, (uint64_t)e[3] << 32 | e[2]);
		else if (e[1] == ISP_RESP_CMD_DONE && seq != 0 && e[2] == seq)
			done = true;
	}
	return (done);
}

/* Send a command and wait for its "command done". */
static int
amdisp_cmd_wait(struct amdisp_softc *sc, uint32_t id, const uint32_t *p,
    int n)
{
	uint32_t seq;
	int error, t;

	if ((error = amdisp_send_cmd(sc, id, p, n)) != 0)
		return (error);
	/* Frames finishing meanwhile re-queue buffers: wait for this seq. */
	seq = sc->sc_cmd_seq;
	for (t = 0; t < ISP_CMD_TIMEOUT; t++) {
		if (amdisp_read_resp(sc, seq))
			return (0);
		MSLEEP(1);
	}
	device_printf(sc->sc_dev, "command 0x%08x: no answer after %d ms\n",
	    id, ISP_CMD_TIMEOUT);
	return (ETIMEDOUT);
}

/* Power up the ISP and boot its firmware. */
static int
amdisp_boot(struct amdisp_softc *sc)
{
	uint32_t v;
	int error, i;

	if ((error = amdisp_alloc(&sc->sc_ring, ISP_RING_BUF)) != 0 ||
	    (error = amdisp_alloc(&sc->sc_log, ISP_LOG_SIZE)) != 0)
		return (error);

	sc->sc_powered = true;
	amdisp_smu(AMDGPU_ISP_FBSD_POWER_UP, 0x7ff);
	amdisp_smu(AMDGPU_ISP_FBSD_XCLK, 0x314);
	amdisp_smu(AMDGPU_ISP_FBSD_ICLK, 0x314);

	ISP_WR(ISP_TILES, 0x7ff);
	ISP_WR(ISP_CCPU_CTRL, ISP_RD(ISP_CCPU_CTRL) | 0x40000);
	ISP_WR(ISP_CCPU_RUN, ISP_RD(ISP_CCPU_RUN) | 0x1);
	for (i = 0; i < nitems(amdisp_rings); i++)
		amdisp_ring_set(amdisp_rings[i].reg,
		    sc->sc_ring.gpu + amdisp_rings[i].slot * ISP_RING_SLOT,
		    ISP_RING_SIZE);
	amdisp_ring_set(ISP_LOG_RING, sc->sc_log.gpu, ISP_LOG_SIZE);

	ISP_WR(ISP_BOOT_STATUS, 0);
	ISP_WR(ISP_CCPU_RUN, ISP_RD(ISP_CCPU_RUN) & ~0x1);
	ISP_WR(ISP_CCPU_CTRL, ISP_RD(ISP_CCPU_CTRL) & ~0x40000);

	for (i = 0; i < 1000; i++) {
		if ((v = ISP_RD(ISP_BOOT_STATUS)) == ISP_BOOT_READY)
			break;
		MSLEEP(1);
	}
	if (v != ISP_BOOT_READY) {
		device_printf(sc->sc_dev,
		    "firmware did not boot (status 0x%x)\n", v);
		return (ETIMEDOUT);
	}
	ISP_WR(ISP_INT_ENABLE, 0x410000);
	sc->sc_cmd_seq = 0;
	return (0);
}

static void
amdisp_power_off(struct amdisp_softc *sc)
{
	if (sc->sc_powered) {
		ISP_WR(ISP_INT_ENABLE, 0);
		ISP_WR(ISP_CCPU_CTRL, ISP_RD(ISP_CCPU_CTRL) | 0x40000);
		ISP_WR(ISP_CCPU_RUN, ISP_RD(ISP_CCPU_RUN) | 0x1);
		ISP_WR(ISP_CCPU_RUN, 0);
		ISP_WR(ISP_TILES, 0);
		amdisp_smu(AMDGPU_ISP_FBSD_POWER_DOWN, 0x7ff);
		sc->sc_powered = false;
	}
	amdisp_free_all(sc);
}

/*
 * Stream set-up as on Linux: the firmware memory pool, the stream
 * configuration, the preview channel format, eight meta info buffers, half
 * the frame buffers, start, then the other half.
 */
static int
amdisp_stream_setup(struct amdisp_softc *sc)
{
	uint32_t cfg[5] = { 1, 0, 0x5f91, 1, 0 };
	uint32_t prop[7] = { 0, ISP_FW_FMT_NV12, sc->sc_width,
	    sc->sc_height, sc->sc_width, sc->sc_width, 0 };
	uint32_t en[2] = { 0, 1 };
	uint32_t pool[6] = { ISP_BUF_TYPE_POOL, 0, 4, 0, 0, ISP_POOL_SIZE };
	int error, i;

	if (sc->sc_yuyv) {
		prop[1] = ISP_FW_FMT_YUYV;
		prop[4] = sc->sc_width * 2;	/* luma pitch */
		prop[5] = 0;			/* no chroma plane */
	}
	/* drm-kmod returns it with stale data in 82% of its pages: clear it. */
	if ((error = amdisp_alloc(&sc->sc_pool, ISP_POOL_SIZE)) != 0)
		return (error);
	pool[3] = LO32(sc->sc_pool.gpu);
	pool[4] = HI32(sc->sc_pool.gpu);
	if ((error = amdisp_cmd_wait(sc, ISP_CMD_SEND_BUFFER, pool,
	    nitems(pool))) != 0 ||
	    (error = amdisp_cmd_wait(sc, ISP_CMD_SET_STREAM_CONFIG, cfg,
	    nitems(cfg))) != 0 ||
	    (error = amdisp_cmd_wait(sc, ISP_CMD_SET_OUT_CHAN_PROP, prop,
	    nitems(prop))) != 0 ||
	    (error = amdisp_cmd_wait(sc, ISP_CMD_ENABLE_OUT_CHAN, en,
	    nitems(en))) != 0)
		return (error);

	for (i = 0; i < ISP_NMETA; i++) {
		if ((error = amdisp_alloc(&sc->sc_meta[i], ISP_META_SIZE)) != 0)
			return (error);
		if ((error = amdisp_queue_buf(sc, ISP_BUF_TYPE_META,
		    sc->sc_meta[i].gpu, true)) != 0)
			return (error);
	}
	for (i = 0; i < ISP_NFRAME; i++) {
		if ((error = amdisp_alloc(&sc->sc_frame[i],
		    ISP_FRAME_ALLOC)) != 0)
			return (error);
		if (i < ISP_NFRAME / 2 && (error = amdisp_queue_buf(sc,
		    ISP_BUF_TYPE_FRAME, sc->sc_frame[i].gpu, true)) != 0)
			return (error);
	}
	if ((error = amdisp_cmd_wait(sc, ISP_CMD_START_STREAM, NULL, 0)) != 0)
		return (error);
	for (i = ISP_NFRAME / 2; i < ISP_NFRAME; i++)
		amdisp_queue_buf(sc, ISP_BUF_TYPE_FRAME, sc->sc_frame[i].gpu,
		    false);
	return (0);
}

static ACPI_STATUS
amdisp_find_handle(ACPI_HANDLE handle, UINT32 level, void *ctx, void **ret)
{
	*(ACPI_HANDLE *)ctx = handle;
	return (AE_CTRL_TERMINATE);
}

static ACPI_HANDLE
amdisp_acpi_find(char *hid)
{
	ACPI_HANDLE handle;

	handle = NULL;
	AcpiGetDevices(hid, amdisp_find_handle, &handle, NULL);
	return (handle);
}

static void
amdisp_enable_gpio(struct amdisp_softc *sc, bool on)
{
	ACPI_HANDLE handle;
	device_t gpio;
	int error;

	handle = amdisp_acpi_find(ISP_GPIO_HID);
	gpio = handle != NULL ? acpi_get_device(handle) : NULL;
	if (gpio == NULL || !device_is_attached(gpio)) {
		device_printf(sc->sc_dev, "no %s GPIO controller\n",
		    ISP_GPIO_HID);
		return;
	}
	if ((error = GPIO_PIN_SETFLAGS(gpio, ISP_ENABLE_GPIO,
	    GPIO_PIN_OUTPUT)) != 0 ||
	    (error = GPIO_PIN_SET(gpio, ISP_ENABLE_GPIO,
	    on ? GPIO_PIN_HIGH : GPIO_PIN_LOW)) != 0) {
		device_printf(sc->sc_dev, "GPIO %d: error %d\n",
		    ISP_ENABLE_GPIO, error);
		return;
	}
	sc->sc_gpio_on = on;
}

/* amdgpu calls this from its interrupt handler: wake the service thread. */
static void
amdisp_intr(void *arg)
{
	struct amdisp_softc *sc = arg;

	mtx_lock(&sc->sc_mtx);
	sc->sc_pending = true;
	wakeup(&sc->sc_pending);
	mtx_unlock(&sc->sc_mtx);
}

static void
amdisp_thread(void *arg)
{
	struct amdisp_softc *sc = arg;

	mtx_lock(&sc->sc_mtx);
	while (sc->sc_streaming) {
		/* The timeout is only a safety net for a lost interrupt. */
		if (!sc->sc_pending)
			msleep(&sc->sc_pending, &sc->sc_mtx, 0, "amdisp",
			    hz / 10);
		sc->sc_pending = false;
		mtx_unlock(&sc->sc_mtx);
		amdisp_read_resp(sc, 0);
		mtx_lock(&sc->sc_mtx);
	}
	sc->sc_thread = NULL;
	wakeup(&sc->sc_thread);
	mtx_unlock(&sc->sc_mtx);
	kproc_exit(0);
}

/* Stop the stream and power the ISP down; sc_lock held. */
static void
amdisp_halt(struct amdisp_softc *sc)
{
	uint32_t dis[2] = { 0, 0 };

	sx_assert(&sc->sc_lock, SA_XLOCKED);
	if (sc->sc_streaming) {
		mtx_lock(&sc->sc_mtx);
		sc->sc_streaming = false;
		wakeup(&sc->sc_pending);
		while (sc->sc_thread != NULL)
			msleep(&sc->sc_thread, &sc->sc_mtx, 0, "amdisphl", 0);
		mtx_unlock(&sc->sc_mtx);
		sc->sc_stopping = true;
		amdisp_cmd_wait(sc, ISP_CMD_ENABLE_OUT_CHAN, dis, nitems(dis));
		amdisp_cmd_wait(sc, ISP_CMD_STOP_STREAM, NULL, 0);
		sc->sc_stopping = false;
	}
	amdisp_power_off(sc);
	if (sc->sc_gpio_on)
		amdisp_enable_gpio(sc, false);
}

/* amdgpu shuts the ISP block down. */
static void
amdisp_amdgpu_stop(void *arg)
{
	struct amdisp_softc *sc = arg;

	sx_xlock(&sc->sc_lock);
	amdisp_halt(sc);
	sx_xunlock(&sc->sc_lock);
}

/* Power up, boot the firmware, set up the stream; sc_lock held. */
static int
amdisp_start(struct amdisp_softc *sc)
{
	int error, try;

	sx_assert(&sc->sc_lock, SA_XLOCKED);
	if (amdgpu_isp_fbsd_present() != 0)
		return (ENXIO);
	if (sc->sc_streaming)
		return (EBUSY);
	/*
	 * The first command after a firmware boot sometimes gets no answer
	 * (the memory pool or SET_STREAM_CONFIG, about one start in
	 * sixty); a full power cycle and a second try works.
	 */
	for (try = 0; try < 2; try++) {
		amdisp_enable_gpio(sc, false);
		MSLEEP(25);	/* Linux: at least 20 ms between off and on */
		amdisp_enable_gpio(sc, true);
		MSLEEP(10);	/* as tested; not measured */
		if ((error = amdisp_boot(sc)) == 0 &&
		    (error = amdisp_stream_setup(sc)) == 0)
			break;
		amdisp_halt(sc);
		if (error != ETIMEDOUT)
			return (error);
	}
	if (error != 0)
		return (error);
	mtx_lock(&sc->sc_mtx);
	sc->sc_streaming = true;
	mtx_unlock(&sc->sc_mtx);
	error = kproc_create(amdisp_thread, sc, &sc->sc_thread, 0, 0,
	    "amdisp");
	if (error != 0)
		amdisp_halt(sc);	/* stops the stream; no thread */
	return (error);
}

static int
amdisp_start_stream(device_t dev)
{
	struct amdisp_softc *sc = device_get_softc(dev);
	int error;

	sx_xlock(&sc->sc_lock);
	sc->sc_video_seq = 0;
	error = amdisp_start(sc);
	sx_xunlock(&sc->sc_lock);
	return (error);
}

static void
amdisp_stop_stream(device_t dev)
{
	struct amdisp_softc *sc = device_get_softc(dev);

	sx_xlock(&sc->sc_lock);
	sc->sc_resume = false;
	amdisp_halt(sc);
	sx_xunlock(&sc->sc_lock);
}

static void
amdisp_fill_format(struct video_format *fmt, bool yuyv, uint32_t w,
    uint32_t h)
{
	memset(fmt, 0, sizeof(*fmt));
	fmt->pixelformat = yuyv ? ISP_FOURCC_YUYV : ISP_FOURCC_NV12;
	fmt->width = w;
	fmt->height = h;
	fmt->bytesperline = yuyv ? w * 2 : w;
	fmt->sizeimage = yuyv ? w * h * 2 : w * h * 3 / 2;
	fmt->field = 1;		/* V4L2_FIELD_NONE */
	fmt->colorspace = 8;	/* V4L2_COLORSPACE_SRGB */
	strlcpy(fmt->description, yuyv ? "YUYV 4:2:2" : "Y/UV 4:2:0",
	    sizeof(fmt->description));
}

/* The supported size closest to w x h (smallest difference in area). */
static int
amdisp_closest_size(uint32_t w, uint32_t h)
{
	uint64_t a, best, d;
	int b, i;

	a = (uint64_t)w * h;
	best = UINT64_MAX;
	b = AMDISP_DEFAULT_SIZE;
	for (i = 0; i < nitems(amdisp_sizes); i++) {
		d = (uint64_t)amdisp_sizes[i].w * amdisp_sizes[i].h;
		d = d > a ? d - a : a - d;
		if (d < best) {
			best = d;
			b = i;
		}
	}
	return (b);
}

static bool
amdisp_valid_fourcc(uint32_t fourcc)
{
	return (fourcc == ISP_FOURCC_NV12 || fourcc == ISP_FOURCC_YUYV);
}

static int
amdisp_querycap(device_t dev, struct video_caps *caps)
{
	memset(caps, 0, sizeof(*caps));
	strlcpy(caps->driver, "amdisp", sizeof(caps->driver));
	strlcpy(caps->card, "AMD ISP 4.1 camera", sizeof(caps->card));
	strlcpy(caps->bus_info, "platform:amdisp", sizeof(caps->bus_info));
	caps->version = (1 << 16);
	caps->capabilities = VIDEO_CAP_CAPTURE | VIDEO_CAP_READWRITE |
	    VIDEO_CAP_STREAMING;
	return (0);
}

static int
amdisp_enum_format(device_t dev, uint32_t index, struct video_format *fmt)
{
	struct amdisp_softc *sc = device_get_softc(dev);

	if (index > 1)
		return (EINVAL);
	amdisp_fill_format(fmt, index == 1, sc->sc_width, sc->sc_height);
	return (0);
}

static int
amdisp_get_format(device_t dev, struct video_format *fmt)
{
	struct amdisp_softc *sc = device_get_softc(dev);

	amdisp_fill_format(fmt, sc->sc_yuyv, sc->sc_width, sc->sc_height);
	return (0);
}

/* Any request gets the closest supported mode: YUYV if asked, else NV12. */
static int
amdisp_try_format(device_t dev, struct video_format *fmt)
{
	int i;

	i = amdisp_closest_size(fmt->width, fmt->height);
	amdisp_fill_format(fmt, fmt->pixelformat == ISP_FOURCC_YUYV,
	    amdisp_sizes[i].w, amdisp_sizes[i].h);
	return (0);
}

static int
amdisp_set_format(device_t dev, const struct video_format *fmt)
{
	struct amdisp_softc *sc = device_get_softc(dev);
	int error, i;

	error = 0;
	sx_xlock(&sc->sc_lock);
	if (sc->sc_streaming) {
		error = EBUSY;
	} else {
		i = amdisp_closest_size(fmt->width, fmt->height);
		sc->sc_yuyv = (fmt->pixelformat == ISP_FOURCC_YUYV);
		sc->sc_width = amdisp_sizes[i].w;
		sc->sc_height = amdisp_sizes[i].h;
	}
	sx_xunlock(&sc->sc_lock);
	return (error);
}

static int
amdisp_enum_framesizes(device_t dev, struct video_frmsizeenum *fs)
{
	if (fs->index >= nitems(amdisp_sizes) ||
	    !amdisp_valid_fourcc(fs->pixelformat))
		return (EINVAL);
	fs->type = 1;	/* V4L2_FRMSIZE_TYPE_DISCRETE */
	fs->discrete.width = amdisp_sizes[fs->index].w;
	fs->discrete.height = amdisp_sizes[fs->index].h;
	return (0);
}

static int
amdisp_enum_frameintervals(device_t dev, struct video_frmivalenum *fi)
{
	int i;

	i = amdisp_closest_size(fi->width, fi->height);
	if (fi->index != 0 || !amdisp_valid_fourcc(fi->pixelformat) ||
	    amdisp_sizes[i].w != fi->width || amdisp_sizes[i].h != fi->height)
		return (EINVAL);
	fi->type = 1;	/* V4L2_FRMIVAL_TYPE_DISCRETE */
	fi->discrete.numerator = 1;
	fi->discrete.denominator = 30;
	return (0);
}

static int
amdisp_get_parm(device_t dev, struct video_fract *fract)
{
	fract->numerator = 1;
	fract->denominator = 30;
	return (0);
}

static int
amdisp_enum_input(device_t dev, uint32_t index, struct video_input *inp)
{
	if (index != 0)
		return (EINVAL);
	memset(inp, 0, sizeof(*inp));
	strlcpy(inp->name, "Camera", sizeof(inp->name));
	inp->type = VIDEO_INPUT_TYPE_CAMERA;
	return (0);
}

static int
amdisp_get_input(device_t dev, uint32_t *index)
{
	*index = 0;
	return (0);
}

static int
amdisp_set_input(device_t dev, uint32_t index)
{
	return (index == 0 ? 0 : EINVAL);
}

static char *amdisp_ids[] = { "AMDI0201", NULL };

static int
amdisp_probe(device_t dev)
{
	int rv;

	if (acpi_disabled("amdisp"))
		return (ENXIO);
	rv = ACPI_ID_PROBE(device_get_parent(dev), dev, amdisp_ids, NULL);
	/* The stream set-up and GPIO 85 are those of the OV05C module. */
	if (rv <= 0 && amdisp_acpi_find(ISP_SENSOR_HID) == NULL)
		return (ENXIO);
	if (rv <= 0)
		device_set_desc(dev, "AMD ISP 4.1 camera");
	return (rv);
}

static int
amdisp_attach(device_t dev)
{
	struct amdisp_softc *sc = device_get_softc(dev);
	int error;

	sc->sc_dev = dev;
	sc->sc_width = amdisp_sizes[AMDISP_DEFAULT_SIZE].w;
	sc->sc_height = amdisp_sizes[AMDISP_DEFAULT_SIZE].h;
	sx_init(&sc->sc_lock, "amdisp");
	mtx_init(&sc->sc_mtx, "amdisp thread", NULL, MTX_DEF);
	error = video_register(dev, &sc->sc_vd);
	if (error != 0) {
		mtx_destroy(&sc->sc_mtx);
		sx_destroy(&sc->sc_lock);
		return (error);
	}
	amdgpu_isp_fbsd_register(amdisp_intr, amdisp_amdgpu_stop, sc);
	return (0);
}

static int
amdisp_detach(device_t dev)
{
	struct amdisp_softc *sc = device_get_softc(dev);

	video_unregister(sc->sc_vd);
	sx_xlock(&sc->sc_lock);
	amdisp_halt(sc);
	sx_xunlock(&sc->sc_lock);
	amdgpu_isp_fbsd_unregister();
	mtx_destroy(&sc->sc_mtx);
	sx_destroy(&sc->sc_lock);
	return (0);
}

/*
 * The ISP block has no suspend in amdgpu and loses its state: stop the
 * stream and restart it on resume.  acpi suspends ISP1 before the GPU on
 * PCI0, its earlier sibling, and resumes it after.
 */
static int
amdisp_suspend(device_t dev)
{
	struct amdisp_softc *sc = device_get_softc(dev);

	sx_xlock(&sc->sc_lock);
	sc->sc_resume = sc->sc_streaming;
	amdisp_halt(sc);
	sx_xunlock(&sc->sc_lock);
	return (0);
}

static int
amdisp_resume(device_t dev)
{
	struct amdisp_softc *sc = device_get_softc(dev);
	int error;

	sx_xlock(&sc->sc_lock);
	if (sc->sc_resume) {
		sc->sc_resume = false;
		if ((error = amdisp_start(sc)) != 0)
			device_printf(dev, "cannot restart the stream: %d\n",
			    error);
	}
	sx_xunlock(&sc->sc_lock);
	return (0);
}

static device_method_t amdisp_methods[] = {
	DEVMETHOD(device_probe,		amdisp_probe),
	DEVMETHOD(device_attach,	amdisp_attach),
	DEVMETHOD(device_detach,	amdisp_detach),
	DEVMETHOD(device_suspend,	amdisp_suspend),
	DEVMETHOD(device_resume,	amdisp_resume),

	DEVMETHOD(video_querycap,	amdisp_querycap),
	DEVMETHOD(video_enum_format,	amdisp_enum_format),
	DEVMETHOD(video_get_format,	amdisp_get_format),
	DEVMETHOD(video_try_format,	amdisp_try_format),
	DEVMETHOD(video_set_format,	amdisp_set_format),
	DEVMETHOD(video_enum_framesizes, amdisp_enum_framesizes),
	DEVMETHOD(video_enum_frameintervals, amdisp_enum_frameintervals),
	DEVMETHOD(video_get_parm,	amdisp_get_parm),
	DEVMETHOD(video_set_parm,	amdisp_get_parm),
	DEVMETHOD(video_enum_input,	amdisp_enum_input),
	DEVMETHOD(video_get_input,	amdisp_get_input),
	DEVMETHOD(video_set_input,	amdisp_set_input),
	DEVMETHOD(video_start_stream,	amdisp_start_stream),
	DEVMETHOD(video_stop_stream,	amdisp_stop_stream),

	DEVMETHOD_END
};

static driver_t amdisp_driver = {
	"amdisp",
	amdisp_methods,
	sizeof(struct amdisp_softc),
};

DRIVER_MODULE(amdisp, acpi, amdisp_driver, NULL, NULL);
MODULE_VERSION(amdisp, 1);
MODULE_DEPEND(amdisp, acpi, 1, 1, 1);
MODULE_DEPEND(amdisp, amdgpio, 1, 1, 1);
MODULE_DEPEND(amdisp, gpiobus, 1, 1, 1);
MODULE_DEPEND(amdisp, video, 1, 1, 1);
MODULE_DEPEND(amdisp, amdgpu_isp, AMDGPU_ISP_FBSD_VERSION,
    AMDGPU_ISP_FBSD_VERSION, AMDGPU_ISP_FBSD_VERSION);
