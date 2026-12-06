/* AVI files for <mx/movie.h> (internal): the headers, the chunks taken
   apart as they are read, and the index for seeks. */
#pragma once

#include <mx/types.h>

#define AVI_EXTRA 256 /* the video's extradata kept (MPEG-4: its VOL) */

struct avi {
  u32 movi;              /* the file offset of the first chunk in the movi list */
  u32 idx1, idx1_bytes;  /* the index (0: none) */
  u32 rate_num, rate_den; /* the video's pictures a second */
  u32 frames;            /* the video's pictures */
  u32 width, height;
  u8 vstream, astream;   /* the chunks' stream numbers (0xFF: no sound) */
  u16 a_format;          /* WAVEFORMATEX's tag (an extensible one's from its SubFormat):
                            0x55 MP3, 0x50 MPEG audio, 0x2000 AC-3, 1 PCM */
  u16 a_channels, a_bits, a_align;
  u32 a_rate;            /* samples a second */
  u32 a_scale, a_srate, a_size; /* the sound's strh: chunks (a_size 0) or bytes / a_size, times scale / rate */
  u32 extra_bytes;
  u8 extra[AVI_EXTRA];

  /* the chunk being taken apart: its header gathered in hdr, then left bytes of kind */
  u8 hdr[8], hn, kind, pad;
  u32 left;

  /* the index's key frames (made at the first seek): the picture, the
     chunk's file offset, the sound's bytes and chunks before it */
  struct avi_key {
    u32 frame, offset, a_bytes, a_chunks;
  } *keys;
  u32 nkeys;
  u8 keys_done;
};

enum { AVI_SKIP, AVI_VIDEO, AVI_AUDIO };

/* The headers, read from fd (size its bytes) with buf (bytes of memory)
   for the header list. 0, or -1: no AVI with MPEG video. */
int avi_open(struct avi *a, int fd, u32 size, u8 *buf, u32 bytes);

/* The next piece of data from n bytes at c: *kind and *len of it (*len
   bytes from the returned pointer). Returns 0 when the n bytes are used. */
const u8 *avi_take(struct avi *a, const u8 **c, u32 *n, u32 *kind, u32 *len);

/* The chunk boundary at a key frame: the latest at or before frame. Reads
   the index the first time (fd, buf: as avi_open). -1: no index. */
int avi_key(struct avi *a, int fd, u8 *buf, u32 bytes, u32 frame, struct avi_key *k);

/* the sound's time of a key frame's sound before it, in 90 kHz */
u32 avi_audio_pts(const struct avi *a, const struct avi_key *k);

void avi_free(struct avi *a);
