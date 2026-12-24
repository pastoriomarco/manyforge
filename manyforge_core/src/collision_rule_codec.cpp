#include <manyforge_core/collision_rule_codec.hpp>

#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_link_schema/shared_generated.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::core {
namespace {

namespace sj = link::schema_json;
using content_identity::CanonicalValue;
using Fbb = flatbuffers::FlatBufferBuilder;

// --- The schema form (shared.fbs CollisionRule; C7, OD-497 (23)) -------------

/// One side (`a` or `b`) written as the union vector's types and values.
struct Side final {
  flatbuffers::Offset<flatbuffers::Vector<link::CollisionRuleSelection>> types;
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<void>>> values;
};

using Written = std::pair<link::CollisionRuleSelection, flatbuffers::Offset<void>>;

/// One selection of a kind the schema has (the authored kinds; the admitted
/// form shares all but its resolved ones).
template <class Selected>
[[nodiscard]] Written WriteSelected(Fbb& fbb, const Selected& selected) {
  using Kind = link::CollisionRuleSelection;
  if constexpr (std::is_same_v<Selected, CollisionRuleComponentSelection>) {
    const auto component = fbb.CreateString(selected.component_id.value());
    return {Kind::component, link::CreateCollisionRuleComponentSelection(fbb, component).Union()};
  } else if constexpr (std::is_same_v<Selected, CollisionRuleCollisionBodySelection>) {
    const auto component = fbb.CreateString(selected.body.component_id.value());
    const auto body = fbb.CreateString(selected.body.collision_body_id.value());
    return {Kind::collision_body, link::CreateCollisionRuleCollisionBodySelection(fbb, component, body).Union()};
  } else if constexpr (std::is_same_v<Selected, CollisionRuleLinkSelection>) {
    const auto component = fbb.CreateString(selected.component_id.value());
    const auto link_name = fbb.CreateString(selected.link);
    return {Kind::link, link::CreateCollisionRuleLinkSelection(fbb, component, link_name).Union()};
  } else if constexpr (std::is_same_v<Selected, CollisionRuleAttachedObjectSelection>) {
    const auto component = fbb.CreateString(selected.component_id.value());
    const auto role = selected.collision_body_role_id ? fbb.CreateString(*selected.collision_body_role_id)
                                                      : flatbuffers::Offset<flatbuffers::String>{};
    return {Kind::attached_object, link::CreateCollisionRuleAttachedObjectSelection(fbb, component, role).Union()};
  } else if constexpr (std::is_same_v<Selected, CollisionRuleSceneObjectsSelection>) {
    return {Kind::scene_objects, link::CreateCollisionRuleSceneObjectsSelection(fbb).Union()};
  } else if constexpr (std::is_same_v<Selected, CollisionRuleSceneObjectSelection>) {
    const auto resource = fbb.CreateString(selected.scene_resource_id.value());
    return {Kind::scene_object, link::CreateCollisionRuleSceneObjectSelection(fbb, resource).Union()};
  } else if constexpr (std::is_same_v<Selected, CollisionRuleModelGroupSelection>) {
    const auto component = fbb.CreateString(selected.component_id.value());
    const auto group = fbb.CreateString(selected.group);
    return {Kind::model_group, link::CreateCollisionRuleModelGroupSelection(fbb, component, group).Union()};
  } else {
    static_assert(std::is_same_v<Selected, CollisionRuleActiveTcpContactBodiesSelection>);
    return {Kind::active_tcp_contact_bodies, link::CreateCollisionRuleActiveTcpContactBodiesSelection(fbb).Union()};
  }
}

[[nodiscard]] Side WriteSide(Fbb& fbb, const std::vector<CollisionRuleSelectionDTO>& side) {
  std::vector<link::CollisionRuleSelection> types;
  std::vector<flatbuffers::Offset<void>> values;
  types.reserve(side.size());
  values.reserve(side.size());
  for (const auto& selection : side) {
    const auto [type, value] = std::visit([&](const auto& selected) { return WriteSelected(fbb, selected); }, selection);
    types.push_back(type);
    values.push_back(value);
  }
  return {fbb.CreateVector(types), fbb.CreateVector(values)};
}

[[nodiscard]] link::ContactReleaseEvidenceMode EvidenceMode(const ContactReleaseEvidenceMode mode) noexcept {
  return mode == ContactReleaseEvidenceMode::kSignedPenetration ? link::ContactReleaseEvidenceMode::signed_penetration
                                                               : link::ContactReleaseEvidenceMode::binary_contact;
}

/// The rule without its sides (`a`, `b` given or not), finished in `fbb`.
void WriteRule(Fbb& fbb, const std::string& rule_id, const std::optional<std::pair<Side, Side>>& sides,
               const CollisionRuleValue& value) {
  const auto id = fbb.CreateString(rule_id);
  flatbuffers::Offset<link::CollisionContactRule> contact;
  flatbuffers::Offset<link::CollisionReleaseRule> release;
  if (const auto* rule = std::get_if<CollisionContactRule>(&value)) {
    flatbuffers::Offset<link::CollisionSpringGroup> spring_group;
    if (rule->spring_group) {
      const auto& group = *rule->spring_group;
      // RFC 8785 has no negative zero.
      std::vector<double> axis;
      for (const double component : group.axis) axis.push_back(component == 0.0 ? 0.0 : component);
      const auto component = fbb.CreateString(group.component_id.value());
      const auto element = fbb.CreateString(group.element_id);
      spring_group = link::CreateCollisionSpringGroup(fbb, component, element, fbb.CreateVector(axis));
    }
    link::CollisionContactRuleBuilder builder(fbb);
    if (rule->max_penetration_m) builder.add_max_penetration_m(*rule->max_penetration_m);
    builder.add_end_from_fraction(rule->end_from_fraction);
    if (rule->max_compression_step_m) builder.add_max_compression_step_m(*rule->max_compression_step_m);
    if (!spring_group.IsNull()) builder.add_spring_group(spring_group);
    contact = builder.Finish();
  } else if (const auto* rule = std::get_if<CollisionReleaseRule>(&value)) {
    link::CollisionReleaseRuleBuilder builder(fbb);
    builder.add_release_evidence_mode(EvidenceMode(rule->release_evidence_mode));
    builder.add_enforce_max_start_penetration(rule->enforce_max_start_penetration);
    builder.add_max_start_penetration_m(rule->max_start_penetration_m);
    builder.add_release_tolerance_m(rule->release_tolerance_m);
    builder.add_min_release_progress_m(rule->min_release_progress_m);
    builder.add_require_separation_by_end(rule->require_separation_by_end);
    builder.add_require_strictly_decreasing_penetration(rule->require_strictly_decreasing_penetration);
    builder.add_allow_recontact(rule->allow_recontact);
    release = builder.Finish();
  }
  link::CollisionRuleBuilder builder(fbb);
  builder.add_rule_id(id);
  if (sides) {
    builder.add_a_type(sides->first.types);
    builder.add_a(sides->first.values);
    builder.add_b_type(sides->second.types);
    builder.add_b(sides->second.values);
  }
  if (const auto* clearance = std::get_if<CollisionClearanceRule>(&value)) {
    builder.add_clearance_m(clearance->clearance_m);
  }
  if (!contact.IsNull()) builder.add_contact(contact);
  if (!release.IsNull()) builder.add_release(release);
  fbb.Finish(builder.Finish());
}

[[nodiscard]] CanonicalValue RuleJson(const Fbb& fbb) {
  static const int kTable = sj::TableIndex("CollisionRule");
  return sj::ToCanonicalValue(
      reinterpret_cast<const flatbuffers::Table*>(flatbuffers::GetRoot<link::CollisionRule>(fbb.GetBufferPointer())),
      kTable);
}

// --- The admitted form, for identities and records only (not an interface) ---

/// One selection the schema has, as its union value with `kind` (the same
/// member and token as an authored rule's side).
[[nodiscard]] CanonicalValue SchemaSelectionValue(Fbb& fbb, const Written& written) {
  static const int kUnion = sj::EnumIndex("CollisionRuleSelection");
  fbb.Finish(written.second);
  const auto& selections = sj::EnumAt(kUnion);
  std::size_t i = 1;
  while (selections.values[i].value != static_cast<std::int64_t>(written.first)) ++i;
  auto members = sj::ToCanonicalValue(flatbuffers::GetRoot<flatbuffers::Table>(fbb.GetBufferPointer()),
                                      selections.values[i].table)
                     .take_object();
  members.emplace_back("kind", CanonicalValue(selections.values[i].json));
  return CanonicalValue(std::move(members));
}

[[nodiscard]] CanonicalValue ResolvedIds(const std::vector<std::string>& ids) {
  CanonicalValue::Array values;
  values.reserve(ids.size());
  for (const auto& id : ids) values.emplace_back(id);
  return CanonicalValue(std::move(values));
}

/// `fbb` is cleared and reused.
[[nodiscard]] CanonicalValue selection_value(Fbb& fbb, const CollisionRuleSelection& selection) {
  return std::visit(
      [&](const auto& selected) {
        using Selected = std::decay_t<decltype(selected)>;
        if constexpr (std::is_same_v<Selected, CollisionRuleResolvedBodiesSelection>) {
          return CanonicalValue(CanonicalValue::Object{{"kind", CanonicalValue("collision_bodies")},
                                                       {"collision_body_ids", ResolvedIds(selected.collision_body_ids)}});
        } else if constexpr (std::is_same_v<Selected, CollisionRuleResolvedAttachedObjectSelection>) {
          return CanonicalValue(CanonicalValue::Object{{"kind", CanonicalValue("attached_object")},
                                                       {"parent_body_ids", ResolvedIds(selected.parent_body_ids)}});
        } else {
          fbb.Clear();
          return SchemaSelectionValue(fbb, WriteSelected(fbb, selected));
        }
      },
      selection);
}

}  // namespace

