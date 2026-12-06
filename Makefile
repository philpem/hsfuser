# Build and test entry point for both HSF engine generations.
#
# Both wrapper generations and the integration test are built here. The legacy
# target expresses its per-module nm/objcopy symbol-privatisation as pattern
# rules, so ELF transformations happen before the final link alongside the
# ordinary C compilation rules.

SHELL := /bin/bash
.ONESHELL:

TOP := $(CURDIR)
BUILD_DIR ?= build
LEGACY_BIN ?= $(BUILD_DIR)/hsfuser-legacy
# Select the object and its ABI symbol prefix together. Retain the old short
# selectors for scripts, with versioned paths for build products.
NEWER_ENGINE ?= 7.80.02.06
ifneq ($(words $(NEWER_ENGINE)),1)
$(error NEWER_ENGINE requires exactly one version)
endif
ifneq ($(filter 7.80.02.06 oem,$(NEWER_ENGINE)),)
NEWER_VERSION := 7.80.02.06
NEWER_BLOB := $(TOP)/third_party/hsfmodem/hsfengine-i386-oem.O
NEWER_PREFIX := cnxthsf_7800206oem_
NEWER_BIN ?= $(BUILD_DIR)/hsfuser-newer
else ifneq ($(filter 7.80.02.05 full,$(NEWER_ENGINE)),)
NEWER_VERSION := 7.80.02.05
NEWER_BLOB := $(TOP)/third_party/hsfmodem/hsfengine-i386.O
NEWER_PREFIX := cnxthsf_7800205full_
NEWER_BIN ?= $(BUILD_DIR)/hsfuser-newer-$(NEWER_VERSION)
else
$(error Unknown NEWER_ENGINE '$(NEWER_ENGINE)' (use 7.80.02.06 or 7.80.02.05))
endif
NEWER_OBJ ?= $(BUILD_DIR)/obj-newer
NEWER_VERSION_OBJ := $(NEWER_OBJ)-$(NEWER_VERSION)
NEWER_VARIANT_BIN := $(BUILD_DIR)/hsfuser-newer-$(NEWER_VERSION)
NEWER_LINK_BLOB := $(NEWER_VERSION_OBJ)/hsfengine-i386.o
NEWER_CFLAGS := -m32 -g -O1 -fno-strict-aliasing -Wall -Wextra \
                -Wno-unused-parameter -I$(TOP)/src \
                -I$(TOP)/third_party/hsfmodem/include \
                -DHSF_SYM_PREFIX=$(NEWER_PREFIX)
NEWER_SRCS := src/newer_mode.c src/newer_services.c src/hwloop.c \
              src/link.c src/resample.c src/dmframe.c src/modemlink.c src/wavio.c \
              src/impair.c src/linemodel.c src/echo.c src/drift.c
NEWER_OBJS := $(patsubst src/%.c,$(NEWER_VERSION_OBJ)/%.o,$(NEWER_SRCS))

NEWER_RUNNER ?= direct
# Length of one integration run, in 8 ms exchange blocks.
NEWER_BLOCKS ?= $(if $(HSF_NEWER_BLOCKS),$(HSF_NEWER_BLOCKS),12000)
# A failing run only prints its connect/data/reply summary when the exchange
# reaches its own block limit, so the timeout has to outlast that. Cutting it
# short turns every failure into an uninformative exit 124.
NEWER_TIMEOUT ?= $(if $(HSF_NEWER_TIMEOUT),$(HSF_NEWER_TIMEOUT),$(shell expr $(NEWER_BLOCKS) \* 8 / 1000 + 45))
NEWER_LOGDIR ?= $(if $(HSF_NEWER_LOGDIR),$(HSF_NEWER_LOGDIR),)
NEWER_TIMER_TEST := $(NEWER_VERSION_OBJ)/t_newer_timer
LEGACY_CFLAGS := -m32 -g -O1 -fno-strict-aliasing -Wall \
                 -Wno-unused-parameter -Wno-builtin-declaration-mismatch \
                 -I$(TOP)/third_party/slopmodem-pstn-model/include
LEGACY_OBJ := $(BUILD_DIR)/obj
LEGACY_DRV ?= $(if $(DRV),$(DRV),$(TOP)/third_party/olitec/PCI_56K_V2)
LEGACY_MODULES := dbgscr_mod fsks_mod tones_mod v34module v90_mod fbks_mod mod_octopus mod_dev_mgr mod_session_ctrl
LEGACY_MODULE_OBJS := $(addprefix $(LEGACY_OBJ)/,$(addsuffix .o,$(LEGACY_MODULES)))
LEGACY_SUPPORT_NAMES := kstubs hwloop pair pty link modemlink exchange sipmode probe chirp probemode wavio dmframe resample g711 impair linemodel drift echo memtrack memguard main
LEGACY_SUPPORT_OBJS := $(addprefix $(LEGACY_OBJ)/,$(addsuffix .o,$(LEGACY_SUPPORT_NAMES)))
LEGACY_VBT_OBJS := $(LEGACY_OBJ)/vbt_g711.o $(LEGACY_OBJ)/vbt_loop.o $(LEGACY_OBJ)/vbt_profile.o
LEGACY_TESTS := $(addprefix $(BUILD_DIR)/t_,resample dmframe g711 impair echo chirp linemodel drift asrc sipmode probe)
LEGACY_TEST_CFLAGS := -m32 -O2

