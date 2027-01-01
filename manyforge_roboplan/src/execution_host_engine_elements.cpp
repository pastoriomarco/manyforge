#include "execution_host_engine_elements.hpp"
#include "execution_host_motion_triggers.hpp"
#include <manyforge_roboplan/data_exchange.hpp>
#include "execution_host_perception.hpp"

#include "execution_host_typed_values.hpp"

#include <manyforge_core/ports/iexecution_port.hpp>
#include <manyforge_core/resource_addressed_execution_kernel.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/run_routes.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/execution_command_encode.generated.hpp>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <iterator>
#include <memory>
#include <span>
#include <stop_token>
#include <thread>
#include <pthread.h>

namespace manyforge::roboplan_backend::host_detail::engine_elements {

namespace {

class SelectionAnswerEncoding final {
public:
  explicit SelectionAnswerEncoding(const std::size_t nodes)
      : bits((nodes + 63U) / 64U),
        // The three tables and the scalar vector, sized to this capture.
        // No generated encoder offsets accumulate for scalar indices.
        encoder(link::catalog::kMinWireBytesL1Frame +
                    link::catalog::kMinWireBytesL1AcceptedFrame +
                    link::catalog::kMinWireBytesRunStopProgramSelectionAccepted +
                    link::Encoder::kFinishOverhead +
                    nodes * link::catalog::kElementBytesRunStopProgramSelectionAcceptedSelectedNodeIndices,
                0U, true) {
    indices.reserve(nodes);
  }

  std::vector<std::uint64_t> bits;
  std::vector<std::uint32_t> indices;
  link::Encoder encoder;
};

std::string_view EncodeSelectionAnswer(const engine_link::SelectionAnswer &answer) {
  // The queued answer owns the encoder and only this link's writer uses it.
  auto &scratch = *static_cast<SelectionAnswerEncoding *>(answer.encoding.get());
  const core::ProgramSelectionSnapshot selection{
      std::static_pointer_cast<const core::ProgramRunExecutionCaptureDTO>(answer.capture),
      answer.hold_revision, answer.all, answer.groups};
  selection.expand(scratch.bits, scratch.indices);
  auto &encoder = scratch.encoder;
  encoder.Begin();
  auto &builder = encoder.builder();
  std::uint64_t *wire_indices = nullptr;
  const auto indices = builder.CreateUninitializedVector(scratch.indices.size(), &wire_indices);
  for (std::size_t i = 0U; i < scratch.indices.size(); ++i)
    flatbuffers::WriteScalar(wire_indices + i, static_cast<std::uint64_t>(scratch.indices[i]));
  const auto revision = answer.hold_revision
                            ? flatbuffers::Optional<std::uint64_t>(*answer.hold_revision)
                            : flatbuffers::nullopt;
  const auto value = link::CreateRunStopProgramSelectionAccepted(builder, revision, indices);
  link::L1AcceptedFrameIn accepted;
  accepted.request_id = answer.request_id;
  accepted.value = {link::L1Accepted::run_stop_program_selection, nullptr,
                    encoder.Adopt(value.Union())};
  link::L1FrameIn frame;
  frame.message = {link::L1Message::accepted, &accepted};
  const auto root = link::Encode(encoder, frame);
  if (encoder.failed()) return {};
  const auto bytes = encoder.Finish(root, link::L1FrameIdentifier());
  if (bytes.empty()) return {};
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

} // namespace

struct SelectionAnswerResources {
  SelectionAnswerResources(std::size_t nodes, std::size_t routes, std::size_t mask_bytes)
      : encoding(std::make_shared<SelectionAnswerEncoding>(nodes)),
        storage(std::make_shared<engine_link::SelectionStorage>(routes, mask_bytes)) {}

