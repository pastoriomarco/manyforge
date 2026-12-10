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

#include "manyforge_headless/event_historian.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/history_records.hpp"
#include "manyforge_headless/program_link.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p4_encode.generated.hpp>

#include <flatbuffers/flatbuffers.h>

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
        historian_.ReportDeliveryFailure(std::string(kFrameInvalid), "a P4 frame does not verify");
        continue;
      }
      if (const link::ErrorFrame *ended = frame->message_as_error()) {
        // The engine ends the subscription after it (a second subscriber,
        // the Manager's Hello of another schema version).
        historian_.ReportDeliveryFailure(
            std::string(kFrameInvalid),
            "the Program engine ended the records subscription: " + ended->error()->code()->str());
        return;
      }
      if (!greeted) {
        const link::Hello *hello = frame->message_as_hello();
        if (hello == nullptr || hello->role() != link::Role::program_runner) {
          Refuse(subscription, kFrameInvalid, "the first P4 frame is not the Program engine's hello");
          return;
        }
        if (hello->schema_version() != link::catalog::kP4FrameSchemaVersion) {
          // OD-470 (j), (v).
          Refuse(subscription, manyforge::core::error_codes::kLinkSchemaVersionMismatch,
                 "the Manager reads P4 schema version " +
                     std::to_string(link::catalog::kP4FrameSchemaVersion) +
                     ", the Program engine sends version " + std::to_string(hello->schema_version()));
          return;
        }
        greeted = true;
        continue;
      }
      const link::P4RecordFrame *record = frame->message_as_record();
      if (record == nullptr) {
        historian_.ReportDeliveryFailure(std::string(kFrameInvalid),
                                         "a P4 frame after the hello is not a record");
        continue;
      }
      try {
        for (auto &event : ProgramRecordEvents(
                 *record, application_start_id_, MonotonicNs(), WallText(),
                 [this](const std::string &code, const std::string &text) {
                   historian_.ReportDeliveryFailure(code, text);
                 }))
          static_cast<void>(historian_.TryEnqueue(std::move(event)));
      } catch (const std::exception &error) {
        historian_.ReportDeliveryFailure(std::string(kFrameInvalid), error.what());
      }
    }
  }

  static constexpr std::string_view kFrameInvalid =
      manyforge::core::error_codes::kProgramRecordsFrameInvalid;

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

  /// A defect of the engine's first frame: reported, then the Manager's
  /// error frame ends the subscription (OD-470 (j), (s)).
  void Refuse(gateway::ProgramRunnerLink::Subscription &subscription,
              const std::string_view code, const std::string &message) {
    historian_.ReportDeliveryFailure(std::string(code), message);
    // Neither code has a details shape of its own: the fallback arm, empty.
    link::HistErrorDetailsFallbackIn none;
    link::LinkErrorIn error;
    error.code = code;
    error.message = message;
    error.details = {link::HistErrorDetails::fallback, &none};
    error.producer = "component_manager";
    link::ErrorFrameIn ended;
    ended.error = &error;
    static_cast<void>(subscription.Send(EncodeMessage(link::P4Message::error, &ended)));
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
