#pragma once

// The execution host's event stream in the gateway core (EXECUTION_PATH plan
// S1/S2, OD-380): one C++ follower per process, the mirrors it keeps, the
// per-consumer subscriptions.
//
// - `ExecutionEvents` keeps one subscription to `execution-events.sock` in the
//   execution run root, typed (execution_events.fbs `ExecutionEventFrame`
//   "MFEV", marked packets; OD-470 (j), (p), (bl)): it sends its `hello` and
//   its `subscribe {after_cursor}`, takes the host's `hello` (the schema
//   version checked once, there; C22), then hands out every verified frame
//   as its JSON view (schema_json, the link schemas' one converter). A host
//   `error` frame ends the link with its own typed error whole (code, reason,
//   details, producer, cause, external text; C18, C21; the "full" refusal
//   among them). Three
//   seconds without any frame is a dead link; it reconnects with a backoff
//   from 0.1 s doubling to 2 s (back to 0.1 s after every delivered message),
//   resuming strictly after the last delivered cursor.
// - It keeps the pushed operations table and planning jobs of every `snapshot`
//   and `state` (`PushedOperationMirror`) and hands every message in order to
//   each subscription.
// - A subscription is a bounded FIFO and loses nothing. The shared
//   connection never drops a message: when a subscription is full it holds
//   the one received message and stops reading the shared socket (its
//   dead-link clock waits) until every subscription has room, then hands the
//   message out and reads on; data still queued at a hang-up is read first.
//   A link loss appends its `disconnected` after the queued messages (one
//   marker may stand beyond the capacity). `Resync()` moves one
//   subscription on its consumer's request to its own connection, from
//   before the last message taken, after a delay from 0.1 s doubling to 2 s
//   over consecutive resyncs (back to none once the consumer applied a
//   message); the queue becomes one `disconnected`, then a snapshot and the
//   messages after that cursor, read only while the subscription has room.
//   The other subscriptions are undisturbed.
//
// Rules: one leaf lock per mirror, per subscription and per subscriber list,
// each held for a memory copy; no lock across a socket call;
// the follower takes no GIL and calls no Python. One thread serves every
// connection with one poll, one packet per readable connection (a message's
// packets gather in that connection's own buffer). `Close()` ends the
// follower at once through an eventfd (a connect in progress ends within its
// limit).

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <manyforge_link_schema/execution_events_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include "manyforge_headless/gateway_core.hpp"

namespace manyforge::headless::gateway {

inline constexpr std::string_view kExecutionEventsSocketFile =
    "execution-events.sock";
/// The pushed copy is unavailable: no snapshot yet, or the stream was lost.
inline constexpr std::string_view kEventMirrorUnavailable =
    "execution_event_mirror_unavailable";
/// The pushed operations table predates the operation's acceptance.
inline constexpr std::string_view kEventMirrorBehind =
    "execution_event_mirror_behind";

/// The client's opening of the stream, shared by every client of it (this
/// follower, the Manager's subscription): its `hello` as `role` of the
/// application start `application_start_id` (16-hex wire form), and its
/// `subscribe` strictly after `after_cursor`; each one message, sent as
/// marked packets. Throws GatewayError (`execution_event_stream_invalid`)
/// when the schema's bound refuses it (a start id over its capacity).
[[nodiscard]] std::string EncodeEventStreamHello(link::Role role,
                                                 std::string_view application_start_id);
[[nodiscard]] std::string EncodeEventStreamSubscribe(std::uint64_t after_cursor);

/// One received message as its frame, verified with the schema's bounds;
/// nullptr when it is not a valid `ExecutionEventFrame`. Points into `bytes`.
[[nodiscard]] const link::ExecutionEventFrame *VerifiedEventFrame(std::string_view bytes);

// ---------------------------------------------------------------------------
// The pushed operations table and planning jobs (OD-213, OD-213 (1)).
// ---------------------------------------------------------------------------

/// The stream's `state.operations`, `state.active_tcp_baseline` and
/// `state.planning_jobs`, replaced whole by every `snapshot` and `state`;
/// unavailable from a lost stream until the next snapshot. One leaf lock held
/// for a pointer copy; the tables themselves are immutable.
class PushedOperationMirror {
 public:
  struct Table {
    std::uint64_t change{};
    std::unordered_map<std::uint64_t, CanonicalValue> entries;
    /// `active_tcp_baseline`, null when the state has none.
    CanonicalValue active_tcp;
    std::unordered_map<std::string, std::string> planning_jobs;
  };

