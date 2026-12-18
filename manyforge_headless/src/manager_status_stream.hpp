#pragma once

// The Manager's status stream (OD-216): its state reaches the Headless API
// from memory over a kept local connection, never through files.
//
// One private SEQPACKET socket of its own (`manager-status.sock` in the
// Manager run root), accepted by its own thread, one writer thread per
// subscriber (at most 4). The main loop never sees a subscriber: producers
// (main loop, Apply lane) only swap the newest value of a section into the
// board, and the loop advances the board's tick every 500 ms. A slow or dead
// reader only holds its own writer.
//
// Manager -> client, one packet per frame, RFC 8785 canonical JSON, each
//   {"api_version": "manyforge.manager_status_stream.v5",
//    "application_start_id": <A>, "tick": <u64>, "type": ...}:
//   snapshot  {generations: {history, logical_scene, manager, scene_runtime,
//             viewer_pose_sessions}, scene_change_head}  first frame; then
//             one `section` frame per section with generation >= 1, each at
//             or above the listed generation, then the `scene_change` frames
//             the Manager still holds (at most kSceneChangeRingCapacity,
//             oldest first, up to at least `scene_change_head`).
//   section   {name, section: {generation, observed_at_ns, oversized,
//             payload}}  a section's whole newest value, sent when its
//             generation differs from the last one sent (newest wins; values
//             in between are skipped). `oversized` true (payload null): the
//             value exceeds this connection's frame bound.
//   scene_change {observed_at_ns, oversized, record, sequence}  one scene
//             commit outcome (OD-400 amendment: events, snapshot then
//             deltas), sent once per subscription, after the sections sent
//             in the same round (a reader has the scene a record names).
//             `oversized` true (record null): the frame exceeds this
//             connection's frame bound.
//   keepalive {}  the tick advanced and nothing else was sent this round.
//   error     {error}  the subscription ends (`manager_status_subscribers_full`).
// `tick` counts the main loop's status ticks of this start (from 1 at its
// first loop pass); a frame carrying a higher tick than the last one proves
// the loop ran since. Sections: `manager` (`manyforge.manager_source.v3`),
// `logical_scene` (`manyforge.logical_scene_source.v1`), `scene_runtime`
// (`manyforge.scene_runtime_source.v1`), `viewer_pose_sessions`
// (`{runtime_identity, sessions}`), and `history`
// (`{application_start_id, last_sequence}`, the latest committed cursor). A
// `scene_change` record (fixed by this stream's version, OD-400) is a scene
// commit outcome the command lane decided outside a Program node attempt:
// `{client_address, duration_ms, error, operation_kind, outcome, principal_id, request_id,
// scene_resource_id, scene_revision_id, sequence, source_label, transport}`,
// `sequence` rising by 1 from 1 in this start (the frame's `sequence`); its
// texts and its error are bounded so one record always fits a frame
// (SceneChangeFrameMaximumBytes). A subscriber that falls more than
// kSceneChangeRingCapacity records behind skips the oldest: the reader sees
// the gap in `sequence`. A section's
// generation starts at 1 in this start and rises only when its payload bytes
// change; `observed_at_ns` is the producer's time of that value.
// `logical_scene` and `scene_runtime` have concurrent producers: each value
// carries the number of the read it was built from, and the board keeps the
// value of the highest number (OD-302), so a section never goes back.

#include "manyforge_headless/source_contract.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>
#include <manyforge_scene/logical_scene_owner.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless {

inline constexpr std::string_view kManagerStatusSocketFileName =
    "manager-status.sock";
/// The stream's one refusal: the Manager serves its bounded number of status
/// subscriptions (OD-216), reported to the subscriber and to its reader.
inline constexpr std::string_view kStatusSubscribersFullCode =
    "manager_status_subscribers_full";
/// The producer of the stream's own refusal (the Manager daemon).
inline constexpr std::string_view kStatusStreamProducer = "component_manager";

enum class ManagerStatusSection : std::size_t {
  kManager = 0U,
  kLogicalScene = 1U,
  kSceneRuntime = 2U,
  kViewerPoseSessions = 3U,
  kHistory = 4U,
};
inline constexpr std::size_t kManagerStatusSectionCount = 5U;
/// Section names in the fixed order the writer sends them.
inline constexpr std::array<std::string_view, kManagerStatusSectionCount>
    kManagerStatusSectionNames{"manager", "logical_scene", "scene_runtime",
                               "viewer_pose_sessions", "history"};

