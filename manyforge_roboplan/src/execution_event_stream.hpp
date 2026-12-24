#pragma once

// Event subscription stream of the execution host.
//
// One private SEQPACKET socket (`execution-events.sock` in the run root), one
// subscription per connection, one writer thread per subscriber. Each writer
// reads the operation journal from its own cursor, so the journal itself is
// the subscriber's bounded queue (one page in memory; no in-memory queue,
// maintainer-approved): a slow subscriber only lags, never loses an event, and
// never holds a lock while it sends. Command lanes and the urgent links share
// nothing with it but the same short reads the `events` command already makes.
//
// Wire (execution_events.fbs, `ExecutionEventFrame` "MFEV"; OD-470 (p)): each
// message one frame, sent as marked packets (packet_framing.hpp; OD-470 (bl)).
// The client sends its `hello`, then its `subscribe` {after_cursor}, both
// within kSubscribeDeadline of the connect; the host answers its own `hello`
// (the schema version is checked once, there: OD-470 (j), (v); C22), then:
//   snapshot  {cursor, reason, state}  first; events continue strictly after
//             `cursor`.
//   event     {event}                one journal row as in an `events` page.
//   state     {state}                the non-journal facts, when they changed.
//   progress  {operation_progress}   the `events` reply's progress rows, when
//             they changed (also to []).
//   heartbeat {cursor}               every second.
//   sealed    {tail}                 Manager observer only, once after the
//             seal (below), after its final row.
//   error     {error}                the subscription ends (C21).
// Role sessions (the application's own Headless and the Manager observer,
// told apart by their hello's role and start id) are never dropped for being
// slow: after the client's hello their sends have no deadline and wait for
// room, the peer's close or the stream's stop (the stop token's wake shares
// the poll). Every other subscriber is dropped after kSendDeadline without
// room. The host seals the stream once the Kernel drained (`Seal`): a session
// that began a round sealed and read its last page has sent every row; the
// Manager session then gets `sealed`, and either role session is "final
// sent". `AwaitFinalSends` waits (memory only, no time limit) for every open
// role session to be final sent or gone.
// Headless reports History's committed cursor on the return path. Neither
// the subscribe cursor nor sending a row confirms a History commit.
// One Kernel and one journal per application start: no message names an
// owner (contract 1.16.4 rule 1).
// `state` (ExecutionEventState) is the `events` reply without its page and
// progress, plus `operations`, `planning_jobs` and `staging_projection`; its
// members and their meaning are documented in execution_events.fbs. The
// Kernel raises the change signal after every change of these facts (hold
// change, release, new event, a participant ending a stop attempt, an
// operation's state, residence or pending control, a published recovery
// assessment, the planning-job table, a projection participant's health), so
// a Stop reaches the runner without waiting for the journal. "Changed" is
// read over the state's typed bytes: the same facts write the same bytes.
// Each round sends a changed state first, then the new rows, then changed
// progress. The rule-state baseline in `state` is read from Kernel memory:
// a rule trip that starts and ends between two state reads sends nothing.
// A writer wakes on the change signal (journal commit, rule-state change,
// catalog install, carried-object-lost store, Stop facts, operation changes)
// and for the heartbeat; while an operation executes it also re-reads progress
// every `kProgressPeriod` (progress is sampled at control rate in lock-free
// publications, which never take the signal's lock).

// The descriptor holder, the packet sends with deadline, the peer check, the
// subscriber pool and the acceptor are the shared private stream server
// (`manyforge_private_stream`); this stream passes its own bounds and codes.

#include "execution_host_history_record.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/link_error_encode.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/sqlite_operation_journal.hpp>
#include <manyforge_link_schema/execution_events_encode.generated.hpp>
#include <manyforge_link_schema/execution_events_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/history_record.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <flatbuffers/flatbuffers.h>

#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace manyforge::roboplan_backend::host_detail {

/// The executing operations' progress rows a source wrote, and how many.
struct ExecutionEventProgressRows final {
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::OperationProgress>>> rows;
  std::size_t count{};
};

