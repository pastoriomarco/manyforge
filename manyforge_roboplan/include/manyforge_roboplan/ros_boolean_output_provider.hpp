// Copyright 2026 Marco Pastorio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_roboplan/io_output_alias_identity.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>
#include <memory>
#include <rclcpp/node.hpp>
#include <functional>
#include <optional>
#include <variant>
#include <vector>

namespace manyforge::ros2_control_execution { class Ros2TransportResources; }

namespace manyforge::roboplan_backend {

struct RosBooleanOutputAlias final {
  core::IoSignalId signal_id;
  core::ResolvedLifecycleProviderOccurrenceDTO provider;
  std::uint64_t prepared_driver_generation;
  std::weak_ptr<const void> actual_driver_owner;
};

struct RosSetBoolOutputAddress final {
  std::string service;
};
/// The state interface that reads a GPIO output back (gpio_controllers'
/// `~/gpio_states`), and that topic's publish rate (OD-495 (7)).
struct RosGpioStateAddress final {
  std::string topic;
  std::string group;
  std::string interface_name;
  double rate_hz{};
  friend bool operator==(const RosGpioStateAddress &, const RosGpioStateAddress &) = default;
};
struct RosGpioOutputAddress final {
  std::string topic;
  std::string group;
  std::string interface_name;
  /// Its read-back; none: nothing observes the output.
  std::optional<RosGpioStateAddress> state;
};
/// One interface of a GPIO state message.
struct RosGpioStateSelector final {
  std::string group;
  std::string interface_name;
};

/// What `RosBooleanOutputProvider::Send` did.
enum class RosOutputSent : std::uint8_t {
  /// Nothing left (no effect): refused before the send.
  kNotSent,
  kSent,
  /// The send failed after the message may have left: unknown.
  kUnknown,
};
struct RosOutputSendResult final {
  RosOutputSent sent{RosOutputSent::kNotSent};
  /// A SetBool request's id while its answer is pending.
  std::optional<std::int64_t> request;
};
using RosBooleanOutputAddress =
    std::variant<RosSetBoolOutputAddress, RosGpioOutputAddress>;

struct RosBooleanOutputChannel final {
  core::ResourceId resource_id;
  RosBooleanOutputAddress address;
  std::vector<RosBooleanOutputAlias> aliases;
  core::ActiveBundlePublicationGeneration active_publication_generation;
  /// A SetBool service's lost-peer bound (OD-214, OD-495 (7)): the device's
  /// `output_service_lost_after_s`. Unused for GPIO, which has no answer.
  core::Duration lost_after_ns{};
};

/// One resolved SetBool service or GPIO command topic on the existing host ROS
/// context: the transport of the ROS boolean adapter of the I/O write model
/// (`RosBooleanIoDevice`, OD-495 (7)). Composition groups every channel alias
/// into one provider; per-occurrence driver gates remain separate. There is
/// no owned node, executor, thread, timer, resend or input publication. A
/// true service response is an accepted write, never evidence that hardware
/// changed state; a GPIO publish has no acknowledgement, and only a linked
/// state interface reads it back. Shutdown and quiesce the existing executor
/// before releasing this provider.
class RosBooleanOutputProvider final {
public:
  /// Opaque shared transport/write-model of one actual ROS context+command
  /// topic. It owns no lifecycle/admission or command correlation authority.
  struct GpioTopic;
  struct TransportRecoverySnapshot;
  struct TransportRecoveryStage;
  struct GpioTransportRecoveryStage;
  [[nodiscard]] bool BelongsToTransport(
      const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &owner) const;
  // Capture and match while the lifecycle authority holds the relevant
  // delivery barriers. Stage without them; validate every snapshot before
  // committing the shared topic and then its channels.
  [[nodiscard]] std::shared_ptr<const TransportRecoverySnapshot>
  CaptureTransportRecovery() const;
  [[nodiscard]] bool MatchesTransportRecovery(
      const TransportRecoverySnapshot &snapshot) const noexcept;
  [[nodiscard]] static core::Result<std::shared_ptr<GpioTransportRecoveryStage>>
  StageGpioTransportRecovery(
      const std::shared_ptr<GpioTopic> &topic,
      std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner);
  [[nodiscard]] static core::Result<std::shared_ptr<TransportRecoveryStage>>
  StageTransportRecovery(
      std::shared_ptr<const TransportRecoverySnapshot> snapshot,
      std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner,
      std::shared_ptr<GpioTransportRecoveryStage> gpio = {});
  static void CommitGpioTransportRecovery(GpioTransportRecoveryStage &stage) noexcept;
  void CommitTransportRecovery(TransportRecoveryStage &stage) noexcept;
  [[nodiscard]] static core::Result<std::unique_ptr<RosBooleanOutputProvider>>
  Create(rclcpp::Node::SharedPtr node, RosBooleanOutputChannel channel,
         std::shared_ptr<GpioTopic> gpio_topic,
         std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner);
  /// Actual retained topic pin only; null for acknowledged service outputs.
  [[nodiscard]] std::shared_ptr<GpioTopic> gpio_topic() const noexcept;
  ~RosBooleanOutputProvider();
  RosBooleanOutputProvider(const RosBooleanOutputProvider &) = delete;
  RosBooleanOutputProvider &
  operator=(const RosBooleanOutputProvider &) = delete;

