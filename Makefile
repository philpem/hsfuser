# Build and test entry point for both HSF engine generations.
#
# Both wrapper generations and the integration test are built here. The legacy
# target deliberately keeps its per-module nm/objcopy symbol-privatisation
# loop in one bash recipe: those ELF transformations must happen before the
# final link, even though the C support objects are ordinary compilation rules.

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
LEGACY_CFLAGS := -m32 -g -O1 -fno-strict-aliasing -Wall \
                 -Wno-unused-parameter -Wno-builtin-declaration-mismatch \
                 -I$(TOP)/third_party/slopmodem-pstn-model/include

.PHONY: all legacy newer test-newer newer-test check clean

all: legacy newer

legacy:
	set -eu
	TOP="$(TOP)"
	OUTPUT="$(LEGACY_BIN)"
	VENDOR_TAR="$$TOP/third_party/olitec/HSF_V1.01.02_K2.2.14-5.0.tar"
	VENDOR_DIR="$$TOP/third_party/olitec/PCI_56K_V2"
	if [ -z "$${DRV:-}" ] && [ ! -d "$$VENDOR_DIR" ] && [ -f "$$VENDOR_TAR" ]; then
		echo "== unpacking the Olitec HSF driver (first build) =="
		tar xf "$$VENDOR_TAR" -C "$$TOP/third_party/olitec"
	fi
	DRV="$${DRV:-$$VENDOR_DIR}"
	if [ ! -d "$$DRV" ]; then
		echo "no vendor driver objects at $$DRV" >&2
		echo "expected $$VENDOR_TAR to unpack them; set DRV to override" >&2
		exit 1
	fi
	OBJ="$$TOP/build/obj"
	mkdir -p "$$OBJ" "$$(dirname "$$OUTPUT")"
	MODULES="dbgscr_mod fsks_mod tones_mod v34module v90_mod fbks_mod mod_octopus mod_dev_mgr mod_session_ctrl"
	echo "== privatising module symbols =="
	for m in $$MODULES; do
		src="$$DRV/$$m.o"
		dst="$$OBJ/$$m.o"
		nm --defined-only "$$src" | sed -n 's/.*__ksymtab_//p' | sort -u > "$$OBJ/$$m.keep"
		printf 'init_module\ncleanup_module\n' >> "$$OBJ/$$m.keep"
		if [ "$$m" = fbks_mod ]; then
			printf 'OsStrLen\nOsStrCat\nOsStrnCpy\nOsSprintf\nFloat2Str__FPcf\n__ls__7CDbgScrPc\n' >> "$$OBJ/$$m.keep"
		fi
		sort -u -o "$$OBJ/$$m.keep" "$$OBJ/$$m.keep"
		nm -f sysv --defined-only "$$src" | awk -F'|' 'NR>6 && NF>6 { name=$$1; cls=$$3; sect=$$7; gsub(/ /,"",name); gsub(/ /,"",cls); gsub(/[ \t]/,"",sect); if (cls ~ /^[A-Z]$$/ && sect !~ /^\.gnu\.linkonce/) print name; }' | sort -u > "$$OBJ/$$m.allglob"
		comm -23 "$$OBJ/$$m.allglob" "$$OBJ/$$m.keep" > "$$OBJ/$$m.local"
		weaken=()
		FMT_SYM=Format__7CDbgScrPce
		if [ -n "$${HSF_FORMAT_SHIM:-}" ] && grep -qx "$$FMT_SYM" "$$OBJ/$$m.local"; then
			grep -vx "$$FMT_SYM" "$$OBJ/$$m.local" > "$$OBJ/$$m.local.tmp"
			mv "$$OBJ/$$m.local.tmp" "$$OBJ/$$m.local"
			weaken+=(--weaken-symbol="$$FMT_SYM")
		fi
		CSD_SYM=OSCriticalSectionDestroy
		if grep -qx "$$CSD_SYM" "$$OBJ/$$m.local"; then
			grep -vx "$$CSD_SYM" "$$OBJ/$$m.local" > "$$OBJ/$$m.local.tmp"
			mv "$$OBJ/$$m.local.tmp" "$$OBJ/$$m.local"
			weaken+=(--weaken-symbol="$$CSD_SYM")
		fi
		extra=()
		if [ "$$m" = dbgscr_mod ]; then
			extra=(--globalize-symbol=scr_file_name --globalize-symbol=scr_active)
		fi
		objcopy "$${extra[@]}" "$${weaken[@]}" \
			--localize-symbols="$$OBJ/$$m.local" \
			--redefine-sym init_module=hsf_init_$$m \
			--redefine-sym cleanup_module=hsf_cleanup_$$m "$$src" "$$dst"
		printf '   %-18s %4d localised, %d exported\n' "$$m" "$$(wc -l < "$$OBJ/$$m.local")" "$$(($$(wc -l < "$$OBJ/$$m.keep") - 2))"
	done
	echo "== neutralising privileged instructions =="
	python3 "$$TOP/tools/depriv.py" $$(for m in $$MODULES; do echo "$$OBJ/$$m.o"; done)
	echo "== compiling support code =="
	gcc $(LEGACY_CFLAGS) -c "$$TOP/src/kstubs.c" -o "$$OBJ/kstubs.o"
	gcc $(LEGACY_CFLAGS) -c "$$TOP/src/hwloop.c" -o "$$OBJ/hwloop.o"
	if [ -n "$${HSF_FORMAT_SHIM:-}" ]; then
		gcc $(LEGACY_CFLAGS) -c "$$TOP/src/dbgscr_format.c" -o "$$OBJ/dbgscr_format.o"
	else
		gcc $(LEGACY_CFLAGS) -x c -c /dev/null -o "$$OBJ/dbgscr_format.o"
	fi
	for f in pair pty exchange sipmode probe chirp probemode wavio dmframe resample g711 impair linemodel drift echo memtrack memguard; do
		gcc $(LEGACY_CFLAGS) -c "$$TOP/src/$$f.c" -o "$$OBJ/$$f.o"
	done
	gcc $(LEGACY_CFLAGS) -c "$$TOP/third_party/slopmodem-pstn-model/src/g711.c" -o "$$OBJ/vbt_g711.o"
	gcc $(LEGACY_CFLAGS) -c "$$TOP/third_party/slopmodem-pstn-model/src/loop.c" -o "$$OBJ/vbt_loop.o"
	gcc $(LEGACY_CFLAGS) -c "$$TOP/third_party/slopmodem-pstn-model/src/profile.c" -o "$$OBJ/vbt_profile.o"
	gcc $(LEGACY_CFLAGS) -c "$$TOP/src/main.c" -o "$$OBJ/main.o"
	echo "== linking =="
	gcc -m32 -g -no-pie -o "$$OUTPUT" \
		"$$OBJ/main.o" "$$OBJ/kstubs.o" "$$OBJ/hwloop.o" "$$OBJ/dbgscr_format.o" \
		"$$OBJ/pair.o" "$$OBJ/pty.o" "$$OBJ/link.o" "$$OBJ/modemlink.o" \
		"$$OBJ/exchange.o" "$$OBJ/sipmode.o" "$$OBJ/probe.o" "$$OBJ/chirp.o" \
		"$$OBJ/probemode.o" "$$OBJ/wavio.o" "$$OBJ/dmframe.o" "$$OBJ/resample.o" \
		"$$OBJ/g711.o" "$$OBJ/vbt_g711.o" "$$OBJ/vbt_loop.o" "$$OBJ/vbt_profile.o" \
		"$$OBJ/impair.o" "$$OBJ/linemodel.o" "$$OBJ/drift.o" "$$OBJ/echo.o" \
		"$$OBJ/memguard.o" "$$OBJ/memtrack.o" $$(for m in $$MODULES; do echo "$$OBJ/$$m.o"; done) \
		-Wl,--no-as-needed -lm -lpthread
	echo "== self-tests =="
	gcc -m32 -O2 -o "$$TOP/build/t_resample" "$$TOP/tools/t_resample.c" "$$TOP/src/resample.c" -lm
	gcc -m32 -O2 -o "$$TOP/build/t_dmframe" "$$TOP/tools/t_dmframe.c" "$$TOP/src/dmframe.c" "$$TOP/src/resample.c" -lm
	gcc -m32 -O2 -o "$$TOP/build/t_g711" "$$TOP/tools/t_g711.c" "$$TOP/src/g711.c" -lm
	gcc -m32 -O2 -o "$$TOP/build/t_impair" "$$TOP/tools/t_impair.c" "$$TOP/src/impair.c" "$$TOP/src/drift.c" -lm
	gcc -m32 -O2 -o "$$TOP/build/t_echo" "$$TOP/tools/t_echo.c" "$$TOP/src/echo.c" -lm
	gcc -m32 -O2 -o "$$TOP/build/t_chirp" "$$TOP/tools/t_chirp.c" "$$TOP/src/chirp.c" "$$TOP/src/echo.c" -lm
	gcc -m32 -O2 -o "$$TOP/build/t_linemodel" "$$TOP/tools/t_linemodel.c" "$$TOP/src/linemodel.c" -lm
	gcc -m32 -O2 -o "$$TOP/build/t_drift" "$$TOP/tools/t_drift.c" "$$TOP/src/drift.c" -lm
	gcc -m32 -O2 -I"$$TOP/src" -o "$$TOP/build/t_asrc" "$$TOP/tools/t_asrc.c" "$$TOP/src/asrc.c" "$$TOP/src/drift.c" -lm
	gcc -m32 -O2 -o "$$TOP/build/t_sipmode" "$$TOP/tools/t_sipmode.c" "$$TOP/src/sipmode.c" "$$TOP/src/dmframe.c" "$$TOP/src/resample.c" "$$TOP/src/wavio.c" "$$TOP/src/link.c" -lm
	gcc -m32 -O2 -o "$$TOP/build/t_probe" "$$TOP/tools/t_probe.c" "$$TOP/src/probe.c" "$$TOP/src/wavio.c" "$$TOP/src/g711.c" "$$TOP/src/linemodel.c" "$$TOP/src/impair.c" "$$TOP/src/drift.c" -lm
	echo "== done: $$OUTPUT =="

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
