/* A movie from a file (<mx/movie.h>): a thread reads it, the caller's
   thread takes the program stream apart and decodes on the IPU, and a sound
   thread below the caller decodes the sound and feeds it to mxsnd: it runs
   while the caller sleeps, which it does while the IPU decodes a picture
   (MPEG audio of 1920 x 540 fields at 60 a second took 4 ms of a field's
   16.7 in the caller's thread). */

#include <mx/cpu.h>
#include <mx/mbshow.h>
#include <mx/mem.h>
#include <mx/mx.h>
#include <mx/movie.h>
#include <mx/mp2.h>
#include <mx/ac3.h>
#include <mx/mp3.h>
#include <mx/mpegps.h>
#include <mx/mpegts.h>
#include <mx/sif.h>
#include <mx/snd.h>
#include <mx/string.h>
#include <mx/vm.h>
#include <mx/thread.h>

#include "avi.h"

#define READ (64u << 10)       /* a read of the file */
#define CHUNKS 4               /* reads the thread may be ahead */
#define RAW_MAX (READ + 8192)  /* a read and the packet cut off by the one before */
#define PCM_FRAMES 144000u     /* 3 s of sound waiting */
#define MPA_MAX 8192u          /* coded sound not decoded yet: a frame is 3840 bytes at most (AC-3) */
#define ABUF (128u << 10)      /* the sound's bytes from the file, for the sound thread */
#define SND_SLEEP_US 4000u     /* the sound thread's turn */
#define HZ 294912000ull        /* the EE's clock, mx_count */
#define MOVIE_CHAINS 4
#define MOVIE_Q 32 /* pictures decoded ahead: no more than the frames anyway */
#define MOVIE_KEEP (4u << 20) /* VM left free by the frames more */

struct mx_movie {
  struct mx_movie_info info;
  struct mx_mpeg mpeg;
  int fd;
  /* a stream from the caller (mx_movie_open_read), in place of the file:
     read in turn, no seek; pre: its first bytes, read before the reader */
  int (*in_read)(void *ctx, void *buf, u32 n);
  void *in_ctx;
  u8 pre[4];
  u8 pre_n;
  u8 is_ps, is_ts, is_avi, at_end, at_picture, stop;
  struct mx_ts ts;   /* a transport stream's PIDs */
  struct avi avi; /* an AVI: its headers, the chunk being read, its key frames */

  /* the video stream, read by the EE (headers) and the DMAC */
  u8 *es;
  u32 es_max, ahead, have, pos;
  u8 *pix;    /* the picture as RGB; P and B pictures: made when asked for */
  u8 pix_old; /* P and B pictures: pix is not the picture given out last */
  u8 nchains;
  u64 *chains[MOVIE_CHAINS]; /* P and B pictures: mx_mbshow_chain's, for mx_mbshow_source */
  u8 *frames; /* a stream with P and B pictures: mx_mpeg_refs' memory */
  u8 nframes;
  /* pictures given out by the decoder and not yet by the movie, held
     (mx_mpeg_hold): decoded ahead; I pictures only: the one in pix */
  u8 qn;
  const void *q[MOVIE_Q];
  const void *cur; /* P and B pictures: the one given out last (held), which the chains show */
  u64 pic_cycles;  /* the picture being decoded, so far */
  u8 flushed;
  u8 loop, paused, over;
  u32 played; /* pictures given out since the start or the last rewind */
  u32 decoded;
  u64 dec_cycles;

  /* the reading thread: chunk[] filled in turn while one is free */
  u8 *chunk[CHUNKS];
  int chunk_len[CHUNKS];
  u32 next;
  int sem_ready, sem_free, thread;
  void *stack;
  u8 *raw; /* a program stream's bytes not yet taken apart */
  u32 raw_have;

  /* the sound's bytes as the file has them (LPCM or MPEG audio), from the
     caller's thread to the sound thread: a ring, written at a_wr by the
     caller alone and read at a_rd by the sound thread alone */
  u8 *abuf;
  volatile u32 a_wr, a_rd;
  u8 lpcm_seen;
  int snd_thread;
  void *snd_stack;
  volatile u8 snd_stop, start_req;
  u32 synced; /* shown at the last sync */
  u8 was_dry; /* mxsnd's stream was empty at the last turn */

  /* the sound thread's: samples waiting (48 kHz, 16 bits, stereo), fed to
     mxsnd's stream through a linear interpolation whose step follows the
     picture */
  s16 *pcm;
  u32 pcm_rd, pcm_wr; /* frames */
  u32 rate;           /* its samples a second (0: no sound met yet) */
  struct mx_mp2 mp2;  /* MPEG audio: the decoders, and the stream's bytes before them */
  struct mx_mp3 mp3d;
  struct mx_ac3 ac3d;
  u8 mp3;             /* bytes that are no frame go to layer III's decoder (an AVI's MP3) */
  u8 ac3;             /* the coded sound is AC-3 */
  u8 pcm_le, pcm_mono; /* an AVI's PCM: the low byte first, one channel */
  u32 lpcm_rate;
  u8 mpa[MPA_MAX];
  u32 mpa_have;
  u8 mpa_seen;        /* the file's sound is coded: MPEG audio or AC-3 (else LPCM) */
  u8 want_sound, started;
  u32 step, phase;   /* 16.16 source frames an output frame */
  u32 src;           /* source frames gone into the stream */
  u32 silence;       /* frames of silence to play first */
  u32 skip;          /* frames still to drop as they are decoded: the sound behind
                        by more than it had (it ran dry while the picture went on) */
  u32 offset;        /* the sound's first frame belongs this many frames after picture 0 */
  u32 v_pts, a_pts;
  u8 v_pts_set, a_pts_set;
  u32 pts0;          /* the first picture's time stamp */
  u32 size;          /* the file's bytes */
  u32 t0_ms;         /* the time of the first picture given out since the start or the last seek */
  u8 seeking;        /* reading on to the first sequence header */
  u8 seek_pts_ok;
  u32 seek_pts;
  volatile u32 shown; /* pictures shown */

  /* mx_movie_update's clock */
  u8 running;
  u32 last;   /* mx_count at the last call */
  u64 cycles; /* since the first */
};

static struct mx_movie *ipu_user; /* whose tables the IPU holds */

/* the video's end: sequence_end_code; MPEG-4's visual_object_sequence_end_code */
#define END_CODE(m) ((m)->mpeg.m4 ? 0xB1 : 0xB7)

/* ---- sound ------------------------------------------------------------------ */

/* Room for n more frames of samples waiting: where to write them, 0 if
   there is none (the pictures stand still and the sound piles up). */
