// E5 element tables, one table-driven test per element (industrial
// execution model §1 E5, Test line: "one table-driven test per element covers
// every state and request pair, including quick successions (cancel, start,
// Stop); a slow request on one element adds no measurable delay to another").
//
// Each case drives a (state, request) pair or a rapid sequence of requests
// through the real router (S1.5) and the real element
// tables (S1.7) with typed L1 requests and the urgent Stop handoff. The state is
// set by the fake Kernel below; its replies are written by the host's own
// typed writers (execution_host_typed_values.hpp: WriteOperationAccepted,
// WriteStopAccepted, WriteIoOutputWriteResult,
// WriteProgramExecutionScope) and its ends are the host port's typed reads
// (MotionEndRead, StopEndRead) as EngineHostPort makes them, so a cell reads
// what the engine would read on L1 (AGENTS.md "Test stand-ins match real
// peers", C13). A cell's expected outcome cites its contract row; a row the
// contract leaves open is a TODO naming the question. Rows not built yet
// (`engine_request_not_available`) are not in the L1 schema (l1.fbs), so no
// frame can name them.
//
// Outcomes are written as the engine sees them:
//   "accepted"                 the request's acceptance (urgent for Stops)
//   "result:<outcome>"         its `result` (the arm's `outcome` or `status`,
//                              ":<code>" with an `error`, or "ok")
//   "refused:<code>[/<reason>]" its typed refusal (code, and reason when set)
// and a cell joins the frames of the requests it names with " | ".
//
// No sleeps: waits are bounded condition waits; ends are pumped explicitly.
#include "execution_host_engine_elements.hpp"
#include "execution_host_typed_values.hpp"
#include "urgent_stop_element_test_support.hpp"
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/run_routes.hpp>

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/program_execution_control.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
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
namespace codes = core::error_codes;
namespace catalog = manyforge::link::catalog;
using Fbb = flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;
using Row = link::L1Request;
using namespace std::chrono_literals;

constexpr auto kBound = 5000ms;
constexpr std::uint64_t kRun = 7U;

[[nodiscard]] std::string Str(const flatbuffers::String *text) { return text != nullptr ? text->str() : std::string{}; }

// ---------------------------------------------------------------------------
// Request frames (the engine's side)

using Body = std::function<Offset<void>(Fbb &)>;

/// An element of a request frame: robot and gripper by {component_id,
/// command_target_id}, an I/O device by component_id, the other kinds by
/// their row alone.
struct Target {
  std::optional<std::string> component;
  std::optional<std::string> target;
};
Target Robot(const char *component = "r1") { return {component, "arm"}; }
Target Gripper(const char *component = "g1") { return {component, "arm"}; }
Target Io(const char *component = "io1") { return {component, std::nullopt}; }
Target Kind() { return {}; }

[[nodiscard]] Offset<void> Empty(Fbb &b) { return Offset<void>(b.EndTable(b.StartTable())); }

/// One L1 request frame of row `row`, as the engine sends it.
el::ReceivedRequest Req(const std::uint64_t id, const Row row, const Target &element, const Body &body,
                        const std::optional<std::string> &node = std::string("n1"), const std::uint64_t attempt = 1U,
                        const std::optional<std::uint64_t> run = kRun) {
  Fbb b;
  const auto members = body ? body(b) : Empty(b);
  const auto component = element.component ? b.CreateString(*element.component) : Offset<flatbuffers::String>();
  const auto target = element.target ? b.CreateString(*element.target) : Offset<flatbuffers::String>();
  const auto named = link::CreateElement(b, component, target);
  Offset<link::NodeAddress> address;
  if (node) address = link::CreateNodeAddress(b, attempt, b.CreateString(*node));
  const auto frame = link::CreateL1RequestFrame(
      b, id, run ? flatbuffers::Optional<std::uint64_t>(*run) : flatbuffers::nullopt, address, named, row, members);
  b.Finish(link::CreateL1Frame(b, link::L1Message::request, frame.Union()), link::L1FrameIdentifier());
  return el::ReceivedRequest(el::Link::kL1,
                             std::string(reinterpret_cast<const char *>(b.GetBufferPointer()), b.GetSize()));
}

[[nodiscard]] Offset<link::RequestAttribution> Attribution(Fbb &b) {
  return link::CreateRequestAttribution(b, link::AttributionAssurance::unverified, 0,
                                        link::AttributionTransport::internal);
}
[[nodiscard]] Offset<link::RequestContext> Context(Fbb &b, const std::string_view key) {
  const auto request_key = b.CreateString(key);
  const auto label = b.CreateString("manyforge_behavior");
  return link::CreateRequestContext(b, request_key, label);
}
[[nodiscard]] Offset<link::SignalReference> Signal(Fbb &b, const char *component, const char *name) {
  const auto c = b.CreateString(component);
  const auto n = b.CreateString(name);
  return link::CreateSignalReference(b, c, n);
}
constexpr const char *kStopKey = "88000000000000070000000000000099";

/// The Program-derived request key of request `id` (class 8, part 0).
[[nodiscard]] core::RequestKey SubmitKeyOf(const std::uint64_t id) {
  return core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, id);
}
[[nodiscard]] Offset<link::SubmitCommand> SubmitCommand(Fbb &b, const std::string_view key) {
  const auto context = Context(b, key);
  const auto revision = b.CreateString("program-revision");
  const auto binding = b.CreateString("binding");
  const auto graph = b.CreateString("graph");
  const auto bundle = b.CreateString("bundle");
  const auto participants = b.CreateVector(std::vector<Offset<link::OperationIntentParticipant>>{});
  const auto operation = link::CreateOperationIntent(b, context, revision, binding, kRun, graph, bundle, 0, participants);
  const auto attribution = Attribution(b);
  return link::CreateSubmitCommand(b, attribution, operation);
}
/// A robot or gripper `submit` with its request's own key.
Body Submit(const std::uint64_t id) {
  return [id](Fbb &b) {
    return link::CreateSubmitMembers(b, SubmitCommand(b, core::RequestKeyText(SubmitKeyOf(id)))).Union();
  };
}
/// A target `stop` (the Program Stop node's, OD-541): the engine's operation
/// query of the target; the host stops the operation it names.
Body TargetStop(const char *component = "r1") {
  return [component](Fbb &b) {
    const auto binding = b.CreateString("binding");
    const auto target = link::CreateTargetReference(b, b.CreateString(component), b.CreateString("arm"));
    const auto query = link::CreateOperationQuery(b, link::ProgramOperationQuerySchema::v3, binding, kRun, target);
    const auto context = Context(b, kStopKey);
    const auto reason = b.CreateString("node stop");
    return link::CreateTargetStopMembers(b, query, context, reason).Union();
  };
}
Body Cancel(const std::uint64_t target) {
  return [target](Fbb &b) { return link::CreateCancelMembers(b, target).Union(); };
}
/// A `set_io_output` naming its signal (the fake's gates read it).
Body Write(const char *signal) {
  return [signal](Fbb &b) {
    const auto id = b.CreateString(signal);
    const auto value = link::CreateValue(b, link::ValueKind::Bool, true);
    const auto request = link::CreateSetIoOutputRequest(b, id, value, link::IoOutputOrigin::program);
    return link::CreateSetIoOutputCommand(b, request).Union();
  };
}
/// The I/O element's read of its signal (an `io_signal` query).
Body IoQuery() {
  return [](Fbb &b) {
    const auto binding = b.CreateString("binding");
    const auto signal = Signal(b, "io1", "part_present");
    const auto query = link::CreateIoSignalQuery(b, link::TargetObservationQuerySchema::v3, binding, signal);
    const auto read = link::CreateQueryTargetCommand(b, link::TargetObservationQuery::io_signal, query.Union());
    return link::CreateIoQueryTargetMembers(b, read).Union();
  };
}
/// A gripper's status read.
Body GripperQuery(const char *component) {
  return [component](Fbb &b) {
    const auto binding = b.CreateString("binding");
    const auto target = link::CreateTargetReference(b, b.CreateString(component), b.CreateString("arm"));
    const auto query = link::CreateGripperStatusQuery(b, link::TargetObservationQuerySchema::v3, binding, target);
    return link::CreateQueryTargetCommand(b, link::TargetObservationQuery::gripper_status, query.Union()).Union();
  };
}
Body RegisterWatch(const link::WatchTrigger trigger = link::WatchTrigger::level) {
  return [trigger](Fbb &b) {
    const auto binding = b.CreateString("binding");
    const auto node = b.CreateString("n1");
    const auto signal = Signal(b, "io1", "part_present");
    const auto condition = link::CreateIoWatchCondition(b, link::IoWatchConditionKind::level, true);
    const auto request = link::CreateIoWatchRequest(b, link::IoWatchRequestSchema::v4, binding, 3U, kRun, node, 1U,
                                                    signal, condition, trigger);
    const auto attribution = Attribution(b);
    return link::CreateRegisterIoWatchMembers(b, attribution, request).Union();
  };
}
/// A release naming the fake's first registration {"1", "1"}.
Body ReleaseWatch() {
  return [](Fbb &b) {
    const auto generation = b.CreateString("1");
    const auto id = b.CreateString("1");
    const auto scope = link::CreateIoWatchScope(b, kRun, link::CreateNodeAddress(b, 1U, b.CreateString("n1")));
    const auto registration = link::CreateIoWatchRegistration(b, generation, id, scope);
    const auto attribution = Attribution(b);
    return link::CreateReleaseIoWatchMembers(b, attribution, registration).Union();
  };
}
/// A `publish_program_bbkeys` update of message sequence `sequence`.
Body Publish(const char *sequence = "1") {
  return [sequence](Fbb &b) {
    const auto binding = b.CreateString("binding");
    const auto message = b.CreateString(sequence);
    const auto values = b.CreateVector(std::vector<Offset<link::ProgramBlackboardValue>>{});
    const auto publication = link::CreateProgramBlackboardPublication(
        b, link::ProgramBlackboardPublicationSchema::v2, 3U, kRun, binding, 1U, 1U, message,
        link::ProgramBlackboardPublicationBody::update, link::CreateProgramBlackboardUpdate(b, values).Union());
    const auto attribution = Attribution(b);
    return link::CreatePublishProgramBbkeysCommand(b, attribution, publication).Union();
  };
}
/// The logical command's request key (class 4, internal part 0).
constexpr const char *kLogicalKey = "4000000000000004000000000000000a";
Body GripperCommand(const link::PneumaticPosition position) {
  return [position](Fbb &b) {
    const auto target = link::CreateTargetReference(b, b.CreateString("p1"), b.CreateString("arm"));
    const auto inputs = b.CreateVector(std::vector<Offset<link::PneumaticRequiredInput>>{});
    const auto logical = SubmitCommand(b, kLogicalKey);
    return link::CreateGripperCommandMembers(b, target, position, 0.0, inputs, logical).Union();
  };
}
Body SetRuleActive() {
  return [](Fbb &b) { return link::CreateSetRuleActiveCommand(b, b.CreateString("door"), true).Union(); };
}
[[nodiscard]] Offset<link::ProgramExecutionSelectionRequest> Selection(Fbb &b) {
  const auto context = Context(b, "88000000000000070000000000000077");
  const auto groups = b.CreateVector(std::vector<Offset<flatbuffers::String>>{});
  return link::CreateProgramExecutionSelectionRequest(b, link::ProgramExecutionSelectionSchema::v3, context, kRun,
                                                      groups);
}
Body StopProgramRun() {
  return [](Fbb &b) {
    const auto request = link::CreateProgramRunEndIntent(b, Context(b, "88000000000000070000000000000078"), kRun);
    const auto attribution = Attribution(b);
    return link::CreateStopProgramRunCommand(b, attribution, request).Union();
  };
}
Body StopProgramSelection() {
  return [](Fbb &b) {
    const auto request = Selection(b);
    const auto attribution = Attribution(b);
    return link::CreateStopProgramSelectionCommand(b, attribution, request).Union();
  };
}
Body ReleaseProgramSelection() {
  return [](Fbb &b) {
    const auto request = Selection(b);
    const auto attribution = Attribution(b);
    return link::CreateReleaseProgramSelectionCommand(b, attribution, request, 1U).Union();
  };
}
Body ReleaseHalt() {
  return [](Fbb &b) {
    const auto attribution = Attribution(b);
    return link::CreateReleaseHaltCommand(b, attribution, kRun, 1U).Union();
  };
}
Body CellStop() {
  return [](Fbb &b) {
    const auto request = link::CreateFullStopIntent(b, Context(b, "88000000000000070000000000000079"));
    const auto attribution = Attribution(b);
    return link::CreateCellStopCommand(b, attribution, request).Union();
  };
}
Body OpenRun() {
  return [](Fbb &b) {
    const auto revision = b.CreateString("program-revision");
    const auto binding = b.CreateString("binding");
    const auto bundle = b.CreateString("bundle");
    const auto graph = b.CreateString("graph");
    return link::CreateOpenRunMembers(b, link::ProgramRunExecutionCaptureSchema::v2, 3U, kRun, revision, binding,
                                      bundle, graph, el::RunRoutes(1U))
        .Union();
  };
}
Body CloseRun() {
  return [](Fbb &b) { return link::CreateCloseRunMembers(b, kRun).Union(); };
}

