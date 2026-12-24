#pragma once

#include <manyforge_core/ports/iexecution_port.hpp>
#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::core::testing {

/// A distinct non-empty mechanism goal id for tests: the counter in the last
/// eight bytes, big-endian.
[[nodiscard]] inline MechanismGoalId TestMechanismGoalId(std::uint64_t counter) {
  MechanismGoalId id;
  for (std::size_t index = 0; index < 8U; ++index) {
    id.bytes[15U - index] = static_cast<std::uint8_t>(counter >> (8U * index));
  }
  return id;
}

/// Scriptable `IExecutionPort` test double.
///
/// Records every command and returns the scripted result (default
/// `kDispatched`, or `kEffectUncertain` for a held cancel). A dispatched `Submit`/`Replace` registers the new key as a
/// `kPending` goal on the current binding epoch; every later phase, result,
/// sample, readiness and timing fact is scripted by the test. The fake never
/// infers facts: a `Cancel` does not end a goal, a `Replace` does not preempt
/// the active goal, and samples are never attributed to a goal. A cancel of
/// a pending goal follows its scripted response, including rejected replacement
/// handoff. Cancel send stamps and acknowledgements are still scripted.
///
/// Goal records follow the port's ring: beyond `kExecutionGoalRecordCapacity`
/// records the oldest terminal record is dropped (reads as `nullopt`);
/// non-terminal records are never dropped. A new goal is refused as the real
/// port refuses it: `kStaleKey` for a key already used, `kNotReady` while the
/// binding is not active and bound or every record is unfinished.
class FakeExecutionPort final : public IExecutionPort {
 public:
  struct SubmitCall {
    ControllerGoalId key;
    TrajectoryDTO trajectory;
  };
  struct ReplaceCall {
    ControllerGoalId active_key;
    ControllerGoalId next_key;
    TrajectoryDTO trajectory;
    std::optional<ExecutionReplacementStartDTO> start{};
    ExecutionReplacementPurpose purpose{ExecutionReplacementPurpose::kStop};
  };
  struct CancelCall {
    ControllerGoalId key;
  };
  struct SetScaleCall {
    double value;
  };
  using Command = std::variant<SubmitCall, ReplaceCall, CancelCall, SetScaleCall>;

  // --- IExecutionPort -----------------------------------------------------

  ExecutionPortCommandResultDTO Submit(const ControllerGoalId& key,
                                       const TrajectoryDTO& trajectory,
                                       std::shared_ptr<ExecutionDispatchToken> token = {}) override {
    std::function<void(const std::shared_ptr<ExecutionDispatchToken>&)> before_submit;
    {
      std::lock_guard lock(mutex_);
      before_submit = before_submit_;
    }
    if (before_submit) before_submit(token);
    std::lock_guard lock(mutex_);
    if (token && !token->TryAdmit())
      return {ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kStaleKey, std::nullopt};
    commands_.emplace_back(SubmitCall{key, trajectory});
    if (const auto refused = RefusedLocked(key)) return *refused;
    const auto result = NextResultLocked();
    if (result.dispatch != ExecutionPortDispatch::kNotDispatched) {
      RegisterPendingLocked(key);
    }
    return result;
  }

  ExecutionPortCommandResultDTO Replace(
      const ControllerGoalId& active_key, const ControllerGoalId& next_key,
      const TrajectoryDTO& trajectory, ExecutionReplacementPurpose purpose,
      std::shared_ptr<ExecutionDispatchToken> token = {}) override {
    std::lock_guard lock(mutex_);
    if (token && !token->TryAdmit())
      return {ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kStaleKey, std::nullopt};
    commands_.emplace_back(ReplaceCall{active_key, next_key, trajectory, std::nullopt, purpose});
    if (const auto refused = RefusedLocked(next_key)) return *refused;
    const auto result = NextResultLocked();
    if (result.dispatch != ExecutionPortDispatch::kNotDispatched) {
      RegisterPendingLocked(next_key, active_key);
    }
    return result;
  }

