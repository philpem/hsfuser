# Build and test entry point for both HSF engine generations.
#
# The newer wrapper and its integration test live here as ordinary make
# targets. The legacy vendor build remains in build.sh because its per-module
# nm/objcopy symbol-privatisation loop is a shell/ELF transformation rather
# than a useful graph of C compilation rules.

SHELL := /bin/bash
.ONESHELL:

TOP := $(CURDIR)
BUILD_DIR ?= build
LEGACY_BIN ?= $(BUILD_DIR)/hsfuser-legacy
NEWER_BIN ?= $(BUILD_DIR)/hsfuser-newer
NEWER_OBJ ?= $(BUILD_DIR)/obj-newer
NEWER_BLOB := $(TOP)/third_party/hsfmodem/hsfengine-i386.O
NEWER_LINK_BLOB := $(NEWER_OBJ)/hsfengine-i386.o
NEWER_CFLAGS := -m32 -g -O1 -fno-strict-aliasing -Wall -Wextra \
                -Wno-unused-parameter -I$(TOP)/src \
                -I$(TOP)/third_party/hsfmodem/include
NEWER_SRCS := src/newer_mode.c src/newer_services.c src/hwloop.c \
              src/link.c src/resample.c src/dmframe.c src/modemlink.c \
              src/hwloop.h src/link.h src/modemlink.h src/newer_abi.h \
              src/dmframe.h src/resample.h \
              third_party/hsfmodem/include/comtypes.h \
              third_party/hsfmodem/include/comctrl_ex.h
NEWER_OBJS := $(patsubst src/%.c,$(NEWER_OBJ)/%.o,$(filter %.c,$(NEWER_SRCS)))

NEWER_RUNNER ?= direct
NEWER_TIMEOUT ?= $(if $(HSF_NEWER_TIMEOUT),$(HSF_NEWER_TIMEOUT),180)
NEWER_LOGDIR ?= $(if $(HSF_NEWER_LOGDIR),$(HSF_NEWER_LOGDIR),)

.PHONY: all legacy newer test-newer newer-test check clean

all: legacy newer

legacy:
	HSF_OUTPUT="$(LEGACY_BIN)" ./build.sh

newer: $(NEWER_BIN)

$(NEWER_OBJ):
	mkdir -p "$@"

$(NEWER_OBJ)/%.o: $(TOP)/src/%.c | $(NEWER_OBJ)
	$(CC) $(NEWER_CFLAGS) -c "$<" -o "$@"

$(NEWER_LINK_BLOB): $(NEWER_BLOB) | $(NEWER_OBJ)
	cp "$<" "$@"
	objcopy --rename-section .ctors=.hsf_ctors \
	        --rename-section .rel.ctors=.rel.hsf_ctors "$@"

$(NEWER_BIN): $(NEWER_OBJS) $(NEWER_LINK_BLOB) Makefile
	mkdir -p "$(dir $@)"
	$(CC) -m32 -g -no-pie -o "$@" \
		$(NEWER_OBJ)/newer_mode.o $(NEWER_OBJ)/newer_services.o \
		$(NEWER_OBJ)/hwloop.o $(NEWER_OBJ)/link.o \
		$(NEWER_OBJ)/resample.o $(NEWER_OBJ)/dmframe.o \
		$(NEWER_OBJ)/modemlink.o $(NEWER_LINK_BLOB) -lpthread -lm

test-newer: newer
	set -euo pipefail
	stamp="$$(date -u +%Y%m%dT%H%M%SZ)"
	if [[ -n "$(NEWER_LOGDIR)" ]]; then
		logdir="$(NEWER_LOGDIR)"
	else
		logdir="$(BUILD_DIR)/test-results/newer-$$stamp"
	fi
	mkdir -p "$$logdir"
	build_log="$$logdir/build.log"
	run_log="$$logdir/run.log"
	report="$$logdir/report.txt"
	{
		echo "hsfuser newer-blob test"
		echo "started: $$(date -u --iso-8601=seconds)"
		echo "worktree: $(TOP)"
		echo "branch: $$(git -C "$(TOP)" branch --show-current)"
		echo "commit: $$(git -C "$(TOP)" rev-parse HEAD)"
		echo "timeout: $(NEWER_TIMEOUT)s"
		echo "runner: $(NEWER_RUNNER)"
		echo "logdir: $$logdir"
	} >"$$report"
	echo "build: PASS" | tee -a "$$report"
	set +e
	if [[ "$(NEWER_RUNNER)" == gdb ]]; then
		timeout --signal=TERM "$(NEWER_TIMEOUT)" gdb -q -batch \
			-ex run -ex 'thread apply all bt 16' \
			--args "$(NEWER_BIN)" newer-exchange >"$$run_log" 2>&1
	else
		timeout --signal=TERM "$(NEWER_TIMEOUT)" "$(NEWER_BIN)" \
			newer-exchange >"$$run_log" 2>&1
	fi
	run_rc=$$?
	set -e
	if ((run_rc == 0)) && \
	   ! grep -Eq 'received signal SIG(SEGV|BUS|ILL|ABRT)|Segmentation fault' "$$run_log" && \
	   grep -q '\[newer exchange\].*connect=1/1.*data=0/1.*reply=1/0' "$$run_log"; then
		echo "run: PASS" | tee -a "$$report"
	else
		if ((run_rc == 0)); then run_rc=4; fi
		echo "run: FAIL (exit $$run_rc)" | tee -a "$$report"
		echo "report: $$report"
		echo "run log: $$run_log"
		exit "$$run_rc"
	fi
	echo "finished: $$(date -u --iso-8601=seconds)" >>"$$report"
	echo "report: $$report"
	echo "run log: $$run_log"

newer-test: test-newer

check: all
	./build/t_resample
	./build/t_dmframe
	./build/t_g711

clean:
	rm -rf "$(BUILD_DIR)"
