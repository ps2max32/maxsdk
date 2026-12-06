/* MPEG-4 part 2 video (ISO 14496-2) in <mx/mpeg.h>: the Simple and
   Advanced Simple Profile as Xvid and ffmpeg write them by default, without
   quarter pixels, global motion compensation (S-VOPs are skipped),
   interlace and data partitioning. Video packets (resync markers: ffmpeg's
   encoder writes one a thread) are read: the predictions do not reach
   into the macroblocks of the packets before.

   The EE reads a VOP's macroblocks: their types and vectors, their blocks'
   coefficients (intra DC and AC predicted, inverse quantized). The blocks
   go to the IPU as MPEG-2 macroblocks for its IDCT: each one's
   coefficients written with table B.14's codes into a stream that BDEC
   reads as non-intra blocks with a flat matrix of 16 and a quantizer
   scale of 1, which gives each coefficient back as it is
   ((2 QF + sign) 16 / 32 = QF). The IPU then applies MPEG-2's mismatch
   control (MPEG-4's H.263 quantization has none: a coefficient 63 one off
   in a block with an even sum, within 1 of the exact IDCT all the same)
   and keeps its output within -256 .. 255 (no difference once the
   prediction is added). The prediction is the MPEG-2 decoder's (vpred.h),
   with MPEG-4's rounding control, 8 x 8 blocks (4 vectors, direct mode)
   and vectors that point outside the picture (its edge repeated, at the
   macroblocks' edge as Xvid and ffmpeg do).

   A VOP is decoded a band of macroblock rows at a time: the rows read
   (their macroblocks noted, their blocks written for the IPU) while the
   stream has room for another row, then the band's macroblocks predicted
   and put together as in mpeg.c, BDEC beside the EE. */

#include <mx/cpu.h>
#include <mx/dma.h>
#include <mx/ipu.h>
#include <mx/mem.h>
#include <mx/mpeg.h>
#include <mx/timer.h>
#include <mx/string.h>
#include <mx/vpic.h>

#define PROF(x)
#include "vpred.h"
#include "m4v.h"
#include "m4v_tab.h"

/* ---- the bit stream ---------------------------------------------------------- */

struct bs {
  const u8 *buf;
  u32 size, i; /* bytes, the next byte to load */
  u64 c;       /* the next bits, the first in bit 63 */
  int n;       /* valid bits in c */
};
static inline void fill(struct bs *b) {
  if (b->n <= 32 && b->i + 4 <= b->size) { /* mostly: 32 bits */
    u32 w;
    __builtin_memcpy(&w, b->buf + b->i, 4);
    b->c |= (u64)__builtin_bswap32(w) << (32 - b->n);
    b->n += 32, b->i += 4;
    return;
  }
  while (b->n <= 56) {
    u64 v = b->i < b->size ? b->buf[b->i] : 0;
    b->i++;
    b->c |= v << (56 - b->n);
    b->n += 8;
  }
}
static inline u32 show(struct bs *b, int k) {
  if (b->n < k)
    fill(b);
  return (u32)(b->c >> (64 - k));
}
static inline void skip(struct bs *b, int k) {
  b->c <<= k;
  b->n -= k;
}
static inline u32 get(struct bs *b, int k) {
  if (!k)
    return 0;
  u32 v = show(b, k);
  skip(b, k);
  return v;
}
static inline u32 bitpos(const struct bs *b) { return b->i * 8 - (u32)b->n; }
static void seek(struct bs *b, const u8 *buf, u32 size, u32 bit) {
  b->buf = buf, b->size = size;
  b->i = bit >> 3, b->c = 0, b->n = 0;
  fill(b);
  skip(b, (int)(bit & 7));
}
/* The next start code (00 00 01) at or after byte from; size if none */
static u32 next_code(const u8 *p, u32 from, u32 size) {
  for (u32 i = from; i + 3 <= size; i++)
    if (!p[i] && !p[i + 1] && p[i + 2] == 1)
      return i;
  return size;
}

/* ---- variable-length codes ------------------------------------------------------ */

struct vlc {
  u16 *t; /* by the next `bits` bits: value << 4 | length; 0: no code */
  int bits;
};
static void vlc_init(struct vlc *v, u16 *t, int bits) {
  v->t = t, v->bits = bits;
  memset(t, 0, sizeof(u16) << bits);
}
static void vlc_add(struct vlc *v, u32 code, int len, u32 val) {
  if (!len)
    return;
  u32 from = code << (v->bits - len), n = 1u << (v->bits - len);
  for (u32 s = 0; s < n; s++)
    v->t[from + s] = (u16)(val << 4 | (u32)len);
}
static inline int vlc(struct bs *b, const struct vlc *v) {
  u32 e = v->t[show(b, v->bits)];
  if (!e)
    return -1;
  skip(b, (int)(e & 15));
  return (int)(e >> 4);
}

/* run-level codes of the coefficients (102 and an escape) */
struct rl {
  struct vlc v;
  const s8 *run, *level;
  int last_from;
  u8 max_level[2][64], max_run[2][32];
};
static void rl_init(struct rl *r, u16 *t, const u16 (*codes)[2], const s8 *run, const s8 *level, int last_from) {
  vlc_init(&r->v, t, 12);
  for (u32 i = 0; i < 103; i++)
    vlc_add(&r->v, codes[i][0], codes[i][1], i);
  r->run = run, r->level = level, r->last_from = last_from;
  memset(r->max_level, 0, sizeof r->max_level);
  memset(r->max_run, 0, sizeof r->max_run);
  for (int i = 0; i < 102; i++) {
    int l = i >= last_from;
    if (level[i] > r->max_level[l][run[i]])
      r->max_level[l][run[i]] = (u8)level[i];
    if (run[i] > r->max_run[l][level[i]])
      r->max_run[l][level[i]] = (u8)run[i];
  }
}

/* ---- the decoder's state ------------------------------------------------------------ */

enum { T_I, T_P, T_B, T_S };
enum { MB_SKIP, MB_INTRA, MB_INTER, MB_INTER4V, MB_DIRECT, MB_FWD, MB_BWD, MB_BI };

/* a macroblock as read, for the prediction */
struct rec {
  u8 kind; /* MB_* */
  u8 cbp;  /* blocks written for the IPU: block n at 32 >> n */
  u8 four; /* vectors per 8 x 8 block */
  u8 pad;
  s16 mv[4][2]; /* forward (P: the one), per 8 x 8 block (all four alike but when four) */
  s16 bv[4][2]; /* B: backward */
};

#define TAGS4 20 /* an item's toSPR chain: 2 directions, 5 blocks, 2 columns */

struct m4v {
  /* the video object layer */
  int width, height, mbw, mbh, time_bits, time_res, quant_type;
  u8 iq[64], nq[64]; /* the matrices, natural order */
  /* the VOP: its header read by mx__m4v_headers */
  int type, rounding, dc_thr, q, fcode_f, fcode_b;
  int resync, mbn_bits; /* video packets may come; their macroblock number's bits */
  int start;            /* the video packet's first macroblock */
  u32 hdr_pos, hdr_bits; /* the VOP's start code; its macroblocks this many bits after it */
  int time_base, last_time_base, last_nonb, pp_time, pb_time;
  int err;
  /* prediction state: DC and AC of intra blocks in rings of block rows
     (luma 4 rows of lw, chroma 2 rows of cw, a border column left) */
  int lw, cw, gw; /* ring widths; the vectors' grid width */
  s16 *dcv[3];
  s16 (*acv[3])[16]; /* first column [1..7], first row [9..15], levels */
  u8 *qs;            /* each macroblock's quantizer */
  s16 (*mvs)[2];     /* the last P picture's vectors per 8 x 8 block (a border left, top, right) */
  u8 *skip;          /* the last P picture's macroblocks passed over */
  u8 *is4v;          /* the last P picture's 4V macroblocks */
  int skip_valid;
  s16 last_mv[2][2]; /* B: the vectors before, forward and backward */
  /* tables */
  struct vlc dcl, dcc, mi, mp, cbpy, mvv, mbb;
  struct rl rli, rlp;
  u16 t_dcl[1 << 12], t_dcc[1 << 12], t_mi[1 << 9], t_mp[1 << 13], t_cbpy[1 << 6], t_mv[1 << 13],
      t_mbb[1 << 4], t_rli[1 << 12], t_rlp[1 << 12];
  u32 b14[32][41]; /* MPEG-2's code for (run, level): code << 8 | length; 0: escape */
  s16 blk[6][64]; /* zero but where the lists say */
  u8 nzl[6][64];  /* each block's coefficients there (natural order positions) */
  u8 nzn[6];
  u8 izz[64];     /* zigzag index of a natural position */
  /* the picture */
  struct rec *recs;
  u8 *stream; /* pinned: the band's blocks for the IPU */
  u32 stream_max, row_max;
  u64 acc;
  u32 accn, wbytes;
  u64 *tags; /* pinned, UCAB: two items' toSPR chains */
  u32 tags_pa;
  void *mem; /* the grids and records */
};

