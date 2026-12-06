/* The video blocks' prediction in the scratchpad, shared by the decoders
   (mpeg.c: MPEG-1 and -2; m4v.c: MPEG-4 part 2). Internal to maxsdk.

   A picture is never in the EE's cache. The reference lines that a block's
   prediction reads come by DMA (toSPR: a chain, one REF a column) into a
   tile in the scratchpad; the macroblock is put together in
   the scratchpad (the prediction, then BDEC's blocks added) and goes to its
   picture by DMA (fromSPR). Read through the cache, a prediction missed
   about 24 cache lines a direction (docs/video-plan.md, V6).

   It runs one macroblock behind the IPU: a macroblock is issued (its tiles
   asked for by DMA, its blocks by BDEC), then the one before it is finished
   (predicted, its blocks added, sent to the picture) while the DMA and the
   IPU work on the new one. Everything of an item is twice in the
   scratchpad (SPR_BLOCK, SPR_TILES, SPR_OUT), the two items in turn.

   The includer defines PROF(x) (x when it counts, else nothing). */

#pragma once

#include <mx/cpu.h>
#include <mx/dma.h>

/* Eight pixels at a time in a 64-bit register: the EE's are that wide */
/* (a + b + 1) >> 1 of each byte */
static inline u64 avg2(u64 a, u64 b) { return (a | b) - (((a ^ b) & 0xFEFEFEFEFEFEFEFEull) >> 1); }
/* (a + b) >> 1 of each byte: MPEG-4's means with rounding control 1 */
static inline u64 avg2d(u64 a, u64 b) { return (a & b) + (((a ^ b) & 0xFEFEFEFEFEFEFEFEull) >> 1); }

/* A block to predict: h lines of Y (c 0, 16 pixels; c 2, 8 pixels) or of
   Cb and Cr together (c 1, 8 each) to dst, a line dstep words after the one before;
   from its tile in the scratchpad (spr): the lines it needs of the
   reference's columns it touches (one, or two: the second next words on),
   its first pixel o pixels into the first column, a line adv words after
   the one before (2 for a frame's lines, 4 for a field's), mode: half a
   pixel to the right (1), down (2), both (3). */
struct req {
  u8 *dst;
  const u8 *spr;
  u8 c, o, next, h, adv, mode, dstep;
  u8 edge; /* m4v.c: its tile to be completed (pixels outside the picture) */
  u32 at; /* its tile's first column (physical) */
};


#define SPR_BLOCK(k) (0x0000u + (k) * 0x300u) /* BDEC's blocks, 768 bytes */
#define SPR_TILES(k) (0x0600u + (k) * 0x1B00u) /* both directions' tiles: 3328 bytes at most */
#define SPR_OUT(k) (0x3C00u + (k) * 0x1A0u)    /* the macroblock put together, as fromSPR's destination chain: a tag, Y; a tag, Cb and Cr line by line */
#define SPR_MB(k) (SPR_OUT(k) + 16u)            /* its Y */
#define SPR_SPARE 0x3FF0u                        /* a quadword for nothing */
#define MB_C 272u /* its chroma, bytes after Y */
#define SPR(off) ((u8 *)(uintptr_t)(0x70000000u + (off)))

/* An item's toSPR chain being written: a REF a column of a block's tile,
   each written once the next is known (the last becomes a REFE); the
   tiles one after the other in the scratchpad from spr */
struct chain {
  u64 *tag, pend;
  u32 spr;
  PROF(u32 n; u32 qw;)
};

static inline void emit(struct chain *ch, u32 at, u32 qwc) {
  if (ch->pend)
    *ch->tag = ch->pend, ch->tag += 2;
  ch->pend = mx_dmatag(MX_TAG_REF, qwc, (mx_paddr){at}, 0);
  PROF({ ch->n++; ch->qw += qwc; });
}
/* The 8 bytes that start sh / 8 bytes into lo, the rest from hi */
static inline u64 funnel(u64 lo, u64 hi, u32 sh) { return (lo >> sh) | ((hi << 1) << (63 - sh)); }