  ExecutionPortCommandResultDTO ReplaceScheduled(
      const ControllerGoalId& active_key, const ControllerGoalId& next_key,
      const TrajectoryDTO& trajectory, const ExecutionReplacementStartDTO& start,
      ExecutionReplacementPurpose purpose,
      std::shared_ptr<ExecutionDispatchToken> token = {}) override {
    std::lock_guard lock(mutex_);
    if (token && !token->TryAdmit())
      return {ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kStaleKey, std::nullopt};
    commands_.emplace_back(ReplaceCall{active_key, next_key, trajectory, start, purpose});
    if (const auto refused = RefusedLocked(next_key)) return *refused;
    const auto result = NextResultLocked();
    if (result.dispatch != ExecutionPortDispatch::kNotDispatched) {
      RegisterPendingLocked(next_key, active_key);
      if (purpose == ExecutionReplacementPurpose::kBlend)
        blend_tokens_.emplace(next_key, std::move(token));
    }
    return result;
  }

  std::unique_ptr<ExecutionPreparedReplacement> PrepareScheduledReplacement(
      const TrajectoryDTO& trajectory) override {
    std::function<void()> before_prepare;
    {
      std::lock_guard lock(mutex_);
      ++prepared_replacements_;
      before_prepare = before_prepare_;
    }
    if (before_prepare) before_prepare();
    return IExecutionPort::PrepareScheduledReplacement(trajectory);
  }

  /// As the real port: with a send clock set, `latest_send_ns` is read at the
  /// send, before admission; once passed the send is refused unsent.
  ExecutionPortCommandResultDTO ReplaceScheduledPrepared(
      const ControllerGoalId& active_key, const ControllerGoalId& next_key,
      ExecutionPreparedReplacement& prepared, const double origin_s,
      const ExecutionReplacementStartDTO& start, const std::optional<TimePoint> latest_send_ns,
      ExecutionReplacementPurpose purpose,
      std::shared_ptr<ExecutionDispatchToken> token = {}) override {
    const IClock* clock = nullptr;
    std::function<void()> before_send;
    {
      std::lock_guard lock(mutex_);
      last_latest_send_ns_ = latest_send_ns;
      clock = send_clock_;
      before_send = before_prepared_send_;
    }
    if (before_send) before_send();
    if (clock && latest_send_ns && clock->now() > *latest_send_ns) {
      return {ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kStaleKey,
              MakeError(ErrorCode::kExecutionRejected,
                        ErrorReason::motion_replacement_join_origin_expired)};
    }
    return IExecutionPort::ReplaceScheduledPrepared(active_key, next_key, prepared, origin_s, start,
                                                    latest_send_ns, purpose, std::move(token));
  }

  ExecutionPortCommandResultDTO Cancel(const ControllerGoalId& key, std::chrono::steady_clock::time_point = std::chrono::steady_clock::time_point::max()) override {
    std::lock_guard lock(mutex_);
    commands_.emplace_back(CancelCall{key});
    const bool scripted = !queued_results_.empty();
    auto result = NextResultLocked();
    if (result.dispatch == ExecutionPortDispatch::kNotDispatched) return result;
    const auto goal = goals_.find(key);
    if (goal != goals_.end() && goal->second.binding_epoch == readiness_.binding_epoch &&
        goal->second.phase != ExecutionGoalPhase::kTerminal) {
      RequestCancelLocked(goal->second);
      if (!scripted && goal->second.phase == ExecutionGoalPhase::kPending)
        result.dispatch = ExecutionPortDispatch::kEffectUncertain;
    }
    return result;
  }

  ExecutionPortCommandResultDTO SetScale(double value, std::uint64_t sequence) override {
    std::lock_guard lock(mutex_);
    if (!IsLatestScaleSequence(sequence))
      return {ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kStaleKey, std::nullopt};
    commands_.emplace_back(SetScaleCall{value});
    const auto result = NextResultLocked();
    if (result.dispatch != ExecutionPortDispatch::kNotDispatched) last_scale_ = value;
    return result;
  }

  ScaleSnapshot SnapshotScaleAfterFence(std::chrono::steady_clock::time_point) override {
    std::lock_guard lock(mutex_);
    return last_scale_ ? ScaleSnapshot{ScaleSnapshot::Status::kFactor, *last_scale_}
                       : ScaleSnapshot{ScaleSnapshot::Status::kNoPriorFactor, 0.0};
  }

