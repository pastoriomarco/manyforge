// S2.5: the process surface P1 (command intake and replies) and P2 (status
// publication). Reference (kept): manyforge_program_runner/tests/test_app.py.
// The sockets are the gateway's (test_program_link.cpp, unchanged); here the
// transport is a fake, and the intake's and writer's steps are called by
// hand except in the one threaded case.

#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/json_text.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <stdexcept>
#include <thread>
#include <vector>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;

CanonicalValue Num(const double value) { return CanonicalValue(value); }
CanonicalValue Str(std::string text) { return CanonicalValue(std::move(text)); }

CanonicalValue Parse(const std::string &text) {
  auto parsed = json_text::Parse(text, 32U * 1024U * 1024U);
  EXPECT_TRUE(std::holds_alternative<CanonicalValue>(parsed));
  return std::holds_alternative<CanonicalValue>(parsed) ? std::get<CanonicalValue>(parsed)
                                                        : CanonicalValue();
}

std::string Request(const std::string &command, const CanonicalValue &request) {
  return content_identity::canonical_json(CanonicalValue(Object{
      {"api_version", Str("manyforge.program_command.v1")},
      {"command", Str(command)},
      {"request", request},
  }));
}

class FakeTransport final : public CommandTransport {
 public:
  std::optional<CommandRequest> Next() override {
    std::unique_lock lock(mutex);
    changed.wait(lock, [this] { return closed || !requests.empty(); });
    if (requests.empty())
      return std::nullopt;
    auto request = std::move(requests.front());
    requests.pop_front();
    return request;
  }
  void Reply(const std::uint64_t token, std::string bytes) override {
    const std::lock_guard lock(mutex);
    replies[token] = Parse(bytes);
    changed.notify_all();
  }
  void Push(CommandRequest request) {
    const std::lock_guard lock(mutex);
    requests.push_back(std::move(request));
    changed.notify_all();
  }
  void Close() {
    const std::lock_guard lock(mutex);
    closed = true;
    changed.notify_all();
  }
  bool AwaitReply(const std::uint64_t token) {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, std::chrono::seconds(5),
                            [&] { return replies.contains(token); });
  }
  std::mutex mutex;
  std::condition_variable changed;
  std::deque<CommandRequest> requests;
  std::map<std::uint64_t, CanonicalValue> replies;
  bool closed{false};
};

class FakeFence final : public CommandFence {
 public:
  std::optional<TypedError> Refusal() const override { return refusal; }
  std::optional<TypedError> refusal;
};

struct Surface {
  Surface()
      : intake(transport, [this](OperatorCommand command) { posted.push_back(std::move(command)); },
               state, fence,
               SurfaceFacts{"3f9a00000000002a",
                            [] {
                              DeliveryHealth health;
                              health.sent_count = 3U;
                              health.capacity = 512U;
                              return health;
                            },
                            [] {
                              DeliveryHealth health;
                              health.lost_count = 2U;
                              health.delivery_failed = true;
                              health.capacity = 16U;
                              return health;
                            }}) {}

  /// Dispatches one request and returns its reply (sent at once).
  CanonicalValue Call(const std::string &command, const CanonicalValue &request) {
    const std::uint64_t token = next++;
    intake.Dispatch(CommandRequest{token, Request(command, request)});
    intake.SendQueued();
    const auto found = transport.replies.find(token);
    return found == transport.replies.end() ? CanonicalValue() : found->second;
  }
  CanonicalValue Value(const std::string &command, const CanonicalValue &request) {
    const CanonicalValue reply = Call(command, request);
    EXPECT_EQ(*reply.find_object_member("ok"), CanonicalValue(true)) << command;
    const CanonicalValue *value = reply.find_object_member("value");
    return value != nullptr ? *value : CanonicalValue();
  }
  std::string ErrorCode(const std::string &command, const CanonicalValue &request) {
    const CanonicalValue reply = Call(command, request);
    if (reply.find_object_member("ok") == nullptr ||
        *reply.find_object_member("ok") != CanonicalValue(false))
      return {};
    return reply.find_object_member("error")->find_object_member("code")->as_string();
  }

  FakeTransport transport;
  SurfaceState state;
  FakeFence fence;
  std::vector<OperatorCommand> posted;
  ProgramCommandIntake intake;
  std::uint64_t next{1U};
};

