#pragma once

// History in the Manager (industrial execution S1.10b, OD-416 D4; the
// maintainer's shape of 2026-11-26): the Manager's historian owns the store
// and serves it on its own socket, `manager-history.sock` in the Manager run
// root, with its own threads. Headless reaches it through
// RemoteEventHistoryStore, which HeadlessApiCore holds as its store, so every
// Headless record, query, health read and disk signal goes to the one owner.
//
// Wire (SEQPACKET, RFC 8785 canonical JSON, the marked packets of
// `manyforge_private_stream/packet_framing.hpp`, each message at most
// kMaximumHistoryMessageBytes):
//   request {"api_version":"manyforge.history_command.v2","command":<name>,...}
//   reply   {"api_version":"manyforge.history_command_response.v2","ok":true,
//            "value":...} or {...,"ok":false,"error":{code,message}}
// Commands, one request per connection unless stated:
//   writes            a kept writes connection: after it, each message is
//                     {"event": <event>}, {"loss": <n>, "writer": <component>,
//                     "writer_epoch": <text>} (the records this start of that
//                     writer lost so far; the epoch is new for every start of
//                     its process) or {"operation_loss":
//                     {"position": <n>, "error": <typed error>}} (the
//                     writer's lost operation record: the Manager latches
//                     `writer_loss` with that cause, OD-598 (6)), taken by the
//                     Manager's historian queue in arrival order (written
//                     behind). An operation record (one carrying
//                     `operation_sequence` and `previous_operation_sequence`,
//                     the journal source positions, never packet counters) is
//                     never dropped (OD-589 (f)): on a full queue the one
//                     decoded record is held and the connection's intake
//                     pauses until the queue has room; other records keep the
//                     drop-and-count policy. Opened with
//                     {"application_start_id"} (Headless's operation writer,
//                     OD-589 (c)): it is answered at once, and again whenever
//                     it moves, with the Manager's written watermark W of this
//                     start, {"committed_operation_sequence": <n>} (the latest
//                     only; no reply queue). Without it: no replies.
//   append            {"event"} -> {"status": "stored"|"duplicate"}, committed
//                     before the reply (the synchronous commits; the model
//                     receiver's record of a refusal whose text it cuts,
//                     OD-501 (3), OD-506 (77) S2).
//   query, query_export  {"query"} -> a page.
//   query_summaries   {"query"} -> the summary page value.
//   captures          {"before_capture_id": <n>|null, "limit"} -> value.
//   discover          {"kind","after","limit","application_start_id"|null}.
//   read              {"sequence"} -> {"event": <stored>|null}.
//   health            -> the historian's AsyncHistorianHealthValue.
//   disk_signals      -> {"queue_full","storage_full"} (OD-215).
//   commit_model_attempt  {"record"} -> the `program_model_receiver_commit.v1`
//                     receipt, committed before the reply (the model
//                     receiver's audit; Q-S4).
// A reply over one message: {"ok":true,"pages":<list member>,"value":<the
// value with that list empty>}, then, for each `next` request on the same
// connection, {"ok":true,"items":[...],"last":<bool>}.
// Integers that may pass 2^53 (nanoseconds, sequences) travel as decimal
// text.
//
// Threads (server): `mf_history` accepts and hands each connection to an idle
// one of kMaximumHistoryConnections fixed workers, started with the server
// (OD-470 (z) W11), or refuses it busy when none is idle, so a long query or
// the kept writes connection holds up no other request. Each worker reads on
// its own read connection of the store, opened with the server (OD-497 (20)
// M14), so queries never wait for each other; a write waits only on the
// historian's queue lock (memory), an append on the store's write. No lock
// is held across a socket call.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_headless/event_historian.hpp>
#include <manyforge_private_stream/history_record.hpp>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

