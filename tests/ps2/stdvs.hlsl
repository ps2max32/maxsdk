// A vertex shader as for a GPU (docs/hlsl.md, "Standard outputs"): the
// compiler adds the division by w, the viewport and the GIF formats.
#include "vu.hlsli"

cbuffer Uniforms {
    float4x4 mvp;
};

struct In {
    float3 pos : POSITION;
    float4 col : COLOR0;
    float2 uv : TEXCOORD0;
};

struct Out {
    float4 pos : SV_Position;
    float4 col : COLOR0;
    float2 uv : TEXCOORD0;
};

[shader("vertex")]
Out stdvs(In v) {
    Out o;
    o.pos = mul(mvp, float4(v.pos, 1));
    o.col = v.col;
    o.uv = v.uv;
    return o;
}
