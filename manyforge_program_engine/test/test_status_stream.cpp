// P2's engine side (OD-470 (f), (w); policy rule 5): at every publication
// point (each turn end after which the loop goes idle, and each accepted
// command's reply), the snapshot taken on connect with every delta since
// applied in order equals today's Frame().program_cycle, member for member,
// and the Kernel facts of the same instant equal KernelCycleStatus. The
// deltas are applied here as the Manager applies them (a test-side applier
// over the canonical-JSON view, manyforge_link_schema/test/json_view.hpp).
// Known schema gap (reported for S0b): P2CycleError carries no
// `failed_phase`; it is left out of the comparison.

#include "cycle_rig_support.hpp"
#include "json_view.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_link_schema/p2_generated.h"
#include "manyforge_program_engine/status_stream.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace jv = ::manyforge::link::json_view;
namespace lk = ::manyforge::link;

[[nodiscard]] CanonicalValue View(const void *table, const char *name) {
  return jv::ToJson(static_cast<const flatbuffers::Table *>(table), jv::TableIndex(name));
}

[[nodiscard]] const CanonicalValue *Find(const Object &object, const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return &value;
  return nullptr;
}
/// The member, added as null when absent.
CanonicalValue &Slot(Object &object, const std::string_view name) {
  for (auto &[key, value] : object)
    if (key == name)
      return value;
  object.emplace_back(std::string(name), CanonicalValue());
  return object.back().second;
}
CanonicalValue Take(Object &object, const std::string_view name) {
  CanonicalValue taken;
  if (const CanonicalValue *value = Find(object, name))
    taken = *value;
  std::erase_if(object, [name](const auto &member) { return member.first == name; });
  return taken;
}
void Merge(Object &into, const Object &members) {
  for (const auto &[name, value] : members)
    Slot(into, name) = value;
}
[[nodiscard]] Object ObjectOr(const CanonicalValue &value) { return value.is_object() ? value.as_object() : Object{}; }
[[nodiscard]] std::string Canonical(const CanonicalValue &value) { return content_identity::canonical_json(value); }

/// The Manager's side, in JSON: the snapshot's `program_cycle`, then each
/// delta applied as p2.fbs says.
class Applier {
 public:
  void Apply(const std::span<const std::uint8_t> bytes) {
    flatbuffers::Verifier verifier(bytes.data(), bytes.size());
    ASSERT_TRUE(lk::VerifyP2FrameBuffer(verifier)) << "the message does not verify";
    const lk::P2Frame *frame = lk::GetP2Frame(bytes.data());
    if (const auto *snapshot = frame->message_as_snapshot()) {
      EXPECT_EQ(snapshot->sequence(), 1U);
      sequence_ = 1U;
      cycle_ = View(snapshot->program_cycle(), "P2ProgramCycle").as_object();
      ids_.clear();
      if (snapshot->node_ids() != nullptr)
        for (const auto *id : *snapshot->node_ids())
          ids_.push_back(id->str());
      EXPECT_EQ(snapshot->node_ids() != nullptr, Slot(cycle_, "run").is_object());
      return;
    }
    const auto *delta = frame->message_as_delta();
    ASSERT_NE(delta, nullptr) << "neither a snapshot nor a delta";
    EXPECT_EQ(delta->sequence(), sequence_ + 1U) << "M10: one more than the previous message";
    sequence_ = delta->sequence();
    classes.push_back(delta->event_class());
    if (delta->cycle() != nullptr) {
      // p2.fbs P2CycleScalars: a delta replaces the scalars whole (an
      // omittable member it leaves out, `accepted_reset`,
      // `claimed_program_run_id`, is gone).
      const auto &scalars = link::schema_json::TableAt(link::schema_json::TableIndex("P2CycleScalars"));
      for (std::size_t at = 0; at < scalars.count; ++at)
        static_cast<void>(Take(cycle_, scalars.fields[at].json));
      Merge(cycle_, View(delta->cycle(), "P2CycleScalars").as_object());
    }
    if (const auto *opened = delta->run_as_opened()) {
      ++opened_runs;
      ids_.clear();
      for (const auto *id : *opened->node_ids())
        ids_.push_back(id->str());
      Slot(cycle_, "run") = View(opened->run(), "P2RunStatus");
      Slot(cycle_, "runtime_controls") = View(opened->runtime_controls(), "P2RuntimeControlsProjection");
    } else if (const auto *changed = delta->run_as_changed()) {
      Changes(View(changed, "P2RunChanges").as_object());
    } else if (delta->run_as_closed() != nullptr) {
      ++closed_runs;
      Slot(cycle_, "run") = CanonicalValue();
      Slot(cycle_, "runtime_controls") = CanonicalValue();
    }
    Copies();
  }

