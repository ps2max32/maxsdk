/* What clipping and changing programs cost on VU1, with tests/ps2/stdclip.hlsl:
   A. a vertex, in the variant that does not clip and in the one that does;
   B. a triangle that is cut (near plane, guard band, a corner of both) or
      that is outside, by the number of them in a batch of 26 triangles;
   C. what stands between two draws: nothing, the other entry of the same
      code, a FLUSH with BASE and OFFSET, and code of 64 to 1024 instructions.
   From the DMA's start to the MARK after the last FLUSH, the least of 24 runs.
   The EE reads MARK only near the end: its reads would take the bus from the
   DMA. VU1 has the EE's clock.
   The triangles are tiny or outside the scissor, so the GS does not count. */

#include "../tests/ps2/t.h"
#include "stdclip.h"

extern const u8 stdclip_vu[], stdclip_vu_end[];

#define BATCHES 16
#define NB 78 /* vertices a batch */
#define NV (NB * BATCHES)
#define DRAWS 64
static float pos[NV + 4][3] MX_ALIGNED(64);
static float col[NV + 4][4] MX_ALIGNED(64);
static float uv[NV + 4][2] MX_ALIGNED(64);
static float uni[6][4] MX_ALIGNED(64);
static u64 chain[2 * 8192] MX_ALIGNED(64);
static u32 env[512] MX_ALIGNED(64);
static u8 code[8192] MX_ALIGNED(64); /* uploaded, never run */
static const void *const streams[] = {pos, col, uv};
static u32 prim;

enum { INSIDE, NEAR1, NEAR2, GUARD, CORNER, OUTSIDE, KINDS };
static const char *const names[KINDS] = {"inside",     "near, 1 vertex out", "near, 2 out",
                                         "guard band", "corner, 3 planes",   "outside"};

static void tri(u32 v, int kind) {
  static const float t[KINDS][3][3] = {
      {{-.5f, -.5f, 100}, {.5f, -.5f, 100}, {0, .5f, 100}},
      {{-.05f, -.05f, 4.1f}, {.05f, -.05f, 4.1f}, {0, .05f, 3.9f}},
      {{-.05f, -.05f, 3.9f}, {.05f, -.05f, 3.9f}, {0, .05f, 4.1f}},
      {{637.5f, -.5f, 100}, {637.5f, .5f, 100}, {640.0f, 0, 100}},
      {{25.3f, 51.5f, 4.1f}, {25.0f, 52.2f, 4.1f}, {25.8f, 52.5f, 3.98f}},
      {{800, -.5f, 100}, {800, .5f, 100}, {802, 0, 100}},
  };
  memcpy(pos[v], t[kind], sizeof t[kind]);
}

/* k triangles of a kind in each batch, spread over it, the rest inside.
   Returns those that cross a plane or are outside. */
static u32 fill(int kind, u32 k) {
  u32 odd = 0;
  for (u32 v = 0; v < NV; v += 3) {
    u32 i = v % NB / 3;
    tri(v, (i + 1) * k / 26 != i * k / 26 ? kind : INSIDE);
    u32 in = 0;
    for (u32 j = v; j < v + 3; j++) {
      float c[4];
      for (int f = 0; f < 4; f++)
        c[f] = uni[0][f] * pos[j][0] + uni[1][f] * pos[j][1] + uni[2][f] * pos[j][2] + uni[3][f];
      float x = c[0] * uni[4][0] + c[3] * (uni[5][0] - 2048.0f);
      float y = c[1] * uni[4][1] + c[3] * (uni[5][1] - 2048.0f), g = c[3] * 2044.0f;
      in += c[2] >= 0 && c[2] <= c[3] && x <= g && x >= -g && y <= g && y >= -g;
    }
    odd += in != 3;
  }
  mx_dcache_writeback(pos, sizeof pos);
  return odd;
}

static void begin(void) {
  struct mx_pkt p;
  mx_pkt_begin(&p, env, sizeof env, 0);
  mx_pkt_cnt(&p, 0, 0);
  mx_gs_draw_env(&p, 0);
  mx_gs_clear(&p, 0, 0, 0);
  mx_pkt_end(&p, 0, 0);
  CHECK(mx_pkt_finish(&p) > 0);
  mx_pkt_writeback(&p);
  mx_gs_send(env);
}

static u64 *start(const struct mx_shader *s) {
  u64 *c = mx_e_cnt(chain, 1, mx_vif_base(0), mx_vif_offset(s->buf_qw));
  return mx_e_vif4(c, mx_vif_stcycl(1, 1), 0, 0, 0);
}

/* The least time of the chain up to c, in cycles. */
static u32 run(u64 *c) {
  static u32 mark = 0x100;
  u32 best = ~0u;
  mark = (mark + 1) & 0xFFFF;
  c = mx_e_end(c, 0, mx_vif_flush(), mx_vif_mark(mark));
  CHECK(c <= chain + sizeof chain / sizeof *chain);
  mx_dcache_writeback(chain, sizeof chain);
  for (int i = 0; i < 24; i++) {
    MX_R32(MX_VIF_VIF1_MARK) = 0;
    u32 t0 = mx_count(), t;
    mx_dma_chain(MX_CH_VIF1, chain, 1);
    /* the first run finds the end; the others stay off the bus until it is near */
    if (i)
      while (mx_count() - t0 < best - best / 16)
        ;
    do {
      t = mx_count() - t0;
      if (t > 100000000u) {
        mx_printf("a chain did not end\n");
        t_fail++;
        t_done("cliptime");
        mx_exit(1);
      }
    } while ((MX_R32(MX_VIF_VIF1_MARK) & 0xFFFF) != mark);
    mx_dma_wait(MX_CH_VIF1);
    best = t < best ? t : best;
  }
  return best;
}

