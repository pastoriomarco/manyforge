"""Editable Scenario documents with atomic, sandboxed persistence."""

from __future__ import annotations

from copy import deepcopy
import json
import os
from pathlib import Path
from pathlib import PurePosixPath
import re
import shutil
import stat
from typing import TYPE_CHECKING, Any, NoReturn
import uuid

from manyforge_behavior.canonical_artifact import (
    MAX_DOCUMENT_BYTES,
    StrictArtifactError,
    canonical_json_bytes,
    load_strict_json_yaml_bytes,
    raw_sha256_digest,
)
from manyforge_behavior.catalog import EDITED_OUTSIDE_MANYFORGE
from manyforge_behavior.model_source_capture import (
    MAX_ARTIFACT_BYTES,
    MAX_XML_BYTES,
    ModelSourceCaptureError,
    capture_deployment_model_sources,
    decode_model_source_artifact,
)
from manyforge_behavior.model_source_capture import (
    SceneMeshPathError,
    perception_workpiece_models,
    program_scene_mesh_shapes,
    read_scene_mesh,
)
from manyforge_behavior.project_paths import (
    SCENARIO_NAME_MAX,
    SCENARIO_NAME_PATTERN,
    ProjectPathRule,
)
from .security import (
    SCENARIO_PROJECT_READ_ONLY_MESSAGE,
    UNTITLED_SCENARIO_PATH,
    inside_untitled_scenario,
    is_path_within_roots,
    normalize_allowed_roots,
)
from .deployment_intent import (
    DeploymentIntentError,
    jaw_meshes,
    rebase_deployment_intent_sources,
    validate_deployment_intent,
)

if TYPE_CHECKING:
    from .authoring_admission import OperationEffects


SCENARIO_API_VERSION = "manyforge.scenario.authoring.v4"
SCENARIO_PROJECT_API_VERSION = "manyforge.scenario.project.v3"
SCENARIO_MANIFEST = "scenario.yaml"
SCENARIO_PROJECT_MEMBERS = {
    "deployment_draft": "deployment.yaml",
    "program_draft": "program.yaml",
}
# Scenario parameter overrides were removed (single source of truth: Program
# parameter defaults). The former member and versions are refused, never read.
_REMOVED_OVERRIDES_MEMBER = "overrides.yaml"
_REMOVED_OVERRIDES_MESSAGE = (
    "Scenario parameter overrides (overrides.yaml) were removed; Program "
    "parameters always take their Program defaults. Move any needed value into "
    "the Program parameter default, delete overrides.yaml and recreate the "
    "project with this ManyForge version (maintained examples are regenerated "
    "by their tools)"
)


def _refuse_removed_overrides_member(directory_fd: int, *, source: str) -> None:
    try:
        os.stat(_REMOVED_OVERRIDES_MEMBER, dir_fd=directory_fd, follow_symlinks=False)
    except FileNotFoundError:
        return
    _fail(
        "scenario_artifact_version_unsupported",
        f"{source}: {_REMOVED_OVERRIDES_MESSAGE}",
        status_code=409,
    )


def _refuse_removed_assignment_member(directory_fd: int, *, source: str) -> None:
    try:
        os.stat("assignment.yaml", dir_fd=directory_fd, follow_symlinks=False)
    except FileNotFoundError:
        return
    _fail(
        "scenario_artifact_version_unsupported",
        f"{source}: assignment.yaml is unsupported; re-author the Scenario with direct references",
        status_code=409,
    )
SCENARIO_SAVE_MARKER = ".manyforge-save-pending.json"
# Save failed after it created the project or published a file in it.
SCENARIO_SAVE_INCOMPLETE = "scenario_artifact_save_incomplete"
SCENARIO_SOURCE_SNAPSHOT_VERSION = "manyforge.scenario.source_snapshot.v1"
SCENARIO_PROJECT_SUFFIX = ".scenario"
_SCENARIO_NAME = re.compile(SCENARIO_NAME_PATTERN)
# Folders Upgrade and load leaves next to a project (scenario_upgrade): the
# backup `<name>.scenario.before-<version>-<UTC time>` and a hidden staging
# copy `.<name>.scenario.upgrade-<hex>`. The Load list does not show them.
SCENARIO_BACKUP_INFIX = f"{SCENARIO_PROJECT_SUFFIX}.before-"
SCENARIO_STAGING_INFIX = f"{SCENARIO_PROJECT_SUFFIX}.upgrade-"


def scenario_upgrade_folder(name: str) -> bool:
    """Whether a folder name is an upgrade backup or staging copy."""

    return SCENARIO_BACKUP_INFIX in name or (
        name.startswith(".") and SCENARIO_STAGING_INFIX in name
    )
# The one built-in empty Scenario that New opens (``UNTITLED_SCENARIO_PATH``,
# defined with the shared write guard in ``security``) is package data,
# readable outside the allowed roots and never written: Save As places it
# elsewhere.
_STATUS_VALUES = frozenset({"ready", "incomplete", "unknown"})


class ScenarioArtifactError(RuntimeError):
    def __init__(
        self, code: str, message: str, *, status_code: int = 400,
        details: dict[str, Any] | None = None,
    ) -> None:
        super().__init__(message)
        self.code = code
        self.status_code = status_code
        self.details = details


def _fail(code: str, message: str, *, status_code: int = 400) -> NoReturn:
    raise ScenarioArtifactError(code, message, status_code=status_code)


def require_unapplied_edits_excluded(unapplied: bool, confirmed: bool) -> None:
    """Save writes only what is applied, so every saved Scenario reopens
    (OD-365): with unapplied Draft edits it needs the caller's explicit
    confirmation that they are left out."""

    if unapplied and not confirmed:
        _fail(
            "scenario_save_unapplied_edits",
            "Saves the applied state; your unapplied Draft edits are not "
            "included. Apply first to save them.",
            status_code=409,
        )


def _roots(values: list[str]) -> list[str]:
    roots = normalize_allowed_roots(values)
    if not roots:
        _fail(
            "scenario_artifact_roots_unavailable",
            "no Scenario directory is configured",
            status_code=503,
        )
    return roots


def scenario_name_valid(name: Any) -> bool:
    """Whether *name* follows the one Scenario naming rule."""

    return type(name) is str and _SCENARIO_NAME.fullmatch(name) is not None


