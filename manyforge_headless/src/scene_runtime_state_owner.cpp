#include "manyforge_headless/scene_runtime_state_owner.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <tuple>
#include <utility>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/carried_object_lost.hpp>
#include <manyforge_core/types/logical_scene_snapshot.hpp>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
namespace core = manyforge::core;

constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
constexpr std::size_t kMaximumIdentifierBytes = 256U;
constexpr std::size_t kMaximumReasonBytes = 1024U;
constexpr std::size_t kMaximumErrorBytes = 32U * 1024U;
constexpr std::size_t kMaximumPosePayloadBytes = 64U * 1024U;

/// One owner refusal: the state/document path and what was wrong with it.
[[noreturn]] void Fail(std::string path, const core::ProblemKind kind) {
  throw SceneRuntimeStateError(
      core::ProblemError::Problem(std::move(path), kind));
}

[[noreturn]] void Conflict(std::string path, const core::ProblemKind kind) {
  throw SceneRuntimeStateConflictError(
      core::ProblemError::Problem(std::move(path), kind));
}

void Require(const bool condition, const std::string_view path,
             const core::ProblemKind kind) {
  if (!condition) {
    Fail(std::string(path), kind);
  }
}

bool IsBoundedText(const std::string &value, const std::size_t maximum_bytes,
                   const bool allow_empty = false) noexcept {
  return (allow_empty || !value.empty()) && value.size() <= maximum_bytes;
}

void ValidateText(const std::string &value, const std::string_view label,
                  const std::size_t maximum_bytes,
                  const bool allow_empty = false) {
  if (!allow_empty && value.empty())
    Fail(std::string(label), core::ProblemKind::empty);
  if (value.size() > maximum_bytes)
    Fail(std::string(label), core::ProblemKind::too_large);
  if (!content_identity::is_utf8_nfc(value))
    Fail(std::string(label), core::ProblemKind::not_canonical);
}

void ValidateSafeInteger(const std::uint64_t value,
                         const std::string_view label,
                         const bool nonzero = false) {
  if (value > kMaximumSafeInteger)
    Fail(std::string(label), core::ProblemKind::out_of_range);
  if (nonzero && value == 0U)
    Fail(std::string(label), core::ProblemKind::invalid_value);
}

void ValidateSafeInteger(const std::int64_t value,
                         const std::string_view label) {
  if (value < 0) Fail(std::string(label), core::ProblemKind::invalid_value);
}

void ValidateIdentity(const SceneRuntimeIdentity &identity) {
  Require(identity.valid(), "runtime_identity",
          core::ProblemKind::invalid_value);
  ValidateText(identity.retained_bundle_id, "retained_bundle_id",
               kMaximumIdentifierBytes);
  ValidateText(identity.graph_revision, "graph_revision",
               kMaximumIdentifierBytes);
  ValidateSafeInteger(identity.deployment_generation, "deployment_generation");
  ValidateSafeInteger(identity.program_generation, "program_generation");
  ValidateSafeInteger(identity.runtime_generation, "runtime_generation", true);
}

void ValidateObservation(const PoseSourceObservation &observation) {
  Require(observation.valid(), "pose_observation",
          core::ProblemKind::invalid_value);
  ValidateText(observation.key.source_id, "pose source_id",
               kMaximumIdentifierBytes);
  ValidateText(observation.key.object_id, "pose object_id",
               kMaximumIdentifierBytes);
  ValidateText(observation.key.policy_id, "pose policy_id",
               kMaximumIdentifierBytes);
  ValidateText(observation.source_epoch, "pose source_epoch",
               kMaximumIdentifierBytes);
  ValidateSafeInteger(observation.source_epoch_order,
                      "pose source_epoch_order");
  ValidateSafeInteger(observation.source_sequence, "pose source_sequence");
  ValidateSafeInteger(observation.observed_at_ns, "pose observed_at_ns");
  ValidateSafeInteger(observation.expires_at_ns, "pose expires_at_ns");
  Require(observation.expires_at_ns >= observation.observed_at_ns,
          "pose_observation.expires_at_ns", core::ProblemKind::out_of_range);
  Require(content_identity::canonical_json(observation.payload).size() <=
              kMaximumPosePayloadBytes,
          "pose_observation.payload", core::ProblemKind::too_large);
}

bool IsPending(const SceneInitializationState state) noexcept {
  return state == SceneInitializationState::kClosed ||
         state == SceneInitializationState::kResetting ||
         state == SceneInitializationState::kSeeding ||
         state == SceneInitializationState::kReplaying ||
         state == SceneInitializationState::kFailed;
}

bool IsImmediatePosePolicy(const std::string_view policy_id) noexcept {
  return policy_id == "continuous" || policy_id == "continuous_unattached" ||
         policy_id == "continuous_relative_to_attached";
}

CanonicalValue Number(const std::uint64_t value, const std::string_view label,
                      const bool nonzero = false) {
  ValidateSafeInteger(value, label, nonzero);
  return CanonicalValue(static_cast<double>(value));
}

CanonicalValue Number(const std::int64_t value, const std::string_view label) {
  ValidateSafeInteger(value, label);
  return content_identity::nonnegative_int64_value(value);
}

CanonicalValue OptionalString(const std::optional<std::string> &value) {
  return value.has_value() ? CanonicalValue(*value) : CanonicalValue(nullptr);
}

CanonicalValue OptionalNumber(const std::optional<std::uint64_t> value,
                              const std::string_view label) {
  return value.has_value() ? Number(*value, label, true)
                           : CanonicalValue(nullptr);
}

CanonicalValue RuntimeIdentityValue(const SceneRuntimeIdentity &identity) {
  ValidateIdentity(identity);
  return CanonicalValue(CanonicalValue::Object{
      {"deployment_generation",
       Number(identity.deployment_generation, "deployment_generation")},
      {"graph_revision", CanonicalValue(identity.graph_revision)},
      {"program_generation",
       Number(identity.program_generation, "program_generation")},
      {"retained_bundle_id", CanonicalValue(identity.retained_bundle_id)},
      {"runtime_generation",
       Number(identity.runtime_generation, "runtime_generation", true)},
  });
}

CanonicalValue CountersValue(const SceneInitializationCounters &counters) {
  return CanonicalValue(CanonicalValue::Object{
      {"buffer_replaced",
       Number(counters.buffer_replaced, "counter.buffer_replaced")},
      {"buffered", Number(counters.buffered, "counter.buffered")},
      {"closed", Number(counters.closed, "counter.closed")},
      {"failed", Number(counters.failed, "counter.failed")},
      {"opened", Number(counters.opened, "counter.opened")},
      {"replayed", Number(counters.replayed, "counter.replayed")},
      {"retired", Number(counters.retired, "counter.retired")},
      {"stale_completion_rejected",
       Number(counters.stale_completion_rejected,
              "counter.stale_completion_rejected")},
  });
}

