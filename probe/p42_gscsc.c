/* The colour conversion of RAW8 macroblocks (the IPU's CSC input) on the
   GS, with CLUTs and blending: is it right, and how fast is it for a
   1920 x 1088 picture?

   A strip of N macroblocks at a time:
     upload   the macroblocks' Y (16 x 16) and Cb + Cr (8 x 16) as T8
     chroma   at 8 x 8 a macroblock, two CT32 buffers: pos = the chroma's
              terms where they add, neg = where they subtract, each the
              clamped sum: pos = max(0, P - N), neg = max(0, N - P), with
              P / N the positive / negative terms of Cb and Cr (CLUTs Cb+,
              Cb-, Cr+, Cr-, blended with add and subtract, COLCLAMP)
     strip    Y through its CLUT (1.164 (Y - 16)), - neg, + pos, both at
              twice the size: in each colour only one of pos / neg is not
              0, so the clamps of the GS give the clamp of the sum
     copy     the CT32 strip into a CT16 buffer, dithered (DTHE)
   Compared with the IPU's CSC of the same macroblocks (RGB32), and timed
   for a whole picture (68 rows of 120 macroblocks).

   GS memory for N = 4: the strip with pos and neg (64 x 24 CT32) in one
   page, the T8 texture (64 x 24) and the five CLUTs in a second one: the
   two pages a 1920 x 1088 CT16 picture leaves free.

   Found on the way (SCPH-90006):
   - DTHE dithers CT32 too: DIMX is added in every pass (8 bits, no
     truncation). Dither only the copy.
   - The copy as the only context 2 primitive (FRAME_2 the CT16 buffer)
     after the context 1 passes lost pixels at its start (rows 0-1 of a
     strip, some strips): those pixels kept what was there. In context 1
     (FRAME_1 and SCISSOR_1 written for it, back for the passes) every
     pixel is right. TEXFLUSH, TEX0 again or a delay did not help. */

#include <mx/ipu.h>
#include <mx/mx.h>

static int t_fail;
#define CHECK(c) ((c) ? (void)0 : (void)(mx_printf("FAIL %d: %s\n", __LINE__, #c), t_fail++))
#define CHECK_EQ(a, b) CHECK((a) == (b))

#ifndef N
#define N 4 /* macroblocks a strip */
#endif
#define ROW 120 /* macroblocks a row at 1920 */
#define ROWS 68
#define STRIPS (ROW / N)
#define SW (16 * N)        /* strip width */
#define FBW ((SW + 63) / 64) /* CT32 strip buffer, 64-pixel units */
#define TBW8 ((FBW + 1) & ~1u) /* T8 buffer: a multiple of 128 texels */

static u8 raw8[ROW * 384] MX_IRQ_BSS MX_ALIGNED(64);
static u32 ipu32[ROW * 256] MX_IRQ_BSS MX_ALIGNED(64);
static u16 ipu16[ROW * 256] MX_IRQ_BSS MX_ALIGNED(64);
static u32 back[SW * 16] MX_IRQ_BSS MX_ALIGNED(64);
static u16 back16[1920 * 16] MX_IRQ_BSS MX_ALIGNED(64);
static u32 clut[5][256] MX_IRQ_BSS MX_ALIGNED(64);
static u32 seg[2048] MX_IRQ_BSS MX_ALIGNED(64);
static u32 chain[STRIPS * (N * 96 + 128) + 1024] MX_IRQ_BSS MX_ALIGNED(64);
static u32 pk[4096] MX_IRQ_BSS MX_ALIGNED(64);

enum { C_Y, C_CBP, C_CBN, C_CRP, C_CRN };

static u32 pa, pb, pc, pd; /* pages: strip, T8 (+ CLUTs for N = 4), CLUTs, CT16 */
static u32 tbp8, cbp[5];

/* ---- the IPU's arithmetic (tests/ps2/ipu.c) ------------------------------- */

static int down(int v) { return v < 0 ? -(-v & ~0x3F) : v & ~0x3F; }
static u32 clip8(int v) { return (u32)(v < 0 ? 0 : v > 255 ? 255 : v); }
/* a term in 1/128 to whole units, rounded to nearest */
static u32 mag(int v) { return (u32)((v < 0 ? -v : v) + 64) >> 7; }
static u32 rgb(u32 r, u32 g, u32 b) { return 0x80000000u | b << 16 | g << 8 | r; }

