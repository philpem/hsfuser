# One entry point for both HSF engine generations.
#
# The vendor-object preparation in build.sh is intentionally kept in a small
# shell driver: it has to inspect and rewrite old ELF symbol tables.  Make
# owns the public build graph and output names, so both wrappers can be built
# without one overwriting the other.

SHELL := /bin/bash

BUILD_DIR ?= build
LEGACY_BIN ?= $(BUILD_DIR)/hsfuser-legacy
NEWER_BIN ?= $(BUILD_DIR)/hsfuser-newer

.PHONY: all legacy newer newer-test check clean

all: legacy newer

legacy:
	HSF_OUTPUT="$(LEGACY_BIN)" ./build.sh

newer:
	HSF_BLOB=newer HSF_OUTPUT="$(NEWER_BIN)" ./build.sh

newer-test: newer
	HSF_NEWER_BIN="$(NEWER_BIN)" ./test-newer.sh --gdb

check: all
	./build/t_resample
	./build/t_dmframe
	./build/t_g711

clean:
	rm -rf "$(BUILD_DIR)"
