#!/bin/bash
# Build the userspace HSF harness from the year-2000 PCI_56K_V2 driver objects.
#
# The 2.2 kernel gave each module its own symbol namespace, exporting only the
# symbols listed in its __ksymtab. v34module and v90_mod both carry hundreds of
# identical C++ symbols, so we must reproduce that privacy or the link collides.
# objcopy --keep-global-symbol does exactly that: named symbols stay global,
# everything else becomes local.
set -eu

TOP="$(cd "$(dirname "$0")" && pwd)"
OUTPUT="${HSF_OUTPUT:-$TOP/build/hsfuser}"

if [ "${HSF_BLOB:-legacy}" = newer ]; then
    exec "$TOP/build-newer.sh"
fi

# ---------------------------------------------------------------------------
# The vendor driver, unpacked from the archive we carry.
#
# This used to point at a PCI_56K_V2 sitting beside the repository, which meant
# a fresh clone could not build at all -- the one dependency the whole project
# rests on lived outside it. The Olitec-OEM archive is 792 KB, so it is checked
# in: a twenty-five-year-old driver for a discontinued chipset is not something
# to assume stays downloadable.
#
# Unpacked on first build only. DRV still overrides, so an existing tree with
# the objects already extracted somewhere else keeps working unchanged.
# ---------------------------------------------------------------------------
VENDOR_TAR="$TOP/third_party/olitec/HSF_V1.01.02_K2.2.14-5.0.tar"
VENDOR_DIR="$TOP/third_party/olitec/PCI_56K_V2"

if [ -z "${DRV:-}" ] && [ ! -d "$VENDOR_DIR" ] && [ -f "$VENDOR_TAR" ]; then
    echo "== unpacking the Olitec HSF driver (first build) =="
    tar xf "$VENDOR_TAR" -C "$TOP/third_party/olitec"
fi

DRV="${DRV:-$VENDOR_DIR}"
if [ ! -d "$DRV" ]; then
    echo "no vendor driver objects at $DRV" >&2
    echo "expected $VENDOR_TAR to unpack them; set DRV to override" >&2
    exit 1
fi

OBJ="$TOP/build/obj"
mkdir -p "$OBJ" "$(dirname "$OUTPUT")"

# Modules to link. mod_basic2 (PCI hardware) and myserial (TTY) are included
# for the go/no-go link test; both get replaced by our own code later.
# mod_basic2 (PCI hardware) is replaced by src/hwloop.c; myserial (2.2 TTY)
# is replaced by the ComCtrl/PTY DTE layer. Neither is linked.
MODULES="dbgscr_mod fsks_mod tones_mod v34module v90_mod fbks_mod \
         mod_octopus mod_dev_mgr mod_session_ctrl"