CanonicalValue PoseLifetimeValue(const PoseSourceLifetimeSnapshot &value) {
  ValidateObservation(value.observation);
  const auto &observation = value.observation;
  return CanonicalValue(CanonicalValue::Object{
      {"buffered", CanonicalValue(value.buffered)},
      {"eligible", CanonicalValue(observation.eligible)},
      {"expires_at_ns",
       Number(observation.expires_at_ns, "pose.expires_at_ns")},
      {"fresh", CanonicalValue(value.fresh)},
      {"object_id", CanonicalValue(observation.key.object_id)},
      {"observed_at_ns",
       Number(observation.observed_at_ns, "pose.observed_at_ns")},
      {"payload", observation.payload},
      {"policy_id", CanonicalValue(observation.key.policy_id)},
      {"payload_quality", CanonicalValue(std::string(ToString(observation.payload_quality)))},
      {"source_epoch", CanonicalValue(observation.source_epoch)},
      {"source_epoch_order",
       Number(observation.source_epoch_order, "pose.source_epoch_order")},
      {"source_id", CanonicalValue(observation.key.source_id)},
      {"source_sequence",
       Number(observation.source_sequence, "pose.source_sequence")},
  });
}

std::string ReplayBatchDigest(const SceneReplayBatch &batch) {
  CanonicalValue::Array observations;
  observations.reserve(batch.observations.size());
  for (const auto &observation : batch.observations) {
    ValidateObservation(observation);
    observations.emplace_back(CanonicalValue(CanonicalValue::Object{
        {"eligible", CanonicalValue(observation.eligible)},
        {"expires_at_ns",
         Number(observation.expires_at_ns, "pose.expires_at_ns")},
        {"object_id", CanonicalValue(observation.key.object_id)},
        {"observed_at_ns",
         Number(observation.observed_at_ns, "pose.observed_at_ns")},
        {"payload", observation.payload},
        {"policy_id", CanonicalValue(observation.key.policy_id)},
        {"payload_quality", CanonicalValue(std::string(ToString(observation.payload_quality)))},
        {"source_epoch", CanonicalValue(observation.source_epoch)},
        {"source_epoch_order",
         Number(observation.source_epoch_order, "pose.source_epoch_order")},
        {"source_id", CanonicalValue(observation.key.source_id)},
        {"source_sequence",
         Number(observation.source_sequence, "pose.source_sequence")},
    }));
  }
  return content_identity::framed_sha256(
      "manyforge-scene-replay-batch", "v2",
      CanonicalValue(CanonicalValue::Object{
          {"initialization_generation",
           Number(batch.initialization_generation, "initialization_generation",
                  true)},
          {"initialization_token", CanonicalValue(batch.initialization_token)},
          {"observations", CanonicalValue(std::move(observations))},
          {"replay_id", Number(batch.replay_id, "replay_id", true)},
      }));
}

} // namespace

std::string_view ToString(const SceneInitializationState state) noexcept {
  switch (state) {
  case SceneInitializationState::kOpen:
    return "open";
  case SceneInitializationState::kClosed:
    return "closed";
  case SceneInitializationState::kResetting:
    return "resetting";
  case SceneInitializationState::kSeeding:
    return "seeding";
  case SceneInitializationState::kReplaying:
    return "replaying";
  case SceneInitializationState::kFailed:
    return "failed";
  case SceneInitializationState::kRetired:
    return "retired";
  }
  return {};
}

std::string_view ToString(const PoseSourceQuality quality) noexcept {
  switch (quality) {
  case PoseSourceQuality::kGood:
    return "good";
  case PoseSourceQuality::kUnknown:
    return "unknown";
  }
  return {};
}

std::string_view
ToString(const PoseObservationDisposition disposition) noexcept {
  switch (disposition) {
  case PoseObservationDisposition::kApplyNow:
    return "apply_now";
  case PoseObservationDisposition::kBuffered:
    return "buffered";
  case PoseObservationDisposition::kReplacedBuffered:
    return "replaced_buffered";
  case PoseObservationDisposition::kObservedOnly:
    return "observed_only";
  case PoseObservationDisposition::kDuplicate:
    return "duplicate";
  }
  return {};
}

bool SceneRuntimeIdentity::valid() const noexcept {
  return IsBoundedText(retained_bundle_id, kMaximumIdentifierBytes) &&
         IsBoundedText(graph_revision, kMaximumIdentifierBytes) &&
         runtime_generation != 0U &&
         deployment_generation <= kMaximumSafeInteger &&
         program_generation <= kMaximumSafeInteger &&
         runtime_generation <= kMaximumSafeInteger;
}

bool PoseObservationKey::valid() const noexcept {
  return IsBoundedText(source_id, kMaximumIdentifierBytes) &&
         IsBoundedText(object_id, kMaximumIdentifierBytes) &&
         IsBoundedText(policy_id, kMaximumIdentifierBytes);
}

bool operator<(const PoseObservationKey &left,
               const PoseObservationKey &right) noexcept {
  return std::tie(left.source_id, left.object_id, left.policy_id) <
         std::tie(right.source_id, right.object_id, right.policy_id);
}

bool PoseSourceObservation::valid() const noexcept {
  return key.valid() && IsBoundedText(source_epoch, kMaximumIdentifierBytes) &&
         source_epoch_order <= kMaximumSafeInteger &&
         source_sequence <= kMaximumSafeInteger && observed_at_ns >= 0 &&
         expires_at_ns >= observed_at_ns;
}

SceneRuntimeStateOwner::SceneRuntimeStateOwner(Clock clock,
                                               TokenFactory token_factory)
    : clock_(std::move(clock)), token_factory_(std::move(token_factory)) {
  Require(static_cast<bool>(clock_), "clock", core::ProblemKind::missing);
  Require(static_cast<bool>(token_factory_), "token_factory",
          core::ProblemKind::missing);
  started_at_ns_ = Now();
  updated_at_ns_ = started_at_ns_;
}

std::int64_t SceneRuntimeStateOwner::Now() const {
  const auto value = clock_();
  ValidateSafeInteger(value, "clock");
  return value;
}

