/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../efifb/efi_fb_layout.h"
int main(void)
{
 struct efifb_drm_layout f={.address=0x3e2fe000,.size=1920ULL*1080*4,
  .width=1920,.height=1080,.stride=1920,.red=0xff0000,.green=0xff00,
  .blue=0xff,.reserved=0xff000000},bad;
 uint32_t pitch;unsigned int format,cases=0;
 assert(efifb_drm_layout_valid(&f,&pitch,&format));
 assert(pitch==7680 && format==EFIFB_DRM_XRGB8888);cases++;
 f.stride=2048;f.size=2048ULL*1080*4;
 assert(efifb_drm_layout_valid(&f,&pitch,&format) && pitch==8192);cases++;
 f.red=0xff;f.blue=0xff0000;
 assert(efifb_drm_layout_valid(&f,&pitch,&format) && format==EFIFB_DRM_XBGR8888);cases++;
#define REJECT(field,value) do {bad=f;bad.field=(value);assert(!efifb_drm_layout_valid(&bad,&pitch,&format));cases++;} while (0)
 REJECT(width,0);REJECT(height,0);REJECT(address,0);REJECT(size,0);
 REJECT(width,8193);REJECT(height,8193);REJECT(stride,1919);
 REJECT(stride,UINT32_MAX);REJECT(stride,UINT32_MAX/4+1);
 REJECT(size,2048ULL*1080*4-1);REJECT(size,EFIFB_DRM_MAX_BYTES+1);
 REJECT(address,UINT64_MAX-f.size+1);REJECT(address,UINT64_MAX-f.size-100);
 REJECT(red,0xf800);REJECT(blue,0xff00);REJECT(green,0xff0000);
 REJECT(reserved,0x80000000);
 for (uint32_t h=1;h<=8192;h++) {
  struct efifb_drm_layout v=f;v.width=1;v.height=h;v.stride=3;v.size=(uint64_t)h*12;
  assert(efifb_drm_layout_valid(&v,&pitch,&format) && pitch==12);
  assert((uint64_t)(h-1)*pitch+4<=v.size);cases++;
  v.size--;assert(!efifb_drm_layout_valid(&v,&pitch,&format));cases++;
 }
 printf("EFI scanout layout: %u positive/bounds/refusal checks passed\n",cases);
 return 0;
}
