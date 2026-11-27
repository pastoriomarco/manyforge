// S2.5: the engine's liveness answers (P3, `program_runner_liveness.v3`),
// its fence, its internal-error fault (OD-411 R19), the progress counter of
// a silent engine (OD-418 (3)) and the Manager-loss rule (DL-31). Reference
// (kept): manyforge_program_runner/tests/test_liveness.py, protocol half;
// the socket half is manyforge_headless's test_program_engine_sockets.cpp.

#include "engine_test_support.hpp"

#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/json_text.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <atomic>
#include <stdexcept>
#include <string>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

CanonicalValue Num(const double value) { return CanonicalValue(value); }
CanonicalValue Str(std::string text) { return CanonicalValue(std::move(text)); }

/// One publication: the Kernel cycle facts (`cycle` overrides an idle
/// six-member KernelCycleStatus) with a flat frame of the same facts.
std::shared_ptr<const CycleFrame> Frame(Object cycle, CanonicalValue run = CanonicalValue()) {
  Object base{{"cycle_generation", Num(7)},
              {"state", Str("idle_after_reset")},
              {"program_run_id", CanonicalValue()},
              {"cycle_claim_generation", CanonicalValue()},
              {"terminal_or_settlement_reference", CanonicalValue()},
              {"accepted_reset", CanonicalValue()}};
  for (auto &[name, value] : cycle) {
    bool replaced = false;
    for (auto &[existing, current] : base)
      if (existing == name) {
        current = value;
        replaced = true;
      }
    if (!replaced)
      base.emplace_back(name, value);
  }
  Object frame;
  for (const auto &[name, value] : base)
    if (name != "accepted_reset")  // not a frame member (ProgramCycleFrameDTO)
      frame.emplace_back(name, value);
  frame.emplace_back("run", std::move(run));
  return std::make_shared<const CycleFrame>(CycleFrame{CanonicalValue(std::move(frame)), std::move(base)});
}

struct Receiver {
  explicit Receiver(const bool presence = true)
      : liveness(LivenessIdentity{"cell", "program-runner", "3f9a00000000002a"}, state, progress,
                 log, presence) {
    state.SetFrame(Frame({}));
  }
  /// The decoded reply, or null when refused.
  CanonicalValue Send(const CanonicalValue &packet) {
    const auto reply = liveness.Handle(content_identity::canonical_json(packet));
    if (!reply.has_value())
      return CanonicalValue();
    auto parsed = json_text::Parse(*reply, 16U * 1024U);
    return std::get<CanonicalValue>(parsed);
  }
  SurfaceState state;
  LoopProgress progress;
  RecordingLog log;
  EngineLiveness liveness;
};

CanonicalValue Probe() {
  return CanonicalValue(Object{{"api_version", Str(std::string(kLivenessApiVersion))},
                               {"cell_id", Str("cell")},
                               {"kind", Str("probe")}});
}

CanonicalValue Heartbeat(const double sequence = 1, const bool reconciled = true,
                         Object changes = {}) {
  Object packet{
      {"active_bundle_id", Str("sha256:" + std::string(64U, 'a'))},
      {"api_version", Str(std::string(kLivenessApiVersion))},
      {"cell_id", Str("cell")},
      {"heartbeat_sequence", Num(sequence)},
      {"kind", Str("heartbeat")},
      {"manager_runtime_unit_id", Str("component-manager.cell")},
      {"receiver_runtime_epoch", Str("3f9a00000000002a")},
      {"receiver_runtime_unit_id", Str("program-runner")},
      {"reconciliation_digest",
       reconciled ? Str("sha256:" + std::string(64U, 'b')) : CanonicalValue()},
      {"required_runtime_set_digest", Str("sha256:" + std::string(64U, 'c'))},
      {"runtime_policy_id", Str(std::string(kLivenessPolicyId))},
      {"runtime_policy_revision", Str(std::string(kLivenessPolicyRevision))},
  };
  for (auto &[name, value] : changes) {
    bool replaced = false;
    for (auto &[existing, current] : packet)
      if (existing == name) {
        current = value;
        replaced = true;
      }
    if (!replaced)
      packet.emplace_back(name, value);
  }
  return CanonicalValue(std::move(packet));
}

