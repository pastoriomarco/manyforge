// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

// The shared I/O bank tracker: device samples, held outputs ended by their
// write's end, raw outside changes once per change (OD-489), unknown writes
// settled by the next sample, and a device restart.

#include <manyforge_core/types/typed_error.hpp>
#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>
#include <string>

#include <manyforge_roboplan/io_bank_tracker.hpp>

namespace manyforge::roboplan_backend {
namespace {

using core::IoSignalDirection;
using Source = core::IoSignalSampleSource;

IoBankTracker MakeTracker() {
  return IoBankTracker("plc_io", {{"I0", IoSignalDirection::kInput, 0},
                                  {"Q0", IoSignalDirection::kOutput, 0},
                                  {"Q63", IoSignalDirection::kOutput, 63}});
}

/// The update of `name` in one sample's result.
core::IoSignalUpdateDTO Read(const IoBankTracker::SampleResult &result, const std::string &name) {
  for (const auto &update : result.updates)
    if (update.signal_id.name == name) return update;
  throw std::runtime_error("no update " + name);
}

/// What the next sample, showing `outputs` again, reports for Q0.
core::IoSignalUpdateDTO Next(IoBankTracker &tracker, const std::uint64_t outputs) {
  return Read(tracker.OnSample(0U, outputs), "Q0");
}

constexpr std::uint64_t kQ63 = std::uint64_t{1} << 63;

TEST(IoBankTracker, SamplesReportEveryBitFromTheDevice) {
  auto tracker = MakeTracker();
  const auto result = tracker.OnSample(1U, kQ63);
  const auto &updates = result.updates;
  ASSERT_EQ(updates.size(), 3U);
  EXPECT_EQ(updates[0].signal_id.controllable_component_id.value(), "plc_io");
  EXPECT_EQ(updates[0].value, true);
  EXPECT_EQ(updates[1].value, false);
  EXPECT_EQ(updates[2].value, true);
  EXPECT_EQ(updates[2].source, Source::kDevice);
  EXPECT_EQ(result.outside_changes, 0U);
  EXPECT_EQ(tracker.OutputAt(63), 2U);
  EXPECT_EQ(tracker.OutputAt(5), std::nullopt);
  EXPECT_THROW(IoBankTracker("x", {{"Q64", IoSignalDirection::kOutput, 64}}),
               manyforge::core::ProblemError);
  EXPECT_THROW(IoBankTracker("x", {{"A", IoSignalDirection::kOutput, 3},
                                   {"B", IoSignalDirection::kOutput, 3}}),
               manyforge::core::ProblemError);
}

TEST(IoBankTracker, AHeldOutputIgnoresSamplesUntilItsWriteEnds) {
  auto tracker = MakeTracker();
  static_cast<void>(tracker.OnSample(0U, 0U));
  tracker.Hold(1U);
  // The device shows the new value: not an outside change while held.
  auto result = tracker.OnSample(0U, 1U);
  EXPECT_EQ(result.outside_changes, 0U);
  EXPECT_EQ(Read(result, "Q0").value, false);
  tracker.Resolve(1U, IoBankTracker::End::kWritten, true);
  // The same value again is no change; it reports our write.
  result = tracker.OnSample(0U, 1U);
  EXPECT_EQ(result.outside_changes, 0U);
  EXPECT_EQ(Read(result, "Q0").value, true);
  EXPECT_EQ(Read(result, "Q0").source, Source::kManyforgeWrite);
}

TEST(IoBankTracker, ARawChangeWithoutAWriteIsAnOutsideChangeOncePerChange) {
  auto tracker = MakeTracker();
  static_cast<void>(tracker.OnSample(0U, 0U));
  auto result = tracker.OnSample(0U, 1U);
  EXPECT_EQ(result.outside_changes, 1U);
  EXPECT_EQ(Read(result, "Q0").source, Source::kOutside);
  EXPECT_EQ(tracker.OnSample(0U, 1U).outside_changes, 0U);
  EXPECT_EQ(tracker.OnSample(0U, 0U).outside_changes, 1U);
  // Undeclared outputs are never reported.
  EXPECT_EQ(tracker.OnSample(0U, 2U).outside_changes, 0U);
}

TEST(IoBankTracker, EveryWriteEndSetsTheReportedValue) {
  auto tracker = MakeTracker();
  static_cast<void>(tracker.OnSample(0U, 0U));
  tracker.Hold(1U);
  static_cast<void>(tracker.OnSample(0U, 0U));
  tracker.Resolve(1U, IoBankTracker::End::kDevice, true);
  auto update = Next(tracker, 0U);
  EXPECT_EQ(update.value, false);
  EXPECT_EQ(update.source, Source::kDevice);
  tracker.Hold(1U);
  static_cast<void>(tracker.OnSample(0U, 0U));
  tracker.Resolve(1U, IoBankTracker::End::kOutside, true);
  update = Next(tracker, 0U);
  EXPECT_EQ(update.value, false);
  EXPECT_EQ(update.source, Source::kOutside);
}

TEST(IoBankTracker, TwoPendingWritesEndWithTheLastOne) {
  auto tracker = MakeTracker();
  static_cast<void>(tracker.OnSample(0U, 0U));
  tracker.Hold(1U);
  tracker.Hold(1U);
  tracker.Resolve(1U, IoBankTracker::End::kWritten, true);
  // Still held by the second write: the sample isn't reported as its value.
  EXPECT_EQ(Next(tracker, 1U).value, false);
  tracker.Resolve(1U, IoBankTracker::End::kWritten, false);
  const auto update = Next(tracker, 1U);
  EXPECT_EQ(update.value, false);
  EXPECT_EQ(update.source, Source::kManyforgeWrite);
}

TEST(IoBankTracker, AnUnknownWriteIsSettledByTheNextSample) {
  auto tracker = MakeTracker();
  static_cast<void>(tracker.OnSample(0U, 0U));
  tracker.Hold(1U);
  tracker.Resolve(1U, IoBankTracker::End::kUnknown, true);
  EXPECT_TRUE(tracker.AnyUnknown());
  auto result = tracker.OnSample(0U, 1U);
  EXPECT_EQ(result.outside_changes, 1U);
  EXPECT_FALSE(tracker.AnyUnknown());
  EXPECT_EQ(Read(result, "Q0").value, true);
  EXPECT_EQ(Read(result, "Q0").source, Source::kDevice);
  EXPECT_EQ(tracker.OnSample(0U, 1U).outside_changes, 0U);
  tracker.Hold(1U);
  tracker.Resolve(1U, IoBankTracker::End::kUnknown, false);
  EXPECT_EQ(Next(tracker, 1U).source, Source::kDevice);
}

TEST(IoBankTracker, ANewEpochReportsEveryValueFromTheDevice) {
  auto tracker = MakeTracker();
  static_cast<void>(tracker.OnSample(0U, 0U));
  tracker.Hold(1U);
  tracker.NewEpoch();
  const auto result = tracker.OnSample(0U, 1U);
  EXPECT_EQ(result.outside_changes, 0U);
  EXPECT_EQ(Read(result, "Q0").value, true);
  EXPECT_EQ(Read(result, "Q0").source, Source::kDevice);
}

} // namespace
} // namespace manyforge::roboplan_backend
