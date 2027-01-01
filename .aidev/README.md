# hive under AIDEV

AIDEV verifies changes to this repository through the slots in `project.yaml`,
integrates them into `aidev/integration`, and people merge that into `develop`
through merge requests (as in hive/haf), **keeping the source branch**
(`aidev/integration` is protected). Pushes to AIDEV branches (`ai/*`,
`session/*`, `aidev/integration`) start no GitLab CI pipeline, and `ai/*` never
runs CI: AIDEV's own gates verify that work; see `.gitlab-ci.yaml` `workflow:`.
A `session/*` branch runs CI only in a pipeline started through the API
(`aidev ci run`) or the web, for when a lead wants CI evidence on a session tip
(before promote, say). It uses hive's shared runners, so start one on request
only, not for every landing. `develop` requires a successful pipeline, so start
one on `aidev/integration` (web or API) before merging its MR.

## Suites

`.aidev/run-checks.sh <suite> <step>[,<step>...]...` runs the named steps and writes
`test-results/<suite>/junit.xml`, one test case per step, plus each test
binary's own junit report, `timings.tsv`, each step's wall time, `sccache.tsv`,
the compiler cache each building step used, and `build-record.tsv`, where each
build's time went (below; all three also printed at the end of the output).
`chain-tests` and `plugin-tests` write `<step>-units.tsv`, each test unit's wall
and CPU seconds, longest first: a unit whose CPU time is a small part of its wall
time spends it waiting. Steps joined by commas run at the same time and share
`HIVE_TEST_JOBS` test processes (default: min(8, nproc)) evenly; when one ends, the
others take over its share (the step's `run_chain_tests_parallel.sh` reads its
parallelism from a file GNU parallel re-reads as each unit ends), and the log says
`== <step>: now N test processes`. On INT or TERM (the slot wall) the script stops
every step still running and the test processes under it.