const CanonicalValue &At(const CanonicalValue &value, const std::string_view name) {
  const CanonicalValue *member = value.find_object_member(name);
  if (member == nullptr)
    throw std::out_of_range(std::string(name));
  return *member;
}

// --- test_liveness.py, protocol half. ---

TEST(EngineLiveness, StartsUnreconciledAndAcceptsOnlyAFreshExactHeartbeat) {
  Receiver receiver;
  EXPECT_EQ(At(CanonicalValue(receiver.liveness.Status()), "state"), Str("unreconciled"));
  ASSERT_TRUE(receiver.liveness.Refusal().has_value());
  EXPECT_EQ(receiver.liveness.Refusal()->code, "program_runner_manager_liveness_unavailable");
  const CanonicalValue ack = receiver.Send(Heartbeat());
  EXPECT_EQ(At(ack, "kind"), Str("heartbeat_ack"));
  EXPECT_EQ(At(ack, "schema_version"), Str("manyforge.program_runner_liveness_status.v3"));
  EXPECT_EQ(At(ack, "state"), Str("current"));
  EXPECT_EQ(At(ack, "receiver_status_sequence"), Num(2));
  EXPECT_EQ(At(At(ack, "program_cycle_status"), "state"), Str("idle_after_reset"));
  EXPECT_FALSE(receiver.liveness.Refusal().has_value());
  EXPECT_TRUE(receiver.Send(Heartbeat(0)).is_null());
}

TEST(EngineLiveness, RejectsAMalformedHeartbeat) {
  Receiver receiver;
  EXPECT_TRUE(receiver.Send(Heartbeat(1, true, {{"manager_runtime_unit_id", Str("")}})).is_null());
  EXPECT_TRUE(receiver.Send(Heartbeat(1, true, {{"reconciliation_digest", Str("sha256:x")}})).is_null());
  EXPECT_TRUE(receiver.Send(Heartbeat(1.5)).is_null());
  // One log line per distinct refusal in a row.
  EXPECT_EQ(receiver.log.lines.size(), 3U);
}

TEST(EngineLiveness, AHeartbeatWithoutReadinessRenewsOnlyLiveness) {
  for (const bool initially_current : {false, true}) {
    Receiver receiver;
    if (initially_current)
      receiver.Send(Heartbeat());
    for (int sequence = 2; sequence < 6; ++sequence) {
      const CanonicalValue ack = receiver.Send(Heartbeat(sequence, false));
      EXPECT_EQ(At(ack, "state"), Str(initially_current ? "current" : "unreconciled"));
      EXPECT_EQ(At(ack, "command_fenced"), CanonicalValue(!initially_current));
    }
    receiver.Send(Heartbeat(6));
    EXPECT_FALSE(receiver.liveness.Refusal().has_value());
  }
}

TEST(EngineLiveness, TheOneManagersHeartbeatsFormOneSeries) {
  Receiver receiver;
  receiver.Send(Heartbeat(9));
  EXPECT_FALSE(receiver.liveness.Refusal().has_value());
  EXPECT_EQ(CanonicalValue(receiver.liveness.Status()).find_object_member("manager_runtime_epoch"),
            nullptr);
  for (const std::string removed : {"manager_owner_epoch", "manager_runtime_epoch"})
    EXPECT_TRUE(receiver.Send(Heartbeat(10, true, {{removed, Str("manager-1")}})).is_null());
}

TEST(EngineLiveness, ANoncanonicalOrOpenPacketIsRejected) {
  Receiver receiver;
  EXPECT_FALSE(receiver.liveness.Handle("{ \"api_version\":\"x\"}").has_value());
  EXPECT_TRUE(receiver.Send(Heartbeat(1, true, {{"unexpected", CanonicalValue(true)}})).is_null());
  // v2 is the runner's: refused (the Manager speaks v3 to the engine).
  Object v2 = Probe().as_object();
  for (auto &[name, value] : v2)
    if (name == "api_version")
      value = Str("manyforge.program_runner_liveness.v2");
  EXPECT_TRUE(receiver.Send(CanonicalValue(std::move(v2))).is_null());
}

