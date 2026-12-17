"""Reusable failure-injection contract. Supply a fixture backed by the adapter's own driver."""

from typing import Protocol


class Probe(Protocol):
    def inject(self, fault: str) -> None:
        """Arrange one deterministic fault at the peer."""

    def exchange(self, marker: str) -> tuple[str, str | None]:
        """Run to completion, returning the outcome and a distinguishable reply marker."""

    def sent(self) -> int:
        """Number of triggers that reached the device."""

    def late_reply(self, marker: str) -> None:
        """Release a delayed reply on the old connection."""

    def resynchronize(self) -> None:
        """Finish the documented recovery procedure."""


def check_adapter(probe: Probe) -> None:
    """Use a controlled test peer with a barrier before resynchronization."""
    assert probe.exchange("first") == ("completed", "first")
    before = probe.sent()
    probe.inject("no_connection")
    assert probe.exchange("refused") == ("not_performed", None)
    assert probe.sent() == before
    for fault in ("no_reply", "connection_dropped", "malformed", "rule_violated"):
        before = probe.sent()
        probe.inject(fault)
        assert probe.exchange("old") == ("effect_unknown", None)
        assert probe.sent() == before + 1
        assert probe.exchange("too_soon") == ("not_performed", None)
        assert probe.sent() == before + 1
        probe.late_reply("old")
        probe.resynchronize()
        assert probe.exchange("new") == ("completed", "new")
        assert probe.sent() == before + 2
