#pragma once

#include <arpa/inet.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace manyforge::core {

/// The longest text form of a client address (IPv6 with an embedded IPv4).
inline constexpr std::size_t kMaximumClientAddressTextBytes = 45U;

/// A client network address in fixed size, so a request attribution copies
/// without allocation. `family` is 0 (unknown), 4 (the first 4 bytes) or 6.
struct ClientAddressDTO final {
  std::uint8_t family{0U};
  std::array<std::uint8_t, 16> bytes{};

  [[nodiscard]] bool known() const noexcept { return family == 4U || family == 6U; }

  friend bool operator==(const ClientAddressDTO&, const ClientAddressDTO&) = default;
};

/// The address a text names (dotted IPv4 or IPv6 without a zone), or nullopt.
[[nodiscard]] inline std::optional<ClientAddressDTO> ParseClientAddress(
    const std::string_view text) noexcept {
  if (text.empty() || text.size() > kMaximumClientAddressTextBytes) return std::nullopt;
  char buffer[kMaximumClientAddressTextBytes + 1U];
  std::memcpy(buffer, text.data(), text.size());
  buffer[text.size()] = '\0';
  ClientAddressDTO address;
  in_addr v4{};
  in6_addr v6{};
  if (inet_pton(AF_INET, buffer, &v4) == 1) {
    address.family = 4U;
    std::memcpy(address.bytes.data(), &v4, 4U);
    return address;
  }
  if (inet_pton(AF_INET6, buffer, &v6) == 1) {
    address.family = 6U;
    std::memcpy(address.bytes.data(), &v6, 16U);
    return address;
  }
  return std::nullopt;
}

/// The canonical text of an address; empty when it is unknown.
[[nodiscard]] inline std::string FormatClientAddress(const ClientAddressDTO& address) {
  char buffer[INET6_ADDRSTRLEN];
  if (address.family == 4U) {
    in_addr v4{};
    std::memcpy(&v4, address.bytes.data(), 4U);
    if (inet_ntop(AF_INET, &v4, buffer, sizeof buffer) != nullptr) return buffer;
  } else if (address.family == 6U) {
    in6_addr v6{};
    std::memcpy(&v6, address.bytes.data(), 16U);
    if (inet_ntop(AF_INET6, &v6, buffer, sizeof buffer) != nullptr) return buffer;
  }
  return {};
}

}  // namespace manyforge::core
