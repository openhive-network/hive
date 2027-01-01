#!/usr/bin/env bash
# The step functions are called indirectly, through `step`.
# shellcheck disable=SC2317,SC2329
# The checks AIDEV's verification slots run (.aidev/project.yaml), as one junit
# report per suite: each named step is a test case, its log the failure body
# (ninja's FAILED: blocks first, then the log's tail; .aidev/junit_cases.py).
#
#   .aidev/run-checks.sh <suite> <step>[,<step>...]...
#
# Steps run in order; steps joined by commas run at the same time, sharing the
# HIVE_TEST_JOBS test processes (default: min(8, nproc)) evenly between them;
# when one of them ends, its share goes to those still running.
#
#   - build           configure and build the testnet chain_test and plugin_test,
#                     exactly as CI's testnet_node_build compiles them,
#                     assertion_id_verifier, which fails when two FC_ASSERT
#                     conditions in protocol or chain sources share an assertion ID,
#                     and operations_description.json (what `hiveio-api` generates from)
#   - chain-smoke     chain_test basic_tests
#   - chain-tests     every chain_test suite, in parallel (scripts/run_chain_tests_parallel.sh)
#   - plugin-api      plugin_test without witness_tests (CI's plugin_test_api)
#   - plugin-tests    all of plugin_test (CI's plugin_test_api + plugin_test_witness +
#                     plugin_test_p2p_protocol), in parallel: the suites other than
#                     witness_tests and p2p_protocol_tests as one process, each case of
#                     those two as its own
#   - integration     the tests/integration scripts the diff selects (.aidev/integration.sh),
#                     each against a hived image built from the checkout, one junit case
#                     per script; off unless HIVE_AIDEV_INTEGRATION=1, and needs a docker
#                     daemon (a `docker: true` suite)
#   - hived-testnet, hived-mainnet
#                     hived and the tools its image carries, into <report dir>/bin
#                     (what `integration` runs in the checks' image to build an image)
#   - wallet-patterns the cli_wallet Python pattern tests (CI's python_pattern_testnet_tests)
#                     against a testnet hived and cli_wallet it builds, in the image's
#                     test-tools environment; skipped when that environment is missing
#   - hiveio-api      CI's hiveio_api_package offline: generate the hiveio_api package
#                     from openapi.json and the build's operations_description.json, run
#                     the generator tests and build the wheel, in the image's generator
#                     environment; skipped unless the diff changes the openapi
#                     documentation or the generator, or when an input is missing
#   - p2p-load        the p2p load harness's own tests (tests/python/functional/p2p_load)
#                     that need no hived, in the image's test-tools environment;
#                     skipped unless the diff changes the harness
#   - p2p-relay       plugin_test's p2p_relay_tests (large transactions relayed across three
#                     hived nodes in a line), disabled by default so plugin-tests leaves it
#                     out; skipped unless the diff reaches p2p, the network code or the
#                     transaction size limits (.aidev/p2p-relay-select.sh)
#
# The build's ninja runs as many jobs as the memory left to it allows, 2 GB each
# (.aidev/build-jobs.sh); HIVE_BUILD_JOBS overrides that.
#
# Compiler cache: the build runs from /home/hived/source into /home/hived/build
# with the cmake arguments of the Dockerfile's build stage, and SCCACHE_BASEDIRS
# strips the source and build roots from sccache's keys (as the Dockerfile's build
# stage does), so builds on every host, at any path, share one cache: the site's
# WebDAV cache AIDEV hands the slot as AIDEV_SCCACHE_WEBDAV_ENDPOINT, reached
# directly or through the stack's `sccache` relay (.aidev/sccache-relay.compose.yml),
# else the Redis that relay forwards to (AIDEV_SCCACHE_REDIS_HOSTPORT, else CI's,
# where the checks hit what CI's builds put there). When none answers, sccache
# uses a local cache and the build is cold.
#
# Reports go to test-results/<suite>/: junit.xml (one case per step) plus each
# test binary's own junit report, timings.tsv, each step's wall time,
# sccache.tsv, the compiler cache each building step used, sccache-hits.tsv,
# how many of its compiles that cache served, and build-record.tsv, where each
# build's time went (configuration, compiling or fetching from the cache,
# linking, nothing running), its parallelism, job count and the host's load; the
# run's output ends with them, a hit rate under half named a cold cache. The
# test steps that run units in parallel also write <step>-units.tsv, each unit's
# wall and CPU seconds, longest first.
#
# Each test unit runs under its own timeout (scripts/run_chain_tests_parallel.sh),
# widened under AIDEV's adaptive timeouts; see .aidev/README.md.
#
# Targeted mode: any argument that is a test selector turns the run into one of
# only the selected tests, the steps named beside them not run (AIDEV's
# `aidev test run --slot <slot> -- <selector>` appends the selector to the
# slot's steps):
#
#   .aidev/run-checks.sh <suite> [<step>...] <selector>...
#
#   chain_test:<run_test>, plugin_test:<run_test>
#                     that Boost binary with --run_test=<run_test> (a suite, a
#                     suite/case, or any Boost filter); a suite disabled by
#                     default (p2p_protocol_tests, p2p_relay_tests) runs when named
#   tests/python/<path>[::<test>]
#                     that pytest file, directory or test, in the image's
#                     test-tools environment, against a testnet hived, cli_wallet
#                     and get_dev_key it builds (under tests/python/functional/p2p_load,
#                     as p2p-load: -m "not testnet" and no hived)
#
# It builds only the targets the selectors need, in the build directory and
# with the compiler cache the build step uses, then runs each selector as one
# case. A selector that matches no test fails, naming it. Reports go to
# test-results/targeted/<suite>/, never to the suite's own directory: a targeted
# run is not a result of the suite or of any step.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1

suite="${1:?usage: $0 <suite> <step>... [<selector>...]}"; shift