def require_scenario_project_identity(
    folder: str | Path, scenario_id: Any, name: Any, *, source: str
) -> None:
    """One name: folder ``<name>.scenario``, and scenario_id == name == <name>."""

    folder_name = Path(folder).name
    stem = (
        folder_name[: -len(SCENARIO_PROJECT_SUFFIX)]
        if folder_name.endswith(SCENARIO_PROJECT_SUFFIX)
        else None
    )
    if stem is None or not scenario_name_valid(stem) or scenario_id != stem or name != stem:
        _fail(
            "scenario_project_name_invalid",
            f"{source}: a Scenario project must be a folder '<name>.scenario' whose "
            "scenario_id and name both equal <name> (letters, digits, '_' or '-', "
            f"starting with a letter or digit, at most {SCENARIO_NAME_MAX} "
            f"characters); found folder {folder_name!r}, scenario_id "
            f"{scenario_id!r}, name {name!r}",
        )


def scenario_project_read_only(path: str | Path | None) -> bool:
    """Whether *path* is the built-in Untitled Scenario (never saved in place)."""

    return path is not None and Path(path) == UNTITLED_SCENARIO_PATH


def _readable_project(path: Path, roots: list[str]) -> bool:
    return path == UNTITLED_SCENARIO_PATH or is_path_within_roots(path, roots)


def scenario_project_stem(path: str | Path) -> str:
    """The Scenario name a project folder shows: its name without ``.scenario``."""

    folder = Path(path).name
    if folder.endswith(SCENARIO_PROJECT_SUFFIX) and len(folder) > len(
        SCENARIO_PROJECT_SUFFIX
    ):
        return folder[: -len(SCENARIO_PROJECT_SUFFIX)]
    return folder


def scenario_project_path(directory: str, name: str) -> str:
    """Return ``<directory>/<name>.scenario`` for one valid Scenario name."""

    if not scenario_name_valid(name):
        _fail(
            "scenario_name_invalid",
            "Scenario name must use letters, digits, '_' or '-', start with a "
            f"letter or digit, and have at most {SCENARIO_NAME_MAX} characters",
        )
    if type(directory) is not str or not directory.strip() or "\x00" in directory:
        _fail("scenario_artifact_path_invalid", "invalid Scenario directory")
    return str(Path(directory).expanduser() / f"{name}{SCENARIO_PROJECT_SUFFIX}")


def scenario_content_digest(
    program_draft: dict[str, Any] | None,
    deployment_draft: dict[str, Any] | None,
) -> str:
    try:
        return raw_sha256_digest(
            canonical_json_bytes(
                {
                    "program_draft": program_draft,
                    "deployment_draft": deployment_draft,
                }
            )
        )
    except StrictArtifactError as error:
        _fail("scenario_artifact_invalid", str(error))


def build_scenario_document(
    *,
    scenario_id: str,
    name: str,
    description: str,
    program_draft: dict[str, Any] | None,
    deployment_draft: dict[str, Any] | None,
    manyforge_version: str,
    last_known_status: str,
) -> dict[str, Any]:
    digest = scenario_content_digest(
        program_draft,
        deployment_draft,
    )
    document: dict[str, Any] = {
        "api_version": SCENARIO_API_VERSION,
        "scenario_id": scenario_id,
        "name": name,
        "description": description,
        "program_draft": deepcopy(program_draft),
        "deployment_draft": deepcopy(deployment_draft),
        "saved_status": {
            "manyforge_version": manyforge_version,
            "last_known_status": last_known_status,
            "checked_content_digest": digest,
        },
    }
    return validate_scenario_document(document, source="<scenario-save>")


def _validate_saved_status(value: Any, *, source: str) -> dict[str, str]:
    if type(value) is not dict or set(value) != {
        "manyforge_version",
        "last_known_status",
        "checked_content_digest",
    }:
        _fail("scenario_artifact_invalid", f"{source}: saved_status is invalid")
    if (
        type(value["manyforge_version"]) is not str
        or not value["manyforge_version"]
        or len(value["manyforge_version"]) > 128
        or value["last_known_status"] not in _STATUS_VALUES
        or type(value["checked_content_digest"]) is not str
        or not re.fullmatch(r"sha256:[0-9a-f]{64}", value["checked_content_digest"])
    ):
        _fail("scenario_artifact_invalid", f"{source}: saved_status fields are invalid")
    return deepcopy(value)


# Fields a Scenario's documents no longer carry: the Scenario has one identity,
# its project folder name, and one description (OD-369).
_DROPPED_DOCUMENT_FIELDS = {
    "program_draft": ("program_id", "name", "description"),
    "deployment_draft": ("deployment_artifact_id", "name", "description"),
}


def _refuse_dropped_fields(value: dict[str, Any], *, source: str) -> None:
    found = [
        f"{SCENARIO_PROJECT_MEMBERS[member]}: {field}"
        for member, fields in _DROPPED_DOCUMENT_FIELDS.items()
        if isinstance(value.get(member), dict)
        for field in fields
        if field in value[member]
    ]
    # The hand-authored compatibility labels were removed (OD-643): what a
    # Program needs is checked against the cell itself. The member (with the
    # lane labels it once held) is refused here with the same code.
    found += [
        f"{SCENARIO_PROJECT_MEMBERS[member]}: compatibility"
        for member in _DROPPED_DOCUMENT_FIELDS
        if isinstance(value.get(member), dict) and "compatibility" in value[member]
    ]
    if found:
        _fail(
            "scenario_document_dropped_fields",
            f"{source}: {', '.join(found)} are no longer part of a Scenario; "
            "use Upgrade and load, or convert it with scripts/convert_scenarios_od369.py",
        )


_RETIRED_PROGRAM_PROFILE = "composable-cell-v1"


def _refuse_retired_profile(value: dict[str, Any], *, source: str) -> None:
    program = value.get("program_draft")
    if isinstance(program, dict) and program.get("program_profile") == _RETIRED_PROGRAM_PROFILE:
        _fail(
            "scenario_program_profile_renamed",
            f"{source}: program.yaml: program_profile {_RETIRED_PROGRAM_PROFILE} is now "
            "manyforge-cell-v1; convert it with scripts/convert_scenarios_od369.py",
        )


