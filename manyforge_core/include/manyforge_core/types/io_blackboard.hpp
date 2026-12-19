#pragma once

#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/io_condition.hpp>
#include <memory>
#include <optional>
#include <string_view>

namespace manyforge::core {

/// Existing applied Program/Runner occurrence and Reset journal counter.
/// Run/claim provenance is absent between Runs; it is not source lifetime.
struct IoProgramBlackboardScopeDTO final {
  std::uint64_t cycle_generation;
  std::optional<CellAdmissionClaimGeneration> claim_generation;
  std::optional<ProgramRunNumber> program_run_id;
  ProgramBindingId program_binding_id;
  /// Existing actual Applied publication occurrence; zero is unqualified.
  ActiveBundlePublicationGeneration active_publication_generation{0U};
  friend bool operator==(const IoProgramBlackboardScopeDTO&,
                         const IoProgramBlackboardScopeDTO&) = default;
};

struct IoBlackboardKeyDescriptorDTO final {
  std::string name;
  IoConditionValueKind value_kind;
  friend bool operator==(const IoBlackboardKeyDescriptorDTO&,
                         const IoBlackboardKeyDescriptorDTO&) = default;
};

/// The value kind a Program key of `declared_type` has in a value source;
/// nullopt for a type no source carries (poses, records, lists).
[[nodiscard]] inline std::optional<IoConditionValueKind> DeclaredBlackboardValueKind(
    const std::string_view declared_type) noexcept {
  if (declared_type == "bool") return IoConditionValueKind::kBoolean;
  if (declared_type == "int64") return IoConditionValueKind::kInt64;
  if (declared_type == "float64") return IoConditionValueKind::kFloat64;
  if (declared_type == "string") return IoConditionValueKind::kString;
  return std::nullopt;
}

/// Trusted host installation from the actual compiled condition-key union,
/// with scalar types resolved against sealed Program declarations. Source IDs
/// and incarnation are server-issued; public frames cannot install/replace them.
/// Validity follows the actual applied binding/Runner occurrence and required
/// health. Reset/new-Run replaces the epoch; held/halted/finished retain values.
/// No sample-age, renewal or caller-provided ProviderValidity capability.
struct IoProgramBlackboardSourceBindingDTO final {
  IoProgramBlackboardScopeDTO scope;
  InterruptSourceId source_id;
  IoSourceIncarnation incarnation;
  std::vector<IoBlackboardKeyDescriptorDTO> keys;
  /// Internal capacity derived from the established host packet/compiled bound,
  /// not a caller knob/default. Limits aggregate retained key/scalar bytes.
  std::size_t maximum_value_bytes;
  friend bool operator==(const IoProgramBlackboardSourceBindingDTO&,
                         const IoProgramBlackboardSourceBindingDTO&) = default;
};

struct IoBlackboardValueDTO final {
  std::string name;
  IoConditionValueKind value_kind;
  /// Null is an honest unavailable key, not false or a publication failure.
  std::optional<IoConditionValueDTO> value;
  friend bool operator==(const IoBlackboardValueDTO&, const IoBlackboardValueDTO&) = default;
};

/// Immutable full typed compiled-key snapshot after one atomically accepted
/// publication. Existing source state and rule evidence share this one value;
/// no per-rule cache copy or independent source lifetime is introduced.
struct IoProgramBlackboardSnapshotDTO final {
  IoProgramBlackboardScopeDTO scope;
  InterruptSourceId source_id;
  IoSourceIncarnation incarnation;
  std::uint64_t message_sequence;
  TimePoint trusted_received_at_ns;
  std::vector<IoBlackboardValueDTO> values;
  friend bool operator==(const IoProgramBlackboardSnapshotDTO&,
                         const IoProgramBlackboardSnapshotDTO&) = default;
};

inline bool io_blackboard_snapshots_equal(
    const std::shared_ptr<const IoProgramBlackboardSnapshotDTO>& left,
    const std::shared_ptr<const IoProgramBlackboardSnapshotDTO>& right) {
  return left == right || (left && right && *left == *right);
}

/// Compact factual projection of only the checked condition's used keys.
/// Producer pointers alias the one acquired source snapshot; a decoder owns
/// exactly its received entries and never reconstructs absent full-cache data.
/// Values are known, non-null and canonical by unique name at the boundary.
struct IoBlackboardTripEvidenceDTO final {
  IoProgramBlackboardScopeDTO scope;
  InterruptSourceId source_id;
  IoSourceIncarnation incarnation;
  std::uint64_t message_sequence;
  TimePoint trusted_received_at_ns;
  std::vector<std::shared_ptr<const IoBlackboardValueDTO>> values;
  friend bool operator==(const IoBlackboardTripEvidenceDTO& left,
                         const IoBlackboardTripEvidenceDTO& right) {
    if (left.scope != right.scope || left.source_id != right.source_id ||
        left.incarnation != right.incarnation || left.message_sequence != right.message_sequence ||
        left.trusted_received_at_ns != right.trusted_received_at_ns ||
        left.values.size() != right.values.size())
      return false;
    for (std::size_t index = 0; index < left.values.size(); ++index)
      if (left.values[index] != right.values[index] &&
          (!left.values[index] || !right.values[index] ||
           *left.values[index] != *right.values[index]))
        return false;
    return true;
  }
};

/// Actual unavailable/retired source identity and last accepted frame. No
/// missing key value or synthetic signal trip is manufactured from source loss.
struct IoBlackboardSourceLossEvidenceDTO final {
  IoProgramBlackboardScopeDTO scope;
  InterruptSourceId source_id;
  IoSourceIncarnation incarnation;
  std::uint64_t last_accepted_message_sequence;
  std::optional<std::string> unavailable_key;
  friend bool operator==(const IoBlackboardSourceLossEvidenceDTO&,
                         const IoBlackboardSourceLossEvidenceDTO&) = default;
};

/// `kLost`: the sender declares its own source lost (its publication fault);
/// it carries no values. The host loses the source and answers with the typed
/// loss proof `program_bb_source_lost`.
enum class IoBlackboardPublicationKind { kBaseline, kUpdate, kLost };

/// One serialized sender. Baseline supplies the exact installed typed key set;
/// update supplies only changed subscribed keys. Frames arrive on one ordered,
/// lossless link (model §8.1): no per-frame sequence guard (C22); the
/// sequence names the frame in ACKs and rule evidence. ACK follows synchronous
/// whole-frame Core admission.
/// trusted_received_at_ns is captured by the in-process host receiver and is
/// evidence only, never an externally asserted freshness/health entitlement.
struct IoProgramBlackboardPublicationDTO final {
  IoProgramBlackboardScopeDTO scope;
  IoBlackboardPublicationKind kind;
  std::uint64_t message_sequence;
  std::vector<IoBlackboardValueDTO> values;
  TimePoint trusted_received_at_ns;
};

enum class IoProgramBlackboardAcknowledgementStatus { kAccepted, kSuperseded };

/// Returned from exact Kernel/source admission, never synthesized from the
/// caller's packet. Unknown replies create no authority to retry or advance.
struct IoProgramBlackboardAcknowledgementDTO final {
  ProgramBindingId program_binding_id;
  std::uint64_t cycle_generation;
  std::optional<ProgramRunNumber> program_run_id;
  IoSourceIncarnation source_epoch;
  /// Present only for actual accepted admission; superseded has no fake ACK.
  std::optional<std::uint64_t> accepted_sequence;
  ActiveBundlePublicationGeneration active_publication_generation{0U};
  IoProgramBlackboardAcknowledgementStatus status{
      IoProgramBlackboardAcknowledgementStatus::kAccepted};
};

}  // namespace manyforge::core
