// replaytest: the replay backend (src/pci_replay.c) and its trace parser, bounded (audit L13, test gap 23
// replay_parser_fuzz). Functional cases, then malformed traces aimed at what macuda's parser took on trust, then a seeded
// random fuzz of whole traces driven through the API. Under `make test-asan` any out-of-bounds access is a report.
//
// Two clients, one case list, as xporttest.c: NEW libicuda; OLD macuda 523fe40's cuda-shim/libtinynv/src/pci_replay.c,
// err.c and sha256.c from a scratch copy (`make test-xport-red`, which builds it with AddressSanitizer). RED cases must
// fail on OLD (a check, or the child dying), GREEN cases pass on both, NEW cases have no OLD counterpart.
//   usage: replaytest [--old] [CASE...]
#include "../../common/tgc.h"
#ifdef REPLAY_OLD
#include "tinynv_pci.h"
#else
#include "../include/icuda_pci.h"
#include "../include/icuda_replay.h"
#ifndef REPLAY_PREV
#include "../include/icuda_record.h"
#include "self-replay-check.h"
#endif
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks, fails, g_old;
#ifndef REPLAY_OLD
static _Atomic int g_rbad;
#endif
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)
static char g_dir[256], g_prefix[400];

static uint64_t fnv(const void *p, size_t n) {
  const uint8_t *b = p;
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
  return h;
}
// <dir>/t<pid>.trace with `trace`, and .blob with `blob` (n bytes; none when blob is NULL)
static const char *put(const char *trace, const void *blob, size_t n) {
  snprintf(g_prefix, sizeof(g_prefix), "%s/t%d", g_dir, (int)getpid());
  char p[512];
  snprintf(p, sizeof(p), "%s.trace", g_prefix);
  FILE *f = fopen(p, "w");
  fputs(trace, f);
  fclose(f);
  snprintf(p, sizeof(p), "%s.blob", g_prefix);
  unlink(p);
  if (blob) { f = fopen(p, "wb"); fwrite(blob, 1, n, f); fclose(f); }
  return g_prefix;
}

// ================= the adapter =================
#ifdef REPLAY_OLD
static tinynv_pci_t P;
static tinynv_mmio_t M;
static tinynv_dma_t DM;
static int r_open(const char *prefix) { return tinynv_pci_open_replay(prefix, &P); }
static void r_close(void) { if (P.close) P.close(&P); }
static size_t r_total(void) { tinynv_replay_stats_t s; tinynv_replay_stats(&P, &s); return s.total; }
static size_t r_div(void) { tinynv_replay_stats_t s; tinynv_replay_stats(&P, &s); return s.divergences; }
static int r_cfg(uint32_t off, uint32_t *v) { *v = P.cfg_read(&P, off, 4); return 0; }
static int r_win(int bar) { return P.bar_map(&P, bar, 0, 0, &M); }
static int r_rd(uint64_t off, void *dst, size_t n) { nv_rd_block(&M, off, dst, n); return 0; }
static int r_wr(uint64_t off, const void *src, size_t n) { nv_wr_block(&M, off, src, n); return 0; }
static int r_dma(size_t size) { return P.dma_alloc(&P, size, &DM); }
static int r_dma_wr(uint64_t off, const void *src, size_t n) { nv_wr_block(&DM.view, off, src, n); return 0; }
static void r_dma_free(void) { P.dma_free(&P, &DM); }
static int r_reset(void) { return P.reset ? (P.reset(&P), 0) : 0; }
#else
static icd_dev_t *D;
static icd_bar_t W;
static icd_dma_t DM;
static int r_open(const char *prefix) { return icd_open_replay(prefix, &D); }
static void r_close(void) { icd_close(D); D = NULL; }
static size_t r_total(void) { icd_replay_stats_t s; return icd_replay_stats(D, &s) ? 0 : s.total; }
static size_t r_div(void) { icd_replay_stats_t s; return icd_replay_stats(D, &s) ? 99 : s.divergences; }
static int r_cfg(uint32_t off, uint32_t *v) { return icd_cfg_rd(D, off, 4, v); }
static int r_win(int bar) { return icd_bar_open(D, bar, 0, 0, &W); }
static int r_rd(uint64_t off, void *dst, size_t n) { return icd_rd(&W, off, dst, n); }
static int r_wr(uint64_t off, const void *src, size_t n) { return icd_wr(&W, off, src, n); }
static int r_dma(size_t size) { return icd_dma_alloc(D, size, &DM); }
static int r_dma_wr(uint64_t off, const void *src, size_t n) { return icd_wr(&DM.view, off, src, n); }
static void r_dma_free(void) { icd_dma_free(D, &DM); }
static int r_reset(void) { return icd_reset(D); }
#endif

