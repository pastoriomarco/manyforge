// S2.8: reference tests of manyforge_behavior/tests/test_mock_simulation_runner.py,
// the execution host's half (O4; contract §3.1 `io.*` and the interrupt
// motions on the Mock lane): a node request carrying its input script
// (`mock_simulation`, today's `start_mock_io_node_simulation` request) has the
// script started first, then the request served without it, and the script
// ended (`end_mock_io_node_simulation`, the start's occurrence with its own
// schema) once the request has its result. A refused start is the request's
// refusal `mock_simulation_refused` with the start's reason, and nothing is
// done. The reference's lost-reply resends drop (D10: one kept connection).
//
// Typed L1 request frames in (l1.fbs), encoded L1 answer frames out, through
// the real router; the router, the fake host and the bench follow
// test_execution_host_engine_elements.cpp (anonymous there). The script
// rides beside today's command in the row's members (C7: SubmitMembers,
// IoQueryTargetMembers, RegisterIoWatchMembers), so the body the element
// hands to today's command has no script member by type.
#include "execution_host_engine_elements.hpp"

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

namespace el = manyforge::engine_link;
namespace er = engine_routing;
using Fbb = flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;
using Row = link::L1Request;
using namespace std::chrono_literals;

constexpr auto kBound = 5000ms;
constexpr std::uint64_t kRun = 7U;

[[nodiscard]] std::string Str(const flatbuffers::String *text) { return text != nullptr ? text->str() : std::string{}; }

[[nodiscard]] core::ErrorDTO Error(std::string code, std::string message,
                                   std::map<std::string, std::string> details = {}) {
  return core::ErrorDTO{std::move(code), std::move(message), std::move(details)};
}

// ---------------------------------------------------------------------------
// Request frames (the engine's side)

using Body = std::function<Offset<void>(Fbb &)>;

/// An element of a request frame: robot by {component_id,
/// command_target_id}, an I/O device by component_id, a kind alone.
struct Target {
  std::optional<std::string> component;
  std::optional<std::string> target;
};
Target Robot() { return {"r1", "arm"}; }
Target Io() { return {"io1", std::nullopt}; }
Target Kind() { return {}; }

[[nodiscard]] Offset<void> Empty(Fbb &b) { return Offset<void>(b.EndTable(b.StartTable())); }

el::ReceivedRequest Req(const std::uint64_t id, const Row row, const Target &element, const Body &body = {},
                        const std::optional<std::string> &node = std::string("n1")) {
  Fbb b;
  const auto members = body ? body(b) : Empty(b);
  const auto component = element.component ? b.CreateString(*element.component) : Offset<flatbuffers::String>();
  const auto target = element.target ? b.CreateString(*element.target) : Offset<flatbuffers::String>();
  const auto named = link::CreateElement(b, component, target);
  Offset<link::NodeAddress> address;
  if (node) address = link::CreateNodeAddress(b, 1U, b.CreateString(*node));
  const auto frame = link::CreateL1RequestFrame(b, id, flatbuffers::Optional<std::uint64_t>(kRun), address, named,
                                                row, members);
  b.Finish(link::CreateL1Frame(b, link::L1Message::request, frame.Union()), link::L1FrameIdentifier());
  return el::ReceivedRequest(el::Link::kL1,
                             std::string(reinterpret_cast<const char *>(b.GetBufferPointer()), b.GetSize()));
}

[[nodiscard]] Offset<link::RequestAttribution> Attribution(Fbb &b) {
  return link::CreateRequestAttribution(b, link::AttributionAssurance::unverified, 0,
                                        link::AttributionTransport::internal);
}
[[nodiscard]] Offset<link::SignalReference> Signal(Fbb &b, const char *name) {
  const auto c = b.CreateString("io1");
  const auto n = b.CreateString(name);
  return link::CreateSignalReference(b, c, n);
}

/// The engine's script (node_actions.cpp `MockScript`): one signal `ready`,
/// starting false, no change.
[[nodiscard]] Offset<link::MockIoNodeStart> Script(Fbb &b, const char *index = "1") {
  const auto signal = Signal(b, "ready");
  const auto row = link::CreateMockSignalRow(b, signal, false);
  const auto rows = b.CreateVector(&row, 1U);
  const auto binding = b.CreateString("binding-1");
  const auto node = b.CreateString("n1");
  const auto start_index = b.CreateString(index);
  return link::CreateMockIoNodeStart(b, link::MockIoNodeStartSchema::v3, binding, 3U, kRun, node, 1U, start_index,
                                     rows);
}
/// Script()'s occurrence (binding, claim, run, node, attempt, index) as
/// text, after `schema`.
[[nodiscard]] std::string Occurrence(const std::string &schema, const char *index = "1") {
  return schema + "|binding-1|3|" + std::to_string(kRun) + "|n1|1|" + index;
}
/// Script() as today's start request describes it (Describe below).
[[nodiscard]] std::string ScriptRequest(const char *index = "1") {
  return Occurrence(link::EnumNameMockIoNodeStartSchema(link::MockIoNodeStartSchema::v3), index) +
         "|[io1/ready:0:-]";
}

