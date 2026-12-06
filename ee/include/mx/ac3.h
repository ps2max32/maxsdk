#ifndef MX_AC3_H
#define MX_AC3_H

/* AC-3 (Dolby Digital, ATSC A/52) decoded on the EE in floating point:
   frames of 1536 samples at 32, 44.1 or 48 kHz, from mono to 5.1, mixed
   down to stereo (A/52 7.8, Lo/Ro: the centre and the surrounds at the
   frame's levels, the LFE left out, scaled so that nothing clips), with
   the frame's dynamic range control. Not E-AC-3 (Dolby Digital Plus).

   <mx/movie.h> plays it from an AVI (the sound of many DivX and Xvid
   films) and from MPEG program streams (DVD's VOB files). */

#include <mx/types.h>

#define MX_AC3_SAMPLES 1536 /* a frame, each channel */

struct mx_ac3 {
  /* what the blocks of a frame keep from the ones before: channels 0-4 the
     full ones, 5 the coupling channel, 6 the LFE */
  s8 exp[7][256];
  u8 bap[7][256];
  s16 snroffset[7], fgain[7];
  u8 end[7], start[7];
  u8 dba_mode[6], dba_nseg[6], dba_off[6][8], dba_len[6][8], dba_val[6][8];
  u8 sdecay, fdecay, cpl_fleak, cpl_sleak;
  s16 sgain, dbknee, floor;
  u8 cpl_on, cpl_in[5], phase_on, ncplbnd, cplbnd[18], phase[18];
  u8 remat_n, remat[4];
  float cplco[5][18];
  float dynrng[2];
  u32 seed;

  /* the frame being decoded, with zeros after it */
  u8 frame[3840 + 8];
  u32 bits, nbits;

  /* the transform's state and work (in here, not on a thread's stack) */
  float delay[2][128]; /* the overlap of the two outputs */
  float coef[6][256];
  float mixed[2][256]; /* an output's: the channels in long blocks, in short ones */
  float work[3][256];
  s16 psd[256], bndpsd[50], excite[50], mask[50];
};

void mx_ac3_init(struct mx_ac3 *d);

/* Decode the frame at the start of data. Returns the bytes it took, with
   *frames 1536 and out filled: that many pairs of left and right, *rate its
   samples a second. Bytes that are no AC-3 frame are passed over up to the
   next one: the bytes taken with *frames 0. A frame with an error comes out
   as silence. Returns 0 when the frame is not all in data yet. */
u32 mx_ac3_decode(struct mx_ac3 *d, const u8 *data, u32 bytes, s16 *out, u32 *frames, u32 *rate);

#endif
