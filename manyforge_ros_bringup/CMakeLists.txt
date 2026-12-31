cmake_minimum_required(VERSION 3.14)
project(manyforge_ros_bringup LANGUAGES CXX)

find_package(ament_cmake REQUIRED)
find_package(ament_cmake_python REQUIRED)
find_package(control_msgs REQUIRED)
find_package(rclcpp REQUIRED)
find_package(rclcpp_action REQUIRED)
find_package(sensor_msgs REQUIRED)
find_package(std_msgs REQUIRED)

ament_python_install_package(${PROJECT_NAME} SCRIPTS_DESTINATION lib/${PROJECT_NAME})
install(DIRECTORY launch DESTINATION share/${PROJECT_NAME} FILES_MATCHING PATTERN "*.launch.py")

add_executable(isaac_gripper_action_bridge src/isaac_gripper_action_bridge.cpp)
target_compile_features(isaac_gripper_action_bridge PRIVATE cxx_std_20)
target_compile_options(isaac_gripper_action_bridge PRIVATE -Wall -Wextra -Werror)
target_link_libraries(isaac_gripper_action_bridge PRIVATE
  rclcpp::rclcpp rclcpp_action::rclcpp_action
  ${control_msgs_TARGETS} ${sensor_msgs_TARGETS} ${std_msgs_TARGETS})
install(TARGETS isaac_gripper_action_bridge DESTINATION lib/${PROJECT_NAME})

ament_package()
