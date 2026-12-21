cmake_minimum_required(VERSION 3.14)
project(manyforge_occupancy_monitor VERSION 0.5.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_options(-Wall -Wextra -Werror -Wno-deprecated-copy)

find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(sensor_msgs REQUIRED)
find_package(rosidl_buffer REQUIRED)
find_package(tf2 REQUIRED)

# The occupancy map component (OD-649): the map monitor and the adapter
# family `occupancy_map`, in the execution host. Built inside the RoboPlan
# execution host graph against its ros2_control runtime.
if(NOT TARGET manyforge_roboplan_ros2_control_runtime)
  message(FATAL_ERROR
    "manyforge_occupancy_monitor is built inside the RoboPlan execution host graph "
    "(manyforge_roboplan with MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME)")
endif()
set(_repository "${CMAKE_CURRENT_SOURCE_DIR}/..")

# The map core links the OctoMap that Coal links (cmeel), never apt's.
if(NOT TARGET manyforge_occupancy_map)
  add_subdirectory("${_repository}/manyforge_occupancy_map"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_occupancy_map")
endif()

# ROS-free: settings, depth front end, mask, monitor, adapter and viewer.
add_library(${PROJECT_NAME} STATIC
  src/depth_deprojection.cpp
  src/mask_bodies.cpp
  src/occupancy_map_adapter.cpp
  src/occupancy_monitor.cpp
  src/occupancy_settings.cpp
  src/occupancy_viewer.cpp)
set_target_properties(${PROJECT_NAME} PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(${PROJECT_NAME} PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${_repository}/manyforge_roboplan/include>)
target_link_libraries(${PROJECT_NAME} PUBLIC
  manyforge_occupancy_map manyforge_core manyforge::content_identity)

# The family: the camera subscriptions, transforms and the viewer topic in
# the host.
add_library(manyforge_occupancy_map_adapter_family SHARED
  src/occupancy_adapter_family.cpp
  src/ros_depth_camera_link.cpp)
target_include_directories(manyforge_occupancy_map_adapter_family PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  # host_bytes.hpp: a message's uint8[] in host memory (CUDA buffers too).
  "${_repository}/manyforge_perception_provider/include")
target_link_libraries(manyforge_occupancy_map_adapter_family PRIVATE
  ${PROJECT_NAME}
  manyforge_roboplan_ros2_control_runtime
  rclcpp::rclcpp
  rosidl_buffer::rosidl_buffer
  tf2::tf2
  ${sensor_msgs_TARGETS})
manyforge_register_component_adapter_family(
  manyforge_occupancy_map_adapter_family occupancy_map)

if(BUILD_TESTING)
  find_package(ament_cmake_gtest REQUIRED)
  foreach(_test
      test_occupancy_settings
      test_depth_deprojection
      test_mask_bodies
      test_occupancy_monitor
      test_occupancy_map_adapter
      test_occupancy_viewer)
    ament_add_gtest(${_test} test/${_test}.cpp)
    target_include_directories(${_test} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/test")
    target_link_libraries(${_test} ${PROJECT_NAME})
  endforeach()
endif()

ament_package()