static void m4v_init(struct m4v *v) {
  vlc_init(&v->dcl, v->t_dcl, 12);
  vlc_init(&v->dcc, v->t_dcc, 12);
  for (u32 i = 0; i < 13; i++) {
    vlc_add(&v->dcl, m4_dc_lum[i][0], m4_dc_lum[i][1], i);
    vlc_add(&v->dcc, m4_dc_chrom[i][0], m4_dc_chrom[i][1], i);
  }
  vlc_init(&v->mi, v->t_mi, 9);
  for (u32 i = 0; i < 9; i++)
    vlc_add(&v->mi, m4_mcbpc_i_code[i], m4_mcbpc_i_bits[i], i);
  vlc_init(&v->mp, v->t_mp, 13);
  for (u32 i = 0; i < 28; i++)
    vlc_add(&v->mp, m4_mcbpc_p_code[i], m4_mcbpc_p_bits[i], i);
  vlc_init(&v->cbpy, v->t_cbpy, 6);
  for (u32 i = 0; i < 16; i++)
    vlc_add(&v->cbpy, m4_cbpy[i][0], m4_cbpy[i][1], i);
  vlc_init(&v->mvv, v->t_mv, 13);
  for (u32 i = 0; i < 33; i++)
    vlc_add(&v->mvv, m4_mv[i][0], m4_mv[i][1], i);
  vlc_init(&v->mbb, v->t_mbb, 4);
  for (u32 i = 0; i < 4; i++)
    vlc_add(&v->mbb, m4_mbtype_b[i][0], m4_mbtype_b[i][1], i);
  rl_init(&v->rli, v->t_rli, m4_intra_vlc, m4_intra_run, m4_intra_level, M4_INTRA_LAST);
  rl_init(&v->rlp, v->t_rlp, m4_inter_vlc, m4_inter_run, m4_inter_level, M4_INTER_LAST);
  for (int i = 0; i < 64; i++)
    v->izz[m4_zigzag[i]] = (u8)i;
  memset(v->blk, 0, sizeof v->blk);
  memset(v->b14, 0, sizeof v->b14);
  for (u32 i = 0; i < 111; i++)
    if (m2_run[i] < 32 && m2_level[i] <= 40)
      v->b14[m2_run[i]][m2_level[i]] = (u32)m2_b14[i][0] << 8 | m2_b14[i][1];
}

/* the grids and buffers for a picture of v's size; 0, or -1 */
static int m4v_alloc(struct m4v *v) {
  int mbs = v->mbw * v->mbh;
  v->lw = 2 * v->mbw + 1, v->cw = v->mbw + 1, v->gw = 2 * v->mbw + 2;
  u32 dc = (u32)(4 * v->lw + 4 * v->cw) * 2, ac = (u32)(4 * v->lw + 4 * v->cw) * 32;
  u32 mv = (u32)((2 * v->mbh + 1) * v->gw) * 4, recs = (u32)mbs * sizeof(struct rec);
  u32 bytes = recs + ac + mv + dc + 3u * (u32)mbs + 64;
  u8 *p = v->mem = mx_heap_alloc(mx_heap_pinned, bytes, 64);
  /* the stream: three rows at their largest (every coefficient an escape),
     256 KiB at least */
  v->row_max = (u32)v->mbw * 6 * (64 * 24 + 2) / 8 + 64;
  v->stream_max = 3 * v->row_max < (256u << 10) ? 256u << 10 : 3 * v->row_max;
  u8 *s = v->stream = mx_dma_alloc(v->stream_max + 2 * TAGS4 * 16 + 1024);
  if (!p || !s)
    return -1;
  v->recs = (struct rec *)(void *)p, p += recs;
  v->acv[0] = (s16(*)[16])(void *)p, p += 4 * v->lw * 32;
  v->acv[1] = (s16(*)[16])(void *)p, p += 2 * v->cw * 32;
  v->acv[2] = (s16(*)[16])(void *)p, p += 2 * v->cw * 32;
  v->mvs = (s16(*)[2])(void *)p, p += mv;
  v->dcv[0] = (s16 *)(void *)p, p += 4 * v->lw * 2;
  v->dcv[1] = (s16 *)(void *)p, p += 2 * v->cw * 2;
  v->dcv[2] = (s16 *)(void *)p, p += 2 * v->cw * 2;
  v->qs = p, p += mbs;
  v->skip = p, p += mbs;
  v->is4v = p;
  u64 *t = (u64 *)(void *)(s + ((v->stream_max + 1024 + 63) & ~63u));
  v->tags = MX_UCAB(t);
  v->tags_pa = mx_paddr_of(t).v;
  return 0;
}

void mx__m4v_free(struct mx_mpeg *m) {
  struct m4v *v = m->m4v;
  if (!v)
    return;
  if (v->mem)
    mx_heap_free(mx_heap_pinned, v->mem);
  if (v->stream)
    mx_dma_free(v->stream);
  mx_heap_free(mx_heap_pinned, v);
  m->m4v = 0;
}

/* ---- headers ------------------------------------------------------------------------- */

int mx__m4v_is(const u8 *buf, u32 size, u32 pos) {
  for (;;) {
    pos = next_code(buf, pos, size);
    if (pos + 4 > size)
      return 0;
    u32 c = buf[pos + 3];
    if (c == 0xB3) /* MPEG-1/2's sequence header */
      return 0;
    if (c == 0xB0 || c == 0xB5 || c <= 0x2F)
      return 1;
    pos += 4;
  }
}

static void matrix(struct bs *b, u8 *mat) {
  u32 last = 0, i = 0;
  for (; i < 64; i++) {
    u32 x = get(b, 8);
    if (!x)
      break;
    mat[m4_zigzag[i]] = (u8)(last = x);
  }
  for (; i < 64; i++)
    mat[m4_zigzag[i]] = (u8)last;
}

/* video_object_layer(): 0, or what is not decoded (a number) */
static int vol(struct m4v *v, struct mx_mpeg *m, struct bs *b) {
  skip(b, 1); /* random_accessible_vol */
  skip(b, 8); /* video_object_type_indication */
  int verid = 1;
  if (get(b, 1)) {
    verid = (int)get(b, 4);
    skip(b, 3);
  }
  u32 ar = get(b, 4);
  if (ar == 15)
    skip(b, 16);
  if (get(b, 1)) { /* vol_control_parameters */
    skip(b, 3);    /* chroma_format, low_delay */
    if (get(b, 1)) {
      skip(b, 15 + 1 + 15 + 1 + 15 + 1 + 3 + 11 + 1 + 15 + 1);
      skip(b, 15 + 1);
    }
  }
  if (get(b, 2))
    return 1; /* not rectangular */
  skip(b, 1);
  u32 res = get(b, 16);
  skip(b, 1);
  int tb = 1;
  while ((res - 1) >> tb)
    tb++;
  v->time_bits = tb;
  v->time_res = (int)res;
  u32 fixed = 0;
  if (get(b, 1))
    fixed = get(b, tb);
  skip(b, 1);
  v->width = (int)get(b, 13);
  skip(b, 1);
  v->height = (int)get(b, 13);
  skip(b, 1);
  if (get(b, 1))
    return 2; /* interlaced */
  skip(b, 1); /* obmc_disable */
  if (get(b, verid == 1 ? 1 : 2))
    return 3; /* sprites, GMC */
  if (get(b, 1))
    return 4; /* not 8 bits */
  v->quant_type = (int)get(b, 1);
  memcpy(v->iq, m4_intra_matrix, 64); /* the defaults, in natural order as the tables */
  memcpy(v->nq, m4_inter_matrix, 64);
  if (v->quant_type) {
    if (get(b, 1))
      matrix(b, v->iq);
    if (get(b, 1))
      matrix(b, v->nq);
  }
  if (verid != 1 && get(b, 1))
    return 5; /* quarter pixels */
  if (!get(b, 1))
    return 6; /* complexity estimation */
  v->resync = !get(b, 1); /* resync markers may be there (video packets) */
  if (get(b, 1))
    return 7; /* data partitioned */
  if (verid != 1) {
    if (get(b, 1))
      return 8; /* newpred */
    if (get(b, 1))
      return 9; /* reduced resolution */
  }
  if (get(b, 1))
    return 10; /* scalability */
  if (!v->width || !v->height || v->width > 2048 || v->height > 2048)
    return 11;
  v->mbw = (v->width + 15) >> 4;
  v->mbh = (v->height + 15) >> 4;
  v->mbn_bits = 1;
  while ((u32)(v->mbw * v->mbh - 1) >> v->mbn_bits)
    v->mbn_bits++;
  m->width = (u16)v->width, m->height = (u16)v->height;
  m->mbw = (u16)v->mbw, m->mbh = (u16)v->mbh;
  m->rate_num = res, m->rate_den = fixed ? fixed : 1;
  m->aspect = 1; /* MPEG-2's code for square pixels (MPEG-4's ar 1) */
  m->mpeg2 = 1, m->progressive = 1, m->chroma = 1, m->structure = 3;
  m->have_seq = 1;
  return 0;
}