content_identity::CanonicalValue CollisionRulesValue(const std::vector<CollisionRuleDTO>& rules) {
  CanonicalValue::Array rows;
  rows.reserve(rules.size());
  Fbb fbb;
  for (const auto& rule : rules) {
    fbb.Clear();
    std::optional<std::pair<Side, Side>> sides;
    if (!rule.a.empty() || !rule.b.empty()) {
      const auto a = WriteSide(fbb, rule.a);
      sides.emplace(a, WriteSide(fbb, rule.b));
    }
    WriteRule(fbb, rule.rule_id, sides, rule.value);
    rows.push_back(RuleJson(fbb));
  }
  return CanonicalValue(std::move(rows));
}

content_identity::CanonicalValue CollisionRulesValue(const std::vector<CollisionRule>& rules) {
  // The rule's value and the selections the schema has are the schema's; the
  // resolved selections (ids) have no schema form: they are written here.
  CanonicalValue::Array rows;
  rows.reserve(rules.size());
  Fbb fbb;
  for (const auto& rule : rules) {
    fbb.Clear();
    WriteRule(fbb, rule.rule_id, std::nullopt, rule.value);
    auto fields = RuleJson(fbb).take_object();
    if (rule.has_selections()) {
      for (const auto& [name, side] : {std::pair{"a", &rule.a}, std::pair{"b", &rule.b}}) {
        CanonicalValue::Array selections;
        selections.reserve(side->size());
        for (const auto& selection : *side) selections.push_back(selection_value(fbb, selection));
        fields.emplace_back(name, CanonicalValue(std::move(selections)));
      }
    }
    rows.emplace_back(std::move(fields));
  }
  return CanonicalValue(std::move(rows));
}

}  // namespace manyforge::core