void SceneRuntimeStateOwner::EstablishOpenRuntime(
    SceneRuntimeIdentity identity,
    const std::uint64_t initialization_generation, std::string reason) {
  ValidateIdentity(identity);
  ValidateSafeInteger(initialization_generation, "initialization_generation",
                      true);
  ValidateText(reason, "reason", kMaximumReasonBytes);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  EstablishOpenRuntimeLocked(std::move(identity), initialization_generation,
                             std::move(reason), now);
}

void SceneRuntimeStateOwner::EstablishOpenRuntimeLocked(
    SceneRuntimeIdentity identity,
    const std::uint64_t initialization_generation, std::string reason,
    const std::int64_t now) {
  if (initialization_generation_ != 0U || runtime_identity_.has_value() ||
      initialization_token_.has_value()) {
    Conflict("state", core::ProblemKind::not_allowed);
  }
  initialization_generation_ = initialization_generation;
  state_ = SceneInitializationState::kOpen;
  deferred_ = false;
  runtime_identity_ = std::move(identity);
  reason_ = std::move(reason);
  error_.reset();
  started_at_ns_ = now;
  updated_at_ns_ = now;
}

bool SceneRuntimeStateOwner::AdoptFinalizedOpenRuntime(
    SceneRuntimeIdentity identity,
    const std::uint64_t initialization_generation, std::string reason) {
  ValidateIdentity(identity);
  ValidateSafeInteger(initialization_generation, "initialization_generation",
                      true);
  ValidateText(reason, "reason", kMaximumReasonBytes);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  return AdoptFinalizedOpenRuntimeLocked(
      std::move(identity), initialization_generation, std::move(reason), now);
}

bool SceneRuntimeStateOwner::AdoptFinalizedOpenRuntimeLocked(
    SceneRuntimeIdentity identity,
    const std::uint64_t initialization_generation, std::string reason,
    const std::int64_t now) {
  if (state_ != SceneInitializationState::kOpen ||
      initialization_token_.has_value() || !runtime_identity_.has_value()) {
    Conflict("state", core::ProblemKind::not_allowed);
  }
  if (initialization_generation == initialization_generation_) {
    if (identity != *runtime_identity_) {
      Conflict("runtime_identity", core::ProblemKind::mismatch);
    }
    return false;
  }
  if (initialization_generation < initialization_generation_) {
    Conflict("initialization_generation", core::ProblemKind::stale);
  }
  initialization_generation_ = initialization_generation;
  runtime_identity_ = std::move(identity);
  // Observations are scoped to the exact retained runtime identity.  An
  // externally finalized Apply may advance straight from one open runtime to
  // another without entering the reset/replay states, so retaining the old
  // rows here would make a still-unexpired pose visible under the successor
  // bundle.  Producers must reopen against the new identity and republish;
  // their replays end with the runtime. A session of a source and bindings
  // the configuration still carries (ConfigurePoseSources ended the others)
  // stays, its identity scope moved to the new runtime; its producer
  // reopens against that identity with the same epoch.
  pose_records_.clear();
  pose_observation_replays_.clear();
  for (auto &[source_id, session] : pose_observer_sessions_)
    session.runtime_identity = *runtime_identity_;
  reason_ = std::move(reason);
  error_.reset();
  started_at_ns_ = now;
  updated_at_ns_ = now;
  return true;
}

std::optional<PoseObserverSessionsView>
SceneRuntimeStateOwner::EstablishOrAdoptFinalizedOpenRuntime(
    SceneRuntimeIdentity identity,
    const std::uint64_t initialization_generation, std::string reason) {
  ValidateIdentity(identity);
  ValidateSafeInteger(initialization_generation, "initialization_generation",
                      true);
  ValidateText(reason, "reason", kMaximumReasonBytes);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  if (initialization_generation_ == 0U) {
    EstablishOpenRuntimeLocked(std::move(identity), initialization_generation,
                               std::move(reason), now);
    return SessionsViewLocked();
  }
  if (!AdoptFinalizedOpenRuntimeLocked(std::move(identity),
                                       initialization_generation,
                                       std::move(reason), now))
    return std::nullopt;
  return SessionsViewLocked();
}

void SceneRuntimeStateOwner::RetirePoseSource(
    const SceneRuntimeIdentity &expected_runtime_identity,
    const std::string_view source_id) {
  ValidateIdentity(expected_runtime_identity);
  ValidateText(std::string(source_id), "pose source_id",
               kMaximumIdentifierBytes);
  std::lock_guard lock(mutex_);
  ++change_revision_;
  if (state_ != SceneInitializationState::kOpen ||
      initialization_token_.has_value() || !runtime_identity_.has_value() ||
      *runtime_identity_ != expected_runtime_identity ||
      active_replay_id_.has_value() || active_replay_digest_.has_value()) {
    Conflict("state", core::ProblemKind::not_allowed);
  }
  std::erase_if(pose_records_, [&](const auto &entry) {
    return entry.first.source_id == source_id;
  });
}

std::string SceneRuntimeStateOwner::BeginInitialization(
    SceneRuntimeIdentity candidate, const bool deferred, std::string reason) {
  ValidateIdentity(candidate);
  ValidateText(reason, "reason", kMaximumReasonBytes);
  auto token = token_factory_();
  ValidateText(token, "initialization token", kMaximumIdentifierBytes);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  if (initialization_token_.has_value() && token == *initialization_token_) {
    Conflict("initialization_token", core::ProblemKind::duplicate);
  }
  if (initialization_generation_ >= kMaximumSafeInteger) {
    Fail("initialization_generation", core::ProblemKind::out_of_range);
  }
  ++initialization_generation_;
  initialization_token_ = token;
  state_ = SceneInitializationState::kClosed;
  deferred_ = deferred;
  runtime_identity_ = std::move(candidate);
  reason_ = std::move(reason);
  error_.reset();
  started_at_ns_ = now;
  updated_at_ns_ = now;
  active_replay_id_.reset();
  active_replay_digest_.reset();
  for (auto &[key, record] : pose_records_) {
    static_cast<void>(key);
    record.buffered = false;
  }
  ++counters_.closed;
  return token;
}

