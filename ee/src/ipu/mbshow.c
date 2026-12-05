/* Macroblocks to the screen on the GS (<mx/mbshow.h>). Measured and found
   in probe/p42_gscsc.c; docs/video-pipeline.md.

   GS memory (work, two pages):
     page A (CT32, 64 wide): the strip (0, 0) 64 x 16; pos at (0, 16) and
       neg at (32, 16), 32 x 8 each: the chroma terms that add / subtract
     page B (T8, 128 wide): the strip's macroblocks as they lie in the
       picture (<mx/vpic.h>), each 8 wide and 48 high at (8i, 0): Y's lines
       in halves (left half on even rows, right half on odd ones), then the
       chroma's lines, Cb's on even rows from 32, Cr's on odd ones. So one
       transfer a macroblock (its two pieces), and the strip's Cb and Cr
       are 32 x 8 pictures read every other row. It takes blocks 0-3, 8, 9 (T8 blocks are 16 x 16, in the
       page as CT32's); the five CLUTs (16 x 16 CT32,
       four blocks each) are at blocks 4, 12, 16, 20, 24.

   The chain: a next tag over the passes (a sub-chain) and the CLUTs' data,
   the set-up and the CLUTs, then a piece of 38 quadwords a strip (the
   uploads by reference, a call of the passes, the copy into the buffer),
   the end. The first tag's upper half holds the quadword where the strips
   start, for mx_mbshow_source. */

#include <mx/cpu.h>
#include <mx/dma.h>
#include <mx/emit.h>
#include <mx/gif.h>
#include <mx/gs.h>
#include <mx/hw/formats.h>
#include <mx/mbshow.h>
#include <mx/vpic.h>

#define N MX_MBSHOW_STRIP
#define SW (16 * N)
#define STRIP_QW 42 /* 4 macroblocks of MB_QW, the call 3, the copy 11 */
#define MB_QW 7

enum { C_Y, C_CBP, C_CBN, C_CRP, C_CRN, NCLUT };
static const u8 clut_block[NCLUT] = {4, 12, 16, 20, 24};

/* The IPU's arithmetic (docs/ipu.md, tests/ps2/ipu.c): products in 1/128,
   their magnitude's lower 6 bits dropped. */
static int down(int v) { return v < 0 ? -(-v & ~0x3F) : v & ~0x3F; }
static u32 clip8(int v) { return (u32)(v < 0 ? 0 : v > 255 ? 255 : v); }
static u32 mag(int v) { return clip8(((v < 0 ? -v : v) + 64) >> 7); }
static u32 rgb(u32 r, u32 g, u32 b) { return 0x80000000u | b << 16 | g << 8 | r; }

static void make_cluts(u32 *clut) {
  for (int i = 0; i < 256; i++) {
    int c1 = i - 128;
    int y3 = (0x95 * (i - 16)) & ~0x3F;
    int cr4 = down(0xCC * c1), cr5 = down(0x68 * c1); /* R + cr4, G - cr5 */
    int cb4 = down(0x32 * c1), cb5 = down(0x102 * c1); /* G - cb4, B + cb5 */
    u32 y = clip8((y3 + 64) >> 7), v[NCLUT];
    v[C_Y] = rgb(y, y, y);
    v[C_CBP] = rgb(0, cb4 < 0 ? mag(cb4) : 0, cb5 > 0 ? mag(cb5) : 0);
    v[C_CBN] = rgb(0, cb4 > 0 ? mag(cb4) : 0, cb5 < 0 ? mag(cb5) : 0);
    v[C_CRP] = rgb(cr4 > 0 ? mag(cr4) : 0, cr5 < 0 ? mag(cr5) : 0, 0);
    v[C_CRN] = rgb(cr4 < 0 ? mag(cr4) : 0, cr5 > 0 ? mag(cr5) : 0, 0);
    /* CSM1: bits 3 and 4 of the index swapped */
    u32 k = (u32)(i & 0xE7) | (u32)(i & 8) << 1 | (u32)(i & 16) >> 1;
    for (int c = 0; c < NCLUT; c++)
      clut[c * 256 + k] = v[c];
  }
}

struct gs {
  u32 pa, pb; /* work pages */
};

static u64 tex0_t8(const struct gs *g, int c) {
  return mx_gs_tex0(MX_GS_PAGE(g->pb), 2, MX_GS_PSM_T8, 6, 6, 1, 1) |
         MX_SET(GS_TEX0_CBP, MX_GS_PAGE(g->pb) + clut_block[c]) |
         MX_SET(GS_TEX0_CPSM, MX_GS_PSM_CT32) | MX_SET(GS_TEX0_CLD, 1);
}
static u64 tex0_strip(const struct gs *g) {
  return mx_gs_tex0(MX_GS_PAGE(g->pa), 1, MX_GS_PSM_CT32, 6, 5, 1, 1);
}