namespace manyforge::headless {

// The writers' shared names and bounds (history_record.hpp).
inline constexpr std::string_view kManagerHistorySocketName =
    private_stream::history::kManagerHistorySocketName;
inline constexpr std::string_view kHistoryCommandApiVersion =
    private_stream::history::kHistoryCommandApiVersion;
inline constexpr std::string_view kHistoryCommandResponseApiVersion =
    "manyforge.history_command_response.v2";
/// The canonical JSON ceiling (P2's and P4's bound, O24).
inline constexpr std::size_t kMaximumHistoryMessageBytes =
    private_stream::history::kMaximumHistoryMessageBytes;
inline constexpr std::size_t kMaximumHistoryConnections = 32U;
/// A reply larger than one message comes in pages (each within the message
/// bound, the next asked for with `next` on the same connection); Headless
/// puts it together up to the bound its native reads keep (64 MiB,
/// `MAX_NATIVE_RESPONSE_BYTES`), so a REST History read answers as before.
inline constexpr std::size_t kMaximumHistoryAssembledBytes = 64U * 1024U * 1024U;

// --- The wire values ------------------------------------------------------

[[nodiscard]] content_identity::CanonicalValue
HistoryEventWire(const HistorianEvent &event);
[[nodiscard]] HistorianEvent
HistoryEventFromWire(const content_identity::CanonicalValue &value);
[[nodiscard]] content_identity::CanonicalValue
HistoryQueryWire(const HistorianQuery &query);
[[nodiscard]] HistorianQuery
HistoryQueryFromWire(const content_identity::CanonicalValue &value);
[[nodiscard]] content_identity::CanonicalValue
HistoryStoredEventWire(const HistorianStoredEvent &stored);
[[nodiscard]] HistorianStoredEvent
HistoryStoredEventFromWire(const content_identity::CanonicalValue &value);
[[nodiscard]] content_identity::CanonicalValue
HistoryPageWire(const HistorianPage &page);
[[nodiscard]] HistorianPage
HistoryPageFromWire(const content_identity::CanonicalValue &value);

// --- Headless's side --------------------------------------------------------

/// The Manager's store, seen from Headless. Thread-safe: each request opens
/// its own connection; the writes connection is held by the one historian
/// writer that calls AppendBatch. A request whose Manager cannot be reached
/// throws EventHistorianError(`historian_owner_unavailable`); a refusal
/// keeps the Manager's code.
class RemoteEventHistoryStore final : public IRetainedHistoryStore {
public:
  /// `writer_epoch`: this process's start as a writer, sent with its losses.
  explicit RemoteEventHistoryStore(std::filesystem::path manager_run_root,
                                   std::uint64_t writer_epoch = core::DrawWriterEpoch());
  ~RemoteEventHistoryStore() override;
  RemoteEventHistoryStore(const RemoteEventHistoryStore &) = delete;
  RemoteEventHistoryStore &operator=(const RemoteEventHistoryStore &) = delete;

