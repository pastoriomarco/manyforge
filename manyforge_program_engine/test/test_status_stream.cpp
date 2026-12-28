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
#include <variant>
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
      opened_classes.push_back(delta->event_class());
      ids_.clear();
      for (const auto *id : *opened->node_ids())
        ids_.push_back(id->str());
      Slot(cycle_, "run") = View(opened->run(), "P2RunStatus");
      Slot(cycle_, "runtime_controls") = View(opened->runtime_controls(), "P2RuntimeControlsProjection");
    } else if (const auto *changed = delta->run_as_changed()) {
      Changes(View(changed, "P2RunChanges").as_object());
    } else if (delta->run_as_closed() != nullptr) {
      ++closed_runs;
      closed_classes.push_back(delta->event_class());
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
  /// The classes of the deltas that opened and closed a run.
  std::vector<lk::P2EventClass> opened_classes;
  std::vector<lk::P2EventClass> closed_classes;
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
      Object details = ObjectOr(Slot(run, "node_io_write_details"));
      if (const auto *rows = Find(changes, "node_statuses"))
        for (const auto &row : rows->as_array()) {
          const std::string &id = Id(row.as_object());
          if (const auto *value = Find(row.as_object(), "io_write_details"))
            Slot(details, id) = *value;
          else
            std::erase_if(details, [&id](const auto &member) { return member.first == id; });
        }
      Slot(run, "node_io_write_details") = CanonicalValue(std::move(details));
      Object since = ObjectOr(Slot(run, "node_running_since_utc_ns"));
      Keyed(since, Find(changes, "running_since"), Find(changes, "running_since_removed"), "utc_ns");
      Slot(run, "node_running_since_utc_ns") = CanonicalValue(std::move(since));
      Object waits = ObjectOr(Slot(run, "node_wait_values"));
      Keyed(waits, Find(changes, "wait_values"), Find(changes, "wait_values_removed"), "value");
      Slot(run, "node_wait_values") = CanonicalValue(std::move(waits));
    }
    if (const CanonicalValue *look_ahead = Find(changes, "look_ahead"))
      Slot(run, "look_ahead") = *look_ahead;
    if (const CanonicalValue *marks = Find(changes, "motion_marks"))
      Slot(run, "motion_marks") = *marks;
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
  void OnLinkClosed(const LinkLost &lost) override { Audit().OnLinkClosed(lost); }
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
      changes.push_back(*change);
      // Held back for the window only what is presented as progress.
      if (*change == StatusChange::kProgress) {
        EXPECT_EQ(applier.classes.back(), lk::P2EventClass::node_progress);
      }
    }
    applier.Check(rig_.owner);
    EXPECT_FALSE(stream_.Prepare(rig_.owner).has_value()) << "a delta left a difference behind";
  }

  Applier applier;
  /// When each delta is sent (Prepare), in step with applier.classes.
  std::vector<StatusChange> changes;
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
    owner.Observed(*attempt, WaitObservation{.kind = WaitObservation::Kind::kKey,
                                             .key = "count",
                                             .value = IntegerValue(value),
                                             .component_id = std::nullopt,
                                             .operation = {}});
    rig.engine.Settle();
  };
  EXPECT_EQ(check.applier.opened_classes, std::vector<lk::P2EventClass>{lk::P2EventClass::critical});
  observe(1);
  ASSERT_FALSE(check.applier.classes.empty());
  EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::node_progress);
  EXPECT_EQ(check.changes.back(), StatusChange::kProgress);
  observe(2);
  EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::node_progress);
  EXPECT_EQ(check.changes.back(), StatusChange::kProgress);
  rig.Post(2U, "reset_cycle",
           test_fixtures::ResetCycleMembers("k-reset", {{"reset_stored_values", CanonicalValue(true)}}), "k-reset");
  EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
  EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::critical);
  EXPECT_EQ(check.changes.back(), StatusChange::kTransition);
  rig.ProgramEnd();
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(check.applier.closed_runs, 1);
  EXPECT_EQ(check.applier.closed_classes, std::vector<lk::P2EventClass>{lk::P2EventClass::critical});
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
  // The intervention (a hold, its offer): a transition, critical.
  EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::critical);
  EXPECT_EQ(check.changes.back(), StatusChange::kTransition);
  rig.Post(2U, "reset_cycle", test_fixtures::ResetCycleMembers("k-reset"), "k-reset");
  rig.ProgramEnd();
  rig.AnswerReleases();
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_GT(check.points, 5);
}