#define ADD mx_gs_alpha(0, 2, 2, 1, 128) /* Cs + Cd */
#define SUB mx_gs_alpha(1, 0, 2, 2, 128) /* Cd - Cs */

static u64 *ad(u64 *c, u32 reg, u64 v) { return mx_e_ad(c, reg, v); }
/* a textured sprite, context 1: alpha 0 draws over, else blends with it */
static u64 *sprite(u64 *c, u64 alpha, u32 x0, u32 y0, u32 x1, u32 y1, u32 u0, u32 v0, u32 u1,
                   u32 v1) {
  if (alpha)
    c = ad(c, MX_GS_REG_ALPHA_1, alpha);
  c = ad(c, MX_GS_REG_PRIM, mx_gs_prim(MX_GS_PRIM_SPRITE, 0, 1, 0, alpha != 0, 0, 1, 0, 0));
  c = ad(c, MX_GS_REG_UV, mx_gs_uv(u0 << 4, v0 << 4));
  c = ad(c, MX_GS_REG_XYZ2, mx_gs_xyz(x0 << 4, y0 << 4, 0));
  c = ad(c, MX_GS_REG_UV, mx_gs_uv(u1 << 4, v1 << 4));
  return ad(c, MX_GS_REG_XYZ2, mx_gs_xyz(x1 << 4, y1 << 4, 0));
}

/* The passes of a strip, the same for all: a sub-chain (ret tag, then one
   A+D packet). */
static u64 *passes(u64 *c, const struct gs *g) {
  u64 *tag = c;
  c += 4; /* the ret tag and the GIF tag, written at the end */
  const u32 cw = 8 * N, pos = 0, neg = cw, cy = 32, cr = 33; /* chroma rows: every other one */
  c = ad(c, MX_GS_REG_DTHE, 0); /* DTHE dithers CT32 too: only for the copy */
  c = ad(c, MX_GS_REG_FRAME_1, mx_gs_frame(g->pa, 1, MX_GS_PSM_CT32, 0));
  c = ad(c, MX_GS_REG_SCISSOR_1, mx_gs_scissor(0, SW - 1, 0, 23));
  /* the chroma: neg = Cb- + Cr- - Cb+ - Cr+, pos = Cb+ + Cr+ - Cb- - Cr-,
     the adds first: the clamp at 0 is then the clamp of the sum */
  c = ad(c, MX_GS_REG_TEX0_1, tex0_t8(g, C_CBN));
  c = sprite(c, 0, neg, 16, neg + cw, 24, 0, cy, cw, cy + 16);
  c = ad(c, MX_GS_REG_TEX0_1, tex0_t8(g, C_CRN));
  c = sprite(c, ADD, neg, 16, neg + cw, 24, 0, cr, cw, cr + 16);
  c = ad(c, MX_GS_REG_TEX0_1, tex0_t8(g, C_CBP));
  c = sprite(c, 0, pos, 16, pos + cw, 24, 0, cy, cw, cy + 16);
  c = sprite(c, SUB, neg, 16, neg + cw, 24, 0, cy, cw, cy + 16);
  c = ad(c, MX_GS_REG_TEX0_1, tex0_t8(g, C_CRP));
  c = sprite(c, ADD, pos, 16, pos + cw, 24, 0, cr, cw, cr + 16);
  c = sprite(c, SUB, neg, 16, neg + cw, 24, 0, cr, cw, cr + 16);
  c = ad(c, MX_GS_REG_TEX0_1, tex0_t8(g, C_CBN));
  c = sprite(c, SUB, pos, 16, pos + cw, 24, 0, cy, cw, cy + 16);
  c = ad(c, MX_GS_REG_TEX0_1, tex0_t8(g, C_CRN));
  c = sprite(c, SUB, pos, 16, pos + cw, 24, 0, cr, cw, cr + 16);
  /* Y: each macroblock's halves, every other texture row */
  c = ad(c, MX_GS_REG_TEX0_1, tex0_t8(g, C_Y));
  for (u32 i = 0; i < N; i++)
    for (u32 h = 0; h < 2; h++)
      c = sprite(c, 0, 16 * i + 8 * h, 0, 16 * i + 8 * h + 8, 16, 8 * i, h, 8 * i + 8, h + 32);
  /* - neg, + pos at twice the size, point sampled: a chroma sample for
     2 x 2 pixels, as the IPU does */
  c = ad(c, MX_GS_REG_TEXFLUSH, 0);
  c = ad(c, MX_GS_REG_TEX0_1, tex0_strip(g));
  c = sprite(c, SUB, 0, 0, SW, 16, neg, 16, neg + cw, 24);
  c = sprite(c, ADD, 0, 0, SW, 16, pos, 16, pos + cw, 24);
  c = ad(c, MX_GS_REG_TEXFLUSH, 0);
  u32 n = (u32)(c - tag) / 2 - 2;
  mx_e_ad_tag(mx_e_ret(tag, n + 1, 0, 0), n, 0);
  return c;
}

