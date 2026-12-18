/* examples/tess: tessh.hlsl, the HLSL mesh shader, against tess.vsm. Both
   tessellate the same bicubic Bezier patches on VU1 at every level N (1-16)
   and send their strips to the GS; then the last two rows of points that each
   left in VU1's memory are compared (colour and screen position, as the GS
   gets them), and in each program the packet of the last strip: its GIF tag
   (NLOOP and EOP) and its vertices, the two rows by turns. tessh.hlsl writes
   its points straight into the strips, so its last two rows are those of its
   last packet. */

#include "tessh.h"
#include "t.h"

extern const u8 tess_vu[], tess_vu_end[];
extern const u8 tessh_vu[], tessh_vu_end[];

#define VU1_MEM ((volatile u32 *)MX_VU1_DATA)
#define HDR_QW 63
#define PATCH_QW 17
#define VSM_ROWS 128    /* tess.vsm: two rows, 34 quadwords each */
#define VSM_PACKETS 196 /* and two packets, 72 quadwords each */
#define H_PACKETS 128   /* tessh.hlsl: four packets, 72 quadwords each */
#define H_TURN 416      /* x: its packet of the last strip */
#define MEM_QW 420

union qw {
  float f[4];
  u32 u[4];
  u64 d[2];
};

static union qw hdr[HDR_QW] MX_ALIGNED(16);
static union qw patch[PATCH_QW] MX_ALIGNED(16);
static u32 pk[1024] MX_ALIGNED(64);
static u32 env[128] MX_ALIGNED(64);
static u32 mem[2][4 * MEM_QW];

/* tess.c's header for level n: a camera 6 units away, the light from the
   upper right */
static void make_header(u32 n) {
  hdr[0].d[0] = mx_giftag(0, 1, (s32)mx_gs_prim(MX_GS_PRIM_TRISTRIP, 1, 0, 0, 0, 0, 0, 0, 0),
                          MX_GIF_FLG_PACKED, 2);
  hdr[0].d[1] = mx_gif_regs2(MX_GIF_REG_RGBAQ, MX_GIF_REG_XYZ2);
  const float D = 6.0f, f = 300.0f, K = 2.4e5f;
  float m[4][4] = {
      {f, 0, 0, 0}, {0, -f, 0, 0}, {-2048, -2048, 0, -1}, {2048 * D, 2048 * D, K / 16, D}};
  for (int c = 0; c < 4; c++)
    for (int r = 0; r < 4; r++)
      hdr[1 + c].f[r] = m[c][r];
  hdr[5] = (union qw){.f = {0.48f, 0.64f, 0.6f, 0}};
  hdr[6] = (union qw){.f = {0.92f, 0.9f, 0.86f, 0}};
  hdr[7] = (union qw){.f = {0.16f, 0.17f, 0.2f, 128}};
  hdr[8] = (union qw){.u = {n, 0x8000u | 2 * (n + 1), 0, 0}};
  hdr[9] = (union qw){.f = {0.26f, 0.35f, 0.9f, 0}};
  hdr[10] = (union qw){.f = {230, 230, 220, 0}};
  hdr[11] = (union qw){.f = {255, 255, 255, 128}};
  for (u32 i = 0; i <= n; i++) {
    float t = (float)i / (float)n, s = 1 - t;
    float *b = hdr[12 + i].f;
    b[0] = s * s * s, b[1] = 3 * t * s * s, b[2] = 3 * t * t * s, b[3] = t * t * t;
    t = t < 0.02f ? 0.02f : t > 0.98f ? 0.98f : t, s = 1 - t;
    float *e = hdr[29 + i].f, *d = hdr[46 + i].f;
    e[0] = s * s * s, e[1] = 3 * t * s * s, e[2] = 3 * t * t * s, e[3] = t * t * t;
    d[0] = -3 * s * s, d[1] = 3 * s * s - 6 * t * s, d[2] = 6 * t * s - 3 * t * t, d[3] = 3 * t * t;
  }
}

/* patch k: a bumped square, about 3 wide, facing the camera */
static void make_patch(int k) {
  patch[0] = (union qw){.f = {218, 214, 204, 1}};
  static const float bump[2][4] = {{0.0f, 0.7f, -0.4f, 0.2f}, {0.5f, -0.6f, 0.9f, -0.3f}};
  for (int a = 0; a < 4; a++)
    for (int b = 0; b < 4; b++)
      patch[1 + 4 * a + b] =
          (union qw){.f = {(float)a - 1.5f, (float)b - 1.5f,
                           bump[k][a] * bump[k][3 - b] + 0.3f * (float)(a == b), 1}};
}

/* one patch at level n through program vu, then VU1's memory into m */
static void run(const u8 *vu, const u8 *vu_end, u32 n, u32 *m) {
  mx_vu_reset(2);
  mx_vu_load(1, vu, (u32)(vu_end - vu), 0);
  struct mx_pkt p;
  mx_pkt_begin(&p, pk, sizeof pk, MX_PKT_VIF);
  mx_pkt_cnt(&p, mx_vif_stcycl(1, 1), mx_vif_base(64));
  mx_pkt_vif(&p, mx_vif_offset(24));
  mx_pkt_unpack(&p, MX_UNPACK_V4_32, 0, HDR_QW, 0, hdr[0].u);
  mx_pkt_unpack(&p, MX_UNPACK_V4_32, 0, PATCH_QW, MX_UNPACK_FLG, patch[0].u);
  mx_pkt_vif(&p, mx_vif_mscal(0));
  /* the end of the DMA is not the end of the program: FLUSH waits for it and
     its strips, then a FINISH through PATH2 says that VU1 has stopped */
  mx_pkt_vif(&p, mx_vif_flush());
  mx_pkt_direct(&p, 2);
  mx_gs_finish_ad(&p);
  mx_pkt_end(&p, 0, 0);
  CHECK(mx_pkt_finish(&p) > 0);
  mx_pkt_writeback(&p);
  u32 f0 = mx_gs.finish;
  mx_dma_chain(MX_CH_VIF1, pk, 1);
  CHECK(mx_dma_wait(MX_CH_VIF1) == 0);
  CHECK(mx_gs_wait_finish(f0, 1) == 0);
  for (u32 i = 0; i < 4 * MEM_QW; i++)
    m[i] = VU1_MEM[i];
}

