// S2.8 pass 6: remaining reference tests of
// manyforge_program_runner/tests/test_persistent_values.py restored per DX-4278
// (#4 no register configured -> persistent_key_register_unavailable; #6
// stored_pose validated against committed program_frame_facts).

#include "cycle_rig_support.hpp"

#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/json_text.hpp"
#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <map>
#include <string>
#include <variant>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

class RecordingTransport final : public CommandTransport {
 public:
  std::optional<CommandRequest> Next() override { return std::nullopt; }
  void Reply(const std::uint64_t token, std::string bytes) override {
    auto parsed = json_text::Parse(bytes, 1024U * 1024U);
    ASSERT_TRUE(std::holds_alternative<CanonicalValue>(parsed));
    replies[token] = std::get<CanonicalValue>(std::move(parsed));
  }
  std::map<std::uint64_t, CanonicalValue> replies;
};

class OpenFence final : public CommandFence {
 public:
  std::optional<TypedError> Refusal() const override { return std::nullopt; }
};

// KEEP-AS-REFERENCE test_a_runner_without_a_register_refuses_by_name:
// read_persistent_values when no persistent register is configured refuses
// with persistent_key_register_unavailable.
TEST(PersistentValuesRef6, ARunnerWithoutARegisterRefusesByName) {
  CycleRig rig;
  SurfaceState surface;
  rig.owner.SetValuesSink(&surface);  // publishes with stored_values_ == nullptr
  RecordingTransport transport;
  OpenFence fence;
  ProgramCommandIntake intake(transport, [](OperatorCommand) {}, surface, fence, SurfaceFacts{});
  const std::string body = content_identity::canonical_json(CanonicalValue(Object{
      {"api_version", Text("manyforge.program_command.v1")},
      {"command", Text("read_persistent_values")},
      {"request", CanonicalValue(Object{})},
  }));
  intake.Dispatch(CommandRequest{1U, body});
  intake.SendQueued();
  ASSERT_TRUE(transport.replies.contains(1U));
  const Object &reply = transport.replies.at(1U).as_object();
  EXPECT_EQ(Member(reply, "ok"), CanonicalValue(false));
  const Object &error = Member(reply, "error").as_object();
  EXPECT_EQ(Member(error, "code"), Text(std::string(codes::kPersistentKeyRegisterUnavailable)));
}

