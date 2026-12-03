#pragma once

// The engine link `manyforge.engine_link.v1` (engine-receiver contract §1):
// the envelope of the kept, ordered connections from the Program engine to
// each process that owns elements. L1 goes to the execution host
// (`execution-engine.sock`), L2 to the Manager (`manager-engine.sock`), L3 to
// the model receiver (`model-receiver.sock`, slice S2.6).
// One link per engine process; every frame names its run (O2).
//
// Framing: RFC 8785 canonical JSON over same-user Unix SEQPACKET, with the
// NUL-prefixed continuation packets of packet_framing.hpp.
//
//   engine -> receiver  {"api_version","type":"request","request_id":<n>,
//                        "program_run_id":<n>|null,
//                        "node":{"node_attempt_id":<n>,"node_instance_id":<s>}|null,
//                        "element":{"kind":<s>,...},"command":<s>,"members":{...}}
//   receiver -> engine  {"api_version","seq":<n>,"type":"accepted","request_id":<n>,"value":{...}}
//                       {"api_version","seq":<n>,"type":"result","request_id":<n>,"ok":true,"value":{...}}
//                       {"api_version","seq":<n>,"type":"result","request_id":<n>,"ok":false,
//                        "error":{"code","details":{...},"message","producer"}}
//                       {"api_version","seq":<n>,"type":"fact","fact":<s>,"subject":{...},"value":{...}}
//   first frame each way {"api_version","type":"hello","application_start_id":<A>,
//                         "role":"program_runner"|"execution_host"|"manager"|"model_receiver"}
//   either way, last    {"api_version","type":"error","error":{"code","details","message","producer"}}
//
// `request_id`: engine-assigned, from 1, strictly increasing per connection,
// never reused. `seq`: receiver-assigned, from 1, +1 per frame after the
// hello. A gap, a duplicate, an unknown `request_id` or an envelope violation
// is a defect: the side that sees it sends an error frame and closes. A
// closed link is a component fault on the engine side (OD-405); nothing is
// ever re-sent and there is no reconnect, heartbeat or dead-link timer
// (OD-214, OD-240).
//
// `command` and `members` are the execution command (v5, S1.7), Manager
// command (S1.8) or model receiver command (S2.6) members, without
// `api_version` and `command`. An answer's `value` is today's reply without
// `api_version`, `ok` and `command`.
//
// This header holds the frame types, their codec and the sequence rules:
// memory only, no lock, no I/O. The connections are in
// engine_link_connection.hpp.

#include <manyforge_content_identity/canonical_value.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::engine_link {

using content_identity::CanonicalValue;

inline constexpr std::string_view kEngineLinkApiVersion =
    "manyforge.engine_link.v1";
inline constexpr std::string_view kExecutionEngineSocketName =
    "execution-engine.sock";
inline constexpr std::string_view kManagerEngineSocketName =
    "manager-engine.sock";

/// Engine frames (the one-shot execution command bound,
/// gateway_core.hpp kMaximumExecutionPacketBytes).
inline constexpr std::size_t kMaximumEngineFrameBytes = 1024U * 1024U;
/// Execution host frames (gateway_core.hpp kMaximumExecutionResponseBytes).
inline constexpr std::size_t kMaximumHostFrameBytes = 4U * 1024U * 1024U;
/// Manager frames (gateway_core.hpp kMaximumManagerMessageBytes, S1.10): the
/// run-start reads carry the applied Program, so a Manager answer is bounded
/// as P2's and P4's frames are (O24, 16 MiB, the canonical JSON ceiling) and
/// sent as continuation packets like every message on the link.
/// The largest artifact plus its envelope
/// (content_identity::kMaximumArtifactMessageBytes, 16 MiB + 64 KiB).
inline constexpr std::size_t kMaximumManagerFrameBytes =
    content_identity::kMaximumArtifactMessageBytes;