// ================= cases on both =================
static char g_trace[1 << 16];
static uint8_t g_blob[64];
static const char *good(uint32_t wval, uint32_t mval) {
  for (int i = 0; i < 64; i++) g_blob[i] = (uint8_t)(0xa0 + i);
  snprintf(g_trace, sizeof(g_trace),
           "# a recorded boot, shortened\n"
           "bari 0 0xf0000000 0x1000000\n"
           "cfgr 0 4 0x250410de\n"
           "mmior bar:0 0x100 4 8 %#llx\n"
           "mmiow bar:0 0x200 4 %#llx\n"
           "dma mem:1 8192 2 0x800000000\n"
           "memw mem:1 0x10 4 %#llx\n"
           "reset # the board reset\n",
           (unsigned long long)fnv(g_blob + 8, 4), (unsigned long long)fnv(&wval, 4), (unsigned long long)fnv(&mval, 4));
  return put(g_trace, g_blob, sizeof(g_blob));
}
static void drive(uint32_t wval, uint32_t mval) {
  uint32_t v = 0, rd = 0;
  CHECK(r_win(0) == 0, "bar 0 opened from its recorded size");
  CHECK(r_cfg(0, &v) == 0 && v == 0x250410de, "the config read is served (%#x)", v);
  CHECK(r_rd(0x100, &rd, 4) == 0 && !memcmp(&rd, g_blob + 8, 4), "the read is served from the blob (%#x)", rd);
  r_wr(0x200, &wval, 4);
  CHECK(r_dma(8192) == 0, "the recorded DMA buffer");
  r_dma_wr(0x10, &mval, 4);
  r_dma_free();
  r_reset();
}
static void c_basic(void) {
  CHECK(r_open(good(0x11223344, 0x55667788)) == 0, "a good trace opens");
  CHECK(r_total() == 7, "with its 7 operations (%zu)", r_total());
  drive(0x11223344, 0x55667788);
  CHECK(r_div() == 0, "and the run matches it (%zu divergences)", r_div());
  r_close();
}
static void c_divergence(void) {
  CHECK(r_open(good(0x11223344, 0x55667788)) == 0, "a good trace opens");
  drive(0x11223345, 0x55667788);   // one bit off in the register write
  CHECK(r_div() == 1, "a different write is one divergence (%zu)", r_div());
  r_close();
}
// a blob range whose end wraps: macuda's blob_off + len > blob_len passed and memcpy read 2^64 - 4 GB past the blob
static void c_blob_wrap(void) {
  snprintf(g_trace, sizeof(g_trace), "bari 0 0 0x1000000\nmmior bar:0 0x100 0x100000000 0xffffffff00000000 0\n");
  CHECK(r_open(put(g_trace, g_blob, sizeof(g_blob))) == 0, "the trace opens (the range is checked when it is used)");
  r_win(0);
  uint32_t v = 0;
  r_rd(0x100, &v, 4);
  CHECK(v == 0xffffffffu && r_div() >= 1, "a range past the blob is a divergence that reads all ones (%#x)", v);
  r_close();
}
static void c_blob_past(void) {
  snprintf(g_trace, sizeof(g_trace), "bari 0 0 0x1000000\nmmior bar:0 0x100 4 62 0\n");
  CHECK(r_open(put(g_trace, g_blob, sizeof(g_blob))) == 0, "the trace opens");
  r_win(0);
  uint32_t v = 0;
  r_rd(0x100, &v, 4);
  CHECK(v == 0xffffffffu && r_div() >= 1, "a range two bytes past the blob's end diverges (%#x)", v);
  r_close();
}
// a DMA line with 2^52 pages: macuda's two callocs fail and the page loop writes through NULL
static void c_dma_huge(void) {
  snprintf(g_trace, sizeof(g_trace), "dma mem:1 4096 0x10000000000000 0\ncfgr 0 4 0\n");
  int rc = r_open(put(g_trace, NULL, 0));
  if (rc == 0) { CHECK(r_dma(4096) != 0, "an impossible DMA buffer is refused"); r_close(); }
  else CHECK(1, "refused at open");
}
static void c_dma_wrap(void) {
  snprintf(g_trace, sizeof(g_trace), "dma mem:1 8192 2 0xfffffffffffff000\n");
  CHECK(r_open(put(g_trace, NULL, 0)) != 0, "page addresses that wrap refuse the trace");
}
// "m": macuda's kind_of matched any prefix of a name (strncmp(s, name, strlen(s))), so "m" was an mmior
static void c_kind_prefix(void) {
  snprintf(g_trace, sizeof(g_trace), "cfgr 0 4 0x10de\nm bar:0 0 4 0 0\nmm bar:0 0 4 0\nd mem:0 4096 1\n");
  CHECK(r_open(put(g_trace, NULL, 0)) == 0, "opens");
  CHECK(r_total() == 1, "only the whole word is an operation (%zu, want 1)", r_total());
  r_close();
}
static void c_bad_bar(void) {
  snprintf(g_trace, sizeof(g_trace), "bari 9 0 0x1000\n");
  CHECK(r_open(put(g_trace, NULL, 0)) != 0, "bar 9 refuses the trace");
}
static void c_bad_res(void) {
  snprintf(g_trace, sizeof(g_trace), "cfgr 0 4 0\nmmiow bar:99999999999 0 4 0\n");
  CHECK(r_open(put(g_trace, NULL, 0)) != 0, "a resource id past the bound refuses the trace");
}
static void c_bad_number(void) {
  snprintf(g_trace, sizeof(g_trace), "cfgr 0x 4 12abc\n");
  CHECK(r_open(put(g_trace, NULL, 0)) != 0, "a field that is not a number refuses the trace");
}
static void c_short_line(void) {
  snprintf(g_trace, sizeof(g_trace), "cfgr 0 4 0\nmmior bar:0 0x100 4\n");
  CHECK(r_open(put(g_trace, NULL, 0)) != 0, "a known operation missing fields refuses the trace (it was skipped, silently)");
}
static void c_count_huge(void) {
  snprintf(g_trace, sizeof(g_trace), "mmior bar:0 0 4 0 0 x99999999999\n");
  CHECK(r_open(put(g_trace, g_blob, 4)) != 0, "a coalesced count past the bound refuses the trace (macuda: strtol into an int)");
}
// a comment longer than macuda's 4096-byte fgets buffer: its tail was read as a line of its own, an operation
static void c_long_comment(void) {
  size_t n = 0;
  g_trace[n++] = '#';
  while (n < 4095) g_trace[n++] = 'a';
  n += (size_t)snprintf(g_trace + n, sizeof(g_trace) - n, " cfgw 4 2 0\ncfgr 0 4 0x10de\n");
  CHECK(r_open(put(g_trace, NULL, 0)) == 0, "opens");
  CHECK(r_total() == 1, "a long comment stays one comment (%zu operations, want 1)", r_total());
  r_close();
}
// a DMA buffer smaller than asked (the verifier's repro): one page recorded for 1 MB. Handing it out lets a caller that
// trusts its own size overrun the heap. A size that does not fit its pages refuses the trace; a buffer smaller than
// the size asked is refused at the allocation.
static void c_dma_small(void) {
  int rc = r_open(put("dma mem:0 1048576 1 0x100000\n", NULL, 0));
  if (rc == 0) { CHECK(r_dma(1 << 20) != 0, "one recorded page is not a 1 MB buffer"); r_close(); }
  else CHECK(1, "refused at open");
  CHECK(r_open(put("dma mem:0 4096 1 0x100000\n", NULL, 0)) == 0, "a one-page buffer opens");
  CHECK(r_dma(1 << 20) != 0, "and asked for 1 MB, it is refused, not handed out short");
  r_close();
}
// a sign or white space before a number: strtoull skips "\v" and takes "-1" as 2^64 - 1
static void c_num_space(void) {
  CHECK(r_open(put("cfgr \v-1 4 0\n", NULL, 0)) != 0, "a field with a vertical tab and a sign refuses the trace");
  CHECK(r_open(put("cfgr 0 4 \f+5\n", NULL, 0)) != 0, "so does a form feed and a plus");
}
// a bare "reset" line: macuda's strtok split on " \t" only, so the word was "reset\n" and matched nothing
static void c_bare_reset(void) {
  CHECK(r_open(put("cfgr 0 4 0x10de\nreset\n", NULL, 0)) == 0, "opens");
  CHECK(r_total() == 2, "a bare reset line is an operation (%zu, want 2)", r_total());
  uint32_t v;
  r_cfg(0, &v);
  r_reset();
  CHECK(r_div() == 0, "and the recorded reset is matched (%zu divergences)", r_div());
  r_close();
}
static void c_empty(void) {
  CHECK(r_open(put("# nothing\n\n", NULL, 0)) != 0, "a trace with no operations is refused");
  char p[600];
  snprintf(p, sizeof(p), "%s/none", g_dir);
  CHECK(r_open(p) != 0, "a missing trace is refused");
}

