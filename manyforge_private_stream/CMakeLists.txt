cmake_minimum_required(VERSION 3.14)
project(manyforge_private_stream VERSION 0.4.2 LANGUAGES CXX)

# Server side shared by ManyForge's private SEQPACKET streams: descriptor
# holder, send with deadline, error frame, peer check and subscriber pool.
# Transport, not core: no ROS and no manyforge_core.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The link schemas (OD-470 (f), (w)): the engine link's frames are the L1-L3
# roots (engine_link.hpp). Added before this package's compile options, so the
# generated code keeps the options link_schema sets itself (the same guard as
# manyforge_program_engine/CMakeLists.txt: whichever package comes first adds it).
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

add_compile_options(-Wall -Wextra -Werror -pedantic)

find_package(Threads REQUIRED)

set(
  MANYFORGE_CONTENT_IDENTITY_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_content_identity"
  CACHE PATH
  "Path to the shared ManyForge RFC 8785/content-identity library")
get_filename_component(
  MANYFORGE_CONTENT_IDENTITY_SOURCE_DIR
  "${MANYFORGE_CONTENT_IDENTITY_SOURCE_DIR}"
  ABSOLUTE)
if(NOT TARGET manyforge_content_identity)
  add_subdirectory(
    "${MANYFORGE_CONTENT_IDENTITY_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_content_identity"
    EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET manyforge::content_identity)
  message(FATAL_ERROR
    "manyforge_private_stream could not resolve the shared content-identity target")
endif()

add_library(manyforge_private_stream INTERFACE)
add_library(manyforge::private_stream ALIAS manyforge_private_stream)
target_include_directories(manyforge_private_stream INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_features(manyforge_private_stream INTERFACE cxx_std_20)
target_link_libraries(manyforge_private_stream INTERFACE
  manyforge::content_identity
  Threads::Threads)

# The engine link `manyforge.engine_link.v1` (engine-receiver contract §1):
# its frames, codec and link rules, and the receiver's end of a link. Shared by the
# Program engine (through manyforge::gateway), the execution host and the
# Manager. Transport, not core: no ROS and no manyforge_core.
add_library(manyforge_engine_link STATIC
  src/engine_link.cpp
  src/engine_link_connection.cpp)
add_library(manyforge::engine_link ALIAS manyforge_engine_link)
target_link_libraries(manyforge_engine_link PUBLIC manyforge::private_stream manyforge::link_schema)
set_target_properties(manyforge_engine_link PROPERTIES
  POSITION_INDEPENDENT_CODE ON)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(MANYFORGE_PRIVATE_STREAM_TESTING_DEFAULT ON)
else()
  set(MANYFORGE_PRIVATE_STREAM_TESTING_DEFAULT OFF)
endif()
option(
  MANYFORGE_PRIVATE_STREAM_BUILD_TESTING
  "Build standalone private-stream tests"
  ${MANYFORGE_PRIVATE_STREAM_TESTING_DEFAULT})

if(MANYFORGE_PRIVATE_STREAM_BUILD_TESTING)
  enable_testing()
  find_package(GTest REQUIRED)
  include(GoogleTest)

  add_executable(test_private_stream_server
    test/test_private_stream_server.cpp)
  target_link_libraries(test_private_stream_server PRIVATE
    manyforge::private_stream
    GTest::gtest_main)
  gtest_discover_tests(test_private_stream_server
    PROPERTIES TIMEOUT 60)

  add_executable(test_packet_framing test/test_packet_framing.cpp)
  target_link_libraries(test_packet_framing PRIVATE
    manyforge::private_stream
    GTest::gtest_main)
  gtest_discover_tests(test_packet_framing PROPERTIES TIMEOUT 60)

  # The typed refusals and error frames: today's JSON bytes through the
  # schema's production canonical writer (decision 8).
  add_executable(test_engine_link_errors test/test_engine_link_errors.cpp)
  target_link_libraries(test_engine_link_errors PRIVATE
    manyforge_engine_link
    manyforge::link_schema_canonical
    GTest::gtest_main)
  gtest_discover_tests(test_engine_link_errors PROPERTIES TIMEOUT 60)

  # The receiver's one queue per connection (OD-470 (bo), (bp), 145 A) against
  # a real engine end: slots, coalescing, ordered edges, the link's end on an
  # overflow, no allocation after configuration (C2).
  add_executable(test_engine_link_receiver test/test_engine_link_receiver.cpp)
  target_link_libraries(test_engine_link_receiver PRIVATE
    manyforge_engine_link
    GTest::gtest_main)
  gtest_discover_tests(test_engine_link_receiver PROPERTIES TIMEOUT 120)
endif()
