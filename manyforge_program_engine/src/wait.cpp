#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>

namespace manyforge::program_engine {
namespace {

[[nodiscard]] std::optional<std::uint64_t> SafeInteger(
    const CanonicalValue *value) {
  if (value == nullptr || !value->is_number())
    return std::nullopt;
  const double number = value->as_number();
  if (!(number >= 1.0) ||
      number > static_cast<double>(engine_link::kMaximumSafeInteger) ||
      std::floor(number) != number)
    return std::nullopt;
  return static_cast<std::uint64_t>(number);
}

[[nodiscard]] const CanonicalValue *Member(const CanonicalValue::Object &object,
                                           const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return &value;
  return nullptr;
}

}  // namespace

// --- run_event.hpp ---

std::optional<std::uint64_t> NamedRequestId(const ReceiverAnswer &frame) {
  if (const auto *accepted = std::get_if<engine_link::Accepted>(&frame))
    return accepted->request_id;
  if (const auto *result = std::get_if<engine_link::Result>(&frame))
    return result->request_id;
  const auto &fact = std::get<engine_link::Fact>(frame);
  return SafeInteger(Member(fact.subject, "request_id"));
}

std::optional<RunId> NamedRunId(const engine_link::Fact &fact) {
  return SafeInteger(Member(fact.subject, "program_run_id"));
}

// --- wait.hpp ---

FactKey MakeFactKey(std::string fact, const CanonicalValue::Object &subject) {
  return FactKey{std::move(fact),
                 content_identity::canonical_json(CanonicalValue(subject))};
}

Wait Wait::ForRequest(const RequestRef request) {
  Wait wait;
  wait.requests_.push_back(request);
  return wait;
}

Wait Wait::ForFact(FactKey key) {
  Wait wait;
  wait.facts_.push_back(std::move(key));
  return wait;
}

Wait Wait::ForCommand() {
  Wait wait;
  wait.command_ = true;
  return wait;
}

Wait Wait::Until(const Nanoseconds program_time) {
  Wait wait;
  wait.deadline_ = program_time;
  return wait;
}

Wait Wait::ForValue(const std::uint64_t watch_id) {
  Wait wait;
  wait.values_.push_back(watch_id);
  return wait;
}

Wait Wait::Or(const Wait &other) const {
  Wait both = *this;
  for (const auto &request : other.requests_)
    if (std::find(both.requests_.begin(), both.requests_.end(), request) ==
        both.requests_.end())
      both.requests_.push_back(request);
  for (const auto &fact : other.facts_)
    if (std::find(both.facts_.begin(), both.facts_.end(), fact) ==
        both.facts_.end())
      both.facts_.push_back(fact);
  for (const auto watch : other.values_)
    if (std::find(both.values_.begin(), both.values_.end(), watch) ==
        both.values_.end())
      both.values_.push_back(watch);
  both.command_ = both.command_ || other.command_;
  if (other.deadline_.has_value())
    both.deadline_ = both.deadline_.has_value()
                         ? std::min(*both.deadline_, *other.deadline_)
                         : other.deadline_;
  return both;
}

// --- leaf.hpp ---

LeafStep LeafStep::Failed(NodeFailure failure) {
  LeafStep step(Kind::kFailed);
  step.failure_ = std::move(failure);
  return step;
}

LeafStep LeafStep::WithReason(const Kind kind, NodeFailure reason) {
  LeafStep step(kind);
  step.failure_ = std::move(reason);
  return step;
}

LeafStep LeafStep::NotStarted(NodeFailure reason) {
  return WithReason(Kind::kNotStarted, std::move(reason));
}

LeafStep LeafStep::Interrupted(NodeFailure reason) {
  return WithReason(Kind::kInterrupted, std::move(reason));
}

LeafStep LeafStep::StoppedByEarlierFailure(NodeFailure reason) {
  return WithReason(Kind::kStoppedByEarlierFailure, std::move(reason));
}

LeafStep LeafStep::Running(Wait wait) {
  LeafStep step(Kind::kRunning);
  step.wait_ = std::move(wait);
  return step;
}

}  // namespace manyforge::program_engine
