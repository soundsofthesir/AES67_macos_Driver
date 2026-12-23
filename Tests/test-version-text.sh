#!/bin/bash
#
# Tests the version text that cmake/GenerateVersion.cmake writes into Version.h
# (#175): it names a release tag only for a clean build of the tagged commit.
# Uses git repositories in a temp directory. Builds nothing.
#
#   Tests/test-version-text.sh [cmake]
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
CMAKE="${1:-cmake}"
WORK=$(cd "$(mktemp -d)" && pwd -P)
trap 'rm -rf "$WORK"' EXIT
failures=0

# Only these repositories and settings, not those of the person who runs this
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE
export GIT_CONFIG_GLOBAL="$WORK/gitconfig" GIT_CONFIG_NOSYSTEM=1 GIT_CEILING_DIRECTORIES="$WORK"
git config --global user.name Test
git config --global user.email test@example.com

# expect <what> <directory> <what is in the brackets>
expect() {
    local got
    rm -f "$WORK/Version.h"
    "$CMAKE" -DSOURCE_DIR="$2" -DOUTPUT="$WORK/Version.h" -DVERSION=0.1.0 -DBUILD=25 \
        -P "$ROOT/cmake/GenerateVersion.cmake" || failures=$((failures + 1))
    got=$(sed -n 's/.* kVersionString = "\(.*\)";$/\1/p' "$WORK/Version.h")
    if [ "$got" != "0.1.0 build 25 ($3)" ]; then
        echo "  FAIL: $1: got \"$got\", expected \"0.1.0 build 25 ($3)\""
        failures=$((failures + 1))
    fi
}

repo="$WORK/repo"
mkdir -p "$repo/Shared"
cp "$ROOT/Shared/Version.h.in" "$repo/Shared/"
expect "a source archive without git" "$repo" unknown

git init -q "$repo"
git -C "$repo" add .
git -C "$repo" commit -q -m first
first=$(git -C "$repo" rev-parse --short HEAD)
expect "a commit without a tag" "$repo" "$first"

git -C "$repo" tag nightly
git -C "$repo" tag v0.2.0-alpha.1
git -C "$repo" tag v0.1.01
expect "tags that are no release of this version" "$repo" "$first"

git -C "$repo" tag v0.1.0-alpha.7
expect "a release" "$repo" "$first, v0.1.0-alpha.7"
echo >> "$repo/Shared/Version.h.in"
expect "a release with local changes" "$repo" "$first-modified"
git -C "$repo" checkout -q -- .

git clone -q --depth 1 --no-tags "file://$repo" "$WORK/shallow" 2>/dev/null
expect "a shallow clone without the tag" "$WORK/shallow" "$(git -C "$WORK/shallow" rev-parse --short HEAD)"

git -C "$repo" tag v0.1.0-alpha.8
expect "two releases on one commit" "$repo" "$first"

git -C "$repo" commit -q --allow-empty -m second
second=$(git -C "$repo" rev-parse --short HEAD)
expect "a commit after a release" "$repo" "$second"
git -C "$repo" tag -a -m "0.1.0" v0.1.0
expect "an annotated tag without a suffix" "$repo" "$second, v0.1.0"

if [ "$failures" -ne 0 ]; then
    echo "version text: $failures failed"
    exit 1
fi
echo "version text: all passed"