/// A run request (no node).
el::ReceivedRequest RunReq(const std::uint64_t id, const Row row, const Body &body) {
  return Req(id, row, Kind(), body, std::nullopt);
}

/// The request key a `submit` body names (the fake's gates read it).
[[nodiscard]] std::string SubmitKey(const void *body) {
  const auto *submit = static_cast<const link::SubmitCommand *>(body);
  if (submit == nullptr || submit->operation() == nullptr || submit->operation()->request_context() == nullptr)
    return {};
  return Str(submit->operation()->request_context()->request_key());
}
/// Whether a `set_io_output` body names `signal`.
[[nodiscard]] bool Names(const void *body, const std::string_view signal) {
  const auto *write = static_cast<const link::SetIoOutputCommand *>(body);
  return write != nullptr && write->request() != nullptr && Str(write->request()->signal_id()) == signal;
}
/// A `publish_program_bbkeys` body's message sequence.
[[nodiscard]] std::string Sequence(const void *body) {
  const auto *publish = static_cast<const link::PublishProgramBbkeysCommand *>(body);
  return publish != nullptr && publish->request() != nullptr ? Str(publish->request()->message_sequence())
                                                             : std::string{};
}

// ---------------------------------------------------------------------------
// Answer frames (the link's side)

struct Frame {
  enum Kind { kAccepted, kResult, kRefusal } kind{kResult};
  std::uint64_t request_id{};
  /// The encoded frame; empty for a router refusal.
  std::string bytes;
  /// A refusal's code, and "/<reason>" when it carries one.
  std::string code;
};

/// A refusal as "<code>" or "<code>/<reason>": every cell names the exact refusal.
[[nodiscard]] std::string RefusalText(const std::string_view code,
                                      const std::optional<link::ErrorReason> reason) {
  std::string text(code);
  if (reason) text += std::string("/") + link::EnumNameErrorReason(*reason);
  return text;
}

/// A result frame's outcome text: the arm's `outcome` (or `status`), with
/// ":<code>" when it carries an `error`; "ok" for an arm without one.
[[nodiscard]] std::string ResultText(const link::L1ResultFrame &result) {
  const auto with = [](std::string outcome, const auto *error) {
    if (error != nullptr) outcome += ":" + Str(error->code());
    return outcome;
  };
  switch (result.value_type()) {
    case link::L1Result::target_submit: {
      const auto *value = static_cast<const link::SubmitResult *>(result.value());
      return with(link::EnumNameMotionOutcome(value->outcome()), value->error());
    }
    case link::L1Result::target_cancel:
    case link::L1Result::io_cancel:
    case link::L1Result::rules_cancel:
    case link::L1Result::values_cancel:
    case link::L1Result::planner_cancel:
    case link::L1Result::simulator_cancel:
      return link::EnumNameCancelOutcome(static_cast<const link::CancelResult *>(result.value())->outcome());
    case link::L1Result::withdrawn:
      return link::EnumNameWithdrawnOutcome(static_cast<const link::WithdrawnResult *>(result.value())->outcome());
    case link::L1Result::target_stop:
    case link::L1Result::run_stop_program_run:
    case link::L1Result::run_stop_program_selection:
    case link::L1Result::cell_cell_stop: {
      const auto *value = static_cast<const link::StopResult *>(result.value());
      return with(value->outcome().has_value() ? link::EnumNameStopEndOutcome(*value->outcome()) : "ok",
                  value->error());
    }
    case link::L1Result::target_gripper_command: {
      const auto *value = static_cast<const link::GripperCommandResult *>(result.value());
      return with(link::EnumNameGripperCommandOutcome(value->outcome()), value->error());
    }
    case link::L1Result::io_set_io_output: {
      const auto *value = static_cast<const link::SetIoOutputReply *>(result.value())->result();
      return with(link::EnumNameActionOutcome(value->outcome()), value->error());
    }
    case link::L1Result::io_register_io_watch:
      return link::EnumNameWatchOutcome(static_cast<const link::RegisterIoWatchResult *>(result.value())->outcome());
    case link::L1Result::values_publish_program_bbkeys:
      return link::EnumNameBlackboardAckStatus(
          static_cast<const link::PublishProgramBbkeysReply *>(result.value())->status());
    default: return "ok";
  }
}

/// The link side: frames in send order, taken with a bounded wait.
class Link {
 public:
  er::EngineRequestRouter::Sink Sink() {
    return er::EngineRequestRouter::Sink{
        [this](std::string bytes) {
          Frame frame;
          frame.bytes = std::move(bytes);
          const auto *root = flatbuffers::GetRoot<link::L1Frame>(frame.bytes.data());
          if (const auto *accepted = root->message_as_accepted()) {
            frame.kind = Frame::kAccepted;
            frame.request_id = accepted->request_id();
          } else if (const auto *result = root->message_as_result()) {
            frame.request_id = result->request_id();
            if (result->error() != nullptr) {
              frame.kind = Frame::kRefusal;
              const auto reason = result->error()->reason();
              frame.code = RefusalText(
                  Str(result->error()->code()),
                  reason ? std::optional<link::ErrorReason>(*reason) : std::nullopt);
            } else {
              frame.code = ResultText(*result);
            }
          }
          Push(std::move(frame));
          return true;
        },
        [this](std::uint64_t id, const el::LinkErrorIn &error) {
          Push(Frame{Frame::kRefusal, id, {}, RefusalText(error.code, error.reason)});
          return true;
        },
        [](const std::string &) {}, [](const std::string &) {},
        [this](const el::SelectionAnswer &answer) {
          const auto bytes = answer.encode(answer);
          if (bytes.empty()) return false;
          Push(Frame{Frame::kAccepted, answer.request_id, std::string(bytes), {}});
          return true;
        }};
  }
  std::optional<Frame> Next(std::uint64_t request_id, std::chrono::milliseconds bound = kBound) {
    std::unique_lock lock(mutex_);
    std::optional<Frame> found;
    ready_.wait_for(lock, bound, [&] {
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
  std::vector<std::uint64_t> Order() {
    const std::lock_guard lock(mutex_);
    return sent_;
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
      sent_.push_back(frame.request_id);
      frames_.push_back(std::move(frame));
    }
    ready_.notify_all();
  }
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Frame> frames_;
  std::vector<std::uint64_t> sent_;
};

/// A gate a fake call blocks on until the test opens it (bounded).
class Gate {
 public:
  void Wait() {
    std::unique_lock lock(mutex_);
    entered_ = true;
    changed_.notify_all();
    EXPECT_TRUE(changed_.wait_for(lock, kBound, [this] { return open_; }));
  }
  bool Entered() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, kBound, [this] { return entered_; });
  }
  void Open() {
    {
      const std::lock_guard lock(mutex_);
      open_ = true;
    }
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool entered_{};
  bool open_{};
};

// ---------------------------------------------------------------------------
// The Kernel's replies, by the host's own typed writers.

/// Today's typed refusal (the surface's ErrorDTO).
core::ErrorDTO Refusal(std::string_view code) { return core::MakeError(code); }
core::ErrorDTO Rejected(const core::ErrorReason reason) {
  return core::MakeError(codes::kExecutionRejected, reason);
}

/// Today's `submit` reply (execution_host_surface.cpp, the submit response):
/// the acceptance by `WriteOperationAccepted`; `active_tcp` is the
/// composition's baseline, empty here.
ReplyOutcome SubmitAccepted(Builder &b, const std::string &request_key, const std::uint64_t operation_id) {
  const auto key = core::ParseRequestKey(request_key);
  core::OperationAcceptedDTO accepted{key ? *key : SubmitKeyOf(operation_id),
                                      core::RequestReplayStatusDTO::kAcceptedNew,
                                      core::OperationNumber(operation_id),
                                      core::OperationRevision(1U),
                                      {},
                                      100};
  const auto written = typed_values::WriteOperationAccepted(b, accepted);
  const auto tcp = b.CreateVector(std::vector<Offset<link::ActiveTcpRobot>>{});
  return Ok(link::Reply::submit, link::CreateSubmitReply(b, written, tcp, 3U));
}

core::StopAcceptedDTO StopAcceptance() {
  core::StopAcceptedDTO accepted;
  accepted.request_key = core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, 900U);
  accepted.event_id = core::StopEventId(9U);
  return accepted;
}

/// The urgent surface sends StopAccepted, including for a selection whose
/// hold revision and node indices travel on L1.
ReplyOutcome StopAccepted(Builder &b, const link::Command type) {
  const auto written = typed_values::WriteStopAccepted(b, StopAcceptance());
  if (type == link::Command::stop_program_run)
    return Ok(link::Reply::stop_program_run, link::CreateStopProgramRunReply(b, written));
  if (type == link::Command::cell_stop) return Ok(link::Reply::cell_stop, link::CreateCellStopReply(b, written));
  return Ok(link::Reply::stop, link::CreateStopReply(b, written));
}

