#pragma once

// L3, the engine's link to the model receiver (slice S2.6; contract §1;
// OD-416 D1, OD-405). The receiver starts after the baseline (role `model`),
// later than the engine, so the engine does not connect at its own start: it
// connects at the first run start whose Program has a model node
// (`assistant.*`) and keeps that one connection for the application start.
//
// - Unreachable then: that run start is refused typed
//   (`model_receiver_unavailable`). No timer and no retry loop: only the
//   connect itself is limited (the existing connect limit, which the caller's
//   `connect` applies); a later run start with model nodes connects again.
// - Connected: the link joins the loop's epoll set and requests go on the
//   EngineLinkPort as on L1 and L2 (OD-470 (aw) N1: read by the loop; whether
//   L3 needs its own reader waits on the measurement of its frame sizes). A broken
//   link is the engine's LinkLost (OD-405: a component fault, every request
//   without a result `unknown` with `model_receiver_connection_lost`, never
//   re-sent) and is never reopened.
// - Before any connect, a request is refused `model_receiver_connection_lost`
//   (no model node runs without a run start that connected).
//
// Event loop thread only (Send and ConnectFor); Close at shutdown.

#include "manyforge_program_engine/engine_link_port.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/l2_generated.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace manyforge::program_engine {

class AppliedProgram;  // applied_reads.hpp

/// Whether the Program has a model node (an `assistant.*` kind) anywhere in
/// its tree.
[[nodiscard]] bool ProgramHasModelNodes(const link::ProgramDocument &program);

class ModelLinkPort final : public RequestSender {
 public:
  /// `connect`: one connect to `model-receiver.sock` (main:
  /// `PinnedRunRoot(manager_run_root).Connect(kModelReceiverSocketName,
  /// connect_limit)`); the connected descriptor, or the gateway's typed error
  /// when the connect was refused (main converts its `GatewayError`).
  ModelLinkPort(std::function<std::variant<int, TypedError>()> connect, std::string application_start_id,
                EventLoop &loop);
  ~ModelLinkPort() override;
  ModelLinkPort(const ModelLinkPort &) = delete;
  ModelLinkPort &operator=(const ModelLinkPort &) = delete;

  /// At a run start (after Describe): connects once if `applied`'s Program
  /// has a model node and no link was made yet. A refusal refuses the run
  /// start.
  [[nodiscard]] std::optional<TypedError> ConnectFor(const AppliedProgram &applied);

  [[nodiscard]] std::variant<std::uint64_t, TypedError> Send(const OutgoingRequest &request,
                                                             std::optional<RunId> run,
                                                             const link::NodeAddressIn *node) override;
  /// Before the link is made there is nothing to tell; once made, the loop
  /// tells it each open run's room (AttachLink at the connect).
  void SendRunCapacity(RunId run, std::uint32_t routes, bool closed) override;

  [[nodiscard]] bool connected() const noexcept { return port_ != nullptr; }

  /// Ends the link (if made), at shutdown.
  void Close() noexcept;

 private:
  std::function<std::variant<int, TypedError>()> connect_;
  std::string application_start_id_;
  EventLoop &loop_;
  std::unique_ptr<EngineLinkPort> port_;
};

}  // namespace manyforge::program_engine