static s16 *pcm_room(struct mx_movie *m, u32 n) {
  if (m->pcm_wr + n > PCM_FRAMES) {
    memmove(m->pcm, m->pcm + m->pcm_rd * 2, (m->pcm_wr - m->pcm_rd) * 4);
    m->pcm_wr -= m->pcm_rd;
    m->pcm_rd = 0;
  }
  return m->pcm_wr + n > PCM_FRAMES ? 0 : m->pcm + m->pcm_wr * 2;
}

/* The caller's thread: the sound's bytes into the ring (lost if it is full:
   the pictures stand still and the sound piles up) */
static void put_sound(struct mx_movie *m, const u8 *data, u32 bytes) {
  if (!m->want_sound)
    return;
  u32 room = ABUF - (m->a_wr - m->a_rd), n = bytes < room ? bytes : room;
  u32 at = m->a_wr & (ABUF - 1), k = ABUF - at < n ? ABUF - at : n;
  memcpy(m->abuf + at, data, k);
  memcpy(m->abuf, data + k, n - k);
  mx_barrier(); /* the bytes before the index that shows them */
  m->a_wr += n;
}

/* The sound thread: up to max bytes out of the ring */
static u32 take_sound(struct mx_movie *m, u8 *out, u32 max) {
  u32 have = m->a_wr - m->a_rd, n = have < max ? have : max;
  mx_barrier();
  u32 at = m->a_rd & (ABUF - 1), k = ABUF - at < n ? ABUF - at : n;
  memcpy(out, m->abuf + at, k);
  memcpy(out + k, m->abuf, n - k);
  mx_barrier();
  m->a_rd += n;
  return n;
}

/* What a jump could not drop at once, dropped as it is decoded */
static void drop_skipped(struct mx_movie *m) {
  u32 have = m->pcm_wr - m->pcm_rd, k = m->skip < have ? m->skip : have;
  m->pcm_rd += k;
  m->src += k;
  m->skip -= k;
}

/* LPCM: 16 bits, the high byte first (a program stream's, 48 kHz stereo)
   or the low (an AVI's, mono too); whole frames */
static void get_lpcm(struct mx_movie *m) {
  u32 fb = m->pcm_mono ? 2 : 4, lo = m->pcm_le;
  for (;;) {
    u32 have = m->a_wr - m->a_rd, n = (have < MPA_MAX ? have : MPA_MAX) / fb;
    s16 *d = n ? pcm_room(m, n) : 0;
    if (!d)
      return;
    const u8 *p = m->mpa;
    take_sound(m, m->mpa, n * fb);
    for (u32 i = 0; i < n; i++)
      for (u32 c = 0; c < 2; c++) {
        const u8 *b = p + i * fb + (fb == 4 ? c * 2 : 0);
        d[i * 2 + c] = (s16)(b[lo ^ 1] << 8 | b[lo]);
      }
    m->pcm_wr += n;
    m->rate = m->lpcm_rate;
    drop_skipped(m);
  }
}

static void pump(struct mx_movie *m);
static int start_sound(struct mx_movie *m);

/* Coded sound: AC-3, or MPEG audio of layer II or III by each frame's
   header. Whole frames decoded while there is room for them. */
static void get_mpa(struct mx_movie *m) {
  for (;;) {
    m->mpa_have += take_sound(m, m->mpa + m->mpa_have, MPA_MAX - m->mpa_have);
    u32 at = 0;
    s16 *d;
    for (;;) {
      d = pcm_room(m, m->ac3 ? MX_AC3_SAMPLES : MX_MP2_SAMPLES);
      u32 got = 0, rate = 0, left = m->mpa_have - at, used = 0;
      u32 layer = left >= 4 && !m->ac3 ? mx_mpa_layer(m->mpa + at) : 0;
      if (d && m->ac3)
        used = mx_ac3_decode(&m->ac3d, m->mpa + at, left, d, &got, &rate);
      else if (d && (layer ? layer == 3 : m->mp3))
        used = mx_mp3_decode(&m->mp3d, m->mpa + at, left, d, &got, &rate);
      else if (d)
        used = mx_mp2_decode(&m->mp2, m->mpa + at, left, d, &got, &rate);
      if (!used)
        break;
      at += used;
      if (got && (!m->rate || rate == m->rate)) {
        m->pcm_wr += got;
        m->rate = rate;
        drop_skipped(m);
      }
      /* a frame is 3.4 ms at most: mxsnd holds a tenth of a second. The sound starts
         as soon as it is asked for, not after all that waits is decoded
         (3 s of it took the first second of an AVI's sound away) */
      if (!m->started && m->start_req && m->rate)
        start_sound(m);
      pump(m);
    }
    if (!at && d && m->mpa_have == MPA_MAX)
      at = MPA_MAX; /* no frame in all of it: lost (not when the samples had no room) */
    memmove(m->mpa, m->mpa + at, m->mpa_have - at);
    m->mpa_have -= at;
    if (!at || m->a_wr == m->a_rd)
      return;
  }
}

/* After a seek: the first sequence header in the video that came (a picture
   can be decoded from there). Else pos goes with the end, so the buffer
   keeps only the last bytes. */
static void seek_scan(struct mx_movie *m, u32 from, const struct mx_ps_packet *p) {
  if (p->has_pts)
    m->seek_pts = p->pts, m->seek_pts_ok = 1;
  for (u32 i = from >= 3 ? from - 3 : 0; i + 4 <= m->have; i++)
    if (!m->es[i] && !m->es[i + 1] && m->es[i + 2] == 1 && m->es[i + 3] == 0xB3) {
      m->pos = i;
      m->seeking = 0;
      m->v_pts = m->seek_pts;
      m->v_pts_set = m->seek_pts_ok;
      return;
    }
  m->pos = m->have >= 3 ? m->have - 3 : 0;
}

