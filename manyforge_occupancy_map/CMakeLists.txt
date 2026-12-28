cmake_minimum_required(VERSION 3.15)
project(manyforge_occupancy_map VERSION 0.5.0 LANGUAGES CXX)

option(BUILD_TESTING "Build unit tests" ON)
find_package(Eigen3 REQUIRED)
include(cmake/manyforge_occupancy_map-octomap.cmake)

# The geometry DTOs are header-only. Use Core's canonical header without
# linking the execution Kernel or making it a ROS package.
set(core_include "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_core/include")

add_library(manyforge_occupancy_map STATIC
  src/occupancy_map.cpp
  src/self_filter.cpp
  src/scene_mesh.cpp
  src/serialization.cpp
  src/tree_copy.cpp
  src/removal.cpp
)
add_library(manyforge_occupancy_map::manyforge_occupancy_map ALIAS manyforge_occupancy_map)
target_compile_features(manyforge_occupancy_map PUBLIC cxx_std_20)
set_target_properties(manyforge_occupancy_map PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
target_compile_options(manyforge_occupancy_map PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(manyforge_occupancy_map PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${core_include}>
)
target_link_libraries(manyforge_occupancy_map
  PUBLIC octomap
  PRIVATE coal::coal Eigen3::Eigen Qhull::qhull_r
)

if(BUILD_TESTING)
  enable_testing()
  find_package(GTest REQUIRED)
  find_package(Threads REQUIRED)
  include(GoogleTest)
  add_executable(test_occupancy_map
    test/test_occupancy_map.cpp
    test/test_filter.cpp
    test/test_codec.cpp
    test/test_concurrent.cpp
    test/test_retention.cpp
    test/test_node_ceiling.cpp
    test/test_policy.cpp
    test/test_release.cpp
  )
  target_include_directories(test_occupancy_map PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(test_occupancy_map PRIVATE
    manyforge_occupancy_map
    Eigen3::Eigen
    coal::coal
    Threads::Threads
    GTest::gtest_main
  )
  gtest_discover_tests(test_occupancy_map)
endif()
