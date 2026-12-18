#!/bin/bash
# Source ROS and the ManyForge provider overlay, then run the command.
set -e
source "/opt/ros/${ROS_DISTRO}/setup.bash"
if [ -f /opt/manyforge/setup.bash ]; then
  source /opt/manyforge/setup.bash
fi
exec "$@"