selector_kind() {  # ARG: boost, pytest, or nothing for a step
    case "$1" in
        chain_test:*|plugin_test:*) echo boost ;;
        tests/python/*|*.py|*.py::*) echo pytest ;;
    esac
}

selectors=()
step_args=()
for arg in "$@"; do
    if [ -n "$(selector_kind "$arg")" ]; then selectors+=("$arg"); else step_args+=("$arg"); fi
done
set -- "${step_args[@]}"
if [ "${#selectors[@]}" -gt 0 ]; then
    out="$PWD/test-results/targeted/$suite"
else
    out="$PWD/test-results/$suite"
fi
rm -rf "$out"; mkdir -p "$out"
cases="$out/cases.tsv"; : > "$cases"
timings="$out/timings.tsv"; printf 'step\tseconds\texit\n' > "$timings"
sccache_record="$out/sccache.tsv"; printf 'step\tbackend\taddress\tupstream\n' > "$sccache_record"
sccache_hits_record="$out/sccache-hits.tsv"; printf 'step\tcompiles\thits\thit_rate\n' > "$sccache_hits_record"
export BUILD_RECORD="$out/build-record.tsv"  # build_ninja's row per build (.aidev/build-jobs.sh)
date +%s > "$out/started-at"  # the slot's start, for a later suite's time budget
cpus="$(nproc)"
test_jobs="${HIVE_TEST_JOBS:-$(( cpus < 8 ? cpus : 8 ))}"
# What a step's tests run in parallel: a number, or a file holding one that
# concurrently() rewrites as the steps beside it end.
test_slots="$test_jobs"

# The steps concurrently() runs, by PID, each also the ID of the session it
# leads, and the directory of their parallelism files.
declare -A step_of=()
slots=""

# The slot wall terminates only this script: take the steps running in the
# background, and the tests they started, down with it. A step is killed by its
# session, not its process group: GNU parallel and timeout give their jobs
# groups of their own, and whatever a step starts after the TERM is still in it.
stop_steps() {
    trap - INT TERM EXIT
    local sid
    if [ "${#step_of[@]}" -gt 0 ]; then
        echo "stopping the running steps" >&2
        for sid in "${!step_of[@]}"; do pkill -TERM -s "$sid"; done
        sleep 2
        for sid in "${!step_of[@]}"; do pkill -KILL -s "$sid"; done
    fi
    [ -z "$slots" ] || rm -rf "$slots"
    return 0
}
trap 'stop_steps; exit 130' INT
trap 'stop_steps; exit 143' TERM
trap stop_steps EXIT

# fc's and utilities' CMake read each `.git` file's relative `gitdir:` and join it
# to the path they were given without resolving symlinks, so from $src a checkout
# whose git directories live outside it (a worktree, submodules of one) points at
# paths that don't exist. Link each such path, inside the container, to the real
# git directory, outermost first so a nested submodule's path runs through its
# parent's link; the checkout is not touched.
link_gitdirs() {
    local f dir rel real seen
    while IFS= read -r f; do
        dir="$(dirname "$f")"
        rel="$(sed -n 's/^gitdir: //p' "$PWD/$f")"
        case "$rel" in ""|/*) continue ;; esac
        real="$(cd "$PWD/$dir" && realpath -m "$rel")"
        seen="$(realpath -m -s "$src/$dir/$rel")"
        [ "$real" = "$seen" ] || [ -e "$seen" ] && continue
        mkdir -p "$(dirname "$seen")" 2>/dev/null && ln -s "$real" "$seen" 2>/dev/null || return 1
    done < <(find . -maxdepth 6 -name .git -type f -not -path './build/*' -printf '%d %P\n' | sort -n | cut -d' ' -f2-)
}

# $src mirrors the checkout entry by entry. Its `.git` points at a container-local
# directory holding HEAD as a detached hash: CMake reads HEAD's ref straight from
# the git directory (a worktree on a branch keeps its refs elsewhere) and joins
# the `gitdir:` to the directory even when it is absolute. A mirror an earlier
# run in this container made of this checkout is brought up to date and reused,
# so a later run builds incrementally in the same build directory.
mirror_source() {
    local entry
    if [ -e "$src" ]; then
        [ "$(readlink "$src/.aidev")" = "$PWD/.aidev" ] || return 1
        for entry in "$src"/* "$src"/.[!.]*; do
            [ -L "$entry" ] && [ ! -e "$entry" ] && rm -f "$entry"
        done
    else
        mkdir "$src" || return 1
    fi
    for entry in "$PWD"/* "$PWD"/.[!.]*; do
        [ -e "$entry" ] && [ "${entry##*/}" != .git ] && [ ! -L "$src/${entry##*/}" ] && ln -s "$entry" "$src/${entry##*/}"
    done
    mkdir -p "$hived_home/.source-git" && git rev-parse HEAD > "$hived_home/.source-git/HEAD" || return 1
    echo "gitdir: ../.source-git" > "$src/.git"  # relative: fc's CMake joins it to the directory
}

# CI's home; HIVE_CHECKS_HOME moves it for .aidev/tests/run_checks_targeted_test.sh.
hived_home="${HIVE_CHECKS_HOME:-/home/hived}"
src="$hived_home/source"
bld="$hived_home/build"
if ! { [ -w "$hived_home" ] && mirror_source && link_gitdirs; }; then
    echo "cannot use CI's paths under $hived_home (uid $(id -u)); building in $PWD/build" >&2
    src="$PWD"; bld="$PWD/build"
fi
# sccache 0.14+ (ci-base-image pypa_2_28-pg18-6 on); an older one ignores it. The
# checkout is a root too, for a path CMake resolves through $src's links.
SCCACHE_BASEDIRS="$src:$bld"
[ "$src" = "$PWD" ] || SCCACHE_BASEDIRS="$SCCACHE_BASEDIRS:$PWD"
export SCCACHE_BASEDIRS

# shellcheck source=.aidev/build-jobs.sh
. .aidev/build-jobs.sh
# shellcheck source=.aidev/integration.sh
. .aidev/integration.sh

status=0
# A step function returns this to be recorded skipped, the last line of its log
# naming why.
step_skipped=77
# record CASES_FILE NAME RC SECONDS LOG
record() {
    if [ "$3" -eq 0 ]; then
        printf 'case\t%s\tpass\t%s\t\n' "$2" "$4" >> "$1"
    elif [ "$3" -eq "$step_skipped" ]; then
        printf 'case\t%s\tskip\t%s\t%s\n' "$2" "$4" "$(tail -1 "$5")" >> "$1"
    else
        printf 'case\t%s\tfail\t%s\texit %s\t%s\n' "$2" "$4" "$3" "$5" >> "$1"
    fi
}

step() {
    local name="$1"; shift
    local log="$out/${name//[^A-Za-z0-9_.-]/_}.log" t0=$SECONDS rc=0 took
    echo "== $name" >&2
    "$@" > "$log" 2>&1 < /dev/null || rc=$?
    took=$((SECONDS - t0))
    [ "$rc" -eq 0 ] || python3 .aidev/junit_cases.py --cause "$log" >&2 || tail -40 "$log" >&2
    echo "== $name: exit $rc after ${took}s" >&2
    record "$cases" "$name" "$rc" "$took" "$log"
    printf '%s\t%s\t%s\n' "$name" "$took" "$rc" >> "$timings"
    return "$rc"
}

