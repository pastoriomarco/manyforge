#include <manyforge_roboplan/occupancy_mask_authority.hpp>

#include <stdexcept>
#include <tuple>
#include <utility>

namespace manyforge::roboplan_backend {

OccupancyMaskAuthority::OccupancyMaskAuthority(std::shared_ptr<IOccupancyMapControl> control,
                                               Ports ports)
    : control_(std::move(control)), ports_(std::move(ports)),
      request_(std::make_shared<Request>()) {
  if (!control_ || !ports_.stamp_now_ns || !ports_.owner_failed) {
    throw std::invalid_argument("an occupancy mask authority needs the map's control and its ports");
  }
  // On the map's owner thread: mark, then wake the designated builder, if
  // any (one leaf lock for the copy; the wake outside it). The request owns
  // what it uses: it may outlive this authority inside the map.
  control_->SetMaskRequest([request = request_] {
    request->pending.store(true, std::memory_order_release);
    std::shared_ptr<CollisionBuildWake> target;
    {
      const std::lock_guard lock(request->mutex);
      target = request->target;
    }
    if (target) target->Wake();
  });
}

std::shared_ptr<CollisionBuildWake> OccupancyMaskAuthority::Designate(
    std::shared_ptr<CollisionBuildWake> builder) noexcept {
  const std::lock_guard lock(request_->mutex);
  std::swap(builder, request_->target);
  return builder;
}

bool OccupancyMaskAuthority::Designated(const CollisionBuildWake &from) const {
  const std::lock_guard lock(request_->mutex);
  return request_->target.get() == &from;
}

std::optional<OccupancyMaskAuthority::Outcome> OccupancyMaskAuthority::Submit(
    const CollisionBuildWake &from, const std::uint64_t incarnation,
    std::shared_ptr<const OccupancyMask> mask) {
  if (!mask || !Designated(from)) return std::nullopt;
  std::shared_ptr<const OccupancyMask> sent = std::move(mask);
  std::shared_ptr<const OccupancyMask> displaced;  // Released after the lock.
  {
    const std::lock_guard lock(committed_mutex_);
    // Only a newer (incarnation, world revision) is kept for reissue: a
    // delayed older submission never replaces it.
    if (!committed_.mask ||
        std::tie(incarnation, sent->world_revision) >=
            std::tie(committed_.incarnation, committed_.mask->world_revision)) {
      displaced = std::exchange(committed_.mask, sent);
      committed_.incarnation = incarnation;
    }
  }
  return Send(incarnation, std::move(sent));
}

std::optional<OccupancyMaskAuthority::Outcome> OccupancyMaskAuthority::ServiceRequest(
    const CollisionBuildWake &from) {
  if (!request_->pending.load(std::memory_order_acquire) || !Designated(from) ||
      !request_->pending.exchange(false, std::memory_order_acq_rel)) {
    return std::nullopt;
  }
  Committed reissue;
  {
    const std::lock_guard lock(committed_mutex_);
    if (!committed_.mask) return std::nullopt;
    reissue = committed_;
  }
  // The same world, valid from the rewound clock's now (never re-dated by
  // the map itself).
  auto mask = std::make_shared<OccupancyMask>(*reissue.mask);
  mask->valid_from_ns = ports_.stamp_now_ns();
  std::shared_ptr<const OccupancyMask> sent = std::move(mask);
  std::shared_ptr<const OccupancyMask> displaced;  // Released after the lock.
  {
    const std::lock_guard lock(committed_mutex_);
    // Unless a newer world was submitted meanwhile.
    if (committed_.mask == reissue.mask) displaced = std::exchange(committed_.mask, sent);
  }
  return Send(reissue.incarnation, std::move(sent));
}

OccupancyMaskAuthority::Outcome OccupancyMaskAuthority::Send(
    const std::uint64_t incarnation, std::shared_ptr<const OccupancyMask> mask) {
  if (ports_.owner_failed()) return std::nullopt;
  auto checked = control_->CheckMask(std::move(mask));
  const auto refusal = control_->SetMask(incarnation, std::move(checked));
  control_->AfterCommit();
  return refusal;
}

}  // namespace manyforge::roboplan_backend
