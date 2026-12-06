/* MPEG audio layer III (<mx/mp3.h>; ISO 11172-3 2.4.3.4 and annex 3-A,
   ISO 13818-3 2.4.3.2). The Huffman codes and scale factor bands are the
   standards' (mp3_tab.h), the synthesis window layer II's (mpa_window.h);
   the code is maxsdk's.

   Floating point: the EE's FPU multiplies and adds a single in a cycle. The
   tables the standard gives as formulas (x^4/3, the IMDCTs' cosines and
   windows) are made by the first mx_mp3_init. */

#include <mx/mp3.h>
#include <mx/string.h>

#include "mp3_tab.h"
#include "mpa_window.h"

/* ---- the tables made once ---------------------------------------------------- */

#define PI 3.14159265358979f

static u8 ready;
static float pow43[8207];      /* x^(4/3) */
static float win36[4][36];     /* by block type: normal, start, (short: below), stop */
static float win12[12];
static float c36[18][18];      /* the 36-point IMDCT, its 18 sums (the rest by symmetry) */
static float c12[6][6];        /* the 12-point IMDCT's 6 */
static float aa_cs[8], aa_ca[8]; /* the alias reduction's butterflies */
static float is_l[7], is_r[7]; /* MPEG-1 intensity stereo: tan(pos pi / 12) / (1 + tan), 1 / (1 + tan) */
static float lsf_io[2][32];    /* MPEG-2 intensity stereo: 2^(-n / 4), 2^(-n / 2) */
static float lee[31];          /* the synthesis DCT's 1 / (2 cos((2k + 1) pi / 2N)) */
static float swin[512];        /* the synthesis window, D / 2 (the samples come out x 32768) */
static u16 band_index[9][23];  /* the long blocks' scale factor bands: their first line */
static u32 hcode[1378];        /* the Huffman codes, left aligned, by list in the order of their values */
static u16 hstart[16];         /* a list's first code */
static u8 quad_a[64];          /* count1 table A by 6 bits: its value, and its length << 4 */

/* sin(pi n / d), from a polynomial over a quarter turn */
static float sin_pi(s32 n, s32 d) {
  n %= 2 * d;
  if (n < 0)
    n += 2 * d;
  float sign = 1;
  if (n >= d)
    n -= d, sign = -1;
  if (2 * n > d)
    n = d - n; /* sin(pi - x) */
  float x = PI * (float)n / (float)d, x2 = x * x, t = x, s = x;
  for (int k = 2; k < 16; k += 2) {
    t *= -x2 / (float)(k * (k + 1));
    s += t;
  }
  return sign * s;
}
static float cos_pi(s32 n, s32 d) { return sin_pi(2 * n + d, 2 * d); }

static float cbrt_f(float x) {
  float y = x < 1 ? 1 : x; /* above the root: cbrt(x) <= x */
  for (int i = 0; i < 60; i++) { /* Newton, from above */
    float n = y - (y * y * y - x) / (3 * y * y);
    if (n >= y)
      break;
    y = n;
  }
  return y;
}

