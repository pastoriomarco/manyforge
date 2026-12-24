// OD-499 (62) B8: a runner command's wall-clock ns have one integer
// representation. Before the fix `accepted_at_ns` was an int64 on P2 while
// `finished_at_ns` was decimal text, and CycleOwner::Frame() (the status
// oracle) wrote both as decimal text, so the P2 view (an int64 in the safe
// range is a JSON number, common.fbs) differed from Frame().

#include "cycle_rig_support.hpp"

#include "manyforge_link_schema/p2_generated.h"
#include "manyforge_program_engine/status_stream.hpp"

#include <manyforge_content_identity/canonical_value.hpp>

#include <cstdint>

namespace manyforge::program_engine::test {
namespace {

namespace lk = ::manyforge::link;

[[nodiscard]] const CanonicalValue &At(const CanonicalValue &value, const char *name) {
  static const CanonicalValue missing;
  const CanonicalValue *member = value.is_object() ? value.find_object_member(name) : nullptr;
  return member != nullptr ? *member : missing;
}

TEST(Od499B8, ARunnerCommandsAcceptedAndFinishedNsAreOneIntegerOnP2AndInTheFrame) {
  CycleRig rig;
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);

  // P2: the ended start row, both members int64.
  StatusStream stream;
  const auto bytes = stream.Snapshot(rig.owner);
  ASSERT_FALSE(bytes.empty());
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(lk::VerifyP2FrameBuffer(verifier));
  const auto *snapshot = lk::GetP2Frame(bytes.data())->message_as_snapshot();
  ASSERT_NE(snapshot, nullptr);
  const auto *commands = snapshot->program_cycle()->cycle()->runner_commands();
  ASSERT_NE(commands, nullptr);
  ASSERT_GT(commands->ended()->size(), 0U);
  const lk::P2RunnerCommandRow *row = commands->ended()->Get(0);
  ASSERT_TRUE(row->accepted_at_ns().has_value());
  ASSERT_NE(row->end(), nullptr);
  const std::int64_t accepted = *row->accepted_at_ns();
  const std::int64_t finished = row->end()->finished_at_ns();
  EXPECT_GT(accepted, 0);
  EXPECT_GE(finished, accepted);

  // The frame: the same integers, written as the schema's JSON view writes
  // an int64.
  const CycleFrame frame = rig.owner.Frame();
  const CanonicalValue &ended = At(At(frame.program_cycle, "runner_commands"), "ended");
  ASSERT_TRUE(ended.is_array());
  ASSERT_FALSE(ended.as_array().empty());
  const CanonicalValue &first = ended.as_array().front();
  EXPECT_EQ(At(first, "accepted_at_ns"), content_identity::nonnegative_int64_value(accepted));
  EXPECT_EQ(At(At(first, "end"), "finished_at_ns"), content_identity::nonnegative_int64_value(finished));
  EXPECT_TRUE(At(first, "accepted_at_ns").is_number());  // the test clock is within the JSON safe range
}

}  // namespace
}  // namespace manyforge::program_engine::test
