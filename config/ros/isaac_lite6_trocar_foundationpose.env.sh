# shellcheck shell=bash
#
# For the Isaac ROS 4.4 perception container of the Isaac Lite6 trocar
# FoundationPose workflow, on the ManyForge host (a ROS process ManyForge does
# not start), when the cell is restricted with ros.discovery listed_hosts.
# With the default plain ROS discovery it is not needed. Source it in every
# shell of that container:
#
#   source "${MANYFORGE_ROOT}/config/ros/isaac_lite6_trocar_foundationpose.env.sh"
#
# Not for the other machines: the ManyForge cell takes its ROS settings from
# the site file (ros.discovery listed_hosts with the Isaac Sim host), and the
# Isaac Sim machine sources the peer kit the cell writes for it
# (docs/operations/DEVELOPMENT_WORKBENCH.md, "ROS middleware and discovery").
# Never source it in the shell that starts ManyForge: its variables would
# switch the cell to manual discovery (the start-up line and the GUI badge
# then show "manual").
#
# Override the host IPs before sourcing when the topology changes:
#
#   export MANYFORGE_THOR_IP=192.168.1.136
#   export MANYFORGE_ISAAC_SIM_IP=192.168.1.132
#   source .../isaac_lite6_trocar_foundationpose.env.sh
#
# The domain and middleware must be the cell's (site file ros.domain_id and
# ros.middleware, Fast DDS here):
#
#   export MANYFORGE_ROS_DOMAIN_ID=7

unset FASTRTPS_DEFAULT_PROFILES_FILE
unset FASTDDS_DEFAULT_PROFILES_FILE
unset ROS_DISCOVERY_SERVER
unset ROS_SUPER_CLIENT
unset CYCLONEDDS_URI

export MANYFORGE_THOR_IP="${MANYFORGE_THOR_IP:-192.168.1.136}"
export MANYFORGE_ISAAC_SIM_IP="${MANYFORGE_ISAAC_SIM_IP:-192.168.1.132}"

export ROS_DOMAIN_ID="${MANYFORGE_ROS_DOMAIN_ID:-0}"
export RMW_IMPLEMENTATION="${MANYFORGE_RMW_IMPLEMENTATION:-rmw_fastrtps_cpp}"
export ROS_AUTOMATIC_DISCOVERY_RANGE="${MANYFORGE_ROS_AUTOMATIC_DISCOVERY_RANGE:-LOCALHOST}"
export ROS_STATIC_PEERS="${MANYFORGE_ROS_STATIC_PEERS:-${MANYFORGE_THOR_IP};${MANYFORGE_ISAAC_SIM_IP}}"

return 0 2>/dev/null || true