  /// Equals today's frame (and its Kernel facts) now.
  void Check(const CycleOwner &owner) {
    const CycleFrame frame = owner.Frame();
    Object expected = frame.program_cycle.as_object();
    // Schema gap (S0b): P2CycleError has no `failed_phase`.
    if (Slot(expected, "failure").is_object()) {
      Object failure = Slot(expected, "failure").as_object();
      static_cast<void>(Take(failure, "failed_phase"));
      Slot(expected, "failure") = CanonicalValue(std::move(failure));
    }
    Object got = cycle_;
    const CanonicalValue accepted = Take(got, "accepted_reset");
    const CanonicalValue claimed = Take(got, "claimed_program_run_id");
    EXPECT_EQ(Canonical(CanonicalValue(got)), Canonical(CanonicalValue(expected)))
        << "snapshot + deltas differ from Frame().program_cycle";
    EXPECT_EQ(Canonical(accepted), Canonical(Member(frame.kernel_cycle_status, "accepted_reset")));
    EXPECT_EQ(Canonical(claimed), Canonical(Member(frame.kernel_cycle_status, "program_run_id")));
  }

  std::vector<lk::P2EventClass> classes;
  int opened_runs{0};
  int closed_runs{0};

 private:
  [[nodiscard]] const std::string &Id(const Object &entry) const {
    return ids_.at(static_cast<std::size_t>(Find(entry, "node")->as_number()));
  }
  /// Sets each entry's member `value_name` under its node id, then removes
  /// the listed ranks.
  void Keyed(Object &map, const CanonicalValue *set, const CanonicalValue *removed, const char *value_name) const {
    if (set != nullptr)
      for (const auto &item : set->as_array())
        Slot(map, Id(item.as_object())) = *Find(item.as_object(), value_name);
    if (removed != nullptr)
      for (const auto &rank : removed->as_array()) {
        const std::string &id = ids_.at(static_cast<std::size_t>(rank.as_number()));
        std::erase_if(map, [&id](const auto &member) { return member.first == id; });
      }
  }
  void Changes(const Object &changes) {
    Object run = ObjectOr(Slot(cycle_, "run"));
    Object projection = ObjectOr(Slot(cycle_, "runtime_controls"));
    Object controls = ObjectOr(Slot(projection, "runtime_controls"));
    if (const CanonicalValue *scalars = Find(changes, "scalars"))
      Merge(run, scalars->as_object());
    if (const CanonicalValue *outcome = Find(changes, "outcome"))
      Merge(run, outcome->as_object());
    {
      Object statuses = ObjectOr(Slot(run, "node_statuses"));
      Keyed(statuses, Find(changes, "node_statuses"), nullptr, "status");
      Slot(run, "node_statuses") = CanonicalValue(std::move(statuses));
      Object since = ObjectOr(Slot(run, "node_running_since_utc_ns"));
      Keyed(since, Find(changes, "running_since"), Find(changes, "running_since_removed"), "utc_ns");
      Slot(run, "node_running_since_utc_ns") = CanonicalValue(std::move(since));
      Object waits = ObjectOr(Slot(run, "node_wait_values"));
      Keyed(waits, Find(changes, "wait_values"), Find(changes, "wait_values_removed"), "value");
      Slot(run, "node_wait_values") = CanonicalValue(std::move(waits));
    }
    if (const CanonicalValue *look_ahead = Find(changes, "look_ahead"))
      Slot(run, "look_ahead") = *look_ahead;
    if (const CanonicalValue *revision = Find(changes, "runtime_control_revision"))
      Slot(controls, "runtime_control_revision") = *revision;
    {
      Object retries = ObjectOr(Slot(controls, "retry_counts"));
      Keyed(retries, Find(changes, "retry_counts"), nullptr, "count");
      Slot(controls, "retry_counts") = CanonicalValue(std::move(retries));
    }
    if (const CanonicalValue *appended = Find(changes, "audit_appended")) {
      CanonicalValue::Array audit = Slot(controls, "audit").is_array() ? Slot(controls, "audit").as_array()
                                                                      : CanonicalValue::Array{};
      for (const auto &event : appended->as_array())
        audit.push_back(event);
      while (audit.size() > 256U)
        audit.erase(audit.begin());
      Slot(controls, "audit") = CanonicalValue(std::move(audit));
    }
    if (const CanonicalValue *offers = Find(changes, "offers"))
      Merge(projection, offers->as_object());
    if (const CanonicalValue *selections = Find(changes, "execution_selections"))
      Slot(projection, "execution_selections") = *selections;
    Slot(projection, "runtime_controls") = CanonicalValue(std::move(controls));
    Slot(cycle_, "run") = CanonicalValue(std::move(run));
    Slot(cycle_, "runtime_controls") = CanonicalValue(std::move(projection));
  }
  /// The five copies (CO:2331-2343) and the projection's run revision.
  void Copies() {
    if (!Slot(cycle_, "run").is_object()) {
      for (const char *copy : {"run_revision", "node_status_revision", "runtime_control_revision", "recovery_offer",
                               "run_end", "runtime_controls"})
        Slot(cycle_, copy) = CanonicalValue();
      return;
    }
    Object run = Slot(cycle_, "run").as_object();
    Object projection = Slot(cycle_, "runtime_controls").as_object();
    Slot(projection, "run_revision") = Slot(run, "run_revision");
    Slot(cycle_, "run_revision") = Slot(run, "run_revision");
    Slot(cycle_, "node_status_revision") = Slot(run, "node_status_revision");
    Slot(cycle_, "run_end") = Slot(run, "run_end");
    Slot(cycle_, "recovery_offer") = Slot(projection, "recovery_offer");
    const CanonicalValue &controls = Slot(projection, "runtime_controls");
    const CanonicalValue *revision =
        controls.is_object() ? Find(controls.as_object(), "runtime_control_revision") : nullptr;
    Slot(cycle_, "runtime_control_revision") = revision != nullptr ? *revision : CanonicalValue();
    Slot(cycle_, "runtime_controls") = CanonicalValue(std::move(projection));
  }

