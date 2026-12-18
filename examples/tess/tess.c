/* Tessellation on VU1, in 1080i: Martin Newell's teapot, 32 bicubic Bezier
   patches. The EE sends only the 512 control points (16 a patch); VU1
   (tess.vsm) evaluates each patch at (N + 1) x (N + 1) points, with the
   normal from the patch's derivatives, lights them (diffuse and a
   highlight: porcelain) and projects them, and sends N triangle strips to
   the GS. N goes from 1 to 16 and back by itself: from 1024 to 16384
   triangles a frame, for the same 8 KiB of control points.

   The batches: a header once a frame (matrix, light, N and the Bernstein
   weights for that N, at VU1 address 0), then per patch its 17 quadwords
   into the VIF's double buffer and an MSCAL; VU1 kicks its strips by turns
   from two packets of its own.

   1080i by beam racing (<mx/hires.h>): one 1920 x 540 16-bit framebuffer
   drawn a strip at a time ahead of the beam, both fields (the lower one half
   a line lower), dithered with a matrix that moves every field. Each strip
   has a record of its own with the patches that reach it (a Bezier patch is
   within its control points' hull, so their box on the screen is enough):
   VU1 tessellates a patch only in the passes of the strips it is in.

   Pad: up/down the level, cross the mode (smooth, patches: a colour each,
   flat: the facets, wire: the strips' edges and the control points' net),
   start exits. Without a press the level and mode change by themselves.
   Arguments: s<n> end after n seconds (0: run until start), l<n> a fixed
   level, m<n> a fixed mode, t both fields as host:tess.tga (1920 x 1080) at
   the end, p 576p without beam racing (640 x 576, two buffers) for the frame
   rate, v with vsync there, h tessh.hlsl (the same program in HLSL, as a
   mesh shader) instead of tess.vsm, f<n> the picture at n tenths of a second
   (no motion). */

#include <mx/display.h>
#include <mx/draw.h>
#include <mx/hires.h>
#include <mx/hud.h>
#include <mx/mem.h>
#include <mx/mx.h>
#include <mx/pad.h>
#include <mx/video.h>

#include "teapot.h"
#include "tessh.h"

static u32 W = 1920, H = 540; /* the framebuffer: 1080i's, or 576p's (lowres) */
#define MAX_N 16
#define PATCHES 32

extern const u8 tess_vu[], tess_vu_end[];
extern const u8 tessh_vu[], tessh_vu_end[];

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

/* VU1's data memory (tess.vsm) */
#define HDR_QW 63
#define BUF_BASE 64
#define BUF_OFFSET 24
#define PATCH_QW 17
/* tessh.hlsl has tess.vsm's layout */
_Static_assert(VU_TESSH_M == 1 && VU_TESSH_LIGHT == 5 && VU_TESSH_LEVEL == 8 &&
                   VU_TESSH_HALF_ == 9 && VU_TESSH_B == 12 && VU_TESSH_E == 29 &&
                   VU_TESSH_D == 46 && VU_TESSH_DATA_AT == HDR_QW,
               "tessh.hlsl's uniforms");

union qw {
  float f[4];
  u32 u[4];
  u64 d[2];
};

/* The 32 patches, P[k][l] (k along u, l along v), y up, about 3.5 wide:
   the points' z up made y up (x, z - 1.575, -y) and halved, as freeglut
   does; the patches' rows and columns swapped, so that dP/du x dP/dv points
   out of the teapot. */
static float patch[PATCHES][16][3];

