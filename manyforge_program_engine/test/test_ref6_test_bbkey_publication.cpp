// S2.8 pass 6: remaining between-runs reference test of
// manyforge_program_runner/tests/test_bbkey_publication.py on CellValueSource
// wired to the real EngineLiveness fence (test_cell_value_source.cpp style).
// Scripted on the test thread; no sleep.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/cell_value_source.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p3_encode.generated.hpp>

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

class QuietLog final : public LogSink {
 public:
  void Line(core::LogSeverity, std::string_view, std::string) noexcept override {}
};

[[nodiscard]] Object Accepted(const Object &frame);


class ScriptedRequests final : public OwnerRequests {
 public:
  struct Sent {
    RequestRef ref;
    RunId run{};
    SentRequest request;
    OwnerAnswerSink *sink{nullptr};
    bool answered{false};
  };
  std::variant<RequestRef, TypedError> Send(const RunId run, const OutgoingRequest &request,
                                            OwnerAnswerSink &sink) override {
    const RequestRef ref{request.link(), next++};
    sent.push_back(Sent{ref, run, Recorded(request, ref.request_id), &sink, false});
    return ref;
  }
  /// The publication frames sent (their `request` members), in order.
  [[nodiscard]] std::vector<std::size_t> Frames() const {
    std::vector<std::size_t> frames;
    for (std::size_t i = 0U; i < sent.size(); ++i)
      if (sent[i].request.command == "publish_program_bbkeys")
        frames.push_back(i);
    return frames;
  }
  [[nodiscard]] const Object &FrameMembers(const std::size_t index) const {
    return Member(sent.at(index).request.members, "request").as_object();
  }
  /// Answers request `index` with its result `value` (its arm's table).
  void Answer(const std::size_t index, Object value) {
    const Sent &row = sent.at(index);
    Answer(index, ResultFrame(row.ref.link, row.ref.request_id, row.request.arm, std::move(value)));
  }
  void Answer(const std::size_t index, const HeldEvent &answer) {
    Sent &row = sent.at(index);
    row.answered = true;
    row.sink->OnAnswer(row.ref, answer.frame());
  }
  /// The host accepts publication frame `index`.
  void Accept(const std::size_t index) { Answer(index, Accepted(FrameMembers(index))); }
  /// The publication's refusal: `code`, `reason` as its fallback detail.
  void Refuse(const std::size_t index, std::string code, const std::string &reason = {}) {
    const Sent &row = sent.at(index);
    Object details;
    if (!reason.empty())
      details.emplace_back("reason", Text(reason));
    Answer(index, RefusalFrame(row.ref.link, row.ref.request_id, std::move(code), std::move(details)));
  }
  std::vector<Sent> sent;
  std::uint64_t next{1U};
};

class Applied final : public AppliedValueSource {
 public:
  std::variant<AppliedValues, TypedError> FromApplied(const AppliedProgram &, const CatalogParameterRules *) override {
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

/// The host's publication reply (accepted, naming the frame's sequence).
[[nodiscard]] Object Accepted(const Object &frame) {
  return {{"status", Text("accepted")},
          {"program_binding_id", Member(frame, "program_binding_id")},
          {"active_publication_generation", Member(frame, "active_publication_generation")},
          {"cycle_generation", Member(frame, "cycle_generation")},
          {"program_run_id", CanonicalValue()},
          {"source_epoch", Text("epoch-1")},
          {"accepted_sequence", Member(frame, "message_sequence")}};
}

const std::string kRevision = "sha256:" + std::string(64U, 'e');

/// A Program whose interrupt move's condition reads `door` (or none), in
/// the typed L2 form (OD-493: the condition is `{compare {operand, op, value}}`).
[[nodiscard]] CanonicalValue ProgramDocument(const bool condition) {
  Object parameters;
  if (condition)
    parameters.emplace_back(
        "interrupt_condition",
        Obj({{"compare", Obj({{"operand", Obj({{"key", Text("door")}})}, {"op", Text("==")}, {"value", Flag(true)}})}}));
  const CanonicalValue move = Obj({{"node_id", Text("motion.move_until_signal")},
                                   {"instance_id", Text("probe")},
                                   {"parameters", Obj(std::move(parameters))},
                                   {"children", Arr({})}});
  return Obj({{"api_version", Text("manyforge.program.v5")},
              {"program_revision", Text(kRevision)},
              {"program_profile", Text("standard")},
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")},
                               {"content_version", Text(std::string(params::kContentVersion))}})},
              {"tree", Obj({{"node_id", Text("sequence")},
                            {"instance_id", Text("root")},
                            {"parameters", Obj({})},
                            {"children", Arr({move})}})}});
}

