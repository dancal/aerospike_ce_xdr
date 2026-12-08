# Tool chain for daemon development builds: unit tests, sanitizer builds and
# the sanitizer test-bed overrides (tests/san/*.yml run the daemons in it).
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends g++ make libssl-dev libzstd-dev && rm -rf /var/lib/apt/lists/*
