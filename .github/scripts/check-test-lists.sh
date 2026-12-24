#!/usr/bin/env bash
#
# check-test-lists.sh
# Checks that ctest runs every Tests/Test*.cpp on macOS, and that the Linux
# script runs it too, only compiles it ("compile"), or leaves it out for a
# reason given below. Nothing else notices a test that is missing from a list.
# Needs no build, and runs the same on a Mac as in the Lint job.

set -euo pipefail
cd "$(dirname "$0")/../.."

cmake=Tests/CMakeLists.txt
linux=Tests/Linux/run-portable-tests.sh

# Tests that the Linux script leaves out, each with its reason
not_on_linux() {
    case "$1" in
        # Need Core Audio and libASPL: they run the whole device
        TestChanges | TestClientRoutes | TestControlChannel | TestCriticalPathRegressions | TestExitWithCoreAudio | \
            TestHalExceptions | TestReload) ;;
        # Checks what only macOS has: groups from the directory, access control lists
        TestControlKey) ;;
        # Has a Linux job of its own in ci.yml, servo-scenarios
        TestPtpServoScenarios) ;;
        *) return 1 ;;
    esac
}

failures=0
fail() {
    printf '%s\n' "$1" >&2
    failures=$((failures + 1))
}

for file in Tests/Test*.cpp; do
    name="$(basename "$file" .cpp)"
    if ! grep -qE "^[[:space:]]*add_executable\($name([[:space:]]|\$)" "$cmake" ||
        ! grep -qE "^[[:space:]]*add_test\(NAME [^ ]+ COMMAND ${name}[ )]" "$cmake"; then
        fail "$file never runs on macOS: $cmake needs both add_executable($name ...) and add_test(NAME ${name#Test} COMMAND $name)"
    fi
    if ! not_on_linux "$name" && ! grep -qE "^[[:space:]]*(run|compile) ${name}[[:space:]]+$file([[:space:]]|\$)" "$linux"; then
        fail "$file never runs on Linux: add a line \"run $name $file ...\" to $linux, or, if it can't run there, its name and the reason to not_on_linux in .github/scripts/check-test-lists.sh"
    fi
done

[ "$failures" -eq 0 ] || exit 1
echo "Every test is in $cmake and $linux"