static void pump(struct mx_movie *m) {
  s16 out[256 * 2];
  if (!m->started || !m->rate)
    return;
  m->info.sound_left_ms = (m->pcm_wr - m->pcm_rd + mx_snd_stream_queued() / 4) * 1000 / m->rate;
  u32 room = mx_snd_stream_room() / 4;
  u8 dry = room && m->src && mx_snd_stream_queued() == 0;
  if (dry && !m->was_dry) /* once a time it runs empty */
    m->info.sound_dry++;
  m->was_dry = dry;
  while (room) {
    u32 n = 0, max = room < 256 ? room : 256;
    for (; n < max && m->silence; n++, m->silence--)
      out[n * 2] = out[n * 2 + 1] = 0;
    for (; n < max; n++) {
      u32 i = m->pcm_rd + (m->phase >> 16);
      s32 f = (s32)(m->phase & 0xFFFF);
      if (i + 1 >= m->pcm_wr)
        break;
      const s16 *s = m->pcm + i * 2;
      out[n * 2] = (s16)(s[0] + (((s[2] - s[0]) * f) >> 16));
      out[n * 2 + 1] = (s16)(s[1] + (((s[3] - s[1]) * f) >> 16));
      m->phase += m->step;
    }
    m->pcm_rd += m->phase >> 16;
    m->src += m->phase >> 16;
    m->phase &= 0xFFFF;
    if (!n)
      break;
    for (u32 done = 0; done < n * 4;) {
      u32 k = mx_snd_stream_queue((const u8 *)out + done, n * 4 - done);
      if (!k)
        break;
      done += k;
    }
    room -= n;
  }
}

/* The sound's step from how far it is behind the picture: 20 ms behind make
   it a thousandth faster, 3 at most. Far off (the stream's start, a stall):
   a jump, over samples or with silence. */
static void sync(struct mx_movie *m) {
  if (!m->started || !m->info.rate_num || m->silence || m->skip)
    return;
  s32 seen = (s32)((u64)m->shown * m->rate * m->info.rate_den / m->info.rate_num) - (s32)m->offset;
  s32 far = (s32)m->rate * 60 / 1000; /* 60 ms */
  s32 heard = (s32)m->src - (s32)(mx_snd_stream_queued() / 4);
  s32 behind = seen - heard;
  m->info.sound_behind_ms = behind * 1000 / (s32)m->rate;
  if (behind > far) {
    /* what is decoded now, the rest as it comes (after the sound ran dry,
       more than that: else it stays behind for good) */
    m->skip = (u32)behind;
    drop_skipped(m);
    m->info.sound_jumps++;
    return;
  }
  if (behind < -far) {
    m->silence += (u32)-behind; /* the picture catches up while it plays */
    m->info.sound_jumps++;
    return;
  }
  s32 d = behind * 65536 / ((s32)m->rate * 20);
  d = d > 196 ? 196 : d < -196 ? -196 : d;
  m->step = (u32)(65536 + d);
}

/* ---- the file ---------------------------------------------------------------- */

/* The source's next bytes: the file's, or the caller's stream's (what it
   has, at least one byte; 0 at its end, negative on an error) */
static int source_read(struct mx_movie *m, u8 *buf, u32 n) {
  if (!m->in_read)
    return mx_fio_read(m->fd, buf, n);
  if (m->pre_n) {
    u32 k = m->pre_n;
    memcpy(buf, m->pre, k);
    m->pre_n = 0;
    return (int)k;
  }
  return m->in_read(m->in_ctx, buf, n);
}

static void reader(void *arg) {
  struct mx_movie *m = arg;
  for (u32 w = 0;; w = (w + 1) % CHUNKS) {
    mx_sema_wait(m->sem_free);
    if (m->stop)
      return;
    int n = source_read(m, m->chunk[w], READ);
    /* a stream gives what has come (a few KiB from the network): a chunk is
       filled further, else the chunks are too small to keep up (each costs
       the decoding thread a turn), at 10 Mbit/s the sound ran dry */
    while (m->in_read && n > 0 && (u32)n < READ / 2 && !m->stop) {
      int k = source_read(m, m->chunk[w] + n, READ - (u32)n);
      if (k <= 0)
        break;
      n += k;
    }
    m->info.read_bytes += n > 0 ? (u32)n : 0;
    m->chunk_len[w] = n;
    mx_sema_signal(m->sem_ready);
    if (n <= 0)
      return;
  }
}

/* The sound's ring has room for a read's sound */
static inline int ring_room(const struct mx_movie *m) { return ABUF - (m->a_wr - m->a_rd) >= READ; }

/* The reader's next piece into es (and pcm). wait: sleep until it has one;
   else only if it has. Returns 0 without one: none ready, no room in es, or
   the file's end was reached before. */
static int fill(struct mx_movie *m, int wait) {
  if (m->at_end)
    return 0;
  /* the sound's ring full: the sound thread empties it first (it runs while
     this one sleeps), when it has room to decode into (else the sound piles
     up and is lost: the pictures stand still) */
  while (m->want_sound && m->snd_thread >= 0 && !ring_room(m) && m->pcm_wr - m->pcm_rd + 2 * MX_MP3_SAMPLES < PCM_FRAMES)
    mx_sleep_us(SND_SLEEP_US);
  if (m->have + READ > m->es_max) {
    /* what lies before pos goes: the rest moves down by whole quadwords, so
       pos keeps its place in one */
    u32 base = m->pos & ~15u;
    if (!base)
      return 0;
    memmove(m->es, m->es + base, m->have - base);
    m->have -= base;
    m->pos -= base;
    mx_dcache_writeback(m->es, m->have);
    if (m->have + READ > m->es_max)
      return 0; /* a picture larger than the buffer */
  }
  if (wait)
    mx_sema_wait(m->sem_ready);
  else if (!mx_sema_try(m->sem_ready))
    return 0;
  u32 from = m->have;
  const u8 *c = m->chunk[m->next];
  int n = m->chunk_len[m->next];
  if (n > 0 && m->is_avi) {
    /* the video's chunks follow each other in es, the sound's go to the sound thread */
    u32 left = (u32)n, kind, len;
    const u8 *d;
    while ((d = avi_take(&m->avi, &c, &left, &kind, &len)))
      if (kind == AVI_VIDEO && m->have + len <= m->es_max) {
        memcpy(m->es + m->have, d, len);
        m->have += len;
      } else if (kind == AVI_AUDIO) {
        put_sound(m, d, len);
      }
  } else if (n > 0 && !m->is_ps && !m->is_ts) {
    memcpy(m->es + m->have, c, (u32)n);
    m->have += (u32)n;
  } else if (n > 0) {
    struct mx_ps_packet p;
    u32 at = 0;
    int r;
    memcpy(m->raw + m->raw_have, c, (u32)n);
    m->raw_have += (u32)n;
    while ((r = m->is_ts ? mx_ts_next(&m->ts, m->raw, m->raw_have, &at, &p)
                         : mx_ps_next(m->raw, m->raw_have, &at, &p)) != MX_PS_MORE &&
           r != MX_PS_END) {
      if (r == MX_PS_VIDEO && p.stream == 0 && m->have + p.bytes <= m->es_max) {
        if (p.has_pts && !m->v_pts_set)
          m->v_pts = p.pts, m->v_pts_set = 1;
        u32 at = m->have;
        memcpy(m->es + m->have, p.data, p.bytes);
        m->have += p.bytes;
        if (m->seeking)
          seek_scan(m, at, &p);
      } else if (r == MX_PS_LPCM && p.stream == 0 && p.bits == 16 && p.channels == 2 &&
                 p.rate == 48000 && !m->mpa_seen) {
        if (p.has_pts && !m->a_pts_set)
          m->a_pts = p.pts, m->a_pts_set = 1;
        m->lpcm_seen = 1;
        put_sound(m, p.data, p.bytes & ~3u);
      } else if ((r == MX_PS_MPA || r == MX_PS_AC3) && p.stream == 0 && !m->lpcm_seen &&
                 (!m->mpa_seen || m->ac3 == (r == MX_PS_AC3))) {
        /* the first kind met: a DVD's AC-3 (its first stream), or MPEG audio */
        if (p.has_pts && !m->a_pts_set)
          m->a_pts = p.pts, m->a_pts_set = 1;
        m->mpa_seen = 1;
        m->ac3 = r == MX_PS_AC3;
        put_sound(m, p.data, p.bytes);
      }
    }
    memmove(m->raw, m->raw + at, m->raw_have - at);
    m->raw_have -= at;
  } else {
    /* the end: an end code and what the decoder wants after it; if the file
       was cut off, its last picture is lost */
    memset(m->es + m->have, 0, 64);
    m->es[m->have + 2] = 1;
    m->es[m->have + 3] = END_CODE(m);
    m->have += 4 + MX_MPEG_AHEAD;
    m->at_end = 1;
  }
  mx_dcache_writeback(m->es + (from & ~63u), m->have + 64 - (from & ~63u));
  m->next = (m->next + 1) % CHUNKS;
  if (n > 0)
    mx_sema_signal(m->sem_free);
  return 1;
}

