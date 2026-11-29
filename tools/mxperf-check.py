#!/usr/bin/env python3
"""Check a sampling profiler file (<mx/perf.h>, kernel version 54) against its ELF:
the header, the process record (its build-id against the ELF's), and how many samples
fall in each of the functions named.

  mxperf-check.py <prog.perf> <prog.elf> [function ...]

Prints the header, then per function the samples in it (by symbol range from the ELF's
symbol table, read with llvm-nm). Exit status 0 when the file is well formed, the build-id
matches, and (with functions named) the first function has most of the samples of the
profiled process. The full tool (report, annotate, profgen) is mxperf.py."""

import os
import struct
import subprocess
import sys

HDR = struct.Struct("<8s4I4I I I II I I I I QQ 20s I I 3I")
PROC = struct.Struct("<BBH3I20s60s")
SAMPLE = struct.Struct("<4I")


def nm(elf):
    llvm = os.environ.get("LLVM", os.path.join(os.path.dirname(__file__), "../../../build/toolchain/llvm/feature/bin"))
    out = subprocess.run([os.path.join(llvm, "llvm-nm"), "-n", "-S", elf], capture_output=True, text=True).stdout
    syms = {}
    for line in out.splitlines():
        f = line.split()
        if len(f) == 4:
            syms[f[3]] = (int(f[0], 16), int(f[1], 16))
    return syms


def build_id(elf):
    llvm = os.environ.get("LLVM", os.path.join(os.path.dirname(__file__), "../../../build/toolchain/llvm/feature/bin"))
    out = subprocess.run([os.path.join(llvm, "llvm-readelf"), "-n", elf], capture_output=True, text=True).stdout
    for line in out.splitlines():
        if "Build ID:" in line:
            return bytes.fromhex(line.split("Build ID:")[1].strip())
    return bytes(20)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 64
    data = open(sys.argv[1], "rb").read()
    h = HDR.unpack_from(data, 0)
    (magic, version, header_size, record_size, proc_size, e0, p0, e1, p1, flags, nrec, d0, d1, other,
     hz, kver, nprocs, c0, c1, kid, mask, buf, _r0, _r1, _r2) = h
    ok = magic == b"MXPERF1\0" and version == 1 and header_size == 128 and record_size == 16 and proc_size == 96
    print(f"{sys.argv[1]}: {'ok' if ok else 'BAD HEADER'} kernel {kver}, PCR0 event {e0}/{p0}, PCR1 event {e1}/{p1}, "
          f"flags {flags:#x}, {nrec} samples, dropped {d0}+{d1}, other {other}, "
          f"{(c1 - c0) / hz:.3f} s, jitter mask {mask:#x}, ring {buf >> 10} KiB")
    off = header_size
    procs = []
    for _ in range(nprocs):
        asid, pid, pflags, lo, hi, fast, bid, path = PROC.unpack_from(data, off)
        procs.append((asid, pid, pflags, bid, path.split(b"\0")[0].decode(errors="replace")))
        print(f"  process {pid} ASID {asid} flags {pflags} core {lo:#x}-{hi:#x} fast {fast:#x} "
              f"build-id {bid.hex()} {procs[-1][4]}")
        off += proc_size
    want = build_id(sys.argv[2])
    if procs and procs[0][3] != want:
        print(f"  build-id of {sys.argv[2]} is {want.hex()}: not this program's")
        ok = False
    samples = [SAMPLE.unpack_from(data, off + 16 * i) for i in range(nrec)]
    if len(data) < off + 16 * nrec:
        print("  the file is short")
        ok = False
    syms = nm(sys.argv[2])
    counts = {}
    for name in sys.argv[3:]:
        a, size = syms.get(name, (0, 0))
        counts[name] = sum(1 for s in samples if a <= s[0] < a + size)
    mine = [s for s in samples if procs and (s[2] & 0xFF) == procs[0][0]]
    for name, n in counts.items():
        print(f"  {name}: {n} of {len(mine)} samples")
    if sys.argv[3:]:
        first = counts[sys.argv[3]]
        if not mine or first * 2 < len(mine):
            ok = False
    return 0 if ok else 1


sys.exit(main())