void SceneRuntimeStateOwner::RecordCarriedObjectLoss(
    CarriedObjectLossEvent event) {
  ValidateText(event.event_id, "event_id", kMaximumIdentifierBytes);
  ValidateText(event.scene_resource_id, "scene_resource_id",
               kMaximumIdentifierBytes);
  ValidateText(event.error.code, "error.code", kMaximumErrorBytes);
  ValidateText(event.carried_object_attachment_id,
               "carried_object_attachment_id", kMaximumIdentifierBytes);
  ValidateText(event.controllable_component_id, "controllable_component_id",
               kMaximumIdentifierBytes);
  ValidateText(event.command_target_id, "command_target_id",
               kMaximumIdentifierBytes);
  Require(event.on_grasp_lost.valid(), "on_grasp_lost",
          core::ProblemKind::invalid_value);
  if (event.on_grasp_lost.set_key) {
    ValidateText(*event.on_grasp_lost.set_key, "set_key",
                 kMaximumIdentifierBytes);
  }
  if (event.signal_error) {
    ValidateText(*event.signal_error, "signal_error", kMaximumIdentifierBytes);
  }
  if (event.stop_error) {
    ValidateText(*event.stop_error, "stop_error", kMaximumIdentifierBytes);
  }
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  if (carried_object_losses_.size() == kMaximumCarriedObjectLossEvents) {
    carried_object_losses_.erase(carried_object_losses_.begin());
  }
  carried_object_losses_.push_back(std::move(event));
  updated_at_ns_ = now;
}

bool SceneRuntimeStateOwner::SettleCarriedObjectLoss(
    const std::string_view event_id,
    const CarriedObjectLossSettlement &settlement) {
  if (settlement.signal_error)
    ValidateText(*settlement.signal_error, "signal_error", kMaximumIdentifierBytes);
  if (settlement.stop_error)
    ValidateText(*settlement.stop_error, "stop_error", kMaximumIdentifierBytes);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  const auto loss = std::find_if(
      carried_object_losses_.begin(), carried_object_losses_.end(),
      [&](const auto &kept) { return kept.event_id == event_id; });
  if (loss == carried_object_losses_.end()) return false;
  if (settlement.signal) {
    loss->signal = settlement.signal;
    if (*settlement.signal == CarriedObjectLossSignal::kFailed) {
      // Fail closed, as a signal that could not be sent.
      loss->signal_error = settlement.signal_error;
      loss->on_grasp_lost.raise_alarm = true;
      loss->on_grasp_lost.stop_motion = true;
    }
  }
  if (settlement.stop_error) loss->stop_error = settlement.stop_error;
  ++change_revision_;
  updated_at_ns_ = now;
  return true;
}

std::string_view ToString(const CarriedObjectLossSignal signal) noexcept {
  switch (signal) {
    case CarriedObjectLossSignal::kSent:
      return "sent";
    case CarriedObjectLossSignal::kPublished:
      return "published";
    case CarriedObjectLossSignal::kNotApplicable:
      return "not_applicable";
    case CarriedObjectLossSignal::kFailed:
      break;
  }
  return "failed";
}

void SceneRuntimeStateOwner::RequireCurrentTokenLocked(
    const std::string_view token) {
  if (token.empty() || !initialization_token_.has_value() ||
      token != *initialization_token_) {
    ++counters_.stale_completion_rejected;
    Conflict("initialization_token", core::ProblemKind::stale);
  }
}

void SceneRuntimeStateOwner::PrepareReset(const std::string_view token,
                                          std::string reason) {
  ValidateText(reason, "reason", kMaximumReasonBytes);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  RequireCurrentTokenLocked(token);
  if (state_ != SceneInitializationState::kClosed &&
      state_ != SceneInitializationState::kFailed) {
    Conflict("state", core::ProblemKind::not_allowed);
  }
  state_ = SceneInitializationState::kResetting;
  reason_ = std::move(reason);
  error_.reset();
  updated_at_ns_ = now;
  active_replay_id_.reset();
  active_replay_digest_.reset();
}

void SceneRuntimeStateOwner::MarkSeeded(const std::string_view token) {
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  RequireCurrentTokenLocked(token);
  if (state_ != SceneInitializationState::kResetting &&
      state_ != SceneInitializationState::kSeeding) {
    Conflict("state", core::ProblemKind::not_allowed);
  }
  state_ = SceneInitializationState::kSeeding;
  updated_at_ns_ = now;
}

SceneReplayBatch
SceneRuntimeStateOwner::BeginReplay(const std::string_view token) {
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  RequireCurrentTokenLocked(token);
  if ((state_ != SceneInitializationState::kSeeding &&
       state_ != SceneInitializationState::kReplaying) ||
      active_replay_id_.has_value()) {
    Conflict("state", core::ProblemKind::not_allowed);
  }
  if (next_replay_id_ >= kMaximumSafeInteger) {
    Fail("replay_id", core::ProblemKind::out_of_range);
  }
  ++next_replay_id_;
  active_replay_id_ = next_replay_id_;
  state_ = SceneInitializationState::kReplaying;
  updated_at_ns_ = now;

  std::vector<PoseSourceObservation> observations;
  for (auto &[key, record] : pose_records_) {
    static_cast<void>(key);
    if (!record.buffered) {
      continue;
    }
    // Buffering already selected the effective continuous policy.
    if (record.observation.payload_quality == PoseSourceQuality::kGood &&
        record.observation.eligible &&
        record.observation.expires_at_ns >= now) {
      observations.push_back(record.observation);
    }
    record.buffered = false;
  }
  SceneReplayBatch batch{
      initialization_generation_,
      *initialization_token_,
      *active_replay_id_,
      std::move(observations),
  };
  active_replay_digest_ = ReplayBatchDigest(batch);
  return batch;
}

void SceneRuntimeStateOwner::CompleteReplay(const SceneReplayBatch &batch,
                                            const std::size_t applied_count) {
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  RequireCurrentTokenLocked(batch.initialization_token);
  if (batch.initialization_generation != initialization_generation_ ||
      !active_replay_id_.has_value() || batch.replay_id != *active_replay_id_ ||
      state_ != SceneInitializationState::kReplaying ||
      !active_replay_digest_.has_value() ||
      ReplayBatchDigest(batch) != *active_replay_digest_) {
    ++counters_.stale_completion_rejected;
    Conflict("replay_id", core::ProblemKind::stale);
  }
  if (applied_count != batch.observations.size()) {
    Conflict("applied_count", core::ProblemKind::mismatch);
  }
  counters_.replayed += static_cast<std::uint64_t>(applied_count);
  active_replay_id_.reset();
  active_replay_digest_.reset();
  const bool pending =
      std::any_of(pose_records_.begin(), pose_records_.end(),
                  [](const auto &entry) { return entry.second.buffered; });
  if (pending) {
    state_ = SceneInitializationState::kReplaying;
  } else {
    state_ = SceneInitializationState::kOpen;
    deferred_ = false;
    reason_ = "initialization_complete";
    error_.reset();
    ++counters_.opened;
  }
  updated_at_ns_ = now;
}

