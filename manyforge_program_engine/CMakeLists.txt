cmake_minimum_required(VERSION 3.14)
project(manyforge_program_engine VERSION 0.5.2 LANGUAGES CXX)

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

# The test view of the link schemas (json_view) is built with the engine's
# tests. Set before the engine link: its directory adds the link schema
# package first.
set(MANYFORGE_LINK_SCHEMA_BUILD_TESTING ${MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING})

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
  src/engine_link_port.cpp
  src/event_loop.cpp
  src/urgent_stop_port.cpp
  src/eventfd_waiter.cpp
  src/attempt_inputs.cpp
  src/bounded_tables.cpp
  src/captured_program.cpp
  src/node_availability.cpp
  src/catalog_rules.cpp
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
  src/run_image.cpp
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
target_link_libraries(manyforge_program_engine_core PUBLIC
  manyforge::link_schema
  manyforge::engine_link
  manyforge::content_identity
  manyforge::deployment_verification_core
  manyforge::expression
  manyforge_core
  Threads::Threads)
set_target_properties(manyforge_program_engine_core PROPERTIES
  POSITION_INDEPENDENT_CODE ON)

# The link schemas (OD-470 (f), (w)): the P2 status stream's encoders.
set(
  MANYFORGE_LINK_SCHEMA_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_link_schema"
  CACHE PATH
  "Path to the link schema package")
if(NOT TARGET manyforge::link_schema)
  add_subdirectory(
    "${MANYFORGE_LINK_SCHEMA_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_link_schema"
    EXCLUDE_FROM_ALL)
endif()
target_sources(manyforge_program_engine_core PRIVATE src/status_stream.cpp)
# P1 (OD-470 (aw) N8, (bj) 130) and the typed OperationIntent (OD-470 (bl) 137).
target_sources(manyforge_program_engine_core PRIVATE
  src/operation_intent.cpp
  src/operation_intent_in.cpp
  src/program_command_port.cpp)
target_link_libraries(manyforge_program_engine_core PUBLIC manyforge::link_schema
  manyforge::link_schema_canonical
  manyforge::link_schema_node_parameters)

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
  # Every engine test links the test-only canonical-JSON view of the link
  # schemas (json_view): its support builds the receiver frames and reads the
  # sent requests through it (link_frame_support.hpp).
  set(MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS "60" CACHE STRING
      "Per-test timeout for manyforge_program_engine gtest cases")

  # The tests' common headers (generated link schemas, gtest, the engine's
  # core headers) are parsed once into a precompiled header that every test
  # executable reuses; see the REUSE_FROM loop at the end of this file.
  add_library(program_engine_test_pch STATIC test/test_pch.cpp)
  target_include_directories(program_engine_test_pch PRIVATE test)
  target_link_libraries(program_engine_test_pch PRIVATE
    manyforge_program_engine_core
    manyforge_link_schema_json_view GTest::gtest_main)
  target_precompile_headers(program_engine_test_pch PRIVATE test/test_pch.hpp)

  foreach(_engine_test
      test_program_clock
      test_composites
      test_repeat_retry
      test_turns
      test_wake_quiescence
      test_run_allocations
      test_instant_arrival
      test_engine_link_port
      test_urgent_stops
      test_loop_pacing
      test_late_series
      test_value_store
      test_value_rules
      test_value_publication
      test_attempt_inputs
      test_persistent_register
      test_records_writer
      test_catalog_rules
      test_captured_program
      test_node_availability
      test_look_ahead
      test_node_actions
      test_dx4299_node_action_shapes
      test_dx4306_examples_fixes
      test_simulation_nodes
      test_data_exchange_node
      test_perception_nodes
      test_node_e4
      test_halt_waits
      test_stop_outcome
      # S2b A5: an owner refusal keeps its LinkError whole.
      test_typed_error_owner_refusal
      test_e_wave2_bounds
      test_run_owner
      test_owner_reaction
      test_cycle_owner
      test_frame_bytes
      test_scene_preparation
      # 0.4.2 characterization (policy rule 3), ported to the 0.4.2 run API.
      test_char_nodes_tree)
    # Prefixed: the targets stay unique inside the Headless graph.
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      manyforge_link_schema_json_view GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
  # OD-455: the instant-node rule over the shipped catalog.
  target_compile_definitions(program_engine_test_catalog_rules PRIVATE
    MANYFORGE_NODE_CATALOG_YAML="${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_behavior/resources/node_catalog.yaml")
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
  src/stored_value_commands.cpp)