/// The most bytes of one `scene_change` frame: its envelope (the stream's
/// version, an application start id of `start_id_bytes` hex characters,
/// three numbers of at most 24 bytes each and the member names) around one
/// record of at most `record_bytes` (C16: derived from the record's JSON
/// bound). The Manager checks it against the frame bound at compile time.
[[nodiscard]] constexpr std::size_t
SceneChangeFrameMaximumBytes(const std::size_t record_bytes,
                             const std::size_t start_id_bytes) noexcept {
  return std::string_view(R"({"api_version":)").size() +
         kManagerStatusStreamApiVersion.size() + 2U +
         std::string_view(R"(,"application_start_id":)").size() + start_id_bytes + 2U +
         std::string_view(R"(,"observed_at_ns":)").size() + 24U +
         std::string_view(R"(,"oversized":false,"record":)").size() + record_bytes +
         std::string_view(R"(,"sequence":)").size() + 24U +
         std::string_view(R"(,"tick":)").size() + 24U +
         std::string_view(R"(,"type":"scene_change"})").size();
}

/// The newest value of every section, the last kSceneChangeRingCapacity
/// scene change records and the main loop's tick. Producers publish from any
/// thread, also under their own lock: `Publish` is memory work on one atomic
/// view, with no lock. The writers are woken by
/// `NotifyIfChanged`, which uses the lock-free generation wake and is
/// called with no other lock held.
class ManagerStatusBoard final {
public:
  struct Section final {
    std::uint64_t generation{};
    std::int64_t observed_at_ns{};
    /// Canonical JSON of the payload; null while generation is 0.
    std::shared_ptr<const std::string> payload;
    /// The order key of the held value (PublishOrdered); 0 for a section
    /// published without one.
    std::uint64_t order{};
  };
  /// One scene change record as its frame's own members, canonical JSON
  /// in member order, encoded once when the record is added (the writers
  /// send these bytes as they are, never re-encoded or copied):
  /// `"observed_at_ns":N,"oversized":false,"record":{...},"sequence":N`.
  struct SceneChangeEntry final {
    std::uint64_t sequence{};
    std::shared_ptr<const std::string> members;
    /// `members` up to here ends with `"oversized":`; from `sequence_at` on
    /// it is `,"sequence":N` (the oversized form's parts).
    std::size_t oversized_at{};
    std::size_t sequence_at{};
  };
  struct View final {
    std::uint64_t tick{};
    std::array<Section, kManagerStatusSectionCount> sections{};
    /// Record `sequence` at `(sequence - 1) % kSceneChangeRingCapacity`.
    std::array<SceneChangeEntry, kSceneChangeRingCapacity> scene_changes{};
    /// The highest sequence added (0: none yet).
    std::uint64_t scene_change_head{};
  };

  explicit ManagerStatusBoard(core::ExecutionEventChangeSignal &signal)
      : signal_(signal), view_(std::make_shared<const View>()) {}

  ManagerStatusBoard(const ManagerStatusBoard &) = delete;
  ManagerStatusBoard &operator=(const ManagerStatusBoard &) = delete;

  /// Stores `payload` as the section's newest value and returns its
  /// generation, which rises only when the encoded bytes differ (an
  /// unchanged value keeps its generation and its `observed_at_ns`).
  /// For a section whose producers are serialized (`manager`,
  /// `viewer_pose_sessions`).
  std::uint64_t Publish(const ManagerStatusSection section,
                        const std::int64_t observed_at_ns,
                        const content_identity::CanonicalValue &payload) {
    return Store(section, std::nullopt, observed_at_ns, Encoded(payload));
  }

  /// Adds scene change `record` (canonical JSON) with `sequence`, one above
  /// the last added: it takes the place of the oldest held record. One
  /// producer at a time (the Manager serializes them: its record sequence);
  /// memory only, the frame members encoded here once.
  void PublishSceneChange(const std::int64_t observed_at_ns,
                          const std::uint64_t sequence,
                          const std::string_view record) {
    std::string members = "\"observed_at_ns\":";
    members += content_identity::canonical_json(
        content_identity::nonnegative_int64_value(observed_at_ns));
    members += ",\"oversized\":";
    const auto oversized_at = members.size();
    members += "false,\"record\":";
    members += record;
    const auto sequence_at = members.size();
    members += ",\"sequence\":";
    members += content_identity::canonical_json(
        content_identity::CanonicalValue(static_cast<double>(sequence)));
    const SceneChangeEntry entry{
        sequence, std::make_shared<const std::string>(std::move(members)),
        oversized_at, sequence_at};
    auto current = view_.load();
    for (;;) {
      auto next = std::make_shared<View>(*current);
      next->scene_changes[(sequence - 1U) % kSceneChangeRingCapacity] = entry;
      next->scene_change_head = sequence;
      if (view_.compare_exchange_weak(current,
                                      std::shared_ptr<const View>(std::move(next)))) {
        changed_.store(true, std::memory_order_release);
        return;
      }
    }
  }

