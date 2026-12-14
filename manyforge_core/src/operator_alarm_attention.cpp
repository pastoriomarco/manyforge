#include <algorithm>
#include <manyforge_core/types/operator_alarm_attention.hpp>
#include <set>
#include <string>
#include <utility>

namespace manyforge::core {
namespace {

[[nodiscard]] Result<void> invalid(ErrorReason reason) {
  return Result<void>::Err(MakeError("invalid_request", reason));
}

[[nodiscard]] bool bounded_text(const std::string& value) noexcept {
  return !value.empty() && value.size() <= kMaximumOperatorAlarmAttentionTextBytes;
}

/// `availability` names why the snapshot can't be used: missing, cell_mismatch,
/// unreconciled, configuration_mismatch or stale.
[[nodiscard]] ErrorDTO unavailable(const std::string_view availability,
                                   const OperatorAlarmAttentionSnapshotDTO* snapshot) {
  link::ErrorDetailsRuleHoldT details;
  details.availability = availability;
  if (snapshot != nullptr) details.generation = snapshot->generation;
  return MakeError(kOperatorAlarmStateUnavailableReason, std::move(details));
}

}  // namespace

Result<void> validate_operator_alarm_attention_snapshot(
    const OperatorAlarmAttentionSnapshotDTO& snapshot) {
  if (!bounded_text(snapshot.cell_id.value()) || !bounded_text(snapshot.owner_host_boot_id) ||
      (snapshot.active_configuration.has_value() &&
       (!bounded_text(snapshot.active_configuration->retained_bundle_id.value()) ||
        !bounded_text(snapshot.active_configuration->graph_revision.value())))) {
    return invalid(ErrorReason::operator_alarm_attention_identity_invalid);
  }
  if (snapshot.members.size() > kMaximumOperatorAlarmAttentionMembers) {
    return invalid(ErrorReason::operator_alarm_attention_membership_oversized);
  }
  const OperatorAlarmAttentionMemberDTO* previous = nullptr;
  for (const auto& member : snapshot.members) {
    if (!bounded_text(member.condition_id) || !bounded_text(member.activation_id) ||
        member.record_revision == 0U || !bounded_text(member.subject_kind) ||
        !bounded_text(member.subject_id)) {
      return invalid(ErrorReason::operator_alarm_attention_member_invalid);
    }
    if (previous != nullptr && !(previous->condition_id < member.condition_id)) {
      return invalid(ErrorReason::operator_alarm_attention_membership_unsorted);
    }
    previous = &member;
    if (member.resource_ids.size() > kMaximumOperatorAlarmSubjectResources) {
      return invalid(ErrorReason::operator_alarm_attention_subject_oversized);
    }
    for (std::size_t index = 0U; index < member.resource_ids.size(); ++index) {
      if (!bounded_text(member.resource_ids[index].value()) ||
          (index > 0U && !(member.resource_ids[index - 1U] < member.resource_ids[index]))) {
        return invalid(ErrorReason::operator_alarm_attention_subject_invalid);
      }
    }
    // The cell subject is the only resource-free subject.
    const bool cell_subject = member.subject_kind == "cell";
    if (cell_subject != member.resource_ids.empty() ||
        (cell_subject && member.subject_id != snapshot.cell_id.value())) {
      return invalid(ErrorReason::operator_alarm_attention_subject_invalid);
    }
  }
  return Result<void>::Ok();
}

std::optional<ErrorDTO> evaluate_operator_alarm_motion_attention(
    const std::optional<RetainedOperatorAlarmAttentionDTO>& retained,
    const OperatorAlarmAttentionPolicyDTO& policy, const CellId& cell_id,
    const std::optional<OperatorAlarmAttentionConfigurationDTO>& active_configuration,
    const TimePoint now_ns, const std::vector<ResourceId>& reserved_resources) {
  if (!retained.has_value()) {
    return unavailable("missing", nullptr);
  }
  const auto& snapshot = retained->snapshot;
  if (snapshot.cell_id != cell_id) {
    return unavailable("cell_mismatch", &snapshot);
  }
  if (!snapshot.reconciled) {
    return unavailable("unreconciled", &snapshot);
  }
  // Subjects were judged against the owner's resource registry. Under any
  // other configuration (an Apply the owner has not observed yet, e.g. one
  // that renamed resources) they say nothing trustworthy about this Kernel's
  // resources, so attention is unavailable until the owner catches up.
  if (!active_configuration.has_value() ||
      snapshot.active_configuration != active_configuration) {
    return unavailable("configuration_mismatch", &snapshot);
  }
  if (now_ns < retained->received_at_ns ||
      now_ns - retained->received_at_ns > policy.maximum_snapshot_age_ns) {
    return unavailable("stale", &snapshot);
  }
  const std::set<ResourceId> reserved(reserved_resources.begin(), reserved_resources.end());
  std::vector<const OperatorAlarmAttentionMemberDTO*> interlocks;
  for (const auto& member : snapshot.members) {
    const bool cell_global = member.subject_kind == "cell" &&
                             member.subject_id == cell_id.value() && member.resource_ids.empty();
    const bool intersects =
        std::any_of(member.resource_ids.begin(), member.resource_ids.end(),
                    [&](const ResourceId& resource) { return reserved.contains(resource); });
    if (cell_global || intersects) interlocks.push_back(&member);
  }
  if (interlocks.empty()) return std::nullopt;
  // The refusal names the first interlocks in condition-id order, bounded by
  // kMaximumOperatorAlarmRefusalInterlocks, and counts all of them.
  link::ErrorDetailsRuleHoldT details;
  details.generation = snapshot.generation;
  details.interlock_alarms_total = interlocks.size();
  const auto kept = std::min(interlocks.size(), kMaximumOperatorAlarmRefusalInterlocks);
  details.interlock_alarms.reserve(kept);
  for (std::size_t index = 0U; index < kept; ++index) {
    details.interlock_alarms.push_back(interlocks[index]->condition_id);
  }
  return MakeError(kOperatorAlarmInterlockActiveReason, std::move(details));
}

std::optional<ErrorDTO> evaluate_disk_cannot_keep_records_refusal(
    const std::optional<RetainedOperatorAlarmAttentionDTO>& retained,
    const OperatorAlarmAttentionPolicyDTO& policy, const CellId& cell_id,
    const TimePoint now_ns, const std::string_view code) {
  if (!retained.has_value() || !retained->snapshot.disk_cannot_keep_records ||
      retained->snapshot.cell_id != cell_id || now_ns < retained->received_at_ns ||
      now_ns - retained->received_at_ns > policy.maximum_snapshot_age_ns) {
    return std::nullopt;
  }
  link::ErrorDetailsRecordKeepingT details;
  details.generation = retained->snapshot.generation;
  return MakeError(code, std::move(details));
}

}  // namespace manyforge::core
