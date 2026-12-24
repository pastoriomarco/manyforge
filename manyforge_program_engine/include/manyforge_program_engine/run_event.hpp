#pragma once

// What reaches a run (model §2.2, "What wakes a run"): an answer to one of
// its requests, a pushed fact, a closed link, a command, a deadline. Events
// are delivered in the order they arrived (ordering R1 to R3 of contract §4
// hold per connection, and the engine keeps them).
//
// Typed inside (C5, OD-470 (b)): a link frame is the verified FlatBuffers
// root its port read (engine_link::Verify), read zero-copy. It lives in the
// port's read buffer for the arrival turn only: a reader copies what it keeps
// (a leaf's latched state, DESIGN-042-typed-judge.md; a kept subject's
// KeptFact) and never holds the view past the turn.

#include "manyforge_program_engine/operator_command.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/p1_generated.h>
#include <manyforge_link_schema/l2_link_generated.h>
#include <manyforge_link_schema/l3_link_generated.h>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// The wire link of an engine link (engine_link.hpp `Link`).
[[nodiscard]] constexpr engine_link::Link WireLink(const LinkId link) noexcept {
  switch (link) {
    case LinkId::kExecutionHost:
      return engine_link::Link::kL1;
    case LinkId::kManager:
      return engine_link::Link::kL2;
    case LinkId::kModelReceiver:
      break;
  }
  return engine_link::Link::kL3;
}

/// One request the engine sent: its link and the link's request id.
struct RequestRef {
  LinkId link{LinkId::kExecutionHost};
  std::uint64_t request_id{};
  friend auto operator<=>(const RequestRef &, const RequestRef &) = default;
  friend bool operator==(const RequestRef &, const RequestRef &) = default;
};

/// A receiver frame after the hello (`accepted`, `result` or `fact`), as its
/// port read it: verified views into the port's read buffer, valid for the
/// arrival turn only (until EventLoop::Arrive returns). Trivially copyable;
/// copying it copies the views, never the frame. Nothing keeps it past the
/// turn.
/// OD-510 (2): the link rule a receiver frame breaks (EventLoop::Admit),
/// typed (C19): the frame's part (a static name) and the problem; the link
/// then closes as the peer's violation (`link_rule_broken`). No allocation.
/// The request's id is not carried (OD-521, D-E4): the receiver's own log
/// has it.
struct LinkBreach {
  std::string_view path;
  link::ProblemKind problem{};
  friend bool operator==(const LinkBreach &, const LinkBreach &) = default;
};

class LinkFrame {
 public:
  enum class Kind : std::uint8_t { kAccepted, kResult, kFact };

  /// The frame a verified message carries; nullopt for a hello, a request,
  /// an error frame or a run-capacity notice (no receiver answer).
  [[nodiscard]] static std::optional<LinkFrame> Of(LinkId link, std::string_view verified) noexcept;

  [[nodiscard]] LinkId link() const noexcept { return link_; }
  [[nodiscard]] Kind kind() const noexcept { return kind_; }
  [[nodiscard]] bool is_accepted() const noexcept { return kind_ == Kind::kAccepted; }
  [[nodiscard]] bool is_result() const noexcept { return kind_ == Kind::kResult; }
  [[nodiscard]] bool is_fact() const noexcept { return kind_ == Kind::kFact; }
  /// The whole verified message (to keep a value: KeptFact).
  [[nodiscard]] std::string_view message() const noexcept { return message_; }

  // The frame table of its link and kind; null otherwise.
  [[nodiscard]] const link::L1AcceptedFrame *l1_accepted() const noexcept;
  [[nodiscard]] const link::L1ResultFrame *l1_result() const noexcept;
  [[nodiscard]] const link::L1FactFrame *l1_fact() const noexcept;
  [[nodiscard]] const link::L2ResultFrame *l2_result() const noexcept;
  [[nodiscard]] const link::L2FactFrame *l2_fact() const noexcept;
  [[nodiscard]] const link::L3ResultFrame *l3_result() const noexcept;

