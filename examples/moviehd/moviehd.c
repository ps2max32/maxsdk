/* Film in HD (<mx/movie.h>): I pictures decoded on the IPU to RGB16 with
   dither and sent into one buffer in CT16, the one shown, with the file's
   sound. For 1920 x 1080 that buffer is all of GS memory (1920 x 1088: 510
   of the 512 pages).

     moviehd.elf host:clip.mpg [mode]      (or a video stream alone, .m2v)

   mode: 1080i (the default), 1080i50, 1080p24, 1080p25, 1080p30, 720p,
   720p50. The picture must fit the mode's buffer: 1920 x 1080, or 1280 x
   720. There is no 720p at 24 Hz (docs/video-plan.md): film in 720p is
   shown at 60 Hz, a picture 2 and 3 vblanks in turn.

   Make one with: ffmpeg -i in -vf scale=1920:1080 -c:v mpeg2video -g 1 -bf 0 -q:v 6 \
                    -c:a pcm_s16be -ar 48000 -ac 2 -f vob -muxrate 40000000 clip.mpg

   Real fields (60 a second in 1080i, 50 in 1080i50): a stream whose
   pictures are half the mode's height (1920 x 540) is taken as fields, top
   field first, each shown once on the field it belongs to. The mode is then
   in FRAME mode (a field reads every line of its picture) and the buffer
   holds two field pictures, one above the other (lines 0 and 544): a field
   is sent into the half that is not on the screen, at any time in the field
   before its own, and shown by DISPFB's DBY from its vblank. Which field
   number (CSR.FIELD) is the top field is an argument after the mode: top0
   (the default) or top1. A field that is late moves the film two fields on, so
   the order of top and bottom stays.

     ffmpeg -i in -vf fps=60,scale=1920:1080,interlace=scan=tff,separatefields \
            -r 60 -c:v mpeg2video -g 1 -bf 0 -q:v 6 -an -f mpeg2video fields.m2v

   It prints what the steps take and how far the film fell behind. */

#include <mx/display.h>
#include <mx/dma.h>
#include <mx/emit.h>
#include <mx/mem.h>
#include <mx/rt.h>
#include <mx/movie.h>
#include <mx/mx.h>
#include <mx/video.h>
#include <mx/vm.h>

/* the largest picture: 1920 x 1088 */
#define MBW 120u
#define MBH 68u

/* one chain, or (fields) a chain for each half of the buffer, of half the
   rows each: a few quadwords more than one */
static u64 tags[MX_MOVIE_CHAIN_QW(MBW, MBH / 2) * 2 * 2] MX_ALIGNED(64) MX_IRQ_BSS;

