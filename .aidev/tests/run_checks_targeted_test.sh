#!/usr/bin/env bash
# Tests of .aidev/run-checks.sh's targeted mode (test selectors) in a scratch
# checkout, with cmake, ninja and sccache faked on PATH, a fake Boost test binary
# that ninja "builds", and a fake test-tools python: what is built, what runs,
# the exit codes, the report directory, and that a run without selectors runs
# its steps as before. Run from anywhere:
#
#   .aidev/tests/run_checks_targeted_test.sh
set -uo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
failures=0

expect() {  # NAME EXPECTED ACTUAL
    if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected [$2], got [$3]"; failures=$((failures + 1)); fi
}

has() {  # NAME TEXT FILE: whether FILE contains TEXT
    if grep -qF -- "$2" "$3"; then echo "ok   $1"; else echo "FAIL $1: no [$2] in:"; sed 's/^/    /' "$3" | tail -30; failures=$((failures + 1)); fi
}

fakes="$scratch/fakes" repo="$scratch/repo" calls="$scratch/calls"
mkdir -p "$fakes" "$repo/.aidev" "$scratch/home" "$scratch/venv/bin" "$calls"
export FAKE_CALLS="$calls" FAKE_BOOST="$fakes/boost" PATH="$fakes:$PATH"

printf '#!/bin/sh\nexit 0\n' > "$fakes/cmake"
printf '#!/bin/sh\n[ "$1" = --version ] && echo "sccache 0.14 (fake)"\n[ "$2" = --stats-format=json ] && exit 1\nexit 0\n' > "$fakes/sccache"
cat > "$fakes/ninja" <<'EOF'
#!/usr/bin/env bash
# ninja -j N TARGET...: each target appears as a file, a test binary as the fake Boost one;
# ninja -t TOOL does nothing
[ "$1" = -t ] && exit 0
shift 2
echo "$*" >> "$FAKE_CALLS/ninja"
for t in "$@"; do
    case "$t" in
        chain_test|plugin_test) mkdir -p tests/unit && cp "$FAKE_BOOST" "tests/unit/$t" ;;
        hived|cli_wallet) mkdir -p "programs/$t" && touch "programs/$t/$t" ;;
        *) mkdir -p programs/util && touch "programs/util/$t" ;;
    esac
done
EOF
# Boost's behaviour under --run_test: suite basic_tests has two cases, failing_tests
# one that fails (exit 201), any other filter matches nothing (exit 200).
cat > "$fakes/boost" <<'EOF'
#!/usr/bin/env bash
filter="" xml=""
for a in "$@"; do
    case "$a" in
        --run_test=*) filter="${a#--run_test=}" ;;
        --log_sink=*) xml="${a#--log_sink=}" ;;
        --logger=*) xml="${a##*,}" ;;
    esac
done
echo "$(basename "$0") $filter" >> "$FAKE_CALLS/boost"
case "$filter" in
    basic_tests) cases="a_test b_test" ;;
    basic_tests/a_test) cases="a_test" ;;
    failing_tests|failing_tests/bad) echo "error: in failing_tests/bad: check 1 == 2 has failed"; exit 201 ;;
    *) echo "Test setup error: no test cases matching filter or all test cases were disabled"; exit 200 ;;
esac
{ echo '<testsuite name="basic_tests">'; for c in $cases; do echo "<testcase classname=\"basic_tests\" name=\"$c\"/>"; done; echo '</testsuite>'; } > "$xml"
EOF
# The test-tools interpreter: imports succeed; pytest records its arguments and
# directory and exits FAKE_PYTEST_RC, writing one passed case when that is 0
# (none under FAKE_PYTEST_EMPTY).
cat > "$scratch/venv/bin/python3" <<'EOF'
#!/usr/bin/env bash
[ "$1" = -c ] && exit 0
shift 2
echo "$PWD ${HIVED_PATH:-no-hived} $*" >> "$FAKE_CALLS/pytest"
rc="${FAKE_PYTEST_RC:-0}"
for a in "$@"; do
    case "$a" in --junitxml=*) xml="${a#--junitxml=}" ;; esac
