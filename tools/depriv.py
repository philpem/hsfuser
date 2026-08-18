#!/usr/bin/env python3
"""
depriv.py - neutralise privileged instructions in the driver objects.

The 2000 driver implements its critical sections as:

    OSCriticalSectionAcquire:  pushf ; pop (%eax) ; cli
    OSCriticalSectionRelease:  push (%eax) ; popf

`cli` and `sti` are ring-0 only and fault with SIGSEGV in userspace. The
harness drives the driver from a single thread, so interrupt masking is not
needed for correctness here; we replace each with `nop`.

If this harness ever becomes genuinely multi-threaded, these call sites need
real locks instead -- patching to nop would then be silently wrong, so the
count is reported on every build.

Only true single-byte `cli`/`sti` opcodes are patched: the objdump text is
parsed so that 0xfa/0xfb bytes occurring inside other instructions or in data
are left alone.
"""
import os
import re
import subprocess
import sys

CLI, STI, NOP = 0xFA, 0xFB, 0x90


def section_map(path):
    """section name -> (vma, file offset, size)"""
    out = subprocess.run(['objdump', '-h', path],
                         capture_output=True, text=True).stdout
    secs = {}
    for m in re.finditer(
            r'^\s*\d+\s+(\S+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)',
            out, re.M):
        name, size, vma, _lma, off = m.groups()
        secs[name] = (int(vma, 16), int(off, 16), int(size, 16))
    return secs


def find_privileged(path):
    """Return [(section, vma, mnemonic)] for real cli/sti opcodes."""
    out = subprocess.run(['objdump', '-d', path],
                         capture_output=True, text=True).stdout
    hits, sec = [], None
    for line in out.splitlines():
        m = re.match(r'^Disassembly of section (\S+):', line)
        if m:
            sec = m.group(1)
            continue
        m = re.match(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)\s*(\S+)', line)
        if not m or sec is None:
            continue
        addr, raw, mnem = int(m.group(1), 16), m.group(2).split(), m.group(3)
        if mnem in ('cli', 'sti') and len(raw) == 1 and int(raw[0], 16) in (CLI, STI):
            hits.append((sec, addr, mnem))
    return hits


def patch(path):
    secs = section_map(path)
    hits = find_privileged(path)
    if not hits:
        return 0

    with open(path, 'r+b') as f:
        blob = bytearray(f.read())
        for sec, vma, mnem in hits:
            if sec not in secs:
                print(f"  ! {path}: unknown section {sec}", file=sys.stderr)
                continue
            svma, soff, _ = secs[sec]
            off = soff + (vma - svma)
            cur = blob[off]
            if cur not in (CLI, STI):
                print(f"  ! {path}: expected cli/sti at {sec}+{vma:#x} "
                      f"(file {off:#x}), found {cur:#04x} -- skipped",
                      file=sys.stderr)
                continue
            blob[off] = NOP
        f.seek(0)
        f.write(blob)
    return len(hits)


#
# Whole functions to replace with an immediate return.
#
# OSFloatPrefix/OSFloatSuffix are the kernel FPU-state save/restore pair. They
# do `cli`, read CR0, `clts`, and fnsave 200 bytes of x87 state. None of that is
# either possible or necessary in userspace -- the kernel already preserves FPU
# state per thread across context switches. Patching the privileged instructions
# individually would leave the function reading garbage into a state buffer and
# restoring it, so the whole pair goes.
#
# What replaces them is chosen by HSF_FPU_STUB; the variants, and what was
# measured with each, are in the STUB_CODE block below. Both are cdecl, so a
# short body plus `ret` is a complete replacement -- no argument popping.
#
STUB_FUNCS = {
    'OSFloatPrefix': 'prefix',
    'OSFloatSuffix': 'suffix',
}

