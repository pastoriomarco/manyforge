// The generated request catalogs (OD-470): the host's served rows
// (execution_host_engine_elements.cpp kCatalog), the link bounds against the
// transport (engine_link.hpp), the Manager's allowlists (manager_daemon.cpp
// kRunStartReads and the scene commands) and the request/reply pairing.

#include "manyforge_link_schema/error_details_generated.h"
#include "manyforge_link_schema/link_catalog.generated.hpp"

#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace {

namespace cat = manyforge::link::catalog;

TEST(LinkSchemaCatalog, L1RowsAreTheHostsServedRows) {
  std::set<std::pair<std::string, std::string>> rows;
  for (const auto &row : cat::kL1Rows)
    rows.emplace(std::string(cat::L1ElementName(row.element)), std::string(row.command));
  // The target catalog includes the two preparation and two arm requests.
  // OD-651: no follow or unfollow row (the arm carries each confirm item's
  // source and condition; the host reads them when it sends B).
  EXPECT_EQ(rows.size(), 60U);
  EXPECT_EQ(rows.count({"target", "close_operation"}), 1U);
  EXPECT_EQ(rows.count({"target", "prepare"}), 1U);
  EXPECT_EQ(rows.count({"target", "discard_preparation"}), 1U);
  EXPECT_EQ(rows.count({"target", "arm"}), 1U);
  EXPECT_EQ(rows.count({"target", "disarm"}), 1U);
  EXPECT_EQ(rows.count({"data_exchange", "exchange"}), 1U);
  EXPECT_EQ(rows.count({"data_exchange", "cancel"}), 1U);
  EXPECT_EQ(rows.count({"perception", "observe"}), 1U);
  EXPECT_EQ(rows.count({"perception", "select_part"}), 1U);
  EXPECT_EQ(rows.count({"perception", "mark_part"}), 1U);
  EXPECT_EQ(rows.count({"perception", "cancel"}), 1U);
  for (const char *element : {"io", "rules", "values"}) {
    EXPECT_EQ(rows.count({element, "follow"}), 0U) << element;
    EXPECT_EQ(rows.count({element, "unfollow"}), 0U) << element;
  }
  // Only the target recovery request has two member forms.
  EXPECT_EQ(cat::kL1Rows.size(), 61U);
  for (const auto &row : cat::kL1Rows) {
    EXPECT_EQ(cat::FindL1Row(row.element, row.command)->e4, row.e4);
    EXPECT_EQ(cat::FindL1Row(row.element, row.command)->lane, row.lane);
    EXPECT_EQ(cat::L1RowOf(row.body), &row);
  }
}

TEST(LinkSchemaCatalog, PerceptionRequestsCountAgainstAnyNodeAndOnlyObserveOpensWork) {
  for (const std::string_view command : {"observe", "select_part", "mark_part", "cancel"}) {
    const auto *row = cat::FindL1Row(cat::L1Element::kPerception, command);
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(row->capacity_class, cat::CapacityClass::kAnyNode);
    EXPECT_EQ(row->e4, command == "observe" ? cat::E4::kOpens : cat::E4::kCompletes);
    EXPECT_EQ(row->lane, command == "observe" ? cat::Lane::kPlanning : cat::Lane::kStableKernel);
  }
}

// The comparisons with the hand-written engine scope rule and the host's
// RouteOf are gone with them: S4 switched both to these generated tables
// (execution_host_engine_routing.hpp:37, engine event_loop), so a row-by-row
// comparison would compare the table with itself. The 0.4.1 values stay
// pinned by the characterization tests of the routing and scope behaviour.

TEST(LinkSchemaCatalog, PrepareUsesTheAddressedPreparationPoolAndDiscardRunsAtOnce) {
  const auto *prepare = cat::FindL1Row(cat::L1Element::kTarget, "prepare");
  ASSERT_NE(prepare, nullptr);
  EXPECT_EQ(prepare->e4, cat::E4::kCompletes);
  EXPECT_EQ(prepare->capacity_class, cat::CapacityClass::kAddressed);
  EXPECT_EQ(prepare->lane, cat::Lane::kPlanning);
  EXPECT_EQ(prepare->pool_class, cat::PoolClass::kPreparation);
  EXPECT_EQ(prepare->attribution, cat::Attribution::kInternal);

  const auto *discard = cat::FindL1Row(cat::L1Element::kTarget, "discard_preparation");
  ASSERT_NE(discard, nullptr);
  EXPECT_EQ(discard->e4, cat::E4::kCompletes);
  EXPECT_EQ(discard->capacity_class, cat::CapacityClass::kAddressed);
  EXPECT_EQ(discard->lane, cat::Lane::kStableKernel);
  EXPECT_EQ(discard->disposition, cat::Disposition::kAtOnce);

  const auto fact = manyforge::link::L1Fact::preparation_discarded;
  EXPECT_EQ(cat::FactRequestRuleOf(fact), cat::FactRequestRule::kAfterSent);
  EXPECT_EQ(cat::FactFormOf(fact), cat::FactForm::kQueued);
  EXPECT_EQ(cat::FactEdgeCapacity(fact, 0U), 1U);
}

