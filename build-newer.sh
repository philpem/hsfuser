#!/bin/bash
set -eu

TOP="$(cd "$(dirname "$0")" && pwd)"
OUTPUT="${HSF_OUTPUT:-$TOP/build/hsfuser}"
BLOB="$TOP/third_party/hsfmodem/hsfengine-i386.O"
OBJ="$TOP/build/obj-newer"
LINK_BLOB="$OBJ/hsfengine-i386.o"

test -f "$BLOB" || { echo "missing local newer blob: $BLOB" >&2; exit 1; }
mkdir -p "$OBJ" "$TOP/build" "$(dirname "$OUTPUT")"
cp "$BLOB" "$LINK_BLOB"
# The imported object has a 12-byte legacy .ctors section.  Modern GCC also
# contributes constructor metadata, and GNU ld rejects the merged section
# when it is named .ctors.  HsfEngineInit walks this section explicitly, so
# rename it (and its relocation section) without changing its contents.
objcopy --rename-section .ctors=.hsf_ctors \
        --rename-section .rel.ctors=.rel.hsf_ctors "$LINK_BLOB"

CFLAGS="-m32 -g -O1 -fno-strict-aliasing -Wall -Wextra -Wno-unused-parameter -I$TOP/src -I$TOP/third_party/hsfmodem/include"

echo "== compiling newer HSF userspace adapter =="
gcc $CFLAGS -c "$TOP/src/newer_services.c" -o "$OBJ/newer_services.o"
gcc $CFLAGS -c "$TOP/src/hwloop.c" -o "$OBJ/hwloop.o"
gcc $CFLAGS -c "$TOP/src/link.c" -o "$OBJ/link.o"
gcc $CFLAGS -c "$TOP/src/resample.c" -o "$OBJ/resample.o"
gcc $CFLAGS -c "$TOP/src/dmframe.c" -o "$OBJ/dmframe.o"
gcc $CFLAGS -c "$TOP/src/modemlink.c" -o "$OBJ/modemlink.o"
gcc $CFLAGS -c "$TOP/src/newer_mode.c" -o "$OBJ/newer_mode.o"

echo "== linking local hsfengine-i386.O =="
gcc -m32 -g -no-pie -o "$OUTPUT" \
    "$OBJ/newer_mode.o" "$OBJ/newer_services.o" "$OBJ/hwloop.o" \
    "$OBJ/link.o" "$OBJ/resample.o" "$OBJ/dmframe.o" "$OBJ/modemlink.o" \
    "$LINK_BLOB" -lpthread -lm

echo "== newer blob link complete: $OUTPUT =="
