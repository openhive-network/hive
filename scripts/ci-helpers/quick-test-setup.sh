#!/bin/bash
# Quick Test Setup Script
# Downloads pre-built testnet binaries from a previous successful pipeline
# Usage: Called by quick_test_setup CI job when QUICK_TEST=true
#
# Environment Variables:
#   QUICK_TEST_BINARY_COMMIT - Specific commit to use (optional; by default the last commit of the checkout
#                              that changed the testnet image's sources, as testnet_node_build would reuse)
#   QUICK_TEST_JOBS          - Additional jobs to run (comma-separated, e.g., "test_tools_tests")
#   QUICK_TEST_BLOCK_LOG_IMAGE - Test block log image for test_tools_tests (required if running that job)

set -euo pipefail

SCRIPTPATH="$( cd -- "$(dirname "$0")" >/dev/null 2>&1 ; pwd -P )"

# shellcheck source=./reusable_image_utils.sh
source "$SCRIPTPATH/reusable_image_utils.sh"

# JSON parsing helper (works without jq or Python, uses grep/sed)
json_extract_first_sha() {
    # Extract first "sha" value from JSON array and return first 8 chars
    grep -o '"sha":"[^"]*"' | head -1 | sed 's/"sha":"//;s/"//' | head -c 8
}

json_extract_first_name() {
    # Extract first "name" value from JSON array
    grep -o '"name":"[^"]*"' | head -1 | sed 's/"name":"//;s/"//'
}

json_extract_first_id() {
    # Extract first "id" value that matches a name pattern
    local pattern="$1"
    local input
    input=$(cat)

    # Find the id for the entry with matching name
    echo "$input" | grep -o '"id":[0-9]*,"name":"[^"]*"' | grep "$pattern" | head -1 | grep -o '"id":[0-9]*' | sed 's/"id"://'
}

# Configuration
REGISTRY="${CI_REGISTRY_IMAGE:-registry.gitlab.syncad.com/hive/hive}"
BINARY_PATH="${CI_PROJECT_DIR:-$(pwd)}/hived-testnet-binaries"
API_URL="${CI_API_V4_URL:-https://gitlab.syncad.com/api/v4}"
PROJECT_ID="${CI_PROJECT_ID:-198}"
BRANCH="${CI_COMMIT_REF_NAME:-develop}"

echo "=== Quick Test Setup ==="
echo "Registry: $REGISTRY"
echo "Binary path: $BINARY_PATH"
echo "Branch: $BRANCH"
if [[ -n "${QUICK_TEST_JOBS:-}" ]]; then
    echo "Additional jobs: $QUICK_TEST_JOBS"
fi
if [[ -n "${QUICK_TEST_BLOCK_LOG_IMAGE:-}" ]]; then
    echo "Block log image: $QUICK_TEST_BLOCK_LOG_IMAGE"
fi

# Get most recent testnet image tag from registry
get_latest_testnet_tag() {
    local response
    local url="${API_URL}/projects/${PROJECT_ID}/registry/repositories?per_page=100"

    # Find testnet repository ID
    response=$(curl -sf -H "JOB-TOKEN: ${CI_JOB_TOKEN:-}" "$url" 2>/dev/null) || \
        response=$(curl -sf -H "PRIVATE-TOKEN: ${GITLAB_TOKEN:-}" "$url" 2>/dev/null) || true

    local repo_id
    # Extract the id for the testnet repository using grep/sed
    repo_id=$(echo "$response" | grep -o '"id":[0-9]*,"name":"testnet"' | grep -o '[0-9]*' | head -1) || true

    if [[ -z "$repo_id" ]]; then
        echo ""
        return
    fi

    # Get most recent tag
    local tags_url="${API_URL}/projects/${PROJECT_ID}/registry/repositories/${repo_id}/tags?per_page=10"
    response=$(curl -sf -H "JOB-TOKEN: ${CI_JOB_TOKEN:-}" "$tags_url" 2>/dev/null) || \
        response=$(curl -sf -H "PRIVATE-TOKEN: ${GITLAB_TOKEN:-}" "$tags_url" 2>/dev/null) || true

    if [[ -n "$response" ]]; then
        # Return the first (most recent) tag name
        echo "$response" | json_extract_first_name
    fi
}