  [[nodiscard]] AppendStatus Append(const HistorianEvent &event) override;
  /// Sends each event on the kept writes connection (written behind by the
  /// Manager's historian): every sent event reads as forwarded, not stored
  /// (the Manager's returned W says what is written); a lost connection
  /// fails the rest of the batch (counted lost by the caller).
  [[nodiscard]] AppendBatchResult
  AppendBatch(std::span<const HistorianEvent> events) override;
  [[nodiscard]] HistorianPage Query(const HistorianQuery &query) override;
  [[nodiscard]] std::optional<HistorianStoredEvent>
  Read(std::uint64_t sequence) override;
  [[nodiscard]] std::optional<HistorianStoredEvent>
  ReadEvent(const std::string &event_id) override;
  [[nodiscard]] std::optional<HistorianStoredEvent>
  ReadNewestKeyed(const std::string &kind, const std::string &value,
                  const std::string &event_type) override;
  [[nodiscard]] content_identity::CanonicalValue
  Captures(std::optional<std::uint64_t> before_capture_id,
           std::size_t limit) override;
  [[nodiscard]] content_identity::CanonicalValue
  QuerySummaries(const HistorianQuery &query) override;
  [[nodiscard]] HistorianPage QueryExport(const HistorianQuery &query) override;
  [[nodiscard]] content_identity::CanonicalValue
  Discover(const std::string &kind, const std::string &after, std::size_t limit,
           const std::optional<std::string> &application_start_id =
               std::nullopt) override;
  void Close() override;
  [[nodiscard]] std::optional<content_identity::CanonicalValue>
  OwnerHealth() override;
  [[nodiscard]] std::optional<content_identity::CanonicalValue>
  OwnerDiskSignals() override;
  /// Headless's writer's cumulative losses, sent on the writes connection so
  /// the Manager's store marks its coverage with both writers' losses.
  void ObserveDeliveryLoss(std::uint64_t cumulative_losses) override;
  /// OD-598 (6): Headless's lost operation record and its own cause, sent on
  /// the writes connection in order; the Manager latches `writer_loss`.
  void ObserveOperationLoss(std::uint64_t position, const core::ErrorDTO &cause) override;
  [[nodiscard]] bool OwnerLosing() const override { return owner_losing_.load(); }
  /// OD-589: opens the operation writer's kept connection with this start
  /// and returns the Manager's W from its answer (the restart seed).
  [[nodiscard]] std::optional<std::uint64_t>
  OpenOperationWrites(const std::string &application_start_id) override;
  /// The kept connection, while it is the operation writer's (-1: none).
  [[nodiscard]] int OwnerReplyFd() const override {
    return application_start_id_.empty() ? -1 : writes_fd_;
  }
  /// Reads every W answer waiting (no wait); the latest, or nullopt.
  [[nodiscard]] std::optional<std::uint64_t> ServiceOwnerReplies() override;
  /// The model receiver's audit (Q-S4): one Program model attempt committed
  /// by the Manager; its `program_model_receiver_commit.v1` receipt.
  [[nodiscard]] content_identity::CanonicalValue
  CommitModelAttempt(content_identity::CanonicalValue record);

private:
  [[nodiscard]] content_identity::CanonicalValue
  Call(std::string_view command, content_identity::CanonicalValue::Object members);

  /// Sends one message on the kept writes connection (opened when needed);
  /// false when it is lost.
  [[nodiscard]] bool SendWrite(const content_identity::CanonicalValue &message);

