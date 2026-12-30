# What the GPU example needs, built from source. That takes about a minute, which is why the example
# is not built by default. No Vulkan SDK is required: volk loads libvulkan at run time.
include(FetchContent)
enable_language(C)

FetchContent_Declare(vulkan_headers
  URL      https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-1.4.370.0.tar.gz
  URL_HASH SHA256=e5c30210ffe513138552c12f5e3cc98224c9982df6ed93a4b7c76e7a8524ac1e
  SYSTEM)
FetchContent_Declare(volk
  URL      https://github.com/zeux/volk/archive/refs/tags/vulkan-sdk-1.4.370.0.tar.gz
  URL_HASH SHA256=95a1baa6c87a59da748f16a8aa96e44e6b2a5ae37d5e4969d6a00f39a0024292
  SYSTEM)
FetchContent_Declare(glslang
  URL      https://github.com/KhronosGroup/glslang/archive/refs/tags/16.7.0.tar.gz
  URL_HASH SHA256=68b6beb0d4575fdac61b0530a46a427993543124f751fd08954048b4bf6ec04e
  SYSTEM)
# VkFFT is header-only. Its CMakeLists.txt builds a test suite and insists on an
# installed Vulkan SDK, so point SOURCE_SUBDIR at a directory without one.
FetchContent_Declare(vkfft
  URL      https://github.com/DTolm/VkFFT/archive/refs/tags/v1.3.4.tar.gz
  URL_HASH SHA256=b61055393adb3adc79009fe12401cbfbbdfba584e665e9c35fcbf4b32fb31f30
  SOURCE_SUBDIR vkFFT
  SYSTEM)

# glslang: library only. ENABLE_OPT needs SPIRV-Tools and is not needed here.
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(vulkan_headers volk glslang vkfft)
target_link_libraries(volk PUBLIC Vulkan::Headers)

add_library(vkfft_vulkan INTERFACE)
target_include_directories(vkfft_vulkan SYSTEM INTERFACE
  ${vkfft_SOURCE_DIR}/vkFFT
  ${glslang_SOURCE_DIR}/glslang/Include) # VkFFT includes "glslang_c_interface.h"
target_compile_definitions(vkfft_vulkan INTERFACE VKFFT_BACKEND=0 VK_NO_PROTOTYPES)
target_link_libraries(vkfft_vulkan INTERFACE volk::volk glslang::glslang)
