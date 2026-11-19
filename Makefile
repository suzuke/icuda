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

all: $(B)/icudad $(B)/mock_tg $(B)/tgbench $(B)/tgtest $(B)/robench $(B)/conntest $(B)/xporttest $(B)/replaytest $(B)/owntest $(B)/card_fakeclient

$(B):
	mkdir -p $(B)

$(B)/icudad: icudad/icudad.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ icudad/icudad.c $(CONN) $(COMMON)

$(B)/mock_tg: mock/mock_tg.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ mock/mock_tg.c $(COMMON)

$(B)/tgbench: bench/tgbench.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ bench/tgbench.c common/tgc.c $(COMMON)

$(B)/robench: bench/robench.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ bench/robench.c common/tgc.c $(COMMON)

$(B)/tgtest: test/tgtest.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/tgtest.c common/tgc.c $(COMMON)

$(B)/owntest: test/owntest.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/owntest.c common/tgc.c $(COMMON)

# the card fault test's stand-in for macuda's client (test/card/fakeclient.c), for the mock rehearsal only
$(B)/card_fakeclient: test/card/fakeclient.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/card/fakeclient.c common/tgc.c $(COMMON)

$(B)/conntest: test/conntest.c common/tgc.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/conntest.c common/tgc.c $(CONN) $(COMMON) -lpthread

$(B)/xporttest: libicuda/test/xporttest.c $(ICD) $(ICD_H) common/tgc.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ libicuda/test/xporttest.c $(ICD) common/tgc.c $(CONN) $(COMMON) -lpthread

$(B)/replaytest: libicuda/test/replaytest.c $(ICD) $(ICD_H) common/tgc.c $(CONN) $(CONN_H) $(COMMON) $(COMMON_H) | $(B)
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
MACUDA ?= $(abspath ../macuda)
MOLD := $(B)/macuda-old
MSRC := cuda-shim/libtinynv
MFLAGS := -std=c11 -g -O1 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -Wno-unused-parameter \
          -I$(MOLD)/include -I$(MOLD)/cuda-shim/include -I$(MOLD)/src -DTINYNV_BMCLEAR_DEFAULT=\"/nonexistent/tinynv-bmclear\"