static void make_cluts(void) {
  for (int i = 0; i < 256; i++) {
    int c1 = i - 128;
    int y3 = (0x95 * (i - 16)) & ~0x3F;
    int cr4 = down(0xCC * c1), cr5 = down(0x68 * c1); /* R + cr4, G - cr5 */
    int cb4 = down(0x32 * c1), cb5 = down(0x102 * c1); /* G - cb4, B + cb5 */
    u32 y = clip8((y3 + 64) >> 7);
    u32 v[5];
    v[C_Y] = rgb(y, y, y);
    v[C_CBP] = rgb(0, cb4 < 0 ? clip8(mag(cb4)) : 0, cb5 > 0 ? clip8(mag(cb5)) : 0);
    v[C_CBN] = rgb(0, cb4 > 0 ? clip8(mag(cb4)) : 0, cb5 < 0 ? clip8(mag(cb5)) : 0);
    v[C_CRP] = rgb(cr4 > 0 ? clip8(mag(cr4)) : 0, cr5 < 0 ? clip8(mag(cr5)) : 0, 0);
    v[C_CRN] = rgb(cr4 < 0 ? clip8(mag(cr4)) : 0, cr5 > 0 ? clip8(mag(cr5)) : 0, 0);
    /* CSM1: bits 3 and 4 of the index swapped */
    u32 k = (u32)(i & 0xE7) | (u32)(i & 8) << 1 | (u32)(i & 16) >> 1;
    for (int c = 0; c < 5; c++)
      clut[c][k] = v[c];
  }
  mx_dcache_writeback(clut, sizeof clut);
}

/* ---- test pictures ------------------------------------------------------- */

static u32 seed;
static u32 rnd(void) {
  seed = seed * 1103515245u + 12345u;
  return seed >> 16;
}
/* kind 0: Y 16-235, Cb/Cr 16-240 (the legal range); 1: 0-255; 2: smooth
   gradients in the legal range (as in a picture) */
static void make_row(int kind) {
  seed = 1 + (u32)kind * 7919;
  for (int m = 0; m < ROW; m++) {
    u8 *r = raw8 + m * 384;
    for (int i = 0; i < 384; i++) {
      u32 v;
      if (kind == 0)
        v = i < 256 ? 16 + rnd() % 220 : 16 + rnd() % 225;
      else if (kind == 1)
        v = rnd() & 255;
      else if (i < 256)
        v = 16 + ((m * 16 + (i & 15)) * 219 / (ROW * 16) + (i >> 4) * 3) % 220;
      else
        v = 16 + (u32)(m * 2 + (i & 7) * 5 + ((i >> 3) & 7) * 3 + (i >= 320) * 90) % 225;
      r[i] = (u8)v;
    }
  }
  mx_dcache_writeback(raw8, sizeof raw8);
}

/* ---- GS packets ---------------------------------------------------------- */

static u64 tex0_t8(int c) {
  return mx_gs_tex0(tbp8, TBW8, MX_GS_PSM_T8, 10, 5, 1, 1) | MX_SET(GS_TEX0_CBP, cbp[c]) |
         MX_SET(GS_TEX0_CPSM, MX_GS_PSM_CT32) | MX_SET(GS_TEX0_CLD, 1);
}
static u64 tex0_strip(void) {
  return mx_gs_tex0(MX_GS_PAGE(pa), FBW, MX_GS_PSM_CT32, 10, 5, 1, 1);
}

#define ADD mx_gs_alpha(0, 2, 2, 1, 128) /* Cs + Cd */
#define SUB mx_gs_alpha(1, 0, 2, 2, 128) /* Cd - Cs */

