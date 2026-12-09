/* A film straight from an HTTP server (a Jellyfin transcode, say): a plain
   HTTP/1.1 GET over <mx/net.h>, its body (chunked or not) given to
   mx_movie_open_read, and shown as moviehd shows it, in 720p (or 720p50),
   RGB16 with dither in one buffer, with its sound.

     p47_httpmovie.elf <url | host:file with the url> [720p|720p50] [seconds]

   The url: http://host[:port]/path (no TLS). In a file, its first line: so
   a key in the url stays out of the command line. seconds: stop after that
   long (0, the default: to the end).

     p47_httpmovie.elf <url> read|tread
       the stream alone, 8 MiB: read on the main thread, or on a thread
       above it (tread); no film
     ... nosound (after seconds): the film without its sound

   It prints when the first bytes came, what the steps take, how far the
   film fell behind and the stream's bytes a second. A watchdog thread
   (MX_PRIO_RT) prints the program's stage and the reads each second for
   the first 20 s, and ends it when nothing moved for 40 s. */

#include <mx/display.h>
#include <mx/dma.h>
#include <mx/emit.h>
#include <mx/mem.h>
#include <mx/movie.h>
#include <mx/mx.h>
#include <mx/net.h>
#include <mx/rt.h>
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/thread.h>
#include <mx/video.h>

#define MBW 80u /* 1280 x 720 at most */
#define MBH 45u
static u64 tags[MX_MOVIE_CHAIN_QW(MBW, MBH) * 2] MX_ALIGNED(64) MX_IRQ_BSS; /* two u64 a quadword */

static u32 us(u64 cycles) { return (u32)(cycles * 1000000 / 294912000); }

/* a number, decimal or (base 16) hex; stops at the first other character */
static u32 num(const char *s, u32 base) {
  u32 v = 0;
  for (;; s++) {
    u32 c = (u32)*s, d = c - '0' <= 9 ? c - '0' : (c | 32) - 'a' + 10;
    if (d >= base)
      return v;
    v = v * base + d;
  }
}
static const char *find(const char *s, int c) {
  for (; *s; s++)
    if (*s == c)
      return s;
  return 0;
}
static int contains(const char *s, const char *w) {
  for (u32 n = (u32)strlen(w); *s; s++)
    if (!strncmp(s, w, n))
      return 1;
  return 0;
}

static volatile u32 stage, pictures_now, reads, in_wait, waits, wait_ret; /* for the watchdog */

/* ---- HTTP ----------------------------------------------------------------- */

#define TIMEOUT_US 30000000u /* a transcode's first bytes may take seconds */

struct http {
  int s;
  u8 in[4096]; /* bytes received and not yet taken */
  u32 at, n;
  u8 chunked, done;
  u32 left;     /* chunked: of this chunk; else of the body (~0u: to the end) */
  u64 bytes;    /* the body's, given out */
  u32 t_first;  /* mx_count at the first body byte */
};

/* Some bytes into buf (at most size): 0 at the end, < 0 on an error */
static int net_read(struct http *h, void *buf, u32 size) {
  if (size > MX_NET_MAX)
    size = MX_NET_MAX;
  for (;;) {
    int r = mx_net_recv(h->s, buf, size);
    if (r != MX_NET_AGAIN)
      return r == MX_NET_CLOSED ? 0 : r;
    in_wait = 1, waits++;
    int w = mx_net_wait(1u << h->s, 0, TIMEOUT_US, 0, 0);
    in_wait = 0, wait_ret = (u32)w;
    if (w <= 0) {
      mx_printf("http: wait %d\n", w);
      return -1;
    }
  }
}

/* The next byte, -1 at the end */
static int get_byte(struct http *h) {
  if (h->at == h->n) {
    int r = net_read(h, h->in, sizeof h->in);
    if (r <= 0)
      return -1;
    h->at = 0, h->n = (u32)r;
  }
  return h->in[h->at++];
}