CanonicalValue Body(Object members) {
  members.emplace_back("request_key", Str("0123456789abcdef0123456789abcdef"));
  members.emplace_back("source_label", Str("operator_ui"));
  return CanonicalValue(std::move(members));
}

CanonicalValue Scoped(const double run, CanonicalValue body) {
  return CanonicalValue(Object{{"program_run_id", Num(run)}, {"body", std::move(body)}});
}

/// One publication: a flat control state v6 frame (the members the
/// surface reads) with its Kernel cycle facts.
std::shared_ptr<const CycleFrame> Frame(const std::string &state,
                                        const std::optional<double> run,
                                        const std::string &run_state = "running",
                                        const double revision = 1.0) {
  const CanonicalValue run_id = run.has_value() ? Num(*run) : CanonicalValue();
  CanonicalValue status;
  if (run.has_value())
    status = CanonicalValue(Object{{"capture", CanonicalValue(Object{{"program_run_id", Num(*run)}})},
                                   {"run_revision", Num(revision)},
                                   {"node_status_revision", Num(revision)},
                                   {"state", Str(run_state)},
                                   {"node_statuses", CanonicalValue(Object{
                                                         {"n1", Str(revision > 1 ? "running"
                                                                                 : "idle")}})}});
  // The cycle row's revision moves with its state (the journal's row).
  const double control = state == "idle_after_reset" ? 1.0 : state == "starting" ? 2.0 : state == "running" ? 3.0 : 4.0;
  Object frame{{"cycle_generation", Num(3)},
               {"state", Str(state)},
               {"execution_control_revision", Num(control)},
               {"program_run_id", run_id},
               {"failure", CanonicalValue()},
               {"run_revision", run.has_value() ? Num(revision) : CanonicalValue()},
               {"node_status_revision", run.has_value() ? Num(revision) : CanonicalValue()},
               {"run", std::move(status)}};
  Object kernel{{"cycle_generation", Num(3)},
                {"state", Str(state)},
                {"program_run_id", run_id},
                {"cycle_claim_generation", CanonicalValue()},
                {"terminal_or_settlement_reference", CanonicalValue()},
                {"accepted_reset", CanonicalValue()}};
  return std::make_shared<const CycleFrame>(CycleFrame{CanonicalValue(std::move(frame)), std::move(kernel)});
}

[[nodiscard]] const CanonicalValue &RunIdOf(const CanonicalValue &run) {
  return *run.find_object_member("capture")->find_object_member("program_run_id");
}

const std::string kMalformed = "program_engine_request_invalid";

// ---------------------------------------------------------------------------
// P1: commands.
// ---------------------------------------------------------------------------

TEST(ProgramCommandIntake, ACommandIsPostedToTheLoopWithItsKeyAndBodyAndRepliesAtAcceptance) {
  Surface surface;
  const std::uint64_t token = surface.next++;
  surface.intake.Dispatch(CommandRequest{
      token, Request("start_run", Body({{"scenario_id", Str("cell")}}))});
  ASSERT_EQ(surface.posted.size(), 1U);
  const OperatorCommand &command = surface.posted.front();
  EXPECT_EQ(command.reply_id, token);
  EXPECT_EQ(command.kind, "start_run");
  EXPECT_EQ(command.request_key, std::optional<std::string>("0123456789abcdef0123456789abcdef"));
  EXPECT_FALSE(command.program_run_id.has_value());
  // No reply until the cycle owner accepts it (OD-214); then its row.
  EXPECT_EQ(surface.intake.SendQueued(), 0U);
  surface.intake.Accepted(token, Object{{"kind", Str("start_run")}, {"step", Str("opening")}});
  EXPECT_EQ(surface.intake.SendQueued(), 1U);
  const CanonicalValue &reply = surface.transport.replies.at(token);
  EXPECT_EQ(*reply.find_object_member("api_version"),
            Str("manyforge.program_command_response.v2"));
  const CanonicalValue &value = *reply.find_object_member("value");
  EXPECT_EQ(*value.find_object_member("schema_version"), Str("manyforge.program_command_reply.v1"));
  EXPECT_EQ(*value.find_object_member("command")->find_object_member("step"), Str("opening"));
}

