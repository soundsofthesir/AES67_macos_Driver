#!/usr/bin/env bash
# Checks that run-fuzzers.sh fails when an input hangs a target or takes too
# much memory (#536). With -fork, libFuzzer passes over both unless it is told
# not to.
#
#   Tests/Fuzz/test-run-fuzzers.sh
#
# Takes about 15 s. Needs clang with the libFuzzer runtime.

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
export WORK

# The fault happens once per run, on an input that no seed has. The runs after
# it are clean, so only the script's flags can make it fail.
cat > "$WORK/fault.cpp" <<'CPP'
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <string>
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size == 0 || data[0] != 0xFF) return 0;
    const std::string once = std::string(std::getenv("WORK")) + (HANG ? "/hung" : "/grew");
    if (open(once.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600) < 0) return 0;
    if (HANG) {
        for (volatile bool on = true; on;) {
        }
    }
    static void* volatile block;
    block = std::malloc(size_t{3} << 30);  // libFuzzer's limit is 2 GB
    std::free(block);
    return 0;
}
CPP

# Stands in for the compiler: two targets get the fault, the others do nothing
cat > "$WORK/cxx" <<'SH'
#!/usr/bin/env bash
out="${*: -1}"
case "${out##*/}" in
    FuzzSdpParser) hang=false ;;
    FuzzJson) hang=true ;;
    *) exec cp "$(type -P true)" "$out" ;;
esac
exec clang++ -g -O1 -fsanitize=fuzzer,address -DHANG="$hang" "$WORK/fault.cpp" -o "$out"
SH
chmod +x "$WORK/cxx"

# One worker: with more, the time can run out on one while another still hangs
status=0
CXX="$WORK/cxx" JOBS=1 "$ROOT/Tests/Fuzz/run-fuzzers.sh" 25 "$WORK/out" > "$WORK/log" 2>&1 || status=$?

if [[ ! -e "$WORK/grew" || ! -e "$WORK/hung" ]]; then
    cat "$WORK/log"
    echo "FAIL: the fuzzer never reached the faults, so this tested nothing"
    exit 1
fi
if ((status != 1)) || ! grep -qx "Failed: FuzzSdpParser FuzzJson" "$WORK/log"; then
    cat "$WORK/log"
    echo "FAIL: run-fuzzers.sh should fail for both targets (exit code $status)"
    exit 1
fi
echo "run-fuzzers.sh fails on a hang and on too much memory"
