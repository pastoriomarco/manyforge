#include <manyforge_roboplan/occupancy_map_host.hpp>

#include <manyforge_roboplan/host_error_report.hpp>
#include <manyforge_roboplan/process_contained_candidate_client.hpp>

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <exception>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace manyforge::roboplan_backend {

core::Result<std::shared_ptr<OccupancyMapHost>> MakeOccupancyMapHost(
    core::ControllableComponentId component_id, std::shared_ptr<IOccupancyMapControl> control,
    OccupancyMaskAuthority::Ports ports, std::function<void()> on_released) {
  using Result = core::Result<std::shared_ptr<OccupancyMapHost>>;
  if (control->MaxSerializedBytes() > kDefaultPlannerOccupancyMapBytes) {
    auto error = core::MakeError(core::error_codes::kOccupancyMapPlannerBoundExceeded);
    error.producer = "occupancy_map_host";
    return Result::Err(std::move(error));
  }
  // Before any effect: a map whose initial planner encoding fails is refused.
  auto initial = EncodeEmptyOccupancyMapForPlanner(*control);
  if (!initial.ok()) return Result::Err(std::move(initial.error()));
  auto mask = std::make_shared<OccupancyMaskAuthority>(control, std::move(ports));
  auto source =
      std::make_shared<OccupancyMapCollisionSourceOwner>(control, std::move(on_released));
  auto planner = std::make_shared<PlannerOccupancyMapFeed>(control, source->source(),
                                                           std::move(initial.value()));
  return Result::Ok(std::make_shared<OccupancyMapHost>(
      OccupancyMapHost{std::move(component_id), std::move(control), std::move(mask),
                       std::move(source), std::move(planner)}));
}

namespace {

core::ErrorDTO EncodingFailed(const std::string_view external_text) {
  auto error = core::MakeError(core::error_codes::kOccupancyMapPlannerEncodingFailed);
  error.producer = "occupancy_map_host";
  core::SetExternalText(error, external_text);
  return error;
}

// An encoding failure with the reason of its context (the external OS text
// kept); an invariant violation (the map core's) stays as it is.
core::ErrorDTO InContext(core::ErrorDTO error, const core::ErrorReason reason) {
  if (error.code == core::error_codes::kOccupancyMapPlannerEncodingFailed) error.reason = reason;
  return error;
}

}  // namespace

core::Result<PlannerOccupancyMap> EncodeOccupancyMapForPlanner(OccupancyMapView view) {
  const auto incarnation = view.incarnation;
  const auto revision = view.snapshot->revision;
  auto serialized = occupancy_map::Serialize(*view.snapshot);
  view = {};  // The pin goes here, before the memfd work.
  if (std::holds_alternative<occupancy_map::Error>(serialized)) {
    // A published revision always serializes: a defect of the map core.
    return core::Result<PlannerOccupancyMap>::Err(
        core::MakeError(core::error_codes::kInvariantViolation));
  }
  try {
    return core::Result<PlannerOccupancyMap>::Ok(PlannerOccupancyMap{
        incarnation, revision,
        RoboPlanOccupancyMap::Create(std::get<occupancy_map::Bytes>(serialized))});
  } catch (const std::exception &failure) {
    // memfd_create, write or seal refused (RoboPlanOccupancyMap::Create):
    // the OS text rides along as external text.
    return core::Result<PlannerOccupancyMap>::Err(EncodingFailed(failure.what()));
  }
}

core::Result<PlannerOccupancyMap> EncodeOccupancyMapForPlanner(
    const IOccupancyMapControl &control) {
  return EncodeOccupancyMapForPlanner(control.Read());
}

core::Result<std::shared_ptr<const RoboPlanOccupancyMap>> EncodeEmptyOccupancyMapForPlanner(
    const IOccupancyMapControl &control) {
  using Result = core::Result<std::shared_ptr<const RoboPlanOccupancyMap>>;
  // The incarnation is envelope metadata: not part of the bytes.
  auto encoded = EncodeOccupancyMapForPlanner(OccupancyMapView{0U, control.Empty()});
  // At configuration: the Load is refused.
  if (!encoded.ok())
    return Result::Err(
        InContext(std::move(encoded.error()), core::ErrorReason::occupancy_map_load_refused));
  return Result::Ok(std::move(encoded.value().map));
}

PlannerOccupancyMapFeed::PlannerOccupancyMapFeed(std::shared_ptr<IOccupancyMapControl> control,
                                                 core::OccupancyMapSourcePtr source,
                                                 std::shared_ptr<const RoboPlanOccupancyMap> initial)
    : source_(std::move(source)), control_(std::move(control)), initial_(std::move(initial)),
      current_{0U, 0U, initial_} {}

namespace {

bool Before(const PlannerOccupancyMap &a, const PlannerOccupancyMap &b) noexcept {
  return a.incarnation < b.incarnation ||
         (a.incarnation == b.incarnation && a.revision < b.revision);
}

}  // namespace

PlannerOccupancyMap PlannerOccupancyMapFeed::Current() {
  std::uint64_t incarnation{};
  std::uint64_t revision{};
  {
    std::lock_guard lock(mutex_);
    // One reader: the caller encoding now offers its result itself.
    if (encoding_) return current_;
    encoding_ = true;
    incarnation = current_.incarnation;
    revision = current_.revision;
  }
  // The encoder, with no lock held.
  std::optional<core::Result<PlannerOccupancyMap>> encoded;
  {
    auto view = control_->Read();
    if (view.incarnation != incarnation || view.snapshot->revision != revision)
      encoded = EncodeOccupancyMapForPlanner(std::move(view));
  }  // An unchanged revision's pin goes here.
  PlannerOccupancyMap replaced;  // Its memfd is closed after the lock.
  PlannerOccupancyMap result;
  bool raise = false;
  bool clear = false;
  {
    std::lock_guard lock(mutex_);
    encoding_ = false;
    if (encoded && encoded->ok()) {
      // Only forward: an Install attached meanwhile may be newer.
      replaced = Before(current_, encoded->value())
                     ? std::exchange(current_, std::move(encoded->value()))
                     : std::move(encoded->value());
      clear = std::exchange(failure_raised_, false);
    } else if (encoded && !failure_raised_) {
      failure_raised_ = raise = true;
    }
    result = current_;
  }
  // A live update: the planner keeps its previous map until one encodes.
  if (raise)
    encoding_condition_.Raise(InContext(std::move(encoded->error()),
                                        core::ErrorReason::occupancy_map_update_kept_previous));
  if (clear) encoding_condition_.Clear();
  return result;
}

PlannerOccupancyMapFeed::~PlannerOccupancyMapFeed() = default;

std::uint64_t PlannerOccupancyMapFeed::AttachInstalled() {
  const auto incarnation = control_->Incarnation();
  PlannerOccupancyMap replaced;  // Its memfd is closed after the lock.
  std::lock_guard lock(mutex_);
  // Already an encoding of this incarnation (or a later one): kept.
  if (incarnation > current_.incarnation)
    replaced = std::exchange(current_, PlannerOccupancyMap{incarnation, 0U, initial_});
  return incarnation;
}

void PlannerOccupancyMapSlot::Bind(std::shared_ptr<PlannerOccupancyMapFeed> feed) {
  // Before the feed is exposed, outside the lock: the installed incarnation
  // is attached to the feed's initial bytes, which every first request of
  // it shares (memory only; a no-op for an unchanged incarnation).
  const auto incarnation = feed ? feed->AttachInstalled() : 0U;
  std::shared_ptr<PlannerOccupancyMapFeed> previous;
  {
    std::lock_guard lock(mutex_);
    // The same feed in the same installation stays in its generation;
    // another map, none, or a new installation of the same map (a Load that
    // keeps it) starts the next one.
    if (bound_.feed == feed && incarnation_ == incarnation) return;
    incarnation_ = incarnation;
    previous = std::exchange(bound_.feed, std::move(feed));
    ++bound_.generation;
    generation_.store(bound_.generation, std::memory_order_release);
  }  // The previous feed is released outside the lock.
}

PlannerOccupancyMapSlot::Bound PlannerOccupancyMapSlot::Feed() const {
  std::lock_guard lock(mutex_);
  return bound_;
}

std::uint64_t PlannerOccupancyMapSlot::Generation() const noexcept {
  return generation_.load(std::memory_order_acquire);
}

OccupancyMapOfferingClient::OccupancyMapOfferingClient(
    std::unique_ptr<IRoboPlanCandidateClient> inner,
    std::shared_ptr<const PlannerOccupancyMapSlot> slot)
    : inner_(std::move(inner)), slot_(std::move(slot)),
      refusal_condition_(std::make_shared<HostCondition>("occupancy_map_offer")) {}

OccupancyMapOfferingClient::~OccupancyMapOfferingClient() {
  refusal_condition_->End();
}

std::uint64_t OccupancyMapOfferingClient::before_request() {
  // Prepared with no lock held: the slot's feed (a pointer copy), and its
  // encoding (the feed encodes outside its own lock).
  Prepared prepared;
  {
    auto bound = slot_->Feed();
    prepared.key.generation = bound.generation;
    if (bound.feed) {
      auto current = bound.feed->Current();
      prepared.key.encoded = current.map != nullptr;
      prepared.key.incarnation = current.incarnation;
      prepared.key.revision = current.revision;
      prepared.map = std::move(current.map);
    }
  }  // The feed copy goes here (it may hold a retired map's source).
  // The binding this caller prepared for (the backend's admission compares).
  const auto generation = prepared.key.generation;
  Prepared next;
  std::uint64_t epoch{};
  {
    std::lock_guard lock(mutex_);
    if (latest_.key < prepared.key) std::swap(latest_, prepared);
    // The inner client has it, or a later one: nothing to offer.
    if ((offered_ && !(*offered_ < latest_.key)) || latest_.key == refused_) return generation;
    next = latest_;
    epoch = model_epoch_;
  }
  // Outside every lock. Not waited for by anyone: a concurrent caller with a
  // later offer makes its own, and the inner client keeps the later one.
  make_offer(std::move(next), epoch);
  return generation;
}

OccupancyMapRestore OccupancyMapOfferingClient::restore_occupancy_map_offer() {
  Prepared next;
  std::uint64_t epoch{};
  {
    std::lock_guard lock(mutex_);
    // No model replacement since the inner client last took an offer (it
    // has this caller's, or a later one), or the latest was refused.
    if (offered_ || latest_.key == refused_) return {};
    next = latest_;
    epoch = model_epoch_;
  }
  // The latest prepared map in place of the retired or an earlier offer: no
  // encoding, no delivery, no reporting here (under the caller's projection
  // lock).
  OccupancyMapRestore restore;
  const auto restored =
      inner_->restore_retired_occupancy_map(next.map, next.key, restore.displaced);
  {
    std::lock_guard lock(mutex_);
    if (restored.ok()) {
      // Recorded only when it, or a later offer, ended up live.
      if (restored.value() && epoch == model_epoch_ && (!offered_ || *offered_ < next.key))
        offered_ = next.key;
      restore.refusal_ended = std::exchange(refusal_raised_, false);
    } else {
      refused_ = next.key;
      if (!std::exchange(refusal_raised_, true)) restore.refusal = restored.error();
    }
  }
  if (restore.refusal || restore.refusal_ended) restore.condition = refusal_condition_;
  // Released by the caller after its lock: possibly the map's last reference.
  restore.held = std::move(next.map);
  return restore;
}

void OccupancyMapOfferingClient::make_offer(Prepared next, const std::uint64_t epoch) {
  auto offer = inner_->offer_occupancy_map(next.map, next.key);
  bool raise = false;
  bool clear = false;
  {
    std::lock_guard lock(mutex_);
    if (offer.ok()) {
      // Made across a model replacement: not the worker's; offered again.
      if (epoch == model_epoch_ && (!offered_ || *offered_ < next.key)) offered_ = next.key;
      clear = std::exchange(refusal_raised_, false);
    } else {
      // Not taken: the inner client keeps its previous offer of this
      // generation, or none for a newer one; this one is not offered again.
      refused_ = next.key;
      raise = !std::exchange(refusal_raised_, true);
    }
  }
  if (raise) refusal_condition_->Raise(std::move(offer.error()));
  if (clear) refusal_condition_->Clear();
}

std::uint64_t OccupancyMapOfferingClient::installed_occupancy_map_generation() const noexcept {
  return slot_->Generation();
}

const RoboPlanCandidateBindingDTO &OccupancyMapOfferingClient::binding() const noexcept {
  return inner_->binding();
}

core::Result<core::TrajectoryDTO> OccupancyMapOfferingClient::compute(
    const RoboPlanCandidateRequestDTO &request, std::stop_token stop) {
  return inner_->compute(request, std::move(stop));
}

core::Result<core::TrajectoryDTO> OccupancyMapOfferingClient::compute_with_target(
    const RoboPlanCandidateRequestDTO &request, std::stop_token stop,
    std::optional<core::ControlledStateDTO> *target, std::optional<core::BlendSplitDTO>* blend_split,
    std::optional<std::uint64_t> *occupancy_map_revision) {
  return inner_->compute_with_target(request, std::move(stop), target, blend_split,
                                     occupancy_map_revision);
}

core::Result<std::vector<double>> OccupancyMapOfferingClient::solve_ik(
    const core::Pose3DTO &goal, const core::ResolvedFrameDTO &base_frame,
    const core::ResolvedFrameDTO &tcp_frame, const core::ControlledStateDTO &seed_state,
    const double timeout_s, std::stop_token stop,
    std::optional<std::uint64_t> *occupancy_map_revision) {
  return inner_->solve_ik(goal, base_frame, tcp_frame, seed_state, timeout_s, std::move(stop),
                          occupancy_map_revision);
}

core::Result<std::vector<double>> OccupancyMapOfferingClient::solve_ik_diagnostic(
    const core::Pose3DTO &goal, const core::ResolvedFrameDTO &base_frame,
    const core::ResolvedFrameDTO &tcp_frame, const core::ControlledStateDTO &seed_state,
    const double timeout_s, const std::optional<core::TolerancesDTO> &tolerances,
    std::stop_token stop) {
  return inner_->solve_ik_diagnostic(goal, base_frame, tcp_frame, seed_state, timeout_s,
                                     tolerances, std::move(stop));
}

bool OccupancyMapOfferingClient::requires_retained_projection() const noexcept {
  return inner_->requires_retained_projection();
}

core::Result<void> OccupancyMapOfferingClient::select_retained_projection(
    const RoboPlanCandidateProjectionDTO &projection) {
  return inner_->select_retained_projection(projection);
}

core::Result<void> OccupancyMapOfferingClient::replace_retained_model(
    const RoboPlanWorkerModelDTO &model, std::shared_ptr<const void> &retired) {
  auto replaced = inner_->replace_retained_model(model, retired);
  // The replacement dropped the worker's offer: the next request offers again.
  if (replaced.ok()) {
    std::lock_guard lock(mutex_);
    ++model_epoch_;
    offered_.reset();
    refused_.reset();
  }
  return replaced;
}

core::Result<void> OccupancyMapOfferingClient::offer_occupancy_map(
    std::shared_ptr<const RoboPlanOccupancyMap> map, const RoboPlanOccupancyMapOrder order) {
  return inner_->offer_occupancy_map(std::move(map), order);
}

core::Result<void> OccupancyMapOfferingClient::replace_retained_settings(
    const RoboPlanCandidateComputerConfig &settings) {
  return inner_->replace_retained_settings(settings);
}

}  // namespace manyforge::roboplan_backend
