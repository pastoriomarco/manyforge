#include <manyforge_roboplan/container_starter_client.hpp>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_roboplan/controller_launch_process.hpp>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>

namespace manyforge::roboplan_backend {
namespace {

using content_identity::CanonicalValue;

/// The longest line the starter writes (an `exited` event: at most 4,000
/// characters of output tail plus its envelope); a longer one ends the
/// connection (C3).
constexpr std::size_t kMaxLineBytes = 64U * 1024U;
constexpr std::uint64_t kFirstRequest = 1U;
constexpr std::uint64_t kStopRequest = 2U;

std::string Text(const CanonicalValue &message, const std::string_view name) {
  const auto *member = message.find_object_member(name);
  return member != nullptr && member->is_string() ? member->as_string() : std::string();
}

std::optional<double> Number(const CanonicalValue &message, const std::string_view name) {
  const auto *member = message.find_object_member(name);
  if (member == nullptr || !member->is_number()) return std::nullopt;
  return member->as_number();
}

bool Flag(const CanonicalValue &message, const std::string_view name) {
  const auto *member = message.find_object_member(name);
  return member != nullptr && member->is_bool() && member->as_bool();
}

/// The message's `error {code, detail}` as a typed error.
ContainerStarterError ErrorOf(const CanonicalValue &message, std::string fallback_detail) {
  const auto *error = message.find_object_member("error");
  if (error == nullptr || !error->is_object())
    return ContainerStarterError("starter_docker_failed", std::move(fallback_detail));
  auto code = Text(*error, "code");
  return ContainerStarterError(code.empty() ? std::string("starter_docker_failed") : std::move(code),
                               Text(*error, "detail"),
                               LaunchOutputTailDetail(Text(message, "output_tail"), link::kExternalTextBytes));
}

core::Result<void> StopFailure(const std::string &vendor_code, const std::string_view detail = {}) {
  link::ErrorDetailsComponentFaultT details;
  details.vendor_code = vendor_code;
  auto error = core::MakeError("component_process_stop_failed", std::move(details));
  if (!detail.empty()) {
    const auto kept = link::CutToCeiling(detail, link::kExternalTextBytes);
    error.external_text = std::make_unique<core::ExternalText>();
    error.external_text->text = kept.text;
    error.external_text->cut = kept.cut;
  }
  return core::Result<void>::Err(std::move(error));
}

/// Whether `message` is the response to request `id`.
bool IsResponse(const CanonicalValue &message, const std::uint64_t id) {
  const auto value = Number(message, "id");
  return message.find_object_member("outcome") != nullptr && value &&
         *value == static_cast<double>(id);
}

CanonicalValue RequestValue(const std::uint64_t id, const std::string_view action,
                            const ContainerRequest &request,
                            CanonicalValue::Object values) {
  return CanonicalValue(CanonicalValue::Object{
      {"action", CanonicalValue(std::string(action))},
      {"component_id", CanonicalValue(request.component_id)},
      {"container", request.container.row},
      {"id", CanonicalValue(static_cast<double>(id))},
      {"v", CanonicalValue(1.0)},
      {"values", CanonicalValue(std::move(values))}});
}

/// One connection to the starter: its socket and a reader thread that hands
/// every received line to `on_message`, and the connection's end once to
/// `on_end`. Both run on the reader thread and do memory-only work (they
/// never reach back into the connection). Requests are sent from one thread
/// at a time (the component's action thread).
class Connection final {
 public:
  using OnMessage = std::function<void(const CanonicalValue &)>;
  using OnEnd = std::function<void()>;

