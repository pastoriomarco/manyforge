cmake_minimum_required(VERSION 3.14)

# manyforge_collision engine integration tests. Built by
# manyforge_collision/CMakeLists.txt when BUILD_TESTING is on.
if(NOT TARGET manyforge_collision)
  message(FATAL_ERROR "tests/cpp requires target manyforge_collision")
endif()

find_package(GTest REQUIRED)
find_package(Threads REQUIRED)
include(GoogleTest)

add_executable(test_collision_engine_integration
  test_collision_engine_integration.cpp)
target_include_directories(test_collision_engine_integration PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_collision_engine_integration PRIVATE
  manyforge_collision GTest::gtest_main)

# The occupancy map in the collision engine (OD-649), and its narrow phase.
# The engine test drives the real map core (its own tests belong to its lane).
if(NOT TARGET manyforge_occupancy_map)
  set(_MANYFORGE_TESTS_CPP_BUILD_TESTING "${BUILD_TESTING}")
  set(BUILD_TESTING OFF)
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../manyforge_occupancy_map"
                   "${CMAKE_CURRENT_BINARY_DIR}/manyforge_occupancy_map"
                   EXCLUDE_FROM_ALL)
  set(BUILD_TESTING "${_MANYFORGE_TESTS_CPP_BUILD_TESTING}")
  unset(_MANYFORGE_TESTS_CPP_BUILD_TESTING)
endif()
add_executable(test_occupancy_collision test_occupancy_collision.cpp)
target_link_libraries(test_occupancy_collision PRIVATE
  manyforge_collision manyforge_occupancy_map::manyforge_occupancy_map
  Threads::Threads GTest::gtest_main)
add_executable(test_occupancy_map_query test_occupancy_map_query.cpp)
target_link_libraries(test_occupancy_map_query PRIVATE
  manyforge_collision GTest::gtest_main)

# Mesh depth (OD-363). Its benchmark is a disabled test:
#   test_mesh_depth --gtest_also_run_disabled_tests --gtest_filter='*Benchmark*'
add_executable(test_mesh_depth test_mesh_depth.cpp)
target_link_libraries(test_mesh_depth PRIVATE
  manyforge_collision GTest::gtest_main)
if(TARGET manyforge_mesh_file_topology)
  target_link_libraries(test_mesh_depth PRIVATE manyforge_mesh_file_topology)
  target_compile_definitions(test_mesh_depth PRIVATE MANYFORGE_MESH_FILE_TOPOLOGY=1)
endif()

if(NOT DEFINED MANYFORGE_GTEST_TIMEOUT_SECONDS)
  set(MANYFORGE_GTEST_TIMEOUT_SECONDS 60)
endif()
gtest_discover_tests(test_collision_engine_integration
  PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
gtest_discover_tests(test_mesh_depth
  PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
gtest_discover_tests(test_occupancy_collision
  PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
gtest_discover_tests(test_occupancy_map_query
  PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
