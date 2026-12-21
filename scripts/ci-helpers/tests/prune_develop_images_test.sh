#!/usr/bin/env bash
# Tests of prune_develop_images.sh against a stubbed GitLab registry API and a scratch develop history. Needs jq.
# Run from anywhere:
#
#   scripts/ci-helpers/tests/prune_develop_images_test.sh
set -uo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
failures=0

expect() {  # NAME EXPECTED ACTUAL
    if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected [$2], got [$3]"; failures=$((failures + 1)); fi
}

command -v jq > /dev/null || { echo "FAIL jq is required"; exit 1; }

# develop: a source commit, then a commit changing only unit tests, which only the testnet image is built for
repo="$scratch/repo"
git init -q "$repo"
git -C "$repo" config user.email test@example.com
git -C "$repo" config user.name test
mkdir -p "$repo/libraries" "$repo/tests/unit"
echo a > "$repo/libraries/a.cpp"; git -C "$repo" add -A; git -C "$repo" commit -qm source
echo b > "$repo/tests/unit/b.cpp"; git -C "$repo" add -A; git -C "$repo" commit -qm unit
echo c > "$repo/README.md"; git -C "$repo" add -A; git -C "$repo" commit -qm docs
source_sha=$(git -C "$repo" -c core.abbrev=8 rev-parse --short HEAD~2)
unit_sha=$(git -C "$repo" -c core.abbrev=8 rev-parse --short HEAD~1)

# Offline stand-in for common-ci-configuration's find-last-source-commit.sh, with its interface
mkdir -p "$scratch/ci-scripts"
cat > "$scratch/ci-scripts/find-last-source-commit.sh" <<'EOF'
#!/bin/bash
dir=.; abbrev=8; patterns=()
for arg; do
    case "$arg" in --dir=*) dir="${arg#*=}" ;; --full) abbrev=40 ;; --quiet) ;; *) patterns+=("$arg") ;; esac
done
commit=$(git -C "$dir" log --pretty=format:%H -n 1 -- "${patterns[@]}")
if [ "$abbrev" -lt 40 ]; then git -C "$dir" -c core.abbrev="$abbrev" rev-parse --short "$commit"; else echo "$commit"; fi
EOF
chmod +x "$scratch/ci-scripts/find-last-source-commit.sh"

# Stub curl: answers GET from $scratch/api/<url path with / ? & = as _>, records every call
api="$scratch/api"
mkdir -p "$api" "$scratch/bin"
cat > "$scratch/bin/curl" <<'EOF'
#!/bin/bash
method=GET
for arg; do case "$arg" in DELETE) method=DELETE ;; https://*) url="$arg" ;; esac; done
echo "$method $url" >> "$FAKE_API/calls"
[ "$method" = DELETE ] && exit 0
file="$FAKE_API/$(echo "${url#https://api.test}" | tr '/?&=' '____')"
[ -f "$file" ] || exit 22
cat "$file"
EOF
chmod +x "$scratch/bin/curl"

old=$(date -u -d "-90 days" +%Y-%m-%dT%H:%M:%S.123+00:00)
young=$(date -u -d "-10 days" +%Y-%m-%dT%H:%M:%S.123+00:00)
answer() {  # PATH BODY
    echo "$2" > "$api/$(echo "$1" | tr '/?&=' '____')"
}
tags_of() {  # REPO_ID NAME...
    local repo_id=$1; shift
    answer "/projects/198/registry/repositories/$repo_id/tags?per_page=100&page=1" \
        "$(printf '%s\n' "$@" | jq -R '{name: .}' | jq -s .)"
    answer "/projects/198/registry/repositories/$repo_id/tags?per_page=100&page=2" "[]"
}
created() {  # REPO_ID TAG CREATED_AT
    answer "/projects/198/registry/repositories/$1/tags/$2" "{\"name\": \"$2\", \"created_at\": \"$3\"}"
}

# The mirrornet repository does not exist yet: it is skipped
answer "/projects/198/registry/repositories?per_page=100" \
    '[{"id": 1, "location": "reg/hive"}, {"id": 2, "location": "reg/hive/testnet"}]'
tags_of 1 "develop-$source_sha" develop-aaaaaaaa develop-bbbbbbbb develop-dddddddd develop-latest cccccccc
created 1 "develop-$source_sha" "$old"
created 1 develop-aaaaaaaa "$old"
created 1 develop-bbbbbbbb "$young"
answer "/projects/198/registry/repositories/1/tags/develop-dddddddd" '{"name": "develop-dddddddd"}'
tags_of 2 "develop-$unit_sha" "develop-$source_sha" develop-eeeeeeee
created 2 "develop-$unit_sha" "$old"
created 2 "develop-$source_sha" "$old"
created 2 develop-eeeeeeee "$old"

prune() {  # [VAR=VALUE]...: the deletions made, one "<repo id> <tag>" per line
    : > "$api/calls"
    env PATH="$scratch/bin:$PATH" FAKE_API="$api" CI_SCRIPTS_DIR="$scratch/ci-scripts" CI_PROJECT_DIR="$repo" \
        CI_API_V4_URL=https://api.test CI_PROJECT_ID=198 CI_REGISTRY_IMAGE=reg/hive REGISTRY_PASS=token \
        "$@" "$here/prune_develop_images.sh" > "$scratch/output" 2>&1
    local status=$?
    sed -n 's#^DELETE https://api.test/projects/198/registry/repositories/\([0-9]*\)/tags/#\1 #p' "$api/calls" \
        | sort | tr '\n' ' '
    return $status
}

expect "old develop-<sha> tags are deleted, never the current ones nor young, undated or other tags" \
    "1 develop-aaaaaaaa 2 develop-eeeeeeee " "$(prune)"
expect "the run succeeds" 0 "$(prune > /dev/null; echo $?)"
expect "the age is configurable" "" "$(prune DEVELOP_IMAGE_MAX_AGE_DAYS=100)"
expect "a younger age deletes the young tag too" \
    "1 develop-aaaaaaaa 1 develop-bbbbbbbb 2 develop-eeeeeeee " "$(prune DEVELOP_IMAGE_MAX_AGE_DAYS=5)"
expect "dry run deletes nothing" "" "$(prune DEVELOP_IMAGE_PRUNE_DRY_RUN=true)"
expect "dry run lists what it would delete" \
    "Would delete reg/hive/testnet:develop-eeeeeeee: created $old|Would delete reg/hive:develop-aaaaaaaa: created $old" \
    "$(grep '^Would delete' "$scratch/output" | sort | paste -sd '|')"
expect "dry run keeps develop's current last source commits" \
    "$(printf "Keeping %s: develop's current last source commit\n" \
        "reg/hive/testnet:develop-$source_sha" "reg/hive/testnet:develop-$unit_sha" "reg/hive:develop-$source_sha" \
        | sort | paste -sd '|')" \
    "$(grep "current last source commit$" "$scratch/output" | sort | paste -sd '|')"
expect "a non-numeric age is refused" 2 "$(prune DEVELOP_IMAGE_MAX_AGE_DAYS=60d > /dev/null; echo $?)"
expect "a missing token is refused" 1 "$(prune REGISTRY_PASS= > /dev/null; echo $?)"

if [ "$failures" -ne 0 ]; then echo "$failures check(s) failed"; exit 1; fi
echo "all checks passed"