  std::filesystem::path root_;
  std::uint64_t writer_epoch_;
  /// Set by OpenOperationWrites: the writes connection is (re)opened with it.
  std::string application_start_id_;
  // The writes connection: used only by the historian's writer thread
  // (AppendBatch, ObserveDeliveryLoss) and closed by Close once that thread
  // has ended (HeadlessApiCore::Shutdown), so no lock (OD-470 (q) V-M3: none
  // is held across the connect and send any more).
  int writes_fd_{-1};
  std::atomic<bool> owner_losing_{false};
};

// --- The Manager's side -------------------------------------------------------

/// One set of the realtime clock (G slice 2): the monotonic clock when it was
/// noticed, the UTC time the last known offset gave before the set and the
/// clock's reading after it.
struct SystemTimeChange final {
  std::int64_t monotonic_ns;
  std::int64_t utc_before_ns;
  std::int64_t utc_after_ns;
  std::int64_t offset_change_ns;
};

/// The change from the offset (CLOCK_REALTIME minus CLOCK_MONOTONIC) known
/// before and the two clocks read back to back after.
[[nodiscard]] SystemTimeChange ComputeSystemTimeChange(std::int64_t known_offset_ns,
                                                       std::int64_t monotonic_ns,
                                                       std::int64_t realtime_ns) noexcept;
/// `system_time_changed` under `manyforge.manager` (WARN: the wall clock of
/// earlier rows can no longer be placed against later ones by their text).
[[nodiscard]] HistorianEvent SystemTimeChangedEvent(const SystemTimeChange &change);
/// The time-set timer's handler, factored out of the server so a test can
/// inject the read's result. `read_errno`: the errno of the failed read (0:
/// it read). ECANCELED (a set of the realtime clock cancelled the timer,
/// TFD_TIMER_CANCEL_ON_SET) offers one `system_time_changed`, measured from
/// `known_offset_ns` with the clocks read now; any other result records
/// nothing. Memory only. True when the historian took the record.
/// Q-9 (G slice 3, OD-589): the signal recordings whose header was
/// committed after `after_sequence` (saved during the stop), each checked
/// against its committed `signal_recording_segment` rows: their number must
/// equal the header's `segment_digests` length. Read once the record
/// writers are drained (HistoryServer::RecordWritersDrained) and the writer
/// is idle. nullopt: each is whole; otherwise the first that is not, typed
/// (`historian_store_failure`, problem `signal_recording.segments`
/// incomplete, with the recording and both counts). Store errors propagate.
[[nodiscard]] std::optional<core::ErrorDTO>
IncompleteFinalRecording(IEventHistoryStore &store, std::uint64_t after_sequence);
[[nodiscard]] bool RecordTimeTimerRead(int read_errno, std::int64_t known_offset_ns,
                                       AsyncEventHistorian &historian) noexcept;

class HistoryServer final {
public:
  /// `listening` is the bound, listening `manager-history.sock` (the caller
  /// owns it and closes it after Close). `application_start_id`: this
  /// start (16 hex), the scope of the W answers.
  HistoryServer(int listening, std::shared_ptr<SqliteEventHistoryStore> store,
                AsyncEventHistorian &historian, std::string application_start_id);
  ~HistoryServer();
  HistoryServer(const HistoryServer &) = delete;
  HistoryServer &operator=(const HistoryServer &) = delete;

  void Start();
  /// Ends the acceptor and every connection and joins them. A query in
  /// progress ends with its read; a kept writes connection is first read
  /// through what is readable (an exited writer's records through its EOF;
  /// a live writer is never waited for), a held operation record waiting for
  /// queue room. Idempotent.
  void Close() noexcept;
  /// The historian's progress (W moved, room, a chain failure): wakes every
  /// writes connection (W answers, held records). Any thread, no lock held
  /// by the caller is needed; memory and eventfd writes only.
  void WakeWriters() noexcept;
  /// Operation writer connections open now (OD-589: an external Headless's
  /// end is its writes connection's end).
  [[nodiscard]] std::size_t OperationWritersOpen() const noexcept {
    return operation_writers_open_.load();
  }
  /// OD-598 (7): an operation writer (Headless's writes connection) was
  /// opened since Start; none: shutdown judges no delivery by Headless.
  [[nodiscard]] bool OperationWriterEverOpened() const noexcept {
    return operation_writer_opened_.load();
  }
  /// Q-9: true when no record writer (a writes connection without a start:
  /// the execution host's records and signal recordings) is open, accepted
  /// and not yet identified, or waiting in the listen backlog: every record
  /// writer that connected was read through its EOF into the historian
  /// queue. Any thread; no lock, one non-waiting poll.
  [[nodiscard]] bool RecordWritersDrained() const noexcept;
  /// Called (a server thread) after an operation or record writer
  /// connection ended and when the last accepted connection's command was
  /// read (RecordWritersDrained may have changed). Set before Start; it only
  /// writes memory or an eventfd.
  void SetWriterEndWake(std::function<void()> wake) { writer_end_wake_ = std::move(wake); }

private:
  struct Worker {
    // Under mutex_: the connection handed over and not yet taken, and the
    // one being served (Close shuts it down); -1 when none.
    int handed{-1};
    int serving{-1};
    /// That connection's number, in the order they were accepted.
    std::uint64_t connection{0U};
    std::condition_variable_any wake;
    /// Raised by WakeWriters and Close for a writes connection (eventfd,
    /// made with the server).
    int writes_wake{-1};
    /// Under mutex_: the connection being served is a writes connection
    /// (Close does not shut it down; it drains).
    bool writes{false};
    /// This worker's read connection (M14), used by its thread only.
    std::unique_ptr<SqliteEventHistoryStore::Reader> reader;
    std::jthread thread;
  };

