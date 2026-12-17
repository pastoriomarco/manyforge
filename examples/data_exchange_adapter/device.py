"""The example's synchronous in-memory peer and ROS-independent driver."""

from dataclasses import dataclass
from typing import Protocol


@dataclass(frozen=True)
class Reply:
    outcome: str
    text: str | None = None
    code: str = ""
    reason: str = ""


class Device(Protocol):
    def connected(self) -> bool: ...
    def echo(self, text: str) -> str: ...
    def discard_session(self) -> None: ...


class LocalDevice:
    """No network or asynchronous work. A call returns the supplied text."""

    def connected(self) -> bool:
        return True

    def echo(self, text: str) -> str:
        return text

    def discard_session(self) -> None:
        pass


class Driver:
    def __init__(self, device: Device):
        self.device = device
        self.uncertain = False

    def exchange(self, text: str) -> Reply:
        if self.uncertain:
            return Reply("not_performed", code="echo_unavailable", reason="device_resynchronizing")
        if not self.device.connected():
            return Reply("not_performed", code="echo_unavailable", reason="no_connection")
        try:
            answer = self.device.echo(text)
        except ConnectionError:
            reason = "connection_dropped"
        except TimeoutError:
            reason = "no_reply"
        else:
            if not isinstance(answer, str):
                reason = "malformed"
            elif answer != text:
                reason = "rule_violated"
            else:
                return Reply("completed", answer)
        self.uncertain = True
        return Reply("effect_unknown", code="echo_uncertain", reason=reason)

    def resynchronize(self) -> None:
        """The peer must guarantee the old session cannot deliver another reply."""
        self.device.discard_session()
        self.uncertain = False