# The site's WebDAV cache AIDEV hands the slot, directly or through the stack's
# relay; else the Redis through the relay, else at HIVE_SCCACHE_REDIS (CI's own
# address, which a build on the host's network may reach), else a local one.
# Each is probed first: sccache refuses to start on a backend it cannot reach.
# Printed with sccache's version, and recorded in sccache.tsv, which outlives a
# passing run's output.
sccache_backend() {
    echo "$(sccache --version 2>&1), SCCACHE_BASEDIRS=$SCCACHE_BASEDIRS"
    if [ -n "${AIDEV_SCCACHE_WEBDAV_ENDPOINT:-}" ] && webdav_answers "$AIDEV_SCCACHE_WEBDAV_ENDPOINT"; then
        use_webdav "$AIDEV_SCCACHE_WEBDAV_ENDPOINT"
        sccache_answered webdav "$SCCACHE_WEBDAV_ENDPOINT" -
        return
    fi
    if webdav_answers http://sccache:8090/; then
        use_webdav http://sccache:8090/
        sccache_answered webdav-relay "$SCCACHE_WEBDAV_ENDPOINT" "${AIDEV_SCCACHE_WEBDAV_ENDPOINT:--}"
        return
    fi
    if [ -n "${SCCACHE_REDIS:-}" ]; then
        sccache_answered SCCACHE_REDIS "$SCCACHE_REDIS" -
        return
    fi
    if redis_answers redis://sccache:6379; then
        export SCCACHE_REDIS=redis://sccache:6379
        sccache_answered relay "$SCCACHE_REDIS" "${AIDEV_SCCACHE_REDIS_HOSTPORT:--}"
        return
    fi
    if [ -n "${HIVE_SCCACHE_REDIS:-}" ] && redis_answers "$HIVE_SCCACHE_REDIS"; then
        export SCCACHE_REDIS="$HIVE_SCCACHE_REDIS"
        sccache_answered HIVE_SCCACHE_REDIS "$SCCACHE_REDIS" -
        return
    fi
    export SCCACHE_DIR="${SCCACHE_DIR:-$PWD/.sccache}"
    sccache_answered local "$SCCACHE_DIR" -
}

# One key prefix wherever the cache is reached from, so every host's build hits
# what another put there.
use_webdav() {  # ENDPOINT
    unset SCCACHE_REDIS
    export SCCACHE_WEBDAV_ENDPOINT="$1" SCCACHE_WEBDAV_KEY_PREFIX=hive
}

# The relay's upstream is known only when AIDEV hands the suite the address it
# handed the stack; without it the relay forwards to CI's Redis unless the stack
# was given one anyway, so it is recorded as unknown (-). `name` is step's.
sccache_answered() {  # BACKEND ADDRESS UPSTREAM
    local upstream="$3"
    [ "$upstream" != - ] || upstream="not handed to the suite"
    case "$1" in
        relay|webdav-relay) echo "sccache: cache through the stack's relay at $2, upstream $upstream" ;;
        local) echo "sccache: no shared cache answers, local cache in $2 (cold build)" ;;
        *) echo "sccache: cache at $2 ($1)" ;;
    esac
    printf '%s\t%s\t%s\t%s\n' "${name:-}" "$@" >> "$sccache_record"
}

# The compiler cache hits of the build just run, from its sccache server's stats
# (zeroed before the build: one server serves every build of the container), into
# the step's log and sccache-hits.tsv: a compile is one sccache could cache, a
# hit one the cache served. The stats are read best-effort: the build's verdict
# never depends on them. `name` is step's.
sccache_hits() {
    local counts compiles hits rate=-
    sccache --show-stats || true
    counts="$(sccache --show-stats --stats-format=json 2>/dev/null | python3 -c '
import json, sys
s = json.load(sys.stdin)["stats"]
hits, misses = (sum(s[k]["counts"].values()) for k in ("cache_hits", "cache_misses"))
print(hits + misses, hits)' 2>/dev/null)" || counts="- -"
    read -r compiles hits <<< "$counts"
    if [ "$compiles" = - ]; then
        echo "sccache: no statistics, hit rate unknown"
    elif [ "$compiles" -eq 0 ]; then
        echo "sccache: nothing compiled"
    else
        rate="$(( 100 * hits / compiles ))%"
        echo "sccache: $hits of $compiles compiles hit the cache ($rate)$(sccache_cold "$hits" "$compiles")"
    fi
    printf '%s\t%s\t%s\t%s\n' "${name:-}" "$compiles" "$hits" "$rate" >> "$sccache_hits_record"
}

sccache_cold() {  # HITS COMPILES: a note when fewer than half hit
    [ $(( 2 * $1 )) -ge "$2" ] || echo "; the cache was cold, so the build compiled from scratch"
}

submodules_checked_out() {
    local m
    for m in libraries/fc libraries/appbase libraries/vendor/rocksdb libraries/vendor/zstd \
        libraries/chain/compression_dictionaries; do
        [ -n "$(ls -A "$src/$m" 2>/dev/null)" ] || { echo "submodule $m is not checked out"; return 1; }
    done
}

# TESTNET (ON|OFF). The arguments match the build stage of the Dockerfile (keep them in
# sync), so sccache shares CI's cache; precompiled headers are off there for the reason
# its comment gives, a stale .gch failing the build with "redefinition of class".
# Sets what build_ninja records of the build that follows: its step and the
# configuration's seconds.
configure() {
    submodules_checked_out || return 1
    mkdir -p "$bld" && cd "$bld" || return 1
    local t0 rc=0 ms
    t0="$(date +%s%3N)"
    cmake -DCMAKE_BUILD_TYPE=Release -GNinja \
        -DBUILD_HIVE_TESTNET="$1" -DHIVE_CONVERTER_BUILD=OFF -DHIVE_LINT=OFF \
        -DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON "$src" || rc=$?
    ms=$(( $(date +%s%3N) - t0 ))
    BUILD_CONFIGURE_SECONDS="$(( ms / 1000 )).$(( ms % 1000 / 100 ))" BUILD_STEP="${name:-build}"
    return "$rc"
}

build() (  # a subshell: the `cd` below must not move the steps that follow
    sccache_backend
    configure ON || return 1
    local rc=0 started="$bld/.ninja-started"
    touch "$started" || return 1
    sccache --zero-stats > /dev/null 2>&1 || true
    build_ninja chain_test plugin_test assertion_id_verifier operations_description || rc=$?
    sccache_hits
    [ "$rc" -eq 0 ] || duplicate_assertion_ids "$bld/generated_assert_id" "$started"
    return "$rc"
)