  /// One send of one alias's value while the alias's occurrence is enabled,
  /// never waiting: a SetBool request whose answer `answered(success)`
  /// reports on the executor (never called for a request not sent or
  /// forgotten), or one GPIO image publish. Never resent.
  [[nodiscard]] RosOutputSendResult Send(const core::IoSignalId &signal, bool value,
                                         std::function<void(bool success)> answered);
  /// Drops a pending SetBool request (its write ended without its answer).
  void Forget(std::int64_t request);
  /// Called on the executor when the SetBool server leaves the ROS graph
  /// (one listener; empty: none).
  void SetServiceLost(std::function<void()> lost);
  /// Each state message of a GPIO command topic's linked state topic: bit `i`
  /// of `values` and `present` for `selectors[i]` (at most 64). Returns the
  /// listener's id; `RemoveGpioStateListener` drops it.
  [[nodiscard]] static std::uint64_t
  AddGpioStateListener(const std::shared_ptr<GpioTopic> &topic,
                       std::vector<RosGpioStateSelector> selectors,
                       std::function<void(std::uint64_t values, std::uint64_t present)> listener);
  static void RemoveGpioStateListener(const std::shared_ptr<GpioTopic> &topic, std::uint64_t id);
  [[nodiscard]] const RosBooleanOutputAddress &address() const noexcept;
  [[nodiscard]] core::Duration lost_after_ns() const noexcept;

  /// Actual client connectivity / publisher resource only; no waiting,
  /// subscriber count guarantee or lifecycle-state inference.
  [[nodiscard]] bool ServiceReady() const;
  /// Cached SetBool discovery or GPIO context readiness; unknown is not ready.
  [[nodiscard]] std::optional<bool> CachedServiceReady() const noexcept;
  /// Existing host delivery/domain owner supplies its actual observation
  /// generation after full lifecycle checks. No component lifecycle generation
  /// is minted.
  core::Result<void>
  Pause(const core::ResolvedLifecycleProviderOccurrenceDTO &provider,
        std::uint64_t driver_observation_generation,
        const std::weak_ptr<const void> &actual_driver_owner);
  core::Result<void>
  Resume(const core::ResolvedLifecycleProviderOccurrenceDTO &provider,
         std::uint64_t driver_observation_generation,
         const std::weak_ptr<const void> &actual_driver_owner);
  /// Final local owner teardown, independent of counter exhaustion. It fences
  /// only this exact occurrence.
  core::Result<void> ShutdownOccurrence(
      const core::ResolvedLifecycleProviderOccurrenceDTO &provider,
      const std::weak_ptr<const void> &actual_driver_owner);
  /// Current canonical table for the trusted installer to join to its exact
  /// sealed predecessor/original candidate and held parent Apply proof.
  [[nodiscard]] IoOutputAliasState ReadAliasState() const;
  /// Trusted installer only, under the existing exact Apply pin. Atomically
  /// replaces the complete alias table, preserving current retained gates and
  /// pending correlation. New actual owners start paused. Exact publication
  /// replay is a no-op; predecessor comparison rejects stale metadata.
  core::Result<void> RebindAliases(
      const std::vector<IoOutputAliasIdentity> &expected_current_aliases,
      const std::vector<RosBooleanOutputAlias> &candidate_aliases,
      core::ActiveBundlePublicationGeneration active_publication_generation);
  void Shutdown();

private:
  struct State;
  struct Entities;
  RosBooleanOutputProvider(std::shared_ptr<State> state,
                           std::shared_ptr<Entities> entities);
  std::shared_ptr<State> state_;
  std::shared_ptr<Entities> entities_;
};

} // namespace manyforge::roboplan_backend
