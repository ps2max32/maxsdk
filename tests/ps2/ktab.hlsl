// tests/ps2/ktab.c: a keyframe model as Quake's. Each vertex is in two
// frames, x, y, z and a normal index in bytes (V4-8U); the position is the
// lerp of the frames, the normal the lerp of two normals from a static const
// table at run-time indices (in VU data memory: the header's CONST).
#include "vu.hlsli"

// 64 directions around the sphere (a Fibonacci spiral)
static const float3 normals[64] = {
    float3(0.1761, 0.9844, 0.0000),
    float3(-0.2231, 0.9531, 0.2044),
    float3(0.0339, 0.9219, -0.3860),
    float3(0.2767, 0.8906, 0.3609),
    float3(-0.5035, 0.8594, -0.0891),
    float3(0.4730, 0.8281, -0.3009),
    float3(-0.1568, 0.7969, 0.5834),
    float3(-0.2965, 0.7656, -0.5709),
    float3(0.6376, 0.7344, 0.2328),
    float3(-0.6573, 0.7031, 0.2713),
    float3(0.3139, 0.6719, -0.6708),
    float3(0.2298, 0.6406, 0.7327),
    float3(-0.6860, 0.6094, -0.3976),
    float3(0.7969, 0.5781, -0.1752),
    float3(-0.4815, 0.5469, 0.6849),
    float3(-0.1101, 0.5156, -0.8497),
    float3(0.6690, 0.4844, 0.5638),
    float3(-0.8907, 0.4531, 0.0368),
    float3(0.6427, 0.4219, -0.6395),
    float3(-0.0425, 0.3906, 0.9196),
    float3(-0.5979, 0.3594, -0.7165),
    float3(0.9362, 0.3281, 0.1260),
    float3(-0.7839, 0.2969, 0.5454),
    float3(0.2116, 0.2656, -0.9406),
    float3(0.4833, 0.2344, 0.8435),
    float3(-0.9328, 0.2031, -0.2976),
    float3(0.8943, 0.1719, -0.4132),
    float3(-0.3822, 0.1406, 0.9133),
    float3(-0.3364, 0.1094, -0.9353),
    float3(0.8825, 0.0781, 0.4638),
    float3(-0.9659, 0.0469, 0.2546),
    float3(0.5408, 0.0156, -0.8410),
    float3(0.1694, -0.0156, 0.9854),
    float3(-0.7898, -0.0469, -0.6116),
    float3(0.9935, -0.0781, -0.0823),
    float3(-0.6750, -0.1094, 0.7297),
    float3(0.0048, -0.1406, -0.9901),
    float3(0.6619, -0.1719, 0.7296),
    float3(-0.9750, -0.2031, -0.0904),
    float3(0.7744, -0.2344, -0.5877),
    float3(-0.1726, -0.2656, 0.9485),
    float3(-0.5086, -0.2969, -0.8082),
    float3(0.9110, -0.3281, 0.2497),
    float3(-0.8302, -0.3594, 0.4261),
    float3(0.3200, -0.3906, -0.8631),
    float3(0.3418, -0.4219, 0.8397),
    float3(-0.8056, -0.4531, -0.3818),
    float3(0.8360, -0.4844, -0.2578),
    float3(-0.4332, -0.5156, 0.7392),
    float3(-0.1758, -0.5469, -0.8186),
    float3(0.6652, -0.5781, 0.4725),
    float3(-0.7868, -0.6094, 0.0981),
    float3(0.4977, -0.6406, -0.5847),
    float3(0.0270, -0.6719, 0.7402),
    float3(-0.4991, -0.7031, -0.5065),
    float3(0.6779, -0.7344, 0.0347),
    float3(-0.4959, -0.7656, 0.4097),
    float3(0.0835, -0.7969, -0.5983),
    float3(0.3179, -0.8281, 0.4617),
    float3(-0.4983, -0.8594, -0.1147),
    float3(0.3957, -0.8906, -0.2242),
    float3(-0.1196, -0.9219, 0.3686),
    float3(-0.1256, -0.9531, -0.2753),
    float3(0.1621, -0.9844, 0.0688)
};

cbuffer Uniforms {
    float4x4 mvp;
    float4 scale_a; // frame a: position = byte * scale + move
    float4 move_a;
    float4 scale_b;
    float4 move_b;
    float4 light;   // towards the light; w the lerp from frame a to b
    float4 amb;     // ambient colour; w alpha
    float4 lcol;    // light colour; w 0
};

struct In {
    uint4 a : FRAMEA_V4_8U;
    uint4 b : FRAMEB_V4_8U;
};

struct Out {
    int4 rgbaq : GIF_RGBAQ;
    int4 xyz2 : GIF_XYZ2;
};

[shader("vertex")]
Out ktab(In v) {
    float t = light.w;
    float3 pa = float3(v.a.xyz) * scale_a.xyz + move_a.xyz;
    float3 pb = float3(v.b.xyz) * scale_b.xyz + move_b.xyz;
    float3 p = pa + (pb - pa) * t;
    float3 na = normals[v.a.w];
    float3 n = na + (normals[v.b.w] - na) * t;
    float d = max(dot(n, light.xyz), 0.0);
    float4 c = mul(mvp, float4(p, 1));
    Out o;
    o.rgbaq = int4(amb + lcol * d);
    o.xyz2 = vu::ftoi4(float4(c.xyz * rcp(c.w), 0));
    return o;
}
