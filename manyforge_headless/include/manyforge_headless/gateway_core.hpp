#pragma once

// The execution-path gateway core (EXECUTION_PATH plan S1/S2, OD-380).
//
// One ROS-free C++ client for the Manager command socket and the execution
// host sockets, one function per effect, and the followers and mirrors
// Headless uses. Headless calls it in-process through `manyforge_headless_py`
// and wraps it as a thin HTTP/WebSocket adapter. Every socket is a same-user
// Unix SEQPACKET socket with one request per connection, except the
// process's one persistent urgent-control link to the host (Stops and the
// speed override, OD-541; gateway_urgent_link.hpp). The execution
// host's sockets (`execution-*.sock`) carry the typed ExecutionCommand /
// ExecutionReply frames, one packet each way (OD-470 (b), (s)); the core
// encodes and decodes them once with the schema's generated codecs and gives
// its callers today's canonical JSON (OD-470 (br)). The Manager command
// socket carries RFC 8785 canonical JSON. The Program engine's kept, ordered links to its receivers are
// the engine link (`manyforge_private_stream/engine_link.hpp`), which this
// library links for the engine; only their first connect goes through
// PinnedRunRoot::Connect.
//
// Rules (AGENTS.md concurrency rules):
// - Owners decide admission, replay and refusals; the core translates and
//   attributes, it does not re-validate requests. A reply is checked for its
//   transport envelope (the host's: a verified frame of the link's schema
//   version; the Manager's: canonical bytes, boolean `ok`; both: the version
//   and the command kind it answers); an owner refusal (`ok:false`) is returned to the caller
//   as the owner's reply, never re-interpreted.
// - No lock is held across a socket call or a wait on another thread; every
//   mirror has one leaf lock held for a memory copy.
// - The core calls no Python; Python threads pull from it in blocking calls
//   with the GIL released.
// - A sent request has no time limit (OD-213, OD-214): only the connect is
//   limited, because a listener that does not accept is the only sign of a
//   lost peer there. A host exit closes the connection and ends the wait.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>

namespace manyforge::link {
struct LinkErrorT;
enum class ErrorReason : std::uint16_t;
}  // namespace manyforge::link

namespace manyforge::headless::gateway {

using content_identity::CanonicalValue;

class UrgentLink;

/// A typed failure of the core itself (transport, envelope, a refused local
/// precondition). Owner refusals are replies, not errors. It carries the one
/// typed error whole (OD-516 (3.2), C19): code, reason, typed details,
/// producer, a typed cause (C18) and `external_text` (text from outside
/// ManyForge only: the operating system's, a parser's). No rendered text:
/// `what()` is the error's compact JSON (developer-facing, log lines); the
/// Python edge renders the catalog's text (gateway_bindings.cpp).
class GatewayError : public std::runtime_error {
 public:
  /// The typed error whole; an empty producer becomes `headless_api`.
  explicit GatewayError(link::LinkErrorT error);
  /// `code` without members or reason, produced by `headless_api`.
  explicit GatewayError(std::string_view code);
  /// `code` with its `reason`, produced by `headless_api`.
  GatewayError(std::string_view code, link::ErrorReason reason);

  [[nodiscard]] const link::LinkErrorT &error() const noexcept {
    return *error_;
  }
  [[nodiscard]] const std::string &code() const noexcept;
  [[nodiscard]] const std::string &producer() const noexcept;

