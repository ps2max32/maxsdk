/* A static const table read at run-time indices (ktab.hlsl): a keyframe
   model whose vertices hold a normal index in each of two frames. The
   compiler puts the table in VU1 data memory (the header's CONST_AT,
   CONST_QW and CONST), mx_shader_e_consts writes it once, and batches after
   it read it. The outputs of every vertex are checked against the same
   expressions on the EE, for several lerps and batch sizes. */

#include "ktab.h"
#include "t.h"

extern const u8 ktab_vu[], ktab_vu_end[];

#define NV 300
#define NT 64 /* normals in the table */
static u8 fa[NV + 4][4] MX_ALIGNED(16);
static u8 fb[NV + 4][4] MX_ALIGNED(16);
static float uni[VU_KTAB_UNI_QW][4] MX_ALIGNED(16);
static u64 chain[2 * 600] MX_ALIGNED(64);
static s32 out[1 + 2 * VU_KTAB_MAX_N][4] MX_ALIGNED(64);

static u32 seed = 7;
static u32 rnd32(void) {
  seed = seed * 1103515245u + 12345u;
  return seed >> 8;
}

/* The table as the header has it: element i in quadword i. */
static const float *normal(u32 i) { return (const float *)&VU_KTAB_CONST[4 * i]; }

/* The chain to VIF1, then until VU1 has ended (FLUSH, MARK). */
static int send(u64 *c, u32 *top) {
  static u32 mark = 0x400;
  mark = (mark + 1) & 0xFFFF;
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

static int bad;
static void expect(u32 v, u32 r, u32 f, s32 got, s32 want, s32 tol) {
  s32 d = got - want;
  if ((d > tol || d < -tol) && bad++ < 8)
    mx_printf("ktab vertex %u reg %u[%u]: %d, expected %d\n", v, r, f, got, want);
}

/* The EE's version of ktab.hlsl for vertex v of the outputs at o. */
static void check(u32 v, const s32 (*o)[4]) {
  float t = uni[VU_KTAB_LIGHT][3], p[3], n[3];
  const float *na = normal(fa[v][3]), *nb = normal(fb[v][3]);
  for (int k = 0; k < 3; k++) {
    float a = fa[v][k] * uni[VU_KTAB_SCALE_A][k] + uni[VU_KTAB_MOVE_A][k];
    float b = fb[v][k] * uni[VU_KTAB_SCALE_B][k] + uni[VU_KTAB_MOVE_B][k];
    p[k] = a + (b - a) * t;
    n[k] = na[k] + (nb[k] - na[k]) * t;
  }
  float d = n[0] * uni[VU_KTAB_LIGHT][0] + n[1] * uni[VU_KTAB_LIGHT][1] +
            n[2] * uni[VU_KTAB_LIGHT][2];
  if (d < 0)
    d = 0;
  for (int k = 0; k < 4; k++)
    expect(v, 0, k, o[0][k], (s32)(uni[VU_KTAB_AMB][k] + uni[VU_KTAB_LCOL][k] * d), 1);
  /* mvp: four columns */
  float c[4];
  for (int k = 0; k < 4; k++)
    c[k] = uni[VU_KTAB_MVP][k] * p[0] + uni[VU_KTAB_MVP + 1][k] * p[1] +
           uni[VU_KTAB_MVP + 2][k] * p[2] + uni[VU_KTAB_MVP + 3][k];
  for (int k = 0; k < 3; k++)
    expect(v, 1, k, o[1][k], (s32)(c[k] / c[3] * 16.0f), 2);
}

int main(void) {
  mx_gs_init(640, 224);
  const struct mx_shader s = MX_VU_SHADER(KTAB, ktab_vu, ktab_vu_end);
  CHECK_EQ(s.const_qw, NT);
  CHECK(s.const_at + s.const_qw <= 1024 && s.ctx_at + 2 * s.ctx_qw <= s.const_at);
  /* the table is the HLSL's: y of normal i is 1 - (2 i + 1) / 64 */
  for (u32 i = 0; i < NT; i++) {
    float e = normal(i)[1] - (1.0f - (2.0f * i + 1.0f) / NT);
    CHECK(e < 1e-4f && e > -1e-4f);
  }

  for (u32 v = 0; v < NV + 4; v++)
    for (int k = 0; k < 4; k++) {
      fa[v][k] = (u8)(k == 3 ? rnd32() % NT : rnd32());
      fb[v][k] = (u8)(k == 3 ? rnd32() % NT : rnd32());
    }
  mx_dcache_writeback(fa, sizeof fa);
  mx_dcache_writeback(fb, sizeof fb);
  static const float mvp[4][4] = {
      {2.0f, 0, 0, 0}, {0, 2.0f, 0, 0}, {0, 0, 100.0f, 0.004f}, {2048.0f, 2048.0f, 1000.0f, 1.0f}};
  for (int c = 0; c < 4; c++)
    for (int k = 0; k < 4; k++)
      uni[VU_KTAB_MVP + c][k] = mvp[c][k];
  for (int k = 0; k < 3; k++) {
    uni[VU_KTAB_SCALE_A][k] = 0.5f, uni[VU_KTAB_MOVE_A][k] = -64.0f;
    uni[VU_KTAB_SCALE_B][k] = 0.25f, uni[VU_KTAB_MOVE_B][k] = -30.0f + 10.0f * k;
  }
  uni[VU_KTAB_LIGHT][0] = 0.6f, uni[VU_KTAB_LIGHT][1] = 0.48f, uni[VU_KTAB_LIGHT][2] = 0.64f;
  uni[VU_KTAB_AMB][0] = 20, uni[VU_KTAB_AMB][1] = 30, uni[VU_KTAB_AMB][2] = 40,
  uni[VU_KTAB_AMB][3] = 128;
  uni[VU_KTAB_LCOL][0] = 200, uni[VU_KTAB_LCOL][1] = 150, uni[VU_KTAB_LCOL][2] = 100;

  mx_vu_reset(2);
  mx_vif_reset(1);
  mx_vu_forget(1);
  mx_vu_load(1, s.code, s.code_bytes, s.entry);
  u32 prim = (u32)mx_gs_prim(MX_GS_PRIM_TRISTRIP, 1, 0, 0, 0, 0, 0, 0, 0);
  /* the tables once, before the first batch; then batches of every size
     from 1 to MAX_N, by turns in both buffers */
  static const float lerps[] = {0.0f, 1.0f, 0.25f, 0.7f};
  u32 batches = 0, first = 1;
  for (u32 n = 1, v = 0; n <= s.max_n; n += n < 8 ? 1 : 13, batches++) {
    if (v + n > NV)
      v = 0;
    uni[VU_KTAB_LIGHT][3] = lerps[batches % 4];
    mx_dcache_writeback(uni, sizeof uni);
    u64 *c = chain;
    if (first) {
      c = mx_e_cnt(c, 1, mx_vif_base(0), mx_vif_offset(s.buf_qw));
      c = mx_e_vif4(c, mx_vif_stcycl(1, 1), 0, 0, 0);
      c = mx_shader_e_consts(c, &s);
    }
    first = 0;
    c = mx_shader_e_context(c, &s, mx_shader_ctx(&s, batches & 1), prim, uni);
    const void *st[2] = {fa[v], fb[v]};
    c = mx_shader_e_batch(c, &s, st, n, 1);
    u32 top;
    if (send(c, &top)) {
      mx_printf("ktab: the batch of %u did not end\n", n);
      t_fail++;
      break;
    }
    mx_vu1_read_dma(out, top + s.out_at, 1 + 2 * n, (void *)0x70000000, 16384);
    CHECK_EQ(out[0][0] & 0x7FFF, n);
    for (u32 i = 0; i < n; i++)
      check(v + i, (const s32(*)[4])out[1 + 2 * i]);
    /* the next batch starts on a quadword of the streams */
    v += (n + s.align - 1) / s.align * s.align;
  }
  if (bad)
    t_fail++;
  mx_printf("ktab: %u batches, %d wrong\n", batches, bad);
  return t_done("ktab");
}
