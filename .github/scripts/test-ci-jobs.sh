#!/usr/bin/env bash
#
# test-ci-jobs.sh
# Runs ci-jobs.sh on lists of changed files and compares the jobs it chooses,
# and last-tested-commit.sh on made-up runs of main.

set -euo pipefail
cd "$(dirname "$0")/../.."

failures=0

# expect <what> <event> <may report> <expected output, lines joined by ;> [status path]...
expect() {
    local what="$1" event="$2" may_report="$3" expected="$4" actual
    shift 4
    actual="$({ [ $# -eq 0 ] || printf '%s\0' "$@"; } | .github/scripts/ci-jobs.sh "$event" "$may_report" 2>/dev/null | paste -sd ';' -)"
    if [ "$actual" = "$expected" ]; then
        echo "ok: $what"
    else
        printf 'FAIL: %s\n  expected %s\n  got      %s\n' "$what" "$expected" "$actual"
        failures=$((failures + 1))
    fi
}

# pr <what> <macOS jobs> <clang-tidy> [status path]...: a PR with other changes than text
pr() {
    local what="$1" jobs="$2" tidy="$3" list="" skipped="" job
    shift 3
    for job in release sanitizers thread-sanitizer; do
        case " $jobs " in
            *" $job "*) list+="${list:+, }\"$job\"" ;;
            *) skipped+="${skipped:+, }\"macOS ($job)\"" ;;
        esac
    done
    expect "$what" pull_request true "macos_jobs=[$list];clang_tidy=$tidy;text_only=false;skipped_checks=[$skipped]" "$@"
}

all="release sanitizers thread-sanitizer"
text='macos_jobs=[];clang_tidy=false;text_only=true;skipped_checks=["macOS (release)", "macOS (sanitizers)", "macOS (thread-sanitizer)", "Linux portable tests (g++)", "Linux portable tests (clang++)"]'

expect "a licence change" pull_request true "$text" M LICENSE M README.md M Docs/Step2-Clocking-Plan.md
expect "the third-party notices" pull_request true "$text" M Installer/third-party-licenses.txt
expect "Markdown, with a space and an accent" pull_request true "$text" A "Docs/Réglage du son.md"
expect "the charts and data of the stability test" pull_request true "$text" A Docs/StabilityTest.md A Docs/StabilityTest/cpu.svg M Docs/StabilityTest/sound.csv
expect "text in a draft reports no check" pull_request false "macos_jobs=[];clang_tidy=false" M LICENSE
expect "code in a draft reports no check" pull_request false 'macos_jobs=["release"];clang_tidy=false' M ManagerApp/build.sh
expect "text pushed to main" push true "$text" M README.md
expect "code pushed to main runs everything" push true "" M ManagerApp/Views/MainWindow.swift
expect "an empty diff runs everything" pull_request true ""

# A list that stops in the middle of an entry runs everything
for rest in M 'M\0' 'M\0Docs/Roadm'; do
    # shellcheck disable=SC2059 # the \0 has to become a null byte
    got="$(printf "M\\0LICENSE\\0$rest" | .github/scripts/ci-jobs.sh pull_request true 2>/dev/null)"
    if [ -z "$got" ]; then
        echo "ok: a list cut off after $rest"
    else
        printf 'FAIL: a list cut off after %s\n  got %s\n' "$rest" "$got"
        failures=$((failures + 1))
    fi
done

got="$(printf 'A\0x\n::error::y\0' | .github/scripts/ci-jobs.sh pull_request true 2>&1 >/dev/null)"
if [ "$(printf '%s\n' "$got" | wc -l)" -eq 1 ]; then
    echo "ok: a line break in a name stays on one line of the log"
else
    printf 'FAIL: a line break in a name\n%s\n' "$got"
    failures=$((failures + 1))
fi