/// The reads a stream makes, each writing into the subscriber's builder. All
/// may throw; the subscription then ends with an `error` frame and the client
/// reconnects.
struct ExecutionEventStreamSource final {
  using Builder = flatbuffers::FlatBufferBuilder;
  /// The current state.
  std::function<flatbuffers::Offset<link::ExecutionEventState>(Builder &)> write_state;
  /// One journal page strictly after `after`.
  std::function<core::OperationJournalEventPageDTO(std::uint64_t after)> read_page;
  /// One row of a page.
  std::function<flatbuffers::Offset<link::OperationEvent>(Builder &, const core::OperationJournalEventDTO &)>
      write_event;
  /// The executing operations' progress rows (none: an empty vector).
  std::function<ExecutionEventProgressRows(Builder &)> write_progress;
  std::function<void(std::uint64_t)> history_committed{};
};

class ExecutionEventStream final {
public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::milliseconds kHeartbeatPeriod{1000};
  /// Progress re-read period while an operation executes (the former GUI
  /// event-pump cadence).
  static constexpr std::chrono::milliseconds kProgressPeriod{100};
  /// A subscriber other than a role session (Headless, Manager) that accepts
  /// no packet for this long is dropped (it reconnects with its cursor).
  static constexpr std::chrono::milliseconds kSendDeadline{3000};
  /// The client's hello and subscribe arrive within this of the connect.
  static constexpr std::chrono::milliseconds kSubscribeDeadline{100};
  static constexpr std::size_t kMaximumSubscribers = 8U;
  /// Pages one round sends before it re-reads the state (it continues at
  /// once); bounds the staleness of `state` during a long catch-up.
  static constexpr std::size_t kMaximumPagesPerRound = 16U;
  static constexpr std::size_t kMaximumMessageBytes = link::catalog::kExecutionEventFrameAnswerBytes;
  static constexpr std::size_t kMaximumRequestBytes = link::catalog::kExecutionEventFrameRequestBytes;
  /// The producer of the stream's own error frames: the host's (as its
  /// engine-link receiver's).
  static constexpr std::string_view kProducer = "kernel";

  /// `application_start_id`: this start's 16-hex wire form, sent in the
  /// host's hello. `manager_run_root`: where a failure is kept whole in
  /// History (HostHistoryRecord); empty without a Manager.
  ExecutionEventStream(ExecutionEventStreamSource source, std::string application_start_id,
                       std::filesystem::path manager_run_root,
                       core::ExecutionEventChangeSignal &signal = core::execution_event_change_signal())
      : source_(std::move(source)), application_start_id_(std::move(application_start_id)),
        manager_run_root_(std::move(manager_run_root)), signal_(signal) {}

  ExecutionEventStream(const ExecutionEventStream &) = delete;
  ExecutionEventStream &operator=(const ExecutionEventStream &) = delete;

  /// Accepts subscribers on the listening `socket` until `stop`, then ends
  /// every subscription (each writer sees the stop within one poll slice)
  /// and returns once they are closed.
  void Run(const int socket, const std::stop_token stop) noexcept {
    std::string full_frame;
    try {
      // The "full" error frame, encoded once here (S4 full_frame), as one
      // marked last packet.
      const auto bytes = ErrorFrame(core::MakeError("execution_event_subscribers_full"));
      full_frame.reserve(bytes.size() + 1U);
      full_frame.push_back(private_stream::kLastPacket);
      full_frame.append(bytes);
    } catch (...) {
      return;  // Allocation only.
    }
    private_stream::AcceptSubscribers(
        socket,
        private_stream::SubscriberPoolOptions{
            kMaximumSubscribers, std::move(full_frame), kMaximumMessageBytes + 1U, kSendDeadline,
            // A refused subscriber's opening (hello, subscribe) is read
            // first, within the subscribe limit, so the "full" error reaches
            // it (OD-499 (54)).
            kSubscribeDeadline, 2U},
        [this](const int subscriber, const std::stop_token writer_stop) {
          // Runs first on the subscriber's own writer thread.
          static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_ev_writer"));
          Serve(subscriber, writer_stop);
        },
        stop);
  }

  /// Called once by the host after the Kernel drained. `tail`: the largest
  /// remaining journal sequence matching the ReadEvents predicate, 0 when
  /// none. A round that starts after this reads its pages after the seal, so
  /// no row is written after it.
  void Seal(const std::uint64_t tail) noexcept {
    tail_.store(tail, std::memory_order_relaxed);
    sealed_.store(true, std::memory_order_release);
    signal_.Notify();
  }