#ifndef REPLAY_OLD
// ================= NEW only =================
static void c_long_line(void) {
  static char big[200000];
  size_t n = (size_t)snprintf(big, sizeof(big), "cfgr 0 4 0x10de\nmmiow bar:0 0x200 4 0 ");
  while (n < sizeof(big) - 2) big[n++] = 'f';
  big[n++] = '\n';
  big[n] = 0;
  CHECK(r_open(put(big, NULL, 0)) == 0 && r_total() == 2, "a 200 KB line is cut at the bound, its whole leading fields kept (%zu)", r_total());
  r_close();
  n = (size_t)snprintf(big, sizeof(big), "cfgr 0 4 0x10de\nmmiow bar:0 0x200 4 ");
  while (n < sizeof(big) - 2) big[n++] = '1';
  big[n++] = '\n';
  big[n] = 0;
  CHECK(r_open(put(big, NULL, 0)) != 0, "a line whose required field is cut refuses the trace");
}
static void c_window_env(void) {
  setenv("TINYNV_REPLAY_WINDOW", "abc", 1);
  CHECK(r_open(good(1, 2)) == 0, "a bad TINYNV_REPLAY_WINDOW falls back to the default");
  r_close();
  setenv("TINYNV_REPLAY_WINDOW", "99999999999999999999", 1);
  CHECK(r_open(good(1, 2)) == 0, "so does one past the bound");
  r_close();
  unsetenv("TINYNV_REPLAY_WINDOW");
}
static void c_not_replay(void) {
  icd_dev_t *d;
  CHECK(icd_open_null(0, &d) == ICD_OK, "a null device");
  icd_replay_stats_t s;
  CHECK(icd_replay_stats(d, &s) == -1 && icd_replay_gap(d, 1, 2, "x") == -1 && icd_replay_expect_write(d, 1, "x") == -1 &&
        icd_replay_forgiven_table(d, stdout) == -1, "the replay calls refuse a device that is not a replay (L13: macuda cast it)");
  icd_replay_break_books_for_test(d);
  CHECK(icd_state(d, NULL, 0) == ICD_ST_OK, "and leave it alone");
  icd_close(d);
}
static void c_selftest(void) {
  CHECK(icd_replay_selftest(good(1, 2), NULL) == 0, "a trace that agrees with its blob");
  snprintf(g_trace, sizeof(g_trace), "mmior bar:0 0x100 4 8 0x1234\n");
  CHECK(icd_replay_selftest(put(g_trace, g_blob, sizeof(g_blob)), NULL) == -1, "a recorded hash its blob does not match");
}
static void c_books(void) {
  CHECK(r_open(good(1, 2)) == 0, "opens");
  CHECK(icd_replay_expect_write(D, 5, "declared") == 0, "line 5 is a write");
  CHECK(icd_replay_expect_write(D, 3, "declared") == 1, "line 3 is not");
  icd_replay_break_books_for_test(D);
  CHECK(r_div() >= 1, "unrecorded progress shows as a divergence");
  r_close();
}
// the replay's state is one cursor: four threads replaying a trace of identical config reads, with the books read
// between, never corrupt it
static void *rthr(void *a) {
  (void)a;
  for (int i = 0; i < 1000; i++) {
    uint32_t v = 0;
    if (icd_cfg_rd(D, 0, 4, &v) != ICD_OK || v != 0x250410de) atomic_fetch_add(&g_rbad, 1);
    if (i % 100 == 0) { icd_replay_stats_t st; icd_replay_stats(D, &st); }
  }
  return NULL;
}
static void c_threads(void) {
  static char tr[4000 * 24];
  size_t n = 0;
  for (int i = 0; i < 4000; i++) n += (size_t)snprintf(tr + n, sizeof(tr) - n, "cfgr 0 4 0x250410de\n");
  CHECK(r_open(put(tr, NULL, 0)) == 0, "a trace of 4000 config reads");
  pthread_t th[4];
  for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, rthr, NULL);
  for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
  icd_replay_stats_t st;
  CHECK(icd_replay_stats(D, &st) == 0 && st.divergences == 0 && st.cursor == 4000 && st.ops_done + st.skipped + st.gap_ops == st.cursor,
        "4 threads x 1000 reads consumed it exactly (cursor %zu, done %zu, divergences %zu)", st.cursor, st.ops_done, st.divergences);
  CHECK(atomic_load(&g_rbad) == 0 && icd_state(D, NULL, 0) == ICD_ST_OK, "every value right, nothing latched");
  r_close();
}
// gap 23: whole traces from a seeded generator, each opened and, if it opens, driven through every kind of call
static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return g_rng; }
// a number that parses: small, or an edge of the ranges the backend checks
static const char *vnum(char *b, size_t n) {
  static const char *edge[] = {"0", "1", "4", "0x1000", "0xffffffff", "0xfffffffffffffffc", "18446744073709551615",
                               "0x100000000", "0xffffffff00000000", "255", "256", "0x8000000000000000"};
  if (rnd() % 4 == 0) snprintf(b, n, "%s", edge[rnd() % (sizeof(edge) / sizeof(*edge))]);
  else snprintf(b, n, "%#llx", (unsigned long long)(rnd() % 0x1100));
  return b;
}
// anything: a number, a near-number, junk
static const char *anum(char *b, size_t n) {
  static const char *junk[] = {"18446744073709551616", "-1", "0x", "", "07", "1e3", "9999999999999999999999", "bar:0", "x0"};
  if (rnd() % 3 == 0) snprintf(b, n, "%s", junk[rnd() % (sizeof(junk) / sizeof(*junk))]);
  else vnum(b, n);
  return b;
}
static void c_fuzz(void) {
  // the field count of each kind when well formed: cfgr cfgw bari mmior mmiow memr memw dma reset
  static const char *kinds[] = {"cfgr", "cfgw", "bari", "mmior", "mmiow", "memr", "memw", "dma", "reset"};
  static const int nfield[] = {3, 3, 3, 5, 4, 5, 4, 3, 0};
  static const char *odd[] = {"m", "mmio", "#", "x1", "", "dmaa", "resetx"};
  static const char *res[] = {"bar:0", "bar:1", "mem:0", "mem:1", "mem:2", "bar:65535"};
  static const char *badres[] = {"bar:", "bar:65536", "mem:-1", "baz:0", "bar:0x1"};
  static char tr[1 << 15];
  uint8_t blob[256];
  int opened = 0, calls = 0, saved = dup(2), null = open("/dev/null", O_WRONLY);
  dup2(null, 2);   // the divergence and misuse lines of 1500 random runs
  close(null);
  for (int it = 0; it < 1500; it++) {
    size_t n = 0;
    int wild = rnd() % 3 == 0;   // a third of the traces have malformed lines (and are mostly refused whole)
    int lines = 1 + (int)(rnd() % 24);
    for (int l = 0; l < lines && n < sizeof(tr) - 512; l++) {
      char b[64];
      if (wild && rnd() % 6 == 0) {
        n += (size_t)snprintf(tr + n, sizeof(tr) - n, "%s", rnd() % 2 ? odd[rnd() % (sizeof(odd) / sizeof(*odd))] : kinds[rnd() % 9]);
        for (int f = 0, nf = (int)(rnd() % 8); f < nf; f++)
          n += (size_t)snprintf(tr + n, sizeof(tr) - n, " %s", f == 0 && rnd() % 2 ? badres[rnd() % (sizeof(badres) / sizeof(*badres))] : anum(b, sizeof(b)));
      } else {
        int k = (int)(rnd() % 9);
        n += (size_t)snprintf(tr + n, sizeof(tr) - n, "%s", kinds[k]);
        for (int f = 0; f < nfield[k]; f++) {
          if (f == 0 && k == 2) n += (size_t)snprintf(tr + n, sizeof(tr) - n, " %d", (int)(rnd() % 6));
          else if (f == 0 && k >= 3 && k <= 7) n += (size_t)snprintf(tr + n, sizeof(tr) - n, " %s", res[rnd() % (sizeof(res) / sizeof(*res))]);
          else if (k == 7 && f == 2) n += (size_t)snprintf(tr + n, sizeof(tr) - n, " %d", 1 + (int)(rnd() % 8));
          else n += (size_t)snprintf(tr + n, sizeof(tr) - n, " %s", vnum(b, sizeof(b)));
        }
        if (k == 7 && rnd() % 2) n += (size_t)snprintf(tr + n, sizeof(tr) - n, " %s", vnum(b, sizeof(b)));
        if ((k == 3 || k == 5) && rnd() % 5 == 0) n += (size_t)snprintf(tr + n, sizeof(tr) - n, " x%d", 1 + (int)(rnd() % 50));
      }
      tr[n++] = '\n';
    }
    tr[n] = 0;
    size_t bl = rnd() % sizeof(blob);
    for (size_t i = 0; i < bl; i++) blob[i] = (uint8_t)rnd();
    if (r_open(put(tr, rnd() % 4 ? blob : NULL, bl))) continue;
    opened++;
    for (int c = 0; c < 40; c++, calls++) {
      uint8_t buf[64];
      uint32_t v;
      switch (rnd() % 6) {
      case 0: icd_cfg_rd(D, (uint32_t)(rnd() % 64) * 4, 4, &v); break;
      case 1: if (icd_bar_open(D, (int)(rnd() % 2), 0, 0, &W) == ICD_OK) icd_rd(&W, (rnd() % 0x40) * 4, buf, 4 * (1 + rnd() % 16)); break;
      case 2: if (W.dev == D) icd_wr(&W, (rnd() % 0x40) * 4, buf, 4); break;
      case 3: if (icd_dma_alloc(D, 4096 * (1 + rnd() % 4), &DM) == ICD_OK) { icd_wr(&DM.view, rnd() % 4096, buf, 1 + rnd() % 32); icd_dma_free(D, &DM); } break;
      case 4: icd_reset(D); break;
      case 5: { icd_replay_stats_t s; icd_replay_stats(D, &s); } break;
      }
      if (icd_state(D, NULL, 0) != ICD_ST_OK) break;   // a misuse latch from a random window: the rest would only refuse
    }
    memset(&W, 0, sizeof(W));
    r_close();
  }
  dup2(saved, 2);
  close(saved);
  printf("  fuzz: 1500 random traces, %d opened, %d calls made on them\n", opened, calls);
  CHECK(opened > 500, "1500 random traces, %d of them opened and driven, none crashed", opened);
}

