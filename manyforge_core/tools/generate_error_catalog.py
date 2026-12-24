#!/usr/bin/env python3
"""Render the error catalog into C++, Python and TypeScript constants.

The one source is `manyforge_core/resources/error_catalog.tsv` (`code`,
`compact text`, `full text`, `retired`, `kind`), with the allowed reasons of
each code from `manyforge_link_schema/data/error_details.yaml`. The outputs
are generated, checked in and kept fresh by `--check` in CI; nothing reads the
TSV at runtime.

`kind` (OD-518 S-5, OD-561): `code` for an error's code; `reason` for a token
that is rendered but is no code (an ErrorReason value, OD-516 (3.3), or a status
token); `event` for an informational code that is no error (a History event,
marker or summary: it never appears in a LinkError or ErrorCode position).
Only codes get an HTTP status; codes and events get a constant; every row has
its text.

The catalog is append-only (OD-501 (a)): a code is never deleted or reused
once a release shipped it; it is retired instead. `retired` is empty while the
code is live, else the release that retired it (`0.5.1`). A retired code keeps
its row and its text, so stored records still render; it has no constant, so
no producer can name it, and no HTTP status. The release baseline check is
scripts/ci/check-error-catalog.py.

- C++: `manyforge::core::event_codes::k<CamelCode>` live event constants of the
  distinct type `EventCode{token}` (kind `event`, OD-561; no conversion to a code
  parameter, no index: an event is no error), and
  `manyforge::core::error_codes::k<CamelCode>` live code constants (kind
  `code`; a reason is the generated `ErrorReason` enum value), plus the
  sorted code array `kSortedCodes` and `error_catalog_code_index`,
  which maps a code to 1 + its position (0 when not catalogued) without
  allocating; Stop event records store that index (stop state model §2.4).
- Python: `manyforge_headless_api.error_codes.<UPPER_CODE>` live code
  constants and `EVENT_<UPPER_EVENT>` live event constants; `ERROR_TEXT`
  (code, reason or event -> (compact, full)) of every row, the
  Python renderer's texts (C19: text rendered from the catalog at
  presentation); `REASONS` (live code -> its allowed reasons, from
  error_details.yaml); `RETIRED_CODES`; `RUN_REFUSAL_CODES` (below, the one
  copy, OD-518 X-6).
- TypeScript: `ERROR_CATALOG` (code -> [compact, full]) of every row, for the GUI.
- Python: `manyforge_headless_api.error_http_status.HTTP_STATUS`, the HTTP
  status of every live code (Headless's error answers), from the one
  rule spec `http_status` below; `DEFAULT_HTTP_STATUS` for any other code.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
CATALOG = ROOT / "manyforge_core/resources/error_catalog.tsv"
ERROR_MODEL = ROOT / "manyforge_link_schema/data/error_details.yaml"
CPP = ROOT / "manyforge_core/include/manyforge_core/types/error_catalog.generated.hpp"
PYTHON = ROOT / "manyforge_headless_api/error_codes.py"
TYPESCRIPT = ROOT / "manyforge_composer/frontend/src/api/errorCatalog.generated.ts"
HTTP_STATUS = ROOT / "manyforge_headless_api/error_http_status.py"

_CODE = re.compile(r"[a-z][a-z0-9]*(?:_[a-z0-9]+)+")
_RELEASE = re.compile(r"\d+\.\d+\.\d+")
# A reason row may be one word (the perception result reason `preempted`, OD-518 D4).
_REASON_TOKEN = re.compile(r"[a-z][a-z0-9]*(?:_[a-z0-9]+)*")
_HEADER = "Generated from manyforge_core/resources/error_catalog.tsv by manyforge_core/tools/generate_error_catalog.py; do not edit."


Row = tuple[str, str, str, str, str]  # code, compact, full, retired ("" while live), kind
KINDS = ("code", "reason", "event")


def read_catalog(path: Path = CATALOG) -> list[Row]:
    rows: list[Row] = []
    seen: set[str] = set()
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line or line.startswith("#"):
            continue
        columns = line.split("\t")
        token = _REASON_TOKEN if columns[4:5] == ["reason"] else _CODE
        if len(columns) != 5 or not token.fullmatch(columns[0]) or not columns[1] or (
                columns[3] and not _RELEASE.fullmatch(columns[3])) or columns[4] not in KINDS:
            raise SystemExit(
                f"{path}:{number}: expected code<TAB>compact<TAB>full<TAB>retired release or empty"
                "<TAB>code|reason|event")
        if columns[0] in seen:
            raise SystemExit(f"{path}:{number}: duplicate code {columns[0]}")
        seen.add(columns[0])
        rows.append((columns[0], columns[1], columns[2], columns[3], columns[4]))
    return sorted(rows)


def live(rows: list[Row]) -> list[Row]:
    """The live codes (kind `code`, not retired): constants and HTTP statuses."""
    return [row for row in rows if not row[3] and row[4] == "code"]


def live_events(rows: list[Row]) -> list[Row]:
    """The live events (kind `event`, not retired): constants only (OD-561)."""
    return [row for row in rows if not row[3] and row[4] == "event"]


def allowed_reasons(path: Path = ERROR_MODEL) -> dict[str, list[str]]:
    """Each code's allowed reasons (error_details.yaml `codes.<code>.reasons`)."""
    import yaml  # the build image's PyYAML; only the generator reads the model

    model = yaml.safe_load(path.read_text(encoding="utf-8")) or {}
    return {code: sorted(spec.get("reasons") or [])
            for code, spec in sorted((model.get("codes") or {}).items()) if (spec or {}).get("reasons")}


