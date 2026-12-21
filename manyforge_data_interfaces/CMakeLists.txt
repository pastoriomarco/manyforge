# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.14)
project(manyforge_data_interfaces VERSION 0.5.0)
find_package(ament_cmake REQUIRED)
find_package(rosidl_default_generators REQUIRED)
find_package(geometry_msgs REQUIRED)

rosidl_generate_interfaces(${PROJECT_NAME}
  "msg/DataValue.msg"
  "msg/DataError.msg"
  "msg/Device.msg"
  "msg/Field.msg"
  "msg/ErrorDeclaration.msg"
  "msg/Operation.msg"
  "msg/DeviceDescription.msg"
  "action/ExchangeData.action"
  DEPENDENCIES geometry_msgs
)
install(DIRECTORY schema DESTINATION share/${PROJECT_NAME})
# External adapters need only the ROS interfaces and the native value codecs.
install(FILES include/${PROJECT_NAME}/data.hpp include/${PROJECT_NAME}/ros.hpp
  include/${PROJECT_NAME}/description.generated.hpp DESTINATION include/${PROJECT_NAME}/${PROJECT_NAME})
if(BUILD_TESTING)
  find_package(ament_cmake_gtest REQUIRED)
  ament_add_gtest(test_data_exchange test/test_data_exchange.cpp)
  rosidl_get_typesupport_target(typesupport ${PROJECT_NAME} rosidl_typesupport_cpp)
  target_link_libraries(test_data_exchange "${typesupport}")
  target_compile_features(test_data_exchange PRIVATE cxx_std_20)
  target_include_directories(test_data_exchange PRIVATE include)
endif()
ament_export_dependencies(rosidl_default_runtime geometry_msgs)
ament_package()
