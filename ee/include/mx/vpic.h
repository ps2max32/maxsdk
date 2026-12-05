#ifndef MX_VPIC_H
#define MX_VPIC_H

/* A picture in columns: the video blocks' common format for 4:2:0
   pictures of mbw x mbh macroblocks (16 x 16 pixels), as decoders keep
   them and <mx/mbshow.h> shows them (docs/video-pipeline.md).

     Y       column after column, each 16 pixels wide: its mbh * 16 lines
             of 16 bytes one after the other
     chroma  then column after column, each 8 chroma pixels wide: its
             mbh * 8 lines, each a quadword of Cb's 8 bytes and Cr's 8

   A macroblock is two pieces, Y's 16 quadwords and its chroma's 8 (Cb and
   Cr line by line); a block anywhere in the picture is one piece a column
   it touches, for Y and for both chroma planes: what DMA gathers with few
   tags. */

#include <mx/types.h>

#define MX_VPIC_BYTES(mbw, mbh) ((u32)(mbw) * (mbh) * 384u)

/* Byte offset of line `line` of Y's column col */
MX_INLINE u32 mx_vpic_y(u32 mbw, u32 mbh, u32 col, u32 line) {
  (void)mbw;
  return col * mbh * 256u + line * 16u;
}
/* Byte offset of chroma line `line` (Cb, then Cr 8 bytes on) of column col */
MX_INLINE u32 mx_vpic_c(u32 mbw, u32 mbh, u32 col, u32 line) {
  return mbw * mbh * 256u + col * mbh * 128u + line * 16u;
}

#endif
