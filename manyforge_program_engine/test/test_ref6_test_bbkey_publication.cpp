// S2.8 pass 6: remaining between-runs reference test of
// manyforge_program_runner/tests/test_bbkey_publication.py on CellValueSource
// wired to the real EngineLiveness fence (test_cell_value_source.cpp style).
// Scripted on the test thread; no sleep.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/cell_value_source.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/json_text.hpp"
#include "manyforge_program_engine/persistent_register.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

constexpr std::string_view kStart = "3f9a00000000002a";
const std::string kProject = "/projects/cell";
const std::string kLossSequence = std::to_string(std::numeric_limits<std::uint64_t>::max());

class QuietLog final : public LogSink {
 public:
  void Line(core::LogSeverity, std::string_view, std::string) noexcept override {}
};

class ScriptedRequests final : public OwnerRequests {
 public:
  struct Sent {
    RequestRef ref;
    RunId run{};
    LinkId link{};
    OutgoingRequest request;
    OwnerAnswerSink *sink{nullptr};
    bool answered{false};
  };
  std::variant<RequestRef, TypedError> Send(const RunId run, const LinkId link, OutgoingRequest request,
                                            OwnerAnswerSink &sink) override {
    const RequestRef ref{link, next++};
    sent.push_back(Sent{ref, run, link, std::move(request), &sink, false});
    return ref;
  }
  [[nodiscard]] std::vector<std::size_t> Frames() const {
    std::vector<std::size_t> frames;
    for (std::size_t i = 0U; i < sent.size(); ++i)
      if (sent[i].request.command == kPublicationCommand)
        frames.push_back(i);
    return frames;
  }
  [[nodiscard]] const Object &FrameMembers(const std::size_t index) const {
    return Member(sent.at(index).request.members, "request").as_object();
  }
  void Answer(const std::size_t index, el::Result result) {
    Sent &row = sent.at(index);
    row.answered = true;
    row.sink->OnAnswer(row.ref, ReceiverAnswer(std::move(result)));
  }
  std::vector<Sent> sent;
  std::uint64_t next{1U};
};

class Applied final : public AppliedValueSource {
 public:
  std::variant<AppliedValues, TypedError> FromApplied(const Object &) override {
    AppliedValues values;
    values.activation.record_digest = "sha256:applied";
    values.activation.project_path = kProject;
    values.activation.program = program;
    values.activation.apply_id = 1U;
    values.scenario_id = "cell";
    values.program_revision = "sha256:" + std::string(64U, 'e');
    return values;
  }
  std::shared_ptr<const ProgramValues> program =
      Program({Key("door", "bool", KeyAccess::kReadWrite, CanonicalValue(false)),
               Persistent("total", "int64", Int(1)), Key("count", "int64")});
};

[[nodiscard]] el::Result Ok(Object value) {
  el::Result result;
  result.outcome = std::move(value);
  return result;
}

[[nodiscard]] CanonicalValue Catalog() {
  const auto entry = [](const char *id, const char *owner_api) {
    return Obj({{"id", Text(id)},
                {"parameters", Arr({})},
                {"execution", Obj({{"awaits_result", Flag(true)}, {"cancellable", Flag(true)},
                                   {"owner_api", Text(owner_api)}})}});
  };
  return Obj({{"api_version", Text("manyforge.node_catalog.v4")},
              {"entries", Arr({entry("sequence", "orchestration.control_flow"),
                               entry("motion.move_until_signal", "kernel.operation")})}});
}

[[nodiscard]] CanonicalValue ProgramDocument() {
  Object parameters;
  parameters.emplace_back(
      "interrupt_condition",
      Obj({{"kind", Text("compare")}, {"operand", Obj({{"key", Text("door")}})}, {"equals", Flag(true)}}));
  const CanonicalValue move = Obj({{"node_id", Text("motion.move_until_signal")},
                                   {"instance_id", Text("probe")},
                                   {"parameters", Obj(std::move(parameters))},
                                   {"children", Arr({})}});
  return Obj({{"api_version", Text("manyforge.program.v5")},
              {"program_revision", Text("sha256:" + std::string(64U, 'e'))},
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}})},
              {"tree", Obj({{"node_id", Text("sequence")},
                            {"instance_id", Text("root")},
                            {"parameters", Obj({})},
                            {"children", Arr({move})}})}});
}

