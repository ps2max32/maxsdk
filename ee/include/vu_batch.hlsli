// vu_batch.hlsli: what the program around a vertex shader is made of.
//
// tools/vushell.py writes that program (build/.../hlsl/<name>.gen.hlsl): a
// compute program over VU data memory (VU_MEMORY) that calls the vertex shader
// in a loop over the batch, writes the GIF packet and sends it. The parts that
// are the same for every shader are here.

#ifndef VU_BATCH_HLSLI
#define VU_BATCH_HLSLI
#include "vu.hlsli"

VU_MEMORY(vu_mem);
VU_MEMORY_VIEW(vu_in, 1);  // the vertices of the batch, in its loop
VU_MEMORY_VIEW(vu_out, 2); // the GIF packet, in the loop that writes it
VU_MEMORY_VIEW(vu_table, 3); // indexed: the shaded vertices

namespace vu {
// An empty GIF tag at at: an XGKICK of it waits until the packet before has left.
void empty_tag(uint at) { vu_mem[at] = asfloat(uint4(0x8000, 0, 0, 0)); }

// The start of a batch: its vertex count, from the buffer at top; the draw's
// GIF tag, from the context, to out_, with the count.
uint begin_batch(uint top, uint out_) {
    uint tag = xitop(), n = asuint(vu_mem[top].x);
    vu_mem[out_] = vu_mem[tag];
    vu_mem[out_].x = asfloat((asuint(vu_mem[tag].x) | n) & 0xFFFF);
    return n;
}

// Indexed: the packet's GIF tag, with the batch's number of indices, when the
// packet before has left (there is one, for both buffers). Returns the number
// of index quadwords.
uint begin_packet(uint top, uint out_, uint empty) {
    xgkick(empty);
    uint tag = xitop();
    vu_mem[out_] = vu_mem[tag];
    vu_mem[out_].x = asfloat((asuint(vu_mem[tag].x) | asuint(vu_mem[top].w)) & 0xFFFF);
    return asuint(vu_mem[top].z);
}

// The GIF registers of the standard outputs, from the shader's and q = 1 / w.
float4 gif_st(float2 uv, float q) { return any_w(float4(uv * q, q, 0)); }
// scale: what 1.0 is. The VU rounds towards 0: the factors are a little larger
// (1 + 2^-19), so that n / 255 gives n, not n - 1.
static const float4 TEXTURED = float4(128, 128, 128, 128) * 1.0000019073486328;
static const float4 PLAIN = float4(255, 255, 255, 128) * 1.0000019073486328;
float4 gif_colour(float4 c, float4 scale) {
    return asfloat(rgba8(min(max(c * scale, (float4)0), (float4)255)));
}
// p: after vu::viewport
int4 screen(float4 p, float q) { return int4(p * 16.0 * q); }

// The clip volume in the coordinates after the viewport, for the guard band
// (4 pixels inside the GS's 0 to 4096) and the depth range:
// |p.xyz * clip_scale + p.w * clip_move| <= p.w.
float3 clip_scale(float4 scale) { return float3(1.0 / 2044.0, 1.0 / 2044.0, 2.0 / scale.z); }
float3 clip_move(float4 scale, float4 move) {
    return float3(-2048.0 / 2044.0, -2048.0 / 2044.0, -1.0 - move.z * (2.0 / scale.z));
}

float __max3(float3 v) { return max(max(v.x, v.y), v.z); }
float __min3(float3 v) { return min(min(v.x, v.y), v.z); }

// A corner of a cut triangle: its weights are at from, the three corners at CO.
void clip_vertex(uint from, uint to, uint nreg, uint regs, uint CO) {
    float3 k = vu_mem[from].xyz;
    float4 q = vu_mem[CO] * k.x + vu_mem[CO + 1] * k.y + vu_mem[CO + 2] * k.z;
    float rw = rcp(q.w);
    if (regs & 1)
        vu_mem[to] = (vu_mem[CO + 3] * k.x + vu_mem[CO + 4] * k.y + vu_mem[CO + 5] * k.z) * rw;
    if (regs & 2)
        vu_mem[to + (regs & 1)] = asfloat(rgba8(vu_mem[CO + 6] * k.x + vu_mem[CO + 7] * k.y +
                           vu_mem[CO + 8] * k.z + 0.5));
    // a Z rounded below 0 would be the nearest one
    vu_mem[to + nreg - 1] = asfloat(ftoi4(max(q * rw, (float4)0)));
}

// The clipper of a program with standard outputs: the triangles of a batch
// that the loop left out (ADC), cut from what it has written; what is left of
// them is sent as triangles of their own.
//
// n vertices: at out_ their GIF registers, nreg each (regs: 1 ST, 2 RGBAQ,
// then XYZ2), at pos their positions after the viewport and before the
// division by w, item quadwords apart. ctx: the draw's GIF tag, tag: that of
// one triangle, view: the viewport's scale and move, work: memory for the
// clipper (44 quadwords), none: for an empty GIF tag.
void clip_batch(uint n, uint out_, uint nreg, uint pos, uint item, uint regs, uint ctx, uint tag,
                  uint view, uint work, uint none) {
    const uint PL = work, CO = work + 6, WA = work + 15, WB = work + 24, PKT = work + 33, SAVE = work + 43;
    empty_tag(none);
    // The clip volume, as the loop of the program judges it.
    float4 vs = vu_mem[view], vm = vu_mem[view + 1];
    float rz = 2.0 / vs.z;
    float3 cs = float3(1.0 / 2044.0, 1.0 / 2044.0, rz);
    float3 cn = float3(-2048.0 / 2044.0, -2048.0 / 2044.0, -1.0 - vm.z * rz);
    // PRIM's lowest bit: a list (3) or a strip (4) of triangles.
    uint step = (asuint(vu_mem[ctx].y) & 0x8000) != 0 ? 3 : 1;
    uint o = out_ + 2 * nreg, p = pos + 2 * item;
    for (uint i = 2; i < n; i += step, o += step * nreg, p += step * item) {
        if ((asuint(vu_mem[o + nreg - 1].w) & 0x8000) == 0)
            continue;
        float4 pa = vu_mem[p - 2 * item], pb = vu_mem[p - item], pc = vu_mem[p];
        float3 a = pa.xyz * cs + cn * pa.w, b = pb.xyz * cs + cn * pb.w;
        float3 c = pc.xyz * cs + cn * pc.w;
        float3 w = float3(pa.w, pb.w, pc.w);
        float3 x = float3(a.x, b.x, c.x), y = float3(a.y, b.y, c.y), z = float3(a.z, b.z, c.z);
        // Outside one plane: nothing is left.
        if (__max3(w - x) < 0 || __max3(w + x) < 0 || __max3(w - y) < 0 || __max3(w + y) < 0 ||
            __max3(w - z) < 0 || __max3(w + z) < 0)
            continue;
        vu_mem[PL] = float4(w + z, 0);
        vu_mem[PL + 1] = float4(w - z, 0);
        vu_mem[PL + 2] = float4(w - x, 0);
        vu_mem[PL + 3] = float4(w + x, 0);
        vu_mem[PL + 4] = float4(w - y, 0);
        vu_mem[PL + 5] = float4(w + y, 0);
        vu_mem[CO] = pa;
        vu_mem[CO + 1] = pb;
        vu_mem[CO + 2] = pc;
        if (regs & 1) {
            vu_mem[CO + 3] = vu_mem[o - 2 * nreg] * pa.w;
            vu_mem[CO + 4] = vu_mem[o - nreg] * pb.w;
            vu_mem[CO + 5] = vu_mem[o] * pc.w;
        }
        if (regs & 2) {
            // the colours as rgba8 made them
            uint k = o + (regs & 1);
            vu_mem[CO + 6] = vu_mem[k - 2 * nreg] - 12582912.0;
            vu_mem[CO + 7] = vu_mem[k - nreg] - 12582912.0;
            vu_mem[CO + 8] = vu_mem[k] - 12582912.0;
        }
        // The loop's counters, while the triangle is cut: the VI registers
        // are needed there.
        vu_mem[SAVE] = asfloat(uint4(i, o, p, step));
        // Sutherland-Hodgman in the triangle's own coordinates: a vertex is
        // three weights, a plane the three corners' distances.
        vu_mem[WA] = float4(1, 0, 0, 0);
        vu_mem[WA + 1] = float4(0, 1, 0, 0);
        vu_mem[WA + 2] = float4(0, 0, 1, 0);
        uint src = WA, dst = WB, m = 3;
        for (uint pl = PL; pl != PL + 6; ++pl) {
            float3 e = vu_mem[pl].xyz;
            if (__min3(e) >= 0)
                continue;
            float3 last = vu_mem[src + m - 1].xyz;
            float ld = dot(last, e);
            uint t = 0;
            for (uint j = 0; j != m; ++j) {
                float3 cur = vu_mem[src + j].xyz;
                float cd = dot(cur, e);
                // An edge is cut from its inside vertex: two triangles cut
                // the edge that they share at the same point.
                if (ld >= 0) {
                    if (cd < 0) {
                        vu_mem[dst + t] = float4(last + (cur - last) * (ld / (ld - cd)), 0);
                        ++t;
                    }
                } else if (cd >= 0) {
                    vu_mem[dst + t] = float4(cur + (last - cur) * (cd / (cd - ld)), 0);
                    ++t;
                }
                if (cd >= 0) {
                    vu_mem[dst + t] = float4(cur, 0);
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
            xgkick(none); // the packet before has left: this one goes there
            vu_mem[PKT] = vu_mem[tag];
            uint to = PKT + 1;
            [unroll] for (uint v = 0; v != 3; ++v)
                clip_vertex(v == 0 ? src : src + f + v - 1, to + v * nreg, nreg, regs, CO);
            xgkick(PKT);
        }
        i = asuint(vu_mem[SAVE].x);
        o = asuint(vu_mem[SAVE].y);
        p = asuint(vu_mem[SAVE].z);
        step = asuint(vu_mem[SAVE].w);
    }
}
} // namespace vu
#endif
