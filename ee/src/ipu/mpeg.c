/* MPEG video on the IPU (<mx/mpeg.h>): the headers on the EE, I pictures a
   slice an IDEC command. */

#include <mx/cpu.h>
#include <mx/dma.h>
#include <mx/gif.h>
#include <mx/mpeg.h>
#include <mx/string.h>
#include <mx/vpic.h>

#ifdef MX_MPEG_PROF
struct mx_mpeg_prof mx_mpeg_prof;
#define PROF(x) x
#else
#define PROF(x)
#endif

/* ISO 13818-2, 6.3.11: the default intra matrix, in the order it would be
   sent (zigzag); the default non-intra one is 16 throughout. */
static const u8 default_intra[64] = {
    8,  16, 16, 19, 16, 19, 22, 22, 22, 22, 22, 22, 26, 24, 26, 27, 27, 27, 26, 26, 26, 26,
    27, 27, 27, 29, 29, 29, 34, 34, 34, 29, 29, 29, 27, 27, 29, 29, 32, 32, 34, 34, 37, 38,
    37, 35, 35, 34, 35, 38, 38, 40, 40, 40, 48, 48, 46, 46, 56, 56, 58, 69, 69, 83};

static const u16 rates[9][2] = {{0, 1},        {24000, 1001}, {24, 1}, {25, 1},      {30000, 1001},
                                {30, 1},       {50, 1},       {60000, 1001}, {60, 1}};

void mx_mpeg_init(struct mx_mpeg *m, u32 flags) {
  memset(m, 0, sizeof *m);
  m->flags = flags & (MX_IPU_RGB16 | MX_IPU_DITHER);
}

/* ---- the headers, on the EE ------------------------------------------------ */

/* The next 00 00 01 at or after from; size if there is none whose code
   byte is in the buffer too. */
static u32 next_code(const u8 *b, u32 from, u32 size) {
  for (u32 i = from; i + 3 < size; i++) {
    if (b[i + 2] > 1) {
      i += 2;
      continue;
    }
    if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
      return i;
  }
  return size;
}

int mx_mpeg_next_type(const u8 *buf, u32 size, u32 pos) {
  for (;;) {
    pos = next_code(buf, pos, size);
    if (pos + 6 > size)
      return 0;
    if (buf[pos + 3] == 0x00)
      return buf[pos + 5] >> 3 & 7;
    pos += 4;
  }
}

struct bits {
  const u8 *p;
  u32 pos; /* in bits */
};
static u32 get(struct bits *b, u32 n) {
  u32 v = 0;
  for (; n; n--, b->pos++)
    v = v << 1 | (b->p[b->pos >> 3] >> (7 - (b->pos & 7)) & 1);
  return v;
}

static void set_matrix(struct mx_mpeg *m, int n, const u8 *from) {
  if (!m->iq_load[n] && !memcmp(m->iq[n], from, 64))
    return;
  memcpy(m->iq[n], from, 64);
  m->iq_load[n] = 1;
}
static void default_matrix(struct mx_mpeg *m, int n) {
  u8 d[64];
  if (n)
    memset(d, 16, 64);
  else
    memcpy(d, default_intra, 64);
  set_matrix(m, n, d);
}
/* load_intra_quantiser_matrix, load_non_intra_quantiser_matrix and what
   they bring (not byte aligned) */
static void get_matrices(struct mx_mpeg *m, struct bits *b, int defaults) {
  for (int n = 0; n < 2; n++) {
    if (get(b, 1)) {
      u8 q[64];
      for (int i = 0; i < 64; i++)
        q[i] = (u8)get(b, 8);
      set_matrix(m, n, q);
    } else if (defaults) {
      default_matrix(m, n);
    }
  }
}

int mx_mpeg_headers(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos) {
  u32 p = *pos;
  for (;;) {
    p = next_code(buf, p, size);
    *pos = p;
    /* the longest header: a sequence header with both matrices, 140 bytes */
    if (p + 4 > size)
      return MX_MPEG_MORE;
    u32 code = buf[p + 3];
    if (code >= 0x01 && code <= 0xAF) {
      if (!m->have_seq || !m->type)
        return MX_MPEG_BAD;
      return MX_MPEG_PICTURE;
    }
    if (code == 0xB7) {
      *pos = p + 4;
      return MX_MPEG_END;
    }
    u32 next = next_code(buf, p + 4, size);
    if (next == size) /* the header may go on past the buffer */
      return MX_MPEG_MORE;
    struct bits b = {buf + p + 4, 0};
    if (code == 0xB3) { /* sequence_header */
      m->width = (u16)get(&b, 12);
      m->height = (u16)get(&b, 12);
      m->aspect = (u8)get(&b, 4);
      u32 r = get(&b, 4);
      m->rate_num = rates[r > 8 ? 0 : r][0];
      m->rate_den = rates[r > 8 ? 0 : r][1];
      get(&b, 18 + 1 + 10 + 1);
      get_matrices(m, &b, 1);
      m->mbw = (u16)((m->width + 15) >> 4);
      m->mbh = (u16)((m->height + 15) >> 4);
      m->mpeg2 = 0; /* until its extension follows */
      m->progressive = 1;
      m->chroma = 1;
      m->have_seq = m->width && m->height;
    } else if (code == 0x00) { /* picture_header */
      m->temporal = (u16)get(&b, 10);
      m->type = (u8)get(&b, 3);
      get(&b, 16);
      /* MPEG-1's vectors (MPEG-2: 0 and 7 here, its own in the extension) */
      for (int i = 0; i < 2; i++) {
        m->full_pel[i] = 0;
        m->f_code[i][0] = m->f_code[i][1] = 1;
        if (m->type == MX_MPEG_P + i || m->type == MX_MPEG_B) {
          m->full_pel[i] = (u8)get(&b, 1);
          m->f_code[i][0] = m->f_code[i][1] = (u8)get(&b, 3);
        }
      }
      /* MPEG-1 has no more; MPEG-2's picture_coding_extension follows */
      m->structure = 3;
      m->dc_prec = 0;
      m->frame_dct = 1;
      m->conceal = m->q_type = m->vlc_fmt = m->alt_scan = 0;
      m->top_first = m->repeat_first = 0;
      m->progressive_frame = 1;
    } else if (code == 0xB5) { /* an extension */
      u32 id = get(&b, 4);
      if (id == 1) { /* sequence_extension */
        get(&b, 8);
        m->progressive = (u8)get(&b, 1);
        m->chroma = (u8)get(&b, 2);
        m->width |= (u16)(get(&b, 2) << 12);
        m->height |= (u16)(get(&b, 2) << 12);
        get(&b, 12 + 1 + 8 + 1);
        u32 n = get(&b, 2), d = get(&b, 5);
        m->rate_num *= n + 1;
        m->rate_den *= d + 1;
        m->mbw = (u16)((m->width + 15) >> 4);
        /* an interlaced sequence has whole macroblocks in each field */
        m->mbh = (u16)(m->progressive ? (m->height + 15) >> 4 : (m->height + 31) >> 5 << 1);
        m->mpeg2 = 1;
      } else if (id == 3) { /* quant_matrix_extension */
        get_matrices(m, &b, 0);
      } else if (id == 8) { /* picture_coding_extension */
        for (int i = 0; i < 4; i++)
          m->f_code[i >> 1][i & 1] = (u8)get(&b, 4);
        m->full_pel[0] = m->full_pel[1] = 0;
        m->dc_prec = (u8)get(&b, 2);
        m->structure = (u8)get(&b, 2);
        m->top_first = (u8)get(&b, 1);
        m->frame_dct = (u8)get(&b, 1);
        m->conceal = (u8)get(&b, 1);
        m->q_type = (u8)get(&b, 1);
        m->vlc_fmt = (u8)get(&b, 1);
        m->alt_scan = (u8)get(&b, 1);
        m->repeat_first = (u8)get(&b, 1);
        get(&b, 1);
        m->progressive_frame = (u8)get(&b, 1);
      }
    }
    /* group_of_pictures_header, user_data and the rest: nothing wanted */
    p = next;
  }
}

