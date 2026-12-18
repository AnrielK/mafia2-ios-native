#!/bin/sh
# CI: put build outputs on a draft release named "builds" (private, not counted against the account's artifact
# storage). Replaces assets of the same name. Usage: publish.sh <file>...
set -e
R=${GITHUB_REPOSITORY:?}
id=$(gh api "repos/$R/releases?per_page=100" --jq '[.[] | select(.name == "builds")][0].id')
if [ -z "$id" ] || [ "$id" = null ]; then
    id=$(gh api "repos/$R/releases" -f name=builds -f tag_name=builds -F draft=true \
        -f body="CI outputs (draft, private): the IPA, the macOS binary, the PhysX DLLs for the device." --jq .id)
fi
for f in "$@"; do
    name=$(basename "$f")
    old=$(gh api "repos/$R/releases/$id/assets?per_page=100" --jq ".[] | select(.name == \"$name\") | .id")
    [ -n "$old" ] && gh api -X DELETE "repos/$R/releases/assets/$old"
    curl -sSf -X POST -H "Authorization: Bearer $GH_TOKEN" -H "Content-Type: application/octet-stream" \
        --data-binary @"$f" "https://uploads.github.com/repos/$R/releases/$id/assets?name=$name" > /dev/null
    echo "published $name"
done