/* vop() up to its macroblocks: 0, or what is not decoded (a number) */
static int vop_header(struct m4v *v, struct bs *b, int *coded) {
  v->type = (int)get(b, 2);
  int incr = 0;
  while (get(b, 1)) /* modulo_time_base */
    incr++;
  skip(b, 1);
  int ti = (int)get(b, v->time_bits);
  skip(b, 1);
  /* the times direct mode scales the vectors by (as ffmpeg: for VOPs not
     coded too) */
  if (v->type != T_B) {
    v->last_time_base = v->time_base;
    v->time_base += incr;
    int t = v->time_base * v->time_res + ti;
    v->pp_time = t - v->last_nonb;
    v->last_nonb = t;
  } else {
    int t = (v->last_time_base + incr) * v->time_res + ti;
    v->pb_time = v->pp_time - (v->last_nonb - t);
  }
  *coded = (int)get(b, 1);
  if (!*coded)
    return 0;
  if (v->type == T_S)
    return 20;
  v->rounding = v->type == T_P ? (int)get(b, 1) : 0;
  v->dc_thr = m4_dc_threshold[get(b, 3)];
  v->q = (int)get(b, 5);
  if (!v->q)
    return 21;
  v->fcode_f = v->type != T_I ? (int)get(b, 3) : 1;
  v->fcode_b = v->type == T_B ? (int)get(b, 3) : 1;
  if (!v->fcode_f || !v->fcode_b)
    return 22;
  return 0;
}

int mx__m4v_skip(const u8 *buf, u32 size, u32 *pos) {
  u32 p = next_code(buf, *pos + 4, size);
  if (p + 4 + MX_MPEG_AHEAD > size)
    return MX_MPEG_MORE;
  *pos = p;
  return MX_MPEG_SKIPPED;
}

int mx__m4v_headers(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos) {
  u32 p = *pos;
  m->m4 = 1;
  for (;;) {
    p = next_code(buf, p, size);
    *pos = p;
    if (p + 4 > size)
      return MX_MPEG_MORE;
    u32 code = buf[p + 3];
    if (code == 0xB1) { /* visual_object_sequence_end */
      *pos = p + 4;
      return MX_MPEG_END;
    }
    u32 next = next_code(buf, p + 4, size);
    if (next == size) /* the header may go on past the buffer */
      return MX_MPEG_MORE;
    struct bs b;
    seek(&b, buf, size, (p + 4) * 8);
    if (code >= 0x20 && code <= 0x2F) { /* video_object_layer */
      struct m4v *v = m->m4v;
      if (!v) {
        /* pinned, as the grids: read for every macroblock (no TLB refills) */
        v = m->m4v = mx_heap_alloc(mx_heap_pinned, sizeof *v, 64);
        if (!v)
          return MX_MPEG_BAD;
        memset(v, 0, sizeof *v);
        m4v_init(v);
      }
      int w = v->width, h = v->height;
      if (vol(v, m, &b))
        return MX_MPEG_BAD;
      if (v->mem && (w != v->width || h != v->height)) {
        mx_heap_free(mx_heap_pinned, v->mem), mx_dma_free(v->stream);
        v->mem = 0, v->stream = 0;
      }
      if (!v->mem && m4v_alloc(v) < 0)
        return MX_MPEG_BAD;
    } else if (code == 0xB6 && m->m4v && m->have_seq) { /* vop */
      struct m4v *v = m->m4v;
      int coded, e = vop_header(v, &b, &coded);
      if (coded) {
        v->hdr_pos = p, v->hdr_bits = bitpos(&b) - p * 8;
        m->type = e ? 0 : (u8)(v->type + 1); /* 0: skipped */
        m->temporal = 0;
        return MX_MPEG_PICTURE;
      }
      /* not coded: nothing to show (Xvid's after a packed B picture) */
    }
    /* visual object sequence and object, user data, group_of_vop: nothing wanted */
    p = next;
  }
}

/* ---- blocks ----------------------------------------------------------------------- */

static inline s16 clip12(int x) { return (s16)(x < -2048 ? -2048 : x > 2047 ? 2047 : x); }

/* the coefficients of a block from index i (in scan order) on: levels */
static int coefs(struct bs *b, const struct rl *r, const u8 *scan, s16 *blk, int i, u8 *list, u8 *nn) {
  u32 n = *nn;
  for (;;) {
    int run, level, last, x = vlc(b, &r->v);
    if (x < 0)
      return -1;
    if (x == 102) { /* escape */
      if (!get(b, 1)) { /* 1: the level beyond the table's largest */
        if ((x = vlc(b, &r->v)) < 0 || x == 102)
          return -1;
        last = x >= r->last_from, run = r->run[x];
        level = r->level[x] + r->max_level[last][run];
      } else if (!get(b, 1)) { /* 2: the run beyond */
        if ((x = vlc(b, &r->v)) < 0 || x == 102)
          return -1;
        last = x >= r->last_from, level = r->level[x];
        run = r->run[x] + r->max_run[last][level] + 1;
      } else { /* 3: as they are */
        last = (int)get(b, 1);
        run = (int)get(b, 6);
        skip(b, 1);
        level = (int)(get(b, 12) << 20) >> 20;
        skip(b, 1);
        goto placed;
      }
    } else {
      last = x >= r->last_from, run = r->run[x], level = r->level[x];
    }
    if (get(b, 1))
      level = -level;
  placed:
    i += run;
    if (i > 63)
      return -1;
    u32 at = scan[i];
    blk[at] = (s16)level;
    list[n++] = (u8)at;
    i++;
    if (last) {
      *nn = (u8)n;
      return 0;
    }
  }
}

static inline int rdiv(int a, int b) { return (a > 0 ? a + (b >> 1) : a - (b >> 1)) / b; }

/* macroblock (mx, my) is in the picture and in this video packet */
static inline int in_packet(const struct m4v *v, int mx, int my) {
  return mx >= 0 && my >= 0 && mx < v->mbw && my * v->mbw + mx >= v->start;
}

/* where block (bx, by) of a plane is in its ring */
static inline int at_l(const struct m4v *v, int bx, int by) { return ((by + 1) & 3) * v->lw + bx + 1; }
static inline int at_c(const struct m4v *v, int bx, int by) { return ((by + 1) & 1) * v->cw + bx + 1; }

/* An intra block n of the macroblock at (x, y): DC by its own code or as
   the first coefficient, both predicted; AC predicted when ac_pred. */
