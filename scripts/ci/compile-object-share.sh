#!/usr/bin/env bash
# Compile share I of N of the object files that TARGETs of a configured Ninja
# build tree need, without linking them: several runners fill one compiler cache.
# Every N-th file, so the heavy neighbours of one target spread out.
set -euo pipefail
if (( $# < 4 )); then
    echo "Usage: $0 BUILD_DIR I/N JOBS TARGET..." >&2
    exit 64
fi
build=$1 share=$2 jobs=$3
shift 3
object_list=$(ninja -C "$build" -t inputs "$@" | grep '\.o$' | LC_ALL=C sort -u |
    awk -v share="$share" 'BEGIN { split(share, s, "/") } (NR - 1) % s[2] == s[1] - 1')
if [[ -z "$object_list" ]]; then
    printf 'No object files in share %s of %s\n' "$share" "$build" >&2
    exit 2
fi
mapfile -t objects <<<"$object_list"
printf 'Compiling object share %s of %s: %s files\n' "$share" "$build" "${#objects[@]}"
ninja -C "$build" -j "$jobs" -k 0 "${objects[@]}"
