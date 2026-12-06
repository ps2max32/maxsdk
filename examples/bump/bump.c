/* Per-pixel bump mapping on the GS, which has no per-pixel lighting, in
   1080i: a cube of stone, cobbles and steel tread plate, turning slowly, lit
   by a light that moves in front of it. Every texel has its own light and
   highlight.

   The trick: a normal map as an 8-bit indexed texture (PSMT8). Its 256
   indices name 256 normals (the material's normal palette: 256 clusters of
   the normals of its map, made by mkmat.py); every texel holds the index of
   the one nearest to its own normal. Each frame the EE lights the 256
   palette normals of each visible face (in the face's tangent space) and
   writes the results into that face's CLUT: alpha = ambient + diffuse
   (N.L), RGB = the highlight ((N.H)^p). The GS looks the CLUT up per texel,
   and bilinear filtering blends the looked-up colours, so the light moves
   smoothly over the stones. The colour texture is 8-bit too (256 colours
   of its own palette), so all three materials fit GS memory at 512 x 512.

   Each face is a grid of 8 x 8 quads, drawn three times:
     1. the colour texture:                                Cd = albedo
     2. the normal map with the CLUT, MODULATE by the vertex alpha (the
        light's fall-off with distance), ALPHA (Cd-0)*As:  Cd = albedo * light
     3. the same, MODULATE by the vertex colour (the highlight's fall-off),
        ALPHA (Cs-0)*FIX+Cd:                               Cd += highlight
   The CLUTs (1 KiB a face) go into the frame stream each frame.

   1080i by beam racing (<mx/hires.h>): one 1920 x 540 16-bit framebuffer
   drawn a strip at a time ahead of the beam, both fields (the lower one half
   a line lower), dithered with a matrix that moves every field.

   The materials are ambientCG's (CC0, https://ambientcg.com): Bricks113A,
   PavingStones138, DiamondPlate008C; mkmat.py made the PNGs.

   Pad: cross cycles the modes (bump, flat: one normal for the whole face,
   light only: no colour texture), start exits; without a press the modes
   change by themselves. Arguments: s<n> end after n seconds (0: run until
   start), m<n> a fixed mode, t both fields as host:bump.tga (1920 x 1080)
   at the end, p 576p without beam racing (640 x 576, two buffers) for the
   frame rate, v with vsync there. */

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
#define TS 512 /* texture size */
#define TW 9   /* log2 */
#define G 8    /* quads along a face's edge */
#define F 1500.0f /* focal length, pixels of the 1080-line screen */

static const u8 png_stone[] = {
#embed "stone.png"
};
static const u8 png_cobbles[] = {
#embed "cobbles.png"
};
static const u8 png_plate[] = {
#embed "plate.png"
};

/* ---- a little maths ----------------------------------------------------------- */

