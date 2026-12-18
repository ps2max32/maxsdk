/* Branches on float comparisons and integer vectors (LLVM's VU target, flags.hlsl) on VU0 against
   the EE: values that are equal, of both signs, close together, and +0.0 and -0.0. */

#include "t.h"
#include "flags.h"

extern const u8 flags_vu[], flags_vu_end[];

#define NS 1024
struct item {
  float v[4], r[4], sum[4];
  s32 bits[4];
};
static struct item in[NS] MX_ALIGNED(64), vu[NS] MX_ALIGNED(64);
static u32 hdr[8] MX_ALIGNED(16);

static u32 bits(float f) {
  union {
    float f;
    u32 u;
  } x = {f};
  return x.u;
}

static float from_bits(u32 u) {
  union {
    u32 u;
    float f;
  } x = {u};
  return x.f;
}

int main(void) {
  struct mx_kernel k = MX_VU_KERNEL(FLAGS, 0, flags_vu, flags_vu_end);
  mx_vu_reset(1);
  mx_vu_load(0, k.code, k.code_bytes, 0);
  /* small numbers of few bits, so that the sums are exact */
  const float val[8] = {0.0f, from_bits(0x80000000), 1.0f, -1.0f, 0.5f, 2.0f, -3.0f, 1.25f};
  u32 seed = 5;
  for (int i = 0; i < NS; i++)
    for (int f = 0; f < 4; f++) {
      seed = seed * 1103515245u + 12345u;
      in[i].v[f] = val[seed >> 20 & 7];
      in[i].r[f] = -100.0f;
    }
  mx_dcache_writeback(in, sizeof in);
  static struct mx_vuq q;
  mx_vuq_init(&q, 0, 1);
  mx_vuq_readback_spr(&q, (void *)0x70000000, 0x2000);
  u32 per = mx_kernel_max_items(&k);
  for (u32 at = 0; at < NS; at += per) {
    u32 n = NS - at < per ? NS - at : per;
    mx_event e = mx_vuq_batch(&q, &k, hdr, &in[at], n);
    CHECK(mx_vuq_wait(&q, e) == 0);
    mx_vuq_read(&q, &k, &vu[at], n);
  }
  mx_vuq_release(&q);
  int bad = 0;
  for (int i = 0; i < NS; i++) {
    const float *v = in[i].v;
    float s[4], r[4] = {-100.0f, -100.0f, -100.0f, -100.0f};
    for (int f = 0; f < 4; f++)
      s[f] = v[f] * v[(f + 1) & 3] + v[3 - f];
    if (v[0] < v[1]) r[0] = v[0] + 1.0f;
    for (int f = 0; f < 4; f++)
      s[f] += v[f] * 3.0f;
    if (v[0] >= v[3]) r[1] = s[0];
    if (v[2] == v[3])
      r[2] = 5.0f;
    else if (v[2] <= 0.0f)
      r[2] = 7.0f;
    for (int f = 0; f < 4; f++)
      s[f] = s[f] * v[0] + v[f];
    if (s[1] > s[2]) r[3] = s[1] - s[2];
    s32 b[4] = {(s32)(v[1] * 16.0f), 128, (s32)(v[2] * 16.0f), 0};
    if (v[1] != 0.0f) b[0] = 100000, b[1] = 1, b[2] = -40000, b[3] = 0x3F800000;
    for (int f = 0; f < 4; f++) {
      if (vu[i].r[f] != r[f] && bad++ < 8)
        mx_printf("flags: item %d r%d %x, expected %x (v %x %x %x %x)\n", i, f, bits(vu[i].r[f]),
                  bits(r[f]), bits(v[0]), bits(v[1]), bits(v[2]), bits(v[3]));
      if (vu[i].sum[f] != s[f] && bad++ < 8)
        mx_printf("flags: item %d sum%d %x, expected %x\n", i, f, bits(vu[i].sum[f]), bits(s[f]));
      if (vu[i].bits[f] != b[f] && bad++ < 8)
        mx_printf("flags: item %d bits%d %x, expected %x\n", i, f, vu[i].bits[f], b[f]);
    }
  }
  CHECK(bad == 0);
  mx_printf("flags: %d of %d wrong\n", bad, 12 * NS);
  return t_done("flags");
}
