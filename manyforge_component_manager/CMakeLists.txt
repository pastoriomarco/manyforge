cmake_minimum_required(VERSION 3.14)
project(manyforge_component_manager VERSION 0.5.0 LANGUAGES CXX)

cmake_policy(SET CMP0077 NEW)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The link schemas (OD-470 (b)): the host channels' frames (host_management,
# host_liveness). Added before this package's compile options, as
# manyforge_private_stream does (whichever package comes first adds it).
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

find_package(OpenSSL REQUIRED)
find_package(SQLite3 3.37 REQUIRED)

set(
  MANYFORGE_PERSISTENCE_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_persistence"
  CACHE PATH
  "Path to the manyforge_persistence source tree")
if(NOT TARGET manyforge::persistence)
  if(NOT EXISTS
     "${MANYFORGE_PERSISTENCE_SOURCE_DIR}/include/manyforge_persistence/sqlite_read_only_preflight.hpp")
    message(FATAL_ERROR
      "manyforge_component_manager requires the manyforge_persistence "
      "mechanical storage-primitives target")
  endif()
  add_subdirectory(
    "${MANYFORGE_PERSISTENCE_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_persistence"
    EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET manyforge::persistence)
  message(FATAL_ERROR
    "manyforge_component_manager could not resolve manyforge_persistence")
endif()

set(
  MANYFORGE_CORE_INCLUDE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_core/include"
  CACHE PATH
  "Path to the manyforge_core public headers")
if(NOT EXISTS
   "${MANYFORGE_CORE_INCLUDE_DIR}/manyforge_core/ports/iactive_bundle_publication_store.hpp")
  message(FATAL_ERROR
    "manyforge_component_manager requires the manyforge_core publication "
    "port headers")
endif()

set(
  MANYFORGE_DEPLOYMENT_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_deployment"
  CACHE PATH
  "Path to the manyforge_deployment source tree")
if(NOT TARGET manyforge_deployment_admission)
  if(TARGET manyforge_deployment)
    message(FATAL_ERROR
      "manyforge_component_manager found a partial deployment target set "
      "without the focused admission target")
  endif()
  if(NOT EXISTS
     "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/include/manyforge_deployment/canonical_empty_admission.hpp")
    message(FATAL_ERROR
      "manyforge_component_manager requires the manyforge_deployment "
      "canonical-empty admission target")
  endif()
  set(_MANYFORGE_MANAGER_BUILD_TESTING_WAS_DEFINED FALSE)
  if(DEFINED BUILD_TESTING)
    set(_MANYFORGE_MANAGER_BUILD_TESTING_WAS_DEFINED TRUE)
    set(_MANYFORGE_MANAGER_BUILD_TESTING "${BUILD_TESTING}")
  endif()
  # Manager owns its focused tests. The embedded deployment target supplies
  # production admission/generation code without duplicating deployment's
  # independent test suite in this standalone CTest tree.
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_deployment"
    EXCLUDE_FROM_ALL)
  if(_MANYFORGE_MANAGER_BUILD_TESTING_WAS_DEFINED)
    set(BUILD_TESTING "${_MANYFORGE_MANAGER_BUILD_TESTING}")
  else()
    unset(BUILD_TESTING)
  endif()
endif()
if(NOT TARGET manyforge::deployment_admission)
  message(FATAL_ERROR
    "manyforge_component_manager could not resolve the focused "
    "manyforge_deployment admission target")
endif()

set(
  MANYFORGE_SCENE_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../manyforge_scene"
  CACHE PATH
  "Path to the manyforge_scene source tree for the value-only wire codec")