  std::shared_ptr<void> encoding;
  std::shared_ptr<engine_link::SelectionStorage> storage;
};

engine_link::SelectionAnswer MakeSelectionAnswer(
    const std::uint64_t request_id, const core::ProgramSelectionSnapshot &selection,
    const SelectionAnswerResources &resources) {
  return {request_id, selection.capture, selection.hold_revision, selection.all,
          selection.groups, EncodeSelectionAnswer, resources.encoding, resources.storage};
}

namespace {

using flatbuffers::Offset;
using link::L1Request;

constexpr std::string_view kInvalidCode = "execution_command_invalid";
constexpr std::string_view kConditionUnsupportedCode = "watch_value_condition_unsupported";

[[nodiscard]] std::string_view Producer() noexcept { return engine_link::kExecutionHostReceiver.producer; }

[[nodiscard]] core::ErrorDTO Error(const std::string_view code,
                                   const std::optional<core::ErrorReason> reason = std::nullopt) {
  auto error = core::MakeError(code);
  if (reason) error.reason = *reason;
  return error;
}

/// `execution_command_invalid` with its typed problem (program_run arm).
[[nodiscard]] core::ErrorDTO Invalid(std::string path, const core::ProblemKind kind) {
  return core::ProblemError(std::move(path), kind).AsError<link::ErrorDetailsProgramRunT>(kInvalidCode);
}

/// `internal_error` for a defect caught at the request boundary: a ManyForge
/// exception as its typed cause, any other one's what() as outside text.
[[nodiscard]] core::ErrorDTO InternalError(const std::exception &exception) {
  auto error = core::MakeError(core::error_codes::kInternalError);
  if (dynamic_cast<const core::TypedError *>(&exception) != nullptr ||
      dynamic_cast<const core::ProblemError *>(&exception) != nullptr)
    core::SetCause(error, core::CauseOf(exception, error.code, Producer()));
  else
    core::SetExternalText(error, exception.what());
  return error;
}

// ---------------------------------------------------------------------------
// Encoders (OD-470 (ax), C2): one per answering thread, reused.

/// The answering thread's answer encoder: the L1 answer bound, reserved up
/// front (catalog kL1FrameReservedUpFront). Every answer begins it and
/// finishes it on the same thread; the host's handler writes its value into it.
[[nodiscard]] link::Encoder &AnswerEncoder() {
  thread_local link::Encoder encoder(link::catalog::kL1FrameAnswerBytes, link::catalog::kL1FrameAnswerOffsets,
                                     link::catalog::kL1FrameReservedUpFront);
  return encoder;
}

/// The bodies of the commands an element builds itself (an operation query,
/// a targeted Stop or Reset, a recovery, an input script's START and END, a
/// watch's registration and release, a job's cancel): cold, request sized.
[[nodiscard]] link::Encoder &CommandEncoder() {
  thread_local link::Encoder encoder(link::catalog::kL1FrameRequestBytes, link::catalog::kL1FrameRequestOffsets,
                                     false);
  return encoder;
}

/// The table `value` the host wrote into `fbb`.
template <class T>
[[nodiscard]] const T *Read(Builder &fbb, const Offset<void> value) {
  return flatbuffers::GetTemporaryPointer<T>(fbb, Offset<T>(value.o));
}

/// The offset of an object already in `fbb` (a member of a table the host
/// wrote), to embed it in a new table without a copy.
template <class T>
[[nodiscard]] Offset<T> OffsetOf(Builder &fbb, const T *object) {
  const auto *end = fbb.GetCurrentBufferPointer() + fbb.GetSize();
  return Offset<T>(static_cast<flatbuffers::uoffset_t>(end - reinterpret_cast<const std::uint8_t *>(object)));
}

/// The body of a command just written into the command encoder.
template <class T>
[[nodiscard]] const void *Body(link::Encoder &command, const Offset<T> offset) {
  return flatbuffers::GetTemporaryPointer<T>(command.builder(), offset);
}

[[nodiscard]] Offset<link::RequestAttribution> InternalAttribution(Builder &fbb) {
  // The internal attribution of the engine's requests (contract §1; the core
  // gateway's for the runner).
  return link::CreateRequestAttribution(fbb, link::AttributionAssurance::unverified, 0,
                                        link::AttributionTransport::internal);
}

[[nodiscard]] std::string Bytes(const std::span<const std::uint8_t> bytes) {
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

/// The frame of `message` (its `L1Message` arm); empty when it passed the
/// answer bound.
template <class In>
[[nodiscard]] std::string Finish(link::Encoder &encoder, const link::L1Message arm, const In &message) {
  link::L1FrameIn root;
  root.message = {arm, &message};
  const auto offset = link::Encode(encoder, root);
  if (encoder.failed()) return {};
  const auto bytes = encoder.Finish(offset, link::L1FrameIdentifier());
  if (encoder.failed()) return {};
  return Bytes(bytes);
}

[[nodiscard]] std::string ResultFrame(link::Encoder &encoder, const std::uint64_t request_id,
                                      const link::L1Result arm, const Offset<void> value) {
  link::L1ResultFrameIn result;
  result.request_id = request_id;
  result.value = {arm, nullptr, encoder.Adopt(value)};
  if (encoder.failed()) return {};
  return Finish(encoder, link::L1Message::result, result);
}

[[nodiscard]] std::string AcceptedFrame(link::Encoder &encoder, const std::uint64_t request_id,
                                        const link::L1Accepted arm, const Offset<void> value) {
  link::L1AcceptedFrameIn accepted;
  accepted.request_id = request_id;
  accepted.value = {arm, nullptr, encoder.Adopt(value)};
  if (encoder.failed()) return {};
  return Finish(encoder, link::L1Message::accepted, accepted);
}

/// A refusal: the result frame's typed LinkError (the code's own details
/// shape, else `fallback`), producer the host's; with `start`, the Mock
/// START the request's element acknowledged before it was refused, once,
/// beside the error (BATCH-050-ROWS-2 B1).
[[nodiscard]] std::string ErrorFrame(link::Encoder &encoder, const std::uint64_t request_id,
                                     const core::ErrorDTO &error,
                                     const link::StartMockIoNodeSimulationReply *start = nullptr) {
  encoder.Begin();
  link::LinkErrorIn written;
  written.built = encoder.Adopt(typed_values::WriteLinkError(encoder.builder(), error, Producer()));
  link::StartMockIoNodeSimulationReplyIn started;
  if (start != nullptr) started.built = link::Copy(encoder, *start);
  if (encoder.failed()) return {};
  link::L1ResultFrameIn result;
  result.request_id = request_id;
  result.error = &written;
  if (start != nullptr) result.mock_simulation = &started;
  return Finish(encoder, link::L1Message::result, result);
}

/// An answer that passed the frame bound ends the request with the link's
/// own refusal (kExecutionHostReceiver.frame_too_large_code).
void RefuseTooLarge(Reply &reply) {
  static_cast<void>(reply.Refuse(engine_link::CodeError(
      engine_link::kExecutionHostReceiver.frame_too_large_code, std::nullopt, Producer())));
}

void SendResult(Reply &reply, std::string frame) {
  if (frame.empty()) {
    RefuseTooLarge(reply);
    return;
  }
  static_cast<void>(reply.Result(std::move(frame)));
}

/// False (and the request refused) when the frame passed the bound.
bool SendAccepted(Reply &reply, std::string frame) {
  if (frame.empty()) {
    RefuseTooLarge(reply);
    return false;
  }
  static_cast<void>(reply.Accepted(std::move(frame)));
  return true;
}

void Refuse(Reply &reply, const core::ErrorDTO &error) {
  SendResult(reply, ErrorFrame(AnswerEncoder(), reply.request_id(), error));
}

/// A refusal after the element's Mock START was acknowledged (`start`, in
/// the answer encoder): the START goes on the refusal (B1), so the engine
/// records it for every refusal code. The START is copied out first, as the
/// refusal begins the answer anew.
void RefuseStarted(Reply &reply, const Offset<link::StartMockIoNodeSimulationReply> start,
                   const core::ErrorDTO &error) {
  auto &answer = AnswerEncoder();
  if (start.IsNull()) {
    Refuse(reply, error);
    return;
  }
  auto &scratch = CommandEncoder();
  scratch.Begin();
  scratch.builder().Finish(link::Copy(scratch, *Read<link::StartMockIoNodeSimulationReply>(answer.builder(), start.Union())));
  SendResult(reply, ErrorFrame(answer, reply.request_id(), error,
                               flatbuffers::GetRoot<link::StartMockIoNodeSimulationReply>(
                                   scratch.builder().GetBufferPointer())));
}

void Result(Reply &reply, link::Encoder &encoder, const link::L1Result arm, const Offset<void> value) {
  SendResult(reply, ResultFrame(encoder, reply.request_id(), arm, value));
}

bool Accept(Reply &reply, link::Encoder &encoder, const link::L1Accepted arm, const Offset<void> value) {
  return SendAccepted(reply, AcceptedFrame(encoder, reply.request_id(), arm, value));
}

// ---------------------------------------------------------------------------
// The rows: today's command and the answer arms of each body (l1.fbs,
// l1_values.fbs).

struct Arms {
  link::Command command{link::Command::NONE};
  link::L1Accepted accepted{link::L1Accepted::NONE};
  link::L1Result result{link::L1Result::NONE};
};

[[nodiscard]] constexpr Arms ArmsOf(const L1Request row) noexcept {
  using C = link::Command;
  using A = link::L1Accepted;
  using R = link::L1Result;
  switch (row) {
    case L1Request::target_submit: return {C::submit, A::target_submit, R::target_submit};
    case L1Request::target_arm: return {C::NONE, A::target_arm, R::target_arm};
    case L1Request::target_disarm: return {C::NONE, A::NONE, R::target_disarm};
    case L1Request::target_prepare: return {C::NONE, A::NONE, R::target_prepare};
    case L1Request::target_discard_preparation:
      return {C::NONE, A::NONE, R::target_discard_preparation};
    case L1Request::target_cancel: return {C::NONE, A::NONE, R::target_cancel};
    case L1Request::target_stop: return {C::stop, A::target_stop, R::target_stop};
    case L1Request::target_reset: return {C::reset, A::target_reset, R::target_reset};
    case L1Request::target_apply_operation_recovery:
      return {C::apply_operation_recovery, A::NONE, R::target_apply_operation_recovery};
    case L1Request::target_apply_operation_recovery_query:
      return {C::apply_operation_recovery, A::NONE, R::target_apply_operation_recovery_query};
    case L1Request::target_close_operation:
      return {C::close_operation, A::NONE, R::target_close_operation};
    case L1Request::target_gripper_command:
      return {C::NONE, A::target_gripper_command, R::target_gripper_command};
    case L1Request::target_query_target: return {C::query_target, A::NONE, R::target_query_target};
    case L1Request::data_exchange_exchange: return {C::NONE, A::NONE, R::data_exchange_exchange};
    case L1Request::data_exchange_cancel: return {C::NONE, A::NONE, R::data_exchange_cancel};
    case L1Request::io_set_io_output: return {C::set_io_output, A::NONE, R::io_set_io_output};
    case L1Request::io_set_io_outputs: return {C::set_io_outputs, A::NONE, R::io_set_io_outputs};
    case L1Request::io_query_target: return {C::query_target, A::NONE, R::io_query_target};
    case L1Request::io_register_io_watch:
      return {C::register_io_watch, A::io_register_io_watch, R::io_register_io_watch};
    case L1Request::io_release_io_watch: return {C::release_io_watch, A::NONE, R::io_release_io_watch};
    case L1Request::io_clear_outside_change:
      return {C::clear_outside_change, A::NONE, R::io_clear_outside_change};
    case L1Request::io_cancel: return {C::NONE, A::NONE, R::io_cancel};
    case L1Request::rules_set_rule_active: return {C::set_rule_active, A::NONE, R::rules_set_rule_active};
    case L1Request::rules_reset_rule_activation:
      return {C::reset_rule_activation, A::NONE, R::rules_reset_rule_activation};
    case L1Request::rules_watch_value: return {C::NONE, A::rules_watch_value, R::rules_watch_value};
    case L1Request::rules_cancel: return {C::NONE, A::NONE, R::rules_cancel};
    case L1Request::values_publish_program_bbkeys:
      return {C::publish_program_bbkeys, A::NONE, R::values_publish_program_bbkeys};
    case L1Request::values_cancel: return {C::NONE, A::NONE, R::values_cancel};
    case L1Request::frames_query_target: return {C::query_target, A::NONE, R::frames_query_target};
    case L1Request::planner_plan_pick: return {C::plan_pick, A::planner_plan_pick, R::planner_plan_pick};
    case L1Request::planner_plan_place: return {C::plan_place, A::planner_plan_place, R::planner_plan_place};
    case L1Request::planner_release_planning_job:
      return {C::release_planning_job, A::NONE, R::planner_release_planning_job};
    case L1Request::planner_cancel: return {C::NONE, A::NONE, R::planner_cancel};
    case L1Request::simulator_simulation_reset: return {C::NONE, A::NONE, R::simulator_simulation_reset};
    case L1Request::simulator_simulation_set_state:
      return {C::NONE, A::NONE, R::simulator_simulation_set_state};
    case L1Request::simulator_simulation_step: return {C::NONE, A::NONE, R::simulator_simulation_step};
    case L1Request::simulator_simulation_set_entity_pose:
      return {C::NONE, A::NONE, R::simulator_simulation_set_entity_pose};
    case L1Request::perception_observe: return {C::NONE, A::perception_observe, R::perception_observe};
    case L1Request::perception_select_part: return {C::NONE, A::NONE, R::perception_select_part};
    case L1Request::perception_mark_part: return {C::NONE, A::NONE, R::perception_mark_part};
    case L1Request::perception_cancel: return {C::NONE, A::NONE, R::perception_cancel};
    case L1Request::simulator_cancel: return {C::NONE, A::NONE, R::simulator_cancel};
    case L1Request::run_open_run: return {C::register_program_run_capture, A::NONE, R::run_open_run};
    case L1Request::run_close_run: return {C::NONE, A::run_close_run, R::run_close_run};
    case L1Request::run_release_manual_operations:
      return {C::NONE, A::NONE, R::run_release_manual_operations};
    case L1Request::run_start_program_selection:
      return {C::start_program_selection, A::NONE, R::run_start_program_selection};
    case L1Request::run_release_program_selection:
      return {C::release_program_selection, A::NONE, R::run_release_program_selection};
    case L1Request::run_read_manual_handover:
      return {C::read_manual_handover, A::NONE, R::run_read_manual_handover};
    case L1Request::run_release_halt: return {C::release_halt, A::NONE, R::run_release_halt};
    case L1Request::run_stop_program_run:
      return {C::stop_program_run, A::run_stop_program_run, R::run_stop_program_run};
    case L1Request::run_stop_program_selection:
      return {C::stop_program_selection, A::run_stop_program_selection, R::run_stop_program_selection};
    case L1Request::run_set_mock_io_run_paused:
      return {C::set_mock_io_run_paused, A::NONE, R::run_set_mock_io_run_paused};
    case L1Request::run_check_program_node_motion_attention:
      return {C::check_program_node_motion_attention, A::NONE, R::run_check_program_node_motion_attention};
    case L1Request::run_reset: return {C::reset, A::run_reset, R::run_reset};
    case L1Request::run_cell_admission_acquire:
      return {C::cell_admission_acquire, A::NONE, R::run_cell_admission_acquire};
    case L1Request::run_cell_admission_release:
      return {C::cell_admission_release, A::NONE, R::run_cell_admission_release};
    case L1Request::run_reset_active_tcp: return {C::reset_active_tcp, A::NONE, R::run_reset_active_tcp};
    case L1Request::run_targets: return {C::targets, A::NONE, R::run_targets};
    case L1Request::run_reset_robot_position:
      return {C::reset_robot_position, A::NONE, R::run_reset_robot_position};
    case L1Request::cell_cell_stop: return {C::cell_stop, A::cell_cell_stop, R::cell_cell_stop};
    case L1Request::run_current_facts: return {C::NONE, A::NONE, R::run_current_facts};
    case L1Request::NONE: break;
  }
  return {};
}

[[nodiscard]] std::optional<NodeKey> NodeOf(const link::L1RequestFrame &frame) {
  const auto *node = frame.node();
  if (node == nullptr) return std::nullopt;
  return NodeKey{node->node_instance_id()->str(), node->node_attempt_id()};
}

[[nodiscard]] std::optional<std::uint64_t> RunOf(const link::L1RequestFrame &frame) {
  const auto run = frame.program_run_id();
  return run ? std::optional<std::uint64_t>(*run) : std::nullopt;
}

[[nodiscard]] bool MatchesRobotMotion(const link::OperationIntent &intent,
                                      std::uint64_t run,
                                      const engine_routing::ElementKey &element) {
  const auto *participants = intent.participants();
  const auto intent_run = intent.program_run_id();
  if (!intent_run || *intent_run != run || participants == nullptr || participants->size() != 1U)
    return false;
  const auto *participant = participants->Get(0);
  const auto *target = participant->target();
  return participant->payload_type() == link::OperationPayload::motion &&
      target->component_id()->string_view() == element.component_id &&
      target->command_target_id()->string_view() == element.command_target_id;
}

[[nodiscard]] link::OperationStateName StateNameOf(const core::OperationStateKind state) noexcept {
  // The same order (shared.fbs OperationStateName, core OperationStateKind).
  return static_cast<link::OperationStateName>(static_cast<std::uint8_t>(state));
}

/// D14, D27, contract §3.1: what a terminal operation says of its motion.
struct MotionSummary {
  link::MotionOutcome outcome{link::MotionOutcome::unknown};
  std::optional<link::MotionEndedBy> ended_by;
  const core::ErrorDTO *terminal_error{nullptr};
  /// D27: where a Move until signal or Probe search ended (its subordinate's
  /// final snapshot), turned into the stop pose on the robot's pool line.
  const core::ParticipantFinalStateDTO *final_state{nullptr};
};

[[nodiscard]] MotionSummary Summarize(const core::OperationStateDTO &state) {
  MotionSummary summary;
  summary.outcome = MotionOutcomeOf(
      state.state, state.preemption ? std::optional(state.preemption->kind) : std::nullopt);
  // A Move until signal or Probe search (its motion carries the captured
  // rule) ended by its condition (`signal_trip`) or at the end of its path
  // (`no_signal_trip`), from the Kernel's own rule outcome; any other motion
  // that succeeded reached its target (`commit` is phase 4's).
  if (summary.outcome == link::MotionOutcome::succeeded) summary.ended_by = link::MotionEndedBy::target;
  for (const auto &participant : state.participants) {
    bool signal_motion = false;
    if (summary.terminal_error == nullptr && participant.terminal_error)
      summary.terminal_error = &*participant.terminal_error;
    for (const auto &rule : participant.io_rule_outcomes) {
      if (rule.terminal_cause == core::MotionExecutionTerminalCause::kSignalTrip) {
        summary.ended_by = link::MotionEndedBy::condition;
        signal_motion = true;
      } else if (rule.terminal_cause == core::MotionExecutionTerminalCause::kNoSignalTrip) {
        summary.ended_by = link::MotionEndedBy::end_reached;
        signal_motion = true;
      } else if (rule.terminal_cause == core::MotionExecutionTerminalCause::kFailed && rule.error) {
        // A trip the Kernel could not contain as authored (beyond its success
        // limit, an unproven stop, a lost source): the interrupt rule's
        // failure is the motion's (interrupt_outcome.py), with its code; the
        // operation's Stop state alone says `interrupted`.
        summary.terminal_error = &*rule.error;
        summary.outcome = link::MotionOutcome::failed;
        summary.ended_by = link::MotionEndedBy::rule_failed;
      }
    }
    if (signal_motion && participant.final_state) summary.final_state = &*participant.final_state;
  }
  return summary;
}

[[nodiscard]] Offset<link::PoseValue> WritePose(Builder &fbb, const core::Pose3DTO &pose) {
  const auto orientation =
      link::CreateQuaternion(fbb, pose.orientation.w, pose.orientation.x, pose.orientation.y, pose.orientation.z);
  const auto position = link::CreatePositionM(fbb, pose.position_m.x_m, pose.position_m.y_m, pose.position_m.z_m);
  return link::CreatePoseValue(fbb, orientation, position);
}

[[nodiscard]] Offset<link::StopPose> WriteStopPose(Builder &fbb, const core::ParticipantFinalStateDTO &final_state,
                                                   const std::optional<core::Pose3DTO> &tcp_pose) {
  const auto names = fbb.CreateVectorOfStrings(final_state.joint_names);
  const auto positions = fbb.CreateVector(final_state.positions_rad);
  const auto joints = link::CreateStopJointPositions(
      fbb, static_cast<std::uint64_t>(std::max<std::int64_t>(final_state.captured_at_ns, 0)), names, positions);
  const auto pose = tcp_pose ? WritePose(fbb, *tcp_pose) : Offset<link::PoseValue>{};
  const auto frame = fbb.CreateString(final_state.base_frame);
  return link::CreateStopPose(fbb, frame, joints, pose);
}

[[nodiscard]] Offset<link::SubmitAccepted> WriteSubmitAccepted(
    Builder &fbb, const link::SubmitReply &value,
    Offset<link::StartMockIoNodeSimulationReply> mock_simulation = {}) {
  const auto *receipt = value.accepted();
  const auto operation_id = receipt->operation_id();
  link::SubmitAcceptedBuilder accepted(fbb);
  accepted.add_accepted_at_ns(receipt->accepted_at_ns());
  accepted.add_operation_id(operation_id);
  accepted.add_operation_revision(receipt->operation_revision());
  accepted.add_participant_assignments(OffsetOf(fbb, receipt->participant_assignments()));
  // The same order (shared.fbs RequestReplayStatus, l1_values.fbs ReplayStatus).
  accepted.add_replay_status(static_cast<link::ReplayStatus>(receipt->replay_status()));
  accepted.add_request_key(OffsetOf(fbb, receipt->request_key()));
  accepted.add_active_tcp(OffsetOf(fbb, value.active_tcp()));
  if (!mock_simulation.IsNull()) accepted.add_mock_simulation(mock_simulation);
  return accepted.Finish();
}

/// OD-651: a reading's prepared value as the evidence's `value`.
[[nodiscard]] std::pair<link::BoundedProgramValue, Offset<void>> WriteConfirmedValue(
    Builder &fbb, const core::IoConditionValueDTO &value) {
  if (const auto *flag = std::get_if<bool>(&value))
    return {link::BoundedProgramValue::bool_value, link::CreateBoolValue(fbb, *flag).Union()};
  if (const auto *integer = std::get_if<std::int64_t>(&value))
    return {link::BoundedProgramValue::int64_value, link::CreateInt64Value(fbb, *integer).Union()};
  if (const auto *real = std::get_if<double>(&value))
    return {link::BoundedProgramValue::float64_value, link::CreateFloat64Value(fbb, *real).Union()};
  return {link::BoundedProgramValue::text_value,
          link::CreateBoundedTextValue(fbb, fbb.CreateString(std::get<std::string>(value))).Union()};
}

/// OD-651 (contract §3.4, D39): A's commit result's `confirmed`, one row per
/// confirm item in the arm's order: its node, the check's result (a
/// decision, wait or guard) or the value (a reading), and the receipt time
/// of the value it was read on when B was sent.
[[nodiscard]] Offset<flatbuffers::Vector<Offset<link::ConfirmationEvidence>>> WriteConfirmations(
    Builder &fbb, const BlendConfirmEffects &effects) {
  std::vector<Offset<link::ConfirmationEvidence>> rows;
  rows.reserve(effects.items().size());
  for (std::size_t i = 0; i < effects.items().size(); ++i) {
    const auto &item = effects.items()[i];
    const auto evidence = effects.Evidence(i);
    const auto node = link::CreateNodeAddress(fbb, item.node.node_attempt_id,
                                              fbb.CreateString(item.node.node_instance_id));
    std::pair<link::BoundedProgramValue, Offset<void>> value{link::BoundedProgramValue::NONE, {}};
    if (item.reading) value = WriteConfirmedValue(fbb, *item.reading);
    link::ConfirmationEvidenceBuilder row(fbb);
    row.add_node(node);
    if (item.reading) {
      row.add_value_type(value.first);
      row.add_value(value.second);
    } else {
      row.add_result(evidence.result);
    }
    row.add_sample_at_ns(static_cast<std::uint64_t>(evidence.sample_at_ns));
    rows.push_back(row.Finish());
  }
  return fbb.CreateVector(rows);
}

using TriggerEntries = Offset<flatbuffers::Vector<Offset<link::TriggerEntry>>>;

/// Every trigger of the motion, fired or not.
[[nodiscard]] TriggerEntries WriteTriggers(Builder &fbb, const MotionTriggers &triggers) {
  const auto &listed = triggers.Listed();
  std::vector<Offset<link::TriggerEntry>> rows;
  rows.reserve(listed.size());
  for (std::size_t index = 0U; index < listed.size(); ++index) {
    const auto &entry = listed[index];
    std::optional<link::TriggerOutcome> outcome;
    Offset<link::LinkError> error;
    if (entry.answer) {
      outcome = TriggerOutcomeOf(*entry.answer);
      if (*outcome != link::TriggerOutcome::succeeded)
        error = typed_values::WriteLinkError(fbb, MotionTriggerWriteError(*entry.answer));
    }
    link::TriggerEntryBuilder row(fbb);
    row.add_index(index);
    row.add_fired(entry.due.has_value());
    if (entry.due) {
      row.add_fired_at_ns(static_cast<std::uint64_t>(entry.due->decided_local_ns));
      row.add_point_used(engine_facts::TriggerPointUsedOf(entry.due->used));
      row.add_lag_s(triggers.rows()[index].lag_s);
      row.add_fired_at_start_by_lag(entry.due->fired_at_start_by_lag);
    }
    if (outcome) row.add_outcome(*outcome);
    if (!error.IsNull()) row.add_error(error);
    rows.push_back(row.Finish());
  }
  return fbb.CreateVector(rows);
}

/// A's commit result's `sent`: the gap effects in tree order; none: omitted.
[[nodiscard]] Offset<flatbuffers::Vector<Offset<link::SentEffect>>> WriteSent(Builder &fbb,
                                                                              const MotionEndRead &end,
                                                                              const MotionFinish &finish) {
  if (!end.blend_committed || !finish.sent) return {};
  std::vector<Offset<link::SentEffect>> rows;
  rows.reserve(finish.sent->size());
  for (const auto &effect : *finish.sent)
    rows.push_back(link::CreateSentEffect(
        fbb, effect.request_id,
        link::CreateNodeAddress(fbb, effect.node.node_attempt_id, fbb.CreateString(effect.node.node_instance_id))));
  return fbb.CreateVector(rows);
}

/// Whether the motion ended by the Stop of the late failure that met it, and
/// not in its own way before that Stop took effect.
[[nodiscard]] bool StoppedByEarlierFailure(const MotionEndRead &end, const MotionFinish &finish) {
  if (!finish.late_stopped || finish.unposted || end.blend_committed || !end.state) return false;
  const auto summary = Summarize(*end.state);
  return summary.outcome == link::MotionOutcome::interrupted && !summary.ended_by;
}

[[nodiscard]] Offset<link::SubmitResult> WriteSubmitResult(Builder &fbb, const MotionEndRead &end,
                                                           const MotionFinish &finish) {
  const auto sent = WriteSent(fbb, end, finish);
  TriggerEntries triggers;
  Offset<link::TriggerTravelled> travelled;
  if (finish.triggers) {
    triggers = WriteTriggers(fbb, *finish.triggers);
    // Where a motion that did not finish got to, for its node's next Start.
    if (!end.blend_committed && end.state && end.state->state != core::OperationStateKind::kCompleted) {
      const auto far = finish.triggers->TravelledSoFar();
      travelled = link::CreateTriggerTravelled(fbb, far.distance_m, far.time_s);
    }
  }
  // OD-502 (67): the result's errors are the typed LinkError.
  if (!end.state) {
    const auto error = end.error ? typed_values::WriteLinkError(fbb, *end.error) : Offset<link::LinkError>{};
    const auto confirmed = end.blend_committed && finish.confirmed
                               ? WriteConfirmations(fbb, *finish.confirmed)
                               : Offset<flatbuffers::Vector<Offset<link::ConfirmationEvidence>>>{};
    link::SubmitResultBuilder result(fbb);
    if (!sent.IsNull()) result.add_sent(sent);
    if (!confirmed.IsNull()) result.add_confirmed(confirmed);
    if (!triggers.IsNull()) result.add_triggers(triggers);
    result.add_outcome(end.blend_committed ? link::MotionOutcome::succeeded : link::MotionOutcome::unknown);
    if (end.blend_committed) result.add_ended_by(link::MotionEndedBy::commit);
    else if (!error.IsNull()) result.add_error(error);
    return result.Finish();
  }
  const auto &state = *end.state;
  const auto summary = Summarize(state);
  auto outcome = finish.unposted ? link::MotionOutcome::unknown : summary.outcome;
  Offset<link::NodeAddress> caused_by;
  if (StoppedByEarlierFailure(end, finish)) {
    const auto &node = finish.late.front().node;
    outcome = link::MotionOutcome::stopped_by_earlier_failure;
    caused_by = link::CreateNodeAddress(fbb, node.node_attempt_id, fbb.CreateString(node.node_instance_id));
  }
  std::optional<core::ErrorDTO> grasp_error;
  if (finish.grasp_confirmed && !*finish.grasp_confirmed) {
    // Today's runner: a Close without evidence fails the node with
    // `grasp_not_confirmed`.
    outcome = link::MotionOutcome::failed;
    grasp_error = Error("grasp_not_confirmed", core::ErrorReason::grasp_stall_window_not_reached);
  }
  const auto operation = typed_values::WriteOperationState(fbb, state);
  const auto rejected = outcome == link::MotionOutcome::failed && !end.blend_committed &&
                                !grasp_error && summary.terminal_error != nullptr
                            ? typed_values::WriteRejectedPose(fbb, *summary.terminal_error)
                            : Offset<link::RejectedPose>{};
  const auto terminal_error = summary.terminal_error != nullptr
                                  ? typed_values::WriteLinkError(fbb, *summary.terminal_error)
                                  : Offset<link::LinkError>{};
  const auto stop_pose = summary.final_state != nullptr && finish.pose_read && !finish.unposted
                             ? WriteStopPose(fbb, *summary.final_state, finish.tcp_pose)
                             : Offset<link::StopPose>{};
  const auto error = grasp_error ? typed_values::WriteLinkError(fbb, *grasp_error) : Offset<link::LinkError>{};
  const auto confirmed = end.blend_committed && finish.confirmed
                             ? WriteConfirmations(fbb, *finish.confirmed)
                             : Offset<flatbuffers::Vector<Offset<link::ConfirmationEvidence>>>{};
  link::SubmitResultBuilder result(fbb);
  if (!sent.IsNull()) result.add_sent(sent);
  if (!confirmed.IsNull()) result.add_confirmed(confirmed);
  if (!triggers.IsNull()) result.add_triggers(triggers);
  if (!travelled.IsNull()) result.add_travelled(travelled);
  if (!caused_by.IsNull()) result.add_caused_by(caused_by);
  if (end.blend_committed) result.add_ended_by(link::MotionEndedBy::commit);
  else if (summary.ended_by) result.add_ended_by(*summary.ended_by);
  result.add_operation(operation);
  result.add_outcome(end.blend_committed ? link::MotionOutcome::succeeded : outcome);
  result.add_prepared_used(end.prepared_used);
  result.add_resident(end.resident);
  result.add_state(StateNameOf(state.state));
  if (!terminal_error.IsNull()) result.add_terminal_error(terminal_error);
  if (!rejected.IsNull()) result.add_rejected_pose(rejected);
  if (!stop_pose.IsNull()) result.add_stop_pose(stop_pose);
  if (finish.grasp_confirmed) result.add_grasp_confirmed(*finish.grasp_confirmed);
  if (!error.IsNull()) result.add_error(error);
  return result.Finish();
}

[[nodiscard]] Offset<link::StopResult> WriteStopResult(Builder &fbb, const StopEndRead &end) {
  if (end.status) {
    const auto status = typed_values::WriteStopStatus(fbb, *end.status);
    return link::CreateStopResult(fbb, end.status->result != core::StopEventResult::kSomeFailed, status);
  }
  // E4: a failed read is no proof; the outcome is unknown, its typed error
  // carried (B2).
  const auto error = end.error ? typed_values::WriteLinkError(fbb, *end.error) : Offset<link::LinkError>{};
  return link::CreateStopResult(fbb, flatbuffers::nullopt, 0, error, link::StopEndOutcome::unknown);
}

[[nodiscard]] Offset<link::ResetResult> WriteResetResult(Builder &fbb, const ControlEndRead &end) {
  const auto error = end.error ? typed_values::WriteLinkError(fbb, *end.error) : Offset<link::LinkError>{};
  link::ResetResultBuilder result(fbb);
  result.add_outcome(end.outcome);
  if (end.resident) result.add_resident(*end.resident);
  if (!error.IsNull()) result.add_error(error);
  return result.Finish();
}

/// The event id of an accepted Stop (its reply's `accepted`).
[[nodiscard]] std::uint64_t StopEventOf(Builder &fbb, const link::Command type, const Offset<void> value) {
  switch (type) {
    case link::Command::stop_program_run: return Read<link::StopProgramRunReply>(fbb, value)->accepted()->event_id();
    case link::Command::cell_stop: return Read<link::CellStopReply>(fbb, value)->accepted()->event_id();
    case link::Command::stop_program_selection:
      return Read<link::StopProgramSelectionReply>(fbb, value)->accepted()->stop()->event_id();
    default: return Read<link::StopReply>(fbb, value)->accepted()->event_id();
  }
}

/// A router refusal as the result's error (its code, message and the
/// stalled device's details).
[[nodiscard]] core::ErrorDTO ErrorOf(engine_routing::Refusal &refusal) {
  const auto &in = refusal.in();
  auto error = core::MakeError(in.code);
  if (in.reason) error.reason = *in.reason;
  if (in.details.type == link::ErrorDetails::io_signal && in.details.value != nullptr) {
    const auto *stalled = static_cast<const link::ErrorDetailsIoSignalIn *>(in.details.value);
    link::ErrorDetailsIoSignalT arm;
    if (stalled->component_id) arm.component_id = std::string(*stalled->component_id);
    if (stalled->outstanding) arm.outstanding = *stalled->outstanding;
    error.details.Set(std::move(arm));
  } else if (in.details.type == link::ErrorDetails::size_limit && in.details.value != nullptr) {
    const auto *capacity = static_cast<const link::ErrorDetailsSizeLimitIn *>(in.details.value);
    link::ErrorDetailsSizeLimitT arm;
    if (capacity->bound) arm.bound = *capacity->bound;
    if (capacity->element) arm.element = *capacity->element;
    if (capacity->key) arm.key = std::string(*capacity->key);
    error.details.Set(std::move(arm));
  } else if (in.details.type == link::ErrorDetails::program_run && in.details.value != nullptr) {
    const auto *problem = static_cast<const link::ErrorDetailsProgramRunIn *>(in.details.value)->problem;
    return Invalid(std::string(problem->path), problem->problem);
  }
  return error;
}

/// The request row of an arm's effect: the same command in its own frame.
[[nodiscard]] L1Request RowOf(const link::ArmEffectBody body) noexcept {
  switch (body) {
    case link::ArmEffectBody::io_set_io_output: return L1Request::io_set_io_output;
    case link::ArmEffectBody::io_set_io_outputs: return L1Request::io_set_io_outputs;
    case link::ArmEffectBody::target_gripper_command: return L1Request::target_gripper_command;
    case link::ArmEffectBody::values_publish_program_bbkeys: return L1Request::values_publish_program_bbkeys;
    case link::ArmEffectBody::rules_set_rule_active: return L1Request::rules_set_rule_active;
    case link::ArmEffectBody::io_clear_outside_change: return L1Request::io_clear_outside_change;
    case link::ArmEffectBody::target_submit: return L1Request::target_submit;
    case link::ArmEffectBody::NONE: break;
  }
  return L1Request::NONE;
}

/// `effect` as the request frame the engine would have sent for it; empty when
/// it does not fit one.
[[nodiscard]] std::string EffectFrame(const link::ArmEffect &effect, const std::uint64_t run) {
  auto &encoder = CommandEncoder();
  encoder.Begin();
  const auto body = link::CopyArmEffectBody(encoder, effect.body_type(), effect.body());
  if (encoder.failed()) return {};
  link::ElementIn element;
  if (const auto *id = effect.element()->component_id()) element.component_id = id->string_view();
  if (const auto *id = effect.element()->command_target_id()) element.command_target_id = id->string_view();
  link::NodeAddressIn node;
  node.node_attempt_id = effect.node()->node_attempt_id();
  node.node_instance_id = effect.node()->node_instance_id()->string_view();
  link::L1RequestFrameIn request;
  request.request_id = effect.request_id();
  request.program_run_id = run;
  request.node = &node;
  request.element = &element;
  request.body = {RowOf(effect.body_type()), nullptr, body};
  return Finish(encoder, link::L1Message::request, request);
}

/// The failure a gap effect's result carries, judged as the engine judges it
/// for the effect's node; nullopt for a success. A published value has none:
/// the engine's publisher deals with a refused one.
[[nodiscard]] std::optional<core::ErrorDTO> GapFailureOf(const L1Request row, const link::L1ResultFrame &result) {
  const auto failure = [](const link::LinkError *error, core::ErrorDTO otherwise) {
    if (error == nullptr) return otherwise;
    core::ErrorDTO own;
    error->UnPackTo(&own);
    return own;
  };
  if (row == L1Request::values_publish_program_bbkeys) return std::nullopt;
  if (result.error() != nullptr) return failure(result.error(), {});
  switch (row) {
    case L1Request::io_set_io_output:
    case L1Request::io_set_io_outputs: {
      const link::IoOutputWriteResult *write = nullptr;
      if (const auto *one = result.value_as_io_set_io_output()) write = one->result();
      else if (const auto *several = result.value_as_io_set_io_outputs()) write = several->result();
      if (write != nullptr && write->outcome() == link::ActionOutcome::succeeded) return std::nullopt;
      return failure(write != nullptr ? write->error() : nullptr,
                     Error(core::error_codes::kOwnerRequestFailed, core::ErrorReason::output_write_failed));
    }
    case L1Request::target_gripper_command: {
      const auto *command = result.value_as_target_gripper_command();
      if (command != nullptr && command->outcome() == link::GripperCommandOutcome::succeeded) return std::nullopt;
      return failure(command != nullptr ? command->error() : nullptr, Error(core::error_codes::kOperationFailed));
    }
    case L1Request::target_submit: {
      const auto *submit = result.value_as_target_submit();
      if (submit != nullptr && submit->outcome() == link::MotionOutcome::succeeded) return std::nullopt;
      const auto *error = submit == nullptr                     ? nullptr
                          : submit->terminal_error() != nullptr ? submit->terminal_error()
                                                                : submit->error();
      return failure(error, Error(core::error_codes::kOperationFailed));
    }
    default: return std::nullopt;
  }
}

}  // namespace

// ---------------------------------------------------------------------------

link::MotionOutcome MotionOutcomeOf(const core::OperationStateKind state,
                                    const std::optional<core::OperationPreemptionKind> preemption) noexcept {
  if (preemption == core::OperationPreemptionKind::kPreempted) return link::MotionOutcome::preempted;
  if (preemption == core::OperationPreemptionKind::kSupersededUnsent) return link::MotionOutcome::superseded;
  switch (state) {
    case core::OperationStateKind::kCompleted: return link::MotionOutcome::succeeded;
    case core::OperationStateKind::kStopped:
    case core::OperationStateKind::kInterrupted:
    case core::OperationStateKind::kCancelledPreDispatch: return link::MotionOutcome::interrupted;
    default: return link::MotionOutcome::failed;
  }
}

std::string MotionCancelStopKey(const core::RequestKey &submit_key) {
  constexpr std::uint8_t kOperationStopPart = 8U;
  return core::RequestKeyText(submit_key.WithPart(kOperationStopPart));
}

std::string LateFailureStopKey(const core::RequestKey &submit_key) {
  constexpr std::uint8_t kLateFailureStopPart = 12U;
  return core::RequestKeyText(submit_key.WithPart(kLateFailureStopPart));
}

const link::IoWatchRegistration &EngineElements::Registration::table() const {
  return *flatbuffers::GetRoot<link::IoWatchRegistration>(bytes.data());
}

// ---------------------------------------------------------------------------

std::optional<core::ErrorDTO> CheckExchangeReadiness(
    std::span<const core::ProgramDataExchangeBindingDTO> bindings, const ExchangeDevices &devices) {
  for (const auto &binding : bindings) {
    const auto found = devices.find(binding.component_id);
    const auto adapter = found == devices.end() ? nullptr : found->second.lock();
    if (adapter && adapter->Ready()) continue;
    link::ErrorDetailsComponentActionT details;
    details.component_id = binding.component_id;
    details.effect = "none";
    return core::MakeError("component_not_ready", std::move(details));
  }
  return std::nullopt;
}

std::variant<core::PreparedJoinResult, core::ErrorDTO> EngineHost::PrepareTarget(
    std::uint64_t, std::uint64_t, const link::PrepareMembers &, std::optional<std::uint64_t>,
    std::stop_token) noexcept {
  return Invalid("target_prepare", core::ProblemKind::unsupported);
}

std::optional<core::ErrorDTO> EngineHost::DiscardTargetPreparation(
    std::uint64_t, std::uint64_t, std::string_view, std::string_view) noexcept {
  return Invalid("target_discard_preparation", core::ProblemKind::unsupported);
}

ReplyOutcome EngineHost::SubmitTarget(std::uint64_t, const link::SubmitCommand &submit,
                                      std::optional<std::uint64_t>,
                                      std::shared_ptr<core::IExecutionMotionEffects>, Lane lane, Builder &builder,
                                      std::stop_token stop) noexcept {
  return Run(link::Command::submit, &submit, lane, builder, stop);
}

ReplyOutcome EngineHost::ArmTarget(
    std::uint64_t, std::uint64_t, std::uint64_t, const link::ArmMembers &,
    std::shared_ptr<core::ExecutionDispatchToken>, Builder &, std::stop_token) noexcept {
  return host_detail::Refuse(Invalid("target_arm", core::ProblemKind::unsupported));
}

core::BlendDisposition EngineHost::BlendState(
    std::uint64_t, const std::shared_ptr<core::ExecutionDispatchToken> &) noexcept {
  return core::BlendDisposition::kWaiting;
}

std::variant<ConfirmBinding, core::ErrorDTO> EngineHost::BindConfirm(
    std::uint64_t, std::span<const core::IoConfirmItemDTO>) noexcept {
  return Invalid("target_arm.confirm", core::ProblemKind::unsupported);
}

namespace {

using core::IoConditionCompareDTO;
using core::IoConditionComparison;
using core::IoConditionInputReferenceDTO;
using core::IoConditionValueDTO;
using core::IoConditionValueKind;

/// A key comparison's operand (its key's declared type, contract §5.4).
[[nodiscard]] std::optional<std::pair<IoConditionValueDTO, IoConditionValueKind>> OperandOf(
    const link::WatchValueCondition &condition) {
  switch (condition.value_type()) {
    case link::ComparisonValue::bool_value:
      return std::pair{IoConditionValueDTO(condition.value_as_bool_value()->value()), IoConditionValueKind::kBoolean};
    case link::ComparisonValue::int64_value:
      return std::pair{IoConditionValueDTO(std::int64_t{condition.value_as_int64_value()->value()}),
                       IoConditionValueKind::kInt64};
    case link::ComparisonValue::float64_value:
      return std::pair{IoConditionValueDTO(condition.value_as_float64_value()->value()), IoConditionValueKind::kFloat64};
    case link::ComparisonValue::text_value:
      return std::pair{IoConditionValueDTO(std::in_place_type<std::string>, condition.value_as_text_value()->value()->str()),
                       IoConditionValueKind::kString};
    default:
      return std::nullopt;
  }
}

[[nodiscard]] IoConditionComparison ComparisonOf(const link::ComparisonOperator op) noexcept {
  switch (op) {
    case link::ComparisonOperator::ne: return IoConditionComparison::kNotEqual;
    case link::ComparisonOperator::lt: return IoConditionComparison::kLess;
    case link::ComparisonOperator::le: return IoConditionComparison::kLessEqual;
    case link::ComparisonOperator::gt: return IoConditionComparison::kGreater;
    case link::ComparisonOperator::ge: return IoConditionComparison::kGreaterEqual;
    case link::ComparisonOperator::eq: break;
  }
  return IoConditionComparison::kEqual;
}

constexpr std::string_view kInterruptStatePrefix = "interrupt_state.";

/// A key source's one input: `interrupt_state.<rule>` the rule's state (a
/// string), any other key the served Program value of the operand's type.
[[nodiscard]] core::IoConditionInputDTO KeyInputOf(const std::string_view key, const IoConditionValueKind kind) {
  if (key.starts_with(kInterruptStatePrefix))
    return {core::IoConditionRuleStateDTO{core::InterruptPolicyId(std::string(key.substr(kInterruptStatePrefix.size())))},
            IoConditionValueKind::kString};
  return {core::IoConditionBlackboardKeyDTO{std::string(key)}, kind};
}

/// The engine's comparison (node_actions.cpp Compare) as one condition: the
/// operator against the operand; a numeric equality with a tolerance as the
/// band [value - tolerance, value + tolerance] (under a Not for `!=`).
void KeyConditionOf(const link::WatchValueCondition &condition, IoConditionValueDTO operand,
                    std::vector<core::IoConditionNodeDTO> &nodes) {
  const auto op = condition.operator_();
  const auto tolerance = condition.tolerance();
  const IoConditionInputReferenceDTO input{0U};
  const double *real = std::get_if<double>(&operand);
  const std::int64_t *integer = std::get_if<std::int64_t>(&operand);
  if (tolerance.has_value() && (real != nullptr || integer != nullptr) &&
      (op == link::ComparisonOperator::eq || op == link::ComparisonOperator::ne)) {
    const double value = real != nullptr ? *real : static_cast<double>(*integer);
    nodes.push_back(IoConditionCompareDTO{IoConditionComparison::kGreaterEqual, input,
                                          IoConditionValueDTO(value - *tolerance)});
    nodes.push_back(IoConditionCompareDTO{IoConditionComparison::kLessEqual, input,
                                          IoConditionValueDTO(value + *tolerance)});
    nodes.push_back(core::IoConditionAllDTO{{0U, 1U}});
    if (op == link::ComparisonOperator::ne) nodes.push_back(core::IoConditionNotDTO{2U});
    return;
  }
  nodes.push_back(IoConditionCompareDTO{ComparisonOf(op), input, std::move(operand)});
}

/// A reading (a read feeding B, ArmConfirmReading) is confirmed when the
/// value read at the send equals the scalar value B was prepared with
/// (OD-651; contract O7, O8: no pose or joint read is confirmable); nullopt
/// for any other kind (refused).
[[nodiscard]] std::optional<IoConditionValueDTO> ReadingOperandOf(const link::ArmConfirmReading &reading) {
  switch (reading.value_type()) {
    case link::ProgramValue::bool_value: return IoConditionValueDTO(reading.value_as_bool_value()->value());
    case link::ProgramValue::int64_value:
      return IoConditionValueDTO(std::int64_t{reading.value_as_int64_value()->value()});
    case link::ProgramValue::float64_value: return IoConditionValueDTO(reading.value_as_float64_value()->value());
    case link::ProgramValue::text_value:
      return IoConditionValueDTO(std::in_place_type<std::string>, reading.value_as_text_value()->value()->str());
    default:
      return std::nullopt;  // a pose, a joint value or a list: not confirmable
  }
}

[[nodiscard]] IoConditionValueKind KindOf(const IoConditionValueDTO &value) noexcept {
  return std::holds_alternative<bool>(value)           ? IoConditionValueKind::kBoolean
         : std::holds_alternative<std::int64_t>(value) ? IoConditionValueKind::kInt64
         : std::holds_alternative<double>(value)       ? IoConditionValueKind::kFloat64
                                                       : IoConditionValueKind::kString;
}

}  // namespace

std::variant<BlendConfirmItems, core::ErrorDTO> BlendConfirmItemsOf(const link::ArmMembers &members) {
  BlendConfirmItems out;
  const auto *confirm = members.confirm();
  if (confirm == nullptr) return out;
  out.conditions.reserve(confirm->size());
  out.items.reserve(confirm->size());
  for (const link::ArmConfirm *row : *confirm) {
    core::IoConfirmItemDTO condition;
    BlendConfirmItem item;
    item.node = NodeKey{row->node()->node_instance_id()->str(), row->node()->node_attempt_id()};
    const auto *reading = row->expected_as_reading();
    std::optional<IoConditionValueDTO> prepared;
    if (reading != nullptr) {
      prepared = ReadingOperandOf(*reading);
      if (!prepared) return Invalid("target_arm.confirm.expected", core::ProblemKind::unsupported);
    }
    if (const auto *io = row->source_as_io()) {
      // An input's level: its check (== expected_value) is the decision's
      // result; a reading compares the input itself.
      if (io->condition()->kind() != link::IoWatchConditionKind::level)
        return Invalid("target_arm.confirm.source.condition", core::ProblemKind::unsupported);
      condition.condition.inputs.push_back(
          {core::IoSignalId{core::ControllableComponentId(io->signal()->component_id()->str()),
                            io->signal()->signal_name()->str()},
           IoConditionValueKind::kBoolean});
      if (prepared && KindOf(*prepared) != IoConditionValueKind::kBoolean)
        return Invalid("target_arm.confirm.expected", core::ProblemKind::wrong_type);
      condition.condition.nodes.push_back(IoConditionCompareDTO{
          IoConditionComparison::kEqual, IoConditionInputReferenceDTO{0U},
          prepared ? *prepared : IoConditionValueDTO(io->condition()->expected_value())});
    } else if (const auto *key = row->source_as_key()) {
      auto operand = OperandOf(*key->condition());
      if (!operand) return Invalid("target_arm.confirm.source.condition.value", core::ProblemKind::unsupported);
      const auto name = key->key()->string_view();
      condition.condition.inputs.push_back(KeyInputOf(name, operand->second));
      if (prepared) {
        if (KindOf(*prepared) != condition.condition.inputs.front().value_kind)
          return Invalid("target_arm.confirm.expected", core::ProblemKind::wrong_type);
        condition.condition.nodes.push_back(
            IoConditionCompareDTO{IoConditionComparison::kEqual, IoConditionInputReferenceDTO{0U}, *prepared});
      } else {
        KeyConditionOf(*key->condition(), std::move(operand->first), condition.condition.nodes);
      }
    } else {
      return Invalid("target_arm.confirm.source", core::ProblemKind::unsupported);
    }
    // A decision, wait or guard expects the check's result; a reading that
    // its value equals the prepared one.
    const auto *decision = row->expected_as_decision();
    condition.expected = decision != nullptr ? decision->result() : true;
    item.reading = std::move(prepared);
    out.conditions.push_back(std::move(condition));
    out.items.push_back(std::move(item));
  }
  return out;
}

BlendConfirmEffects::BlendConfirmEffects(ConfirmBinding bound, std::vector<BlendConfirmItem> items)
    : bound_(std::move(bound)), items_(std::move(items)) {}

bool BlendConfirmEffects::ConfirmAtSend() noexcept {
  const std::size_t missed = bound_.service->ReadConfirm(*bound_.binding);
  missed_.store(missed, std::memory_order_release);
  return missed == core::kIoConfirmPassed;
}

const NodeKey *BlendConfirmEffects::MissedNode() const noexcept {
  const std::size_t missed = missed_.load(std::memory_order_acquire);
  return missed < items_.size() ? &items_[missed].node : nullptr;
}

core::IoConfirmEvidenceDTO BlendConfirmEffects::Evidence(const std::size_t index) const noexcept {
  return bound_.binding->Evidence(index);
}

EngineElements::EngineElements(EngineHost &host, FactHooks facts, core::ExecutionEventChangeSignal &signal)
    : host_(host), facts_(std::move(facts)), signal_(signal) {}

EngineElements::~EngineElements() { Stop(); }

void EngineElements::Attach(engine_routing::EngineRequestRouter &router) noexcept { router_ = &router; }

engine_routing::EngineRequestRouter::Handlers EngineElements::Handlers() {
  return engine_routing::EngineRequestRouter::Handlers{
      [this](RoutedRequest request, Reply reply) { AtOnce(std::move(request), std::move(reply)); },
      [this](RoutedRequest request, Reply reply, std::stop_token stop) {
        OnLine(std::move(request), std::move(reply), stop);
      },
      [this](RoutedRequest request, Reply reply, std::stop_token stop) {
        OnPool(std::move(request), std::move(reply), stop);
      },
      [this](const std::string &device) { return host_.WriteStop(device); }};
}

void EngineElements::Start() {
  thread_ = std::jthread([this](const std::stop_token stop) {
    ::pthread_setname_np(::pthread_self(), "mf_engine_ends");
    Run(stop);
  });
}

void EngineElements::Stop() noexcept {
  if (!thread_.joinable()) return;
  thread_.request_stop();
  signal_.Notify();  // ends WaitAfter
  thread_.join();
}

void EngineElements::Run(const std::stop_token stop) {
  while (!stop.stop_requested()) {
    // Read the generation before the pass: a change during it wakes the
    // next wait at once.
    const core::WakeGeneration seen = signal_.Generation();
    static_cast<void>(Pump());
    signal_.WaitAfter(seen, stop);
  }
}

std::variant<std::shared_ptr<MotionTriggers>, core::ErrorDTO> EngineElements::MakeTriggers(
    const RoutedRequest &request, const flatbuffers::Vector<Offset<link::TriggerRequest>> *triggers,
    const std::uint64_t blend_chain) {
  if (triggers == nullptr || triggers->size() == 0U) return std::shared_ptr<MotionTriggers>{};
  const auto run = RunOf(request.frame());
  const auto node = NodeOf(request.frame());
  if (!run || !node || router_ == nullptr) return Invalid("submit.triggers", core::ProblemKind::not_allowed);
  auto rows = MotionTriggerRowsOf(*triggers);
  for (auto &row : rows) {
    auto lag = host_.OutputLag(*run, row.output.signal);
    if (auto *unknown = std::get_if<core::ErrorDTO>(&lag)) return std::move(*unknown);
    row.lag_s = std::get<double>(lag);
  }
  const auto &before = *triggers->Get(0U)->travelled();
  auto made = std::make_shared<MotionTriggers>(
      MotionTriggers::Owner{*run, request.request.request_id(), blend_chain, *node}, std::move(rows),
      MotionTriggers::Travelled{before.distance_m(), before.time_s()});
  for (std::size_t index = 0U; index < made->rows().size(); ++index) {
    const auto &row = made->rows()[index];
    if (row.fired_before) continue;
    auto write = router_->ReserveDeviceWrite(
        row.output.device, *run, node->node_instance_id + "/" + std::to_string(index),
        [this, index, run = *run, node = *node, output = row.output, stop = host_.WriteStop(row.output.device),
         kept = std::weak_ptr(made)] {
          auto answer = host_.WriteValve(run, node, output, stop);
          if (const auto owner = kept.lock()) owner->Answered(index, std::move(answer));
        });
    if (auto *refusal = std::get_if<engine_routing::Refusal>(&write)) return ErrorOf(*refusal);
    made->Reserve(index, std::move(std::get<std::shared_ptr<engine_routing::Reservation>>(write)));
  }
  return made;
}

void EngineElements::ReportTriggers() {
  std::vector<std::shared_ptr<MotionTriggers>> open;
  {
    std::lock_guard lock(mutex_);
    open.reserve(triggers_.size());
    for (const auto &[request_id, triggers] : triggers_) open.push_back(triggers);
  }
  for (const auto &triggers : open) {
    triggers->SendDue();
    FailTriggers(*triggers, triggers->Report(facts_));
    if (!triggers->Settled()) continue;
    std::lock_guard lock(mutex_);
    triggers_.erase(triggers->owner().request_id);
  }
}

void EngineElements::FailTriggers(const MotionTriggers &triggers,
                                  std::vector<std::pair<std::uint8_t, core::ErrorDTO>> failures) {
  const auto &owner = triggers.owner();
  for (auto &[index, error] : failures)
    FailLate(LateFailure{owner.program_run_id, owner.blend_chain, owner.request_id, index, owner.node, std::move(error)});
}

bool EngineElements::Pump() {
  ReportTriggers();
  struct Probe {
    std::uint64_t request_id;
    OpenedKind kind;
    std::uint64_t id;
    std::optional<core::RequestKey> key;
    std::uint64_t revision;
  };
  struct HeldNode {
    std::uint64_t program_run_id;
    NodeKey node;
    std::stop_source cancel;
  };
  std::vector<Probe> probes;
  decltype(retired_urgent_stops_) retired;
  std::vector<HeldNode> nodes;
  std::vector<std::uint64_t> exchanges;
  std::vector<std::uint64_t> blends;
  std::vector<ReadyPreparation> preparations;
  {
    std::lock_guard lock(mutex_);
    for (const auto &[target, preparation] : preparations_)
      if (preparation.watch_discard) preparations.push_back(preparation);
    retired.swap(retired_urgent_stops_);
    probes.reserve(opened_.size() + urgent_stops_.size());
    auto urgent = urgent_stops_.begin();
    const auto append_urgent = [&] {
      const auto &[request_id, route] = *urgent++;
      // The route is kept before the effect, with no event id yet.
      if (route.event_id != 0U)
        probes.push_back(Probe{request_id, OpenedKind::kStop, route.event_id, {}, {}});
    };
    for (const auto &[request_id, opened] : opened_) {
      while (urgent != urgent_stops_.end() && urgent->first < request_id)
        append_urgent();
      if (opened.kind == OpenedKind::kStop && opened.id == 0U) continue;
      if (opened.kind == OpenedKind::kBlend && (opened.id != 0U || opened.predecessor_end))
        blends.push_back(request_id);
      else if ((opened.kind == OpenedKind::kOperation && !opened.successor_request) ||
               opened.kind == OpenedKind::kStop || opened.kind == OpenedKind::kControl)
        probes.push_back(Probe{request_id, opened.kind, opened.id, opened.submit_key, opened.control_revision});
      else if (opened.exchange && opened.exchange->ready.load(std::memory_order_acquire))
        exchanges.push_back(request_id);
      else if ((opened.kind == OpenedKind::kLine || opened.kind == OpenedKind::kExchange) &&
               opened.node && opened.program_run_id &&
               !opened.cancel.stop_requested())
        nodes.push_back(HeldNode{*opened.program_run_id, *opened.node, opened.cancel});
    }
    while (urgent != urgent_stops_.end()) append_urgent();
  }
  // Contract §5.2 row 3: a Stop, Stop all or Halt that holds a pneumatic
  // command's node cancels it as the engine's `cancel` does (its line
  // answers `interrupted`; valves being written complete). No lock held.
  // OD-567: the family decides whether the goal can still be prevented
  // or cancelled. Even an atomic goal keeps its original result route.
  for (auto &node : nodes)
    if (host_.NodeHeld(node.program_run_id, node.node)) node.cancel.request_stop();
  bool ended = false;
  for (const auto request_id : exchanges) {
    if (auto opened = Take(request_id)) {
      FinishExchange(std::move(*opened));
      ended = true;
    }
  }
  for (const auto request_id : blends)
    if (FinishStaleArm(request_id) || FinishBlend(request_id)) ended = true;
  // After the blends: a motion the controller accepted is the running one.
  StopForLateFailures();
  for (const auto &probe : probes) {
    // Memory reads through the port, no lock held.
    if (probe.kind == OpenedKind::kOperation) {
      auto end = host_.MotionEnd(probe.id);
      if (!end) continue;
      // A completed operation is answered once the Kernel has retired it: the
      // next node's motion on this robot would otherwise meet it and be
      // refused as busy. Its retirement wakes this pass.
      if (end->resident && end->state && end->state->state == core::OperationStateKind::kCompleted &&
          !end->state->stop_event_id)
        continue;
      auto opened = Take(probe.request_id, false);
      if (!opened || !opened->reply) continue;  // armed, cancelled or closed meanwhile
      EndMock(probe.request_id);
      ended = true;
      const auto summary = end->state ? Summarize(*end->state) : MotionSummary{};
      if ((opened->grasp_check && end->state && summary.outcome == link::MotionOutcome::succeeded) ||
          summary.final_state != nullptr) {
        FinishOnPool(std::move(*opened), std::move(*end));
        continue;
      }
      AnswerMotionEnd(*opened->reply, opened->row, *end, FinishOf(*opened));
      continue;
    }
    auto &encoder = AnswerEncoder();
    if (probe.kind == OpenedKind::kStop) {
      const auto end = host_.StopEnd(probe.id);
      if (!end) continue;
      auto opened = Take(probe.request_id);
      if (!opened || !opened->reply) continue;
      ended = true;
      encoder.Begin();
      Result(*opened->reply, encoder, ArmsOf(opened->row).result, WriteStopResult(encoder.builder(), *end).Union());
      continue;
    }
    const auto end = host_.ControlEnd(probe.id, *probe.key, probe.revision);
    if (!end) continue;
    auto opened = Take(probe.request_id);
    if (!opened || !opened->reply) continue;
    ended = true;
    encoder.Begin();
    Result(*opened->reply, encoder, ArmsOf(opened->row).result, WriteResetResult(encoder.builder(), *end).Union());
  }
  for (const auto &preparation : preparations) {
    const auto &target = preparation.scope->target;
    // OD-670: a Scene change does not discard a preparation.
    const auto reason = host_.ReadPreparationDiscard(
        preparation.run, preparation.request, target.component_id, target.command_target_id);
    if (!reason) continue;
    {
      std::lock_guard lock(mutex_);
      const auto current = preparations_.find(target);
      if (current == preparations_.end() || current->second.request != preparation.request) continue;
      preparations_.erase(current);
    }
    if (facts_.preparation_discarded) facts_.preparation_discarded(preparation.request, *reason);
    ended = true;
  }
  return ended;
}

void EngineElements::FailLate(LateFailure failure) {
  {
    std::lock_guard lock(mutex_);
    late_failures_.push_back(std::move(failure));
  }
  signal_.Notify();
}

void EngineElements::StopForLateFailures() {
  using Token = core::ExecutionDispatchToken;
  std::vector<LateFailure> failures;
  {
    std::lock_guard lock(mutex_);
    failures.swap(late_failures_);
  }
  for (auto &failure : failures) {
    bool met = false;
    std::uint64_t request_id{};
    std::uint64_t operation{};
    std::optional<core::RequestKey> submit_key;
    {
      std::lock_guard lock(mutex_);
      const auto running = std::find_if(opened_.begin(), opened_.end(), [&](const auto &entry) {
        const auto &opened = entry.second;
        return opened.kind == OpenedKind::kOperation && opened.node &&
               opened.program_run_id == failure.program_run_id && opened.blend_chain == failure.blend_chain;
      });
      if (running != opened_.end()) {
        met = true;
        auto &motion = running->second;
        if (motion.successor_request) {
          // An armed blend goes no further. One the controller accepted is
          // the running motion as soon as FinishBlend has handed over to it:
          // the failure waits for that.
          auto &dispatch = *opened_.at(*motion.successor_request).dispatch;
          if (dispatch.Fence(Token::FenceReason::kDisarmed) == Token::State::kAdmitted &&
              dispatch.FenceBlendAcceptance() == Token::BlendDecision::kAccepted) {
            late_failures_.push_back(std::move(failure));
            continue;
          }
        }
        if (!motion.late_stopped && motion.submit_key) {
          motion.late_stopped = true;
          request_id = running->first;
          operation = motion.id;
          submit_key = motion.submit_key;
        }
        motion.late.push_back(std::move(failure));
      }
    }
    if (!met) {
      if (facts_.late_failure) facts_.late_failure(std::move(failure), 0U);
      continue;
    }
    if (!submit_key || host_.StopForLateFailure(operation, *submit_key)) continue;
    // The motion had ended or another Stop covers it: its own result stands.
    std::lock_guard lock(mutex_);
    if (const auto motion = opened_.find(request_id); motion != opened_.end()) motion->second.late_stopped = false;
  }
}

MotionFinish EngineElements::FinishOf(Opened &opened) {
  if (opened.triggers) {
    // Ahead of whatever the engine sends after the result.
    opened.triggers->SendDue();
    opened.triggers->List(facts_);
  }
  MotionFinish finish;
  finish.triggers = opened.triggers;
  finish.late = std::move(opened.late);
  finish.late_stopped = opened.late_stopped;
  return finish;
}

bool EngineElements::AnswerMotionEnd(Reply &reply, const link::L1Request row, const MotionEndRead &end,
                                     const MotionFinish &finish) {
  const bool stopped = StoppedByEarlierFailure(end, finish);
  const auto fail_late = [&] {
    if (!facts_.late_failure) return;
    for (const auto &failure : finish.late) facts_.late_failure(failure, stopped ? reply.request_id() : 0U);
  };
  if (stopped) fail_late();
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  auto bytes = ResultFrame(encoder, reply.request_id(), ArmsOf(row).result,
                           WriteSubmitResult(encoder.builder(), end, finish).Union());
  const bool fits = !bytes.empty();
  bool queued = false;
  if (fits) queued = reply.Result(std::move(bytes));
  else RefuseTooLarge(reply);
  if (!stopped) fail_late();
  if (finish.triggers) {
    finish.triggers->ReleaseUnsent();
    // The ends thread tells the answers the result does not list.
    finish.triggers->ResultQueued();
    signal_.Notify();
  }
  return queued;
}

void EngineElements::FinishOnPool(Opened opened, MotionEndRead end) {
  struct Finishing {
    Reply reply;
    link::L1Request row;
    MotionEndRead end;
    std::optional<ServoGraspCheck> check;
    std::string component;
    MotionFinish finish;
  };
  auto finishing = std::make_shared<Finishing>(Finishing{std::move(*opened.reply), opened.row, std::move(end),
                                                         std::move(opened.grasp_check), opened.component_id,
                                                         FinishOf(opened)});
  const auto pool = router_ != nullptr ? router_->PlanningPool() : nullptr;
  const bool posted =
      pool != nullptr &&
      pool->Post(core::PlanningPoolElement{core::ControllableComponentId(opened.component_id),
                                           core::CommandTargetId(opened.command_target_id)},
                 [this, finishing]() {
                   auto &finish = finishing->finish;
                   const auto summary = Summarize(*finishing->end.state);
                   // D27: the stop pose replaces the stop state.
                   if (summary.final_state != nullptr) {
                     auto pose = host_.StopTcpPose(*summary.final_state, finishing->component);
                     if (auto *read = std::get_if<std::optional<core::Pose3DTO>>(&pose)) {
                       finish.pose_read = true;
                       finish.tcp_pose = std::move(*read);
                     }
                   }
                   // O16: the grasp evidence of the succeeded Close.
                   if (finishing->check && summary.outcome == link::MotionOutcome::succeeded)
                     finish.grasp_confirmed = host_.ReadServoGrasp(*finishing->check);
                   AnswerMotionEnd(finishing->reply, finishing->row, finishing->end, finish);
                 });
  if (!posted) {
    finishing->finish.unposted = true;
    AnswerMotionEnd(finishing->reply, finishing->row, finishing->end, finishing->finish);
  }
}

void EngineElements::Keep(const std::uint64_t request_id, Opened opened) {
  std::lock_guard lock(mutex_);
  RecycleUrgentStopLocked(urgent_stops_.extract(request_id));
  // With its motion: a write that fails at once finds the one to stop.
  if (opened.triggers) triggers_.insert_or_assign(request_id, opened.triggers);
  opened_.insert_or_assign(request_id, std::move(opened));
}

bool EngineElements::CancelAdmitted(const std::uint64_t request_id, const link::RequestAttribution *attribution,
                                    std::optional<core::ErrorDTO> *refusal) {
  std::uint64_t operation_id{};
  core::RequestKey submit_key;
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(request_id);
    if (found == opened_.end() || !found->second.submit_key)
      return false;
    auto &entry = found->second;
    if (entry.kind != OpenedKind::kOperation &&
        (entry.kind != OpenedKind::kBlend || entry.id == 0U ||
         entry.dispatch->state() != core::ExecutionDispatchToken::State::kAdmitted))
      return false;  // the operation is not ready to address yet
    if (entry.admission_cancelled) return true;
    entry.admission_cancelled = true;
    operation_id = entry.id;
    submit_key = *entry.submit_key;
  }
  // The cancel was answered `cancelling`; the operation's end is the motion's result.
  auto error = host_.CancelMotion(operation_id, submit_key, attribution);
  if (refusal) *refusal = std::move(error);
  signal_.Notify();
  return true;
}

std::optional<EngineElements::Opened> EngineElements::Take(
    const std::uint64_t request_id, const bool allow_armed_predecessor) {
  UrgentStopRoute route;
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(request_id);
    if (found != opened_.end()) {
      if (!allow_armed_predecessor && found->second.successor_request) return std::nullopt;
      return std::move(opened_.extract(found).mapped());
    }
    auto urgent = urgent_stops_.extract(request_id);
    if (urgent.empty()) return std::nullopt;
    route = urgent.mapped();
    RecycleUrgentStopLocked(std::move(urgent));
  }
  Opened opened;
  opened.kind = OpenedKind::kStop;
  opened.program_run_id = route.program_run_id;
  opened.row = route.row;
  opened.id = route.event_id;
  opened.reply.emplace(router_->UrgentStopReply(request_id, route.program_run_id));
  return opened;
}

void EngineElements::RecycleUrgentStopLocked(UrgentStopRoutes::node_type node) noexcept {
  if (node.empty()) return;
  const auto run = route_slots_.find(node.mapped().program_run_id);
  if (run != route_slots_.end()) {
    auto &slots = run->second;
    if (slots.free_stops.size() < slots.stop_capacity &&
        (!node.mapped().selection || node.mapped().selection == slots.selection)) {
      node.key() = 0U;
      node.mapped().selection.reset();
      slots.free_stops.insert(slots.free_stops.end(), std::move(node));
      return;
    }
  }
  if (node.mapped().selection) {
    // Close or a new capture may have released the run's owning reference.
    // Dropping the pool's last pin can free its large arrays.
    node.key() = 0U;
    retired_urgent_stops_.insert(retired_urgent_stops_.end(), std::move(node));
    signal_.Notify();
  }
}

std::optional<std::uint64_t> EngineElements::FindIoWatch(const link::IoWatchRegistration &registration) {
  // A registration is named by its catalog generation and id.
  const auto generation = registration.catalog_generation()->string_view();
  const auto id = registration.registration_id()->string_view();
  std::lock_guard lock(mutex_);
  for (const auto &[request_id, opened] : opened_)
    if (opened.kind == OpenedKind::kIoWatch && opened.registration &&
        opened.registration->catalog_generation == generation && opened.registration->registration_id == id)
      return request_id;
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Dispatch

// The router found the request's row in the catalog before it handed it here.
void EngineElements::AtOnce(RoutedRequest request, Reply reply) { Serve(std::move(request), std::move(reply), {}); }

void EngineElements::OnLine(RoutedRequest request, Reply reply, const std::stop_token stop) {
  Serve(std::move(request), std::move(reply), stop);
}

void EngineElements::OnPool(RoutedRequest request, Reply reply, const std::stop_token stop) {
  Serve(std::move(request), std::move(reply), stop);
}

void EngineElements::Serve(RoutedRequest request, Reply reply, const std::stop_token stop) {
  try {
    const auto &frame = request.frame();
    const auto arms = ArmsOf(frame.body_type());
    switch (frame.body_type()) {
      case L1Request::target_cancel:
      case L1Request::data_exchange_cancel:
      case L1Request::io_cancel:
      case L1Request::rules_cancel:
      case L1Request::values_cancel:
      case L1Request::planner_cancel:
      case L1Request::perception_cancel:
      case L1Request::simulator_cancel: Cancel(request, std::move(reply)); return;
      case L1Request::perception_observe:
      case L1Request::perception_select_part:
      case L1Request::perception_mark_part: Perceive(request, std::move(reply), stop); return;
      case L1Request::run_open_run: OpenRun(request, std::move(reply)); return;
      case L1Request::run_close_run: CloseRun(request, std::move(reply), stop); return;
      case L1Request::run_release_manual_operations:
        ReleaseManualOperations(request, std::move(reply), stop);
        return;
      case L1Request::io_register_io_watch: RegisterIoWatch(request, std::move(reply)); return;
      case L1Request::io_release_io_watch: ReleaseIoWatch(request, std::move(reply)); return;
      case L1Request::rules_watch_value: WatchValue(request, std::move(reply)); return;
      case L1Request::planner_plan_pick:
      case L1Request::planner_plan_place: PlanJob(request, std::move(reply), stop); return;
      case L1Request::target_gripper_command: GripperCommand(request, std::move(reply), stop); return;
      case L1Request::data_exchange_exchange: Exchange(request, std::move(reply)); return;
      case L1Request::simulator_simulation_reset:
      case L1Request::simulator_simulation_set_state:
      case L1Request::simulator_simulation_step:
      case L1Request::simulator_simulation_set_entity_pose: Simulate(request, std::move(reply), stop); return;
      case L1Request::target_submit: Submit(request, std::move(reply), stop); return;
      case L1Request::target_arm: Arm(std::move(request), std::move(reply), stop); return;
      case L1Request::target_disarm: Disarm(request, std::move(reply)); return;
      case L1Request::target_prepare: PrepareTarget(request, std::move(reply), stop); return;
      case L1Request::target_discard_preparation:
        DiscardTargetPreparation(request, std::move(reply)); return;
      case L1Request::run_stop_program_run:
      case L1Request::run_stop_program_selection:
      case L1Request::cell_cell_stop:
        // OD-541: the engine sends these Stops on its urgent link (with this
        // route reserved, UrgentEngineCorrelation), never on L1.
        Refuse(reply, Invalid(std::string(link::EnumNameL1Request(frame.body_type())),
                              core::ProblemKind::unsupported));
        return;
      case L1Request::target_stop:
      case L1Request::target_reset:
      case L1Request::target_apply_operation_recovery_query: TargetControl(request, std::move(reply), stop); return;
      case L1Request::run_reset: ControlRequest(request, std::move(reply), arms.command, frame.body()); return;
      case L1Request::values_publish_program_bbkeys: PublishValues(request, std::move(reply)); return;
      case L1Request::io_set_io_output:
      case L1Request::io_set_io_outputs:
        ServeToday(request, std::move(reply), arms.command, frame.body(), request.write_stop);
        return;
      case L1Request::run_current_facts: facts_.current_facts(std::move(request), std::move(reply)); return;
      default: ServeToday(request, std::move(reply), arms.command, frame.body(), stop); return;
    }
  } catch (const std::exception &error) {
    // Never thrown on purpose (the port never throws; bodies are verified):
    // a defect becomes the request's typed result where the reply was not
    // handed on yet.
    if (reply.answerable()) Refuse(reply, InternalError(error));
  } catch (...) {
    if (reply.answerable())
      Refuse(reply, Error(core::error_codes::kInternalError, core::ErrorReason::unknown_non_std_exception));
  }
}

void EngineElements::ServeToday(const RoutedRequest &request, Reply reply, const link::Command type,
                                const void *body, const std::stop_token stop) {
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  const auto &frame = request.frame();
  const auto request_id = request.request.request_id();
  // OD-498 (a) G1-1: an I/O read's Mock input script starts before the read
  // and ends once the read is answered (a request answered at once).
  Offset<link::StartMockIoNodeSimulationReply> mock_simulation;
  bool mock = false;
  const auto *read = frame.body_as_io_query_target();
  // C7: the read's row carries today's command beside its script.
  if (read != nullptr) body = read->read();
  if (read != nullptr && read->mock_simulation() != nullptr) {
    auto started = StartMock(request_id, RunOf(frame), *read->mock_simulation(), encoder.builder());
    if (const auto *refused = std::get_if<core::ErrorDTO>(&started)) {
      Refuse(reply, *refused);
      return;
    }
    mock_simulation = std::get<Offset<link::StartMockIoNodeSimulationReply>>(started);
    mock = true;
  }
  // The Scene has already been replaced, even if the TCP reset itself fails.
  const auto *reset = frame.body_as_run_reset_active_tcp();
  if (reset && reset->scene_reloaded().value_or(false)) host_.ClosePerceptionRun(true);
  auto outcome = host_.Run(type, body, request.row->lane, encoder.builder(), stop);
  if (const auto *refusal = std::get_if<ReplyRefusal>(&outcome)) {
    RefuseStarted(reply, mock_simulation, refusal->error);
    if (mock) EndMock(request_id);
    return;
  }
  const auto value = std::get<ReplyValue>(outcome).value;
  const auto arm = ArmsOf(frame.body_type()).result;
  if (arm != link::L1Result::io_query_target) {
    Result(reply, encoder, arm, value);
    return;
  }
  // The I/O element's read: today's observation of its signal (the
  // `io_signal` arm of the reply's TargetObservation).
  auto &fbb = encoder.builder();
  const auto *observation = Read<link::QueryTargetReply>(fbb, value)->target_observation_as_io_signal();
  if (observation == nullptr) {
    RefuseStarted(reply, mock_simulation, Invalid("query_target.target_observation", core::ProblemKind::missing));
    if (mock) EndMock(request_id);
    return;
  }
  const auto result = link::CreateIoQueryTargetResult(fbb, link::IoTargetObservation::io_signal,
                                                      OffsetOf(fbb, observation).Union(), mock_simulation);
  Result(reply, encoder, arm, result.Union());
  if (mock) EndMock(request_id);
}

// contract §3.1 `kernel.stop_operation`, `kernel.reset_operation`,
// `recovery.apply_offered_action`: the engine names its target and the
// runner's operation query (no pre-read, D17); the element resolves "the
// target's current" operation from the Kernel's stable state, never behind
// the composition lock (OD-470 (t)), and builds today's command as the
// runner's control port did (production_ports.py 4326-4426, 3273-3331).
void EngineElements::TargetControl(const RoutedRequest &request, Reply reply, const std::stop_token stop) {
  const auto &frame = request.frame();
  const auto row = frame.body_type();
  const link::OperationQuery *query = nullptr;
  const link::TargetStopMembers *stop_members = nullptr;
  const link::TargetResetMembers *reset_members = nullptr;
  const link::TargetRecoveryMembers *recovery_members = nullptr;
  if (row == L1Request::target_stop) {
    stop_members = static_cast<const link::TargetStopMembers *>(frame.body());
    query = stop_members->query();
  } else if (row == L1Request::target_reset) {
    reset_members = static_cast<const link::TargetResetMembers *>(frame.body());
    query = reset_members->query();
  } else {
    recovery_members = static_cast<const link::TargetRecoveryMembers *>(frame.body());
    query = recovery_members->query();
  }
  auto &encoder = AnswerEncoder();
  auto &fbb = encoder.builder();
  auto &command = CommandEncoder();
  auto &cbb = command.builder();
  encoder.Begin();
  command.Begin();
  const auto query_body = link::CreateQueryOperationCommand(
      cbb, link::CreateProgramOperationQuery(cbb, query->schema_version(),
                                             cbb.CreateString(query->program_binding_id()->string_view()),
                                             query->program_run_id(), link::Copy(command, *query->target())));
  auto selected =
      host_.Run(link::Command::query_operation, Body(command, query_body), Lane::kStableKernel, fbb, {});
  if (const auto *refusal = std::get_if<ReplyRefusal>(&selected)) {
    Refuse(reply, refusal->error);
    return;
  }
  const auto *operation = Read<link::QueryOperationReply>(fbb, std::get<ReplyValue>(selected).value)->operation();
  const auto operation_id = operation->operation_id();
  const auto revision = operation->operation_revision();
  if (revision < 1U) {
    Refuse(reply, Invalid("operation.operation_revision", core::ProblemKind::stale));
    return;
  }
  const auto context = [&](const link::RequestContext &from) {
    return link::CreateRequestContext(cbb, cbb.CreateString(from.request_key()->string_view()),
                                      cbb.CreateString(from.source_label()->string_view()));
  };
  if (stop_members != nullptr) {
    command.Begin();
    const auto request_context = context(*stop_members->request_context());
    const auto target = link::CreateStopOperationTarget(cbb, operation_id, revision);
    const auto operations = cbb.CreateVector(&target, 1U);
    const auto reason = cbb.CreateString(stop_members->reason()->string_view());
    const auto intent = link::CreateStopIntent(cbb, request_context, operations, 0, 0, reason);
    const auto body = link::CreateStopCommand(cbb, InternalAttribution(cbb), intent);
    StopRequest(request, std::move(reply), link::Command::stop, Body(command, body));
    return;
  }
  if (reset_members != nullptr) {
    command.Begin();
    const auto request_context = context(*reset_members->request_context());
    const auto reason = cbb.CreateString(reset_members->reason()->string_view());
    const auto scope = link::Copy(command, *reset_members->execution_scope());
    const auto control =
        link::CreateOperationControlRequest(cbb, request_context, operation_id, revision, reason, scope);
    const auto body = link::CreateResetCommand(cbb, InternalAttribution(cbb), control);
    ControlRequest(request, std::move(reply), link::Command::reset, Body(command, body));
    return;
  }
  // apply_operation_recovery: the exact current offer (`_recover`): the
  // action must be one the current assessment allows.
  command.Begin();
  const auto read_body = link::CreateGetOperationRecoveryCommand(cbb, operation_id);
  auto read = host_.Run(link::Command::get_operation_recovery, Body(command, read_body), Lane::kStableKernel, fbb, {});
  if (const auto *refusal = std::get_if<ReplyRefusal>(&read)) {
    Refuse(reply, refusal->error);
    return;
  }
  const auto *assessment =
      Read<link::GetOperationRecoveryReply>(fbb, std::get<ReplyValue>(read).value)->recovery_assessment();
  const auto action = recovery_members->action();
  const auto *allowed = assessment->allowed_actions();
  if (std::find(allowed->begin(), allowed->end(), action) == allowed->end()) {
    Refuse(reply, Error("recovery_rejected", core::ErrorReason::recovery_action_not_offered));
    return;
  }
  command.Begin();
  const auto request_key = cbb.CreateString(recovery_members->request_key()->string_view());
  const auto principal = cbb.CreateString(recovery_members->principal_id()->string_view());
  const auto reason = cbb.CreateString(recovery_members->reason()->string_view());
  // Q6: the assessment's typed `execution_id`, copied as it is.
  const auto recovery = link::CreateOperationRecoveryRequest(
      cbb, request_key, action, principal, assessment->assessment_revision(), assessment->control_command_epoch(),
      assessment->execution_id(), reason);
  const auto body = link::CreateApplyOperationRecoveryCommand(cbb, operation_id, revision, recovery);
  ServeToday(request, std::move(reply), link::Command::apply_operation_recovery, Body(command, body), stop);
}

void EngineElements::PrepareTarget(const RoutedRequest &request, Reply reply,
                                   const std::stop_token stop) {
  const auto &frame = request.frame();
  const auto run = RunOf(frame);
  if (!run) {
    Refuse(reply, Invalid("target_prepare.program_run_id", core::ProblemKind::missing));
    return;
  }
  const auto &members = *frame.body_as_target_prepare();
  const auto id = request.request.request_id();
  std::optional<std::uint64_t> predecessor;
  if (const auto after = members.after()) {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(*after);
    if (found != opened_.end() && found->second.kind == OpenedKind::kOperation &&
        found->second.program_run_id == run &&
        found->second.component_id == request.element.component_id &&
        found->second.command_target_id == request.element.command_target_id)
      predecessor = found->second.id;
  }
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  auto &builder = encoder.builder();
  ReadyPreparation preparation{*run, id, std::make_shared<const PreparationScope>(
      PreparationScope{request.element}), false};
  const auto plan = [&]() -> std::variant<core::PreparedJoinResult, core::ErrorDTO> {
    if (!MatchesRobotMotion(*members.motion(), *run, request.element))
      return Invalid("target_prepare.motion", core::ProblemKind::mismatch);
    if (members.after() && !predecessor)
      return Invalid("target_prepare.after", core::ProblemKind::unknown_reference);
    return host_.PrepareTarget(*run, id, members, predecessor, stop);
  };
  auto outcome = plan();
  if (std::holds_alternative<core::PreparedJoinResult>(outcome)) {
    bool kept = false;
    {
      std::lock_guard lock(mutex_);
      if (!stop.stop_requested() && route_slots_.contains(*run)) {
        preparation.joined = std::get<core::PreparedJoinResult>(outcome).status == core::PreparedJoin::kReady;
        preparations_.insert_or_assign(request.element, std::move(preparation));
        kept = true;
      }
    }
    if (!kept) {
      static_cast<void>(host_.DiscardTargetPreparation(
          *run, id, request.element.component_id, request.element.command_target_id));
      outcome = Invalid("target_prepare", core::ProblemKind::stale);
    }
  }
  if (const auto *failure = std::get_if<core::ErrorDTO>(&outcome)) {
    const auto error = typed_values::WriteLinkError(builder, *failure);
    const auto result = link::CreatePrepareResult(builder, id, link::PreparationStatus::failed, false, error);
    Result(reply, encoder, link::L1Result::target_prepare, result.Union());
    return;
  }
  const auto &[join, failure, refusal] = std::get<core::PreparedJoinResult>(outcome);
  flatbuffers::Optional<link::P2BlendReasonCode> miss;
  if (join == core::PreparedJoin::kCollision)
    miss = link::P2BlendReasonCode::joined_path_in_collision;
  else if (join == core::PreparedJoin::kUnavailable)
    miss = link::P2BlendReasonCode::joined_path_unavailable;
  else if (join == core::PreparedJoin::kMissedDeadline)
    miss = link::P2BlendReasonCode::not_prepared_in_time;
  // The join's typed refusal travels with its miss.
  const auto join_error = miss && refusal
      ? typed_values::WriteLinkError(builder, *refusal, Producer()) : flatbuffers::Offset<link::LinkError>{};
  const auto result = link::CreatePrepareResult(
      builder, id, link::PreparationStatus::ready, join == core::PreparedJoin::kReady, join_error, miss,
      failure);
  auto bytes = ResultFrame(encoder, id, link::L1Result::target_prepare, result.Union());
  const auto sent = !bytes.empty() && reply.Result(std::move(bytes));
  if (!sent) {
    if (reply.answerable()) RefuseTooLarge(reply);
    static_cast<void>(host_.DiscardTargetPreparation(
        *run, id, request.element.component_id, request.element.command_target_id));
  }
  {
    std::lock_guard lock(mutex_);
    const auto found = preparations_.find(request.element);
    if (found != preparations_.end() && found->second.request == id) {
      if (sent) found->second.watch_discard = true;
      else preparations_.erase(found);
    }
  }
  signal_.Notify();
}

void EngineElements::DiscardTargetPreparation(const RoutedRequest &request, Reply reply) {
  const auto run = RunOf(request.frame());
  if (!run) {
    Refuse(reply, Invalid("target_discard_preparation.program_run_id", core::ProblemKind::missing));
    return;
  }
  const auto id = request.frame().body_as_target_discard_preparation()->preparation_id();
  if (router_ != nullptr) router_->CancelPreparation(request.element, id, *run);
  if (auto refusal = host_.DiscardTargetPreparation(
          *run, id, request.element.component_id, request.element.command_target_id)) {
    Refuse(reply, *refusal);
    return;
  }
  {
    std::lock_guard lock(mutex_);
    const auto found = preparations_.find(request.element);
    if (found != preparations_.end() && found->second.run == *run && found->second.request == id)
      preparations_.erase(found);
  }
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  const auto result = link::CreateDiscardPreparationResult(encoder.builder());
  Result(reply, encoder, link::L1Result::target_discard_preparation, result.Union());
}

std::variant<Gap, core::ErrorDTO> EngineElements::ReserveGap(const RoutedRequest &arm, const std::uint64_t run,
                                                              const std::uint64_t blend_chain) {
  const auto *effects = arm.frame().body_as_target_arm()->effects();
  if (effects == nullptr || effects->size() == 0U) return Gap{};
  auto kept = std::make_shared<std::vector<GapEffect>>();
  std::vector<RoutedRequest> requests;
  kept->reserve(effects->size());
  requests.reserve(effects->size());
  for (const link::ArmEffect *effect : *effects) {
    auto bytes = EffectFrame(*effect, run);
    if (bytes.empty()) return Invalid("target_arm.effects", core::ProblemKind::too_large);
    auto parsed = engine_routing::ParseRoutedRequest(
        engine_link::ReceivedRequest(engine_link::Link::kL1, std::move(bytes)));
    if (auto *refused = std::get_if<engine_routing::Refusal>(&parsed)) return ErrorOf(*refused);
    kept->push_back(GapEffect{effect->request_id(),
                              NodeKey{effect->node()->node_instance_id()->str(), effect->node()->node_attempt_id()},
                              RowOf(effect->body_type())});
    requests.push_back(std::move(std::get<RoutedRequest>(parsed)));
  }
  auto reserved = router_->Reserve(
      std::move(requests),
      [this, run, blend_chain, effects = kept](const std::uint64_t request_id, const std::string &frame) {
        const auto effect = std::find_if(effects->begin(), effects->end(),
                                         [&](const auto &candidate) { return candidate.request_id == request_id; });
        auto error = GapFailureOf(effect->row, *link::GetL1Frame(frame.data())->message_as_result());
        if (error) FailLate(LateFailure{run, blend_chain, request_id, std::nullopt, effect->node, std::move(*error)});
      });
  if (auto *refused = std::get_if<engine_routing::Refusal>(&reserved)) return ErrorOf(*refused);
  return Gap{std::move(kept), std::get<std::shared_ptr<engine_routing::Reservation>>(std::move(reserved))};
}

void EngineElements::Arm(RoutedRequest request, Reply reply, const std::stop_token stop) {
  const auto &frame = request.frame();
  const auto run = RunOf(frame);
  const auto node = NodeOf(frame);
  const auto &members = *frame.body_as_target_arm();
  const auto &submit = *members.submit();
  if (!run || !node || !MatchesRobotMotion(*submit.operation(), *run, request.element)) {
    Refuse(reply, Invalid("target_arm.submit", core::ProblemKind::mismatch));
    return;
  }
  const auto id = request.request.request_id();
  const auto source = members.after_request_id();
  // OD-651: the confirm items bound now, read once when B is sent (the
  // token's motion effects); an item the host cannot read refuses the arm.
  std::shared_ptr<BlendConfirmEffects> confirm;
  if (members.confirm() != nullptr && members.confirm()->size() != 0U) {
    auto compiled = BlendConfirmItemsOf(members);
    if (const auto *refused = std::get_if<core::ErrorDTO>(&compiled)) {
      Refuse(reply, *refused);
      return;
    }
    auto &items = std::get<BlendConfirmItems>(compiled);
    auto bound = host_.BindConfirm(*run, items.conditions);
    if (const auto *refused = std::get_if<core::ErrorDTO>(&bound)) {
      Refuse(reply, *refused);
      return;
    }
    confirm = std::make_shared<BlendConfirmEffects>(std::get<ConfirmBinding>(std::move(bound)), std::move(items.items));
  }
  // Every trigger's write is reserved now, and the gap effects are requests of
  // their elements from now on, sent once the controller accepted B; one the
  // host cannot take refuses the arm.
  std::uint64_t blend_chain{};
  {
    std::lock_guard lock(mutex_);
    if (const auto found = opened_.find(source); found != opened_.end()) blend_chain = found->second.blend_chain;
  }
  auto made = MakeTriggers(request, members.triggers(), blend_chain);
  if (const auto *refused = std::get_if<core::ErrorDTO>(&made)) {
    Refuse(reply, *refused);
    return;
  }
  const auto &triggers = std::get<std::shared_ptr<MotionTriggers>>(made);
  auto reserved = ReserveGap(request, *run, blend_chain);
  if (const auto *refused = std::get_if<core::ErrorDTO>(&reserved)) {
    Refuse(reply, *refused);
    return;
  }
  auto &gap = std::get<Gap>(reserved);
  std::shared_ptr<MotionEffects> effects;
  if (confirm || triggers) effects = std::make_shared<MotionEffects>(confirm, triggers);
  auto dispatch = std::make_shared<core::ExecutionDispatchToken>(std::nullopt, std::move(effects));
  Opened armed;
  armed.confirm = confirm;
  armed.triggers = triggers;
  armed.gap = gap;
  armed.kind = OpenedKind::kBlend;
  armed.program_run_id = run;
  armed.row = L1Request::target_arm;
  armed.predecessor_request = source;
  armed.blend_chain = blend_chain;
  armed.node = node;
  armed.dispatch = dispatch;
  armed.submit_key = core::ParseRequestKey(submit.operation()->request_context()->request_key()->string_view());
  armed.component_id = request.element.component_id;
  armed.command_target_id = request.element.command_target_id;
  std::optional<std::uint64_t> predecessor;
  bool joined = false;
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(source);
    if (found != opened_.end() && found->second.kind == OpenedKind::kOperation &&
        found->second.node && !found->second.successor_request && found->second.program_run_id == run &&
        found->second.component_id == request.element.component_id &&
        found->second.command_target_id == request.element.command_target_id) {
      predecessor = found->second.id;
      // The exact-stop mark belongs to the motion whose outgoing blend
      // was lost. Its request subject still identifies the arm for B.
      armed.blend_source_node = found->second.node->node_instance_id;
      opened_.emplace(id, std::move(armed));
      found->second.successor_request = id;
      const auto prepared = preparations_.find(request.element);
      if (prepared != preparations_.end() && prepared->second.run == *run &&
          prepared->second.request == members.preparation_id())
        joined = prepared->second.joined;
    }
  }
  if (!predecessor) {
    if (gap.requests) gap.requests->Release();
    if (triggers) triggers->ReleaseUnsent();
    Refuse(reply, Invalid("target_arm.after_request_id", core::ProblemKind::unknown_reference));
    return;
  }

  const auto pool = router_ != nullptr ? router_->PlanningPool() : nullptr;
  const core::PlanningPoolElement target{core::ControllableComponentId(request.element.component_id),
                                        core::CommandTargetId(request.element.command_target_id)};
  using PendingArm = std::pair<RoutedRequest, Reply>;
  auto pending = std::make_shared<PendingArm>(std::move(request), std::move(reply));
  if (pool && pool->Post(target, [this, pending, predecessor = *predecessor, dispatch, joined, stop] {
        AdmitArm(pending->first, std::move(pending->second), predecessor, dispatch, joined, stop);
      }))
    return;
  Refuse(pending->second, core::MakeError(core::ErrorCode::kExecutionRejected,
                                          core::ErrorReason::planning_pool_closed));
  ReleaseArm(id, source);
}

void EngineElements::ReleaseArm(const std::uint64_t id, const std::uint64_t source) {
  decltype(opened_)::node_type released;
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(source);
    if (found != opened_.end() && found->second.successor_request == id)
      found->second.successor_request.reset();
    released = opened_.extract(id);
  }
  if (!released.empty()) {
    if (released.mapped().gap.requests) released.mapped().gap.requests->Release();
    if (released.mapped().triggers) released.mapped().triggers->ReleaseUnsent();
  }
  signal_.Notify();
}

