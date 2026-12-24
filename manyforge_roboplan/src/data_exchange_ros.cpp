#include "data_exchange_ros.hpp"

#include <manyforge_data_interfaces/ros.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_ros2_control_execution/graph_event_observer.hpp>
#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>
#include <rclcpp_action/rclcpp_action.hpp>
#include <rosidl_runtime_cpp/traits.hpp>
#include <algorithm>
#include <array>

namespace manyforge::roboplan_backend {
namespace {
using Action = data::ExchangeData;
using Client = rclcpp_action::Client<Action>;
using Handle = rclcpp_action::ClientGoalHandle<Action>;
using Description = data::wire::DeviceDescription;
using Status = ExchangeResponse::Status;
using Owner = ros2_control_execution::Ros2TransportResources;
using PublisherId = std::array<std::uint8_t, RMW_GID_STORAGE_SIZE>;
using Discovery = ExchangeGraph<PublisherId>;

/// ROS hands over the exact goal response and result. Only the component's
/// worker decodes, cancels and settles. No callback takes a host lock.
struct ResponseSlot {
  Handle::SharedPtr handle;
  std::atomic<bool> answered{};
  Handle::WrappedResult result;
  std::atomic<bool> finished{};
};

class RosGoal final : public ExchangeGoal {
 public:
  RosGoal(Client::SharedPtr client, std::shared_ptr<Owner> owner, std::shared_ptr<core::GenerationWake> wake,
          std::function<bool()> lost, const Action::Goal &message)
      : lost_(std::move(lost)), client_(std::move(client)), owner_(std::move(owner)) {
    Client::SendGoalOptions options;
    options.goal_response_callback = [weak = std::weak_ptr(slot_), wake](const Handle::SharedPtr &handle) {
      if (auto slot = weak.lock()) {
        slot->handle = handle;
        slot->answered.store(true, std::memory_order_release);
        wake->Notify();
      }
    };
    options.result_callback = [weak = std::weak_ptr(slot_), wake](const Handle::WrappedResult &result) {
      if (auto slot = weak.lock()) {
        slot->result = result;
        slot->finished.store(true, std::memory_order_release);
        wake->Notify();
      }
    };
    Send([&] { static_cast<void>(client_->async_send_goal(message, options)); });
  }

  void Cancel() override {
    cancel_requested_ = true;
    CancelAccepted();
  }

  std::optional<ExchangeResponse> Take() override {
    if (slot_->finished.load(std::memory_order_acquire)) {
      const auto &raw = slot_->result;
      ExchangeResponse answer{Status::invalid};
      if (!raw.result || !data::FromRos(*raw.result, answer.result)) return answer;
      if (raw.code == rclcpp_action::ResultCode::SUCCEEDED) answer.status = Status::succeeded;
      if (raw.code == rclcpp_action::ResultCode::CANCELED) answer.status = Status::cancelled;
      return answer;
    }
    const bool answered = slot_->answered.load(std::memory_order_acquire);
    if (answered && !slot_->handle) return ExchangeResponse{Status::rejected};
    if (lost_()) {
      if (answered) client_->stop_callbacks(slot_->handle);
      return ExchangeResponse{Status::lost};
    }
    if (cancel_requested_) CancelAccepted();
    return std::nullopt;
  }

 private:
  template <typename F> void Send(F send) {
    if (!owner_) send();
    else if (!owner_->try_sdk_send(send))
      throw core::TypedError(core::MakeError("data_exchange_peer_lost"));
  }

  void CancelAccepted() {
    if (!slot_->answered.load(std::memory_order_acquire) || !slot_->handle) return;
    cancel_requested_ = false;
    try {
      Send([&] { static_cast<void>(client_->async_cancel_goal(slot_->handle)); });
    } catch (const rclcpp_action::exceptions::UnknownGoalHandleError &) {
      // The result won the race. Only its callback settles the operation.
    }
  }

