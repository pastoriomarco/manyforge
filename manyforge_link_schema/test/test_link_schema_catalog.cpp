// The generated request catalogs (OD-470): the host's served rows
// (execution_host_engine_elements.cpp kCatalog), the link bounds against the
// transport (engine_link.hpp), the Manager's allowlists (manager_daemon.cpp
// kRunStartReads and the scene commands) and the request/reply pairing.

#include "manyforge_link_schema/link_catalog.generated.hpp"

#include <manyforge_private_stream/engine_link.hpp>

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <utility>

namespace {

namespace cat = manyforge::link::catalog;

TEST(LinkSchemaCatalog, L1RowsAreTheHostsServedRows) {
  std::set<std::pair<std::string, std::string>> rows;
  for (const auto &row : cat::kL1Rows)
    rows.emplace(std::string(cat::L1ElementName(row.element)), std::string(row.command));
  // execution_host_engine_elements.cpp:36-142: 67 rows, 15 not built; plus
  // run current_facts (OD-470 (bg) 111, answered by the fact publisher).
  EXPECT_EQ(rows.size(), 52U);
  // Robot stop, robot and gripper reset and apply_operation_recovery have two member forms.
  EXPECT_EQ(cat::kL1Rows.size(), 57U);
  for (const auto &row : cat::kL1Rows) {
    EXPECT_EQ(cat::FindL1Row(row.element, row.command)->e4, row.e4);
    EXPECT_EQ(cat::FindL1Row(row.element, row.command)->lane, row.lane);
    EXPECT_EQ(cat::L1RowOf(row.body), &row);
  }
}

// The comparisons with the hand-written engine scope rule and the host's
// RouteOf are gone with them: S4 switched both to these generated tables
// (execution_host_engine_routing.hpp:37, engine event_loop), so a row-by-row
// comparison would compare the table with itself. The 0.4.1 values stay
// pinned by the characterization tests of the routing and scope behaviour.

TEST(LinkSchemaCatalog, NotBuiltRowsAreAbsent) {
  EXPECT_EQ(cat::FindL1Row(cat::L1Element::kRobot, "prepare"), nullptr);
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
