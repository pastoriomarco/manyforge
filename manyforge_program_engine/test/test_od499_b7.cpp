// OD-499 (62) B7: the Applied Program's stored-value facts fail closed
// without the committed `program_frame_facts`. Before the fix
// AppliedProgramValues::FromApplied read the absent facts as "not read" and
// loaded the values, so a stored_pose edit went unchecked against any frame
// (0.4.2 refused it `persistent_key_program_unavailable`).

#include "cycle_rig_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <optional>
#include <string>
#include <variant>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

void KeepPart(AppliedProgram &applied, const AppliedProgram::Part part, const std::string_view table,
              const CanonicalValue &json) {
  namespace sj = link::schema_json;
  flatbuffers::FlatBufferBuilder builder;
  const int index = sj::TableIndex(table);
  builder.Finish(flatbuffers::Offset<flatbuffers::Table>(
      sj::FromCanonicalValue(builder, index, cycle_rig::Complete(index, json)).o));
  const std::string_view bytes(reinterpret_cast<const char *>(builder.GetBufferPointer()), builder.GetSize());
  applied.Keep(part, bytes, flatbuffers::GetRoot<flatbuffers::Table>(builder.GetBufferPointer()));
}

const std::string kRecord = "sha256:" + std::string(64U, '1');
const std::string kRevision = "sha256:" + std::string(64U, 'd');
const std::string kBinding = "sha256:" + std::string(64U, 'b');
const std::string kBundle = "sha256:" + std::string(64U, 'c');
const std::string kGraph = "sha256:" + std::string(64U, 'e');

[[nodiscard]] AppliedProgram Applied(const bool with_frame_facts) {
  const CanonicalValue program = CanonicalValue(Object{
      {"api_version", Text("manyforge.program.v5")},
      {"blackboard",
       CanonicalValue(Object{{"keys", CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                                          {"access", Text("read_write")},
                                          {"key", Text("pose")},
                                          {"persistence", Text("persistent")},
                                          {"type", Text("stored_pose")}})})},
                             {"namespaces", CanonicalValue(CanonicalValue::Array{})}})},
      {"catalog", CanonicalValue(Object{{"api_version", Text("manyforge.node_catalog.v4")},
                                        {"content_version", Text("5.2.0")}})},
      {"program_revision", Text(kRevision)},
      {"tree", CanonicalValue(Object{{"children", CanonicalValue(CanonicalValue::Array{})},
                                     {"instance_id", Text("root")},
                                     {"node_id", Text("sequence")},
                                     {"parameters", CanonicalValue(Object{})}})}});
  AppliedProgram applied;
  KeepPart(applied, AppliedProgram::Part::kSelection, "AppliedSelection",
           CanonicalValue(Object{{"program_revision", Text(kRevision)},
                                 {"program_binding_id", Text(kBinding)},
                                 {"retained_bundle_id", Text(kBundle)},
                                 {"graph_revision", Text(kGraph)},
                                 {"project_path", Text("/projects/cell")},
                                 {"scenario_id", Text("cell")},
                                 {"source", CanonicalValue(Object{{"record_digest", Text(kRecord)},
                                                                  {"source_generation", IntegerValue(4)}})}}));
  KeepPart(applied, AppliedProgram::Part::kProgram, "AppliedProgramArtifact",
           CanonicalValue(Object{{"program", program}, {"program_revision", Text(kRevision)}}));
  if (with_frame_facts)
    KeepPart(applied, AppliedProgram::Part::kFrameFacts, "ProgramFrameFacts",
             CanonicalValue(Object{{"applied_record_digest", Text(kRecord)},
                                   {"program_binding_id", Text(kBinding)},
                                   {"program_revision", Text(kRevision)},
                                   {"retained_bundle_id", Text(kBundle)},
                                   {"graph_revision", Text(kGraph)},
                                   {"components", CanonicalValue(CanonicalValue::Array{Text("arm")})},
                                   {"frames", CanonicalValue(CanonicalValue::Array{})}}));
  return applied;
}

TEST(Od499B7, TheCommittedFrameFactsLoadTheStoredValues) {
  AppliedProgramValues source;
  const AppliedProgram applied = Applied(true);
  EXPECT_TRUE(std::holds_alternative<AppliedValues>(source.FromApplied(applied)));
}

TEST(Od499B7, WithoutTheCommittedFrameFactsTheStoredValuesFailClosed) {
  AppliedProgramValues source;
  const AppliedProgram applied = Applied(false);
  auto read = source.FromApplied(applied);
  ASSERT_TRUE(std::holds_alternative<TypedError>(read));
  const TypedError &error = std::get<TypedError>(read);
  EXPECT_EQ(error.code(), codes::kPersistentKeyProgramUnavailable);
  EXPECT_EQ(error.reason(), std::optional<ErrorReason>(ErrorReason::frame_facts_missing));
  const auto *details = error.error().details_as_persistent_key();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->scenario_id(), nullptr);
  EXPECT_EQ(details->scenario_id()->string_view(), "cell");
}

}  // namespace
}  // namespace manyforge::program_engine::test