namespace {

void AnswerArmNotStarted(Reply &reply) {
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  link::SubmitResultBuilder result(encoder.builder());
  result.add_outcome(link::MotionOutcome::not_started);
  Result(reply, encoder, link::L1Result::target_arm, result.Finish().Union());
}

}  // namespace

void EngineElements::AdmitArm(const RoutedRequest &request, Reply reply,
                               const std::uint64_t predecessor,
                               std::shared_ptr<core::ExecutionDispatchToken> dispatch,
                               const bool joined, const std::stop_token stop) {
  const auto &frame = request.frame();
  const auto run = *RunOf(frame);  // validated before the address was reserved
  const auto &members = *frame.body_as_target_arm();
  const auto id = request.request.request_id();
  const auto source = members.after_request_id();
  const auto discard_preparation = [&] {
    const auto preparation_id = members.preparation_id();
    static_cast<void>(host_.DiscardTargetPreparation(
        run, preparation_id, request.element.component_id, request.element.command_target_id));
    {
      std::lock_guard lock(mutex_);
      const auto prepared = preparations_.find(request.element);
      if (prepared != preparations_.end() && prepared->second.run == run &&
          prepared->second.request == preparation_id)
        preparations_.erase(prepared);
    }
  };
  const auto not_started = [&] {
    discard_preparation();
    EndMock(id);
    ReleaseArm(id, source);
    AnswerArmNotStarted(reply);
  };
  if (stop.stop_requested() ||
      dispatch->state() == core::ExecutionDispatchToken::State::kFenced) {
    not_started();
    return;
  }
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  auto &builder = encoder.builder();
  // O4 (OD-659): an interrupt move's Mock input script starts with its arm,
  // its first Start, as a submit's does; it ends with the request.
  Offset<link::StartMockIoNodeSimulationReply> mock_simulation;
  if (const auto *script = members.mock_simulation()) {
    auto started = StartMock(id, run, *script, builder);
    if (const auto *refused = std::get_if<core::ErrorDTO>(&started)) {
      discard_preparation();
      Refuse(reply, *refused);
      ReleaseArm(id, source);
      return;
    }
    mock_simulation = std::get<Offset<link::StartMockIoNodeSimulationReply>>(started);
  }
  auto outcome = host_.ArmTarget(run, id, predecessor, members, dispatch, builder, stop);
  if (const auto *failure = std::get_if<ReplyRefusal>(&outcome)) {
    const bool lost_source = core::HasReason(failure->error, core::ErrorReason::prepared_execution_stale) ||
        core::HasReason(failure->error, core::ErrorReason::participant_engine_busy) ||
        failure->error.code == "program_node_stop_fence_active" ||
        core::HasReason(failure->error, core::ErrorReason::motion_admission_closed);
    if (lost_source) {
      auto end = host_.MotionEnd(predecessor);
      if (end && end->state && end->state->stop_event_id) {
        discard_preparation();
        {
          std::lock_guard lock(mutex_);
          auto &armed = opened_.at(id);
          armed.predecessor_end = std::move(end);
          armed.reply.emplace(std::move(reply));
        }
        signal_.Notify();
        return;
      }
    }
    if (dispatch->fence_reason() == core::ExecutionDispatchToken::FenceReason::kDisarmed) {
      not_started();
      return;
    }
    discard_preparation();
    // Let Program see the refusal before A can publish its exact end.
    RefuseStarted(reply, mock_simulation, failure->error);
    EndMock(id);
    ReleaseArm(id, source);
    return;
  }
  const auto *accepted = Read<link::SubmitReply>(builder, std::get<ReplyValue>(outcome).value);
  const auto operation_id = accepted->accepted()->operation_id();
  const auto sent = Accept(reply, encoder, link::L1Accepted::target_arm,
                           WriteSubmitAccepted(builder, *accepted, mock_simulation).Union());
  // An admission acknowledgement says nothing about B's dispatch. The
  // successor's operation route is bound only after A's commit result.
  if (sent && joined && dispatch->state() != core::ExecutionDispatchToken::State::kFenced &&
      facts_.blend_status)
    facts_.blend_status(id, link::P2BlendStatus::ready, std::nullopt);
  if (!sent) static_cast<void>(dispatch->Fence(core::ExecutionDispatchToken::FenceReason::kDisarmed));
  bool stop_when_admitted = false;
  {
    std::lock_guard lock(mutex_);
    auto &entry = opened_.at(id);
    entry.id = operation_id;
    stop_when_admitted = entry.stop_when_admitted;
    if (sent) entry.reply.emplace(std::move(reply));
    const auto prepared = preparations_.find(request.element);
    if (prepared != preparations_.end() && prepared->second.run == run &&
        prepared->second.request == members.preparation_id()) {
      entry.blend_preparation = prepared->second.scope;
      prepared->second.watch_discard = false;
    }
  }
  if (stop_when_admitted) static_cast<void>(CancelAdmitted(id, nullptr));
  signal_.Notify();
}