// R1: every L1 fact whose `fact_request_rule` is not none names its request
// through the one generated mapping (catalog::FactRequestIdOf) that the
// engine (LinkFrame::request_id, read by EventLoop::Admit and Route) and the
// contract stand-in read; a fact whose rule is none names none. The facts are
// the schema's (its L1Fact union), each built with only its subject's
// `request_id` set (F15 and F16 were once missing from a hand-kept list).
TEST(LinkSchemaCatalog, EveryFactWithARequestRuleNamesItsRequestAndNoOtherDoes) {
  namespace sj = manyforge::link::schema_json;
  namespace link = manyforge::link;
  const sj::EnumDesc &facts = sj::EnumAt(sj::EnumIndex("L1Fact"));
  std::size_t named = 0U;
  for (std::size_t i = 1U; i < facts.count; ++i) {
    const auto kind = static_cast<link::L1Fact>(facts.values[i].value);
    const sj::TableDesc &fact = sj::TableAt(facts.values[i].table);
    const sj::FieldDesc *subject = nullptr;
    for (std::size_t f = 0U; f < fact.count; ++f)
      if (std::string_view(fact.fields[f].json) == "subject" && fact.fields[f].kind == sj::FieldKind::kTable)
        subject = &fact.fields[f];
    flatbuffers::FlatBufferBuilder builder;
    flatbuffers::Offset<void> subject_offset;
    if (subject != nullptr) {
      const sj::TableDesc &table = sj::TableAt(subject->ref);
      const auto start = builder.StartTable();
      for (std::size_t f = 0U; f < table.count; ++f)
        if (std::string_view(table.fields[f].json) == "request_id")
          builder.AddElement<std::uint64_t>(table.fields[f].voffset, 42U, 0U);
      subject_offset = flatbuffers::Offset<void>(builder.EndTable(start));
    }
    const auto start = builder.StartTable();
    if (subject != nullptr)
      builder.AddOffset(subject->voffset, subject_offset);
    const flatbuffers::Offset<void> value(builder.EndTable(start));
    const auto edges = builder.CreateVectorOfStructs<link::FactEdge>(nullptr, 0U);
    builder.Finish(link::CreateL1FactFrame(builder, kind, value, edges, 0U));
    const auto *frame = flatbuffers::GetRoot<link::L1FactFrame>(builder.GetBufferPointer());
    const bool names = cat::FactRequestRuleOf(kind) != cat::FactRequestRule::kNone;
    const std::optional<std::uint64_t> expected = names ? std::optional<std::uint64_t>(42U) : std::nullopt;
    EXPECT_EQ(cat::FactRequestIdOf(*frame), expected) << facts.values[i].json;
    named += names ? 1U : 0U;
  }
  // Both kinds are there.
  EXPECT_GT(named, 0U);
  EXPECT_LT(named, facts.count - 1U);
}

TEST(LinkSchemaCatalog, ArmAndDisarmUseAddressedRoutesAndBoundedFacts) {
  const auto *arm = cat::FindL1Row(cat::L1Element::kTarget, "arm");
  const auto *disarm = cat::FindL1Row(cat::L1Element::kTarget, "disarm");
  ASSERT_NE(arm, nullptr);
  ASSERT_NE(disarm, nullptr);
  EXPECT_EQ(arm->e4, cat::E4::kOpens);
  EXPECT_EQ(arm->attribution, cat::Attribution::kInternal);
  EXPECT_EQ(disarm->e4, cat::E4::kCompletes);
  for (const auto *row : {arm, disarm}) {
    EXPECT_EQ(row->capacity_class, cat::CapacityClass::kAddressed);
    EXPECT_EQ(row->lane, cat::Lane::kStableKernel);
    EXPECT_EQ(row->disposition, cat::Disposition::kAtOnce);
  }
  using manyforge::link::L1Fact;
  for (const auto fact : {L1Fact::blend_status, L1Fact::blend_not_possible}) {
    EXPECT_EQ(cat::FactRequestRuleOf(fact), cat::FactRequestRule::kAfterSent);
    EXPECT_EQ(cat::FactFormOf(fact), cat::FactForm::kQueued);
  }
  EXPECT_EQ(cat::FactEdgeCapacity(L1Fact::blend_status, 0U), 2U);
  EXPECT_EQ(cat::FactEdgeCapacity(L1Fact::blend_not_possible, 0U), 1U);
}