TEST(ProgramCommandIntake, ARunCommandNamesItsRunAndThePathAndBodyMustMatch) {
  Surface surface;
  const std::uint64_t token = surface.next++;
  surface.intake.Dispatch(CommandRequest{
      token, Request("resume_motion", Scoped(7, Body({{"program_run_id", Num(7)}})))});
  ASSERT_EQ(surface.posted.size(), 1U);
  EXPECT_EQ(surface.posted.front().program_run_id, std::optional<RunId>(7U));
  EXPECT_EQ(surface.ErrorCode("resume_motion", Scoped(7, Body({{"program_run_id", Num(8)}}))),
            "program_run_path_invalid");
  EXPECT_EQ(surface.ErrorCode("resume_halt", Scoped(7, Body({{"program_run_id", Num(8)}}))),
            "program_run_path_invalid");
  // A body that does not name its run where it must, a missing run, an
  // extra member: refused as invalid.
  EXPECT_EQ(surface.ErrorCode("resume_motion", Scoped(7, Body({}))), kMalformed);
  EXPECT_EQ(surface.ErrorCode("resume_motion", Body({})), kMalformed);
  EXPECT_EQ(surface.ErrorCode("write_runtime_blackboard",
                              CanonicalValue(Object{{"program_run_id", Num(7)},
                                                    {"body", Body({})},
                                                    {"extra", CanonicalValue(true)}})),
            kMalformed);
  EXPECT_EQ(surface.ErrorCode("stage_manual_result", Scoped(0, Body({}))), kMalformed);
  EXPECT_EQ(surface.posted.size(), 1U);
}

TEST(ProgramCommandIntake, AMalformedEnvelopeOrAnUnknownCommandIsRefusedAsInvalid) {
  Surface surface;
  const std::uint64_t first = surface.next++;
  surface.intake.Dispatch(CommandRequest{first, "not json"});
  const std::uint64_t second = surface.next++;
  surface.intake.Dispatch(CommandRequest{
      second, "{\"api_version\":\"manyforge.program_command.v0\",\"command\":\"health\","
              "\"request\":{}}"});
  surface.intake.SendQueued();
  for (const auto token : {first, second}) {
    const CanonicalValue &error =
        *surface.transport.replies.at(token).find_object_member("error");
    EXPECT_EQ(*error.find_object_member("code"), Str(kMalformed));
    EXPECT_TRUE(error.find_object_member("message")->as_string().starts_with(
        "the Program engine refused a malformed request: "));
    EXPECT_EQ(*error.find_object_member("producer"), Str("program_runner"));
  }
  // The runtime override commands are gone; key writes remain.
  EXPECT_EQ(surface.ErrorCode("set_runtime_override", Body({})), kMalformed);
  surface.intake.Dispatch(CommandRequest{
      surface.next++,
      Request("write_runtime_blackboard",
              Scoped(4, Body({{"program_run_id", Num(4)}, {"key", Str("count")}, {"value", Num(2)}})))});
  ASSERT_EQ(surface.posted.size(), 1U);
  EXPECT_EQ(surface.posted.front().kind, "write_runtime_blackboard");
}

TEST(ProgramCommandIntake, AForwardedRequestWithoutItsKeyKeepsItsCode) {
  Surface surface;
  EXPECT_EQ(surface.ErrorCode("start_run",
                              CanonicalValue(Object{{"source_label", Str("operator_ui")}})),
            "request_key_required");
  EXPECT_TRUE(surface.posted.empty());
}

TEST(ProgramCommandIntake, TheOwnersRefusalKeepsItsStableCodeDetailsAndProducer) {
  Surface surface;
  const std::uint64_t token = surface.next++;
  surface.intake.Dispatch(CommandRequest{token, Request("reset_cycle", Body({}))});
  TypedError refusal;
  refusal.code = "program_run_started_then_failed";
  refusal.message = "Owner outcome";
  refusal.details = {{"program_run_id", Num(2)}, {"cause_code", Str("component_lifecycle_facts_stale")}};
  refusal.producer = "execution_owner";
  surface.intake.Refused(token, refusal);
  surface.intake.SendQueued();
  const CanonicalValue &error = *surface.transport.replies.at(token).find_object_member("error");
  EXPECT_EQ(*error.find_object_member("code"), Str("program_run_started_then_failed"));
  EXPECT_EQ(*error.find_object_member("message"), Str("Owner outcome"));
  EXPECT_EQ(*error.find_object_member("details"), CanonicalValue(refusal.details));
  EXPECT_EQ(*error.find_object_member("producer"), Str("execution_owner"));
  // The engine's own refusals name the runner's role.
  refusal.producer.clear();
  surface.intake.Refused(token + 100U, refusal);
  surface.intake.SendQueued();
  EXPECT_EQ(*surface.transport.replies.at(token + 100U)
                 .find_object_member("error")
                 ->find_object_member("producer"),
            Str("program_runner"));
}

