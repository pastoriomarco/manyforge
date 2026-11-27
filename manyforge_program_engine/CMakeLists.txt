cmake_minimum_required(VERSION 3.14)
project(manyforge_program_engine VERSION 0.4.0 LANGUAGES CXX)

# The Program engine (engine-receiver contract §1): one event loop that owns
# every run's tree, its kept links to the execution host and the Manager,
# the Program clock. ROS-free C++; no Python, no HTTP, no plugin loader and
# no node host (OD-404).
#
# Standalone (this directory as the source root) it builds the engine library
# and its tests. Inside the Headless graph, where manyforge::gateway exists,
# it also builds the `manyforge_program_engine` executable.
# TODO(S2.5): the Headless graph adds this directory, so the engine is built
# in the same build as manyforge_manager_daemon and installed beside it.

cmake_policy(SET CMP0077 NEW)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_options(-Wall -Wextra -Werror -pedantic)

find_package(Threads REQUIRED)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(MANYFORGE_PROGRAM_ENGINE_TESTING_DEFAULT ON)
else()
  set(MANYFORGE_PROGRAM_ENGINE_TESTING_DEFAULT OFF)
endif()
option(
  MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING
  "Build the Program engine's tests"
  ${MANYFORGE_PROGRAM_ENGINE_TESTING_DEFAULT})

# The engine link (S1.4) and, through it, the content-identity codec.
set(
  MANYFORGE_PRIVATE_STREAM_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_private_stream"
  CACHE PATH
  "Path to the shared private stream server source tree")
if(NOT TARGET manyforge::engine_link)
  add_subdirectory(
    "${MANYFORGE_PRIVATE_STREAM_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_private_stream"
    EXCLUDE_FROM_ALL)
endif()

# The core types: the generated error catalog and the process diagnostics.
set(
  MANYFORGE_CORE_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_core"
  CACHE PATH
  "Path to the manyforge_core source tree")
if(NOT TARGET manyforge_core)
  set(_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING_WAS_DEFINED FALSE)
  if(DEFINED BUILD_TESTING)
    set(_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING_WAS_DEFINED TRUE)
    set(_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING "${BUILD_TESTING}")
  endif()
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${MANYFORGE_CORE_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_core"
    EXCLUDE_FROM_ALL)
  if(_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING_WAS_DEFINED)
    set(BUILD_TESTING "${_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING}")
  else()
    unset(BUILD_TESTING)
  endif()
endif()
# The one Program expression engine and the value-path grammar (S2.2):
# manyforge::expression through the deployment verification substrate, the
# targets the Headless graph already builds.
set(
  MANYFORGE_DEPLOYMENT_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_deployment"
  CACHE PATH
  "Path to the manyforge_deployment source tree")
if(NOT TARGET manyforge::deployment_verification_core)
  set(_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING_WAS_DEFINED FALSE)
  if(DEFINED BUILD_TESTING)
    set(_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING_WAS_DEFINED TRUE)
    set(_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING "${BUILD_TESTING}")
  endif()
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_deployment"
    EXCLUDE_FROM_ALL)
  if(_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING_WAS_DEFINED)
    set(BUILD_TESTING "${_MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING}")
  else()
    unset(BUILD_TESTING)
  endif()
endif()
if(NOT TARGET manyforge::engine_link OR NOT TARGET manyforge_core OR
   NOT TARGET manyforge::deployment_verification_core OR
   NOT TARGET manyforge::expression)
  message(FATAL_ERROR
    "manyforge_program_engine could not resolve the engine link, the core "
    "types or the expression engine")
endif()

add_library(manyforge_program_engine_core STATIC
  src/clock.cpp
  src/engine_inbox.cpp
  src/engine_link_port.cpp
  src/event_loop.cpp
  src/eventfd_waiter.cpp
  src/attempt_inputs.cpp
  src/captured_program.cpp
  src/node_availability.cpp
  src/catalog_rules.cpp
  src/cycle_journal.cpp
  src/cycle_owner.cpp
  src/json_text.cpp
  src/late_series.cpp
  src/look_ahead.cpp
  src/node_action_base.cpp
  src/node_actions.cpp
  src/persistent_register.cpp
  src/pose_math.cpp
  src/program_values.cpp
  src/records_writer.cpp
  src/request_keys.cpp
  src/run.cpp
  src/run_owner.cpp
  src/scene_preparation.cpp
  src/stop_outcome.cpp
  src/types.cpp
  src/value_publication.cpp
  src/value_store.cpp
  src/wait.cpp)
