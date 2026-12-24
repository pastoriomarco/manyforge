#pragma once

#include <manyforge_roboplan/occupancy_map_control.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

namespace manyforge::occupancy_map {
struct Snapshot;
}

namespace manyforge::occupancy_monitor {

/// The viewer's message: one record per occupied leaf of the published
/// tree, four float32 each (x, y, z of the leaf's centre in the cell frame,
/// then its edge length), native byte order; a pruned leaf is one record
/// (the bridge expands it to resolution-sized voxels).
inline constexpr std::size_t kViewerLeafBytes = 16;
/// The occupied leaves of `snapshot` into `out` (cleared first, keeps its
/// capacity). `voxels` receives the count of resolution-sized voxels they
/// cover; false (nothing encoded) when that exceeds `max_voxels`. Returns
/// the leaf count through `leaves`.
[[nodiscard]] bool EncodeOccupiedLeaves(const occupancy_map::Snapshot &snapshot,
                                        std::vector<std::uint8_t> &out, std::size_t &leaves,
                                        std::size_t &voxels, std::size_t max_voxels);

/// The viewer's ROS topic as the viewer uses it (the family's PointCloud2
/// publisher). Both calls return at once (no wait on a peer).
class IViewerTopic {
 public:
  virtual ~IViewerTopic() = default;
  /// Whether anything subscribes now: the bridge subscribes only while a
  /// Composer viewer wants the cloud layers (the demand).
  [[nodiscard]] virtual bool Subscribed() const = 0;
  /// One message: `leaves` records of kViewerLeafBytes, stamped `stamp_ns`.
  virtual void Publish(std::span<const std::uint8_t> records, std::size_t leaves,
                       std::int64_t stamp_ns) = 0;
};

struct ViewerStatus final {
  bool subscribed{};
  std::uint64_t publications{};
  /// Maps not shown for more voxels than a message holds, and the last
  /// such count.
  std::uint64_t oversize{};
  std::size_t oversize_voxels{};
  std::size_t last_leaves{};
};

/// Shows the map in the viewer (OD-649 (b)): on its own non-RT thread,
/// outside the map's owner, once per second while the topic has a
/// subscriber it reads the newest published snapshot (one pin, released
/// after encoding), encodes it when its incarnation or revision changed and
/// publishes; the cached message is republished each second while
/// subscribed. The cache is dropped on a Clear or Load (the map's epoch),
/// an oversize map, a lost subscriber and retirement, so a subscriber never
/// gets a map from before a Clear or Load. Gated on the map's committed ownership: a viewer made for a
/// candidate publishes nothing until Install, and nothing after Retire.
/// Install and Retire are one atomic store each (no lock, no wake-up, no
/// I/O: the host calls them under its publication locks); the thread sees
/// them on its next pass. A message sampled before a Load is not published
/// after it: the incarnation is checked again just before the publish; a
/// message already published cannot be recalled, and one encoded by a map
/// retired in the instant before its publish may still go out once (the
/// successor's next message, at most a second later, replaces it: display
/// only).
class OccupancyViewer final {
 public:
  using Reader = std::function<roboplan_backend::OccupancyMapView()>;
  /// The map's Load count and applied Clear count, now.
  struct Epoch final {
    std::uint64_t incarnation{};
    std::uint64_t clear{};
  };
  using EpochReader = std::function<Epoch()>;
  /// `max_voxels`: the most resolution-sized voxels a message carries
  /// (ViewerMaxVoxels of the map's settings, also the bridge's max_points);
  /// a map with more is not shown (counted, never truncated).
  OccupancyViewer(Reader read, EpochReader epoch, std::shared_ptr<IViewerTopic> topic,
                  std::size_t max_voxels);
  ~OccupancyViewer();
  OccupancyViewer(const OccupancyViewer &) = delete;
  OccupancyViewer &operator=(const OccupancyViewer &) = delete;

  void Start();
  /// The map was installed by a committed Load (once; nothing after Retire).
  void Install() noexcept;
  /// Another map was installed.
  void Retire() noexcept;
  /// Ends and joins the thread (the teardown owner, outside every lock).
  void Stop();
  [[nodiscard]] ViewerStatus Status() const;

  /// One pass (the thread's body, also for tests).
  void Step();

  static constexpr std::int64_t kPeriodNs = 1'000'000'000;

 private:
  enum Phase : std::uint8_t { kCandidate, kInstalled, kRetired };
  const Reader read_;
  const EpochReader epoch_;
  const std::shared_ptr<IViewerTopic> topic_;
  const std::size_t max_voxels_;
  std::atomic<std::uint8_t> phase_{kCandidate};
  mutable std::mutex mutex_;
  std::condition_variable_any sleep_;
  ViewerStatus status_;
  // Viewer thread only.
  bool encoded_{};
  std::uint64_t encoded_incarnation_{};
  std::uint64_t encoded_clear_{};
  std::uint64_t encoded_revision_{};
  std::int64_t encoded_stamp_{};
  std::size_t encoded_leaves_{};
  std::vector<std::uint8_t> records_;
  std::jthread thread_;
  void Invalidate() noexcept;
};

}  // namespace manyforge::occupancy_monitor