# The generated headers define one `uint64_t assertion_<hash>` per FC_ASSERT,
# commented with its source file and condition; the hash is of the condition
# text, so two asserts with the same condition redefine one name. Printed last,
# so the step's log tail names them whatever else the build printed. Only headers
# this build generated count: an older one may describe sources since fixed.
duplicate_assertion_ids() {  # GENERATED_ASSERT_ID_DIR SINCE_FILE
    local h headers=()
    for h in "$1"/*_assertion_hashes_verifier.hpp; do
        [ "$h" -nt "$2" ] && headers+=("$h")
    done
    [ "${#headers[@]}" -gt 0 ] || return 0
    awk '
        match($0, /assertion_[0-9]+ =/) {
            id = substr($0, RSTART, RLENGTH - 2)
            n[id]++; where[id] = where[id] sprintf("\n  %s:%d: %s", FILENAME, FNR, $0)
        }
        END { for (id in n) if (n[id] > 1)
                  printf "duplicate assertion ID %s: FC_ASSERT conditions must differ (the ID hashes the condition text)%s\n", id, where[id] }' "${headers[@]}" >&2
}

# The binaries the Dockerfile's build stage installs that an integration script
# or the image's entrypoint runs, as the instance stage takes them: DEST.
hived_binaries() {  # DEST TESTNET (ON|OFF)
    build_programs "$1" "$2" hived cli_wallet shared_memory_file_util
}

# The programs named, hived and cli_wallet from their own directories and any
# other from programs/util, into DEST, logging the build's wall time.
build_programs() (  # DEST TESTNET (ON|OFF) PROGRAM...
    local dest="$1" testnet="$2" p paths=() t0 rc=0
    shift 2
    for p in "$@"; do
        case "$p" in
            hived|cli_wallet) paths+=("programs/$p/$p") ;;
            *) paths+=("programs/util/$p") ;;
        esac
    done
    sccache_backend
    configure "$testnet" || return 1
    sccache --zero-stats > /dev/null 2>&1 || true
    t0=$SECONDS
    build_ninja "$@" || rc=$?
    echo "build: $* in $((SECONDS - t0)) s (exit $rc)"
    sccache_hits
    [ "$rc" -eq 0 ] || return "$rc"
    mkdir -p "$dest" && cp "${paths[@]}" "$dest/"
)

# CI's python_pattern_testnet_tests over cli_wallet_tests, with its per-test and
# overall timeouts. The tests run from a copy of what pytest reads of tests/python
# (its pytest.ini and conftest.py), since test-tools writes each module's nodes and
# wallets beside it, and importing it writes ./generated. The copy and the
# binaries sit beside the report directory, not in it: every file in that is an
# artefact, and the nodes leave hundreds (block_log parts, RocksDB files). Only
# the failed tests' node logs are kept, bounded; the rest goes with the run. The
# test-tools environment is the image's (.aidev/runtime/Dockerfile),
# HIVE_TEST_TOOLS_VENV overriding it.
wallet_patterns() {
    local work="$out.work" rc=0
    rm -rf "$work"
    wallet_patterns_in "$work" || rc=$?
    [ "$rc" -eq 0 ] || [ "$rc" -eq "$step_skipped" ] \
        || keep_failed_node_logs "$out/wallet-patterns.xml" "$work" "$out/wallet-patterns-nodes"
    rm -rf "$work"
    return "$rc"
}

wallet_patterns_in() (  # WORK; a subshell, as build's: it moves into the copy
    local work="$1" py="${HIVE_TEST_TOOLS_VENV:-/opt/test-tools-venv}/bin/python3" missing jobs
    local dir=tests/python/api_tests/python_patterns_tests tools="$PWD/tests/python/hive-local-tools"
    export PYTHONDONTWRITEBYTECODE=1
    mkdir -p "$work" && cp -r --parents tests/python/__init__.py tests/python/conftest.py tests/python/pytest.ini \
        tests/python/api_tests/__init__.py "$dir" "$work/" || return 1
    if ! missing="$(cd "$work/$dir" && "$py" -c 'import test_tools, pytest, xdist, pytest_timeout' 2>&1)"; then
        echo "$missing"
        echo "test_tools_unavailable: $py cannot import test-tools and its pytest plugins (.aidev/runtime/Dockerfile)"
        return "$step_skipped"
    fi
    build_programs "$work/bin" ON hived cli_wallet get_dev_key || return 1
    jobs="$test_slots"; [ -f "$jobs" ] && jobs="$(cat "$jobs")"
    cd "$work/$dir" || return 1
    HIVED_PATH="$work/bin/hived" CLI_WALLET_PATH="$work/bin/cli_wallet" GET_DEV_KEY_PATH="$work/bin/get_dev_key" \
        TEST_TOOLS_NODE_DEFAULT_WAIT_FOR_LIVE_TIMEOUT=60 \
        PYTHONPATH="$tools:$tools/tests_api${PYTHONPATH:+:$PYTHONPATH}" \
        timeout 720 "$py" -m pytest --timeout=600 -n "$jobs" --junitxml="$out/wallet-patterns.xml" \
        -m "not testnet and not mainnet_5m and not live_mainnet" cli_wallet_tests
)

# The last 64 KiB of each *.log test-tools left for a test the junit report has
# failed (its directory is named after the test, parameters and all), outside
# the nodes' blockchain directories: at most 20 logs of 10 tests, under DEST.
keep_failed_node_logs() {  # JUNIT WORK DEST
    [ -f "$1" ] && [ -d "$2" ] || return 0
    python3 - "$@" <<'PY' || echo "cannot keep the failed tests' node logs" >&2
import os, sys
import xml.etree.ElementTree as ET

junit, work, dest = sys.argv[1:]
failed = []
for case in ET.parse(junit).iter("testcase"):
    if case.find("failure") is not None or case.find("error") is not None:
        name = case.get("name", "")
        if name and name not in failed:
            failed.append(name)
failed = failed[:10]
kept = 0
for root, dirs, files in os.walk(work):
    dirs[:] = sorted(d for d in dirs if d != "blockchain")
    rel = os.path.relpath(root, work)
    parts = rel.split(os.sep)
    if not any(n in parts or n.split("[")[0] in parts for n in failed):
        continue
    for f in sorted(files):
        if not f.endswith(".log") or kept >= 20:
            continue
        target = os.path.join(dest, rel, f)
        os.makedirs(os.path.dirname(target), exist_ok=True)
        with open(os.path.join(root, f), "rb") as src:
            src.seek(max(0, os.fstat(src.fileno()).st_size - 65536))
            data = src.read()
        with open(target, "wb") as out:
            out.write(data)
        kept += 1
PY
}

# CI's hiveio_api_package (scripts/ci-helpers/hiveio_api_package.sh) without the
# network the suite lacks: generate the package, run the generator tests (CI's
# junit report) and build the wheel without build isolation, in the image's
# generator environment (.aidev/runtime/Dockerfile), HIVE_API_GENERATION_VENV
# overriding it. Installing the wheel with its dependencies, importing the
# published dependents and deploying stay in CI. The package is generated where
# CI generates it, in the checkout's gitignored python_api_package/hiveio_api.
hiveio_api() (  # a subshell, as build's: it exports the generator environment
    local venv="${HIVE_API_GENERATION_VENV:-/opt/api-generation-venv}" base changed missing
    local gen="$PWD/libraries/plugins/apis/api_generation" ops="$bld/bin/operations_description.json"
    # what the package is generated from: the API documentation and the generator
    # (with its templates and the package's hand-written modules)
    local paths=(libraries/plugins/apis/documentation/ libraries/plugins/apis/api_generation/)
    if ! base="$(diff_base)"; then
        echo "no_diff_base: none of AIDEV_BASE_REF, AIDEV_IMPLEMENT_BASE_SHA or a merge base with the integration branch resolves"
        return "$step_skipped"
    fi
    changed="$({ git diff --name-only "${base#*=}" -- "${paths[@]}"
        git ls-files --others --exclude-standard -- "${paths[@]}"; } | sort -u)"
    if [ -z "$changed" ]; then
        echo "not_selected: the diff from $base changes none of ${paths[*]}"
        return "$step_skipped"
    fi
    echo "selected by: ${changed//$'\n'/ }"
    if [ ! -s "$ops" ]; then
        echo "operations_description_unavailable: no $ops (the build step builds it)"
        return "$step_skipped"
    fi
    # generate_api_packages.sh runs the generator through `poetry run`, which the
    # image has only for its own user (under /home/hived)
    if ! missing="$("$venv/bin/python3" -c 'import api_client_generator, jinja2, pytest, poetry_dynamic_versioning' 2>&1 \
            && command -v poetry 2>&1)"; then
        echo "$missing"
        echo "api_generation_unavailable: $venv/bin/python3 cannot import the generator, pytest and the wheel's build backend, or uid $(id -u) has no poetry (.aidev/runtime/Dockerfile)"
        return "$step_skipped"
    fi
    export VIRTUAL_ENV="$venv" PATH="$venv/bin:$PATH" PYTHONDONTWRITEBYTECODE=1
    "$gen/generate_api_packages.sh" "--operations-description=$ops" || return 1
    (cd "$gen/api_generation" && HIVEIO_API_REQUIRE_GENERATED_PACKAGE=1 python3 -m pytest -p no:cacheprovider tests \
        --junitxml="$out/hiveio-api.xml") || return 1
    python3 -m pip wheel --no-build-isolation --no-deps --no-index -w "$out/hiveio-api-dist" "$gen/python_api_package"
)

# The p2p load harness's tests that need no hived (not `testnet`), when the diff
# changes the harness. They run from a copy of the harness and what the test
# runner reads of tests/python, as wallet-patterns' do (importing test-tools
# writes ./generated), in the image's test-tools environment, HIVE_TEST_TOOLS_VENV
# overriding it.
p2p_load() (  # a subshell, as build's: it moves into the copy
    local py="${HIVE_TEST_TOOLS_VENV:-/opt/test-tools-venv}/bin/python3" dir=tests/python/functional/p2p_load
    local work="$out.p2p-load.work" base changed missing rc=0
    if ! base="$(diff_base)"; then
        echo "no_diff_base: none of AIDEV_BASE_REF, AIDEV_IMPLEMENT_BASE_SHA or a merge base with the integration branch resolves"
        return "$step_skipped"
    fi
    changed="$({ git diff --name-only "${base#*=}" -- "$dir"; git ls-files --others --exclude-standard -- "$dir"; } | sort -u)"
    if [ -z "$changed" ]; then
        echo "not_selected: the diff from $base changes nothing under $dir/"
        return "$step_skipped"
    fi
    echo "selected by: ${changed//$'\n'/ }"
    if ! missing="$("$py" -c 'import test_tools, pytest' 2>&1)"; then
        echo "$missing"
        echo "test_tools_unavailable: $py cannot import test-tools and pytest (.aidev/runtime/Dockerfile)"
        return "$step_skipped"
    fi
    export PYTHONDONTWRITEBYTECODE=1
    rm -rf "$work"
    mkdir -p "$work" && cp -r --parents tests/python/__init__.py tests/python/conftest.py tests/python/pytest.ini \
        tests/python/functional/__init__.py "$dir" "$work/" || return 1
    (cd "$work/tests/python" && timeout 300 "$py" -m pytest -p no:cacheprovider --junitxml="$out/p2p-load.xml" \
        -m "not testnet" functional/p2p_load) || rc=$?
    rm -rf "$work"
    return "$rc"
)

# The selection's output opens the log; a skip's reason stays its last line.
p2p_relay() {
    .aidev/p2p-relay-select.sh || return $?
    boost_test p2p-relay plugin_test --run_test=p2p_relay_tests
}

bin() {  # NAME: the built test binary
    find "$bld/tests" -name "$1" -type f -perm -u+x -print -quit 2>/dev/null
}

# Each in a HIVE_TEMPDIR of its own: without one every test binary keeps its
# chain in /tmp/hive-tmp, and two run at the same time take each other's
# RocksDB locks.
boost_test() {  # NAME BINARY [--run_test=...]
    local name="$1" exe tmp rc=0; exe="$(bin "$2")"; shift 2
    [ -n "$exe" ] || { echo "no built $name binary under $bld/tests (did the build step run?)"; return 1; }
    tmp="$(mktemp -d -t "$name.XXXXXX")" || return 1
    HIVE_TEMPDIR="$tmp" "$exe" "$@" --log_format=JUNIT --log_sink="$out/$name.xml" --log_level=error --report_level=short || rc=$?
    rm -rf "$tmp"
    return "$rc"
}

chain_tests() {
    local exe; exe="$(bin chain_test)"
    [ -n "$exe" ] || { echo "no built chain_test under $bld/tests"; return 1; }
    local rc=0
    scripts/run_chain_tests_parallel.sh "$exe" "$test_slots" || rc=$?
    cp "$(dirname "$exe")"/chain_test_results.xml "$out/chain-tests.xml" 2>/dev/null || true
    cp "$(dirname "$exe")"/chain_test_times.tsv "$out/chain-tests-units.tsv" 2>/dev/null || true
    return "$rc"
}

# plugin_test's --run_test units: the suites other than witness_tests stay one
# process, because snapshots_tests fails without the suites before it; each
# witness_tests case (real-time block production, each in its own HIVE_TEMPDIR,
# p2p on no fixed port) is its own. colony_basic_test alone takes ~7.5 min (it
# drives 3 s blocks through seven witness schedules), the rest together less, so
# it starts first and bounds the step. Its units' timeout floor is 900 s:
# chain_test's 600 s leaves colony_basic_test too little headroom.
# p2p_protocol_tests is disabled by default (CI runs it in a job of its own), so
# "!witness_tests" leaves it out; each of its cases is a unit of its own too.
plugin_units() {  # BINARY
    "$1" --list_content 2>&1 | awk -v first=colony_basic_test '
        /^[^ ]/ { suite = $1; sub(/[*:].*/, "", suite)
                  if (suite != "witness_tests" && suite != "p2p_protocol_tests" && /\*/) others = 1; next }
        suite == "witness_tests" && /^    [^ ]/ && /\*/ { name = $1; sub(/[*:].*/, "", name); n++; witness[n] = name }
        suite == "p2p_protocol_tests" && /^    [^ ]/ { name = $1; sub(/[*:].*/, "", name); m++; p2p[m] = name }
        END { for (i = 1; i <= n; i++) if (witness[i] == first) print "witness_tests/" first
              if (others) print "!witness_tests"
              for (i = 1; i <= n; i++) if (witness[i] != first) print "witness_tests/" witness[i]
              for (i = 1; i <= m; i++) print "p2p_protocol_tests/" p2p[i] }'
}

