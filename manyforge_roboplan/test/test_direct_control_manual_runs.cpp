#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "direct_control_manual_runs.hpp"

namespace manyforge::roboplan_backend::host_detail {
namespace {

struct FakeTargetBinding final {
  std::string controllable_component_id;
  std::string command_target_id;
};

struct FakeProduct final {
  FakeTargetBinding binding;
  [[nodiscard]] const FakeTargetBinding &value() const { return binding; }
};

struct FakeComposition final {
  std::optional<FakeProduct> direct_control_motion_binding;
  std::optional<FakeProduct> direct_control_gripper_binding;
  std::vector<std::unique_ptr<FakeComposition>> participant_compositions;
};

struct FakeTarget final {
  std::string component_id;
  std::string command_target_id;
};

// The kernel outlives an Apply: it keeps the latest manual operation of every
// target of the previous cell, including a removed gripper.
struct FakeKernel final {
  std::map<std::pair<std::string, std::string>, std::string> latest{
      {{"robot-a", "arm"}, "arm-a-op"},
      {{"robot-a", "gripper"}, "gripper-a-op"},
      {{"robot-b", "arm"}, "arm-b-op"}};

  [[nodiscard]] std::vector<std::string>
  get_latest_manual_operations(const std::vector<FakeTarget> &targets) const {
    std::vector<std::string> result;
    for (const auto &target : targets) {
      const auto found = latest.find({target.component_id, target.command_target_id});
      if (found != latest.end()) result.push_back(found->second);
    }
    return result;
  }
};

FakeProduct Target(std::string component, std::string command_target) {
  return FakeProduct{{std::move(component), std::move(command_target)}};
}

std::vector<std::string> Published(const FakeComposition &composition) {
  return CurrentDirectControlManualOperations<FakeTarget>(composition, FakeKernel{});
}

TEST(DirectControlManualRuns, RobotAndGripperPublishBoth) {
  FakeComposition cell{Target("robot-a", "arm"), Target("robot-a", "gripper"), {}};
  EXPECT_EQ(Published(cell), (std::vector<std::string>{"arm-a-op", "gripper-a-op"}));
}

TEST(DirectControlManualRuns, RobotOnlyAfterGripperRemovalPublishesOnlyMotion) {
  FakeComposition cell{Target("robot-a", "arm"), std::nullopt, {}};
  EXPECT_EQ(Published(cell), (std::vector<std::string>{"arm-a-op"}));
}

TEST(DirectControlManualRuns, EmptyCellPublishesNone) {
  EXPECT_TRUE(Published(FakeComposition{}).empty());
}

TEST(DirectControlManualRuns, ParticipantGripperCountsAsCurrent) {
  FakeComposition cell{Target("robot-a", "arm"), std::nullopt, {}};
  cell.participant_compositions.push_back(std::make_unique<FakeComposition>(
      FakeComposition{std::nullopt, Target("robot-a", "gripper"), {}}));
  EXPECT_EQ(Published(cell), (std::vector<std::string>{"arm-a-op", "gripper-a-op"}));
}

TEST(DirectControlManualRuns, TwoArmsInOneCellEachKeepTheirOwnResult) {
  FakeComposition cell{Target("robot-a", "arm"), std::nullopt, {}};
  cell.participant_compositions.push_back(std::make_unique<FakeComposition>(
      FakeComposition{Target("robot-b", "arm"), std::nullopt, {}}));
  EXPECT_EQ(Published(cell), (std::vector<std::string>{"arm-a-op", "arm-b-op"}));
}

struct FakeRow final {
  std::string operation;
  bool resident{};
};

// Resident manual operations by target; the Kernel is stable across an Apply.
struct FakeResidentKernel final {
  std::map<std::pair<std::string, std::string>, bool> resident;

  [[nodiscard]] std::vector<FakeRow>
  get_latest_manual_operations(const std::vector<FakeTarget> &targets) const {
    std::vector<FakeRow> result;
    for (const auto &target : targets) {
      const auto found = resident.find({target.component_id, target.command_target_id});
      if (found != resident.end()) result.push_back({target.component_id, found->second});
    }
    return result;
  }
};

// Audit R5: the run-readiness fact reads the published targets and the
// Kernel only; the published targets outlive the composition object. (The
// read while the composition mutex is held runs through the real
// replacement in test_execution_host_control_end.cpp.)
TEST(DirectControlManualRuns, PublishedTargetsAnswerFromTheKernelAfterTheComposition) {
  PublishedDirectControlTargets<FakeTarget> published;
  FakeResidentKernel kernel{{{{"robot-a", "arm"}, true}}};
  {
    auto cell = std::make_unique<FakeComposition>(
        FakeComposition{Target("robot-a", "arm"), Target("robot-a", "gripper"), {}});
    published.Publish(cell.get());
  }  // the composition object is gone; its published targets stay
  EXPECT_TRUE(ManualOperationResident(published, kernel));
  kernel.resident[{"robot-a", "arm"}] = false;
  EXPECT_FALSE(ManualOperationResident(published, kernel));
}

TEST(DirectControlManualRuns, NoPhysicalCellPublishesNoTarget) {
  PublishedDirectControlTargets<FakeTarget> published;
  EXPECT_TRUE(published.Read()->empty());
  FakeComposition cell{Target("robot-a", "arm"), std::nullopt, {}};
  published.Publish(&cell);
  EXPECT_EQ(published.Read()->size(), 1U);
  published.Publish(static_cast<const FakeComposition *>(nullptr));
  EXPECT_TRUE(published.Read()->empty());
  EXPECT_FALSE(ManualOperationResident(published, FakeResidentKernel{{{{"robot-a", "arm"}, true}}}));
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
