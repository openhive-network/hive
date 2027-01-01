# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

**Hive** is a Graphene-based social blockchain forked from Steem. This repository contains the core blockchain node implementation (`hived`), CLI wallet, beekeeper (wallet daemon), and associated libraries.

**Primary Development**: GitLab at https://gitlab.syncad.com/hive/hive (project ID: 198)
**Language**: C++ (C++17 standard) with Python test infrastructure
**Build System**: CMake + Ninja

## AIDEV

Changes reach `develop` by either of two paths:

- **Regular development**: branch from `develop` and open a merge request as usual; CI runs on it.
- **AIDEV**: AIDEV workflows (`.aidev/`) implement issues on `ai/*` and `session/*` branches and integrate them into `aidev/integration`; maintainers merge that into `develop` through a merge request (see `.aidev/README.md`).

When you are running as an AIDEV workflow:

- Don't open merge requests, monitor CI pipelines, switch branches, rebase or force-push; AIDEV integrates the result.
- Don't pick up other issues. If you find an unrelated defect, describe it in your result instead of fixing it here.
- Build and run the relevant unit tests yourself before finishing (see below); the gates repeat them.
- While writing or fixing a test, run just that test with a selector (`aidev test run --slot quick --with-stack -- chain_test:<suite>/<case>`, `plugin_test:<suite>/<case>` or `tests/python/<path>::<test>`; `.aidev/README.md`, "Targeted runs"): it builds only what the test needs and runs nothing else. Run the affected steps once at the end (`aidev test affected`); a targeted run is not a slot result and no gate reuses it.

On either path, a change that alters a state object (anything stored in `shared_memory.bin`) invalidates existing node state: say so in the commit message ("Invalidates chain state") so maintainers can label and tag it.

Regular (non-AIDEV) merge requests follow `doc/git-guidelines.md`. On the AIDEV path, history and commit messages are produced by AIDEV itself.

In text that goes to GitLab (issues, merge requests, notes, commit messages), a bare `#123` links issue 123 and `!123` links merge request 123. Use them only for real references; write block numbers as `b#123`.

## Releasing

Before creating a release tag `X.Y.Z` (see `doc/git-guidelines.md`, "Releasing"):

1. Bump the mainnet `HIVE_BLOCKCHAIN_VERSION` in `libraries/protocol/include/hive/protocol/config.hpp` (the define under `/// Hive mainnet`, not testnet or mirrornet) to `X.Y.Z`, in its own commit.
2. On that commit run `scripts/ci-helpers/check_tag_version.sh X.Y.Z`; it must pass.
3. Tag that commit.

The tag pipeline's first job, `check_tag_version`, repeats the check and fails a mismatching final `X.Y.Z` tag before anything is built or published; `X.Y.Z-suffix` tags only report a mismatch.

## Build Commands

### Building from Source (Ubuntu 24.04 LTS)

**Prerequisites:**
```bash
sudo ./scripts/setup_ubuntu.sh --dev
```

**Configure and build:**
```bash
mkdir build && cd build
cmake -DCMAKE_BUILD_TYPE=Release -GNinja ../
ninja

# Build specific targets
ninja hived cli_wallet
```

**Build options:**
- `CMAKE_BUILD_TYPE`: Release (production), RelWithDebInfo (debugging symbols), Debug (full debug)
- `BUILD_HIVE_TESTNET=ON`: Required for building unit tests and testnet nodes
- `HIVE_CONVERTER_BUILD=ON`: MirrorNet configuration (imports mainnet data for testing)
- `HIVE_BUILD_SHARED_LIBS=ON`: shared-library variant, off by default (see `doc/building.md`); the static default must stay unchanged by changes to it

**Memory requirements**: 16GB+ RAM for building

### Docker Build

```bash
# Build docker image
mkdir workdir && cd workdir
../hive/scripts/ci-helpers/build_instance.sh <tag> ../hive <registry>

# Options:
#   --network-type=mainnet|testnet|mirrornet
#   --export-binaries=PATH (extract binaries from image)

# Run image
../hive/scripts/run_hived_img.sh <image:tag> --name=hived-instance --data-dir=<path>
```

## Testing

### C++ Unit Tests

**Build and run:**
```bash
# Configure with testnet build
cmake -DCMAKE_BUILD_TYPE=Debug -DBUILD_HIVE_TESTNET=ON -GNinja ../

# Build unit test target
ninja chain_test

# Run tests
./tests/chain_test
```