# ---------------------------------------------------------------------------
# The HTTP status rule spec. Order matters: the first matching rule decides.
# ---------------------------------------------------------------------------

DEFAULT_HTTP_STATUS = 500

# Typed refusals of Execute, Resume and a group's Run/Resume before any
# effect: every RunReadiness reason and execution block, and the runner's own
# run refusals; 409, never 5xx.
RUN_REFUSAL_CODES = frozenset(
    {
        "cell_latched",
        "component_not_enabled",
        "component_unhealthy",
        "rule_holds",
        "rule_unknown",
        "input_not_fresh",
        "run_in_progress",
        "program_motion_running",
        "manual_operation_in_progress",
        "program_not_executable",
        "cell_admission_pending",
        "execution_host_internal_fault",
        "program_scene_preparation_failed",
        "program_cycle_reset_required",
        "program_end_effector_tcp_unavailable",
        "program_motion_resume_incomplete",
        "io_manual_write_motion_executing",
    }
)


# The hand-eye calibration container's refusals, with the status its own API
# answers (manyforge_handeye/session.py `Refusal`; a solve refusal rides in the
# session status as a 409 would). A status here is a mapping policy for a
# top-level code, not a reply the container sends: an unknown method is
# answered 422 invalid_request, and a solve refusal is never an HTTP reply.
HANDEYE_NOT_FOUND_CODES = frozenset({"session_unknown", "sample_unknown"})
HANDEYE_UNPROCESSABLE_CODES = frozenset({"board_invalid", "pose_index_unknown", "method_unknown"})
HANDEYE_CONFLICT_CODES = frozenset(
    {
        "session_active",
        "camera_info_missing",
        "camera_frames_unavailable",
        "seed_missing",
        "poses_not_planned",
        "plan_changed",
        "program_not_built",
        "run_already_linked",
        "solve_running",
        "too_few_calibration_samples",
        "too_few_validation_samples",
        "method_failed",
    }
)
# The container starter's refusals (a socket protocol with no HTTP of its own):
# the status of the answer that carries one on. A refused request or setting is
# 400, a missing precondition or a held limit 409, an unreachable starter 503;
# `starter_docker_failed` and the rest answer the default.
STARTER_BAD_REQUEST_CODES = frozenset(
    {
        "starter_action_unknown",
        "starter_template_unknown",
        "starter_action_not_offered",
        "starter_value_missing",
        "starter_value_unexpected",
        "starter_image_not_allowed",
    }
)
STARTER_CONFLICT_CODES = frozenset(
    {
        "starter_container_name_in_use",
        "starter_camera_ambiguous",
        "starter_capacity_exceeded",
        "starter_image_absent",
        "starter_engines_absent",
    }
)
STARTER_UNREACHABLE_CODES = frozenset({"starter_unreachable", "starter_connection_lost"})