/// io query_target of `ready`, with its script when `scripted`.
Body Read(const bool scripted) {
  return [scripted](Fbb &b) {
    const auto binding = b.CreateString("binding-1");
    const auto signal = Signal(b, "ready");
    const auto query = link::CreateIoSignalQuery(b, link::TargetObservationQuerySchema::v3, binding, signal);
    const auto read = link::CreateQueryTargetCommand(b, link::TargetObservationQuery::io_signal, query.Union());
    const auto mock = scripted ? Script(b) : Offset<link::MockIoNodeStart>();
    return link::CreateIoQueryTargetMembers(b, read, mock).Union();
  };
}
/// register_io_watch of the node's `ready`, with its script `index` if any.
Body RegisterWatch(const char *index = nullptr) {
  return [index](Fbb &b) {
    const auto binding = b.CreateString("binding-1");
    const auto node = b.CreateString("n1");
    const auto signal = Signal(b, "ready");
    const auto condition = link::CreateIoWatchCondition(b, link::IoWatchConditionKind::level, true);
    const auto request = link::CreateIoWatchRequest(b, link::IoWatchRequestSchema::v4, binding, 3U, kRun, node, 1U,
                                                    signal, condition, link::WatchTrigger::level);
    const auto mock = index != nullptr ? Script(b, index) : Offset<link::MockIoNodeStart>();
    const auto attribution = Attribution(b);
    return link::CreateRegisterIoWatchMembers(b, attribution, request, mock).Union();
  };
}
/// A release naming the registration {"1", `id`}; `keep` at a Halt's resume.
Body ReleaseWatch(const std::string &id, const std::optional<bool> keep = std::nullopt) {
  return [id, keep](Fbb &b) {
    const auto generation = b.CreateString("1");
    const auto registration_id = b.CreateString(id);
    const auto scope = link::CreateIoWatchScope(b, kRun, link::CreateNodeAddress(b, 1U, b.CreateString("n1")));
    const auto registration = link::CreateIoWatchRegistration(b, generation, registration_id, scope);
    const auto attribution = Attribution(b);
    return link::CreateReleaseIoWatchMembers(b, attribution, registration, flatbuffers::nullopt,
                                             keep ? flatbuffers::Optional<bool>(*keep) : flatbuffers::nullopt)
        .Union();
  };
}
/// An interrupt motion's submit with its script.
Body ScriptedSubmit(const std::uint64_t id) {
  return [id](Fbb &b) {
    const auto key = core::RequestKeyText(core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, id));
    const auto context = link::CreateRequestContext(b, b.CreateString(key), b.CreateString("manyforge_behavior"));
    const auto revision = b.CreateString("program-revision");
    const auto binding = b.CreateString("binding-1");
    const auto graph = b.CreateString("graph");
    const auto bundle = b.CreateString("bundle");
    const auto participants = b.CreateVector(std::vector<Offset<link::OperationIntentParticipant>>{});
    const auto operation =
        link::CreateOperationIntent(b, context, revision, binding, kRun, graph, bundle, 0, participants);
    const auto attribution = Attribution(b);
    const auto submit = link::CreateSubmitCommand(b, attribution, operation);
    const auto mock = Script(b);
    return link::CreateSubmitMembers(b, submit, mock).Union();
  };
}
Body OpenRun() {
  return [](Fbb &b) {
    const auto revision = b.CreateString("program-revision");
    const auto binding = b.CreateString("binding-1");
    const auto bundle = b.CreateString("bundle");
    const auto graph = b.CreateString("graph");
    return link::CreateOpenRunMembers(b, link::ProgramRunExecutionCaptureSchema::v2, 3U, kRun, revision, binding,
                                      bundle, graph, 5U)
        .Union();
  };
}
Body CloseRun() {
  return [](Fbb &b) { return link::CreateCloseRunMembers(b, kRun).Union(); };
}

/// A START's acknowledgement as text: status, occurrence, started_at_ns and
/// its signal rows.
[[nodiscard]] std::string Describe(const link::StartMockIoNodeSimulationReply *start) {
  if (start == nullptr) return "null";
  std::string text = std::string(link::EnumNameMockSimulationStartStatus(start->status())) + "|" +
                     Str(start->program_binding_id()) + "|" + std::to_string(start->claim_generation()) + "|" +
                     std::to_string(start->program_run_id()) + "|" + Str(start->node_instance_id()) + "|" +
                     std::to_string(start->node_attempt_id()) + "|" + Str(start->node_start_index()) + "|" +
                     Str(start->started_at_ns()) + "|[";
  if (start->signals() != nullptr)
    for (const auto *row : *start->signals())
      text += Str(row->signal()->component_id()) + "/" + Str(row->signal()->signal_name()) + ":" +
              link::EnumNameMockSimulationSignalStatus(row->status()) + ",";
  return text + "]";
}

// ---------------------------------------------------------------------------
// Answer frames (the link's side)

struct Frame {
  enum Kind { kAccepted, kResult, kRefusal } kind{kResult};
  std::uint64_t request_id{};
  std::string bytes;
  std::string code;

