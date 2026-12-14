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
//   request {"api_version":"manyforge.history_command.v1","command":<name>,...}
//   reply   {"api_version":"manyforge.history_command_response.v1","ok":true,
//            "value":...} or {...,"ok":false,"error":{code,message}}
// Commands, one request per connection unless stated:
//   writes            the kept connection of Headless's writes: after it, each
//                     message is {"event": <event>}, taken by the Manager's
//                     historian queue (written behind; a full queue drops and
//                     counts, as before); no replies.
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
//   commit_model_attempt  {"record"} -> the `program_model_attempt_commit.v1`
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
    "manyforge.history_command_response.v1";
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
  explicit RemoteEventHistoryStore(std::filesystem::path manager_run_root);
  ~RemoteEventHistoryStore() override;
  RemoteEventHistoryStore(const RemoteEventHistoryStore &) = delete;
  RemoteEventHistoryStore &operator=(const RemoteEventHistoryStore &) = delete;

  [[nodiscard]] AppendStatus Append(const HistorianEvent &event) override;
  /// Sends each event on the kept writes connection (written behind by the
  /// Manager's historian): every sent event reads as stored; a lost
  /// connection fails the rest of the batch (counted lost by the caller).
  [[nodiscard]] AppendBatchResult
  AppendBatch(std::span<const HistorianEvent> events) override;
  [[nodiscard]] HistorianPage Query(const HistorianQuery &query) override;
  [[nodiscard]] std::optional<HistorianStoredEvent>
  Read(std::uint64_t sequence) override;
  [[nodiscard]] std::optional<HistorianStoredEvent>
  ReadEvent(const std::string &event_id) override;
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
  [[nodiscard]] bool OwnerLosing() const override { return owner_losing_.load(); }
  /// The model receiver's audit (Q-S4): one Program model attempt committed
  /// by the Manager; its `program_model_attempt_commit.v1` receipt.
  [[nodiscard]] content_identity::CanonicalValue
  CommitModelAttempt(content_identity::CanonicalValue record);

private:
  [[nodiscard]] content_identity::CanonicalValue
  Call(std::string_view command, content_identity::CanonicalValue::Object members);

  /// Sends one message on the kept writes connection (opened when needed);
  /// false when it is lost.
  [[nodiscard]] bool SendWrite(const content_identity::CanonicalValue &message);

  std::filesystem::path root_;
  // The writes connection: used only by the historian's writer thread
  // (AppendBatch, ObserveDeliveryLoss) and closed by Close once that thread
  // has ended (HeadlessApiCore::Shutdown), so no lock (OD-470 (q) V-M3: none
  // is held across the connect and send any more).
  int writes_fd_{-1};
  std::atomic<bool> owner_losing_{false};
};

/// The store as the Manager's historian writes it (S1.10b): the store's
/// coverage counts the Manager's writer's losses and Headless's together.
class ManagerHistoryStore final : public IEventHistoryStore {
public:
  explicit ManagerHistoryStore(std::shared_ptr<SqliteEventHistoryStore> store)
      : store_(std::move(store)) {}
  void ObserveDeliveryLoss(std::uint64_t cumulative_losses) override;
  /// Headless's writer's cumulative losses (its writes connection).
  void ObserveRemoteLoss(std::uint64_t cumulative_losses);
  [[nodiscard]] AppendStatus Append(const HistorianEvent &event) override {
    return store_->Append(event);
  }
  [[nodiscard]] AppendBatchResult
  AppendBatch(std::span<const HistorianEvent> events) override {
    return store_->AppendBatch(events);
  }
  [[nodiscard]] HistorianPage Query(const HistorianQuery &query) override {
    return store_->Query(query);
  }
  [[nodiscard]] std::optional<HistorianStoredEvent>
  Read(std::uint64_t sequence) override {
    return store_->Read(sequence);
  }

private:
  std::shared_ptr<SqliteEventHistoryStore> store_;
  std::mutex mutex_;
  std::uint64_t own_{};
  std::uint64_t remote_{};
};

// --- The Manager's side -------------------------------------------------------

class HistoryServer final {
public:
  /// `listening` is the bound, listening `manager-history.sock` (the caller
  /// owns it and closes it after Close).
  HistoryServer(int listening, std::shared_ptr<SqliteEventHistoryStore> store,
                AsyncEventHistorian &historian,
                std::shared_ptr<ManagerHistoryStore> losses = nullptr);
  ~HistoryServer();
  HistoryServer(const HistoryServer &) = delete;
  HistoryServer &operator=(const HistoryServer &) = delete;

  void Start();
  /// Ends the acceptor and every connection (a kept writes connection, a
  /// query in progress ends with its read) and joins them. Idempotent.
  void Close() noexcept;

private:
  struct Worker {
    // Under mutex_: the connection handed over and not yet taken, and the
    // one being served (Close shuts it down); -1 when none.
    int handed{-1};
    int serving{-1};
    std::condition_variable_any wake;
    /// This worker's read connection (M14), used by its thread only.
    std::unique_ptr<SqliteEventHistoryStore::Reader> reader;
    std::jthread thread;
  };

  void Accept(const std::stop_token &stop) noexcept;
  /// One fixed worker: serves each connection handed to it, one at a time.
  void Work(const std::stop_token &stop, Worker &worker) noexcept;
  void Serve(int client, SqliteEventHistoryStore::Reader &reader) noexcept;
  void ServeWrites(int client) noexcept;
  [[nodiscard]] content_identity::CanonicalValue
  Answer(const std::string &command, const content_identity::CanonicalValue &request,
         SqliteEventHistoryStore::Reader &reader);

  int listening_;
  std::shared_ptr<SqliteEventHistoryStore> store_;
  AsyncEventHistorian &historian_;
  std::shared_ptr<ManagerHistoryStore> losses_;
  int stop_fd_{-1};
  std::atomic<bool> closed_{false};
  std::mutex mutex_;
  std::array<Worker, kMaximumHistoryConnections> workers_;
  std::jthread acceptor_;
};

} // namespace manyforge::headless