void EngineElements::Disarm(const RoutedRequest &request, Reply reply) {
  const auto id = request.frame().body_as_target_disarm()->request_id();
  std::shared_ptr<core::ExecutionDispatchToken> dispatch;
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(id);
    if (found != opened_.end() && found->second.kind == OpenedKind::kBlend &&
        found->second.program_run_id == RunOf(request.frame()) &&
        found->second.component_id == request.element.component_id &&
        found->second.command_target_id == request.element.command_target_id)
      dispatch = found->second.dispatch;
  }
  if (dispatch) {
    static_cast<void>(dispatch->Fence(core::ExecutionDispatchToken::FenceReason::kDisarmed));
    signal_.Notify();
  }
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  const auto result = link::CreateDisarmResult(encoder.builder());
  Result(reply, encoder, link::L1Result::target_disarm, result.Union());
}

link::P2BlendReasonCode BlendSendRefusalReason(const std::optional<core::ErrorReason> refusal) noexcept {
  using Code = link::P2BlendReasonCode;
  using Reason = core::ErrorReason;
  if (!refusal) return Code::send_refused;
  switch (*refusal) {
    case Reason::motion_replacement_preparation_budget_expired:
    case Reason::motion_replacement_preparation_deadline_expired:
    case Reason::motion_replacement_planning_budget_expired:
      return Code::not_prepared_in_time;
    case Reason::motion_replacement_not_ready:
      return Code::joined_path_unavailable;
    case Reason::motion_replacement_monitor_context_changed:
    case Reason::motion_replacement_runtime_protection_stale:
    case Reason::motion_replacement_source_hazard_authority:
      return Code::collision_monitoring_changed_before_send;
    case Reason::motion_replacement_scale_unqualified:
      return Code::speed_changed_before_commit;
    case Reason::motion_replacement_join_origin_expired:
      return Code::send_window_missed;
    // Several causes behind one reason, none proving a class: the kernel's
    // scale authority (missing authority, a malformed or other target, an
    // exhausted sequence); the participant's controller-state-or-scale check;
    // its lead check (no lead, an invalid factor, a regressed cursor, or the
    // window really passed). The reason itself travels beside the class.
    case Reason::motion_replacement_scale_authority_stale:
    case Reason::motion_replacement_scale_or_source_unqualified:
    case Reason::motion_replacement_delivery_lead_expired:
      return Code::send_refused;
    case Reason::motion_replacement_source_sample_invalid:
    case Reason::motion_replacement_source_sample_mismatch:
    case Reason::stale_controller_state:
      return Code::controller_state_unconfirmed;
    case Reason::motion_replacement_source_changed:
    case Reason::motion_replacement_membership_changed:
    case Reason::motion_replacement_source_stale:
    case Reason::motion_replacement_stop_revoked:
    case Reason::prepared_execution_stale:
    case Reason::goal_reservation_fenced:
      return Code::motion_changed_before_send;
    case Reason::confirm_value_changed:
      return Code::value_changed_too_late;
    case Reason::motion_replacement_goal_moved:
      return Code::goal_moved_before_send;
    default:
      return Code::send_refused;
  }
}

