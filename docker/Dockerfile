# Everything it takes to develop the library: both compilers with their sanitizers, libc++, the tools, and
# for the GPU example Rust and a Vulkan driver that runs on the CPU. Use it through `just docker-run`.
#
# The images and tools are pinned. The Ubuntu packages get their security updates, unless you ask for the
# state of one day, which takes long to download: --build-arg SNAPSHOT=20261230T000000Z
FROM rust:1.101.0-slim@sha256:80ef3a39857119e38e07dec5b547e64e0834a0454a94786fd3b4addf82d18f97 AS rust

FROM ubuntu:26.04@sha256:a8417def3fc37c2d8cf513fe69ef871d415a45a27847779fae461c5047710edd
ARG SNAPSHOT=
# The certificates come first, because the server with the snapshots needs them.
RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates \
    && apt-get update ${SNAPSHOT:+--snapshot $SNAPSHOT} \
    && apt-get install -y --no-install-recommends ${SNAPSHOT:+--snapshot $SNAPSHOT} \
        g++-15 clang-21 llvm-21 libc++-21-dev libc++abi-21-dev git python3-venv \
        libvulkan1 mesa-vulkan-drivers \
    && rm -rf /var/lib/apt/lists/* \
    && for tool in gcc-15 g++-15 clang-21 clang++-21; do ln -s $tool /usr/bin/${tool%-*}; done \
    && ln -s g++ /usr/bin/c++ && ln -s gcc /usr/bin/cc \
    && ln -s llvm-symbolizer-21 /usr/bin/llvm-symbolizer

COPY tools/requirements.txt /opt/requirements.txt
RUN python3 -m venv /opt/tools && /opt/tools/bin/pip install --no-cache-dir -r /opt/requirements.txt

COPY --from=rust /usr/local/rustup /usr/local/rustup
COPY --from=rust /usr/local/cargo/bin /usr/local/cargo/bin
# The container runs as the calling user, who has no home in it. What cargo downloads is kept in the build
# directory.
ENV PATH=/opt/tools/bin:/usr/local/cargo/bin:$PATH \
    RUSTUP_HOME=/usr/local/rustup \
    CARGO_HOME=/src/build/cargo \
    HOME=/tmp
WORKDIR /src
