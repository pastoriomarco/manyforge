#pragma once

#include "data_exchange_adapter.hpp"
#include <manyforge_roboplan/adapter_transport_consumer.hpp>
#include <rclcpp/node.hpp>

namespace manyforge::roboplan_backend {

class DataExchangeRos final : public ExchangePeer, public AdapterTransportConsumer {
 public:
  DataExchangeRos(rclcpp::Node::SharedPtr node, std::string ros_namespace,
                  std::shared_ptr<Owner> owner, std::shared_ptr<core::GenerationWake> wake);
  ExchangePublication Published() const override;
  bool Current(const data::Description *checked) const noexcept override;
  std::unique_ptr<ExchangeGoal> Send(const data::Operation &, std::span<const data::DataValue>) override;
  std::shared_ptr<void> Stage(const std::shared_ptr<Owner> &expected,
                              const std::shared_ptr<Owner> &replacement, Gate gate) override;
  bool Validate(const std::shared_ptr<void> &stage) const override;
  void Commit(const std::shared_ptr<void> &stage) noexcept override;

 private:
  struct State;
  struct Rebind;
  std::shared_ptr<State> Create(rclcpp::Node::SharedPtr node, std::shared_ptr<Owner> owner, Gate gate);
  std::string namespace_;
  std::shared_ptr<core::GenerationWake> wake_;
  std::atomic<std::shared_ptr<State>> state_;
};

}  // namespace manyforge::roboplan_backend