  /// Blocks (memory only, no time limit) until every open role session is
  /// "final sent" or has ended. True when the final export succeeded: the
  /// tail is 0, a Headless session was final sent, or a Headless
  /// `history_committed` report reached the tail. Does not stop the stream.
  [[nodiscard]] bool AwaitFinalSends() noexcept {
    std::unique_lock lock(final_mutex_);
    final_changed_.wait(lock, [this] { return pending_roles_ == 0U; });
    const auto tail = tail_.load(std::memory_order_relaxed);
    return tail == 0U || headless_final_sent_ || committed_ >= tail;
  }

  /// Serves one connected subscriber until it fails, disconnects or `stop`.
  void Serve(const int client, const std::stop_token stop) noexcept {
    // The subscriber's own builder (one encoder per writer thread).
    std::optional<flatbuffers::FlatBufferBuilder> builder;
    try {
      builder.emplace(64U * 1024U);
    } catch (...) {
      return;  // Allocation only.
    }
    auto &fbb = *builder;
    const std::size_t capacity = private_stream::AtomicResponseCapacity(client, kMaximumMessageBytes);
    if (capacity == 0U)
      return;
    const std::size_t packet_size = private_stream::PacketSize(capacity);
    try {
      Role role = Role::other;
      const auto after = Open(client, fbb, packet_size, stop, role);
      if (!after)
        return;
      const bool headless = role == Role::headless;
      // A role session's sends wait for this wake (raised by the writer's
      // stop) instead of a deadline; one eventfd per session.
      private_stream::Fd wake(role == Role::other ? -1 : ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
      if (role != Role::other && wake.get() < 0)
        return;
      const int wake_fd = wake.get();
      std::optional<std::stop_callback<std::function<void()>>> wake_on_stop;
      if (role != Role::other)
        wake_on_stop.emplace(stop, std::function<void()>([wake_fd] {
                               const std::uint64_t one = 1U;
                               if (::write(wake_fd, &one, sizeof(one)) < 0) {
                                 // The eventfd cannot fail to take one count.
                               }
                             }));
      RoleSession session(*this, role);
      std::uint64_t cursor = *after;
      std::string request;
      request.reserve(kMaximumRequestBytes);
      fbb.Clear();
      const auto first_state = source_.write_state(fbb);
      std::string sent_state(Written(fbb));
      if (!Send(client, fbb, link::ExecutionEventMessage::snapshot,
                link::CreateExecutionEventSnapshotFrame(fbb, cursor, link::ExecutionEventSnapshotReason::subscribed,
                                                        first_state)
                    .Union(),
                packet_size, stop, wake_fd))
        return;
      fbb.Clear();
      static_cast<void>(fbb.CreateVector(static_cast<const flatbuffers::Offset<link::OperationProgress> *>(nullptr), 0U));
      std::string sent_progress(Written(fbb));
      auto next_heartbeat = Clock::now() + kHeartbeatPeriod;
      while (!stop.stop_requested()) {
        const auto generation = signal_.Generation();
        // Observed before any page is read: a seal seen here is complete
        // before the final page is taken.
        const bool sealed_round = sealed_.load(std::memory_order_acquire);
        const std::uint64_t tail = sealed_round ? tail_.load(std::memory_order_relaxed) : 0U;
        // State first (OD-205 (b)): a slow journal-file read never delays
        // the Kernel's memory facts; no consumer orders rows before it.
        fbb.Clear();
        const auto state = source_.write_state(fbb);
        if (Written(fbb) != sent_state) {
          sent_state.assign(Written(fbb));
          if (!Send(client, fbb, link::ExecutionEventMessage::state,
                    link::CreateExecutionEventStateFrame(fbb, state).Union(), packet_size, stop, wake_fd))
            return;
        }
        bool more = false;
        for (std::size_t index = 0; index < kMaximumPagesPerRound; ++index) {
          const auto page = source_.read_page(cursor);
          for (const auto &event : page.events) {
            if (event.sequence <= cursor)
              throw std::runtime_error("event page is not ordered");
            fbb.Clear();
            const auto row = source_.write_event(fbb, event);
            if (!Send(client, fbb, link::ExecutionEventMessage::event,
                      link::CreateExecutionEventRowFrame(fbb, row).Union(), packet_size, stop, wake_fd))
              return;
            cursor = event.sequence;
          }
          more = page.has_more;
          if (!more)
            break;
        }
        if (sealed_round && !more && role != Role::other && !session.final_sent()) {
          // Every row through the tail is sent (nothing follows the seal).
          if (role == Role::manager) {
            fbb.Clear();
            if (!Send(client, fbb, link::ExecutionEventMessage::sealed,
                      link::CreateExecutionEventSealedFrame(fbb, tail).Union(), packet_size, stop, wake_fd))
              return;
          }
          session.MarkFinalSent();
        }
        fbb.Clear();
        const auto progress = source_.write_progress(fbb);
        if (Written(fbb) != sent_progress) {
          sent_progress.assign(Written(fbb));
          if (!Send(client, fbb, link::ExecutionEventMessage::progress,
                    link::CreateExecutionEventProgressFrame(fbb, progress.rows).Union(), packet_size, stop, wake_fd))
            return;
        }
        if (Clock::now() >= next_heartbeat) {
          fbb.Clear();
          if (!Send(client, fbb, link::ExecutionEventMessage::heartbeat,
                    link::CreateExecutionEventHeartbeatFrame(fbb, cursor).Union(), packet_size, stop, wake_fd))
            return;
          next_heartbeat = Clock::now() + kHeartbeatPeriod;
        }
        // Return traffic is cumulative. Bound each turn by the same page
        // budget and take another turn without sleeping if it was exhausted.
        for (std::size_t index = 0; index < kMaximumPagesPerRound; ++index) {
          request.clear();
          bool over = false;
          const auto read = private_stream::ReadPacket(
              client, -1, request, kMaximumRequestBytes, over, Clock::now());
          if (read == private_stream::PacketRead::kTimedOut) break;
          if (read == private_stream::PacketRead::kEnd || read == private_stream::PacketRead::kFailed)
            return;
          const auto *frame = read == private_stream::PacketRead::kLast && !over
                                  ? Verified(request) : nullptr;
          const auto *report = headless && frame ? frame->message_as_history_committed() : nullptr;
          if (!report) {
            const auto error = ErrorFrame(core::MakeError(
                "execution_event_subscription_invalid", core::ErrorReason::subscribe_request_malformed));
            static_cast<void>(private_stream::SendPacket(
                client, private_stream::kLastPacket, error, MSG_DONTWAIT | MSG_NOSIGNAL));
            return;
          }
          session.Committed(report->cursor());
          if (source_.history_committed) source_.history_committed(report->cursor());
          if (index + 1U == kMaximumPagesPerRound) more = true;
        }
        if (!more)
          signal_.WaitAfter(generation,
                            progress.count == 0U ? next_heartbeat
                                                 : std::min(next_heartbeat, Clock::now() + kProgressPeriod),
                            stop);
      }
    } catch (const std::exception &error) {
      // C19, OD-491, OD-501 (3), OD-547 (1): the frame carries the text cut
      // at its schema capacity and marked `cut`, and the reference to the
      // host's History record that holds the failure whole (the whole text
      // included). The record is sent after the frame (never waited for on
      // the failing path); without History (no reference) the whole outside
      // text goes to the host's diagnostic log instead.
      constexpr std::string_view kCode = "execution_event_stream_failed";
      auto failed = core::MakeError(kCode, core::ErrorReason::read_failed);
      failed.producer = std::string(kProducer);
      std::string_view whole_text;
      if (dynamic_cast<const core::TypedError *>(&error) != nullptr ||
          dynamic_cast<const core::ProblemError *>(&error) != nullptr) {
        // A ManyForge failure: its typed error is the cause.
        core::SetCause(failed, core::CauseOf(error, kCode, kProducer));
      } else {
        // A library's text: outside text, cut at its capacity and marked.
        whole_text = error.what();
        core::SetExternalText(failed, whole_text);
        if (!failed.external_text->cut) whole_text = {};
      }
      HostHistoryRecord kept(manager_run_root_, kProducer, failed, whole_text);
      if (!kept.kept() && failed.external_text != nullptr)
        core::LogLine(core::LogSeverity::kError, std::string(error.what()), kCode);
      core::LogLine(core::LogSeverity::kError, core::ErrorJson(failed), kCode);
      SendError(client, std::move(failed), packet_size, stop);
      kept.Write(kSendDeadline);
    } catch (...) {
      auto failed = core::MakeError("execution_event_stream_failed", core::ErrorReason::read_failed);
      failed.producer = std::string(kProducer);
      HostHistoryRecord kept(manager_run_root_, kProducer, failed);
      SendError(client, std::move(failed), packet_size, stop);
      kept.Write(kSendDeadline);
    }
  }

private:
  enum class Role { other, headless, manager };

  /// One open role session's part of the final-send accounting: counted from
  /// construction until it is final sent or ends.
  class RoleSession final {
  public:
    RoleSession(ExecutionEventStream &stream, const Role role) noexcept : stream_(stream), role_(role) {
      if (role_ == Role::other) return;
      const std::lock_guard lock(stream_.final_mutex_);
      ++stream_.pending_roles_;
    }
    RoleSession(const RoleSession &) = delete;
    RoleSession &operator=(const RoleSession &) = delete;
    ~RoleSession() {
      if (role_ != Role::other && !final_sent_) Release();
    }
    [[nodiscard]] bool final_sent() const noexcept { return final_sent_; }
    void MarkFinalSent() noexcept {
      final_sent_ = true;
      Release(role_ == Role::headless);
    }
    /// A Headless `history_committed` report (cumulative).
    void Committed(const std::uint64_t cursor) noexcept {
      const std::lock_guard lock(stream_.final_mutex_);
      stream_.committed_ = std::max(stream_.committed_, cursor);
    }

  private:
    void Release(const bool headless_final = false) noexcept {
      {
        const std::lock_guard lock(stream_.final_mutex_);
        --stream_.pending_roles_;
        if (headless_final) stream_.headless_final_sent_ = true;
      }
      stream_.final_changed_.notify_all();
    }
    ExecutionEventStream &stream_;
    Role role_;
    bool final_sent_{false};
  };

  /// The bytes written into `fbb` so far (before Finish: the last table
  /// written and everything it references).
  [[nodiscard]] static std::string_view Written(const flatbuffers::FlatBufferBuilder &fbb) noexcept {
    return {reinterpret_cast<const char *>(fbb.GetCurrentBufferPointer()), fbb.GetSize()};
  }

  /// The client's opening: its hello, then its subscribe. Sends the host's
  /// hello; returns the subscribe's cursor, or nullopt once the error frame
  /// for a refused opening was sent.
  [[nodiscard]] std::optional<std::uint64_t> Open(const int client, flatbuffers::FlatBufferBuilder &fbb,
                                                  const std::size_t packet_size, const std::stop_token stop,
                                                  Role &role) {
    const auto deadline = Clock::now() + kSubscribeDeadline;
    std::string request;
    request.reserve(kMaximumRequestBytes);
    const auto *hello = Read(client, request, deadline);
    const auto *client_hello = hello != nullptr ? hello->message_as_hello() : nullptr;
    if (client_hello == nullptr) {
      SendError(client, core::MakeError("execution_event_subscription_invalid",
                                core::ErrorReason::subscription_hello_missing),
                packet_size, stop);
      return std::nullopt;
    }
    if (client_hello->schema_version() != link::catalog::kExecutionEventFrameSchemaVersion) {
      link::ErrorDetailsLinkVersionT versions;
      versions.expected_version = link::catalog::kExecutionEventFrameSchemaVersion;
      versions.received_version = client_hello->schema_version();
      SendError(client, core::MakeError("link_schema_version_mismatch", std::move(versions)),
                packet_size, stop);
      return std::nullopt;
    }
    fbb.Clear();
    const auto start = fbb.CreateString(application_start_id_);
    if (!Send(client, fbb, link::ExecutionEventMessage::hello,
              link::CreateHello(fbb, link::Role::execution_host, start,
                                link::catalog::kExecutionEventFrameSchemaVersion)
                  .Union(),
              packet_size, stop))
      return std::nullopt;
    if (client_hello->application_start_id()->string_view() == application_start_id_) {
      if (client_hello->role() == link::Role::headless)
        role = Role::headless;
      else if (client_hello->role() == link::Role::manager)
        role = Role::manager;
    }
    const auto *frame = Read(client, request, deadline);
    const auto *subscribe = frame != nullptr ? frame->message_as_subscribe() : nullptr;
    if (subscribe == nullptr) {
      SendError(client, core::MakeError("execution_event_subscription_invalid",
                                core::ErrorReason::subscribe_request_malformed),
                packet_size, stop);
      return std::nullopt;
    }
    return subscribe->after_cursor();
  }

  /// One verified client frame read into `buffer` by `deadline`, or null.
  [[nodiscard]] static const link::ExecutionEventFrame *Read(const int client, std::string &buffer,
                                                            const Clock::time_point deadline) {
    buffer.clear();
    bool over = false;
    if (private_stream::ReadMessage(client, -1, buffer, kMaximumRequestBytes, over, deadline) !=
            private_stream::PacketRead::kLast ||
        over)
      return nullptr;
    return Verified(buffer);
  }

  [[nodiscard]] static const link::ExecutionEventFrame *Verified(const std::string_view buffer) {
    flatbuffers::Verifier::Options options;
    options.max_depth = link::catalog::kExecutionEventFrameVerifierMaxDepth;
    options.max_tables = link::catalog::kExecutionEventFrameVerifierMaxTables;
    flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(buffer.data()), buffer.size(), options);
    if (!link::VerifyExecutionEventFrameBuffer(verifier))
      return nullptr;
    return link::GetExecutionEventFrame(buffer.data());
  }