/* A block for one half-pixel mode and plane (constants where it is
   inlined): Y (16 pixels a line), or Cb and Cr together (8 each: a line of
   the tile is Cb's 8 bytes and Cr's). A line of the reference is its
   column's line and the next column's (nl quadwords on); the block's
   pixels are funnel-shifted out of aligned words, the same words and shifts
   on every line, the means taken in 64-bit registers, eight pixels at a
   time. dst: Y's line, or Cb's then Cr's, a quadword. al: a block at
   whole columns and pixels across (o 0, no hx): a line is its tile's first
   two words as they are, Y's or Cb's and Cr's alike. c 2: Y 8 pixels wide
   (MPEG-4's 8 x 8 blocks), a word a line. rc: MPEG-4's rounding control,
   the half-pixel means rounded down. */
static inline __attribute__((always_inline)) void predict_mode(const struct req *q, int avg, int mode,
                                                               int c, int al, int rc) {
  const int hx = mode & 1, hy = mode >> 1;
  u32 o = q->o, next = q->next;
  /* word k of a line (0, 1 of its column, then the next column's; a last
     word read but shifted out entirely, when a line ends on a word); for
     chroma Cb's word (Cr's is the one after) */
  u32 wy[4] = {0, 1, next, next + 1}, wc[2] = {0, next};
  const u32 *wo = c == 1 ? wc : wy;
  u32 i0 = o >> 3, s0 = (o & 7) * 8;
  u32 a0 = wo[i0], a1 = wo[i0 + 1], a2 = c ? 0 : wo[i0 + 2];
  const u64 *src = (const u64 *)(const void *)q->spr;
  const u32 adv = q->adv;
  /* the line before: its pixels (mode 2), or (mode 3) the sums of its
     pixel and the one to the right, the upper six bits (shifted down) and
     the lower two apart: (a + b + c + d + 2) >> 2 of each byte from them
     without a sum leaving its byte, each line's sums made once */
  u64 pa0 = 0, pa1 = 0, pb0 = 0, pb1 = 0;
  const u64 hi = 0xFCFCFCFCFCFCFCFCull, lo = 0x0303030303030303ull;
  u64 *dst = (u64 *)(void *)q->dst;
  const u32 dstep = q->dstep;
  for (int j = 0; j < q->h + hy; j++) {
    u64 v0, v1, u0 = 0, u1 = 0;
    /* the pixels one to the right (hx): the line's a byte on, and the
       pixel after them from the word it is in */
    if (al)
      v0 = src[0], v1 = c == 2 ? 0 : src[1];
    else if (c == 2) {
      u64 x1 = src[a1];
      v0 = funnel(src[a0], x1, s0), v1 = 0;
      if (hx)
        u0 = v0 >> 8 | (x1 >> s0) << 56;
    } else if (!c) {
      u64 x1 = src[a1], x2 = src[a2];
      v0 = funnel(src[a0], x1, s0), v1 = funnel(x1, x2, s0);
      if (hx)
        u0 = v0 >> 8 | v1 << 56, u1 = v1 >> 8 | (x2 >> s0) << 56;
    } else { /* Cb, then Cr a word on */
      u64 x1 = src[a1], y1 = src[a1 + 1];
      v0 = funnel(src[a0], x1, s0), v1 = funnel(src[a0 + 1], y1, s0);
      if (hx)
        u0 = v0 >> 8 | (x1 >> s0) << 56, u1 = v1 >> 8 | (y1 >> s0) << 56;
    }
    src += adv;
    u64 h0 = 0, h1 = 0, l0 = 0, l1 = 0;
    if (mode == 3) {
      h0 = ((v0 & hi) >> 2) + ((u0 & hi) >> 2), l0 = (v0 & lo) + (u0 & lo);
      if (c != 2)
        h1 = ((v1 & hi) >> 2) + ((u1 & hi) >> 2), l1 = (v1 & lo) + (u1 & lo);
    }
    if (hy && !j) { /* the first line only for the next */
      pa0 = mode == 3 ? h0 : v0, pa1 = mode == 3 ? h1 : v1, pb0 = l0, pb1 = l1;
      continue;
    }
    u64 r0, r1;
    if (mode == 0)
      r0 = v0, r1 = v1;
    else if (mode == 1 && rc)
      r0 = avg2d(v0, u0), r1 = avg2d(v1, u1);
    else if (mode == 1)
      r0 = avg2(v0, u0), r1 = avg2(v1, u1);
    else if (mode == 2 && rc)
      r0 = avg2d(pa0, v0), r1 = avg2d(pa1, v1);
    else if (mode == 2)
      r0 = avg2(pa0, v0), r1 = avg2(pa1, v1);
    else {
      const u64 two = rc ? 0x0101010101010101ull : 0x0202020202020202ull;
      r0 = pa0 + h0 + (((pb0 + l0 + two) >> 2) & lo), r1 = pa1 + h1 + (((pb1 + l1 + two) >> 2) & lo);
    }
    if (mode == 2)
      pa0 = v0, pa1 = v1;
    else if (mode == 3)
      pa0 = h0, pa1 = h1, pb0 = l0, pb1 = l1;
    if (avg)
      r0 = avg2(dst[0], r0), r1 = c == 2 ? 0 : avg2(dst[1], r1);
    dst[0] = r0;
    if (c != 2)
      dst[1] = r1;
    dst += dstep;
  }
}