/* tessh.hlsl's packet of the last strip */
static const u32 *last_packet(const u32 *m) {
  return m + 4 * (H_PACKETS + 72 * (m[4 * H_TURN] & 3));
}

/* point i of row j (n - 1 or n): its colour, then its position. tess.vsm
   keeps row 0 at 162, row 1 at 128; tessh.hlsl's rows are in its last
   packet, by turns */
static const u32 *point(const u32 *m, int hlsl, u32 n, u32 j, u32 i) {
  if (hlsl)
    return last_packet(m) + 4 * ((j == n ? 3 : 1) + 4 * i);
  return m + 4 * (VSM_ROWS + ((j & 1) ? 0 : 34) + 2 * i);
}

static int tag_ok(const u32 *q, u32 n) {
  return q[0] == (0x8000u | 2 * (n + 1)) && q[1] == hdr[0].u[1] && q[2] == hdr[0].u[2] &&
         q[3] == hdr[0].u[3];
}

/* the packet of the last strip: its tag, then rows n - 1 and n by turns */
static int strip_ok(const u32 *m, int hlsl, u32 n) {
  if (hlsl)
    return tag_ok(last_packet(m), n);
  for (u32 at = VSM_PACKETS; at <= VSM_PACKETS + 72; at += 72) {
    const u32 *q = m + 4 * at;
    int ok = tag_ok(q, n);
    for (u32 i = 0; ok && i <= n; i++)
      for (u32 w = 0; w < 4; w++)
        ok &= q[4 * (1 + 4 * i) + w] == point(m, 0, n, n - 1, i)[w] &&
              q[4 * (2 + 4 * i) + w] == point(m, 0, n, n - 1, i)[4 + w] &&
              q[4 * (3 + 4 * i) + w] == point(m, 0, n, n, i)[w] &&
              q[4 * (4 + 4 * i) + w] == point(m, 0, n, n, i)[4 + w];
    if (ok)
      return 1;
  }
  return 0;
}

static s32 absd(u32 a, u32 b) {
  s32 d = (s32)a - (s32)b;
  return d < 0 ? -d : d;
}

int main(void) {
  mx_gs_init(640, 224);
  struct mx_pkt p;
  mx_pkt_begin(&p, env, sizeof env, 0);
  mx_pkt_cnt(&p, 0, 0);
  mx_gs_draw_env(&p, 0);
  mx_gs_clear(&p, 0, 0, 0);
  mx_pkt_end(&p, 0, 0);
  mx_pkt_finish(&p);
  mx_pkt_writeback(&p);
  mx_gs_send(env);

  s32 maxc = 0, maxp = 0;
  int bad = 0;
  for (int k = 0; k < 2; k++)
    for (u32 n = 1; n <= 16; n++) {
      make_header(n);
      make_patch(k);
      run(tess_vu, tess_vu_end, n, mem[0]);
      run(tessh_vu, tessh_vu_end, n, mem[1]);
      for (int h = 0; h < 2; h++)
        if (!strip_ok(mem[h], h, n)) {
          mx_printf("tessh: patch %d level %u: %s's last strip is not in a packet\n", k, n,
                    h ? "tessh.hlsl" : "tess.vsm");
          bad++;
        }
      for (u32 j = n - 1; j <= n; j++) {
        for (u32 i = 0; i <= n; i++) {
          const u32 *ca = point(mem[0], 0, n, j, i), *cb = point(mem[1], 1, n, j, i);
          const u32 *pa = ca + 4, *pb = cb + 4;
          s32 dc = 0, dp = 0;
          for (int w = 0; w < 4; w++) {
            s32 d = absd(ca[w], cb[w]);
            dc = d > dc ? d : dc;
          }
          for (int w = 0; w < 3; w++) {
            s32 d = absd(pa[w], pb[w]);
            dp = d > dp ? d : dp;
          }
          /* w of XYZ2: only ADC (bit 15) is read */
          if (dc > 2 || dp > 4 || ((pa[3] ^ pb[3]) & 0x8000)) {
            if (bad < 8)
              mx_printf("tessh: patch %d level %u point %u,%u: rgba %d %d %d %d / %d %d %d %d, "
                        "xyz %d %d %d %x / %d %d %d %x\n",
                        k, n, i, j, ca[0], ca[1], ca[2], ca[3], cb[0], cb[1], cb[2], cb[3], pa[0],
                        pa[1], pa[2], pa[3], pb[0], pb[1], pb[2], pb[3]);
            bad++;
          }
          maxc = dc > maxc ? dc : maxc;
          maxp = dp > maxp ? dp : maxp;
        }
      }
    }
  CHECK_EQ(bad, 0);
  mx_printf("tessh: largest difference to tess.vsm: colour %d, position %d/16 pixel; %d wrong\n",
            maxc, maxp, bad);
  return t_done("tessh");
}
