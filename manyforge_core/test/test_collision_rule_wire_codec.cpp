// The JSON shape of collision rules: every selection and value as written.

#include <manyforge_core/collision_rule_codec.hpp>

#include <gtest/gtest.h>

#include <manyforge_content_identity/canonical_value.hpp>

#include <string>
#include <vector>

namespace manyforge::core {
namespace {

using content_identity::canonical_json;

std::vector<CollisionRuleDTO> rules() {
  CollisionReleaseRule release;
  release.max_start_penetration_m = 0.002;
  release.allow_recontact = true;
  CollisionContactRule spring{0.02, 0.0, 0.001};
  spring.spring_group =
      CollisionSpringGroup{ControllableComponentId("tube_holder"), "holder_rod", {0.0, 0.0, 1.0}};
  return {
      {"everything", {}, {}, CollisionClearanceRule{0.002}},
      {"tip_on_part",
       {CollisionRuleActiveTcpContactBodiesSelection{}},
       {CollisionRuleSceneObjectSelection{SceneResourceId("part")}},
       CollisionContactRule{0.002, 0.8, std::nullopt}},
      {"lift",
       {CollisionRuleAttachedObjectSelection{ControllableComponentId("gripper")}},
       {CollisionRuleSceneObjectsSelection{}},
       release},
      {"arm_far",
       {CollisionRuleComponentSelection{ControllableComponentId("robot")},
        CollisionRuleLinkSelection{ControllableComponentId("robot"), "link5"},
        CollisionRuleModelGroupSelection{ControllableComponentId("robot"), "manipulator"}},
       {CollisionRuleCollisionBodySelection{ProgramCollisionBodyReferenceDTO{
           ControllableComponentId("gripper"), CollisionBodyRoleId("gripper_collision")}}},
       CollisionClearanceRule{0.01}},
      {"tube_into_endplate",
       {CollisionRuleCollisionBodySelection{ProgramCollisionBodyReferenceDTO{
            ControllableComponentId("tube_holder"), CollisionBodyRoleId("holder_rod")}},
        CollisionRuleAttachedObjectSelection{ControllableComponentId("tube_holder"),
                                             "holder_rod"}},
       {CollisionRuleSceneObjectSelection{SceneResourceId("endplate")}},
       spring},
  };
}

TEST(CollisionRuleCodec, WritesEveryRow) {
  const auto encoded = CollisionRulesValue(rules());
  EXPECT_EQ(canonical_json(encoded),
            R"([{"clearance_m":0.002,"rule_id":"everything"},)"
            R"({"a":[{"kind":"active_tcp_contact_bodies"}],"b":[{"kind":"scene_object",)"
            R"("scene_resource_id":"part"}],"contact":{"end_from_fraction":0.8,)"
            R"("max_penetration_m":0.002},"rule_id":"tip_on_part"},{"a":[{"component_id":"gripper",)"
            R"("kind":"attached_object"}],"b":[{"kind":"scene_objects"}],)"
            R"("release":{"allow_recontact":true,"enforce_max_start_penetration":true,)"
            R"("max_start_penetration_m":0.002,"min_release_progress_m":0,)"
            R"("release_evidence_mode":"signed_penetration","release_tolerance_m":0.00001,)"
            R"("require_separation_by_end":true,"require_strictly_decreasing_penetration":true},)"
            R"("rule_id":"lift"},{"a":[{"component_id":"robot","kind":"component"},)"
            R"({"component_id":"robot","kind":"link","link":"link5"},{"component_id":"robot",)"
            R"("group":"manipulator","kind":"model_group"}],)"
            R"("b":[{"collision_body_id":"gripper_collision","component_id":"gripper",)"
            R"("kind":"collision_body"}],"clearance_m":0.01,"rule_id":"arm_far"},)"
            R"({"a":[{"collision_body_id":"holder_rod","component_id":"tube_holder",)"
            R"("kind":"collision_body"},{"collision_body_role_id":"holder_rod",)"
            R"("component_id":"tube_holder","kind":"attached_object"}],"b":[{"kind":"scene_object",)"
            R"("scene_resource_id":"endplate"}],"contact":{"end_from_fraction":0,)"
            R"("max_compression_step_m":0.001,"max_penetration_m":0.02,"spring_group":{"axis":[0,0,)"
            R"(1],"component_id":"tube_holder","element_id":"holder_rod"}},)"
            R"("rule_id":"tube_into_endplate"}])");
  // The row without selections has no `a` and no `b`.
  EXPECT_EQ(encoded.as_array().front().find_object_member("a"), nullptr);
  EXPECT_EQ(encoded.as_array().front().find_object_member("b"), nullptr);
}

TEST(CollisionRuleCodec, WritesTheSpringSliderRowAsSent) {
  // OD-371: the expanded `spring_slider` row of a motion payload.
  EXPECT_EQ(canonical_json(CollisionRulesValue(std::vector<CollisionRuleDTO>{rules().back()})),
            R"([{"a":[{"collision_body_id":"holder_rod","component_id":"tube_holder",)"
            R"("kind":"collision_body"},{"collision_body_role_id":"holder_rod",)"
            R"("component_id":"tube_holder","kind":"attached_object"}],)"
            R"("b":[{"kind":"scene_object","scene_resource_id":"endplate"}],)"
            R"("contact":{"end_from_fraction":0,"max_compression_step_m":0.001,)"
            R"("max_penetration_m":0.02,"spring_group":{"axis":[0,0,1],)"
            R"("component_id":"tube_holder","element_id":"holder_rod"}},)"
            R"("rule_id":"tube_into_endplate"}])");
}

TEST(CollisionRuleCodec, AdmittedRulesWriteResolvedBodies) {
  const std::vector<CollisionRule> admitted{
      {"tip", {CollisionRuleResolvedBodiesSelection{{"component/a", "component/b"}}},
       {CollisionRuleSceneObjectSelection{SceneResourceId("part")}}, CollisionContactRule{}}};
  EXPECT_EQ(canonical_json(CollisionRulesValue(admitted)),
            R"([{"a":[{"collision_body_ids":["component/a","component/b"],)"
            R"("kind":"collision_bodies"}],"b":[{"kind":"scene_object",)"
            R"("scene_resource_id":"part"}],"contact":{"end_from_fraction":0.8},"rule_id":"tip"}])");
}

}  // namespace
}  // namespace manyforge::core
