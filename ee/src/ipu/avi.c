/* AVI files for <mx/movie.h> (avi.h): RIFF's chunks as the AVI and
   OpenDML specifications have them (a hdrl list with a strl list a
   stream, a movi list with the data, idx1 after it; more RIFF AVIX parts
   after the first in large files). */

#include <mx/mem.h>
#include <mx/sif.h>
#include <mx/string.h>

#include "avi.h"

#define ID(a, b, c, d) ((u32)(a) | (u32)(b) << 8 | (u32)(c) << 16 | (u32)(d) << 24)
#define KEYS_MAX 65536u

static inline u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static inline u32 le16(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8; }

static int read_at(int fd, u32 at, void *buf, u32 n) {
  if (mx_fio_lseek(fd, (int)at, MX_FIO_SEEK_SET) != (int)at)
    return -1;
  return mx_fio_read(fd, buf, n) == (int)n ? 0 : -1;
}

/* The video's compressions the IPU's decoders take: MPEG-4 part 2 (Xvid,
   DivX 4 and later, ffmpeg's), MPEG-1 and MPEG-2 */
static int mpeg_video(u32 c) {
  static const u32 ok[] = {ID('X', 'V', 'I', 'D'), ID('D', 'I', 'V', 'X'), ID('D', 'X', '5', '0'),
                           ID('F', 'M', 'P', '4'), ID('M', 'P', '4', 'V'), ID('M', '4', 'S', '2'),
                           ID('M', 'P', '4', 'S'), ID('3', 'I', 'V', '2'), ID('X', 'V', 'I', 'X'),
                           ID('M', 'P', 'G', '1'), ID('M', 'P', 'G', '2'), ID('M', 'P', '2', 'V'),
                           ID('M', 'P', 'E', 'G')};
  for (u32 s = 0; s < 32; s += 8) /* upper case */
    if ((c >> s & 0xFF) >= 'a' && (c >> s & 0xFF) <= 'z')
      c -= 0x20u << s;
  for (u32 i = 0; i < sizeof ok / sizeof ok[0]; i++)
    if (c == ok[i])
      return 1;
  return 0;
}

/* A strl list: its strh and strf */
static void strl(struct avi *a, const u8 *p, u32 n, u32 stream, u32 *vcomp) {
  const u8 *strh = 0, *strf = 0;
  u32 hn = 0, fn = 0;
  for (u32 at = 0; at + 8 <= n;) {
    u32 id = le32(p + at), sz = le32(p + at + 4);
    if (sz > n - at - 8)
      sz = n - at - 8;
    if (id == ID('s', 't', 'r', 'h'))
      strh = p + at + 8, hn = sz;
    else if (id == ID('s', 't', 'r', 'f'))
      strf = p + at + 8, fn = sz;
    at += 8 + sz + (sz & 1);
  }
  if (!strh || hn < 48 || !strf)
    return;
  u32 type = le32(strh), scale = le32(strh + 20), rate = le32(strh + 24);
  if (type == ID('v', 'i', 'd', 's') && a->vstream == 0xFF && fn >= 40 && scale && rate) {
    a->vstream = (u8)stream;
    a->rate_num = rate, a->rate_den = scale;
    a->frames = le32(strh + 32);
    a->width = le32(strf + 4);
    s32 h = (s32)le32(strf + 8);
    a->height = (u32)(h < 0 ? -h : h);
    *vcomp = le32(strf + 16);
    u32 bi = le32(strf);
    if (bi >= 40 && bi < fn) { /* the codec's own data after BITMAPINFOHEADER */
      a->extra_bytes = fn - bi < AVI_EXTRA ? fn - bi : AVI_EXTRA;
      memcpy(a->extra, strf + bi, a->extra_bytes);
    }
  } else if (type == ID('a', 'u', 'd', 's') && a->astream == 0xFF && fn >= 16 && scale && rate) {
    a->astream = (u8)stream;
    a->a_scale = scale, a->a_srate = rate, a->a_size = le32(strh + 44);
    a->a_format = (u16)le16(strf);
    if (a->a_format == 0xFFFE && fn >= 40) /* WAVE_FORMAT_EXTENSIBLE: the tag begins its SubFormat */
      a->a_format = (u16)le16(strf + 24);
    a->a_channels = (u16)le16(strf + 2);
    a->a_rate = le32(strf + 4);
    a->a_align = (u16)le16(strf + 12);
    a->a_bits = (u16)le16(strf + 14);
  }
}

int avi_open(struct avi *a, int fd, u32 size, u8 *buf, u32 bytes) {
  memset(a, 0, sizeof *a);
  a->vstream = a->astream = 0xFF;
  u8 h[12];
  if (read_at(fd, 0, h, 12) || le32(h) != ID('R', 'I', 'F', 'F') || le32(h + 8) != ID('A', 'V', 'I', ' '))
    return -1;
  u32 vcomp = 0;
  for (u32 off = 12; off + 12 <= size;) {
    if (read_at(fd, off, h, 12))
      return -1;
    u32 id = le32(h), sz = le32(h + 4), type = le32(h + 8);
    if (id == ID('L', 'I', 'S', 'T') && type == ID('h', 'd', 'r', 'l')) {
      u32 n = sz - 4 < bytes ? sz - 4 : bytes;
      if (sz < 4 || read_at(fd, off + 12, buf, n))
        return -1;
      for (u32 at = 0, stream = 0; at + 12 <= n;) {
        u32 cid = le32(buf + at), csz = le32(buf + at + 4);
        if (csz > n - at - 8)
          csz = n - at - 8;
        if (cid == ID('L', 'I', 'S', 'T') && le32(buf + at + 8) == ID('s', 't', 'r', 'l'))
          strl(a, buf + at + 12, csz - 4, stream++, &vcomp);
        at += 8 + csz + (csz & 1);
      }
    } else if (id == ID('L', 'I', 'S', 'T') && type == ID('m', 'o', 'v', 'i')) {
      a->movi = off + 12;
      u32 end = off + 8 + sz + (sz & 1);
      if (end + 8 <= size && !read_at(fd, end, h, 8) && le32(h) == ID('i', 'd', 'x', '1'))
        a->idx1 = end + 8, a->idx1_bytes = le32(h + 4);
      break;
    }
    off += 8 + sz + (sz & 1);
  }
  return a->movi && a->vstream != 0xFF && mpeg_video(vcomp) ? 0 : -1;
}

