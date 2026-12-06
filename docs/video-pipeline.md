# Video decoding as a pipeline over the units (design, 2026-12-05)

The decoder of `video-plan.md` (V1-V6) is MPEG-1/2 code that runs on the EE and the IPU, one
step after the other. The goal: more codecs later (MPEG-4 part 2 / H.263, perhaps more),
built from blocks that do not know the codec, each on the unit it suits, the units working at
the same time. MPEG-2 at 1920 x 1080 with P and B pictures at 24 a second is the first case
(V6: 90 ms a picture on the EE and the IPU, 41.7 ms there).

## What each unit is good at (measured)

| Unit | Good at | Not good at | Source |
|---|---|---|---|
| EE (MMI) | bytes: unaligned loads (`ldl`/`ldr`), funnel shifts, 8-16 pixels a step; branches; the bit stream | long arithmetic on many pixels: the prediction of a 1080 B picture takes 31 ms | V6 |
| IPU | MPEG-1/2 VLC + IDCT (BDEC 1.2 us a macroblock), CSC of RAW8 macroblocks with dither to RGB16 (19 ms a 1080 picture) | anything that is not MPEG-1/2; one command at a time (CSC and BDEC share it and its input FIFO) | `ipu.md` |
| VU1 | float SIMD on aligned quadwords (but 4 float lanes lose to the EE's 16 byte lanes for pixel work: the CSC needs about 84 upper ops a 16 pixels, 37 ms a 1080 picture at best); reads its input through the VIF, which widens bytes for free (UNPACK V4-8U, 2.1 cycles a quadword); writes to the GS itself (XGKICK) | bytes out (no packing; results back to memory only by toSPR DMA while it is stopped, 3.1 cycles/qw); unaligned vectors | `vu1.md`, `vif.md` |
| VU0 | as VU1, 4 KiB of data | getting results out: 8 cycles/qw through COP2, not while it runs | `vu0.md` |
| GS | format changes for free when it draws: a CT32 texture drawn into the CT16 frame buffer with dither (DTHE); per-pixel tables (T8 + CLUT) and add / subtract with clamping: the colour conversion in 27.6 ms a 1080 picture | memory: a 1920 x 1088 CT16 picture takes 510 of its 512 pages | `video-plan.md`, `gif-gs.md` |
| DMA | moving whole quadwords: references into the scratchpad, macroblocks out | anything not aligned to 16 bytes | V6 |

Two lessons from V6 for the design: measure a block on its unit before building on it (the
prediction was thought memory-bound and was not), and the EE loses what it gains when it waits
less but shares the scratchpad and the bus (the pipelined prediction, 91.6 -> 90.5 ms).

## Common formats (what the blocks pass on)

- **Picture in columns** (`<mx/vpic.h>`, since 2026-12-05): 4:2:0, Y column after column
  (16 pixels wide, all lines of a column one after the other), then the chroma columns (8
  wide, a line a quadword: Cb's 8 bytes, Cr's 8). A macroblock is two pieces (Y 16 quadwords,
  chroma 8); a reference block anywhere is one DMA piece a column it touches for Y and one for
  both chroma planes (`vif.md`: 8 REFs a random B macroblock instead of 23). The decoder's
  frames, mbshow's input. The IPU's CSC wants RAW8 macroblocks (Y 16 x 16, Cb 8 x 8, Cr 8 x 8):
  `mx_mpeg_convert` gathers them on the EE (only for RGB asked for, not for the screen).
- **Residual**: 384 signed 16-bit samples in the same order (the IPU's RAW16 from BDEC).
- **Macroblock command**: position, intra or not, coded or not, for each direction the
  reference picture, the vector and the filter (half pixel bilinear for MPEG-1/2 and H.263;
  quarter pixel for MPEG-4 ASP later), field or frame. Written by the codec's parser, read by
  the blocks below.
- **Picture**: a set of macroblocks plus its display time; references stay in main memory.

## Blocks

| Block | In | Out | Units it can run on |
|---|---|---|---|
| parse (per codec) | bit stream | commands, residual sources | EE (the bits by the IPU's FDEC for MPEG-1/2, the header codes decoded from them on the EE) |
| residual | coefficients or the IPU's bit stream | residual | IPU BDEC (MPEG-1/2); VU0 or VU1 IDCT (others, as SMS did on VU0) |
| predict + reconstruct | commands, references, residual | macroblock | EE (MMI) for pictures that are references; VU1 for pictures that are only shown |
| store | macroblock | picture in memory | DMA (fromSPR) |
| show | picture in columns | pixels on the screen | **GS** (below): macroblocks as T8 textures, CLUTs and blending into a CT32 strip, a dithered sprite into the CT16 frame buffer; or IPU CSC -> RGB16 -> PATH3 (costs the IPU 19 ms a picture) |

## The show block on the GS (measured 2026-12-05, `probe/p42_gscsc.c`)

The CSC as drawing, a strip of 4 macroblocks (64 x 16) at a time:

1. upload: each macroblock's Y (16 x 16) and Cb, Cr (8 x 8) as T8 pieces of one texture
2. chroma, at 8 x 8 a macroblock into two CT32 buffers: `pos` = the sum of the chroma terms
   where it adds, `neg` where it subtracts, each clamped at 0. With CLUTs Cb+, Cb-, Cr+, Cr-
   (a term's positive or negative part per colour): `pos = Cb+ + Cr+ - Cb- - Cr-`, `neg` the
   other way round, the adds first (COLCLAMP: the clamps at 0 are the clamp of the sum)
3. the strip (CT32): Y through its CLUT (1.164 (Y - 16)), then `- neg`, `+ pos` at twice the
   size, point sampled. In each colour one of `pos` / `neg` is 0, so the GS's clamps give
   the clamp of the whole sum
4. a sprite of the strip into the CT16 frame buffer with DTHE (only here: DTHE dithers CT32
   passes too)

Result against the IPU's CSC: largest difference 1 (the CLUT terms are rounded one by one),
mean 0.18, for Y 16-235 and Cb/Cr 16-240; up to 24 off where Y is outside 16-235 (the Y
CLUT clamps before the chroma is added; two more full-size passes would fix that, about
+5 ms). The dithered CT16 is within 1 of the IPU's RGB16. **27.6 ms of GS time a 1920 x 1088
picture** (upload 12.0, passes 14.6, copy 2.6) in the 2 GS pages the 1080 picture leaves; strips
of 8 are not faster (28.7 ms). The EE only starts a chain: the chain of a picture is the same
for every picture in the same frame buffer (references to its macroblocks), built once.

Against the other units: the IPU's CSC takes 19.3 ms of the IPU, which MPEG-2 needs for
BDEC, plus 6.7 ms to send the RGB16 picture; VU1 needs about 37 ms. The GS is otherwise idle
while a movie plays. **Decided (2026-12-05): the show block is the GS's**; the IPU keeps only VLC + IDCT, VU1
stays free (prediction of B pictures, IDCT of other codecs).

In maxsdk as `<mx/mbshow.h>` (`ee/src/ipu/mbshow.c`, test `tests/ps2/mbshow.c`): one chain
built for a picture size and buffer, pointed at other macroblocks by rewriting its REF tags
(`mx_mbshow_source`). `<mx/movie.h>` shows streams with P and B pictures with it: the decoder
keeps four frames (two references, the one the GS shows, the one being decoded), gives a
picture out without converting it (`mx_mpeg_shown`), and the movie points its chains at it.
The GS's show then runs beside the next picture's decoding. 1080p24 P/B (Big Buck Bunny,
20 Mbit/s) on the PS2: decoding 64 ms a picture alone (91 ms with the IPU's CSC), 65.6 ms
with the GS showing beside it; the show is hidden. 640 x 384 P/B: 7.2 ms a picture (about 12).

Room left in it: the upload goes at 260 MB/s (24 480 small IMAGE packets a picture; whole
pictures go at 620 MB/s): frames stored as planes per strip would need 3 packets a strip, not
12. The passes are the GS's textured fill (about 0.3 cycles a pixel, 6 full-size passes).

## The MPEG-2 1080p24 mapping

- **I pictures**: as now, IDEC on the IPU (23.6 ms), shown through the IPU's RGB16; or BDEC
  into a frame in columns and shown by the GS like the others (IDEC's CSC is then not needed).
- **P pictures** (references): EE parses (IPU FDEC/BDEC) and predicts into the scratchpad,
  DMA stores; shown later by the show block.
- **B pictures** (two of three, never references): the EE parses and drives BDEC only, and
  builds a VIF chain per macroblock: the reference blocks by REF tags, one a column (UNPACK V4-8U),
  BDEC's residual from the scratchpad (UNPACK V4-16), the command. VU1 predicts and adds
  (into a frame in columns, for the GS's show block). The EE's B work drops from about 75 ms to the parsing
  (15 ms) plus the chains.
- **Every picture is shown by the GS** (27.6 ms, beside the others).
- The unaligned reference: the VIF starts an UNPACK on any 4-byte word (extra words unpacked
  into a slot that is not used), the last 0-3 pixels VU1 moves with MR32 and field masks.

Reckoned (to be measured block by block): VU1 per B macroblock without the CSC fewer cycles
than the 700-900 first reckoned with it; the CSC alone was found to need 37 ms a picture on
VU1, so it went to the GS.

## The pipeline

Stages joined by rings of commands, each stage a `mx_sched` task that polls its unit and
starts the next batch (a row of macroblocks): parse -> (residual) -> build -> show. A stage
never waits for another unless its ring is full or empty. The same rings serve another codec:
only the parser and the residual block change.

## Steps

1. **Show** (the block every codec needs): on the GS, measured (above): 27.6 ms a 1080
   picture, within 1 of the IPU. VU1 was the plan (hand VSM), but its lower bound is 37 ms.
   In `<mx/movie.h>` for P and B pictures (done, above); the upload in fewer packets is left
   for when the GS's time counts (it is hidden behind the decoding now).
2. **Unaligned reference into VU1** by the VIF (4-byte start, MR32 for the rest); measured
   (2026-12-05, `vif.md`, `probe/p43_vifref.c`): with frames as macroblocks a random B
   macroblock's inputs take 23 REFs and 1896 cycles of the VIF (52 ms a 1080 picture), bound
   by the number of REFs; with frames in 16-pixel columns (Cb and Cr lines side by side) 8
   REFs and 1212 cycles (33 ms), bound by UNPACK's writes; zero vectors 742 (20 ms). So the
   frames are in columns since (`<mx/vpic.h>`): decoder, mbshow and their tests changed; the
   EE path costs 68.0 ms a 1080 picture instead of 65.6 (more, smaller REFs for its tiles,
   two puts a macroblock). Counted in a real stream (Big Buck Bunny 1080p24, 20 Mbit/s, IBBP;
   moviehd built with -DMX_MPEG_PROF, SCPH-90006, 2026-12-05), a B picture's 8160 macroblocks:
   2533 passed over, 4380 without blocks, 1246 with; 2069 from both directions; 3.5 REFs a
   macroblock, 366 000 quadwords: the VIF about 13 ms a picture (UNPACK-bound), beside the
   EE. The EE's B picture today: pixels 27 ms, the requests, tiles and chain (`issue`) 17 ms
   (615 cycles a macroblock), puts 5.5, blocks added 1.9, parsing 11 + BDEC wait 1.6, the
   rest of the loop about 6. With the pixels on VU1 (and the B macroblocks straight to the
   GS, never back to memory) the EE keeps parsing and the chain: about 30 ms if `issue` stays
   as it is. P pictures (a quarter here) stay on the EE: 69 ms (pixels 17, issue 13.5, puts
   5.9). So the mean of 41.7 ms needs `issue` cheaper too, for P and B alike. Done the same
   day: `issue` computes a block's request and tile at once and writes its REF tags straight
   into a chain of its own (two, the items in turn) through UCAB (uncached writes were a third
   of it), and a macroblock goes to its frame by one fromSPR destination chain (tags in
   front of Y and of the chroma) instead of two transfers: B `issue` 17 -> 10.3 ms (370
   cycles a macroblock), puts 5.5 -> 2.3; 1080p24 P/B 68.0 -> 62.4 ms a picture, 640 x 384
   7.36 -> 6.69 ms. `issue` will build VIF chains for VU1 next, so it was left there.
3. **Predict + reconstruct on VU1**: dropped (2026-12-06), before it was built. VU1 cannot
   write bytes to memory: its results come back only by toSPR while it is stopped (3.1
   cycles/qw), as two pixels a lane (a 32-bit lane holds 24 bits exactly), packed by the EE
   (PPACH, PPACB): about 300 EE cycles a macroblock. The B picture cannot go to the GS
   straight either (no GS memory left; it is shown only after the picture before). And VU1 is
   no faster at the pixels: unaligned lanes cost 2-4 MR32s a vector, the rounding ITOF/FTOI;
   about 1000 VU1 cycles a macroblock reckoned, 28 ms a B picture, with the VIF slowing it
   down beside. So the prediction stays on the EE, made cheaper there:
   - **128-bit MMI is not faster than the 64-bit code** (measured, 2026-12-06): a version
     with QFSRV (MTSAB once a pass, the half pixel to the right in a second pass) and the means
     on 16 bytes took 69.0 ms a 1080 picture against 62.4. MMI's 128-bit operations issue in
     pipe 1 only, the 64-bit ALU operations in both: byte arithmetic on 16 bytes costs the
     same; the QFSRV saves the funnel shift, the second pass costs more. Also: inlining the
     prediction for avg as a constant made `finish` 17 KB (I-cache 16 KB): 82 ms. LLVM builds
     `<2 x i64>` shuffles <0,2>/<1,3> out of 64-bit loads and shifts, not PCPYLD/PCPYUD (asm
     then); and its MachinePipeliner crashed on a loop with a 128-bit asm result (fixed in
     LLVM, 7a757455f55a).
   - **Copies by DMA**: a macroblock of one direction, frame predicted, at whole pixels and
     whole columns (Y o 0, chroma o 0) is the reference's lines as they are: its Y and chroma
     are fetched straight into the macroblock in the scratchpad, no pixel work. In the clip a
     P picture has 4014 of 7316 such macroblocks, a B picture 3300 of 8160. P pixels 20.2 ->
     11.8 ms, B 29.5 -> 23.4; 1080p24 P/B 62.4 -> 58.9 ms a picture, 640 x 384 6.69 -> 6.15.
   - **The header codes on the EE, the hot code within the I-cache** (2026-12-06):
     macroblock_address_increment, macroblock_type and motion_code are decoded from FDEC's
     32-bit word by EE tables (VDEC's, ISO 13818-2 B.1-B.4, B.10) instead of a VDEC command
     each, and the slice's end is looked for in the same word: a command for 32 bits instead
     of one a code. Measured with the profile build B "rest" 11.3 -> 8.5 ms, P 3.0 -> 0.5. In
     the normal build that was lost at first (59.2 -> 60.3 ms): the slice loop was inlined
     into `mx_mpeg_picture` with its cold code, the FDEC poll inlined at every read, and the
     hot code (slices, issue, finish, vector) spanned 19.8 KB, more than the 16 KB I-cache.
     `slices` on its own and the refill out of line: 11.8 KB, 55.9 ms. Then a block at whole
     columns and pixels across (o 0, no hx) in a bidirectional or field macroblock is read
     as its tile's words without the funnel shift (54.7 ms), and no `sync.l` before a DMA
     start: the put's tags and pixels are in the scratchpad, the fetch's tags go out as UCAB
     stores before the registers' uncached ones (the R5900 keeps those in order on the bus;
     the 480 pictures' checksum is the same with and without it): 53.2 ms. 1080p24 P/B
     58.9 -> 53.2 ms a picture (the same build: 59.2 -> 53.2), 640 x 384 6.15 -> 5.46.
   - **Fewer register reads, leaner means** (2026-12-06): a read of a DMAC or IPU register
     costs some 45 cycles (the profile: one D_STAT read a macroblock, without waiting, took
     that much), and a macroblock read up to ten. The scratchpad channels' ends come from
     CPCOND0 (`bc0t`, D_PCR.CPC set for them; their CIS bits cleared before each start; the
     put waits for fromSPR alone), BDEC writes to the scratchpad by `mx_ipu_bdec_spr` and is
     waited for with one IPU_CTRL and one CHCR read (`mx_ipu_bdec_wait`), and the stream's
     next 32 bits after a BDEC come from IPU_TOP without an FDEC. The half-pixel means: the
     pixels one to the right shifted out of the words already loaded, and for mode 3 each
     line's two sums (upper six bits, lower two) made once and kept for the next line.
     `blocks` as a loop for Y and one for the chroma (no select a line). The picture is the
     same (480 pictures' checksum): 53.2 -> 51.5 (means) -> 51.0 (blocks) -> 50.4 (CPCOND0)
     -> 49.7 (IPU_TOP) -> 48.6 ms (BDEC wait); 640 x 384 5.46 -> 5.15.
     Where a 1080 picture's time goes now (profile and the profile build): I pictures are
     the IPU's (about 6 us a macroblock at this clip's 8.6 Mbit/s: 50 ms a picture, the EE
     waits half of it); B pictures the EE's: means ~17 ms, requests ~9, the headers ~10.
   - **What plays, by size and rate** (2026-12-06, SCPH-90006; Big Buck Bunny 20 s from
     60 s, 24 a second, `-g 12 -bf 2`, rates held by `-qmin 1 -lmin 118 -mblmin 1`: without
     them ffmpeg stops near 8.6 Mbit/s, so the clip above, "20M", is 8.6 Mbit/s). A
     picture's mean in ms, and the vblanks the 480 pictures fell behind with four frames:

     | Size | Mbit/s: mean ms (behind) |
     |---|---|
     | 1920 x 1080 | 20: 66.0 (532), 12: 54.4, 8: 48.7, 6: 44.7, 4: 40.5 (242) |
     | 1440 x 1080 | 15: 48.2, 10: 42.4, 6: 35.6 (125) |
     | 1280 x 720 | 12: 31.4 (5), 8: 27.3 (0), 3: 19.9 (0) |
     | 960 x 540, 720 x 480 | 8: 18.2 / 12.2 (0) |

     I pictures take the same at any rate (1080: 49.8 ms, IPU-bound); P and B grow with the
     rate (1080 at 4 / 8 Mbit/s: P 37.0 / 46.5, B 44.7 / 52.6 ms).
   - **Decoding ahead** (2026-12-06): `MX_MOVIE_AHEAD(n)`: n frames more (3.1 MiB each at
     1080), and `mx_movie_decode_ahead` decodes the pictures after the one waiting for its
     vblank, stopping between slices at a given time (`mx_mpeg_picture_until`,
     `MX_MPEG_PARTIAL`; `mx_mpeg_hold` keeps the pictures queued). So the mean counts, not
     the slowest picture. Same picture (480 pictures' checksum). Behind with two frames more:
     1080 at 4 Mbit/s 242 -> 46-65 vblanks, 6: 78, 8: 112; 1440 x 1080 at 6 Mbit/s 125 -> 9,
     10: 47. A third frame more gains nothing; a fourth at 1080 leaves too little VM, so
     the movie takes as many as leave 4 MiB of it free (25 MiB of frames swapped: 30 s).
4. **The rings and tasks** (`mx_sched`), MPEG-2's B pictures on them; P pictures on the EE.
5. MPEG-2 1080p24 measured whole; then the next codec's parser and residual block.

## MPEG-4 part 2 (`ee/src/ipu/m4v.c`, 2026-12-06)

MPEG-4 ASP as Xvid and ffmpeg write it (no quarter pixels, GMC, interlace or data partitioning)
goes through `<mx/mpeg.h>` like MPEG-2, with `mx_mpeg_refs`: the same frames, frame
management, `<mx/mbshow.h>`, decode ahead. A VOP is decoded a band of macroblock rows at a time:

- **EE, reading:** each macroblock's type and vectors (direct mode's from the last P VOP's,
  scaled by the times), its blocks' coefficients: intra DC and AC predicted, inverse quantized
  (H.263 or MPEG quantization), a list of the coefficients each block has.
- **EE, writing:** the blocks as MPEG-2 non-intra macroblocks for the IPU: coded_block_pattern,
  table B.14's codes in zigzag order (escapes for the rest), into a pinned stream.
- **IPU, BDEC** with a flat non-intra matrix of 16, `q_scale_type` 1 and scale code 1:
  (2 QF + sign) 16 / 32 = QF, each coefficient as it is (the DC too). The IPU applies MPEG-2's
  mismatch control (H.263 quantization has none: an extra 1 at coefficient 63 now and then) and
  keeps its output within -256 .. 255 (no difference after the prediction is added). The stream
  must end in a start code after the last macroblock: without one BDEC reads on and starves.
- **EE, prediction:** `vpred.h`, shared with mpeg.c, with MPEG-4's rounding control (means
  rounded down), 8 x 8 blocks (4V, direct mode) and vectors outside the picture: the part
  inside fetched, the rest made from its edge (at the macroblocks' edge, 368 lines for 360, as
  Xvid and ffmpeg).

Checked against ffmpeg on Big Buck Bunny clips by Xvid (`probe/p45_m4dec.c` writes frames to
host:, compared on the PC): within 1 on the first I VOP, PSNR 51 dB or more over 20 s with a GOP
of 240 (IDCT drift; up to 11 off near the GOP's end). Time a VOP on the SCPH-70004 (all 479):

| Clip (Xvid, 2 B VOPs) | I | P | B | mean | 24 a second |
|---|---|---|---|---|---|
| 640x360, 1.5 Mbit/s | 57.0 ms | 16.8 | 8.8 | 12.3 ms | yes |
| 1280x720, 4 Mbit/s | 175 | 54.9 | 29.6 | 40.9 | just (with decode ahead) |
| 1920x1080, 6 Mbit/s | 338 | 110 | 62.2 | 83.6 | no |

At 720p (with `MX_MPEG_PROF`): I VOPs ~100 ms reading and ~65 writing, P 26 + 11, B 6 + 2.4; the
bands (prediction beside BDEC) ~20 ms for every type. The EE's reading is the next to make
faster (the VLCs, I-cache: the reading code and the prediction's alternate).

Video packets (resync markers): ffmpeg's `mpeg4` encoder writes one a slice thread (so most files
it made with more than one thread have them: a packet a row or a few). At a macroblock's start a
marker is looked for (the stuffing to the byte's end, then the marker's zeros); its macroblock
number says where its packet begins, which in a B-VOP can be some macroblocks later (those without
bits, skipped as in the past P-VOP) and is never one at the VOP's end (the next start code looks
alike). In a packet the DC/AC predictions and the vectors' candidates from macroblocks before it
count as not there (14496-2 7.4.3, 7.6.5: DC 1024, AC 0; one candidate missing: 0, two: the third,
three: 0) and the B-VOP's vector predictors start at 0. Checked against ffmpeg: 60 VOPs of I, P and
B from ffmpeg with 24 threads, 56.8 dB or better; the Xvid clips unchanged (12.1 ms a VOP at 360p,
40.4 ms at 720p).

## AVI and MP3 (`ee/src/ipu/avi.c`, `<mx/mp3.h>`, 2026-12-06)

`<mx/movie.h>` plays AVI files: Xvid, DivX 5, ffmpeg's FMP4 (MPEG-4 part 2), or MPEG-1/2, with
MP3, MPEG audio layer II or 16-bit PCM. The headers (hdrl's strl lists: the first video and sound
streams, the video's extradata put first into the stream: its VOL) are read at the open; then the
movi list's chunks are taken apart as the file is read (RIFF AVIX parts too): the video's after
each other into the stream as an elementary stream, the sound's to the sound thread. Seeking:
the index (idx1, read at the first seek: its key frames with the sound's bytes and chunks before
each) gives the key frame at or before the time and the sound's time there; the pictures up to the
time are decoded and dropped. Played on the SCPH-70004 (640x360, 24 a second, 40 s): Xvid + MP3
CBR 44.1 kHz, ffmpeg's DX50 (video packets) + VBR MP3 48 kHz, PCM mono 32 kHz: no picture lost,
the sound 6-14 ms off at the end, also after a seek (to 25 s and 30 s: 24999 and 30000 ms).

MP3 (`ee/src/audio/mp3.c`): layer III of MPEG-1, MPEG-2 and 2.5 (8-48 kHz), mid/side and
intensity stereo, in single floats on the EE's FPU. The Huffman tables and scale factor bands as
numbers from ffmpeg's data files, the synthesis window layer II's; x^4/3, the IMDCTs' cosines and
windows made at the first `mx_mp3_init`. Within 1 of 32768 of ffmpeg's float decoder (lame's
CBR, VBR, joint and plain stereo, mono, 22.05 kHz; shine at 32 kHz; `tests/ps2/mp3.c`). A frame of
44.1 kHz stereo (26 ms) takes 3.4 ms on the PS2, as layer II: the sound thread's. Not tested:
intensity stereo and mixed blocks (lame writes neither).

Found on the way in `movie.c`: the sound thread decoded all the sound waiting before it started
the sound (an AVI has 3 s of it: a jump of 0.7-0.9 s at the start, 0.1 s in a program stream); a
burst of reads (the first update reads 200 KiB) overflowed the sound's ring while the sound thread
(below the caller) could not run; and MPEG audio was thrown away as "no frame" when the samples had
no room (VBR at 48 kHz fills the 3 s): the last second was missing.

Open: an n-VOP that is not after a packed B (a repeated picture) and an empty video chunk (a
dropped frame) give no picture, so the pictures run ahead of the sound by one; MS MPEG-4 (DIV3)
and H.264 are refused at the open.

## AC-3 (`<mx/ac3.h>`, 2026-12-06)

`ee/src/audio/ac3.c`: AC-3 (ATSC A/52) from mono to 5.1, at 32, 44.1 and 48 kHz, in floating
point but for the bit allocation (integers, as the standard has it). Coupling, rematrixing, short
blocks, delta bit allocation, dynamic range control (applied, as ffmpeg does by default). Mixed to
stereo as A/52 7.8 (Lo/Ro, the frame's centre and surround levels, the LFE left out, scaled so the
sum is 1) before the inverse transform, which is linear: per output one transform of the channels
in long blocks and one of those in short blocks, and the overlap kept mixed; exact, unlike mixing
the overlap afterwards. The tables (`ac3_tab.h`) are the standard's as numbers from ffmpeg's data
files; the window and twiddles are computed. The transform is a DCT-IV through a complex FFT of a
quarter of the samples. Not E-AC-3.

Against ffmpeg (its float decoder, dither flags cleared with `tools/ac3-nodither.c` so neither adds
noise): within 1 of 32768 over all 18640 frames of the Big Buck Bunny surround AVI's 5.1 track and
over ffmpeg-encoded stereo and mono, but for one frame: ffmpeg starts with `downmixed = 1` and
"upmixes" the overlap at the first block with short and long blocks side by side even when it
did not mix, which zeroes C, Ls and Rs's overlap there (frame 639; ffmpeg's error). On the
SCPH-70004: 3.3 ms a 32 ms frame of 5.1 at 448 kbit/s (a tenth of the EE), 2.2 ms a frame of
stereo at 44.1 kHz. `tests/ps2/ac3.c` (fixtures from `tools/mpeg-fixtures.sh`).

In `<mx/movie.h>`: AC-3 in an AVI (format 0x2000, also inside WAVE_FORMAT_EXTENSIBLE, as ffmpeg
writes 5.1) and in a program stream (private stream 1, substreams 0x80-0x87: a DVD's VOB;
`MX_PS_AC3`). Played on the SCPH-70004, 40 s each: Xvid 640x360 + the film's AC-3 5.1 in an
AVI, MPEG-2 640x352 + AC-3 in a VOB: no picture lost, sound 0-12 ms from the picture at the end, no
jumps; a seek to 25 s in each lands and plays on in step. The film itself (1920x1080 FMP4, 12
Mbit/s) plays with its sound but not in real time: 102 ms a picture, so 815 of 2037 pictures in
30 s and the sound jumps to keep up.

## Found on the way

- HLSL compute: a loop inside a loop (also `[unroll]`) after `GetDimensions` breaks clang's
  front end ("Loop intrinsic cannot be preceded by a convergent operation"); one loop with the
  inner bodies written out compiles. For the LLVM worktree to fix.
- GS: DTHE dithers CT32 passes too; a sprite in context 2 right after context 1 drawing lost
  pixels at its start; a 48 wide sprite with 48 texels stepped one texel short (PCSX2 draws it
  right); T8 blocks lie in a page as CT32's (`gif-gs.md`).
- The compiled CSC loop is 172 VU cycles for 16 pixels, most of it empty slots and the index
  arithmetic done through floats (j >> 4 by ITOF/MUL/FTOI).
