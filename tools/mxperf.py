#!/usr/bin/env python3
"""Read the kernel's sampling profiles (<name>.perf, <mx/perf.h>).

The kernel samples a program on the EE core's performance counters (PCR0,
PCR1) and writes host:<name>.perf when it ends. This turns that file into
reports and into a sample profile for clang:

  tools/mxperf.py info     <perf>
  tools/mxperf.py report   <perf> [--lines] [--icache] [--top N]
  tools/mxperf.py annotate <perf> <function>
  tools/mxperf.py profgen  <perf> -o <out.prof> [--counter 0|1]

The ELF of each process is the path it was started with (host: is the
current directory, or --host-root); --elf <file> names the profiled program's
ELF, --kernel the kernel's (default: build/apps/mxos/mxkernel.elf, or the PCSX2
build's build/apps/mxos-emu/mxkernel.elf when its build-id matches). The
build-id in the file is checked against the ELF's. Function names come from
the symbol table; source lines need -g (or -gline-tables-only).

profgen writes the text sample profile that clang reads with
-fprofile-sample-use=<out.prof>. Build the profiled program with
-gline-tables-only -fdebug-info-for-profiling. The samples have no branch
records, so the profile has body counts only: no call targets, and a
function's head count is estimated from its entry line.
"""

import argparse
import bisect
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

PS2MAX = Path(__file__).resolve().parents[3]

MAGIC = b"MXPERF1\0"
HEADER = struct.Struct("<8s IIII IIII I I II I I I I QQ 20s I I 12x")
PROC = struct.Struct("<BBH III 20s 60s")
SAMPLE = struct.Struct("<IIII")

F_USER, F_KERNEL, F_EXL, F_ALL, F_JITTER, F_RA = 1, 2, 4, 8, 16, 32
FLAG_NAMES = [(F_USER, "u"), (F_KERNEL, "k"), (F_EXL, "exl"), (F_ALL, "all"),
              (F_JITTER, "jitter"), (F_RA, "ra")]

# Events per counter (EE Core User's Manual, the performance counter).
EVENTS = [
    {1: "cycles", 4: "BTAC miss", 5: "ITLB miss", 6: "I-cache miss",
     12: "instructions", 16: "none"},
    {1: "cycles", 3: "branch mispredict", 4: "TLB miss", 5: "DTLB miss",
     6: "D-cache miss", 16: "none"},
]

I_BD, I_USER, I_EXL, I_KERNEL = 1 << 11, 1 << 9, 1 << 10, 1 << 12
ICACHE_LINE = 64


def tool(name):
    """Return the path of an LLVM tool, preferring our own LLVM build."""
    candidates = []
    if os.environ.get("LLVM"):
        candidates.append(os.path.join(os.environ["LLVM"], name))
    candidates.append(str(PS2MAX / "build/toolchain/llvm/feature/bin" / name))
    for c in candidates:
        if os.access(c, os.X_OK):
            return c
    found = shutil.which(name)
    if not found:
        sys.exit("mxperf: %s not found (set LLVM to the LLVM bin directory)" % name)
    return found


class Proc:
    def __init__(self, raw):
        (self.asid, self.pid, self.flags, self.core_lo, self.core_hi, self.fast_lo,
         self.build_id, path) = raw
        self.path = path.split(b"\0", 1)[0].decode(errors="replace")
        self.profiled = bool(self.flags & 1)
        self.elf = None

    def part(self, pc):
        """Which part of the program an address is in: core, fast or VM."""
        if self.core_lo <= pc < self.fast_lo:
            return "core"
        if self.fast_lo <= pc < self.core_hi:
            return "fast"
        return "vm"


