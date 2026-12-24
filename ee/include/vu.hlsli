// vu.hlsli: HLSL for the PS2's vector units (maxsdk, llvm VUEntryABI.md).
//
// A program is compiled by clang for SPIR-V and then for the VU (see the
// Makefile): each [shader("vertex")] or [shader("compute")] function is a
// micro program. The PS2's additions are HLSL:
//
//  * vertex inputs: the UNPACK format is a suffix of the semantic,
//      uint4 col : COLOR_V4_8U;   int2 uv : TEXCOORD_V2_16;
//    without one, the 32-bit format of the type (float3: V3_32);
//  * vertex outputs are GIF registers, in the order of the struct:
//      GIF_RGBAQ GIF_ST GIF_UV GIF_XYZ2 GIF_XYZF2 GIF_FOG GIF_XYZ3 GIF_XYZF3;
//    or the standard ones, SV_Position with COLOR0 and TEXCOORD0: the
//    compiler adds the division by w, the viewport and the GIF formats
//    (docs/hlsl.md, "Standard outputs");
//  * a compute program has one structured buffer, its items: per item with
//    SV_DispatchThreadID, or once per batch with its own loops over
//    GetDimensions items;
//  * or it has VU data memory itself and does its own buffers and GIF packets
//    (VU_MEMORY, xtop, xgkick below);
//  * a static variable that the program writes keeps its value from vertex
//    to vertex (item to item) of a batch;
//  * int and uint are 16 bits on the VU.
//
// Below: the VU's fixed-point conversions (FTOI4/12/15, ITOF4/12/15), rgba8
// for the colour of GIF_RGBAQ, clipping, and the buffers of a program that
// does its own.

#ifndef VU_HLSLI
#define VU_HLSLI

