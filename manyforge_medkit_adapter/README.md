# manyforge_medkit_adapter

ManyForge's bridge to [ros2_medkit](https://github.com/selfpatch/ros2_medkit).
It runs in the optional medkit container (`Dockerfile.medkit`, compose
profile `medkit`), outside ManyForge's core and execution path, and follows
ManyForge's control WebSocket read-only. One-way: nothing from medkit
reaches ManyForge.

| Module | Role |
| --- | --- |
| `faults` | Stateless mapper from the control stream to `ReportFault`: raised = FAILED, cleared = PASSED; component faults CRITICAL, alarms by catalog priority; reconciliation against `ListFaults` on connect |
| `manifest` | The gateway's entity manifest, generated from the applied cell |
| `gateway` | The gateway's process: started by the bridge, and started again when the manifest changed |
| `topics` | Per-entity latched configuration topics and on-change state topics, built only while subscribed |
| `stream` | The read-only control WebSocket client |
| `ids` | medkit entity ids, ROS topic tokens and entity-scoped fault codes |
| `adapter` | The process: `python3 -m manyforge_medkit_adapter.adapter` |
| `medkit/` | The container's entrypoint and the gateway and fault manager configuration |

Only `faults`, `manifest`, `gateway`, `topics`, `stream` and `ids` are
imported by the hermetic tests; `adapter` needs rclpy and `ros2_medkit_msgs`.

Operation: [`docs/operations/ROS2_MEDKIT.md`](../docs/operations/ROS2_MEDKIT.md).