const u8 *avi_take(struct avi *a, const u8 **c, u32 *n, u32 *kind, u32 *len) {
  while (*n) {
    if (a->left) {
      u32 k = a->left < *n ? a->left : *n;
      const u8 *p = *c;
      *c += k, *n -= k, a->left -= k;
      if (a->kind == AVI_SKIP)
        continue;
      *kind = a->kind, *len = k;
      return p;
    }
    if (a->pad) { /* chunks begin on even offsets */
      a->pad = 0;
      (*c)++, (*n)--;
      continue;
    }
    u32 k = 8u - a->hn < *n ? 8u - a->hn : *n;
    memcpy(a->hdr + a->hn, *c, k);
    a->hn += (u8)k, *c += k, *n -= k;
    if (a->hn < 8)
      return 0;
    a->hn = 0;
    u32 id = le32(a->hdr), size = le32(a->hdr + 4);
    a->kind = AVI_SKIP;
    if (id == ID('L', 'I', 'S', 'T') || id == ID('R', 'I', 'F', 'F')) {
      a->left = 4; /* its type; its chunks follow (movi, rec, AVIX's) */
      continue;
    }
    const u8 *d = a->hdr;
    if (d[0] >= '0' && d[0] <= '9' && d[1] >= '0' && d[1] <= '9') {
      u32 s = (u32)(d[0] - '0') * 10 + (u32)(d[1] - '0');
      if (s == a->vstream && d[2] == 'd' && (d[3] == 'c' || d[3] == 'b'))
        a->kind = AVI_VIDEO;
      else if (s == a->astream && d[2] == 'w' && d[3] == 'b')
        a->kind = AVI_AUDIO;
    }
    a->left = size;
    a->pad = size & 1;
  }
  return 0;
}

/* The index once: the video's key frames, with where the sound is then */
static int keys(struct avi *a, int fd, u8 *buf, u32 bytes) {
  a->keys_done = 1;
  if (!a->idx1)
    return -1;
  u32 cap = 1024, frame = 0, ab = 0, ac = 0, base = 0, step = 1, nk = 0;
  a->keys = mx_heap_alloc(mx_heap_paged, cap * sizeof *a->keys, 16);
  if (!a->keys)
    return -1;
  bytes &= ~15u;
  for (u32 at = 0, first = 1; at + 16 <= a->idx1_bytes;) {
    u32 n = a->idx1_bytes - at < bytes ? (a->idx1_bytes - at) & ~15u : bytes;
    if (read_at(fd, a->idx1 + at, buf, n))
      break;
    for (u32 i = 0; i < n; i += 16) {
      const u8 *e = buf + i;
      u32 off = le32(e + 8), sz = le32(e + 12);
      if (first) { /* the offsets are from the movi list's type (as a rule), or from the file's start */
        base = off < a->movi ? a->movi - 4 : 0;
        first = 0;
      }
      if (e[0] < '0' || e[0] > '9' || e[1] < '0' || e[1] > '9')
        continue;
      u32 s = (u32)(e[0] - '0') * 10 + (u32)(e[1] - '0');
      if (s == a->vstream && e[2] == 'd') {
        if (le32(e + 4) & 0x10 && nk++ % step == 0) { /* AVIIF_KEYFRAME */
          if (a->nkeys == cap) {
            if (cap < KEYS_MAX) {
              struct avi_key *k = mx_heap_alloc(mx_heap_paged, 2 * cap * sizeof *k, 16);
              if (!k)
                return -1;
              memcpy(k, a->keys, cap * sizeof *k);
              mx_heap_free(mx_heap_paged, a->keys);
              a->keys = k, cap *= 2;
            } else { /* every second one kept */
              for (u32 j = 0; j < cap / 2; j++)
                a->keys[j] = a->keys[2 * j];
              a->nkeys = cap / 2, step *= 2;
            }
          }
          a->keys[a->nkeys++] = (struct avi_key){frame, base + off, ab, ac};
        }
        frame++;
      } else if (s == a->astream && e[2] == 'w') {
        ab += sz, ac++;
      }
    }
    at += n;
  }
  return a->nkeys ? 0 : -1;
}

int avi_key(struct avi *a, int fd, u8 *buf, u32 bytes, u32 frame, struct avi_key *k) {
  if (!a->keys_done)
    keys(a, fd, buf, bytes);
  if (!a->nkeys)
    return -1;
  u32 lo = 0, hi = a->nkeys - 1;
  while (lo < hi) {
    u32 mid = (lo + hi + 1) / 2;
    if (a->keys[mid].frame <= frame)
      lo = mid;
    else
      hi = mid - 1;
  }
  *k = a->keys[lo];
  return 0;
}

u32 avi_audio_pts(const struct avi *a, const struct avi_key *k) {
  u64 units = a->a_size ? k->a_bytes / a->a_size : k->a_chunks;
  return a->a_srate ? (u32)(units * a->a_scale * 90000 / a->a_srate) : 0;
}

void avi_free(struct avi *a) {
  if (a->keys)
    mx_heap_free(mx_heap_paged, a->keys);
  a->keys = 0;
  a->nkeys = 0;
}
