#!/usr/bin/env python3
"""Writes the program around a vertex shader: from x.hlsl, with an
[shader("vertex")] function as for a GPU or with GIF registers as outputs, the
compute program over VU data memory x.gen.hlsl that calls it for each vertex of
a batch (ee/include/vu_batch.hlsli), and compiles it.

  vushell.py --llvm DIR [options] x.hlsl -o OUT/x

writes OUT/x.gen.hlsl, OUT/x.vu.ll (for llc) and OUT/x.gen.h (the layout for the
EE, the macros of MX_VU_SHADER). The shader's inputs, outputs and statics come
from clang's syntax tree, the uniforms' places from the compiler's header.
"""
import argparse
import math
import os
import re
import subprocess
import sys

FORMATS = {'s_32': (0x0, 4), 's_16': (0x1, 2), 's_8': (0x2, 1), 'v2_32': (0x4, 8), 'v2_16': (0x5, 4),
           'v2_8': (0x6, 2), 'v3_32': (0x8, 12), 'v3_16': (0x9, 6), 'v3_8': (0xA, 3),
           'v4_32': (0xC, 16), 'v4_16': (0xD, 8), 'v4_8': (0xE, 4), 'v4_5': (0xF, 2)}
GIF = {'RGBAQ': 0x1, 'ST': 0x2, 'UV': 0x3, 'XYZF2': 0x4, 'XYZ2': 0x5, 'FOG': 0xA, 'XYZF3': 0xC, 'XYZ3': 0xD}
SUFFIX = re.compile(r'_(S|V2|V3|V4)_(32|16|8|5)(U?)(?:_F([0-9]+))?$', re.I)
CLIP_QW = 44  # the clipper's memory (vu::clip_batch)


def die(msg):
    sys.exit('vushell.py: ' + msg)


class Field:
    """A field of the shader's input or output struct."""

    def __init__(self, name, spelled, canonical, sem, index):
        self.name, self.spelled = name, spelled
        m = re.match(r'vector<(.+), (\d)>$', canonical)
        self.scalar, self.n = (m.group(1), int(m.group(2))) if m else (canonical, 1)
        self.scalar = {'uint': 'unsigned int'}.get(self.scalar, self.scalar)
        if self.scalar not in ('float', 'int', 'unsigned int'):
            die(f'{name}: {canonical} is not a float, int or uint, or a vector of them')
        self.sem, self.full = sem.upper(), (sem + str(index)).upper()

    @property
    def swizzle(self):
        return '.' + 'xyzw'[:self.n] if self.n < 4 else ''


def types(line):
    """(spelled, canonical) of the last type on an AST line."""
    m = re.findall(r"'([^']*)'(?::'([^']*)')?", line)
    return m[-1][0], (m[-1][1] or m[-1][0])


def read_ast(cmd, src):
    text = subprocess.run(cmd + ['-ast-dump', src], capture_output=True, text=True)
    if text.returncode:
        sys.exit(text.stderr)
    global gather_adc
    gather_adc = bool(re.search(r"DeclRefExpr .*'clipped_triangle'", text.stdout))
    lines = [re.sub(r' 0x[0-9a-f]+', '', l) for l in text.stdout.splitlines()]
    depth = lambda l: re.match(r'[|` -]*', l).end() // 2
    structs, statics, entry, cur = {}, [], None, None
    field = None
    for i, l in enumerate(lines):
        d, body = depth(l), l.lstrip('|` -')
        if d == 1:
            cur = field = None
            if m := re.match(r'CXXRecordDecl .* struct (\w+) definition', body):
                cur = structs[m.group(1)] = []
            elif body.startswith('FunctionDecl '):
                cur = ('fn', re.search(r" (\w+) '", body), types(body)[0], [])
            elif body.startswith('VarDecl ') and ' static' in body and 'hlsl_private const' not in body:
                m = re.search(r" (\w+) '", body)
                statics.append((m.group(1), types(body)[0].replace('hlsl_private ', '')))
        elif isinstance(cur, list):
            if d == 2 and body.startswith('FieldDecl '):
                m = re.search(r" (\w+) '", body)
                field = (m.group(1),) + types(body)
            elif d == 3 and field and (m := re.match(r'HLSLParsedSemanticAttr .*"(\w+)" (\d+)', body)):
                cur.append(Field(*field, m.group(1), m.group(2)))
        elif isinstance(cur, tuple):
            if d == 2 and body.startswith('ParmVarDecl '):
                cur[3].append(types(body)[0])
            elif d == 2 and re.match(r'HLSLShaderAttr .* Vertex', body):
                if entry:
                    die('one vertex shader per file')
                entry = cur
            elif body.startswith('VarDecl ') and re.search(r"' static", body) and "'const " not in body \
                    and 'hlsl_private const' not in body:
                die('a static variable in a function: declare it outside')
    if not entry:
        die(f'{src}: no [shader("vertex")] function')
    name, sig, params = entry[1].group(1), entry[2], entry[3]
    out = sig.split(' (')[0]
    if len(params) != 1 or params[0] not in structs or out not in structs:
        die(f'{name}: a vertex shader for the VU takes one struct and returns one')
    return name, params[0], structs[params[0]], out, structs[out], statics


