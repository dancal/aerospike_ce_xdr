# Packaging builder: one image per target distro (see build_packages.sh).
ARG BASE=ubuntu:24.04
FROM ${BASE}
ARG FAMILY=deb
RUN if [ "$FAMILY" = deb ]; then \
      apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        libssl-dev zlib1g-dev autoconf automake cmake dpkg-dev fakeroot g++ git libtool make \
        pkg-config libcurl4-openssl-dev libldap2-dev libzstd-dev ca-certificates python3 binutils xz-utils \
      && rm -rf /var/lib/apt/lists/*; \
    else \
      dnf install -y openssl-devel zlib-devel autoconf automake make cmake gcc gcc-c++ git \
        libtool glibc-devel rpm-build libcurl-devel openldap-devel libzstd-devel python3 binutils \
        diffutils findutils which procps-ng \
      && dnf clean all; \
    fi
WORKDIR /build