 private:
  explicit GatewayError(std::shared_ptr<const link::LinkErrorT> error);
  // Shared and immutable, so the exception copies cheaply; the object-API
  // type stays out of this header's users (the engine's main.cpp includes it
  // with the plain readers).
  std::shared_ptr<const link::LinkErrorT> error_;
};

// ---------------------------------------------------------------------------
// Owner link: one request per connection.
// ---------------------------------------------------------------------------

/// The private run root of one owner, pinned by (device, inode) at
/// construction, with the checks of `manyforge_headless_api/private_transport.py`:
/// an absolute, canonical, same-user directory (owner rwx, not group/other
/// writable) whose identity never changes, and socket leaves that are exactly
/// one same-user socket of mode 0600 with one link. Every use re-opens the
/// directory and re-checks it; nothing is held open between uses.
class PinnedRunRoot {
 public:
  /// Throws GatewayError(`unavailable_code`) when the root is absent or unsafe.
  explicit PinnedRunRoot(
      std::filesystem::path path,
      std::string unavailable_code = "execution_owner_unavailable");
  [[nodiscard]] const std::filesystem::path &path() const noexcept {
    return path_;
  }
  /// Connects a SEQPACKET socket (close-on-exec, blocking) to `leaf`, reached
  /// through /proc/self/fd/<dirfd>/<leaf> of the re-checked directory, and
  /// checks that the peer runs as this user (SO_PEERCRED). Only the connect is
  /// limited, by `connect_limit`. `receive_buffer_bytes` > 0 sets SO_RCVBUF
  /// before the connect. Returns the connected descriptor (the caller closes
  /// it). Throws GatewayError(`unavailable_code`) on any failure.
  [[nodiscard]] int Connect(std::string_view leaf,
                            std::chrono::milliseconds connect_limit,
                            int receive_buffer_bytes = 0) const;

