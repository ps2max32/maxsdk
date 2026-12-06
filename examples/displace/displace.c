/* Displacement mapping on VU1, in 1080i: a free-standing stone wall whose
   stones stand out of it. The wall is flat: 4 x 2, 128 patches of 16 x 16
   points of a height map. VU1 (displace.vsm) moves each point of a patch
   out of the wall by its height times this frame's scale, makes the normal
   of the moved surface from the height's gradient, lights and projects the
   points and sends the patch to the GS as textured triangle strips. So the
   stones are geometry: they hide the joints behind them, and stand out of
   the wall's edges, which the turning wall shows.

   Over it, the fine relief that the points leave out, as in examples/bump:
   a normal map of 256 normals (mkwall.py: the height map less its points'
   heights) whose CLUT the EE lights each frame. VU1 keeps a patch's strips
   and sends them three times: the colour, then the normal map (its CLUT's
   alpha, the relief's share of the light, times the point's light: the
   light of the displaced surface there), then the highlights (the CLUT's
   RGB in the window of the point's own). So the stones are geometry and
   their rough faces are normal mapped.

   The heights (mkwall.py: ambientCG's Bricks113A, CC0) are sampled once at
   the start for each level, 1, 2, 4 or 8 quads along a patch's side (256
   to 16384 triangles; 16, all the points, 65536 triangles, is more than
   VU1 and the GS draw in the strips' time at 1080i), with their
   gradients; the frames send them by reference, the scale (the stones
   growing out of the wall and back) and the light go into VU1's header.

   1080i by beam racing (<mx/hires.h>), as examples/tess: each strip of the
   picture has a record of its own with the patches that reach it.

   Pad: up/down the level, cross the mode (displaced and normal mapped,
   displaced only, normal mapped only: the wall flat, wire), start exits.
   Arguments: s<n> end after n seconds, l<n> the level (1, 2, 4, 8), m<n> a
   fixed mode, h<n> a fixed height (percent), t both fields as
   host:displace.tga at the end, p 576p without beam racing (640 x 576, two
   buffers) for the frame rate, v with vsync there. */

#include <mx/display.h>
#include <mx/draw.h>
#include <mx/hires.h>
#include <mx/hud.h>
#include <mx/mem.h>
#include <mx/mx.h>
#include <mx/pad.h>
#include <mx/pic.h>
#include <mx/video.h>

static u32 W = 1920, H = 540; /* the framebuffer: 1080i's, or 576p's (lowres) */
#define TS 512     /* the colour texture */
#define HM 128     /* the height map: HM x HM points a repeat of the texture */
#define PS 16      /* a patch: PS x PS of them */
#define PX 16      /* patches along the wall */
#define PY 8       /* and up it */
#define WS (PX * PS)
#define HS (PY * PS)
#define PATCHES (PX * PY)
#define UNIT 64.0f /* points per unit of length: the wall is 4 x 2 */
#define SMAX 0.11f /* the stones' height at most */
#define LEVELS 4

extern const u8 displace_vu[], displace_vu_end[];

static const u8 png_wall[] = {
#embed "wall.png"
};

static float sinf_(float a) {
  const float pi = 3.14159265f, tpi = 6.28318531f;
  a -= tpi * (float)(int)(a / tpi);
  if (a > pi)
    a -= tpi;
  if (a < -pi)
    a += tpi;
  float y = 1.27323954f * a - 0.405284735f * a * (a < 0 ? -a : a);
  return 0.225f * (y * (y < 0 ? -y : y) - y) + y;
}
static float cosf_(float a) { return sinf_(a + 1.57079633f); }

/* VU1's data memory (displace.vsm) */
#define HDR_QW 25
#define BUF_BASE 25
#define BUF_OFFSET 86
#define PATCH_HDR 4

union qw {
  float f[4];
  u32 u[4];
  u64 d[2];
};

/* ---- the wall ----------------------------------------------------------------- */

static u8 *cidx, *nidx; /* the colour texture's and the normal map's indices (pinned: sent by DMA) */
static u32 *clut;       /* the colour palette, a CSM1 CLUT */
static float slope[256][2]; /* the normal palette: the relief's slopes along u and v, heights a texel */
static float hgt[HS + 1][WS + 1];

/* per level: the patches' headers (4 qw each) and points (h, du, dv, 0 as
   16-bit integers, a patch's count rounded up to even: whole quadwords) */
