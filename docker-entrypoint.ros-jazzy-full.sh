#!/bin/bash
set -e

# Keep bytecode caches out of the bind-mounted workspace: container
# processes run as root and root-owned __pycache__ dirs break host-side
# tooling. The prefix keeps the bytecode-cache speedup on a container path.
export PYTHONPYCACHEPREFIX="/tmp/manyforge-pycache"

ROS_DISTRO="${ROS_DISTRO:-lyrical}"
MANYFORGE_VENV="${MANYFORGE_VENV:-/opt/manyforge/venv}"

# ROS's ros_environment hook sets ROS_AUTOMATIC_DISCOVERY_RANGE=SUBNET when it
# is unset. Only the operator's own value counts as a manual discovery setting
# (scripts/lib/ros_discovery.py, OD-672): keep it, or its absence, across the
# setups below.
if [ -n "${ROS_AUTOMATIC_DISCOVERY_RANGE+set}" ]; then
    manyforge_operator_discovery_range="set:${ROS_AUTOMATIC_DISCOVERY_RANGE}"
else
    manyforge_operator_discovery_range=unset
fi

if [ -f "/opt/ros/${ROS_DISTRO}/setup.bash" ]; then
    # shellcheck disable=SC1090
    set +u
    source "/opt/ros/${ROS_DISTRO}/setup.bash"
    set -u
fi

if [ -f "/opt/manyforge/topic_based_ros2_control/install/setup.bash" ]; then
    # shellcheck disable=SC1091
    set +u
    source "/opt/manyforge/topic_based_ros2_control/install/setup.bash"
    set -u
fi

# Pinned ROS dependency overlays of the full Lyrical image: xArm driver, then
# the controller overlay (stock JTC 6.11.1) and the rmw_fastrtps 9.4.11 overlay
# last so that their packages take precedence. Local setups keep the order above
# unchanged.
for overlay in /opt/manyforge/xarm_ws/install /opt/manyforge/control_overlay /opt/manyforge/rmw_fastrtps_overlay; do
    if [ -f "${overlay}/local_setup.bash" ]; then
        # shellcheck disable=SC1090,SC1091
        set +u
        source "${overlay}/local_setup.bash"
        set -u
    fi
done

if [ -f "/opt/manyforge/xarm/install/setup.bash" ]; then
    # Optional dedicated real-Lite6 overlay. Simulation/full images do not
    # carry this path and retain their existing environment unchanged.
    # shellcheck disable=SC1091
    set +u
    source "/opt/manyforge/xarm/install/setup.bash"
    set -u
fi

if [ -d "$MANYFORGE_VENV" ]; then
    # shellcheck disable=SC1091
    set +u
    source "${MANYFORGE_VENV}/bin/activate"
    set -u
fi

if [ "${MANYFORGE_SOURCE_WORKSPACE_INSTALL:-OFF}" = "ON" ] &&
    [ -f "/workspace/install/setup.bash" ]; then
    # Explicit development escape hatch only. Canonical tests and launchers
    # use container-local or immutable-image-keyed build roots instead.
    # shellcheck disable=SC1091
    set +u
    source "/workspace/install/setup.bash"
    set -u
fi

export PYTHONPATH="/workspace/manyforge_ros:/workspace/manyforge_behavior:/workspace:${PYTHONPATH:-}"
export MANYFORGE_BUILD_DIR="${MANYFORGE_BUILD_DIR:-/tmp/manyforge-build}"

if [ -d "$MANYFORGE_BUILD_DIR" ] && [ ! -w "$MANYFORGE_BUILD_DIR" ]; then
    echo "Build root is not writable by $(whoami): $MANYFORGE_BUILD_DIR" >&2
    echo "Recreate the container with a writable build root; it is never deleted automatically." >&2
    exit 1
fi

# The first match ends the search (-quit), as `head -1` took it before.
PINOCCHIO_CMAKE_DIR=$(find "$MANYFORGE_VENV" /usr -name "pinocchioConfig.cmake" -printf '%h\n' -quit 2>/dev/null || true)
if [ -n "${PINOCCHIO_CMAKE_DIR:-}" ]; then
    PINOCCHIO_PREFIX=$(dirname "$(dirname "$(dirname "$PINOCCHIO_CMAKE_DIR")")")
    export CMAKE_PREFIX_PATH="/usr/local:${PINOCCHIO_PREFIX}:${CMAKE_PREFIX_PATH:-}"
    if [ -f "${PINOCCHIO_PREFIX}/include/boost/version.hpp" ]; then
        export BOOST_ROOT="${PINOCCHIO_PREFIX}"
        export BOOST_INCLUDEDIR="${PINOCCHIO_PREFIX}/include"
        export BOOST_LIBRARYDIR="${PINOCCHIO_PREFIX}/lib"
    fi
fi

PYBIND_BUILD="$MANYFORGE_BUILD_DIR/pybind"

if [ -d "$PYBIND_BUILD" ]; then
    export PYTHONPATH="$PYBIND_BUILD:${PYTHONPATH}"
fi

if [ "$manyforge_operator_discovery_range" = unset ]; then
    unset ROS_AUTOMATIC_DISCOVERY_RANGE
else
    export ROS_AUTOMATIC_DISCOVERY_RANGE="${manyforge_operator_discovery_range#set:}"
fi
unset manyforge_operator_discovery_range

exec "$@"