  /// One `snapshot` or `state` object. A malformed table or planning-job
  /// list makes the copy unavailable and throws GatewayError
  /// (`execution_event_stream_invalid`).
  void ApplyState(const CanonicalValue &state);
  /// Unavailable, never stale, until the next snapshot.
  void StreamLost();

  /// The operation as a `read` reply shows it ({ok, command: "read",
  /// operation, resident: true, last_control, control_pending, active_tcp}).
  /// Throws GatewayError `execution_event_mirror_unavailable` while the copy
  /// is unavailable and `execution_event_mirror_behind` while its `change` is
  /// below `after_change`; nullopt when the current copy cannot show it
  /// (retired, beyond the list's bound, or listed without its state).
  [[nodiscard]] std::optional<CanonicalValue> Envelope(
      std::uint64_t operation_id, std::uint64_t after_change) const;
  /// The job's state; nullopt while the copy does not list it. Throws
  /// `execution_event_mirror_unavailable` while the copy is unavailable.
  [[nodiscard]] std::optional<std::string> PlanningJobState(
      std::string_view job_id) const;
  /// The operation's published recovery-assessment revision (OD-396);
  /// nullopt while the copy does not list the operation or lists it before
  /// its first publication. Throws `execution_event_mirror_unavailable`
  /// while the copy is unavailable.
  [[nodiscard]] std::optional<std::uint64_t> RecoveryAssessmentRevision(
      std::uint64_t operation_id) const;
  [[nodiscard]] std::shared_ptr<const Table> Current() const;

 private:
  mutable std::mutex mutex_;
  std::shared_ptr<const Table> table_;
};

// ---------------------------------------------------------------------------
// Subscriptions and the follower.
// ---------------------------------------------------------------------------

using EventMessage = std::shared_ptr<const CanonicalValue>;

/// The follower's wake-up (an eventfd): a subscription raises it on a resync,
/// a close, or room in a full queue. Shared, so a subscription may outlive
/// its follower.
class FollowerSignal {
 public:
  /// Throws GatewayError (`execution_owner_unavailable`) without an eventfd.
  FollowerSignal();
  ~FollowerSignal();
  FollowerSignal(const FollowerSignal &) = delete;
  FollowerSignal &operator=(const FollowerSignal &) = delete;
  // The History pump publishes here even when it follows a detached feed.
  std::atomic<std::uint64_t> history_committed{};
  void Raise() noexcept;
  void Clear() noexcept;
  [[nodiscard]] int fd() const noexcept { return fd_; }

 private:
  int fd_;
};

/// One consumer's ordered messages. Thread-safe; `Next` waits with no other
/// lock held. It keeps the stream cursor after the last message taken and
/// after the one before it (a consumer calling `Next` again has applied the
/// last one), and counts the resyncs since the consumer last applied a
/// message.
class EventSubscription {
 public:
  EventSubscription(std::size_t capacity, std::shared_ptr<FollowerSignal> signal,
                    std::uint64_t cursor);
  /// The next message; nullptr after `timeout` or once closed.
  [[nodiscard]] EventMessage Next(std::chrono::nanoseconds timeout);
  /// Ends the subscription; a waiting `Next` returns at once.
  void Close();
  /// The last message taken counts as not applied: the queue becomes one
  /// `disconnected`, followed by a fresh snapshot and the messages after the
  /// cursor before that message, on this subscription's own connection,
  /// which opens after the resync delay. The other subscriptions are
  /// undisturbed.
  void Resync();
  /// The single History consumer reports its committed journal position.
  void HistoryCommitted(std::uint64_t cursor) noexcept;
  /// History signals room to the follower without taking the subscriber lock.
  void HistoryRoom() noexcept;
  /// Read the room signal without consuming another stream message.
  [[nodiscard]] bool WaitForHistoryRoom(std::chrono::nanoseconds timeout);

