"""Bounded worker for preparing one captured activation input."""

from __future__ import annotations

from contextlib import contextmanager
from copy import deepcopy
import fcntl
from functools import lru_cache
import json
import hashlib
import logging
import os
import re
from pathlib import Path
import stat
import subprocess
import tempfile
import threading
from typing import Any, Callable, Iterator, Mapping

import rfc8785
import yaml

from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.model_source_capture import SOURCE_CLOSURE_SCHEMA
from manyforge_behavior.model_source_preparation import (
    PREPARED_MODEL_CLOSURE_SCHEMA,
    StructuralModelPreparationError,
    prepare_captured_model_source,
)
from manyforge_behavior.node_environment import BUILTIN_CATALOG_PATH
from manyforge_behavior.program import Program, ProgramFormatUnsupported, ProgramValidationError, require_program_format

from manyforge_behavior.reference_validation import valid_reference_notices, validate_reference_refusal
from .native import (
    HeadlessApiError,
    MAX_ACTIVATION_PREPARATION_REQUEST_BYTES,
)


# The preparer prints only the compact receipt; the complete prepared value is
# read from the stored product it names.
_MAXIMUM_COMPILER_OUTPUT_BYTES = 1024 * 1024
_MAXIMUM_COMPILER_ERROR_BYTES = 64 * 1024
# Must match kMaxPreparedActivationBytes in
# manyforge_deployment/prepared_activation_repository.hpp.
_MAXIMUM_STORED_PREPARED_ACTIVATION_BYTES = 128 * 1024 * 1024
_PREPARED_ACTIVATION_ID = re.compile(r"sha256:([0-9a-f]{64})")
_RECEIPT_FIELDS = {
    "assistant_mode",
    "captured_input_digest",
    "deployment_revision",
    "graph_revision",
    "node_environment_digest",
    "prepared_activation_id",
    "program_outcome",
    "program_revision",
    "retained_bundle_id",
    "origin",
    "scene_meshes",
    "schema_version",
}
_EXPECTED_RESULT_FIELDS = _RECEIPT_FIELDS | {"activation_payload"}

_PROFILE_DESCRIPTION = Path(
    "manyforge_deployment/resources/maintained/"
    "maintained_deployment_sources.v1.json"
)


# Model-free components name a constant id (no model): id -> Deployment
# runtime_kind of its components.
_MODEL_FREE_PROFILES = {
    "io_device_v0": "io_provider",
    "pose_source_v0": "pose_source",
    "ai_model_v0": "ai_model",
    "data_exchange_v0": "data_exchange",
}
# A robot controller (owner), a model-form I/O member model or a lane-free adapter
# component model (a sensor, the assistant) (the description's
# `component_models`): its rows carry no model source.
_COMPONENT_MODEL = object()


def _model_preparation_profiles(
    capability_root: Path,
) -> dict[str, tuple[str, str] | str | object]:
    """Map each `component_profile_id` to what Python XML prep needs.

    Native preparation independently validates the complete model and intent
    join.  This projection only supplies, per component model (the model
    descriptor's ``id``, read through its family's ``component_descriptor``),
    the family's model asset id and accepted package prefix required to
    rewrite the already captured source bytes.  A model-free id (I/O device,
    pose source, AI model) maps to its components' Deployment runtime kind:
    it has no model to prepare.
    """

    try:
        root = json.loads((capability_root / _PROFILE_DESCRIPTION).read_bytes())
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        raise HeadlessApiError(
            "activation_model_profile_invalid",
            "Activation model profiles could not be loaded",
        ) from error
    family_rows = root.get("model_families") if isinstance(root, dict) else None
    if not isinstance(family_rows, list):
        raise HeadlessApiError(
            "activation_model_profile_invalid",
            "Activation model families are missing",
        )
    profiles: dict[str, tuple[str, str] | str | object] = dict(_MODEL_FREE_PROFILES)
    for descriptor_path in root.get("component_models", []):
        try:
            descriptor = yaml.safe_load(
                (capability_root / str(descriptor_path)).read_text(encoding="utf-8")
            )
        except (OSError, UnicodeError, yaml.YAMLError) as error:
            raise HeadlessApiError(
                "activation_model_profile_invalid",
                f"Component model {descriptor_path} could not be loaded",
            ) from error
        model_id = descriptor.get("id") if isinstance(descriptor, dict) else None
        if not isinstance(model_id, str) or not model_id or model_id in profiles:
            raise HeadlessApiError(
                "activation_model_profile_invalid",
                f"Component model {descriptor_path} has an invalid or duplicate id",
            )
        profiles[model_id] = _COMPONENT_MODEL
    for row in family_rows:
        source = row.get("source") if isinstance(row, dict) else None
        model_asset_id = row.get("model_asset_id") if isinstance(row, dict) else None
        prefix = (
            source.get("accepted_package_uri_prefix")
            if isinstance(source, dict)
            else None
        )
        if (
            not isinstance(model_asset_id, str)
            or not model_asset_id
            or not isinstance(prefix, str)
            or not prefix
        ):
            raise HeadlessApiError(
                "activation_model_profile_invalid",
                "Activation model families contain an invalid row",
            )
        descriptor_path = row.get("component_descriptor")
        if descriptor_path is None:
            continue  # a test-fixture family no component selects
        try:
            descriptor = yaml.safe_load(
                (capability_root / str(descriptor_path)).read_text(encoding="utf-8")
            )
        except (OSError, UnicodeError, yaml.YAMLError) as error:
            raise HeadlessApiError(
                "activation_model_profile_invalid",
                f"Component model {descriptor_path} could not be loaded",
            ) from error
        model_id = descriptor.get("id") if isinstance(descriptor, dict) else None
        if not isinstance(model_id, str) or not model_id or model_id in profiles:
            raise HeadlessApiError(
                "activation_model_profile_invalid",
                f"Component model {descriptor_path} has an invalid or duplicate id",
            )
        profiles[model_id] = (model_asset_id, prefix)
    return profiles


