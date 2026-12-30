# `just setup` installs pinned developer tools into .venv (needs uv). Installed ones also work.
export PATH := justfile_directory() / ".venv/bin:" + env("PATH")

[private]
default:
    @just --list

# Install cmake, ninja, clang-format and clang-tidy into .venv
setup:
    uv venv --allow-existing .venv
    uv pip install --python .venv cmake==4.5.2 ninja==1.13.2 clang-format==23.1.8 clang-tidy==23.1.8

# Build and test a preset: default, gcc, clang, clang-libcxx, tsan, asan
test preset="default":
    cmake --workflow --preset {{ preset }}

# Run an example: quickstart, live_edit or udp_source
example name="quickstart" *args: (build "default")
    ./build/default/examples/{{ name }} {{ args }}

# Run FFTs on the GPU (the first build takes about a minute)
example-gpu: (build "gpu")
    ./build/gpu/examples/gpu_fft/gpu_fft

# Measure what the library costs. Takes about 40 s; a filter selects lines.
bench *args: (build "release")
    ./build/release/benchmarks/benchmark {{ args }}

# Format all C++ files
fmt:
    git ls-files -co --exclude-standard '*.hpp' '*.cpp' | xargs clang-format -i

# Check the formatting
fmt-check:
    git ls-files -co --exclude-standard '*.hpp' '*.cpp' | xargs clang-format --dry-run --Werror

# Static analysis of the library, as the examples and the benchmark use it
lint: (build "default")
    $(command -v run-clang-tidy.py run-clang-tidy | head -1) -p build/default -quiet '/(examples|benchmarks)/[^/]+$'

# What CI runs, as far as the local compiler allows
ci: fmt-check (test "default") (test "tsan") (test "asan")

clean:
    rm -rf build

[private]
build preset:
    cmake --preset {{ preset }}
    cmake --build --preset {{ preset }}