class Inputs:
    def __init__(self, fields):
        self.slots, self.vertex_id = [], []
        self.row, rowset = [0] * 4, set()
        for f in fields:
            if f.full.startswith('SV_VERTEXID'):
                self.vertex_id.append(f)
                continue
            m = SUFFIX.search(f.full) or SUFFIX.search(f.sem)
            f.fill = f.rowfill = 0
            if m:
                key, f.unsigned, n = f'{m.group(1)}_{m.group(2)}'.lower(), bool(m.group(3)), m.group(1)[1:]
                base = f.full if SUFFIX.search(f.full) else f.sem
                f.label = base[:SUFFIX.search(base).start()]
                n = int(n or 1)
            else:
                n = f.n
                key, f.unsigned = ('s' if n == 1 else f'v{n}') + '_32', False
                f.label, m = f.sem.rstrip('0123456789'), None
            if key not in FORMATS:
                die(f'{f.name}: no UNPACK format {key}')
            f.key, (f.code, f.bytes) = key, FORMATS[key]
            missing = [i for i in range(n, f.n)]
            if m and m.group(4):
                if f.scalar == 'float' or not missing or n == 1:
                    die(f'{f.name}: a field value needs an integer vector with more fields than its format')
                v = int(m.group(4))
                for i in missing:
                    if i in rowset and self.row[i] != v:
                        die(f'{f.name}: field {"xyzw"[i]} has another value in another input')
                    self.row[i], f.rowfill = v, f.rowfill | 1 << i
                    rowset.add(i)
            elif f.scalar == 'float' and key.endswith('_32') and n > 1:
                f.fill = sum(1 << i for i in missing)
            self.slots.append(f)

    @staticmethod
    def stmask(f):
        """STMASK's 2 bits a field, for each of the 4 write cycles."""
        if not f.fill and not f.rowfill:
            return 0
        m = sum((2 if f.fill >> i & 1 else 1 if f.rowfill >> i & 1 else 0) << 2 * i for i in range(4))
        return m * 0x01010101


class Outputs:
    def __init__(self, fields):
        self.position = next((f for f in fields if f.full.startswith('SV_POSITION')), None)
        self.colour = self.tex = None
        self.regs, self.fields = [], fields
        if self.position:
            for f in fields:
                if f is self.position:
                    continue
                if f.full == 'COLOR0' and f.n >= 3 and f.scalar == 'float':
                    self.colour = f
                elif f.full == 'TEXCOORD0' and f.scalar == 'float':
                    self.tex = f
                else:
                    die(f'{f.name}: a program with SV_Position writes COLOR0 and TEXCOORD0 beside it, floats')
            self.regs = (['ST'] if self.tex else []) + (['RGBAQ'] if self.colour or self.tex else []) + ['XYZ2']
            return
        for f in fields:
            m = re.match(r'GIF_([A-Z]+[23]?)(?:_\w+)?$', f.full) if f.sem != 'GIF_' else None
            reg = next((r for r in ((m.group(1),) if m else ()) if r in GIF), None)
            if not reg:
                m = re.match(r'GIF_([A-Z]+[23]?)', f.sem)
                reg = m.group(1) if m and m.group(1) in GIF else None
            if not reg:
                die(f'{f.name}: {f.full} is not SV_Position or a GIF register')
            f.reg = reg
            self.regs.append(reg)