/* A DMA of a few microseconds that was just started: looked at, not slept on */
static void dma_done(int ch) {
  while (mx_dma_busy(ch))
    ;
}

/* The scratchpad channels' ends without a read of the DMAC (some 45
   cycles, once a macroblock or more): with D_PCR.CPC set for both,
   CPCOND0, which BC0T tests, is true when both channels' end status
   (D_STAT.CIS) is set. A channel's is cleared just before it starts, and
   set when it ends (slices sets it for both at the start). No interrupt
   handler takes those bits: the channels' masks are off. A wait here comes
   long after a start (the uncached stores that cleared and started it are
   out on the bus by then); right after one, dma_done reads the channel.
   The put waits for fromSPR only (not for the tiles asked for since): CPC
   is fromSPR's alone from a fetch's start to the put's. */
#define SPR_DONE (1u << MX_CH_FROMSPR | 1u << MX_CH_TOSPR)
static inline int spr_idle(void) {
  int r;
  __asm__ volatile(".set push\n.set noreorder\nbc0t 1f\nli %0, 1\nli %0, 0\n1:\n.set pop" : "=r"(r));
  return r;
}
static inline void spr_wait(void) {
  while (!spr_idle())
    ;
}
static inline void spr_start(u32 ch) {
  spr_wait();
  MX_R32(MX_D_STAT) = 1u << ch;
}

typedef s16 s16x8 __attribute__((vector_size(16)));
typedef u8 u8x16 __attribute__((vector_size(16)));

/* BDEC's macroblock into the one being put together: an intra one as it is,
   another added to the prediction. BDEC's 384 samples are Y, Cb, Cr; the
   macroblock's Y, then Cb's and Cr's lines side by side: sixteen at a time
   in the EE's 128-bit registers (the bytes widened to 16 bits, added, kept
   within 0 .. 255, packed again). A line: BDEC's sixteen samples lo, hi
   (added to d's pixels unless intra) to d. */
static inline __attribute__((always_inline)) void line(s16x8 lo, s16x8 hi, u8x16 *d, int intra) {
  const u8x16 zero = {0};
  const s16x8 max = {255, 255, 255, 255, 255, 255, 255, 255}, min = {0};
  if (!intra) {
    u8x16 px = *d;
    lo += (s16x8)__builtin_shufflevector(px, zero, 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    hi += (s16x8)__builtin_shufflevector(px, zero, 8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15,
                                         31);
  }
  lo = __builtin_elementwise_min(__builtin_elementwise_max(lo, min), max);
  hi = __builtin_elementwise_min(__builtin_elementwise_max(hi, min), max);
  *d = __builtin_shufflevector((u8x16)lo, (u8x16)hi, 0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28,
                               30);
}
static inline __attribute__((always_inline)) void blocks_(const s16x8 *b, u8x16 *d, int intra) {
  for (u32 i = 0; i < 16; i++) /* Y's lines */
    line(b[i * 2], b[i * 2 + 1], &d[i], intra);
  for (u32 i = 0; i < 8; i++) /* Cb's and Cr's, after the chroma's tag */
    line(b[32 + i], b[40 + i], &d[17 + i], intra);
}
