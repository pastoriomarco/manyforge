#!/usr/bin/env bash
# Build the ros2_control execution product and its mechanical ROS overlay.
#
# This is deliberately narrower than a cell launcher: it neither starts a
# Manager nor touches Isaac.  The build roots are persistent so an Orin image
# can incrementally rebuild one frozen source batch and reuse the exact output
# for controller/runtime replacement tests.

set -euo pipefail

WORKSPACE="${WORKSPACE:-/workspace}"
ROS_DISTRO="${ROS_DISTRO:-lyrical}"
MANYFORGE_VENV="${MANYFORGE_VENV:-/opt/manyforge/venv}"
BUILD_ROOT="${MANYFORGE_ROS2_CONTROL_BUILD_ROOT:-${MANYFORGE_BUILD_DIR:-/tmp/manyforge-build}/isaac}"
ROBOPLAN_BUILD="${MANYFORGE_ROBOPLAN_BUILD_DIR:-${BUILD_ROOT}/roboplan}"
ROS_OVERLAY="${MANYFORGE_ISAAC_ROS_OVERLAY:-${BUILD_ROOT}/ros-overlay}"
BUILD_PARALLEL_LEVEL="${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}"
CMAKE_SOURCE="${WORKSPACE}/manyforge_roboplan"
TOPIC_INSTALL=/opt/manyforge/topic_based_ros2_control/install
DATA_OVERLAY=
BUILD_TARGETS=(manyforge_ros2_control_execution_host manyforge_roboplan_candidate_worker)
targets_selected=false
CMAKE_EXTRA_ARGS=()
OBJECT_SHARE=

usage() {
    cat <<'EOF'
Usage: build-ros2-control-runtime.sh [OPTIONS]
  --source-dir DIR     CMake entrypoint (default: WORKSPACE/manyforge_roboplan)
  --target TARGET      Build target; repeat for several (default: host + worker)
  --cmake-arg ENTRY    Extra configure cache entry -DNAME=VALUE; repeat for several
  --topic-install DIR  Pinned stock PickNik install (default: image install)
  --data-overlay DIR   Verified isolated data install root containing xarm_description
  --objects I/N        Compile share I of N of the tree's object files and stop:
                       nothing is linked or installed (needs the Ninja generator)
  --help              Show this help without sourcing ROS or configuring

BUILD_TESTING is selected by MANYFORGE_ROS2_CONTROL_BUILD_TESTING (ON/OFF).
The caller owns Docker/image selection, input verification and the global build lock.
This helper neither starts ROS processes nor runs tests.
EOF
}
while (( $# )); do
    case "$1" in
        --help) usage; exit 0 ;;
        --source-dir|--target|--cmake-arg|--topic-install|--data-overlay|--objects)
            if (( $# < 2 )) || [[ -z "$2" || "$2" == --* ]]; then
                printf 'Missing value for %s\n' "$1" >&2
                exit 2
            fi
            case "$1" in
                --source-dir) CMAKE_SOURCE=$2 ;;
                --topic-install) TOPIC_INSTALL=$2 ;;
                --data-overlay) DATA_OVERLAY=$2 ;;
                --objects)
                    if [[ ! "$2" =~ ^([1-9][0-9]*)/([1-9][0-9]*)$ ]] || (( BASH_REMATCH[1] > BASH_REMATCH[2] )); then
                        printf 'Invalid object share: %s (use I/N, 1 <= I <= N)\n' "$2" >&2
                        exit 2
                    fi
                    OBJECT_SHARE=$2
                    ;;
                --cmake-arg)
                    if [[ ! "$2" =~ ^-D[A-Za-z_][A-Za-z0-9_]*(:[A-Z]+)?= ]]; then
                        printf 'Invalid CMake cache entry: %s\n' "$2" >&2
                        exit 2
                    fi
                    CMAKE_EXTRA_ARGS+=("$2")
                    ;;
                --target)
                    if [[ ! "$2" =~ ^[a-zA-Z0-9_][a-zA-Z0-9_.+-]*$ ]]; then
                        printf 'Invalid build target: %s\n' "$2" >&2
                        exit 2
                    fi
                    if [[ "$targets_selected" == false ]]; then BUILD_TARGETS=(); fi
                    targets_selected=true
                    BUILD_TARGETS+=("$2")
                    ;;
            esac
            shift 2
            ;;
        *) printf 'Unknown option: %s\n' "$1" >&2; usage >&2; exit 2 ;;
    esac