void SceneRuntimeStateOwner::RestoreReplayLocked(
    const SceneReplayBatch &batch) {
  for (const auto &observation : batch.observations) {
    const auto found = pose_records_.find(observation.key);
    if (found == pose_records_.end()) {
      pose_records_.emplace(observation.key, PoseRecord{observation, true});
      continue;
    }
    const auto &current = found->second.observation;
    if (current.source_epoch_order < observation.source_epoch_order ||
        (current.source_epoch_order == observation.source_epoch_order &&
         current.source_epoch == observation.source_epoch &&
         current.source_sequence <= observation.source_sequence)) {
      found->second = PoseRecord{observation, true};
    }
  }
}

void SceneRuntimeStateOwner::FailReplay(const SceneReplayBatch &batch,
                                        std::string error) {
  ValidateText(error, "error", kMaximumErrorBytes);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  RequireCurrentTokenLocked(batch.initialization_token);
  if (batch.initialization_generation != initialization_generation_ ||
      !active_replay_id_.has_value() || batch.replay_id != *active_replay_id_ ||
      state_ != SceneInitializationState::kReplaying ||
      !active_replay_digest_.has_value() ||
      ReplayBatchDigest(batch) != *active_replay_digest_) {
    ++counters_.stale_completion_rejected;
    Conflict("replay_id", core::ProblemKind::stale);
  }
  RestoreReplayLocked(batch);
  active_replay_id_.reset();
  active_replay_digest_.reset();
  state_ = SceneInitializationState::kFailed;
  error_ = std::move(error);
  updated_at_ns_ = now;
  ++counters_.failed;
}

void SceneRuntimeStateOwner::FailInitialization(const std::string_view token,
                                                std::string error) {
  ValidateText(error, "error", kMaximumErrorBytes);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  RequireCurrentTokenLocked(token);
  if (state_ == SceneInitializationState::kOpen ||
      state_ == SceneInitializationState::kRetired ||
      state_ == SceneInitializationState::kReplaying) {
    Conflict("state", core::ProblemKind::not_allowed);
  }
  state_ = SceneInitializationState::kFailed;
  error_ = std::move(error);
  active_replay_id_.reset();
  active_replay_digest_.reset();
  updated_at_ns_ = now;
  ++counters_.failed;
}

void SceneRuntimeStateOwner::Retire(const std::string_view token,
                                    std::string reason) {
  ValidateText(reason, "reason", kMaximumReasonBytes);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  RequireCurrentTokenLocked(token);
  state_ = SceneInitializationState::kRetired;
  reason_ = std::move(reason);
  active_replay_id_.reset();
  active_replay_digest_.reset();
  for (auto &[key, record] : pose_records_) {
    static_cast<void>(key);
    record.buffered = false;
  }
  updated_at_ns_ = now;
  ++counters_.retired;
}

PoseObservationAcceptance
SceneRuntimeStateOwner::ObservePose(PoseSourceObservation observation,
                                    const std::string_view apply_policy) {
  ValidateObservation(observation);
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  return ObservePoseLocked(std::move(observation), apply_policy, now);
}

PoseObservationAcceptance SceneRuntimeStateOwner::ObservePoseLocked(
    PoseSourceObservation observation, const std::string_view apply_policy,
    const std::int64_t now) {
  const auto observation_key = observation.key;
  auto found = pose_records_.find(observation_key);
  if (found != pose_records_.end()) {
    const auto &current = found->second.observation;
    if (observation.source_epoch_order < current.source_epoch_order) {
      Conflict("pose.source_epoch_order", core::ProblemKind::stale);
    }
    if (observation.source_epoch_order == current.source_epoch_order) {
      if (observation.source_epoch != current.source_epoch) {
        Conflict("pose.source_epoch", core::ProblemKind::mismatch);
      }
      if (observation.source_sequence < current.source_sequence) {
        Conflict("pose.source_sequence", core::ProblemKind::stale);
      }
      if (observation.source_sequence == current.source_sequence) {
        if (observation == current) {
          return {PoseObservationDisposition::kDuplicate,
                  initialization_generation_,
                  observation.payload_quality == PoseSourceQuality::kGood &&
                      observation.expires_at_ns >= now};
        }
        Conflict("pose.source_sequence", core::ProblemKind::mismatch);
      }
    }
  }

  const bool fresh = observation.payload_quality == PoseSourceQuality::kGood &&
                     observation.expires_at_ns >= now;
  const bool can_apply =
      fresh && observation.eligible &&
      IsImmediatePosePolicy(apply_policy.empty()
                                ? std::string_view(observation.key.policy_id)
                                : apply_policy);
  const bool was_buffered =
      found != pose_records_.end() && found->second.buffered;
  PoseObservationDisposition disposition =
      PoseObservationDisposition::kObservedOnly;
  bool buffered = false;
  if (state_ == SceneInitializationState::kOpen && can_apply) {
    disposition = PoseObservationDisposition::kApplyNow;
  } else if (IsPending(state_) && can_apply) {
    buffered = true;
    disposition = was_buffered ? PoseObservationDisposition::kReplacedBuffered
                               : PoseObservationDisposition::kBuffered;
    ++counters_.buffered;
    if (was_buffered) {
      ++counters_.buffer_replaced;
    }
  }
  pose_records_.insert_or_assign(observation_key,
                                 PoseRecord{std::move(observation), buffered});
  updated_at_ns_ = now;
  return {disposition, initialization_generation_, fresh};
}

SceneRuntimeStateSnapshot SceneRuntimeStateOwner::Snapshot() const {
  const auto now = Now();
  std::lock_guard lock(mutex_);
  return SnapshotLocked(now);
}

SceneRuntimeStateSnapshot
SceneRuntimeStateOwner::SnapshotLocked(const std::int64_t now) const {
  std::vector<PoseSourceLifetimeSnapshot> pose_sources;
  pose_sources.reserve(pose_records_.size());
  for (const auto &[key, record] : pose_records_) {
    static_cast<void>(key);
    pose_sources.push_back(PoseSourceLifetimeSnapshot{
        record.observation,
        record.observation.payload_quality == PoseSourceQuality::kGood &&
            record.observation.expires_at_ns >= now,
        record.buffered,
    });
  }
  return {
      initialization_generation_,
      initialization_token_,
      state_,
      deferred_,
      runtime_identity_,
      reason_,
      error_,
      started_at_ns_,
      updated_at_ns_,
      active_replay_id_,
      counters_,
      std::move(pose_sources),
      carried_object_losses_,
  };
}

PoseObserverSessionsView SceneRuntimeStateOwner::SessionsViewLocked() const {
  PoseObserverSessionsView view{++pose_sessions_read_sequence_,
                                runtime_identity_,
                                {}};
  view.sessions.reserve(pose_observer_sessions_.size());
  for (const auto &[source_id, session] : pose_observer_sessions_)
    view.sessions.push_back(
        {source_id, session.source_epoch, session.source_epoch_order});
  return view;
}

