#pragma once

// The Deployment candidate previews an Apply may name (contract 1.4; OD-497
// (21) M7; OD-507 (P1), amending OD-499 (53) W2-4 and OD-506 (80)). One table,
// owned by the Manager's command lane (one thread), its storage reserved at
// construction (C3):
//
// - A preview retains its receipt as the newest. A newer preview of the same
//   candidate (deployment revision, prepared activation, candidate bundle and
//   graph) replaces that candidate's receipt; a full table replaces the oldest
//   receipt (as 0.4.2): an Apply naming it is answered
//   `deployment_candidate_receipt_unknown` and a new preview recovers.
// - An accepted Apply clears every receipt: none can be applied after it (its
//   expected current Deployment is no longer current), and the journal
//   answers every replay of the accepted request.
// - The table is the one owner and bound of the stored prepared activations
//   (OD-507 (P2)): the Manager's trim keeps those its receipts name.

#include <algorithm>
#include <cstddef>
#include <vector>

#include "manyforge_core/types/retained_product.hpp"

namespace manyforge::headless {

struct DeploymentCandidateReceipt final {
  core::DeploymentRevision deployment_revision;
  core::ContentDigest prepared_activation_id;
  core::RetainedBundleId candidate_retained_bundle_id;
  core::GraphRevision candidate_graph_revision;
  core::RetainedBundleId expected_current_retained_bundle_id;
  core::GraphRevision expected_current_graph_revision;
  core::AdmissionGeneration expected_admission_generation;
  /// Digest of the authoritative impact shown with this preview. Apply
  /// is refused if the recomputed impact differs, and a destructive impact
  /// must be explicitly accepted by echoing this digest.
  core::ContentDigest impact_digest;
  bool destructive_impact{};
  core::ContentDigest receipt_digest;

  friend bool operator==(const DeploymentCandidateReceipt &,
                         const DeploymentCandidateReceipt &) = default;
};

constexpr std::size_t kMaximumDeploymentCandidateReceipts = 256U;

/// Whether two receipts preview the same candidate.
[[nodiscard]] inline bool
SameDeploymentCandidate(const DeploymentCandidateReceipt &left,
                        const DeploymentCandidateReceipt &right) noexcept {
  return left.deployment_revision == right.deployment_revision &&
         left.prepared_activation_id == right.prepared_activation_id &&
         left.candidate_retained_bundle_id ==
             right.candidate_retained_bundle_id &&
         left.candidate_graph_revision == right.candidate_graph_revision;
}

class DeploymentCandidateReceipts final {
public:
  DeploymentCandidateReceipts() {
    receipts_.reserve(kMaximumDeploymentCandidateReceipts);
  }

  /// Retain a preview's receipt as the newest, replacing its candidate's
  /// earlier one; a full table first drops the oldest receipt.
  void Retain(const DeploymentCandidateReceipt &receipt) {
    if (const auto candidate = FindCandidate(receipt);
        candidate != receipts_.end()) {
      receipts_.erase(candidate);
    } else if (receipts_.size() >= kMaximumDeploymentCandidateReceipts) {
      receipts_.erase(receipts_.begin());
    }
    receipts_.push_back(receipt);
  }

  /// Whether this exact receipt is the one retained for its candidate.
  [[nodiscard]] bool Contains(
      const DeploymentCandidateReceipt &receipt) const noexcept {
    return std::find(receipts_.begin(), receipts_.end(), receipt) !=
           receipts_.end();
  }

  /// An Apply was accepted: no held receipt can be applied any more.
  void Clear() noexcept { receipts_.clear(); }

  /// The held receipts, oldest first.
  [[nodiscard]] const std::vector<DeploymentCandidateReceipt> &
  held() const noexcept {
    return receipts_;
  }

  [[nodiscard]] std::size_t size() const noexcept { return receipts_.size(); }

private:
  [[nodiscard]] std::vector<DeploymentCandidateReceipt>::iterator
  FindCandidate(const DeploymentCandidateReceipt &receipt) noexcept {
    return std::find_if(receipts_.begin(), receipts_.end(),
                        [&](const DeploymentCandidateReceipt &retained) {
                          return SameDeploymentCandidate(retained, receipt);
                        });
  }

  std::vector<DeploymentCandidateReceipt> receipts_;
};

} // namespace manyforge::headless
