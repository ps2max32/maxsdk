#!/usr/bin/env python3
"""tools/vushell.py: the layouts and formats that it gives the EE (the header), and
what it refuses.

  test_vushell.py <LLVM's bin directory> <a directory for the output>
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SDK = os.path.join(HERE, '..', '..')
LLVM, OUT = sys.argv[1:]

# uniforms with one in the middle of a quadword, a value kept from vertex to
# vertex (with CARRY), GIF registers
SHADE = '''
cbuffer U { float4x4 mvp; float pad; float scale; };
struct In { float3 pos : POSITION; uint4 col : COLOR_V4_8U; };
struct Out { int4 rgbaq : GIF_RGBAQ; int4 xyz2 : GIF_XYZ2; };
static float4 prev = 0;
[shader("vertex")] Out shade(In v) {
    Out o;
    float4 p = mul(mvp, float4(v.pos * scale, 1));
    o.rgbaq = int4(float4(v.col) + CARRY);
    o.xyz2 = int4(p);
    KEEP
    return o;
}'''
CARRIED = SHADE.replace('CARRY', 'prev').replace('KEEP', 'prev = p;')
PLAIN = SHADE.replace('static float4 prev = 0;\n', '').replace('CARRY', 'pad').replace('KEEP', '')

# one input, one or more formats
ST = '''
struct In { float3 pos : POSITION; %s : TEXCOORD_%s; };
struct Out { float4 st : GIF_ST; int4 xyz2 : GIF_XYZ2; };
[shader("vertex")] Out shade(In v) {
    Out o;
    o.st = float4(float3(v.uv), 0);
    o.xyz2 = int4(float4(v.pos, 0));
    return o;
}'''
TWO = '''
struct In { int3 a : TEXCOORD_V2_16_F1; int3 b : COLOR_V2_16_F2; };
struct Out { int4 xyz2 : GIF_XYZ2; };
[shader("vertex")] Out shade(In v) { Out o; o.xyz2 = int4(v.a + v.b, 0); return o; }'''
STANDARD = '''
struct Out { float4 pos : SV_Position; float2 uv : %s; };
struct In { float4 pos : POSITION; };
[shader("vertex")] Out shade(In v) { Out o; o.pos = v.pos; o.uv = v.pos.xy; return o; }'''

LAYOUTS = [
    ('buffers of 256 quadwords', CARRIED, ['--buffer', '256'],
     {'MVP': '0', 'SCALE': '4', 'ENTRY': '0', 'BUF_QW': '256', 'UNI_QW': '5', 'CTX_AT': '1012', 'CTX_QW': '6',
      'NCTX': '2', 'MAX_N': '62', 'ALIGN': '4', 'IN_AT': '1', 'OUT_AT': '131', 'REGS': '0x51ull',
      'INPUTS': '{{0x8, 0, 12, 0x0}, {0xe, 1, 4, 0x0}}', 'ROW': '{0, 0, 0, 0}', 'CONST_AT': '1024'}),
    ('one context', CARRIED, ['--contexts', '1'],
     {'BUF_QW': '509', 'CTX_AT': '1018', 'CTX_QW': '6', 'NCTX': '1', 'MAX_N': '125'}),
    ('indexed', PLAIN, ['--indexed', '16'],
     {'BUF_QW': '127', 'CTX_AT': '980', 'MAX_N': '16', 'OUT_AT': '254', 'INDEXED': '1', 'EMPTY_AT': '979',
      'MAX_I': '352', 'TAB_AT': '992', 'IDX_AT': '39', 'REGS': '0x51ull'}),
    ('fields of 1.0', ST % ('float3 uv', 'V2_32'), [],
     {'INPUTS': '{{0x8, 0, 12, 0x0}, {0x4, 0, 8, 0x20202020}}'}),
    ('a field value', ST % ('int3 uv', 'V2_16_F4096'), [],
     {'INPUTS': '{{0x8, 0, 12, 0x0}, {0x5, 0, 4, 0x10101010}}', 'ROW': '{0, 0, 4096, 0}'}),
    ('standard outputs', STANDARD % 'TEXCOORD0', [],
     {'VIEWPORT_SCALE': '0', 'VIEWPORT_MOVE': '1', 'UNI_QW': '2', 'REGS': '0x512ull'}),
]
ERRORS = [
    ('a buffer too small', CARRIED, ['--buffer', '3'], 'the buffer of 3 quadwords has no room for a batch'),
    ('indexed, carried', CARRIED, ['--indexed', '16'], 'values that go from vertex to vertex'),
    ('indexed, a buffer size', PLAIN, ['--indexed', '16', '--buffer', '256'], 'no buffer size'),
    ('indexed, too many', PLAIN, ['--indexed', '130'], 'too many for byte indices'),
    ('a float field value', ST % ('float3 uv', 'V2_32_F1'), [], 'a field value needs an integer vector'),
    ('two values of a field', TWO, [], 'field z has another value in another input'),
    ('a second texture', STANDARD % 'TEXCOORD1', [], 'writes COLOR0 and TEXCOORD0 beside it'),
    ('clipping without SV_Position', PLAIN, ['--clip'], 'only a program with SV_Position'),
]


def run(src, options):
    hlsl, out = os.path.join(OUT, 'shade.hlsl'), os.path.join(OUT, 'shade')
    with open(hlsl, 'w') as f:
        f.write('#include "vu.hlsli"\n' + src)
    return subprocess.run([os.path.join(SDK, 'tools', 'vushell.py'), '--llvm', LLVM,
                           '-I' + os.path.join(SDK, 'ee', 'include'), *options, hlsl, '-o', out],
                          capture_output=True, text=True), out + '.gen.h'


os.makedirs(OUT, exist_ok=True)
bad = 0


def fail(what, text):
    global bad
    bad += 1
    print(f'vushell: {what}: {text}')


for what, src, options, want in LAYOUTS:
    r, header = run(src, options)
    if r.returncode:
        fail(what, r.stderr)
        continue
    with open(header) as f:
        got = {k: re.sub(r'\s*/\*.*', '', v) for k, v in re.findall(r'#define VU_SHADE_(\w+) (.*)', f.read())}
    for k, v in want.items():
        if got.get(k) != v:
            fail(what, f'{k} is {got.get(k)}, not {v}')
for what, src, options, want in ERRORS:
    r, _ = run(src, options)
    if not r.returncode or want not in ' '.join(r.stderr.split()):
        fail(what, f'no error "{want}": {r.stderr or "it compiles"}')
print(f'vushell: {len(LAYOUTS)} layouts, {len(ERRORS)} errors: ' + (f'{bad} wrong' if bad else 'ok'))
sys.exit(bad != 0)
