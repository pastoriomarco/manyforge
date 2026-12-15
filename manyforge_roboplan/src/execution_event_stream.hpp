#pragma once

// Event subscription stream of the execution host.
//
// One private SEQPACKET socket (`execution-events.sock` in the run root), one
// subscription per connection, one writer thread per subscriber. Each writer
// reads the operation journal from its own cursor, so the journal itself is
// the subscriber's bounded queue (one page in memory; no in-memory queue,
// maintainer-approved): a slow subscriber only lags, never loses an event, and
// never holds a lock while it sends. Command, Stop and control lanes share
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
//   error     {error}                the subscription ends (C21).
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
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/sqlite_operation_journal.hpp>
#include <manyforge_link_schema/execution_events_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/history_record.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <flatbuffers/flatbuffers.h>

#include <pthread.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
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
  /// A subscriber that accepts no packet for this long is dropped (it
  /// reconnects with its cursor).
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
  /// host's hello. `manager_run_root`: where a failure's whole text is kept
  /// in History (HostHistoryRecord); empty without a Manager.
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
      flatbuffers::FlatBufferBuilder fbb(512U);
      const auto bytes = ErrorFrame(fbb, core::MakeError("execution_event_subscribers_full"));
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
      bool headless = false;
      const auto after = Open(client, fbb, packet_size, stop, headless);
      if (!after)
        return;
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
                packet_size, stop))
        return;
      fbb.Clear();
      static_cast<void>(fbb.CreateVector(static_cast<const flatbuffers::Offset<link::OperationProgress> *>(nullptr), 0U));
      std::string sent_progress(Written(fbb));
      auto next_heartbeat = Clock::now() + kHeartbeatPeriod;
      while (!stop.stop_requested()) {
        const auto generation = signal_.Generation();
        // State first (OD-205 (b)): a slow journal-file read never delays
        // the Kernel's memory facts; no consumer orders rows before it.
        fbb.Clear();
        const auto state = source_.write_state(fbb);
        if (Written(fbb) != sent_state) {
          sent_state.assign(Written(fbb));
          if (!Send(client, fbb, link::ExecutionEventMessage::state,
                    link::CreateExecutionEventStateFrame(fbb, state).Union(), packet_size, stop))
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
                      link::CreateExecutionEventRowFrame(fbb, row).Union(), packet_size, stop))
              return;
            cursor = event.sequence;
          }
          more = page.has_more;
          if (!more)
            break;
        }
        fbb.Clear();
        const auto progress = source_.write_progress(fbb);
        if (Written(fbb) != sent_progress) {
          sent_progress.assign(Written(fbb));
          if (!Send(client, fbb, link::ExecutionEventMessage::progress,
                    link::CreateExecutionEventProgressFrame(fbb, progress.rows).Union(), packet_size, stop))
            return;
        }
        if (Clock::now() >= next_heartbeat) {
          fbb.Clear();
          if (!Send(client, fbb, link::ExecutionEventMessage::heartbeat,
                    link::CreateExecutionEventHeartbeatFrame(fbb, cursor).Union(), packet_size, stop))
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
            const auto error = ErrorFrame(fbb, core::MakeError(
                "execution_event_subscription_invalid", core::ErrorReason::subscribe_request_malformed));
            static_cast<void>(private_stream::SendPacket(
                client, private_stream::kLastPacket, error, MSG_DONTWAIT | MSG_NOSIGNAL));
            return;
          }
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
      // C19, OD-491, OD-501 (3): the frame carries the text cut at its schema
      // capacity and marked `truncated`; a cut text is kept whole in the
      // host's one History record of it, whose id the frame carries. The
      // record is sent after the frame (never waited for on the failing
      // path); without History (no id) the whole text goes to the host's
      // diagnostic log instead.
      constexpr std::string_view kCode = "execution_event_stream_failed";
      auto failed = core::MakeError(kCode, core::ErrorReason::read_failed);
      failed.producer = std::string(kProducer);
      std::optional<HostHistoryRecord> kept;
      if (dynamic_cast<const core::TypedError *>(&error) != nullptr ||
          dynamic_cast<const core::ProblemError *>(&error) != nullptr) {
        // A ManyForge failure: its typed error is the cause.
        core::SetCause(failed, core::CauseOf(error, kCode, kProducer));
      } else {
        // A library's text: outside text, cut at its capacity and marked; a
        // cut text is kept whole in the host's one History record of it,
        // whose id the frame carries (OD-501 (3)).
        const std::string_view text = error.what();
        core::SetExternalText(failed, text);
        if (failed.external_text->cut) {
          // The whole text is kept in the stream's one History record, whose
          // id the frame carries (OD-491, OD-501 (3), OD-547 (1));
          // HostHistoryRecord fits it to History's record ceiling.
          core::ErrorDTO kept_error = failed;
          kept_error.external_text->text = std::string(text);
          kept_error.external_text->cut = false;
          kept.emplace(manager_run_root_, kCode, kProducer, std::move(kept_error));
          if (!kept->event_id().empty()) failed.external_text->history_event_id = std::string(kept->event_id());
        }
        // Without a History id the whole outside text goes to the log.
        if (failed.external_text->history_event_id.empty()) {
          core::LogLine(core::LogSeverity::kError, std::string(text), kCode);
        }
      }
      core::LogLine(core::LogSeverity::kError, core::ErrorJson(failed), kCode);
      SendError(client, fbb, std::move(failed), packet_size, stop);
      if (kept) kept->Write(kSendDeadline);
    } catch (...) {
      auto failed = core::MakeError("execution_event_stream_failed", core::ErrorReason::read_failed);
      SendError(client, fbb, std::move(failed), packet_size, stop);
    }
  }