add_library(manyforge::program_engine_core ALIAS manyforge_program_engine_core)
target_include_directories(manyforge_program_engine_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
find_package(SQLite3 3.37 REQUIRED)
target_link_libraries(manyforge_program_engine_core PUBLIC
  SQLite::SQLite3
  manyforge::engine_link
  manyforge::content_identity
  manyforge::deployment_verification_core
  manyforge::expression
  manyforge_core
  Threads::Threads)
set_target_properties(manyforge_program_engine_core PROPERTIES
  POSITION_INDEPENDENT_CODE ON)

# The process: its first connects go through the gateway's PinnedRunRoot.
if(TARGET manyforge::gateway)
  add_executable(manyforge_program_engine src/main.cpp)
  target_link_libraries(manyforge_program_engine PRIVATE
    manyforge_program_engine_core
    manyforge::gateway)
endif()

if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  enable_testing()
  find_package(GTest REQUIRED)
  include(GoogleTest)
  set(MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS "60" CACHE STRING
      "Per-test timeout for manyforge_program_engine gtest cases")

  foreach(_engine_test
      test_program_clock
      test_composites
      test_repeat_retry
      test_turns
      test_wake_quiescence
      test_loop_pacing
      test_late_series
      test_engine_inbox
      test_value_store
      test_value_publication
      test_attempt_inputs
      test_persistent_register
      test_records_writer
      test_catalog_rules
      test_captured_program
      test_node_availability
      test_look_ahead
      test_node_actions
      test_simulation_nodes
      test_node_e4
      test_halt_waits
      test_stop_outcome
      test_run_owner
      test_cycle_owner
      test_scene_preparation)
    # Prefixed: the targets stay unique inside the Headless graph.
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# S2.5: the process surface (P1, P2), the liveness answers (P3), the loop
# driver, the History record entries (P4) and the command line. The sockets
# themselves are the gateway's (program_link.hpp), linked by the executable.
target_sources(manyforge_program_engine_core PRIVATE
  src/engine_liveness.cpp
  src/engine_options.cpp
  src/engine_surface.cpp
  src/history_records.cpp
  src/applied_reads.cpp
  src/retained_model_map.cpp
  src/stored_value_commands.cpp)

if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_engine_options
      test_engine_surface
      test_engine_liveness
      test_history_records
      test_records_delivery
      test_stored_value_commands
      test_retained_model_map)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# S2.6: the model receiver's requests (L3) and their test.