echo "== privatising module symbols =="
for m in $MODULES; do
    src="$DRV/$m.o"
    dst="$OBJ/$m.o"

    # Public surface = the module's ksymtab exports, plus init/cleanup which we
    # rename per-module so they don't collide.
    nm --defined-only "$src" | sed -n 's/.*__ksymtab_//p' | sort -u > "$OBJ/$m.keep"
    printf 'init_module\ncleanup_module\n' >> "$OBJ/$m.keep"

    # src/dbgscr_format.c replaces CDbgScr::Format and has to call the same
    # helpers the vendor's copy did -- especially Float2Str, which renders the
    # digits. Reimplementing it would make every unaffected number differ in
    # the last place; calling it keeps them byte-identical. fbks_mod defines
    # them all, so they stay exported there.
    if [ "$m" = "fbks_mod" ]; then
        printf 'OsStrLen\nOsStrCat\nOsStrnCpy\nOsSprintf\nFloat2Str__FPcf\n__ls__7CDbgScrPc\n' \
            >> "$OBJ/$m.keep"
    fi
    sort -u -o "$OBJ/$m.keep" "$OBJ/$m.keep"

    # Everything else global becomes local -- EXCEPT symbols living in
    # .gnu.linkonce.* sections. GCC 2.x emits C++ template instantiations and
    # vtables there for cross-object deduplication; localising them makes the
    # linker discard the section while references to it remain.
    nm -f sysv --defined-only "$src" \
        | awk -F'|' 'NR>6 && NF>6 {
              name=$1; cls=$3; sect=$7;
              gsub(/ /,"",name); gsub(/ /,"",cls); gsub(/[ \t]/,"",sect);
              if (cls ~ /^[A-Z]$/ && sect !~ /^\.gnu\.linkonce/) print name;
          }' | sort -u > "$OBJ/$m.allglob"

    comm -23 "$OBJ/$m.allglob" "$OBJ/$m.keep" > "$OBJ/$m.local"

    # CDbgScr::Format stays GLOBAL and is WEAKENED instead of localised, so our
    # own strong definition in src/dbgscr_format.c wins for every one of the
    # ~800 named relocations each module has against it. Six modules carry a
    # copy; they were verified byte-identical in behaviour (169 instructions
    # each) before collapsing them, and multiple weak definitions are legal, so
    # they stop colliding for the same reason localising them used to prevent.
    # See docs/debug-trace.md section 9.
    # OPT-IN ONLY: HSF_FORMAT_SHIM=1. The shim works and recovers real values,
    # but it SEGFAULTS on the very lines it repairs -- see docs section 9.11.
    # Default builds keep the vendor Format, which is honestly broken rather
    # than dangerous.
    FMT_SYM=Format__7CDbgScrPce
    if [ -n "${HSF_FORMAT_SHIM:-}" ] && grep -qx "$FMT_SYM" "$OBJ/$m.local"; then
        grep -vx "$FMT_SYM" "$OBJ/$m.local" > "$OBJ/$m.local.tmp"
        mv "$OBJ/$m.local.tmp" "$OBJ/$m.local"
        weaken=(--weaken-symbol="$FMT_SYM")
    else
        weaken=()
    fi

    # OSCriticalSectionDestroy is weakened the same way, and replaced by our own
    # do-nothing definition in src/memguard.c. NOT opt-in: it is a fix.
    #
    # The vendor's is literally `kfree(p)` and both copies are byte-identical.
    # The Automode element's critical section is created by
    # Element_AutomodeInit when training starts and destroyed by
    # Element_AutomodeClose on carrier loss -- and something then ACQUIRES it,
    # writing EFLAGS into freed memory. Caught with HSF_MEMTRACK=2 on a live
    # call, with both backtraces; see task #49. Leaking four bytes per session
    # makes that write land on memory we still own.
    CSD_SYM=OSCriticalSectionDestroy
    if grep -qx "$CSD_SYM" "$OBJ/$m.local"; then
        grep -vx "$CSD_SYM" "$OBJ/$m.local" > "$OBJ/$m.local.tmp"
        mv "$OBJ/$m.local.tmp" "$OBJ/$m.local"
        weaken+=(--weaken-symbol="$CSD_SYM")
    fi

    # dbgscr_mod's SCR trace is switched on by a module parameter, which
    # insmod used to patch by name. We link statically, so expose the symbol
    # and let the harness set it before calling init.
    extra=()
    if [ "$m" = "dbgscr_mod" ]; then
        extra=(--globalize-symbol=scr_file_name --globalize-symbol=scr_active)
    fi

    # ------------------------------------------------------------------
    # COMMON symbols have to be RENAMED, because localising them does
    # nothing at all.
    #
    # objcopy --localize-symbols silently ignores a COMMON symbol -- there is
    # no section to localise it into, it is a request for space that the
    # linker satisfies at link time. So the twelve per-module service globals
    # below stayed global however many times they appeared in $m.local, and
    # the linker merged all eight copies of each into ONE:
    #
    #   AsyncCallInfo (24 bytes!)   ghMemMgrClient / Instance / gpMemMgrIf
    #   ghRTMgrClient / Instance    ghStatMgrClient / Instance
    #   ghDbgMgrInstance / gpIDbgMgr  gpRTMgrIf / gpStatMgrIf
    #
    # Under Linux 2.2 each module had its own copy and registered its own
    # client with each service; none is exported through any __ksymtab, so
    # sharing them was not merely unintended but impossible. Merged, the last
    # module to register wins and every other module's handle is lost --
    # which is why the driver has always complained "MemMgr_Free - failed to
    # find pMem in AllocList", and why ATH crashed: operator new passes the
    # shared ghMemMgrClient, and after a teardown unregistered it the handle
    # was stale, so MemMgr_Alloc could not find it, returned NULL, and GCC
    # 2.x ran the constructor on it anyway. Task #49.
    #
    # DO NOT TURN THIS ON WITHOUT READING THIS. Both obvious scopes were tried
    # and BOTH STOP THE MODEM TRAINING AT ALL -- 180 s, no CONNECT:
    #
    #   all twelve            no train
    #   the three gh*Client   no train
    #   ghMemMgrClient alone  no train  (re-measured on an idle machine, and
    #                                    with the per-module symbols verified
    #                                    correct: seven separate BSS objects,
    #                                    one store each, all 279 loads resolving
    #                                    to the storing module's own copy)
    #
    # So the modules do NOT each register their own client here, whatever the
    # 2.2 loader did: one of them registers and the rest reach it through the
    # merged global. Splitting the handle leaves those modules with a zero one.
    # (MemMgr_Alloc does treat zero as "use the default client", so the failure
    # is not simply a null handle -- something else in the chain needs the real
    # one. RTMgr and StatMgr have no such fallback and are the likelier cause.)
    #
    # The merge is still wrong and is still the root of task #49's remaining
    # crash: one module's teardown unregisters the client every module is using,
    # after which operator new passes a handle MemMgr_Alloc cannot find. Fixing
    # it properly means understanding which module registers what, and when --
    # not renaming symbols and hoping.
    #
    # Left as a list so the experiment is one word away, and empty so nobody
    # runs it by accident.
    # ------------------------------------------------------------------
    PRIVATE_COMMON=""
    nm -f sysv --defined-only "$src" \
        | awk -F'|' 'NR>6 && NF>6 {
              name=$1; cls=$3; gsub(/ /,"",name); gsub(/ /,"",cls);
              if (cls == "C") print name;
          }' | sort -u > "$OBJ/$m.common"

    privatise=()
    for sym in $PRIVATE_COMMON; do
        grep -qx "$sym" "$OBJ/$m.common" || continue
        privatise+=(--redefine-sym "$sym=${sym}__$m")
    done
    objcopy "${extra[@]}" "${weaken[@]}" "${privatise[@]}" \
            --localize-symbols="$OBJ/$m.local" \
            --redefine-sym "init_module=hsf_init_$m" \
            --redefine-sym "cleanup_module=hsf_cleanup_$m" \
            "$src" "$dst"

    printf "   %-18s %4d localised, %d exported, %d common privatised\n" \
        "$m" "$(wc -l < "$OBJ/$m.local")" "$(( $(wc -l < "$OBJ/$m.keep") - 2 ))" \
        "$(( ${#privatise[@]} / 2 ))"