  [[nodiscard]] const link::L1Frame *root() const { return flatbuffers::GetRoot<link::L1Frame>(bytes.data()); }
  template <class T>
  [[nodiscard]] const T *Accepted(const link::L1Accepted arm) const {
    const auto *accepted = bytes.empty() ? nullptr : root()->message_as_accepted();
    if (accepted == nullptr || accepted->value_type() != arm) {
      ADD_FAILURE() << "request " << request_id << ": no accepted arm " << link::EnumNameL1Accepted(arm);
      return nullptr;
    }
    return static_cast<const T *>(accepted->value());
  }
  template <class T>
  [[nodiscard]] const T *Result(const link::L1Result arm) const {
    const auto *result = bytes.empty() ? nullptr : root()->message_as_result();
    if (result == nullptr || result->value_type() != arm) {
      ADD_FAILURE() << "request " << request_id << ": no result arm " << link::EnumNameL1Result(arm) << " " << code;
      return nullptr;
    }
    return static_cast<const T *>(result->value());
  }
  /// The result frame's Mock START (BATCH-050-ROWS-2 B1: a refusal's).
  [[nodiscard]] const link::StartMockIoNodeSimulationReply *frame_mock_simulation() const {
    const auto *result = bytes.empty() ? nullptr : root()->message_as_result();
    return result != nullptr ? result->mock_simulation() : nullptr;
  }
};

class Link {
 public:
  er::EngineRequestRouter::Sink Sink() {
    return er::EngineRequestRouter::Sink{
        [this](std::string bytes) {
          Frame frame;
          frame.bytes = std::move(bytes);
          if (const auto *accepted = frame.root()->message_as_accepted()) {
            frame.kind = Frame::kAccepted;
            frame.request_id = accepted->request_id();
          } else if (const auto *result = frame.root()->message_as_result()) {
            frame.request_id = result->request_id();
            if (result->error() != nullptr) {
              frame.kind = Frame::kRefusal;
              frame.code = Str(result->error()->code());
            }
          }
          Push(std::move(frame));
          return true;
        },
        [this](std::uint64_t id, const el::LinkErrorIn &error) {
          Push(Frame{Frame::kRefusal, id, {}, std::string(error.code)});
          return true;
        },
        [](const std::string &) {}, [](const std::string &) {}};
  }
  std::optional<Frame> Next(std::uint64_t request_id) {
    std::unique_lock lock(mutex_);
    std::optional<Frame> found;
    ready_.wait_for(lock, kBound, [&] {
      for (auto it = frames_.begin(); it != frames_.end(); ++it) {
        if (it->request_id != request_id) continue;
        found = std::move(*it);
        frames_.erase(it);
        return true;
      }
      return false;
    });
    return found;
  }
  bool Silent(std::uint64_t request_id) {
    const std::lock_guard lock(mutex_);
    return std::none_of(frames_.begin(), frames_.end(),
                        [&](const Frame &frame) { return frame.request_id == request_id; });
  }

 private:
  void Push(Frame frame) {
    {
      const std::lock_guard lock(mutex_);
      frames_.push_back(std::move(frame));
    }
    ready_.notify_all();
  }
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Frame> frames_;
};

// ---------------------------------------------------------------------------
// Today's Kernel and surface, scripted

[[nodiscard]] core::OperationStateDTO Completed(const std::uint64_t operation) {
  const core::OperationNumber id(operation);
  return core::OperationStateDTO{.operation_id = id,
                                 .operation_revision = core::OperationRevision(2U),
                                 .program_binding_id = core::ProgramBindingId("binding-1"),
                                 .program_run_id = core::ProgramRunNumber(kRun),
                                 .state = core::OperationStateKind::kCompleted,
                                 .participants = {},
                                 .updated_at_ns = 0,
                                 .stop_event_id = std::nullopt,
                                 .runtime_scale_generation = std::nullopt,
                                 .journal_capture_order = 0U,
                                 .preemption = std::nullopt,
                                 .motion_takeover = std::nullopt};
}

class FakeHost final : public EngineHost {
 public:
  struct Call {
    link::Command command{link::Command::NONE};
    /// start/end_mock_io_node_simulation: its request as text.
    std::string request;
    /// start/end_mock_io_node_simulation: its attribution's transport.
    std::string transport;
  };

  // Scripts.
  std::map<link::Command, core::ErrorDTO> refusals;  // by today's command
  /// The START's acknowledgement: its rows (the request's occurrence echoed).
  std::vector<std::pair<std::string, link::MockSimulationSignalStatus>> start_rows;
  std::string started_at_ns{"1000000"};
  std::uint64_t next_operation{100U};
  std::map<std::uint64_t, MotionEndRead> ended;

  std::vector<Call> Calls() {
    const std::lock_guard lock(mutex_);
    return calls_;
  }
  std::vector<std::string> Commands() {
    std::vector<std::string> commands;
    for (const auto &call : Calls()) commands.emplace_back(link::EnumNameCommand(call.command));
    return commands;
  }
  std::size_t Count(const link::Command command) {
    const auto calls = Calls();
    return static_cast<std::size_t>(
        std::count_if(calls.begin(), calls.end(), [&](const Call &call) { return call.command == command; }));
  }
  std::optional<Call> Last(const link::Command command) {
    std::optional<Call> found;
    for (auto &call : Calls())
      if (call.command == command) found = std::move(call);
    return found;
  }
  /// The last acknowledgement answered, as Describe() writes it.
  std::string LastStart() {
    const std::lock_guard lock(mutex_);
    return last_start_;
  }