def http_status(code: str) -> int:
    """The HTTP status of an error answer carrying `code`."""

    if code in HANDEYE_NOT_FOUND_CODES:
        return 404
    if code in HANDEYE_UNPROCESSABLE_CODES:
        return 422
    if code in HANDEYE_CONFLICT_CODES | STARTER_CONFLICT_CODES:
        return 409
    if code in STARTER_BAD_REQUEST_CODES:
        return 400
    if code in STARTER_UNREACHABLE_CODES:
        return 503
    if code == "draft_candidate_response_too_large":
        return 413
    if code == "component_frame_lookup_invalid":
        return 400
    if code in {"component_frame_lookup_stale", "component_reference_missing", "frame_missing"}:
        return 409
    if code in {"program_run_started_then_failed", "program_value_capacity_exceeded"}:
        return 422
    # OD-590: the published description conflicts with the Deployment.
    if code == "data_exchange_description_incompatible":
        return 409
    if code in {
        "headless_projection_response_invalid",
        "headless_projection_response_oversized",
        "manager_command_response_invalid",
        "execution_command_response_invalid",
        "node_environment_projection_invalid",
        "assistant_mode_context_invalid",
        "source_model_context_invalid",
        "source_model_projection_invalid",
        "program_applied_selection_invalid",
        "program_runner_response_invalid",
        "viewer_model_asset_invalid",
        "assistant_mode_projection_invalid",
    }:
        return 502
    # An internal check failed (Headless sent the engine a malformed request).
    if code in {"headless_api_internal_failure", "program_engine_request_invalid"}:
        return 500
    if code.endswith("_not_found") or code in {
        "missing_reference",
        "operator_alarm_not_found",
        "node_attempt_inputs_not_recorded",
        "planning_job_unknown",
    }:
        return 404
    if (
        "conflict" in code
        or "stale" in code
        or "fence" in code
        or code.startswith(("program_cycle_state_", "program_run_state_"))
        or code
        in {
            "invalid_state_transition",
            "command_not_allowed",
            "manual_handover_required",
            "object_already_exists",
            "program_run_admission_failed",
            "program_applied_non_executable",
            "program_not_selected",
            # Preparation runs before any claim or effect; it refuses the input.
            "activation_preparation_failed",
            "program_reference_validation_failed",
            "prepared_activation_unverified",
            "authoring_not_ready",
            "program_run_draft_applied_mismatch",
            "activation_preparer_busy",
            "model_sources_unknown",
            "program_node_preview_busy",
            "deployment_candidate_cell_mismatch",
            "persistent_key_request_replayed",
            # An operator-alarm condition interlock refuses motion before any effect.
            "operator_alarm_interlock_active",
            "request_result_expired",
            # Component model v2: refusals before dispatch.
            "component_action_in_progress",
            "component_action_unsupported",
            "owner_not_prepared",
            "io_output_controller_owned",
            # A position reset while the simulation isn't playing.
            "simulation_not_playing",
            # An assistant mode read while the Deployment has no assistant.
            "assistant_component_absent",
            # Pick/place planning jobs: a held name, a release before the end.
            "planning_job_exists",
            "planning_job_unfinished",
            # An attach beyond a TCP's attached-object limit (OD-541 (4)).
            "carried_object_tcp_limit_reached",
            # A newer speed value of the same selector replaced this one
            # before it was sent (OD-540).
            "runtime_scale_control_superseded",
        }
        # RunReadiness reasons and run refusals.
        or code in RUN_REFUSAL_CODES
    ):
        return 409
    # A busy refusal is "try again later" (OD-413), unless a rule above makes
    # it a conflict.
    if "unavailable" in code or code.endswith("_busy") or code in {
        "assistant_ai_model_absent",
        "headless_api_closed",
        "kernel_owner_unavailable",
        "execution_owner_not_ready",
        "operator_alarm_state_unavailable",
        "program_applied_selection_not_active",
        "program_runner_unavailable",
        "program_cycle_reconciliation_required",
        "request_ledger_full",
        "scene_projection_commit_uncertain",
        # A runtime unit launching or preparing (contract 1.3).
        "runtime_unit_launch_in_progress",
        # Another Apply, Load or New is running; try again (OD-417).
        "apply_in_progress",
        # Headless's listener holds its connection limit (OD-541).
        "headless_connection_limit_reached",
    }:
        return 503
    if (
        code == "invalid_request"
        or code.endswith("_invalid")
        or code.endswith("_rejected")
    ):
        return 400
    if code in {
        # A Scene change whose result would exceed the Scene size limit.
        "scene_too_large",
        "confirmation_required",
        "request_key_required",
        "start_identity_required",
        "operator_alarm_acknowledgement_confirmation_required",
        "operator_alarm_acknowledgement_reason_required",
        "operator_alarm_acknowledge_all_confirmation_required",
        "operator_alarm_acknowledge_all_duplicate_member",
        "operator_alarm_limit_invalid",
        "operator_alarm_state_filter_invalid",
    }:
        return 400
    if code == "operator_alarm_membership_mismatch":
        return 409
    return DEFAULT_HTTP_STATUS


