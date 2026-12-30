# What a user of the library writes. CI points it at the checkout:
#   cmake -S tests/consumer -B build/consumer -DFETCHCONTENT_SOURCE_DIR_CPPDATASTREAM=$PWD
cmake_minimum_required(VERSION 3.25)
project(consumer LANGUAGES CXX)

include(FetchContent)
FetchContent_Declare(cppdatastream
  GIT_REPOSITORY https://github.com/SeeRich/cppdatastream.git
  GIT_TAG v0.3.1)
FetchContent_MakeAvailable(cppdatastream)

add_executable(consumer main.cpp other.cpp)
target_link_libraries(consumer PRIVATE cppdatastream::cppdatastream)
