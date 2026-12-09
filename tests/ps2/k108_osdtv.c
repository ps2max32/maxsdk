/* The OS's picture on a television (kernel version 65, <mx/osd.h>, mx OS
   plan step 10): this program draws frames for 24 s (a box moving over a
   dark background, chain mode as libgl runs it) and does with the OS's
   window what a shell would do:
   - 18 s of cards, one every 2 s at the next of the nine places (top left
     first, then across and down, from mx_osd_screen), each slid in from
     the nearest edge of the screen over half a second (the window is the
     part of the card on the screen: a rectangle of the canvas that grows,
     then moves), a second at its place, then slid out over a quarter
     second, always by its pixels' alpha (one alpha for all of it would show
     the see-through pixels too: the PCRTC has either, not both): blue 32-bit cards (256 x 64, a soft edge, two VCK and
     two display lines a pixel) and green 16-bit ones (512 x 64, large
     rounded corners, one VCK and two display lines a pixel) by turns, each
     the OS's 8 pages;
   - 6 s of an animation: eight 16-bit frames of 64 x 64 side by side in the
     canvas, loaded once, the window moved from one to the next every 4
     frames (a turning bar, centred, three VCK and four lines a pixel).
   Seen on the TV: the cards blended over the moving picture, sharp (pixels
   repeated, no blur), in the corners with a margin, sliding in and out,
   their corners and soft edges see-through all the time; then
   the turning bar; the box keeps moving, also while a card is made and
   loaded; the frames per second it prints
   stay the same with and without the window.
     k108_osdtv.elf     (status 0 expected; look at the TV) */
#include <mx/cpu.h>
#include <mx/dma.h>
#include <mx/frame.h>
#include <mx/gs.h>
#include <mx/kernel.h>
#include <mx/loader.h>
#include <mx/osd.h>
#include <mx/video.h>
#include <mx/vram.h>
#include "t.h"

MX_CORE_HEAP(512 << 10);

static u8 slots[64 * 1024] MX_ALIGNED(64) MX_IRQ_DATA;
/* pinned, one piece: read by DMA until loaded (<mx/osd.h>) */
static u32 *pic;
static u16 *pic16;

static u64 *box(u64 *c, u32 x0, u32 y0, u32 x1, u32 y1, u32 rgb) {
  c = mx_e_ad_tag(c, 4, 1);
  c = mx_e_ad(c, MX_GS_REG_PRIM, mx_gs_prim(MX_GS_PRIM_SPRITE, 0, 0, 0, 0, 0, 0, 0, 0));
  c = mx_e_ad(c, MX_GS_REG_RGBAQ, mx_gs_rgbaq(rgb & 0xFF, rgb >> 8 & 0xFF, rgb >> 16, 0x80, 1));
  c = mx_e_ad(c, MX_GS_REG_XYZ2, mx_gs_xyz(mx_gs_px(x0), mx_gs_py(y0), 0));
  return mx_e_ad(c, MX_GS_REG_XYZ2, mx_gs_xyz(mx_gs_px(x1), mx_gs_py(y1), 0));
}

/* a 32-bit card: dark blue, a lighter edge, alpha falling off over its last
   6 pixels (a soft edge), a bar whose length is the place's number */
static void card(u32 w, u32 h, u32 n) {
  for (u32 y = 0; y < h; y++)
    for (u32 x = 0; x < w; x++) {
      u32 d = x < y ? x : y;
      if (w - 1 - x < d)
        d = w - 1 - x;
      if (h - 1 - y < d)
        d = h - 1 - y;
      u32 a = d >= 6 ? 0x70 : d * 0x70 / 6;
      u32 rgb = d < 2 ? 0xE0C080 : 0x502810;
      if (y >= h / 2 - 4 && y < h / 2 + 4 && x >= 12 && x < 12 + (n + 1) * (w - 24) / 9)
        rgb = 0x40E0F0, a = 0x80;
      pic[y * w + x] = a << 24 | rgb;
    }
}

/* a 16-bit card (A1 B5 G5 R5): green, with large rounded corners (radius
   24, outside them alpha 0: not shown) and a light 2-pixel frame: an edge
   shown or not */
