// The model receiver's requests (model_requests.hpp; S2.6): what the engine
// sends on L3 in place of the model port's per-run bind (the receiver is
// stateless, OD-416 D1). Memory only.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/model_requests.hpp"

#include <gtest/gtest.h>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

Object Applied() {
  const auto endpoint = Obj({{"model_endpoint_alias", Text("selection_model")},
                             {"external_resource_alias", Text("selection_component")},
                             {"model_id", Text("m1")},
                             {"request_contract", Obj({{"default_timeout_s", Num(30.0)}})}});
  const auto other = Obj({{"model_endpoint_alias", Text("other")},
                          {"external_resource_alias", Text("none")},
                          {"model_id", Text("m2")},
                          {"request_contract", Obj({})}});
  const auto ai = Obj({{"controllable_component_id", Text("selection_component")},
                       {"base_url", Text("http://models.test/v1")},
                       {"api_key_env", CanonicalValue(nullptr)},
                       {"model", Text("m1")}});
  const auto template_row = Obj({{"prompt_template_id", Text("select_v1")}, {"version", Text("1")}});
  const auto projection = Obj({{"ai_models", Arr({ai})},
                               {"audit_policy", Obj({{"store_full_prompts", Flag(false)}})},
                               {"model_endpoint_aliases", Arr({endpoint, other})},
                               {"projection_digest", Text("sha256:d")},
                               {"prompt_templates", Arr({template_row})}});
  const auto program = Obj(
      {{"blackboard",
        Obj({{"keys", Arr({Obj({{"key", Text("selection.response")}, {"type", Text("model_response")}}),
                           Obj({{"key", Text("other")}, {"type", Text("string")}})})}})},
       {"scene", Arr({Obj({{"scene_resource_id", Text("sphere")}}), Obj({{"scene_resource_id", Text("cube")}})})}});
  return {{"assistant_projection", projection},
          {"graph_revision", Text("sha256:g")},
          {"program", program},
          {"retained_bundle_id", Text("sha256:b")}};
}

const CanonicalValue &Context(const Object &members) { return Member(members, "context"); }

TEST(ModelRequests, AQueryCarriesItsEndpointAiModelTemplateAndOutputDeclaration) {
  const auto context = ModelRunContext::FromAppliedSelection(Applied());
  const Object parameters{{"model_endpoint_alias", Text("selection_model")},
                          {"prompt_template_id", Text("select_v1")},
                          {"output_key", Text("selection.response")}};
  const auto members = context.RequestMembers("assistant.query_model", parameters, {});
  const auto &request_context = Context(members).as_object();
  const auto &assistant = Member(request_context, "assistant").as_object();
  EXPECT_EQ(Member(Member(assistant, "endpoint").as_object(), "model_id"), Text("m1"));
  EXPECT_EQ(Member(Member(assistant, "ai_model").as_object(), "base_url"), Text("http://models.test/v1"));
  EXPECT_EQ(Member(Member(assistant, "template").as_object(), "version"), Text("1"));
  EXPECT_EQ(Member(assistant, "projection_digest"), Text("sha256:d"));
  EXPECT_EQ(Member(Member(request_context, "output_declaration").as_object(), "type"), Text("model_response"));
  EXPECT_EQ(Member(request_context, "scene_resource_ids"), Arr({Text("cube"), Text("sphere")}));
  EXPECT_EQ(Member(request_context, "retained_bundle_id"), Text("sha256:b"));
  EXPECT_EQ(Member(members, "parameters"), Obj(parameters));
}

TEST(ModelRequests, AnUnknownAliasOrTemplateTravelsAsNullForTheReceiversTypedRefusal) {
  const auto context = ModelRunContext::FromAppliedSelection(Applied());
  const auto members = context.RequestMembers(
      "assistant.query_model",
      {{"model_endpoint_alias", Text("absent")}, {"prompt_template_id", Text("absent")}}, {});
  const auto &assistant = Member(Context(members).as_object(), "assistant").as_object();
  EXPECT_TRUE(Member(assistant, "endpoint").is_null());
  EXPECT_TRUE(Member(assistant, "ai_model").is_null());
  EXPECT_TRUE(Member(assistant, "template").is_null());
}

TEST(ModelRequests, SelectionNodesCarryTheirReadsAndNoQueryContract) {
  const auto context = ModelRunContext::FromAppliedSelection(Applied());
  KeyValues reads;
  reads.emplace("selection_context_key", Obj({{"frame_id", Text("cell")}}));
  const auto members = context.RequestMembers("assistant.validate_scene_selection", {}, reads);
  EXPECT_EQ(Member(Member(members, "blackboard").as_object(), "selection_context_key"),
            Obj({{"frame_id", Text("cell")}}));
  const auto &assistant = Member(Context(members).as_object(), "assistant").as_object();
  EXPECT_EQ(assistant.size(), 2U);  // audit_policy, projection_digest
  EXPECT_TRUE(Member(Context(members).as_object(), "output_declaration").is_null());
}

TEST(ModelRequests, WithoutAnAssistantProjectionTheContractIsNull) {
  auto applied = Applied();
  applied.erase(applied.begin());  // assistant_projection
  const auto members = ModelRunContext::FromAppliedSelection(applied).RequestMembers(
      "assistant.query_model", {{"output_key", Text("selection.response")}}, {});
  EXPECT_TRUE(Member(Context(members).as_object(), "assistant").is_null());
}

}  // namespace
}  // namespace manyforge::program_engine::test
