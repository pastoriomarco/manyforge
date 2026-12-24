#pragma once

// The engine links (engine-receiver contract §1): the kept, ordered
// connections from the Program engine to each process that owns elements.
// L1 goes to the execution host (`execution-engine.sock`), L2 to the Manager
// (`manager-engine.sock`), L3 to the model receiver (`model-receiver.sock`).
// One link per engine process; every frame names its run (O2).
//
// Wire (OD-470 (b), C7): one FlatBuffers schema per link, the roots
// `L1Frame` (manyforge_link_schema/schema/l1.fbs, "MFL1"), `L2Frame`
// (l2_link.fbs, "MFL2") and `L3Frame` (l3_link.fbs, "MFL3"), over same-user
// Unix SEQPACKET in the packets of packet_framing.hpp. Readers verify a
// message with the generated verifier (the root's generated depth and table
// options) and read it zero-copy; writers encode with the generated encoders
// (link_schema encoder.hpp), one encoder per producing thread (OD-470 (ax)).
//
//   first frame each way  hello {role, application_start_id, schema_version,
//                         owner_routes}
//   engine -> receiver    request {request_id, program_run_id, node, element, body}
//   receiver -> engine    accepted (L1 only), result {value | error}, fact (L1, L2)
//   either way, last      error {error}
//
// Link transport contract (model §8.1, OD-487): a link is one connection that
// delivers whole messages in order, without loss or duplication, for its
// whole life (SEQPACKET). Frames carry no transport sequence number and no
// side runs a gap or duplicate check; the link's version is checked once, at
// the hello. `request_id`: engine-assigned, from 1, strictly increasing per
// connection, never reused. A frame that does not verify, an unknown
// `request_id` or a frame the side never sends is a defect: the side that
// sees it sends an error frame and closes (OD-470 (s): strict). A hello of
// another schema version is refused `link_schema_version_mismatch` (OD-470
// (j), (v)). A closed link is the link lost, a component fault on the engine
// side (OD-405); nothing is re-sent and there is no reconnect, heartbeat or
// dead-link timer during an application start (OD-214, OD-240).
//
// This header holds the profiles, the verify step, the hello rules, the
// cold-path encoders (hello, error frame, refusal) and the request-id rule:
// memory only, no lock, no I/O. The receiver end is in
// engine_link_connection.hpp; the engine end is the event loop's
// EngineLinkPort (manyforge_program_engine).

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/error_details_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::engine_link {

/// A link peer's role in its hello (common.fbs `Role`).
using Role = link::Role;

inline constexpr std::string_view kExecutionEngineSocketName =
    "execution-engine.sock";
inline constexpr std::string_view kManagerEngineSocketName =
    "manager-engine.sock";
/// L3 (S2.6, OD-416 D1): the model receiver's socket, in the Manager run
/// root beside the engine's own sockets.
inline constexpr std::string_view kModelReceiverSocketName =
    "model-receiver.sock";

/// The three links, each with its own root.
enum class Link : std::uint8_t { kL1, kL2, kL3 };

/// Engine frames (the one-shot execution command bound,
/// gateway_core.hpp kMaximumExecutionPacketBytes): every link's
/// `request_bytes`.
inline constexpr std::size_t kMaximumEngineFrameBytes = link::catalog::kL1FrameRequestBytes;
static_assert(link::catalog::kL2FrameRequestBytes == kMaximumEngineFrameBytes &&
              link::catalog::kL3FrameRequestBytes == kMaximumEngineFrameBytes);
/// Execution host frames (gateway_core.hpp kMaximumExecutionResponseBytes).
inline constexpr std::size_t kMaximumHostFrameBytes = link::catalog::kL1FrameAnswerBytes;
/// Manager frames: the largest artifact plus its envelope
/// (content_identity::kMaximumArtifactMessageBytes, 16 MiB + 64 KiB): the
/// run-start reads carry the applied Program.
inline constexpr std::size_t kMaximumManagerFrameBytes = link::catalog::kL2FrameAnswerBytes;
static_assert(kMaximumManagerFrameBytes == content_identity::kMaximumArtifactMessageBytes);
/// Model receiver frames: the model reply with its audit metadata (16 MiB).
inline constexpr std::size_t kMaximumModelReceiverFrameBytes = link::catalog::kL3FrameAnswerBytes;

/// The code of a hello whose application start is not this one's.
inline constexpr std::string_view kStaleApplicationStartCode =
    "stale_application_start_id";
/// The code of a hello of another schema version (OD-470 (v)).
inline constexpr std::string_view kSchemaVersionMismatchCode =
    "link_schema_version_mismatch";

[[nodiscard]] std::string_view RoleName(Role role) noexcept;
/// The link's root schema version (catalog::k<Root>SchemaVersion).
[[nodiscard]] std::uint32_t SchemaVersion(Link which) noexcept;

// ---------------------------------------------------------------------------
// Errors. A typed failure on the wire (error_details.fbs `LinkError`): a
// refused request's result, or an error frame: its code, its `reason`
// (closed per code), the code's details arm (`ErrorDetails`, one shape per
// concept, OD-520 (1)), producer, cause and external text; no text of its
// own (C19). A sender builds the generated input view (`LinkErrorIn`, views
// of its own storage, encoded before the call returns); a reader reads the
// verified `link::LinkError` zero-copy (ErrorOf, a result's `error()`).
// ---------------------------------------------------------------------------

using LinkErrorIn = link::LinkErrorIn;

/// The details arm `code` carries (the generated shape table,
/// link::kErrorShapes); `none` for a code the table does not list.
[[nodiscard]] link::ErrorDetails ArmOf(std::string_view code) noexcept;

/// A LinkError of `code` with no members filled: its own arm (ArmOf) without
/// members, `reason` when given. A view of its arguments: use it where it is
/// made. Encoded by EncodeError (every encoder of this header uses it).
[[nodiscard]] inline LinkErrorIn CodeError(const std::string_view code,
                                           const std::optional<link::ErrorReason> reason,
                                           const std::string_view producer) noexcept {
  LinkErrorIn error;
  error.code = code;
  error.reason = reason;
  error.details.type = ArmOf(code);
  error.producer = producer;
  return error;
}

/// Encodes `error` into `encoder`. An arm named by its type alone (no value
/// and nothing built: CodeError) is encoded without members (an empty table
/// of that arm; every arm member is omittable, OD-520 (1)).
[[nodiscard]] flatbuffers::Offset<link::LinkError> EncodeError(link::Encoder &encoder, const LinkErrorIn &error);

// ---------------------------------------------------------------------------
// Verify. A message is its root, verified with the root's generated options
// (catalog::k<Root>VerifierMaxDepth, k<Root>VerifierMaxTables) and file
// identifier. Allocates nothing.
// ---------------------------------------------------------------------------

[[nodiscard]] bool Verify(Link which, std::span<const std::uint8_t> bytes) noexcept;
[[nodiscard]] inline bool Verify(const Link which, const std::string_view bytes) noexcept {
  return Verify(which, std::span<const std::uint8_t>(
                          reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()));
}

/// The hello a verified message carries, else null.
[[nodiscard]] const link::Hello *HelloOf(Link which, std::string_view verified) noexcept;
/// The error frame's error a verified message carries, else null.
[[nodiscard]] const link::LinkError *ErrorOf(Link which, std::string_view verified) noexcept;

// ---------------------------------------------------------------------------
// Hello (OD-470 (j), (v)).
// ---------------------------------------------------------------------------

enum class HelloCheck { kAccepted, kWrongRole, kOtherApplicationStart, kSchemaVersionMismatch };

/// The first frame's check, both sides: the peer has the `expected` role,
/// this application start and the link's schema version. The version is
/// checked first: a peer of another schema is refused
/// `kSchemaVersionMismatchCode` whatever else it says.
[[nodiscard]] HelloCheck CheckHello(Link which, const link::Hello &hello, Role expected,
                                    std::string_view application_start_id) noexcept;

// ---------------------------------------------------------------------------
// Cold-path encoders (link open, a defect, a refusal): each builds its own
// message with a cold encoder bounded by the link's answer bound
// (catalog::k<Root>AnswerBytes) and allocates; the normal frames (requests,
// answers, facts) are encoded by their producers with the generated
// encoders. A typed error at its schema maxima always fits that bound
// (TypedErrorMaxWireBytes, checked below; OD-499 (50), C16). Nullopt: a
// member of the LinkError passes its schema `capacity` (code or producer
// over kIdentityBytes, message over kMessageBytes, a details value over its
// own capacity): a defect of the error's producer, which cuts its text at
// entry (OD-498 (e)); nothing to send, the caller answers its profile's
// `frame_too_large_code` for that defect.
// ---------------------------------------------------------------------------

/// The link's answer bound (catalog::k<Root>AnswerBytes).
[[nodiscard]] constexpr std::size_t AnswerBytes(const Link which) noexcept {
  switch (which) {
    case Link::kL1:
      return link::catalog::kL1FrameAnswerBytes;
    case Link::kL2:
      return link::catalog::kL2FrameAnswerBytes;
    case Link::kL3:
      break;
  }
  return link::catalog::kL3FrameAnswerBytes;
}

/// The most encoder bytes a refusal or an error frame of `which` needs, from
/// the generated schema maxima (OD-499 (50), C16): the root and the larger of
/// its result and error frames at their own encoding (catalog::kMinWireBytes:
/// the table, its smallest required members), the LinkError at its maxima
/// (catalog::kLinkErrorMaxWireBytes: a constant, its details lean and its
/// cause by reference, OD-547), and Finish's overhead. An upper bound: the
/// minimal members are counted twice.
[[nodiscard]] constexpr std::size_t TypedErrorMaxWireBytes(const Link which) noexcept {
  namespace cat = link::catalog;
  std::size_t envelope = 0U;
  switch (which) {
    case Link::kL1:
      envelope = cat::kMinWireBytesL1Frame + std::max(cat::kMinWireBytesL1ResultFrame, cat::kMinWireBytesErrorFrame);
      break;
    case Link::kL2:
      envelope = cat::kMinWireBytesL2Frame + std::max(cat::kMinWireBytesL2ResultFrame, cat::kMinWireBytesErrorFrame);
      break;
    case Link::kL3:
      envelope = cat::kMinWireBytesL3Frame + std::max(cat::kMinWireBytesL3ResultFrame, cat::kMinWireBytesErrorFrame);
      break;
  }
  return envelope + cat::kLinkErrorMaxWireBytes + link::Encoder::kFinishOverhead;
}

// Every typed error at its schema maxima fits each link's answer bound
// (OD-499 (50)); the bound has no configuration term (OD-547), so no run is
// refused at open for it: only a producer defect (a member over its
// capacity) is answered `frame_too_large_code`.
static_assert(TypedErrorMaxWireBytes(Link::kL1) <= AnswerBytes(Link::kL1));
static_assert(TypedErrorMaxWireBytes(Link::kL2) <= AnswerBytes(Link::kL2));
static_assert(TypedErrorMaxWireBytes(Link::kL3) <= AnswerBytes(Link::kL3));

/// A hello of `which`: `role`, this application start, the link's schema
/// version and `owner_routes`: the engine's owner-route bound (its kOwnerRoutes;
/// the receiver sizes its writer's frame slots from it, OD-470 (bp) 145),
/// 0 from a receiver (common.fbs Hello).
[[nodiscard]] std::string EncodeHello(Link which, Role role, std::string_view application_start_id,
                                      std::uint32_t owner_routes);
[[nodiscard]] std::optional<std::string> EncodeErrorFrame(Link which, const LinkErrorIn &error);
/// A refused request's result (`error`, no `value`).
[[nodiscard]] std::optional<std::string> EncodeRefusal(Link which, std::uint64_t request_id,
                                                       const LinkErrorIn &error);
/// The same with a verified typed error copied whole (a sender whose error is
/// another component's: its cause, external text and producer kept, C18).
[[nodiscard]] std::optional<std::string> EncodeRefusal(Link which, std::uint64_t request_id,
                                                       const link::LinkError &error);

// ---------------------------------------------------------------------------
// Fact edges (OD-470 (bp), decision 145 A; WIRE-SWITCH-042.md §8b). A fact
// kind's form is generated (catalog::FactFormOf): "latest" (the slot keeps the
// latest frame), "queued" (each change is its own frame), "ordered" (the slot
// keeps the latest frame plus the decisive states seen since its last
// delivery, in first-seen order: `edges[0..edge_count)`), or "pending" (F4,
// decision 157: each change its own frame until decided). An "ordered" fact is
// encoded by its producer with catalog::FactEdgeCapacity placeholder entries
// (every field written as ~0) and `edge_count = ~0u`; the link's writer fills
// them in place (SetFactEdges).
// ---------------------------------------------------------------------------

/// One decisive state seen since the subject's last delivery: the source
/// change it was first seen in (`row`, from 0), its member, element (a node
/// index, the scope ordinal, else 0) and value.
struct FactEdgeEntry {
  std::uint32_t row{};
  std::uint8_t member{};
  std::uint32_t element{};
  std::uint32_t value{};
  friend bool operator==(const FactEdgeEntry &, const FactEdgeEntry &) = default;
};

/// The fact a fact frame of `which` carries (its union type as a number, and
/// the fact table), else {0, null}. `frame` is its producer's own bytes.
struct FactView {
  std::uint8_t type{};
  const void *fact{nullptr};
};
[[nodiscard]] FactView FactOf(Link which, std::string_view frame) noexcept;

/// The generated form of a fact (catalog::FactFormOf).
[[nodiscard]] link::catalog::FactForm FactFormOf(Link which, FactView fact) noexcept;

/// Calls `emit(member, element, value)` for each deciding member of the fact,
/// in member order (catalog::FactEdges); a scope member's element is
/// catalog::kFactScopeElement.
template <class Emit>
void ForEachFactEdge(const Link which, const FactView fact, Emit &&emit) {
  if (which == Link::kL1)
    link::catalog::FactEdges(static_cast<link::L1Fact>(fact.type), fact.fact, emit);
  else if (which == Link::kL2)
    link::catalog::FactEdges(static_cast<link::L2Fact>(fact.type), fact.fact, emit);
}

/// Whether two facts of one kind name the same scope (catalog::FactScopeSame).
[[nodiscard]] bool FactScopeSame(Link which, FactView first, FactView other) noexcept;

/// Fills an "ordered" fact frame's placeholder entries with `entries` and sets
/// `edge_count`, in place. False when `frame` is no fact frame, has fewer
/// placeholders than `entries`, or its fields were not written as ~0: a
/// defect of its producer.
[[nodiscard]] bool SetFactEdges(Link which, std::string &frame, std::span<const FactEdgeEntry> entries) noexcept;

/// One engine request a receiver read: verified as its link's root and a
/// request (its id is not checked: the link keeps the order, OD-492 S4-B1,
/// C22). It owns the message bytes as
/// they were read (moved, never copied) and gives typed views into them,
/// valid while it lives (moving it keeps them: the bytes stay where they are).
class ReceivedRequest final {
 public:
  ReceivedRequest(Link which, std::string verified_bytes) noexcept
      : link_(which), bytes_(std::move(verified_bytes)) {}

  [[nodiscard]] Link link() const noexcept { return link_; }
  [[nodiscard]] std::string_view bytes() const noexcept { return bytes_; }
  [[nodiscard]] std::uint64_t request_id() const noexcept;
  [[nodiscard]] std::optional<std::uint64_t> program_run_id() const noexcept;
  /// The request frame of the link it came on; null on the other links.
  [[nodiscard]] const link::L1RequestFrame *l1() const noexcept;
  [[nodiscard]] const link::L2RequestFrame *l2() const noexcept;
  [[nodiscard]] const link::L3RequestFrame *l3() const noexcept;

 private:
  Link link_;
  std::string bytes_;
};

/// The run-capacity notice a verified L2 or L3 message carries, else null
/// (OD-470 (bo)): at a run's open (and close, `closed`) the engine tells the
/// link the routes the run can hold outstanding on it; the receiver sizes
/// its frame slots from it (EngineLinkReceiver), as the host does from L1
/// `open_run` `route_capacity`. No answer, no request id.
[[nodiscard]] const link::RunCapacityNotice *RunCapacityOf(Link which, std::string_view verified) noexcept;

/// The request frame a verified message carries, else null.
[[nodiscard]] const link::L1RequestFrame *L1RequestOf(std::string_view verified) noexcept;
[[nodiscard]] const link::L2RequestFrame *L2RequestOf(std::string_view verified) noexcept;
[[nodiscard]] const link::L3RequestFrame *L3RequestOf(std::string_view verified) noexcept;

// ---------------------------------------------------------------------------
// Request ids (contract §1). The receivers keep no request-id rule (OD-492
// S4-B1, C22: the link keeps the order). The engine's side checks the request
// a frame names against its routes (EventLoop::Admit, design N5: the routes
// are the one outstanding-request record).
// ---------------------------------------------------------------------------

/// How ordering R1 binds a pushed fact that names a request (its subject's
/// `request_id`): generated from each L1Fact value's schema attribute
/// (link_catalog.generated.hpp; C7, one owner).
using FactRequestRule = link::catalog::FactRequestRule;
using link::catalog::FactRequestRuleOf;
/// The request such a fact names (its subject's `request_id`), from the same
/// attribute: every fact whose rule is not none.
using link::catalog::FactRequestIdOf;


// ---------------------------------------------------------------------------
// Link profiles: the bounds and typed codes of each connection. Codes are
// today's codes of the one-shot sockets for the same failures; the
// connection-lost codes are the contract's (§1, §7).
// ---------------------------------------------------------------------------

/// The engine's side of one link.
struct LinkProfile {
  Link link;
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
  /// A receiver frame that does not verify or breaks the link rules.
  std::string_view frame_invalid_code;
  /// A receiver frame over its bound.
  std::string_view frame_oversized_code;
  /// The producer of the error frames this side sends.
  std::string_view producer;
};

inline constexpr LinkProfile kExecutionHostLink{
    Link::kL1,
    Role::execution_host,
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
    Link::kL2,
    Role::manager,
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
    Link::kL3,
    Role::model_receiver,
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
  Link link;
  Role role;
  std::size_t maximum_engine_frame_bytes;
  std::size_t maximum_frame_bytes;
  /// An engine frame that does not verify or breaks the link rules.
  std::string_view frame_invalid_code;
  /// An engine frame over its bound.
  std::string_view frame_oversized_code;
  /// A result over `maximum_frame_bytes`: its producer's encoder refuses it
  /// (kOversized) and the producer answers this refusal instead, as the
  /// one-shot sockets replace an oversized reply. A refusal itself always
  /// fits (TypedErrorMaxWireBytes); EncodeReceiverRefusal answers this code
  /// only for a refusal whose member passes its schema capacity, a defect of
  /// its producer (OD-499 (50), C21).
  std::string_view frame_too_large_code;
  /// A frame this side produced that breaks its own link rules (an "ordered"
  /// fact not encoded for its edges or over its declared capacity, an
  /// undeclared subject): a defect of this side, not of the engine (OD-566
  /// (1)); the link ends after this error frame.
  std::string_view own_frame_invalid_code;
  /// The producer of the error frames and refusals the link itself sends.
  std::string_view producer;
};

inline constexpr ReceiverProfile kExecutionHostReceiver{
    Link::kL1,
    Role::execution_host,
    kMaximumEngineFrameBytes,
    kMaximumHostFrameBytes,
    // The host's code for an empty, oversized or unreadable command.
    "execution_command_invalid",
    "execution_command_invalid",
    "execution_command_response_oversized",
    "execution_command_response_invalid",
    "kernel"};

inline constexpr ReceiverProfile kManagerReceiver{
    Link::kL2,
    Role::manager,
    kMaximumEngineFrameBytes,
    kMaximumManagerFrameBytes,
    // The Manager's refusal of a command that does not decode.
    "invalid_request",
    "manager_command_oversized",
    "manager_command_response_oversized",
    "manager_command_response_invalid",
    "component_manager"};

inline constexpr ReceiverProfile kModelReceiverReceiver{
    Link::kL3,
    Role::model_receiver,
    kMaximumEngineFrameBytes,
    kMaximumModelReceiverFrameBytes,
    "model_receiver_request_invalid",
    "model_receiver_request_oversized",
    "model_receiver_response_oversized",
    "model_receiver_response_invalid",
    "model_receiver"};

/// A refused request's result from a receiver of `profile` (a cold path):
/// `error`, or, when a member of it passes its schema capacity (a defect of
/// its producer, which cuts its text at entry, OD-498 (e)), the profile's
/// `frame_too_large_code` (OD-499 (50), C21). Always a frame: a refusal at
/// its schema maxima fits the link's bound (TypedErrorMaxWireBytes). The one
/// fallback of every refusal a receiver sends (EngineLinkReceiver::SendRefusal
/// and the execution host's ordered results, OD-506 (83) L3).
[[nodiscard]] std::string EncodeReceiverRefusal(const ReceiverProfile &profile, std::uint64_t request_id,
                                                const LinkErrorIn &error);
[[nodiscard]] std::string EncodeReceiverRefusal(const ReceiverProfile &profile, std::uint64_t request_id,
                                                const link::LinkError &error);

}  // namespace manyforge::engine_link