 private:
  std::filesystem::path path_;
  std::string unavailable_code_;
  std::uint64_t device_{0};
  std::uint64_t inode_{0};
};

/// Which owner protocol an exchange speaks (bounds, error codes).
enum class OwnerProtocol {
  kExecutionHost,  ///< manyforge.execution_command.v5
  kManager,        ///< manyforge.manager_command.v6 / _response.v3
};

inline constexpr std::string_view kExecutionCommandApiVersion =
    "manyforge.execution_command.v5";
/// The host's reply version for every command except cell admission.
inline constexpr std::string_view kExecutionResponseApiVersion =
    "manyforge.execution_command_response.v8";
/// The host's reply version for the cell-admission commands (the host's
/// cell-admission codec answers them).
inline constexpr std::string_view kCellAdmissionResponseApiVersion =
    "manyforge.execution_command_response.v5";
inline constexpr std::string_view kManagerCommandApiVersion =
    "manyforge.manager_command.v6";
inline constexpr std::string_view kManagerResponseApiVersion =
    "manyforge.manager_command_response.v3";
inline constexpr std::size_t kMaximumExecutionPacketBytes = 1024U * 1024U;
inline constexpr std::size_t kMaximumExecutionResponseBytes =
    4U * 1024U * 1024U;
inline constexpr std::size_t kMaximumManagerPacketBytes =
    128U * 1024U + 4U * 1024U;
/// The Manager's one reply bound, for every command: the largest logical
/// scene snapshot (384 KiB, `scene::kMaximumLogicalSceneSnapshotBytes`) plus
/// 16 KiB of envelope (`kMaximumResponseBytes` of manager_daemon.cpp). No
/// command's reply has a smaller bound the Manager keeps: refusals carry
/// owner messages and details, and a reply over it is replaced by the
/// Manager's own `manager_command_response_oversized` refusal.
inline constexpr std::size_t kMaximumManagerResponseBytes =
    384U * 1024U + 16U * 1024U;
/// The largest Manager reply message (industrial execution S1.10, E5): P2's
/// and P4's bound (O24), which is also the canonical JSON ceiling every
/// reader parses within (`content_identity::kMaximumCanonicalJsonBytes`,
/// spec 210 v1: 16 MiB) and the largest stored Program artifact
/// (deployment `kMaxArtifactEncodedBytes`). A reply over
/// kMaximumManagerResponseBytes (one packet) goes as several marked packets
/// (`manyforge_private_stream/packet_framing.hpp`); a smaller reply is one
/// last-marked packet. An applied selection carries the Program, its binding
/// and their derived facts, so a valid selection can exceed this bound while
/// each artifact is within it (reported for decision, S1.10).
/// = content_identity::kMaximumArtifactMessageBytes: the largest artifact
/// (16 MiB) plus a 64 KiB envelope, so an artifact read is never refused
/// for its envelope (E5).
inline constexpr std::size_t kMaximumManagerMessageBytes =
    content_identity::kMaximumArtifactMessageBytes;
inline constexpr std::string_view kManagerSocketFile = "manager-command.sock";

/// The execution host's request frame (OD-470 (b), (s), (j)): `command`,
/// today's JSON form {"api_version": kExecutionCommandApiVersion, "command",
/// ...members}, as one ExecutionCommand (MFXC) through the schema's generated
/// reader (strict: an unknown or missing member, a wrong type or a value over
/// a schema capacity is refused), with the link's `schema_version`. Throws
/// GatewayError execution_command_invalid (another api_version, a value the
/// schema refuses) or execution_command_oversized (over
/// kMaximumExecutionPacketBytes); nothing is sent then.
[[nodiscard]] std::string EncodeExecutionCommand(CanonicalValue command);

/// One execution host reply packet (ExecutionReply, MFXR) as today's JSON
/// form (OD-470 (br)): verified against the schema (identifier, bounds),
/// its `schema_version` checked (C22) and left out of the JSON, the rest
/// written by the schema's generated writer ({api_version, ok, command and
/// the reply's members} or {api_version, ok:false, error, ...}). Throws
/// GatewayError execution_command_response_invalid (not a verified frame of
/// the schema) or link_schema_version_mismatch (another schema version).
[[nodiscard]] CanonicalValue DecodeExecutionReply(std::string_view frame);

/// Encodes `command` (the host's: EncodeExecutionCommand; the Manager's:
/// canonically), sends it on `leaf`, waits for the one reply (with no time
/// limit, or with `limit` on the connect, the send and the receive each, the
/// former socket timeout of the pose sources' Manager client; a readable
/// `stop_fd` ends a host reply's wait with the typed `application_stopping`,
/// V-M2) and returns it after the envelope checks (the host's:
/// DecodeExecutionReply; the Manager's: canonical bytes, object root, boolean
/// `ok`; both: `response_version`). Throws GatewayError with the protocol's
/// existing codes:
///   host:    execution_command_invalid, execution_command_oversized,
///            execution_command_transport_failure,
///            execution_owner_unavailable, execution_command_response_invalid,
///            link_schema_version_mismatch
///   manager: manager_command_invalid, manager_command_oversized,
///            manager_command_transport_failure,
///            manager_command_unavailable, manager_command_response_invalid
[[nodiscard]] CanonicalValue Exchange(const PinnedRunRoot &root,
                                      std::string_view leaf,
                                      OwnerProtocol protocol,
                                      std::string_view response_version,
                                      CanonicalValue command,
                                      std::chrono::milliseconds connect_limit,
                                      std::optional<std::chrono::milliseconds>
                                          limit = std::nullopt,
                                      int stop_fd = -1);

// ---------------------------------------------------------------------------
// Callers and attribution.
// ---------------------------------------------------------------------------

/// Which caller a gateway instance serves; it decides the wire attribution.
/// The Program runner is `kInternal`; Headless is `kHttp` (and `kInternal`
/// for its own Halt on a full disk).
enum class AttributionTransport { kHttp, kInternal };

// ---------------------------------------------------------------------------
// The command tables: one entry per wire command.
// ---------------------------------------------------------------------------

/// Where a host command goes: one of the host's lane sockets, or the
/// process's urgent-control link (OD-541: Stops and the speed override).
enum class HostLane { kCommand, kObservation, kComponent, kUrgent };

/// The lane socket's leaf; `kUrgent` has none (empty).
[[nodiscard]] std::string_view HostLaneSocketFile(HostLane lane) noexcept;

enum class Attribution {
  kNone,           ///< the command carries no attribution member
  kCaller,         ///< from the gateway's transport and the caller's principal
  kInternalOnly,   ///< internal transport only; refused on an HTTP gateway
  kFixedInternal,  ///< always {internal, unverified, null} (Mock input)
};

struct HostCommandSpec {
  std::string_view name;  ///< wire `command` and Python method name
  HostLane lane;
  Attribution attribution;
  /// A successful reply must name this command in its `command` member
  /// (the check the Python clients made for this command).
  bool reply_names_command;
  /// The reply version the host answers this command with.
  std::string_view response_version{kExecutionResponseApiVersion};
};

struct ManagerCommandSpec {
  std::string_view name;  ///< wire `command` and Python method name
};

/// Every execution host request/reply command the runner or Headless sends.
[[nodiscard]] const std::vector<HostCommandSpec> &HostCommands();
/// Every Manager command the runner, Headless or the pose publisher sends,
/// except `scene_commit` (Gateway::SceneCommit).
[[nodiscard]] const std::vector<ManagerCommandSpec> &ManagerCommands();
[[nodiscard]] const HostCommandSpec *FindHostCommand(std::string_view name);
[[nodiscard]] const ManagerCommandSpec *FindManagerCommand(
    std::string_view name);

struct GatewayConfig {
  std::optional<std::filesystem::path> execution_run_root;
  std::optional<std::filesystem::path> manager_run_root;
  AttributionTransport attribution{AttributionTransport::kInternal};
  std::chrono::milliseconds connect_limit{10000};
  /// When set, the wait for a host reply also ends once this descriptor is
  /// readable (the Manager's application stop, V-M2): `application_stopping`.
  /// Polled, never read.
  int stop_fd{-1};
  /// The process's one urgent-control link (OD-541), shared by its gateways;
  /// a `kUrgent` command without it is refused `execution_owner_unavailable`
  /// (reason `urgent_link_not_configured`).
  std::shared_ptr<UrgentLink> urgent{};
};

/// The one client. Thread-safe and lock-free: it keeps no per-call state;
/// each call opens its own connection, except the urgent commands, which go
/// on the configured urgent link (gateway_urgent_link.hpp).
class Gateway {
 public:
  /// Pins the configured run roots (GatewayError execution_owner_unavailable
  /// / manager_command_unavailable when one is unsafe or absent).
  explicit Gateway(GatewayConfig config);
  ~Gateway();
  Gateway(const Gateway &) = delete;
  Gateway &operator=(const Gateway &) = delete;