static int intra_block(struct m4v *v, struct bs *b, int x, int y, int n, int coded, int dc_vlc, int ac_pred) {
  s16 *blk = v->blk[n]; /* all zero */
  u8 *list = v->nzl[n];
  u8 nn = 1;
  list[0] = 0; /* the DC: always listed */
  int scale = n < 4 ? m4_y_dc_scale[v->q] : m4_c_dc_scale[v->q];
  int plane = n < 4 ? 0 : n - 3;
  int bx = n < 4 ? 2 * x + (n & 1) : x, by = n < 4 ? 2 * y + (n >> 1) : y;
  int at, left, top_left, above;
  if (n < 4)
    at = at_l(v, bx, by), left = at - 1, above = at_l(v, bx, by - 1), top_left = above - 1;
  else
    at = at_c(v, bx, by), left = at - 1, above = at_c(v, bx, by - 1), top_left = above - 1;
  s16 *dv = v->dcv[plane];
  int a = dv[left], bb = dv[top_left], c = dv[above];
  int lok = 1, tok = 1;
  if (v->start) { /* a video packet: the macroblocks before it are not there */
    int lx = n == 1 || n == 3 ? x : x - 1, ty = n == 2 || n == 3 ? y : y - 1;
    lok = in_packet(v, lx, y), tok = in_packet(v, x, ty);
    a = lok ? a : 1024, c = tok ? c : 1024;
    bb = in_packet(v, lx, ty) ? bb : 1024;
  }
  int top = (a - bb < 0 ? bb - a : a - bb) < (bb - c < 0 ? c - bb : bb - c); /* else left */
  int i = 0;
  if (dc_vlc) {
    int size = vlc(b, n < 4 ? &v->dcl : &v->dcc);
    if (size < 0)
      return -1;
    int d = 0;
    if (size) {
      d = (int)get(b, size);
      if (d < 1 << (size - 1))
        d -= (1 << size) - 1;
      if (size > 8)
        skip(b, 1);
    }
    blk[0] = (s16)d;
    i = 1;
  }
  const u8 *scan = ac_pred ? (top ? m4_scan_h : m4_scan_v) : m4_zigzag;
  if (coded) {
    if (!dc_vlc) { /* the DC among the coefficients: listed by them if there */
      nn = 0;
      if (coefs(b, &v->rli, scan, blk, 0, list, &nn) < 0)
        return -1;
      if (!nn || list[0])
        list[nn++] = 0; /* (a 0 DC: the prediction alone) */
    } else if (coefs(b, &v->rli, scan, blk, i, list, &nn) < 0) {
      return -1;
    }
  }
  /* DC: the prediction in this block's scale */
  int p = top ? c : a;
  int level = blk[0] + (p + (scale >> 1)) / scale;
  int dc = level * scale;
  dv[at] = (s16)(dc < 0 ? 0 : dc > 2047 ? 2047 : dc);
  /* AC: the first row or column from the block above or on the left */
  s16(*av)[16] = v->acv[plane];
  if (ac_pred && (top ? tok : lok)) {
    int same = n < 4 && (top ? (n >> 1) : (n & 1)); /* within this macroblock */
    int nx = top ? x : x - 1, ny = top ? y - 1 : y;
    int nq = !same && nx >= 0 && ny >= 0 ? v->qs[ny * v->mbw + nx] : v->q;
    const s16 *src = av[top ? above : left];
    for (int k = 1; k < 8; k++) {
      int x2 = top ? src[8 + k] : src[k];
      if (!x2)
        continue;
      if (nq != v->q)
        x2 = rdiv(x2 * nq, v->q);
      int to = top ? k : k << 3;
      if (!blk[to])
        list[nn++] = (u8)to; /* (one that becomes 0: listed, written as nothing) */
      blk[to] = (s16)(blk[to] + x2);
    }
  }
  for (int k = 1; k < 8; k++)
    av[at][k] = blk[k << 3], av[at][8 + k] = blk[k];
  /* inverse quantization */
  blk[0] = clip12(level * scale);
  int q = v->q, sum = blk[0], has63 = 0;
  for (u32 j = 0; j < nn; j++) {
    u32 k = list[j];
    int l = blk[k];
    has63 |= k == 63;
    if (!k || !l)
      continue;
    int x2, al = l < 0 ? -l : l;
    if (v->quant_type)
      x2 = al * q * v->iq[k] >> 3;
    else
      x2 = 2 * q * al + ((q - 1) | 1);
    blk[k] = clip12(l < 0 ? -x2 : x2);
    sum += blk[k];
  }
  if (v->quant_type && !(sum & 1)) { /* mismatch control */
    if (!has63)
      list[nn++] = 63;
    blk[63] ^= 1;
  }
  v->nzn[n] = nn;
  return 0;
}

static int inter_block(struct m4v *v, struct bs *b, int n) {
  s16 *blk = v->blk[n]; /* all zero */
  u8 *list = v->nzl[n];
  u8 nn = 0;
  if (coefs(b, &v->rlp, m4_zigzag, blk, 0, list, &nn) < 0)
    return -1;
  int q = v->q, sum = 0, has63 = 0;
  for (u32 j = 0; j < nn; j++) {
    u32 k = list[j];
    int l = blk[k];
    has63 |= k == 63;
    int a = l < 0 ? -l : l, x;
    if (v->quant_type)
      x = (2 * a + 1) * v->nq[k] * q >> 4;
    else
      x = 2 * q * a + ((q - 1) | 1);
    blk[k] = clip12(l < 0 ? -x : x);
    sum += blk[k];
  }
  if (v->quant_type && !(sum & 1)) {
    if (!has63)
      list[nn++] = 63;
    blk[63] ^= 1;
  }
  v->nzn[n] = nn;
  return 0;
}

/* a non-intra macroblock: its intra predictions back to the defaults */
static void clean(struct m4v *v, int x, int y) {
  for (int n = 0; n < 6; n++) {
    int at = n < 4 ? at_l(v, 2 * x + (n & 1), 2 * y + (n >> 1)) : at_c(v, x, y), plane = n < 4 ? 0 : n - 3;
    v->dcv[plane][at] = 1024;
    memset(v->acv[plane][at], 0, 32);
  }
}

/* ---- vectors ----------------------------------------------------------------------------- */

static inline int mid3(int a, int b, int c) {
  int mx = a > b ? a : b, mn = a < b ? a : b;
  return c > mx ? mx : c < mn ? mn : c;
}
static int motion(struct m4v *v, struct bs *b, int pred, int fcode) {
  int code = vlc(b, &v->mvv);
  if (code < 0) {
    v->err = 30;
    return 0;
  }
  if (!code)
    return pred;
  int sign = (int)get(b, 1), shift = fcode - 1, x = code;
  if (shift)
    x = (int)(((u32)(x - 1) << shift | get(b, shift)) + 1);
  x = (sign ? -x : x) + pred;
  int sh = 32 - (5 + fcode);
  return (int)((u32)x << sh) >> sh;
}
static inline int at_mv(const struct m4v *v, int x, int y, int k) {
  return (2 * y + (k >> 1) + 1) * v->gw + 2 * x + (k & 1) + 1;
}
/* the prediction of block k's vector (H.263's: median of left, above,
   above right; the picture's first row: the left one) */
static void pred_mv(struct m4v *v, int x, int y, int k, int *px, int *py) {
  static const int off[4] = {2, 1, 1, -1};
  int at = at_mv(v, x, y, k);
  const s16 *a = v->mvs[at - 1];
  if (v->start) {
    /* in a video packet: a candidate not there is 0; two not there: the
       third; none there: 0 */
    const s16 *bb = v->mvs[at - v->gw], *c = v->mvs[at - v->gw + off[k]];
    int va = k & 1 || in_packet(v, x - 1, y), vb = k & 2 || in_packet(v, x, y - 1);
    int vc = k >= 2 || in_packet(v, x + 1, y - 1), nv = va + vb + vc;
    if (nv == 1) {
      const s16 *one = va ? a : vb ? bb : c;
      *px = one[0], *py = one[1];
    } else if (!nv) {
      *px = *py = 0;
    } else {
      *px = mid3(va ? a[0] : 0, vb ? bb[0] : 0, vc ? c[0] : 0);
      *py = mid3(va ? a[1] : 0, vb ? bb[1] : 0, vc ? c[1] : 0);
    }
    return;
  }
  if (y == 0 && k < 2) {
    *px = x == 0 && k == 0 ? 0 : a[0];
    *py = x == 0 && k == 0 ? 0 : a[1];
    return;
  }
  const s16 *bb = v->mvs[at - v->gw], *c = v->mvs[at - v->gw + off[k]];
  *px = mid3(a[0], bb[0], c[0]);
  *py = mid3(a[1], bb[1], c[1]);
}
static inline void set_mv(struct m4v *v, int x, int y, int k, int vx, int vy) {
  int at = at_mv(v, x, y, k);
  v->mvs[at][0] = (s16)vx, v->mvs[at][1] = (s16)vy;
}

