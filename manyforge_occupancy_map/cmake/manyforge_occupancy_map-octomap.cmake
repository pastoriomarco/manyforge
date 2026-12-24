# Resolve the same OctoMap ABI as Coal.
function(_manyforge_occupancy_map_find_octomap)
  execute_process(
    COMMAND python3 -c
      "from importlib.metadata import distribution; print(distribution('cmeel-octomap').locate_file('cmeel.prefix').resolve())"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE prefix
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT result STREQUAL "0" OR
     NOT EXISTS "${prefix}/share/octomap/octomap-config.cmake")
    message(FATAL_ERROR
      "manyforge_occupancy_map requires cmeel-octomap in the python3 environment")
  endif()

  set(octomap_DIR "${prefix}/share/octomap")
  find_package(octomap 1.10 REQUIRED CONFIG
    PATHS "${prefix}" NO_DEFAULT_PATH)
  set(Qhull_DIR "${prefix}/lib/cmake/Qhull")
  find_package(Qhull 8.0.2 REQUIRED CONFIG
    PATHS "${prefix}" NO_DEFAULT_PATH)

  # A config loaded earlier in this scope may already have supplied these
  # targets from another prefix. Both libraries must match Coal's stack.
  foreach(target IN ITEMS octomap octomath Qhull::qhull_r)
    get_target_property(configurations "${target}" IMPORTED_CONFIGURATIONS)
    if(NOT configurations)
      message(FATAL_ERROR "${target} is missing the cmeel imported configurations")
    endif()
    foreach(configuration IN LISTS configurations)
      get_target_property(location "${target}" "IMPORTED_LOCATION_${configuration}")
      get_filename_component(actual_dir "${location}" DIRECTORY)
      get_filename_component(actual_dir "${actual_dir}" REALPATH)
      get_filename_component(expected_dir "${prefix}/lib" REALPATH)
      if(NOT actual_dir STREQUAL expected_dir)
        message(FATAL_ERROR "${target} resolves to ${location}, outside the pinned cmeel installation")
      endif()
    endforeach()
  endforeach()

  list(PREPEND CMAKE_PREFIX_PATH "${prefix}")
  set(coal_DIR "${prefix}/lib/cmake/coal")
  set(BOOST_ROOT "${prefix}")
  find_package(coal 3.0.3 REQUIRED CONFIG
    PATHS "${prefix}" NO_DEFAULT_PATH)
endfunction()

_manyforge_occupancy_map_find_octomap()
