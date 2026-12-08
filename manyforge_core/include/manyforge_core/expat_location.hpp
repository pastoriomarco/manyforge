#pragma once

#include <expat.h>

#include <cstdint>

namespace manyforge::core {

// Expat's parse-location values, chosen by expat version in one place
// (OD-504). Expat 2.9 deprecates XML_GetCurrentLineNumber, ...ColumnNumber,
// ...ByteIndex and ...ByteCount for their 64-bit forms, which older expat
// lacks; supported images carry expat 2.5 to 2.9. Every caller uses these
// functions instead of the expat calls.
//
// Remove this header, and call the *64 functions directly, once every
// supported image ships expat >= 2.9.
#if XML_MAJOR_VERSION > 2 || (XML_MAJOR_VERSION == 2 && XML_MINOR_VERSION >= 9)
#define MANYFORGE_EXPAT_HAS_LOCATION64 1
#else
#define MANYFORGE_EXPAT_HAS_LOCATION64 0
#endif

/// Line of the current parse event (1-based); 0 on error.
[[nodiscard]] inline std::uint64_t expat_line_number(XML_Parser parser) {
#if MANYFORGE_EXPAT_HAS_LOCATION64
  return XML_GetCurrentLineNumber64(parser);
#else
  return static_cast<std::uint64_t>(XML_GetCurrentLineNumber(parser));
#endif
}

/// Column of the current parse event (0-based).
[[nodiscard]] inline std::uint64_t expat_column_number(XML_Parser parser) {
#if MANYFORGE_EXPAT_HAS_LOCATION64
  return XML_GetCurrentColumnNumber64(parser);
#else
  return static_cast<std::uint64_t>(XML_GetCurrentColumnNumber(parser));
#endif
}

/// Byte offset of the current parse event in the input; -1 on error.
[[nodiscard]] inline std::int64_t expat_byte_index(XML_Parser parser) {
#if MANYFORGE_EXPAT_HAS_LOCATION64
  return XML_GetCurrentByteIndex64(parser);
#else
  return static_cast<std::int64_t>(XML_GetCurrentByteIndex(parser));
#endif
}

/// Number of input bytes of the current parse event; 0 inside an internal
/// entity.
[[nodiscard]] inline std::uint64_t expat_byte_count(XML_Parser parser) {
#if MANYFORGE_EXPAT_HAS_LOCATION64
  return XML_GetCurrentByteCount64(parser);
#else
  const int count = XML_GetCurrentByteCount(parser);
  return count < 0 ? 0U : static_cast<std::uint64_t>(count);
#endif
}

#undef MANYFORGE_EXPAT_HAS_LOCATION64

}  // namespace manyforge::core
