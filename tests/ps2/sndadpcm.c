/* mx/snd.h: the ADPCM streams. Listen for, in turn:
     stream 0 at 22050 Hz: 440 Hz left, 660 Hz right, 3 seconds;
     a crossfade to stream 1 (550 Hz both sides, 44100 Hz) over 1 second;
     stream 1 alone, 1 second, then its data ends (silence);
     stream 0 again from a stop, a short last pair.
   Checked: the voices' mix has the tone, played counts at the rate (22050
   and 44100 a second), no silence while fed, silence counted (and played
   still) after the end, a stop counts from 0, the voices go back to the
   channels at the close. */

#include "t.h"
#include <mx/snd.h>

#define SECS 6
#define N0 (22050 * SECS)
#define N1 (44100 * 3)
#define HALF MX_SND_ADPCM_HALF
#define PAIRS(n) ((MX_SND_ADPCM_SIZE(n) + HALF - 1) / HALF)

static s16 pcm[N1];
static u8 side[2][PAIRS(N1) * HALF];
static u8 s0[PAIRS(N0) * MX_SND_ADPCM_PAIR], s1[PAIRS(N1) * MX_SND_ADPCM_PAIR];

static void sine(s16 *x, u32 n, float freq, float rate, float amp) {
  float w = 6.2831853f * freq / rate, w2 = w * w;
  float c = 1 - w2 / 2 + w2 * w2 / 24, s = w - w * w2 / 6 + w * w2 * w2 / 120;
  float re = 1, im = 0;
  for (u32 i = 0; i < n; i++) {
    x[i] = (s16)(im * amp);
    float nr = re * c - im * s, ni = re * s + im * c;
    re = nr, im = ni;
    if ((i & 1023) == 1023) {
      float m = 1 / __builtin_sqrtf(re * re + im * im);
      re *= m, im *= m;
    }
  }
}

/* a stereo stream in pairs: left at fl, right at fr; returns its bytes */
static u32 make(u8 *out, u32 n, float rate, float fl, float fr) {
  float f[2] = {fl, fr};
  u32 pairs = PAIRS(n);
  for (int s = 0; s < 2; s++) {
    sine(pcm, n, f[s], rate, 10000);
    memset(side[s], 0, pairs * HALF);
    mx_snd_encode(pcm, n, side[s], 0);
  }
  for (u32 p = 0; p < pairs; p++) {
    memcpy(out + p * 2 * HALF, side[0] + p * HALF, HALF);
    memcpy(out + p * 2 * HALF + HALF, side[1] + p * HALF, HALF);
  }
  return pairs * 2 * HALF;
}

static void mix(int core, int right, u32 *crossings, int *peak) {
  extern int mx__snd_peek(u32 spu, void *dst, u32 bytes);
  static s16 m[512];
  *crossings = 0, *peak = 0;
  if (mx__snd_peek((core ? 0x3000 : 0x2000) + (right ? 0x400 : 0), m, 1024) < 0)
    return;
  for (int i = 0; i < 512; i++) {
    int a = m[i] < 0 ? -m[i] : m[i];
    *peak = a > *peak ? a : *peak;
    if (i && (m[i - 1] < 0) != (m[i] < 0))
      (*crossings)++;
  }
}

static void wait_ms(u32 ms) { mx_sleep_us(ms * 1000); }

/* feed stream n from data (bytes) at *pos as there is room */
static void feed(int n, const u8 *data, u32 bytes, u32 *pos) {
  if (*pos < bytes)
    *pos += mx_snd_adpcm_queue(n, data + *pos, bytes - *pos);
}

extern u32 mx__snd_adpcm_silent(int n);

