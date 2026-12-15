#!/usr/bin/env bash
# Check that every non-merge commit in a range carries a DCO sign-off by its
# author: a "Signed-off-by: Name <email>" line whose email matches the commit's
# author email (CONTRIBUTING.md, "Developer Certificate of Origin").
# Usage: scripts/ci/check-dco.sh <base>..<head>
set -euo pipefail
range=${1:?usage: check-dco.sh <base>..<head>}
missing=0
checked=0
while read -r sha; do
  [ -n "$sha" ] || continue
  checked=$((checked + 1))
  author_email=$(git log -1 --format='%ae' "$sha")
  if ! git log -1 --format='%(trailers:key=Signed-off-by,valueonly)' "$sha" \
      | grep -qiF "<${author_email}>"; then
    echo "::error::commit ${sha:0:12} ($(git log -1 --format='%s' "$sha")) has no DCO sign-off by its author <${author_email}>; add it with 'git commit --amend -s' or 'git rebase --signoff <base>'"
    missing=$((missing + 1))
  fi
done < <(git rev-list --no-merges "$range")
echo "DCO: checked ${checked} commit(s), ${missing} without a sign-off"
[ "$missing" -eq 0 ]
