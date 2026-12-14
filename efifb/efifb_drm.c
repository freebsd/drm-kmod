/*-
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 Daemonarchy contributors.
 *
 * Fixed-mode KMS for the firmware's existing EFI scanout. This supplies a
 * real display device and shmem dumb buffers; it does not submit V3D jobs,
 * change HDMI timings or claim hardware rendering. Native VC4/V3D support
 * remains a separate driver. Loading is explicitly opt-in.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/linker.h>
#include <sys/module.h>
#include <machine/metadata.h>
#include <vm/vm.h>
#include <vm/pmap.h>
#include <dev/vt/vt.h>

#include <linux/module.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/iosys-map.h>
#include <linux/fb.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include "efi_fb_layout.h"

struct efifb_drm_softc {
 struct device ldev;
 struct drm_device *drm;
 struct drm_simple_display_pipe pipe;
 struct drm_connector connector;
 struct drm_display_mode mode;
 struct efifb_drm_layout layout;
 struct iosys_map scanout;
 uint32_t pitch, formats[2];
 bool mode_initialized, device_added, registered;
};
static int efifb_drm_enable;
TUNABLE_INT("hw.efifb_drm.enable", &efifb_drm_enable);
static unsigned int efifb_drm_attached;
static struct class efifb_drm_class = { .name = "efifb_drm" };
static bool efifb_drm_class_registered;
/* LinuxKPI initializes the existing newbus class softc to its device. */
CTASSERT(offsetof(struct efifb_drm_softc, ldev) == 0);
static const struct drm_driver efifb_drm_driver;

static const struct efi_fb *
efifb_drm_metadata(void)
{
 caddr_t kmdp;
 kmdp = preload_search_by_type("elf kernel");
 if (kmdp == NULL)
  kmdp = preload_search_by_type("elf64 kernel");
 if (kmdp == NULL)
  return (NULL);
 return ((const struct efi_fb *)preload_search_info(kmdp,
     MODINFO_METADATA | MODINFOMD_EFI_FB));
}

static void
efifb_drm_copy_metadata(struct efifb_drm_layout *l, const struct efi_fb *f)
{
 *l = (struct efifb_drm_layout) {
  .address = f->fb_addr, .size = f->fb_size,
  .width = f->fb_width, .height = f->fb_height, .stride = f->fb_stride,
  .red = f->fb_mask_red, .green = f->fb_mask_green,
  .blue = f->fb_mask_blue, .reserved = f->fb_mask_reserved
 };
}

