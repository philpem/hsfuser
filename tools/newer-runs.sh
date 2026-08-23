#!/bin/bash
#
# Repeat `make test-newer` and report a pass rate.
#
# The newer integration test fails intermittently, so a single run says almost
# nothing: at a 50% pass rate, three consecutive passes happen one time in
# eight. Any claim that a change fixed (or broke) the test needs a rate over
# enough runs to tell those apart, measured the same way before and after.
#
#   usage: tools/newer-runs.sh <count> <label> [make args...]
#
# Logs land in build/test-results/batch-<label>/run-NN/, and the summary in
# build/test-results/batch-<label>/summary.txt.
set -u

count=${1:?usage: newer-runs.sh <count> <label> [make args...]}
label=${2:?usage: newer-runs.sh <count> <label> [make args...]}
shift 2

top=$(cd -- "$(dirname -- "$0")/.." && pwd)
batch="$top/build/test-results/batch-$label"
mkdir -p "$batch"
summary="$batch/summary.txt"

{
    echo "batch:   $label"
    echo "commit:  $(git -C "$top" rev-parse --short HEAD) $(git -C "$top" describe --always --dirty)"
    echo "runs:    $count"
    echo "make:    $*"
    echo "started: $(date -u --iso-8601=seconds)"
} > "$summary"

pass=0
for ((i = 1; i <= count; i++)); do
    dir=$(printf '%s/run-%02d' "$batch" "$i")
    rm -rf "$dir"
    if make -C "$top" test-newer NEWER_LOGDIR="$dir" "$@" >"$dir.make.log" 2>&1; then
        result=PASS
        ((pass++))
    else
        result="FAIL"
    fi
    # The exchange's own verdict is more informative than the exit status.
    verdict=$(grep -ah 'newer exchange\] blocks=' "$dir/run.log" 2>/dev/null | tail -1)
    printf 'run %02d: %-4s %s\n' "$i" "$result" "${verdict:-<no summary: run did not reach its block limit>}" \
        | tee -a "$summary"
done

printf '\n%s: %d/%d passed (%d%%)\n' "$label" "$pass" "$count" "$((pass * 100 / count))" \
    | tee -a "$summary"
echo "finished: $(date -u --iso-8601=seconds)" >> "$summary"
echo "summary: $summary"
