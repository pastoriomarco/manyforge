cmake_minimum_required(VERSION 3.14)
project(manyforge_link_schema VERSION 0.4.2 LANGUAGES CXX)

# One machine-readable, versioned schema per interface (C7, OD-470): every
# link between ManyForge processes, in FlatBuffers v25.12.19 (schema/*.fbs).
#
# The repository keeps the schemas and the generators only; every generated
# output is produced here, in the build folder (OD-470 (bb)):
# - flatc: the readers and verifiers (`<schema>_generated.h`, zero-copy
#   accessors, no object API; --gen-mutable: the fact frames' FactEdge
#   placeholders and `edge_count` are filled in place, OD-470 (bp) 145);
# - tools/generate_link_schema.py: the encoders, the catalogs and the test
#   view's descriptors;
# - tools/generate_node_parameters.py --native-out: the engine's native node
#   parameters (OD-493: per-kind structs with the catalog defaults, the
#   value-source setters, the parameters_digest writer; library
#   manyforge::link_schema_node_parameters);
# - tools/generate_link_bindings.py --python-out: the Python package
#   (target manyforge_link_schema_python, folder
#   ${CMAKE_CURRENT_BINARY_DIR}/python);
# - flatc --ts: the browser status stream's TypeScript readers (target
#   manyforge_link_schema_ts, folder ${CMAKE_CURRENT_BINARY_DIR}/ts).
# The generated SCHEMAS node_parameters.fbs and runtime_configuration.fbs
# are kept in the repository (a catalog or value-schema change regenerates
# them in the same commit; regen.py --check). The runtime is header-only
# (flatbuffers/*.h); the generators run only at build time.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# FlatBuffers, exact (scripts/setup-docker.sh FLATBUFFERS_PINNED_REF; the
# images install it under /opt/manyforge/flatbuffers-25.12.19).
set(MANYFORGE_FLATBUFFERS_ROOT "/opt/manyforge/flatbuffers-25.12.19"
  CACHE PATH "Install prefix of the pinned FlatBuffers (headers and flatc)")
find_package(flatbuffers 25.12.19 EXACT CONFIG REQUIRED
  HINTS "${MANYFORGE_FLATBUFFERS_ROOT}" NO_DEFAULT_PATH)
if(NOT TARGET flatbuffers::flatc)
  message(FATAL_ERROR "manyforge_link_schema needs the pinned flatc (flatbuffers::flatc)")
endif()
get_target_property(MANYFORGE_FLATBUFFERS_INCLUDE flatbuffers::flatbuffers
  INTERFACE_INCLUDE_DIRECTORIES)
# The generators (the node catalog defaults read node_catalog.yaml through
# manyforge_behavior's validated loader: PyYAML, rfc8785, as in the images).
find_package(Python3 REQUIRED COMPONENTS Interpreter)

# Every schema file (as the generators read them, tools/generate_link_schema.py
# schema_files()): the interface roots and the payload files their includes reach.
set(LINK_SCHEMAS
  common execution_error_details shared node_parameters runtime_configuration operation_journal error_details
  execution_command execution_reply execution_events execution_observations
  l1_values l1 l2 l2_link l3 l3_link
  p1 p1_reply p2 p3 p4 browser_status
  manager_source manager_command manager_command_reply manager_status
  manager_history_reports manager_history_closed manager_history_payloads
  manager_history manager_history_reply
  host_liveness host_management viewer_poses viewer_live)