if(NOT TARGET manyforge::scene_value_codec)
  if(NOT EXISTS
     "${MANYFORGE_SCENE_SOURCE_DIR}/include/manyforge_scene/logical_scene_value_codec.hpp")
    message(FATAL_ERROR
      "manyforge_component_manager requires the logical-scene value codec")
  endif()
  set(_MANYFORGE_MANAGER_SCENE_BUILD_TESTING "${BUILD_TESTING}")
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${MANYFORGE_SCENE_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/manyforge_scene"
    EXCLUDE_FROM_ALL)
  set(BUILD_TESTING "${_MANYFORGE_MANAGER_SCENE_BUILD_TESTING}")
  unset(_MANYFORGE_MANAGER_SCENE_BUILD_TESTING)
endif()
if(NOT TARGET manyforge::scene_value_codec)
  message(FATAL_ERROR
    "manyforge_component_manager could not resolve the logical-scene value "
    "codec")
endif()

set(
  MANYFORGE_MANAGER_BOOTSTRAP_JOURNAL_SCHEMA
  "${CMAKE_CURRENT_SOURCE_DIR}/resources/001_manager_bootstrap_journal.sql")
set_property(
  DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${MANYFORGE_MANAGER_BOOTSTRAP_JOURNAL_SCHEMA}")
file(READ
  "${MANYFORGE_MANAGER_BOOTSTRAP_JOURNAL_SCHEMA}"
  MANYFORGE_MANAGER_BOOTSTRAP_JOURNAL_SCHEMA_SQL)
string(
  FIND
  "${MANYFORGE_MANAGER_BOOTSTRAP_JOURNAL_SCHEMA_SQL}"
  ")mf_mbjs\""
  MANYFORGE_MANAGER_BOOTSTRAP_JOURNAL_SCHEMA_DELIMITER_COLLISION)
if(NOT MANYFORGE_MANAGER_BOOTSTRAP_JOURNAL_SCHEMA_DELIMITER_COLLISION
   EQUAL -1)
  message(FATAL_ERROR
    "manager bootstrap-journal schema collides with its generated-header "
    "raw-string delimiter")
endif()
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/embedded_manager_bootstrap_journal_schema.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_manager_bootstrap_journal_schema.hpp"
  @ONLY)

set(
  MANYFORGE_ACTIVE_BUNDLE_PUBLICATION_SCHEMA
  "${CMAKE_CURRENT_SOURCE_DIR}/resources/002_active_bundle_publication_store.sql")
set_property(
  DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${MANYFORGE_ACTIVE_BUNDLE_PUBLICATION_SCHEMA}")
file(READ
  "${MANYFORGE_ACTIVE_BUNDLE_PUBLICATION_SCHEMA}"
  MANYFORGE_ACTIVE_BUNDLE_PUBLICATION_SCHEMA_SQL)
string(
  FIND
  "${MANYFORGE_ACTIVE_BUNDLE_PUBLICATION_SCHEMA_SQL}"
  ")mf_abps\""
  MANYFORGE_ACTIVE_BUNDLE_PUBLICATION_SCHEMA_DELIMITER_COLLISION)
if(NOT MANYFORGE_ACTIVE_BUNDLE_PUBLICATION_SCHEMA_DELIMITER_COLLISION
   EQUAL -1)
  message(FATAL_ERROR
    "active-bundle publication schema collides with its generated-header "
    "raw-string delimiter")
endif()
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/embedded_active_bundle_publication_schema.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_active_bundle_publication_schema.hpp"
  @ONLY)

set(
  MANYFORGE_MANAGER_APPLY_JOURNAL_SCHEMA
  "${CMAKE_CURRENT_SOURCE_DIR}/resources/003_manager_apply_journal.sql")
