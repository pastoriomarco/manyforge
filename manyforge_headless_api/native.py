"""Validated adapter over the pybind11-owned semantic core."""

from __future__ import annotations

from copy import deepcopy
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import stat
from typing import Any, Mapping, Protocol, Sequence
import unicodedata

import rfc8785

from .error_render import TypedFailure
from .identity import ApplicationRole, parse_application_start_id


MAX_NATIVE_RESPONSE_BYTES = 64 * 1024 * 1024
# Shared native/HTTP bound: two independently bounded projection children plus
# only a fixed, bounded allowance for the context response/envelope framing.
MAX_SOURCE_MODEL_CONTEXT_ENVELOPE_BYTES = 64 * 1024
MAX_SOURCE_MODEL_CONTEXT_RESPONSE_BYTES = (
    2 * MAX_NATIVE_RESPONSE_BYTES + MAX_SOURCE_MODEL_CONTEXT_ENVELOPE_BYTES
)
MAX_ASSISTANT_MODE_CONTEXT_RESPONSE_BYTES = (
    3 * MAX_NATIVE_RESPONSE_BYTES + MAX_SOURCE_MODEL_CONTEXT_ENVELOPE_BYTES
)
MAX_VIEWER_MODEL_URDF_BYTES = 16 * 1024 * 1024
MAX_VIEWER_MODEL_RESOURCE_BYTES = 256 * 1024 * 1024
MAX_VIEWER_MODEL_RESOURCE_URI_BYTES = 4096
MAX_STANDARD_REQUEST_BODY_BYTES = 1024 * 1024
MAX_PROGRAM_APPLY_REQUEST_BYTES = 17 * 1024 * 1024
# Must match manyforge_deployment/activation_preparation_request.hpp. This is
# an operation-transport limit, not the generic stored-artifact limit.
MAX_ACTIVATION_PREPARATION_REQUEST_BYTES = 34 * 1024 * 1024
MAX_PROGRAM_MODEL_ATTEMPT_BYTES = 256 * 1024
DEFAULT_MANAGER_COMMAND_TIMEOUT_SECONDS = 5.0
MAX_MANAGER_COMMAND_TIMEOUT_SECONDS = 60.0
_SHA256_PATTERN = re.compile(r"^sha256:[0-9a-f]{64}$")


class HeadlessApiError(TypedFailure):
    """Stable failure returned by a headless owner or projection adapter.

    `producer` names the owner that produced the error (`headless_api` unless
    it forwards another owner's refusal, for example `component_manager`).
    `reason`, `details`, `external_text`, `cause` and `reference` are the
    typed error's members in the schema's JSON form (C18, C19, OD-547).
    """

    default_producer = "headless_api"


# The members of the schema's one error form (LinkError).
_TYPED_ERROR_MEMBERS = frozenset(
    {"code", "reason", "details", "producer", "cause", "external_text", "reference"}
)


