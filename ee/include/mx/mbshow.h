#ifndef MX_MBSHOW_H
#define MX_MBSHOW_H

/* Macroblocks to the screen on the GS: a picture of RAW8 macroblocks (the
   IPU's format, <mx/ipu.h>: 384 bytes each, Y 16 x 16, Cb 8 x 8, Cr 8 x 8,
   macroblock after macroblock, rows from the top) converted to RGB as the
   IPU's CSC does, by the GS while it draws, into a buffer in GS memory. Any
   codec that makes such macroblocks shows them this way; the IPU and the
   EE stay free (docs/video-pipeline.md, "The show block on the GS").

   A strip of 4 macroblocks at a time: the macroblocks as T8 textures,
   CLUTs for 1.164 (Y - 16) and for each chroma term's positive and
   negative part, added and subtracted with the GS's clamping into a CT32
   strip, which a sprite puts into the buffer (dithered for CT16). The
   colours are those of the IPU's CSC within 1 where Y is 16-235; outside
   that up to 24 off (Y is clamped before the chroma is added). 27.6 ms of
   the GS for 1920 x 1088 on the PS2; the EE only sends the chain.

   The chain is built once (mx_mbshow_chain) and sent (PATH3) after every
   picture; mx_mbshow_source points it at other macroblocks of the same size
   (the frames of a decoder take turns). The GS must have read a picture's
   macroblocks before they change: the chain reads them as it goes.

   It uses MX_MBSHOW_PAGES pages of GS memory of its own (work), and
   leaves drawing context 1 set for itself: FRAME_1, ZBUF_1, XYOFFSET_1,
   SCISSOR_1, TEST_1, TEX0_1, TEX1_1, CLAMP_1, ALPHA_1, FBA_1, and PABE,
   PRMODECONT, COLCLAMP, DIMX, DTHE, BITBLTBUF, TRXPOS, TRXREG: set what
   you draw with again after it. (Context 2 is not used: on the PS2 a
   sprite in context 2 after context 1 drawing lost pixels, docs/gif-gs.md.) */

#include <mx/types.h>

#define MX_MBSHOW_PAGES 2 /* GS memory it uses, in 8 KiB pages */
#define MX_MBSHOW_STRIP 4 /* macroblocks a strip */
/* the chain's size in quadwords for mbw x mbh macroblocks */
#define MX_MBSHOW_QW(mbw, mbh) \
  (38u * (((mbw) + MX_MBSHOW_STRIP - 1) / MX_MBSHOW_STRIP) * (mbh) + 576u)

/* Build at tags (MX_MBSHOW_QW quadwords: core memory or pinned, one piece)
   the GIF chain that shows the mbw x mbh macroblocks at mbs (core or
   pinned, one piece, 16-byte aligned; written back if the EE wrote them) in
   buffer dbp (64-word blocks, a page's first: MX_GS_PAGE) of width dbw (64
   pixels) and format psm (CT32 or CT24; CT16 or CT16S, dithered) with its
   top left at x, y; work: the first of MX_MBSHOW_PAGES pages of GS memory.
   end_id: MX_TAG_END, or MX_TAG_RET for a chain that is called (MX_TAG_CNT:
   the caller goes on after it). Returns the quadwords used. */
u32 mx_mbshow_chain(u64 *tags, u32 mbw, u32 mbh, const void *mbs, u32 dbp, u32 dbw, u32 psm,
                    u32 x, u32 y, u32 work, u32 end_id);
/* The chain at tags (of mbw x mbh) shows the macroblocks at mbs from now. */
void mx_mbshow_source(u64 *tags, u32 mbw, u32 mbh, const void *mbs);

#endif