def validate_scenario_document(
    value: Any,
    *,
    source: str,
) -> dict[str, Any]:
    expected = {
        "api_version",
        "scenario_id",
        "name",
        "description",
        "program_draft",
        "deployment_draft",
        "saved_status",
    }
    if type(value) is not dict:
        _fail("scenario_artifact_invalid", f"{source}: Scenario must be an object")
    if value.get("api_version") != SCENARIO_API_VERSION:
        _fail(
            "scenario_artifact_version_unsupported",
            f"{source}: unsupported Scenario version {value.get('api_version')!r}; "
            "re-author the Scenario with direct references",
        )
    if "typed_parameter_overrides" in value:
        _fail(
            "scenario_artifact_version_unsupported",
            f"{source}: {_REMOVED_OVERRIDES_MESSAGE}",
        )
    if set(value) != expected:
        _fail(
            "scenario_artifact_invalid",
            f"{source}: Scenario fields do not match {SCENARIO_API_VERSION}",
        )
    _refuse_dropped_fields(value, source=source)
    _refuse_retired_profile(value, source=source)
    scenario_id = value["scenario_id"]
    name = value["name"]
    description = value["description"]
    program = value["program_draft"]
    deployment = value["deployment_draft"]
    saved = _validate_saved_status(value["saved_status"], source=source)
    if not scenario_name_valid(scenario_id):
        _fail(
            "scenario_artifact_invalid",
            f"{source}: scenario_id must be a valid Scenario name",
        )
    if type(name) is not str or not name.strip() or len(name) > 256:
        _fail("scenario_artifact_invalid", f"{source}: name is invalid")
    if type(description) is not str or len(description) > 4096:
        _fail("scenario_artifact_invalid", f"{source}: description is invalid")
    if program is not None and type(program) is not dict:
        _fail(
            "scenario_artifact_invalid",
            f"{source}: program_draft must be an object or null",
        )
    if deployment is not None:
        try:
            deployment = validate_deployment_intent(
                deployment, source=f"{source}: deployment.yaml"
            )
        except DeploymentIntentError as error:
            _fail("scenario_deployment_intent_invalid", str(error))
    try:
        canonical_json_bytes(value)
    except StrictArtifactError as error:
        _fail("scenario_artifact_invalid", f"{source}: {error}")
    normalized = deepcopy(value)
    normalized["deployment_draft"] = deepcopy(deployment)
    return normalized


def _json_bytes(value: Any, *, label: str) -> bytes:
    # Sorted keys keep one byte form for one content, matching the maintained
    # Scenario generators, so saving unchanged content never rewrites a file.
    try:
        canonical_json_bytes(value)
        raw = (
            json.dumps(value, indent=2, ensure_ascii=False, sort_keys=True) + "\n"
        ).encode("utf-8")
    except (StrictArtifactError, TypeError, ValueError) as error:
        _fail("scenario_artifact_invalid", f"{label}: {error}")
    if len(raw) > MAX_DOCUMENT_BYTES:
        _fail(
            "scenario_artifact_oversized",
            f"{label} exceeds the document byte limit",
            status_code=413,
        )
    return raw


def _project_payload(
    document: dict[str, Any],
    *,
    source_snapshot: dict[str, Any] | None = None,
) -> tuple[dict[str, bytes], bytes]:
    normalized = validate_scenario_document(document, source="<scenario-save>")
    member_bytes = {
        filename: _json_bytes(normalized[field], label=filename)
        for field, filename in SCENARIO_PROJECT_MEMBERS.items()
    }
    if sum(map(len, member_bytes.values())) > MAX_DOCUMENT_BYTES:
        _fail(
            "scenario_artifact_oversized",
            "Scenario project members exceed the document byte limit",
            status_code=413,
        )
    manifest = {
        "api_version": SCENARIO_PROJECT_API_VERSION,
        "scenario_id": normalized["scenario_id"],
        "name": normalized["name"],
        "description": normalized["description"],
        "content": {
            "deployment_present": normalized["deployment_draft"] is not None,
            "program_present": normalized["program_draft"] is not None,
        },
        "members": {
            filename: raw_sha256_digest(raw)
            for filename, raw in sorted(member_bytes.items())
        },
        "source_snapshot": source_snapshot,
        "saved_status": deepcopy(normalized["saved_status"]),
    }
    return member_bytes, _json_bytes(manifest, label=SCENARIO_MANIFEST)


def _validate_project_manifest(value: Any, *, source: str) -> dict[str, Any]:
    expected = {
        "api_version",
        "scenario_id",
        "name",
        "description",
        "content",
        "members",
        "source_snapshot",
        "saved_status",
    }
    if type(value) is not dict or set(value) != expected:
        _fail("scenario_artifact_invalid", f"{source}: invalid Scenario manifest")
    if value["api_version"] == "manyforge.scenario.project.v1":
        _fail(
            "scenario_artifact_version_unsupported",
            f"{source}: Scenario project version 'manyforge.scenario.project.v1' "
            f"is unsupported: {_REMOVED_OVERRIDES_MESSAGE}",
        )
    if value["api_version"] != SCENARIO_PROJECT_API_VERSION:
        _fail(
            "scenario_artifact_version_unsupported",
            f"{source}: unsupported Scenario project version {value['api_version']!r}; "
            "re-author the Scenario with direct references",
        )
    scenario_id = value["scenario_id"]
    if not scenario_name_valid(scenario_id):
        _fail("scenario_artifact_invalid", f"{source}: scenario_id is invalid")
    if type(value["name"]) is not str or not value["name"].strip() or len(value["name"]) > 256:
        _fail("scenario_artifact_invalid", f"{source}: name is invalid")
    if type(value["description"]) is not str or len(value["description"]) > 4096:
        _fail("scenario_artifact_invalid", f"{source}: description is invalid")
    content = value["content"]
    if type(content) is not dict or set(content) != {
        "deployment_present",
        "program_present",
    } or any(type(item) is not bool for item in content.values()):
        _fail("scenario_artifact_invalid", f"{source}: content flags are invalid")
    members = value["members"]
    expected_members = set(SCENARIO_PROJECT_MEMBERS.values())
    if type(members) is not dict or set(members) != expected_members:
        _fail("scenario_artifact_invalid", f"{source}: member table is invalid")
    if any(
        type(digest) is not str
        or re.fullmatch(r"sha256:[0-9a-f]{64}", digest) is None
        for digest in members.values()
    ):
        _fail("scenario_artifact_invalid", f"{source}: member digest is invalid")
    snapshot = value["source_snapshot"]
    if snapshot is not None:
        if (
            type(snapshot) is not dict
            or set(snapshot) != {"schema_version", "entries"}
            or snapshot.get("schema_version") != SCENARIO_SOURCE_SNAPSHOT_VERSION
            or type(snapshot.get("entries")) is not list
        ):
            _fail("scenario_artifact_invalid", f"{source}: source snapshot is invalid")
        previous_key = ""
        for entry in snapshot["entries"]:
            if (
                type(entry) is not dict
                or set(entry) != {"content_digest", "source_id"}
                or type(entry.get("source_id")) is not str
                or not entry["source_id"]
                or entry["source_id"] <= previous_key
                or type(entry.get("content_digest")) is not str
                or re.fullmatch(r"sha256:[0-9a-f]{64}", entry["content_digest"])
                is None
            ):
                _fail(
                    "scenario_artifact_invalid",
                    f"{source}: source snapshot contains an invalid entry",
                )
            previous_key = entry["source_id"]
    normalized = deepcopy(value)
    normalized["saved_status"] = _validate_saved_status(
        value["saved_status"], source=source
    )
    try:
        canonical_json_bytes(normalized)
    except StrictArtifactError as error:
        _fail("scenario_artifact_invalid", f"{source}: {error}")
    return normalized


