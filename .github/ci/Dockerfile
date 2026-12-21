# Pre-baked CI image for jacl_impl (jacl_impl#320).
# Contains the pinned C/LLVM-18/mold/cargo-nextest toolchain so CI jobs skip per-run apt-get.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates curl git build-essential gcc libffi-dev pkg-config \
      clang-18 llvm-18-dev libclang-18-dev mold lld nodejs npm \
      unzip python3 xz-utils \
    && rm -rf /var/lib/apt/lists/*

# Install rustup (no default toolchain; jobs pin exact toolchain via dtolnay/rust-toolchain).
ENV RUSTUP_HOME=/usr/local/rustup \
    CARGO_HOME=/usr/local/cargo \
    PATH="/usr/local/cargo/bin:/usr/lib/llvm-18/bin:${PATH}"
RUN curl -LsSf https://sh.rustup.rs | sh -s -- -y --default-toolchain none --profile minimal

# Install cargo-nextest (pinned version matching temen).
ARG NEXTEST_VER=0.9.144
RUN curl -LsSf "https://get.nexte.st/${NEXTEST_VER}/linux" | tar -xz -C /usr/local/bin