done
case "${MANYFORGE_ROS2_CONTROL_BUILD_TYPE:-Release}" in
    Release|RelWithDebInfo|Debug) ;;
    *) printf 'MANYFORGE_ROS2_CONTROL_BUILD_TYPE must be Release, RelWithDebInfo, or Debug.\n' >&2; exit 2 ;;
esac
case "${MANYFORGE_ROS2_CONTROL_BUILD_TESTING:-OFF}" in
    ON|OFF) ;;
    *) printf 'MANYFORGE_ROS2_CONTROL_BUILD_TESTING must be ON or OFF.\n' >&2; exit 2 ;;
esac
if [[ ! "$BUILD_PARALLEL_LEVEL" =~ ^[1-9][0-9]*$ ]]; then
    printf 'CMAKE_BUILD_PARALLEL_LEVEL must be a positive integer.\n' >&2
    exit 2
fi

for required in \
    "${CMAKE_SOURCE}/CMakeLists.txt" \
    "${WORKSPACE}/manyforge_roboplan/CMakeLists.txt" \
    "${WORKSPACE}/manyforge_ros2_control_execution/CMakeLists.txt" \
    "${WORKSPACE}/manyforge_xarm_control/CMakeLists.txt" \
    "${WORKSPACE}/manyforge_isaac_adapter/CMakeLists.txt" \
    "${WORKSPACE}/manyforge_ros_bringup/package.xml"; do
    if [[ ! -f "${required}" ]]; then
        printf 'ros2_control source is incomplete: %s\n' "${required}" >&2
        exit 2
    fi
done
if [[ ! -w "$(dirname "${BUILD_ROOT}")" && ! -w "${BUILD_ROOT}" ]]; then
    printf 'ros2_control build root is not writable: %s\n' "${BUILD_ROOT}" >&2
    exit 2
fi

# Source identity only: a matching marker does not qualify runtime behavior.
if [[ ! -f "${TOPIC_INSTALL}/UPSTREAM_COMMIT" ]] || \
    [[ "$(<"${TOPIC_INSTALL}/UPSTREAM_COMMIT")" != "aa9f9ef9525a60f8becea322537dd1d6d1bf9123" ]]; then
    printf 'The selected PickNik topic_based_ros2_control install is missing or has the wrong source pin.\n' >&2
    exit 2
fi
if [[ -n "$DATA_OVERLAY" && ! -f "${DATA_OVERLAY}/setup.bash" ]]; then
    printf 'Data overlay setup is missing: %s\n' "$DATA_OVERLAY" >&2
    exit 2
fi

set +u
# shellcheck disable=SC1090
source "/opt/ros/${ROS_DISTRO}/setup.bash"
# shellcheck disable=SC1091
source "${TOPIC_INSTALL}/setup.bash"
if [[ -n "$DATA_OVERLAY" ]]; then
    # The caller supplies a previously verified data-only install, never vendor source.
    # shellcheck disable=SC1090
    source "${DATA_OVERLAY}/setup.bash"
fi
COLCON=(colcon)
if [[ -d "${MANYFORGE_VENV}" ]]; then
    # shellcheck disable=SC1091
    source "${MANYFORGE_VENV}/bin/activate"
    # Run colcon under the venv's Python: --symlink-install takes the
    # installed Python scripts' shebang from the Python running colcon, and
    # those scripts need venv-only modules (fastapi).
    COLCON=("${MANYFORGE_VENV}/bin/python3" -m colcon)
fi
set -u

# Bind the selected package to the image install whose source marker was checked.
topic_based_prefix=$(ros2 pkg prefix topic_based_ros2_control)
if [[ "${topic_based_prefix}" != "$TOPIC_INSTALL" ]]; then
    printf 'Isaac requires the selected PickNik image install; actual prefix=%s\n' "${topic_based_prefix}" >&2
    exit 2
fi
if [[ -n "$DATA_OVERLAY" ]]; then
    data_prefix=$(ros2 pkg prefix xarm_description)
    if [[ "$data_prefix" != "${DATA_OVERLAY}/xarm_description" ]]; then
        printf 'Selected xarm_description does not match the verified data overlay: %s\n' "$data_prefix" >&2
        exit 2
    fi
