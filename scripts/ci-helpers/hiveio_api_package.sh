#!/bin/bash
#
# hiveio_api_package.sh - Build, test, and deploy the hiveio-api Python package
#
# This script handles the full package lifecycle:
#   1. Determines package version from git state (no generation needed)
#   2. Checks if the package version already exists in GitLab PyPI registry
#   3. If exists: downloads the wheel and, given --operations-description, generates the package, fails when the
#      wheel differs from it and runs generator tests (no build)
#   4. If not: generates package, runs generator tests, builds wheel, runs package tests, and deploys to registry
#
# A pipeline of a protected tag that can generate the package (--operations-description) always takes path 4: the
# wheel of a release is built from its tag, because any pipeline, of any branch, may have put that version in the
# registry before.
#
# The build_wheel.env artifact is always created with the resolved version.
# When the version exists in the registry, the build is skipped (except on a protected tag, above).
# In CI (CI set) a version marked dirty - tracked files modified in the work tree - fails the job.
#
# Usage:
#   ./hiveio_api_package.sh [options]
#
# Options:
#   --hive-project-root=PATH      Root directory of the Hive project (default: pwd)
#   --api-generation-dir=PATH     API generation directory (default: HIVE_PROJECT_ROOT/libraries/plugins/apis/api_generation)
#   --package-registry-project-id=ID  Project ID for package registry (default: CI_PROJECT_ID)
#   --skip-registry-check         Skip checking if package exists in registry (always build)
#   --skip-deploy                 Skip deployment to GitLab PyPI registry
#   --skip-tests                  Skip verifying the built wheel (generator tests always run)
#   --operations-description=PATH Description of operations from the build of hived (operations_description.json),
#                                 required when the package is generated; without it a package from the registry
#                                 is neither verified nor tested by the generator tests
#   --apis=<list>                 Space-separated list of APIs to generate (default: all)
#   --env-var-name=<name>         Environment variable name in build_wheel.env (default: WHEEL_BUILD_VERSION)
#   --test-tools-constraints=PATH pip constraints of common-ci-configuration's python-test-tools, giving the pytest
#                                 version of the generator tests (default: PYTHON_TEST_TOOLS_CONSTRAINTS), required by them
#   --help                        Show this help message
#
# Environment variables (GitLab CI):
#   CI_API_V4_URL               GitLab API URL (required for registry operations)
#   CI_JOB_TOKEN                GitLab CI job token (required for registry operations)
#   CI_COMMIT_TAG,              a protected tag (both set, the latter to "true") is always built, see above
#   CI_COMMIT_REF_PROTECTED
#
# Output:
#   - Generated package:  ${API_GENERATION_DIR}/python_api_package/
#   - Wheel:              ${API_GENERATION_DIR}/python_api_package/dist/*.whl
#   - Env file:           ${HIVE_PROJECT_ROOT}/build_wheel.env
#   - Test report:        ${API_GENERATION_DIR}/api_generation/results.xml (JUnit, of the generator tests)
#

set -euo pipefail

# ==============================================================================
# Configuration
# ==============================================================================

# Colors for output (use defaults if not set by CI)
TXT_GREEN="${TXT_GREEN:-\e[1;32m}"
TXT_BLUE="${TXT_BLUE:-\e[1;34m}"
TXT_YELLOW="${TXT_YELLOW:-\e[1;33m}"
TXT_RED="${TXT_RED:-\e[1;31m}"
TXT_CLEAR="${TXT_CLEAR:-\e[0m}"

# Project paths (set via arguments, with defaults)
HIVE_PROJECT_ROOT=""
API_GENERATION_DIR=""

# Derived paths (set after argument parsing)
GENERATOR_PYPROJECT_DIR=""
GENERATED_PACKAGE_DIR=""
WHEEL_OUTPUT_DIR=""

# Package configuration
PACKAGE_NAME="hiveio-api"
PACKAGE_REGISTRY_PROJECT_ID=""
# the group registry of hive packages (hiveio-api-client-runtime, hiveio-beekeepy, hiveio-test-tools, ...) - readable anonymously
PUBLISHED_PACKAGES_INDEX_URL="https://gitlab.syncad.com/api/v4/groups/136/-/packages/pypi/simple"

# Script options
OPT_SKIP_DEPLOY=""
OPT_SKIP_TESTS=""
OPT_SKIP_REGISTRY_CHECK=""
OPT_APIS=""
OPT_OPERATIONS_DESCRIPTION=""
OPT_ENV_VAR_NAME="WHEEL_BUILD_VERSION"
OPT_TEST_TOOLS_CONSTRAINTS=""