/// Today's `publish_program_bbkeys` acknowledgement
/// (execution_host_surface.cpp `ProgramBlackboardResponse`).
ReplyOutcome ValuesAcknowledged(Builder &b, const bool accepted) {
  const auto binding = b.CreateString("binding");
  const auto epoch = b.CreateString("1");
  const auto sequence = accepted ? b.CreateString("1") : Offset<flatbuffers::String>();
  return Ok(link::Reply::publish_program_bbkeys,
            link::CreatePublishProgramBbkeysReply(
                b, accepted ? link::BlackboardAckStatus::accepted : link::BlackboardAckStatus::superseded, binding, 1U,
                1U, kRun, epoch, sequence));
}

/// Today's `query_target` reply of an I/O signal.
ReplyOutcome SignalObserved(Builder &b) {
  const auto name = b.CreateString("part_present");
  const auto source = b.CreateString("source");
  const auto continuity = b.CreateString("0");
  const auto observation = link::CreateIoSignalObservation(b, 0, name, link::IoValueType::bool_, true,
                                                           link::IoSignalQuality::fresh, source, 0, 0,
                                                           flatbuffers::nullopt, continuity);
  const auto binding = b.CreateString("binding");
  const auto schema = b.CreateString("manyforge.target_observation.v3");
  const auto signal = Signal(b, "io1", "part_present");
  const auto value = link::CreateIoSignalTargetObservation(b, 1U, binding, schema, signal, observation);
  return Ok(link::Reply::query_target,
            link::CreateQueryTargetReply(b, link::TargetObservation::io_signal, value.Union()));
}

/// Today's `register_io_watch` reply: registration {"1", "1"}, pending.
ReplyOutcome WatchRegistered(Builder &b) {
  const auto generation = b.CreateString("1");
  const auto registration_id = b.CreateString("1");
  const auto scope = link::CreateIoWatchScope(b, kRun, link::CreateNodeAddress(b, 1U, b.CreateString("n1")));
  const auto registration = link::CreateIoWatchRegistration(b, generation, registration_id, scope);
  const auto result = link::CreateIoWatchResult(b, link::IoWatchState::pending);
  return Ok(link::Reply::register_io_watch, link::CreateRegisterIoWatchReply(b, registration, result));
}

/// A motion's end as the host port reads it (`EngineHostPort::MotionEnd`):
/// the terminal operation state, its preemption, not resident.
MotionEndRead MotionEndOf(std::uint64_t operation_id, core::OperationStateKind state, bool preempted = false) {
  MotionEndRead end;
  end.state = core::OperationStateDTO{.operation_id = core::OperationNumber(operation_id),
                                      .operation_revision = core::OperationRevision(4U),
                                      .program_binding_id = core::ProgramBindingId("binding.fixture"),
                                      .program_run_id = core::ProgramRunNumber(kRun),
                                      .state = state,
                                      .participants = {},
                                      .updated_at_ns = 105,
                                      .stop_event_id = std::nullopt,
                                      .runtime_scale_generation = std::nullopt,
                                      .journal_capture_order = 0U,
                                      .preemption = std::nullopt,
                                      .motion_takeover = std::nullopt};
  if (preempted)
    end.state->preemption = core::OperationPreemptionDTO{
        core::OperationPreemptionKind::kPreempted,
        {core::OperationNumber(operation_id + 1U), core::ProgramNodeInstanceId("n2"), core::NodeAttemptNumber(1U)}};
  end.resident = false;
  return end;
}

/// A completed Stop as the host port reads it (`EngineHostPort::StopEnd`).
StopEndRead StopEndOf() {
  core::StopEventStatusDTO stop;
  stop.event_id = core::StopEventId(9U);
  stop.request_key = core::RequestKey::Make(core::RequestKeyClass::kProgramDerived, 0U, kRun, 900U);
  stop.complete = true;
  stop.result = core::StopEventResult::kStopped;
  stop.accepted_at_ns = 100;
  stop.completed_at_ns = 175;
  return StopEndRead{stop, std::nullopt};
}

/// Today's Kernel and surface, scripted per cell; thread-safe (lines and
/// the pool call from their workers).
class FakeKernel final : public EngineHost {
 public:
  /// A refusal by today's command, set by the cell.
  void Script(const link::Command command, core::ErrorDTO refusal) {
    const std::lock_guard lock(mutex_);
    scripted_[command] = std::move(refusal);
  }
  /// Called at the entry of every today's command (gates).
  std::function<void(link::Command command, const void *body)> on_run;
  /// Called at the entry of every valve write (gates).
  std::function<void(const PneumaticValve &)> on_valve;

  void End(std::uint64_t operation_id, core::OperationStateKind state, bool preempted = false) {
    const std::lock_guard lock(mutex_);
    ended_[operation_id] = MotionEndOf(operation_id, state, preempted);
  }
  void CompleteStop() {
    const std::lock_guard lock(mutex_);
    stop_complete_ = true;
  }
  std::vector<link::Command> Commands() {
    const std::lock_guard lock(mutex_);
    return commands_;
  }
  std::vector<std::uint64_t> Cancelled() {
    const std::lock_guard lock(mutex_);
    return cancelled_;
  }
  std::vector<std::string> Valves() {
    const std::lock_guard lock(mutex_);
    return valves_;
  }
  void MeetIoWatch() {
    const std::lock_guard lock(mutex_);
    io_watch_met_ = engine_facts::WatchMet(core::IoWatchResultDTO{core::IoWatchState::kMatched, {}, {}});
  }
  PneumaticPlan plan;
  bool inputs_wait_for_cancel{};
  bool values_superseded{};
  std::optional<core::ErrorDTO> valve_refusal;
  /// The valves' admission refusal (`admit_output_write`, e.g. a latch).
  std::optional<core::ErrorDTO> admission_refusal;
  bool open_run_busy{};

  ReplyOutcome Run(const link::Command type, const void *body, Lane, Builder &b,
                   std::stop_token) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      commands_.push_back(type);
    }
    if (on_run) on_run(type, body);
    {
      const std::lock_guard lock(mutex_);
      const auto scripted = scripted_.find(type);
      if (scripted != scripted_.end()) return Refuse(scripted->second);
    }
    switch (type) {
      case link::Command::submit: {
        std::uint64_t operation = 0U;
        {
          const std::lock_guard lock(mutex_);
          operation = next_operation_++;
        }
        return SubmitAccepted(b, SubmitKey(body), operation);
      }
      case link::Command::stop:
      case link::Command::cell_stop:
      case link::Command::stop_program_run:
      case link::Command::stop_program_selection: {
        // The Kernel's hold: a group Stop, Stop all or Program Stop holds the
        // nodes it covers (every node here); an operation's Stop holds none.
        {
          const std::lock_guard lock(mutex_);
          if (type != link::Command::stop) node_held_ = true;
        }
        return StopAccepted(b, type);
      }
      case link::Command::query_operation: {
        // The target's current operation (the ordered target Stop's query).
        const auto participants = b.CreateVector(std::vector<Offset<link::OperationParticipant>>{});
        const auto binding = b.CreateString("binding");
        const auto operation =
            link::CreateOperationState(b, flatbuffers::nullopt, 100U, 1U, participants, binding);
        const auto target = link::CreateTargetReference(b, b.CreateString("r1"), b.CreateString("arm"));
        return Ok(link::Reply::query_operation, link::CreateQueryOperationReply(b, operation, 0, target));
      }
      case link::Command::set_io_output:
        return Ok(link::Reply::set_io_output,
                  link::CreateSetIoOutputReply(
                      b, typed_values::WriteIoOutputWriteResult(b, core::ActionOutcome::kSucceeded, std::nullopt)));
      case link::Command::publish_program_bbkeys: return ValuesAcknowledged(b, !values_superseded);
      case link::Command::register_io_watch: return WatchRegistered(b);
      case link::Command::query_target: return SignalObserved(b);
      case link::Command::release_program_selection:
        return Ok(link::Reply::release_program_selection,
                  link::CreateReleaseProgramSelectionReply(
                      b, typed_values::WriteProgramExecutionScope(b, core::ProgramExecutionScopeStateDTO{})));
      default: return ReplyValue{link::Reply::NONE, Empty(b)};
    }
  }
  std::optional<MotionEndRead> MotionEnd(std::uint64_t operation_id) noexcept override {
    const std::lock_guard lock(mutex_);
    const auto found = ended_.find(operation_id);
    if (found == ended_.end()) return std::nullopt;
    return found->second;
  }
  std::optional<core::ErrorDTO> CancelMotion(std::uint64_t operation_id, const core::RequestKey &,
                                             const link::RequestAttribution *) noexcept override {
    const std::lock_guard lock(mutex_);
    cancelled_.push_back(operation_id);
    return std::nullopt;
  }
  std::optional<ServoGraspCheck> GraspCheckOf(const link::SubmitCommand &) noexcept override { return std::nullopt; }
  bool ReadServoGrasp(const ServoGraspCheck &) noexcept override { return true; }
  std::variant<std::optional<core::Pose3DTO>, core::ErrorDTO> StopTcpPose(const core::ParticipantFinalStateDTO &,
                                                                          std::string_view) noexcept override {
    return std::optional<core::Pose3DTO>{};
  }
  std::optional<StopEndRead> StopEnd(std::uint64_t event_id) noexcept override {
    const std::lock_guard lock(mutex_);
    if (event_id != 9U || !stop_complete_) return std::nullopt;
    return StopEndOf();
  }
  std::optional<ControlEndRead> ControlEnd(std::uint64_t, const core::RequestKey &,
                                           std::uint64_t) noexcept override {
    return std::nullopt;
  }
  std::variant<Offset<link::PlanningJob>, core::ErrorDTO> PlanJob(link::Command, const void *, Builder &,
                                                                  const JobAccepted &,
                                                                  std::stop_token) noexcept override {
    return Refusal("planning_unavailable");
  }
  std::variant<OpenRunRead, core::ErrorDTO> OpenRun(std::uint64_t, const link::OpenRunMembers &,
                                                    er::RunCapacities &capacities) noexcept override {
    if (open_run_busy) return core::MakeError(codes::kApplyInProgress);
    // Sized as `SizeRunCapacities` would for a Program naming these
    // elements; the capacity rows themselves are E5's third test.
    capacities.any_node = 64U;
    capacities.run_scope = 64U;
    for (const auto *robot : {"r1", "r2", "g1", "p1"}) {
      capacities.addressed[er::ElementKey{er::ElementKind::kTarget, robot, "arm"}] = 64U;
    }
    for (const auto *device : {"io1", "io2", "slow", "fast"})
      capacities.addressed[er::ElementKey{er::ElementKind::kIo, device, {}}] = 64U;
    OpenRunRead read;
    read.claim_generation = 3U;
    read.nodes = 4U;
    return read;
  }
  std::optional<core::ErrorDTO> CloseRunGate() noexcept override { return std::nullopt; }
  std::optional<core::ErrorDTO> RetireRunOperations(std::uint64_t, std::stop_token) noexcept override {
    return std::nullopt;
  }
  std::optional<core::ErrorDTO> ReleaseManualOperations(const core::PublicRequestContextDTO &,
                                                        std::stop_token) noexcept override {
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
    return [this] {
      const std::lock_guard lock(mutex_);
      return io_watch_met_;
    };
  }
  engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t, const link::PublishProgramBbkeysCommand &) override {
    return [] { return false; };
  }
  std::variant<PneumaticPlan, core::ErrorDTO> ResolvePneumatic(std::uint64_t,
                                                               const link::GripperCommandMembers &) noexcept override {
    return plan;
  }
  std::optional<core::ErrorDTO> AdmitValves(const PneumaticPlan &) noexcept override { return admission_refusal; }
  bool NodeHeld(std::uint64_t, const NodeKey &) noexcept override {
    const std::lock_guard lock(mutex_);
    return node_held_;
  }
  std::variant<link::ActionOutcome, core::ErrorDTO> WriteValve(std::uint64_t, const NodeKey &,
                                                               const PneumaticValve &valve) noexcept override {
    {
      const std::lock_guard lock(mutex_);
      valves_.push_back(valve.signal.signal_name);
    }
    if (on_valve) on_valve(valve);
    if (valve_refusal) return *valve_refusal;
    return link::ActionOutcome::succeeded;
  }
  std::variant<bool, core::ErrorDTO> AwaitInput(std::uint64_t, const NodeKey &, const PneumaticInput &,
                                                std::optional<std::chrono::steady_clock::time_point>,
                                                std::stop_token cancel) noexcept override {
    if (!inputs_wait_for_cancel) return true;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    changed.wait_for(lock, cancel, kBound, [] { return false; });
    return false;
  }
  std::variant<bool, core::ErrorDTO> ReadInput(std::uint64_t, const NodeKey &,
                                               const PneumaticInput &input) noexcept override {
    return input.expected;
  }
  std::variant<LogicalPositionEnd, core::ErrorDTO> RecordLogicalPosition(const link::SubmitCommand &,
                                                                         std::stop_token) noexcept override {
    const std::lock_guard lock(mutex_);
    valves_.emplace_back("logical");
    return LogicalPositionEnd{link::MotionOutcome::succeeded, std::nullopt};
  }
  bool Dwell(std::chrono::nanoseconds, std::stop_token cancel) noexcept override { return !cancel.stop_requested(); }
  std::variant<SimulationEnd, core::ErrorDTO> Simulate(link::L1Request, const void *,
                                                       std::stop_token) noexcept override {
    return Refusal("simulation_unavailable");
  }

 private:
  std::mutex mutex_;
  std::map<link::Command, core::ErrorDTO> scripted_;
  std::map<std::uint64_t, MotionEndRead> ended_;
  bool stop_complete_{};
  bool node_held_{};
  std::uint64_t next_operation_{100U};
  std::vector<link::Command> commands_;
  std::vector<std::uint64_t> cancelled_;
  std::vector<std::string> valves_;
  std::optional<engine_facts::WatchMet> io_watch_met_;
};