def _source_snapshot(
    deployment: dict[str, Any] | None,
    *,
    project_root: Path,
    roots: list[str],
) -> tuple[dict[str, Any] | None, dict[str, Any] | None]:
    """Capture the admitted model closure and its small advisory identity table."""

    if deployment is None:
        return None, None
    try:
        closure = capture_deployment_model_sources(
            deployment, project_root=project_root, paths=ProjectPathRule(roots)
        )
    except ModelSourceCaptureError as error:
        _fail(error.code or "scenario_source_invalid", str(error), status_code=409)
    entries: list[dict[str, str]] = []
    for component in closure["components"]:
        component_id = component["component_id"]
        for name, artifact in sorted(component["entrypoints"].items()):
            entries.append(
                {
                    "source_id": f"component:{component_id}:{name}",
                    "content_digest": artifact["content_digest"],
                }
            )
        for artifact in component["resources"]:
            entries.append(
                {
                    "source_id": (
                        f"component:{component_id}:resource:{artifact['logical_uri']}"
                    ),
                    "content_digest": artifact["content_digest"],
                }
            )
    entries.sort(key=lambda row: row["source_id"])
    return (
        {"schema_version": SCENARIO_SOURCE_SNAPSHOT_VERSION, "entries": entries},
        closure,
    )


def _source_change_diagnostics(
    saved: dict[str, Any] | None,
    current: dict[str, Any] | None,
) -> list[dict[str, str]]:
    if saved is None and current is None:
        return []
    saved_rows = {
        row["source_id"]: row["content_digest"]
        for row in ([] if saved is None else saved["entries"])
    }
    current_rows = {
        row["source_id"]: row["content_digest"]
        for row in ([] if current is None else current["entries"])
    }
    diagnostics: list[dict[str, str]] = []
    for source_id in sorted(saved_rows.keys() | current_rows.keys()):
        before = saved_rows.get(source_id)
        after = current_rows.get(source_id)
        if before == after:
            continue
        diagnostics.append(
            {
                "code": "scenario_source_changed",
                "source_id": source_id,
                "message": (
                    "Referenced source was added"
                    if before is None
                    else "Referenced source is no longer required"
                    if after is None
                    else "Referenced source content changed"
                ),
            }
        )
    return diagnostics


def _edited_outside_diagnostics(
    saved: dict[str, Any],
    current: dict[str, str],
) -> list[dict[str, str]]:
    """Members whose bytes differ from the manifest Save wrote: a warning, the
    project still loads and its current content is what is captured."""

    return [
        {
            "code": EDITED_OUTSIDE_MANYFORGE,
            "source_id": f"member:{filename}",
            "message": "Edited outside ManyForge since the last Save",
        }
        for filename, digest in sorted(current.items())
        if saved.get(filename) != digest
    ]


def _existing_project(raw_path: str, roots: list[str]) -> Path:
    candidate = Path(raw_path).expanduser()
    try:
        if candidate.is_symlink():
            _fail("scenario_artifact_path_invalid", "Scenario project must not be a symlink")
        resolved = candidate.resolve(strict=True)
    except FileNotFoundError:
        _fail("scenario_artifact_path_invalid", "Scenario project not found", status_code=404)
    except (OSError, RuntimeError, ValueError) as error:
        _fail("scenario_artifact_path_invalid", str(error))
    if not resolved.is_dir():
        _fail("scenario_artifact_path_invalid", "Scenario project is not a directory")
    if not _readable_project(resolved, roots):
        _fail(
            "scenario_artifact_path_invalid",
            "Scenario project is outside allowed roots",
            status_code=403,
        )
    return resolved


def _read_regular_at(directory_fd: int, name: str, *, source: str) -> bytes:
    descriptor = -1
    try:
        descriptor = os.open(
            name,
            os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW,
            dir_fd=directory_fd,
        )
        metadata = os.fstat(descriptor)
        if not stat.S_ISREG(metadata.st_mode):
            _fail("scenario_artifact_invalid", f"{source}: member is not a regular file")
        if metadata.st_size > MAX_DOCUMENT_BYTES:
            _fail(
                "scenario_artifact_oversized",
                f"{source}: member exceeds the document byte limit",
                status_code=413,
            )
        chunks: list[bytes] = []
        remaining = MAX_DOCUMENT_BYTES + 1
        while remaining:
            chunk = os.read(descriptor, min(1024 * 1024, remaining))
            if not chunk:
                break
            chunks.append(chunk)
            remaining -= len(chunk)
        raw = b"".join(chunks)
        if len(raw) > MAX_DOCUMENT_BYTES:
            _fail(
                "scenario_artifact_oversized",
                f"{source}: member exceeds the document byte limit",
                status_code=413,
            )
        return raw
    except FileNotFoundError:
        _fail(
            "scenario_project_incomplete",
            f"{source}: required project member is missing",
            status_code=409,
        )
    except OSError as error:
        _fail("scenario_artifact_invalid", f"{source}: {error}")
    finally:
        if descriptor >= 0:
            os.close(descriptor)


def _load_project_member(raw: bytes, *, source: str, nullable: bool) -> Any:
    if nullable and raw.strip() == b"null":
        return None
    return load_strict_json_yaml_bytes(raw, source=source)


