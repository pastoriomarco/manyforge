cmake_minimum_required(VERSION 3.14)
project(manyforge_ros_integration LANGUAGES CXX)
cmake_policy(SET CMP0077 NEW)

# ROS dependencies introduce this ON default later in the graph. Own it before
# creating Core/Deployment targets so the first and subsequent configurations
# agree on their library types; an explicit caller selection still wins.
option(BUILD_SHARED_LIBS "Build the integration graph's shared libraries" ON)

# One graph keeps package-local tests while RoboPlan reuses the production
# targets. It does not replace the packages' independent sanitizer lanes.
option(BUILD_TESTING "Build the integration graph's package tests" ON)
if(BUILD_TESTING)
  enable_testing()
endif()
get_filename_component(MANYFORGE_INTEGRATION_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../.." REALPATH)
set(MANYFORGE_CORE_BUILD_SQLITE_OPERATION_JOURNAL ON)
set(MANYFORGE_BUILD_ROS2_CONTROL_RUNTIME ON)

add_subdirectory("${MANYFORGE_INTEGRATION_SOURCE_DIR}/manyforge_core" core)
add_subdirectory("${MANYFORGE_INTEGRATION_SOURCE_DIR}/manyforge_deployment" deployment)
add_subdirectory("${MANYFORGE_INTEGRATION_SOURCE_DIR}/manyforge_ros2_control_execution" adapter)
# RoboPlan builds the execution host and, against its adapter runtime, the
# adapter families (Mock, simulation_interfaces, xArm, Isaac) with their
# package tests.
add_subdirectory("${MANYFORGE_INTEGRATION_SOURCE_DIR}/manyforge_roboplan" roboplan)
# Preserve the runtime helper's established host/worker artifact locations.
set_target_properties(manyforge_ros2_control_execution_host
  manyforge_roboplan_candidate_worker
  PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
# The existing Headless process fixtures resolve real ROS test hosts and the
# fake candidate worker beside the ROS host and candidate worker. They exist
# only in BUILD_TESTING graphs.
foreach(fixture IN ITEMS
    manyforge_ros2_control_execution_host_pick_place_planning_fixture
    fake_process_candidate_worker)
  if(TARGET ${fixture})
    set_target_properties(${fixture}
      PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  endif()
endforeach()

# The projection fixture keeps its own directory because its output basename
# is the production host name. Never overwrite the production host here.

# The Manager and, on request, the Headless and Core Python modules on this
# graph's targets: the development workbench's whole native closure in one
# tree. Built only when named. Headless keeps its package tests in its own
# standalone tree.
option(MANYFORGE_BUILD_PYTHON_MODULES
  "Register the Headless and Core Python modules against this graph's targets" OFF)
set(MANYFORGE_HEADLESS_BUILD_PYTHON ${MANYFORGE_BUILD_PYTHON_MODULES})
set(_MANYFORGE_INTEGRATION_BUILD_TESTING "${BUILD_TESTING}")
set(BUILD_TESTING OFF)
add_subdirectory("${MANYFORGE_INTEGRATION_SOURCE_DIR}/manyforge_headless"
  headless EXCLUDE_FROM_ALL)
set(BUILD_TESTING "${_MANYFORGE_INTEGRATION_BUILD_TESTING}")
unset(_MANYFORGE_INTEGRATION_BUILD_TESTING)
# The Mock perception provider (OD-361, OD-464 (3)): a ROS process the host's
# component process launcher starts for a perception component on the Mock
# lane; it reads the Manager scene through the Headless gateway.
add_subdirectory("${MANYFORGE_INTEGRATION_SOURCE_DIR}/manyforge_perception_provider/mock"
  perception_mock)
if(MANYFORGE_BUILD_PYTHON_MODULES)
  add_subdirectory("${MANYFORGE_INTEGRATION_SOURCE_DIR}/manyforge_core/python"
    core-python EXCLUDE_FROM_ALL)
endif()

# Report-only ROS hot-path measurement, invoked explicitly after cutover.
# EXCLUDE_FROM_ALL keeps measurement out of ordinary builds and tests.
add_executable(perf_ros2_control_hot_paths EXCLUDE_FROM_ALL
  "${MANYFORGE_INTEGRATION_SOURCE_DIR}/manyforge_ros2_control_execution/test/perf/perf_ros2_control_hot_paths.cpp")
target_compile_features(perf_ros2_control_hot_paths PRIVATE cxx_std_20)
target_include_directories(perf_ros2_control_hot_paths PRIVATE
  "${MANYFORGE_INTEGRATION_SOURCE_DIR}/manyforge_roboplan/test")
target_link_libraries(perf_ros2_control_hot_paths PRIVATE
  manyforge_roboplan_ros2_control_runtime manyforge_roboplan_execution_host_support)
