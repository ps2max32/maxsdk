/* The variant that clips of vertex programs with standard outputs
   (stdclip.hlsl, stdclipc.hlsl; HLSL_CLIP): triangles across the near and far
   planes and the guard band, as strips and as lists of several batches,
   against the picture of the same triangles cut on the EE and drawn by the
   variant that does not clip. And triangles inside, where the two variants
   draw the same picture. */

#include "stdclip.h"
#include "stdclipc.h"
#include "t.h"

extern const u8 stdclip_vu[], stdclip_vu_end[], stdclipc_vu[], stdclipc_vu_end[];

#define NV 96 /* of a draw */
#define NC (NV * 7 * 3)
#define W 640
#define H 224
struct mesh {
  float pos[NC + 4][3] MX_ALIGNED(16);
  float col[NC + 4][4] MX_ALIGNED(16);
  float uv[NC + 4][2] MX_ALIGNED(16);
  u8 rgba[NC + 4][4] MX_ALIGNED(16);
  u32 n;
};
static struct mesh in, cut;
static float uni[8][4] MX_ALIGNED(16);
static u64 chain[2 * 1024] MX_ALIGNED(64);
static u32 env[512] MX_ALIGNED(64);
static u32 tex[64 * 64] MX_ALIGNED(64);
static u32 pic[2][W * H] MX_ALIGNED(64);

static u32 seed = 11;
static u32 rnd32(void) {
  seed = seed * 1103515245u + 12345u;
  return seed >> 8;
}
static float rnd(float a, float b) { return a + (b - a) * (float)(rnd32() & 0xFFFF) / 65535.0f; }

static void begin(void) {
  struct mx_pkt p;
  mx_pkt_begin(&p, env, sizeof env, 0);
  mx_pkt_cnt(&p, 0, 0);
  mx_gs_draw_env(&p, 0);
  mx_gs_clear(&p, 0, 0, 0);
  mx_gs_upload(&p, mx_gs.tbp, 1, MX_GS_PSM_CT32, 0, 0, 64, 64, tex);
  mx_pkt_giftag(&p, 5, 1, -1, MX_GIF_FLG_PACKED, 1, MX_GIF_REG_AD);
  mx_pkt_ad(&p, MX_GS_REG_TEX0_1, mx_gs_tex0(mx_gs.tbp, 1, MX_GS_PSM_CT32, 6, 6, 1, 0));
  mx_pkt_ad(&p, MX_GS_REG_TEX1_1, 0);
  /* Z test, nearer or equal: cut triangles are drawn after the others */
  mx_pkt_ad(&p, MX_GS_REG_TEST_1, 5u << 16);
  mx_pkt_ad(&p, MX_GS_REG_CLAMP_1, 5);
  mx_pkt_ad(&p, MX_GS_REG_TEXFLUSH, 0);
  mx_pkt_end(&p, 0, 0);
  CHECK(mx_pkt_finish(&p) > 0);
  mx_pkt_writeback(&p);
  mx_gs_send(env);
}

static int draw(const struct mx_shader *s, u32 type, int textured, const struct mesh *m) {
  static u32 mark = 0x600, turn;
  mark = (mark + 1) & 0xFFFF;
  mx_dcache_writeback(m, sizeof *m);
  const void *st[] = {m->pos, textured ? (const void *)m->col : m->rgba, m->uv};
  u32 prim = (u32)mx_gs_prim(type, 1, (u32)textured, 0, 0, 0, 0, 0, 0);
  u64 *c = mx_e_cnt(chain, 1, mx_vif_base(0), mx_vif_offset(s->buf_qw));
  c = mx_e_vif4(c, mx_vif_stcycl(1, 1), 0, 0, 0);
  c = mx_shader_e_context(c, s, mx_shader_ctx(s, turn++ & 1), prim, uni);
  c = mx_shader_e_draw(c, s, prim, st, m->n);
  c = mx_e_end(c, 0, mx_vif_flush(), mx_vif_mark(mark));
  CHECK(c <= chain + sizeof chain / sizeof *chain);
  mx_dcache_writeback(chain, sizeof chain);
  mx_dma_chain(MX_CH_VIF1, chain, 1);
  u32 t0 = mx_count();
  while ((MX_R32(MX_VIF_VIF1_MARK) & 0xFFFF) != mark)
    if (mx_count() - t0 > 100000000u)
      return -1;
  mx_dma_wait(MX_CH_VIF1);
  return 0;
}

