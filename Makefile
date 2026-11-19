CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE
B := build
COMMON := common/tg.c
COMMON_H := common/tg.h common/tgc.h
CONN := common/tg_conn.c
CONN_H := common/tg_conn.h

all: $(B)/icudad $(B)/mock_tg $(B)/tgbench $(B)/tgtest $(B)/robench $(B)/conntest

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

# the red tests on the OLD client layer (tg.c's blocking loops, tgc.c's rpc): passes only when every case marked RED
# fails there and every case marked GREEN passes (test/conntest.c)
$(B)/conntest-old: test/conntest.c common/tgc.c common/tg_conn.h $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -DCONNTEST_OLD_ONLY -o $@ test/conntest.c common/tgc.c $(COMMON) -lpthread

test-red: $(B)/mock_tg $(B)/conntest-old
	$(B)/conntest-old $(B) --old

# the correctness test: prints "N checks run, F failed" and fails unless F is 0 and N is not
test: all
	$(B)/tgtest $(B)
	$(B)/conntest $(B)

# the latency table; BENCH_SCALE multiplies the iteration counts
bench: all
	$(B)/tgbench $(B) $(BENCH_SCALE) | tee $(B)/bench-results.md

# bench/real-readonly.sh end to end, against a mock standing in for the real server at a fake ${TMPDIR}tinygpu.sock
test-readonly: all
	bash test/readonly-script-test.sh $(B)

# Every test above (tgtest, conntest, test-readonly), built with AddressSanitizer and UndefinedBehaviorSanitizer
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
	if [ -n "$$(ls -A $$d)" ]; then echo "test-asan: sanitizer reports:"; cat $$d/*; exit 1; fi && \
	echo "test-asan: no sanitizer report from any process"

# clang's static analyzer over common/. It exits 0 on findings, so the target fails on any output instead.
analyze:
	@out=$$(for f in common/*.c; do clang --analyze -std=c11 -D_DARWIN_C_SOURCE -Xanalyzer -analyzer-output=text -o /dev/null $$f 2>&1; done); \
	if [ -n "$$out" ]; then echo "$$out"; exit 1; fi; echo "analyze: clang --analyze reports nothing for:" common/*.c

clean:
	rm -rf $(B)

.PHONY: all test test-red test-asan analyze test-readonly bench clean