  ReplyOutcome Run(const link::Command type, const void *body, const Lane, Builder &b,
                   std::stop_token) noexcept override {
    Call call{type, {}, {}};
    if (type == link::Command::start_mock_io_node_simulation) {
      const auto *start = static_cast<const link::StartMockIoNodeSimulationCommand *>(body);
      const auto *request = start->request();
      call.request = std::string(link::EnumNameMockIoNodeStartSchema(request->schema_version())) + "|" +
                     Str(request->program_binding_id()) + "|" + std::to_string(request->claim_generation()) + "|" +
                     std::to_string(request->program_run_id()) + "|" + Str(request->node_instance_id()) + "|" +
                     std::to_string(request->node_attempt_id()) + "|" + Str(request->node_start_index()) + "|[";
      for (const auto *row : *request->signals())
        call.request += Str(row->signal()->component_id()) + "/" + Str(row->signal()->signal_name()) + ":" +
                        (row->start_value() ? "1" : "0") + ":" +
                        (row->change() != nullptr ? std::to_string(row->change()->after_ms()) : std::string("-"));
      call.request += "]";
      call.transport = link::EnumNameAttributionTransport(start->attribution()->transport());
    } else if (type == link::Command::end_mock_io_node_simulation) {
      const auto *end = static_cast<const link::EndMockIoNodeSimulationCommand *>(body);
      const auto *request = end->request();
      call.request = std::string(link::EnumNameMockIoNodeEndSchema(request->schema_version())) + "|" +
                     Str(request->program_binding_id()) + "|" + std::to_string(request->claim_generation()) + "|" +
                     std::to_string(request->program_run_id()) + "|" + Str(request->node_instance_id()) + "|" +
                     std::to_string(request->node_attempt_id()) + "|" + Str(request->node_start_index());
      call.transport = link::EnumNameAttributionTransport(end->attribution()->transport());
    }
    {
      const std::lock_guard lock(mutex_);
      calls_.push_back(call);
    }
    if (const auto refused = refusals.find(type); refused != refusals.end())
      return host_detail::Refuse(refused->second);
    const auto ok = [](const Offset<void> value) -> ReplyOutcome { return ReplyValue{link::Reply::NONE, value}; };
    switch (type) {
      case link::Command::start_mock_io_node_simulation: {
        // The surface echoes the request's occurrence (execution_host_surface.cpp).
        const auto *request = static_cast<const link::StartMockIoNodeSimulationCommand *>(body)->request();
        std::vector<Offset<link::MockSimulationSignalAck>> rows;
        for (const auto &[name, status] : start_rows)
          rows.push_back(link::CreateMockSimulationSignalAck(b, Signal(b, name.c_str()), status));
        const auto signals = b.CreateVector(rows);
        const auto binding = b.CreateString(Str(request->program_binding_id()));
        const auto node = b.CreateString(Str(request->node_instance_id()));
        const auto index = b.CreateString(Str(request->node_start_index()));
        const auto started = b.CreateString(started_at_ns);
        const auto reply = link::CreateStartMockIoNodeSimulationReply(
            b, link::MockSimulationStartStatus::accepted, binding, request->claim_generation(),
            request->program_run_id(), node, request->node_attempt_id(), index, started, signals);
        {
          const std::lock_guard lock(mutex_);
          last_start_ = std::string("accepted|") + Str(request->program_binding_id()) + "|" +
                        std::to_string(request->claim_generation()) + "|" + std::to_string(request->program_run_id()) +
                        "|" + Str(request->node_instance_id()) + "|" + std::to_string(request->node_attempt_id()) +
                        "|" + Str(request->node_start_index()) + "|" + started_at_ns + "|[";
          for (const auto &[name, status] : start_rows)
            last_start_ += "io1/" + name + ":" + link::EnumNameMockSimulationSignalStatus(status) + ",";
          last_start_ += "]";
        }
        return ok(reply.Union());
      }
      case link::Command::submit: {
        std::uint64_t operation{};
        {
          const std::lock_guard lock(mutex_);
          operation = next_operation++;
        }
        const auto *submit = static_cast<const link::SubmitCommand *>(body);
        const auto key = b.CreateString(Str(submit->operation()->request_context()->request_key()));
        const auto assignments = b.CreateVector(std::vector<Offset<link::ParticipantAssignment>>{});
        const auto accepted = link::CreateOperationAccepted(b, 11, operation, 1U, assignments,
                                                            link::RequestReplayStatus::accepted_new, key);
        const auto tcp = b.CreateVector(std::vector<Offset<link::ActiveTcpRobot>>{});
        return ok(link::CreateSubmitReply(b, accepted, tcp, 3U).Union());
      }
      case link::Command::register_io_watch: {
        const auto generation = b.CreateString("1");
        const auto registration_id = b.CreateString("1");
        const auto scope = link::CreateIoWatchScope(b, kRun, link::CreateNodeAddress(b, 1U, b.CreateString("n1")));
        const auto registration = link::CreateIoWatchRegistration(b, generation, registration_id, scope);
        const auto result = link::CreateIoWatchResult(b, link::IoWatchState::pending);
        return ok(link::CreateRegisterIoWatchReply(b, registration, result).Union());
      }
      case link::Command::query_target: {
        const auto name = b.CreateString("ready");
        const auto source = b.CreateString("source");
        const auto continuity = b.CreateString("0");
        const auto observation = link::CreateIoSignalObservation(b, 0, name, link::IoValueType::bool_, true,
                                                                 link::IoSignalQuality::fresh, source, 0, 0,
                                                                 flatbuffers::nullopt, continuity);
        const auto binding = b.CreateString("binding-1");
        const auto schema = b.CreateString("manyforge.target_observation.v3");
        const auto signal = Signal(b, "ready");
        const auto value = link::CreateIoSignalTargetObservation(b, 1U, binding, schema, signal, observation);
        return ok(link::CreateQueryTargetReply(b, link::TargetObservation::io_signal, value.Union()).Union());
      }
      default: return ok(Empty(b));
    }
  }
  std::optional<MotionEndRead> MotionEnd(std::uint64_t operation_id) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = ended.find(operation_id);
    if (found == ended.end()) return std::nullopt;
    return found->second;
  }
  std::optional<core::ErrorDTO> CancelMotion(std::uint64_t, const core::RequestKey &,
                                             const link::RequestAttribution *) noexcept override {
    return std::nullopt;
  }
  std::optional<ServoGraspCheck> GraspCheckOf(const link::SubmitCommand &) noexcept override { return std::nullopt; }
  bool ReadServoGrasp(const ServoGraspCheck &) noexcept override { return false; }
  std::variant<std::optional<core::Pose3DTO>, core::ErrorDTO> StopTcpPose(const core::ParticipantFinalStateDTO &,
                                                                          std::string_view) noexcept override {
    return std::optional<core::Pose3DTO>{};
  }
  std::optional<StopEndRead> StopEnd(std::uint64_t) noexcept override { return std::nullopt; }
  std::optional<ControlEndRead> ControlEnd(std::uint64_t, const core::RequestKey &, std::uint64_t) noexcept override {
    return std::nullopt;
  }
  std::variant<Offset<link::PlanningJob>, core::ErrorDTO> PlanJob(link::Command, const void *, Builder &,
                                                                  const JobAccepted &,
                                                                  std::stop_token) noexcept override {
    return Error("engine_request_not_available", "not wired");
  }
  std::variant<OpenRunRead, core::ErrorDTO> OpenRun(std::uint64_t, const link::OpenRunMembers &,
                                                    er::RunCapacities &capacities) noexcept override {
    capacities.any_node = 64U;
    capacities.run_scope = 64U;
    capacities.addressed[er::ElementKey{er::ElementKind::kRobot, "r1", "arm"}] = 64U;
    capacities.addressed[er::ElementKey{er::ElementKind::kIo, "io1", {}}] = 64U;
    OpenRunRead read;
    read.claim_generation = 3U;
    read.nodes = 4U;
    return read;
  }
  std::optional<core::ErrorDTO> CloseRunGate() noexcept override { return std::nullopt; }
  std::optional<core::ErrorDTO> RetireRunOperations(std::uint64_t, std::stop_token) noexcept override {
    return std::nullopt;
  }
  std::variant<std::uint64_t, core::ErrorDTO> RegisterRuleWatch(std::uint64_t, std::string_view,
                                                                core::IoGlobalRuleState, bool,
                                                                bool) noexcept override {
    return std::uint64_t{5U};
  }
  void ReleaseRuleWatch(std::uint64_t) noexcept override {}
  void ReleaseRunRuleWatches(std::uint64_t) noexcept override {}
  engine_facts::WatchRead RuleWatchReader(std::uint64_t) override {
    return [] { return std::optional<engine_facts::WatchMet>{}; };
  }
  engine_facts::WatchRead IoWatchReader(const link::IoWatchRegistration &) override {
    return [] { return std::optional<engine_facts::WatchMet>{}; };
  }
  engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t, const link::PublishProgramBbkeysCommand &) override {
    return [] { return false; };
  }
  std::variant<PneumaticPlan, core::ErrorDTO> ResolvePneumatic(std::uint64_t,
                                                               const link::GripperCommandMembers &) noexcept override {
    return Error("engine_request_not_available", "not wired");
  }
  std::optional<core::ErrorDTO> AdmitValves(const PneumaticPlan &) noexcept override { return std::nullopt; }
  bool NodeHeld(std::uint64_t, const NodeKey &) noexcept override { return false; }
  std::variant<link::ActionOutcome, core::ErrorDTO> WriteValve(std::uint64_t, const NodeKey &,
                                                               const PneumaticValve &) noexcept override {
    return link::ActionOutcome::succeeded;
  }
  std::variant<bool, core::ErrorDTO> AwaitInput(std::uint64_t, const NodeKey &, const PneumaticInput &,
                                                std::optional<std::chrono::steady_clock::time_point>,
                                                std::stop_token) noexcept override {
    return true;
  }
  std::variant<bool, core::ErrorDTO> ReadInput(std::uint64_t, const NodeKey &,
                                               const PneumaticInput &) noexcept override {
    return true;
  }
  std::variant<LogicalPositionEnd, core::ErrorDTO> RecordLogicalPosition(const link::SubmitCommand &,
                                                                         std::stop_token) noexcept override {
    return LogicalPositionEnd{link::MotionOutcome::succeeded, std::nullopt};
  }
  bool Dwell(std::chrono::nanoseconds, std::stop_token cancel) noexcept override {
    return !cancel.stop_requested();
  }
  std::variant<SimulationEnd, core::ErrorDTO> Simulate(link::L1Request, const void *,
                                                       std::stop_token) noexcept override {
    return Error("engine_request_not_available", "not wired");
  }

 private:
  std::mutex mutex_;
  std::vector<Call> calls_;
  std::string last_start_;
};

