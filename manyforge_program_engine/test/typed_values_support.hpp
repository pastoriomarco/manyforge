#pragma once

// Test support: answers and facts whose authored members are only the ones a
// test varies, completed to the schema's strict shape (link_frame_support's
// json_view refuses a missing required or nullable member). Every member the
// test leaves out takes the neutral value an absent member read as before the
// typed link (OD-470): null where the schema allows it, else false, 0, "",
// [] or {}, an enum's first value, a table completed the same way. Members
// the test names are kept as written (nested tables completed). Unions are
// completed only when their JSON names the value (a tag member) or they
// have one value.

#include "link_frame_support.hpp"
#include "node_action_test_support.hpp"

#include <string>
#include <string_view>
#include <utility>

namespace manyforge::program_engine::test {

// The completion itself (completion::Completed, Completed, CompleteResultFrame) is
// in link_frame_support.hpp, which the Engine and OwnerRig answers share.


/// The result of `ref` (its request's arm) with `value` completed.
inline HeldEvent CompleteResultOf(const FakeContext &context, const RequestRef ref,
                                  CanonicalValue::Object value = {}) {
  const std::string &arm = context.ArmOf(ref);
  return ResultOf(ref, arm,
                  completion::Completed(completion::ArmTable(LinkPrefix(ref.link) + "Result", arm), std::move(value)));
}
inline HeldEvent CompleteAcceptedOf(const FakeContext &context, const RequestRef ref,
                                    CanonicalValue::Object value = {}) {
  const std::string &arm = context.ArmOf(ref);
  return AcceptedOf(ref, arm,
                    completion::Completed(completion::ArmTable(LinkPrefix(ref.link) + "Accepted", arm), std::move(value)));
}

/// Fact `fact`'s value completed (a fact whose value is a union is left as
/// written).
inline CanonicalValue::Object CompletedFactValue(const LinkId link, const std::string_view fact,
                                                 CanonicalValue::Object value) {
  const int table = completion::FactValueTable(link, fact);
  return table < 0 ? value : completion::Completed(table, std::move(value));
}
inline HeldEvent CompleteFactFrameOf(const LinkId link, const std::string_view fact, CanonicalValue::Object subject,
                                     CanonicalValue::Object value) {
  return FactFrameOf(link, fact, std::move(subject), CompletedFactValue(link, fact, std::move(value)));
}
inline HeldEvent CompleteFactOf(const RequestRef ref, const std::string_view fact, CanonicalValue::Object value = {}) {
  return FactOf(ref, fact, CompletedFactValue(ref.link, fact, std::move(value)));
}

/// F1 for a watch the host met without a sample (an I/O watch's `matched_sample`
/// and `observation` null: the Kernel has none).
inline CanonicalValue::Object NoSampleMatch() {
  return {{"matched_sample", CanonicalValue()}, {"observation", CanonicalValue()}};
}

}  // namespace manyforge::program_engine::test