# The units in two pools, each its own run_chain_tests_parallel.sh: the rest in
# the step's share of the test processes, at once, and the p2p_protocol_tests
# cases in HIVE_P2P_TEST_JOBS processes (default: HIVE_TEST_JOBS' own default)
# of their own. The p2p cases spend nearly all their time waiting (the node's
# timeouts and quiet periods, against the wall clock: ~2460 s of wall time,
# ~3% of it CPU, in 225 cases; steem-9, 2027-01-01), so beside the witness
# cases they fit under colony_basic_test instead of after it. The p2p pool
# starts once the step has every test process (the steps beside it have
# ended), at once when it runs alone: its cases start a node every few seconds,
# and started beside chain-tests they took chain-tests from 133 s to 304 s and
# failed seven timing-sensitive cases of both pools while it ran.
plugin_tests() {
    local exe; exe="$(bin plugin_test)"
    [ -n "$exe" ] || { echo "no built plugin_test under $bld/tests"; return 1; }
    local units="$out/plugin-tests-units.txt" p2p_units="$out/plugin-tests-p2p-units.txt"
    # beside the binary, as a single run's: every file in $out is an artefact
    local results; results="$(dirname "$exe")/plugin-tests-pools"
    local rc=0 p2p_rc=0 p2p_pid pool
    plugin_units "$exe" > "$units.all" || return 1
    grep -v '^p2p_protocol_tests/' "$units.all" > "$units"
    grep '^p2p_protocol_tests/' "$units.all" > "$p2p_units"
    rm -f "$units.all"
    rm -rf "$results"; mkdir -p "$results/main" "$results/p2p" || return 1
    if [ -s "$p2p_units" ]; then
        { when_alone
          RESULTS_DIR="$results/p2p" scripts/run_chain_tests_parallel.sh "$exe" "${HIVE_P2P_TEST_JOBS:-$test_jobs}" \
              "$p2p_units" 900; } > "$results/p2p.log" 2>&1 &
        p2p_pid=$!
    fi
    if [ -s "$units" ]; then
        RESULTS_DIR="$results/main" scripts/run_chain_tests_parallel.sh "$exe" "$test_slots" "$units" 900 \
            > "$results/main.log" 2>&1 || rc=$?
    fi
    [ -z "${p2p_pid:-}" ] || wait "$p2p_pid" || p2p_rc=$?
    for pool in main p2p; do
        [ ! -f "$results/$pool.log" ] || { echo "=== $pool pool"; cat "$results/$pool.log"; }
    done
    { echo '<?xml version="1.0" encoding="UTF-8"?>'; echo '<testsuites>'
      sed -n '/<testsuite/,/<\/testsuite>/p' "$results"/{main,p2p}/plugin_test_results.xml 2>/dev/null
      echo '</testsuites>'; } > "$out/plugin-tests.xml"
    { printf 'unit\twall_s\tcpu_s\texit\n'
      tail -q -n +2 "$results"/{main,p2p}/plugin_test_times.tsv 2>/dev/null | sort -t$'\t' -k2,2gr; } \
        > "$out/plugin-tests-units.tsv"
    # the pools' verdicts last, where the step's failure text (its log's tail) shows them
    for pool in main p2p; do
        [ ! -f "$results/$pool.log" ] || grep -h -e '^=== .*\(passed\|FAILED\) ===$' -e '^  - .*(exit code: ' "$results/$pool.log" \
            | sed "s/^/$pool pool: /"
    done
    [ "$rc" -eq 0 ] && [ "$p2p_rc" -eq 0 ]
}