PoseObserverOpenResult
SceneRuntimeStateOwner::OpenPoseObserver(const PoseObserverOpenRequest &request) {
  const auto refused = [](const PoseObserverOpenRefusal refusal) {
    PoseObserverOpenResult result;
    result.refusal = refusal;
    return result;
  };
  std::lock_guard lock(mutex_);
  ++change_revision_;
  if (!runtime_identity_.has_value() ||
      *runtime_identity_ != request.expected_runtime_identity)
    return refused(PoseObserverOpenRefusal::kIdentityChanged);
  if (auto offender = FirstUnconfiguredBindingLocked(request.source_id,
                                                     request.bindings)) {
    auto result = refused(PoseObserverOpenRefusal::kNotConfigured);
    result.unconfigured = std::move(*offender);
    return result;
  }
  const auto found = pose_observer_sessions_.find(request.source_id);
  std::uint64_t source_epoch_order = 1U;
  if (found != pose_observer_sessions_.end()) {
    if (found->second.runtime_identity == *runtime_identity_ &&
        found->second.source_epoch == request.source_epoch) {
      if (found->second.bindings != request.bindings)
        return refused(PoseObserverOpenRefusal::kRequestConflict);
      source_epoch_order = found->second.source_epoch_order;
    } else {
      if (found->second.source_epoch_order >= kMaximumSafeInteger)
        return refused(PoseObserverOpenRefusal::kEpochExhausted);
      source_epoch_order = found->second.source_epoch_order + 1U;
    }
  }
  for (const auto &binding : request.bindings) {
    if (!binding.eligible)
      continue;
    for (const auto &[other_source_id, other_session] :
         pose_observer_sessions_) {
      if (other_source_id == request.source_id ||
          other_session.runtime_identity != *runtime_identity_)
        continue;
      if (std::any_of(other_session.bindings.begin(),
                      other_session.bindings.end(),
                      [&](const PoseObserverBinding &other) {
                        return other.eligible &&
                               other.object_id == binding.object_id;
                      }))
        return refused(PoseObserverOpenRefusal::kWriterConflict);
    }
  }
  pose_observer_sessions_.insert_or_assign(
      request.source_id,
      PoseObserverSession{*runtime_identity_, request.source_epoch,
                          source_epoch_order, request.bindings});
  return {std::nullopt, {}, *runtime_identity_, source_epoch_order,
          SessionsViewLocked()};
}

PoseSessionObservationResult SceneRuntimeStateOwner::ObserveSessionPose(
    const PoseSessionObservationRequest &request) {
  const auto refused = [](const PoseSessionObservationRefusal refusal) {
    return PoseSessionObservationResult{refusal, std::nullopt};
  };
  const auto now = Now();
  std::lock_guard lock(mutex_);
  ++change_revision_;
  if (!runtime_identity_.has_value() ||
      *runtime_identity_ != request.expected_runtime_identity)
    return refused(PoseSessionObservationRefusal::kIdentityChanged);
  const auto session = pose_observer_sessions_.find(request.key.source_id);
  if (session == pose_observer_sessions_.end() ||
      session->second.runtime_identity != *runtime_identity_ ||
      session->second.source_epoch != request.source_epoch)
    return refused(PoseSessionObservationRefusal::kSessionStale);
  const auto &bindings = session->second.bindings;
  const auto declared = std::lower_bound(
      bindings.begin(), bindings.end(),
      PoseObserverBinding{request.key.object_id, request.key.policy_id, false});
  if (declared == bindings.end() ||
      declared->object_id != request.key.object_id ||
      declared->policy_id != request.key.policy_id ||
      (request.eligible && !declared->eligible) ||
      (request.eligible &&
       request.payload_quality != PoseSourceQuality::kGood))
    return refused(PoseSessionObservationRefusal::kNotDeclared);
  const auto replay = pose_observation_replays_.find(request.key);
  if (replay != pose_observation_replays_.end() &&
      replay->second.observation.source_epoch_order ==
          session->second.source_epoch_order &&
      replay->second.observation.source_sequence == request.source_sequence) {
    const auto &exact_record = replay->second;
    const bool exact =
        exact_record.runtime_identity == *runtime_identity_ &&
        exact_record.requested_lifetime_ns == request.lifetime_ns &&
        exact_record.observation.source_epoch == request.source_epoch &&
        exact_record.observation.payload_quality == request.payload_quality &&
        exact_record.observation.eligible == request.eligible &&
        exact_record.observation.payload == request.payload;
    if (!exact)
      return refused(PoseSessionObservationRefusal::kRequestConflict);
    return {std::nullopt, exact_record};
  }
  const auto observed_at = request.observed_at_ns;
  if (observed_at < 0 ||
      request.lifetime_ns >
          static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() -
                                     observed_at))
    return refused(PoseSessionObservationRefusal::kExpiryInvalid);
  PoseSourceObservation observation{
      request.key,
      request.source_epoch,
      session->second.source_epoch_order,
      request.source_sequence,
      observed_at,
      observed_at + static_cast<std::int64_t>(request.lifetime_ns),
      request.payload_quality,
      request.eligible,
      request.payload,
  };
  const auto &bundle = request.policy_bundle;
  if (!bundle.has_value() ||
      bundle->retained_bundle_id != runtime_identity_->retained_bundle_id ||
      bundle->graph_revision != runtime_identity_->graph_revision)
    return refused(PoseSessionObservationRefusal::kPolicyBundleMismatch);
  ValidateObservation(observation);
  const auto acceptance =
      ObservePoseLocked(observation, bundle->apply_policy, now);
  const auto [stored, inserted] = pose_observation_replays_.insert_or_assign(
      request.key,
      PoseObservationReplay{*runtime_identity_, request.lifetime_ns,
                            std::move(observation), acceptance, std::nullopt,
                            std::nullopt});
  static_cast<void>(inserted);
  return {std::nullopt, stored->second};
}

bool SceneRuntimeStateOwner::PoseReplayIsCurrentLocked(
    const PoseObservationReplay &record) const {
  if (!runtime_identity_ || *runtime_identity_ != record.runtime_identity)
    return false;
  const auto &observation = record.observation;
  const auto session = pose_observer_sessions_.find(observation.key.source_id);
  const auto replay = pose_observation_replays_.find(observation.key);
  return session != pose_observer_sessions_.end() &&
         session->second.runtime_identity == record.runtime_identity &&
         session->second.source_epoch == observation.source_epoch &&
         session->second.source_epoch_order == observation.source_epoch_order &&
         replay != pose_observation_replays_.end() &&
         replay->second.runtime_identity == record.runtime_identity &&
         replay->second.observation == observation;
}