  static std::unique_ptr<Connection> Open(const std::string &path, OnMessage on_message,
                                          OnEnd on_end) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(address.sun_path))
      throw ContainerStarterError("starter_unreachable", "the starter socket path is too long");
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw ContainerStarterError("starter_unreachable", std::strerror(errno));
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
      const std::string reason = std::strerror(errno);
      ::close(fd);
      throw ContainerStarterError("starter_unreachable", path + ": " + reason);
    }
    return std::unique_ptr<Connection>(new Connection(fd, std::move(on_message), std::move(on_end)));
  }

  Connection(const Connection &) = delete;
  Connection &operator=(const Connection &) = delete;

  ~Connection() {
    // Ends the reader's recv; nothing is stopped in the starter (OD-344).
    ::shutdown(fd_, SHUT_RDWR);
    if (reader_.joinable()) reader_.join();
    ::close(fd_);
  }

  /// False when the connection is gone.
  [[nodiscard]] bool Send(const CanonicalValue &request) {
    const auto line = content_identity::canonical_json(request) + "\n";
    std::size_t sent = 0U;
    while (sent < line.size()) {
      const auto written = ::send(fd_, line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
      if (written < 0 && errno == EINTR) continue;
      if (written <= 0) return false;
      sent += static_cast<std::size_t>(written);
    }
    return true;
  }

 private:
  Connection(const int fd, OnMessage on_message, OnEnd on_end)
      : fd_(fd), on_message_(std::move(on_message)), on_end_(std::move(on_end)) {
    reader_ = std::thread([this] { Read(); });
  }

  void Read() {
    std::string pending;
    char chunk[4096];
    content_identity::CanonicalJsonParseLimits limits;
    limits.maximum_bytes = kMaxLineBytes;
    for (;;) {
      const auto received = ::recv(fd_, chunk, sizeof(chunk), 0);
      if (received < 0 && errno == EINTR) continue;
      if (received <= 0) break;
      pending.append(chunk, static_cast<std::size_t>(received));
      bool broken = false;
      for (auto end = pending.find('\n'); end != std::string::npos; end = pending.find('\n')) {
        try {
          const auto message =
              content_identity::parse_canonical_json(std::string_view(pending).substr(0, end), limits);
          pending.erase(0, end + 1U);
          if (message.is_object()) on_message_(message);
        } catch (const std::exception &) {
          broken = true;  // not the starter's protocol: the connection ends
          break;
        }
      }
      if (broken || pending.size() > kMaxLineBytes) break;
    }
    on_end_();
  }

  int fd_;
  OnMessage on_message_;
  OnEnd on_end_;
  std::thread reader_;
};

/// A started container's observations; its mutex guards the members only.
struct ContainerObservation final {
  std::mutex mutex;
  std::condition_variable_any changed;
  HandEyeProgress handeye;
  std::string container_id;
  std::optional<ContainerStarterError> start_failed;
  std::optional<std::string> exit_reason;
  std::string output_tail;
  /// The starter could not remove the exited container (its typed code).
  std::optional<std::string> exit_vendor_code;
  bool stop_completed{};
  std::optional<ContainerStarterError> stop_failed;
  bool ended{};
  /// IComponentProcess::watch_exit: woken once by the exit or the
  /// connection's end (the dropped ones pruned at each watch).
  std::vector<std::weak_ptr<const std::function<void()>>> exit_watchers;
};

/// Wakes the exit watchers, outside the observation's lock.
void WakeExitWatchers(ContainerObservation &observation) {
  std::vector<std::weak_ptr<const std::function<void()>>> watchers;
  {
    const std::lock_guard lock(observation.mutex);
    watchers.swap(observation.exit_watchers);
  }
  for (const auto &watcher : watchers)
    if (const auto on_exit = watcher.lock()) (*on_exit)();
  core::NotifyComponentChange();
}

