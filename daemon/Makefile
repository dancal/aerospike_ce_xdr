CXX ?= g++
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wno-unused-parameter -pthread
LDFLAGS += -pthread
LDLIBS += -lssl -lcrypto -lzstd

# Release version: the top-level VERSION file (override: make VERSION=x.y.z).
VERSION ?= $(shell cat ../VERSION 2>/dev/null || echo dev)
CXXFLAGS += -DCE_XDR_VERSION='"$(VERSION)"'

SRCS := $(wildcard src/*.cc)
OBJS := $(SRCS:src/%.cc=build/%.o)

all: build/aerospike-ce-xdr

build/aerospike-ce-xdr: $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $^ $(LDLIBS)

build/%.o: src/%.cc $(wildcard src/*.h) build/.version
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# Rebuild when the version changes.
build/.version: FORCE
	@mkdir -p build
	@echo '$(VERSION)' | cmp -s - $@ || echo '$(VERSION)' > $@

clean:
	rm -rf build

.PHONY: all clean FORCE