def _camel(code: str) -> str:
    return "k" + "".join(part[:1].upper() + part[1:] for part in code.split("_"))


def render_cpp(rows: list[Row]) -> str:
    events = live_events(rows)
    rows = live(rows)
    names: dict[str, str] = {}
    lines = [
        f"// {_HEADER}",
        "#pragma once",
        "",
        "#include <algorithm>",
        "#include <array>",
        "#include <cstdint>",
        "#include <string_view>",
        "",
        "namespace manyforge::core::error_codes {",
        "",
    ]
    for code, *_ in rows:
        name = _camel(code)
        if name in names:
            raise SystemExit(f"codes {names[name]} and {code} share the C++ name {name}")
        names[name] = code
        lines.append(f'inline constexpr std::string_view {name}{{"{code}"}};')
    if len(rows) >= 0xFFFF:
        raise SystemExit("error catalog index no longer fits uint16 below 0xFFFF")
    lines += [
        "",
        "/// Every live catalogued code, sorted by code text (byte order).",
        f"inline constexpr std::array<std::string_view, {len(rows)}> kSortedCodes{{",
    ]
    lines += [f"    {_camel(code)}," for code, *_ in rows]
    lines += [
        "};",
        "",
        "/// 1 + the position of `code` in `kSortedCodes`; 0 when the",
        "/// code is not catalogued. Binary search; no allocation.",
        "[[nodiscard]] constexpr std::uint16_t error_catalog_code_index(std::string_view code) noexcept {",
        "  const auto found = std::lower_bound(kSortedCodes.begin(),",
        "                                      kSortedCodes.end(), code);",
        "  if (found == kSortedCodes.end() || *found != code) return 0U;",
        "  return static_cast<std::uint16_t>(1 + (found - kSortedCodes.begin()));",
        "}",
        "",
        "}  // namespace manyforge::core::error_codes",
        "",
        "namespace manyforge::core::event_codes {",
        "",
        "/// An event token is its own type: it has no conversion to the error code",
        "/// and reason parameters, so an event constant at an error site does not compile.",
        "struct EventCode final {",
        "  std::string_view token;",
        "};",
        "",
    ]
    event_names: dict[str, str] = {}
    for code, *_ in events:
        name = _camel(code)
        if name in event_names:
            raise SystemExit(f"events {event_names[name]} and {code} share the C++ name {name}")
        event_names[name] = code
        lines.append(f'inline constexpr EventCode {name}{{"{code}"}};')
    lines += ["", "}  // namespace manyforge::core::event_codes", ""]
    return "\n".join(lines)


