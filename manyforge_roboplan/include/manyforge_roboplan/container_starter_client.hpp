#pragma once

// The execution host's client of the container starter (OD-344, OD-469
// P2-4; spec 100 §6.7): the starter is a separate process next to the host,
// the only one with the Docker socket; the host speaks to it over a local
// Unix socket (`manyforge_container_starter/protocol.schema.json`, one
// canonical JSON object per line). Generic over component kinds: a request
// names the component, its lane row's `container` object (passed as is; the
// starter checks it against its fixed templates) and the instance values the
// template takes. ROS-free. Lifecycle only, never on a timing path.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_roboplan/component_process.hpp>

#include <functional>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>

namespace manyforge::roboplan_backend {

/// One observation on the starter's existing process connection. A zero
/// port means that the loopback service has not reported readiness.
struct HandEyeProgress final {
  std::uint16_t port{};
  std::string status{"idle"};
  std::uint64_t revision{};
};

class IHandEyeProcess {
 public:
  virtual ~IHandEyeProcess() = default;
  /// False on interruption. Throws ContainerStarterError on startup failure.
  /// The caller already owns the exact process to stop in either case.
  [[nodiscard]] virtual bool WaitReady(std::stop_token stop) = 0;
  [[nodiscard]] virtual HandEyeProgress Progress() const = 0;
};

/// The environment variable that names the starter's socket in the
/// execution host's container (set by its launcher).
inline constexpr std::string_view kContainerStarterSocketEnv = "MANYFORGE_CONTAINER_STARTER_SOCKET";

/// The starter socket's path from kContainerStarterSocketEnv; throws
/// std::invalid_argument when it is unset or not absolute.
[[nodiscard]] std::string container_starter_socket_from_environment();

/// A lane row's `container` object (spec 100 §6.7): `template`, `image` and
/// the template's own members, passed to the starter as is.
struct ContainerSpec final {
  content_identity::CanonicalValue row;
};

/// The row's `container` member; empty when it has none. Throws
/// std::invalid_argument when it is not an object with a non-empty string
/// `template` and `image` (the starter checks the rest).
[[nodiscard]] std::optional<ContainerSpec> container_spec(
    const content_identity::CanonicalValue &lane_row);

/// A typed failure of a starter action: the starter's own code (`starter_*`,
/// protocol.schema.json) and detail, or this client's `starter_unreachable`
/// (no starter on the socket) and `starter_connection_lost` (the connection
/// ended before the answer). The host reports it as the action's
/// `vendor_code` and `vendor_text`.
class ContainerStarterError final : public std::runtime_error {
 public:
  ContainerStarterError(std::string code, std::string detail, core::ExternalText output_tail = {});
  [[nodiscard]] const std::string &code() const noexcept { return code_; }
  [[nodiscard]] const std::string &detail() const noexcept { return detail_; }
  [[nodiscard]] const core::ExternalText &output_tail() const noexcept { return output_tail_; }

 private:
  std::string code_;
  std::string detail_;
  core::ExternalText output_tail_;
};

/// One starter request.
struct ContainerRequest final {
  std::string component_id;
  ContainerSpec container;
  /// The template's instance values (e.g. `configuration`,
  /// `ros_namespace`; the camera's `camera_serial`, `camera_model`).
  content_identity::CanonicalValue::Object values;
};

/// The starter as the adapters use it. Both calls run on the component's
/// action thread and hold no lock of the caller's.
class IContainerStarter {
 public:
  virtual ~IContainerStarter() = default;
  /// Starts the component's container and returns it once the starter
  /// reports it started (its exit is then `exited()`, with the container's
  /// last output as `output_tail()`; `stop()` stops and removes it). Throws
  /// ContainerStarterError. The wait ends on the starter's report or the
  /// connection's end; a sent start is not withdrawn (it completes and its
  /// result is returned). `stop()` waits for the starter's answer (the
  /// action's thread); destroying a container that was never stopped only
  /// sends the stop request and never waits.
  [[nodiscard]] virtual std::unique_ptr<IComponentProcess> Start(const ContainerRequest &request) = 0;
  /// Builds the component's missing engines (the image's builder skips the
  /// ones already cached). `progress` gets each line of the builder, on the
  /// client's reader thread (memory-only work, no lock held by the client).
  /// True once built; false when `stop` ended the wait (the build goes on in
  /// the starter: nothing stops it on a disconnect, OD-344). Throws
  /// ContainerStarterError when the build fails.
  [[nodiscard]] virtual bool BuildEngines(const ContainerRequest &request,
                                          std::function<void(std::string)> progress,
                                          std::stop_token stop) = 0;
};

/// IContainerStarter over the starter's Unix socket: one connection per
/// started container (it carries that container's events until it is
/// stopped) and one per engine build. A connection that ends while its
/// container runs reads as the container's exit (the exit could no longer
/// be observed): the component faults `fault_process_exited`.
class UnixContainerStarter final : public IContainerStarter {
 public:
  explicit UnixContainerStarter(std::string socket_path);
  [[nodiscard]] std::unique_ptr<IComponentProcess> Start(const ContainerRequest &request) override;
  [[nodiscard]] bool BuildEngines(const ContainerRequest &request,
                                  std::function<void(std::string)> progress,
                                  std::stop_token stop) override;

 private:
  std::string socket_path_;
};

}  // namespace manyforge::roboplan_backend
