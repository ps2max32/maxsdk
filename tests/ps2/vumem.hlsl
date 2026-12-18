// tests/ps2/vumem.c: a compute program over VU1's data memory that makes its
// own GIF packets in a double buffer: XTOP, XGKICK and MSCNT.
#include "vu.hlsli"

cbuffer Frame {
    float4 tag;     // of the packet, without NLOOP
    float4 origin;  // x, y: the offset of the drawing environment, in pixels
    float4 size;    // x, y: of a sprite
};
VU_MEMORY(mem);

[shader("compute")]
[numthreads(1, 1, 1)]
void vumem() {
    for (;;) {
        // x: the number of sprites; then x, y, red and what selects each
        uint top = vu::xtop();
        uint n = asuint(mem[top].x);
        uint pkt = top + 40;
        uint at = pkt + 1, loops = 0;
        for (uint i = 0; i != n; ++i) {
            float4 v = mem[top + 1 + i];
            vu::clip(float3(v.w, 0.0, 0.0), 1.0);
            if (v.w > 0.0 && !vu::clipped(0x3F)) {
                float4 a = float4(v.xy + origin.xy, 0.0, 0.0);
                mem[at] = asfloat(int4(int(v.z), 255, 32, 128));
                mem[at + 1] = asfloat(vu::ftoi4(a));
                mem[at + 2] = asfloat(vu::ftoi4(a + size));
                at += 3;
                ++loops;
            }
        }
        mem[pkt] = tag;
        mem[pkt].x = asfloat(loops | 0x8000);  // EOP
        vu::xgkick(pkt);
        vu::yield();
    }
}