#
# Kernel 2.2 found `current` by masking the stack pointer, because the
# task_struct lived at the base of the 8 KiB kernel stack:
#
#     mov $0xffffe000,%ebx ; and %esp,%ebx     ; ebx = current
#
# In userspace that lands on an arbitrary point in our own stack, and the
# driver then writes through it (set_fs(KERNEL_DS) stores to current+0xc),
# corrupting whatever local happens to live there. Repoint the whole sequence
# at a fixed scratch page that kstubs.c maps at this address:
#
#     mov $FAKE_CURRENT,%ebx ; nop ; nop
#
# The two forms are the same length (5 + 2 bytes), so this is a clean in-place
# rewrite needing no relocation.
#
FAKE_CURRENT = 0x30000000
KERNEL_STACK_MASK = 0xFFFFE000


def patch_current(path):
    """Rewrite `mov $0xffffe000,%rX ; and %esp,%rX` to use a fixed page."""
    secs = section_map(path)
    out = subprocess.run(['objdump', '-d', path],
                         capture_output=True, text=True).stdout
    sites, sec, prev = [], None, None
    for line in out.splitlines():
        m = re.match(r'^Disassembly of section (\S+):', line)
        if m:
            sec, prev = m.group(1), None
            continue
        m = re.match(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)\s*(.*)$', line)
        if not m or sec is None:
            prev = None
            continue
        addr, raw, txt = int(m.group(1), 16), m.group(2).split(), m.group(3)
        # mov $0xffffe000,%reg  -> opcode b8+r, 5 bytes
        if (len(raw) == 5 and 0xB8 <= int(raw[0], 16) <= 0xBF
                and int(''.join(reversed(raw[1:])), 16) == KERNEL_STACK_MASK):
            prev = (addr, int(raw[0], 16) - 0xB8)
        elif (prev and len(raw) == 2 and int(raw[0], 16) == 0x21
              and int(raw[1], 16) == 0xE0 + prev[1] and 'esp' in txt):
            sites.append((sec, prev[0], addr))
            prev = None
        else:
            prev = None

    if not sites:
        return 0
    with open(path, 'r+b') as f:
        blob = bytearray(f.read())
        for sec, mov_vma, and_vma in sites:
            svma, soff, _ = secs[sec]
            mov_off = soff + (mov_vma - svma)
            and_off = soff + (and_vma - svma)
            blob[mov_off + 1:mov_off + 5] = FAKE_CURRENT.to_bytes(4, 'little')
            blob[and_off:and_off + 2] = b'\x90\x90'
        f.seek(0)
        f.write(blob)
    return len(sites)

