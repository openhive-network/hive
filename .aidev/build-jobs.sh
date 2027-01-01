# shellcheck shell=bash
# The build's parallelism, sourced by run-checks.sh and tested by
# .aidev/tests/build_jobs_test.sh. A hive compile unit takes about 1.2 GB on
# average and up to 2.8 GB, so ninja's nproc default lets one build on a large
# host take a third of its memory, and a few concurrent builds OOM it: the job
# count follows the memory this build can actually use.
#
#   HIVE_BUILD_JOBS            the job count, overriding the computed one
#   HIVE_BUILD_JOB_MEMORY_MB   memory planned per job (default 2048)
#
# The files read are overridable for the tests: HIVE_CGROUP_MEMORY_MAX,
# HIVE_CGROUP_MEMORY_CURRENT, HIVE_MEMINFO, HIVE_LOADAVG.
#
# build_ninja records where the build's time went (.aidev/build_record.py): a
# summary line in its output and, when BUILD_RECORD names a file, a row there for
# the step BUILD_STEP, with the configuration's BUILD_CONFIGURE_SECONDS.

# Memory this build may still take, in MB: the cgroup's remaining memory when it
# has a limit, else the host's MemAvailable.
usable_memory_mb() {
    local max_file="${HIVE_CGROUP_MEMORY_MAX:-/sys/fs/cgroup/memory.max}"
    local current_file="${HIVE_CGROUP_MEMORY_CURRENT:-/sys/fs/cgroup/memory.current}"
    local max current
    max="$(cat "$max_file" 2>/dev/null)"
    if [[ "$max" =~ ^[0-9]+$ ]] && current="$(cat "$current_file" 2>/dev/null)" && [[ "$current" =~ ^[0-9]+$ ]]; then
        echo $(( max > current ? (max - current) / 1048576 : 0 ))
        return
    fi
    awk '$1 == "MemAvailable:" { print int($2 / 1024); found = 1; exit } END { exit !found }' \
        "${HIVE_MEMINFO:-/proc/meminfo}"
}

# Prints the job count; logs the decision on stderr.
build_jobs() {
    local cpus per_job usable jobs
    cpus="$(nproc)"
    if [ -n "${HIVE_BUILD_JOBS:-}" ]; then
        [[ "$HIVE_BUILD_JOBS" =~ ^[1-9][0-9]*$ ]] || { echo "HIVE_BUILD_JOBS=$HIVE_BUILD_JOBS is not a positive integer" >&2; return 1; }
        echo "build: $HIVE_BUILD_JOBS jobs (HIVE_BUILD_JOBS; nproc $cpus)" >&2
        echo "$HIVE_BUILD_JOBS"
        return
    fi
    per_job="${HIVE_BUILD_JOB_MEMORY_MB:-2048}"
    [[ "$per_job" =~ ^[1-9][0-9]*$ ]] || { echo "HIVE_BUILD_JOB_MEMORY_MB=$per_job is not a positive integer" >&2; return 1; }
    usable="$(usable_memory_mb)" || { echo "build: no memory figure (cgroup or MemAvailable)" >&2; return 1; }
    jobs=$(( usable / per_job ))
    [ "$jobs" -le "$cpus" ] || jobs="$cpus"
    [ "$jobs" -ge 1 ] || jobs=1
    echo "build: $jobs jobs (memory $(awk -v mb="$usable" 'BEGIN { printf "%.1f", mb / 1024 }') GB usable / $per_job MB per job; nproc $cpus)" >&2
    echo "$jobs"
}

# Absolute and exported: build_ninja runs from the build directory, and in the
# shells run-checks.sh starts for concurrent steps, which get the functions
# without their source file.
HIVE_BUILD_RECORDER="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/build_record.py"
export HIVE_BUILD_RECORDER

# The host's one-minute load average, every LOAD_SAMPLE_SECONDS (5) into FILE,
# until killed.
sample_load() {  # FILE
    while :; do
        cut -d' ' -f1 "${HIVE_LOADAVG:-/proc/loadavg}" >> "$1" 2>/dev/null
        sleep "${LOAD_SAMPLE_SECONDS:-5}"
    done
}

# ninja TARGET... in the current directory at build_jobs' parallelism, recording
# the build. No load limit (-l): the job count already follows the memory, and
# ninja under -l starts one job at a time whenever the host's load is above it,
# whoever causes that load, which made a build of cache hits 3-8 times slower on
# a busy host. ninja's log is recompacted first, so ninja does not rewrite it
# during the build and the lines after its current end are this build's.
build_ninja() {
    local jobs rc=0 lines t0 wall_ms loads sampler
    jobs="$(build_jobs)" || return 1
    [ ! -f .ninja_log ] || ninja -t recompact > /dev/null 2>&1 || true
    lines="$(cat .ninja_log 2>/dev/null | wc -l)"
    loads="$(mktemp)" || return 1
    sample_load "$loads" & sampler=$!
    t0="$(date +%s%3N)"
    ninja -j "$jobs" "$@" || rc=$?
    wall_ms=$(( $(date +%s%3N) - t0 ))
    kill "$sampler" 2>/dev/null; wait "$sampler" 2>/dev/null
    if [ "$(cat .ninja_log 2>/dev/null | wc -l)" -ge "$lines" ]; then
        tail -n +"$(( lines + 1 ))" .ninja_log 2>/dev/null | python3 "$HIVE_BUILD_RECORDER" \
            --step "${BUILD_STEP:-build}" --record "${BUILD_RECORD:-/dev/null}" --wall-ms "$wall_ms" \
            --jobs "$jobs" --nproc "$(nproc)" --loads "$loads" --configure-s "${BUILD_CONFIGURE_SECONDS:--}" \
            || echo "build: no phase record (build_record.py failed)"
    else
        echo "build: no phase record (ninja rewrote its log during the build)"
    fi
    rm -f "$loads"
    return "$rc"
}
