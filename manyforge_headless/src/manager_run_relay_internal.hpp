#pragma once

// The Manager's run path to the Program engine (industrial execution S1.10,
// OD-416; contract §1 links M1 and M2). The Manager is the only client of
// the engine's command socket P1 and status socket P2 and serves the same
// protocol to Headless:
//
// - ManagerRunRelay (M1, `manager-run.sock`, `mf_run_relay`): each request
//   Headless sends (run start, Resume, every other run command, operator
//   edit and run read; `program_command.v1`) is sent to P1 unchanged and its
//   reply returned unchanged. A run start (`start_run`) is first checked
//   against the Manager's own state (the applied selection, the engine's
//   node availability and their join, as Headless checked it before); a
//   refusal is answered with today's code and details, producer
//   kRunStartRefusalProducer. A P1 failure is answered as Headless's link
//   reported it (`program_runner_unavailable` with its `transport_error`).
//   Intake is the ProgramCommandServer (its bounds and its busy refusal);
//   each taken request runs on its own short worker thread, so no request
//   waits behind another one's engine exchange (E5) and the Manager keeps no
//   run state: it is not a work queue for run commands.
// - ManagerRunStatusRelay (M2, `manager-run-status.sock`, `mf_run_status`):
//   holds the one P2 subscription and publishes each frame's Program cycle
//   unchanged (bytes and event class) through a ProgramStatusPublisher, so
//   Headless sees the stream it saw on P2 (first frame at once, newest wins,
//   `critical` kept, a withdraw ends subscriptions). It subscribes when a
//   subscriber or a reader asks for the state while none is held, as each
//   Headless subscription read the state before. The newest cycle is kept
//   for the Manager's run-readiness read.
//
// Stop never passes here (OD-416 D2): Headless sends it to the host.
// Threads: mf_run_relay (intake), one worker per request in progress (at
// most kMaximumRelayedRequests), mf_run_status; the publisher's acceptor and
// writers. Each lock is a leaf lock held for a memory copy only.

#include "engine_silence_internal.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/program_link.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_deployment/artifact_codec.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace manyforge::headless::detail {

/// The producer of the Manager's own run-start refusals (OD-416 Q-S3).
inline constexpr std::string_view kRunStartRefusalProducer = "manager";
/// Requests relayed at once (P1's own intake bound); one more is refused.
inline constexpr std::size_t kMaximumRelayedRequests =
    gateway::kMaximumQueuedProgramCommands;

/// A `program_command_response.v2` refusal.
[[nodiscard]] inline std::string ProgramCommandRefusal(
    const std::string_view code, const std::string_view message,
    content_identity::CanonicalValue::Object details,
    const std::string_view producer) {
  using Value = content_identity::CanonicalValue;
  return content_identity::canonical_json(Value(Value::Object{
      {"api_version",
       Value(std::string(gateway::kProgramCommandResponseApiVersion))},
      {"error", Value(Value::Object{
                    {"code", Value(std::string(code))},
                    {"details", Value(std::move(details))},
                    {"message", Value(std::string(message))},
                    {"producer", Value(std::string(producer))}})},
      {"ok", Value(false)}}));
}

/// The command a `program_command.v1` request names, or empty when it does
/// not read as one (the engine refuses it as it refused it before).
[[nodiscard]] inline std::string ProgramCommandName(const std::string_view bytes) {
  try {
    // Only a request that can name it is read.
    if (bytes.find("start_run") == std::string_view::npos) return {};
    const auto root = deployment::parse_strict_json_model_yaml(bytes).root();
    const auto *command = root.find_object_member("command");
    if (command != nullptr && command->is_string()) return command->as_string();
  } catch (const std::exception &) {
  }
  return {};
}

/// The command any `program_command.v1` request names, or empty (a silent
/// engine's gate reads every request, OD-418).
[[nodiscard]] inline std::string AnyProgramCommandName(const std::string_view bytes) {
  try {
    const auto root = deployment::parse_strict_json_model_yaml(bytes).root();
    const auto *command = root.find_object_member("command");
    if (command != nullptr && command->is_string()) return command->as_string();
  } catch (const std::exception &) {
  }
  return {};
}

