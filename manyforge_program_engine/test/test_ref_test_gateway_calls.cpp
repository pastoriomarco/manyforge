// S2.8: reference tests of manyforge_program_runner/tests/test_gateway_calls.py
// (PHASE0-TEST-INVENTORY.md, area "Request sending"), the engine's half. The
// runner's cell admission client and Kernel client over the core's gateway
// are replaced by the engine's requests on its kept link to the execution
// host (D10): what stays is what the engine accepts as an answer and that a
// refusal keeps its code. The host half (how the request reaches today's
// Kernel command) is manyforge_roboplan/test/test_ref_test_gateway_calls.cpp.
// The cycle rig is test_cycle_owner.cpp's, cut to the run start's claim.
// No sleep: a fake clock.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"

#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"

#include <mutex>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

class Replies final : public CommandReplies {
 public:
  void Accepted(const std::uint64_t reply, Object row) override { accepted.emplace_back(reply, std::move(row)); }
  void Refused(const std::uint64_t reply, TypedError refusal) override {
    refused.emplace_back(reply, std::move(refusal));
  }
  void Answered(const std::uint64_t reply, CanonicalValue value) override {
    answered.emplace_back(reply, std::move(value));
  }
  std::vector<std::pair<std::uint64_t, Object>> accepted;
  std::vector<std::pair<std::uint64_t, TypedError>> refused;
  std::vector<std::pair<std::uint64_t, CanonicalValue>> answered;
};

class Frames final : public StatusSink {
 public:
  void Update(Frame) override {}
  void Send(Frame frame) override { frames.push_back(frame->program_cycle.as_object()); }
  std::vector<Object> frames;
};

class MemoryJournal final : public JournalFile {
 public:
  bool Apply(const JournalCommit &commit) override {
    const std::lock_guard lock(mutex);
    commits.push_back(commit);
    return true;
  }
  bool MarkRecordsLost() override { return true; }
  std::mutex mutex;
  std::vector<JournalCommit> commits;
};

class Starter final : public RunStarter {
 public:
  explicit Starter(Engine &engine) : engine_(engine) {}
  std::variant<Described, TypedError> Describe(RunId, const Object &, const Object &, const Object &) override {
    Described described;
    described.owner.node_ids = {"a"};
    OwnedLeaf leaf;
    leaf.node_id = "test.wait";
    described.owner.leaves = {{"a", leaf}};
    return described;
  }
  std::variant<RunSetup, TypedError> Build(RunId, RunOwner &, RunnerKeyMinter &) override {
    RunSetup setup;
    setup.root = Leaf("a");
    setup.leaves = &engine_.leaves;
    return setup;
  }
  std::optional<TypedError> ResetStoredValues(RunId, const Object &) override { return std::nullopt; }
  std::optional<TypedError> ReconcileStoredValues(const Object &) override { return std::nullopt; }
  void Release(RunId) override {}
  std::variant<CanonicalValue, TypedError> NodeAvailability(const Object &, const Object &,
                                                            const std::optional<Object> &) override {
    return CanonicalValue(Object{{"nodes", CanonicalValue(Object{})}});
  }

 private:
  Engine &engine_;
};

class NoScene final : public SceneTargetSource {
 public:
  std::variant<SceneTarget, TypedError> FromApplied(const Object &) override {
    SceneTarget target;
    target.capture = SceneCapture{"sha256:applied", CanonicalValue("p1"), "binding", "bundle", "graph"};
    return target;
  }
};