#
# The FPU pair must NOT become a plain `ret`.
#
# The original OSFloatPrefix ran cli, read CR0, clts, then `fnsave` -- and
# fnsave both SAVES and REINITIALISES the x87 state. The datapump depends on
# that reinit. Worse, on x86 the MMX registers alias the x87 stack: once the
# datapump touches MMX, every later x87 instruction reads a tagged-full
# register and yields NaN unless `emms` has run. A datapump whose float maths
# silently becomes NaN still runs happily -- it just emits silence, which is
# exactly the symptom that led here.
#
# Userspace preserves FPU state across context switches for us, so there is
# nothing to save. We keep only `emms`:
#
#     OSFloatPrefix:  emms ; xor %eax,%eax ; ret
#     OSFloatSuffix:  emms ; ret
#
# Note that `emms` leaves the same x87 state the original left: fnsave both
# saves and reinitialises, so after the ORIGINAL prefix the register stack is
# empty too. Nothing the driver does can therefore carry a live x87 value into
# or out of a prefix/suffix region -- which is also why the original could get
# away with keeping its saved state in one shared .bss slot rather than a
# per-call buffer (mod_dev_mgr.o:0x3977, a `rep movsl` of 200 bytes to a fixed
# address). Nested pairs would already have clobbered each other.
#
# "The stubs are not the cause of X" is a claim that keeps getting made about
# this pair, so make it testable rather than remembered. HSF_FPU_STUB selects:
#
#   emms    emms ; xor %eax,%eax ; ret          -- the default, see above
#   ret     xor %eax,%eax ; ret                 -- no FPU handling at all
#   fninit  emms ; fninit ; xor %eax,%eax ; ret -- reinit as fnsave would
#   save    fnsave/frstor through a fixed page  -- the ORIGINAL's semantics,
#                                                  minus the CR0/TS games
#
# `save` is the faithful one: fnsave/frstor are not privileged, only the CR0
# read and `clts` around them were, so in userspace the original is reproducible
# exactly. It needs somewhere persistent to keep the 108-byte state between the
# two calls, and a patched instruction cannot carry a relocation, so it uses a
# fixed address inside the 8 KiB scratch page kstubs.c maps at FAKE_CURRENT.
# The second page is used, well clear of the task_struct fields the driver
# writes through `current` at the start of the first.
#
# Hazard, recorded because it is not designed out: a suffix reached without a
# preceding prefix would frstor a zeroed image, i.e. control word 0 -- 24-bit
# precision with every exception UNMASKED, which turns the next FP operation
# into SIGFPE. Observed not to happen (the pair is properly nested in every path
# a full call exercises); not proven impossible.
#
# Measured, all four variants, `hsfuser pair` with HSF_SCR on: identical
# CONNECT 115200 both ends, identical byte-verified data, and SCR traces that
# are byte-for-byte identical once the per-run ToneDetector node names and the
# timestamp are normalised -- including `save` against `emms`. The stubs are
# therefore not load-bearing for anything, and specifically are not the cause of
# the INT_MIN floats in the trace; see docs/debug-trace.md §9.
#
FPU_STUB = os.environ.get('HSF_FPU_STUB', 'emms')

# Must match HSF_FAKE_CURRENT in kstubs.c, which maps 8 KiB there.
FPU_SAVE_AREA = FAKE_CURRENT + 0x1000

STUB_CODE = {
    'emms_prefix':   bytes((0x0F, 0x77,     # emms
                            0x31, 0xC0,     # xor %eax,%eax
                            0xC3)),         # ret
    'emms_suffix':   bytes((0x0F, 0x77,     # emms
                            0xC3)),         # ret
    'ret_prefix':    bytes((0x31, 0xC0, 0xC3)),
    'ret_suffix':    bytes((0xC3,)),
    'fninit_prefix': bytes((0x0F, 0x77,     # emms
                            0xDB, 0xE3,     # fninit
                            0x31, 0xC0,     # xor %eax,%eax
                            0xC3)),         # ret
    'fninit_suffix': bytes((0x0F, 0x77,     # emms
                            0xC3)),         # ret
    'save_prefix':   bytes((0x9B, 0xDD, 0x35))      # fsave FPU_SAVE_AREA
                     + FPU_SAVE_AREA.to_bytes(4, 'little')
                     + bytes((0x31, 0xC0,   # xor %eax,%eax  (original: old CR0)
                              0xC3)),       # ret
    'save_suffix':   bytes((0xDD, 0x25))            # frstor FPU_SAVE_AREA
                     + FPU_SAVE_AREA.to_bytes(4, 'little')
                     + bytes((0x9B,         # fwait
                              0xC3)),       # ret
    'ret0': bytes((0x31, 0xC0, 0xC3)),
    'ret':  bytes((0xC3,)),
}


def symbol_offsets(path):
    """name -> (section, vma) for defined .text symbols"""
    out = subprocess.run(['nm', '-f', 'sysv', '--defined-only', path],
                         capture_output=True, text=True).stdout
    syms = {}
    for line in out.splitlines():
        parts = [x.strip() for x in line.split('|')]
        if len(parts) > 6 and parts[6].startswith('.text'):
            try:
                syms[parts[0]] = (parts[6].split()[0], int(parts[1], 16))
            except (ValueError, IndexError):
                pass
    return syms