fi

PINOCCHIO_CMAKE_DIR=$(
    find "${MANYFORGE_VENV}" /usr -name pinocchioConfig.cmake \
        -printf '%h\n' 2>/dev/null | head -1 || true
)
if [[ -z "${PINOCCHIO_CMAKE_DIR}" ]]; then
    printf 'pinocchioConfig.cmake not found; cannot build the ros2_control runtime.\n' >&2
    exit 2
fi
PINOCCHIO_PREFIX=$(dirname "$(dirname "$(dirname "${PINOCCHIO_CMAKE_DIR}")")")
export CMAKE_PREFIX_PATH="${TOPIC_INSTALL}:/usr/local:${PINOCCHIO_PREFIX}:${CMAKE_PREFIX_PATH:-}"

mkdir -p "${ROBOPLAN_BUILD}" "${ROS_OVERLAY}"
# --symlink-install leaves a link to every source file in the build tree; a
# file deleted from the source since the last build leaves a dangling link
# that stops the next incremental build. Build output only, never source.
find "${ROS_OVERLAY}/build" -xtype l -delete 2>/dev/null || true

# The ROS prefix path without cmeel's Boost/TinyXML stack, for the ament-only
# overlay packages.
ros_prefix_path() {
    local result= entry saved_ifs=${IFS}
    IFS=:
    for entry in ${CMAKE_PREFIX_PATH:-}; do
        case "${entry}" in
            */cmeel.prefix) ;;
            *) result="${result:+${result}:}${entry}" ;;
        esac
    done
    IFS=${saved_ifs}
    printf '%s' "${result}"
}

# The I/O bank and perception messages first: the ros_io_bank and perception
# adapter families (and the Mock perception provider) link them, and the
# overlay below carries them for sim_plc and at run time.
CMAKE_PREFIX_PATH="$(ros_prefix_path)" "${COLCON[@]}" --log-base "${ROS_OVERLAY}/log" build \
    --base-paths "${WORKSPACE}/manyforge_io_interfaces" "${WORKSPACE}/manyforge_data_interfaces" \
        "${WORKSPACE}/manyforge_perception_interfaces" \
    --build-base "${ROS_OVERLAY}/build" \
    --install-base "${ROS_OVERLAY}/install" \
    --symlink-install \
    --packages-select manyforge_io_interfaces manyforge_data_interfaces manyforge_perception_interfaces \
    --cmake-args -DBUILD_TESTING=OFF
# Source the overlay as the workbench does before it starts the host, and as
# the image entrypoint sources the xArm and control overlays: the configured
# tree's tests inherit this environment (their LD_LIBRARY_PATH), so the host
# they start loads the ros_io_bank family's message libraries.
set +u
# shellcheck disable=SC1091
source "${ROS_OVERLAY}/install/local_setup.bash"
set -u
export CMAKE_PREFIX_PATH="${ROS_OVERLAY}/install/manyforge_io_interfaces:${ROS_OVERLAY}/install/manyforge_data_interfaces:${ROS_OVERLAY}/install/manyforge_perception_interfaces:${CMAKE_PREFIX_PATH}"
CMAKE_GENERATOR_ARGS=()
if [[ -n "${CMAKE_GENERATOR:-}" ]]; then
    CMAKE_GENERATOR_ARGS=(-G "$CMAKE_GENERATOR")
fi
cmake -S "${CMAKE_SOURCE}" -B "${ROBOPLAN_BUILD}" "${CMAKE_GENERATOR_ARGS[@]}" \
    -DCMAKE_BUILD_TYPE="${MANYFORGE_ROS2_CONTROL_BUILD_TYPE:-Release}" \
    -DBUILD_TESTING="${MANYFORGE_ROS2_CONTROL_BUILD_TESTING:-OFF}" \
    -DMANYFORGE_BUILD_ROS2_CONTROL_RUNTIME=ON \
    "${CMAKE_EXTRA_ARGS[@]}"
