CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE
B := build
COMMON := common/tg.c
COMMON_H := common/tg.h common/tgc.h
CONN := common/tg_conn.c
CONN_H := common/tg_conn.h
# libicuda: the transport (libicuda/include/icuda_pci.h) and its backends
ICD := $(wildcard libicuda/src/*.c)
ICD_H := $(wildcard libicuda/include/*.h libicuda/src/*.h)

all: verify-shim-cubins
all: $(B)/icudad $(B)/icuda-cold $(B)/cold-test $(B)/cold-reap-test $(B)/cold-fake $(B)/mock_tg $(B)/tgbench $(B)/decodebench $(B)/tgtest $(B)/robench $(B)/conntest $(B)/xporttest $(B)/replaytest $(B)/owntest $(B)/card_fakeclient $(B)/bootrec $(B)/icuda-supervise-watchfail $(B)/icuda-supervise-status-seed $(B)/icudad-reconnect-fail $(B)/supervise-wait-test $(B)/supervise-unreaped-test $(B)/icuda-supervise-unreaped-inject \
     libicuda drv-tests $(B)/libicudart.a $(B)/libicublas.a shim

# ---- libicuda's driver: macuda's libtinynv ported onto the transport (libicuda/docs/port-status.md) ----
# One block per module, so the module agents each edit their own lines: glue (src/drv), module C bring-up
# (src/bringup), module D execution (src/exec). The transport (ICD, above) is not in these directories, so its suites
# and the `libicuda/src/*.c` globs (xporttest, replaytest, red_prev.sh) see none of the driver.
DRV_INC := -Ilibicuda/include -Ilibicuda/src/drv -Ilibicuda/src/bringup -Ilibicuda/src/exec
DRV_H := $(wildcard libicuda/include/*.h libicuda/src/*.h libicuda/src/drv/*.h libicuda/src/bringup/*.h libicuda/src/exec/*.h)
# glue: tinynv.c (the API), err.c, build_id.c, gpu_lost.c
DRV_G := $(wildcard libicuda/src/drv/*.c)
# module C: dev, vbios, flcn, gsp, fw, mmu, pt, image, sha256
DRV_C := $(wildcard libicuda/src/bringup/*.c)
TENSOR_UNLOCK ?= 0
ifneq ($(filter $(TENSOR_UNLOCK),0 1),$(TENSOR_UNLOCK))
$(error TENSOR_UNLOCK must be 0 or 1)
endif
ifeq ($(TENSOR_UNLOCK),1)
override CFLAGS += -DICUDA_TENSOR_UNLOCK
TENSOR_ANALYZE_FLAG := -DICUDA_TENSOR_UNLOCK
TENSOR_TEST := test_tensor_unlock_state
else
DRV_C := $(filter-out libicuda/src/bringup/tensor_unlock.c,$(DRV_C))
endif
# module D: exec (one file until module D splits it), submit, qmd, arena, tlsf, cubin, gpu
DRV_D := $(wildcard libicuda/src/exec/*.c)
# libicuda.a: the transport, its common/ engine and the driver
LIB_SRC := $(ICD) $(CONN) $(COMMON) $(DRV_G) $(DRV_C) $(DRV_D)
LIB_OBJ := $(patsubst %.c,$(B)/obj/%.o,$(LIB_SRC))
# The same B may be rebuilt with the other tensor mode; change the stamp only
# when the mode changes so every object and the archive are rebuilt once.
$(B)/tensor-mode.stamp: FORCE
	@mkdir -p $(@D); echo '$(TENSOR_UNLOCK)' | cmp -s - $@ || echo '$(TENSOR_UNLOCK)' > $@
$(LIB_OBJ): $(B)/tensor-mode.stamp
$(B)/obj/%.o: %.c $(DRV_H) $(CONN_H) $(COMMON_H)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(DRV_INC) $(OBJ_DEFS) -c $< -o $@
# tinynv_build_id(): the commit this libicuda came from, "-dirty" with uncommitted changes (macuda baked it in the same
# way; the shim logs it at init, so a run's log says which code ran). The stamp is rewritten only when the id changes,
# so a plain `make` stays a no-op.
ICUDA_BUILD_ID := $(shell git describe --always --dirty --abbrev=12 2>/dev/null || echo nogit)
$(B)/build-id.stamp: FORCE
	@mkdir -p $(@D); echo '$(ICUDA_BUILD_ID)' | cmp -s - $@ || echo '$(ICUDA_BUILD_ID)' > $@
$(B)/obj/libicuda/src/drv/build_id.o: $(B)/build-id.stamp
$(B)/obj/libicuda/src/drv/build_id.o: OBJ_DEFS = -DTINYNV_BUILD_ID='"icuda $(ICUDA_BUILD_ID)"'
FORCE:
.PHONY: FORCE
# built into a temporary name and moved over, so an archive never keeps a member whose source was removed
$(B)/libicuda.a: $(LIB_OBJ)
	ar rcs $@.tmp $^ && mv $@.tmp $@
libicuda: $(B)/libicuda.a

# The driver's offline tests (libicuda/test/drv; libicuda/test/drv/run.sh says which run, which are expected to fail
# and why, and which skip for a fixture that is not in this tree).
DRV_T := libicuda/test/drv
DRIVER_FIXTURE_DIR ?= build/cuda/driver-fixtures
NV_FIXTURES ?= test/fixtures-nvidia
DRIVER_FIXTURE_ENV = DRIVER_FIXTURE_DIR="$(abspath $(DRIVER_FIXTURE_DIR))" NV_FIXTURES="$(abspath $(NV_FIXTURES))"
.PHONY: verify-driver-fixtures
verify-driver-fixtures:
	@$(DRIVER_FIXTURE_ENV) bash toolchain/verify-driver-fixtures.sh required

DRV_TESTS := test_arena test_witness test_exec_mode test_delta test_qmd_cost test_cubin test_api test_submit test_reloc \
             test_tlsf_used test_events test_kernel_attrs test_elf_abi test_module_unload test_upload_order test_ce_route \
             test_num_barriers test_qmd test_qmd_hw test_fwsec_signature test_arch_compat test_fw test_dev test_image \
             test_global test_thread_limit test_mm test_open_null test_xport_fail test_cubin_malformed \
             test_exec_poison test_submit_fail test_exec_life test_tlsf_bounds test_launch_geometry test_exec_threads test_null_threads test_gpu_close test_err_slot test_qmd_field test_shim_api test_crash_gate test_record
DRV_TESTS += $(TENSOR_TEST)
# ---- module C: bring-up (docs/audit/C-bringup.md) ----
DRV_TESTS += test_gspq test_image_bounds test_parsers test_mm_bounds test_bringup_checks
# Module C's fuzz targets (libicuda/test/fuzz/run.sh): libFuzzer from FUZZ_CC when it links, else a seeded mutation
# loop. Every target runs FUZZ_SECONDS, in parallel. The 5-minute campaign is `make fuzz-c FUZZ_SECONDS=300`.
FUZZ_CC ?= /opt/homebrew/opt/llvm/bin/clang
FUZZ_SECONDS ?= 60
FUZZ_TARGETS := fuzz_fwsec fuzz_elf fuzz_booter fuzz_bl fuzz_gspq fuzz_seq fuzz_pt fuzz_sha fuzz_image
fuzz-c:
	FUZZ_CC="$(FUZZ_CC)" DRV_INC="$(DRV_INC)" bash libicuda/test/fuzz/run.sh $(abspath $(B))/fuzz $(FUZZ_SECONDS) $(FUZZ_TARGETS)
.PHONY: fuzz-c
# ---- end module C ----
drv-tests: $(addprefix $(B)/drv/,$(DRV_TESTS))
# the check floors some tests compare against, grepped from the test itself at build time (as macuda's Makefile did)
DRV_FLOOR = $$(grep -c 'CHECK[(]' $<)
DRV_TFLAGS = $(if $(filter test_submit,$*),-DTINYNV_SUBMIT_CHECKS=$(DRV_FLOOR)) \
             $(if $(filter test_exec_mode,$*),-DTINYNV_MODE_CHECKS=$(DRV_FLOOR)) \
             $(if $(filter test_delta,$*),-DTINYNV_DELTA_CHECKS=$(DRV_FLOOR)) \
             $(if $(filter test_ce_route,$*),-DFAKE_EXEC_CE_ROUTE $(DRV_T)/fake_exec_unreachable.c) \
             $(if $(filter test_upload_order test_exec_poison test_exec_threads,$*),$(DRV_T)/fake_exec_unreachable.c) \
             $(if $(filter test_exec_life,$*),-DFAKE_EXEC_LIFE $(DRV_T)/fake_exec_unreachable.c)
$(B)/drv/%: $(DRV_T)/%.c $(DRV_T)/fake_exec_unreachable.c $(DRV_T)/exec_harness.h libicuda/test/self-replay-check.h $(B)/libicuda.a
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(DRV_INC) $(DRV_TFLAGS) -o $@ $< $(B)/libicuda.a -lpthread

# Module D's fuzzing (libicuda/test/drv/fuzz_*.c: F7 the cubin reader, F8 the allocator's size arithmetic, the
# descriptor encoders and their launch parameters). The gate: each target under AddressSanitizer and UBSan, driven by
# fuzz_driver.c for FUZZ_N deterministic mutants of its seeds (verified driver fixtures for the reader). Then, where Homebrew
# LLVM's clang is installed (it carries libFuzzer; Apple's does not), the same targets under libFuzzer for
# FUZZ_LF_RUNS runs each, its corpus kept in build-fuzz/corpus-*. Any report, broken promise or crash fails the target.
BF := build-fuzz
FUZZ_N ?= 100000
FUZZ_LF_RUNS ?= 200000
LLVM_CC ?= /opt/homebrew/opt/llvm/bin/clang
FUZZ_D := fuzz_cubin fuzz_tlsf fuzz_qmd
FUZZ_SEED_LIST := $(BF)/seeds.txt
FUZZ_ENV := UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 ASAN_OPTIONS=abort_on_error=1
# Homebrew clang's -fsanitize=function prologues are not accepted by Apple's linker ("invalid r_symbolnum"): off there
LF_SAN := $(SAN) -fno-sanitize=function
fuzz-d:
	@mkdir -p $(BF)
	@$(DRIVER_FIXTURE_ENV) bash toolchain/verify-driver-fixtures.sh seeds "$(abspath $(BF))" > "$(FUZZ_SEED_LIST)"
	$(MAKE) B=$(BF) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE $(SAN)" $(BF)/libicuda.a
	@set -e; for t in $(FUZZ_D); do \
	  $(CC) -O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE $(SAN) $(DRV_INC) -o $(BF)/$$t $(DRV_T)/$$t.c \
	    $(DRV_T)/fuzz_driver.c $(BF)/libicuda.a -lpthread; done
	@set --; while IFS= read -r seed; do set -- "$$@" "$$seed"; done < "$(FUZZ_SEED_LIST)"; \
	  cd $(BF) && $(FUZZ_ENV) ./fuzz_cubin $(FUZZ_N) "$$@"
	cd $(BF) && $(FUZZ_ENV) ./fuzz_tlsf $(FUZZ_N)
	cd $(BF) && $(FUZZ_ENV) ./fuzz_qmd $(FUZZ_N)
	@if [ -x $(LLVM_CC) ]; then \
	  $(MAKE) -B B=$(BF)/lf CC=$(LLVM_CC) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE $(LF_SAN) -fsanitize=fuzzer-no-link" $(BF)/lf/libicuda.a || exit 1; \
	  for t in $(FUZZ_D); do \
	    $(LLVM_CC) -O1 -g -std=c11 -D_DARWIN_C_SOURCE $(LF_SAN) -fsanitize=fuzzer $(DRV_INC) -o $(BF)/lf/$$t $(DRV_T)/$$t.c $(BF)/lf/libicuda.a -lpthread || exit 1; \
	    mkdir -p $(BF)/corpus-$$t || exit 1; corpus=$(BF)/corpus-$$t; \
	    if [ $$t = fuzz_cubin ]; then \
	      corpus=$$(mktemp -d "$$corpus/run.XXXXXX") || exit 1; \
	      while IFS= read -r seed; do cp "$$seed" "$$corpus/" || exit 1; done < "$(FUZZ_SEED_LIST)"; fi; \
	    $(FUZZ_ENV) $(BF)/lf/$$t -runs=$(FUZZ_LF_RUNS) -max_len=262144 -print_final_stats=1 \
	      -artifact_prefix=$(BF)/$$t- "$$corpus" 2>$(BF)/lf-$$t.log || { tail -40 $(BF)/lf-$$t.log; exit 1; }; \
	    echo "fuzz-d: libFuzzer $$t: $$(grep -E '^Done|stat::number_of_executed_units' $(BF)/lf-$$t.log | tr '\n' ' ')"; \
	  done; \
	else echo "fuzz-d: $(LLVM_CC) not found, so the libFuzzer half is skipped (the deterministic gate above ran)"; fi
	@echo "fuzz-d: no failure"

$(B):
	mkdir -p $(B)

$(B)/icudad: icudad/icudad.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ icudad/icudad.c $(CONN) $(COMMON)
$(B)/icudad-reconnect-fail.o: icudad/icudad.c $(CONN_H) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -Dtg_connect=icuda_test_connect -Dtg_connect_try=icuda_test_connect_try -c $< -o $@
$(B)/icudad-reconnect-fail: $(B)/icudad-reconnect-fail.o test/icudad-reconnect-fail.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ $(B)/icudad-reconnect-fail.o test/icudad-reconnect-fail.c $(CONN) $(COMMON)

$(B)/mock_tg: mock/mock_tg.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ mock/mock_tg.c $(COMMON)

$(B)/tgbench: bench/tgbench.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ bench/tgbench.c common/tgc.c $(COMMON)

$(B)/decodebench: bench/decodebench.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ bench/decodebench.c common/tgc.c $(COMMON) -lpthread

$(B)/robench: bench/robench.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ bench/robench.c common/tgc.c $(COMMON)

$(B)/tgtest: test/tgtest.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/tgtest.c common/tgc.c $(COMMON)

$(B)/owntest: test/owntest.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/owntest.c common/tgc.c $(COMMON)

# ---- phase 1, ownership (roadmap row 1): the one-shot bus-master clear, the supervisor launchd keeps, their tests ----
# icuda-bmclear (icudad/bmclear.c) clears bus mastering through a fresh server session; icuda-supervise
# (icudad/supervise.c) starts icudad and runs the clear the moment icudad is gone by anything but its own exit 0.
OWN_BIN := $(B)/icuda-bmclear $(B)/icuda-supervise
all: $(OWN_BIN)
all: $(B)/icuda-supervise-owner-test $(B)/FakeTinyGPU $(B)/owner-hold-client
$(B)/icuda-bmclear: icudad/bmclear.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ icudad/bmclear.c $(CONN) $(COMMON)
$(B)/icuda-supervise: icudad/supervise.c icudad/server_owner.inc $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ icudad/supervise.c $(COMMON)
# Private test build ignores real TinyGPU processes and refuses real sockets; it cannot be installed as the job.
$(B)/icuda-supervise-owner-test: icudad/supervise.c icudad/server_owner.inc $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -DICUDAD_OWNER_TEST -o $@ icudad/supervise.c $(COMMON)
$(B)/FakeTinyGPU: test/fake-owned-server.c mock/mock_tg.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/fake-owned-server.c $(COMMON)
$(B)/owner-hold-client: test/owner-hold-client.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/owner-hold-client.c common/tgc.c $(COMMON)

$(B)/supervise-wait-test: test/supervise-wait-test.c icudad/supervise.c icudad/server_owner.inc $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -DSUP_REAP_MS=150 -o $@ test/supervise-wait-test.c $(COMMON)
$(B)/supervise-unreaped-test: test/supervise-unreaped-test.c icudad/supervise.c icudad/server_owner.inc $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -DSUP_REAP_MS=150 -o $@ test/supervise-unreaped-test.c $(COMMON)
$(B)/supervise-unreaped-inject.o: icudad/supervise.c icudad/server_owner.inc $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -DSUP_REAP_MS=150 -Dkevent=icuda_q5_kevent -Dwaitpid=icuda_q5_waitpid -c $< -o $@
$(B)/icuda-supervise-unreaped-inject: $(B)/supervise-unreaped-inject.o test/supervise-unreaped-inject.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ $(B)/supervise-unreaped-inject.o test/supervise-unreaped-inject.c $(COMMON)
$(B)/supervise-status-seed.o: icudad/supervise.c icudad/server_owner.inc $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -Dwaitpid=icuda_test_waitpid -c $< -o $@
$(B)/icuda-supervise-status-seed: $(B)/supervise-status-seed.o test/supervise-status-seed.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ $(B)/supervise-status-seed.o test/supervise-status-seed.c $(COMMON)

$(B)/supervise-watchfail.o: icudad/supervise.c icudad/server_owner.inc $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -Dkevent=icuda_test_kevent -c $< -o $@
$(B)/icuda-supervise-watchfail: $(B)/supervise-watchfail.o test/supervise-kevent-fail.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ $(B)/supervise-watchfail.o test/supervise-kevent-fail.c $(COMMON)
# the clear against mock_tg (normal, bmstuck, server gone, slow, queued behind another client, ...)
test-bmclear: all
	bash test/bmclear-test.sh $(B)
# the installer, against a fake prefix and a fake LaunchAgents directory only (it never runs launchctl)
test-install: all
	bash test/install-test.sh $(B)
# icudad killed (SIGKILL, SIGSEGV, SIGABRT) under the supervisor with bus mastering on, on mocks: the clear runs and
# verifies, the mock ends with bit 2 clear; the stop grace; the clear first
test-own-crash: all
	bash test/own-crash-test.sh $(B)
# owntest's phase 1 cases on icudad as it was before them (main c9bf8b1, from git): each must fail there
OWN_PREV := c9bf8b1
OWN_RED := term_wedged_cut readonly_wedged_cut reply_side_end recycle_defer recycle_confirm recycle_queued_refuse recycle_queued_term confirm_start
$(B)/icudad-prev: | $(B)
	rm -rf $(B)/icudad-prev.src && mkdir -p $(B)/icudad-prev.src/icudad $(B)/icudad-prev.src/common
	git show $(OWN_PREV):icudad/icudad.c > $(B)/icudad-prev.src/icudad/icudad.c
	for f in tg.c tg.h tg_conn.c tg_conn.h; do git show $(OWN_PREV):common/$$f > $(B)/icudad-prev.src/common/$$f; done
	$(CC) $(CFLAGS) -o $@ $(B)/icudad-prev.src/icudad/icudad.c $(B)/icudad-prev.src/common/tg_conn.c $(B)/icudad-prev.src/common/tg.c
test-red-own: $(B)/mock_tg $(B)/owntest $(B)/icudad-prev
	$(B)/owntest $(B) --old $(B)/icudad-prev $(OWN_RED)
.PHONY: test-bmclear test-install test-own-crash test-red-own
# ---- end phase 1 ----

# the card fault test's stand-in for macuda's client (test/card/fakeclient.c), for the mock rehearsal only
$(B)/card_fakeclient: test/card/fakeclient.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/card/fakeclient.c common/tgc.c $(COMMON)

# the boot recorder's client (docs/boot-trace.zh-TW.md): boots through libicuda's API and exits; --check reads a trace
$(B)/bootrec: test/card/bootrec.c $(B)/libicuda.a | $(B)
	$(CC) $(CFLAGS) $(DRV_INC) -o $@ test/card/bootrec.c $(B)/libicuda.a -lpthread

$(B)/icuda-cold: icudad/cold.c $(B)/libicuda.a | $(B)
	$(CC) $(CFLAGS) $(DRV_INC) -o $@ icudad/cold.c $(B)/libicuda.a -lpthread

$(B)/cold-test: test/cold-test.c icudad/cold.c $(B)/libicuda.a | $(B)
	$(CC) $(CFLAGS) $(DRV_INC) -o $@ test/cold-test.c $(B)/libicuda.a -lpthread

$(B)/cold-fake: test/cold-fake.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/cold-fake.c common/tgc.c $(COMMON)

$(B)/cold-reap-test: test/cold-reap-test.c icudad/icudad.c $(CONN) $(COMMON) $(CONN_H) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/cold-reap-test.c $(CONN) $(COMMON) -lpthread

$(B)/conntest: test/conntest.c common/tgc.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/conntest.c common/tgc.c $(CONN) $(COMMON) -lpthread

# Only the test binary's null backend redirects mmap, so it can deterministically fail either BAR mapping.
$(B)/xport-null.o: libicuda/src/pci_null.c $(ICD_H) | $(B)
	$(CC) $(CFLAGS) -Dmmap=icd_test_mmap -c $< -o $@
$(B)/xporttest: libicuda/test/xporttest.c $(ICD) $(ICD_H) $(B)/xport-null.o common/tgc.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ libicuda/test/xporttest.c $(filter-out libicuda/src/pci_null.c,$(ICD)) $(B)/xport-null.o common/tgc.c $(CONN) $(COMMON) -lpthread

$(B)/replaytest: libicuda/test/replaytest.c libicuda/test/self-replay-check.h $(ICD) $(ICD_H) common/tgc.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ libicuda/test/replaytest.c $(ICD) common/tgc.c $(CONN) $(COMMON) -lpthread

# the red tests on the OLD client layer (tg.c's blocking loops, tgc.c's rpc): passes only when every case marked RED
# fails there and every case marked GREEN passes (test/conntest.c)
$(B)/conntest-old: test/conntest.c common/tgc.c common/tg_conn.h $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -DCONNTEST_OLD_ONLY -o $@ test/conntest.c common/tgc.c $(COMMON) -lpthread

# icudad as it was at phase 0 (the commit before the owner-side clear), from git, for owntest's red run
P0 := 2d86c5b
$(B)/icudad-p0: $(COMMON) $(COMMON_H) | $(B)
	git show $(P0):icudad/icudad.c > $(B)/icudad-p0.c
	$(CC) $(CFLAGS) -o $@ $(B)/icudad-p0.c $(COMMON) -lpthread

# owntest --old: passes only when every case marked RED fails on phase 0's icudad and every GREEN one passes
test-red: $(B)/mock_tg $(B)/conntest-old $(B)/owntest $(B)/icudad-p0
	$(B)/conntest-old $(B) --old
	$(B)/owntest $(B) --old $(B)/icudad-p0

# libicuda's tests on macuda's code (523fe40, the files this module ports), from a scratch copy in $(B)/macuda-old:
# xporttest on cuda-shim/libtinynv/src/pci_tinygpu.c, replaytest on its pci_replay.c (with AddressSanitizer, so a
# wild read is a failure and not luck), and the handler reachability check on tinynv.c's quiesce_and_continue.
# Passes only when every case marked RED fails there and every case marked GREEN passes. Not part of `make test`.
MACUDA_PIN := $(shell sed -n 's/^ICUDA_MACUDA_COMMIT=//p' toolchain/pins.env)
MACUDA_SHORT := $(shell printf '%.12s' '$(MACUDA_PIN)')
MACUDA_BASELINE := $(B)/macuda-$(MACUDA_SHORT)
MACUDA_STAMP := $(MACUDA_BASELINE)/.archived
# Check the source even when the archived files and binaries are cached. GIT_NO_REPLACE_OBJECTS: a `git replace` ref in
# MACUDA must not substitute other bytes under the pinned name. A baseline dir without its stamp is incomplete: replaced.
check-macuda:
	@[ -n "$(MACUDA)" ] && [ -e "$(MACUDA)/.git" ] && \
	  GIT_NO_LAZY_FETCH=1 GIT_NO_REPLACE_OBJECTS=1 git -C "$(MACUDA)" cat-file -e "$(MACUDA_PIN)^{commit}" 2>/dev/null || { \
	  echo "$@: set MACUDA=/path/to/macuda to a local checkout containing pinned commit $(MACUDA_PIN) (toolchain/pins.env ICUDA_MACUDA_COMMIT)" >&2; exit 1; }
.PHONY: check-macuda
$(MACUDA_STAMP): | $(B) check-macuda
	@set -eu; stage=$$(mktemp -d "$(B)/.macuda-$(MACUDA_SHORT).XXXXXX"); \
	  trap 'rm -rf -- "$$stage"' EXIT; \
	  GIT_NO_LAZY_FETCH=1 GIT_NO_REPLACE_OBJECTS=1 git -C "$(MACUDA)" archive --format=tar "$(MACUDA_PIN)" \
	    cuda-shim/include cuda-shim/libtinycudart cuda-shim/libtinycublas cuda-shim/libtinynv > "$$stage/source.tar"; \
	  tar -xf "$$stage/source.tar" -C "$$stage"; rm "$$stage/source.tar"; \
	  GIT_NO_LAZY_FETCH=1 GIT_NO_REPLACE_OBJECTS=1 git -C "$(MACUDA)" log -1 --format='macuda %H %s' "$(MACUDA_PIN)" > "$$stage/.archived"; \
	  rm -rf -- "$(MACUDA_BASELINE)"; mv "$$stage" "$(MACUDA_BASELINE)"
MOLD := $(MACUDA_BASELINE)/cuda-shim/libtinynv
MFLAGS := -std=c11 -g -O1 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -Wno-unused-parameter \
          -I$(MOLD)/include -I$(MACUDA_BASELINE)/cuda-shim/include -I$(MOLD)/src -DTINYNV_BMCLEAR_DEFAULT=\"/nonexistent/tinynv-bmclear\"
$(MACUDA_BASELINE)/xporttest-old: libicuda/test/xporttest.c $(MACUDA_STAMP) common/tgc.c $(COMMON) $(COMMON_H)
	$(CC) $(MFLAGS) -DXPORT_OLD -o $@ libicuda/test/xporttest.c $(MOLD)/src/pci_tinygpu.c $(MOLD)/src/err.c common/tgc.c $(COMMON) -lpthread
$(MACUDA_BASELINE)/replaytest-old: libicuda/test/replaytest.c $(MACUDA_STAMP) common/tgc.c $(COMMON) $(COMMON_H)
	$(CC) $(MFLAGS) -fsanitize=address -fno-omit-frame-pointer -DREPLAY_OLD -o $@ libicuda/test/replaytest.c \
	  $(MOLD)/src/pci_replay.c $(MOLD)/src/err.c $(MOLD)/src/sha256.c common/tgc.c $(COMMON)
# The cases added in each review round, run on libicuda as it was before that round's fix (libicuda/test/red_prev.sh):
# each must fail there on its own. The revisions are this branch's commits since its rebase onto main db00449.
RED1 ?= f4c7b51
RED1_XPORT := sig_writer_other sig_writer_blocked threads null_threads waits_behind
RED1_REPLAY := dma_small num_space threads
RED2 ?= 3ac45b5
RED2_XPORT := fork_locks_replay fork_locks_null
RED2_REPLAY :=
test-xport-red: $(MACUDA_STAMP)
	+$(MAKE) --no-print-directory $(B)/mock_tg $(MACUDA_BASELINE)/xporttest-old $(MACUDA_BASELINE)/replaytest-old
	CC="$(CC)" CFLAGS="$(CFLAGS)" bash libicuda/test/red_prev.sh $(B) $(RED1) "$(RED1_XPORT)" "$(RED1_REPLAY)"
	CC="$(CC)" CFLAGS="$(CFLAGS)" bash libicuda/test/red_prev.sh $(B) $(RED2) "$(RED2_XPORT)" "$(RED2_REPLAY)"
	@cat $(MACUDA_STAMP)
	$(MACUDA_BASELINE)/xporttest-old $(B) --old
	ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=0 $(MACUDA_BASELINE)/replaytest-old --old
	@if bash libicuda/test/handler_reach.sh $(MOLD)/src/tinynv.c quiesce_and_continue -I$(MOLD)/include -I$(MACUDA_BASELINE)/cuda-shim/include \
	  -I$(MOLD)/src -D_DEFAULT_SOURCE >$(B)/handler-reach-old.txt 2>&1; then cat $(B)/handler-reach-old.txt; \
	  echo "test-xport-red: macuda's handler passed the reachability check: NOT AS EXPECTED"; exit 1; \
	else cat $(B)/handler-reach-old.txt; echo "test-xport-red: handler_reach is RED on macuda's handler, as expected"; fi

# the correctness test: prints "N checks run, F failed" and fails unless F is 0 and N is not
test: verify-driver-fixtures all
	+MAKE="$(MAKE)" bash test/macuda-pin-test.sh
	@d=$$(mktemp -d /tmp/icuda-preflight-selftest.XXXXXX) || exit 1; trap 'rm -rf "$$d"' EXIT; \
	  env -u DART_STALE -u DEXT_SEEN -u ICUDA_STATE_DIR HOME="$$d" sh tools/preflight.sh --selftest
	@d=$$(mktemp -d /tmp/icuda-preflight-tests.XXXXXX) || exit 1; trap 'rm -rf "$$d"' EXIT; \
	  env -u DART_STALE -u DEXT_SEEN -u ICUDA_STATE_DIR -u PREFLIGHT_TEST_ROOT HOME="$$d" PREFLIGHT_TEST_BUILD="$(abspath $(B))" python3 test/preflight-test.py
	bash test/owner-server-test.sh $(B)
	$(B)/cold-test
	$(B)/cold-reap-test
	python3 test/cold-integration.py $(B)
	$(B)/supervise-wait-test
	$(B)/supervise-unreaped-test
	bash test/supervise-unreaped-integration.sh $(B)
	bash test/supervise-extra-test.sh $(B)
	$(B)/tgtest $(B)
	$(B)/conntest $(B)
	$(B)/owntest $(B)
	bash test/bmclear-test.sh $(B)
	bash test/install-test.sh $(B)
	bash test/own-crash-test.sh $(B)
	$(B)/xporttest $(B)
	$(B)/replaytest
	bash libicuda/test/handler_reach.sh
	$(DRIVER_FIXTURE_ENV) bash $(DRV_T)/run.sh $(B)
	bash test/record-roundtrip.sh $(B)
	$(MAKE) --no-print-directory test-toolchain
	$(MAKE) --no-print-directory test-shim

# the CUDA toolchain's own checks (docs/build.md): make clean's guard on a decoy tree, verify-cubins.sh's manifest and
# path checks, pins.env's key allowlist, fetch-firmware.sh against a private file:// mirror and its manifest against the driver's pins. No container runtime, no network, nothing outside a mktemp -d.
test-toolchain:
	bash toolchain/test/gate-test.sh
	SHIM_CUBIN_DIR="$(SHIM_CUBIN_DIR)" DRIVER_FIXTURE_DIR="$(DRIVER_FIXTURE_DIR)" bash toolchain/test/setup-test.sh
	bash test/make-clean-test.sh
	SHIM_CUBIN_DIR="$(SHIM_CUBIN_DIR)" DRIVER_FIXTURE_DIR="$(DRIVER_FIXTURE_DIR)" bash toolchain/test/output-roots-test.sh
	bash toolchain/test/verify-cubins-test.sh
	bash toolchain/test/pins-test.sh
	bash toolchain/test/fetch-firmware-test.sh
	bash toolchain/test/fetch-llama-test.sh
	bash toolchain/test/fetch-model-test.sh

# Run recursively so make propagates the caller's jobserver and flags.
gate:
	+@bash toolchain/gate.sh "$(MAKE)"
.PHONY: gate

# the latency table; BENCH_SCALE multiplies the iteration counts
bench: all
	$(B)/tgbench $(B) $(BENCH_SCALE) | tee $(B)/bench-results.md

# a decode-shaped stream (bench/decodebench.c): direct against through icudad, token by token; DECODE_ARGS are
# tokens, spinner threads and the gap in us (default 400 0 2000)
bench-decode: all
	$(B)/decodebench $(B) $(DECODE_ARGS)

# bench/real-readonly.sh end to end, against a mock standing in for the real server at a fake ${TMPDIR}tinygpu.sock
test-readonly: all
	bash test/readonly-script-test.sh $(B)

# test/card/kill-client.sh (the card fault test, roadmap 1a step 3) end to end on mocks: mock_tg at a fake
# ${TMPDIR}tinygpu.sock, card_fakeclient in place of macuda's client, stubs for iCuda's preflight and the process
# checks. Nothing here touches the real server's socket, TinyGPU.app or a macuda GPU tool.
test-own-isolation: $(B)/icudad $(B)/mock_tg $(B)/owntest
	bash test/own-isolation.sh $(B)

test-card-mock: all
	bash test/card/stage3-evidence-test.sh
	SHIM_CUBIN_DIR="$(SHIM_CUBIN_DIR)" bash test/card/kill-client-test.sh $(B)

# the recorder's round trip (docs/boot-trace.zh-TW.md): mock_tg through icudad, recorded, replayed (part of `make test`)
test-record: all
	bash test/record-roundtrip.sh $(B)

# Every test above (tgtest, conntest, owntest, test-readonly, test-card-mock, xporttest, replaytest), built with AddressSanitizer and UndefinedBehaviorSanitizer
# into build-asan/. mock_tg and icudad are built the same way, so the processes the tests spawn are instrumented too.
# Each run gets a fresh build-asan/san.XXXXXX. Every process writes any report there, and the target fails if one
# exists. UBSan does not recover. LeakSanitizer is not supported on this platform ("detect_leaks is not supported"),
# so leaks are not checked.
BA := build-asan
SAN := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
test-asan: verify-driver-fixtures
	$(MAKE) B=$(BA) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE $(SAN)" all
	@d=$$(mktemp -d $(abspath $(BA))/san.XXXXXX) && echo "test-asan: sanitizer reports go to $$d" && \
	export ASAN_OPTIONS=log_path=$$d/asan:abort_on_error=1 UBSAN_OPTIONS=log_path=$$d/ubsan:print_stacktrace=1:halt_on_error=1 && \
	bash test/owner-server-test.sh $(BA) && $(BA)/cold-test && $(BA)/cold-reap-test && python3 test/cold-integration.py $(BA) && $(BA)/supervise-wait-test && $(BA)/supervise-unreaped-test && bash test/supervise-unreaped-integration.sh $(BA) && bash test/supervise-extra-test.sh $(BA) && $(BA)/tgtest $(BA) && $(BA)/conntest $(BA) && $(BA)/owntest $(BA) && bash test/readonly-script-test.sh $(BA) && \
	bash test/bmclear-test.sh $(BA) && bash test/own-crash-test.sh $(BA) && \
	SHIM_CUBIN_DIR="$(SHIM_CUBIN_DIR)" bash test/card/kill-client-test.sh $(BA) && \
	$(BA)/xporttest $(BA) && $(BA)/replaytest && $(DRIVER_FIXTURE_ENV) bash $(DRV_T)/run.sh $(BA) && bash test/record-roundtrip.sh $(BA) && \
	$(MAKE) --no-print-directory B=$(BA) test-shim-run && \
	if [ -n "$$(ls -A $$d)" ]; then echo "test-asan: sanitizer reports:"; cat $$d/*; exit 1; fi && \
	echo "test-asan: no sanitizer report from any process"

# The transport's concurrency cases under ThreadSanitizer, into build/tsan (any report fails the case: halt_on_error).
# Only these: TSan defers asynchronous signals to its own sync points, which the crash-path cases measure.
BT := $(B)/tsan
test-tsan: verify-driver-fixtures
	$(MAKE) B=$(BT) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=thread" $(BT)/mock_tg $(BT)/xporttest $(BT)/replaytest
	TSAN_OPTIONS=halt_on_error=1 $(BT)/xporttest $(BT) threads null_threads waits_behind
	TSAN_OPTIONS=halt_on_error=1 $(BT)/replaytest threads
# module D (D-M6, D-H9): the exec's yielding waits under four threads and a retiring one, and the public API's null
# path under four threads
	$(MAKE) B=$(BT) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=thread" $(BT)/drv/test_exec_threads $(BT)/drv/test_null_threads
	TSAN_OPTIONS=halt_on_error=1 $(BT)/drv/test_exec_threads
	TINYNV_SOCKET= TSAN_OPTIONS=halt_on_error=1 $(BT)/drv/test_null_threads "$(DRIVER_FIXTURE_DIR)/spike/vecadd.sm86.cubin" 2>$(BT)/null_threads.log
# icudad's two threads (request side, reply side): the pipeline, teardown and signal cases of owntest, against an
# icudad built with TSan. Reports go to a fresh $(BT)/tsan.XXXXXX; the target fails if any process wrote one.
	$(MAKE) B=$(BT) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=thread" $(BT)/icudad $(BT)/owntest
	@d=$$(mktemp -d $(abspath $(BT))/tsan.XXXXXX) && echo "test-tsan: icudad's reports go to $$d" && \
	TSAN_OPTIONS=log_path=$$d/tsan:halt_on_error=1 $(BT)/owntest $(BT) pipe_order pipe_eof_next pipe_half_close pipe_drain_clear \
	  pipe_fault_fd pipe_fault_badstatus pipe_fault_mmiolen pipe_fault_stall eof_owed kill_mid_message drain_stall sigterm \
	  sig_hup sig_trap hup_wedged term_wedged_backoff dma_recycle term_wedged_cut reply_side_end recycle_confirm recycle_defer \
	  recycle_queued_refuse stats stats_off && \
	if [ -n "$$(ls -A $$d)" ]; then echo "test-tsan: ThreadSanitizer reports:"; cat $$d/*; exit 1; fi && \
	echo "test-tsan: no ThreadSanitizer report from icudad"
	$(MAKE) --no-print-directory test-shim-tsan

# clang's static analyzer over common/, icudad/ and libicuda/src/. It exits 0 on findings, so the target fails on any output instead.
# Then the driver (libicuda/src/{drv,bringup,exec}): the findings macuda's own files already had are listed in
# libicuda/test/drv/analyze-baseline-{C,D}.txt, and analyze.sh fails on any other, or on a listed one that is gone.
analyze:
	@out=$$(for f in common/*.c icudad/*.c libicuda/src/*.c; do clang --analyze -std=c11 -D_DARWIN_C_SOURCE $(DRV_INC) -Xanalyzer -analyzer-output=text -o /dev/null $$f 2>&1; done); \
	if [ -n "$$out" ]; then echo "$$out"; exit 1; fi; echo "analyze: clang --analyze reports nothing for:" common/*.c icudad/*.c libicuda/src/*.c
	@bash $(DRV_T)/analyze.sh -std=c11 -D_DARWIN_C_SOURCE $(TENSOR_ANALYZE_FLAG) $(DRV_INC) -- $(DRV_G) $(DRV_C) $(DRV_D)
	@$(MAKE) --no-print-directory analyze-shim

# Removes the output directory, which is pure output (the CUDA toolchain's sources are in toolchain/, its outputs go
# to build/cuda). Refuses a B that is empty, absolute, "." or "..", climbs out of the tree, starts with "-", or holds
# files git tracks (test/make-clean-test.sh).
clean:
	@b='$(B)'; case "$$b" in ''|/*|.|./|..|../*|*/..|*/../*|*/.|*/./*|-*) \
	  echo "clean: refusing B='$$b' (must be a relative directory inside this tree)" >&2; exit 1;; esac; \
	if [ -n "$$(git ls-files -- "$$b" 2>/dev/null)" ]; then echo "clean: refusing B='$$b': git tracks files under it" >&2; exit 1; fi; \
	echo "rm -rf -- $$b"; rm -rf -- "$$b"

.PHONY: all libicuda drv-tests fuzz-d test test-record test-toolchain test-red test-xport-red test-tsan test-asan analyze test-readonly test-card-mock bench bench-decode clean

# module E: the CUDA runtime and cuBLAS shims (libicudart.a, libicublas.a) and their tests. A hard include for every
# goal but `clean`, so a checkout without shim/shim.mk stops here (shim/test/makefile-guard.sh); `clean` alone does not
# need it (test/make-clean-test.sh runs it in a tree holding only this Makefile).
ifneq ($(filter-out clean,$(or $(MAKECMDGOALS),all)),)
include shim/shim.mk
else
-include shim/shim.mk
endif

# Offline DriverKit state and safety ordering; no hardware or sockets.
test-dext:
	$(MAKE) -C dext test

.PHONY: test-dext