/// True when a `program_command_response.v2` reply says `ok: true`.
[[nodiscard]] inline bool ProgramCommandAccepted(const std::string_view reply) {
  try {
    const auto root = deployment::parse_strict_json_model_yaml(reply).root();
    const auto *ok = root.find_object_member("ok");
    return ok != nullptr && ok->is_bool() && ok->as_bool();
  } catch (const std::exception &) {
  }
  return false;
}

class ManagerRunRelay final {
 public:
  /// Checks one run start (its whole request) before it is relayed; returns
  /// the refusal reply, or nullopt to relay it. May call the engine (its node
  /// availability) through `engine`. Called on a worker thread; it must
  /// serialize its own state.
  using StartCheck = std::function<std::optional<std::string>(
      std::string_view request, const gateway::ProgramRunnerLink &engine)>;

  /// `gate`: a silent engine's refusals (OD-418), or null.
  ManagerRunRelay(std::filesystem::path run_root,
                  const std::chrono::milliseconds connect_limit, StartCheck check,
                  RelayGate *gate = nullptr)
      : server_(run_root, gateway::kManagerRunSocketName),
        engine_(std::move(run_root), connect_limit),
        check_(std::move(check)), gate_(gate) {}

  ~ManagerRunRelay() { Close(); }
  ManagerRunRelay(const ManagerRunRelay &) = delete;
  ManagerRunRelay &operator=(const ManagerRunRelay &) = delete;

  /// Binds `manager-run.sock` and starts the intake thread.
  void Start() {
    server_.Start();
    intake_ = std::jthread([this](const std::stop_token stop) { Intake(stop); });
  }

  /// Stops the intake, closes every unanswered connection (its client sees
  /// the Program owner gone) and joins the workers. Idempotent.
  void Close() noexcept {
    if (closed_.exchange(true)) return;
    server_.Close();
    if (intake_.joinable()) {
      intake_.request_stop();
      intake_.join();
    }
    std::list<Worker> workers;
    {
      const std::lock_guard lock(mutex_);
      workers.swap(workers_);
    }
    // A worker in an engine exchange ends with the engine's answer or exit;
    // its reply is then dropped (the server is closed).
    workers.clear();
  }

 private:
  struct Worker {
    std::shared_ptr<std::atomic<bool>> done;
    std::jthread thread;
  };

  void Intake(const std::stop_token &stop) noexcept {
    while (!stop.stop_requested() && !closed_.load()) {
      // A day bounds one wait call, not the intake: it loops.
      auto request = server_.Next(std::chrono::hours(24));
      Reap();
      if (!request.has_value()) continue;
      try {
        bool busy = false;
        {
          const std::lock_guard lock(mutex_);
          busy = workers_.size() >= kMaximumRelayedRequests;
          if (!busy) {
            auto done = std::make_shared<std::atomic<bool>>(false);
            workers_.push_back(Worker{
                done,
                std::jthread([this, done, taken = std::move(*request)]() mutable {
                  Serve(std::move(taken));
                  done->store(true);
                })});
          }
        }
        if (busy)
          server_.Reply(request->token,
                        ProgramCommandRefusal(
                            "execution_control_ingress_busy",
                            "the Program runner's command intake is at its limit",
                            {}, "program_runner"));
      } catch (const std::exception &) {
        // Only a thread that cannot start: the request's connection closes
        // with the server, and its client sees the Program owner gone.
      }
    }
  }

  /// Joins the workers that ended.
  void Reap() {
    std::list<Worker> ended;
    {
      const std::lock_guard lock(mutex_);
      for (auto worker = workers_.begin(); worker != workers_.end();) {
        auto next = std::next(worker);
        if (worker->done->load()) ended.splice(ended.end(), workers_, worker);
        worker = next;
      }
    }
    ended.clear();  // Joins outside the lock.
  }

