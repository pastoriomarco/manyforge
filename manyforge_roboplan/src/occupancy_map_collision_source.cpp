#include <manyforge_roboplan/occupancy_map_collision_source.hpp>

#include <stdexcept>
#include <utility>

#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>

namespace manyforge::roboplan_backend {
namespace {

class ControlOccupancyMapSource final : public core::IOccupancyMapSource {
 public:
  ControlOccupancyMapSource(std::shared_ptr<const IOccupancyMapControl> control,
                            std::shared_ptr<OccupancyMapCollisionSourceOwner::Release> release)
      : control_(std::move(control)), release_(std::move(release)) {}

  // The last holder's thread: the owner still holds the control, so this
  // only counts it down and signals; it frees nothing of the map.
  ~ControlOccupancyMapSource() override {
    control_.reset();
    release_->released.store(true, std::memory_order_release);
    if (release_->on_released) release_->on_released();
  }

  [[nodiscard]] core::OccupancyMapPin Read() const noexcept override {
    // The view's snapshot is never null. The returned pin carries the
    // revision's own collision pin, so the tree stays in its slot until the
    // query or pass drops it; `Snapshot::collision` alone owns nothing.
    // Dropping a pin frees nothing here: the map core reclaims its
    // revisions on its owner. The incarnation is the planner's and the
    // mask's concern: a collision query checks whatever map the view shows.
    const auto view = control_->Read();
    auto collision = occupancy_map::PinCollision(view.snapshot);
    const coal::OcTree* const tree = collision.get();
    return core::OccupancyMapPin::Held(view.snapshot->revision, tree, std::move(collision));
  }

 private:
  std::shared_ptr<const IOccupancyMapControl> control_;
  std::shared_ptr<OccupancyMapCollisionSourceOwner::Release> release_;
};

}  // namespace

OccupancyMapCollisionSourceOwner::OccupancyMapCollisionSourceOwner(
    std::shared_ptr<const IOccupancyMapControl> control, std::function<void()> on_released)
    : control_(std::move(control)), release_(std::make_shared<Release>()) {
  if (!control_) {
    throw std::invalid_argument("an occupancy map source needs the map's control");
  }
  release_->on_released = std::move(on_released);
  source_ = std::make_shared<const ControlOccupancyMapSource>(control_, release_);
}

// The owner's thread, after the source's last release: the control's final
// release (see the class).
OccupancyMapCollisionSourceOwner::~OccupancyMapCollisionSourceOwner() = default;

}  // namespace manyforge::roboplan_backend
