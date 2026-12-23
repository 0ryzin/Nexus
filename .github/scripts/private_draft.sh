#!/usr/bin/env bash
# Private test builds (branches build/private-*): puts files straight into a DRAFT release, so that nothing of them is
# ever an artifact of the run (any signed-in GitHub user can download the artifacts of a public repository). A draft is
# visible only to people with write access and makes no tag. Never publishes anything.
#   private_draft.sh <version> <commit> <file>...
# The Windows and the Linux workflow of a commit share one draft: whoever comes first makes it.
set -euo pipefail
v=$1 commit=$2; shift 2
name="NEXUS $v private test build"
tag="private-test-$v-${commit:0:7}"
api="repos/$GITHUB_REPOSITORY/releases"
mine() { gh api "$api?per_page=100" --paginate -q ".[] | select(.draft and .tag_name==\"$tag\") | .id" | sort -n; }
id=$(mine | head -1)
if [ -z "$id" ]; then
  notes=$(sed -e "s/@VERSION@/$v/g" -e "s/@COMMIT@/$commit/g" docs/stage2/TESTING_0.9.14.md)
  new=$(gh api "$api" -f tag_name="$tag" -f target_commitish="$commit" -f name="$name" -f body="$notes" -F draft=true -F prerelease=true -q .id)
  sleep 10
  id=$(mine | head -1) # the other workflow may have made one at the same moment: the first counts
  if [ -n "$id" ] && [ "$id" != "$new" ]; then gh api -X DELETE "$api/$new"; else id=$new; fi
fi
for f in "$@"; do
  b=$(basename "$f")
  old=$(gh api "$api/$id/assets?per_page=100" -q ".[] | select(.name==\"$b\") | .id")
  [ -z "$old" ] || gh api -X DELETE "repos/$GITHUB_REPOSITORY/releases/assets/$old"
  curl -fsS -H "Authorization: Bearer $GH_TOKEN" -H "Content-Type: application/octet-stream" --data-binary @"$f" \
    "https://uploads.github.com/$api/$id/assets?name=$b" > /dev/null
  echo "uploaded $b ($(stat -c %s "$f") bytes)"
done
gh api "$api/$id" -q '"draft=\(.draft) assets=\(.assets|length)"' | tee /tmp/draft-state
grep -q '^draft=true ' /tmp/draft-state