  void Serve(gateway::ProgramCommandServer::Request request) noexcept {
    std::string reply;
    try {
      std::string command;
      if (gate_ != nullptr) {
        command = AnyProgramCommandName(request.bytes);
        if (auto refusal = gate_->Refusal(command)) {
          server_.Reply(request.token, *refusal);
          return;
        }
      }
      if (ProgramCommandName(request.bytes) == "start_run") {
        if (auto refusal = check_(request.bytes, engine_)) {
          server_.Reply(request.token, *refusal);
          return;
        }
      }
      bool answered = false;
      try {
        reply = engine_.Call(request.bytes);
        answered = true;
      } catch (const gateway::GatewayError &error) {
        reply = ProgramCommandRefusal(error.code(), error.what(), error.details(),
                                      error.producer());
      }
      if (gate_ != nullptr && answered && command == "reset_cycle")
        gate_->Relayed(command, ProgramCommandAccepted(reply));
      server_.Reply(request.token, reply);
    } catch (const std::exception &) {
      // A reply that cannot be composed (memory only) or a token already
      // closed by Close: the client sees the Program owner gone.
    }
  }

  gateway::ProgramCommandServer server_;
  gateway::ProgramRunnerLink engine_;
  StartCheck check_;
  RelayGate *const gate_;
  std::atomic<bool> closed_{false};
  std::mutex mutex_;
  std::list<Worker> workers_;
  /// Declared last: it stops first.
  std::jthread intake_;
};

/// The Program cycle of one P2 frame, as published (bytes and class).
struct RelayedStatusFrame final {
  std::string program_cycle;
  bool critical{};
};

/// Splits one P2 message: a frame (its cycle text, unparsed, and class) or
/// nullopt for any other message (an error frame, or one that does not read).
[[nodiscard]] inline std::optional<RelayedStatusFrame>
SplitStatusFrame(const std::string_view message) {
  const std::string head = "{\"api_version\":\"" +
                           std::string(gateway::kProgramStatusStreamApiVersion) +
                           "\",\"frame\":{\"event_class\":\"";
  if (!message.starts_with(head)) return std::nullopt;
  auto rest = message.substr(head.size());
  bool critical = false;
  constexpr std::string_view kCritical = "critical\",\"program_cycle\":";
  constexpr std::string_view kProgress = "node_progress\",\"program_cycle\":";
  if (rest.starts_with(kCritical)) {
    critical = true;
    rest.remove_prefix(kCritical.size());
  } else if (rest.starts_with(kProgress)) {
    rest.remove_prefix(kProgress.size());
  } else {
    return std::nullopt;
  }
  // The frame's own members follow the cycle: the last occurrence is theirs.
  const std::string tail = ",\"schema_version\":\"" +
                           std::string(gateway::kProgramControlStateSchema) +
                           "\",\"server_sequence\":\"";
  const auto at = rest.rfind(tail);
  if (at == std::string_view::npos || at == 0U) return std::nullopt;
  const auto sequence = rest.substr(at + tail.size());
  constexpr std::string_view kEnd = "\"},\"type\":\"frame\"}";
  if (!sequence.ends_with(kEnd) || sequence.size() == kEnd.size()) return std::nullopt;
  for (const char digit : sequence.substr(0U, sequence.size() - kEnd.size()))
    if (digit < '0' || digit > '9') return std::nullopt;
  return RelayedStatusFrame{std::string(rest.substr(0U, at)), critical};
}

class ManagerRunStatusRelay final {
 public:
  /// The newest Program cycle the relay holds, for the run-readiness read.
  struct Newest final {
    /// Null while none is held.
    std::shared_ptr<const std::string> program_cycle;
    /// A frame was published since the relay started.
    bool ever_received{};
  };

  ManagerRunStatusRelay(std::filesystem::path run_root,
                        const std::chrono::milliseconds connect_limit)
      : publisher_(run_root, gateway::kManagerRunStatusSocketName),
        engine_(std::move(run_root), connect_limit) {}

  ~ManagerRunStatusRelay() { Close(); }
  ManagerRunStatusRelay(const ManagerRunStatusRelay &) = delete;
  ManagerRunStatusRelay &operator=(const ManagerRunStatusRelay &) = delete;