  Object cycle_;
  std::vector<std::string> ids_;
  std::uint64_t sequence_{0U};
};

/// Stands between the loop and the rig's frame audit: at each publication
/// point it encodes what differs, applies it, and compares with Frame().
class StreamCheck final : public LoopClient {
 public:
  explicit StreamCheck(CycleRig &rig) : rig_(rig) {
    rig_.engine.loop.SetClient(*this);
    rig_.replies.on_accepted = [this](std::uint64_t, const Object &) { Point(); };
    const auto bytes = stream_.Snapshot(rig_.owner);
    EXPECT_FALSE(bytes.empty());
    applier.Apply(bytes);
    applier.Check(rig_.owner);
  }
  ~StreamCheck() override { rig_.replies.on_accepted = nullptr; }
  StreamCheck(const StreamCheck &) = delete;
  StreamCheck &operator=(const StreamCheck &) = delete;

  void OnOperatorCommand(OperatorCommand command) override { Audit().OnOperatorCommand(std::move(command)); }
  void OnUnroutedRunFact(const RunId run, const LinkFrame &fact) override {
    Audit().OnUnroutedRunFact(run, fact);
  }
  void OnGlobalFact(const LinkFrame &fact) override { Audit().OnGlobalFact(fact); }
  void OnLinkClosed(const LinkId link) override { Audit().OnLinkClosed(link); }
  void OnTurnEnd() override {
    Audit().OnTurnEnd();
    if (!rig_.engine.loop.RunReady())
      Point();
  }
  [[nodiscard]] std::optional<Nanoseconds> Deadline() const override { return rig_.audit.Deadline(); }

