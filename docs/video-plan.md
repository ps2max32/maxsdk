# Video and pictures: the plan

Decoding of pictures and video for every maxsdk program, on the EE's IPU (EE User's Manual,
ch. 8) where it helps. All of it is new code in C; nothing is taken from Sony's libmpeg or
ps2sdk's. What is measured about the IPU: [ipu.md](ipu.md).

## What the hardware gives

The IPU decodes MPEG-1/2 macroblocks: the variable-length codes, the inverse quantization, the
IDCT, and the conversion to RGB32 or RGB16 (with an ordered dither), or to 4-bit indices of a
given CLUT. Its limits decide the plan:

- **No motion compensation.** A picture of intra macroblocks only (an I picture) is decoded by
  the IPU alone (`IDEC`, a slice a command). For P and B pictures it decodes a macroblock's
  blocks (`BDEC`); the EE adds the prediction and has the IPU convert the result (`CSC`).
- **4:2:0 only**, sizes in whole macroblocks (16 x 16).
- **The codes are MPEG's.** JPEG has the same transform but its own Huffman tables, and
  its samples use the full range where the IPU's conversion is BT.601's 16–235: a JPEG is
  decoded on the EE (`<mx/pic.h>`).
- Output comes a macroblock at a time (16 x 16 pixels each), not in the picture's lines.

| What | Path | Expected limit (to be measured) |
|---|---|---|
| MPEG-2/MPEG-1 video, I pictures only | IPU alone | measured: 720 x 576 decodes in 5.3 ms (`ipu.md`), so 50/60 a second with time to spare; 1280 x 720 (3600 macroblocks, about 12 ms) into a CT16 frame buffer to be tried |
| MPEG-2/MPEG-1 with P and B pictures | IPU + EE | MP@ML, 720 x 576 at 25, 720 x 480 at 30 |
| JPEG (baseline), PNG | EE | any size that fits; not at video rates |
| MPEG-4 part 2 (Xvid, DivX) | done 2026-12-06 (`ee/src/ipu/m4v.c`, in AVI files with MP3 or AC-3: `<mx/movie.h>`) | the EE reads the macroblocks, the IPU does the IDCT: 640x360 in 12 ms, 1280x720 in 40 ms (docs/video-pipeline.md) |
| H.264 and later | not planned | no help from the IPU beyond the colour conversion |

The 4 MiB of GS memory, not the IPU, ends it: 1280 x 720 fits as CT16 only when decoded
straight into the buffer shown; 1920 x 1080 does not fit. I pictures only take about 1–1.5
MB/s at 720 x 576: more than a USB stick gives on the PS2 (about 0.9 MB/s), fine from the
HDD or the network.

## Files

Standard files, made with ffmpeg; no converter of our own:

- video: an MPEG-2 (or MPEG-1) video elementary stream, `.m2v`
  (`ffmpeg -i in -c:v mpeg2video -g 1 -q:v 3 -s 640x448 out.m2v` for I pictures only);
- with sound: an MPEG program stream, the video with PCM (or MPEG audio layer II) beside it;
- a still picture: one I picture (the same decoder), or a JPEG.

