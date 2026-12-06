/* Clears the dither flags of an AC-3 stream (A/52 5.4.3.2), for the
   fixtures of tests/ps2/ac3.c (tools/mpeg-fixtures.sh): with them a
   decoder fills the mantissas of no bits with noise of its own, so two
   decoders' samples differ there. The frames' CRCs are not made again.
   Built for the PC: cc -O2 -Iee/include -o ac3-nodither tools/ac3-nodither.c
     ac3-nodither <in.ac3> <out.ac3> */

#include <stdio.h>
#include <stdlib.h>

static unsigned *flags, nflags, frame_at;
#define AC3_DITHER_FLAG(d) (flags[nflags++] = frame_at * 8 + (d)->bits)

#include "../ee/src/audio/ac3.c"

static struct mx_ac3 dec;
static s16 out[MX_AC3_SAMPLES * 2];

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s <in.ac3> <out.ac3>\n", argv[0]);
    return 2;
  }
  FILE *f = fopen(argv[1], "rb");
  if (!f)
    return 1;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8 *b = malloc(n);
  if (!b || fread(b, 1, n, f) != (size_t)n)
    return 1;
  fclose(f);
  flags = malloc(n / 2 * sizeof *flags);
  mx_ac3_init(&dec);
  for (u32 pos = 0; pos < (u32)n;) {
    u32 got, rate;
    frame_at = pos;
    u32 used = mx_ac3_decode(&dec, b + pos, (u32)n - pos, out, &got, &rate);
    if (!used)
      break;
    pos += used;
  }
  for (u32 i = 0; i < nflags; i++)
    b[flags[i] >> 3] &= (u8)~(0x80 >> (flags[i] & 7));
  f = fopen(argv[2], "wb");
  if (!f || fwrite(b, 1, n, f) != (size_t)n)
    return 1;
  fclose(f);
  return 0;
}
