#include "manyforge_program_engine/request_keys.hpp"

#include <array>

namespace manyforge::program_engine {

std::optional<std::string> FormatRequestKey(const KeyClass key_class,
                                            const std::uint64_t origin,
                                            const std::uint64_t sequence,
                                            const std::uint8_t part) {
  if (part >= 64U || origin >= (std::uint64_t{1} << 56U))
    return std::nullopt;
  std::array<std::uint8_t, 16> bytes{};
  bytes[0] = static_cast<std::uint8_t>((static_cast<unsigned>(key_class) << 6U) | part);
  for (int i = 0; i < 7; ++i)
    bytes[static_cast<std::size_t>(1 + i)] =
        static_cast<std::uint8_t>(origin >> (8U * static_cast<unsigned>(6 - i)));
  for (int i = 0; i < 8; ++i)
    bytes[static_cast<std::size_t>(8 + i)] =
        static_cast<std::uint8_t>(sequence >> (8U * static_cast<unsigned>(7 - i)));
  constexpr char kHex[] = "0123456789abcdef";
  std::string text;
  text.reserve(32U);
  for (const std::uint8_t byte : bytes) {
    text.push_back(kHex[byte >> 4U]);
    text.push_back(kHex[byte & 0x0FU]);
  }
  return text;
}

std::optional<std::string> ProgramKey(const std::uint64_t run_number,
                                      const std::uint64_t attempt_number,
                                      const std::uint16_t phase, const std::uint8_t part) {
  if (run_number < 1U || attempt_number < 1U || attempt_number >= (std::uint64_t{1} << 48U) ||
      phase < 1U)
    return std::nullopt;
  return FormatRequestKey(KeyClass::kProgram, run_number,
                          attempt_number * (std::uint64_t{1} << 16U) + phase, part);
}

std::optional<std::string> WithKeyPart(const std::string_view key, const std::uint8_t part) {
  if (key.size() != 32U || part >= 64U)
    return std::nullopt;
  for (const char c : key)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return std::nullopt;
  const auto nibble = [](const char c) {
    return static_cast<unsigned>(c <= '9' ? c - '0' : c - 'a' + 10);
  };
  // Byte 0 is (class << 6) | part (FormatRequestKey).
  const unsigned first = ((nibble(key[0]) << 4U) | nibble(key[1])) & 0xC0U;
  const unsigned with_part = first | part;
  constexpr char kHex[] = "0123456789abcdef";
  std::string text(key);
  text[0] = kHex[with_part >> 4U];
  text[1] = kHex[with_part & 0x0FU];
  return text;
}

std::string RunnerKeyMinter::Next() {
  // Origin 4 fits 56 bits and part 0 fits 6: the key always formats.
  return FormatRequestKey(KeyClass::kInternal, static_cast<std::uint64_t>(KeyMinter::kRunner),
                          next_++)
      .value_or(std::string());
}

}  // namespace manyforge::program_engine
