#!/usr/bin/env bash
# Waits until the registry serves an image that was just pushed.
#
# GHCR can answer 404 for a digest for some seconds after accepting its push,
# and the attestation step reads the image back without retrying.
#
# Usage: wait-for-registry-image.sh <image>@sha256:<digest>
set -euo pipefail

ref=${1:?usage: wait-for-registry-image.sh <image>@sha256:<digest>}
deadline=$((SECONDS + 300))
until error=$(docker buildx imagetools inspect "$ref" 2>&1 >/dev/null); do
  if ((SECONDS >= deadline)); then
    echo "::error::The registry does not serve $ref after 5 minutes: $error"
    exit 1
  fi
  echo "Not served yet: $ref"
  sleep 5
done
echo "Served: $ref"
