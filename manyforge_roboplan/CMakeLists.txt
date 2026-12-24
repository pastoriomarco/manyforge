cmake_minimum_required(VERSION 3.14)
project(manyforge_roboplan VERSION 0.5.0 LANGUAGES CXX)

# The package version is checked against the release VERSION by CI.
set_property(SOURCE src/camera_component_adapter.cpp test/test_camera_component_adapter.cpp
  APPEND PROPERTY COMPILE_DEFINITIONS "MANYFORGE_RELEASE_VERSION=\"${PROJECT_VERSION}\"")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_options(-Wall -Wextra -Werror -Wno-deprecated-copy)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(OpenSSL REQUIRED)
find_package(EXPAT REQUIRED)
find_package(SQLite3 3.37 REQUIRED)
find_package(Threads REQUIRED)
option(BUILD_TESTING "Build unit tests" ON)
option(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME
  "Build the retained ros2_control/Isaac execution product" OFF)

# Restore the selected native planning dependency as an ordinary product
# target. Discover cmeel's prefix before resolving Pinocchio/RoboPlan so the
# same pinned installation is used in test and non-test builds.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
execute_process(
  COMMAND "${Python3_EXECUTABLE}" -c
          "import site, pathlib; print(';'.join(str(pathlib.Path(p) / 'cmeel.prefix') for p in site.getsitepackages()))"
  OUTPUT_VARIABLE _CMEEL_PREFIXES
  OUTPUT_STRIP_TRAILING_WHITESPACE)
foreach(_prefix ${_CMEEL_PREFIXES})
  if(EXISTS "${_prefix}/include/boost/version.hpp")
    set(BOOST_ROOT "${_prefix}")
    set(BOOST_INCLUDEDIR "${_prefix}/include")
    set(BOOST_LIBRARYDIR "${_prefix}/lib")
    break()
  endif()
endforeach()
set(COAL_DISABLE_HPP_FCL_WARNINGS ON)
find_package(Eigen3 REQUIRED)
# OD-649: the occupancy map's octomap::OcTree crosses into coal::OcTree, so
# this compiles against the OctoMap libcoal links (cmeel-octomap), never apt's
# liboctomap-dev (also in the image). Resolve it from the cmeel prefixes before
# Pinocchio/Coal so Coal's own find_dependency(octomap) reuses this one.
# Nothing here links OctoMap directly; it comes only through Coal's interface.
find_package(octomap CONFIG REQUIRED PATHS ${_CMEEL_PREFIXES} NO_DEFAULT_PATH)
find_package(pinocchio REQUIRED)
find_package(roboplan_core REQUIRED)
find_package(roboplan_rrt REQUIRED)
find_package(roboplan_simple_ik REQUIRED)
find_package(roboplan_toppra REQUIRED)
find_package(roboplan_cartesian_planning REQUIRED)

get_filename_component(
  _MANYFORGE_REPOSITORY_SOURCE_ROOT
  "${CMAKE_CURRENT_SOURCE_DIR}/.."
  REALPATH)

# The wall clock and scheduler are factory-neutral implementations of Core's
# time ports.  Build Core without its package-local tests so this bounded
# support library remains compiled in ordinary builds without restoring a
# Kernel factory, event collector, planner, execution backend, or entrypoint.
if(NOT TARGET manyforge_core)
  set(_MANYFORGE_ROBOPLAN_BUILD_TESTING "${BUILD_TESTING}")
  cmake_policy(PUSH)
  cmake_policy(SET CMP0077 NEW)
  set(BUILD_TESTING OFF)
  set(MANYFORGE_CORE_BUILD_SQLITE_OPERATION_JOURNAL ON)
  set(MANYFORGE_CORE_BUILD_FILESYSTEM_RESOLVED_STOP_BASE_PLAN_REPOSITORY ON)
  add_subdirectory(
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_core"
    EXCLUDE_FROM_ALL)
  cmake_policy(POP)
  set(BUILD_TESTING "${_MANYFORGE_ROBOPLAN_BUILD_TESTING}")
  unset(_MANYFORGE_ROBOPLAN_BUILD_TESTING)
  unset(MANYFORGE_CORE_BUILD_SQLITE_OPERATION_JOURNAL)
  unset(MANYFORGE_CORE_BUILD_FILESYSTEM_RESOLVED_STOP_BASE_PLAN_REPOSITORY)
endif()
option(MANYFORGE_QUALIFICATION_TIMING "Capture OD-615 qualification samples" OFF)
if(MANYFORGE_QUALIFICATION_TIMING)
  if(NOT BUILD_TESTING)
    message(FATAL_ERROR "OD-615 probes require a separate test build")
  endif()
  target_compile_definitions(manyforge_core PUBLIC MANYFORGE_QUALIFICATION_TIMING)
endif()


# The native projection boundary consumes the ManyForge-owned collision
# model directly. Build it without its package-local integration suite here;
# cumulative collision qualification remains owned by the dedicated collision
# image/lane.
if(NOT TARGET manyforge_collision)
  set(_MANYFORGE_ROBOPLAN_BUILD_TESTING "${BUILD_TESTING}")
  cmake_policy(PUSH)
  cmake_policy(SET CMP0077 NEW)
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_collision"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_collision")
  cmake_policy(POP)
  set(BUILD_TESTING "${_MANYFORGE_ROBOPLAN_BUILD_TESTING}")
  unset(_MANYFORGE_ROBOPLAN_BUILD_TESTING)
endif()

# The occupancy map core (OD-649): the collision source reads its snapshots
# through the map component's control. It pins the cmeel OctoMap found above;
# its own tests belong to its lane.
if(NOT TARGET manyforge_occupancy_map)
  set(_MANYFORGE_ROBOPLAN_BUILD_TESTING "${BUILD_TESTING}")
  cmake_policy(PUSH)
  cmake_policy(SET CMP0077 NEW)
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_occupancy_map"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_occupancy_map")
  cmake_policy(POP)
  set(BUILD_TESTING "${_MANYFORGE_ROBOPLAN_BUILD_TESTING}")
  unset(_MANYFORGE_ROBOPLAN_BUILD_TESTING)
endif()

# The selected host is a read-only consumer of retained products and the
# durable active-bundle publication. Embed those production libraries
# without duplicating either package's independent test tree; the host does
# not acquire compiler or Component Manager mutation authority.
if(NOT TARGET manyforge_component_manager)
  set(_MANYFORGE_ROBOPLAN_BUILD_TESTING "${BUILD_TESTING}")
  cmake_policy(PUSH)
  cmake_policy(SET CMP0077 NEW)
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_component_manager"
    EXCLUDE_FROM_ALL)
  cmake_policy(POP)
  set(BUILD_TESTING "${_MANYFORGE_ROBOPLAN_BUILD_TESTING}")
  unset(_MANYFORGE_ROBOPLAN_BUILD_TESTING)
endif()
if(NOT TARGET manyforge_component_manager OR
   NOT TARGET manyforge_deployment)
  message(FATAL_ERROR
    "Native execution requires retained-product verification and the "
    "active-bundle publication reader")
endif()

# The execution host's event stream is served by the shared private stream
# server (header-only; its own tests stay in its standalone build); the same
# directory builds the engine link library (manyforge::engine_link) that
# serves execution-engine.sock.
if(NOT TARGET manyforge::private_stream)
  add_subdirectory(
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_private_stream"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_private_stream"
    EXCLUDE_FROM_ALL)
endif()

# Keep only the bounded, file-only bridge required to qualify exact
# retained planning products against RoboPlan/Pinocchio. This target owns no
# runtime scene truth, Kernel, execution backend, ROS node, or Python module.
# The occupancy map control (occupancy_map_control.hpp, OD-649) names the
# map core's reader pin (snapshot_pin.hpp: header-only, no OctoMap or Coal).
include_directories("${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_occupancy_map/include")

add_library(manyforge_roboplan_retained_consumer
  src/retained_planning_model_stage.cpp)

target_include_directories(manyforge_roboplan_retained_consumer PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)

target_link_libraries(manyforge_roboplan_retained_consumer
  PUBLIC OpenSSL::Crypto)

add_library(manyforge_roboplan_scene_factory
  src/roboplan_scene_factory.cpp)
