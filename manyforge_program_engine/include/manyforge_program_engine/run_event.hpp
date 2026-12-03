#pragma once

// What reaches a run (model §2.2, "What wakes a run"): an answer to one of
// its requests, a pushed fact, a closed link, a command, a deadline. Events
// are delivered in the order they arrived (ordering R1 to R3 of contract §4
// hold per connection, and the engine keeps them).

#include "manyforge_program_engine/types.hpp"

#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <compare>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace manyforge::program_engine {

/// One request the engine sent: its link and the link's request id.
struct RequestRef {
  LinkId link{LinkId::kExecutionHost};
  std::uint64_t request_id{};
  friend auto operator<=>(const RequestRef &, const RequestRef &) = default;
  friend bool operator==(const RequestRef &, const RequestRef &) = default;
};

/// A receiver frame after the hello: `accepted`, `result` or `fact`.
using ReceiverAnswer = std::variant<engine_link::Accepted, engine_link::Result,
                                    engine_link::Fact>;

struct LinkFrame {
  LinkId link{LinkId::kExecutionHost};
  ReceiverAnswer frame;
};

/// A link closed (OD-405): a component fault. Every run gets it; every
/// request of the link without its result has outcome `unknown`
/// (`closed->code`) and is never re-sent.
struct LinkLost {
  LinkId link{LinkId::kExecutionHost};
  std::shared_ptr<const engine_link::LinkClosed> closed;
};

/// A command for a run, from the Program command socket P1 (S2.5) through
/// the run owner (S2.4): answered at acceptance there, applied by the run at
/// the start of its next tick (RB-02). `node` addresses one node attempt (an
/// operator's answer to a question); null for the run itself.
struct Command {
  RunId program_run_id{};
  std::optional<engine_link::NodeAddress> node;
  std::string name;
  CanonicalValue::Object members;
};

/// An operator command from the Program command socket P1, in the Manager's
/// order (S2.4, S2.5): taken by the cycle owner on the loop, which answers it
/// at acceptance through `reply_id` (OD-214) and applies it (NM-3: every
/// command is taken on arrival; no intake bound).
struct OperatorCommand {
  /// The P1 server's reply slot for this request (S2.5).
  std::uint64_t reply_id{};
  /// `start_run`, `reset_cycle`, `resume_motion`, `start_motion`,
  /// `resume_halt`, `apply_recovery_action`, `stage_manual_result`,
  /// `answer_operator_question`, `write_runtime_blackboard`, ...
  std::string kind;
  /// The operator command's request key (R3: a resent key gets its kept row
  /// or its refusal back).
  std::optional<std::string> request_key;
  std::optional<RunId> program_run_id;
  CanonicalValue::Object members;
};

/// A deadline the node declared, reached on the Program clock.
struct DeadlineReached {
  Nanoseconds program_time{};
};

/// A wait on a Program value, evaluated where the value is written (D8,
/// S2.2 ValueStore::Watch), was met: kept, and pushed once to its node.
/// `failure` is set when the watched key could not be read (a computed key
/// whose formula failed, or the node's condition refused the value).
struct ValueMet {
  std::uint64_t watch_id{};
  std::optional<CanonicalValue> value;
  std::optional<TypedError> failure;
};

using RunEvent =
    std::variant<LinkFrame, LinkLost, Command, DeadlineReached, ValueMet>;

/// The `request_id` a frame names: an answer's, or a fact's subject member
/// `request_id` (F1, F4, F9 to F16). Nullopt for any other fact.
// TODO(S1.6): the subject members of each fact are fixed with the host's
// link writer; `request_id` and `program_run_id` are the contract's names.
[[nodiscard]] std::optional<std::uint64_t> NamedRequestId(
    const ReceiverAnswer &frame);
/// A fact's subject member `program_run_id` (F3); nullopt otherwise.
[[nodiscard]] std::optional<RunId> NamedRunId(const engine_link::Fact &fact);

}  // namespace manyforge::program_engine