  /// A result's refusal (its `error`, any link); null for a result with a
  /// value and for an `accepted` or a fact.
  [[nodiscard]] const link::LinkError *refusal() const noexcept;
  /// The request it answers (`accepted`, `result`), or the request a fact's
  /// subject names (`request_id`: watch_matched, operation_assessment, job);
  /// nullopt for any other fact.
  [[nodiscard]] std::optional<std::uint64_t> request_id() const noexcept;
  /// The run a fact's subject names (F3 run_scope, a run's
  /// value_source_ready); nullopt otherwise.
  [[nodiscard]] std::optional<RunId> run_id() const noexcept;
  /// An L1 fact's kind; NONE for anything else (L2's F17 is `l2_fact`).
  [[nodiscard]] link::L1Fact l1_fact_type() const noexcept;

 private:
  LinkFrame(const LinkId link, const Kind kind, const void *frame, const std::string_view message) noexcept
      : link_(link), kind_(kind), frame_(frame), message_(message) {}

  LinkId link_;
  Kind kind_;
  /// The `accepted` / `result` / `fact` frame table of its link.
  const void *frame_;
  std::string_view message_;
};

/// The current value of a kept subject (N4; a run's F3): a copy of the
/// verified message that carried it (its fact frame, or the `current_facts`
/// result, OD-470 (bg) 111) and its value table inside that copy. Replacing
/// the value reuses the storage (it grows only for a larger message than any
/// before: see the hand-back, subject value storage).
class KeptFact {
 public:
  /// Keeps `value` (a table inside `message`, the verified message being
  /// read) with its union type `type` (SystemValueValue; 0 for a plain
  /// table).
  void Keep(std::string_view message, const void *value, std::uint8_t type = 0U);
  void Clear() noexcept { present_ = false; }
  [[nodiscard]] bool present() const noexcept { return present_; }
  /// The value's union type (SystemValueValue), 0 for a plain table.
  [[nodiscard]] std::uint8_t type() const noexcept { return type_; }
  /// The value as `Value` (the table its subject's fact carries: CellValue,
  /// GripperStatusValue, RuleStateValue, ActiveTcpValue / GraspLostValue by
  /// `type()`, ResetPositionCapabilityValue, ValueSourceReadyValue,
  /// RunScopeValue, SceneRevisionValue); null when absent.
  template <class Value>
  [[nodiscard]] const Value *as() const noexcept {
    return present_ ? reinterpret_cast<const Value *>(bytes_.data() + offset_) : nullptr;
  }

 private:
  std::vector<std::uint8_t> bytes_;
  std::size_t offset_{0U};
  std::uint8_t type_{0U};
  bool present_{false};
};

/// A link closed (OD-405): a component fault. Every run gets it; every
/// request of the link without its result has outcome `unknown`
/// (`closed->code`) and is never re-sent. The peer's (or this side's) error
/// frame, when there was one, is `closed->error_frame`; read its error with
/// `error()`.
struct LinkLost {
  LinkId link{LinkId::kExecutionHost};
  std::shared_ptr<const engine_link::LinkClosed> closed;

  /// The error frame's typed error; null when the link closed without one.
  [[nodiscard]] const link::LinkError *error() const noexcept {
    return closed == nullptr || closed->error_frame.empty()
               ? nullptr
               : engine_link::ErrorOf(WireLink(link), closed->error_frame);
  }
};

/// The link's typed error (OD-517 E-5): its connection-lost code with the
/// close cause as reason; the peer's error frame, when it sent one, as cause.
[[nodiscard]] TypedError LinkClosedError(const LinkLost &lost);

/// The node a command or a request addresses: its attempt.
struct NodeAddress {
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  friend bool operator==(const NodeAddress &, const NodeAddress &) = default;
};

/// A command for a run, from the Program command socket P1 (S2.5) through
/// the run owner (S2.4): answered at acceptance there, applied by the run at
/// the start of its next round (RB-02). `node` addresses one node attempt (an
/// operator's answer to a question); null for the run itself.
struct Command {
  RunId program_run_id{};
  std::optional<NodeAddress> node;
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
  /// The P1 command (p1.fbs P1Command; F5: dispatched by this tag; its
  /// name, link::EnumNameP1Command, only in records and refusal texts).
  link::P1Command kind{link::P1Command::NONE};
  /// The operator command's request key (R3: a resent key gets its kept row
  /// or its refusal back).
  std::optional<std::string> request_key;
  std::optional<RunId> program_run_id;
  /// Its members, typed (OD-470 (bj) 130; operator_command.hpp).
  OperatorRequest request;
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

}  // namespace manyforge::program_engine
