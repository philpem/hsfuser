#!/bin/bash
set -euo pipefail

TOP="$(cd "$(dirname "$0")" && pwd)"
TIMEOUT_S="${HSF_NEWER_TIMEOUT:-180}"
STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
LOGDIR="${HSF_NEWER_LOGDIR:-$TOP/build/test-results/newer-$STAMP}"
NEWER_BIN="${HSF_NEWER_BIN:-$TOP/build/hsfuser}"
RUNNER="direct"

usage() {
    cat <<EOF
usage: $0 [--build-only] [--gdb]

Build and run the newer hsfmodem blob diagnostic.  Output is saved under
build/test-results/ (or HSF_NEWER_LOGDIR).

  --build-only  compile and link, but do not start the blob
  --gdb         run the diagnostic through gdb and save a backtrace on fault

The direct runner is useful on a normal host.  Use --gdb in restricted
containers where the 32-bit blob's privileged-instruction probe is trapped.
EOF
}

BUILD_ONLY=0
while (($#)); do
    case "$1" in
        --build-only) BUILD_ONLY=1 ;;
        --gdb) RUNNER=gdb ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

mkdir -p "$LOGDIR"
BUILD_LOG="$LOGDIR/build.log"
RUN_LOG="$LOGDIR/run.log"
REPORT="$LOGDIR/report.txt"

{
    echo "hsfuser newer-blob test"
    echo "started: $(date -u --iso-8601=seconds)"
    echo "worktree: $TOP"
    echo "branch: $(git -C "$TOP" branch --show-current)"
    echo "commit: $(git -C "$TOP" rev-parse HEAD)"
    echo "timeout: ${TIMEOUT_S}s"
    echo "runner: $RUNNER"
    echo "logdir: $LOGDIR"
} >"$REPORT"

echo "== building newer blob (log: $BUILD_LOG) =="
if HSF_BLOB=newer HSF_OUTPUT="$NEWER_BIN" "$TOP/build.sh" >"$BUILD_LOG" 2>&1; then
    echo "build: PASS" | tee -a "$REPORT"
else
    rc=$?
    echo "build: FAIL (exit $rc)" | tee -a "$REPORT"
    exit "$rc"
fi

if ((BUILD_ONLY)); then
    echo "run: SKIPPED (--build-only)" | tee -a "$REPORT"
    exit 0
fi

echo "== running newer blob diagnostic (log: $RUN_LOG) =="
set +e
if [[ "$RUNNER" == gdb ]]; then
    timeout --signal=TERM "$TIMEOUT_S" \
        gdb -q -batch \
        -ex run -ex 'thread apply all bt 16' \
        --args "$NEWER_BIN" newer-exchange >"$RUN_LOG" 2>&1
else
    timeout --signal=TERM "$TIMEOUT_S" "$NEWER_BIN" newer-exchange \
        >"$RUN_LOG" 2>&1
fi
RUN_RC=$?
set -e

if ((RUN_RC == 0)) &&
   ! grep -Eq 'received signal SIG(SEGV|BUS|ILL|ABRT)|Segmentation fault' "$RUN_LOG" &&
   grep -q '\[newer exchange\].*connect=1/1.*data=0/1.*reply=1/0' "$RUN_LOG"; then
    echo "run: PASS" | tee -a "$REPORT"
else
    if ((RUN_RC == 0)); then
        RUN_RC=4
    fi
    echo "run: FAIL (exit $RUN_RC)" | tee -a "$REPORT"
fi
echo "finished: $(date -u --iso-8601=seconds)" >>"$REPORT"
echo "report: $REPORT"
echo "run log: $RUN_LOG"
exit "$RUN_RC"