static void card16(u32 w, u32 h, u32 n) {
  const s32 r = 24;
  for (u32 y = 0; y < h; y++)
    for (u32 x = 0; x < w; x++) {
      s32 dx = (s32)x < r ? r - (s32)x : (s32)x >= (s32)w - r ? (s32)x - ((s32)w - 1 - r) : 0;
      s32 dy = (s32)y < r ? r - (s32)y : (s32)y >= (s32)h - r ? (s32)y - ((s32)h - 1 - r) : 0;
      s32 d2 = dx * dx + dy * dy;
      u16 v = 0; /* outside: not shown */
      if (d2 <= r * r) {
        int edge = x < 2 || y < 2 || x >= w - 2 || y >= h - 2 || d2 > (r - 2) * (r - 2);
        v = edge ? (u16)(0x8000 | 20 << 10 | 31 << 5 | 20) : (u16)(0x8000 | 4 << 10 | 14 << 5 | 4);
        if (y >= h / 2 - 4 && y < h / 2 + 4 && x >= 24 && x < 24 + (n + 1) * (w - 48) / 9)
          v = 0x8000 | 31 << 10 | 31 << 5 | 31;
      }
      pic16[y * w + x] = v;
    }
}

/* eight 64 x 64 frames side by side (a 512 x 64 picture): a bar through the
   centre at 0, 22.5, ... 157.5 degrees, in a ring */
static void spinner(void) {
  static const s8 dir[8][2] = {{16, 0}, {15, 6}, {11, 11}, {6, 15}, {0, 16}, {-6, 15}, {-11, 11}, {-15, 6}};
  for (u32 f = 0; f < 8; f++)
    for (s32 y = 0; y < 64; y++)
      for (s32 x = 0; x < 64; x++) {
        s32 cx = x - 32, cy = y - 32, r2 = cx * cx + cy * cy;
        /* distance from the bar's line, times 16 */
        s32 d = cx * dir[f][1] - cy * dir[f][0];
        u16 v = 0;
        if (r2 >= 26 * 26 && r2 <= 30 * 30)
          v = 0x8000 | 12 << 10 | 12 << 5 | 12;
        else if (r2 <= 22 * 22 && d > -40 && d < 40)
          v = 0x8000 | 31 << 10 | 31 << 5 | 31;
        pic16[y * 512 + f * 64 + x] = v;
      }
}

static u32 scr_h;

/* frame i: the box at its place */
static void draw(u32 i) {
  mx_frame_begin(0x10, 0x18, 0x20);
  u32 x = 40 + i * 4 % 520;
  mx_frame_commit(box(mx_frame_direct(5), x, scr_h / 2 - 40, x + 80, scr_h / 2 + 40, 0x40A0FF));
  mx_frame_present();
  mx_frame_end();
}

/* the window v on the card (W x H pixels at the canvas's (0, 0)) at (x, y)
   on the screen s, which may be off its edges: the part on the screen */
static void place(struct mx_osd_view *v, s32 x, s32 y, u32 W, u32 H, const struct mx_osd_screen *s) {
  s32 sx = v->sx, sy = v->sy;
  s32 p0 = x < 0 ? (-x + sx - 1) / sx : 0, l0 = y < 0 ? (-y + sy - 1) / sy : 0;
  s32 p1 = (s32)W, l1 = (s32)H;
  if (x + p1 * sx > (s32)s->vck_w)
    p1 = ((s32)s->vck_w - x) / sx;
  if (y + l1 * sy > (s32)s->lines)
    l1 = ((s32)s->lines - y) / sy;
  v->on = p1 > p0 && l1 > l0;
  if (!v->on)
    return;
  v->cx = (u16)p0, v->cy = (u16)l0, v->w = (u16)(p1 - p0), v->h = (u16)(l1 - l0);
  v->x = (u16)(x + p0 * sx), v->y = (u16)(y + l0 * sy);
}

/* frames until load n is in GS memory: the box goes on (*i counts them) */
static void wait_loaded(int n, u32 *i) {
  while ((s32)(mx_osd_loaded() - (u32)n) < 0)
    draw((*i)++);
}