def stub(path):
    secs = section_map(path)
    syms = symbol_offsets(path)
    done = []
    with open(path, 'r+b') as f:
        blob = bytearray(f.read())
        for name, mode in STUB_FUNCS.items():
            if name not in syms:
                continue
            sec, vma = syms[name]
            if sec not in secs:
                continue
            svma, soff, _ = secs[sec]
            off = soff + (vma - svma)
            code = STUB_CODE[FPU_STUB + '_' + mode]
            blob[off:off + len(code)] = code
            done.append(name)
        f.seek(0)
        f.write(blob)
    return done


#
# fbks_mod.o caches the V.32/V.32bis datapump in a module-global singleton
# (`pV32`), the only singleton in the datapump set -- fsks/v34/v90 all allocate
# unconditionally. With two modem instances in ONE process they share it:
#
#   answering side allocates the CV32
#   originating side is handed the SAME object from the cache
#   originating side's teardown runs ~CV32 (resetting the vptr to the abstract
#     base __vt_6CModem) and operator delete
#   answering side keeps calling Apply() every 8 ms -> ~89 "pure virtual method
#     called" per run, on a freed object
#
# It survives only because MemMgr_Free's arena range check rejects the
# cross-instance free, so the memory is not actually recycled. That is a
# use-after-free we are relying on being harmless.
#
# This is a latent defect in the original driver, dormant on the single-card
# hardware it shipped for (two HSF cards in 2000 would have hit it too), and
# exposed by our harness running two instances in one address space. Forcing a
# fresh allocation removes it. The real fix is one modem per process, which
# removes this and every other module-global aliasing hazard at once.
#
SINGLETON_PATCH = {
    'fbks_mod.o': {
        'symbol': 'GetModemInstance__FUs',
        'offset': 0x30,
        # mov pV32,%eax ; test %eax,%eax ; jne <return cached>
        'expect': bytes((0xA1, 0x00, 0x00, 0x00, 0x00, 0x85, 0xC0, 0x75)),
        'patch_at': 7,                       # the jne
        'replace': bytes((0x90, 0x90)),      # nop nop -> always allocate
    },
}


def patch_singleton(path):
    """Force per-instance allocation of the cached V.32 datapump."""
    import os.path
    base = os.path.basename(path)
    spec = SINGLETON_PATCH.get(base)
    if not spec:
        return None
    syms = symbol_offsets(path)
    name = next((n for n in syms if n.startswith('GetModemInstance')), None)
    if not name:
        return None
    secs = section_map(path)
    sec, vma = syms[name]
    if sec not in secs:
        return None
    svma, soff, _ = secs[sec]
    off = soff + (vma - svma) + spec['offset']
    with open(path, 'r+b') as f:
        blob = bytearray(f.read())
        got = bytes(blob[off:off + len(spec['expect'])])
        if got != spec['expect']:
            # Fail loudly rather than corrupting an object we do not recognise.
            print(f"   ! {base}: singleton pattern not found at {name}+"
                  f"{spec['offset']:#x} (saw {got.hex()}) -- NOT patched",
                  file=sys.stderr)
            return None
        at = off + spec['patch_at']
        blob[at:at + len(spec['replace'])] = spec['replace']
        f.seek(0)
        f.write(blob)
    return name