// KEEP-AS-REFERENCE test_persistent_pose_uses_exact_committed_frame_snapshot:
// set_persistent_value on a stored_pose key checks target_frame against the
// committed program_frame_facts snapshot: unique match succeeds, ambiguous
// refuses with reference_ambiguous, missing refuses with frame_missing,
// mismatched digest refuses with persistent_key_activation_unavailable, and
// null program_frame_facts refuses with persistent_key_program_unavailable.
TEST(PersistentValuesRef6, PersistentPoseUsesExactCommittedFrameSnapshot) {
  const std::string kRecord = "sha256:" + std::string(64U, '1');
  const std::string kRevision = "sha256:" + std::string(64U, 'd');
  const CanonicalValue program = CanonicalValue(Object{
      {"api_version", Text("manyforge.program.v5")},
      {"blackboard",
       CanonicalValue(Object{{"keys",
                              CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                                  {"access", Text("read_write")},
                                  {"key", Text("pose")},
                                  {"persistence", Text("persistent")},
                                  {"type", Text("stored_pose")}})})},
                             {"namespaces", CanonicalValue(CanonicalValue::Array{})}})},
      {"catalog", CanonicalValue(Object{{"api_version", Text("manyforge.node_catalog.v4")},
                                        {"content_version", Text("5.1.0")}})},
      {"program_revision", Text(kRevision)},
      {"tree", CanonicalValue(Object{{"children", CanonicalValue(CanonicalValue::Array{})},
                                     {"instance_id", Text("root")},
                                     {"node_id", Text("sequence")},
                                     {"parameters", CanonicalValue(Object{})}})}});

  auto make_applied = [&](CanonicalValue frame_facts) -> Object {
    return {{"program", program},
            {"program_revision", Text(kRevision)},
            {"project_path", Text("/projects/cell")},
            {"scenario_id", Text("cell")},
            {"source", CanonicalValue(Object{{"record_digest", Text(kRecord)},
                                             {"source_generation", IntegerValue(4)}})},
            {"program_frame_facts", std::move(frame_facts)}};
  };
  auto pose = [](const std::string &frame_id) -> CanonicalValue {
    return CanonicalValue(Object{
        {"frame_ref",
         CanonicalValue(Object{{"kind", Text("target_frame")},
                               {"frame", CanonicalValue(Object{{"component_id", Text("arm")},
                                                               {"frame_id", Text(frame_id)}})}})},
        {"position_m", CanonicalValue(CanonicalValue::Array{CanonicalValue(0.0), CanonicalValue(0.0),
                                                            CanonicalValue(0.0)})},
        {"orientation", CanonicalValue(Object{{"xyzw", CanonicalValue(CanonicalValue::Array{
                                                           CanonicalValue(0.0), CanonicalValue(0.0),
                                                           CanonicalValue(0.0), CanonicalValue(1.0)})}})}});
  };

  const CanonicalValue wire_facts = CanonicalValue(Object{
      {"applied_record_digest", Text(kRecord)},
      {"program_binding_id", Text("sha256:" + std::string(64U, 'b'))},
      {"program_revision", Text(kRevision)},
      {"retained_bundle_id", Text("sha256:" + std::string(64U, 'c'))},
      {"graph_revision", Text("sha256:" + std::string(64U, 'e'))},
      {"components", CanonicalValue(CanonicalValue::Array{Text("arm")})},
      {"frames", CanonicalValue(CanonicalValue::Array{
                     CanonicalValue(Object{
                         {"reference", CanonicalValue(Object{{"component_id", Text("arm")},
                                                             {"frame_id", Text("ambiguous")}})},
                         {"match_count", IntegerValue(2)}}),
                     CanonicalValue(Object{
                         {"reference", CanonicalValue(Object{{"component_id", Text("arm")},
                                                             {"frame_id", Text("base")}})},
                         {"match_count", IntegerValue(1)}})})}});

  AppliedProgramValues source;
  auto loaded = source.FromApplied(make_applied(wire_facts));
  ASSERT_TRUE(std::holds_alternative<AppliedValues>(loaded));
  const AppliedValues &values = std::get<AppliedValues>(loaded);
  const KeyDeclaration *decl = values.activation.program->Find("pose");
  ASSERT_NE(decl, nullptr);

  EXPECT_FALSE(values.check(*decl, pose("base")).has_value());

  const auto ambiguous = values.check(*decl, pose("ambiguous"));
  ASSERT_TRUE(ambiguous.has_value());
  EXPECT_EQ(ambiguous->code, codes::kPersistentKeyValueInvalid);
  EXPECT_EQ(Member(ambiguous->details, "reason"), Text("reference_ambiguous"));

  const auto missing = values.check(*decl, pose("missing"));
  ASSERT_TRUE(missing.has_value());
  EXPECT_EQ(missing->code, codes::kPersistentKeyValueInvalid);
  EXPECT_EQ(Member(missing->details, "reason"), Text("frame_missing"));

  const CanonicalValue stale_facts = CanonicalValue(Object{
      {"applied_record_digest", Text("sha256:" + std::string(64U, 'f'))},
      {"frames", CanonicalValue(CanonicalValue::Array{})}});
  auto stale = source.FromApplied(make_applied(stale_facts));
  ASSERT_TRUE(std::holds_alternative<TypedError>(stale));
  EXPECT_EQ(std::get<TypedError>(stale).code, codes::kPersistentKeyActivationUnavailable);

  auto absent = source.FromApplied(make_applied(CanonicalValue()));
  ASSERT_TRUE(std::holds_alternative<TypedError>(absent));
  EXPECT_EQ(std::get<TypedError>(absent).code, codes::kPersistentKeyProgramUnavailable);
}

}  // namespace
}  // namespace manyforge::program_engine::test
