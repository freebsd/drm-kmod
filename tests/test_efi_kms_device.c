/* SPDX-License-Identifier: BSD-2-Clause
 * Native, opt-in KMS scanout control. Requires an exclusive disposable display.
 * Leaves a known pattern visible for 30 seconds, then restores the old CRTC.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

static void check(int ok, const char *what)
{
 if (!ok) { perror(what); exit(1); }
}
static void reject(int fd, struct drm_mode_fb_cmd2 fb, const char *what,
    int allow_range)
{
 errno = 0;
 if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) != -1 ||
     (errno != EINVAL && !(allow_range && errno == ERANGE))) {
  fprintf(stderr, "%s: unexpected result, errno=%d\n", what, errno);
  exit(1);
 }
 printf("PASS rejected %s errno=%d\n", what, errno);
}
int main(int argc, char **argv)
{
 int fd;
 unsigned int hold = 30;
 char name[64] = {0};
 struct drm_version ver = { .name_len = sizeof(name)-1, .name = name };
 uint32_t connectors[16] = {0}, crtcs[16] = {0}, encoders[16] = {0};
 struct drm_mode_card_res res = {
  .connector_id_ptr = (uintptr_t)connectors, .count_connectors = 16,
  .crtc_id_ptr = (uintptr_t)crtcs, .count_crtcs = 16
 };
 struct drm_mode_modeinfo modes[16] = {{0}};
 struct drm_mode_get_connector conn = {
  .modes_ptr = (uintptr_t)modes, .count_modes = 16,
  .encoders_ptr = (uintptr_t)encoders, .count_encoders = 16
 };
 struct drm_mode_crtc old = {0}, next = {0};
 struct drm_mode_create_dumb tiny = { .width = 8, .height = 8, .bpp = 32 };
 struct drm_mode_create_dumb bo = { .bpp = 32 };
 struct drm_mode_fb_cmd2 fb = { .pixel_format = DRM_FORMAT_XRGB8888 };
 struct drm_mode_map_dumb map = {0};
 struct drm_mode_fb_dirty_cmd dirty = {0};
 struct drm_mode_create_dumb flip_bo = { .bpp = 32 };
 struct drm_mode_fb_cmd2 flip_fb = {0};
 struct drm_mode_crtc_page_flip flip = {0};
 struct drm_event_vblank event = {0};
 struct pollfd pollfd;
 uint32_t *pixels;
 uint32_t *flip_pixels;
 check(argc == 2 || argc == 3,
     "usage: test-efi-kms-device /dev/dri/card0 [hold-seconds 1..300]");
 if (argc == 3) {
  char *end;
  unsigned long n = strtoul(argv[2], &end, 10);
  check(*argv[2] != '\0' && *end == '\0' && n >= 1 && n <= 300,
      "hold-seconds 1..300");
  hold = n;
 }
 setvbuf(stdout, NULL, _IONBF, 0);
 fd = open(argv[1], O_RDWR); check(fd >= 0, "open DRM");
 check(ioctl(fd, DRM_IOCTL_VERSION, &ver) == 0, "VERSION");
 check(strcmp(name, "efifb_drm") == 0, "exclusive EFI control driver");
 check(ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0, "GETRESOURCES");
 check(res.count_connectors == 1 && res.count_crtcs == 1, "one connector/CRTC");
 conn.connector_id = connectors[0];
 check(ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) == 0, "GETCONNECTOR");
 check(conn.count_modes == 1 && conn.connection == 1, "one connected mode");
 old.crtc_id = crtcs[0];
 check(ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &old) == 0, "GETCRTC");
 printf("driver=%s connector=%u crtc=%u mode=%ux%u old_fb=%u\n",
     name, connectors[0], crtcs[0], modes[0].hdisplay, modes[0].vdisplay,
     old.fb_id);
 check(old.mode_valid && old.fb_id != 0, "restorable old scanout");
 check(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &tiny) == 0, "CREATE tiny DUMB");
 fb.width = modes[0].hdisplay; fb.height = modes[0].vdisplay;
 fb.handles[0] = tiny.handle; fb.pitches[0] = fb.width * 4;
 reject(fd, fb, "undersized GEM object", 0);
 fb.pitches[0] = UINT32_MAX - 3;
 reject(fd, fb, "64-bit oversized pitch footprint", 1);
 fb.pitches[0] = fb.width * 4; fb.offsets[0] = UINT32_MAX - 3;
 reject(fd, fb, "64-bit oversized offset footprint", 1);
 bo.width = fb.width; bo.height = fb.height;
 check(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo) == 0, "CREATE display DUMB");
 fb.handles[0] = bo.handle; fb.pitches[0] = bo.pitch; fb.offsets[0] = 0;
 if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) != 0) {
  fb.pixel_format = DRM_FORMAT_XBGR8888;
  check(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) == 0, "ADDFB2 native format");
 }
 map.handle = bo.handle;
 check(ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0, "MAP_DUMB");
 pixels = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
 check(pixels != MAP_FAILED, "mmap DUMB");
 for (uint32_t y = 0; y < bo.height; y++)
  for (uint32_t x = 0; x < bo.width; x++) {
   uint32_t rgb = x < bo.width/3 ? 0xff0000 :
       x < 2*bo.width/3 ? 0x00ff00 : 0x0000ff;
   if (y >= bo.height/2) rgb = 0xffffff;
   if (fb.pixel_format == DRM_FORMAT_XBGR8888)
    rgb = (rgb & 0xff00) | ((rgb & 0xff) << 16) | (rgb >> 16);
   pixels[(uint64_t)y * (bo.pitch / 4) + x] = rgb;
  }
 next.crtc_id = crtcs[0]; next.fb_id = fb.fb_id; next.mode_valid = 1;
 next.mode = modes[0]; next.set_connectors_ptr = (uintptr_t)connectors;
 next.count_connectors = 1;
 check(ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &next) == 0, "SETCRTC pattern");
 printf("PATTERN_READY width=%u height=%u pitch=%u fb=%u; hold %us\n",
     bo.width, bo.height, bo.pitch, fb.fb_id, hold);
 sleep(hold);
 /* Exercise the dirty path used when software renderers reuse a buffer. */
 for (uint32_t y = 0; y < bo.height; y++)
  for (uint32_t x = 0; x < bo.width; x++)
   pixels[(uint64_t)y * (bo.pitch / 4) + x] =
       y < bo.height / 2 ? 0x00ffffff : 0;
 dirty.fb_id = fb.fb_id;
 check(ioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty) == 0, "DIRTYFB update");
 puts("DIRTY_READY upper white / lower black");
 sleep(hold);
 /* A second GEM buffer must become visible and deliver a completion event. */
 flip_bo.width = bo.width; flip_bo.height = bo.height;
 check(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &flip_bo) == 0,
     "CREATE flip DUMB");
 flip_fb = fb; flip_fb.fb_id = 0; flip_fb.handles[0] = flip_bo.handle;
 flip_fb.pitches[0] = flip_bo.pitch;
 check(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &flip_fb) == 0, "ADDFB2 flip");
 map.handle = flip_bo.handle; map.offset = 0;
 check(ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0, "MAP flip DUMB");
 flip_pixels = mmap(NULL, flip_bo.size, PROT_READ | PROT_WRITE,
     MAP_SHARED, fd, map.offset);
 check(flip_pixels != MAP_FAILED, "mmap flip DUMB");
 for (uint32_t y = 0; y < bo.height; y++)
  for (uint32_t x = 0; x < bo.width; x++)
   flip_pixels[(uint64_t)y * (flip_bo.pitch / 4) + x] =
       x < bo.width / 2 ? 0x00ffffff : 0;
 flip.crtc_id = crtcs[0]; flip.fb_id = flip_fb.fb_id;
 flip.flags = DRM_MODE_PAGE_FLIP_EVENT; flip.user_data = 0x5049344b4d53ULL;
 check(ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip) == 0, "PAGE_FLIP");
 pollfd = (struct pollfd){ .fd = fd, .events = POLLIN };
 check(poll(&pollfd, 1, 3000) == 1 && (pollfd.revents & POLLIN),
     "page-flip completion deadline");
 check(read(fd, &event, sizeof(event)) == sizeof(event) &&
     event.base.type == DRM_EVENT_FLIP_COMPLETE &&
     event.base.length == sizeof(event) && event.user_data == flip.user_data,
     "page-flip completion identity");
 puts("FLIP_READY left white / right black; completion event verified");
 sleep(hold);
 old.set_connectors_ptr = (uintptr_t)connectors; old.count_connectors = 1;
 check(ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &old) == 0, "restore old CRTC");
 check(ioctl(fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id) == 0, "RMFB");
 check(ioctl(fd, DRM_IOCTL_MODE_RMFB, &flip_fb.fb_id) == 0, "RMFB flip");
 munmap(pixels, bo.size);
 munmap(flip_pixels, flip_bo.size);
 close(fd);
 puts("PASS native KMS modeset and restore; independently verify scanout pixels");
 return 0;
}
