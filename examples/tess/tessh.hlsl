// tess.vsm in HLSL, as a mesh shader: one bicubic Bezier patch (a meshlet)
// per run, evaluated at (N + 1) x (N + 1) points, lit, projected and sent to
// the GS as N triangle strips that the program builds and kicks itself
// (VU_MEMORY, vu::xtop, vu::xgkick). tess.c chooses it with argument h; the
// layout is tess.vsm's (tess.c checks it against tessh.h).
//
// The stages of a mesh shader, as on a GPU with mesh shaders:
//   input    the patch that the VIF put in the double buffer (xtop): its
//            colour, then control point P[k][l] at 1 + 4 k + l
//   per row  the patch's columns at v = t_j (C, E, D: 12 quadwords)
//   per point the position, normal, colour and screen position, written
//            straight into two strips: this row's and the next row's
//   output   a strip of two rows, kicked while the next row is computed
#include "vu.hlsli"

cbuffer Frame {
    float4 tag;     // GIF tag of a strip (PACKED, RGBAQ XYZ2, the primitive)
    float4 m[4];    // P = m[0] x + m[1] y + m[2] z + m[3]; xy / w in pixels
    float4 light;   // towards the light, object space, unit
    float4 lcol;    // light colour, w 0
    float4 amb;     // ambient, w 128 (alpha)
    float4 level;   // x: N, y: a strip's NLOOP | EOP
    float4 half_;   // the half vector, object space, unit
    float4 spec;    // highlight colour (0-255), w 0
    float4 top;     // 255, 255, 255, 128
    float4 B[17];   // the Bernstein weights at t_i = i / N
    float4 E[17];   // at e_i = t_i kept within [0.02, 0.98]
    float4 D[17];   // their derivatives at e_i
};
VU_MEMORY(mem);

// the program's own memory, quadwords (after the VIF's buffers at 64, 88)
static const uint COLS = 112;    // C_k 112-115, E_k 116-119, D_k 120-123
static const uint PACKETS = 128; // four packets, 72 quadwords each, by turns
static const uint TURN = 416;    // x: the packet of the last strip kicked

float3 sum4(float4 w, float3 a, float3 b, float3 c, float3 d) {
    return a * w.x + b * w.y + c * w.z + d * w.w;
}

// Row j's points into strips j (at cur, odd vertices) and j + 1 (at next,
// even vertices), and the GIF tag of strip j + 1.
void points(uint n, uint cur, uint next, float4 ambient, float4 diffuse) {
    mem[next] = tag;
    mem[next].x = level.y;
    for (uint i = 0; i <= n; ++i) {
        float4 bi = B[i], ei = E[i], di = D[i];
        float3 p = sum4(bi, mem[COLS].xyz, mem[COLS + 1].xyz, mem[COLS + 2].xyz,
                        mem[COLS + 3].xyz);
        float3 du = sum4(di, mem[COLS + 4].xyz, mem[COLS + 5].xyz, mem[COLS + 6].xyz,
                         mem[COLS + 7].xyz);
        float3 dv = sum4(ei, mem[COLS + 8].xyz, mem[COLS + 9].xyz, mem[COLS + 10].xyz,
                         mem[COLS + 11].xyz);
        float3 nrm = normalize(cross(du, dv));
        float l = max(dot(nrm, light.xyz), 0.0);
        float h = max(dot(nrm, half_.xyz), 0.0);
        h *= h; h *= h; h *= h; h *= h; h *= h;   // ^32
        float4 col = min(ambient + diffuse * l + spec * h, top);
        float4 q = m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3];
        int4 xyz = vu::ftoi4(float4(q.xyz / q.w, 0.0));
        xyz.w = 0;
        mem[cur + 3 + 4 * i] = asfloat(int4(col));
        mem[cur + 4 + 4 * i] = asfloat(xyz);
        mem[next + 1 + 4 * i] = asfloat(int4(col));
        mem[next + 2 + 4 * i] = asfloat(xyz);
    }
}

[shader("compute")]
[numthreads(1, 1, 1)]
void tessh() {
    uint at = vu::xtop();
    uint n = asuint(level.x);
    float4 mat = mem[at];
    float4 diffuse = mat * lcol;
    float4 ambient = mat * amb;
    // Strip j (rows j - 1 and j) is built in packet (last + 1 + j) & 3, where
    // last is the packet of the patch before's last strip, which may still be
    // being sent. While row j is computed, strip j - 1 is being sent, and row
    // j goes into strips j and j + 1: three different packets. (Row 0 fills
    // a strip 0 that is never kicked; row N a strip N + 1 that is not.)
    uint last = asuint(mem[TURN].x);
    for (uint j = 0; j <= n; ++j) {
        // the columns at this row's v
        float4 bj = B[j], ej = E[j], dj = D[j];
        for (uint k = 0; k != 4; ++k) {
            float3 p0 = mem[at + 1 + 4 * k].xyz, p1 = mem[at + 2 + 4 * k].xyz;
            float3 p2 = mem[at + 3 + 4 * k].xyz, p3 = mem[at + 4 + 4 * k].xyz;
            mem[COLS + k] = float4(sum4(bj, p0, p1, p2, p3), 0.0);
            mem[COLS + 4 + k] = float4(sum4(ej, p0, p1, p2, p3), 0.0);
            mem[COLS + 8 + k] = float4(sum4(dj, p0, p1, p2, p3), 0.0);
        }
        // the row's points, into its two strips: the next packet is 72
        // quadwords on, or for the last of the four 216 back. The distance is
        // a constant in each copy of the loop, so that one register addresses
        // both (& 3 also tells the compiler that they lie apart from COLS).
        uint cur = PACKETS + 72 * ((last + 1 + j) & 3);
        if (cur == PACKETS + 3 * 72)
            points(n, cur, cur - 3 * 72, ambient, diffuse);
        else
            points(n, cur, cur + 72, ambient, diffuse);
        // the strip of the row before and this one
        if (j != 0)
            vu::xgkick(cur);
    }
    mem[TURN].x = asfloat((last + 1 + n) & 3);
}