if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_engine_options
      test_engine_surface
      test_engine_liveness
      test_history_records
      test_history_flight_recorder
      test_records_delivery
      test_stored_value_commands)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      manyforge_link_schema_json_view GTest::gtest_main)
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
    manyforge_link_schema_json_view GTest::gtest_main)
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
    manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_model_link
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
endif()

# S2.8: reference tests ported after their slices.
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_test_reference_ports test/test_reference_ports.cpp)
  target_include_directories(program_engine_test_reference_ports PRIVATE test)
  target_link_libraries(program_engine_test_reference_ports PRIVATE
    manyforge_program_engine_core
    manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_reference_ports
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
endif()

# OD-470 (w): the P2 snapshot and deltas against today's frame.
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_test_status_stream test/test_status_stream.cpp)
  target_include_directories(program_engine_test_status_stream PRIVATE test)
  target_link_libraries(program_engine_test_status_stream PRIVATE
    manyforge_program_engine_core manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_status_stream
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  # P1 on the loop (OD-470 (aw) N8, (bd) 95, (bj) 130, (bl) 137); the
  # test-only canonical-JSON view builds the requests and reads the answers.
  add_executable(program_engine_test_program_command_port
    test/test_program_command_port.cpp)
  target_include_directories(program_engine_test_program_command_port PRIVATE test)
  target_compile_definitions(program_engine_test_program_command_port PRIVATE
    REAL_PRODUCER_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/real_producers")
  target_link_libraries(program_engine_test_program_command_port PRIVATE
    manyforge_program_engine_core manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_program_command_port
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  # C2 (policy rule 9): no allocation at a publication point.
  add_executable(program_engine_test_status_stream_allocations test/test_status_stream_allocations.cpp)
  target_include_directories(program_engine_test_status_stream_allocations PRIVATE test)
  target_link_libraries(program_engine_test_status_stream_allocations PRIVATE
    manyforge_program_engine_core manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_status_stream_allocations
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
endif()

# S2.8 step 2: reference tests per source file, areas "Run owner, Stop/Resume/
# Reset" and "Run lifecycle, journal, process" (test/test_ref_<source>.cpp).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_ref_test_program_run_owner
      test_ref_test_nodes
      test_ref_test_runtime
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
      manyforge_link_schema_json_view GTest::gtest_main)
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
    manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_run_starter
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  # S2.7: P1 node_availability end to end with the run starter's join.
  add_executable(program_engine_test_node_availability_p1 test/test_node_availability_p1.cpp)
  target_include_directories(program_engine_test_node_availability_p1 PRIVATE test)
  target_link_libraries(program_engine_test_node_availability_p1 PRIVATE
    manyforge_program_engine_core
    manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_node_availability_p1
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  # OD-499: one regression test per engine defect fixed at its cause.
  foreach(_engine_test
      test_od499_b1
      test_od499_b3
      test_od499_b4
      test_od499_b7
      test_od499_b8
      test_od499_bb_lost
      test_od499_p1
      test_od499_p2
      test_od499_p3
      test_od499_p5
      test_od499_p8
      test_od499_scene_commit)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      manyforge_link_schema_json_view GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
  # OD-502: one regression test per item (E-fix round 2).
  foreach(_engine_test
      test_od502_pause_join
      test_od502_result_errors)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      manyforge_link_schema_json_view GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
  # OD-505: one regression test per row (E-fix round 3).
  foreach(_engine_test
      test_od505_latch
      test_od505_history_f4
      test_od505_catalog_sim)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      manyforge_link_schema_json_view GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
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
      # OD-470 (bg) 111: a subject declared after the host's push.
      test_declared_subjects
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
      test_ref_test_io_anomaly_values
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
      manyforge_link_schema_json_view GTest::gtest_main)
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
      manyforge_link_schema_json_view GTest::gtest_main)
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
      manyforge_link_schema_json_view GTest::gtest_main)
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
      manyforge_link_schema_json_view GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
  # OD-470 (bl) 137: the producers' operations against the production
  # canonical writer, read in by the test-only view (operation_oracle_support.hpp).
  foreach(_engine_test
      test_ref2_test_production_ports
      test_ref2_test_production_ports_b
      test_ref2_test_production_ports_d)
    target_link_libraries(program_engine_${_engine_test} PRIVATE manyforge_link_schema_json_view)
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
      manyforge_link_schema_json_view GTest::gtest_main)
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
      manyforge_link_schema_json_view GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# S2.8 reference ports, fourth pass (test/test_ref4_*.cpp).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_ref4_test_failure_release_revision
      test_ref4_test_gripper_wait
      test_ref4_test_run_sender
      test_ref4_test_runtime_controls
      test_ref5_test_runtime_R1
      test_ref5_test_runtime_R1_owner
      test_ref5_test_production_ports_P2
      test_ref5_test_production_ports_P2b
      test_ref5_test_production_ports_P1
      test_ref5_test_production_ports_P1b
      test_ref6_test_runtime_controls
      test_ref6_test_failure_release_revision
      test_ref6_test_persistent_key_writer
      test_ref6_test_persistent_values
      test_ref6_test_bbkey_publication
      test_ref6_edge_wait_run_starter
      test_ref6_test_runtime_b2
      test_ref6_test_runtime_b2_owner)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      manyforge_link_schema_json_view GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()

