# GIF and GS

| Fact | Value | Conditions | Source | Date |
|---|---|---|---|---|
| FRAME/ZBUF/DISPFB count 2048-word pages, TEX0/BITBLTBUF 64-word blocks (`MX_GS_PAGE`) | | manual; a readback with a page number as block number read the wrong buffer | `tests/ps2/gs.c` | 2026-10-23 |
| DISPFB/DISPLAY/PMODE are write-only (reads give garbage); maxsdk keeps a shadow | | | `tests/ps2/gs.c` | 2026-10-23 |
| PATH3 (GIF channel) IMAGE upload, 64 KiB | 4.49 / 4.52 cycles/qw | CT32 | `probe/p3_gs.c` | 2026-10-23 |
| PATH2 (VIF1 DIRECT) IMAGE upload, 64 KiB | 5.46 / 5.49 cycles/qw | | `probe/p3_gs.c` | 2026-10-23 |
| PATH1 (VU1 XGKICK) IMAGE of 960 qw from VU1 memory, incl. the VIF1 start | median 3.62 cycles/qw (min was an outlier) | | `probe/p3_gs.c` | 2026-10-23 |
| PATH3 and PATH2, 64 KiB each, started together | 43369 cycles with GIF_MODE.IMT = 0, 41793 with IMT = 1 (≈ the sum: the paths take turns) | | `probe/p3_gs.c` | 2026-10-23 |
| Clear 640×224 32-bit colour + 24-bit Z with one sprite | 42798 / 43198 cycles | | `probe/p3_gs.c` | 2026-10-23 |
| vsync period | 4 920 116 cycles (59.94 Hz) | NTSC interlaced frame mode | `probe/p3_gs.c` | 2026-10-23 |
| 100 A+D writes with the checked packet builder | into uncached 2637, into SPR 2220 cycles (22–26 per quadword) | | `probe/p3_gs.c` | 2026-10-23 |
| SIGNAL with a SIGLBLID update, LABEL, FINISH, IMR via `GsPutIMR`, local→host readback (VIF1 FDR + BUSDIR) | work as the manual says | | `tests/ps2/gs.c` | 2026-10-23 |
| spin demo (synchronous frame loop: PATH3 + PATH1 + FINISH per frame) | 120 frames in 146 vsyncs (PCSX2: 119) | | `examples/spin/spin.c` | 2026-10-23 |

Consequence: the checked packet builder costs ~25 cycles per quadword, 5–6x the DMA cost of the
same data; hot loops should use the cursor emitters (D5a) or constant packets.

## Phases 5-6 (PS2, 2026-10-23)

| Fact | Value | Conditions | Source | Date |
|---|---|---|---|---|
| Cursor emitters (`<mx/emit.h>`, two `sd` per quadword), 100 A+D into SPR | 2.63 cycles/qw (checked builder 23.1) | | `probe/p5_fast.c` | 2026-10-23 |
| The same with `pcpyld` + `sq` (inline asm) | 5.08 cycles/qw: slower than two `sd` | | `probe/p5_fast.c` | 2026-10-23 |
| Emitters, 150 PACKED RGBAQ + XYZ2 vertices into SPR | 3.16 cycles/qw (checked builder 34.8) | | `probe/p5_fast.c` | 2026-10-23 |
| GS LABEL, GIF DMA start until the EE sees it (polled SIGLBLID) | 236 / 323 cycles | 2-qw A+D packet | `probe/p5_fast.c` | 2026-10-23 |
| A second SIGNAL while CSR.SIGNAL is still set **stops the GS** (the LABEL after it is not written); writing CSR.SIGNAL lets it go on, 208 cycles to the LABEL | | GS interrupts masked | `probe/p5_fast.c` | 2026-10-23 |
| spin on the frame pipeline: 120 frames in 119 vsyncs, no missed vblank (the phase 3 synchronous loop: 146 vsyncs) | | | `examples/spin/spin.c` | 2026-10-23 |
| scene, 64 textured lit cubes + a 64x64 texture streamed every frame: 240 frames in 239 vsyncs, missed 0; EE builds a frame in 70 k cycles | | | `examples/scene/scene.c` | 2026-10-23 |
| scene without vsync, 256 cubes (3072 triangles): VU1 batches double buffered **440 k cycles/frame**, a FLUSHE after every batch 581 k: double buffering saves 24 % on the render path | | | `examples/scene/scene.c` | 2026-10-23 |