static void grab(u32 *d) {
  struct mx_pkt p;
  mx_pkt_begin(&p, env, sizeof env, 0);
  mx_pkt_end(&p, 0, 0);
  mx_gs_finish_ad(&p);
  mx_pkt_finish(&p);
  mx_pkt_writeback(&p);
  u32 f0 = mx_gs.finish;
  mx_gs_send(env);
  CHECK(mx_gs_wait_finish(f0, 1) == 0);
  for (u32 y = 0; y < H; y += 32)
    mx_gs_download(d + W * y, MX_GS_PAGE(mx_gs.fbp[0]), mx_gs.fbw, MX_GS_PSM_CT32, 0, y, W, 32);
}

/* Pixels drawn in the first picture, and those that differ by more than tol
   in a channel. */
static void compare(u32 tol, u32 *drawn, u32 *differ) {
  *drawn = *differ = 0;
  for (u32 i = 0; i < W * H; i++) {
    u32 a = pic[0][i], b = pic[1][i], d = 0;
    *drawn += (a & 0xFFFFFF) != 0;
    for (int s = 0; s < 24; s += 8) {
      u32 x = a >> s & 255, y = b >> s & 255, e = x > y ? x - y : y - x;
      d = e > d ? e : d;
    }
    *differ += d > tol;
  }
}

/* The distances of vertex v to the planes of the clip volume, inside >= 0:
   vu.hlsli's, in clip space before the viewport. */
static void planes(const struct mesh *m, u32 v, float *d) {
  float c[4];
  for (int k = 0; k < 4; k++)
    c[k] = uni[0][k] * m->pos[v][0] + uni[1][k] * m->pos[v][1] + uni[2][k] * m->pos[v][2] + uni[3][k];
  float x = c[0] * uni[4][0] + c[3] * (uni[5][0] - 2048.0f);
  float y = c[1] * uni[4][1] + c[3] * (uni[5][1] - 2048.0f), g = c[3] * 2044.0f;
  d[0] = c[2], d[1] = c[3] - c[2], d[2] = g - x, d[3] = g + x, d[4] = g - y, d[5] = g + y;
}

static u32 ncut, nout;
/* The triangle a, b, c of in, cut on the EE, to the end of cut. */
static void clip(u32 a, u32 b, u32 c) {
  float d[3][6], poly[2][10][3] = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
  u32 n = 3, k = 0, v[3] = {a, b, c}, was = 0;
  for (int i = 0; i < 3; i++)
    planes(&in, v[i], d[i]);
  for (int p = 0; p < 6 && n; p++) {
    u32 m = 0;
    /* from the last vertex on, as the clipper: the GS's colours are linear on
       the screen, so they depend on how the polygon is made of triangles */
    for (u32 i = 0; i < n; i++) {
      const float *x = poly[k][i ? i - 1 : n - 1], *y = poly[k][i];
      float dx = x[0] * d[0][p] + x[1] * d[1][p] + x[2] * d[2][p];
      float dy = y[0] * d[0][p] + y[1] * d[1][p] + y[2] * d[2][p];
      if ((dx >= 0) != (dy >= 0)) {
        float t = dx / (dx - dy);
        for (int j = 0; j < 3; j++)
          poly[!k][m][j] = x[j] + (y[j] - x[j]) * t;
        m++, was = 1;
      }
      if (dy >= 0)
        memcpy(poly[!k][m++], y, 12);
    }
    n = m, k = !k;
  }
  ncut += was, nout += n == 0;
  for (u32 i = 1; i + 1 < n; i++) {
    const float *w[3] = {poly[k][0], poly[k][i], poly[k][i + 1]};
    for (int j = 0; j < 3; j++) {
      u32 o = cut.n++;
      for (int f = 0; f < 4; f++) {
        float q = 0, r = 0;
        for (int e = 0; e < 3; e++)
          q += w[j][e] * in.col[v[e]][f], r += w[j][e] * (float)in.rgba[v[e]][f];
        cut.col[o][f] = q, cut.rgba[o][f] = (u8)(r + 0.5f);
      }
      for (int f = 0; f < 3; f++)
        cut.pos[o][f] = w[j][0] * in.pos[a][f] + w[j][1] * in.pos[b][f] + w[j][2] * in.pos[c][f];
      for (int f = 0; f < 2; f++)
        cut.uv[o][f] = w[j][0] * in.uv[a][f] + w[j][1] * in.uv[b][f] + w[j][2] * in.uv[c][f];
    }
  }
}

