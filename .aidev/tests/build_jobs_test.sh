#!/usr/bin/env bash
# Tests of .aidev/build-jobs.sh's job count over stubbed nproc, meminfo and
# cgroup files. Run from anywhere:
#
#   .aidev/tests/build_jobs_test.sh
set -uo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=.aidev/build-jobs.sh
. "$here/build-jobs.sh"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
failures=0

expect() {  # NAME EXPECTED ACTUAL
    if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected [$2], got [$3]"; failures=$((failures + 1)); fi
}

host_threads=32
nproc() { echo "$host_threads"; }
unset HIVE_BUILD_JOBS HIVE_BUILD_JOB_MEMORY_MB
export HIVE_MEMINFO="$scratch/meminfo" HIVE_CGROUP_MEMORY_MAX="$scratch/memory.max" \
    HIVE_CGROUP_MEMORY_CURRENT="$scratch/memory.current"

host_available_gb() {  # GB: the host's MemAvailable, no cgroup limit
    printf 'MemTotal:       131072000 kB\nMemFree:          1000000 kB\nMemAvailable:   %s kB\n' \
        "$(( $1 * 1024 * 1024 ))" > "$HIVE_MEMINFO"
    echo max > "$HIVE_CGROUP_MEMORY_MAX"
    echo 1073741824 > "$HIVE_CGROUP_MEMORY_CURRENT"
}

host_available_gb 100
expect "100 GB usable, nproc 32: nproc bounds it" 32 "$(build_jobs 2>/dev/null)"
host_available_gb 20
expect "20 GB usable: 2 GB per job" 10 "$(build_jobs 2>/dev/null)"
host_available_gb 1
expect "under 2 GB usable: one job" 1 "$(build_jobs 2>/dev/null)"
build_jobs > /dev/null 2>&1
expect "under 2 GB usable does not fail" 0 "$?"
host_available_gb 0
expect "no memory at all: one job" 1 "$(build_jobs 2>/dev/null)"

host_available_gb 20
expect "the log line" "build: 10 jobs (memory 20.0 GB usable / 2048 MB per job; nproc 32)" \
    "$(build_jobs 2>&1 >/dev/null)"
expect "exactly one log line" 1 "$(build_jobs 2>&1 >/dev/null | wc -l)"

host_available_gb 20
expect "HIVE_BUILD_JOB_MEMORY_MB" 20 "$(HIVE_BUILD_JOB_MEMORY_MB=1024 build_jobs 2>/dev/null)"
HIVE_BUILD_JOB_MEMORY_MB=lots build_jobs > /dev/null 2>&1
expect "HIVE_BUILD_JOB_MEMORY_MB not a number fails" 1 "$?"

# A container limited to 16 GB, 6 GB of it used, on a host with 100 GB available.
host_available_gb 100
echo $(( 16 * 1024 * 1024 * 1024 )) > "$HIVE_CGROUP_MEMORY_MAX"
echo $(( 6 * 1024 * 1024 * 1024 )) > "$HIVE_CGROUP_MEMORY_CURRENT"
expect "cgroup limit: its remaining memory, not MemAvailable" 5 "$(build_jobs 2>/dev/null)"
echo $(( 17 * 1024 * 1024 * 1024 )) > "$HIVE_CGROUP_MEMORY_CURRENT"
expect "cgroup usage above its limit: one job" 1 "$(build_jobs 2>/dev/null)"
rm "$HIVE_CGROUP_MEMORY_MAX" "$HIVE_CGROUP_MEMORY_CURRENT"
expect "no cgroup files: MemAvailable" 32 "$(build_jobs 2>/dev/null)"

host_threads=4
expect "nproc 4, 100 GB usable" 4 "$(build_jobs 2>/dev/null)"
host_threads=32

