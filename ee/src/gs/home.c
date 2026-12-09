/* The home button (mx-kernel 7, docs/mx-os-plan.md steps 1 and 5): when the
   kernel asks, the program stops at its next frame boundary
   (mx_frame_begin_n) with the GS idle and its picture read back for the
   shell, and waits while the shell (or the manager) is in front. Since kernel
   version 65 the kernel has no menu of its own and is lent no GS memory.

   The OS's picture (kernel version 65, <mx/osd.h>): its loads go to GS
   memory in this program's frame stream at a frame's start. */

#include <mx/emit.h>
#include <mx/frame.h>
#include <mx/gif.h>
#include <mx/gs.h>
#include <mx/hires.h>
#include <mx/kernel.h>
#include <mx/mem.h>
#include <mx/mx.h>
#include <mx/osd.h>
#include <mx/screen.h>
#include <mx/vcache.h>
#include <mx/video.h>
#include <mx/vif.h>
#include <mx/vram.h>

/* the cache and the sound only if the program has them */
extern void mx_vcache_reset(void) __attribute__((weak));
extern void mx__snd_quiet(void) __attribute__((weak));


/* Kernel version 32: the picture on the screen for the shell (<mx/screen.h>'s
   mx_home_picture), read back from GS memory into pinned memory of this
   program's and named to the kernel, until this program goes on. The buffer
   mx_gs's display shows (DISPFB2's page); none in another set-up. The GS is
   idle (mx_frame_sync). The buffer (mx_dma_free), or 0. */
void *mx__home_capture(struct mx_picture *out) {
  const struct mx_rt *t = 0;
  for (int i = 0; i < 2; i++)
    if (mx_gs.rt[i].w && mx_gs.rt[i].fbp == mx_gs.shown_fbp)
      t = &mx_gs.rt[i];
  if (!t)
    return 0;
  u32 bpp = t->psm == MX_GS_PSM_CT32 ? 4 : t->psm == MX_GS_PSM_CT24 ? 3 :
            t->psm == MX_GS_PSM_CT16 || t->psm == MX_GS_PSM_CT16S ? 2 : 0;
  struct mx_picture p = {t->w, t->h, t->psm, 0, mx_video_line_lines(&mx_video), 0};
  if (!bpp || !p.w)
    return 0;
  /* a transfer is whole 128 bytes and at most 65535 quadwords (the DMA's
     count): in strips of whole lines, of about 256 KiB; a few lines less if
     the height is not whole strips' steps */
  u32 line = p.w * bpp, step = 1;
  while ((line * step) % 128)
    step++;
  p.h -= p.h % step;
  u32 rows = (256u << 10) / line / step * step;
  if (!rows)
    rows = step;
  p.bytes = line * p.h;
  if (!p.bytes || line * rows > 0xFFFFu * 16)
    return 0;
  u8 *buf = mx_dma_alloc(p.bytes);
  if (!buf)
    return 0;
  for (u32 y = 0; y < p.h; y += rows) {
    u32 n = p.h - y < rows ? p.h - y : rows;
    if (mx_gs_download(buf + y * line, MX_GS_PAGE(t->fbp), t->fbw, t->psm, 0, y, p.w, n) < 0) {
      mx_dma_free(buf);
      return 0;
    }
  }
  *out = p;
  return buf;
}

/* Kernel version 34: another process had the graphics since this one's last
   frame, or they were reset (the one in front ended): taken up again */
void mx__frame_lost(void);
static u32 gen_seen;
static int gen_known;
static void lost_check(void) {
  if (mx__kernel->version < 34 ||
      mx__kernel->size < __builtin_offsetof(struct mxk_services, gfx_gen) + sizeof(void *))
    return;
  u32 g = mx__kernel->gfx_gen();
  if (gen_known && g != gen_seen)
    mx__frame_lost();
  gen_seen = g, gen_known = 1;
}

void mx__home_poll(void) {
  if (!mx__kernel || mx__kernel->version < 7)
    return;
  /* kernel version 33: the GS is the process in front's; another's frames
     wait here until it is in front */
  if (mx__kernel->version >= 33 &&
      mx__kernel->size >= __builtin_offsetof(struct mxk_services, front_wait) + sizeof(void *))
    mx__kernel->front_wait();
  lost_check();
  if (!mx__kernel->home_wanted())
    return;
  /* what was sent drawn, in hires mode the passes' pipeline paused (it
     starts again at the next frame), the sound silenced: another process
     may have the graphics and the sound now, and this one's interrupts of
     them stop meanwhile */
  int mx__frame_yield(void);
  int dropped = mx__frame_yield();
  if (mx__snd_quiet)
    mx__snd_quiet();
  int synced = mx_frame_sync() >= 0;
  struct mx_picture p;
  void *pic = 0;
  if (synced && mx__kernel->version >= 32 &&
      mx__kernel->size >= __builtin_offsetof(struct mxk_services, home_picture_read) + sizeof(void *) &&
      (pic = mx__home_capture(&p)) != 0)
    mx__kernel->home_picture_set(&p, mx_paddr_of(pic).v);
  int end = mx__kernel->home_run(~0u, 0);
  if (pic) {
    mx__kernel->home_picture_set(0, 0);
    mx_dma_free(pic);
  }
  /* the shell was in front meanwhile; or, in hires mode, this program's
     records were dropped by the pause (with the textures they were to
     upload: the cache must not count them as there), also when nothing
     else had the graphics (no menu: a host's program without the shell) */
  if (!end && dropped) {
    mx__frame_lost();
    gen_known = 0;
    lost_check();
  } else if (!end)
    lost_check();
  if (end)
    mx_exit(0);
}

