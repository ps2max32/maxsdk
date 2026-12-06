/* AC-3 (<mx/ac3.h>; ATSC A/52, the syntax of section 5 and the decoding of
   sections 6 and 7). The tables are the standard's (ac3_tab.h); the code
   is maxsdk's.

   Floating point but for the bit allocation, which the standard gives in
   integers (7.2.2) and which has to come out exactly as the encoder's. The
   inverse transform is a DCT-IV through a complex FFT of a quarter of the
   block's samples. The transform is linear: the channels are mixed to two
   before it (their long blocks and their short ones apart), and the two
   keep the overlap of the blocks. */

#include <mx/ac3.h>
#include <mx/string.h>

#include "ac3_tab.h"

enum { CPL = 5, LFE = 6 };

/* a hook at each dither flag, for tools/ac3-nodither.c */
#ifndef AC3_DITHER_FLAG
#define AC3_DITHER_FLAG(d)
#endif

static const u8 nfchans[8] = {2, 1, 2, 3, 3, 4, 4, 5};
static const u8 remat_start[5] = {13, 25, 37, 61, 253};
static const u8 qbits[16] = {0, 0, 0, 0, 0, 0, 5, 6, 7, 8, 9, 10, 11, 12, 14, 16};

/* ---- bits ---------------------------------------------------------------------- */