# ==============================================================================
# Logging
# ==============================================================================

log_info()    { echo -e "${TXT_BLUE}$*${TXT_CLEAR}"; }
log_success() { echo -e "${TXT_GREEN}$*${TXT_CLEAR}"; }
log_warning() { echo -e "${TXT_YELLOW}$*${TXT_CLEAR}"; }
log_error()   { echo -e "${TXT_RED}$*${TXT_CLEAR}"; }

# ==============================================================================
# Helpers
# ==============================================================================

# Prints usage information extracted from script header comments.
show_help() {
    head -59 "$0" | grep -E '^#' | sed 's/^# \?//'
    exit 0
}

# Parses command line arguments and sets configuration variables.
parse_args() {
    while [[ $# -gt 0 ]]; do
        case $1 in
            --hive-project-root=*)
                HIVE_PROJECT_ROOT="${1#*=}"; shift ;;
            --api-generation-dir=*)
                API_GENERATION_DIR="${1#*=}"; shift ;;
            --package-registry-project-id=*)
                PACKAGE_REGISTRY_PROJECT_ID="${1#*=}"; shift ;;
            --skip-deploy)
                OPT_SKIP_DEPLOY="true"; shift ;;
            --skip-tests)
                OPT_SKIP_TESTS="true"; shift ;;
            --skip-registry-check)
                OPT_SKIP_REGISTRY_CHECK="true"; shift ;;
            --apis=*)
                OPT_APIS="${1#*=}"; shift ;;
            --operations-description=*)
                OPT_OPERATIONS_DESCRIPTION="${1#*=}"; shift ;;
            --env-var-name=*)
                OPT_ENV_VAR_NAME="${1#*=}"; shift ;;
            --test-tools-constraints=*)
                OPT_TEST_TOOLS_CONSTRAINTS="${1#*=}"; shift ;;
            --help|-h)
                show_help ;;
            *)
                log_error "Unknown option: $1"; show_help ;;
        esac
    done

    # Set defaults for paths if not provided
    HIVE_PROJECT_ROOT="${HIVE_PROJECT_ROOT:-$(pwd)}"
    API_GENERATION_DIR="${API_GENERATION_DIR:-${HIVE_PROJECT_ROOT}/libraries/plugins/apis/api_generation}"
    PACKAGE_REGISTRY_PROJECT_ID="${PACKAGE_REGISTRY_PROJECT_ID:-${CI_PROJECT_ID:-}}"
    OPT_TEST_TOOLS_CONSTRAINTS="${OPT_TEST_TOOLS_CONSTRAINTS:-${PYTHON_TEST_TOOLS_CONSTRAINTS:-}}"

    # Set derived paths
    GENERATOR_PYPROJECT_DIR="${API_GENERATION_DIR}/api_generation"
    GENERATED_PACKAGE_DIR="${API_GENERATION_DIR}/python_api_package"
    WHEEL_OUTPUT_DIR="${GENERATED_PACKAGE_DIR}/dist"
}

# Returns 0 if all required CI variables for registry access are set.
has_registry_access() {
    [[ -n "${CI_API_V4_URL:-}" ]] && \
    [[ -n "${CI_JOB_TOKEN:-}" ]] && \
    [[ -n "${PACKAGE_REGISTRY_PROJECT_ID:-}" ]]
}

# Returns 0 in a pipeline of a protected tag that can generate the package. Its wheel is the release: it must come
# from this commit and this job, while a wheel of the same version in the registry may come from any pipeline.
builds_release_from_its_tag() {
    [[ -n "${CI_COMMIT_TAG:-}" ]] && \
    [[ "${CI_COMMIT_REF_PROTECTED:-}" == "true" ]] && \
    [[ -n "${OPT_OPERATIONS_DESCRIPTION}" ]]
}

# Returns the GitLab API base URL for package operations.
get_registry_api_url() {
    echo "${CI_API_V4_URL}/projects/${PACKAGE_REGISTRY_PROJECT_ID}/packages"
}

# Returns the PyPI simple index URL for pip operations.
get_pypi_index_url() {
    echo "${CI_API_V4_URL}/projects/${PACKAGE_REGISTRY_PROJECT_ID}/packages/pypi/simple"
}