static const u32 level_n[LEVELS] = {1, 2, 4, 8};
static union qw *phdr[LEVELS];
static s16 *pts[LEVELS];

static u32 clut_at(u32 i) { return (i & 0xE7u) | (i & 0x08u) << 1 | (i & 0x10u) >> 1; }

static int load_wall(void) {
  struct mx_pic p;
  if (mx_pic_decode(png_wall, sizeof png_wall, &p) != MX_PIC_OK)
    return -1;
  if (p.width != TS || p.height != 2 * TS + 3 + HM * HM / TS) {
    mx_pic_free(&p);
    return -1;
  }
  cidx = mx_dma_alloc(TS * TS);
  nidx = mx_dma_alloc(TS * TS);
  clut = mx_dma_alloc(256 * 4);
  if (!cidx || !nidx || !clut)
    return -1;
  for (u32 i = 0; i < TS * TS; i++)
    cidx[i] = (u8)p.pixels[i], nidx[i] = (u8)p.pixels[TS * TS + i];
  const u32 *t = p.pixels + 2 * TS * TS;
  float gmax = (float)((t[1280] & 0xFF) | (t[1281] & 0xFF) << 8) / 100000.0f;
  for (u32 i = 0; i < 256; i++) {
    clut[clut_at(i)] = (t[3 * i] & 0xFF) | (t[3 * i + 1] & 0xFF) << 8 | (t[3 * i + 2] & 0xFF) << 16 | 0x80u << 24;
    for (int k = 0; k < 2; k++)
      slope[i][k] = (float)((int)(t[768 + 2 * i + (u32)k] & 0xFF) - 128) / 127.0f * gmax;
  }
  const u32 *hm = p.pixels + 2 * TS * TS + 3 * TS;
  /* the wall's points: the map repeated; the heights fall to 0 over the
     last 3 points at the wall's edges, so that it ends in its plane */
  for (int r = 0; r <= HS; r++)
    for (int c = 0; c <= WS; c++) {
      float e = 1;
      int d = r < c ? r : c;
      d = HS - r < d ? HS - r : d;
      d = WS - c < d ? WS - c : d;
      if (d < 3)
        e = (float)d / 3.0f;
      hgt[r][c] = e * (float)(hm[(r % HM) * HM + c % HM] & 0xFF) / 255.0f;
    }
  mx_pic_free(&p);
  mx_dcache_writeback(cidx, TS * TS);
  mx_dcache_writeback(nidx, TS * TS);
  mx_dcache_writeback(clut, 256 * 4);
  return 0;
}

static float hat(int r, int c) {
  r = r < 0 ? 0 : r > HS ? HS : r;
  c = c < 0 ? 0 : c > WS ? WS : c;
  return hgt[r][c];
}

static s16 s16_of(float v) { return (s16)(v > 32767 ? 32767 : v < -32767 ? -32767 : v); }

/* The patches of each level: point (i, j) of patch (px, py) at level n is
   point (py PS + j PS / n, px PS + i PS / n) of the wall; its gradient from
   the points a step of the level away on either side (so that a coarse
   level is lit as coarse as it is) */
static int make_levels(void) {
  for (int l = 0; l < LEVELS; l++) {
    u32 n = level_n[l], k = PS / n, np = (n + 1) * (n + 1), npad = (np + 1) & ~1u;
    phdr[l] = mx_dma_alloc(PATCHES * PATCH_HDR * 16);
    pts[l] = mx_dma_alloc(PATCHES * npad * 8);
    if (!phdr[l] || !pts[l])
      return -1;
    for (int py = 0; py < PY; py++)
      for (int px = 0; px < PX; px++) {
        int p = py * PX + px;
        union qw *hd = phdr[l] + p * PATCH_HDR;
        float step = (float)k / UNIT, tstep = (float)k / HM;
        hd[0] = (union qw){.f = {-2.0f + (float)(px * PS) / UNIT, 1.0f - (float)(py * PS) / UNIT, 0, 0}};
        hd[1] = (union qw){.f = {step, 0, 0, tstep}};
        hd[2] = (union qw){.f = {0, -step, 0, tstep}};
        hd[3] = (union qw){.f = {(float)(px * PS) / HM, (float)(py * PS) / HM, 1, 0}};
        s16 *q = pts[l] + (u32)p * npad * 4;
        for (u32 j = 0; j <= n; j++)
          for (u32 i = 0; i <= n; i++, q += 4) {
            int r = py * PS + (int)(j * k), c = px * PS + (int)(i * k), kk = (int)k;
            float du = (hat(r, c + kk) - hat(r, c - kk)) / (2.0f * step);
            float dv = (hat(r + kk, c) - hat(r - kk, c)) / (2.0f * step);
            q[0] = s16_of(32767.0f * hat(r, c)), q[1] = s16_of(512.0f * du), q[2] = s16_of(512.0f * dv), q[3] = 0;
          }
        if (npad > np)
          q[0] = q[1] = q[2] = q[3] = 0;
      }
    mx_dcache_writeback(phdr[l], PATCHES * PATCH_HDR * 16);
    mx_dcache_writeback(pts[l], PATCHES * npad * 8);
  }
  return 0;
}

