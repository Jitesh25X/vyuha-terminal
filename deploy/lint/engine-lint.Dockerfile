# syntax=docker/dockerfile:1.7
# Linux engine lint (`make lint-engine-linux`): CI's compiler, libstdc++ and clang-tidy, for the findings
# macOS can't see (libc++, Apple Clang). Toolchain only: the sources are mounted and the vcpkg packages are
# built at run time into named volumes (see the Makefile). Build context: repo root.
# Same base digest as deploy/staging/engine.Dockerfile. Change both and TECH_STACK.md §6 together.
FROM ubuntu:24.04@sha256:fe81560990fae86dc4743202b2cb4d3df98d0bcf949173cecef15ce1127ef852
# VCPKG_FORCE_SYSTEM_BINARIES: vcpkg requires it on arm64 Linux (it uses the apt cmake and ninja).
ENV DEBIAN_FRONTEND=noninteractive VYUHA_TOOLS_DIR=/opt/vyuha-tools VCPKG_ROOT=/opt/vyuha-tools/vcpkg \
    VCPKG_DISABLE_METRICS=1 VCPKG_FORCE_SYSTEM_BINARIES=1
# What GitHub's runners already have and bootstrap.sh therefore doesn't install, plus the build tools some
# vcpkg ports need (libpq, openssl).
RUN apt-get update && apt-get install -y --no-install-recommends \
      git curl ca-certificates jq make python3 perl autoconf automake autoconf-archive libtool bison flex \
      linux-libc-dev \
    && rm -rf /var/lib/apt/lists/*
# The same script CI runs, so the apt packages and the vcpkg baseline cannot drift. `py` adds the Python 3.13
# that the nanobind bindings need (Ubuntu 24.04 ships 3.12).
WORKDIR /opt/bootstrap
COPY scripts/bootstrap.sh scripts/bootstrap.sh
COPY engine/vcpkg.json engine/vcpkg.json
RUN scripts/bootstrap.sh cpp && scripts/bootstrap.sh py \
    && ln -s "$("$VYUHA_TOOLS_DIR/bin/uv" python find 3.13)" /usr/local/bin/python3.13 \
    && rm -rf /var/lib/apt/lists/* "$VCPKG_ROOT/downloads" /root/.cache/uv \
    && git config --system --add safe.directory /work
WORKDIR /work