/* ---- macroblocks -------------------------------------------------------------------------- */

static const s8 dquant[4] = {-1, -2, 1, 2};
static inline void setq(struct m4v *v, int q) { v->q = q < 1 ? 1 : q > 31 ? 31 : q; }

static int intra_mb(struct m4v *v, struct bs *b, struct rec *r, int x, int y, int cbpc, int dq) {
  int ac_pred = (int)get(b, 1);
  int cbpy = vlc(b, &v->cbpy);
  if (cbpy < 0)
    return -1;
  int cbp = (cbpc & 3) | cbpy << 2;
  int dc_vlc = v->q < v->dc_thr;
  if (dq)
    setq(v, v->q + dquant[get(b, 2)]);
  v->qs[y * v->mbw + x] = (u8)v->q;
  for (int n = 0; n < 6; n++)
    if (intra_block(v, b, x, y, n, cbp & 32 >> n, dc_vlc, ac_pred) < 0)
      return -1;
  r->kind = MB_INTRA;
  return 63;
}

/* A video packet's header next: the stuffing to the byte's end (0 then
   1s), then the resync marker's zeros */
static int at_resync(struct m4v *v, struct bs *b) {
  int k = 8 - (int)(bitpos(b) & 7);
  return show(b, k + 16) == ((1u << (k - 1)) - 1) << 16;
}

/* The resync marker at b: the macroblock its video packet starts with, or
   -1 (not one of this VOP's markers) */
static int marker(struct m4v *v, struct bs *b) {
  int k = 8 - (int)(bitpos(b) & 7), len = 0;
  skip(b, k);
  while (len < 32 && !get(b, 1))
    len++;
  int f = v->fcode_f > v->fcode_b ? v->fcode_f : v->fcode_b;
  int want = v->type == T_I ? 16 : v->type == T_P ? v->fcode_f + 15 : (f > 2 ? f : 2) + 15;
  return len == want ? (int)get(b, v->mbn_bits) : -1;
}

/* The video packet that starts at macroblock mbi (14496-2 6.2.5.2): its
   quantizer; the predictions start over. 0 when its marker comes later,
   or the VOP's end (a B-VOP's macroblocks before it without bits: skipped
   as in the past P-VOP); -1: not one that fits. */
static int packet(struct m4v *v, struct bs *b, int mbi) {
  struct bs ahead = *b;
  int at = marker(v, &ahead);
  if (at > mbi || at < 0)
    return 0;
  if (at != mbi)
    return -1;
  *b = ahead;
  int q = (int)get(b, 5);
  if (q)
    v->q = q;
  if (get(b, 1)) { /* header_extension_code: the VOP's header again */
    while (get(b, 1))
      ;
    skip(b, 1);
    skip(b, v->time_bits);
    skip(b, 1 + 2 + 3);
    if (v->type != T_I)
      skip(b, 3);
    if (v->type == T_B)
      skip(b, 3);
  }
  v->start = mbi;
  memset(v->last_mv, 0, sizeof v->last_mv);
  return 0;
}

/* One macroblock read into r: the blocks with coefficients (in v->blk), or
   -1 (a damaged one) */
static int read_mb(struct m4v *v, struct bs *b, struct rec *r, int x, int y) {
  int mbi = y * v->mbw + x;
  r->four = 0;
  if (v->type == T_I) {
    int cbpc;
    do
      cbpc = vlc(b, &v->mi);
    while (cbpc == 8);
    if (cbpc < 0)
      return -1;
    return intra_mb(v, b, r, x, y, cbpc & 3, cbpc & 4);
  }
  if (v->type == T_P) {
    if (get(b, 1)) {
      v->skip[mbi] = 1, v->is4v[mbi] = 0;
      for (int k = 0; k < 4; k++)
        set_mv(v, x, y, k, 0, 0);
      clean(v, x, y);
      v->qs[mbi] = (u8)v->q;
      r->kind = MB_SKIP;
      memset(r->mv, 0, sizeof r->mv);
      return 0;
    }
    v->skip[mbi] = 0, v->is4v[mbi] = 0;
    int cbpc;
    do
      cbpc = vlc(b, &v->mp);
    while (cbpc == 20);
    if (cbpc < 0)
      return -1;
    if (cbpc & 4) {
      for (int k = 0; k < 4; k++)
        set_mv(v, x, y, k, 0, 0);
      return intra_mb(v, b, r, x, y, cbpc & 3, cbpc & 8);
    }
    int cbpy = vlc(b, &v->cbpy);
    if (cbpy < 0)
      return -1;
    int cbp = (cbpc & 3) | (cbpy ^ 15) << 2;
    if (cbpc & 8)
      setq(v, v->q + dquant[get(b, 2)]);
    int px, py;
    if (!(cbpc & 16)) {
      pred_mv(v, x, y, 0, &px, &py);
      int vx = motion(v, b, px, v->fcode_f), vy = motion(v, b, py, v->fcode_f);
      for (int k = 0; k < 4; k++) {
        set_mv(v, x, y, k, vx, vy);
        r->mv[k][0] = (s16)vx, r->mv[k][1] = (s16)vy;
      }
      r->kind = MB_INTER;
    } else {
      for (int k = 0; k < 4; k++) {
        pred_mv(v, x, y, k, &px, &py);
        int vx = motion(v, b, px, v->fcode_f), vy = motion(v, b, py, v->fcode_f);
        set_mv(v, x, y, k, vx, vy);
        r->mv[k][0] = (s16)vx, r->mv[k][1] = (s16)vy;
      }
      r->kind = MB_INTER4V;
      r->four = 1;
      v->is4v[mbi] = 1;
    }
    v->qs[mbi] = (u8)v->q;
    for (int n = 0; n < 6; n++)
      if (cbp & 32 >> n && inter_block(v, b, n) < 0)
        return -1;
    clean(v, x, y);
    return v->err ? -1 : cbp;
  }
  /* B */
  if (x == 0)
    memset(v->last_mv, 0, sizeof v->last_mv);
  if (v->skip_valid && v->skip[mbi]) { /* the same place in the past one */
    r->kind = MB_SKIP;
    memset(r->mv, 0, sizeof r->mv);
    return 0;
  }
  int t, cbp = 0, dmv[2] = {0, 0};
  if (!get(b, 1)) {
    int modb2 = (int)get(b, 1);
    if ((t = vlc(b, &v->mbb)) < 0)
      return -1;
    if (!modb2)
      cbp = (int)get(b, 6);
    if (t && cbp && get(b, 1))
      setq(v, v->q + (int)get(b, 1) * 4 - 2);
    if (t == 1 || t == 3) {
      v->last_mv[0][0] = (s16)motion(v, b, v->last_mv[0][0], v->fcode_f);
      v->last_mv[0][1] = (s16)motion(v, b, v->last_mv[0][1], v->fcode_f);
    }
    if (t == 1 || t == 2) {
      v->last_mv[1][0] = (s16)motion(v, b, v->last_mv[1][0], v->fcode_b);
      v->last_mv[1][1] = (s16)motion(v, b, v->last_mv[1][1], v->fcode_b);
    }
    if (!t) {
      dmv[0] = motion(v, b, 0, 1);
      dmv[1] = motion(v, b, 0, 1);
    }
  } else {
    t = 0;
  }
  static const u8 kinds[4] = {MB_DIRECT, MB_BI, MB_BWD, MB_FWD};
  r->kind = kinds[t];
  if (t) {
    for (int k = 0; k < 4; k++)
      for (int c = 0; c < 2; c++)
        r->mv[k][c] = v->last_mv[0][c], r->bv[k][c] = v->last_mv[1][c];
  } else {
    /* direct: the last P picture's vectors scaled by the times, plus the delta */
    int pp = v->pp_time ? v->pp_time : 1, pb = v->pb_time;
    r->four = v->is4v[mbi];
    int nk = r->four ? 4 : 1;
    for (int k = 0; k < nk; k++) {
      int at = at_mv(v, x, y, k);
      for (int c = 0; c < 2; c++) {
        int col = v->mvs[at][c], d = dmv[c];
        if (!col) { /* mostly: no division */
          r->mv[k][c] = r->bv[k][c] = (s16)d;
          continue;
        }
        int f = pb * col / pp + d;
        r->mv[k][c] = (s16)f;
        r->bv[k][c] = (s16)(d ? f - col : (pb - pp) * col / pp);
      }
    }
    for (int k = nk; k < 4; k++)
      for (int c = 0; c < 2; c++)
        r->mv[k][c] = r->mv[0][c], r->bv[k][c] = r->bv[0][c];
  }
  for (int n = 0; n < 6; n++)
    if (cbp & 32 >> n && inter_block(v, b, n) < 0)
      return -1;
  return v->err ? -1 : cbp;
}

