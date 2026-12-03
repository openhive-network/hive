#!/usr/bin/env bash
# Lists each define of include/graphene/net/config.hpp that has no row in README.md's tables, and each row that names
# no such define; exits 1 when there is any.
set -euo pipefail
export LC_ALL=C
cd "$(dirname "$0")"

defines="$(grep -oE '^[[:space:]]*#[[:space:]]*define[[:space:]]+[A-Za-z_][A-Za-z0-9_]*' include/graphene/net/config.hpp |
           awk '{ print $NF }' | sort -u)"
rows="$(grep -oE '^\| `[A-Z_][A-Z0-9_]*`' README.md | tr -d '|` ' | sort -u)"

missing="$(comm -23 <(echo "$defines") <(echo "$rows"))"
stale="$(comm -13 <(echo "$defines") <(echo "$rows"))"
status=0
if [ -n "$missing" ]; then
    echo "defines of config.hpp without a row in README.md:"; echo "$missing"; status=1
fi
if [ -n "$stale" ]; then
    echo "rows of README.md naming no define of config.hpp:"; echo "$stale"; status=1
fi
exit "$status"