## Triangles (PLAN_PROCGEN P0, PS2, 2026-10-23, `probe/p9_gs.c`)

640×224, 32-bit colour, Z24 test GEQUAL with Z writes. EE cycles. PATH3 = 4096 triangles in
one GIF DMA from memory; PATH1 = 256 triangles kicked 9 times from VU1 memory (difference to
one kick). "side s" = right triangles of s×s/2 pixels in rows; ADC = vertices sent, not drawn.

| Fact | Value | Conditions |
|---|---|---|
| **GS triangle setup floor, Gouraud or textured** | **8.0 cycles per triangle** (4 GS cycles) | strips of 2–8 px, PATH1 PACKED or REGLIST, PATH3 REGLIST |
| … flat (IIP = 0, untextured) | 4.2 cycles per triangle | PATH3 REGLIST strips, 2 px |
| **PATH1 transfer (ADC)** | **2.0 cycles per GS register written**: PACKED 2.0 cycles/qw, REGLIST 4.0 cycles/qw | REGLIST halves the qw, not the time |
| PATH3 from memory (ADC) | 4.6–4.8 cycles/qw PACKED, 4.7 REGLIST (9.5 per qw-pair of regs) | the GIF DMA from memory is the limit |
| Fill, large triangles (512 px) | flat / Gouraud 0.164, textured point 0.314, textured bilinear 0.42 cycles per pixel | 64×64 CT32 texture, modulate |
| Size where fill passes the setup floor | ~50 px flat/Gouraud, ~25 px textured point, ~20 px bilinear | |
| PATH1 strip vertex, Gouraud: 2 regs = 4 cycles to send, 8 to set up | GS-bound at 8 | |
| PATH1 strip vertex, textured: 3 regs = 6 cycles to send, 8 to set up | GS-bound at 8 (12.4 at 32 px, 45 at 128 px) | |
| Lists over PATH3 | 14 / 28 / 42 cycles per triangle (flat / Gouraud / textured PACKED): transfer-bound | 3 vertices per triangle |
| **The GIF tag's PRIM field is ignored in REGLIST mode** | the previous PRIM stays (a SPRITE after a clear drew sprites); write PRIM by A+D first | PS2 and PCSX2 |

## The scissor, and triangles the size of the screen (PS2, 2026-11-16, `probe/p41_scissor.c`)

640×448, 32-bit colour, Z24 test GEQUAL with Z writes; 32 pairs of triangles that cover the
screen, each nearer than the one before. EE cycles from the DMA's start to FINISH.

| Fact | Value | Conditions |
|---|---|---|
| **A pixel of a triangle the size of the screen** | flat 0.32, textured bilinear 0.33 cycles | 64×64 CT32 texture, magnified: the texture adds 5 % |
| **Pixels the scissor leaves out cost nothing** | a third of the lines: 33-35 % of the whole screen's time; a ninth: 10-11 %; a third of the columns: 35-38 % | the cycles a pixel inside the scissor stay 0.32-0.38 |
| The scissor on one line / one column | 23 k / 28 k cycles for the 64 triangles (flat) | about 400 cycles a triangle that is set up and cut down to a line |
| Triangles that reach 512 / 1536 pixels past the screen on every side (the guard band) | 102 % / 102-105 % of the time of triangles that end at the screen | the scissor on the screen |

Consequence: a pass that draws a strip of the screen (`<mx/hires.h>`) pays for the strip's
pixels only, however large the triangles; a pass over a whole 1920×540 field at these rates is
about 0.33 M cycles (1.1 ms). The 0.164 of the table above is for triangles of 512 pixels.

## Display (PLAN_PROCGEN P4, PS2, 2026-10-23)

| Fact | Value | Conditions | Source | Date |
|---|---|---|---|---|
| SMODE2.FFMD = 1 (FRAME: every line in each field) with a 224-line buffer | both fields show the same image, half a line apart: the picture bobs at 60 Hz (seen as flicker of every edge on a TV) | interlaced NTSC | user on the TV, `apps/procgen/procgen.c` | 2026-10-23 |
| 640×448 at 60 fields/s: FFMD = 0 (FIELD: every other line per field) from a 448-line buffer, DISPLAY.DH = 447 | `mx_gs_init(640, 448)`; each frame is drawn in full; two buffers + Z24 take 3.4 of the 4 MiB | | `apps/procgen/procgen.c` | 2026-10-23 |
| No vsync, two buffers: the display switched at the vblank only | the next frame was already drawn into the buffer on screen (the whole screen flickers); now a frame is shown at its FINISH (it tears), before the GS starts on the next | `mx_frame_vsync(0)` | user on the TV | 2026-10-23 |
| The first frame of a run is submitted at any point of the field | its first vblank is not a missed one: `mx_gs.missed` counts from the vblank after the run's first frame is shown | | `apps/procgen/procgen.c` | 2026-10-23 |
| `mx_gs.slack`: EE cycles from a frame's FINISH to the vblank that shows it | procgen keeps 8–20 % of a field (its view distance follows it) | vsync on | `apps/procgen/procgen.c` | 2026-10-23 |

