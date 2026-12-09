/* The MPEG transport stream's packets (<mx/mpegts.h>). */

#include <mx/mpegts.h>

#define TS 188u
#define NONE 0x1FFFu

void mx_ts_init(struct mx_ts *t) { *t = (struct mx_ts){.pmt_pid = 0, .video_pid = NONE, .audio_pid = NONE}; }

int mx_ts_is(const u8 *buf, u32 size) {
  if (size < 1 || buf[0] != 0x47)
    return 0;
  return size < TS + 1 || buf[TS] == 0x47;
}

static u32 pts_of(const u8 *b) {
  return (u32)(b[0] >> 1 & 7) << 30 | (u32)b[1] << 22 | (u32)(b[2] >> 1) << 15 | (u32)b[3] << 7 |
         (u32)b[4] >> 1;
}

/* A section (PAT or PMT) that starts in this payload: its table, from the
   table id; 0 if it is not all here (they fit one packet in practice) */
static const u8 *section(const u8 *d, u32 n, u32 *len) {
  if (n < 1 || d[0] + 1u + 3u > n)
    return 0;
  const u8 *s = d + 1 + d[0]; /* past the pointer field */
  u32 left = n - 1 - d[0];
  u32 l = ((u32)s[1] & 15) << 8 | s[2];
  if (l + 3 > left || l < 9)
    return 0;
  *len = l + 3;
  return s;
}

static void pat(struct mx_ts *t, const u8 *d, u32 n) {
  u32 len;
  const u8 *s = section(d, n, &len);
  if (!s || s[0] != 0)
    return;
  /* after the 8-byte header, 4 bytes a program, then the CRC */
  for (u32 i = 8; i + 4 <= len - 4; i += 4) {
    u32 prog = (u32)s[i] << 8 | s[i + 1], pid = ((u32)s[i + 2] & 0x1F) << 8 | s[i + 3];
    if (prog) { /* 0: the network's PID */
      t->pmt_pid = (u16)pid;
      return;
    }
  }
}

static void pmt(struct mx_ts *t, const u8 *d, u32 n) {
  u32 len;
  const u8 *s = section(d, n, &len);
  if (!s || s[0] != 2 || len < 16)
    return;
  u32 info = ((u32)s[10] & 15) << 8 | s[11];
  for (u32 i = 12 + info; i + 5 <= len - 4;) {
    u32 type = s[i], pid = ((u32)s[i + 1] & 0x1F) << 8 | s[i + 2];
    u32 es_info = ((u32)s[i + 3] & 15) << 8 | s[i + 4];
    int ac3 = type == 0x81;
    if (type == 0x06) /* private data: AC-3 by its descriptor */
      for (u32 k = i + 5; k + 2 <= i + 5 + es_info && k + 2 <= len; k += 2u + s[k + 1])
        if (s[k] == 0x6A || s[k] == 0x81)
          ac3 = 1;
    if ((type == 0x01 || type == 0x02) && t->video_pid == NONE)
      t->video_pid = (u16)pid;
    else if ((type == 0x03 || type == 0x04 || ac3) && t->audio_pid == NONE) {
      t->audio_pid = (u16)pid;
      t->audio_kind = ac3 ? MX_PS_AC3 : MX_PS_MPA;
    }
    i += 5 + es_info;
  }
}

int mx_ts_next(struct mx_ts *t, const u8 *buf, u32 size, u32 *pos, struct mx_ps_packet *p) {
  u32 at = *pos;
  for (;;) {
    while (at < size && buf[at] != 0x47)
      at++;
    if (at + TS > size) {
      *pos = at;
      return MX_PS_MORE;
    }
    const u8 *k = buf + at;
    at += TS;
    if (at < size && buf[at] != 0x47) {
      at -= TS - 1; /* not a packet's start: look on from the next byte */
      continue;
    }
    if (k[1] & 0x80)
      continue; /* damaged */
    u32 pid = ((u32)k[1] & 0x1F) << 8 | k[2], start = k[1] & 0x40, afc = k[3] >> 4 & 3;
    if (!(afc & 1))
      continue; /* no payload */
    u32 d = 4;
    if (afc & 2)
      d += 1u + k[4];
    if (d >= TS)
      continue;
    const u8 *pl = k + d;
    u32 n = TS - d;
    if (pid == 0) {
      if (start)
        pat(t, pl, n);
      continue;
    }
    if (t->pmt_pid && pid == t->pmt_pid) {
      if (start)
        pmt(t, pl, n);
      continue;
    }
    int kind = pid == t->video_pid ? MX_PS_VIDEO : pid == t->audio_pid ? t->audio_kind : 0;
    if (!kind)
      continue;
    *p = (struct mx_ps_packet){.stream = 0};
    if (start) {
      /* a PES packet's start: its header (MPEG-2's), the PTS if flagged */
      if (n < 9 || pl[0] || pl[1] || pl[2] != 1)
        continue;
      if ((pl[7] & 0x80) && pl[8] >= 5 && n >= 14) {
        p->has_pts = 1;
        p->pts = pts_of(pl + 9);
      }
      u32 h = 9u + pl[8];
      if (h > n)
        continue;
      pl += h, n -= h;
    }
    if (!n)
      continue;
    p->data = pl;
    p->bytes = n;
    *pos = at;
    return kind;
  }
}
