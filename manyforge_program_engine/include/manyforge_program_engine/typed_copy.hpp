#pragma once

// One schema table copied whole (the generated `link::Copy`) into storage
// reserved once at run open (C2, C3), and the reservations of the operation
// rows a run keeps (OD-511, OD-507 (P3)): a motion's or gripper's submit
// result and its F4 `operation_assessment` rows, sized from the run's
// RuntimeCapacities and each node's own bound by the schema's generated
// maxima (C16).

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <string_view>
#include <memory>
#include <span>
#include <utility>

namespace manyforge::program_engine {

/// One schema table `T`, encoded into storage reserved once (Reserve, at run
/// open) and read typed until it is set again or cleared. Setting it
/// allocates nothing; moving or swapping it moves the storage.
template <class T>
class TypedCopy {
 public:
  /// At run open (allocates): `bytes` the encoded maximum, `offsets` the
  /// most offsets pending at once while encoding.
  void Reserve(const std::size_t bytes, const std::size_t offsets) {
    encoder_ = std::make_unique<link::Encoder>(bytes, offsets, true);
    root_ = nullptr;
    bytes_ = {};
  }
  [[nodiscard]] bool reserved() const noexcept { return encoder_ != nullptr; }
  /// Encodes `write(encoder)`'s root; false (and empty) when it does not fit
  /// the reserved storage.
  template <class Write>
  [[nodiscard]] bool Set(Write &&write) {
    root_ = nullptr;
    bytes_ = {};
    if (encoder_ == nullptr)
      return false;
    encoder_->Begin();
    const flatbuffers::Offset<T> root = std::forward<Write>(write)(*encoder_);
    if (encoder_->failed() || root.IsNull())
      return false;
    const auto bytes = encoder_->Finish(root, nullptr);
    if (bytes.empty())
      return false;
    root_ = flatbuffers::GetRoot<T>(bytes.data());
    bytes_ = bytes;
    return true;
  }
  /// `in` copied whole (the generated Copy); false when it does not fit.
  [[nodiscard]] bool SetCopy(const T &in) {
    return Set([&in](link::Encoder &encoder) { return link::Copy(encoder, in); });
  }
  /// Why the last Set refused (kNone when it was set, or nothing is reserved).
  [[nodiscard]] link::EncodeError error() const noexcept {
    return encoder_ != nullptr ? encoder_->error() : link::EncodeError::kNone;
  }
  void Clear() noexcept {
    root_ = nullptr;
    bytes_ = {};
  }
  /// The table; null when none is set.
  [[nodiscard]] const T *get() const noexcept { return root_; }
  /// The encoded message holding it (empty when none is set).
  [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept { return bytes_; }

 private:
  std::unique_ptr<link::Encoder> encoder_;
  const T *root_{nullptr};
  std::span<const std::uint8_t> bytes_;
};

/// The reservations of the operation rows (OD-511): each the generated
/// maximum at the run's capacities narrowed to its node's own bound
/// (RowBound), so every row a host sends for the node within them fits, and
/// one past them is refused at the link (OD-510 (2), EventLoop::Admit).
namespace operation_rows {
/// What one node's own operation can put in its rows, past the run's
/// capacities (each member at most the run's).
struct RowBound {
  /// The operation's participants (OperationState.participants,
  /// recovery_participants): one. Core admits an operation intent of
  /// exactly one participant (operation_intent.cpp validate_operation_intent),
  /// the Kernel stages the operation with that one participant
  /// (resource_addressed_kernel_operations.cpp staging, :1060-1099) and its
  /// recovery projection has one row per staged participant
  /// (resource_addressed_kernel_status.cpp operation_recovery_locked,
  /// :709-717); the engine sends one (node_actions.cpp OperationOf).
  std::size_t participants{1U};
  /// The node's interrupt rule, the operation's one captured rule (shared.fbs
  /// io_rule_outcomes; the host refuses caller scopes): its inputs (a trip's
  /// samples and cursors, the source losses) and the keys it reads (the
  /// trip's blackboard values, each at most a Program value text, the
  /// schema's fixed TextCapacity program_value, OD-642).
  std::size_t rule_inputs{0U};
  std::size_t rule_read_keys{0U};
  /// The most gap items an arm after the node carries (RunOwner::ArmedBound):
  /// its result's `sent` (at most the arm's effects) and `confirmed` (at
  /// most its confirm items), the SubmitResult vectors bounded by the
  /// `armed_items` capacity.
  std::size_t armed{0U};
  friend auto operator<=>(const RowBound &, const RowBound &) = default;
};
/// Each member the larger: a bound of rows that hold either node's.
[[nodiscard]] constexpr RowBound Widest(const RowBound &a, const RowBound &b) noexcept {
  return {std::max(a.participants, b.participants), std::max(a.rule_inputs, b.rule_inputs),
          std::max(a.rule_read_keys, b.rule_read_keys), std::max(a.armed, b.armed)};
}

namespace detail {
/// The run's capacities with the node's own counts.
[[nodiscard]] constexpr link::catalog::RuntimeCapacities Own(link::catalog::RuntimeCapacities c, const RowBound &b) {
  c.participants = b.participants;
  c.rule_inputs = b.rule_inputs;
  c.rule_read_keys = b.rule_read_keys;
  c.armed_items = b.armed;
  return c;
}

/// OD-642: the worst row a node can have, a compile-time constant. A node's
/// rule is one interrupt condition of at most 64 authored nodes
/// (program_io_condition_compiler.cpp kMaximumConditionNodes): at most 63
/// keys read, and at most 64 inputs (one per signal or rule-state key, plus
/// the Program-values source; RunOwner::RowBoundOf). One participant
/// (RowBound::participants); a participant's resources and a target's
/// joints at most the Kernel's resource slots (resource_slot_table.hpp
/// kMaxKernelResourceSlots, 4096). Every Program value text at most the
/// fixed TextCapacity program_value. No arm (a Submit's armed gap items
/// are a run term: `armed` times one confirmation, its list at
/// `program_value_list_items`, the Program setting).
inline constexpr std::size_t kMostRuleReadKeys = 63U;
inline constexpr std::size_t kMostRuleInputs = kMostRuleReadKeys + 1U;
inline constexpr std::size_t kMostParticipantResources = 4096U;
[[nodiscard]] constexpr link::catalog::RuntimeCapacities Worst() {
  link::catalog::RuntimeCapacities c{};
  c.participants = 1U;
  c.participant_resources = c.target_joints = kMostParticipantResources;
  c.rule_inputs = kMostRuleInputs;
  c.rule_read_keys = kMostRuleReadKeys;
  return c;
}
static_assert(link::catalog::OperationAssessmentValueMaxWireBytes(Worst()) + link::Encoder::kFinishOverhead <=
                  link::catalog::kL1FrameAnswerBytes,
              "OD-642: the worst F4 row fits the L1 answer frame");
static_assert(link::catalog::SubmitResultMaxWireBytes(Worst()) + link::Encoder::kFinishOverhead <=
                  link::catalog::kL1FrameAnswerBytes,
              "OD-642: the worst Submit row without an arm fits the L1 answer frame");
}  // namespace detail

/// A node's F4 `OperationAssessmentValue`.
[[nodiscard]] constexpr std::size_t AssessmentBytes(const link::catalog::RuntimeCapacities &c, const RowBound &b) {
  return link::catalog::OperationAssessmentValueMaxWireBytes(detail::Own(c, b)) + link::Encoder::kFinishOverhead;
}
/// A robot's or servo gripper's `SubmitResult` of a node.
[[nodiscard]] constexpr std::size_t SubmitBytes(const link::catalog::RuntimeCapacities &c, const RowBound &b) {
  return link::catalog::SubmitResultMaxWireBytes(detail::Own(c, b)) + link::Encoder::kFinishOverhead;
}
/// A pneumatic gripper's `GripperCommandResult` (a constant: its LinkError's
/// details are lean, OD-547).
[[nodiscard]] constexpr std::size_t GripperCommandBytes() noexcept {
  return link::catalog::kGripperCommandResultMaxWireBytes + link::Encoder::kFinishOverhead;
}
/// The most offsets pending at once while copying a node's row: the
/// generated Copy pushes one per element of the vector it is building, so
/// the vectors open along one nesting path (participants, then one
/// participant's resources, rule-input or read-key lists, a stop pose's
/// joints, or an error's at most 64 details entries) bound it; 64 more for
/// the deepest error arm's own lists.
[[nodiscard]] constexpr std::size_t Offsets(const link::catalog::RuntimeCapacities &c, const RowBound &b) noexcept {
  return b.participants + c.participant_resources + b.rule_inputs + b.rule_read_keys + c.target_joints + 128U;
}
/// Offsets for a node's `SubmitResult`: the operation's, plus its own
/// vectors: `triggers` (then a trigger's error), `sent` and `confirmed`
/// (`armed` each, one open at a time), and a confirmation's text list
/// (`program_value_list_items`; none without an arm).
[[nodiscard]] constexpr std::size_t SubmitOffsets(const link::catalog::RuntimeCapacities &c,
                                                  const RowBound &b) noexcept {
  return Offsets(c, b) + link::catalog::kCapacitySubmitResultTriggers + b.armed +
         (b.armed != 0U ? c.program_value_list_items : 0U);
}
}  // namespace operation_rows

/// OD-513 (14): the rows of a motion's or gripper's own request, kept once
/// in the run owner's store (reserved at run open, ReserveRows) and read by
/// the owner, the node's leaf and stop_outcome through RequestFacts views.
struct RequestRows {
  /// The request's latest F4 row.
  TypedCopy<link::OperationAssessmentValue> assessment;
  /// OD-491 option iii: the deciding row of the node's recorded hold (kept
  /// past the request, until the node's next attempt).
  TypedCopy<link::OperationAssessmentValue> hold_assessment;
  /// The request's result: its type (NONE: none yet) and, for a submit or a
  /// pneumatic command, its value.
  link::L1Result result_type{link::L1Result::NONE};
  TypedCopy<link::SubmitResult> submit_result;
  TypedCopy<link::GripperCommandResult> command_result;
  /// The message the result was kept from: whoever reads the arrival first
  /// (the owner, before its run's leaves) keeps it; the next reader of the
  /// same message finds it kept.
  const char *result_message{nullptr};