done
if [ -n "${FAKE_PYTEST_EMPTY:-}" ]; then echo '<testsuite/>' > "$xml"
elif [ "$rc" -eq 0 ]; then echo '<testsuite><testcase classname="test_x" name="test_a"/></testsuite>' > "$xml"; fi
exit "$rc"
EOF
chmod +x "$fakes"/* "$scratch/venv/bin/python3"

cd "$repo" || exit 1
cp "$here/run-checks.sh" "$here/build-jobs.sh" "$here/build_record.py" "$here/integration.sh" "$here/junit_cases.py" .aidev/
printf 'branches:\n  integration: "aidev/integration"\n' > .aidev/project.yaml
for m in libraries/fc libraries/appbase libraries/vendor/rocksdb libraries/vendor/zstd libraries/chain/compression_dictionaries; do
    mkdir -p "$m" && touch "$m/x"
done
wallet=tests/python/api_tests/python_patterns_tests/cli_wallet_tests
mkdir -p "$wallet" tests/python/functional/p2p_load
touch tests/python/__init__.py tests/python/conftest.py tests/python/pytest.ini tests/python/api_tests/__init__.py \
    "$wallet/test_x.py" tests/python/functional/__init__.py tests/python/functional/p2p_load/test_load.py
git init -q && git config user.email t@t && git config user.name t && git add -A && git commit -qm base

checks() {  # ARG...: "EXIT", the output in $scratch/out
    env HIVE_CHECKS_HOME="$scratch/home" HIVE_BUILD_JOBS=1 HIVE_TEST_JOBS=2 HIVE_TEST_TOOLS_VENV="$scratch/venv" \
        AIDEV_SCCACHE_WEBDAV_ENDPOINT= SCCACHE_REDIS= HIVE_SCCACHE_REDIS= \
        .aidev/run-checks.sh "$@" > "$scratch/out" 2>&1
    echo "$?"
}
reset_calls() { rm -f "$calls"/*; }
count() { [ -f "$1" ] && wc -l < "$1" | tr -d ' ' || echo 0; }

# --- a run without selectors is unchanged ------------------------------------
expect "steps alone: exit" 0 "$(checks plain build chain-smoke)"
expect "steps alone: the build step builds every target" "chain_test plugin_test assertion_id_verifier operations_description" \
    "$(cat "$calls/ninja")"
expect "steps alone: chain-smoke runs basic_tests" "chain_test basic_tests" "$(cat "$calls/boost")"
expect "steps alone: reports in the suite's directory" yes "$([ -f test-results/plain/junit.xml ] && echo yes)"
has "steps alone: the build's phases in its log" "build: phases: configure " test-results/plain/build.log
expect "steps alone: the build's row in build-record.tsv" "build 1" \
    "$(awk -F'\t' 'NR == 2 { print $1, $11 }' test-results/plain/build-record.tsv)"
has "steps alone: the build's phases at the end of the output" "== build phases" "$scratch/out"
expect "steps alone: no targeted directory" no "$([ -e test-results/targeted ] && echo yes || echo no)"
expect "steps alone: built under CI's paths" yes "$([ -x "$scratch/home/build/tests/unit/chain_test" ] && ! grep -q "cannot use CI" "$scratch/out" && echo yes)"
expect "an unknown step is refused" 2 "$(checks plain nosuchstep)"

# --- a Boost selector after a slot's steps -----------------------------------
reset_calls
touch test-results/plain/kept
expect "chain_test case: exit" 0 "$(checks plain p2p-load build chain-smoke,plugin-api chain_test:basic_tests/a_test)"
expect "chain_test case: only chain_test is built" "chain_test" "$(cat "$calls/ninja")"
expect "chain_test case: only the selected case runs" "chain_test basic_tests/a_test" "$(cat "$calls/boost")"
expect "chain_test case: the slot's steps do not run" 0 "$(count "$calls/pytest")"
has "chain_test case: names what ran" "== chain_test:basic_tests/a_test: ran 1 test case(s): basic_tests/a_test" "$scratch/out"
has "chain_test case: says it is not a slot result" "it is not a result of suite plain or of any step" "$scratch/out"
has "chain_test case: names the steps not run" "not running the steps given beside the selectors: p2p-load build chain-smoke,plugin-api" "$scratch/out"
expect "chain_test case: reuses the build directory" "yes no" "$([ -x "$scratch/home/build/tests/unit/chain_test" ] && echo yes) $([ -e build ] && echo yes || echo no)"
expect "chain_test case: the suite's reports are kept" yes "$([ -f test-results/plain/kept ] && echo yes)"
expect "chain_test case: own junit report" yes "$([ -f test-results/targeted/plain/junit.xml ] && echo yes)"
has "chain_test case: the junit case is the selector" 'name="chain_test:basic_tests/a_test"' test-results/targeted/plain/junit.xml

reset_calls
expect "direct form: exit" 0 "$(checks quick plugin_test:basic_tests chain_test:basic_tests)"
expect "direct form: both binaries in one build" "plugin_test chain_test" "$(cat "$calls/ninja")"
expect "direct form: each selector runs" "plugin_test basic_tests|chain_test basic_tests" "$(paste -sd'|' "$calls/boost")"

expect "a selector matching nothing fails" 1 "$(checks quick chain_test:no_such_suite)"
has "a selector matching nothing is named" "selector chain_test:no_such_suite matches no test" "$scratch/out"
has "a selector matching nothing fails the run" "targeted run FAILED" "$scratch/out"
expect "an empty Boost filter fails" 1 "$(checks quick plugin_test:)"
has "an empty Boost filter is named" "selector plugin_test: matches no test" "$scratch/out"
expect "a failing case fails" 1 "$(checks quick chain_test:failing_tests/bad)"
has "a failing case's failure is shown" "check 1 == 2 has failed" "$scratch/out"
expect "snapshots_tests alone: still run" 1 "$(checks quick plugin_test:snapshots_tests)"
has "snapshots_tests alone: warned" "snapshots_tests fails without the plugin_test suites" test-results/targeted/quick/plugin_test_snapshots_tests.log

# --- Python selectors --------------------------------------------------------
reset_calls
expect "pytest case: exit" 0 "$(checks full-wallet-patterns wallet-patterns "$wallet/test_x.py::test_a")"
expect "pytest case: builds hived, cli_wallet and get_dev_key" "hived cli_wallet get_dev_key" "$(cat "$calls/ninja")"
has "pytest case: runs only the selected test" "api_tests/python_patterns_tests/cli_wallet_tests/test_x.py::test_a" "$calls/pytest"
has "pytest case: against the built hived" "$scratch/home/build/programs/hived/hived" "$calls/pytest"
has "pytest case: names what ran" "ran 1 test case(s): test_x/test_a" "$scratch/out"

reset_calls
expect "p2p_load test: exit" 0 "$(checks quick tests/python/functional/p2p_load/test_load.py)"
expect "p2p_load test: builds nothing" 0 "$(count "$calls/ninja")"
has "p2p_load test: without hived" " no-hived " "$calls/pytest"
has "p2p_load test: as p2p-load, not testnet" "-n 2 -m not testnet" "$calls/pytest"

reset_calls
expect "a missing Python path fails" 1 "$(checks quick tests/python/functional/nothing.py)"
has "a missing Python path is named" "selector tests/python/functional/nothing.py matches no test" "$scratch/out"
expect "a missing Python path builds nothing" 0 "$(count "$calls/ninja")"
expect "a Python path outside tests/python fails" 1 "$(checks quick libraries/x.py)"
has "a Python path outside tests/python is named" "selector libraries/x.py matches no test" "$scratch/out"
expect "a test pytest does not collect fails" 1 "$(FAKE_PYTEST_RC=5 checks quick tests/python/functional/p2p_load/test_load.py::nope)"
has "a test pytest does not collect is named" "selector tests/python/functional/p2p_load/test_load.py::nope matches no test" "$scratch/out"
expect "a failing pytest test fails" 1 "$(FAKE_PYTEST_RC=1 checks quick tests/python/functional/p2p_load/test_load.py)"
expect "a passing pytest run that ran nothing fails" 1 "$(FAKE_PYTEST_EMPTY=1 checks quick tests/python/functional/p2p_load/test_load.py)"
has "a passing pytest run that ran nothing is named" "test_load.py matches no test: it ran no test case" "$scratch/out"

[ "$failures" -eq 0 ] && echo "all passed" || { echo "$failures failed"; exit 1; }
