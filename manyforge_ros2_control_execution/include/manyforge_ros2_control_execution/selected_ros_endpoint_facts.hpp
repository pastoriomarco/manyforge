#pragma once

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <rclcpp/rclcpp.hpp>

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <optional>
#include <string>

namespace manyforge::ros2_control_execution {

/// The publisher count of one lane-owned, exclusive ROS topic: an
/// action needs exactly one publisher. 0 is not established, 2+ is
/// `duplicate_component_instance`. Refresh (NRT, on the existing observation
/// and admission checkpoints) stores the graph's count; ReadError only reads
/// the stored count and the subscription's matched count. Nothing else on the
/// ROS domain is looked at.
class SelectedRosEndpointFacts final {
public:
  SelectedRosEndpointFacts(const rclcpp::Node::SharedPtr &node, std::string topic)
      : node_(node), topic_(std::move(topic)) {}

  void ObserveMatchedCount(const int count) {
    bool changed{};
    {
      std::lock_guard lock(mutex_);
      const bool before = DuplicateLocked();
      matched_count_ = static_cast<std::size_t>(std::max(count, 0));
      changed = DuplicateLocked() != before;
    }
    // OD-499 (57) F11: a duplicate instance is the component's fault.
    if (changed) core::NotifyComponentChange();
  }

  void Refresh() {
    std::size_t count = 0;
    std::optional<std::string> failure;
    if (const auto node = node_.lock()) {
      try {
        count = node->count_publishers(topic_);
      } catch (const std::exception &cause) {
        failure = cause.what();
      }
    }
    bool changed{};
    {
      std::lock_guard lock(mutex_);
      const bool before = DuplicateLocked();
      publisher_count_ = count;
      read_failure_ = std::move(failure);
      changed = DuplicateLocked() != before;
    }
    if (changed) core::NotifyComponentChange();  // OD-499 (57) F11
  }

  [[nodiscard]] std::optional<core::ErrorDTO> ReadError() const {
    std::lock_guard lock(mutex_);
    // The subscription's matched count is a second view of the same count.
    const auto count = std::max(publisher_count_, matched_count_);
    if (count > 1U)
      return Error("duplicate_component_instance", count);
    if (publisher_count_ == 1U)
      return std::nullopt;
    auto error = Error("component_instance_graph_unsettled", publisher_count_);
    // The ROS graph query's own text (rclcpp), cut and marked.
    if (read_failure_)
      core::SetExternalText(error, *read_failure_);
    return error;
  }

private:
  [[nodiscard]] core::ErrorDTO Error(const std::string_view code, const std::size_t count) const {
    link::ErrorDetailsComponentStreamT details;
    details.topic = topic_;
    details.endpoint_count = static_cast<std::int64_t>(count);
    return core::MakeError(code, std::move(details));
  }

  [[nodiscard]] bool DuplicateLocked() const noexcept {
    return std::max(publisher_count_, matched_count_) > 1U;
  }

  std::weak_ptr<rclcpp::Node> node_;
  const std::string topic_;
  mutable std::mutex mutex_;
  std::size_t publisher_count_{};
  std::size_t matched_count_{};
  std::optional<std::string> read_failure_;
};

} // namespace manyforge::ros2_control_execution