  /// One publication point.
  void Point() {
    ++points;
    if (const auto change = stream_.Prepare(rig_.owner)) {
      const auto bytes = stream_.Encode();
      ASSERT_FALSE(bytes.empty());
      applier.Apply(bytes);
      ASSERT_FALSE(applier.classes.empty());
      EXPECT_EQ(applier.classes.back(), *change);
    }
    applier.Check(rig_.owner);
    EXPECT_FALSE(stream_.Prepare(rig_.owner).has_value()) << "a delta left a difference behind";
  }

  Applier applier;
  int points{0};

 private:
  LoopClient &Audit() { return rig_.audit; }
  CycleRig &rig_;
  StatusStream stream_;
};

/// A complete `manyforge.program_run_capture.v3` (the run status carries it).
[[nodiscard]] Object Capture(const bool intervention) {
  const Object recovery{{"allow_intervention", CanonicalValue(intervention)}, {"max_retries", IntegerValue(0)}};
  const Object policy{{"instance_id", Text("a")},
                      {"operator_stop_policy", Text("hold")},
                      {"recovery_policy", CanonicalValue(recovery)}};
  const Object owner{{"application_start_id", Text("0123456789abcdef")}, {"role", Text("program_runner")}};
  return {{"schema_version", Text("manyforge.program_run_capture.v3")},
          {"program_run_id", IntegerValue(1)},
          {"applied_record_digest", Text("sha256:applied")},
          {"scenario_id", Text("s")},
          {"source_document_digest", Text("sha256:doc")},
          {"program_revision", Text("p1")},
          {"program_binding_id", Text("binding")},
          {"retained_bundle_id", Text("bundle")},
          {"graph_revision", Text("graph")},
          {"node_environment_digest", Text("sha256:environment")},
          {"node_policies", CanonicalValue(CanonicalValue::Array{CanonicalValue(policy)})},
          {"node_policy_digest", Text("sha256:policies")},
          {"owner_identities", CanonicalValue(CanonicalValue::Array{CanonicalValue(owner)})}};
}

void WithClock(CycleRig &rig) {
  auto utc = std::make_shared<std::int64_t>(1'700'000'000'000'000'000);
  rig.starter.utc = [utc] { return *utc += 1; };
}

// Start and run (node statuses, running-since), progress of a wait (the
// progress class), a Reset (its options, accepted Reset, phases), the run's
// end (stopped) and its closing.
TEST(StatusStream, ARunFromStartToResetIsCarriedBySnapshotAndDeltas) {
  CycleRig rig;
  rig.starter.capture = Capture(false);
  // The leaf's attempt as the run gave it (with its image index, by which
  // the run owner finds the node, C6).
  std::optional<NodeAttempt> attempt;
  LeafScript script = Waits(LeafScript::Kind::kWaitCommand);
  script.on_enter = [&attempt](const NodeAttempt &entered) { attempt = entered; };
  rig.engine.leaves.scripts["a"] = script;
  WithClock(rig);
  StreamCheck check(rig);
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  ASSERT_TRUE(attempt.has_value());
  EXPECT_EQ(check.applier.opened_runs, 1);
  RunOwner &owner = *rig.owner.run_owner();
  const auto observe = [&](const std::int64_t value) {
    owner.Observed(*attempt,
                   {{"kind", Text("key")}, {"key", Text("count")}, {"value", IntegerValue(value)}});
    rig.engine.Settle();
  };
  observe(1);
  ASSERT_FALSE(check.applier.classes.empty());
  EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::node_progress);
  observe(2);
  EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::node_progress);
  rig.Post(2U, "reset_cycle",
           test_fixtures::ResetCycleMembers("k-reset", {{"reset_stored_values", CanonicalValue(true)}}), "k-reset");
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::critical);
  rig.ProgramEnd();
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(check.applier.closed_runs, 1);
  EXPECT_GT(check.points, 5);
}

