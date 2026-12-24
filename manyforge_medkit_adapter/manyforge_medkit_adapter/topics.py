"""Per-entity configuration and state topics (OD-559 (3)).

Each frame is canonical JSON with a schema id, carried in
``std_msgs/msg/String``. Configuration topics are latched (transient local)
and written at Apply. State topics are written on change, and a frame is
built only while the topic has a subscriber: with none, nothing is built and
``frames_built`` stays 0. The topic set, and so the capacity, is fixed at
each configuration (Apply).

ROS is behind the ``PublisherFactory`` seam, so this module runs without
rclpy.
"""

from __future__ import annotations

import json
from typing import Any, Callable, Final, Mapping, Protocol

from .ids import topic_token

TOPIC_ROOT: Final = "/manyforge"
CELL_CONFIGURATION_SCHEMA: Final = "manyforge.medkit_cell_configuration.v1"
CELL_STATE_SCHEMA: Final = "manyforge.medkit_cell_state.v1"
COMPONENT_CONFIGURATION_SCHEMA: Final = "manyforge.medkit_component_configuration.v1"
COMPONENT_STATE_SCHEMA: Final = "manyforge.medkit_component_state.v1"
PROCESS_CONFIGURATION_SCHEMA: Final = "manyforge.medkit_process_configuration.v1"
PROCESS_STATE_SCHEMA: Final = "manyforge.medkit_process_state.v1"

# Fields that move on every read without a change of meaning (as the
# control stream's own change keys drop them).
_AGE_FIELDS: Final = frozenset({"age_ns", "observed_at_ns"})
_PROCESS_INFO_FIELDS: Final = frozenset(
    {"process_observation_sequence", "source_report_sequence", "report_age_ns"}
)


def canonical_json(value: Any) -> str:
    return json.dumps(
        value, allow_nan=False, ensure_ascii=False, separators=(",", ":"), sort_keys=True
    )


def _without_ages(value: Any) -> Any:
    if isinstance(value, dict):
        return {k: _without_ages(v) for k, v in value.items() if k not in _AGE_FIELDS}
    if isinstance(value, list):
        return [_without_ages(v) for v in value]
    return value


class Publisher(Protocol):
    def get_subscription_count(self) -> int: ...

    def publish(self, text: str) -> None: ...


class PublisherFactory(Protocol):
    def create(self, topic: str, *, latched: bool) -> Publisher: ...

    def destroy(self, publisher: Publisher) -> None: ...


class _StateTopic:
    """One state topic: publishes a changed value while subscribed."""

    __slots__ = ("publisher", "last")

    def __init__(self, publisher: Publisher) -> None:
        self.publisher = publisher
        # The value last published; forgotten while nobody listens, so the
        # next subscriber gets the next change of any entity.
        self.last: Any = None