def _capture_project(
    raw_path: str,
    *,
    allowed_roots: list[str],
    read_roots: list[str] | None = None,
) -> tuple[dict[str, Any], str, str, bool, list[dict[str, str]]]:
    """``allowed_roots`` hold the project; its model sources resolve under
    ``read_roots`` (by default the same folders)."""

    roots = _roots(allowed_roots)
    source_roots = roots if read_roots is None else _roots(read_roots)
    project = _existing_project(raw_path, roots)
    directory_fd = -1
    try:
        directory_fd = os.open(
            project, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW
        )
        actual = Path(f"/proc/self/fd/{directory_fd}").resolve(strict=True)
        if actual != project or not _readable_project(actual, roots):
            _fail("scenario_artifact_changed", "Scenario project changed", status_code=409)
        try:
            os.stat(SCENARIO_SAVE_MARKER, dir_fd=directory_fd, follow_symlinks=False)
        except FileNotFoundError:
            pass
        else:
            _fail(
                "scenario_project_save_interrupted",
                "Scenario project contains an interrupted application save",
                status_code=409,
            )
        manifest_raw = _read_regular_at(
            directory_fd,
            SCENARIO_MANIFEST,
            source=str(project / SCENARIO_MANIFEST),
        )
        try:
            manifest_value = load_strict_json_yaml_bytes(
                manifest_raw, source=str(project / SCENARIO_MANIFEST)
            )
        except StrictArtifactError as error:
            _fail("scenario_artifact_invalid", str(error))
        manifest = _validate_project_manifest(
            manifest_value, source=str(project / SCENARIO_MANIFEST)
        )
        require_scenario_project_identity(
            project, manifest["scenario_id"], manifest["name"], source=str(project)
        )
        _refuse_removed_overrides_member(directory_fd, source=str(project))
        _refuse_removed_assignment_member(directory_fd, source=str(project))
        member_values: dict[str, Any] = {}
        member_digests: dict[str, str] = {}
        total_bytes = len(manifest_raw)
        for field, filename in SCENARIO_PROJECT_MEMBERS.items():
            raw = _read_regular_at(
                directory_fd, filename, source=str(project / filename)
            )
            total_bytes += len(raw)
            if total_bytes > MAX_DOCUMENT_BYTES:
                _fail(
                    "scenario_artifact_oversized",
                    "Scenario project exceeds the document byte limit",
                    status_code=413,
                )
            try:
                member_values[field] = _load_project_member(
                    raw, source=str(project / filename), nullable=True
                )
            except StrictArtifactError as error:
                _fail("scenario_artifact_invalid", str(error))
            member_digests[filename] = raw_sha256_digest(raw)
        document = validate_scenario_document(
            {
                "api_version": SCENARIO_API_VERSION,
                "scenario_id": manifest["scenario_id"],
                "name": manifest["name"],
                "description": manifest["description"],
                **member_values,
                "saved_status": manifest["saved_status"],
            },
            source=str(project),
        )
        current_digest = scenario_content_digest(
            document["program_draft"],
            document["deployment_draft"],
        )
        actual_presence = {
            "deployment_present": document["deployment_draft"] is not None,
            "program_present": document["program_draft"] is not None,
        }
        changed = (
            member_digests != manifest["members"]
            or actual_presence != manifest["content"]
            or current_digest != manifest["saved_status"]["checked_content_digest"]
        )
        current_snapshot, _ = _source_snapshot(
            document["deployment_draft"], project_root=project, roots=source_roots
        )
        source_diagnostics = _edited_outside_diagnostics(
            manifest["members"], member_digests
        ) + _source_change_diagnostics(manifest["source_snapshot"], current_snapshot)
        capture_digest = raw_sha256_digest(
            canonical_json_bytes(
                {
                    "manifest": raw_sha256_digest(manifest_raw),
                    "members": member_digests,
                }
            )
        )
        return document, str(project), capture_digest, changed, source_diagnostics
    finally:
        if directory_fd >= 0:
            os.close(directory_fd)


def load_scenario_artifact(
    raw_path: str,
    *,
    allowed_roots: list[str],
) -> tuple[dict[str, Any], str]:
    document, source, _, _, _ = _capture_project(
        raw_path, allowed_roots=allowed_roots
    )
    return document, source


def capture_scenario_artifact(
    raw_path: str,
    *,
    allowed_roots: list[str],
    read_roots: list[str] | None = None,
) -> tuple[dict[str, Any], str, str]:
    """Capture one complete fixed-member Scenario project exactly once.

    The project lies in ``allowed_roots``; its model sources resolve under
    ``read_roots`` (by default the same folders)."""

    document, source, digest, _, _ = _capture_project(
        raw_path, allowed_roots=allowed_roots, read_roots=read_roots
    )
    return document, source, digest


def capture_scenario_artifact_with_diagnostics(
    raw_path: str,
    *,
    allowed_roots: list[str],
) -> tuple[dict[str, Any], str, str, list[dict[str, str]]]:
    """Capture one project and report advisory changes in referenced sources."""

    document, source, digest, _, diagnostics = _capture_project(
        raw_path, allowed_roots=allowed_roots
    )
    return document, source, digest, diagnostics


def _replace_regular_at(directory_fd: int, name: str, raw: bytes) -> None:
    temporary = f".{name}.tmp-{uuid.uuid4().hex}"
    descriptor = -1
    temporary_exists = False
    try:
        try:
            existing = os.stat(name, dir_fd=directory_fd, follow_symlinks=False)
        except FileNotFoundError:
            existing = None
        if existing is not None and not stat.S_ISREG(existing.st_mode):
            _fail(
                "scenario_artifact_target_invalid",
                f"Scenario project member {name} is not a regular file",
            )
        mode = stat.S_IMODE(existing.st_mode) if existing is not None else 0o644
        descriptor = os.open(
            temporary,
            os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC | os.O_NOFOLLOW,
            mode,
            dir_fd=directory_fd,
        )
        temporary_exists = True
        view = memoryview(raw)
        while view:
            written = os.write(descriptor, view)
            if written <= 0:
                _fail("scenario_artifact_write_failed", "write made no progress")
            view = view[written:]
        os.fsync(descriptor)
        os.close(descriptor)
        descriptor = -1
        os.replace(
            temporary, name, src_dir_fd=directory_fd, dst_dir_fd=directory_fd
        )
        temporary_exists = False
    finally:
        if descriptor >= 0:
            os.close(descriptor)
        if temporary_exists:
            try:
                os.unlink(temporary, dir_fd=directory_fd)
            except OSError:
                pass


def _writable_project(raw_path: str, roots: list[str]) -> tuple[Path, Path]:
    try:
        target = Path(raw_path).expanduser()
    except (RuntimeError, TypeError, ValueError):
        _fail("scenario_artifact_path_invalid", "invalid Scenario path")
    try:
        parent = target.parent.resolve(strict=True)
    except FileNotFoundError:
        _fail(
            "scenario_artifact_path_invalid",
            "Scenario project parent does not exist",
            status_code=404,
        )
    except (OSError, RuntimeError, ValueError) as error:
        _fail("scenario_artifact_path_invalid", str(error))
    if target.name in {"", ".", ".."}:
        _fail("scenario_artifact_path_invalid", "invalid Scenario project name")
    if not parent.is_dir() or not is_path_within_roots(parent, roots):
        _fail(
            "scenario_artifact_path_invalid",
            "Scenario project is outside allowed roots",
            status_code=403,
        )
    if inside_untitled_scenario(parent / target.name):
        _fail(
            "scenario_project_read_only",
            SCENARIO_PROJECT_READ_ONLY_MESSAGE,
            status_code=409,
        )
    return parent / target.name, parent