FactHooks Hooks() {
  FactHooks hooks;
  hooks.bind_operation = [](std::uint64_t, std::uint64_t) {};
  hooks.bind_watch = [](std::uint64_t, engine_facts::WatchRead) {};
  hooks.bind_planning_job = [](std::uint64_t, std::string) {};
  hooks.note_value_source_pending = [](std::uint64_t, engine_facts::ReadyProbe) {};
  hooks.open_run = [](std::uint64_t, std::uint32_t) {};
  hooks.close_run = [](std::uint64_t) {};
  hooks.add_frame_slots = [](std::size_t) {};
  hooks.remove_frame_slots = [](std::size_t) {};
  hooks.current_facts = [](RoutedRequest, Reply) {};
  return hooks;
}

/// The router, the tables and the fakes; the run is opened first.
class MockBench : public ::testing::Test {
 protected:
  MockBench() : elements_(host, Hooks(), signal_), router(link.Sink(), elements_.Handlers(), 2U) {
    elements_.Attach(router);
  }
  void SetUp() override {
    Route(1U, Row::run_open_run, Kind(), OpenRun(), std::nullopt);
    const auto opened = link.Next(1U);
    ASSERT_TRUE(opened);
    ASSERT_EQ(opened->kind, Frame::kResult);
  }
  void Route(const std::uint64_t id, const Row row, const Target &element, const Body &body = {},
             const std::optional<std::string> &node = std::string("n1")) {
    router.Route(Req(id, row, element, body, node));
  }
  Frame Expect(std::uint64_t id, Frame::Kind kind) {
    auto frame = link.Next(id);
    EXPECT_TRUE(frame) << "request " << id;
    if (!frame) return Frame{};
    EXPECT_EQ(frame->kind, kind) << "request " << id << " " << frame->code;
    return *frame;
  }
  std::string Refused(std::uint64_t id) { return Expect(id, Frame::kRefusal).code; }
  /// The read's result's `mock_simulation` (null when none or no result).
  const link::StartMockIoNodeSimulationReply *ReadScript(const Frame &frame) {
    const auto *value = frame.Result<link::IoQueryTargetResult>(link::L1Result::io_query_target);
    return value != nullptr ? value->mock_simulation() : nullptr;
  }
  /// The watch's acceptance's `mock_simulation`.
  const link::StartMockIoNodeSimulationReply *WatchScript(const Frame &frame) {
    const auto *value = frame.Accepted<link::RegisterIoWatchAccepted>(link::L1Accepted::io_register_io_watch);
    return value != nullptr ? value->mock_simulation() : nullptr;
  }
  /// Ends operation `operation` completed and pumps until it ended.
  void End(std::uint64_t operation) {
    {
      MotionEndRead end;
      end.state = Completed(operation);
      host.ended[operation] = std::move(end);
    }
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (true) {
      const auto seen = signal_.Generation();
      if (elements_.Pump()) return;
      if (std::chrono::steady_clock::now() >= deadline) {
        ADD_FAILURE() << "operation " << operation << " never ended";
        return;
      }
      static_cast<void>(signal_.WaitAfter(seen, deadline, {}));
    }
  }

