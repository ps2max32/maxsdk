// stdclip.hlsl without a texture, the colour from a packed input.
cbuffer Uniforms {
    float4x4 mvp;
};

struct In {
    float3 pos : POSITION;
    uint4 col : COLOR_V4_8U;
};

struct Out {
    float4 pos : SV_Position;
    float4 col : COLOR0;
};

[shader("vertex")]
Out stdclipc(In v) {
    Out o;
    o.pos = mul(mvp, float4(v.pos, 1));
    o.col = float4(v.col) / 255.0;
    return o;
}
