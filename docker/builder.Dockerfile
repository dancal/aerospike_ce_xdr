FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      libssl-dev zlib1g-dev autoconf automake cmake dpkg-dev fakeroot g++ git \
      libtool make pkg-config libcurl4-openssl-dev libldap2-dev libgtest-dev \
      ca-certificates python3 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