# Returns once this step runs alone: at once when its test processes are a
# number, else when concurrently() has given it all $test_jobs of them.
when_alone() {
    local t0=$SECONDS
    [ -f "$test_slots" ] || return 0
    while [ -f "$test_slots" ] && [ "$(cat "$test_slots" 2>/dev/null || echo 0)" -lt "$test_jobs" ]; do sleep 2; done
    echo "started after $((SECONDS - t0)) s, when the steps beside this one had ended"
}

run() {  # STEP
    case "$1" in
        build) step build build ;;
        chain-smoke) step chain-smoke boost_test chain-smoke chain_test --run_test=basic_tests ;;
        chain-tests) step chain-tests chain_tests ;;
        plugin-api) step plugin-api boost_test plugin-api plugin_test '--run_test=!witness_tests' ;;
        plugin-tests) step plugin-tests plugin_tests ;;
        integration) integration ;;
        hived-testnet) step hived-testnet hived_binaries "$out/bin" ON ;;
        hived-mainnet) step hived-mainnet hived_binaries "$out/bin" OFF ;;
        wallet-patterns) step wallet-patterns wallet_patterns ;;
        hiveio-api) step hiveio-api hiveio_api ;;
        p2p-load) step p2p-load p2p_load ;;
        p2p-relay) step p2p-relay p2p_relay ;;
    esac
}

