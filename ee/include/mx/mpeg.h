#ifndef MX_MPEG_H
#define MX_MPEG_H

/* MPEG-2 and MPEG-1 video (ISO 13818-2, 11172-2) on the IPU (<mx/ipu.h>):
   an elementary stream's headers are read on the EE, its pictures decoded
   by the IPU. docs/video-plan.md says what is there and what is to come.

   MPEG-4 part 2 video (ISO 14496-2: Xvid, DivX, ffmpeg's mpeg4; Simple and
   Advanced Simple Profile without quarter pixels, GMC and interlace) too,
   with mx_mpeg_refs only: its macroblocks are read on the EE and their
   blocks go through the IPU's IDCT as MPEG-2 blocks (docs/video-pipeline.md).
   Its VOPs take the place of pictures (a position at a VOP's start code);
   its own memory (some 100 bytes a macroblock, and a pinned stream for the
   IPU of 256 KiB or more) is taken when its video object layer is read
   and let go of by mx_mpeg_free.

   I pictures (frame pictures, 4:2:0) are decoded a slice an IDEC command.
   Other pictures are skipped (MX_MPEG_SKIPPED) unless mx_mpeg_refs gave
   the memory for them: a stream of I pictures only plays in full that way
   (ffmpeg -c:v mpeg2video -g 1 -bf 0), at four times the speed of the
   other.

   The stream is in memory, in a buffer the DMAC reads too: 16-byte
   aligned, in one physical piece (core memory, or VM pinned with
   MX_VM_PIN_DMA), written back (mx_dcache_writeback) if the EE wrote it.
   A position is a byte offset into it. A picture is decoded once all of it
   and the start code after it are in the buffer, plus MX_MPEG_AHEAD bytes;
   put a sequence_end_code (00 00 01 B7) and MX_MPEG_AHEAD zero bytes after
   the last.

   The decoded picture is mbw x mbh macroblocks of 16 x 16 pixels, each on
   its own (the IPU's order: macroblock after macroblock, rows of
   macroblocks from the top), as RGB32 (1024 bytes each, the GS's CT32) or
   RGB16 (512 bytes, CT16). mx_mpeg_chain builds the DMA chain that sends
   them to their places in GS memory.

   Uses the IPU (mx_ipu_init first) and its two DMA channels; one decoder at
   a time. */

#include <mx/ipu.h>
#include <mx/types.h>

enum {
  MX_MPEG_MORE = 0,    /* the buffer ends before the headers or the picture do */
  MX_MPEG_PICTURE = 1, /* a picture's headers were read / a picture is in out */
  MX_MPEG_END = 2,     /* sequence_end_code */
  MX_MPEG_SKIPPED = 3, /* a picture this decoder does not decode: passed over */
  MX_MPEG_NONE = 4,    /* decoded, and no picture to show yet (mx_mpeg_refs: the order) */
  MX_MPEG_PARTIAL = 5, /* mx_mpeg_picture_until: stopped between slices at the time given */
  MX_MPEG_WAIT = 6,    /* every frame is a reference, given out or held: mx_mpeg_hold one off */
  MX_MPEG_BAD = -1,    /* no sequence header before the picture, or a size of 0 */
};

#define MX_MPEG_AHEAD 32

enum { MX_MPEG_I = 1, MX_MPEG_P = 2, MX_MPEG_B = 3 };

struct mx_mpeg {
  /* the sequence (valid once a picture was found) */
  u16 width, height;      /* pixels */
  u16 mbw, mbh;           /* macroblocks: the decoded picture is 16 times these */
  u32 rate_num, rate_den; /* frames a second, e.g. 30000 / 1001 */
  u8 mpeg2;               /* 0: MPEG-1 */
  u8 progressive;         /* progressive_sequence */
  u8 aspect;              /* aspect_ratio_information (MPEG-2: 1 square pixels, 2 4:3, 3 16:9) */
  u8 chroma;              /* chroma_format: 1 is 4:2:0 */
  /* the picture (mx_mpeg_headers) */
  u8 type;       /* MX_MPEG_I/P/B */
  u8 structure;  /* 3: a frame; 1, 2: a top, bottom field */
  u8 top_first, repeat_first, progressive_frame;
  u16 temporal;  /* temporal_reference: the order of display within the group */
  /* the picture decoded (mx_mpeg_picture) */
  u16 decoded; /* macroblocks written */
  u16 errors;  /* slices that ended in an error (their rest keeps what out held) */
  /* private */
  u8 have_seq, dc_prec, frame_dct, conceal, q_type, vlc_fmt, alt_scan;
  u8 f_code[2][2]; /* [forward, backward][horizontal, vertical] */
  u8 full_pel[2];  /* MPEG-1: vectors in whole pixels */
  u8 *frames;      /* mx_mpeg_refs: nframes pictures as macroblocks of Y, Cb, Cr */
  u32 frames_pa;   /* their physical address */
  u8 ref[2], shown; /* the frames of the older and the newer reference picture, and of the
                       picture given out last (MX_MPEG_NO_FRAME: none yet) */
  u8 nrefs;        /* reference pictures decoded (2: both there) */
  u8 nframes;
  u8 decoding;     /* the frame of a picture begun (MX_MPEG_NO_FRAME: none) */
  u32 hold;        /* frames the caller holds (mx_mpeg_hold), a bit each */
  u8 held;         /* the newer reference has not been given out yet */
  u8 iq_load[2];   /* the IPU has not got iq[n] yet */
  u8 iq[2][64];    /* intra, non-intra quantizer matrix (zigzag order) */
  u32 flags;
  u8 m4;           /* an MPEG-4 stream */
  void *m4v;       /* its decoder (m4v.c) */
};