static void make_teapot(void) {
  int n = 0;
  for (int i = 0; i < 10; i++) {
    float p[4][4][3]; /* [row][column] */
    for (int k = 0; k < 16; k++) {
      const float *c = teapot_cp[teapot_patches[i][k]];
      p[k / 4][k % 4][0] = 0.5f * c[0], p[k / 4][k % 4][1] = 0.5f * (c[2] - 1.575f),
                       p[k / 4][k % 4][2] = -0.5f * c[1];
    }
    int copies = i < 6 ? 4 : 2;
    for (int r = 0; r < copies; r++, n++)
      for (int a = 0; a < 4; a++)
        for (int b = 0; b < 4; b++) {
          /* the turned copies: (z, y, -x) a quarter; the mirrored: rows reversed, z negated */
          const float *s = copies == 2 && r ? p[3 - a][b] : p[a][b];
          float x = s[0], y = s[1], z = copies == 2 && r ? -s[2] : s[2];
          for (int q = 0; copies == 4 && q < r; q++) {
            float t = x;
            x = z, z = -t;
          }
          float *d = patch[n][4 * b + a];
          d[0] = x, d[1] = y, d[2] = z;
        }
  }
}

enum { MODE_SMOOTH, MODE_PATCHES, MODE_FLAT, MODE_WIRE, MODES };
static const char *const mode_names[MODES] = {"SMOOTH", "PATCHES", "FLAT", "WIRE"};

/* The header for level n, matrix m (columns), light l and half vector h
   (object space, unit). */
static void make_header(union qw *hd, u32 n, int mode, float m[4][4], const float *l, const float *h) {
  u32 prim = mode == MODE_WIRE ? MX_GS_PRIM_LINESTRIP : MX_GS_PRIM_TRISTRIP;
  hd[0].d[0] = mx_giftag(0, 1, (s32)mx_gs_prim(prim, mode != MODE_FLAT, 0, 0, 0, 0, 0, 0, 0),
                         MX_GIF_FLG_PACKED, 2);
  hd[0].d[1] = mx_gif_regs2(MX_GIF_REG_RGBAQ, MX_GIF_REG_XYZ2);
  for (int c = 0; c < 4; c++)
    for (int r = 0; r < 4; r++)
      hd[1 + c].f[r] = m[c][r];
  hd[5] = (union qw){.f = {l[0], l[1], l[2], 0}};
  hd[6] = (union qw){.f = {0.92f, 0.9f, 0.86f, 0}};
  hd[7] = (union qw){.f = {0.16f, 0.17f, 0.2f, 128}};
  hd[8] = (union qw){.u = {n, 0x8000u | 2 * (n + 1), 0, 0}};
  hd[9] = (union qw){.f = {h[0], h[1], h[2], 0}};
  float sp = mode == MODE_WIRE ? 0 : 230;
  hd[10] = (union qw){.f = {sp, sp, sp * 0.96f, 0}};
  hd[11] = (union qw){.f = {255, 255, 255, 128}};
  for (u32 i = 0; i <= n; i++) {
    float t = (float)i / (float)n, s = 1 - t;
    float *b = hd[12 + i].f;
    b[0] = s * s * s, b[1] = 3 * t * s * s, b[2] = 3 * t * t * s, b[3] = t * t * t;
    /* a little inside the patch for the normals */
    t = t < 0.02f ? 0.02f : t > 0.98f ? 0.98f : t, s = 1 - t;
    float *e = hd[29 + i].f, *d = hd[46 + i].f;
    e[0] = s * s * s, e[1] = 3 * t * s * s, e[2] = 3 * t * t * s, e[3] = t * t * t;
    d[0] = -3 * s * s, d[1] = 3 * s * s - 6 * t * s, d[2] = 6 * t * s - 3 * t * t, d[3] = 3 * t * t;
  }
}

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

/* Bayer's 4 x 4 matrix moved to all 16 places, a place a field, in an order
   that leaves the error at the highest frequencies in time (the shell's
   "noise", apps/mxshell): fine grain instead of a pattern. */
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