static int
efifb_drm_get_modes(struct drm_connector *connector)
{
 struct efifb_drm_softc *sc = connector->dev->dev_private;
 struct drm_display_mode *mode;
 mode = drm_mode_duplicate(connector->dev, &sc->mode);
 if (mode == NULL)
  return (0);
 mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
 drm_mode_probed_add(connector, mode);
 return (1);
}
static const struct drm_connector_helper_funcs efifb_connector_helpers = {
 .get_modes = efifb_drm_get_modes,
};
static void
efifb_connector_destroy(struct drm_connector *connector)
{
 drm_connector_cleanup(connector);
}
static const struct drm_connector_funcs efifb_connector_funcs = {
 .fill_modes = drm_helper_probe_single_connector_modes,
 .destroy = efifb_connector_destroy,
 .reset = drm_atomic_helper_connector_reset,
 .atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
 .atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static enum drm_mode_status
efifb_drm_mode_valid(struct drm_simple_display_pipe *pipe,
    const struct drm_display_mode *mode)
{
 struct efifb_drm_softc *sc = pipe->crtc.dev->dev_private;
 return (drm_mode_equal(mode, &sc->mode) ? MODE_OK : MODE_BAD);
}
static int
efifb_drm_check(struct drm_simple_display_pipe *pipe,
    struct drm_plane_state *plane, struct drm_crtc_state *crtc)
{
 if (plane->src_x != 0 || plane->src_y != 0)
  return (-EINVAL);
 /* The firmware display has no interrupt source owned by this driver. */
 crtc->no_vblank = true;
 return (0);
}
static void
efifb_drm_blit(struct drm_simple_display_pipe *pipe,
    struct drm_plane_state *plane)
{
 struct efifb_drm_softc *sc = pipe->crtc.dev->dev_private;
 struct drm_framebuffer *fb = plane->fb;
 struct iosys_map map[DRM_FORMAT_MAX_PLANES];
 struct iosys_map data[DRM_FORMAT_MAX_PLANES];
 struct drm_rect rect = DRM_RECT_INIT(0, 0, sc->layout.width,
     sc->layout.height);
 int error;
 if (fb == NULL)
  return;
 error = drm_gem_fb_vmap(fb, map, data);
 if (error != 0) {
  drm_err(sc->drm, "cannot map scanout buffer: %d\n", error);
  return;
 }
 drm_fb_memcpy(&sc->scanout, &sc->pitch, data, fb, &rect);
 drm_gem_fb_vunmap(fb, map);
}
static void
efifb_drm_pipe_enable(struct drm_simple_display_pipe *pipe,
    struct drm_crtc_state *crtc, struct drm_plane_state *plane)
{
 efifb_drm_blit(pipe, plane);
}
static void
efifb_drm_pipe_update(struct drm_simple_display_pipe *pipe,
    struct drm_plane_state *old)
{
 efifb_drm_blit(pipe, pipe->plane.state);
}
static const struct drm_simple_display_pipe_funcs efifb_pipe_funcs = {
 .mode_valid = efifb_drm_mode_valid,
 .check = efifb_drm_check,
 .enable = efifb_drm_pipe_enable,
 .update = efifb_drm_pipe_update,
};
static const struct drm_mode_config_funcs efifb_mode_config_funcs = {
 .fb_create = drm_gem_fb_create_with_dirty,
 .atomic_check = drm_atomic_helper_check,
 .atomic_commit = drm_atomic_helper_commit,
};
DEFINE_DRM_GEM_FOPS(efifb_drm_fops);
static const struct drm_driver efifb_drm_driver = {
 .driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
 DRM_GEM_SHMEM_DRIVER_OPS,
 .fops = &efifb_drm_fops,
 .name = "efifb_drm",
 .desc = "EFI fixed-mode firmware display (no GPU acceleration)",
 .date = "20261122", .major = 1, .minor = 0,
};

static void
efifb_linux_device_release(struct device *dev)
{
 struct efifb_drm_softc *sc =
     container_of(dev, struct efifb_drm_softc, ldev);
 /* Newbus has no automatic softc; LinuxKPI owns this allocation. */
 if (dev->bsddev != NULL && device_get_softc(dev->bsddev) == sc)
  device_set_softc(dev->bsddev, NULL);
 kfree(sc);
}
static void
efifb_drm_identify(driver_t *driver, device_t parent)
{
 if (efifb_drm_enable && efifb_drm_metadata() != NULL &&
     device_find_child(parent, "efifb_drm", -1) == NULL)
  BUS_ADD_CHILD(parent, 0, "efifb_drm", -1);
}
static int
efifb_drm_probe(device_t dev)
{
 struct efifb_drm_layout layout;
 const struct efi_fb *fb;
 uint32_t pitch;
 unsigned int format;
 if (!efifb_drm_enable || device_get_unit(dev) != 0 ||
     (fb = efifb_drm_metadata()) == NULL)
  return (ENXIO);
 efifb_drm_copy_metadata(&layout, fb);
 if (!efifb_drm_layout_valid(&layout, &pitch, &format))
  return (ENXIO);
 device_set_desc(dev, "EFI firmware framebuffer KMS display");
 return (BUS_PROBE_DEFAULT);
}
static int
efifb_drm_attach(device_t dev)
{
 struct efifb_drm_softc *sc;
 struct drm_device *drm;
 struct drm_display_mode fixed = { DRM_SIMPLE_MODE(0, 0, 0, 0) };
 unsigned int format;
 void *mapping;
 struct apertures_struct *aperture;
 int error;
 if (!efifb_drm_class_registered) {
  error = class_register(&efifb_drm_class);
  if (error != 0)
   return (error < 0 ? -error : error);
  efifb_drm_class_registered = true;
 }
 sc = kzalloc(sizeof(*sc), GFP_KERNEL);
 if (sc == NULL)
  return (ENOMEM);
 efifb_drm_copy_metadata(&sc->layout, efifb_drm_metadata());
 if (!efifb_drm_layout_valid(&sc->layout, &sc->pitch, &format)) {
  kfree(sc);
  return (EINVAL);
 }
 mapping = pmap_mapdev_attr(sc->layout.address, sc->layout.size,
     VM_MEMATTR_WRITE_COMBINING);
 if (mapping == NULL) {
  kfree(sc);
  return (ENOMEM);
 }
 iosys_map_set_vaddr_iomem(&sc->scanout, mapping);
 sc->ldev.class = &efifb_drm_class;
 sc->ldev.release = efifb_linux_device_release;
 device_initialize(&sc->ldev);
 error = dev_set_name(&sc->ldev, "%s", device_get_nameunit(dev));
 if (error != 0)
  goto fail_device;
 error = device_add(&sc->ldev);
 if (error != 0)
  goto fail_device;
 sc->device_added = true;
 drm = drm_dev_alloc(&efifb_drm_driver, &sc->ldev);
 if (IS_ERR(drm)) {
  error = PTR_ERR(drm);
  goto fail_device;
 }
 sc->drm = drm;
 drm->dev_private = sc;
 error = drm_mode_config_init(drm);
 if (error != 0)
  goto fail_drm;
 sc->mode_initialized = true;
 drm->mode_config.funcs = &efifb_mode_config_funcs;
 drm->mode_config.min_width = sc->layout.width;
 drm->mode_config.max_width = sc->layout.width;
 drm->mode_config.min_height = sc->layout.height;
 drm->mode_config.max_height = sc->layout.height;
 fixed.hdisplay = fixed.hsync_start = fixed.hsync_end = fixed.htotal =
     sc->layout.width;
 fixed.vdisplay = fixed.vsync_start = fixed.vsync_end = fixed.vtotal =
     sc->layout.height;
 fixed.clock = ((uint64_t)fixed.htotal * fixed.vtotal * 60) / 1000;
 sc->mode = fixed;
 drm_mode_set_name(&sc->mode);
 if (format == EFIFB_DRM_XRGB8888) {
  sc->formats[0] = DRM_FORMAT_XRGB8888;
  sc->formats[1] = DRM_FORMAT_ARGB8888;
 } else {
  sc->formats[0] = DRM_FORMAT_XBGR8888;
  sc->formats[1] = DRM_FORMAT_ABGR8888;
 }
 error = drm_connector_init(drm, &sc->connector, &efifb_connector_funcs,
     DRM_MODE_CONNECTOR_Unknown);
 if (error != 0)
  goto fail_drm;
 drm_connector_helper_add(&sc->connector, &efifb_connector_helpers);
 error = drm_simple_display_pipe_init(drm, &sc->pipe, &efifb_pipe_funcs,
     sc->formats, nitems(sc->formats), NULL, &sc->connector);
 if (error != 0)
  goto fail_drm;
 drm_plane_enable_fb_damage_clips(&sc->pipe.plane);
 drm_mode_config_reset(drm);
 aperture = alloc_apertures(1);
 if (aperture == NULL) {
  error = -ENOMEM;
  goto fail_drm;
 }
 aperture->ranges[0].base = sc->layout.address;
 aperture->ranges[0].size = sc->layout.size;
 error = drm_dev_register(drm, 0);
 if (error != 0) {
  kfree(aperture);
  goto fail_drm;
 }
 sc->registered = true;
 efifb_drm_attached++;
 remove_conflicting_framebuffers(aperture, efifb_drm_driver.name, false);
 kfree(aperture);
 drm_fbdev_shmem_setup(drm, 32);
 device_printf(dev, "%ux%u fixed EFI scanout, stride %u; no GPU acceleration\n",
     sc->layout.width, sc->layout.height, sc->pitch);
 return (0);
fail_drm:
 if (sc->mode_initialized)
  drm_mode_config_cleanup(sc->drm);
 drm_dev_put(sc->drm);
 sc->drm = NULL;
fail_device:
 if (sc->device_added)
  device_del(&sc->ldev);
 pmap_unmapdev(mapping, sc->layout.size);
 put_device(&sc->ldev);
 return (error < 0 ? -error : error);
}
static int
efifb_drm_detach(device_t dev)
{
 struct efifb_drm_softc *sc = device_get_softc(dev);
 /* Existing drm-kmod devfs nodes cannot safely be removed after register. */
 return (sc != NULL && sc->registered ? EBUSY : 0);
}
static int
efifb_drm_modevent(module_t mod, int event, void *arg)
{
 if (event == MOD_QUIESCE && efifb_drm_attached != 0)
  return (EBUSY);
 if (event == MOD_UNLOAD && efifb_drm_class_registered) {
  class_unregister(&efifb_drm_class);
  efifb_drm_class_registered = false;
 }
 return (event == MOD_LOAD || event == MOD_UNLOAD ||
     event == MOD_QUIESCE || event == MOD_SHUTDOWN ? 0 : EOPNOTSUPP);
}
static device_method_t efifb_drm_methods[] = {
 DEVMETHOD(device_identify, efifb_drm_identify),
 DEVMETHOD(device_probe, efifb_drm_probe),
 DEVMETHOD(device_attach, efifb_drm_attach),
 DEVMETHOD(device_detach, efifb_drm_detach),
 DEVMETHOD_END
};
static driver_t efifb_drm_newbus = {
 .name = "efifb_drm", .methods = efifb_drm_methods,
 .size = 0
};
DRIVER_MODULE(efifb_drm, nexus, efifb_drm_newbus, efifb_drm_modevent, NULL);
MODULE_VERSION(efifb_drm, 1);
MODULE_DEPEND(efifb_drm, linuxkpi, 1, 1, 1);
MODULE_DEPEND(efifb_drm, drmn, 2, 2, 2);
