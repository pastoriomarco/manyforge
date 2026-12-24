// The camera adapter family `realsense` (spec 100 §6.9, BIN_PICKING_PHASE2_PLAN
// §4.5): one library for every lane of a `kind: camera` model, registered in
// the ament resource index `manyforge_component_adapters`. The host merges the
// camera's compiled settings (lane, frame prefix, optical frame, an optional
// serial or the simulator's topics) over its model's lane row. On the real lane the driver
// container is started by the OD-344 container starter next to the host; on
// the real and Isaac lanes the camera_info topics are watched for freshness.

#include <manyforge_roboplan/camera_component_adapter.hpp>
#include <manyforge_roboplan/component_adapter_registry.hpp>
#include <manyforge_roboplan/container_starter_client.hpp>

#include "ros_camera_stream_link.hpp"

namespace {

manyforge::roboplan_backend::ComponentAdapters make_realsense_adapter(
    const manyforge::roboplan_backend::ComponentAdapterContext &context) {
  using namespace manyforge::roboplan_backend;
  auto settings = camera_settings(context.lane_row, context.ros_namespace);
  CameraDriverLauncher start_driver;
  if (settings.driver) {
    auto starter =
        std::make_shared<UnixContainerStarter>(container_starter_socket_from_environment());
    start_driver = [starter, component_id = context.component_id.value()](
                       const CameraDriverStart &driver) {
      using Object = manyforge::content_identity::CanonicalValue::Object;
      using Value = manyforge::content_identity::CanonicalValue;
      Object values{{"camera_model", Value(driver.camera_model)}};
      if (driver.camera_serial) values.emplace_back("camera_serial", Value(*driver.camera_serial));
      values.emplace_back("frame_prefix", Value(driver.frame_prefix));
      values.emplace_back("ros_namespace", Value(driver.ros_namespace));
      return starter->Start(ContainerRequest{component_id, ContainerSpec{driver.container},
                                             std::move(values)});
    };
  }
  std::shared_ptr<RosCameraStreamLink> link;
  HandEyeLauncher start_handeye;
  if (settings.lane != "mock") {
    link = std::make_shared<RosCameraStreamLink>(context.node, settings.topics, context.clock,
                                                 context.ros_entity_owner);
    start_handeye = [request = handeye_container_request(context.component_id.value(),
                                                        settings.topics)] {
      return UnixContainerStarter(container_starter_socket_from_environment()).Start(request);
    };
  }
  return {std::make_shared<CameraComponentAdapter>(std::move(settings), std::move(start_driver),
                                                   link, std::move(start_handeye)),
          {},
          std::nullopt,
          std::nullopt,
          context.ros_entity_owner ? link : nullptr};
}

// The driver is a container (the container starter) or the simulator's, not
// a ros2_control lane: no launch contribution.
constexpr manyforge::roboplan_backend::ComponentAdapterFamily kFamily{
    "realsense", &make_realsense_adapter, nullptr, nullptr, nullptr};

}  // namespace

extern "C" const manyforge::roboplan_backend::ComponentAdapterFamily *
manyforge_component_adapter_family() {
  return &kFamily;
}
