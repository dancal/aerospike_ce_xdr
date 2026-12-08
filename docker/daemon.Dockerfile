# aerospike-ce-xdr - CE XDR daemon (C++17; OpenSSL for TLS, zstd for compression)
FROM ubuntu:24.04 AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends g++ make libssl-dev libzstd-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY VERSION /VERSION
COPY daemon/Makefile ./
COPY daemon/src ./src
RUN make -j"$(nproc)" VERSION="$(cat /VERSION)" && strip build/aerospike-ce-xdr

FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends libssl3t64 libzstd1 && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/build/aerospike-ce-xdr /usr/bin/aerospike-ce-xdr
EXPOSE 3100
ENTRYPOINT ["/usr/bin/aerospike-ce-xdr", "--config", "/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf"]