bool EngineElements::FinishStaleArm(const std::uint64_t id) {
  std::optional<Reply> reply;
  std::optional<MotionEndRead> end;
  std::uint64_t source{};
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(id);
    if (found == opened_.end() || !found->second.predecessor_end) return false;
    end.swap(found->second.predecessor_end);
    reply.swap(found->second.reply);
    source = *found->second.predecessor_request;
  }
  if (auto previous = Take(source); previous && previous->reply) {
    EndMock(source);
    AnswerMotionEnd(*previous->reply, previous->row, *end, FinishOf(*previous));
  }
  EndMock(id);
  ReleaseArm(id, source);
  AnswerArmNotStarted(*reply);
  return true;
}

bool EngineElements::FinishBlend(const std::uint64_t id) {
  std::shared_ptr<core::ExecutionDispatchToken> dispatch;
  std::shared_ptr<const BlendConfirmEffects> confirm;
  Gap gap;
  std::shared_ptr<MotionTriggers> ending;
  std::shared_ptr<MotionTriggers> triggers;
  std::uint64_t operation{};
  std::uint64_t source{};
  std::uint64_t predecessor{};
  {
    std::lock_guard lock(mutex_);
    const auto armed = opened_.find(id);
    if (armed == opened_.end() || armed->second.kind != OpenedKind::kBlend || armed->second.id == 0U)
      return false;
    dispatch = armed->second.dispatch;
    confirm = armed->second.confirm;
    gap = armed->second.gap;
    triggers = armed->second.triggers;
    operation = armed->second.id;
    source = *armed->second.predecessor_request;
    const auto found = opened_.find(source);
    if (found != opened_.end()) {
      predecessor = found->second.id;
      ending = found->second.triggers;
    }
  }
  const auto state = host_.BlendState(operation, dispatch);
  if (state == core::BlendDisposition::kWaiting) return false;
  std::optional<Opened> finished;
  bool predecessor_result_queued = false;
  const bool committed = state == core::BlendDisposition::kCommitted;
  const bool stopped = state == core::BlendDisposition::kStopped;
  // Only restore the exact preparation still owned by this arm. A Discard,
  // run close or newer preparation must never be undone by a late response.
  const auto settle_preparation_locked = [&](Opened &armed) {
    auto scope = std::move(armed.blend_preparation);
    if (!scope) return;
    const auto kept = preparations_.find(scope->target);
    if (kept == preparations_.end() || kept->second.scope != scope) return;
    if (state == core::BlendDisposition::kRejected && armed.reply) {
      kept->second.joined = false;
      kept->second.watch_discard = true;
    } else {
      preparations_.erase(kept);
    }
  };
  if (committed) {
    // The one place that orders the outputs around a blend: what A had left
    // (all marked before the blend shows as committed), the gap effects, and
    // at the end of this function what the blend cut off B.
    if (ending) ending->SendDue();
    if (gap.requests) gap.requests->Commit();
  }
  if (committed || stopped) {
    auto end = host_.MotionEnd(predecessor);
    if (!end) return false;
    {
      std::lock_guard lock(mutex_);
      const auto armed = opened_.find(id);
      const auto found = opened_.find(source);
      if (armed == opened_.end() || armed->second.kind != OpenedKind::kBlend || found == opened_.end())
        return false;
      auto previous = opened_.extract(found);
      finished.emplace(std::move(previous.mapped()));
    }
    EndMock(source);
    end->blend_committed = committed;
    // OD-651: A's commit result carries what each confirm item read at B's
    // send (the engine records the gap's confirmed nodes with it).
    auto finish = FinishOf(*finished);
    if (committed) {
      finish.confirmed = confirm;
      finish.sent = gap.effects;
    }
    if (finished->reply)
      predecessor_result_queued = AnswerMotionEnd(*finished->reply, finished->row, *end, finish);
  }
  if (committed) {
    // A's result names the effects sent, so their answers follow it.
    if (gap.requests) gap.requests->Publish();
    // The existing publisher queues the ordinary result before binding B.
    // Neither F11 nor B's earlier accepted frame binds B's operation.
    bool has_reply = false;
    {
      std::lock_guard lock(mutex_);
      auto &armed = opened_.at(id);
      settle_preparation_locked(armed);
      armed.kind = OpenedKind::kOperation;
      armed.predecessor_request.reset();
      armed.blend_source_node.clear();
      armed.dispatch.reset();
      armed.confirm.reset();
      armed.gap = {};
      has_reply = armed.reply.has_value();
      if (armed.triggers) triggers_.insert_or_assign(id, armed.triggers);
    }
    if (has_reply && predecessor_result_queued) facts_.bind_operation(id, operation);
    if (triggers) triggers->SendDue();
  } else {
    {
      std::lock_guard lock(mutex_);
      const auto armed = opened_.find(id);
      if (armed == opened_.end() || armed->second.kind != OpenedKind::kBlend) return false;
      const auto found = opened_.find(source);
      if (found != opened_.end() && found->second.successor_request == id)
        found->second.successor_request.reset();
      settle_preparation_locked(armed->second);
      finished.emplace(std::move(opened_.extract(armed).mapped()));
    }
    if (gap.requests) gap.requests->Release();
    EndMock(id);
    if (finished->triggers) finished->triggers->ReleaseUnsent();
    if (finished->reply) {
      if (!stopped && state != core::BlendDisposition::kDisarmed) {
        // OD-652: a miss names the check that refused B at its send, never a
        // generic cause (`not_prepared_in_time` only when B's preparation for
        // the send ran out of time).
        // The refusal itself travels beside its class (F13 `error_reason`).
        const auto refusal = dispatch ? dispatch->refusal() : std::nullopt;
        auto code = BlendSendRefusalReason(refusal);
        // The node the reason names: A's, whose outgoing blend was lost; for
        // a confirm miss (OD-651) the node of the item that missed at B's
        // send. A completes exactly; B is `not_started`; no gap effect was
        // sent.
        std::string node = finished->blend_source_node;
        if (state == core::BlendDisposition::kRejected)
          code = link::P2BlendReasonCode::controller_rejected;
        else if (state == core::BlendDisposition::kValueChanged) {
          code = link::P2BlendReasonCode::value_changed_too_late;
          if (const auto *missed = confirm ? confirm->MissedNode() : nullptr) node = missed->node_instance_id;
        }
        if (facts_.blend_status) {
          facts_.blend_status(id, link::P2BlendStatus::will_stop_exactly, engine_facts::BlendReason{code, node});
        }
        if (facts_.blend_not_possible)
          facts_.blend_not_possible(id, code, node, refusal);
      }
      AnswerArmNotStarted(*finished->reply);
    }
  }
  signal_.Notify();
  return true;
}