u32 mx_mbshow_chain(u64 *tags, u32 mbw, u32 mbh, const void *mbs, u32 dbp, u32 dbw, u32 psm,
                    u32 x, u32 y, u32 work, u32 end_id) {
  const struct gs g = {work, work + 1};
  u32 strips_row = (mbw + N - 1) / N;
  /* first a jump over the passes and the CLUTs' data to the set-up: a
     caller's chain goes on after the end (end_id MX_TAG_CNT) */
  u64 *seg = tags + 2;
  u64 *cluts = passes(seg, &g);
  make_cluts((u32 *)cluts);
  u64 *c = cluts + NCLUT * 128, *start = c;
  mx_e_next(tags, start, 0, 0, 0);

  /* the set-up */
  static const int dm[4][4] = {{-4, 2, -3, 3}, {0, -2, 1, -1}, {-3, 3, -4, 2}, {1, -1, 0, -2}};
  u64 dimx = 0;
  for (int r = 0; r < 4; r++)
    for (int k = 0; k < 4; k++)
      dimx |= (u64)(dm[r][k] & 7) << (r * 16 + k * 4);
  u64 *first = c;
  c = mx_e_cnt(c, 0, 0, 0);
  c = mx_e_ad_tag(c, 10, 0);
  c = ad(c, MX_GS_REG_CLAMP_1, 0);
  c = ad(c, MX_GS_REG_FBA_1, 0);
  c = ad(c, MX_GS_REG_PABE, 0);
  c = ad(c, MX_GS_REG_ZBUF_1, mx_gs_zbuf(g.pa, MX_GS_PSM_Z24, 1));
  c = ad(c, MX_GS_REG_XYOFFSET_1, mx_gs_xyoffset(0, 0));
  c = ad(c, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1));
  c = ad(c, MX_GS_REG_TEX1_1, mx_gs_tex1(0, 0, 0, 0, 0, 0, 0));
  c = ad(c, MX_GS_REG_PRMODECONT, 1);
  c = ad(c, MX_GS_REG_COLCLAMP, 1);
  c = ad(c, MX_GS_REG_DIMX, dimx);
  mx_e_close(first, c);

  for (u32 k = 0; k < NCLUT; k++) {
    u64 *t = c;
    c = mx_e_cnt(c, 0, 0, 0);
    c = mx_e_ad_tag(c, 4, 0);
    c = ad(c, MX_GS_REG_BITBLTBUF,
           mx_gs_bitbltbuf(0, 0, 0, MX_GS_PAGE(g.pb) + clut_block[k], 1, MX_GS_PSM_CT32));
    c = ad(c, MX_GS_REG_TRXPOS, mx_gs_trxpos(0, 0, 0, 0, 0));
    c = ad(c, MX_GS_REG_TRXREG, mx_gs_trxreg(16, 16));
    c = ad(c, MX_GS_REG_TRXDIR, 0);
    c = mx_e_giftag(c, 64, 0, -1, MX_GIF_FLG_IMAGE, 0, 0);
    mx_e_close(t, c);
    c = mx_e_ref(c, cluts + k * 128, 64, 0, 0);
  }
  u64 *t = c;
  c = mx_e_cnt(c, 0, 0, 0);
  c = mx_e_ad_tag(c, 3, 0);
  c = ad(c, MX_GS_REG_TEXFLUSH, 0);
  c = ad(c, MX_GS_REG_BITBLTBUF, mx_gs_bitbltbuf(0, 0, 0, MX_GS_PAGE(g.pb), 2, MX_GS_PSM_T8));
  c = ad(c, MX_GS_REG_TRXREG, mx_gs_trxreg(8, 48));
  mx_e_close(t, c);
  tags[1] = (u64)(c - tags) / 2; /* the first strip, for mx_mbshow_source */

  /* the strips */
  int dither = psm == MX_GS_PSM_CT16 || psm == MX_GS_PSM_CT16S;
  for (u32 row = 0; row < mbh; row++)
    for (u32 s = 0; s < strips_row; s++) {
      u32 n = mbw - s * N < N ? mbw - s * N : N;
      for (u32 j = 0; j < N; j++) {
        c = mx_e_cnt(c, 4, 0, 0);
        c = mx_e_ad_tag(c, 2, 0);
        c = ad(c, MX_GS_REG_TRXPOS, mx_gs_trxpos(0, 0, 8 * j, 0, 0));
        c = ad(c, MX_GS_REG_TRXDIR, 0);
        c = mx_e_giftag(c, 24, 0, -1, MX_GIF_FLG_IMAGE, 0, 0);
        c = mx_e_tag(c, MX_TAG_REF, 16, MX_PADDR_NONE, 0, 0); /* Y, chroma: mx_mbshow_source */
        c = mx_e_tag(c, MX_TAG_REF, 8, MX_PADDR_NONE, 0, 0);
      }
      c = mx_e_call(c, seg, 2, 0, 0);
      c = mx_e_ad_tag(c, 1, 0);
      c = ad(c, MX_GS_REG_TEXFLUSH, 0);
      u32 x0 = x + s * SW, y0 = y + row * 16;
      c = mx_e_cnt(c, 10, 0, 0);
      c = mx_e_ad_tag(c, 9, 0);
      c = ad(c, MX_GS_REG_FRAME_1, mx_gs_frame(dbp / 32, dbw, psm, 0));
      c = ad(c, MX_GS_REG_SCISSOR_1, mx_gs_scissor(x0, x0 + n * 16 - 1, y0, y0 + 15));
      c = ad(c, MX_GS_REG_TEX0_1, tex0_strip(&g));
      c = ad(c, MX_GS_REG_DTHE, (u64)dither);
      c = ad(c, MX_GS_REG_PRIM, mx_gs_prim(MX_GS_PRIM_SPRITE, 0, 1, 0, 0, 0, 1, 0, 0));
      c = ad(c, MX_GS_REG_UV, mx_gs_uv(0, 0));
      c = ad(c, MX_GS_REG_XYZ2, mx_gs_xyz(x0 << 4, y0 << 4, 0));
      /* always the whole strip, the scissor cuts it: on the PS2 a 48 wide
         sprite with 48 texels stepped one texel short at its start */
      c = ad(c, MX_GS_REG_UV, mx_gs_uv(SW << 4, 16 << 4));
      c = ad(c, MX_GS_REG_XYZ2, mx_gs_xyz((x0 + SW) << 4, (y0 + 16) << 4, 0));
    }
  c = mx_e_tag(c, end_id, 2, MX_PADDR_NONE, 0, 0);
  c = mx_e_ad_tag(c, 1, 1);
  c = ad(c, MX_GS_REG_TEXFLUSH, 0);
  if (c > tags + 2 * MX_MBSHOW_QW(mbw, mbh))
    return 0; /* MX_MBSHOW_QW is too small: written past it */
  mx_dcache_writeback(tags, (u32)((u8 *)c - (u8 *)tags));
  mx_mbshow_source(tags, mbw, mbh, mbs);
  return (u32)(c - tags) / 2;
}

void mx_mbshow_source(u64 *tags, u32 mbw, u32 mbh, const void *mbs) {
  u32 strips_row = (mbw + N - 1) / N;
  /* written past the cache: the DMAC reads the chain */
  volatile u64 *t = MX_UNCACHED(tags) + 2 * tags[1];
  mx_paddr pa = mx_paddr_range(mbs, MX_VPIC_BYTES(mbw, mbh));
  for (u32 row = 0; row < mbh; row++)
    for (u32 s = 0; s < strips_row; s++) {
      for (u32 j = 0; j < N; j++) {
        /* past the row's end: its last macroblock again */
        u32 col = s * N + j < mbw ? s * N + j : mbw - 1;
        t[2 * (MB_QW * j + 5)] =
            mx_dmatag(MX_TAG_REF, 16, mx_paddr_add(pa, mx_vpic_y(mbw, mbh, col, row * 16)), 0);
        t[2 * (MB_QW * j + 6)] =
            mx_dmatag(MX_TAG_REF, 8, mx_paddr_add(pa, mx_vpic_c(mbw, mbh, col, row * 8)), 0);
      }
      t += 2 * STRIP_QW;
    }
}