# Reference ports for the remaining production port cases.
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  if(NOT TARGET manyforge::scene_value_codec)
    set(_MANYFORGE_ENGINE_SCENE_BUILD_TESTING_WAS_DEFINED FALSE)
    if(DEFINED BUILD_TESTING)
      set(_MANYFORGE_ENGINE_SCENE_BUILD_TESTING_WAS_DEFINED TRUE)
      set(_MANYFORGE_ENGINE_SCENE_BUILD_TESTING "${BUILD_TESTING}")
    endif()
    set(BUILD_TESTING OFF)
    add_subdirectory(
      "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_scene"
      "${CMAKE_CURRENT_BINARY_DIR}/manyforge_scene"
      EXCLUDE_FROM_ALL)
    if(_MANYFORGE_ENGINE_SCENE_BUILD_TESTING_WAS_DEFINED)
      set(BUILD_TESTING "${_MANYFORGE_ENGINE_SCENE_BUILD_TESTING}")
    else()
      unset(BUILD_TESTING)
    endif()
  endif()
  foreach(_engine_test
      test_ref7_test_production_ports_latch
      test_ref7_test_production_ports_observation
      test_ref7_test_production_ports_scene
      test_ref7_test_production_ports_scope)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      manyforge_link_schema_json_view GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
  target_link_libraries(program_engine_test_ref7_test_production_ports_scene PRIVATE manyforge::scene_value_codec)
endif()

