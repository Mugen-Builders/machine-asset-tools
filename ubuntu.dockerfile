################################
# builder
ARG IMAGE_NAME=riscv64/ubuntu
ARG IMAGE_TAG=noble-20260113
ARG APT_UPDATE_SNAPSHOT=20260623T000000Z
ARG MACHINE_GUEST_TOOLS_VERSION=0.18.0
ARG NLOHMANN_JSON_VERSION=3.12.0
ARG NLOHMANN_JSON_SHA=aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63

FROM --platform=linux/riscv64 ${IMAGE_NAME}:${IMAGE_TAG} AS base

ARG APT_UPDATE_SNAPSHOT
RUN <<EOF
set -eu
apt-get update
apt-get install -y --no-install-recommends ca-certificates
apt-get update --snapshot=${APT_UPDATE_SNAPSHOT}
EOF

# Install busybox
RUN DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    busybox-static=1:1.36.1-6ubuntu3.1

# Install guest tools
ARG MACHINE_GUEST_TOOLS_VERSION
ADD https://github.com/cartesi/machine-guest-tools/releases/download/v${MACHINE_GUEST_TOOLS_VERSION}/machine-guest-tools_riscv64.deb /tmp/
RUN apt-get install -y --no-install-recommends /tmp/machine-guest-tools_riscv64.deb
RUN rm /tmp/machine-guest-tools_riscv64.deb

# Install guest tools
# RUN apt-get update && apt-get install -y ca-certificates
# ADD --chmod=644 https://cartesi.github.io/linux-packages/apt/keys/cartesi-deb-key.gpg.bin /etc/apt/trusted.gpg.d/cartesi-deb-key.gpg
# ADD --chmod=644 https://cartesi.github.io/linux-packages/apt/stable/sources.list /etc/apt/sources.list.d/cartesi-deb-apt.list
# RUN apt-get update && apt-get install -y cartesi-machine-guest-tools=${MACHINE_GUEST_TOOLS_VERSION}
# RUN apt-get update --snapshot=${APT_UPDATE_SNAPSHOT}

FROM base AS builder

# Install wget
RUN DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    wget

# Install dev packages
RUN DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    g++-14 build-essential \
    clang-tidy clang-format

RUN <<EOF
set -e
apt-get remove -y g++-13
update-alternatives --install /usr/bin/g++ g++ /usr/bin/g++-14 100
update-alternatives --config g++
EOF

ARG NLOHMANN_JSON_VERSION
ARG NLOHMANN_JSON_SHA
RUN <<EOF
set -e
mkdir -p /usr/include/nlohmann
wget https://github.com/nlohmann/json/releases/download/v${NLOHMANN_JSON_VERSION}/json.hpp -O /usr/include/nlohmann/json.hpp
echo "${NLOHMANN_JSON_SHA} /usr/include/nlohmann/json.hpp" | sha256sum -c --quiet
EOF