FactHooks NoFacts() {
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

PneumaticPlan TwoValves(bool with_input) {
  PneumaticPlan plan;
  for (const auto &[signal, value] :
       std::vector<std::pair<const char *, bool>>{{"close_valve", false}, {"open_valve", true}})
    plan.valves.push_back(PneumaticValve{SignalKey{"io1", signal}, "io1", value});
  if (with_input) plan.inputs.push_back(PneumaticInput{SignalKey{"io1", "closed"}, true});
  return plan;
}

// ---------------------------------------------------------------------------
// The bench: the router, the tables and the fake Kernel; the run is opened
// first (contract §5.8 "No run | open_run").

class Bench {
 public:
  explicit Bench(std::size_t pool_workers = 3U)
      : elements_(kernel, NoFacts(), signal_), router(link.Sink(), elements_.Handlers(), pool_workers) {
    elements_.Attach(router);
  }
  bool Open() {
    router.Route(RunReq(1U, Row::run_open_run, OpenRun()));
    const auto opened = link.Next(1U);
    return opened && opened->kind == Frame::kResult;
  }
  std::string UrgentStop(std::uint64_t id, Row row, link::Command command, const Body &body) {
    Fbb request;
    const auto value = body(request);
    const bool is_selection = command == link::Command::stop_program_selection;
    core::ProgramSelectionSnapshot selection;
    if (is_selection) selection = {test::SelectionCapture(kRun, 4U), 2U, true, {}};
    const auto event = test::SubmitUrgentStop(elements_, kernel, id, kRun, row, command, request, value,
                                             is_selection ? &selection : nullptr);
    if (!event) return "missing urgent acceptance";
    if (is_selection) {
      const auto frame = link.Next(id, 0ms);
      if (!frame || frame->kind != Frame::kAccepted) return "missing L1 selection acceptance";
      flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(frame->bytes.data()), frame->bytes.size());
      if (!link::VerifyL1FrameBuffer(verifier)) return "invalid L1 selection acceptance";
      const auto *accepted = link::GetL1Frame(frame->bytes.data())->message_as_accepted();
      if (accepted == nullptr || accepted->request_id() != id ||
          accepted->value_type() != link::L1Accepted::run_stop_program_selection)
        return "wrong L1 selection acceptance arm";
      const auto *reply = accepted->value_as_run_stop_program_selection();
      if (reply == nullptr || reply->selected_node_indices() == nullptr)
        return "missing L1 selection acceptance members";
      const auto revision = reply->hold_revision();
      if (!revision) return "missing L1 selection acceptance revision";
      EXPECT_EQ(*revision, 2U);
      EXPECT_EQ(std::vector<std::uint64_t>(reply->selected_node_indices()->begin(),
                                           reply->selected_node_indices()->end()),
                (std::vector<std::uint64_t>{0U, 1U, 2U, 3U}));
    } else {
      EXPECT_TRUE(link.Silent(id));
    }
    return "accepted";
  }
  /// The Program Stop node's target Stop of `component` (ordered L1
  /// `target_stop`): the text of its L1 acceptance; its result follows when
  /// the Stop completes.
  std::string TargetStopOf(std::uint64_t id, const char *component = "r1") {
    router.Route(Req(id, Row::target_stop, Robot(component), TargetStop(component)));
    return Seen(id);
  }
  /// The next frame of `id` as the cell's outcome text.
  std::string Seen(std::uint64_t id, std::chrono::milliseconds bound = kBound) {
    const auto frame = link.Next(id, bound);
    if (!frame) return "silent";
    switch (frame->kind) {
      case Frame::kAccepted: return "accepted";
      case Frame::kRefusal: return "refused:" + frame->code;
      case Frame::kResult: return "result:" + frame->code;
    }
    return "silent";
  }
  /// Every frame of `id` until its end (accepted frames and the end).
  std::string Ends(std::uint64_t id) {
    std::string seen = Seen(id);
    while (seen == "accepted") {
      const auto next = Seen(id);
      seen += " " + next;
      if (next != "accepted") break;
    }
    return seen;
  }
  void End(std::uint64_t operation, core::OperationStateKind state, bool preempted = false) {
    kernel.End(operation, state, preempted);
    static_cast<void>(PumpUntilEnded());
  }
  void CompleteStop() {
    kernel.CompleteStop();
    static_cast<void>(PumpUntilEnded());
  }
  /// End passes until one ends something, within the bench's bound: the
  /// host answers `accepted` before it keeps the request, and the Kernel's
  /// change signal after the keep wakes the next pass (as the ends thread).
  bool PumpUntilEnded() {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (true) {
      const auto seen = signal_.Generation();
      if (elements_.Pump()) return true;
      if (std::chrono::steady_clock::now() >= deadline) return false;
      static_cast<void>(signal_.WaitAfter(seen, deadline, {}));
    }
  }
  /// Test-only, bounded by kBound: until the pool request's handler has
  /// returned (a refused Start answers before it leaves the in-flight set).
  bool PoolSettled(std::uint64_t request_id) {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    while (router.PoolRunningForTest(request_id)) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::yield();
    }
    return true;
  }
  /// One ends pass (the Kernel's change signal after a Stop's hold).
  void Pump() { static_cast<void>(elements_.Pump()); }

  core::ExecutionEventChangeSignal signal_;
  FakeKernel kernel;
  Link link;
  EngineElements elements_;
  er::EngineRequestRouter router;
};

/// One cell: a contract row (state, request), its expected outcome and the
/// steps that reach it from a fresh, opened run.
struct Cell {
  const char *state;
  const char *request;
  /// Contract §5 (or the model) line the expectation comes from.
  const char *cite;
  std::string expected;
  std::function<std::string(Bench &)> drive;
};

void RunTable(const char *element, const std::vector<Cell> &cells) {
  for (const auto &cell : cells) {
    SCOPED_TRACE(std::string(element) + " | " + cell.state + " | " + cell.request + " (" + cell.cite + ")");
    Bench bench;
    ASSERT_TRUE(bench.Open());
    EXPECT_EQ(cell.drive(bench), cell.expected);
  }
}

using State = core::OperationStateKind;

// ---------------------------------------------------------------------------
// §5.1 Robot