static void make_tables(void) {
  for (u32 i = 0; i < 8207; i++)
    pow43[i] = (float)i * cbrt_f((float)i);
  for (u32 i = 0; i < 36; i++) {
    float s = sin_pi(2 * (s32)i + 1, 72);
    win36[0][i] = s;
    win36[1][i] = i < 18 ? s : i < 24 ? 1 : i < 30 ? sin_pi(2 * ((s32)i - 18) + 1, 24) : 0;
    win36[3][i] = i < 6 ? 0 : i < 12 ? sin_pi(2 * ((s32)i - 6) + 1, 24) : i < 18 ? 1 : s;
  }
  for (u32 i = 0; i < 12; i++)
    win12[i] = sin_pi(2 * (s32)i + 1, 24);
  /* x[i] = sum X[k] cos(pi / 72 (2i + 1 + 18)(2k + 1)): for i < 9 the
     samples 9..17 below, with i' = 17 - i the same negated; 18..26 by
     i' = 53 - i, the same */
  for (u32 i = 0; i < 18; i++)
    for (u32 k = 0; k < 18; k++)
      c36[i][k] = cos_pi((2 * (s32)(i + 9) + 1 + 18) * (2 * (s32)k + 1), 72);
  for (u32 i = 0; i < 6; i++)
    for (u32 k = 0; k < 6; k++)
      c12[i][k] = cos_pi((2 * (s32)(i + 3) + 1 + 6) * (2 * (s32)k + 1), 24);
  static const float c[8] = {-0.6f, -0.535f, -0.33f, -0.185f, -0.095f, -0.041f, -0.0142f, -0.0037f};
  for (u32 i = 0; i < 8; i++) {
    float r = 1 / __builtin_sqrtf(1 + c[i] * c[i]);
    aa_cs[i] = r, aa_ca[i] = c[i] * r;
  }
  for (u32 p = 0; p < 7; p++) {
    float s = sin_pi((s32)p, 12), co = cos_pi((s32)p, 12);
    is_l[p] = s / (s + co), is_r[p] = co / (s + co);
  }
  for (u32 n = 0; n < 32; n++) {
    float a = 1, b = 1;
    for (u32 k = 0; k < n; k++)
      a *= 0.840896415f, b *= 0.707106781f;
    lsf_io[0][n] = a, lsf_io[1][n] = b;
  }
  for (u32 n = 32, at = 0; n >= 2; at += n / 2, n /= 2)
    for (u32 k = 0; k < n / 2; k++)
      lee[at + k] = 1 / (2 * cos_pi(2 * (s32)k + 1, 2 * (s32)n));
  for (u32 i = 0; i < 512; i++)
    swin[i] = (float)mpa_window[i] * 0.5f;
  for (u32 s = 0; s < 9; s++) {
    u32 k = 0;
    for (u32 b = 0; b < 22; b++)
      band_index[s][b] = (u16)k, k += band_long[s][b];
    band_index[s][22] = (u16)k;
  }
  /* the codes: each the one before plus one at its length */
  u32 at = 0;
  for (u32 t = 0; t < 15; t++) {
    hstart[t + 1] = (u16)at;
    u32 code = 0;
    for (u32 i = 0; i < huff_count[t]; i++, at++) {
      hcode[at] = code;
      code += 1u << (32 - huff_lens[at]);
    }
  }
  for (u32 s = 0; s < 16; s++)
    for (u32 f = 0; f < 1u << (6 - quad_bits[s]); f++)
      quad_a[quad_code[s] << (6 - quad_bits[s]) | f] = (u8)(s | quad_bits[s] << 4);
  ready = 1;
}

void mx_mp3_init(struct mx_mp3 *d) {
  if (!ready)
    make_tables();
  memset(d, 0, sizeof *d);
}

/* ---- bits -------------------------------------------------------------------- */

struct bits {
  const u8 *p;
  u32 pos;
};
static inline u32 peek(const struct bits *b) {
  const u8 *q = b->p + (b->pos >> 3);
  u32 v = (u32)q[0] << 24 | (u32)q[1] << 16 | (u32)q[2] << 8 | q[3], s = b->pos & 7;
  return s ? v << s | q[4] >> (8 - s) : v;
}
static inline u32 get(struct bits *b, u32 n) {
  if (!n)
    return 0;
  u32 v = peek(b) >> (32 - n);
  b->pos += n;
  return v;
}

/* The code of list t at b: its x << 4 | y. The codes are in the order of
   their values, so it is the last that is not above the next 32 bits. */
static inline u32 huff(struct bits *b, u32 t) {
  u32 v = peek(b), lo = hstart[t], hi = lo + huff_count[t - 1] - 1;
  while (lo < hi) {
    u32 mid = (lo + hi + 1) >> 1;
    if (hcode[mid] <= v)
      lo = mid;
    else
      hi = mid - 1;
  }
  b->pos += huff_lens[lo];
  return huff_syms[lo];
}

