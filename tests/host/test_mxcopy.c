/* iop/tcpip/mxnet/src/copy.c, lwIP's copy and checksum, against a byte at a time:
   every alignment of both ends, every short length and some long ones. */

#include <stdlib.h>
#include <string.h>
#include "test.h"
#include "../../iop/tcpip/mxnet/src/copy.c"

static u16 plain_sum(const u8 *p, u32 n) {
  u32 s = 0;
  for (u32 i = 0; i < n; i++)
    s += i & 1 ? (u32)p[i] << 8 : p[i];
  while (s >> 16)
    s = (s & 0xFFFF) + (s >> 16);
  return (u16)s;
}

static void one(const u8 *from, u32 off, u32 to, u32 n) {
  static u8 got[2048] __attribute__((aligned(8))), want[2048];
  memset(got, 0xA5, sizeof got);
  memset(want, 0xA5, sizeof want);
  for (u32 i = 0; i < n; i++)
    want[8 + to + i] = from[off + i];
  CHECK_EQ(mxnet_copy(got + 8 + to, from + off, n) == got + 8 + to, 1);
  CHECK_EQ(memcmp(got, want, sizeof got), 0);
  CHECK_EQ(mxnet_sum(from + off, (int)n), plain_sum(from + off, n));
}

void test_mxcopy(void) {
  static u8 from[2048] __attribute__((aligned(8)));
  for (int fill = 0; fill < 3; fill++) { /* noise, all ones (every carry), zeros */
    srand(1);
    for (u32 i = 0; i < sizeof from; i++)
      from[i] = fill == 0 ? (u8)(rand() >> 7) : fill == 1 ? 0xFF : 0;
    for (u32 off = 0; off < 4; off++)
      for (u32 to = 0; to < 4; to++) {
        for (u32 n = 0; n < 140; n++)
          one(from, off, to, n);
        for (u32 n = 1440; n < 1480; n++)
          one(from, off, to, n);
      }
  }
  CHECK_EQ(mxnet_sum(from, -1), 0);
}
