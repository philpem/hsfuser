#!/bin/bash
# Compatibility entry point. The implementation is the Makefile target.
set -euo pipefail
TOP="$(cd "$(dirname "$0")" && pwd)"
BIN="${HSF_NEWER_BIN:-$TOP/build/hsfuser}"

case "${1:-}" in
    --build-only)
        exec make -C "$TOP" NEWER_BIN="$BIN" newer
        ;;
    --gdb)
        exec make -C "$TOP" NEWER_BIN="$BIN" NEWER_RUNNER=gdb \
            test-newer
        ;;
    "")
        exec make -C "$TOP" NEWER_BIN="$BIN" NEWER_RUNNER=direct \
            test-newer
        ;;
    -h|--help)
        echo "usage: $0 [--build-only|--gdb]"
        echo "Use make newer or make test-newer for the primary interface."
        ;;
    *)
        echo "unknown option: $1" >&2
        exit 2
        ;;
esac
