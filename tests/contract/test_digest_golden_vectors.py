"""The five cross-language digests against shared golden vectors (OD-470 (aj)).

Each of these digests is computed in one language and checked in the other
(BEHAVIOUR-INVENTORY-042-interfaces addendum): the node catalog's
`catalog_digest`, the alarm catalog's `descriptor_digest`, the
`prepared_activation_id`, a preview's `receipt_digest` and the run capture's
`node_policy_digest`. digest_vectors/five_digests.json holds one fixed vector
per digest (its document, the preimage its rule selects in RFC 8785 form, the
expected digest, and both sites); this test computes each through the Python
site's own canonicalization, digest_vectors/test_digest_golden_vectors.cpp
through the C++ one. The vectors carry the values where two canonical forms
differ (binary64 spelling, UTF-16 member order, non-ASCII text).
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
from typing import Any, Callable

import pytest
import rfc8785

from manyforge_behavior.canonical_artifact import (
    canonical_json_bytes,
    compute_omitted_field_digest,
    raw_sha256_digest,
)
from manyforge_headless_api.execution import _canonical_json as execution_canonical_json

VECTORS = Path(__file__).resolve().parent / "digest_vectors" / "five_digests.json"


def _load() -> dict[str, Any]:
    return json.loads(VECTORS.read_bytes())


def _sha256(content: bytes) -> str:
    return "sha256:" + hashlib.sha256(content).hexdigest()


def _preimage(vector: dict[str, Any]) -> Any:
    rule = vector["rule"]
    document = vector["document"]
    if rule["kind"] == "omit_member":
        return {name: value for name, value in document.items() if name != rule["member"]}
    if rule["kind"] == "members":
        return {name: document[name] for name in rule["members"]}
    assert rule["kind"] == "whole", rule
    return document


# Each Python site's own computation (the file and lines are in the vector).
SITES: dict[str, Callable[[dict[str, Any]], tuple[bytes, str]]] = {
    # catalog.py:685, generate_effective_node_catalog.py:24.
    "node_catalog": lambda v: (
        canonical_json_bytes(_preimage(v)),
        compute_omitted_field_digest(v["document"], own_field="catalog_digest"),
    ),
    # scripts/regen.py step_alarm_catalog.
    "alarm_descriptor": lambda v: (
        canonical_json_bytes(_preimage(v)),
        raw_sha256_digest(canonical_json_bytes(_preimage(v))),
    ),
    # activation_preparer.py _require_stored_product.
    "prepared_activation_id": lambda v: (
        rfc8785.dumps(_preimage(v)), _sha256(rfc8785.dumps(_preimage(v)))
    ),
    # execution.py motion / capability-command preview receipts.
    "preview_receipt": lambda v: (
        execution_canonical_json(_preimage(v)),
        _sha256(execution_canonical_json(_preimage(v))),
    ),
    # service.py run projection's node policies.
    "node_policy": lambda v: (rfc8785.dumps(_preimage(v)), _sha256(rfc8785.dumps(_preimage(v)))),
}


def test_the_vector_file_is_canonical_and_names_the_five_digests() -> None:
    raw = VECTORS.read_bytes().removesuffix(b"\n")
    assert rfc8785.dumps(json.loads(raw)) == raw
    assert [vector["name"] for vector in _load()["vectors"]] == list(SITES)


@pytest.mark.parametrize("name", list(SITES))
def test_the_python_site_computes_the_golden_digest(name: str) -> None:
    (vector,) = [row for row in _load()["vectors"] if row["name"] == name]
    preimage, digest = SITES[name](vector)
    assert preimage.decode("utf-8") == vector["preimage"]
    assert digest == vector["expected"]
    if isinstance(vector["document"], dict) and vector["digest"] in vector["document"]:
        assert vector["document"][vector["digest"]] == vector["expected"]