/* Read on while the decoder has little before it, or the sound that goes
   with the pictures to come is not here yet (mxsnd's stream holds a tenth
   of a second: the samples must be on the EE well before they are heard).
   For the sound only while 8 reads' room stays free: with the buffer full,
   every read moves all that is not decoded yet down (1.4 MB a read of a
   1080i film took 2 ms of every 16.7 ms field). A stream's to 2: a
   server's transcode (Jellyfin's ffmpeg, MPEG-2 at 10 Mbit/s) has its
   sound up to 900 KiB after the video, and with 8 the sound ran dry
   while the video's buffer stood full. Not while the sound's ring
   is full: the sound thread runs below this one, and a burst of reads
   (the first: 200 KiB of a PCM AVI's) overflowed it. */
static void ahead(struct mx_movie *m) {
  m->info.video_left = m->have - m->pos;
  m->info.sound_coded = m->a_wr - m->a_rd;
  while (((m->have - m->pos < m->ahead && (!m->want_sound || ring_room(m))) ||
          (m->started && m->pcm_wr - m->pcm_rd < m->rate / 4 && m->a_wr - m->a_rd < ABUF / 2 &&
           m->have - m->pos + (m->in_read ? 2 : 8) * READ <= m->es_max)) &&
         fill(m, 0))
    ;
}

/* ---- the sound thread ---------------------------------------------------------- */

/* The sound starts with the first picture shown: by their time stamps, the
   one that starts later waits (silence), or the sound's start is dropped
   (once that much of it is decoded). Returns 0 while that is not so. */
static int start_sound(struct mx_movie *m) {
  s32 off = m->a_pts_set && m->v_pts_set ? (s32)(m->a_pts - m->v_pts) * ((s32)m->rate / 100) / 900 : 0;
  if (off > 0 && off < (s32)m->rate)
    m->silence = m->offset = (u32)off;
  else if (off < 0 && (u32)-off < m->pcm_wr - m->pcm_rd)
    m->pcm_rd += (u32)-off;
  else if (off < 0 && (u32)-off < m->rate && m->a_wr != m->a_rd)
    return 0;
  m->synced = 0;
  m->started = 1;
  return 1;
}

/* The sound thread's turn (and the open's, before there is one): the
   file's sound decoded, its start, the stream fed and kept in step */
static void sound_work(struct mx_movie *m) {
  if (m->mpa_seen)
    get_mpa(m);
  else if (m->lpcm_seen)
    get_lpcm(m);
  if (!m->started && (!m->start_req || !m->rate || !start_sound(m)))
    return;
  pump(m);
  u32 shown = m->shown;
  if (shown - m->synced >= 12) {
    m->synced = shown;
    sync(m);
  }
}

static void sound_thread(void *arg) {
  struct mx_movie *m = arg;
  while (!m->snd_stop) {
    sound_work(m);
    mx_sleep_us(SND_SLEEP_US);
  }
}

/* Below the caller: it runs while the caller sleeps (the IPU at work, a
   vblank waited for), and the caller is not held up by it */
static int sound_start(struct mx_movie *m) {
  if (!m->info.sound || m->snd_thread >= 0)
    return 0;
  int prio = mx_thread_prio(mx_thread_self()) + 1;
  m->snd_stop = 0;
  m->snd_thread = mx_thread_start(sound_thread, m, m->snd_stack, 16384, prio > 127 ? 127 : prio);
  return m->snd_thread < 0 ? -1 : 0;
}

static void sound_stop(struct mx_movie *m) {
  if (m->snd_thread < 0)
    return;
  m->snd_stop = 1;
  mx_thread_join(m->snd_thread);
  m->snd_thread = -1;
}

static void reader_stop(struct mx_movie *m);
static int reader_start(struct mx_movie *m);

/* ---- the calls ---------------------------------------------------------------- */

void mx_movie_close(struct mx_movie *m) {
  if (!m)
    return;
  sound_stop(m);
  reader_stop(m);
  if (m->started)
    mx_snd_stream_stop();
  if (m->fd >= 0)
    mx_fio_close(m->fd);
  if (m->sem_ready >= 0)
    mx_sema_delete(m->sem_ready);
  if (m->sem_free >= 0)
    mx_sema_delete(m->sem_free);
  if (ipu_user == m)
    ipu_user = 0;
  mx_mpeg_free(&m->mpeg);
  avi_free(&m->avi);
  void *pinned[] = {m->es, m->pix, m->stack, m->frames, m->snd_stack};
  void *paged[] = {m->raw, m->pcm, m->chunk[0], m->abuf, m};
  for (u32 i = 0; i < 5; i++)
    if (pinned[i])
      mx_dma_free(pinned[i]);
  for (u32 i = 0; i < 5; i++)
    if (paged[i])
      mx_heap_free(mx_heap_paged, paged[i]);
}

