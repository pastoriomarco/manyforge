#!/bin/bash
# The optional medkit container: fault manager, gateway and ManyForge's
# bridge, outside ManyForge's core and execution path. The container ends
# when any of the three ends; its restart policy starts it again and the
# bridge reconciles on connect.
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
# Secrets for this start only. The bridge is the gateway's one client, with the
# deployer role: the manifest reload, nothing else.
secret=$(od -An -N32 -tx1 /dev/urandom | tr -d ' \n')
bridge_secret=$(od -An -N32 -tx1 /dev/urandom | tr -d ' \n')
gateway_host=${MANYFORGE_MEDKIT_GATEWAY_HOST:-127.0.0.1}
gateway_port=${MANYFORGE_MEDKIT_GATEWAY_PORT:-8080}
case "$gateway_host" in
  0.0.0.0 | ::) bridge_gateway_host=127.0.0.1 ;;
  *) bridge_gateway_host=$gateway_host ;;
esac
gateway_url="http://$bridge_gateway_host:$gateway_port"

ros2 run ros2_medkit_fault_manager fault_manager_node --ros-args \
  -r __node:=fault_manager --params-file /opt/manyforge/medkit/fault_manager.yaml &
fault_manager_pid=$!
ros2 run ros2_medkit_gateway gateway_node --ros-args \
  --params-file /opt/manyforge/medkit/gateway.yaml \
  -p "server.host:=$gateway_host" \
  -p "server.port:=$gateway_port" \
  -p "discovery.manifest_path:=$manifest" \
  -p "auth.jwt_secret:=$secret" \
  -p "auth.clients:=[\"manyforge-bridge:$bridge_secret:deployer\"]" &
gateway_pid=$!

# The bridge starts once the gateway answers, so its first manifest reload
# reaches it. No time limit: the wait ends when the gateway answers, or when
# the gateway or the fault manager exits, which ends the container.
until curl -fsS -o /dev/null --max-time 5 "$gateway_url/api/v1/health" 2>/dev/null; do
  for pid in "$fault_manager_pid" "$gateway_pid"; do
    if ! kill -0 "$pid" 2>/dev/null; then
      status=0
      wait "$pid" || status=$?
      echo "medkit process $pid exited ($status) before the gateway answered" >&2
      exit "$status"
    fi
  done
  sleep 0.2
done

MANYFORGE_MEDKIT_GATEWAY_URL=$gateway_url \
  MANYFORGE_MEDKIT_GATEWAY_CLIENT_ID=manyforge-bridge \
  MANYFORGE_MEDKIT_GATEWAY_CLIENT_SECRET=$bridge_secret \
  PYTHONPATH=/opt/manyforge python3 -m manyforge_medkit_adapter.adapter &
wait -n