/* flags: MX_IPU_RGB16 (else RGB32), with MX_IPU_DITHER if wanted. */
void mx_mpeg_init(struct mx_mpeg *m, u32 flags);
/* The memory the decoder took itself (an MPEG-4 stream's) let go of; m is
   initialized again before another use. */
void mx_mpeg_free(struct mx_mpeg *m);

/* Read headers from *pos up to a picture's first slice. MX_MPEG_PICTURE:
   the fields above describe it and *pos is at its slices. MX_MPEG_MORE:
   *pos is at the header that is not all there (keep the buffer from it).
   MX_MPEG_END: *pos is after the code. */
int mx_mpeg_headers(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos);

/* The type of the next picture whose header starts at or after pos
   (MX_MPEG_I/P/B), 0 if the buffer has none: a look ahead, e.g. from a first
   picture's slices at whether the stream has other pictures than I. */
int mx_mpeg_next_type(const u8 *buf, u32 size, u32 pos);

/* Decode the picture whose slices are at *pos (after mx_mpeg_headers) to
   out: mbw * mbh macroblocks (with mx_mpeg_refs out may be 0: the picture
   given out is then mx_mpeg_shown's, not converted). MX_MPEG_PICTURE: done, *pos after it.
   MX_MPEG_SKIPPED: not an I frame picture; *pos after it, out untouched.
   MX_MPEG_MORE: *pos unchanged (out may be written in part). out is
   written by the DMAC: mx_dcache_invalidate it before reading it. */
int mx_mpeg_picture(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos, void *out);

/* P and B pictures too (without this they are skipped): memory for the
   pictures that others are predicted from. After mx_mpeg_headers has found
   the first picture (the sizes come from it):
     frames   MX_MPEG_REF_BYTES(mbw, mbh, n) bytes for n pictures (n from
              MX_MPEG_FRAMES to 32), read and written by the DMAC only,
              through the scratchpad: 64-byte aligned, one physical piece
              (core or pinned memory)
   The decoder uses all of the scratchpad while it decodes a picture.
   Every picture is then decoded a macroblock a BDEC command, the prediction
   added on the EE, into a frame in columns (<mx/vpic.h>): mx_mpeg_picture gives the pictures in the
   order of display, a reference picture when the next one has been decoded
   (MX_MPEG_NONE: nothing to show for this one), and mx_mpeg_flush the last.
   A picture given out is converted to RGB in out by CSC, or, with no out,
   stays in its frame at mx_mpeg_shown for the GS to convert while it
   shows it (<mx/mbshow.h>): the next picture is decoded
   into another frame, so the GS may read it until the one after is given
   out. Four frames are the two references, the picture given out last and
   the one being decoded; each frame more lets the caller hold one more
   picture given out (mx_mpeg_hold): pictures decoded ahead of their time,
   so that a slow one (an I picture at 1080 lines) is made up by faster
   ones.
   Frame pictures with frame and field prediction; field pictures and dual
   prime are skipped. Several times the IDEC path's time (docs/ipu.md). */
#define MX_MPEG_FRAMES 4u /* the least */
#define MX_MPEG_NO_FRAME 0xFFu
#define MX_MPEG_REF_BYTES(mbw, mbh, n) \
  ((n) * (mbw) * (mbh) * 384u + 512u) /* and the prediction's DMA chains */
void mx_mpeg_refs(struct mx_mpeg *m, void *frames, u32 n);
/* The caller keeps (on) or lets go of a picture given out (a frame as
   mx_mpeg_shown gave it): the decoder does not decode into a frame held.
   mx_mpeg_refs lets go of all. */