**Test categories** (in `tests/unit/tests/`):
- `basic_tests` - Basic functionality
- `block_tests` - Block chain tests
- `operation_tests` - Operation validation
- `operation_time_tests` - Time-based operations (vesting withdrawals, etc.)
- `serialization_tests` - Serialization/deserialization

**Code coverage:**
```bash
cmake -DBUILD_HIVE_TESTNET=ON -DENABLE_COVERAGE_TESTING=true -DCMAKE_BUILD_TYPE=Debug ../
ninja && lcov --capture --initial --directory . --output-file base.info --no-external
./tests/chain_test
lcov --capture --directory . --output-file test.info --no-external
lcov --add-tracefile base.info --add-tracefile test.info --output-file total.info
genhtml total.info --output-directory lcov
```

### Python Functional Tests

**Environment setup:**
```bash
# Set paths to binaries
export HIVE_BIN_ROOT_PATH=/path/to/build
export HIVED_PATH="${HIVE_BIN_ROOT_PATH}/programs/hived/hived"
export CLI_WALLET_PATH="${HIVE_BIN_ROOT_PATH}/programs/cli_wallet/cli_wallet"

# Install test-tools dependencies
cd tests/python/hive-local-tools
poetry install
```

**Running tests:**
```bash
# Run all functional tests
pytest -n auto tests/python/functional/

# Run specific test
pytest tests/python/functional/operation_tests/transfer_tests/test_transfer.py::test_name

# Run with markers
pytest -m testnet tests/python/functional/
pytest -m mainnet_5m tests/python/functional/

# Common flags:
#   -n auto          : Parallel execution (pytest-xdist)
#   --durations=0    : Show test durations
#   -v               : Verbose output
#   -k <pattern>     : Filter tests by name pattern
```

**Test markers** (in `tests/python/pytest.ini`):
- `testnet` - Runs on testnet node
- `mirrornet` - Runs on mirrornet
- `mainnet_5m` - Runs against 5M block mainnet replay
- `replayed_node` - Requires pre-replayed node
- `enable_plugins` - Specifies required plugins

**Running via script:**
```bash
./scripts/run_pytest_tests.sh <test_subdir> <binaries_root_dir> [pytest_args...]

# Example:
./scripts/run_pytest_tests.sh tests/python/functional build/
```

**Environment variables:**
- `TEST_TOOLS_NODE_DEFAULT_WAIT_FOR_LIVE_TIMEOUT`: Node startup timeout (default: 30s)
- `PYTEST_NUMBER_OF_PROCESSES`: Parallel workers (default: 8)

## Dependency Management (Poetry)

The lockfile pins exact versions of all dependencies (direct and transitive). This prevents dependency mismatches between environments - if the lockfile is wrong or missing, builds may fail or behave differently. These rules keep it synchronized with pyproject.toml.

- **Dependency versions are specified in `pyproject.toml` and locked in `poetry.lock`**
- **Always use `poetry lock`** (without additional flags like `--regenerate`)
- **Always run `poetry lock` after changing `pyproject.toml`**
- **The `poetry.lock` file must be in the repository** - never add it to `.gitignore`
- **Never delete `poetry.lock`** - it ensures reproducible builds
- **Never edit `poetry.lock` manually** - always use poetry commands
- **Don't upgrade dependencies on your own** - only upgrade when explicitly requested

## Architecture

### Core Components

**Programs** (in `programs/`):
- `hived/` - Main blockchain node daemon
- `cli_wallet/` - Command-line wallet for transaction signing
- `beekeeper/` - Standalone wallet daemon with HTTP/WebSocket API
- `blockchain_converter/` - Convert block_log between formats

**Libraries** (in `libraries/`):
- `chain/` - Blockchain state machine, consensus logic, evaluators
- `protocol/` - Operation definitions, serialization, base types
- `plugins/` - Modular plugin system (see Plugin System below)
- `fc/` - Fast-compiling C++ library (serialization, crypto, networking)
- `chainbase/` - Memory-mapped database (shared_memory.bin storage)
- `appbase/` - Application framework for plugin-based architecture
- `wallet/` - Wallet logic shared by cli_wallet and beekeeper

### Plugin System

Hive uses an appbase plugin architecture. Plugins are in `libraries/plugins/`:

**Core plugins:**
- `chain` - Blockchain state (required)
- `p2p` - Peer-to-peer networking
- `witness` - Block production for witnesses
- `webserver` - HTTP/WebSocket server for APIs

**API plugins** (in `plugins/apis/`):
- `condenser_api` - Legacy API (Steem-compatible)
- `database_api` - Read blockchain state
- `account_history_api` - Account transaction history (requires account_history_rocksdb)
- `block_api` - Block retrieval
- `wallet_bridge_api` - Wallet operations without managing keys
- `network_broadcast_api` - Transaction broadcasting
- `rc_api` - Resource Credits API
- `market_history_api` - DEX market data