if [[ -n "$OBJECT_SHARE" ]]; then
    # What the suites build: this tree, and the Program engine and Manager binding
    # of the e2e suites' own tree. Every N-th object file, so the heavy neighbours
    # of one target spread out.
    object_list=$(ninja -C "$ROBOPLAN_BUILD" -t inputs all \
            manyforge_program_engine manyforge_headless_py | grep '\.o$' | LC_ALL=C sort -u |
        awk -v share="$OBJECT_SHARE" 'BEGIN { split(share, s, "/") } (NR - 1) % s[2] == s[1] - 1')
    if [[ -z "$object_list" ]]; then
        printf 'No object files in share %s of %s\n' "$OBJECT_SHARE" "$ROBOPLAN_BUILD" >&2
        exit 2
    fi
    mapfile -t objects <<<"$object_list"
    printf 'Compiling object share %s: %s files\n' "$OBJECT_SHARE" "${#objects[@]}"
    ninja -C "$ROBOPLAN_BUILD" -j "$BUILD_PARALLEL_LEVEL" -k 0 "${objects[@]}"
    exit 0
fi
BUILD_KEEP_GOING_ARGS=()
if [[ "${MANYFORGE_ROS2_CONTROL_BUILD_KEEP_GOING:-OFF}" == ON ]]; then
    configured_generator=$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' "${ROBOPLAN_BUILD}/CMakeCache.txt")
    case "$configured_generator" in
        Ninja) BUILD_KEEP_GOING_ARGS=(-- -k 0) ;;
        "Unix Makefiles") BUILD_KEEP_GOING_ARGS=(-- -k) ;;
    esac
fi
cmake --build "${ROBOPLAN_BUILD}" \
    --target "${BUILD_TARGETS[@]}" \
    --parallel "${BUILD_PARALLEL_LEVEL}" "${BUILD_KEEP_GOING_ARGS[@]}"

# Keep cmeel's Boost/TinyXML stack out of the ament-only overlay.  The C++
# runtime above consumes the qualified RoboPlan prefix; the ROS overlay below
# must resolve the selected ROS distro's ABI-compatible dependency set.
CMAKE_PREFIX_PATH=$(ros_prefix_path)
export CMAKE_PREFIX_PATH
unset BOOST_ROOT BOOST_INCLUDEDIR BOOST_LIBRARYDIR

ROS_OVERLAY_BASE_PATHS=(
    "${WORKSPACE}/manyforge_perception_interfaces"
    "${WORKSPACE}/manyforge_io_interfaces"
    "${WORKSPACE}/manyforge_data_interfaces"
    "${WORKSPACE}/manyforge_ros_bringup"
)
ROS_OVERLAY_PACKAGES=(manyforge_perception_interfaces manyforge_io_interfaces manyforge_data_interfaces manyforge_ros_bringup)

"${COLCON[@]}" --log-base "${ROS_OVERLAY}/log" build \
    --base-paths "${ROS_OVERLAY_BASE_PATHS[@]}" \
    --build-base "${ROS_OVERLAY}/build" \
    --install-base "${ROS_OVERLAY}/install" \
    --symlink-install \
    --packages-select "${ROS_OVERLAY_PACKAGES[@]}" \
    --cmake-args \
        -DBUILD_TESTING="${MANYFORGE_ROS2_CONTROL_BUILD_TESTING:-OFF}"

for target in "${BUILD_TARGETS[@]}"; do
    case "$target" in
        all)
            test -x "${ROBOPLAN_BUILD}/manyforge_ros2_control_execution_host"
            test -x "${ROBOPLAN_BUILD}/manyforge_roboplan_candidate_worker"
            ;;
        manyforge_ros2_control_execution_host|manyforge_roboplan_candidate_worker|\
        manyforge_ros2_control_execution_host_pick_place_planning_fixture)
            test -x "${ROBOPLAN_BUILD}/${target}"
            ;;
        manyforge_ros2_control_execution_host_projection_fixture)
            # Package-local and integration entrypoints keep this fixture in
            # their own directory; its basename is the real ROS host name.
            test -x "${ROBOPLAN_BUILD}/ros_projection_host_fixture/manyforge_ros2_control_execution_host" ||
                test -x "${ROBOPLAN_BUILD}/roboplan/ros_projection_host_fixture/manyforge_ros2_control_execution_host"
            ;;
    esac
done
test -f "${ROS_OVERLAY}/install/setup.bash"

printf 'ROS build complete: graph=%s targets=%s overlay=%s\n' \
    "${ROBOPLAN_BUILD}" "${BUILD_TARGETS[*]}" \
    "${ROS_OVERLAY}/install"