/* a textured sprite, context 1; alpha: 0 replace, else the ALPHA value */
static void sprite(struct mx_pkt *p, u64 alpha, u32 x0, u32 y0, u32 x1, u32 y1, u32 u0, u32 v0,
                   u32 u1, u32 v1) {
  mx_pkt_ad_begin(p, alpha ? 6 : 5, 0);
  if (alpha)
    mx_pkt_ad(p, MX_GS_REG_ALPHA_1, alpha);
  mx_pkt_ad(p, MX_GS_REG_PRIM,
            mx_gs_prim(MX_GS_PRIM_SPRITE, 0, 1, 0, alpha != 0, 0, 1, 0, 0));
  mx_pkt_ad(p, MX_GS_REG_UV, mx_gs_uv(u0 << 4, v0 << 4));
  mx_pkt_ad(p, MX_GS_REG_XYZ2, mx_gs_xyz(x0 << 4, y0 << 4, 0));
  mx_pkt_ad(p, MX_GS_REG_UV, mx_gs_uv(u1 << 4, v1 << 4));
  mx_pkt_ad(p, MX_GS_REG_XYZ2, mx_gs_xyz(x1 << 4, y1 << 4, 0));
}
static void tex(struct mx_pkt *p, u64 t) {
  mx_pkt_ad_begin(p, 1, 0);
  mx_pkt_ad(p, MX_GS_REG_TEX0_1, t);
}
static void flush(struct mx_pkt *p) {
  mx_pkt_ad_begin(p, 1, 0);
  mx_pkt_ad(p, MX_GS_REG_TEXFLUSH, 0);
}

/* The passes of a strip, the same for every strip: a sub-chain.
   T8: Y at (0, 0) SW x 16, Cb at (0, 16) 8N x 8, Cr at (8N, 16).
   Strip page: the strip (0, 0) SW x 16, pos at (0, 16), neg at (8N, 16). */
static void build_seg(void) {
  struct mx_pkt p;
  mx_pkt_begin(&p, seg, sizeof seg, 0);
  mx_pkt_ret(&p, 0, 0);
  /* back from the copy: no dither, the strip page */
  mx_pkt_ad_begin(&p, 3, 0);
  mx_pkt_ad(&p, MX_GS_REG_DTHE, 0);
  mx_pkt_ad(&p, MX_GS_REG_FRAME_1, mx_gs_frame(pa, FBW, MX_GS_PSM_CT32, 0));
  mx_pkt_ad(&p, MX_GS_REG_SCISSOR_1, mx_gs_scissor(0, SW - 1, 0, 23));
  const u32 cw = 8 * N, cb = 0, cr = cw, pos = 0, neg = cw;
  /* the chroma: neg = Cb- + Cr- - Cb+ - Cr+, pos = Cb+ + Cr+ - Cb- - Cr-
     (adds first, then the subtractions: the clamp at 0 is the clamp of the
     sum); six CLUT loads */
  tex(&p, tex0_t8(C_CBN));
  sprite(&p, 0, neg, 16, neg + cw, 24, cb, 16, cb + cw, 24);
  tex(&p, tex0_t8(C_CRN));
  sprite(&p, ADD, neg, 16, neg + cw, 24, cr, 16, cr + cw, 24);
  tex(&p, tex0_t8(C_CBP));
  sprite(&p, 0, pos, 16, pos + cw, 24, cb, 16, cb + cw, 24);
  sprite(&p, SUB, neg, 16, neg + cw, 24, cb, 16, cb + cw, 24);
  tex(&p, tex0_t8(C_CRP));
  sprite(&p, ADD, pos, 16, pos + cw, 24, cr, 16, cr + cw, 24);
  sprite(&p, SUB, neg, 16, neg + cw, 24, cr, 16, cr + cw, 24);
  tex(&p, tex0_t8(C_CBN));
  sprite(&p, SUB, pos, 16, pos + cw, 24, cb, 16, cb + cw, 24);
  tex(&p, tex0_t8(C_CRN));
  sprite(&p, SUB, pos, 16, pos + cw, 24, cr, 16, cr + cw, 24);
  /* the strip: Y, - neg, + pos (pos and neg at twice the size, point
     sampled: each chroma sample for 2 x 2 pixels, as the IPU does) */
  tex(&p, tex0_t8(C_Y));
  sprite(&p, 0, 0, 0, SW, 16, 0, 0, SW, 16);
  flush(&p);
  tex(&p, tex0_strip());
  sprite(&p, SUB, 0, 0, SW, 16, neg, 16, neg + cw, 24);
  sprite(&p, ADD, 0, 0, SW, 16, pos, 16, pos + cw, 24);
  flush(&p);
  CHECK(mx_pkt_finish(&p) > 0);
  mx_pkt_writeback(&p);
}

