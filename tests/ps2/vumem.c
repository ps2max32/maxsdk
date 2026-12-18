/* A compute program over VU data memory (VU_MEMORY, vumem.hlsl): VU1 reads
   sprites from the VIF1 double buffer (XTOP), drops some of them with a branch
   on a float comparison and the clipping flags, and sends the GIF packet that
   it made (XGKICK). MSCNT starts it for every buffer after the first. */

#include "t.h"
#include "vumem.h"

extern const u8 vumem_vu[], vumem_vu_end[];

#define NB 6 /* batches: rows of sprites */
#define NS 8 /* of a batch */
static u32 pk[1024] MX_ALIGNED(64);
static u32 env[128] MX_ALIGNED(64);
static u32 px[64] MX_ALIGNED(64);

static u32 red(u32 b, u32 i) { return 16 * b + 2 * i + 1; }

/* what w of a sprite is: drawn for 0 < w <= 1 */
static float select_(u32 b, u32 i) {
  static const float w[7] = {1.0f, -1.0f, 0.5f, 2.0f, 0.0f, 0.25f, -0.0f};
  return b == 3 ? -1.0f : w[(3 * b + i) % 7];
}

int main(void) {
  mx_gs_init(640, 224);
  mx_vu_reset(2);
  mx_vu_load(1, vumem_vu, (u32)(vumem_vu_end - vumem_vu), 0);
  struct mx_pkt p;
  mx_pkt_begin(&p, env, sizeof env, 0);
  mx_pkt_cnt(&p, 0, 0);
  mx_gs_draw_env(&p, 0);
  mx_gs_clear(&p, 0, 0, 0);
  mx_pkt_end(&p, 0, 0);
  mx_pkt_finish(&p);
  mx_pkt_writeback(&p);
  mx_gs_send(env);

  static union {
    u32 u[12];
    float f[12];
    u64 d[6];
  } frame MX_ALIGNED(16);
  frame.d[0] = mx_giftag(0, 0, (s32)mx_gs_prim(MX_GS_PRIM_SPRITE, 0, 0, 0, 0, 0, 0, 0, 0),
                         MX_GIF_FLG_PACKED, 3);
  frame.d[1] = mx_gif_regs3(MX_GIF_REG_RGBAQ, MX_GIF_REG_XYZ2, MX_GIF_REG_XYZ2);
  frame.f[4] = (float)mx_gs_px(0) / 16.0f, frame.f[5] = (float)mx_gs_py(0) / 16.0f;
  frame.f[8] = 20.0f, frame.f[9] = 10.0f;

  static union {
    u32 u[4 * (NS + 1)];
    float f[4 * (NS + 1)];
  } in[NB] MX_ALIGNED(16);
  mx_pkt_begin(&p, pk, sizeof pk, MX_PKT_VIF);
  mx_pkt_cnt(&p, mx_vif_stcycl(1, 1), mx_vif_base(VU_VUMEM_DATA_AT));
  mx_pkt_vif(&p, mx_vif_offset(100));
  mx_pkt_unpack(&p, MX_UNPACK_V4_32, VU_VUMEM_TAG, 3, 0, frame.u);
  for (u32 b = 0; b < NB; b++) {
    in[b].u[0] = NS;
    for (u32 i = 0; i < NS; i++) {
      float *v = &in[b].f[4 * (i + 1)];
      v[0] = (float)(20 + 40 * i), v[1] = (float)(20 + 20 * b);
      v[2] = (float)red(b, i), v[3] = select_(b, i);
    }
    mx_pkt_unpack(&p, MX_UNPACK_V4_32, 0, NS + 1, MX_UNPACK_FLG, in[b].u);
    mx_pkt_vif(&p, b ? mx_vif_mscnt() : mx_vif_mscal(VU_VUMEM_ENTRY));
  }
  mx_pkt_vif(&p, mx_vif_flush());
  mx_pkt_end(&p, 0, 0);
  CHECK(mx_pkt_finish(&p) > 0);
  mx_pkt_writeback(&p);
  mx_dma_chain(MX_CH_VIF1, pk, 1);
  CHECK(mx_dma_wait(MX_CH_VIF1) == 0);

  /* FINISH over PATH3, then read the sprites back */
  mx_pkt_begin(&p, env, sizeof env, 0);
  mx_pkt_end(&p, 0, 0);
  mx_gs_finish_ad(&p);
  mx_pkt_finish(&p);
  mx_pkt_writeback(&p);
  u32 f0 = mx_gs.finish;
  mx_gs_send(env);
  CHECK(mx_gs_wait_finish(f0, 1) == 0);
  int bad = 0, drawn = 0;
  for (u32 b = 0; b < NB; b++)
    for (u32 i = 0; i < NS; i++) {
      u32 x = 30 + 40 * i, x0 = x & ~31u;
      mx_gs_download(px, MX_GS_PAGE(mx_gs.fbp[0]), mx_gs.fbw, MX_GS_PSM_CT32, x0, 25 + 20 * b, 32,
                     1);
      u32 got = px[x - x0], want = 0x80000000u | 0x20u << 16 | 0xFFu << 8 | red(b, i);
      float w = select_(b, i);
      int draw = w > 0.0f && w <= 1.0f;
      drawn += draw;
      if ((got == want) != draw) {
        mx_printf("vumem: sprite %u of batch %u: %08x, %s %08x\n", i, b, got,
                  draw ? "expected" : "not", want);
        bad++;
      }
    }
  CHECK_EQ(bad, 0);
  mx_printf("vumem: %d sprites drawn, %d wrong\n", drawn, bad);
  return t_done("vumem");
}
