#!/usr/bin/env bash
#
# ci-jobs.sh
# Decides which jobs of ci.yml a change needs. Reads the output of
# "git diff --no-renames --name-status -z" and prints lines for GITHUB_OUTPUT.
# When it prints nothing, everything runs.
#
#   ci-jobs.sh pull_request|push true|false < changes
#
# The second argument says whether a check that doesn't run may be reported as
# passed. When it may not, the Linux jobs run even for a text-only change.
#
# The rules come from the CMake files. A path that isn't listed runs
# everything, so a new directory needs no entry here to be tested.
# test-ci-jobs.sh has the examples.

set -euo pipefail

event="$1"
may_report="$2"

# Whether a file, or a file of the project that it includes, uses threads. The
# includes count because some test helpers start a thread in their header. When
# it can't follow an include, the answer is yes. A <...> name that the project
# doesn't have is a system or library header.
uses_threads() {
    local files=("$1") i=0 file line name dir header
    local include='^[[:space:]]*#[[:space:]]*(include|import)'
    while [ "$i" -lt "${#files[@]}" ]; do
        file="${files[$i]}"
        i=$((i + 1))
        [ -r "$file" ] || return 0
        if grep -qE '<(thread|future|pthread\.h)>|std::(jthread|thread|async)|pthread_create|dispatch_|fork\(' "$file"; then
            return 0
        fi
        # Each line is " or < and the name, or ? for an include in another form
        while IFS= read -r line; do
            name="${line:1}"
            header=""
            for dir in "$(dirname "$file")" .; do
                [ -f "$dir/$name" ] || continue
                header="$(cd "$(dirname "$dir/$name")" && pwd -P)/$(basename "$name")"
                break
            done
            if [ -z "$header" ]; then
                [ "${line:0:1}" = "<" ] || return 0
                continue
            fi
            # Each file once: headers can include each other
            printf '%s\n' "${files[@]}" | grep -xF -- "$header" >/dev/null || files+=("$header")
        done < <(sed -nE -e "/$include/!d" \
            -e "s/${include}[[:space:]]*\"([^\"]+)\".*/\"\\2/p" -e t \
            -e "s/${include}[[:space:]]*<([^>]+)>.*/<\\2/p" -e t \
            -e 's/.*/?/p' "$file")
    done
    return 1
}

changed=false
text_only=true
release=false
sanitizers=false
threads=false
tidy=false

