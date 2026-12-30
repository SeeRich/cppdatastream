include(Dependencies.cmake)

add_library(gpu_fft_vulkan STATIC gpu_fft.cpp)
target_link_libraries(gpu_fft_vulkan PRIVATE cppdatastream_dev vkfft_vulkan)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # False alarms from the optimizer within VkFFT, where SYSTEM does not silence them.
  target_compile_options(gpu_fft_vulkan PRIVATE -Wno-maybe-uninitialized -Wno-dangling-pointer)
endif()

add_executable(gpu_fft main.cpp)
target_link_libraries(gpu_fft PRIVATE cppdatastream_dev gpu_fft_vulkan)
add_test(NAME example-gpu_fft COMMAND gpu_fft)