TEST(ProgramCommandIntake, AFencedEngineRefusesEveryCommandAtOnceAndStillAnswersReads) {
  Surface surface;
  TypedError fence;
  fence.code = "program_engine_internal_error";
  fence.message = "the Program engine is fenced by its fault";
  fence.producer = "program_runner";
  surface.fence.refusal = fence;
  EXPECT_EQ(surface.ErrorCode("start_run", Body({})), "program_engine_internal_error");
  EXPECT_EQ(surface.ErrorCode("resume_motion", Scoped(1, Body({{"program_run_id", Num(1)}}))),
            "program_engine_internal_error");
  EXPECT_TRUE(surface.posted.empty());
  EXPECT_EQ(*surface.Value("health", CanonicalValue(Object{})).find_object_member("started"),
            CanonicalValue(true));
}

// RP-11 (test_node_correction_preview.py `test_path_mismatch_is_refused`):
// the preview goes to the loop with its run; the path and the body must name
// the same run.
TEST(ProgramCommandIntake, ACorrectionPreviewIsPostedToTheLoopAndThePathMustMatchTheBody) {
  Surface surface;
  const std::uint64_t token = surface.next++;
  surface.intake.Dispatch(CommandRequest{
      token, Request("preview_node_correction", Scoped(3, Body({{"program_run_id", Num(3)}})))});
  ASSERT_EQ(surface.posted.size(), 1U);
  EXPECT_EQ(surface.posted.front().kind, "preview_node_correction");
  EXPECT_EQ(surface.posted.front().program_run_id, std::optional<RunId>(3U));
  EXPECT_EQ(surface.ErrorCode("preview_node_correction", Scoped(4, Body({{"program_run_id", Num(3)}}))),
            "program_run_path_invalid");
  EXPECT_EQ(surface.posted.size(), 1U);
}

// runtime.py `read_runtime_controls` (S2.7): the run's runtime controls as
// the loop last published them with the frame; another run is not found.
TEST(ProgramCommandIntake, RuntimeControlsAnswerFromTheLastPublishedFrame) {
  Surface surface;
  const CanonicalValue request(Object{{"program_run_id", Num(5)}});
  EXPECT_EQ(surface.ErrorCode("read_runtime_controls", request), "program_run_not_found");
  const CanonicalValue controls(Object{
      {"schema_version", Str("manyforge.program_runtime_control_projection.v11")},
      {"owner_id", Str("program-runner")},
      {"program_run_id", Num(5)},
      {"run_revision", Num(3)}});
  auto frame = std::make_shared<CycleFrame>();
  frame->program_cycle = CanonicalValue(Object{{"state", Str("running")}, {"runtime_controls", controls}});
  surface.state.SetFrame(frame);
  EXPECT_EQ(surface.Value("read_runtime_controls", request), controls);
  EXPECT_EQ(surface.ErrorCode("read_runtime_controls", CanonicalValue(Object{{"program_run_id", Num(6)}})),
            "program_run_not_found");
  EXPECT_EQ(surface.ErrorCode("read_runtime_controls", CanonicalValue(Object{})), "program_engine_request_invalid");
}