/* ---- a picture, on the IPU -------------------------------------------------- */

struct dec {
  const u8 *buf;
  u32 q0;        /* the first quadword given to the IPU */
  u32 fedq, endq; /* quadwords given so far (from the buffer's start), and there are */
};

#define FEED_MAX 0xFFFFu

static int more(struct dec *d) {
  if (d->fedq >= d->endq)
    return 0;
  u32 n = d->endq - d->fedq;
  if (n > FEED_MAX)
    n = FEED_MAX;
  mx_ipu_more(d->buf + d->fedq * 16, n);
  d->fedq += n;
  return 1;
}

static int busy(void) { return (mx_ipu_status() & (u32)MX_BIT(IPU_CTRL_BUSY)) != 0; }

/* FDEC; *starved when the buffer ends before its 32 bits */
static u32 fdec(struct dec *d, u32 fb, int *starved) {
  u32 v = mx_ipu_fdec(fb);
  if (!busy())
    return v;
  do {
    if (!more(d)) {
      *starved = 1;
      return 0;
    }
    mx_ipu_wait();
  } while (busy());
  return mx_ipu_top();
}

static int is_slice(u32 code) { return code >> 8 == 1 && (code & 0xFF) >= 0x01 && (code & 0xFF) <= 0xAF; }

/* Past a picture's slices on the EE: the next start code that is no slice. */
static int skip_slices(const u8 *buf, u32 size, u32 *pos) {
  u32 p = *pos;
  for (;;) {
    p = next_code(buf, p, size);
    if (p + 4 + MX_MPEG_AHEAD > size)
      return MX_MPEG_MORE;
    if (buf[p + 3] < 0x01 || buf[p + 3] > 0xAF)
      break;
    p += 4;
  }
  *pos = p;
  return MX_MPEG_SKIPPED;
}

/* ---- P and B pictures: a macroblock a BDEC, the prediction on the EE ---------- */

void mx_mpeg_refs(struct mx_mpeg *m, void *frames, u32 n) {
  m->frames = frames;
  m->frames_pa = mx_paddr_of(frames).v;
  m->nframes = (u8)(n < MX_MPEG_FRAMES ? MX_MPEG_FRAMES : n > 32 ? 32 : n);
  /* written by the DMAC only from here on: nothing of it may stay in the cache */
  mx_dcache_invalidate(frames, MX_MPEG_REF_BYTES(m->mbw, m->mbh, m->nframes));
  m->ref[0] = 0, m->ref[1] = 1, m->shown = m->decoding = MX_MPEG_NO_FRAME;
  m->nrefs = m->held = 0;
  m->hold = 0;
}

void mx_mpeg_hold(struct mx_mpeg *m, const void *pic, int on) {
  u32 f = (u32)((const u8 *)pic - m->frames) / MX_VPIC_BYTES(m->mbw, m->mbh);
  if (f < m->nframes)
    m->hold = on ? m->hold | 1u << f : m->hold & ~(1u << f);
}

/* A picture is kept in columns (<mx/vpic.h>): a block a prediction reads is
   one DMA piece a column for Y and one for Cb and Cr, and VU1 and the GS
   take it the same way. */
static u8 *frame(const struct mx_mpeg *m, u32 f) { return m->frames + f * MX_VPIC_BYTES(m->mbw, m->mbh); }

/* Eight pixels at a time in a 64-bit register: the EE's are that wide */
/* (a + b + 1) >> 1 of each byte */
static inline u64 avg2(u64 a, u64 b) { return (a | b) - (((a ^ b) & 0xFEFEFEFEFEFEFEFEull) >> 1); }

/* CSC takes macroblocks as the IPU's RAW8 (Y 16 x 16, Cb 8 x 8, Cr 8 x 8):
   gathered from the columns on the EE, a batch at a time */
#define CONV_MBS 32u
static u8 conv[CONV_MBS * 384] MX_ALIGNED(64) MX_IRQ_BSS;

void mx_mpeg_convert(const struct mx_mpeg *m, const void *pic, void *out) {
  u32 mbq = m->flags & MX_IPU_RGB16 ? MX_IPU_MB_RGB16 : MX_IPU_MB_RGB32;
  u32 n_mbs = (u32)m->mbw * m->mbh;
  const u8 *src = pic;
  mx_dcache_invalidate(pic, MX_VPIC_BYTES(m->mbw, m->mbh)); /* the DMAC wrote it */
  for (u32 i = 0; i < n_mbs; i += CONV_MBS) {
    u32 n = n_mbs - i < CONV_MBS ? n_mbs - i : CONV_MBS;
    u8 *d = conv;
    for (u32 k = 0; k < n; k++, d += 384) {
      u32 col = (i + k) % m->mbw, row = (i + k) / m->mbw;
      const u64 *y = (const u64 *)(const void *)(src + mx_vpic_y(m->mbw, m->mbh, col, row * 16));
      const u64 *c = (const u64 *)(const void *)(src + mx_vpic_c(m->mbw, m->mbh, col, row * 8));
      u64 *dy = (u64 *)(void *)d;
      for (u32 j = 0; j < 32; j++)
        dy[j] = y[j];
      for (u32 j = 0; j < 8; j++)
        dy[32 + j] = c[2 * j], dy[40 + j] = c[2 * j + 1];
    }
    mx_dcache_writeback(conv, n * 384);
    mx_ipu_csc(conv, n, m->flags, (u8 *)out + i * mbq * 16); /* done with conv when it returns */
  }
  mx_ipu_input_end();
  mx_dcache_invalidate(pic, MX_VPIC_BYTES(m->mbw, m->mbh)); /* nothing of it stays in the cache */
}

const void *mx_mpeg_shown(const struct mx_mpeg *m) {
  return m->frames && m->shown != MX_MPEG_NO_FRAME ? frame(m, m->shown) : 0;
}

/* Frame f is the picture given out: to out as RGB, if there is an out. */
static void show(struct mx_mpeg *m, u32 f, void *out) {
  m->shown = (u8)f;
  if (out)
    mx_mpeg_convert(m, frame(m, f), out); /* written by the DMAC: not in the cache */
}

int mx_mpeg_flush(struct mx_mpeg *m, void *out) {
  if (!m->frames || !m->held)
    return MX_MPEG_NONE;
  show(m, m->ref[1], out);
  m->held = 0;
  return MX_MPEG_PICTURE;
}

enum { MB_INTRA = 1, MB_PATTERN = 2, MB_BWD = 4, MB_FWD = 8, MB_QUANT = 16 };

/* A block to predict: h lines of Y (c 0, 16 pixels) or of Cb and Cr
   together (c 1, 8 each) to dst, a line dstep words after the one before;
   from its tile in the scratchpad (spr): the lines it needs of the
   reference's columns it touches (one, or two: the second next words on),
   its first pixel o pixels into the first column, a line adv words after
   the one before (2 for a frame's lines, 4 for a field's), mode: half a
   pixel to the right (1), down (2), both (3). */
struct req {
  u8 *dst;
  const u8 *spr;
  u8 c, o, next, h, adv, mode, dstep;
  u32 at; /* its tile's first column (physical) */
};

/* A macroblock on its way: issued (its tiles and blocks asked for), then
   finished */
struct item {
  u8 live, intra, coded, dirs; /* dirs: the directions whose tiles were asked for */
  u8 copy;                     /* the prediction fetched into the macroblock as it is */
  u16 col, row;
  u8 n[2];          /* blocks of each direction */
  struct req q[2][4];
};

