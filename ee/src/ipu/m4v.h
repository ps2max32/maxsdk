/* MPEG-4 part 2 video in <mx/mpeg.h>: what mpeg.c calls of m4v.c. Internal
   to maxsdk. */

#pragma once

#include <mx/mpeg.h>

/* Whether the stream from pos starts as MPEG-4 video (a visual object
   sequence, visual object or video object layer before any MPEG-1/2
   sequence header) */
int mx__m4v_is(const u8 *buf, u32 size, u32 pos);
/* mx_mpeg_headers for MPEG-4: a coded VOP's start code at *pos (its header
   read) gives MX_MPEG_PICTURE; VOPs not coded are passed over. */
int mx__m4v_headers(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos);
/* The VOP at *pos passed over: MX_MPEG_SKIPPED (*pos at the next start
   code) or MX_MPEG_MORE */
int mx__m4v_skip(const u8 *buf, u32 size, u32 *pos);
/* The VOP at *pos decoded into frame cur (from m->ref[]): MX_MPEG_PICTURE
   with *pos after it, or MX_MPEG_MORE (not all of it in the buffer yet).
   Uses the scratchpad, the IPU and its channels as slices() in mpeg.c. */
int mx__m4v_picture(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos, u32 cur);
/* Its memory let go of */
void mx__m4v_free(struct mx_mpeg *m);
/* The type (MX_MPEG_I/P/B) of the VOP whose start code is at pos */
static inline int mx__m4v_type(const u8 *buf, u32 pos) {
  int t = buf[pos + 4] >> 6;
  return t < 3 ? t + 1 : 0;
}
