"""Faults are injected below the real example driver. The adapter's ROS node needs no test switches."""

from pathlib import Path

import yaml

from conformance import check_adapter
from device import Driver


class ControlledPeer:
    def __init__(self):
        self.driver = Driver(self)
        self.fault = None
        self.count = 0
        self.late = None
        self.operation = yaml.safe_load(Path(__file__).with_name("description.yaml").read_text())["operations"][0]

    def inject(self, fault):
        self.fault = fault

    def connected(self):
        if self.fault == "no_connection":
            self.fault = None
            return False
        return True

    def echo(self, text):
        self.count += 1
        fault, self.fault = self.fault, None
        if fault == "no_reply":
            raise TimeoutError
        if fault == "connection_dropped":
            raise ConnectionError
        if fault == "malformed":
            return None
        if fault == "rule_violated":
            return "wrong"
        return self.late or text

    def exchange(self, marker):
        expected = "device_resynchronizing" if self.driver.uncertain else self.fault
        reply = self.driver.exchange(marker)
        if expected is not None:
            assert reply.reason == expected
            declaration = next(e for e in self.operation["errors"] if e["code"] == reply.code)
            assert reply.reason in declaration["reasons"]
            assert reply.outcome == declaration["outcome"]
        return reply.outcome, reply.text

    def sent(self):
        return self.count

    def late_reply(self, marker):
        self.late = marker

    def discard_session(self):
        self.late = None

    def resynchronize(self):
        self.driver.resynchronize()


def test_echo_driver():
    check_adapter(ControlledPeer())