static void env(struct mx_pkt *p) {
  /* DIMX: the usual 4 x 4 matrix (-4 .. 3) */
  static const int dm[4][4] = {{-4, 2, -3, 3}, {0, -2, 1, -1}, {-3, 3, -4, 2}, {1, -1, 0, -2}};
  u64 dimx = 0;
  for (int y = 0; y < 4; y++)
    for (int x = 0; x < 4; x++)
      dimx |= (u64)(dm[y][x] & 7) << (y * 16 + x * 4);
  mx_pkt_ad_begin(p, 11, 0);
  mx_pkt_ad(p, MX_GS_REG_CLAMP_1, 0);
  mx_pkt_ad(p, MX_GS_REG_FBA_1, 0);
  mx_pkt_ad(p, MX_GS_REG_PABE, 0);
  mx_pkt_ad(p, MX_GS_REG_ZBUF_1, mx_gs_zbuf(pa, MX_GS_PSM_Z24, 1));
  mx_pkt_ad(p, MX_GS_REG_XYOFFSET_1, mx_gs_xyoffset(0, 0));
  mx_pkt_ad(p, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1));
  mx_pkt_ad(p, MX_GS_REG_TEX1_1, mx_gs_tex1(0, 0, 0, 0, 0, 0, 0));
  mx_pkt_ad(p, MX_GS_REG_PRMODECONT, 1);
  mx_pkt_ad(p, MX_GS_REG_COLCLAMP, 1);
  mx_pkt_ad(p, MX_GS_REG_DIMX, dimx);
  mx_pkt_ad(p, MX_GS_REG_DTHE, 0);
}

/* the macroblocks s * N .. into the T8 texture: Y 16 x 16 at (16i, 0), Cb
   8 x 8 at (8i, 16), Cr at (8N + 8i, 16) */
static void upload(struct mx_pkt *p, u32 s) {
  mx_pkt_ad_begin(p, 1, 0);
  mx_pkt_ad(p, MX_GS_REG_BITBLTBUF, mx_gs_bitbltbuf(0, 0, 0, tbp8, TBW8, MX_GS_PSM_T8));
  for (u32 i = 0; i < N; i++) {
    const u8 *m = raw8 + (s * N + i) * 384;
    for (u32 k = 0; k < 3; k++) {
      u32 w = k ? 8 : 16, x = k ? 8 * i + (k - 1) * 8 * N : 16 * i, y = k ? 16 : 0;
      mx_pkt_ad_begin(p, 3, 0);
      mx_pkt_ad(p, MX_GS_REG_TRXPOS, mx_gs_trxpos(0, 0, x, y, 0));
      mx_pkt_ad(p, MX_GS_REG_TRXREG, mx_gs_trxreg(w, w));
      mx_pkt_ad(p, MX_GS_REG_TRXDIR, 0);
      mx_pkt_giftag(p, w * w / 16, 0, -1, MX_GIF_FLG_IMAGE, 0, 0);
      mx_pkt_ref(p, m + (k ? 256 + (k - 1) * 64 : 0), w * w / 16, 0, 0);
      mx_pkt_cnt(p, 0, 0);
    }
  }
  flush(p);
}

/* the strip into the CT16 buffer at strip s, dithered; context 1 */
static void copy(struct mx_pkt *p, u32 s) {
  mx_pkt_ad_begin(p, 9, 0);
  mx_pkt_ad(p, MX_GS_REG_FRAME_1, mx_gs_frame(pd, 30, MX_GS_PSM_CT16, 0));
  mx_pkt_ad(p, MX_GS_REG_SCISSOR_1, mx_gs_scissor(0, 1919, 0, 15));
  mx_pkt_ad(p, MX_GS_REG_TEX0_1, tex0_strip());
  mx_pkt_ad(p, MX_GS_REG_DTHE, 1);
  mx_pkt_ad(p, MX_GS_REG_PRIM, mx_gs_prim(MX_GS_PRIM_SPRITE, 0, 1, 0, 0, 0, 1, 0, 0));
  mx_pkt_ad(p, MX_GS_REG_UV, mx_gs_uv(0, 0));
  mx_pkt_ad(p, MX_GS_REG_XYZ2, mx_gs_xyz(s * SW << 4, 0, 0));
  mx_pkt_ad(p, MX_GS_REG_UV, mx_gs_uv(SW << 4, 16 << 4));
  mx_pkt_ad(p, MX_GS_REG_XYZ2, mx_gs_xyz((s + 1) * SW << 4, 16 << 4, 0));
}

