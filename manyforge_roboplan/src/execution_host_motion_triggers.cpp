#include "execution_host_motion_triggers.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <utility>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

using core::ExecutionTriggerPointUsed;

[[nodiscard]] MotionTriggerPoint PointOf(const link::MotionTriggerPoint &point) {
  const auto distance = point.distance_m();
  return {point.from() == link::MotionTriggerPointFrom::end, distance.has_value(),
          distance ? *distance : point.time_s().value_or(0.0)};
}

/// The path time where the motion has travelled `distance_m`: the first one,
/// or the last one while the TCP stands still there.
[[nodiscard]] double PathTimeAt(const core::ExecutionTriggerPath &path, const double distance_m, const bool last) {
  const auto &travelled = path.distance_m;
  const auto next = last ? std::upper_bound(travelled.begin(), travelled.end(), distance_m)
                         : std::lower_bound(travelled.begin(), travelled.end(), distance_m);
  if (next == travelled.begin()) return path.path_s.front();
  if (next == travelled.end()) return path.path_s.back();
  const auto after = static_cast<std::size_t>(std::distance(travelled.begin(), next));
  const double step = travelled[after] - travelled[after - 1U];
  return path.path_s[after - 1U] +
         (path.path_s[after] - path.path_s[after - 1U]) * (distance_m - travelled[after - 1U]) / step;
}

/// `point` in path time; none when it is not on the trajectory. A point from
/// the start counts what the node execution travelled before.
[[nodiscard]] std::optional<double> Locate(const core::ExecutionTriggerPath &path, const MotionTriggerPoint &point,
                                           const MotionTriggers::Travelled &before) {
  // Chords can slightly underestimate a moving TCP's full path length.
  // A stationary TCP cannot reach any positive distance.
  constexpr double kLengthRoundingM = 1e-4;
  const double start_s = path.path_s.front();
  const double end_s = path.path_s.back();
  const double length_m = path.distance_m.back();
  if (point.is_distance) {
    const double distance_m = point.from_end ? length_m - point.value : point.value - before.distance_m;
    if (distance_m < 0.0 || distance_m > length_m + (length_m > 0.0 ? kLengthRoundingM : 0.0))
      return std::nullopt;
    return PathTimeAt(path, distance_m, point.from_end);
  }
  const double time_s = point.from_end ? end_s - point.value : start_s + point.value - before.time_s;
  if (time_s < start_s || time_s > end_s) return std::nullopt;
  return time_s;
}

[[nodiscard]] bool Failed(const MotionTriggers::Answer &answer) {
  return answer.outcome != link::ActionOutcome::succeeded;
}

}  // namespace

link::TriggerOutcome TriggerOutcomeOf(const MotionTriggers::Answer &answer) {
  switch (answer.outcome) {
    case link::ActionOutcome::succeeded: return link::TriggerOutcome::succeeded;
    case link::ActionOutcome::failed: return link::TriggerOutcome::failed;
    case link::ActionOutcome::unknown: break;
  }
  return link::TriggerOutcome::unknown;
}

core::ErrorDTO MotionTriggerWriteError(const MotionTriggers::Answer &answer) {
  auto error = core::MakeError(core::error_codes::kMotionTriggerWriteFailed);
  if (answer.error) core::SetCause(error, *answer.error);
  return error;
}

std::vector<MotionTriggerRow> MotionTriggerRowsOf(
    const flatbuffers::Vector<flatbuffers::Offset<link::TriggerRequest>> &requests) {
  std::vector<MotionTriggerRow> rows;
  rows.reserve(requests.size());
  for (const auto *request : requests) {
    const auto &trigger = *request->trigger();
    const auto component = trigger.signal()->component_id()->str();
    MotionTriggerRow row;
    row.output = PneumaticValve{SignalKey{component, trigger.signal()->signal_name()->str()}, component,
                                trigger.value()};
    row.fired_before = request->fired();
    row.point = PointOf(*trigger.point());
    if (const auto *point = trigger.point_if_not_blended_in()) row.if_not_blended_in = PointOf(*point);
    if (const auto *point = trigger.point_if_blending_out()) row.if_blending_out = PointOf(*point);
    rows.push_back(std::move(row));
  }
  return rows;
}

