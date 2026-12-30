# Everything to develop the library, with the latest compilers. Use it through `just docker-run`.
# Images, sources and tools are pinned. Clang and Debian packages get their bug fixes.
FROM rust:1.101.0-slim@sha256:80ef3a39857119e38e07dec5b547e64e0834a0454a94786fd3b4addf82d18f97 AS rust

FROM gcc:16.2.0-trixie@sha256:5738433af0b366a8cd0108c4e009c92c252d10c1123ac5383fd63133a670d1cf AS gcc

# Built from source, because the packages lag behind.
FROM gcc AS cppcheck
ADD --checksum=sha256:ea25fe22db2b8570f8a08b38ffd1d669ef08428a84e64a22089e5a9c5a1d17b6 \
    https://github.com/danmar/cppcheck/archive/refs/tags/2.23.0.tar.gz /cppcheck.tar.gz
RUN mkdir /build && tar xf /cppcheck.tar.gz -C /build --strip-components=1 \
    && make -C /build -j"$(nproc)" install DESTDIR=/install PREFIX=/usr/local FILESDIR=/usr/local/share/cppcheck \
        MATCHCOMPILER=yes CXXOPTS=-O2

FROM gcc
ARG CLANG=23
ADD --checksum=sha256:8b2a587ffd672c4687e7581dad4b2f6c1bb2ad6b480cd9771ba2ff48e0b8c75d --chmod=644 \
    https://apt.llvm.org/llvm-snapshot.gpg.key /etc/apt/keyrings/llvm.asc
RUN echo "deb [signed-by=/etc/apt/keyrings/llvm.asc] https://apt.llvm.org/trixie/ llvm-toolchain-trixie-$CLANG main" \
        > /etc/apt/sources.list.d/llvm.list \
    && apt-get update \
    && apt-get install -y --no-install-recommends \
        clang-$CLANG llvm-$CLANG libc++-$CLANG-dev libc++abi-$CLANG-dev \
        python3-venv libvulkan1 mesa-vulkan-drivers \
    && rm -rf /var/lib/apt/lists/* \
    && for tool in clang clang++ llvm-symbolizer; do ln -s $tool-$CLANG /usr/bin/$tool; done

COPY --from=cppcheck /install/usr/local /usr/local
COPY tools/requirements.txt /opt/requirements.txt
RUN python3 -m venv /opt/tools && /opt/tools/bin/pip install --no-cache-dir -r /opt/requirements.txt
COPY --from=rust /usr/local/rustup /usr/local/rustup
COPY --from=rust /usr/local/cargo/bin /usr/local/cargo/bin

# The calling user has no home in the container. Cargo's downloads are kept in the build directory.
ENV PATH=/opt/tools/bin:/usr/local/cargo/bin:$PATH \
    RUSTUP_HOME=/usr/local/rustup \
    CARGO_HOME=/src/build/cargo \
    HOME=/tmp
WORKDIR /src