  /// The finished error frame (the typed LinkError, lean (OD-547 (2)),
  /// producer the host's). A frame that does not fit its bounds is a
  /// producer/schema defect: it throws (no frame is sent; callers end the
  /// subscription).
  [[nodiscard]] static std::string ErrorFrame(core::ErrorDTO error) {
    if (error.producer.empty()) error.producer = std::string(kProducer);
    link::Encoder encoder(kMaximumMessageBytes, link::catalog::kExecutionEventFrameAnswerOffsets, false);
    encoder.Begin();
    link::LinkErrorIn built;
    built.built = core::LinkErrorOffset(encoder, error);
    link::ErrorFrameIn frame;
    frame.error = &built;
    link::ExecutionEventFrameIn root;
    root.message = {link::ExecutionEventMessage::error, &frame};
    const auto offset = link::Encode(encoder, root);
    if (encoder.failed()) throw std::logic_error("error frame does not fit its schema bounds");
    const auto bytes = encoder.Finish(offset, link::ExecutionEventFrameIdentifier());
    if (encoder.failed()) throw std::logic_error("error frame does not fit its schema bounds");
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
  }

  static void SendError(const int client, core::ErrorDTO error, const std::size_t packet_size,
                        const std::stop_token stop) noexcept {
    try {
      static_cast<void>(SendBytes(client, ErrorFrame(std::move(error)), packet_size, stop));
    } catch (...) {
      // Allocation only; the subscription ends either way.
    }
  }