// Robot and servo gripper: admitted at once on the pool, planned after
// `accepted` (OD-418 (1)); one `result` when the operation is terminal.
void EngineElements::Submit(const RoutedRequest &request, Reply reply, const std::stop_token stop) {
  const auto &frame = request.frame();
  const auto row = frame.body_type();
  // C7: the row carries today's submit beside the Mock lane's script.
  const auto *members = static_cast<const link::SubmitMembers *>(frame.body());
  const auto *submit = members->submit();
  const auto request_id = request.request.request_id();
  auto &encoder = AnswerEncoder();
  auto &fbb = encoder.builder();
  encoder.Begin();
  // OD-498 (a) G3-2: an interrupt motion's Mock input script (its first
  // attempt) starts before the submit, as a watch's; it ends with the
  // request (Finish -> EndMock).
  Offset<link::StartMockIoNodeSimulationReply> mock_simulation;
  bool mock = false;
  if (const auto *script = members->mock_simulation()) {
    auto started = StartMock(request_id, RunOf(frame), *script, fbb);
    if (const auto *refused = std::get_if<core::ErrorDTO>(&started)) {
      Refuse(reply, *refused);
      return;
    }
    mock_simulation = std::get<Offset<link::StartMockIoNodeSimulationReply>>(started);
    mock = true;
  }
  const auto run = RunOf(frame);
  const auto preparation_id = members->preparation_id();
  const auto zone = members->blend_zone_m();
  const bool blending = zone && *zone > 0.0;
  const auto *participants = submit->operation()->participants();
  const bool robot_motion = participants != nullptr && participants->size() == 1U &&
      participants->Get(0)->payload_type() == link::OperationPayload::motion;
  const bool triggered = members->triggers() != nullptr && members->triggers()->size() != 0U;
  if ((preparation_id || blending || triggered) && (!run || !MatchesRobotMotion(*submit->operation(), *run, request.element))) {
    RefuseStarted(reply, mock_simulation, Invalid(blending         ? "submit.blend_zone_m"
                                                   : preparation_id ? "submit.preparation_id"
                                                                    : "submit.triggers",
                                                   core::ProblemKind::not_allowed));
    if (mock) EndMock(request_id);
    return;
  }
  auto made = MakeTriggers(request, members->triggers(), request_id);
  if (const auto *refused = std::get_if<core::ErrorDTO>(&made)) {
    RefuseStarted(reply, mock_simulation, *refused);
    if (mock) EndMock(request_id);
    return;
  }
  const auto &triggers = std::get<std::shared_ptr<MotionTriggers>>(made);
  if (robot_motion && run) {
    std::lock_guard lock(mutex_);
    const auto current = preparations_.find(request.element);
    if (current != preparations_.end() && current->second.run == *run)
      preparations_.erase(current);
  }
  auto outcome = preparation_id || triggers
      ? host_.SubmitTarget(*run, *submit, preparation_id,
                           triggers ? std::make_shared<MotionEffects>(nullptr, triggers) : nullptr,
                           request.row->lane, fbb, stop)
      : host_.Run(link::Command::submit, submit, request.row->lane, fbb, stop);
  if (const auto *refusal = std::get_if<ReplyRefusal>(&outcome)) {
    RefuseStarted(reply, mock_simulation, refusal->error);
    // A request answered at once ends its script now.
    if (mock) EndMock(request_id);
    return;
  }
  // A submit's acceptance (contract §3.1): today's `accepted` members and
  // `active_tcp`, without `operations_change`.
  const auto *value = Read<link::SubmitReply>(fbb, std::get<ReplyValue>(outcome).value);
  const auto operation_id = value->accepted()->operation_id();
  const auto accepted_value = WriteSubmitAccepted(fbb, *value, mock_simulation);
  Opened opened;
  opened.kind = OpenedKind::kOperation;
  opened.blend_chain = request_id;
  opened.program_run_id = RunOf(frame);
  opened.node = NodeOf(frame);
  opened.row = row;
  opened.id = operation_id;
  opened.submit_key = core::ParseRequestKey(submit->operation()->request_context()->request_key()->string_view());
  if (!Accept(reply, encoder, ArmsOf(row).accepted, accepted_value.Union())) {
    if (mock) EndMock(request_id);
    return;
  }
  facts_.bind_operation(request_id, operation_id);
  // The element, for the steps after the end (D27, O16).
  opened.component_id = request.element.component_id;
  opened.command_target_id = request.element.command_target_id;
  // O16: a servo gripper's grasp confirmation is part of its one request.
  // The payload type decides (a single capability-command participant);
  // GraspCheckOf then judges the target's descriptor.
  if (participants != nullptr && participants->size() == 1U &&
      participants->Get(0)->payload_type() == link::OperationPayload::capability_command)
    opened.grasp_check = host_.GraspCheckOf(*submit);
  opened.reply.emplace(std::move(reply));
  opened.triggers = triggers;
  Keep(request_id, std::move(opened));
  // A cancel that met the admission (router `StopInFlight`) stops it now.
  if (stop.stop_requested()) static_cast<void>(CancelAdmitted(request_id, nullptr));
  signal_.Notify();  // an operation that already ended is answered at once
}

// Stop rows: applied on arrival (never refused, never queued); the result
// when the Stop is complete (contract §3.1 `kernel.stop_operation`,
// `kernel.cell_stop`, `motion.stop_groups`).
void EngineElements::StopRequest(const RoutedRequest &request, Reply reply, const link::Command type,
                                 const void *body) {
  auto &encoder = AnswerEncoder();
  auto &fbb = encoder.builder();
  encoder.Begin();
  auto outcome = host_.Run(type, body, request.row->lane, fbb, {});
  if (const auto *refusal = std::get_if<ReplyRefusal>(&outcome)) {
    Refuse(reply, refusal->error);
    return;
  }
  const auto value = std::get<ReplyValue>(outcome).value;
  const auto event_id = StopEventOf(fbb, type, value);
  const auto row = request.frame().body_type();
  if (!Accept(reply, encoder, ArmsOf(row).accepted, value)) return;
  Opened opened;
  opened.kind = OpenedKind::kStop;
  opened.program_run_id = RunOf(request.frame());
  opened.row = row;
  opened.id = event_id;
  opened.reply.emplace(std::move(reply));
  Keep(request.request.request_id(), std::move(opened));
  signal_.Notify();
}

bool EngineElements::ReserveUrgentStop(const std::uint64_t l1_request_id, const std::uint64_t program_run_id,
                                       const link::L1Request row) {
  if (router_ == nullptr) return false;
  std::lock_guard lock(mutex_);
  const auto run = route_slots_.find(program_run_id);
  if (run == route_slots_.end() || opened_.contains(l1_request_id) ||
      urgent_stops_.contains(l1_request_id))
    return false;
  auto &free = run->second.free_stops;
  // The engine reserves one of the run's routes before sending the Stop.
  if (free.empty()) return false;
  auto node = free.extract(free.begin());
  node.key() = l1_request_id;
  node.mapped() = UrgentStopRoute{program_run_id, 0U, row,
                                 row == link::L1Request::run_stop_program_selection
                                     ? run->second.selection
                                     : nullptr};
  urgent_stops_.insert(std::move(node));
  return true;
}

void EngineElements::BindUrgentStop(const std::uint64_t l1_request_id, const std::uint64_t event_id,
                                    const core::ProgramSelectionSnapshot *selection) {
  if (selection != nullptr) {
    // OD-594: queue the selection snapshot on L1 before the Stop's result
    // can be observed. The ordered writer expands and encodes its indices.
    UrgentStopRoutes::node_type node;
    {
      std::lock_guard lock(mutex_);
      node = urgent_stops_.extract(l1_request_id);
    }
    if (node.empty()) return;
    auto &route = node.mapped();
    auto reply = router_->UrgentStopReply(l1_request_id, route.program_run_id);
    try {
      static_cast<void>(reply.Accepted(MakeSelectionAnswer(l1_request_id, *selection, *route.selection)));
    } catch (...) {
      // The route was already taken out; give its storage back on the same
      // exceptional return that discarded the route.
      std::lock_guard lock(mutex_);
      RecycleUrgentStopLocked(std::move(node));
      throw;
    }
    {
      std::lock_guard lock(mutex_);
      route.event_id = event_id;
      opened_.erase(l1_request_id);
      RecycleUrgentStopLocked(urgent_stops_.extract(l1_request_id));
      urgent_stops_.insert(std::move(node));
    }
  } else {
    std::lock_guard lock(mutex_);
    const auto found = urgent_stops_.find(l1_request_id);
    if (found == urgent_stops_.end()) return;
    found->second.event_id = event_id;
  }
  signal_.Notify();  // a Stop already complete is answered at once
}

void EngineElements::ReleaseUrgentStop(const std::uint64_t l1_request_id) noexcept {
  std::lock_guard lock(mutex_);
  opened_.erase(l1_request_id);
  RecycleUrgentStopLocked(urgent_stops_.extract(l1_request_id));
}

// Targeted Reset: `accepted` at the Kernel's acceptance, the result when the
// control has ended (production_ports.py 4446-4473): the end is decided
// where the operation's state is, never inferred by the engine.
void EngineElements::ControlRequest(const RoutedRequest &request, Reply reply, const link::Command type,
                                    const void *body) {
  auto &encoder = AnswerEncoder();
  auto &fbb = encoder.builder();
  encoder.Begin();
  auto outcome = host_.Run(type, body, request.row->lane, fbb, {});
  if (const auto *refusal = std::get_if<ReplyRefusal>(&outcome)) {
    Refuse(reply, refusal->error);
    return;
  }
  const auto value = std::get<ReplyValue>(outcome).value;
  const auto *accepted = Read<link::ResetReply>(fbb, value)->accepted();
  const auto control_key = core::ParseRequestKey(accepted->request_key()->string_view());
  if (!control_key) {
    Refuse(reply, Invalid("reset_acceptance.request_key", core::ProblemKind::invalid_value));
    return;
  }
  const auto operation_id = accepted->operation_id();
  const auto revision = accepted->operation_revision_after_acceptance();
  const auto row = request.frame().body_type();
  if (!Accept(reply, encoder, ArmsOf(row).accepted, value)) return;
  Opened opened;
  opened.kind = OpenedKind::kControl;
  opened.program_run_id = RunOf(request.frame());
  opened.row = row;
  opened.id = operation_id;
  opened.submit_key = control_key;
  opened.control_revision = revision;
  opened.reply.emplace(std::move(reply));
  Keep(request.request.request_id(), std::move(opened));
  signal_.Notify();  // a control that already ended is answered at once
}

// Planner (§5.7): `accepted` {job}, F9, the result pushed (no read).
void EngineElements::PlanJob(const RoutedRequest &request, Reply reply, const std::stop_token stop) {
  const auto request_id = request.request.request_id();
  const auto program_run_id = RunOf(request.frame());
  const auto row = request.frame().body_type();
  const auto arms = ArmsOf(row);
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  bool accepted = false;
  auto answer = host_.PlanJob(
      arms.command, request.frame().body(), encoder.builder(),
      [&](const Offset<link::PlanningJob> job, const std::string_view job_id) {
        accepted = true;
        const auto value = link::CreatePlanningJobAccepted(encoder.builder(), job);
        const bool sent = Accept(reply, encoder, arms.accepted, value.Union());
        encoder.Begin();  // the result is written after
        if (!sent) return;
        if (!job_id.empty()) facts_.bind_planning_job(request_id, std::string(job_id));
        Opened opened;
        opened.kind = OpenedKind::kJob;
        opened.program_run_id = program_run_id;
        opened.row = row;
        opened.job_id = std::string(job_id);
        Keep(request_id, std::move(opened));  // for cancel and close_run
      },
      stop);
  if (accepted) static_cast<void>(Take(request_id));
  if (!reply.answerable()) return;
  if (const auto *error = std::get_if<core::ErrorDTO>(&answer)) {
    Refuse(reply, *error);
    return;
  }
  const auto value = link::CreatePlanningJobResult(encoder.builder(), std::get<Offset<link::PlanningJob>>(answer));
  Result(reply, encoder, arms.result, value.Union());
}

// cancel {target_request_id} (contract §3.2, E4): the target's own result
// is `not_started` if it was never sent, `interrupted` once its cancel is
// confirmed, or its real result if it completed first.
void EngineElements::Cancel(const RoutedRequest &request, Reply reply) {
  const auto *members = static_cast<const link::CancelMembers *>(request.frame().body());
  const auto target = members->target_request_id();
  const auto *attribution = members->attribution();
  const auto arm = ArmsOf(request.frame().body_type()).result;
  auto &encoder = AnswerEncoder();
  const auto answer = [&](const link::CancelOutcome outcome) {
    encoder.Begin();
    Result(reply, encoder, arm, link::CreateCancelResult(encoder.builder(), outcome).Union());
  };
  if (request.frame().body_type() == L1Request::data_exchange_cancel) {
    // At-once handoff: no router queue. A late cancel cannot affect a
    // different run, component or operation. Wake the worker after unlock.
    std::optional<std::stop_source> cancel;
    const auto run = RunOf(request.frame());
    {
      std::lock_guard lock(mutex_);
      const auto found = opened_.find(target);
      if (found != opened_.end() && found->second.kind == OpenedKind::kExchange &&
          found->second.program_run_id == run && found->second.component_id == request.element.component_id)
        cancel = found->second.cancel;
    }
    if (cancel) cancel->request_stop();
    answer(cancel ? link::CancelOutcome::cancelling : link::CancelOutcome::already_ended);
    return;
  }
  // Not yet sent: withdrawn from its line or the pool, as if it never ran.
  if (router_ != nullptr) {
    if (auto withdrawn = router_->Withdraw(target)) {
      encoder.Begin();
      Result(withdrawn->second, encoder, link::L1Result::withdrawn,
             link::CreateWithdrawnResult(encoder.builder(), link::WithdrawnOutcome::not_started).Union());
      answer(link::CancelOutcome::cancelling);
      return;
    }
  }
  bool matched_arm = false;
  std::optional<std::uint64_t> cancel_request;
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(target);
    if (found != opened_.end() && found->second.kind == OpenedKind::kBlend &&
        found->second.program_run_id == RunOf(request.frame()) &&
        found->second.component_id == request.element.component_id &&
        found->second.command_target_id == request.element.command_target_id) {
      auto &entry = found->second;
      matched_arm = true;
      if (entry.dispatch->Fence(core::ExecutionDispatchToken::FenceReason::kDisarmed) ==
          core::ExecutionDispatchToken::State::kAdmitted) {
        // A sent goal may still be awaiting the controller. Linearize the
        // cancel against that answer before using an operation identity.
        using Decision = core::ExecutionDispatchToken::BlendDecision;
        const auto decision = entry.dispatch->FenceBlendAcceptance();
        if (decision == Decision::kStopped) {
          cancel_request = entry.predecessor_request;
        } else if (decision == Decision::kAccepted) {
          if (entry.id != 0U) cancel_request = target;
          else entry.stop_when_admitted = true;
        }
      }
    }
  }
  if (matched_arm) {
    std::optional<core::ErrorDTO> refusal;
    if (cancel_request) static_cast<void>(CancelAdmitted(*cancel_request, attribution, &refusal));
    if (refusal) {
      Refuse(reply, *refusal);
      return;
    }
    signal_.Notify();
    answer(link::CancelOutcome::cancelling);
    return;
  }
  std::optional<Opened> kept;
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(target);
    if (found != opened_.end()) {
      if (found->second.kind == OpenedKind::kLine) {
        // Its worker ends it on the confirmed cancel.
        found->second.cancel.request_stop();
        kept.emplace();
        kept->kind = OpenedKind::kLine;
      } else if (found->second.kind == OpenedKind::kIoWatch || found->second.kind == OpenedKind::kRuleWatch) {
        kept = std::move(found->second);
        opened_.erase(found);
      } else {
        // A motion, a Stop or a planning job: it stays kept; its result
        // comes from its own end.
        Opened copy;
        copy.kind = found->second.kind;
        copy.id = found->second.id;
        copy.submit_key = found->second.submit_key;
        copy.job_id = found->second.job_id;
        kept = std::move(copy);
      }
    } else if (urgent_stops_.contains(target)) {
      kept.emplace();
      kept->kind = OpenedKind::kStop;
    }
  }
  if (!kept) {
    // A running pool request (a reset-position move) is asked to stop.
    if (router_ != nullptr && router_->StopInFlight(target)) {
      // A Start admitted meanwhile is stopped here, else by its Submit.
      static_cast<void>(CancelAdmitted(target, attribution));
      answer(link::CancelOutcome::cancelling);
      return;
    }
    // Its Submit kept it between the lookup above and here.
    if (CancelAdmitted(target, attribution)) {
      answer(link::CancelOutcome::cancelling);
      return;
    }
    answer(link::CancelOutcome::already_ended);
    return;
  }
  switch (kept->kind) {
    case OpenedKind::kBlend: answer(link::CancelOutcome::already_ended); return;
    case OpenedKind::kLine: answer(link::CancelOutcome::cancelling); return;
    case OpenedKind::kExchange: answer(link::CancelOutcome::already_ended); return;
    case OpenedKind::kIoWatch:
    case OpenedKind::kRuleWatch:
      EndWatch(std::move(*kept), link::WatchReleasedBy::cancel);
      answer(link::CancelOutcome::cancelling);
      return;
    case OpenedKind::kStop:
    case OpenedKind::kControl:
      // A Stop or an accepted control is never withdrawn (E4: it completes
      // by itself).
      answer(link::CancelOutcome::cancelling);
      return;
    case OpenedKind::kJob: {
      auto &command = CommandEncoder();
      command.Begin();
      const auto body = link::CreateCancelPlanningJobCommand(command.builder(),
                                                             command.builder().CreateString(kept->job_id));
      encoder.Begin();
      auto outcome = host_.Run(link::Command::cancel_planning_job, Body(command, body), Lane::kStableKernel,
                               encoder.builder(), {});
      if (const auto *refusal = std::get_if<ReplyRefusal>(&outcome)) {
        Refuse(reply, refusal->error);
        return;
      }
      answer(link::CancelOutcome::cancelling);
      return;
    }
    case OpenedKind::kOperation: {
      // Cancel of a motion is the Stop of its operation (production_ports.py
      // 3538-3555); the operation's end is the motion's result.
      if (!kept->submit_key) {
        Refuse(reply, Invalid("accepted_motion.submit_request_key", core::ProblemKind::missing));
        return;
      }
      if (auto error = host_.CancelMotion(kept->id, *kept->submit_key, attribution)) {
        Refuse(reply, *error);
        return;
      }
      signal_.Notify();
      answer(link::CancelOutcome::cancelling);
      return;
    }
  }
}