struct pb {
  struct mx_mpeg *m;
  struct dec d;
  u32 w, used;   /* the stream's next 32 bits as FDEC gave them, and how many are taken */
  u8 valid, starved, bad;
  u8 *cur;             /* the picture being decoded */
  const u8 *from[2];   /* forward and backward reference */
  int pmv[2][2][2];    /* the vectors' predictors: [first, second][forward, backward][x, y] */
  u8 sel[2][2];        /* field prediction: the reference field of [field][direction] */
  u8 dirs, field;      /* the last macroblock's directions (MB_FWD | MB_BWD), field prediction */
  u8 slot, fetching;   /* the item issued last; the one whose tiles were asked for last (0xFF: none) */
  u32 pcr;             /* D_PCR without our CPC bits */
  struct item it[2];   /* the macroblock being finished and the one issued */
  u32 qsc;
  u32 cur_pa, from_pa[2]; /* the pictures' physical addresses, for the DMAC */
  u64 *tags;              /* the toSPR chains, one an item (UCAB) */
  u32 tags_pa;
  u32 ybase[2], cbase[2]; /* the references' Y and chroma columns (physical) */
  u32 ycol, ccol;         /* bytes a column */
};

/* FDEC, looked at: they end within cycles unless the stream's
   transfer has to go on. Returns what was decoded. */
static u32 quick(struct pb *p, u32 cmd) {
  MX_R32(MX_IPU_CMD) = cmd;
  for (int i = 0; i < 64; i++) {
    u64 v = MX_R64(MX_IPU_CMD);
    if (!(v >> 63))
      return (u32)v;
  }
  for (;;) {
    if (mx_ipu_wait() == MX_IPU_OK)
      return mx_ipu_result();
    if (!more(&p->d)) {
      p->starved = 1;
      return 0;
    }
  }
}
#define FDEC(fb) ((u32)MX_IPU_FDEC << 28 | (fb))

/* The stream's next 32 bits, those taken passed over: rarely (a macroblock's
   header is mostly in one word), so not inlined */
static __attribute__((noinline)) void refill(struct pb *p) {
  p->w = quick(p, FDEC(p->valid ? p->used : p->used & 63));
  p->used = 0;
  p->valid = 1;
}
/* The stream from here, at the top of a word: n bits (up to 32) of it
   at least, none taken. FDEC gives 32 bits at a time; the short codes of
   the macroblocks' headers are decoded from them on the EE, VDEC's tables
   (ISO 13818-2, B.1-B.4, B.10) as the EE's, a command for 32 bits instead
   of one a code. */
static inline u32 look(struct pb *p, u32 n) {
  if (!p->valid || p->used + n > 32)
    refill(p);
  return p->w << p->used;
}
/* n bits of the stream (1 .. 16) */
static inline u32 bits(struct pb *p, u32 n) {
  u32 v = look(p, n) >> (32 - n);
  p->used += n;
  return v;
}

/* The tables: an entry is the code's length << 8 | its value (VDEC's
   value), 0 for none. Codes of up to 5 bits by their 5 bits; the longer
   ones, which start with 0000, by 11 bits. */
static const u16 mbai5[32] = {
  0x000, 0x000, 0x507, 0x506, 0x405, 0x405, 0x404, 0x404, 0x303, 0x303, 0x303, 0x303,
  0x302, 0x302, 0x302, 0x302, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101,
  0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101, 0x101,
};
static const u16 mbai11[128] = {
  0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0xb23, 0x000, 0x000, 0x000,
  0x000, 0x000, 0x000, 0xb22, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000,
  0xb21, 0xb20, 0xb1f, 0xb1e, 0xb1d, 0xb1c, 0xb1b, 0xb1a, 0xb19, 0xb18, 0xb17, 0xb16,
  0xa15, 0xa15, 0xa14, 0xa14, 0xa13, 0xa13, 0xa12, 0xa12, 0xa11, 0xa11, 0xa10, 0xa10,
  0x80f, 0x80f, 0x80f, 0x80f, 0x80f, 0x80f, 0x80f, 0x80f, 0x80e, 0x80e, 0x80e, 0x80e,
  0x80e, 0x80e, 0x80e, 0x80e, 0x80d, 0x80d, 0x80d, 0x80d, 0x80d, 0x80d, 0x80d, 0x80d,
  0x80c, 0x80c, 0x80c, 0x80c, 0x80c, 0x80c, 0x80c, 0x80c, 0x80b, 0x80b, 0x80b, 0x80b,
  0x80b, 0x80b, 0x80b, 0x80b, 0x80a, 0x80a, 0x80a, 0x80a, 0x80a, 0x80a, 0x80a, 0x80a,
  0x709, 0x709, 0x709, 0x709, 0x709, 0x709, 0x709, 0x709, 0x709, 0x709, 0x709, 0x709,
  0x709, 0x709, 0x709, 0x709, 0x708, 0x708, 0x708, 0x708, 0x708, 0x708, 0x708, 0x708,
  0x708, 0x708, 0x708, 0x708, 0x708, 0x708, 0x708, 0x708,
};
static const u16 mbt_p[64] = {
  0x000, 0x611, 0x512, 0x512, 0x51a, 0x51a, 0x501, 0x501, 0x308, 0x308, 0x308, 0x308,
  0x308, 0x308, 0x308, 0x308, 0x202, 0x202, 0x202, 0x202, 0x202, 0x202, 0x202, 0x202,
  0x202, 0x202, 0x202, 0x202, 0x202, 0x202, 0x202, 0x202, 0x10a, 0x10a, 0x10a, 0x10a,
  0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a,
  0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a, 0x10a,
  0x10a, 0x10a, 0x10a, 0x10a,
};
static const u16 mbt_b[64] = {
  0x000, 0x611, 0x616, 0x61a, 0x51e, 0x51e, 0x501, 0x501, 0x408, 0x408, 0x408, 0x408,
  0x40a, 0x40a, 0x40a, 0x40a, 0x304, 0x304, 0x304, 0x304, 0x304, 0x304, 0x304, 0x304,
  0x306, 0x306, 0x306, 0x306, 0x306, 0x306, 0x306, 0x306, 0x20c, 0x20c, 0x20c, 0x20c,
  0x20c, 0x20c, 0x20c, 0x20c, 0x20c, 0x20c, 0x20c, 0x20c, 0x20c, 0x20c, 0x20c, 0x20c,
  0x20e, 0x20e, 0x20e, 0x20e, 0x20e, 0x20e, 0x20e, 0x20e, 0x20e, 0x20e, 0x20e, 0x20e,
  0x20e, 0x20e, 0x20e, 0x20e,
};
static const u16 mot5[32] = {
  0x000, 0x000, 0x503, 0x5fd, 0x402, 0x402, 0x4fe, 0x4fe, 0x301, 0x301, 0x301, 0x301,
  0x3ff, 0x3ff, 0x3ff, 0x3ff, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100,
  0x100, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100,
};
static const u16 mot11[128] = {
  0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000,
  0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000,
  0xb10, 0xbf0, 0xb0f, 0xbf1, 0xb0e, 0xbf2, 0xb0d, 0xbf3, 0xb0c, 0xbf4, 0xb0b, 0xbf5,
  0xa0a, 0xa0a, 0xaf6, 0xaf6, 0xa09, 0xa09, 0xaf7, 0xaf7, 0xa08, 0xa08, 0xaf8, 0xaf8,
  0x807, 0x807, 0x807, 0x807, 0x807, 0x807, 0x807, 0x807, 0x8f9, 0x8f9, 0x8f9, 0x8f9,
  0x8f9, 0x8f9, 0x8f9, 0x8f9, 0x806, 0x806, 0x806, 0x806, 0x806, 0x806, 0x806, 0x806,
  0x8fa, 0x8fa, 0x8fa, 0x8fa, 0x8fa, 0x8fa, 0x8fa, 0x8fa, 0x805, 0x805, 0x805, 0x805,
  0x805, 0x805, 0x805, 0x805, 0x8fb, 0x8fb, 0x8fb, 0x8fb, 0x8fb, 0x8fb, 0x8fb, 0x8fb,
  0x704, 0x704, 0x704, 0x704, 0x704, 0x704, 0x704, 0x704, 0x704, 0x704, 0x704, 0x704,
  0x704, 0x704, 0x704, 0x704, 0x7fc, 0x7fc, 0x7fc, 0x7fc, 0x7fc, 0x7fc, 0x7fc, 0x7fc,
  0x7fc, 0x7fc, 0x7fc, 0x7fc, 0x7fc, 0x7fc, 0x7fc, 0x7fc,
};

