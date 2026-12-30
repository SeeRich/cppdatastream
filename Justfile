# The tools can come from three places: a container (`just docker-build`, then for example
# `just docker-run just test`), .venv (`just setup`), or the system.
export PATH := justfile_directory() / ".venv/bin:" + env("PATH")

[private]
default:
    @just --list

# Build a container image with the latest compilers and tools
docker-build:
    docker build -t cppdatastream-dev -f docker/Dockerfile .

# Without the seccomp profile, because ThreadSanitizer has to turn off address randomization.
#
# Run a command in the container, or a shell. It keeps its builds in build/docker.
docker-run *command="bash":
    @mkdir -p build/docker
    @docker run --rm --init $([ -t 0 ] && echo -it) --security-opt seccomp=unconfined \
        --user "$(id -u):$(id -g)" -v "$PWD:/src" -v "$PWD/build/docker:/src/build" \
        cppdatastream-dev {{ command }}

# Without the container: install the tools except cppcheck into .venv (needs uv)
setup:
    uv venv --allow-existing .venv
    uv pip install --python .venv -r tools/requirements.txt

# Build and test a preset: default, gcc, clang, clang-libcxx, tsan, asan
test preset="default":
    cmake --workflow --preset {{ preset }}

# Run an example: quickstart, live_edit or udp_source
example name="quickstart" *args: (build "default")
    ./build/default/examples/{{ name }} {{ args }}

# Run FFTs on the GPU (needs cargo; the first build takes a minute or two)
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

# Static analysis with clang-tidy and cppcheck
lint: (build "default")
    $(command -v run-clang-tidy.py run-clang-tidy | head -1) -p build/default -quiet '/(examples|benchmarks)/[^/]+$'
    cppcheck --project=build/default/compile_commands.json --file-filter="$PWD/examples/*" \
        --file-filter="$PWD/benchmarks/*" --file-filter="$PWD/tests/*" --suppressions-list=.cppcheck \
        --enable=warning,performance,portability --check-level=exhaustive --error-exitcode=1 --quiet

# What CI runs, as far as the local compiler allows
ci: fmt-check (test "default") (test "tsan") (test "asan")

clean:
    rm -rf build

[private]
build preset:
    cmake --preset {{ preset }}
    cmake --build --preset {{ preset }}