// ---- the start-up wait's timed PCI_COMMAND check (icd_cfg_rd_timed; the card trace of 2026-11-21) ----
// (not in a REPLAY_PREV build: red_prev.sh links this file against a libicuda from before icd_cfg_rd_timed existed)
#ifndef REPLAY_PREV
// The driver's wait polls a status word and, every quarter second of WALL time, reads PCI_COMMAND. A live recording has
// those reads where the card's clock put them; a replay's clock puts them elsewhere. The card trace diverged at its
// line 2189 ("no recorded config read of 0x4 (size 2)": a check the replay made after the recording's last one in that
// wait, the next recorded one 450 ops on), and three FAILs came from an earlier check that dragged the cursor over the
// polls at lines 2174-2176. These traces are those two shapes, small: the status word reads A six times, then B; the
// driver acknowledges B (a write) and reads B four more times.
//   line 3 cfgr 0x4 (the driver holds 0x7)   5 A x3   6 cfgr 0x4 (the card's check)   7 A x3   8 B   9 memw   10 B x4
static uint8_t g_tblob[8] = {0xa1, 0xa2, 0xa3, 0xa4, 0xb1, 0xb2, 0xb3, 0xb4};
static const uint32_t TW = 0x1;   // what the driver writes to acknowledge B
static const char *timed_trace(int live, int card_check, int later_check) {
  snprintf(g_trace, sizeof(g_trace),
           "# icuda-record v1: a synthetic start-up wait\n"
           "%s"
           "cfgr 0x4 2 0x7\n"
           "dma mem:0 4096 1 0x80000000\n"
           "memr mem:0 0x10 4 0 %#llx x3\n"
           "%s"
           "memr mem:0 0x10 4 0 %#llx x3\n"
           "memr mem:0 0x10 4 4 %#llx\n"
           "memw mem:0 0x20 4 %#llx\n"
           "%s"
           "memr mem:0 0x10 4 4 %#llx x4\n",
           live ? "# icuda-record: live\n" : "# (not live)\n", (unsigned long long)fnv(g_tblob, 4),
           card_check ? "cfgr 0x4 2 0x7\n" : "# (no check)\n", (unsigned long long)fnv(g_tblob, 4), (unsigned long long)fnv(g_tblob + 4, 4),
           (unsigned long long)fnv(&TW, 4), later_check ? "cfgr 0x4 2 0x7\n" : "",
           (unsigned long long)fnv(g_tblob + 4, 4));
  return put(g_trace, g_tblob, sizeof(g_tblob));
}
// the wait as rpc_wait makes it: poll until B, the check after the tick1-th read; acknowledge; four more reads, the check
// after the tick2-th (0: none). `timed` issues the check as the driver now declares it, else as a plain config read.
static uint32_t g_tcheck;   // what the last check read (all ones when it diverged)
static void c_self_skip_policy(void) {
  const char *pin = "d1777a9ea82b2a567a7a5a541aa9e0533b500e30057f4cfc2cee9bd7769a9035";
  icd_replay_stats_t s = {0};
  CHECK(icd_self_replay_skips_valid(&s, "another trace"), "a trace with no skips passes");
  int lines[] = {2173, 2177, 2188, 2638};
  s.skipped = s.nforgiven = 4;
  for (size_t i = 0; i < 4; i++) { s.forgiven[i] = lines[i]; s.forgiven_res[i] = -1; s.forgiven_off[i] = 4; }
  CHECK(icd_self_replay_skips_valid(&s, pin), "the four independently reviewed timed reads pass");
  CHECK(!icd_self_replay_skips_valid(&s, "another trace"), "exceptions cannot be reused with another fingerprint");
  s.forgiven[0] = 12;
  CHECK(!icd_self_replay_skips_valid(&s, pin), "a skipped deterministic PCI snapshot is refused");
  s.forgiven[0] = lines[0]; s.forgiven_off[0] = 8;
  CHECK(!icd_self_replay_skips_valid(&s, pin), "a different address is refused");
  s.forgiven_off[0] = 4; s.skipped = s.nforgiven = 65;
  CHECK(!icd_self_replay_skips_valid(&s, pin), "more than 64 skipped reads fail closed");
  s.nforgiven = 4;
  CHECK(!icd_self_replay_skips_valid(&s, pin), "unaccounted skipped operations fail closed");
}
static void timed_wait(int tick1, int tick2, int later_check, int timed) {
  uint32_t v = 0, w = 0, b;
  memcpy(&b, g_tblob + 4, 4);
  CHECK(icd_cfg_rd(D, 0x4, 2, &v) == ICD_OK && v == 0x7, "the snapshot's PCI_COMMAND read (%#x)", v);
  CHECK(r_dma(4096) == 0, "the status buffer");
  int n = 0;
  do {
    CHECK(icd_rd(&DM.view, 0x10, &w, 4) == ICD_OK, "a poll");
    if (++n == tick1) (timed ? icd_cfg_rd_timed : icd_cfg_rd)(D, 0x4, 2, &g_tcheck);
  } while (w != b && n < 20);
  CHECK(n == 7, "the status word turned after 7 reads (%d)", n);
  icd_wr(&DM.view, 0x20, &TW, 4);
  if (later_check) { v = 0; icd_cfg_rd(D, 0x4, 2, &v); CHECK(v == 0x7, "the ordinary check after the write reads %#x", v); }
  for (int i = 1; i <= 4; i++) {
    icd_rd(&DM.view, 0x10, &w, 4);
    if (i == tick2) (timed ? icd_cfg_rd_timed : icd_cfg_rd)(D, 0x4, 2, &g_tcheck);
  }
}
static void timed_expect_clean(size_t want_held, size_t want_forgiven) {
  icd_replay_stats_t s;
  CHECK(icd_replay_stats(D, &s) == 0, "stats");
  CHECK(s.divergences == 0, "%zu divergences, the first: %s", s.divergences, s.first ? s.first : "");
  CHECK(s.timed_held == want_held, "%zu timed checks answered from the value held, expected %zu", s.timed_held, want_held);
  CHECK(s.nforgiven == want_forgiven && s.skipped == want_forgiven, "%zu forgiven, %zu stepped over, expected %zu",
        s.nforgiven, s.skipped, want_forgiven);
  for (size_t i = 0; i < s.nforgiven && i < 64; i++)
    CHECK(s.forgiven_res[i] == -1 && s.forgiven_off[i] == 0x4,
          "only the card's recorded PCI_COMMAND check is stepped over, not res %d at %#llx (line %d): a check must not drag "
          "the cursor over the polls", s.forgiven_res[i], (unsigned long long)s.forgiven_off[i], s.forgiven[i]);
  CHECK(s.cursor == s.total && s.ops_done + s.skipped == s.cursor, "the whole trace consumed (cursor %zu of %zu)", s.cursor, s.total);
  CHECK(g_tcheck == 0x7, "the timed check was answered with the value held (%#x)", g_tcheck);
}
// the card trace's line 2189: the replay's check comes after the recording's last one in the wait (red before the fix:
// "no recorded config read of 0x4 (size 2)")
static void c_timed_late(void) {
  CHECK(r_open(timed_trace(1, 1, 0)) == 0, "opens");
  CHECK((D->caps & ICD_CAP_REPLAY_CLOCK) && (D->caps & ICD_CAP_LIVE), "a live recording replays as live, on the replay's own clock");
  timed_wait(0, 2, 0, 1);
  timed_expect_clean(1, 1);
  r_close();
}
// lines 2174-2176: the replay's check comes in the middle of the poll, before the recording's (red before the fix: the
// remaining polls forgiven as reads of the status word)
static void c_timed_early(void) {
  CHECK(r_open(timed_trace(1, 1, 0)) == 0, "opens");
  timed_wait(2, 0, 0, 1);
  timed_expect_clean(1, 1);
  r_close();
}
// an ordinary check after the write (as line 2657 is, the config snapshot): a timed check before it must not take it
static void c_timed_steal(void) {
  CHECK(r_open(timed_trace(1, 0, 1)) == 0, "opens");
  timed_wait(3, 0, 1, 1);
  timed_expect_clean(1, 0);
  r_close();
}
static size_t timed_diverged(const char *want) {
  icd_replay_stats_t s;
  if (icd_replay_stats(D, &s)) return 0;
  if (want) CHECK(s.first && strstr(s.first, want), "the first divergence is \"%s\", expected it to contain \"%s\"", s.first ? s.first : "", want);
  return s.divergences;
}
// and how narrow it is: everything else stays a divergence
static void c_timed_narrow(void) {
  uint32_t v = 0;
  // the same wait, the check made as an ordinary read: the original divergence, with the trace's line (not the cursor)
  CHECK(r_open(timed_trace(1, 1, 0)) == 0, "opens");
  timed_wait(0, 2, 0, 0);
  CHECK(timed_diverged("no recorded config read of 0x4 (size 2) near line 10") == 1 && g_tcheck == 0xffffffffu,
        "an undeclared check is a divergence (%#x)", g_tcheck);
  r_close();
  // not a live recording: its driver makes no timed reads, and nothing is held for one
  CHECK(r_open(timed_trace(0, 0, 0)) == 0, "opens");
  timed_wait(0, 2, 0, 1);
  CHECK(timed_diverged("no recorded config read of 0x4") == 1, "a timed read on a recording that is not live is matched as any read");
  r_close();
  // a place the driver never read, or read at another size: nothing held to answer with
  CHECK(r_open(timed_trace(1, 0, 0)) == 0, "opens");
  CHECK(icd_cfg_rd(D, 0x4, 2, &v) == ICD_OK && v == 0x7, "the snapshot read");
  icd_cfg_rd_timed(D, 0x6, 2, &v);
  CHECK(timed_diverged("no recorded config read of 0x6") == 1, "a timed read of a place never read diverges");
  icd_cfg_rd_timed(D, 0x4, 4, &v);
  CHECK(timed_diverged(NULL) == 2, "a timed read of another size diverges");
  r_close();
  // written since it was read: the driver does not know the value any more
  snprintf(g_trace, sizeof(g_trace), "# icuda-record: live\ncfgr 0x4 2 0x7\ncfgw 0x4 2 0x3\n");
  CHECK(r_open(put(g_trace, NULL, 0)) == 0, "opens");
  icd_cfg_rd(D, 0x4, 2, &v);
  icd_cfg_wr(D, 0x4, 2, 0x3);
  icd_cfg_rd_timed(D, 0x4, 2, &v);
  CHECK(timed_diverged("no recorded config read of 0x4") == 1 && v == 0xffffffffu, "a timed read after a config write diverges (%#x)", v);
  r_close();
}