/* ---- a granule --------------------------------------------------------------- */

struct gran {
  u32 part23, big, gain, sfc;
  u8 type, mixed, table[3], sbg[3], r0, r1, pre, sfs, c1;
  /* the scale factors: long_end of the long bands, then the short bands
     from short_start, three each */
  u8 long_end, short_start;
  u8 sf[40], sfmax[40]; /* MPEG-2: the largest each could be (an intensity position that is not one) */
  u8 lsf_is_scale;
  u32 nz; /* lines decoded (the rest are zero) */
};

/* MPEG-1 scale factors (2.4.2.7: scfsi lets granule 1 keep granule 0's) */
static void sf_mpeg1(struct bits *b, struct gran *g, const struct gran *g0, u32 scfsi, u32 gr) {
  u32 s1 = slen_of[0][g->sfc], s2 = slen_of[1][g->sfc], j = 0;
  if (g->type == 2) {
    for (u32 i = 0; i < (g->mixed ? 17u : 18u); i++)
      g->sf[j++] = (u8)get(b, s1);
    for (u32 i = 0; i < 18; i++)
      g->sf[j++] = (u8)get(b, s2);
    g->sf[j++] = 0, g->sf[j++] = 0, g->sf[j++] = 0;
    return;
  }
  for (u32 k = 0; k < 4; k++) {
    u32 n = k ? 5 : 6;
    if (gr && scfsi & (8 >> k))
      memcpy(g->sf + j, g0->sf + j, n);
    else
      for (u32 i = 0; i < n; i++)
        g->sf[j + i] = (u8)get(b, k < 2 ? s1 : s2);
    j += n;
  }
  g->sf[21] = 0;
}

/* MPEG-2 scale factors (13818-3 2.4.3.2): the right channel of intensity
   stereo has its own kinds */
static void sf_lsf(struct bits *b, struct gran *g, u32 is_right) {
  u32 s[4] = {0}, kind, c = g->sfc;
  if (!is_right) {
    if (c < 400)
      s[0] = (c >> 4) / 5, s[1] = (c >> 4) % 5, s[2] = (c & 15) >> 2, s[3] = c & 3, kind = 0;
    else if (c < 500)
      c -= 400, s[0] = (c >> 2) / 5, s[1] = (c >> 2) % 5, s[2] = c & 3, kind = 1;
    else
      c -= 500, s[0] = c / 3, s[1] = c % 3, kind = 2, g->pre = 1;
  } else {
    g->lsf_is_scale = c & 1;
    c >>= 1;
    if (c < 180)
      s[0] = c / 36, s[1] = c % 36 / 6, s[2] = c % 36 % 6, kind = 3;
    else if (c < 244)
      c -= 180, s[0] = (c & 63) >> 4, s[1] = (c & 15) >> 2, s[2] = c & 3, kind = 4;
    else
      c -= 244, s[0] = c / 3, s[1] = c % 3, kind = 5;
  }
  u32 blk = g->type == 2 ? (g->mixed ? 2 : 1) : 0, j = 0;
  for (u32 k = 0; k < 4; k++)
    for (u32 i = 0; i < lsf_nsf[kind][blk * 4 + k]; i++, j++) {
      g->sf[j] = (u8)get(b, s[k]);
      g->sfmax[j] = (u8)((1u << s[k]) - 1);
    }
  for (; j < 40; j++)
    g->sf[j] = 0, g->sfmax[j] = 0;
}

/* The Huffman coded lines (2.4.2.7 big_values, count1) into q, until the
   granule's bits end at end */