  // The follower's side.
  enum class PushResult { kPushed, kFull, kStale };
  /// Appends `message` from the feed of `epoch` (its stream cursor when it
  /// carries one). kFull: nothing appended; kStale: the subscription has
  /// moved to another feed. A closed subscription takes and drops it.
  PushResult Push(EventMessage message, std::optional<std::uint64_t> cursor,
                  std::uint64_t epoch);
  /// Appends a link loss's `disconnected` from the shared feed after the
  /// queued messages, never clearing them. One marker may stand beyond the
  /// capacity; a further one finding the queue beyond it adds nothing (no
  /// message came in between). A closed or moved subscription ignores it.
  void PushDisconnected(EventMessage disconnected);
  struct Feed {
    std::uint64_t epoch;
    std::uint64_t after_cursor;
    /// The consecutive resyncs that started this feed (0: not a resync).
    std::uint32_t resyncs;
  };
  /// The current feed: epoch 0 is the shared connection.
  [[nodiscard]] Feed CurrentFeed() const;
  [[nodiscard]] bool HasRoom() const;
  [[nodiscard]] bool closed() const noexcept { return closed_.load(); }
  [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_.load(); }

 private:
  friend class ExecutionEvents;
  void PublishHistoryRoom();

  struct Entry {
    EventMessage message;
    std::uint64_t cursor;
  };
  void RestartLocked(EventMessage disconnected, std::uint64_t after_cursor,
                     std::uint32_t resyncs);

  const std::size_t capacity_;
  const std::shared_ptr<FollowerSignal> signal_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::atomic<bool> history_room_pending_{false};
  bool history_room_{false};
  std::deque<Entry> queue_;
  std::uint64_t pushed_cursor_;   // After the last entry.
  std::uint64_t taken_cursor_;    // After the last message taken.
  std::uint64_t applied_cursor_;  // Before the last message taken.
  std::uint64_t feed_cursor_;     // Where the current feed starts.
  std::uint32_t resyncs_{0};      // Since the consumer last applied a message.
  std::uint32_t feed_resyncs_{0}; // `resyncs_` when this feed started.
  bool last_taken_applies_{false};  // A stream message, not resynced.
  // Written under `mutex_`; read without it by the subscriber list.
  std::atomic<std::uint64_t> epoch_{0};
  std::atomic<bool> closed_{false};
};

struct ExecutionEventsOptions {
  /// No message at all for this long is a dead link (three missed heartbeats).
  std::chrono::milliseconds dead_link{3000};
  std::chrono::milliseconds backoff_initial{100};
  std::chrono::milliseconds backoff_maximum{2000};
  std::chrono::milliseconds connect_limit{3000};
  std::size_t subscription_capacity{1024};
};

class ExecutionEvents {
 public:
  /// Pins `execution_run_root` (throws GatewayError like PinnedRunRoot);
  /// `application_start_id` (16-hex wire form) goes in every `hello`.
  ExecutionEvents(std::filesystem::path execution_run_root,
                  std::string_view application_start_id,
                  ExecutionEventsOptions options = {});
  ~ExecutionEvents();
  ExecutionEvents(const ExecutionEvents &) = delete;
  ExecutionEvents &operator=(const ExecutionEvents &) = delete;