/* ---- the blocks for the IPU, as MPEG-2 non-intra macroblocks ------------------------------ */

static inline void put(struct m4v *v, u32 x, u32 n) {
  v->acc = v->acc << n | x;
  v->accn += n;
  if (v->accn >= 32) {
    v->accn -= 32;
    u32 w = (u32)(v->acc >> v->accn);
    *(u32 *)(void *)(v->stream + v->wbytes) = __builtin_bswap32(w);
    v->wbytes += 4;
  }
}
/* The macroblock's blocks of coded (as read) whose coefficients are not
   all 0, for the IPU: MPEG-2's coded_block_pattern, then each block's
   coefficients in zigzag order (table B.14's codes or escapes) and its
   end. Returns that pattern (0: nothing written). The blocks are all zero
   again after it. */
static u32 put_mb(struct m4v *v, u32 coded) {
  u8 zz[6][64], cnt[6];
  u32 cbp = 0;
  for (int n = 0; n < 6; n++) {
    if (!(coded & 32u >> n))
      continue;
    const s16 *b = v->blk[n];
    const u8 *list = v->nzl[n];
    u8 *z = zz[n];
    u32 k = 0;
    for (u32 j = 0; j < v->nzn[n]; j++) {
      u32 p = list[j];
      if (!b[p])
        continue;
      u32 iz = v->izz[p], i = k++;
      for (; i && z[i - 1] > iz; i--) /* mostly in order already */
        z[i] = z[i - 1];
      z[i] = (u8)iz;
    }
    cnt[n] = (u8)k;
    if (k)
      cbp |= 32u >> n;
  }
  if (cbp) {
    u64 acc = v->acc;
    u32 accn = v->accn;
    u8 *out = v->stream + v->wbytes;
#define PUT(x, n)                                                                                        \
  do {                                                                                                   \
    acc = acc << (n) | (x);                                                                              \
    accn += (n);                                                                                         \
    if (accn >= 32) {                                                                                    \
      accn -= 32;                                                                                        \
      *(u32 *)(void *)out = __builtin_bswap32((u32)(acc >> accn));                                       \
      out += 4;                                                                                          \
    }                                                                                                    \
  } while (0)
    PUT(m2_cbp[cbp][0], m2_cbp[cbp][1]);
    for (int n = 0; n < 6; n++) {
      if (!(cbp & 32u >> n))
        continue;
      const s16 *b = v->blk[n];
      const u8 *z = zz[n];
      u32 last = ~0u;
      for (u32 j = 0; j < cnt[n]; j++) {
        u32 iz = z[j], run = iz - last - 1;
        int x = b[m4_zigzag[iz]];
        u32 a = (u32)(x < 0 ? -x : x), sg = x < 0;
        u32 e = a <= 40 && run < 32 ? v->b14[run][a] : 0;
        if (!j && !run && a == 1)
          PUT(2 | sg, 2); /* the first coefficient's own code: 1s */
        else if (e)
          PUT((e >> 8) << 1 | sg, (e & 0xFF) + 1);
        else
          PUT(1u << 18 | run << 12 | ((u32)(x < -2047 ? -2047 : x) & 0xFFF), 24); /* escape */
        last = iz;
      }
      PUT(2, 2); /* end of block */
    }
#undef PUT
    v->acc = acc, v->accn = accn, v->wbytes = (u32)(out - v->stream);
  }
  for (int n = 0; n < 6; n++)
    if (coded & 32u >> n) {
      s16 *b = v->blk[n];
      const u8 *list = v->nzl[n];
      for (u32 j = 0; j < v->nzn[n]; j++)
        b[list[j]] = 0;
    }
  return cbp;
}
/* the band's end: a start code after the last macroblock (the IPU reads on
   to one) and zeros */
static void put_end(struct m4v *v) {
  if (v->accn & 7)
    put(v, 0, 8 - (v->accn & 7));
  put(v, 0x000001B7, 32);
  for (int i = 0; i < 8; i++)
    put(v, 0, 32);
}

/* ---- the prediction ------------------------------------------------------------------------ */

#define SPR_EDGE(k) (SPR_TILES(k) + 0x1000u) /* a block's tile completed at the picture's edge */

/* a block whose tile is the part inside the picture: where it is wanted */
struct edge {
  s16 x, y;   /* its first pixel (half pixels taken off), may be outside */
  s16 c0, l0; /* the tile's first column and line */
  u8 nl, w, ph; /* the tile's lines; the block's pixels across and lines (one more for a half pixel) */
};

struct item {
  u8 live, coded, dirs, copy;
  u16 col, row;
  u8 n[2];
  struct req q[2][5];
  struct edge e[2][5];
};

struct pb {
  struct mx_mpeg *m;
  struct m4v *v;
  u8 slot, fetching, rc;
  u32 pcr;
  struct item it[2];
  u32 cur_pa;
  u32 ybase[2], cbase[2];
  u32 ycol, ccol;
  int W, H; /* the picture's pixels (whole macroblocks) */
};

/* A block of w x h pixels (c: 0 Y 16 wide, 2 Y 8 wide, 1 Cb and Cr) at
   (x, y) moved by (dx, dy) half pixels from direction s: q, and its tile
   asked for in ch. Outside the picture: the part inside asked for, the
   rest made from its edge before the prediction (complete). */
static struct req *block(const struct pb *p, struct chain *ch, struct req *q, struct edge *e, int s, int c,
                         int x, int y, int dx, int dy, int w, u8 *dst) {
  const int sh = c == 1 ? 3 : 4, h = w;
  int pw = c == 1 ? p->W / 2 : p->W, ph = c == 1 ? p->H / 2 : p->H;
  int hx = dx & 1, hy = dy & 1;
  x += dx >> 1;
  y += dy >> 1;
  int x1 = x + w - 1 + hx, y1 = y + h - 1 + hy;
  q->dst = dst, q->spr = SPR(ch->spr);
  q->c = (u8)c, q->h = (u8)h, q->adv = 2, q->mode = (u8)(hx | hy << 1), q->dstep = 2;
  u32 c0, nc, l0, nl, col = c == 1 ? p->ccol : p->ycol;
  if (x >= 0 && y >= 0 && x1 < pw && y1 < ph) {
    c0 = (u32)x >> sh, nc = ((u32)x1 >> sh) - c0 + 1, l0 = (u32)y, nl = (u32)(h + hy);
    q->o = (u8)(x & ((1 << sh) - 1)), q->edge = 0;
  } else {
    int cx0 = x < 0 ? 0 : x >= pw ? pw - 1 : x, cx1 = x1 < 0 ? 0 : x1 >= pw ? pw - 1 : x1;
    int cy0 = y < 0 ? 0 : y >= ph ? ph - 1 : y, cy1 = y1 < 0 ? 0 : y1 >= ph ? ph - 1 : y1;
    c0 = (u32)cx0 >> sh, nc = ((u32)cx1 >> sh) - c0 + 1, l0 = (u32)cy0, nl = (u32)(cy1 - cy0 + 1);
    q->o = 0, q->edge = 1;
    e->x = (s16)x, e->y = (s16)y, e->c0 = (s16)c0, e->l0 = (s16)l0, e->nl = (u8)nl;
    e->w = (u8)(w + hx), e->ph = (u8)(h + hy);
  }
  q->next = (u8)(nc > 1 ? nl * 2 : 0);
  u32 at = (c == 1 ? p->cbase[s] : p->ybase[s]) + c0 * col + l0 * 16u;
  q->at = at;
  emit(ch, at, nl);
  if (nc > 1)
    emit(ch, at + col, nl);
  ch->spr += nl * nc * 16u;
  return q + 1;
}