while IFS= read -r -d '' status && IFS= read -r -d '' path; do
    # %q: a line break in a name must not start a line of its own in the log
    printf '%q %q\n' "$status" "$path" >&2
    changed=true

    # Text that no build or test reads for its content. The installer shows
    # LICENSE and the third-party notices; ci.yml checks those two on Linux
    # when macOS (release) doesn't run. Deleting a file is not a text change:
    # README.md and LICENSE have to be there.
    case "$status $path" in
        [AM]" "*.md | [AM]" LICENSE" | [AM]" NOTICE" | [AM]" Installer/third-party-licenses.txt") continue ;;
        # The charts and data of Docs/StabilityTest.md
        [AM]" Docs/StabilityTest/"*.svg | [AM]" Docs/StabilityTest/"*.csv) continue ;;
    esac
    text_only=false

    case "$path" in
        # The jobs themselves
        .github/workflows/ci.yml | .github/scripts/ci-jobs.sh | .github/scripts/last-tested-commit.sh)
            release=true; sanitizers=true; threads=true; tidy=true ;;

        # Nothing in a macOS job reads these. The Linux jobs run Tests/Linux
        # and replay Tests/Fuzz; CMake builds neither.
        .github/workflows/* | .github/ISSUE_TEMPLATE/* | .github/dependabot.yml | .github/actionlint.yaml | .gitignore | \
        .github/scripts/load-test-summary.py | .github/scripts/test-ci-jobs.sh | \
        .github/scripts/check-release-tag.sh | .github/scripts/report-fuzz-failure.sh | \
        .github/scripts/test-workflow-scripts.sh | .github/scripts/check-test-lists.sh | \
        Tests/Fuzz/* | Tests/Linux/*) ;;
        .github/scripts/clang-tidy-changed.py) tidy=true ;;

        # Only the release job builds the Manager app and the package, and
        # runs these scripts. ctest has the Manager app's helper tests and two
        # of the Installer tests in all three jobs, but no sanitizer reaches
        # swiftc or bash. CMake builds the probes only with BUILD_SPIKES.
        ManagerApp/* | Installer/* | Tests/Installer/* | Docs/Examples/*.sdp | \
        .github/scripts/check-bundle.sh | .github/scripts/check-install.sh | \
        .github/scripts/check-package.sh | .github/scripts/run-two-copies.sh | \
        Tools/hardware-report.sh | Tests/test-hardware-report.sh | \
        Tools/SandboxProbe/* | Tools/StorageProbe/* | \
        Tools/ClockProbe/ClockProbe.cpp | Tools/ClockProbe/Info.plist.in)
            release=true ;;

        # Built in every job and run in none. The sanitizers job is a Debug
        # build: it compiles the assert()s, and it links code that the Release
        # build strips, so a missing library can show only there.
        Tests/LoadTest.cpp | Tests/BenchmarkIOHandler.cpp | \
        Examples/*.cpp | Tools/AES67TestSender.cpp | Tools/AES67TestReceiver.cpp | \
        Tools/ClockProbe/ClockProbeClient.cpp)
            release=true; sanitizers=true ;;

        # Tests that start no thread and link no source that does, so
        # ThreadSanitizer has nothing to find, unless the change adds one or
        # includes a helper that does
        Tests/PtpServoSimulation.h | Tests/TestPtpServo*.cpp | \
        Tests/TestPtpMessages.cpp | Tests/TestPtpBestMaster.cpp | Tests/TestPtpSyncPairer.cpp | \
        Tests/TestPtpDelayReqTimes.cpp | Tests/TestPtpPathDelayMonitor.cpp | Tests/TestPtpSilence.cpp | \
        Tests/TestPtpOtherDomains.cpp | Tests/TestPtpOwnSends.cpp | Tests/TestPtpClockControl.cpp | Tests/TestPtpSettings.cpp | \
        Tests/TestSDPParser.cpp | Tests/TestChannelMapper.cpp | Tests/TestUBFixes.cpp | \
        Tests/TestTimestampContinuity.cpp | Tests/TestCodecBitExact.cpp | Tests/TestDoPDecoder.cpp | \
        Tests/TestStreamSetup.cpp | Tests/TestToolChecks.cpp | Tests/TestRtcp.cpp)
            release=true; sanitizers=true
            if [ -f "$path" ] && uses_threads "$path"; then threads=true; fi ;;

        # The rest of what CMake builds and ctest runs
        Driver/* | NetworkEngine/* | Shared/* | Tests/* | Tools/* | Examples/* | cmake/* | CMakeLists.txt | VERSION.txt)
            release=true; sanitizers=true; threads=true ;;

        *) release=true; sanitizers=true; threads=true; tidy=true ;;
    esac

    # clang-tidy reads the added lines of .cpp and .cc files that the default
    # configuration builds. It skips the others.
    case "$status $path" in
        "D "* | *" Tests/Fuzz/"* | *" Tools/SandboxProbe/"* | *" Tools/StorageProbe/"* | *" Tools/ClockProbe/ClockProbe.cpp") ;;
        *.cpp | *.cc) tidy=true ;;
    esac
done

# An entry without its end was cut off, so the list can miss more
[ -z "$status" ] || exit 0
[ "$changed" = true ] || exit 0
# A run on main tests everything, except when only text changed
if [ "$event" = push ] && [ "$text_only" = false ]; then exit 0; fi

# Keep these names in step with the jobs in ci.yml
jobs=()
skipped=()
for job in release:"$release" sanitizers:"$sanitizers" thread-sanitizer:"$threads"; do
    if [ "${job#*:}" = true ]; then jobs+=("${job%%:*}"); else skipped+=("macOS (${job%%:*})"); fi
done
if [ "$text_only" = true ]; then
    skipped+=("Linux portable tests (g++)" "Linux portable tests (clang++)")
fi

json() {
    local list=""
    for item in "$@"; do list+="${list:+, }\"$item\""; done
    echo "[$list]"
}

echo "macos_jobs=$(json ${jobs[@]+"${jobs[@]}"})"
echo "clang_tidy=$tidy"
if [ "$may_report" = true ]; then
    echo "text_only=$text_only"
    echo "skipped_checks=$(json ${skipped[@]+"${skipped[@]}"})"
fi
