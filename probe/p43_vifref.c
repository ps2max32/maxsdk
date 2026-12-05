/* Reference macroblocks into VU1 by the VIF (docs/video-pipeline.md, step 2
   of the pipeline: B pictures predicted on VU1). What it costs to bring a
   B macroblock's inputs into VU1 memory: for each of its two references
   the 16 x 16 Y block (17 x 17 with half pixels) and the 8 x 8 Cb and Cr
   blocks (9 x 9) at any place in a 1920 x 1088 frame of RAW8 macroblocks
   (the decoder's frames before <mx/vpic.h>), by REF tags of whole quadwords
   (the rows of up to 2 x 2 macroblocks), and BDEC's residual (RAW16, 384
   values). VU1 idle; EE cycles a macroblock, over 1020 macroblocks.

     a  random vectors, half pixels: UNPACK V4-8U (a byte a lane), residual V4-16
     b  a without the residual
     c  zero vectors (a reference is one macroblock): V4-8U, residual
     d  a's REF tags with UNPACK V4-32 (the bytes as they are: a quarter
        of the VU quadwords; what the VIF's widening costs)
     e  the residual alone
   Also the EE's time to build a macroblock's chain. */

#include <mx/mem.h>
#include <mx/mx.h>
#include <mx/vif.h>

#define MBW 120u
#define MBH 68u
#define FRAME (MBW * MBH * 384u)
#define NMB 1020u
#define TAGS_MB 32u /* quadwords of chain a macroblock at most */

static u8 *ref[2];
static s16 resid[64 * 384] MX_ALIGNED(64) MX_IRQ_BSS;
static u64 chain[NMB * TAGS_MB * 2] MX_ALIGNED(64) MX_IRQ_BSS;

static u32 seed = 7;
static u32 rnd(void) {
  seed = seed * 1103515245u + 12345u;
  return seed >> 8;
}

struct mb {
  u16 px, py;  /* the Y block's top left, pixels */
  u8 hx, hy;   /* half pixels */
};
static struct mb mbs[2][NMB];

/* the rows of a block: lines y0 .. y0 + n - 1 of plane rows of `lines`
   lines (16 for Y, 8 for chroma) and `bpl` bytes a line, in macroblock
   column c; qwords of whole lines (Y) or line pairs (chroma) */
static u64 *rows(u64 *c, const u8 *f, u32 col, u32 y0, u32 n, u32 lines, u32 bpl, u32 off,
                 u32 fmt, u32 *vu) {
  u32 per = 16 / bpl; /* lines a quadword */
  u32 l = y0;
  while (l < y0 + n) {
    u32 r = l / lines, l0 = l % lines, l1 = lines - 1; /* in this macroblock row */
    if (y0 + n - 1 < (r + 1) * lines)
      l1 = (y0 + n - 1) % lines;
    u32 q0 = l0 / per, q1 = l1 / per, qwc = q1 - q0 + 1;
    const u8 *a = f + (r * MBW + col) * 384u + off + q0 * 16;
    u32 num = fmt == MX_UNPACK_V4_32 ? qwc : qwc * 4;
    c = mx_e_ref(c, a, qwc, 0, mx_vif_unpack(fmt, *vu, num, MX_UNPACK_USN));
    *vu += num;
    l = (r + 1) * lines;
  }
  return c;
}

/* a reference block into VU memory from vu */
static u64 *block(u64 *c, const u8 *f, const struct mb *m, u32 fmt, u32 vu) {
  u32 cols = (m->px & 15) || m->hx ? 2 : 1;
  for (u32 k = 0; k < cols; k++)
    c = rows(c, f, m->px / 16 + k, m->py, 16 + m->hy, 16, 16, 0, fmt, &vu);
  u32 cx = m->px / 2, cy = m->py / 2;
  u32 ccols = (cx & 7) || m->hx ? 2 : 1;
  for (u32 p = 0; p < 2; p++)
    for (u32 k = 0; k < ccols; k++)
      c = rows(c, f, cx / 8 + k, cy, 8 + m->hy, 8, 8, 256 + 64 * p, fmt, &vu);
  return c;
}

/* The same block from a frame in columns: each 16 pixels wide column's Y
   lines one after the other (1088 x 16 bytes), then each column's chroma
   lines, Cb's 8 bytes and Cr's 8 in a quadword (544 x 16 bytes): a column
   of the block is one REF for Y and one for both chroma planes. */
#define COL_Y (1088u * 16u)
#define COL_C (544u * 16u)
static u64 *block_cols(u64 *c, const u8 *f, const struct mb *m, u32 fmt, u32 vu) {
  u32 cols = (m->px & 15) || m->hx ? 2 : 1, n = 16 + m->hy;
  for (u32 k = 0; k < cols; k++) {
    u32 num = fmt == MX_UNPACK_V4_32 ? n : n * 4;
    c = mx_e_ref(c, f + (m->px / 16 + k) * COL_Y + m->py * 16u, n, 0,
                 mx_vif_unpack(fmt, vu, num, MX_UNPACK_USN));
    vu += num;
  }
  u32 cx = m->px / 2, cy = m->py / 2, cn = 8 + m->hy;
  u32 ccols = (cx & 7) || m->hx ? 2 : 1;
  for (u32 k = 0; k < ccols; k++) {
    u32 num = fmt == MX_UNPACK_V4_32 ? cn : cn * 4;
    c = mx_e_ref(c, f + MBW * COL_Y + (cx / 8 + k) * COL_C + cy * 16u, cn, 0,
                 mx_vif_unpack(fmt, vu, num, MX_UNPACK_USN));
    vu += num;
  }
  return c;
}