static void lines(struct bits *b, struct gran *g, u32 end, u32 sri, s32 *q) {
  u32 big = g->big * 2, r1, r2;
  if (g->type) { /* window switching: region 0 is fixed */
    r1 = g->type == 2 ? 36 : sri <= 2 ? 36 : 54;
    r2 = 576;
  } else {
    u32 j = g->r0 + g->r1 + 2u;
    r1 = band_index[sri][g->r0 + 1];
    r2 = band_index[sri][j < 22 ? j : 22];
  }
  r1 = r1 < big ? r1 : big;
  r2 = r2 < big ? r2 : big;
  u32 i = 0;
  for (u32 reg = 0; reg < 3; reg++) {
    u32 to = reg == 0 ? r1 : reg == 1 ? r2 : big, t = huff_of[g->table[reg]][0], lb = huff_of[g->table[reg]][1];
    if (!t) {
      for (; i < to; i++)
        q[i] = 0;
      continue;
    }
    for (; i < to; i += 2) {
      u32 s = huff(b, t);
      s32 x = (s32)(s >> 4), y = (s32)(s & 15);
      if (x == 15 && lb)
        x += (s32)get(b, lb);
      if (x && get(b, 1))
        x = -x;
      if (y == 15 && lb)
        y += (s32)get(b, lb);
      if (y && get(b, 1))
        y = -y;
      q[i] = x, q[i + 1] = y;
    }
  }
  /* count1: four lines of -1, 0 or 1 a code, while there are bits; a code
     that goes past the end is not one */
  while (i + 4 <= 576 && b->pos < end) {
    u32 s;
    if (!g->c1) {
      u32 e = quad_a[peek(b) >> 26];
      b->pos += e >> 4;
      s = e & 15;
    } else {
      s = 15 - get(b, 4);
    }
    s32 v[4];
    for (u32 k = 0; k < 4; k++)
      v[k] = s & (8 >> k) ? (get(b, 1) ? -1 : 1) : 0;
    if (b->pos > end)
      break;
    q[i] = v[0], q[i + 1] = v[1], q[i + 2] = v[2], q[i + 3] = v[3];
    i += 4;
  }
  g->nz = i;
  for (; i < 576; i++)
    q[i] = 0;
}

/* 2^(n / 4) */
static float pow2q(s32 n) {
  static const float frac[4] = {1.0f, 1.189207115f, 1.414213562f, 1.681792831f};
  s32 e = n >> 2; /* rounds down: frac below is the rest */
  if (e < -126)
    return 0;
  union {
    u32 u;
    float f;
  } p = {(u32)(e + 127) << 23};
  return p.f * frac[n & 3];
}

static inline float dequant(s32 v, float f) {
  if (!v)
    return 0;
  u32 a = (u32)(v < 0 ? -v : v);
  float x = pow43[a < 8207 ? a : 8206] * f;
  return v < 0 ? -x : x;
}

/* The bands of a granule in the order of its lines (short ones by window):
   first line, width, their scale factor, and which window (3: long) */
struct band {
  u16 start;
  u8 width, sf, win, last; /* last: the band without a scale factor of its own */
};
static u32 bands(const struct gran *g, u32 sri, struct band *out) {
  u32 n = 0, line = 0;
  u32 long_end = g->type == 2 ? (g->mixed ? (sri <= 2 ? 8u : 6u) : 0u) : 22u;
  for (u32 sfb = 0; sfb < long_end; sfb++) {
    out[n++] = (struct band){(u16)line, band_long[sri][sfb], (u8)sfb, 3, sfb == 21};
    line += band_long[sri][sfb];
  }
  if (g->type == 2)
    for (u32 sfb = g->mixed ? 3 : 0, j = long_end; sfb < 13; sfb++)
      for (u32 w = 0; w < 3; w++, j++) {
        out[n++] = (struct band){(u16)line, band_short[sri][sfb], (u8)j, (u8)w, sfb == 12};
        line += band_short[sri][sfb];
      }
  return n;
}

/* The lines' values (2.4.3.4.7): x^4/3 times 2^((gain - 210) / 4), each
   band's scale factor and the short windows' subblock gain */