  core::ExecutionEventChangeSignal signal_;
  FakeHost host;
  Link link;
  EngineElements elements_;
  er::EngineRequestRouter router;
};

using Commands_t = std::vector<std::string>;

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_one_send_per_attempt_before_the_action
// and ::test_an_instant_read_invokes_on_the_same_tick_after_the_ack (io_read):
// the script is started once, before the read; the read carries no script
// (by type: today's QueryTargetCommand has no script member, C7); the script
// ends after the read's result.
TEST_F(MockBench, OneStartBeforeTheReadThenItsEnd) {
  Route(2U, Row::io_query_target, Io(), Read(true));
  EXPECT_NE(ReadScript(Expect(2U, Frame::kResult)), nullptr);  // the START's answer
  EXPECT_EQ(host.Commands(),
            (Commands_t{"start_mock_io_node_simulation", "query_target", "end_mock_io_node_simulation"}));
  const auto start = host.Last(link::Command::start_mock_io_node_simulation);
  ASSERT_TRUE(start);
  EXPECT_EQ(start->request, ScriptRequest());
  EXPECT_EQ(start->transport, "internal");
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_end_wire_is_the_start_occurrence_with_its_schema:
// the END is the START's occurrence (binding, claim, run, node, attempt,
// index) with `manyforge.mock_io_node_end.v2`, without the rows (by type:
// MockIoNodeEndRequest has none).
TEST_F(MockBench, TheEndIsTheStartsOccurrenceWithItsSchema) {
  Route(2U, Row::io_query_target, Io(), Read(true));
  EXPECT_NE(ReadScript(Expect(2U, Frame::kResult)), nullptr);  // the START's answer
  const auto end = host.Last(link::Command::end_mock_io_node_simulation);
  ASSERT_TRUE(end);
  EXPECT_EQ(end->request, Occurrence(link::EnumNameMockIoNodeEndSchema(link::MockIoNodeEndSchema::v2)));
  EXPECT_EQ(std::count(end->request.begin(), end->request.end(), '|'), 6);  // its 7 members
}

// Spec 260: the acknowledged START's answer (its applied and inactive rows,
// `started_at_ns`) rides as `mock_simulation` on the request's first answer
// frame (a read's result, a watch's acceptance) and on no later one; a
// refused START is the request's refusal.
TEST_F(MockBench, TheAcknowledgedStartsAnswerRidesOnTheRequestsFirstAnswer) {
  host.start_rows = {{"ready", link::MockSimulationSignalStatus::applied},
                     {"door", link::MockSimulationSignalStatus::inactive}};
  Route(2U, Row::io_query_target, Io(), Read(true));
  const Frame read = Expect(2U, Frame::kResult);
  ASSERT_NE(ReadScript(read), nullptr);
  const auto answer = host.LastStart();
  EXPECT_EQ(Describe(ReadScript(read)), answer);
  EXPECT_TRUE(link.Silent(2U));

  Route(3U, Row::io_register_io_watch, Io(), RegisterWatch("2"));
  const Frame accepted = Expect(3U, Frame::kAccepted);
  ASSERT_NE(WatchScript(accepted), nullptr);
  const auto *registered = accepted.Accepted<link::RegisterIoWatchAccepted>(link::L1Accepted::io_register_io_watch);
  ASSERT_NE(registered, nullptr);
  EXPECT_NE(registered->registration(), nullptr);  // its own value kept
  Route(4U, Row::io_release_io_watch, Io(), ReleaseWatch("1"));
  const Frame watch_end = Expect(3U, Frame::kResult);
  EXPECT_NE(watch_end.Result<link::RegisterIoWatchResult>(link::L1Result::io_register_io_watch), nullptr);
  EXPECT_EQ(watch_end.frame_mock_simulation(), nullptr);
  Expect(4U, Frame::kResult);

  host.refusals[link::Command::start_mock_io_node_simulation] =
      Error("mock_simulation_stale", "stale", {{"reason", "mock_simulation_stale"}});
  Route(5U, Row::io_query_target, Io(), Read(true));
  const Frame start_refused = Expect(5U, Frame::kRefusal);
  EXPECT_EQ(start_refused.code, "mock_simulation_refused");
  EXPECT_EQ(start_refused.frame_mock_simulation(), nullptr);  // no START acknowledged
  EXPECT_TRUE(link.Silent(5U));

  // A request refused after its START was acknowledged names the START on
  // its refusal.
  host.refusals.erase(link::Command::start_mock_io_node_simulation);
  host.refusals[link::Command::query_target] = Error("io_source_unavailable", "no reading");
  Route(6U, Row::io_query_target, Io(), Read(true));
  const Frame refused = Expect(6U, Frame::kRefusal);
  EXPECT_EQ(refused.code, "io_source_unavailable");
  ASSERT_NE(refused.frame_mock_simulation(), nullptr);
  EXPECT_EQ(Describe(refused.frame_mock_simulation()), host.LastStart());
  EXPECT_EQ(host.LastStart(), answer);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_an_empty_or_absent_mock_simulation_sends_nothing
TEST_F(MockBench, ARequestWithoutAScriptMakesNoMockCall) {
  Route(2U, Row::io_query_target, Io(), Read(false));
  Expect(2U, Frame::kResult);
  EXPECT_EQ(host.Commands(), (Commands_t{"query_target"}));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_closed_refusal_fails_the_node_without_acting
// and ::test_native_port_maps_a_closed_refusal, ::test_wire_error_keeps_its_code_and_details:
// a refused start is the request's `mock_simulation_refused`, nothing is
// done and nothing ended.
TEST_F(MockBench, AClosedRefusalFailsTheRequestWithoutActing) {
  host.refusals[link::Command::start_mock_io_node_simulation] =
      Error("mock_simulation_stale", "Node Mock simulation start conflicts with its current attempt",
            {{"reason", "mock_simulation_stale"}});
  Route(2U, Row::io_query_target, Io(), Read(true));
  EXPECT_EQ(Refused(2U), "mock_simulation_refused");
  EXPECT_EQ(host.Commands(), (Commands_t{"start_mock_io_node_simulation"}));
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_refused_end_stays_pending_and_is_resent_until_acked
// (its `unsupported_capability` parameter, for the START): an I/O service
// without node Mock simulation (iio_signal_service.hpp's default) refuses
// the start; the request is `mock_simulation_refused` and nothing is read.
TEST_F(MockBench, AServiceWithoutMockSimulationRefusesTheScriptAndReadsNothing) {
  host.refusals[link::Command::start_mock_io_node_simulation] =
      Error("unsupported_capability", "this run's I/O has no Mock simulation",
            {{"reason", "io_signal_service_unavailable"}});
  Route(2U, Row::io_query_target, Io(), Read(true));
  EXPECT_EQ(Refused(2U), "mock_simulation_refused");
  EXPECT_EQ(host.Commands(), (Commands_t{"start_mock_io_node_simulation"}));
}

// CHANGED-BY C7 (shared.fbs:209 `enum MockSimulationStartStatus : ubyte { accepted }`)
// test_mock_simulation_runner.py::test_wire_refuses_a_start_ack_that_accepts_nothing:
// an acknowledgement that accepts nothing is no start. The status has the
// one value `accepted`, and the host's generated encoder is the only
// producer (execution_host_surface.cpp:1134), so an acknowledgement with
// another status is inexpressible; a start that accepts nothing is the
// Kernel's typed refusal (AClosedRefusalFailsTheRequestWithoutActing).
TEST(MockSimulationStartAcknowledgement, AcceptsOnly) {
  EXPECT_EQ(link::MockSimulationStartStatus::MIN, link::MockSimulationStartStatus::accepted);
  EXPECT_EQ(link::MockSimulationStartStatus::MAX, link::MockSimulationStartStatus::accepted);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_end_is_sent_once_when_the_attempt_ends
// (io_wait): a watch's script ends at the watch's release, once; running is
// no end.
TEST_F(MockBench, AWatchsScriptEndsOnceAtItsRelease) {
  Route(2U, Row::io_register_io_watch, Io(), RegisterWatch("1"));
  EXPECT_NE(WatchScript(Expect(2U, Frame::kAccepted)), nullptr);  // the START's answer
  EXPECT_EQ(host.Commands(), (Commands_t{"start_mock_io_node_simulation", "register_io_watch"}));
  Route(3U, Row::io_release_io_watch, Io(), ReleaseWatch("1"));
  Expect(2U, Frame::kResult);
  Expect(3U, Frame::kResult);
  EXPECT_EQ(host.Count(link::Command::end_mock_io_node_simulation), 1U);
}

// OD-423 with O4 (engine node_actions.cpp WaitForInputAction::ResumeAfterHalt):
// a watch registered again after a Halt keeps its attempt's running script
// (the Halt paused it): no END at the release that says so, the next
// registration of the same attempt starts nothing and ends it at its own
// release. The releases are the run owner's requests (AfterResult,
// EventLoop::SendOwnerRequest): as on the wire, they name the run but no
// node; the script is kept by the released watch's own attempt.
TEST_F(MockBench, AScriptIsKeptAcrossAWatchRegisteredAgainAfterAHalt) {
  Route(2U, Row::io_register_io_watch, Io(), RegisterWatch("1"));
  EXPECT_NE(WatchScript(Expect(2U, Frame::kAccepted)), nullptr);  // the START's answer
  Route(3U, Row::io_release_io_watch, Io(), ReleaseWatch("1", true), std::nullopt);
  Expect(2U, Frame::kResult);
  Expect(3U, Frame::kResult);
  EXPECT_EQ(host.Count(link::Command::end_mock_io_node_simulation), 0U);
  Route(4U, Row::io_register_io_watch, Io(), RegisterWatch());
  Expect(4U, Frame::kAccepted);
  Route(5U, Row::io_release_io_watch, Io(), ReleaseWatch("1"), std::nullopt);
  Expect(4U, Frame::kResult);
  Expect(5U, Frame::kResult);
  EXPECT_EQ(host.Count(link::Command::start_mock_io_node_simulation), 1U);
  EXPECT_EQ(host.Count(link::Command::end_mock_io_node_simulation), 1U);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_end_is_sent_once_when_the_attempt_ends
// (interrupt_motion): an interrupt motion's script starts before its Start
// and ends with the operation; the submit carries no script (by type:
// today's SubmitCommand has no script member, C7).
TEST_F(MockBench, AnInterruptMotionsScriptEndsWithItsOperation) {
  Route(2U, Row::robot_submit, Robot(), ScriptedSubmit(2U));
  const auto accepted = Expect(2U, Frame::kAccepted);
  const auto *receipt = accepted.Accepted<link::SubmitAccepted>(link::L1Accepted::robot_submit);
  ASSERT_NE(receipt, nullptr);
  EXPECT_NE(receipt->mock_simulation(), nullptr);  // the START's answer
  EXPECT_EQ(host.Commands(), (Commands_t{"start_mock_io_node_simulation", "submit"}));
  End(100U);
  Expect(2U, Frame::kResult);
  EXPECT_EQ(host.Count(link::Command::end_mock_io_node_simulation), 1U);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_run_ends_once_its_pending_end_was_sent
// (the run's teardown): a script still running when the run closes is ended.
TEST_F(MockBench, CloseRunEndsAScriptStillRunning) {
  Route(2U, Row::io_register_io_watch, Io(), RegisterWatch("1"));
  EXPECT_NE(WatchScript(Expect(2U, Frame::kAccepted)), nullptr);  // the START's answer
  Route(3U, Row::run_close_run, Kind(), CloseRun(), std::nullopt);
  Expect(3U, Frame::kAccepted);
  Expect(3U, Frame::kResult);
  EXPECT_EQ(host.Count(link::Command::end_mock_io_node_simulation), 1U);
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