@dataclass(frozen=True, slots=True)
class HeadlessApiConfig:
    install_root: Path
    artifact_root: Path
    node_catalog_path: Path
    node_environment_manifest_path: Path
    alarm_catalog_path: Path
    historian_directory: Path
    manager_run_root: Path
    execution_run_root: Path
    cell_id: str
    # ``A``: 16 lowercase hex characters, handed over at launch (contract 1.1).
    application_start_id: str
    # OD-216: the Manager is not answering when its status stream shows no new
    # tick of its main loop for this long (or the stream ended).
    freshness_milliseconds: int = 2_000
    historian_queue_capacity: int | None = None
    # Limits connecting to the Manager's command socket only; a connected
    # command waits for the Manager's answer, ended by the reply or the
    # Manager closing the connection (OD-298 (a)).
    manager_timeout_seconds: float = DEFAULT_MANAGER_COMMAND_TIMEOUT_SECONDS
    # Limits connecting to the execution host only; a connected request
    # waits for the host's answer (OD-214).
    execution_timeout_seconds: float = 10.0
    execution_event_poll_milliseconds: int = 100
    maximum_request_body_bytes: int = MAX_STANDARD_REQUEST_BODY_BYTES
    # The Manager run root, where the Manager relays the Program runner's
    # sockets (manager-run.sock, manager-run-status.sock; S1.10); None: no
    # runner is configured.
    program_runner_socket_root: Path | None = None
    # Limits connecting to the Program runner only; a connected command
    # waits for its answer at acceptance (OD-214).
    program_runner_timeout_seconds: float = 30.0
    activation_preparer_path: Path | None = None
    activation_preparer_capability_root: Path | None = None
    activation_preparer_activation_root: Path | None = None
    activation_preparer_timeout_seconds: float = 120.0
    # The allowed folders of scene meshes an API scene call adds (OD-335),
    # from MANYFORGE_FS_ROOTS.
    scene_mesh_allowed_roots: tuple[str, ...] = ()
    canonical_empty_admission_filename: Path | None = None
    workbench_previous_session_reports_root: Path | None = None
    workbench_previous_session_id: str | None = None
    # OD-215: the disk check's floor (free bytes on a file system that holds
    # the records) and the margin above it at which the stop ends. Without a
    # floor there is no disk check (both launchers pass both).
    disk_free_floor_bytes: int | None = None
    disk_free_margin_bytes: int | None = None

    def __post_init__(self) -> None:
        if self.workbench_previous_session_id is not None and (
            self.workbench_previous_session_reports_root is None
            or re.fullmatch(r"[0-9a-f]{32}", self.workbench_previous_session_id) is None
        ):
            raise ValueError("current previous-session identity requires its report root and 32 lowercase hex digits")
        if (
            self.workbench_previous_session_reports_root is not None
            and not self.workbench_previous_session_reports_root.is_absolute()
        ):
            raise ValueError("previous-session reports root must be absolute")
        path_values = (
            self.install_root,
            self.artifact_root,
            self.node_catalog_path,
            self.node_environment_manifest_path,
            self.alarm_catalog_path,
            self.historian_directory,
            self.manager_run_root,
            self.execution_run_root,
        )
        if any(not value.is_absolute() for value in path_values):
            raise ValueError("Headless filesystem capabilities must be absolute")
        try:
            manager_run = self.manager_run_root.resolve(strict=False)
            execution_run = self.execution_run_root.resolve(strict=False)
        except (OSError, RuntimeError) as error:
            raise ValueError("Headless run capabilities cannot be resolved") from error
        if (
            manager_run == execution_run
            or manager_run in execution_run.parents
            or execution_run in manager_run.parents
        ):
            raise ValueError("manager_run_root and execution_run_root must be disjoint trees")
        durable_paths = path_values[:-2]
        for durable_path in durable_paths:
            try:
                resolved = durable_path.resolve(strict=False)
            except (OSError, RuntimeError) as error:
                raise ValueError("Headless durable capabilities cannot be resolved") from error
            if any(
                resolved == run_root or run_root in resolved.parents or resolved in run_root.parents
                for run_root in (manager_run, execution_run)
            ):
                raise ValueError("durable Headless paths must be outside disposable run roots")
        if (
            not self.cell_id
            or unicodedata.normalize("NFC", self.cell_id) != self.cell_id
            or len(self.cell_id.encode("utf-8")) > 256
        ):
            raise ValueError("cell_id must be bounded non-empty NFC text")
        parse_application_start_id(self.application_start_id)
        if self.freshness_milliseconds < 1:
            raise ValueError("freshness_milliseconds must be positive")
        if not 0 < self.manager_timeout_seconds <= MAX_MANAGER_COMMAND_TIMEOUT_SECONDS:
            raise ValueError("manager_timeout_seconds must be in (0, 60]")
        if not 0 < self.execution_timeout_seconds <= 30:
            raise ValueError("execution_timeout_seconds must be in (0, 30]")
        # The event pump also drives the alarm-source refresh (period R =
        # 250 ms); a slower pump would let alarm sources exceed their
        # currency bound and hold Program motion unreconciled.
        if not 10 <= self.execution_event_poll_milliseconds <= 250:
            raise ValueError("execution_event_poll_milliseconds must be between 10 and 250")
        if (
            self.program_runner_socket_root is not None
            and not self.program_runner_socket_root.is_absolute()
        ):
            raise ValueError("program_runner_socket_root must be absolute")
        if not 0 < self.program_runner_timeout_seconds <= 60:
            raise ValueError("program_runner_timeout_seconds must be in (0, 60]")
        preparer_parts = (
            self.activation_preparer_path is not None,
            self.activation_preparer_capability_root is not None,
            self.activation_preparer_activation_root is not None,
        )
        preparer_configured = all(preparer_parts)
        if any(preparer_parts) and not preparer_configured:
            raise ValueError(
                "Activation preparer requires an executable and capability root"
            )
        if preparer_configured:
            assert self.activation_preparer_path is not None
            assert self.activation_preparer_capability_root is not None
            assert self.activation_preparer_activation_root is not None
            preparer_paths = (
                self.activation_preparer_path,
                self.activation_preparer_capability_root,
                self.activation_preparer_activation_root,
            )
            if any(not path.is_absolute() for path in preparer_paths):
                raise ValueError("Activation preparer capabilities must be absolute")
        if not 0 < self.activation_preparer_timeout_seconds <= 300:
            raise ValueError("activation_preparer_timeout_seconds must be in (0, 300]")
        if self.canonical_empty_admission_filename is not None and (
            self.canonical_empty_admission_filename.is_absolute()
            or self.canonical_empty_admission_filename.name in {"", ".", ".."}
            or len(self.canonical_empty_admission_filename.parts) != 1
        ):
            raise ValueError("canonical-empty admission filename must be root-local")
        if not 1_024 <= self.maximum_request_body_bytes <= 1024 * 1024:
            raise ValueError("maximum_request_body_bytes must be between 1024 and 1048576")
        if (self.disk_free_floor_bytes is None) != (self.disk_free_margin_bytes is None) or any(
            value is not None and (type(value) is not int or value < 0)
            for value in (self.disk_free_floor_bytes, self.disk_free_margin_bytes)
        ):
            raise ValueError("the disk floor and its margin are given together as nonnegative integers")