// OD-651: confirm at blend is read at B's send. No follow rows, no F2, no
// follow ids: each arm confirm item carries its source and condition inline,
// and the commit result's evidence names its node only.
TEST(LinkSchemaCatalog, ConfirmItemsCarryTheirSourceAndNoFollowRowOrFactIsLeft) {
  namespace sj = manyforge::link::schema_json;
  const sj::EnumDesc &facts = sj::EnumAt(sj::EnumIndex("L1Fact"));
  for (std::size_t i = 0U; i < facts.count; ++i)
    EXPECT_NE(std::string_view(facts.values[i].json), "followed_changed");
  for (const char *removed : {"FollowIoMembers", "FollowKeyMembers", "UnfollowMembers", "FollowAccepted",
                              "FollowResult", "UnfollowResult", "FollowedChangedFact", "FollowedChangedValue"})
    EXPECT_ANY_THROW(static_cast<void>(sj::TableIndex(removed))) << removed;
  const auto fields = [&](const char *table) {
    std::set<std::string> names;
    const sj::TableDesc &desc = sj::TableAt(sj::TableIndex(table));
    for (std::size_t f = 0U; f < desc.count; ++f)
      names.emplace(desc.fields[f].json);
    return names;
  };
  const auto confirm = fields("ArmConfirm");
  EXPECT_EQ(confirm.count("follow_request_id"), 0U);
  EXPECT_EQ(confirm.count("node"), 1U);
  EXPECT_EQ(confirm.count("expected"), 1U);
  EXPECT_EQ(fields("ConfirmIoSource"), (std::set<std::string>{"signal", "condition"}));
  EXPECT_EQ(fields("ConfirmKeySource"), (std::set<std::string>{"key", "condition"}));
  EXPECT_EQ(fields("ConfirmationEvidence").count("follow_request_id"), 0U);
  // OD-651: a reading is a scalar compared exactly: no tolerance fields.
  EXPECT_EQ(fields("ArmConfirmReading"), (std::set<std::string>{"value"}));
}

// A joint at rest can read -0.0. Its error must still have a JSON form: the
// Program engine writes a failed node's error through it.
TEST(LinkSchemaCatalog, NegativeZeroIsWrittenAsZero) {
  namespace link = manyforge::link;
  link::ErrorDetailsPlanningFailureT details;
  details.join_measured = -0.0;
  details.rejected_positions_rad = {-0.0, -0.5};
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(link::ErrorDetailsPlanningFailure::Pack(builder, &details));
  const auto *table = flatbuffers::GetRoot<flatbuffers::Table>(builder.GetBufferPointer());
  const auto json = link::schema_json::CanonicalJsonOf(table, "ErrorDetailsPlanningFailure");
  EXPECT_NE(json.find(R"("join_measured":0)"), std::string::npos) << json;
  EXPECT_NE(json.find(R"("rejected_positions_rad":[0,-0.5])"), std::string::npos) << json;
}

TEST(LinkSchemaCatalog, RootBoundsAreTheTransportBounds) {
  namespace el = manyforge::engine_link;
  EXPECT_EQ(cat::kL1FrameRequestBytes, el::kExecutionHostLink.maximum_request_bytes);
  EXPECT_EQ(cat::kL1FrameAnswerBytes, el::kExecutionHostLink.maximum_receiver_frame_bytes);
  EXPECT_EQ(cat::kL2FrameRequestBytes, el::kManagerLink.maximum_request_bytes);
  EXPECT_EQ(cat::kL2FrameAnswerBytes, el::kManagerLink.maximum_receiver_frame_bytes);
  EXPECT_EQ(cat::kL3FrameRequestBytes, el::kModelReceiverLink.maximum_request_bytes);
  EXPECT_EQ(cat::kL3FrameAnswerBytes, el::kModelReceiverLink.maximum_receiver_frame_bytes);
  EXPECT_EQ(cat::kL1FrameAnswerOffsets, cat::kL1FrameAnswerBytes / 4U);
}