def prepare_scenario_artifact(
    document: dict[str, Any],
    raw_path: str,
    *,
    allowed_roots: list[str],
    source_project_path: str | None = None,
) -> tuple[dict[str, Any], Path, dict[str, bytes], bytes]:
    """Resolve and encode one project without writing it."""
    roots = _roots(allowed_roots)
    target, _parent = _writable_project(raw_path, roots)
    require_scenario_project_identity(
        target, document.get("scenario_id"), document.get("name"), source=str(target)
    )
    prepared_document = deepcopy(document)
    if source_project_path is not None:
        source_project = _existing_project(source_project_path, roots)
        if source_project != target:
            deployment_intent = prepared_document.get("deployment_draft")
            if deployment_intent is not None:
                try:
                    prepared_document["deployment_draft"] = (
                        rebase_deployment_intent_sources(
                            deployment_intent,
                            source_project_root=source_project,
                            destination_project_root=target,
                        )
                    )
                except DeploymentIntentError as error:
                    _fail("scenario_deployment_intent_invalid", str(error))
    source_snapshot, _ = _source_snapshot(
        prepared_document.get("deployment_draft"), project_root=target, roots=roots
    )
    member_bytes, manifest_raw = _project_payload(
        prepared_document, source_snapshot=source_snapshot
    )
    return prepared_document, target, member_bytes, manifest_raw


def prepared_scenario_source_digest(member_bytes: dict[str, bytes], manifest_raw: bytes) -> str:
    """The same exact file identity used when reopening a saved project."""
    return raw_sha256_digest(canonical_json_bytes({
        "manifest": raw_sha256_digest(manifest_raw),
        "members": {name: raw_sha256_digest(raw) for name, raw in member_bytes.items()},
    }))


def save_scenario_artifact(
    document: dict[str, Any],
    raw_path: str,
    *,
    allowed_roots: list[str],
    overwrite: bool,
    source_project_path: str | None = None,
    effects: OperationEffects | None = None,
) -> str:
    """Publish one project; record each destination effect in ``effects``.

    The destination first changes when the project directory is created or the
    save marker is published (each an atomic step). Until then a failure left
    the destination unchanged and keeps its own code. After it, a failure is
    ``scenario_artifact_save_incomplete``: the destination is captured and
    compared with the intended file identity, and recorded as published only
    when it holds exactly the intended document; otherwise the left save
    marker is the durable interruption evidence.
    """

    roots = _roots(allowed_roots)
    _prepared_document, target, member_bytes, manifest_raw = prepare_scenario_artifact(
        document, raw_path, allowed_roots=roots, source_project_path=source_project_path
    )
    intended_digest = prepared_scenario_source_digest(member_bytes, manifest_raw)
    parent = target.parent
    parent_fd = -1
    project_fd = -1
    effect_started = False

    def destination_changed() -> None:
        nonlocal effect_started
        effect_started = True
        if effects is not None:
            effects.destination_changed(str(target))
    try:
        parent_fd = os.open(
            parent, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW
        )
        actual_parent = Path(f"/proc/self/fd/{parent_fd}").resolve(strict=True)
        if actual_parent != parent or not is_path_within_roots(actual_parent, roots):
            _fail("scenario_artifact_changed", "Scenario directory changed", status_code=409)
        try:
            existing = os.stat(target.name, dir_fd=parent_fd, follow_symlinks=False)
        except FileNotFoundError:
            existing = None
        if existing is None:
            try:
                os.mkdir(target.name, mode=0o755, dir_fd=parent_fd)
            except FileExistsError:
                _fail(
                    "scenario_artifact_overwrite_confirmation_required",
                    "Scenario project appeared and requires confirmation",
                    status_code=409,
                )
            destination_changed()
            os.fsync(parent_fd)
        else:
            if not stat.S_ISDIR(existing.st_mode):
                _fail(
                    "scenario_artifact_target_invalid",
                    "Scenario target is not a directory",
                )
            if not overwrite:
                _fail(
                    "scenario_artifact_overwrite_confirmation_required",
                    "Scenario project exists and requires confirmation",
                    status_code=409,
                )
        project_fd = os.open(
            target.name,
            os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW,
            dir_fd=parent_fd,
        )
        actual_project = Path(f"/proc/self/fd/{project_fd}").resolve(strict=True)
        if actual_project != target or not is_path_within_roots(actual_project, roots):
            _fail("scenario_artifact_changed", "Scenario project changed", status_code=409)
        existing_names = set(os.listdir(project_fd))
        if _REMOVED_OVERRIDES_MEMBER in existing_names:
            _refuse_removed_overrides_member(project_fd, source=str(target))
        if "assignment.yaml" in existing_names:
            _refuse_removed_assignment_member(project_fd, source=str(target))
        if existing_names and SCENARIO_MANIFEST not in existing_names and not existing_names <= {
            "sources",
            "assets",
        }:
            _fail(
                "scenario_artifact_target_invalid",
                "Scenario target is a non-project directory",
            )
        marker = _json_bytes(
            {
                "api_version": "manyforge.scenario.project_save.v1",
                "members": {
                    filename: raw_sha256_digest(raw)
                    for filename, raw in sorted(member_bytes.items())
                },
                "manifest": raw_sha256_digest(manifest_raw),
            },
            label=SCENARIO_SAVE_MARKER,
        )
        # An atomic replacement: it either published the marker or left the
        # destination unchanged.
        _replace_regular_at(project_fd, SCENARIO_SAVE_MARKER, marker)
        destination_changed()
        os.fsync(project_fd)
        for filename, raw in sorted(member_bytes.items()):
            _replace_regular_at(project_fd, filename, raw)
        _replace_regular_at(project_fd, SCENARIO_MANIFEST, manifest_raw)
        os.fsync(project_fd)
        os.unlink(SCENARIO_SAVE_MARKER, dir_fd=project_fd)
        os.fsync(project_fd)
        if effects is not None:
            effects.destination_published(str(target))
        return str(target)
    except (ScenarioArtifactError, OSError) as error:
        if effect_started:
            if effects is not None:
                try:
                    _captured, _source, published_digest = capture_scenario_artifact(
                        str(target), allowed_roots=roots
                    )
                except (ScenarioArtifactError, OSError):
                    published_digest = None
                if published_digest == intended_digest:
                    effects.destination_published(str(target))
            raise ScenarioArtifactError(
                SCENARIO_SAVE_INCOMPLETE,
                f"Scenario project {target} may be partially written: {error}",
                status_code=500,
            ) from error
        if isinstance(error, ScenarioArtifactError):
            raise
        _fail("scenario_artifact_write_failed", str(error))
    finally:
        if project_fd >= 0:
            os.close(project_fd)
        if parent_fd >= 0:
            os.close(parent_fd)