void Observe(ContainerObservation &observation, const CanonicalValue &message) {
  bool exited = false;
  bool progress = false;
  {
    const std::lock_guard lock(observation.mutex);
    const auto event = Text(message, "event");
    if (IsResponse(message, kFirstRequest) && Text(message, "outcome") == "failed") {
      observation.start_failed = ErrorOf(message, "the starter refused the start");
    } else if (IsResponse(message, kStopRequest) && Text(message, "outcome") == "failed") {
      observation.stop_failed = ErrorOf(message, {});
    } else if (event == "started") {
      auto id = Text(message, "container_id");
      if (id.size() == 64U && std::all_of(id.begin(), id.end(), [](const char byte) {
            return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
          }))
        observation.container_id = std::move(id);
      else
        observation.start_failed = ContainerStarterError("starter_connection_lost", {});
    } else if (event == "handeye_ready") {
      const auto port = Number(message, "service_port");
      if (port && *port >= 1 && *port <= 65535 && std::floor(*port) == *port) {
        observation.handeye.port = static_cast<std::uint16_t>(*port);
        ++observation.handeye.revision;
        progress = true;
      } else {
        observation.start_failed = ContainerStarterError("starter_connection_lost",
                                                         "invalid hand-eye service port");
      }
    } else if (event == "handeye_status") {
      auto status = Text(message, "status");
      if (status != "capture" && status != "solving" && status != "done" &&
          status != "failed" && status != "idle")
        return;
      observation.handeye.status = std::move(status);
      ++observation.handeye.revision;
      progress = true;
    } else if (event == "start_failed") {
      observation.start_failed = ErrorOf(message, "the container did not start");
    } else if (event == "exited") {
      // A requested stop's exit is not the component's fault.
      if (!Flag(message, "requested")) {
        const auto code = Number(message, "exit_code");
        observation.exit_reason =
            code ? "the container exited with code " + std::to_string(static_cast<long long>(*code))
                 : std::string("the container exited");
        observation.output_tail = Text(message, "output_tail");
        // OD-653 (C): the starter removes the exited container; a failed
        // removal comes with the exit, typed.
        if (const auto *error = message.find_object_member("error"); error && error->is_object())
          if (auto code = Text(*error, "code"); !code.empty()) observation.exit_vendor_code = std::move(code);
        exited = true;
      }
    } else if (event == "stopped") {
      observation.stop_completed = true;
    } else if (event == "stop_failed") {
      observation.stop_failed = ErrorOf(message, {});
    } else {
      return;
    }
  }
  observation.changed.notify_all();
  if (progress) core::NotifyComponentChange();
  if (exited) WakeExitWatchers(observation);
}

std::unique_ptr<Connection> OpenContainerConnection(
    const std::string &socket_path, const std::shared_ptr<ContainerObservation> &observation) {
  return Connection::Open(
      socket_path, [observation](const CanonicalValue &message) { Observe(*observation, message); },
      [observation] {
        {
          const std::lock_guard lock(observation->mutex);
          observation->ended = true;
        }
        observation->changed.notify_all();
        WakeExitWatchers(*observation);
      });
}

/// A container the starter started, as the component's process.
class ContainerProcess final : public IComponentProcess, public IHandEyeProcess {
 public:
  ContainerProcess(std::shared_ptr<ContainerObservation> observation,
                   std::unique_ptr<Connection> connection, ContainerRequest request,
                   std::string socket_path, std::string container_id)
      : observation_(std::move(observation)),
        connection_(std::move(connection)),
        request_(std::move(request)), socket_path_(std::move(socket_path)),
        container_id_(std::move(container_id)) {}

  ~ContainerProcess() override {
    // Destroying one that was never stopped stops it (component_process.hpp),
    // but without waiting: a destructor may run on any thread that drops the
    // last reference (an Apply, a State() reader). The stop request is sent
    // and the connection closed; the starter reads the request before the
    // close, stops and removes the container (a disconnect stops nothing
    // else, OD-344), and nothing here waits for Docker's stop.
    bool request = false;
    {
      const std::lock_guard lock(observation_->mutex);
      request = !stop_attempted_;
    }
    if (request) static_cast<void>(connection_->Send(StopRequest()));
    connection_.reset();  // ends the reader at once (shutdown, join)
  }

  bool WaitReady(const std::stop_token stop) override {
    std::unique_lock lock(observation_->mutex);
    observation_->changed.wait(lock, stop, [&] {
      return observation_->handeye.port || observation_->start_failed ||
             observation_->exit_reason || observation_->ended;
    });
    if (stop.stop_requested()) return false;
    if (observation_->start_failed) throw *observation_->start_failed;
    if (observation_->exit_reason)
      throw ContainerStarterError("starter_docker_failed", *observation_->exit_reason,
                                  LaunchOutputTailDetail(observation_->output_tail, link::kExternalTextBytes));
    if (observation_->ended)
      throw ContainerStarterError("starter_connection_lost", "connection ended before hand-eye readiness");
    return true;
  }

