# shellcheck shell=bash
# The one build recipe for ManyForge's expression engine binding, the pybind11
# module manyforge_headless_py (docs/authoring/EXPRESSIONS.md). Sourced by
# scripts/test-all.sh (setup_expression_binding) and, inside the builder
# container, by scripts/build-expression-binding.sh.

# Configure the ROS-free headless tree for just the binding.
#   manyforge_expression_binding_configure <source root> <build dir> <generator> [cmake args...]
manyforge_expression_binding_configure() {
    local source_root=$1 build=$2 generator=$3
    shift 3
    local pybind11_cmake_dir
    pybind11_cmake_dir=$(python3 -c 'import pybind11; print(pybind11.get_cmake_dir())')
    cmake -S "$source_root/manyforge_headless" -B "$build" -G "$generator" \
        -DCMAKE_BUILD_TYPE=Release \
        -DMANYFORGE_CORE_BUILD_SQLITE_OPERATION_JOURNAL=ON \
        -DMANYFORGE_HEADLESS_BUILD_PYTHON=ON \
        -Dpybind11_DIR="$pybind11_cmake_dir" "$@"
}

#   manyforge_expression_binding_build <build dir> <parallel level>
manyforge_expression_binding_build() {
    cmake --build "$1" --parallel "$2" --target manyforge_headless_py
}

# The cache below is used by build-expression-binding.sh inside its builder
# container (a consumer image plus build tools). Layout of <cache>:
#   <key>/            one finished build: the module, the shared libraries the
#                     consumer image lacks, inputs.sha256 (every source file
#                     the build read, with its hash), globs.cmake (CMake's
#                     check of the build's CONFIGURE_DEPENDS globs) and stamp
#                     (consumer image and recipe); key = hash of those three
#   current           relative symlink to the newest valid <key>
#   build/            the incremental build tree, reused while the stamp holds
# Only the newest MANYFORGE_EXPRESSION_BINDING_KEEP entries are kept.
MANYFORGE_EXPRESSION_BINDING_KEEP=2

# Every file under <source root> the built module depends on: compiled
# sources, discovered headers and CMake's configure inputs. A change that
# brings in a new file edits one of these or changes a CONFIGURE_DEPENDS glob
# (checked separately with the build's globs.cmake), so the list stays complete.
# Paths that are not files (phony and generated outputs) are skipped.
_manyforge_expression_binding_inputs() {
    local source_root=$1 build=$2
    {
        ninja -C "$build" -t inputs manyforge_headless_py
        ninja -C "$build" -t inputs build.ninja
        ninja -C "$build" -t deps | sed -n 's/^    //p'
    } | (cd "$build" && { xargs -r realpath -e -q -- || [ $? -eq 123 ]; }) \
        | sed -n "s|^${source_root}/||p" | LC_ALL=C sort -u
}

# Print the newest entry whose stamp matches and whose inputs are unchanged.
_manyforge_expression_binding_lookup() {
    local source_root=$1 cache=$2 stamp=$3 entry
    for entry in $(cd "$cache" && ls -1dt -- */ 2>/dev/null); do
        entry=${entry%/}
        [[ "$entry" != build && "$entry" != current && -f "$cache/$entry/inputs.sha256" ]] || continue
        [[ "$(cat "$cache/$entry/stamp")" == "$stamp" ]] || continue
        if (cd "$source_root" && sha256sum --status -c "$cache/$entry/inputs.sha256") \
            && ! cmake -P "$cache/$entry/globs.cmake" 2>&1 | grep -q 'GLOB mismatch'; then
            echo "$entry"
            return 0
        fi
    done
    return 1
}

# Copy the shared libraries the module needs and the consumer image lacks
# next to it (the module's RPATH is $ORIGIN).
_manyforge_expression_binding_bundle() {
    local module=$1 dest=$2 soname path
    ldd "$module" | awk '$2 == "=>" && $3 ~ /^\// {print $1, $3}' |
        while read -r soname path; do
            grep -qxF "$soname" /usr/local/share/manyforge-consumer-sonames \
                || cp -L "$path" "$dest/$soname"
        done
}

# Find or build the binding for <source root>; print the entry name.
#   manyforge_expression_binding_update <source root> <cache> <stamp> <parallel level>
manyforge_expression_binding_update() {
    local source_root=$1 cache=$2 stamp=$3 parallel=$4
    local build="$cache/build" entry tmp key log
    exec 9>"$cache/.lock"
    flock 9
    if ! entry=$(_manyforge_expression_binding_lookup "$source_root" "$cache" "$stamp"); then
        echo "building the expression engine binding for this Python (first use or C++ change)..." >&2
        if [[ "$(cat "$build/stamp" 2>/dev/null)" != "$stamp $source_root" ]]; then
            rm -rf "$build"
            mkdir -p "$build"
        fi
        log="$build/last-build.log"
        # No tests here: the consumer needs only the module.
        if ! { manyforge_expression_binding_configure "$source_root" "$build" Ninja \
                   -DBUILD_TESTING=OFF \
                   -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON -DCMAKE_INSTALL_RPATH='$ORIGIN' \
               && manyforge_expression_binding_build "$build" "$parallel"; } >"$log" 2>&1; then
            tail -n 40 "$log" >&2
            echo "expression engine binding build failed; full log: build/last-build.log in the cache directory" >&2
            return 1
        fi
        echo "$stamp $source_root" >"$build/stamp"
        tmp=$(mktemp -d "$cache/.new.XXXXXX")
        (cd "$source_root" && _manyforge_expression_binding_inputs "$source_root" "$build" \
            | xargs -r sha256sum --) >"$tmp/inputs.sha256"
        echo "$stamp" >"$tmp/stamp"
        cat "$build/CMakeFiles/VerifyGlobs.cmake" >"$tmp/globs.cmake" 2>/dev/null || :
        cp "$build"/manyforge_headless_py*.so "$tmp/"
        _manyforge_expression_binding_bundle "$tmp"/manyforge_headless_py*.so "$tmp"
        key=$(cat "$tmp/stamp" "$tmp/inputs.sha256" "$tmp/globs.cmake" | sha256sum | cut -c1-16)
        rm -rf "${cache:?}/$key"
        chmod 755 "$tmp"
        mv "$tmp" "$cache/$key"
        entry=$key
    fi
    touch "$cache/$entry"
    ln -sfn "$entry" "$cache/current.tmp"
    mv -T "$cache/current.tmp" "$cache/current"
    # Keep the newest entries; drop interrupted builds.
    (cd "$cache" && ls -1dt -- */ | sed 's|/$||' \
        | { grep -vxF -e build -e current -e "$entry" || :; } \
        | tail -n +"$MANYFORGE_EXPRESSION_BINDING_KEEP" | xargs -r rm -rf --)
    rm -rf "$cache"/.new.*
    echo "$entry"
}
