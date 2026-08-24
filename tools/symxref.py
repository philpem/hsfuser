#!/usr/bin/env python3
"""
Cross-reference privatised symbols between HSF engine objects.

The vendor ships each release with its symbols renamed by osuniqredef.h, so the
same function is hsfengine1072_ in one object and something else in the next,
and the 2000-era driver that still has REAL names uses different names again.
Nothing can be carried between them by name alone.

Two objects are matched here by what the code IS rather than what it is called:

  structural  the instruction stream with addresses, immediates that are
              relocated, and symbol names removed. Two builds of the same
              function one minor release apart normalise to the same thing.
  strings     the set of string literals a function references. Weaker, but it
              survives a compiler change, which is what is needed to reach back
              to the old named driver.

usage: symxref.py <a.o> <b.o> [--strings] [--name PATTERN]
"""
import re, subprocess, sys, collections

def disasm(path):
    out = subprocess.run(['objdump', '-d', '-M', 'intel', path],
                         capture_output=True, text=True).stdout
    funcs, cur = {}, None
    for line in out.splitlines():
        m = re.match(r'^[0-9a-f]+ <(\S+)>:', line)
        if m:
            cur = m.group(1); funcs[cur] = []
            continue
        if cur is None:
            continue
        m = re.match(r'^\s+[0-9a-f]+:\t[0-9a-f ]+\t(.*)$', line)
        if m:
            funcs[cur].append(m.group(1).strip())
    return funcs

def normalise(insns):
    """Instruction shape, with anything build-specific removed."""
    out = []
    for i in insns:
        i = re.sub(r'<[^>]*>', '', i)          # symbol annotations
        i = re.sub(r'0x[0-9a-f]+', 'K', i)     # addresses and immediates
        i = re.sub(r'\b\d+\b', 'K', i)
        i = re.sub(r'\s+', ' ', i).strip()
        out.append(i)
    return tuple(out)

def strings_of(path):
    """symbol -> set of string literals it references, via relocations."""
    rodata = {}
    out = subprocess.run(['objdump', '-s', '-j', '.rodata', path],
                         capture_output=True, text=True).stdout
    blob = bytearray()
    base = None
    for line in out.splitlines():
        m = re.match(r'^\s+([0-9a-f]+) ((?:[0-9a-f]{2,8} ){1,4})', line)
        if m:
            off = int(m.group(1), 16)
            if base is None: base = off
            data = bytes.fromhex(m.group(2).replace(' ', ''))
            while len(blob) < off - base: blob.append(0)
            blob.extend(data)
    for m in re.finditer(rb'[\x20-\x7e]{6,}', bytes(blob)):
        rodata[m.start() + (base or 0)] = m.group().decode('ascii', 'replace')
    return rodata

def main():
    a, b = sys.argv[1], sys.argv[2]
    fa, fb = disasm(a), disasm(b)
    ha = collections.defaultdict(list)
    for n, ins in fa.items():
        if len(ins) >= 6: ha[normalise(ins)].append(n)
    hb = collections.defaultdict(list)
    for n, ins in fb.items():
        if len(ins) >= 6: hb[normalise(ins)].append(n)

    uniq = {k: v[0] for k, v in ha.items() if len(v) == 1}
    matched, ambiguous = [], 0
    for k, v in hb.items():
        if k in uniq:
            if len(v) == 1: matched.append((uniq[k], v[0], len(k)))
            else: ambiguous += 1
    matched.sort(key=lambda t: -t[2])
    print(f"# {a}  <->  {b}")
    print(f"# {len(fa)} vs {len(fb)} functions; "
          f"{len(matched)} matched structurally, {ambiguous} ambiguous")
    for x, y, n in matched:
        print(f"{x}\t{y}\t{n}")

main()
