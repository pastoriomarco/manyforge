#pragma once
// The one cut-to-ceiling helper (OD-515 C14, OD-516 (3.5), C19): text that
// entered ManyForge from outside (ExternalText) is kept up to its ceiling at a
// UTF-8 boundary, and the cut is always marked.
#include <cstddef>
#include <string_view>

namespace manyforge::link {

/// ExternalText.text's capacity ("message", common.fbs TextCapacity).
inline constexpr std::size_t kExternalTextBytes = 1024U;
/// A robot controller's text is cut at 256 B by its producer (C19).
inline constexpr std::size_t kControllerTextBytes = 256U;

struct CutText {
  std::string_view text;
  bool cut = false;
};

/// Where the `\xNN` escape of an invalid byte (OD-552: upper-case hex, as
/// content_identity::utf8_nfc_escaping_invalid writes it) that `at` falls
/// strictly inside begins; `at` itself when no escape spans it. A cut at the
/// back goes before the escape, a cut at the front after it. No allocation.
[[nodiscard]] constexpr std::size_t EscapeBegin(const std::string_view text,
                                                const std::size_t at) noexcept {
  const auto hex = [](const char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
  };
  for (std::size_t back = 1U; back <= 3U && back <= at; ++back) {
    const std::size_t begin = at - back;
    if (text[begin] == '\\' && begin + 4U <= text.size() && text[begin + 1U] == 'x' &&
        hex(text[begin + 2U]) && hex(text[begin + 3U]))
      return begin;
  }
  return at;
}

/// `text` up to `ceiling` bytes, never splitting a UTF-8 sequence nor an
/// invalid byte's escape; `cut` is true when anything was left out. No
/// allocation.
[[nodiscard]] constexpr CutText CutToCeiling(const std::string_view text,
                                             const std::size_t ceiling) noexcept {
  if (text.size() <= ceiling) return {text, false};
  std::size_t end = ceiling;
  // Step back over continuation bytes (10xxxxxx) to the start of the sequence
  // that would be split.
  while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) --end;
  return {text.substr(0U, EscapeBegin(text, end)), true};
}

/// Keep the last `ceiling` bytes at the same UTF-8 and escape boundaries.
[[nodiscard]] constexpr CutText CutToSuffixCeiling(const std::string_view text,
                                                   const std::size_t ceiling) noexcept {
  if (text.size() <= ceiling) return {text, false};
  std::size_t start = text.size() - ceiling;
  while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0U) == 0x80U) ++start;
  if (const std::size_t escape = EscapeBegin(text, start); escape != start) start = escape + 4U;
  return {text.substr(start), true};
}

}  // namespace manyforge::link