TEST(ElementTable, Robot) {
  const std::vector<Cell> cells{
      {"Free", "Start", "§5.1 row 1: admitted at once; Preparing, then Moving",
       "accepted | result:succeeded",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         const auto accepted = b.Seen(10U);
         b.End(100U, State::kCompleted);
         return accepted + " | " + b.Seen(10U);
       }},
      {"Free, the node's hold active", "Start",
       "§5.1 row 2: `held_before_admission` (not started); today program_node_stop_fence_active",
       "refused:program_node_stop_fence_active",
       [](Bench &b) {
         b.kernel.Script(link::Command::submit, Refusal(codes::kProgramNodeStopFenceActive));
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         return b.Seen(10U);
       }},
      {"Moving A", "Start from node B", "§5.1 row 3: refused `participant_engine_busy`",
       "accepted | refused:execution_rejected/participant_engine_busy",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         const auto a = b.Seen(10U);
         b.kernel.Script(link::Command::submit, Rejected(core::ErrorReason::participant_engine_busy));
         b.router.Route(Req(11U, Row::target_submit, Robot(), Submit(11U), "n2"));
         return a + " | " + b.Seen(11U);
       }},
      {"Moving A", "Start from node B (priority takeover)", "§5.1 row 3: a priority takeover with A `preempted`",
       "accepted | result:preempted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         const auto a = b.Seen(10U);
         b.router.Route(Req(11U, Row::target_submit, Robot(), Submit(11U), "n2"));
         static_cast<void>(b.Seen(11U));
         b.End(100U, State::kStopped, true);
         return a + " | " + b.Seen(10U);
       }},
      // §5.1 rows 4 to 8 (Prepare, Discard, Prepare while Stopping or Held,
      // Arm, Disarm; phase 4 S4.1/S4.3) are not built: their rows are not in
      // the L1 schema (l1.fbs: "Rows not built yet are not in the schema"),
      // so no engine frame can name them.
      {"Preparing or Moving A", "Cancel A",
       "§5.1 row 14: Stopping, then stopped; A `interrupted` (cancel = Stop of the operation)",
       "cancelling | result:interrupted | 1",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Row::target_cancel, Robot(), Cancel(10U)));
         const auto cancel = b.Seen(11U);
         b.End(100U, State::kStopped);
         return cancel.substr(cancel.find(':') + 1) + " | " + b.Seen(10U) + " | " +
                std::to_string(b.kernel.Cancelled().size());
       }},
      {"Stopping after a Cancel", "Start B (other branch)",
       "§5.1 row 15: from another branch refused `participant_engine_busy`",
       "refused:execution_rejected/participant_engine_busy",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Row::target_cancel, Robot(), Cancel(10U)));
         static_cast<void>(b.Seen(11U));
         b.kernel.Script(link::Command::submit, Rejected(core::ErrorReason::participant_engine_busy));
         b.router.Route(Req(12U, Row::target_submit, Robot(), Submit(12U), "n2"));
         return b.Seen(12U);
       }},
      {"Free", "Stop covering the robot", "§5.1 row 16: applied on arrival (Free -> Held); E5 Stop on arrival",
       "accepted | result:ok",
       [](Bench &b) {
         const auto accepted = b.TargetStopOf(10U);
         b.CompleteStop();
         return accepted + " | " + b.Seen(10U);
       }},
      {"Moving A", "Stop covering the robot", "§5.1 row 16: Moving -> Stopping -> Held; A `interrupted`",
       "accepted | result:ok | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         const auto accepted = b.TargetStopOf(11U);
         b.CompleteStop();
         const auto stop = b.Seen(11U);
         b.End(100U, State::kStopped);
         return accepted + " | " + stop + " | " + b.Seen(10U);
       }},
      {"Preparing (admission in flight)", "Stop covering the robot",
       "§5.1 row 16 + E5: a Stop is applied on arrival, never behind the robot's Start",
       "accepted | silent",
       [](Bench &b) {
         Gate admission;
         b.kernel.on_run = [&](link::Command command, const void *) {
           if (command == link::Command::submit) admission.Wait();
         };
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(admission.Entered());
         const auto stop = b.TargetStopOf(11U);
         const auto start = b.Seen(10U, 0ms);
         admission.Open();
         static_cast<void>(b.Seen(10U));
         return stop + " | " + start;
       }},
      {"Preparing", "Stop sent after the Start",
       "§5.1 row 17: `operation_cancelled_pre_dispatch`; contract §3.1 outcome `interrupted`",
       "result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         EXPECT_EQ(b.TargetStopOf(11U), "accepted");
         b.End(100U, State::kCancelledPreDispatch);
         return b.Seen(10U);
       }},
      {"Held", "Start (the Stop does not cover the node)", "§5.1 row 18: `resource_scope_busy`",
       "refused:execution_rejected/resource_scope_busy",
       [](Bench &b) {
         EXPECT_EQ(b.TargetStopOf(10U), "accepted");
         b.kernel.Script(link::Command::submit, Rejected(core::ErrorReason::resource_scope_busy));
         b.router.Route(Req(11U, Row::target_submit, Robot(), Submit(11U)));
         return b.Seen(11U);
       }},
      {"Moving A", "The executing motion fails", "§5.1 row 26 / contract §3.1: A `failed`",
       "result:failed",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         b.End(100U, State::kFailed);
         return b.Seen(10U);
       }},
      {"Start A queued behind Start A0", "Cancel A", "model E4 row 1: not yet sent -> `not_started`",
       "result:not_started | result:cancelling",
       [](Bench &b) {
         Gate admission;
         b.kernel.on_run = [&](link::Command command, const void *) {
           if (command == link::Command::submit) admission.Wait();
         };
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(admission.Entered());
         b.router.Route(Req(11U, Row::target_submit, Robot(), Submit(11U), "n2"));
         b.router.Route(Req(12U, Row::target_cancel, Robot(), Cancel(11U)));
         const auto seen = b.Seen(11U) + " | " + b.Seen(12U);
         admission.Open();
         static_cast<void>(b.Seen(10U));
         return seen;
       }},
      // TODO(E5 table, phase 4/5): §5.1 rows "A's commit point" (2),
      // "Scene revision changes", "Speed scale changes" (armed),
      // "The run enters a failure pause", "Moving B on the joined path |
      // Stop", "Moving | Speed scale" (the runtime scale is no L1 robot
      // request in the host catalog yet: which request carries it?), the
      // trigger rows and "L1 closes" are events, not L1 requests; their host
      // side is built with the blending slices (S4.x) or the link (S1.4).
  };
  RunTable("robot", cells);
}

TEST(ElementTable, RobotRapidSuccessions) {
  const std::vector<Cell> cells{
      {"Free", "Start A, Stop, Cancel A",
       "§5.1 successions row 1: A cancelled before dispatch; the cancel closes it `interrupted`",
       "result:cancelling | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         EXPECT_EQ(b.TargetStopOf(11U), "accepted");
         b.router.Route(Req(12U, Row::target_cancel, Robot(), Cancel(10U)));
         const auto cancel = b.Seen(12U);
         b.End(100U, State::kCancelledPreDispatch);
         return cancel + " | " + b.Seen(10U);
       }},
      {"Free", "Stop, Start A", "§5.1 successions row 2: held before admission; A not started",
       "accepted | refused:program_node_stop_fence_active",
       [](Bench &b) {
         const auto stop = b.TargetStopOf(10U);
         b.kernel.Script(link::Command::submit, Refusal(codes::kProgramNodeStopFenceActive));
         b.router.Route(Req(11U, Row::target_submit, Robot(), Submit(11U)));
         return stop + " | " + b.Seen(11U);
       }},
      {"Free", "Stop, Start A, Cancel A",
       "§5.1 successions row 3: Start held; cancel -> A not started, as if it never ran",
       "refused:program_node_stop_fence_active | result:already_ended",
       [](Bench &b) {
         EXPECT_EQ(b.TargetStopOf(10U), "accepted");
         b.kernel.Script(link::Command::submit, Refusal(codes::kProgramNodeStopFenceActive));
         b.router.Route(Req(11U, Row::target_submit, Robot(), Submit(11U)));
         const auto start = b.Seen(11U);
         if (!b.PoolSettled(11U)) return start + " | still in flight";
         b.router.Route(Req(12U, Row::target_cancel, Robot(), Cancel(11U)));
         return start + " | " + b.Seen(12U);
       }},
      {"Moving A", "Cancel A, Start B (other branch), Stop",
       "§5.1 successions row 4: A Stopping; B refused busy; Stop joins; A `interrupted`",
       "result:cancelling | refused:execution_rejected/participant_engine_busy | accepted | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Row::target_cancel, Robot(), Cancel(10U)));
         const auto cancel = b.Seen(11U);
         b.kernel.Script(link::Command::submit, Rejected(core::ErrorReason::participant_engine_busy));
         b.router.Route(Req(12U, Row::target_submit, Robot(), Submit(12U), "n2"));
         const auto busy = b.Seen(12U);
         const auto stop = b.TargetStopOf(13U);
         b.End(100U, State::kStopped);
         return cancel + " | " + busy + " | " + stop + " | " + b.Seen(10U);
       }},
      {"Moving A", "Start A, Cancel A, Start A' (same node, next attempt)",
       "§5.1 successions row 5: A' is sent only after A's result (D4 b); the host answers in that order",
       "result:interrupted | accepted | before",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Row::target_cancel, Robot(), Cancel(10U)));
         static_cast<void>(b.Seen(11U));
         b.End(100U, State::kStopped);
         const auto a = b.Seen(10U);
         b.router.Route(Req(12U, Row::target_submit, Robot(), Submit(12U), "n1", 2U));
         const auto again = b.Seen(12U);
         const auto order = b.link.Order();
         const auto at = [&](std::uint64_t id) { return std::find(order.begin(), order.end(), id) - order.begin(); };
         return a + " | " + again + " | " + (at(10U) < at(12U) ? "before" : "after");
       }},
      {"Preparing (admission in flight)", "Start A, Cancel A",
       "§5.1 row 14 + E4 (an opened request is cancelled): Stopping, then stopped; A `interrupted`",
       "result:cancelling | accepted | cancel sent",
       [](Bench &b) {
         // The cancel arrives while A's admission runs on the robot's pool
         // worker (the Kernel's submit does not watch the pool's stop): the
         // host answers `cancelling`, so the admitted operation must be
         // stopped once it is known.
         Gate admission;
         b.kernel.on_run = [&](link::Command command, const void *) {
           if (command == link::Command::submit) admission.Wait();
         };
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(admission.Entered());
         b.router.Route(Req(11U, Row::target_cancel, Robot(), Cancel(10U)));
         const auto cancel = b.Seen(11U);
         admission.Open();
         const auto accepted = b.Seen(10U);
         // The Stop follows the acceptance on the admitting worker.
         const auto until = std::chrono::steady_clock::now() + kBound;
         while (b.kernel.Cancelled().empty() && std::chrono::steady_clock::now() < until)
           std::this_thread::sleep_for(1ms);
         const bool stopped = !b.kernel.Cancelled().empty();
         return cancel + " | " + accepted + " | " + (stopped ? "cancel sent" : "no cancel sent");
       }},
      // TODO(E5 table, phase 4 S4.3): successions rows 6 to 10 (Arm B, Stop
      // before/after the commit point, Arm B then Cancel A, Arm B then a speed
      // scale change, Prepare B then a scene commit) need prepare/arm.
  };
  RunTable("robot", cells);
}

// ---------------------------------------------------------------------------
// §5.2 Gripper, servo ("as the robot, without Prepare, Arm and zones")

TEST(ElementTable, ServoGripper) {
  const std::vector<Cell> cells{
      {"Free", "Start", "§5.2 row 1: as the robot", "accepted | result:succeeded",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Gripper(), Submit(10U)));
         const auto accepted = b.Seen(10U);
         b.End(100U, State::kCompleted);
         return accepted + " | " + b.Seen(10U);
       }},
      {"Moving", "Start", "§5.2 row 1: a Start while it moves `participant_engine_busy`",
       "refused:execution_rejected/participant_engine_busy",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Gripper(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         b.kernel.Script(link::Command::submit, Rejected(core::ErrorReason::participant_engine_busy));
         b.router.Route(Req(11U, Row::target_submit, Gripper(), Submit(11U), "n2"));
         return b.Seen(11U);
       }},
      {"Moving", "Cancel", "§5.2 row 1 (as §5.1 row 14): `interrupted`", "result:cancelling | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Gripper(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Row::target_cancel, Gripper(), Cancel(10U)));
         const auto cancel = b.Seen(11U);
         b.End(100U, State::kStopped);
         return cancel + " | " + b.Seen(10U);
       }},
      {"Moving", "Stop", "§5.2 row 1 (as §5.1 row 16): applied on arrival",
       "accepted | result:ok | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Gripper(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         const auto accepted = b.TargetStopOf(11U, "g1");
         b.CompleteStop();
         const auto stop = b.Seen(11U);
         b.End(100U, State::kStopped);
         return accepted + " | " + stop + " | " + b.Seen(10U);
       }},
      // §5.2 row 1 "without Prepare and Arm": the gripper has no such row
      // (ElementCatalog.UnservedRowsAreNotInTheSchema).
      {"Any", "Status read", "§5.2 row 5: answered from the latest state", "result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_query_target, Gripper(), GripperQuery("g1")));
         return b.Seen(10U);
       }},
      // §5.2 row 5 watch_gripper_status: the engine evaluates it on the
      // status fact (OD-422 (1)); no host row (ElementCatalog).
      {"Cell latched", "Command", "§5.2 row 6: typed refusal", "refused:cell_latched",
       [](Bench &b) {
         b.kernel.Script(link::Command::submit, Refusal(codes::kCellLatched));
         b.router.Route(Req(10U, Row::target_submit, Gripper(), Submit(10U)));
         return b.Seen(10U);
       }},
      {"Free", "Start, Stop, Cancel", "§5.2 row 1 (as §5.1 successions row 1): `interrupted`",
       "result:cancelling | result:interrupted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Gripper(), Submit(10U)));
         static_cast<void>(b.Seen(10U));
         EXPECT_EQ(b.TargetStopOf(11U, "g1"), "accepted");
         b.router.Route(Req(12U, Row::target_cancel, Gripper(), Cancel(10U)));
         const auto cancel = b.Seen(12U);
         b.End(100U, State::kCancelledPreDispatch);
         return cancel + " | " + b.Seen(10U);
       }},
  };
  RunTable("servo gripper", cells);
}