.PHONY: all legacy newer test-newer newer-test check clean

all: legacy newer


# Actual legacy dependency graph. Each support object, transformed vendor
# module, link, and self-test is now an independently makeable target.
legacy: $(LEGACY_BIN) $(LEGACY_TESTS)

.PHONY: legacy legacy-vendor

legacy-vendor:
	@if [ -d "$(LEGACY_DRV)" ]; then exit 0; fi; \
	tar xf "$(TOP)/third_party/olitec/HSF_V1.01.02_K2.2.14-5.0.tar" -C "$(TOP)/third_party/olitec"
	@test -d "$(LEGACY_DRV)" || { echo "no vendor driver objects at $(LEGACY_DRV)" >&2; exit 1; }

$(LEGACY_OBJ):
	mkdir -p "$@"

$(LEGACY_OBJ)/%.o: $(TOP)/src/%.c | $(LEGACY_OBJ)
	$(CC) $(LEGACY_CFLAGS) -c "$<" -o "$@"

$(LEGACY_OBJ)/vbt_%.o: $(TOP)/third_party/slopmodem-pstn-model/src/%.c | $(LEGACY_OBJ)
	$(CC) $(LEGACY_CFLAGS) -c "$<" -o "$@"

$(LEGACY_OBJ)/dbgscr_format.o: | $(LEGACY_OBJ)
	@if [ -n "$(HSF_FORMAT_SHIM)" ]; then $(CC) $(LEGACY_CFLAGS) -c "$(TOP)/src/dbgscr_format.c" -o "$@"; else $(CC) $(LEGACY_CFLAGS) -x c -c /dev/null -o "$@"; fi

$(LEGACY_MODULE_OBJS): $(LEGACY_OBJ)/%.o: $(LEGACY_DRV)/%.o | legacy-vendor $(LEGACY_OBJ)
	@src="$<"; stem="$*"; dir="$(LEGACY_OBJ)"; \
	nm --defined-only "$$src" | sed -n 's/.*__ksymtab_//p' | sort -u > "$$dir/$$stem.keep"; printf 'init_module\ncleanup_module\n' >> "$$dir/$$stem.keep"; \
	if [ "$$stem" = fbks_mod ]; then printf 'OsStrLen\nOsStrCat\nOsStrnCpy\nOsSprintf\nFloat2Str__FPcf\n__ls__7CDbgScrPc\n' >> "$$dir/$$stem.keep"; fi; sort -u -o "$$dir/$$stem.keep" "$$dir/$$stem.keep"; \
	nm -f sysv --defined-only "$$src" | awk -F'|' 'NR>6 && NF>6 { name=$$1; cls=$$3; sect=$$7; gsub(/ /,"",name); gsub(/ /,"",cls); gsub(/[ \t]/,"",sect); if (cls ~ /^[A-Z]$$/ && sect !~ /^\.gnu\.linkonce/) print name; }' | sort -u > "$$dir/$$stem.allglob"; \
	comm -23 "$$dir/$$stem.allglob" "$$dir/$$stem.keep" > "$$dir/$$stem.local"; \
	tweak=(); if [ -n "$(HSF_FORMAT_SHIM)" ] && grep -qx Format__7CDbgScrPce "$$dir/$$stem.local"; then sed -i /Format__7CDbgScrPce/d "$$dir/$$stem.local"; tweak+=(--weaken-symbol=Format__7CDbgScrPce); fi; \
	if grep -qx OSCriticalSectionDestroy "$$dir/$$stem.local"; then sed -i /OSCriticalSectionDestroy/d "$$dir/$$stem.local"; tweak+=(--weaken-symbol=OSCriticalSectionDestroy); fi; \
	extra=(); if [ "$$stem" = dbgscr_mod ]; then extra=(--globalize-symbol=scr_file_name --globalize-symbol=scr_active); fi; \
	objcopy "$${extra[@]}" "$${tweak[@]}" --localize-symbols="$$dir/$$stem.local" --redefine-sym init_module=hsf_init_$$stem --redefine-sym cleanup_module=hsf_cleanup_$$stem "$$src" "$@"; python3 "$(TOP)/tools/depriv.py" "$@"

$(LEGACY_BIN): Makefile $(LEGACY_SUPPORT_OBJS) $(LEGACY_VBT_OBJS) $(LEGACY_OBJ)/dbgscr_format.o $(LEGACY_MODULE_OBJS) | $(BUILD_DIR)
	$(CC) -m32 -g -no-pie -o "$@" $(LEGACY_SUPPORT_OBJS) $(LEGACY_VBT_OBJS) $(LEGACY_OBJ)/dbgscr_format.o $(LEGACY_MODULE_OBJS) -Wl,--no-as-needed -lm -lpthread

