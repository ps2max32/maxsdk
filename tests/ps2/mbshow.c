/* <mx/mbshow.h>: pictures in columns (<mx/vpic.h>) shown by the GS,
   against the IPU's CSC of the same macroblocks.
     1 a picture of 7 x 3 macroblocks (a strip and a part of one a row) in
       the legal range (Y 16-235, Cb/Cr 16-240) into a CT32 buffer at
       (16, 32): within 1 of the IPU's RGB32; the buffer around it untouched
     2 the same chain pointed at a second picture (mx_mbshow_source): that
       one's colours
     3 into a CT16 buffer (dithered): within 1 (5 bits) of the IPU's RGB32
       upper 5 bits */

#include "t.h"

#include <mx/ipu.h>
#include <mx/mbshow.h>
#include <mx/vpic.h>

#define MBW 7
#define MBH 3
#define W (MBW * 16)
#define H (MBH * 16)
#define BW 256 /* the buffers: 256 x 96 */
#define BH 96
#define X0 16
#define Y0 32

static u8 pic[2][MBW * MBH * 384] MX_ALIGNED(64) MX_IRQ_BSS;
static u8 raw8[MBW * MBH * 384] MX_ALIGNED(64) MX_IRQ_BSS;
static u32 ipu[MBW * MBH * 256] MX_ALIGNED(64) MX_IRQ_BSS;
static u64 tags[2 * (MX_MBSHOW_QW(MBW, MBH) + 3)] MX_ALIGNED(64) MX_IRQ_BSS;
static u64 clr[64] MX_ALIGNED(64) MX_IRQ_BSS;
static u32 back[BW * BH] MX_ALIGNED(64) MX_IRQ_BSS;

static u32 seed = 1;
static u32 rnd(void) {
  seed = seed * 1103515245u + 12345u;
  return seed >> 16;
}

static void make(u8 *p) {
  for (u32 i = 0; i < MBW * MBH * 384; i++)
    p[i] = (u8)(i < MBW * MBH * 256 ? 16 + rnd() % 220 : 16 + rnd() % 225); /* Y, then chroma */
  mx_dcache_writeback(p, MBW * MBH * 384);
}

/* a chain built with MX_TAG_CNT: FINISH after its n quadwords */
static void finish_after(u64 *chain, u32 n) {
  u64 *c = chain + 2 * n;
  c = mx_e_end(c, 2, 0, 0);
  c = mx_e_ad(mx_e_ad_tag(c, 1, 1), MX_GS_REG_FINISH, 0);
  mx_dcache_writeback(chain + 2 * n, 48);
}

static void run(const u64 *chain) {
  u32 f0 = mx_gs.finish;
  mx_gs_send(chain);
  CHECK(mx_gs_wait_finish(f0, 1) == 0);
}

/* the buffer at page fb (psm) filled with 0x5A5A5A5A */
static void clear(u32 fb, u32 psm) {
  u64 *c = clr;
  c = mx_e_end(c, 12, 0, 0);
  c = mx_e_ad_tag(c, 11, 1);
  c = mx_e_ad(c, MX_GS_REG_XYOFFSET_1, mx_gs_xyoffset(0, 0));
  c = mx_e_ad(c, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1));
  c = mx_e_ad(c, MX_GS_REG_ZBUF_1, mx_gs_zbuf(fb, MX_GS_PSM_Z24, 1));
  c = mx_e_ad(c, MX_GS_REG_FRAME_1, mx_gs_frame(fb, BW / 64, psm, 0));
  c = mx_e_ad(c, MX_GS_REG_SCISSOR_1, mx_gs_scissor(0, BW - 1, 0, BH - 1));
  c = mx_e_ad(c, MX_GS_REG_DTHE, 0);
  c = mx_e_ad(c, MX_GS_REG_PRIM, mx_gs_prim(MX_GS_PRIM_SPRITE, 0, 0, 0, 0, 0, 0, 0, 0));
  c = mx_e_ad(c, MX_GS_REG_RGBAQ, mx_gs_rgbaq(0x5A, 0x5A, 0x5A, 0x5A, 1));
  c = mx_e_ad(c, MX_GS_REG_XYZ2, mx_gs_xyz(0, 0, 0));
  c = mx_e_ad(c, MX_GS_REG_XYZ2, mx_gs_xyz(BW << 4, BH << 4, 0));
  c = mx_e_ad(c, MX_GS_REG_FINISH, 0);
  mx_dcache_writeback(clr, sizeof clr);
  run(clr);
}

/* the largest difference of the picture in the buffer to the IPU's; the
   pixels around it must be the clear colour */
