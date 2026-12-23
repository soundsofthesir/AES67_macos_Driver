#!/usr/bin/env bash
#
# test-workflow-scripts.sh
# Tests clone-libaspl.sh, check-release-tag.sh and report-fuzz-failure.sh with
# temporary repositories and a stand-in for gh, check-test-lists.sh with
# made-up lists, and what ManagerApp/build.sh says when swiftc fails. Nothing
# reaches the network.

set -euo pipefail
cd "$(dirname "$0")/../.."

scripts="$PWD/.github/scripts"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
failures=0

# Only the settings below, not those of the person who runs this
export GIT_CONFIG_GLOBAL="$work/gitconfig" GIT_CONFIG_NOSYSTEM=1
git config --global user.name Test
git config --global user.email test@example.com
git config --global init.defaultBranch main

# expect <what> <exit code> <text in the output> <command>...
expect() {
    local what="$1" expected="$2" text="$3" status=0 output
    shift 3
    output="$("$@" 2>&1)" || status=$?
    if [ "$status" -eq "$expected" ] && grep -qF -- "$text" <<< "$output"; then
        echo "ok: $what"
    else
        printf 'FAIL: %s\n  expected exit code %s and "%s"\n  got exit code %s and:\n%s\n' \
            "$what" "$expected" "$text" "$status" "$output"
        failures=$((failures + 1))
    fi
}

# --- clone-libaspl.sh, with a local repository in place of libASPL's

git init -q "$work/libaspl"
git -C "$work/libaspl" commit -q --allow-empty -m "The release"
git -C "$work/libaspl" tag v3.1.2
git config --global "url.file://$work/libaspl.insteadOf" https://github.com/gavv/libASPL.git
chosen="$(git -C "$work/libaspl" rev-parse HEAD)"
sed "s/^COMMIT=[0-9a-f]*/COMMIT=$chosen/" "$scripts/clone-libaspl.sh" > "$work/clone-libaspl.sh"

expect "libASPL at the chosen commit" 0 "" bash "$work/clone-libaspl.sh" v3.1.2 "$work/clone1"
expect "its files are there" 0 "$chosen" git -C "$work/clone1" rev-parse HEAD
git -C "$work/libaspl" commit -q --allow-empty -m "Something else"
git -C "$work/libaspl" tag -f v3.1.2 >/dev/null
expect "a tag that was moved" 1 "expected $chosen" bash "$work/clone-libaspl.sh" v3.1.2 "$work/clone2"
expect "its files are gone" 1 "" test -e "$work/clone2"

expect "nothing clones libASPL without the check" 1 "" grep -rnF "gavv/libASPL.git" .github/workflows README.md CONTRIBUTING.md
keys="$(grep -rn "key: libaspl-" .github/workflows)"
expect "a cached libASPL passed the check" 1 "" grep -vF "hashFiles('.github/scripts/clone-libaspl.sh')" <<< "$keys"
expect "the release takes no libASPL from a cache" 1 "" grep -n "actions/cache" .github/workflows/release.yml
# The first line of release.yml with each text
line_of() { grep -nF -m 1 -- "$1" .github/workflows/release.yml | cut -d: -f1; }
expect "the release builds libASPL before it has the certificates" 0 "" \
    test "$(line_of 'cmake --install aspl-build')" -lt "$(line_of 'secrets.DEVELOPER_ID')"
expect "the release checks the tag again before it makes the draft" 0 "check-release-tag.sh" \
    grep -B 1 "gh release create" .github/workflows/release.yml

# --- check-test-lists.sh, with one test and lists that miss it

mkdir -p "$work/lists/.github/scripts" "$work/lists/Tests/Linux"
cp "$scripts/check-test-lists.sh" "$work/lists/.github/scripts/"
lists="$work/lists/.github/scripts/check-test-lists.sh"
cmake_list="$work/lists/Tests/CMakeLists.txt"
linux_list="$work/lists/Tests/Linux/run-portable-tests.sh"
touch "$work/lists/Tests/TestNew.cpp"
# Another test whose name starts the same, a comment, and a line that builds
# another test's file don't count
printf '%s\n' "add_executable(TestNewer" "add_test(NAME Newer COMMAND TestNewer)" "add_executable(TestNew" > "$cmake_list"
printf '%s\n' "run TestNewer Tests/TestNewer.cpp" "# run TestNew Tests/TestNew.cpp" "run TestNew Tests/TestNewer.cpp" > "$linux_list"
expect "a test without add_test" 1 "Tests/TestNew.cpp never runs on macOS" "$lists"
expect "a test that the Linux script misses" 1 "Tests/TestNew.cpp never runs on Linux" "$lists"
echo "add_test(NAME New COMMAND TestNew)" >> "$cmake_list"
echo "run TestNew Tests/TestNew.cpp" >> "$linux_list"
expect "a test in both lists" 0 "Every test is in" "$lists"
mv "$work/lists/Tests/TestNew.cpp" "$work/lists/Tests/TestHalExceptions.cpp"
printf '%s\n' "add_executable(TestHalExceptions" "add_test(NAME HalExceptions COMMAND TestHalExceptions)" > "$cmake_list"
expect "a test that needs Core Audio" 0 "Every test is in" "$lists"

# --- ManagerApp/build.sh, with a swiftc that always fails

mkdir "$work/manager" "$work/apple"
cp ManagerApp/build.sh "$work/manager/"
printf '%s\n' '#!/bin/sh' 'exit 1' > "$work/apple/swiftc"
cat > "$work/apple/xcrun" <<'XCRUN'
#!/bin/sh
case "$1" in
    --show-sdk-version) echo "$FAKE_SDK" ;;
    --show-sdk-platform-path) [ -n "$FAKE_PLATFORM" ] && echo "$FAKE_PLATFORM" ;;