  /// One host command: builds {api_version, command, attribution?, ...members}
  /// and returns the host's reply (ok true or false). `principal_id` is only
  /// valid for a `kCaller` command on an HTTP gateway, as are `transport`
  /// (http, ws or mcp; http when absent) and `client_address`, the request's
  /// own as its edge stamped them.
  [[nodiscard]] CanonicalValue Host(
      std::string_view command, CanonicalValue::Object members,
      std::optional<std::string> principal_id = {},
      std::optional<std::string> transport = {},
      std::optional<std::string> client_address = {}) const;

  /// One Manager command: {api_version, command, ...members}; returns the
  /// Manager's reply (ok true or false). Without `limit` only the connect is
  /// limited; with it the connect, the send and the receive each end within
  /// `limit` (manager_command_unavailable), for a caller whose only detector
  /// of a silent Manager it is (the pose sources, OD-214 (2)).
  [[nodiscard]] CanonicalValue Manager(
      std::string_view command, CanonicalValue::Object members,
      std::optional<std::chrono::milliseconds> limit = std::nullopt) const;

  /// The scene commit (`scene_commit`): today's cross-field rules of
  /// `HAPI/service.py` scene_commit (program node evidence, expected
  /// admission generation, Reset authorization), the wire body of
  /// `manager._transaction_body` plus the caller's attribution in the form
  /// `manager.commit_scene_transaction` sent (the request's `transport`, http
  /// when it names none, and `client_address`; an internal gateway has no
  /// principal), the exchange.
  /// `request_id` and `transport`: the request that asked for it, carried in
  /// its `request_context` for History's caller (OD-400); any the body names
  /// are replaced.
  /// Returns the Manager's reply (ok true or false) unchanged.
  [[nodiscard]] CanonicalValue SceneCommit(
      CanonicalValue::Object transaction,
      std::optional<std::string> principal_id = {},
      std::optional<std::string> request_id = {},
      std::optional<std::string> transport = {},
      std::optional<std::string> client_address = {}) const;

  [[nodiscard]] const GatewayConfig &config() const noexcept { return config_; }

 private:
  /// One urgent command on the urgent link: encoded, sent, its acceptance
  /// decoded with the envelope checks of Exchange.
  [[nodiscard]] CanonicalValue Urgent(const HostCommandSpec &spec,
                                      CanonicalValue request) const;

  /// `stop_program_selection`: the Stop on the urgent link, then its full
  /// result on the ordinary lane (see the definition).
  [[nodiscard]] CanonicalValue SelectionStop(const HostCommandSpec &spec,
                                             CanonicalValue request) const;

  GatewayConfig config_;
  std::unique_ptr<PinnedRunRoot> execution_root_;
  std::unique_ptr<PinnedRunRoot> manager_root_;
};

}  // namespace manyforge::headless::gateway
