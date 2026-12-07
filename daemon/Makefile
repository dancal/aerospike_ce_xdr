CXX ?= g++
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wno-unused-parameter -pthread
LDFLAGS += -pthread

SRCS := $(wildcard src/*.cc)
OBJS := $(SRCS:src/%.cc=build/%.o)

all: build/aerospike-ce-xdr

build/aerospike-ce-xdr: $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $^

build/%.o: src/%.cc $(wildcard src/*.h)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

clean:
	rm -rf build

.PHONY: all clean