  // Holds the retained entity borrow until after the client is released.
  std::function<bool()> lost_;
  Client::SharedPtr client_;
  std::shared_ptr<Owner> owner_;
  std::shared_ptr<ResponseSlot> slot_{std::make_shared<ResponseSlot>()};
  bool cancel_requested_{};
};
}  // namespace

struct DataExchangeRos::State {
  std::weak_ptr<Owner> owner;
  Gate gate;
  Client::SharedPtr client;
  rclcpp::Subscription<Description>::SharedPtr subscription;
  std::shared_ptr<ros2_control_execution::GraphEventObserver> graph;
  std::atomic<std::shared_ptr<const Discovery>> discovery{std::make_shared<const Discovery>()};
  std::atomic<std::shared_ptr<const std::string>> server_node;
  struct Sample {
    PublisherId writer;
    std::shared_ptr<const Description> raw;
  };
  std::atomic<std::shared_ptr<const Sample>> received;
  struct Decoded {
    std::shared_ptr<const Description> raw;
    std::shared_ptr<const data::Description> value;
  };
  std::atomic<std::shared_ptr<const Decoded>> cached;
  std::atomic<bool> retired{};
};

struct DataExchangeRos::Rebind {
  std::shared_ptr<State> old;
  std::shared_ptr<State> replacement;
};

DataExchangeRos::DataExchangeRos(rclcpp::Node::SharedPtr node, std::string ros_namespace,
                                 std::shared_ptr<Owner> owner, std::shared_ptr<core::GenerationWake> wake)
    : namespace_(std::move(ros_namespace)), wake_(std::move(wake)) {
  state_.store(Create(std::move(node), std::move(owner), std::make_shared<std::atomic<bool>>(true)));
}

std::shared_ptr<DataExchangeRos::State> DataExchangeRos::Create(
    rclcpp::Node::SharedPtr node, std::shared_ptr<Owner> owner, Gate gate) {
  std::shared_ptr<State> result;
  auto create = [&] {
    auto state = std::make_shared<State>();
    state->owner = owner;
    state->gate = std::move(gate);
    state->client = rclcpp_action::create_client<Action>(node, namespace_ + "/exchange_data");
    const auto weak = std::weak_ptr(state);
    const auto description = namespace_ + "/description";
    state->subscription = node->create_subscription<Description>(
        description, rclcpp::QoS(1).reliable().transient_local(),
        [weak, wake = wake_](Description::ConstSharedPtr message, const rclcpp::MessageInfo &info) {
          if (auto held = weak.lock()) {
            const auto &gid = info.get_rmw_message_info().publisher_gid;
            held->received.store(std::make_shared<const State::Sample>(std::to_array(gid.data), std::move(message)));
            wake->Notify();
          }
        });
    const auto refresh = [weak, node, description, action = namespace_ + "/exchange_data/_action/", wake = wake_] {
      if (auto held = weak.lock()) {
        bool ready = false;
        bool gone = false;
        bool multiple_status_publishers = false;
        std::optional<PublisherId> writer;
        std::optional<PublisherId> status_writer;
        try {
          ready = held->client->action_server_is_ready();
          auto writers = node->get_publishers_info_by_topic(description);
          std::erase_if(writers, [](const auto &info) {
            return info.topic_type() != rosidl_generator_traits::name<Description>();
          });
          if (writers.size() == 1) writer = writers.front().endpoint_gid();
          const auto status = node->get_publishers_info_by_topic(action + "status");
          multiple_status_publishers = status.size() > 1;
          if (status.size() == 1) {
            const auto &publisher = status.front();
            status_writer = publisher.endpoint_gid();
            auto name = publisher.node_namespace();
            if (name.empty() || name.back() != '/') name += '/';
            name += publisher.node_name();
            held->server_node.store(std::make_shared<const std::string>(std::move(name)));
          } else if (!ready && status.empty() && !node->count_publishers(action + "feedback")) {
            const auto last = held->server_node.load();
            const auto nodes = node->get_node_names();
            gone = !last || std::ranges::find(nodes, *last) == nodes.end();
          }
        } catch (const std::exception &) { return; }
        const auto previous = held->discovery.load();
        const auto current = previous->Next(ready, gone, writer, status_writer, multiple_status_publishers);
        if (current == *previous) return;
        held->discovery.store(std::make_shared<const Discovery>(current));
        wake->Notify();
      }
    };
    // OD-644: re-check while the exchange server is listed but not matched.
    const auto recheck = [weak, graph = std::weak_ptr(node),
                          goal_service = namespace_ + "/exchange_data/_action/send_goal"] {
      const auto held = weak.lock();
      const auto reader = graph.lock();
      return held && reader &&
             ros2_control_execution::ListedButUnready(
                 *reader, held->client->action_server_is_ready(), goal_service);
    };
    state->graph = std::make_shared<ros2_control_execution::GraphEventObserver>(
        node, node->get_node_base_interface()->get_default_callback_group(), refresh, recheck);
    refresh();
    result = owner ? owner->retain_entity(std::move(state)) : std::move(state);
  };
  if (owner) owner->invoke_creation(create);
  else create();
  return result;
}

ExchangePublication DataExchangeRos::Published() const {
  using Publication = ExchangePublication::State;
  auto state = state_.load();
  const auto graph = state->discovery.load();
  const bool present = graph->server == Discovery::Server::present;
  const auto sample = state->received.load();
  if (!sample || !graph->Matches(sample->writer))
    return {graph->server == Discovery::Server::lost ? Publication::lost : Publication::waiting,
            present, {}, graph->multiple_status_publishers};
  const auto &raw = sample->raw;
  auto cached = state->cached.load();
  if (!cached || cached->raw != raw) {
    auto decoded = data::FromRos(*raw);
    auto next = std::make_shared<State::Decoded>();
    next->raw = raw;
    if (decoded) next->value = std::make_shared<const data::Description>(std::move(*decoded));
    state->cached.store(next);
    cached = std::move(next);
  }
  return {cached->value ? Publication::received : Publication::malformed,
          present, cached->value, graph->multiple_status_publishers};
}

bool DataExchangeRos::Current(const data::Description *checked) const noexcept {
  const auto state = state_.load();
  const auto graph = state->discovery.load();
  const auto sample = state->received.load();
  const auto decoded = state->cached.load();
  return state->gate->load() && graph->server == Discovery::Server::present &&
         sample && graph->Matches(sample->writer) && decoded && decoded->raw == sample->raw &&
         decoded->value.get() == checked;
}

std::unique_ptr<ExchangeGoal> DataExchangeRos::Send(const data::Operation &operation,
                                                   std::span<const data::DataValue> inputs) {
  Action::Goal goal;
  goal.operation = operation.name;
  goal.inputs.reserve(inputs.size());
  for (const auto &row : inputs) goal.inputs.push_back(data::ToRos(row));
  auto state = state_.load();
  const auto graph = state->discovery.load();
  const auto sample = state->received.load();
  const auto checked = state->cached.load();
  if (!state->gate->load() || graph->server != Discovery::Server::present || !sample ||
      !graph->Matches(sample->writer))
    throw core::TypedError(core::MakeError("data_exchange_peer_lost"));
  // A new sample arrived between validation and admission. Its notification
  // makes the worker revalidate before sending the still-unsent goal.
  if (!checked || checked->raw != sample->raw) return {};
  // Pin the server from the admission snapshot. A confirmed departure
  // ends that identity even if the same GID returns before Take.
  return std::make_unique<RosGoal>(state->client, state->owner.lock(), wake_, [state, server = graph->status_writer] {
    return state->retired.load() || state->discovery.load()->status_writer != server;
  }, goal);
}

std::shared_ptr<void> DataExchangeRos::Stage(const std::shared_ptr<Owner> &expected,
                                             const std::shared_ptr<Owner> &replacement, Gate gate) {
  auto old = state_.load();
  if (!expected || !replacement || !gate || gate->load() || old->owner.lock() != expected)
    throw core::TypedError(core::MakeError("adapter_configuration_invalid"));
  return std::make_shared<Rebind>(Rebind{old, Create(replacement->node(), replacement, std::move(gate))});
}

bool DataExchangeRos::Validate(const std::shared_ptr<void> &stage) const {
  auto rebind = std::static_pointer_cast<Rebind>(stage);
  return rebind && !rebind->replacement->gate->load() && state_.load() == rebind->old;
}

void DataExchangeRos::Commit(const std::shared_ptr<void> &stage) noexcept {
  auto rebind = std::static_pointer_cast<Rebind>(stage);
  state_.store(rebind->replacement);
  rebind->old->retired.store(true);
  wake_->Notify();
}

}  // namespace manyforge::roboplan_backend
