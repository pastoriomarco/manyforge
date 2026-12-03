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
// Thread `mf_records`: waits on its condition for a subscription to make,
// then on the engine's next message. Its lock is a leaf lock for memory only
// (the requested epoch, the subscription to close); no lock across a read.

#include "manyforge_headless/event_historian.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/history_records.hpp"
#include "manyforge_headless/program_link.hpp"

#include <manyforge_content_identity/canonical_value.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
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
    for (;;) {
      std::optional<std::string> message;
      try {
        // A day bounds one wait call, not the subscription: it loops.
        message = subscription.Next(std::chrono::hours(24));
      } catch (const std::exception &) {
        return;  // The engine ended the subscription (or Close).
      }
      if (!message.has_value()) continue;
      try {
        const auto frame = content_identity::parse_canonical_json(
            *message, content_identity::CanonicalJsonParseLimits{
                          gateway::kMaximumProgramRecordMessageBytes,
                          content_identity::kMaximumCanonicalJsonDepth,
                          content_identity::kMaximumCanonicalJsonNodes});
        const auto *schema = frame.find_object_member("schema_version");
        const auto *record = frame.find_object_member("record");
        if (schema == nullptr || !schema->is_string() ||
            schema->as_string() != gateway::kProgramRecordsStreamApiVersion ||
            record == nullptr) {
          historian_.ReportDeliveryFailure("program_records_frame_invalid",
                                           "a P4 frame is not the v1 shape");
          continue;
        }
        for (auto &event : ProgramRecordEvents(
                 *record, application_start_id_, MonotonicNs(), WallText(),
                 [this](const std::string &code, const std::string &text) {
                   historian_.ReportDeliveryFailure(code, text);
                 }))
          static_cast<void>(historian_.TryEnqueue(std::move(event)));
      } catch (const std::exception &error) {
        historian_.ReportDeliveryFailure("program_records_frame_invalid", error.what());
      }
    }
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