bool SceneRuntimeStateOwner::PoseReplayIsCurrent(
    const PoseObservationReplay &record) const {
  std::lock_guard lock(mutex_);
  return PoseReplayIsCurrentLocked(record);
}

bool SceneRuntimeStateOwner::StorePoseReplayIfCurrent(
    const PoseObservationReplay &record) {
  std::lock_guard lock(mutex_);
  ++change_revision_;
  if (!PoseReplayIsCurrentLocked(record))
    return false;
  pose_observation_replays_.at(record.observation.key) = record;
  return true;
}

PoseSessionState SceneRuntimeStateOwner::ReadPoseSessions() const {
  const auto now = Now();
  std::lock_guard lock(mutex_);
  return {SnapshotLocked(now), pose_observer_sessions_, pose_observation_replays_,
          pose_provider_origins_};
}

std::optional<PoseObservationKey>
SceneRuntimeStateOwner::FirstUnconfiguredBindingLocked(
    const std::string_view source_id,
    const std::vector<PoseObserverBinding> &bindings) const {
  for (const auto &binding : bindings) {
    PoseObservationKey key{std::string(source_id), binding.object_id,
                           binding.policy_id};
    const auto configured = std::find_if(
        configured_pose_sources_.bindings.begin(),
        configured_pose_sources_.bindings.end(),
        [&](const ConfiguredPoseBinding &row) { return row.key == key; });
    if (configured == configured_pose_sources_.bindings.end() ||
        (binding.eligible && !configured->eligible))
      return key;
  }
  return std::nullopt;
}

void SceneRuntimeStateOwner::ConfigurePoseSources(
    const std::uint64_t order, ConfiguredPoseSourceSet sources) {
  std::lock_guard lock(mutex_);
  ++change_revision_;
  if (order <= configured_pose_sources_order_)
    return;
  configured_pose_sources_order_ = order;
  configured_pose_sources_ = std::move(sources);
  for (auto it = pose_observer_sessions_.begin();
       it != pose_observer_sessions_.end();) {
    if (!FirstUnconfiguredBindingLocked(it->first, it->second.bindings)) {
      ++it;
      continue;
    }
    const auto &ended = it->first;
    std::erase_if(pose_records_, [&](const auto &entry) {
      return entry.first.source_id == ended;
    });
    std::erase_if(pose_observation_replays_, [&](const auto &entry) {
      return entry.first.source_id == ended;
    });
    it = pose_observer_sessions_.erase(it);
  }
  std::erase_if(pose_provider_origins_, [&](const auto &origin) {
    return std::none_of(configured_pose_sources_.bindings.begin(),
                        configured_pose_sources_.bindings.end(),
                        [&](const ConfiguredPoseBinding &binding) {
                          return binding.key == origin.first &&
                                 binding.eligible;
                        });
  });
}

void SceneRuntimeStateOwner::RetainPoseProviderOrigin(
    const PoseObservationKey &key, const bool eligible,
    core::SceneObjectProviderEvidenceDTO evidence) {
  std::lock_guard lock(mutex_);
  ++change_revision_;
  if (std::any_of(configured_pose_sources_.bindings.begin(),
                  configured_pose_sources_.bindings.end(),
                  [&](const ConfiguredPoseBinding &binding) {
                    return binding.key == key && binding.eligible == eligible;
                  }))
    pose_provider_origins_.insert_or_assign(key, std::move(evidence));
}

bool SceneRuntimeStateOwner::SceneRuntimeChangedSince(
    const SceneRuntimeChangeMark &mark) const {
  const auto now = Now();
  std::lock_guard lock(mutex_);
  return change_revision_ != mark.change_revision ||
         (mark.fresh_until_ns.has_value() && now > *mark.fresh_until_ns);
}

SceneRuntimeRead SceneRuntimeStateOwner::ReadSceneRuntime() const {
  const auto now = Now();
  std::lock_guard lock(mutex_);
  SceneRuntimeRead read{++scene_runtime_read_sequence_, {change_revision_, std::nullopt},
                        SnapshotLocked(now), {}, configured_pose_sources_.joint_states};
  // The value changes with time only when a fresh source's expiry passes.
  for (const auto &source : read.snapshot.pose_sources) {
    if (!source.fresh) continue;
    const auto expiry = source.observation.expires_at_ns;
    if (!read.change.fresh_until_ns.has_value() || expiry < *read.change.fresh_until_ns)
      read.change.fresh_until_ns = expiry;
  }
  if (runtime_identity_.has_value()) {
    for (const auto &[key, replay] : pose_observation_replays_) {
      if (replay.runtime_identity == *runtime_identity_ &&
          replay.application.has_value() &&
          replay.application->pose_measurement.has_value())
        read.measured_replays.emplace(key, replay);
    }
  }
  return read;
}