// A failure pause: the hold's offer (focused and in `recovery_offers`), the
// operation failure, the selections held, the audit; then its Reset.
TEST(StatusStream, AFailurePauseItsOfferAndItsResetAreCarried) {
  CycleRig rig;
  rig.starter.capture = Capture(true);
  rig.starter.policy = RecoveryPolicy::kPauseForOperator;
  rig.starter.groups = {{"a", {"arm"}}};
  LeafScript script;
  script.kind = LeafScript::Kind::kWaitRequest;
  rig.engine.leaves.scripts["a"] = script;
  WithClock(rig);
  StreamCheck check(rig);
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  ASSERT_NE(rig.Last("clear_outside_change"), nullptr);
  rig.FailOperations({rig.Last("clear_outside_change")->request_id});
  EXPECT_TRUE(Member(FrameOf(rig.owner), "recovery_offer").is_object()) << "the pause shows no offer";
  rig.Post(2U, "reset_cycle", test_fixtures::ResetCycleMembers("k-reset"), "k-reset");
  rig.ProgramEnd();
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_GT(check.points, 5);
}

// A subscriber that connects while a run goes on gets it in its snapshot
// (sequence 1), equal to the frame.
TEST(StatusStream, ALateSubscribersSnapshotCarriesTheRunningRun) {
  CycleRig rig;
  rig.starter.capture = Capture(false);
  WithClock(rig);
  StreamCheck check(rig);
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  StatusStream late;
  Applier applier;
  const auto bytes = late.Snapshot(rig.owner);
  ASSERT_FALSE(bytes.empty());
  applier.Apply(bytes);
  applier.Check(rig.owner);
  EXPECT_EQ(late.sequence(), 1U);
  EXPECT_FALSE(late.Prepare(rig.owner).has_value());
}

// OD-510 (6) check (decision sheet round 4, C7): the cycle section is sized
// with the fixed per-row content guess (status_stream.cpp kRowContentBytes);
// a section past its reservation throws, which faults the engine
// (event_loop.cpp). A cycle failure whose free text is at its capacity
// (`message`, TextCapacity::message, 1 KiB) fits its section: carried
// by the deltas and by a late subscriber's snapshot. The regression test for
// the sizing from the cell fact.
TEST(StatusStream, ACycleFailureWithItsFreeTextAtItsCapacityFitsItsSection) {
  CycleRig rig;
  StreamCheck check(rig);
  rig.StartToClaim();
  rig.AnswerHost("cell_admission_acquire", rig.StartClaim());
  rig.AnswerManager(CycleRig::Applied());
  const std::string text(static_cast<std::size_t>(lk::TextCapacity::message), 'm');
  rig.RefuseHost("open_run", "program_run_open_refused", {}, text);
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  // The cycle's failure (the start's, the host's text after the engine's
  // words) carries a message at its capacity; the deltas carried it
  // (StreamCheck compared them with the frame).
  const Object frame = rig.owner.Frame().program_cycle.as_object();
  ASSERT_TRUE(Member(frame, "failure").is_object());
  const CanonicalValue &message = Member(Member(frame, "failure").as_object(), "message");
  ASSERT_TRUE(message.is_string());
  EXPECT_EQ(message.as_string().size(), text.size());
  StatusStream late;
  Applier applier;
  std::span<const std::uint8_t> bytes;
  ASSERT_NO_THROW(bytes = late.Snapshot(rig.owner));
  ASSERT_FALSE(bytes.empty());
  applier.Apply(bytes);
  applier.Check(rig.owner);
}

}  // namespace
}  // namespace manyforge::program_engine::test
