/* MPEG audio layer III (<mx/mp3.h>) against ffmpeg's decoding of the same
   frames (tools/mpeg-fixtures.sh): both in floating point, so the samples
   differ by a rounding at most. */

#include <mx/mp3.h>

#include "t.h"

static const u8 js[] = {
#embed "data/mp3_js.mp3"
};
static const u8 js_pcm[] = {
#embed "data/mp3_js.pcm"
};
static const u8 lsf[] = {
#embed "data/mp3_lsf.mp3"
};
static const u8 lsf_pcm[] = {
#embed "data/mp3_lsf.pcm"
};

static struct mx_mp3 dec;
static s16 out[MX_MP3_SAMPLES * 2];

/* channels: of the reference (the decoder gives a mono frame twice) */
static void stream(const char *name, const u8 *file, u32 size, const u8 *pcm, u32 pcm_size, u32 want_rate,
                   u32 want_samples, u32 channels) {
  mx_mp3_init(&dec);
  u32 pos = 0, frames = 0, worst = 0, cycles = 0, at = 0;
  u64 n = 0;
  while (pos < size) {
    u32 got, rate = 0, t0 = mx_count();
    u32 used = mx_mp3_decode(&dec, file + pos, size - pos, out, &got, &rate);
    cycles += mx_count() - t0;
    if (!used)
      break;
    pos += used;
    if (!got)
      continue;
    CHECK_EQ(got, want_samples);
    CHECK_EQ(rate, want_rate);
    for (u32 i = 0; i < got; i++, at++)
      for (u32 c = 0; c < channels; c++) {
        u32 b = (at * channels + c) * 2;
        if (b + 2 > pcm_size)
          continue;
        int want = (s16)(pcm[b] | pcm[b + 1] << 8), d = out[i * 2 + c] - want;
        d = d < 0 ? -d : d;
        worst = (u32)d > worst ? (u32)d : worst;
        n++;
      }
    if (channels == 1)
      CHECK_EQ(out[101], out[100]);
    frames++;
  }
  mx_printf("mp3: %s: %u frames, largest difference to ffmpeg's %u of 32768; %u us a frame\n", name, frames,
            worst, frames ? (u32)((u64)cycles * 1000000 / 294912000 / frames) : 0);
  CHECK(frames >= 8);
  CHECK(n * 2 >= pcm_size - 2 * channels * want_samples);
  CHECK(worst <= 2);
}

int main(void) {
  stream("44.1 kHz joint stereo, 128 kbit/s", js, sizeof js, js_pcm, sizeof js_pcm, 44100, 1152, 2);
  stream("22.05 kHz mono, 32 kbit/s (MPEG-2)", lsf, sizeof lsf, lsf_pcm, sizeof lsf_pcm, 22050, 576, 1);
  /* bytes that are no frame (the file's ID3 tag) are passed over; a frame
     cut off waits */
  u32 got, rate, first = mx_mp3_decode(&dec, js, sizeof js, out, &got, &rate);
  CHECK_EQ(got, 0);
  CHECK_EQ(mx_mpa_layer(js + first), 3);
  CHECK_EQ(mx_mp3_decode(&dec, js + first, 100, out, &got, &rate), 0);
  return t_done("mp3");
}