/* a code: its value, taken; 0 for none (nothing taken) */
static inline u32 code(struct pb *p, u32 e) {
  p->used += e >> 8;
  return e & 0xFF;
}
static inline u32 mbai(struct pb *p) {
  u32 x = look(p, 11);
  u32 v = code(p, x >= 0x10000000u ? mbai5[x >> 27] : mbai11[x >> 21]);
  return v == 0x22 && p->m->mpeg2 ? 0 : v; /* macroblock_stuffing: MPEG-1's only */
}
static inline u32 mbtype(struct pb *p) {
  u32 x = look(p, 6), t = p->m->type;
  if (t == MX_MPEG_B)
    return code(p, mbt_b[x >> 26]);
  if (t == MX_MPEG_P)
    return code(p, mbt_p[x >> 26]);
  return code(p, x >> 31 ? 0x101u : x >> 30 ? 0x211u : 0); /* I: 1 intra, 01 intra + quant */
}
/* motion_code: 0x100 | code (as s8): 0 only for none */
static inline u32 motion(struct pb *p) {
  u32 x = look(p, 11), e = x >= 0x10000000u ? mot5[x >> 27] : mot11[x >> 21];
  p->used += e >> 8;
  return e ? 0x100u | (e & 0xFF) : 0;
}

/* motion_vector's component: the code, its residual, the new vector from
   its predictor (ISO 13818-2, 7.6.3.1) */
static int vector(struct pb *p, int pred, u32 f_code) {
  u32 v = motion(p);
  if (!v) {
    p->bad = 1;
    return pred;
  }
  int code = (s8)v, r_size = (int)f_code - 1, delta = code;
  if (code && r_size > 0) {
    int a = code < 0 ? -code : code;
    delta = ((a - 1) << r_size) + (int)bits(p, (u32)r_size) + 1;
    if (code < 0)
      delta = -delta;
  }
  int range = 16 << (r_size > 0 ? r_size : 0), vec = pred + delta;
  if (vec < -range)
    vec += 2 * range;
  else if (vec >= range)
    vec -= 2 * range;
  return vec;
}

/* motion_vectors(s) of a frame picture: one vector (frame prediction) or
   two with their fields (field prediction) */
static void vectors(struct pb *p, int s, int field) {
  const struct mx_mpeg *m = p->m;
  if (!field) {
    p->pmv[0][s][0] = vector(p, p->pmv[0][s][0], m->f_code[s][0]);
    p->pmv[0][s][1] = vector(p, p->pmv[0][s][1], m->f_code[s][1]);
    p->pmv[1][s][0] = p->pmv[0][s][0];
    p->pmv[1][s][1] = p->pmv[0][s][1];
    return;
  }
  for (int r = 0; r < 2; r++) {
    p->sel[r][s] = (u8)bits(p, 1);
    p->pmv[r][s][0] = vector(p, p->pmv[r][s][0], m->f_code[s][0]);
    p->pmv[r][s][1] = vector(p, p->pmv[r][s][1] >> 1, m->f_code[s][1]) << 1;
  }
}

/* ---- the prediction in the scratchpad ------------------------------------------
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
   scratchpad (SPR_BLOCK, SPR_TILES, SPR_OUT), the two items in turn. */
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
#define TAGS_MAX 16 /* 2 directions, 4 blocks, 2 columns */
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

/* The block of h lines (c: chroma) at (x, y) of a field (lines first +
   y * step of the plane) moved by (dx, dy) half pixels, kept inside the
   plane (width x lines), from direction s: q, and its tile asked for in ch */
static inline __attribute__((always_inline)) struct req *
block(const struct pb *p, struct chain *ch, struct req *q, int s, int c, int x, int y, int dx, int dy,
      int width, int lines, int first, int step, int h, u8 *dst, int dstride) {
  const int w = c ? 8 : 16, sh = c ? 3 : 4;
  int hx = dx & 1, hy = dy & 1;
  x += dx >> 1;
  y += dy >> 1;
  if (x < 0)
    x = 0, hx = 0;
  if (x > width - w - hx)
    x = width - w, hx = 0;
  if (y < 0)
    y = 0, hy = 0;
  if (y > lines - h - hy)
    y = lines - h, hy = 0;
  u32 c0 = (u32)x >> sh, nc = (((u32)x + w - 1 + hx) >> sh) - c0 + 1;
  u32 l0 = (u32)(first + y * step), nl = (u32)((h - 1 + hy) * step + 1);
  q->dst = dst, q->spr = SPR(ch->spr);
  q->c = (u8)c, q->o = (u8)(x & (w - 1)), q->next = (u8)(nc > 1 ? nl * 2 : 0), q->h = (u8)h;
  q->adv = (u8)(step * 2), q->mode = (u8)(hx | hy << 1), q->dstep = (u8)(dstride / 8);
  u32 col = c ? p->ccol : p->ycol;
  u32 at = (c ? p->cbase[s] : p->ybase[s]) + c0 * col + l0 * 16u;
  q->at = at;
  emit(ch, at, nl);
  if (nc > 1)
    emit(ch, at + col, nl);
  ch->spr += nl * nc * 16u;
  return q + 1;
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
   two words as they are, Y's or Cb's and Cr's alike. */
static inline __attribute__((always_inline)) void predict_mode(const struct req *q, int avg, int mode,
                                                               int c, int al) {
  const int hx = mode & 1, hy = mode >> 1;
  u32 o = q->o, next = q->next;
  /* word k of a line (0, 1 of its column, then the next column's; a last
     word read but shifted out entirely, when a line ends on a word); for
     chroma Cb's word (Cr's is the one after) */
  u32 wy[4] = {0, 1, next, next + 1}, wc[2] = {0, next};
  const u32 *wo = c ? wc : wy;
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
      v0 = src[0], v1 = src[1];
    else if (!c) {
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
      h1 = ((v1 & hi) >> 2) + ((u1 & hi) >> 2), l1 = (v1 & lo) + (u1 & lo);
    }
    if (hy && !j) { /* the first line only for the next */
      pa0 = mode == 3 ? h0 : v0, pa1 = mode == 3 ? h1 : v1, pb0 = l0, pb1 = l1;
      continue;
    }
    u64 r0, r1;
    if (mode == 0)
      r0 = v0, r1 = v1;
    else if (mode == 1)
      r0 = avg2(v0, u0), r1 = avg2(v1, u1);
    else if (mode == 2)
      r0 = avg2(pa0, v0), r1 = avg2(pa1, v1);
    else {
      const u64 two = 0x0202020202020202ull;
      r0 = pa0 + h0 + (((pb0 + l0 + two) >> 2) & lo), r1 = pa1 + h1 + (((pb1 + l1 + two) >> 2) & lo);
    }
    if (mode == 2)
      pa0 = v0, pa1 = v1;
    else if (mode == 3)
      pa0 = h0, pa1 = h1, pb0 = l0, pb1 = l1;
    if (avg)
      r0 = avg2(dst[0], r0), r1 = avg2(dst[1], r1);
    dst[0] = r0, dst[1] = r1;
    dst += dstep;
  }
}

