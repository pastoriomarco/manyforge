#!/bin/bash
# Build ManyForge's expression engine binding (manyforge_headless_py) for the
# Python of a consumer image, in a container, and keep it in a cache directory.
#   scripts/build-expression-binding.sh <consumer image> <source> <cache dir>
# <source> is a ManyForge checkout: a host path, or volume:<docker volume>/<subdir>.
# Prints the cache entry's host path. <cache dir>/current is a relative symlink
# to the newest entry, so it resolves wherever the cache directory is mounted;
# put that directory on the consumer's sys.path (MANYFORGE_EXPRESSION_BINDING_DIR
# for scripts/validate-program/validate_program.py). A cache hit only checks the
# hashes of the C++ inputs; a changed input rebuilds incrementally. The cache
# keeps the newest two builds plus one build tree (scripts/lib/expression-binding.sh).
set -euo pipefail
[ $# -eq 3 ] || { echo "usage: $0 <consumer image> <source path | volume:<volume>/<subdir>> <cache dir>" >&2; exit 2; }
consumer=$1 source_spec=$2 cache=$3
here=$(cd "$(dirname "$0")" && pwd)

# The builder: the consumer image plus build tools and pybind11 for its Python.
# The consumer's own shared libraries are listed first, so the build bundles
# only what the consumer lacks.
builder_dockerfile='ARG CONSUMER
FROM ${CONSUMER}
USER root
RUN find / -xdev \( -name "*.so" -o -name "*.so.*" \) -printf "%f\n" | sort -u \
        >/usr/local/share/manyforge-consumer-sonames
RUN apt-get update \
    && apt-get install --no-install-recommends -y cmake ninja-build g++ pkg-config \
        libsqlite3-dev libssl-dev libdouble-conversion-dev libutf8proc-dev libyaml-dev \
        libexpat1-dev zlib1g-dev libassimp-dev \
    && if [ "$(command -v python3)" = /usr/bin/python3 ]; then \
        apt-get install --no-install-recommends -y python3-dev python3-pip; fi \
    && python3 -m pip install --no-cache-dir --break-system-packages --root-user-action=ignore \
        pybind11==3.0.3 \
    && rm -rf /var/lib/apt/lists/*'

consumer_id=$(docker image inspect -f '{{.Id}}' "$consumer")
dockerfile_hash=$(printf '%s' "$builder_dockerfile" | sha256sum | cut -c1-16)
# One builder tag per consumer image name: a rebuilt builder replaces the old one.
builder="manyforge-expression-builder:$(printf '%s' "$consumer" | tr -c 'A-Za-z0-9_.-' '-' | cut -c1-120)"
builder_labels=$(docker image inspect -f \
    '{{index .Config.Labels "manyforge.expression-builder.consumer"}} {{index .Config.Labels "manyforge.expression-builder.recipe"}}' \
    "$builder" 2>/dev/null || true)
if [ "$builder_labels" != "$consumer_id $dockerfile_hash" ]; then
    old_builder=$(docker image inspect -f '{{.Id}}' "$builder" 2>/dev/null || true)
    echo "preparing the expression binding builder for $consumer..." >&2
    printf '%s\n' "$builder_dockerfile" | docker build -q -t "$builder" \
        --build-arg CONSUMER="$consumer" \
        --label manyforge.expression-builder.consumer="$consumer_id" \
        --label manyforge.expression-builder.recipe="$dockerfile_hash" - >/dev/null
    if [ -n "$old_builder" ]; then
        docker image rm "$old_builder" >/dev/null 2>&1 || true
    fi
fi

case "$source_spec" in
    volume:*/*)
        volume=${source_spec#volume:}; volume=${volume%%/*}
        source_mount=(--mount "type=volume,src=$volume,dst=/source,readonly")
        source_root="/source/${source_spec#volume:*/}"
        ;;
    *)
        source_mount=(--mount "type=bind,src=$(realpath "$source_spec"),dst=/source,readonly")
        source_root=/source
        ;;
esac
mkdir -p "$cache"
cache=$(realpath "$cache")
# The stamp ties an entry to the consumer image and to this recipe.
stamp="$consumer_id $(cat "$here/build-expression-binding.sh" "$here/lib/expression-binding.sh" | sha256sum | cut -c1-16)"
entry=$(docker run --rm --network none -u "$(id -u):$(id -g)" \
    "${source_mount[@]}" \
    --mount "type=bind,src=$here/lib/expression-binding.sh,dst=/recipe.sh,readonly" \
    --mount "type=bind,src=$cache,dst=/cache" \
    -e HOME=/tmp --entrypoint bash "$builder" -c \
    'set -euo pipefail; source /recipe.sh; manyforge_expression_binding_update "$1" /cache "$2" "$(nproc)"' \
    bash "$source_root" "$stamp")
echo "$cache/$entry"
