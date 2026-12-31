#pragma once

// P2's engine side (OD-467 (g), OD-470 (f), (w), (bb); design
// worktrees/N-INDEPENDENT-REACTION-042.md rev. 2 §3; C7, C8, M10): the
// Program cycle status encoded with the generated P2 encoders
// (manyforge_link_schema/schema/p2.fbs) straight from the cycle owner's and
// the run owner's own state:
// - Snapshot: on connect, the whole `program_cycle` (P2ProgramCycle) and the
//   run's node ids; sequence 1.
// - Prepare + Encode: at each publication point (at idle, and before a reply
//   that needs its row), one delta with only the sections that differ from
//   the previous publication point; the sequence goes up by one per message.
//   Prepare says whether anything differs and when it is sent
//   (StatusChange); Encode writes it with its `event_class` (0.4.2's
//   presentation class: `critical` for a lifecycle change, `node_progress`
//   for routine node progress). A Prepare that is not encoded (progress
//   held back by the rate window) changes nothing: the next Prepare finds
//   the same differences and more.
//
// One per P2 connection, on the loop. OD-470 (bn) 140: its buffers (one
// encoder, every compared section's previous and next bytes in one store,
// the input views' arena) are reserved when a run is first shown (its
// opening), sized from that run's image (StatusStreamReserve); with no run
// yet, for the cycle alone. A run's close keeps its reservation; the next
// opening replaces it. Nothing is allocated between openings. The bytes
// returned stay valid until the next call. A status the schema or the
// reservation cannot carry is an engine defect: Snapshot, Prepare and Encode
// throw std::logic_error, which out of the loop's turn is the engine's
// internal error (OD-411 R19).

#include "manyforge_link_schema/encoder.hpp"
#include "manyforge_link_schema/p2_generated.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace manyforge::program_engine {

class CycleOwner;

/// What a run's reservation is sized from, read from its image at its
/// opening: counts, and the wire bytes of the members fixed for the run
/// beyond their tables' minimum (texts, their vector elements).
struct StatusStreamCounts {
  /// The run status's node ids (leaves and composites), the leaves.
  std::size_t nodes{0U};
  std::size_t leaves{0U};
  /// Every node id's bytes, the longest one's.
  std::size_t node_id_bytes{0U};
  std::size_t longest_node_id{0U};
  /// The run's distinct effectful targets (an offer's participants).
  std::size_t robots{0U};
  /// The selections (the named groups and `all`).
  std::size_t groups{0U};
  /// Every leaf's look-ahead entries.
  std::size_t look_ahead_entries{0U};
  std::size_t capture_bytes{0U};
  std::size_t selection_bytes{0U};
  std::size_t hold_group_bytes{0U};
  std::size_t look_ahead_bytes{0U};
  /// One typed error copied whole (catalog::kLinkErrorMaxWireBytes, a
  /// constant, OD-547).
  std::size_t error_bytes{0U};
  std::size_t target_joints{0U};
};

/// The stream's reservation (bytes): the encoder's buffer (one message;
/// every section encoded alone fits too) and offset stack, the sections'
/// store, the input views' arena, the outcome keys' texts.
struct StatusStreamReservation {
  std::size_t frame{0U};
  std::size_t offsets{0U};
  std::size_t sections{0U};
  std::size_t views{0U};
  std::size_t outcome_keys{0U};
  [[nodiscard]] std::size_t total() const noexcept {
    return frame + offsets * (sizeof(flatbuffers::Offset<void>) + 1U) + sections + views + outcome_keys;
  }
};

/// The reservation for a run with `run`'s counts; nullopt: no run (the
/// cycle alone).
[[nodiscard]] StatusStreamReservation StatusStreamReserve(const std::optional<StatusStreamCounts> &run) noexcept;

/// P2's publication points (OD-467 (f), OD-470 (w)): the cycle owner's
/// hand-off to the P2 port (engine_surface.hpp StatusPort), on the loop. At
/// each point (at idle, and before a reply that needs its row) the owner
/// asks what differs; a transition is published at once, progress alone
/// within its rate window (StatusRate). A Prepare not published changes
/// nothing: the next one finds the same differences and more.
/// When a publication point's change is sent (OD-467 (f), I-088; 0.4.2's
/// cycle_owner.hpp StatusChange): a transition at once; progress (only wait
/// values, the run's values revision or audit appends moved) within NM-7's
/// rate window.
enum class StatusChange : std::uint8_t { kTransition, kProgress };

class StatusPublisher {
 public:
  virtual ~StatusPublisher() = default;
  /// What differs from the last message sent, and when it is sent; nullopt
  /// when nothing does (or no Manager is subscribed).
  [[nodiscard]] virtual std::optional<StatusChange> Prepare() = 0;
  /// Sends the delta the last Prepare found (the owners unchanged since).
  virtual void Publish() = 0;
};

class StatusStream {
 public:
  StatusStream();
  ~StatusStream();
  StatusStream(const StatusStream &) = delete;
  StatusStream &operator=(const StatusStream &) = delete;

  /// The snapshot on connect (sequence 1); every later delta is against it.
  [[nodiscard]] std::span<const std::uint8_t> Snapshot(const CycleOwner &cycle);
  /// What differs from the previous message: nullopt when nothing does.
  [[nodiscard]] std::optional<StatusChange> Prepare(const CycleOwner &cycle);
  /// The delta Prepare found (the owners unchanged since): the next
  /// sequence.
  [[nodiscard]] std::span<const std::uint8_t> Encode();
  /// The last message's sequence (0 before the snapshot).
  [[nodiscard]] std::uint64_t sequence() const noexcept;
  /// What the stream holds reserved now.
  [[nodiscard]] const StatusStreamReservation &reserved() const noexcept;

  struct State;

 private:
  std::unique_ptr<State> state_;
};

}  // namespace manyforge::program_engine