## Render targets, both contexts, display states (PS2, 2026-10-27, `tests/ps2/rt.c`)

| Fact | Value | Conditions | Source | Date |
|---|---|---|---|---|
| Context 2 draws into a second target while context 1 keeps the frame buffer; switching per primitive by PRIM.CTXT alone (no FRAME rewrite, no FLUSH) | correct pixels in both | 128×128 CT32 target, direct sprites (PATH2) | `tests/ps2/rt.c` | 2026-10-27 |
| A target is read as a texture right after it is drawn, with only a TEXFLUSH (after a VIF FLUSH) between | correct, CT32 and CT16S targets (16-bit expanded as `v << 3`) | TEX0 from `mx_rt_tex0`, decal, nearest | `tests/ps2/rt.c` | 2026-10-27 |
| Moving context 1 to the target and back (`mx_frame_target`: VIF FLUSH + FRAME/ZBUF/XYOFFSET/SCISSOR) inside a frame | correct, in ring and chain mode | | `tests/ps2/rt.c` | 2026-10-27 |
| Three display states (`mx_gs_displays(d, 3)`): frame k in buffer k % 3, waits for frame k − 2 to be shown | the three buffers hold the last three frames; 0 vblanks missed | 640×224 CT32 | `tests/ps2/rt.c` | 2026-10-27 |
| `mx_gs_init` writing DISPFB1/DISPLAY1 = 0 (circuit 1 off) and, after SetGsCrt, all display registers = 0 before the real display | **the PS2 hung or dropped ps2link before the first printf** (twice; PCSX2 fine; once a run passed). Fixed by never writing an off circuit's registers and writing PMODE, DISPFB2, DISPLAY2, BGCOLOR before the GS interrupts are on, as the old init did; which of the two mattered is not isolated | NTSC 640×224 | `tests/ps2/gs.c`, batch | 2026-10-27 |
| After `mx_video_set` (GS reset) PRMODECONT, COLCLAMP, TEST, TEXA must be written again before drawing | | | `tests/ps2/rt.c`, `examples/display` | 2026-10-27 |

## Textures and MIPMAP (`ee/src/gs/tex.c`, `<mx/tex.h>`)

A texture of `levels` levels (`struct mx_tex`): level 0 in TEX0, levels 1-3 in MIPTBP1, 4-6 in
MIPTBP2, each with its own base and width; TEX1.MXL the last level. `mx_tex_init` places them
largest first:

- A level wider or higher than a page takes whole pages, from a page.
- A smaller one takes the blocks of the page's block order (GS manual 8.3) it covers, up to the
  last; its base is aligned to that count rounded up to a power of two (the GS manual's example,
  3.4.11: 512 × 512 CT16 levels at 7200, 9248, 9760, 9888, 9920, 9928, 9930, which
  `mx_tex_init` gives exactly, `tests/host/test_tex.c`).
- `MX_TEX_PAGES`: every level from a page, so that it can be drawn into (`mx_tex_rt`,
  `mx_tex_e_mipgen`).
- Block orders (block row r, column c): CT32/CT24/T8 `0 1 4 5 16 17 20 21 / 2 3 6 7 18 19 22 23 /
  8 9 12 13 24 25 28 29 / 10 11 14 15 26 27 30 31`; CT16 and T4 `0 2 8 10 / 1 3 9 11 / 4 6 12 14
  / 5 7 13 15 / 16 18 24 26 / ...`; CT16S `0 2 16 18 / 1 3 17 19 / 8 10 24 26 / 9 11 25 27 / 4 6
  20 22 / ...`. Blocks are 8 × 8 (CT32), 16 × 8 (CT16), 16 × 16 (T8), 32 × 16 (T4).