/// The Kernel's run scope of run 1 frozen at `frozen` ("halt", "none").
void Freeze(CycleRig &rig, const std::string &frozen) {
  const CanonicalValue none(CanonicalValue::Array{});
  rig.PostFact("run_scope", {{"program_run_id", IntegerValue(1)}},
               test_fixtures::L1FixtureValue(
                   "run_scope_settled",
                   {{"scope", CanonicalValue(Object{{"program_run_id", IntegerValue(1)},
                                                    {"hold_revision", IntegerValue(2)},
                                                    {"held_node_indices", none},
                                                    {"ready_node_indices", none},
                                                    {"program_held_nodes", none},
                                                    {"stopped_by", CanonicalValue()},
                                                    {"rule_id", CanonicalValue()}})},
                    {"program_run_hold", CanonicalValue(Object{{"program_run_id", IntegerValue(1)},
                                                               {"hold_revision", IntegerValue(2)},
                                                               {"frozen", Text(frozen)}})},
                    {"last_stop_event_id", CanonicalValue()},
                    {"stop_progress_sequence", IntegerValue(0)}}));
}

// OD-467 (f), 0.4.2's two classes: a node's routine result is sent at once
// (a transition of the read model) and presented as `node_progress` (the
// GUI coalesces it, engine_surface.cpp IsCriticalChange in 0.4.2); a Halt,
// its Resume and the Program Stop are critical, sent at once.
TEST(StatusStream, ANodesRoutineResultIsSentAtOnceAsNodeProgressAndHaltResumeStopAreCritical) {
  CycleRig rig;
  rig.starter.parallel_leaves = true;  // `a` waits for a command, `b` for 100 ms
  LeafScript timer = Waits(LeafScript::Kind::kWaitDeadline);
  timer.duration = 100 * kMillisecond;
  rig.engine.leaves.scripts["b"] = timer;
  WithClock(rig);
  StreamCheck check(rig);
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  EXPECT_EQ(check.applier.opened_classes, std::vector<lk::P2EventClass>{lk::P2EventClass::critical});
  const std::size_t before = check.applier.classes.size();
  rig.engine.AdvanceAndSettle(100 * kMillisecond);
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  ASSERT_GT(check.applier.classes.size(), before) << "b's success was not published";
  EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::node_progress);
  EXPECT_EQ(check.changes.back(), StatusChange::kTransition);
  const auto critical_at_once = [&check](const char *what) {
    ASSERT_FALSE(check.applier.classes.empty()) << what;
    EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::critical) << what;
    EXPECT_EQ(check.changes.back(), StatusChange::kTransition) << what;
  };
  Freeze(rig, "halt");
  critical_at_once("the Halt");
  Freeze(rig, "none");
  critical_at_once("the Resume");
  rig.ProgramEnd();
  critical_at_once("the Program Stop");
}

// W13, OD-470 (ao), A1: a committed value alone moves only the run's values
// revision: progress (within the window), presented as `node_progress`.
TEST(StatusStream, ACommittedValueAloneIsProgress) {
  ProgramValuesInput input;
  KeyDeclaration count;
  count.key = "count";
  count.type = "int64";
  count.access = KeyAccess::kReadWrite;
  input.keys = {count};
  auto compiled = ProgramValues::Compile(std::move(input));
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const ProgramValues>>(compiled));
  auto opened = ValueStore::Open(std::get<std::shared_ptr<const ProgramValues>>(std::move(compiled)), RunId{1},
                                 nullptr, {}, nullptr, nullptr);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ValueStore>>(opened));
  const std::unique_ptr<ValueStore> store = std::get<std::unique_ptr<ValueStore>>(std::move(opened));
  CycleRig rig;
  rig.starter.store = store.get();
  WithClock(rig);
  StreamCheck check(rig);
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  const std::size_t before = check.applier.classes.size();
  const std::uint64_t revision = store->revision();
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  origin.program_run_id = RunId{1};
  origin.request_key = std::string(32U, 'a');
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("count", IntegerValue(5), origin)));
  ASSERT_GT(store->revision(), revision);
  rig.engine.Settle();
  ASSERT_EQ(check.applier.classes.size(), before + 1U) << "the value's revision was not published once";
  EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::node_progress);
  EXPECT_EQ(check.changes.back(), StatusChange::kProgress);
}

