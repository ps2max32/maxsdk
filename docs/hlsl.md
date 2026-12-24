# HLSL for the VUs

VU programs are written in HLSL and compiled by the toolchain's clang, opt and llc (llvm
`lib/Target/VU/VUEntryABI.md`). Each `[shader("vertex")]` or `[shader("compute")]` function of a
`.hlsl` file in `examples/*/`, `tests/ps2/` or a program's `HLSL_DIRS` is a micro program;
`mk/maxsdk.mk` makes `<name>.o` (the code, symbols `<name>_vu` and `<name>_vu_end`, section
`.vutext`) and `<name>.h` (the data memory layout, `VU_<NAME>_...`). Programs for VU0 are listed in
`HLSL_VU0`.

A vertex shader is a function of a compute program that `tools/vushell.py` writes around it ("The
program around a vertex shader", below). A program is then compiled with:

```
clang -cc1 -triple spirv-unknown-vulkan1.3-library -x hlsl -emit-llvm -O2 -finclude-default-header x.hlsl
opt -mtriple=vu -O2 -vu-cpu=vu0|vu1     (VUHLSLAdapter, VUEntryLowering)
llc -mtriple=vu -mcpu=vu0|vu1 -O3 -filetype=obj
llvm-objcopy --dump-section .vu.header=x.h
```

## Vertex programs (VU1)

```hlsl
#include "vu.hlsli"

cbuffer Uniforms {          // VU_LVL2_MVP ...: quadwords of the uniforms, from 0
    float4x4 mvp;           // column_major: one quadword per column
    float4 light;
};

struct In {
    float3 pos : POSITION;              // V3-32: the 32-bit format of the type
    uint4 col : COLOR_V4_8U;            // UNPACK V4-8, zero-extended
    int2 uv : TEXCOORD_V2_16;           // V2-16
};

struct Out {                            // GIF registers, in this order
    float4 st : GIF_ST;
    int4 rgbaq : GIF_RGBAQ;
    int4 xyz2 : GIF_XYZ2;
};

[shader("vertex")]
Out lvl2(In v) { ... }
```

| Need | HLSL |
|---|---|
| UNPACK format of an input | a semantic suffix: `_S_32 _V2_16 _V3_8 _V4_8U _V4_5 ...` (`U`: zero-extended); none: `float`/`float2..4` → S/V2/V3/V4-32 |
| Fields of 1.0 in an input | a float vector with more fields than its 32-bit format: the VIF fills the others with 1.0 (STMASK, COL; the header's `INPUTS`): `float3 st : TEXCOORD_V2_32` is (s, t, 1), and `float4(v.st * q, 0)` for GIF_ST is one MULq. The masked UNPACK costs the VIF time: worth it when VU1 is the limit (vumax S5, S6), not when the VIF is (S3) |
| Field values in an integer input | `_F<n>` after the format: an integer vector with more fields than its format gets n in the others, from ROW (STMASK 01; the header's `ROW`, which `mx_shader_e_context` sends with STROW). `int3 uv : TEXCOORD_V2_16_F4096` is (s, t, 4096), and `float4(vu::itof12(v.uv) * q, 0)` for GIF_ST is ITOF12 and MULq, without the ADDQ of q (mscei 21 → 20 cycles a vertex indexed, msceic 22 → 21, mskin 88 → 86). A field has one value for all inputs of a program |
| Fields the GIF does not read | w of GIF_ST, z and w of GIF_UV, x, y and z of GIF_FOG (PACKED mode, float outputs): undefined, nothing computes them |
| GIF register of an output | the semantic `GIF_RGBAQ GIF_ST GIF_UV GIF_XYZ2 GIF_XYZF2 GIF_FOG GIF_XYZ3 GIF_XYZF3`; two outputs to one register: `GIF_XYZF2_A`, `GIF_XYZF2_B` |
| Skip a vertex (ADC) | bit 15 of XYZ2/XYZF2.w: add 2048 before `vu::ftoi4` (`apps/procgen/lvl3.hlsl`), or `o.xyz2.w = vu::adc(c)` for a 0/1 `c` |
| Clipping | `vu::clip(v, w)` judges `v` against ±\|w\| (CLIPw) and keeps the last four judgements; `vu::clipped(mask)` is 1 when a flag of `mask` is set (FCAND): `0x3FFFF` the triangle of a strip that ends at this vertex (`examples/vumax/vh_scei.hlsl`); `vu::clipped_all(mask)` is 1 when all flags of `mask` are set (FCOR): the triangle is outside a plane (`0x1041` for +x); `vu::clip_flags()` is the last two judgements (FCGET). Once per vertex: the flags go from vertex to vertex |
| Colours for GIF_RGBAQ | `vu::rgba8(c)`: rounded by the magic number 1.5 · 2^23 (one FMAC add, which joins an add of a uniform before it and a clamp by a constant; \|c\| < 2^22, the GIF reads the low 8 bits); `int4(c)` truncates, by an FTOI0 of its own |
| State from vertex to vertex (strips) | a `static` variable that the program writes; each batch starts with its initializer |
| Fixed point | `vu::ftoi4/12/15`, `vu::itof4/12/15` (FTOI/ITOF); `int4(f)`, `float4(i)` are FTOI0/ITOF0 |
| The vertex index in the batch | `uint id : SV_VertexID` |

The layout is the one `mx_frame_shader_draw` uses: `MX_VU_SHADER(NAME, name_vu, name_vu_end)`.
A draw writes its **context** once: the GIF tag (PRIM, REGS; NLOOP 0) and the uniforms, into one of
two contexts above the buffers, by turns, and names it with ITOP. Its first batch starts the program
with MSCAL: the init takes the uniforms into registers, as ps2gl's `--enter ... --cont` code does.
The other batches start with MSCNT and keep those registers. Each batch sends only its counts and
its inputs; the program copies the context's GIF tag in front of its outputs with NLOOP = the
vertex count. `VU_OPT_FLAGS=-vu-contexts=1` (make) keeps one context, which
a FLUSHE protects: more room for the buffers, but each draw waits for the one before.

### Standard outputs

A vertex shader as for a GPU, with `SV_Position` instead of GIF registers:

```hlsl
cbuffer Uniforms { float4x4 mvp; };
struct In  { float3 pos : POSITION;    float4 col : COLOR0; float2 uv : TEXCOORD0; };
struct Out { float4 pos : SV_Position; float4 col : COLOR0; float2 uv : TEXCOORD0; };

[shader("vertex")]
Out stdvs(In v) {
    Out o;
    o.pos = mul(mvp, float4(v.pos, 1));
    o.col = v.col;
    o.uv = v.uv;
    return o;
}
```

The program around the shader does what a GPU does after it: the division by w, the viewport and the GIF
formats (`tests/ps2/stdvs.hlsl`, 12 cycles a vertex).

| Output | |
|---|---|
| `SV_Position` | a `float4` in clip space, as in Direct3D: x and y from -w to w (y up), z from 0 to w. It becomes XYZ2, the last register |
| `COLOR0` | `float3` (alpha 1.0) or `float4`, clamped and truncated to 8 bits (n / 255 gives n), becomes RGBAQ. 1.0 is 128 with a `TEXCOORD0` (the GS's MODULATE: the texture as it is) and 255 without; alpha 1.0 is always 128. Without a `COLOR0`: white with a texture, no RGBAQ without one |
| `TEXCOORD0` | `float2`: becomes ST with Q, perspective correct |
| Others | an error: the GS has one colour and one texture. `GIF_` registers do not go with `SV_Position` |
| The viewport | two uniforms after the program's own, `VU_<NAME>_VIEWPORT_SCALE` and `_VIEWPORT_MOVE`: `mx_shader_viewport(&uni[VU_STDVS_VIEWPORT_SCALE], 0, 0, 640, 224, z_near, z_far)`. When the position is a matrix times a vector (or any sum of uniform vectors times scalars), the program puts the viewport into the matrix once per draw; otherwise it costs two FMAC operations a vertex |
| Clipping | none by itself: draw only what is in front of the near plane and inside the guard band (GS coordinates 0 to 4096). What crosses them needs the variant that clips (below) |
| Z | `z_far` a little above 0, for example 64: a Z that rounds to below 0 is the nearest one for the GS |
| Inputs | as above: the type's 32-bit format, or a format suffix |

#### The variant that clips

A program in the Makefile's `HLSL_CLIP` list gets a second entry in the same code, from the same
shader. The shader's source does not change (`tests/ps2/stdclip.hlsl` has nothing of the VU).

```c
const struct mx_shader s = MX_VU_CLIP_SHADER(STDCLIP, stdclip_vu, stdclip_vu_end);
const struct mx_shader clips = mx_shader_clip(&s);
mx_frame_shader_setup(&s);                                 // loads both
mx_frame_shader_draw(crosses ? &clips : &s, prim, uni, streams, n);
```

| | |
|---|---|
| Which one | the EE, for each draw, from a bounding box: outside, no draw; inside, `s`; across the near or far plane or the edge of the guard band, `clips` |
| Switching | another start address: the code and the memory layout are the same, so no upload and no FLUSH |
| Cost | `stdclip`: 12 cycles a vertex, 15 with the test; a triangle that is cut costs much more. 806 instructions together, 168 without. The clipper's memory takes 45 quadwords and a context one more: 78 vertices a batch, not 82 |
| How | the loop judges each vertex (CLIPw) and leaves out triangles with a vertex outside (ADC); after the batch `vu::clip_batch` (`vu_batch.hlsli`) cuts those, from what the program wrote, and sends the rest as triangles |
| Order | cut triangles are drawn after the others of their batch: use a Z test |
| Colours | the GS interpolates them linearly on the screen, so a cut triangle's shading differs a little from the whole one's |
| Primitives | triangle strips and lists; not indexed programs |

## Indexed vertex programs (VU1)

The same vertex shader in another program (the Makefile's `HLSL_IX` list makes `<name>_ix` from
`<name>.hlsl`, `IX_N` vertices, the header's macros `VU_IX_<NAME>_...`), draws
batches of N vertices and up to `MAX_I` indices: the code runs once for each vertex and writes
its outputs into a table; then the program copies them into the GIF packet by the index list (8
VU1 cycles an index for 3 outputs). A vertex that the triangles share is transformed once.

| | Indexed |
|---|---|
| Layout (below) | each buffer: counts, inputs, indices; shared: one GIF packet (a batch waits with an XGKICK of an empty tag until the GIF has read the one before), the contexts (as strips), the table |
| EE side (`<mx/frame.h>`) | `MX_VU_ISHADER(IX_NAME, ...)`, `mx_frame_shader_idraw(s, prim, uni, streams, batches, n)`, a `struct mx_ibatch` per batch: the first vertex (a multiple of `align`), the vertex and index counts, the indices |
| Indices | bytes, UNPACK V4-8U, each the vertex times `OUT_QW`; sent in whole quadwords of 16; (N − 1) × `OUT_QW` ≤ 255 |
| Strips | restart by repeating vertices (degenerate triangles); the gather does not look at the primitive |
| `SV_VertexID` | the vertex's number in the batch |
| Not possible | a `static` carried from vertex to vertex (the vertices are not drawn in the order they are transformed) |
| Switching programs | `mx_frame_shader_setup` waits (FLUSH) until the packets of the last program are read: the layouts overlap |

Batches of N = 32: `lvl2` 176 indices, `mtex` 192, `mskin` (103 uniform quadwords) 96. The model
demo (`apps/model/model.c`, `libs/libmxm/tools/gltf2mxm.py`) makes its clusters for the smallest of its
programs (`mtex`, `mscei`: 192).

## Compute programs (VU0 or VU1)

```hlsl
cbuffer Params { float4 c; };          // VU_DUST_C, from quadword 1
RWStructuredBuffer<float4> x;          // the items, from VU_DUST_SIZE

[shader("compute")]
[numthreads(1, 1, 1)]
void dust(uint i : SV_DispatchThreadID) { x[i] = ...; }   // once per item
```

With `SV_DispatchThreadID` the code runs once per item of the batch. Without it, it runs once per
batch and loops itself: `x.GetDimensions(n, stride)` gives the item count (`apps/procgen/fbm.hlsl`,
`tests/ps2/nest.hlsl`). One structured buffer; an item is a whole number of quadwords. The layout
is the one `mx_vuq_batch` uses: `MX_VU_KERNEL(NAME, vu, name_vu, name_vu_end)`.

### Over VU memory

A program that makes its own buffers or GIF packets (a tessellator, a clipper) has VU data memory
itself instead of items:

```hlsl
#include "vu.hlsli"
cbuffer Frame { float4x4 mvp; float4 tag; };   // VU_PATCH_MVP ..., from quadword 0
VU_MEMORY(mem);                                // mem[i] is quadword i, a float4

[shader("compute")]
[numthreads(1, 1, 1)]
void patch() {
    uint top = vu::xtop();                     // the buffer that the VIF filled
    uint n = asuint(mem[top].x) & 0x3FF;       // read by ILW
    uint pkt = top + 200;
    mem[pkt] = tag;
    for (uint i = 0; i != n; ++i) {
        int4 o = vu::ftoi4(mul(mvp, mem[top + 1 + i]));
        o.w = 0;
        mem[pkt + 1 + i] = asfloat(o);
    }
    vu::xgkick(pkt);
}
```

| Function | |
|---|---|
| `vu::xtop()`, `vu::xitop()` | TOP (VU1) and ITOP, quadwords |
| `vu::xgkick(at)` | starts the GIF packet at `at` (VU1), after the one before it; its memory stays as it is until it is sent |
| `vu::yield()` | ends this run; MSCNT goes on after it, with the variables kept |
| `vu::uniforms_at(at)` | the cbuffers are from quadword `at` on, not from 0; once, at the start, with `at` from `vu::xitop()` and constants (a context per draw) |
| `vu::viewport(p, scale, move)` | `p * scale + p.w * move`; for `p = mul(matrix, v)` it goes to the matrix, once per draw |
| `VU_MEMORY_VIEW(name, k)` | another name for the memory, k = 1, 2, ...: two views never touch the same quadword, so a loop that reads one and writes the other is pipelined |
| `vu::small(v)` | a `uint4` of fields that UNPACK made of 8 or 16 bits: converted to float with one ITOF0 |
| `vu::any_w(v)` | `v`, of which nothing reads w (GIF_ST): what computes it is left out |

A file may have several of these programs. They share the uniforms' layout, are uploaded as one, and
start at `VU_<NAME>_ENTRY` (0, 2, 4, ...). A vertex shader in the same file is a function that they can
call.

Memory is the program's: the header gives the place of the uniforms, `ENTRY` and `DATA_AT`, the first
quadword after them. The uniforms are read once, at the start (MSCAL), not after a `yield`, and are not
written through `mem`. There is no item count, so no `SV_DispatchThreadID` and no `GetDimensions`.

Such a program is a mesh shader: it reads a patch or a meshlet from the buffer that the VIF filled,
keeps what it computes per row or per patch in memory of its own, and writes and kicks its own strips
(`examples/tess/tessh.hlsl`, a bicubic Bezier patch). A loop over points is software pipelined
when the compiler sees that its loads and stores do not overlap: addresses that are constants,
or a constant plus a multiple of the loop's counter and of values with a known range (the packet
`128 + 72 * ((last + 1 + j) & 3)`) are compared; an address that swaps between two variables is
not. Values that a loop over points reads again and again belong in memory, not in registers: the
31 VF registers also hold the overlapping iterations. The VI registers are few too: a loop that
writes to two places at a distance that is not a constant needs a register for each, and may then
not be pipelined; give each distance its own copy of the loop (a function called with constant
offsets, as `points` in `tessh.hlsl`), so that one register addresses both. GIF packets are written
in place, as the points are computed, not copied: a strip packet is one GIF tag and the vertices,
and a point of a row belongs to two strips (`tessh.hlsl` keeps four packets in turn: the one being
sent, this row's and the next row's).

### The program around a vertex shader

A vertex program, also an indexed one, is built in two steps. `tools/vushell.py` writes
`$(OUT)/hlsl/<name>.gen.hlsl`, a program over VU memory with the batch loop, the viewport, the GIF packet
and, for `HLSL_CLIP`, the clipper (`ee/include/vu_batch.hlsli`), which calls the shader; that is
compiled. An indexed program is `<name>_ix.gen.hlsl`: its loop writes the shaded vertices to a table, and
a second one copies those of each index into the packet. For a large program of your own, copy the
generated file and go on from there.

The generated file starts with the places in memory. The header has the same ones as macros
(`VU_<NAME>_BUF_QW`, `IN_AT`, `OUT_AT`, `CTX_AT`, `MAX_N`, ...), which `MX_VU_SHADER` reads. A vertex
program is double buffered (VIF1 BASE 0, OFFSET `BUF_QW`), at XTOP:

```
0                counts (from the EE): x the vertex count
IN_AT ...        inputs, ITEM_QW quadwords per vertex
OUT_AT           GIF tag (the context's, with NLOOP = the vertex count)
OUT_AT + 1 ...   outputs, OUT_QW quadwords per vertex
```

Above both buffers, from `CTX_AT`, are `NCTX` contexts of `CTX_QW` quadwords: the GIF tag (NLOOP 0), the
uniforms (`UNI_QW`) and, with a variant that clips, the GIF tag of one triangle (`CLIP_TAG`). Then come
the clipper's memory, the constant tables (`CONST_AT`) and the spills. `MAX_N` vertices fit a buffer;
batches start at multiples of `ALIGN` vertices, because an UNPACK ends on a quadword of every input
stream.

The two contexts take turns, one per draw that has batches: VIF1 gets to the context of draw d + 2 after
the MSCAL of draw d + 1, which waits until the batches of draw d have ended, so no context is written while
a batch reads it. Each batch is one MSCAL or MSCNT, so the batches take the two buffers by turns too.

An indexed program has in each buffer:

```
0                counts (from the EE): x vertices, z index quadwords, w indices (NLOOP)
IN_AT ...        inputs, ITEM_QW quadwords per vertex
IDX_AT ...       indices: UNPACK V4-8U, four to a quadword, each the vertex times OUT_QW
```

and above both, shared by the batches:

```
OUT_AT           GIF tag, then OUT_QW quadwords per index (MAX_I of them)
EMPTY_AT         an empty GIF tag (NLOOP 0, EOP), written by the program
CTX_AT ...       the contexts
TAB_AT ...       the table: OUT_QW quadwords per vertex
                 (then the constant tables and the spills)
```

After the vertex loop the program sends the empty tag: XGKICK waits until the GIF has read the packet of
the batch before, so the one packet can be written again. The GIF reads a packet while the next batch's
vertex loop runs. The index list may end with up to 3 more indices than NLOOP: their outputs land after
the packet.

## What to know

| Topic | Rule |
|---|---|
| Integers | `int`/`uint` are 16 bits (VI registers); a 32-bit value in memory is its low half, a stored one is sign-extended |
| Floats | the VU's: no NaN, infinity or denormals; `a > b` is `(a - b) * 2^127` clamped to 0..1, so values closer than 2^-126 compare equal |
| Float branches | `if (a < b)` is one subtraction and a test of its flags (FSAND) 4 cycles later, so a branch takes about 7 words; a loop with a branch in it is not pipelined. A select (`?:`) is a few FMAC operations and keeps the loop pipelined |
| Integers in a `float4` | `asfloat(int4)` keeps all 32 bits through a swizzle, a field assignment, `?:` and a store in the same block. A `float4` read from memory, or that comes out of an `if`, is taken for floats: a swizzle or `?:` of it makes small integers 0 (the VU has no denormals). Copy it whole; a field stored as it is (`mem[a].x = v.y`) is moved exactly (MR32). A select of integers that do not come from a conversion (`vu::ftoi4`) is a branch |
| Math | `sin cos tan exp exp2 log log2 pow atan atan2 asin acos floor ceil round trunc frac` are FMAC sequences (error ~1e-6, floor exact); `sqrt`, `rsqrt`, `rcp` and `/` use DIV/SQRT (Q) |
| Reassociation | HLSL lets the compiler reassociate float math; `mul()` keeps the order of the columns. Code that needs the exact order, like a hash of a fraction, says `#pragma clang fp reassociate(off)`, for a file (`apps/procgen/fbm.hlsl`) or a `{ }` block (`apps/procgen/dust.hlsl`, `apps/procgen/water.hlsl`) |
| Constant tables | a `static const` array read at a run-time index (`normals[v.a.w]`) is a table in VU data memory, under the spills: one quadword per element (a float, an int or a vector of up to four), so a `float` table takes four times its size. The header gives `CONST_AT`, `CONST_QW`, each table's place (`VU_<NAME>_<TABLE>`) and the words, `CONST`; `MX_VU_SHADER` takes them into the `mx_shader`, and `mx_frame_shader_setup` writes them (`mx_shader_e_consts` for a chain of your own). A `VU_MEMORY` program writes them itself; a compute program with items cannot have them yet. Reads at constant indices are folded into the code |
| Integer fields of a float4 | `asuint(v.w)` of a `float4` read from memory that is also used as floats is an ILW of the same quadword (the VU has no move from a VF field to a VI register) |
| Spills | none by default: a program that needs more than the 31 VF registers is an error; reserve `-vu-spill-qw=N` quadwords at the top of data memory |
| Integer vectors | done lane by lane in the 16-bit VI registers (`uint4 j = v.jnt * 4`); a `uint4` input lane is read with ILW |
| Uniform arrays | indexed at run time (`joint[j.x]`: ILW, then LQ at the index) |
| Names | `clip` is an HLSL function; a uniform needs another name (`cull`) |

## Programs

| Program | Unit | What | Test |
|---|---|---|---|
| `apps/procgen/lvl0..3.hlsl` | VU1 | procgen quality levels | `tests/ps2/shader.c` (every batch size, against the EE) |
| `apps/procgen/tf0..2.hlsl`, `water.hlsl`, `tree.hlsl`, `dustdraw.hlsl` | VU1 | procgen terrain, water, trees, dust sprites | `tests/ps2/shader2.c`, `tests/ps2/dust.c` |
| `apps/procgen/fbm.hlsl` | VU0 | terrain noise | `tests/ps2/noise.c` |
| `apps/procgen/dust.hlsl` | VU0 | dust motes | `tests/ps2/dust.c` |
| `apps/model/mflat.hlsl`, `mlit.hlsl`, `mtex.hlsl`, `mskin.hlsl` | VU1, also indexed | the model demo: colour; one light; texture (mskin, skinning with 4 joints of a 24-joint palette: only a test, the demo skins on the EE) | `tests/ps2/ishader.c` (indexed = strips bit for bit, every batch size; mskin against the EE), `apps/model/model.c` (the same picture both ways) |
| `lvl0..2` indexed | VU1 | | `tests/ps2/ishader.c` |
| `tests/ps2/vumem.hlsl` | VU1 | GIF packets made in a double buffer (`VU_MEMORY`) | `tests/ps2/vumem.c` |
| `tests/ps2/ktab.hlsl` | VU1 | a keyframe model: two frames lerped, the normals from a `static const` table at run-time indices | `tests/ps2/ktab.c` (against the EE, batches of every size) |
| `tests/ps2/stdvs.hlsl`, `stdpos.hlsl` | VU1 | standard outputs (`SV_Position`): the viewport in the matrix, and per vertex | `tests/ps2/stdvs.c` (against the EE, and pixels) |
| `tests/ps2/stdclip.hlsl`, `stdclipc.hlsl` | VU1 | standard outputs with the variant that clips | `tests/ps2/stdclip.c` (against triangles cut on the EE) |
| `examples/tess/tessh.hlsl` | VU1 | `tess.vsm` as a mesh shader: a Bezier patch into lit strips (`tess h`) | `tests/ps2/tessh.c` (against `tess.vsm`, every level) |
| `tests/ps2/floor.hlsl`, `nest.hlsl`, `flags.hlsl` | VU0 | floor, nested run-time loops, float branches and integer vectors | `tests/ps2/floor.c`, `tests/ps2/loops.c`, `tests/ps2/flags.c` |
| `examples/vumax/vh_*.hlsl` | VU1 | the twins of vumax's hand kernels: flat, Gouraud, textured, one light, SCEI (three lights, clipping) | `examples/vumax/vumax.c` part 1 (every batch size, against the EE) |
