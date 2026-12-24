"""The mapper's reports against a real ros2_medkit fault manager.

Needs ROS, ros2_medkit_msgs and a running fault manager started with
ManyForge's configuration (medkit/fault_manager.yaml: confirm on the first
FAILED, heal on the first PASSED), for example in the medkit container:

    ros2 run ros2_medkit_fault_manager fault_manager_node --ros-args \
      -r __node:=fault_manager --params-file /opt/manyforge/medkit/fault_manager.yaml \
      -p storage_type:=memory

Skips with a reason otherwise.
"""

from __future__ import annotations

import uuid

import pytest

from manyforge_medkit_adapter.faults import ErrorCatalog, FaultMapper, open_manyforge_faults


def _shell(component_faults: dict[str, str], alarm_active: bool) -> dict:
    return {
        "component_state": [
            {"component_id": component, **({"fault": {"code": code, "since_ns": 1, "since_utc_ns": 1}} if code else {})}
            for component, code in component_faults.items()
        ],
        "alarms": {
            "truncated": False,
            "alarms": [
                {
                    "condition_id": "condition-0",
                    "activation_id": "activation-0",
                    "definition_id": "manyforge.runtime.previous_session_unclean",
                    "active": alarm_active,
                    "priority": "medium",
                    "title": "ManyForge did not close correctly last time",
                    "message": "itest",
                    "subject": {"subject_kind": "cell", "subject_id": "cell", "resource_ids": []},
                }
            ],
        },
    }


def test_mapper_reports_drive_the_real_fault_manager():
    rclpy = pytest.importorskip("rclpy")
    srv = pytest.importorskip("ros2_medkit_msgs.srv", reason="ros2_medkit_msgs not sourced in this lane")

    initialized_here = not rclpy.ok()
    if initialized_here:
        rclpy.init()
    node = rclpy.create_node(f"manyforge_medkit_itest_{uuid.uuid4().hex[:8]}")
    try:
        report_client = node.create_client(srv.ReportFault, "/fault_manager/report_fault")
        list_client = node.create_client(srv.ListFaults, "/fault_manager/list_faults")
        if not report_client.wait_for_service(timeout_sec=3.0):
            pytest.skip("no running fault manager (/fault_manager/report_fault)")

        def call(client, request):
            future = client.call_async(request)
            rclpy.spin_until_future_complete(node, future, timeout_sec=5.0)
            assert future.done()
            return future.result()

        def send(reports):
            for report in reports:
                request = srv.ReportFault.Request()
                request.fault_code = report.fault_code
                request.event_type = report.event_type
                request.severity = report.severity
                request.description = report.description
                request.source_id = report.source_id
                assert call(report_client, request).accepted

        def faults():
            request = srv.ListFaults.Request()
            request.statuses = ["PREFAILED", "CONFIRMED", "PREPASSED", "HEALED"]
            return {fault.fault_code: fault for fault in call(list_client, request).faults}

        suffix = uuid.uuid4().hex[:8]
        left, right = f"left_{suffix}", f"right_{suffix}"
        mapper = FaultMapper(ErrorCatalog({}))
        send(mapper.reconcile(_shell({left: None, right: None}, False), open_manyforge_faults(faults().values())))

        send(mapper.update(_shell({left: "controller_lost", right: "controller_lost"}, True)))
        current = faults()
        for component in (left, right):
            fault = current[f"manyforge.{component}.controller_lost"]
            assert fault.status == "CONFIRMED"
            assert list(fault.reporting_sources) == [component]
        # A medium alarm confirms on its first FAILED too (ManyForge's thresholds).
        alarm = current["manyforge._manyforge.manyforge.runtime.previous_session_unclean"]
        assert alarm.status == "CONFIRMED"

        # One PASSED heals.
        send(mapper.update(_shell({left: None, right: "controller_lost"}, False)))
        current = faults()
        assert current[f"manyforge.{left}.controller_lost"].status == "HEALED"
        assert current[f"manyforge.{right}.controller_lost"].status == "CONFIRMED"
        assert current["manyforge._manyforge.manyforge.runtime.previous_session_unclean"].status == "HEALED"

        # A bridge restart mid-fault: a fresh mapper reconciles.
        restarted = FaultMapper(ErrorCatalog({}))
        open_faults = [f for f in faults().values() if f.status != "HEALED"]
        send(restarted.reconcile(_shell({left: None, right: None}, False), open_manyforge_faults(open_faults)))
        assert faults()[f"manyforge.{right}.controller_lost"].status == "HEALED"
    finally:
        node.destroy_node()
        if initialized_here:
            rclpy.shutdown()