  /// For a section with concurrent producers (`logical_scene`,
  /// `scene_runtime`, OD-302): `order` is the key of the read the payload
  /// was built from, rising with the state read. Stores like Publish only
  /// when `order` is above the held value's key, decided in the same swap;
  /// an older or equal key changes nothing and returns the held value's
  /// generation, whose value is at least as new. A newer key with unchanged
  /// bytes keeps the generation and time and takes the newer key.
  std::uint64_t PublishOrdered(const ManagerStatusSection section,
                               const std::uint64_t order,
                               const std::int64_t observed_at_ns,
                               const content_identity::CanonicalValue &payload) {
    return Store(section, order, observed_at_ns, Encoded(payload));
  }

  /// A commit callback may arrive after a later commit. Never lower the
  /// cursor or read the database. A zero mark has no committed row.
  void PublishHistory(const std::string &start, const std::uint64_t last_sequence,
                      const std::int64_t observed_at_ns) {
    using Value = content_identity::CanonicalValue;
    static_cast<void>(PublishOrdered(ManagerStatusSection::kHistory, last_sequence, observed_at_ns,
        Value(Value::Object{{"application_start_id", Value(start)},
                            {"last_sequence", Value(static_cast<double>(last_sequence))}})));
  }

  /// One status tick of the main loop (only the loop calls it).
  void AdvanceTick() {
    auto current = view_.load();
    for (;;) {
      auto next = std::make_shared<View>(*current);
      ++next->tick;
      if (view_.compare_exchange_weak(current,
                                      std::shared_ptr<const View>(std::move(next)))) {
        changed_.store(true, std::memory_order_release);
        return;
      }
    }
  }

  /// Wakes the writers once after one or more changes. Called with no lock
  /// held.
  void NotifyIfChanged() noexcept {
    if (changed_.exchange(false, std::memory_order_acq_rel))
      signal_.Notify();
  }

  [[nodiscard]] std::shared_ptr<const View> Load() const noexcept {
    return view_.load();
  }

  [[nodiscard]] core::ExecutionEventChangeSignal &signal() const noexcept {
    return signal_;
  }

private:
  [[nodiscard]] static std::shared_ptr<const std::string>
  Encoded(const content_identity::CanonicalValue &payload) {
    return std::make_shared<const std::string>(
        content_identity::canonical_json(payload));
  }

  std::uint64_t Store(const ManagerStatusSection section,
                      const std::optional<std::uint64_t> order,
                      const std::int64_t observed_at_ns,
                      std::shared_ptr<const std::string> bytes) {
    const auto index = static_cast<std::size_t>(section);
    auto current = view_.load();
    for (;;) {
      const auto &old = current->sections[index];
      if (order.has_value() && *order <= old.order)
        return old.generation;
      const bool unchanged = old.payload != nullptr && *old.payload == *bytes;
      if (unchanged && !order.has_value())
        return old.generation;
      auto next = std::make_shared<View>(*current);
      auto &slot = next->sections[index];
      if (unchanged)
        slot.order = *order;
      else
        slot = Section{old.generation + 1U, observed_at_ns, bytes,
                       order.value_or(0U)};
      const auto generation = slot.generation;
      if (view_.compare_exchange_weak(current,
                                      std::shared_ptr<const View>(std::move(next)))) {
        if (!unchanged)
          changed_.store(true, std::memory_order_release);
        return generation;
      }
    }
  }

  core::ExecutionEventChangeSignal &signal_;
  std::atomic<std::shared_ptr<const View>> view_;
  std::atomic<bool> changed_{false};
};

/// The acceptor and writers of the status stream.
class ManagerStatusStream final {
public:
  static constexpr std::size_t kMaximumSubscribers = 4U;
  /// The largest frame: the largest scene the owner commits plus 16 KiB for
  /// the section's access part, the frame envelope and the few bytes per
  /// object the section's encoding can exceed the owner's (at most about
  /// 2 KiB in all), so a committed scene always fits one `logical_scene`
  /// section frame. A connection whose send
  /// buffer cannot hold it uses its own smaller capacity.
  static constexpr std::size_t kMaximumFrameBytes =
      manyforge::scene::kMaximumLogicalSceneSnapshotBytes + 16U * 1024U;
  /// A reader that accepts no frame for this long is dropped; by then it has
  /// already declared the Manager not answering (its 2 s rule).
  static constexpr std::chrono::milliseconds kSendDeadline{2000};