A failing step's junit case carries its cause first (`.aidev/junit_cases.py`,
tested by `.aidev/tests/junit_cases_test.sh`): each of ninja's `FAILED:` lines with
the failed command's output (the compiler error) and the command itself, shortened,
then the last 80 lines of the step's log; the first `FAILED:` line is also appended
to the failure message. A step with no `FAILED:` line (a test step) carries the tail
alone, as before, and the test binary's own junit report names its failing cases.
The cause comes first so that a reader keeping only the start of the text (AIDEV
stores the start of a failure's text) still sees it; the step's output on failure
is the same text.

| Step | What |
|---|---|
| `build` | configure and build the testnet `chain_test` and `plugin_test` with CI's cmake arguments, and `operations_description.json` (`<build>/bin`, as CI's `testnet_node_build` exports it) |
| `chain-smoke` | `chain_test --run_test=basic_tests` (includes the state-definition tests) |
| `chain-tests` | every `chain_test` suite in parallel (`scripts/run_chain_tests_parallel.sh`, CI's `chain_test`) |
| `plugin-api` | `plugin_test` without `witness_tests` (CI's `plugin_test_api`) |
| `plugin-tests` | all of `plugin_test` (CI's `plugin_test_api` + `plugin_test_witness` + `plugin_test_p2p_protocol`) in parallel: the suites other than `witness_tests` and `p2p_protocol_tests` as one process, each case of those two as its own; the `p2p_protocol_tests` cases in a pool of their own (below) |
| `integration` | off unless `HIVE_AIDEV_INTEGRATION=1`; the `tests/integration` scripts the diff selects, each against a hived image built from the checkout (below) |
| `hived-testnet`, `hived-mainnet` | `hived`, `cli_wallet` and `shared_memory_file_util` with CI's arguments, into `<report dir>/bin` (what `integration` builds an image from; its `hived-*` suites' directories are not declared artefacts) |
| `wallet-patterns` | the cli_wallet Python pattern tests (CI's `python_pattern_testnet_tests`) against the testnet `hived`, `cli_wallet` and `get_dev_key` it builds with `hived-testnet`'s arguments (below) |
| `hiveio-api` | when the diff changes the openapi documentation or the generator: generate the hiveio_api package, run the generator tests and build the wheel (CI's `hiveio_api_package`, offline; below) |
| `p2p-load` | when the diff changes the p2p load harness (`tests/python/functional/p2p_load`): its tests that need no hived (`-m "not testnet"`), in the image's test-tools environment |
| `p2p-relay` | when the diff reaches p2p, the network code or the transaction size limits: `plugin_test --run_test=p2p_relay_tests`, large transactions relayed across three hived nodes (below) |

| Slot | Steps |
|---|---|
| quick | p2p-load, build, chain-smoke, plugin-api |
| full | suite `default`: build, then chain-tests, plugin-tests, hiveio-api and p2p-relay at the same time; suite `integration`: integration (off; below); suite `wallet_patterns`: wallet-patterns, when the diff reaches the wallet (below) |
| baseline | build, then chain-tests, plugin-tests, hiveio-api and p2p-relay at the same time |
| canary | build, chain-smoke, plugin-api |

In `quick`, `canary` and `coverage`, `chain-smoke` and `plugin-api` run at the same
time after `build` (`build chain-smoke,plugin-api`).

Each suite of `full` and `baseline` declares `memory:`, what AIDEV reserves on the
host for one run until it has measured the suite's own runs (the suite's container
is capped a headroom above it, 1.25× by default): `full`'s `default` and `baseline`
28g, `full`'s `integration` 12g (40g together), `full`'s `wallet_patterns` 16g (after
`default`, never beside it). `quick`, `canary` and `coverage` declare 24g, 12
build jobs: priced from their own runs instead, they were capped near what a build
at one job peaks at (~2 GB, 2.5 GB with the headroom), which left the next build
one job, so quick built in ~580 s at a 99.8% compiler cache hit rate (#998). Source
for `full` and `baseline`: over 14 `run_full_tests` runs
(2026-10-13/14, before the integration suite was on), the pull host's free memory
fell by 6-14 GB on steem-11 (32 threads) and up to 35 GB on steem-3 and steem-5
(48 threads), host-wide samples ~30 s apart. The peak is the build, `ninja -j nproc`
uncapped, so it grows with the host's threads. Since the build's jobs follow its
memory, `default` peaked at 22-23.6 GB (hive-simple workflows 1199-1227,
2026-11-23/24), so it and `baseline` declare 28g and plan 2560 MB a build job
(`HIVE_BUILD_JOB_MEMORY_MB`): under a 35 GiB cap (1.25x) that is 13 jobs, and a cold
build (no compiler cache hits) peaked at 23 GiB in ~580 s, where 2048 MB a job
would be 17 jobs peaking at 29 GiB in ~490 s (steem-3, 2026-11-25). `integration` was not measured: it
is estimated as one hived build at a time (`hived-testnet`, `hived-mainnet`, mostly
compiler-cache hits, then the hived link) and then the scripts' nodes (a 5.1M-block
mainnet sync, testnet nodes at 128M `shared-file-size`). Its builds and nodes are
the host daemon's containers, outside the suite's, so AIDEV never measures them
and this figure stays its price.

`plugin_test` suites other than `witness_tests` are not run singly: `snapshots_tests` fails
when run without the suites before it (it passes in the full `!witness_tests` order, as in CI).
`witness_tests` and `p2p_protocol_tests` cases are: each gets its own data directory
(`HIVE_TEMPDIR`) and its p2p node listens on no fixed port. `p2p_protocol_tests` is disabled
by default, so `!witness_tests` (and `plugin-api`) leaves it out; so is `p2p_relay_tests`, which
only `p2p-relay` runs.

`plugin-tests` runs its units in two pools at the same time. `witness_tests` and the other
suites share the step's test processes, `colony_basic_test` first: it drives 3 s blocks through
seven witness schedules, ~450 s, and no packing makes the step shorter than it. The 225
`p2p_protocol_tests` cases run in `HIVE_P2P_TEST_JOBS` processes of their own (default: min(8,
nproc), outside the steps' shared `HIVE_TEST_JOBS`): they mostly wait for the node's timeouts
and quiet periods (~3% of their wall time is CPU; the longest, `stalled_head_restarts_sync_test`,
~130 s), so in a pool of their own they fit beside `colony_basic_test` (~360 s at 8) instead of
after it. That pool starts once `plugin-tests` runs alone, when the steps beside it have ended
(at once when it is the only step): its cases start a node every few seconds, and started
beside `chain-tests` they made it take 304 s instead of 133 s and failed timing-sensitive cases
of both pools while it ran. Each case is still its own process, as in CI: each starts its own
node, so a case cannot affect another through node-wide state.

## Targeted runs

To check one test while writing it, give `run-checks.sh` a test selector instead of
(or after) steps:

    .aidev/run-checks.sh <suite> [<step>...] <selector>...
    aidev test run --slot quick --with-stack -- <selector>...

| Selector | Runs |
|---|---|
| `chain_test:<filter>`, `plugin_test:<filter>` | that binary with `--run_test=<filter>`: a suite, `suite/case`, or any Boost filter. A suite disabled by default (`p2p_protocol_tests`, `p2p_relay_tests`) runs when named. |
| `tests/python/<path>[::<test>]` | that pytest file, directory or test, in the image's test-tools environment, as `wallet-patterns` runs its tests: against a testnet `hived`, `cli_wallet` and `get_dev_key` it builds. Under `tests/python/functional/p2p_load` it runs as `p2p-load` does: `-m "not testnet"`, no hived built. |

Any argument of those forms makes the run targeted: the steps beside the selectors
are not run, and the output says which were left out. That is how the wrapper's form
works: `aidev test run --slot quick -- <selector>` appends the selector to the slot's
own steps (`quick p2p-load build chain-smoke,plugin-api <selector>`). `full` has
several suites, so there name one: `aidev test run --slot full --suite default --
<selector>`.

- It builds only the targets the selectors need (`chain_test`, `plugin_test`, or
  `hived cli_wallet get_dev_key`), all in one ninja run, in the build directory and
  with the cmake arguments and compiler cache of the `build` step, then runs each
  selector as one junit case named after it. Each case's output names the test cases
  it ran.
- A selector that matches nothing fails, naming it: a Boost filter Boost rejects
  (exit 200, "no test cases matching filter"), a Python path that does not exist or
  lies outside `tests/python/`, a test pytest cannot collect (exit 4 or 5), and any
  selector that passes with no test case in its junit report. Python paths are
  checked before anything is built.
- A failing case fails the run (exit 1) and its output carries the failure.
- `snapshots_tests` fails without the `plugin_test` suites before it (above); selected
  alone it still runs, with a note in its log saying so.
- Reports go to `test-results/targeted/<suite>/`, never to `test-results/<suite>/`,
  so a targeted run cannot replace a suite's reports. The run ends with `targeted run
  passed` or `FAILED` and says it is not a result of the suite or of any step. AIDEV
  leaves pass-through runs (`aidev test run ... -- ...`) out of gate reuse, so the
  quick, full and canary gates still run their own steps; run `aidev test affected`
  once when the test is done.

Without a selector every step runs as before. `.aidev/tests/run_checks_targeted_test.sh`
tests the targeted mode with cmake, ninja, sccache, a Boost binary and test-tools faked.

**Build directory.** Each `aidev test run` call gets a new container, and the build
directory (`/home/hived/build`) is inside it, so through the wrapper every call
configures and fetches each object it needs from the compiler cache; the saving is
building one test binary instead of the build step's four targets, and running one
case instead of whole steps. Called again inside one container, the script reuses the
source mirror and build directory an earlier call made of the same checkout (it used
to fall back to `./build`), so ninja rebuilds only what changed.

**Time** (steem-9, 2027-01-01, warm compiler cache; each `aidev test run --slot quick
--with-stack -- <selector>` a new container, the time the script's own, beside the step the
test belongs to):

| Selector | Build | Test | Whole run | The step(s) it replaces |
|---|---|---|---|---|
| `chain_test:basic_tests/parse_size_test` | 80 s (`chain_test`) | 0 s | 81 s | `build` + `chain-smoke` 15 s; `chain-tests` in `full` |
| `plugin_test:json_rpc/basic_validation` | 73 s (`plugin_test`) | 0 s | 74 s | `build` + `plugin-api` 85 s; `plugin-tests` in `full` |
| `tests/python/.../test_get_open_orders.py::test_get_open_orders_json_format` | 63 s (`hived cli_wallet get_dev_key`) | 8 s | 72 s | `wallet-patterns`, ~150 s warm (below) |
| all three at once | 124 s | 9 s | 133 s | |

The quick slot itself on the same host and day took 1010 s: `build` 920 s at a 100%
cache hit rate, under a load average of 28-39 from other suites (warm and unloaded
it took 76 s at 12 jobs, `project.yaml`), then `chain-smoke` 15 s and `plugin-api` 85 s at the same time. In
one container (the script run twice with `docker run` on steem-9 against the site's
WebDAV cache), a second call with nothing changed took 5 s (ninja has nothing to do);
after a one-line change to `parse_size_test` it recompiled one unit, a cache miss, and
took 202 s: that chain_test unit's compile and the link dominate, so a changed test
costs about as much in a fresh container as in a reused one.

## Wallet pattern tests

`tests/python/api_tests/python_patterns_tests/cli_wallet_tests` compares the
cli_wallet's `help`, `gethelp` and command outputs with stored patterns, so a
change to the wallet's API surface that leaves them behind fails there. The
`full` slot's `wallet_patterns` suite runs them as CI's
`python_pattern_testnet_tests` does: pytest with `-m "not testnet and not
mainnet_5m and not live_mainnet"`, 600 s per test and 720 s in all, one xdist
worker per `HIVE_TEST_JOBS`, junit in
`test-results/full-wallet-patterns/wallet-patterns.xml`.

- **Selected by the diff.** Its `select`, `.aidev/wallet-patterns-select.sh`, runs
  host-side before the suite (as `integration-select.sh` does, with the same diff
  base) and exits 77, the suite skipped and adding no time, unless the diff changes
  `libraries/wallet/`, `programs/cli_wallet/`, `libraries/protocol/` (the operation
  shapes the wallet prints) or the patterns; else it prints the paths that selected
  it. `.aidev/tests/wallet_patterns_select_test.sh` tests it in a scratch repository.
- **Its own build.** A suite's container keeps nothing of another's, so the step
  builds `hived`, `cli_wallet` and `get_dev_key` (with CI's testnet cmake arguments
  and the same `/home/hived` paths). 795 of their 801 compiles are `default`'s,
  which `default`'s build has just put in the compiler cache however cold it found
  it; the other 6 (the wallet library and the three programs' mains) take 65 s
  cold at 6 jobs, the container peaking at 7.4 GB. With 797 of 801 hits the build
  took 180 s and the step 251 s with its ~1 min of tests (steem-3, 2026-12-01);
  fully warm, ~150 s (2026-11-25). The log's `build:`
  lines give the job count and the build's wall time. It builds no
  `shared_memory_file_util` (`hived-testnet` does): `default` never compiles it,
  so after a header change it compiled alone for 602 s at 11.9 GB and timed the
  suite out (#1269). It needs the stack's relay for that cache, so it runs after
  `default` rather than `concurrent`ly; its 900 s timeout and `default`'s 1500 s
  share `run_full_tests`' 2400 s.
- **The test-tools environment is the image's.** The suite has no network, so
  `.aidev/runtime/Dockerfile` installs, into `/opt/test-tools-venv`, the main group
  of `tests/python/hive-local-tools/poetry.lock` (test-tools, wax, beekeepy,
  hiveio-api, pytest and its plugins), as CI's test jobs do; `hive_local_tools`
  and `tests_api` come from the checkout through `PYTHONPATH`. The lock is an
  image input, so a lock move rebuilds the image. CI also installs the
  `hiveio-api` wheel built from the commit; the image has the lock's. Where `$HIVE_TEST_TOOLS_VENV/bin/python3`
  (`/opt/test-tools-venv` by default) cannot import test-tools, pytest-xdist and
  pytest-timeout, the step builds nothing and is skipped as
  `test_tools_unavailable`, its log the import error, and the suite exits 77.
- **Out of the checkout.** test-tools writes each module's nodes and wallets in a
  `generated_during_*` directory beside it, so the step copies the tests (with
  `tests/python`'s `pytest.ini` and `conftest.py`) to
  `test-results/full-wallet-patterns.work/`, beside the declared report directory
  rather than in it, builds the binaries into it and runs the tests there. Every
  file in the report directory is an artefact, and the nodes leave hundreds
  (block_log parts, RocksDB files), so the copy goes when the step ends; when
  tests fail, the last 64 KiB of the failed tests' node logs (at most 20 logs of
  10 tests, none from `blockchain/`) are kept in
  `test-results/full-wallet-patterns/wallet-patterns-nodes/`, beside the junit
  report and the step's log.

To run it by hand, in the checks' image as in "The compiler cache" below:
`.aidev/run-checks.sh full-wallet-patterns wallet-patterns`.

## The hiveio_api package

GitLab CI's `hiveio_api_package` (`scripts/ci-helpers/hiveio_api_package.sh`)
generates the hiveio_api client from `libraries/plugins/apis/documentation/openapi.json`
and hived's `operations_description.json`, tests it and builds its wheel. A spec
change the generated client cannot take (a property both required and nullable, as
#878 made) fails there, in `tests/test_generated_package.py`. `full`'s `default`
suite (and `baseline`) runs the same in its `hiveio-api` step, beside chain-tests
and plugin-tests, sharing their test processes:

- **Change-scoped.** The step runs only when the diff changes
  `libraries/plugins/apis/documentation/` or `libraries/plugins/apis/api_generation/`
  (the diff base as for the integration scripts below: `AIDEV_BASE_REF`, else
  `AIDEV_IMPLEMENT_BASE_SHA`, else the merge base with `origin/aidev/integration`);
  else it is skipped as `not_selected`, in under a second, and its test processes
  go to the steps beside it.
- **The suite's own build.** `build` builds the `operations_description` target
  (an `ALL` target, so CI's `testnet_node_build` exports it too) into
  `<build>/bin/operations_description.json`; without it the step is skipped as
  `operations_description_unavailable`.
- **The image's generator environment.** The suite has no network, so
  `.aidev/runtime/Dockerfile` installs, into `/opt/api-generation-venv`, the main
  group of `libraries/plugins/apis/api_generation/api_generation/poetry.lock`, the
  pytest of the test-tools lock (CI installs python-test-tools' constraints) and the
  build backend `python_api_package/pyproject.toml` requires. Where
  `$HIVE_API_GENERATION_VENV/bin/python3` (`/opt/api-generation-venv` by default)
  cannot import them, or the suite's user has no `poetry` (the image's is under
  `/home/hived`), the step is skipped as `api_generation_unavailable`.
- **What runs.** `generate_api_packages.sh` into the checkout's gitignored
  `python_api_package/hiveio_api` (where CI generates it), the generator tests
  with `HIVEIO_API_REQUIRE_GENERATED_PACKAGE=1` (junit report
  `test-results/<suite>/hiveio-api.xml`), and the wheel, built without build
  isolation into `test-results/<suite>/hiveio-api-dist/`. Installing the wheel
  with its dependencies, importing the published hiveio-test-tools with it,
  the registry check and deploying need the network and stay in CI. The step
  takes ~30 s.

To run it by hand, in the checks' image as in "The compiler cache" below, after a
`build`: `.aidev/run-checks.sh full hiveio-api`.

## The large-transaction relay test

`plugin_test`'s `p2p_relay_tests/large_transactions_relayed_across_three_nodes` runs three
hived nodes in one process, in a line A - B - C on loopback (peer advertising off, so C
reaches A only through B), on a chain whose only witness, producing on C, votes blocks of
`HIVE_MAX_BLOCK_SIZE`. It submits to A three transfers needing 4720 signatures each (the
authority of `rc_tests`' `rc_multisig_recover_account`, over 300 kB a transaction, signed
once) and a comment over the 1 MiB send queue limit, and checks that B and C each applied
every one of them as a transaction from its peer (C before any block held it), that A
received them back in blocks, and that no node logged a send queue overflow or lost a peer. It is
what would have caught the oversized-reply disconnect of #1225 between real nodes.

- **Change-scoped.** `full`'s `default` suite (and `baseline`) runs it in its `p2p-relay`
  step, beside chain-tests and plugin-tests, from the build those already use, when
  `.aidev/p2p-relay-select.sh` selects it: the diff (the same base as `hiveio-api`)
  changes `libraries/net/`, `libraries/plugins/p2p/` or the test, or changes a size
  limit (`HIVE_MAX_BLOCK_SIZE`, `HIVE_MAX_TRANSACTION_SIZE`, `HIVE_MIN_BLOCK_SIZE_LIMIT`
  in `config.hpp`, the transaction size check in `database.cpp`). Otherwise the step is
  skipped as `not_selected` in under a second. `.aidev/tests/p2p_relay_select_test.sh`
  tests the selection in a scratch repository.
- **Disabled by default** in `plugin_test`, so `plugin-tests`, `plugin-api` and CI's
  plugin test jobs leave it out.

To run it by hand, in the checks' image as in "The compiler cache" below, after a
`build`: `.aidev/run-checks.sh full p2p-relay`.

## Integration scripts

The docker-based scripts in `tests/integration/` run in GitLab CI, and in the
`full` slot's `integration` suite when the diff reaches them. The step lives in
`.aidev/integration.sh`; `.aidev/tests/integration_test.sh` tests its decisions
(host paths over mountinfo fixtures, the time budget, the build plan, the
Dockerfile-stage check, the diff base) and the selector's without docker, and,
where a docker daemon and the checks' image are at hand, that the image build's
output is handed back to the invoking user however its container ends.

### On, selected before admission, beside `default`

The suite declares `HIVE_AIDEV_INTEGRATION: "1"` and `docker: true` (a protected
sandbox setting, in effect once a maintainer approves it). With
`HIVE_AIDEV_INTEGRATION` not 1 the step does nothing but record one skipped
case, `off`.

AIDEV admits a `docker: true` suite into a dev docker slot (`sandbox.dev`'s
memory, 5.5 GB when undeclared; waiting up to 900 s on a busy host) before its
command runs. So the suite's `select`, `.aidev/integration-select.sh`, runs
first, host-side in AIDEV's worker (bash, git, coreutils/grep/sed and the
docker CLI only, no container started, nothing built or written): it exits 77,
the suite skipped with its last line as the reason, when the step is off, when
there is no diff base, or when the diff selects no script the step can run here
(one needing CI-only fixtures does not count); and, as
`skipped: <reason> (selected: <scripts>)`, when no docker daemon answers, there
is no compose plugin, or the time plan (below) does not fit the suite's
`HIVE_INTEGRATION_BUDGET` for any of them. Else 0, printing the plan, the
scripts it defers and the ones it runs. Most diffs
select none and so wait for no docker slot.

The suite is `concurrent: true`: when selected, it runs beside `default`'s
build, chain_test and plugin_test instead of after them. Its own hived images
build in a separate container while `default` builds, so the two compiles share
the CPU; the scripts mostly wait on docker and block production and overlap well.
secp256k1-zkp's autogen writes into its source directory, so the step's builds,
which run as root, get a copy of its tracked files at that path: a root-owned
`autom4te.cache` there would fail `default`'s build.

Each build's ninja runs `min(nproc, usable memory / HIVE_BUILD_JOB_MEMORY_MB)`
jobs (at least 1; 2048 MB per job by default, 2560 MB in `full`'s `default` and
`baseline`), the usable memory being the
container's cgroup limit less its usage, else the host's `MemAvailable`; the
step's log says `build: N jobs (...)`. `HIVE_BUILD_JOBS` overrides the count
(`.aidev/build-jobs.sh`, tested by `.aidev/tests/build_jobs_test.sh`). There is
no load limit (`ninja -l`): under one, ninja starts no job while the host's load
average is above it unless none is running, so on a host another workload keeps
above its thread count a build of cache hits ran one job at a time (637 s instead
of ~80 s, #1306).

Each build also records where its time went (`.aidev/build_record.py`, tested by
`.aidev/tests/build_record_test.sh`), in its log (`build: phases: ...`) and as a
row of `build-record.tsv`: the configuration's seconds; ninja's, split into
compiling (an object file being compiled or fetched from the compiler cache),
linking (a library or executable), other edges (code generation, external
projects) and nothing running (ninja loading and checking the tree, or
waiting); the parallelism its edges reached against its job count, and how long
it ran at full width; and the host's one-minute load at the start, its mean and
its maximum (sampled every 5 s), with `nproc`. A build far from its job count
with nothing failing says it waited; with the load beside it, on what.

AIDEV caps, deprioritises and reaps only the suite's own container; the step's
builds and the scripts' nodes are the host daemon's. So the step, and the scripts
in their runner, call docker through `.aidev/docker-shim/docker`: with
`AIDEV_ENV_CONTAINER_OWNER` set, every container they start carries the label
`aidev.env-container.owner` with that owner, and `--oom-score-adj 900`, and every
image they build the label, which its containers inherit. `docker compose` starts
its containers through the daemon's API, not `docker run`: the services of
`test_snapshot_bootstrap.sh` get the label and OOM score from its generated
`compose.test.yml` instead. The binaries' build container is capped at
`AIDEV_ENV_CONTAINER_MEMORY_BYTES` when set, memory and swap together
(`--memory-swap` equal to `--memory`), and gets `HIVE_BUILD_JOBS`. Without these variables nothing changes.

To run the selector by hand: `HIVE_AIDEV_INTEGRATION=1 .aidev/integration-select.sh`;
the step, on a host with docker:
`HIVE_AIDEV_INTEGRATION=1 .aidev/run-checks.sh full-integration integration`.

### Selection

`integration_table` maps changed paths to scripts: `docker/`, the `Dockerfile`,
the scripts the image and its runtime stages use select
`test_snapshot_bootstrap.sh` and `test_exchange_node_block_log_pruning.sh`; the
exchange instance's scripts select the latter; `libraries/chainbase/`, and a
change to `database.cpp`/`database.hpp` whose lines or enclosing function name
`open`/`resize`, select `test_snapshot_bootstrap.sh`; a changed
`tests/integration/test_*.sh` selects itself. The diff is taken from
`AIDEV_BASE_REF` (the gate's base, which AIDEV sets for this project's suites),
else `AIDEV_IMPLEMENT_BASE_SHA`, else the merge base with
`origin/aidev/integration`; the step prints which, as
`diff base: AIDEV_BASE_REF=<sha>`.

### Skips

A skip records a skipped case naming its reason and never fails the slot. The
step repeats select's checks when it runs; when it ends having run none of the
selected scripts (and none failed), the suite exits 77, its last line `skipped: `
and the skipped cases' reasons, so it is never reported passed for running
nothing (`run-checks.sh` exits 77 for any suite whose steps were all skipped).
When some scripts ran, they decide the verdict; every skipped case's reason is
listed at the end of the output either way.

| Reason | When |
|---|---|
| `off` | `HIVE_AIDEV_INTEGRATION` is not 1 |
| no diff base / selects no script | nothing to run (no time spent) |
| `docker_capability_unavailable` | no docker daemon reachable |
| `docker_compose_unavailable` | no compose plugin on this host |
| `sccache_unreachable` | CI's sccache Redis does not answer and the time left cannot fit the cold builds as measured on this host and a script |
| `out_of_time` | the time left of the budget cannot fit the builds as measured on this host and a script, or an image build or a script reached the deadline |
| `docker_paths_unshared` | the checkout's path on the daemon's host cannot be resolved, or a container given it does not see the checkout |
| `instance_base_unpublished` | the registry's `minimal-runtime:${CI_IMAGE_TAG}` cannot be pulled |
| needs fixtures only CI has | a selected script other than the two above |

### Time

AIDEV hands a suite no deadline, so the step keeps its own: it ends by the
earlier of `HIVE_INTEGRATION_BUDGET` (2100 s, the suite's `timeout`: the
40 min `run_full_tests` activity less the 300 s a suite's wall keeps for it) from its
start and `HIVE_INTEGRATION_ACTIVITY_SECONDS` (2400 s, `run_full_tests`'
start-to-close) from when the slot's first suite started (its
`test-results/full/started-at`; `default` starts with this suite, so when it has
not written that file yet the step's own start stands in, and an earlier run's
file still there can only make the deadline earlier), less
`HIVE_INTEGRATION_MARGIN` (300 s). Each
script gets CI's timeout (2100 s, 1800 s) or what is left, whichever is shorter,
and is not started with less than it needs at least (300 s, 600 s). A script
stopped at CI's timeout fails; one stopped at the deadline is `out_of_time`.
The script is given the epoch second it is stopped at as
`HIVE_INTEGRATION_DEADLINE`, which `tests/integration/conftest.sh` takes as its
steps' ceiling (less 60 s), ending with `timeout`'s status, 124, when a step
reaches it; a step also fails once it makes no progress for
`HIVE_INTEGRATION_STALL_SECONDS` (300 s). `tests/integration/conftest_test.sh`
tests those helpers against stub containers.

The plan (select's and the step's, printed as `plan: ...`) takes, for each
image, what its step (`integration-image-<network>`) last took on this host with
the compiler cache as it is now (warm or cold), and each selected script's least
time. The images build one after another and the scripts then run side by side,
so a plan fits when its builds and its longest least time do. Scripts join the
plan the cheapest first: one whose image is already planned before one adding a
build, then the one the plan ends soonest with. A script that does not fit is
deferred, reported as the skipped case `integration-<script>` with
`deferred: out_of_time: ...`, and its image is not built; when none fits the
suite is skipped. The step keeps that measurement on the docker daemon, as
the name of a volume labelled `hive.integration.build=<network>-<cache>`
(`hive-integration-build-testnet-warm-412`), because the run's checkout and
results go with it: a build's time when it builds; when the deadline cuts it
off, that it takes longer than it ran (`...-gt900`), unless a longer build was
already measured. A build not measured on this host yet is planned at nothing,
so the run tries it and measures it, bounded by its deadline.

### Images

For each network a selected script needs (testnet for the snapshot bootstrap,
mainnet for the exchange node), the step builds the binaries in the checks'
image with CI's paths and cmake arguments on the host's network, where sccache
uses the site's WebDAV cache (`AIDEV_SCCACHE_WEBDAV_ENDPOINT`, passed through)
if it answers, else CI's Redis if that does, else a local cache; the plan's
compiler cache is warm when either answers. Then the
`Dockerfile`'s `instance` stage around them (its `build` stage replaced through
`--build-context`). Its base is the registry's `minimal-runtime:${CI_IMAGE_TAG}`,
unless the diff changes a line above the `build` stage or a file the runtime
stages add (`scripts/setup_ubuntu.sh`, `scripts/openssl.conf`): then the
`minimal-runtime` stage is built from the change.

### Paths and runs

The scripts bind-mount their work directories, and a worker's paths are not the
daemon host's. The step reads the daemon's mount table (through a container in
the host's PID namespace), maps the checkout from its own mount (the longest
mount point holding it: device and path within it) to the host's mount of that
device, and checks that a container given the result sees the checkout. The
scripts run side by side in the checks' image, which brings its own compose
plugin (`.aidev/runtime/Dockerfile`; an older image gets this host's), with the
checkout at its host path, and `HIVE_AIDEV_INTEGRATION=1`; one run per script per host at a time (their
container names are fixed), held by a `hive-integration-lock-<script>` docker
network. `test-results/full-integration/` gets one junit case per image and per
script, named `integration-<script>`, and each script's `*.log` files; the rest of
its work directory is deleted. A part a script skips, a `NAME<tab>REASON` line in
its work directory's `skipped.log`, is the skipped case
`integration-<script>-NAME`: `test_snapshot_bootstrap.sh` skips its compose cases
as `compose` (`docker_compose_unavailable`) when `docker compose` does not run in
the runner, which a host's plugin linked against a newer glibc than the image's
does not; in CI it fails instead.

## Test unit timeouts

`scripts/run_chain_tests_parallel.sh` runs each unit under its own `timeout -k 30`:
600 s for a `chain_test` unit, 900 s for a `plugin_test` one (`colony_basic_test`
takes ~450 s on a quiet host). These are floors. The profile opts into AIDEV's
adaptive timeouts (`timeouts: {enabled: true}`; aidev's
`docs/operations/adaptive-timeouts.md`), so before each suite aidev writes
`AIDEV_TIMEOUTS_FILE`:

```json
{"version": 1, "scale": 1.4, "actions": {"plugin_test:witness_tests/colony_basic_test": {"timeout_ms": 1260000}}}
```

The script's `aidev_timeout_ms <action> <default_ms>` gives the action's `timeout_ms`
if it has one, else `default_ms × scale`, never less than `default_ms`; without the
file, or with one it cannot read, `default_ms`, so CI and runs by hand behave as
before. An action is `<binary>:<unit>`, the unit as passed to `--run_test`
(`chain_test:basic_tests`, `plugin_test:!witness_tests`). Each unit that completes
without a crash, passed (exit 0) or failed only its checks (201 with no `<error>`
entry in its JUnit log), appends
`{"action": …, "duration_ms": …, "default_ms": …}` to `AIDEV_TIMEOUTS_OBSERVATIONS`,
from which aidev models the next run's timeouts. A unit killed at its timeout or by
a signal, one with an exception, a fatal error or a crash Boost.Test caught (201
with an `<error>` entry), or one whose setup failed (200), appends nothing, because
its duration says nothing of how long the unit takes. A unit killed at its timeout is a failed testcase, named after the unit, in
the binary's JUnit results.
`aidev project preflight` reports `adaptive test timeouts: enabled` in its slots row.

Not covered yet: the Python functional tests other than the cli_wallet pattern
tests (test-tools; several need the 5M block-log fixtures), fork/colony/mirrornet jobs, replay, the integration scripts
that need CI's fixtures, and `static`. They stay in GitLab CI.

## The compiler cache

Nothing runs without compiling hived, which is 30-60 minutes cold. The checks share
their site's sccache cache, or CI's sccache Redis (`SCCACHE_REDIS` in `.gitlab-ci.yaml`):

- where a site WebDAV cache serves the host (Jefferson, Poland; aidev#17961), AIDEV
  hands the slot `AIDEV_SCCACHE_WEBDAV_ENDPOINT` (e.g. `http://steem-9.syncad.com:8090/`)
  and the build uses sccache's WebDAV backend against it (`SCCACHE_WEBDAV_ENDPOINT`,
  key prefix `hive`), once its `/healthz` answers and its `PROPFIND` serves what
  sccache before 0.10 (images on `ci-base-image` before `pypa_2_28-pg18-6`, which
  ships 0.19.0) needs to read: a 404 for a missing key, and a stored key
  as a non-collection with its `getcontentlength`. A cache whose `PROPFIND` reports
  every path as a collection (as aidev#17961's nginx stub does) would make every
  compile a miss, so it is not used and the build log says why;
- the suite container has no network of its own, so the profile declares a
  one-service stack, `sccache-relay.compose.yml`, that relays `sccache:6379` to the
  site's sccache Redis AIDEV hands the stack as `AIDEV_SCCACHE_REDIS_HOSTPORT`
  (aidev#17950), else to CI's Redis (`192.168.50.109:6379`). Handed a WebDAV cache,
  it also relays `sccache:8090` to it, for a suite not handed the endpoint itself
  (the cache is then reached at its root);
- `run-checks.sh` builds from `/home/hived/source` into `/home/hived/build`, with
  the cmake arguments of CI's `testnet_node_build` (the `Dockerfile`'s build stage,
  precompiled headers off), in CI's own build image. Both set `SCCACHE_BASEDIRS`
  to their source and build roots (sccache 0.14+), so the cache keys do not depend
  on where the tree is: a check hits what CI compiled, and CI hits what a check
  compiled, also when `run-checks.sh` cannot use `/home/hived` and builds in
  `./build` (all 825 compiles of the `build` step hit there after a build under
  `/home/hived`; without `SCCACHE_BASEDIRS`, none of `hive_protocol`'s and
  `hive_chain`'s 692 hit from another path). A hit can return an
  object compiled at another path, so a program the build runs must not have its
  output paths compiled in (the assertion-id generators take theirs as
  arguments). `/home/hived/source` is a container-local mirror
  of the checkout: links to its entries, plus a `.git` holding HEAD as a detached
  hash and links that make the submodules' relative `gitdir:` paths resolve,
  because fc's revision CMake reads those files itself and cannot follow a
  worktree's (or an absolute) git directory;
- when no cache answers, sccache falls back to a local cache and the build is
  cold. `test-results/<suite>/sccache.tsv` records, per building step, which cache
  answered, in this order of preference: `webdav` (the endpoint, reached directly),
  `webdav-relay` (`http://sccache:8090/`, with its upstream when the suite is handed
  the endpoint, else `-`), a preset `SCCACHE_REDIS`, `relay` (with its upstream when
  the suite is handed `AIDEV_SCCACHE_REDIS_HOSTPORT`, else `-`), `HIVE_SCCACHE_REDIS`,
  or `local` (cold). `test-results/<suite>/build.log` ends with
  `sccache --show-stats`.

To run by hand (from a clone with submodules; a worktree also needs its git
directory mounted at the same path and the checkout mounted at its own path):

```bash
docker network create hive-checks
docker run -d --rm --name hive-sccache --network hive-checks --network-alias sccache \
    alpine/socat:1.8.0.3 TCP-LISTEN:6379,fork,reuseaddr TCP:192.168.50.109:6379
docker run --rm --network hive-checks --user "$(id -u):$(id -g)" -v "$PWD:/work" -w /work \
    "$(grep -o 'registry[^"]*aidev-tests@sha256:[0-9a-f]*' .aidev/project.yaml)" \
    .aidev/run-checks.sh quick build chain-smoke,plugin-api
```

## The test runtime image (`runtime/`)

CI's build image, `ci-base-image`, with its entrypoint cleared, the main group
of `tests/python/hive-local-tools/poetry.lock` installed in `/opt/test-tools-venv`
and the API generator's environment in `/opt/api-generation-venv` (above).
`project.yaml`'s `environment.base` follows the `ci-base-image` tag CI uses
(`CI_BASE_IMAGE_TAG` in `scripts/ci-helpers/ci_image_tag_vars.yml`; keep the two
equal): before each run AIDEV resolves that tag to its digest and builds the
Dockerfile on it (context the checkout, of which `runtime/Dockerfile.dockerignore`
admits only the files the Dockerfile copies), rebuilding when the tag moves or one
of `environment.inputs` changes (the Dockerfile and its `.dockerignore`, the
`pyproject.toml` and `poetry.lock` of hive-local-tools and of the API generator,
the generated package's `pyproject.toml`), so none of them needs a re-pin commit.
The Dockerfile reads its context through a bind mount, so it also builds on
`tests/python/hive-local-tools`, the context approved before, which AIDEV keeps
until a maintainer approves the change of `environment.build`. Such an image (or
an older seed) has no generator environment and skips `hiveio-api` as
`api_generation_unavailable`. `environment.image` is only the seed pin AIDEV reads
before a slot resolves (and the image the snippet above and `integration.sh`
name); it does not have to move. `build.sh` builds and pushes a seed when one is
needed:

```bash
.aidev/runtime/build.sh --push   # registry digest if aidev-<input hash> exists, else build + push
# put the printed repo@sha256:<digest> into project.yaml environment.image
```
