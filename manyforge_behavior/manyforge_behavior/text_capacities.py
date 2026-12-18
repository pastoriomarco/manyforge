"""Generated from manyforge_link_schema/schema/common.fbs (TextCapacity) by
manyforge_link_schema/tools/generate_text_capacities.py; do not edit.

The named UTF-8 byte bounds of the link schemas (C++:
``link::catalog::k<Name>Bytes``).
"""

from __future__ import annotations

from typing import Final

IDENTITY_BYTES: Final = 128
TEXT_BYTES: Final = 256
MESSAGE_BYTES: Final = 1024
PROGRAM_VALUE_BYTES: Final = 16384

__all__ = [
    "IDENTITY_BYTES",
    "TEXT_BYTES",
    "MESSAGE_BYTES",
    "PROGRAM_VALUE_BYTES",
]