  ManagerStatusStream(const ManagerStatusBoard &board,
                      std::string application_start_id)
      : board_(board), application_start_id_(std::move(application_start_id)),
        scene_change_prefix_("{\"api_version\":" + Text(kManagerStatusStreamApiVersion) +
                             ",\"application_start_id\":" + Text(application_start_id_) +
                             ",") {}

  ManagerStatusStream(const ManagerStatusStream &) = delete;
  ManagerStatusStream &operator=(const ManagerStatusStream &) = delete;

  /// Accepts subscribers on the listening `socket` until `stop` (its own
  /// thread), then ends every subscription and returns once all are closed.
  void Run(const int socket, const std::stop_token stop) const noexcept {
    private_stream::AcceptSubscribers(
        socket,
        private_stream::SubscriberPoolOptions{kMaximumSubscribers, FullFrame(),
                                              kMaximumFrameBytes, kSendDeadline},
        [this](const int subscriber, const std::stop_token writer_stop) {
          Serve(subscriber, writer_stop);
        },
        stop);
  }

  /// Serves one subscriber until it fails, disconnects, is too slow, or
  /// `stop`. Reads only the board; never holds a lock while it sends.
  void Serve(const int client, const std::stop_token stop) const noexcept {
    try {
      const auto capacity =
          private_stream::AtomicResponseCapacity(client, kMaximumFrameBytes);
      if (capacity == 0U)
        return;
      auto &signal = board_.signal();
      auto generation = signal.Generation();
      auto view = board_.Load();
      if (!Send(client, Snapshot(*view), capacity, stop))
        return;
      std::array<std::uint64_t, kManagerStatusSectionCount> sent{};
      // The highest scene change sequence sent: 0 at a new subscription, so
      // it is sent every record the Manager still holds.
      std::uint64_t sent_scene_change = 0U;
      std::uint64_t sent_tick = view->tick;
      for (;;) {
        bool sent_any = false;
        for (std::size_t index = 0U; index < kManagerStatusSectionCount; ++index) {
          const auto &section = view->sections[index];
          if (section.generation == sent[index])
            continue;
          if (!Send(client, SectionFrame(*view, index, capacity), capacity, stop))
            return;
          sent[index] = section.generation;
          sent_any = true;
        }
        // After the sections: one frame per record not yet sent, oldest
        // first; records that already left the ring are skipped (the reader
        // sees the gap in `sequence`).
        const auto head = view->scene_change_head;
        const auto oldest =
            head > kSceneChangeRingCapacity ? head - kSceneChangeRingCapacity + 1U : 1U;
        for (auto sequence = std::max(sent_scene_change + 1U, oldest); sequence <= head;
             ++sequence) {
          if (!SendSceneChange(
                  client, view->tick,
                  view->scene_changes[(sequence - 1U) % kSceneChangeRingCapacity],
                  capacity, stop))
            return;
          sent_scene_change = sequence;
          sent_any = true;
        }
        if (!sent_any && view->tick > sent_tick &&
            !Send(client, Envelope(view->tick, "keepalive", ""), capacity, stop))
          return;
        sent_tick = view->tick;
        // The loop notifies at every status tick, so this wait has no
        // deadline of its own; the hour only bounds one wait call.
        signal.WaitAfter(generation,
                         std::chrono::steady_clock::now() + std::chrono::hours(1),
                         stop);
        if (stop.stop_requested())
          return;
        generation = signal.Generation();
        view = board_.Load();
      }
    } catch (...) {
      // Encoding a frame can only fail on memory; the subscription ends and
      // the reader reconnects.
    }
  }

private:
  /// The stream's "full" error frame, encoded once at configuration: one
  /// typed error (its producer named) the reader reads as a whole LinkError
  /// (`runtime_snapshot.cpp`'s error-frame read).
  [[nodiscard]] static std::string FullFrame() {
    using Value = content_identity::CanonicalValue;
    auto full = core::MakeError(kStatusSubscribersFullCode);
    full.producer = std::string(kStatusStreamProducer);
    return content_identity::canonical_json(Value(Value::Object{
        {"api_version", Value(std::string(kManagerStatusStreamApiVersion))},
        {"error", core::ErrorCanonicalValue(full)},
        {"type", Value("error")}}));
  }

  [[nodiscard]] static std::string Text(const std::string_view value) {
    return content_identity::canonical_json(
        content_identity::CanonicalValue(std::string(value)));
  }

  [[nodiscard]] static std::string Number(const std::uint64_t value) {
    return content_identity::canonical_json(
        content_identity::CanonicalValue(static_cast<double>(value)));
  }

