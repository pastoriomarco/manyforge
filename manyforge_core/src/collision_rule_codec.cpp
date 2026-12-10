#include <manyforge_core/collision_rule_codec.hpp>

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace manyforge::core {
namespace {

using content_identity::CanonicalValue;

void append_attached_object(CanonicalValue::Object& fields,
                            const CollisionRuleAttachedObjectSelection& selected) {
  fields.emplace_back("kind", CanonicalValue("attached_object"));
  fields.emplace_back("component_id", CanonicalValue(selected.component_id.value()));
  if (selected.collision_body_role_id) {
    fields.emplace_back("collision_body_role_id", CanonicalValue(*selected.collision_body_role_id));
  }
}

[[nodiscard]] CanonicalValue selection_value(const CollisionRuleSelectionDTO& selection) {
  return std::visit(
      [](const auto& selected) {
        using Selected = std::decay_t<decltype(selected)>;
        CanonicalValue::Object fields;
        if constexpr (std::is_same_v<Selected, CollisionRuleComponentSelection>) {
          fields.emplace_back("kind", CanonicalValue("component"));
          fields.emplace_back("component_id", CanonicalValue(selected.component_id.value()));
        } else if constexpr (std::is_same_v<Selected, CollisionRuleCollisionBodySelection>) {
          fields.emplace_back("kind", CanonicalValue("collision_body"));
          fields.emplace_back("component_id", CanonicalValue(selected.body.component_id.value()));
          fields.emplace_back("collision_body_id",
                              CanonicalValue(selected.body.collision_body_id.value()));
        } else if constexpr (std::is_same_v<Selected, CollisionRuleLinkSelection>) {
          fields.emplace_back("kind", CanonicalValue("link"));
          fields.emplace_back("component_id", CanonicalValue(selected.component_id.value()));
          fields.emplace_back("link", CanonicalValue(selected.link));
        } else if constexpr (std::is_same_v<Selected, CollisionRuleAttachedObjectSelection>) {
          append_attached_object(fields, selected);
        } else if constexpr (std::is_same_v<Selected, CollisionRuleSceneObjectsSelection>) {
          fields.emplace_back("kind", CanonicalValue("scene_objects"));
        } else if constexpr (std::is_same_v<Selected, CollisionRuleSceneObjectSelection>) {
          fields.emplace_back("kind", CanonicalValue("scene_object"));
          fields.emplace_back("scene_resource_id",
                              CanonicalValue(selected.scene_resource_id.value()));
        } else if constexpr (std::is_same_v<Selected, CollisionRuleModelGroupSelection>) {
          fields.emplace_back("kind", CanonicalValue("model_group"));
          fields.emplace_back("component_id", CanonicalValue(selected.component_id.value()));
          fields.emplace_back("group", CanonicalValue(selected.group));
        } else {
          fields.emplace_back("kind", CanonicalValue("active_tcp_contact_bodies"));
        }
        return CanonicalValue(std::move(fields));
      },
      selection);
}

[[nodiscard]] CanonicalValue selection_value(const CollisionRuleSelection& selection) {
  return std::visit(
      [](const auto& selected) {
        using Selected = std::decay_t<decltype(selected)>;
        CanonicalValue::Object fields;
        if constexpr (std::is_same_v<Selected, CollisionRuleComponentSelection>) {
          fields.emplace_back("kind", CanonicalValue("component"));
          fields.emplace_back("component_id", CanonicalValue(selected.component_id.value()));
        } else if constexpr (std::is_same_v<Selected, CollisionRuleResolvedBodiesSelection>) {
          CanonicalValue::Array ids;
          ids.reserve(selected.collision_body_ids.size());
          for (const auto& id : selected.collision_body_ids) ids.emplace_back(id);
          fields.emplace_back("kind", CanonicalValue("collision_bodies"));
          fields.emplace_back("collision_body_ids", CanonicalValue(std::move(ids)));
        } else if constexpr (std::is_same_v<Selected, CollisionRuleLinkSelection>) {
          fields.emplace_back("kind", CanonicalValue("link"));
          fields.emplace_back("component_id", CanonicalValue(selected.component_id.value()));
          fields.emplace_back("link", CanonicalValue(selected.link));
        } else if constexpr (std::is_same_v<Selected, CollisionRuleAttachedObjectSelection>) {
          append_attached_object(fields, selected);
        } else if constexpr (std::is_same_v<Selected,
                                            CollisionRuleResolvedAttachedObjectSelection>) {
          CanonicalValue::Array ids;
          ids.reserve(selected.parent_body_ids.size());
          for (const auto& id : selected.parent_body_ids) ids.emplace_back(id);
          fields.emplace_back("kind", CanonicalValue("attached_object"));
          fields.emplace_back("parent_body_ids", CanonicalValue(std::move(ids)));
        } else if constexpr (std::is_same_v<Selected, CollisionRuleSceneObjectsSelection>) {
          fields.emplace_back("kind", CanonicalValue("scene_objects"));
        } else {
          fields.emplace_back("kind", CanonicalValue("scene_object"));
          fields.emplace_back("scene_resource_id",
                              CanonicalValue(selected.scene_resource_id.value()));
        }
        return CanonicalValue(std::move(fields));
      },
      selection);
}

[[nodiscard]] std::string_view evidence_name(const ContactReleaseEvidenceMode mode) noexcept {
  return mode == ContactReleaseEvidenceMode::kSignedPenetration ? "signed_penetration"
                                                               : "binary_contact";
}

void append_value(CanonicalValue::Object& fields, const CollisionRuleValue& value) {
  if (const auto* clearance = std::get_if<CollisionClearanceRule>(&value)) {
    fields.emplace_back("clearance_m", CanonicalValue(clearance->clearance_m));
  } else if (const auto* contact = std::get_if<CollisionContactRule>(&value)) {
    CanonicalValue::Object contact_fields;
    if (contact->max_penetration_m) {
      contact_fields.emplace_back("max_penetration_m", CanonicalValue(*contact->max_penetration_m));
    }
    contact_fields.emplace_back("end_from_fraction", CanonicalValue(contact->end_from_fraction));
    if (contact->max_compression_step_m) {
      contact_fields.emplace_back("max_compression_step_m",
                                  CanonicalValue(*contact->max_compression_step_m));
    }
    if (contact->spring_group) {
      const auto& group = *contact->spring_group;
      // RFC 8785 has no negative zero.
      const auto axis = [&](const std::size_t index) {
        return CanonicalValue(group.axis[index] == 0.0 ? 0.0 : group.axis[index]);
      };
      contact_fields.emplace_back(
          "spring_group",
          CanonicalValue(CanonicalValue::Object{
              {"component_id", CanonicalValue(group.component_id.value())},
              {"element_id", CanonicalValue(group.element_id)},
              {"axis", CanonicalValue(CanonicalValue::Array{axis(0U), axis(1U), axis(2U)})}}));
    }
    fields.emplace_back("contact", CanonicalValue(std::move(contact_fields)));
  } else {
    const auto& release = std::get<CollisionReleaseRule>(value);
    fields.emplace_back(
        "release",
        CanonicalValue(CanonicalValue::Object{
            {"release_evidence_mode",
             CanonicalValue(std::string(evidence_name(release.release_evidence_mode)))},
            {"enforce_max_start_penetration",
             CanonicalValue(release.enforce_max_start_penetration)},
            {"max_start_penetration_m", CanonicalValue(release.max_start_penetration_m)},
            {"release_tolerance_m", CanonicalValue(release.release_tolerance_m)},
            {"min_release_progress_m", CanonicalValue(release.min_release_progress_m)},
            {"require_separation_by_end", CanonicalValue(release.require_separation_by_end)},
            {"require_strictly_decreasing_penetration",
             CanonicalValue(release.require_strictly_decreasing_penetration)},
            {"allow_recontact", CanonicalValue(release.allow_recontact)}}));
  }
}

template <typename Rule>
[[nodiscard]] CanonicalValue rules_value(const std::vector<Rule>& rules) {
  CanonicalValue::Array rows;
  rows.reserve(rules.size());
  for (const auto& rule : rules) {
    CanonicalValue::Object fields{{"rule_id", CanonicalValue(rule.rule_id)}};
    if (!rule.a.empty() || !rule.b.empty()) {
      for (const auto& [name, side] : {std::pair{"a", &rule.a}, std::pair{"b", &rule.b}}) {
        CanonicalValue::Array selections;
        selections.reserve(side->size());
        for (const auto& selection : *side) selections.push_back(selection_value(selection));
        fields.emplace_back(name, CanonicalValue(std::move(selections)));
      }
    }
    append_value(fields, rule.value);
    rows.emplace_back(std::move(fields));
  }
  return CanonicalValue(std::move(rows));
}

}  // namespace

content_identity::CanonicalValue CollisionRulesValue(const std::vector<CollisionRuleDTO>& rules) {
  return rules_value(rules);
}

content_identity::CanonicalValue CollisionRulesValue(const std::vector<CollisionRule>& rules) {
  return rules_value(rules);
}

}  // namespace manyforge::core