@lru_cache(maxsize=1)
def _program_catalog() -> NodeCatalog:
    """Load the build-owned authoring catalog once per headless process."""

    return NodeCatalog(BUILTIN_CATALOG_PATH)


def _require_admitted_program(value: Mapping[str, Any]) -> None:
    """Admit the prepared Program once against the authoring Program contract.

    Native preparation proves the Program's content identity, envelope, roles,
    tree, key-typed parameters, value sources, expressions and execution
    groups against the retained catalog, but not the remaining node-catalog
    parameter, Scene, blackboard and collision-rule semantics the Program
    validator owns. The admitted Program is content-addressed, so this one
    check covers every later read of the Applied Program.
    """

    program = value["activation_payload"].get("program")
    if value.get("program_revision") is None:
        if program is not None:
            raise HeadlessApiError(
                "activation_preparer_response_invalid",
                "Activation preparer returned a Program for no Program",
            )
        return
    if (
        not isinstance(program, dict)
        or program.get("program_revision") != value.get("program_revision")
    ):
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Activation preparer returned a divergent Program",
        )
    try:
        admitted = Program.from_dict(
            program, _program_catalog(), path="<activation-prepared-program>"
        ).to_dict()
    except (ProgramValidationError, TypeError, ValueError) as error:
        raise HeadlessApiError(
            "activation_preparation_failed",
            "Activation preparation refused an invalid Program",
            details={"preparer_detail": str(error)[:4096]},
        ) from error
    if admitted != program:
        raise HeadlessApiError(
            "activation_preparation_failed",
            "Activation preparation refused a Program that is not in its "
            "validated canonical form",
        )


def _typed_refusal(output: bytes) -> dict[str, Any] | None:
    """The preparer's typed refusal, or None.

    A typed refusal prints only its full ErrorJson (a LinkError: `code`,
    `details`, `producer`, and `reason`, `external_text`, `cause` when set)
    on stdout; an untyped one prints nothing there.
    """

    try:
        value = json.loads(output.decode("utf-8", errors="strict"))
    except (UnicodeError, ValueError):
        return None
    if (
        not isinstance(value, dict)
        or not {"code", "details", "producer"} <= set(value)
        or not set(value) <= _LINK_ERROR_MEMBERS
        or not isinstance(value["code"], str)
        or not value["code"]
        or not isinstance(value["details"], dict)
    ):
        return None
    return value


_LINK_ERROR_MEMBERS = frozenset(
    {"code", "reason", "details", "producer", "external_text", "cause", "reference"}
)


def _reference_check(output: bytes) -> dict[str, Any] | None:
    """The Program check's accepted diagnostic and notice prefixes and totals."""

    try:
        value = json.loads(output.decode("utf-8", errors="strict"))
    except (UnicodeError, ValueError):
        return None
    if not isinstance(value, dict) or set(value) != {
        "diagnostics", "diagnostics_total", "notices", "notices_total"
    } or not valid_reference_notices(value["notices"], value["notices_total"]):
        return None
    diagnostics = validate_reference_refusal(
        {key: value[key] for key in ("diagnostics", "diagnostics_total")},
        allow_empty=True,
    )
    return value if diagnostics is not None else None


