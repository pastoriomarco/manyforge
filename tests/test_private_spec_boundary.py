"""Focused adversarial tests for the private-spec repository boundary guard."""

from __future__ import annotations

import os
import subprocess
from pathlib import Path


_REPO_ROOT = Path(__file__).resolve().parents[1]
_SOURCE_CHECKER = _REPO_ROOT / "scripts/ci/check-private-spec-boundary.sh"
_ALLOWLIST_FILES = (
    "AGENTS.md",
    "docs/operations/STACK_SETUP.md",
    "scripts/dev-agent-session-start.sh",
    "scripts/regen-public-contracts.py",
    "tests/test_private_spec_boundary.py",
)
_RUNTIME_DIRECTORIES = (
    "docs/operations",
    "docs/guides",
    "docs/reference",
    "manyforge_assistant_bridge",
    "manyforge_composer/backend",
    "manyforge_behavior",
    "manyforge_core",
    "manyforge_roboplan",
    "manyforge_ros",
    "scripts",
    "examples",
)


def _boundary_repository(tmp_path: Path) -> tuple[Path, Path]:
    root = tmp_path / "repository"
    for relative in _RUNTIME_DIRECTORIES:
        (root / relative).mkdir(parents=True, exist_ok=True)
    for relative in _ALLOWLIST_FILES:
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("owner-neutral fixture\n", encoding="utf-8")
    (root / "README.md").write_text("fixture\n", encoding="utf-8")

    checker = root / "scripts/ci/check-private-spec-boundary.sh"
    checker.parent.mkdir(parents=True, exist_ok=True)
    checker.write_bytes(_SOURCE_CHECKER.read_bytes())
    checker.chmod(0o755)
    return root, checker


def _run_checker(
    root: Path,
    checker: Path,
    *,
    env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["bash", str(checker)],
        cwd=root,
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )


def test_private_spec_boundary_preserves_allowlist_and_rejects_runtime_file(
    tmp_path: Path,
) -> None:
    root, checker = _boundary_repository(tmp_path)
    (root / "AGENTS.md").write_text(
        "maintainer-only manyforge_specs reference\n",
        encoding="utf-8",
    )

    clean = _run_checker(root, checker)
    assert clean.returncode == 0

    violation = root / "manyforge_core/private_reference.py"
    violation.write_text(
        'PRIVATE_REPOSITORY = "manyforge_specs"\n',
        encoding="utf-8",
    )
    rejected = _run_checker(root, checker)

    assert rejected.returncode == 1
    assert "manyforge_core/private_reference.py" in rejected.stderr
    assert "PRIVATE_REPOSITORY" not in rejected.stderr


def test_private_spec_boundary_does_not_copy_unbounded_matching_line(
    tmp_path: Path,
) -> None:
    root, checker = _boundary_repository(tmp_path)
    (root / "manyforge_core/large_reference.py").write_text(
        "x" * 2_000_000 + "manyforge_specs\n",
        encoding="utf-8",
    )

    completed = _run_checker(root, checker)

    assert completed.returncode == 1
    assert "manyforge_core/large_reference.py" in completed.stderr
    assert len(completed.stderr) < 16_384


def test_private_spec_boundary_bounds_violation_inventory(tmp_path: Path) -> None:
    root, checker = _boundary_repository(tmp_path)
    for index in range(257):
        (root / "manyforge_core" / f"violation_{index:03d}.py").write_text(
            'PRIVATE_REPOSITORY = "manyforge_specs"\n',
            encoding="utf-8",
        )

    completed = _run_checker(root, checker)

    assert completed.returncode == 1
    assert "more than 256 violating files" in completed.stderr
    assert completed.stderr.count("manyforge_core/violation_") == 256


def test_private_spec_boundary_fails_closed_when_grep_fails(
    tmp_path: Path,
) -> None:
    root, checker = _boundary_repository(tmp_path)
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir()
    grep = fake_bin / "grep"
    grep.write_text(
        "#!/bin/sh\n"
        "printf '%s\\n' 'synthetic grep failure' >&2\n"
        "exit 2\n",
        encoding="utf-8",
    )
    grep.chmod(0o755)

    completed = _run_checker(
        root,
        checker,
        env={**os.environ, "PATH": f"{fake_bin}:{os.environ['PATH']}"},
    )

    assert completed.returncode == 2
    assert "grep failed while scanning" in completed.stderr
    assert len(completed.stderr) < 4_096
    assert "OK:" not in completed.stdout


def test_private_spec_boundary_fails_closed_on_malformed_tool_output(
    tmp_path: Path,
) -> None:
    root, checker = _boundary_repository(tmp_path)
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir()
    grep = fake_bin / "grep"
    grep.write_text(
        "#!/bin/sh\n"
        "printf '%s' 'not-nul-terminated'\n"
        "exit 0\n",
        encoding="utf-8",
    )
    grep.chmod(0o755)

    completed = _run_checker(
        root,
        checker,
        env={**os.environ, "PATH": f"{fake_bin}:{os.environ['PATH']}"},
    )

    assert completed.returncode == 2
    assert "non-NUL-terminated path inventory" in completed.stderr
    assert "OK:" not in completed.stdout


