#!/bin/bash
# The optional medkit container: fault manager, gateway and ManyForge's
# bridge, outside ManyForge's core and execution path. The bridge runs the
# gateway as its child and starts it again when the applied cell changed. The
# container ends when any of the three ends; its restart policy starts it
# again and the bridge reconciles on connect.
set -eo pipefail

# shellcheck disable=SC1090,SC1091
source "/opt/ros/${ROS_DISTRO}/setup.bash"
# shellcheck disable=SC1091
source "${COLCON_WS}/install/setup.bash"

# Join the cell's ROS discovery scope via the generated client environment.
# Assignment values are quoted before the shell reads them.
discovery=/tmp/manyforge-discovery/environment.json
if [[ ! -r "$discovery" ]]; then
  echo "ManyForge's generated ROS discovery environment is unavailable at $discovery." >&2
  exit 78
fi
variables=$(python3 - "$discovery" <<'PYTHON'
import json, shlex, sys
from pathlib import Path

variables = json.loads(Path(sys.argv[1]).read_text())
if not variables:
    print('{"code":"medkit_manual_discovery_unsupported"}', file=sys.stderr)
    sys.exit(78)
for name, value in variables.items():
    print(f"export {name}={shlex.quote(value)}")
PYTHON
)
eval "$variables"

manifest=${MANYFORGE_MEDKIT_MANIFEST:-/var/lib/manyforge-medkit/manifest.yaml}
export MANYFORGE_MEDKIT_MANIFEST=$manifest
if [[ ! -f "$manifest" ]]; then
  # Until the bridge has read the applied cell.
  printf '%s\n' '{"manifest_version": "1.0", "metadata": {"name": "manyforge", "version": "0", "description": "Waiting for the applied cell"}, "areas": [], "components": [], "apps": []}' > "$manifest"
fi
# The gateway refuses every write: authentication is on and no client exists.
# It still wants a signing secret, a new one for this start.
secret=$(od -An -N32 -tx1 /dev/urandom | tr -d ' \n')

ros2 run ros2_medkit_fault_manager fault_manager_node --ros-args \
  -r __node:=fault_manager --params-file /opt/manyforge/medkit/fault_manager.yaml &
# The executable itself, not `ros2 run`: the bridge signals this process.
gateway=$(ros2 pkg prefix ros2_medkit_gateway)/lib/ros2_medkit_gateway/gateway_node
PYTHONPATH="/opt/manyforge${PYTHONPATH:+:$PYTHONPATH}" python3 -m manyforge_medkit_adapter.adapter -- \
  "$gateway" --ros-args \
  --params-file /opt/manyforge/medkit/gateway.yaml \
  -p "server.host:=${MANYFORGE_MEDKIT_GATEWAY_HOST:-127.0.0.1}" \
  -p "server.port:=${MANYFORGE_MEDKIT_GATEWAY_PORT:-8080}" \
  -p "discovery.manifest_path:=$manifest" \
  -p "auth.jwt_secret:=$secret" &
wait -n