def _program_check_refusal(encoded: Any) -> dict[str, Any]:
    """The Program check's typed refusal (its canonical JSON: code, reason,
    details, cause), whole, as the cause of ``activation_preparation_failed``."""

    try:
        refusal = json.loads(encoded) if isinstance(encoded, str) else None
    except ValueError:
        refusal = None
    if not isinstance(refusal, dict) or not isinstance(refusal.get("code"), str):
        raise HeadlessApiError("activation_preparer_response_invalid", "Reference validation returned an invalid response")
    # The refusal whole, as the subprocess path keeps its own as the cause.
    return refusal


def _typed_contract_details(code: Any, details: Any) -> dict[str, Any] | None:
    """The details of a typed native Program-contract refusal, exactly as the
    contract writes them, or None: `program_format_unsupported`
    {actual_api_version, supported_api_version} and `node_timing_unsupported`
    {node_id, instance_id, timing, accepted} (spec 420 §9.2)."""

    if not isinstance(details, dict):
        return None
    if code == "program_format_unsupported":
        if (set(details) != {"actual_api_version", "supported_api_version"}
                or any(not isinstance(v, str) for v in details.values())):
            return None
        return details
    if code == "node_timing_unsupported":
        accepted = details.get("accepted")
        if (set(details) != {"node_id", "instance_id", "timing", "accepted"}
                or any(not isinstance(details[name], str) for name in ("node_id", "instance_id", "timing"))
                or not isinstance(accepted, list)
                or any(not isinstance(value, str) for value in accepted)):
            return None
        return details
    return None


_TYPED_CONTRACT_MESSAGES = {
    "program_format_unsupported": "Program format is unsupported",
    "node_timing_unsupported": "A node sets a timing its kind does not accept",
}


def _contract_refusal(
    refusal: Mapping[str, Any] | None,
) -> tuple[str, dict[str, Any]] | None:
    """A typed Program-contract refusal's code and details, or None."""

    if refusal is None:
        return None
    details = _typed_contract_details(refusal["code"], refusal["details"])
    return None if details is None else (refusal["code"], details)


def _validate_raw_reference_program(program: Mapping[str, Any], draft: bool) -> None:
    if draft:
        from manyforge_behavior.authoring_forest import AuthoringForestError, derive_candidate

        try:
            require_program_format(program, supported_api_version="manyforge.program.v5")
            derive_candidate(dict(program), _program_catalog())
        except ProgramFormatUnsupported as error:
            raise HeadlessApiError(error.code, str(error), details=error.details) from error
        except AuthoringForestError as error:
            raise HeadlessApiError(
                "activation_preparation_failed", "Draft Program validation failed",
                details={"preparer_detail": str(error)[:4096]},
            ) from error
        return
    try:
        Program.from_dict(dict(program), _program_catalog(), path="<reference-validation-program>")
    except ProgramFormatUnsupported as error:
        raise HeadlessApiError(error.code, str(error), details=error.details) from error
    except (ProgramValidationError, TypeError, ValueError) as error:
        raise HeadlessApiError("activation_preparation_failed", "Program validation failed", details={"preparer_detail": str(error)[:4096]}) from error


def _read_stored_prepared_activation(
    activation_root: Path, prepared_activation_id: str
) -> bytes:
    """Read the exact immutable product the native preparer published.

    The repository layout is ``prepared-activations/<hex>.json`` below the
    trusted activation root (``FilesystemPreparedActivationRepository``).
    """

    match = _PREPARED_ACTIVATION_ID.fullmatch(prepared_activation_id)
    if match is None:
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Activation preparer returned an invalid prepared identity",
        )
    path = activation_root / "prepared-activations" / f"{match.group(1)}.json"
    try:
        descriptor = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    except OSError as error:
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Activation preparer named no stored prepared activation",
        ) from error
    try:
        with os.fdopen(descriptor, "rb") as stream:
            status = os.fstat(stream.fileno())
            if (
                not stat.S_ISREG(status.st_mode)
                or status.st_size > _MAXIMUM_STORED_PREPARED_ACTIVATION_BYTES
            ):
                raise HeadlessApiError(
                    "activation_preparer_response_invalid",
                    "Stored prepared activation violates its file bound",
                )
            stored = stream.read(_MAXIMUM_STORED_PREPARED_ACTIVATION_BYTES + 1)
    except OSError as error:
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Stored prepared activation could not be read",
        ) from error
    if len(stored) != status.st_size:
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Stored prepared activation changed during its exact read",
        )
    return stored