/* The shape on the screen from aspect_ratio_information. MPEG-2: the
   display's; MPEG-1: a pixel's height / width (ISO 11172-2 2.4.3.2, times
   10000), so the shape is width : height times its inverse. */
static void shape(struct mx_movie *m) {
  static const u16 pel[16] = {0,    10000, 6735,  7031,  7615,  8055,  8437,  8935,
                              9157, 9815,  10255, 10695, 10950, 11575, 12015, 0};
  u32 a = m->mpeg.aspect, w = m->mpeg.width, h = m->mpeg.height;
  if (m->mpeg.mpeg2 && a >= 2 && a <= 4) {
    static const u16 d[3][2] = {{4, 3}, {16, 9}, {221, 100}};
    w = d[a - 2][0], h = d[a - 2][1];
  } else if (!m->mpeg.mpeg2 && pel[a] && a != 1) {
    w *= 10000, h *= pel[a];
  }
  for (u32 x = w, y = h; y;) { /* reduced by their greatest common divisor */
    u32 t = x % y;
    x = y, y = t;
    if (!y)
      w /= x, h /= x;
  }
  m->info.aspect_w = w, m->info.aspect_h = h;
}

/* The last video time stamp of the file: its last 256 KiB looked through
   (in the pump's chunk memory, before the reader is started). 0: none. */
static u32 tail_pts(struct mx_movie *m) {
  u32 n = m->size < CHUNKS * READ ? m->size : CHUNKS * READ, at = 0, last = 0;
  struct mx_ps_packet p;
  int r;
  mx_fio_lseek(m->fd, (int)(m->size - n), MX_FIO_SEEK_SET);
  int got = mx_fio_read(m->fd, m->chunk[0], n);
  mx_fio_lseek(m->fd, 0, MX_FIO_SEEK_SET);
  if (got <= 0)
    return 0;
  while ((r = mx_ps_next(m->chunk[0], (u32)got, &at, &p)) != MX_PS_MORE && r != MX_PS_END)
    if (r == MX_PS_VIDEO && p.has_pts)
      last = p.pts;
  return last;
}

/* An AVI: its headers (read in the reader's memory, before the reader is
   started), the file from its movi list on, the video's extradata (an
   MPEG-4 VOL) first in the stream, and its sound. Both start at 0. */
static int avi_start(struct mx_movie *m) {
  struct avi *a = &m->avi;
  if (avi_open(a, m->fd, m->size, m->chunk[0], CHUNKS * READ) < 0)
    return -1;
  mx_fio_lseek(m->fd, (int)a->movi, MX_FIO_SEEK_SET);
  memcpy(m->es, a->extra, a->extra_bytes);
  m->have = a->extra_bytes;
  mx_dcache_writeback(m->es, m->have + 64);
  if (a->astream != 0xFF && (a->a_format == 0x55 || a->a_format == 0x50 || a->a_format == 0x2000)) {
    m->mpa_seen = 1;
    m->mp3 = a->a_format == 0x55;
    m->ac3 = a->a_format == 0x2000;
  } else if (a->astream != 0xFF && a->a_format == 1 && a->a_bits == 16 && a->a_channels && a->a_channels <= 2 &&
             a->a_rate) {
    m->lpcm_seen = 1;
    m->pcm_le = 1;
    m->pcm_mono = a->a_channels == 1;
    m->lpcm_rate = a->a_rate;
  } else {
    a->astream = 0xFF; /* another kind of sound: not played */
  }
  m->v_pts = m->a_pts = 0;
  m->v_pts_set = m->a_pts_set = 1;
  return 0;
}

static struct mx_movie *open_start(const char *path, int (*src)(void *, void *, u32), void *ctx, u32 flags);

struct mx_movie *mx_movie_open(const char *path, u32 flags) { return open_start(path, 0, 0, flags); }

struct mx_movie *mx_movie_open_read(int (*read)(void *ctx, void *buf, u32 n), void *ctx, u32 flags) {
  return read ? open_start(0, read, ctx, flags & ~MX_MOVIE_LOOP) : 0;
}

static struct mx_movie *open_start(const char *path, int (*src)(void *, void *, u32), void *ctx, u32 flags) {
  struct mx_movie *m = mx_heap_alloc(mx_heap_paged, sizeof *m, 64);
  if (!m)
    return 0;
  memset(m, 0, sizeof *m);
  m->sem_ready = m->sem_free = m->thread = m->snd_thread = -1;
  m->step = 65536;
  m->lpcm_rate = 48000;
  m->info.rgb16 = (flags & MX_MOVIE_RGB16) != 0;
  m->loop = (flags & MX_MOVIE_LOOP) != 0;
  m->want_sound = !(flags & MX_MOVIE_NO_SOUND);
  /* a program stream starts with a pack header */
  u8 head[4] = {0};
  if (src) {
    /* the stream's first bytes, kept for the reader; its size unknown (0:
       no seek, no length) */
    m->fd = -1;
    m->in_read = src, m->in_ctx = ctx;
    while (m->pre_n < 4) {
      int n = src(ctx, m->pre + m->pre_n, 4u - m->pre_n);
      if (n <= 0)
        goto fail;
      m->pre_n += (u8)n;
    }
    memcpy(head, m->pre, 4);
  } else {
    m->fd = mx_fio_open(path, MX_FIO_RDONLY);
    if (m->fd < 0)
      goto fail;
    mx_fio_read(m->fd, head, 4);
    mx_fio_lseek(m->fd, 0, MX_FIO_SEEK_SET);
    m->size = (u32)mx_fio_lseek(m->fd, 0, MX_FIO_SEEK_END);
    mx_fio_lseek(m->fd, 0, MX_FIO_SEEK_SET);
  }
  m->is_ps = head[0] == 0 && head[1] == 0 && head[2] == 1 && head[3] == 0xBA;
  m->is_ts = head[0] == 0x47; /* a transport stream's sync byte */
  mx_ts_init(&m->ts);
  m->is_avi = head[0] == 'R' && head[1] == 'I' && head[2] == 'F' && head[3] == 'F';
  if (src && m->is_avi)
    goto fail; /* an AVI is read by its index: a file only */

