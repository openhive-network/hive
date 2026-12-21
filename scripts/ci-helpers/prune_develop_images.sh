#!/bin/bash
#
# prune_develop_images.sh - Delete develop-<sha> tags of the hived images older than a number of days
#
# develop pipelines tag the image of their last source commit develop-<sha> (prepare_data_image_job.yml), which the
# project's registry cleanup policy keeps forever. This expires them, except the tags of develop's current last
# source commits (of the testnet image and of the other images), whatever their age, as those are the tags
# pipelines without source changes reuse. Run it on a develop checkout.
#
# Environment:
#   REGISTRY_PASS                 GitLab token allowed to delete registry tags (required)
#   DEVELOP_IMAGE_MAX_AGE_DAYS    Age in days above which a tag is deleted (default: 60)
#   DEVELOP_IMAGE_PRUNE_DRY_RUN   "true" to only list the tags that would be deleted (default: false)
#   CI_API_V4_URL, CI_PROJECT_ID, CI_REGISTRY_IMAGE, CI_PROJECT_DIR   GitLab CI predefined variables
#
set -euo pipefail

SCRIPTPATH="$( cd -- "$(dirname "$0")" >/dev/null 2>&1 ; pwd -P )"

# shellcheck source=./reusable_image_utils.sh
source "$SCRIPTPATH/reusable_image_utils.sh"

TOKEN="${REGISTRY_PASS:?"Missing REGISTRY_PASS: a token allowed to delete registry tags"}"
MAX_AGE_DAYS="${DEVELOP_IMAGE_MAX_AGE_DAYS:-60}"
DRY_RUN="${DEVELOP_IMAGE_PRUNE_DRY_RUN:-false}"
API_URL="${CI_API_V4_URL:-https://gitlab.syncad.com/api/v4}"
PROJECT_ID="${CI_PROJECT_ID:-198}"
REGISTRY="${CI_REGISTRY_IMAGE:-registry.gitlab.syncad.com/hive/hive}"
REPO_DIR="${CI_PROJECT_DIR:-$(pwd)}"

if ! [[ "$MAX_AGE_DAYS" =~ ^[0-9]+$ ]]; then
  echo "ERROR: DEVELOP_IMAGE_MAX_AGE_DAYS must be a whole number of days, got '$MAX_AGE_DAYS'" >&2
  exit 2
fi
if [[ "$DRY_RUN" != "true" && "$DRY_RUN" != "false" ]]; then
  echo "ERROR: DEVELOP_IMAGE_PRUNE_DRY_RUN must be true or false, got '$DRY_RUN'" >&2
  exit 2
fi

api() {
  curl -fsS --header "PRIVATE-TOKEN: $TOKEN" "$@"
}

# Kept in every repository: a tag of another image's last source commit is no less current
declare -A PROTECTED_TAGS=()
for network_type in mainnet testnet; do
  PROTECTED_TAGS["${DEVELOP_TAG_PREFIX}$(last_source_commit "$REPO_DIR" "$network_type")"]=1
done
echo "Never deleted (develop's current last source commits): ${!PROTECTED_TAGS[*]}"

CUTOFF=$(( $(date +%s) - MAX_AGE_DAYS * 86400 ))
echo "Deleting ${DEVELOP_TAG_PREFIX}<sha> tags created before $(date -u -d "@$CUTOFF" +%Y-%m-%dT%H:%M:%SZ) (${MAX_AGE_DAYS} days ago)"
if [[ "$DRY_RUN" == "true" ]]; then
  echo "Dry run: nothing is deleted"
fi

REPOSITORIES=$(api "$API_URL/projects/$PROJECT_ID/registry/repositories?per_page=100")

for network_type in mainnet testnet mirrornet; do
  location=$(image_repository "$REGISTRY" "$network_type")
  repo_id=$(jq -r --arg location "$location" '.[] | select(.location == $location) | .id' <<< "$REPOSITORIES")
  if [[ -z "$repo_id" ]]; then
    echo "No registry repository $location, skipping it"
    continue
  fi
  repo_url="$API_URL/projects/$PROJECT_ID/registry/repositories/$repo_id"

  tags=()
  page=1
  while :; do
    page_tags=$(api "$repo_url/tags?per_page=100&page=$page")
    [[ $(jq 'length' <<< "$page_tags") -gt 0 ]] || break
    mapfile -t -O "${#tags[@]}" tags < <(jq -r --arg prefix "$DEVELOP_TAG_PREFIX" \
      '.[].name | select(startswith($prefix)) | select(.[($prefix | length):] | test("^[0-9a-f]{8,40}$"))' <<< "$page_tags")
    page=$((page + 1))
  done

  for tag in "${tags[@]}"; do
    if [[ -n "${PROTECTED_TAGS[$tag]:-}" ]]; then
      echo "Keeping $location:$tag: develop's current last source commit"
      continue
    fi
    created_at=$(api "$repo_url/tags/$tag" | jq -r '.created_at // empty')
    if [[ -z "$created_at" ]]; then
      echo "Keeping $location:$tag: the registry reports no creation time for it"
      continue
    fi
    if (( $(date -d "$created_at" +%s) >= CUTOFF )); then
      echo "Keeping $location:$tag: created $created_at"
      continue
    fi
    if [[ "$DRY_RUN" == "true" ]]; then
      echo "Would delete $location:$tag: created $created_at"
    else
      api --request DELETE "$repo_url/tags/$tag" > /dev/null
      echo "Deleted $location:$tag: created $created_at"
    fi
  done
done