[[nodiscard]] CanonicalValue Environment() {
  return Obj({{"catalog_digest", Text(std::string(params::kCatalogDigest))},
              {"catalog_id", Text(std::string(params::kCatalogId))},
              {"content_version", Text(std::string(params::kContentVersion))},
              {"environment_digest", Text("sha256:environment")}});
}

/// A Program binding document with these target bindings.
[[nodiscard]] CanonicalValue BindingDocument(const std::string &binding, CanonicalValue::Array targets) {
  return Obj({{"api_version", Text("manyforge.program_binding.v4")},
              {"collision_body_bindings", Arr({})},
              {"collision_rule_bodies", Arr({})},
              {"component_bindings", Arr({})},
              {"frame_bindings", Arr({})},
              {"graph_revision", Text("graph-1")},
              {"node_environment", Environment()},
              {"node_policies", Arr({})},
              {"program_binding_id", Text(binding)},
              {"program_revision", Text(kRevision)},
              {"provenance", Obj({{"binding_compiler_contract_digest", Text("sha256:compiler")},
                                  {"resolved_output_records", Arr({})},
                                  {"source_records", Arr({})}})},
              {"retained_bundle_id", Text("bundle-1")},
              {"signal_bindings", Arr({})},
              {"target_bindings", Arr(std::move(targets))}});
}