namespace vu {
int4 ftoi4(float4 v) { return int4(v * 16.0); }
int4 ftoi12(float4 v) { return int4(v * 4096.0); }
int4 ftoi15(float4 v) { return int4(v * 32768.0); }
float4 itof4(int4 v) { return float4(v) * (1.0 / 16.0); }
float4 itof12(int4 v) { return float4(v) * (1.0 / 4096.0); }
float4 itof15(int4 v) { return float4(v) * (1.0 / 32768.0); }
float3 itof4(int3 v) { return float3(v) * (1.0 / 16.0); }
float3 itof12(int3 v) { return float3(v) * (1.0 / 4096.0); }
float3 itof15(int3 v) { return float3(v) * (1.0 / 32768.0); }
float2 itof12(int2 v) { return float2(v) * (1.0 / 4096.0); }
// A value that the GIF reads by its low bits (RGBAQ: 8 bits), rounded to an
// integer, for |v| < 2^22: v + 1.5 * 2^23 has round(v) in the low bits of
// its mantissa. One FMAC add, which joins an add or a clamp by a uniform or
// constant before it (int4(v) truncates, by an FTOI0 of its own).
int4 rgba8(float4 v) { return asint(v + 12582912.0); }

// Clipping (CLIPw, FCAND). clip judges v against +/-|w| and keeps the last
// four judgements in the clipping flags, six bits each (+x -x +y -y +z -z),
// the last in bits 0-5. clipped(mask) is 1 when a flag of mask is set, else
// 0: mask 0x3F the last vertex, 0x3FFFF the last three (the triangle of a
// strip that ends at it). Once per vertex: the flags go from vertex to
// vertex, and the first vertices of a batch see those of the batch before.
void __clip(float3 v, float w);
uint __fcand(uint mask);
uint __fcand_tri();
void clip(float3 v, float w) { __clip(v, w); }
uint clipped(uint mask) { return __fcand(mask); }
// clipped_all(mask) is 1 when every flag of mask is set: with the same plane
// of the last three vertices (+x: 0x1041, -x: 0x2082, +y: 0x4104, ...), the
// triangle is outside it. clip_flags() is the last two judgements, 12 bits.
uint __fcor(uint mask);
uint __fcget();
uint clipped_all(uint mask) { return __fcor(mask); }
uint clip_flags() { return __fcget(); }
// 1 when the triangle of the strip that ends at this vertex has a clipped
// vertex, for the ADC of XYZ2 (adc): clipped(0x3FFFF) in a strips program;
// in an indexed one (built with -vu-indexed) the vertices are judged in the
// order of the inputs, so it is this vertex's judgement (0x3F) and the
// gather sets ADC where it or one of the two indices before has it.
#ifdef VU_INDEXED // the program that tools/vushell.py writes: its gather ORs them
uint clipped_triangle() { return __fcand(0x3F); }
#else
uint clipped_triangle() { return __fcand_tri(); }
#endif
// The w field of GIF_XYZ2 or GIF_XYZF2 that sets ADC (bit 15: no triangle
// ends at this vertex) when adc is 1 (a clipped result). Only bit 15 of w is
// read.
int adc(uint adc) { return int(adc) + 0x7FFF; }

// A compute program over VU data memory (VU_MEMORY, outside the namespace):
// mem[i] is quadword i. The cbuffers are from quadword 0, the rest is the
// program's: no item count, no loop over items. xtop() is the buffer that
// the VIF filled (double buffering: BASE, OFFSET), xitop() ITOP, and xgkick
// starts the GIF packet at a quadword (VU1; it waits for the packet before
// it, whose memory must stay as it is until then). yield() ends this run of
// the program; MSCNT goes on after it with the variables kept, but the
// cbuffers are read once, at the start (MSCAL).
uint __xtop();
uint __xitop();
void __xgkick(uint at);
void __yield();
uint xtop() { return __xtop(); }
uint xitop() { return __xitop(); }
void xgkick(uint at) { __xgkick(at); }
void yield() { __yield(); }
// The program's cbuffers are from quadword at on, not from quadword 0: once, at
// its start, with at from xitop() and constants (a draw's context).
void __uniforms_at(uint at);
void uniforms_at(uint at) { __uniforms_at(at); }

// v, whose fields are 8 or 16 bits that UNPACK extended: never negative as
// signed integers, so float(small(v)) is one ITOF0.
uint4 __small(uint4 v);
uint4 small(uint4 v) { return __small(v); }

// v with any value in w, for a quadword whose w nothing reads (GIF_ST): the
// compiler leaves out what computes it.
float4 __any_w(float4 v);
float4 any_w(float4 v) { return __any_w(v); }

// p * scale + p.w * move, a viewport before the division by w (scale.w 1,
// move.w 0). For p = mul(matrix, v) with a matrix from a cbuffer the compiler
// applies it to the matrix: once per draw, not per vertex.
float4 __viewport(float4 p, float4 scale, float4 move);
float4 viewport(float4 p, float4 scale, float4 move) { return __viewport(p, scale, move); }

#ifdef VU_CLIP
// The clipper of a vertex program with standard outputs (SV_Position), built
// with VU_CLIP (the Makefile's HLSL_CLIP list): the compiler adds a variant
// of the program that leaves out each triangle with a vertex outside the
// guard band or the depth range (ADC), and calls __clip_batch after a batch
// in which it left one out. It cuts those triangles, from what the program
// has written, and sends what is left of them as triangles of their own.
//
// n vertices: at out_ their GIF registers, nreg each (regs: 1 ST, 2 RGBAQ,
// then XYZ2), at pos their positions after the viewport and before the
// division by w, item quadwords apart. ctx: the draw's GIF tag, tag: that of
// one triangle, view: the viewport's scale and move, work: memory for the
// clipper (44 quadwords), none: for an empty GIF tag.
float4 __lq(uint at);
void __sq(float4 v, uint at);
float __max3(float3 v) { return max(max(v.x, v.y), v.z); }
float __min3(float3 v) { return min(min(v.x, v.y), v.z); }

void __clip_batch(uint n, uint out_, uint nreg, uint pos, uint item, uint regs, uint ctx, uint tag,
                  uint view, uint work, uint none) {
    const uint PL = work, CO = work + 6, WA = work + 15, WB = work + 24, PKT = work + 33, SAVE = work + 43;
    __sq(asfloat(int4(0x8000, 0, 0, 0)), none);
    // The clip volume, as the loop of the program judges it.
    float4 vs = __lq(view), vm = __lq(view + 1);
    float rz = 2.0 / vs.z;
    float3 cs = float3(1.0 / 2044.0, 1.0 / 2044.0, rz);
    float3 cn = float3(-2048.0 / 2044.0, -2048.0 / 2044.0, -1.0 - vm.z * rz);
    // PRIM's lowest bit: a list (3) or a strip (4) of triangles.
    uint step = (asuint(__lq(ctx).y) & 0x8000) != 0 ? 3 : 1;
    uint o = out_ + 2 * nreg, p = pos + 2 * item;
    for (uint i = 2; i < n; i += step, o += step * nreg, p += step * item) {
        if ((asuint(__lq(o + nreg - 1).w) & 0x8000) == 0)
            continue;
        float4 pa = __lq(p - 2 * item), pb = __lq(p - item), pc = __lq(p);
        float3 a = pa.xyz * cs + cn * pa.w, b = pb.xyz * cs + cn * pb.w;
        float3 c = pc.xyz * cs + cn * pc.w;
        float3 w = float3(pa.w, pb.w, pc.w);
        float3 x = float3(a.x, b.x, c.x), y = float3(a.y, b.y, c.y), z = float3(a.z, b.z, c.z);
        // Outside one plane: nothing is left.
        if (__max3(w - x) < 0 || __max3(w + x) < 0 || __max3(w - y) < 0 || __max3(w + y) < 0 ||
            __max3(w - z) < 0 || __max3(w + z) < 0)
            continue;
        __sq(float4(w + z, 0), PL);
        __sq(float4(w - z, 0), PL + 1);
        __sq(float4(w - x, 0), PL + 2);
        __sq(float4(w + x, 0), PL + 3);
        __sq(float4(w - y, 0), PL + 4);
        __sq(float4(w + y, 0), PL + 5);
        __sq(pa, CO);
        __sq(pb, CO + 1);
        __sq(pc, CO + 2);
        if (regs & 1) {
            __sq(__lq(o - 2 * nreg) * pa.w, CO + 3);
            __sq(__lq(o - nreg) * pb.w, CO + 4);
            __sq(__lq(o) * pc.w, CO + 5);
        }
        if (regs & 2) {
            // the colours as rgba8 made them
            uint k = o + (regs & 1);
            __sq(__lq(k - 2 * nreg) - 12582912.0, CO + 6);
            __sq(__lq(k - nreg) - 12582912.0, CO + 7);
            __sq(__lq(k) - 12582912.0, CO + 8);
        }
        // The loop's counters, while the triangle is cut: the VI registers
        // are needed there.
        __sq(asfloat(uint4(i, o, p, step)), SAVE);
        // Sutherland-Hodgman in the triangle's own coordinates: a vertex is
        // three weights, a plane the three corners' distances.
        __sq(float4(1, 0, 0, 0), WA);
        __sq(float4(0, 1, 0, 0), WA + 1);
        __sq(float4(0, 0, 1, 0), WA + 2);
        uint src = WA, dst = WB, m = 3;
        for (uint pl = PL; pl != PL + 6; ++pl) {
            float3 e = __lq(pl).xyz;
            if (__min3(e) >= 0)
                continue;
            float3 last = __lq(src + m - 1).xyz;
            float ld = dot(last, e);
            uint t = 0;
            for (uint j = 0; j != m; ++j) {
                float3 cur = __lq(src + j).xyz;
                float cd = dot(cur, e);
                // An edge is cut from its inside vertex: two triangles cut
                // the edge that they share at the same point.
                if (ld >= 0) {
                    if (cd < 0) {
                        __sq(float4(last + (cur - last) * (ld / (ld - cd)), 0), dst + t);
                        ++t;
                    }
                } else if (cd >= 0) {
                    __sq(float4(cur + (last - cur) * (cd / (cd - ld)), 0), dst + t);
                    ++t;
                }
                if (cd >= 0) {
                    __sq(float4(cur, 0), dst + t);
                    ++t;
                }
                last = cur;
                ld = cd;
            }
            m = t;
            t = src;
            src = dst;
            dst = t;
            if (m < 3)
                break;
        }
        for (uint f = 1; f + 1 < m; ++f) {
            __xgkick(none); // the packet before has left: this one goes there
            __sq(__lq(tag), PKT);
            uint to = PKT + 1;
            for (uint v = 0; v != 3; ++v, to += nreg) {
                float3 k = __lq(v == 0 ? src : src + f + v - 1).xyz;
                float4 q = __lq(CO) * k.x + __lq(CO + 1) * k.y + __lq(CO + 2) * k.z;
                float rw = rcp(q.w);
                if (regs & 1)
                    __sq((__lq(CO + 3) * k.x + __lq(CO + 4) * k.y + __lq(CO + 5) * k.z) * rw, to);
                if (regs & 2)
                    __sq(asfloat(rgba8(__lq(CO + 6) * k.x + __lq(CO + 7) * k.y +
                                       __lq(CO + 8) * k.z + 0.5)), to + (regs & 1));
                // a Z rounded below 0 would be the nearest one
                __sq(asfloat(ftoi4(max(q * rw, (float4)0))), to + nreg - 1);
            }
            __xgkick(PKT);
        }
        i = asuint(__lq(SAVE).x);
        o = asuint(__lq(SAVE).y);
        p = asuint(__lq(SAVE).z);
        step = asuint(__lq(SAVE).w);
    }
}
#endif
} // namespace vu

// VU data memory, quadword by quadword: VU_MEMORY(mem); mem[vu::xtop()].xyz
#define VU_MEMORY(name) RWStructuredBuffer<float4> name : register(u0, space1)
// Another name for the same memory, k = 1, 2, ...: views with different k never
// touch the same quadword in one program, so that the compiler may move their
// loads and stores past each other (the vertices read and the packet written
// in a loop). They may touch what the name of VU_MEMORY does.
#define VU_MEMORY_VIEW(name, k) RWStructuredBuffer<float4> name : register(u##k, space1)

#endif
