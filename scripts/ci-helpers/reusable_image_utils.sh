#! /bin/bash
#
# Lookup of the hived images that pipelines without source changes reuse instead of building.
#
# An image is built for, and tagged with, the last commit that changed its sources (<short-sha>). develop
# pipelines also tag it develop-<short-sha>: the project's registry cleanup policy keeps develop-.+ tags while
# it deletes bare <short-sha> tags after 7 days, so a reused image is looked up under develop-<short-sha> first.
# prune_develop_images.sh expires the develop-<short-sha> tags themselves.
#
# get_image4submodule.sh repeats the source commit lookup below instead of sourcing this file: HAF links that script
# into its own scripts/ci-helpers, next to its own source-patterns.sh, where this file does not exist.

DEVELOP_TAG_PREFIX="develop-"

# Fetches the common-ci-configuration scripts used to find the last source commit and a cached image
# into $CI_SCRIPTS_DIR, unless they are there already.
fetch_common_ci_scripts() {
  CI_SCRIPTS_DIR="${CI_SCRIPTS_DIR:-/tmp/common-ci-scripts}"
  local ref="${CI_SCRIPTS_REF:-${COMMON_CI_REF:-develop}}"
  local url="https://gitlab.syncad.com/hive/common-ci-configuration/-/raw/${ref}/scripts/bash"
  local script

  [[ -f "$CI_SCRIPTS_DIR/find-last-source-commit.sh" ]] && return 0

  echo "Fetching common-ci-configuration scripts..." >&2
  mkdir -p "$CI_SCRIPTS_DIR"
  for script in find-last-source-commit.sh get-cached-image.sh; do
    curl -sf -o "$CI_SCRIPTS_DIR/$script" "$url/$script" || {
      echo "Error: Failed to fetch $script from common-ci-configuration" >&2
      return 1
    }
    chmod +x "$CI_SCRIPTS_DIR/$script"
  done
}

# Prints the comma-separated source patterns of the image of NETWORK_TYPE.
#
# tests/unit/ holds the C++ sources of the chain_test and plugin_test binaries, which ship inside the testnet
# image only. Leaving them out of its patterns would make a commit that only changes unit tests reuse an image
# built before them, so the pipeline would report success without compiling or running the changed tests.
# skip_rules.yml and get_image4submodule.sh count tests/unit/ as source for the same reason. It is not in
# source-patterns.sh, so that mainnet builds, which carry no test binaries, and downstream lookups of plain hived
# images are left alone.
image_source_patterns() {
  local network_type=${1:?"Missing network type"}
  local script_dir
  script_dir="$( cd -- "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd -P )" || return 1
  local patterns
  patterns="$("$script_dir/source-patterns.sh")"
  if [[ "$network_type" == testnet* ]]; then
    patterns="${patterns},tests/unit/"
  fi
  echo "$patterns"
}

# Prints the commit of REPO_DIR that last changed the sources of the image of NETWORK_TYPE, abbreviated the way
# image tags are, or in full when the third argument is --full.
last_source_commit() {
  local repo_dir=${1:?"Missing repository directory"}
  local network_type=${2:?"Missing network type"}
  local full=${3:-}
  local -a patterns
  fetch_common_ci_scripts || return 1
  IFS=',' read -ra patterns <<< "$(image_source_patterns "$network_type")"
  "$CI_SCRIPTS_DIR/find-last-source-commit.sh" --dir="$repo_dir" ${full:+--full} --quiet "${patterns[@]}"
}

# Prints the registry path of the image of NETWORK_TYPE under REGISTRY.
image_repository() {
  local registry=${1:?"Missing registry"}
  local network_type=${2:?"Missing network type"}
  case "$network_type" in
    testnet*) echo "${registry}/testnet" ;;
    mirrornet*) echo "${registry}/mirrornet" ;;
    *) echo "$registry" ;;
  esac
}

# Prints the name of an image of IMAGE_REPOSITORY present in the registry for the source commit SHORT_SHA,
# preferring develop-<sha>, which the registry cleanup keeps, to the bare <sha>. Fails when neither exists.
resolve_reusable_image() {
  local repository=${1:?"Missing image repository"}
  local short_sha=${2:?"Missing source commit"}
  local image
  for image in "${repository}:${DEVELOP_TAG_PREFIX}${short_sha}" "${repository}:${short_sha}"; do
    if docker manifest inspect "$image" >/dev/null 2>&1; then
      echo "Found reusable image: $image" >&2
      echo "$image"
      return 0
    fi
    echo "Image not found: $image" >&2
  done
  return 1
}