  HandEyeProgress Progress() const override {
    const std::lock_guard lock(observation_->mutex);
    return observation_->handeye;
  }

  core::Result<void> stop() override {
    bool reconnect;
    {
      const std::lock_guard lock(observation_->mutex);
      if (observation_->stop_completed) return core::Result<void>::Ok();
      reconnect = observation_->ended;
      stop_attempted_ = true;
      observation_->stop_failed.reset();
    }
    if (reconnect) {
      // Only a new explicit stop can reconnect, and it still addresses the
      // original Docker occurrence. Finish the previous reader before reuse.
      connection_.reset();
      {
        const std::lock_guard lock(observation_->mutex);
        observation_->ended = false;
      }
      try {
        connection_ = OpenContainerConnection(socket_path_, observation_);
      } catch (const ContainerStarterError &error) {
        const std::lock_guard lock(observation_->mutex);
        observation_->ended = true;
        return StopFailure(error.code(), error.detail());
      }
    }
    // A stopped or exited container is stopped and removed all the same (a
    // leftover would refuse the next start). The wait ends on the starter's
    // answer (Docker's stop grace, then its kill) or the connection's end.
    if (!connection_->Send(StopRequest())) {
      connection_.reset();
      return StopFailure("starter_connection_lost");
    }
    std::unique_lock lock(observation_->mutex);
    observation_->changed.wait(lock, [this] {
      return observation_->stop_completed || observation_->stop_failed || observation_->ended;
    });
    if (observation_->stop_failed)
      return StopFailure(observation_->stop_failed->code(), observation_->stop_failed->detail());
    if (observation_->stop_completed) return core::Result<void>::Ok();
    return StopFailure("starter_connection_lost");
  }

  [[nodiscard]] std::optional<std::string> exited() override {
    const std::lock_guard lock(observation_->mutex);
    if (observation_->stop_completed) return std::nullopt;  // nothing after an ordered stop
    if (observation_->exit_reason) return observation_->exit_reason;
    if (observation_->ended)
      return std::string(
          "the container starter connection ended: the container's exit can no longer be observed");
    return std::nullopt;
  }

  [[nodiscard]] core::ExternalText output_tail() const override {
    const std::lock_guard lock(observation_->mutex);
    return CutOutputTail(LaunchOutputTailDetail(observation_->output_tail));
  }

  [[nodiscard]] std::optional<std::string> exit_vendor_code() const override {
    const std::lock_guard lock(observation_->mutex);
    return observation_->exit_vendor_code;
  }

  void watch_exit(std::weak_ptr<const std::function<void()>> on_exit) override {
    {
      const std::lock_guard lock(observation_->mutex);
      if (!observation_->exit_reason && !observation_->ended) {
        std::erase_if(observation_->exit_watchers,
                      [](const auto &watcher) { return watcher.expired(); });
        observation_->exit_watchers.push_back(std::move(on_exit));
        return;
      }
    }
    if (const auto call = on_exit.lock()) (*call)();
  }

 private:
  [[nodiscard]] CanonicalValue StopRequest() const {
    return RequestValue(kStopRequest, "stop", request_, {{"container_id", CanonicalValue(container_id_)}});
  }

  std::shared_ptr<ContainerObservation> observation_;
  std::unique_ptr<Connection> connection_;
  ContainerRequest request_;
  std::string socket_path_;
  std::string container_id_;
  bool stop_attempted_{};  // guarded by observation_->mutex
};

/// An engine build's observations; its mutex guards the members only.
struct BuildObservation final {
  std::mutex mutex;
  std::condition_variable_any changed;
  bool built{};
  std::optional<ContainerStarterError> failed;
  bool ended{};
};

}  // namespace

ContainerStarterError::ContainerStarterError(std::string code, std::string detail, core::ExternalText output_tail)
    : std::runtime_error(code + ": " + detail), code_(std::move(code)), detail_(std::move(detail)),
      output_tail_(std::move(output_tail)) {}