set(LINK_SCHEMA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/schema")
set(LINK_TOOLS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tools")
set(LINK_GENERATED_ROOT "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(LINK_GENERATED_DIR "${LINK_GENERATED_ROOT}/manyforge_link_schema")
set(LINK_SCHEMA_FILES)
foreach(schema IN LISTS LINK_SCHEMAS)
  list(APPEND LINK_SCHEMA_FILES "${LINK_SCHEMA_DIR}/${schema}.fbs")
endforeach()
set(LINK_GENERATED_HEADERS)
foreach(schema IN LISTS LINK_SCHEMAS)
  set(header "${LINK_GENERATED_DIR}/${schema}_generated.h")
  # Any schema change regenerates every reader (includes are transitive).
  add_custom_command(
    OUTPUT "${header}"
    COMMAND flatbuffers::flatc --cpp --scoped-enums --cpp-std c++17 --gen-mutable
            --include-prefix manyforge_link_schema
            -I "${LINK_SCHEMA_DIR}" -o "${LINK_GENERATED_DIR}"
            "${LINK_SCHEMA_DIR}/${schema}.fbs"
    DEPENDS ${LINK_SCHEMA_FILES} flatbuffers::flatc
    COMMENT "flatc ${schema}.fbs"
    VERBATIM)
  list(APPEND LINK_GENERATED_HEADERS "${header}")
endforeach()

# The encoders, catalogs and the test view's descriptors (one generator run).
set(LINK_ENCODER_OUTPUTS
  "${LINK_GENERATED_DIR}/link_catalog.generated.hpp"
  "${LINK_GENERATED_DIR}/link_minimal.generated.hpp"
  "${LINK_GENERATED_ROOT}/link_schema_descriptors.generated.cpp")
foreach(schema IN LISTS LINK_SCHEMAS)
  list(APPEND LINK_ENCODER_OUTPUTS "${LINK_GENERATED_DIR}/${schema}_encode.generated.hpp")
endforeach()
add_custom_command(
  OUTPUT ${LINK_ENCODER_OUTPUTS}
  COMMAND Python3::Interpreter "${LINK_TOOLS_DIR}/generate_link_schema.py"
          --out "${LINK_GENERATED_ROOT}"
  DEPENDS ${LINK_SCHEMA_FILES} "${LINK_TOOLS_DIR}/generate_link_schema.py"
          "${LINK_TOOLS_DIR}/fbs_model.py"
  COMMENT "generate_link_schema.py"
  VERBATIM)

# The engine's native node parameters (OD-493), from node_catalog.yaml and
# the checked-in node_parameters.fbs (the generator refuses a stale one).
set(LINK_BEHAVIOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_behavior")
set(LINK_CATALOG_INPUTS
  "${LINK_BEHAVIOR_DIR}/resources/node_catalog.yaml"
  "${LINK_BEHAVIOR_DIR}/manyforge_behavior/catalog.py"
  "${LINK_BEHAVIOR_DIR}/manyforge_behavior/catalog_schema.py"
  "${LINK_BEHAVIOR_DIR}/manyforge_behavior/interrupt_condition.py")
set(LINK_NATIVE_HEADER "${LINK_GENERATED_DIR}/node_parameters_native.generated.hpp")
set(LINK_NATIVE_SOURCE "${LINK_GENERATED_ROOT}/node_parameters_native.generated.cpp")
add_custom_command(
  OUTPUT "${LINK_NATIVE_HEADER}" "${LINK_NATIVE_SOURCE}"
  COMMAND Python3::Interpreter "${LINK_TOOLS_DIR}/generate_node_parameters.py"
          --native-out "${LINK_GENERATED_ROOT}"
  DEPENDS "${LINK_TOOLS_DIR}/generate_node_parameters.py" "${LINK_TOOLS_DIR}/node_parameters_native.py"
          "${LINK_TOOLS_DIR}/fbs_model.py" ${LINK_CATALOG_INPUTS} ${LINK_SCHEMA_FILES}
  COMMENT "generate_node_parameters.py --native-out"
  VERBATIM)

add_custom_target(manyforge_link_schema_generated
  DEPENDS ${LINK_GENERATED_HEADERS} ${LINK_ENCODER_OUTPUTS} "${LINK_NATIVE_HEADER}")

# The Python package (the canonical-JSON view's Pydantic models), for the
# Python processes (Headless, Composer, the model receiver): PYTHONPATH gets
# ${CMAKE_CURRENT_BINARY_DIR}/python. Built with the library.
set(LINK_PYTHON_DIR "${CMAKE_CURRENT_BINARY_DIR}/python")
set(LINK_PYTHON_STAMP "${LINK_PYTHON_DIR}/manyforge_link_schema/__init__.py")
add_custom_command(
  OUTPUT "${LINK_PYTHON_STAMP}"
  COMMAND Python3::Interpreter "${LINK_TOOLS_DIR}/generate_link_bindings.py"
          --python-out "${LINK_PYTHON_DIR}"
  DEPENDS ${LINK_SCHEMA_FILES} "${LINK_TOOLS_DIR}/generate_link_bindings.py"
          "${LINK_TOOLS_DIR}/generate_link_schema.py" "${LINK_TOOLS_DIR}/fbs_model.py"
          "${CMAKE_CURRENT_SOURCE_DIR}/python/manyforge_link_schema/_runtime.py"
  COMMENT "generate_link_bindings.py --python-out"
  VERBATIM)
add_custom_target(manyforge_link_schema_python ALL DEPENDS "${LINK_PYTHON_STAMP}")

# The browser status stream's TypeScript readers (OD-470 (br) 144): flatc
# --ts --gen-all of browser_status.fbs (with p2.fbs and its includes), into
# ${CMAKE_CURRENT_BINARY_DIR}/ts; the Composer frontend build copies that
# folder into frontend/src/generated/fbs (its `flatbuffers` runtime: the
# frontend's own pin).
set(LINK_TS_DIR "${CMAKE_CURRENT_BINARY_DIR}/ts")
set(LINK_TS_STAMP "${LINK_TS_DIR}/.stamp")
add_custom_command(
  OUTPUT "${LINK_TS_STAMP}"
  COMMAND "${CMAKE_COMMAND}" -E rm -rf "${LINK_TS_DIR}"
  COMMAND flatbuffers::flatc --ts --gen-all -I "${LINK_SCHEMA_DIR}" -o "${LINK_TS_DIR}"
          "${LINK_SCHEMA_DIR}/browser_status.fbs"
  COMMAND "${CMAKE_COMMAND}" -E touch "${LINK_TS_STAMP}"
  DEPENDS ${LINK_SCHEMA_FILES} flatbuffers::flatc
  COMMENT "flatc --ts browser_status.fbs"
  VERBATIM)
add_custom_target(manyforge_link_schema_ts ALL DEPENDS "${LINK_TS_STAMP}")

add_library(manyforge_link_schema INTERFACE)
add_library(manyforge::link_schema ALIAS manyforge_link_schema)
add_dependencies(manyforge_link_schema manyforge_link_schema_generated)
target_include_directories(manyforge_link_schema INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${LINK_GENERATED_ROOT}>
  $<BUILD_INTERFACE:${MANYFORGE_FLATBUFFERS_INCLUDE}>)
target_compile_features(manyforge_link_schema INTERFACE cxx_std_20)

# The FlatBuffers object API (owned `<Table>T` types, UnPack/Pack) for the
# Manager only (OD-470 (bd) 96): its P2 state and the P1 read answers it builds
# from that state. Scoped to p2.fbs and p1_reply.fbs; flatc's object API of a
# schema needs the `T` types of every table it reaches, so their include
# closure (p1, l1_values, execution_reply, operation_journal, error_details,
# execution_error_details, execution_command, shared, common)
# is generated too, into a separate folder. The engine, the host and every hot
# path keep the plain library above: verify + zero-copy accessors, no object
# API (R0). A target links manyforge::link_schema_object_api INSTEAD of
# manyforge::link_schema (its include folder comes first, so the readers it
# sees are the object-API ones; the encoders and catalogs are shared).
option(MANYFORGE_LINK_SCHEMA_OBJECT_API
  "Generate the FlatBuffers object API of p2/p1_reply for the Manager" ON)
if(MANYFORGE_LINK_SCHEMA_OBJECT_API)
  set(LINK_OBJECT_API_SCHEMAS
    common execution_error_details shared operation_journal error_details execution_command execution_reply l1_values
    p1 p2 p1_reply)
  set(LINK_OBJECT_API_ROOT "${CMAKE_CURRENT_BINARY_DIR}/generated_object_api")
  set(LINK_OBJECT_API_DIR "${LINK_OBJECT_API_ROOT}/manyforge_link_schema")
  set(LINK_OBJECT_API_HEADERS)
  foreach(schema IN LISTS LINK_OBJECT_API_SCHEMAS)
    set(header "${LINK_OBJECT_API_DIR}/${schema}_generated.h")
    add_custom_command(
      OUTPUT "${header}"
      COMMAND flatbuffers::flatc --cpp --scoped-enums --cpp-std c++17 --gen-mutable --gen-object-api
              --include-prefix manyforge_link_schema
              -I "${LINK_SCHEMA_DIR}" -o "${LINK_OBJECT_API_DIR}"
              "${LINK_SCHEMA_DIR}/${schema}.fbs"
      DEPENDS ${LINK_SCHEMA_FILES} flatbuffers::flatc
      COMMENT "flatc --gen-object-api ${schema}.fbs"
      VERBATIM)
    list(APPEND LINK_OBJECT_API_HEADERS "${header}")
  endforeach()
  add_custom_target(manyforge_link_schema_object_api_readers DEPENDS ${LINK_OBJECT_API_HEADERS})
  add_library(manyforge_link_schema_object_api INTERFACE)
  add_library(manyforge::link_schema_object_api ALIAS manyforge_link_schema_object_api)
  add_dependencies(manyforge_link_schema_object_api manyforge_link_schema_object_api_readers)
  target_include_directories(manyforge_link_schema_object_api BEFORE INTERFACE
    $<BUILD_INTERFACE:${LINK_OBJECT_API_ROOT}>)
  target_link_libraries(manyforge_link_schema_object_api INTERFACE manyforge::link_schema)
endif()

# The production canonical-JSON view (OD-470 (bj) 130, L2 D6): the writer,
# typed table -> today's RFC 8785 bytes, for digests over today's canonical
# form (the host's intent_digest, the engine-owned digests); the reader,
# CanonicalValue -> table, for the typed L2 documents the Manager builds at
# Apply (program, catalog, manifest, prepared_activation receipt); the
# converter (document_converter.hpp, OD-493 G-cat2): every typed L2 document
# and answer through that reader, with typed refusals. Allocates: never on a
# hot path.
set(
  MANYFORGE_CONTENT_IDENTITY_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_content_identity"
  CACHE PATH "Path to the shared ManyForge RFC 8785/content-identity library")
if(NOT TARGET manyforge_content_identity)
  add_subdirectory(
    "${MANYFORGE_CONTENT_IDENTITY_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_content_identity"
    EXCLUDE_FROM_ALL)
endif()
add_library(manyforge_link_schema_canonical STATIC
  src/schema_json.cpp
  src/schema_json_reader.cpp
  src/document_converter.cpp
  "${LINK_GENERATED_ROOT}/link_schema_descriptors.generated.cpp")
add_library(manyforge::link_schema_canonical ALIAS manyforge_link_schema_canonical)
target_link_libraries(manyforge_link_schema_canonical PUBLIC
  manyforge::link_schema manyforge::content_identity)
target_compile_options(manyforge_link_schema_canonical PRIVATE -Wall -Wextra)
set_target_properties(manyforge_link_schema_canonical PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The engine's native node parameters (OD-493): the per-kind structs, the
# readers from the L2 tables, the value-source setters and the
# parameters_digest writer. The engine links it.
add_library(manyforge_link_schema_node_parameters STATIC "${LINK_NATIVE_SOURCE}")
add_library(manyforge::link_schema_node_parameters ALIAS manyforge_link_schema_node_parameters)
add_dependencies(manyforge_link_schema_node_parameters manyforge_link_schema_generated)
target_link_libraries(manyforge_link_schema_node_parameters PUBLIC
  manyforge::link_schema manyforge::content_identity)
target_compile_options(manyforge_link_schema_node_parameters PRIVATE -Wall -Wextra)
set_target_properties(manyforge_link_schema_node_parameters PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(MANYFORGE_LINK_SCHEMA_TESTING_DEFAULT ON)
else()
  set(MANYFORGE_LINK_SCHEMA_TESTING_DEFAULT OFF)
endif()
option(MANYFORGE_LINK_SCHEMA_BUILD_TESTING "Build the link schema tests"
  ${MANYFORGE_LINK_SCHEMA_TESTING_DEFAULT})

if(MANYFORGE_LINK_SCHEMA_BUILD_TESTING)
  enable_testing()
  find_package(GTest REQUIRED)
  include(GoogleTest)

  # The test-only message view (the engine-link frames' JSON mapping) over
  # the production reader and writer above.
  add_library(manyforge_link_schema_json_view STATIC test/json_view.cpp)
  target_include_directories(manyforge_link_schema_json_view PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/test")
  target_link_libraries(manyforge_link_schema_json_view PUBLIC
    manyforge::link_schema_canonical)
  target_compile_options(manyforge_link_schema_json_view PRIVATE -Wall -Wextra)

  set(LINK_FIXTURE_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_program_engine/test/fixtures/real_producers")
  foreach(test IN ITEMS test_link_schema_roundtrip test_link_schema_fixtures
                        test_link_schema_encode test_link_schema_catalog
                        test_link_schema_wire_bytes)
    add_executable(${test} test/${test}.cpp)
    target_link_libraries(${test} PRIVATE manyforge_link_schema_json_view GTest::gtest_main)
    target_compile_options(${test} PRIVATE -Wall -Wextra -Werror)
    target_compile_definitions(${test} PRIVATE
      MANYFORGE_LINK_FIXTURE_DIR="${LINK_FIXTURE_DIR}"
      MANYFORGE_LINK_SCHEMA_DIR="${LINK_SCHEMA_DIR}")
    gtest_discover_tests(${test} PROPERTIES TIMEOUT 120)
  endforeach()
  # The converter (OD-493 G-cat2) over every example Program as the Manager
  # holds it: test/example_programs.py normalizes them with the Program
  # loader (manyforge_behavior) at build time.
  set(LINK_EXAMPLE_PROGRAMS_DIR "${CMAKE_CURRENT_BINARY_DIR}/example_programs")
  set(LINK_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
  file(GLOB LINK_EXAMPLE_PROGRAMS CONFIGURE_DEPENDS
    "${LINK_SOURCE_ROOT}/examples/*.program.yaml"
    "${LINK_SOURCE_ROOT}/examples/*.scenario/program.yaml")
  add_custom_command(
    OUTPUT "${LINK_EXAMPLE_PROGRAMS_DIR}/programs.txt"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/test/example_programs.py"
            --root "${LINK_SOURCE_ROOT}" --out "${LINK_EXAMPLE_PROGRAMS_DIR}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test/example_programs.py" ${LINK_EXAMPLE_PROGRAMS}
            "${LINK_BEHAVIOR_DIR}/resources/node_catalog.yaml"
            "${LINK_BEHAVIOR_DIR}/manyforge_behavior/program.py"
    COMMENT "example_programs.py"
    VERBATIM)
  add_custom_target(manyforge_link_schema_example_programs
    DEPENDS "${LINK_EXAMPLE_PROGRAMS_DIR}/programs.txt")
  add_executable(test_document_converter test/test_document_converter.cpp)
  add_dependencies(test_document_converter manyforge_link_schema_example_programs)
  target_link_libraries(test_document_converter PRIVATE manyforge::link_schema_canonical GTest::gtest_main)
  target_compile_options(test_document_converter PRIVATE -Wall -Wextra -Werror)
  target_compile_definitions(test_document_converter PRIVATE
    MANYFORGE_EXAMPLE_PROGRAMS_DIR="${LINK_EXAMPLE_PROGRAMS_DIR}")
  gtest_discover_tests(test_document_converter PROPERTIES TIMEOUT 120)

  # The native node parameters (OD-493): parameters_digest byte-equal to
  # 0.4.1's on every example Program, every kind's round trip, every path's
  # setter against 0.4.1's Replaced. Vectors from the catalog, the schema
  # and examples/ (tools/node_parameters_vectors.py; LINK_EXAMPLE_PROGRAMS above).
  set(LINK_NODE_VECTORS "${CMAKE_CURRENT_BINARY_DIR}/node_parameter_vectors.json")
  add_custom_command(
    OUTPUT "${LINK_NODE_VECTORS}"
    COMMAND Python3::Interpreter "${LINK_TOOLS_DIR}/node_parameters_vectors.py" --out "${LINK_NODE_VECTORS}"
    DEPENDS "${LINK_TOOLS_DIR}/node_parameters_vectors.py" "${LINK_TOOLS_DIR}/generate_node_parameters.py"
            "${LINK_TOOLS_DIR}/node_parameters_native.py" "${LINK_TOOLS_DIR}/fbs_model.py"
            ${LINK_CATALOG_INPUTS} ${LINK_SCHEMA_FILES} ${LINK_EXAMPLE_PROGRAMS}
    COMMENT "node_parameters_vectors.py"
    VERBATIM)
  add_custom_target(manyforge_link_schema_node_vectors DEPENDS "${LINK_NODE_VECTORS}")
  add_executable(test_node_parameters_native test/test_node_parameters_native.cpp)
  add_dependencies(test_node_parameters_native manyforge_link_schema_node_vectors)
  target_include_directories(test_node_parameters_native PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/test")
  target_link_libraries(test_node_parameters_native PRIVATE
    manyforge_link_schema_node_parameters manyforge::link_schema_canonical GTest::gtest_main)
  target_compile_options(test_node_parameters_native PRIVATE -Wall -Wextra -Werror)
  target_compile_definitions(test_node_parameters_native PRIVATE
    MANYFORGE_NODE_PARAMETER_VECTORS="${LINK_NODE_VECTORS}")
  gtest_discover_tests(test_node_parameters_native PROPERTIES TIMEOUT 300)
  # The checked-in node_parameters.fbs is what the catalog generates (golden).
  add_test(NAME node_parameters_fbs_current
    COMMAND Python3::Interpreter "${LINK_TOOLS_DIR}/generate_node_parameters.py" --check)

  # The link bounds against the transport's (engine_link.hpp).
  target_include_directories(test_link_schema_catalog PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_private_stream/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_core/include")
endif()
