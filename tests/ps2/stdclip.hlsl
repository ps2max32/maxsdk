// A vertex shader as for a GPU, with nothing of the VU: built with the
// clipper (HLSL_CLIP), it has a variant that clips.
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
Out stdclip(In v) {
    Out o;
    o.pos = mul(mvp, float4(v.pos, 1));
    o.col = v.col;
    o.uv = v.uv;
    return o;
}