static void send(struct mx_pkt *p) {
  mx_gs_finish_ad(p);
  mx_pkt_end(p, 0, 0);
  CHECK(mx_pkt_finish(p) > 0);
  mx_pkt_writeback(p);
  u32 f0 = mx_gs.finish;
  mx_gs_send(mx_pkt_start(p));
  CHECK(mx_gs_wait_finish(f0, 1) == 0);
}

/* strips s0 .. s1 - 1; parts: 1 upload, 2 passes, 4 copy */
static void build(struct mx_pkt *p, void *buf, u32 bytes, u32 parts, u32 s0, u32 s1) {
  mx_pkt_begin(p, buf, bytes, 0);
  mx_pkt_cnt(p, 0, 0);
  env(p);
  for (u32 s = s0; s < s1; s++) {
    if (parts & 1)
      upload(p, s);
    if (parts & 2) {
      mx_pkt_call(p, seg, 0, 0);
      mx_pkt_cnt(p, 0, 0);
    }
    if (parts & 4)
      copy(p, s);
  }
}

/* ---- checks --------------------------------------------------------------- */

static u32 absd(u32 a, u32 b) { return a > b ? a - b : b - a; }

static void check(int kind) {
  static const char *name[3] = {"legal range", "0-255", "gradients"};
  make_row(kind);
  CHECK_EQ(mx_ipu_csc(raw8, ROW, 0, ipu32), ROW);
  mx_dcache_invalidate(ipu32, sizeof ipu32);
  CHECK_EQ(mx_ipu_csc(raw8, ROW, MX_IPU_RGB16 | MX_IPU_DITHER, ipu16), ROW);
  mx_dcache_invalidate(ipu16, sizeof ipu16);
  /* each strip's CT32 against the IPU's RGB32 */
  u32 hist[5] = {0}, worst = 0, sum = 0, n = 0;
  for (u32 s = 0; s < STRIPS; s++) {
    struct mx_pkt p;
    build(&p, pk, sizeof pk, 3, s, s + 1);
    send(&p);
    CHECK_EQ(mx_gs_download(back, MX_GS_PAGE(pa), FBW, MX_GS_PSM_CT32, 0, 0, SW, 16), 0);
    for (u32 y = 0; y < 16; y++)
      for (u32 x = 0; x < SW; x++) {
        u32 got = back[y * SW + x], mb = s * N + x / 16;
        u32 want = ipu32[mb * 256 + y * 16 + x % 16];
        for (int c = 0; c < 24; c += 8) {
          u32 a = absd(got >> c & 255, want >> c & 255);
          if (a > worst) {
            const u8 *m = raw8 + mb * 384;
            u32 ci = (y / 2) * 8 + (x % 16) / 2;
            mx_printf("  %s: Y %u Cb %u Cr %u: GS %06x, IPU %06x\n", name[kind],
                      m[y * 16 + x % 16], m[256 + ci], m[320 + ci], got & 0xFFFFFF,
                      want & 0xFFFFFF);
            worst = a;
          }
          hist[a > 4 ? 4 : a]++;
          sum += a;
          n++;
        }
      }
  }
  mx_printf("gscsc %s CT32: largest %u, mean %u/1000; 0: %u 1: %u 2: %u 3: %u >3: %u\n",
            name[kind], worst, sum * 1000 / n, hist[0], hist[1], hist[2], hist[3], hist[4]);
  /* the whole row's dithered CT16 against the IPU's RGB16 with dither (another
     matrix) and RGB32's upper 5 bits */
  struct mx_pkt p;
  build(&p, chain, sizeof chain, 7, 0, STRIPS);
  send(&p);
  CHECK_EQ(mx_gs_download(back16, MX_GS_PAGE(pd), 30, MX_GS_PSM_CT16, 0, 0, 1920, 16), 0);
  u32 w16 = 0, s16 = 0, w32 = 0, n16 = 0;
  for (u32 y = 0; y < 16; y++)
    for (u32 x = 0; x < 1920; x++) {
      u32 got = back16[y * 1920 + x], i = (x / 16) * 256 + y * 16 + x % 16;
      for (int c = 0; c < 3; c++) {
        u32 g = got >> (5 * c) & 31, a = absd(g, ipu16[i] >> (5 * c) & 31);
        u32 b = absd(g, ipu32[i] >> (8 * c + 3) & 31);
        w16 = a > w16 ? a : w16;
        w32 = b > w32 ? b : w32;
        s16 += a;
        n16++;
      }
    }
  mx_printf("gscsc %s CT16: against the IPU's RGB16 largest %u, mean %u/1000; against RGB32 "
            "largest %u\n",
            name[kind], w16, s16 * 1000 / n16, w32);
  if (kind != 1)
    CHECK(worst <= 1 && w32 <= 1);
}

