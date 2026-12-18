# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
#
# Flip check and pose score (OD-469 P2-3): own CUDA z-buffer renderer and
# depth/mask comparison, linked by the sequencer. Built only in the Isaac ROS
# perception image (CUDA toolkit present). No nvdiffrast, no OpenGL/EGL.
cmake_minimum_required(VERSION 3.18)

if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    # Orin (sm_87) and Thor (sm_110, plus its PTX for later Jetson GPUs).
    set(CMAKE_CUDA_ARCHITECTURES "87-real;110")
  else()
    set(CMAKE_CUDA_ARCHITECTURES "75-real;86-real;89-real;120")
  endif()
endif()
enable_language(CUDA)
find_package(CUDAToolkit REQUIRED)

add_library(manyforge_flip_check SHARED
  src/flip_check.cpp
  src/flip_check_kernels.cu
  src/obj_mesh.cpp)
target_compile_features(manyforge_flip_check PUBLIC cxx_std_17)
set_target_properties(manyforge_flip_check PROPERTIES CUDA_STANDARD 17)
target_include_directories(manyforge_flip_check PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(manyforge_flip_check PUBLIC CUDA::cudart)
target_compile_options(manyforge_flip_check PRIVATE
  $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>
  $<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=-Wall,-Wextra>)

# C entry points for the offline tuning tool (ctypes); not on the execution path.
add_library(manyforge_flip_check_c SHARED src/flip_check_c.cpp)
target_link_libraries(manyforge_flip_check_c PRIVATE manyforge_flip_check)
target_compile_options(manyforge_flip_check_c PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING)
  find_package(ament_cmake_gtest REQUIRED)
  # Host only: score formula, transforms, OBJ reading.
  ament_add_gtest(test_flip_check_math test/test_flip_check_math.cpp)
  target_link_libraries(test_flip_check_math manyforge_flip_check)
  # Needs a CUDA device (perception container with the NVIDIA runtime).
  ament_add_gtest(test_flip_check test/test_flip_check.cpp)
  target_include_directories(test_flip_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/test)
  target_link_libraries(test_flip_check manyforge_flip_check)
endif()

install(TARGETS manyforge_flip_check manyforge_flip_check_c
  ARCHIVE DESTINATION lib LIBRARY DESTINATION lib RUNTIME DESTINATION bin)
install(DIRECTORY include/ DESTINATION include)
install(PROGRAMS tools/flip_check_tune.py DESTINATION share/${PROJECT_NAME}/tools)