  /// `{"api_version", "application_start_id", <members>, "tick", "type"}`
  /// in canonical member order: every frame's own members sort between
  /// `application_start_id` and `tick`.
  [[nodiscard]] std::string Envelope(const std::uint64_t tick,
                                     const std::string_view type,
                                     const std::string_view members) const {
    std::string frame = "{\"api_version\":";
    frame += Text(kManagerStatusStreamApiVersion);
    frame += ",\"application_start_id\":";
    frame += Text(application_start_id_);
    if (!members.empty()) {
      frame += ',';
      frame += members;
    }
    frame += ",\"tick\":";
    frame += Number(tick);
    frame += ",\"type\":";
    frame += Text(type);
    frame += '}';
    return frame;
  }

  [[nodiscard]] std::string Snapshot(const ManagerStatusBoard::View &view) const {
    // Canonical order of the five names, then the scene change head.
    std::string generations = "\"generations\":{";
    generations += "\"history\":" + Number(view.sections[4].generation);
    generations += ",\"logical_scene\":" + Number(view.sections[1].generation);
    generations += ",\"manager\":" + Number(view.sections[0].generation);
    generations += ",\"scene_runtime\":" + Number(view.sections[2].generation);
    generations +=
        ",\"viewer_pose_sessions\":" + Number(view.sections[3].generation);
    generations += "},\"scene_change_head\":" + Number(view.scene_change_head);
    return Envelope(view.tick, "snapshot", generations);
  }

  [[nodiscard]] std::string SectionFrame(const ManagerStatusBoard::View &view,
                                         const std::size_t index,
                                         const std::size_t capacity) const {
    const auto &section = view.sections[index];
    const auto value = [&](const bool oversized) {
      std::string text = "\"name\":";
      text += Text(kManagerStatusSectionNames[index]);
      text += ",\"section\":{\"generation\":";
      text += Number(section.generation);
      text += ",\"observed_at_ns\":";
      text += content_identity::canonical_json(
          content_identity::nonnegative_int64_value(section.observed_at_ns));
      text += oversized ? ",\"oversized\":true,\"payload\":null}"
                        : ",\"oversized\":false,\"payload\":";
      if (!oversized) {
        text += *section.payload;
        text += '}';
      }
      return Envelope(view.tick, "section", text);
    };
    auto frame = value(false);
    // Over this connection's bound: the reader learns that the section
    // changed and is unavailable, never silently stale.
    return frame.size() <= capacity ? frame : value(true);
  }

  /// One `scene_change` frame with the view's `tick` at send time, from the
  /// parts the stream and the entry already hold and the tick written on the
  /// stack: no allocation per send (one ::sendmsg). Over this connection's
  /// bound: the oversized form (record null), so the reader learns that a
  /// record was not delivered.
  [[nodiscard]] bool SendSceneChange(const int client, const std::uint64_t tick,
                                     const ManagerStatusBoard::SceneChangeEntry &entry,
                                     const std::size_t capacity,
                                     const std::stop_token stop) const noexcept {
    static constexpr std::string_view kTick = R"(,"tick":)";
    static constexpr std::string_view kType = R"(,"type":"scene_change"})";
    std::array<char, kTick.size() + 20U + kType.size()> tail{};
    auto *end = std::copy(kTick.begin(), kTick.end(), tail.data());
    end = std::to_chars(end, tail.data() + tail.size(), tick).ptr;
    end = std::copy(kType.begin(), kType.end(), end);
    const std::string_view closing(tail.data(), static_cast<std::size_t>(end - tail.data()));
    const std::string_view members(*entry.members);
    if (scene_change_prefix_.size() + members.size() + closing.size() <= capacity)
      return private_stream::SendFrameParts<3U>(
          client, {scene_change_prefix_, members, closing}, capacity, kSendDeadline, stop);
    return private_stream::SendFrameParts<5U>(
        client,
        {scene_change_prefix_, members.substr(0U, entry.oversized_at),
         R"(true,"record":null)", members.substr(entry.sequence_at), closing},
        capacity, kSendDeadline, stop);
  }

  [[nodiscard]] static bool Send(const int client, const std::string &frame,
                                 const std::size_t capacity,
                                 const std::stop_token stop) noexcept {
    return private_stream::SendFrameBytes(client, frame, capacity,
                                          kSendDeadline, stop);
  }

  const ManagerStatusBoard &board_;
  std::string application_start_id_;
  /// `{"api_version":...,"application_start_id":...,` of every
  /// `scene_change` frame, encoded once.
  std::string scene_change_prefix_;
};

} // namespace manyforge::headless
