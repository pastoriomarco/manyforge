#pragma once

// JSON text the engine reads and writes outside the canonical wire (S2.2):
// the stored-values register file, which the Python runner wrote with
// `json.dumps(sort_keys=True, indent=1)` (format v5, persistent_keys.py
// `_encode`), and the declaration fingerprint, which hashes Python's compact
// ASCII spelling (persistent_keys.py `declaration_fingerprint`). The wire
// itself stays RFC 8785 (content_identity::canonical_json).

#include "manyforge_program_engine/types.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <variant>

namespace manyforge::program_engine::json_text {

/// The nesting a register document can need (document, rows, a row, a value
/// of up to 64 levels).
inline constexpr std::size_t kMaximumDepth = 72U;

/// Parses exactly one RFC 8259 JSON text of at most `maximum_bytes`: any
/// whitespace and member order, `\u` escapes (surrogate pairs joined). A
/// duplicate member name, a lone surrogate, a non-finite number, invalid or
/// non-NFC UTF-8 and trailing data are refused with a message; `-0` reads
/// as 0 (CanonicalValue has no negative zero).
[[nodiscard]] std::variant<CanonicalValue, std::string> Parse(
    std::string_view text, std::size_t maximum_bytes);

/// Python's `json.dumps(value, sort_keys=True, separators=(",", ":"))`
/// spelling: compact, members sorted by code point, every non-ASCII
/// character as a lowercase `\uXXXX` escape (surrogate pairs above the BMP).
/// Integral numbers within ±2^53 are written as integers; other numbers are
/// not needed by its callers and are written in RFC 8785 form.
[[nodiscard]] std::string PythonCompactAscii(const CanonicalValue &value);

}  // namespace manyforge::program_engine::json_text
