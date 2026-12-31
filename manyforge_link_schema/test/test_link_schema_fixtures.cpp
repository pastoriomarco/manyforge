// Every real-producer golden fixture of the engine links (L1 frames, L3
// answers) converts to its schema and back to the identical canonical JSON
// (C7, C13; OD-470), the facts the host sends and the engine does not consume
// (F5 stop_record, F9 job) included. Fixtures whose content disagrees with
// their real producer are listed as known defects: they must fail, and the
// test fails once they are regenerated, so the list is kept honest.

#include "fixture_json.hpp"
#include "json_view.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

namespace {

namespace jv = manyforge::link::json_view;
namespace ci = manyforge::content_identity;
using jv::CanonicalValue;

const std::filesystem::path kDir = MANYFORGE_LINK_FIXTURE_DIR;

/// The request row of each L1 accepted/result fixture (the engine knows it
/// from its outstanding request; the JSON does not name it).
const std::map<std::string, std::pair<std::string, std::string>> kL1Rows{
    {"apply_operation_recovery_accepted", {"L1Result", "target_apply_operation_recovery"}},
    {"apply_operation_recovery_refused", {"L1Result", "target_apply_operation_recovery"}},
    {"cell_admission_acquire_claim", {"L1Result", "run_cell_admission_acquire"}},
    {"cell_admission_release", {"L1Result", "run_cell_admission_release"}},
    {"close_operation_accepted", {"L1Result", "target_close_operation"}},
    {"close_operation_refused", {"L1Result", "target_close_operation"}},
    {"motion_interrupted_resident", {"L1Result", "target_submit"}},
    {"motion_interrupted_retired", {"L1Result", "target_submit"}},
    {"motion_succeeded", {"L1Result", "target_submit"}},
    {"open_run_waits_for_scope", {"L1Result", "run_open_run"}},
    {"open_run_with_scope", {"L1Result", "run_open_run"}},
    {"perception_mark_part", {"L1Result", "perception_mark_part"}},
    {"perception_observe_empty", {"L1Result", "perception_observe"}},
    {"perception_observe_interrupted", {"L1Result", "perception_observe"}},
    {"perception_observe_observed", {"L1Result", "perception_observe"}},
    {"perception_select_part", {"L1Result", "perception_select_part"}},
    {"plan_pick_accepted", {"L1Accepted", "planner_plan_pick"}},
    {"plan_place_failed", {"L1Result", "planner_plan_place"}},
    {"query_target_io_fresh", {"L1Result", "io_query_target"}},
    {"query_target_io_stale", {"L1Result", "io_query_target"}},
    {"read_manual_handover_clear", {"L1Result", "run_read_manual_handover"}},
    {"read_manual_handover_held", {"L1Result", "run_read_manual_handover"}},
    {"target_reset_accepted", {"L1Accepted", "target_reset"}},
    {"target_reset_retained", {"L1Result", "target_reset"}},
    {"target_reset_succeeded", {"L1Result", "target_reset"}},
    {"target_reset_superseded", {"L1Result", "target_reset"}},
    {"target_reset_unknown", {"L1Result", "target_reset"}},
    {"set_io_output_succeeded", {"L1Result", "io_set_io_output"}},
    {"set_io_output_unknown", {"L1Result", "io_set_io_output"}},
    {"set_io_outputs_mixed", {"L1Result", "io_set_io_outputs"}},
    {"simulation_reset_interrupted", {"L1Result", "simulator_simulation_reset"}},
    {"simulation_reset_succeeded", {"L1Result", "simulator_simulation_reset"}},
    {"simulation_set_entity_pose_succeeded", {"L1Result", "simulator_simulation_set_entity_pose"}},
    {"simulation_set_state_succeeded", {"L1Result", "simulator_simulation_set_state"}},
    {"simulation_step_failed", {"L1Result", "simulator_simulation_step"}},
    {"simulation_step_succeeded", {"L1Result", "simulator_simulation_step"}},
    {"stop_program_selection_accepted", {"L1Accepted", "run_stop_program_selection"}},
    {"stop_result_contained", {"L1Result", "target_stop"}},
    {"stop_result_uncontained", {"L1Result", "target_stop"}},
};

/// Fixtures that disagree with their real producer (reported defects).
// Fixtures a real producer does not write as they stand (none today: the
// cell and L3 fixtures were regenerated from their real producers).
const std::map<std::string, std::string> kKnownDefects{};

std::string Kind(const std::string &file) { return std::filesystem::path(file).stem().string(); }

TEST(LinkSchemaFixtures, L1RealProducerFramesRoundTrip) {
  const auto manifest = manyforge::link::test::ReadFixture(kDir / "l1" / "manifest.json");
  std::size_t converted = 0, defects = 0;
  for (const auto &row : manifest.find_object_member("fixtures")->as_array()) {
    const auto file = row.find_object_member("file")->as_string();
    const auto kind = Kind(file);
    const auto canonical = ci::canonical_json(manyforge::link::test::ReadFixture(kDir / file));
    jv::Hints hints;
    if (const auto it = kL1Rows.find(kind); it != kL1Rows.end()) hints[it->second.first] = it->second.second;
    std::string back;
    std::string error;
    try {
      back = jv::MessageToJson("L1Frame", jv::MessageFromJson("L1Frame", canonical, hints).data());
    } catch (const std::exception &e) {
      error = e.what();
    }
    if (kKnownDefects.contains(kind)) {
      EXPECT_FALSE(error.empty() && back == canonical)
          << kind << " now round-trips: remove it from kKnownDefects";
      ++defects;
      continue;
    }
    EXPECT_TRUE(error.empty()) << kind << ": " << error;
    EXPECT_EQ(back, canonical) << kind;
    ++converted;
  }
  EXPECT_EQ(converted + defects, 77U);
  EXPECT_EQ(defects, 0U);
}

/// P1 fixtures are Headless's and the Manager's requests in today's JSON
/// {api_version, command, request} (OD-470 (aw) N8, (bb): the request frame of
/// the persistent P1 connection; `command` is a view-only discriminator).
TEST(LinkSchemaFixtures, P1RealProducerRequestsRoundTrip) {
  const auto manifest = manyforge::link::test::ReadFixture(kDir / "p1" / "manifest.json");
  std::size_t converted = 0;
  for (const auto &row : manifest.find_object_member("fixtures")->as_array()) {
    const auto file = row.find_object_member("file")->as_string();
    const auto canonical = ci::canonical_json(manyforge::link::test::ReadFixture(kDir / file));
    std::string back;
    std::string error;
    try {
      back = jv::MessageToJson("P1Request", jv::MessageFromJson("P1Request", canonical).data());
    } catch (const std::exception &e) {
      error = e.what();
    }
    EXPECT_TRUE(error.empty()) << Kind(file) << ": " << error;
    EXPECT_EQ(back, canonical) << Kind(file);
    ++converted;
  }
  EXPECT_EQ(converted, 24U);
}

/// History byte identity (OD-470 (be) 107; history_byte_identity.vectors.json
/// R1, R3): each real closed History payload, decoded into its typed arm
/// and written back, gives the stored canonical bytes. The separately
/// published REST fixtures render UTC nanoseconds as wall-clock text.
/// R2 (event ids) and the owed rows are S6/S9's, on the production encoder.
TEST(LinkSchemaFixtures, HistoryPayloadsAreByteIdentical) {
  const std::filesystem::path repo = std::filesystem::path(MANYFORGE_LINK_SCHEMA_DIR).parent_path().parent_path();
  const auto vectors = manyforge::link::test::ReadFixture(
      std::filesystem::path(MANYFORGE_LINK_SCHEMA_DIR).parent_path() / "test" / "history_byte_identity.vectors.json");
  const auto &u = jv::Descriptors().enums[jv::EnumIndex("ManagerHistoryPayload")];
  std::size_t seen = 0;
  for (const auto &row : vectors.find_object_member("vectors")->as_array()) {
    const auto event = manyforge::link::test::ReadFixture(repo / row.find_object_member("file")->as_string());
    const auto &payload = *event.find_object_member("payload");
    const auto arm = row.find_object_member("arm")->as_string();
    int table = -1;
    for (std::size_t i = 1; i < u.count; ++i)
      if (arm == u.values[i].name) table = u.values[i].table;
    ASSERT_GE(table, 0) << arm;
    flatbuffers::FlatBufferBuilder b;
    b.Finish(jv::FromJson(b, table, payload));
    EXPECT_EQ(ci::canonical_json(jv::ToJson(flatbuffers::GetRoot<flatbuffers::Table>(b.GetBufferPointer()), table)),
              ci::canonical_json(payload))
        << arm;
    ++seen;
  }
  EXPECT_EQ(seen, 2U);
}

/// A stored row's `ulong = null (nullable)` member written as null reads
/// strictly and writes back unchanged (it is present-as-null, not omitted):
/// a scene change that never reached the Manager has both null (HHR:646-649).
TEST(LinkSchemaFixtures, HistoryNullableCountersReadAsNull) {
  const auto facts = manyforge::link::test::FixtureJson(
      R"({"duration_ms":12,"manager_start_id":null,"principal_id":null,)"
      R"("scene_resource_id":null,"scene_revision_id":null,"sequence":null,)"
      R"("source_label":null})")
                         .Parse();
  const int table = jv::TableIndex("ManagerHistorySceneChangeFacts");
  flatbuffers::FlatBufferBuilder b;
  b.Finish(jv::FromJson(b, table, facts));
  EXPECT_EQ(ci::canonical_json(jv::ToJson(flatbuffers::GetRoot<flatbuffers::Table>(b.GetBufferPointer()), table)),
            ci::canonical_json(facts));
}

/// A journal participant's payload names its kind inside itself, as the
/// operation journal writes it (sqlite_operation_journal.cpp
/// CapabilityPayloadValue `kind`): its row converts and writes back
/// unchanged. The union was chosen by a `kind` beside the payload, which the
/// writer never writes, so every OperationEvent with a participant was
/// refused ("no string kind names the value").
TEST(LinkSchemaFixtures, JournalParticipantPayloadCarriesItsOwnKind) {
  const auto participant = manyforge::link::test::FixtureJson(
      R"({"action_span":null,"payload":{"caller_options":[{"option_id":"hold","value_s":3}],)"
      R"("command_schema_id":"gripper.position","command_schema_revision":"1",)"
      R"("command_value":{"kind":"gripper_position","max_effort":null,)"
      R"("position":{"kind":"linear","value":0.004}},"completion_timeout_s":5,)"
      R"("kind":"capability_command"},"required_capability_id":"gripper",)"
      R"("target":{"command_target_id":"g","component_id":"robotiq"}})")
                               .Parse();
  const int table = jv::TableIndex("HistJournalIntentParticipant");
  flatbuffers::FlatBufferBuilder b;
  b.Finish(jv::FromJson(b, table, participant));
  EXPECT_EQ(ci::canonical_json(jv::ToJson(flatbuffers::GetRoot<flatbuffers::Table>(b.GetBufferPointer()), table)),
            ci::canonical_json(participant));
}

/// L3 fixtures are the receiver's answers {ok, value | error}.
TEST(LinkSchemaFixtures, L3RealProducerAnswersRoundTrip) {
  const auto manifest = manyforge::link::test::ReadFixture(kDir / "l3" / "manifest.json");
  const int error_table = jv::TableIndex("LinkError");
  std::size_t seen = 0;
  for (const auto &row : manifest.find_object_member("fixtures")->as_array()) {
    const auto file = row.find_object_member("file")->as_string();
    const auto answer = manyforge::link::test::ReadFixture(kDir / file);
    const bool ok = answer.find_object_member("ok")->as_bool();
    const auto &body = *answer.find_object_member(ok ? "value" : "error");
    const std::string label = "l3/" + Kind(file);
    std::string back, error;
    try {
      flatbuffers::FlatBufferBuilder b;
      int table = error_table;
      if (ok) {
        // Any of the three node results carries an interrupted answer; the
        // query result is the one with the richest metadata.
        table = jv::TableIndex("ModelAssistantQueryModelResult");
      }
      b.Finish(jv::FromJson(b, table, body));
      back = ci::canonical_json(jv::ToJson(flatbuffers::GetRoot<flatbuffers::Table>(b.GetBufferPointer()), table));
    } catch (const std::exception &e) {
      error = e.what();
    }
    ++seen;
    if (kKnownDefects.contains(label)) {
      EXPECT_FALSE(error.empty() && back == ci::canonical_json(body))
          << label << " now round-trips: remove it from kKnownDefects";
      continue;
    }
    EXPECT_TRUE(error.empty()) << label << ": " << error;
    EXPECT_EQ(back, ci::canonical_json(body)) << label;
  }
  EXPECT_EQ(seen, 3U);
}

}  // namespace
