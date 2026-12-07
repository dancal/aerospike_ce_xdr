FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends libssl3 zlib1g ca-certificates procps \
    && rm -rf /var/lib/apt/lists/* \
    && mkdir -p /opt/aerospike/work/usr/udf/lua /opt/aerospike/work/smd /var/log/aerospike /etc/aerospike
COPY build/asd /usr/bin/asd
EXPOSE 3000
ENTRYPOINT ["/usr/bin/asd", "--foreground", "--config-file", "/etc/aerospike/aerospike.conf"]