Sony's `.ipu` and `.pss` are not needed: `.ipu` exists to have the macroblocks in columns
(so that the IPU's output is a strip of the picture), which the upload chain below makes
unnecessary.

## Layers

| Layer | Header | What |
|---|---|---|
| The unit | `<mx/ipu.h>` | every IPU command, its two DMA channels, waiting asleep (interrupts), the stream's position |
| MPEG video | `<mx/mpeg.h>` | headers parsed on the EE, pictures decoded: I by `IDEC`; later P/B by `BDEC` + motion compensation in C (MMI through the compiler's vectors) + `CSC` |
| Into GS memory | `<mx/mpeg.h>` | a DMA chain, built once for a picture size, that sends the decoded macroblocks to their places in a texture or the frame buffer (one IMAGE transfer a macroblock, the data by reference) |
| The program stream | `<mx/mpegps.h>` | a file's packets taken apart: video, LPCM sound, time stamps |
| A movie | `<mx/movie.h>` | a file as the source, a thread that reads ahead, the pictures decoded when due, sound through `mx_snd`'s stream in step with them |
| Pictures | `<mx/pic.h>` | a still from a JPEG or PNG file to pixels the GS takes, on the EE |
| libgl | | a decoded picture as a texture (video in a 3D scene) |

Under mx OS the IPU belongs to the program in front, as the GS, VIF and VUs do (the kernel
resets it when a program ends). The decoder is a library in the program, not a service. For
the home button (mx OS plan, step 5) a movie stops at a picture and loads the IPU's tables
again when it goes on; the shell may use the IPU in between.

Rules that hold throughout: no busy waits (the IPU's interrupt and its channels' wake a
semaphore); streams and pictures in VM are pinned in one piece for the DMAC; a retail PS2's
32 MiB.

## Steps

Each step counts once it ran on the PS2.

| Step | What | State |
|---|---|---|
| V0 | `<mx/ipu.h>`, `tests/ps2/ipu.c` (every command on streams made in the test), the registers in `ee/gen/hw_desc.py` | done: PS2 and PCSX2, 2026-11-13 |
| V1 | `<mx/mpeg.h>`: sequence and picture headers, I pictures by `IDEC`, the upload chain; `tests/ps2/mpeg.c` on streams made by ffmpeg from Big Buck Bunny (`tools/mpeg-fixtures.sh`) against ffmpeg's decoding; `examples/movie` plays an `.m2v` from `host:` as it reads it, `examples/moviehd` one of 1920 x 1080 in 1080i | decodes right on the PS2 and PCSX2; the example ran on the PS2 (its picture on the TV not yet confirmed); open: the upload's time, RGB16 into a CT16 buffer, 1280 x 720 |
| V2 | `<mx/movie.h>`: a movie from a file for any program: the program stream taken apart (`<mx/mpegps.h>`), a reading thread, LPCM sound through `mx_snd`'s stream with its rate steered to the picture (a linear interpolation on the EE, 3 parts in a thousand at most; a jump when far off), buffers from the pinned and the pageable heap. `mx_movie_update` once a frame for a frame loop (`examples/movie`), or `mx_movie_decode` / `mx_movie_shown` / `mx_movie_poll` for a player that times pictures itself (`examples/moviehd`) | done on the PS2, 2026-11-13: 1920 x 1080 at 24 a second with sound, no picture late, the sound within -3 .. 9 ms of the picture by the stream's count (SCPH-90006); 640 x 384 in a 50 Hz frame loop, 720 pictures in 1502 frames (SCPH-70004). Since: `MX_MOVIE_LOOP`, `mx_movie_pause`, `mx_movie_rewind` (a 6 s clip three times over: 432 pictures in 906 frames of 50 Hz), and a movie is over when its last sound has played. MPEG audio layer II (`<mx/mp2.h>`, in integers; the standard's tables as numbers from pl_mpeg): a frame of 48 kHz stereo decodes in 3.4 ms on the PS2, a seventh of the EE, within 6 of 32768 of ffmpeg's samples; clips with it at 48 and 44.1 kHz play in step (6-8 ms). Seeking: `mx_movie_seek(ms)` / `mx_movie_time_ms` in program streams: the length from the last video time stamp in the file's last 256 KiB (`duration_ms`), a byte place by the mean rate (once corrected), then on from the first sequence header there; then the pictures up to the asked time are decoded and dropped: on the PS2 a 30 s clip lands on the asked time to the picture (24999 of 25000 ms, 20000 of 20000) and plays on in step (sound 3-20 ms behind). To do: its window by MMI (it is most of the 3.4 ms); time stamps beyond the start; seeking in a stream without time stamps (.m2v) |
| V3 | P and B pictures (`mx_mpeg_refs`): the macroblock's header and vectors by `VDEC`/`FDEC`, its blocks by `BDEC` (the IPU's interrupts off, its commands looked at: `mx_ipu_direct`), the prediction in C eight pixels at a time in 64-bit registers while the IPU decodes, pictures in Y, Cb, Cr (four since 2026-12-05: the one shown is not written), the picture to show converted by `CSC`, or (`<mx/movie.h>`) by the GS as it shows it (`<mx/mbshow.h>`); frame pictures with frame and field prediction, MPEG-2 and MPEG-1; `<mx/movie.h>` finds such a stream out by its second picture | decodes right on the PS2 (three streams against ffmpeg's decoding, mean difference 0.05 of 255) and PCSX2. Speed (`ipu.md`): 640 x 384 in 12.4 ms a picture, 720 x 576 in 20.7 ms: both play at 24 a second with sound, no picture late. To do: field pictures, dual prime, concealment vectors |
| V4 | `<mx/pic.h>`: stills to pixels for the GS (CT32, pinned memory): JPEG (baseline and extended sequential, grey and colour with any of the usual chroma sizes, restart intervals) and PNG (all colour types and depths, not interlaced; its own inflate), both in C on the EE; `tests/ps2/pic.c` against ffmpeg's decoding (PNG the same pixels, JPEG within 3 of 255); `examples/picture` shows one | done on the PS2 and PCSX2, 2026-11-13: 640 x 384 read from `host:` and decoded in 78 ms (JPEG, 42 KB) and 292 ms (PNG, 336 KB; 454 ms before inflate looked codes of up to 9 bits up in a table). To do: progressive JPEG; RGB16 with dither and the IPU's 4-bit CLUT (`PACK`) for textures that must be small; a still of I-picture MPEG is `<mx/movie.h>`'s |
| V5 | For a graphics library: `mx_movie_raster` / `mx_mpeg_raster` give the picture as lines of pixels (`glTexSubImage2D` takes them); to do: libgl taking the macroblocks without the copy, stop and go on for the home button (with the kernel's step 5), the shell's use (backgrounds, previews) | the copy is there and tested; the rest is open |
| V6 | 1080p24 with P and B pictures: see "1080p24 with P and B pictures" below; `-DMX_MPEG_PROF` counts the decoder's time by stage | step 1 (measuring) done on the PS2, 2026-12-05: 112 ms a picture, the prediction most of it; step 2 (the prediction in the scratchpad, one macroblock behind the IPU): 90.5 ms; on the EE alone it does not fit (see the section). Then the show block on the GS (`docs/video-pipeline.md`, `<mx/mbshow.h>`): the IPU's CSC is gone from P/B streams and the GS's show runs beside the next decoding: 65.6 ms a picture (12 a second at 1080p24), 640 x 384 in 7.2 ms |

## 1920 x 1080 and 1280 x 720

Film in full HD plays as I pictures (`examples/moviehd`, `ipu.md`): decoded to RGB16 with
dither into the one buffer that fits GS memory (1920 x 1088 in CT16, 510 of the 512 pages),
which is the buffer shown: no second buffer, no textures, nothing else on the screen.

- A picture is sent from the vblank it is due on: the transfer goes down the buffer in 6.7 ms,
  the screen reads it in a frame's time, so the read-out never passes what is being written.
  Sent from anywhere else in the frame it tears (seen on the TV with the first version, where
  most pictures went out late).
- One thread is enough: the file is read while a picture is sent, then the next is decoded:
  35 ms of the 41.7 ms a picture has at 24 a second (decoding 23.5 ms, sending with the
  reading 11.7 ms). 720 pictures, none late (SCPH-90006, 2026-11-13).
- 1080i (the BIOS's mode, FIELD: a film frame 2 and 3 fields at 60 Hz) and 1080p24
  (`mx_video_1080p24`, with `mx_video_1080p25`: 1080p30's timing with a line of 2750 and 2640
  clocks) both give a picture on the TV tried, over component.
- Real fields, 60 a second in 1080i (`examples/moviehd` with a stream of 1920 x 540
  pictures, made by ffmpeg's `interlace` and `separatefields` from 60 frames a second): no
  3:2 judder, every field its own moment. FRAME mode, the 1088-line buffer as two field
  pictures (lines 0 and 544; two buffers of their own would take 270 pages each, as 544 lines
  end in half a page row): a field is sent into the half that is not on the screen at any
  time in the field before its own, and DISPFB's DBY moves to it at its vblank. Decoding a
  field 12.1 ms (the longest 13.7), sending 3.2 ms (4.7): 1200 fields (20 s) with none late
  (SCPH-70004, 2026-12-03). The decoding time does not change with the bits: 35 to 61 KB a
  field (q 6 to 2, 3.7 MB/s from `host:`) all 12.0-12.2 ms.
- Big Buck Bunny from its 1080p60 version (Blender), 30 s with MPEG audio, I pictures at q 6,
  on the SCPH-90006 (2026-12-04): 1080i60 (60 fields) with the rate held to 50 Mbit/s
  (`-qmin 6 -b:v 40M -maxrate 50M -bufsize 6M`: at most 6.3 MB/s a second) plays its 1800
  fields 0 to 6 fields behind (five runs; 0 to 114 fields sent just after their vblank), the
  sound within -53 .. 11 ms: decoding 12.15 ms and the send with the file's packets 3.94 ms
  are 16.1 of a field's 16.7 ms. Unheld, its fast scene asks 9.2 MB/s, the network's limit,
  and 40 fields come late there. More room: the send beside the next field's decoding (two
  pictures in EE memory, 4 MiB). 1080i50: 1500 fields, 3 late. 1080p24: 720 pictures,
  none late, the sound within -13 .. 15 ms. What it took:
  - the sound on a thread of its own (`<mx/movie.h>`), below the caller: MPEG audio is a
    seventh of the EE, and in the caller's thread it came after each field's send; now it
    runs while the caller sleeps on the IPU. Before: 568 fields late of 1800 (1080i60),
    96 pictures of 720 (1080p24);
  - reading for the sound only while 8 reads' room stays free in the stream's buffer: with
    the buffer full every read moved 1.4 MB down (2 ms a field);
  - `mx_gs_frame_begin` and `mx_gs_wait_vsync` sleep instead of spinning (a frame loop's
    movie sound had no turn).
  Open: which CSR.FIELD is the top field on a TV (`top0` / `top1`), the SCPH-70004, the HDD
  for streams above the network's 9 MB/s.
- 1280 x 720 in 720p (60 Hz, a picture 2 and 3 vblanks): decoding 10.8 ms. Its buffer is 240
  pages, so two would fit.
- No 720p at 24 Hz: its line is 4125 clocks of 74.25 MHz with the picture in the first third.
  The front porch field holds 2047, and the CRTC's description (`mx_crtc_regs`) wants the
  middle of the line inside the picture; moving the picture there puts it 39 % to the right
  of where a TV looks for it. Not tried on the GS.
- The data: 90 KB a picture here (a 480p source scaled up); real 1080 lines will be 150-300
  KB, 4-7 MB/s: the network's fast path (about 9 MB/s) or the HDD.
- The program's core memory: the picture (4.2 MiB), its chain (0.8 MiB) and the stream's
  buffer. A first version with 7.3 MiB of core did not start: the kernel stopped while
  loading it (after "VM pool", before "loaded") and the console had to be switched off. With
  5.5 MiB it runs. For the kernel's side to look at.

## P and B pictures: where the time went

640 x 384 (960 macroblocks), by counters in the first version of the decoder: of 26.3 ms a
picture, the prediction took 8.3 ms, reading the macroblocks' headers and vectors from the IPU
about 6.5 ms, the conversion for showing 6.5 ms, the blocks into the picture 3.6 ms, BDEC 2.0
ms. It is 12.4 ms now (720 x 576: 20.7 ms), by:

- (until 2026-12-05; now in columns, `<mx/vpic.h>`, `video-pipeline.md`) pictures kept as macroblocks (the IPU's RAW8) and not as planes: `CSC` takes a picture as
  it lies (no copy for showing), and a prediction reads about half the cache lines (its
  reference block is in two to four macroblocks side by side, fetched into a small buffer on
  the stack; the prediction is bound by memory, the references are not in the 8 KiB cache);
- `FDEC` and `VDEC` written and read in line (the result and its busy bit are one register),
  not through a call and a wait's loop;
- the blocks added and clipped sixteen at a time in 128-bit registers (the compiler's
  vectors: `pextlb`, `paddh`, `pmaxh`, `pminh`, `ppacb`);
- the IPU decoding a macroblock's blocks while the EE makes its prediction.

Left to try: a prefetch of the reference as soon as the vectors are known; the headers parsed
on the EE from memory.

Open points:

- P/B decoding uses the scratchpad for the prediction (toSPR, fromSPR), as Sony's did; a
  program that uses the scratchpad itself has to share it. Decide in V3, after measuring
  whether main memory through the cache is fast enough.
- With sound, a picture needs what belongs to it read well ahead: mxsnd's stream holds a
  tenth of a second, so the samples must be on the EE about a fifth of a second before they
  are heard. With 224 KiB of video read ahead (100 ms at 1080 lines) the sound ran dry and
  stayed 100 ms late; with 448 KiB it holds. `<mx/movie.h>` should read ahead by time, not
  by bytes.
- Reading in the main thread does not fit 1080 lines once sound is on (a read took 10-11
  ms beside the sound, 7 without): a picture missed its vblank every other time. The
  reading thread is needed, not a refinement.
- The interrupts of a picture (FDEC and IDEC a slice: about 110 for 576 lines): whether
  polling FDEC, which ends within cycles, saves time worth having.
- A stream held in VM: pinned in one piece now; in pieces would need the position kept
  across `mx_ipu_more`.

## 1080p24 with P and B pictures

The goal: 1920 x 1080 at 24 a second from an ordinary MPEG-2 stream with P and B pictures
(`-g 12 -bf 2`, MP@HL), in `mx_video_1080p24`, with sound. Such a stream needs 15-25 Mbit/s
(2-3 MB/s) instead of the 4-7 MB/s of I pictures only: the network's fast path with room to
spare, and closer to what a media server can deliver.

What it takes, from the numbers above:

- A picture has 41.7 ms. 8160 macroblocks a picture; P/B decoding now costs 12.8 us a
  macroblock (720 x 576: 20.7 ms for 1620), which would be about 104 ms. To leave room for
  the sending (6.7 ms of PATH3 from the vblank, beside the decoding but on the same bus) and
  the reading, the decoding must come down to about 35 ms in the mean, 4.3 us a macroblock:
  three times faster.
- The IPU alone is not the limit: IDEC (VLC, IDCT and CSC) runs 1080 I pictures at 2.9 us a
  macroblock, and a P/B macroblock has fewer coded blocks (skipped ones none). The time is on
  the EE and in the waits between the two: each macroblock's header and vectors by
  VDEC/FDEC, the prediction, the add. The EE and the IPU have to work beside each other
  almost all the time.
- Memory: three pictures (3.1 MiB each, RAW8 macroblocks then, columns now: the same size, 9.4 MiB), the RGB16 picture to
  send (4.2 MiB, two of them to decode one ahead) and the chain (0.8 MiB): 14-19 MiB that the
  DMAC reaches. A program with 7.3 MiB of core did not start (above): the kernel's side first.
- GS memory stays as for I pictures: the one CT16 buffer shown, nothing else.

Steps:

1. **Measure at 1080.** A real 1080p source (Big Buck Bunny exists at 1920 x 1080), encoded
   `-c:v mpeg2video -g 12 -bf 2 -b:v 20M`; decoded without showing (`examples/movie` with
   `-DMBS_MAX=8160`), counters per stage as in "where the time went", for I, P and B pictures
   apart, with the share of skipped and coded macroblocks. Needs the memory of step 0 of the
   kernel's side (the core limit) or a decode-only run with smaller buffers.
2. **Decode one picture ahead.** Two RGB16 pictures in EE memory, the one due sent at its
   vblank: then the mean counts, not the slowest picture (B pictures are cheaper, I pictures
   23.6 ms, P the dearest).
3. **Fewer round trips to the IPU.** The macroblock header's bits counted on the EE from the
   stream in memory and skipped by one FDEC; the reference prefetched (toSPR) as soon as the
   vectors are known; the prediction of the next macroblock while BDEC runs on this one.
4. **The prediction on VU0** (as SMS did its IDCT on VU0) if step 1 shows the EE bound after
   step 3: the EE then only drives the IPU and the DMA.
5. **Sound and the stream**: `<mx/movie.h>` with LPCM or MP2 beside the video, 2-3 MB/s from
   the fast path or the HDD; then a stream from the PC (the server of step V7, to be written).

Step 1, measured (2026-12-05, SCPH-90006, `examples/moviehd` built with
`EXTRA_CFLAGS=-DMX_MPEG_PROF`): Big Buck Bunny's 1080p60 source at 24 a second, 20 s, `-g 12
-bf 2 -b:v 20M` (ffmpeg gave 8.6 Mbit/s: the film is easy), 41 I, 120 P, 319 B pictures. The
13.6 MiB of pinned memory (three pictures and the RGB16 one) were no trouble. A picture took
112 ms in the mean (the longest 188), 1115 vblanks behind over 480 pictures. Per picture, in
ms:

| | slices | prediction | waiting for BDEC | blocks added | the rest (headers, vectors, VDEC/FDEC) | CSC | all |
|---|---:|---:|---:|---:|---:|---:|---:|
| I | 62.3 | 0.5 | 39.9 | 11.0 | 10.9 | 18.9 | 81 |
| P | 85.9 | 57.2 | 7.1 | 6.2 | 15.4 | 19.3 | 105 |
| B | 99.1 | 82.4 | 1.2 | 1.8 | 13.7 | 19.3 | 118 |

Macroblocks a picture: P 5675 coded and 2484 passed over (843 intra, 3596 with blocks, 1235
without); B 5626 and 2533 (1246 with blocks, 4380 without, 2069 of the coded ones from both
directions). So:

- **The prediction is most of it**: 82 ms in a B picture, 10 us a macroblock (about 3000
  cycles), for little arithmetic. It is bound by memory: a direction reads up to four
  macroblocks of the reference (24 cache lines), at about 80 cycles a line missed; a B
  macroblock from both directions twice that. The IPU waits for it (BDEC is done long before).
- **CSC is 19 ms a picture**, after the slices and alone on the IPU: half the budget. It
  must run beside the EE's work, not after it.
- The rest (13.7-15.4 ms: the headers and vectors through the IPU) is a third of the budget.
- I pictures by BDEC take 81 ms (by IDEC, as I pictures alone, 23.6): BDEC's intra
  macroblocks 4.9 us each. One picture in 12, so it weighs little once pictures are decoded
  one ahead.

The plan from here (steps 2-4 above in this light):

2. **The prediction from the scratchpad**: as soon as the vectors are known, a toSPR chain
   (one REF tag a macroblock, 384 bytes) brings the one to four reference macroblocks it needs,
   double buffered, while the EE predicts the macroblock before; then 128-bit loads (`lq`,
   aligned in the scratchpad) and MMI. Passed-over macroblocks with no motion (P pictures):
   not copied, the conversion's chain reads them from the reference. Goal: B 82 -> 15 ms.
3. **The IPU's conversion beside the EE**: a slice in two passes: the IPU's (VDEC/BDEC: the
   vectors and the blocks into a slice buffer), then the EE's (prediction and adding) while the
   IPU converts a row of the picture before (CSC a row, the input switched back to the stream
   at the next slice, as now at every slice's start code). Takes CSC's 19 ms off the EE's way.
4. **Decode one ahead** (two RGB16 pictures): the mean counts.
5. **VU0 for the prediction** if 2 leaves the EE above its budget: then the EE only drives
   the IPU and the DMA. Budget for a B picture after 2 and 3: rest 14 + prediction 15 + adding 2
   + waits 2 = 33 ms, CSC beside it.

Step 2, first part (2026-12-05, SCPH-90006, the same clip): the prediction from the
scratchpad. A picture is no longer in the EE's cache at all: a macroblock's reference
macroblocks come by a toSPR chain (one REF a row of them, both directions in one chain) into
tiles in the scratchpad, the macroblock is put together there (prediction, then BDEC's blocks)
and goes to its picture by fromSPR. What it showed:

- **The prediction was not bound by memory**: the DMA alone took 82.4 -> 79.1 ms (the fetch
  itself 8.4 ms of it). The time was the EE's own: eight pixels a step through unaligned loads,
  with the half-pixel mode tested in the inner loop.
- The pixels from aligned 64-bit words of the tile, funnel-shifted (the same words and shifts
  on every line, so worked out once a block), one inner loop for each mode and plane, Cb and Cr
  in one loop: the pixels of a B picture 56.6 -> 30.3 ms, all of a picture 112 -> 91 ms in the
  mean. (A first try with the words in a small array, indexed at run time, was slower: 93 ms;
  the array went to the stack.)
- B picture now, ms: slices 74.0 = prediction 54.2 (pixels 30.3, DMA 8.4, the rest: working
  out the blocks and tiles, the chain, the DMA's registers) + headers and vectors 15.9 + BDEC
  waits 1.8 + adding 2.1; CSC 19.3. P: slices 69.8 = prediction 39.4 (pixels 20.0, DMA 5.6) +
  15.0 + 8.9 + 6.5; CSC 19.3.
- The kernel's profiler (`PERF="e1=1 p1=20000 buf=4m flags=u"`): of the time the EE works,
  waiting for the DMAs (`dma_done`, toSPR and fromSPR) is the largest single line, a tenth.
  The decoder's code is in VM and misses the I-cache in `copy_mb`, `vector` and `slices`.

Next, in that order: the prediction one macroblock behind the IPU (the tiles and BDEC's
blocks double buffered: while the IPU decodes macroblock n's blocks and the DMA fetches its
tiles, the EE predicts n - 1), so neither the DMA nor BDEC is waited for; the setting up per
macroblock made smaller (frame prediction worked out directly); the decoder's hot code in core
memory; then step 3 (CSC beside the EE). Reckoned for a B picture after these: pixels 30,
setting up 6, headers and vectors 14, adding 2, CSC beside it: about 52 ms, still above 35: the
pixels on VU0 (step 5) or fewer of them (see below) will be needed.

Step 2, second part (2026-12-05): the prediction one macroblock behind the IPU (`issue`,
`finish`: an item's tiles, BDEC's blocks and the macroblock put together twice in the
scratchpad, the two items in turn; `mx_mpeg_refs` has no `block` any more, the decoder uses all
of the scratchpad). The tests pass on the PS2; the wait for the tiles went from 8.4 to 0.2 ms a
B picture, but the picture took the same (91.6 -> 90.5 ms in the mean): what the EE no longer
waits for in `dma_done` it loses elsewhere, likely to the DMA's use of the scratchpad and the
bus while the EE works in it. Where a B picture's time is now, ms: pixels 31, the rest of
issuing and finishing (working out blocks and tiles, the chain in uncached memory, the DMA's
registers, `mx_sync`, waiting for fromSPR) about 22 (some 800 cycles a macroblock), headers
and vectors 15, BDEC waits 2, adding 2; CSC 19.

**What this says about the goal.** The pixels (31 ms) and the headers and vectors (15) alone
come to 46 ms, more than the 35 a picture may take, before any overhead or CSC. On the EE
alone 1080p24 with B pictures does not fit: it needs the pixels on VU0 (step 5) beside the EE,
which then keeps the IPU and the DMA going, and the headers and vectors cheaper; or less to do
(720p: 3600 macroblocks instead of 8160, about 0.44 of the work, is within reach now).

From here the work goes on as a pipeline of codec-free blocks over the units:
`video-pipeline.md` (2026-12-05).

If three times does not come: P pictures only (`-bf 0`, no averaging of two references) is
the first thing to measure against.

