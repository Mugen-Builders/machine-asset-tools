################################
# builder
ARG IMAGE_NAME=riscv64/ubuntu
ARG IMAGE_TAG=noble-20260113
ARG APT_UPDATE_SNAPSHOT=20260623T000000Z
ARG MACHINE_GUEST_TOOLS_VERSION=0.18.0
ARG MACHINE_ASSET_TOOLS_VERSION=0.1.0-alpha.9
ARG MACHINE_ASSET_TOOLS_TAR=https://github.com/Mugen-Builders/machine-asset-tools/releases/download/v${MACHINE_ASSET_TOOLS_VERSION}/machine-asset-tools_glibc_riscv64_v${MACHINE_ASSET_TOOLS_VERSION}.tar.gz
ARG MACHINE_ASSET_TOOLS_DEV_TAR=https://github.com/Mugen-Builders/machine-asset-tools/releases/download/v${MACHINE_ASSET_TOOLS_VERSION}/machine-asset-tools_glibc_riscv64_dev_v${MACHINE_ASSET_TOOLS_VERSION}.tar.gz
ARG WALLET_APP_CONFIG=config.h

### Base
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

ARG MACHINE_ASSET_TOOLS_TAR
ADD ${MACHINE_ASSET_TOOLS_TAR} /
RUN <<EOF
set -e
tarfilename=$(basename ${MACHINE_ASSET_TOOLS_TAR})
echo $tarfilename
if [ -f "/$tarfilename" ]; then
    tar -xzf /$tarfilename -C /
    rm /$tarfilename
fi
EOF

### Builder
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

ARG MACHINE_ASSET_TOOLS_DEV_TAR
ADD ${MACHINE_ASSET_TOOLS_DEV_TAR} /
RUN <<EOF
set -e
tarfilename=$(basename ${MACHINE_ASSET_TOOLS_DEV_TAR})
echo $tarfilename
if [ -f "/$tarfilename" ]; then
    tar -xzf /$tarfilename -C /
    rm /$tarfilename
fi
EOF


WORKDIR /opt/build/app

COPY app.cpp .
COPY Makefile .

ARG WALLET_APP_CONFIG
COPY ${WALLET_APP_CONFIG} config.h

RUN make

### App
FROM --platform=linux/riscv64 scratch AS app

COPY --from=builder /opt/build/app/build/* /
