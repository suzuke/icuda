CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE
B := build
COMMON := common/tg.c
COMMON_H := common/tg.h common/tgc.h

all: $(B)/icudad $(B)/mock_tg $(B)/tgbench $(B)/tgtest $(B)/robench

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

# the red tests on the OLD client layer (tg.c's blocking loops, tgc.c's rpc): passes only when every case marked RED
# fails there and every case marked GREEN passes (test/conntest.c)
$(B)/conntest-old: test/conntest.c common/tgc.c common/tg_conn.h $(COMMON) $(COMMON_H) | $(B)
	$(CC) $(CFLAGS) -DCONNTEST_OLD_ONLY -o $@ test/conntest.c common/tgc.c $(COMMON) -lpthread

test-red: $(B)/mock_tg $(B)/conntest-old
	$(B)/conntest-old $(B) --old

# the correctness test: prints "N checks run, F failed" and fails unless F is 0 and N is not
test: all
	$(B)/tgtest $(B)

# the latency table; BENCH_SCALE multiplies the iteration counts
bench: all
	$(B)/tgbench $(B) $(BENCH_SCALE) | tee $(B)/bench-results.md

# bench/real-readonly.sh end to end, against a mock standing in for the real server at a fake ${TMPDIR}tinygpu.sock
test-readonly: all
	bash test/readonly-script-test.sh $(B)

clean:
	rm -rf $(B)

.PHONY: all test test-red test-readonly bench clean
