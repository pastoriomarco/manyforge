#pragma once

#include <string_view>

namespace manyforge::core {

/// Typed reason of the Stop and of the moving Program node's failure.
inline constexpr std::string_view kCarriedObjectLostReason =
    "carried_object_lost";

struct ErrorCatalogRow final {
  std::string_view code;
  std::string_view compact_text;
};

inline constexpr ErrorCatalogRow kCarriedObjectLostRow{
    "scene.carried_object_lost", "Carried object lost"};

} // namespace manyforge::core
