// OD-499 (52) (K-stop3 row 3-4): the Program-value sender's loss declaration
// is the `lost` arm of the publication frame, which has no value members; a
// `baseline` or `update` frame carries its rows in its own arm. The host's
// typed loss proof is `program_bb_source_lost` (renamed from
// `program_bb_sequence_gap`: no gap exists since C22).

#include "manyforge_program_engine/value_publication.hpp"

#include <gtest/gtest.h>

#include <variant>

namespace manyforge::program_engine::test {
namespace {

PublicationFrame FrameOf(const link::ProgramBlackboardPublicationBody kind) {
  PublicationFrame frame;
  frame.sequence = 4U;
  frame.kind = kind;
  frame.scope.program_binding_id = "binding";
  frame.scope.active_publication_generation = 1U;
  frame.scope.cycle_generation = 2U;
  if (kind != link::ProgramBlackboardPublicationBody::lost) {
    PublicationRow row;
    row.name = "count";
    row.value_type = link::ProgramBlackboardValueType::int64;
    row.kind = link::ValueKind::Text;
    row.text = "3";
    frame.rows.push_back(row);
  }
  return frame;
}

const link::ProgramBlackboardPublicationIn &PublicationOf(const OutgoingRequest &request) {
  const auto *l1 = std::get_if<OutgoingRequest::L1>(&request.frame);
  EXPECT_NE(l1, nullptr);
  const auto *command = static_cast<const link::PublishProgramBbkeysCommandIn *>(l1->body.value);
  return *command->request;
}

TEST(OD499Item52, ALossDeclarationIsTheLostArmWithoutValueMembers) {
  PublicationRequest request;
  request.Reserve(1U);
  const auto &publication = PublicationOf(request.Build(FrameOf(link::ProgramBlackboardPublicationBody::lost)));
  EXPECT_EQ(publication.body.type, link::ProgramBlackboardPublicationBody::lost);
  EXPECT_NE(publication.body.value, nullptr);
  EXPECT_EQ(publication.message_sequence, "4");
}

TEST(OD499Item52, BaselineAndUpdateCarryTheirRowsInTheirOwnArm) {
  PublicationRequest request;
  request.Reserve(1U);
  {
    const auto &publication =
        PublicationOf(request.Build(FrameOf(link::ProgramBlackboardPublicationBody::baseline)));
    ASSERT_EQ(publication.body.type, link::ProgramBlackboardPublicationBody::baseline);
    const auto &values = static_cast<const link::ProgramBlackboardBaselineIn *>(publication.body.value)->values;
    ASSERT_EQ(values.size, 1U);
    EXPECT_EQ(values.data[0].name, "count");
    EXPECT_EQ(values.data[0].value->text, "3");
  }
  {
    const auto &publication = PublicationOf(request.Build(FrameOf(link::ProgramBlackboardPublicationBody::update)));
    ASSERT_EQ(publication.body.type, link::ProgramBlackboardPublicationBody::update);
    const auto &values = static_cast<const link::ProgramBlackboardUpdateIn *>(publication.body.value)->values;
    ASSERT_EQ(values.size, 1U);
    EXPECT_EQ(values.data[0].name, "count");
  }
}

TEST(OD499Item52, TheHostsLossProofIsProgramBbSourceLost) {
  EXPECT_EQ(kSourceLostReason, "program_bb_source_lost");
}

}  // namespace
}  // namespace manyforge::program_engine::test