def render_python(rows: list[Row], reasons: dict[str, list[str]]) -> str:
    lines = [f'"""{_HEADER}"""', "", "from types import MappingProxyType",
             "from typing import Final, Mapping", ""]
    lines += [f'{code.upper()}: Final = "{code}"' for code, *_ in live(rows)]
    lines += [f'EVENT_{code.upper()}: Final = "{code}"' for code, *_ in live_events(rows)]
    names = [f"{code.upper()}" for code, *_ in live(rows)] + [f"EVENT_{code.upper()}" for code, *_ in live_events(rows)]
    if len(names) != len(set(names)):
        raise SystemExit("a code and an event share a Python constant name")
    lines += ["", "# code, reason or event -> (compact text, full text), every row (retired ones too:",
              "# stored records still render); an empty full text is not written yet.",
              "ERROR_TEXT: Final[Mapping[str, tuple[str, str]]] = MappingProxyType({"]
    lines += [f"    {json.dumps(code)}: ({json.dumps(compact, ensure_ascii=False)}, "
              f"{json.dumps(full, ensure_ascii=False)})," for code, compact, full, *_ in rows]
    lines += ["})", "", "# live code -> the reasons it allows (error_details.yaml, OD-516 (3.3)).",
              "REASONS: Final[Mapping[str, frozenset[str]]] = MappingProxyType({"]
    codes = {row[0] for row in live(rows)}
    for code, allowed in reasons.items():
        if code in codes:
            lines.append(f"    {json.dumps(code)}: frozenset({{{', '.join(json.dumps(r) for r in allowed)}}}),")
    lines += ["})", "", "# Tokens retired from use (OD-501 (a)); their rows stay above.",
              "RETIRED_CODES: Final = frozenset({"]
    lines += [f"    {json.dumps(code)}," for code, _c, _f, retired, _k in rows if retired]
    lines += ["})", "", "# Typed refusals of Execute, Resume and a group's Run/Resume before any effect",
              "# (HTTP 409; the one copy, OD-518 X-6).",
              "RUN_REFUSAL_CODES: Final = frozenset({"]
    lines += [f"    {json.dumps(code)}," for code in sorted(RUN_REFUSAL_CODES)]
    lines += ["})"]
    return "\n".join(lines) + "\n"


def render_typescript(rows: list[Row]) -> str:
    lines = [
        f"// {_HEADER}",
        "",
        "/** token -> [compact text, full text] of every row (retired ones too: stored records still",
        " * render); an empty full text is not written yet. */",
        "export const ERROR_CATALOG: Readonly<Record<string, readonly [string, string]>> = {",
    ]
    lines += [
        f"  {code}: [{json.dumps(compact, ensure_ascii=False)}, {json.dumps(full, ensure_ascii=False)}],"
        for code, compact, full, _retired, _kind in rows
    ]
    lines += ["};", ""]
    return "\n".join(lines)


def render_http_status(rows: list[Row]) -> str:
    lines = [
        f'"""{_HEADER}',
        "",
        "The HTTP status of Headless's error answer for each live catalogued code;",
        "any other code answers DEFAULT_HTTP_STATUS.",
        '"""',
        "",
        "from types import MappingProxyType",
        "from typing import Final, Mapping",
        "",
        f"DEFAULT_HTTP_STATUS: Final = {DEFAULT_HTTP_STATUS}",
        "",
        "HTTP_STATUS: Final[Mapping[str, int]] = MappingProxyType({",
    ]
    lines += [f'    "{code}": {http_status(code)},' for code, *_ in live(rows)]
    lines += ["})", ""]
    return "\n".join(lines)


def outputs() -> dict[Path, str]:
    rows = read_catalog()
    return {
        CPP: render_cpp(rows),
        PYTHON: render_python(rows, allowed_reasons()),
        TYPESCRIPT: render_typescript(rows),
        HTTP_STATUS: render_http_status(rows),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true", help="fail when an output is stale")
    args = parser.parse_args()
    stale = []
    for path, text in outputs().items():
        current = path.read_text(encoding="utf-8") if path.exists() else None
        if current == text:
            continue
        if args.check:
            stale.append(path.relative_to(ROOT))
        else:
            path.write_text(text, encoding="utf-8")
    if stale:
        for path in stale:
            print(f"{path} is stale; run manyforge_core/tools/generate_error_catalog.py", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