class Perf:
    """A parsed .perf file."""

    def __init__(self, path):
        data = Path(path).read_bytes()
        if len(data) < HEADER.size or data[:8] != MAGIC:
            sys.exit("mxperf: %s: not a perf file (no MXPERF1)" % path)
        (_, self.version, header_size, record_size, proc_size,
         self.event0, self.period0, self.event1, self.period1, self.flags,
         nrecords, dropped0, dropped1, self.other, self.cpu_hz, self.kernel_version,
         nprocs, self.count_start, self.count_stop, self.kernel_build_id,
         self.jitter_mask, self.buf_bytes) = HEADER.unpack_from(data)
        if self.version != 1:
            sys.exit("mxperf: %s: version %d, this tool reads 1" % (path, self.version))
        if record_size < SAMPLE.size or proc_size < PROC.size:
            sys.exit("mxperf: %s: records too small" % path)
        self.dropped = (dropped0, dropped1)
        off = header_size
        self.procs = []
        for _ in range(nprocs):
            self.procs.append(Proc(PROC.unpack_from(data, off)))
            off += proc_size
        need = off + nrecords * record_size
        if len(data) < need:
            print("mxperf: %s: cut off, %d of %d samples" %
                  (path, (len(data) - off) // record_size, nrecords), file=sys.stderr)
            nrecords = (len(data) - off) // record_size
        self.samples = [SAMPLE.unpack_from(data, off + i * record_size)
                        for i in range(nrecords)]
        self.by_asid = {p.asid: p for p in self.procs}

    def event(self, counter):
        e = (self.event0, self.event1)[counter]
        return EVENTS[counter].get(e, "event %d" % e)

    def period(self, counter):
        return (self.period0, self.period1)[counter]

    def active(self):
        """The counters that count something."""
        return [c for c in (0, 1) if (self.event0, self.event1)[c] != 16]

    def profiled(self):
        for p in self.procs:
            if p.profiled:
                return p
        return self.procs[0] if self.procs else None


def flag_text(flags):
    return ",".join(n for f, n in FLAG_NAMES if flags & f) or "-"


def build_id_of(elf):
    """Return the GNU build-id of an ELF32 little-endian file, or None."""
    try:
        data = Path(elf).read_bytes()
    except OSError:
        return None
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        return None
    # The notes: PT_NOTE segments, and SHT_NOTE sections (a linker script can
    # leave the note out of the segments).
    notes = []
    phoff, shoff = struct.unpack_from("<II", data, 28)
    phentsize, phnum, shentsize, shnum = struct.unpack_from("<HHHH", data, 42)
    for i in range(phnum):
        p_type, p_offset, _, _, p_filesz = struct.unpack_from("<IIIII", data, phoff + i * phentsize)
        if p_type == 4:  # PT_NOTE
            notes.append((p_offset, p_filesz))
    for i in range(shnum if shoff else 0):
        _, sh_type, _, _, sh_offset, sh_size = struct.unpack_from("<IIIIII", data, shoff + i * shentsize)
        if sh_type == 7:  # SHT_NOTE
            notes.append((sh_offset, sh_size))
    for offset, size in notes:
        pos, end = offset, offset + size
        while pos + 12 <= end:
            namesz, descsz, ntype = struct.unpack_from("<III", data, pos)
            name = data[pos + 12:pos + 12 + namesz]
            desc_at = pos + 12 + ((namesz + 3) & ~3)
            if ntype == 3 and name.rstrip(b"\0") == b"GNU":
                return data[desc_at:desc_at + descsz]
            pos = desc_at + ((descsz + 3) & ~3)
    return None


def check_build_id(elf, want, what, fatal=True):
    """Stop (or warn) when the ELF is not the one that ran (both build-ids known)."""
    if not any(want):
        return
    have = build_id_of(elf)
    if have is None:
        print("mxperf: %s: no build-id, cannot check it is the %s that ran" % (elf, what),
              file=sys.stderr)
    elif have[:20] != want:
        msg = ("mxperf: %s is not the %s that ran (build-id %s, the profile has %s)"
               % (elf, what, have.hex(), want.hex()))
        if fatal:
            sys.exit(msg)
        print(msg + ": its function names can be wrong", file=sys.stderr)


def find_elves(perf, args):
    """Set proc.elf for each process whose ELF can be found."""
    root = Path(args.host_root or ".")
    for p in perf.procs:
        if p.profiled and args.elf:
            p.elf = args.elf
        elif p.path.startswith("host:"):
            cand = root / p.path[5:].lstrip("/")
            if cand.is_file():
                p.elf = str(cand)
        if p.elf:
            check_build_id(p.elf, p.build_id, "program %s" % p.path)
    # The PS2's kernel or the PCSX2 build's: the one whose build-id matches.
    kernels = [args.kernel] if args.kernel else [
        str(PS2MAX / "build/apps/mxos/mxkernel.elf"),
        str(PS2MAX / "build/apps/mxos-emu/mxkernel.elf")]
    kernels = [k for k in kernels if Path(k).is_file()]
    perf.kernel_elf = next((k for k in kernels if any(perf.kernel_build_id)
                            and (build_id_of(k) or b"")[:20] == perf.kernel_build_id),
                           kernels[0] if kernels else None)
    # The kernel is only checked when it has samples: a kernel rebuilt since
    # the run does not matter for a profile of the program alone.
    if perf.kernel_elf and any(s[2] & I_KERNEL for s in perf.samples):
        check_build_id(perf.kernel_elf, perf.kernel_build_id, "kernel", fatal=False)


class Symbols:
    """Functions of an ELF from its symbol table (llvm-nm)."""

    def __init__(self, elf):
        self.addrs, self.names, self.ends = [], [], []
        if not elf:
            return
        out = subprocess.run([tool("llvm-nm"), "-n", "-S", "--defined-only", elf],
                             capture_output=True, text=True, check=True).stdout
        for line in out.splitlines():
            f = line.split()
            if len(f) == 4 and f[2] in "tTwW":
                a, s, n = int(f[0], 16), int(f[1], 16), f[3]
            elif len(f) == 3 and f[1] in "tTwW":
                a, s, n = int(f[0], 16), 0, f[2]
            else:
                continue
            self.addrs.append(a)
            self.names.append(n)
            self.ends.append(a + s if s else None)

    def lookup(self, pc):
        i = bisect.bisect_right(self.addrs, pc) - 1
        if i < 0:
            return None
        end = self.ends[i]
        if end is not None and pc >= end:
            return None
        return self.names[i]


def symbolize_lines(elf, addrs):
    """Return {address: [frame dict, ...]} from llvm-symbolizer, inlined frames first."""
    if not elf or not addrs:
        return {}
    addrs = sorted(addrs)
    out = subprocess.run([tool("llvm-symbolizer"), "--obj=" + elf, "--inlines",
                          "--output-style=JSON", "--relativenames"],
                         input="".join("0x%x\n" % a for a in addrs),
                         capture_output=True, text=True, check=True).stdout
    result = {}
    for line in out.splitlines():
        if not line.strip():
            continue
        data = json.loads(line)
        for entry in data if isinstance(data, list) else [data]:
            addr = int(entry["Address"], 16)
            result[addr] = [f for f in entry.get("Symbol", []) if f.get("FunctionName")]
    return result


def sample_pc(s):
    """The instruction a sample belongs to: the delay slot when the pc is its branch."""
    pc, _, info, _ = s
    return pc + 4 if info & I_BD else pc


class Where:
    """Where samples go: the process (by ASID) and the kernel."""

    def __init__(self, perf):
        self.perf = perf
        self.syms = {}
        self.kernel = Symbols(perf.kernel_elf)

    def elf_of(self, s):
        if s[2] & I_KERNEL:
            return self.perf.kernel_elf
        p = self.perf.by_asid.get(s[2] & 0xff)
        return p.elf if p else None

    def function(self, s):
        pc = sample_pc(s)
        if s[2] & I_KERNEL:
            return "[kernel] " + (self.kernel.lookup(pc) or "%08x" % pc)
        p = self.perf.by_asid.get(s[2] & 0xff)
        if p is None:
            return "[asid %d] %08x" % (s[2] & 0xff, pc)
        if p.asid not in self.syms:
            self.syms[p.asid] = Symbols(p.elf)
        name = self.syms[p.asid].lookup(pc) or "%08x" % pc
        prefix = "" if p.profiled else "[%s] " % os.path.basename(p.path)
        return prefix + name

    def part(self, s):
        if s[2] & I_KERNEL:
            return "kern"
        p = self.perf.by_asid.get(s[2] & 0xff)
        return p.part(sample_pc(s)) if p else "?"


def cmd_info(perf, args):
    dur = (perf.count_stop - perf.count_start) / perf.cpu_hz if perf.cpu_hz else 0
    print("kernel %d, %s, buffer %d KiB, %.3f s" %
          (perf.kernel_version, flag_text(perf.flags), perf.buf_bytes // 1024, dur))
    for c in (0, 1):
        n = sum(1 for s in perf.samples if (s[2] >> 8) & 1 == c)
        if c not in perf.active():
            if n:
                print("PCR%d: counts nothing, but %d samples say PCR%d (left out)" % (c, n, c))
            continue
        print("PCR%d: %-18s period %-7d samples %-7d dropped %-6d ~%d events" %
              (c, perf.event(c), perf.period(c), n, perf.dropped[c], n * perf.period(c)))
    if perf.flags & F_JITTER:
        print("jitter: mask 0x%x" % perf.jitter_mask)
    print("other processes: %d samples not kept" % perf.other)
    for p in perf.procs:
        print("asid %3d pid %3d %s %s core %08x-%08x fast %08x build-id %s" %
              (p.asid, p.pid, "*" if p.profiled else " ", p.path, p.core_lo, p.core_hi,
               p.fast_lo, p.build_id.hex() if any(p.build_id) else "-"))


def counted(perf, key):
    """Count samples per key(sample) and counter: {key: [n0, n1]}."""
    table = {}
    active = perf.active()
    for s in perf.samples:
        if (s[2] >> 8) & 1 not in active:
            continue
        k = key(s)
        if k is None:
            continue
        table.setdefault(k, [0, 0])[(s[2] >> 8) & 1] += 1
    return table


def print_table(perf, table, title, top, label_width=0):
    active = perf.active()
    totals = [sum(v[c] for v in table.values()) for c in (0, 1)]
    order = active[::-1]  # cycles (PCR1) first when both count
    rows = sorted(table.items(), key=lambda kv: [-kv[1][c] for c in order])
    head = "  ".join("%13s" % perf.event(c)[:13] for c in order)
    print("\n%s\n%s  %s" % (title, head, ""))
    for k, v in rows[:top]:
        cols = "  ".join("%6.2f%% %6d" % (100.0 * v[c] / max(totals[c], 1), v[c]) for c in order)
        print("%s  %s" % (cols, k))


def cmd_report(perf, args):
    cmd_info(perf, args)
    where = Where(perf)
    table = counted(perf, lambda s: "%-4s %s" % (where.part(s), where.function(s)))
    print_table(perf, table, "functions (part: core, fast, vm or kern):", args.top)

    if args.lines:
        lines = {}
        by_elf = {}
        for s in perf.samples:
            elf = where.elf_of(s)
            if elf:
                by_elf.setdefault(elf, set()).add(sample_pc(s))
        frames = {elf: symbolize_lines(elf, addrs) for elf, addrs in by_elf.items()}

        def line_of(s):
            elf = where.elf_of(s)
            f = frames.get(elf, {}).get(sample_pc(s))
            if not f:
                return None
            return "%s:%d %s" % (f[0].get("FileName") or "?", f[0].get("Line") or 0,
                                 f[0]["FunctionName"])
        lines = counted(perf, line_of)
        print_table(perf, lines, "source lines (the innermost inlined frame):", args.top)

    if args.icache:
        def cache_line(s):
            pc = sample_pc(s) & ~(ICACHE_LINE - 1)
            return "%08x set %3d %s" % (pc, (pc >> 6) & 127, where.function((pc, 0, s[2], 0)))
        table = counted(perf, cache_line)
        print_table(perf, table, "I-cache lines (64 bytes; set = address bits 6-12):", args.top)


def cmd_annotate(perf, args):
    proc = perf.profiled()
    elf = proc.elf if proc else None
    if args.function.startswith("[kernel]"):
        args.function = args.function.split(None, 1)[1]
        elf = perf.kernel_elf
    if not elf:
        sys.exit("mxperf: no ELF for the profiled program (use --elf)")
    out = subprocess.run([tool("llvm-objdump"), "-d", "--no-show-raw-insn", "-l",
                          "--disassemble-symbols=" + args.function, elf],
                         capture_output=True, text=True, check=True).stdout
    counts = counted(perf, lambda s: sample_pc(s))
    order = perf.active()[::-1]
    print("  ".join("%8s" % perf.event(c)[:8] for c in order) + "  " + args.function)
    shown = False
    for line in out.splitlines():
        addr = None
        head = line.strip().split(":", 1)[0]
        if line.startswith(" ") and head:
            try:
                addr = int(head, 16)
            except ValueError:
                addr = None
        if addr is None:
            if shown or line.startswith(";"):
                print(" " * (10 * len(order)) + line)
            continue
        shown = True
        v = counts.get(addr, [0, 0])
        print("  ".join("%8s" % (v[c] or "") for c in order) + "  " + line)
    if not shown:
        sys.exit("mxperf: %s not found in %s" % (args.function, elf))


def base_discriminator(d):
    """The base discriminator of an encoded DWARF discriminator (DILocation)."""
    if d & 1:
        return 0
    d >>= 1
    if d & 0x40:
        return ((d >> 1) & 0xfe0) | (d & 0x1f)
    return d & 0x3f


class FuncProfile:
    def __init__(self, name):
        self.name = name
        self.body = {}       # (offset, discriminator) -> samples
        self.callees = {}    # (offset, discriminator, name) -> FuncProfile

    def total(self):
        return sum(self.body.values()) + sum(c.total() for c in self.callees.values())

    def write(self, out, indent, head=None):
        if head is not None:
            out.append("%s:%d:%d" % (self.name, self.total(), head))
        items = [(k, "%d" % v) for k, v in self.body.items()]
        items += [((k[0], k[1]), None, k[2], c) for k, c in self.callees.items()]
        for item in sorted(items, key=lambda i: (i[0][0], i[0][1], len(i))):
            (off, disc) = item[0]
            loc = "%d.%d" % (off, disc) if disc else "%d" % off
            if len(item) == 2:
                out.append("%s%s: %s" % (" " * indent, loc, item[1]))
            else:
                callee = item[3]
                out.append("%s%s: %s:%d" % (" " * indent, loc, callee.name, callee.total()))
                callee.write(out, indent + 1)


def location(frame):
    line, start = frame.get("Line") or 0, frame.get("StartLine") or 0
    if not line or not start or line < start:
        return None
    return ((line - start) & 0xffff, base_discriminator(frame.get("Discriminator") or 0))


def cmd_profgen(perf, args):
    proc = perf.profiled()
    if not proc or not proc.elf:
        sys.exit("mxperf: no ELF for the profiled program (use --elf)")
    counter = args.counter
    if counter not in perf.active():
        sys.exit("mxperf: PCR%d counted nothing in this profile" % counter)
    picked = [s for s in perf.samples
              if (s[2] & 0xff) == proc.asid and not s[2] & I_KERNEL
              and (s[2] >> 8) & 1 == counter]
    if not picked:
        sys.exit("mxperf: no samples of %s in the program: no profile written"
                 % perf.event(counter))
    frames = symbolize_lines(proc.elf, {sample_pc(s) for s in picked})
    funcs, lost = {}, 0
    for s in picked:
        f = frames.get(sample_pc(s))
        if not f:
            lost += 1
            continue
        locs = [location(fr) for fr in f]
        if any(l is None for l in locs):
            lost += 1
            continue
        outer = f[-1]["FunctionName"]
        node = funcs.setdefault(outer, FuncProfile(outer))
        for i in range(len(f) - 1, 0, -1):
            key = locs[i] + (f[i - 1]["FunctionName"],)
            node = node.callees.setdefault(key, FuncProfile(f[i - 1]["FunctionName"]))
        node.body[locs[0]] = node.body.get(locs[0], 0) + 1
    if not funcs:
        sys.exit("mxperf: none of the %d samples has a source line: build with "
                 "-gline-tables-only -fdebug-info-for-profiling; no profile written" % lost)
    out = []
    for fp in sorted(funcs.values(), key=lambda fp: -fp.total()):
        # No branch records: estimate the entries from the lowest line.
        head = fp.body[min(fp.body)] if fp.body else 0
        fp.write(out, 1, head)
    Path(args.output).write_text("\n".join(out) + "\n")
    print("mxperf: %d samples of %s in %d functions to %s (%d without a source line)" %
          (len(picked) - lost, perf.event(counter), len(funcs), args.output, lost))
    if lost * 2 > len(picked):
        print("mxperf: most samples have no line: build with -gline-tables-only "
              "-fdebug-info-for-profiling", file=sys.stderr)


def main():
    ap = argparse.ArgumentParser(description="Read the kernel's sampling profiles (.perf).")
    ap.add_argument("--elf", help="the profiled program's ELF")
    ap.add_argument("--kernel", help="the kernel's ELF (default: build/apps/mxos or mxos-emu, by build-id)")
    ap.add_argument("--host-root", help="the directory host: was (default: here)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("info", help="the header and processes")
    p.add_argument("perf")
    p = sub.add_parser("report", help="samples per function")
    p.add_argument("perf")
    p.add_argument("--lines", action="store_true", help="also per source line (needs -g)")
    p.add_argument("--icache", action="store_true", help="also per 64-byte I-cache line")
    p.add_argument("--top", type=int, default=40)
    p = sub.add_parser("annotate", help="samples per instruction of a function")
    p.add_argument("perf")
    p.add_argument("function")
    p = sub.add_parser("profgen", help="a sample profile for clang -fprofile-sample-use")
    p.add_argument("perf")
    p.add_argument("-o", "--output", required=True)
    p.add_argument("--counter", type=int, default=1, choices=(0, 1),
                   help="which counter's samples (default 1, PCR1: cycles)")
    args = ap.parse_args()
    perf = Perf(args.perf)
    find_elves(perf, args)
    {"info": cmd_info, "report": cmd_report, "annotate": cmd_annotate,
     "profgen": cmd_profgen}[args.cmd](perf, args)


if __name__ == "__main__":
    main()