# S2.8 reference ports, round H (test/test_ref8_*.cpp).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  foreach(_engine_test
      test_ref8_test_executable_node_runtime_H14
      test_ref8_test_interrupt_state_mirror_H07
      test_ref8_test_interrupt_state_mirror_H08
      test_ref8_test_interrupt_state_mirror_H09
      test_ref8_test_interrupt_state_mirror_H10
      test_ref8_test_interrupt_state_mirror_H11
      test_ref8_test_io_signal_nodes_H15
      test_ref8_test_mock_simulation_off_the_tick_H18
      test_ref8_test_mock_simulation_runner_H16
      test_ref8_test_mock_simulation_runner_H17
      test_ref8_test_motion_automatic_retry_H12
      test_ref8_test_motion_automatic_retry_H13
      test_ref8_test_program_run_owner_H19
      test_ref8_test_runtime_H01
      test_ref8_test_runtime_H02
      test_ref8_test_runtime_H03
      test_ref8_test_runtime_H04
      test_ref8_test_runtime_H05
      test_ref8_test_runtime_H06)
    set(_target program_engine_${_engine_test})
    add_executable(${_target} test/${_engine_test}.cpp)
    target_include_directories(${_target} PRIVATE test)
    target_link_libraries(${_target} PRIVATE
      manyforge_program_engine_core
      manyforge_link_schema_json_view GTest::gtest_main)
    gtest_discover_tests(${_target}
      PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
  endforeach()
endif()


# DX-4324: Real-producer conformance tests, freshness check, and lint guard.
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_test_real_producer_conformance
    test/test_real_producer_conformance.cpp)
  target_include_directories(program_engine_test_real_producer_conformance PRIVATE test)
  target_compile_definitions(program_engine_test_real_producer_conformance PRIVATE
    REAL_PRODUCER_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/real_producers")
  # OD-470 (bj) 130: the fixtures' JSON becomes P1 requests through the
  # test-only canonical-JSON view (never linked into production).
  target_link_libraries(program_engine_test_real_producer_conformance PRIVATE
    manyforge_program_engine_core manyforge_link_schema_json_view
    manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_real_producer_conformance
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})

  add_executable(program_engine_test_real_producer_l3_conformance
    test/test_real_producer_l3_conformance.cpp)
  target_include_directories(program_engine_test_real_producer_l3_conformance PRIVATE test)
  target_compile_definitions(program_engine_test_real_producer_l3_conformance PRIVATE
    REAL_PRODUCER_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/real_producers")
  target_link_libraries(program_engine_test_real_producer_l3_conformance PRIVATE
    manyforge_program_engine_core
    manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_real_producer_l3_conformance
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})

  add_executable(program_engine_test_real_producer_l1_conformance
    test/test_real_producer_l1_conformance.cpp
    test/test_l1_stop_class.cpp)
  target_link_libraries(program_engine_test_real_producer_l1_conformance PRIVATE
    manyforge_program_engine_core manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_real_producer_l1_conformance
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})

  # S2.8: the E1/E2 seeded harness (first version, phase 2: no look-ahead or
  # blending axes yet); real producer samples, one Mock example Program.
  add_executable(program_engine_test_seeded_harness test/test_seeded_harness.cpp)
  target_include_directories(program_engine_test_seeded_harness PRIVATE test)
  target_compile_definitions(program_engine_test_seeded_harness PRIVATE
    REAL_PRODUCER_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/real_producers"
    MANYFORGE_EXAMPLES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../examples")
  target_link_libraries(program_engine_test_seeded_harness PRIVATE
    manyforge_program_engine_core manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_seeded_harness
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})

  if(EXISTS "/opt/manyforge/venv/bin/python3")
    set(_MANYFORGE_TEST_PYTHON "/opt/manyforge/venv/bin/python3")
  else()
    find_program(_MANYFORGE_TEST_PYTHON python3 REQUIRED)
  endif()
  get_filename_component(_MANYFORGE_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
  add_test(
    NAME RealProducerFixturesFresh
    COMMAND "${_MANYFORGE_TEST_PYTHON}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/generate_real_producer_fixtures.py"
            --check)
  set_tests_properties(RealProducerFixturesFresh PROPERTIES
    ENVIRONMENT "PYTHONPATH=${_MANYFORGE_REPO_ROOT}:${_MANYFORGE_REPO_ROOT}/manyforge_behavior"
    TIMEOUT 30)
  add_test(NAME L1RealProducerManifestFresh
    COMMAND "${_MANYFORGE_TEST_PYTHON}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/generate_l1_producer_fixtures.py"
            --manifest-only)
  # OD-499 (62) B9: the Composer's `program_cycle` fixtures are written by
  # Headless's generate_program_cycle_fixtures (the Manager makes them).
  add_test(
    NAME NoInventedWireShapesLint
    COMMAND "${_MANYFORGE_TEST_PYTHON}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test/test_no_invented_wire_shapes.py")
  set_tests_properties(NoInventedWireShapesLint PROPERTIES TIMEOUT 30)
endif()

# E5: one wide Parallel meets no capacity refusal. The engine's real
# requests go through the execution host's real router (its source compiled
# in, ROS-free), sized by the host's own SizeRunCapacities.
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_test_wide_parallel_capacity
    test/test_wide_parallel_capacity.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_roboplan/src/execution_host_engine_routing.cpp")
  target_include_directories(program_engine_test_wide_parallel_capacity PRIVATE
    test "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_roboplan/src")
  target_link_libraries(program_engine_test_wide_parallel_capacity PRIVATE
    manyforge_program_engine_core manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_wide_parallel_capacity
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
endif()

# The look-ahead and run-owner tests also run on the execution host's real router, element
# tables and facts publisher (the ROS-free sources of its
# manyforge_roboplan_engine_routing library).
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  set(_MANYFORGE_HOST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_roboplan")
  add_library(execution_host_engine_side_for_tests STATIC
    "${_MANYFORGE_HOST_DIR}/src/execution_host_engine_routing.cpp"
    "${_MANYFORGE_HOST_DIR}/src/execution_host_engine_facts.cpp"
    "${_MANYFORGE_HOST_DIR}/src/execution_host_engine_elements.cpp"
    "${_MANYFORGE_HOST_DIR}/src/execution_host_motion_triggers.cpp"
    "${_MANYFORGE_HOST_DIR}/src/execution_host_simulation_requests.cpp"
    "${_MANYFORGE_HOST_DIR}/src/execution_host_perception.cpp"
    "${_MANYFORGE_HOST_DIR}/src/execution_host_typed_values.cpp"
    "${_MANYFORGE_HOST_DIR}/src/execution_host_history_record.cpp"
    "${_MANYFORGE_HOST_DIR}/src/host_error_report.cpp")
  target_include_directories(execution_host_engine_side_for_tests SYSTEM PUBLIC
    "${_MANYFORGE_HOST_DIR}/src" "${_MANYFORGE_HOST_DIR}/include")
  # The host package's own warning set.
  target_compile_options(execution_host_engine_side_for_tests PRIVATE
    -Wno-pedantic -Wno-deprecated-copy)
  target_link_libraries(execution_host_engine_side_for_tests PUBLIC
    manyforge_core manyforge::engine_link manyforge::link_schema
    manyforge::link_schema_canonical manyforge::content_identity
    Threads::Threads)
  foreach(_host_test test_look_ahead test_run_owner)
    target_link_libraries(program_engine_${_host_test} PRIVATE
      execution_host_engine_side_for_tests)
  endforeach()
endif()

# S2.8 measurements (OD-441): the engine's own share of edge to reaction,
# timed in process. A measurement, not a test: built with the tests, never
# registered with ctest (a time figure must not fail a build by itself,
# OD-240); scripts/latency/run-latency-suite.sh runs it.
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_perf_reaction test/perf_reaction.cpp)
  target_include_directories(program_engine_perf_reaction PRIVATE test)
  target_link_libraries(program_engine_perf_reaction PRIVATE
    manyforge_program_engine_core manyforge_link_schema_json_view GTest::gtest)
endif()

# E12: the Stop outcome table on the run-owner rig (Stop kind x node state x
# moment), its facts the real-producer samples.
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  add_executable(program_engine_test_e12_stop_outcome_table
    test/test_e12_stop_outcome_table.cpp)
  target_include_directories(program_engine_test_e12_stop_outcome_table PRIVATE test)
  target_compile_definitions(program_engine_test_e12_stop_outcome_table PRIVATE
    REAL_PRODUCER_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/real_producers")
  target_link_libraries(program_engine_test_e12_stop_outcome_table PRIVATE
    manyforge_program_engine_core manyforge_link_schema_json_view GTest::gtest_main)
  gtest_discover_tests(program_engine_test_e12_stop_outcome_table
    PROPERTIES TIMEOUT ${MANYFORGE_PROGRAM_ENGINE_GTEST_TIMEOUT_SECONDS})
endif()

# Every test executable (and the perf measurement) reuses the precompiled
# header of program_engine_test_pch; the target set is whatever the blocks
# above defined.
if(MANYFORGE_PROGRAM_ENGINE_BUILD_TESTING)
  get_directory_property(_engine_targets BUILDSYSTEM_TARGETS)
  foreach(_target ${_engine_targets})
    if(_target MATCHES "^program_engine_(test_|perf_)" AND
       NOT _target STREQUAL "program_engine_test_pch")
      target_precompile_headers(${_target} REUSE_FROM program_engine_test_pch)
    endif()
  endforeach()
endif()