[[nodiscard]] std::shared_ptr<const CycleFrame> IdleCycleFrame(const std::uint64_t generation) {
  Object kernel{{"cycle_generation", Num(static_cast<double>(generation))},
                {"state", Text("idle_after_reset")},
                {"program_run_id", CanonicalValue()},
                {"cycle_claim_generation", CanonicalValue()},
                {"terminal_or_settlement_reference", CanonicalValue()},
                {"accepted_reset", CanonicalValue()}};
  Object frame{{"cycle_generation", Num(static_cast<double>(generation))},
               {"state", Text("idle_after_reset")},
               {"program_run_id", CanonicalValue()},
               {"cycle_claim_generation", CanonicalValue()},
               {"terminal_or_settlement_reference", CanonicalValue()},
               {"run", CanonicalValue()}};
  return std::make_shared<const CycleFrame>(CycleFrame{CanonicalValue(std::move(frame)), std::move(kernel)});
}

[[nodiscard]] CanonicalValue SendHeartbeat(EngineLiveness &liveness, const std::uint64_t sequence) {
  const CanonicalValue packet = Obj({
      {"active_bundle_id", Text("sha256:" + std::string(64U, 'a'))},
      {"api_version", Text(std::string(kLivenessApiVersion))},
      {"cell_id", Text("cell")},
      {"heartbeat_sequence", Num(static_cast<double>(sequence))},
      {"kind", Text("heartbeat")},
      {"manager_runtime_unit_id", Text("component-manager.cell")},
      {"receiver_runtime_epoch", Text(std::string(kStart))},
      {"receiver_runtime_unit_id", Text(std::string(kEngineOwnerId))},
      {"reconciliation_digest", Text("sha256:" + std::string(64U, 'b'))},
      {"required_runtime_set_digest", Text("sha256:" + std::string(64U, 'c'))},
      {"runtime_policy_id", Text(std::string(kLivenessPolicyId))},
      {"runtime_policy_revision", Text(std::string(kLivenessPolicyRevision))},
  });
  const auto reply = liveness.Handle(content_identity::canonical_json(packet));
  EXPECT_TRUE(reply.has_value());
  if (!reply.has_value())
    return CanonicalValue();
  auto parsed = json_text::Parse(*reply, 16U * 1024U);
  EXPECT_TRUE(std::holds_alternative<CanonicalValue>(parsed));
  return std::holds_alternative<CanonicalValue>(parsed) ? std::get<CanonicalValue>(parsed) : CanonicalValue();
}

[[nodiscard]] const CanonicalValue &Field(const CanonicalValue &value, const std::string_view name) {
  static const CanonicalValue kMissing;
  const CanonicalValue *member = value.is_object() ? value.find_object_member(name) : nullptr;
  return member != nullptr ? *member : kMissing;
}

class CellValueSourceLivenessRef6 : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<int> counter{0};
    directory_ = std::filesystem::temp_directory_path() /
                 ("program-engine-cell-liveness-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
    std::filesystem::remove_all(directory_);
    std::filesystem::create_directories(directory_);
    auto opened = PersistentRegister::Open(directory_, std::string(kStart), log_);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
    register_ = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
    CommittedActivation activation;
    activation.record_digest = "sha256:applied";
    activation.project_path = kProject;
    activation.apply_id = 1U;
    activation.program = applied_.program;
    static_cast<void>(register_->Reconcile(activation));
    ASSERT_FALSE(register_->Commit(kProject, *applied_.program->Find("total"), Int(4), RegisterEditIdentity{})
                     .has_value());

    surface_.SetFrame(IdleCycleFrame(7U));
    liveness_ = std::make_unique<EngineLiveness>(
        LivenessIdentity{"cell", std::string(kEngineOwnerId), std::string(kStart)}, surface_, progress_, log_, true);
    static_cast<void>(SendHeartbeat(*liveness_, 1U));
    ASSERT_FALSE(liveness_->Refusal().has_value());

    source_ = std::make_unique<CellValueSource>(requests_, *register_, applied_, [this] { return context_; });
    source_->SetFaultLatch(liveness_.get());
    source_->SetLog(&log_);
    context_.cycle_generation = 7U;
  }

  void TearDown() override {
    source_.reset();
    liveness_.reset();
    register_.reset();
    std::filesystem::remove_all(directory_);
  }

  void Pump() {
    for (bool answered = true; answered;) {
      answered = false;
      for (std::size_t i = 0U; i < requests_.sent.size(); ++i) {
        auto &row = requests_.sent[i];
        if (row.answered || row.request.command == kPublicationCommand)
          continue;
        const std::string command = row.request.command;
        Object value;
        if (command == "applied_selection")
          value = Object{{"read", Text(command)},
                         {"value", Obj({{"program_revision", Text("sha256:" + std::string(64U, 'e'))},
                                        {"program_binding_id", Text(binding_)},
                                        {"retained_bundle_id", Text("bundle-1")},
                                        {"graph_revision", Text("graph-1")},
                                        {"scenario_id", Text("cell")},
                                        {"project_path", Text(kProject)}})}};
        else if (command == "applied_program")
          value = Object{{"program", ProgramDocument()}};
        else if (command == "applied_binding")
          value = Object{{"program_binding", Obj({})}};
        else if (command == "retained_model_map")
          value = Object{};
        else if (command == "node_environment")
          value = Object{{"catalog", Catalog()}};
        else if (command == "targets")
          value = Object{{"identity", Obj({{"active_publication_generation", Int(5)},
                                           {"retained_bundle_id", Text("bundle-1")},
                                           {"graph_revision", Text("graph-1")}})},
                         {"targets", Obj({})}};
        requests_.Answer(i, Ok(std::move(value)));
        answered = true;
        break;
      }
    }
  }

  void Follow() {
    source_->Follow();
    Pump();
  }

  std::filesystem::path directory_;
  QuietLog log_;
  ScriptedRequests requests_;
  SurfaceState surface_;
  LoopProgress progress_;
  std::unique_ptr<EngineLiveness> liveness_;
  Applied applied_;
  std::unique_ptr<PersistentRegister> register_;
  CellContext context_;
  std::unique_ptr<CellValueSource> source_;
  std::string binding_{"sha256:" + std::string(64U, 'd')};
};