/* ---- GS memory and the textures ---------------------------------------------------- */

static u32 tbp_c, tbp_n, cbp_c, cbp_n;

static void upload(u32 tbp, u32 tbw, u32 psm, u32 w, u32 h, const void *data) {
  while (mx_frame_texture(1, tbp, tbw, psm, w, h, data) < 0)
    mx_sleep_us(100);
}

static volatile int sent;
static void lost(void *arg) {
  (void)arg;
  sent = 0;
}

/* ---- the frame ---------------------------------------------------------------- */

enum { MODE_BOTH, MODE_DISPLACED, MODE_NORMALS, MODE_WIRE, MODES };
static const char *const mode_names[MODES] = {"DISPLACED AND NORMAL MAPPED", "DISPLACED ONLY", "NORMAL MAPPED ONLY",
                                              "WIRE"};

/* The light, as in examples/bump: the point's own (VU1) is K_AMB +
   K_KEY max(0, N.L) of a surface without the fine relief, 1.2 at alpha
   255; the normal map's CLUT holds each palette normal's light over that of
   the flat surface (64 = 1) and its highlight. */
#define K_AMB 0.30f
#define K_KEY 1.00f
#define A_ONE (256.0f / 1.2f)
#define SPEC 80.0f
#define SPEC_POW 10
#define DETAIL 0.55f /* the relief's depth, times the stones' height */

static float powi(float x, int p) {
  float r = 1;
  for (; p; p >>= 1, x *= x)
    if (p & 1)
      r *= x;
  return r;
}
static u32 clamp255(float v) { return v >= 255 ? 255 : v <= 0 ? 0 : (u32)v; }

/* the normal map's CLUT for light l and half vector h in the wall's
   tangent space (u, v, its normal) and the relief's depth a (slopes in
   length a length) */
static void light_clut(u32 *cl, const float *l, const float *h, float a) {
  float flat = K_AMB + K_KEY * (l[2] > 0 ? l[2] : 0);
  for (u32 i = 0; i < 256; i++) {
    float nx = -a * slope[i][0], ny = -a * slope[i][1], r = 1.0f / __builtin_sqrtf(nx * nx + ny * ny + 1);
    float nl = (nx * l[0] + ny * l[1] + l[2]) * r, nh = (nx * h[0] + ny * h[1] + h[2]) * r;
    float d = (K_AMB + K_KEY * (nl > 0 ? nl : 0)) / flat * 64.0f;
    u32 sp = clamp255(nh > 0 && nl > -0.1f ? SPEC * powi(nh, SPEC_POW) : 0);
    cl[clut_at(i)] = sp | sp << 8 | (sp * 15 / 16) << 16 | clamp255(d) << 24;
  }
}

/* one CLUT (16 x 16 CT32) into GS memory at block cbp, in the stream */
static void send_clut(u32 cbp, const u32 *cl) {
  u64 *c = mx_frame_direct(5 + 1 + 64);
  c = mx_e_ad_tag(c, 4, 0);
  c = mx_e_ad(c, MX_GS_REG_BITBLTBUF, mx_gs_bitbltbuf(0, 0, 0, cbp, 1, MX_GS_PSM_CT32));
  c = mx_e_ad(c, MX_GS_REG_TRXPOS, mx_gs_trxpos(0, 0, 0, 0, 0));
  c = mx_e_ad(c, MX_GS_REG_TRXREG, mx_gs_trxreg(16, 16));
  c = mx_e_ad(c, MX_GS_REG_TRXDIR, 0);
  c = mx_e_qw(c, mx_giftag(64, 1, -1, MX_GIF_FLG_IMAGE, 0), 0);
  const u64 *s = (const u64 *)cl;
  for (u32 i = 0; i < 64; i++)
    c = mx_e_qw(c, s[2 * i], s[2 * i + 1]);
  mx_frame_commit(c);
}
static u32 clut_mem[MX_HIRES_SLOTS][256] MX_ALIGNED(64);