share_slots() {  # DIR STEP...: $test_jobs split between the steps, one file each
    local dir="$1" share extra n s; shift
    [ "$#" -gt 0 ] || return 0
    share=$(( test_jobs / $# )); extra=$(( test_jobs % $# ))
    for s in "$@"; do
        n=$(( share + (extra > 0) )); [ "$n" -ge 1 ] || n=1
        extra=$(( extra > 0 ? extra - 1 : 0 ))
        echo "$n" > "$dir/$s.new" && mv "$dir/$s.new" "$dir/$s"
    done
}

# Returns step_skipped when every step was skipped, else 1 when one failed.
# Polls rather than `wait -n`: bash 4.4's `wait -n` waits only for a job that
# ends after it is called, so a step that ended just before would keep its share.
# Each step runs in a session of its own, so a fresh bash given this script's
# functions and settings; a background job of a script leads no process group,
# so setsid makes the job itself the session leader, without forking.
concurrently() {  # STEP...: sharing $test_jobs, a step's share handed on when it ends
    local s pid rc=0 ran=0 step_rc running ended
    step_of=()
    slots="$(mktemp -d)" || return 1
    share_slots "$slots" "$@"
    for s in "$@"; do
        setsid "$BASH" -c "set -uo pipefail; $(declare -p out cases timings sccache_record sccache_hits_record src bld step_skipped test_jobs); $(declare -f)"'
            test_slots="$1"; run "$2"' step "$slots/$s" "$s" < /dev/null &
        step_of[$!]="$s"
    done
    while [ "${#step_of[@]}" -gt 0 ]; do
        sleep 1
        running=" $(jobs -pr | tr '\n' ' ') " ended=0
        for pid in "${!step_of[@]}"; do
            [[ "$running" == *" $pid "* ]] && continue
            wait "$pid"; step_rc=$?
            [ "$step_rc" -eq "$step_skipped" ] || ran=1
            [ "$step_rc" -eq 0 ] || [ "$step_rc" -eq "$step_skipped" ] || rc=1
            unset "step_of[$pid]"; ended=1
        done
        [ "$ended" -eq 1 ] && [ "${#step_of[@]}" -gt 0 ] || continue
        share_slots "$slots" "${step_of[@]}"
        for s in "${step_of[@]}"; do echo "== $s: now $(cat "$slots/$s") test processes" >&2; done
    done
    rm -rf "$slots"; slots=""
    [ "$ran" -eq 1 ] || return "$step_skipped"
    return "$rc"
}

# --- targeted mode -------------------------------------------------------------

# The build step's configuration and compiler cache, building only TARGET...
targeted_build() (  # TARGET...; a subshell, as build's
    sccache_backend
    configure ON || return 1
    local rc=0
    sccache --zero-stats > /dev/null 2>&1 || true
    build_ninja "$@" || rc=$?
    sccache_hits
    return "$rc"
)

no_match() {  # SELECTOR WHY
    echo "selector $1 matches no test: $2"
    return 1
}

# The cases a selector ran, from its junit report, named in its log (which
# targeted() repeats in the run's output); a passing selector that ran none
# fails, so a targeted run never passes with nothing run.
ran_cases() {  # SELECTOR JUNIT RC
    local n
    n="$(python3 - "$@" <<'PY'
import sys
import xml.etree.ElementTree as ET

selector, junit = sys.argv[1:3]
try:
    cases = [c for c in ET.parse(junit).iter("testcase") if c.find("skipped") is None]
except (OSError, ET.ParseError):
    cases = []
names = [f'{c.get("classname", "")}/{c.get("name", "")}'.strip("/") for c in cases]
more = f", ... ({len(names) - 20} more)" if len(names) > 20 else ""
print(f"== {selector}: ran {len(names)} test case(s){': ' if names else ''}{', '.join(names[:20])}{more}", file=sys.stderr)
print(len(names))
PY
)"
    [ "$3" -ne 0 ] || [ "$n" != 0 ] || no_match "$1" "it ran no test case"
}

# Boost exits 200 ("Test setup error") when --run_test matches no test unit.
targeted_boost() {  # SELECTOR
    local sel="$1" binary="${1%%:*}" filter="${1#*:}" exe tmp rc=0 xml
    [ -n "$filter" ] || no_match "$sel" "no --run_test filter after '$binary:'" || return 1
    exe="$(bin "$binary")"
    [ -n "$exe" ] || { echo "no built $binary under $bld/tests"; return 1; }
    [[ "$binary" != plugin_test || "$filter" != *snapshots_tests* ]] \
        || echo "note: snapshots_tests fails without the plugin_test suites that run before it (plugin-api runs them together), so run alone it may fail whatever the change"
    xml="$out/${sel//[^A-Za-z0-9_.-]/_}.xml"
    tmp="$(mktemp -d -t targeted.XXXXXX)" || return 1
    echo "running: $exe --run_test=$filter"
    HIVE_TEMPDIR="$tmp" "$exe" "--run_test=$filter" "--logger=HRF,test_suite,stdout:JUNIT,error,$xml" \
        --report_level=short 2>&1 | tee "$tmp.out" || rc=$?
    rm -rf "$tmp"
    if [ "$rc" -eq 200 ] || grep -q 'no test cases matching filter' "$tmp.out"; then
        rm -f "$tmp.out"
        no_match "$sel" "$binary --run_test=$filter selects no test case (Boost exit $rc)"
        return 1
    fi
    rm -f "$tmp.out"
    ran_cases "$sel" "$xml" "$rc" || return 1
    return "$rc"
}

# As wallet-patterns runs its tests: from a copy of what pytest reads of
# tests/python (the selected file's top two directories and the __init__.py,
# conftest.py and pytest.ini above them), in the image's test-tools environment.
targeted_pytest() {  # SELECTOR
    local sel="$1" work="$out.work" rc=0
    rm -rf "$work"
    targeted_pytest_in "$sel" "$work" || rc=$?
    [ "$rc" -eq 0 ] || keep_failed_node_logs "$out/${sel//[^A-Za-z0-9_.-]/_}.xml" "$work" \
        "$out/${sel//[^A-Za-z0-9_.-]/_}-nodes"
    rm -rf "$work"
    return "$rc"
}

targeted_pytest_in() (  # SELECTOR WORK; a subshell: it moves into the copy
    local sel="$1" work="$2" py="${HIVE_TEST_TOOLS_VENV:-/opt/test-tools-venv}/bin/python3"
    local path="${1%%::*}" tools="$PWD/tests/python/hive-local-tools" rel top f missing marker=() programs=()
    rel="${path#tests/python/}"
    top="tests/python/${rel%%/*}"
    [[ "$rel" == */*/* ]] && top="$top/$(cut -d/ -f2 <<< "$rel")"
    export PYTHONDONTWRITEBYTECODE=1
    if ! missing="$("$py" -c 'import test_tools, pytest, xdist, pytest_timeout' 2>&1)"; then
        echo "$missing"
        echo "test_tools_unavailable: $py cannot import test-tools and its pytest plugins (.aidev/runtime/Dockerfile), so $sel cannot run"
        return 1
    fi
    mkdir -p "$work" || return 1
    for f in tests/python/{__init__.py,conftest.py,pytest.ini} "tests/python/${rel%%/*}"/{__init__.py,conftest.py}; do
        [ ! -f "$f" ] || cp --parents "$f" "$work/" || return 1
    done
    cp -r --parents "$top" "$work/" || return 1
    if [[ "$path/" == tests/python/functional/p2p_load/* ]]; then
        marker=(-m "not testnet")
    else
        programs=(HIVED_PATH="$bld/programs/hived/hived" CLI_WALLET_PATH="$bld/programs/cli_wallet/cli_wallet"
            GET_DEV_KEY_PATH="$bld/programs/util/get_dev_key")
    fi
    cd "$work/tests/python" || return 1
    env "${programs[@]}" TEST_TOOLS_NODE_DEFAULT_WAIT_FOR_LIVE_TIMEOUT=60 \
        PYTHONPATH="$tools:$tools/tests_api${PYTHONPATH:+:$PYTHONPATH}" \
        timeout 720 "$py" -m pytest -p no:cacheprovider -v --timeout=600 -n "$test_jobs" "${marker[@]}" \
        --junitxml="$out/${sel//[^A-Za-z0-9_.-]/_}.xml" "${sel#tests/python/}" || rc=$?
    case "$rc" in
        4) no_match "$sel" "pytest cannot collect it (exit 4)" ;;
        5) no_match "$sel" "pytest collected no test (exit 5)${marker[*]:+, under ${marker[*]}}" ;;
        *) ran_cases "$sel" "$out/${sel//[^A-Za-z0-9_.-]/_}.xml" "$rc" || return 1
           return "$rc" ;;
    esac
)

# Checks every selector before building anything, builds what they need, runs
# each as a case. Exits 0 only when every selector ran a test and passed.
targeted() {
    local sel targets=() rc=0 t
    echo "== targeted run: ${selectors[*]}" >&2
    [ "$#" -eq 0 ] || echo "== not running the steps given beside the selectors: $*" >&2
    for sel in "${selectors[@]}"; do
        case "$(selector_kind "$sel")" in
            boost) targets+=("${sel%%:*}") ;;
            pytest)
                if [[ "$sel" != tests/python/?* ]]; then
                    echo "selector $sel matches no test: a Python selector is a path under tests/python/" >&2; rc=1
                elif [ ! -e "${sel%%::*}" ]; then
                    echo "selector $sel matches no test: there is no ${sel%%::*}" >&2; rc=1
                elif [[ "${sel%%::*}/" != tests/python/functional/p2p_load/* ]]; then
                    targets+=(hived cli_wallet get_dev_key)
                fi ;;
        esac
    done
    [ "$rc" -eq 0 ] || return 1
    read -ra targets <<< "$(printf '%s\n' "${targets[@]}" | awk 'NF && !seen[$0]++' | tr '\n' ' ')"
    if [ "${#targets[@]}" -gt 0 ]; then
        step build targeted_build "${targets[@]}" || { echo "== the build failed, so no selector ran" >&2; return 1; }
    fi
    for sel in "${selectors[@]}"; do
        t=targeted_pytest; [ "$(selector_kind "$sel")" = boost ] && t=targeted_boost
        step "$sel" "$t" "$sel" || rc=1
        grep -F "== $sel: ran " "$out/${sel//[^A-Za-z0-9_.-]/_}.log" >&2
    done
    return "$rc"
}

if [ "${#selectors[@]}" -gt 0 ]; then
    targeted "$@"; status=$?
    printf 'total\t%s\t%s\n' "$SECONDS" "$status" >> "$timings"
    echo "== wall time per case (seconds):" >&2
    cat "$timings" >&2
    [ "$(wc -l < "$sccache_hits_record")" -le 1 ] || { echo "== compiler cache hits:"; cat "$sccache_hits_record"; } >&2
    [ ! -s "$BUILD_RECORD" ] || { echo "== build phases (seconds):"; cat "$BUILD_RECORD"; } >&2
    [ ! -s "$cases" ] || python3 .aidev/junit_cases.py "$out/junit.xml" "targeted-$suite" "$cases"
    echo "== targeted run $( [ "$status" -eq 0 ] && echo passed || echo FAILED ) (reports in $out): it is not a result of suite $suite or of any step; the slot's gates run its steps" >&2
    exit "$status"
fi

for group in "$@"; do
    IFS=, read -ra group_steps <<< "$group"
    for s in "${group_steps[@]}"; do
        case "$s" in
            build|chain-smoke|chain-tests|plugin-api|plugin-tests|integration|hived-testnet|hived-mainnet|wallet-patterns|hiveio-api|p2p-load|p2p-relay) ;;
            *) echo "unknown step: $s" >&2; exit 2 ;;
        esac
    done
done

# A suite whose steps were all skipped ran nothing: it exits step_skipped, its
# last line `skipped: ` and the skipped cases' reasons, rather than passing.
ran=0
for group in "$@"; do
    IFS=, read -ra group_steps <<< "$group"
    concurrently "${group_steps[@]}"; rc=$?
    [ "$rc" -eq "$step_skipped" ] || ran=1
    [ "$rc" -eq 0 ] || [ "$rc" -eq "$step_skipped" ] || status=1
done
[ "$ran" -eq 1 ] || status="$step_skipped"
printf 'total\t%s\t%s\n' "$SECONDS" "$status" >> "$timings"
echo "== wall time per step (seconds):" >&2
cat "$timings" >&2
[ "$(wc -l < "$sccache_record")" -le 1 ] || { echo "== compiler cache:"; cat "$sccache_record"; } >&2
[ ! -s "$BUILD_RECORD" ] || { echo "== build phases (seconds; .aidev/build_record.py):"; cat "$BUILD_RECORD"; } >&2
if [ "$(wc -l < "$sccache_hits_record")" -gt 1 ]; then
    echo "== compiler cache hits:"
    cat "$sccache_hits_record"
    awk -F'\t' 'NR > 1 && $2 ~ /^[0-9]+$/ && $2 > 0 && 2 * $3 < $2 {
        printf "%s: the compiler cache was cold (%s of %s compiles hit), so it compiled from scratch\n", $1, $3, $2 }' "$sccache_hits_record"
fi >&2
skipped="$(awk -F'\t' '$1 == "case" && $3 == "skip" { printf "%s%s: %s", sep, $2, $5; sep = "; " }' "$cases")"
[ -z "$skipped" ] || { echo "== skipped:"; awk -F'\t' '$1 == "case" && $3 == "skip" { print "  " $2 ": " $5 }' "$cases"; } >&2
python3 .aidev/junit_cases.py "$out/junit.xml" "$suite" "$cases"
[ "$status" -ne "$step_skipped" ] || echo "skipped: $skipped"
exit "$status"
