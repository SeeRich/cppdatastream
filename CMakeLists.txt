cmake_minimum_required(VERSION 3.25)
file(STRINGS include/cppdatastream/cppdatastream.hpp version REGEX "^#define CPPDATASTREAM_VERSION ")
string(REGEX MATCH "[0-9.]+" version "${version}")
project(cppdatastream VERSION ${version} LANGUAGES CXX)

# The library: headers only, no dependencies besides threads.
find_package(Threads REQUIRED)
add_library(cppdatastream INTERFACE)
add_library(cppdatastream::cppdatastream ALIAS cppdatastream)
target_include_directories(cppdatastream INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_features(cppdatastream INTERFACE cxx_std_20)
target_link_libraries(cppdatastream INTERFACE Threads::Threads)

# Everything below is for developing the library itself.
option(CPPDATASTREAM_BUILD_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
option(CPPDATASTREAM_BUILD_EXAMPLES "Build the examples and the benchmark" ${PROJECT_IS_TOP_LEVEL})
option(CPPDATASTREAM_BUILD_GPU_EXAMPLE "Build the GPU example, which downloads more dependencies" OFF)
option(CPPDATASTREAM_WERROR "Treat warnings as errors" OFF)
set(CPPDATASTREAM_SANITIZE "" CACHE STRING "Sanitizers to build with, for example thread or address,undefined")

if(NOT (CPPDATASTREAM_BUILD_TESTS OR CPPDATASTREAM_BUILD_EXAMPLES OR CPPDATASTREAM_BUILD_GPU_EXAMPLE))
  return()
endif()

set(CMAKE_CXX_EXTENSIONS OFF)
if(CPPDATASTREAM_SANITIZE)  # before the dependencies, so that they are instrumented too
  add_compile_options(-fsanitize=${CPPDATASTREAM_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${CPPDATASTREAM_SANITIZE})
endif()

include(cmake/Dependencies.cmake)

add_library(cppdatastream_dev INTERFACE)
target_link_libraries(cppdatastream_dev INTERFACE cppdatastream::cppdatastream)
if(MSVC)
  target_compile_options(cppdatastream_dev INTERFACE /W4 /permissive- $<$<BOOL:${CPPDATASTREAM_WERROR}>:/WX>)
else()
  target_compile_options(cppdatastream_dev INTERFACE
    -Wall -Wextra -Wpedantic -Wshadow -Wconversion $<$<BOOL:${CPPDATASTREAM_WERROR}>:-Werror>)
endif()

enable_testing()
if(CPPDATASTREAM_BUILD_TESTS)
  add_subdirectory(tests)
endif()
if(CPPDATASTREAM_BUILD_EXAMPLES)
  add_subdirectory(examples)
  add_subdirectory(benchmarks)
endif()
if(CPPDATASTREAM_BUILD_GPU_EXAMPLE)
  add_subdirectory(examples/gpu_fft)
endif()