TEST(EngineLiveness, AProbeIsAnsweredWithTheReceiversIdentityAndTheCycle) {
  Receiver receiver;
  const CanonicalValue ack = receiver.Send(Probe());
  EXPECT_EQ(At(ack, "kind"), Str("probe_ack"));
  EXPECT_EQ(At(ack, "receiver_runtime_epoch"), Str("3f9a00000000002a"));
  EXPECT_EQ(At(ack, "receiver_runtime_unit_id"), Str("program-runner"));
  EXPECT_EQ(At(ack, "runtime_policy_id"), Str(std::string(kLivenessPolicyId)));
  EXPECT_EQ(At(At(ack, "program_cycle_status"), "cycle_generation"), Num(7));
}

TEST(EngineLiveness, AProbeFailsClosedWhenNoCycleCanBeProjected) {
  Receiver receiver;
  receiver.state.SetFrame(nullptr);
  EXPECT_TRUE(receiver.Send(Probe()).is_null());
  // A malformed cycle: running without its run number.
  receiver.state.SetFrame(Frame({{"state", Str("running")}}));
  EXPECT_TRUE(receiver.Send(Probe()).is_null());
  // CHANGED (O12, OD-411 R2): `recovery_required` is no cycle state any more.
  receiver.state.SetFrame(Frame({{"state", Str("recovery_required")}}));
  EXPECT_TRUE(receiver.Send(Probe()).is_null());
  // Extra members of the cycle frame are not projected (the projection is
  // closed).
  receiver.state.SetFrame(Frame({{"foreign", CanonicalValue(true)}}));
  const CanonicalValue ack = receiver.Send(Probe());
  EXPECT_EQ(At(ack, "program_cycle_status").find_object_member("foreign"), nullptr);
}

TEST(EngineLiveness, AProbeReportsAPendingCycleWithoutAClaim) {
  for (const std::string state : {"starting", "resetting"}) {
    Receiver receiver;
    receiver.state.SetFrame(Frame({{"state", Str(state)}, {"program_run_id", Num(7)}}));
    const CanonicalValue projected = At(receiver.Send(Probe()), "program_cycle_status");
    EXPECT_EQ(At(projected, "state"), Str(state));
    EXPECT_TRUE(At(projected, "cycle_claim_generation").is_null());
    EXPECT_EQ(projected.as_object().size(), 6U);
    for (const char *member : {"cycle_generation", "state", "program_run_id",
                               "cycle_claim_generation", "terminal_or_settlement_reference",
                               "accepted_reset"})
      EXPECT_NE(projected.find_object_member(member), nullptr) << member;
  }
}

TEST(EngineLiveness, AProbeReportsTheStartingWindowBeforeTheRunNumber) {
  Receiver receiver;
  receiver.state.SetFrame(Frame({{"state", Str("starting")}}));
  const CanonicalValue projected = receiver.liveness.ProjectCycle();
  EXPECT_EQ(At(projected, "state"), Str("starting"));
  EXPECT_TRUE(At(projected, "program_run_id").is_null());
  EXPECT_EQ(projected.find_object_member("program_runner_owner_epoch"), nullptr);
}

TEST(EngineLiveness, AResetWithoutItsContextReportsNoFictitiousRun) {
  Receiver receiver;
  receiver.state.SetFrame(Frame({{"state", Str("resetting")}, {"reset_phase", Str("restoring_scene")}}));
  const CanonicalValue projected = receiver.liveness.ProjectCycle();
  EXPECT_TRUE(At(projected, "program_run_id").is_null());
  EXPECT_TRUE(At(projected, "cycle_claim_generation").is_null());
  EXPECT_TRUE(At(projected, "accepted_reset").is_null());
}

