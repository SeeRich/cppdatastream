add_executable(quickstart quickstart.cpp)
target_link_libraries(quickstart PRIVATE cppdatastream_dev)
add_test(NAME example-quickstart COMMAND quickstart)

add_executable(live_edit live_edit.cpp)
target_link_libraries(live_edit PRIVATE cppdatastream_dev)
add_test(NAME example-live_edit COMMAND live_edit --demo)

add_executable(udp_source udp_source.cpp)
target_link_libraries(udp_source PRIVATE cppdatastream_dev cppdatastream_asio)
add_test(NAME example-udp_source COMMAND udp_source)