@dataclass(frozen=True, slots=True)
class ViewerModelAsset:
    asset_kind: str
    cell_id: str
    graph_revision: str
    retained_bundle_id: str
    product_id: str
    product_contract_id: str
    product_contract_revision: str
    viewer_model_revision: str
    logical_uri: str | None
    media_type: str
    byte_size: int
    content_digest: str
    bytes: bytes


class HeadlessCorePort(Protocol):
    def runtime_snapshot(self) -> dict[str, Any]: ...

    def logical_scene_active_projection(self) -> dict[str, Any] | None: ...

    def node_environment_projection(self) -> dict[str, Any]: ...

    def source_model_projection(self) -> dict[str, Any]: ...

    def source_model_context(self) -> dict[str, Any]: ...

    def assistant_mode_context(self, mode_id: str) -> dict[str, Any]: ...

    def lookup_component_frame(self, request: Mapping[str, Any]) -> dict[str, Any]: ...

    def program_frame_facts(self, identities: Mapping[str, Any]) -> dict[str, Any]: ...

    def viewer_model_urdf(self) -> ViewerModelAsset: ...

    def viewer_model_resource(
        self,
        expected_retained_bundle_id: str,
        logical_uri: str,
    ) -> ViewerModelAsset: ...

    def assistant_mode_index(self) -> dict[str, Any]: ...

    def assistant_mode_projection(self, mode_id: str) -> dict[str, Any]: ...

    def alarm_snapshot(
        self,
        limit: int | None = 32,
        states: Sequence[str] = (),
        ordering: str = "default",
    ) -> dict[str, Any]: ...

    def alarm_metrics(self) -> dict[str, Any]: ...

    def operator_alarm_motion_attention(self) -> dict[str, Any]: ...

    def refresh_alarm_sources(self) -> dict[str, Any]: ...

    def acknowledge_alarm(self, **kwargs: Any) -> dict[str, Any]: ...

    def acknowledge_all(self, **kwargs: Any) -> dict[str, Any]: ...

    def history(self, **kwargs: Any) -> dict[str, Any]: ...
    def history_export(self, **kwargs: Any) -> dict[str, Any]: ...
    def history_discovery(
        self, *, kind: str, after: str, limit: int, application_start_id: str | None = None
    ) -> dict[str, Any]: ...
    def history_captures(self, *, before_capture_id: int | None, limit: int) -> dict[str, Any]: ...
    def history_detail(self, sequence: int) -> dict[str, Any]: ...
    def history_event(self, event_id: str) -> dict[str, Any]: ...
    def record_client_incident(self, **kwargs: Any) -> dict[str, Any]: ...

    def record_activity(self, record: Mapping[str, Any]) -> dict[str, Any]: ...

    def record_request_rejections(
        self,
        *,
        source: str | None,
        window_start_ns: int,
        window_end_ns: int,
        count: int,
        first_rejection: Mapping[str, Any],
    ) -> dict[str, Any]: ...

    def record_history_export(self, record: Mapping[str, Any]) -> dict[str, Any]: ...

    def historian_health(self) -> dict[str, Any]: ...

    def commit_program_model_attempt(
        self,
        record: Mapping[str, Any],
    ) -> dict[str, Any]: ...

    def set_operation_room_subscription(self, subscription: Any | None) -> None: ...

    def committed_operation_sequence(self) -> int: ...

    def ingest_operation_event(self, **kwargs: Any) -> dict[str, Any]: ...

    def complete_operation_event_snapshot(
        self,
        **kwargs: Any,
    ) -> dict[str, Any]: ...

    def observe_runtime_fault_conditions(
        self, **kwargs: Any
    ) -> dict[str, Any]: ...

    def observe_program_failure_condition(
        self, condition_json: str
    ) -> dict[str, Any]: ...

    def observe_operation_table(self, operations_json: str) -> dict[str, Any]: ...

    def observe_component_faults(
        self, faults_json: str, component_states_json: str = "[]",
    ) -> dict[str, Any]: ...

    def history_disk_signals(self) -> dict[str, Any]: ...

    def observe_disk_records_condition(self, condition: Mapping[str, Any]) -> dict[str, Any]: ...

    def mark_operation_event_source_unknown(
        self,
        **kwargs: Any,
    ) -> dict[str, Any]: ...

    def shutdown(self) -> None: ...


def _reject_constant(value: str) -> None:
    raise ValueError(f"non-finite JSON number {value} is forbidden")


