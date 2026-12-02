#!/bin/bash
# Validate a ManyForge .program.yaml the way ManyForge loads it, in a container
# (no network, the repository mounted read-only, only the file's directory writable).
#   scripts/validate-program/validate.sh <file.program.yaml> [--write-revision] [--json]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=${MANYFORGE_SRC:-$(cd "$here/../.." && pwd)}
[ $# -ge 1 ] || { echo "usage: $0 <file.program.yaml> [--write-revision] [--json]" >&2; exit 2; }
file=$(realpath "$1"); shift
# Without Docker (e.g. an agent sandbox that has Python, PyYAML and rfc8785), run it directly.
if ! command -v docker >/dev/null 2>&1; then
  MANYFORGE_SRC=$src exec python3 "$here/validate_program.py" "$file" "$@"
fi
docker image inspect manyforge-validate-program:local >/dev/null 2>&1 \
  || docker build -q -t manyforge-validate-program:local "$here" >/dev/null
exec docker run --rm --network none -u "$(id -u):$(id -g)" \
  -v "$here":/tool:ro -v "$src":/manyforge:ro -e MANYFORGE_SRC=/manyforge \
  -v "$(dirname "$file")":/work -w /work \
  manyforge-validate-program:local "/work/$(basename "$file")" "$@"