// ---------------------------------------------------------------------------
// Run scope (§5.8)

void EngineElements::OpenRun(const RoutedRequest &request, Reply reply) {
  const auto program_run_id = RunOf(request.frame());
  if (!program_run_id) {
    Refuse(reply, Invalid("open_run.program_run_id", core::ProblemKind::missing));
    return;
  }
  const auto run = *program_run_id;
  const auto *members = request.frame().body_as_run_open_run();
  engine_routing::RunCapacities capacities;
  auto opened = host_.OpenRun(run, *members, capacities);
  if (const auto *error = std::get_if<core::ErrorDTO>(&opened)) {
    Refuse(reply, *error);
    return;
  }
  const auto &read = std::get<OpenRunRead>(opened);
  if (router_ != nullptr) router_->OpenRun(run, std::move(capacities));
  facts_.open_run(run, read.nodes);
  // R4: the link's frame slots for the run's routes, before its answer.
  const auto capacity = engine_link::RunUrgentStopsForRoutes(members->route_capacity());
  const std::size_t slots = engine_facts::RunFrameSlots(members->route_capacity());
  RunRouteSlots routes;
  routes.frames = slots;
  if (router_ != nullptr) {
    // The run's existing route budget bounds all its outstanding Stops.
    // Each map node is allocated now, outside the Stop path and owner lock.
    routes.stop_capacity = capacity;
    routes.selection = std::make_shared<const SelectionAnswerResources>(
        read.nodes, capacity, read.selection_mask_bytes);
    for (std::size_t index = 0; index < capacity; ++index)
      routes.free_stops.emplace_hint(routes.free_stops.end(), 0U, UrgentStopRoute{});
  }
  {
    std::lock_guard lock(mutex_);
    std::swap(route_slots_[run], routes);
  }
  facts_.add_frame_slots(slots);
  auto &encoder = AnswerEncoder();
  auto &fbb = encoder.builder();
  encoder.Begin();
  // OD-429: the run's starting scope when the read is of this run.
  const auto scope = read.scope.program_run_id == run ? engine_facts::WriteRunScopeValue(fbb, read.scope)
                                                      : Offset<link::RunScopeValue>{};
  const auto value = link::CreateOpenRunResult(fbb, read.claim_generation, run, scope);
  Result(reply, encoder, link::L1Result::run_open_run, value.Union());
  // OD-429: F3 for the run only after its answer (which carries its scope).
  host_.RunAnswered(run);
}