def _object_without_duplicates(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key {key!r}")
        result[key] = value
    return result


def strict_json_value(
    payload: str,
    *,
    label: str,
    maximum_bytes: int = MAX_NATIVE_RESPONSE_BYTES,
) -> Any:
    if len(payload.encode("utf-8")) > maximum_bytes:
        raise HeadlessApiError(
            "headless_projection_response_oversized",
            f"{label} exceeds the native response byte bound",
        )
    try:
        value = json.loads(
            payload,
            parse_constant=_reject_constant,
            object_pairs_hook=_object_without_duplicates,
        )
    except (UnicodeError, ValueError, TypeError) as exc:
        raise HeadlessApiError(
            "headless_projection_response_invalid",
            f"{label} is not strict JSON: {exc}",
        ) from exc
    return value


def strict_json_object(
    payload: str,
    *,
    label: str,
    maximum_bytes: int = MAX_NATIVE_RESPONSE_BYTES,
) -> dict[str, Any]:
    value = strict_json_value(payload, label=label, maximum_bytes=maximum_bytes)
    if not isinstance(value, dict):
        raise HeadlessApiError(
            "headless_projection_response_invalid",
            f"{label} root must be an object",
        )
    return value


def native_rule(method: str, *arguments: Any) -> Any:
    """One shared C++ rule of ``manyforge_headless_py`` (S1.10: the node-
    availability join and RunReadiness, the same implementation the Manager
    runs): JSON values in, the value out; a refusal raises its code (and
    details)."""

    import manyforge_headless_py as core  # type: ignore[import-not-found]

    texts = [
        argument if isinstance(argument, (str, bool)) else rfc8785.dumps(argument).decode()
        for argument in arguments
    ]
    payload = getattr(core, method)(*texts)
    if not isinstance(payload, str):
        raise HeadlessApiError(
            "headless_projection_response_invalid",
            f"native {method} returned a non-text envelope",
        )
    envelope = strict_json_object(
        payload, label=f"native {method} response", maximum_bytes=MAX_NATIVE_RESPONSE_BYTES
    )
    if envelope.get("ok") is True and set(envelope) == {"ok", "value"}:
        return envelope["value"]
    error = envelope.get("error")
    if (
        envelope.get("ok") is False
        and isinstance(error, dict)
        and isinstance(error.get("code"), str)
        and error["code"]
        and set(error) <= _TYPED_ERROR_MEMBERS
    ):
        raise HeadlessApiError.from_typed(error)
    raise HeadlessApiError(
        "headless_projection_response_invalid",
        f"native {method} returned an invalid envelope",
    )


class NativeHeadlessCore:
    """Decode the canonical bridge envelope without recreating owner state."""

    def __init__(self, config: HeadlessApiConfig) -> None:
        try:
            import manyforge_headless_py  # type: ignore[import-not-found]
        except ImportError as exc:
            raise HeadlessApiError(
                "headless_native_binding_unavailable",
                "manyforge_headless_py is not importable",
            ) from exc
        try:
            self._native = manyforge_headless_py.HeadlessApiCore(
                str(config.install_root),
                str(config.artifact_root),
                str(config.node_catalog_path),
                str(config.node_environment_manifest_path),
                str(config.alarm_catalog_path),
                str(config.historian_directory),
                config.cell_id,
                # Headless's role and ``A`` replace its owner id and its
                # minted epoch (contract 1.2, role 8 ``headless``).
                ApplicationRole.HEADLESS.value,
                config.application_start_id,
                config.freshness_milliseconds,
                config.historian_queue_capacity,
                # History is the Manager's (S1.10b, OD-416 D4): its
                # manager-history.sock in the Manager run root.
                str(config.manager_run_root),
            )
            if config.workbench_previous_session_reports_root is not None:
                self._replay_previous_session_reports(
                    config.workbench_previous_session_reports_root,
                    config.workbench_previous_session_id,
                )
        except Exception as exc:
            raise HeadlessApiError(
                "headless_native_initialization_failed",
                f"headless native core initialization failed: {exc}",
            ) from exc

    def _replay_previous_session_reports(self, reports_root: Path, current_identity: str | None = None) -> None:
        directory_flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
        reports = os.open(reports_root, directory_flags)
        try:
            pending = os.open("pending", directory_flags, dir_fd=reports)
            try:
                # The launcher holds the instance lock and the native owner
                # holds the historian lock. No producer adds reports during
                # this startup-only traversal; memory stays bounded per file.
                with os.scandir(pending) as entries:
                    for entry in entries:
                        name = entry.name
                        if re.fullmatch(r"\.[0-9a-f]{32}\.json\.next", name):
                            continue  # Unpublished helper temporary; preserve it.
                        if re.fullmatch(r"[0-9a-f]{32}\.json", name) is None:
                            raise ValueError("unexpected pending session report filename")
                        value, payload, source_stat = self._read_previous_session_report(pending, name)
                        if value.get("session_id") != name[:-5]:
                            raise ValueError("pending session report identity differs from its filename")
                        try:
                            final_value, _, _ = self._read_previous_session_report(reports, name)
                        except FileNotFoundError:
                            final_value = None
                        if final_value is not None and final_value != value:
                            raise ValueError("finalized session report has conflicting content")
                        receipt = self._invoke("append_workbench_previous_session_report", payload)
                        if (
                            not isinstance(receipt, dict)
                            or set(receipt) != {"session_id", "event_id", "status"}
                            or receipt["session_id"] != value["session_id"]
                            or receipt["status"] not in {"stored", "duplicate"}
                            or not isinstance(receipt["event_id"], str)
                            or re.fullmatch(r"event-[0-9a-f]{32}", receipt["event_id"]) is None
                        ):
                            raise ValueError("previous-session report durable receipt is invalid")
                        current = os.stat(name, dir_fd=pending, follow_symlinks=False)
                        if (current[:7], current.st_mtime_ns, current.st_ctime_ns) != (
                            source_stat[:7], source_stat.st_mtime_ns, source_stat.st_ctime_ns
                        ):
                            raise ValueError("pending session report changed before finalization")
                        if final_value is None:
                            os.rename(name, name, src_dir_fd=pending, dst_dir_fd=reports)
                        else:
                            os.unlink(name, dir_fd=pending)
                        os.fsync(reports)
                        os.fsync(pending)
            finally:
                os.close(pending)
            if current_identity is not None:
                value, payload, _ = self._read_previous_session_report(reports, current_identity + ".json")
                if value.get("session_id") != current_identity:
                    raise ValueError("current previous-session report identity differs from its filename")
                receipt = self._invoke("observe_workbench_previous_session_report", payload)
                if (not isinstance(receipt, dict)
                    or set(receipt) != {"session_id", "status"}
                    or receipt["session_id"] != current_identity
                    or receipt["status"] not in {"registered", "acknowledged", "quiet"}):
                    raise ValueError("current previous-session registration receipt is invalid")
        finally:
            os.close(reports)

    @staticmethod
    def _read_previous_session_report(directory: int, name: str) -> tuple[dict[str, Any], str, os.stat_result]:
        descriptor = os.open(
            name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC,
            dir_fd=directory,
        )
        try:
            source_stat = os.fstat(descriptor)
            if not stat.S_ISREG(source_stat.st_mode):
                raise ValueError("previous-session report must be a regular file")
            # Reuse the existing 256 KiB historian payload bound.
            if not 0 < source_stat.st_size <= MAX_PROGRAM_MODEL_ATTEMPT_BYTES:
                raise ValueError("previous-session report exceeds the historian payload bound")
            payload = os.read(descriptor, MAX_PROGRAM_MODEL_ATTEMPT_BYTES + 1)
            after = os.fstat(descriptor)
            if len(payload) != source_stat.st_size or (
                after[:7], after.st_mtime_ns, after.st_ctime_ns
            ) != (source_stat[:7], source_stat.st_mtime_ns, source_stat.st_ctime_ns):
                raise ValueError("previous-session report changed while reading")
        finally:
            os.close(descriptor)
        text = payload.decode("utf-8", errors="strict")
        return strict_json_object(text, label="previous-session report"), text, source_stat

    def _invoke(self, method: str, *args: Any, **kwargs: Any) -> Any:
        payload = getattr(self._native, method)(*args, **kwargs)
        if not isinstance(payload, str):
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                f"native {method} returned a non-text envelope",
            )
        maximum_bytes = {
            "assistant_mode_context": MAX_ASSISTANT_MODE_CONTEXT_RESPONSE_BYTES,
            "source_model_context": MAX_SOURCE_MODEL_CONTEXT_RESPONSE_BYTES,
        }.get(method, MAX_NATIVE_RESPONSE_BYTES)
        envelope = strict_json_object(
            payload,
            label=f"native {method} response",
            maximum_bytes=maximum_bytes,
        )
        ok = envelope.get("ok")
        if ok is True and set(envelope) == {"ok", "value"}:
            return envelope["value"]
        if ok is False and set(envelope) == {"error", "ok"}:
            error = envelope["error"]
            if (
                isinstance(error, dict)
                and isinstance(error.get("code"), str)
                and error["code"]
                and set(error) <= _TYPED_ERROR_MEMBERS
            ):
                raise HeadlessApiError.from_typed(error)
        raise HeadlessApiError(
            "headless_projection_response_invalid",
            f"native {method} returned an invalid envelope",
        )

    def _invoke_viewer_asset(
        self,
        method: str,
        *args: Any,
    ) -> ViewerModelAsset:
        envelope = getattr(self._native, method)(*args)
        if not isinstance(envelope, dict):
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                f"native {method} returned a non-object asset envelope",
            )
        ok = envelope.get("ok")
        if ok is False and set(envelope) == {"error", "ok"}:
            error = envelope["error"]
            if (
                isinstance(error, dict)
                and isinstance(error.get("code"), str)
                and error["code"]
                and set(error) <= _TYPED_ERROR_MEMBERS
            ):
                raise HeadlessApiError.from_typed(error)
        if ok is not True or set(envelope) != {"bytes", "metadata", "ok"}:
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                f"native {method} returned an invalid asset envelope",
            )
        raw_bytes = envelope["bytes"]
        metadata_text = envelope["metadata"]
        if not isinstance(raw_bytes, bytes) or not isinstance(metadata_text, str):
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                f"native {method} returned invalid asset fields",
            )
        metadata = strict_json_object(
            metadata_text,
            label=f"native {method} metadata",
        )
        expected_fields = {
            "asset_kind",
            "byte_size",
            "cell_id",
            "content_digest",
            "graph_revision",
            "logical_uri",
            "media_type",
            "product_contract_id",
            "product_contract_revision",
            "product_id",
            "retained_bundle_id",
            "schema_version",
            "viewer_model_revision",
        }
        if (
            set(metadata) != expected_fields
            or metadata.get("schema_version") != "manyforge.viewer_model_asset.v1"
        ):
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                f"native {method} returned unsupported asset metadata",
            )
        asset_kind = metadata["asset_kind"]
        logical_uri = metadata["logical_uri"]
        if asset_kind == "urdf":
            if logical_uri is not None:
                raise HeadlessApiError(
                    "headless_projection_response_invalid",
                    "viewer URDF metadata unexpectedly names a resource URI",
                )
            maximum_bytes = MAX_VIEWER_MODEL_URDF_BYTES
        elif asset_kind == "resource":
            if (
                not isinstance(logical_uri, str)
                or not logical_uri
                or len(logical_uri.encode("utf-8")) > MAX_VIEWER_MODEL_RESOURCE_URI_BYTES
            ):
                raise HeadlessApiError(
                    "headless_projection_response_invalid",
                    "viewer resource metadata has an invalid logical URI",
                )
            maximum_bytes = MAX_VIEWER_MODEL_RESOURCE_BYTES
        else:
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                "viewer asset kind is unsupported",
            )
        byte_size = metadata["byte_size"]
        if (
            isinstance(byte_size, bool)
            or not isinstance(byte_size, int)
            or byte_size <= 0
            or byte_size > maximum_bytes
            or byte_size != len(raw_bytes)
        ):
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                "viewer asset byte size is invalid",
            )
        text_fields = (
            "cell_id",
            "graph_revision",
            "media_type",
            "product_contract_id",
            "product_id",
        )
        if any(
            not isinstance(metadata[field], str) or not metadata[field] for field in text_fields
        ):
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                "viewer asset metadata has an invalid text identity",
            )
        for digest_field in (
            "content_digest",
            "product_contract_revision",
            "retained_bundle_id",
            "viewer_model_revision",
        ):
            value = metadata[digest_field]
            if not isinstance(value, str) or _SHA256_PATTERN.fullmatch(value) is None:
                raise HeadlessApiError(
                    "headless_projection_response_invalid",
                    f"viewer asset {digest_field} is not a SHA-256 digest",
                )
        return ViewerModelAsset(
            asset_kind=asset_kind,
            cell_id=metadata["cell_id"],
            graph_revision=metadata["graph_revision"],
            retained_bundle_id=metadata["retained_bundle_id"],
            product_id=metadata["product_id"],
            product_contract_id=metadata["product_contract_id"],
            product_contract_revision=metadata["product_contract_revision"],
            viewer_model_revision=metadata["viewer_model_revision"],
            logical_uri=logical_uri,
            media_type=metadata["media_type"],
            byte_size=byte_size,
            content_digest=metadata["content_digest"],
            bytes=raw_bytes,
        )

    @staticmethod
    def _require_object(value: Any, *, method: str) -> dict[str, Any]:
        if not isinstance(value, dict):
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                f"native {method} value must be an object",
            )
        return value

    def runtime_snapshot(self) -> dict[str, Any]:
        return self._require_object(
            self._invoke("runtime_snapshot"),
            method="runtime_snapshot",
        )

    def apply_manager_status_frame(self, frame: bytes) -> dict[str, Any]:
        """Apply one Manager status stream frame to the one mirror (OD-216).

        Returns ``{control_changed, history_changed, scene_change, tick_advanced, viewer_changed}``
        (``scene_change``: a ``scene_change`` frame's record
        ``{application_start_id, record}`` or None, OD-400); raises the frame's own code for
        an ``error`` frame and ``manager_status_stream_invalid`` for an
        invalid one."""

        return self._require_object(
            self._invoke("apply_manager_status_frame", frame),
            method="apply_manager_status_frame",
        )

    def mark_manager_status_disconnected(self) -> bool:
        """The status subscription ended; True when it was connected."""

        return bool(self._native.mark_manager_status_disconnected())

    def history_watermark(self) -> dict[str, Any] | None:
        """Latest committed History sequence for the current Manager start."""
        value = self._native.history_watermark()
        return None if value is None else json.loads(value)

    def viewer_pose_sources(self) -> tuple[str, str] | None:
        """Scene-runtime payload and pose sessions (canonical JSON) while the
        Manager answers; None otherwise."""

        sources = self._native.viewer_pose_sources()
        return None if sources is None else (sources[0], sources[1])

    def logical_scene_active_projection(self) -> dict[str, Any] | None:
        """The logical scene's active projection revision from the mirror's
        last valid value, whatever its freshness; None before a value or while
        it shows none. Lock-free: no core lock, no runtime snapshot (OD-378)."""

        shown = self._native.logical_scene_active_projection()
        return (
            None
            if shown is None
            else strict_json_object(shown, label="native active projection")
        )

    def node_environment_projection(self) -> dict[str, Any]:
        return self._require_object(
            self._invoke("node_environment_projection"),
            method="node_environment_projection",
        )

    def source_model_projection(self) -> dict[str, Any]:
        return self._require_object(
            self._invoke("source_model_projection"),
            method="source_model_projection",
        )

    def source_model_context(self) -> dict[str, Any]:
        return self._require_object(
            self._invoke("source_model_context"),
            method="source_model_context",
        )

    def assistant_mode_context(self, mode_id: str) -> dict[str, Any]:
        return self._require_object(
            self._invoke("assistant_mode_context", mode_id),
            method="assistant_mode_context",
        )

    def program_frame_facts(self, identities: Mapping[str, Any]) -> dict[str, Any]:
        # The applied read's frame facts, made again from their identities by
        # the same capture (S1.10).
        encoded = rfc8785.dumps(dict(identities)).decode("utf-8")
        return self._require_object(
            self._invoke("program_frame_facts", encoded), method="program_frame_facts",
        )

    def lookup_component_frame(self, request: Mapping[str, Any]) -> dict[str, Any]:
        encoded = rfc8785.dumps(dict(request)).decode("utf-8")
        return self._require_object(
            self._invoke("lookup_component_frame", encoded), method="lookup_component_frame",
        )

    def viewer_model_urdf(self) -> ViewerModelAsset:
        return self._invoke_viewer_asset("viewer_model_urdf")

    def viewer_model_resource(
        self,
        expected_retained_bundle_id: str,
        logical_uri: str,
    ) -> ViewerModelAsset:
        return self._invoke_viewer_asset(
            "viewer_model_resource",
            expected_retained_bundle_id,
            logical_uri,
        )

    def assistant_mode_index(self) -> dict[str, Any]:
        return self._require_object(
            self._invoke("assistant_mode_index"),
            method="assistant_mode_index",
        )

    def assistant_mode_projection(self, mode_id: str) -> dict[str, Any]:
        return self._require_object(
            self._invoke("assistant_mode_projection", mode_id),
            method="assistant_mode_projection",
        )

    def alarm_snapshot(
        self,
        limit: int | None = 32,
        states: Sequence[str] = (),
        ordering: str = "default",
    ) -> dict[str, Any]:
        return self._require_object(
            self._invoke("alarm_snapshot", limit, list(states), ordering),
            method="alarm_snapshot",
        )

    def alarm_metrics(self) -> dict[str, Any]:
        return self._require_object(
            self._invoke("alarm_metrics"),
            method="alarm_metrics",
        )

    def operator_alarm_motion_attention(self) -> dict[str, Any]:
        return self._require_object(
            self._invoke("operator_alarm_motion_attention"),
            method="operator_alarm_motion_attention",
        )

    def refresh_alarm_sources(self) -> dict[str, Any]:
        return self._require_object(
            self._invoke("refresh_alarm_sources"),
            method="refresh_alarm_sources",
        )

    def acknowledge_alarm(self, **kwargs: Any) -> dict[str, Any]:
        return self._require_object(
            self._invoke("acknowledge_alarm", **kwargs),
            method="acknowledge_alarm",
        )

    def acknowledge_all(self, **kwargs: Any) -> dict[str, Any]:
        return self._require_object(
            self._invoke("acknowledge_all", **kwargs),
            method="acknowledge_all",
        )

    def history(self, **kwargs: Any) -> dict[str, Any]:
        return self._require_object(
            # The list endpoint never needs full payloads. Project its bounded
            # rows while the native call has released the Python GIL; exact
            # payloads remain available through history_detail().
            self._invoke("history_query", **kwargs),
            method="history",
        )

    def history_export(self, **kwargs: Any) -> dict[str, Any]:
        return self._require_object(
            self._invoke("history_query", full_records=True, **kwargs),
            method="history_export",
        )

    def history_detail(self, sequence: int) -> dict[str, Any]:
        return self._require_object(
            self._invoke("history_detail", sequence),
            method="history_detail",
        )

    def history_event(self, event_id: str) -> dict[str, Any]:
        """One record by its `event_id` (OD-547 (1))."""
        return self._require_object(
            self._invoke("history_event", event_id),
            method="history_event",
        )

    def history_captures(self, *, before_capture_id: int | None, limit: int) -> dict[str, Any]:
        return self._require_object(
            self._invoke(
                "history_captures", before_capture_id=before_capture_id, limit=limit
            ),
            method="history_captures",
        )

    def history_discovery(
        self, *, kind: str, after: str, limit: int, application_start_id: str | None = None
    ) -> dict[str, Any]:
        return self._require_object(
            self._invoke(
                "history_discovery",
                kind=kind,
                after=after,
                limit=limit,
                application_start_id=application_start_id,
            ),
            method="history_discovery",
        )

    def record_client_incident(self, **kwargs: Any) -> dict[str, Any]:
        return self._require_object(
            self._invoke("record_client_incident", **kwargs),
            method="record_client_incident",
        )

    def record_activity(self, record: Mapping[str, Any]) -> dict[str, Any]:
        """One component action or Apply terminal (``activity_history``):
        the record keeps its error whole up to History's record ceiling (the
        native check); the receipt's ``reference`` is the one Headless gave
        the error (OD-547 (1))."""

        encoded = rfc8785.dumps(dict(record))
        return self._require_object(
            self._invoke("record_activity", encoded.decode("utf-8")),
            method="record_activity",
        )

    def record_request_rejections(
        self,
        *,
        source: str | None,
        window_start_ns: int,
        window_end_ns: int,
        count: int,
        first_rejection: Mapping[str, Any],
    ) -> dict[str, Any]:
        """One source's edge rejections in one closed window (C25)."""

        return self._require_object(
            self._invoke(
                "record_request_rejections",
                source,
                window_start_ns,
                window_end_ns,
                count,
                rfc8785.dumps(dict(first_rejection)).decode("utf-8"),
            ),
            method="record_request_rejections",
        )

    def record_history_export(self, record: Mapping[str, Any]) -> dict[str, Any]:
        """One History export run (OD-550 (7)): its filters and its caller."""

        return self._require_object(
            self._invoke("record_history_export", rfc8785.dumps(dict(record)).decode("utf-8")),
            method="record_history_export",
        )

    def historian_health(self) -> dict[str, Any]:
        return self._require_object(
            self._invoke("historian_health"),
            method="historian_health",
        )

    def commit_program_model_attempt(
        self,
        record: Mapping[str, Any],
    ) -> dict[str, Any]:
        if not isinstance(record, Mapping):
            raise TypeError("Program model-attempt record must be a mapping")
        try:
            encoded = rfc8785.dumps(dict(record))
        except (rfc8785.CanonicalizationError, UnicodeError, ValueError) as exc:
            raise HeadlessApiError(
                "headless_program_model_attempt_invalid",
                f"Program model-attempt record is not canonical JSON: {exc}",
            ) from exc
        if len(encoded) > MAX_PROGRAM_MODEL_ATTEMPT_BYTES:
            raise HeadlessApiError(
                "headless_program_model_attempt_invalid",
                "Program model-attempt record exceeds its byte bound",
            )
        return self._require_object(
            self._invoke(
                "commit_program_model_attempt",
                encoded.decode("utf-8", errors="strict"),
            ),
            method="commit_program_model_attempt",
        )

    def set_operation_room_subscription(self, subscription: Any | None) -> None:
        self._native.set_operation_room_subscription(subscription)

    def committed_operation_sequence(self) -> int:
        return int(self._native.committed_operation_sequence())

    def ingest_operation_event(self, **kwargs: Any) -> dict[str, Any]:
        return self._require_object(
            self._invoke("ingest_operation_event", **kwargs),
            method="ingest_operation_event",
        )

    def complete_operation_event_snapshot(
        self,
        **kwargs: Any,
    ) -> dict[str, Any]:
        return self._require_object(
            self._invoke("complete_operation_event_snapshot", **kwargs),
            method="complete_operation_event_snapshot",
        )

    def observe_runtime_fault_conditions(
        self, **kwargs: Any
    ) -> dict[str, Any]:
        return self._require_object(
            self._invoke("observe_runtime_fault_conditions", **kwargs),
            method="observe_runtime_fault_conditions",
        )

    def observe_operation_table(self, operations_json: str) -> dict[str, Any]:
        return self._require_object(
            self._invoke("observe_operation_table", operations_json=operations_json),
            method="observe_operation_table",
        )

    def observe_component_faults(
        self, faults_json: str, component_states_json: str = "[]",
    ) -> dict[str, Any]:
        return self._require_object(
            self._invoke(
                "observe_component_faults",
                faults_json=faults_json, component_states_json=component_states_json,
            ),
            method="observe_component_faults",
        )

    def history_disk_signals(self) -> dict[str, Any]:
        """OD-215: History's queue level, without the core lock."""
        value = self._require_object(
            self._invoke("history_disk_signals"), method="history_disk_signals"
        )
        if set(value) != {"queue_full", "storage_full"} or any(
            type(item) is not bool for item in value.values()
        ):
            raise HeadlessApiError(
                "headless_projection_response_invalid",
                "native history_disk_signals has an invalid shape",
            )
        return value

    def observe_disk_records_condition(
        self, condition: Mapping[str, Any]
    ) -> dict[str, Any]:
        """OD-215: raise or clear the disk check's alarm (memory work only)."""
        return self._require_object(
            self._invoke(
                "observe_disk_records_condition",
                condition_json=rfc8785.dumps(dict(condition)).decode("utf-8"),
            ),
            method="observe_disk_records_condition",
        )

    def observe_program_failure_condition(
        self, condition_json: str
    ) -> dict[str, Any]:
        return self._require_object(
            self._invoke(
                "observe_program_failure_condition", condition_json=condition_json
            ),
            method="observe_program_failure_condition",
        )

    def mark_operation_event_source_unknown(
        self,
        **kwargs: Any,
    ) -> dict[str, Any]:
        return self._require_object(
            self._invoke("mark_operation_event_source_unknown", **kwargs),
            method="mark_operation_event_source_unknown",
        )

    def shutdown(self) -> None:
        self._native.shutdown()
