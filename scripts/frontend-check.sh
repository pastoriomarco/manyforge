#!/usr/bin/env bash
# The one Composer frontend build entry (OD-562 (2)). Every frontend build runs
# it inside the Lyrical image (manyforge-ros; GitHub CI: the GHCR image), which
# carries the pinned flatc and the FlatBuffers TypeScript runtime
# (/opt/manyforge/flatbuffers-25.12.19): frontend-build.yml, local-ci.yml
# (through test-all.sh), the root Dockerfile's frontend stage, the
# dev-composer Compose service and dev-workbench.py.
#
# Steps, always in this order:
#   --install    npm ci --ignore-scripts (exactly package-lock.json)
#   --generate   the link schemas' TypeScript into src/generated/fbs
#                (generate_link_schema.py --ts-out: flatc readers and the
#                JSON-view descriptors), and the FlatBuffers TypeScript runtime
#                into src/generated/flatbuffers: the image's pinned 25.12.19
#                ts/flatbuffers.ts and its imports compiled as upstream
#                compiles its ES-module build (tsconfig.mjs.json: ES2020 JS +
#                declarations), with the
#                frontend's lock-pinned TypeScript, so it needs --install
#                first (OD-562 (3)). Generated, never checked in (OD-470 (bb)).
#   --typecheck  tsc -b --force
#   --test       vitest run
#   --bundle     vite build (dist/)
# No step flag runs every step.
#
# Usage: scripts/frontend-check.sh [--install] [--generate] [--typecheck] [--test] [--bundle]
set -euo pipefail

usage() {
    sed -n '/^# Usage:/s/^# //p' "${BASH_SOURCE[0]}"
}

all=(install generate typecheck test bundle)
selected=()
for argument in "$@"; do
    case "${argument}" in
        --install|--generate|--typecheck|--test|--bundle) selected+=("${argument#--}") ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; exit 64 ;;
    esac
done
((${#selected[@]})) || selected=("${all[@]}")

wanted() {
    local step
    for step in "${selected[@]}"; do
        [[ "${step}" == "$1" ]] && return 0
    done
    return 1
}

workspace=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
frontend="${workspace}/manyforge_composer/frontend"
# The image's pinned FlatBuffers TypeScript sources (Dockerfile.ros-lyrical-full).
flatbuffers_ts=/opt/manyforge/flatbuffers-25.12.19/ts

cd "${frontend}"
if wanted install; then
    npm ci --ignore-scripts --no-audit --no-fund
fi
if wanted generate; then
    if [[ ! -x node_modules/.bin/tsc ]]; then
        echo "frontend-check: typescript_not_installed: node_modules/.bin/tsc is absent; run with --install first" >&2
        exit 69
    fi
    python3 "${workspace}/manyforge_link_schema/tools/generate_link_schema.py" \
        --ts-out "${frontend}/src/generated/fbs"
    # Upstream's tsconfig.mjs.json settings, from the FlatBuffers entry (its
    # imports; FlexBuffers is not used). `--types node`: upstream's own type
    # environment, not the app's @types. rootDir keeps the layout.
    rm -rf src/generated/flatbuffers
    node_modules/.bin/tsc --target es2020 --module es2020 --moduleResolution bundler \
        --lib ES2020,DOM --declaration --strict --esModuleInterop \
        --forceConsistentCasingInFileNames --types node \
        --rootDir "${flatbuffers_ts}" --outDir src/generated/flatbuffers \
        "${flatbuffers_ts}/flatbuffers.ts"
fi
if wanted typecheck; then
    npx tsc -b --force
fi
if wanted test; then
    npx vitest run
fi
if wanted bundle; then
    npx vite build
fi