/* ---- 576p without beam racing (argument p): the frame rate ------------------- */

/* 640 x 576 at 16 bits (on a 16:9 TV: the picture as at 1080i), two
   buffers and a 16-bit Z, the frame pipeline in chain mode (the stream's
   references); vsync off unless argument v: frames as fast as the EE, VU1
   and the GS draw them */
static int lowres;
static struct mx_rt fb[2];
static struct mx_display disp[2];
static u64 dimx0; /* the dither matrix (beam racing: one a field) */

static int lowres_init(int vsync) {
  if (mx_gs_init_video(&mx_video_576p) < 0)
    return -1;
  W = 640, H = 576;
  mx_gs.w = W, mx_gs.h = H, mx_gs.fbw = W / 64;
  u32 pages = mx_rt_pages(W, H, MX_GS_PSM_CT16S), zp = mx_vram_alloc(pages);
  for (int j = 0; j < 2; j++) {
    mx_rt_init(&fb[j], mx_vram_alloc(pages), W, H, MX_GS_PSM_CT16S, zp, MX_GS_PSM_Z16S);
    mx_display_init(&disp[j], &fb[j]);
  }
  mx_gs_displays(disp, 2);
  const u32 bytes = 64 * 1024;
  void *mem = mx_dma_alloc(bytes);
  if (!mem || mx_frame_init_chain(mem, bytes, (void *)0x70002000, 0x2000) < 0)
    return -1;
  mx_frame_vsync(vsync);
  return 0;
}

/* a frame's start: its buffer, cleared (Z to 0); returns the frame's number */
static u32 lowres_begin(void) {
  u32 n = mx_frame_begin_n();
  mx_frame_target(&fb[n & 1], 0);
  u64 *c = mx_frame_direct(1 + 3);
  c = mx_e_ad_tag(c, 3, 1);
  c = mx_e_ad(c, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1));
  c = mx_e_ad(c, MX_GS_REG_DTHE, 1);
  mx_frame_commit(mx_e_ad(c, MX_GS_REG_DIMX, dimx0));
  c = mx_frame_direct(5);
  mx_frame_commit(mx_rt_e_clear(c, &fb[n & 1], 0, 0, 0, 0, 1));
  return n;
}

static void dither(void) {
  static const int bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
  static const int places[16][2] = {{0, 0}, {2, 2}, {2, 1}, {0, 1}, {0, 2}, {1, 3}, {1, 0}, {3, 0},
                                    {3, 3}, {1, 1}, {1, 2}, {3, 2}, {3, 1}, {2, 0}, {2, 3}, {0, 3}};
  static u64 m[16];
  for (int k = 0; k < 16; k++) {
    u64 v = 0;
    for (int r = 0; r < 4; r++)
      for (int c = 0; c < 4; c++)
        v |= (u64)((bayer[(r + places[k][1]) & 3][(c + places[k][0]) & 3] / 2 - 4) & 7) << (16 * r + 4 * c);
    m[k] = v;
  }
  dimx0 = m[0];
  if (!lowres)
    mx_hires_dither(m, 16);
}

static void background(void) {
  u64 *c = mx_frame_direct(1 + 9);
  c = mx_e_ad_tag(c, 9, 1);
  c = mx_e_ad(c, MX_GS_REG_PRIM, mx_gs_prim(MX_GS_PRIM_TRISTRIP, 1, 0, 0, 0, 0, 0, 0, 0));
  static const u32 col[2] = {0x3A3024, 0x0A0806};
  for (u32 k = 0; k < 4; k++) {
    u32 rgb = col[k >> 1];
    c = mx_e_ad(c, MX_GS_REG_RGBAQ, mx_gs_rgbaq(rgb & 0xFF, rgb >> 8 & 0xFF, rgb >> 16, 0x80, 1.0f));
    c = mx_e_ad(c, MX_GS_REG_XYZ2,
                mx_gs_xyz(mx_gs_px(0) + (k & 1 ? W << 4 : 0), mx_gs_py(0) + (k & 2 ? H << 4 : 0), 0));
  }
  mx_frame_commit(c);
}

/* A strip's record: its registers (the main record's HUD changed them),
   after the batches before it are drawn; on: Z greater or equal (the passes
   clear Z to 0), off: Z always. The textures are VU1's: each pass's
   registers are in its header. */