TEST(LinkSchemaCatalog, ManagerAllowlists) {
  // manager_daemon.cpp:634 kRunStartReads, as changed by OD-470 (x) (the new
  // program_frame_facts read) and (y) (retained_model_map removed).
  const std::set<std::string_view> reads{"applied_binding", "applied_program", "applied_selection",
                                         "applied_status", "cell_latch", "committed_activation",
                                         "component_frame_lookup", "manager_graph", "manager_status",
                                         "node_environment", "program_frame_facts", "run_readiness"};
  EXPECT_EQ(std::set<std::string_view>(cat::kRunStartReads.begin(), cat::kRunStartReads.end()), reads);
  // manager_daemon.cpp:8608-8613: the scene element's commands, without the
  // no-op close_run (OD-470 (z) W16).
  std::set<std::string_view> scene;
  for (const auto &row : cat::kL2Rows)
    if (row.element == "scene") scene.insert(row.command);
  EXPECT_EQ(scene, (std::set<std::string_view>{"scene_commit", "scene_owner_read", "scene_pose_query",
                                               "scene_runtime_owner_read",
                                               "scene_runtime_latch_between_nodes"}));
  EXPECT_EQ(cat::kL2Rows.size(), 17U);
}

TEST(LinkSchemaCatalog, RepliesNameReplyValues) {
  // common.fbs `reply` (OD-470 (bb)): checked at generation (fbs_model.replies);
  // here the rows the stand-ins and receivers read.
  auto find = [](std::string_view u, std::string_view v) -> const cat::ReplyRow * {
    for (const auto &row : cat::kReplyRows)
      if (row.request_union == u && row.request == v) return &row;
    return nullptr;
  };
  ASSERT_NE(find("P1Command", "prepare_applied_scene"), nullptr);
  EXPECT_EQ(find("P1Command", "prepare_applied_scene")->replies, "scene_preparation scene_preparation_replay");
  EXPECT_EQ(find("P1Command", "start_run")->replies, "command_reply");
  EXPECT_EQ(find("P1Command", "cycle_status")->replies, "program_cycle");
  EXPECT_EQ(find("P3Message", "heartbeat")->replies, "heartbeat_ack");
  EXPECT_EQ(find("P3Message", "heartbeat_ack")->replies, "");
  EXPECT_EQ(find("ManagerHistoryCommand", "write_event")->replies, "");
  EXPECT_EQ(find("ManagerCommandBody", "apply")->replies, "apply");
  // The History query keeps its own code for a filter that does not decode.
  std::size_t query_rows = 0;
  for (const auto &row : cat::kMalformedCodes) {
    EXPECT_EQ(row.request_union, "ManagerHistoryCommand");
    EXPECT_EQ(row.code, "historian_query_invalid");
    ++query_rows;
  }
  EXPECT_EQ(query_rows, 3U);
}

TEST(LinkSchemaCatalog, ReceiverColumns) {
  // l2.fbs, l3.fbs: the contract's columns, else 0.4.1's.
  const auto *commit = cat::FindL2Row("scene", "scene_commit");
  ASSERT_NE(commit, nullptr);
  EXPECT_EQ(commit->e4, cat::E4::kCompletes);
  EXPECT_EQ(commit->scope, cat::Scope::kRun);
  EXPECT_EQ(commit->disposition, cat::ReceiverDisposition::kLine);
  EXPECT_EQ(commit->capacity_class, cat::CapacityClass::kAddressed);
  const auto *readiness = cat::FindL2Row("manager", "run_readiness");
  EXPECT_EQ(readiness->disposition, cat::ReceiverDisposition::kWorkers);
  EXPECT_EQ(readiness->scope, cat::Scope::kCycle);
  EXPECT_EQ(cat::FindL3Row("model", "assistant.query_model")->e4, cat::E4::kOpens);
  EXPECT_EQ(cat::FindL3Row("model", "cancel")->e4, cat::E4::kCompletes);
  // The one column 0.4.1 leaves undefined: the engine never sends it.
  EXPECT_FALSE(cat::FindL2Row("manager", "component_frame_lookup")->scope.has_value());
  for (const auto &row : cat::kL2Rows) {
    EXPECT_EQ(row.attribution, cat::Attribution::kNone);
    EXPECT_TRUE(row.e4 && row.disposition && row.capacity_class) << row.command;
  }
  for (const auto &row : cat::kL3Rows) {
    EXPECT_EQ(row.attribution, cat::Attribution::kNone);
    EXPECT_TRUE(row.e4 && row.scope && row.disposition && row.capacity_class) << row.command;
  }
}

}  // namespace
