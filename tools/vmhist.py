#!/usr/bin/env python3
"""vmhist.py: name the pages of a TLB refill histogram by the link map.

    vmhist.py <program.map> <hist> [-n pages] [-o objects]

<hist> is what a program wrote from mx_vm_refill_hist (<mx/vm.h>): a line
"<address> <count>" for each 32 KiB page of VM that had refills. Each page
is named by what the map (ld.lld -Map) has there: its output section and the
input sections (object files) in it. A page's refills are shared out over
the objects in it by their bytes, so the objects' totals say what to move
out of VM (MX_FAST_OBJS, MX_FAST_TEXT_OBJS, MX_FAST_BSS: mk/maxsdk.mk).
Pages beyond the program's segments (__mx_vm_end) are its heap (malloc) or
the region's (mapped files, mx_heap_create heaps)."""

import argparse
import collections
import os
import re
import sys

PAGE = 32768

LINE = re.compile(r"^ *([0-9a-f]+) +([0-9a-f]+) +([0-9a-f]+) +([0-9]+) (.*)$")


def read_map(path):
    """the input sections: (start, size, output section, object, section)"""
    ins, out, vm_end = [], None, None
    with open(path) as f:
        for line in f:
            m = LINE.match(line)
            if not m:
                continue
            vma, size, rest = int(m.group(1), 16), int(m.group(3), 16), m.group(5)
            indent = len(rest) - len(rest.lstrip(" "))
            text = rest.strip()
            if indent == 0:
                out = text if not text.startswith("__mx_vm_end") else out
                if text.startswith("__mx_vm_end"):
                    vm_end = vma
                continue
            # an input section: "<file>:(<section>)" at the second column
            if indent <= 8 and ":(" in text and size:
                obj, sec = text.rsplit(":(", 1)
                ins.append((vma, size, out, obj, sec.rstrip(")")))
    ins.sort()
    return ins, vm_end


def short(obj):
    obj = obj.split("(")[0] if obj.endswith(")") and "(" in obj else obj
    parts = obj.split("/")
    return "/".join(parts[-2:]) if len(parts) > 1 else obj


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("map")
    ap.add_argument("hist")
    ap.add_argument("-n", type=int, default=25, help="pages to list (by refills)")
    ap.add_argument("-o", type=int, default=30, help="objects to list (by refills)")
    a = ap.parse_args()

    ins, vm_end = read_map(a.map)
    pages = []
    with open(a.hist) as f:
        for line in f:
            p = line.split()
            if len(p) == 2:
                pages.append((int(p[0], 16), int(p[1])))
    total = sum(c for _, c in pages)
    if not total:
        sys.exit("no refills in " + a.hist)

    by_obj = collections.Counter()
    by_out = collections.Counter()
    named = []
    j = 0
    for va, count in sorted(pages):
        lo, hi = va, va + PAGE
        while j < len(ins) and ins[j][0] + ins[j][1] <= lo:
            j += 1
        parts = collections.Counter()
        k = j
        while k < len(ins) and ins[k][0] < hi:
            s, size, out, obj, sec = ins[k]
            b = min(hi, s + size) - max(lo, s)
            if b > 0:
                parts[(out, short(obj))] += b
            k += 1
        if not parts:
            where = "heap or region" if vm_end is None or va >= vm_end else "gap"
            parts[(where, where)] = PAGE
        used = sum(parts.values())
        for (out, obj), b in parts.items():
            by_obj[(out, obj)] += count * b / used
            by_out[out] += count * b / used
        named.append((count, va, parts))

    print(f"{len(pages)} pages, {total} refills")
    print("\nby output section:")
    for out, c in by_out.most_common():
        print(f"  {c:9.0f} {100 * c / total:5.1f}%  {out}")
    print(f"\nby object (the first {a.o}):")
    for (out, obj), c in by_obj.most_common(a.o):
        print(f"  {c:9.0f} {100 * c / total:5.1f}%  {out:12} {obj}")
    print(f"\npages (the first {a.n}):")
    for count, va, parts in sorted(named, reverse=True)[: a.n]:
        what = ", ".join(f"{obj} {b // 1024}K" for (out, obj), b in parts.most_common(3))
        out = parts.most_common(1)[0][0][0]
        print(f"  {va:08x} {count:8} {out:12} {what}")


if __name__ == "__main__":
    main()
