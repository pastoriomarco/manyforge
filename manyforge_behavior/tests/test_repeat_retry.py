"""Repeat and retry decorator nodes: catalog entries and parameter schemas."""

import pytest
from pathlib import Path

from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.catalog_schema import (
    CatalogSchemaError,
    parse_schema,
    validate_value,
)


def test_loop_schema_and_json_schema_reject_zero_but_accept_indefinite():
    catalog = NodeCatalog(Path(__file__).parents[1] / "resources/node_catalog.yaml")
    for node_id in ("repeat", "retry"):
        parameter = catalog.get(node_id).parameters[0]
        for value in (-1, 1, 1_000_000):
            assert not validate_value(
                parameter.schema, value, registry=catalog.schema_registry
            )
        for value in (-2, 0, 1_000_001, True, 1.5):
            assert validate_value(
                parameter.schema, value, registry=catalog.schema_registry
            )
        projected = catalog.schema_registry.to_json_schema(parameter.schema)
        assert projected["minimum"] == -1
        assert projected["not"] == {"const": 0}


@pytest.mark.parametrize(
    "value", [True, "0", float("nan"), float("inf"), float("-inf")]
)
def test_numeric_exclusion_rejects_nonfinite_or_untyped_constraint(value):
    with pytest.raises(CatalogSchemaError):
        parse_schema({"type": "int", "constraints": {"not_equal": value}}, path="loop")


class TestCatalogEntries:
    """Tests for catalog entries."""

    def test_catalog_has_entries(self):
        """Load node_catalog.yaml, verify repeat and retry entries exist
        with correct kind=decorator, children constraints, and parameters."""
        catalog_path = Path(__file__).parent.parent / "resources" / "node_catalog.yaml"
        catalog = NodeCatalog(catalog_path)

        repeat_entry = None
        retry_entry = None
        for entry in catalog.entries:
            if entry.id == "repeat":
                repeat_entry = entry
            elif entry.id == "retry":
                retry_entry = entry

        assert repeat_entry is not None, "repeat entry not found in catalog"
        assert retry_entry is not None, "retry entry not found in catalog"

        assert repeat_entry.kind == "decorator"
        assert repeat_entry.children_min == 1
        assert repeat_entry.children_max == 1
        assert len(repeat_entry.parameters) == 1
        assert repeat_entry.parameters[0].id == "num_cycles"
        assert repeat_entry.parameters[0].required is False
        assert repeat_entry.parameters[0].default == -1
        assert repeat_entry.parameters[0].schema.schema_type == "int"
        assert dict(repeat_entry.parameters[0].schema.constraints) == {
            "min_inclusive": -1,
            "max_inclusive": 1_000_000,
            "not_equal": 0,
        }

        assert retry_entry.kind == "decorator"
        assert retry_entry.children_min == 1
        assert retry_entry.children_max == 1
        assert len(retry_entry.parameters) == 1
        assert retry_entry.parameters[0].id == "num_attempts"
        assert retry_entry.parameters[0].required is False
        assert retry_entry.parameters[0].default == -1
        assert retry_entry.parameters[0].schema.schema_type == "int"
        assert dict(retry_entry.parameters[0].schema.constraints) == {
            "min_inclusive": -1,
            "max_inclusive": 1_000_000,
            "not_equal": 0,
        }