// A held config value is not valid after an overlapping write, nor when the driver read a different width.
static void c_timed_overlap(void) {
  uint32_t v = 0;
  icd_replay_stats_t s;
  CHECK(r_open(put("# icuda-record: live\ncfgr 0x4 2 0x7\ncfgw 0x5 1 0x1\n", NULL, 0)) == 0, "opens");
  icd_cfg_rd(D, 0x4, 2, &v);
  icd_cfg_wr(D, 0x5, 1, 1);
  icd_cfg_rd_timed(D, 0x4, 2, &v);
  CHECK(icd_replay_stats(D, &s) == 0 && s.divergences == 1 && s.timed_held == 0,
        "overlapping write invalidates held value (divergences %zu, timed held %zu)", s.divergences, s.timed_held);
  r_close();
  CHECK(r_open(put("# icuda-record: live\ncfgr 0x4 4 0x7\n", NULL, 0)) == 0, "opens");
  icd_cfg_rd(D, 0x4, 2, &v);
  icd_cfg_rd_timed(D, 0x4, 4, &v);
  CHECK(icd_replay_stats(D, &s) == 0 && s.divergences >= 1 && s.timed_held == 0,
        "a mismatched ordinary read does not establish a held value (divergences %zu, timed held %zu)", s.divergences, s.timed_held);
  r_close();
}


