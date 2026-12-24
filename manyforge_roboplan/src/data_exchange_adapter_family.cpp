#include "data_exchange_ros.hpp"
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_data_interfaces/description.hpp>
#include <manyforge_roboplan/component_adapter_registry.hpp>

namespace {
using namespace manyforge;

[[noreturn]] void Invalid() {
  throw core::TypedError(core::MakeError("adapter_configuration_invalid"));
}

roboplan_backend::ComponentAdapters Make(const roboplan_backend::ComponentAdapterContext &context) {
  using namespace roboplan_backend;
  const auto *raw = context.lane_row.find_object_member("description");
  const auto *mock = context.lane_row.find_object_member("mock_results");
  const auto *ns = context.lane_row.find_object_member("ros_namespace");
  if (!raw || (mock != nullptr) == (ns != nullptr)) Invalid();
  auto description = data::DecodeDescription(*raw);
  if (!description) Invalid();
  auto wake = std::make_shared<core::GenerationWake>();
  std::shared_ptr<DataExchangeRos> peer;
  std::optional<data::StandIn> script;
  if (mock) {
    script = data::DecodeStandIn(*description, *mock);
    if (!script) Invalid();
  } else {
    if (!context.node || !ns->is_string() || ns->as_string().empty()) Invalid();
    auto name = ns->as_string();
    if (name.back() == '/') name.pop_back();
    peer = std::make_shared<DataExchangeRos>(context.node, std::move(name), context.ros_entity_owner, wake);
  }
  auto adapter = std::make_shared<DataExchangeAdapter>(context.component_id.value(), std::move(*description),
                                                        context.clock, wake, peer, std::move(script));
  ComponentAdapters made{adapter, {}, std::nullopt, std::nullopt, context.ros_entity_owner ? peer : nullptr};
  made.data_exchange = adapter;
  return made;
}

constexpr roboplan_backend::ComponentAdapterFamily kFamily{"data_exchange", &Make, nullptr, nullptr};
}  // namespace

extern "C" const manyforge::roboplan_backend::ComponentAdapterFamily *
manyforge_component_adapter_family() {
  return &kFamily;
}