host_available_gb 1
expect "HIVE_BUILD_JOBS=4 overrides the memory" 4 "$(HIVE_BUILD_JOBS=4 build_jobs 2>/dev/null)"
expect "HIVE_BUILD_JOBS log line" "build: 4 jobs (HIVE_BUILD_JOBS; nproc 32)" \
    "$(HIVE_BUILD_JOBS=4 build_jobs 2>&1 >/dev/null)"
HIVE_BUILD_JOBS=0 build_jobs > /dev/null 2>&1
expect "HIVE_BUILD_JOBS=0 fails" 1 "$?"

: > "$HIVE_MEMINFO"
build_jobs > /dev/null 2>&1
expect "no MemAvailable and no cgroup limit fails" 1 "$?"

# build_ninja in a build directory whose ninja is a stub: it logs its arguments,
# and a build appends one edge to .ninja_log.
mkdir -p "$scratch/bld"
cd "$scratch/bld" || exit 1
printf '# ninja log v5\n0\t9000\t0\told.o\th0\n' > .ninja_log
ninja() {
    echo "ninja $*" >> "$scratch/ninja.calls"
    [ "$1" = -t ] || printf '0\t1000\t0\tlibraries/x.cpp.o\th1\n' >> .ninja_log
}
export HIVE_LOADAVG="$scratch/loadavg"
echo "45.20 30.00 20.00 3/100 99" > "$HIVE_LOADAVG"
host_available_gb 20
: > "$scratch/ninja.calls"
expect "build_ninja: -j from memory, no -l, the log recompacted first" \
    "ninja -t recompact|ninja -j 10 hived cli_wallet" \
    "$(build_ninja hived cli_wallet > /dev/null 2>&1; paste -sd'|' "$scratch/ninja.calls")"
: > "$scratch/ninja.calls"
expect "build_ninja: HIVE_BUILD_JOBS=4" "ninja -t recompact|ninja -j 4 chain_test" \
    "$(HIVE_BUILD_JOBS=4 build_ninja chain_test > /dev/null 2>&1; paste -sd'|' "$scratch/ninja.calls")"
expect "build_ninja: one job count line" 1 "$(build_ninja chain_test 2>&1 >/dev/null | grep -c '^build: .* jobs')"
summary="$(BUILD_STEP=hived-testnet BUILD_RECORD="$scratch/record.tsv" BUILD_CONFIGURE_SECONDS=3.1 \
    build_ninja chain_test 2>/dev/null)"
expect "build_ninja: the phases of only this build's edges" \
    "build: phases: configure 3.1 s, ninja" "$(cut -d'(' -f1 <<< "$summary" | sed 's/ [0-9.]* s $//')"
expect "build_ninja: one edge, compiling 1.0 s" "1 edges|compiling 1.0 s" \
    "$(grep -o '1 edges' <<< "$summary")|$(grep -o 'compiling 1.0 s' <<< "$summary")"
expect "build_ninja: the record's row" "hived-testnet 3.1 10 32 45.2" \
    "$(awk -F'\t' 'NR == 2 { print $1, $2, $11, $12, $13 }' "$scratch/record.tsv")"
: > "$scratch/ninja.calls"
HIVE_BUILD_JOBS=x build_ninja chain_test > "$scratch/ninja.out" 2>/dev/null
expect "build_ninja: a bad HIVE_BUILD_JOBS runs no ninja" "1|" "$?|$(cat "$scratch/ninja.calls")"
ninja() { [ "$1" = -t ] || return 1; }
build_ninja chain_test > /dev/null 2>&1
expect "build_ninja: ninja's exit code" 1 "$?"
ninja() { [ "$1" = -t ] || printf '# ninja log v5\n' > .ninja_log; }
expect "build_ninja: a log rewritten during the build, no phases" \
    "build: no phase record (ninja rewrote its log during the build)" "$(build_ninja chain_test 2>/dev/null)"
cd - > /dev/null || exit 1

[ "$failures" -eq 0 ] && echo "all passed" || { echo "$failures failed"; exit 1; }