/* n of 1 to 24 bits; past the frame's end zeros, with d->bits beyond d->nbits */
static u32 get(struct mx_ac3 *d, u32 n) {
  u32 at = d->bits < d->nbits ? d->bits : d->nbits;
  const u8 *p = d->frame + (at >> 3);
  u32 w = (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
  d->bits += n;
  return (w << (at & 7)) >> (32 - n);
}

static s32 sget(struct mx_ac3 *d, u32 n) { return (s32)(get(d, n) << (32 - n)) >> (32 - n); }

/* 2^-e for e of 0 to 24 */
static inline float pow2m(u32 e) {
  union {
    u32 u;
    float f;
  } v = {(127u - e) << 23};
  return v.f;
}

/* ---- exponents (7.1) ------------------------------------------------------------ */

/* ngrps groups of three differences from absexp, each used gs times, to dst */
static int exps(struct mx_ac3 *d, u32 gs, u32 ngrps, s32 absexp, s8 *dst) {
  s32 e = absexp;
  for (u32 g = 0; g < ngrps; g++) {
    u32 v = get(d, 7);
    if (v >= 125)
      return -1;
    u8 m[3] = {(u8)(v / 25), (u8)(v % 25 / 5), (u8)(v % 5)};
    for (u32 i = 0; i < 3; i++) {
      e += m[i] - 2;
      if ((u32)e > 24)
        return -1;
      for (u32 k = 0; k < gs; k++)
        *dst++ = (s8)e;
    }
  }
  return 0;
}

/* ---- bit allocation (7.2.2) ----------------------------------------------------- */

static s32 lowcomp(s32 a, s32 b0, s32 b1, u32 band) {
  if (band < 20) {
    if (b0 + 256 == b1)
      return band < 7 ? 384 : 320;
    if (b0 > b1)
      return a > 64 ? a - 64 : 0;
    return a;
  }
  return a > 128 ? a - 128 : 0;
}

static inline s32 max32(s32 a, s32 b) { return a > b ? a : b; }

static int allocate(struct mx_ac3 *d, u32 ch, u32 fscod) {
  u32 start = d->start[ch], end = d->end[ch];
  u8 *bap = d->bap[ch];
  if (end <= start)
    return 0;
  if (d->snroffset[ch] == -960) { /* csnroffst and fsnroffst 0: nothing coded */
    memset(bap + start, 0, end - start);
    return 0;
  }
  s16 *psd = d->psd, *bndpsd = d->bndpsd, *excite = d->excite, *mask = d->mask;
  const s8 *exp = d->exp[ch];
  for (u32 bin = start; bin < end; bin++)
    psd[bin] = (s16)(3072 - (exp[bin] << 7));

  /* the power in each band: its bins added on a log scale */
  u32 bin = start, band = band_of[start];
  do {
    s32 v = psd[bin++];
    u32 bend = band_start[band + 1] < end ? band_start[band + 1] : end;
    for (; bin < bend; bin++) {
      s32 c = v - psd[bin], a = c < 0 ? -c : c;
      v = (c >= 0 ? v : psd[bin]) + log_add[a >> 1 < 255 ? a >> 1 : 255];
    }
    bndpsd[band++] = (s16)v;
  } while (end > band_start[band]);

  /* the excitation: what each band masks, leaking into the ones above */
  u32 bndstrt = band_of[start], bndend = band_of[end - 1] + 1u, begin;
  s32 fgain = d->fgain[ch], sgain = d->sgain, fast, slow;
  if (bndstrt == 0) { /* a full channel or the LFE (no low compensation at band 6) */
    s32 lc = lowcomp(0, bndpsd[0], bndpsd[1], 0);
    excite[0] = (s16)(bndpsd[0] - fgain - lc);
    lc = lowcomp(lc, bndpsd[1], bndpsd[2], 1);
    excite[1] = (s16)(bndpsd[1] - fgain - lc);
    begin = 7;
    fast = slow = 0;
    for (band = 2; band < 7; band++) {
      u32 lfe_end = ch == LFE && band == 6;
      if (!lfe_end)
        lc = lowcomp(lc, bndpsd[band], bndpsd[band + 1], band);
      fast = bndpsd[band] - fgain;
      slow = bndpsd[band] - sgain;
      excite[band] = (s16)(fast - lc);
      if (!lfe_end && bndpsd[band] <= bndpsd[band + 1]) {
        begin = band + 1;
        break;
      }
    }
    for (band = begin; band < (bndend < 22 ? bndend : 22); band++) {
      if (!(ch == LFE && band == 6))
        lc = lowcomp(lc, bndpsd[band], bndpsd[band + 1], band);
      fast = max32(fast - d->fdecay, bndpsd[band] - fgain);
      slow = max32(slow - d->sdecay, bndpsd[band] - sgain);
      excite[band] = (s16)max32(fast - lc, slow);
    }
    begin = 22;
  } else { /* the coupling channel: its leaks are in the stream */
    begin = bndstrt;
    fast = (d->cpl_fleak << 8) + 768;
    slow = (d->cpl_sleak << 8) + 768;
  }
  for (band = begin; band < bndend; band++) {
    fast = max32(fast - d->fdecay, bndpsd[band] - fgain);
    slow = max32(slow - d->sdecay, bndpsd[band] - sgain);
    excite[band] = (s16)max32(fast, slow);
  }

  /* the masking curve: the excitation, raised where the power is low,
     at least the hearing threshold */
  for (band = bndstrt; band < bndend; band++) {
    s32 e = excite[band];
    if (bndpsd[band] < d->dbknee)
      e += (d->dbknee - bndpsd[band]) >> 2;
    mask[band] = (s16)max32(e, hearing[fscod][band]);
  }

  /* the encoder's corrections (delta bit allocation) */
  u32 dba = ch == CPL ? 5 : ch;
  if (ch != LFE && d->dba_mode[dba] <= 1) {
    band = bndstrt;
    for (u32 s = 0; s < d->dba_nseg[dba]; s++) {
      band += d->dba_off[dba][s];
      if (band >= 50 || d->dba_len[dba][s] > 50 - band)
        return -1;
      s32 delta = (d->dba_val[dba][s] >= 4 ? d->dba_val[dba][s] - 3 : d->dba_val[dba][s] - 4) * 128;
      for (u32 k = 0; k < d->dba_len[dba][s]; k++)
        mask[band++] += (s16)delta;
    }
  }

  /* the bits of each mantissa: how far its power is above the mask */
  bin = start, band = band_of[start];
  s32 snr = d->snroffset[ch], floor = d->floor;
  do {
    u32 bend = band_start[band + 1] < end ? band_start[band + 1] : end;
    s32 m = mask[band] - snr - floor;
    m = (m < 0 ? 0 : m) & 0x1FE0;
    m += floor;
    for (; bin < bend; bin++) {
      s32 a = (psd[bin] - m) >> 5;
      bap[bin] = bap_of[a < 0 ? 0 : a > 63 ? 63 : a];
    }
    band++;
  } while (end > band_start[band]);
  return 0;
}

/* ---- mantissas (7.3) ------------------------------------------------------------ */

struct groups {
  u8 n1, n2, n4;
  float v1[2], v2[2], v4;
};

static float dither(struct mx_ac3 *d) { /* about -0.707 to 0.707 */
  d->seed = d->seed * 1664525u + 1013904223u;
  return (float)((s32)d->seed >> 8) * (0.70710678f / 8388608.0f);
}

static void mantissas(struct mx_ac3 *d, u32 ch, float *coef, u32 dith, struct groups *g) {
  const u8 *bap = d->bap[ch];
  const s8 *exp = d->exp[ch];
  for (u32 bin = d->start[ch]; bin < d->end[ch]; bin++) {
    float m;
    u32 v;
    switch (bap[bin]) {
    case 0:
      m = dith ? dither(d) : 0.0f;
      break;
    case 1: /* three of 3 levels in 5 bits */
      if (g->n1) {
        m = g->v1[--g->n1];
      } else {
        v = get(d, 5);
        m = (float)((s32)(v / 9) - 1) * (2.0f / 3);
        g->v1[1] = (float)((s32)(v % 9 / 3) - 1) * (2.0f / 3);
        g->v1[0] = (float)((s32)(v % 3) - 1) * (2.0f / 3);
        g->n1 = 2;
      }
      break;
    case 2: /* three of 5 levels in 7 bits */
      if (g->n2) {
        m = g->v2[--g->n2];
      } else {
        v = get(d, 7);
        m = (float)((s32)(v / 25) - 2) * (2.0f / 5);
        g->v2[1] = (float)((s32)(v % 25 / 5) - 2) * (2.0f / 5);
        g->v2[0] = (float)((s32)(v % 5) - 2) * (2.0f / 5);
        g->n2 = 2;
      }
      break;
    case 3:
      m = (float)((s32)get(d, 3) - 3) * (2.0f / 7);
      break;
    case 4: /* two of 11 levels in 7 bits */
      if (g->n4) {
        m = g->v4;
        g->n4 = 0;
      } else {
        v = get(d, 7);
        m = (float)((s32)(v / 11) - 5) * (2.0f / 11);
        g->v4 = (float)((s32)(v % 11) - 5) * (2.0f / 11);
        g->n4 = 1;
      }
      break;
    case 5:
      m = (float)((s32)get(d, 4) - 7) * (2.0f / 15);
      break;
    default: /* two's complement fractions */
      v = qbits[bap[bin]];
      m = (float)sget(d, v) * pow2m(v - 1);
      break;
    }
    coef[bin] = m * pow2m((u32)exp[bin]);
  }
}

/* ---- the transform (7.9) -------------------------------------------------------- */

/* in place, n complex values (64 or 128), forward */
static void fft(float *x, u32 n) {
  static u8 rev[128]; /* i with its 7 bits backwards */
  if (!rev[1])
    for (u32 i = 0; i < 128; i++)
      for (u32 b = 0; b < 7; b++)
        rev[i] |= (u8)((i >> b & 1) << (6 - b));
  u32 shift = n == 128 ? 0 : 1;
  for (u32 i = 0; i < n; i++) {
    u32 j = rev[i] >> shift;
    if (j > i) {
      float t = x[2 * i];
      x[2 * i] = x[2 * j], x[2 * j] = t;
      t = x[2 * i + 1];
      x[2 * i + 1] = x[2 * j + 1], x[2 * j + 1] = t;
    }
  }
  /* the first two passes, whose roots are 1 and -i */
  for (u32 i = 0; i < 2 * n; i += 8) {
    float *a = x + i;
    float r0 = a[0] + a[2], i0 = a[1] + a[3], r1 = a[0] - a[2], i1 = a[1] - a[3];
    float r2 = a[4] + a[6], i2 = a[5] + a[7], r3 = a[4] - a[6], i3 = a[5] - a[7];
    a[0] = r0 + r2, a[1] = i0 + i2, a[4] = r0 - r2, a[5] = i0 - i2;
    a[2] = r1 + i3, a[3] = i1 - r3, a[6] = r1 - i3, a[7] = i1 + r3;
  }
  for (u32 len = 8; len <= n; len <<= 1) {
    u32 half = len / 2, step = 128 / len;
    for (u32 i = 0; i < n; i += len)
      for (u32 k = 0; k < half; k++) {
        float wr = roots[2 * k * step], wi = roots[2 * k * step + 1];
        float *a = x + 2 * (i + k), *b = a + 2 * half;
        float br = b[0] * wr - b[1] * wi, bi = b[0] * wi + b[1] * wr;
        b[0] = a[0] - br, b[1] = a[1] - bi;
        a[0] += br, a[1] += bi;
      }
  }
}

/* The middle half of the inverse MDCT of n coefficients (256 or 128) at x
   (stride apart), n samples to out: minus the DCT-IV, backwards. */
static void imdct_half(const float *x, u32 stride, u32 n, float *out, float *t) {
  const float *pre = n == 256 ? pre256 : pre128, *post = n == 256 ? post256 : post128;
  u32 h = n / 2;
  for (u32 k = 0; k < h; k++) {
    float re = x[stride * 2 * k], im = x[stride * (n - 1 - 2 * k)];
    t[2 * k] = re * pre[2 * k] - im * pre[2 * k + 1];
    t[2 * k + 1] = re * pre[2 * k + 1] + im * pre[2 * k];
  }
  fft(t, h);
  for (u32 k = 0; k < h; k++) {
    float re = t[2 * k] * post[2 * k] - t[2 * k + 1] * post[2 * k + 1];
    float im = t[2 * k] * post[2 * k + 1] + t[2 * k + 1] * post[2 * k];
    out[2 * k] = im;
    out[n - 1 - 2 * k] = -re;
  }
}

static inline s16 clip16(float v) {
  s32 i = (s32)(v + (v >= 0 ? 0.5f : -0.5f));
  return (s16)(i > 32767 ? 32767 : i < -32768 ? -32768 : i);
}

/* A block of one of the two outputs from its coefficients: those of the
   channels in long blocks (xl) and in short ones (xs: two transforms of
   128, the even coefficients, then the odd); either may be 0. 256 samples
   to out (every second s16), the second half of the overlap kept in delay. */
static void transform(struct mx_ac3 *d, const float *xl, const float *xs, float *delay, s16 *out) {
  float *tmp = d->work[0], *t = d->work[1], *sh = d->work[2];
  if (xl)
    imdct_half(xl, 1, 256, tmp, t);
  else
    memset(tmp, 0, 128 * sizeof(float));
  if (xs) {
    imdct_half(xs, 2, 128, sh, t);
    for (u32 k = 0; k < 128; k++)
      tmp[k] += sh[k];
  }
  for (u32 k = 0; k < 128; k++) {
    float s0 = delay[k], s1 = tmp[127 - k], wi = window[k], wj = window[255 - k];
    out[2 * k] = clip16(s0 * wj - s1 * wi);
    out[2 * (255 - k)] = clip16(s0 * wi + s1 * wj);
  }
  if (xl)
    memcpy(delay, tmp + 128, 128 * sizeof(float));
  else
    memset(delay, 0, 128 * sizeof(float));
  if (xs) {
    imdct_half(xs + 1, 2, 128, sh, t);
    for (u32 k = 0; k < 128; k++)
      delay[k] += sh[k];
  }
}

/* ---- a frame (5.4, 6) ----------------------------------------------------------- */

static float drc(u32 c) { /* 7.7.1: 2^X (1 + Y / 32), X the 3 bits signed */
  s32 x = (s32)(c << 24) >> 29;
  float g = (float)(32 + (c & 31)) / 32;
  return x >= 0 ? g * (float)(1 << x) : g / (float)(1 << -x);
}

static int block(struct mx_ac3 *d, u32 blk, u32 acmod, u32 lfeon, u32 fscod, float mix[2][5], s16 *out) {
  u32 nf = nfchans[acmod];
  u8 dith[5], blksw[5];
  for (u32 ch = 0; ch < nf; ch++)
    blksw[ch] = (u8)get(d, 1);
  for (u32 ch = 0; ch < nf; ch++) {
    AC3_DITHER_FLAG(d);
    dith[ch] = (u8)get(d, 1);
  }
  for (u32 i = 0; i <= (acmod == 0); i++) {
    if (get(d, 1))
      d->dynrng[i] = drc(get(d, 8));
    else if (!blk)
      d->dynrng[i] = 1.0f;
  }

  /* the bit allocation is made again for a channel whose part of it
     changes (new: 1), for all (all: 1) when what they share does */
  u8 all = !blk, new[7] = {0};

  /* coupling (5.4.3.7 ff.) */
  if (get(d, 1)) {
    all = 1;
    d->cpl_on = (u8)get(d, 1);
    memset(d->cpl_in, 0, sizeof d->cpl_in);
    d->phase_on = 0;
    if (d->cpl_on) {
      if (acmod < 2)
        return -1;
      for (u32 ch = 0; ch < nf; ch++)
        d->cpl_in[ch] = (u8)get(d, 1);
      if (acmod == 2)
        d->phase_on = (u8)get(d, 1);
      u32 beg = get(d, 4), endf = get(d, 4) + 3;
      if (beg >= endf)
        return -1;
      d->start[CPL] = (u8)(beg * 12 + 37);
      d->end[CPL] = (u8)(endf * 12 + 37);
      d->ncplbnd = 1;
      d->cplbnd[0] = 12;
      for (u32 s = beg + 1; s < endf; s++) {
        if (get(d, 1))
          d->cplbnd[d->ncplbnd - 1] += 12;
        else
          d->cplbnd[d->ncplbnd++] = 12;
      }
    }
  } else if (!blk) {
    return -1;
  }
  if (d->cpl_on) {
    u32 any = 0;
    for (u32 ch = 0; ch < nf; ch++) {
      if (!d->cpl_in[ch])
        continue;
      if (get(d, 1)) {
        any = 1;
        u32 mstr = 3 * get(d, 2);
        for (u32 b = 0; b < d->ncplbnd; b++) {
          u32 e = get(d, 4), m = get(d, 4);
          float c = e == 15 ? (float)m / 16 : (float)(m + 16) / 32;
          d->cplco[ch][b] = c * 8 * pow2m(e + mstr);
        }
      } else if (!blk) {
        return -1;
      }
    }
    if (acmod == 2 && any)
      for (u32 b = 0; b < d->ncplbnd; b++)
        d->phase[b] = d->phase_on ? (u8)get(d, 1) : 0;
  }

  /* rematrixing (5.4.3.19) */
  if (acmod == 2) {
    if (get(d, 1)) {
      u32 n = 4;
      if (d->cpl_on && d->start[CPL] <= 61)
        n -= 1 + (d->start[CPL] == 37);
      d->remat_n = (u8)n;
      for (u32 b = 0; b < n; b++)
        d->remat[b] = (u8)get(d, 1);
    } else if (!blk) {
      d->remat_n = 0;
    }
  }

  /* exponent strategies (0: reuse, 1-3: D15, D25, D45) and bandwidths */
  u8 strat[7] = {0};
  if (d->cpl_on)
    strat[CPL] = (u8)get(d, 2);
  for (u32 ch = 0; ch < nf; ch++)
    strat[ch] = (u8)get(d, 2);
  if (lfeon)
    strat[LFE] = (u8)get(d, 1);
  for (u32 ch = 0; ch < 7; ch++)
    if (!blk && !strat[ch] && (ch < nf || (ch == CPL && d->cpl_on) || (ch == LFE && lfeon)))
      return -1;
  for (u32 ch = 0; ch < 7; ch++)
    new[ch] = strat[ch] != 0;
  for (u32 ch = 0; ch < nf; ch++) {
    d->start[ch] = 0;
    if (!strat[ch])
      continue;
    if (d->cpl_in[ch]) {
      d->end[ch] = d->start[CPL];
    } else {
      u32 bw = get(d, 6);
      if (bw > 60)
        return -1;
      d->end[ch] = (u8)(bw * 3 + 73);
    }
  }

  /* exponents (5.4.3.21 ff.) */
  if (d->cpl_on && strat[CPL]) {
    u32 gs = strat[CPL] == 3 ? 4 : strat[CPL];
    s32 absexp = (s32)get(d, 4) << 1;
    if (exps(d, gs, (d->end[CPL] - d->start[CPL]) / (3 * gs), absexp, d->exp[CPL] + d->start[CPL]))
      return -1;
  }
  for (u32 ch = 0; ch < nf; ch++) {
    if (!strat[ch])
      continue;
    u32 gs = strat[ch] == 3 ? 4 : strat[ch];
    d->exp[ch][0] = (s8)get(d, 4);
    if (exps(d, gs, (d->end[ch] + 3 * gs - 4) / (3 * gs), d->exp[ch][0], d->exp[ch] + 1))
      return -1;
    get(d, 2); /* gainrng */
  }
  if (lfeon && strat[LFE]) {
    d->start[LFE] = 0, d->end[LFE] = 7;
    d->exp[LFE][0] = (s8)get(d, 4);
    if (exps(d, 1, 2, d->exp[LFE][0], d->exp[LFE] + 1))
      return -1;
  }

  /* bit allocation information (5.4.3.30 ff.) */
  if (get(d, 1)) {
    d->sdecay = slow_decay[get(d, 2)];
    d->fdecay = fast_decay[get(d, 2)];
    d->sgain = (s16)slow_gain[get(d, 2)];
    d->dbknee = (s16)db_per_bit[get(d, 2)];
    d->floor = floor_of[get(d, 3)];
    all = 1;
  } else if (!blk) {
    return -1;
  }
  if (get(d, 1)) {
    s32 csnr = ((s32)get(d, 6) - 15) << 4;
    u32 order[7], n = 0; /* the order in the stream: coupling, the full channels, the LFE */
    if (d->cpl_on)
      order[n++] = CPL;
    for (u32 ch = 0; ch < nf; ch++)
      order[n++] = ch;
    if (lfeon)
      order[n++] = LFE;
    for (u32 i = 0; i < n; i++) {
      d->snroffset[order[i]] = (s16)((csnr + (s32)get(d, 4)) << 2);
      d->fgain[order[i]] = (s16)fast_gain[get(d, 3)];
    }
    all = 1;
  } else if (!blk) {
    return -1;
  }
  if (d->cpl_on) {
    if (get(d, 1)) {
      d->cpl_fleak = (u8)get(d, 3);
      d->cpl_sleak = (u8)get(d, 3);
      new[CPL] = 1;
    } else if (!blk) {
      return -1;
    }
  }
  if (get(d, 1)) { /* delta bit allocation: 0 reuse, 1 new, 2 none */
    u32 list[6], n = 0;
    if (d->cpl_on)
      list[n++] = 5;
    for (u32 ch = 0; ch < nf; ch++)
      list[n++] = ch;
    for (u32 i = 0; i < n; i++)
      if ((d->dba_mode[list[i]] = (u8)get(d, 2)) == 3)
        return -1;
    for (u32 i = 0; i < n; i++) {
      u32 c = list[i];
      if (d->dba_mode[c] != 1)
        continue;
      d->dba_nseg[c] = (u8)(get(d, 3) + 1);
      for (u32 s = 0; s < d->dba_nseg[c]; s++) {
        d->dba_off[c][s] = (u8)get(d, 5);
        d->dba_len[c][s] = (u8)get(d, 4);
        d->dba_val[c][s] = (u8)get(d, 3);
      }
    }
    all = 1;
  } else if (!blk) {
    memset(d->dba_mode, 2, sizeof d->dba_mode);
  }
  if (get(d, 1)) /* skip */
    d->bits += get(d, 9) * 8;

  /* the bit allocation of each channel */
  if (d->cpl_on && (all || new[CPL]) && allocate(d, CPL, fscod))
    return -1;
  for (u32 ch = 0; ch < nf; ch++)
    if ((all || new[ch]) && allocate(d, ch, fscod))
      return -1;
  if (lfeon && (all || new[LFE]) && allocate(d, LFE, fscod))
    return -1;

  /* the mantissas: the coupling channel's after the first coupled one's */
  struct groups g = {0};
  u32 got_cpl = 0;
  for (u32 ch = 0; ch < nf; ch++) {
    mantissas(d, ch, d->coef[ch], dith[ch], &g);
    u32 end = d->end[ch];
    if (d->cpl_in[ch]) {
      if (!got_cpl)
        mantissas(d, CPL, d->coef[CPL], 1, &g);
      got_cpl = 1;
      end = d->end[CPL];
    }
    memset(d->coef[ch] + end, 0, (256 - end) * sizeof(float));
  }
  if (lfeon)
    mantissas(d, LFE, d->work[0], 0, &g); /* not in the mix: only read */
  if (d->bits > d->nbits)
    return -1;

  /* decoupling (7.4) */
  if (d->cpl_on)
    for (u32 ch = 0; ch < nf; ch++) {
      if (!d->cpl_in[ch])
        continue;
      u32 bin = d->start[CPL];
      for (u32 b = 0; b < d->ncplbnd; b++) {
        float c = d->cplco[ch][b];
        if (ch == 1 && acmod == 2 && d->phase[b])
          c = -c;
        for (u32 e = bin + d->cplbnd[b]; bin < e; bin++)
          d->coef[ch][bin] = !dith[ch] && !d->bap[CPL][bin] ? 0.0f : d->coef[CPL][bin] * c;
      }
    }

  /* rematrixing (7.5) */
  if (acmod == 2) {
    u32 end = d->end[0] < d->end[1] ? d->end[0] : d->end[1];
    for (u32 b = 0; b < d->remat_n; b++) {
      if (!d->remat[b])
        continue;
      u32 e = remat_start[b + 1] < end ? remat_start[b + 1] : end;
      for (u32 i = remat_start[b]; i < e; i++) {
        float l = d->coef[0][i], r = d->coef[1][i];
        d->coef[0][i] = l + r, d->coef[1][i] = l - r;
      }
    }
  }

  /* dynamic range (7.7), the mix to two (7.8) and the transform */
  for (u32 o = 0; o < 2; o++) {
    u8 used[2] = {0, 0};
    for (u32 ch = 0; ch < nf; ch++) {
      float g = mix[o][ch] * d->dynrng[acmod == 0 && ch == 1];
      if (g == 0.0f)
        continue;
      u32 k = blksw[ch];
      float *x = d->mixed[k];
      const float *c = d->coef[ch];
      if (used[k])
        for (u32 i = 0; i < 256; i++)
          x[i] += g * c[i];
      else
        for (u32 i = 0; i < 256; i++)
          x[i] = g * c[i];
      used[k] = 1;
    }
    transform(d, used[0] ? d->mixed[0] : 0, used[1] ? d->mixed[1] : 0, d->delay[o], out + o);
  }
  return 0;
}

/* 7.8: the mix to two channels, by acmod; the centre at cmix, the surrounds
   at smix (one surround channel at smix / sqrt 2 in both) */
static void mixing(u32 acmod, float cmix, float smix, float mix[2][5]) {
  static const s8 map[8][5][2] = {
      /* 0: the first to the left, the second to the right */
      {{0, -1}, {-1, 0}},
      {{2, 2}},
      {{0, -1}, {-1, 0}},
      {{0, -1}, {1, 1}, {-1, 0}},
      {{0, -1}, {-1, 0}, {4, 4}},
      {{0, -1}, {1, 1}, {-1, 0}, {4, 4}},
      {{0, -1}, {-1, 0}, {3, -1}, {-1, 3}},
      {{0, -1}, {1, 1}, {-1, 0}, {3, -1}, {-1, 3}},
  };
  float level[5] = {1.0f, cmix, 0.70710678f, smix, smix * 0.70710678f};
  float sum[2] = {0, 0};
  for (u32 o = 0; o < 2; o++)
    for (u32 ch = 0; ch < nfchans[acmod]; ch++) {
      s8 l = map[acmod][ch][o];
      mix[o][ch] = l < 0 ? 0.0f : level[l];
      sum[o] += mix[o][ch];
    }
  for (u32 o = 0; o < 2; o++)
    for (u32 ch = 0; ch < nfchans[acmod]; ch++)
      mix[o][ch] *= -65536.0f / sum[o]; /* the transform's -2, to 16 bits; the sum 1 */
}

void mx_ac3_init(struct mx_ac3 *d) {
  memset(d, 0, sizeof *d);
  d->seed = 1;
  d->dynrng[0] = d->dynrng[1] = 1.0f;
}

/* data starts with a frame's sync word and a header this decoder takes */
static u32 frame_bytes(const u8 *p) {
  if (p[0] != 0x0B || p[1] != 0x77)
    return 0;
  u32 fscod = p[4] >> 6, frmsizecod = p[4] & 63, bsid = p[5] >> 3;
  if (fscod == 3 || frmsizecod >= 38 || bsid > 8)
    return 0;
  return 2u * frame_words[frmsizecod][fscod];
}

u32 mx_ac3_decode(struct mx_ac3 *d, const u8 *data, u32 bytes, s16 *out, u32 *frames, u32 *rate) {
  static const u32 rates[3] = {48000, 44100, 32000};
  static const float cmixes[4] = {0.70710678f, 0.59460356f, 0.5f, 0.59460356f};
  static const float smixes[4] = {0.70710678f, 0.5f, 0.0f, 0.5f};
  *frames = 0;
  u32 skip = 0;
  while (skip + 6 <= bytes && !frame_bytes(data + skip))
    skip++;
  if (skip)
    return skip;
  if (bytes < 6)
    return 0;
  u32 size = frame_bytes(data);
  if (bytes < size)
    return 0;
  u32 fscod = data[4] >> 6;
  *rate = rates[fscod];
  *frames = MX_AC3_SAMPLES;

  memcpy(d->frame, data, size);
  memset(d->frame + size, 0, 8);
  d->nbits = size * 8;
  d->bits = 40;

  /* the bit stream information (5.4.2) */
  get(d, 5);
  get(d, 3); /* bsid, bsmod */
  u32 acmod = get(d, 3);
  float cmix = 0.70710678f, smix = 0.70710678f;
  if ((acmod & 1) && acmod != 1)
    cmix = cmixes[get(d, 2)];
  if (acmod & 4)
    smix = smixes[get(d, 2)];
  if (acmod == 2)
    get(d, 2); /* dsurmod */
  u32 lfeon = get(d, 1);
  for (u32 i = 0; i <= (acmod == 0); i++) {
    get(d, 5); /* dialnorm */
    if (get(d, 1))
      get(d, 8); /* compr */
    if (get(d, 1))
      get(d, 8); /* langcod */
    if (get(d, 1))
      get(d, 7); /* mixlevel, roomtyp */
  }
  get(d, 2); /* copyrightb, origbs */
  if (get(d, 1))
    get(d, 14); /* timecod1 (or xbsi1) */
  if (get(d, 1))
    get(d, 14); /* timecod2 (or xbsi2) */
  if (get(d, 1))
    d->bits += (get(d, 6) + 1) * 8; /* addbsi */

  float mix[2][5];
  mixing(acmod, cmix, smix, mix);
  for (u32 blk = 0; blk < 6; blk++) {
    if (block(d, blk, acmod, lfeon, fscod, mix, out + blk * 512)) {
      /* an error: this frame silent, and the next from nothing */
      memset(out, 0, MX_AC3_SAMPLES * 4);
      memset(d->delay, 0, sizeof d->delay);
      return size;
    }
  }
  return size;
}
