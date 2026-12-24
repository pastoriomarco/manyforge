# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
#
# The Mock perception provider (spec 100 §6.8).
# Built in the ROS integration graph (scripts/ros/ros-integration), so the
# runtime image carries it: it reads the Manager scene through the one C++
# Manager client (manyforge::gateway) and the generated scene schema, which only that
# graph builds. Added there after manyforge_roboplan (the component prefix)
# and manyforge_headless (the gateway); manyforge_perception_interfaces comes
# from the ROS overlay built before the graph.
#
# The process is registered as the package `manyforge_perception_provider`
# in the graph's ament prefix (MANYFORGE_COMPONENT_ADAPTER_PREFIX), where the
# execution host's component process launcher finds it with
# `ros2 launch manyforge_perception_provider mock_provider.launch.py`.
cmake_minimum_required(VERSION 3.14)

foreach(_required manyforge::gateway manyforge_core manyforge::link_schema_canonical
    manyforge::content_identity)
  if(NOT TARGET ${_required})
    message(FATAL_ERROR "the perception Mock provider needs ${_required} (ROS integration graph)")
  endif()
endforeach()
if(NOT MANYFORGE_COMPONENT_ADAPTER_PREFIX)
  message(FATAL_ERROR "the perception Mock provider needs MANYFORGE_COMPONENT_ADAPTER_PREFIX")
endif()

find_package(ament_cmake_core REQUIRED)
find_package(rclcpp REQUIRED)
find_package(rclcpp_action REQUIRED)
find_package(std_msgs REQUIRED)
find_package(tf2 REQUIRED)
find_package(tf2_ros REQUIRED)
find_package(manyforge_perception_interfaces REQUIRED)

add_library(manyforge_perception_mock_backend STATIC src/mock_backend.cpp)
target_compile_features(manyforge_perception_mock_backend PUBLIC cxx_std_20)
target_include_directories(manyforge_perception_mock_backend PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(manyforge_perception_mock_backend PUBLIC manyforge::content_identity)
target_compile_options(manyforge_perception_mock_backend PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(manyforge_perception_mock_backend PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(manyforge_perception_mock_node STATIC
  src/mock_provider_node.cpp
  src/scene_reader.cpp)
target_include_directories(manyforge_perception_mock_node PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(manyforge_perception_mock_node PUBLIC
  manyforge_perception_mock_backend
  manyforge_core
  manyforge::gateway
  manyforge::link_schema_canonical
  rclcpp::rclcpp
  rclcpp_action::rclcpp_action
  tf2::tf2
  tf2_ros::tf2_ros
  ${std_msgs_TARGETS}
  ${manyforge_perception_interfaces_TARGETS})
# The generated object-API error type is public through SceneReader. Keep its
# headers ahead of the plain readers the gateway brings, including for consumers.
target_include_directories(manyforge_perception_mock_node BEFORE PUBLIC
  $<TARGET_PROPERTY:manyforge_link_schema_object_api,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_options(manyforge_perception_mock_node PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(manyforge_perception_mock_node PROPERTIES POSITION_INDEPENDENT_CODE ON)

set(_MANYFORGE_PERCEPTION_PREFIX "${MANYFORGE_COMPONENT_ADAPTER_PREFIX}")
add_executable(perception_mock_provider src/mock_provider_main.cpp)
target_link_libraries(perception_mock_provider PRIVATE manyforge_perception_mock_node)
target_compile_options(perception_mock_provider PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(perception_mock_provider PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${_MANYFORGE_PERCEPTION_PREFIX}/lib/manyforge_perception_provider")
# The launch file is copied (not linked) into the prefix: the runtime image
# keeps the build tree, not this source folder.
configure_file(launch/mock_provider.launch.py
  "${_MANYFORGE_PERCEPTION_PREFIX}/share/manyforge_perception_provider/launch/mock_provider.launch.py"
  COPYONLY)
ament_index_register_resource(packages PACKAGE_NAME manyforge_perception_provider)

if(BUILD_TESTING)
  find_package(GTest REQUIRED)
  include(GoogleTest)
  add_executable(test_perception_mock_backend test/test_mock_backend.cpp)
  target_link_libraries(test_perception_mock_backend PRIVATE
    manyforge_perception_mock_backend GTest::gtest_main)
  gtest_discover_tests(test_perception_mock_backend PROPERTIES TIMEOUT 60)

  # Each ROS test process runs in its own ROS domain (Fast DDS #6599), as
  # manyforge_roboplan's ROS tests do.
  find_program(MANYFORGE_RUN_RMW_ISOLATED run_rmw_isolated
    PATHS ENV AMENT_PREFIX_PATH
    PATH_SUFFIXES lib/rmw_test_fixture_implementation
    NO_DEFAULT_PATH REQUIRED)
  add_executable(test_perception_mock_provider_action test/test_mock_provider_action.cpp)
  target_link_libraries(test_perception_mock_provider_action PRIVATE
    manyforge_perception_mock_node GTest::gtest_main)
  set_target_properties(test_perception_mock_provider_action PROPERTIES
    CROSSCOMPILING_EMULATOR
      "env;ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST;${MANYFORGE_RUN_RMW_ISOLATED}")
  gtest_discover_tests(test_perception_mock_provider_action PROPERTIES TIMEOUT 120)
endif()
