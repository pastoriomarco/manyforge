#pragma once

#include <manyforge_core/types/geometry.hpp>
#include <manyforge_occupancy_map/snapshot_pin.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::occupancy_map {
struct Snapshot;
using SnapshotPin = Pinned<Snapshot>;
}  // namespace manyforge::occupancy_map

namespace manyforge::roboplan_backend {

/// The occupancy map's seams with the rest of the execution host (OD-649),
/// free of ROS and OctoMap. The map runs in the host on one non-RT thread;
/// its consumers pull it (Read), the host pushes the mask, Clear and the
/// Load reset.

/// An indexed triangle mesh; the map masks its convex hull. Immutable once
/// in a mask; the mask's shared owner keeps it alive for every update that
/// uses it, and its address is the core's preparation identity
/// (`occupancy_map::Mesh::identity`): one owner per distinct geometry.
struct OccupancyMaskMesh final {
  std::vector<core::Vector3DTO> vertices;
  std::vector<std::array<std::uint32_t, 3>> triangles;
};
struct OccupancyMaskBox final {
  /// Full edge lengths.
  core::Vector3DTO size_m;
};
struct OccupancyMaskSphere final {
  double radius_m{};
};
/// Along the body's z axis, centred on its origin.
struct OccupancyMaskCylinder final {
  double radius_m{};
  double height_m{};
};
using OccupancyMaskShape = std::variant<OccupancyMaskBox, OccupancyMaskSphere,
                                        OccupancyMaskCylinder,
                                        std::shared_ptr<const OccupancyMaskMesh>>;

/// What a mask body is. Robot links, tools and carried attachments are
/// mandatory and clear old evidence in their volume (`clear_robot_volume`).
/// Known scene objects are optional (setting `mask_scene_objects`) and clear
/// occupied cells centred inside their unpadded shape.
enum class OccupancyMaskRole : std::uint8_t { kRobot = 0, kTool, kAttachment, kSceneObject };

/// One body the map leaves out of its updates, in its real collision
/// geometry (no reduction to a box). `frame` is the TF frame name as
/// published (prefix included); the map poses the body at each depth
/// image's stamp.
struct OccupancyMaskBody final {
  /// The geometry's id in the authoritative collision projection (one
  /// body per id: a link with two collision shapes has two ids).
  std::string id;
  OccupancyMaskRole role{OccupancyMaskRole::kRobot};
  std::string frame;
  core::Pose3DTO pose_in_frame;
  OccupancyMaskShape shape;
};

/// The whole mask of one collision-world revision, replaced as one value.
///
/// Coverage contract: the producer derives `required_ids` from the
/// authoritative collision projection independently of the bodies it
/// assembles (every robot, tool and attachment geometry, and every scene
/// object while `MasksSceneObjects`), sorted and unique; the map refuses a
/// mask whose bodies do not carry exactly those ids, each once. Only a
/// projection with no such geometry has an empty mask, and says so
/// (`empty_world`).
struct OccupancyMask final {
  /// The collision world revision it was taken from; never decreases
  /// within one incarnation (an older one is refused as stale).
  std::uint64_t world_revision{};
  /// The stamp-clock time (ROS time of the host) from which this world
  /// holds: images stamped earlier were taken before the change (e.g. an
  /// attachment picked up) and are dropped (`superseded`).
  std::int64_t valid_from_ns{};
  std::vector<std::string> required_ids;
  /// True only when the projection has no geometry to mask (then
  /// `required_ids` and `bodies` are empty).
  bool empty_world{};
  std::vector<OccupancyMaskBody> bodies;
};

/// Why a mask was refused. Ordering is decided first, whatever the mask's
/// validity: a stale mask changes nothing; any other refusal removes the
/// mask in force (fail closed), is logged once by the host and is the
/// map's `last_mask_refusal` detail.
enum class OccupancyMaskRefusal : std::uint8_t {
  kNone = 0,
  /// Set for an incarnation that is no longer current (a mask delayed
  /// across a Load), or a `world_revision` below the highest one set for
  /// this incarnation, refused ones included (a refusal never lowers that
  /// floor; only the next Load resets it): the mask in force stays. Also
  /// the reason when a Clear drops a mask valid only from a time beyond the
  /// stamp clock's reach (the clock ran back: another stamp domain).
  kStale,
  /// Bodies missing for some of `required_ids`, a body whose id is not
  /// required, or an empty mask without `empty_world`.
  kIncomplete,
  /// Two bodies with one id, or `required_ids` not sorted and unique.
  kDuplicate,
  /// Over kMaxOccupancyMaskBodies bodies or kMaxOccupancyMaskFrames
  /// distinct frames.
  kTooManyBodies,
  /// Over kMaxOccupancyMaskMeshVertices vertices or
  /// kMaxOccupancyMaskMeshTriangles triangles in all (each distinct mesh
  /// once).
  kMeshTooLarge,
  /// A non-finite or non-positive dimension, an empty id or frame, an
  /// empty mesh or an out-of-range triangle index.
  kInvalidGeometry,
};

/// The bounds of one mask (each body is prepared per image; each frame is
/// looked up per image). Provisional: to be confirmed against the largest
/// supported cell's collision projection.
inline constexpr std::size_t kMaxOccupancyMaskBodies = 512;
inline constexpr std::size_t kMaxOccupancyMaskFrames = 128;
inline constexpr std::size_t kMaxOccupancyMaskMeshVertices = 200'000;
inline constexpr std::size_t kMaxOccupancyMaskMeshTriangles = 400'000;

/// A mask with the result of its check (CheckMask): SetMask takes this, so
/// the very object that was checked is set and never scanned again.
struct CheckedOccupancyMask final {
  std::shared_ptr<const OccupancyMask> mask;
  OccupancyMaskRefusal refusal{OccupancyMaskRefusal::kInvalidGeometry};
};

/// One read of the map: the pinned snapshot and the incarnation (Load
/// count) it belongs to, taken together (never an old snapshot with a new
/// incarnation). Move-only: the pin holds the revision until dropped
/// (occupancy_map::Pinned; Share() for a second holder). Its `tree` and
/// `collision` pointers are non-owning: valid while the pin is held, never
/// kept past it.
struct OccupancyMapView final {
  std::uint64_t incarnation{};
  occupancy_map::SnapshotPin snapshot;
};

/// The map component as the host sees it (ComponentAdapters::occupancy_map).
/// The map lives as long as the component's adapter (Prepare and Recover
/// keep it; Clear, every committed Load and the Recover of a failed owner
/// empty it, the last in the same incarnation). Every call returns at once
/// and never waits for the map's owner thread.
///
/// Load order (the host's Load owner, OD-649 (3)): while a candidate is
/// built and validated, nothing of the live map changes; candidate-side
/// consumers that need a map before the Load commits use Empty(). The
/// reset point is the candidate's installation (the commit's swap of the
/// active composition, before the candidate is exposed; later steps of
/// the Load may still report problems): there the host retires the
/// predecessor's map if it is another one and installs the candidate's
/// (Install); then the collision world's owner sets the committed world's
/// mask with the new incarnation. A refused Apply leaves the map, its mask
/// and its consumers as they were; a Program- or Scene-only Apply keeps
/// the map.
class IOccupancyMapControl {
 public:
  virtual ~IOccupancyMapControl() = default;
  /// The newest published map with its incarnation: the collision engine
  /// reads it per query; validation, lookahead and planning pin one per
  /// job; a consumer that keeps something derived from it (the planner's
  /// prepared offer) drops that when the incarnation changes. The snapshot
  /// is immutable, with its prebuilt collision geometry
  /// (`Snapshot::collision`, null while no voxel is occupied), never null.
  /// After Install it is Empty() at once until the owner's empty revision
  /// replaces it. No lock, no allocation: two loads of the state word and
  /// one core Read, which is lock-free, not wait-free (it reads again only
  /// if the owner reused the sampled slot for a whole newer publication
  /// meanwhile). Dropping the pin never frees on the caller's thread while
  /// the map lives; the last pin of a revision may wake the map's owner
  /// (one futex wake, only while the owner waits for a slot).
  [[nodiscard]] virtual OccupancyMapView Read() const noexcept = 0;
  /// The incarnation Read() answers with now: one atomic load, no pin, no
  /// retry, no syscall (the collision world's owner samples it under its
  /// locks when it commits a world, for that world's SetMask).
  [[nodiscard]] virtual std::uint64_t Incarnation() const noexcept = 0;
  /// The most bytes a revision of this map serializes to
  /// (occupancy_map::Capacity::serialized_bytes of its settings): the
  /// planner's bound for its offers. Fixed for the map's lifetime.
  [[nodiscard]] virtual std::size_t MaxSerializedBytes() const noexcept = 0;
  /// The empty map of this component (revision 0, its frame, a permanent
  /// pin outside the slot budget): what a candidate stages against before
  /// its Load commits.
  [[nodiscard]] virtual occupancy_map::SnapshotPin Empty() const noexcept = 0;
  /// The map's frame (the compiled cell frame it was made for).
  [[nodiscard]] virtual const std::string &Frame() const noexcept = 0;
  /// Checks a mask without setting it (the full scan): the collision
  /// world's owner checks its next world's mask before it commits that
  /// world, outside its locks, and keeps the result for SetMask.
  [[nodiscard]] virtual CheckedOccupancyMask CheckMask(
      std::shared_ptr<const OccupancyMask> mask) const = 0;
  /// The checked mask of a collision-world revision for `incarnation`: the
  /// incarnation of Read() sampled when that world was committed (never
  /// when delayed work later completes). Cheap (no scan, no logging, no
  /// final release on the calling thread): callable under the caller's
  /// locks: no syscall, and every mask it displaces or refuses (a stale one
  /// included) is released by the owner, never here; the caller calls
  /// AfterCommit once its locks are released. Ordering first, whatever the
  /// check said: another incarnation,
  /// or a world revision below the highest one set or refused in this
  /// incarnation, is stale and changes nothing. Otherwise a valid mask is
  /// set and any refusal removes the mask in force (fail closed: nothing is
  /// integrated until a valid mask is set); the refusal is logged once, by
  /// the map's owner thread. Until a mask is in force the map integrates
  /// nothing: it never inserts the robot as an obstacle. A null mask has no
  /// world revision: it is refused as `invalid_geometry` and changes
  /// nothing (it is no world update).
  [[nodiscard]] virtual OccupancyMaskRefusal SetMask(std::uint64_t incarnation,
                                                     CheckedOccupancyMask mask) = 0;
  /// Where the map asks for its committed world's mask again: called on the
  /// map's owner thread, outside every lock, when a Clear dropped the mask
  /// in force because it is valid only from a time the rewound stamp clock
  /// (a restarted simulation) has not reached (`stale`, never re-dated), and
  /// when the Recover of a failed owner restarted the map empty (masks were
  /// not sent while it was failed).
  /// The collision world's owner then sets its committed world's mask again
  /// with a `valid_from_ns` of the new clock. Not called for a Load (whose
  /// mask is set anyway) or a content refusal (the same world would be
  /// refused again). The request must only wake its owner (no wait, no
  /// lock of the map's). Set once, before Install; may be empty.
  virtual void SetMaskRequest(std::function<void()> request) = 0;
  /// Whether the host includes the known scene objects in the mask
  /// (Deployment setting `mask_scene_objects`).
  [[nodiscard]] virtual bool MasksSceneObjects() const = 0;
  /// "Clear map": accepted at once; returns the command's sequence. The map
  /// applies it on its owner thread; AppliedClear (and the component's
  /// `clear_applied` detail) reaches the sequence when the empty revision
  /// is published.
  virtual std::uint64_t Clear() = 0;
  [[nodiscard]] virtual std::uint64_t AppliedClear() const = 0;
  /// A committed Load installed this map: Read is Empty() from now on with
  /// the next incarnation, the mask and its revision floor are dropped (the
  /// new world's mask must be set), pending images are dropped; the owner
  /// empties the map and publishes the empty revision. The viewer publishes
  /// only from here. In memory only, under the host's publication locks:
  /// no I/O, no syscall, no join, no final release on the calling thread
  /// (the dropped mask and images are released by the map's owner thread).
  virtual void Install() = 0;
  /// After Install and after every SetMask (refused ones included), once
  /// the caller released its locks: wakes the map's owner, which applies
  /// the Load, releases displaced and refused masks and reports refusals
  /// (one futex wake while it sleeps; no lock). Install and SetMask make no
  /// syscall and release nothing on their caller's thread.
  virtual void AfterCommit() noexcept = 0;
  /// A committed Load installed another map (called before that one's
  /// Install): this one's viewer publishes no more. One atomic store; the
  /// viewer thread ends when the adapter is released.
  virtual void Retire() = 0;
};

}  // namespace manyforge::roboplan_backend