// ---------------------------------------------------------------------------
// §5.2 Gripper, pneumatic

TEST(ElementTable, PneumaticGripper) {
  const std::vector<Cell> cells{
      {"Pneumatic, idle", "gripper_command",
       "§5.2 row 2: valves in order on their device lines, inputs waited for, logical position, one result",
       "accepted result:succeeded | close_valve,open_valve,logical",
       [](Bench &b) {
         b.kernel.plan = TwoValves(true);
         b.router.Route(Req(10U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::close)));
         const auto seen = b.Ends(10U);
         std::string valves;
         for (const auto &valve : b.kernel.Valves()) valves += (valves.empty() ? "" : ",") + valve;
         return seen + " | " + valves;
       }},
      {"Pneumatic, command in progress", "Stop covering the node (the engine's cancel)",
       "§5.2 row 3: valves being written complete (no Stop between two valves), the input wait ends",
       "result:cancelling | result:interrupted | close_valve,open_valve",
       [](Bench &b) {
         b.kernel.plan = TwoValves(true);
         b.kernel.inputs_wait_for_cancel = true;
         Gate valve;
         b.kernel.on_valve = [&](const PneumaticValve &) { valve.Wait(); };
         b.router.Route(Req(10U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::open)));
         static_cast<void>(b.Seen(10U));
         static_cast<void>(valve.Entered());
         b.router.Route(Req(11U, Row::target_cancel, Gripper("p1"), Cancel(10U)));
         const auto cancel = b.Seen(11U);
         valve.Open();
         const auto end = b.Seen(10U);
         std::string valves;
         for (const auto &written : b.kernel.Valves()) valves += (valves.empty() ? "" : ",") + written;
         return cancel + " | " + end + " | " + valves;
       }},
      {"Pneumatic, command in progress", "Stop covering the node (a group Stop the Kernel holds it by)",
       "§5.2 row 3: cancelled at the element: valves being written complete, the input wait ends",
       "accepted | result:interrupted | close_valve,open_valve | result:ok",
       [](Bench &b) {
         b.kernel.plan = TwoValves(true);
         b.kernel.inputs_wait_for_cancel = true;
         Gate valve;
         b.kernel.on_valve = [&](const PneumaticValve &) { valve.Wait(); };
         b.router.Route(Req(10U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::open)));
         static_cast<void>(b.Seen(10U));
         static_cast<void>(valve.Entered());
         const auto accepted = b.UrgentStop(11U, Row::run_stop_program_selection,
                                            link::Command::stop_program_selection, StopProgramSelection());
         b.Pump();  // the hold's change signal
         valve.Open();
         const auto end = b.Seen(10U);
         std::string valves;
         for (const auto &written : b.kernel.Valves()) valves += (valves.empty() ? "" : ",") + written;
         b.CompleteStop();
         return accepted + " | " + end + " | " + valves + " | " + b.Seen(11U);
       }},
      {"Pneumatic, command in progress", "gripper_command from another node",
       "§5.2 row 4 (completed, E5): applied after it, in send order", "10 before 11",
       [](Bench &b) {
         b.kernel.plan = TwoValves(false);
         b.router.Route(Req(10U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::open)));
         b.router.Route(Req(11U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::close), "n2"));
         static_cast<void>(b.Ends(10U));
         static_cast<void>(b.Ends(11U));
         const auto order = b.link.Order();
         const auto last10 = std::find(order.rbegin(), order.rend(), 10U);
         const auto first11 = std::find(order.begin(), order.end(), 11U);
         return std::string((order.rend() - last10) <= (first11 - order.begin()) ? "10 before 11" : "interleaved");
       }},
      {"Any", "Status read", "§5.2 row 5: answered from the latest state", "result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_query_target, Gripper("p1"), GripperQuery("p1")));
         return b.Seen(10U);
       }},
      {"Cell latched", "Command", "§5.2 row 6: typed refusal (admitted as io.set_output)",
       "refused:cell_latched | no valve",
       [](Bench &b) {
         b.kernel.plan = TwoValves(false);
         b.kernel.admission_refusal = Refusal(codes::kCellLatched);
         b.router.Route(Req(10U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::open)));
         return b.Seen(10U) + (b.kernel.Valves().empty() ? " | no valve" : " | a valve");
       }},
      {"Pneumatic, command in progress", "the cell latches (at its next valve write)",
       "§5.2 row 6 + §5.3 row 9: the write's typed refusal is the command's typed result",
       "accepted result:failed:cell_latched",
       [](Bench &b) {
         b.kernel.plan = TwoValves(false);
         b.kernel.valve_refusal = Refusal(codes::kCellLatched);
         b.router.Route(Req(10U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::open)));
         return b.Ends(10U);
       }},
      {"Pneumatic, idle", "Command, cancel, command (next attempt)",
       "§5.2 rows 3, 4 + D4 b: the first ends `interrupted`, the next attempt then runs",
       "result:interrupted | accepted result:succeeded",
       [](Bench &b) {
         b.kernel.plan = TwoValves(true);
         b.kernel.inputs_wait_for_cancel = true;
         b.router.Route(Req(10U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::open)));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Row::target_cancel, Gripper("p1"), Cancel(10U)));
         static_cast<void>(b.Seen(11U));
         const auto first = b.Seen(10U);
         b.kernel.inputs_wait_for_cancel = false;
         b.router.Route(Req(12U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::open), "n1", 2U));
         return first + " | " + b.Ends(12U);
       }},
  };
  RunTable("pneumatic gripper", cells);
}

// ---------------------------------------------------------------------------
// §5.3 I/O device

TEST(ElementTable, IoDevice) {
  const std::vector<Cell> cells{
      {"Idle", "Write", "§5.3 row 1: completes with the device's real result", "result:succeeded",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::io_set_io_output, Io(), Write("io1/out0")));
         return b.Seen(10U);
       }},
      {"Write in flight", "Write", "§5.3 row 2: in this device's line, send order",
       "silent | result:succeeded | result:succeeded | 10 before 11",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](link::Command command, const void *body) {
           if (command == link::Command::set_io_output && Names(body, "io1/out0")) device.Wait();
         };
         b.router.Route(Req(10U, Row::io_set_io_output, Io(), Write("io1/out0")));
         static_cast<void>(device.Entered());
         b.router.Route(Req(11U, Row::io_set_io_output, Io(), Write("io1/out1"), "n2"));
         const auto behind = b.Seen(11U, 0ms);
         device.Open();
         const auto first = b.Seen(10U);
         const auto second = b.Seen(11U);
         const auto order = b.link.Order();
         return behind + " | " + first + " | " + second + " | " +
                (std::find(order.begin(), order.end(), 10U) < std::find(order.begin(), order.end(), 11U)
                     ? "10 before 11"
                     : "11 first");
       }},
      {"Write in flight", "Read", "§5.3 row 3: from the latest sample; never behind a write", "result:ok | silent",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](link::Command command, const void *) {
           if (command == link::Command::set_io_output) device.Wait();
         };
         b.router.Route(Req(10U, Row::io_set_io_output, Io(), Write("io1/out0")));
         static_cast<void>(device.Entered());
         b.router.Route(Req(11U, Row::io_query_target, Io(), IoQuery(), "n2"));
         const auto read = b.Seen(11U);
         const auto write = b.Seen(10U, 0ms);
         device.Open();
         static_cast<void>(b.Seen(10U));
         return read + " | " + write;
       }},
      {"Write in flight", "Watch level", "§5.3 rows 4, 3: registered, never behind a write", "accepted",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](link::Command command, const void *) {
           if (command == link::Command::set_io_output) device.Wait();
         };
         b.router.Route(Req(10U, Row::io_set_io_output, Io(), Write("io1/out0")));
         static_cast<void>(device.Entered());
         b.router.Route(Req(11U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::level), "n2"));
         const auto watch = b.Seen(11U);
         device.Open();
         static_cast<void>(b.Seen(10U));
         return watch;
       }},
      {"Any", "Watch edge", "§5.3 row 5: registered; F1 at the first matching transition", "accepted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::io_register_io_watch, Io(), RegisterWatch(link::WatchTrigger::edge)));
         return b.Seen(10U);
       }},
      {"Watch registered", "Release", "§5.3 row 6: released; the watch's result, then the release's",
       "result:interrupted | result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::io_register_io_watch, Io(), RegisterWatch()));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Row::io_release_io_watch, Io(), ReleaseWatch()));
         return b.Seen(10U) + " | " + b.Seen(11U);
       }},
      {"Watch matched", "Release", "§5.3 row 6: a match already pushed is the result (ordering R7)",
       "result:matched | result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::io_register_io_watch, Io(), RegisterWatch()));
         static_cast<void>(b.Seen(10U));
         b.kernel.MeetIoWatch();
         b.router.Route(Req(11U, Row::io_release_io_watch, Io(), ReleaseWatch()));
         return b.Seen(10U) + " | " + b.Seen(11U);
       }},
      {"Write in flight", "Program Stop", "§5.3 row 8: a write already sent completes",
       "accepted | result:succeeded",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](link::Command command, const void *) {
           if (command == link::Command::set_io_output) device.Wait();
         };
         b.router.Route(Req(10U, Row::io_set_io_output, Io(), Write("io1/out0")));
         static_cast<void>(device.Entered());
         const auto stop = b.UrgentStop(11U, Row::run_stop_program_run, link::Command::stop_program_run, StopProgramRun());
         device.Open();
         return stop + " | " + b.Seen(10U);
       }},
      {"Cell latched", "Write", "§5.3 row 9: typed refusal `cell_latched`", "refused:cell_latched",
       [](Bench &b) {
         b.kernel.Script(link::Command::set_io_output, Refusal(codes::kCellLatched));
         b.router.Route(Req(10U, Row::io_set_io_output, Io(), Write("io1/out0")));
         return b.Seen(10U);
       }},
      {"A rule's hold", "Write", "§5.3 row 9: a rule's hold `rule_holds`", "refused:rule_holds",
       [](Bench &b) {
         b.kernel.Script(link::Command::set_io_output, Refusal(codes::kRuleHolds));
         b.router.Route(Req(10U, Row::io_set_io_output, Io(), Write("io1/out0")));
         return b.Seen(10U);
       }},
      {"Two writes in flight", "A third write of the same writing node",
       "§5.3 row 11 (O10): the line is full, the device stalls; the write gets a typed refusal",
       "refused:io_device_stalled",
       [](Bench &b) {
         Gate device;
         b.kernel.on_run = [&](link::Command command, const void *) {
           if (command == link::Command::set_io_output) device.Wait();
         };
         b.router.Route(Req(10U, Row::io_set_io_output, Io(), Write("io1/out0")));
         static_cast<void>(device.Entered());
         b.router.Route(Req(11U, Row::io_set_io_output, Io(), Write("io1/out0")));
         b.router.Route(Req(12U, Row::io_set_io_output, Io(), Write("io1/out0")));
         const auto third = b.Seen(12U);
         device.Open();
         static_cast<void>(b.Seen(10U));
         static_cast<void>(b.Seen(11U));
         return third;
       }},
      {"Watch registered", "Cancel, Watch (next attempt)",
       "§5.3 rows 4, 6 + E4: the cancelled watch ends `interrupted`; the next one registers",
       "result:interrupted | result:cancelling | accepted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::io_register_io_watch, Io(), RegisterWatch()));
         static_cast<void>(b.Seen(10U));
         b.router.Route(Req(11U, Row::io_cancel, Io(), Cancel(10U)));
         const auto watch = b.Seen(10U);
         const auto cancel = b.Seen(11U);
         b.router.Route(Req(12U, Row::io_register_io_watch, Io(), RegisterWatch(), "n1", 2U));
         return watch + " | " + cancel + " | " + b.Seen(12U);
       }},
      {"Idle", "Write, Program Stop, Write", "§5.3 rows 1, 8: a sent write completes; a later one is today's",
       "result:succeeded | accepted | result:succeeded",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::io_set_io_output, Io(), Write("io1/out0")));
         const auto stop = b.UrgentStop(11U, Row::run_stop_program_run, link::Command::stop_program_run, StopProgramRun());
         b.router.Route(Req(12U, Row::io_set_io_output, Io(), Write("io1/out0"), "n2"));
         return b.Seen(10U) + " | " + stop + " | " + b.Seen(12U);
       }},
      // TODO(E5 table, phase 4 S4.3): §5.3 row 10 (an armed output or a
      // trigger entering the line at its instant) needs arm and triggers.
      // §5.3 row 12 (the Mock lane's input script with its request) is
      // covered by test_execution_host_engine_elements.cpp.
  };
  RunTable("I/O device", cells);
}

