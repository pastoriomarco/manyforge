#!/usr/bin/env python3
"""A complete external adapter for the example's in-memory echo device."""

from pathlib import Path

import rclpy
import yaml
from rclpy.action import ActionServer, CancelResponse, GoalResponse
from rclpy.node import Node
from rclpy.qos import DurabilityPolicy, QoSProfile
from rosidl_runtime_py.set_message import set_message_fields

from manyforge_data_interfaces.action import ExchangeData
from manyforge_data_interfaces.msg import DataError, DataValue, DeviceDescription

from device import Driver, LocalDevice


def published_description() -> DeviceDescription:
    doc = yaml.safe_load(Path(__file__).with_name("description.yaml").read_text())
    doc["interface_version"] = doc.pop("interface")
    message = DeviceDescription()
    set_message_fields(message, doc)
    return message


class Echo(Node):
    def __init__(self):
        super().__init__("echo_adapter")
        self.driver = Driver(LocalDevice())
        description = published_description()
        self.operation = description.operations[0]
        self.publisher = self.create_publisher(
            DeviceDescription, "description",
            QoSProfile(depth=1, durability=DurabilityPolicy.TRANSIENT_LOCAL),
        )
        self.server = ActionServer(
            self, ExchangeData, "exchange_data", execute_callback=self.exchange,
            goal_callback=self.accept, cancel_callback=lambda _: CancelResponse.REJECT,
        )
        self.publisher.publish(description)

    def accept(self, goal):
        field = self.operation.inputs[0]
        if goal.operation != self.operation.name or len(goal.inputs) != 1:
            return GoalResponse.REJECT
        row = goal.inputs[0]
        if row.key != field.key or row.type != DataValue.STRING or len(row.string_value) > field.max_length:
            return GoalResponse.REJECT
        return GoalResponse.ACCEPT

    def exchange(self, handle):
        handle.publish_feedback(ExchangeData.Feedback(phase=ExchangeData.Feedback.RUNNING))
        answer = self.driver.exchange(handle.request.inputs[0].string_value)
        result = ExchangeData.Result(outcome=getattr(ExchangeData.Result, answer.outcome.upper()))
        if answer.outcome == "completed":
            result.outputs = [DataValue(key=self.operation.outputs[0].key, type=DataValue.STRING,
                                        string_value=answer.text)]
        else:
            result.error = DataError(code=answer.code, reason=answer.reason)
            if answer.outcome == "effect_unknown":
                self.driver.resynchronize()
        handle.succeed()
        return result


def main():
    with rclpy.init():
        node = Echo()
        try:
            rclpy.spin(node)
        finally:
            node.server.destroy()
            node.destroy_node()


if __name__ == "__main__":
    main()
