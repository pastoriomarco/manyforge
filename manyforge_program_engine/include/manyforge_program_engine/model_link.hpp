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
// - Connected: requests go on the EngineLinkPort as on L1 and L2. A broken
//   link is the engine's LinkLost (OD-405: a component fault, every request
//   without a result `unknown` with `model_receiver_connection_lost`, never
//   re-sent) and is never reopened.
// - Before any connect, a request is refused `model_receiver_connection_lost`
//   (no model node runs without a run start that connected).
//
// Event loop thread only (Send and ConnectFor); Close at shutdown.

#include "manyforge_program_engine/engine_inbox.hpp"
#include "manyforge_program_engine/engine_link_port.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/types.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace manyforge::program_engine {

/// Whether the Program (`applied_selection`'s `program` root) has a model
/// node anywhere in its tree.
[[nodiscard]] bool ProgramHasModelNodes(const CanonicalValue::Object &applied);

class ModelLinkPort final : public RequestSender {
 public:
  /// `connect`: one connect to `model-receiver.sock` (main:
  /// `PinnedRunRoot(manager_run_root).Connect(kModelReceiverSocketName,
  /// connect_limit)`); returns the connected descriptor or throws.
  ModelLinkPort(std::function<int()> connect, std::string application_start_id,
                EngineInbox &inbox);
  ~ModelLinkPort() override;
  ModelLinkPort(const ModelLinkPort &) = delete;
  ModelLinkPort &operator=(const ModelLinkPort &) = delete;

  /// At a run start (after Describe): connects once if `applied`'s Program
  /// has a model node and no link was made yet. A refusal refuses the run
  /// start.
  [[nodiscard]] std::optional<TypedError> ConnectFor(const CanonicalValue::Object &applied);

  [[nodiscard]] std::variant<std::uint64_t, engine_link::LinkError> Send(
      engine_link::Request request) override;

  [[nodiscard]] bool connected() const noexcept { return port_ != nullptr; }

  /// Ends the link (if made) and joins its threads. Not from a handler.
  void Close() noexcept;

 private:
  std::function<int()> connect_;
  std::string application_start_id_;
  EngineInbox &inbox_;
  std::unique_ptr<EngineLinkPort> port_;
};

}  // namespace manyforge::program_engine
