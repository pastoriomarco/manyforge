#!/usr/bin/env bash
# Put the last published compiler cache manyforge-ros:TAG into DIR. An image, not
# the Actions cache: every branch and tag can read it, and the repository's 10 GB
# of Actions cache cannot evict it. Without one, the run compiles everything.
set -euo pipefail
ref="ghcr.io/${GITHUB_REPOSITORY_OWNER,,}/manyforge-ros:${1:?TAG}"
dir=${2:?DIR}
mkdir -p "$dir"
if docker pull -q "$ref"; then
    id=$(docker create "$ref" none)
    docker cp "$id:/ccache/." "$dir"
    docker rm "$id"
    docker image rm "$ref"
else
    echo "::notice::No published compiler cache $ref: this run compiles everything."
fi