// KEEP-AS-REFERENCE test_bbkey_publication.py::test_late_ack_of_a_replaced_sender_leaves_the_newer_loss_open
// Source A's baseline ACK is delayed while a Reset installs source B whose
// baseline is refused; A's late ACK does not settle B's loss or lift the
// liveness fence, even after B's gap reply is unavailable.
TEST_F(CellValueSourceLivenessRef6, LateAckOfAReplacedSenderLeavesTheNewerLossOpen) {
  Follow();  // Source A (cycle 7) baseline in flight.
  auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 1U);

  context_.cycle_generation = 8U;
  surface_.SetFrame(IdleCycleFrame(8U));
  Follow();  // Reset installs source B (cycle 8); its baseline is sent.
  frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);

  // B's baseline is refused: B latches the fault and sends its loss declaration.
  requests_.Answer(frames[1], Refused("program_bb_sequence_stale"));
  frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 3U);

  // Only now is A's baseline ACKed: must not settle B's loss.
  requests_.Answer(frames[0], Accepted());

  std::vector<std::pair<CanonicalValue, CanonicalValue>> sent_frames;
  for (const std::size_t index : frames) {
    const Object &frame = requests_.FrameMembers(index);
    sent_frames.emplace_back(Member(frame, "cycle_generation"), Member(frame, "message_sequence"));
  }
  const std::vector<std::pair<CanonicalValue, CanonicalValue>> expected_frames{
      {Int(7), Text("1")},
      {Int(8), Text("1")},
      {Int(8), Text(kLossSequence)},
  };
  EXPECT_EQ(sent_frames, expected_frames);
  EXPECT_EQ(source_->open_losses(), 1U);

  const CanonicalValue held = SendHeartbeat(*liveness_, 2U);
  EXPECT_EQ(Field(Field(held, "runner_fault"), "code"), Text(std::string(kPublicationFaultCode)));
  EXPECT_EQ(Field(held, "command_fenced"), CanonicalValue(true));
  ASSERT_TRUE(liveness_->Refusal().has_value());
  EXPECT_EQ(liveness_->Refusal()->code, kPublicationFaultCode);

  // B's gap reply is unavailable: the fence stays.
  requests_.Answer(frames[2], Refused("program_bb_scope_stale"));
  EXPECT_EQ(source_->open_losses(), 1U);
  ASSERT_TRUE(liveness_->Refusal().has_value());
  EXPECT_EQ(liveness_->Refusal()->code, kPublicationFaultCode);
  const CanonicalValue still_held = SendHeartbeat(*liveness_, 3U);
  EXPECT_EQ(Field(Field(still_held, "runner_fault"), "code"), Text(std::string(kPublicationFaultCode)));
  EXPECT_EQ(Field(still_held, "command_fenced"), CanonicalValue(true));
}

}  // namespace
}  // namespace manyforge::program_engine::test