struct CycleRig {
  CycleRig()
      : requests(engine.loop), starter(engine), journal(file, engine.log),
        owner(engine.clock, engine.loop, requests, starter, replies, frames, journal, scenes) {
    engine.loop.AttachLink(LinkId::kManager, manager);
    engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitCommand);
    engine.PostFact(std::string(el::kFactCell), {},
                    {{"admission_generation", IntegerValue(41)}, {"authoring_allowed", CanonicalValue(true)}});
    engine.Settle();
  }
  ~CycleRig() { journal.Close(); }

  void Post(const std::uint64_t reply, const std::string &kind, Object members, std::string key) {
    OperatorCommand command;
    command.reply_id = reply;
    command.kind = kind;
    command.request_key = std::move(key);
    command.members = std::move(members);
    engine.inbox.PostOperatorCommand(std::move(command));
    engine.Settle();
  }
  [[nodiscard]] const el::Request *Last(const std::string &command) const {
    const el::Request *found = nullptr;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found = &request;
    return found;
  }
  [[nodiscard]] static Object Applied() {
    return {{"read", Text("applied_selection")},
            {"value", CanonicalValue(Object{{"source", CanonicalValue(Object{{"record_digest", Text("sha256:applied")}})},
                                            {"scenario_id", Text("s")},
                                            {"source_document_digest", Text("sha256:doc")},
                                            {"program_revision", Text("p1")},
                                            {"program_binding_id", Text("binding")},
                                            {"retained_bundle_id", Text("bundle")}})}};
  }
  void AnswerManager(Object value) {
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = manager.sent.back().request_id;
    result.outcome = std::move(value);
    engine.inbox.PostFrame(LinkId::kManager, result);
    engine.Settle();
  }
  void AnswerHost(const std::string &command, Object value) {
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = Last(command)->request_id;
    result.outcome = std::move(value);
    engine.inbox.PostFrame(LinkId::kExecutionHost, result);
    engine.Settle();
  }
  /// R13 up to the claim (test_cycle_owner.cpp `StartToClaim`).
  void StartToClaim() {
    Post(1U, "start_run",
         {{"request_key", Text("k-start")}, {"expected_applied_record_digest", Text("sha256:applied")},
          {"scenario_id", Text("s")}, {"source_document_digest", Text("sha256:doc")},
          {"draft_program_revision", Text("p1")}},
         "k-start");
    AnswerManager(Applied());
    AnswerManager({{"read", Text("applied_program")}, {"value", CanonicalValue(Object{{"program", Text("artifact")}})}});
    AnswerManager({{"read", Text("applied_binding")},
                   {"value", CanonicalValue(Object{{"program_binding", Text("artifact")}})}});
    AnswerManager({{"read", Text("retained_model_map")},
                   {"value", CanonicalValue(Object{{"retained_bundle_id", Text("bundle")}})}});
    AnswerManager({{"read", Text("manager_graph")}, {"value", CanonicalValue(Object{})}});
    AnswerManager({{"read", Text("node_environment")}, {"value", CanonicalValue(Object{})}});
    AnswerManager({{"read", Text("run_readiness")},
                   {"value", CanonicalValue(Object{{"can_execute", CanonicalValue(true)}})}});
    AnswerHost("targets",
               {{"targets",
                 CanonicalValue(Object{{"components",
                                        CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                                            {"controllable_component_id", Text("arm")},
                                            {"targets", CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                                                            {"presentation", Text("motion")},
                                                            {"command", CanonicalValue(Object{
                                                                            {"tcp_frame", Text("tool0")}})}})})}})})}})}});
  }

  Engine engine;
  LoopOwnerRequests requests;
  Starter starter;
  Replies replies;
  Frames frames;
  MemoryJournal file;
  CycleJournal journal;
  NoScene scenes;
  FakeSender manager;
  CycleOwner owner;
};

// KEEP-AS-REFERENCE test_gateway_calls.py::test_a_claim_of_another_intent_is_not_this_acquisition
// (the run start's claim; the Reset's is CycleOwner.AnIdleResetClaimWhoseReceiptNamesAnotherIntentFails):
// a claim whose intent is not the one sent is no acquisition: the start is
// refused `execution_command_response_invalid` and no run is opened.
TEST(GatewayCallsReference, AClaimOfAnotherIntentIsNotThisAcquisition) {
  CycleRig rig;
  rig.StartToClaim();
  const el::Request *acquire = rig.Last("cell_admission_acquire");
  ASSERT_NE(acquire, nullptr);
  Object other = Member(acquire->members, "request").as_object();
  for (auto &[name, value] : other)
    if (name == "request_key")
      value = Text(std::string(32U, 'b'));
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"accepted_at_ns", IntegerValue(5)},
                                                  {"acquired_admission_generation", IntegerValue(41)},
                                                  {"claim_generation", IntegerValue(3)},
                                                  {"intent", CanonicalValue(other)}})}});
  // Were the claim taken, Applied is read again next (and then the run opened).
  if (!rig.manager.sent.empty() && rig.manager.sent.back().command == "applied_selection")
    rig.AnswerManager(CycleRig::Applied());
  EXPECT_EQ(rig.Last("open_run"), nullptr);
  EXPECT_NE(rig.owner.state(), CycleState::kRunning);
  EXPECT_EQ(rig.engine.loop.FindRun(1U), nullptr);
}

// KEEP-AS-REFERENCE test_gateway_calls.py::test_core_refusals_and_selection_rejections_keep_their_codes
// (the cell Stop half; the Halt release half is the run owner's, see the
// notes): a refused cell Stop keeps its code and producer.
TEST(GatewayCallsReference, ARefusedCellStopKeepsItsCodeAndProducer) {
  Rig rig;
  auto action = rig.Make("kernel.cell_stop", {});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "cell_stop");
  const LeafStep refused = action->Resume(context, RefusalOf(context.LastRef(), "stop_rejected"));
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code, "stop_rejected");
  EXPECT_EQ(refused.failure()->producer, "kernel");
}

}  // namespace
}  // namespace manyforge::program_engine::test
