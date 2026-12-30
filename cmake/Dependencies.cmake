# What the tests and examples need. Users of the library need none of this.
#
# Pinned by hash. To use installed packages instead: -DFETCHCONTENT_TRY_FIND_PACKAGE_MODE=ALWAYS
include(FetchContent)

if(CPPDATASTREAM_BUILD_TESTS)
  FetchContent_Declare(Catch2
    URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.16.1.tar.gz
    URL_HASH SHA256=d16bd1b8b2364918bd472cb216394acb93bde6784890df0d91bccfb3f28d777d
    SYSTEM EXCLUDE_FROM_ALL)
  FetchContent_MakeAvailable(Catch2)
endif()

if(CPPDATASTREAM_BUILD_EXAMPLES)
  # Standalone Asio: the same library as Boost.Asio in a 3 MB download. It has no CMakeLists.txt, so
  # MakeAvailable only fetches it.
  FetchContent_Declare(asio
    URL https://github.com/chriskohlhoff/asio/archive/refs/tags/asio-1-40-0.tar.gz
    URL_HASH SHA256=804a4650416f63be74d429ce1ce72d39df9409ed8af4ab23346193561ff5bb97)
  FetchContent_MakeAvailable(asio)
  add_library(cppdatastream_asio INTERFACE)
  target_include_directories(cppdatastream_asio SYSTEM INTERFACE ${asio_SOURCE_DIR}/include)
  target_compile_definitions(cppdatastream_asio INTERFACE ASIO_STANDALONE ASIO_NO_DEPRECATED)
  target_link_libraries(cppdatastream_asio INTERFACE Threads::Threads)
endif()
