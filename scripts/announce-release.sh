#!/usr/bin/env bash
# Tells every deployment that a release is out: puts version.txt, and nothing
# else, on the branch latest-release. The backends read it there once a day,
# and the webmail then shows its notice of a newer release.
#   scripts/announce-release.sh v1.3.0
# The release workflow runs it once the release is published. A release
# candidate is not announced.
set -euo pipefail
tag=${1:?usage: announce-release.sh <tag>}
branch=latest-release

if [[ "$tag" == *rc* ]]; then
  echo "$tag is a release candidate: not announced"
  exit 0
fi
# What the backend takes (src/api/release.cpp)
[[ "$tag" =~ ^v[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}$ ]] || { echo "$tag is not vX.Y.Z" >&2; exit 1; }

# A commit of its own, with no parent, so the branch holds the one file
blob=$(printf '%s\n' "${tag#v}" | git hash-object -w --stdin)
tree=$(printf '100644 blob %s\tversion.txt\n' "$blob" | git mktree)
commit=$(git -c user.name=github-actions -c user.email=github-actions@users.noreply.github.com \
  commit-tree "$tree" -m "The latest release is $tag")
git push --force origin "$commit:refs/heads/$branch"
echo "$branch says ${tag#v}"