core::ExecutionTriggerSchedule MotionEffects::ResolveTriggers(core::ExecutionTriggerPath path) {
  return triggers_ ? triggers_->ResolveTriggers(std::move(path)) : core::ExecutionTriggerSchedule{};
}

void MotionEffects::OnTriggerDue(const core::ExecutionTriggerDue &due) noexcept {
  if (triggers_) triggers_->OnTriggerDue(due);
}

void MotionEffects::OnMotionEnded(const double path_s) noexcept {
  if (triggers_) triggers_->OnMotionEnded(path_s);
}

MotionTriggers::MotionTriggers(Owner owner, std::vector<MotionTriggerRow> rows, const Travelled travelled)
    : owner_(std::move(owner)), rows_(std::move(rows)), travelled_before_(travelled) {}

void MotionTriggers::Reserve(const std::size_t index, std::shared_ptr<engine_routing::Reservation> write) {
  writes_[index] = std::move(write);
}

core::ExecutionTriggerSchedule MotionTriggers::ResolveTriggers(core::ExecutionTriggerPath path) {
  core::ExecutionTriggerSchedule schedule;
  const double start_s = path.path_s.front();
  const double from_s = path.joined_from_s.value_or(start_s);
  schedule.start_s = std::max(start_s, from_s);
  for (std::size_t index = 0U; index < rows_.size(); ++index) {
    const auto &row = rows_[index];
    if (row.fired_before) continue;
    core::ExecutionTriggerPoint point;
    point.index = static_cast<std::uint8_t>(index);
    point.lag_s = row.lag_s;
    const MotionTriggerPoint *authored = &row.point;
    if (!row.point.from_end && !path.joined_from_s && row.if_not_blended_in) {
      authored = &*row.if_not_blended_in;
      point.used = ExecutionTriggerPointUsed::kIfNotBlendedIn;
    }
    if (const auto at = Locate(path, *authored, travelled_before_)) {
      point.path_s = *at;
      if (path.joined_from_s && *at < from_s) {
        point.path_s = 0.0;
        point.used = ExecutionTriggerPointUsed::kAtCommit;
      }
    } else {
      point.path_s = path.joined_from_s ? 0.0 : start_s;
      point.used = ExecutionTriggerPointUsed::kAtStart;
    }
    const bool at_acceptance = path.joined_from_s && (point.used == ExecutionTriggerPointUsed::kAtCommit ||
                                                      point.used == ExecutionTriggerPointUsed::kAtStart);
    if (!at_acceptance && row.point.from_end && row.if_blending_out) {
      // One that is not on the trajectory cannot be met: the trigger then
      // fires at the commit, as without it.
      const auto at = Locate(path, *row.if_blending_out, travelled_before_);
      if (at && *at >= schedule.start_s) point.blend_out_path_s = at;
    }
    schedule.points[schedule.count++] = point;
  }
  std::sort(schedule.points.begin(), schedule.points.begin() + schedule.count,
            [](const core::ExecutionTriggerPoint &a, const core::ExecutionTriggerPoint &b) {
              return a.path_s != b.path_s ? a.path_s < b.path_s : a.index < b.index;
            });
  std::lock_guard lock(mutex_);
  path_ = std::move(path);
  return schedule;
}

void MotionTriggers::OnTriggerDue(const core::ExecutionTriggerDue &due) noexcept {
  // The participant fires each trigger once, under its own lock.
  const auto at = fired_.load(std::memory_order_relaxed);
  due_[at] = due;
  fired_.store(at + 1U, std::memory_order_release);
  core::NotifyExecutionEventChange();
}

void MotionTriggers::OnMotionEnded(const double path_s) noexcept {
  ended_s_.store(path_s, std::memory_order_release);
}