class EntityTopics:
    def __init__(self, factory: PublisherFactory) -> None:
        self._factory = factory
        self._configuration: dict[str, Publisher] = {}
        self._state: dict[str, _StateTopic] = {}
        self.frames_built = 0

    def configure(self, graph: Mapping[str, Any]) -> None:
        """At Apply: one latched configuration topic and one state topic per
        entity of the applied cell, each configuration written once."""

        cell_graph = graph["cell_graph"]
        cell = cell_graph["cell_id"]
        revision = graph["graph_revision"]
        configurations: dict[str, str] = {
            f"{TOPIC_ROOT}/cell/configuration": canonical_json(
                {
                    "schema_version": CELL_CONFIGURATION_SCHEMA,
                    "cell_id": cell,
                    "graph_revision": revision,
                    "retained_bundle_id": graph["retained_bundle_id"],
                    "cell_graph": cell_graph,
                }
            )
        }
        state_topics = [f"{TOPIC_ROOT}/cell/state"]
        for row in cell_graph["controllable_components"]:
            base = f"{TOPIC_ROOT}/components/{topic_token(row['controllable_component_id'])}"
            configurations[f"{base}/configuration"] = canonical_json(
                {
                    "schema_version": COMPONENT_CONFIGURATION_SCHEMA,
                    "component_id": row["controllable_component_id"],
                    "graph_revision": revision,
                    "configuration": row,
                }
            )
            state_topics.append(f"{base}/state")
        for row in cell_graph["runtime_units"]:
            base = f"{TOPIC_ROOT}/processes/{topic_token(row['runtime_unit_id'])}"
            configurations[f"{base}/configuration"] = canonical_json(
                {
                    "schema_version": PROCESS_CONFIGURATION_SCHEMA,
                    "runtime_unit_id": row["runtime_unit_id"],
                    "graph_revision": revision,
                    "configuration": row,
                }
            )
            state_topics.append(f"{base}/state")

        for topic in set(self._configuration) - set(configurations):
            self._factory.destroy(self._configuration.pop(topic))
        for topic in set(self._state) - set(state_topics):
            self._factory.destroy(self._state.pop(topic).publisher)
        for topic, text in configurations.items():
            if topic not in self._configuration:
                self._configuration[topic] = self._factory.create(topic, latched=True)
            self._configuration[topic].publish(text)
        for topic in state_topics:
            if topic not in self._state:
                self._state[topic] = _StateTopic(self._factory.create(topic, latched=False))

    def _publish_state(self, topic: str, build: Callable[[], tuple[Any, str]]) -> None:
        state = self._state.get(topic)
        if state is None:
            return
        if state.publisher.get_subscription_count() == 0:
            state.last = None
            return
        value, text = build()
        if value == state.last:
            return
        state.last = value
        self.frames_built += 1
        state.publisher.publish(text)

    def update(self, shell: Mapping[str, Any]) -> None:
        """Publish each subscribed entity whose state changed."""

        cell_id = _cell_id(shell)
        if cell_id is not None and shell.get("cell_latch") is not None:

            def cell_frame() -> tuple[Any, str]:
                value = _without_ages(
                    {"cell_latch": shell["cell_latch"], "run_readiness": shell["run_readiness"]}
                )
                return value, canonical_json(
                    {"schema_version": CELL_STATE_SCHEMA, "cell_id": cell_id, **value}
                )

            self._publish_state(f"{TOPIC_ROOT}/cell/state", cell_frame)
        for row in shell.get("component_state") or ():
            component = row["component_id"]

            def component_frame(row: Mapping[str, Any] = row) -> tuple[Any, str]:
                value = _without_ages(row)
                return value, canonical_json(
                    {
                        "schema_version": COMPONENT_STATE_SCHEMA,
                        "component_id": row["component_id"],
                        "state": value,
                    }
                )

            self._publish_state(
                f"{TOPIC_ROOT}/components/{topic_token(component)}/state", component_frame
            )
        for row in _observed_units(shell):

            def process_frame(row: Mapping[str, Any] = row) -> tuple[Any, str]:
                value = {k: v for k, v in row.items() if k not in _PROCESS_INFO_FIELDS}
                return value, canonical_json(
                    {
                        "schema_version": PROCESS_STATE_SCHEMA,
                        "runtime_unit_id": row["runtime_unit_id"],
                        "state": value,
                    }
                )

            self._publish_state(
                f"{TOPIC_ROOT}/processes/{topic_token(row['runtime_unit_id'])}/state",
                process_frame,
            )


def _manager_payload(shell: Mapping[str, Any]) -> Mapping[str, Any] | None:
    section = shell["runtime"]["sections"].get("manager") or {}
    payload = section.get("payload")
    return payload if isinstance(payload, dict) else None


def _cell_id(shell: Mapping[str, Any]) -> str | None:
    payload = _manager_payload(shell)
    return None if payload is None else payload["cell_id"]


def _observed_units(shell: Mapping[str, Any]) -> list[Mapping[str, Any]]:
    payload = _manager_payload(shell)
    return [] if payload is None else payload["runtime"]["observed_units"]


def applied_identity(shell: Mapping[str, Any]) -> tuple[str, str, str] | None:
    """The applied cell's identity once the Manager has converged on it
    (an Apply has completed), else ``None``."""

    payload = _manager_payload(shell)
    if payload is None or not payload["manager_ready"]:
        return None
    active = payload["active"]
    return payload["cell_id"], active["graph_revision"], active["retained_bundle_id"]