TEST(EngineLiveness, TheProjectionCarriesTheCycleOwnersClaimEvidenceAndReset) {
  Receiver receiver;
  // A terminal cycle without its evidence is refused, never made up.
  receiver.state.SetFrame(
      Frame({{"state", Str("terminal_awaiting_reset")}, {"program_run_id", Num(4)}}));
  EXPECT_TRUE(receiver.Send(Probe()).is_null());
  const std::string named = "sha256:" + std::string(64U, 'd');
  receiver.state.SetFrame(Frame({{"state", Str("terminal_awaiting_reset")},
                                 {"program_run_id", Num(4)},
                                 {"cycle_claim_generation", Num(11)},
                                 {"terminal_or_settlement_reference", Str(named)}}));
  CanonicalValue projected = receiver.liveness.ProjectCycle();
  EXPECT_EQ(At(projected, "terminal_or_settlement_reference"), Str(named));
  EXPECT_EQ(At(projected, "cycle_claim_generation"), Num(11));
  // A claim without its run number is malformed.
  receiver.state.SetFrame(Frame({{"state", Str("starting")}, {"cycle_claim_generation", Num(3)}}));
  EXPECT_TRUE(receiver.Send(Probe()).is_null());
  // An idle Reset's accepted context (liveness.py
  // `private_heartbeat_reports_selected_idle_reset_without_fictitious_run`).
  const CanonicalValue context(Object{{"request_key", Str(std::string(31U, '0') + "1")},
                                      {"request_payload_digest", Str("sha256:" + std::string(64U, 'a'))},
                                      {"reload_initial_scene", CanonicalValue(true)},
                                      {"reset_robot_position", CanonicalValue(false)},
                                      {"reset_claim_generation", CanonicalValue()}});
  receiver.state.SetFrame(Frame({{"state", Str("resetting")}, {"accepted_reset", context}}));
  projected = receiver.liveness.ProjectCycle();
  EXPECT_TRUE(At(projected, "program_run_id").is_null());
  EXPECT_EQ(At(projected, "accepted_reset"), context);
  receiver.state.SetFrame(Frame({{"accepted_reset", context}}));
  EXPECT_TRUE(receiver.Send(Probe()).is_null());  // No current Reset.
}

// --- The engine's fault (OD-411 R19). ---

TEST(EngineLiveness, AnInternalErrorFencesEveryCommandAndIsTheLivenessFaultForGood) {
  Receiver receiver;
  receiver.Send(Heartbeat());
  receiver.liveness.LatchInternalError("std::logic_error: a tick failed");
  const auto refusal = receiver.liveness.Refusal();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code, "program_engine_internal_error");
  const CanonicalValue ack = receiver.Send(Heartbeat(2));
  EXPECT_EQ(At(ack, "command_fenced"), CanonicalValue(true));
  EXPECT_EQ(At(At(ack, "runner_fault"), "code"), Str("program_engine_internal_error"));
  EXPECT_TRUE(content_identity::is_sha256_digest(At(ack, "fault_reference").as_string()));
  // Never cleared, never replaced by a publication fault.
  EXPECT_FALSE(receiver.liveness.LatchPublicationFault("late").has_value());
  EXPECT_FALSE(receiver.liveness.ClearPublicationFault(At(ack, "fault_reference").as_string()));
  EXPECT_TRUE(receiver.liveness.Refusal().has_value());
  // A message that is not NFC text is replaced, not passed on.
  Receiver other;
  other.liveness.LatchInternalError(std::string("\xff\xfe", 2U));
  EXPECT_EQ(At(At(CanonicalValue(other.liveness.Status()), "runner_fault"), "message"),
            Str("the Program engine failed with an internal error"));
}

TEST(EngineLiveness, APublicationFaultClearsOnlyByItsReference) {
  Receiver receiver;
  receiver.Send(Heartbeat());
  const auto latched = receiver.liveness.LatchPublicationFault("source lost");
  ASSERT_TRUE(latched.has_value());
  const std::string reference =
      At(CanonicalValue(receiver.liveness.Status()), "fault_reference").as_string();
  EXPECT_EQ(*latched, reference);
  EXPECT_FALSE(receiver.liveness.ClearPublicationFault("sha256:" + std::string(64U, '0')));
  EXPECT_TRUE(receiver.liveness.ClearPublicationFault(reference));
  EXPECT_FALSE(receiver.liveness.Refusal().has_value());
}

TEST(EngineLiveness, WithoutTheLivenessSocketOnlyTheFaultFences) {
  Receiver receiver(false);
  EXPECT_FALSE(receiver.liveness.Refusal().has_value());
  receiver.liveness.LatchInternalError("failed");
  EXPECT_TRUE(receiver.liveness.Refusal().has_value());
}

