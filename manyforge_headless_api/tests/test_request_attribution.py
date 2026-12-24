"""The History caller: transport, assurance and client address of a request."""

from __future__ import annotations

from manyforge_headless_api.activity_history import (
    bind_request_caller,
    caller,
    client_address_text,
    request_caller,
    unbind_request_caller,
)


def test_client_address_text_is_canonical_or_none() -> None:
    assert client_address_text("192.168.1.7") == "192.168.1.7"
    assert client_address_text("FE80:0:0:0:0:0:0:1%eth0") == "fe80::1"
    assert client_address_text("testclient") is None
    assert client_address_text("") is None
    assert client_address_text(None) is None


def test_bound_request_names_transport_and_address() -> None:
    token = bind_request_caller("req-1", "ws", "10.0.0.2")
    try:
        assert request_caller() == {
            "request_id": "req-1",
            "transport": "ws",
            "client_address": "10.0.0.2",
        }
        named = caller(request_key="k", source_label="composer_ui")
    finally:
        unbind_request_caller(token)
    assert named == {
        "request_id": "req-1",
        "request_key": "k",
        "source_label": "composer_ui",
        "transport": "ws",
        "assurance": "unverified",
        "client_address": "10.0.0.2",
    }
    assert request_caller() == {}


def test_a_principal_makes_the_caller_externally_authenticated() -> None:
    token = bind_request_caller(None, "mcp", None)
    try:
        named = caller(principal_id="operator.1")
    finally:
        unbind_request_caller(token)
    assert named == {
        "transport": "mcp",
        "principal_id": "operator.1",
        "assurance": "externally_authenticated",
    }


def test_nothing_known_is_no_caller() -> None:
    assert caller() is None