static void requant(const struct gran *g, const struct band *bd, u32 nb, const s32 *q, float *xr) {
  s32 base = (s32)g->gain - 210;
  u32 shift = 1 + g->sfs;
  for (u32 b = 0; b < nb; b++) {
    const struct band *p = &bd[b];
    u32 to = p->start + p->width;
    if (p->start >= g->nz) {
      for (u32 i = p->start; i < 576 && i < to; i++)
        xr[i] = 0;
      continue;
    }
    s32 e = base;
    if (p->win == 3)
      e -= (s32)((g->sf[p->sf] + (g->pre ? pretab[p->sf] : 0)) << shift);
    else
      e -= 8 * g->sbg[p->win] + (s32)(g->sf[p->sf] << shift);
    float f = pow2q(e);
    for (u32 i = p->start; i < to && i < 576; i++)
      xr[i] = dequant(q[i], f);
  }
}

/* Joint stereo (2.4.3.4.9): mid/side, and intensity above the right
   channel's last band with a line not zero (by window for short ones) */
static void stereo(struct gran *g0, struct gran *g1, u32 ms, u32 is, u32 lsf, u32 sri, float *l, float *r,
                   const s32 *qr) {
  struct band bd[40];
  u32 nb = bands(g1, sri, bd);
  u8 use_is[40] = {0};
  if (is) {
    /* from the top down per window: bands with nothing in the right channel */
    u8 found[4] = {0, 0, 0, 0};
    for (u32 b = nb; b--;) {
      u32 w = bd[b].win;
      u8 any = 0;
      for (u32 i = bd[b].start; i < bd[b].start + bd[b].width && i < 576; i++)
        if (qr[i]) {
          any = 1;
          break;
        }
      if (any)
        found[w] = 1;
      /* a long band of a mixed block: only while every short window is empty */
      if (w == 3 && g1->type == 2 && (found[0] | found[1] | found[2]))
        found[3] = 1;
      use_is[b] = !found[w];
    }
  }
  float sq = 0.707106781f;
  for (u32 b = 0; b < nb; b++) {
    u32 a = bd[b].start, e = a + bd[b].width;
    if (e > 576)
      e = 576;
    if (use_is[b]) {
      /* the band without a scale factor takes the one before it's position */
      u32 j = bd[b].last ? (bd[b].win == 3 ? bd[b].sf - 1u : bd[b].sf - 3u) : bd[b].sf;
      u32 pos = g1->sf[j];
      float kl, kr;
      if (!lsf) {
        if (pos >= 7)
          goto plain;
        kl = is_l[pos], kr = is_r[pos];
      } else {
        if (pos == g1->sfmax[j] && g1->sfmax[j])
          goto plain;
        float io = lsf_io[g1->lsf_is_scale][(pos + 1) >> 1];
        kl = pos & 1 ? io : 1, kr = pos & 1 || !pos ? 1 : lsf_io[g1->lsf_is_scale][pos >> 1];
      }
      for (u32 i = a; i < e; i++) {
        float m = l[i];
        l[i] = m * kl, r[i] = m * kr;
      }
      continue;
    }
  plain:
    if (ms)
      for (u32 i = a; i < e; i++) {
        float m = l[i], s = r[i];
        l[i] = (m + s) * sq, r[i] = (m - s) * sq;
      }
  }
  u32 nz = g0->nz > g1->nz ? g0->nz : g1->nz;
  if (is)
    nz = 576; /* the right channel's values came from the left's */
  g0->nz = g1->nz = nz;
}

/* Short blocks: the lines of a band's three windows interleaved, for the
   IMDCTs (2.4.3.4.8) */
