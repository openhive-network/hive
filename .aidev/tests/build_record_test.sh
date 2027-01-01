#!/usr/bin/env bash
# Tests of .aidev/build_record.py's phases over stub ninja logs. Run from
# anywhere:
#
#   .aidev/tests/build_record_test.sh
set -uo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
failures=0

expect() {  # NAME EXPECTED ACTUAL
    if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected [$2], got [$3]"; failures=$((failures + 1)); fi
}

column() {  # NAME: that column of the record's last row
    awk -F'\t' -v c="$1" 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == c) n = i } END { print $n }' "$scratch/record.tsv"
}

record() {  # WALL_MS JOBS < LOG_LINES: the summary line, the row appended to record.tsv
    python3 "$here/build_record.py" --step build --record "$scratch/record.tsv" --wall-ms "$1" --jobs "$2" \
        --nproc 32 --loads "$scratch/loads" --configure-s 4.2 --build-dir "$scratch/bld"
}

mkdir -p "$scratch/bld/programs/hived"
printf '#!/bin/sh\n' > "$scratch/bld/programs/hived/hived"; chmod +x "$scratch/bld/programs/hived/hived"
printf '%s\n' 1.5 40.0 3.5 > "$scratch/loads"

# Two compiles side by side (0-4 s, 1-5 s), a generated header beside the second
# (2-3 s), an archive (6-7 s) and the executable (7-10 s), in a 12 s ninja run:
# the header's two outputs share one edge.
log() {
    printf '%s\t%s\t0\t%s\t%s\n' \
        0 4000 libraries/a/CMakeFiles/a.dir/a.cpp.o h1 \
        1000 5000 libraries/a/CMakeFiles/a.dir/b.cpp.o h2 \
        2000 3000 generated/x.hpp h3 \
        2000 3000 generated/y.hpp h3 \
        6000 7000 libraries/a/liba.a h4 \
        7000 10000 programs/hived/hived h5
}
summary="$(log | record 12000 2)"
expect "compiling: any compile running" 5.0 "$(column compile_s)"
expect "linking: the archive and the executable" 4.0 "$(column link_s)"
expect "other: a generated header beside a compile is compiling time" 0.0 "$(column other_s)"
expect "nothing running: before, between and after the edges" 3.0 "$(column idle_s)"
expect "an edge with two outputs is one edge" 5 "$(column edges)"
expect "parallelism: summed edge time over busy time" 1.4 "$(column parallelism)"
expect "full width: two or more running of two jobs" 3.0 "$(column full_width_s)"
expect "load: first, mean, max" "1.5 15.0 40.0" "$(column load_start) $(column load_mean) $(column load_max)"
expect "configure, ninja, jobs, nproc" "4.2 12.0 2 32" \
    "$(column configure_s) $(column ninja_s) $(column jobs) $(column nproc)"
expect "the header first, then one row" 2 "$(wc -l < "$scratch/record.tsv")"
expect "the summary line" "build: phases: configure 4.2 s, ninja 12.0 s (compiling 5.0 s, linking 4.0 s, other 0.0 s, nothing running 3.0 s); 5 edges at parallelism 1.4 of 2 jobs, 3.0 s at full width; load 1.5 at the start, mean 15.0, max 40.0, nproc 32" "$summary"

printf '%s\t%s\t0\t%s\t%s\n' 0 2000 generated/x.hpp h1 | record 2000 4 > /dev/null
expect "a second build appends a row, no second header" 3 "$(wc -l < "$scratch/record.tsv")"
expect "other: only code generation running" 2.0 "$(column other_s)"

: > "$scratch/loads"
: | record 800 4 > /dev/null
expect "nothing built: all idle, no edges" "0.8 0 0.0" "$(column idle_s) $(column edges) $(column parallelism)"
expect "no load samples" "- - -" "$(column load_start) $(column load_mean) $(column load_max)"

[ "$failures" -eq 0 ] && echo "all passed" || { echo "$failures failed"; exit 1; }