target_include_directories(manyforge_roboplan_scene_factory PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_definitions(manyforge_roboplan_scene_factory PRIVATE
  COAL_DISABLE_HPP_FCL_WARNINGS)
target_link_libraries(manyforge_roboplan_scene_factory PUBLIC
  roboplan::roboplan
  PRIVATE manyforge_collision)

add_library(manyforge_roboplan_collision_projection
  src/retained_collision_world_projector.cpp
  src/retained_collision_world_publisher.cpp
  src/retained_planner_scene_projection.cpp
  src/retained_scene_frame_resolver.cpp
  src/occupancy_map_collision_source.cpp
  src/occupancy_mask_authority.cpp
  src/occupancy_mask_builder.cpp)
target_include_directories(manyforge_roboplan_collision_projection PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_definitions(manyforge_roboplan_collision_projection PRIVATE
  COAL_DISABLE_HPP_FCL_WARNINGS)
target_link_libraries(manyforge_roboplan_collision_projection PUBLIC
  manyforge_collision
  manyforge_core
  manyforge_roboplan_host_error_report
  PRIVATE
  manyforge::content_identity
  manyforge_occupancy_map::manyforge_occupancy_map)

add_library(manyforge_roboplan_native_state_projection
  src/retained_kinematic_state_projector.cpp
  src/retained_execution_state_sink.cpp
  src/retained_observed_state_channel.cpp)
target_include_directories(manyforge_roboplan_native_state_projection PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_definitions(manyforge_roboplan_native_state_projection PRIVATE
  COAL_DISABLE_HPP_FCL_WARNINGS)
target_link_libraries(manyforge_roboplan_native_state_projection PUBLIC
  manyforge_core
  Eigen3::Eigen
  roboplan::roboplan)


# The vendor-neutral, ROS-free I/O write model (docs/reference/IO_ARCHITECTURE.md, "The I/O model"): the
# bank, xArm and loop-back adapters carry it.
add_library(manyforge_io_write_model STATIC
  src/io_write_model.cpp
  src/io_anomaly_history.cpp
  src/io_model_component.cpp
  src/io_scheduled_device.cpp
  src/io_device_tick.cpp
  src/io_loop_back_device.cpp)
set_target_properties(manyforge_io_write_model PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(manyforge_io_write_model PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_io_write_model PUBLIC
  manyforge_core manyforge::content_identity)

# The execution host's client of the OD-344 container starter (ROS-free),
# one library for every family that starts containers (perception, realsense)
# and their tests.
add_library(manyforge_container_starter_client STATIC
  src/container_starter_client.cpp)
set_target_properties(manyforge_container_starter_client PROPERTIES
  POSITION_INDEPENDENT_CODE ON)
target_include_directories(manyforge_container_starter_client PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_container_starter_client
  PUBLIC manyforge::content_identity
  PRIVATE manyforge_roboplan_controller_launch_process manyforge_core Threads::Threads)

# One synthetic model per canonical output channel, subordinate to the existing
# command owner. This leaf has no ROS, input ingress, timer or process surface.
add_library(manyforge_mock_boolean_output_provider
  src/mock_boolean_output_provider.cpp)
target_include_directories(manyforge_mock_boolean_output_provider PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_mock_boolean_output_provider
  PUBLIC manyforge_core PRIVATE Threads::Threads)
# Event-driven mock input model; uses only the shared Core ingress/time ports.
add_library(manyforge_mock_boolean_input_provider
  src/mock_boolean_input_provider.cpp)
target_include_directories(manyforge_mock_boolean_input_provider PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_mock_boolean_input_provider PUBLIC manyforge_core)

add_library(manyforge_geometric_contact_input_provider
  src/geometric_contact_input_provider.cpp)
target_include_directories(manyforge_geometric_contact_input_provider PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_geometric_contact_input_provider PUBLIC
  manyforge_core PRIVATE Threads::Threads)

# The host's failures for its History records, reported from any of its
# libraries (memory only; the host installs the writer).
add_library(manyforge_roboplan_host_error_report
  src/host_error_report.cpp)
target_include_directories(manyforge_roboplan_host_error_report PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_roboplan_host_error_report
  PUBLIC manyforge_core)

add_library(manyforge_roboplan_execution_host_support
  src/execution_host_support.cpp
  src/host_component_runtime.cpp
  src/host_component_stream_health.cpp)
target_include_directories(manyforge_roboplan_execution_host_support PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_roboplan_execution_host_support
  PUBLIC manyforge_core manyforge_roboplan_host_error_report
  PRIVATE Threads::Threads)

# The ROS-free mapping of a ros2_control connection's
# observations to the component state.
add_library(manyforge_roboplan_ros2_control_component_state
  src/ros2_control_component_state.cpp)
target_include_directories(manyforge_roboplan_ros2_control_component_state PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_roboplan_ros2_control_component_state
  PUBLIC manyforge_core)

# ROS-free controller robot_description generation (model URDF in,
# URDF text out). Expat is the XML parser Deployment already links into every
# host process; no other XML library is introduced.
add_library(manyforge_roboplan_controller_robot_description
  src/controller_robot_description.cpp)
target_include_directories(manyforge_roboplan_controller_robot_description PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_roboplan_controller_robot_description
  PUBLIC manyforge_core
  PRIVATE EXPAT::EXPAT)

# The vendor-free launch generator and the Mock lane's
# launch contribution.
add_library(manyforge_roboplan_controller_launch_artifacts
  src/controller_launch_artifacts.cpp
  src/mock_lane.cpp)
target_include_directories(manyforge_roboplan_controller_launch_artifacts
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_roboplan_controller_launch_artifacts
  PUBLIC manyforge_roboplan_controller_robot_description
  PRIVATE manyforge::content_identity)

# The one long-lived thread that spawns every child armed with
# PR_SET_PDEATHSIG (controller launches, planner workers; OD-663).
add_library(manyforge_roboplan_child_spawn_thread STATIC
  src/child_spawn_thread.cpp)
target_link_libraries(manyforge_roboplan_child_spawn_thread PRIVATE Threads::Threads)

# Command and process ownership of the controller launches the
# execution host starts per component (ROS-free).
add_library(manyforge_roboplan_controller_launch_process
  src/controller_launch_process.cpp
  src/pose_source_launch.cpp
  src/simulated_plc_launch.cpp)
target_include_directories(manyforge_roboplan_controller_launch_process
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_roboplan_controller_launch_process
  PUBLIC manyforge_roboplan_controller_launch_artifacts manyforge::content_identity
  PRIVATE manyforge_roboplan_child_spawn_thread manyforge_roboplan_host_error_report Threads::Threads)

add_library(manyforge_roboplan_native_focused_adapters
  src/retained_focused_adapters.cpp)
target_include_directories(
  manyforge_roboplan_native_focused_adapters PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_definitions(
  manyforge_roboplan_native_focused_adapters PRIVATE
  COAL_DISABLE_HPP_FCL_WARNINGS)
target_link_libraries(
  manyforge_roboplan_native_focused_adapters PUBLIC
  manyforge_roboplan_native_state_projection
  pinocchio::pinocchio
  roboplan::roboplan)


# The safety/fidelity algorithms were retained and qualified before the native
# owner returned. The same implementations are promoted into the production
# planning boundary; no duplicate test-only copy remains.
add_library(manyforge_roboplan_planning_contracts STATIC
  src/cartesian_planning_contract.cpp
  src/roboplan_cartesian_trajectory_dynamics.cpp)
target_include_directories(manyforge_roboplan_planning_contracts PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_definitions(manyforge_roboplan_planning_contracts PRIVATE
  COAL_DISABLE_HPP_FCL_WARNINGS)
target_link_libraries(manyforge_roboplan_planning_contracts PUBLIC
  manyforge_core
  Eigen3::Eigen
  pinocchio::pinocchio
  roboplan::roboplan)

add_library(manyforge_roboplan_native_candidate
  src/roboplan_candidate_computer.cpp)
target_include_directories(manyforge_roboplan_native_candidate PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_definitions(manyforge_roboplan_native_candidate PRIVATE
  COAL_DISABLE_HPP_FCL_WARNINGS)
target_link_libraries(manyforge_roboplan_native_candidate
  PUBLIC
    manyforge_core
    roboplan::roboplan
  PRIVATE
    manyforge_roboplan_planning_contracts
    roboplan_rrt::roboplan_rrt
    roboplan_simple_ik::roboplan_simple_ik
    roboplan_toppra::roboplan_toppra
    roboplan_cartesian_planning::roboplan_cartesian_planning)

add_library(manyforge_roboplan_planner_backend
  src/roboplan_occupancy_map.cpp
  src/roboplan_planner_backend.cpp)
target_include_directories(manyforge_roboplan_planner_backend PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_roboplan_planner_backend PUBLIC
  manyforge_roboplan_native_candidate
  manyforge_roboplan_host_error_report)

# The host's seams with the occupancy map (OD-649): the bundle carried with
# a map control and the planner's encoding.
add_library(manyforge_roboplan_occupancy_host
  src/occupancy_map_host.cpp)
target_include_directories(manyforge_roboplan_occupancy_host PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_roboplan_occupancy_host PUBLIC
  manyforge_roboplan_planner_backend
  manyforge_roboplan_collision_projection
  manyforge_occupancy_map::manyforge_occupancy_map)

add_library(manyforge_roboplan_execution_host
  src/retained_gripper_runtime.cpp
  src/retained_gripper_route_publication_owner.cpp
  src/retained_execution_host.cpp
  src/retained_cell_runtime.cpp)
target_include_directories(manyforge_roboplan_execution_host PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_definitions(manyforge_roboplan_execution_host PRIVATE
  COAL_DISABLE_HPP_FCL_WARNINGS)
target_link_libraries(manyforge_roboplan_execution_host PUBLIC
  manyforge_roboplan_native_state_projection
  manyforge_roboplan_execution_host_support
  manyforge_deployment
  manyforge_roboplan_native_focused_adapters
  manyforge_roboplan_planner_backend
  manyforge_roboplan_collision_projection
  manyforge_collision
  manyforge_core
  manyforge_core_sqlite_operation_journal
  manyforge::deployment_resolved_stop_base_plan_resolver
  PRIVATE manyforge::content_identity)

# Scalar routes use the same cell/root and measured-source implementation.
add_library(manyforge_roboplan_native_gripper ALIAS
  manyforge_roboplan_execution_host)

if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
  if(NOT TARGET manyforge_ros2_control_execution)
    set(_MANYFORGE_ROBOPLAN_BUILD_TESTING "${BUILD_TESTING}")
    cmake_policy(PUSH)
    cmake_policy(SET CMP0077 NEW)
    set(BUILD_TESTING OFF)
    add_subdirectory(
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_ros2_control_execution"
      "${CMAKE_CURRENT_BINARY_DIR}/manyforge_ros2_control_execution"
      EXCLUDE_FROM_ALL)
    cmake_policy(POP)
    set(BUILD_TESTING "${_MANYFORGE_ROBOPLAN_BUILD_TESTING}")
    unset(_MANYFORGE_ROBOPLAN_BUILD_TESTING)
  endif()
  # Transport-only I/O adapter: deliberately no RoboPlan/planner dependency.
  find_package(rclcpp REQUIRED)
  find_package(std_msgs REQUIRED)
  find_package(std_srvs REQUIRED)
  find_package(control_msgs REQUIRED)
  add_library(manyforge_ros_boolean_output_provider
    src/ros_boolean_output_provider.cpp
    src/ros_boolean_io_device.cpp)
  target_include_directories(manyforge_ros_boolean_output_provider PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
  target_link_libraries(manyforge_ros_boolean_output_provider PUBLIC
    manyforge_core manyforge_io_write_model rclcpp::rclcpp ${std_srvs_TARGETS}
    ${control_msgs_TARGETS}
    PRIVATE Threads::Threads manyforge_ros2_control_execution)
  add_library(manyforge_ros_boolean_input_provider
    src/ros_boolean_input_provider.cpp
    src/ros_mapped_boolean_input_provider.cpp)
  target_include_directories(manyforge_ros_boolean_input_provider PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
  target_link_libraries(manyforge_ros_boolean_input_provider PUBLIC
    manyforge_core rclcpp::rclcpp ${std_msgs_TARGETS} ${control_msgs_TARGETS}
    PRIVATE manyforge_ros2_control_execution)

  find_package(pal_statistics_msgs REQUIRED)
  find_package(diagnostic_msgs REQUIRED)
  target_link_libraries(manyforge_roboplan_execution_host PRIVATE
    manyforge_ros2_control_execution ${pal_statistics_msgs_TARGETS})
  find_package(ament_cmake_core REQUIRED)
  find_package(ament_index_cpp REQUIRED)
  # The ros2_control lane runtime, the component adapter registry and the
  # generic adapters. Vendor and lane families are separate
  # libraries the registry loads; nothing here links them.
  # OD-471 F1: the host's one publisher of the cell's static transforms.
  find_package(tf2_msgs REQUIRED)
  add_library(manyforge_roboplan_ros2_control_runtime
    src/component_adapter_registry.cpp
    src/cell_static_frame_publisher.cpp
    src/component_stream_sample_bridge.cpp
    src/io_provider_lifecycle_product.cpp
    src/passive_component_adapter.cpp
    src/simulated_plc_readiness.cpp
    src/retained_ros2_control_backend_factory.cpp
    src/retained_ros2_control_lane_config.cpp
    src/retained_ros2_control_runtime_handle.cpp
    src/retained_ros2_control_statistics_monitor.cpp
    src/retained_tool_context.cpp
    src/ros2_control_component_adapter.cpp)
  target_include_directories(manyforge_roboplan_ros2_control_runtime PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
  target_include_directories(manyforge_roboplan_ros2_control_runtime PRIVATE
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/include")
  target_link_libraries(manyforge_roboplan_ros2_control_runtime PUBLIC
    manyforge_roboplan_engine_routing
    manyforge_io_write_model
    manyforge_geometric_contact_input_provider
    manyforge_mock_boolean_input_provider
    manyforge_ros_boolean_input_provider
    manyforge_mock_boolean_output_provider
    manyforge_ros_boolean_output_provider
    manyforge_roboplan_execution_host
    manyforge_roboplan_controller_robot_description
    manyforge_roboplan_controller_launch_artifacts
    manyforge_roboplan_controller_launch_process
    manyforge_roboplan_ros2_control_component_state
    manyforge_ros2_control_execution
    ${pal_statistics_msgs_TARGETS}
    ${tf2_msgs_TARGETS}
    ${diagnostic_msgs_TARGETS}
    ament_index_cpp::ament_index_cpp
    manyforge::content_identity
    PRIVATE ${CMAKE_DL_LIBS})
  install(DIRECTORY
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_ros2_control_execution/lane"
    DESTINATION share/manyforge_ros2_control_execution)

  # Every adapter family is a shared library registered in the
  # ament resource index `manyforge_component_adapters`. In this build tree
  # the index prefix is MANYFORGE_COMPONENT_ADAPTER_PREFIX (the execution
  # host's environment adds it to AMENT_PREFIX_PATH): family libraries are
  # written to its `lib/`, and a family's data folder is linked under its
  # `share/<package>/`. Family libraries link the runtime above (shared in
  # the integration graph); the host links none of them.
  set(MANYFORGE_COMPONENT_ADAPTER_PREFIX "${CMAKE_BINARY_DIR}/ament_cmake_index"
    CACHE INTERNAL "The build tree's component adapter prefix")
  function(manyforge_register_component_adapter_family target family)
    set_target_properties(${target} PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY "${MANYFORGE_COMPONENT_ADAPTER_PREFIX}/lib")
    ament_index_register_resource(manyforge_component_adapters
      PACKAGE_NAME ${family}
      CONTENT "lib${target}.so")
    install(TARGETS ${target} LIBRARY DESTINATION lib)
  endfunction()
  function(manyforge_stage_component_adapter_data package directory)
    file(MAKE_DIRECTORY "${MANYFORGE_COMPONENT_ADAPTER_PREFIX}/share/${package}")
    file(CREATE_LINK "${CMAKE_CURRENT_SOURCE_DIR}/${directory}"
      "${MANYFORGE_COMPONENT_ADAPTER_PREFIX}/share/${package}/${directory}" SYMBOLIC)
  endfunction()

  # A model lane row's relative `controllers_file` resolves against the
  # model folder in the `manyforge_example_models` share.
  file(MAKE_DIRECTORY "${MANYFORGE_COMPONENT_ADAPTER_PREFIX}/share/manyforge_example_models")
  file(CREATE_LINK "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_example_models/models"
    "${MANYFORGE_COMPONENT_ADAPTER_PREFIX}/share/manyforge_example_models/models" SYMBOLIC)
  ament_index_register_resource(packages PACKAGE_NAME manyforge_example_models)

  add_library(manyforge_mock_adapter_family SHARED
    src/mock_adapter_family.cpp)
  target_link_libraries(manyforge_mock_adapter_family PRIVATE
    manyforge_roboplan_ros2_control_runtime)
  manyforge_register_component_adapter_family(manyforge_mock_adapter_family mock)

  find_package(simulation_interfaces REQUIRED)
  add_library(manyforge_simulation_adapter_family SHARED
    src/simulation_adapter_family.cpp
    src/simulator_component_adapter.cpp
    src/ros_simulation_control.cpp)
  target_include_directories(manyforge_simulation_adapter_family PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(manyforge_simulation_adapter_family PRIVATE
    manyforge_roboplan_ros2_control_runtime
    rclcpp::rclcpp
    ${simulation_interfaces_TARGETS})
  manyforge_register_component_adapter_family(
    manyforge_simulation_adapter_family simulation_interfaces)

  # The vendor-neutral point-cloud source (a `kind: sensor` model); its
  # bridge runs as the component's own process.
  add_library(manyforge_pointcloud_adapter_family SHARED
    src/pointcloud_adapter_family.cpp
    src/pointcloud_source_adapter.cpp
    src/ros_pointcloud_bridge_link.cpp)
  target_include_directories(manyforge_pointcloud_adapter_family PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(manyforge_pointcloud_adapter_family PRIVATE
    manyforge_roboplan_ros2_control_runtime
    rclcpp::rclcpp
    ${std_msgs_TARGETS})
  manyforge_register_component_adapter_family(
    manyforge_pointcloud_adapter_family pointcloud)

  # The vendor-neutral I/O bank (an owner-less model-form I/O device on its
  # `manyforge_io_interfaces` topics, OD-327). The interface package is built
  # first into the ROS overlay (scripts/ros/build-ros2-control-runtime.sh); a
  # configure without it builds no `ros_io_bank` family.
  find_package(manyforge_io_interfaces QUIET)
  if(manyforge_io_interfaces_FOUND)
    add_library(manyforge_io_bank_adapter_family SHARED
      src/io_bank_adapter_family.cpp
      src/io_bank_component.cpp
      src/ros_io_bank_link.cpp)
    target_link_libraries(manyforge_io_bank_adapter_family PRIVATE
      manyforge_io_write_model)
    target_include_directories(manyforge_io_bank_adapter_family PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(manyforge_io_bank_adapter_family PRIVATE
      manyforge_roboplan_ros2_control_runtime
      rclcpp::rclcpp
      ${manyforge_io_interfaces_TARGETS})
    manyforge_register_component_adapter_family(
      manyforge_io_bank_adapter_family ros_io_bank)
  else()
    message(STATUS "manyforge_io_interfaces not found: no ros_io_bank adapter family")
  endif()

  # OD-567: a single family for an external action server or its scripted peer.
  find_package(manyforge_data_interfaces QUIET)
  if(manyforge_data_interfaces_FOUND)
    find_package(rclcpp_action REQUIRED)
    add_library(manyforge_data_exchange_adapter_family SHARED
      src/data_exchange_adapter_family.cpp
      src/data_exchange_adapter.cpp
      src/data_exchange_ros.cpp)
    target_include_directories(manyforge_data_exchange_adapter_family PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_data_interfaces/include")
    target_link_libraries(manyforge_data_exchange_adapter_family PRIVATE
      manyforge_roboplan_ros2_control_runtime manyforge::link_schema
      rclcpp::rclcpp rclcpp_action::rclcpp_action ${manyforge_data_interfaces_TARGETS})
    manyforge_register_component_adapter_family(
      manyforge_data_exchange_adapter_family data_exchange)
  endif()

  # The perception component (`kind: perception`, OD-460): one family for
  # every lane, holding the provider's EstimateInstances action client; the
  # provider runs as the component's own process. The interface package is
  # built first into the ROS overlay, like the I/O bank messages.
  find_package(manyforge_perception_interfaces QUIET)
  if(manyforge_perception_interfaces_FOUND)
    find_package(rclcpp_action REQUIRED)
    # OD-469 P2-1: the poses go into the cell frame with the host's TF at the
    # capture stamp.
    find_package(tf2 REQUIRED)
    find_package(tf2_ros REQUIRED)
    add_library(manyforge_perception_adapter_family SHARED
      src/perception_adapter_family.cpp
      src/perception_component_adapter.cpp
      src/ros_perception_action_link.cpp)
    target_include_directories(manyforge_perception_adapter_family PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(manyforge_perception_adapter_family PRIVATE
      manyforge_container_starter_client
      manyforge_roboplan_ros2_control_runtime
      rclcpp::rclcpp
      rclcpp_action::rclcpp_action
      tf2::tf2
      tf2_ros::tf2_ros
      ${std_msgs_TARGETS}
      ${manyforge_perception_interfaces_TARGETS})
    manyforge_register_component_adapter_family(
      manyforge_perception_adapter_family perception)
  else()
    message(STATUS "manyforge_perception_interfaces not found: no perception adapter family")
  endif()

  # The camera (a `kind: camera` model, spec 100 §6.9): one family for every
  # lane; the real lane's driver container is started by the OD-344 container
  # starter, the real and Isaac lanes' camera_info topics are watched.
  find_package(sensor_msgs REQUIRED)
  add_library(manyforge_realsense_adapter_family SHARED
    src/realsense_adapter_family.cpp
    src/camera_component_adapter.cpp
    src/ros_camera_stream_link.cpp)
  target_include_directories(manyforge_realsense_adapter_family PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(manyforge_realsense_adapter_family PRIVATE
    manyforge_container_starter_client
    manyforge_roboplan_ros2_control_runtime
    rclcpp::rclcpp
    ${sensor_msgs_TARGETS})
  manyforge_register_component_adapter_family(
    manyforge_realsense_adapter_family realsense)

  # The assistant (a `kind: assistant` model); its host runs as the
  # component's own process and owns the chat bridge.
  add_library(manyforge_assistant_adapter_family SHARED
    src/assistant_adapter_family.cpp
    src/assistant_component_adapter.cpp
    src/ros_assistant_host_link.cpp)
  target_include_directories(manyforge_assistant_adapter_family PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(manyforge_assistant_adapter_family PRIVATE
    manyforge_roboplan_ros2_control_runtime
    rclcpp::rclcpp
    ${std_msgs_TARGETS})
  manyforge_register_component_adapter_family(
    manyforge_assistant_adapter_family assistant)

  # The vendor and simulator adapter packages build their families against
  # the runtime above.
  foreach(_adapter_package manyforge_xarm_control manyforge_isaac_adapter
      manyforge_occupancy_monitor)
    if(NOT TARGET ${_adapter_package})
      add_subdirectory(
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/${_adapter_package}"
        "${CMAKE_CURRENT_BINARY_DIR}/${_adapter_package}")
    endif()
  endforeach()
  set(MANYFORGE_COMPONENT_ADAPTER_FAMILIES
    manyforge_mock_adapter_family
    manyforge_simulation_adapter_family
    manyforge_pointcloud_adapter_family
    manyforge_realsense_adapter_family
    manyforge_assistant_adapter_family
    manyforge_xarm_adapter_family
    manyforge_isaac_adapter_family
    manyforge_occupancy_map_adapter_family)
  if(TARGET manyforge_io_bank_adapter_family)
    list(APPEND MANYFORGE_COMPONENT_ADAPTER_FAMILIES manyforge_io_bank_adapter_family)
  endif()
  if(TARGET manyforge_data_exchange_adapter_family)
    list(APPEND MANYFORGE_COMPONENT_ADAPTER_FAMILIES manyforge_data_exchange_adapter_family)
  endif()
  if(TARGET manyforge_perception_adapter_family)
    list(APPEND MANYFORGE_COMPONENT_ADAPTER_FAMILIES manyforge_perception_adapter_family)
  endif()
endif()

add_library(manyforge_roboplan_worker_protocol STATIC
  src/roboplan_worker_protocol.cpp)
target_include_directories(manyforge_roboplan_worker_protocol
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(manyforge_roboplan_worker_protocol PUBLIC
  manyforge_roboplan_planner_backend)

add_library(manyforge_roboplan_process_candidate_client
  src/process_contained_candidate_client.cpp)
target_include_directories(manyforge_roboplan_process_candidate_client
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(manyforge_roboplan_process_candidate_client
  PUBLIC
    manyforge_roboplan_planner_backend
  PRIVATE
    manyforge_collision
    manyforge_roboplan_child_spawn_thread
    manyforge_roboplan_worker_protocol
    Threads::Threads)

# The occupancy map codec (OD-649). It links the cmeel OctoMap that Coal
# links, never the apt liboctomap: an octomap::OcTree crosses into coal::OcTree.
# Built without its package-local tests, like the other embedded packages.
if(NOT TARGET manyforge_occupancy_map)
  set(_MANYFORGE_ROBOPLAN_BUILD_TESTING "${BUILD_TESTING}")
  cmake_policy(PUSH)
  cmake_policy(SET CMP0077 NEW)
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_occupancy_map"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_occupancy_map")
  cmake_policy(POP)
  set(BUILD_TESTING "${_MANYFORGE_ROBOPLAN_BUILD_TESTING}")
  unset(_MANYFORGE_ROBOPLAN_BUILD_TESTING)
endif()

add_executable(manyforge_roboplan_candidate_worker
  src/roboplan_candidate_worker_main.cpp)
target_include_directories(manyforge_roboplan_candidate_worker PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(manyforge_roboplan_candidate_worker PRIVATE
  COAL_DISABLE_HPP_FCL_WARNINGS)
target_link_libraries(manyforge_roboplan_candidate_worker PRIVATE
  manyforge_collision
  manyforge_occupancy_map::manyforge_occupancy_map
  Threads::Threads
  manyforge_roboplan_worker_protocol
  manyforge_roboplan_native_candidate
  manyforge_roboplan_scene_factory)

add_library(manyforge_roboplan_managed_kernel_apply_fence
  src/managed_kernel_apply_fence_owner.cpp)
target_include_directories(manyforge_roboplan_managed_kernel_apply_fence
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
  PRIVATE
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src")
target_link_libraries(manyforge_roboplan_managed_kernel_apply_fence
  PUBLIC manyforge_core
  PRIVATE
    manyforge_component_manager
    manyforge::content_identity
    manyforge_deployment)

add_library(manyforge_roboplan_cell_admission_command_codec
  src/cell_admission_command_codec.cpp)
target_include_directories(manyforge_roboplan_cell_admission_command_codec
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(manyforge_roboplan_cell_admission_command_codec
  PUBLIC manyforge_component_manager manyforge_roboplan_host_error_report manyforge::content_identity
  PRIVATE SQLite::SQLite3)

install(TARGETS manyforge_roboplan_candidate_worker RUNTIME DESTINATION bin)

# The execution host's engine-link routing: element lines, the planner pool
# and the capacities sized from the captured Program (engine-receiver
# contract §1, §2; S1.5). ROS-free.
# S1.6: the pushed facts' publisher (contract §4) is part of it.
# OD-427: the simulator element's requests on the simulator component's
# clients (ISimulationRequests) are part of it too.
# The link schemas (OD-470 (b), (p)): L1's generated catalog, readers and
# encoders. Guarded as manyforge_program_engine adds them.
set(
  MANYFORGE_LINK_SCHEMA_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_link_schema"
  CACHE PATH
  "Path to the link schema package")
if(NOT TARGET manyforge::link_schema)
  if(NOT DEFINED MANYFORGE_LINK_SCHEMA_BUILD_TESTING)
    set(MANYFORGE_LINK_SCHEMA_BUILD_TESTING OFF)
  endif()
  add_subdirectory(
    "${MANYFORGE_LINK_SCHEMA_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_link_schema"
    EXCLUDE_FROM_ALL)
endif()

add_library(manyforge_roboplan_engine_routing STATIC
  src/execution_host_engine_routing.cpp
  src/execution_host_engine_facts.cpp
  src/execution_host_engine_elements.cpp
  src/execution_host_simulation_requests.cpp
  src/execution_host_perception.cpp
  src/execution_host_typed_values.cpp
  # OD-506 (77) S1: the host's own History records of its free text.
  src/execution_host_history_record.cpp)
target_include_directories(manyforge_roboplan_engine_routing
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(manyforge_roboplan_engine_routing
  PUBLIC manyforge_core manyforge_roboplan_host_error_report
    manyforge::engine_link manyforge::link_schema
    manyforge::link_schema_canonical manyforge::content_identity Threads::Threads)

if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
  # The host's units, compiled once with the installed host's flags and
  # shared with its test variants below. The common units read no fixture
  # macro; the production units read one (directly or through
  # ros_host_composition.hpp), so each fixture compiles its own copies.
  add_library(manyforge_ros2_control_execution_host_common_objects OBJECT
    src/product_backed_runtime_participant_resolver.cpp
    src/sealed_program_execution_capture.cpp
    src/execution_host_posix.cpp
    src/execution_host_commands.cpp
    src/execution_host_responses.cpp
    src/execution_host_scene_bridge.cpp
    src/execution_host_planning_jobs.cpp
    src/applied_program_owner_reader.cpp
    src/selected_program_products.cpp
    src/host_io_output_channels.cpp
    src/signal_recorder_lane.cpp)
  add_library(manyforge_ros2_control_execution_host_production_objects OBJECT
    src/managed_projection_registry.cpp
    src/execution_host_surface.cpp
      src/execution_host_surface_engine.cpp
      src/execution_host_urgent_links.cpp
    src/applied_program_blackboard_installation.cpp
    src/applied_global_io_rule_installation.cpp
    src/host_io_provider_installation.cpp
    src/ros_host_composition.cpp
    src/ros_managed_runtime_host.cpp)
  foreach(_MANYFORGE_HOST_OBJECTS
      manyforge_ros2_control_execution_host_common_objects
      manyforge_ros2_control_execution_host_production_objects)
    # Same flags as the executables: -fPIE, not an OBJECT library's -fPIC.
    set_target_properties(${_MANYFORGE_HOST_OBJECTS} PROPERTIES
      POSITION_INDEPENDENT_CODE OFF)
    target_compile_options(${_MANYFORGE_HOST_OBJECTS} PRIVATE
      ${CMAKE_CXX_COMPILE_OPTIONS_PIE})
    target_include_directories(${_MANYFORGE_HOST_OBJECTS} PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src")
    target_compile_definitions(${_MANYFORGE_HOST_OBJECTS} PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS
      MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1)
    target_link_libraries(${_MANYFORGE_HOST_OBJECTS} PRIVATE
      manyforge_roboplan_managed_kernel_apply_fence
      manyforge_deployment_program_io_condition_compiler
      manyforge_roboplan_cell_admission_command_codec
      manyforge_roboplan_ros2_control_runtime
      manyforge_roboplan_process_candidate_client
      manyforge_roboplan_occupancy_host
      manyforge_roboplan_retained_consumer
      manyforge_roboplan_scene_factory
      manyforge_component_manager
      manyforge::content_identity
      manyforge::private_stream
      manyforge::engine_link
      manyforge_roboplan_engine_routing
      manyforge::scene
      manyforge::scene_value_codec
      manyforge_deployment
      manyforge::persistence
      SQLite::SQLite3
      Threads::Threads)
  endforeach()

  add_executable(manyforge_ros2_control_execution_host
    $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>
    $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_production_objects>
    src/ros_execution_host_main.cpp)
  target_include_directories(manyforge_ros2_control_execution_host PRIVATE
    "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src")
  target_compile_definitions(manyforge_ros2_control_execution_host PRIVATE
    COAL_DISABLE_HPP_FCL_WARNINGS
    MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1)
  target_link_libraries(manyforge_ros2_control_execution_host PRIVATE
    manyforge_roboplan_managed_kernel_apply_fence
    manyforge_deployment_program_io_condition_compiler
    manyforge_roboplan_cell_admission_command_codec
    manyforge_roboplan_ros2_control_runtime
    manyforge_roboplan_process_candidate_client
    manyforge_roboplan_occupancy_host
    manyforge_roboplan_retained_consumer
    manyforge_roboplan_scene_factory
    manyforge_component_manager
    manyforge::content_identity
    manyforge::private_stream
    manyforge::engine_link
    manyforge_roboplan_engine_routing
    manyforge::scene
    manyforge::scene_value_codec
    manyforge_deployment
    manyforge::persistence
    SQLite::SQLite3
    Threads::Threads)
  # The host loads the adapter families at run time; building it builds them.
  add_dependencies(manyforge_ros2_control_execution_host
    ${MANYFORGE_COMPONENT_ADAPTER_FAMILIES})
  install(TARGETS manyforge_ros2_control_execution_host
    RUNTIME DESTINATION bin)
  message(STATUS
    "manyforge_roboplan retained runtime: ros2_control execution is selected")
else()
  message(STATUS
    "manyforge_roboplan retained runtime: no execution host is selected in this build")
endif()

# Tests
if(BUILD_TESTING)
  enable_testing()
  find_package(GTest QUIET)
  if(GTest_FOUND)
    include(GoogleTest)
    find_package(roboplan_example_models REQUIRED)
    # The link schemas' test-only JSON view (frames written from JSON in the
    # host's command and reply tests), from the link schema package's test
    # sources (its own target exists only with its tests on).
    if(TARGET manyforge_link_schema_json_view)
      add_library(manyforge_roboplan_link_json_view ALIAS manyforge_link_schema_json_view)
    else()
      add_library(manyforge_roboplan_link_json_view STATIC
        "${MANYFORGE_LINK_SCHEMA_SOURCE_DIR}/test/json_view.cpp")
      target_include_directories(manyforge_roboplan_link_json_view PUBLIC
        "${MANYFORGE_LINK_SCHEMA_SOURCE_DIR}/test")
      target_link_libraries(manyforge_roboplan_link_json_view PUBLIC
        manyforge::link_schema_canonical)
    endif()

    if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
      # Each test process runs in its own ROS domain (Fast DDS #6599).
      # ROS 2's run_rmw_isolated (the ament_cmake_ros isolation runner) holds
      # a free domain 1..101 for the process; LOCALHOST keeps test containers
      # on one Docker bridge apart. CMake 3.28 has no TEST_LAUNCHER;
      # add_test and gtest_discover_tests prepend this to every test command.
      find_program(MANYFORGE_RUN_RMW_ISOLATED run_rmw_isolated
        PATHS ENV AMENT_PREFIX_PATH
        PATH_SUFFIXES lib/rmw_test_fixture_implementation
        NO_DEFAULT_PATH REQUIRED)
      set(CMAKE_CROSSCOMPILING_EMULATOR
        env ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST "${MANYFORGE_RUN_RMW_ISOLATED}")

    # Test-only variant of the exact ROS transport host. It joins the real
    # addressed C++ pick/place planning owner to deterministic subordinate
    # ports so the Python/headless/Behavior/Composer process path can be
    # qualified without introducing a second production scene or runtime
    # owner. The installed host above never compiles this fixture.
    add_executable(manyforge_ros2_control_execution_host_pick_place_planning_fixture
      $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>
      src/managed_projection_registry.cpp
      src/execution_host_surface.cpp
      src/execution_host_surface_engine.cpp
      src/execution_host_urgent_links.cpp
      src/applied_program_blackboard_installation.cpp
      src/applied_global_io_rule_installation.cpp
      src/host_io_provider_installation.cpp
      src/ros_host_composition.cpp
      src/ros_managed_runtime_host.cpp
      src/ros_execution_host_main.cpp
      test/focused_pick_place_planning_fixture.cpp)
    target_include_directories(
      manyforge_ros2_control_execution_host_pick_place_planning_fixture PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/test")
    target_compile_definitions(
      manyforge_ros2_control_execution_host_pick_place_planning_fixture PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS
      MANYFORGE_ENABLE_FOCUSED_PICK_PLACE_PLANNING_FIXTURE=1
      MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1)
    target_link_libraries(
      manyforge_ros2_control_execution_host_pick_place_planning_fixture PRIVATE
      manyforge_roboplan_managed_kernel_apply_fence
      manyforge_deployment_program_io_condition_compiler
      manyforge_roboplan_cell_admission_command_codec
      manyforge_roboplan_ros2_control_runtime
      manyforge_roboplan_process_candidate_client
      manyforge_roboplan_occupancy_host
      manyforge_roboplan_retained_consumer
      manyforge_roboplan_scene_factory
      manyforge_component_manager
      manyforge::content_identity
      manyforge::private_stream
      manyforge::engine_link
      manyforge_roboplan_engine_routing
      manyforge::scene
      manyforge::scene_value_codec
      manyforge_deployment
      manyforge::persistence
      SQLite::SQLite3
      Threads::Threads)

    # Test-only build of the native host at the real projection-construction
    # boundary. The projection source is compiled directly into this one
    # executable so its barrier/failure definition can never reach either
    # installed host or the ordinary collision-projection library. Its product
    # output name lives in a dedicated directory consumed only by the focused
    # native adapter cases that request injection.
    add_executable(manyforge_ros2_control_execution_host_projection_fixture
      $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>
      src/managed_projection_registry.cpp
      src/execution_host_surface.cpp
      src/execution_host_surface_engine.cpp
      src/execution_host_urgent_links.cpp
      src/applied_program_blackboard_installation.cpp
      src/applied_global_io_rule_installation.cpp
      src/host_io_provider_installation.cpp
      src/ros_host_composition.cpp
      src/ros_managed_runtime_host.cpp
      src/ros_execution_host_main.cpp
      src/retained_planner_scene_projection.cpp)
    set_target_properties(
      manyforge_ros2_control_execution_host_projection_fixture PROPERTIES
      OUTPUT_NAME manyforge_ros2_control_execution_host
      RUNTIME_OUTPUT_DIRECTORY
        "${CMAKE_CURRENT_BINARY_DIR}/ros_projection_host_fixture")
    target_include_directories(
      manyforge_ros2_control_execution_host_projection_fixture PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src")
    target_compile_definitions(
      manyforge_ros2_control_execution_host_projection_fixture PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS
      MANYFORGE_ENABLE_NATIVE_PROJECTION_CONSTRUCTION_TEST_BOUNDARY=1
      MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1)
    target_link_libraries(
      manyforge_ros2_control_execution_host_projection_fixture PRIVATE
      manyforge_roboplan_managed_kernel_apply_fence
      manyforge_deployment_program_io_condition_compiler
      manyforge_roboplan_cell_admission_command_codec
      manyforge_roboplan_ros2_control_runtime
      manyforge_roboplan_process_candidate_client
      manyforge_roboplan_occupancy_host
      manyforge_roboplan_retained_consumer
      manyforge_roboplan_scene_factory
      manyforge_component_manager
      manyforge::content_identity
      manyforge::private_stream
      manyforge::engine_link
      manyforge_roboplan_engine_routing
      manyforge::scene
      manyforge::scene_value_codec
      manyforge_deployment
      manyforge::persistence
      SQLite::SQLite3
      Threads::Threads)
    add_dependencies(manyforge_ros2_control_execution_host_projection_fixture
      manyforge_roboplan_candidate_worker)
    add_custom_command(
      TARGET manyforge_ros2_control_execution_host_projection_fixture POST_BUILD
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "$<TARGET_FILE:manyforge_roboplan_candidate_worker>"
        "$<TARGET_FILE_DIR:manyforge_ros2_control_execution_host_projection_fixture>/$<TARGET_FILE_NAME:manyforge_roboplan_candidate_worker>"
      VERBATIM)

    endif() # ROS execution host fixture variants

    if(NOT TARGET manyforge_collision)
      message(FATAL_ERROR
        "Retained collision projection requires the authoritative "
        "collision consumer target")
    endif()

    set(MANYFORGE_GTEST_TIMEOUT_SECONDS "60" CACHE STRING
        "Per-test timeout for manyforge_roboplan gtest cases")


    add_executable(test_mock_boolean_output_provider
      test/test_mock_boolean_output_provider.cpp)
    target_link_libraries(test_mock_boolean_output_provider PRIVATE
      manyforge_mock_boolean_output_provider GTest::gtest_main)
    add_executable(test_mock_boolean_input_provider
      test/test_mock_boolean_input_provider.cpp)
    target_link_libraries(test_mock_boolean_input_provider PRIVATE
      manyforge_mock_boolean_input_provider GTest::gtest_main)
    gtest_discover_tests(test_mock_boolean_input_provider
      PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

    # The I/O write model with a fake adapter per capability set (§11.10).
    add_executable(test_io_write_model
      test/test_io_write_model.cpp
      test/test_io_anomaly_history.cpp
      test/test_io_bank_tracker.cpp)
    target_link_libraries(test_io_write_model PRIVATE
      manyforge_io_write_model GTest::gtest_main)
    gtest_discover_tests(test_io_write_model
      PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

    # The device tick of the I/O write model and its hand-off latency
    # (OD-498 (h)).
    add_executable(test_io_device_tick
      test/test_io_device_tick.cpp)
    target_link_libraries(test_io_device_tick PRIVATE
      manyforge_io_write_model manyforge_roboplan_execution_host_support GTest::gtest_main)
    gtest_discover_tests(test_io_device_tick
      PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

    # The loop-back I/O device (Mock and Isaac lanes, OD-494 (9)).
    add_executable(test_io_loop_back_device
      test/test_io_loop_back_device.cpp)
    target_link_libraries(test_io_loop_back_device PRIVATE
      manyforge_io_write_model GTest::gtest_main)
    gtest_discover_tests(test_io_loop_back_device
      PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

    # The occupancy map's collision source and its release (OD-649).
    add_executable(test_occupancy_map_collision_source
      test/test_occupancy_map_collision_source.cpp)
    target_compile_definitions(test_occupancy_map_collision_source PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS)
    target_link_libraries(test_occupancy_map_collision_source PRIVATE
      manyforge_roboplan_collision_projection
      manyforge_occupancy_map::manyforge_occupancy_map
      Threads::Threads GTest::gtest_main)
    gtest_discover_tests(test_occupancy_map_collision_source
      PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

    # The occupancy map's mask from the retained geometry (OD-649).
    add_executable(test_occupancy_mask_builder test/test_occupancy_mask_builder.cpp)
    target_compile_definitions(test_occupancy_mask_builder PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS)
    target_link_libraries(test_occupancy_mask_builder PRIVATE
      manyforge_roboplan_collision_projection GTest::gtest_main)
    gtest_discover_tests(test_occupancy_mask_builder
      PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

    # The host's mask protocol and planner encoding (OD-649).
    add_executable(test_occupancy_map_host test/test_occupancy_map_host.cpp)
    target_link_libraries(test_occupancy_map_host PRIVATE
      manyforge_roboplan_occupancy_host Threads::Threads GTest::gtest_main)
    gtest_discover_tests(test_occupancy_map_host
      PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

    add_executable(test_geometric_contact_input_provider
      test/test_geometric_contact_input_provider.cpp)
    target_link_libraries(test_geometric_contact_input_provider PRIVATE
      manyforge_geometric_contact_input_provider GTest::gtest_main)
    gtest_discover_tests(test_geometric_contact_input_provider
      PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

    add_executable(test_execution_host_support
      test/test_execution_host_support.cpp)
    target_link_libraries(test_execution_host_support PRIVATE
      manyforge_roboplan_execution_host_support GTest::gtest_main)

    add_executable(test_direct_control_manual_runs
      test/test_direct_control_manual_runs.cpp)
    target_include_directories(test_direct_control_manual_runs PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_direct_control_manual_runs PRIVATE
      GTest::gtest_main)

    add_executable(test_controller_robot_description
      test/test_controller_robot_description.cpp)
    target_compile_definitions(test_controller_robot_description PRIVATE
      MANYFORGE_TEST_REPOSITORY_ROOT="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}")
    target_link_libraries(test_controller_robot_description PRIVATE
      manyforge_roboplan_controller_robot_description EXPAT::EXPAT
      GTest::gtest_main)

    add_executable(test_controller_launch_artifacts
      test/test_controller_launch_artifacts.cpp)
    target_compile_definitions(test_controller_launch_artifacts PRIVATE
      MANYFORGE_TEST_REPOSITORY_ROOT="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}")
    target_link_libraries(test_controller_launch_artifacts PRIVATE
      manyforge_roboplan_controller_launch_artifacts
      manyforge_core manyforge::content_identity GTest::gtest_main)

    add_executable(test_controller_launch_process
      test/test_controller_launch_process.cpp
      test/test_pose_source_launch.cpp)
    target_compile_definitions(test_controller_launch_process PRIVATE
      MANYFORGE_TEST_REPOSITORY_ROOT="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}")
    target_link_libraries(test_controller_launch_process PRIVATE
      manyforge_roboplan_controller_launch_process
      manyforge_roboplan_execution_host_support
      manyforge_core manyforge::content_identity GTest::gtest_main)
    if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
      target_sources(test_controller_launch_process PRIVATE
        src/ros_host_composition.cpp src/execution_host_posix.cpp
        src/execution_host_commands.cpp
        src/product_backed_runtime_participant_resolver.cpp
        src/sealed_program_execution_capture.cpp)
      target_compile_definitions(test_controller_launch_process PRIVATE MANYFORGE_TEST_RETIRED_COMPOSITION)
      target_link_libraries(test_controller_launch_process PRIVATE manyforge::private_stream)
      target_include_directories(test_controller_launch_process PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
      target_link_libraries(test_controller_launch_process PRIVATE
        manyforge_roboplan_ros2_control_runtime manyforge_roboplan_retained_consumer
        manyforge_roboplan_cell_admission_command_codec
        manyforge_core_sqlite_operation_journal manyforge_deployment manyforge_component_manager
        manyforge::scene_value_codec manyforge::private_stream SQLite::SQLite3 Threads::Threads)
    endif()

    add_executable(test_cell_admission_command_codec
      test/test_cell_admission_command_codec.cpp)
    target_link_libraries(test_cell_admission_command_codec PRIVATE
      manyforge_roboplan_cell_admission_command_codec manyforge_roboplan_link_json_view
      GTest::gtest_main)

    # The projection registry compiled alone, behind an injected asset source
    # and clock; the installed hosts compile the same source unit.
    add_executable(test_managed_projection_registry
      src/managed_projection_registry.cpp
      test/test_managed_projection_registry.cpp)
    target_include_directories(test_managed_projection_registry PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src")
    target_compile_definitions(test_managed_projection_registry PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS)
    target_link_libraries(test_managed_projection_registry PRIVATE
      manyforge_roboplan_collision_projection
      manyforge_roboplan_retained_consumer
      manyforge_component_manager
      manyforge_deployment
      GTest::gtest_main
      Threads::Threads)

    # Bounded qualification-only evidence capture. It is deliberately not a
    # production target and supplies no planner, factory, scene, execution, or
    # gripper implementation.
    add_library(manyforge_roboplan_planning_evidence STATIC
      src/roboplan_planning_qualification.cpp)
    target_include_directories(manyforge_roboplan_planning_evidence PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
    target_link_libraries(manyforge_roboplan_planning_evidence
      PUBLIC manyforge_core
      PRIVATE Threads::Threads)

    add_library(manyforge_roboplan_planner_options_contract INTERFACE)
    target_include_directories(
      manyforge_roboplan_planner_options_contract INTERFACE
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
      $<INSTALL_INTERFACE:include>)
    target_link_libraries(
      manyforge_roboplan_planner_options_contract INTERFACE
      manyforge_core
      roboplan::roboplan
      roboplan_rrt::roboplan_rrt
      roboplan_simple_ik::roboplan_simple_ik)

    add_executable(test_roboplan_planning_qualification
      test/test_roboplan_planning_qualification.cpp)
    target_include_directories(test_roboplan_planning_qualification PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
    target_link_libraries(test_roboplan_planning_qualification PRIVATE
      manyforge_roboplan_planning_evidence GTest::gtest_main)

    add_executable(test_roboplan_planner_options
      test/test_roboplan_planner_options.cpp)
    target_link_libraries(test_roboplan_planner_options PRIVATE
      manyforge_roboplan_planner_options_contract GTest::gtest_main)

    add_executable(test_cartesian_planning_contract
      test/test_cartesian_planning_contract.cpp)
    target_compile_definitions(test_cartesian_planning_contract PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS)
    target_link_libraries(test_cartesian_planning_contract PRIVATE
      manyforge_roboplan_planning_contracts GTest::gtest_main)

    add_executable(test_roboplan_candidate_computer
      test/test_roboplan_candidate_computer.cpp)
    target_compile_definitions(test_roboplan_candidate_computer PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS
      MANYFORGE_TEST_REPOSITORY_ROOT="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}")
    target_link_libraries(test_roboplan_candidate_computer PRIVATE
      manyforge_roboplan_native_candidate
      roboplan_example_models::roboplan_example_models
      roboplan_toppra::roboplan_toppra
      GTest::gtest_main)

    add_executable(test_roboplan_blend_corner
      test/test_roboplan_blend_corner.cpp)
    target_compile_definitions(test_roboplan_blend_corner PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS)
    target_link_libraries(test_roboplan_blend_corner PRIVATE
      manyforge_roboplan_native_candidate
      roboplan_example_models::roboplan_example_models
      GTest::gtest_main)

    add_executable(test_roboplan_planner_backend
      test/test_roboplan_planner_backend.cpp)
    target_include_directories(test_roboplan_planner_backend PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(test_roboplan_planner_backend PRIVATE
      manyforge_roboplan_planner_backend GTest::gtest_main)

    add_executable(test_retained_backends
      test/test_retained_backends.cpp)
    target_include_directories(test_retained_backends PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
    target_include_directories(test_retained_backends SYSTEM PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test")
    target_link_libraries(test_retained_backends PRIVATE
      manyforge_roboplan_native_gripper
      manyforge_roboplan_execution_host
      GTest::gtest_main)
    if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
      target_link_libraries(test_retained_backends PRIVATE
        manyforge_roboplan_ros2_control_runtime)
    endif()

    if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
      add_executable(test_ros_boolean_output_provider
        test/test_ros_boolean_output_provider.cpp)
      target_link_libraries(test_ros_boolean_output_provider PRIVATE
        manyforge_ros_boolean_output_provider manyforge_ros2_control_execution GTest::gtest_main)

      # Isolated OD55 timing build: only this binary instruments GPIO leaves.
      add_executable(test_od55_gpio_leaf_timing
        test/test_ros_boolean_output_provider.cpp src/ros_boolean_output_provider.cpp
        src/ros_boolean_io_device.cpp)
      target_compile_definitions(test_od55_gpio_leaf_timing PRIVATE MANYFORGE_LEAF_TIMING)
      target_include_directories(test_od55_gpio_leaf_timing PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
      target_link_libraries(test_od55_gpio_leaf_timing PRIVATE
        manyforge_core manyforge_io_write_model rclcpp::rclcpp ${std_srvs_TARGETS} ${control_msgs_TARGETS}
        Threads::Threads manyforge_ros2_control_execution GTest::gtest_main)
      add_test(NAME od55_gpio_leaf_recovery_cut
        COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR}
          $<TARGET_FILE:test_od55_gpio_leaf_timing>
          --gtest_filter=RosBooleanOutputProviderTest.GpioRecoveryCopiesInflightAndFencesQueuedWrite)
      set_tests_properties(od55_gpio_leaf_recovery_cut PROPERTIES TIMEOUT 30)
      add_test(NAME od55_service_disable_during_send
        COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR}
          $<TARGET_FILE:test_od55_gpio_leaf_timing>
          --gtest_filter=RosBooleanOutputProviderTest.ServiceDisableDoesNotWaitForAdmittedSend)
      set_tests_properties(od55_service_disable_during_send PROPERTIES TIMEOUT 30)
      add_test(NAME od55_service_leaf_deadline
        COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR}
          $<TARGET_FILE:test_od55_gpio_leaf_timing>
          --gtest_filter=RosBooleanOutputProviderTest.ServiceLeafWaitPastDeadlineIsKnownUnsent)
      set_tests_properties(od55_service_leaf_deadline PROPERTIES TIMEOUT 30)
      add_test(NAME od55_gpio_leaf_timing
        COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR}
          $<TARGET_FILE:test_od55_gpio_leaf_timing>
          --gtest_filter=RosBooleanOutputProviderTest.GpioLeafTimingConcurrentWriters)
      set_tests_properties(od55_gpio_leaf_timing PROPERTIES TIMEOUT 120)

      add_executable(test_ros_boolean_input_provider
        test/test_ros_boolean_input_provider.cpp)
      target_link_libraries(test_ros_boolean_input_provider PRIVATE
        manyforge_ros_boolean_input_provider manyforge_ros2_control_execution GTest::gtest_main)

      add_executable(test_ros_mapped_boolean_input_provider
        test/test_ros_mapped_boolean_input_provider.cpp)
      target_link_libraries(test_ros_mapped_boolean_input_provider PRIVATE
        manyforge_ros_boolean_input_provider manyforge_ros2_control_execution GTest::gtest_main)

      add_executable(test_retained_ros2_control_backend_factory
        test/test_retained_ros2_control_backend_factory.cpp
        test/test_retained_tool_context.cpp
        src/ros_host_composition.cpp
        src/execution_host_posix.cpp
        src/execution_host_commands.cpp
        src/product_backed_runtime_participant_resolver.cpp
        src/sealed_program_execution_capture.cpp)
      target_include_directories(test_retained_ros2_control_backend_factory PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
      target_link_libraries(test_retained_ros2_control_backend_factory PRIVATE
        manyforge::private_stream
        manyforge_roboplan_ros2_control_runtime
        manyforge_roboplan_execution_host_support
        manyforge_roboplan_controller_launch_process
        manyforge_roboplan_retained_consumer
        manyforge_roboplan_cell_admission_command_codec
        manyforge_core_sqlite_operation_journal
        manyforge_deployment manyforge_component_manager manyforge_core
        manyforge::content_identity manyforge::scene_value_codec
        manyforge::private_stream SQLite::SQLite3 Threads::Threads
        GTest::gtest_main)
      gtest_discover_tests(test_retained_ros2_control_backend_factory)

      # Runtime handle, controller switching and binding epochs against
      # in-process ROS stand-ins.
      add_executable(test_retained_ros2_control_runtime_handle
        test/test_io_provider_lifecycle_product.cpp
        test/test_simulated_plc_readiness.cpp
        test/test_retained_ros2_control_runtime_handle.cpp)
      target_include_directories(test_retained_ros2_control_runtime_handle PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/test"
        "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/src")
      target_link_libraries(test_retained_ros2_control_runtime_handle PRIVATE
        manyforge_component_manager
        manyforge_roboplan_ros2_control_runtime
        manyforge_roboplan_execution_host_support
        manyforge_deployment_canonical_package_generator
        GTest::gtest_main)
      # The display-joints case publishes a vendor joint topic.
      find_package(xarm_msgs REQUIRED)
      target_link_libraries(test_retained_ros2_control_runtime_handle PRIVATE
        ${xarm_msgs_TARGETS})
      gtest_discover_tests(test_retained_ros2_control_runtime_handle
        PROPERTIES TIMEOUT 120)

      # Real addressed Kernel + the Core participant over the real JTC adapter
      # against an in-process trajectory controller (requires a ROS 2 runtime).
      if(TARGET manyforge_ros2_control_leaf_timing_test_support)
        # Isolated test only: use the instrumented adapter while retaining the
        # real runtime handle, addressed Kernel, and SQLite journal fixture.
        add_executable(test_retained_motion_leaf_timing
          test/test_retained_motion_leaf_timing.cpp
          src/ros_host_composition.cpp
          src/execution_host_posix.cpp
          src/execution_host_commands.cpp
          src/product_backed_runtime_participant_resolver.cpp
          src/sealed_program_execution_capture.cpp)
        target_include_directories(test_retained_motion_leaf_timing PRIVATE
          "${CMAKE_CURRENT_SOURCE_DIR}/src"
          "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
        target_include_directories(test_retained_motion_leaf_timing SYSTEM PRIVATE
          "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test")
        target_compile_definitions(test_retained_motion_leaf_timing PRIVATE
          MANYFORGE_LEAF_TIMING
          MANYFORGE_CORE_TEST_GOLDEN_DIR="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test/golden")
        target_link_libraries(test_retained_motion_leaf_timing PRIVATE
          manyforge::private_stream
          manyforge_ros2_control_leaf_timing_test_support
          manyforge_roboplan_ros2_control_runtime
          manyforge_roboplan_execution_host_support
          manyforge_roboplan_controller_launch_process
          manyforge_roboplan_retained_consumer
          manyforge_roboplan_cell_admission_command_codec
          manyforge_deployment manyforge_component_manager manyforge_core
          manyforge::content_identity manyforge::scene_value_codec
          manyforge::private_stream SQLite::SQLite3 Threads::Threads
          manyforge_core_sqlite_operation_journal GTest::gtest_main)
        add_test(NAME retained_motion_leaf_timing
          COMMAND test_retained_motion_leaf_timing --gtest_filter=RetainedMotionLeafTiming.*)
        set_tests_properties(retained_motion_leaf_timing PROPERTIES TIMEOUT 30)
      endif()

      add_executable(test_ros2_control_kernel_stop_integration
        test/test_ros2_control_kernel_stop_integration.cpp)
      target_include_directories(test_ros2_control_kernel_stop_integration PRIVATE
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
      target_include_directories(test_ros2_control_kernel_stop_integration SYSTEM PRIVATE
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test")
      target_link_libraries(test_ros2_control_kernel_stop_integration PRIVATE
        manyforge_roboplan_ros2_control_runtime
        manyforge_roboplan_execution_host_support
        manyforge_core_sqlite_operation_journal
        GTest::gtest_main)
      gtest_discover_tests(test_ros2_control_kernel_stop_integration
        PROPERTIES TIMEOUT 120)

      add_executable(test_passive_component_adapter
        test/test_passive_component_adapter.cpp)
      target_link_libraries(test_passive_component_adapter PRIVATE
        manyforge_roboplan_ros2_control_runtime GTest::gtest_main)
      gtest_discover_tests(test_passive_component_adapter
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      add_executable(test_simulator_component_adapter
        test/test_simulator_component_adapter.cpp
        src/simulator_component_adapter.cpp)
      target_include_directories(test_simulator_component_adapter PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include")
      target_link_libraries(test_simulator_component_adapter PRIVATE
        manyforge_core GTest::gtest_main)
      gtest_discover_tests(test_simulator_component_adapter
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      add_executable(test_ros_simulation_control
        test/test_ros_simulation_control.cpp
        src/simulator_component_adapter.cpp
        src/ros_simulation_control.cpp)
      target_include_directories(test_ros_simulation_control PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src")
      target_link_libraries(test_ros_simulation_control PRIVATE
        manyforge_roboplan_ros2_control_runtime rclcpp::rclcpp
        ${simulation_interfaces_TARGETS} GTest::gtest_main)
      gtest_discover_tests(test_ros_simulation_control
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      add_executable(test_ros_adapter_entity_owner
        test/test_ros_adapter_entity_owner.cpp
        src/ros_simulation_control.cpp
        src/ros_pointcloud_bridge_link.cpp
        src/ros_assistant_host_link.cpp)
      target_include_directories(test_ros_adapter_entity_owner PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src")
      target_link_libraries(test_ros_adapter_entity_owner PRIVATE
        manyforge_roboplan_ros2_control_runtime rclcpp::rclcpp
        ${simulation_interfaces_TARGETS} ${std_msgs_TARGETS} GTest::gtest_main)
      gtest_discover_tests(test_ros_adapter_entity_owner
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      add_executable(test_pointcloud_source_adapter
        test/test_pointcloud_source_adapter.cpp
        src/pointcloud_source_adapter.cpp)
      target_include_directories(test_pointcloud_source_adapter PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include")
      target_link_libraries(test_pointcloud_source_adapter PRIVATE
        manyforge_core manyforge::content_identity GTest::gtest_main)
      gtest_discover_tests(test_pointcloud_source_adapter
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      # The shared I/O bank tracker and the `ros_io_bank` component (ROS-free,
      # with a fake link).
      add_executable(test_io_bank_component
        test/test_io_bank_component.cpp
        src/io_bank_component.cpp)
      target_include_directories(test_io_bank_component PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include")
      target_link_libraries(test_io_bank_component PRIVATE
        manyforge_io_write_model GTest::gtest_main)
      gtest_discover_tests(test_io_bank_component
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      add_executable(test_assistant_component_adapter
        test/test_assistant_component_adapter.cpp
        src/assistant_component_adapter.cpp)
      target_include_directories(test_assistant_component_adapter PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include")
      target_link_libraries(test_assistant_component_adapter PRIVATE
        manyforge_core manyforge::content_identity GTest::gtest_main)
      gtest_discover_tests(test_assistant_component_adapter
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      # The registry loads the real Mock and simulation_interfaces family
      # libraries from a test index, and every family of this build tree's
      # index as the execution host does (discovered below, in the host
      # tests' environment).
      list(LENGTH MANYFORGE_COMPONENT_ADAPTER_FAMILIES _MANYFORGE_ADAPTER_FAMILY_COUNT)
      add_executable(test_component_adapter_registry
        test/test_component_adapter_registry.cpp)
      target_compile_definitions(test_component_adapter_registry PRIVATE
        MANYFORGE_MOCK_ADAPTER_FAMILY_LIBRARY="$<TARGET_FILE:manyforge_mock_adapter_family>"
        MANYFORGE_SIMULATION_ADAPTER_FAMILY_LIBRARY="$<TARGET_FILE:manyforge_simulation_adapter_family>"
        MANYFORGE_COMPONENT_ADAPTER_PREFIX="${MANYFORGE_COMPONENT_ADAPTER_PREFIX}"
        MANYFORGE_COMPONENT_ADAPTER_FAMILY_COUNT=${_MANYFORGE_ADAPTER_FAMILY_COUNT})
      add_dependencies(test_component_adapter_registry
        ${MANYFORGE_COMPONENT_ADAPTER_FAMILIES})
      target_link_libraries(test_component_adapter_registry PRIVATE
        manyforge_roboplan_ros2_control_runtime GTest::gtest_main)
    endif()

    add_executable(test_ros2_control_component_state
      test/test_ros2_control_component_state.cpp)
    target_link_libraries(test_ros2_control_component_state PRIVATE
      manyforge_roboplan_ros2_control_component_state GTest::gtest_main)

    add_executable(test_data_exchange_adapter
      test/test_data_exchange_adapter.cpp src/data_exchange_adapter.cpp)
    target_include_directories(test_data_exchange_adapter PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_data_interfaces/include")
    target_link_libraries(test_data_exchange_adapter PRIVATE
      manyforge_roboplan_engine_routing manyforge::content_identity GTest::gtest_main)
    gtest_discover_tests(test_data_exchange_adapter
      PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

    add_executable(test_execution_host_engine_routing
      test/test_execution_host_engine_routing.cpp)
    target_link_libraries(test_execution_host_engine_routing PRIVATE
      manyforge_roboplan_engine_routing GTest::gtest_main)

    add_executable(test_execution_host_engine_facts
      test/test_execution_host_engine_facts.cpp)
    target_link_libraries(test_execution_host_engine_facts PRIVATE
      manyforge_roboplan_engine_routing GTest::gtest_main)
    add_executable(test_execution_host_engine_elements
      test/test_execution_host_engine_elements.cpp)
    target_link_libraries(test_execution_host_engine_elements PRIVATE
      manyforge_roboplan_engine_routing GTest::gtest_main)

    add_executable(test_host_component_runtime
      test/test_host_component_runtime.cpp)
    target_include_directories(test_host_component_runtime PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(test_host_component_runtime PRIVATE
      manyforge_roboplan_execution_host_support manyforge_io_write_model GTest::gtest_main)

    # OD-452: after an unconfirmed Stop the host forwards the robot's next
    # state report; a real Kernel from the core test fixture (which supplies
    # the allocator hooks of this executable).
    add_executable(test_host_stop_unconfirmed_forward
      test/test_host_stop_unconfirmed_forward.cpp)
    target_include_directories(test_host_stop_unconfirmed_forward PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
    target_include_directories(test_host_stop_unconfirmed_forward SYSTEM PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test")
    target_compile_definitions(test_host_stop_unconfirmed_forward PRIVATE
      MANYFORGE_CORE_TEST_GOLDEN_DIR="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test/golden")
    target_link_libraries(test_host_stop_unconfirmed_forward PRIVATE
      manyforge_roboplan_execution_host_support manyforge_core SQLite::SQLite3 GTest::gtest_main)

    add_executable(test_retained_cell_runtime
      test/test_retained_cell_runtime.cpp)
    target_include_directories(test_retained_cell_runtime PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
    target_link_libraries(test_retained_cell_runtime PRIVATE
      manyforge_roboplan_execution_host GTest::gtest_main)
    if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
      target_link_libraries(test_retained_cell_runtime PRIVATE
        manyforge_roboplan_ros2_control_runtime)
      target_compile_definitions(test_retained_cell_runtime PRIVATE
        MANYFORGE_ROS_GRIPPER_CELL_TEST=1)
    endif()

    # Measured geometry of the retained robots, over the prepared dual-robot cell
    # package (`manyforge_dual_robot_cell_bootstrap`, where Deployment tests exist).
    add_executable(test_retained_measured_robot_geometry
      test/test_retained_measured_robot_geometry.cpp)
    target_include_directories(test_retained_measured_robot_geometry PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/test"
      "${CMAKE_CURRENT_SOURCE_DIR}/src"
      "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/test"
      "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/src")
    if(TARGET manyforge_dual_robot_cell_bootstrap)
      add_dependencies(test_retained_measured_robot_geometry
        manyforge_dual_robot_cell_bootstrap)
    endif()
    # The maintained Lite6 Scenario is materialized through the normal
    # activation path (robot and mounted tool as separate components).
    target_compile_definitions(test_retained_measured_robot_geometry PRIVATE
      MANYFORGE_WORKSPACE_ROOT="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}")
    target_link_libraries(test_retained_measured_robot_geometry PRIVATE
      manyforge_preparation_support
      manyforge_component_manager
      manyforge_deployment
      manyforge::deployment_admission
      manyforge_deployment_canonical_package_generator
      GTest::gtest_main)

    add_executable(test_native_stop_qualification_seams
      test/test_native_stop_qualification_seams.cpp)
    target_include_directories(test_native_stop_qualification_seams PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src"
      "${CMAKE_CURRENT_SOURCE_DIR}/test"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
    target_include_directories(test_native_stop_qualification_seams SYSTEM PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test")
    target_link_libraries(test_native_stop_qualification_seams PRIVATE
      manyforge_core
      manyforge_roboplan_native_state_projection
      GTest::gtest_main)

    if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
      add_executable(test_host_io_signal_runtime
        test/test_host_io_signal_runtime.cpp)
      target_include_directories(test_host_io_signal_runtime PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src")
      target_link_libraries(test_host_io_signal_runtime PRIVATE
        manyforge_roboplan_ros2_control_runtime
        manyforge_core manyforge_deployment manyforge_component_manager
        manyforge_mock_boolean_input_provider manyforge_ros_boolean_input_provider
        GTest::gtest_main)
      gtest_discover_tests(test_host_io_signal_runtime
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      add_executable(test_host_io_output_channels
        test/test_host_io_output_channels.cpp src/host_io_output_channels.cpp)
      target_include_directories(test_host_io_output_channels PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/src")
      target_link_libraries(test_host_io_output_channels PRIVATE
        manyforge_core manyforge_mock_boolean_output_provider
        manyforge_ros_boolean_output_provider manyforge_ros2_control_execution manyforge_deployment
        manyforge_roboplan_controller_launch_artifacts
        manyforge_deployment_canonical_package_generator GTest::gtest_main)
      gtest_discover_tests(test_host_io_output_channels
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      add_executable(test_host_io_provider_installation
        test/test_host_io_provider_installation.cpp
        test/test_execution_host_arguments.cpp
        test/test_host_composition_members.cpp
        test/test_retired_composition.cpp
        test/test_applied_program_blackboard_context.cpp
        test/test_applied_global_io_rule_installation.cpp
        test/test_global_rule_event_responses.cpp
        test/test_io_rule_result_responses.cpp
        test/test_host_rule_evidence_wakeup.cpp
        test/test_io_liveness_responses.cpp
        test/test_runtime_collision_checks_response.cpp
        test/test_program_blackboard_command_codec.cpp
        test/test_planning_job_table.cpp
        src/execution_host_planning_jobs.cpp
        src/execution_host_responses.cpp
        src/ros_host_composition.cpp
        src/host_io_provider_installation.cpp
        src/host_io_output_channels.cpp
        src/applied_program_blackboard_installation.cpp
        src/applied_global_io_rule_installation.cpp
        src/selected_program_products.cpp
        src/applied_program_owner_reader.cpp
        src/product_backed_runtime_participant_resolver.cpp
        src/sealed_program_execution_capture.cpp
        src/execution_host_commands.cpp
        src/execution_host_posix.cpp)
      target_include_directories(test_host_io_provider_installation PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include"
        "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/src")
      get_target_property(_MANYFORGE_PROGRAM_CAPTURE_BINARY_DIR
        manyforge_prepare_activation BINARY_DIR)
      target_compile_definitions(test_host_io_provider_installation PRIVATE
        MANYFORGE_PROGRAM_CAPTURE_PACKAGE_ROOT="${_MANYFORGE_PROGRAM_CAPTURE_BINARY_DIR}/program_capture_package")
      target_link_libraries(test_host_io_provider_installation PRIVATE
        manyforge_roboplan_ros2_control_runtime
        manyforge_roboplan_controller_launch_process
        manyforge_roboplan_retained_consumer
        manyforge_roboplan_cell_admission_command_codec
        manyforge_roboplan_occupancy_host
        manyforge_deployment_program_io_condition_compiler
        manyforge_deployment_canonical_package_generator
        manyforge_deployment manyforge_component_manager manyforge_core
        manyforge_core_sqlite_operation_journal
        manyforge::content_identity manyforge::scene_value_codec
        manyforge::private_stream manyforge_roboplan_link_json_view
        SQLite::SQLite3 Threads::Threads GTest::gtest_main)
      add_dependencies(test_host_io_provider_installation
        manyforge_prepare_activation)
      gtest_discover_tests(test_host_io_provider_installation
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS}
          FIXTURES_REQUIRED ProgramCapturePackage)
      # Produce the prepared activation here only when the Deployment
      # package's own fixture test (a superset, same directory) is not part of
      # this build's tests: two setups would rewrite one package directory.
      if(NOT TARGET test_program_contract)
        add_test(NAME ProgramCapturePackage
          COMMAND "${CMAKE_COMMAND}" -E env
            "PYTHONPATH=${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_behavior:${_MANYFORGE_REPOSITORY_SOURCE_ROOT}"
            "${Python3_EXECUTABLE}"
            "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/test/produce_activation_package.py"
            --tool "$<TARGET_FILE:manyforge_prepare_activation>"
            --workspace "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}"
            --package-root "${_MANYFORGE_PROGRAM_CAPTURE_BINARY_DIR}/program_capture_package"
            --scenario "examples/mock_lite6_pick_and_place.scenario=lite6_pick_place_cell")
        set_tests_properties(ProgramCapturePackage PROPERTIES
          FIXTURES_SETUP ProgramCapturePackage TIMEOUT 120)
      endif()

      # The real command surface with the host's sources (no main), served
      # over its ordinary socket: the output lane.
      add_executable(test_execution_host_io_output_lane
        test/test_execution_host_io_output_lane.cpp
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_production_objects>)
      target_include_directories(test_execution_host_io_output_lane PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
      target_compile_definitions(test_execution_host_io_output_lane PRIVATE
        COAL_DISABLE_HPP_FCL_WARNINGS
        MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1)
      target_link_libraries(test_execution_host_io_output_lane PRIVATE
        manyforge_roboplan_managed_kernel_apply_fence
        manyforge_deployment_program_io_condition_compiler
        manyforge_roboplan_cell_admission_command_codec
        manyforge_roboplan_ros2_control_runtime
        manyforge_roboplan_process_candidate_client
        manyforge_roboplan_occupancy_host
        manyforge_roboplan_retained_consumer
        manyforge_roboplan_scene_factory
        manyforge_component_manager
        manyforge::content_identity
        manyforge::private_stream
        manyforge::engine_link
        manyforge_roboplan_engine_routing
        manyforge::scene
        manyforge::scene_value_codec
        manyforge_deployment
        manyforge::persistence
        # After the Core libraries: its schema include directory has no
        # object API (error_code.hpp needs the object-API headers first).
        manyforge_roboplan_link_json_view
        SQLite::SQLite3
        Threads::Threads
        GTest::gtest_main)
      gtest_discover_tests(test_execution_host_io_output_lane
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      # the real command surface, the real bank
      # component and link and the real `sim_plc` process (bank mode); needs a
      # ROS graph and manyforge_ros_bringup on the path.
      if(manyforge_io_interfaces_FOUND)
        add_executable(test_execution_host_sim_plc
          test/test_execution_host_sim_plc.cpp
          src/io_bank_component.cpp
          src/ros_io_bank_link.cpp
          $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>
          $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_production_objects>)
        target_include_directories(test_execution_host_sim_plc PRIVATE
          "${CMAKE_CURRENT_SOURCE_DIR}/src"
          "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src"
          "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
        target_compile_definitions(test_execution_host_sim_plc PRIVATE
          COAL_DISABLE_HPP_FCL_WARNINGS
          MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1)
        get_target_property(_sim_plc_link_libraries test_execution_host_io_output_lane LINK_LIBRARIES)
        target_link_libraries(test_execution_host_sim_plc PRIVATE
          ${_sim_plc_link_libraries}
          manyforge_io_write_model
          rclcpp::rclcpp
          ${manyforge_io_interfaces_TARGETS})
        gtest_discover_tests(test_execution_host_sim_plc
          PROPERTIES TIMEOUT 120)
      endif()

      add_executable(generate_l1_producer_fixtures
        test/generate_l1_producer_fixtures.cpp
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>)
      target_include_directories(generate_l1_producer_fixtures PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src")
      target_compile_definitions(generate_l1_producer_fixtures PRIVATE MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1)
      get_target_property(_l1_fixture_link_libraries test_execution_host_io_output_lane LINK_LIBRARIES)
      # The Core test fixture supplies the allocator hooks for this executable.
      add_executable(test_execution_host_control_end
        test/test_execution_host_control_end.cpp
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_production_objects>)
      target_include_directories(test_execution_host_control_end PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include"
        "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/src")
      target_include_directories(test_execution_host_control_end SYSTEM PRIVATE
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test")
      target_compile_definitions(test_execution_host_control_end PRIVATE
        COAL_DISABLE_HPP_FCL_WARNINGS MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1
        MANYFORGE_CORE_TEST_GOLDEN_DIR="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test/golden")
      # OD-510 (6): the cell-fact test installs a real retained I/O product.
      target_link_libraries(test_execution_host_control_end PRIVATE ${_l1_fixture_link_libraries}
        manyforge_deployment_canonical_package_generator)
      gtest_discover_tests(test_execution_host_control_end
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      # OD-541: the urgent-control links' reader over test socketpairs; the
      # Core test fixture supplies the allocator hooks for this executable.
      add_executable(test_execution_host_urgent_links
        test/test_execution_host_urgent_links.cpp
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_production_objects>)
      target_include_directories(test_execution_host_urgent_links PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
      target_include_directories(test_execution_host_urgent_links SYSTEM PRIVATE
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test")
      target_compile_definitions(test_execution_host_urgent_links PRIVATE
        COAL_DISABLE_HPP_FCL_WARNINGS MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1
        MANYFORGE_CORE_TEST_GOLDEN_DIR="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test/golden")
      target_link_libraries(test_execution_host_urgent_links PRIVATE ${_l1_fixture_link_libraries})
      gtest_discover_tests(test_execution_host_urgent_links
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      # E5: one table-driven test per element; the fake Kernel answers with
      # the host's own encoders (execution_host_responses.hpp, C13).
      add_executable(test_execution_host_engine_element_tables
        test/test_execution_host_engine_element_tables.cpp
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>)
      target_include_directories(test_execution_host_engine_element_tables PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src")
      target_compile_definitions(test_execution_host_engine_element_tables PRIVATE
        COAL_DISABLE_HPP_FCL_WARNINGS MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1)
      target_link_libraries(test_execution_host_engine_element_tables PRIVATE
        ${_l1_fixture_link_libraries})
      gtest_discover_tests(test_execution_host_engine_element_tables
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

      list(REMOVE_ITEM _l1_fixture_link_libraries GTest::gtest_main)
      target_link_libraries(generate_l1_producer_fixtures PRIVATE ${_l1_fixture_link_libraries}
        manyforge_roboplan_link_json_view)
      add_test(NAME L1RealProducerFixturesFresh
        COMMAND "${Python3_EXECUTABLE}"
          "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_program_engine/test/fixtures/generate_l1_producer_fixtures.py"
          --check --producer "$<TARGET_FILE:generate_l1_producer_fixtures>")
    endif()

    add_executable(test_managed_kernel_admission_gate
      test/test_managed_kernel_admission_gate.cpp)
    target_include_directories(test_managed_kernel_admission_gate PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include"
      "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/test"
      "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/src"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src")
    target_link_libraries(test_managed_kernel_admission_gate PRIVATE
      SQLite::SQLite3
      manyforge_roboplan_managed_kernel_apply_fence
      manyforge::core_sqlite_operation_journal
      manyforge::content_identity
      manyforge_component_manager
      manyforge_deployment
      manyforge_deployment_canonical_package_generator
      GTest::gtest_main)

    add_executable(fake_process_candidate_worker
      test/fake_process_candidate_worker.cpp)
    target_include_directories(fake_process_candidate_worker PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(fake_process_candidate_worker PRIVATE
      manyforge_roboplan_worker_protocol)

    add_executable(test_process_contained_candidate_client
      test/test_process_contained_candidate_client.cpp)
    add_dependencies(test_process_contained_candidate_client
      manyforge_roboplan_candidate_worker
      fake_process_candidate_worker)
    target_compile_definitions(test_process_contained_candidate_client PRIVATE
      MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH="$<TARGET_FILE:manyforge_roboplan_candidate_worker>"
      MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH="$<TARGET_FILE:fake_process_candidate_worker>")
    target_include_directories(test_process_contained_candidate_client PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(test_process_contained_candidate_client PRIVATE
      manyforge_collision
      manyforge_occupancy_map::manyforge_occupancy_map
      manyforge_roboplan_occupancy_host
      manyforge_roboplan_process_candidate_client
      manyforge_roboplan_scene_factory
      roboplan_example_models::roboplan_example_models
      Threads::Threads
      GTest::gtest_main)

    add_executable(test_execution_event_stream
      test/test_execution_event_stream.cpp
      src/execution_host_history_record.cpp)
    target_include_directories(test_execution_event_stream PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_execution_event_stream PRIVATE
      manyforge_roboplan_host_error_report
      manyforge_core manyforge::content_identity manyforge::private_stream
      manyforge::link_schema Threads::Threads GTest::gtest_main)

    add_executable(test_signal_recorder_lane
      test/test_signal_recorder_lane.cpp
      src/signal_recorder_lane.cpp
      src/execution_host_history_record.cpp)
    target_include_directories(test_signal_recorder_lane PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_signal_recorder_lane PRIVATE
      manyforge_roboplan_host_error_report
      manyforge_ros2_control_execution manyforge_core manyforge::content_identity
      manyforge::private_stream manyforge::link_schema Threads::Threads GTest::gtest_main)

    add_executable(test_execution_host_history_record
      test/test_execution_host_history_record.cpp
      src/execution_host_history_record.cpp)
    target_include_directories(test_execution_host_history_record PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_execution_host_history_record PRIVATE
      manyforge_roboplan_host_error_report
      manyforge_core manyforge::content_identity manyforge::private_stream
      manyforge::link_schema GTest::gtest_main)

    add_executable(test_roboplan_worker_protocol
      test/test_roboplan_worker_protocol.cpp)
    target_include_directories(test_roboplan_worker_protocol PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_roboplan_worker_protocol PRIVATE
      manyforge_roboplan_worker_protocol GTest::gtest_main)

    add_executable(test_retained_planning_model_stage
      test/test_retained_planning_model_stage.cpp)
    target_link_libraries(test_retained_planning_model_stage PRIVATE
      manyforge_roboplan_retained_consumer GTest::gtest_main)

    add_executable(test_roboplan_scene_generation
      test/test_roboplan_scene_generation.cpp)
    target_compile_definitions(test_roboplan_scene_generation PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS)
    target_link_libraries(test_roboplan_scene_generation PRIVATE
      manyforge_roboplan_scene_factory
      roboplan::roboplan
      roboplan_example_models::roboplan_example_models
      Threads::Threads
      GTest::gtest_main)

    # Consumer-equivalence integration: embed the production deployment
    # compiler without its package-local tests, generate the ordinary sealed
    # canonical-empty package and a prepared non-empty Lite6 source fixture,
    # then point-read exact retained planning inputs into real RoboPlan
    # Scenes. This is test-only composition; production RoboPlan code does not
    # acquire a deployment/compiler dependency.
    if(NOT TARGET manyforge_deployment)
      set(_MANYFORGE_ROBOPLAN_BUILD_TESTING "${BUILD_TESTING}")
      cmake_policy(PUSH)
      cmake_policy(SET CMP0077 NEW)
      set(BUILD_TESTING OFF)
      add_subdirectory(
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment"
        "${CMAKE_CURRENT_BINARY_DIR}/manyforge_deployment")
      cmake_policy(POP)
      set(BUILD_TESTING "${_MANYFORGE_ROBOPLAN_BUILD_TESTING}")
      unset(_MANYFORGE_ROBOPLAN_BUILD_TESTING)
    endif()
    if(NOT TARGET manyforge_deployment OR
       NOT TARGET manyforge_deployment_admission OR
       NOT TARGET manyforge_generate_canonical_empty_package)
      message(FATAL_ERROR
        "Retained-product consumer qualification requires the "
        "compiler, focused admission library, and canonical-empty package "
        "generator")
    endif()

    set(_MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE
      "${CMAKE_CURRENT_BINARY_DIR}/canonical_empty_product_package")
    set(_MANYFORGE_CANONICAL_EMPTY_PRODUCT_ADMISSION
      "${_MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE}/canonical-empty-admission.json")
    add_custom_command(
      OUTPUT "${_MANYFORGE_CANONICAL_EMPTY_PRODUCT_ADMISSION}"
      COMMAND
        "${CMAKE_COMMAND}" -E rm -rf
        "${_MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE}"
      COMMAND
        "${CMAKE_COMMAND}" -E make_directory
        "${_MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE}"
      COMMAND
        "$<TARGET_FILE:manyforge_generate_canonical_empty_package>"
        --output-root
        "${_MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE}"
      DEPENDS manyforge_generate_canonical_empty_package
      VERBATIM)
    add_custom_target(
      generate_canonical_empty_product_package
      DEPENDS "${_MANYFORGE_CANONICAL_EMPTY_PRODUCT_ADMISSION}")
    add_dependencies(test_managed_kernel_admission_gate
      generate_canonical_empty_product_package)
    target_compile_definitions(test_managed_kernel_admission_gate PRIVATE
      MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE_ROOT="${_MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE}")

    if(NOT Python3_Interpreter_FOUND)
      message(FATAL_ERROR
        "Non-empty RoboPlan consumer qualification requires Python")
    endif()
    find_program(_MANYFORGE_URDFDOM_CHECK_URDF_EXECUTABLE
      NAMES check_urdf)
    if(NOT _MANYFORGE_URDFDOM_CHECK_URDF_EXECUTABLE)
      message(FATAL_ERROR
        "Independent retained-model qualification requires urdfdom check_urdf")
    endif()
    set(_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_example_models/models/lite6_lite_gripper")
    set(_MANYFORGE_ROBOPLAN_UR5E_SOURCE_ROOT
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_example_models/models/ur5e_robotiq_2f_85")
    set(_MANYFORGE_ROBOPLAN_STRUCTURAL_PREPARATION_TOOL
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/tools/prepare_structural_model.py")
    get_filename_component(
      _MANYFORGE_ROBOPLAN_STRUCTURAL_PREPARATION_TOOL
      "${_MANYFORGE_ROBOPLAN_STRUCTURAL_PREPARATION_TOOL}"
      REALPATH)
    function(_manyforge_prepare_roboplan_model_fixture
        document_root resource_root model_asset_id urdf_name srdf_name
        package_uri_prefix output_root output_resources)
      set(fixture_root
        "${CMAKE_CURRENT_BINARY_DIR}/${model_asset_id}_structural_consumer_fixture")
      file(GLOB_RECURSE resource_inputs
        CONFIGURE_DEPENDS LIST_DIRECTORIES false "${resource_root}/meshes/*")
      file(MAKE_DIRECTORY "${fixture_root}")
      execute_process(
        COMMAND "${Python3_EXECUTABLE}"
          "${_MANYFORGE_ROBOPLAN_STRUCTURAL_PREPARATION_TOOL}"
          --urdf "${document_root}/${urdf_name}"
          --srdf "${document_root}/${srdf_name}"
          --model-asset-id "${model_asset_id}"
          --accepted-package-uri-prefix "${package_uri_prefix}"
          --resource-root "${resource_root}"
          --output-directory "${fixture_root}"
        RESULT_VARIABLE preparation_result
        OUTPUT_VARIABLE preparation_output
        ERROR_VARIABLE preparation_error)
      if(NOT preparation_result EQUAL 0)
        message(FATAL_ERROR
          "RoboPlan consumer fixture preparation failed for ${model_asset_id}:\n"
          "${preparation_output}${preparation_error}")
      endif()
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_MANYFORGE_ROBOPLAN_STRUCTURAL_PREPARATION_TOOL}"
        "${document_root}/${urdf_name}" "${document_root}/${srdf_name}"
        ${resource_inputs})
      set(${output_root} "${fixture_root}" PARENT_SCOPE)
      set(${output_resources} "${resource_inputs}" PARENT_SCOPE)
    endfunction()
    _manyforge_prepare_roboplan_model_fixture(
      "${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}"
      "${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}"
      lite6_lite_gripper lite6_lite_gripper.urdf lite6_lite_gripper.srdf
      "package://manyforge_example_models/models/lite6_lite_gripper/"
      _MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT
      _MANYFORGE_ROBOPLAN_LITE6_RESOURCE_INPUTS)
    # The split Lite6 arm and gripper (tool split), beside the combined
    # root: the maintained activation fixture prepares each model component.
    foreach(_lite6_split_asset lite6 lite_gripper)
      _manyforge_prepare_roboplan_model_fixture(
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_example_models/models/${_lite6_split_asset}"
        "${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}"
        ${_lite6_split_asset} ${_lite6_split_asset}.urdf ${_lite6_split_asset}.srdf
        "package://manyforge_example_models/models/lite6_lite_gripper/"
        _MANYFORGE_ROBOPLAN_LITE6_SPLIT_FIXTURE_ROOT
        _MANYFORGE_ROBOPLAN_LITE6_SPLIT_RESOURCE_INPUTS)
      list(APPEND _MANYFORGE_LITE6_MAINTAINED_FIXTURE_INPUTS
        "${_MANYFORGE_ROBOPLAN_LITE6_SPLIT_FIXTURE_ROOT}/model.urdf"
        "${_MANYFORGE_ROBOPLAN_LITE6_SPLIT_FIXTURE_ROOT}/model.srdf"
        "${_MANYFORGE_ROBOPLAN_LITE6_SPLIT_FIXTURE_ROOT}/preparation-manifest.json")
    endforeach()
    # Inputs of the generated packages built from the maintained Lite6 Scenario.
    list(APPEND _MANYFORGE_LITE6_MAINTAINED_FIXTURE_INPUTS
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/examples/mock_lite6_pick_and_place.scenario/deployment.yaml"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/examples/mock_lite6_pick_and_place.scenario/program.yaml"
      ${_MANYFORGE_ROBOPLAN_LITE6_SPLIT_RESOURCE_INPUTS})

    set(_MANYFORGE_ROBOPLAN_IMPORT_VIEW_TOOL
      "${CMAKE_CURRENT_SOURCE_DIR}/test/prepare_roboplan_import_view.py")
    set(_MANYFORGE_ROBOPLAN_UR5E_IMPORT_VIEW_ROOT
      "${CMAKE_CURRENT_BINARY_DIR}/ur5e_robotiq_2f_85_roboplan_import_view")
    file(MAKE_DIRECTORY "${_MANYFORGE_ROBOPLAN_UR5E_IMPORT_VIEW_ROOT}")
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E env
        "PYTHONPATH=${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_behavior"
        "${Python3_EXECUTABLE}" "${_MANYFORGE_ROBOPLAN_IMPORT_VIEW_TOOL}"
        --model-root "${_MANYFORGE_ROBOPLAN_UR5E_SOURCE_ROOT}"
        --package-root "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}"
        --model-name ur5e_robotiq_2f_85
        --output-directory "${_MANYFORGE_ROBOPLAN_UR5E_IMPORT_VIEW_ROOT}"
      RESULT_VARIABLE import_view_result
      OUTPUT_VARIABLE import_view_output
      ERROR_VARIABLE import_view_error)
    if(NOT import_view_result EQUAL 0)
      message(FATAL_ERROR
        "RoboPlan UR5e import-view preparation failed:\n"
        "${import_view_output}${import_view_error}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${_MANYFORGE_ROBOPLAN_IMPORT_VIEW_TOOL}"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_behavior/manyforge_behavior/robot_model_authority.py"
      "${_MANYFORGE_ROBOPLAN_UR5E_SOURCE_ROOT}/ur5e_robotiq_2f_85.urdf"
      "${_MANYFORGE_ROBOPLAN_UR5E_SOURCE_ROOT}/ur5e_robotiq_2f_85.srdf")
    _manyforge_prepare_roboplan_model_fixture(
      "${_MANYFORGE_ROBOPLAN_UR5E_IMPORT_VIEW_ROOT}"
      "${_MANYFORGE_ROBOPLAN_UR5E_SOURCE_ROOT}"
      ur5e_robotiq_2f_85 ur5e_robotiq_2f_85.urdf ur5e_robotiq_2f_85.srdf
      "package://manyforge_example_models/models/ur5e_robotiq_2f_85/"
      _MANYFORGE_ROBOPLAN_UR5E_FIXTURE_ROOT
      _MANYFORGE_ROBOPLAN_UR5E_RESOURCE_INPUTS)

    # Deployment owns this deterministic test-only generator. It publishes
    # exact retained bytes and compiler maps, without importing any RoboPlan,
    # collision-engine, Composer, or Pinocchio consumer API.
    add_executable(generate_lite6_retained_consumer_fixture
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/test/generate_lite6_retained_consumer_fixture.cpp")
    target_compile_definitions(
      generate_lite6_retained_consumer_fixture PRIVATE
      MANYFORGE_LITE6_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT}"
      MANYFORGE_LITE6_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}")
    target_include_directories(
      generate_lite6_retained_consumer_fixture PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/src"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/test")
    target_link_libraries(
      generate_lite6_retained_consumer_fixture PRIVATE
      manyforge_deployment)

    set(_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT
      "${CMAKE_CURRENT_BINARY_DIR}/lite6_retained_consumer_fixture")
    set(_MANYFORGE_LITE6_RETAINED_CONSUMER_MANIFEST
      "${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}/manifest.json")
    add_custom_command(
      OUTPUT "${_MANYFORGE_LITE6_RETAINED_CONSUMER_MANIFEST}"
      BYPRODUCTS
        "${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}/retained-model.urdf"
        "${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}/retained-model.srdf"
        "${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}/retained-control.json"
      COMMAND
        "${CMAKE_COMMAND}" -E rm -rf
        "${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}"
      COMMAND
        "${CMAKE_COMMAND}" -E make_directory
        "${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}"
      COMMAND
        "$<TARGET_FILE:generate_lite6_retained_consumer_fixture>"
        --output-root
        "${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}"
      DEPENDS
        generate_lite6_retained_consumer_fixture
        "${_MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT}/model.urdf"
        "${_MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT}/model.srdf"
        ${_MANYFORGE_ROBOPLAN_LITE6_RESOURCE_INPUTS}
      VERBATIM)
    add_custom_target(
      generate_lite6_retained_consumer_product
      DEPENDS "${_MANYFORGE_LITE6_RETAINED_CONSUMER_MANIFEST}")

    # Process qualification needs one ordinary retained bundle, the exact
    # compiled Program Binding selected for it, and the durable active
    # publication. The generator remains test-only; the production host can
    # consume any independently produced package with the same contracts.
    add_executable(generate_lite6_native_execution_fixture_tool
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/test/generate_lite6_native_execution_fixture.cpp")
    target_compile_definitions(
      generate_lite6_native_execution_fixture_tool PRIVATE
      # The maintained Lite6 Scenario is materialized through the normal
      # activation path; each model's prepared root is a sibling of this one.
      MANYFORGE_WORKSPACE_ROOT="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}"
      MANYFORGE_LITE6_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT}"
      MANYFORGE_LITE6_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}")
    target_include_directories(
      generate_lite6_native_execution_fixture_tool PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/src"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/test")
    target_link_libraries(
      generate_lite6_native_execution_fixture_tool PRIVATE
      manyforge_preparation_support
      manyforge_deployment
      manyforge_component_manager
      manyforge_core)

    set(_MANYFORGE_NATIVE_EXECUTION_FIXTURE_ROOT
      "${CMAKE_CURRENT_BINARY_DIR}/lite6_native_execution_fixture")
    set(_MANYFORGE_NATIVE_EXECUTION_FIXTURE_MANIFEST
      "${_MANYFORGE_NATIVE_EXECUTION_FIXTURE_ROOT}/manifest.json")
    add_custom_command(
      OUTPUT "${_MANYFORGE_NATIVE_EXECUTION_FIXTURE_MANIFEST}"
      COMMAND
        "${CMAKE_COMMAND}" -E rm -rf
        "${_MANYFORGE_NATIVE_EXECUTION_FIXTURE_ROOT}"
      COMMAND
        "${CMAKE_COMMAND}" -E make_directory
        "${_MANYFORGE_NATIVE_EXECUTION_FIXTURE_ROOT}"
      COMMAND
        "$<TARGET_FILE:generate_lite6_native_execution_fixture_tool>"
        --output-root
        "${_MANYFORGE_NATIVE_EXECUTION_FIXTURE_ROOT}"
        --fixture-kind application-ros
      DEPENDS
        generate_lite6_native_execution_fixture_tool
        ${_MANYFORGE_LITE6_MAINTAINED_FIXTURE_INPUTS}
      VERBATIM)
    add_custom_target(generate_lite6_native_execution_fixture ALL
      DEPENDS "${_MANYFORGE_NATIVE_EXECUTION_FIXTURE_MANIFEST}")
    add_dependencies(test_managed_kernel_admission_gate
      generate_lite6_native_execution_fixture)
    target_compile_definitions(test_managed_kernel_admission_gate PRIVATE
      MANYFORGE_NATIVE_EXECUTION_FIXTURE_ROOT="${_MANYFORGE_NATIVE_EXECUTION_FIXTURE_ROOT}"
      MANYFORGE_LITE6_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT}"
      MANYFORGE_LITE6_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}")

    if(TARGET test_retained_ros2_control_runtime_handle)
      target_compile_definitions(test_retained_ros2_control_runtime_handle PRIVATE
        MANYFORGE_LITE6_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT}"
        MANYFORGE_LITE6_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}")
    endif()
    foreach(_MANYFORGE_IO_HELPER_TEST IN ITEMS
        test_host_io_output_channels test_host_io_provider_installation
        test_retained_measured_robot_geometry test_execution_host_control_end)
      if(TARGET ${_MANYFORGE_IO_HELPER_TEST})
        target_compile_definitions(${_MANYFORGE_IO_HELPER_TEST} PRIVATE
          MANYFORGE_LITE6_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT}"
          MANYFORGE_LITE6_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}")
      endif()
    endforeach()

    # Same provider/controller catalog and host infrastructure as the ordinary
    # fixture, with a new graph/bundle for projection candidate staging.
    set(_MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_ROOT
      "${CMAKE_CURRENT_BINARY_DIR}/lite6_native_projection_successor_fixture")
    set(_MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_MANIFEST
      "${_MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_ROOT}/manifest.json")
    add_custom_command(
      OUTPUT "${_MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_MANIFEST}"
      COMMAND "${CMAKE_COMMAND}" -E rm -rf
        "${_MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_ROOT}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory
        "${_MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_ROOT}"
      COMMAND "$<TARGET_FILE:generate_lite6_native_execution_fixture_tool>"
        --output-root "${_MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_ROOT}"
        --fixture-kind projection-successor-ros
      DEPENDS
        generate_lite6_native_execution_fixture_tool
        ${_MANYFORGE_LITE6_MAINTAINED_FIXTURE_INPUTS}
      VERBATIM)
    add_custom_target(generate_lite6_native_projection_successor_fixture ALL
      DEPENDS "${_MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_MANIFEST}")

    add_executable(test_retained_product_consumer
      src/product_backed_runtime_participant_resolver.cpp
      src/sealed_program_execution_capture.cpp
      test/test_retained_product_consumer.cpp)
    add_dependencies(
      test_retained_product_consumer
      generate_canonical_empty_product_package
      generate_lite6_retained_consumer_product
      manyforge_roboplan_candidate_worker)
    target_compile_definitions(
      test_retained_product_consumer PRIVATE
      COAL_DISABLE_HPP_FCL_WARNINGS
      MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE_ROOT="${_MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE}"
      MANYFORGE_LITE6_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT}"
      MANYFORGE_LITE6_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}"
      MANYFORGE_UR5E_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_example_models/models/ur5e_robotiq_2f_85"
      MANYFORGE_UR5E_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_ROBOPLAN_UR5E_FIXTURE_ROOT}"
      MANYFORGE_UR5E_ROBOPLAN_IMPORT_JOINT_MAP="${_MANYFORGE_ROBOPLAN_UR5E_IMPORT_VIEW_ROOT}/joint-map.tsv"
      MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT="${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}"
      MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH="$<TARGET_FILE:manyforge_roboplan_candidate_worker>")
    target_include_directories(test_retained_product_consumer PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/src"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/test")
    target_link_libraries(test_retained_product_consumer PRIVATE
      manyforge_occupancy_map::manyforge_occupancy_map
      manyforge_deployment_program_io_condition_compiler
      manyforge_roboplan_retained_consumer
      manyforge_roboplan_collision_projection
      manyforge_roboplan_native_state_projection
      manyforge_roboplan_execution_host
      manyforge_roboplan_process_candidate_client
      manyforge_roboplan_scene_factory
      manyforge_roboplan_managed_kernel_apply_fence
      manyforge_collision
      manyforge_core
      manyforge_deployment
      manyforge_deployment_admission
      manyforge_preparation_support
      roboplan::roboplan
      GTest::gtest_main)
    # Maintained Scenarios are materialized through the normal activation path.
    target_compile_definitions(test_retained_product_consumer PRIVATE
      MANYFORGE_WORKSPACE_ROOT="${_MANYFORGE_REPOSITORY_SOURCE_ROOT}")

    if(TARGET manyforge_roboplan_ros2_control_runtime)
      target_sources(test_retained_product_consumer PRIVATE
        src/applied_global_io_rule_installation.cpp
        src/applied_program_blackboard_installation.cpp
        src/applied_program_owner_reader.cpp
        src/execution_host_commands.cpp
        src/execution_host_posix.cpp
        src/host_io_output_channels.cpp
        src/host_io_provider_installation.cpp
        src/ros_host_composition.cpp)
      target_link_libraries(test_retained_product_consumer PRIVATE
        manyforge_roboplan_cell_admission_command_codec
        manyforge_roboplan_ros2_control_runtime
        manyforge::component_manager manyforge::private_stream)
      target_compile_definitions(test_retained_product_consumer PRIVATE
        MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY=1)
    endif()

    # The registry's Drain test prepares a real Lite6 retained candidate.
    target_compile_definitions(test_managed_projection_registry PRIVATE
      MANYFORGE_LITE6_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_FIXTURE_ROOT}"
      MANYFORGE_LITE6_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_ROBOPLAN_LITE6_SOURCE_ROOT}")
    target_include_directories(test_managed_projection_registry PRIVATE
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/src"
      "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/test")
    target_link_libraries(test_managed_projection_registry PRIVATE
      manyforge_preparation_support)

    if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
    add_executable(test_retained_execution_host_unit_adapter
      test/test_retained_execution_host_unit_adapter.cpp)
    add_dependencies(test_retained_execution_host_unit_adapter
      generate_lite6_native_execution_fixture
      generate_lite6_native_projection_successor_fixture
      manyforge_ros2_control_execution_host
      manyforge_ros2_control_execution_host_projection_fixture
      manyforge_ros2_control_execution_host_pick_place_planning_fixture
      manyforge_roboplan_candidate_worker)
    target_compile_definitions(
      test_retained_execution_host_unit_adapter PRIVATE
      MANYFORGE_NATIVE_EXECUTION_FIXTURE_ROOT="${_MANYFORGE_NATIVE_EXECUTION_FIXTURE_ROOT}"
      MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_ROOT="${_MANYFORGE_NATIVE_PROJECTION_SUCCESSOR_FIXTURE_ROOT}"
      MANYFORGE_NATIVE_PICK_PLACE_PLANNING_TARGET="$<TARGET_FILE:manyforge_ros2_control_execution_host_pick_place_planning_fixture>"
      MANYFORGE_NATIVE_PROJECTION_TEST_TARGET_ROOT="$<TARGET_FILE_DIR:manyforge_ros2_control_execution_host_projection_fixture>"
      MANYFORGE_EXECUTION_HOST_TARGET_ROOT="$<TARGET_FILE_DIR:manyforge_ros2_control_execution_host>")
    target_link_libraries(test_retained_execution_host_unit_adapter PRIVATE
      manyforge_component_manager
      manyforge::private_stream
      manyforge_deployment_verification_core
      manyforge_scene
      # The test encodes logical Scene snapshots itself; link the codec
      # directly (strict --no-copy-dt-needed-entries linkers reject reaching
      # it only through another shared library's DT_NEEDED).
      manyforge::scene_value_codec
      manyforge_roboplan_execution_host
      # The execution sockets' commands and replies as JSON (W2c frames;
      # test/execution_command_frames.hpp, which includes src/ headers).
      manyforge_roboplan_link_json_view
      GTest::gtest_main)
    target_include_directories(test_retained_execution_host_unit_adapter
      PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

    endif()

    # Pinocchio/coal/roboplan .so files live in cmeel.prefix/lib.
    # Discover the active Python site-packages roots rather than hardcoding a
    # Python minor version into the test runtime path.
    set(_LIB_PATHS "$ENV{LD_LIBRARY_PATH}")
    execute_process(
      COMMAND python3 -c
              "import site, pathlib; print(';'.join(str(pathlib.Path(p) / 'cmeel.prefix/lib') for p in site.getsitepackages()))"
      OUTPUT_VARIABLE _CMEEL_LIB_DIRS
      OUTPUT_STRIP_TRAILING_WHITESPACE
    )

    foreach(_dir
        ${_CMEEL_LIB_DIRS}
        "/usr/local/lib")
      if(IS_DIRECTORY "${_dir}")
        string(APPEND _LIB_PATHS ":${_dir}")
      endif()
    endforeach()
    # Headless's separate process-test graph starts this build's host. Its
    # dlopened adapter families need the same ROS message libraries.
    set(MANYFORGE_HOST_TEST_LIBRARY_PATH "${_LIB_PATHS}" CACHE INTERNAL
      "Dynamic loader path of the execution host process fixtures")

    get_filename_component(
      _MANYFORGE_WORKSPACE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." REALPATH)

    gtest_discover_tests(test_mock_boolean_output_provider
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    if(TARGET test_ros_boolean_output_provider)
      gtest_discover_tests(test_ros_boolean_output_provider
        PROPERTIES
          ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
          TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    endif()
    if(TARGET test_ros_boolean_input_provider)
      gtest_discover_tests(test_ros_boolean_input_provider
        PROPERTIES
          ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
          TIMEOUT 30)
    endif()
    if(TARGET test_ros_mapped_boolean_input_provider)
      gtest_discover_tests(test_ros_mapped_boolean_input_provider
        PROPERTIES
          ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
          TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    endif()
    # The qualification runner removes its ambient loader environment before
    # CTest execution. Register every RoboPlan GTest with the exact library
    # closure derived above instead of relying on inherited process state.
    gtest_discover_tests(test_execution_host_support
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_direct_control_manual_runs
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_controller_robot_description
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_controller_launch_artifacts
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_controller_launch_process
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_cell_admission_command_codec
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_managed_projection_registry
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_roboplan_planning_qualification
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_retained_planning_model_stage
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_retained_product_consumer
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    if(TARGET test_component_adapter_registry)
      # The host tests' library environment: a family the host couldn't
      # load fails here by name.
      gtest_discover_tests(test_component_adapter_registry
        PROPERTIES
          ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
          TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    endif()
    if(TARGET test_retained_execution_host_unit_adapter)
    # The execution host loads its adapter families from the build tree's
    # ament prefix, as scripts/test-all.sh does.
    gtest_discover_tests(test_retained_execution_host_unit_adapter
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        ENVIRONMENT_MODIFICATION
          "AMENT_PREFIX_PATH=path_list_prepend:${MANYFORGE_COMPONENT_ADAPTER_PREFIX}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    endif()
    gtest_discover_tests(test_roboplan_scene_generation
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_roboplan_planner_options
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_cartesian_planning_contract
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_roboplan_candidate_computer
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_roboplan_blend_corner
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_roboplan_planner_backend
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_retained_backends
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_retained_cell_runtime
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    get_target_property(_MANYFORGE_DUAL_ROBOT_BOOTSTRAP_BINARY_DIR
      manyforge_prepare_activation BINARY_DIR)
    gtest_discover_tests(test_retained_measured_robot_geometry
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        # gtest_discover_tests splits a ';' list into separate properties, so
        # the second variable goes through its own single-item property.
        ENVIRONMENT_MODIFICATION
          "MANYFORGE_DUAL_ROBOT_CELL_BOOTSTRAP_ROOT=set:${_MANYFORGE_DUAL_ROBOT_BOOTSTRAP_BINARY_DIR}/dual-robot-scenario-fixture/retained-package"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS}
        FIXTURES_REQUIRED DualRobotCellBootstrapPackage)
    # The Deployment package's dual-robot cell bootstrap target isn't part of this
    # build; produce the same prepared package as this test's fixture.
    add_test(NAME DualRobotCellBootstrapPackage
      COMMAND "${CMAKE_COMMAND}" -E env
        "PYTHONPATH=${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_behavior:${_MANYFORGE_REPOSITORY_SOURCE_ROOT}"
        "${Python3_EXECUTABLE}"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_deployment/test/produce_activation_package.py"
        --tool "$<TARGET_FILE:manyforge_prepare_activation>"
        --workspace "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}"
        --package-root "${_MANYFORGE_DUAL_ROBOT_BOOTSTRAP_BINARY_DIR}/dual-robot-scenario-fixture/retained-package"
        --publish-canonical-empty
        --scenario "examples/mock_dual_arm_shared_group.scenario=dual_robot_wall_cell")
    set_tests_properties(DualRobotCellBootstrapPackage PROPERTIES
      FIXTURES_SETUP DualRobotCellBootstrapPackage TIMEOUT 300)
    gtest_discover_tests(test_ros2_control_component_state
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_execution_host_engine_routing
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_execution_host_engine_facts
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_execution_host_engine_elements
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_host_stop_unconfirmed_forward
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_host_component_runtime
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_native_stop_qualification_seams
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_managed_kernel_admission_gate
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_process_contained_candidate_client
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_execution_event_stream
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_signal_recorder_lane
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_execution_host_history_record
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    gtest_discover_tests(test_roboplan_worker_protocol
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    add_test(
      NAME retained_compiled_visual_fk_composer_consumer
      COMMAND
        "${Python3_EXECUTABLE}"
        "${_MANYFORGE_WORKSPACE_ROOT}/manyforge_composer/tests/qualify_retained_compiled_visual_fk.py"
        --fixture-root
        "${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}")
    set_tests_properties(
      retained_compiled_visual_fk_composer_consumer
      PROPERTIES
        ENVIRONMENT
          "PYTHONOPTIMIZE=1;PYTHONPATH=${_MANYFORGE_WORKSPACE_ROOT};LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    add_test(
      NAME retained_compiled_model_independent_standard_parser
      COMMAND
        "${Python3_EXECUTABLE}"
        "${_MANYFORGE_WORKSPACE_ROOT}/manyforge_deployment/test/qualify_retained_model_standard_parsers.py"
        --fixture-root
        "${_MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT}"
        --urdfdom-checker
        "${_MANYFORGE_URDFDOM_CHECK_URDF_EXECUTABLE}")
    set_tests_properties(
      retained_compiled_model_independent_standard_parser
      PROPERTIES
        ENVIRONMENT
          "PYTHONOPTIMIZE=1;PYTHONPATH=${_MANYFORGE_WORKSPACE_ROOT};LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  endif()
endif()

# S2.8 step 2: reference tests of the host's engine elements, per source file
# (test/test_ref_<source>.cpp).
if(BUILD_TESTING AND GTest_FOUND)
  add_executable(test_ref_test_pneumatic_gripper_route
    test/test_ref_test_pneumatic_gripper_route.cpp)
  target_link_libraries(test_ref_test_pneumatic_gripper_route PRIVATE
    manyforge_roboplan_engine_routing GTest::gtest_main)
  gtest_discover_tests(test_ref_test_pneumatic_gripper_route
    PROPERTIES
      ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
      TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  add_executable(test_ref_test_mock_simulation_runner
    test/test_ref_test_mock_simulation_runner.cpp)
  target_link_libraries(test_ref_test_mock_simulation_runner PRIVATE
    manyforge_roboplan_engine_routing GTest::gtest_main)
  gtest_discover_tests(test_ref_test_mock_simulation_runner
    PROPERTIES
      ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
      TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  # OD-427: the runner's simulator port's results on the host element.
  add_executable(test_ref_test_program_simulation_port
    test/test_ref_test_program_simulation_port.cpp)
  target_link_libraries(test_ref_test_program_simulation_port PRIVATE
    manyforge_roboplan_engine_routing GTest::gtest_main)
  gtest_discover_tests(test_ref_test_program_simulation_port
    PROPERTIES
      ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
      TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  # Contract §5.11 (OD-459, OD-465, OD-466): the perception element, its
  # part list, its routing and the component's request path, ROS-free.
  add_executable(test_execution_host_perception
    test/test_execution_host_perception.cpp
    src/perception_component_adapter.cpp)
  target_link_libraries(test_execution_host_perception PRIVATE
    manyforge_container_starter_client manyforge_roboplan_controller_launch_artifacts
    manyforge_roboplan_engine_routing manyforge::content_identity GTest::gtest_main)
  gtest_discover_tests(test_execution_host_perception
    PROPERTIES
      ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
      TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  # OD-344 (OD-469 P2-4): the starter client against a fake starter socket,
  # and the perception adapter's container lifecycle (engines at Prepare,
  # Enable waits for the provider's report, container exit = fault).
  add_executable(test_perception_container_lifecycle
    test/test_perception_container_lifecycle.cpp
    src/perception_component_adapter.cpp)
  target_link_libraries(test_perception_container_lifecycle PRIVATE
    manyforge_container_starter_client manyforge_roboplan_controller_launch_artifacts
    manyforge_roboplan_engine_routing manyforge::content_identity Threads::Threads
    GTest::gtest_main)
  gtest_discover_tests(test_perception_container_lifecycle
    PROPERTIES
      ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
      TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  # OD-469 P2-1: the action link's capture-time transforms on a real tf2
  # buffer and listener (static and moving TF, late TF, missing frame, stamp
  # outside the cache) and its answer's capture.
  if(TARGET manyforge_perception_adapter_family)
    add_executable(test_ros_perception_action_link
      test/test_ros_perception_action_link.cpp
      src/ros_perception_action_link.cpp)
    target_include_directories(test_ros_perception_action_link PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(test_ros_perception_action_link PRIVATE
      manyforge_roboplan_ros2_control_runtime
      rclcpp::rclcpp rclcpp_action::rclcpp_action tf2::tf2 tf2_ros::tf2_ros
      ${std_msgs_TARGETS} ${tf2_msgs_TARGETS} ${manyforge_perception_interfaces_TARGETS}
      Threads::Threads GTest::gtest_main)
    gtest_discover_tests(test_ros_perception_action_link
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  endif()
  # OD-471 F1: the host's one latched /tf_static publication of the cell's
  # static transforms, replaced as a whole by each Apply.
  if(TARGET manyforge_roboplan_ros2_control_runtime)
    find_package(tf2_ros REQUIRED)
    add_executable(test_cell_static_frame_publisher
      test/test_cell_static_frame_publisher.cpp)
    target_link_libraries(test_cell_static_frame_publisher PRIVATE
      manyforge_roboplan_ros2_control_runtime rclcpp::rclcpp tf2_ros::tf2_ros
      ${tf2_msgs_TARGETS} GTest::gtest_main)
    gtest_discover_tests(test_cell_static_frame_publisher
      PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
        TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  endif()
  # Spec 100 §6.9: the camera adapter (family `realsense`) on every lane,
  # against a fake container starter and stream link, ROS-free.
  add_executable(test_camera_component_adapter
    test/test_camera_component_adapter.cpp
    src/camera_component_adapter.cpp)
  target_include_directories(test_camera_component_adapter PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(test_camera_component_adapter PRIVATE
    manyforge_container_starter_client
    manyforge_core manyforge::content_identity Threads::Threads GTest::gtest_main)
  gtest_discover_tests(test_camera_component_adapter
    PROPERTIES
      ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
      TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  # OD-468 (2): the execution host's request key minter.
  add_executable(test_execution_host_request_key_minter
    test/test_execution_host_request_key_minter.cpp)
  target_include_directories(test_execution_host_request_key_minter PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(test_execution_host_request_key_minter PRIVATE
    manyforge_core GTest::gtest_main)
  gtest_discover_tests(test_execution_host_request_key_minter
    PROPERTIES
      ENVIRONMENT "LD_LIBRARY_PATH=${_LIB_PATHS}"
      TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  # These decode the engine's requests with the host's command decoder
  # (execution_host_commands.cpp), linked as test_execution_host_io_output_lane.
  if(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)
    foreach(_host_test
        test_ref_test_gateway_calls
        test_ref_test_io_watch_transport)
      add_executable(${_host_test}
        test/${_host_test}.cpp
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_common_objects>
        $<TARGET_OBJECTS:manyforge_ros2_control_execution_host_production_objects>)
      target_include_directories(${_host_test} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_component_manager/src"
        "${_MANYFORGE_REPOSITORY_SOURCE_ROOT}/manyforge_core/test_support/include")
      target_compile_definitions(${_host_test} PRIVATE
        COAL_DISABLE_HPP_FCL_WARNINGS
        MANYFORGE_ROS2_CONTROL_EXECUTION_HOST=1)
      target_link_libraries(${_host_test} PRIVATE
        manyforge_roboplan_managed_kernel_apply_fence
        manyforge_deployment_program_io_condition_compiler
        manyforge_roboplan_cell_admission_command_codec
        manyforge_roboplan_ros2_control_runtime
        manyforge_roboplan_process_candidate_client
        manyforge_roboplan_occupancy_host
        manyforge_roboplan_retained_consumer
        manyforge_roboplan_scene_factory
        manyforge_component_manager
        manyforge::content_identity
        manyforge::private_stream
        manyforge::engine_link
        manyforge_roboplan_engine_routing
        manyforge::scene
        manyforge::scene_value_codec
        manyforge_deployment
        manyforge::persistence
        SQLite::SQLite3
        Threads::Threads
        GTest::gtest_main)
      gtest_discover_tests(${_host_test}
        PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
    endforeach()
  endif()
endif()
