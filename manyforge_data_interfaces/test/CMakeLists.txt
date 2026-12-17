# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
# Repository-only tests. The ROS package can be built by external adapters in isolation.
cmake_minimum_required(VERSION 3.14)
project(manyforge_data_description_test LANGUAGES CXX)
enable_testing()
find_package(GTest REQUIRED)
include(GoogleTest)
add_subdirectory(../../manyforge_content_identity content_identity)
add_executable(test_description test_description.cpp)
target_compile_features(test_description PRIVATE cxx_std_20)
target_include_directories(test_description PRIVATE ../include)
target_link_libraries(test_description PRIVATE manyforge::content_identity GTest::gtest_main)
gtest_discover_tests(test_description)
