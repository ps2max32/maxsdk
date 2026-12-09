#ifndef MX_MOVIE_H
#define MX_MOVIE_H

/* A movie from a file: MPEG-2 or MPEG-1 video decoded on the IPU
   (<mx/mpeg.h>), alone (.m2v) or in a program stream with sound
   (<mx/mpegps.h>) or a transport stream (<mx/mpegts.h>: MPEG audio or
   AC-3 with it; no seeking in one): LPCM (48 kHz, 16 bits, stereo), MPEG audio layer II
   (<mx/mp2.h>: what an .mpg usually has; a seventh of the EE to decode) or
   AC-3 (<mx/ac3.h>: a DVD's VOB), which plays through <mx/snd.h>'s stream
   in step with the pictures. Or an AVI: MPEG-4 part 2 (Xvid, DivX,
   ffmpeg's FMP4), MPEG-1 or MPEG-2 video with MP3 (<mx/mp3.h>), AC-3, MPEG
   audio layer II or 16-bit PCM (other sound: the pictures alone). docs/video-plan.md,
   docs/video-pipeline.md.

   Make one with ffmpeg:
     -c:v mpeg2video -g 1 -bf 0 -q:v 5 -c:a pcm_s16be -ar 48000 -ac 2 -f vob -muxrate 40000000
   That is a stream of I pictures only, which the IPU decodes alone: the
   fast kind, for anything large (ipu.md: 1920 x 1080 in 24 ms). A stream
   with P and B pictures (leave -g 1 -bf 0 out; a third of the size or less)
   is found out when the movie is opened and decoded with the EE's help, at
   several times the cost (ipu.md: 720 x 576 in 21 ms, 640 x 384 in 12 ms,
   against 5 and 3 ms). It takes four pictures of pinned memory as
   macroblocks (384 bytes each; more with MX_MOVIE_AHEAD) and all of the
   scratchpad while a picture is decoded.

   The movie decodes into a buffer of its own; the program puts the picture
   on the screen: mx_movie_chain builds the DMA chain that sends it into a
   texture or a frame buffer, once, and the program sends that chain after
   every new picture. For a stream with P and B pictures that chain has the
   GS convert the macroblocks to RGB as it draws them (<mx/mbshow.h>: the
   EE and the IPU are free for the next picture meanwhile), with
   MX_MBSHOW_PAGES pages of GS memory of its own.

   In a frame loop (a movie as a texture, a background, a cut scene):

     struct mx_movie *mv = mx_movie_open("host:intro.mpg", MX_MOVIE_RGB16);
     mx_movie_chain(mv, tags, tbp, tbw, MX_GS_PSM_CT16, 0, 0, work, MX_TAG_RET);
     each frame:
       if (mx_movie_update(mv) > 0)   -- a new picture: call the chain in this frame
       ...
     mx_movie_close(mv);

   A player that times the pictures itself (to the vblank, as
   examples/moviehd) uses mx_movie_decode, mx_movie_shown and mx_movie_poll.

   The file is read by a thread of the movie's own, and its sound decoded
   and played by another, below the caller's priority: it runs while the
   caller sleeps (the IPU decoding a picture, a vblank waited for), so the
   caller must wait asleep, not spin. Memory: the stream's buffer (1.5 MiB),
   the picture (512 or 1024 bytes a macroblock; with P and B pictures only
   once mx_movie_picture or mx_movie_raster asks for it) and the threads' stacks are
   pinned (<mx/mem.h>), 1.1 MiB more is pageable.
   One movie decodes at a time (the IPU is one); the calls are for one
   thread. A movie with sound plays mxsnd's stream from its sound thread:
   the program plays no other sound (<mx/snd.h>: one thread plays) while it
   is open. */

#include <mx/mbshow.h>
#include <mx/mpeg.h>
#include <mx/types.h>