**Data plugins:**
- `account_history_rocksdb` - Indexes account history in RocksDB
- `account_by_key` - Public key -> account lookup
- `market_history` - Market/trading history
- `transaction_status` - Transaction status tracking

**Network types:**
- **Mainnet**: Production blockchain (default build)
- **Testnet**: Isolated test network (`BUILD_HIVE_TESTNET=ON`)
- **Mirrornet**: Mainnet clone for testing (`HIVE_CONVERTER_BUILD=ON`)

### Test Infrastructure (test-tools)

Python test infrastructure is in `tests/python/hive-local-tools/test-tools/`. This is a separate library for orchestrating hived nodes, managing testnets, and executing blockchain operations.

**Key abstractions:**
- `tt.InitNode` - Bootstrap node for network initialization
- `tt.WitnessNode` - Block-producing witness node
- `tt.ApiNode` - API-only node (no block production)
- `tt.Network` - Container for multiple interconnected nodes
- `tt.Wallet` - Beekeeper-based wallet for signing transactions
- `tt.Account` - Deterministic key generation from account names
- `tt.Snapshot` - Save/restore node state (avoids replay)

**Scope-based cleanup**: Test resources (nodes/wallets) are automatically cleaned up when tests exit via pytest fixtures.

## Configuration

### Node Configuration

**Generate default config:**
```bash
hived --dump-config  # Creates ~/.hived/config.ini
```

**Exchange config example:** `contrib/example-exchange-config.ini` (shipped in the image as `/home/hived/datadir/example-exchange-config.ini`)

**Critical settings:**
- `plugin` - Plugins to load (e.g., `p2p witness webserver condenser_api`)
- `webserver-http-endpoint` - HTTP API endpoint (e.g., `0.0.0.0:8091`)
- `webserver-ws-endpoint` - WebSocket endpoint
- `shared-file-size` - Shared memory size (~8GB for mainnet, 128MB for testnet)
- `p2p-endpoint` - P2P listening address
- `p2p-seed-node` - Seed nodes for network discovery (see `doc/seednodes.txt`)

**Witness config** (for block production):
- `witness` - Witness account name
- `private-key` - Block signing key (WIF format)

### CLI Wallet Configuration

**Connection:**
```bash
cli_wallet --server-rpc-endpoint=ws://127.0.0.1:8091
```

**Daemon mode** (RPC server):
```bash
cli_wallet --daemon --rpc-http-endpoint=127.0.0.1:8092 --rpc-http-allowip=127.0.0.1
```

**Required node plugins:** `account_by_key_api`, `condenser_api`, `database_api`, `account_history_api`, `wallet_bridge_api`

## Development Patterns

### Consensus-Critical Changes (Hardfork Requirements)

**CRITICAL**: Any change that affects transaction validity requires a hardfork. Without it, nodes running old code will behave differently from nodes with new code, causing network splits when affected transactions appear in blocks.

**Changes requiring hardfork:**
- Making previously illegal transactions legal
- Making previously legal transactions illegal
- Adding new operations or extensions to existing operations
- Changing validation/evaluation logic that affects which transactions pass

**How to introduce such changes correctly:**

**1. Allowing something previously forbidden:**
- If the blocking assertion was in `validate()`, move it to the evaluator
- Guard with: `if( !_db.has_hardfork( HIVE_HARDFORK_1_29_NEW_FEATURE ) )`
- The restriction stays active until the hardfork activates
- New operations/extensions must be blocked until hardfork activation

**2. Forbidding something previously allowed:**
- Add assertion in evaluator with: `if( _db.is_in_control() || _db.has_hardfork( HIVE_HARDFORK_1_29_NEW_LIMITATION ) )`
- `is_in_control()` - rejects new transactions (not yet in a block) that violate the new rule
- `has_hardfork()` - rejects such transactions even in blocks, but only after hardfork activation
- After hardfork activates, `is_in_control()` part can be removed
- The hardfork condition can only be removed after experiment: remove it and replay up to the hardfork activation block - if replay succeeds, the restriction can be safely applied retroactively

