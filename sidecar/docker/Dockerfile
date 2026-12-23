# Builds the console tool for Linux (glibc 2.35: Ubuntu 22.04, Debian 12
# and later) and cross-compiles the Windows app. Used by sidecar/build-remote.sh.
FROM ubuntu:22.04
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates curl git build-essential cmake nasm python3 file \
      gcc-aarch64-linux-gnu g++-aarch64-linux-gnu \
      g++-mingw-w64-x86-64-posix nsis \
 && rm -rf /var/lib/apt/lists/*
ENV RUSTUP_HOME=/opt/rustup CARGO_HOME=/opt/cargo PATH=/opt/cargo/bin:$PATH
RUN curl -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal \
      -t x86_64-unknown-linux-gnu -t aarch64-unknown-linux-gnu -t x86_64-pc-windows-gnu
ENV CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER=aarch64-linux-gnu-gcc \
    CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=x86_64-w64-mingw32-gcc-posix \
    CC_x86_64_pc_windows_gnu=x86_64-w64-mingw32-gcc-posix \
    CXX_x86_64_pc_windows_gnu=x86_64-w64-mingw32-g++-posix
