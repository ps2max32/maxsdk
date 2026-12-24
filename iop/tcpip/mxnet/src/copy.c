/* lwIP's copy and checksum, by words.

   The data of a received TCP segment starts 2 bytes off a word (its headers are
   54 bytes), and sysclib's memcpy then copies byte by byte: 1460 bytes took 265 us
   on an SCPH-90006, most of what receiving cost. The IOP has no data cache, so an
   unaligned copy reads each word once and shifts, instead of LWL and LWR, which
   read twice (50 against 76 us). docs/iop-drivers.md has the numbers. */

#include "../include/mxcopy.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
#define ADDR(p) ((__UINTPTR_TYPE__)(p))
typedef u32 __attribute__((may_alias)) word;
typedef u16 __attribute__((may_alias)) half;

/* No overlap, as memcpy */
void *mxnet_copy(void *to, const void *from, unsigned int n) {
  u8 *t = to;
  const u8 *f = from;
  if (n >= 16) {
    while (ADDR(t) & 3)
      *t++ = *f++, n--;
    word *d = (word *)t;
    u32 w = n >> 2, off = ADDR(f) & 3;
    t += w * 4, f += w * 4, n &= 3;
    if (!off) {
      const word *s = (const word *)(f - w * 4);
      for (; w >= 8; w -= 8, s += 8, d += 8) {
        d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = s[3];
        d[4] = s[4], d[5] = s[5], d[6] = s[6], d[7] = s[7];
      }
      while (w--)
        *d++ = *s++;
    } else {
      /* only words that hold bytes of the source are read */
      const word *s = (const word *)(f - w * 4 - off);
      u32 r = off * 8, l = 32 - r, p = *s++ >> r;
#define MOVE(i) \
  { \
    u32 v = s[i]; \
    d[i] = p | v << l; \
    p = v >> r; \
  }
      for (; w >= 8; w -= 8, s += 8, d += 8) {
        MOVE(0) MOVE(1) MOVE(2) MOVE(3) MOVE(4) MOVE(5) MOVE(6) MOVE(7)
      }
      for (; w; w--, s++, d++)
        MOVE(0)
    }
  }
  while (n--)
    *t++ = *f++;
  return to;
}

/* The ones' complement sum, folded to 16 bits, not inverted: LWIP_CHKSUM */
unsigned short mxnet_sum(const void *data, int len) {
  const u8 *p = data;
  u32 sum = 0, carry = 0, odd = ADDR(p) & 1;
  if (len <= 0)
    return 0;
  if (odd) /* the bytes change places: swapped back at the end */
    sum = (u32)*p++ << 8, len--;
  if (ADDR(p) & 2 && len >= 2)
    sum += *(const half *)p, p += 2, len -= 2;
  const word *w = (const word *)p;
  u32 n = (u32)len >> 2;
#define ADD(i) \
  { \
    u32 v = w[i]; \
    sum += v; \
    carry += sum < v; \
  }
  for (; n >= 8; n -= 8, w += 8) {
    ADD(0) ADD(1) ADD(2) ADD(3) ADD(4) ADD(5) ADD(6) ADD(7)
  }
  for (; n; n--, w++)
    ADD(0)
  p = (const u8 *)w;
  sum = (sum & 0xFFFF) + (sum >> 16) + carry;
  if (len & 2)
    sum += *(const half *)p, p += 2;
  if (len & 1)
    sum += *p;
  sum = (sum & 0xFFFF) + (sum >> 16);
  sum = (sum & 0xFFFF) + (sum >> 16);
  return (u16)(odd ? sum << 8 | sum >> 8 : sum);
}
