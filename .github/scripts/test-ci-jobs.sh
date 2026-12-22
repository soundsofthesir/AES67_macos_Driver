#!/usr/bin/env bash
#
# test-ci-jobs.sh
# Runs ci-jobs.sh on lists of changed files and compares the jobs it chooses.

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
expect "text in a draft reports no check" pull_request false "macos_jobs=[];clang_tidy=false" M LICENSE
expect "code in a draft reports no check" pull_request false 'macos_jobs=["release"];clang_tidy=false' M ManagerApp/build.sh
expect "text pushed to main" push true "$text" M README.md
expect "code pushed to main runs everything" push true "" M ManagerApp/Views/ContentView.swift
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
pr "an unknown path" "$all" true A Control/Channel.mm
pr "an unknown path beside a known one" "$all" true M ManagerApp/build.sh A Makefile
pr "the workflow" "$all" true M .github/workflows/ci.yml
pr "another workflow" "" false M .github/workflows/fuzz.yml
pr "clang-tidy's script" "" true M .github/scripts/clang-tidy-changed.py
pr "a script that all three jobs run" "$all" true M .github/scripts/test-summary.py

pr "the Manager app" "release" false M ManagerApp/Views/ContentView.swift M ManagerApp/build.sh M README.md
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
    got="$(printf '%s\0' M Tests/TestSDPParser.cpp | (cd "$copy" && "$OLDPWD/.github/scripts/ci-jobs.sh" pull_request false 2>/dev/null) | head -1)"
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
printf '#include "%s"\n' LoopB.h > "$copy/Tests/LoopA.h"
printf '#include "%s"\n' LoopA.h > "$copy/Tests/LoopB.h"
listed "headers that include each other" '"release", "sanitizers"' '#include "LoopA.h"'

[ "$failures" -eq 0 ] || { echo "$failures failed"; exit 1; }
