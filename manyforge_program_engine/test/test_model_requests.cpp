// The model receiver's requests (model_requests.hpp; S2.6): what the engine
// sends on L3 in place of the model port's per-run bind (the receiver is
// stateless, OD-416 D1). Memory only.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/applied_reads.hpp"
#include "manyforge_program_engine/model_requests.hpp"

#include <gtest/gtest.h>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Projection() {
  const auto contract = [](const double timeout_s) {
    return Obj({{"default_timeout_s", Num(timeout_s)},
                {"max_output_tokens", Int(512)},
                {"supported_image_transports", Arr({})},
                {"supports_image_input", Flag(false)},
                {"supports_json_object", Flag(true)},
                {"supports_response_tools", Flag(false)},
                {"tool_call_family", Text("openai_chat_tools")}});
  };
  const auto endpoint = Obj({{"model_endpoint_alias", Text("selection_model")},
                             {"external_resource_alias", Text("selection_component")},
                             {"model_id", Text("m1")},
                             {"request_contract", contract(30.0)}});
  const auto other = Obj({{"model_endpoint_alias", Text("other")},
                          {"external_resource_alias", Text("none")},
                          {"model_id", Text("m2")},
                          {"request_contract", contract(10.0)}});
  const auto ai = Obj({{"controllable_component_id", Text("selection_component")},
                       {"base_url", Text("http://models.test/v1")},
                       {"api_key_env", CanonicalValue(nullptr)},
                       {"model", Text("m1")}});
  const auto template_row = Obj({{"prompt_template_id", Text("select_v1")},
                                 {"version", Text("1")},
                                 {"content_digest", Text("sha256:t")},
                                 {"response_contract", Obj({{"response_mode", Text("json_object")}})},
                                 {"template_text", Text("Select one.")},
                                 {"variables", Obj({})}});
  return Obj({{"ai_models", Arr({ai})},
              {"audit_policy", Obj({{"redact_argument_values", Flag(false)},
                                    {"store_full_prompts", Flag(false)},
                                    {"store_full_responses", Flag(false)}})},
              {"model_endpoint_aliases", Arr({endpoint, other})},
              {"projection_digest", Text("sha256:d")},
              {"prompt_templates", Arr({template_row})}});
}

[[nodiscard]] CanonicalValue SceneRow(const char *id) {
  return Obj({{"scene_resource_id", Text(id)},
              {"shape", Obj({{"type", Text("sphere")}, {"sphere_radius_m", Num(0.05)}})},
              {"pose", Obj({{"frame_ref", Obj({{"kind", Text("cell_frame")}})},
                            {"position_m", Arr({Num(0.0), Num(0.0), Num(0.0)})},
                            {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}})}});
}

[[nodiscard]] CanonicalValue KeyRow(const char *key, const char *type) {
  return Obj({{"key", Text(key)}, {"type", Text(type)}, {"access", Text("read_write")},
              {"persistence", Text("run")}});
}

