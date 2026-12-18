// tests/ps2/flags.c: branches on float comparisons (the status flags of a
// difference, FSAND) with other FMAC operations around them, and fields of
// integer vectors: constants, and fields moved from place to place.
#include "vu.hlsli"

struct Item {
    float4 v;      // a, b, c, d
    float4 r;      // what the branches write
    float4 sum;    // the work around them
    float4 bits;   // integers
};
RWStructuredBuffer<Item> x;

[shader("compute")]
[numthreads(1, 1, 1)]
void flags(uint i : SV_DispatchThreadID) {
    float4 v = x[i].v;
    float4 s = v * v.yzwx + v.wzyx;
    if (v.x < v.y) x[i].r.x = v.x + 1.0;
    s += v * 3.0;
    if (v.x >= v.w) x[i].r.y = s.x;
    if (v.z == v.w) x[i].r.z = 5.0;
    else if (v.z <= 0.0) x[i].r.z = 7.0;
    s = s * v.x + v;
    if (s.y > s.z) x[i].r.w = s.y - s.z;
    x[i].sum = s;
    int4 b = vu::ftoi4(v);
    b.w = 0;
    b.x = 128;
    if (v.y != 0.0) b = int4(1, 100000, -40000, 0x3F800000);
    x[i].bits = asfloat(b.yxzw);
}
