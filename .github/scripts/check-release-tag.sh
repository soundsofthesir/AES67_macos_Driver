#!/usr/bin/env bash
#
# check-release-tag.sh
# Fails when release.yml should not build a release for a tag: the tag doesn't
# match VERSION.txt, another release tag has the same VERSION.txt, or the tag
# already has a release.
#
#   GITHUB_REPOSITORY=owner/name check-release-tag.sh <tag>     (needs gh)
#
# Run it in a checkout of the tag that has all the other tags too.

set -euo pipefail

tag="$1"
fail() { echo "ERROR: $1" >&2; exit 1; }

git rev-parse --quiet --verify "refs/tags/$tag" >/dev/null || fail "there is no tag $tag"

# The tag is the public version. VERSION.txt is what the driver and aes67ctl
# report. Prereleases have tags like v0.1.0-alpha.1, so a suffix is allowed.
version="$(tr -d '[:space:]' < VERSION.txt)"
short="${version%%-build.*}"
case "$tag" in
    "v$short" | "v$short"-*) ;;
    *) fail "tag $tag does not match VERSION.txt ($version)" ;;
esac

# Two releases with one build number look the same in aes67ctl, Info.plist and
# the package receipt
others="$(git tag --list 'v*')"
while IFS= read -r other; do
    [ "$other" != "$tag" ] || continue
    file="$(git ls-tree "refs/tags/$other" VERSION.txt)"
    [ -n "$file" ] || continue
    other_version="$(git show "refs/tags/$other:VERSION.txt" | tr -d '[:space:]')"
    [ "$other_version" != "$version" ] ||
        fail "$other also has $version in VERSION.txt: raise the build number and tag again"
done <<< "$others"

# The list has drafts too. "gh release create --draft" doesn't look for an
# existing release, so it would try to make a second one for the tag.
releases="$(gh api --paginate "repos/$GITHUB_REPOSITORY/releases?per_page=100" \
    --jq '.[] | "\(.tag_name) \(.html_url)"')"
while read -r released url; do
    [ "$released" != "$tag" ] ||
        fail "$tag already has a release: $url. This workflow makes the release itself, so push only the tag. To run it again, delete its draft first."
done <<< "$releases"

echo "releasing $tag (VERSION.txt: $version)"
