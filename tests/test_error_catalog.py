from __future__ import annotations

import ast
import importlib.util
import re
import sys
from pathlib import Path

import pytest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]


def _load(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


checker = _load(
    "manyforge_error_catalog_checker_test_module",
    REPOSITORY_ROOT / "scripts/ci/check-error-catalog.py",
)
generator = _load(
    "manyforge_error_catalog_generator_test_module",
    REPOSITORY_ROOT / "manyforge_core/tools/generate_error_catalog.py",
)


def test_catalog_covers_every_used_code() -> None:
    missing = set(checker.used_codes()) - set(checker.catalog_codes())
    assert not missing


def test_generated_constants_are_fresh() -> None:
    for path, text in generator.outputs().items():
        assert path.read_text(encoding="utf-8") == text, path


def test_scanner_finds_codes_at_error_construction_sites(tmp_path: Path) -> None:
    package = tmp_path / "manyforge_example" / "src"
    package.mkdir(parents=True)
    (package / "owner.cpp").write_text(
        'throw core::TypedError("example_typed_refused", "no");\n'
        'return Result<void>::Err(ErrorDTO{"example_dto_refused", "no", {}});\n'
        'RetainTerminalFailure(journal, intent, "example_phase_failed", error);\n'
        '_failure("example_private_failure", "no");\n'
        'Require(ok, "a message, not a code");\n'
        'return rejected<Result>("example_template_rejected");\n'
        'return state_view_error("example_cpp_helper_refused", "no");\n',
        encoding="utf-8",
    )
    (package / "owner.py").write_text(
        'raise HeadlessApiError("example_http_refused", "no")\n'
        'self._failure("example_private_refused", "no")\n'
        'unrelated_failure("example_not_a_helper", "no")\n'
        '_error("example_private_error", "no")\n'
        '_LOGGER.error("example_log_tag", extra=report)\n'
        'record(reason_code="example_reason_code")\n'
        'detail = {"code": "example_detail_refused"}\n',
        encoding="utf-8",
    )
    (package / "view.ts").write_text(
        "if (error.code === 'example_branch_code') {}\n", encoding="utf-8"
    )
    tests = tmp_path / "manyforge_example" / "test"
    tests.mkdir()
    (tests / "test_owner.cpp").write_text(
        'throw core::TypedError("example_test_only", "no");\n', encoding="utf-8"
    )
    assert set(checker.used_codes(tmp_path)) == {
        "example_typed_refused",
        "example_dto_refused",
        "example_phase_failed",
        "example_private_failure",
        "example_template_rejected",
        "example_cpp_helper_refused",
        "example_private_error",
        "example_reason_code",
        "example_private_refused",
        "example_http_refused",
        "example_detail_refused",
        "example_branch_code",
    }


def test_scanner_finds_kernel_refusals_and_catalog_constants(tmp_path: Path) -> None:
    # `RefuseKernel("code", ...)` (execution_host_reply.hpp) and a generated
    # constant named through its namespace (`codes::k<CamelCode>`); a constant
    # the catalog does not hold, another namespace's `k` name and a test file
    # are not uses.
    _write(tmp_path, "manyforge_core/resources/error_catalog.tsv",
           "example_constant_refused\tExample\t\t\tcode\nexample_aliased_refused\tExample\t\t\tcode\n"
           "example_test_constant\tExample\t\t\tcode\n")
    _write(tmp_path, "manyforge_example/src/owner.cpp",
           'return RefuseKernel("example_kernel_refused", "no");\n'
           "return Error(codes::kExampleConstantRefused);\n"
           "auto c = core::error_codes::kExampleAliasedRefused;\n"
           "auto b = catalog::kExampleBytes + codes::kExampleNotCatalogued;\n")
    _write(tmp_path, "manyforge_example/test/test_owner.cpp",
           "return Error(codes::kExampleTestConstant);\n")
    assert set(checker.used_codes(tmp_path)) == {
        "example_kernel_refused", "example_constant_refused", "example_aliased_refused"}


def test_listed_indirect_codes_count_while_their_producer_has_them(tmp_path: Path) -> None:
    # Every listed code is seen in this repository, so it needs its row.
    used = checker.used_codes()
    for producer, codes in checker._INDIRECT_CODES.items():
        if (REPOSITORY_ROOT / producer).is_file():
            assert set(codes) <= set(used), producer
    relative, codes = next(iter(checker._INDIRECT_CODES.items()))
    producer = tmp_path / relative
    producer.parent.mkdir(parents=True)
    producer.write_text("reason = 'unrelated'\n", encoding="utf-8")
    assert not set(codes) & set(checker.used_codes(tmp_path))
    producer.write_text(f'reason = "{codes[0]}"\n', encoding="utf-8")
    assert codes[0] in checker.used_codes(tmp_path)


def _write(root: Path, relative: str, text: str) -> None:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def test_message_first_helpers_count_only_their_listed_argument(tmp_path: Path) -> None:
    kernel = "manyforge_core/src/resource_addressed_kernel_operations.cpp"
    assert checker._MESSAGE_FIRST[kernel]["reject"] == 1
    source = (
        'return reject<OperationAcceptedDTO>("the component is busy",\n'
        '                                    "example_kernel_reason");\n'
        'return reject<std::unique_ptr<Owner>>("nested template",\n'
        '    "example_nested_reason", ErrorCode::kInvalidRequest);\n'
        'return error("example_dto_code", "message " + detail,\n'
        '             ik ? "example_ik_reason" : "example_plan_reason");\n'
        'return reject<void>("message", detail, "example_third_argument");\n'
    )
    _write(tmp_path, kernel, source)
    # The same calls in a file that is not listed are invisible.
    _write(tmp_path, "manyforge_core/src/unlisted_owner.cpp", source.replace("example_", "other_"))
    used = set(checker.used_codes(tmp_path))
    assert {
        "example_kernel_reason",
        "example_nested_reason",
        "example_dto_code",
        "example_ik_reason",
        "example_plan_reason",
    } <= used
    assert "example_third_argument" not in used
    assert not any(code.startswith("other_") for code in used - {"other_dto_code"})


def test_message_first_helper_skips_detail_maps_and_messages(tmp_path: Path) -> None:
    _write(
        tmp_path,
        "manyforge_roboplan/src/cartesian_planning_contract.cpp",
        'return fail("Cartesian samples are malformed", "example_cartesian_reason",\n'
        '            {{"sample_index", std::to_string(sample)}});\n'
        'return fail("a message", "Not a code");\n',
    )
    assert set(checker.used_codes(tmp_path)) == {"example_cartesian_reason"}


def test_cpp_reason_members_count_only_as_closed_pairs(tmp_path: Path) -> None:
    _write(
        tmp_path,
        "manyforge_example/src/owner.cpp",
        'return ErrorDTO{code, "message", {{"reason", "example_detail_reason"}}};\n'
        'details.insert({"reason_code", std::string("example_detail_code")});\n'
        'shape(v, {"reason", "example_field_name", "other_field"});\n'
        'state.reason = "example_status_reason";\n',
    )
    assert set(checker.used_codes(tmp_path)) == {
        "example_detail_reason",
        "example_detail_code",
    }


def test_reason_assignments_count_only_for_listed_variables(tmp_path: Path) -> None:
    relative = "manyforge_core/src/ordered_contact_validation.cpp"
    assert "*error_reason" in checker._REASON_VARS[relative]
    source = (
        '*error_reason = "example_error_reason";\n'
        '*error_reason =\n    "example_wrapped_reason";\n'
        'summary.invalid_reason = "example_summary_reason";\n'
        'other.invalid_reason = "example_other_reason";\n'
        'if (*error_reason == "example_compared_reason") {}\n'
    )
    _write(tmp_path, relative, source)
    _write(tmp_path, "manyforge_core/src/resource_addressed_kernel_status.cpp",
           'assessment.reason = "example_status_reason";\n')
    assert set(checker.used_codes(tmp_path)) == {
        "example_error_reason",
        "example_wrapped_reason",
        "example_summary_reason",
    }


def test_python_reasons_count_only_in_listed_files_and_forms(tmp_path: Path) -> None:
    assert checker._PY_REASONS["manyforge_operator/isaac.py"] == ("assignment",)
    source = (
        'reason = "example_assigned_reason"\n'
        'stop(reason="example_keyword_reason")\n'
        'print({"reason": "example_member_reason"})\n'
        'release_reason = "example_other_variable"\n'
    )
    _write(tmp_path, "manyforge_operator/isaac.py", source)
    _write(tmp_path, "manyforge_assistant_bridge/bridge.py",
           source.replace("example_", "bridge_"))
    _write(tmp_path, "manyforge_example/unlisted.py", source.replace("example_", "unlisted_"))
    assert set(checker.used_codes(tmp_path)) == {
        "example_assigned_reason",
        "example_keyword_reason",
        "bridge_member_reason",
    }


def test_python_constants_count_when_named_code(tmp_path: Path) -> None:
    relative = "manyforge_example/listed.py"
    source = (
        'COMMAND: Final = "example_command_name"\n'
        'FAULT_CODE: Final = "example_publication_failed"\n'
        '_MALFORMED_CODE = "example_malformed"\n'
        'LOG_CODE: Final = "example_log_tag"\n'
    )
    _write(tmp_path, relative, source)
    _write(tmp_path, "manyforge_example/unlisted.py", source.replace("example_", "unlisted_"))
    assert set(checker.used_codes(tmp_path)) == {
        "example_publication_failed",
        "example_malformed",
        "unlisted_publication_failed",
        "unlisted_malformed",
    }


def test_cpp_code_parameters_conditionals_and_returned_codes(tmp_path: Path) -> None:
    _write(
        tmp_path,
        "manyforge_example/src/owner.cpp",
        'void Require(bool condition, const std::string &code, std::string message);\n'
        'void Note(bool condition, const std::string &detail);\n'
        'Require(ok, "example_required", "message");\n'
        'Require(ok, busy ? "example_busy" : "example_idle", "message");\n'
        'Require(Text(v, "field_name") == "other_value", "example_compared", "m");\n'
        'Note(ok, "example_detail_not_a_code");\n'
        'return TypedError(a == B::kC ? "example_then" : x ? "example_else_then"\n'
        '                  : other_code, "message");\n'
        'return Result<void>::Err({"example_braced", "message", {}});\n'
        'std::optional<std::string_view> example_field_error(const T& v) noexcept {\n'
        '  if (!v.ok) return "example_returned";\n'
        '  return std::nullopt;\n'
        '}\n'
        'std::string_view describe(const T& v) { return "example_not_returned_code"; }\n',
    )
    _write(tmp_path, "manyforge_example/include/manyforge_example/alarm.hpp",
           'void MarkUnavailable(std::string code, std::string message);\n')
    _write(tmp_path, "manyforge_example/src/alarm.cpp",
           'MarkUnavailable("example_header_helper", "message");\n')
    assert set(checker.used_codes(tmp_path)) == {
        "example_required",
        "example_busy",
        "example_idle",
        "example_compared",
        "example_then",
        "example_else_then",
        "example_braced",
        "example_returned",
        "example_header_helper",
    }


def test_python_conditional_default_and_helper_codes(tmp_path: Path) -> None:
    _write(
        tmp_path,
        "manyforge_example/owner.py",
        'def _refuse(entry, code, message): ...\n'
        'class Refused(Exception):\n'
        '    code: Final = "example_class_code"\n'
        '_refuse(entry, "example_helper_code", "message")\n'
        'raise HeadlessApiError("example_then" if busy else "example_else", "m")\n'
        'record(reason_code=None if ok else "example_keyword")\n'
        'detail = {"code": reason or "example_default"}\n'
        'code = getattr(error, "code", None) or "example_assigned"\n'
        'other("example_not_a_code" if busy else "example_still_not")\n',
    )
    assert set(checker.used_codes(tmp_path)) == {
        "example_class_code",
        "example_helper_code",
        "example_then",
        "example_else",
        "example_keyword",
        "example_default",
        "example_assigned",
    }


def test_runtime_families_count_while_their_template_is_present(tmp_path: Path) -> None:
    used = checker.used_codes()
    for producer, families in checker._RUNTIME_FAMILIES.items():
        if (REPOSITORY_ROOT / producer).is_file():
            for template, codes in families.items():
                assert set(codes) <= set(used), template
    relative = "manyforge_program_engine/src/cycle_owner.cpp"
    template = '"program_cycle_state_" + std::string(CycleStateName('
    _write(tmp_path, relative, f"reason = {template}state_));\n")
    assert "program_cycle_state_running" in checker.used_codes(tmp_path)
    _write(tmp_path, relative, "reason = {};\n")
    assert "program_cycle_state_running" not in checker.used_codes(tmp_path)


def _closed_set(relative: str, name: str) -> set[str]:
    """String values of a module-level set/dict constant or an Enum class."""
    tree = ast.parse((REPOSITORY_ROOT / relative).read_text(encoding="utf-8"))
    for node in tree.body:
        if isinstance(node, ast.ClassDef) and node.name == name:
            return {
                item.value.value
                for item in node.body
                if isinstance(item, ast.Assign) and isinstance(item.value, ast.Constant)
            }
        target = getattr(node, "target", None) or (getattr(node, "targets", None) or [None])[0]
        if isinstance(node, (ast.Assign, ast.AnnAssign)) and getattr(target, "id", None) == name:
            value = node.value
            if isinstance(value, ast.Dict):
                return {v.value for v in value.values}
            return {
                item.value
                for item in ast.walk(value)
                if isinstance(item, ast.Constant) and isinstance(item.value, str)
            }
    raise AssertionError(f"{name} not found in {relative}")


def test_runtime_family_sets_match_their_sources() -> None:
    assert set(checker._PROGRAM_CYCLE_STATES) == _closed_set(
        "manyforge_headless_api/control_protocol.py", "ProgramCycleState")
    engine = (REPOSITORY_ROOT / "manyforge_program_engine/src/run_owner.cpp").read_text(
        encoding="utf-8")
    names = engine.split("RunStateName(const", 1)[1].split("\n}\n", 1)[0]
    assert set(checker._PROGRAM_RUN_STATES) == set(re.findall(r'return "(\w+)";', names))


def test_vocabulary_entries_count_only_when_referenced(tmp_path: Path) -> None:
    cpp, python = checker._CODE_VOCABULARIES
    _write(
        tmp_path,
        cpp,
        'inline constexpr char kExampleReferenced[] = "example_referenced";\n'
        'inline constexpr char kExampleWrapped[] =\n    "example_wrapped";\n'
        'inline constexpr char kExampleQuoted[] = "example_quoted";\n'
        'inline constexpr char kExampleDead[] = "example_dead";\n',
    )
    _write(
        tmp_path,
        python,
        'class ReasonCode(StrEnum):\n'
        '    EXAMPLE_PYTHON = "example_python"\n'
        '    EXAMPLE_PYTHON_DEAD = (\n        "example_python_dead"\n    )\n',
    )
    _write(
        tmp_path,
        "manyforge_example/src/owner.cpp",
        "use(reason_codes::kExampleReferenced, reason_codes::kExampleWrapped);\n"
        'compare(reason, "example_quoted");\n',
    )
    _write(tmp_path, "manyforge_example/owner.py", "use(ReasonCode.EXAMPLE_PYTHON)\n")
    # Generated catalog constants and tests never prove an entry used.
    _write(tmp_path, checker._GENERATED[0], 'constexpr char kExampleDead[] = "example_dead";\n')
    _write(tmp_path, "manyforge_example/test/test_owner.py",
           "use(ReasonCode.EXAMPLE_PYTHON_DEAD)\n")
    assert set(checker.used_codes(tmp_path)) == {
        "example_referenced",
        "example_wrapped",
        "example_quoted",
        "example_python",
    }


def test_catalog_rows_are_exactly_five_columns(tmp_path: Path) -> None:
    good = tmp_path / "good.tsv"
    good.write_text("# header\nexample_code\tExample\tThe full text.\t\tcode\n"
                    "example_old\tOld\tOld text.\t0.5.1\tcode\n"
                    "preempted\tPreempted\t\t\treason\n"
                    "example_happened\tHappened\tIt happened.\t\tevent\n", encoding="utf-8")
    assert checker.catalog_codes(good) == {
        "example_code": ("Example", "The full text.", "", "code"),
        "example_old": ("Old", "Old text.", "0.5.1", "code"),
        "preempted": ("Preempted", "", "", "reason"),
        "example_happened": ("Happened", "It happened.", "", "event")}
    for bad in (
        "example_code\tExample\t\tcode\n",
        "example_code\tExample\t\t\n",
        "example_code\tExample\t\t\tvalue\n",
        "example_code\t\tno compact text\t\tcode\n",
        "Not_A_Code\tExample\t\t\tcode\n",
        "single\tExample\t\t\tcode\n",
        "example_code\tA\t\t\tcode\nexample_code\tB\t\t\tcode\n",
        "example_code\tExample\t\tyes\tcode\n",
    ):
        path = tmp_path / "bad.tsv"
        path.write_text(bad, encoding="utf-8")
        with pytest.raises(SystemExit):
            checker.catalog_codes(path)


def test_generator_refuses_colliding_cpp_names() -> None:
    with pytest.raises(SystemExit):
        generator.render_cpp([("ab_c1", "A", "", "", "code"), ("ab_c_1", "B", "", "", "code")])


def test_a_retired_code_keeps_its_text_and_loses_its_constant() -> None:
    rows = [("example_live", "Live", "Live text.", "", "code"),
            ("example_old", "Old", "Old text.", "0.5.1", "code")]
    cpp = generator.render_cpp(rows)
    assert "kExampleLive" in cpp and "kExampleOld" not in cpp
    python = generator.render_python(rows, {})
    namespace: dict = {}
    exec(compile(python, "error_codes.py", "exec"), namespace)
    assert namespace["EXAMPLE_LIVE"] == "example_live" and "EXAMPLE_OLD" not in namespace
    assert namespace["ERROR_TEXT"]["example_old"] == ("Old", "Old text.")
    assert namespace["RETIRED_CODES"] == frozenset({"example_old"})
    assert '"example_old"' not in generator.render_http_status(rows)
    assert "example_old: [" in generator.render_typescript(rows)


def test_a_reason_row_has_text_but_no_constant_status_or_reasons() -> None:
    # OD-518 S-5: a reason renders text only.
    rows = [("example_wrapper_failed", "Wrapper", "", "", "code"),
            ("example_reason_a", "Reason A", "Reason text.", "", "reason")]
    assert "kExampleReasonA" not in generator.render_cpp(rows)
    assert '"example_reason_a"' not in generator.render_http_status(rows)
    namespace: dict = {}
    exec(compile(generator.render_python(rows, {
        "example_wrapper_failed": ["example_reason_a"], "example_reason_a": ["x"]}),
        "error_codes.py", "exec"), namespace)
    assert "EXAMPLE_REASON_A" not in namespace
    assert namespace["ERROR_TEXT"]["example_reason_a"] == ("Reason A", "Reason text.")
    assert namespace["REASONS"] == {"example_wrapper_failed": frozenset({"example_reason_a"})}
    assert namespace["RUN_REFUSAL_CODES"] == generator.RUN_REFUSAL_CODES


def _catalog(**retired: str) -> dict[str, tuple[str, str, str]]:
    codes = ("example_wrapper_failed", "example_reason_a", "example_reason_b", "example_old")
    return {code: ("Example", "", retired.get(code, ""), "code") for code in codes}


def _model(reasons=("example_reason_a",), allowed=("example_reason_a",), members=None) -> dict:
    return {"reasons": list(reasons),
            "allowed_reasons": {"example_wrapper_failed": sorted(allowed)},
            "members": {"example_wrapper_failed": members if members is not None else {
                "link": {"type": "string", "enum": ["l1", "l2"], "presence": "required"}}}}


def test_reason_tokens_and_typed_codes_need_catalog_rows() -> None:
    assert checker.model_problems(_catalog(), _model()) == []
    problems = checker.model_problems(_catalog(), _model(
        reasons=("example_reason_a", "example_unrowed", "example_reason_a"),
        allowed=("example_reason_a", "example_unlisted")))
    assert any("'example_reason_a' is listed twice" in p for p in problems)
    assert any("'example_unrowed' has no catalog row" in p for p in problems)
    assert any("'example_unlisted', which ErrorReason lacks" in p for p in problems)


def test_baseline_allows_only_appends_and_additive_details() -> None:
    old = checker.baseline_of(_catalog(example_old="0.5.1"), _model(), "0.5.0")
    same = checker.baseline_of(_catalog(example_old="0.5.1"), _model(), "tree")
    assert checker.baseline_problems(old, same) == []
    grown = checker.baseline_of(
        {**_catalog(example_old="0.5.1"), "example_new_failed": ("New", "", "")},
        _model(reasons=("example_reason_a", "example_reason_b"),
               allowed=("example_reason_a", "example_reason_b"),
               members={"link": {"type": "string", "enum": ["l1", "l2"], "presence": "required"},
                        "count": {"type": "integer", "presence": "omittable"}}), "tree")
    assert checker.baseline_problems(old, grown) == []
    catalog = _catalog(example_old="0.5.1")
    del catalog["example_reason_b"]
    revived = {**catalog, "example_old": ("Example", "", "")}
    for changed, expected in (
        (checker.baseline_of(catalog, _model(), "tree"), "was deleted"),
        (checker.baseline_of(revived, _model(), "tree"), "never reused"),
        (checker.baseline_of(_catalog(example_old="0.5.1"),
                             _model(reasons=("example_reason_b", "example_reason_a")), "tree"),
         "new tokens go at the end"),
        (checker.baseline_of(_catalog(example_old="0.5.1"), _model(allowed=()), "tree"),
         "no longer allows"),
        (checker.baseline_of(_catalog(example_old="0.5.1"), _model(members={}), "tree"),
         "was removed"),
        (checker.baseline_of(_catalog(example_old="0.5.1"), _model(members={
            "link": {"type": "string", "enum": ["l1"], "presence": "required"}}), "tree"),
         "a changed meaning is a new code"),
        (checker.baseline_of(_catalog(example_old="0.5.1"), _model(members={
            "link": {"type": "string", "enum": ["l1", "l2"], "presence": "required"},
            "count": {"type": "integer", "presence": "required"}}), "tree"),
         "must be omittable"),
    ):
        assert any(expected in p for p in checker.baseline_problems(old, changed)), expected


def test_details_model_reads_codes_arms_and_reasons(tmp_path: Path) -> None:
    details = tmp_path / "error_details.yaml"
    details.write_text(
        "reasons: [example_reason_a, example_reason_b]\n"
        "codes:\n"
        "  example_wrapper_failed:\n"
        "    arm: link_bound\n"
        "    reasons: [example_reason_b, example_reason_a]\n"
        "  example_plain_failed: {}\n"
        "arms:\n"
        "  link_bound:\n"
        "    members:\n"
        "      link: {type: string, enum: [l1], presence: required, note: \"a note\"}\n",
        encoding="utf-8")
    assert checker.details_model(details) == {
        "reasons": ["example_reason_a", "example_reason_b"],
        "allowed_reasons": {"example_plain_failed": [],
                            "example_wrapper_failed": ["example_reason_a", "example_reason_b"]},
        "members": {"example_plain_failed": {},
                    "example_wrapper_failed": {
                        "link": {"enum": ["l1"], "presence": "required", "type": "string"}}}}


def test_an_event_row_has_text_and_a_constant_but_no_status_or_reasons() -> None:
    # OD-561: an event is informational; it has a constant and text, no HTTP status.
    rows = [("example_failed", "Failed", "", "", "code"),
            ("example_happened", "Happened", "It happened.", "", "event"),
            ("example_gone", "Gone", "", "0.5.1", "event")]
    cpp = generator.render_cpp(rows)
    assert "namespace manyforge::core::event_codes" in cpp
    assert cpp.index("kExampleHappened") > cpp.index("namespace manyforge::core::event_codes")
    assert "kExampleGone" not in cpp
    assert "kExampleHappened" not in cpp.split("namespace manyforge::core::event_codes")[0]
    assert "inline constexpr EventCode kExampleHappened" in cpp  # its own type, no conversion to a code
    assert '"example_happened"' not in generator.render_http_status(rows)
    namespace: dict = {}
    exec(compile(generator.render_python(rows, {}), "error_codes.py", "exec"), namespace)
    assert namespace["EVENT_EXAMPLE_HAPPENED"] == "example_happened"
    assert "EXAMPLE_HAPPENED" not in namespace and "EVENT_EXAMPLE_GONE" not in namespace
    assert namespace["ERROR_TEXT"]["example_happened"] == ("Happened", "It happened.")
    assert "example_happened: [" in generator.render_typescript(rows)


def test_an_event_is_no_error_code_and_an_error_code_is_no_event(tmp_path: Path) -> None:
    _write(tmp_path, "manyforge_core/resources/error_catalog.tsv",
           "example_happened\tHappened\t\t\tevent\nexample_failed\tFailed\t\t\tcode\n")
    # The right use of each kind: no problem (the C++ event constant is an
    # `EventCode`; the compiler keeps it out of error parameters).
    _write(tmp_path, "manyforge_example/src/owner.cpp",
           "auto e = MakeError(error_codes::kExampleFailed);\n"
           "auto v = core::event_codes::kExampleHappened.token;\n"
           'auto h = MakeHistorianEvent("c", "example_type", "INFO", 1, w, p);\n')
    _write(tmp_path, "manyforge_example/owner.py",
           "from .error_codes import EVENT_EXAMPLE_HAPPENED\n"
           "record = {'kind': EVENT_EXAMPLE_HAPPENED, 'code': EVENT_EXAMPLE_HAPPENED}\n")
    assert checker.event_problems(checker.used_codes(tmp_path), tmp_path) == []
    # An event token by literal at an error-construction site.
    _write(tmp_path, "manyforge_example/src/owner.cpp", 'return Error("example_happened", "no");\n')
    problems = checker.event_problems(checker.used_codes(tmp_path), tmp_path)
    assert len(problems) == 1 and "'example_happened'" in problems[0]
    # An error code by literal at an event site (C++ event type, activity kind, Python kind).
    _write(tmp_path, "manyforge_example/src/owner.cpp",
           'auto h = MakeHistorianEvent("c", "example_failed", "INFO", 1, w, p);\n'
           'auto r = Record("example_failed", subject);\n')
    _write(tmp_path, "manyforge_example/owner.py", 'record = {"kind": "example_failed"}\n')
    problems = checker.event_problems(checker.used_codes(tmp_path), tmp_path)
    assert len(problems) == 3 and all("'example_failed'" in p and "as an event" in p for p in problems)


def test_an_event_row_is_no_code_of_the_details_model() -> None:
    catalog = {"example_happened": ("E", "", "", "event"), "example_failed": ("F", "", "", "code")}
    model = {"reasons": [], "allowed_reasons": {"example_happened": [], "example_failed": []}, "members": {}}
    problems = checker.model_problems(catalog, model)
    assert problems == ["event 'example_happened' is listed under `codes:` of the details model"]


def test_problem_paths_are_no_codes_however_the_call_or_kind_is_qualified(tmp_path: Path) -> None:
    # A literal followed by `[ns::]ProblemKind::` is a path, after any callee and
    # after an ErrorReason argument; a code literal elsewhere still counts.
    _write(tmp_path, "manyforge_example/src/owner.cpp",
           'throw ExampleIntegrityError("example_path_a", core::ProblemKind::mismatch);\n'
           'throw refused(core::ErrorReason::example_reason,\n'
           '              "example_path_b", manyforge::core::ProblemKind::stale);\n'
           'Fail<Error>("example_path_c", manyforge::core::ProblemKind::missing);\n'
           'throw ExampleError("example_real_code_two");\n')
    assert set(checker.used_codes(tmp_path)) == {"example_real_code_two"}


def test_cpp_json_stderr_tokens_need_a_live_row(tmp_path: Path) -> None:
    # The token first in a one-line JSON stderr diagnostic is a code or an
    # event; a missing or retired row is refused, a format substitution and a
    # test file are not uses.
    _write(tmp_path, "manyforge_core/resources/error_catalog.tsv",
           "example_stop_forced\tExample\t\t\tevent\n"
           "example_shutdown_incomplete\tExample\t\t\tcode\n"
           "example_retired_line\tExample\t\t0.5.0\tevent\n")
    _write(tmp_path, "manyforge_example/src/owner.cpp",
           'std::cerr << "{\\"code\\":\\"example_stop_forced\\",\\"step\\":\\"" << step;\n'
           'std::fputs("{\\"code\\":\\"example_shutdown_incomplete\\"}\\n", stderr);\n'
           'std::fprintf(stderr, "{\\"code\\":\\"example_uncatalogued_line\\"}\\n");\n'
           'std::cerr << "{\\"code\\":\\"example_retired_line\\"}\\n";\n'
           'std::fprintf(stderr, "{\\"code\\":\\"%s\\"}\\n", code);\n')
    _write(tmp_path, "manyforge_example/test/test_owner.cpp",
           'std::cerr << "{\\"code\\":\\"example_test_only_line\\"}\\n";\n')
    problems = checker.stderr_code_problems(tmp_path)
    assert len(problems) == 2
    assert "'example_retired_line'" in problems[0] and "retired in 0.5.0" in problems[0]
    assert "'example_uncatalogued_line'" in problems[1] and "missing" in problems[1]
    # An event token on a stderr line is no error use.
    assert "example_stop_forced" not in checker.used_codes(tmp_path)


def test_every_cpp_json_stderr_token_of_the_repository_has_a_live_row() -> None:
    assert checker.stderr_code_problems() == []