def test_private_spec_boundary_rejects_tool_path_outside_scan_root(
    tmp_path: Path,
) -> None:
    root, checker = _boundary_repository(tmp_path)
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir()
    grep = fake_bin / "grep"
    grep.write_text(
        "#!/bin/sh\n"
        "printf 'AGENTS.md\\0'\n"
        "exit 0\n",
        encoding="utf-8",
    )
    grep.chmod(0o755)

    completed = _run_checker(
        root,
        checker,
        env={**os.environ, "PATH": f"{fake_bin}:{os.environ['PATH']}"},
    )

    assert completed.returncode == 2
    assert "path outside the file scan root" in completed.stderr
    assert "OK:" not in completed.stdout


def test_private_spec_boundary_fails_closed_on_symlinked_scan_root(
    tmp_path: Path,
) -> None:
    root, checker = _boundary_repository(tmp_path)
    (root / "examples").rmdir()
    external = tmp_path / "external"
    external.mkdir()
    (root / "examples").symlink_to(external, target_is_directory=True)

    completed = _run_checker(root, checker)

    assert completed.returncode == 2
    assert "runtime scan root is a symlink" in completed.stderr
    assert "OK:" not in completed.stdout


def test_boundary_covers_schema_sources_and_generated_outputs(tmp_path: Path) -> None:
    root, checker = _boundary_repository(tmp_path)
    references = {
        "manyforge_link_schema/data/history.yaml": "manyforge_specs",
        "manyforge_link_schema/schema/generated.fbs": "docs/plans/contract.md",
        "manyforge_composer/frontend/src/generated/types.ts": "docs/decisions/contract.md",
    }
    for relative, reference in references.items():
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(reference, encoding="utf-8")

    rejected = _run_checker(root, checker)
    assert rejected.returncode == 1
    for relative in references:
        assert relative in rejected.stderr


def _without_specs_env() -> dict[str, str]:
    environment = dict(os.environ)
    environment.pop("MANYFORGE_SPECS_DIR", None)
    return environment


def test_boundary_refuses_design_and_plan_document_names(tmp_path: Path) -> None:
    root, checker = _boundary_repository(tmp_path)
    (root / "manyforge_ros/names_a_design.cpp").write_text(
        "// see SOME_FEATURE_DESIGN.md section 3\n", encoding="utf-8"
    )
    (root / "manyforge_ros_extra").mkdir()
    (root / "manyforge_ros_extra/names_a_plan.py").write_text(
        "# SOME_RELEASE_PLAN.md\n", encoding="utf-8"
    )

    rejected = _run_checker(root, checker, env=_without_specs_env())

    assert rejected.returncode == 1
    assert "manyforge_ros/names_a_design.cpp (SOME_FEATURE_DESIGN.md)" in rejected.stderr
    # A file outside the runtime scan roots is covered too.
    assert "manyforge_ros_extra/names_a_plan.py (SOME_RELEASE_PLAN.md)" in rejected.stderr


def test_boundary_accepts_a_design_name_that_is_a_public_file(tmp_path: Path) -> None:
    root, checker = _boundary_repository(tmp_path)
    (root / "docs/reference/PUBLIC_DESIGN.md").write_text("public\n", encoding="utf-8")
    (root / "manyforge_ros/uses_public.cpp").write_text(
        "// see docs/reference/PUBLIC_DESIGN.md\n", encoding="utf-8"
    )

    accepted = _run_checker(root, checker, env=_without_specs_env())

    assert accepted.returncode == 0, accepted.stderr


def test_boundary_derives_document_names_from_the_specs_checkout(tmp_path: Path) -> None:
    root, checker = _boundary_repository(tmp_path)
    specs = tmp_path / "manyforge_specs/docs/architecture"
    specs.mkdir(parents=True)
    (specs / "EXECUTION_MODEL.md").write_text("private\n", encoding="utf-8")
    (specs / "README.md").write_text("private\n", encoding="utf-8")
    (root / "manyforge_ros/names_a_model.cpp").write_text(
        "// EXECUTION_MODEL.md section 1\n", encoding="utf-8"
    )
    (root / "manyforge_ros/substring.cpp").write_text(
        "// MY_EXECUTION_MODEL.md is another file\n", encoding="utf-8"
    )

    # The sibling checkout is found without a variable.
    rejected = _run_checker(root, checker, env=_without_specs_env())
    assert rejected.returncode == 1
    assert "manyforge_ros/names_a_model.cpp (EXECUTION_MODEL.md)" in rejected.stderr
    assert "substring.cpp" not in rejected.stderr
    # A name that is also a file of the public tree (README.md) does not count.
    assert "README.md)" not in rejected.stderr

    # The variable names another checkout.
    other = tmp_path / "other_specs/docs"
    other.mkdir(parents=True)
    (other / "OTHER.md").write_text("private\n", encoding="utf-8")
    elsewhere = _run_checker(
        root, checker, env={**_without_specs_env(), "MANYFORGE_SPECS_DIR": str(tmp_path / "other_specs")}
    )
    assert elsewhere.returncode == 0, elsewhere.stderr
