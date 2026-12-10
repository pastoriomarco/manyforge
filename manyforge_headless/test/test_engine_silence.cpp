// OD-418 (3): the Manager's silent-engine judgement from the engine's
// liveness progress, and its M1 gate (engine_silence_internal.hpp). Time is
// given, never slept.

#include "../src/engine_silence_internal.hpp"

#include <gtest/gtest.h>

#include <chrono>

namespace manyforge::headless::detail {
namespace {

using namespace std::chrono_literals;
using Clock = EngineSilence::Clock;

/// The text member `key` of a fallback error's details, else empty.
[[nodiscard]] std::string TextMemberOf(const LinkError &error, const std::string_view key) {
  const auto *fallback = error.details.Asfallback();
  if (fallback == nullptr) return {};
  for (const auto &entry : fallback->rest_members)
    if (entry->key == key) return entry->value;
  return {};
}

TEST(EngineSilence, OnlyPendingWorkWithoutProgressForFiveSecondsIsSilent) {
  EngineSilence silence;
  const auto t0 = Clock::time_point{} + 100s;
  EXPECT_EQ(silence.Observe(7U, true, t0), EngineSilence::Change::kNone);
  EXPECT_EQ(silence.Observe(7U, true, t0 + 4900ms), EngineSilence::Change::kNone);
  EXPECT_FALSE(silence.silent());
  EXPECT_EQ(silence.Observe(7U, true, t0 + 5s), EngineSilence::Change::kSilent);
  EXPECT_TRUE(silence.silent());
  EXPECT_TRUE(silence.latched());
}

TEST(EngineSilence, AnEngineThatMovesItsCounterIsNeverSilentHoweverSlow) {
  // OD-240: a slow machine with progress never trips it.
  EngineSilence silence;
  auto now = Clock::time_point{} + 100s;
  for (std::uint64_t counter = 1U; counter < 50U; ++counter, now += 4s)
    EXPECT_EQ(silence.Observe(counter, true, now), EngineSilence::Change::kNone);
  // No work pending: nothing is measured, whatever the counter does.
  for (int i = 0; i < 10; ++i, now += 10s)
    EXPECT_EQ(silence.Observe(50U, false, now), EngineSilence::Change::kNone);
  EXPECT_FALSE(silence.latched());
}

TEST(EngineSilence, WhileSilentRunCommandsAreRefusedAndReadsPass) {
  EngineSilence silence;
  const auto t0 = Clock::time_point{} + 100s;
  silence.Observe(7U, true, t0);
  silence.Observe(7U, true, t0 + 6s);
  for (const auto command : {link::P1Command::start_run, link::P1Command::resume_motion,
                             link::P1Command::reset_cycle, link::P1Command::apply_recovery_action}) {
    const auto refusal = silence.Refusal(command);
    ASSERT_TRUE(refusal.has_value()) << link::EnumNameP1Command(command);
    EXPECT_EQ(refusal->code, "program_engine_silent");
    EXPECT_EQ(refusal->message, "the Program engine has work waiting but has made no progress for 5 s");
    EXPECT_EQ(refusal->producer, "manager");
    EXPECT_EQ(TextMemberOf(*refusal, "engine_answering"), "false");
  }
  for (const auto read : {link::P1Command::cycle_status, link::P1Command::read_run,
                          link::P1Command::health, link::P1Command::node_availability,
                          link::P1Command::candidate_value_capacity})
    EXPECT_FALSE(silence.Refusal(read).has_value()) << link::EnumNameP1Command(read);
}

TEST(EngineSilence, AfterItAnswersTheLatchStaysUntilAResetIsAccepted) {
  EngineSilence silence;
  const auto t0 = Clock::time_point{} + 100s;
  silence.Observe(7U, true, t0);
  silence.Observe(7U, true, t0 + 6s);
  EXPECT_EQ(silence.Observe(8U, false, t0 + 7s), EngineSilence::Change::kAnswering);
  EXPECT_FALSE(silence.silent());
  const auto latched = silence.Refusal(link::P1Command::start_run);
  ASSERT_TRUE(latched.has_value());
  EXPECT_EQ(latched->message, "the Program engine was not answering; a Reset clears this");
  EXPECT_EQ(TextMemberOf(*latched, "engine_answering"), "true");
  EXPECT_FALSE(silence.Refusal(link::P1Command::reset_cycle).has_value());  // the clearing operation passes
  silence.Relayed(link::P1Command::reset_cycle, false);  // refused by the engine: still latched
  EXPECT_TRUE(silence.latched());
  silence.Relayed(link::P1Command::reset_cycle, true);
  EXPECT_FALSE(silence.latched());
  EXPECT_TRUE(silence.TakeCleared());
  EXPECT_FALSE(silence.Refusal(link::P1Command::start_run).has_value());
}

}  // namespace
}  // namespace manyforge::headless::detail
