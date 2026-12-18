#!/usr/bin/env bash
# Tests of check_tag_version.sh over config.hpp layouts the release history has used. Run from anywhere:
#
#   scripts/ci-helpers/tests/check_tag_version_test.sh
set -uo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
failures=0

expect() {  # NAME EXPECTED ACTUAL
    if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected [$2], got [$3]"; failures=$((failures + 1)); fi
}

check() {  # TAG CONFIG: the exit code of the check
    "$here/check_tag_version.sh" "$1" "$2" > /dev/null 2>&1
    echo $?
}

# Current layout: testnet first, then mirrornet and mainnet nested under the live network branch
cat > "$scratch/current.hpp" <<'EOF'
#ifdef IS_TEST_NET
#define HIVE_BLOCKCHAIN_VERSION             ( version(1, 29, 0) )
#else // IS LIVE HIVE NETWORK
#ifdef USE_ALTERNATE_CHAIN_ID
  /// Mirrornet
  #define HIVE_BLOCKCHAIN_VERSION               ( version(1, 29, 0) )
#else
  /// Hive mainnet
  #define HIVE_BLOCKCHAIN_VERSION               ( version(1, 28, 10) )
#endif
#ifndef HIVE_INIT_PUBLIC_KEY_STR
# define HIVE_INIT_PUBLIC_KEY_STR              "STM8GC13uCZbP44HzMLV6zPZGwVQ8Nt4Kji8PapsPiNq1BK153XTX"
#endif
#endif
EOF

# 1.27.x layout: a single define under the live network branch
cat > "$scratch/flat.hpp" <<'EOF'
#ifdef IS_TEST_NET
  #define HIVE_BLOCKCHAIN_VERSION             ( version(1, 28, 0) )
#else
  #define HIVE_BLOCKCHAIN_VERSION             ( version(1, 27, 0) )
#endif
EOF

cat > "$scratch/unevaluated.hpp" <<'EOF'
#if defined(SOMETHING)
#define HIVE_BLOCKCHAIN_VERSION ( version(1, 28, 10) )
#endif
EOF

: > "$scratch/empty.hpp"

expect "final tag matching mainnet passes" 0 "$(check 1.28.10 "$scratch/current.hpp")"
expect "final tag not matching mainnet fails" 1 "$(check 1.28.11 "$scratch/current.hpp")"
expect "final tag matching only testnet/mirrornet fails" 1 "$(check 1.29.0 "$scratch/current.hpp")"
expect "suffixed tag not matching mainnet passes" 0 "$(check 1.29.0-rc1 "$scratch/current.hpp")"
expect "non-version tag is skipped" 0 "$(check test5 "$scratch/current.hpp")"
expect "v-prefixed tag is skipped" 0 "$(check v1.28.6-rc11 "$scratch/current.hpp")"
expect "flat layout matching mainnet passes" 0 "$(check 1.27.0 "$scratch/flat.hpp")"
expect "flat layout not matching mainnet fails" 1 "$(check 1.28.0 "$scratch/flat.hpp")"
expect "define under an unevaluated #if is an error" 2 "$(check 1.28.10 "$scratch/unevaluated.hpp")"
expect "missing define is an error" 2 "$(check 1.28.10 "$scratch/empty.hpp")"
expect "unreadable config is an error" 2 "$(check 1.28.10 "$scratch/missing.hpp")"
expect "the checkout's own config.hpp is readable" 0 "$("$here/check_tag_version.sh" 0.0.0-probe > /dev/null 2>&1; echo $?)"

if [ "$failures" -ne 0 ]; then echo "$failures check(s) failed"; exit 1; fi
echo "all checks passed"
