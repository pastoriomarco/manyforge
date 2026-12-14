// S2.8: reference tests of manyforge_program_runner/tests/test_reset_persistent_keys.py
// ported on the cycle owner's Reset (S2.4), with the cycle rig's stored-value
// register (Starter::ResetStoredValues, refusing on demand). Expected results
// kept; R2 (OD-411 (7), OD-405) drops `recovery_required`, so a refused key
// reset ends the Reset with its cause and a new Reset retries it.

#include "cycle_rig_support.hpp"

namespace manyforge::program_engine::test {
namespace {

/// The Reset's refusal a register refusal causes: the register's typed error
/// (the OS text as its external text) kept whole as the cause
/// (run_starter.cpp `ResetStoredValues`).
[[nodiscard]] TypedError StorageRefusal() {
  const TypedError register_refusal = TypedError::Make(codes::kPersistentKeyStorageUnavailable,
                                                       ErrorReason::register_unreadable,
                                                       {.external_text = "Read-only file system"});
  return TypedError::Make(codes::kProgramCycleResetPersistentKeysFailed, std::nullopt,
                          {.cause = &register_refusal.error()});
}

[[nodiscard]] bool ManagerReadsTheAppliedScene(const CycleRig &rig, const std::size_t from) {
  for (std::size_t i = from; i < rig.manager.sent.size(); ++i)
    if (rig.manager.sent[i].command == "applied_selection")
      return true;
  return false;
}

/// The latest ended command's end (its typed refusal, if any), as the frame
/// shows it (`runner_commands.ended[0].end`).
[[nodiscard]] Object LastEnd(const CycleRig &rig) {
  const Object frame = FrameOf(rig.owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
  if (ended.empty())
    return {};
  const CanonicalValue &end = Member(ended[0].as_object(), "end");
  return end.is_object() ? end.as_object() : Object{};
}

// KEEP-AS-REFERENCE test_a_key_reset_that_cannot_be_stored_refuses_the_reset_before_the_scene
// (the run variant) with test_the_refusal_names_the_storage_cause: a key
// reset the register refuses ends the Reset with its cause, before the
// Scene; nothing is half-applied; a new Reset resets the keys, then the
// Scene, and ends idle.
TEST(ResetPersistentKeysReference, AKeyResetThatCannotBeStoredRefusesTheResetBeforeTheScene) {
  CycleRig rig;
  rig.WithHistory();
  rig.Start();
  rig.starter.reset_refusal = StorageRefusal();
  const Object options{{"reload_initial_scene", CanonicalValue(true)},
                                                         {"reset_stored_values", CanonicalValue(true)}};
  const std::size_t reads = rig.manager.sent.size();
  rig.Post(2U, "reset_cycle", options, "k-reset-1");
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});  // the run's terminal work retires first
  const Object end = LastEnd(rig);
  EXPECT_EQ(EndMember(end, "code"), Text("program_cycle_reset_persistent_keys_failed"));
  // The accepted Reset ends failed; its History record keeps the register's
  // error whole as its typed cause.
  ASSERT_FALSE(rig.ResetRecords().empty());
  const CanonicalValue *error = rig.ResetRecords().back().find_object_member("error");
  ASSERT_NE(error, nullptr);
  ASSERT_TRUE(error->is_object());
  const CanonicalValue *cause = error->find_object_member("cause");
  ASSERT_NE(cause, nullptr);
  ASSERT_TRUE(cause->is_object());
  EXPECT_EQ(*cause->find_object_member("code"), Text(std::string(codes::kPersistentKeyStorageUnavailable)));
  EXPECT_FALSE(ManagerReadsTheAppliedScene(rig, reads));  // the Scene is untouched
  rig.starter.reset_refusal.reset();
  rig.Post(3U, "reset_cycle", options, "k-reset-2");
  EXPECT_EQ(rig.starter.stored_value_resets, 2);
  EXPECT_TRUE(ManagerReadsTheAppliedScene(rig, reads));
}

// KEEP-AS-REFERENCE test_a_stored_values_only_idle_reset_that_cannot_be_stored_is_refused
// (and the idle variant of the test above): an idle Reset of the stored
// values asks the register; its refusal is the Reset's, by name; the cycle
// stays idle; Reset again retries.
TEST(ResetPersistentKeysReference, AStoredValuesOnlyIdleResetThatCannotBeStoredIsRefused) {
  CycleRig rig;
  rig.starter.reset_refusal = StorageRefusal();
  rig.Post(1U, "reset_cycle", {{"reset_stored_values", CanonicalValue(true)}},
           "k-reset-1");
  // The committed Applied Program first (runtime.py `_committed_projection`).
  rig.AnswerAppliedArtifacts();
  EXPECT_EQ(rig.starter.stored_value_resets, 1);
  EXPECT_EQ(EndMember(LastEnd(rig), "code"), Text("program_cycle_reset_persistent_keys_failed"));
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  rig.starter.reset_refusal.reset();
  rig.Post(2U, "reset_cycle", {{"reset_stored_values", CanonicalValue(true)}},
           "k-reset-2");
  rig.AnswerAppliedArtifacts();
  EXPECT_EQ(rig.starter.stored_value_resets, 2);
}

// KEEP-AS-REFERENCE test_a_stored_values_only_run_reset_that_cannot_be_stored_resumes_its_phase:
// after a run, a stored-values-only Reset resets the keys before the run's
// claim is released; the register's refusal ends the Reset with its cause
// and releases nothing (R2: no `recovery_required`, the next Reset runs
// the phase again); the next Reset resets the keys, releases and ends idle,
// with no scene work.
TEST(ResetPersistentKeysReference, AStoredValuesOnlyRunResetThatCannotBeStoredResumesItsPhase) {
  CycleRig rig;
  rig.WithHistory();
  rig.Start();
  rig.starter.reset_refusal = StorageRefusal();
  const Object options{{"reset_stored_values", CanonicalValue(true)}};
  const std::size_t reads = rig.manager.sent.size();
  rig.Post(2U, "reset_cycle", options, "k-reset-1");
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});  // the run's terminal work retires first
  EXPECT_EQ(rig.starter.stored_value_resets, 1);
  const Object end = LastEnd(rig);
  EXPECT_EQ(EndMember(end, "code"), Text("program_cycle_reset_persistent_keys_failed"));
  // The accepted Reset ends failed; its History record keeps the register's
  // error whole as its typed cause.
  ASSERT_FALSE(rig.ResetRecords().empty());
  const CanonicalValue *error = rig.ResetRecords().back().find_object_member("error");
  ASSERT_NE(error, nullptr);
  ASSERT_TRUE(error->is_object());
  const CanonicalValue *cause = error->find_object_member("cause");
  ASSERT_NE(cause, nullptr);
  ASSERT_TRUE(cause->is_object());
  EXPECT_EQ(*cause->find_object_member("code"), Text(std::string(codes::kPersistentKeyStorageUnavailable)));
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  EXPECT_EQ(rig.Last("cell_admission_release"), nullptr);  // the claim is kept
  rig.starter.reset_refusal.reset();
  rig.Post(3U, "reset_cycle", options, "k-reset-2");
  EXPECT_EQ(rig.starter.stored_value_resets, 2);
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_NE(rig.Last("cell_admission_release"), nullptr);
  EXPECT_FALSE(ManagerReadsTheAppliedScene(rig, reads));
}

}  // namespace
}  // namespace manyforge::program_engine::test