// Maintainer, 2026-12-14 (as 0.4.2): runtime controls changed only by audit
// appends (the Mock lane's `program_node_mock_simulation` records; here the
// owner's public `program_runtime_controls_reset` record stands for any) are
// progress, presented as `node_progress`; with a transition in the same
// delta they travel critical, at once.
TEST(StatusStream, AnAuditAppendAloneIsProgressAndWithATransitionCritical) {
  // `alone`: the append is the publication point's only change; else a Halt
  // follows it before the next point, in the same delta.
  for (const bool alone : {true, false}) {
    CycleRig rig;
    WithClock(rig);
    StreamCheck check(rig);
    rig.Start();
    ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
    const std::size_t before = check.applier.classes.size();
    const Object before_controls = Member(FrameOf(rig.owner), "runtime_controls").as_object();
    rig.owner.run_owner()->MarkReset(std::string(32U, 'b'), Text("operator"));
    if (alone) {
      rig.engine.Settle();
      ASSERT_EQ(check.applier.classes.size(), before + 1U) << "the audit append was not published once";
      EXPECT_NE(Member(FrameOf(rig.owner), "runtime_controls").as_object(), before_controls);
      EXPECT_EQ(check.applier.classes.back(), lk::P2EventClass::node_progress);
      EXPECT_EQ(check.changes.back(), StatusChange::kProgress);
    } else {
      Freeze(rig, "halt");
      ASSERT_GT(check.applier.classes.size(), before);
      EXPECT_EQ(check.applier.classes.at(before), lk::P2EventClass::critical);
      EXPECT_EQ(check.changes.at(before), StatusChange::kTransition);
    }
  }
}

// Retries share a node attempt. Both failures must reach the subscriber in
// one delta, with their own whole errors, and survive a fresh snapshot.
TEST(StatusStream, MoveWarningsCarryEachRetryAndWholeErrorInDeltasAndSnapshots) {
  CycleRig rig;
  rig.starter.capture = Capture(false);
  std::optional<NodeAttempt> attempt;
  LeafScript script = Waits(LeafScript::Kind::kWaitCommand);
  script.on_enter = [&attempt](const NodeAttempt &entered) { attempt = entered; };
  rig.engine.leaves.scripts["a"] = script;
  WithClock(rig);
  StreamCheck check(rig);
  rig.Start();
  ASSERT_TRUE(attempt.has_value());
  RunOwner &owner = *rig.owner.run_owner();
  const auto first = TypedError::Make("planning_failed", std::nullopt, {.external_text = std::string(1024U, 'x')});
  const auto second = TypedError::Make("ik_failed", ErrorReason::native_ik_no_solution);
  {
    flatbuffers::FlatBufferBuilder builder;
    const std::vector<std::string> names{"j1", "j2", "j3", "j4", "j5", "j6"};
    const std::vector<double> angles{0.0, -0.5, 0.75, 0.25, 1.0, -1.5};
    const auto joints = lk::CreateRejectedJointPositions(builder, builder.CreateVectorOfStrings(names),
                                                          builder.CreateVector(angles));
    const auto component = builder.CreateString("arm");
    lk::RejectedPoseBuilder pose(builder);
    pose.add_component_id(component);
    pose.add_joints(joints);
    builder.Finish(pose.Finish());
    owner.OnAutomaticRetry(*attempt, first, 1U, 2U,
                           flatbuffers::GetRoot<lk::RejectedPose>(builder.GetBufferPointer()));
  }
  owner.OnAutomaticRetry(*attempt, second, 2U, 2U);
  ASSERT_NO_FATAL_FAILURE(check.Point());

  const Object controls = Member(owner.RuntimeControlsObject(), "runtime_controls").as_object();
  const auto &audit = Member(controls, "audit").as_array();
  ASSERT_EQ(audit.size(), 2U);
  for (std::size_t i = 0U; i < audit.size(); ++i) {
    const auto &event = audit[i].as_object();
    EXPECT_EQ(Member(event, "kind"), Text("program_motion_failed"));
    EXPECT_EQ(Member(event, "node_instance_id"), Text("a"));
    EXPECT_EQ(Member(event, "node_attempt_id"), IntegerValue(static_cast<std::int64_t>(attempt->node_attempt_id)));
    EXPECT_TRUE(Member(event, "scene_resource_id").is_null());
    EXPECT_EQ(Member(event, "retry_number"), IntegerValue(static_cast<std::int64_t>(i + 1U)));
    EXPECT_EQ(Member(event, "retry_limit"), IntegerValue(2));
    EXPECT_EQ(Canonical(Member(event, "error")), Canonical(ErrorValue(i == 0U ? first : second)));
    if (i == 0U) {
      const auto &pose = Member(event, "rejected_pose").as_object();
      EXPECT_EQ(Member(pose, "component_id"), Text("arm"));
      const auto &joints = Member(pose, "joints").as_object();
      EXPECT_EQ(Member(joints, "joint_names").as_array().size(), 6U);
      EXPECT_EQ(Member(joints, "positions_rad").as_array().at(5U), CanonicalValue(-1.5));
    } else {
      EXPECT_EQ(Find(event, "rejected_pose"), nullptr);
    }
  }

  StatusStream late;
  Applier applier;
  ASSERT_NO_FATAL_FAILURE(applier.Apply(late.Snapshot(rig.owner)));
  applier.Check(rig.owner);
  EXPECT_FALSE(late.Prepare(rig.owner).has_value());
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
  ASSERT_NO_FATAL_FAILURE(applier.Apply(bytes));
  const auto *snapshot = lk::GetP2Frame(bytes.data())->message_as_snapshot();
  ASSERT_NE(snapshot, nullptr);
  EXPECT_EQ(snapshot->schema_version(), lk::P2ControlStateSchema::v7);
  ASSERT_NE(snapshot->program_cycle(), nullptr);
  const auto *run = snapshot->program_cycle()->run();
  ASSERT_NE(run, nullptr);
  EXPECT_EQ(run->schema_version(), lk::P2RunStatusSchema::v11);
  ASSERT_NE(run->motion_marks(), nullptr);
  EXPECT_EQ(run->motion_marks()->size(), 0U);
  applier.Check(rig.owner);
  EXPECT_EQ(late.sequence(), 1U);
  EXPECT_FALSE(late.Prepare(rig.owner).has_value());
}