CanonicalValue
SceneRuntimeStateValue(const SceneRuntimeStateSnapshot &snapshot) {
  ValidateSafeInteger(snapshot.initialization_generation,
                      "initialization_generation");
  ValidateText(snapshot.reason, "reason", kMaximumReasonBytes, true);
  if (snapshot.initialization_token.has_value()) {
    ValidateText(*snapshot.initialization_token, "initialization_token",
                 kMaximumIdentifierBytes);
  }
  if (snapshot.error.has_value()) {
    ValidateText(*snapshot.error, "error", kMaximumErrorBytes);
  }
  CanonicalValue::Array pose_sources;
  pose_sources.reserve(snapshot.pose_sources.size());
  for (const auto &source : snapshot.pose_sources) {
    pose_sources.emplace_back(PoseLifetimeValue(source));
  }
  const auto identity = snapshot.runtime_identity.has_value()
                            ? RuntimeIdentityValue(*snapshot.runtime_identity)
                            : CanonicalValue(nullptr);
  CanonicalValue::Object result{
      {"active_replay_id",
       OptionalNumber(snapshot.active_replay_id, "active_replay_id")},
      {"api_version",
       CanonicalValue(std::string(kSceneRuntimeStateSnapshotApiVersion))},
      {"counters", CountersValue(snapshot.counters)},
      {"deferred", CanonicalValue(snapshot.deferred)},
      {"error", OptionalString(snapshot.error)},
      {"initialization_generation",
       Number(snapshot.initialization_generation, "initialization_generation")},
      {"initialization_token", OptionalString(snapshot.initialization_token)},
      {"pose_sources", CanonicalValue(std::move(pose_sources))},
      {"reason", CanonicalValue(snapshot.reason)},
      {"runtime_identity", identity},
      {"started_at_ns", Number(snapshot.started_at_ns, "started_at_ns")},
      {"state", CanonicalValue(std::string(ToString(snapshot.state)))},
      {"updated_at_ns", Number(snapshot.updated_at_ns, "updated_at_ns")},
  };
  if (!snapshot.carried_object_losses.empty()) {
    CanonicalValue::Array losses;
    for (const auto &loss : snapshot.carried_object_losses) {
      const auto &response = loss.on_grasp_lost;
      losses.emplace_back(CanonicalValue::Object{
          {"carried_object_attachment_id",
           CanonicalValue(loss.carried_object_attachment_id)},
          {"code", CanonicalValue(std::string(
                       core::kCarriedObjectLostRow.code))},
          {"command_target_id", CanonicalValue(loss.command_target_id)},
          {"controllable_component_id",
           CanonicalValue(loss.controllable_component_id)},
          {"event_id", CanonicalValue(loss.event_id)},
          {"error", core::ErrorCanonicalValue(loss.error)},
          {"on_grasp_lost",
           CanonicalValue(CanonicalValue::Object{
               {"detach", CanonicalValue(response.detach)},
               {"raise_alarm", CanonicalValue(response.raise_alarm)},
               {"set_key", response.set_key
                               ? CanonicalValue(*response.set_key)
                               : CanonicalValue(nullptr)},
               {"stop_motion", CanonicalValue(response.stop_motion)}})},
          {"scene_resource_id", CanonicalValue(loss.scene_resource_id)}});
      // The signal's state, its typed error only on a failed publication,
      // and a carrier Stop that never reached the Kernel (OD-499 (53)).
      if (loss.signal || loss.signal_error || loss.stop_error) {
        losses.back() = CanonicalValue([&] {
          auto row = losses.back().as_object();
          if (loss.signal)
            row.emplace_back("signal", CanonicalValue(std::string(ToString(*loss.signal))));
          if (loss.signal_error)
            row.emplace_back("signal_error", CanonicalValue(*loss.signal_error));
          if (loss.stop_error)
            row.emplace_back("stop_error", CanonicalValue(*loss.stop_error));
          return row;
        }());
      }
    }
    result.emplace_back("carried_object_losses",
                        CanonicalValue(std::move(losses)));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue PoseObserverSessionsValue(const PoseObserverSessionsView &view) {
  CanonicalValue::Array sessions;
  sessions.reserve(view.sessions.size());
  for (const auto &session : view.sessions) {
    sessions.emplace_back(CanonicalValue::Object{
        {"source_id", CanonicalValue(session.source_id)},
        {"source_epoch", CanonicalValue(session.source_epoch)},
        {"source_epoch_order",
         Number(session.source_epoch_order, "source_epoch_order")},
    });
  }
  return CanonicalValue(CanonicalValue::Object{
      {"runtime_identity", view.runtime_identity.has_value()
                               ? RuntimeIdentityValue(*view.runtime_identity)
                               : CanonicalValue(nullptr)},
      {"sessions", CanonicalValue(std::move(sessions))},
  });
}

std::string_view
ToString(const SceneRuntimePoseApplicationStatus status) noexcept {
  switch (status) {
  case SceneRuntimePoseApplicationStatus::kNotRequested:
    return "not_requested";
  case SceneRuntimePoseApplicationStatus::kDeferredBeforePlanning:
    return "deferred_before_planning";
  case SceneRuntimePoseApplicationStatus::kDeferredBetweenNodes:
    return "deferred_between_nodes";
  case SceneRuntimePoseApplicationStatus::kBuffered:
    return "buffered";
  case SceneRuntimePoseApplicationStatus::kCommitted:
    return "committed";
  case SceneRuntimePoseApplicationStatus::kAlreadyApplied:
    return "already_applied";
  case SceneRuntimePoseApplicationStatus::kSkippedAttached:
    return "skipped_attached";
  case SceneRuntimePoseApplicationStatus::kUnchanged:
    return "unchanged";
  }
  return {};
}

bool SceneRuntimePoseApplicationRetainsPlanningEvidence(
    const SceneRuntimePoseApplicationStatus status) noexcept {
  switch (status) {
  case SceneRuntimePoseApplicationStatus::kCommitted:
  case SceneRuntimePoseApplicationStatus::kAlreadyApplied:
  case SceneRuntimePoseApplicationStatus::kUnchanged:
    return true;
  case SceneRuntimePoseApplicationStatus::kNotRequested:
  case SceneRuntimePoseApplicationStatus::kDeferredBeforePlanning:
  case SceneRuntimePoseApplicationStatus::kDeferredBetweenNodes:
  case SceneRuntimePoseApplicationStatus::kBuffered:
  case SceneRuntimePoseApplicationStatus::kSkippedAttached:
    return false;
  }
  return false;
}

bool SceneRuntimePoseApplicationResult::valid() const noexcept {
  if (pose_measurement &&
      (pose_measurement->baseline_offset.has_value() !=
           pose_measurement->drift.has_value() ||
       (std::holds_alternative<SceneRuntimeMeasuredBody>(
            pose_measurement->measured_against) !=
        pose_measurement->holder.has_value()) ||
       (std::holds_alternative<std::string>(
            pose_measurement->measured_against) &&
        (std::get<std::string>(pose_measurement->measured_against) !=
             "cell frame" ||
         pose_measurement->source_header_frame_id.has_value())))) {
    return false;
  }
  switch (status) {
  case SceneRuntimePoseApplicationStatus::kNotRequested:
  case SceneRuntimePoseApplicationStatus::kDeferredBeforePlanning:
  case SceneRuntimePoseApplicationStatus::kDeferredBetweenNodes:
  case SceneRuntimePoseApplicationStatus::kBuffered:
    return !scene_request_key.has_value() && !projection_revision.has_value() &&
           !update_status.has_value();
  case SceneRuntimePoseApplicationStatus::kCommitted:
    return scene_request_key.has_value() &&
           projection_revision.has_value() && projection_revision->valid() &&
           update_status.has_value();
  case SceneRuntimePoseApplicationStatus::kAlreadyApplied:
  case SceneRuntimePoseApplicationStatus::kSkippedAttached:
  case SceneRuntimePoseApplicationStatus::kUnchanged:
    return scene_request_key.has_value() &&
           projection_revision.has_value() && projection_revision->valid() &&
           !update_status.has_value();
  }
  return false;
}

} // namespace manyforge::headless