// runtime.py `read_runtime_blackboard`, `read_persistent_values`: served
// from what the loop published, never by asking it.
TEST(ProgramCommandIntake, ValueReadsAnswerFromTheLoopsPublishedValues) {
  Surface surface;
  EXPECT_EQ(surface.ErrorCode("read_persistent_values", CanonicalValue(Object{})),
            "persistent_key_activation_unavailable");
  EXPECT_EQ(surface.ErrorCode("read_runtime_blackboard",
                              CanonicalValue(Object{{"program_run_id", Num(3)}})),
            "program_run_not_found");
  surface.state.PublishValues(Object{
      {"runtime_blackboard", CanonicalValue(Object{{"program_run_id", Num(3)},
                                                   {"keys", CanonicalValue(CanonicalValue::Array{})}})},
      {"persistent_values", CanonicalValue(Object{{"schema_version", Str("manyforge.persistent_key_values.v3")}})}});
  const CanonicalValue blackboard =
      surface.Value("read_runtime_blackboard", CanonicalValue(Object{{"program_run_id", Num(3)}}));
  EXPECT_EQ(*blackboard.find_object_member("program_run_id"), Num(3));
  EXPECT_EQ(surface.ErrorCode("read_runtime_blackboard",
                              CanonicalValue(Object{{"program_run_id", Num(4)}})),
            "program_run_not_found");
  EXPECT_EQ(*surface.Value("read_persistent_values", CanonicalValue(Object{}))
                 .find_object_member("schema_version"),
            Str("manyforge.persistent_key_values.v3"));
  EXPECT_TRUE(surface.posted.empty());
}

// S1.10b: the Manager's check sends identities; the loop reads the artifacts.
TEST(ProgramCommandIntake, NodeAvailabilityIsPostedToTheLoopWithoutAKey) {
  Surface surface;
  surface.intake.Dispatch(CommandRequest{
      9U, Request("node_availability", CanonicalValue(Object{{"applied", CanonicalValue(Object{})}}))});
  ASSERT_EQ(surface.posted.size(), 1U);
  EXPECT_EQ(surface.posted.front().kind, "node_availability");
  EXPECT_FALSE(surface.posted.front().request_key.has_value());
  surface.intake.Answered(9U, CanonicalValue(Object{{"availability", CanonicalValue(Object{})}}));
  surface.intake.SendQueued();
  EXPECT_EQ(*surface.transport.replies.at(9U).find_object_member("ok"), CanonicalValue(true));
}

TEST(ProgramCommandIntake, ACommandIsTakenAndAnsweredOnTheSurfacesOwnThreads) {
  Surface surface;
  surface.intake.Start();
  surface.transport.Push(CommandRequest{41U, Request("health", CanonicalValue(Object{}))});
  ASSERT_TRUE(surface.transport.AwaitReply(41U));
  {
    const std::lock_guard lock(surface.transport.mutex);
    EXPECT_EQ(*surface.transport.replies.at(41U).find_object_member("ok"), CanonicalValue(true));
  }
  // A reply handed over from the loop is sent by the replier.
  surface.intake.Refused(42U, TypedError{"execution_control_ingress_busy", "busy", {}, {}});
  ASSERT_TRUE(surface.transport.AwaitReply(42U));
  surface.transport.Close();
  surface.intake.Close();
}

// ---------------------------------------------------------------------------
// P1: reads.
// ---------------------------------------------------------------------------

TEST(ProgramCommandIntake, CycleStatusExposesOnlyTheCyclesPublishedFacts) {
  Surface surface;
  EXPECT_EQ(surface.ErrorCode("cycle_status", CanonicalValue(Object{})),
            "program_runner_unavailable");
  surface.state.SetFrame(Frame("running", 5));
  // runtime.py `cycle_status()`: the complete current frame, flat.
  const CanonicalValue cycle = surface.Value("cycle_status", CanonicalValue(Object{}));
  EXPECT_EQ(cycle, surface.state.frame()->program_cycle);
  EXPECT_EQ(*cycle.find_object_member("state"), Str("running"));
  EXPECT_EQ(*cycle.find_object_member("program_run_id"), Num(5));
  EXPECT_EQ(cycle.find_object_member("accepted_reset"), nullptr);
  EXPECT_EQ(surface.ErrorCode("cycle_status", CanonicalValue(Object{{"x", Num(1)}})), kMalformed);
}

TEST(ProgramCommandIntake, ReadRunAnswersTheNewestStatusAlsoAfterItsRunLeftTheCycle) {
  Surface surface;
  surface.state.SetFrame(Frame("running", 5, "running", 1));
  surface.state.SetFrame(Frame("terminal_awaiting_reset", 5, "succeeded", 2));
  surface.state.SetFrame(Frame("idle_after_reset", std::nullopt));
  const CanonicalValue run =
      surface.Value("read_run", CanonicalValue(Object{{"program_run_id", Num(5)}}));
  EXPECT_EQ(*run.find_object_member("state"), Str("succeeded"));
  EXPECT_EQ(surface.ErrorCode("read_run", CanonicalValue(Object{{"program_run_id", Num(6)}})),
            "program_run_not_found");
  EXPECT_EQ(surface.ErrorCode("read_run", CanonicalValue(Object{{"program_run_id", Num(0)}})),
            kMalformed);
}

