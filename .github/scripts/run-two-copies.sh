#!/usr/bin/env bash
#
# run-two-copies.sh
# Starts two copies of one test binary at the same moment and fails unless
# both pass. Two copies used to bind the same ports and hear each other's
# packets (#254); each process now takes its own port lane (Tests/TestPorts.h).
#
#   .github/scripts/run-two-copies.sh [build-dir] [test-binary]

set -euo pipefail

BUILD="${1:-build}"
TEST="${2:-TestCriticalPathRegressions}"
binary="$BUILD/Tests/$TEST"
[[ -x "$binary" ]] || { echo "ERROR: $binary not found" >&2; exit 1; }

logs="$(mktemp -d "${TMPDIR:-/tmp}/aes67-two-copies.XXXXXX")"
trap 'rm -rf "$logs"' EXIT

# Run where ctest would, so relative paths behave the same
cd "$BUILD/Tests"
"./$TEST" >"$logs/a.log" 2>&1 &
first=$!
"./$TEST" >"$logs/b.log" 2>&1 &
second=$!

# 77 is a pass with checks skipped (Tests/TestSkip.h)
passed() {
    local code=0
    wait "$1" || code=$?
    [[ $code -eq 0 || $code -eq 77 ]]
}

status=0
passed "$first" || { echo "First copy failed:"; cat "$logs/a.log"; status=1; }
passed "$second" || { echo "Second copy failed:"; cat "$logs/b.log"; status=1; }
if [[ $status -eq 0 ]]; then
    if grep -q "SKIPPED:" "$logs/a.log" "$logs/b.log"; then
        echo "Neither copy of $TEST failed, but checks were skipped:"
        grep -h "SKIPPED:" "$logs/a.log" "$logs/b.log" | sort -u
    else
        echo "Both copies of $TEST passed"
    fi
    tail -n 3 "$logs/a.log" "$logs/b.log"
fi
exit "$status"
