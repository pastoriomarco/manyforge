# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
"""Model file diagnostics during perception preparation."""

import errno
import json
import os
from pathlib import Path
import runpy

import pytest


BUILDER = Path(__file__).resolve().parents[1] / "scripts/perception-image/manyforge_build_engines"


@pytest.mark.parametrize("cause", [errno.ENOENT, errno.EISDIR])
def test_unreadable_model_names_file_cause_and_site_setting(tmp_path, monkeypatch, capsys, cause):
    model = tmp_path / "model files" / "detector.onnx"
    if cause == errno.EISDIR:
        model.mkdir(parents=True)
    configuration = tmp_path / "configuration.json"
    configuration.write_text(json.dumps({
        "detector": {"model_uri": str(model)},
        "engines": [{"id": "detector", "source": "detector.model_uri", "trtexec_arguments": []}],
    }))
    main = runpy.run_path(str(BUILDER))["main"]
    monkeypatch.setitem(main.__globals__, "device", lambda: "test")
    monkeypatch.setitem(main.__globals__, "tensorrt_version", lambda: "test")

    assert main([str(BUILDER), str(configuration), str(tmp_path)]) == 1
    line, = capsys.readouterr().err.splitlines()
    assert str(model) in line
    assert os.strerror(cause) in line
    assert "model_folders" in line
    assert "site settings" in line
    assert not list(tmp_path.glob("*.plan*"))