/// The Applied Program as the engine reads it on L2 (applied_reads.hpp):
/// the selection (with its assistant projection, or null) and the Program
/// (its blackboard declarations and its scene).
class Applied {
 public:
  explicit Applied(const bool with_projection = true) {
    const std::string revision = "sha256:" + std::string(64U, 'd');
    const std::string binding = "sha256:" + std::string(64U, 'e');
    const CanonicalValue selection = Obj(
        {{"assistant_mode", Text("optional")},
         {"assistant_projection", with_projection ? Projection() : CanonicalValue()},
         {"baseline_program_binding_id", Text(binding)},
         {"deployment_revision", Text("deployment")},
         {"graph_revision", Text("sha256:g")},
         {"node_environment_digest", Text("sha256:environment")},
         {"owner_identities",
          Arr({Obj({{"application_start_id", Text("start")}, {"role", Text("manager")}}),
               Obj({{"application_start_id", Text("start")}, {"role", Text("headless_projection")}})})},
         {"preparation_digest", Text("sha256:preparation")},
         {"program", Text(revision)},
         {"program_binding", Text(binding)},
         {"program_frame_facts",
          Obj({{"identities", Obj({{"graph_revision", Text("sha256:g")}, {"program_binding_id", Text(binding)},
                                   {"program_revision", Text(revision)}, {"record_digest", Text("sha256:record")},
                                   {"retained_bundle_id", Text("sha256:b")}})}})},
         {"program_binding_id", Text(binding)},
         {"program_revision", Text(revision)},
         {"project_path", Text("/projects/cell")},
         {"retained_bundle_id", Text("sha256:b")},
         {"scenario_id", Text("cell")},
         {"schema_version", Text("manyforge.applied_selection.v1")},
         {"simulation_scene", CanonicalValue()},
         {"source", Obj({{"record_digest", Text("sha256:record")}, {"semantic_content_digest", Text("sha256:semantic")},
                         {"source_generation", Int(4)}, {"source_owner_id", Text("manager")}})},
         {"source_document_digest", Text("sha256:document")}});
    const CanonicalValue program = Obj(
        {{"api_version", Text("manyforge.program.v5")},
         {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
         {"program_profile", Text("manyforge-cell-v1")},
         {"program_revision", Text(revision)},
         {"blackboard", Obj({{"namespaces", Arr({})},
                             {"keys", Arr({KeyRow("selection.response", "model_response"), KeyRow("other", "string")})}})},
         {"scene", Arr({SceneRow("sphere"), SceneRow("cube")})},
         {"tree", Obj({{"children", Arr({})}, {"instance_id", Text("root")}, {"node_id", Text("sequence")},
                       {"parameters", Obj({})}})}});
    Keep(AppliedProgram::Part::kSelection, selection_, "AppliedSelection", selection);
    Keep(AppliedProgram::Part::kProgram, program_, "AppliedProgramArtifact",
         Obj({{"program", program}, {"program_revision", Text(revision)}}));
  }
  operator const AppliedProgram &() const { return applied_; }  // NOLINT(google-explicit-constructor)

 private:
  void Keep(const AppliedProgram::Part part, std::optional<OwnedTable> &kept, const std::string_view table,
            const CanonicalValue &json) {
    kept.emplace(table, json);
    applied_.Keep(part, kept->bytes(), kept->as<flatbuffers::Table>());
  }
  std::optional<OwnedTable> selection_;
  std::optional<OwnedTable> program_;
  AppliedProgram applied_;
};

/// The members of the L3 request one attempt of `node_id` (its authored
/// `parameters`) sends with this run's model context, as the link carries
/// them. `keys`: the run's Program values (the keys the node reads).
[[nodiscard]] Object RequestMembers(const ModelRunContext &model, const std::string &node_id, Object parameters,
                                    std::vector<KeyDeclaration> keys = {}) {
  Rig rig(std::move(keys));
  rig.services.model = &model;
  auto action = rig.Make(node_id, std::move(parameters));
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  EXPECT_TRUE(entered.running()) << (entered.failure().has_value() ? std::string(entered.failure()->code()) + ": " +
                                                            std::string(entered.failure()->message())
                                                      : std::string());
  if (context.sent.size() != 1U) {
    ADD_FAILURE() << node_id << " sent " << context.sent.size() << " requests";
    return {};
  }
  EXPECT_EQ(context.Last().link, LinkId::kModelReceiver);
  EXPECT_EQ(context.Last().command, node_id);
  return context.Last().members;
}

const CanonicalValue &Context(const Object &members) { return Member(members, "context"); }

TEST(ModelRequests, AQueryCarriesItsEndpointAiModelTemplateAndOutputDeclaration) {
  const auto context = ModelRunContext::FromAppliedSelection(Applied());
  const Object parameters{{"model_endpoint_alias", Text("selection_model")},
                          {"prompt_template_id", Text("select_v1")},
                          {"output_key", Text("selection.response")}};
  const auto members = RequestMembers(context, "assistant.query_model", parameters);
  const auto &request_context = Context(members).as_object();
  const auto &assistant = Member(request_context, "assistant").as_object();
  EXPECT_EQ(Member(Member(assistant, "endpoint").as_object(), "model_id"), Text("m1"));
  EXPECT_EQ(Member(Member(assistant, "ai_model").as_object(), "base_url"), Text("http://models.test/v1"));
  EXPECT_EQ(Member(Member(assistant, "template").as_object(), "version"), Text("1"));
  EXPECT_EQ(Member(assistant, "projection_digest"), Text("sha256:d"));
  EXPECT_EQ(Member(Member(request_context, "output_declaration").as_object(), "type"), Text("model_response"));
  EXPECT_EQ(Member(request_context, "scene_resource_ids"), Arr({Text("cube"), Text("sphere")}));
  EXPECT_EQ(Member(request_context, "retained_bundle_id"), Text("sha256:b"));
  // OD-493: the parameters travel as the resolved typed parameters, the
  // build's catalog defaults included (link::params::ToCanonicalValue).
  EXPECT_EQ(Member(members, "parameters"),
            params::ToCanonicalValue(TypedParameters("assistant.query_model", parameters)));
}

TEST(ModelRequests, AnUnknownAliasOrTemplateTravelsAsNullForTheReceiversTypedRefusal) {
  const auto context = ModelRunContext::FromAppliedSelection(Applied());
  const auto members = RequestMembers(
      context, "assistant.query_model",
      {{"model_endpoint_alias", Text("absent")}, {"prompt_template_id", Text("absent")}});
  const auto &assistant = Member(Context(members).as_object(), "assistant").as_object();
  EXPECT_TRUE(Member(assistant, "endpoint").is_null());
  EXPECT_TRUE(Member(assistant, "ai_model").is_null());
  EXPECT_TRUE(Member(assistant, "template").is_null());
}

TEST(ModelRequests, SelectionNodesCarryTheirReadsAndNoQueryContract) {
  const auto context = ModelRunContext::FromAppliedSelection(Applied());
  const auto members = RequestMembers(
      context, "assistant.validate_scene_selection",
      {{"selection_context_key", Text("ctx")}, {"selection_response_key", Text("response")}},
      {Key("ctx", "scene_selection_context", KeyAccess::kRead, Obj({{"frame_id", Text("cell")}})),
       Key("response", "model_response", KeyAccess::kRead, Obj({{"output", Obj({})}}))});
  EXPECT_EQ(Member(Member(members, "blackboard").as_object(), "selection_context_key"),
            Obj({{"frame_id", Text("cell")}}));
  const auto &assistant = Member(Context(members).as_object(), "assistant").as_object();
  EXPECT_EQ(assistant.size(), 2U);  // audit_policy, projection_digest
  EXPECT_TRUE(Member(Context(members).as_object(), "output_declaration").is_null());
}

TEST(ModelRequests, WithoutAnAssistantProjectionTheContractIsNull) {
  const auto members = RequestMembers(ModelRunContext::FromAppliedSelection(Applied(false)),
                                      "assistant.query_model", {{"output_key", Text("selection.response")}});
  EXPECT_TRUE(Member(Context(members).as_object(), "assistant").is_null());
}

}  // namespace
}  // namespace manyforge::program_engine::test