  /* the larger buffer until the picture's size is known */
  m->es_max = 1536u << 10;
  m->es = mx_dma_alloc(m->es_max + 64);
  m->stack = mx_dma_alloc(16384);
  m->raw = mx_heap_alloc(mx_heap_paged, RAW_MAX, 64);
  m->pcm = mx_heap_alloc(mx_heap_paged, PCM_FRAMES * 4, 64);
  m->chunk[0] = mx_heap_alloc(mx_heap_paged, CHUNKS * READ, 64);
  if (m->want_sound) {
    m->snd_stack = mx_dma_alloc(16384);
    m->abuf = mx_heap_alloc(mx_heap_paged, ABUF, 64);
  }
  if (!m->es || !m->stack || !m->raw || !m->pcm || !m->chunk[0] ||
      (m->want_sound && (!m->snd_stack || !m->abuf)))
    goto fail;
  for (u32 i = 1; i < CHUNKS; i++)
    m->chunk[i] = m->chunk[0] + i * READ;
  if (m->is_ps && m->size)
    m->info.duration_ms = tail_pts(m);
  if (m->is_avi && avi_start(m) < 0)
    goto fail;
  /* mxsnd before the reader: its start loads IOP modules through the file
     server, which a standalone program (libmx without VM) does not share
     between threads */
  int snd = m->want_sound ? mx_snd_init() : -1;
  if (reader_start(m) < 0)
    goto fail;

  mx_mpeg_init(&m->mpeg, m->info.rgb16 ? MX_IPU_RGB16 | MX_IPU_DITHER : 0);
  int r;
  while ((r = mx_mpeg_headers(&m->mpeg, m->es, m->have, &m->pos)) == MX_MPEG_MORE)
    if (!fill(m, 1))
      break;
  if (r != MX_MPEG_PICTURE)
    goto fail;
  m->at_picture = 1;
  m->pts0 = m->v_pts;
  if (m->info.duration_ms && m->v_pts_set) {
    s32 d = (s32)(m->info.duration_ms - m->pts0) / 90; /* last pts, until now */
    m->info.duration_ms = d > 0 ? (u32)d : 0;
  } else {
    m->info.duration_ms = 0;
  }
  m->info.width = m->mpeg.width, m->info.height = m->mpeg.height;
  shape(m);
  m->info.mbw = m->mpeg.mbw, m->info.mbh = m->mpeg.mbh;
  m->info.rate_num = m->mpeg.rate_num, m->info.rate_den = m->mpeg.rate_den;
  if (m->is_avi) { /* the container's rate and length */
    m->info.rate_num = m->avi.rate_num, m->info.rate_den = m->avi.rate_den;
    m->info.duration_ms = (u32)((u64)m->avi.frames * m->avi.rate_den * 1000 / m->avi.rate_num);
  }
  u32 mbs = (u32)m->mpeg.mbw * m->mpeg.mbh;
  m->ahead = mbs > 1620 ? 448u << 10 : 192u << 10;
  /* other pictures than I: look at the second picture's type (it is within
     the first megabyte), and take the memory for the references */
  int next;
  while (!(next = mx_mpeg_next_type(m->es, m->have, m->pos + 4)) && m->have < (1024u << 10))
    if (!fill(m, 1))
      break;
  if (next == MX_MPEG_P || next == MX_MPEG_B) {
    /* the frames more asked for, as many of them as there is memory for:
       with VM, as leave MOVIE_KEEP of it free (pinned frames come out of
       the pool the program pages with: fewer, and it swaps) */
    for (u32 n = MX_MPEG_FRAMES + (flags >> 8 & 15); !m->frames && n >= MX_MPEG_FRAMES; n--) {
      m->frames = mx_dma_alloc(MX_MPEG_REF_BYTES(m->mpeg.mbw, m->mpeg.mbh, n));
      m->nframes = (u8)n;
      struct mx_vm_stats s;
      mx_vm_stats(&s);
      if (m->frames && n > MX_MPEG_FRAMES && s.frames && s.free_frames * MX_VM_PAGE < MOVIE_KEEP) {
        mx_dma_free(m->frames);
        m->frames = 0;
      }
    }
    if (!m->frames)
      goto fail;
    mx_mpeg_refs(&m->mpeg, m->frames, m->nframes);
    m->info.predicted = 1;
    m->info.frames = m->nframes;
  } else {
    m->pix = mx_dma_alloc(mbs * (m->info.rgb16 ? 512 : 1024));
    if (!m->pix)
      goto fail;
  }
  /* sound, if the file's start had samples (decoded here, before there is
     a sound thread) */
  if (m->want_sound)
    sound_work(m);
  /* a transport stream's sound may come later in the bytes than a program
     stream's (half a megabyte): read on for it, up to a megabyte */
  while (m->want_sound && !m->rate && (m->mpa_seen || m->lpcm_seen || m->is_ts) &&
         m->have - m->pos < (1024u << 10) && fill(m, 1))
    sound_work(m);
  if (m->want_sound && m->rate && snd == 0 && mx_snd_stream_format(m->rate, 16, 2) == 0)
    m->info.sound = 1;
  else
    m->want_sound = 0;
  if (sound_start(m) < 0)
    goto fail;
  return m;
fail:
  mx_movie_close(m);
  return 0;
}

/* The reader stopped: it is in a read, or waits for a free chunk. */
static void reader_stop(struct mx_movie *m) {
  if (m->thread < 0)
    return;
  m->stop = 1;
  mx_sema_signal(m->sem_free);
  mx_thread_join(m->thread);
  m->thread = -1;
  m->stop = 0;
}

static int reader_start(struct mx_movie *m) {
  if (m->sem_ready >= 0)
    mx_sema_delete(m->sem_ready);
  if (m->sem_free >= 0)
    mx_sema_delete(m->sem_free);
  m->sem_ready = mx_sema_create(0, CHUNKS);
  m->sem_free = mx_sema_create(CHUNKS, CHUNKS);
  if (m->sem_ready < 0 || m->sem_free < 0)
    return -1;
  m->next = 0;
  /* above the caller's priority: a read is asked for as soon as the one
     before is done; the thread sleeps while the IOP works. A thread's
     priority is 1 at the highest: a standalone program's main thread has 0,
     and its reader then 1 */
  int prio = mx_thread_prio(mx_thread_self()) - 1;
  m->thread = mx_thread_start(reader, m, m->stack, 16384, prio < 1 ? 1 : prio);
  return m->thread < 0 ? -1 : 0;
}

