#pragma once

#include <manyforge_link_schema/error_details_generated.h>

#include <charconv>
#include <cmath>
#include <optional>
#include <string_view>

namespace manyforge::link {

// One borrowed view for both ends of a pick/place report. Use it before
// another builder allocation. Never infer a blocker from first_pair (which
// can be an allowed contact), or a depth from the configured limit.
struct BlockingPair {
  std::string_view a;
  std::string_view b;
  std::string_view classification;
  std::optional<double> depth_m;
  std::optional<double> limit_m{};
  std::optional<double> distance_m{};
  std::optional<double> clearance_m{};
};

[[nodiscard]] inline std::optional<BlockingPair> FirstBlockingPair(const LinkError& error) {
  const auto text = [](const flatbuffers::String* s) {
    return s ? s->string_view() : std::string_view{};
  };
  BlockingPair pair{};
  if (const auto* plan = error.details_as_planning_failure()) {
    pair = {text(plan->collision_body_a()), text(plan->collision_body_b()),
            text(plan->classification()), plan->penetration_depth_m()};
    if (pair.classification.empty()) pair.classification = "contact";
    if (pair.classification == "clearance") {
      const auto number = [](std::string_view s) -> std::optional<double> {
        if (s.empty()) return {};
        double value{};
        const auto end = s.data() + s.size();
        const auto [last, error] = std::from_chars(s.data(), end, value);
        if (error != std::errc{} || last != end || !std::isfinite(value)) return {};
        return value;
      };
      pair.distance_m = number(text(plan->collision_signed_distance_m()));
      pair.clearance_m = number(text(plan->collision_clearance_m()));
    }
  } else if (const auto* path = error.details_as_collision()) {
    if (error.reason() == ErrorReason::collision_validation_cancelled ||
        error.reason() == ErrorReason::collision_validation_wall_timeout ||
        error.reason() == ErrorReason::collision_validation_inconclusive) return {};
    const auto* result = path->collision_result();
    const auto* names = result ? result->first_failure_pair() : nullptr;
    if (names && names->size() == 2U) {
      pair = {text(names->Get(0)), text(names->Get(1)),
              result->signed_clearance_m() ? "clearance" : "contact", result->penetration_depth_m()};
      pair.distance_m = result->signed_clearance_m();
      pair.clearance_m = result->clearance_m();
    }
    if (const auto* rule = path->contact_rule()) {
      const auto a = text(rule->contact_body_a());
      const auto b = text(rule->contact_body_b());
      if (pair.a.empty() || pair.b.empty()) pair = {a, b, "contact", std::nullopt};
      if (pair.classification == "contact" &&
          ((a == pair.a && b == pair.b) || (a == pair.b && b == pair.a))) {
        pair.limit_m = rule->max_penetration_m();
        if (!pair.depth_m && rule->contact_present().value_or(false))
          pair.depth_m = rule->penetration_depth_m();
      }
    }
  }
  if (pair.a.empty() || pair.b.empty()) return {};
  if (pair.depth_m && (pair.classification != "contact" || !std::isfinite(*pair.depth_m) || *pair.depth_m < 0))
    pair.depth_m.reset();
  return pair;
}
}  // namespace manyforge::link