def _require_stored_product(
    receipt: Mapping[str, Any], stored: bytes
) -> dict[str, Any]:
    """Bind the compact receipt to the stored product and verify its identity.

    The stored bytes must be exactly the RFC 8785 form of their value, as the
    Manager's repository reader requires; the value must carry exactly the
    receipt plus its payload, and its RFC 8785 content identity must be the
    receipt's prepared_activation_id.
    """

    try:
        value = json.loads(
            stored.decode("utf-8", errors="strict"),
        )
        canonical = rfc8785.dumps(value)
    except (UnicodeError, ValueError, rfc8785.CanonicalizationError) as error:
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Stored prepared activation is not valid canonical JSON",
        ) from error
    if canonical != stored:
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Stored prepared activation is not in its canonical form",
        )
    if (
        not isinstance(value, dict)
        or set(value) != _EXPECTED_RESULT_FIELDS
        or any(value[field] != receipt[field] for field in _RECEIPT_FIELDS)
    ):
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Stored prepared activation differs from the preparer receipt",
        )
    identity = dict(value)
    prepared_activation_id = identity.pop("prepared_activation_id")
    expected_identity = "sha256:" + hashlib.sha256(
        rfc8785.dumps(identity)
    ).hexdigest()
    if prepared_activation_id != expected_identity:
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Activation preparer returned a false content identity",
        )
    if not isinstance(value.get("activation_payload"), dict):
        raise HeadlessApiError(
            "activation_preparer_response_invalid",
            "Stored prepared activation has an invalid payload",
        )
    return value


def _prepare_model_closure(
    *,
    deployment: Mapping[str, Any],
    model_source_closure: Mapping[str, Any],
    profiles: Mapping[str, tuple[str, str] | str],
) -> dict[str, Any]:
    if (
        set(model_source_closure) != {"components", "schema_version"}
        or model_source_closure.get("schema_version") != SOURCE_CLOSURE_SCHEMA
        or not isinstance(model_source_closure.get("components"), list)
        or not isinstance(deployment.get("components"), list)
    ):
        raise HeadlessApiError(
            "activation_model_source_invalid",
            "Captured activation model sources have an invalid shape",
        )
    source_by_component: dict[str, Mapping[str, object]] = {}
    for source in model_source_closure["components"]:
        component_id = source.get("component_id") if isinstance(source, dict) else None
        if (
            not isinstance(component_id, str)
            or not component_id
            or component_id in source_by_component
        ):
            raise HeadlessApiError(
                "activation_model_source_invalid",
                "Captured activation model sources contain duplicate components",
            )
        source_by_component[component_id] = source
    prepared: list[dict[str, object]] = []
    seen_components: set[str] = set()
    consumed_sources: set[str] = set()
    try:
        for component in deployment["components"]:
            component_id = (
                component.get("component_id") if isinstance(component, dict) else None
            )
            profile_id = (
                component.get("component_profile_id")
                if isinstance(component, dict)
                else None
            )
            known_profile = isinstance(profile_id, str) and profile_id in profiles
            profile = profiles.get(profile_id) if known_profile else None
            source = (
                source_by_component.get(component_id)
                if isinstance(component_id, str)
                else None
            )
            if (
                not isinstance(component_id, str)
                or not component_id
                or component_id in seen_components
                or not known_profile
            ):
                raise HeadlessApiError(
                    "activation_model_profile_invalid",
                    "Deployment components do not match captured model profiles",
                )
            seen_components.add(component_id)
            if profile is _COMPONENT_MODEL:
                # A robot controller owner, a model-form I/O member, a sensor or the
                # assistant: no model.
                if "model_source" in component or source is not None:
                    raise HeadlessApiError(
                        "activation_model_profile_invalid",
                        "Deployment components do not match captured model profiles",
                    )
                continue
            if isinstance(profile, str):
                # A registered model-free profile (I/O device or pose source):
                # only a component of its runtime kind with no model source and
                # no captured row has no XML.
                configuration = component.get("configuration")
                if (
                    not isinstance(configuration, dict)
                    or configuration.get("runtime_kind") != profile
                    or "model_source" in component
                    or source is not None
                ):
                    raise HeadlessApiError(
                        "activation_model_profile_invalid",
                        "Deployment components do not match captured model profiles",
                    )
                continue
            if source is None:
                raise HeadlessApiError(
                    "activation_model_profile_invalid",
                    "Deployment components do not match captured model profiles",
                )
            consumed_sources.add(component_id)
            model_asset_id, package_prefix = profile
            prepared.append(
                prepare_captured_model_source(
                    source,
                    model_asset_id=model_asset_id,
                    accepted_package_uri_prefix=package_prefix,
                )
            )
    except StructuralModelPreparationError as error:
        raise HeadlessApiError(
            "activation_model_preparation_failed",
            "Activation model source preparation failed",
            details={"preparer_detail": str(error)[:4096]},
        ) from error
    if consumed_sources != set(source_by_component):
        raise HeadlessApiError(
            "activation_model_source_invalid",
            "Captured activation model sources contain an unused component",
        )
    prepared.sort(key=lambda row: str(row["component_id"]))
    return {
        "schema_version": PREPARED_MODEL_CLOSURE_SCHEMA,
        "components": prepared,
    }


