# Latency suite (OD-441): the test-side arrival recorder. It links nothing of
# ManyForge, so the same binary, built in each release's own image, measures
# every release through public boundaries. Configured standalone:
#   cmake -S tests/latency -B <build>/latency -DCMAKE_BUILD_TYPE=Release
cmake_minimum_required(VERSION 3.22)
project(manyforge_latency_suite LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(rclcpp REQUIRED)
find_package(action_msgs REQUIRED)
find_package(control_msgs REQUIRED)

add_executable(arrival_recorder arrival_recorder.cpp)
target_link_libraries(arrival_recorder PRIVATE
  rclcpp::rclcpp
  ${action_msgs_TARGETS}
  ${control_msgs_TARGETS})