/// L3 (S2.6, OD-416 D1): the model receiver's socket, in the Manager run
/// root beside the engine's own sockets.
inline constexpr std::string_view kModelReceiverSocketName =
    "model-receiver.sock";
/// Model receiver frames: today's model port reply (assistant_program_port.py)
/// carries the output (up to 4 MiB of model text) and, under the audit
/// policy, the prompt, the first prompt and the raw response (up to 4 MiB
/// each) in its metadata, so its bound is the canonical JSON ceiling (O24,
/// 16 MiB), in continuation packets.
inline constexpr std::size_t kMaximumModelReceiverFrameBytes = 16U * 1024U * 1024U;

inline constexpr std::uint64_t kMaximumSafeInteger = 9'007'199'254'740'991ULL;

/// The code of a hello whose application start is not this one's.
inline constexpr std::string_view kStaleApplicationStartCode =
    "stale_application_start_id";

enum class Role { kProgramRunner, kExecutionHost, kManager, kModelReceiver };

[[nodiscard]] std::string_view RoleName(Role role) noexcept;

// ---------------------------------------------------------------------------
// Frames.
// ---------------------------------------------------------------------------

struct Hello {
  Role role{Role::kProgramRunner};
  /// The application start `A`, in its 16-hex wire form.
  std::string application_start_id;
  friend bool operator==(const Hello &, const Hello &) = default;
};

struct NodeAddress {
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  friend bool operator==(const NodeAddress &, const NodeAddress &) = default;
};

struct Request {
  std::uint64_t request_id{};
  /// Null for work outside a run.
  std::optional<std::uint64_t> program_run_id;
  /// Null for a request that is no node's own action.
  std::optional<NodeAddress> node;
  /// One element per request (E5); always carries a string `kind`.
  CanonicalValue::Object element;
  std::string command;
  CanonicalValue::Object members;
  friend bool operator==(const Request &, const Request &) = default;
};

/// A typed failure on the wire: a refused request's result, or an error
/// frame.
struct LinkError {
  std::string code;
  std::string message;
  CanonicalValue::Object details;
  std::string producer;
  friend bool operator==(const LinkError &, const LinkError &) = default;
};

struct Accepted {
  std::uint64_t seq{};
  std::uint64_t request_id{};
  CanonicalValue::Object value;
  friend bool operator==(const Accepted &, const Accepted &) = default;
};

struct Result {
  std::uint64_t seq{};
  std::uint64_t request_id{};
  /// The value (`ok:true`) or the typed refusal (`ok:false`).
  std::variant<CanonicalValue::Object, LinkError> outcome;
  [[nodiscard]] bool ok() const noexcept { return outcome.index() == 0U; }
  friend bool operator==(const Result &, const Result &) = default;
};

struct Fact {
  std::uint64_t seq{};
  std::string fact;
  CanonicalValue::Object subject;
  CanonicalValue::Object value;
  friend bool operator==(const Fact &, const Fact &) = default;
};

/// The last frame of a side that found a defect; it closes after it.
struct ErrorFrame {
  LinkError error;
  friend bool operator==(const ErrorFrame &, const ErrorFrame &) = default;
};

using EngineFrame = std::variant<Hello, Request, ErrorFrame>;
using ReceiverFrame = std::variant<Hello, Accepted, Result, Fact, ErrorFrame>;

/// A frame that breaks the envelope: not canonical JSON, another version, a
/// missing, extra or mistyped member, or a frame kind the side never sends.
class EnvelopeViolation : public std::invalid_argument {
 public:
  using std::invalid_argument::invalid_argument;
};

// ---------------------------------------------------------------------------
// Codec. Encoding refuses a frame it cannot write with EnvelopeViolation (a
// counter of 0 or above the safe-integer bound, an element without `kind`,
// an empty command or fact); decoding refuses a frame above `maximum_bytes`
// or not exactly the shape above.
// ---------------------------------------------------------------------------