// Publication collisions are created in our private test directory, with a null device and no socket.
static int marker(const char *path) {
  FILE *f = fopen(path, "w");
  if (!f) return 0;
  int ok = fputs("foreign marker", f) >= 0;
  return fclose(f) == 0 && ok;
}
static int marker_intact(const char *path) {
  char buf[32] = {0};
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  return n == strlen("foreign marker") && !strcmp(buf, "foreign marker");
}
static void c_record_publish(void) {
  static const char *exts[] = {".trace.part", ".blob.part", ".blob", ".trace"};
  for (int i = 0; i < 4; i++) {
    char prefix[400], collision[450], tpart[450], bpart[450], trace[450], blob[450];
    snprintf(prefix, sizeof(prefix), "%s/publication-%d", g_dir, i);
    snprintf(collision, sizeof(collision), "%s%s", prefix, exts[i]);
    snprintf(tpart, sizeof(tpart), "%s.trace.part", prefix);
    snprintf(bpart, sizeof(bpart), "%s.blob.part", prefix);
    snprintf(trace, sizeof(trace), "%s.trace", prefix);
    snprintf(blob, sizeof(blob), "%s.blob", prefix);
    icd_dev_t *dev = NULL;
    CHECK(icd_open_null(0, &dev) == ICD_OK, "open null backend");
    if (!dev) continue;
    if (i < 2) {
      CHECK(marker(collision), "create pre-existing part");
      int rc = icd_record_start(dev, prefix, NULL);
      CHECK(rc != ICD_OK, "existing %s is refused", exts[i]);
      CHECK(marker_intact(collision), "existing %s is unchanged", exts[i]);
      icd_close(dev);
    } else {
      CHECK(icd_record_start(dev, prefix, NULL) == ICD_OK, "start recorder");
      CHECK(marker(collision), "create competing final file");
      CHECK(icd_record_finish() != ICD_OK, "competing %s makes finish fail", exts[i]);
      CHECK(marker_intact(collision), "competing %s is unchanged", exts[i]);
      if (i == 3) CHECK(access(blob, F_OK) != 0, "our published blob is removed after trace collision");
      icd_close(dev);
    }
    unlink(tpart); unlink(bpart); unlink(trace); unlink(blob);
  }
}