static u32 one(const struct mx_shader *s, u32 n) {
  u64 *c = mx_shader_e_context(start(s), s, mx_shader_ctx(s, 0), prim, uni);
  return run(mx_shader_e_draw(c, s, prim, streams, n));
}

/* a / b with two decimals */
static void ratio(const char *what, int a, int b) {
  int r = a * 100 / b;
  mx_printf("%s%s%d.%02d", what, r < 0 ? "-" : "", (r < 0 ? -r : r) / 100, (r < 0 ? -r : r) % 100);
}

enum { NOTHING, ENTRIES, SETUP, CODE, SETUP_CODE };
static u32 many(const struct mx_shader *a, const struct mx_shader *b, u32 n, int how, u32 insns) {
  u64 *c = start(a);
  for (u32 i = 0; i < DRAWS; i++) {
    const struct mx_shader *s = i & 1 ? b : a;
    if (how == SETUP || how == SETUP_CODE) {
      c = mx_e_cnt(c, 1, mx_vif_flush(), mx_vif_base(0));
      c = mx_e_vif4(c, mx_vif_offset(s->buf_qw), mx_vif_stcycl(1, 1), 0, 0);
    }
    if (how == CODE || how == SETUP_CODE) {
      c = mx_e_cnt(c, 0, mx_vif_flushe(), 0);
      c = mx_vu_mpg_tags(c, code, insns * 8, 1024);
    }
    c = mx_shader_e_context(c, s, mx_shader_ctx(s, i & 1), prim, uni);
    c = mx_shader_e_draw(c, s, prim, streams, n);
  }
  return run(c);
}

int main(void) {
  mx_gs_init(640, 224);
  const struct mx_shader s = MX_VU_CLIP_SHADER(STDCLIP, stdclip_vu, stdclip_vu_end);
  const struct mx_shader clips = mx_shader_clip(&s);
  static const float m[4][4] = {
      {1.0f, 0, 0, 0}, {0, 1.4f, 0, 0}, {0, 0, 1000.0f / 996.0f, 1.0f}, {0, 0, -4000.0f / 996.0f, 0}};
  memcpy(uni, m, sizeof m);
  mx_shader_viewport(&uni[VU_STDCLIP_VIEWPORT_SCALE], 0, 0, 640, 224, 16000000.0f, 64.0f);
  for (u32 v = 0; v < NV + 4; v++) {
    for (int k = 0; k < 4; k++)
      col[v][k] = 1.0f;
    uv[v][0] = uv[v][1] = 0.5f;
  }
  mx_dcache_writeback(col, sizeof col);
  mx_dcache_writeback(uv, sizeof uv);
  mx_dcache_writeback(uni, sizeof uni);
  mx_dcache_writeback(code, sizeof code);
  CHECK_EQ(VU_STDCLIP_MAX_N, NB);
  prim = (u32)mx_gs_prim(MX_GS_PRIM_TRIANGLE, 1, 0, 0, 0, 0, 0, 0, 0);
  mx_vu_reset(2);
  mx_vif_reset(1);
  mx_vu_forget(1);
  CHECK_EQ(mx_vu_load(1, s.code, s.code_bytes, 0), 1);
  begin();

  mx_printf("all times in cycles; code %u instructions\n", s.code_bytes / 8);
  CHECK_EQ(fill(INSIDE, 0), 0);
  u32 a[2], b[2];
  for (int k = 0; k < 2; k++)
    a[k] = one(k ? &clips : &s, NV), b[k] = one(k ? &clips : &s, NV / 2);
  mx_printf("A. %u vertices inside: %u, with the test %u;", NV, a[0], a[1]);
  ratio(" a vertex ", (int)(a[0] - b[0]), NV / 2);
  ratio(", ", (int)(a[1] - b[1]), NV / 2);
  mx_printf("\n");

  mx_printf("B. more than the same batch inside, for each triangle\n");
  for (int kind = NEAR1; kind < KINDS; kind++) {
    static const u32 ks[] = {1, 2, 4, 8, 13, 26};
    mx_printf("%s:", names[kind]);
    for (u32 i = 0; i < 6; i++) {
      CHECK_EQ(fill(kind, ks[i]), ks[i] * BATCHES);
      u32 t = one(&clips, NV);
      mx_printf(" %u:", ks[i]);
      ratio("", (int)(t - a[1]), (int)(ks[i] * BATCHES));
    }
    mx_printf("\n");
  }

  mx_printf("C. %u draws, a draw; and more than with nothing between\n", DRAWS);
  fill(INSIDE, 0);
  static const u32 ns[] = {12, 78, 312};
  for (u32 i = 0; i < 3; i++) {
    u32 n = ns[i], t0 = many(&s, &s, n, NOTHING, 0), t1 = many(&clips, &clips, n, NOTHING, 0);
    mx_printf("%u vertices: %u, with the test %u\n", n, t0 / DRAWS, t1 / DRAWS);
    ratio("  other entry ", (int)(many(&s, &clips, n, ENTRIES, 0) - (t0 + t1) / 2), DRAWS);
    ratio(", FLUSH ", (int)(many(&s, &s, n, SETUP, 0) - t0), DRAWS);
    mx_printf("\n ");
    static const u32 sz[] = {64, 168, 256, 512, 806, 1024};
    for (u32 j = 0; j < 6; j++) {
      mx_printf(" %u:", sz[j]);
      ratio("", (int)(many(&s, &s, n, CODE, sz[j]) - t0), DRAWS);
      ratio("/", (int)(many(&s, &s, n, SETUP_CODE, sz[j]) - t0), DRAWS);
    }
    mx_printf("   (instructions: code / FLUSH and code)\n");
  }
  mx_vu_forget(1);
  return t_done("cliptime");
}