void EngineElements::CloseRun(const RoutedRequest &request, Reply reply, const std::stop_token stop) {
  const auto program_run_id = RunOf(request.frame());
  if (!program_run_id) {
    Refuse(reply, Invalid("close_run.program_run_id", core::ProblemKind::missing));
    return;
  }
  if (auto busy = host_.CloseRunGate()) {
    Refuse(reply, *busy);
    return;
  }
  const auto run = *program_run_id;
  bool fenced = false;
  {
    std::lock_guard lock(mutex_);
    for (const auto &[id, entry] : opened_) {
      if (entry.kind != OpenedKind::kBlend || entry.program_run_id != run) continue;
      fenced |= entry.dispatch->Fence(core::ExecutionDispatchToken::FenceReason::kDisarmed) ==
                core::ExecutionDispatchToken::State::kFenced;
    }
  }
  if (fenced) signal_.Notify();
  if (auto refused = host_.RetireRunOperations(run, stop)) {
    Refuse(reply, *refused);
    return;
  }
  std::vector<Opened> scoped;
  decltype(triggers_) triggers;  // released outside the lock
  decltype(route_slots_)::node_type slots;
  std::vector<std::stop_source> exchanges;
  std::vector<std::pair<engine_routing::ElementKey, std::uint64_t>> preparations;
  {
    std::lock_guard lock(mutex_);
    for (auto it = opened_.begin(); it != opened_.end();) {
      if (it->second.exchange && it->second.program_run_id == run) {
        it->second.run_closed = true;
        exchanges.push_back(it->second.cancel);
      }
      const bool watch = it->second.kind == OpenedKind::kIoWatch || it->second.kind == OpenedKind::kRuleWatch;
      if (watch && it->second.program_run_id == run) {
        scoped.push_back(std::move(it->second));
        it = opened_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = preparations_.begin(); it != preparations_.end();) {
      if (it->second.run == run) {
        preparations.emplace_back(it->first, it->second.request);
        it = preparations_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = triggers_.begin(); it != triggers_.end();) {
      const auto row = it++;
      if (row->second->owner().program_run_id == run) triggers.insert(triggers_.extract(row));
    }
    slots = route_slots_.extract(run);
  }
  // Its Kernel operations have retired. Release its watches (their results
  // first, R7), rule watches and facts before sending the close result.
  for (const auto &[target, id] : preparations)
    static_cast<void>(host_.DiscardTargetPreparation(
        run, id, target.component_id, target.command_target_id));
  for (auto &cancel : exchanges) cancel.request_stop();
  for (auto &opened : scoped) EndWatch(std::move(opened), link::WatchReleasedBy::close_run);
  host_.ReleaseRunRuleWatches(run);
  EndRunMocks(run);
  facts_.close_run(run);
  host_.ClosePerceptionRun(false);
  if (router_ != nullptr) router_->CloseRun(run);
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  Result(reply, encoder, link::L1Result::run_close_run, link::CreateCloseRunResult(encoder.builder()).Union());
  // R4: the run's frame slots, after its result is handed over (removed
  // from the link once that result is on it).
  if (!slots.empty()) facts_.remove_frame_slots(slots.mapped().frames);
}

void EngineElements::ReleaseManualOperations(const RoutedRequest &request, Reply reply, const std::stop_token stop) {
  const auto &context = *request.frame().body_as_run_release_manual_operations()->request_context();
  const auto key = core::ParseRequestKey(context.request_key()->string_view());
  if (!key) {
    Refuse(reply, Invalid("release_manual_operations.request_key", core::ProblemKind::invalid_identifier));
    return;
  }
  if (auto refused = host_.ReleaseManualOperations({*key, context.source_label()->str()}, stop)) {
    Refuse(reply, *refused);
    return;
  }
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  Result(reply, encoder, link::L1Result::run_release_manual_operations,
         link::CreateReleaseManualOperationsResult(encoder.builder()).Union());
}

// ---------------------------------------------------------------------------
// Watches (D8): level or edge, kept at the source until released.

void EngineElements::RegisterIoWatch(const RoutedRequest &request, Reply reply) {
  const auto &frame = request.frame();
  const auto *members = frame.body_as_io_register_io_watch();
  const auto request_id = request.request.request_id();
  const auto program_run_id = RunOf(frame);
  const auto node = NodeOf(frame);
  auto &encoder = AnswerEncoder();
  auto &fbb = encoder.builder();
  encoder.Begin();
  Offset<link::StartMockIoNodeSimulationReply> mock_simulation;
  bool mock = false;
  if (const auto *script = members->mock_simulation()) {
    // The script starts before the watch is armed: an input it already set
    // to the expected value is met when armed (`matched_when_armed`, OD-673),
    // exactly as a real input that already holds (lanes alike).
    auto started = StartMock(request_id, program_run_id, *script, fbb);
    if (const auto *refused = std::get_if<core::ErrorDTO>(&started)) {
      Refuse(reply, *refused);
      return;
    }
    mock_simulation = std::get<Offset<link::StartMockIoNodeSimulationReply>>(started);
    mock = true;
  } else if (program_run_id && node) {
    // The same attempt's watch again after a Halt: its kept script.
    std::lock_guard lock(mutex_);
    auto kept = mock_kept_.extract({*program_run_id, node->node_instance_id, node->node_attempt_id});
    if (!kept.empty()) {
      mock_ends_[request_id] = std::move(kept.mapped());
      mock = true;
    }
  }
  auto &command = CommandEncoder();
  command.Begin();
  const auto attribution = link::Copy(command, *members->attribution());
  const auto watch = link::Copy(command, *members->request());
  const auto body = link::CreateRegisterIoWatchCommand(command.builder(), attribution, watch);
  auto outcome =
      host_.Run(link::Command::register_io_watch, Body(command, body), Lane::kStableKernel, fbb, {});
  if (const auto *refusal = std::get_if<ReplyRefusal>(&outcome)) {
    RefuseStarted(reply, mock_simulation, refusal->error);
    // A request answered at once ends its script now.
    if (mock) EndMock(request_id);
    return;
  }
  const auto *registered = Read<link::RegisterIoWatchReply>(fbb, std::get<ReplyValue>(outcome).value);
  const auto *registration = registered->registration();
  const bool matched_when_armed = registered->matched_when_armed();
  auto kept = std::make_shared<Registration>();
  kept->catalog_generation = registration->catalog_generation()->str();
  kept->registration_id = registration->registration_id()->str();
  {
    link::Encoder copy(link::catalog::kL1FrameRequestBytes, link::catalog::kL1FrameRequestOffsets, false);
    copy.Begin();
    copy.builder().Finish(link::Copy(copy, *registration));
    kept->bytes = copy.builder().Release();
  }
  Opened opened;
  opened.kind = OpenedKind::kIoWatch;
  opened.program_run_id = program_run_id;
  opened.row = frame.body_type();
  opened.registration = kept;
  // The watch's attempt: a release that keeps its script (OD-423) is the
  // owner's request, which names no node.
  opened.node = node;
  auto reader = host_.IoWatchReader(*registration);
  const auto value =
      link::CreateRegisterIoWatchAccepted(fbb, OffsetOf(fbb, registration), mock_simulation, matched_when_armed);
  if (!Accept(reply, encoder, link::L1Accepted::io_register_io_watch, value.Union())) {
    if (mock) EndMock(request_id);
    return;
  }
  facts_.bind_watch(request_id, std::move(reader));
  opened.reply.emplace(std::move(reply));
  Keep(request_id, std::move(opened));
}

void EngineElements::ReleaseIoWatch(const RoutedRequest &request, Reply reply) {
  const auto *members = request.frame().body_as_io_release_io_watch();
  // A release before the same attempt registers its watch again (a Halt's
  // resume) keeps the attempt's running input script.
  const bool keep = members->keep_mock_simulation().value_or(false);
  const auto *registration = members->registration();
  std::optional<Opened> watch;
  if (registration != nullptr) {
    if (const auto id = FindIoWatch(*registration)) watch = Take(*id);
  } else if (const auto target = members->target_request_id()) {
    // Released before its acceptance was seen (the engine names the
    // registration's request): the same watch.
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(*target);
    if (found != opened_.end() && found->second.kind == OpenedKind::kIoWatch) {
      watch = std::move(found->second);
      opened_.erase(found);
    }
  }
  if (watch && keep && watch->reply && watch->program_run_id && watch->node) {
    std::lock_guard lock(mutex_);
    auto node = mock_ends_.extract(watch->reply->request_id());
    if (!node.empty())
      mock_kept_[{*watch->program_run_id, watch->node->node_instance_id, watch->node->node_attempt_id}] =
          std::move(node.mapped());
  }
  auto &encoder = AnswerEncoder();
  const auto released = [&] {
    encoder.Begin();
    Result(reply, encoder, link::L1Result::io_release_io_watch,
           link::CreateReleaseIoWatchResult(encoder.builder()).Union());
  };
  // The watch's own result first (a met watch's match), then the release's.
  if (watch) {
    EndWatch(std::move(*watch), link::WatchReleasedBy::release_io_watch);
    released();
    return;
  }
  // Nothing is kept for that request any more: nothing to release.
  if (registration == nullptr) {
    released();
    return;
  }
  auto &command = CommandEncoder();
  command.Begin();
  const auto attribution = link::Copy(command, *members->attribution());
  const auto named = link::Copy(command, *registration);
  const auto body = link::CreateReleaseIoWatchCommand(command.builder(), attribution, named);
  encoder.Begin();
  auto outcome =
      host_.Run(link::Command::release_io_watch, Body(command, body), Lane::kStableKernel, encoder.builder(), {});
  if (const auto *refusal = std::get_if<ReplyRefusal>(&outcome)) {
    Refuse(reply, refusal->error);
    return;
  }
  released();
}

std::variant<Offset<link::StartMockIoNodeSimulationReply>, core::ErrorDTO> EngineElements::StartMock(
    const std::uint64_t request_id, const std::optional<std::uint64_t> program_run_id,
    const link::MockIoNodeStart &script, Builder &builder) {
  auto &command = CommandEncoder();
  auto &cbb = command.builder();
  command.Begin();
  std::vector<Offset<link::MockSimulationSignal>> signals;
  signals.reserve(script.signals()->size());
  for (const auto *row : *script.signals()) {
    const auto signal = link::Copy(command, *row->signal());
    const auto change = row->change() != nullptr
                            ? link::CreateMockSimulationChange(cbb, row->change()->after_ms(), row->change()->value())
                            : Offset<link::MockSimulationChange>{};
    signals.push_back(link::CreateMockSimulationSignal(cbb, signal, row->start_value(), change));
  }
  const auto start = link::CreateMockIoNodeStartRequest(
      cbb, script.schema_version(), cbb.CreateString(script.program_binding_id()->string_view()),
      script.claim_generation(), script.program_run_id(), cbb.CreateString(script.node_instance_id()->string_view()),
      script.node_attempt_id(), cbb.CreateString(script.node_start_index()->string_view()), cbb.CreateVector(signals));
  const auto body = link::CreateStartMockIoNodeSimulationCommand(cbb, InternalAttribution(cbb), start);
  auto outcome = host_.Run(link::Command::start_mock_io_node_simulation, Body(command, body), Lane::kStableKernel,
                           builder, {});
  if (auto *refusal = std::get_if<ReplyRefusal>(&outcome)) {
    // production_ports.py `MockSimulationRefusedError`: the node fails
    // `mock_simulation_refused`, its details the start's, the start's code
    // named in the message.
    // The start's own refusal is the cause.
    auto error = Error("mock_simulation_refused");
    core::SetCause(error, std::move(refusal->error));
    return error;
  }
  // The END is the START's occurrence with its own schema.
  MockEnd end;
  end.program_run_id = program_run_id;
  end.schema_version = link::MockIoNodeEndSchema::v2;
  end.program_binding_id = script.program_binding_id()->str();
  end.claim_generation = script.claim_generation();
  end.script_run_id = script.program_run_id();
  end.node_instance_id = script.node_instance_id()->str();
  end.node_attempt_id = script.node_attempt_id();
  end.node_start_index = script.node_start_index()->str();
  {
    std::lock_guard lock(mutex_);
    mock_ends_[request_id] = std::move(end);
  }
  // The START's answer to the engine (spec 260: History records each
  // acknowledged START with its applied and inactive rows).
  return Offset<link::StartMockIoNodeSimulationReply>(std::get<ReplyValue>(outcome).value.o);
}

void EngineElements::SendEndMock(const MockEnd &end) {
  auto &command = CommandEncoder();
  auto &cbb = command.builder();
  command.Begin();
  const auto request = link::CreateMockIoNodeEndRequest(
      cbb, end.schema_version, cbb.CreateString(end.program_binding_id), end.claim_generation, end.script_run_id,
      cbb.CreateString(end.node_instance_id), end.node_attempt_id, cbb.CreateString(end.node_start_index));
  const auto body = link::CreateEndMockIoNodeSimulationCommand(cbb, InternalAttribution(cbb), request);
  // Once per attempt; its typed refusal changes nothing of the node's
  // result (the Kernel ends the script with the run).
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  static_cast<void>(host_.Run(link::Command::end_mock_io_node_simulation, Body(command, body), Lane::kStableKernel,
                              encoder.builder(), {}));
}

void EngineElements::EndMock(const std::uint64_t request_id) {
  std::optional<MockEnd> end;
  {
    std::lock_guard lock(mutex_);
    auto node = mock_ends_.extract(request_id);
    if (!node.empty()) end = std::move(node.mapped());
  }
  if (end) SendEndMock(*end);
}

void EngineElements::EndRunMocks(const std::uint64_t program_run_id) {
  std::vector<MockEnd> ends;
  {
    std::lock_guard lock(mutex_);
    for (auto it = mock_ends_.begin(); it != mock_ends_.end();) {
      if (it->second.program_run_id == program_run_id) {
        ends.push_back(std::move(it->second));
        it = mock_ends_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = mock_kept_.begin(); it != mock_kept_.end();) {
      if (std::get<0>(it->first) == program_run_id) {
        ends.push_back(std::move(it->second));
        it = mock_kept_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (const auto &end : ends) SendEndMock(end);
}

void EngineElements::EndWatch(Opened opened, const link::WatchReleasedBy released_by) {
  if (opened.reply) EndMock(opened.reply->request_id());
  std::optional<engine_facts::WatchMet> met;
  auto &encoder = AnswerEncoder();
  if (opened.kind == OpenedKind::kIoWatch) {
    const auto &registration = opened.registration->table();
    if (auto reader = host_.IoWatchReader(registration)) met = reader();
    // Released at the source (today's `release_io_watch`).
    auto &command = CommandEncoder();
    command.Begin();
    const auto named = link::Copy(command, registration);
    const auto body =
        link::CreateReleaseIoWatchCommand(command.builder(), InternalAttribution(command.builder()), named);
    encoder.Begin();
    static_cast<void>(host_.Run(link::Command::release_io_watch, Body(command, body), Lane::kStableKernel,
                                encoder.builder(), {}));
  } else {
    if (auto reader = host_.RuleWatchReader(opened.id)) met = reader();
    host_.ReleaseRuleWatch(opened.id);
  }
  if (!opened.reply) return;
  const auto outcome = met ? link::WatchOutcome::matched : link::WatchOutcome::interrupted;
  auto &fbb = encoder.builder();
  encoder.Begin();
  if (opened.kind == OpenedKind::kIoWatch) {
    const auto *io = met ? std::get_if<core::IoWatchResultDTO>(&*met) : nullptr;
    const auto sample = io != nullptr && io->matched_sample ? typed_values::WriteIoMatchedSample(fbb, *io->matched_sample)
                                                            : Offset<link::IoMatchedSample>{};
    const auto observation = io != nullptr && io->observation
                                 ? typed_values::WriteIoSignalObservation(fbb, *io->observation)
                                 : Offset<link::IoSignalObservation>{};
    const auto value = link::CreateRegisterIoWatchResult(fbb, released_by, outcome, sample, observation);
    Result(*opened.reply, encoder, link::L1Result::io_register_io_watch, value.Union());
    return;
  }
  Offset<link::RuleWatchMatchState> matched;
  if (const auto *rule = met ? std::get_if<core::IoRuleStateFactDTO>(&*met) : nullptr) {
    const auto *match = flatbuffers::GetTemporaryPointer(fbb, engine_facts::WriteRuleWatchMatch(fbb, *rule));
    matched = OffsetOf(fbb, match->matched());
  }
  const auto value = link::CreateWatchValueResult(fbb, released_by, outcome, matched);
  Result(*opened.reply, encoder, link::L1Result::rules_watch_value, value.Union());
}

// `watch_value` {key, condition, trigger} on `interrupt_state.<rule>`
// (contract §5.4). The key is a string, so Wait for value accepts `==` and
// `!=` to a text value only and no tolerance (`compare_values` in
// manyforge_behavior/nodes/logic.py); anything else fails there too.
void EngineElements::WatchValue(const RoutedRequest &request, Reply reply) {
  const auto *members = request.frame().body_as_rules_watch_value();
  const auto key = members->key()->string_view();
  constexpr std::string_view prefix = "interrupt_state.";
  if (!key.starts_with(prefix) || key.size() == prefix.size()) {
    Refuse(reply, Invalid("watch_value.key", core::ProblemKind::unsupported));
    return;
  }
  const auto *condition = members->condition();
  const auto op = condition->operator_();
  const auto *expected = condition->value_as_text_value();
  if ((op != link::ComparisonOperator::eq && op != link::ComparisonOperator::ne) || expected == nullptr ||
      condition->tolerance().has_value()) {
    Refuse(reply, Error(kConditionUnsupportedCode));
    return;
  }
  const auto program_run_id = RunOf(request.frame());
  if (!program_run_id) {
    Refuse(reply, Invalid("watch_value.program_run_id", core::ProblemKind::missing));
    return;
  }
  // A value that is no rule state is today's comparison all the same: `==`
  // never matches and `!=` matches every known state (the user owns the
  // Program's logic; validation may warn, the run does not refuse).
  const auto text = expected->value()->string_view();
  const auto state = text == "inactive" ? core::IoGlobalRuleState::kInactive
                     : text == "clear"  ? core::IoGlobalRuleState::kClear
                     : text == "tripped" ? core::IoGlobalRuleState::kTripped
                                         : core::IoGlobalRuleState::kUnknown;
  const auto run = *program_run_id;
  auto registered = host_.RegisterRuleWatch(run, key.substr(prefix.size()), state, op == link::ComparisonOperator::ne,
                                            members->trigger() == link::WatchTrigger::edge);
  if (const auto *error = std::get_if<core::ErrorDTO>(&registered)) {
    Refuse(reply, *error);
    return;
  }
  const auto watch_id = std::get<std::uint64_t>(registered);
  const auto request_id = request.request.request_id();
  auto reader = host_.RuleWatchReader(watch_id);
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  const auto value = link::CreateWatchValueAccepted(encoder.builder(), watch_id);
  if (!Accept(reply, encoder, link::L1Accepted::rules_watch_value, value.Union())) {
    host_.ReleaseRuleWatch(watch_id);
    return;
  }
  facts_.bind_watch(request_id, std::move(reader));
  Opened opened;
  opened.kind = OpenedKind::kRuleWatch;
  opened.program_run_id = run;
  opened.row = request.frame().body_type();
  opened.id = watch_id;
  opened.reply.emplace(std::move(reply));
  Keep(request_id, std::move(opened));
}

// Program values (§5.5): sequence order per run on the values line; a
// baseline refused `bb_source_not_ready` waits visibly for the source's
// ready fact (OD-411 R15, O20).
void EngineElements::PublishValues(const RoutedRequest &request, Reply reply) {
  const auto *frame_values = request.frame().body_as_values_publish_program_bbkeys();
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  auto outcome =
      host_.Run(link::Command::publish_program_bbkeys, frame_values, request.row->lane, encoder.builder(), {});
  if (const auto *refusal = std::get_if<ReplyRefusal>(&outcome)) {
    if (refusal->error.code == "bb_source_not_ready") {
      // A run's source, or the run-less one between runs (0): the runner's
      // pending sources of both kinds were retried at each liveness
      // observation (manyforge_program_runner/runtime.py
      // `_retry_pending_bbkey_sources`, liveness.py `publication_check`).
      const auto run = RunOf(request.frame()).value_or(0U);
      facts_.note_value_source_pending(run, host_.ValueSourceProbe(run, *frame_values));
    }
    Refuse(reply, refusal->error);
    return;
  }
  Result(reply, encoder, link::L1Result::values_publish_program_bbkeys, std::get<ReplyValue>(outcome).value);
}

// ---------------------------------------------------------------------------
// OD-567: no queue or worker wait on L1. The component owns the busy
// decision, ROS goal and History record, including after a run closes.
void EngineElements::Exchange(const RoutedRequest &request, Reply reply) {
  const auto &frame = request.frame();
  const auto run = RunOf(frame);
  const auto node = NodeOf(frame);
  if (!run || !node) {
    Refuse(reply, Invalid(!run ? "exchange.program_run_id" : "exchange.node", core::ProblemKind::missing));
    return;
  }
  core::ProgramNodeExecutionScopeDTO scope{core::ProgramNodeInstanceId(node->node_instance_id),
                                           core::NodeAttemptNumber(node->node_attempt_id)};
  if (!core::valid_program_node_execution_scope(scope)) {
    Refuse(reply, Invalid("exchange.node", core::ProblemKind::invalid_value));
    return;
  }
  auto device = host_.ExchangeDevice(*run, request.element.component_id);
  if (!device) {
    Refuse(reply, Invalid("exchange.component_id", core::ProblemKind::stale));
    return;
  }
  Opened opened;
  opened.kind = OpenedKind::kExchange;
  opened.component_id = request.element.component_id;
  opened.row = frame.body_type();
  opened.program_run_id = run;
  opened.node = node;
  opened.cancel = std::stop_source{};
  auto end = std::make_shared<ExchangeEnd>();
  opened.exchange = end;
  auto cancel = opened.cancel;
  opened.reply.emplace(std::move(reply));
  Keep(request.request.request_id(), std::move(opened));
  if (host_.NodeHeld(*run, *node)) cancel.request_stop();
  device->Start(*run, std::move(scope), *frame.body_as_data_exchange_exchange(), cancel.get_token(),
                [end](std::vector<std::uint8_t> result, std::optional<core::ErrorDTO> error) {
                  end->result = std::move(result);
                  end->error = std::move(error);
                  end->ready.store(true, std::memory_order_release);
                  core::execution_event_change_signal().Notify();
                });
}

void EngineElements::FinishExchange(Opened opened) {
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  auto &fbb = encoder.builder();
  auto &end = *opened.exchange;
  flatbuffers::Verifier verifier(end.result.data(), end.result.size());
  if (!verifier.VerifyBuffer<link::DataExchangeResult>(nullptr)) {
    Refuse(*opened.reply, Error(core::error_codes::kInternalError, core::ErrorReason::command_guard_failed));
    return;
  }
  const auto *received = flatbuffers::GetRoot<link::DataExchangeResult>(end.result.data());
  // Never publish late output data. History already has the real result.
  std::vector<Offset<link::DataExchangeValue>> outputs;
  if (!opened.run_closed) {
    outputs.reserve(received->outputs()->size());
    for (const auto *value : *received->outputs()) {
      outputs.push_back(link::Copy(encoder, *value));
      if (encoder.failed()) {
        RefuseTooLarge(*opened.reply);
        return;
      }
    }
  }
  Offset<link::LinkError> error;
  if (end.error) {
    try {
      error = typed_values::WriteLinkError(fbb, *end.error, Producer());
    } catch (const std::exception &exception) {
      Refuse(*opened.reply, InternalError(exception));
      return;
    }
  }
  const auto result = link::CreateDataExchangeResult(fbb, received->outcome(), fbb.CreateVector(outputs),
                                                      error, received->stop_requested());
  Result(*opened.reply, encoder, link::L1Result::data_exchange_exchange, result.Union());
}

// The pneumatic gripper (D22, O3, O17): one request on the gripper's line.

void EngineElements::GripperCommand(const RoutedRequest &request, Reply reply, const std::stop_token line_stop) {
  const auto &frame = request.frame();
  const auto *members = frame.body_as_target_gripper_command();
  const auto request_id = request.request.request_id();
  const auto program_run_id = RunOf(frame);
  const auto node_key = NodeOf(frame);
  const double dwell_s = members->remaining_dwell_s();
  if (!program_run_id || !node_key || !(dwell_s >= 0.0)) {
    Refuse(reply, Invalid(!program_run_id ? "gripper_command.program_run_id"
                          : !node_key   ? "gripper_command.node"
                                        : "gripper_command.remaining_dwell_s",
                          !program_run_id || !node_key ? core::ProblemKind::missing
                                                       : core::ProblemKind::out_of_range));
    return;
  }
  const auto run = *program_run_id;
  const auto node = *node_key;
  auto resolved = host_.ResolvePneumatic(run, *members);
  if (const auto *error = std::get_if<core::ErrorDTO>(&resolved)) {
    Refuse(reply, *error);
    return;
  }
  const auto plan = std::move(std::get<PneumaticPlan>(resolved));
  // Admitted as io.set_output is (contract §5.2 row 6): a latched cell or a
  // rule hold refuses the command typed before it is accepted. A latch that
  // arrives later fails it at its next valve write (its result's error).
  if (auto refused = host_.AdmitValves(plan)) {
    Refuse(reply, *refused);
    return;
  }
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  if (!Accept(reply, encoder, link::L1Accepted::target_gripper_command,
              link::CreateGripperCommandAccepted(encoder.builder(), plan.valves.size()).Union()))
    return;
  // Kept for cancel, by the engine or by a Stop holding its node (`Pump`):
  // its worker (this line) answers.
  std::stop_source cancel_source;
  {
    Opened opened;
    opened.kind = OpenedKind::kLine;
    opened.program_run_id = run;
    opened.row = frame.body_type();
    opened.cancel = cancel_source;
    opened.node = node;
    Keep(request_id, std::move(opened));
  }
  // A Stop that held the node before it was kept (`Pump` saw no command).
  if (host_.NodeHeld(run, node)) cancel_source.request_stop();
  // The router's teardown ends the request's waits too.
  const std::stop_callback on_teardown(line_stop, [cancel_source]() mutable { cancel_source.request_stop(); });
  const auto cancel = cancel_source.get_token();
  std::size_t written = 0U;
  std::optional<bool> inputs_confirmed;
  std::optional<bool> grasp_confirmed;
  const auto end = [&](const link::GripperCommandOutcome outcome, const core::ErrorDTO *error = nullptr) {
    static_cast<void>(Take(request_id));
    encoder.Begin();
    auto &fbb = encoder.builder();
    const auto body =
        error != nullptr ? typed_values::WriteLinkError(fbb, *error) : Offset<link::LinkError>{};
    link::GripperCommandResultBuilder result(fbb);
    result.add_position(members->position());
    result.add_valves_written(written);
    if (inputs_confirmed) result.add_inputs_confirmed(*inputs_confirmed);
    if (grasp_confirmed) result.add_grasp_confirmed(*grasp_confirmed);
    if (!body.IsNull()) result.add_error(body);
    result.add_outcome(outcome);
    Result(reply, encoder, link::L1Result::target_gripper_command, result.Finish().Union());
  };

  // 1. Valves in order, each on its device line (O10 counts this node as its
  //    writer). No Stop between two valves: once the first is written the
  //    rest are, and the cancel is honoured after the last. A cancel before
  //    the first write prevents it (OD-434): nothing is written, and
  //    `valves_written` 0 tells the engine no dwell ran.
  if (cancel.stop_requested()) {
    end(link::GripperCommandOutcome::interrupted);
    return;
  }
  for (const auto &valve : plan.valves) {
    struct Done {
      std::mutex mutex;
      std::condition_variable_any ready;
      std::optional<ValveWriteResult> answer;
    };
    auto done = std::make_shared<Done>();
    std::optional<core::ErrorDTO> refused;
    if (router_ == nullptr) {
      refused = core::MakeError("execution_owner_not_ready", core::ErrorReason::valve_device_line_missing,
                                link::ErrorDetailsKernelRefusalT{});
    } else if (auto stalled = router_->EnqueueDeviceWrite(valve.device, run, node.node_instance_id,
                                                          [this, done, run, node, valve] {
                                                            auto answer = host_.WriteValve(run, node, valve, {});
                                                            std::lock_guard lock(done->mutex);
                                                            done->answer = std::move(answer);
                                                            done->ready.notify_all();
                                                          })) {
      refused = ErrorOf(*stalled);
    }
    if (refused) {
      end(link::GripperCommandOutcome::failed, &*refused);
      return;
    }
    std::optional<ValveWriteResult> answer;
    {
      // The device's worker answers; no lock of ours is held here. Only the
      // router's teardown ends the wait early (an engine cancel never comes
      // between two valves).
      std::unique_lock lock(done->mutex);
      if (!done->ready.wait(lock, line_stop, [&] { return done->answer.has_value(); })) {
        end(link::GripperCommandOutcome::unknown);
        return;
      }
      answer = std::move(done->answer);
    }
    if (answer->outcome != link::ActionOutcome::succeeded) {
      end(answer->outcome == link::ActionOutcome::unknown ? link::GripperCommandOutcome::unknown
                                                          : link::GripperCommandOutcome::failed,
          answer->error ? &*answer->error : nullptr);
      return;
    }
    ++written;
  }

  // 2. The dwell and the required inputs (v2_owner.py
  //    `_update_pneumatic_inputs`): without inputs the dwell runs, then the
  //    logical position; with inputs each is watched in order, then all are
  //    checked again in order (an input that changed meanwhile is watched
  //    again, no valve is written again), and a positive dwell bounds that
  //    confirmation (`io_wait_timeout`); a zero dwell sets no deadline. The
  //    remaining dwell comes from the engine (O17: held time never counts).
  const auto dwell =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(dwell_s));
  if (plan.inputs.empty()) {
    if (dwell.count() > 0 && !host_.Dwell(dwell, cancel)) {
      end(link::GripperCommandOutcome::interrupted);
      return;
    }
  } else {
    // The input wait ends on the cancel or at the dwell's deadline, which
    // the wait itself keeps (no timer of its own).
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (dwell.count() > 0) deadline = std::chrono::steady_clock::now() + dwell;
    bool confirming = false;
    std::size_t index = 0U;
    while (index < plan.inputs.size()) {
      const auto &input = plan.inputs[index];
      bool met = false;
      if (confirming) {
        const auto read = host_.ReadInput(run, node, input);
        const auto *level = std::get_if<bool>(&read);
        met = level != nullptr && *level == input.expected;
        if (!met) {
          confirming = false;  // watched again from this input
          continue;
        }
      } else {
        const auto answer = host_.AwaitInput(run, node, input, deadline, cancel);
        if (const auto *error = std::get_if<core::ErrorDTO>(&answer)) {
          inputs_confirmed = false;
          end(link::GripperCommandOutcome::failed, error);
          return;
        }
        met = std::get<bool>(answer);
      }
      if (!met) {
        inputs_confirmed = false;
        if (!cancel.stop_requested() && deadline && std::chrono::steady_clock::now() >= *deadline) {
          const auto timeout = Error("io_wait_timeout", core::ErrorReason::not_matched_in_time);
          end(link::GripperCommandOutcome::failed, &timeout);
        } else {
          end(link::GripperCommandOutcome::interrupted);
        }
        return;
      }
      if (++index == plan.inputs.size() && !confirming) {
        confirming = true;
        index = 0U;
      }
    }
    inputs_confirmed = true;
  }
  if (cancel.stop_requested()) {
    end(link::GripperCommandOutcome::interrupted);
    return;
  }

  // 3. The logical position (the gripper participant's record), last.
  // It completes by itself (E4): only the router's teardown ends its wait.
  const auto recorded = host_.RecordLogicalPosition(*members->logical_operation(), line_stop);
  if (const auto *error = std::get_if<core::ErrorDTO>(&recorded)) {
    end(link::GripperCommandOutcome::failed, error);
    return;
  }
  // 4. OD-450: the Kernel settles the logical operation itself (a completed
  //    one, or a failure it marked final for its pneumatic transaction); the
  //    node's result is the command's.
  if (const auto &logical = std::get<LogicalPositionEnd>(recorded); logical.outcome != link::MotionOutcome::succeeded) {
    // The logical operation's own typed cause (production_ports.py
    // `_terminal_error`), when it names one.
    const auto *cause = logical.terminal_error && !logical.terminal_error->code.empty() ? &*logical.terminal_error
                                                                                       : nullptr;
    end(logical.outcome == link::MotionOutcome::interrupted ? link::GripperCommandOutcome::interrupted
                                                            : link::GripperCommandOutcome::failed,
        cause);
    return;
  }

  // 5. A Close's grasp evidence (a `required` policy).
  if (plan.grasp_evidence) {
    const auto evidence = host_.ReadInput(run, node, *plan.grasp_evidence);
    const auto *level = std::get_if<bool>(&evidence);
    grasp_confirmed = level != nullptr && *level == plan.grasp_evidence->expected;
    if (!*grasp_confirmed) {
      const auto missing =
          Error("grasp_not_confirmed", core::ErrorReason::grasp_input_not_reported);
      end(link::GripperCommandOutcome::failed, &missing);
      return;
    }
  }
  end(link::GripperCommandOutcome::succeeded);
}

// ---------------------------------------------------------------------------
// The simulator (§5.9, O13): one line, send order; a request the interface
// cannot withdraw completes and its real result is recorded (E4).

void EngineElements::Simulate(const RoutedRequest &request, Reply reply, const std::stop_token line_stop) {
  const auto request_id = request.request.request_id();
  const auto row = request.frame().body_type();
  std::stop_source cancel_source;
  const std::stop_callback on_teardown(line_stop, [cancel_source]() mutable { cancel_source.request_stop(); });
  {
    Opened opened;
    opened.kind = OpenedKind::kLine;
    opened.program_run_id = RunOf(request.frame());
    opened.row = row;
    opened.cancel = cancel_source;
    Keep(request_id, std::move(opened));
  }
  const auto answer = host_.Simulate(row, request.frame().body(), cancel_source.get_token());
  static_cast<void>(Take(request_id));
  if (const auto *error = std::get_if<core::ErrorDTO>(&answer)) {
    Refuse(reply, *error);
    return;
  }
  const auto &end = std::get<SimulationEnd>(answer);
  auto &encoder = AnswerEncoder();
  encoder.Begin();
  auto &fbb = encoder.builder();
  const auto terminal_error =
      end.terminal_error ? typed_values::WriteLinkError(fbb, *end.terminal_error) : Offset<link::LinkError>{};
  const auto value = link::CreateSimulationResult(fbb, end.outcome, terminal_error);
  Result(reply, encoder, ArmsOf(row).result, value.Union());
}

// Observation runs on the pool. Selection and marking share its order key,
// so a later claim cannot overtake the component's scene replacement.
void EngineElements::Perceive(const RoutedRequest &request, Reply reply, const std::stop_token stop) {
  const auto row = request.frame().body_type();
  auto access = host_.Perception(request.element.component_id, !stop.stop_possible());
  if (const auto *error = std::get_if<core::ErrorDTO>(&access)) return Refuse(reply, *error);
  auto *element = std::get<std::shared_ptr<PerceptionElement>>(access).get();
  const auto arms = ArmsOf(row);
  auto &encoder = AnswerEncoder();
  if (row == L1Request::perception_mark_part) {
    const auto *body = request.frame().body_as_perception_mark_part();
    auto answer = ServeMarkPart(element, body->part_key()->string_view());
    if (const auto *error = std::get_if<core::ErrorDTO>(&answer)) return Refuse(reply, *error);
    encoder.Begin();
    return Result(reply, encoder, arms.result, link::CreateMarkPartResult(encoder.builder()).Union());
  }
  if (row == L1Request::perception_select_part) {
    auto answer = ServeSelectPart(element);
    if (const auto *error = std::get_if<core::ErrorDTO>(&answer)) return Refuse(reply, *error);
    const auto &part = std::get<ObservedPart>(answer);
    encoder.Begin();
    auto &builder = encoder.builder();
    const auto position = builder.CreateVector(part.position_m.data(), part.position_m.size());
    const auto xyzw = builder.CreateVector(part.orientation_xyzw.data(), part.orientation_xyzw.size());
    const auto orientation = link::CreatePoseOrientation(builder, xyzw);
    const auto frame = link::CreateCellFrameReference(builder);
    const auto pose = link::CreateStoredPose(builder, link::PoseFrameRef::cell_frame, frame.Union(),
                                              position, orientation);
    const auto key = builder.CreateString(part.object_id);
    const auto name = builder.CreateString(part.class_name);
    return Result(reply, encoder, arms.result,
                  link::CreateSelectPartResult(builder, key, pose, name, part.score).Union());
  }
  const auto budget = request.frame().body_as_perception_observe()->best_effort_budget_s();
  auto answer = ServeObserve(element, host_.PerceptionSceneOwner(), budget, [&] {
    encoder.Begin();
    static_cast<void>(Accept(reply, encoder, arms.accepted, link::CreateObserveAccepted(encoder.builder()).Union()));
  }, stop);
  if (const auto *error = std::get_if<core::ErrorDTO>(&answer)) return Refuse(reply, *error);
  const auto &end = std::get<ObservationEnd>(answer);
  encoder.Begin();
  Result(reply, encoder, arms.result, link::CreateObserveResult(encoder.builder(), end.outcome,
                                                               end.parts_observed, end.scene_revision_id).Union());
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