done

echo "== neutralising privileged instructions =="
python3 "$TOP/tools/depriv.py" $(for m in $MODULES; do echo "$OBJ/$m.o"; done)

echo "== compiling support code =="
CFLAGS="-m32 -g -O1 -fno-strict-aliasing -Wall -Wno-unused-parameter -Wno-builtin-declaration-mismatch -I$TOP/third_party/slopmodem-pstn-model/include"
gcc $CFLAGS -c "$TOP/src/kstubs.c" -o "$OBJ/kstubs.o"
gcc $CFLAGS -c "$TOP/src/hwloop.c" -o "$OBJ/hwloop.o"
if [ -n "${HSF_FORMAT_SHIM:-}" ]; then
    gcc $CFLAGS -c "$TOP/src/dbgscr_format.c" -o "$OBJ/dbgscr_format.o"
    echo "   CDbgScr::Format shim ENABLED (HSF_FORMAT_SHIM) -- see docs 9.11"
else
    : > "$OBJ/dbgscr_format.c.empty"; gcc $CFLAGS -x c -c /dev/null -o "$OBJ/dbgscr_format.o"
fi
gcc $CFLAGS -c "$TOP/src/pair.c"   -o "$OBJ/pair.o"
gcc $CFLAGS -c "$TOP/src/pty.c"    -o "$OBJ/pty.o"
gcc $CFLAGS -c "$TOP/src/exchange.c" -o "$OBJ/exchange.o"
gcc $CFLAGS -c "$TOP/src/sipmode.c" -o "$OBJ/sipmode.o"
gcc $CFLAGS -c "$TOP/src/modemlink.c" -o "$OBJ/modemlink.o"
gcc $CFLAGS -c "$TOP/src/link.c" -o "$OBJ/link.o"
gcc $CFLAGS -c "$TOP/src/resample.c" -o "$OBJ/resample.o"
gcc $CFLAGS -c "$TOP/src/chirp.c"   -o "$OBJ/chirp.o"
gcc $CFLAGS -c "$TOP/src/probe.c"   -o "$OBJ/probe.o"
gcc $CFLAGS -c "$TOP/src/probemode.c"   -o "$OBJ/probemode.o"
gcc $CFLAGS -c "$TOP/src/wavio.c"   -o "$OBJ/wavio.o"
gcc $CFLAGS -c "$TOP/src/dmframe.c"  -o "$OBJ/dmframe.o"
gcc $CFLAGS -c "$TOP/src/g711.c"    -o "$OBJ/g711.o"
gcc $CFLAGS -c "$TOP/third_party/slopmodem-pstn-model/src/g711.c" -o "$OBJ/vbt_g711.o"
gcc $CFLAGS -c "$TOP/third_party/slopmodem-pstn-model/src/loop.c" -o "$OBJ/vbt_loop.o"
gcc $CFLAGS -c "$TOP/third_party/slopmodem-pstn-model/src/profile.c" -o "$OBJ/vbt_profile.o"
gcc $CFLAGS -c "$TOP/src/impair.c"  -o "$OBJ/impair.o"
gcc $CFLAGS -c "$TOP/src/echo.c"      -o "$OBJ/echo.o"
gcc $CFLAGS -c "$TOP/src/linemodel.c" -o "$OBJ/linemodel.o"
gcc $CFLAGS -c "$TOP/src/drift.c"   -o "$OBJ/drift.o"
gcc $CFLAGS -c "$TOP/src/memtrack.c" -o "$OBJ/memtrack.o"
gcc $CFLAGS -c "$TOP/src/memguard.c" -o "$OBJ/memguard.o"
gcc $CFLAGS -c "$TOP/src/main.c"   -o "$OBJ/main.o"