// Both processes start before either finishes: the loser must neither truncate nor publish the winner's parts.
static void c_record_competing_writer(void) {
  char prefix[400], trace[450], blob[450];
  snprintf(prefix, sizeof(prefix), "%s/competing", g_dir);
  snprintf(trace, sizeof(trace), "%s.trace", prefix);
  snprintf(blob, sizeof(blob), "%s.blob", prefix);
  int ready[2];
  CHECK(pipe(ready) == 0, "create writer synchronization pipe");
  if (fails) return;
  pid_t child = fork();
  CHECK(child >= 0, "start competing writer");
  if (child < 0) { close(ready[0]); close(ready[1]); return; }
  if (!child) {
    close(ready[1]);
    char byte;
    if (read(ready[0], &byte, 1) != 1) _exit(2);
    close(ready[0]);
    icd_dev_t *other = NULL;
    if (icd_open_null(0, &other) != ICD_OK) _exit(3);
    int rc = icd_record_start(other, prefix, "competing writer");
    icd_close(other);
    _exit(rc == ICD_OK ? 1 : 0);
  }
  close(ready[0]);
  icd_dev_t *dev = NULL;
  int opened = icd_open_null(0, &dev) == ICD_OK;
  CHECK(opened, "open first writer's null device");
  int started = opened && icd_record_start(dev, prefix, "first writer") == ICD_OK;
  CHECK(started, "first writer creates its parts");
  uint32_t id = 0;
  if (started) CHECK(icd_cfg_rd(dev, 0, 4, &id) == ICD_OK, "first writer records a config read");
  CHECK(write(ready[1], "x", 1) == 1, "release competing writer");
  close(ready[1]);
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "competing writer is refused while the first owns its parts");
  if (started) CHECK(icd_record_finish() == ICD_OK, "first writer can still publish");
  if (dev) icd_close(dev);
  CHECK(access(trace, F_OK) == 0 && access(blob, F_OK) == 0, "first writer publishes both files");
  CHECK(icd_replay_selftest(prefix, NULL) == 0, "published recording remains valid");
  unlink(trace); unlink(blob);
}

#endif
#endif