# Determine which image to take the binaries from
resolve_binary_image() {
    local repository="${REGISTRY}/testnet"
    local commit=""
    local image=""

    if [[ -n "${QUICK_TEST_BINARY_COMMIT:-}" ]]; then
        commit="$QUICK_TEST_BINARY_COMMIT"
        echo "Using provided commit: $commit" >&2
    else
        commit=$(last_source_commit "${CI_PROJECT_DIR:-$(pwd)}" testnet)
        echo "Last commit changing the testnet image's sources: $commit" >&2
    fi

    if image=$(resolve_reusable_image "$repository" "$commit"); then
        echo "$image"
        return
    fi

    # A manual quick test may run binaries of another commit; a tests-only pipeline (TESTS_ONLY) must not, and
    # detect_changes enables it only when the image of the last source commit exists.
    if [[ -z "${QUICK_TEST_BINARY_COMMIT:-}" && "${QUICK_TEST:-false}" == "true" ]]; then
        echo "WARNING: no testnet image of $commit, auto-detecting a testnet image from the registry..." >&2
        local tag
        tag=$(get_latest_testnet_tag)
        if [[ -n "$tag" ]]; then
            echo "Found testnet image tag: $tag" >&2
            echo "${repository}:${tag}"
            return
        fi
    fi

    echo "ERROR: No testnet image of commit $commit in the registry (looked for ${DEVELOP_TAG_PREFIX}$commit and $commit)." >&2
    echo "It may have been cleaned up from the registry. Run the pipeline with FORCE_FULL_PIPELINE=true to rebuild it," >&2
    echo "or specify QUICK_TEST_BINARY_COMMIT manually." >&2
    echo "" >&2
    echo "To find available commits, run: ./scripts/ci-helpers/list-hive-binaries.sh" >&2
    exit 1
}

# Extract binaries from Docker image
extract_binaries() {
    local image="$1"

    echo ""
    echo "=== Retrieving binaries from $image ==="

    # Create output directory
    mkdir -p "$BINARY_PATH"

    # Use the existing export script
    if [[ -x "$SCRIPTPATH/export-data-from-docker-image.sh" ]]; then
        "$SCRIPTPATH/export-data-from-docker-image.sh" "$image" "$BINARY_PATH"
    else
        # Fallback: use docker build to extract
        echo "Extracting binaries using docker build..."
        docker build -o "$BINARY_PATH" - <<EOF
FROM scratch
COPY --from=${image} /home/hived/bin/ /
EOF
    fi

    # Verify binaries were extracted
    if [[ ! -f "$BINARY_PATH/hived" ]] && [[ ! -f "$BINARY_PATH/chain_test" ]]; then
        echo "ERROR: Failed to extract binaries - no executables found in $BINARY_PATH"
        ls -la "$BINARY_PATH" || true
        exit 1
    fi

    # Make binaries executable
    chmod -R a+rx "$BINARY_PATH"

    echo ""
    echo "=== Binaries extracted successfully ==="
    ls -la "$BINARY_PATH"
}

# Main
# Login to registry if credentials available
registry_pass="${REGISTRY_PASS:-${HIVED_CI_IMGBUILDER_PASSWORD:-}}"
registry_user="${REGISTRY_USER:-${HIVED_CI_IMGBUILDER_USER:-gitlab-ci-token}}"
if [[ -n "$registry_pass" ]]; then
    echo "$registry_pass" | \
        docker login -u "$registry_user" "${REGISTRY%%/*}" --password-stdin 2>/dev/null || true
fi

BINARY_IMAGE=$(resolve_binary_image)
BINARY_COMMIT="${BINARY_IMAGE##*:}"
BINARY_COMMIT="${BINARY_COMMIT#"$DEVELOP_TAG_PREFIX"}"

# Export resolved commit for downstream jobs
if [[ -n "${CI_PROJECT_DIR:-}" ]]; then
    echo "QUICK_TEST_RESOLVED_COMMIT=$BINARY_COMMIT" > "${CI_PROJECT_DIR}/quick_test.env"
    # The image the binaries come from, for jobs that run the testnet image instead of its binaries
    echo "HIVED_IMAGE_NAME=${BINARY_IMAGE}" >> "${CI_PROJECT_DIR}/quick_test.env"
    echo ""
    echo "Resolved commit exported to quick_test.env: $BINARY_COMMIT"
fi

extract_binaries "$BINARY_IMAGE"

echo ""
echo "=== Quick Test Setup Complete ==="
echo "Binary image: $BINARY_IMAGE"
echo "Binary path: $BINARY_PATH"
echo ""
echo "Ready to run unit tests with pre-built binaries."
