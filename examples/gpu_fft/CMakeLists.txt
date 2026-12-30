# The FFT is a Rust crate, see fft/Cargo.toml. Corrosion builds it with cargo, in the versions that
# fft/Cargo.lock pins, and generates a C++ header for it. The first build takes a minute or two.
include(FetchContent)
FetchContent_Declare(Corrosion
  URL https://github.com/corrosion-rs/corrosion/archive/refs/tags/v0.6.1.tar.gz
  URL_HASH SHA256=e9e95b1ee2bad52681f347993fb1a5af5cce458c5ce8a2636c9e476e4babf8e3
  SYSTEM)
FetchContent_MakeAvailable(Corrosion)
corrosion_import_crate(MANIFEST_PATH fft/Cargo.toml PROFILE release LOCKED)
corrosion_add_cxxbridge(fft_bridge CRATE fft FILES lib.rs)

add_executable(gpu_fft main.cpp)
target_link_libraries(gpu_fft PRIVATE cppdatastream_dev fft_bridge)
add_test(NAME example-gpu_fft COMMAND gpu_fft)