static void strip_regs(int on) {
  u64 *c = mx_frame_reserve(1 + 1 + 4);
  c = mx_e_cnt(c, 1 + 4, mx_vif_flush(), mx_vif_direct(1 + 4));
  c = mx_e_ad_tag(c, 4, 1);
  c = mx_e_ad(c, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, on ? 2 : 1));
  c = mx_e_ad(c, MX_GS_REG_TEX1_1, mx_gs_tex1(0, 0, 1, 1, 0, 0, 0));
  c = mx_e_ad(c, MX_GS_REG_CLAMP_1, mx_gs_clamp(0, 0, 0, 0, 0, 0));
  mx_frame_commit(mx_e_ad(c, MX_GS_REG_TEXFLUSH, 0));
}

static u32 arg(const char *p) {
  u32 v = 0;
  for (; *p >= '0' && *p <= '9'; p++)
    v = v * 10 + (u32)(*p - '0');
  return v;
}

int main(int argc, char **argv) {
  u32 secs = 0;
  int mode = MODE_BOTH, auto_mode = 1, tga = 0, level = 3, fixed_h = -1, vsync = 0;
  for (int a = 1; a < argc; a++) {
    if (argv[a][0] == 's')
      secs = arg(argv[a] + 1);
    if (argv[a][0] == 'l')
      for (int l = 0; l < LEVELS; l++)
        if (level_n[l] == arg(argv[a] + 1))
          level = l;
    if (argv[a][0] == 'm')
      mode = (int)arg(argv[a] + 1) % MODES, auto_mode = 0;
    if (argv[a][0] == 'h')
      fixed_h = (int)arg(argv[a] + 1);
    if (argv[a][0] == 't')
      tga = 1;
    if (argv[a][0] == 'p')
      lowres = 1;
    if (argv[a][0] == 'v')
      vsync = 1;
  }
  u32 t0 = mx_count();
  if (load_wall() < 0 || make_levels() < 0) {
    mx_printf("displace: cannot decode the wall, or no memory\n");
    MX_TEST_END(1);
    return 1;
  }
  mx_printf("displace: wall and levels made in %u ms\n", (mx_count() - t0) / (MX_EE_HZ / 1000));

  const u32 rec_bytes = 4 * 64 * 1024, srec_bytes = MX_HIRES_SLOTS * MX_HIRES_PASSES * 16 * 1024;
  void *rec = lowres ? 0 : mx_dma_alloc(rec_bytes), *srec = lowres ? 0 : mx_dma_alloc(srec_bytes);
  mx_hires_strip_lines(128);
  mx_hires_merge_last(1);
  if (lowres ? lowres_init(vsync) < 0 : !rec || !srec ||
      mx_hires_init(&mx_video_1080i, W, H, MX_GS_PSM_CT16S, rec, rec_bytes, (void *)0x70002000, 0x2000) < 0 ||
      !mx_hires_strip_records(srec, srec_bytes)) {
    mx_printf("displace: no 1080i here, or the framebuffer does not fit\n");
    MX_TEST_END(1);
    return 1;
  }
  if (!lowres)
    mx_hires_ahead(1);
  dither();
  u32 pg_c = mx_vram_alloc(32), pg_n = mx_vram_alloc(32), pg_hud = mx_vram_alloc(4), pg_clut = mx_vram_alloc(1);
  if (pg_c == ~0u || pg_n == ~0u || pg_hud == ~0u || pg_clut == ~0u) {
    mx_printf("displace: the textures do not fit GS memory\n");
    MX_TEST_END(1);
    return 1;
  }
  tbp_c = MX_GS_PAGE(pg_c), tbp_n = MX_GS_PAGE(pg_n), cbp_c = MX_GS_PAGE(pg_clut), cbp_n = cbp_c + 4;
  mx_hud_init(MX_GS_PAGE(pg_hud), H);
  static const struct mx_draw_ops ops = {lost, 0};
  mx_draw_open(&ops);
  int pad = mx_pad_init() >= 0;
  u32 npass = lowres ? 1 : mx_hires_passes(), sh = lowres ? H : mx_hires_strip_height();

  u32 v0 = mx_gs.vsync, vmode = v0, frames = 0, kept = 0;
  for (;;) {
    if (pad) {
      u32 p = mx_pad_pressed(0);
      if (p & MX_PAD_START)
        break;
      if (p & MX_PAD_CROSS)
        mode = (mode + 1) % MODES, auto_mode = 0;
      if ((p & MX_PAD_UP) && level < LEVELS - 1)
        level++;
      if ((p & MX_PAD_DOWN) && level > 0)
        level--;
    }
    u32 now = mx_gs.vsync;
    if (secs && now - v0 >= secs * mx_gs.hz)
      break;
    if (auto_mode && now - vmode >= 9 * mx_gs.hz)
      mode = (mode + 1) % MODES, vmode = now;
    float t = (float)(now - v0) / (float)mx_gs.hz;
    u32 n = level_n[level];

    /* the stones' height: out of the wall, a while out, back in */
    float hs = 0.5f + 0.8f * sinf_(0.2f * t - 0.6f);
    hs = hs < 0 ? 0 : hs > 1 ? 1 : hs;
    if (fixed_h >= 0)
      hs = (float)fixed_h / 100.0f;
    float s = mode == MODE_NORMALS ? 0 : SMAX * hs;

    /* the wall turns from side to side and a little up and down; the
       projection as in examples/tess */
    float ay = 0.72f * sinf_(0.13f * t + 0.5f), ax = 0.16f + 0.1f * sinf_(0.09f * t);
    float cy = cosf_(ay), sy = sinf_(ay), cx = cosf_(ax), sx = sinf_(ax);
    float rot[3][3] = {{cy, 0, sy}, {sx * sy, cx, -sx * cy}, {-cx * sy, sx, cx * cy}};
    const float D = 5.0f, f = 1500.0f, K = 1.6e5f, fx = f * (float)W / 1920.0f, fy = f * (float)H / 1080.0f;
    float m[4][4];
    for (int c = 0; c < 3; c++) {
      float w = -rot[2][c];
      m[c][0] = fx * rot[0][c] + 2048 * w;
      m[c][1] = -fy * rot[1][c] + 2048 * w;
      m[c][2] = 0;
      m[c][3] = w;
    }
    m[3][0] = 2048 * D, m[3][1] = 2048 * D, m[3][2] = K / 16, m[3][3] = D;
    /* the light sweeps over the wall from side to side, low: the stones'
       sides lit on one side, in shade on the other */
    float az = 1.05f * sinf_(0.27f * t), el = 0.42f + 0.22f * sinf_(0.19f * t + 1.0f);
    float lw[3] = {cosf_(el) * sinf_(az), sinf_(el), cosf_(el) * cosf_(az)}, hw[3], l[3], h[3];
    for (int c = 0; c < 3; c++)
      hw[c] = lw[c] + (c == 2);
    float hl = 1.0f / __builtin_sqrtf(hw[0] * hw[0] + hw[1] * hw[1] + hw[2] * hw[2]);
    for (int c = 0; c < 3; c++) {
      l[c] = rot[0][c] * lw[0] + rot[1][c] * lw[1] + rot[2][c] * lw[2];
      h[c] = (rot[0][c] * hw[0] + rot[1][c] * hw[1] + rot[2][c] * hw[2]) * hl;
    }

    u32 slot;
    if (lowres)
      slot = lowres_begin() % MX_HIRES_SLOTS;
    else {
      mx_frame_begin_n();
      mx_hires_clear(0, 0, 0);
      slot = mx_hires_slot();
    }
    if (!sent) {
      upload(tbp_c, TS / 64, MX_GS_PSM_T8, TS, TS, cidx);
      upload(tbp_n, TS / 64, MX_GS_PSM_T8, TS, TS, nidx);
      upload(cbp_c, 1, MX_GS_PSM_CT32, 16, 16, clut);
      sent = 1;
      mx_frame_wait_path3();
    }
    u64 *c = mx_frame_direct(1 + 4);
    c = mx_e_ad_tag(c, 4, 1);
    c = mx_e_ad(c, MX_GS_REG_DTHE, 1);
    c = mx_e_ad(c, MX_GS_REG_COLCLAMP, 1);
    c = mx_e_ad(c, MX_GS_REG_PRMODECONT, 1);
    mx_frame_commit(mx_e_ad(c, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1)));
    background();
    /* the normal map's CLUT of this frame: light and half vector in the
       wall's tangent space (u = x, v = -y, z); the relief's depth follows
       the stones' height (slopes a texel: 256 texels a unit) */
    {
      float lt[3] = {l[0], -l[1], l[2]}, ht[3] = {h[0], -h[1], h[2]};
      u32 *cl = clut_mem[slot];
      light_clut(cl, lt, ht, mode == MODE_DISPLACED ? 0 : DETAIL * SMAX * hs * (TS / 2));
      send_clut(cbp_n, cl);
    }

    /* the program, VIF1's double buffer, the header (main record) */
    c = mx_frame_reserve(2);
    c = mx_e_cnt(c, 0, mx_vif_flush(), mx_vif_nop());
    mx_frame_commit(mx_e_cnt(c, 0, mx_vif_base(BUF_BASE), mx_vif_offset(BUF_OFFSET)));
    mx_frame_mpg(displace_vu, (u32)(displace_vu_end - displace_vu), 0);
    c = mx_frame_reserve(1);
    mx_frame_commit(mx_e_cnt(c, 0, mx_vif_flushe(), mx_vif_stcycl(1, 1)));
    static union qw hdr[HDR_QW] MX_ALIGNED(16);
    u32 prim = mx_gs_prim(mode == MODE_WIRE ? MX_GS_PRIM_LINESTRIP : MX_GS_PRIM_TRISTRIP, 1, 1, 0, 1, 0, 0, 0, 0);
    hdr[0].d[0] = mx_giftag(0, 1, (s32)prim, MX_GIF_FLG_PACKED, 3);
    hdr[0].d[1] = mx_gif_regs3(MX_GIF_REG_ST, MX_GIF_REG_RGBAQ, MX_GIF_REG_XYZ2);
    for (int k = 0; k < 4; k++)
      for (int r = 0; r < 4; r++)
        hdr[1 + k].f[r] = m[k][r];
    hdr[5] = (union qw){.f = {l[0], l[1], l[2], 0}};
    hdr[6] = (union qw){.f = {0, 0, 0, K_KEY * A_ONE}};
    hdr[7] = (union qw){.f = {0, 0, 0, K_AMB * A_ONE}};
    hdr[8] = (union qw){.u = {n, 2 * (n + 1), 0, 0x8000u | 2 * (n + 1)}};
    hdr[9] = (union qw){.f = {h[0], h[1], h[2], 0}};
    hdr[10] = (union qw){.f = {128, 128, 128, 0}};
    hdr[11] = (union qw){.f = {255, 255, 255, 255}};
    hdr[12] = (union qw){.f = {0, 0, s / 32767.0f, 0}};
    hdr[13] = (union qw){.f = {s / 512.0f, 0, 0, 0}};
    hdr[14] = (union qw){.f = {0, -s / 512.0f, 0, 0}};
    hdr[15] = (union qw){.f = {0, 0, 1, 0}};
    /* the passes' registers: 1 the colour (blended as Cs), 2 the normal map
       (Cd As), 3 the highlights (Cs + Cd) */
    {
      const u64 cl = MX_SET(GS_TEX0_CPSM, MX_GS_PSM_CT32) | MX_SET(GS_TEX0_CLD, 1);
      const u64 tex[3] = {
          mx_gs_tex0(tbp_c, TS / 64, MX_GS_PSM_T8, 9, 9, 0, 1) | MX_SET(GS_TEX0_CBP, cbp_c) | cl,
          mx_gs_tex0(tbp_n, TS / 64, MX_GS_PSM_T8, 9, 9, 1, 0) | MX_SET(GS_TEX0_CBP, cbp_n) | cl,
          mx_gs_tex0(tbp_n, TS / 64, MX_GS_PSM_T8, 9, 9, 1, 0) | MX_SET(GS_TEX0_CBP, cbp_n) | cl,
      };
      const u64 alpha[3] = {mx_gs_alpha(0, 2, 2, 2, 128), mx_gs_alpha(1, 2, 0, 2, 0), mx_gs_alpha(0, 2, 2, 1, 128)};
      for (int k = 0; k < 3; k++) {
        u64 *r = hdr[16 + 3 * k].d;
        r = mx_e_ad_tag(r, 2, 1);
        r = mx_e_ad(r, MX_GS_REG_TEX0_1, tex[k]);
        mx_e_ad(r, MX_GS_REG_ALPHA_1, alpha[k]);
      }
    }
    mx_frame_vu1_header(hdr, HDR_QW);

    /* each patch's box on the screen: its corners, in the wall and moved
       out by the height of this frame */
    u32 lo[PATCHES], hi[PATCHES];
    for (int p = 0; p < PATCHES; p++) {
      float x0 = -2.0f + (float)((p % PX) * PS) / UNIT, y0 = 1.0f - (float)((p / PX) * PS) / UNIT;
      float ylo = 1e9f, yhi = -1e9f;
      for (int k = 0; k < 8; k++) {
        float q[3] = {x0 + (k & 1 ? PS / UNIT : 0), y0 - (k & 2 ? PS / UNIT : 0), k & 4 ? s : 0};
        float w = m[0][3] * q[0] + m[1][3] * q[1] + m[2][3] * q[2] + m[3][3];
        float Y = (m[0][1] * q[0] + m[1][1] * q[1] + m[2][1] * q[2] + m[3][1]) / w - (2048 - H / 2);
        ylo = Y < ylo ? Y : ylo, yhi = Y > yhi ? Y : yhi;
      }
      lo[p] = ylo < 0 ? 0 : (u32)ylo / sh, hi[p] = yhi < 0 ? 0 : (u32)yhi / sh;
      hi[p] = hi[p] >= npass ? npass - 1 : hi[p];
    }

    /* the patches, each into the records of the strips it reaches: its
       header and points by reference, then MSCAL */
    u32 np = (n + 1) * (n + 1), npad = (np + 1) & ~1u;
    kept = 0;
    for (u32 k = 0; k < npass; k++) {
      if (!lowres)
        mx_hires_strip((int)k);
      strip_regs(1);
      for (int p = 0; p < PATCHES; p++) {
        if (k < lo[p] || k > hi[p])
          continue;
        kept++;
        const s16 *q = pts[level] + (u32)p * npad * 4;
        c = mx_frame_reserve(1 + 2 + 1);
        c = mx_e_ref(c, phdr[level] + p * PATCH_HDR, PATCH_HDR, 0,
                     mx_vif_unpack(MX_UNPACK_V4_32, 0, PATCH_HDR, MX_UNPACK_FLG));
        /* at most 254 points an UNPACK (its NUM is 8 bits) */
        for (u32 at = 0; at < npad; at += 254) {
          u32 cnt = npad - at < 254 ? npad - at : 254;
          c = mx_e_ref(c, q + 4 * at, cnt / 2, 0, mx_vif_unpack(MX_UNPACK_V4_16, PATCH_HDR + at, cnt, MX_UNPACK_FLG));
        }
        mx_frame_commit(mx_e_cnt(c, 0, 0, mx_vif_mscal(0)));
      }
      strip_regs(0);
    }
    if (!lowres)
      mx_hires_strip(-1);

    char str[120], *e = mx_hud_cat(str, "DISPLACEMENT ON VU1  LEVEL ");
    e = mx_hud_u(e, n);
    e = mx_hud_cat(e, "  ");
    mx_hud_cat(e, mode_names[mode]);
    mx_hud_text(lowres ? 16 : 48, 6, str, 0xFFFFFF, lowres ? 1 : 3);
    e = mx_hud_cat(str, "128 PATCHES OF 16 X 16 HEIGHTS  256 NORMALS  ");
    e = mx_hud_u(e, PATCHES * 2 * n * n);
    e = mx_hud_cat(e, " TRIANGLES  HEIGHT ");
    e = mx_hud_u(e, (u32)(hs * 100.0f + 0.5f));
    mx_hud_cat(e, "%  -  UP/DOWN: LEVEL  X: MODE  START: END");
    mx_hud_text(lowres ? 16 : 48, 206, str, 0xA0A0A0, lowres ? 1 : 2);
    mx_frame_end();
    frames++;
  }
  mx_printf("displace: %u frames, fields %u, passes %u, late %u, over %u, record max %u; level %u: %u triangles, "
            "%u patch batches for %u strips\n",
            frames, mx_hires_stats.fields, mx_hires_stats.passes, mx_hires_stats.late, mx_hires_stats.over,
            mx_hires_stats.rec_max, level_n[level], PATCHES * 2 * level_n[level] * level_n[level], kept, npass);
  if (lowres) {
    u32 v = mx_gs.vsync - v0;
    mx_printf("displace: 576p%s: %u frames in %u.%02u s: %u.%u fps\n", vsync ? ", vsync" : "", frames, v / mx_gs.hz,
              v % mx_gs.hz * 100 / mx_gs.hz, frames * mx_gs.hz / (v ? v : 1),
              frames * mx_gs.hz * 10 / (v ? v : 1) % 10);
  }
  if (tga && !lowres)
    mx_printf("displace: host:displace.tga %d\n", mx_hires_save_tga("host:displace.tga"));
  else
    mx_frame_stop();
  MX_TEST_END(0);
  return 0;
}
