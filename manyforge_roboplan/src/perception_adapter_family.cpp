// The perception adapter family `perception` (spec 100 §6.8, OD-460): one
// library for every lane, registered in the ament resource index
// `manyforge_component_adapters`. A perception component's lane row names it
// (`adapter: perception`) and its provider (`provider_launch` or `container`); the
// host merges the component's Deployment configuration over the row. The
// family holds the component's one `EstimateInstances` action client and
// returns its `perception_requests`, which the host's perception element
// serves `observe` through.

#include <manyforge_roboplan/component_adapter_registry.hpp>
#include <manyforge_roboplan/perception_component_adapter.hpp>

#include "ros_perception_action_link.hpp"

namespace {

manyforge::roboplan_backend::ComponentAdapters make_perception_adapter(
    const manyforge::roboplan_backend::ComponentAdapterContext &context) {
  using namespace manyforge::roboplan_backend;
  auto link = std::make_shared<RosPerceptionActionLink>(context.node, context.ros_namespace,
                                                        context.ros_entity_owner);
  auto settings = perception_settings(context.lane_row, context.component_id.value(), context.lane,
                                      context.cell_id, context.cell_frame_id,
                                      context.manager_run_root,
                                      context.artifacts_root + "/perception_configuration.json");
  // A `container` row's provider is started by the OD-344 container starter
  // next to the host (spec 100 §6.7); the host only speaks to its socket.
  std::shared_ptr<IContainerStarter> starter;
  if (settings.container)
    starter = std::make_shared<UnixContainerStarter>(container_starter_socket_from_environment());
  static_assert(PerceptionRequests::kNoFreshCapture ==
                RosPerceptionActionLink::Action::Result::REASON_NO_FRESH_CAPTURE);
  // The link also holds the host's transforms (OD-469 P2-1).
  auto requests = std::make_shared<PerceptionRequests>(
      std::move(settings), link, link, context.camera_streams);
  ComponentAdapters made{std::make_shared<PerceptionComponentAdapter>(
                             context.ros_namespace, context.start_process, requests,
                             std::move(starter)),
                         {},
                         std::nullopt,
                         std::nullopt,
                         context.ros_entity_owner ? link : nullptr};
  made.perception_requests = std::move(requests);
  return made;
}

// The provider is the component's own process (the host's component process
// launcher) or its container (the container starter), not a ros2_control
// lane: no launch contribution.
constexpr manyforge::roboplan_backend::ComponentAdapterFamily kFamily{
    "perception", &make_perception_adapter, nullptr, nullptr, nullptr};

}  // namespace

extern "C" const manyforge::roboplan_backend::ComponentAdapterFamily *
manyforge_component_adapter_family() {
  return &kFamily;
}
