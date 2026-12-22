// Standard outputs without a texture, a float3 colour, and a position that is
// not just a matrix times a vector: the viewport is applied per vertex.
#include "vu.hlsli"

cbuffer Uniforms {
    float4x4 mvp;
    float4 bias;   // x: nearer, in z / w
};

struct In {
    float3 pos : POSITION;
    float3 col : COLOR0;
};

struct Out {
    float3 col : COLOR0;
    float4 pos : SV_Position;
};

[shader("vertex")]
Out stdpos(In v) {
    Out o;
    o.pos = mul(mvp, float4(v.pos, 1));
    o.pos.z -= bias.x * o.pos.w;
    o.col = v.col;
    return o;
}