  /// Starts the follower thread (once; later calls do nothing). The shared
  /// connection subscribes strictly after `after_cursor`, and subscriptions
  /// made from now on start there.
  void Start(std::uint64_t after_cursor = 0);
  /// Ends the follower at once and closes every subscription.
  void Close();

  /// Every frame from now on (after the host's `hello`), in order, as its
  /// JSON view ({"type": "snapshot" | "event" | "state" | "progress" |
  /// "heartbeat", ...}), plus {"type": "disconnected"} at each link loss with
  /// the typed error's own members (code, reason, details, producer,
  /// external_text, cause); a new snapshot follows, then the messages
  /// after the last one taken.
  [[nodiscard]] std::shared_ptr<EventSubscription> Subscribe();

  /// True from a connection's snapshot until that connection is lost.
  [[nodiscard]] bool Connected() const noexcept;

  [[nodiscard]] std::optional<CanonicalValue> OperationEnvelope(
      std::uint64_t operation_id, std::uint64_t after_change) const {
    return operations_.Envelope(operation_id, after_change);
  }
  [[nodiscard]] std::optional<std::string> PlanningJobState(
      std::string_view job_id) const {
    return operations_.PlanningJobState(job_id);
  }
  [[nodiscard]] std::optional<std::uint64_t> RecoveryAssessmentRevision(
      std::uint64_t operation_id) const {
    return operations_.RecoveryAssessmentRevision(operation_id);
  }

 private:
  /// The host's own typed error when its `error` frame ended the link; this
  /// core's code and reason otherwise (C18, C19). Shared and immutable, so a
  /// failure copies cheaply and the object-API type stays out of this
  /// header's users.
  struct LinkFailure {
    std::shared_ptr<const link::LinkErrorT> error;
  };
  /// One delivered frame: its JSON view and the stream cursor it carries.
  struct Received {
    EventMessage message;
    link::ExecutionEventMessage type{link::ExecutionEventMessage::NONE};
    std::optional<std::uint64_t> cursor;
  };
  /// One connection and its reconnect schedule (follower thread only).
  struct Link;
  /// A subscription on its own connection.
  struct OwnFeed;

  void Run();
  /// Connects and sends the opening (hello, subscribe after `link.cursor`).
  std::optional<LinkFailure> Open(Link &link);
  /// Receives one packet from a readable link; `received.message` stays null
  /// until a whole frame past the host's hello arrived.
  std::optional<LinkFailure> Receive(Link &link, Received &received);
  /// Applies one message of the shared connection and hands it out to every
  /// subscription; false (nothing applied) while one of them is full. A
  /// stream-invalid table ends the link (SharedLost).
  bool Deliver(Link &link, const Received &received);
  void FeedOwn(OwnFeed &feed, const Received &received);
  void SharedLost(Link &link, const LinkFailure &failure);
  void OwnLost(OwnFeed &feed, const LinkFailure &failure);
  /// Prunes closed subscriptions and starts the own feeds that a detach or a
  /// resync asked for.
  void Rescan(std::vector<OwnFeed> &own);
  /// The subscriptions on the shared connection.
  [[nodiscard]] std::vector<std::shared_ptr<EventSubscription>> Subscribers();

  PinnedRunRoot root_;
  /// This client's `hello`, encoded once.
  std::string hello_;
  ExecutionEventsOptions options_;
  PushedOperationMirror operations_;
  std::shared_ptr<FollowerSignal> signal_;
  int stop_fd_{-1};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> connected_{false};
  std::mutex lifecycle_mutex_;
  std::thread follower_;
  bool started_{false};

  std::mutex subscribers_mutex_;
  /// Every open subscription (epoch 0: on the shared connection).
  std::vector<std::shared_ptr<EventSubscription>> subscribers_;

  /// The shared connection's cursor (a new subscription starts there).
  std::atomic<std::uint64_t> cursor_{0};
};

}  // namespace manyforge::headless::gateway
