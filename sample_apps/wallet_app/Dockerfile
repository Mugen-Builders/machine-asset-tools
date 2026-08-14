################################
# builder
ARG IMAGE_NAME=riscv64/alpine
ARG IMAGE_TAG=3.22.3
ARG MACHINE_GUEST_TOOLS_VERSION=0.18.0-r1
ARG MACHINE_ASSET_TOOLS_VERSION=0.1.0-alpha.9
ARG MACHINE_ASSET_TOOLS_TAR=https://github.com/Mugen-Builders/machine-asset-tools/releases/download/v${MACHINE_ASSET_TOOLS_VERSION}/machine-asset-tools_musl_riscv64_v${MACHINE_ASSET_TOOLS_VERSION}.tar.gz
ARG MACHINE_ASSET_TOOLS_DEV_TAR=https://github.com/Mugen-Builders/machine-asset-tools/releases/download/v${MACHINE_ASSET_TOOLS_VERSION}/machine-asset-tools_musl_riscv64_dev_v${MACHINE_ASSET_TOOLS_VERSION}.tar.gz
ARG WALLET_APP_CONFIG=config.h

### Base
FROM --platform=linux/riscv64 ${IMAGE_NAME}:${IMAGE_TAG} AS base

# Install guest tools
ARG MACHINE_GUEST_TOOLS_VERSION
ADD --chmod=644 https://cartesi.github.io/linux-packages/apk/keys/cartesi-apk-key.rsa.pub /etc/apk/keys/cartesi-apk-key.rsa.pub
RUN echo "https://cartesi.github.io/linux-packages/apk/stable" >> /etc/apk/repositories
RUN apk update && apk add cartesi-machine-guest-tools=${MACHINE_GUEST_TOOLS_VERSION}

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

# Install build essential and libcmt
ARG MACHINE_GUEST_TOOLS_VERSION
RUN apk add \
    alpine-sdk=1.1-r0 \
    clang=20.1.8-r0 \
    clang-dev=20.1.8-r0 \
    cartesi-machine-guest-libcmt-dev=${MACHINE_GUEST_TOOLS_VERSION}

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
