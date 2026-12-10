// OD-507 (P1): the Manager's Deployment candidate receipts. A full table
// replaces its oldest receipt (as 0.4.2), an accepted Apply clears every
// receipt, a newer preview of the same candidate replaces its receipt.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "manager_candidate_receipts_internal.hpp"

namespace manyforge::headless {
namespace {

std::string Digest(const std::size_t index, const char fill) {
  auto text = std::string(64U, fill);
  const auto number = std::to_string(index);
  text.replace(text.size() - number.size(), number.size(), number);
  return text;
}

DeploymentCandidateReceipt Receipt(const std::size_t candidate,
                                   const std::uint64_t admission = 1U) {
  return {
      core::DeploymentRevision(Digest(candidate, 'a')),
      core::ContentDigest(Digest(candidate, 'b')),
      core::RetainedBundleId("bundle-" + std::to_string(candidate)),
      core::GraphRevision("graph-" + std::to_string(candidate)),
      core::RetainedBundleId("current-bundle"),
      core::GraphRevision("current-graph"),
      core::AdmissionGeneration(admission),
      core::ContentDigest(Digest(admission, 'c')),
      false,
      core::ContentDigest(Digest(candidate * 1000U + admission, 'd')),
  };
}

void Fill(DeploymentCandidateReceipts &receipts, const std::size_t count) {
  for (std::size_t index = 0U; index < count; ++index)
    receipts.Retain(Receipt(index));
}

TEST(ManagerCandidateReceipts, AFullTableReplacesItsOldestReceipt) {
  DeploymentCandidateReceipts receipts;
  Fill(receipts, kMaximumDeploymentCandidateReceipts);
  receipts.Retain(Receipt(kMaximumDeploymentCandidateReceipts));
  EXPECT_EQ(receipts.size(), kMaximumDeploymentCandidateReceipts);
  EXPECT_TRUE(receipts.Contains(Receipt(kMaximumDeploymentCandidateReceipts)));
  // The oldest is gone: an Apply naming it is answered
  // `deployment_candidate_receipt_unknown`.
  EXPECT_FALSE(receipts.Contains(Receipt(0U)));
  EXPECT_TRUE(receipts.Contains(Receipt(1U)));
}

TEST(ManagerCandidateReceipts, ThreeHundredAbandonedPreviewsStillLetAPreviewApply) {
  // The regression of OD-507 (P1): previews nobody applies never lock the
  // Manager out of previewing; the newest preview can still be applied.
  DeploymentCandidateReceipts receipts;
  Fill(receipts, 300U);
  EXPECT_EQ(receipts.size(), kMaximumDeploymentCandidateReceipts);
  const auto previewed = Receipt(1000U);
  receipts.Retain(previewed);
  EXPECT_TRUE(receipts.Contains(previewed));  // its Apply finds its receipt
  EXPECT_EQ(receipts.held().back(), previewed);
  // The newest receipts are the ones held (oldest first).
  EXPECT_EQ(receipts.held().front(),
            Receipt(300U + 1U - kMaximumDeploymentCandidateReceipts));
  receipts.Clear();  // the Apply was accepted
  EXPECT_EQ(receipts.size(), 0U);
}

TEST(ManagerCandidateReceipts, ANewerPreviewReplacesItsCandidatesReceipt) {
  DeploymentCandidateReceipts receipts;
  Fill(receipts, kMaximumDeploymentCandidateReceipts);
  // With the table full, previewing a held candidate again replaces its
  // receipt (no other is dropped) and makes it the newest.
  receipts.Retain(Receipt(7U, 2U));
  EXPECT_EQ(receipts.size(), kMaximumDeploymentCandidateReceipts);
  EXPECT_TRUE(receipts.Contains(Receipt(7U, 2U)));
  EXPECT_FALSE(receipts.Contains(Receipt(7U, 1U)));
  EXPECT_TRUE(receipts.Contains(Receipt(0U)));
  EXPECT_EQ(receipts.held().back(), Receipt(7U, 2U));
  // An identical preview keeps the one receipt.
  receipts.Retain(Receipt(7U, 2U));
  EXPECT_EQ(receipts.size(), kMaximumDeploymentCandidateReceipts);
}

TEST(ManagerCandidateReceipts, AnAcceptedApplyClearsEveryReceipt) {
  DeploymentCandidateReceipts receipts;
  Fill(receipts, kMaximumDeploymentCandidateReceipts);
  receipts.Clear();
  EXPECT_EQ(receipts.size(), 0U);
  EXPECT_FALSE(receipts.Contains(Receipt(3U)));
  // A new preview after the Apply is held again.
  receipts.Retain(Receipt(3U, 2U));
  EXPECT_TRUE(receipts.Contains(Receipt(3U, 2U)));
}

} // namespace
} // namespace manyforge::headless