  /// Finishes `message` as the frame in `fbb` and sends it, or returns
  /// false: the subscriber is gone, too slow or stopping, or the frame is
  /// over kMaximumMessageBytes (that subscription ends).
  [[nodiscard]] static bool Send(const int client, flatbuffers::FlatBufferBuilder &fbb,
                                 const link::ExecutionEventMessage type, const flatbuffers::Offset<void> message,
                                 const std::size_t packet_size, const std::stop_token stop,
                                 const int wake_fd = -1) {
    link::FinishExecutionEventFrameBuffer(fbb, link::CreateExecutionEventFrame(fbb, type, message));
    return SendBytes(client, {reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize()}, packet_size,
                     stop, wake_fd);
  }

  /// One message as its marked packets: with a deadline, or (a role session,
  /// `wake_fd` >= 0) without one, ended by the peer's close or the wake.
  [[nodiscard]] static bool SendBytes(const int client, const std::string_view bytes, const std::size_t packet_size,
                                      const std::stop_token stop, const int wake_fd = -1) noexcept {
    if (bytes.empty() || bytes.size() > kMaximumMessageBytes)
      return false;
    return private_stream::ForEachPacket(bytes, packet_size, [&](const char marker, const std::string_view part) {
      return wake_fd >= 0 ? private_stream::SendMarkedPacketUntilWake(client, marker, part, wake_fd)
                          : private_stream::SendMarkedPacket(client, marker, part, kSendDeadline, stop);
    });
  }

  ExecutionEventStreamSource source_;
  std::string application_start_id_;
  std::filesystem::path manager_run_root_;
  core::ExecutionEventChangeSignal &signal_;
  std::atomic<bool> sealed_{false};
  std::atomic<std::uint64_t> tail_{0U};
  /// The final-send accounting; memory only.
  std::mutex final_mutex_;
  std::condition_variable final_changed_;
  std::size_t pending_roles_{0U};
  bool headless_final_sent_{false};
  std::uint64_t committed_{0U};
};

}  // namespace manyforge::roboplan_backend::host_detail