TEST(ProgramCommandIntake, RunsListsTheRetainedRunsInRunOrderWithinItsLimit) {
  Surface surface;
  for (int run = 1; run <= 3; ++run)
    surface.state.SetFrame(Frame("running", run, run == 2 ? "running" : "succeeded"));
  const CanonicalValue all = surface.Value("runs", CanonicalValue(Object{}));
  EXPECT_EQ(*all.find_object_member("schema_version"), Str("manyforge.program_run_index.v3"));
  EXPECT_EQ(all.find_object_member("runs")->as_array().size(), 3U);
  EXPECT_EQ(*all.find_object_member("truncated"), CanonicalValue(false));
  const CanonicalValue active =
      surface.Value("runs", CanonicalValue(Object{{"active_only", CanonicalValue(true)}}));
  ASSERT_EQ(active.find_object_member("runs")->as_array().size(), 1U);
  EXPECT_EQ(RunIdOf(active.find_object_member("runs")->as_array()[0]), Num(2));
  const CanonicalValue limited = surface.Value("runs", CanonicalValue(Object{{"limit", Num(2)}}));
  EXPECT_EQ(limited.find_object_member("runs")->as_array().size(), 2U);
  EXPECT_EQ(*limited.find_object_member("truncated"), CanonicalValue(true));
  EXPECT_EQ(surface.ErrorCode("runs", CanonicalValue(Object{{"limit", Num(4097)}})), kMalformed);
}

TEST(ProgramCommandIntake, RetainedRunStatusesAreBoundedOldestFirst) {
  // OD-415 NM-4: the bound is configurable, 1 to 4096, default 4096.
  EXPECT_EQ(SurfaceState().retained_runs(), 4096U);
  EXPECT_THROW(SurfaceState(0U), std::invalid_argument);
  EXPECT_THROW(SurfaceState(4097U), std::invalid_argument);
  SurfaceState state(3U);
  for (int run = 1; run <= 5; ++run)
    state.SetFrame(Frame("running", static_cast<double>(run)));
  EXPECT_EQ(state.Runs().size(), 3U);
  EXPECT_FALSE(state.RunStatus(2U).has_value());
  EXPECT_TRUE(state.RunStatus(5U).has_value());
}

// OD-455: `diagnostic_health` v3 carries the standalone records' delivery
// (Reset outcomes, node counts, flight recorders) where v2 carried the
// removed forensic captures'.
TEST(ProgramCommandIntake, HealthAndDiagnosticHealthKeepTheRunnersShapes) {
  Surface surface;
  const CanonicalValue health = surface.Value("health", CanonicalValue(Object{}));
  EXPECT_EQ(*health.find_object_member("schema_version"),
            Str("manyforge.program_runner_health.v3"));
  for (const char *removed : {"assistant_model_transport_available",
                              "assistant_snapshot_source_available", "simulation_control_available"})
    EXPECT_EQ(health.find_object_member(removed), nullptr) << removed;
  EXPECT_EQ(*health.find_object_member("application_start_id"), Str("3f9a00000000002a"));
  EXPECT_EQ(*health.find_object_member("closed"), CanonicalValue(false));
  const CanonicalValue diagnostics = surface.Value("diagnostic_health", CanonicalValue(Object{}));
  EXPECT_EQ(*diagnostics.find_object_member("schema_version"),
            Str("manyforge.program_diagnostic_health.v3"));
  EXPECT_EQ(*diagnostics.find_object_member("lost_count"), Str("2"));
  EXPECT_EQ(*diagnostics.find_object_member("delivery_failed"), CanonicalValue(true));
  EXPECT_EQ(*diagnostics.find_object_member("capacity"), Num(16));
  const CanonicalValue &attempts = *diagnostics.find_object_member("node_attempts");
  EXPECT_EQ(*attempts.find_object_member("schema_version"),
            Str("manyforge.program_node_attempt_health.v1"));
  EXPECT_EQ(*attempts.find_object_member("sent_count"), Str("3"));
  EXPECT_EQ(*attempts.find_object_member("capacity"), Num(512));
}