pr "a deleted README" "$all" true D README.md
pr "a deleted LICENSE" "$all" true D LICENSE
pr "a LICENSE that is now a symbolic link" "$all" true T LICENSE
pr "a code file renamed to .md" "$all" false D Driver/VolumeScale.cpp A Driver/VolumeScale.md
pr "a script beside the stability test's data" "$all" true A Docs/StabilityTest/report.py
pr "a CSV file elsewhere" "$all" true A Tests2/data.csv
pr "an unknown path" "$all" true A Control/Channel.mm
pr "an unknown path beside a known one" "$all" true M ManagerApp/build.sh A Makefile
pr "the workflow" "$all" true M .github/workflows/ci.yml
pr "another workflow" "" false M .github/workflows/fuzz.yml
pr "the runner names for actionlint" "" false M .github/actionlint.yaml
pr "clang-tidy's script" "" true M .github/scripts/clang-tidy-changed.py
pr "the release and fuzz report scripts" "" false M .github/scripts/check-release-tag.sh M .github/scripts/report-fuzz-failure.sh M .github/scripts/test-workflow-scripts.sh
pr "the check of the test lists" "" false M .github/scripts/check-test-lists.sh
pr "the libASPL clone" "$all" true M .github/scripts/clone-libaspl.sh
pr "a script that all three jobs run" "$all" true M .github/scripts/test-summary.py

pr "the Manager app" "release" false M ManagerApp/Views/MainWindow.swift M ManagerApp/build.sh M README.md
pr "the Manager app and the test list" "$all" false M ManagerApp/build.sh M Tests/CMakeLists.txt
pr "the installer" "release" false M Installer/uninstall.sh M Tests/Installer/test-uninstall.sh
pr "an example SDP file" "release" false M Docs/Examples/riedel_artist_8ch.sdp

pr "a test with threads" "$all" true M Tests/TestCriticalPathRegressions.cpp
pr "a test without threads" "release sanitizers" true M Tests/TestSDPParser.cpp
pr "the servo simulations" "release sanitizers" true M Tests/TestPtpServoScenarios.cpp M Tests/PtpServoSimulation.h
pr "a shared test header" "$all" false M Tests/TestPorts.h
pr "a new test" "$all" true A Tests/TestNew.cpp M Tests/CMakeLists.txt
pr "the load test" "release sanitizers" true M Tests/LoadTest.cpp M .github/workflows/load-test.yml
pr "the IO benchmark" "release sanitizers" true M Tests/BenchmarkIOHandler.cpp
pr "the fuzz targets" "" false M Tests/Fuzz/FuzzJson.cpp A Tests/Fuzz/corpus/json/new.json
pr "the Linux test script" "" false M Tests/Linux/run-portable-tests.sh

pr "the driver" "$all" true M Driver/AES67Device.cpp M Driver/AES67Device.h
pr "a driver header" "$all" false M NetworkEngine/RTP/RTPReceiver.h
pr "aes67ctl" "$all" true M Tools/aes67ctl/main.cpp
pr "an example program" "release sanitizers" true M Examples/SimpleSDPParse.cpp
pr "a probe" "release" false M Tools/SandboxProbe/SandboxProbe.cpp
pr "the version" "$all" false M VERSION.txt

# A listed test that uses threads needs ThreadSanitizer. In a copy, so that the
# checkout stays as it is.
copy="$(mktemp -d)"
trap 'rm -rf "$copy"' EXIT
cp -R Driver NetworkEngine Shared Tests Tools "$copy"

# listed <what> <macOS jobs, as JSON> <line to add to TestSDPParser.cpp>
listed() {
    local what="$1" expected="macos_jobs=[$2]" got
    { cat Tests/TestSDPParser.cpp; echo "$3"; } > "$copy/Tests/TestSDPParser.cpp"
    # sed reads to the end. head would close the pipe while ci-jobs.sh still
    # writes, and that broken pipe would stop this test.
    got="$(printf '%s\0' M Tests/TestSDPParser.cpp | (cd "$copy" && "$OLDPWD/.github/scripts/ci-jobs.sh" pull_request false 2>/dev/null) | sed -n 1p)"
    if [ "$got" = "$expected" ]; then
        echo "ok: $what"
    else
        printf 'FAIL: %s\n  expected %s\n  got      %s\n' "$what" "$expected" "$got"
        failures=$((failures + 1))
    fi
}

with_threads='"release", "sanitizers", "thread-sanitizer"'
listed "a listed test that now starts a thread" "$with_threads" 'std::thread worker([] {});'
for helper in RtspTestServer.h PtpTestMaster.h RxTestSupport.h SapTestSupport.h; do
    listed "a listed test that now includes $helper" "$with_threads" "#include \"$helper\""
