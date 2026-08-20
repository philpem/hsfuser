#!/bin/bash
# Compatibility entry point. The implementation is the Makefile target.
set -euo pipefail
TOP="$(cd "$(dirname "$0")" && pwd)"
exec make -C "$TOP" \
    NEWER_BIN="${HSF_OUTPUT:-$TOP/build/hsfuser}" newer
