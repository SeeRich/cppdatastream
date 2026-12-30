add_executable(cppdatastream_tests test_block.cpp test_edits.cpp test_pipeline.cpp test_process.cpp)
target_link_libraries(cppdatastream_tests PRIVATE cppdatastream_dev Catch2::Catch2WithMain)

# The example at the top of the README.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ../README.md)
file(READ ../README.md readme)
string(FIND "${readme}" "```cpp\n" start)
math(EXPR start "${start} + 7")
string(SUBSTRING "${readme}" ${start} -1 readme)
string(FIND "${readme}" "```" length)
string(SUBSTRING "${readme}" 0 ${length} readme)
file(CONFIGURE OUTPUT readme.cpp CONTENT "${readme}" @ONLY)
add_executable(readme_example ${CMAKE_CURRENT_BINARY_DIR}/readme.cpp)
target_link_libraries(readme_example PRIVATE cppdatastream_dev)
add_test(NAME readme-example COMMAND readme_example)
set_tests_properties(readme-example PROPERTIES PASS_REGULAR_EXPRESSION "819200")

include(Catch)
catch_discover_tests(cppdatastream_tests DISCOVERY_MODE PRE_TEST)