private:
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
                                                  bool &headless) {
    const auto deadline = Clock::now() + kSubscribeDeadline;
    std::string request;
    request.reserve(kMaximumRequestBytes);
    const auto *hello = Read(client, request, deadline);
    const auto *client_hello = hello != nullptr ? hello->message_as_hello() : nullptr;
    if (client_hello == nullptr) {
      SendError(client, fbb,
                core::MakeError("execution_event_subscription_invalid",
                                core::ErrorReason::subscription_hello_missing),
                packet_size, stop);
      return std::nullopt;
    }
    if (client_hello->schema_version() != link::catalog::kExecutionEventFrameSchemaVersion) {
      link::ErrorDetailsLinkVersionT versions;
      versions.expected_version = link::catalog::kExecutionEventFrameSchemaVersion;
      versions.received_version = client_hello->schema_version();
      SendError(client, fbb, core::MakeError("link_schema_version_mismatch", std::move(versions)),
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
    headless = client_hello->role() == link::Role::headless &&
               client_hello->application_start_id()->string_view() == application_start_id_;
    const auto *frame = Read(client, request, deadline);
    const auto *subscribe = frame != nullptr ? frame->message_as_subscribe() : nullptr;
    if (subscribe == nullptr) {
      SendError(client, fbb,
                core::MakeError("execution_event_subscription_invalid",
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

  /// The finished error frame (the typed LinkError whole, producer the
  /// host's) in `fbb` (cleared first: a failed write may have left it
  /// mid-table).
  [[nodiscard]] static std::string_view ErrorFrame(flatbuffers::FlatBufferBuilder &fbb, core::ErrorDTO error) {
    fbb.Clear();
    if (error.producer.empty()) error.producer = std::string(kProducer);
    const auto packed = link::LinkError::Pack(fbb, &error);
    link::FinishExecutionEventFrameBuffer(
        fbb, link::CreateExecutionEventFrame(fbb, link::ExecutionEventMessage::error,
                                             link::CreateErrorFrame(fbb, packed).Union()));
    return {reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize()};
  }

  static void SendError(const int client, flatbuffers::FlatBufferBuilder &fbb, core::ErrorDTO error,
                        const std::size_t packet_size, const std::stop_token stop) noexcept {
    try {
      static_cast<void>(SendBytes(client, ErrorFrame(fbb, std::move(error)), packet_size, stop));
    } catch (...) {
      // Allocation only; the subscription ends either way.
    }
  }

  /// Finishes `message` as the frame in `fbb` and sends it, or returns
  /// false: the subscriber is gone, too slow or stopping, or the frame is
  /// over kMaximumMessageBytes (that subscription ends).
  [[nodiscard]] static bool Send(const int client, flatbuffers::FlatBufferBuilder &fbb,
                                 const link::ExecutionEventMessage type, const flatbuffers::Offset<void> message,
                                 const std::size_t packet_size, const std::stop_token stop) {
    link::FinishExecutionEventFrameBuffer(fbb, link::CreateExecutionEventFrame(fbb, type, message));
    return SendBytes(client, {reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize()}, packet_size,
                     stop);
  }

  /// One message as its marked packets.
  [[nodiscard]] static bool SendBytes(const int client, const std::string_view bytes, const std::size_t packet_size,
                                      const std::stop_token stop) noexcept {
    if (bytes.empty() || bytes.size() > kMaximumMessageBytes)
      return false;
    return private_stream::ForEachPacket(bytes, packet_size, [&](const char marker, const std::string_view part) {
      return private_stream::SendMarkedPacket(client, marker, part, kSendDeadline, stop);
    });
  }

  ExecutionEventStreamSource source_;
  std::string application_start_id_;
  std::filesystem::path manager_run_root_;
  core::ExecutionEventChangeSignal &signal_;
};

}  // namespace manyforge::roboplan_backend::host_detail