struct timing {
  u32 n, sum, worst; /* sum in 16 cycles */
};
static struct timing t_dec, t_send;
static void took(struct timing *t, u32 cycles) {
  t->n++;
  t->sum += cycles / 16;
  if (cycles > t->worst)
    t->worst = cycles;
}
static u32 us(u64 cycles) { return (u32)(cycles * 1000000 / 294912000); }
static void report(const char *what, const struct timing *t) {
  if (t->n)
    mx_printf("moviehd: %s: %u us (the longest %u us), %u times\n", what,
              us((u64)t->sum * 16 / t->n), us(t->worst), t->n);
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "host:moviehd.mpg";
  if (mx_ipu_init() < 0) {
    MX_TEST_END(1);
    return 1;
  }
  /* after the mode: top0/top1, ahead=N (P and B pictures: N frames more,
     pictures decoded ahead while one waits for its vblank; 2 by default) */
  u32 top = 0, ahead = 2;
  for (int i = 3; i < argc; i++)
    if (!strcmp(argv[i], "top1"))
      top = 1;
    else if (!strncmp(argv[i], "ahead=", 6))
      ahead = (u32)(argv[i][6] - '0');
  struct mx_movie *mv = mx_movie_open(path, MX_MOVIE_RGB16 | MX_MOVIE_AHEAD(ahead));
  const struct mx_movie_info *in = mv ? mx_movie_info(mv) : 0;
  if (!mv || in->mbw > MBW || in->mbh > MBH) {
    mx_printf("moviehd: %s: cannot open it, no picture in it, or larger than %u x %u\n", path,
              MBW * 16, MBH * 16);
    MX_TEST_END(1);
    return 1;
  }
  mx_printf("moviehd: %s: %u x %u, %u/%u pictures a second, %s, %u frames\n", path, in->width,
            in->height, in->rate_num, in->rate_den, in->sound ? "with sound" : "no sound",
            in->frames);
  {
    struct mx_vm_stats s;
    mx_vm_stats(&s);
    mx_printf("moviehd: VM %u KiB free of %u\n", s.free_frames * (MX_VM_PAGE >> 10),
              s.frames * (MX_VM_PAGE >> 10));
  }

  /* the mode by name; interlaced in FIELD mode: a field shows every other
     line of the buffer */
  static const struct {
    const char *name;
    const struct mx_video_mode *m;
  } modes[] = {{"1080i", &mx_video_1080i},     {"1080i50", &mx_video_1080i50},
               {"1080p24", &mx_video_1080p24}, {"1080p25", &mx_video_1080p25},
               {"1080p30", &mx_video_1080p30}, {"720p", &mx_video_720p},
               {"720p50", &mx_video_720p50}};
  u32 mi = 0;
  for (u32 i = 0; argc > 2 && i < sizeof modes / sizeof modes[0]; i++)
    if (!strcmp(argv[2], modes[i].name))
      mi = i;
  struct mx_video_mode mode = *modes[mi].m;
  /* fields: pictures half the height of an interlaced mode */
  u32 fields = mode.interlace && in->height * 2u <= mode.lines && in->height * 2u + 32u > mode.lines;
  mode.ffmd = (u8)fields;
  if (mx_gs_init_video(&mode) < 0) {
    mx_printf("moviehd: this console does not give %s (no vblank)\n", modes[mi].name);
    MX_TEST_END(1);
    return 1;
  }
  u32 vb = mx_gs.vsync;
  mx_sleep_us(1000000);
  mx_printf("moviehd: %s: %u vblanks a second (%u expected)\n", modes[mi].name, mx_gs.vsync - vb,
            mode.hz);
  /* the buffer: the mode's active area, a pixel a clock, whole macroblocks high */
  u32 W = mode.vck_w, H = (mode.lines + 15u) & ~15u;
  u32 FH = H / 2; /* fields: a half */
  if (in->mbw * 16u > W || in->mbh * 16u > (fields ? FH : H)) {
    mx_printf("moviehd: the picture is larger than %s's %u x %u\n", modes[mi].name, W, H);
    MX_TEST_END(1);
    return 1;
  }
  struct mx_rt rt;
  u32 page = mx_vram_alloc(mx_rt_pages(W, H, MX_GS_PSM_CT16));
  mx_rt_init(&rt, page, W, fields ? in->height : mode.lines, MX_GS_PSM_CT16, 0, MX_RT_NOZ);
  /* P and B pictures: the GS converts them, in the two pages the buffer leaves */
  u32 work = in->predicted ? mx_vram_alloc(MX_MBSHOW_PAGES) : 0;
  u64 *chain[2] = {tags, tags};
  u32 x0 = (W - in->mbw * 16u) / 2 & ~15u, n;
  if (fields) {
    n = mx_movie_chain(mv, tags, MX_GS_PAGE(page), rt.fbw, MX_GS_PSM_CT16, x0, 0, work, MX_TAG_END);
    chain[1] = tags + n * 2;
    n += mx_movie_chain(mv, chain[1], MX_GS_PAGE(page), rt.fbw, MX_GS_PSM_CT16, x0, FH, work,
                        MX_TAG_END);
  } else {
    n = mx_movie_chain(mv, tags, MX_GS_PAGE(page), rt.fbw, MX_GS_PSM_CT16, x0,
                       (H - in->mbh * 16u) / 2 & ~15u, work, MX_TAG_END);
  }
  if (!n || (in->predicted && work == ~0u)) {
    mx_printf("moviehd: no GS memory or chain for the picture\n");
    MX_TEST_END(1);
    return 1;
  }
  mx_printf("moviehd: the buffer: %u x %u, pages %u .. %u of 512; the chain %u quadwords%s\n", W, H,
            page, page + mx_rt_pages(W, H, MX_GS_PSM_CT16) - 1, n,
            fields ? "; fields: two halves of 544 lines, FRAME mode" : "");
  if (fields)
    mx_printf("moviehd: fields: the top field on CSR.FIELD %u\n", top);
  struct mx_display d, dh[2]; /* fields: dh[half] shows that half */
  mx_display_init(&d, &rt);
  dh[0] = dh[1] = d;
  /* the buffer black, all of it (both halves for fields): what a picture
     smaller than the screen leaves is otherwise whatever GS memory held */
  {
    struct mx_rt all = rt;
    all.h = H;
    u64 *pkt = mx_dma_alloc(16 * 16), *c = pkt + 2;
    c = mx_e_ad(mx_e_ad_tag(c, 1, 0), MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1)); /* Z always */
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
  dh[1].c[1].dby = FH;

  /* A picture: decoded while the one before is on the screen; sent from the
     vblank it is due, top to bottom in less time than the screen takes to
     read the buffer, so the read-out never passes what is being written: no
     tear. A picture that is not decoded by its vblank goes out at the next
     one, and the film is that much behind. */
  u32 pictures = 0, late = 0, v0 = 0, sent_late = 0;
  s32 behind_min = 1 << 30, behind_max = -(1 << 30);
  for (;;) {
    u32 t0 = mx_count();
    if (!mx_movie_decode(mv))
      break;
    took(&t_dec, mx_count() - t0);

    /* the vblank this picture is due: the film's rate on the screen's */
    if (!pictures) {
      v0 = mx_gs.vsync + 1;
      /* fields: sent in the field before its own, and the first (a top
         field) on a vblank that starts the top field: the field number
         flips every vblank, the one at vsync + 2 is the one now */
      if (fields) {
        u32 f = mx_video_field();
        v0 = mx_gs.vsync + 2 + (f != top);
      }
    }
    /* fields: one a vblank (the stream's rate is the mode's) */
    u32 due = v0 + late +
              (fields ? pictures : (u32)((u64)pictures * mode.hz * in->rate_den / in->rate_num));
    u32 at = fields ? due - 1 : due; /* from when it is sent */
    if (fields && (s32)(mx_gs.vsync - at) > 0) {
      /* late: by two fields, so top and bottom keep their places */
      u32 by = (mx_gs.vsync - at + 1) & ~1u;
      late += by;
      due += by;
      at += by;
    } else if (!fields && (s32)(mx_gs.vsync - due) >= 0) {
      late += mx_gs.vsync - due + 1;
      due = at = mx_gs.vsync + 1;
    }
    /* until its vblank: the pictures after it decoded ahead, half a
       millisecond at a time (a slice or two), or asleep */
    for (u32 i = 0; (s32)(mx_gs.vsync - at) < 0; i++) {
      if (mx_movie_decode_ahead(mv, mx_count() + 147456))
        continue;
      mx_sleep_us(200);
      if (i % 16 == 15)
        mx_movie_poll(mv);
    }
    t0 = mx_count();
    u32 half = fields ? pictures & 1 : 0;
    mx_dma_chain(MX_CH_GIF, chain[half], 0);
    mx_movie_shown(mv);
    mx_movie_poll(mv); /* the file's next pieces, while the picture is on its way */
    /* P and B pictures: the next is decoded while the GS shows this one
       (the movie waits for the GIF channel before it changes the chain) */
    if (!in->predicted || fields)
      while (mx_dma_busy(MX_CH_GIF))
        mx_sleep_us(250);
    took(&t_send, mx_count() - t0);
    if (fields) {
      if ((s32)(mx_gs.vsync - due) >= 0)
        sent_late++; /* its vblank passed while it was sent */
      mx_display_show(&dh[half]); /* from its vblank */
    } else if (!pictures)
      mx_display_apply_shown(&d); /* the first picture is in the buffer: the display on (one buffer, no flips) */
    pictures++;
    if (pictures > 48) {
      if (in->sound_behind_ms < behind_min)
        behind_min = in->sound_behind_ms;
      if (in->sound_behind_ms > behind_max)
        behind_max = in->sound_behind_ms;
    }
  }
  u32 vblanks = mx_gs.vsync - v0;
  /* the last picture stays while its sound plays out */
  for (int i = 0; i < 200 && in->sound && in->sound_left_ms; i++) {
    mx_movie_poll(mv);
    mx_sleep_us(5000);
  }
  mx_printf("moviehd: %u pictures in %u vblanks (%u expected), %u vblanks behind, %u slices in error\n",
            pictures, vblanks, pictures ? (u32)((u64)pictures * mode.hz * in->rate_den / in->rate_num) : 0,
            late, in->errors);
  if (fields)
    mx_printf("moviehd: fields: %u sent after their vblank had come\n", sent_late);
  mx_printf("moviehd: decoding a picture: %u us%s\n", in->decode_us, in->predicted ? " (P and B pictures)" : "");
  report("getting a picture (decoding, and the file when it is behind)", &t_dec);
  report("sending it to the GS, the file's packets apart beside it", &t_send);
#ifdef MX_MPEG_PROF
  /* built with EXTRA_CFLAGS=-DMX_MPEG_PROF: the decoder's time by stage and
     picture type, a picture's mean in us (docs/video-plan.md, V6) */
  for (u32 t = 0; t < 3; t++) {
    const struct mx_mpeg_prof *pf = &mx_mpeg_prof;
    u32 n = pf->pictures[t];
    if (!n)
      continue;
    u64 rest = pf->slices[t] - pf->predict[t] - pf->wait[t] - pf->add[t];
    mx_printf("prof %c: %u pictures; a picture: slices %u us = predict %u + wait %u + add %u + rest %u; "
              "csc %u us\n",
              "IPB"[t], n, us(pf->slices[t] / n), us(pf->predict[t] / n), us(pf->wait[t] / n),
              us(pf->add[t] / n), us(rest / n), us(pf->csc[t] / n));
    mx_printf("prof %c: macroblocks a picture: %u coded + %u passed over; intra %u, with blocks %u, "
              "no blocks %u; both directions %u, field %u\n",
              "IPB"[t], pf->mbs[t] / n, pf->skipped[t] / n, pf->intra[t] / n, pf->coded[t] / n,
              pf->nocoef[t] / n, pf->bidir[t] / n, pf->field[t] / n);
    mx_printf("prof %c: in the prediction: DMA %u us, pixels %u us; blocks by mode %u %u %u %u\n", "IPB"[t],
              us(pf->fetch[t] / n), us(pf->compute[t] / n), pf->modes[t][0] / n, pf->modes[t][1] / n,
              pf->modes[t][2] / n, pf->modes[t][3] / n);
    /* what the VIF would take to bring them into VU1 (docs/vif.md: UNPACK
       V4-8U writes about 2.4 cycles a VU quadword, 4 of them a quadword read;
       BDEC's residual 295 cycles a macroblock with blocks) */
    u64 vif = pf->ref_qw[t] * 4 * 24 / 10 + (u64)(pf->coded[t] + pf->intra[t]) * 295;
    mx_printf("prof %c: predicted %u macroblocks a picture, %u REFs (%u.%u a macroblock), %u qw; "
              "VIF about %u us\n",
              "IPB"[t], pf->predicted[t] / n, pf->refs[t] / n,
              pf->predicted[t] ? pf->refs[t] / pf->predicted[t] : 0,
              pf->predicted[t] ? pf->refs[t] * 10 / pf->predicted[t] % 10 : 0, (u32)(pf->ref_qw[t] / n),
              us(vif / n));
    mx_printf("prof %c: issue %u us, put %u us\n", "IPB"[t], us(pf->issue_t[t] / n), us(pf->put_t[t] / n));
    mx_printf("prof %c: copies: %u blocks, %u macroblocks (%u without blocks) a picture\n", "IPB"[t],
              pf->copy_blocks[t] / n, pf->copy_mbs[t] / n, pf->copy_plain[t] / n);
  }
#endif
  if (in->sound)
    mx_printf("moviehd: sound: behind the picture by %d .. %d ms after the first two seconds; "
              "%u jumps, %u times dry\n", behind_min, behind_max, in->sound_jumps, in->sound_dry);
  mx_movie_close(mv);
  mx_ipu_exit();
  MX_TEST_END(pictures ? 0 : 1);
  return 0;
}