void mx_mpeg_hold(struct mx_mpeg *m, const void *pic, int on);
/* mx_mpeg_picture that stops between two slices once mx_count() has
   reached until (looked at before each slice but the first):
   MX_MPEG_PARTIAL, *pos at the next slice; called again (this or
   mx_mpeg_picture, with nothing read in between) it goes on there. With
   mx_mpeg_refs only (else as mx_mpeg_picture). MX_MPEG_WAIT: no frame to
   decode into (all held), nothing done. */
int mx_mpeg_picture_until(struct mx_mpeg *m, const u8 *buf, u32 size, u32 *pos, void *out, u32 until);
/* With mx_mpeg_refs: the frame (<mx/vpic.h>) of the picture given out
   last; 0 before the first. */
const void *mx_mpeg_shown(const struct mx_mpeg *m);
/* A frame (<mx/vpic.h>, mbw x mbh, as mx_mpeg_shown gives it) to out as
   the decoder's RGB macroblocks, by the IPU's CSC (gathered into RAW8 on
   the EE a few macroblocks at a time). */
void mx_mpeg_convert(const struct mx_mpeg *m, const void *pic, void *out);
/* At the stream's end (MX_MPEG_END): the picture still held, to out.
   MX_MPEG_PICTURE, or MX_MPEG_NONE if there is none. */
int mx_mpeg_flush(struct mx_mpeg *m, void *out);

/* The decoded picture at mbs as lines of pixels (the same format: 4 bytes a
   pixel, or 2 for RGB16) at out, mbw * 16 pixels wide and mbh * 16 lines
   high, a line stride bytes after the one before: for what wants a picture
   as an image (a texture of a graphics library, software). For the GS
   itself mx_mpeg_chain needs no copy. */
void mx_mpeg_raster(const struct mx_mpeg *m, const void *mbs, void *out, u32 stride);

/* The source chain (for the GIF channel, PATH3: mx_dma_chain(MX_CH_GIF, tags, 0),
   or called from a chain of a frame) that writes the decoded picture at mbs
   to GS memory: buffer dbp (in 64-word blocks) of width dbw (in 64 pixels)
   and format psm (CT32 or CT24 for RGB32; CT16 or CT16S for RGB16), its
   top left at x, y. One IMAGE transfer a macroblock, the pixels by
   reference: mbs must stay where it is and is not copied, so the chain is
   built once and sent after every picture decoded to mbs. tags:
   MX_MPEG_CHAIN_QW(mbw * mbh) quadwords of core memory; end_id MX_TAG_END, or
   MX_TAG_RET for a chain that is called. Returns the quadwords used. */
#define MX_MPEG_CHAIN_QW(mbs) (6 * (mbs) + 5)
u32 mx_mpeg_chain(u64 *tags, const struct mx_mpeg *m, const void *mbs, u32 dbp, u32 dbw, u32 psm,
                  u32 x, u32 y, u32 end_id);

#ifdef MX_MPEG_PROF
/* Built with -DMX_MPEG_PROF: where a P/B-capable decoding's time goes, by
   picture type ([MX_MPEG_I - 1] .. [MX_MPEG_B - 1]), in CPU cycles. For
   measurements only (docs/video-plan.md, V6). */
struct mx_mpeg_prof {
  u32 pictures[3];
  u64 slices[3];  /* all of the picture's slices */
  u64 predict[3]; /* the prediction (copy_mb), passed over and coded macroblocks */
  u64 wait[3];    /* waiting for BDEC after the prediction */
  u64 add[3];     /* the blocks into the picture */
  u64 fetch[3], compute[3]; /* in the prediction: the reference by DMA, the pixels */
  u32 modes[3][4]; /* blocks predicted by half-pixel mode */
  u64 csc[3];     /* the picture shown, converted (it is the one before for I/P) */
  u32 mbs[3], skipped[3], intra[3], coded[3], bidir[3], field[3], nocoef[3];
  u32 predicted[3]; /* macroblocks with a prediction (passed over ones too) */
  u32 refs[3];      /* the references' DMA pieces (a REF a column of a block's tile) */
  u64 ref_qw[3];    /* and their quadwords */
  u64 issue_t[3], put_t[3]; /* in the prediction: the requests, tiles and chain; the puts */
  u32 copy_blocks[3], copy_mbs[3], copy_plain[3]; /* blocks at whole columns and pixels (o 0, mode 0); macroblocks of one direction all such; and without blocks */
};
extern struct mx_mpeg_prof mx_mpeg_prof;
#endif

#endif
