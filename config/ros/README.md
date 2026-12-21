# ROS Environment Profiles

The ManyForge cell needs none of these: the site settings' `ros` section
chooses its middleware, domain and discovery. The default is plain ROS
(every machine on the subnet with the same middleware and domain, nothing to
set); a cell restricted with `listed_hosts` writes a peer kit for each listed
machine (Isaac Sim, a perception PC) to source there
([ROS middleware and discovery](../../docs/operations/DEVELOPMENT_WORKBENCH.md#ros-and-dds)).

Never source a profile below in the shell that starts ManyForge: its
variables would switch the cell to manual discovery (the start-up line and the
GUI badge then show "manual").

## `isaac_lite6_trocar_foundationpose.env.sh`: Isaac ROS perception container

For the Isaac ROS 4.4 YOLOv8/FoundationPose container that runs on the
ManyForge host (Jetson) beside a cell restricted with `listed_hosts`, in the
[Isaac Lite6 trocar workflow](../../docs/operations/ISAAC_LITE6_TROCAR_FOUNDATIONPOSE.md).
Override the host addresses before sourcing:

```bash
export MANYFORGE_THOR_IP=<jetson-ip>            # default 192.168.1.136
export MANYFORGE_ISAAC_SIM_IP=<isaac-sim-ip>    # default 192.168.1.132
MANYFORGE_ROOT="${MANYFORGE_ROOT:-${HOME}/workspaces/dev_ws/src/manyforge}"
source "${MANYFORGE_ROOT}/config/ros/isaac_lite6_trocar_foundationpose.env.sh"
```

It unsets stale Fast DDS discovery-server/profile and Cyclone DDS inputs and
sets `ROS_DOMAIN_ID=0`, Fast DDS, `ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST`
and `ROS_STATIC_PEERS=<jetson>;<isaac-sim>`, overwriting what the shell had.
The domain and middleware must match the cell's `ros.domain_id` and
`ros.middleware`; change them with `MANYFORGE_ROS_DOMAIN_ID` and
`MANYFORGE_RMW_IMPLEMENTATION`.