void MotionTriggers::SendDue() {
  for (const auto fired = Fired(); sent_ < fired.size(); ++sent_) writes_[fired[sent_].index]->Commit();
}

void MotionTriggers::Answered(const std::size_t index, Answer answer) {
  {
    std::lock_guard lock(mutex_);
    answers_[index] = std::move(answer);
  }
  core::NotifyExecutionEventChange();
}

void MotionTriggers::ReportFired(const FactHooks &facts) {
  for (const auto &due : Fired()) {
    if (std::exchange(reported_[due.index].fired, true)) continue;
    if (facts.trigger_fired) facts.trigger_fired(owner_.request_id, due, rows_[due.index].lag_s);
  }
}

std::vector<MotionTriggers::Failure> MotionTriggers::Report(const FactHooks &facts) {
  std::vector<Failure> failures;
  if (!listed_) ReportFired(facts);
  else if (!result_queued_.load(std::memory_order_acquire)) return failures;
  const bool ended = !std::isnan(ended_s_.load(std::memory_order_acquire));
  for (const auto &due : Fired()) {
    auto &reported = reported_[due.index];
    if (reported.answer) continue;
    std::optional<Answer> answer;
    {
      std::lock_guard lock(mutex_);
      answer = answers_[due.index];
    }
    // Before the result only a failure, and only while the motion runs: it is
    // then the one to stop. A success is in the result's list.
    if (!answer || (!listed_ && (ended || !Failed(*answer)))) continue;
    reported.answer = true;
    auto error = Failed(*answer) ? std::optional(MotionTriggerWriteError(*answer)) : std::nullopt;
    if (facts.trigger_result)
      facts.trigger_result(owner_.request_id, due.index, TriggerOutcomeOf(*answer), error);
    if (error) failures.emplace_back(due.index, std::move(*error));
  }
  return failures;
}

void MotionTriggers::List(const FactHooks &facts) {
  ReportFired(facts);
  listed_ = true;
  entries_.resize(rows_.size());
  std::lock_guard lock(mutex_);
  for (const auto &due : Fired()) {
    const auto &answer = answers_[due.index];
    entries_[due.index] = {due, answer};
    // A failure in the list is told once more after the result, ahead of its
    // late failure.
    if (answer && !Failed(*answer)) reported_[due.index].answer = true;
  }
}

void MotionTriggers::ReleaseUnsent() {
  std::array<bool, core::kExecutionMaxMotionTriggers> fired{};
  for (const auto &due : Fired()) fired[due.index] = true;
  for (std::size_t index = 0U; index < rows_.size(); ++index)
    if (writes_[index] && !fired[index]) writes_[index]->Release();
}

MotionTriggers::Travelled MotionTriggers::TravelledSoFar() const {
  const double ended_s = ended_s_.load(std::memory_order_acquire);
  std::lock_guard lock(mutex_);
  if (std::isnan(ended_s) || path_.path_s.empty() || ended_s <= path_.path_s.front()) return {};
  const auto next = std::upper_bound(path_.path_s.begin(), path_.path_s.end(), ended_s);
  const double time_s = std::min(ended_s, path_.path_s.back()) - path_.path_s.front();
  if (next == path_.path_s.end()) return {path_.distance_m.back(), time_s};
  const auto after = static_cast<std::size_t>(std::distance(path_.path_s.begin(), next));
  const double part = (ended_s - path_.path_s[after - 1U]) / (path_.path_s[after] - path_.path_s[after - 1U]);
  return {path_.distance_m[after - 1U] + part * (path_.distance_m[after] - path_.distance_m[after - 1U]), time_s};
}

bool MotionTriggers::Settled() const {
  if (!listed_ || !result_queued_.load(std::memory_order_acquire)) return false;
  const auto fired = Fired();
  return std::all_of(fired.begin(), fired.end(), [&](const auto &due) { return reported_[due.index].answer; });
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
