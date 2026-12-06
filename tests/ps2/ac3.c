/* AC-3 (<mx/ac3.h>) against ffmpeg's decoding of the same frames
   (tools/mpeg-fixtures.sh; their dither flags cleared, so that no noise of
   a decoder's own is in the samples): both in floating point, so the
   samples differ by a rounding at most. */

#include <mx/ac3.h>

#include "t.h"

static const u8 st[] = {
#embed "data/ac3_st.ac3"
};
static const u8 st_pcm[] = {
#embed "data/ac3_st.pcm"
};
static const u8 s51[] = {
#embed "data/ac3_51.ac3"
};
static const u8 s51_pcm[] = {
#embed "data/ac3_51.pcm"
};

static struct mx_ac3 dec;
static s16 out[MX_AC3_SAMPLES * 2];

/* from: the first frame compared (ffmpeg's ran on from frames before) */
static void stream(const char *name, const u8 *file, u32 size, const u8 *pcm, u32 pcm_size, u32 want_rate,
                   u32 from) {
  mx_ac3_init(&dec);
  u32 pos = 0, frames = 0, worst = 0, cycles = 0;
  u64 n = 0;
  while (pos < size) {
    u32 got, rate = 0, t0 = mx_count();
    u32 used = mx_ac3_decode(&dec, file + pos, size - pos, out, &got, &rate);
    cycles += mx_count() - t0;
    if (!used)
      break;
    pos += used;
    if (!got)
      continue;
    CHECK_EQ(got, MX_AC3_SAMPLES);
    CHECK_EQ(rate, want_rate);
    for (u32 i = 0; i < got * 2 && frames >= from; i++) {
      u32 b = (frames * MX_AC3_SAMPLES * 2 + i) * 2;
      if (b + 2 > pcm_size)
        break;
      int d = out[i] - (s16)(pcm[b] | pcm[b + 1] << 8);
      d = d < 0 ? -d : d;
      worst = (u32)d > worst ? (u32)d : worst;
      n++;
    }
    frames++;
  }
  mx_printf("ac3: %s: %u frames, largest difference to ffmpeg's %u of 32768; %u us a frame\n", name, frames, worst,
            frames ? (u32)((u64)cycles * 1000000 / 294912000 / frames) : 0);
  CHECK_EQ(frames, 12);
  CHECK_EQ(n, (u64)(12 - from) * MX_AC3_SAMPLES * 2);
  CHECK(worst <= 2);
}

int main(void) {
  stream("44.1 kHz stereo, 96 kbit/s (coupling, rematrixing)", st, sizeof st, st_pcm, sizeof st_pcm, 44100, 0);
  stream("48 kHz 5.1, 448 kbit/s (short blocks), mixed to two", s51, sizeof s51, s51_pcm, sizeof s51_pcm, 48000, 1);
  /* bytes that are no frame are passed over; a frame cut off waits */
  static u8 junk[64 + 2048];
  junk[3] = 0x0B; /* half a sync word */
  memcpy(junk + 64, s51, 2048);
  u32 got, rate, first = mx_ac3_decode(&dec, junk, sizeof junk, out, &got, &rate);
  CHECK_EQ(got, 0);
  CHECK_EQ(first, 64);
  CHECK_EQ(mx_ac3_decode(&dec, s51, 1000, out, &got, &rate), 0);
  return t_done("ac3");
}