// --- DL-31: a quiet Manager fences and stops nothing. ---

TEST(EngineLiveness, AQuietManagerFencesNothingOnceReconciled) {
  // No clock is given to the receiver at all: nothing here can expire.
  Receiver receiver;
  receiver.Send(Heartbeat());
  for (int i = 0; i < 1000; ++i)
    EXPECT_FALSE(receiver.liveness.Refusal().has_value());
}

// --- OD-418 (3): the progress a silent engine is detected from. ---

TEST(EngineLiveness, EveryAnswerCarriesTheLoopsProgressAndWhetherWorkIsPending) {
  Receiver receiver;
  CanonicalValue progress = At(receiver.Send(Probe()), "engine_progress");
  EXPECT_EQ(At(progress, "counter"), Num(0));
  EXPECT_EQ(At(progress, "work_pending"), CanonicalValue(false));
  receiver.progress.turns.store(41U);
  receiver.progress.signalled.store(true);
  progress = At(receiver.Send(Heartbeat()), "engine_progress");
  EXPECT_EQ(At(progress, "counter"), Num(41));
  EXPECT_EQ(At(progress, "work_pending"), CanonicalValue(true));
  receiver.progress.signalled.store(false);
  receiver.progress.in_turn.store(true);  // A turn that does not end.
  EXPECT_EQ(At(At(receiver.Send(Probe()), "engine_progress"), "work_pending"),
            CanonicalValue(true));
}

/// A waiter whose Signal marks progress; its Wait ends the drive after
/// `waits` waits.
class StoppingWaiter final : public LoopWaiter {
 public:
  StoppingWaiter(std::atomic<bool> &stop, const int waits) : stop_(stop), left_(waits) {}
  void Signal() noexcept override {}
  void Wait(std::optional<Nanoseconds>) override {
    ++waits;
    if (--left_ <= 0)
      stop_.store(true);
  }
  int waits{0};

 private:
  std::atomic<bool> &stop_;
  int left_;
};

class ThrowingClient final : public LoopClient {
 public:
  void OnOperatorCommand(OperatorCommand) override {}
  void OnTurnEnd() override {
    if (++turns == throw_at)
      throw std::logic_error("a turn failed");
  }
  int turns{0};
  int throw_at{3};
};

TEST(DriveLoop, TurnsAreCountedAndAPostIsPendingWorkUntilItsTurn) {
  FakeClock clock;
  CountingWaiter inner;
  LoopProgress progress;
  ProgressWaiter waiter(inner, progress);
  EngineInbox inbox(clock, waiter);
  RecordingLog log;
  EventLoop loop(clock, inbox, log);
  ThrowingClient client;
  client.throw_at = -1;
  loop.SetClient(client);
  inbox.PostOperatorCommand(OperatorCommand{});
  EXPECT_TRUE(progress.work_pending());
  std::atomic<bool> stop{false};
  StoppingWaiter stopping(stop, 3);
  ProgressWaiter driven(stopping, progress);
  DriveLoop(loop, driven, progress, stop, [](std::string) { FAIL(); });
  EXPECT_EQ(progress.turns.load(), 3U);
  EXPECT_FALSE(progress.work_pending());
}

TEST(DriveLoop, AnExceptionOutOfATurnIsTheInternalErrorOnceAndTheLoopTurnsNoMore) {
  FakeClock clock;
  CountingWaiter inner;
  LoopProgress progress;
  ProgressWaiter waiter(inner, progress);
  EngineInbox inbox(clock, waiter);
  RecordingLog log;
  EventLoop loop(clock, inbox, log);
  ThrowingClient client;
  loop.SetClient(client);
  std::atomic<bool> stop{false};
  StoppingWaiter stopping(stop, 10);
  std::vector<std::string> errors;
  DriveLoop(loop, stopping, progress, stop,
            [&errors](std::string message) { errors.push_back(std::move(message)); });
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_EQ(errors.front(), "a turn failed");
  // Three turns, the third of which failed; then only waits.
  EXPECT_EQ(client.turns, 3);
  EXPECT_EQ(progress.turns.load(), 3U);
  EXPECT_FALSE(progress.in_turn.load());
}

}  // namespace
}  // namespace manyforge::program_engine::test
