#pragma once

// The Manager's reader of the Program engine's records socket P4 (industrial
// execution S1.10b; contract §1 P4, O13, O24; program_link.hpp P4): each
// record (a node-attempt batch, a forensic capture, a Program Reset outcome)
// is made into History events by the one C++ builders (history_records.hpp)
// and handed to the Manager's historian queue in arrival order, in memory.
//
// Started by an event, never a timer: the Manager's supervision of the engine
// calls Ready(epoch) each time its liveness exchange answers; the reader
// subscribes when it holds no subscription for that epoch, so a new engine
// start (another epoch) or an ended subscription is subscribed again at the
// next answer.
//
// Wire (OD-470 (p), (j)): p4.fbs `P4Frame` ("MFP4"). Each side's first
// message is its Hello; the engine's must be the Program engine's of this
// schema version, else the Manager reports it, sends its error frame and the
// subscription ends. Then each message is verified and its record's kind is
// its union type (no JSON dispatch).
//
// Thread `mf_records`: waits on its condition for a subscription to make,
// then on the engine's next message. Its lock is a leaf lock for memory only
// (the requested epoch, the subscription to close); no lock across a read.

#include "manager_link_error_internal.hpp"
#include "manyforge_headless/event_historian.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/history_records.hpp"
#include "manyforge_headless/program_link.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/link_error_encode.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p4_encode.generated.hpp>