int main(void) {
  CHECK(mx__kernel && mx__kernel->version >= 65);
  pic = mx_dma_alloc(MX_VRAM_OS_PAGES * 8192);
  pic16 = (u16 *)pic;
  CHECK(pic != 0);
  if (!pic)
    return t_done("k108");
  int pal = mx_video_default() == &mx_video_pal;
  u32 h = pal ? 512 : 448;
  scr_h = h;
  mx_gs_init_mode(640, h, pal ? MX_GS_PAL : 0);
  CHECK_EQ(mx_frame_init_chain(slots, sizeof slots, (void *)0x70002000, 0x2000), 0);
  u32 hz = mx_gs.hz ? mx_gs.hz : 60, cards = 18 * hz, frames = 24 * hz, per = 2 * hz;
  u32 tsec = mx_count(), fsec = 0, secs = 0; /* mx_count wraps in 14.5 s: by seconds */
  struct mx_osd_view v = {0};
  u32 shown_at = 0, step = 0; /* the box's frame */
  u32 cardw = 0, cardh = 0, on = 0;
  s32 x0 = 0, y0 = 0, x1 = 0, y1 = 0; /* off the screen, at its place */
  struct mx_osd_screen s = {0};
  for (u32 i = 0; i < frames; i++) {
    if (i < cards && i % per == per / 2) {
      u32 n = i / per % 9, c16 = i / per % 2;
      CHECK_EQ(mx_osd_screen(&s), 0);
      struct mx_osd_image im = {pic, 256, 64, 0, 0, MX_GS_PSM_CT32, 4, 0};
      v = (struct mx_osd_view){1, MX_GS_PSM_CT32, 4, MX_OSD_ALPHA_PIXEL, 0, 2, 2, 0, 0, 0, 256, 64, 0, 0};
      if (c16) {
        im.w = 512, im.psm = MX_GS_PSM_CT16, im.fbw = 8, card16(512, 64, n);
        v.w = 512, v.psm = MX_GS_PSM_CT16, v.fbw = 8, v.sx = 1;
      } else
        card(256, 64, n);
      /* the old one off before its pixels are written over */
      struct mx_osd_view off = {0};
      CHECK_EQ(mx_osd_view(&off), 0);
      int ld = mx_osd_load(&im);
      CHECK(ld > 0);
      wait_loaded(ld, &step);
      /* the place: a margin of 1/24 of the area, corners, edges, centre;
         in from the left or right edge (the outer columns), else from the
         top or bottom (the centre from the bottom) */
      cardw = v.w, cardh = v.h;
      s32 cw = (s32)(v.w * v.sx), ch = (s32)(v.h * v.sy), mx = s.vck_w / 24, my = s.lines / 24;
      u32 col = n % 3, row = n / 3;
      x1 = col == 0 ? mx : col == 1 ? ((s32)s.vck_w - cw) / 2 : (s32)s.vck_w - cw - mx;
      y1 = row == 0 ? my : row == 1 ? ((s32)s.lines - ch) / 2 : (s32)s.lines - ch - my;
      x0 = col == 0 ? -cw : col == 2 ? (s32)s.vck_w : x1;
      y0 = col != 1 ? y1 : row == 0 ? -ch : (s32)s.lines;
      shown_at = i, on = 1;
      mx_printf("k108: card %u (%s) to %d,%d on %ux%u\n", n, c16 ? "16-bit" : "32-bit", (int)x1, (int)y1, s.vck_w, s.lines);
    } else if (i < cards && on) {
      /* in over half a second (slowing down), a second at its place, out over a quarter second */
      s32 t = (s32)(i - shown_at), in = (s32)hz / 2, hold = in + (s32)hz, out = hold + (s32)hz / 4;
      s32 f; /* 0: off the screen, 1024: at its place */
      if (t <= in)
        f = 1024 - (in - t) * (in - t) * 1024 / (in * in);
      else if (t <= hold)
        f = 1024;
      else
        f = (out - t) * 1024 / (out - hold);
      place(&v, x0 + (x1 - x0) * f / 1024, y0 + (y1 - y0) * f / 1024, cardw, cardh, &s);
      if (t >= out)
        v.on = 0, on = 0;
      CHECK_EQ(mx_osd_view(&v), 0);
    } else if (i == cards) {
      struct mx_osd_screen s;
      CHECK_EQ(mx_osd_screen(&s), 0);
      spinner();
      struct mx_osd_image im = {pic, 512, 64, 0, 0, MX_GS_PSM_CT16, 8, 0};
      int ld = mx_osd_load(&im);
      CHECK(ld > 0);
      wait_loaded(ld, &step);
      v = (struct mx_osd_view){1, MX_GS_PSM_CT16, 8, MX_OSD_ALPHA_PIXEL, 0, 3, 4, 0, 0, 0, 64, 64, 0, 0};
      v.x = (u16)((s.vck_w - 64 * 3) / 2), v.y = (u16)((s.lines - 64 * 4) / 2);
      CHECK_EQ(mx_osd_view(&v), 0);
      mx_printf("k108: animation at %u,%u\n", v.x, v.y);
    } else if (i > cards && (i - cards) % 4 == 0) {
      v.cx = (u16)((i - cards) / 4 % 8 * 64);
      CHECK_EQ(mx_osd_view(&v), 0);
    }
    draw(step++);
    fsec++;
    if (mx_count() - tsec >= MX_EE_HZ) {
      mx_printf("k108: %u frames a second\n", fsec);
      tsec = mx_count(), fsec = 0, secs++;
    }
  }
  struct mx_osd_view off = {0};
  CHECK_EQ(mx_osd_view(&off), 0);
  mx_frame_stop();
  mx_printf("k108: %u frames in about %u s\n", frames, secs);
  return t_done("k108");
}