static u32 timed(u32 parts) {
  struct mx_pkt p;
  build(&p, chain, sizeof chain, parts, 0, STRIPS);
  mx_gs_finish_ad(&p);
  mx_pkt_end(&p, 0, 0);
  CHECK(mx_pkt_finish(&p) > 0);
  mx_pkt_writeback(&p);
  u32 best = ~0u;
  for (int rep = 0; rep < 3; rep++) {
    u32 t0 = mx_count();
    for (int r = 0; r < ROWS; r++) {
      u32 f0 = mx_gs.finish;
      mx_gs_send(mx_pkt_start(&p));
      mx_gs_wait_finish(f0, 1);
    }
    u32 t = mx_count() - t0;
    best = t < best ? t : best;
  }
  return best;
}

int main(void) {
  mx_gs_init(640, 224);
  CHECK_EQ(mx_ipu_init(), 0);
  pa = mx_vram_alloc(FBW);      /* CT32 page: 64 x 32 */
  pb = mx_vram_alloc(TBW8 / 2); /* T8 page: 128 x 64 */
  pc = N <= 4 ? pb : mx_vram_alloc(1);
  pd = mx_vram_alloc(30); /* CT16 1920 x 16 (page 64 x 64) */
  CHECK(pa != ~0u && pb != ~0u && pc != ~0u && pd != ~0u);
  tbp8 = MX_GS_PAGE(pb);
  /* T8 rows 0-23 of 64 wide take blocks 0-7 of its page; the CLUTs (16 x 16
     CT32, four blocks) after them */
  for (int c = 0; c < 5; c++)
    cbp[c] = MX_GS_PAGE(pc) + (N <= 4 ? 8 : 0) + 4 * (u32)c;
  mx_printf("gscsc: N %d, strip %u x 16, pages %u (strip) %u (T8) %u (CLUTs) %u (CT16)\n", N, SW,
            pa, pb, pc, pd);

  make_cluts();
  struct mx_pkt p;
  mx_pkt_begin(&p, pk, sizeof pk, 0);
  mx_pkt_cnt(&p, 0, 0);
  for (int c = 0; c < 5; c++)
    mx_gs_upload(&p, cbp[c], 1, MX_GS_PSM_CT32, 0, 0, 16, 16, clut[c]);
  send(&p);
  build_seg();

  for (int k = 0; k < 3; k++)
    check(k);

  u32 ms = 294912 / 100; /* mx_count in 1/100 ms */
  u32 all = timed(7), up = timed(1), passes = timed(2), cp = timed(4), up2 = timed(3);
  mx_printf("gscsc time a picture (%d x %d macroblocks), ms x 100: all %u; upload %u, passes %u, "
            "copy %u, upload + passes %u\n",
            ROW, ROWS, all / ms, up / ms, passes / ms, cp / ms, up2 / ms);
  mx_printf("gscsc: %s\n", t_fail ? "FAILED" : "done");
  MX_TEST_END(t_fail ? 1 : 0);
  return t_fail;
}