#include <flatbuffers/flatbuffers.h>

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace manyforge::headless::detail {

class ProgramRecordsReader final {
 public:
  ProgramRecordsReader(std::filesystem::path run_root,
                       const std::chrono::milliseconds connect_limit,
                       std::string application_start_id,
                       AsyncEventHistorian &historian)
      : engine_(std::move(run_root), connect_limit,
                gateway::kProgramCommandSocketName,
                gateway::kProgramRecordsSocketName),
        application_start_id_(std::move(application_start_id)),
        historian_(historian) {}

  ~ProgramRecordsReader() { Close(); }
  ProgramRecordsReader(const ProgramRecordsReader &) = delete;
  ProgramRecordsReader &operator=(const ProgramRecordsReader &) = delete;

  void Start() {
    reader_ = std::jthread([this](const std::stop_token stop) { Run(stop); });
  }

  /// The engine of `epoch` answers (any thread; memory only).
  void Ready(std::string epoch) {
    {
      const std::lock_guard lock(mutex_);
      if (closed_ || epoch == subscribed_epoch_) return;
      requested_epoch_ = std::move(epoch);
    }
    ready_.notify_one();
  }

  void Close() noexcept {
    {
      const std::lock_guard lock(mutex_);
      if (closed_) return;
      closed_ = true;
      if (subscription_ != nullptr) subscription_->Close();
    }
    ready_.notify_one();
    if (reader_.joinable()) reader_.join();
  }

 private:
  void Run(const std::stop_token &stop) noexcept {
    for (;;) {
      std::string epoch;
      {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [this] { return closed_ || requested_epoch_.has_value(); });
        if (closed_ || stop.stop_requested()) return;
        epoch = std::move(*requested_epoch_);
        requested_epoch_.reset();
      }
      std::unique_ptr<gateway::ProgramRunnerLink::Subscription> subscription;
      try {
        subscription = engine_.SubscribeStatus();
      } catch (const std::exception &) {
        continue;  // Not served yet: the next answer of the engine asks again.
      }
      {
        const std::lock_guard lock(mutex_);
        if (closed_) return;
        subscription_ = subscription.get();
        subscribed_epoch_ = epoch;
      }
      Follow(*subscription);
      const std::lock_guard lock(mutex_);
      subscription_ = nullptr;
      subscribed_epoch_.clear();  // Subscribed again at the engine's next answer.
    }
  }

  void Follow(gateway::ProgramRunnerLink::Subscription &subscription) noexcept {
    // OD-470 (j): the first message each way is a Hello.
    link::HelloIn hello;
    hello.role = link::Role::manager;
    hello.application_start_id = application_start_id_;
    hello.schema_version = link::catalog::kP4FrameSchemaVersion;
    static_cast<void>(subscription.Send(EncodeMessage(link::P4Message::hello, &hello)));
    bool greeted = false;
    for (;;) {
      std::optional<std::string> message;
      try {
        // A day bounds one wait call, not the subscription: it loops.
        message = subscription.Next(std::chrono::hours(24));
      } catch (const std::exception &) {
        return;  // The engine ended the subscription (or Close).
      }
      if (!message.has_value()) continue;
      const link::P4Frame *frame = Verified(*message);
      if (frame == nullptr) {
        historian_.ReportDeliveryFailure(FrameError(link::ErrorReason::frame_not_verified));
        continue;
      }
      if (const link::ErrorFrame *ended = frame->message_as_error()) {
        // The engine ends the subscription after it (a second subscriber,
        // the Manager's Hello of another schema version): the peer's own
        // typed error is the cause of the loss.
        auto error = FrameError(link::ErrorReason::peer_error_frame);
        core::SetCause(error, Unpacked(*ended->error()));
        historian_.ReportDeliveryFailure(std::move(error));
        return;
      }
      if (!greeted) {
        const link::Hello *hello = frame->message_as_hello();
        if (hello == nullptr || hello->role() != link::Role::program_runner) {
          Refuse(subscription, FrameError(link::ErrorReason::first_frame_not_hello));
          return;
        }
        if (hello->schema_version() != link::catalog::kP4FrameSchemaVersion) {
          // OD-470 (j), (v).
          link::ErrorDetailsLinkVersionT details;
          details.link = "P4";
          details.expected_version = link::catalog::kP4FrameSchemaVersion;
          details.received_version = hello->schema_version();
          auto error = core::MakeError(core::error_codes::kLinkSchemaVersionMismatch,
                                       std::move(details));
          error.producer = std::string(kRecordsProducer);
          Refuse(subscription, std::move(error));
          return;
        }
        greeted = true;
        continue;
      }
      const link::P4RecordFrame *record = frame->message_as_record();
      if (record == nullptr) {
        historian_.ReportDeliveryFailure(FrameError(link::ErrorReason::record_frame_invalid));
        continue;
      }
      try {
        for (auto &event : ProgramRecordEvents(
                 *record, application_start_id_, MonotonicNs(), WallText(),
                 [this](const std::string &code, [[maybe_unused]] const std::string &text) {
                   // The builders' own text is a diagnostic, not the error's
                   // (OD-516 (3.2)): the record's failure is its code.
                   historian_.ReportDeliveryFailure(ErrorOf(code, std::nullopt, kRecordsProducer));
                 }))
          static_cast<void>(historian_.TryEnqueue(WithErrorReference(std::move(event))));
      } catch (const std::exception &error) {
        historian_.ReportDeliveryFailure(core::CauseOf(error, kFrameInvalid, kRecordsProducer));
      }
    }
  }

  static constexpr std::string_view kFrameInvalid =
      manyforge::core::error_codes::kProgramRecordsFrameInvalid;
  /// The Manager daemon's producer of the records link's own errors.
  static constexpr std::string_view kRecordsProducer = "component_manager";

  /// The records link's own failure of `reason`: `program_records_frame_invalid`
  /// (its code carries the check's typed problem).
  [[nodiscard]] static LinkError FrameError(const link::ErrorReason reason) {
    return ErrorOf(kFrameInvalid, reason, kRecordsProducer);
  }

  /// The verified frame, else null (p4.fbs, the root's generated options).
  static const link::P4Frame *Verified(const std::string &message) noexcept {
    const auto *data = reinterpret_cast<const std::uint8_t *>(message.data());
    flatbuffers::Verifier::Options options;
    options.max_depth = link::catalog::kP4FrameVerifierMaxDepth;
    options.max_tables = link::catalog::kP4FrameVerifierMaxTables;
    flatbuffers::Verifier verifier(data, message.size(), options);
    return link::VerifyP4FrameBuffer(verifier) ? link::GetP4Frame(data) : nullptr;
  }

  /// One cold message of P4's Manager side (its Hello, its error frame).
  /// P4 declares no answer bound (p4.fbs P4Frame): the encoder takes the
  /// link's one bound, far above either message.
  static std::string EncodeMessage(const link::P4Message type, const void *value) {
    link::Encoder encoder(link::catalog::kP4FrameRequestBytes,
                          link::catalog::kP4FrameRequestOffsets, false);
    link::P4FrameIn root;
    root.message = {type, value};
    encoder.Begin();
    const auto bytes = encoder.Finish(link::Encode(encoder, root), link::P4FrameIdentifier());
    return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  }

  /// An unsigned 64-bit member as the schema's canonical writer gives it: a
  /// number up to 2^53, decimal text above.
  [[nodiscard]] static std::optional<std::uint64_t> UnsignedOf(const manyforge::content_identity::CanonicalValue *value) {
    if (value == nullptr) return std::nullopt;
    if (value->is_number()) {
      const double number = value->as_number();
      if (number < 0.0) return std::nullopt;
      return static_cast<std::uint64_t>(number);
    }
    if (!value->is_string()) return std::nullopt;
    const std::string &text = value->as_string();
    std::uint64_t out = 0U;
    const auto [end, status] = std::from_chars(text.data(), text.data() + text.size(), out);
    if (status != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return out;
  }

  /// OD-547 (2): a record that carries an error also carries the error's
  /// reference at its payload's top level (`error_reference`,
  /// core::ErrorReferenceText), so the Manager's History record of it is the
  /// error's whole record and History resolves the reference to it. The
  /// engine wrote the reference into the error (its `reference`).
  [[nodiscard]] static HistorianEvent WithErrorReference(HistorianEvent event) {
    if (!event.payload.is_object()) return event;
    const auto *error = event.payload.find_object_member("error");
    if (error == nullptr || !error->is_object()) return event;
    const auto *named = error->find_object_member("reference");
    if (named == nullptr || !named->is_object()) return event;
    const auto epoch = UnsignedOf(named->find_object_member("writer_epoch"));
    const auto sequence = UnsignedOf(named->find_object_member("sequence"));
    if (!epoch.has_value() || !sequence.has_value()) return event;
    core::ErrorReference reference;
    reference.writer_epoch = *epoch;
    reference.sequence = *sequence;
    auto members = std::move(event.payload).take_object();
    members.emplace_back("error_reference",
                         manyforge::content_identity::CanonicalValue(core::ErrorReferenceText(reference)));
    return MakeHistorianEvent(std::move(event.component), std::move(event.event_type),
                              std::move(event.severity), event.occurred_at_ns,
                              std::move(event.occurred_at_wall),
                              manyforge::content_identity::CanonicalValue(std::move(members)));
  }

  /// A defect of the engine's first frame: reported, then the Manager's
  /// error frame (the typed error whole) ends the subscription (OD-470 (j),
  /// (s)).
  void Refuse(gateway::ProgramRunnerLink::Subscription &subscription,
              const core::ErrorDTO &error) {
    historian_.ReportDeliveryFailure(error);
    link::Encoder encoder(link::catalog::kP4FrameRequestBytes,
                          link::catalog::kP4FrameRequestOffsets, false);
    encoder.Begin();
    link::LinkErrorIn in;
    in.built = core::LinkErrorOffset(encoder, error);
    link::ErrorFrameIn ended;
    ended.error = &in;
    link::P4FrameIn root;
    root.message = {link::P4Message::error, &ended};
    const auto bytes = encoder.Finish(link::Encode(encoder, root), link::P4FrameIdentifier());
    static_cast<void>(subscription.Send(std::string(
        reinterpret_cast<const char *>(bytes.data()), bytes.size())));
  }

  static std::int64_t MonotonicNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  /// UTC with nanoseconds and `Z`, as the Headless core stamps its records.
  static std::string WallText() {
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::time_point_cast<std::chrono::seconds>(now);
    const auto nanoseconds =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - seconds).count();
    const std::time_t raw = std::chrono::system_clock::to_time_t(seconds);
    std::tm value{};
    ::gmtime_r(&raw, &value);
    char text[64];
    std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d.%09lldZ",
                  value.tm_year + 1900, value.tm_mon + 1, value.tm_mday,
                  value.tm_hour, value.tm_min, value.tm_sec,
                  static_cast<long long>(nanoseconds));
    return text;
  }

  gateway::ProgramRunnerLink engine_;
  std::string application_start_id_;
  AsyncEventHistorian &historian_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::optional<std::string> requested_epoch_;
  std::string subscribed_epoch_;
  gateway::ProgramRunnerLink::Subscription *subscription_{};
  bool closed_{false};
  std::jthread reader_;
};

}  // namespace manyforge::headless::detail