static int cols_layout;

/* the chain of n macroblocks; parts 1: references, 2: the residual */
static u32 build(u32 n, int zero, u32 fmt, u32 parts) {
  u64 *c = chain;
  c = mx_e_cnt(c, 0, mx_vif_stcycl(1, 1), 0);
  for (u32 i = 0; i < n; i++) {
    if (parts & 1)
      for (u32 k = 0; k < 2; k++) {
        struct mb z = {(u16)(i % MBW * 16), (u16)(i / MBW % MBH * 16), 0, 0};
        c = (cols_layout ? block_cols : block)(c, ref[k], zero ? &z : &mbs[k][i], fmt, k * 216);
      }
    if (parts & 2)
      c = mx_e_ref(c, resid + (i % 64) * 384, 48, 0, mx_vif_unpack(MX_UNPACK_V4_16, 432, 96, 0));
  }
  c = mx_e_end(c, 0, 0, 0);
  return (u32)(c - chain) / 2;
}

static u32 run(const char *name, int zero, u32 fmt, u32 parts) {
  u32 t0 = mx_count();
  u32 qw = build(NMB, zero, fmt, parts);
  u32 tb = mx_count() - t0;
  mx_dcache_writeback(chain, qw * 16);
  u32 best = ~0u;
  for (int r = 0; r < 4; r++) {
    t0 = mx_count();
    mx_dma_chain(MX_CH_VIF1, chain, 1);
    if (mx_dma_wait(MX_CH_VIF1) < 0) {
      u32 tadr = MX_DMA_REG(MX_CH_VIF1, TADR), madr = MX_DMA_REG(MX_CH_VIF1, MADR);
      u32 at = (tadr - mx_paddr_of(chain).v) / 16;
      mx_printf("p43 stuck: STAT %08x CODE %08x NUM %u ERR %x TADR qw %u MADR %08x QWC %u\n",
                MX_R32(MX_VIF_VIF1_STAT), MX_R32(MX_VIF_VIF1_CODE), MX_R32(MX_VIF_VIF1_NUM),
                MX_R32(MX_VIF_VIF1_ERR), at, madr, MX_DMA_REG(MX_CH_VIF1, QWC));
      for (u32 q = at > 2 ? at - 2 : 0; q <= at; q++)
        mx_printf("p43   tag %u: %08x %08x %08x %08x\n", q, (u32)chain[2 * q], (u32)(chain[2 * q] >> 32),
                  (u32)chain[2 * q + 1], (u32)(chain[2 * q + 1] >> 32));
      MX_TEST_END(1);
      return 0;
    }
    u32 t = mx_count() - t0;
    if (t < best)
      best = t;
  }
  mx_printf("p43 %s: %u EE cycles a macroblock (%u.%02u us; a 1080 picture %u ms), the chain %u "
            "qw a macroblock, built in %u cycles\n",
            name, best / NMB, best / NMB * 100 / 294 / 100, best / NMB * 100 / 294 % 100,
            best / NMB * (MBW * MBH) / 294000, qw / NMB, tb / NMB);
  return best / NMB;
}

int main(void) {
  mx_vif_reset(1);
  for (int k = 0; k < 2; k++) {
    ref[k] = mx_dma_alloc(FRAME);
    if (!ref[k]) {
      mx_printf("p43: no memory\n");
      MX_TEST_END(1);
      return 1;
    }
    for (u32 i = 0; i < FRAME; i += 4)
      *(u32 *)(ref[k] + i) = rnd();
    mx_dcache_writeback(ref[k], FRAME);
  }
  for (u32 i = 0; i < sizeof resid / 2; i++)
    resid[i] = (s16)(rnd() % 64 - 32);
  mx_dcache_writeback(resid, sizeof resid);
  for (int k = 0; k < 2; k++)
    for (u32 i = 0; i < NMB; i++) {
      struct mb *m = &mbs[k][i];
      m->px = (u16)(rnd() % (1920 - 17));
      m->py = (u16)(rnd() % (1088 - 17));
      m->hx = (u8)(rnd() & 1), m->hy = (u8)(rnd() >> 3 & 1);
    }
  run("e the residual alone", 0, MX_UNPACK_V4_8, 2);
  run("c zero vectors, V4-8U + residual", 1, MX_UNPACK_V4_8, 3);
  run("a random, V4-8U + residual", 0, MX_UNPACK_V4_8, 3);
  run("b random, V4-8U, no residual", 0, MX_UNPACK_V4_8, 1);
  run("d random, V4-32 + residual", 0, MX_UNPACK_V4_32, 3);
  cols_layout = 1;
  run("f columns: random, V4-8U + residual", 0, MX_UNPACK_V4_8, 3);
  run("g columns: zero vectors, V4-8U + residual", 1, MX_UNPACK_V4_8, 3);
  MX_TEST_END(0);
  return 0;
}