// ---------------------------------------------------------------------------
// P2.
// ---------------------------------------------------------------------------

class RecordingOutlet final : public StatusOutlet {
 public:
  void Publish(std::string program_cycle, const bool critical) override {
    frames.emplace_back(std::move(program_cycle), critical);
  }
  std::vector<std::pair<std::string, bool>> frames;
};

CycleFrame FrameObject(const std::string &state, const std::optional<double> run,
                       const double revision = 1.0) {
  return *Frame(state, run, "running", revision);
}

/// A frame handed to the read model and sent, as the cycle owner does.
void UpdateAndSend(StatusPublication &status, const SurfaceState::Frame &frame) {
  status.Update(frame);
  status.Send(frame);
}
void UpdateAndSend(StatusPublication &status, CycleFrame frame) {
  UpdateAndSend(status, std::make_shared<const CycleFrame>(std::move(frame)));
}

// OD-467 (f): every frame the loop sends is published, in order; a
// transient one (sent and followed by another before the writer runs) is
// its own publication, never replaced by the newer frame.
TEST(StatusPublication, EveryFrameSentIsPublishedInOrderAndATransientOneIsKept) {
  RecordingOutlet outlet;
  SurfaceState state;
  StatusPublication status(outlet, state);
  EXPECT_FALSE(status.WritePending());  // Nothing sent, nothing written.
  UpdateAndSend(status, Frame("resetting", 4, "stopping", 1));
  UpdateAndSend(status, Frame("resetting", 4, "stopped", 2));  // transient
  UpdateAndSend(status, Frame("idle_after_reset", std::nullopt));
  while (status.WritePending()) {
  }
  ASSERT_EQ(outlet.frames.size(), 3U);
  const auto run_state = [&outlet](const std::size_t i) {
    const CanonicalValue frame = Parse(outlet.frames[i].first);
    const CanonicalValue *run = frame.find_object_member("run");
    return run != nullptr && run->is_object() ? *run->find_object_member("state") : CanonicalValue();
  };
  EXPECT_EQ(run_state(0U), Str("stopping"));
  EXPECT_EQ(run_state(1U), Str("stopped"));
  EXPECT_TRUE(run_state(2U).is_null());
  EXPECT_EQ(*Parse(outlet.frames[2].first).find_object_member("state"), Str("idle_after_reset"));
  // The read model holds the newest, and the run's terminal status.
  EXPECT_EQ(*state.frame()->program_cycle.find_object_member("state"), Str("idle_after_reset"));
  ASSERT_TRUE(state.RunStatus(4U).has_value());
  EXPECT_EQ(*state.RunStatus(4U)->find_object_member("state"), Str("stopped"));
}

TEST(StatusPublication, AnUnchangedFrameIsNotPublishedAgain) {
  RecordingOutlet outlet;
  SurfaceState state;
  StatusPublication status(outlet, state);
  UpdateAndSend(status, FrameObject("running", 4, 1));
  UpdateAndSend(status, FrameObject("running", 4, 1));
  UpdateAndSend(status, FrameObject("running", 4, 2));
  while (status.WritePending()) {
  }
  EXPECT_EQ(outlet.frames.size(), 2U);
}

TEST(StatusPublication, NodeProgressAloneIsNotCriticalAndAnythingElseIs) {
  RecordingOutlet outlet;
  SurfaceState state;
  StatusPublication status(outlet, state);
  UpdateAndSend(status, FrameObject("running", 4, 1));
  UpdateAndSend(status, FrameObject("running", 4, 2));  // Only node progress moved.
  UpdateAndSend(status, FrameObject("terminal_awaiting_reset", 4, 2));
  while (status.WritePending()) {
  }
  ASSERT_EQ(outlet.frames.size(), 3U);
  EXPECT_TRUE(outlet.frames[0].second);   // The first frame.
  EXPECT_FALSE(outlet.frames[1].second);  // node_progress.
  EXPECT_TRUE(outlet.frames[2].second);
}