  void Accept(const std::stop_token &stop) noexcept;
  /// One fixed worker: serves each connection handed to it, one at a time.
  void Work(const std::stop_token &stop, Worker &worker) noexcept;
  void Serve(int client, Worker &worker) noexcept;
  void ServeWrites(int client, const content_identity::CanonicalValue &request,
                   Worker &worker) noexcept;
  /// One decoded writes message into the historian queue; false: an
  /// operation record the full queue could not take (held by the caller).
  [[nodiscard]] bool TakeWrite(const content_identity::CanonicalValue &message,
                               std::uint64_t connection,
                               std::optional<HistorianEvent> &held) noexcept;
  /// The writer's own loss count, when `message` is one; false: it is not.
  /// Its increase goes into the historian's losses.
  bool TakeLoss(const content_identity::CanonicalValue &message, std::uint64_t connection);
  /// A connection refused busy: the records a record writer (the execution
  /// host) sent before the refusal are counted lost here, its loss count is
  /// taken; what it sends later fails at its side, which counts it.
  void CountRefusedWrites(int client, std::uint64_t connection) noexcept;
  /// One accepted connection's intake ended (its command read, or it ended).
  void EndIntake() noexcept;
  /// The acceptor's poll found the time-set timer ready: its read goes to
  /// RecordTimeTimerRead, then the timer is armed again. False: it cannot be
  /// armed again (the acceptor stops watching it).
  [[nodiscard]] bool OnTimerReady() noexcept;
  /// Arms the timer far ahead, then reads the offset; false (errno set): the
  /// timer cannot be set (at construction: the start fails closed).
  [[nodiscard]] bool ArmTimeTimer() noexcept;
  [[nodiscard]] content_identity::CanonicalValue
  Answer(const std::string &command, const content_identity::CanonicalValue &request,
         SqliteEventHistoryStore::Reader &reader);

  int listening_;
  std::shared_ptr<SqliteEventHistoryStore> store_;
  AsyncEventHistorian &historian_;
  /// What one remote writer reported: its current start and last count.
  struct RemoteLoss final {
    std::string epoch;
    std::uint64_t count{0U};
    /// The connection that brought this epoch. A restarted writer connects
    /// after its earlier start did, so another epoch on an earlier
    /// connection is a late message of that earlier start.
    std::uint64_t since{0U};
  };
  std::mutex remote_losses_mutex_;  // Leaf: guards the two below.
  RemoteLoss headless_loss_;
  RemoteLoss execution_host_loss_;
  std::uint64_t accepted_{0U};  // The acceptor's.
  std::string application_start_id_;
  int stop_fd_{-1};
  /// A timerfd on CLOCK_REALTIME set far ahead and cancelled by any set of
  /// the clock: event-driven, no thread, no polling. Used by the acceptor only.
  int time_fd_{-1};
  std::int64_t known_offset_ns_{0};
  std::atomic<bool> closed_{false};
  std::atomic<std::size_t> operation_writers_open_{0U};
  std::atomic<bool> operation_writer_opened_{false};
  /// Accepted connections whose command is not read yet; record writers
  /// open (RecordWritersDrained).
  std::atomic<std::size_t> intake_{0U};
  std::atomic<std::size_t> record_writers_open_{0U};
  std::function<void()> writer_end_wake_;
  std::mutex mutex_;
  std::array<Worker, kMaximumHistoryConnections> workers_;
  std::jthread acceptor_;
};

} // namespace manyforge::headless