static void reorder(const struct gran *g, u32 sri, float *xr, float *t) {
  u32 line = g->mixed ? 36 : 0;
  for (u32 sfb = g->mixed ? 3 : 0; sfb < 13; sfb++) {
    u32 w = band_short[sri][sfb];
    if (line + 3 * w > 576)
      w = (576 - line) / 3;
    for (u32 win = 0; win < 3; win++)
      for (u32 j = 0; j < w; j++)
        t[line + j * 3 + win] = xr[line + win * w + j];
    line += 3 * w;
  }
  u32 from = g->mixed ? 36 : 0;
  memcpy(xr + from, t + from, (line - from) * sizeof(float));
}

static void antialias(const struct gran *g, float *xr, u32 nsb) {
  u32 last = g->type == 2 ? (g->mixed ? 1 : 0) : nsb;
  if (last > 31)
    last = 31;
  for (u32 sb = 1; sb <= last; sb++)
    for (u32 i = 0; i < 8; i++) {
      float a = xr[18 * sb - 1 - i], b = xr[18 * sb + i];
      xr[18 * sb - 1 - i] = a * aa_cs[i] - b * aa_ca[i];
      xr[18 * sb + i] = b * aa_cs[i] + a * aa_ca[i];
    }
}

/* A subband's 18 lines to 18 samples: the IMDCT (2.4.3.4.10), its window,
   the halves added */
static void imdct36(const float *x, const float *win, float *over, float *out) {
  float y[18]; /* the IMDCT's samples 9..26: 0..8 are -(17..9), 27..35 are 26..18 */
  for (u32 i = 0; i < 18; i++) {
    float s = 0;
    for (u32 k = 0; k < 18; k++)
      s += x[k] * c36[i][k];
    y[i] = s;
  }
  for (u32 i = 0; i < 9; i++) {
    out[i] = over[i] - y[8 - i] * win[i];
    out[9 + i] = over[9 + i] + y[i] * win[9 + i];
    over[i] = y[9 + i] * win[18 + i];
    over[9 + i] = y[17 - i] * win[27 + i];
  }
}

static void imdct12(const float *x, float *over, float *out) {
  float z[36];
  memset(z, 0, sizeof z);
  for (u32 w = 0; w < 3; w++) {
    float y[6]; /* samples 3..8 of 12: 0..2 are -(5..3), 9..11 are 8..6 */
    for (u32 i = 0; i < 6; i++) {
      float s = 0;
      for (u32 k = 0; k < 6; k++)
        s += x[3 * k + w] * c12[i][k];
      y[i] = s;
    }
    float *o = z + 6 + 6 * w;
    for (u32 i = 0; i < 3; i++) {
      o[i] += -y[2 - i] * win12[i];
      o[3 + i] += y[i] * win12[3 + i];
      o[6 + i] += y[3 + i] * win12[6 + i];
      o[9 + i] += y[5 - i] * win12[9 + i];
    }
  }
  for (u32 i = 0; i < 18; i++) {
    out[i] = over[i] + z[i];
    over[i] = z[18 + i];
  }
}

/* X[n] = sum of x[k] cos((2k + 1) n pi / 2N) (as mp2.c, in floating point) */
static void dct(float *x, u32 n, const float *co) {
  float a[16], b[16];
  u32 h = n / 2;
  if (n == 1)
    return;
  for (u32 k = 0; k < h; k++) {
    a[k] = x[k] + x[n - 1 - k];
    b[k] = (x[k] - x[n - 1 - k]) * co[k];
  }
  dct(a, h, co + h);
  dct(b, h, co + h);
  for (u32 k = 0; k + 1 < h; k++) {
    x[2 * k] = a[k];
    x[2 * k + 1] = b[k] + b[k + 1];
  }
  x[n - 2] = a[h - 1];
  x[n - 1] = b[h - 1];
}