#define MX_MOVIE_RGB16 1u    /* pictures as RGB16 with dither (CT16); else RGB32 (CT32) */
#define MX_MOVIE_NO_SOUND 2u /* leave the sound of the file */
#define MX_MOVIE_LOOP 4u     /* at the end, from the start again */
/* P and B pictures: n (up to 15) frames more than the four, each a picture
   that can be decoded ahead (mx_movie_decode_ahead); as many as there is
   memory for, with VM as many as leave 4 MiB of it free (mx_movie_info's
   frames). A frame is 384 bytes a macroblock: 3.1 MiB at 1920 x 1088,
   1.4 MiB at 1280 x 720. Two are enough (a third gained nothing at 1080). */
#define MX_MOVIE_AHEAD(n) ((u32)(n) << 8)

struct mx_movie;

struct mx_movie_info {
  u16 width, height;      /* pixels */
  u16 mbw, mbh;           /* the decoded picture in macroblocks (16 x 16 pixels each) */
  u32 rate_num, rate_den; /* pictures a second */
  u8 sound;               /* it plays sound */
  u8 rgb16;
  u8 predicted;           /* the stream has P or B pictures */
  u8 frames;              /* and the frames for them (MX_MOVIE_AHEAD) */
  u32 aspect_w, aspect_h;  /* the picture's shape on the screen, e.g. 16 : 9 (width : height for
                             square pixels): show width x height scaled to it */
  u32 duration_ms;        /* the length from the time stamps of a program stream, or an AVI's
                             header (0: unknown) */
  /* so far */
  u32 pictures;           /* given out */
  u32 decode_us;          /* what decoding one took, the mean */
  u32 errors;             /* slices lost to damaged data */
  u32 sound_dry;          /* times the sound's stream ran empty */
  u32 sound_jumps;        /* times the sound was set right by a jump */
  s32 sound_behind_ms;    /* the sound behind the picture at the last look (ahead: negative) */
  u32 sound_left_ms;      /* sound read and not heard yet */
  u32 read_bytes;         /* read from the file or stream */
  u32 video_left;         /* bytes of video read and not decoded yet */
  u32 sound_coded;        /* bytes of sound read and not decoded yet */
};

/* Open the file, read its start and the first picture's headers. Returns 0
   if it cannot be opened, holds no picture, or there is no memory. */
struct mx_movie *mx_movie_open(const char *path, u32 flags);
/* The same from a stream the caller reads (a network stream, say): read
   gives its next bytes into buf, at most n, and returns how many (at least
   one; it may sleep until there are some), 0 at the stream's end, negative
   on an error. It is called on the movie's reading thread, and from
   mx_movie_open_read itself for the stream's start. An MPEG program stream
   or elementary stream, read once from start to end: no seek, no rewind
   (MX_MOVIE_LOOP is left), no length (duration_ms 0), no AVI. */
struct mx_movie *mx_movie_open_read(int (*read)(void *ctx, void *buf, u32 n), void *ctx, u32 flags);
void mx_movie_close(struct mx_movie *m);
const struct mx_movie_info *mx_movie_info(const struct mx_movie *m);

/* The decoded picture: mbw * mbh macroblocks of RGB (<mx/mpeg.h>), pinned,
   written by the DMAC (mx_dcache_invalidate before reading it on the EE).
   With P and B pictures made from the decoder's macroblocks by the IPU's
   CSC when asked for (the memory taken then: 0 without it). */
void *mx_movie_picture(struct mx_movie *m);

/* The chain that shows the picture in GS memory: buffer dbp (64-word
   blocks) of width dbw (64 pixels), format psm (CT32 or CT24; CT16 or
   CT16S), its top left at x, y; end_id MX_TAG_END, MX_TAG_RET (called) or
   MX_TAG_CNT (the caller's chain goes on after it). tags:
   MX_MOVIE_CHAIN_QW(mbw, mbh) quadwords, core memory or pinned, one piece.
   Returns the quadwords used, 0 if it cannot.
   I pictures only: mx_mpeg_chain of the RGB picture (psm as MX_MOVIE_RGB16
   chose); work is not used. P and B pictures: mx_mbshow_chain of the
   decoder's macroblocks, with work the first of MX_MBSHOW_PAGES pages of
   GS memory; the movie points the chain at each new picture as it gives it
   out (up to four chains).
   Before the movie changes what a chain reads (the RGB picture, or with P
   and B pictures the chain itself) it waits, asleep, until the GIF channel
   has stopped: a chain may be sent while the next picture is decoded (with
   P and B pictures all of the decoding overlaps it). */
