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
mkdir -p "$OBJ"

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

    # dbgscr_mod's SCR trace is switched on by a module parameter, which
    # insmod used to patch by name. We link statically, so expose the symbol
    # and let the harness set it before calling init.
    extra=()
    if [ "$m" = "dbgscr_mod" ]; then
        extra=(--globalize-symbol=scr_file_name --globalize-symbol=scr_active)
    fi
    objcopy "${extra[@]}" --localize-symbols="$OBJ/$m.local" \
            --redefine-sym "init_module=hsf_init_$m" \
            --redefine-sym "cleanup_module=hsf_cleanup_$m" \
            "$src" "$dst"

    printf "   %-18s %4d localised, %d exported\n" \
        "$m" "$(wc -l < "$OBJ/$m.local")" "$(( $(wc -l < "$OBJ/$m.keep") - 2 ))"
done

echo "== neutralising privileged instructions =="
python3 "$TOP/tools/depriv.py" $(for m in $MODULES; do echo "$OBJ/$m.o"; done)

echo "== compiling support code =="
CFLAGS="-m32 -g -O1 -fno-strict-aliasing -Wall -Wno-unused-parameter -Wno-builtin-declaration-mismatch"
gcc $CFLAGS -c "$TOP/src/kstubs.c" -o "$OBJ/kstubs.o"
gcc $CFLAGS -c "$TOP/src/hwloop.c" -o "$OBJ/hwloop.o"
gcc $CFLAGS -c "$TOP/src/pair.c"   -o "$OBJ/pair.o"
gcc $CFLAGS -c "$TOP/src/pty.c"    -o "$OBJ/pty.o"
gcc $CFLAGS -c "$TOP/src/exchange.c" -o "$OBJ/exchange.o"
gcc $CFLAGS -c "$TOP/src/sipmode.c" -o "$OBJ/sipmode.o"
gcc $CFLAGS -c "$TOP/src/modemlink.c" -o "$OBJ/modemlink.o"
gcc $CFLAGS -c "$TOP/src/link.c" -o "$OBJ/link.o"
gcc $CFLAGS -c "$TOP/src/resample.c" -o "$OBJ/resample.o"
gcc $CFLAGS -c "$TOP/src/probe.c"   -o "$OBJ/probe.o"
gcc $CFLAGS -c "$TOP/src/probemode.c"   -o "$OBJ/probemode.o"
gcc $CFLAGS -c "$TOP/src/wavio.c"   -o "$OBJ/wavio.o"
gcc $CFLAGS -c "$TOP/src/dmframe.c"  -o "$OBJ/dmframe.o"
gcc $CFLAGS -c "$TOP/src/g711.c"    -o "$OBJ/g711.o"
gcc $CFLAGS -c "$TOP/src/impair.c"  -o "$OBJ/impair.o"
gcc $CFLAGS -c "$TOP/src/linemodel.c" -o "$OBJ/linemodel.o"
gcc $CFLAGS -c "$TOP/src/drift.c"   -o "$OBJ/drift.o"
gcc $CFLAGS -c "$TOP/src/main.c"   -o "$OBJ/main.o"

echo "== linking =="
gcc -m32 -g -no-pie -o "$TOP/build/hsfuser" \
    "$OBJ/main.o" "$OBJ/kstubs.o" "$OBJ/hwloop.o" "$OBJ/pair.o" "$OBJ/pty.o" "$OBJ/link.o" "$OBJ/modemlink.o" "$OBJ/exchange.o" "$OBJ/sipmode.o" "$OBJ/probe.o" "$OBJ/probemode.o" "$OBJ/wavio.o" "$OBJ/dmframe.o" "$OBJ/resample.o" "$OBJ/g711.o" "$OBJ/impair.o" "$OBJ/linemodel.o" "$OBJ/drift.o" \
    $(for m in $MODULES; do echo "$OBJ/$m.o"; done) \
    -Wl,--no-as-needed -lm -lpthread

echo "== self-tests =="
gcc -m32 -O2 -o "$TOP/build/t_resample" "$TOP/tools/t_resample.c" \
    "$TOP/src/resample.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_dmframe"  "$TOP/tools/t_dmframe.c" \
    "$TOP/src/dmframe.c" "$TOP/src/resample.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_g711" "$TOP/tools/t_g711.c" "$TOP/src/g711.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_impair" "$TOP/tools/t_impair.c" "$TOP/src/impair.c" "$TOP/src/drift.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_linemodel" "$TOP/tools/t_linemodel.c" "$TOP/src/linemodel.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_drift" "$TOP/tools/t_drift.c" "$TOP/src/drift.c" -lm
gcc -m32 -O2 -o "$TOP/build/t_sipmode" "$TOP/tools/t_sipmode.c" \
    "$TOP/src/sipmode.c" "$TOP/src/dmframe.c" "$TOP/src/resample.c" "$TOP/src/wavio.c" \
    "$TOP/src/link.c" -lm

gcc -m32 -O2 -o "$TOP/build/t_probe" "$TOP/tools/t_probe.c" \
    "$TOP/src/probe.c" "$TOP/src/wavio.c" "$TOP/src/g711.c" \
    "$TOP/src/linemodel.c" "$TOP/src/impair.c" "$TOP/src/drift.c" -lm

echo "== done: $TOP/build/hsfuser =="