static u32 compare(u32 fb, u32 psm, const u8 *p) {
  /* the picture's macroblocks as the IPU's RAW8: Y, Cb, Cr */
  for (u32 m = 0; m < MBW * MBH; m++) {
    u32 col = m % MBW, row = m / MBW;
    u8 *d = raw8 + m * 384;
    for (u32 l = 0; l < 16; l++)
      for (u32 k = 0; k < 16; k++)
        d[l * 16 + k] = p[mx_vpic_y(MBW, MBH, col, row * 16 + l) + k];
    for (u32 l = 0; l < 8; l++)
      for (u32 k = 0; k < 8; k++) {
        d[256 + l * 8 + k] = p[mx_vpic_c(MBW, MBH, col, row * 8 + l) + k];
        d[320 + l * 8 + k] = p[mx_vpic_c(MBW, MBH, col, row * 8 + l) + 8 + k];
      }
  }
  mx_dcache_writeback(raw8, sizeof raw8);
  CHECK_EQ(mx_ipu_csc(raw8, MBW * MBH, 0, ipu), MBW * MBH);
  mx_dcache_invalidate(ipu, sizeof ipu);
  int c16 = psm == MX_GS_PSM_CT16;
  CHECK_EQ(mx_gs_download(back, MX_GS_PAGE(fb), BW / 64, psm, 0, 0, BW, BH), 0);
  u32 worst = 0, outside = 0;
  for (u32 y = 0; y < BH; y++)
    for (u32 x = 0; x < BW; x++) {
      u32 got = c16 ? ((const u16 *)back)[y * BW + x] : back[y * BW + x];
      if (x < X0 || x >= X0 + W || y < Y0 || y >= Y0 + H) {
        outside += got != (c16 ? 0x2D6Bu : 0x5A5A5A5Au);
        continue;
      }
      u32 mx = x - X0, my = y - Y0;
      u32 want = ipu[((my / 16) * MBW + mx / 16) * 256 + (my % 16) * 16 + mx % 16];
      for (u32 k = 0; k < 3; k++) {
        u32 g = c16 ? got >> (5 * k) & 31 : got >> (8 * k) & 255;
        u32 w = c16 ? want >> (8 * k + 3) & 31 : want >> (8 * k) & 255;
        u32 d = g > w ? g - w : w - g;
        if (d > worst) {
          if (d > 1)
            mx_printf("mbshow: (%u, %u) colour %u: %u, the IPU's %u\n", mx, my, k, g, w);
          worst = d;
        }
      }
    }
  CHECK_EQ(outside, 0);
  return worst;
}

int main(void) {
  mx_gs_init(640, 224);
  CHECK_EQ(mx_ipu_init(), 0);
  u32 work = mx_vram_alloc(MX_MBSHOW_PAGES), fb32 = mx_vram_alloc(12), fb16 = mx_vram_alloc(6);
  CHECK(work != ~0u && fb32 != ~0u && fb16 != ~0u);
  make(pic[0]);
  make(pic[1]);

  /* 1 */
  u32 n = mx_mbshow_chain(tags, MBW, MBH, pic[0], MX_GS_PAGE(fb32), BW / 64, MX_GS_PSM_CT32, X0,
                          Y0, work, MX_TAG_CNT);
  CHECK(n > 0 && n <= MX_MBSHOW_QW(MBW, MBH));
  finish_after(tags, n);
  mx_printf("mbshow: chain %u quadwords (at most %u)\n", n, MX_MBSHOW_QW(MBW, MBH));
  clear(fb32, MX_GS_PSM_CT32);
  run(tags);
  u32 d = compare(fb32, MX_GS_PSM_CT32, pic[0]);
  mx_printf("mbshow: CT32, largest difference to the IPU %u\n", d);
  CHECK(d <= 1);

  /* 2 */
  mx_mbshow_source(tags, MBW, MBH, pic[1]);
  run(tags);
  d = compare(fb32, MX_GS_PSM_CT32, pic[1]);
  mx_printf("mbshow: the second picture, largest difference %u\n", d);
  CHECK(d <= 1);

  /* 3 */
  n = mx_mbshow_chain(tags, MBW, MBH, pic[0], MX_GS_PAGE(fb16), BW / 64, MX_GS_PSM_CT16, X0, Y0,
                      work, MX_TAG_CNT);
  CHECK(n > 0);
  finish_after(tags, n);
  clear(fb16, MX_GS_PSM_CT16);
  run(tags);
  d = compare(fb16, MX_GS_PSM_CT16, pic[0]);
  mx_printf("mbshow: CT16 dithered, largest difference to the IPU's upper 5 bits %u\n", d);
  CHECK(d <= 1);
  return t_done("mbshow");
}