$(BUILD_DIR):
	mkdir -p "$@"

define LEGACY_TEST_template
$(BUILD_DIR)/t_$1: $(TOP)/tools/t_$1.c $2 | $(BUILD_DIR)
	$$(CC) $$(LEGACY_TEST_CFLAGS) -I$$(TOP)/src $$^ -o "$$@" -lm
endef
$(eval $(call LEGACY_TEST_template,resample,$(TOP)/src/resample.c))
$(eval $(call LEGACY_TEST_template,dmframe,$(TOP)/src/dmframe.c $(TOP)/src/resample.c))
$(eval $(call LEGACY_TEST_template,g711,$(TOP)/src/g711.c))
$(eval $(call LEGACY_TEST_template,impair,$(TOP)/src/impair.c $(TOP)/src/drift.c))
$(eval $(call LEGACY_TEST_template,echo,$(TOP)/src/echo.c))
$(eval $(call LEGACY_TEST_template,chirp,$(TOP)/src/chirp.c $(TOP)/src/echo.c))
$(eval $(call LEGACY_TEST_template,linemodel,$(TOP)/src/linemodel.c))
$(eval $(call LEGACY_TEST_template,drift,$(TOP)/src/drift.c))
$(eval $(call LEGACY_TEST_template,asrc,$(TOP)/src/asrc.c $(TOP)/src/drift.c))
$(eval $(call LEGACY_TEST_template,sipmode,$(TOP)/src/sipmode.c $(TOP)/src/dmframe.c $(TOP)/src/resample.c $(TOP)/src/wavio.c $(TOP)/src/link.c))
$(eval $(call LEGACY_TEST_template,probe,$(TOP)/src/probe.c $(TOP)/src/wavio.c $(TOP)/src/g711.c $(TOP)/src/linemodel.c $(TOP)/src/impair.c $(TOP)/src/drift.c))

newer: $(NEWER_BIN)

# The optional output name points to a successfully built versioned binary.
# Refresh it even if the selected version was built before the current link.
ifneq ($(abspath $(NEWER_BIN)),$(abspath $(NEWER_VARIANT_BIN)))
.PHONY: newer-output
$(NEWER_BIN): $(NEWER_VARIANT_BIN) newer-output
	mkdir -p "$(dir $@)"
	ln -sfn "$(abspath $<)" "$@"
endif

$(NEWER_VERSION_OBJ):
	mkdir -p "$@"

$(NEWER_VERSION_OBJ)/%.o: $(TOP)/src/%.c Makefile | $(NEWER_VERSION_OBJ)
	$(CC) $(NEWER_CFLAGS) -MMD -MP -c "$<" -o "$@"

-include $(NEWER_OBJS:.o=.d)

$(NEWER_LINK_BLOB): $(NEWER_BLOB) | $(NEWER_VERSION_OBJ)
	cp "$<" "$@"
	objcopy --rename-section .ctors=.hsf_ctors \
	        --rename-section .rel.ctors=.rel.hsf_ctors "$@"

$(NEWER_VARIANT_BIN): $(NEWER_OBJS) $(NEWER_LINK_BLOB) Makefile
	mkdir -p "$(dir $@)"
	$(CC) -m32 -g -no-pie -o "$@" $(NEWER_OBJS) $(NEWER_LINK_BLOB) \
		-lpthread -lm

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
		echo "engine: $(NEWER_VERSION)"
		echo "blocks: $(NEWER_BLOCKS)"
		echo "timeout: $(NEWER_TIMEOUT)s"
		echo "runner: $(NEWER_RUNNER)"
		echo "logdir: $$logdir"
	} >"$$report"
	echo "build: PASS" | tee -a "$$report"
	set +e
	if [[ "$(NEWER_RUNNER)" == gdb ]]; then
		HSF_NEWER_BLOCKS="$(NEWER_BLOCKS)" \
		timeout --signal=TERM "$(NEWER_TIMEOUT)" gdb -q -batch \
			-ex run -ex 'thread apply all bt 16' \
			--args "$(NEWER_BIN)" newer-exchange >"$$run_log" 2>&1
	else
		HSF_NEWER_BLOCKS="$(NEWER_BLOCKS)" \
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

check: all $(NEWER_TIMER_TEST)
	set -e
	"$(BUILD_DIR)/t_resample"
	"$(BUILD_DIR)/t_dmframe"
	"$(BUILD_DIR)/t_g711"
	"$(NEWER_TIMER_TEST)" wall
	"$(NEWER_TIMER_TEST)" sample

$(NEWER_TIMER_TEST): Makefile tools/t_newer_timer.c src/newer_services.c src/newer_abi.h
	mkdir -p "$(dir $@)"
	$(CC) $(NEWER_CFLAGS) tools/t_newer_timer.c src/newer_services.c -o "$@" -lpthread

clean:
	rm -rf "$(BUILD_DIR)"

# Keep the old OEM target and output name for existing scripts.
.PHONY: oem
oem:
	$(MAKE) newer NEWER_ENGINE=7.80.02.06 NEWER_BIN="$(BUILD_DIR)/hsfuser-oem"