  /// `bound`: the node's own (operation_rows::RowBound).
  void Reserve(const link::catalog::RuntimeCapacities &capacities, const operation_rows::RowBound &bound) {
    const std::size_t row = operation_rows::AssessmentBytes(capacities, bound);
    const std::size_t offsets = operation_rows::Offsets(capacities, bound);
    assessment.Reserve(row, offsets);
    hold_assessment.Reserve(row, offsets);
    submit_result.Reserve(operation_rows::SubmitBytes(capacities, bound),
                          operation_rows::SubmitOffsets(capacities, bound));
    command_result.Reserve(operation_rows::GripperCommandBytes(), offsets);
  }
  /// A new request: no row, no result (the hold's row stays).
  void ClearRequest() noexcept {
    assessment.Clear();
    result_type = link::L1Result::NONE;
    submit_result.Clear();
    command_result.Clear();
    result_message = nullptr;
  }
  /// The result of `message` kept (once).
  void KeepResult(const std::string_view message, const link::L1ResultFrame &result) {
    if (result_message == message.data())
      return;
    result_message = message.data();
    result_type = result.value_type();
    const link::SubmitResult *submit =
        result.value_type() == link::L1Result::target_arm ? result.value_as_target_arm()
                                                        : result.value_as_target_submit();
    if (submit == nullptr || !submit_result.SetCopy(*submit))
      submit_result.Clear();
    if (const auto *command = result.value_as_target_gripper_command(); command == nullptr || !command_result.SetCopy(*command))
      command_result.Clear();
  }
};

/// OD-513 (14): the rows the pending leaf of one branch judged and has not
/// acted on yet (D4 b: one pending leaf per branch), in the same store: the
/// row judged before the result, after it, the two deciding rows, and the
/// row last acted on. Per branch, not per node: they live only through one
/// judge-to-act round of the branch's pending leaf.
struct JudgedRows {
  std::array<TypedCopy<link::OperationAssessmentValue>, 4> f4;
  TypedCopy<link::OperationAssessmentValue> acted;