done
echo '#include "RtspTestServer.h"' > "$copy/Tests/Wrapper.h"
listed "a helper that includes another helper" "$with_threads" '#include "Wrapper.h"'
listed "a helper included with angle brackets" "$with_threads" '#include <Tests/RtspTestServer.h>'
listed "a system header" '"release", "sanitizers"' '#include <sys/socket.h>'
listed "an include that is not found" "$with_threads" '#include "NoSuchHelper.h"'
listed "a comment before the included name" "$with_threads" '#include /* server */ "RtspTestServer.h"'
echo > "$copy/Tests/Unreadable.h"
chmod 000 "$copy/Tests/Unreadable.h"
listed "a helper that can't be read" "$with_threads" '#include "Unreadable.h"'
printf '#include "%s"\n' LoopB.h > "$copy/Tests/LoopA.h"
printf '#include "%s"\n' LoopA.h > "$copy/Tests/LoopB.h"
listed "headers that include each other" '"release", "sanitizers"' '#include "LoopA.h"'

# last-tested-commit.sh, with a gh that prints files instead of asking GitHub
mkdir "$copy/bin" "$copy/api"
cat > "$copy/bin/gh" <<'GH'
#!/usr/bin/env bash
case "$2" in
    */workflows/ci.yml/runs*) cat "$FAKE_API/runs" ;;
    */jobs*) id="${2%/jobs*}"; cat "$FAKE_API/${id##*/}" ;;
    *) exit 1 ;;
esac
GH
chmod +x "$copy/bin/gh"

# run <id> <conclusion> [job=conclusion]...: a run in which the other jobs passed
run() {
    local id="$1" conclusion="$2" name result change
    shift 2
    echo "{\"id\": $id, \"conclusion\": \"$conclusion\", \"head_sha\": \"commit$id\"}" >> "$copy/api/list"
    for name in "macOS (release)" "macOS (sanitizers)" "macOS (thread-sanitizer)" \
        "Linux portable tests (g++)" "Linux portable tests (clang++)" "PTP servo scenarios" \
        "Portable coverage" "Lint" "clang-tidy (changed lines)"; do
        result=success
        for change in "$@"; do [ "${change%=*}" != "$name" ] || result="${change##*=}"; done
        [ "$result" = missing ] || echo "{\"name\": \"$name\", \"conclusion\": \"$result\"}"
    done | jq -s '{jobs: .}' > "$copy/api/$id"
}

# base <what> <expected commit>: checks the runs listed since the last base
base() {
    local what="$1" expected="$2" got
    jq -s '{workflow_runs: .}' "$copy/api/list" > "$copy/api/runs"
    rm "$copy/api/list"
    got="$(PATH="$copy/bin:$PATH" FAKE_API="$copy/api" GITHUB_REPOSITORY=o/r .github/scripts/last-tested-commit.sh)" || got="exit code $?"
    if [ "$got" = "$expected" ]; then
        echo "ok: $what"
    else
        printf 'FAIL: %s\n  expected %s\n  got      %s\n' "$what" "$expected" "$got"
        failures=$((failures + 1))
    fi
}

run 2 success; run 1 success
base "the newest run that passed" commit2
run 2 failure "macOS (release)=failure"; run 1 success
base "a failed macOS job is no base" commit1
run 2 failure "macOS (thread-sanitizer)=failure"; run 1 success
base "nor is a failed thread-sanitizer" commit1
run 3 cancelled; run 2 failure "macOS (sanitizers)=cancelled"; run 1 success
base "nor is a cancelled run or a cancelled macOS job" commit1
run 2 success "macOS (release)=missing"; run 1 success
base "nor is a run without one of the checks" commit1
run 2 failure "Portable coverage=failure" "Lint=failure" "clang-tidy (changed lines)=failure"; run 1 success
base "an optional job that failed doesn't matter" commit2
run 2 success "PTP servo scenarios=skipped" "Portable coverage=skipped"; run 1 success
base "a text-only run" commit2
run 1 failure "PTP servo scenarios=failure"
base "no run that passed" ""

[ "$failures" -eq 0 ] || { echo "$failures failed"; exit 1; }