static void predict(const struct req *q, int avg) {
#define PRED(mode)                                                                                     \
  case mode:                                                                                           \
    if (!(mode & 1) && !q->o)                                                                          \
      predict_mode(q, avg, mode, 0, 1);                                                                \
    else if (q->c)                                                                                     \
      predict_mode(q, avg, mode, 1, 0);                                                                \
    else                                                                                               \
      predict_mode(q, avg, mode, 0, 0);                                                                \
    break;
  switch (q->mode) {
    PRED(0)
    PRED(1)
    PRED(2)
    PRED(3)
  }
#undef PRED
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

/* The macroblock at (col, row) into the next item: from the directions in
   p->dirs with the vectors in pmv (not intra), its tiles asked for by one
   toSPR chain of both directions, not waited for. */
static struct item *issue_(struct pb *p, u32 col, u32 row, int intra, int coded);
static struct item *issue(struct pb *p, u32 col, u32 row, int intra, int coded) {
  PROF(u32 t0 = mx_count());
  struct item *it = issue_(p, col, row, intra, coded);
  PROF(mx_mpeg_prof.issue_t[p->m->type - 1] += mx_count() - t0);
  return it;
}
static struct item *issue_(struct pb *p, u32 col, u32 row, int intra, int coded) {
  const struct mx_mpeg *m = p->m;
  u32 k = p->slot ^ 1u;
  p->slot = (u8)k;
  struct item *it = &p->it[k];
  it->live = 1, it->intra = (u8)intra, it->coded = (u8)coded, it->dirs = 0, it->copy = 0;
  it->col = (u16)col, it->row = (u16)row;
  if (intra)
    return it;
  u8 *mb = SPR(SPR_MB(k));
  /* each item its own chain: the one before may still run */
  u64 *tags = p->tags + k * TAGS_MAX * 2;
  struct chain ch = {.tag = tags, .spr = SPR_TILES(k)};
  int x = (int)col * 16, y = (int)row * 16, W = m->mbw * 16, H = m->mbh * 16;
  for (int s = 0; s < 2; s++) {
    if (!(p->dirs & (s ? MB_BWD : MB_FWD)))
      continue;
    struct req *q = it->q[s];
    if (!p->field) {
      int full = m->full_pel[s];
      int dx = p->pmv[0][s][0] << full, dy = p->pmv[0][s][1] << full;
      q = block(p, &ch, q, s, 0, x, y, dx, dy, W, H, 0, 1, 16, mb, 16);
      /* Cb and Cr: one block, their lines side by side (Cr 8 bytes on) */
      q = block(p, &ch, q, s, 1, x / 2, y / 2, dx / 2, dy / 2, W / 2, H / 2, 0, 1, 8, mb + MB_C, 16);
    } else
      for (int r = 0; r < 2; r++) {
        int dx = p->pmv[r][s][0], dy = p->pmv[r][s][1] >> 1, f = p->sel[r][s];
        q = block(p, &ch, q, s, 0, x, y / 2, dx, dy, W, H / 2, f, 2, 8, mb + r * 16, 32);
        q = block(p, &ch, q, s, 1, x / 2, y / 4, dx / 2, dy / 2, W / 2, H / 4, f, 2, 4, mb + MB_C + r * 16,
                  32);
      }
    it->n[s] = (u8)(q - it->q[s]);
    it->dirs |= (u8)(1 << s);
  }
  if (!it->dirs)
    return it;
  /* One direction, frame prediction, whole pixels at whole columns: the
     prediction is the reference's Y lines and chroma lines as they are,
     fetched into the macroblock itself (a quadword between them where the
     put's tag goes), once its put before is done */
  u32 sadr = SPR_TILES(k);
  const struct req *q0 = it->q[it->dirs >> 1];
  if (it->dirs != 3 && !p->field && !(q0[0].o | q0[0].mode | q0[1].o | q0[1].mode)) {
    ch.tag = tags, ch.pend = 0;
    emit(&ch, q0[0].at, 16);
    emit(&ch, q0[0].at, 1);
    emit(&ch, q0[1].at, 8);
    it->copy = 1;
    sadr = SPR_MB(k);
    spr_wait();
  }
  /* the last REF a REFE (UCAB: written, never read) */
  *ch.tag = (ch.pend & ~(7ull << 28)) | (u64)MX_TAG_REFE << 28;
  PROF(u32 ty = m->type - 1; mx_mpeg_prof.predicted[ty]++;
       mx_mpeg_prof.refs[ty] += ch.n; mx_mpeg_prof.ref_qw[ty] += ch.qw);
  spr_start(MX_CH_TOSPR);
  MX_DMA_REG(MX_CH_TOSPR, SADR) = sadr;
  MX_DMA_REG(MX_CH_TOSPR, QWC) = 0;
  /* no sync.l: uncached and UCAB stores go out on the bus in order, the
     tags before the registers */
  MX_DMA_REG(MX_CH_TOSPR, TADR) = p->tags_pa + k * TAGS_MAX * 16u;
  MX_DMA_REG(MX_CH_TOSPR, CHCR) = MX_CHCR_CHAIN | MX_CHCR_STR;
  MX_R32(MX_D_PCR) = p->pcr | 1u << MX_CH_FROMSPR;
  p->fetching = (u8)k;
  return it;
}

static void blocks(const void *block, void *mb, int intra);
static void put_mb(struct pb *p, u32 col, u32 row, u32 k);

/* Item k finished: predicted from its tiles, its blocks added, and sent */
static void finish(struct pb *p, u32 k) {
  struct item *it = &p->it[k];
  if (!it->live)
    return;
  it->live = 0;
  PROF(u32 ty = p->m->type - 1);
  if (it->dirs) {
    PROF(u32 t0 = mx_count());
    if (p->fetching == k) { /* the last asked for: wait for it */
      dma_done(MX_CH_TOSPR);
      p->fetching = 0xFF;
    }
    PROF(u32 t1 = mx_count(); mx_mpeg_prof.fetch[ty] += t1 - t0);
    PROF({
      int all = it->dirs != 3;
      for (int s = 0; s < 2; s++)
        for (int i = 0; it->dirs >> s & 1 && i < it->n[s]; i++) {
          int cp = !it->q[s][i].o && !it->q[s][i].mode;
          mx_mpeg_prof.copy_blocks[ty] += (u32)cp;
          all &= cp;
        }
      mx_mpeg_prof.copy_mbs[ty] += (u32)all;
      mx_mpeg_prof.copy_plain[ty] += (u32)(all && !it->coded);
    });
    int avg = 0;
    for (int s = 0; s < 2 && !it->copy; s++)
      if (it->dirs >> s & 1) {
        for (int i = 0; i < it->n[s]; i++) {
          PROF(mx_mpeg_prof.modes[ty][it->q[s][i].mode]++);
          predict(&it->q[s][i], avg);
        }
        avg = 1;
      }
    PROF(mx_mpeg_prof.compute[ty] += mx_count() - t1);
  }
  if (it->coded) {
    PROF(u32 t2 = mx_count());
    blocks(SPR(SPR_BLOCK(k)), SPR(SPR_MB(k)), it->intra);
    PROF(mx_mpeg_prof.add[ty] += mx_count() - t2);
  }
  PROF(u32 t3 = mx_count());
  put_mb(p, it->col, it->row, k);
  PROF(mx_mpeg_prof.put_t[ty] += mx_count() - t3);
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
static void blocks(const void *block, void *mb, int intra) {
  if (intra)
    blocks_((const s16x8 *)block, (u8x16 *)mb, 1);
  else
    blocks_((const s16x8 *)block, (u8x16 *)mb, 0);
}

/* Item k's macroblock to its place in the picture: Y and the chroma by one
   fromSPR destination chain, the tags in front of them */
static void put_mb(struct pb *p, u32 col, u32 row, u32 k) {
  const struct mx_mpeg *m = p->m;
  u64 *t = (u64 *)(void *)SPR(SPR_OUT(k));
  t[0] = mx_dmatag(MX_TAG_CNT, 16, (mx_paddr){p->cur_pa + mx_vpic_y(m->mbw, m->mbh, col, row * 16)}, 0);
  t[MB_C / 8] = /* after Y: in front of the chroma */
      mx_dmatag(MX_TAG_END, 8, (mx_paddr){p->cur_pa + mx_vpic_c(m->mbw, m->mbh, col, row * 8)}, 0);
  spr_start(MX_CH_FROMSPR);
  /* no sync.l: the tags and pixels are in the scratchpad, written before the
     registers' uncached stores leave for the bus */
  MX_DMA_REG(MX_CH_FROMSPR, SADR) = SPR_OUT(k);
  MX_DMA_REG(MX_CH_FROMSPR, QWC) = 0;
  MX_DMA_REG(MX_CH_FROMSPR, CHCR) = MX_CHCR_CHAIN | MX_CHCR_STR;
  MX_R32(MX_D_PCR) = p->pcr | SPR_DONE;
}

/* The slices of a picture, macroblock by macroblock. Returns MX_MPEG_MORE,
   or MX_MPEG_PICTURE with *pos after it and m->errors, m->decoded set. Not
   inlined: the hot code (this loop, issue, finish, vector) is to stay
   together and within the 16 KB I-cache, without mx_mpeg_picture's cold
   code between it (docs/video-pipeline.md). */
static __attribute__((noinline)) int slices(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos, u32 cur,
                                            int limited, u32 until) {
  struct pb p = {.m = m, .d = {buf, *pos >> 4, 0, size >> 4}, .slot = 1, .fetching = 0xFF};
  p.cur = frame(m, cur);
  p.from[0] = frame(m, m->type == MX_MPEG_B ? m->ref[0] : m->ref[1]);
  p.from[1] = frame(m, m->ref[1]);
  u32 fbytes = MX_VPIC_BYTES(m->mbw, m->mbh);
  p.cur_pa = m->frames_pa + cur * fbytes;
  p.from_pa[0] = m->frames_pa + (m->type == MX_MPEG_B ? m->ref[0] : m->ref[1]) * fbytes;
  p.from_pa[1] = m->frames_pa + m->ref[1] * fbytes;
  p.tags = MX_UCAB((u64 *)(void *)(m->frames + m->nframes * fbytes));
  p.tags_pa = m->frames_pa + m->nframes * fbytes;
  /* both channels' end status set: a quadword each way where it is not
     (mx_dma_init, another user cleared it), before the tags are written */
  dma_done(MX_CH_TOSPR);
  dma_done(MX_CH_FROMSPR);
  u32 ended = MX_R32(MX_D_STAT);
  if (!(ended >> MX_CH_FROMSPR & 1)) {
    MX_DMA_REG(MX_CH_FROMSPR, MADR) = p.tags_pa;
    MX_DMA_REG(MX_CH_FROMSPR, SADR) = SPR_SPARE;
    MX_DMA_REG(MX_CH_FROMSPR, QWC) = 1;
    MX_DMA_REG(MX_CH_FROMSPR, CHCR) = MX_CHCR_STR;
    dma_done(MX_CH_FROMSPR);
  }
  if (!(ended >> MX_CH_TOSPR & 1)) {
    MX_DMA_REG(MX_CH_TOSPR, MADR) = p.tags_pa;
    MX_DMA_REG(MX_CH_TOSPR, SADR) = SPR_SPARE;
    MX_DMA_REG(MX_CH_TOSPR, QWC) = 1;
    MX_DMA_REG(MX_CH_TOSPR, CHCR) = MX_CHCR_STR;
    dma_done(MX_CH_TOSPR);
  }
  p.pcr = MX_R32(MX_D_PCR) & ~SPR_DONE;
  MX_R32(MX_D_PCR) = p.pcr | SPR_DONE;
  for (u32 i = 0; i < 2 * TAGS_MAX; i++)
    p.tags[i * 2 + 1] = 0; /* the tags' upper halves, never written again */
  for (int s = 0; s < 2; s++)
    p.ybase[s] = p.from_pa[s], p.cbase[s] = p.from_pa[s] + mx_vpic_c(m->mbw, m->mbh, 0, 0);
  p.ycol = mx_vpic_y(m->mbw, m->mbh, 1, 0), p.ccol = mx_vpic_c(m->mbw, m->mbh, 1, 0) - mx_vpic_c(m->mbw, m->mbh, 0, 0);
  u32 n = p.d.endq - p.d.q0;
  if (n > FEED_MAX)
    n = FEED_MAX;
  p.d.fedq = p.d.q0 + n;
  mx_ipu_input(buf + p.d.q0 * 16, n, (*pos & 15) * 8);
  int frame_only = !m->mpeg2 || m->frame_dct; /* no frame_motion_type, no dct_type */
  u32 code = 0x100u | buf[*pos + 3], mbs = (u32)m->mbw * m->mbh;
  int partial = 0;

  while (is_slice(code) && !p.starved) {
    u32 row = (code & 0xFF) - 1, addr = row * m->mbw, first = 1;
    int dc_reset = 1;
    p.valid = 0, p.used = 32; /* past the start code */
    p.qsc = bits(&p, 5);
    while (bits(&p, 1)) /* extra_information_slice */
      bits(&p, 8);
    memset(p.pmv, 0, sizeof p.pmv);
    p.dirs = MB_FWD, p.field = 0;
    p.bad = row >= m->mbh;
    while (!p.bad && !p.starved) {
      /* the address: macroblocks passed over come from the reference */
      u32 inc = 0, v;
      while ((v = mbai(&p)) >= 0x22)
        if (v == 0x23)
          inc += 33; /* macroblock_escape; 0x22: MPEG-1's stuffing */
      if (!v || p.starved) {
        p.bad = !p.starved;
        break;
      }
      inc += v;
      if (first) {
        addr += inc - 1; /* the slice's column */
        first = 0;
      } else if (inc > 1) {
        if (m->type == MX_MPEG_P) {
          memset(p.pmv, 0, sizeof p.pmv);
          p.dirs = MB_FWD, p.field = 0;
        }
        PROF(u32 t0 = mx_count());
        for (u32 k = 1; k < inc && addr < mbs; k++, addr++, m->decoded++) {
          issue(&p, addr % m->mbw, addr / m->mbw, 0, 0);
          finish(&p, p.slot ^ 1u);
          PROF(mx_mpeg_prof.skipped[m->type - 1]++);
        }
        PROF(mx_mpeg_prof.predict[m->type - 1] += mx_count() - t0);
        dc_reset = 1;
      }
      if (addr >= mbs) {
        p.bad = 1;
        break;
      }
      u32 col = addr % m->mbw, r = addr / m->mbw;
      u32 t = mbtype(&p) & 0x1F;
      if (!t) {
        p.bad = !p.starved;
        break;
      }
      int field = 0, dct_field = 0;
      if (!frame_only) {
        if (t & (MB_FWD | MB_BWD)) {
          u32 mt = bits(&p, 2); /* frame_motion_type: 1 field, 2 frame, 3 dual prime */
          field = mt == 1;
          if (mt != 1 && mt != 2) {
            p.bad = 1;
            break;
          }
        }
        if (t & (MB_INTRA | MB_PATTERN))
          dct_field = (int)bits(&p, 1);
      }
      if (t & MB_QUANT)
        p.qsc = bits(&p, 5);
      if (t & MB_INTRA) {
        memset(p.pmv, 0, sizeof p.pmv);
        p.dirs = MB_FWD, p.field = 0; /* nothing may be passed over after it in a B picture */
      } else {
        if (m->type == MX_MPEG_P && !(t & MB_FWD)) {
          memset(p.pmv, 0, sizeof p.pmv); /* no vector: the same place */
          field = 0;
        }
        if (t & MB_FWD)
          vectors(&p, 0, field);
        if (t & MB_BWD)
          vectors(&p, 1, field);
        p.dirs = (u8)(m->type == MX_MPEG_P ? MB_FWD : t & (MB_FWD | MB_BWD));
        p.field = (u8)field;
        if (p.bad || p.starved)
          break;
      }
      /* issued: its tiles asked for and its blocks decoded by the IPU, while
         the EE finishes the macroblock before it */
      int coded = (t & (MB_INTRA | MB_PATTERN)) != 0;
      PROF(struct mx_mpeg_prof *pf = &mx_mpeg_prof; u32 ty = m->type - 1; u32 t1 = mx_count());
      PROF(pf->mbs[ty]++; if (t & MB_INTRA) pf->intra[ty]++; else if (coded) pf->coded[ty]++; else pf->nocoef[ty]++);
      PROF(if (p.dirs == (MB_FWD | MB_BWD) && !(t & MB_INTRA)) pf->bidir[ty]++; if (field) pf->field[ty]++);
      struct item *it = issue(&p, col, r, (t & MB_INTRA) != 0, coded);
      if (coded) {
        u32 fl = (t & MB_INTRA ? MX_IPU_BDEC_INTRA | (dc_reset ? MX_IPU_BDEC_DCR : 0) : 0) |
                 (dct_field ? MX_IPU_BDEC_FIELD : 0);
        mx_ipu_bdec_spr(p.valid ? p.used : 0, p.qsc, fl, SPR_BLOCK(p.slot));
        p.valid = 0, p.used = 0;
      }
      finish(&p, p.slot ^ 1u);
      PROF(u32 t2 = mx_count(); pf->predict[ty] += t2 - t1);
      if (coded) {
        int got = mx_ipu_bdec_wait();
        while (got == MX_IPU_STARVED) {
          if (!more(&p.d)) {
            p.starved = 1;
            break;
          }
          got = mx_ipu_bdec_wait();
        }
        if (p.starved)
          break;
        if (got != 1) {
          it->live = 0; /* its blocks are not there */
          p.bad = 1;
          break;
        }
        PROF(pf->wait[ty] += mx_count() - t2);
        /* the stream's next 32 bits where BDEC left it, from IPU_TOP: no
           FDEC for them (when they are not all there yet, the next look's) */
        u64 top = MX_R64(MX_IPU_TOP);
        if (!(top >> 63))
          p.w = (u32)top, p.used = 0, p.valid = 1;
      }
      dc_reset = !(t & MB_INTRA);
      /* after a frame-predicted macroblock in a B picture one passed over
         uses its vectors; after a field-predicted one it may not be */
      addr++;
      m->decoded++;
      /* the slice's end: 23 zero bits and more before the next start code */
      if (look(&p, 23) >> 9 == 0)
        break;
    }
    if (p.starved)
      break;
    finish(&p, p.slot); /* the slice's last macroblock */
    if (p.bad)
      m->errors++;
    /* the next start code: found on the EE from where the IPU is */
    u32 at = next_code(buf, p.d.q0 * 16 + (mx_ipu_pos() + (p.valid ? p.used : 0)) / 8, size);
    if (at + 4 + MX_MPEG_AHEAD > size) {
      p.starved = 1;
      break;
    }
    code = 0x100u | buf[at + 3];
    *pos = at;
    if (!is_slice(code))
      break;
    if (limited && (s32)(mx_count() - until) >= 0) {
      partial = 1; /* the rest from this slice on, in the next call */
      break;
    }
    /* on from there (the IPU's own place is within a few bytes of it) */
    p.d.q0 = at >> 4;
    n = p.d.endq - p.d.q0;
    if (n > FEED_MAX)
      n = FEED_MAX;
    p.d.fedq = p.d.q0 + n;
    mx_ipu_input(buf + p.d.q0 * 16, n, (at & 15) * 8);
  }
  mx_ipu_input_end();
  /* nothing left on its way (a picture cut off is decoded again) */
  dma_done(MX_CH_TOSPR);
  dma_done(MX_CH_FROMSPR);
  MX_R32(MX_D_PCR) = p.pcr;
  return p.starved ? MX_MPEG_MORE : partial ? MX_MPEG_PARTIAL : MX_MPEG_PICTURE;
}

/* A picture with mx_mpeg_refs: decoded to Y, Cb, Cr, and the one whose turn
   it is converted to out. */
static int picture_refs(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos, void *out, int limited,
                        u32 until) {
  int b = m->type == MX_MPEG_B;
  /* what is not decoded: field pictures, concealment vectors, other chroma;
     a P picture without its reference, a B picture without both */
  if (m->decoding == MX_MPEG_NO_FRAME &&
      (m->type < MX_MPEG_I || m->type > MX_MPEG_B || m->structure != 3 || m->chroma != 1 || m->conceal ||
       m->nrefs < (b ? 2 : m->type == MX_MPEG_P ? 1 : 0)))
    return skip_slices(buf, size, pos);

  for (int n = 0; n < 2; n++)
    if (m->iq_load[n]) {
      mx_ipu_setiq_mem(n, m->iq[n]);
      m->iq_load[n] = 0;
    }
  mx_ipu_ctrl((u32)(MX_SET(IPU_CTRL_IDP, m->dc_prec) | MX_SET(IPU_CTRL_AS, m->alt_scan) |
                    MX_SET(IPU_CTRL_IVF, m->vlc_fmt) | MX_SET(IPU_CTRL_QST, m->q_type) |
                    MX_SET(IPU_CTRL_MP1, !m->mpeg2) | MX_SET(IPU_CTRL_PCT, m->type)));
  /* into a frame that is neither reference nor the picture given out last
     (the GS may still be reading it: <mx/mbshow.h>) nor held; a reference
     picture then takes the older one's place, which the newer one's
     predictions no longer need. A picture begun goes on in its frame. */
  u32 cur = m->decoding;
  if (cur == MX_MPEG_NO_FRAME) {
    for (cur = 0; cur < m->nframes; cur++)
      if (cur != m->ref[0] && cur != m->ref[1] && cur != m->shown && !(m->hold >> cur & 1))
        break;
    if (cur == m->nframes)
      return MX_MPEG_WAIT;
    m->decoding = (u8)cur;
    m->decoded = m->errors = 0;
  }
  u32 start = *pos;
  mx_ipu_direct(1);
  PROF(u32 ty = m->type - 1; u32 t0 = mx_count());
  int r = slices(m, buf, size, pos, cur, limited, until);
  PROF(mx_mpeg_prof.slices[ty] += mx_count() - t0; mx_mpeg_prof.pictures[ty]++);
  mx_ipu_direct(0);
  if (r == MX_MPEG_MORE) { /* from start again (in the same frame) with more of the stream */
    *pos = start;
    mx_ipu_reset();
    m->iq_load[0] = m->iq_load[1] = 1;
    return r;
  }
  if (r == MX_MPEG_PARTIAL)
    return r;
  m->decoding = MX_MPEG_NO_FRAME;
  if (b) {
    PROF(t0 = mx_count());
    show(m, cur, out);
    PROF(mx_mpeg_prof.csc[ty] += mx_count() - t0);
    return MX_MPEG_PICTURE;
  }
  /* the newer reference is shown now that the one after it is decoded */
  int had = m->held;
  if (had) {
    PROF(t0 = mx_count());
    show(m, m->ref[1], out);
    PROF(mx_mpeg_prof.csc[ty] += mx_count() - t0);
  }
  m->ref[0] = m->ref[1];
  m->ref[1] = (u8)cur;
  if (m->nrefs < 2)
    m->nrefs++;
  m->held = 1;
  return had ? MX_MPEG_PICTURE : MX_MPEG_NONE;
}

int mx_mpeg_picture_until(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos, void *out, u32 until) {
  if (!m->have_seq)
    return MX_MPEG_BAD;
  if (m->frames)
    return picture_refs(m, buf, size, pos, out, 1, until);
  return mx_mpeg_picture(m, buf, size, pos, out);
}

int mx_mpeg_picture(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos, void *out) {
  if (!m->have_seq)
    return MX_MPEG_BAD;
  if (m->frames)
    return picture_refs(m, buf, size, pos, out, 0, 0);
  /* what the IPU alone decodes: an intra frame picture in 4:2:0 without
     concealment vectors, a row of macroblocks within a transfer */
  if (m->type != MX_MPEG_I || m->structure != 3 || m->chroma != 1 || m->conceal || m->mbw > 1023)
    return skip_slices(buf, size, pos);

  for (int n = 0; n < 2; n++)
    if (m->iq_load[n]) {
      mx_ipu_setiq_mem(n, m->iq[n]);
      m->iq_load[n] = 0;
    }
  mx_ipu_ctrl((u32)(MX_SET(IPU_CTRL_IDP, m->dc_prec) | MX_SET(IPU_CTRL_AS, m->alt_scan) |
                    MX_SET(IPU_CTRL_IVF, m->vlc_fmt) | MX_SET(IPU_CTRL_QST, m->q_type) |
                    MX_SET(IPU_CTRL_MP1, !m->mpeg2) | MX_SET(IPU_CTRL_PCT, MX_MPEG_I)));

  u32 mbq = m->flags & MX_IPU_RGB16 ? MX_IPU_MB_RGB16 : MX_IPU_MB_RGB32;
  u32 flags = m->flags | (m->mpeg2 && !m->frame_dct ? MX_IPU_IDEC_DTD : 0);
  struct dec d = {buf, *pos >> 4, 0, size >> 4};
  u32 n = d.endq - d.q0;
  if (n > FEED_MAX)
    n = FEED_MAX;
  d.fedq = d.q0 + n;
  mx_ipu_input(buf + d.q0 * 16, n, (*pos & 15) * 8);

  int starved = 0;
  m->decoded = m->errors = 0;
  u32 code = 0x100u | buf[*pos + 3]; /* mx_mpeg_headers saw it */
  while (is_slice(code)) {
    u32 row = (code & 0xFF) - 1, col = 0, fb = 0;
    /* quantiser_scale_code (5), extra_bit_slice (0), then the first
       macroblock's address increment: '1' for column 0 */
    u32 v = fdec(&d, 32, &starved);
    if (starved)
      break;
    int bad = (v >> 26 & 1) || row >= m->mbh;
    if (v >> 25 & 1) {
      fb = 7;
    } else if (!bad) {
      u32 inc = mx_ipu_vdec(MX_IPU_VLC_MBAI, 6);
      if (busy()) { /* the transfer's end inside the code */
        if (!more(&d)) {
          starved = 1;
          break;
        }
        mx_ipu_wait();
        inc = 0; /* the slice is given up */
      }
      col = (inc & 0xFFFF) - 1;
      bad = !inc || col >= m->mbw;
      fb = 0;
    }
    if (!bad) {
      int r = mx_ipu_idec(fb, v >> 27, flags, (u8 *)out + (row * m->mbw + col) * mbq * 16, m->mbw - col);
      while (r == MX_IPU_STARVED) {
        if (!more(&d)) {
          starved = 1;
          break;
        }
        r = mx_ipu_wait();
      }
      if (starved)
        break;
      if (r > 0)
        m->decoded += (u16)r;
      u32 st = mx_ipu_status();
      bad = r < 0 || MX_GET(IPU_CTRL_ECD, st) || !MX_GET(IPU_CTRL_SCD, st);
      if (r == MX_IPU_FULL) { /* the IPU was reset */
        m->iq_load[0] = m->iq_load[1] = 1;
        m->errors++;
        return skip_slices(buf, size, pos) == MX_MPEG_MORE ? MX_MPEG_MORE : MX_MPEG_PICTURE;
      }
    }
    if (bad) {
      /* on from the next start code, found on the EE */
      m->errors++;
      u32 p = next_code(buf, d.q0 * 16 + mx_ipu_pos() / 8 + 1, size);
      if (p + 4 + MX_MPEG_AHEAD > size) {
        starved = 1;
        break;
      }
      d.q0 = p >> 4;
      n = d.endq - d.q0;
      if (n > FEED_MAX)
        n = FEED_MAX;
      d.fedq = d.q0 + n;
      mx_ipu_input(buf + d.q0 * 16, n, (p & 15) * 8);
      code = 0x100u | buf[p + 3];
      continue;
    }
    code = mx_ipu_top();
  }
  if (starved) {
    mx_ipu_reset();
    m->iq_load[0] = m->iq_load[1] = 1;
    return MX_MPEG_MORE;
  }
  *pos = d.q0 * 16 + mx_ipu_pos() / 8;
  mx_ipu_input_end(); /* the channel would go on filling the FIFO with what follows */
  return MX_MPEG_PICTURE;
}

/* ---- to lines of pixels ------------------------------------------------------- */

void mx_mpeg_raster(const struct mx_mpeg *m, const void *mbs, void *out, u32 stride) {
  u32 px = m->flags & MX_IPU_RGB16 ? 2 : 4, mb = 256 * px, row = 16 * px;
  mx_dcache_invalidate(mbs, (u32)m->mbw * m->mbh * mb); /* the DMAC wrote it */
  for (u32 r = 0; r < m->mbh; r++)
    for (u32 c = 0; c < m->mbw; c++) {
      const u8 *s = (const u8 *)mbs + (r * m->mbw + c) * mb;
      u8 *d = (u8 *)out + r * 16 * stride + c * row;
      for (u32 y = 0; y < 16; y++, s += row, d += stride)
        memcpy(d, s, row);
    }
}

/* ---- to GS memory ------------------------------------------------------------ */

u32 mx_mpeg_chain(u64 *tags, const struct mx_mpeg *m, const void *mbs, u32 dbp, u32 dbw, u32 psm,
                  u32 x, u32 y, u32 end_id) {
  u32 mbq = m->flags & MX_IPU_RGB16 ? MX_IPU_MB_RGB16 : MX_IPU_MB_RGB32;
  u64 *c = tags;
  for (u32 i = 0; i < (u32)m->mbw * m->mbh; i++) {
    u32 regs = i ? 2 : 4;
    *c++ = mx_dmatag(MX_TAG_CNT, regs + 2, MX_PADDR_NONE, 0);
    *c++ = 0;
    *c++ = mx_giftag(regs, 0, -1, MX_GIF_FLG_PACKED, 1);
    *c++ = MX_GIF_REG_AD;
    if (!i) {
      *c++ = mx_gs_bitbltbuf(0, 0, 0, dbp, dbw, psm);
      *c++ = MX_GS_REG_BITBLTBUF;
      *c++ = mx_gs_trxreg(16, 16);
      *c++ = MX_GS_REG_TRXREG;
    }
    *c++ = mx_gs_trxpos(0, 0, x + (i % m->mbw) * 16, y + (i / m->mbw) * 16, 0);
    *c++ = MX_GS_REG_TRXPOS;
    *c++ = 0;
    *c++ = MX_GS_REG_TRXDIR;
    *c++ = mx_giftag(mbq, 1, -1, MX_GIF_FLG_IMAGE, 0);
    *c++ = 0;
    *c++ = mx_dmatag(MX_TAG_REF, mbq, mx_paddr_range((const u8 *)mbs + i * mbq * 16, mbq * 16), 0);
    *c++ = 0;
  }
  /* the texture cache must not keep the old picture */
  *c++ = mx_dmatag(end_id, 2, MX_PADDR_NONE, 0);
  *c++ = 0;
  *c++ = mx_giftag(1, 1, -1, MX_GIF_FLG_PACKED, 1);
  *c++ = MX_GIF_REG_AD;
  *c++ = 0;
  *c++ = MX_GS_REG_TEXFLUSH;
  mx_dcache_writeback(tags, (u32)((u8 *)c - (u8 *)tags));
  return (u32)(c - tags) / 2;
}