/* 32 subband samples to 32 samples of sound (3-A.2). out: every second s16. */
static void synth(struct mx_mp3 *d, u32 ch, float *s, s16 *out) {
  float *v = d->v[ch];
  u32 at = d->pos;
  dct(s, 32, lee);
  for (u32 i = 0; i < 16; i++)
    v[(at + i) & 1023] = s[16 + i];
  v[(at + 16) & 1023] = 0;
  for (u32 i = 17; i < 48; i++)
    v[(at + i) & 1023] = -s[48 - i];
  v[(at + 48) & 1023] = -s[0];
  for (u32 i = 49; i < 64; i++)
    v[(at + i) & 1023] = -s[i - 48];
  for (u32 j = 0; j < 32; j++) {
    float sum = 0;
    for (u32 i = 0; i < 8; i++) {
      sum += v[(at + i * 128 + j) & 1023] * swin[i * 64 + j];
      sum += v[(at + i * 128 + 96 + j) & 1023] * swin[i * 64 + 32 + j];
    }
    s32 o = (s32)(sum + (sum < 0 ? -0.5f : 0.5f));
    out[j * 2] = (s16)(o > 32767 ? 32767 : o < -32768 ? -32768 : o);
  }
}

/* ---- a frame ----------------------------------------------------------------- */

static const u16 rates[3] = {44100, 48000, 32000};
static const u16 kbits[2][15] = {{0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},
                                 {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}};