**Safe changes (no hardfork needed):**
- Moving an assertion from `validate()` to evaluator **if it doesn't change which transactions are legal** - only changes where the error is caught
- Code refactoring that preserves identical validation behavior
- Non-consensus code (APIs, plugins that don't affect block production)

**Example - Safe change:**
```cpp
// Moving SMT check from validate() to evaluator is safe IF:
// - validate() had: FC_ASSERT( amount.symbol == HIVE_SYMBOL )
// - evaluator would hit: FC_ASSERT in get_balance() for non-HIVE/HBD symbols
// Same transactions fail, just at different point - no hardfork needed
```

**Example - Unsafe change (requires hardfork):**
```cpp
// Adding new restriction in limit_order that rejects SMT symbols
// Previously: order with HIVE/SMT pair was "legal" (created but never matched)
// After: same transaction is rejected
// This changes transaction validity - REQUIRES HARDFORK
```

### Adding New Operations

Operations are defined in `libraries/protocol/include/hive/protocol/operations.hpp`. See `doc/devs/create-operation.md` for detailed guide.

**Key files:**
- Operation definition: `libraries/protocol/include/hive/protocol/`
- Evaluator (validation logic): `libraries/chain/include/hive/chain/evaluator.hpp`
- Tests: `tests/unit/tests/operation_tests.cpp`

### Adding New Plugins

Use the plugin generator:
```bash
python3 programs/util/newplugin.py <plugin_name>
```

Creates skeleton in `example_plugins/<plugin_name>/` with CMake setup, plugin class, and API stubs.

### Python Test Development

**Test structure:**
```python
import test_tools as tt

def test_example():
    node = tt.InitNode()
    node.run()
    wallet = tt.Wallet(attach_to=node)

    # Create account
    wallet.api.create_account('initminer', 'alice', '{}')

    # Wait for blocks
    node.wait_number_of_blocks(3)

    # Query state
    account = node.api.database.find_accounts(['alice'])
    assert account
```

**Important patterns:**
- Use `@run_for("testnet")` decorator to specify node type
- Use `node.wait_for_block_with_number(N)` instead of `time.sleep()` for synchronization
- Create snapshots for expensive setup: `snapshot = node.dump_snapshot()`
- Batch operations: `with wallet.in_single_transaction(): ...`

## CI/CD Pipeline

**CI images and templates** come from `hive/common-ci-configuration` (ccc), included at `ref: develop`. Don't pin ccc, its docker-builder/docker-dind tags or CI/test tool versions here; ccc defines them once. Key refs:
- `COMMON_CI_REF` in `scripts/ci-helpers/prepare_data_image_job.yml` - `develop`, the same ref as the includes
- `CI_BASE_IMAGE_TAG` in `scripts/ci-helpers/ci_image_tag_vars.yml` - Python/build environment image
- ruff for `pre_commit_checks` comes from ccc's `python-test-tools` image (`PYTHON_TEST_TOOLS_IMAGE`)

**GitLab CI stages** (`.gitlab-ci.yaml`):
1. `static_code_analysis` - Code quality checks
2. `build` - Build hived docker images (mainnet, testnet, mirrornet)
3. `test` - Run C++ unit tests and Python functional tests
4. `cleanup` - Clean up old cache
5. `publish` - Publish docker images
6. `deploy` - Deploy to infrastructure

**Key jobs:**
- `prepare_hived_image` - Build mainnet docker image
- `testnet_node_build` - Build testnet binaries
- `prepare_hived_data` - Replay to 5M blocks for testing

**CI variables:**
- `PYTEST_NUMBER_OF_PROCESSES=8` - Parallel test workers
- `BLOCK_LOG_SOURCE_DIR_5M=/blockchain/block_log_5m` - Pre-generated 5M block_log
- `DATA_CACHE_HIVE_PREFIX=/nfs/ci-cache/hive/replay_data_hive` - Replay cache location

### CI Skip Optimization

The CI automatically optimizes pipeline execution based on what files changed. This saves significant CI time (~60+ minutes for full pipeline).

**Automatic optimization** (defined in `scripts/ci-helpers/skip_rules.yml`):

| Changed Files | Build Jobs | Test Jobs | Notes |
|--------------|------------|-----------|-------|
| `doc/**`, `*.md` only | Skipped | Skipped | Docs-only changes |
| `tests/python/**`, `tests/integration/**` only | Skipped | Run | Uses cached binaries via `quick_test_setup` |
| `tests/unit/**` (any) | Run | Run | C++ sources compiled into `chain_test` - treated as source change |
| `libraries/**`, `programs/**` | Run | Run | Source code changes |
| `scripts/**`, `.gitlab-ci.yaml` | Run | Run | CI/scripts changes |

**How test-only optimization works:**
1. `detect_changes` job analyzes what files changed
2. If only non-compiled test files changed (e.g., `tests/python/**`, `tests/integration/**`) and no source code:
   - Queries registry API to verify cached binaries exist
   - If cache exists: sets `TESTS_ONLY=true`, skips builds
   - If no cache: runs full build (self-healing fallback)
3. `quick_test_setup` fetches cached binaries when `TESTS_ONLY=true`
4. Test jobs run using the cached binaries

Note: changes under `tests/unit/**` are deliberately classified as source changes because those `.cpp` files are compiled into the `chain_test` binary - skipping the build would run tests against a stale binary.

**Override variables:**
- `FORCE_FULL_PIPELINE=true` - Run all jobs regardless of changes
- `QUICK_TEST=true` - Skip builds, use cached binaries (manual mode)

**Protected branches**: Full pipeline always runs on `develop`, `master`, and tags.

**Files triggering C++ builds:**
- `libraries/**/*`, `programs/**/*` - Source code
- `CMakeLists.txt`, `cmake/**/*` - Build configuration
- `Dockerfile`, `docker/**/*` - Docker configuration
- `scripts/ci-helpers/*.sh` - Build scripts

## Code Style

**All languages:**
- Use plain ASCII in comments, string literals and log messages. Avoid typographic characters such as em/en dashes (U+2014, U+2013), arrows (U+2192), curly quotes (U+201C/U+201D, U+2018/U+2019) and ellipsis (U+2026): they often turn into mojibake (garbage like `a-circumflex + euro sign` in place of an em dash) when code is moved between environments. Use `-`, `->`, `"`, `'` and `...` instead.

**C++:**
- C++17 standard required
- Follow existing code conventions
- Use Boost.Test for unit tests
- No specific formatter enforced (match existing style)

**Python:**
- Format with `ruff format` (line-length: 120) - **REQUIRED before committing**
- Lint with `ruff` (see `tests/python/hive-local-tools/test-tools/pyproject.toml`)
- Type hints with `mypy` in strict mode
- All files require: `from __future__ import annotations`

**Before committing Python** (ruff is not a hive-local-tools dependency; use the version in ccc's `python-test-tools:develop` image, which CI runs):
```bash
cd tests/python/hive-local-tools
ruff format .
```

## System Requirements

**Runtime (consensus node):**
- Disk: ~600GB for full block_log
- Memory: ~8GB for shared_memory.bin (state data)
- OS: Ubuntu 24.04 LTS (minimum supported)

**Build:**
- RAM: 16GB minimum
- CPU: Multi-core recommended (Ninja uses all cores by default)
- Disk: ~10GB for build artifacts

## Important Notes

### Submodules

This repo contains several submodules that require coordination:

| Submodule | Path | Repo |
|-----------|------|------|
| tests_api | `tests/python/hive-local-tools/tests_api` | tests-api |
| fc | `libraries/fc` | fc |
| appbase | `libraries/appbase` | appbase |
| compression_dictionaries | `libraries/chain/compression_dictionaries` | compression_dictionaries |

Every common-ci-configuration include (`scripts/ci-helpers/common_includes.yml`, `scripts/ci-helpers/prepare_data_image_job.yml`) and `COMMON_CI_REF` use `develop`; keep them equal. When ci-base-image moves, keep `CI_BASE_IMAGE_TAG` and `.aidev/project.yaml`'s `environment.base` tag equal.

### Test-Tools Dependency

`tests/python/hive-local-tools` (test-tools) is a separate repository. A change that needs a test-tools change cannot be completed here: say what test-tools needs in your result.

### Block Log Paths

- Mainnet 5M: `/blockchain/block_log_5m/` (on CI builders)
- Mirrornet 5M: `/blockchain/block_log_5m_mirrornet/`
- NFS cache: `/nfs/ci-cache/` (shared across CI runners)

**Note**: Symlink block_log files, don't copy (saves time/space).

### API Compatibility

- **condenser_api**: Legacy Steem-compatible API (avoid for new code)
- **database_api**: Modern structured API (preferred)
- Breaking API changes require community discussion and HF planning

### Debugging

**Python test failures:**
- Check node logs: Test framework keeps logs in temp directories
- Use `tt.logger.info()` for debug output
- Run single test with `-v` for verbose output
- Check node process didn't crash: `node.is_running()`

**C++ unit test failures:**
- Run with `--log_level=all` for verbose Boost.Test output
- Use `FC_LOG` macros in code for debugging
- Check shared_memory.bin corruption (delete and retry)

**Network issues:**
- Verify p2p connections: `node.api.network_node.get_connected_peers()`
- Check firewall/network config for p2p ports
- Ensure seed nodes are reachable
