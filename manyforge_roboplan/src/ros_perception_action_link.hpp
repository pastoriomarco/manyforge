#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <manyforge_perception_interfaces/action/estimate_instances.hpp>
#include <manyforge_roboplan/adapter_transport_consumer.hpp>
#include <manyforge_roboplan/perception_component_adapter.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp_action/rclcpp_action.hpp>
#include <manyforge_perception_interfaces/msg/provider_status.hpp>
#include <std_msgs/msg/bool.hpp>
#include <string>

namespace manyforge::ros2_control_execution {
class Ros2TransportResources;
}

namespace manyforge::roboplan_backend {

/// IPerceptionActionLink over the provider's `EstimateInstances` action
/// (`<namespace>/estimate_instances`), the latched `<namespace>/enabled`
/// flag and the provider's latched status echo `<namespace>/status` (accepting, or
/// its configuration invalid with a reason, OD-477), on the host's adapter node
/// (which the host spins). The client is
/// made once, when the Scenario is applied (spec 100 §6.8). Every callback
/// only hands memory on; nothing here waits.
///
/// IPerceptionTransforms over the transport's shared tf2 buffer (10 s cache)
/// and listener on the same node (OD-469 P2-1). A wait is
/// a tf2 transformable request: its callback (on the separate TF executor when
/// `/tf` makes the transform available) looks the transform up at the stamp
/// and hands it on; no timer and no thread of its own (the caller's observe
/// deadline bounds it and cancels it).
///
/// The report watch (WatchReport, E6) is woken by the status echo's callback
/// and by the node's graph event (the GraphEventObserver on the adapter
/// executor, as the gripper's action client): an atomic load of the one
/// watch and its call.
class RosPerceptionActionLink final : public IPerceptionActionLink,
                                      public IPerceptionTransforms,
                                      public AdapterTransportConsumer {
 public:
  using Action = manyforge_perception_interfaces::action::EstimateInstances;

  RosPerceptionActionLink(
      rclcpp::Node::SharedPtr node, std::string ros_namespace,
      std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner = {});

  [[nodiscard]] std::unique_ptr<IPerceptionGoalHandle> Send(
      const PerceptionGoal &goal, std::function<void(PerceptionAnswer)> done, OnCapture capture) override;
  void SetEnabled(bool enabled) override;
  [[nodiscard]] bool Accepting() const override;
  [[nodiscard]] std::optional<std::string> ConfigurationInvalid() const override;
  [[nodiscard]] bool Reported() const override;
  [[nodiscard]] bool AwaitingCamera() const override;
  [[nodiscard]] bool ServerReady() const override;
  void ForgetReport() noexcept override;
  void WatchReport(std::weak_ptr<const std::function<void()>> on_report) override;
  [[nodiscard]] std::unique_ptr<IPerceptionTransformWait> AwaitTransform(
      const std::string &target_frame, const std::string &source_frame, std::int64_t stamp_ns,
      std::function<void(std::optional<PerceptionTransform>)> done) override;

  std::shared_ptr<void> Stage(const std::shared_ptr<Owner> &expected,
                              const std::shared_ptr<Owner> &replacement, Gate active) override;
  bool Validate(const std::shared_ptr<void> &staged) const override;
  void Commit(const std::shared_ptr<void> &staged) noexcept override;

  /// The provider's result as the host's answer (tests): the capture, the
  /// posed instances with their detection's class and their own score (in the capture
  /// frame; an instance posed in another frame answers
  /// `kPoseNotInCellFrame`).
  [[nodiscard]] static PerceptionAnswer AnswerOf(const Action::Result &result);
  /// The `EstimateInstances` goal of one host goal (capture next, best score
  /// order, the component's reuse policy, OD-472 X1).
  [[nodiscard]] static Action::Goal GoalOf(const PerceptionGoal &goal);

 private:
  struct State;
  struct Rebind;
  struct Report;
  struct ReportWatch;
  /// The provider's current echo; null when none, or when it is a retired
  /// publisher's.
  [[nodiscard]] static std::shared_ptr<const Report> CurrentReport(const State &state);
  std::shared_ptr<State> CreateState(
      rclcpp::Node::SharedPtr node,
      std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner,
      std::shared_ptr<std::atomic<bool>> active);

  mutable std::mutex state_mutex_;  // guards state_ only
  std::string ros_namespace_;
  /// The one report watch, shared by every State (a rebind keeps it).
  std::shared_ptr<ReportWatch> report_watch_;
  std::shared_ptr<State> state_;
};

}  // namespace manyforge::roboplan_backend
