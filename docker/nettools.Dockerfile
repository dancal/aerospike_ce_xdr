# Fault injection helper - run with --cap-add NET_ADMIN --network container:<node>
# so rules only affect that node's network namespace.
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends iptables iproute2 \
    && rm -rf /var/lib/apt/lists/*
