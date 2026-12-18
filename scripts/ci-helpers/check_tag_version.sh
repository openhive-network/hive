#!/usr/bin/env bash
# Checks that a release tag matches the mainnet HIVE_BLOCKCHAIN_VERSION declared in config.hpp.
#
#   scripts/ci-helpers/check_tag_version.sh <tag> [<config.hpp>]
#
# <config.hpp> defaults to libraries/protocol/include/hive/protocol/config.hpp of this checkout.
# Run it on the commit about to be tagged; the tag pipeline runs it before anything is built or published.
#
#   X.Y.Z         fails (exit 1) unless the mainnet version is X.Y.Z
#   X.Y.Z-suffix  reports a mismatch but passes: release candidates may precede the mainnet bump
#                 (a hardfork rc cannot declare the hardfork version for mainnet early)
#   anything else is not a version tag and is skipped
#
# Exit 2: bad usage, or the mainnet version cannot be read from config.hpp.
set -euo pipefail

usage() {
    echo "Usage: $0 <tag> [<config.hpp>]" >&2
    exit 2
}

[[ $# -ge 1 && $# -le 2 && -n "$1" ]] || usage
tag="$1"
srcroot="$(cd "$(dirname "$0")/../.." && pwd)"
config="${2:-$srcroot/libraries/protocol/include/hive/protocol/config.hpp}"

if [[ "$tag" =~ ^([0-9]+\.[0-9]+\.[0-9]+)(-.+)?$ ]]; then
    tag_version="${BASH_REMATCH[1]}"
    suffix="${BASH_REMATCH[2]}"
else
    echo "Tag '$tag' is not a version tag (X.Y.Z or X.Y.Z-suffix), skipping the version check"
    exit 0
fi

[[ -r "$config" ]] || { echo "ERROR: cannot read $config" >&2; exit 2; }

# The mainnet build defines none of the configuration macros (IS_TEST_NET, USE_ALTERNATE_CHAIN_ID,
# HIVE_CONVERTER_BUILD, ...), so every #ifdef is false and every #ifndef is true there. Print the
# HIVE_BLOCKCHAIN_VERSION defines in effect under that assumption; "?" marks a define under an #if
# or #elif expression this does not evaluate.
mainnet_defines="$(awk '
    function active(   i, r) {
        r = 1
        for (i = 1; i <= depth; i++) {
            if (cond[i] == 0) return 0
            if (cond[i] < 0) r = -1
        }
        return r
    }
    /^[ \t]*#[ \t]*ifdef[ \t]/   { cond[++depth] = 0; next }
    /^[ \t]*#[ \t]*ifndef[ \t]/  { cond[++depth] = 1; next }
    /^[ \t]*#[ \t]*if[ \t(]/     { cond[++depth] = -1; next }
    /^[ \t]*#[ \t]*elif[ \t(]/   { cond[depth] = -1; next }
    /^[ \t]*#[ \t]*else/         { if (cond[depth] >= 0) cond[depth] = 1 - cond[depth]; next }
    /^[ \t]*#[ \t]*endif/        { depth--; next }
    /^[ \t]*#[ \t]*define[ \t]+HIVE_BLOCKCHAIN_VERSION[ \t(]/ {
        a = active()
        if (a == 0) next
        v = $0
        if (match(v, /version[ \t]*\([ \t]*[0-9]+[ \t]*,[ \t]*[0-9]+[ \t]*,[ \t]*[0-9]+[ \t]*\)/)) {
            v = substr(v, RSTART, RLENGTH)
            gsub(/[^0-9,]/, "", v)
            gsub(/,/, ".", v)
        } else {
            v = "unparsed"
        }
        print (a < 0 ? "?" : "") v " (line " NR ")"
    }
' "$config")"

if [[ -z "$mainnet_defines" ]]; then
    echo "ERROR: no mainnet HIVE_BLOCKCHAIN_VERSION define found in $config" >&2
    exit 2
fi
if [[ "$(wc -l <<< "$mainnet_defines")" -ne 1 || "$mainnet_defines" =~ ^(\?|unparsed) ]]; then
    echo "ERROR: cannot determine the mainnet HIVE_BLOCKCHAIN_VERSION in $config; candidates:" >&2
    echo "$mainnet_defines" >&2
    exit 2
fi
mainnet_version="${mainnet_defines%% *}"

if [[ "$mainnet_version" == "$tag_version" ]]; then
    echo "Tag '$tag' matches the mainnet HIVE_BLOCKCHAIN_VERSION $mainnet_version ($config)"
    exit 0
fi

if [[ -n "$suffix" ]]; then
    echo "WARNING: pre-release tag '$tag' does not match the mainnet HIVE_BLOCKCHAIN_VERSION $mainnet_version ($config);" \
         "allowed for X.Y.Z-suffix tags, but the final $tag_version tag must declare $tag_version"
    exit 0
fi

echo "ERROR: tag '$tag' does not match the mainnet HIVE_BLOCKCHAIN_VERSION $mainnet_version ($config)." >&2
echo "Bump the mainnet HIVE_BLOCKCHAIN_VERSION (the 'Hive mainnet' branch, not testnet or mirrornet) to $tag_version" \
     "in its own commit, then delete the tag and recreate it on that commit." >&2
exit 1