/// A P3 heartbeat `sequence` (manager_daemon.cpp EncodeP3) handed to
/// `liveness`; the verified acknowledgement (its bytes kept in `reply`).
[[nodiscard]] const link::P3HeartbeatAck *SendHeartbeat(EngineLiveness &liveness, const std::uint64_t sequence,
                                                         std::string &reply) {
  namespace catalog = link::catalog;
  const std::string active = "sha256:" + std::string(64U, 'a');
  const std::string digest = "sha256:" + std::string(64U, 'b');
  const std::string required = "sha256:" + std::string(64U, 'c');
  link::P3HeartbeatIn heartbeat;
  heartbeat.active_bundle_id = active;
  heartbeat.cell_id = "cell";
  heartbeat.heartbeat_sequence = sequence;
  heartbeat.manager_runtime_unit_id = "component-manager.cell";
  heartbeat.receiver_runtime_epoch = kStart;
  heartbeat.receiver_runtime_unit_id = kEngineOwnerId;
  heartbeat.reconciliation_digest = digest;
  heartbeat.required_runtime_set_digest = required;
  heartbeat.runtime_policy_id = link::P3PolicyId::manager_presence_v1;
  heartbeat.runtime_policy_revision = link::P3PolicyRevision::r1;
  link::Encoder encoder(catalog::kP3FrameRequestBytes, catalog::kP3FrameRequestOffsets, false);
  link::P3FrameIn root;
  root.schema_version = catalog::kP3FrameSchemaVersion;
  root.message = {link::P3Message::heartbeat, &heartbeat};
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::P3FrameIdentifier());
  auto answered = liveness.Handle(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
  EXPECT_TRUE(answered.has_value());
  if (!answered.has_value())
    return nullptr;
  reply = std::move(*answered);
  const auto *data = reinterpret_cast<const std::uint8_t *>(reply.data());
  flatbuffers::Verifier::Options options;
  options.max_depth = catalog::kP3FrameVerifierMaxDepth;
  options.max_tables = catalog::kP3FrameVerifierMaxTables;
  flatbuffers::Verifier verifier(data, reply.size(), options);
  EXPECT_TRUE(link::VerifyP3FrameBuffer(verifier));
  return link::GetP3Frame(data)->message_as_heartbeat_ack();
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

    liveness_ = std::make_unique<EngineLiveness>(
        LivenessIdentity{"cell", std::string(kEngineOwnerId), std::string(kStart)}, progress_, log_, true);
    std::string reply;
    static_cast<void>(SendHeartbeat(*liveness_, 1U, reply));
    ASSERT_FALSE(liveness_->Refusal().has_value());

    source_ = std::make_unique<CellValueSource>(requests_, *register_, applied_, [this] { return context_; });
    source_->SetFaultLatch(liveness_.get());
    source_->SetLog(&log_);
    context_.cycle_generation = 7U;
    // OD-650 round 4: the host's kept F8 `cell` fact, its rule catalog (no
    // rules) of publication `generation_` for the fixture's selection.
    held_cell_ = std::make_unique<HeldEvent>(FactFrameOf(
        LinkId::kExecutionHost, "cell", {},
        completion::Completed(completion::FactValueTable(LinkId::kExecutionHost, "cell"),
                              {{"publication_generation", Int(generation_)},
                               {"rule_catalog", Obj({{"retained_bundle_id", Text("bundle-1")},
                                                     {"graph_revision", Text("graph-1")},
                                                     {"program_binding_id", Text(binding_)},
                                                     {"rule_ids", Arr({})},
                                                     {"read_keys", Arr({})}})}})));
    cell_.Keep(held_cell_->message(), held_cell_->frame().l1_fact()->fact_as_cell()->value());
    context_.latest_fact = [this](const FactKey &key) -> const KeptFact * {
      return key == CellFactKey() ? &cell_ : nullptr;
    };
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
        if (row.answered || row.request.command == "publish_program_bbkeys")
          continue;
        const std::string command = row.request.command;
        Object value;
        if (command == "applied_selection")
          value = Object{{"read", Text(command)}, {"value", Selection()}};
        else if (command == "applied_program")
          value = Object{{"read", Text(command)},
                         {"value", Obj({{"program", ProgramDocument(condition_)}, {"program_revision", Text(kRevision)}})}};
        else if (command == "applied_binding")
          value = Object{{"read", Text(command)},
                         {"value", Obj({{"program_binding", BindingDocument(binding_, binding_targets_)},
                                        {"program_binding_id", Text(binding_)}})}};
        else if (command == "program_frame_facts")
          value = Object{{"read", Text(command)},
                         {"value", Obj({{"applied_record_digest", Text("sha256:applied")},
                                        {"program_binding_id", Text(binding_)},
                                        {"program_revision", Text(kRevision)},
                                        {"retained_bundle_id", Text("bundle-1")},
                                        {"graph_revision", Text("graph-1")},
                                        {"components", Arr({})},
                                        {"frames", Arr({})}})}};
        else if (command == "node_environment")
          value = Object{{"read", Text(command)}, {"value", NodeEnvironment()}};
        else if (command == "targets")
          value = Object{{"identity", Obj({{"active_publication_generation", Int(generation_)},
                                           {"application_start_id", Text(std::string(kStart))},
                                           {"cell_id", Text("cell")},
                                           {"control_management_mode", Text("component_lifecycle")},
                                           {"graph_revision", Text("graph-1")},
                                           {"retained_bundle_id", Text(host_bundle_)},
                                           {"schema_version", Text("manyforge.execution_identity.v3")}})},
                         {"targets", Obj({{"components", Arr({})},
                                          {"schema_version", Text("manyforge.execution_targets.v1")}})}};
        requests_.Answer(i, std::move(value));
        answered = true;
        break;
      }
    }
  }
  /// The Applied selection's value (AppliedSelection).
  [[nodiscard]] CanonicalValue Selection() const {
    return Obj({{"assistant_mode", Text("optional")},
                {"assistant_projection", CanonicalValue()},
                {"baseline_program_binding_id", Text(binding_)},
                {"deployment_revision", Text("deployment-1")},
                {"graph_revision", Text("graph-1")},
                {"node_environment_digest", Text("sha256:environment")},
                {"owner_identities", Arr({})},
                {"preparation_digest", Text("sha256:preparation")},
                {"program", Text(kRevision)},
                {"program_binding", Text(binding_)},
                {"program_frame_facts",
                 Obj({{"identities", Obj({{"graph_revision", Text("graph-1")},
                                          {"program_binding_id", Text(binding_)},
                                          {"program_revision", Text(kRevision)},
                                          {"record_digest", Text("sha256:applied")},
                                          {"retained_bundle_id", Text("bundle-1")}})}})},
                {"program_binding_id", Text(binding_)},
                {"program_revision", Text(kRevision)},
                {"retained_bundle_id", Text("bundle-1")},
                {"source_document_digest", Text("sha256:doc")},
                {"scenario_id", Text("cell")},
                {"project_path", Text(kProject)},
                {"schema_version", Text("manyforge.applied_selection.v1")},
                {"simulation_scene", CanonicalValue()},
                {"source", Obj({{"record_digest", Text("sha256:applied")},
                                {"semantic_content_digest", Text("sha256:semantic")},
                                {"source_generation", Int(1)},
                                {"source_owner_id", Text("manager")}})}});
  }
  /// The node environment (its identity; OD-493: no catalog on L2).
  [[nodiscard]] static CanonicalValue NodeEnvironment() {
    return Obj({{"availability", Obj({{"binding_context", Text("unselected")},
                                      {"execution_available", Flag(true)},
                                      {"implementations", Arr({})},
                                      {"manager_runtime_converged", Flag(true)},
                                      {"portable_authoring_available", Flag(true)},
                                      {"reason_codes", Arr({})}})},
                {"capability_offers", Arr({})},
                {"catalog_digest", Text(std::string(params::kCatalogDigest))},
                {"catalog_id", Text(std::string(params::kCatalogId))},
                {"content_version", Text(std::string(params::kContentVersion))},
                {"environment_digest", Text("sha256:environment")},
                {"graph_revision", Text("graph-1")},
                {"package_environment", Environment()},
                {"retained_bundle_id", Text("bundle-1")},
                {"schema_version", Text("manyforge.node_environment_projection.v1")},
                {"source", Obj({{"available", Flag(true)},
                                {"freshness", Text("fresh")},
                                {"known_gaps", Arr({})},
                                {"projection_generation", Int(1)},
                                {"receiver_age_ns", CanonicalValue()},
                                {"selection_projection_generation", Int(1)},
                                {"selection_source_content_digest", Text("sha256:selection")},
                                {"selection_source_generation", Int(1)},
                                {"selection_source_owner_id", Text("manager")},
                                {"source_content_digest", Text("sha256:source")},
                                {"source_generation", Int(1)},
                                {"source_owner_id", Text("manager")},
                                {"source_owner_kind", Text("manager")}})}});
  }
  void Follow() {
    source_->Follow();
    Pump();
  }

  std::filesystem::path directory_;
  QuietLog log_;
  ScriptedRequests requests_;
  LoopProgress progress_;
  std::unique_ptr<EngineLiveness> liveness_;
  Applied applied_;
  std::unique_ptr<PersistentRegister> register_;
  CellContext context_;
  std::unique_ptr<CellValueSource> source_;
  std::string binding_{"sha256:" + std::string(64U, 'd')};
  std::string host_bundle_{"bundle-1"};
  std::int64_t generation_{5};
  bool condition_{true};
  CanonicalValue::Array binding_targets_;
  std::unique_ptr<HeldEvent> held_cell_;
  KeptFact cell_;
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
  Follow();  // Reset installs source B (cycle 8); its baseline is sent.
  frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);

  // B's baseline is refused: B latches the fault and sends its loss declaration.
  requests_.Refuse(frames[1], "program_bb_scope_stale");
  frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 3U);

  // Only now is A's baseline ACKed: must not settle B's loss.
  requests_.Accept(frames[0]);

  std::vector<std::pair<CanonicalValue, CanonicalValue>> sent_frames;
  for (const std::size_t index : frames) {
    const Object &frame = requests_.FrameMembers(index);
    sent_frames.emplace_back(Member(frame, "cycle_generation"), Member(frame, "message_sequence"));
  }
  const std::vector<std::pair<CanonicalValue, CanonicalValue>> expected_frames{
      {Int(7), Text("1")},
      {Int(8), Text("1")},
      // OD-498 (c), C22: the loss is a `lost` frame with the next sequence.
      {Int(8), Text("2")},
  };
  EXPECT_EQ(sent_frames, expected_frames);
  EXPECT_EQ(source_->open_losses(), 1U);

  std::string reply;
  const link::P3HeartbeatAck *held = SendHeartbeat(*liveness_, 2U, reply);
  ASSERT_NE(held, nullptr);
  ASSERT_NE(held->runner_fault(), nullptr);
  EXPECT_EQ(link::EnumNameP3RunnerFaultCode(held->runner_fault()->code()), kPublicationFaultCode);
  EXPECT_TRUE(held->command_fenced());
  ASSERT_TRUE(liveness_->Refusal().has_value());
  EXPECT_EQ(liveness_->Refusal()->code(), kPublicationFaultCode);

  // B's gap reply is unavailable: the fence stays.
  requests_.Refuse(frames[2], "program_bb_scope_stale");
  EXPECT_EQ(source_->open_losses(), 1U);
  ASSERT_TRUE(liveness_->Refusal().has_value());
  EXPECT_EQ(liveness_->Refusal()->code(), kPublicationFaultCode);
  const link::P3HeartbeatAck *still_held = SendHeartbeat(*liveness_, 3U, reply);
  ASSERT_NE(still_held, nullptr);
  ASSERT_NE(still_held->runner_fault(), nullptr);
  EXPECT_EQ(link::EnumNameP3RunnerFaultCode(still_held->runner_fault()->code()), kPublicationFaultCode);
  EXPECT_TRUE(still_held->command_fenced());
}

}  // namespace
}  // namespace manyforge::program_engine::test
