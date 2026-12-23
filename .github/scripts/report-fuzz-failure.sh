#!/usr/bin/env bash
#
# report-fuzz-failure.sh
# Opens an issue for a nightly fuzz run that failed, unless one with the same
# title is open. A crash and any other failure have different titles, so an
# open issue about a failed build doesn't hide a crash.
#
#   .github/scripts/report-fuzz-failure.sh <crashes directory>     (needs gh)

set -euo pipefail

crashes="$(ls -A "$1" 2>/dev/null || true)"
if [ -n "$crashes" ]; then
    title="Nightly fuzzing found a crash"
else
    title="Nightly fuzzing failed without a crash"
fi

# The search also finds titles that only look alike
open="$(gh issue list --state open --search "$title in:title" --json title --jq '.[].title')"
if grep -qxF -- "$title" <<< "$open"; then
    echo "Issue already open; adding this run to it is left to the triager."
    exit 0
fi

body="$(mktemp)"
trap 'rm -f "$body"' EXIT
{
    echo "The nightly fuzzer run on ${GITHUB_SHA} failed."
    echo
    echo "Run: ${GITHUB_SERVER_URL}/${GITHUB_REPOSITORY}/actions/runs/${GITHUB_RUN_ID}"
    echo
    if [ -n "$crashes" ]; then
        echo "Crashes (also uploaded as the \`fuzz-crashes\` artifact):"
        echo '```'
        printf '%s\n' "$crashes"
        echo '```'
        echo
        echo "Reproduce with \`build-fuzz/<Target> <file>\`; once fixed, commit the input to \`Tests/Fuzz/corpus/<target>/\`."
    else
        echo "It left no crash file, so something else failed, for example the build of a fuzz target. The run's log says what."
    fi
} > "$body"
gh issue create --title "$title" --body-file "$body"
