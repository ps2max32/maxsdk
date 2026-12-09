/* The OS's picture (kernel version 65, <mx/osd.h>, mx OS plan step 10). GS
   memory's top MX_VRAM_OS_PAGES pages are the OS's canvas: libmxk hands none
   of them out. A load goes there in this program's frame stream at its next
   frame's start; read back after the frames it is the picture, pixel for
   pixel, at its place in the canvas, and mx_osd_loaded passes its number. A
   second load while one waits gets 0. Pictures outside the canvas, with a
   line that is not a multiple of 16 bytes, or in VM (the kernel reads them
   by DMA, keeps no copy) are refused, as windows outside the canvas or with
   a scale it does not take.
     k107_osd.elf     (status 0 expected) */
#include <mx/cpu.h>
#include <mx/dma.h>
#include <mx/frame.h>
#include <mx/gs.h>
#include <mx/kernel.h>
#include <mx/loader.h>
#include <mx/mem.h>
#include <mx/osd.h>
#include <mx/string.h>
#include <mx/video.h>
#include <mx/vram.h>
#include "t.h"

MX_CORE_HEAP(512 << 10);

/* chain mode, as libgl runs it */
static u8 slots[64 * 1024] MX_ALIGNED(64) MX_IRQ_DATA;
/* pinned, one piece: read by DMA until loaded (<mx/osd.h>) */
static u32 *pic;

static void frames(u32 n) {
  for (u32 i = 0; i < n; i++) {
    mx_frame_begin(0x20, 0x40, 0x60);
    mx_frame_present();
    mx_frame_end();
  }
}

static u32 px(u32 i, u32 k, u32 psm) {
  return psm == MX_GS_PSM_CT32 ? ((i * k) & 0x00FFFFFF) + 0x80000000u : ((i * k) & 0x7FFF) | 0x8000;
}

/* the canvas (psm, fbw) holds the picture w x h made with k at (x, y) */
static int holds(u32 x, u32 y, u32 w, u32 hh, u32 psm, u32 fbw, u32 k) {
  u32 b = psm == MX_GS_PSM_CT32 ? 4 : 2;
  void *buf = mx_dma_alloc(w * hh * b);
  if (!buf)
    return 0;
  int ok = mx_gs_download(buf, MX_GS_PAGE(MX_VRAM_OS_PAGE), fbw, psm, x, y, w, hh) >= 0;
  u32 bad = 0;
  for (u32 i = 0; ok && i < w * hh; i++) {
    u32 v = b == 4 ? ((u32 *)buf)[i] : ((u16 *)buf)[i];
    if (v != px(i, k, psm) && bad++ < 4)
      mx_printf("k107: pixel %u is %08x\n", i, v);
  }
  mx_dma_free(buf);
  return ok && !bad;
}

static int load(u32 x, u32 y, u32 w, u32 hh, u32 psm, u32 fbw, u32 k) {
  for (u32 i = 0; i < w * hh; i++)
    if (psm == MX_GS_PSM_CT32)
      pic[i] = px(i, k, psm);
    else
      ((u16 *)pic)[i] = (u16)px(i, k, psm);
  struct mx_osd_image im = {pic, (u16)w, (u16)hh, (u16)x, (u16)y, (u8)psm, (u8)fbw, 0};
  return mx_osd_load(&im);
}