// program_cycle_event_class: a group's operator-facing change is critical
// even when the cycle row did not move.
TEST(StatusPublication, AGroupChangeIsCriticalAndARunMemberAloneIsNot) {
  RecordingOutlet outlet;
  SurfaceState state;
  StatusPublication status(outlet, state);
  const auto with_group = [](const std::string &group_state, const std::string &reason) {
    CycleFrame frame = FrameObject("running", 4, 1);
    Object cycle = frame.program_cycle.as_object();
    cycle.emplace_back("runtime_controls",
                       CanonicalValue(Object{{"execution_selections",
                                              CanonicalValue(Object{{"groups", CanonicalValue(CanonicalValue::Array{
                                                  CanonicalValue(Object{{"group_id", Str("all")},
                                                                        {"state", Str(group_state)}})})}})},
                                             {"operator_questions", CanonicalValue(CanonicalValue::Array{})}}));
    cycle.emplace_back("message", Str(reason));  // any other member
    frame.program_cycle = CanonicalValue(std::move(cycle));
    return frame;
  };
  UpdateAndSend(status, with_group("running", "a"));
  UpdateAndSend(status, with_group("running", "b"));
  UpdateAndSend(status, with_group("held", "b"));
  while (status.WritePending()) {
  }
  ASSERT_EQ(outlet.frames.size(), 3U);
  EXPECT_FALSE(outlet.frames[1].second);
  EXPECT_TRUE(outlet.frames[2].second);
}

// C3: the FIFO's capacity is fixed at construction; full is the engine's
// internal fault (the loop's turn ends with it), never a dropped frame.
TEST(StatusPublication, AFullFifoIsAFaultAndNothingIsDropped) {
  RecordingOutlet outlet;
  SurfaceState state;
  EXPECT_THROW(StatusPublication(outlet, state, 0U), std::invalid_argument);
  StatusPublication status(outlet, state, 2U);
  status.Send(Frame("idle_after_reset", std::nullopt));
  status.Send(Frame("starting", std::nullopt));
  EXPECT_THROW(status.Send(Frame("running", 4)), std::runtime_error);
  while (status.WritePending()) {
  }
  ASSERT_EQ(outlet.frames.size(), 2U);
  // Room again once the writer took them.
  status.Send(Frame("running", 4));
  EXPECT_TRUE(status.WritePending());
  EXPECT_EQ(outlet.frames.size(), 3U);
}

// OD-467 (f): the surface's reads see a frame from the loop's read-model
// hand-off on, before the writer has encoded or sent it, so a reply the
// loop sends after a command's row changed is never ahead of the row.
TEST(StatusPublication, ReadsSeeTheReadModelBeforeTheWriterRuns) {
  RecordingOutlet outlet;
  SurfaceState state;
  StatusPublication status(outlet, state);
  status.Update(Frame("idle_after_reset", std::nullopt));
  ASSERT_NE(state.frame(), nullptr);
  EXPECT_EQ(*state.frame()->program_cycle.find_object_member("state"), Str("idle_after_reset"));
  UpdateAndSend(status, Frame("starting", std::nullopt));
  EXPECT_EQ(*state.frame()->program_cycle.find_object_member("state"), Str("starting"));
  EXPECT_EQ(state.frame()->kernel_cycle_status.size(), 6U);
  EXPECT_TRUE(outlet.frames.empty());  // the writer has not run
  EXPECT_TRUE(status.WritePending());
  ASSERT_EQ(outlet.frames.size(), 1U);
}

TEST(StatusPublication, TheWriterThreadPublishesWhatTheLoopHandsOver) {
  class CountingOutlet final : public StatusOutlet {
   public:
    void Publish(std::string, bool) override {
      const std::lock_guard lock(mutex);
      ++sent;
    }
    [[nodiscard]] int Sent() {
      const std::lock_guard lock(mutex);
      return sent;
    }
    std::mutex mutex;
    int sent{0};
  };
  CountingOutlet outlet;
  SurfaceState state;
  {
    StatusPublication status(outlet, state);
    status.Start();
    UpdateAndSend(status, Frame("idle_after_reset", std::nullopt));
    UpdateAndSend(status, Frame("starting", std::nullopt));
    for (int i = 0; i < 500 && outlet.Sent() < 2; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    status.Close();
  }
  EXPECT_EQ(outlet.Sent(), 2);
  EXPECT_NE(state.frame(), nullptr);
}

}  // namespace
}  // namespace manyforge::program_engine