/* From byte offset at of the file; seek: to the first sequence header after it. */
static int restart(struct mx_movie *m, u32 at, int seek) {
  sound_stop(m);
  reader_stop(m);
  mx_fio_lseek(m->fd, (int)at, MX_FIO_SEEK_SET);
  m->seeking = (u8)seek;
  m->seek_pts_ok = 0;
  m->at_end = m->at_picture = m->flushed = m->over = 0;
  m->have = m->pos = m->raw_have = 0;
  if (m->frames)
    mx_mpeg_refs(&m->mpeg, m->frames, m->nframes); /* lets go of what was held */
  m->qn = 0;
  m->cur = 0;
  m->pic_cycles = 0;
  /* the sound starts again with the first picture shown; what mxsnd still
     holds plays out */
  m->started = m->start_req = 0;
  m->pcm_rd = m->pcm_wr = m->phase = m->src = m->silence = m->offset = m->skip = 0;
  m->a_rd = m->a_wr = 0;
  m->mpa_have = 0;
  mx_mp2_init(&m->mp2);
  mx_mp3_init(&m->mp3d);
  mx_ac3_init(&m->ac3d);
  m->step = 65536;
  m->v_pts_set = m->a_pts_set = 0;
  if (m->is_avi) { /* from a chunk's start; times as from the file's start (a seek sets its own) */
    m->avi.hn = m->avi.pad = 0;
    m->avi.left = 0;
    m->v_pts = m->a_pts = 0;
    m->v_pts_set = m->a_pts_set = 1;
  }
  m->shown = m->played = 0;
  m->running = 0;
  m->cycles = 0;
  m->t0_ms = 0;
  if (sound_start(m) < 0)
    return -1;
  return reader_start(m);
}

int mx_movie_rewind(struct mx_movie *m) { return m->in_read ? -1 : restart(m, m->is_avi ? m->avi.movi : 0, 0); }

u32 mx_movie_time_ms(const struct mx_movie *m) {
  return m->t0_ms + (m->info.rate_num ? (u32)((u64)m->shown * m->info.rate_den * 1000 / m->info.rate_num) : 0);
}

/* A landing at a byte: the picture's time in ms (the stream's, from its
   first picture), or -1 if no sequence header follows. */
static s32 land(struct mx_movie *m, u32 at) {
  if (restart(m, at & ~2047u, 1) < 0)
    return -1;
  while (m->seeking && fill(m, 1))
    ;
  if (m->seeking) {
    restart(m, 0, 0);
    return -1;
  }
  m->t0_ms = m->v_pts_set ? (u32)((s32)(m->v_pts - m->pts0) / 90) : 0;
  return (s32)m->t0_ms;
}

/* An AVI: from the key frame at or before ms, by its index; the sound's
   time there from the index too. The time landed on in ms, or -1 (from the
   start then). */
static s32 avi_land(struct mx_movie *m, u32 ms) {
  struct avi *a = &m->avi;
  struct avi_key k;
  u32 frame = (u32)((u64)ms * a->rate_num / (a->rate_den * 1000ull));
  sound_stop(m);
  reader_stop(m); /* the index is read in the reader's memory */
  if (avi_key(a, m->fd, m->chunk[0], CHUNKS * READ, frame, &k) < 0) {
    restart(m, a->movi, 0);
    return -1;
  }
  if (restart(m, k.offset, 0) < 0)
    return -1;
  m->v_pts = (u32)((u64)k.frame * a->rate_den * 90000 / a->rate_num);
  m->a_pts = avi_audio_pts(a, &k);
  m->t0_ms = m->v_pts / 90;
  return (s32)m->t0_ms;
}

int mx_movie_seek(struct mx_movie *m, u32 ms) {
  u32 dur = m->info.duration_ms;
  if ((!m->is_ps && !m->is_avi) || !dur || !m->size)
    return -1;
  if (ms >= dur)
    ms = dur - 1;
  s32 t;
  if (m->is_avi) {
    t = avi_land(m, ms);
  } else {
    /* by the mean rate of the file; then once more with the error found */
    u32 at = (u32)((u64)m->size * ms / dur);
    t = land(m, at);
    if (t >= 0 && (t > (s32)ms + 300 || t < (s32)ms - 300)) {
      s32 err = (s32)ms - t;
      s32 d = (s32)((s64)m->size * err / (s32)dur);
      u32 b = d < 0 && (u32)-d > at ? 0 : at + (u32)d;
      t = land(m, b < m->size ? b : m->size - 1);
    }
  }
  m->paused = 0;
  if (t < 0)
    return -1;
  /* on to the picture asked for: decoded and dropped (a few: the group's) */
  u32 skip = t < (s32)ms && m->info.rate_den ? (u32)((u64)(ms - (u32)t) * m->info.rate_num / (m->info.rate_den * 1000ull)) : 0;
  u32 done = 0;
  while (done < skip && done < 100 && mx_movie_decode(m))
    done++;
  if (done) {
    m->t0_ms += (u32)((u64)done * m->info.rate_den * 1000 / m->info.rate_num);
    m->v_pts += (u32)((u64)done * m->info.rate_den * 90000 / m->info.rate_num);
    m->played = 0; /* the clock starts over from the picture to come */
    m->running = 0;
    m->cycles = 0;
  }
  return 0;
}

void mx_movie_pause(struct mx_movie *m, int on) {
  m->paused = on != 0;
  m->last = mx_count();
}

const struct mx_movie_info *mx_movie_info(const struct mx_movie *m) { return &m->info; }
void *mx_movie_picture(struct mx_movie *m) {
  if (!m->info.predicted)
    return m->pix;
  /* P and B pictures: the macroblocks converted now, the first time asked */
  if (!m->pix) {
    m->pix = mx_dma_alloc((u32)m->mpeg.mbw * m->mpeg.mbh * (m->info.rgb16 ? 512 : 1024));
    if (!m->pix)
      return 0;
    m->pix_old = 1;
  }
  const void *mbs = m->cur;
  if (m->pix_old && mbs) {
    mx_mpeg_convert(&m->mpeg, mbs, m->pix);
    m->pix_old = 0;
  }
  return m->pix;
}

u32 mx_movie_chain(struct mx_movie *m, u64 *tags, u32 dbp, u32 dbw, u32 psm, u32 x, u32 y,
                   u32 work, u32 end_id) {
  if (!m->info.predicted)
    return mx_mpeg_chain(tags, &m->mpeg, m->pix, dbp, dbw, psm, x, y, end_id);
  if (m->nchains == MOVIE_CHAINS)
    return 0;
  const void *mbs = m->cur;
  u32 n = mx_mbshow_chain(tags, m->mpeg.mbw, m->mpeg.mbh, mbs ? mbs : m->frames, dbp, dbw, psm, x,
                          y, work, end_id);
  if (n)
    m->chains[m->nchains++] = tags;
  return n;
}

void mx_movie_raster(struct mx_movie *m, void *out, u32 stride) {
  void *pix = mx_movie_picture(m);
  if (pix)
    mx_mpeg_raster(&m->mpeg, pix, out, stride);
}