#define MX_MOVIE_CHAIN_QW(mbw, mbh)                                                                \
  (MX_MBSHOW_QW(mbw, mbh) > MX_MPEG_CHAIN_QW((mbw) * (mbh)) ? MX_MBSHOW_QW(mbw, mbh)              \
                                                             : MX_MPEG_CHAIN_QW((mbw) * (mbh)))
u32 mx_movie_chain(struct mx_movie *m, u64 *tags, u32 dbp, u32 dbw, u32 psm, u32 x, u32 y,
                   u32 work, u32 end_id);

/* The picture as lines of pixels (mx_mpeg_raster): mbw * 16 wide, mbh * 16
   high, CT32's pixels or CT16's, for a texture of a graphics library:
     mx_movie_raster(mv, pixels, mbw * 16 * 4);
     glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, mbw * 16, mbh * 16, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   A copy of the picture (0.4 MiB a 100 000 pixels): where the program
   writes GS memory itself, mx_movie_chain is the way without one. */
void mx_movie_raster(struct mx_movie *m, void *out, u32 stride);

/* Once a frame: decodes the next picture when its time has come (by the
   EE's clock from the first call) and keeps the sound going. Returns 1: a
   new picture is in the buffer; 0: not yet; -1: the movie is over (its last
   sound heard too). A program that falls behind gets one picture a call
   until it is level. */
int mx_movie_update(struct mx_movie *m);
/* Hold the movie (mx_movie_update gives no picture and the sound runs out
   within a tenth of a second), and go on. */
void mx_movie_pause(struct mx_movie *m, int on);
/* From the start again. Returns 0, or -1 if the reading thread cannot be
   started. */
int mx_movie_rewind(struct mx_movie *m);

/* To ms from the start: the stream is read from near that place (the
   file's mean rate, then once corrected) and goes on from the first
   sequence header there, and the pictures before ms are decoded and
   dropped (up to 100), so it lands on the picture asked for. A picture that needs the one before it (a B picture of an open group) can
   look wrong for a moment. An AVI: from the key frame at or before ms by
   its index (read at the first seek), then as above. Program streams and
   AVIs only: -1 if the length is unknown, no picture follows or an AVI
   has no index; the movie then plays from the start. */
int mx_movie_seek(struct mx_movie *m, u32 ms);
/* The time of the picture given out last, ms from the start. */
u32 mx_movie_time_ms(const struct mx_movie *m);

/* Give out the next picture: one decoded ahead, or decoded now (sleeps for
   the file if it must). Returns 1, or 0 at the end. */
int mx_movie_decode(struct mx_movie *m);
/* P and B pictures: decode the pictures after it until mx_count() reaches
   until (stopping between two slices, a millisecond or less later) or the
   frames are full (MX_MOVIE_AHEAD): while a picture waits for its time,
   so that the time a fast picture leaves over goes to a slow one (an I
   picture at 1080 lines takes longer than 1/24 s, P and B pictures less).
   Returns 1 if it decoded until then; 0 if there is nothing to do now (the
   frames full, the end, a stream of I pictures): sleep instead. */
int mx_movie_decode_ahead(struct mx_movie *m, u32 until);
/* The picture decoded last is on the screen from now: the sound follows
   these calls (it starts with the first). */
void mx_movie_shown(struct mx_movie *m);
/* Keep the sound and the reading going while waiting: every 20 ms or so. */
void mx_movie_poll(struct mx_movie *m);

#endif
