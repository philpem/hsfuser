#!/usr/bin/env python3
"""
symbolise.py - turn raw addresses from a memtrack report into symbol names.

WHY NOT addr2line OR backtrace_symbols. Nearly every vendor symbol is LOCAL
after build.sh's objcopy --localize-symbols, and the usual resolvers report the
nearest exported symbol instead -- which is how task #49's first diagnosis came
to name Osatoi, LL_DestroyNode and PlaceInt, none of which were involved. This
reads the full symbol table, locals included, and reports the true containing
symbol with its offset.

Usage:
    tools/symbolise.py build/hsfuser 0x811b988 0x8116d6b ...
    grep memtrack captures/.../call.log | tools/symbolise.py build/hsfuser
"""
import re
import subprocess
import sys


def load(binary):
    out = subprocess.run(["nm", "-n", "--defined-only", binary],
                         capture_output=True, text=True).stdout
    syms = []
    for line in out.splitlines():
        p = line.split()
        if len(p) != 3:
            continue
        try:
            syms.append((int(p[0], 16), p[2]))
        except ValueError:
            pass
    syms.sort()
    return syms


def resolve(syms, addr):
    lo, hi = 0, len(syms) - 1
    best = None
    while lo <= hi:
        mid = (lo + hi) // 2
        if syms[mid][0] <= addr:
            best = syms[mid]
            lo = mid + 1
        else:
            hi = mid - 1
    if best is None:
        return f"{addr:#x}"
    return f"{best[1]}+{addr - best[0]:#x}"


def main():
    if len(sys.argv) < 2:
        print(__doc__.strip())
        return 2
    syms = load(sys.argv[1])
    args = sys.argv[2:]
    text = " ".join(args) if args else sys.stdin.read()
    for line in text.splitlines() if not args else [text]:
        addrs = re.findall(r"0x[0-9a-fA-F]{6,}", line)
        if not addrs:
            print(line)
            continue
        label = re.sub(r"0x[0-9a-fA-F]{6,}", "", line).strip()
        if label:
            print(label)
        for a in addrs:
            print(f"    {resolve(syms, int(a, 16))}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