set_property(
  DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${MANYFORGE_MANAGER_APPLY_JOURNAL_SCHEMA}")
file(READ
  "${MANYFORGE_MANAGER_APPLY_JOURNAL_SCHEMA}"
  MANYFORGE_MANAGER_APPLY_JOURNAL_SCHEMA_SQL)
string(
  FIND
  "${MANYFORGE_MANAGER_APPLY_JOURNAL_SCHEMA_SQL}"
  ")mf_majs\""
  MANYFORGE_MANAGER_APPLY_JOURNAL_SCHEMA_DELIMITER_COLLISION)
if(NOT MANYFORGE_MANAGER_APPLY_JOURNAL_SCHEMA_DELIMITER_COLLISION
   EQUAL -1)
  message(FATAL_ERROR
    "manager Apply-journal schema collides with its generated-header "
    "raw-string delimiter")
endif()
# The 0.4.2 (v25) schema, verbatim: the one-time v25 migration compares a
# store's schema with it before it rewrites the store (OD-518 U).
set(
  MANYFORGE_MANAGER_APPLY_JOURNAL_V25_SCHEMA
  "${CMAKE_CURRENT_SOURCE_DIR}/resources/003_manager_apply_journal_v25.sql")
set_property(
  DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${MANYFORGE_MANAGER_APPLY_JOURNAL_V25_SCHEMA}")
file(READ
  "${MANYFORGE_MANAGER_APPLY_JOURNAL_V25_SCHEMA}"
  MANYFORGE_MANAGER_APPLY_JOURNAL_V25_SCHEMA_SQL)
string(
  FIND
  "${MANYFORGE_MANAGER_APPLY_JOURNAL_V25_SCHEMA_SQL}"
  ")mf_majs\""
  MANYFORGE_MANAGER_APPLY_JOURNAL_V25_SCHEMA_DELIMITER_COLLISION)
if(NOT MANYFORGE_MANAGER_APPLY_JOURNAL_V25_SCHEMA_DELIMITER_COLLISION
   EQUAL -1)
  message(FATAL_ERROR
    "manager Apply-journal v25 schema collides with its generated-header "
    "raw-string delimiter")
endif()
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/embedded_manager_apply_journal_schema.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_manager_apply_journal_schema.hpp"
  @ONLY)

add_library(manyforge_component_manager
  src/active_bundle_publication_store.cpp
  src/apply_completion.cpp
  src/canonical_empty_bootstrap_coordinator.cpp
  src/durable_store_set.cpp
  src/kernel_apply_fence_rpc_internal.cpp
  src/kernel_cell_admission_rpc_internal.cpp
  src/manager_apply_fence_coordinator.cpp
  src/manager_apply_fence_release_coordinator.cpp
  src/manager_apply_journal.cpp
  src/manager_apply_journal_v25_internal.cpp
  src/manager_liveness_rpc_internal.cpp
  src/manager_named_apply_coordinator.cpp
  src/manager_active_runtime_coordinator.cpp
  src/manager_planned_maintenance_coordinator.cpp
  src/manager_runtime_convergence_coordinator.cpp
  src/manager_selected_bundle_transition_coordinator.cpp
  src/manager_selected_runtime_composition_coordinator.cpp
  src/native_projection_rpc_internal.cpp
  src/native_projection_transition_internal.cpp
  src/manager_bootstrap_journal.cpp
  src/execution_host_unit_admission.cpp
  src/retained_execution_host_unit_adapter.cpp
  src/runtime_convergence.cpp
  src/runtime_observation.cpp
  src/selected_bundle_transition.cpp
  src/selected_runtime_composition_rpc_internal.cpp
  src/site_settings.cpp
  src/sqlite_store_startup_internal.cpp
  src/manager_state_marker_internal.cpp
)
add_library(
  manyforge::component_manager ALIAS manyforge_component_manager)
target_include_directories(manyforge_component_manager PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${MANYFORGE_CORE_INCLUDE_DIR}>
  $<INSTALL_INTERFACE:include>
)
target_include_directories(manyforge_component_manager PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(manyforge_component_manager PRIVATE
  OpenSSL::Crypto
  SQLite::SQLite3
  manyforge::deployment_admission
  manyforge::persistence
  manyforge::scene_value_codec
  # The typed error's canonical JSON (ReadExecutionError).
  manyforge::link_schema_canonical
)
target_link_libraries(manyforge_component_manager PUBLIC
  manyforge::deployment_verification_core
  # Its public headers carry the one typed error (core::ErrorDTO, the
  # generated object API, OD-516 (3.2)).
  manyforge_core
  # Its internal headers include the generated readers (host channels); the
  # object-API readers' folder comes first.
  manyforge::link_schema_object_api)
get_target_property(
  MANYFORGE_COMPONENT_MANAGER_DIRECT_LINKS
  manyforge_component_manager
  LINK_LIBRARIES)
if(NOT "manyforge::deployment_admission" IN_LIST
       MANYFORGE_COMPONENT_MANAGER_DIRECT_LINKS)
  message(FATAL_ERROR
    "manyforge_component_manager lost its focused admission dependency")
endif()
if(NOT "manyforge::deployment_verification_core" IN_LIST
       MANYFORGE_COMPONENT_MANAGER_DIRECT_LINKS)
  message(FATAL_ERROR
    "manyforge_component_manager lost its read-neutral Apply-scope "
    "derivation dependency")
endif()
if(NOT "manyforge::persistence" IN_LIST
       MANYFORGE_COMPONENT_MANAGER_DIRECT_LINKS)
  message(FATAL_ERROR
    "manyforge_component_manager lost its mechanical persistence dependency")
endif()
if("manyforge::deployment" IN_LIST MANYFORGE_COMPONENT_MANAGER_DIRECT_LINKS OR
   "manyforge_deployment" IN_LIST MANYFORGE_COMPONENT_MANAGER_DIRECT_LINKS)
  message(FATAL_ERROR
    "manyforge_component_manager must not directly link the full deployment "
    "compiler target")
endif()
set_target_properties(
  manyforge_component_manager PROPERTIES POSITION_INDEPENDENT_CODE ON)

option(BUILD_TESTING "Build unit tests" ON)
if(BUILD_TESTING)
  enable_testing()
  find_package(GTest REQUIRED)
  include(GoogleTest)
  set(MANYFORGE_GTEST_TIMEOUT_SECONDS "60" CACHE STRING
      "Per-test timeout for manyforge_component_manager gtest cases")

  set(
    MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT
    "${CMAKE_CURRENT_BINARY_DIR}/canonical-empty-test-package")
  set(
    MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_MARKER
    "${MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT}/canonical-empty-admission.json")
  add_custom_command(
    OUTPUT "${MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_MARKER}"
    COMMAND
      "${CMAKE_COMMAND}" -E remove_directory
      "${MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT}"
    COMMAND
      "${CMAKE_COMMAND}" -E make_directory
      "${MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT}"
    COMMAND
      "$<TARGET_FILE:manyforge_generate_canonical_empty_package>"
      --output-root
      "${MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT}"
    DEPENDS manyforge_generate_canonical_empty_package
    VERBATIM)
  add_custom_target(
    manyforge_manager_test_canonical_empty_package
    DEPENDS "${MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_MARKER}")

  add_executable(test_site_settings test/test_site_settings.cpp)
  target_link_libraries(test_site_settings PRIVATE
    manyforge_component_manager GTest::gtest_main)
  gtest_discover_tests(test_site_settings
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_runtime_observation
    test/test_runtime_observation.cpp)
  target_compile_definitions(test_runtime_observation PRIVATE
    MANYFORGE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
  target_link_libraries(test_runtime_observation PRIVATE
    manyforge_component_manager GTest::gtest_main)
  gtest_discover_tests(test_runtime_observation
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_sqlite_store_startup_internal
    test/test_sqlite_store_startup_internal.cpp)
  target_include_directories(test_sqlite_store_startup_internal PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(test_sqlite_store_startup_internal PRIVATE
    manyforge_component_manager GTest::gtest_main)
  gtest_discover_tests(test_sqlite_store_startup_internal
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_manager_bootstrap_journal
    test/test_manager_bootstrap_journal.cpp)
  add_dependencies(
    test_manager_bootstrap_journal
    manyforge_manager_test_canonical_empty_package)
  target_compile_definitions(test_manager_bootstrap_journal PRIVATE
    MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT="${MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT}")
  target_link_libraries(test_manager_bootstrap_journal PRIVATE
    manyforge_component_manager
    manyforge::deployment_admission
    manyforge::persistence
    GTest::gtest_main
    SQLite::SQLite3)
  set(
    MANYFORGE_MANAGER_ADMISSION_LINK_MAP
    "${CMAKE_CURRENT_BINARY_DIR}/test_manager_bootstrap_journal.map")
  target_link_options(test_manager_bootstrap_journal PRIVATE
    "-Wl,-Map,${MANYFORGE_MANAGER_ADMISSION_LINK_MAP}")
  gtest_discover_tests(test_manager_bootstrap_journal
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  add_test(
    NAME ManagerAdmissionLinkBoundary
    COMMAND
      "${CMAKE_COMMAND}"
      "-DMANYFORGE_LINK_MAP=${MANYFORGE_MANAGER_ADMISSION_LINK_MAP}"
      "-DMANYFORGE_BINARY=$<TARGET_FILE:test_manager_bootstrap_journal>"
      "-DMANYFORGE_NM=${CMAKE_NM}"
      -P
      "${CMAKE_CURRENT_SOURCE_DIR}/test/verify_admission_link_boundary.cmake")

  add_executable(test_active_bundle_publication_store
    test/test_active_bundle_publication_store.cpp)
  target_link_libraries(test_active_bundle_publication_store PRIVATE
    manyforge_component_manager manyforge::persistence GTest::gtest_main)
  # The receipt-bound test publishes past the 4096-receipt limit and writes
  # every receipt to the file.
  gtest_discover_tests(test_active_bundle_publication_store
    PROPERTIES TIMEOUT 300)

  add_executable(test_manager_apply_journal
    test/test_manager_apply_journal.cpp)
  target_link_libraries(test_manager_apply_journal PRIVATE
    manyforge_component_manager
    manyforge::persistence
    GTest::gtest_main
    SQLite::SQLite3)
  gtest_discover_tests(test_manager_apply_journal
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_manager_apply_journal_v25
    test/test_manager_apply_journal_v25.cpp)
  target_include_directories(test_manager_apply_journal_v25 PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_compile_definitions(test_manager_apply_journal_v25 PRIVATE
    MANYFORGE_MANAGER_APPLY_JOURNAL_V25_STORE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/manager_apply_journal_v25_store.sql")
  target_link_libraries(test_manager_apply_journal_v25 PRIVATE
    manyforge_component_manager
    GTest::gtest_main
    SQLite::SQLite3)
  gtest_discover_tests(test_manager_apply_journal_v25
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_manager_apply_fence_coordinator
    test/test_manager_apply_fence_coordinator.cpp)
  target_include_directories(test_manager_apply_fence_coordinator PRIVATE
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/src"
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/test")
  target_link_libraries(test_manager_apply_fence_coordinator PRIVATE
    manyforge_component_manager
    manyforge::deployment
    GTest::gtest_main)
  gtest_discover_tests(test_manager_apply_fence_coordinator
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_manager_planned_maintenance_coordinator
    test/test_manager_planned_maintenance_coordinator.cpp)
  target_link_libraries(test_manager_planned_maintenance_coordinator PRIVATE
    manyforge_component_manager
    manyforge::deployment_verification_core
    GTest::gtest_main)
  gtest_discover_tests(test_manager_planned_maintenance_coordinator
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_manager_runtime_convergence_coordinator
    test/test_manager_runtime_convergence_coordinator.cpp)
  target_include_directories(test_manager_runtime_convergence_coordinator PRIVATE
    "${MANYFORGE_CORE_INCLUDE_DIR}/../test_support/include")
  # The native-host continuity regression uses a real retained Lite6 product.
  # Prepare its model through the same importer as Deployment/RoboPlan tests.
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  get_filename_component(_MANYFORGE_MANAGER_DEPLOYMENT_ROOT
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}" REALPATH)
  get_filename_component(_MANYFORGE_MANAGER_WORKSPACE_ROOT
    "${_MANYFORGE_MANAGER_DEPLOYMENT_ROOT}/.." REALPATH)
  set(_MANYFORGE_MANAGER_LITE6_SOURCE
    "${_MANYFORGE_MANAGER_WORKSPACE_ROOT}/manyforge_example_models/models/lite6_lite_gripper")
  set(_MANYFORGE_MANAGER_LITE6_FIXTURE
    "${CMAKE_CURRENT_BINARY_DIR}/generated/lite6_lite_gripper_structural")
  set(_MANYFORGE_MANAGER_MODEL_PREPARER
    "${_MANYFORGE_MANAGER_DEPLOYMENT_ROOT}/tools/prepare_structural_model.py")
  file(GLOB_RECURSE _MANYFORGE_MANAGER_LITE6_RESOURCES
    CONFIGURE_DEPENDS LIST_DIRECTORIES false
    "${_MANYFORGE_MANAGER_LITE6_SOURCE}/meshes/*")
  file(MAKE_DIRECTORY "${_MANYFORGE_MANAGER_LITE6_FIXTURE}")
  execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${_MANYFORGE_MANAGER_MODEL_PREPARER}"
      --urdf "${_MANYFORGE_MANAGER_LITE6_SOURCE}/lite6_lite_gripper.urdf"
      --srdf "${_MANYFORGE_MANAGER_LITE6_SOURCE}/lite6_lite_gripper.srdf"
      --model-asset-id lite6_lite_gripper
      --accepted-package-uri-prefix "package://manyforge_example_models/models/lite6_lite_gripper/"
      --resource-root "${_MANYFORGE_MANAGER_LITE6_SOURCE}"
      --output-directory "${_MANYFORGE_MANAGER_LITE6_FIXTURE}"
    RESULT_VARIABLE _MANYFORGE_MANAGER_MODEL_PREPARATION_RESULT
    OUTPUT_VARIABLE _MANYFORGE_MANAGER_MODEL_PREPARATION_OUTPUT
    ERROR_VARIABLE _MANYFORGE_MANAGER_MODEL_PREPARATION_ERROR)
  if(NOT _MANYFORGE_MANAGER_MODEL_PREPARATION_RESULT EQUAL 0)
    message(FATAL_ERROR
      "Manager native-host fixture preparation failed:\n"
      "${_MANYFORGE_MANAGER_MODEL_PREPARATION_OUTPUT}${_MANYFORGE_MANAGER_MODEL_PREPARATION_ERROR}")
  endif()
  # The Lite gripper as its own tool component, prepared beside the Lite6
  # root (gripper_only_retention_fixture.hpp names it by that sibling rule).
  set(_MANYFORGE_MANAGER_LITE_GRIPPER_SOURCE
    "${_MANYFORGE_MANAGER_WORKSPACE_ROOT}/manyforge_example_models/models/lite_gripper")
  set(_MANYFORGE_MANAGER_LITE_GRIPPER_FIXTURE
    "${CMAKE_CURRENT_BINARY_DIR}/generated/lite_gripper_structural")
  file(MAKE_DIRECTORY "${_MANYFORGE_MANAGER_LITE_GRIPPER_FIXTURE}")
  execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${_MANYFORGE_MANAGER_MODEL_PREPARER}"
      --urdf "${_MANYFORGE_MANAGER_LITE_GRIPPER_SOURCE}/lite_gripper.urdf"
      --srdf "${_MANYFORGE_MANAGER_LITE_GRIPPER_SOURCE}/lite_gripper.srdf"
      --model-asset-id lite_gripper
      --accepted-package-uri-prefix "package://manyforge_example_models/models/lite6_lite_gripper/"
      --resource-root "${_MANYFORGE_MANAGER_LITE6_SOURCE}"
      --output-directory "${_MANYFORGE_MANAGER_LITE_GRIPPER_FIXTURE}"
    RESULT_VARIABLE _MANYFORGE_MANAGER_MODEL_PREPARATION_RESULT
    OUTPUT_VARIABLE _MANYFORGE_MANAGER_MODEL_PREPARATION_OUTPUT
    ERROR_VARIABLE _MANYFORGE_MANAGER_MODEL_PREPARATION_ERROR)
  if(NOT _MANYFORGE_MANAGER_MODEL_PREPARATION_RESULT EQUAL 0)
    message(FATAL_ERROR
      "Manager Lite gripper fixture preparation failed:\n"
      "${_MANYFORGE_MANAGER_MODEL_PREPARATION_OUTPUT}${_MANYFORGE_MANAGER_MODEL_PREPARATION_ERROR}")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${_MANYFORGE_MANAGER_MODEL_PREPARER}"
    "${_MANYFORGE_MANAGER_WORKSPACE_ROOT}/manyforge_behavior/manyforge_behavior/model_source_preparation.py"
    "${_MANYFORGE_MANAGER_LITE6_SOURCE}/lite6_lite_gripper.urdf"
    "${_MANYFORGE_MANAGER_LITE6_SOURCE}/lite6_lite_gripper.srdf"
    "${_MANYFORGE_MANAGER_LITE_GRIPPER_SOURCE}/lite_gripper.urdf"
    "${_MANYFORGE_MANAGER_LITE_GRIPPER_SOURCE}/lite_gripper.srdf"
    "${_MANYFORGE_MANAGER_DEPLOYMENT_ROOT}/resources/maintained/model_assets/lite_gripper.model_asset.json"
    ${_MANYFORGE_MANAGER_LITE6_RESOURCES})
  target_compile_definitions(test_manager_runtime_convergence_coordinator PRIVATE
    MANYFORGE_LITE6_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_MANAGER_LITE6_FIXTURE}"
    MANYFORGE_LITE6_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_MANAGER_LITE6_SOURCE}")
  target_include_directories(
    test_manager_runtime_convergence_coordinator PRIVATE
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/src"
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/test")
  target_link_libraries(test_manager_runtime_convergence_coordinator PRIVATE
    manyforge_component_manager
    manyforge::deployment
    manyforge_deployment_canonical_package_generator
    manyforge::scene
    manyforge::scene_value_codec
    GTest::gtest_main)
  # The real failure/restart test owns the concrete journals. Standalone
  # Manager embeds pure Core; composed graphs can reuse its existing adapters.
  foreach(_manager_test_journal IN ITEMS sqlite_operation_journal)
    if(TARGET manyforge_core_${_manager_test_journal})
      target_link_libraries(test_manager_runtime_convergence_coordinator PRIVATE
        manyforge_core_${_manager_test_journal})
    else()
      target_sources(test_manager_runtime_convergence_coordinator PRIVATE
        "${MANYFORGE_CORE_INCLUDE_DIR}/../src/${_manager_test_journal}.cpp")
    endif()
  endforeach()
  target_link_libraries(test_manager_runtime_convergence_coordinator PRIVATE
    manyforge::persistence SQLite::SQLite3)
  gtest_discover_tests(test_manager_runtime_convergence_coordinator
    DISCOVERY_TIMEOUT 60
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
  # The read-only native-plan join uses the same sealed products as the
  # existing named coordinator tests, with no additional fixture generator.
  target_compile_definitions(test_manager_apply_journal PRIVATE
    MANYFORGE_MANAGER_APPLY_JOURNAL_V25_STORE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/manager_apply_journal_v25_store.sql"
    MANYFORGE_LITE6_STRUCTURAL_FIXTURE_ROOT="${_MANYFORGE_MANAGER_LITE6_FIXTURE}"
    MANYFORGE_LITE6_STRUCTURAL_SOURCE_ROOT="${_MANYFORGE_MANAGER_LITE6_SOURCE}")
  target_include_directories(test_manager_apply_journal PRIVATE
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/src"
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/test")
  target_link_libraries(test_manager_apply_journal PRIVATE
    manyforge_deployment_canonical_package_generator)


  add_executable(test_selected_runtime_composition_rpc_internal
    test/test_selected_runtime_composition_rpc_internal.cpp)
  target_include_directories(
    test_selected_runtime_composition_rpc_internal PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(test_selected_runtime_composition_rpc_internal PRIVATE
    manyforge_component_manager
    GTest::gtest_main)
  gtest_discover_tests(test_selected_runtime_composition_rpc_internal
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_manager_liveness_rpc_internal
    test/test_manager_liveness_rpc_internal.cpp)
  target_include_directories(
    test_manager_liveness_rpc_internal PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(test_manager_liveness_rpc_internal PRIVATE
    manyforge_component_manager
    manyforge::content_identity
    GTest::gtest_main)
  gtest_discover_tests(test_manager_liveness_rpc_internal
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_kernel_cell_admission_rpc_internal
    test/test_kernel_cell_admission_rpc_internal.cpp)
  target_include_directories(
    test_kernel_cell_admission_rpc_internal PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(test_kernel_cell_admission_rpc_internal PRIVATE
    manyforge_component_manager
    GTest::gtest_main)
  gtest_discover_tests(test_kernel_cell_admission_rpc_internal
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_kernel_apply_fence_rpc_internal
    test/test_kernel_apply_fence_rpc_internal.cpp)
  target_include_directories(
    test_kernel_apply_fence_rpc_internal PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${MANYFORGE_DEPLOYMENT_SOURCE_DIR}/include")
  target_link_libraries(test_kernel_apply_fence_rpc_internal PRIVATE
    manyforge_component_manager
    GTest::gtest_main)
  gtest_discover_tests(test_kernel_apply_fence_rpc_internal
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_native_projection_transition_internal
    test/test_native_projection_transition_internal.cpp)
  target_include_directories(
    test_native_projection_transition_internal PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(test_native_projection_transition_internal PRIVATE
    manyforge_component_manager
    GTest::gtest_main)
  gtest_discover_tests(test_native_projection_transition_internal
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_manager_active_runtime_coordinator
    test/test_manager_active_runtime_coordinator.cpp)
  target_link_libraries(test_manager_active_runtime_coordinator PRIVATE
    manyforge_component_manager
    manyforge::deployment_verification_core
    GTest::gtest_main)
  gtest_discover_tests(test_manager_active_runtime_coordinator
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_canonical_empty_bootstrap_coordinator
    test/test_canonical_empty_bootstrap_coordinator.cpp)
  add_dependencies(
    test_canonical_empty_bootstrap_coordinator
    manyforge_manager_test_canonical_empty_package)
  target_compile_definitions(
    test_canonical_empty_bootstrap_coordinator PRIVATE
    MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT="${MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT}")
  target_link_libraries(
    test_canonical_empty_bootstrap_coordinator PRIVATE
    manyforge_component_manager
    manyforge::deployment_admission
    GTest::gtest_main)
  gtest_discover_tests(test_canonical_empty_bootstrap_coordinator
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})

  add_executable(test_canonical_empty_bootstrap_advance
    test/test_canonical_empty_bootstrap_advance.cpp)
  add_dependencies(
    test_canonical_empty_bootstrap_advance
    manyforge_manager_test_canonical_empty_package)
  target_compile_definitions(
    test_canonical_empty_bootstrap_advance PRIVATE
    MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT="${MANYFORGE_MANAGER_TEST_CANONICAL_EMPTY_PACKAGE_ROOT}")
  target_link_libraries(
    test_canonical_empty_bootstrap_advance PRIVATE
    manyforge_component_manager
    manyforge::deployment_admission
    OpenSSL::Crypto
    GTest::gtest_main)
  gtest_discover_tests(test_canonical_empty_bootstrap_advance
    PROPERTIES TIMEOUT ${MANYFORGE_GTEST_TIMEOUT_SECONDS})
endif()