class Layout:
    """The places in VU data memory, in quadwords, of a double buffered program."""

    def __init__(self, a, inp, out, uni, const):
        nin, nout = len(inp.slots), len(out.regs)
        self.uni, self.const, self.nctx = uni, const, a.contexts
        self.align = max([16 // math.gcd(16, f.bytes) for f in inp.slots] + [1])
        self.in_at = 1
        if a.indexed:
            return self.indexed(a, nin, nout)
        self.const_at = 1024 - a.spill - const
        self.ctx_qw = 1 + uni + (1 if a.clip else 0)
        self.work = self.const_at - CLIP_QW
        self.empty = self.work - 1
        self.ctx_at = (self.empty if a.clip else self.const_at) - a.contexts * self.ctx_qw
        self.buf = a.buffer or self.ctx_at // 2
        self.max_n = max(0, (self.buf - 2 - (self.align - 1) * nin) // (nin + nout))
        self.out_at = self.in_at + (self.max_n + self.align - 1) * nin
        if 2 * self.buf > self.ctx_at or self.max_n < self.align or self.out_at > 1023:
            die(f'the buffer of {self.buf} quadwords has no room for a batch')

    def indexed(self, a, nin, nout):
        """Each of the two buffers: counts, vertices, indices (four to a quadword).
        Above them, shared: the one GIF packet, an empty GIF tag, the contexts and
        the table of the shaded vertices."""
        n = self.max_n = a.indexed
        self.const_at = 1024 - a.spill - self.const
        self.ctx_qw = 1 + self.uni
        self.idx_at = self.in_at + (n + self.align - 1) * nin
        self.tab_at = self.const_at - n * nout
        self.ctx_at = self.tab_at - a.contexts * self.ctx_qw
        self.empty = self.ctx_at - 1
        self.max_i = max(0, (self.empty - 1 - 2 * self.idx_at) // (8 + 16 * nout) * 16)
        self.buf = self.idx_at + self.max_i // 4
        self.out_at = 2 * self.buf
        if self.max_i < 16 or self.out_at + 1 + self.max_i * nout > self.empty:
            die(f'VU1 data memory has no room for batches of {n} indexed vertices')
        if (n - 1) * nout > 255:
            die(f'{n} vertices of {nout} outputs are too many for byte indices')


def fetch(f, at):
    m = f'vu_in[{at}]'
    if f.scalar == 'float':
        return m + f.swizzle
    if f.scalar == 'int':
        return f'asint({m}){f.swizzle}'
    # 8 and 16 bits: never negative, and converted as a signed integer
    return f'vu::small(asuint({m})){f.swizzle}' if not f.key.endswith('_32') else f'asuint({m}){f.swizzle}'


def value(f):
    """An output as the shader gives it, as the fields of a quadword."""
    v = f'r.{f.name}'
    if f.scalar == 'float' and f.reg == 'ST' and f.n == 4:
        return f'vu::any_w({v})'
    return v if f.scalar == 'float' else f'asfloat({v})'


def plus(a, n):
    return f'{a} + {n}' if n else a


def gather(out):
    """The packet: the table's registers of each index."""
    nout = len(out.regs)
    adc = max((k for k, r in enumerate(out.regs) if r.startswith('XYZ')), default=0) if gather_adc else -1
    w = ['        // the packet: for each index its vertex in the table',
         '        uint nq = vu::begin_packet(top, vu_OUT, vu_EMPTY);',
         '        uint idx = top + vu_IDX, pkt = vu_OUT + 1;']
    if adc >= 0:
        w += ['        // no triangle ends at an index when it or one of the two before is outside',
              '        uint last = 0, before = 0;']
    w += [f'        for (uint k = 0; k < nq; ++k, idx += 1, pkt += {4 * nout}) {{']
    for i in range(4):
        w += [f'            uint {"abcd"[i]} = vu_TABLE + asuint(vu_in[idx].{"xyzw"[i]});']
        for k in range(nout):
            w += [f'            vu_out[{plus("pkt", i * nout + k)}] = vu_table[{plus("abcd"[i], k)}];']
        if adc >= 0:
            at = 'abcd'[i]
            w += [f'            uint {at}w = asuint(vu_table[{plus(at, adc)}].w) & 0x8000;',
                  f'            vu_out[{plus("pkt", i * nout + adc)}].w = asfloat({at}w | last | before);',
                  f'            before = last, last = {at}w;']
    return w + ['        }']


def program(a, src, name, tin, inp, tout, out, statics, lay):
    nin, nout, std = len(inp.slots), len(out.regs), out.position
    w = []
    w += [f'// Written by tools/vushell.py from {os.path.basename(src)}: the program that runs it on VU1. A',
          '// copy of this file is a start for a program of your own.',
          *(['#define VU_INDEXED'] if a.indexed else []),
          f'#include "{os.path.basename(src)}"', '#include "vu_batch.hlsli"', '']
    if std:
        w += ['// after the uniforms of the shader (mx_shader_viewport)',
              'cbuffer vu_viewport { float4 viewport_scale, viewport_move; };', '']
    regs = ' '.join(out.regs)
    if a.indexed:
        w += ['// VU data memory, in quadwords; IN and IDX: in each of the two buffers',
              f'static const uint vu_IN = {lay.in_at};      // the vertices, {nin} quadwords each',
              f'static const uint vu_IDX = {lay.idx_at};    // the indices, four in each: a vertex times {nout}',
              f'static const uint vu_OUT = {lay.out_at};    // the GIF tag, then {regs} of each index',
              f'static const uint vu_EMPTY = {lay.empty};  // an empty GIF tag',
              f'static const uint vu_TABLE = {lay.tab_at};  // {regs} of each vertex']
    else:
        w += ['// VU data memory, in quadwords; IN and OUT: in each of the two buffers',
              f'static const uint vu_IN = {lay.in_at};     // the vertices, {nin} quadwords each',
              f'static const uint vu_OUT = {lay.out_at};  // the GIF tag, then {regs} of each vertex']
    if a.clip:
        w += [f'static const uint vu_EMPTY = {lay.empty}; // an empty GIF tag',
              f'static const uint vu_WORK = {lay.work};  // the clipper\'s memory']
    w += ['', f'{tin} vu_fetch(uint at, uint i) {{', f'    {tin} v;']
    slots = iter(range(nin))
    for f in inp.slots:
        w += [f'    v.{f.name} = {fetch(f, plus("at", next(slots)))};']
    for f in inp.vertex_id:
        w += [f'    v.{f.name} = i;']
    w += ['    return v;', '}']

    for clip in ([False, True] if a.clip else [False]):
        w += ['']
        if a.clip:
            w += ['// with triangles across the guard band or the depth range cut' if clip
                  else '// for what lies inside the guard band and the depth range']
        w += ['[shader("compute")]', '[numthreads(1, 1, 1)]', f'void {name}_run{"_clip" if clip else ""}() {{',
              '    // the draw\'s context: its GIF tag, then the uniforms',
              '    vu::uniforms_at(vu::xitop() + 1);']
        if clip:
            w += ['    float3 cs = vu::clip_scale(viewport_scale), cm = vu::clip_move(viewport_scale, viewport_move);']
        for s, t in statics:
            w += [f'    {t} {s}_first = {s};']
        if a.indexed:
            w += ['    vu::empty_tag(vu_EMPTY);', '    for (;;) {',
                  '        uint top = vu::xtop(), n = asuint(vu_mem[top].x);']
        else:
            w += ['    for (;;) {', '        uint top = vu::xtop(), n = vu::begin_batch(top, top + vu_OUT);']
        for s, t in statics:
            w += [f'        {s} = {s}_first;']
        if clip:
            w += ['        uint cut = 0;']
        to = 'vu_table' if a.indexed else 'vu_out'
        w += [f'        uint in_ = top + vu_IN, out_ = {"vu_TABLE" if a.indexed else "top + vu_OUT + 1"};',
              f'        for (uint i = 0; i < n; ++i, in_ += {nin}, out_ += {nout}) {{',
              f'            {tout} r = {name}(vu_fetch(in_, i));']
        k = 0
        if std:
            w += [f'            float4 p = vu::viewport(r.{std.name}, viewport_scale, viewport_move);',
                  '            float q = rcp(p.w);']
            if out.tex:
                t = f'r.{out.tex.name}'
                t = t + ('.xy' if out.tex.n > 2 else '') if out.tex.n >= 2 else f'float2({t}, 0)'
                w += [f'            {to}[{plus("out_", k)}] = vu::gif_st({t}, q);']
                k += 1
            if out.colour or out.tex:
                c = '(float4)1' if not out.colour else f'r.{out.colour.name}'
                if out.colour and out.colour.n == 3:
                    c = f'float4({c}, 1)'
                w += [f'            {to}[{plus("out_", k)}] = vu::gif_colour({c}, vu::{"TEXTURED" if out.tex else "PLAIN"});']
                k += 1
            if not clip:
                w += [f'            {to}[{plus("out_", k)}] = asfloat(vu::screen(p, q));']
            else:
                w += ['            // no triangle ends at this vertex when one of its three is outside',
                      '            vu::clip(p.xyz * cs + cm * p.w, p.w);',
                      '            uint outside = vu::clipped(0x3FFFF);',
                      '            cut |= outside;',
                      '            int4 xyz = vu::screen(p, q);',
                      '            xyz.w = vu::adc(outside);',
                      '            vu_in[in_] = p; // for the clipper',
                      f'            vu_out[{plus("out_", k)}] = asfloat(xyz);']
        else:
            # all of them first: the loop's loads then stay in front of its stores
            for k, f in enumerate(out.fields):
                w += [f'            {"float" + (str(f.n) if f.n > 1 else "")} {f.reg.lower()}_{k} = {value(f)};']
            for k, f in enumerate(out.fields):
                w += [f'            {to}[{plus("out_", k)}]{f.swizzle} = {f.reg.lower()}_{k};']
        w += ['        }']
        if a.indexed:
            w += gather(out)
        w += [f'        vu::xgkick({"vu_OUT" if a.indexed else "top + vu_OUT"});']
        if clip:
            mask = (1 if out.tex else 0) | (2 if len(out.regs) > (2 if out.tex else 1) else 0)
            w += ['        if (cut != 0) {', '            uint ctx = vu::xitop();',
                  f'            vu::clip_batch(n, top + vu_OUT + 1, {nout}, top + vu_IN, {nin}, {mask}, ctx, '
                  f'ctx + {1 + lay.uni},', f'                           ctx + {lay.uni - 1}, vu_WORK, vu_EMPTY);',
                  '        }']
        w += ['        vu::yield();', '    }', '}']
    return '\n'.join(w) + '\n'


def header(a, name, inp, out, lay, compiled):
    P, up = a.prefix + name.upper() + '_', name.upper()
    prog = f'{a.prefix}{up}_RUN_'
    body = compiled.split(f'/* compute program {name}_run_clip:')[0]
    first = body.index(f'#define {prog}UNI_QW')
    h = [f'/* vertex program {name}: VU data memory layout, in quadwords */']
    h += body[:first].splitlines()[1:]
    D = lambda k, v, c='': h.append(f'#define {P}{k} {v}' + (f'  /* {c} */' if c else ''))
    D('ENTRY', 0, 'micro address, 64-bit units; MSCAL (ITOP = the context) for the first batch of a draw, '
      'MSCNT for the others')
    D('BUF_QW', lay.buf, 'double buffer size')
    D('UNI_QW', lay.uni, "uniforms, after the context's GIF tag")
    D('CTX_AT', lay.ctx_at, 'the contexts: GIF tag (NLOOP 0), uniforms')
    D('CTX_QW', lay.ctx_qw, 'per context')
    D('NCTX', lay.nctx, 'contexts (1: a FLUSHE before writing it)')
    D('ITEM_QW', len(inp.slots), 'quadwords per vertex in')
    if a.clip:
        D('CLIP_ENTRY', 2, 'the variant that clips; ENTRY does not')
        D('CLIP_TAG', 1 + lay.uni, 'in the context: the GIF tag of one triangle')
        D('EMPTY_AT', lay.empty, 'an empty GIF tag, written by the program')
    D('OUT_QW', len(out.regs), 'GIF registers per vertex')
    D('MAX_N', lay.max_n, 'vertices per batch')
    D('ALIGN', lay.align, 'batches start at multiples of it')
    D('COUNTS', 0, 'x vertices, z index quadwords, w indices')
    D('IN_AT', lay.in_at, 'first item')
    D('OUT_AT', lay.out_at, 'the output GIF tag' + (', one for both buffers' if a.indexed else ''))
    if a.indexed:
        D('INDEXED', 1)
        D('EMPTY_AT', lay.empty, 'the empty GIF tag')
        D('MAX_I', lay.max_i, 'indices per batch, a multiple of 16')
        D('TAB_AT', lay.tab_at, 'the outputs of the vertices')
        D('IDX_AT', lay.idx_at, 'the indices, V4-8U, each vertex * OUT_QW')
    D('NREG', len(out.regs))
    D('REGS', '0x%xull' % sum(GIF[r] << 4 * k for k, r in enumerate(out.regs)), 'GIF register list')
    D('NIN', len(inp.slots))
    for k, f in enumerate(inp.slots):
        kind = f.key.replace('s_', 's') + ('u' if f.unsigned else '')
        if f.rowfill:
            kind += '_f%d' % next(inp.row[i] for i in range(4) if f.rowfill >> i & 1)
        D('IN_' + f.label, k, f'{kind}, {f.bytes} bytes')
    D('INPUTS', '{' + ', '.join('{0x%x, %d, %d, 0x%x}' % (f.code, f.unsigned, f.bytes, inp.stmask(f))
                                for f in inp.slots) + '}',
      'UNPACK format, unsigned, bytes, STMASK (fields 1.0 from COL, values from ROW)')
    D('ROW', '{' + ', '.join(map(str, inp.row)) + '}', 'ROW of the masked UNPACKs')
    if (i := body.find(f'#define {prog}CONST_AT')) >= 0:
        h += body[i:].rstrip().splitlines()
    else:
        D('CONST_AT', lay.const_at, 'the constant tables: CONST_QW quadwords from CONST, written before the '
          'program runs')
        D('CONST_QW', 0)
        D('CONST', '((const unsigned int *)0)')
        if a.spill:
            D('SPILL_QW', a.spill, 'at the top of data memory')
    return ('\n'.join(h) + '\n').replace(prog, P).replace(prog.lower(), P.lower())


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('src')
    p.add_argument('-o', required=True, help='the outputs, without their suffix')
    p.add_argument('--llvm', required=True, help="LLVM's bin directory")
    p.add_argument('-I', action='append', default=[])
    p.add_argument('--clip', action='store_true', help='also the variant that clips (standard outputs)')
    p.add_argument('--indexed', type=int, default=0, metavar='N', help='the indexed program, N vertices a batch')
    p.add_argument('--spill', type=int, default=0, help='quadwords for spills')
    p.add_argument('--buffer', type=int, default=0, help='quadwords of a buffer')
    p.add_argument('--contexts', type=int, default=2, choices=(1, 2))
    p.add_argument('--prefix', default='VU_')
    a = p.parse_args()
    clang = [a.llvm + '/clang', '-cc1', '-triple', 'spirv-unknown-vulkan1.3-library', '-x', 'hlsl', '-O2',
             '-finclude-default-header', '-Wno-deprecated-builtins', '-I' + (os.path.dirname(a.src) or '.')]
    clang += ['-I' + i for i in a.I]
    name, tin, fin, tout, fout, statics = read_ast(clang, a.src)
    inp, out = Inputs(fin), Outputs(fout)
    if a.clip and not out.position:
        die(f'{name}: only a program with SV_Position has a variant that clips')
    if a.indexed and (a.clip or a.buffer or statics):
        die(f'{name}: an indexed program has no variant that clips, no buffer size and no values that go '
            'from vertex to vertex')
    gen, ll = a.o + '.gen.hlsl', a.o + '.vu.ll'

    # The layout needs the sizes of the uniforms and of the constant tables,
    # which the compiler gives: a first guess, then the program itself.
    uni, const = 6 if out.position else 4, 0
    for _ in range(3):
        lay = Layout(a, inp, out, uni, const)
        with open(gen, 'w') as f:
            f.write(program(a, a.src, name, tin, inp, tout, out, statics, lay))
        ir = subprocess.run(clang + ['-emit-llvm', gen, '-o', '-'], capture_output=True)
        sys.stderr.buffer.write(ir.stderr)
        if ir.returncode:
            sys.exit(ir.returncode)
        r = subprocess.run([a.llvm + '/opt', '-mtriple=vu', '-O2', '-vu-cpu=vu1', f'-vu-spill-qw={a.spill}',
                            f'-vu-header-prefix={a.prefix}', '-S', '-o', ll], input=ir.stdout)
        if r.returncode:
            sys.exit(r.returncode)
        with open(ll) as f:
            text = f.read()
        m = re.search(r'^@vu\.header = .* c"(.*?)", section', text, re.M)
        compiled = re.sub(r'\\([0-9A-F]{2})', lambda x: chr(int(x.group(1), 16)), m.group(1))
        get = lambda k: int((re.search(rf'_RUN_{k} (\d+)', compiled) or [0, 0])[1])
        got = get('UNI_QW'), get('CONST_QW')
        if got == (uni, const):
            break
        uni, const = got
    else:
        die('the layout does not settle')
    with open(a.o + '.gen.h', 'w') as f:
        f.write(header(a, name, inp, out, lay, compiled) + '\n')


main()