/* A tile at the picture's edge completed into the one a block inside would
   have (from its first pixel, o 0): each pixel the nearest inside */
static void complete(const struct pb *p, struct req *q, const struct edge *e, u8 *to) {
  const int c = q->c, sh = c == 1 ? 3 : 4, cw = 1 << sh;
  int pw = c == 1 ? p->W / 2 : p->W, ph = c == 1 ? p->H / 2 : p->H;
  const u8 *from = q->spr;
  int vnc = (e->w - 1) / cw + 1, nl = e->nl;
  for (int j = 0; j < e->ph; j++) {
    int sy = e->y + j;
    sy = (sy < 0 ? 0 : sy >= ph ? ph - 1 : sy) - e->l0;
    for (int i = 0; i < e->w; i++) {
      int sx = e->x + i;
      sx = sx < 0 ? 0 : sx >= pw ? pw - 1 : sx;
      const u8 *f = from + ((sx >> sh) - e->c0) * nl * 16 + sy * 16 + (sx & (cw - 1));
      u8 *d = to + (i >> sh) * e->ph * 16 + j * 16 + (i & (cw - 1));
      d[0] = f[0];
      if (c == 1)
        d[8] = f[8];
    }
  }
  q->spr = to;
  q->next = (u8)(vnc > 1 ? e->ph * 2 : 0);
}

static void predict(const struct req *q, int avg, int rc) {
#define PRED(mode)                                                                                     \
  case mode:                                                                                           \
    if (!(mode & 1) && !q->o)                                                                          \
      predict_mode(q, avg, mode, q->c == 2 ? 2 : 0, 1, rc);                                             \
    else if (q->c == 1)                                                                                \
      predict_mode(q, avg, mode, 1, 0, rc);                                                            \
    else if (q->c == 2)                                                                                \
      predict_mode(q, avg, mode, 2, 0, rc);                                                            \
    else                                                                                               \
      predict_mode(q, avg, mode, 0, 0, rc);                                                            \
    break;
  switch (q->mode) {
    PRED(0)
    PRED(1)
    PRED(2)
    PRED(3)
  }
#undef PRED
}

static inline int chroma1(int x) { return ((x >> 2) << 1) | ((x & 3) != 0); }
static inline int chroma4(int s) {
  static const u8 t[16] = {0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2};
  return t[s & 15] + ((s >> 3) & ~1);
}

/* The macroblock at (col, row) as r says into the next item: its tiles
   asked for by one toSPR chain of both directions, not waited for. */
static struct item *issue(struct pb *p, u32 col, u32 row, const struct rec *r) {
  struct m4v *v = p->v;
  u32 k = p->slot ^ 1u;
  p->slot = (u8)k;
  struct item *it = &p->it[k];
  it->live = 1, it->coded = r->cbp != 0, it->dirs = 0, it->copy = 0;
  it->col = (u16)col, it->row = (u16)row;
  int dirs;
  switch (r->kind) {
  case MB_INTRA:
    return it;
  case MB_BWD:
    dirs = 2;
    break;
  case MB_BI:
  case MB_DIRECT:
    dirs = 3;
    break;
  default:
    dirs = 1;
  }
  u8 *mb = SPR(SPR_MB(k));
  u64 *tags = v->tags + k * TAGS4 * 2;
  struct chain ch = {.tag = tags, .spr = SPR_TILES(k)};
  int x = (int)col * 16, y = (int)row * 16;
  for (int s = 0; s < 2; s++) {
    if (!(dirs >> s & 1))
      continue;
    const s16(*mv)[2] = s ? r->bv : r->mv;
    struct req *q = it->q[s];
    struct edge *e = it->e[s];
    int cx, cy;
    if (r->four) {
      int sx = 0, sy = 0;
      for (int b = 0; b < 4; b++) {
        q = block(p, &ch, q, e++, s, 2, x + (b & 1) * 8, y + (b >> 1) * 8, mv[b][0], mv[b][1], 8,
                  mb + (b >> 1) * 128 + (b & 1) * 8);
        sx += mv[b][0], sy += mv[b][1];
      }
      cx = chroma4(sx), cy = chroma4(sy);
    } else {
      q = block(p, &ch, q, e++, s, 0, x, y, mv[0][0], mv[0][1], 16, mb);
      cx = chroma1(mv[0][0]), cy = chroma1(mv[0][1]);
    }
    q = block(p, &ch, q, e, s, 1, x / 2, y / 2, cx, cy, 8, mb + MB_C);
    it->n[s] = (u8)(q - it->q[s]);
    it->dirs |= (u8)(1 << s);
  }
  /* One direction, whole pixels at whole columns, inside: the reference's
     lines as they are, fetched into the macroblock itself (as mpeg.c) */
  u32 sadr = SPR_TILES(k);
  const struct req *q0 = it->q[it->dirs >> 1];
  if (it->dirs != 3 && !r->four && !(q0[0].o | q0[0].mode | q0[0].edge | q0[1].o | q0[1].mode | q0[1].edge)) {
    ch.tag = tags, ch.pend = 0;
    emit(&ch, q0[0].at, 16);
    emit(&ch, q0[0].at, 1);
    emit(&ch, q0[1].at, 8);
    it->copy = 1;
    sadr = SPR_MB(k);
    spr_wait();
  }
  *ch.tag = (ch.pend & ~(7ull << 28)) | (u64)MX_TAG_REFE << 28;
  spr_start(MX_CH_TOSPR);
  MX_DMA_REG(MX_CH_TOSPR, SADR) = sadr;
  MX_DMA_REG(MX_CH_TOSPR, QWC) = 0;
  MX_DMA_REG(MX_CH_TOSPR, TADR) = v->tags_pa + k * TAGS4 * 16u;
  MX_DMA_REG(MX_CH_TOSPR, CHCR) = MX_CHCR_CHAIN | MX_CHCR_STR;
  MX_R32(MX_D_PCR) = p->pcr | 1u << MX_CH_FROMSPR;
  p->fetching = (u8)k;
  return it;
}

static void blocks(const void *block, void *mb, int intra) {
  if (intra)
    blocks_((const s16x8 *)block, (u8x16 *)mb, 1);
  else
    blocks_((const s16x8 *)block, (u8x16 *)mb, 0);
}

/* Item k's macroblock to its place in the picture */
static void put_out(struct pb *p, u32 k) {
  const struct mx_mpeg *m = p->m;
  const struct item *it = &p->it[k];
  u64 *t = (u64 *)(void *)SPR(SPR_OUT(k));
  t[0] = mx_dmatag(MX_TAG_CNT, 16, (mx_paddr){p->cur_pa + mx_vpic_y(m->mbw, m->mbh, it->col, it->row * 16u)}, 0);
  t[MB_C / 8] = mx_dmatag(MX_TAG_END, 8, (mx_paddr){p->cur_pa + mx_vpic_c(m->mbw, m->mbh, it->col, it->row * 8u)}, 0);
  spr_start(MX_CH_FROMSPR);
  MX_DMA_REG(MX_CH_FROMSPR, SADR) = SPR_OUT(k);
  MX_DMA_REG(MX_CH_FROMSPR, QWC) = 0;
  MX_DMA_REG(MX_CH_FROMSPR, CHCR) = MX_CHCR_CHAIN | MX_CHCR_STR;
  MX_R32(MX_D_PCR) = p->pcr | SPR_DONE;
}

/* Item k finished: predicted from its tiles, its blocks added, and sent */
static void finish(struct pb *p, u32 k) {
  struct item *it = &p->it[k];
  if (!it->live)
    return;
  it->live = 0;
  if (it->dirs) {
    if (p->fetching == k) {
      dma_done(MX_CH_TOSPR);
      p->fetching = 0xFF;
    }
    int avg = 0;
    for (int s = 0; s < 2 && !it->copy; s++)
      if (it->dirs >> s & 1) {
        for (int i = 0; i < it->n[s]; i++) {
          struct req *q = &it->q[s][i];
          if (q->edge)
            complete(p, q, &it->e[s][i], SPR(SPR_EDGE(k)));
          predict(q, avg, p->rc);
        }
        avg = 1;
      }
  }
  if (it->coded)
    blocks(SPR(SPR_BLOCK(k)), SPR(SPR_MB(k)), !it->dirs);
  else if (!it->dirs) { /* intra without coefficients (its DC 0, or the rest of a damaged I VOP) */
    memset(SPR(SPR_MB(k)), 0, 256);
    memset(SPR(SPR_MB(k) + MB_C), 0, 128);
  }
  put_out(p, k);
}

