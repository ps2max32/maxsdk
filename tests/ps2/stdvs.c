/* Vertex programs with standard outputs (SV_Position, COLOR0, TEXCOORD0:
   stdvs.hlsl, stdpos.hlsl): the GIF registers of every vertex against the
   same steps on the EE, and the pixels of a rectangle drawn with one. */

#include "stdpos.h"
#include "stdvs.h"
#include "t.h"

extern const u8 stdvs_vu[], stdvs_vu_end[], stdpos_vu[], stdpos_vu_end[];

#define NV 128
static float pos[NV + 4][3] MX_ALIGNED(16);
static float col4[NV + 4][4] MX_ALIGNED(16);
static float col3[NV + 4][3] MX_ALIGNED(16);
static float uv[NV + 4][2] MX_ALIGNED(16);
static float uni[8][4] MX_ALIGNED(16);
static u64 chain[2 * 64] MX_ALIGNED(64);
static u32 env[128] MX_ALIGNED(64);
static u32 px[64] MX_ALIGNED(64);
static union {
  s32 s[4];
  float f[4];
} out[1 + 3 * NV] MX_ALIGNED(64);

static u32 seed = 5;
static float rnd(float a, float b) {
  seed = seed * 1103515245u + 12345u;
  return a + (b - a) * (float)((seed >> 8) & 0xFFFF) / 65535.0f;
}

static int bad;
static void __attribute__((noinline)) near(const char *what, u32 v, u32 f, float got, float want, float tol) {
  float d = got - want;
  if ((d > tol || d < -tol) && bad++ < 8)
    mx_printf("%s of vertex %u [%u]: %f, expected %f\n", what, v, f, (double)got, (double)want);
}

/* A batch of n vertices to VIF1, until VU1 and the GIF have ended. */
static int draw(const struct mx_shader *s, u32 prim, const void *const *streams, u32 n, u32 turn,
                u32 *top) {
  static u32 mark = 0x500;
  mark = (mark + 1) & 0xFFFF;
  mx_dcache_writeback(uni, sizeof uni);
  mx_dcache_writeback(pos, sizeof pos);
  mx_dcache_writeback(col4, sizeof col4);
  mx_dcache_writeback(col3, sizeof col3);
  mx_dcache_writeback(uv, sizeof uv);
  u64 *c = mx_e_cnt(chain, 1, mx_vif_base(0), mx_vif_offset(s->buf_qw));
  c = mx_e_vif4(c, mx_vif_stcycl(1, 1), 0, 0, 0);
  c = mx_shader_e_context(c, s, mx_shader_ctx(s, turn & 1), prim, uni);
  c = mx_shader_e_batch(c, s, streams, n, 1);
  c = mx_e_end(c, 0, mx_vif_flush(), mx_vif_mark(mark));
  mx_dcache_writeback(chain, sizeof chain);
  mx_dma_chain(MX_CH_VIF1, chain, 1);
  u32 t0 = mx_count();
  while ((MX_R32(MX_VIF_VIF1_MARK) & 0xFFFF) != mark)
    if (mx_count() - t0 > 100000000u)
      return -1;
  mx_dma_wait(MX_CH_VIF1);
  *top = MX_R32(MX_VIF_VIF1_TOP) & 0x3FF;
  return 0;
}

static float clamp255(float x) { return x < 0 ? 0 : x > 255.0f ? 255.0f : x; }

static void start(const struct mx_shader *s) {
  mx_vu_reset(2);
  mx_vif_reset(1);
  mx_vu_forget(1);
  mx_vu_load(1, s->code, s->code_bytes, s->entry);
}

/* A perspective matrix (Direct3D's: z from 0 to w), its eye at the origin. */
static void perspective(void) {
  static const float m[4][4] = {
      {1.2f, 0, 0, 0}, {0, 1.6f, 0, 0}, {0, 0, 1000.0f / 999.0f, 1.0f}, {0, 0, -1000.0f / 999.0f, 0}};
  for (int c = 0; c < 4; c++)
    for (int k = 0; k < 4; k++)
      uni[c][k] = m[c][k];
}