$(MOLD)/.copied: | $(B)
	rm -rf $(MOLD) && mkdir -p $(MOLD)/src $(MOLD)/include $(MOLD)/cuda-shim/include
	cp $(MACUDA)/$(MSRC)/src/*.c $(MACUDA)/$(MSRC)/src/*.h $(MOLD)/src/
	cp $(MACUDA)/$(MSRC)/include/*.h $(MOLD)/include/
	-cp $(MACUDA)/cuda-shim/include/*.h $(MOLD)/cuda-shim/include/ 2>/dev/null
	git -C $(MACUDA) log -1 --format='macuda %h %s' > $@
$(B)/xporttest-old: libicuda/test/xporttest.c $(MOLD)/.copied common/tgc.c $(COMMON) $(COMMON_H)
	$(CC) $(MFLAGS) -DXPORT_OLD -o $@ libicuda/test/xporttest.c $(MOLD)/src/pci_tinygpu.c $(MOLD)/src/err.c common/tgc.c $(COMMON) -lpthread
$(B)/replaytest-old: libicuda/test/replaytest.c $(MOLD)/.copied common/tgc.c $(COMMON) $(COMMON_H)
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
test-xport-red: $(B)/mock_tg $(B)/xporttest-old $(B)/replaytest-old
	CC="$(CC)" CFLAGS="$(CFLAGS)" bash libicuda/test/red_prev.sh $(B) $(RED1) "$(RED1_XPORT)" "$(RED1_REPLAY)"
	CC="$(CC)" CFLAGS="$(CFLAGS)" bash libicuda/test/red_prev.sh $(B) $(RED2) "$(RED2_XPORT)" "$(RED2_REPLAY)"
	@cat $(MOLD)/.copied
	$(B)/xporttest-old $(B) --old
	ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=0 $(B)/replaytest-old --old
	@if bash libicuda/test/handler_reach.sh $(MOLD)/src/tinynv.c quiesce_and_continue -I$(MOLD)/include -I$(MOLD)/cuda-shim/include \
	  -I$(MOLD)/src -D_DEFAULT_SOURCE >$(B)/handler-reach-old.txt 2>&1; then cat $(B)/handler-reach-old.txt; \
	  echo "test-xport-red: macuda's handler passed the reachability check: NOT AS EXPECTED"; exit 1; \
	else cat $(B)/handler-reach-old.txt; echo "test-xport-red: handler_reach is RED on macuda's handler, as expected"; fi

# the correctness test: prints "N checks run, F failed" and fails unless F is 0 and N is not
test: all
	$(B)/tgtest $(B)
	$(B)/conntest $(B)
	$(B)/owntest $(B)
	$(B)/xporttest $(B)
	$(B)/replaytest
	bash libicuda/test/handler_reach.sh
	$(MAKE) --no-print-directory test-toolchain

# the CUDA toolchain's own checks (docs/build.md): make clean's guard on a decoy tree, verify-cubins.sh's manifest and
# path checks, pins.env's key allowlist. No container runtime, no network, nothing outside a mktemp -d.
test-toolchain:
	bash test/make-clean-test.sh
	bash toolchain/test/verify-cubins-test.sh
	bash toolchain/test/pins-test.sh

# the latency table; BENCH_SCALE multiplies the iteration counts
bench: all
	$(B)/tgbench $(B) $(BENCH_SCALE) | tee $(B)/bench-results.md

# bench/real-readonly.sh end to end, against a mock standing in for the real server at a fake ${TMPDIR}tinygpu.sock
test-readonly: all
	bash test/readonly-script-test.sh $(B)

# test/card/kill-client.sh (the card fault test, roadmap 1a step 3) end to end on mocks: mock_tg at a fake
# ${TMPDIR}tinygpu.sock, card_fakeclient in place of macuda's client, stubs for macuda's preflight and the process
# checks. Nothing here touches the real server's socket, TinyGPU.app or a macuda GPU tool.
test-card-mock: all
	bash test/card/kill-client-test.sh $(B)

# Every test above (tgtest, conntest, owntest, test-readonly, test-card-mock, xporttest, replaytest), built with AddressSanitizer and UndefinedBehaviorSanitizer
# into build-asan/. mock_tg and icudad are built the same way, so the processes the tests spawn are instrumented too.
# Each run gets a fresh build-asan/san.XXXXXX. Every process writes any report there, and the target fails if one
# exists. UBSan does not recover. LeakSanitizer is not supported on this platform ("detect_leaks is not supported"),
# so leaks are not checked.
BA := build-asan
SAN := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
test-asan:
	$(MAKE) B=$(BA) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE $(SAN)" all
	@d=$$(mktemp -d $(abspath $(BA))/san.XXXXXX) && echo "test-asan: sanitizer reports go to $$d" && \
	export ASAN_OPTIONS=log_path=$$d/asan:abort_on_error=1 UBSAN_OPTIONS=log_path=$$d/ubsan:print_stacktrace=1:halt_on_error=1 && \
	$(BA)/tgtest $(BA) && $(BA)/conntest $(BA) && $(BA)/owntest $(BA) && bash test/readonly-script-test.sh $(BA) && \
	bash test/card/kill-client-test.sh $(BA) && \
	$(BA)/xporttest $(BA) && $(BA)/replaytest && \
	if [ -n "$$(ls -A $$d)" ]; then echo "test-asan: sanitizer reports:"; cat $$d/*; exit 1; fi && \
	echo "test-asan: no sanitizer report from any process"

# The transport's concurrency cases under ThreadSanitizer, into build/tsan (any report fails the case: halt_on_error).
# Only these: TSan defers asynchronous signals to its own sync points, which the crash-path cases measure.
BT := $(B)/tsan
test-tsan:
	$(MAKE) B=$(BT) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=thread" $(BT)/mock_tg $(BT)/xporttest $(BT)/replaytest
	TSAN_OPTIONS=halt_on_error=1 $(BT)/xporttest $(BT) threads null_threads waits_behind
	TSAN_OPTIONS=halt_on_error=1 $(BT)/replaytest threads
# icudad's two threads (request side, reply side): the pipeline, teardown and signal cases of owntest, against an
# icudad built with TSan. Reports go to a fresh $(BT)/tsan.XXXXXX; the target fails if any process wrote one.
	$(MAKE) B=$(BT) CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=thread" $(BT)/icudad $(BT)/owntest
	@d=$$(mktemp -d $(abspath $(BT))/tsan.XXXXXX) && echo "test-tsan: icudad's reports go to $$d" && \
	TSAN_OPTIONS=log_path=$$d/tsan:halt_on_error=1 $(BT)/owntest $(BT) pipe_order pipe_eof_next pipe_half_close pipe_drain_clear \
	  pipe_fault_fd pipe_fault_badstatus pipe_fault_mmiolen pipe_fault_stall eof_owed kill_mid_message drain_stall sigterm \
	  sig_hup sig_trap hup_wedged term_wedged_backoff dma_recycle recycle_queued && \
	if [ -n "$$(ls -A $$d)" ]; then echo "test-tsan: ThreadSanitizer reports:"; cat $$d/*; exit 1; fi && \
	echo "test-tsan: no ThreadSanitizer report from icudad"

# clang's static analyzer over common/, icudad/ and libicuda/src/. It exits 0 on findings, so the target fails on any output instead.
analyze:
	@out=$$(for f in common/*.c icudad/*.c libicuda/src/*.c; do clang --analyze -std=c11 -D_DARWIN_C_SOURCE -Xanalyzer -analyzer-output=text -o /dev/null $$f 2>&1; done); \
	if [ -n "$$out" ]; then echo "$$out"; exit 1; fi; echo "analyze: clang --analyze reports nothing for:" common/*.c icudad/*.c libicuda/src/*.c

# Removes the output directory, which is pure output (the CUDA toolchain's sources are in toolchain/, its outputs go
# to build/cuda). Refuses a B that is empty, absolute, "." or "..", climbs out of the tree, starts with "-", or holds
# files git tracks (test/make-clean-test.sh).
clean:
	@b='$(B)'; case "$$b" in ''|/*|.|./|..|../*|*/..|*/../*|*/.|*/./*|-*) \
	  echo "clean: refusing B='$$b' (must be a relative directory inside this tree)" >&2; exit 1;; esac; \
	if [ -n "$$(git ls-files -- "$$b" 2>/dev/null)" ]; then echo "clean: refusing B='$$b': git tracks files under it" >&2; exit 1; fi; \
	echo "rm -rf -- $$b"; rm -rf -- "$$b"

.PHONY: all test test-toolchain test-red test-xport-red test-tsan test-asan analyze test-readonly test-card-mock bench clean