#
# LL_SearchNode writes its "not found" answer through an unchecked pointer.
#
# The function is LL_SearchNode(list, key, void **out) and it has two exits:
#
#     found:      cmpl $0x0,0x10(%ebp)      <- tests out
#                 je   skip
#                 mov  node->x,(%edx)
#     not found:  mov  0x10(%ebp),%edx
#                 xor  %eax,%eax
#                 movl $0x0,(%edx)          <- no test. NULL out -> SIGSEGV
#
# The found path proves callers are allowed to pass NULL; the not-found path
# forgot to ask. MemMgr_Alloc is one such caller -- `push $0x0` for the third
# argument -- so any allocation whose free-list search comes up empty faults.
#
# WHERE IT BITES. ATH is what surfaced it: AtKeyAbort -> SessionMgrControl ->
# CallProgressControl -> StartRingDetector -> RingDetCreate -> operator new ->
# MemMgr_Alloc -> LL_SearchNode, with the search failing. Backtrace in task #49.
# So this is not a teardown-specific fault at all -- teardown is simply the
# first thing in this project that ever made a search fail.
#
# THE PATCH FITS EXACTLY, which is why it is done this way rather than by
# trampolining out to a stub. `xor %eax,%eax` immediately precedes, so eax is
# already zero and the store can be re-encoded from the 6-byte immediate form
# to a 2-byte register form, leaving room for the test and branch:
#
#     85 d2       test %edx,%edx
#     74 02       je   +2            (lands exactly on the following insn)
#     89 02       mov  %eax,(%edx)   (eax == 0)
#
# Six bytes for six. No relocation, no size change, nothing else moves.
#
# Matched with enough context to be unique in the object -- the bare store
# appears three times in mod_octopus.o and only one of them is this one.
#
NULLDEREF_PATCH = {
    'mod_octopus.o': {
        'context': bytes.fromhex('8b5510' '31c0' 'c70200000000' '8d65ec'),
        'at':      5,      # offset of the store within the context
        'expect':  bytes.fromhex('c70200000000'),
        'replace': bytes.fromhex('85d2' '7402' '8902'),
        'what':    'LL_SearchNode not-found path (NULL out)',
    },
}


def patch_nullderef(path):
    """Guard LL_SearchNode's unchecked store. See the note above."""
    import os.path
    spec = NULLDEREF_PATCH.get(os.path.basename(path))
    if not spec:
        return None
    with open(path, 'r+b') as f:
        blob = bytearray(f.read())
        n = blob.count(spec['context'])
        if n != 1:
            # Louder than a silent skip: a vendor object that no longer matches
            # means the patch is either unnecessary or being applied blind.
            print(f"   ! {os.path.basename(path)}: expected 1 site for "
                  f"{spec['what']}, found {n} -- NOT patched", file=sys.stderr)
            return None
        off = blob.find(spec['context']) + spec['at']
        if bytes(blob[off:off + len(spec['expect'])]) != spec['expect']:
            return None
        blob[off:off + len(spec['replace'])] = spec['replace']
        f.seek(0)
        f.write(blob)
    return spec['what']


if __name__ == '__main__':
    if FPU_STUB + '_prefix' not in STUB_CODE:
        sys.exit(f"depriv.py: HSF_FPU_STUB={FPU_STUB!r} is not one of "
                 + ', '.join(sorted(k[:-7] for k in STUB_CODE
                                    if k.endswith('_prefix'))))
    # Printed on every build, like the cli/sti count: an environment variable
    # that rewrites vendor code must not be able to take effect silently.
    print(f"   OSFloatPrefix/Suffix stub: {FPU_STUB}"
          + ("" if FPU_STUB == 'emms' else "   (non-default, HSF_FPU_STUB)"))
    total = 0
    for p in sys.argv[1:]:
        n = patch(p)
        total += n
        if n:
            print(f"   {p.split('/')[-1]:<20} {n} privileged insn(s) -> nop")
        s = stub(p)
        if s:
            print(f"   {p.split('/')[-1]:<20} stubbed {', '.join(s)}")
        c = patch_current(p)
        if c:
            print(f"   {p.split('/')[-1]:<20} {c} current-from-esp site(s) repointed")
        g = patch_singleton(p)
        if g:
            print(f"   {p.split('/')[-1]:<20} de-singletoned {g} (per-instance V.32)")
        d = patch_nullderef(p)
        if d:
            print(f"   {p.split('/')[-1]:<20} guarded {d}")
    print(f"   total: {total} privileged instruction(s) neutralised")