[[nodiscard]] std::string EncodeFrame(const Hello &frame);
[[nodiscard]] std::string EncodeFrame(const Request &frame);
[[nodiscard]] std::string EncodeFrame(const Accepted &frame);
[[nodiscard]] std::string EncodeFrame(const Result &frame);
[[nodiscard]] std::string EncodeFrame(const Fact &frame);
[[nodiscard]] std::string EncodeFrame(const ErrorFrame &frame);

[[nodiscard]] EngineFrame DecodeEngineFrame(
    std::string_view bytes, std::size_t maximum_bytes = kMaximumEngineFrameBytes);
[[nodiscard]] ReceiverFrame DecodeReceiverFrame(std::string_view bytes,
                                                std::size_t maximum_bytes);

// ---------------------------------------------------------------------------
// Sequence rules (contract §1). Memory only and not thread-safe: the
// connection that owns one serializes its use.
// ---------------------------------------------------------------------------

enum class HelloCheck { kAccepted, kWrongRole, kOtherApplicationStart };

/// The first frame's check, both sides: the peer has the `expected` role and
/// this application start.
[[nodiscard]] HelloCheck CheckHello(const Hello &hello, Role expected,
                                    std::string_view application_start_id);

/// A request the engine sent that has no result yet.
struct OutstandingRequest {
  std::uint64_t request_id{};
  std::optional<std::uint64_t> program_run_id;
  std::optional<NodeAddress> node;
  /// An `accepted` arrived for it.
  bool accepted{false};
  friend bool operator==(const OutstandingRequest &,
                         const OutstandingRequest &) = default;
};

// ---------------------------------------------------------------------------
// Request scope (contract §3.2, OD-429): a run exists on L1 from its
// `open_run` answer to its `close_run`. A cycle-scoped host request belongs
// to the Program cycle (run start, Reset, between runs) and never names a run;
// every other host request is the run's and is sent only while it is open.
// ---------------------------------------------------------------------------

[[nodiscard]] constexpr bool HostRequestIsCycleScoped(const std::string_view element_kind,
                                                      const std::string_view command) noexcept {
  if (element_kind == "run")
    return command == "targets" || command == "cell_admission_acquire" ||
           command == "cell_admission_release" || command == "reset_robot_position" ||
           command == "reset_active_tcp";
  return element_kind == "rules" && command == "reset_rule_activation";
}

// ---------------------------------------------------------------------------
// Pushed facts (contract §4): the `fact` names. A fact that names a request
// carries `request_id` in its subject (F14, F15 and a trigger's F16 also
// `index`).
// ---------------------------------------------------------------------------

inline constexpr std::string_view kFactWatchMatched = "watch_matched";                // F1
inline constexpr std::string_view kFactFollowedChanged = "followed_changed";          // F2
inline constexpr std::string_view kFactRunScope = "run_scope";                        // F3
inline constexpr std::string_view kFactOperationAssessment = "operation_assessment";  // F4
inline constexpr std::string_view kFactStopRecord = "stop_record";                    // F5
inline constexpr std::string_view kFactRuleState = "rule_state";                      // F6
inline constexpr std::string_view kFactSystemValue = "system_value";                  // F7
inline constexpr std::string_view kFactCell = "cell";                                 // F8
inline constexpr std::string_view kFactJob = "job";                                   // F9
inline constexpr std::string_view kFactPreparationDiscarded = "preparation_discarded";  // F10
inline constexpr std::string_view kFactBlendStatus = "blend_status";                  // F11
inline constexpr std::string_view kFactCommit = "commit";                             // F12
inline constexpr std::string_view kFactBlendNotPossible = "blend_not_possible";       // F13
inline constexpr std::string_view kFactTriggerFired = "trigger_fired";                // F14
inline constexpr std::string_view kFactTriggerResult = "trigger_result";              // F15
inline constexpr std::string_view kFactLateFailure = "late_failure";                  // F16
inline constexpr std::string_view kFactSceneRevision = "scene_revision";              // F17 (L2)
inline constexpr std::string_view kFactGripperStatus = "gripper_status";              // F18 (OD-422)
/// F19 (OD-415 NM-6): the Reset-position capability, subject `{}`.
inline constexpr std::string_view kFactResetPositionCapability = "reset_position_capability";
/// O20: a pending value-publication source is ready.
inline constexpr std::string_view kFactValueSourceReady = "value_source_ready";