// ---------------------------------------------------------------------------
// §5.5 Program values (published keys) and §5.6 the logical scene

TEST(ElementTable, ValuesAndScene) {
  const std::vector<Cell> cells{
      {"Any", "publish_program_bbkeys update, sequence n", "§5.5 row 1: applied in sequence order",
       "result:accepted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::values_publish_program_bbkeys, Kind(), Publish("1")));
         return b.Seen(10U);
       }},
      {"Frame n unanswered", "Frame n+1", "§5.5 row 2: applied after n", "silent | result:accepted | result:accepted",
       [](Bench &b) {
         Gate frame;
         b.kernel.on_run = [&](link::Command command, const void *body) {
           if (command == link::Command::publish_program_bbkeys && Sequence(body) == "1")
             frame.Wait();
         };
         b.router.Route(Req(10U, Row::values_publish_program_bbkeys, Kind(), Publish("1")));
         static_cast<void>(frame.Entered());
         b.router.Route(Req(11U, Row::values_publish_program_bbkeys, Kind(), Publish("2")));
         const auto behind = b.Seen(11U, 0ms);
         frame.Open();
         return behind + " | " + b.Seen(10U) + " | " + b.Seen(11U);
       }},
      {"Run retired (Reset, new run, Apply)", "Frame", "§5.5 row 3: `superseded`", "result:superseded",
       [](Bench &b) {
         b.kernel.values_superseded = true;
         b.router.Route(Req(10U, Row::values_publish_program_bbkeys, Kind(), Publish()));
         return b.Seen(10U);
       }},
      {"Source not ready", "Baseline frame", "§5.5 row 4: refused `bb_source_not_ready`",
       "refused:bb_source_not_ready",
       [](Bench &b) {
         b.kernel.Script(link::Command::publish_program_bbkeys, Refusal(codes::kBbSourceNotReady));
         b.router.Route(Req(10U, Row::values_publish_program_bbkeys, Kind(), Publish()));
         return b.Seen(10U);
       }},
      {"Any", "Any other refusal", "§5.5 row 5: passed on typed (the engine's source loss)",
       "refused:invalid_state_transition",
       [](Bench &b) {
         b.kernel.Script(link::Command::publish_program_bbkeys, Refusal(codes::kInvalidStateTransition));
         b.router.Route(Req(10U, Row::values_publish_program_bbkeys, Kind(), Publish()));
         return b.Seen(10U);
       }},
      {"Frame n in flight", "Stop", "§5.5 row 6: no effect on a sent frame", "accepted | result:accepted",
       [](Bench &b) {
         Gate frame;
         b.kernel.on_run = [&](link::Command command, const void *) {
           if (command == link::Command::publish_program_bbkeys) frame.Wait();
         };
         b.router.Route(Req(10U, Row::values_publish_program_bbkeys, Kind(), Publish()));
         static_cast<void>(frame.Entered());
         const auto stop = b.UrgentStop(11U, Row::run_stop_program_run, link::Command::stop_program_run, StopProgramRun());
         frame.Open();
         return stop + " | " + b.Seen(10U);
       }},
      {"Between runs", "Frames of the global rules' keys", "§5.5 row 7: the between-runs source is served",
       "result:accepted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::values_publish_program_bbkeys, Kind(), Publish(), std::nullopt, 1U, std::nullopt));
         return b.Seen(10U);
       }},
      // contract §2: Program keys are engine-local, so the values element has
      // no watch_value row (ElementCatalog).
      // The logical scene is the Manager's element (contract §2, L2): the
      // host has no scene row (ElementCatalog).
      // TODO(E5 table, §5.6): the scene's own table (commit order,
      // compare-and-commit, projection gate, Stop never cancels a sent commit)
      // is the Manager's (manyforge_headless gateway_core / manager_daemon);
      // no table-driven test of it is written here. Where should it live?
  };
  RunTable("values and scene", cells);
}

// ---------------------------------------------------------------------------
// §5.8 Run scope

TEST(ElementTable, RunScope) {
  const std::vector<Cell> cells{
      {"No run", "open_run", "§5.8 row 1: capture registered, lines sized (a node's request is admitted)",
       "accepted",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         return b.Seen(10U);
       }},
      {"No run, an Apply in progress", "open_run", "§5.8 row 1 + contract §1: typed refusal, no capacities",
       "refused:apply_in_progress | refused:engine_link_capacity_exceeded/run_capacities_not_open",
       [](Bench &b) {
         b.router.Route(RunReq(10U, Row::run_close_run, CloseRun()));
         static_cast<void>(b.Ends(10U));
         b.kernel.open_run_busy = true;
         b.router.Route(RunReq(11U, Row::run_open_run, OpenRun()));
         const auto open = b.Seen(11U);
         b.router.Route(Req(12U, Row::target_submit, Robot(), Submit(12U)));
         return open + " | " + b.Seen(12U);
       }},
      {"Held", "Run / Resume with the expected hold revision", "§5.8 row 2: released", "result:ok",
       [](Bench &b) {
         b.router.Route(RunReq(10U, Row::run_release_program_selection, ReleaseProgramSelection()));
         return b.Seen(10U);
       }},
      // The Kernel refuses a moved hold revision with its typed code
      // (program_release_refusal_locked, C1 Revision); the host relays it.
      {"Hold revision moved", "Run / Resume",
       "§5.8 row 3: refused program_selection_revision_stale",
       "refused:program_selection_revision_stale",
       [](Bench &b) {
         b.kernel.Script(link::Command::release_program_selection, Refusal(codes::kProgramSelectionRevisionStale));
         b.router.Route(RunReq(10U, Row::run_release_program_selection, ReleaseProgramSelection()));
         return b.Seen(10U);
       }},
      {"Any", "stop_program_run", "§5.8 row 4: applied on arrival", "accepted",
       [](Bench &b) {
         return b.UrgentStop(10U, Row::run_stop_program_run, link::Command::stop_program_run, StopProgramRun());
       }},
      {"Any", "stop_program_selection", "§5.8 row 4: applied on arrival", "accepted",
       [](Bench &b) {
         return b.UrgentStop(10U, Row::run_stop_program_selection, link::Command::stop_program_selection,
                             StopProgramSelection());
       }},
      {"Frozen (Halt)", "release_halt at the revision", "§5.8 row 5: released", "result:ok",
       [](Bench &b) {
         b.router.Route(RunReq(10U, Row::run_release_halt, ReleaseHalt()));
         return b.Seen(10U);
       }},
      {"Any", "close_run", "§5.8 row 6: everything of the run released; `result`",
       "result:interrupted | accepted result:ok",
       [](Bench &b) {
         b.router.Route(Req(10U, Row::io_register_io_watch, Io(), RegisterWatch()));
         static_cast<void>(b.Seen(10U));
         b.router.Route(RunReq(11U, Row::run_close_run, CloseRun()));
         const auto close = b.Ends(11U);
         return b.Seen(10U) + " | " + close;
       }},
      {"Any", "stop_program_run, then a Start", "§5.8 row 4: later Starts held before admission",
       "accepted | refused:program_node_stop_fence_active",
       [](Bench &b) {
         const auto stop = b.UrgentStop(10U, Row::run_stop_program_run, link::Command::stop_program_run, StopProgramRun());
         b.kernel.Script(link::Command::submit, Refusal(codes::kProgramNodeStopFenceActive));
         b.router.Route(Req(11U, Row::target_submit, Robot(), Submit(11U)));
         return stop + " | " + b.Seen(11U);
       }},
      {"Run open, a Start admission in flight", "stop_program_run",
       "§5.8 row 4 + E5: applied on arrival, never behind the run's other work", "accepted | silent",
       [](Bench &b) {
         Gate admission;
         b.kernel.on_run = [&](link::Command command, const void *) {
           if (command == link::Command::submit) admission.Wait();
         };
         b.router.Route(Req(10U, Row::target_submit, Robot(), Submit(10U)));
         static_cast<void>(admission.Entered());
         const auto stop = b.UrgentStop(11U, Row::run_stop_program_run, link::Command::stop_program_run, StopProgramRun());
         const auto start = b.Seen(10U, 0ms);
         admission.Open();
         static_cast<void>(b.Seen(10U));
         return stop + " | " + start;
       }},
      {"Closed run", "A Start of it", "§5.8 row 6 + contract §1 Capacities: the run's rows dropped",
       "refused:engine_link_capacity_exceeded/run_capacities_not_open",
       [](Bench &b) {
         b.router.Route(RunReq(10U, Row::run_close_run, CloseRun()));
         static_cast<void>(b.Ends(10U));
         b.router.Route(Req(11U, Row::target_submit, Robot(), Submit(11U)));
         return b.Seen(11U);
       }},
      {"Closed run", "open_run again, then a Start", "§5.8 row 1: a new run's lines sized again",
       "result:ok | accepted",
       [](Bench &b) {
         b.router.Route(RunReq(10U, Row::run_close_run, CloseRun()));
         static_cast<void>(b.Ends(10U));
         b.router.Route(RunReq(11U, Row::run_open_run, OpenRun()));
         const auto open = b.Seen(11U);
         b.router.Route(Req(12U, Row::target_submit, Robot(), Submit(12U)));
         return open + " | " + b.Seen(12U);
       }},
  };
  RunTable("run scope", cells);
}