u32 mx_mp3_decode(struct mx_mp3 *d, const u8 *data, u32 bytes, s16 *out, u32 *frames, u32 *rate) {
  *frames = 0;
  u32 skip = 0;
  while (skip + 4 <= bytes && !(mx_mpa_layer(data + skip) == 3 && (data[skip + 1] >> 3 & 3) != 1))
    skip++;
  if (skip)
    return skip;
  if (bytes < 4)
    return 0;
  u32 ver = data[1] >> 3 & 3, lsf = ver != 3, crc = !(data[1] & 1);
  u32 br = data[2] >> 4, sr = data[2] >> 2 & 3, pad = data[2] >> 1 & 1;
  u32 mode = data[3] >> 6, ext = data[3] >> 4 & 3;
  if (!br || br == 15 || sr == 3)
    return 1; /* no frame after all (or free format): on from the next byte */
  u32 sri = sr + (ver == 3 ? 0 : ver == 2 ? 3 : 6);
  u32 hz = rates[sr] >> (ver == 3 ? 0 : ver == 2 ? 1 : 2);
  u32 size = (lsf ? 72000u : 144000u) * kbits[lsf][br] / hz + pad;
  if (bytes < size)
    return 0;
  *rate = hz;

  /* the side information (2.4.1.7) */
  struct bits b = {data, 32 + (crc ? 16 : 0)};
  u32 nch = mode == 3 ? 1 : 2, ngr = lsf ? 1 : 2;
  u32 ms = mode == 1 && ext & 2, is = mode == 1 && ext & 1;
  u32 mdb = get(&b, lsf ? 8 : 9);
  get(&b, lsf ? nch : (nch == 1 ? 5 : 3));
  u32 scfsi[2] = {0, 0};
  if (!lsf)
    for (u32 ch = 0; ch < nch; ch++)
      scfsi[ch] = get(&b, 4);
  struct gran gr[2][2];
  u8 bad = 0;
  for (u32 g = 0; g < ngr; g++)
    for (u32 ch = 0; ch < nch; ch++) {
      struct gran *p = &gr[g][ch];
      memset(p, 0, sizeof *p);
      p->part23 = get(&b, 12);
      p->big = get(&b, 9);
      p->gain = get(&b, 8);
      p->sfc = get(&b, lsf ? 9 : 4);
      if (get(&b, 1)) {
        p->type = (u8)get(&b, 2);
        p->mixed = (u8)get(&b, 1);
        p->table[0] = (u8)get(&b, 5), p->table[1] = (u8)get(&b, 5);
        for (u32 w = 0; w < 3; w++)
          p->sbg[w] = (u8)get(&b, 3);
        if (!p->type)
          bad = 1;
      } else {
        for (u32 k = 0; k < 3; k++)
          p->table[k] = (u8)get(&b, 5);
        p->r0 = (u8)get(&b, 4), p->r1 = (u8)get(&b, 3);
      }
      if (!lsf)
        p->pre = (u8)get(&b, 1);
      p->sfs = (u8)get(&b, 1);
      p->c1 = (u8)get(&b, 1);
      if (p->big > 288)
        bad = 1;
    }

  /* the main data: this frame's after the bytes before it (the reservoir) */
  u32 side_end = b.pos >> 3, md = size > side_end ? size - side_end : 0;
  if (d->res_have > 1024) { /* only the last 511 bytes can be wanted */
    memmove(d->res, d->res + d->res_have - 512, 512);
    d->res_have = 512;
  }
  u32 have = d->res_have;
  if (md > sizeof d->res - 8 - have)
    md = sizeof d->res - 8 - have;
  memcpy(d->res + have, data + side_end, md);
  d->res_have = have + md;
  memset(d->res + d->res_have, 0, 8);

  u32 n = 576 * ngr;
  *frames = n;
  if (bad || mdb > have) { /* the main data begins before what is here: silence */
    memset(out, 0, n * 4);
    return size;
  }
  struct bits m = {d->res, (have - mdb) * 8};
  u32 end_bits = d->res_have * 8;

  float(*xr)[576] = d->xr;
  s32(*q)[576] = d->q;
  struct band bd[40];
  for (u32 g = 0; g < ngr; g++) {
    for (u32 ch = 0; ch < nch; ch++) {
      struct gran *p = &gr[g][ch];
      u32 start = m.pos, end = start + p->part23;
      if (end > end_bits)
        end = end_bits;
      if (!lsf)
        sf_mpeg1(&m, p, &gr[0][ch], scfsi[ch], g);
      else
        sf_lsf(&m, p, is && ch == 1);
      lines(&m, p, end, sri, q[ch]);
      m.pos = end;
      u32 nb = bands(p, sri, bd);
      requant(p, bd, nb, q[ch], xr[ch]);
    }
    if (nch == 2 && (ms || is))
      stereo(&gr[g][0], &gr[g][1], ms, is, lsf, sri, xr[0], xr[1], q[1]);
    float(*pcm)[32] = d->pcm;
    for (u32 ch = 0; ch < nch; ch++) {
      struct gran *p = &gr[g][ch];
      float *x = xr[ch], *over = d->over[ch];
      if (p->type == 2)
        reorder(p, sri, x, d->tmp);
      u32 nsb = (p->nz + 17) / 18 + 1; /* the alias reduction reaches into the next */
      if (nsb > 32)
        nsb = 32;
      antialias(p, x, nsb);
      float o[18];
      for (u32 sb = 0; sb < 32; sb++) {
        if (sb >= nsb) {
          for (u32 i = 0; i < 18; i++)
            o[i] = over[sb * 18 + i], over[sb * 18 + i] = 0;
        } else if (p->type == 2 && !(p->mixed && sb < 2)) {
          imdct12(x + sb * 18, over + sb * 18, o);
        } else {
          u32 t = p->type == 2 ? 0 : p->type;
          imdct36(x + sb * 18, win36[t], over + sb * 18, o);
        }
        for (u32 i = 0; i < 18; i++)
          pcm[i][sb] = sb & i & 1 ? -o[i] : o[i]; /* the odd subbands' odd samples inverted */
      }
      u32 pos = d->pos;
      for (u32 t = 0; t < 18; t++) {
        d->pos = (d->pos - 64) & 1023;
        synth(d, ch, pcm[t], out + (g * 18 + t) * 64 + ch);
      }
      if (ch + 1 < nch)
        d->pos = pos; /* the other channel's turn on the same places */
    }
    if (nch == 1)
      for (u32 i = 0; i < 576; i++)
        out[(g * 576 + i) * 2 + 1] = out[(g * 576 + i) * 2];
  }
  return size;
}