- The smallest level is 8 × 8 by default: bilinear filters are wrong at 4 texels or less (GS
  manual 3.4.12), and T8/T4 IMAGE transfers are 8 texels wide at least.

The level: LOD = (log2(1/Q) << L) + K (LCM 0, per pixel from the interpolated Q: STQ only) or
K (LCM 1). With Q = 1/w (the VU programs' `rcp(p.w)`) LOD = log2(w) + K, so K = log2(texels a
model unit / pixels a model unit at w = 1) puts level 0 where a texel is a pixel
(`mx_tex_lod_k`; `gltf2mxm.py` writes the texel density of each material, `apps/model` adds
the projection's). The GS knows the distance, not the slope of the surface: a surface at a
slant gets the level of one facing the view at that distance (L > 0 makes the level rise
faster). `mx_tex_e_mipgen` makes levels 1 .. n − 1 with the GS: a bilinear sprite half the size
of the level above, UV + 1 texel (pixel x samples u = 2x + 1, between texels 2x and 2x + 1).

| Fact | Value | Conditions | Source | Date |
|---|---|---|---|---|
| Each level of a packed 64 × 64 texture of 4 levels read with LOD = K = n (LCM 1, nearest, nearest level) | level n's colour, n = 0..3, CT32, CT16, T8 and T4 (with a CLUT): the layout, MIPTBP and the block orders | sprites with UV | `tests/ps2/mip.c` | PCSX2 2026-10-28 (PS2 not yet) |
| LCM 0, K 0, STQ sprites with Q = 1, 1/4, 1/8 | levels 0, 2, 3 | | `tests/ps2/mip.c` | PCSX2 2026-10-28 (PS2 not yet) |
| `mx_tex_e_mipgen` on a 16 × 16 CT32 texture of single-texel checks of two colours | every texel of level 1 the mean of the two (±1) | context 2 | `tests/ps2/mip.c` | PCSX2 2026-10-28 (PS2 not yet) |

## Video modes (`ee/src/gs/video.c`)

DISPLAY units: DX/DW in VCK, DY/DH in raster lines (frame lines when interlaced). A buffer line
takes 2 DISPLAY lines in interlaced FRAME mode, else 1; `mx_display_regs` fits the largest
MAGH/MAGV and centres the rectangle (by whole frames when interlaced).

"Runs": the CRTC gives vblanks and `examples/display` draws in the mode (PS2, BIOS 2.00 PAL slim,
2026-10-27). "Screen": the picture's position was checked on a screen.

| Mode | SetGsCrt | VCK × lines | DX, DY | Runs | Screen |
|---|---|---|---|---|---|
| NTSC 480i / 240p | 0x02 | 2560 × 448 / 224 | 0x27C, 50 / 25 | yes | 480i yes (sceGsSetDefDispEnv's); 240p no |
| PAL 576i / 288p | 0x03 | 2560 × 512 / 256 | 0x290, 72 / 36 | yes | no |
| 480p | 0x50 | 1440 × 480 | 232, 35 | yes | no (gsKit's) |
| 576p | 0x53 | 1440 × 576 | 255, 44 | not by ROM 2.00's SetGsCrt (it returns, no vblank ever comes); ROM 2.20's has it, and mx-kernel writes it itself (`mx_crtc_576p`) | |
| 720p | 0x52 | 1280 × 720 | 306, 24 | yes | no (gsKit's) |
| 1080i | 0x51 | 1920 × 1080 | 236, 38 | yes (FRAME mode) | no (gsKit's) |
| VESA 640/800/1024/1280 | 0x1A, 0x2B, 0x3D, 0x4A | 1280×480, 1600×600, 1024×768, 1280×1024 | gsKit's | yes | no |

A mode without vblanks hung every frame pipeline (each frame waits for the previous one to be
shown at a vblank): `mx_video_set` now waits up to 100 ms for two vblanks and returns -1.

`examples/display` shows every mode with a border at the picture's edge and lets the offsets be
moved with the pad (the values are on screen); offsets confirmed there go into this table.

Consequences: the GS draws at most one Gouraud/textured triangle per 8 EE cycles (≈ 615 k
per 60 Hz frame, 37 M/s). Strips cost one vertex per triangle, so PATH1 sending (2 cycles
per register) stays under the GS floor up to 4 registers per vertex: PACKED is enough, REGLIST
gains nothing on PATH1. Lists send 3 vertices per triangle and become transfer-bound (12–18
cycles per triangle on PATH1).

## The GS at its manual rates: gsmax (PS2, 2026-10-25)

`examples/gsmax/gsmax.c`: every row of GS User's Manual 1.3 "Maximum Performance", PATH1 (a
packet in VU1 memory kicked 9 times by `probe/kickn.vsm`, (9 kicks − 1 kick) / 8), REGLIST,
primitives of 1–2 pixels, Z test GEQUAL with writes. GS cycles = EE cycles / 2. Floor = the
larger of the manual's setup cycles and the registers sent (one per GS cycle).

| Case | Regs/prim | Manual | Measured (GS cycles) | M prims/s | Of floor |
|---|---|---|---|---|---|
| tri flat | 1 | 2 | 2.25 | 65.4 | 88 % |
| tri flat fog | 1 | 2 | 2.34 | 62.9 | 85 % |
| tri Gouraud / tex flat / tex Gouraud | 2 / 2 / 3 | 4 | 4.00 | 36.9 | 100 % |
| tri Gouraud fog / tex fog / tex Gouraud fog | 2 / 2 / 3 | 5 | 5.00 | 29.5 | 99 % |
| tri flat AA1 | 1 | 6 | 6.43 | 22.9 | 93 % |
| tri Gouraud AA1 / tex AA1 | 2 | 8 | 8.00 | 18.4 | 100 % |
| tri Gouraud fog AA1 / tex fog AA1 | 2 | 9 | 9.00 | 16.4 | 100 % |
| line tex / tex Gouraud | 2 / 3 | 4 | 4.00 | 36.9 | 100 % |
| line tex fog | 2 | 5 | 4.99 | 29.5 | 100 % |
| line flat AA1 | 1 | 6 | 6.17 | 23.9 | 97 % |
| line tex AA1 | 2 | 7 | **6.00** | 24.6 | faster than the manual |
| sprite flat (2 × XYZ2) | 2 | 3 | 3.00 | 49.2 | 100 % |
| sprite tex (2 × UV + XYZ2) | 4 | 3 | **6.00** | 24.6 | 66 % of the 4-register floor |
| point flat (XYZ2) | 1 | 1 | 1.00 | 146.2 | 99 % |
| point Gouraud / tex | 2 | 1 | 2.00 | 73.4 | transfer-bound |

| Fill (Z + alpha blending on unless noted) | Measured px per GS cycle | Gpixel/s | Of 16 / 8 |
|---|---|---|---|
| untextured, one 640 × 224 sprite | 6.79 | 1.00 | 42 % |
| untextured, sprites of one page (64 × 32) | 13.59 | 2.00 | 84 % |
| untextured, columns 32 px wide | **15.29** | **2.25** | 95 % |
| untextured, pages, no Z / alpha | 13.55 | 1.99 | 84 % |
| textured (64 × 64 CT32, point), one sprite | 6.51 | 0.96 | 81 % |
| textured, pages / columns 32 / pages no Z, alpha | 7.59 / **7.63** / 7.60 | 1.12 | 95 % |

Consequences: the setup rates of the manual hold on PATH1 when every primitive sends no more
registers than it has setup cycles (points: XYZ2 only; Gouraud/textured triangles: up to 4).
Flat triangles fall short of 2 cycles (2.25). Textured sprites cost 6 GS cycles, not 3: draw
large textured areas as columns, not as many small sprites. For fill, draw in 32-pixel-wide
columns (graphtip: scan along the long side of a page): 95 % of the manual's pixel rate, one
big sprite reaches 42 %. Z and alpha cost nothing at these rates.
| Small textures of different formats (CT32, CT16, T8, T4, CLUTs) share a page at block offsets that are a multiple of the power of two holding their blocks, without overlap; drawn from those TBPs they read right | 289 cache entries read back intact, 4 formats drawn | `<mx/vcache.h>`, 12 pages under eviction | `tests/ps2/vcache.c` (PS2) | 2026-11-02 |
| T4 64×32 at block offset o of a page writes blocks o .. o+3 only | | upload, page read back as CT32 | `tests/ps2/vcache.c` (PCSX2 probe) | 2026-11-02 |
| The top byte of a CT24 and of a Z24 buffer holds T8H, or T4HL + T4HH, textures: a clear sprite, alpha blending, Z writes up to FFFFFF leave it; the textures sample right, CT24 colour survives a T8H upload | | 64×32 pages, upload, draw, read back as T8H/CT24/Z24 | `tests/ps2/hbyte.c` (PCSX2; PS2 to do) | 2026-11-03 |
| GS memory does not read back as 4-bit texels (local → host): T4 comes back wrong (1021 of 1024 bytes), T4HL/T4HH never send FINISH; T8/T8H read back right. `mx_gs_download` refuses the 4-bit formats; check T4 by drawing it with an identity CLUT | | 64×32 at TBP + 0; GS manual 4.3 | `probe/p24_t4down.c` (PS2) | 2026-11-02 |
| In one GIF stream, an IMAGE upload that overwrites a texture a sprite before it drew from does not change that sprite | | CT32 64×32, TEXFLUSH after the upload | `tests/ps2/vcache.c` (PS2) | 2026-11-02 |
| `mx_vcache_tex`, 12 pages, 48 keys, 640 lookups (≈ 70 % misses) | hit ≈ 1 750 cycles; miss: COST 45 393 avg / 148 457 max (187 hits), AUTO 28 162 / 108 443 (179 hits, 40 frames went to ring order), RING 12 906 / 40 057 (154 hits) | STREAM | `tests/ps2/vcache.c` (PS2) | 2026-11-02 |
| the same, after the next-use policy (AUTO is COST), small pieces placed together, one-pass window search | hit ≈ 870 cycles; miss: COST/AUTO 26 963 avg / 73 228 max (150 hits), RING 12 464 / 57 532 (172 hits) | STREAM | `tests/ps2/vcache.c` (PCSX2; PS2 to do) | 2026-11-03 |
| 20 one-page textures each frame through 16 pages, hits in a frame | COST 15, AUTO 12, RING 0 | STREAM, host model | `tests/host/test_vcache.c` | 2026-11-02 |

## Colour conversion on the GS (PS2 SCPH-90006, 2026-12-05, `probe/p42_gscsc.c`)

RAW8 macroblocks (the IPU's CSC input) to RGB with T8 textures, CLUTs and add/subtract blending
(design: `video-pipeline.md`, "The show block on the GS").

| Fact | Value | Conditions |
|---|---|---|
| Against the IPU's CSC (RGB32) | largest difference 1, mean 0.18 (CLUT terms rounded one by one) | Y 16–235, Cb/Cr 16–240; random and gradients |
| … Y below 16 or above 235 | up to 24 off (the Y CLUT clamps 1.164 (Y − 16) to 0–255; the IPU adds the chroma first) | 0–255 random |
| Dithered CT16 copy against the IPU's RGB16 with dither | largest 1 (5 bits), mean 0.09 | legal range |
| 1920 × 1088 (8160 macroblocks), strips of 4 | **27.6 ms**: upload 12.0, passes 14.6, CT16 copy 2.6 (upload + passes 24.9) | 2 GS pages (all a 1920 × 1088 CT16 picture leaves) |
| Strips of 8 | 28.7 ms (passes 13.5, copy 4.3) | 4 pages |
| Upload of T8 pieces (16 × 16 and two 8 × 8 a macroblock, 3.1 MB) | 260 MB/s (12 ms): the transfer set-up of 24 480 small IMAGE packets; whole pictures go at 620 MB/s | PATH3 |
| **DTHE dithers CT32 too** | DIMX is added to each colour in every pass (8 bits, nothing dropped): CT32 passes need DTHE 0 | |
| **A context 2 sprite after context 1 drawing lost pixels at its start** | the copy (only primitive in context 2, FRAME_2 the CT16 buffer) left some pixels in rows 0–1 of a strip as they were, in about half the strips; TEXFLUSH, TEX0_2 again or other work in between did not help. The same copy in context 1 (FRAME_1 and SCISSOR_1 written for it) is right everywhere | the passes in context 1 just before |
| **A sprite with a texel a pixel, 48 wide, stepped one texel short** | the copy of a strip of 3 macroblocks (XY and UV both 48 wide, FST, point sampled) put texel 0 into the first two pixels and the rest one to the right; widths 64 were right. PCSX2 draws it right. `<mx/mbshow.h>` draws the whole 64 wide strip and lets the scissor cut it | tests/ps2/mbshow.c, SCPH-90006 |
| **T8 blocks lie in a page as CT32's** | a 32 × 48 T8 picture in a 128 wide T8 buffer takes blocks 0–3 and 8–9 (blocks are 16 × 16, GS manual 8.3.3): a CLUT at block 8 is overwritten by it | |