def save_scenario_member(
    project_path: str,
    field: str,
    value: dict[str, Any],
    *,
    allowed_roots: list[str],
    effects: OperationEffects | None = None,
) -> tuple[dict[str, Any], str, str]:
    """Save one authored member through the project's manifest-owning writer.

    Other members come from disk, never from unrelated unsaved Drafts. Capture
    rejects an interrupted project rather than overwriting its evidence. The
    write records its destination effects in ``effects``; a failure of the
    final readback follows a recorded publication.
    """
    if field not in {"program_draft", "deployment_draft"}:
        raise ValueError("unsupported Scenario member")
    document, path, digest = capture_scenario_artifact(
        project_path, allowed_roots=allowed_roots
    )
    if document[field] == value:
        return document, path, digest
    document[field] = deepcopy(value)
    document["saved_status"] = {
        **document["saved_status"],
        "last_known_status": "unknown",
        "checked_content_digest": scenario_content_digest(
            document["program_draft"], document["deployment_draft"],
        ),
    }
    save_scenario_artifact(
        document, path, allowed_roots=allowed_roots, overwrite=True,
        source_project_path=path, effects=effects,
    )
    return capture_scenario_artifact(path, allowed_roots=allowed_roots)


def _export_relative_path(*parts: str) -> str:
    path = PurePosixPath(*parts)
    if any(part in {"", ".", ".."} for part in path.parts):
        _fail("scenario_export_path_invalid", "Export produced an unsafe path")
    return path.as_posix()


def _write_export_member(root: Path, relative: str, value: bytes) -> None:
    destination = root.joinpath(*PurePosixPath(relative).parts)
    destination.parent.mkdir(parents=True, exist_ok=True)
    try:
        with destination.open("xb") as stream:
            stream.write(value)
            stream.flush()
            os.fsync(stream.fileno())
    except OSError as error:
        _fail("scenario_export_failed", f"Could not write {relative}: {error}")


def export_scenario_artifact(
    document: dict[str, Any],
    raw_destination_path: str,
    *,
    source_project_path: str,
    allowed_roots: list[str],
    effects: OperationEffects | None = None,
) -> str:
    """Create one self-contained project without changing the source project.

    Only a private staging copy is written before the one atomic rename that
    publishes the destination; that rename is recorded in ``effects``.
    """

    roots = _roots(allowed_roots)
    source_project = _existing_project(source_project_path, roots)
    target, parent = _writable_project(raw_destination_path, roots)
    require_scenario_project_identity(
        target, document.get("scenario_id"), document.get("name"), source=str(target)
    )
    prepared = validate_scenario_document(deepcopy(document), source="<export>")
    deployment = prepared.get("deployment_draft")
    # The published form (OD-479 Export): every model source rewritten to its
    # copy below sources/ and assets/models/, every scene mesh to
    # assets/scene/; `members` holds the copied files by project path.
    members: dict[str, bytes] = {}
    source_snapshot = None
    selected_meshes = list(jaw_meshes(deployment)) if deployment else []
    if deployment is not None:
        source_snapshot, closure = _source_snapshot(
            deployment, project_root=source_project, roots=roots
        )
        if selected_meshes:
            # Export the unmodified model so removing an override restores the
            # original finger. Applying a pad twice would duplicate its link.
            stock = deepcopy(deployment)
            for row in stock["components"]:
                row.get("model_source", {}).pop("jaw_geometry", None)
            _, closure = _source_snapshot(stock, project_root=source_project, roots=roots)
        if closure is None:
            raise AssertionError("Deployment source capture returned no closure")
        components = {row["component_id"]: row for row in closure["components"]}
        for component in deployment["components"]:
            component_id = component["component_id"]
            if "model_source" not in component:
                continue  # A model-free I/O device has no source to export.
            captured = components[component_id]
            source_root = _export_relative_path("sources", component_id)
            urdf_relative = _export_relative_path(source_root, "model.urdf")
            members[urdf_relative] = decode_model_source_artifact(
                captured["entrypoints"]["urdf"],
                maximum_bytes=MAX_XML_BYTES,
                label=f"{component_id} URDF",
            )
            model_source: dict[str, Any] = {
                "urdf": {"project_path": urdf_relative},
                "package_roots": {},
            }
            if "srdf" in captured["entrypoints"]:
                srdf_relative = _export_relative_path(source_root, "model.srdf")
                members[srdf_relative] = decode_model_source_artifact(
                    captured["entrypoints"]["srdf"],
                    maximum_bytes=MAX_XML_BYTES,
                    label=f"{component_id} SRDF",
                )
                model_source["srdf"] = {"project_path": srdf_relative}
            for resource in captured["resources"]:
                package_ref = resource["logical_uri"].removeprefix("package://")
                package_name, separator, relative = package_ref.partition("/")
                if not separator:
                    _fail(
                        "scenario_export_asset_invalid",
                        f"Invalid package resource URI: {resource['logical_uri']!r}",
                    )
                package_root = _export_relative_path(
                    "assets", "models", component_id, package_name
                )
                # A resource row is its logical URI plus the transfer
                # artifact; only the artifact is decoded.
                members[_export_relative_path(package_root, relative)] = (
                    decode_model_source_artifact(
                        {
                            key: value
                            for key, value in resource.items()
                            if key != "logical_uri"
                        },
                        maximum_bytes=MAX_ARTIFACT_BYTES,
                        label=resource["logical_uri"],
                    )
                )
                model_source["package_roots"][package_name] = {
                    "project_path": package_root
                }
            if "jaw_geometry" in component["model_source"]:
                model_source["jaw_geometry"] = component["model_source"]["jaw_geometry"]
            component["model_source"] = model_source

    scene_assets: dict[tuple[str, str], str] = {}
    shapes = (*program_scene_mesh_shapes(prepared.get("program_draft")),
              *perception_workpiece_models(deployment))
    for shape, field in ([(shape, "mesh_resource_uri") for shape in shapes]
                         + [(mesh, "path") for mesh in selected_meshes]):
        uri = shape[field]
        try:
            source, value = read_scene_mesh(
                uri, project_folder=source_project, paths=ProjectPathRule(roots)
            )
        except SceneMeshPathError as error:
            _fail("scenario_export_asset_invalid", str(error))
        digest = raw_sha256_digest(value)
        key = (digest, source.name)
        relative = scene_assets.get(key)
        if relative is None:
            relative = _export_relative_path(
                "assets", "scene", f"{digest[7:23]}-{source.name}"
            )
            members[relative] = value
            scene_assets[key] = relative
        shape[field] = relative

    if target.exists() or target.is_symlink():
        # A repeated request whose published form is already there (a lost
        # response) is answered without writing again.
        member_bytes, manifest_raw = _project_payload(prepared, source_snapshot=source_snapshot)
        expected_digest = prepared_scenario_source_digest(member_bytes, manifest_raw)
        try:
            _, _, published_digest, diagnostics = capture_scenario_artifact_with_diagnostics(
                str(target), allowed_roots=[str(target)]
            )
            if published_digest == expected_digest and not diagnostics and all(
                read_scene_mesh(
                    relative, project_folder=target, paths=ProjectPathRule([str(target)])
                )[1] == members[relative]
                for relative in scene_assets.values()
            ):
                return str(target)
        except (ScenarioArtifactError, SceneMeshPathError, OSError):
            pass
        _fail(
            "scenario_artifact_overwrite_confirmation_required",
            "Export destination already exists; choose a new project directory",
            status_code=409,
        )

    # The staged copy already carries its final folder name, so it reopens
    # under the one-name rule before it is published.
    staging = parent / f".{target.name}.export-{uuid.uuid4().hex}"
    staging.mkdir(mode=0o755)
    temporary = staging / target.name
    try:
        temporary.mkdir(mode=0o755)
        for relative, value in members.items():
            _write_export_member(temporary, relative, value)

        save_scenario_artifact(
            prepared,
            str(temporary),
            allowed_roots=roots,
            overwrite=True,
        )
        exported, _, _, diagnostics = capture_scenario_artifact_with_diagnostics(
            str(temporary), allowed_roots=[str(temporary)]
        )
        if selected_meshes:
            # Reject changes between capture and copying the editable sources.
            copied, _ = _source_snapshot(
                exported["deployment_draft"], project_root=temporary, roots=[str(temporary)]
            )
            if copied != source_snapshot:
                _fail("scenario_export_validation_failed", "Export changed the tool geometry")
        if diagnostics or exported != prepared:
            _fail(
                "scenario_export_validation_failed",
                "Exported project did not reopen from its local dependencies",
            )
        os.replace(temporary, target)
        if effects is not None:
            effects.destination_published(str(target))
        shutil.rmtree(staging, ignore_errors=True)  # Now empty.
        parent_fd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            os.fsync(parent_fd)
        finally:
            os.close(parent_fd)
        return str(target)
    except Exception as error:
        shutil.rmtree(staging, ignore_errors=True)
        if (
            isinstance(error, ScenarioArtifactError)
            and error.code == SCENARIO_SAVE_INCOMPLETE
        ):
            # Only the private staging copy was partially written, and it is
            # removed; the destination was never published.
            _fail("scenario_export_failed", str(error))
        raise