/* A line without its CR LF, cut at max - 1 bytes; its length, -1 at the end */
static int get_line(struct http *h, char *line, u32 max) {
  u32 k = 0;
  for (;;) {
    int c = get_byte(h);
    if (c < 0)
      return -1;
    if (c == '\n')
      break;
    if (c != '\r' && k + 1 < max)
      line[k++] = (char)c;
  }
  line[k] = 0;
  return (int)k;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
/* line starts with the header name (any case) and a colon: its value, else 0 */
static const char *header(const char *line, const char *name) {
  while (*name)
    if (lower(*line++) != *name++)
      return 0;
  if (*line++ != ':')
    return 0;
  while (*line == ' ')
    line++;
  return line;
}

static int http_get(struct http *h, const char *url) {
  memset(h, 0, sizeof *h);
  h->s = -1;
  if (strncmp(url, "http://", 7))
    return -1;
  const char *p = url + 7, *slash = find(p, '/');
  char host[64];
  u32 hl = slash ? (u32)(slash - p) : (u32)strlen(p), port = 80;
  if (hl >= sizeof host)
    return -1;
  memcpy(host, p, hl);
  host[hl] = 0;
  char *colon = (char *)find(host, ':');
  if (colon)
    *colon = 0, port = num(colon + 1, 10);
  u32 ip;
  int r;
  for (int i = 0; (r = mx_net_resolve(host, &ip)) == MX_NET_AGAIN && i < 100; i++)
    mx_sleep_us(100000);
  if (r < 0) {
    mx_printf("http: %s: no address\n", host);
    return -1;
  }
  h->s = mx_net_socket(MX_NET_TCP);
  if (h->s < 0)
    return -1;
  while ((r = mx_net_connect(h->s, ip, port)) == MX_NET_AGAIN)
    if (mx_net_wait(0, 1u << h->s, 5000000, 0, 0) <= 0)
      break;
  if (r < 0) { /* an error, or still AGAIN after 5 s */
    mx_printf("http: %s:%u: no connection (%d)\n", host, port, r);
    return -1;
  }
  static char req[2048];
  int len = mx_snprintf(req, sizeof req,
                     "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: mx\r\nAccept: */*\r\nConnection: close\r\n\r\n",
                     slash ? slash : "/", host);
  if (len <= 0 || (u32)len >= sizeof req)
    return -1;
  for (int sent = 0; sent < len;) {
    r = mx_net_send(h->s, req + sent, (u32)(len - sent));
    if (r == MX_NET_AGAIN) {
      mx_net_wait(0, 1u << h->s, 5000000, 0, 0);
      continue;
    }
    if (r <= 0)
      return -1;
    sent += r;
  }
  /* the status line and headers */
  char line[512];
  if (get_line(h, line, sizeof line) < 0)
    return -1;
  int status = !strncmp(line, "HTTP/1.", 7) ? (int)num(line + 9, 10) : 0;
  mx_printf("http: %s\n", line);
  h->left = ~0u;
  while ((r = get_line(h, line, sizeof line)) > 0) {
    const char *v;
    if ((v = header(line, "transfer-encoding")) && contains(v, "chunked"))
      h->chunked = 1;
    else if ((v = header(line, "content-length")))
      h->left = num(v, 10);
    else if ((v = header(line, "content-type")))
      mx_printf("http: %s\n", line);
  }
  if (r < 0 || status != 200)
    return -1;
  if (h->chunked)
    h->left = 0;
  return 0;
}

/* mx_movie_open_read's read: the body's next bytes */
static int http_read(void *ctx, void *buf, u32 size) {
  struct http *h = ctx;
  if (h->done)
    return 0;
  if (h->chunked && !h->left) {
    /* the next chunk's size (hex; extensions after a ';'); a chunk after
       the first ends with CR LF, which comes first */
    char line[64];
    int r;
    while ((r = get_line(h, line, sizeof line)) == 0)
      ;
    u32 n = r < 0 ? 0 : num(line, 16);
    if (!n) {
      h->done = 1;
      return r < 0 ? -1 : 0;
    }
    h->left = n;
  }
  if (!h->left) {
    h->done = 1;
    return 0;
  }
  if (size > h->left)
    size = h->left;
  int r;
  if (h->at < h->n) { /* what the headers' read brought along first */
    r = (int)(h->n - h->at < size ? h->n - h->at : size);
    memcpy(buf, h->in + h->at, (u32)r);
    h->at += (u32)r;
  } else {
    r = net_read(h, buf, size);
    if (r <= 0) {
      h->done = 1;
      return h->left == ~0u && !r ? 0 : -1; /* to the end of the connection: the end */
    }
  }
  if (!h->bytes)
    h->t_first = mx_count();
  reads++;
  if (h->left != ~0u)
    h->left -= (u32)r;
  h->bytes += (u32)r;
  return r;
}

/* ---- the watchdog ---------------------------------------------------------- */

/* Above every other thread: what the program does, once a second; ends it
   when nothing moved for 15 s (a thread that spins keeps the console's link
   from answering a reset) */
static struct http *watched;
static void watchdog(void *arg) {
  (void)arg;
  u32 last = ~0u, still = 0;
  for (u32 t = 0;; t++) {
    mx_sleep_us(1000000);
    u32 now = stage * 1000003u + pictures_now * 7919u + reads;
    if (t < 20 || now == last)
      mx_printf("dog: %us stage %u pictures %u reads %u KiB %u; in wait %u, waits %u (last %d)\n", t + 1, stage,
                pictures_now, reads, watched ? (u32)(watched->bytes >> 10) : 0, in_wait, waits, (int)wait_ret);
    still = now == last ? still + 1 : 0;
    last = now;
    if (still >= 40) {
      mx_printf("dog: nothing moved for 15 s: the end\n");
      mx_exit(3);
    }
  }
}

void tfn(void *a) {
  struct { struct http *h; u8 *buf; volatile int *done; } *t = a;
  while (t->h->bytes < (8u << 20) && http_read(t->h, t->buf, 65536) > 0)
    ;
  *t->done = 1;
}

/* ---- the film -------------------------------------------------------------- */

int main(int argc, char **argv) {
  static char url[1024];
  const char *arg = argc > 1 ? argv[1] : "host:url.txt";
  if (!strncmp(arg, "http://", 7)) {
    memcpy(url, arg, strlen(arg) < sizeof url - 1 ? strlen(arg) : sizeof url - 1);
  } else {
    int fd = mx_fio_open(arg, MX_FIO_RDONLY);
    int n = fd >= 0 ? mx_fio_read(fd, url, sizeof url - 1) : -1;
    if (fd >= 0)
      mx_fio_close(fd);
    if (n <= 0) {
      mx_printf("p47: %s: no url\n", arg);
      MX_TEST_END(1);
      return 1;
    }
    url[n] = 0;
    for (char *e = url; *e; e++)
      if (*e == '\r' || *e == '\n')
        *e = 0;
  }
  int pal = argc > 2 && !strcmp(argv[2], "720p50");
  u32 seconds = argc > 3 ? num(argv[3], 10) : 0;
  int nosound = 0;
  for (int i = 4; i < argc; i++)
    if (!strcmp(argv[i], "nosound"))
      nosound = 1;
  if (mx_net_init() < 0 || mx_ipu_init() < 0) {
    mx_printf("p47: no network or IPU\n");
    MX_TEST_END(1);
    return 1;
  }
  /* an address first (PCSX2: DHCP after the start), at most 20 s */
  for (int i = 0; i < 200; i++) {
    struct mx_net_status ns;
    if (mx_net_status(&ns) == 0 && ns.link && ns.ip)
      break;
    mx_sleep_us(100000);
  }
  static struct http h;
  watched = &h;
  if (mx_thread_start(watchdog, 0, mx_dma_alloc(16384), 16384, MX_PRIO_RT) < 0) /* core memory */
    mx_printf("p47: no watchdog\n");
  stage = 1;
  u32 t0 = mx_count();
  if (http_get(&h, url) < 0) {
    mx_printf("p47: the server did not give the film\n");
    MX_TEST_END(1);
    return 1;
  }
  mx_printf("p47: headers after %u ms%s\n", us(mx_count() - t0) / 1000, h.chunked ? ", chunked" : "");
  /* tests: the stream read alone, 8 MiB, on this thread (read) or on one
     above it while this one sleeps (tread) */
  if (argc > 2 && (!strcmp(argv[2], "read") || !strcmp(argv[2], "tread"))) {
    static u8 buf[65536] MX_ALIGNED(64);
    u32 c0 = mx_count();
    if (!strcmp(argv[2], "read")) {
      while (h.bytes < (8u << 20) && http_read(&h, buf, sizeof buf) > 0)
        ;
    } else {
      static volatile int tdone;
      tdone = 0;
      struct targ { struct http *h; u8 *buf; volatile int *done; } ta = {&h, buf, &tdone};
      void tfn(void *a);
      int id = mx_thread_start(tfn, &ta, mx_dma_alloc(16384), 16384, mx_thread_prio(mx_thread_self()) - 1);
      mx_printf("p47: reader thread %d\n", id);
      for (u32 i = 0; id >= 0 && !tdone; i++) {
        mx_sleep_us(100000);
        if (i % 10 == 9)
          mx_printf("p47: %u KiB\n", (u32)(h.bytes >> 10));
      }
    }
    u32 ms = us(mx_count() - c0) / 1000;
    mx_printf("p47: %u KiB in %u ms: %u KiB/s\n", (u32)(h.bytes >> 10), ms, (u32)((h.bytes >> 10) * 1000 / (ms + 1)));
    mx_net_close(h.s);
    MX_TEST_END(0);
    return 0;
  }
  stage = 2;
  struct mx_movie *mv = mx_movie_open_read(http_read, &h, MX_MOVIE_RGB16 | MX_MOVIE_AHEAD(2) | (nosound ? MX_MOVIE_NO_SOUND : 0));
  const struct mx_movie_info *in = mv ? mx_movie_info(mv) : 0;
  if (!mv || in->mbw > MBW || in->mbh > MBH) {
    mx_printf("p47: no film in the stream, or larger than %u x %u\n", MBW * 16, MBH * 16);
    MX_TEST_END(1);
    return 1;
  }
  mx_printf("p47: first bytes after %u ms, the first picture's headers after %u ms\n",
            us(h.t_first - t0) / 1000, us(mx_count() - t0) / 1000);
  mx_printf("p47: %u x %u, %u/%u pictures a second, %s, %u frames\n", in->width, in->height,
            in->rate_num, in->rate_den, in->sound ? "with sound" : "no sound", in->frames);

  stage = 3;
  struct mx_video_mode mode = pal ? mx_video_720p50 : mx_video_720p;
  if (mx_gs_init_video(&mode) < 0) {
    MX_TEST_END(1);
    return 1;
  }
  u32 W = mode.vck_w, H = (mode.lines + 15u) & ~15u;
  mx_printf("p47: %s on\n", pal ? "720p50" : "720p");
  stage = 4;
  struct mx_rt rt;
  u32 page = mx_vram_alloc(mx_rt_pages(W, H, MX_GS_PSM_CT16));
  mx_rt_init(&rt, page, W, mode.lines, MX_GS_PSM_CT16, 0, MX_RT_NOZ);
  u32 work = in->predicted ? mx_vram_alloc(MX_MBSHOW_PAGES) : 0;
  u32 x0 = (W - in->mbw * 16u) / 2 & ~15u;
  u32 n = mx_movie_chain(mv, tags, MX_GS_PAGE(page), rt.fbw, MX_GS_PSM_CT16, x0,
                         (H - in->mbh * 16u) / 2 & ~15u, work, MX_TAG_END);
  if (!n || (in->predicted && work == ~0u)) {
    mx_printf("p47: no GS memory or chain for the picture\n");
    MX_TEST_END(1);
    return 1;
  }
  stage = 5;
  struct mx_display d;
  mx_display_init(&d, &rt);
  { /* the buffer black */
    struct mx_rt all = rt;
    all.h = H;
    u64 *pkt = mx_dma_alloc(16 * 16), *c = pkt + 2;
    c = mx_e_ad(mx_e_ad_tag(c, 1, 0), MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1));
    c = mx_rt_e_env(c, &all, 0, 0);
    c = mx_rt_e_clear(c, &all, 0, 0, 0, 0, 1);
    u32 qw = (u32)(c - pkt) / 2 - 1;
    pkt[0] = mx_dmatag(MX_TAG_END, qw, MX_PADDR_NONE, 0);
    pkt[1] = 0;
    mx_dcache_writeback(pkt, (qw + 1) * 16);
    mx_dma_chain(MX_CH_GIF, pkt, 0);
    while (mx_dma_busy(MX_CH_GIF))
      mx_sleep_us(50);
    mx_dma_free(pkt);
  }

  /* as moviehd: decoded while the one before is shown, sent from its vblank */
  u32 pictures = 0, late = 0, v0 = 0, waits = 0;
  u64 dec_sum = 0, dec_worst = 0;
  s32 behind_min = 1 << 30, behind_max = -(1 << 30);
  u64 b0 = 0;

  stage = 6;
  for (;;) {
    u32 c0 = mx_count();
    stage = 7;
    if (!mx_movie_decode(mv))
      break;
    stage = 8;
    u32 dc = mx_count() - c0;
    dec_sum += dc;
    if (dc > dec_worst)
      dec_worst = dc;
    if (!pictures) {
      v0 = mx_gs.vsync + 1;
      b0 = h.bytes;
    }
    u32 due = v0 + late + (u32)((u64)pictures * mode.hz * in->rate_den / in->rate_num);
    if ((s32)(mx_gs.vsync - due) >= 0) {
      late += mx_gs.vsync - due + 1;
      due = mx_gs.vsync + 1;
      waits++;
    }
    for (u32 i = 0; (s32)(mx_gs.vsync - due) < 0; i++) {
      if (mx_movie_decode_ahead(mv, mx_count() + 147456))
        continue;
      mx_sleep_us(200);
      if (i % 16 == 15)
        mx_movie_poll(mv);
    }
    stage = 9;
    mx_dma_chain(MX_CH_GIF, tags, 0);
    stage = 10;
    mx_movie_shown(mv);
    mx_movie_poll(mv);
    if (!in->predicted)
      while (mx_dma_busy(MX_CH_GIF))
        mx_sleep_us(250);
    stage = 11;
    if (!pictures)
      mx_display_apply_shown(&d);
    pictures++;
    pictures_now = pictures;
    if (pictures > 48) {
      if (in->sound_behind_ms < behind_min)
        behind_min = in->sound_behind_ms;
      if (in->sound_behind_ms > behind_max)
        behind_max = in->sound_behind_ms;
    }
    if (pictures <= 5 || (pictures < 600 && pictures % 48 == 0))
      mx_printf("p47: picture %u at vblank %u (due %u), %u KiB read\n", pictures, mx_gs.vsync - v0, due - v0,
                (u32)(h.bytes >> 10));
    if (pictures % 600 == 0)
      mx_printf("p47: %u pictures, %u vblanks behind, %u KiB/s\n", pictures, late,
                (u32)((h.bytes - b0) * mode.hz / ((mx_gs.vsync - v0 + 1) * 1024ull)));
    if (seconds && pictures >= seconds * in->rate_num / in->rate_den)
      break;
  }
  u32 vblanks = mx_gs.vsync - v0;
  mx_printf("p47: %u pictures in %u vblanks, %u vblanks behind (%u times), %u slices in error\n",
            pictures, vblanks, late, waits, in->errors);
  mx_printf("p47: decoding: %u us a picture (the longest %u us, the network's waits in it)\n",
            pictures ? us(dec_sum / pictures) : 0, us(dec_worst));
  mx_printf("p47: the stream: %u KiB in all, %u KiB/s while playing\n", (u32)(h.bytes >> 10),
            (u32)((h.bytes - b0) * mode.hz / ((mx_gs.vsync - v0 + 1) * 1024ull)));
  if (in->sound)
    mx_printf("p47: sound: behind the picture by %d .. %d ms; %u jumps, %u times dry\n", behind_min,
              behind_max, in->sound_jumps, in->sound_dry);
  mx_movie_close(mv);
  if (h.s >= 0)
    mx_net_close(h.s);
  mx_ipu_exit();
  MX_TEST_END(pictures ? 0 : 1);
  return 0;
}