/* Position v as pixels and Z value, and w, by the definition of a viewport. */
static float project(u32 v, float bias, float *o) {
  float c[4];
  for (int k = 0; k < 4; k++)
    c[k] = uni[0][k] * pos[v][0] + uni[1][k] * pos[v][1] + uni[2][k] * pos[v][2] + uni[3][k];
  o[0] = (c[0] / c[3] + 1.0f) * 0.5f * 640.0f - 0.5f + (float)mx_gs_px(0) / 16.0f;
  o[1] = (1.0f - c[1] / c[3]) * 0.5f * 224.0f - 0.5f + (float)mx_gs_py(0) / 16.0f;
  o[2] = 1000000.0f * (1.0f - (c[2] / c[3] - bias));
  return c[3];
}

int main(void) {
  mx_gs_init(640, 224);
  const struct mx_shader a = MX_VU_SHADER(STDVS, stdvs_vu, stdvs_vu_end);
  const struct mx_shader b = MX_VU_SHADER(STDPOS, stdpos_vu, stdpos_vu_end);
  CHECK_EQ(a.regs, MX_GIF_REG_ST | MX_GIF_REG_RGBAQ << 4 | MX_GIF_REG_XYZ2 << 8);
  CHECK_EQ(b.regs, MX_GIF_REG_RGBAQ | MX_GIF_REG_XYZ2 << 4);
  CHECK_EQ(a.uni_qw, 6);
  CHECK_EQ(b.uni_qw, 7);

  for (u32 v = 0; v < NV + 4; v++) {
    float z = rnd(2.0f, 500.0f);
    pos[v][0] = rnd(-1.5f, 1.5f) * z, pos[v][1] = rnd(-1.5f, 1.5f) * z, pos[v][2] = z;
    for (int k = 0; k < 4; k++)
      col4[v][k] = rnd(-0.5f, 2.5f);
    for (int k = 0; k < 3; k++)
      col3[v][k] = v & 1 ? (float)((37 * v + 91 * (u32)k) & 255) / 255.0f : rnd(-0.5f, 1.5f);
    uv[v][0] = rnd(-4.0f, 4.0f), uv[v][1] = rnd(-4.0f, 4.0f);
  }
  u32 batches = 0, top;
  for (int p = 0; p < 2; p++) {
    const struct mx_shader *s = p ? &b : &a;
    const void *sa[] = {pos, col4, uv}, *sb[] = {pos, col3};
    start(s);
    perspective();
    mx_shader_viewport(&uni[p ? VU_STDPOS_VIEWPORT_SCALE : VU_STDVS_VIEWPORT_SCALE], 0, 0, 640, 224,
                       1000000.0f, 0);
    float bias = 0;
    if (p)
      uni[VU_STDPOS_BIAS][0] = bias = 0.125f;
    u32 max = s->max_n < NV ? s->max_n : NV;
    for (u32 n = 1; n <= max; n = n < 9 || n == max ? n + 1 : n + 17 > max ? max : n + 17) {
      /* points: only the packet counts here */
      if (draw(s, (u32)mx_gs_prim(MX_GS_PRIM_POINT, 0, 0, 0, 0, 0, 0, 0, 0), p ? sb : sa, n,
               batches++, &top)) {
        mx_printf("program %d: the batch of %u did not end\n", p, n);
        t_fail++;
        return t_done("stdvs");
      }
      mx_vu1_read_dma(out, top + s->out_at, 1 + s->nreg * n, (void *)0x70000000, 16384);
      CHECK_EQ(out[0].s[0] & 0x7FFF, n);
      for (u32 v = 0; v < n; v++) {
        float o[3], w = project(v, bias, o);
        u32 r = 1 + s->nreg * v;
        if (!p) {
          near("s", v, 0, out[r].f[0], uv[v][0] / w, 1e-4f);
          near("t", v, 1, out[r].f[1], uv[v][1] / w, 1e-4f);
          near("q", v, 2, out[r].f[2], 1.0f / w, 1e-5f);
          r++;
        }
        for (int k = 0; k < 4; k++) {
          float c = p ? (k < 3 ? col3[v][k] * 255.0f : 128.0f) : col4[v][k] * 128.0f;
          /* truncated, but a byte divided by 255 is that byte again */
          if (p && k < 3 && (v & 1))
            near("byte", v, k, (float)(out[r].s[k] & 255), (float)((37 * v + 91 * (u32)k) & 255), 0);
          else
            near("colour", v, k, (float)(out[r].s[k] & 255) + 0.5f, clamp255(c), 0.502f);
        }
        near("x", v, 0, (float)out[r + 1].s[0] / 16.0f, o[0], 0.13f);
        near("y", v, 1, (float)out[r + 1].s[1] / 16.0f, o[1], 0.13f);
        near("z", v, 2, (float)out[r + 1].s[2], o[2], 40.0f);
        CHECK_EQ(out[r + 1].s[3] & 0x8000, 0);
      }
    }
  }

  /* pixels: a rectangle that covers x 160 .. 319, y 56 .. 111 and no other
     pixel, the matrix the identity */
  struct mx_pkt k;
  mx_pkt_begin(&k, env, sizeof env, 0);
  mx_pkt_cnt(&k, 0, 0);
  mx_gs_draw_env(&k, 0);
  mx_gs_clear(&k, 0, 0, 0);
  mx_pkt_end(&k, 0, 0);
  mx_pkt_finish(&k);
  mx_pkt_writeback(&k);
  mx_gs_send(env);
  for (int c = 0; c < 4; c++)
    for (int f = 0; f < 4; f++)
      uni[c][f] = c == f;
  uni[VU_STDPOS_BIAS][0] = 0;
  static const float q[4][2] = {{-0.5f, 0.5f}, {0, 0.5f}, {-0.5f, 0}, {0, 0}};
  static const float red[3] = {1.0f, 0.2f, 0};
  for (int v = 0; v < 4; v++) {
    pos[v][0] = q[v][0], pos[v][1] = q[v][1], pos[v][2] = 0.5f;
    for (int c = 0; c < 3; c++)
      col3[v][c] = red[c];
  }
  const void *sb[] = {pos, col3};
  CHECK(draw(&b, (u32)mx_gs_prim(MX_GS_PRIM_TRISTRIP, 0, 0, 0, 0, 0, 0, 0, 0), sb, 4, batches,
             &top) == 0);
  mx_pkt_begin(&k, env, sizeof env, 0);
  mx_pkt_end(&k, 0, 0);
  mx_gs_finish_ad(&k);
  mx_pkt_finish(&k);
  mx_pkt_writeback(&k);
  u32 f0 = mx_gs.finish;
  mx_gs_send(env);
  CHECK(mx_gs_wait_finish(f0, 1) == 0);
  static const struct {
    u16 x, y, in;
  } at[] = {{160, 56, 1},  {319, 56, 1},  {160, 111, 1}, {319, 111, 1}, {240, 80, 1},
            {159, 80, 0},  {320, 80, 0},  {240, 55, 0},  {240, 112, 0}};
  for (u32 i = 0; i < sizeof at / sizeof *at; i++) {
    u32 x0 = at[i].x & ~31u;
    mx_gs_download(px, MX_GS_PAGE(mx_gs.fbp[0]), mx_gs.fbw, MX_GS_PSM_CT32, x0, at[i].y, 32, 1);
    u32 got = px[at[i].x - x0] & 0xFFFFFF, want = at[i].in ? 0x0033FF : 0;
    if (got != want) {
      mx_printf("pixel %u, %u: %06x, expected %06x\n", at[i].x, at[i].y, got, want);
      bad++;
    }
  }
  if (bad)
    t_fail++;
  mx_printf("stdvs: %u batches, %d wrong\n", batches, bad);
  return t_done("stdvs");
}