/// How ordering R1 binds a fact that names a request.
enum class FactRequestRule {
  /// Names no request.
  kNone,
  /// R1 as written: the request is outstanding and accepted (F1, F2, F9,
  /// F11, F13, F14).
  kWhileOpen,
  /// The request was sent; the fact may follow its result: F4 (a hold's
  /// or the Kernel's own settlement's assessment, OD-450), F10 (a
  /// `prepare`'s preparation is discarded after its result), F15 (R6),
  /// F16 (R5).
  kAfterSent,
};

[[nodiscard]] FactRequestRule FactRequestRuleOf(std::string_view fact) noexcept;

/// The full projection revision F17 carries (contract §4, OD-421 (2)): the
/// members a `scene_commit` names as `expected_projection_revision`, as plain
/// fields (this transport header takes no core type).
struct ProjectionRevisionFields final {
  std::string_view retained_bundle_id;
  std::string_view graph_revision;
  std::string_view scene_id;
  std::string_view content_hash;
  std::uint64_t revision_id = 0U;
};

/// One carried-object attachment of the scene at that revision: what a
/// detach names (contract §4 F17; production_ports.py:6903-6945).
struct SceneAttachmentFields final {
  std::string_view carried_object_attachment_id;
  std::string_view carried_object_attachment_revision;
  std::string_view scene_resource_id;
  std::string_view controllable_component_id;
  std::string_view command_target_id;
};

/// F17's value (L2, the Manager's scene element; contract §4, R8): the scene
/// revision now, the full projection revision it belongs to, and the scene's
/// carried-object attachments at that revision, ordered by scene resource.
/// State only: which revision a commit made is in that commit's result.
/// Subject: {}.
[[nodiscard]] CanonicalValue::Object SceneRevisionValue(
    std::uint64_t scene_revision_id,
    const ProjectionRevisionFields &projection_revision,
    std::span<const SceneAttachmentFields> attachments);

/// The engine side's rules for the receiver's frames after its hello: each
/// `seq` is the previous one + 1, from 1; `accepted` names an outstanding
/// request not yet accepted; `result` names an outstanding request and ends
/// it; a fact that names a request keeps ordering R1 as `FactRequestRuleOf`
/// says (a subject `request_id` that is not a safe integer is a violation).
class ReceiverSequence {
 public:
  /// Records a request handed to the link.
  void Sent(const Request &request);
  /// Nullopt when `frame` keeps the rules; else the violation, after which
  /// the link closes (nothing is recorded).
  [[nodiscard]] std::optional<std::string> Admit(const ReceiverFrame &frame);
  /// Every outstanding request, in request-id order; none afterwards.
  [[nodiscard]] std::vector<OutstandingRequest> TakeOutstanding();
  [[nodiscard]] std::size_t outstanding() const noexcept {
    return outstanding_.size();
  }

 private:
  std::uint64_t last_seq_{0U};
  std::uint64_t last_sent_request_id_{0U};
  std::map<std::uint64_t, OutstandingRequest> outstanding_;
};

/// The receiver side's rule for the engine's requests after its hello: request
/// ids from 1, strictly increasing.
class EngineSequence {
 public:
  [[nodiscard]] std::optional<std::string> Admit(const Request &request);

 private:
  std::uint64_t last_request_id_{0U};
};