static float sinf_(float a) {
  /* to [-pi, pi], then a parabola with a correction (error < 0.001) */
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

struct v3 {
  float x, y, z;
};
static struct v3 v3(float x, float y, float z) { return (struct v3){x, y, z}; }
static float dot(struct v3 a, struct v3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static struct v3 add(struct v3 a, struct v3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static struct v3 sub(struct v3 a, struct v3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static struct v3 scale(struct v3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static struct v3 norm(struct v3 a) { return scale(a, 1.0f / __builtin_sqrtf(dot(a, a))); }

/* rotation: rows */
struct m3 {
  struct v3 r[3];
};
static struct v3 mul(const struct m3 *m, struct v3 v) {
  return v3(dot(m->r[0], v), dot(m->r[1], v), dot(m->r[2], v));
}

static u32 f2u(float f) {
  union {
    float f;
    u32 u;
  } c = {f};
  return c.u;
}

/* ---- the materials ------------------------------------------------------------ */

struct mat {
  const u8 *png;
  u32 bytes;
  float spec;   /* the highlight's strength (0-255) */
  int power;    /* and exponent */
  u32 spec_rgb; /* its colour, 0xBBGGRR at 255 */
  /* pinned memory (sent by DMA): the colour and normal indices, the colour CLUT */
  u8 *cidx, *nidx;
  u32 *cclut;
  struct v3 pal[256]; /* the normal palette */
  u32 tbp_c, tbp_n, cbp_c;
};
static struct mat mats[3] = {
    {.png = png_stone, .bytes = sizeof png_stone, .spec = 110, .power = 12, .spec_rgb = 0xE8F4FF},
    {.png = png_cobbles, .bytes = sizeof png_cobbles, .spec = 120, .power = 14, .spec_rgb = 0xE8F4FF},
    {.png = png_plate, .bytes = sizeof png_plate, .spec = 255, .power = 24, .spec_rgb = 0xFFF4E8},
};

/* A CLUT index's place in a CSM1 CLUT of 256 colours: entries 8-15 and
   16-23 of every 32 swapped (GS manual, CLUT buffer). */
static u32 clut_at(u32 i) { return (i & 0xE7u) | (i & 0x08u) << 1 | (i & 0x10u) >> 1; }

/* The PNG (mkmat.py): TS lines of colour indices, TS of normal indices, 4
   of the palettes; the grey value of each pixel is a byte. */
static int load_mat(struct mat *m) {
  struct mx_pic p;
  if (mx_pic_decode(m->png, m->bytes, &p) != MX_PIC_OK)
    return -1;
  if (p.width != TS || p.height != 2 * TS + 4) {
    mx_pic_free(&p);
    return -1;
  }
  m->cidx = mx_dma_alloc(TS * TS);
  m->nidx = mx_dma_alloc(TS * TS);
  m->cclut = mx_dma_alloc(256 * 4);
  if (!m->cidx || !m->nidx || !m->cclut)
    return -1;
  for (u32 i = 0; i < TS * TS; i++) {
    m->cidx[i] = (u8)p.pixels[i];
    m->nidx[i] = (u8)p.pixels[TS * TS + i];
  }
  const u32 *t = p.pixels + 2 * TS * TS;
  for (u32 i = 0; i < 256; i++) {
    u32 r = t[3 * i] & 0xFF, g = t[3 * i + 1] & 0xFF, b = t[3 * i + 2] & 0xFF;
    m->cclut[clut_at(i)] = r | g << 8 | b << 16 | 0x80u << 24;
    const u32 *n = t + 768 + 3 * i;
    m->pal[i] = norm(v3((float)(n[0] & 0xFF) / 127.5f - 1, (float)(n[1] & 0xFF) / 127.5f - 1,
                        (float)(n[2] & 0xFF) / 127.5f - 1));
  }
  mx_pic_free(&p);
  mx_dcache_writeback(m->cidx, TS * TS);
  mx_dcache_writeback(m->nidx, TS * TS);
  mx_dcache_writeback(m->cclut, 256 * 4);
  return 0;
}

/* the light's glow: 32 x 32, white, alpha falling off from the centre */
#define GLOW 32
static u32 glow[GLOW * GLOW] MX_ALIGNED(64) MX_FAST_BSS;

static void make_glow(void) {
  for (int y = 0; y < GLOW; y++)
    for (int x = 0; x < GLOW; x++) {
      float dx = ((float)x + 0.5f - GLOW / 2) / (GLOW / 2), dy = ((float)y + 0.5f - GLOW / 2) / (GLOW / 2);
      float r = __builtin_sqrtf(dx * dx + dy * dy), a = r >= 1 ? 0 : (1 - r) * (1 - r);
      a = a * 0.75f + (r < 0.25f ? (0.25f - r) * 2.0f : 0);
      u32 v = (u32)(a * 128);
      glow[y * GLOW + x] = 0xFFFFFFu | (v > 128 ? 128 : v) << 24;
    }
  mx_dcache_writeback(glow, sizeof glow);
}

/* GS memory, 64-word blocks: the HUD's font (4 pages), per material its
   colour and normal maps (32 pages each), the CLUTs and the glow */
static u32 tbp_hud, cbp_face, tbp_glow;

static void upload(u32 tbp, u32 tbw, u32 psm, u32 w, u32 h, const void *data) {
  while (mx_frame_texture(1, tbp, tbw, psm, w, h, data) < 0)
    mx_sleep_us(100);
}

/* all of it again: at the start, and when another process had the graphics */
static volatile int sent;
static void lost(void *arg) {
  (void)arg;
  sent = 0;
}
static void send_textures(void) {
  for (int k = 0; k < 3; k++) {
    upload(mats[k].tbp_c, TS / 64, MX_GS_PSM_T8, TS, TS, mats[k].cidx);
    upload(mats[k].tbp_n, TS / 64, MX_GS_PSM_T8, TS, TS, mats[k].nidx);
    upload(mats[k].cbp_c, 1, MX_GS_PSM_CT32, 16, 16, mats[k].cclut);
  }
  upload(tbp_glow, 1, MX_GS_PSM_CT32, GLOW, GLOW, glow);
  sent = 1;
}

/* ---- dithering into 16 bits ------------------------------------------------------ */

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

/* ---- the cube ----------------------------------------------------------------- */

struct face {
  struct v3 n, t, b; /* outward normal, texture u and v directions */
};
/* opposite faces share a material: face i has material i / 2 */
static const struct face faces[6] = {
    {{0, 0, 1}, {1, 0, 0}, {0, -1, 0}},  {{0, 0, -1}, {-1, 0, 0}, {0, -1, 0}},
    {{1, 0, 0}, {0, 0, -1}, {0, -1, 0}}, {{-1, 0, 0}, {0, 0, 1}, {0, -1, 0}},
    {{0, 1, 0}, {1, 0, 0}, {0, 0, 1}},   {{0, -1, 0}, {1, 0, 0}, {0, 0, -1}},
};

enum { MODE_BUMP, MODE_FLAT, MODE_LIGHT, MODES };
static const char *const mode_names[MODES] = {"BUMP MAPPED", "FLAT", "LIGHT ONLY"};

static float powi(float x, int p) {
  float r = 1;
  for (; p; p >>= 1, x *= x)
    if (p & 1)
      r *= x;
  return r;
}

static u32 clamp255(float v) { return v >= 255 ? 255 : v <= 0 ? 0 : (u32)v; }

/* The light: a point light (the key) moving in front of the cube, a dim
   fill from the left below and light from the sky above (more from above
   than from below). Per face, the light is split in two:
   - the vertices carry the light of a flat face (the key's direction and
     fall-off at that vertex, the fill, the sky): smooth over the face, with
     the pool of light round the point nearest the key;
   - the face's CLUT carries what the relief does to it: per palette normal,
     its light over that of the flat face, both lit from the face's centre.
   The GS multiplies the two (MODULATE of the alphas), so each texel has the
   flat light of its place times its normal's share. */
#define K_AMB 0.30f  /* the sky, from straight above (0.6 of it from below) */
#define K_KEY 1.00f
#define K_FILL 0.22f
static const struct v3 up = {0, 1, 0}, fill_dir = {-0.62f, -0.35f, 0.70f};

static float light_at(struct v3 n, struct v3 l, struct v3 u, struct v3 f, float key) {
  float nl = dot(n, l), nf = dot(n, f);
  return K_AMB * (0.8f + 0.2f * dot(n, u)) + K_KEY * key * (nl > 0 ? nl : 0) + K_FILL * (nf > 0 ? nf : 0);
}

/* The CLUT of a face of material m, in its tangent space: l the direction
   to the key from the face's centre, u up, f towards the fill, h the half
   vector at the face's mirror point (hl 0: the key is behind the face).
   Alpha: the normal's light over the flat face's, 64 = 1 (up to 4); RGB:
   the highlight. */
static void light_clut(u32 *clut, const struct mat *m, struct v3 l, struct v3 u, struct v3 f, struct v3 h,
                       int lit, int flat) {
  float sr = (float)(m->spec_rgb & 0xFF) / 255.0f, sg = (float)(m->spec_rgb >> 8 & 0xFF) / 255.0f,
        sb = (float)(m->spec_rgb >> 16) / 255.0f;
  float base = 64.0f / light_at(v3(0, 0, 1), l, u, f, 1);
  for (u32 i = 0; i < 256; i++) {
    struct v3 n = flat ? v3(0, 0, 1) : m->pal[i];
    float nh = dot(n, h), d = light_at(n, l, u, f, 1) * base;
    float s = lit && nh > 0 && dot(n, l) > -0.2f ? m->spec * powi(nh, m->power) : 0;
    clut[clut_at(i)] = clamp255(s * sr) | clamp255(s * sg) << 8 | clamp255(s * sb) << 16 | clamp255(d) << 24;
  }
}

/* One CLUT (16 x 16 CT32) into GS memory at block cbp, in the stream. */
static void send_clut(u32 cbp, const u32 *clut) {
  u64 *c = mx_frame_direct(5 + 1 + 64);
  c = mx_e_ad_tag(c, 4, 0);
  c = mx_e_ad(c, MX_GS_REG_BITBLTBUF, mx_gs_bitbltbuf(0, 0, 0, cbp, 1, MX_GS_PSM_CT32));
  c = mx_e_ad(c, MX_GS_REG_TRXPOS, mx_gs_trxpos(0, 0, 0, 0, 0));
  c = mx_e_ad(c, MX_GS_REG_TRXREG, mx_gs_trxreg(16, 16));
  c = mx_e_ad(c, MX_GS_REG_TRXDIR, 0);
  c = mx_e_qw(c, mx_giftag(64, 1, -1, MX_GIF_FLG_IMAGE, 0), 0);
  const u64 *s = (const u64 *)clut;
  for (u32 i = 0; i < 64; i++)
    c = mx_e_qw(c, s[2 * i], s[2 * i + 1]);
  mx_frame_commit(c);
}

/* a grid vertex: the PACKED ST (s q, t q, q), its colours and XYZ2 */
struct vert {
  float s, t, q;
  u32 diff, spec; /* the flat face's light (256 = 1.2) and the highlight's window (128 = 1) */
  u32 x, y;
};

static const struct v3 eye = {0, 0, 5.4f};

static void project(struct v3 p, u32 *x, u32 *y, float *q) {
  float z = eye.z - p.z;
  *q = 1.0f / z;
  *x = mx_gs_px(0) + (u32)(((float)W / 2 + F * (float)W / 1920.0f * p.x * *q) * 16.0f);
  *y = mx_gs_py(0) + (u32)(((float)H / 2 - F * (float)H / 1080.0f * p.y * *q) * 16.0f);
}

/* The face's grid, in three passes */
static void draw_face(struct vert v[G + 1][G + 1], const struct mat *m, u32 cbp, int mode) {
  const u64 tex1 = mx_gs_tex1(0, 0, 1, 1, 0, 0, 0); /* bilinear */
  const u64 clut = MX_SET(GS_TEX0_CPSM, MX_GS_PSM_CT32) | MX_SET(GS_TEX0_CLD, 1);
  for (int pass = 1; pass <= 3; pass++) {
    int tex = pass > 1 || mode != MODE_LIGHT;
    u64 *c = mx_frame_direct(1 + 4);
    c = mx_e_ad_tag(c, 4, 1);
    c = mx_e_ad(c, MX_GS_REG_TEX1_1, tex1);
    c = mx_e_ad(c, MX_GS_REG_CLAMP_1, mx_gs_clamp(0, 0, 0, 0, 0, 0)); /* repeat */
    /* pass 1 DECAL (the colour), passes 2 and 3 MODULATE (the fall-off) */
    c = mx_e_ad(c, MX_GS_REG_TEX0_1,
                pass == 1 ? mx_gs_tex0(m->tbp_c, TS / 64, MX_GS_PSM_T8, TW, TW, 0, 1) | MX_SET(GS_TEX0_CBP, m->cbp_c) | clut
                          : mx_gs_tex0(m->tbp_n, TS / 64, MX_GS_PSM_T8, TW, TW, 1, 0) | MX_SET(GS_TEX0_CBP, cbp) | clut);
    mx_frame_commit(mx_e_ad(c, MX_GS_REG_ALPHA_1, pass == 2 ? mx_gs_alpha(1, 2, 0, 2, 0)      /* Cd * As */
                                                             : mx_gs_alpha(0, 2, 2, 1, 128))); /* Cs + Cd */
    const s32 prim = (s32)mx_gs_prim(MX_GS_PRIM_TRISTRIP, 1, tex, 0, pass > 1, 0, 0, 0, 0);
    for (int i = 0; i < G; i++) {
      c = mx_frame_direct(1 + 2 * (G + 1) * 3);
      c = mx_e_qw(c, mx_giftag(2 * (G + 1), 1, prim, MX_GIF_FLG_PACKED, 3),
                  mx_gif_regs3(MX_GIF_REG_ST, MX_GIF_REG_RGBAQ, MX_GIF_REG_XYZ2));
      for (int j = 0; j <= G; j++)
        for (int r = i; r <= i + 1; r++) {
          const struct vert *p = &v[r][j];
          u32 rgb = pass == 1 ? 0xA0 : pass == 2 ? 0x80 : p->spec, a = pass == 2 ? p->diff : 0x80;
          c = mx_e_w4(c, f2u(p->s), f2u(p->t), f2u(p->q), 0);
          c = mx_e_w4(c, rgb, rgb, rgb, a);
          c = mx_e_w4(c, p->x, p->y, 0, 0);
        }
      mx_frame_commit(c);
    }
  }
}

static void draw_glow(struct v3 p) {
  u32 x, y;
  float q;
  project(p, &x, &y, &q);
  /* pixels * 16, of the 1080-line screen made the buffer's */
  u32 r = (u32)(220.0f * (float)W / 1920.0f * q * 16.0f), ry = (u32)(220.0f * (float)H / 1080.0f * q * 16.0f);
  u64 *c = mx_frame_direct(1 + 11);
  c = mx_e_ad_tag(c, 11, 1);
  /* only the pixels it lights: a blend over the 16-bit picture rounds what
     is there down a little, which would show the sprite's square */
  c = mx_e_ad(c, MX_GS_REG_TEST_1, mx_gs_test(1, 6, 0, 0, 0, 0, 1, 1)); /* alpha > 0 */
  c = mx_e_ad(c, MX_GS_REG_TEX0_1, mx_gs_tex0(tbp_glow, 1, MX_GS_PSM_CT32, 5, 5, 1, 0));
  c = mx_e_ad(c, MX_GS_REG_TEX1_1, mx_gs_tex1(0, 0, 1, 1, 0, 0, 0));
  c = mx_e_ad(c, MX_GS_REG_ALPHA_1, mx_gs_alpha(0, 2, 0, 1, 0)); /* Cs * As + Cd */
  c = mx_e_ad(c, MX_GS_REG_PRIM, mx_gs_prim(MX_GS_PRIM_SPRITE, 0, 1, 0, 1, 0, 1, 0, 0));
  c = mx_e_ad(c, MX_GS_REG_RGBAQ, mx_gs_rgbaq(0x80, 0x74, 0x60, 0x80, 1.0f));
  c = mx_e_ad(c, MX_GS_REG_UV, mx_gs_uv(0, 0));
  c = mx_e_ad(c, MX_GS_REG_XYZ2, mx_gs_xyz(x - r, y - ry, 0));
  c = mx_e_ad(c, MX_GS_REG_UV, mx_gs_uv(GLOW << 4, GLOW << 4));
  c = mx_e_ad(c, MX_GS_REG_XYZ2, mx_gs_xyz(x + r, y + ry, 0));
  mx_frame_commit(mx_e_ad(c, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1)));
}

/* the background: a gradient, from warm grey at the top to near black */
static void background(void) {
  u64 *c = mx_frame_direct(1 + 9);
  c = mx_e_ad_tag(c, 9, 1);
  c = mx_e_ad(c, MX_GS_REG_PRIM, mx_gs_prim(MX_GS_PRIM_TRISTRIP, 1, 0, 0, 0, 0, 0, 0, 0));
  static const u32 col[2] = {0x2A2620, 0x060605};
  for (u32 k = 0; k < 4; k++) {
    u32 rgb = col[k >> 1];
    c = mx_e_ad(c, MX_GS_REG_RGBAQ, mx_gs_rgbaq(rgb & 0xFF, rgb >> 8 & 0xFF, rgb >> 16, 0x80, 1.0f));
    c = mx_e_ad(c, MX_GS_REG_XYZ2,
                mx_gs_xyz(mx_gs_px(0) + (k & 1 ? W << 4 : 0), mx_gs_py(0) + (k & 2 ? H << 4 : 0), 0));
  }
  mx_frame_commit(c);
}

/* the faces' CLUTs: per record, as a record is played until a later one replaces it */
static u32 clut_mem[MX_HIRES_SLOTS][6][256] MX_ALIGNED(64);

static u32 arg(const char *p) {
  u32 v = 0;
  for (; *p >= '0' && *p <= '9'; p++)
    v = v * 10 + (u32)(*p - '0');
  return v;
}

int main(int argc, char **argv) {
  u32 secs = 0;
  int mode = MODE_BUMP, auto_mode = 1, tga = 0, vsync = 0;
  for (int a = 1; a < argc; a++) {
    if (argv[a][0] == 's')
      secs = arg(argv[a] + 1);
    if (argv[a][0] == 'm')
      mode = (int)arg(argv[a] + 1) % MODES, auto_mode = 0;
    if (argv[a][0] == 't')
      tga = 1;
    if (argv[a][0] == 'p')
      lowres = 1;
    if (argv[a][0] == 'v')
      vsync = 1;
  }

  u32 t0 = mx_count();
  for (int k = 0; k < 3; k++)
    if (load_mat(&mats[k]) < 0) {
      mx_printf("bump: material %d: cannot decode it, or no memory\n", k);
      MX_TEST_END(1);
      return 1;
    }
  make_glow();
  mx_printf("bump: materials decoded in %u ms\n", (mx_count() - t0) / (MX_EE_HZ / 1000));

  /* the frames' records (64-byte aligned, not written through the EE's cache) */
  const u32 rec_bytes = 4 * 128 * 1024;
  void *rec = lowres ? 0 : mx_dma_alloc(rec_bytes);
  if (lowres ? lowres_init(vsync) < 0 : !rec || mx_hires_init(&mx_video_1080i, W, H, MX_GS_PSM_CT16S, rec, rec_bytes, (void *)0x70002000, 0x2000) < 0) {
    mx_printf("bump: no 1080i here, or the framebuffer does not fit\n");
    MX_TEST_END(1);
    return 1;
  }
  if (!lowres)
    mx_hires_ahead(1);
  dither();
  /* GS memory: the pages beam racing leaves free (below the framebuffer, and
     after it) */
  u32 pg[3 * 2 + 2];
  static const u32 want[3 * 2 + 2] = {32, 32, 32, 32, 32, 32, 4, 3};
  for (int k = 0; k < 3 * 2 + 2; k++)
    if ((pg[k] = mx_vram_alloc(want[k])) == ~0u) {
      mx_printf("bump: the textures do not fit GS memory\n");
      MX_TEST_END(1);
      return 1;
    }
  for (int k = 0; k < 3; k++) {
    mats[k].tbp_c = MX_GS_PAGE(pg[2 * k]);
    mats[k].tbp_n = MX_GS_PAGE(pg[2 * k + 1]);
  }
  tbp_hud = MX_GS_PAGE(pg[6]);
  /* CLUTs (4 blocks each: the materials' colours, the faces' light), then the glow */
  u32 cbp = MX_GS_PAGE(pg[7]);
  for (int k = 0; k < 3; k++)
    mats[k].cbp_c = cbp + 4 * (u32)k;
  cbp_face = cbp + 12;
  tbp_glow = cbp + 2 * 32;
  mx_hud_init(tbp_hud, H);
  static const struct mx_draw_ops ops = {lost, 0};
  mx_draw_open(&ops);
  int pad = mx_pad_init() >= 0;

  static struct vert grid[G + 1][G + 1];
  u32 v0 = mx_gs.vsync, vmode = v0, frames = 0;
  for (;;) {
    if (pad) {
      u32 p = mx_pad_pressed(0);
      if (p & MX_PAD_START)
        break;
      if (p & MX_PAD_CROSS)
        mode = (mode + 1) % MODES, auto_mode = 0;
    }
    u32 now = mx_gs.vsync;
    if (secs && now - v0 >= secs * mx_gs.hz)
      break;
    if (auto_mode && now - vmode >= 8 * mx_gs.hz)
      mode = (mode + 1) % MODES, vmode = now;
    float t = (float)(now - v0) / (float)mx_gs.hz;

    /* the cube's rotation (object to world), the light circling it */
    float ay = 0.6f + 0.22f * t, ax = 0.5f + 0.3f * sinf_(0.17f * t);
    float cy = cosf_(ay), sy = sinf_(ay), cx = cosf_(ax), sx = sinf_(ax);
    struct m3 rot = {{v3(cy, 0, sy), v3(sx * sy, cx, -sx * cy), v3(-cx * sy, sx, cx * cy)}};
    /* the light circles above the cube, from side to side and from high
       over it to the height of its middle, 2.5 from its centre: where the
       faces turned to the eye can mirror it (a highlight on a face a
       quarter of the time) and where it grazes them */
    float la = 1.6f * sinf_(0.45f * t), le = 0.9f + 0.7f * sinf_(0.29f * t + 0.8f);
    struct v3 lpos = scale(v3(sinf_(la) * cosf_(le), sinf_(le), cosf_(la) * cosf_(le)), 2.5f);

    u32 slot;
    if (lowres)
      slot = lowres_begin() % MX_HIRES_SLOTS;
    else {
      mx_frame_begin_n();
      mx_hires_clear(0, 0, 0);
      slot = mx_hires_slot();
    }
    if (!sent) {
      send_textures();
      mx_frame_wait_path3();
    }
    u64 *c = mx_frame_direct(1 + 4);
    c = mx_e_ad_tag(c, 4, 1);
    c = mx_e_ad(c, MX_GS_REG_DTHE, 1);
    c = mx_e_ad(c, MX_GS_REG_COLCLAMP, 1);
    c = mx_e_ad(c, MX_GS_REG_PRMODECONT, 1);
    mx_frame_commit(mx_e_ad(c, MX_GS_REG_TEST_1, mx_gs_test(0, 0, 0, 0, 0, 0, 1, 1)));
    background();

    int behind = lpos.z < 0;
    if (behind)
      draw_glow(lpos);
    for (int i = 0; i < 6; i++) {
      struct v3 n = mul(&rot, faces[i].n), tt = mul(&rot, faces[i].t), b = mul(&rot, faces[i].b);
      struct v3 centre = n; /* the cube is 2 wide around the origin */
      if (dot(n, sub(eye, centre)) <= 0)
        continue;
      const struct mat *m = &mats[i / 2];
      /* tangent space */
#define TS3(v) v3(dot(v, tt), dot(v, b), dot(v, n))
      struct v3 l = norm(sub(lpos, centre)), u = up, f = norm(fill_dir);
      /* the mirror point: where a flat face would show the key's highlight
         (on the line between the light's and the eye's feet, by their
         heights), kept on the face */
      float hl = dot(sub(lpos, centre), n), he = dot(sub(eye, centre), n);
      struct v3 pm = centre;
      if (hl > 0) {
        struct v3 fl = sub(sub(lpos, centre), scale(n, hl)), fe = sub(sub(eye, centre), scale(n, he));
        struct v3 q = scale(add(scale(fl, he), scale(fe, hl)), 1.0f / (hl + he));
        float qu = dot(q, tt), qv = dot(q, b);
        qu = qu < -1 ? -1 : qu > 1 ? 1 : qu, qv = qv < -1 ? -1 : qv > 1 ? 1 : qv;
        pm = add(centre, add(scale(tt, qu), scale(b, qv)));
      }
      struct v3 h = norm(add(norm(sub(lpos, pm)), norm(sub(eye, pm))));
      u32 *cl = clut_mem[slot][i];
      light_clut(cl, m, TS3(l), TS3(u), TS3(f), TS3(h), hl > 0, mode == MODE_FLAT);
      send_clut(cbp_face + 4 * (u32)i, cl);
      for (int r = 0; r <= G; r++)
        for (int k = 0; k <= G; k++) {
          float su = (float)k / G, sv = (float)r / G;
          struct v3 p = add(centre, add(scale(tt, 2 * su - 1), scale(b, 2 * sv - 1)));
          struct vert *v = &grid[r][k];
          project(p, &v->x, &v->y, &v->q);
          v->s = su * v->q, v->t = sv * v->q;
          /* the flat face's light here (the key falling off with distance),
             256 = 1.2; the highlight's window round the mirror point */
          struct v3 d = sub(lpos, p), dm = sub(p, pm);
          float dd = dot(d, d), fall = 1.6f / (1.0f + 0.6f * dd);
          float fl = light_at(n, scale(d, 1.0f / __builtin_sqrtf(dd)), u, f, fall > 1 ? 1 : fall);
          v->diff = clamp255(256.0f / 1.2f * fl);
          v->spec = clamp255(128.0f * (fall > 1 ? 1 : fall) / (1.0f + 2.0f * dot(dm, dm)));
        }
      mx_frame_texflush();
      draw_face(grid, m, cbp_face + 4 * (u32)i, mode);
    }
    if (!behind)
      draw_glow(lpos);

    char s[96], *p = mx_hud_cat(s, "BUMP MAPPING BY CLUT  ");
    mx_hud_cat(p, mode_names[mode]);
    mx_hud_text(lowres ? 16 : 48, 6, s, 0xFFFFFF, lowres ? 1 : 3);
    mx_hud_text(lowres ? 16 : 48, 206, "256 NORMALS PER FACE LIT ON THE EE EVERY FRAME  -  X: MODE  START: END", 0xA0A0A0, lowres ? 1 : 2);
    mx_frame_end();
    frames++;
  }
  mx_printf("bump: %u frames, fields %u, passes %u, late %u, over %u, record max %u bytes\n", frames,
            mx_hires_stats.fields, mx_hires_stats.passes, mx_hires_stats.late, mx_hires_stats.over,
            mx_hires_stats.rec_max);
  if (mx_hires_stats.stuck[15])
    mx_printf("bump: stuck: VIF1 STAT %08x CODE %08x CHCR %08x MADR %08x QWC %x TADR %08x GIF_STAT %08x "
              "GIF CHCR %08x MADR %08x QWC %x strip %u VPU %08x\n",
              mx_hires_stats.stuck[0], mx_hires_stats.stuck[1], mx_hires_stats.stuck[2], mx_hires_stats.stuck[3],
              mx_hires_stats.stuck[4], mx_hires_stats.stuck[5], mx_hires_stats.stuck[8], mx_hires_stats.stuck[9],
              mx_hires_stats.stuck[10], mx_hires_stats.stuck[11], mx_hires_stats.stuck[13], mx_hires_stats.stuck[14]);
  if (lowres) {
    u32 v = mx_gs.vsync - v0;
    mx_printf("bump: 576p%s: %u frames in %u.%02u s: %u.%u fps\n", vsync ? ", vsync" : "", frames, v / mx_gs.hz,
              v % mx_gs.hz * 100 / mx_gs.hz, frames * mx_gs.hz / (v ? v : 1),
              frames * mx_gs.hz * 10 / (v ? v : 1) % 10);
  }
  if (tga && !lowres)
    mx_printf("bump: host:bump.tga %d\n", mx_hires_save_tga("host:bump.tga"));
  else
    mx_frame_stop();
  MX_TEST_END(0);
  return 0;
}