int main(void) {
  CHECK(mx__kernel && mx__kernel->version >= 65);
  pic = mx_dma_alloc(MX_VRAM_OS_PAGES * 8192);
  CHECK(pic != 0);
  if (!pic)
    return t_done("k107");
  int pal = mx_video_default() == &mx_video_pal;
  mx_gs_init_mode(640, pal ? 512 : 448, pal ? MX_GS_PAL : 0);
  CHECK_EQ(mx_frame_init_chain(slots, sizeof slots, (void *)0x70002000, 0x2000), 0);

  /* the OS's pages are not the program's */
  for (u32 p = MX_VRAM_OS_PAGE; p < MX_VRAM_PAGES; p++)
    CHECK_EQ(mx_vram_owner(p), (u32)MX_VRAM_OS);
  CHECK_EQ(mx_vram_alloc_at(MX_VRAM_PAGES - 1, 1), ~0u);
  u32 free_run = mx_vram_find(1);
  CHECK(free_run != ~0u && mx_vram_find(MX_VRAM_OS_PAGE + 1 - free_run) == ~0u);

  /* loads refused */
  struct mx_osd_image bad[] = {
      {pic, 256, 65, 0, 0, MX_GS_PSM_CT32, 4, 0},  /* 4 x 3 pages */
      {pic, 576, 64, 0, 0, MX_GS_PSM_CT16, 9, 0},  /* wider than 8 pages */
      {pic, 64, 8, 200, 0, MX_GS_PSM_CT32, 4, 0},  /* past the canvas's width */
      {pic, 64, 8, 0, 60, MX_GS_PSM_CT32, 4, 0},   /* past its height */
      {pic, 30, 8, 0, 0, MX_GS_PSM_CT32, 1, 0},    /* a line of 120 bytes */
      {pic, 36, 8, 0, 0, MX_GS_PSM_CT16, 1, 0},    /* of 72 */
      {pic, 64, 8, 0, 0, MX_GS_PSM_CT24, 1, 0},    /* a format it does not take */
      {pic, 64, 8, 0, 0, MX_GS_PSM_CT32, 0, 0},    /* no width */
  };
  for (u32 i = 0; i < sizeof bad / sizeof bad[0]; i++)
    CHECK_EQ(mx_osd_load(&bad[i]), -1);
  /* windows refused */
  struct mx_osd_view vbad[] = {
      {1, MX_GS_PSM_CT32, 4, 0, 0, 1, 1, 0, 0, 0, 256, 65, 0, 0},
      {1, MX_GS_PSM_CT32, 4, 0, 0, 17, 1, 0, 0, 0, 64, 8, 0, 0},
      {1, MX_GS_PSM_CT32, 4, 0, 0, 1, 9, 0, 0, 0, 64, 8, 0, 0},
      {1, MX_GS_PSM_CT32, 4, 2, 0, 1, 1, 0, 0, 0, 64, 8, 0, 0},
      {1, MX_GS_PSM_CT16, 8, 0, 0, 1, 1, 0, 500, 0, 64, 8, 0, 0},
  };
  for (u32 i = 0; i < sizeof vbad / sizeof vbad[0]; i++)
    CHECK_EQ(mx_osd_view(&vbad[i]), -1);
  struct mx_osd_view off = {0};
  CHECK_EQ(mx_osd_view(&off), 0);
  struct mx_osd_screen s;
  CHECK_EQ(mx_osd_screen(&s), 0);
  mx_printf("k107: screen %u VCK x %u lines, interlace %u, %u Hz\n", s.vck_w, s.lines, s.interlace, s.hz);
  /* not pinned: VM (static data of a VM program) */
  static u32 vm_pic[64 * 8];
  struct mx_osd_image vm = {vm_pic, 64, 8, 0, 0, MX_GS_PSM_CT32, 1, 0};
  if (mx_is_vm(vm_pic))
    CHECK_EQ(mx_osd_load(&vm), -1);

  /* frames without a load first */
  frames(4);
  u32 before = mx_osd_loaded();
  /* a load: in GS memory after its frame; a second while it waits: 0 */
  int n1 = load(0, 0, 256, 64, MX_GS_PSM_CT32, 4, 0x010203);
  CHECK(n1 > 0 && (u32)n1 != before);
  CHECK_EQ(mx_osd_loaded(), before);
  /* (its own pixels: the first one's are read until it is loaded) */
  struct mx_osd_image second = {pic + 256 * 64, 64, 8, 0, 0, MX_GS_PSM_CT32, 4, 0};
  CHECK_EQ(mx_osd_load(&second), 0);
  frames(4);
  CHECK_EQ(mx_osd_loaded(), (u32)n1);
  CHECK_EQ(mx_frame_sync(), 0);
  CHECK(holds(0, 0, 256, 64, MX_GS_PSM_CT32, 4, 0x010203));
  mx_printf("k107: a 32-bit picture loaded\n");

  /* the canvas as 16-bit, 8 wide: a picture at (192, 16), then a window on it */
  int n2 = load(192, 16, 128, 32, MX_GS_PSM_CT16, 8, 0x0305);
  CHECK(n2 > n1);
  frames(4);
  CHECK_EQ(mx_osd_loaded(), (u32)n2);
  CHECK_EQ(mx_frame_sync(), 0);
  CHECK(holds(192, 16, 128, 32, MX_GS_PSM_CT16, 8, 0x0305));
  mx_printf("k107: a 16-bit picture loaded at 192,16\n");
  struct mx_osd_view v = {1, MX_GS_PSM_CT16, 8, MX_OSD_ALPHA_FIXED, 0x80, 2, 2, 0, 192, 16, 128, 32, 40, 40};
  CHECK_EQ(mx_osd_view(&v), 0);
  frames(4);
  v.blend = MX_OSD_ALPHA_PIXEL, v.cx = 256;
  CHECK_EQ(mx_osd_view(&v), 0);
  frames(4);
  CHECK_EQ(mx_osd_view(&off), 0);
  frames(2);
  mx_frame_stop();
  return t_done("k107");
}
