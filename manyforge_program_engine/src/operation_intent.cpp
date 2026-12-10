#include "manyforge_program_engine/operation_intent.hpp"

#include <variant>

namespace manyforge::program_engine::intent {

CanonicalValue CoordinatePositionJson(const CoordinatePosition &position) {
  using Object = CanonicalValue::Object;
  if (const auto *angular = std::get_if<AngularPosition>(&position))
    return CanonicalValue(Object{{"value_rad", CanonicalValue(angular->value_rad)}, {"kind", CanonicalValue("angular_rad")}});
  return CanonicalValue(
      Object{{"value_m", CanonicalValue(std::get<LinearPosition>(position).value_m)}, {"kind", CanonicalValue("linear_m")}});
}

}  // namespace manyforge::program_engine::intent