echo "== linking =="
gcc -m32 -g -no-pie -o "$OUTPUT" \
    "$OBJ/main.o" "$OBJ/kstubs.o" "$OBJ/hwloop.o" "$OBJ/dbgscr_format.o" "$OBJ/pair.o" "$OBJ/pty.o" "$OBJ/link.o" "$OBJ/modemlink.o" "$OBJ/exchange.o" "$OBJ/sipmode.o" "$OBJ/probe.o" "$OBJ/chirp.o" "$OBJ/probemode.o" "$OBJ/wavio.o" "$OBJ/dmframe.o" "$OBJ/resample.o" "$OBJ/g711.o" "$OBJ/vbt_g711.o" "$OBJ/vbt_loop.o" "$OBJ/vbt_profile.o" "$OBJ/impair.o" "$OBJ/linemodel.o" "$OBJ/drift.o" "$OBJ/echo.o" "$OBJ/memguard.o" "$OBJ/memtrack.o" \
    $(for m in $MODULES; do echo "$OBJ/$m.o"; done) \
    -Wl,--no-as-needed -lm -lpthread

echo "== self-tests =="
gcc -m32 -O2 -o "$TOP/build/t_resample" "$TOP/tools/t_resample.c" \
    "$TOP/src/resample.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_dmframe"  "$TOP/tools/t_dmframe.c" \
    "$TOP/src/dmframe.c" "$TOP/src/resample.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_g711" "$TOP/tools/t_g711.c" "$TOP/src/g711.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_impair" "$TOP/tools/t_impair.c" "$TOP/src/impair.c" "$TOP/src/drift.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_echo" "$TOP/tools/t_echo.c" "$TOP/src/echo.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_chirp" "$TOP/tools/t_chirp.c" "$TOP/src/chirp.c" "$TOP/src/echo.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_linemodel" "$TOP/tools/t_linemodel.c" "$TOP/src/linemodel.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_drift" "$TOP/tools/t_drift.c" "$TOP/src/drift.c" -lm
# asrc.c is only linked into hsfsip (64-bit), but its self-test belongs here:
# build.sh is what everyone runs, and the ASRC is the piece section 5 says
# decides whether V.34 survives a real RTP path.
gcc -m32 -O2 -I"$TOP/src" -o "$TOP/build/t_asrc" "$TOP/tools/t_asrc.c" \
    "$TOP/src/asrc.c" "$TOP/src/drift.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_sipmode" "$TOP/tools/t_sipmode.c" \
    "$TOP/src/sipmode.c" "$TOP/src/dmframe.c" "$TOP/src/resample.c" "$TOP/src/wavio.c" \
    "$TOP/src/link.c" -lm

gcc -m32 -O2 -o "$TOP/build/t_probe" "$TOP/tools/t_probe.c" \
    "$TOP/src/probe.c" "$TOP/src/wavio.c" "$TOP/src/g711.c" \
    "$TOP/src/linemodel.c" "$TOP/src/impair.c" "$TOP/src/drift.c" -lm

echo "== done: $OUTPUT =="