  /// Binds `manager-run-status.sock` and starts the relay thread. Until the
  /// first subscription the state is withdrawn, so the first subscriber
  /// asks for a read.
  void Start() {
    publisher_.Withdraw("program_runner_unavailable",
                        "the Program status has not been read yet");
    publisher_.Start();
    relay_ = std::jthread([this](const std::stop_token stop) { Run(stop); });
  }

  void Close() noexcept {
    if (closed_.exchange(true)) return;
    {
      const std::lock_guard lock(mutex_);
      if (subscription_ != nullptr) subscription_->Close();
    }
    publisher_.Close();
    if (relay_.joinable()) {
      relay_.request_stop();
      relay_.join();
    }
  }

  [[nodiscard]] Newest Load() const {
    const std::lock_guard lock(mutex_);
    return {newest_, ever_received_};
  }

  /// Asks for a read of the state when none is held (any thread).
  void RequestRead() { publisher_.RequestRead(); }

 private:
  void Withdraw(const std::string &code, const std::string &message) {
    {
      const std::lock_guard lock(mutex_);
      newest_.reset();
    }
    publisher_.Withdraw(code, message);
  }

  void Run(const std::stop_token &stop) noexcept {
    try {
      while (!stop.stop_requested() && publisher_.WaitReadRequest(std::nullopt)) {
        std::unique_ptr<gateway::ProgramRunnerLink::Subscription> subscription;
        try {
          subscription = engine_.SubscribeStatus();
        } catch (const gateway::GatewayError &error) {
          Withdraw(error.code(), error.what());
          continue;
        }
        {
          const std::lock_guard lock(mutex_);
          if (closed_.load()) return;
          subscription_ = subscription.get();
        }
        Follow(*subscription);
        const std::lock_guard lock(mutex_);
        subscription_ = nullptr;
      }
    } catch (const std::exception &) {
      // Memory only: the subscribers see the state withdrawn at Close.
    }
  }

  /// Relays every message of one subscription until it ends.
  void Follow(gateway::ProgramRunnerLink::Subscription &subscription) {
    for (;;) {
      std::optional<std::string> message;
      try {
        // A day bounds one wait call, not the subscription: it loops.
        message = subscription.Next(std::chrono::hours(24));
      } catch (const gateway::GatewayError &error) {
        Withdraw(error.code(), error.what());
        return;
      }
      if (!message.has_value()) continue;
      if (auto frame = SplitStatusFrame(*message)) {
        auto cycle = std::make_shared<const std::string>(frame->program_cycle);
        {
          const std::lock_guard lock(mutex_);
          newest_ = cycle;
          ever_received_ = true;
        }
        publisher_.Publish(std::move(frame->program_cycle), frame->critical);
        continue;
      }
      // An error frame ends the engine's subscription with its code.
      std::string code = "program_runner_response_invalid";
      std::string text = "Program runner returned an invalid response";
      try {
        const auto root = deployment::parse_strict_json_model_yaml(*message).root();
        const auto *error = root.find_object_member("error");
        const auto *type = root.find_object_member("type");
        if (type != nullptr && type->is_string() && type->as_string() == "error" &&
            error != nullptr && error->is_object()) {
          const auto *error_code = error->find_object_member("code");
          const auto *error_message = error->find_object_member("message");
          if (error_code != nullptr && error_code->is_string() &&
              !error_code->as_string().empty()) {
            code = error_code->as_string();
            text = error_message != nullptr && error_message->is_string()
                       ? error_message->as_string()
                       : std::string();
          }
        }
      } catch (const std::exception &) {
      }
      Withdraw(code, text);
      return;
    }
  }

  gateway::ProgramStatusPublisher publisher_;
  gateway::ProgramRunnerLink engine_;
  std::atomic<bool> closed_{false};
  mutable std::mutex mutex_;
  gateway::ProgramRunnerLink::Subscription *subscription_{};
  std::shared_ptr<const std::string> newest_;
  bool ever_received_{false};
  /// Declared last: it stops first.
  std::jthread relay_;
};

}  // namespace manyforge::headless::detail
