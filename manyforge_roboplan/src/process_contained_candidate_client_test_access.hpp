#pragma once

#include <manyforge_roboplan/process_contained_candidate_client.hpp>

#include <functional>

namespace manyforge::roboplan_backend {

/// Test-only access to a client's occupancy map channel (OD-649). Never
/// waits; a test keeps its own deadline. Not installed, and not linked into
/// any product code path.
struct ProcessContainedCandidateClientTestAccess final {
  /// Takes the worker's acknowledgements and sends a due offer. True when
  /// the running generation has acknowledged the newest offer: prepared, or
  /// its preparation failed and the failure is pending for the next request.
  /// That does not promise the next request uses it (a cancelled request, a
  /// model without a map body, a newer offer or a new generation).
  [[nodiscard]] static bool occupancy_map_acknowledged(
      ProcessContainedRoboPlanCandidateClient &client);
  /// The running generation's map channel, to poll for an acknowledgement;
  /// -1 without one.
  [[nodiscard]] static int occupancy_map_channel(
      ProcessContainedRoboPlanCandidateClient &client);
  /// Runs `hook` once, on the requesting thread, right before the next
  /// request is sent to the worker (after it is numbered and published as
  /// sent): e.g. a stop requested there reaches the worker as a request
  /// cancelled before it starts.
  static void before_next_send(ProcessContainedRoboPlanCandidateClient &client,
                               std::function<void()> hook);
  /// Runs `hook` once, in the next offer, after it loaded the newest offer
  /// (and so its model epoch) and before it publishes.
  static void before_next_offer_publication(ProcessContainedRoboPlanCandidateClient &client,
                                            std::function<void()> hook);
  /// Runs `hook` once, in the next restore, before its publication step.
  static void before_next_restore_publication(ProcessContainedRoboPlanCandidateClient &client,
                                              std::function<void()> hook);
};

}  // namespace manyforge::roboplan_backend