/* the background: a gradient, from blue-grey at the top to near black */
static void background(void) {
  u64 *c = mx_frame_direct(1 + 9);
  c = mx_e_ad_tag(c, 9, 1);
  c = mx_e_ad(c, MX_GS_REG_PRIM, mx_gs_prim(MX_GS_PRIM_TRISTRIP, 1, 0, 0, 0, 0, 0, 0, 0));
  static const u32 col[2] = {0x3A2A22, 0x08060A};
  for (u32 k = 0; k < 4; k++) {
    u32 rgb = col[k >> 1];
    c = mx_e_ad(c, MX_GS_REG_RGBAQ, mx_gs_rgbaq(rgb & 0xFF, rgb >> 8 & 0xFF, rgb >> 16, 0x80, 1.0f));
    c = mx_e_ad(c, MX_GS_REG_XYZ2,
                mx_gs_xyz(mx_gs_px(0) + (k & 1 ? W << 4 : 0), mx_gs_py(0) + (k & 2 ? H << 4 : 0), 0));
  }
  mx_frame_commit(c);
}

/* the patches' colours in PATCHES mode (the others: porcelain) */
static const float porcelain[3] = {218, 214, 204};
static void patch_colour(int p, float *c) {
  float h = (float)p * 0.618034f * 6.0f;
  h -= 6.0f * (float)(int)(h / 6.0f);
  float x = 1 - (h - 2.0f * (float)(int)(h / 2.0f) - 1 < 0 ? -(h - 2.0f * (float)(int)(h / 2.0f) - 1)
                                                             : h - 2.0f * (float)(int)(h / 2.0f) - 1);
  float r = 0, g = 0, b = 0;
  int s = (int)h;
  if (s == 0) r = 1, g = x;
  else if (s == 1) r = x, g = 1;
  else if (s == 2) g = 1, b = x;
  else if (s == 3) g = x, b = 1;
  else if (s == 4) r = x, b = 1;
  else r = 1, b = x;
  c[0] = 60 + 150 * r, c[1] = 60 + 150 * g, c[2] = 60 + 150 * b;
}

/* TEST: Z greater or equal (z 1) or always (z 0), after the batches before
   it are drawn (VU1's strips could still be on their way to the GS) */
static void ztest(int z) {
  u64 *c = mx_frame_reserve(3);
  c = mx_e_cnt(c, 2, mx_vif_flush(), mx_vif_direct(2));
  c = mx_e_ad_tag(c, 1, 1);
  mx_frame_commit(mx_e_ad(c, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, z ? 2 : 1)));
}

static u32 arg(const char *p) {
  u32 v = 0;
  for (; *p >= '0' && *p <= '9'; p++)
    v = v * 10 + (u32)(*p - '0');
  return v;
}