// ================= the table =================
enum { RED, GREEN, NEWONLY };
typedef struct { const char *name; void (*fn)(void); int old; const char *note; } tcase_t;
#ifdef REPLAY_OLD
#define N(f) NULL
#else
#define N(f) f
#endif
#if defined(REPLAY_OLD) || defined(REPLAY_PREV)
#define NT(f) NULL
#else
#define NT(f) f
#endif
static const tcase_t CASES[] = {
  {"basic", c_basic, GREEN, "a recorded boot replays"},
  {"divergence", c_divergence, GREEN, "a different write is counted"},
  {"blob_wrap", c_blob_wrap, RED, "blob_off + len wraps, memcpy far past the blob"},
  {"blob_past", c_blob_past, GREEN, "a range past the end without a wrap was caught"},
  {"dma_huge", c_dma_huge, RED, "count * 4096 overflows, calloc unchecked"},
  {"dma_wrap", c_dma_wrap, RED, "page addresses wrap"},
  {"kind_prefix", c_kind_prefix, RED, "\"m\" is an mmior"},
  {"bad_bar", c_bad_bar, RED, "any bar number is taken"},
  {"bad_res", c_bad_res, RED, "the resource id overflows an int"},
  {"bad_number", c_bad_number, RED, "strtoull takes junk as 0"},
  {"short_line", c_short_line, RED, "a short known line is skipped"},
  {"count_huge", c_count_huge, RED, "strtol into an int"},
  {"long_comment", c_long_comment, RED, "fgets(4096) splits a line"},
  {"dma_small", c_dma_small, RED, "a one-page buffer handed out for 1 MB"},
  {"num_space", c_num_space, RED, "strtoull skips white space, takes a sign"},
  {"bare_reset", c_bare_reset, RED, "the newline stays on the last word"},
  {"empty", c_empty, GREEN, "no operations, no trace"},
  {"long_line", N(c_long_line), NEWONLY, "the line bound"},
  {"window_env", N(c_window_env), NEWONLY, "TINYNV_REPLAY_WINDOW bounded"},
  {"not_replay", N(c_not_replay), NEWONLY, "the type check (L13)"},
  {"selftest", N(c_selftest), NEWONLY, "the blob self-check"},
  {"books", N(c_books), NEWONLY, "declared writes, the books"},
  {"threads", N(c_threads), NEWONLY, "the replay lock"},
  {"timed_late", NT(c_timed_late), NEWONLY, "a timed check after the recording's last"},
  {"timed_early", NT(c_timed_early), NEWONLY, "a timed check mid-poll"},
  {"timed_steal", NT(c_timed_steal), NEWONLY, "a timed check before an ordinary one"},
  {"timed_narrow", NT(c_timed_narrow), NEWONLY, "the timed rule's bounds"},
  {"timed_overlap", NT(c_timed_overlap), NEWONLY, "overlapping writes and mismatched read widths"},
  {"self_skip_policy", NT(c_self_skip_policy), NEWONLY, "self-recorded replay skips require bounded evidence"},
  {"record_publish", NT(c_record_publish), NEWONLY, "recording publication refuses collisions"},
  {"record_competing_writer", NT(c_record_competing_writer), NEWONLY, "simultaneous writers cannot clobber parts"},
  {"fuzz", N(c_fuzz), NEWONLY, "gap 23"},
};
#define NCASES ((int)(sizeof(CASES) / sizeof(CASES[0])))

int main(int argc, char **argv) {
  int nsel = 0;
  const char *sel[64];
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--old")) g_old = 1;
    else if (nsel < 64) sel[nsel++] = argv[i];
  }
#ifdef REPLAY_OLD
  if (!g_old) { fprintf(stderr, "replaytest-old: built on macuda's replay; run it with --old\n"); return 2; }
#else
  if (g_old) { fprintf(stderr, "replaytest: --old needs replaytest-old (make test-xport-red)\n"); return 2; }
#endif
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (tgc_mkdtemp(g_dir, sizeof(g_dir))) { perror("mkdtemp"); return 1; }
  printf("replaytest (%s): working in %s\n", g_old ? "OLD" : "NEW", g_dir);
  int total = 0, failed = 0, bad = 0;
  for (int i = 0; i < NCASES; i++) {
    const tcase_t *t = &CASES[i];
    int pick = !nsel;
    for (int k = 0; k < nsel; k++) pick |= !strcmp(sel[k], t->name);
    if (!pick) continue;
    if (!t->fn) { printf("%-14s skipped on %s: %s\n", t->name, g_old ? "OLD" : "this build", t->note); continue; }
    printf("%s\n", t->name);
    int pp[2];
    if (pipe(pp)) return 1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
      close(pp[0]);
      alarm(60);
      checks = fails = 0;
      t->fn();
      char b[64];
      int n = snprintf(b, sizeof(b), "%d %d\n", checks, fails);
      if (write(pp[1], b, (size_t)n) != n) _exit(3);
      fflush(stdout);
      _exit(0);
    }
    close(pp[1]);
    int st = 0;
    waitpid(pid, &st, 0);
    char b[64] = {0};
    ssize_t n = read(pp[0], b, sizeof(b) - 1);
    close(pp[0]);
    int nc = 0, nf = 0;
    if (!(n > 0 && sscanf(b, "%d %d", &nc, &nf) == 2 && WIFEXITED(st) && WEXITSTATUS(st) == 0)) {
      printf("  FAIL %s: the case %s\n", t->name, WIFSIGNALED(st) ? "died by a signal" : "did not finish (a sanitizer report?)");
      nc++;
      nf++;
    }
    total += nc;
    failed += nf;
    if (g_old) {
      int ok = t->old == RED ? nf > 0 : nf == 0;
      printf("  -> %s on OLD: %d of %d failed; expected %s (%s)%s\n", nf ? "RED" : "green", nf, nc, t->old == RED ? "RED" : "green",
             t->note, ok ? "" : "  <-- NOT AS EXPECTED");
      bad += !ok;
    }
  }
  if (g_old) {
    printf("replaytest --old: %d checks run, %d failed; %d case(s) not as expected\n", total, failed, bad);
    return bad || !total ? 1 : 0;
  }
  printf("replaytest: %d checks run, %d failed\n", total, failed);
  return failed || !total ? 1 : 0;
}