int main(void) {
  u32 b0 = make(s0, N0, 22050, 440, 660);
  u32 b1 = make(s1, N1, 44100, 550, 550);
  CHECK(mx_snd_init() == 0);
  CHECK(mx_snd_adpcm_open(2, 22050) < 0);
  CHECK(mx_snd_adpcm_open(0, 22050) == 0);
  if (t_fail)
    return t_done("sndadpcm");
  CHECK_EQ(mx_snd_adpcm_room(0), 2 * MX_SND_ADPCM_PAIR);
  CHECK_EQ(mx_snd_adpcm_played(0), 0);

  /* stream 0, 3 s */
  u32 p0 = 0, p1 = 0, t0 = mx_count();
  feed(0, s0, b0, &p0);
  u32 played_at_1s = 0;
  while (mx_count() - t0 < 3 * MX_EE_HZ) {
    feed(0, s0, b0, &p0);
    if (!played_at_1s && mx_count() - t0 >= MX_EE_HZ)
      played_at_1s = mx_snd_adpcm_played(0);
    wait_ms(15);
  }
  u32 pl = mx_snd_adpcm_played(0);
  u32 cl, cr;
  int pkl, pkr;
  mix(0, 0, &cl, &pkl);
  mix(0, 1, &cr, &pkr);
  mx_printf("adpcm: stream 0 played %u in 2 s (44100), mix left %u crossings (440 Hz: 9), right %u (660 Hz: 14), "
            "peaks %d %d, silent %u\n",
            pl - played_at_1s, cl, cr, pkl, pkr, mx__snd_adpcm_silent(0));
  CHECK(pl - played_at_1s > 42000 && pl - played_at_1s < 46200);
  CHECK(cl >= 7 && cl <= 12 && cr >= 12 && cr <= 17 && pkl > 2000 && pkr > 2000);
  CHECK_EQ(mx__snd_adpcm_silent(0), 0);

  /* the crossfade to stream 1 at 44100 Hz */
  CHECK(mx_snd_adpcm_open(1, 44100) == 0);
  mx_snd_adpcm_volume(1, 0);
  t0 = mx_count();
  u32 p1_start = 0;
  while (mx_count() - t0 < 2 * MX_EE_HZ) {
    u32 ms = (mx_count() - t0) / (MX_EE_HZ / 1000);
    int v = ms >= 1000 ? MX_SND_VOL_MAX : (int)(ms * MX_SND_VOL_MAX / 1000);
    mx_snd_adpcm_volume(0, MX_SND_VOL_MAX - v);
    mx_snd_adpcm_volume(1, v);
    feed(0, s0, b0, &p0);
    feed(1, s1, b1, &p1);
    if (!p1_start && ms >= 1000)
      p1_start = mx_snd_adpcm_played(1);
    wait_ms(15);
  }
  u32 r1 = mx_snd_adpcm_played(1) - p1_start;
  mix(0, 0, &cl, &pkl);
  mx_printf("adpcm: stream 1 played %u in 1 s (44100), mix %u crossings (550 Hz: 12), peak %d, silent %u %u\n",
            r1, cl, pkl, mx__snd_adpcm_silent(0), mx__snd_adpcm_silent(1));
  CHECK(r1 > 41000 && r1 < 47000);
  CHECK(cl >= 10 && cl <= 14);
  CHECK_EQ(mx__snd_adpcm_silent(0) + mx__snd_adpcm_silent(1), 0);
  mx_snd_adpcm_close(0);

  /* stream 1 runs out: silence, played stays */
  t0 = mx_count();
  while (p1 < b1 && mx_count() - t0 < 4 * MX_EE_HZ) {
    feed(1, s1, b1, &p1);
    wait_ms(15);
  }
  wait_ms(1500);
  u32 e1 = mx_snd_adpcm_played(1);
  wait_ms(300);
  u32 e2 = mx_snd_adpcm_played(1);
  mix(0, 0, &cl, &pkl);
  mx_printf("adpcm: stream 1 ended: played %u then %u (%u queued), silent %u, mix peak %d\n", e1, e2,
            (u32)(PAIRS(N1) * MX_SND_ADPCM_HALF / 16 * 28), mx__snd_adpcm_silent(1), pkl);
  CHECK(e1 == e2 && e1 == PAIRS(N1) * MX_SND_ADPCM_HALF / 16 * 28);
  CHECK(mx__snd_adpcm_silent(1) > 0 && pkl < 100);

  /* stop: from 0; a stream again, with a short last pair */
  mx_snd_adpcm_stop(1);
  CHECK_EQ(mx_snd_adpcm_played(1), 0);
  CHECK_EQ(mx_snd_adpcm_queue(1, s1, MX_SND_ADPCM_PAIR + 512), MX_SND_ADPCM_PAIR + 512);
  wait_ms(400);
  u32 sp = mx_snd_adpcm_played(1);
  mx_printf("adpcm: after a stop: played %u (two pairs, %u)\n", sp, 2 * MX_SND_ADPCM_HALF / 16 * 28);
  CHECK_EQ(sp, 2 * MX_SND_ADPCM_HALF / 16 * 28);
  mx_snd_adpcm_close(1);

  /* the voices are the channels' again: every voice a channel */
  static struct mx_snd_sample tone;
  static u8 a[MX_SND_ADPCM_SIZE(2240)];
  sine(pcm, 2240, 660, 48000, 2000);
  CHECK(mx_snd_load(&tone, a, mx_snd_encode(pcm, 2240, a, 1), 48000) == 0);
  int got = 0;
  for (int i = 0; i < MX_SND_VOICES; i++)
    got += mx_snd_ch_play(&tone, 48000, 100, 100, 1) > 0;
  mx_snd_commit();
  CHECK_EQ(got, MX_SND_VOICES);
  wait_ms(50);
  mx_snd_free(&tone);
  extern volatile u32 mx__snd_dropped;
  CHECK_EQ(mx__snd_dropped, 0);
  return t_done("sndadpcm");
}