int main(int argc, char **argv) {
  u32 secs = 0, level = 0;
  int mode = MODE_SMOOTH, auto_mode = 1, tga = 0, vsync = 0, hlsl = 0, still = -1;
  for (int a = 1; a < argc; a++) {
    if (argv[a][0] == 's')
      secs = arg(argv[a] + 1);
    if (argv[a][0] == 'l')
      level = arg(argv[a] + 1);
    if (argv[a][0] == 'm')
      mode = (int)arg(argv[a] + 1) % MODES, auto_mode = 0;
    if (argv[a][0] == 't')
      tga = 1;
    if (argv[a][0] == 'p')
      lowres = 1;
    if (argv[a][0] == 'v')
      vsync = 1;
    if (argv[a][0] == 'h')
      hlsl = 1;
    if (argv[a][0] == 'f')
      still = (int)arg(argv[a] + 1);
  }
  level = level > MAX_N ? MAX_N : level;
  make_teapot();

  /* the frames' records, and the strips' own (64-byte aligned, not written
     through the EE's cache) */
  const u32 rec_bytes = 4 * 64 * 1024, srec_bytes = MX_HIRES_SLOTS * MX_HIRES_PASSES * 16 * 1024;
  void *rec = lowres ? 0 : mx_dma_alloc(rec_bytes), *srec = lowres ? 0 : mx_dma_alloc(srec_bytes);
  mx_hires_strip_lines(128);
  mx_hires_merge_last(1);
  if (lowres ? lowres_init(vsync) < 0 : !rec || !srec ||
      mx_hires_init(&mx_video_1080i, W, H, MX_GS_PSM_CT16S, rec, rec_bytes, (void *)0x70002000, 0x2000) < 0 ||
      !mx_hires_strip_records(srec, srec_bytes)) {
    mx_printf("tess: no 1080i here, or the framebuffer does not fit\n");
    MX_TEST_END(1);
    return 1;
  }
  if (!lowres)
    mx_hires_ahead(1);
  dither();
  mx_hud_init(MX_GS_PAGE(mx_vram_alloc(4)), H);
  int pad = mx_pad_init() >= 0;
  u32 npass = lowres ? 1 : mx_hires_passes(), sh = lowres ? H : mx_hires_strip_height();

  u32 v0 = mx_gs.vsync, vmode = v0, frames = 0, tris = 0, kept = 0;
  for (;;) {
    if (pad) {
      u32 p = mx_pad_pressed(0);
      if (p & MX_PAD_START)
        break;
      if (p & MX_PAD_CROSS)
        mode = (mode + 1) % MODES, auto_mode = 0;
      if ((p & MX_PAD_UP) && level < MAX_N)
        level = level ? level + 1 : 9;
      if ((p & MX_PAD_DOWN) && level != 1)
        level = level ? level - 1 : 8;
    }
    u32 now = mx_gs.vsync;
    if (secs && now - v0 >= secs * mx_gs.hz)
      break;
    if (auto_mode && now - vmode >= 7 * mx_gs.hz)
      mode = (mode + 1) % MODES, vmode = now;
    float t = still >= 0 ? (float)still / 10.0f : (float)(now - v0) / (float)mx_gs.hz;
    /* the level: up from 1 to 16 and down again, 15 seconds each way */
    u32 n = level;
    if (!n) {
      u32 k = (now - v0) / (mx_gs.hz * 15 / 16) % 30;
      n = k < 15 ? k + 1 : 31 - (k - 14);
      n = n > MAX_N ? MAX_N : n;
    }

    /* the rotation (rows): about the vertical, tipped towards the camera,
       then the projection into the matrix's columns: w = D - z,
       X w = f x + 2048 w, Y w = -f / 2 y + 2048 w (a buffer line is two
       lines of the screen), Z = K / 16 (16-bit Z: K / w below 65536) */
    float ay = 0.45f * t, ax = 0.42f + 0.12f * sinf_(0.3f * t);
    float cy = cosf_(ay), sy = sinf_(ay), cx = cosf_(ax), sx = sinf_(ax);
    float rot[3][3] = {{cy, 0, sy}, {sx * sy, cx, -sx * cy}, {-cx * sy, sx, cx * cy}};
    const float D = 6.0f, f = 1500.0f, K = 2.4e5f, fx = f * (float)W / 1920.0f, fy = f * (float)H / 1080.0f;
    float m[4][4];
    for (int c = 0; c < 3; c++) {
      float w = -rot[2][c];
      m[c][0] = fx * rot[0][c] + 2048 * w;
      m[c][1] = -fy * rot[1][c] + 2048 * w;
      m[c][2] = 0;
      m[c][3] = w;
    }
    m[3][0] = 2048 * D, m[3][1] = 2048 * D, m[3][2] = K / 16, m[3][3] = D;
    /* the light and the half vector (world, the viewer along +z), into
       object space by the rotation's transpose */
    float lw[3] = {0.55f * cosf_(0.5f * t), 0.75f, 0.6f}, hw[3], l[3], h[3];
    float ll = 1.0f / __builtin_sqrtf(lw[0] * lw[0] + lw[1] * lw[1] + lw[2] * lw[2]);
    for (int c = 0; c < 3; c++)
      lw[c] *= ll, hw[c] = lw[c] + (c == 2);
    float hl = 1.0f / __builtin_sqrtf(hw[0] * hw[0] + hw[1] * hw[1] + hw[2] * hw[2]);
    for (int c = 0; c < 3; c++) {
      l[c] = rot[0][c] * lw[0] + rot[1][c] * lw[1] + rot[2][c] * lw[2];
      h[c] = (rot[0][c] * hw[0] + rot[1][c] * hw[1] + rot[2][c] * hw[2]) * hl;
    }

    if (lowres)
      lowres_begin();
    else {
      mx_frame_begin_n();
      mx_hires_clear(0, 0, 0);
    }
    u64 *c = mx_frame_direct(1 + 4);
    c = mx_e_ad_tag(c, 4, 1);
    c = mx_e_ad(c, MX_GS_REG_DTHE, 1);
    c = mx_e_ad(c, MX_GS_REG_COLCLAMP, 1);
    c = mx_e_ad(c, MX_GS_REG_PRMODECONT, 1);
    mx_frame_commit(mx_e_ad(c, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1)));
    background();

    /* the control points on the screen: each patch's box (which strips it
       is in), and the net in WIRE mode */
    static u32 sx_[PATCHES][16], sy_[PATCHES][16];
    u32 lo[PATCHES], hi[PATCHES];
    for (int p = 0; p < PATCHES; p++) {
      float y0 = 1e9f, y1 = -1e9f;
      for (int k = 0; k < 16; k++) {
        const float *q = patch[p][k];
        float w = m[0][3] * q[0] + m[1][3] * q[1] + m[2][3] * q[2] + m[3][3];
        float X = (m[0][0] * q[0] + m[1][0] * q[1] + m[2][0] * q[2] + m[3][0]) / w;
        float Y = (m[0][1] * q[0] + m[1][1] * q[1] + m[2][1] * q[2] + m[3][1]) / w;
        sx_[p][k] = (u32)(X * 16), sy_[p][k] = (u32)(Y * 16);
        Y -= 2048 - H / 2; /* the picture's line */
        y0 = Y < y0 ? Y : y0, y1 = Y > y1 ? Y : y1;
      }
      lo[p] = y0 < 0 ? 0 : (u32)y0 / sh, hi[p] = y1 < 0 ? 0 : (u32)y1 / sh;
      hi[p] = hi[p] >= npass ? npass - 1 : hi[p];
    }
    if (mode == MODE_WIRE)
      for (int p = 0; p < PATCHES; p++)
        for (int d = 0; d < 2; d++) {
          c = mx_frame_direct(1 + 1 + 4 * (1 + 4));
          c = mx_e_ad_tag(c, 1, 0);
          c = mx_e_ad(c, MX_GS_REG_RGBAQ, mx_gs_rgbaq(0x90, 0x78, 0x28, 0x80, 1.0f));
          for (int a = 0; a < 4; a++) {
            c = mx_e_qw(c, mx_giftag(4, a == 3, (s32)mx_gs_prim(MX_GS_PRIM_LINESTRIP, 0, 0, 0, 0, 0, 0, 0, 0),
                                     MX_GIF_FLG_PACKED, 1),
                        mx_gif_regs2(MX_GIF_REG_XYZ2, 0));
            for (int b = 0; b < 4; b++) {
              int k = d ? 4 * b + a : 4 * a + b;
              c = mx_e_w4(c, sx_[p][k], sy_[p][k], 0, 0);
            }
          }
          mx_frame_commit(c);
        }

    /* the program (unless resident), VIF1's double buffer, the header: in
       the main record, before the strips' own */
    c = mx_frame_reserve(2);
    c = mx_e_cnt(c, 0, mx_vif_flush(), mx_vif_nop());
    mx_frame_commit(mx_e_cnt(c, 0, mx_vif_base(BUF_BASE), mx_vif_offset(BUF_OFFSET)));
    if (hlsl)
      mx_frame_mpg(tessh_vu, (u32)(tessh_vu_end - tessh_vu), 0);
    else
      mx_frame_mpg(tess_vu, (u32)(tess_vu_end - tess_vu), 0);
    c = mx_frame_reserve(1);
    mx_frame_commit(mx_e_cnt(c, 0, mx_vif_flushe(), mx_vif_stcycl(1, 1)));
    static union qw hdr[HDR_QW] MX_ALIGNED(16);
    make_header(hdr, n, mode, m, l, h);
    mx_frame_vu1_header(hdr, HDR_QW);

    /* the patches, each into the records of the strips it reaches */
    /* the strips' records play after the main one (and its HUD): each sets
       its Z test (greater or equal passes: the passes clear Z to 0) and
       puts it back */
    kept = 0;
    for (u32 k = 0; k < npass; k++) {
      if (!lowres)
        mx_hires_strip((int)k);
      ztest(1);
      for (int p = 0; p < PATCHES; p++) {
        if (k < lo[p] || k > hi[p])
          continue;
        kept++;
        c = mx_frame_reserve(1 + PATCH_QW + 1);
        c = mx_e_cnt(c, PATCH_QW, 0, mx_vif_unpack(MX_UNPACK_V4_32, 0, PATCH_QW, MX_UNPACK_FLG));
        union qw q = {.f = {porcelain[0], porcelain[1], porcelain[2], 1}};
        if (mode == MODE_PATCHES)
          patch_colour(p, q.f);
        c = mx_e_qw(c, q.d[0], q.d[1]);
        for (int j = 0; j < 16; j++) {
          q = (union qw){.f = {patch[p][j][0], patch[p][j][1], patch[p][j][2], 1}};
          c = mx_e_qw(c, q.d[0], q.d[1]);
        }
        mx_frame_commit(mx_e_cnt(c, 0, 0, mx_vif_mscal(hlsl ? VU_TESSH_ENTRY : 0)));
      }
      ztest(0);
    }
    if (!lowres)
      mx_hires_strip(-1);
    tris = PATCHES * 2 * n * n;

    char s[96], *e = mx_hud_cat(s, hlsl ? "TESSELLATION ON VU1 (HLSL)  LEVEL "
                                        : "TESSELLATION ON VU1  LEVEL ");
    e = mx_hud_u(e, n);
    e = mx_hud_cat(e, "  ");
    mx_hud_cat(e, mode_names[mode]);
    mx_hud_text(lowres ? 16 : 48, 6, s, 0xFFFFFF, lowres ? 1 : 3);
    e = mx_hud_cat(s, "32 BEZIER PATCHES  512 CONTROL POINTS IN  ");
    e = mx_hud_u(e, tris);
    mx_hud_cat(e, " TRIANGLES OUT  -  UP/DOWN: LEVEL  X: MODE  START: END");
    mx_hud_text(lowres ? 16 : 48, 206, s, 0xA0A0A0, lowres ? 1 : 2);
    mx_frame_end();
    frames++;
  }
  mx_printf("tess: %u frames, fields %u, passes %u, late %u, over %u; last level %u: %u triangles, "
            "%u patch batches for %u strips\n",
            frames, mx_hires_stats.fields, mx_hires_stats.passes, mx_hires_stats.late, mx_hires_stats.over,
            level, tris, kept, npass);
  if (lowres) {
    u32 v = mx_gs.vsync - v0;
    mx_printf("tess: 576p%s: %u frames in %u.%02u s: %u.%u fps\n", vsync ? ", vsync" : "", frames, v / mx_gs.hz,
              v % mx_gs.hz * 100 / mx_gs.hz, frames * mx_gs.hz / (v ? v : 1),
              frames * mx_gs.hz * 10 / (v ? v : 1) % 10);
  }
  if (tga && !lowres)
    mx_printf("tess: host:tess.tga %d\n", mx_hires_save_tga("host:tess.tga"));
  else
    mx_frame_stop();
  MX_TEST_END(0);
  return 0;
}
