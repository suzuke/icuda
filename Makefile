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

all: $(B)/icudad $(B)/mock_tg $(B)/tgbench $(B)/tgtest $(B)/robench $(B)/conntest $(B)/xporttest $(B)/replaytest

$(B):
	mkdir -p $(B)

$(B)/icudad: icudad/icudad.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ icudad/icudad.c $(COMMON) -lpthread

$(B)/mock_tg: mock/mock_tg.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ mock/mock_tg.c $(COMMON)

$(B)/tgbench: bench/tgbench.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ bench/tgbench.c common/tgc.c $(COMMON)

$(B)/robench: bench/robench.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ bench/robench.c common/tgc.c $(COMMON)

$(B)/tgtest: test/tgtest.c common/tgc.c $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -o $@ test/tgtest.c common/tgc.c $(COMMON)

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

test-red: $(B)/mock_tg $(B)/conntest-old
	$(B)/conntest-old $(B) --old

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
# The cases added for the review of 9a7671f, run on libicuda as it was at PREV (git archive into $(B)/prev): each must
# fail there on its own.
PREV ?= 9a7671f
PREV_XPORT := sig_writer_other sig_writer_blocked threads null_threads waits_behind
PREV_REPLAY := dma_small num_space threads
$(B)/prev/.copied: | $(B)
	rm -rf $(B)/prev && mkdir -p $(B)/prev && git archive $(PREV) libicuda common | tar -x -C $(B)/prev
	git log -1 --format='libicuda %h %s' $(PREV) > $@
$(B)/xporttest-prev: libicuda/test/xporttest.c $(B)/prev/.copied
	$(CC) $(CFLAGS) -o $@ libicuda/test/xporttest.c $(B)/prev/libicuda/src/*.c $(B)/prev/common/tgc.c $(B)/prev/common/tg_conn.c \
	  $(B)/prev/common/tg.c -lpthread
$(B)/replaytest-prev: libicuda/test/replaytest.c $(B)/prev/.copied
	$(CC) $(CFLAGS) -o $@ libicuda/test/replaytest.c $(B)/prev/libicuda/src/*.c $(B)/prev/common/tgc.c $(B)/prev/common/tg_conn.c \
	  $(B)/prev/common/tg.c -lpthread
test-xport-red: $(B)/mock_tg $(B)/xporttest-old $(B)/replaytest-old $(B)/xporttest-prev $(B)/replaytest-prev
	@cat $(B)/prev/.copied
	@for c in $(PREV_XPORT); do if $(B)/xporttest-prev $(B) $$c >$(B)/prev/$$c.txt 2>&1; then \
	  echo "test-xport-red: $$c PASSED on $(PREV): NOT AS EXPECTED"; exit 1; else echo "test-xport-red: $$c is RED on $(PREV)"; fi; done
	@for c in $(PREV_REPLAY); do if $(B)/replaytest-prev $$c >$(B)/prev/r-$$c.txt 2>&1; then \
	  echo "test-xport-red: replay $$c PASSED on $(PREV): NOT AS EXPECTED"; exit 1; else echo "test-xport-red: replay $$c is RED on $(PREV)"; fi; done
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
	$(B)/xporttest $(B)
	$(B)/replaytest
	bash libicuda/test/handler_reach.sh

# the latency table; BENCH_SCALE multiplies the iteration counts
bench: all
	$(B)/tgbench $(B) $(BENCH_SCALE) | tee $(B)/bench-results.md

# bench/real-readonly.sh end to end, against a mock standing in for the real server at a fake ${TMPDIR}tinygpu.sock
test-readonly: all
	bash test/readonly-script-test.sh $(B)

# Every test above (tgtest, conntest, test-readonly, xporttest, replaytest), built with AddressSanitizer and UndefinedBehaviorSanitizer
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
	$(BA)/tgtest $(BA) && $(BA)/conntest $(BA) && bash test/readonly-script-test.sh $(BA) && \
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

# clang's static analyzer over common/ and libicuda/src/. It exits 0 on findings, so the target fails on any output instead.
analyze:
	@out=$$(for f in common/*.c libicuda/src/*.c; do clang --analyze -std=c11 -D_DARWIN_C_SOURCE -Xanalyzer -analyzer-output=text -o /dev/null $$f 2>&1; done); \
	if [ -n "$$out" ]; then echo "$$out"; exit 1; fi; echo "analyze: clang --analyze reports nothing for:" common/*.c libicuda/src/*.c

clean:
	rm -rf $(B)

.PHONY: all test test-red test-xport-red test-tsan test-asan analyze test-readonly bench clean