// OD-510 (6) check (decision sheet round 4, C7): the cycle section is sized
// with the fixed per-row content guess (status_stream.cpp kRowContentBytes);
// a section past its reservation throws, which faults the engine
// (event_loop.cpp). A cycle failure whose outside text is at its capacity
// (`external_text`, link::kExternalTextBytes) fits its section: carried
// by the deltas and by a late subscriber's snapshot. The regression test for
// the sizing from the cell fact.
TEST(StatusStream, ACycleFailureWithItsFreeTextAtItsCapacityFitsItsSection) {
  CycleRig rig;
  StreamCheck check(rig);
  rig.StartToClaim();
  rig.AnswerHost("cell_admission_acquire", rig.StartClaim());
  rig.AnswerManager(CycleRig::Applied());
  const std::string text(lk::kExternalTextBytes, 'm');
  // The host's refusal of `open_run`, its text the error's outside text (C19).
  rig.RefuseHost("open_run", "program_run_open_refused", {}, text);
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  // The cycle's failure is the start's typed error, the host's refusal whole
  // as its cause (cycle_owner.cpp StartedThenFailed): the text at its
  // capacity travelled with that cause, and the deltas carried it
  // (StreamCheck compared them with the frame).
  const Object frame = rig.owner.Frame().program_cycle.as_object();
  ASSERT_TRUE(Member(frame, "failure").is_object());
  const CanonicalValue &failure = Member(frame, "failure");
  EXPECT_EQ(Member(failure.as_object(), "code"), Text("program_run_started_then_failed"));
  EXPECT_EQ(Find(failure.as_object(), "reason"), nullptr);  // the start's own failure has none
  const CanonicalValue &details = Member(failure.as_object(), "details");
  ASSERT_TRUE(details.is_object());
  EXPECT_EQ(Member(details.as_object(), "needs_reset"), Flag(true));
  const CanonicalValue &cause = Member(failure.as_object(), "cause");
  ASSERT_TRUE(cause.is_object());
  EXPECT_EQ(Member(cause.as_object(), "code"), Text("program_run_open_refused"));
  const CanonicalValue &external = Member(cause.as_object(), "external_text");
  ASSERT_TRUE(external.is_object());
  const CanonicalValue &words = Member(external.as_object(), "text");
  ASSERT_TRUE(words.is_string());
  EXPECT_EQ(words.as_string().size(), lk::kExternalTextBytes);
  EXPECT_EQ(Member(external.as_object(), "cut"), Flag(false));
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