int main(void) {
  mx_gs_init(W, H);
  const struct mx_shader st = MX_VU_CLIP_SHADER(STDCLIP, stdclip_vu, stdclip_vu_end);
  const struct mx_shader sc = MX_VU_CLIP_SHADER(STDCLIPC, stdclipc_vu, stdclipc_vu_end);
  for (u32 i = 0; i < 64 * 64; i++)
    tex[i] = 0x80000000u | 0x40u << 16 | (4 * (i / 64)) << 8 | 4 * (i % 64);
  mx_dcache_writeback(tex, sizeof tex);
  /* z from 0 at 4 to w at 1000 */
  static const float m[4][4] = {
      {1.0f, 0, 0, 0}, {0, 1.4f, 0, 0}, {0, 0, 1000.0f / 996.0f, 1.0f}, {0, 0, -4000.0f / 996.0f, 0}};
  memcpy(uni, m, sizeof m);
  mx_shader_viewport(&uni[VU_STDCLIP_VIEWPORT_SCALE], 0, 0, W, H, 16000000.0f, 64.0f);
  CHECK_EQ(VU_STDCLIP_VIEWPORT_SCALE, 4);
  CHECK_EQ(VU_STDCLIPC_VIEWPORT_SCALE, 4);

  for (int c = 0; c < 32; c++) {
    int textured = c & 1, list = c >> 1 & 1, inside = c >= 28;
    const struct mx_shader *s = textured ? &st : &sc;
    const struct mx_shader clips = mx_shader_clip(s);
    if (c == 0 || (c & 1) != ((c - 1) & 1)) {
      mx_vu_reset(2);
      mx_vif_reset(1);
      mx_vu_forget(1);
      CHECK_EQ(mx_vu_load(1, s->code, s->code_bytes, s->entry - s->entry_in), 1);
    }
    /* one draw of a few large triangles, or many batches of small ones */
    in.n = c & 4 ? NV : 6 + 3 * (rnd32() % 4);
    float size = c & 4 ? 60.0f : 400.0f;
    float cx = rnd(-60, 60), cy = rnd(-60, 60), cz = c & 8 ? 980.0f : 20.0f;
    if (c & 16)
      size *= 4.0f; /* far past the guard band */
    if (inside)
      size = 40.0f, cx = cy = 0, cz = 120.0f;
    for (u32 v = 0; v < NC + 4 && v < in.n + 4; v++) {
      in.pos[v][0] = cx + rnd(-size, size), in.pos[v][1] = cy + rnd(-size, size);
      in.pos[v][2] = cz + rnd(-size, size);
      for (int k = 0; k < 3; k++)
        in.col[v][k] = rnd(0.2f, 1.0f), in.rgba[v][k] = (u8)(50 + rnd32() % 200);
      in.col[v][3] = 1.0f, in.rgba[v][3] = 255;
      in.uv[v][0] = rnd(0, 1), in.uv[v][1] = rnd(0, 1);
    }
    cut.n = 0, ncut = nout = 0;
    for (u32 i = 2; i < in.n; i += list ? 3 : 1)
      clip(i - 2, i - 1, i);
    if (inside)
      CHECK(ncut == 0 && nout == 0);
    u32 type = list ? MX_GS_PRIM_TRIANGLE : MX_GS_PRIM_TRISTRIP, drawn, differ;
    begin();
    int r = draw(&clips, type, textured, &in);
    grab(pic[0]);
    begin();
    r |= inside ? draw(s, type, textured, &in)
                : cut.n ? draw(s, MX_GS_PRIM_TRIANGLE, textured, &cut) : 0;
    grab(pic[1]);
    if (r) {
      mx_printf("case %d: a draw did not end\n", c);
      t_fail++;
      break;
    }
    /* at the edges of the triangles a pixel may be the neighbour's */
    compare(inside ? 0 : 12, &drawn, &differ);
    mx_printf("case %d (%s, %s): %u vertices, %u cut, %u outside; %u pixels, %u differ\n", c,
              textured ? "texture" : "colour", list ? "list" : "strip", in.n, ncut, nout, drawn,
              differ);
    CHECK(inside ? drawn > 1000 && differ == 0 : differ <= drawn / 100);
  }
  return t_done("stdclip");
}