// ---------------------------------------------------------------------------
// Link profiles: the bounds and typed codes of each connection. Codes are
// today's codes of the one-shot sockets for the same failures; the
// connection-lost codes are the contract's (§1, §7).
// ---------------------------------------------------------------------------

/// The engine's side of one link.
struct LinkProfile {
  Role peer_role;
  std::string_view socket_name;
  std::size_t maximum_request_bytes;
  std::size_t maximum_receiver_frame_bytes;
  /// The component fault of a closed link (OD-405); every outstanding
  /// request's outcome is unknown with this code.
  std::string_view connection_lost_code;
  /// A request this side cannot encode (nothing sent).
  std::string_view request_invalid_code;
  /// A request over its bound (nothing sent; the link stays).
  std::string_view request_oversized_code;
  /// A receiver frame that breaks the envelope or the sequence rules.
  std::string_view frame_invalid_code;
  /// A receiver frame over its bound.
  std::string_view frame_oversized_code;
  /// The producer of the error frames this side sends.
  std::string_view producer;
};

inline constexpr LinkProfile kExecutionHostLink{
    Role::kExecutionHost,
    kExecutionEngineSocketName,
    kMaximumEngineFrameBytes,
    kMaximumHostFrameBytes,
    "execution_owner_connection_lost",
    "execution_command_invalid",
    "execution_command_oversized",
    "execution_command_response_invalid",
    "execution_command_response_oversized",
    "program_runner"};

inline constexpr LinkProfile kManagerLink{
    Role::kManager,
    kManagerEngineSocketName,
    kMaximumEngineFrameBytes,
    kMaximumManagerFrameBytes,
    "manager_connection_lost",
    "manager_command_invalid",
    "manager_command_oversized",
    "manager_command_response_invalid",
    "manager_command_response_oversized",
    "program_runner"};

inline constexpr LinkProfile kModelReceiverLink{
    Role::kModelReceiver,
    kModelReceiverSocketName,
    kMaximumEngineFrameBytes,
    kMaximumModelReceiverFrameBytes,
    "model_receiver_connection_lost",
    "model_receiver_request_invalid",
    "model_receiver_request_oversized",
    "model_receiver_response_invalid",
    "model_receiver_response_oversized",
    "program_runner"};

/// A receiver's side of its link.
struct ReceiverProfile {
  Role role;
  std::size_t maximum_engine_frame_bytes;
  std::size_t maximum_frame_bytes;
  /// An engine frame that breaks the envelope or the sequence rules.
  std::string_view frame_invalid_code;
  /// An engine frame over its bound.
  std::string_view frame_oversized_code;
  /// A result over `maximum_frame_bytes`: replaced by this refusal, as the
  /// one-shot sockets replace an oversized reply; any other frame over it is
  /// a defect that closes the link with this code.
  std::string_view frame_too_large_code;
  /// The producer of the error frames and refusals the link itself sends.
  std::string_view producer;
};

inline constexpr ReceiverProfile kExecutionHostReceiver{
    Role::kExecutionHost,
    kMaximumEngineFrameBytes,
    kMaximumHostFrameBytes,
    // The host's code for an empty, oversized or unreadable command.
    "execution_command_invalid",
    "execution_command_invalid",
    "execution_command_response_oversized",
    "kernel"};

inline constexpr ReceiverProfile kManagerReceiver{
    Role::kManager,
    kMaximumEngineFrameBytes,
    kMaximumManagerFrameBytes,
    // The Manager's refusal of a command that does not decode.
    "invalid_request",
    "manager_command_oversized",
    "manager_command_response_oversized",
    "component_manager"};

inline constexpr ReceiverProfile kModelReceiverReceiver{
    Role::kModelReceiver,
    kMaximumEngineFrameBytes,
    kMaximumModelReceiverFrameBytes,
    "model_receiver_request_invalid",
    "model_receiver_request_oversized",
    "model_receiver_response_oversized",
    "model_receiver"};

}  // namespace manyforge::engine_link