#ifdef MX_MPEG_PROF
u64 mx__m4v_prof[3][3]; /* by type (I, P, B): reading, writing for the IPU, bands; cycles */
static u64 t_write;
#define M4PROF(x) x
#else
#define M4PROF(x)
#endif
/* ---- a VOP ------------------------------------------------------------------------------------- */

static const u8 flat[64] = {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
                            16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
                            16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
                            16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16};

/* The band's macroblocks from mbi0 to mbi1 predicted, their blocks
   decoded by the IPU from the stream written, put together. Returns 0, or
   -1 (the IPU failed). */
static int band(struct pb *p, u32 mbi0, u32 mbi1) {
  struct m4v *v = p->v;
  put_end(v);
  mx_dcache_writeback(v->stream, v->wbytes);
  mx_ipu_reset();
  mx_ipu_setiq_mem(1, flat);
  /* the non-intra matrix 16, q_scale_type 1 (scale code 1 is 1), zigzag, a P picture */
  mx_ipu_ctrl((u32)(MX_SET(IPU_CTRL_QST, 1) | MX_SET(IPU_CTRL_PCT, 2)));
  mx_ipu_input(v->stream, (v->wbytes + 15) / 16, 0);
  int bad = 0;
  for (u32 i = mbi0; i < mbi1; i++) {
    const struct rec *r = &v->recs[i];
    struct item *it = issue(p, i % (u32)v->mbw, i / (u32)v->mbw, r);
    if (r->cbp && !bad)
      mx_ipu_bdec_spr(0, 1, 0, SPR_BLOCK(p->slot));
    finish(p, p->slot ^ 1u);
    if (r->cbp && !bad) {
      int got = mx_ipu_bdec_wait();
      if (got != 1) {
        bad = 1;
        it->coded = 0;
      }
    } else if (r->cbp) {
      it->coded = 0;
    }
  }
  finish(p, p->slot);
  mx_ipu_input_end();
  v->wbytes = 0, v->accn = 0, v->acc = 0;
  return bad ? -1 : 0;
}

int mx__m4v_picture(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos, u32 cur) {
  struct m4v *v = m->m4v;
  /* all of it there, and the start code after it */
  u32 end = next_code(buf, *pos + 4, size);
  if (end + 4 + MX_MPEG_AHEAD > size)
    return MX_MPEG_MORE;
  struct bs b;
  seek(&b, buf, end, *pos * 8 + v->hdr_bits);
  v->err = 0;

  u32 fbytes = MX_VPIC_BYTES(m->mbw, m->mbh);
  struct pb p = {.m = m, .v = v, .slot = 1, .fetching = 0xFF};
  p.rc = (u8)v->rounding;
  p.W = v->mbw * 16, p.H = v->mbh * 16;
  p.cur_pa = m->frames_pa + cur * fbytes;
  u32 from[2] = {m->frames_pa + (m->type == MX_MPEG_B ? m->ref[0] : m->ref[1]) * fbytes,
                 m->frames_pa + m->ref[1] * fbytes};
  for (int s = 0; s < 2; s++)
    p.ybase[s] = from[s], p.cbase[s] = from[s] + mx_vpic_c(m->mbw, m->mbh, 0, 0);
  p.ycol = mx_vpic_y(m->mbw, m->mbh, 1, 0), p.ccol = mx_vpic_c(m->mbw, m->mbh, 1, 0) - mx_vpic_c(m->mbw, m->mbh, 0, 0);
  /* both channels' end status set (as slices() in mpeg.c) */
  dma_done(MX_CH_TOSPR);
  dma_done(MX_CH_FROMSPR);
  u32 ended = MX_R32(MX_D_STAT);
  for (int ch = 0; ch < 2; ch++) {
    u32 c = ch ? MX_CH_TOSPR : MX_CH_FROMSPR;
    if (!(ended >> c & 1)) {
      MX_DMA_REG(c, MADR) = v->tags_pa;
      MX_DMA_REG(c, SADR) = SPR_SPARE;
      MX_DMA_REG(c, QWC) = 1;
      MX_DMA_REG(c, CHCR) = MX_CHCR_STR;
      dma_done((int)c);
    }
  }
  p.pcr = MX_R32(MX_D_PCR) & ~SPR_DONE;
  MX_R32(MX_D_PCR) = p.pcr | SPR_DONE;
  for (u32 i = 0; i < 2 * TAGS4; i++)
    v->tags[i * 2 + 1] = 0;

  /* the borders of the intra predictions; P and I: the vectors' grid */
  for (int i = 0; i < v->lw; i++)
    v->dcv[0][i] = 1024, memset(v->acv[0][i], 0, 32);
  for (int pl = 1; pl < 3; pl++)
    for (int i = 0; i < v->cw; i++)
      v->dcv[pl][i] = 1024, memset(v->acv[pl][i], 0, 32);
  if (v->type != T_B) {
    memset(v->mvs, 0, (u32)((2 * v->mbh + 1) * v->gw) * 4);
    memset(v->is4v, 0, (u32)(v->mbw * v->mbh));
  }
  if (v->type == T_I)
    v->skip_valid = 0;
  v->wbytes = 0, v->accn = 0, v->acc = 0;
  v->start = 0;

  m->decoded = m->errors = 0;
  u32 mbi0 = 0, broken = 0;
  M4PROF(u32 t_all = mx_count(); u64 t_band = 0; t_write = 0);
  for (int y = 0; y < v->mbh; y++) {
    /* the rings' left border for this row */
    for (int n = 0; n < 2; n++) {
      int at = at_l(v, -1, 2 * y + n);
      v->dcv[0][at] = 1024, memset(v->acv[0][at], 0, 32);
    }
    for (int pl = 1; pl < 3; pl++) {
      int at = at_c(v, -1, y);
      v->dcv[pl][at] = 1024, memset(v->acv[pl][at], 0, 32);
    }
    for (int x = 0; x < v->mbw; x++) {
      int mbi = y * v->mbw + x;
      struct rec *r = &v->recs[mbi];
      int cbp = broken ? -1 : 0;
      if (!broken && v->resync && mbi && at_resync(v, &b) && packet(v, &b, mbi) < 0)
        cbp = -1;
      if (cbp >= 0)
        cbp = read_mb(v, &b, r, x, y);
      if (cbp < 0) {
        /* the rest from the reference as it is */
        if (!broken)
          memset(v->blk, 0, sizeof v->blk);
        broken = 1;
        r->kind = MX_MPEG_I == m->type ? MB_INTRA : MB_SKIP, r->four = 0, r->cbp = 0;
        memset(r->mv, 0, sizeof r->mv);
        continue;
      }
      /* the blocks with coefficients left (not all zero) to the IPU */
      M4PROF(u32 tw = mx_count());
      r->cbp = (u8)put_mb(v, (u32)cbp);
      M4PROF(t_write += mx_count() - tw);
    }
    u32 mbi1 = (u32)(y + 1) * (u32)v->mbw;
    if (y + 1 == v->mbh || v->wbytes + v->row_max + 64 > v->stream_max) {
      M4PROF(u32 tb = mx_count());
      if (band(&p, mbi0, mbi1) < 0)
        broken = 2;
      M4PROF(t_band += mx_count() - tb);
      mbi0 = mbi1;
    }
  }
  if (v->type == T_P)
    v->skip_valid = 1;
  M4PROF({
    u64 all = mx_count() - t_all;
    mx__m4v_prof[v->type][0] += all - t_band - t_write;
    mx__m4v_prof[v->type][1] += t_write;
    mx__m4v_prof[v->type][2] += t_band;
  });
  m->decoded = (u16)(v->mbw * v->mbh);
  if (broken)
    m->errors = (u16)broken; /* 1: a macroblock not read, 2: the IPU failed */
  /* nothing left on its way */
  dma_done(MX_CH_TOSPR);
  dma_done(MX_CH_FROMSPR);
  MX_R32(MX_D_PCR) = p.pcr;
  mx_ipu_reset();
  m->iq_load[0] = m->iq_load[1] = 1;
  *pos = end;
  return MX_MPEG_PICTURE;
}