  std::optional<ExecutionGoalObservationDTO> ReadGoal(
      const ControllerGoalId& key) const override {
    std::lock_guard lock(mutex_);
    const auto it = goals_.find(key);
    if (it == goals_.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  std::optional<ExecutionControllerSampleDTO> ReadSample() const override {
    std::lock_guard lock(mutex_);
    if (on_read_sample_) on_read_sample_(sample_);
    return sample_;
  }

  ExecutionReadinessDTO ReadReadiness() const override {
    std::lock_guard lock(mutex_);
    return readiness_;
  }

  ExecutionTimingDTO ReadTiming() override {
    std::lock_guard lock(mutex_);
    ++timing_reads_;
    return timing_;
  }

  ExecutionLaneFactsDTO ReadLaneFacts() const override {
    std::lock_guard lock(mutex_);
    return lane_facts_;
  }

  // --- Scripting ----------------------------------------------------------

  /// Results returned by the next commands, in order; `kDispatched` when empty.
  void QueueCommandResult(ExecutionPortCommandResultDTO result) {
    std::lock_guard lock(mutex_);
    queued_results_.push_back(std::move(result));
  }

  void SetGoalPhase(const ControllerGoalId& key, ExecutionGoalPhase phase,
                    std::optional<TimePoint> accepted_stamp_ns = std::nullopt) {
    std::lock_guard lock(mutex_);
    auto& goal = GoalLocked(key);
    goal.phase = phase;
    if (accepted_stamp_ns.has_value()) {
      goal.accepted_stamp_ns = accepted_stamp_ns;
    }
    ObserveGoalResponseLocked(goal);
  }

  /// Script a terminal result. `preempted_by` is required with, and only
  /// meaningful for, `kPreemptedBy`.
  void FinishGoal(const ControllerGoalId& key, ExecutionGoalResult result,
                  std::optional<ControllerGoalId> preempted_by = std::nullopt,
                  std::optional<TimePoint> terminal_local_receipt_stamp = std::nullopt) {
    std::lock_guard lock(mutex_);
    auto& goal = GoalLocked(key);
    goal.phase = ExecutionGoalPhase::kTerminal;
    goal.result = result;
    goal.preempted_by = std::move(preempted_by);
    goal.terminal_local_receipt_stamp = terminal_local_receipt_stamp;
    ObserveGoalResponseLocked(goal);
    TrimLocked();
  }

  void SetGoal(ExecutionGoalObservationDTO goal) {
    std::lock_guard lock(mutex_);
    const auto key = goal.key;
    StoreLocked(key, std::move(goal));
    const auto found = goals_.find(key);
    if (found != goals_.end()) ObserveGoalResponseLocked(found->second);
  }

  /// Script the goal's latest action feedback.
  void SetGoalFeedback(const ControllerGoalId& key, ExecutionGoalFeedbackDTO feedback) {
    std::lock_guard lock(mutex_);
    GoalLocked(key).latest_feedback = std::move(feedback);
  }

  /// Script the time the cancel was actually sent. Does not end the goal.
  void MarkCancelSent(const ControllerGoalId& key, TimePoint local_stamp) {
    std::lock_guard lock(mutex_);
    GoalLocked(key).cancel_sent_local_stamp = local_stamp;
  }

  /// Script the receipt of a cancel acknowledgement. Does not end the goal.
  void AcknowledgeCancel(const ControllerGoalId& key, TimePoint local_receipt_stamp) {
    std::lock_guard lock(mutex_);
    GoalLocked(key).cancel_ack_local_receipt_stamp = local_receipt_stamp;
  }

  void SetSample(std::optional<ExecutionControllerSampleDTO> sample) {
    std::lock_guard lock(mutex_);
    sample_ = std::move(sample);
  }

  /// Runs inside every `ReadSample`, under the port lock, before the stored
  /// sample is returned; it may change the stored sample (e.g. a receipt that
  /// lands between a reader's clock read and its sample read). Must not call
  /// back into the port.
  void SetOnReadSample(std::function<void(std::optional<ExecutionControllerSampleDTO>&)> hook) {
    std::lock_guard lock(mutex_);
    on_read_sample_ = std::move(hook);
  }

  /// Runs at the start of every `Submit`, before the port lock and before the
  /// send's token is admitted, with that token: holds a send that is pending
  /// in its sender (e.g. until a Stop stage fenced it). Must not call back
  /// into the port.
  void SetBeforeSubmit(std::function<void(const std::shared_ptr<ExecutionDispatchToken>&)> hook) {
    std::lock_guard lock(mutex_);
    before_submit_ = std::move(hook);
  }

  /// The clock a prepared scheduled send reads its deadline on, and a hook
  /// run just before that read (e.g. to spend time after the caller's check).
  /// Must not call back into the port.
  void SetPreparedSendClock(const IClock* clock, std::function<void()> before_send = {}) {
    std::lock_guard lock(mutex_);
    send_clock_ = clock;
    before_prepared_send_ = std::move(before_send);
  }

  /// Runs inside every `PrepareScheduledReplacement`, outside the port lock
  /// (e.g. to spend build time, or to Stop during the build).
  void SetBeforePrepare(std::function<void()> hook) {
    std::lock_guard lock(mutex_);
    before_prepare_ = std::move(hook);
  }

  void SetReadiness(ExecutionReadinessDTO readiness) {
    std::lock_guard lock(mutex_);
    readiness_ = readiness;
  }

  void SetTiming(ExecutionTimingDTO timing) {
    std::lock_guard lock(mutex_);
    timing_ = timing;
  }

  /// Scripted lane facts, including the controller joint order that scripted
  /// samples must follow. Not checked against submitted trajectories.
  void SetLaneFacts(ExecutionLaneFactsDTO facts) {
    std::lock_guard lock(mutex_);
    lane_facts_ = std::move(facts);
  }

  // --- Inspection ---------------------------------------------------------

  [[nodiscard]] std::vector<Command> commands() const {
    std::lock_guard lock(mutex_);
    return commands_;
  }

  /// Mechanism sends, including deferred sends and automatic handoff. Public
  /// command calls remain separately visible in commands().
  [[nodiscard]] std::vector<ControllerGoalId> cancel_sends() const {
    std::lock_guard lock(mutex_);
    return cancel_sends_;
  }

  [[nodiscard]] std::size_t timing_reads() const {
    std::lock_guard lock(mutex_);
    return timing_reads_;
  }

  [[nodiscard]] std::size_t prepared_replacements() const {
    std::lock_guard lock(mutex_);
    return prepared_replacements_;
  }

  [[nodiscard]] std::optional<TimePoint> last_latest_send_ns() const {
    std::lock_guard lock(mutex_);
    return last_latest_send_ns_;
  }

 private:
  /// The ring is full when every record is still unfinished; a new goal is
  /// then refused as not ready instead of dropping a goal Core may still need.
  bool RingFullLocked() const {
    return std::count_if(goals_.begin(), goals_.end(), [](const auto& entry) {
             return entry.second.phase != ExecutionGoalPhase::kTerminal;
           }) >= static_cast<std::ptrdiff_t>(kExecutionGoalRecordCapacity);
  }

  /// The real port's own refusals of a new goal, in its order
  /// (Ros2ControlExecutionBackend::SendGoal; C13): a key already used, a
  /// binding not active and bound, every record unfinished.
  std::optional<ExecutionPortCommandResultDTO> RefusedLocked(const ControllerGoalId& key) const {
    if (goals_.find(key) != goals_.end())
      return ExecutionPortCommandResultDTO{ExecutionPortDispatch::kNotDispatched,
                                           ExecutionPortRefusal::kStaleKey, std::nullopt};
    if (!readiness_.controller_bound || !readiness_.controller_active ||
        !readiness_.hardware_active || RingFullLocked())
      return NotReady();
    return std::nullopt;
  }

  static ExecutionPortCommandResultDTO NotReady() {
    return ExecutionPortCommandResultDTO{ExecutionPortDispatch::kNotDispatched,
                                         ExecutionPortRefusal::kNotReady, std::nullopt};
  }

  ExecutionPortCommandResultDTO NextResultLocked() {
    if (queued_results_.empty()) {
      return ExecutionPortCommandResultDTO{ExecutionPortDispatch::kDispatched, std::nullopt,
                                           std::nullopt};
    }
    auto result = std::move(queued_results_.front());
    queued_results_.erase(queued_results_.begin());
    return result;
  }

  void RequestCancelLocked(const ExecutionGoalObservationDTO& goal) {
    auto& sent = cancel_attempts_[goal.key];
    if (!sent && goal.phase != ExecutionGoalPhase::kPending) {
      sent = true;
      cancel_sends_.push_back(goal.key);
    }
  }

  void ObserveGoalResponseLocked(const ExecutionGoalObservationDTO& goal) {
    const auto blend = blend_tokens_.find(goal.key);
    if (blend != blend_tokens_.end() && blend->second && goal.binding_epoch == readiness_.binding_epoch) {
      if (goal.accepted_stamp_ns)
        blend->second->ObserveBlendResponse(true);
      else if (goal.phase == ExecutionGoalPhase::kTerminal &&
               goal.result == ExecutionGoalResult::kRejected)
        blend->second->ObserveBlendResponse(false);
    }
    if (goal.phase == ExecutionGoalPhase::kPending) return;
    if (goal.phase != ExecutionGoalPhase::kTerminal) {
      if (goal.binding_epoch == readiness_.binding_epoch && cancel_attempts_.contains(goal.key))
        RequestCancelLocked(goal);
      return;
    }
    const auto attempt = cancel_attempts_.extract(goal.key);
    if (attempt.empty() || attempt.mapped() || goal.result != ExecutionGoalResult::kRejected ||
        goal.binding_epoch != readiness_.binding_epoch)
      return;
    const auto predecessor = predecessors_.find(goal.key);
    if (predecessor == predecessors_.end()) return;
    const auto restored = std::find_if(
        record_order_.rbegin(), record_order_.rend(), [&](const auto& key) {
          const auto& candidate = goals_.at(key);
          return candidate.binding_epoch == goal.binding_epoch &&
                 candidate.phase != ExecutionGoalPhase::kTerminal;
        });
    if (restored != record_order_.rend() && *restored == predecessor->second)
      RequestCancelLocked(goals_.at(*restored));
  }

  void RegisterPendingLocked(const ControllerGoalId& key,
                             std::optional<ControllerGoalId> predecessor = std::nullopt) {
    ExecutionGoalObservationDTO goal;
    goal.key = key;
    goal.mechanism_goal_id = TestMechanismGoalId(++mechanism_goal_counter_);
    goal.binding_epoch = readiness_.binding_epoch;
    goal.phase = ExecutionGoalPhase::kPending;
    if (predecessor) predecessors_.emplace(key, *predecessor);
    StoreLocked(key, std::move(goal));
  }

  ExecutionGoalObservationDTO& GoalLocked(const ControllerGoalId& key) {
    if (goals_.find(key) == goals_.end()) {
      ExecutionGoalObservationDTO goal;
      goal.key = key;
      goal.binding_epoch = readiness_.binding_epoch;
      StoreLocked(key, std::move(goal));
    }
    return goals_.at(key);
  }

  /// Insert or replace a record; a new key joins the ring as the newest.
  void StoreLocked(const ControllerGoalId& key, ExecutionGoalObservationDTO goal) {
    if (goals_.insert_or_assign(key, std::move(goal)).second) {
      record_order_.push_back(key);
    }
    TrimLocked();
  }

  /// Drop the oldest terminal records beyond the ring capacity.
  void TrimLocked() {
    while (goals_.size() > kExecutionGoalRecordCapacity) {
      const auto oldest_terminal =
          std::find_if(record_order_.begin(), record_order_.end(), [this](const auto& key) {
            return goals_.at(key).phase == ExecutionGoalPhase::kTerminal;
          });
      if (oldest_terminal == record_order_.end()) {
        return;
      }
      predecessors_.erase(*oldest_terminal);
      cancel_attempts_.erase(*oldest_terminal);
      blend_tokens_.erase(*oldest_terminal);
      goals_.erase(*oldest_terminal);
      record_order_.erase(oldest_terminal);
    }
  }

  mutable std::mutex mutex_;
  std::optional<double> last_scale_;
  std::vector<Command> commands_;
  std::vector<ExecutionPortCommandResultDTO> queued_results_;
  std::map<ControllerGoalId, ExecutionGoalObservationDTO> goals_;
  std::map<ControllerGoalId, ControllerGoalId> predecessors_;
  std::map<ControllerGoalId, bool> cancel_attempts_;
  std::map<ControllerGoalId, std::shared_ptr<ExecutionDispatchToken>> blend_tokens_;
  std::vector<ControllerGoalId> cancel_sends_;
  /// Keys of `goals_`, oldest first.
  std::deque<ControllerGoalId> record_order_;
  mutable std::optional<ExecutionControllerSampleDTO> sample_;
  std::function<void(std::optional<ExecutionControllerSampleDTO>&)> on_read_sample_;
  std::function<void(const std::shared_ptr<ExecutionDispatchToken>&)> before_submit_;
  ExecutionReadinessDTO readiness_{true, true, true, ExecutionBindingEpoch{1U}};
  ExecutionTimingDTO timing_{};
  ExecutionLaneFactsDTO lane_facts_{};
  std::size_t timing_reads_{0U};
  std::uint64_t mechanism_goal_counter_{0U};
  std::size_t prepared_replacements_{0U};
  std::optional<TimePoint> last_latest_send_ns_;
  const IClock* send_clock_{nullptr};
  std::function<void()> before_prepared_send_;
  std::function<void()> before_prepare_;
};

}  // namespace manyforge::core::testing
