CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE
B := build
COMMON := common/tg.c
COMMON_H := common/tg.h common/tgc.h
CONN := common/tg_conn.c
CONN_H := common/tg_conn.h

ICD := $(wildcard libicuda/src/*.c)
ICD_H := $(wildcard libicuda/include/*.h libicuda/src/*.h)

all: verify-shim-cubins
all: $(B)/icudad $(B)/icuda-cold $(B)/cold-test $(B)/cold-reap-test $(B)/cold-fake $(B)/mock_tg $(B)/tgbench $(B)/decodebench $(B)/tgtest $(B)/robench $(B)/conntest $(B)/xporttest $(B)/replaytest $(B)/owntest $(B)/card_fakeclient $(B)/bootrec $(B)/icuda-supervise-watchfail $(B)/icuda-supervise-status-seed $(B)/icudad-reconnect-fail $(B)/supervise-wait-test $(B)/supervise-unreaped-test $(B)/icuda-supervise-unreaped-inject \
     libicuda drv-tests $(B)/libicudart.a $(B)/libicublas.a shim


# libicuda's driver: macuda's libtinynv ported onto the transport (libicuda/docs/port-status.md)
DRV_INC := -Ilibicuda/include -Ilibicuda/src/drv -Ilibicuda/src/bringup -Ilibicuda/src/exec
DRV_H := $(wildcard libicuda/include/*.h libicuda/src/*.h libicuda/src/drv/*.h libicuda/src/bringup/*.h libicuda/src/exec/*.h)

DRV_G := $(wildcard libicuda/src/drv/*.c)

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

DRV_D := $(wildcard libicuda/src/exec/*.c)

LIB_SRC := $(ICD) $(CONN) $(COMMON) $(DRV_G) $(DRV_C) $(DRV_D)
LIB_OBJ := $(patsubst %.c,$(B)/obj/%.o,$(LIB_SRC))


$(B)/tensor-mode.stamp: FORCE
	@mkdir -p $(@D); echo '$(TENSOR_UNLOCK)' | cmp -s - $@ || echo '$(TENSOR_UNLOCK)' > $@
$(LIB_OBJ): $(B)/tensor-mode.stamp
$(B)/obj/%.o: %.c $(DRV_H) $(CONN_H) $(COMMON_H)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(DRV_INC) $(OBJ_DEFS) -c $< -o $@


ICUDA_BUILD_ID := $(shell git describe --always --dirty --abbrev=12 2>/dev/null || echo nogit)
$(B)/build-id.stamp: FORCE
	@mkdir -p $(@D); echo '$(ICUDA_BUILD_ID)' | cmp -s - $@ || echo '$(ICUDA_BUILD_ID)' > $@
$(B)/obj/libicuda/src/drv/build_id.o: $(B)/build-id.stamp
$(B)/obj/libicuda/src/drv/build_id.o: OBJ_DEFS = -DTINYNV_BUILD_ID='"icuda $(ICUDA_BUILD_ID)"'
FORCE:
.PHONY: FORCE

$(B)/libicuda.a: $(LIB_OBJ)
	ar rcs $@.tmp $^ && mv $@.tmp $@
libicuda: $(B)/libicuda.a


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

DRV_TESTS += test_gspq test_image_bounds test_parsers test_mm_bounds test_bringup_checks


FUZZ_CC ?= /opt/homebrew/opt/llvm/bin/clang
FUZZ_SECONDS ?= 60
FUZZ_TARGETS := fuzz_fwsec fuzz_elf fuzz_booter fuzz_bl fuzz_gspq fuzz_seq fuzz_pt fuzz_sha fuzz_image
fuzz-c:
	FUZZ_CC="$(FUZZ_CC)" DRV_INC="$(DRV_INC)" bash libicuda/test/fuzz/run.sh $(abspath $(B))/fuzz $(FUZZ_SECONDS) $(FUZZ_TARGETS)
.PHONY: fuzz-c

drv-tests: $(addprefix $(B)/drv/,$(DRV_TESTS))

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


BF := build-fuzz
FUZZ_N ?= 100000
FUZZ_LF_RUNS ?= 200000
LLVM_CC ?= /opt/homebrew/opt/llvm/bin/clang
FUZZ_D := fuzz_cubin fuzz_tlsf fuzz_qmd
FUZZ_SEED_LIST := $(BF)/seeds.txt
FUZZ_ENV := UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 ASAN_OPTIONS=abort_on_error=1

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


OWN_BIN := $(B)/icuda-bmclear $(B)/icuda-supervise
all: $(OWN_BIN)
all: $(B)/icuda-supervise-owner-test $(B)/FakeTinyGPU $(B)/owner-hold-client
$(B)/icuda-bmclear: icudad/bmclear.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ icudad/bmclear.c $(CONN) $(COMMON)
$(B)/icuda-supervise: icudad/supervise.c icudad/server_owner.inc $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ icudad/supervise.c $(COMMON)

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

test-bmclear: all
	bash test/bmclear-test.sh $(B)

test-install: all
	bash test/install-test.sh $(B)


test-own-crash: all
	bash test/own-crash-test.sh $(B)

OWN_PREV := c9bf8b1
OWN_RED := term_wedged_cut readonly_wedged_cut reply_side_end recycle_defer recycle_confirm recycle_queued_refuse recycle_queued_term confirm_start reset_joblog reset_joblog_err reset_joblog_burst reset_joblog_gone reset_joblog_term reset_joblog_dead reset_joblog_held_term reset_joblog_held_gone reset_joblog_unsent reset_joblog_unsent_batch
OWN_COLD_PREV := cd38c00
OWN_COLD_RED := reset_joblog_cold
$(B)/icudad-prev: | $(B)
	rm -rf $(B)/icudad-prev.src && mkdir -p $(B)/icudad-prev.src/icudad $(B)/icudad-prev.src/common
	git show $(OWN_PREV):icudad/icudad.c > $(B)/icudad-prev.src/icudad/icudad.c
	for f in tg.c tg.h tg_conn.c tg_conn.h; do git show $(OWN_PREV):common/$$f > $(B)/icudad-prev.src/common/$$f; done
	$(CC) $(CFLAGS) -o $@ $(B)/icudad-prev.src/icudad/icudad.c $(B)/icudad-prev.src/common/tg_conn.c $(B)/icudad-prev.src/common/tg.c
$(B)/icudad-cold-prev: | $(B)
	rm -rf $(B)/icudad-cold-prev.src && mkdir -p $(B)/icudad-cold-prev.src/icudad $(B)/icudad-cold-prev.src/common
	git show $(OWN_COLD_PREV):icudad/icudad.c > $(B)/icudad-cold-prev.src/icudad/icudad.c
	for f in tg.c tg.h tg_conn.c tg_conn.h; do git show $(OWN_COLD_PREV):common/$$f > $(B)/icudad-cold-prev.src/common/$$f; done
	$(CC) $(CFLAGS) -o $@ $(B)/icudad-cold-prev.src/icudad/icudad.c $(B)/icudad-cold-prev.src/common/tg_conn.c $(B)/icudad-cold-prev.src/common/tg.c
test-red-own: $(B)/mock_tg $(B)/owntest $(B)/cold-fake $(B)/icudad-prev $(B)/icudad-cold-prev
	$(B)/owntest $(B) --old $(B)/icudad-prev $(OWN_RED)
	$(B)/owntest $(B) --old $(B)/icudad-cold-prev $(OWN_COLD_RED)
.PHONY: test-bmclear test-install test-own-crash test-red-own


$(B)/card_fakeclient: test/card/fakeclient.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/card/fakeclient.c common/tgc.c $(COMMON)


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


$(B)/xport-null.o: libicuda/src/pci_null.c $(ICD_H) | $(B)
	$(CC) $(CFLAGS) -Dmmap=icd_test_mmap -c $< -o $@
$(B)/xporttest: libicuda/test/xporttest.c $(ICD) $(ICD_H) $(B)/xport-null.o common/tgc.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ libicuda/test/xporttest.c $(filter-out libicuda/src/pci_null.c,$(ICD)) $(B)/xport-null.o common/tgc.c $(CONN) $(COMMON) -lpthread

$(B)/replaytest: libicuda/test/replaytest.c libicuda/test/self-replay-check.h $(ICD) $(ICD_H) common/tgc.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ libicuda/test/replaytest.c $(ICD) common/tgc.c $(CONN) $(COMMON) -lpthread


$(B)/conntest-old: test/conntest.c common/tgc.c common/tg_conn.h $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -DCONNTEST_OLD_ONLY -o $@ test/conntest.c common/tgc.c $(COMMON) -lpthread


P0 := 2d86c5b
$(B)/icudad-p0: $(COMMON) $(COMMON_H) | $(B)
	git show $(P0):icudad/icudad.c > $(B)/icudad-p0.c
	$(CC) $(CFLAGS) -o $@ $(B)/icudad-p0.c $(COMMON) -lpthread


test-red: $(B)/mock_tg $(B)/conntest-old $(B)/owntest $(B)/icudad-p0
	$(B)/conntest-old $(B) --old
	$(B)/owntest $(B) --old $(B)/icudad-p0


MACUDA_PIN := $(shell sed -n 's/^ICUDA_MACUDA_COMMIT=//p' toolchain/pins.env)
MACUDA_SHORT := $(shell printf '%.12s' '$(MACUDA_PIN)')
MACUDA_BASELINE := $(B)/macuda-$(MACUDA_SHORT)
MACUDA_STAMP := $(MACUDA_BASELINE)/.archived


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


test: verify-driver-fixtures all
	bash test/pgrep-pattern-test.sh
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
	bash test/serve-test.sh
	bash test/icuda-cli-test.sh
	bash test/sd-run-test.sh
	bash test/sd-compare-test.sh
	$(B)/xporttest $(B)
	$(B)/replaytest
	bash libicuda/test/handler_reach.sh
	$(DRIVER_FIXTURE_ENV) bash $(DRV_T)/run.sh $(B)
	bash libicuda/test/alloc_path.sh $(B)/obj/libicuda/src/drv/tinynv.o
	bash test/record-roundtrip.sh $(B)
	$(MAKE) --no-print-directory test-toolchain
	$(MAKE) --no-print-directory test-shim


test-toolchain:
	bash toolchain/test/gate-test.sh
	SHIM_CUBIN_DIR="$(SHIM_CUBIN_DIR)" DRIVER_FIXTURE_DIR="$(DRIVER_FIXTURE_DIR)" bash toolchain/test/setup-test.sh
	bash test/make-clean-test.sh
	SHIM_CUBIN_DIR="$(SHIM_CUBIN_DIR)" DRIVER_FIXTURE_DIR="$(DRIVER_FIXTURE_DIR)" bash toolchain/test/output-roots-test.sh
	bash toolchain/test/verify-cubins-test.sh
	bash toolchain/test/pins-test.sh
	bash toolchain/test/fetch-firmware-test.sh
	bash toolchain/test/fetch-llama-test.sh
	bash toolchain/test/sd-test.sh
	bash toolchain/test/fetch-model-test.sh
	bash toolchain/test/fetch-llmc-test.sh
	bash toolchain/test/build-llmc-test.sh
	bash toolchain/test/clock-t-test.sh


test-clock-t:
	ICUDA_CUDA_HOME="$(abspath $(CUDA_INC)/..)" bash toolchain/test/clock-t-test.sh --nvcc


gate:
	+@bash toolchain/gate.sh "$(MAKE)"
.PHONY: gate


bench: all
	$(B)/tgbench $(B) $(BENCH_SCALE) | tee $(B)/bench-results.md


bench-decode: all
	$(B)/decodebench $(B) $(DECODE_ARGS)


test-readonly: all
	bash test/readonly-script-test.sh $(B)


test-own-isolation: $(B)/icudad $(B)/mock_tg $(B)/owntest $(B)/cold-fake
	bash test/own-isolation.sh $(B)

test-card-mock: all
	bash test/card/stage3-evidence-test.sh
	SHIM_CUBIN_DIR="$(SHIM_CUBIN_DIR)" bash test/card/kill-client-test.sh $(B)


test-record: all
	bash test/record-roundtrip.sh $(B)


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


BT := $(B)/tsan
test-tsan: verify-driver-fixtures
	$(MAKE) B=$(BT) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=thread" $(BT)/mock_tg $(BT)/xporttest $(BT)/replaytest
	TSAN_OPTIONS=halt_on_error=1 $(BT)/xporttest $(BT) threads null_threads waits_behind
	TSAN_OPTIONS=halt_on_error=1 $(BT)/replaytest threads


	$(MAKE) B=$(BT) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=thread" $(BT)/drv/test_exec_threads $(BT)/drv/test_null_threads
	TSAN_OPTIONS=halt_on_error=1 $(BT)/drv/test_exec_threads
	TINYNV_SOCKET= TSAN_OPTIONS=halt_on_error=1 $(BT)/drv/test_null_threads "$(DRIVER_FIXTURE_DIR)/spike/vecadd.sm86.cubin" 2>$(BT)/null_threads.log
	TINYNV_SOCKET= TSAN_OPTIONS=halt_on_error=1 $(BT)/drv/test_null_threads "$(DRIVER_FIXTURE_DIR)/spike/vecadd.sm86.cubin" unload 2>$(BT)/null_threads_unload.log


	$(MAKE) B=$(BT) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=thread" $(BT)/icudad $(BT)/owntest $(BT)/cold-fake
	@d=$$(mktemp -d $(abspath $(BT))/tsan.XXXXXX) && echo "test-tsan: icudad's reports go to $$d" && \
	TSAN_OPTIONS=log_path=$$d/tsan:halt_on_error=1 $(BT)/owntest $(BT) pipe_order pipe_eof_next pipe_half_close pipe_drain_clear \
	  pipe_fault_fd pipe_fault_badstatus pipe_fault_mmiolen pipe_fault_stall eof_owed kill_mid_message drain_stall sigterm \
	  sig_hup sig_trap hup_wedged term_wedged_backoff dma_recycle term_wedged_cut reply_side_end recycle_confirm recycle_defer \
	  recycle_queued_refuse stats stats_off reset_joblog reset_joblog_err reset_joblog_burst reset_joblog_gone reset_joblog_term \
  reset_joblog_dead reset_joblog_held_term reset_joblog_held_gone reset_joblog_unsent reset_joblog_unsent_batch reset_joblog_cold && \
	if [ -n "$$(ls -A $$d)" ]; then echo "test-tsan: ThreadSanitizer reports:"; cat $$d/*; exit 1; fi && \
	echo "test-tsan: no ThreadSanitizer report from icudad"
	$(MAKE) --no-print-directory test-shim-tsan


analyze:
	@out=$$(for f in common/*.c icudad/*.c libicuda/src/*.c; do clang --analyze -std=c11 -D_DARWIN_C_SOURCE $(DRV_INC) -Xanalyzer -analyzer-output=text -o /dev/null $$f 2>&1; done); \
	if [ -n "$$out" ]; then echo "$$out"; exit 1; fi; echo "analyze: clang --analyze reports nothing for:" common/*.c icudad/*.c libicuda/src/*.c
	@bash $(DRV_T)/analyze.sh -std=c11 -D_DARWIN_C_SOURCE $(TENSOR_ANALYZE_FLAG) $(DRV_INC) -- $(DRV_G) $(DRV_C) $(DRV_D)
	@$(MAKE) --no-print-directory analyze-shim


clean:
	@b='$(B)'; case "$$b" in ''|/*|.|./|..|../*|*/..|*/../*|*/.|*/./*|-*) \
	  echo "clean: refusing B='$$b' (must be a relative directory inside this tree)" >&2; exit 1;; esac; \
	if [ -n "$$(git ls-files -- "$$b" 2>/dev/null)" ]; then echo "clean: refusing B='$$b': git tracks files under it" >&2; exit 1; fi; \
	echo "rm -rf -- $$b"; rm -rf -- "$$b"

.PHONY: all libicuda drv-tests fuzz-d test test-record test-toolchain test-clock-t test-red test-xport-red test-tsan test-asan analyze test-readonly test-card-mock bench bench-decode clean


ifneq ($(filter-out clean,$(or $(MAKECMDGOALS),all)),)
include shim/shim.mk
else
-include shim/shim.mk
endif


test-dext:
	$(MAKE) -C dext test

.PHONY: test-dext
