cmake_minimum_required(VERSION 3.14)
project(manyforge_contract_tests LANGUAGES CXX)

# The 0.4.2 contract tests that need no ROS (OD-470 (ab), (aj)): the
# schema-generated link stand-ins against each other, and the five
# cross-language digests' C++ half against the shared golden vectors.
# The process-level contract tests over the real sockets are in
# manyforge_headless_api/process_tests (test-all.sh `e2e`).

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()
find_package(GTest REQUIRED)
include(GoogleTest)

set(MANYFORGE_REPOSITORY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
add_subdirectory("${MANYFORGE_REPOSITORY_ROOT}/manyforge_link_schema"
                 "${CMAKE_CURRENT_BINARY_DIR}/manyforge_link_schema" EXCLUDE_FROM_ALL)
if(NOT TARGET manyforge_content_identity)
  add_subdirectory("${MANYFORGE_REPOSITORY_ROOT}/manyforge_content_identity"
                   "${CMAKE_CURRENT_BINARY_DIR}/manyforge_content_identity" EXCLUDE_FROM_ALL)
endif()
# The engine link's rules (EngineSequence, FactRequestRuleOf): the
# stand-ins keep the real peers' rules from their one owner.
if(NOT TARGET manyforge::engine_link)
  add_subdirectory("${MANYFORGE_REPOSITORY_ROOT}/manyforge_private_stream"
                   "${CMAKE_CURRENT_BINARY_DIR}/manyforge_private_stream" EXCLUDE_FROM_ALL)
endif()

# The stand-ins' tables, generated from the link schemas at build time
# (OD-470 (bb)); any schema or generator change regenerates them.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(LINK_SCHEMA_PACKAGE "${MANYFORGE_REPOSITORY_ROOT}/manyforge_link_schema")
file(GLOB LINK_SCHEMA_SOURCES CONFIGURE_DEPENDS "${LINK_SCHEMA_PACKAGE}/schema/*.fbs")
set(STANDIN_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(STANDIN_TRAITS "${STANDIN_GENERATED_DIR}/manyforge_contract/link_standin_traits.generated.hpp")
add_custom_command(
  OUTPUT "${STANDIN_TRAITS}"
  COMMAND Python3::Interpreter -B "${CMAKE_CURRENT_SOURCE_DIR}/standins/generate_standins.py"
          --output "${STANDIN_TRAITS}"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/standins/generate_standins.py"
          "${LINK_SCHEMA_PACKAGE}/tools/fbs_model.py"
          "${LINK_SCHEMA_PACKAGE}/tools/generate_link_schema.py"
          ${LINK_SCHEMA_SOURCES}
  COMMENT "link stand-in tables"
  VERBATIM)

add_executable(test_link_standins standins/test_link_standins.cpp "${STANDIN_TRAITS}")
target_include_directories(test_link_standins PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/standins/include" "${STANDIN_GENERATED_DIR}")
target_link_libraries(test_link_standins PRIVATE manyforge::engine_link manyforge::link_schema
                      GTest::gtest_main)
target_compile_options(test_link_standins PRIVATE -Wall -Wextra -Werror)
gtest_discover_tests(test_link_standins PROPERTIES TIMEOUT 60)

add_executable(test_digest_golden_vectors digest_vectors/test_digest_golden_vectors.cpp)
target_link_libraries(test_digest_golden_vectors PRIVATE
  manyforge::content_identity GTest::gtest_main)
target_compile_definitions(test_digest_golden_vectors PRIVATE
  MANYFORGE_DIGEST_VECTORS="${CMAKE_CURRENT_SOURCE_DIR}/digest_vectors/five_digests.json")
target_compile_options(test_digest_golden_vectors PRIVATE -Wall -Wextra -Werror)
gtest_discover_tests(test_digest_golden_vectors PROPERTIES TIMEOUT 60)
