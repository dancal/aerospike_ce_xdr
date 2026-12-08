# aerospike-ce-xdr daemon.
#
#   make                 build/aerospike-ce-xdr
#   make WERROR=1        ... warnings are errors (verify.sh)
#   make SAN=asan        build-asan/aerospike-ce-xdr  (ASan + UBSan + LSan)
#   make SAN=tsan        build-tsan/aerospike-ce-xdr  (ThreadSanitizer)
#   make check           unit tests + codec fuzzer under ASan/UBSan (build-check/)
#                        FUZZ_ROUNDS=20000 FUZZ_SEED=12345 CONFIGS="<files that must load>"
CXX ?= g++

BUILD := build
ifeq ($(SAN),asan)
BUILD := build-asan
SANFLAGS := -fsanitize=address,undefined -fno-sanitize-recover=undefined
else ifeq ($(SAN),tsan)
BUILD := build-tsan
SANFLAGS := -fsanitize=thread
else ifneq ($(SAN),)
$(error SAN is asan or tsan)
endif

ifneq ($(SAN),)
CXXFLAGS ?= -O1 -g -fno-omit-frame-pointer
CXXFLAGS += $(SANFLAGS)
LDFLAGS += $(SANFLAGS)
else
CXXFLAGS ?= -O2 -g
endif

WARN := -Wall -Wextra -Wno-unused-parameter
ifeq ($(WERROR),1)
WARN += -Werror
endif

CXXFLAGS += -std=c++17 $(WARN) -pthread
LDFLAGS += -pthread
LDLIBS += -lssl -lcrypto -lzstd

# Release version: the top-level VERSION file (override: make VERSION=x.y.z).
VERSION ?= $(shell cat ../VERSION 2>/dev/null || echo dev)
CXXFLAGS += -DCE_XDR_VERSION='"$(VERSION)"'

SRCS := $(wildcard src/*.cc)
HDRS := $(wildcard src/*.h)
OBJS := $(SRCS:src/%.cc=$(BUILD)/%.o)

all: $(BUILD)/aerospike-ce-xdr

$(BUILD)/aerospike-ce-xdr: $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: src/%.cc $(HDRS) $(BUILD)/.version
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# Rebuild when the version changes.
$(BUILD)/.version: FORCE
	@mkdir -p $(BUILD)
	@echo '$(VERSION)' | cmp -s - $@ || echo '$(VERSION)' > $@

# --- unit tests (tests/*.cc), always with ASan + UBSan + LSan -----------------
CHECK := build-check
CHECK_FLAGS := -std=c++17 -O1 -g -fno-omit-frame-pointer $(WARN) -pthread -Isrc \
	-fsanitize=address,undefined -fno-sanitize-recover=undefined -DCE_XDR_VERSION='"check"'
CHECK_OBJS := $(patsubst src/%.cc,$(CHECK)/%.o,$(filter-out src/main.cc,$(SRCS)))
TESTS := $(patsubst tests/%.cc,%,$(wildcard tests/*.cc))
FUZZ_ROUNDS ?= 20000
FUZZ_SEED ?= 12345
CONFIGS ?=

$(CHECK)/%.o: src/%.cc $(HDRS)
	@mkdir -p $(CHECK)
	$(CXX) $(CHECK_FLAGS) -c -o $@ $<

$(CHECK)/%: tests/%.cc $(CHECK_OBJS) $(HDRS)
	$(CXX) $(CHECK_FLAGS) -o $@ $< $(CHECK_OBJS) $(LDLIBS)

check: $(TESTS:%=$(CHECK)/%)
	@set -e; export ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1:detect_stack_use_after_return=1 UBSAN_OPTIONS=print_stacktrace=1; \
	for t in $(TESTS); do \
		case $$t in codec_fuzz) args="$(FUZZ_ROUNDS) $(FUZZ_SEED)" ;; config_test) args="$(CONFIGS)" ;; *) args= ;; esac; \
		echo "== $$t $$args"; ./$(CHECK)/$$t $$args; \
	done; echo "== unit tests passed: $(TESTS)"

clean:
	rm -rf build build-asan build-tsan build-check

.PHONY: all check clean FORCE
.SECONDARY: $(CHECK_OBJS)