# Extracts hostname from CI_API_V4_URL for --trusted-host flag.
get_registry_host() {
    echo "${CI_API_V4_URL}" | sed 's|https\?://||' | cut -d'/' -f1
}

# Verifies that a wheel file exists in WHEEL_OUTPUT_DIR.
# Arguments: $1 - action description for log message (e.g., "built", "downloaded")
verify_wheel_exists() {
    local action_description="$1"

    if ls "${WHEEL_OUTPUT_DIR}"/*.whl 1>/dev/null 2>&1; then
        log_success "Wheel ${action_description}:"
        ls -la "${WHEEL_OUTPUT_DIR}"/*.whl
        return 0
    else
        log_error "No wheel found in ${WHEEL_OUTPUT_DIR}"
        return 1
    fi
}

# ==============================================================================
# Package Generation
# ==============================================================================

# Generates the hiveio_api package from API definitions using the generator script.
# Infrastructure (pyproject.toml, poetry.lock, .gitignore) is committed in the repo.
# API subpackages, __init__.py, and README.md are generated and gitignored.
generate_package() {
    log_info "Generating hiveio_api API subpackages..."
    cd "${API_GENERATION_DIR}"
    poetry -C "${GENERATOR_PYPROJECT_DIR}" install

    if [[ -n "${OPT_APIS}" ]]; then
        for api in ${OPT_APIS}; do
            if [[ ! "${api}" =~ ^[a-z_][a-z0-9_]*$ ]]; then
                log_error "Invalid API name: '${api}' (must match [a-z_][a-z0-9_]*)"
                exit 1
            fi
        done
        # shellcheck disable=SC2086
        "${API_GENERATION_DIR}/generate_api_packages.sh" "--operations-description=${OPT_OPERATIONS_DESCRIPTION}" ${OPT_APIS}
    else
        "${API_GENERATION_DIR}/generate_api_packages.sh" "--operations-description=${OPT_OPERATIONS_DESCRIPTION}"
    fi

    log_success "Package generated successfully"
}

# Runs tests of the generator and of the generated package (api_generation/tests).
# Not affected by --skip-tests: they need only the generator environment.
run_generator_tests() {
    log_info "Running generator tests..."
    cd "${GENERATOR_PYPROJECT_DIR}"
    if [[ ! -f "${OPT_TEST_TOOLS_CONSTRAINTS}" ]]; then
        log_error "No python-test-tools constraints at '${OPT_TEST_TOOLS_CONSTRAINTS}' (--test-tools-constraints): pytest is not installed unconstrained"
        exit 1
    fi
    poetry -C "${GENERATOR_PYPROJECT_DIR}" run python -m pip install -c "${OPT_TEST_TOOLS_CONSTRAINTS}" pytest
    poetry -C "${GENERATOR_PYPROJECT_DIR}" run python -m pytest --version
    # missing generated package fails the tests instead of skipping them
    HIVEIO_API_REQUIRE_GENERATED_PACKAGE=1 poetry -C "${GENERATOR_PYPROJECT_DIR}" run python -m pytest tests \
        --junitxml="${GENERATOR_PYPROJECT_DIR}/results.xml"
    log_success "Generator tests passed"
}

# Fails when the wheel downloaded from the registry differs from the package generated from this commit: the version
# (committer date) repeats when a commit is amended without a new date, then downstream jobs would test a stale package.
verify_downloaded_wheel_matches_generated_package() {
    log_info "Comparing the downloaded wheel with the generated package..."
    local extracted_dir
    extracted_dir=$(mktemp -d)
    python3 -m zipfile -e "${WHEEL_OUTPUT_DIR}"/*.whl "${extracted_dir}"
    # __version__ is substituted only when the wheel is built
    if ! diff -r -q -x __pycache__ -I '^__version__ = ' "${extracted_dir}/hiveio_api" "${GENERATED_PACKAGE_DIR}/hiveio_api"; then
        log_error "The package in the registry was generated from other inputs than this commit."
        log_error "Create a commit with a new committer date (e.g. git commit --amend --no-edit --reset-author)."
        exit 1
    fi
    rm -rf "${extracted_dir}"
    log_success "The downloaded wheel matches the generated package"
}

# Returns the version string from the generated package's pyproject.toml.
get_package_version() {
    cd "${GENERATED_PACKAGE_DIR}"
    # Workaround: installs plugins from [tool.poetry.requires-plugins] without installing project dependencies.
    # See: https://github.com/python-poetry/poetry/issues/9990#issuecomment-2737176168
    poetry install --dry-run >&2
    poetry version -s
}

# Prints the work tree status the version is derived from (a modified tracked file marks it dirty).
log_work_tree_status() {
    log_info "Work tree status (git status --porcelain):"
    git -C "${GENERATED_PACKAGE_DIR}" status --porcelain
}

# Fails in CI when the version is marked dirty: a published version must not claim modified sources.
# Arguments: $1 - version string to check
fail_on_dirty_version_in_ci() {
    local version="$1"
    if [[ -n "${CI:-}" && "${version}" == *dirty* ]]; then
        log_error "Version ${version} of ${PACKAGE_NAME} is dirty: tracked files were modified in the CI work tree."
        git -C "${GENERATED_PACKAGE_DIR}" status --porcelain --untracked-files=no
        exit 1
    fi
}

# ==============================================================================
# Registry Operations
# ==============================================================================

# Checks if the specified package version exists in GitLab PyPI registry.
# Arguments: $1 - version string to check
# Returns: 0 if package exists, 1 otherwise
check_package_exists_in_registry() {
    local version="$1"
    local api_url
    api_url=$(get_registry_api_url)

    log_info "Checking if ${PACKAGE_NAME}==${version} exists in registry..."

    local response
    response=$(curl -s --header "JOB-TOKEN: ${CI_JOB_TOKEN}" \
        "${api_url}?package_type=pypi&package_name=${PACKAGE_NAME}&package_version=${version}" 2>/dev/null || echo "[]")

    local package_count
    package_count=$(echo "${response}" | python3 -c "import sys, json; data=json.load(sys.stdin); print(len(data) if isinstance(data, list) else 0)" 2>/dev/null || echo "0")

    if [[ "${package_count}" -gt 0 ]]; then
        log_success "Package found in registry"
        return 0
    else
        log_info "Package not found in registry"
        return 1
    fi
}

# Downloads the wheel for specified version from GitLab PyPI registry.
# Arguments: $1 - version string to download
download_wheel_from_registry() {
    local version="$1"
    local pypi_url
    local registry_host
    pypi_url=$(get_pypi_index_url)
    registry_host=$(get_registry_host)

    log_info "Downloading ${PACKAGE_NAME}==${version} from registry..."

    mkdir -p "${WHEEL_OUTPUT_DIR}"

    pip download "${PACKAGE_NAME}==${version}" \
        --index-url "${pypi_url}" \
        --no-deps \
        --only-binary=:all: \
        --dest "${WHEEL_OUTPUT_DIR}" \
        --trusted-host "${registry_host}"

    verify_wheel_exists "downloaded"
}

# Deploys the built wheel to GitLab PyPI registry.
deploy_wheel_to_registry() {
    local registry_url
    registry_url="$(get_registry_api_url)/pypi"

    log_info "Deploying to GitLab PyPI registry..."
    cd "${GENERATED_PACKAGE_DIR}"

    poetry config repositories.gitlab "${registry_url}"
    poetry config http-basic.gitlab gitlab-ci-token "${CI_JOB_TOKEN}"
    poetry publish --skip-existing --repository gitlab

    log_success "Deployment completed"
}

# ==============================================================================
# Build & Test
# ==============================================================================

# Builds the wheel using poetry.
build_wheel() {
    log_info "Building hiveio-api wheel..."
    cd "${GENERATED_PACKAGE_DIR}"

    log_info "Validating poetry.lock consistency..."
    poetry check --lock

    log_work_tree_status
    local version
    version=$(poetry version -s)
    log_info "Building version: ${version}"
    fail_on_dirty_version_in_ci "${version}"
    poetry build --format wheel

    verify_wheel_exists "built"
}

# Installs the built wheel - not the sources, checked by the generator tests - and imports everything it exports: every
# public name of every API and every validation module (catches files missing in the wheel).
run_package_tests() {
    log_info "Installing the built wheel..."
    poetry -C "${GENERATED_PACKAGE_DIR}" install --no-root
    python3 -m pip install --no-deps --force-reinstall "${WHEEL_OUTPUT_DIR}"/*.whl

    log_info "Verifying the wheel..."
    (cd / && python3 - <<'PY'
from __future__ import annotations

import importlib
import sys

import hiveio_api

errors: list[str] = []
if "site-packages" not in hiveio_api.__file__:
    errors.append(f"hiveio_api imported from {hiveio_api.__file__}, not from the installed wheel")

for module_name in [f"hiveio_api.{api}" for api in hiveio_api.APIS] + ["hiveio_api.operations"]:
    module = importlib.import_module(module_name)
    for symbol in module.__all__:
        try:
            getattr(module, symbol)
        except Exception as exception:
            errors.append(f"{module_name}.{symbol}: {type(exception).__name__}: {exception}")

# public modules do not load validation models - only an explicit validate_schema call does
loaded = [name for name in sys.modules if name.startswith("hiveio_api._validation.")]
if loaded:
    errors.append(f"Validation models loaded without validate_schema call: {loaded}")

for api in hiveio_api.APIS:
    try:
        importlib.import_module(f"hiveio_api._validation.{api}").ENDPOINT_RESULTS
    except Exception as exception:
        errors.append(f"hiveio_api._validation.{api}: {type(exception).__name__}: {exception}")

if errors:
    raise SystemExit("\n".join(errors))
PY
    )
    log_success "Wheel verified"

    run_published_dependents_tests
}

# Prints the published dependents of hiveio-api as `name==version` requirements, one per line, at the versions locked
# by hive-local-tools. Fails when the lock cannot be read or does not lock all of them.
published_dependents_requirements() {
    local lock_file="${HIVE_PROJECT_ROOT}/tests/python/hive-local-tools/poetry.lock"
    python3 - "${lock_file}" <<'PY'
from __future__ import annotations

import sys
import tomllib

DEPENDENTS = ("hiveio-test-tools", "hiveio-wax", "hiveio-beekeepy")

lock_file = sys.argv[1]
try:
    with open(lock_file, "rb") as file:
        packages = tomllib.load(file).get("package", [])
except (OSError, tomllib.TOMLDecodeError) as exception:
    raise SystemExit(f"Cannot read {lock_file}: {exception}") from exception

versions = {package.get("name"): package.get("version") for package in packages}
missing = [name for name in DEPENDENTS if not versions.get(name)]
if missing:
    raise SystemExit(f"{lock_file} locks no version of: {', '.join(missing)}")
for name in DEPENDENTS:
    print(f"{name}=={versions[name]}")
PY
}

# Installs the built wheel with the published hiveio-test-tools (and the hiveio-wax and hiveio-beekeepy it depends on)
# in a fresh virtual environment and imports them - they import modules of hiveio_api kept only for them (deprecated
# aliases). The dependents are pinned to the hive-local-tools lock: unpinned, pip takes whatever version sorts highest
# in the registry, including old builds that do not work with the newest beekeepy.
run_published_dependents_tests() {
    log_info "Importing published dependents of hiveio-api with the built wheel..."
    local requirements
    if ! requirements=$(published_dependents_requirements); then
        log_error "Cannot read the versions of the published dependents from the hive-local-tools lock - not installing them unpinned"
        exit 1
    fi
    local -a dependents
    mapfile -t dependents <<< "${requirements}"
    log_info "Published dependents (hive-local-tools lock): ${dependents[*]}"

    local venv_dir
    venv_dir=$(mktemp -d)
    python3 -m venv "${venv_dir}"

    # test_tools resolves pytest's own modules (`_pytest.fixtures`) when imported, so pytest has to be installed too
    "${venv_dir}/bin/pip" install --quiet --extra-index-url "${PUBLISHED_PACKAGES_INDEX_URL}" "${dependents[@]}" pytest
    # the published dependents pin a released hiveio-api - replace it with the built wheel, then add its dependencies
    "${venv_dir}/bin/pip" install --quiet --force-reinstall --no-deps "${WHEEL_OUTPUT_DIR}"/*.whl
    "${venv_dir}/bin/pip" install --quiet --extra-index-url "${PUBLISHED_PACKAGES_INDEX_URL}" "${WHEEL_OUTPUT_DIR}"/*.whl

    # run outside the source tree, in a writable directory: importing test_tools creates `generated/` in the cwd
    local work_dir
    work_dir=$(mktemp -d)
    (cd "${work_dir}" && "${venv_dir}/bin/python" - <<'PY'
from __future__ import annotations

import beekeepy
import hiveio_api
import hiveio_api._utilities.smart_lazy_import as deprecated
import hiveio_api_client.lazy_import
import test_tools

errors: list[str] = []
if "site-packages" not in hiveio_api.__file__:
    errors.append(f"hiveio_api imported from {hiveio_api.__file__}, not from the installed wheel")
for name in ("aggregate_same_import", "lazy_module_factory", "smart_lazy_getattr"):
    if getattr(deprecated, name) is not getattr(hiveio_api_client.lazy_import, name):
        errors.append(f"hiveio_api._utilities.smart_lazy_import.{name} is not hiveio_api_client.lazy_import.{name}")
print(f"Imported {beekeepy.__name__} and {test_tools.__name__}")

if errors:
    raise SystemExit("\n".join(errors))
PY
    )
    rm -rf "${venv_dir}" "${work_dir}"
    log_success "Published dependents imported"
}

# ==============================================================================
# Output
# ==============================================================================

# Creates build_wheel.env file with version and metadata for CI artifacts.
# Arguments: $1 - version, $2 - whether package was downloaded (true/false)
create_build_env_file() {
    local version="$1"
    local was_downloaded="${2:-false}"
    local env_file="${HIVE_PROJECT_ROOT}/build_wheel.env"

    log_info "Creating ${env_file}..."

    cat > "${env_file}" << EOF
${OPT_ENV_VAR_NAME}=${version}
PACKAGE_DOWNLOADED=${was_downloaded}
EOF

    log_success "Created ${env_file}:"
    cat "${env_file}"
}

# ==============================================================================
# Main Workflow
# ==============================================================================

# Attempts to download existing package from registry.
# Returns 0 on success, 1 if download should be skipped or failed.
try_download_existing_package() {
    local version="$1"

    if [[ -n "${OPT_SKIP_REGISTRY_CHECK}" ]]; then
        log_info "Registry check skipped (--skip-registry-check)"
        return 1
    fi

    if builds_release_from_its_tag; then
        log_info "Protected tag ${CI_COMMIT_TAG}: the wheel is built here, not taken from the registry"
        return 1
    fi

    if ! has_registry_access; then
        log_warning "No registry access configured, skipping registry check"
        return 1
    fi

    if ! check_package_exists_in_registry "${version}"; then
        return 1
    fi

    if download_wheel_from_registry "${version}"; then
        log_success "Using existing package from registry"
        return 0
    else
        log_warning "Download failed, will build locally"
        return 1
    fi
}

# Builds, tests, and deploys the package.
build_test_and_deploy() {
    build_wheel

    if [[ -z "${OPT_SKIP_TESTS}" ]]; then
        run_package_tests
    else
        log_warning "Tests skipped (--skip-tests)"
    fi

    if [[ -z "${OPT_SKIP_DEPLOY}" ]]; then
        if has_registry_access; then
            deploy_wheel_to_registry
        else
            log_warning "No registry access configured, skipping deployment"
        fi
    else
        log_warning "Deployment skipped (--skip-deploy)"
    fi
}

main() {
    parse_args "$@"

    if [[ ! "${OPT_ENV_VAR_NAME}" =~ ^[A-Za-z_][A-Za-z0-9_]*$ ]]; then
        log_error "Invalid --env-var-name: '${OPT_ENV_VAR_NAME}' (must be a valid shell variable name)"
        exit 1
    fi

    log_info "=========================================="
    log_info "hiveio-api package build"
    log_info "=========================================="
    log_info "HIVE_PROJECT_ROOT: ${HIVE_PROJECT_ROOT}"
    log_info "API_GENERATION_DIR: ${API_GENERATION_DIR}"

    # Step 1: Get version (before generation - only needs git state + pyproject.toml)
    local version
    version=$(get_package_version)
    log_work_tree_status
    log_info "Package version: ${version}"
    fail_on_dirty_version_in_ci "${version}"

    # Step 2: Try to use existing package from registry (skip the build)
    if try_download_existing_package "${version}"; then
        if [[ -n "${OPT_OPERATIONS_DESCRIPTION}" ]]; then
            generate_package
            verify_downloaded_wheel_matches_generated_package
            run_generator_tests
        else
            log_warning "Generator tests skipped: no --operations-description to generate the package"
        fi
        create_build_env_file "${version}" "true"
        log_success "=========================================="
        log_success "hiveio-api package build completed (from registry)"
        log_success "=========================================="
        return
    fi

    # Step 3: Package not in registry - generate, build, test, deploy
    generate_package
    run_generator_tests
    build_test_and_deploy

    # Step 4: Create env file
    create_build_env_file "${version}" "false"

    log_success "=========================================="
    log_success "hiveio-api package build completed (built locally)"
    log_success "=========================================="
}

main "$@"