esac
XCRUN
chmod +x "$work/apple/swiftc" "$work/apple/xcrun"
# build_app <SDK version> <platform folder, empty as in the Command Line Tools>
build_app() { env PATH="$work/apple:$PATH" FAKE_SDK="$1" FAKE_PLATFORM="$2" bash "$work/manager/build.sh"; }
plugins="$work/platform/Developer/usr/lib/swift/host/plugins"
mkdir -p "$plugins"
touch "$plugins/libSwiftUIMacros.dylib"

expect "the Manager app without Xcode" 1 "-DBUILD_MANAGER_APP=OFF" build_app 27.3 ""
output="$(build_app 27.3 "$work/platform" 2>&1 || true)"
expect "another error with Xcode" 1 "" grep -F "needs Xcode" <<< "$output"
output="$(build_app 26.2 "" 2>&1 || true)"
expect "another error with an older SDK" 1 "" grep -F "needs Xcode" <<< "$output"

# --- A gh that reads files instead of asking GitHub

mkdir "$work/bin"
cat > "$work/bin/gh" <<'GH'
#!/usr/bin/env bash
set -euo pipefail
command="$1 $2"
[ ! -e "$FAKE_GH/broken" ] || { echo "HTTP 502" >&2; exit 1; }
filter="" title="" body=""
while [ $# -gt 0 ]; do
    case "$1" in
        --jq) filter="$2"; shift ;;
        --title) title="$2"; shift ;;
        --body-file) body="$2"; shift ;;
        repos/o/r/releases*) command=releases ;;
    esac
    shift
done
case "$command" in
    releases) jq -r "$filter" "$FAKE_GH/releases" ;;
    "issue list") jq -r "$filter" "$FAKE_GH/issues" ;;
    "issue create") echo "created: $title"; cat "$body" ;;
    *) echo "unexpected: gh $command" >&2; exit 1 ;;
esac
GH
chmod +x "$work/bin/gh"
export PATH="$work/bin:$PATH" FAKE_GH="$work" GITHUB_REPOSITORY=o/r

# --- check-release-tag.sh

git init -q "$work/project"
cd "$work/project"
git commit -q --allow-empty -m "Before VERSION.txt"
git tag v0.0.1
# release <VERSION.txt> <tag>: commits a version and tags it
release() {
    echo "$1" > VERSION.txt
    git add VERSION.txt
    git commit -q --allow-empty -m "$2"
    git tag "$2"
}
release 0.1.0-build.23 v0.1.0-alpha.5
release 0.1.0-build.24 v0.1.0-alpha.6
git tag nightly
echo '[{"tag_name": "v0.1.0-alpha.5", "html_url": "https://example.com/alpha.5"},
       {"tag_name": "v0.1.0-alpha.60", "html_url": "https://example.com/alpha.60"}]' > "$work/releases"

check="$scripts/check-release-tag.sh"
expect "a new tag with its own build number" 0 "releasing v0.1.0-alpha.6" "$check" v0.1.0-alpha.6
expect "a tag that doesn't exist" 1 "there is no tag" "$check" v0.1.0-alpha.7
git tag v0.2.0
expect "a tag for another version" 1 "does not match VERSION.txt" "$check" v0.2.0
git tag -d v0.2.0 >/dev/null
touch "$work/broken"
expect "releases that can't be read" 1 "HTTP 502" "$check" v0.1.0-alpha.6
rm "$work/broken"
echo '[{"tag_name": "v0.1.0-alpha.6", "html_url": "https://example.com/alpha.6"}]' > "$work/releases"
expect "a tag that has a release" 1 "https://example.com/alpha.6" "$check" v0.1.0-alpha.6
echo '[]' > "$work/releases"
expect "a repository without releases" 0 "releasing v0.1.0-alpha.6" "$check" v0.1.0-alpha.6
git commit -q --allow-empty -m "More work"
git tag v0.1.0-alpha.7
expect "the build number of another tag" 1 "v0.1.0-alpha.6 also has 0.1.0-build.24" "$check" v0.1.0-alpha.7

# --- report-fuzz-failure.sh

export GITHUB_SHA=abc GITHUB_SERVER_URL=https://example.com GITHUB_RUN_ID=1
report="$scripts/report-fuzz-failure.sh"
crash="Nightly fuzzing found a crash"
no_crash="Nightly fuzzing failed without a crash"
mkdir "$work/crashes" "$work/no-crashes"
touch "$work/crashes/FuzzJson-crash-1"

echo '[]' > "$work/issues"
expect "a crash" 0 "created: $crash" "$report" "$work/crashes"
expect "the issue names the crash file" 0 "FuzzJson-crash-1" "$report" "$work/crashes"
expect "a failed build" 0 "created: $no_crash" "$report" "$work/no-crashes"
expect "a failure before the fuzzers" 0 "created: $no_crash" "$report" "$work/missing"
echo "[{\"title\": \"$no_crash\"}]" > "$work/issues"
expect "a crash while a failed build is open" 0 "created: $crash" "$report" "$work/crashes"
expect "a second failed build" 0 "already open" "$report" "$work/no-crashes"
echo "[{\"title\": \"$crash\"}]" > "$work/issues"
expect "a second crash" 0 "already open" "$report" "$work/crashes"

[ "$failures" -eq 0 ] || { echo "$failures failed"; exit 1; }
