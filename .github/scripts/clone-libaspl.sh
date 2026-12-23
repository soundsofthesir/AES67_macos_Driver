#!/usr/bin/env bash
#
# clone-libaspl.sh
# Clones libASPL and fails when the tag is not the commit we chose. It is the
# only downloaded code that goes into the driver, and a tag can be moved.
#
#   .github/scripts/clone-libaspl.sh <tag> <directory>
#
# To take a new version, change the commit here and ASPL_VERSION in the
# workflows together. The cache keys have a hash of this file, so a cached build
# is always one that passed this check.

set -euo pipefail

COMMIT=47f688ed6bb637ab8b7f4b36864734b2b1f69b6b # v3.1.2

tag="$1"
directory="$2"

git -c advice.detachedHead=false clone --depth 1 --branch "$tag" \
    https://github.com/gavv/libASPL.git "$directory"
actual="$(git -C "$directory" rev-parse HEAD)"
if [ "$actual" != "$COMMIT" ]; then
    rm -rf "$directory"
    echo "ERROR: libASPL $tag is commit $actual, expected $COMMIT" >&2
    exit 1
fi
