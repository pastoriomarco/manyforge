#pragma once

// One schema table copied whole (the generated `link::Copy`) into storage
// reserved once at run open (C2, C3), and the reservations of the operation
// rows a run keeps (OD-511, OD-507 (P3)): a motion's or gripper's submit
// result and its F4 `operation_assessment` rows, sized from the run's
// RuntimeCapacities by the schema's generated maxima (C16).

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <array>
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
/// maximum at the run's capacities, so every row a host sends within its
/// declared capacities fits, and one past them is refused at the link
/// (OD-510 (2), EventLoop::Admit).
namespace operation_rows {
/// An F4 `OperationAssessmentValue`.
[[nodiscard]] inline std::size_t AssessmentBytes(const link::catalog::RuntimeCapacities &c) noexcept {
  return link::catalog::OperationAssessmentValueMaxWireBytes(c) + link::Encoder::kFinishOverhead;
}
/// A robot's or servo gripper's `SubmitResult`.
[[nodiscard]] inline std::size_t SubmitBytes(const link::catalog::RuntimeCapacities &c) noexcept {
  return link::catalog::SubmitResultMaxWireBytes(c) + link::Encoder::kFinishOverhead;
}
/// A pneumatic gripper's `GripperCommandResult` (a constant: its LinkError's
/// details are lean, OD-547).
[[nodiscard]] constexpr std::size_t GripperCommandBytes() noexcept {
  return link::catalog::kGripperCommandResultMaxWireBytes + link::Encoder::kFinishOverhead;
}
/// The most offsets pending at once while copying either: the generated
/// Copy pushes one per element of the vector it is building, so the vectors
/// open along one nesting path (participants, then one participant's
/// resources, rule-input or read-key lists, a stop pose's joints, or an
/// error's at most 64 details entries) bound it; 64 more for the deepest
/// error arm's own lists.
[[nodiscard]] inline std::size_t Offsets(const link::catalog::RuntimeCapacities &c) noexcept {
  return c.participants + c.participant_resources + c.rule_inputs + c.rule_read_keys + c.target_joints + 128U;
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

  void Reserve(const link::catalog::RuntimeCapacities &capacities) {
    const std::size_t row = operation_rows::AssessmentBytes(capacities);
    const std::size_t offsets = operation_rows::Offsets(capacities);
    assessment.Reserve(row, offsets);
    hold_assessment.Reserve(row, offsets);
    submit_result.Reserve(operation_rows::SubmitBytes(capacities), offsets);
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
        result.value_as_robot_submit() != nullptr ? result.value_as_robot_submit() : result.value_as_gripper_submit();
    if (submit == nullptr || !submit_result.SetCopy(*submit))
      submit_result.Clear();
    if (const auto *command = result.value_as_gripper_gripper_command(); command == nullptr || !command_result.SetCopy(*command))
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

  void Reserve(const link::catalog::RuntimeCapacities &capacities) {
    const std::size_t row = operation_rows::AssessmentBytes(capacities);
    const std::size_t offsets = operation_rows::Offsets(capacities);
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