def scenario_directory(
    raw_path: str | None,
    *,
    allowed_roots: list[str],
) -> Path:
    roots = _roots(allowed_roots)
    selected = raw_path or roots[0]
    try:
        candidate = Path(selected).expanduser()
        if candidate.is_symlink():
            _fail("scenario_directory_invalid", "Scenario directory is a symlink")
        resolved = candidate.resolve(strict=True)
    except FileNotFoundError:
        _fail("scenario_directory_not_found", "Scenario directory not found", status_code=404)
    except (OSError, RuntimeError, ValueError) as error:
        _fail("scenario_directory_invalid", str(error))
    if not resolved.is_dir():
        _fail("scenario_directory_invalid", "Scenario directory is invalid")
    if not is_path_within_roots(resolved, roots):
        _fail(
            "scenario_directory_outside_roots",
            "Scenario directory is outside configured roots",
            status_code=403,
        )
    return resolved


def _root_relative_location(directory: Path, roots: list[str]) -> str:
    """The folder *directory* as shown to tell same-named Scenarios apart."""

    for root in roots:
        try:
            relative = directory.relative_to(Path(root))
        except ValueError:
            continue
        return relative.as_posix() if relative.parts else "."
    return str(directory)


def discover_scenario_artifacts(
    raw_directory: str | None,
    *,
    allowed_roots: list[str],
    manyforge_version: str,
) -> tuple[str, list[dict[str, Any]]]:
    directory = scenario_directory(raw_directory, allowed_roots=allowed_roots)
    # Every entry shows its folder name; the location names its parent folder
    # relative to the allowed root, for same-named entries.
    location = _root_relative_location(directory, _roots(allowed_roots))
    rows: list[dict[str, Any]] = []
    for path in sorted(directory.iterdir(), key=lambda item: item.name.casefold()):
        if path.is_symlink() or not path.is_dir() or not (path / SCENARIO_MANIFEST).is_file():
            continue
        if scenario_upgrade_folder(path.name):
            continue
        try:
            # Discovery is metadata-only. Load captures and validates the selected
            # project's members and model sources before any runtime effects.
            project = _existing_project(str(path), _roots(allowed_roots))
            descriptor = os.open(
                project, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW
            )
            try:
                if Path(f"/proc/self/fd/{descriptor}").resolve(strict=True) != project:
                    _fail("scenario_artifact_changed", "Scenario project changed", status_code=409)
                raw = _read_regular_at(
                    descriptor, SCENARIO_MANIFEST, source=str(project / SCENARIO_MANIFEST)
                )
            finally:
                os.close(descriptor)
            try:
                document = _validate_project_manifest(
                    load_strict_json_yaml_bytes(raw, source=str(project / SCENARIO_MANIFEST)),
                    source=str(project / SCENARIO_MANIFEST),
                )
            except StrictArtifactError as error:
                _fail("scenario_artifact_invalid", str(error))
            require_scenario_project_identity(
                project, document["scenario_id"], document["name"], source=str(project)
            )
            saved = document["saved_status"]
            version_changed = saved["manyforge_version"] != manyforge_version
            display_status = (
                "version_changed"
                if version_changed
                else saved["last_known_status"]
            )
            rows.append(
                {
                    "source_kind": "saved",
                    "path": str(project),
                    "scenario_id": document["scenario_id"],
                    "name": document["name"],
                    "folder_name": scenario_project_stem(project),
                    "location": location,
                    "description": document["description"],
                    "saved_manyforge_version": saved["manyforge_version"],
                    "display_status": display_status,
                    "status_detail": (
                        (
                            "Saved by another ManyForge version. "
                            if version_changed
                            else (
                                "Previously recorded as load-ready. "
                                if display_status == "ready"
                                else "Previously recorded as incomplete. "
                                if display_status == "incomplete"
                                else "No readiness check is recorded. "
                            )
                        )
                        + "Current files and model sources are validated when you load this Scenario."
                    ),
                }
            )
        except ScenarioArtifactError as error:
            rows.append(
                {
                    "source_kind": "saved",
                    "path": str(path.resolve()),
                    "scenario_id": None,
                    "name": path.name,
                    "folder_name": scenario_project_stem(path),
                    "location": location,
                    "description": "",
                    "saved_manyforge_version": None,
                    "display_status": "unsupported",
                    "status_detail": str(error),
                }
            )
    return str(directory), rows
