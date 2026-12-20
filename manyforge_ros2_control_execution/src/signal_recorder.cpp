#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>
#include <span>
#include <utility>
#include <sys/eventfd.h>
#include <unistd.h>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/operation_member_id_json.hpp>
#include <manyforge_ros2_control_execution/signal_recorder.hpp>

namespace manyforge::ros2_control_execution {
namespace {
using V = content_identity::CanonicalValue;
V number(double value) {
  // JSON has one zero; preserve the captured IEEE value until export.
  return V(value == 0.0 ? 0.0 : value);
}
V ns(core::TimePoint n) {
  return n >= 0 ? content_identity::nonnegative_int64_value(n)
                : V(std::to_string(n));
}
V count(std::uint64_t n) {
  // Strong identities span uint64: preserve safe-number bytes and use exact
  // canonical decimal text above the I-JSON integer boundary, never saturate.
  return n <= 9007199254740991ULL ? V(static_cast<double>(n))
                                  : V(std::to_string(n));
}
V numbers(std::span<const double> input) {
  V::Array out;
  out.reserve(input.size());
  for (double value : input)
    out.emplace_back(number(value));
  return V(std::move(out));
}
V optional_time(const std::optional<core::TimePoint> &value) {
  return value ? ns(*value) : V(nullptr);
}
V key_value(const SignalRecorder::Token &t) {
  return V(
      V::Object{{"action", V(t.action)},
                {"binding_epoch", count(t.epoch.value())},
                {"controller_goal_id", core::ControllerGoalIdValue(t.key)}});
}
V replacement_policy(bool replacement,
                     const std::optional<core::ExecutionReplacementStartDTO> &start) {
  if (!replacement) return V(nullptr);
  V experiment(nullptr);
  if (start && start->experiment) {
    const auto &e = *start->experiment;
    experiment = V(V::Object{
        {"producer_policy", V(nullptr)},
        {"release_policy", V(e.release_local_ns ? "timer" : "immediate")},
        {"release_hold", V(e.release_hold == core::ExecutionReleaseHold::kHeld ? "held" :
                           e.release_hold == core::ExecutionReleaseHold::kMissed ? "missed" :
                           e.release_hold == core::ExecutionReleaseHold::kDeadline ? "deadline" : "none")},
        {"stamp_policy", V(e.midtick_stamp ? "midtick" : "grid")},
        {"payload_policy", V(e.spring_back_fast ? "spring_back_fast_v0" :
                             e.v0_payload ? "v0" : "v6_prefix")},
        {"start_allowance_override", V(e.start_allowance_override)},
        {"start_allowance_ns", ns(e.start_allowance_ns)},
        {"factor", number(e.factor)}});
  }
  return V(V::Object{{"schedule", V(start ? "controller_stamp" : "immediate")},
                    {"controller_time_reference", V(nullptr)},
                    {"experiment", std::move(experiment)}});
}
std::size_t payload_bytes(const SignalRecorder::Goal &g) {
  std::size_t bytes =
      sizeof(g) + g.trajectory.header.frame_id.capacity() +
      g.trajectory.joint_names.capacity() * sizeof(std::string) +
      g.trajectory.points.capacity() *
          sizeof(trajectory_msgs::msg::JointTrajectoryPoint) +
      g.goal_tolerance.capacity() * sizeof(control_msgs::msg::JointTolerance) +
      g.path_tolerance.capacity() * sizeof(control_msgs::msg::JointTolerance);
  for (const auto &name : g.trajectory.joint_names)
    bytes += name.capacity();
  for (const auto &tolerance : g.goal_tolerance)
    bytes += tolerance.name.capacity();
  for (const auto &tolerance : g.path_tolerance)
    bytes += tolerance.name.capacity();
  for (const auto &p : g.trajectory.points)
    bytes +=
        sizeof(double) * (p.positions.capacity() + p.velocities.capacity() +
                          p.accelerations.capacity() + p.effort.capacity());
  return bytes;
}
V goal_value(const SignalRecorder::Goal &g) {
  V::Array names, points;
  for (const auto &name : g.trajectory.joint_names)
    names.emplace_back(name);
  points.reserve(g.trajectory.points.size());
  for (const auto &p : g.trajectory.points)
    points.emplace_back(V::Object{
        {"time_sec", V(static_cast<double>(p.time_from_start.sec))},
        {"time_nanosec", V(static_cast<double>(p.time_from_start.nanosec))},
        {"p", numbers(p.positions)},
        {"v", numbers(p.velocities)},
        {"a", numbers(p.accelerations)},
        {"effort", numbers(p.effort)}});
  return V(V::Object{
      {"header",
       V(V::Object{
           {"sec", V(static_cast<double>(g.trajectory.header.stamp.sec))},
           {"nanosec",
            V(static_cast<double>(g.trajectory.header.stamp.nanosec))},
           {"frame_id", V(g.trajectory.header.frame_id)}})},
      {"joint_names", V(std::move(names))},
      {"points", V(std::move(points))}});
}
} // namespace
bool SignalRecorder::Matches(const Token &a, const Token &b) noexcept {
  return a.action == b.action && a.epoch == b.epoch && a.key == b.key;
}
std::shared_ptr<void> SignalRecorder::Charge(std::size_t bytes) {
  constexpr std::size_t limit = 2U * kGoalBytes;
  auto current = allocated_->load();
  do {
    if (bytes > limit || current > limit - bytes)
      return {};
  } while (!allocated_->compare_exchange_weak(current, current + bytes));
  return std::shared_ptr<void>(
      allocated_.get(),
      [counter = allocated_, bytes](void *) { counter->fetch_sub(bytes); });
}
void SignalRecorder::Preregister(
    const std::string &action, core::ExecutionBindingEpoch epoch,
    const core::ControllerGoalId &key,
    const core::PreparedOperationParticipantDTO &p) noexcept {
  try {
    const auto bounded = [](const std::string &s) { return s.size() <= 2048U; };
    if (!bounded(action) || !bounded(p.program_binding_id.value()) ||
        !bounded(p.controllable_component_id.value())) {
      ++failures_;
      return;
    }
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      ++failures_;
      return;
    }
    Token token{action, epoch, key, {}};
    Context context{p.operation_id,
                    p.participant_id,
                    p.program_run_id,
                    p.program_binding_id.value(),
                    p.controllable_component_id.value(),
                    p.operation_revision.value()};
    for (auto &pending : pending_)
      if (Matches(pending.token, token)) {
        pending.context = std::move(context);
        return;
      }
    if (pending_.size() == kGoalLimit) {
      pending_.pop_front();
      ++omitted_;
    }
    pending_.push_back({std::move(token), std::move(context)});
  } catch (...) {
    ++failures_;
  }
}
void SignalRecorder::Evict(Garbage &garbage) {
  auto &entry = goals_.front();
  if (entry.payload)
    garbage.push_back(std::move(entry.payload));
  goal_bytes_ -= entry.bytes;
  goals_.pop_front();
  ++evicted_;
}
SignalRecorder::TokenPtr SignalRecorder::Begin(
    const std::string &action, core::ExecutionBindingEpoch epoch,
    const core::ControllerGoalId &key, const TokenPtr &predecessor,
    core::TimePoint attempted_at, Garbage &garbage) noexcept {
  try {
    if (action.size() > 2048U) {
      ++failures_;
      return {};
    }
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      ++failures_;
      return {};
    }
    Token token{action, epoch, key, {}};
    for (auto it = pending_.begin(); it != pending_.end(); ++it)
      if (Matches(it->token, token)) {
        token.context = std::move(it->context);
        pending_.erase(it);
        break;
      }
    if (!token.context && predecessor && predecessor->epoch == epoch &&
        predecessor->action == action &&
        predecessor->key.participant() == key.participant() &&
        predecessor->key.generation + 1U == key.generation)
      token.context = predecessor->context;
    token.allocation_charge = Charge(64U * 1024U);
    if (!token.allocation_charge) {
      ++omitted_;
      return {};
    }
    auto pointer = std::make_shared<const Token>(std::move(token));
    // Count- and string-bounded metadata reservation includes token/context,
    // observation identities and allocator overhead. Payload is charged by
    // capacity.
    constexpr std::size_t metadata_bytes = 64U * 1024U;
    while (!goals_.empty() && (goals_.size() >= kGoalLimit ||
                               metadata_bytes > kGoalBytes - goal_bytes_))
      Evict(garbage);
    Entry entry{};
    entry.token = pointer;
    entry.context = pointer->context;
    entry.predecessor = predecessor;
    entry.attempted_at = attempted_at;
    entry.bytes = metadata_bytes;
    entry.facts.key = key;
    entry.facts.binding_epoch = epoch;
    goals_.push_back(std::move(entry));
    goal_bytes_ += metadata_bytes;
    return pointer;
  } catch (...) {
    ++failures_;
    return {};
  }
}
void SignalRecorder::Attach(const TokenPtr &token, Goal &&goal,
                                 core::TimePoint returned_at,
                                 core::ExecutionPortDispatch disposition,
                                 Garbage &garbage, bool replacement,
                                 const std::optional<core::ExecutionReplacementStartDTO> &start) noexcept {
  if (!token)
    return;
  try {
    const auto bytes = payload_bytes(goal);
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      ++failures_;
      return;
    }
    auto find = [&] {
      return std::find_if(goals_.begin(), goals_.end(),
                          [&](const Entry &e) { return e.token == token; });
    };
    auto it = find();
    if (it == goals_.end()) {
      ++omitted_;
      return;
    }
    it->returned_at = returned_at;
    it->disposition = disposition;
    it->replacement = replacement;
    it->replacement_start = start;
    if (bytes > kGoalBytes - it->bytes) {
      ++omitted_;
      return;
    }
    while (bytes > kGoalBytes - goal_bytes_ && goals_.front().token != token) {
      Evict(garbage);
      it = find();
    }
    if (bytes > kGoalBytes - goal_bytes_) {
      ++omitted_;
      return;
    }
    auto charge = Charge(bytes);
    if (!charge) {
      ++omitted_;
      return;
    }
    auto payload = std::shared_ptr<const Goal>(
        new Goal(std::move(goal)),
        [charge = std::move(charge)](const Goal *value) {
          (void)charge;
          delete value;
        });
    it->payload = std::move(payload);
    it->bytes += bytes;
    goal_bytes_ += bytes;
  } catch (...) {
    ++failures_;
  }
}
void SignalRecorder::Observe(
    const TokenPtr &token,
    const core::ExecutionGoalObservationDTO &facts) noexcept {
  if (!token)
    return;
  try {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      ++failures_;
      return;
    }
    for (auto &e : goals_)
      if (e.token == token) {
        e.facts.mechanism_goal_id = facts.mechanism_goal_id;
        e.facts.phase = facts.phase;
        e.facts.result = facts.result;
        e.facts.accepted_stamp_ns = facts.accepted_stamp_ns;
        e.facts.terminal_local_receipt_stamp =
            facts.terminal_local_receipt_stamp;
        if (!e.first_own_feedback && facts.latest_feedback)
          e.first_own_feedback = facts.latest_feedback->local_receipt_stamp_ns;
        return;
      }
  } catch (...) {
    ++failures_;
  }
}
// --- Signal rings ----------------------------------------------------------
void SeqRing::Allocate(std::size_t rows, std::size_t row_words) {
  words_ = std::make_unique<std::atomic<std::uint64_t>[]>(rows * (row_words + 1U));
  rows_ = rows;
  row_words_ = row_words;
  next_.store(0U, std::memory_order_relaxed);
}
// A row's first word is its sequence stamp: 2 x index + 1 while a writer
// fills it, 2 x index + 2 once complete. A reader accepts a row only when the
// stamp it names is the same before and after the copy.
std::uint64_t SeqRing::Write(std::span<const std::uint64_t> row) noexcept {
  const auto index = next_.fetch_add(1U, std::memory_order_acq_rel);
  auto *base = &words_[(index % rows_) * (row_words_ + 1U)];
  base[0].store(2U * index + 1U, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  for (std::size_t i = 0; i < row_words_; ++i)
    base[1U + i].store(row[i], std::memory_order_relaxed);
  base[0].store(2U * index + 2U, std::memory_order_release);
  return index;
}
bool SeqRing::Read(std::uint64_t index, std::span<std::uint64_t> out) const noexcept {
  if (rows_ == 0U || index >= Written())
    return false;
  const auto *base = &words_[(index % rows_) * (row_words_ + 1U)];
  const auto expected = 2U * index + 2U;
  if (base[0].load(std::memory_order_acquire) != expected)
    return false;
  for (std::size_t i = 0; i < row_words_; ++i)
    out[i] = base[1U + i].load(std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_acquire);
  return base[0].load(std::memory_order_relaxed) == expected;
}

std::string_view to_string(SignalTrigger kind) noexcept {
  switch (kind) {
  case SignalTrigger::kStop: return "stop";
  case SignalTrigger::kEmergencyStop: return "emergency_stop";
  case SignalTrigger::kProtectiveStop: return "protective_stop";
  case SignalTrigger::kControllerFault: return "controller_fault";
  case SignalTrigger::kGoalAborted: return "goal_aborted";
  case SignalTrigger::kGoalRejected: return "goal_rejected";
  case SignalTrigger::kOperatorMark: return "operator_mark";
  }
  return "unknown";
}
std::string_view to_string(SignalSectionKind kind) noexcept {
  switch (kind) {
  case SignalSectionKind::kArm: return "arm";
  case SignalSectionKind::kGripper: return "gripper";
  case SignalSectionKind::kIo: return "io";
  case SignalSectionKind::kStop: return "stop";
  case SignalSectionKind::kSpeedOverride: return "speed_override";
  }
  return "unknown";
}

namespace {
constexpr std::size_t kTriggerHeadWords = 6U; // kind, stamp, a, b, c, reason bytes
constexpr std::size_t kTriggerReasonWords = SignalRecorder::kReasonBytes / sizeof(std::uint64_t);
constexpr std::size_t kTriggerWords = kTriggerHeadWords + kTriggerReasonWords;
constexpr std::size_t kStopWords = 6U;  // stamp, kind, section, newest sample index, operation, ordinal<<32|generation
constexpr std::size_t kScaleWords = 4U; // stamp, section, epoch, factor
constexpr std::uint64_t kNoRow = ~0ULL;

std::uint64_t Bits(double value) noexcept { return std::bit_cast<std::uint64_t>(value); }
double Real(std::uint64_t bits) noexcept { return std::bit_cast<double>(bits); }
std::size_t RowsFor(double rate_hz, double seconds) {
  if (!(rate_hz > 0.0) || !std::isfinite(rate_hz))
    throw core::ProblemError("signal_recorder.rate", core::ProblemKind::out_of_range);
  return static_cast<std::size_t>(std::ceil(seconds * rate_hz * SignalRecorder::kRateHeadroom));
}
void Le64(std::vector<std::byte> &out, std::uint64_t word) {
  for (unsigned shift = 0; shift < 64U; shift += 8U)
    out.push_back(static_cast<std::byte>((word >> shift) & 0xFFU));
}
} // namespace

SignalRecorder::SignalRecorder() {
  stops_.Allocate(kStopRows, kStopWords);
  scales_.Allocate(kScaleRows, kScaleWords);
  triggers_.Allocate(kTriggerSlots, kTriggerWords);
  wake_fd_ = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
  if (wake_fd_ < 0)
    throw core::ProblemError("signal_recorder.wake", core::ProblemKind::unavailable);
}
SignalRecorder::~SignalRecorder() { ::close(wake_fd_); }
void SignalRecorder::ClearWake() noexcept {
  std::uint64_t value = 0;
  // Nonblocking: nothing to read is the same as read.
  const auto taken = ::read(wake_fd_, &value, sizeof(value));
  static_cast<void>(taken);
}
std::optional<core::TimePoint> SignalRecorder::NextDue() {
  std::lock_guard lock(collect_mutex_);
  if (!open_)
    return std::nullopt;
  return open_->end_ns;
}

SignalRecorder::SectionPtr SignalRecorder::AddSection(std::string_view name, SignalSectionKind kind,
                                                     std::vector<std::string> joints,
                                                     std::size_t signals, double rate_hz,
                                                     std::size_t rows, std::size_t row_words) {
  if (name.empty() || name.size() > kActionBytes)
    throw core::ProblemError("signal_recorder.section", core::ProblemKind::invalid_value);
  std::lock_guard lock(sections_mutex_);
  std::erase_if(sections_, [](const auto &weak) { return weak.expired(); });
  for (const auto &weak : sections_) {
    auto have = weak.lock();
    if (have && have->name == name && have->kind == kind && have->joint_names == joints &&
        have->signals == signals && have->rate_hz == rate_hz &&
        have->ring.rows() == std::max<std::size_t>(rows, 2U))
      return have;
  }
  auto section = std::make_shared<Section>();
  section->id = next_section_id_++;
  section->name = std::string(name);
  section->kind = kind;
  section->joint_names = std::move(joints);
  section->signals = signals;
  section->rate_hz = rate_hz;
  section->ring.Allocate(std::max<std::size_t>(rows, 2U), row_words);
  sections_.push_back(section);
  return section;
}
std::vector<SignalRecorder::SectionPtr> SignalRecorder::LiveSections() const {
  std::vector<SectionPtr> live;
  std::lock_guard lock(sections_mutex_);
  live.reserve(sections_.size());
  for (const auto &weak : sections_)
    if (auto section = weak.lock())
      live.push_back(std::move(section));
  return live;
}
SignalRecorder::SectionPtr SignalRecorder::ConfigureArm(std::string_view action,
                                                       std::span<const std::string> joint_names,
                                                       double state_rate_hz) {
  if (joint_names.empty() || joint_names.size() > kTraceJoints)
    throw core::ProblemError("signal_recorder.joint_names", core::ProblemKind::out_of_range);
  return AddSection(action, SignalSectionKind::kArm,
                    std::vector<std::string>(joint_names.begin(), joint_names.end()), 0U,
                    state_rate_hz, RowsFor(state_rate_hz, kPreSeconds + kPostSeconds),
                    kArmHeadWords + kVectors * joint_names.size());
}
SignalRecorder::SectionPtr SignalRecorder::ConfigureGripper(std::string_view name,
                                                           double feedback_rate_hz) {
  return AddSection(name, SignalSectionKind::kGripper, {}, 1U, feedback_rate_hz,
                    RowsFor(feedback_rate_hz, kPreSeconds + kPostSeconds), 4U);
}
SignalRecorder::SectionPtr SignalRecorder::ConfigureIo(std::string_view name,
                                                      std::vector<std::string> signal_names,
                                                      double periodic_rows_per_second,
                                                      std::size_t event_rows) {
  if (signal_names.empty())
    throw core::ProblemError("signal_recorder.signals", core::ProblemKind::out_of_range);
  const auto count = signal_names.size();
  const auto periodic_rows = periodic_rows_per_second == 0.0 && event_rows != 0U
                                 ? 0U
                                 : RowsFor(periodic_rows_per_second, kPreSeconds + kPostSeconds);
  return AddSection(name, SignalSectionKind::kIo, std::move(signal_names), count,
                    periodic_rows_per_second, periodic_rows + event_rows, 3U);
}
std::size_t SignalRecorder::RingBytes() const noexcept {
  std::size_t bytes = stops_.bytes() + scales_.bytes() + triggers_.bytes();
  std::lock_guard lock(sections_mutex_);
  for (const auto &weak : sections_)
    if (const auto section = weak.lock())
      bytes += section->ring.bytes();
  return bytes;
}

// Controller-state callback path: one fixed copy into a reserved row.
void SignalRecorder::Sample(Section &section,
                            const core::ExecutionControllerSampleDTO &sample) noexcept {
  const auto joints = section.joint_names.size();
  const std::array<const std::vector<double> *, kVectors> vectors{
      &sample.reference_positions_rad,
      &sample.reference_velocities_rad_s,
      &sample.reference_accelerations_rad_s2,
      &sample.command_positions_rad,
      sample.command_velocities_rad_s ? &*sample.command_velocities_rad_s : nullptr,
      &sample.measured_positions_rad,
      sample.measured_velocities_rad_s ? &*sample.measured_velocities_rad_s : nullptr};
  // A vector is the binding's joints, empty, or absent.
  for (const auto *vector : vectors)
    if (vector && !vector->empty() && vector->size() != joints) {
      failures_.fetch_add(1U, std::memory_order_relaxed);
      return;
    }
  std::array<std::uint64_t, kArmHeadWords + kVectors * kTraceJoints> row{};
  std::uint64_t flags = sample.applied_factor ? (1ULL << 14U) : 0ULL;
  for (std::size_t i = 0; i < kVectors; ++i) {
    // 0 absent, 1 present, 2 present and empty.
    const std::uint64_t state = !vectors[i] ? 0ULL : vectors[i]->empty() ? 2ULL : 1ULL;
    flags |= state << (2U * i);
    if (state == 1ULL)
      for (std::size_t j = 0; j < joints; ++j)
        row[kArmHeadWords + i * joints + j] = Bits((*vectors[i])[j]);
  }
  row[0] = static_cast<std::uint64_t>(sample.local_receipt_stamp_ns);
  row[1] = static_cast<std::uint64_t>(sample.source_stamp_ns);
  row[2] = sample.binding_epoch.value();
  row[3] = Bits(sample.cursor_s);
  row[4] = Bits(sample.applied_factor.value_or(0.0));
  row[5] = flags;
  section.ring.Write({row.data(), section.ring.row_words()});
}
void SignalRecorder::PublishedScale(const Section &arm, core::ExecutionBindingEpoch epoch,
                                    core::TimePoint when, double value) noexcept {
  const std::array<std::uint64_t, kScaleWords> row{static_cast<std::uint64_t>(when), arm.id,
                                                   epoch.value(), Bits(value)};
  scales_.Write(row);
}
void SignalRecorder::GripperState(Section &section, core::TimePoint when, double position,
                                  double effort, std::uint64_t state) noexcept {
  const auto p = Bits(position), e = Bits(effort);
  if (section.has_last.load(std::memory_order_acquire) &&
      section.last_position.load(std::memory_order_relaxed) == p &&
      section.last_effort.load(std::memory_order_relaxed) == e &&
      section.last_state.load(std::memory_order_relaxed) == state)
    return;
  section.last_position.store(p, std::memory_order_relaxed);
  section.last_effort.store(e, std::memory_order_relaxed);
  section.last_state.store(state, std::memory_order_relaxed);
  section.has_last.store(true, std::memory_order_release);
  const std::array<std::uint64_t, 4U> row{static_cast<std::uint64_t>(when), p, e, state};
  section.ring.Write(row);
}
void SignalRecorder::IoChange(Section &bank, core::TimePoint when, std::uint32_t signal_index,
                              std::uint64_t value) noexcept {
  const std::array<std::uint64_t, 3U> row{static_cast<std::uint64_t>(when), signal_index, value};
  bank.ring.Write(row);
}
void SignalRecorder::RecordStop(const Section &arm, SignalStopKind kind,
                                const core::ControllerGoalId &key, core::TimePoint when) noexcept {
  const auto written = arm.ring.Written();
  const auto newest = written != 0U ? written - 1U : kNoRow;
  const std::uint64_t pair = (static_cast<std::uint64_t>(key.ordinal) << 32U) | key.generation;
  const std::array<std::uint64_t, kStopWords> row{static_cast<std::uint64_t>(when),
                                                  static_cast<std::uint64_t>(kind), arm.id, newest,
                                                  key.operation_id.value(), pair};
  stops_.Write(row);
  Trigger(SignalTrigger::kStop, when, key.operation_id.value(), pair, arm.id);
}
void SignalRecorder::Trigger(SignalTrigger kind, core::TimePoint when, std::uint64_t a,
                             std::uint64_t b, std::uint64_t c, std::string_view reason) noexcept {
  std::array<std::uint64_t, kTriggerWords> row{};
  const auto length = std::min(reason.size(), kReasonBytes);
  row[0] = static_cast<std::uint64_t>(kind);
  row[1] = static_cast<std::uint64_t>(when);
  row[2] = a;
  row[3] = b;
  row[4] = c;
  row[5] = length;
  for (std::size_t i = 0; i < length; ++i)
    row[kTriggerHeadWords + i / 8U] |= static_cast<std::uint64_t>(static_cast<unsigned char>(reason[i]))
                                       << (8U * (i % 8U));
  triggers_.Write(row);
  // Wakes the recorder lane: one nonblocking write; a counter at its maximum
  // is already readable.
  const std::uint64_t one = 1U;
  const auto written = ::write(wake_fd_, &one, sizeof(one));
  static_cast<void>(written);
}

void SignalRecorder::NoteNotSaved() noexcept {
  std::lock_guard lock(collect_mutex_);
  ++incidents_not_saved_;
}

// --- The recorder lane's step ---------------------------------------------
void SignalRecorder::Collect(core::TimePoint now, bool close_open,
                             std::vector<SignalRecording> &out) {
  // The sections are taken first: no second lock under collect_mutex_.
  const auto live = LiveSections();
  std::lock_guard lock(collect_mutex_);
  const auto post_ns = static_cast<core::TimePoint>(kPostSeconds * 1e9);
  // Triggers since the last step, oldest first; one overwritten before it was
  // taken is an incident not saved.
  const auto written = triggers_.Written();
  if (written > next_trigger_ + kTriggerSlots) {
    incidents_not_saved_ += written - kTriggerSlots - next_trigger_;
    next_trigger_ = written - kTriggerSlots;
  }
  std::array<std::uint64_t, kTriggerWords> row{};
  while (next_trigger_ < written) {
    if (!triggers_.Read(next_trigger_, row)) {
      // Still being written: the next step takes it. Overwritten: lost.
      if (triggers_.Oldest() > next_trigger_) {
        ++incidents_not_saved_;
        ++next_trigger_;
        continue;
      }
      break;
    }
    ++next_trigger_;
    SignalRecording::Trigger trigger;
    trigger.kind = static_cast<SignalTrigger>(row[0]);
    trigger.stamp_ns = static_cast<core::TimePoint>(row[1]);
    trigger.a = row[2];
    trigger.b = row[3];
    trigger.c = row[4];
    trigger.reason.resize(static_cast<std::size_t>(std::min<std::uint64_t>(row[5], kReasonBytes)));
    for (std::size_t i = 0; i < trigger.reason.size(); ++i)
      trigger.reason[i] = static_cast<char>((row[kTriggerHeadWords + i / 8U] >> (8U * (i % 8U))) & 0xFFU);
    const auto join = [&](Group &group) {
      if (trigger.stamp_ns > group.end_ns)
        return false;
      if (group.triggers.size() < kListedTriggers)
        group.triggers.push_back(trigger);
      else
        ++group.not_listed;
      return true;
    };
    const auto start = [&](std::optional<Group> &slot) {
      slot.emplace();
      slot->first_ns = trigger.stamp_ns;
      slot->end_ns = trigger.stamp_ns + post_ns;
      slot->triggers.push_back(trigger);
    };
    if (!open_)
      start(open_);
    else if (!join(*open_)) {
      if (!pending_group_)
        start(pending_group_);
      else if (!join(*pending_group_))
        ++incidents_not_saved_;
    }
  }
  const auto save = [&](Group &group, bool truncated) {
    auto recording = Extract(group, now, truncated, live);
    out.push_back(std::move(recording));
  };
  // A closed window is saved; the pending one then opens.
  while (open_ && (now >= open_->end_ns || close_open)) {
    const bool truncated = now < open_->end_ns;
    save(*open_, truncated);
    open_ = std::move(pending_group_);
    pending_group_.reset();
  }
}

SignalRecording SignalRecorder::Extract(const Group &group, core::TimePoint now, bool truncated,
                                        const std::vector<SectionPtr> &live_sections) {
  SignalRecording recording;
  recording.counter = ++recording_counter_;
  recording.triggers = group.triggers;
  recording.triggers_not_listed = group.not_listed;
  recording.incidents_not_saved = std::exchange(incidents_not_saved_, 0U);
  recording.truncated_tail = truncated;
  recording.window_begin_ns = group.first_ns - static_cast<core::TimePoint>(kPreSeconds * 1e9);
  recording.window_end_ns = truncated ? std::max(now, group.first_ns) : group.end_ns;
  // One block per section, then the Stop-instant rows and the speed override.
  struct Rows {
    std::vector<std::vector<std::uint64_t>> rows;
    std::uint64_t dropped{};
    bool wrapped{};
  };
  // A change section (gripper, I/O) also keeps each signal's newest row
  // before the window: its value at the window's start, stamped before
  // `window_begin_ns` (a signal steady through the window has no other row).
  // `initial_signals`: 0 for a sampled section, 1 for a gripper, the signal
  // count of an I/O bank (its rows name the signal in word 1).
  const auto copy = [&](const SeqRing &ring, std::size_t initial_signals) {
    Rows result;
    const auto words = ring.row_words();
    const auto written = ring.Written();
    const auto oldest = ring.Oldest();
    std::vector<std::uint64_t> row(words);
    std::vector<bool> initial_taken(initial_signals, false);
    auto initial_left = initial_signals;
    bool reached_older = false;
    for (std::uint64_t index = written; index > oldest;) {
      --index;
      if (!ring.Read(index, row)) {
        // Overwritten since the copy began: it and everything older is gone.
        if (index < ring.Oldest())
          break;
        ++result.dropped; // a writer still filling it
        continue;
      }
      const auto stamp = static_cast<core::TimePoint>(row[0]);
      if (stamp > recording.window_end_ns)
        continue;
      if (stamp < recording.window_begin_ns) {
        reached_older = true;
        if (initial_left == 0U)
          break;
        const auto signal = initial_signals == 1U ? 0U : row[1];
        if (signal < initial_taken.size() && !initial_taken[signal]) {
          initial_taken[signal] = true;
          --initial_left;
          result.rows.push_back(row);
        }
        continue;
      }
      result.rows.push_back(row);
    }
    std::reverse(result.rows.begin(), result.rows.end());
    // The window reaches further back than the ring still holds.
    result.wrapped = !reached_older && ring.Oldest() > 0U;
    return result;
  };
  struct Packed {
    SignalRecording::Block block;
    Rows rows;
  };
  std::vector<Packed> packed;
  for (const auto &live : live_sections) {
    const auto &section = *live;
    Packed item;
    item.block.section_id = section.id;
    item.block.name = section.name;
    item.block.kind = section.kind;
    item.block.joint_names = section.joint_names;
    item.block.stride_bytes = section.ring.row_words() * 8U;
    if (section.kind == SignalSectionKind::kArm) {
      item.block.fields = {{"local_receipt_stamp_ns", "i64"}, {"source_stamp_ns", "i64"},
                           {"binding_epoch", "u64"},          {"cursor_s", "f64"},
                           {"applied_factor", "f64"},         {"flags", "u64"}};
      for (const char *vector : {"reference_p", "reference_v", "reference_a", "commanded_p",
                                 "commanded_v", "measured_p", "measured_v"})
        for (std::size_t j = 0; j < section.joint_names.size(); ++j)
          item.block.fields.push_back({std::string(vector) + "[" + std::to_string(j) + "]", "f64"});
    } else if (section.kind == SignalSectionKind::kGripper) {
      item.block.fields = {{"local_receipt_stamp_ns", "i64"}, {"position", "f64"},
                           {"effort", "f64"}, {"command_id", "u64"}};
    } else {
      item.block.fields = {{"local_receipt_stamp_ns", "i64"}, {"signal_index", "u64"},
                           {"value", "u64"}};
    }
    item.rows = copy(section.ring, section.kind == SignalSectionKind::kGripper ? 1U
                                   : section.kind == SignalSectionKind::kIo    ? section.signals
                                                                               : 0U);
    packed.push_back(std::move(item));
  }
  {
    Packed item;
    item.block.name = "stops";
    item.block.kind = SignalSectionKind::kStop;
    item.block.fields = {{"local_receipt_stamp_ns", "i64"}, {"stop_kind", "u64"},
                         {"section", "u64"},                {"newest_sample_index", "u64"},
                         {"operation_id", "u64"},           {"ordinal_generation", "u64"}};
    item.block.stride_bytes = kStopWords * 8U;
    item.rows = copy(stops_, 0U);
    packed.push_back(std::move(item));
  }
  {
    Packed item;
    item.block.name = "speed_override";
    item.block.kind = SignalSectionKind::kSpeedOverride;
    item.block.fields = {{"local_receipt_stamp_ns", "i64"}, {"section", "u64"},
                         {"binding_epoch", "u64"}, {"factor", "f64"}};
    item.block.stride_bytes = kScaleWords * 8U;
    item.rows = copy(scales_, 0U);
    packed.push_back(std::move(item));
  }
  // The recording's bytes stay within kRecordingBytes: the oldest rows of
  // every block go first, in proportion.
  std::size_t total = 0;
  for (const auto &item : packed)
    total += item.rows.rows.size() * item.block.stride_bytes;
  if (total > kRecordingBytes) {
    const double keep = static_cast<double>(kRecordingBytes) / static_cast<double>(total);
    for (auto &item : packed) {
      const auto allowed = static_cast<std::size_t>(static_cast<double>(item.rows.rows.size()) * keep);
      if (allowed < item.rows.rows.size()) {
        const auto cut = item.rows.rows.size() - allowed;
        item.rows.rows.erase(item.rows.rows.begin(),
                             item.rows.rows.begin() + static_cast<std::ptrdiff_t>(cut));
        recording.rows_omitted_for_size += cut;
      }
    }
  }
  for (auto &item : packed) {
    item.block.rows = item.rows.rows.size();
    item.block.dropped_rows = item.rows.dropped;
    item.block.ring_wrapped = item.rows.wrapped;
    item.block.offset = recording.bytes.size();
    for (const auto &row : item.rows.rows)
      for (const auto word : row)
        Le64(recording.bytes, word);
    item.block.length = recording.bytes.size() - item.block.offset;
    recording.dropped_rows += item.rows.dropped;
    recording.ring_wrapped = recording.ring_wrapped || item.rows.wrapped;
    recording.blocks.push_back(std::move(item.block));
  }
  return recording;
}

std::optional<MotionTraceCursor> MotionTraceCursor::Parse(std::string_view text) {
  if (text.empty() || text.size() > kMaximumTextBytes)
    return std::nullopt;
  MotionTraceCursor cursor;
  std::size_t words = 0U;
  switch (text.front()) {
  case 'g':
    cursor.stream = Stream::kGoals;
    words = 1U;
    break;
  case 's':
    cursor.stream = Stream::kSamples;
    words = 3U;
    break;
  case 'e':
    cursor.stream = Stream::kScaleEvents;
    words = 4U;
    break;
  default:
    return std::nullopt;
  }
  text.remove_prefix(1U);
  if (text.empty())
    return cursor;
  Key key{};
  for (std::size_t i = 0; i < words; ++i) {
    if (text.size() < 2U || text.front() != '.' || text[1] < '0' || text[1] > '9')
      return std::nullopt;
    text.remove_prefix(1U);
    const auto [next, error] = std::from_chars(text.data(), text.data() + text.size(), key[i]);
    if (error != std::errc{})
      return std::nullopt;
    text.remove_prefix(static_cast<std::size_t>(next - text.data()));
  }
  if (!text.empty())
    return std::nullopt;
  cursor.before = key;
  return cursor;
}

std::string MotionTraceCursor::Format() const {
  const auto words = stream == Stream::kGoals ? 1U : stream == Stream::kSamples ? 3U : 4U;
  std::string text(1U, stream == Stream::kGoals ? 'g' : stream == Stream::kSamples ? 's' : 'e');
  if (before)
    for (std::size_t i = 0; i < words; ++i) {
      text += '.';
      text += std::to_string((*before)[i]);
    }
  return text;
}

core::Result<V>
SignalRecorder::Snapshot(core::ApplicationStartId application_start_id,
                         std::size_t allowance, const MotionTraceCursor &cursor) const {
  using Stream = MotionTraceCursor::Stream;
  using Key = MotionTraceCursor::Key;
  const auto error = [](const core::ErrorReason reason) {
    return core::Result<V>::Err(
        core::MakeError("volatile_motion_trace_unavailable", reason));
  };
  try {
    if (!allowance || allowance > kMaximumTraceBytes)
      return error(core::ErrorReason::trace_allowance_out_of_range);
    std::unique_lock snapshot_lock(snapshot_mutex_, std::try_to_lock);
    if (!snapshot_lock.owns_lock())
      return error(core::ErrorReason::trace_snapshot_in_progress);
    std::deque<Entry> goals;
    std::uint64_t evicted, omitted;
    {
      std::unique_lock lock(mutex_, std::try_to_lock);
      if (!lock.owns_lock())
        return error(core::ErrorReason::trace_capture_busy);
      goals = goals_;
      evicted = evicted_;
      omitted = omitted_;
    }
    // The signal rings are read without a lock: each row validated, an
    // overwritten one skipped. Every row carries its paging key (see
    // MotionTraceCursor), which is also its order.
    struct SampleView {
      Key key; // {receipt stamp, section id, ring index}
      std::size_t section; // its place in `live`
      std::vector<std::uint64_t> row;
    };
    struct ScaleView {
      Key key; // {receipt stamp, source, section id, ring index}
      std::uint64_t section; // its id
      std::uint64_t epoch;
      double factor;
      bool published;
    };
    std::vector<SampleView> samples;
    std::vector<ScaleView> scales;
    std::uint64_t dropped = 0, evicted_scales = 0, sample_limit = 0, sample_bytes = 0;
    const auto live = LiveSections();
    for (std::size_t i = 0; i < live.size(); ++i) {
      const auto &section = *live[i];
      if (section.kind != SignalSectionKind::kArm)
        continue;
      sample_limit += section.ring.rows();
      sample_bytes += section.ring.bytes();
      const auto written = section.ring.Written();
      dropped += written > section.ring.rows() ? written - section.ring.rows() : 0U;
      std::vector<std::uint64_t> row(section.ring.row_words());
      std::optional<std::pair<std::uint64_t, double>> last_applied;
      for (auto index = section.ring.Oldest(); index < written; ++index) {
        if (!section.ring.Read(index, row))
          continue;
        samples.push_back({Key{row[0], section.id, index, 0U}, i, row});
        // The factor the controller reports applied: an event when it changes.
        if ((row[5] >> 14U) & 1U) {
          const auto factor = Real(row[4]);
          if (!last_applied || last_applied->first != row[2] || last_applied->second != factor)
            scales.push_back({Key{row[0], 0U, section.id, index}, section.id, row[2], factor, false});
          last_applied = std::pair{row[2], factor};
        }
      }
    }
    {
      std::array<std::uint64_t, kScaleWords> row{};
      const auto written = scales_.Written();
      evicted_scales = written > scales_.rows() ? written - scales_.rows() : 0U;
      for (auto index = scales_.Oldest(); index < written; ++index)
        if (scales_.Read(index, row))
          scales.push_back({Key{row[0], 1U, row[1], index}, row[1], row[2], Real(row[3]), true});
    }
    // Arrival order across arms is the stamp order; the keys are unique.
    std::sort(samples.begin(), samples.end(),
              [](const auto &x, const auto &y) { return x.key < y.key; });
    std::sort(scales.begin(), scales.end(),
              [](const auto &x, const auto &y) { return x.key < y.key; });
    // The rows this page may hold: those of the cursor's stream older than
    // its key, and the later streams whole.
    const auto in_range = [&](const Stream stream, const Key &key) {
      if (stream != cursor.stream)
        return stream > cursor.stream;
      return !cursor.before || key < *cursor.before;
    };
    const auto goal_key = [&](std::size_t index) { return Key{evicted + index, 0U, 0U, 0U}; };
    const auto sample_range = static_cast<std::uint64_t>(std::count_if(
        samples.begin(), samples.end(),
        [&](const auto &s) { return in_range(Stream::kSamples, s.key); }));
    const auto scale_range = static_cast<std::uint64_t>(std::count_if(
        scales.begin(), scales.end(),
        [&](const auto &s) { return in_range(Stream::kScaleEvents, s.key); }));
    const auto start_text = core::FormatApplicationStartId(application_start_id);
    V::Array goal_values, sample_values, scale_values, omission_values;
    // The goal sequence of each omission, in step with omission_values.
    std::vector<std::uint64_t> omission_sequences;
    bool truncated = false;
    std::uint64_t association_missing = 0;
    V next_cursor(nullptr);
    auto make = [&](std::size_t exported) {
      return V(V::Object{
          {"schema_version", V("manyforge.volatile_motion_trace.v3")},
          {"application_start_id",
           V(std::string(start_text.data(), start_text.size()))},
          {"volatile", V(true)},
          {"retention", V(V::Object{{"goal_limit", count(kGoalLimit)},
                                    {"goal_byte_limit", count(kGoalBytes)},
                                    {"sample_limit", count(sample_limit)},
                                    {"sample_byte_limit", count(sample_bytes)},
                                    {"scale_event_limit", count(kScaleRows)}})},
          {"coverage",
           V(V::Object{{"truncated", V(truncated)},
                       {"evicted_goals", count(evicted)},
                       {"omitted_captures", count(omitted)},
                       {"omitted_goals", V(omission_values)},
                       {"dropped_samples", count(dropped)},
                       {"omitted_samples",
                        count(sample_range - sample_values.size())},
                       {"evicted_scale_events", count(evicted_scales)},
                       {"omitted_scale_events",
                        count(scale_range - scale_values.size())},
                       {"capture_failures", count(failures_.load())},
                       {"association_missing", count(association_missing)},
                       {"node_scope_unavailable", count(goal_values.size())},
                       {"exported_bytes", count(exported)}})},
          {"goals", V(goal_values)},
          {"controller_samples", V(sample_values)},
          {"scale_events", V(scale_values)},
          {"next_cursor", next_cursor}});
    };
    // Reserve bounded complete coverage before adding rows, so a page's
    // cutoff never loses its own explanation: every goal in range whose
    // payload was not retained, the longest next cursor and the largest
    // counts.
    for (std::size_t i = goals.size(); i-- > 0U;)
      if (!goals[i].payload && in_range(Stream::kGoals, goal_key(i))) {
        omission_values.emplace_back(V::Object{
            {"goal", key_value(*goals[i].token)}, {"reason", V("payload_not_retained")}});
        omission_sequences.push_back(goal_key(i)[0]);
      }
    truncated = true;
    next_cursor = V(std::string(MotionTraceCursor::kMaximumTextBytes, '0'));
    if (content_identity::canonical_json(make(allowance)).size() > allowance)
      return error(core::ErrorReason::trace_omission_coverage_does_not_fit);
    std::size_t used =
        content_identity::canonical_json(make(allowance)).size() + 64U;
    const auto fits = [&](std::size_t bytes) {
      return used <= allowance && bytes <= allowance - used;
    };
    const auto goal_row = [&](const Entry &e) {
      V::Object row{
          {"controller_goal_id", core::ControllerGoalIdValue(e.token->key)},
          {"binding_epoch", count(e.token->epoch.value())},
          {"action", V(e.token->action)},
          {"predecessor",
           e.predecessor ? key_value(*e.predecessor) : V(nullptr)},
          {"mechanism_goal_id", e.facts.mechanism_goal_id.empty()
                                    ? V(nullptr)
                                    : V(core::MechanismGoalIdHex(e.facts.mechanism_goal_id))},
          {"send",
           V(V::Object{
               {"attempted_at_ns", ns(e.attempted_at)},
               {"returned_at_ns", optional_time(e.returned_at)},
               {"disposition",
                V(e.disposition == core::ExecutionPortDispatch::kDispatched
                      ? "dispatched"
                      : "effect_uncertain")}})},
          {"accepted_at_ns", optional_time(e.facts.accepted_stamp_ns)},
          {"first_own_feedback_at_ns", optional_time(e.first_own_feedback)},
          {"installation", V("unknown")},
          {"execution_scope", V(nullptr)},
          {"replacement_policy", replacement_policy(e.replacement, e.replacement_start)},
          {"terminal",
           e.facts.terminal_local_receipt_stamp
               ? V(V::Object{{"receipt_at_ns",
                              ns(*e.facts.terminal_local_receipt_stamp)},
                             {"result", e.facts.result ? V(core::to_string(
                                                             *e.facts.result))
                                                       : V(nullptr)}})
               : V(nullptr)}};
      row.emplace_back("operation_id",
                       e.context ? count(e.context->operation_id.value())
                                 : V(nullptr));
      row.emplace_back("participant_id",
                       e.context ? core::OperationParticipantIdValue(
                                       e.context->participant_id)
                                 : V(nullptr));
      // Manual work has no run: the member is left out.
      if (!e.context || e.context->program_run_id)
        row.emplace_back("program_run_id",
                         e.context ? count(e.context->program_run_id->value())
                                   : V(nullptr));
      for (auto [name, value] :
           {std::pair{"program_binding_id",
             e.context ? e.context->program_binding_id : std::string{}},
            {"controllable_component_id",
             e.context ? e.context->component_id : std::string{}}})
        row.emplace_back(name, e.context ? V(std::move(value)) : V(nullptr));
      row.emplace_back("operation_revision",
                       e.context ? count(e.context->operation_revision)
                                 : V(nullptr));
      return row;
    };
    // The page: whole rows, newest first, goals then samples then scale
    // events, until the first row that does not fit; the next page starts
    // after the last row delivered.
    std::optional<MotionTraceCursor> next;
    std::size_t page_rows = 0U;
    for (std::size_t i = goals.size(); i-- > 0U && !next;) {
      const auto key = goal_key(i);
      const auto &e = goals[i];
      if (!in_range(Stream::kGoals, key))
        continue;
      if (!e.payload)
        continue; // listed in omitted_goals
      auto row = goal_row(e);
      row.emplace_back("trajectory", goal_value(*e.payload));
      V row_value(std::move(row));
      const auto row_bytes = content_identity::canonical_json(row_value).size() + 1U;
      if (!fits(row_bytes)) {
        if (page_rows != 0U) {
          next = MotionTraceCursor{Stream::kGoals, goal_key(i + 1U)};
          break;
        }
        // No page holds it: it goes alone, without its trajectory, marked
        // with its size, so it is never silently lost.
        auto cut = goal_row(e);
        cut.emplace_back("trajectory", V(nullptr));
        cut.emplace_back("trajectory_truncated", V(true));
        cut.emplace_back("row_bytes", count(row_bytes - 1U));
        row_value = V(std::move(cut));
        V omission(V::Object{{"goal", key_value(*e.token)}, {"reason", V("response_allowance")}});
        const auto cut_bytes = content_identity::canonical_json(row_value).size() + 1U +
                               content_identity::canonical_json(omission).size() + 1U;
        if (!fits(cut_bytes))
          return error(core::ErrorReason::trace_encoded_size_exceeds_allowance);
        used += cut_bytes;
        omission_values.push_back(std::move(omission));
        omission_sequences.push_back(key[0]);
        goal_values.emplace_back(std::move(row_value));
        ++page_rows;
        if (!e.context)
          ++association_missing;
        if (i > 0U || !samples.empty() || !scales.empty())
          next = MotionTraceCursor{Stream::kGoals, key};
        break;
      }
      used += row_bytes;
      goal_values.emplace_back(std::move(row_value));
      ++page_rows;
      if (!e.context)
        ++association_missing;
    }
    // A goal not retained beyond where this page stops is listed by a
    // later page.
    if (next && next->stream == Stream::kGoals)
      for (std::size_t j = omission_sequences.size(); j-- > 0U;)
        if (omission_sequences[j] < (*next->before)[0]) {
          omission_values.erase(omission_values.begin() + static_cast<std::ptrdiff_t>(j));
          omission_sequences.erase(omission_sequences.begin() + static_cast<std::ptrdiff_t>(j));
        }
    std::optional<Key> last; // the last row delivered of the stream below
    for (auto it = samples.rbegin(); it != samples.rend() && !next; ++it) {
      if (!in_range(Stream::kSamples, it->key))
        continue;
      const auto &s = it->row;
      const auto joints = live[it->section]->joint_names.size();
      const auto vector = [&](std::size_t i) {
        const auto state = (s[5] >> (2U * i)) & 3U;
        if (state == 0U)
          return V(nullptr);
        V::Array values;
        if (state == 1U)
          for (std::size_t j = 0; j < joints; ++j)
            values.emplace_back(number(Real(s[kArmHeadWords + i * joints + j])));
        return V(std::move(values));
      };
      V row(
          V::Object{{"action", V(live[it->section]->name)},
                    {"binding_epoch", count(s[2])},
                    {"source_stamp_ns", ns(static_cast<core::TimePoint>(s[1]))},
                    {"local_receipt_stamp_ns", ns(static_cast<core::TimePoint>(s[0]))},
                    {"cursor_s", number(Real(s[3]))},
                    {"reference_p", vector(0U)},
                    {"reference_v", vector(1U)},
                    {"reference_a", vector(2U)},
                    {"commanded_p", vector(3U)},
                    {"commanded_v", vector(4U)},
                    {"measured_p", vector(5U)},
                    {"measured_v", vector(6U)},
                    {"applied_factor", (s[5] >> 14U) & 1U ? number(Real(s[4]))
                                                           : V(nullptr)}});
      const auto bytes = content_identity::canonical_json(row).size() + 1U;
      if (!fits(bytes)) {
        // A sample row is a few KiB at most: one that fits no page is a
        // configuration far outside the recorder's bounds.
        if (page_rows == 0U)
          return error(core::ErrorReason::trace_encoded_size_exceeds_allowance);
        next = MotionTraceCursor{Stream::kSamples, last};
        break;
      }
      used += bytes;
      sample_values.emplace_back(std::move(row));
      ++page_rows;
      last = it->key;
    }
    last.reset();
    for (auto it = scales.rbegin(); it != scales.rend() && !next; ++it) {
      if (!in_range(Stream::kScaleEvents, it->key))
        continue;
      V row(V::Object{
          {"action", V([&] {
             for (const auto &section : live)
               if (section->id == it->section) return section->name;
             return std::string{};
           }())},
          {"binding_epoch", count(it->epoch)},
          {"local_receipt_stamp_ns", ns(static_cast<core::TimePoint>(it->key[0]))},
          {"kind", V(it->published ? "published" : "applied_observed")},
          {"factor", number(it->factor)}});
      const auto bytes = content_identity::canonical_json(row).size() + 1U;
      if (!fits(bytes)) {
        if (page_rows == 0U)
          return error(core::ErrorReason::trace_encoded_size_exceeds_allowance);
        next = MotionTraceCursor{Stream::kScaleEvents, last};
        break;
      }
      used += bytes;
      scale_values.emplace_back(std::move(row));
      ++page_rows;
      last = it->key;
    }
    next_cursor = next ? V(next->Format()) : V(nullptr);
    truncated = next.has_value() || !omission_values.empty();
    auto value = make(0);
    std::size_t size = 0;
    for (int pass = 0; pass < 4; ++pass) {
      const auto next_size = content_identity::canonical_json(value).size();
      if (next_size == size)
        break;
      size = next_size;
      value = make(size);
    }
    if (content_identity::canonical_json(value).size() != size ||
        size > allowance)
      return error(core::ErrorReason::trace_encoded_size_exceeds_allowance);
    return core::Result<V>::Ok(std::move(value));
  } catch (...) {
    ++failures_;
    return error(core::ErrorReason::trace_snapshot_capture_failed);
  }
}
} // namespace manyforge::ros2_control_execution