  /// `bound`: the widest of the branch's motion and gripper nodes'
  /// (operation_rows::Widest), so each of their rows fits.
  void Reserve(const link::catalog::RuntimeCapacities &capacities, const operation_rows::RowBound &bound) {
    const std::size_t row = operation_rows::AssessmentBytes(capacities, bound);
    const std::size_t offsets = operation_rows::Offsets(capacities, bound);
    for (auto &each : f4)
      each.Reserve(row, offsets);
    acted.Reserve(row, offsets);
  }
  [[nodiscard]] bool reserved() const noexcept { return acted.reserved(); }
  void Clear() noexcept {
    for (auto &each : f4)
      each.Clear();
    acted.Clear();
  }
};

/// The run's operation-row store (OD-513 (14)): the run owner's.
class OperationRowStore {
 public:
  virtual ~OperationRowStore() = default;
  /// The rows of node `node_instance_id`'s request; null for a node that
  /// keeps none (not a motion or gripper kind).
  [[nodiscard]] virtual RequestRows *RequestRowsOf(std::string_view node_instance_id) = 0;
  /// Branch `branch`'s judged rows (the run's `branches`, ReserveJudged).
  [[nodiscard]] virtual JudgedRows &JudgedRowsOf(std::size_t branch) = 0;
  /// At run open (allocates): the run has `branches` branches.
  virtual void ReserveJudged(std::size_t branches) = 0;
  /// OD-511: node `node_instance_id`'s row bound: its request rows' and, the
  /// widest of a branch's, the branch's judged rows' reservation.
  [[nodiscard]] virtual operation_rows::RowBound RowBoundOf(std::string_view node_instance_id) const = 0;
};

/// The leaf latches' bounds (node_action_base.hpp), shared with the run
/// owner's admission copies (OD-510 (2)).
namespace latch_bounds {
[[nodiscard]] std::size_t RefusalFrameBytes() noexcept;
[[nodiscard]] std::size_t FrameResultBytes() noexcept;
/// A result's LinkError (a branch's result_error): a constant (OD-547).
[[nodiscard]] constexpr std::size_t ResultErrorBytes() noexcept {
  return link::catalog::kLinkErrorMaxWireBytes + link::Encoder::kFinishOverhead;
}
/// The most offsets pending at once while copying the publication frame's
/// result or a result's LinkError (their details members included).
inline constexpr std::size_t kErrorOffsets = 64U;
inline constexpr std::size_t kTerminalErrorBytes = 0U;
}  // namespace latch_bounds

}  // namespace manyforge::program_engine