std::string container_starter_socket_from_environment() {
  const char *value = std::getenv(std::string(kContainerStarterSocketEnv).c_str());
  if (value == nullptr || *value != '/')
    throw std::invalid_argument("the container starter's socket is not configured (" +
                                std::string(kContainerStarterSocketEnv) + ")");
  return value;
}

std::optional<ContainerSpec> container_spec(const CanonicalValue &lane_row) {
  const auto *container = lane_row.is_object() ? lane_row.find_object_member("container") : nullptr;
  if (container == nullptr) return std::nullopt;
  if (!container->is_object() || Text(*container, "template").empty() ||
      Text(*container, "image").empty())
    throw std::invalid_argument(
        "the lane row's container must be an object with a template and an image");
  return ContainerSpec{*container};
}

UnixContainerStarter::UnixContainerStarter(std::string socket_path)
    : socket_path_(std::move(socket_path)) {
  if (socket_path_.empty() || socket_path_.front() != '/')
    throw std::invalid_argument("the container starter's socket must be an absolute path");
}

std::unique_ptr<IComponentProcess> UnixContainerStarter::Start(const ContainerRequest &request) {
  auto observation = std::make_shared<ContainerObservation>();
  auto connection = OpenContainerConnection(socket_path_, observation);
  if (!connection->Send(RequestValue(kFirstRequest, "start", request, request.values)))
    throw ContainerStarterError("starter_connection_lost", "the start could not be sent");
  std::string container_id;
  {
    std::unique_lock lock(observation->mutex);
    observation->changed.wait(lock, [&] {
      return !observation->container_id.empty() || observation->start_failed || observation->ended;
    });
    // A readiness failure may follow started before this worker wakes.
    // The returned handle still owns that occurrence's exact-id stop.
    if (observation->container_id.empty() && observation->start_failed) throw *observation->start_failed;
    if (observation->container_id.empty())
      throw ContainerStarterError("starter_connection_lost",
                                  "the connection ended before the container started");
    container_id = observation->container_id;
  }
  return std::make_unique<ContainerProcess>(std::move(observation), std::move(connection), request,
                                            socket_path_, std::move(container_id));
}

bool UnixContainerStarter::BuildEngines(const ContainerRequest &request,
                                        std::function<void(std::string)> progress,
                                        const std::stop_token stop) {
  auto observation = std::make_shared<BuildObservation>();
  auto on_message = [observation, progress = std::move(progress)](const CanonicalValue &message) {
    const auto event = Text(message, "event");
    if (event == "progress") {
      if (progress) progress(Text(message, "line"));  // no lock held here
      return;
    }
    {
      const std::lock_guard lock(observation->mutex);
      if (IsResponse(message, kFirstRequest) && Text(message, "outcome") == "failed")
        observation->failed = ErrorOf(message, "the starter refused the engine build");
      else if (event == "engines_built")
        observation->built = true;
      else if (event == "engines_failed")
        observation->failed = ErrorOf(message, "the engine build failed");
      else
        return;
    }
    observation->changed.notify_all();
  };
  // The connection is this call's: its reader is joined before the call
  // returns, so `progress` is never called afterwards.
  auto connection = Connection::Open(socket_path_, std::move(on_message), [observation] {
    {
      const std::lock_guard lock(observation->mutex);
      observation->ended = true;
    }
    observation->changed.notify_all();
  });
  if (!connection->Send(RequestValue(kFirstRequest, "build_engines", request, request.values)))
    throw ContainerStarterError("starter_connection_lost", "the engine build could not be sent");
  std::unique_lock lock(observation->mutex);
  const bool finished = observation->changed.wait(lock, stop, [&] {
    return observation->built || observation->failed || observation->ended;
  });
  if (!finished) return false;
  if (observation->failed) throw *observation->failed;
  if (!observation->built)
    throw ContainerStarterError("starter_connection_lost",
                                "the connection ended before the engines were built");
  return true;
}

}  // namespace manyforge::roboplan_backend
