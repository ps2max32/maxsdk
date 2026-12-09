#ifndef MX_MPEGTS_H
#define MX_MPEGTS_H

/* The MPEG transport stream (ISO 13818-1): packets of 188 bytes, each of
   one stream (its PID). The tables (PAT, then the program's PMT) name the
   streams; this takes the first program's first video stream (MPEG-1 or
   MPEG-2) and its first sound stream (MPEG audio, or AC-3), and hands out
   their bytes as <mx/mpegps.h> does a program stream's: the same kinds and
   struct mx_ps_packet, stream 0 for both. A packet's payload is a piece of
   one PES packet: the PTS comes with the piece that starts it.

   A server's transcode is better as TS than as a program stream: ffmpeg's
   TS keeps the sound within half a second of its video in the bytes; its
   program stream at a high rate put the sound up to 15 MB after it. */

#include <mx/mpegps.h>
#include <mx/types.h>

struct mx_ts {
  u16 pmt_pid;   /* 0: not known yet */
  u16 video_pid; /* 0x1FFF: none (yet) */
  u16 audio_pid;
  u8 audio_kind; /* MX_PS_MPA or MX_PS_AC3 */
};

void mx_ts_init(struct mx_ts *t);

/* The next piece of the video or the sound at or after *pos (other
   streams, tables and packets without payload are passed over; bytes
   before the next sync byte too). Returns its kind (MX_PS_VIDEO, MX_PS_MPA,
   MX_PS_AC3) with *p filled and *pos after the packet; MX_PS_MORE with
   *pos at the packet that is not all there. */
int mx_ts_next(struct mx_ts *t, const u8 *buf, u32 size, u32 *pos, struct mx_ps_packet *p);

/* Does the buffer start like a transport stream (sync bytes 188 apart)? */
int mx_ts_is(const u8 *buf, u32 size);

#endif
