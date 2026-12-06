#ifndef MX_MP3_H
#define MX_MP3_H

/* MPEG audio layer III ("MP3": ISO 11172-3, and the half and quarter sample
   rates of ISO 13818-3 and MPEG 2.5) decoded on the EE in floating point:
   frames of 1152 samples at 32, 44.1 or 48 kHz, 576 at 8 to 24 kHz; mono,
   stereo, joint stereo (mid/side, intensity). Not free format.

   <mx/movie.h> plays it from an AVI (the sound of most Xvid and DivX films).
   A frame's main data may begin in the frames before it (the bit
   reservoir): after mx_mp3_init (a seek) the first frames can come out as
   silence. */

#include <mx/types.h>

#define MX_MP3_SAMPLES 1152 /* a frame at most, each channel */

struct mx_mp3 {
  float over[2][576]; /* the second halves of the last granule's IMDCTs */
  float v[2][1024];   /* the synthesis filter's memory, a ring */
  u32 pos;
  u32 res_have;       /* bytes in res */
  u8 res[2048 + 8];   /* the main data of the frames before (and zeros after) */
  /* a granule's work (in here, not on a thread's stack) */
  s32 q[2][576];
  float xr[2][576], tmp[576], pcm[18][32];
};

void mx_mp3_init(struct mx_mp3 *d);

/* Decode the frame at the start of data. Returns the bytes it took, with
   *frames 1152 or 576 and out filled: that many pairs of left and right (a
   mono frame in both), *rate its samples a second. Bytes that are no layer
   III frame are passed over up to the next one: the bytes taken with
   *frames 0. Returns 0 when the frame is not all in data yet. */
u32 mx_mp3_decode(struct mx_mp3 *d, const u8 *data, u32 bytes, s16 *out, u32 *frames, u32 *rate);

/* data starts with an MPEG audio frame header: its layer (1, 2 or 3), else 0 */
static inline u32 mx_mpa_layer(const u8 *data) {
  return data[0] == 0xFF && (data[1] & 0xE0) == 0xE0 && (data[1] & 6) ? 4 - (data[1] >> 1 & 3) : 0;
}

#endif