class ActivationPreparer:
    """Serialize one exact preparation effect without owning activation."""

    def __init__(
        self,
        *,
        executable: Path,
        capability_root: Path,
        activation_root: Path,
        runtime_cell_id: str,
        timeout_seconds: float | None,
        publish_canonical_empty: bool = False,
    ) -> None:
        if not isinstance(runtime_cell_id, str) or re.fullmatch(
            r"[a-z][a-z0-9_.-]{0,127}", runtime_cell_id
        ) is None:
            raise ValueError("runtime_cell_id must be a bounded portable identifier")
        self._runtime_cell_id = runtime_cell_id
        self._executable = executable
        self._capability_root = capability_root
        self._activation_root = activation_root
        self._profiles = _model_preparation_profiles(capability_root)
        self._timeout_seconds = timeout_seconds
        self._publish_canonical_empty = publish_canonical_empty
        self._lock = threading.Lock()
        self._prepared: dict[str, dict[str, Any]] = {}
        # Reference validation's prepared candidate, capacity one, keyed on the
        # Deployment and model-source digests: a Draft edit changes only the
        # Program, so the candidate is reused. Leaf lock: guards the slot only.
        self._candidate_lock = threading.Lock()
        self._candidate: tuple[tuple[str, str], Any] | None = None

    def validate_program_references(
        self, *, deployment: Mapping[str, Any], model_source_closure: Mapping[str, Any] | None = None,
        model_source_closure_digest: str | None = None,
        program: Mapping[str, Any], program_content_digest: str, draft: bool,
    ) -> dict[str, Any]:
        """Build and validate one detached candidate without publication or admission.

        Exactly one of ``model_source_closure`` and ``model_source_closure_digest``
        is given. A digest names the closure of the held candidate; a digest the
        candidate slot does not hold is refused with ``model_sources_unknown``.
        """
        try:
            require_program_format(program, supported_api_version="manyforge.program.v5")
        except ProgramFormatUnsupported as error:
            raise HeadlessApiError(error.code, str(error), details=error.details) from error
        try:
            program_bytes = rfc8785.dumps(dict(program))
            deployment_bytes = rfc8785.dumps(dict(deployment))
            source_bytes = b"" if model_source_closure is None else rfc8785.dumps(dict(model_source_closure))
        except (TypeError, ValueError) as error:
            raise HeadlessApiError("activation_preparation_failed", "Candidate input is invalid") from error
        if (len(program_bytes) + len(deployment_bytes) + len(source_bytes)
                > MAX_ACTIVATION_PREPARATION_REQUEST_BYTES):
            raise HeadlessApiError("activation_preparation_request_oversized", "Candidate input exceeds its bound")
        if "sha256:" + hashlib.sha256(program_bytes).hexdigest() != program_content_digest:
            raise HeadlessApiError("activation_preparation_failed", "Program content digest does not match")
        # Apply admits a strict Program after canonical transport. Draft forest
        # preflight instead uses its existing incomplete-authoring input form.
        _validate_raw_reference_program(program if draft else json.loads(program_bytes), draft)
        try:
            import manyforge_core_py  # type: ignore[import-not-found]
        except ImportError as error:
            raise HeadlessApiError("activation_preparer_unavailable", "Reference validation is unavailable") from error
        source_digest = (model_source_closure_digest if model_source_closure is None
                         else "sha256:" + hashlib.sha256(source_bytes).hexdigest())
        key = ("sha256:" + hashlib.sha256(deployment_bytes).hexdigest(), source_digest)
        with self._candidate_lock:
            candidate = self._candidate[1] if self._candidate and self._candidate[0] == key else None
        if candidate is None and model_source_closure is None:
            raise HeadlessApiError("model_sources_unknown", "The model-source closure digest names no prepared candidate")
        try:
            if candidate is None:
                prepared = _prepare_model_closure(
                    deployment=deployment, model_source_closure=model_source_closure,
                    profiles=self._profiles,
                )
                prepared_bytes = rfc8785.dumps(prepared)
                if (len(program_bytes) + len(deployment_bytes) + len(source_bytes) + len(prepared_bytes)
                        > MAX_ACTIVATION_PREPARATION_REQUEST_BYTES):
                    raise HeadlessApiError("activation_preparation_request_oversized", "Candidate input exceeds its bound")
                candidate = manyforge_core_py.prepare_activation_candidate(
                    str(self._capability_root), deployment_bytes.decode(), source_bytes.decode(),
                    prepared_bytes.decode(), self._runtime_cell_id,
                )
                with self._candidate_lock:
                    self._candidate = (key, candidate)
            # The Program check answers with a value (OD-549 (1)): the accepted
            # diagnostics and notices, or its typed refusal.
            encoded, refusal = candidate.validate_program_references(program_bytes.decode(), draft)
            if refusal is None:
                selector_encoded = candidate.selector_facts_json()
        except manyforge_core_py.PreparedActivationCandidateError as error:
            raise HeadlessApiError("activation_preparation_failed", "Candidate materialization failed", details={"preparer_detail": str(error)[:4096]}) from error
        except manyforge_core_py.ProgramReferenceValidationIncomplete as error:
            raise HeadlessApiError("activation_preparer_unavailable", "Reference validation is unavailable") from error
        if refusal is not None:
            raise HeadlessApiError("activation_preparation_failed", "Program validation failed",
                                   cause=_program_check_refusal(refusal))
        if not isinstance(encoded, str) or len(encoded.encode("utf-8")) > _MAXIMUM_COMPILER_OUTPUT_BYTES:
            raise HeadlessApiError("activation_preparer_response_invalid", "Reference validation returned an invalid response")
        checked = _reference_check(encoded.encode("utf-8"))
        if checked is None:
            raise HeadlessApiError("activation_preparer_response_invalid", "Reference validation returned an invalid response")
        # The endpoint's own result (no error): the rows, their total and
        # whether the rows are a prefix.
        total = checked["diagnostics_total"]
        result: dict[str, Any] = {
            "diagnostics": checked["diagnostics"],
            "total_count": total,
            "truncated": total > len(checked["diagnostics"]),
            "notices": checked["notices"],
            "notices_total_count": checked["notices_total"],
        }
        if not isinstance(selector_encoded, str):
            raise HeadlessApiError("activation_preparer_response_invalid", "Candidate selectors are invalid")
        try:
            selector = json.loads(selector_encoded)
        except (TypeError, ValueError) as error:
            raise HeadlessApiError("activation_preparer_response_invalid", "Candidate selectors are invalid") from error
        if not isinstance(selector, dict) or set(selector) != {"components", "targets", "signals", "frames", "bodies", "rules"} or any(not isinstance(value, list) for value in selector.values()):
            raise HeadlessApiError("activation_preparer_response_invalid", "Candidate selectors are invalid")
        result["selector_facts"] = selector
        return result

    def _run(
        self, command: list[str], *, timeout_code: str, timeout_message: str
    ) -> tuple[int, bytes, str]:
        """Run the preparer once: (exit status, stdout, stderr text), bounded."""

        with tempfile.TemporaryFile() as stdout, tempfile.TemporaryFile() as stderr:
            try:
                completed = subprocess.run(
                    command,
                    stdin=subprocess.DEVNULL,
                    stdout=stdout,
                    stderr=stderr,
                    check=False,
                    timeout=self._timeout_seconds,
                    close_fds=True,
                )
            except subprocess.TimeoutExpired as error:
                raise HeadlessApiError(timeout_code, timeout_message) from error
            stdout_size = stdout.tell()
            stderr_size = stderr.tell()
            if (
                stdout_size > _MAXIMUM_COMPILER_OUTPUT_BYTES
                or stderr_size > _MAXIMUM_COMPILER_ERROR_BYTES
            ):
                raise HeadlessApiError(
                    "activation_preparer_output_oversized",
                    "Activation preparer output exceeded its bound",
                )
            stdout.seek(0)
            stderr.seek(0)
            output = stdout.read()
            detail = stderr.read().decode("utf-8", errors="replace").strip()
        return completed.returncode, output, detail

    @contextmanager
    def content_writer_hold(self) -> Iterator[None]:
        """Shared hold of the activation root's content writer lock.

        The same lock (`ActivationContentWriterLock`,
        `<activation root>/.activation-content.lock`) a preparation holds
        from its first content write until a prepared activation names that
        content. The Manager's content collection takes it exclusively
        without waiting and defers while any writer holds it, so content
        stored under this hold stays until the hold ends: a runtime-captured
        scene mesh is stored and committed to the Scene inside one hold.
        """

        descriptor = os.open(
            self._activation_root / ".activation-content.lock",
            os.O_RDWR | os.O_CREAT | os.O_CLOEXEC | os.O_NOFOLLOW,
            0o644,
        )
        try:
            fcntl.flock(descriptor, fcntl.LOCK_SH)
            yield
        finally:
            os.close(descriptor)

    def store_scene_mesh(self, value: bytes, *, resource_uri: str) -> str:
        """Store one runtime-captured scene mesh content-addressed (OD-335).

        The preparer's store mode writes the bytes into the activation
        raw-artifact store under its content writer lock; returns the
        ``sha256:`` content digest it printed, checked against the bytes.
        """

        digest = "sha256:" + hashlib.sha256(value).hexdigest()
        input_path: Path | None = None
        try:
            with tempfile.NamedTemporaryFile(
                mode="wb", prefix="scene-mesh-", suffix=".blob", delete=False,
            ) as input_file:
                input_file.write(value)
                input_file.flush()
                input_path = Path(input_file.name)
            returncode, output, detail = self._run(
                [
                    str(self._executable),
                    "--store-scene-mesh",
                    str(input_path),
                    "--activation-root",
                    str(self._activation_root),
                ],
                timeout_code="scene_mesh_unavailable",
                timeout_message=f"Storing scene mesh {resource_uri!r} timed out",
            )
        finally:
            if input_path is not None:
                input_path.unlink(missing_ok=True)
        if returncode != 0:
            raise HeadlessApiError(
                "scene_mesh_unavailable",
                f"Scene mesh {resource_uri!r} could not be stored",
                details={"preparer_detail": detail[:4096]},
            )
        try:
            stored = json.loads(output.decode("utf-8", errors="strict"))
        except (UnicodeError, ValueError):
            stored = None
        if stored != {"byte_size": len(value), "content_digest": digest}:
            raise HeadlessApiError(
                "activation_preparer_response_invalid",
                f"Activation preparer stored scene mesh {resource_uri!r} with a "
                "divergent identity",
            )
        return digest

    def prepared_value(self, prepared_activation_id: str) -> dict[str, Any] | None:
        """Return the capacity-one immutable activation receipt."""

        with self._lock:
            value = self._prepared.get(prepared_activation_id)
            return None if value is None else deepcopy(value)

    def release(self, prepared_activation_id: str) -> None:
        """Release an accepted, refused, or cancelled preparation explicitly."""

        with self._lock:
            self._prepared.pop(prepared_activation_id, None)

    def prepare(
        self,
        *,
        source_document_digest: str,
        scenario_id: str,
        project_path: str,
        captured_input_digest: str,
        deployment: Mapping[str, Any],
        model_source_closure: Mapping[str, Any],
        scene_mesh_closure: Mapping[str, Any],
        program: Mapping[str, Any] | None,
    ) -> dict[str, Any]:
        origin = {"kind": "scenario", "scenario_id": scenario_id,
                  "source_document_digest": source_document_digest,
                  "project_path": project_path}

        def request_value() -> dict[str, Any]:
            prepared_model_closure = _prepare_model_closure(
                deployment=deployment, model_source_closure=model_source_closure,
                profiles=self._profiles,
            )
            return {
                "schema_version": "manyforge.activation_preparation_request.v5",
                "runtime_cell_id": self._runtime_cell_id,
                "source_document_digest": source_document_digest,
                "scenario_id": scenario_id,
                "project_path": project_path,
                "captured_input_digest": captured_input_digest,
                "deployment": dict(deployment),
                "model_source_closure": dict(model_source_closure),
                "prepared_model_closure": prepared_model_closure,
                "scene_mesh_closure": dict(scene_mesh_closure),
                "program": dict(program) if program is not None else None,
            }

        return self._prepare(request_value, origin, captured_input_digest)

    def _prepare(
        self, request_value: Callable[[], dict[str, Any]], origin: dict[str, Any],
        captured_input_digest: str,
    ) -> dict[str, Any]:
        if not self._lock.acquire(blocking=False):
            raise HeadlessApiError(
                "activation_preparer_busy",
                "another activation input is already being prepared",
            )
        input_path: Path | None = None
        try:
            request = request_value()
            captured_program = request["program"]
            if captured_program is not None:
                try:
                    require_program_format(captured_program, supported_api_version="manyforge.program.v5")
                except ProgramFormatUnsupported as error:
                    raise HeadlessApiError(error.code, str(error), details=error.details) from error
            _require_admitted_program({
                "program_revision": captured_program.get("program_revision") if captured_program is not None else None,
                "activation_payload": {"program": captured_program},
            })
            encoded = rfc8785.dumps(request)
            if len(encoded) > MAX_ACTIVATION_PREPARATION_REQUEST_BYTES:
                raise HeadlessApiError(
                    "activation_preparation_request_oversized",
                    "Activation preparation request exceeded its encoded bound",
                )
            with tempfile.NamedTemporaryFile(
                mode="wb",
                prefix="activation-preparation-",
                suffix=".json",
                delete=False,
            ) as input_file:
                input_file.write(encoded)
                input_file.flush()
                input_path = Path(input_file.name)
            command = [
                str(self._executable),
                "--input",
                str(input_path),
                "--capability-root",
                str(self._capability_root),
                "--activation-root",
                str(self._activation_root),
            ]
            if self._publish_canonical_empty:
                command.append("--publish-canonical-empty")
            returncode, output, detail = self._run(
                command, timeout_code="activation_preparation_timeout",
                timeout_message="Activation preparation timed out",
            )
            if returncode != 0:
                typed_refusal = _typed_refusal(output)
                contract_refusal = _contract_refusal(typed_refusal)
                if contract_refusal is not None:
                    code, details = contract_refusal
                    raise HeadlessApiError(code, _TYPED_CONTRACT_MESSAGES[code], details=details)
                if (typed_refusal is not None
                        and typed_refusal["code"] == "program_reference_validation_failed"):
                    # The preparer's typed refusal whole (its kept diagnostics
                    # and their total, OD-549 (3)): the Apply's record keeps
                    # it, carriers pass it (OD-547 (1)).
                    raise HeadlessApiError.from_typed(typed_refusal)
                logging.getLogger(__name__).error(
                    "Activation preparation failed: runtime=%s origin_kind=%s origin_id=%s "
                    "input=%s refusal=%s refusal_details=%s detail=%s",
                    self._runtime_cell_id,
                    origin["kind"],
                    origin.get("scenario_id", origin.get("cell_id")),
                    captured_input_digest,
                    typed_refusal["code"] if typed_refusal is not None else None,
                    json.dumps(typed_refusal.get("details"), sort_keys=True)[:2048]
                    if typed_refusal is not None else None,
                    detail[:4096],
                )
                raise HeadlessApiError(
                    "activation_preparation_failed",
                    "Activation preparation failed",
                    details={"preparer_detail": detail[:4096]},
                    cause=typed_refusal,
                )
            try:
                receipt = json.loads(output.decode("utf-8", errors="strict"))
            except (UnicodeError, ValueError) as error:
                raise HeadlessApiError(
                    "activation_preparer_response_invalid",
                    "Activation preparer returned invalid JSON",
                ) from error
            if (
                not isinstance(receipt, dict)
                or set(receipt) != _RECEIPT_FIELDS
                or receipt.get("schema_version")
                != "manyforge.prepared_activation_input.v8"
                or receipt.get("origin") != origin
                or receipt.get("captured_input_digest") != captured_input_digest
                or not isinstance(receipt.get("prepared_activation_id"), str)
            ):
                raise HeadlessApiError(
                    "activation_preparer_response_invalid",
                    "Activation preparer returned a divergent result",
                )
            value = _require_stored_product(
                receipt,
                _read_stored_prepared_activation(
                    self._activation_root, receipt["prepared_activation_id"]
                ),
            )
            if value["activation_payload"].get("program") != captured_program:
                raise HeadlessApiError(
                    "activation_preparer_response_invalid",
                    "Activation preparer returned a divergent Program",
                )
            self._prepared = {receipt["prepared_activation_id"]: receipt}
            return deepcopy(receipt)
        finally:
            if input_path is not None:
                input_path.unlink(missing_ok=True)
            self._lock.release()