// ---------------------------------------------------------------------------
// The rows the tables leave out: served elsewhere (§5.2 row 5
// watch_gripper_status, OD-422 (1); Program keys, contract §2) or never the
// host's (the logical scene, L2). Each was a typed refusal of a command name;
// in the typed L1 they have no row (l1.fbs), so no engine frame can name them.
// The robot's Prepare, Discard, Arm and Disarm (§5.1 rows 4 to 8) have rows
// since B3 and are served by the element (EngineElements dispatch). Follow /
// Unfollow (§5.3 row 7) have no row since OD-651: a confirm item carries its
// source inline in the arm and is read once at B's send.

// Each dropped table cell, inexpressible on the typed L1 (the L1Request union
// has no arm for it); this test asserts every one's absence:
// CHANGED-BY C7 (l1.fbs:10), OD-422 (1) servo gripper "Any" / "watch_gripper_status" (§5.2 row 5): covered by ElementCatalog.UnservedRowsAreNotInTheSchema (gripper watch_gripper_status)
// CHANGED-BY C7 (l1.fbs:10), contract §2 values "Any" / "watch_value on a Program key": covered by ElementCatalog.UnservedRowsAreNotInTheSchema (values watch_value)
// CHANGED-BY C7 (l1.fbs:10), contract §2 (L2) "Any" / "scene_commit sent to the host": covered by ElementCatalog.UnservedRowsAreNotInTheSchema (no L1 scene_commit row)
// A reason its code does not allow is a producer's defect: the error is
// logged and sent by its code; it never ends the host.
TEST(ElementTable, AnErrorOutsideItsSchemaIsSentByItsCode) {
  auto error = core::MakeError("planning_failed", core::ErrorReason::io_rule_generation_stale);
  error.producer = "kernel";
  flatbuffers::FlatBufferBuilder fbb;
  ::testing::internal::CaptureStderr();
  fbb.Finish(typed_values::WriteLinkError(fbb, error));
  const std::string output = ::testing::internal::GetCapturedStderr();
  const auto *sent = flatbuffers::GetRoot<link::LinkError>(fbb.GetBufferPointer());
  EXPECT_EQ(sent->code()->string_view(), "planning_failed");
  EXPECT_FALSE(sent->reason().has_value());
  EXPECT_EQ(output,
            "manyforge_typed_error_schema_mismatch code=planning_failed reason=io_rule_generation_stale\n");
}

TEST(ElementTable, SimulationNotPlayingRetainsComponentAndReasonWhenPresent) {
  link::ErrorDetailsComponentReferenceT details;
  details.component_id = "pincopen";
  const auto code = "simulation_not_playing";
  const auto reason = core::ErrorReason::simulation_not_playing;
  const auto check = [](core::ErrorDTO error, const bool component) {
    error.producer = "kernel";
    flatbuffers::FlatBufferBuilder fbb;
    fbb.Finish(typed_values::WriteLinkError(fbb, error));
    core::ErrorDTO decoded;
    flatbuffers::GetRoot<link::LinkError>(fbb.GetBufferPointer())->UnPackTo(&decoded);
    EXPECT_EQ(decoded.code, error.code);
    EXPECT_EQ(decoded.reason, error.reason);
    const auto *received = core::DetailsOf<link::ErrorDetailsComponentReferenceT>(decoded);
    if (component) {
      ASSERT_NE(received, nullptr);
      EXPECT_EQ(received->component_id, "pincopen");
    } else {
      EXPECT_TRUE(received == nullptr || received->component_id.empty());
    }
  };
  check(core::MakeError(code, reason, link::ErrorDetailsComponentReferenceT(details)), true);
  check(core::MakeError(code, std::move(details)), true);
  check(core::MakeError(code, reason), false);
}

TEST(ElementCatalog, UnservedRowsAreNotInTheSchema) {
  using catalog::L1Element;
  const auto has_row = [](const L1Element element, const std::string_view command) {
    return std::any_of(catalog::kL1Rows.begin(), catalog::kL1Rows.end(), [&](const catalog::L1Row &row) {
      return row.element == element && row.command == command;
    });
  };
  EXPECT_FALSE(has_row(L1Element::kTarget, "watch_gripper_status"));
  EXPECT_FALSE(has_row(L1Element::kValues, "watch_value"));
  EXPECT_TRUE(std::none_of(catalog::kL1Rows.begin(), catalog::kL1Rows.end(), [](const catalog::L1Row &row) {
    return row.command == "scene_commit";
  }));
  // What they stand beside is served: the target's Start, the device's
  // watch, the rules' watch_value.
  EXPECT_TRUE(has_row(L1Element::kTarget, "submit"));
  EXPECT_TRUE(has_row(L1Element::kIo, "register_io_watch"));
  EXPECT_TRUE(has_row(L1Element::kRules, "watch_value"));
  // Rows that were absent before their phase and now have their row: the
  // robot's preparation and arming (§5.1 rows 4 to 8). Follow / Unfollow
  // (§5.3 row 7) have none since OD-651 (the arm carries each confirm item's
  // source).
  for (const auto *command : {"prepare", "discard_preparation", "arm", "disarm"})
    EXPECT_TRUE(has_row(L1Element::kTarget, command)) << "target " << command;
  for (const auto element : {L1Element::kIo, L1Element::kRules, L1Element::kValues})
    for (const auto *command : {"follow", "unfollow"})
      EXPECT_FALSE(has_row(element, command)) << command;
}

// ---------------------------------------------------------------------------
// E5: "a slow request on one element adds no measurable delay to another"

TEST(ElementIndependence, ASlowRequestOnOneElementDelaysNoOther) {
  // One robot's Start held in its admission (the pool), one device's write
  // held on its line, one pneumatic gripper's valve held on its device: every
  // other element's request is answered while all three stay held.
  Bench bench(4U);
  ASSERT_TRUE(bench.Open());
  Gate robot;
  Gate device;
  Gate valve;
  bench.kernel.on_run = [&](link::Command command, const void *body) {
    if (command == link::Command::set_io_output && Names(body, "slow/out0")) device.Wait();
    // The slow Start: request 10's (its own request key).
    if (command == link::Command::submit && SubmitKey(body) == core::RequestKeyText(SubmitKeyOf(10U)))
      robot.Wait();
  };
  bench.kernel.on_valve = [&](const PneumaticValve &) { valve.Wait(); };
  bench.kernel.plan = TwoValves(false);
  bench.kernel.plan.valves.resize(1U);
  bench.kernel.plan.valves.front().device = "io2";

  bench.router.Route(Req(10U, Row::target_submit, Robot("r1"), Submit(10U)));
  ASSERT_TRUE(robot.Entered());
  bench.router.Route(Req(11U, Row::io_set_io_output, Io("slow"), Write("slow/out0")));
  ASSERT_TRUE(device.Entered());
  bench.router.Route(Req(12U, Row::target_gripper_command, Gripper("p1"), GripperCommand(link::PneumaticPosition::open)));
  ASSERT_EQ(bench.Seen(12U), "accepted");
  ASSERT_TRUE(valve.Entered());

  // The other elements, each of a kind: another robot, another device, a
  // read of the slow device, the values, the rules, the run, the cell, and
  // Stops of the held robot and the run.
  const auto sent = std::chrono::steady_clock::now();
  bench.router.Route(Req(20U, Row::target_submit, Robot("r2"), Submit(20U)));
  bench.router.Route(Req(21U, Row::io_set_io_output, Io("fast"), Write("fast/out0")));
  bench.router.Route(Req(22U, Row::io_query_target, Io("slow"), IoQuery(), "n2"));
  bench.router.Route(Req(23U, Row::values_publish_program_bbkeys, Kind(), Publish()));
  bench.router.Route(Req(24U, Row::rules_set_rule_active, Kind(), SetRuleActive()));
  bench.router.Route(RunReq(25U, Row::run_release_halt, ReleaseHalt()));
  EXPECT_EQ(bench.TargetStopOf(26U), "accepted");
  EXPECT_EQ(bench.UrgentStop(27U, Row::run_stop_program_run, link::Command::stop_program_run, StopProgramRun()),
            "accepted");
  EXPECT_EQ(bench.UrgentStop(28U, Row::cell_cell_stop, link::Command::cell_stop, CellStop()), "accepted");
  for (const auto &[id, expected] : std::vector<std::pair<std::uint64_t, std::string>>{
           {20U, "accepted"}, {21U, "result:succeeded"}, {22U, "result:ok"}, {23U, "result:accepted"},
           {24U, "result:ok"}, {25U, "result:ok"}})
    EXPECT_EQ(bench.Seen(id), expected) << "request " << id;
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  // The held requests are still held: nothing above waited for them.
  EXPECT_TRUE(bench.link.Silent(10U));
  EXPECT_TRUE(bench.link.Silent(11U));
  EXPECT_TRUE(bench.link.Silent(12U));
  bench.CompleteStop();
  for (const auto id : {26U, 27U, 28U}) EXPECT_EQ(bench.Seen(id), "result:ok") << "request " << id;
  ::testing::Test::RecordProperty(
      "other_elements_while_three_held_us",
      std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));

  robot.Open();
  device.Open();
  valve.Open();
  EXPECT_EQ(bench.Seen(10U), "accepted");
  EXPECT_EQ(bench.Seen(11U), "result:succeeded");
  // The run and cell Stops cover this node. Its already-sent valve write
  // completes, and the rest of the pneumatic command ends interrupted.
  const auto pneumatic = bench.link.Next(12U);
  ASSERT_TRUE(pneumatic);
  ASSERT_EQ(pneumatic->kind, Frame::kResult);
  const auto *result = link::GetL1Frame(pneumatic->bytes.data())->message_as_result();
  ASSERT_EQ(result->value_type(), link::L1Result::target_gripper_command);
  const auto *gripper = static_cast<const link::GripperCommandResult *>(result->value());
  EXPECT_EQ(gripper->outcome(), link::GripperCommandOutcome::interrupted);
  EXPECT_EQ(gripper->valves_written(), 1U);
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