/* ---- the OS's picture (kernel version 65) ------------------------------- */

static int osd_ok(void) {
  return mx__kernel && mx__kernel->version >= 65 &&
         mx__kernel->size >= __builtin_offsetof(struct mxk_services, osd_screen) + sizeof(void *);
}

/* the rectangle w x h at (x, y) is in the canvas read as psm, fbw (<mx/osd.h>) */
static int osd_in(u32 x, u32 y, u32 w, u32 h, u32 psm, u32 fbw) {
  u32 ph = psm == MX_GS_PSM_CT32 ? 32 : 64;
  return w && h && (psm == MX_GS_PSM_CT32 || psm == MX_GS_PSM_CT16) && fbw && fbw <= MX_VRAM_OS_PAGES &&
         x + w <= fbw * 64 && fbw * ((y + h + ph - 1) / ph) <= MX_VRAM_OS_PAGES;
}

int mx_osd_load(const struct mx_osd_image *im) {
  if (!osd_ok() || !im || !im->pixels || !osd_in(im->x, im->y, im->w, im->h, im->psm, im->fbw) ||
      im->w % (im->psm == MX_GS_PSM_CT32 ? 4 : 8))
    return -1;
  u32 bytes = (u32)im->w * im->h * (im->psm == MX_GS_PSM_CT32 ? 4 : 2);
  /* read by DMA, by its physical address: pinned, in one piece */
  if (mx_is_vm(im->pixels) || mx_mem_run(im->pixels, bytes) < bytes)
    return -1;
  mx_dcache_writeback(im->pixels, bytes);
  struct mx_osd_k k = {mx_paddr_of(im->pixels).v, im->w, im->h, im->x, im->y, im->psm, im->fbw, {0, 0}};
  return mx__kernel->osd_load(&k);
}
u32 mx_osd_loaded(void) { return osd_ok() ? mx__kernel->osd_loaded() : 0; }
int mx_osd_view(const struct mx_osd_view *v) {
  if (!osd_ok() || !v)
    return -1;
  if (v->on && (!osd_in(v->cx, v->cy, v->w, v->h, v->psm, v->fbw) || !v->sx || v->sx > 16 || !v->sy ||
                v->sy > 8 || v->blend > MX_OSD_ALPHA_FIXED))
    return -1;
  return mx__kernel->osd_view(v);
}
int mx_osd_screen(struct mx_osd_screen *s) { return osd_ok() ? mx__kernel->osd_screen(s) : -1; }

/* the upload this program sent and the frame it is in (done: loaded) */
static u32 osd_seq, osd_frame_n;
static int osd_wait;

/* the frame pipeline, at a frame's start (mx_frame_begin_n): a load of
   the OS's picture into its pages, in the stream (in beam racing in the frame's
   once record: not in every pass), as an image transfer: only BITBLTBUF,
   TRXPOS, TRXREG and TRXDIR change, which every upload sets anew */
void mx__osd_frame(void) {
  if (!osd_ok())
    return;
  if (osd_wait && mx_gs.frames_done > osd_frame_n) {
    mx__kernel->osd_ready(osd_seq);
    osd_wait = 0;
  }
  struct mx_osd_up u;
  if (!mx__kernel->osd_frame(&u))
    return;
  u32 qwc = u.w * u.h / (u.psm == MX_GS_PSM_CT32 ? 4 : 8);
  mx_hires_once(1);
  u64 *c = mx_frame_reserve(6 + 3);
  c = mx_e_cnt(c, 5, mx_vif_nop(), mx_vif_direct(5));
  c = mx_e_ad_tag(c, 4, 0);
  c = mx_e_ad(c, MX_GS_REG_BITBLTBUF, mx_gs_bitbltbuf(0, 0, 0, MX_GS_PAGE(u.page), u.fbw, u.psm));
  c = mx_e_ad(c, MX_GS_REG_TRXPOS, mx_gs_trxpos(0, 0, u.x, u.y, 0));
  c = mx_e_ad(c, MX_GS_REG_TRXREG, mx_gs_trxreg(u.w, u.h));
  c = mx_e_ad(c, MX_GS_REG_TRXDIR, 0);
  c = mx_e_cnt(c, 1, mx_vif_nop(), mx_vif_direct(1));
  c = mx_e_giftag(c, qwc, 1, -1, MX_GIF_FLG_IMAGE, 0, 0);
  c = mx_e_tag(c, MX_TAG_REF, qwc, (mx_paddr){u.phys}, mx_vif_nop(), mx_vif_direct(qwc));
  mx_frame_commit(c);
  mx_hires_once(0);
  osd_seq = u.seq, osd_frame_n = mx_gs.frames, osd_wait = 1;
}
