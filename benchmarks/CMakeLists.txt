add_executable(benchmark benchmark.cpp)
target_link_libraries(benchmark PRIVATE cppdatastream_dev)
add_test(NAME benchmark-smoke COMMAND benchmark --quick)