target_sources(manyforge_program_engine_core PRIVATE src/model_requests.cpp)
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_test_model_requests test/test_model_requests.cpp)
  target_include_directories(program_engine_test_model_requests PRIVATE test)
  target_link_libraries(program_engine_test_model_requests PRIVATE
    manyforge_program_engine_core
    GTest::gtest_main)
  gtest_discover_tests(program_engine_test_model_requests
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
endif()

# S2.6: L3 connected at the first run start with model nodes (model_link.hpp).
target_sources(manyforge_program_engine_core PRIVATE src/model_link.cpp)
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_test_model_link test/test_model_link.cpp)
  target_include_directories(program_engine_test_model_link PRIVATE test)
  target_link_libraries(program_engine_test_model_link PRIVATE
    manyforge_program_engine_core
    GTest::gtest_main)
  gtest_discover_tests(program_engine_test_model_link
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
endif()

# S2.8: reference tests ported after their slices (PHASE0-TEST-INVENTORY.md).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_test_reference_ports test/test_reference_ports.cpp)
  target_include_directories(program_engine_test_reference_ports PRIVATE test)
  target_link_libraries(program_engine_test_reference_ports PRIVATE
    manyforge_program_engine_core
    GTest::gtest_main)
  gtest_discover_tests(program_engine_test_reference_ports
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
endif()

# S2.8 step 2: reference tests per source file, areas "Run owner, Stop/Resume/
# Reset" and "Run lifecycle, journal, process" (test/test_ref_<source>.cpp).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_ref_test_program_run_owner
      test_ref_test_nodes
      test_ref_test_runtime
      test_ref_test_cycle_journal
      test_ref_test_cycle_journal_writer
      test_ref_test_node_attempt_history
      test_ref_test_failure_release_revision
      test_ref_test_reset_persistent_keys
      test_ref_test_reset_persistent_keys_register
      test_ref_test_reset_history)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# S2.7 part B: the run starter (Describe, the stored values at run start,
# Build) and the Applied Program's stored-value facts.
target_sources(manyforge_program_engine_core PRIVATE src/run_starter.cpp)
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_test_run_starter test/test_run_starter.cpp)
  target_include_directories(program_engine_test_run_starter PRIVATE test)
  target_link_libraries(program_engine_test_run_starter PRIVATE
    manyforge_program_engine_core
    GTest::gtest_main)
  gtest_discover_tests(program_engine_test_run_starter
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  # S2.7: P1 node_availability end to end with the run starter's join.
  add_executable(program_engine_test_node_availability_p1 test/test_node_availability_p1.cpp)
  target_include_directories(program_engine_test_node_availability_p1 PRIVATE test)
  target_link_libraries(program_engine_test_node_availability_p1 PRIVATE
    manyforge_program_engine_core
    GTest::gtest_main)
  gtest_discover_tests(program_engine_test_node_availability_p1
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
endif()

# S2.8 step 2: reference tests per source file, areas "Interrupts and host
# rules", "Request sending, transport", "Node semantics" and "Blackboard,
# keys, values" (test/test_ref_<source>.cpp).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_ref_test_interrupt_condition
      test_ref_test_bbkey_publication
      test_ref_test_interrupt_state_mirror
      test_ref_test_run_sender
      test_ref_test_program_stop_never_waits
      test_ref_test_owner_calls_leave_the_tick
      test_ref_test_request_keys
      test_ref_test_gateway_calls
      test_ref_test_io_watch_transport
      test_ref_test_executable_node_runtime_a
      test_ref_test_executable_node_runtime_b
      test_ref_test_motion_automatic_retry
      test_ref_test_io_signal_nodes
      test_ref_test_io_output_node
      test_ref_test_gripper_wait
      test_ref_test_operator_nodes
      test_ref_test_recovery_nodes
      test_ref_test_set_tcp_blocked_stop
      test_ref_test_tcp_immediate_receipts
      test_ref_test_active_tcp_values
      test_ref_test_persistent_keys
      test_ref_test_persistent_key_writer
      test_ref_test_persistent_values
      test_ref_test_persistent_cleanup
      test_ref_test_value_path
      test_ref_test_mock_simulation_runner)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# S2.2 / RP-11 follow-up: the between-runs value source and the node-correction
# preview.
target_sources(manyforge_program_engine_core PRIVATE
  src/cell_value_source.cpp
  src/node_preview.cpp)
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_cell_value_source
      test_node_preview)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# S2.8 reference ports (phase 2 of the reference tests): the missing cases of
# manyforge_behavior/tests and manyforge_program_runner/tests that the engine
# can carry (test/test_ref2_<python_file_stem>.cpp).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_ref2_test_direct_active_tcp_input
      test_ref2_test_motion_tcp_snapshot
      test_ref2_test_tcp_lowering
      test_ref2_test_attach_mounted_carrier
      test_ref2_test_dynamic_motion_defaults
      test_ref2_test_program_execution_groups
      test_ref2_test_runtime_controls)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# S2.8 step 2: reference tests ported from manyforge_behavior (request
# content of test_production_ports.py and test_kernel_client.py).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_ref2_test_production_ports
      test_ref2_test_production_ports_b
      test_ref2_test_production_ports_c
      test_ref2_test_production_ports_d
      test_ref2_test_kernel_client)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# S2.8 reference ports, second pass: the v3 scene binding context
# (test/test_ref2_test_v3_scene_binding_context.cpp).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_ref2_test_v3_scene_binding_context)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# S2.8 reference ports, third pass: the Active TCP mirror write of the
# runner's I/O reference transport (test/test_ref2_test_v3_io_reference_transport.cpp).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_ref2_test_v3_io_reference_transport)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()