/* Until a chain of the movie the GIF channel may be sending has been read:
   the picture's pixels, or with P and B pictures the chain itself, change
   after it. Asleep: the reading and sound threads run meanwhile. */
static void gif_idle(void) {
  while (mx_dma_busy(MX_CH_GIF))
    mx_sleep_us(250);
}

/* A picture given out to the caller: P and B pictures are shown from the
   decoder's frame, held until the next is given out (and the GIF channel has
   read it) */
static void given(struct mx_movie *m, const void *pic) {
  m->info.pictures++;
  m->played++;
  if (!m->info.predicted)
    return;
  m->pix_old = 1;
  gif_idle();
  if (m->cur)
    mx_mpeg_hold(&m->mpeg, m->cur, 0);
  m->cur = pic;
  for (u32 i = 0; i < m->nchains; i++)
    mx_mbshow_source(m->chains[i], m->mpeg.mbw, m->mpeg.mbh, pic);
}

/* The decoder gave out a picture: into the queue (held) */
static int queued(struct mx_movie *m) {
  const void *pic = m->info.predicted ? mx_mpeg_shown(&m->mpeg) : m->pix;
  if (m->info.predicted)
    mx_mpeg_hold(&m->mpeg, pic, 1);
  m->q[m->qn++] = pic;
  return 1;
}

void mx_movie_poll(struct mx_movie *m) { ahead(m); }

/* The decoder's next step: limited, it stops between two slices at until.
   Returns 1: a picture queued; 0: the time is up; 2: nothing to do now
   (every frame is held, or the stream has ended with pictures still
   queued); -1: the movie is over. */
static int step(struct mx_movie *m, int limited, u32 until) {
  if (ipu_user != m) { /* another movie's tables are in the IPU */
    m->mpeg.iq_load[0] = m->mpeg.iq_load[1] = 1;
    ipu_user = m;
  }
  for (;;) {
    ahead(m);
    if (!m->at_picture) {
      int r = mx_mpeg_headers(&m->mpeg, m->es, m->have, &m->pos);
      if (r == MX_MPEG_MORE && fill(m, 1))
        continue;
      if (r != MX_MPEG_PICTURE) {
        /* the end: the reference picture still to be shown, then (the
           queue given out first) from the start again or over */
        if (!m->flushed && mx_mpeg_flush(&m->mpeg, m->info.predicted ? 0 : m->pix) == MX_MPEG_PICTURE) {
          m->flushed = 1;
          return queued(m);
        }
        if (m->qn)
          return 2;
        if (!m->loop || !m->played || mx_movie_rewind(m) < 0) {
          m->over = 1;
          return -1;
        }
        continue;
      }
      m->at_picture = 1;
    }
    if (limited && (s32)(mx_count() - until) >= 0)
      return 0;
    if (!m->info.predicted)
      gif_idle(); /* the IPU writes the picture's pixels */
    u32 t0 = mx_count();
    void *out = m->info.predicted ? 0 : m->pix;
    int r = limited ? mx_mpeg_picture_until(&m->mpeg, m->es, m->have, &m->pos, out, until)
                    : mx_mpeg_picture(&m->mpeg, m->es, m->have, &m->pos, out);
    m->pic_cycles += mx_count() - t0;
    if (r == MX_MPEG_MORE) {
      if (!fill(m, 1)) { /* cut off inside a picture */
        m->at_picture = 0;
        m->have = m->pos; /* nothing more to decode: the end's turn */
        if (m->have + 4 + MX_MPEG_AHEAD <= m->es_max) {
          memset(m->es + m->have, 0, 4 + MX_MPEG_AHEAD);
          m->es[m->have + 2] = 1, m->es[m->have + 3] = END_CODE(m);
          mx_dcache_writeback(m->es + (m->have & ~63u), 128);
          m->have += 4 + MX_MPEG_AHEAD;
        }
      }
      continue;
    }
    if (r == MX_MPEG_PARTIAL)
      return 0;
    if (r == MX_MPEG_WAIT)
      return 2;
    m->at_picture = 0;
    if (r == MX_MPEG_PICTURE || r == MX_MPEG_NONE) {
      m->dec_cycles += m->pic_cycles;
      m->info.errors += m->mpeg.errors;
      m->info.decode_us = (u32)(m->dec_cycles * 1000000 / HZ / ++m->decoded);
    }
    m->pic_cycles = 0;
    if (r != MX_MPEG_PICTURE)
      continue; /* passed over, or decoded with nothing to show yet */
    return queued(m);
  }
}

int mx_movie_decode(struct mx_movie *m) {
  while (!m->qn)
    if (step(m, 0, 0) < 0)
      return 0; /* (2, a frame held with nothing queued, cannot be: four frames are enough) */
  const void *pic = m->q[0];
  m->qn--;
  for (u32 i = 0; i < m->qn; i++)
    m->q[i] = m->q[i + 1];
  given(m, pic);
  return 1;
}

int mx_movie_decode_ahead(struct mx_movie *m, u32 until) {
  if (!m->info.predicted)
    return 0;
  while (!m->over && m->qn < MOVIE_Q && (s32)(mx_count() - until) < 0) {
    int r = step(m, 1, until);
    if (r == 0)
      return 1;
    if (r != 1)
      return 0;
  }
  return !m->over && m->qn < MOVIE_Q;
}

void mx_movie_shown(struct mx_movie *m) {
  if (!m->start_req && m->info.sound) {
    m->shown = 0;
    mx_barrier();
    m->start_req = 1; /* the sound thread starts the sound */
  } else {
    m->shown++;
  }
}

int mx_movie_update(struct mx_movie *m) {
  u32 now = mx_count();
  if (m->paused)
    return 0;
  if (m->over) {
    /* the last picture is out: over once its sound is too (the sound
       thread counts what is left) */
    if (m->started && m->info.sound_left_ms > 0 && m->cycles < 2 * HZ) {
      m->cycles += now - m->last;
      m->last = now;
      return 0;
    }
    return -1;
  }
  if (!m->running) {
    m->running = 1;
    m->last = now;
  }
  m->cycles += now - m->last;
  m->last = now;
  u64 due = m->info.rate_num ? (u64)m->played * m->info.rate_den * HZ / m->info.rate_num : 0;
  if (m->cycles < due) {
    mx_movie_poll(m);
    return 0;
  }
  if (m->cycles - due > HZ / 2) /* the program stood still: go on from here */
    m->cycles = due;
  if (!mx_movie_decode(m)) {
    m->cycles = 0; /* now the time the sound gets to end */
    return m->started ? 0 : -1;
  }
  mx_movie_shown(m);
  return 1;
}
