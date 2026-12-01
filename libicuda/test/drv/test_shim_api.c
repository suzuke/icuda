// Written for iCuda (no macuda origin)
#include "tinynv.h"
#include "tinynv_internal.h"
#include "arch_compat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static tinynv_device_t dev;
static const char *cubin_path;


static int nops;
static int m_cfg_rd(icd_dev_t *d, uint32_t o, uint32_t s, uint32_t *v) { (void)d; (void)o; (void)s; *v = 0; nops++; return ICD_REFUSED; }
static int m_cfg_wr(icd_dev_t *d, uint32_t o, uint32_t s, uint32_t v) { (void)d; (void)o; (void)s; (void)v; nops++; return ICD_REFUSED; }
static int m_bar_info(icd_dev_t *d, int b, uint64_t *x, uint64_t *y) { (void)d; (void)b; (void)x; (void)y; nops++; return ICD_REFUSED; }
static int m_bar_open(icd_dev_t *d, int b, uint64_t o, uint64_t s, icd_bar_t *w) { (void)d; (void)b; (void)o; (void)s; (void)w; nops++; return ICD_REFUSED; }
static int m_dma_alloc(icd_dev_t *d, size_t s, icd_dma_t *o) { (void)d; (void)s; (void)o; nops++; return ICD_REFUSED; }
static void m_dma_free(icd_dev_t *d, icd_dma_t *o) { (void)d; (void)o; nops++; }
static int m_dev(icd_dev_t *d) { (void)d; nops++; return ICD_REFUSED; }
static int m_quiesce(icd_dev_t *d) { (void)d; nops++; return ICD_BM_UNKNOWN; }
static void m_close(icd_dev_t *d) { (void)d; nops++; }
static const struct icd_dev_ops refusing_ops = {m_cfg_rd, m_cfg_wr, m_bar_info, m_bar_open, m_dma_alloc, m_dma_free,
                                                m_dev, m_quiesce, m_dev, m_close, NULL, NULL};
static icd_dev_t card;
static void attach_card(int latched) {
  card = (icd_dev_t){.ops = &refusing_ops, .name = "test card", .gen = atomic_load(&icd_proc_gen), .owner = getpid(),
                     .timeout_ms = ICD_TIMEOUT_DEFAULT_MS};
  if (latched) atomic_store(&card.state, ICD_ST_LOST);
  nops = 0;
  tinynv_test_attach(&card);
}

static void ptr_kind(void) {
  tinynv_devptr_t a = 0, b = 0;
  CHECK(tinynv_malloc(dev, 1000, &a) == TINYNV_OK && a, "malloc 1000");
  CHECK(tinynv_malloc(dev, 4096, &b) == TINYNV_OK && b, "malloc 4096");
  if (!a || !b) return;
  char *pa = (char *)(uintptr_t)a, *pb = (char *)(uintptr_t)b;
  CHECK(tinynv_ptr_kind(dev, pa, 1000) == TINYNV_PTR_DEVICE, "the whole allocation is DEVICE");
  CHECK(tinynv_ptr_kind(dev, pa + 999, 1) == TINYNV_PTR_DEVICE, "its last byte is DEVICE");
  CHECK(tinynv_ptr_kind(dev, pa + 500, 0) == TINYNV_PTR_DEVICE, "n == 0 is one byte");
  CHECK(tinynv_ptr_kind(dev, pa, 1001) == TINYNV_PTR_BAD, "one byte past the asked-for size is BAD (not the rounded size)");
  CHECK(tinynv_ptr_kind(dev, pa + 1000, 1) == TINYNV_PTR_HOST, "the byte after it is no allocation's");
  CHECK(tinynv_ptr_kind(dev, pb - 8, 16) == TINYNV_PTR_BAD, "a host range running into an allocation is BAD");
  int on_stack = 0;
  CHECK(tinynv_ptr_kind(dev, &on_stack, sizeof on_stack) == TINYNV_PTR_HOST, "a stack address is HOST");
  CHECK(tinynv_ptr_kind(dev, (void *)(uintptr_t)-8, 16) == TINYNV_PTR_BAD, "a wrapping range is BAD");
  CHECK(tinynv_ptr_kind(NULL, pa, 8) == TINYNV_PTR_HOST, "no device: no allocations");
  CHECK(tinynv_free(dev, a + 8) == TINYNV_ERR_INVALID, "free of an interior pointer is refused");
  CHECK(tinynv_free(dev, (tinynv_devptr_t)(uintptr_t)&on_stack) == TINYNV_ERR_INVALID, "free of a host pointer is refused");
  CHECK(tinynv_free(dev, a) == TINYNV_OK, "free of the base");
  CHECK(tinynv_ptr_kind(dev, pb, 4096) == TINYNV_PTR_DEVICE, "the other allocation is still DEVICE");
  CHECK(tinynv_free(dev, a) == TINYNV_ERR_INVALID, "a second free of it is refused");
  CHECK(tinynv_free(dev, b) == TINYNV_OK, "free b");
  CHECK(tinynv_ptr_kind(dev, pb, 16) == TINYNV_PTR_HOST, "a freed allocation is no longer DEVICE");
}

static void null_stream(void) {

  char src[64], dst[64];
  memset(src, 0x5a, sizeof src); memset(dst, 0, sizeof dst);
  CHECK(tinynv_memcpy_htod(NULL, (tinynv_devptr_t)(uintptr_t)dst, src, sizeof src) == TINYNV_OK && dst[63] == 0x5a,
        "null device: a NULL stream copies host memory");
  CHECK(tinynv_stream_sync(NULL) == TINYNV_OK, "null device: sync of the NULL stream");


  attach_card(0);
  memset(dst, 0, sizeof dst);
  tinynv_devptr_t d = (tinynv_devptr_t)(uintptr_t)dst;
  CHECK(tinynv_memcpy_htod(NULL, d, src, sizeof src) == TINYNV_ERR_INVALID, "card: memcpy_htod(NULL) refused");
  CHECK(strstr(tinynv_last_error(), "NULL stream"), "card: the refusal names the NULL stream: %s", tinynv_last_error());
  CHECK(tinynv_memcpy_dtoh(NULL, dst, (tinynv_devptr_t)(uintptr_t)src, sizeof src) == TINYNV_ERR_INVALID, "card: memcpy_dtoh(NULL) refused");
  CHECK(tinynv_memcpy_dtod(NULL, d, (tinynv_devptr_t)(uintptr_t)src, sizeof src) == TINYNV_ERR_INVALID, "card: memcpy_dtod(NULL) refused");
  CHECK(tinynv_memset(NULL, d, 0x77, sizeof dst) == TINYNV_ERR_INVALID, "card: memset(NULL) refused");
  CHECK(dst[0] == 0 && dst[63] == 0, "card: nothing was written to the destination");
  CHECK(tinynv_stream_sync(NULL) == TINYNV_ERR_INVALID, "card: stream_sync(NULL) refused");
  CHECK(tinynv_stream_flush(NULL) == TINYNV_ERR_INVALID, "card: stream_flush(NULL) refused");
  CHECK(tinynv_stream_needs_wait(NULL) == 1, "card: stream_needs_wait(NULL) answers the safe way (1)");
  tinynv_event_t e = NULL;
  CHECK(tinynv_event_create(dev, &e) == TINYNV_OK, "event_create");
  CHECK(tinynv_event_record(e, NULL) == TINYNV_ERR_INVALID, "card: event_record(NULL stream) refused");
  CHECK(tinynv_stream_wait_event(NULL, e) == TINYNV_ERR_INVALID, "card: stream_wait_event(NULL) refused");
  tinynv_event_destroy(e);
  CHECK(nops == 0, "card: no device op was made (%d)", nops);
  tinynv_test_attach(NULL);
}

static void lost(void) {
  CHECK(tinynv_device_lost(dev) == TINYNV_LOST_NONE, "the null device is never lost");
  CHECK(tinynv_device_lost(NULL) == TINYNV_LOST_NONE, "no device: not lost");
  attach_card(0);
  CHECK(tinynv_device_lost(dev) == TINYNV_LOST_NONE, "a healthy session: not lost");
  CHECK(nops == 0, "asking makes no device op (%d)", nops);
  attach_card(1);
  CHECK(tinynv_device_lost(dev) == TINYNV_LOST_TRANSPORT, "a latched session: TRANSPORT (%d)", (int)tinynv_device_lost(dev));
  CHECK(nops == 0, "asking makes no device op (%d)", nops);
  tinynv_test_attach(NULL);
}

static void poisoned_event(void) {
  attach_card(0);
  tinynv_event_t e = NULL;
  tinynv_stream_t s = NULL;
  CHECK(tinynv_event_create(dev, &e) == TINYNV_OK && tinynv_stream_create(dev, &s) == TINYNV_OK, "event and stream");
  int c = -1;
  CHECK(tinynv_event_query(e, &c) == TINYNV_OK && c == 1, "not booted: a never-recorded event is complete (got %d)", c);
  tinynv_test_exec(1, NULL);
  c = -1;
  CHECK(tinynv_event_query(e, &c) == TINYNV_OK && c == 1, "healthy exec: a never-recorded event is complete (got %d)", c);
  tinynv_test_exec(1, "test cause");
  c = -1;
  tinynv_fail("unrelated stale sentinel");
  tinynv_status_t st = tinynv_event_query(e, &c);
  CHECK(st == TINYNV_ERR_DRIVER && strstr(tinynv_last_error(), "poisoned") && strstr(tinynv_last_error(), "test cause"),
        "poisoned exec: a query of an event at value 0 is refused with the cause (status %d, complete %d): %s", (int)st, c,
        tinynv_last_error());
  CHECK(c == -1, "poisoned exec: a refused query wrote an answer (%d)", c);
  tinynv_fail("unrelated stale sentinel");
  st = tinynv_event_sync(e);
  CHECK(st == TINYNV_ERR_DRIVER && strstr(tinynv_last_error(), "poisoned"), "poisoned exec: event_sync at value 0 (status %d): %s",
        (int)st, tinynv_last_error());
  tinynv_fail("unrelated stale sentinel");
  st = tinynv_stream_sync(s);
  CHECK(st == TINYNV_ERR_DRIVER && strstr(tinynv_last_error(), "poisoned"), "poisoned exec: stream_sync (status %d): %s",
        (int)st, tinynv_last_error());
  tinynv_fail("unrelated stale sentinel");
  st = tinynv_stream_flush(s);
  CHECK(st == TINYNV_ERR_DRIVER && strstr(tinynv_last_error(), "poisoned"), "poisoned exec: stream_flush (status %d): %s",
        (int)st, tinynv_last_error());
  tinynv_test_exec(0, NULL);
  c = -1;
  CHECK(tinynv_event_query(e, &c) == TINYNV_OK && c == 1, "not booted again: a never-recorded event is complete (got %d)", c);
  CHECK(nops == 0, "no device op was made (%d)", nops);
  tinynv_event_destroy(e);
  tinynv_stream_destroy(s);
  tinynv_test_attach(NULL);
}

static void sm_fits(void) {
  static const unsigned sms[] = {0, 75, 80, 86, 87, 89, 90, 100, 120, 121}, ccs[] = {0, 80, 86, 89, 90, 120, 121};
  for (size_t i = 0; i < sizeof sms / sizeof *sms; i++)
    for (size_t j = 0; j < sizeof ccs / sizeof *ccs; j++)
      CHECK(tinynv_sm_fits(sms[i], ccs[j]) == tinynv_arch_sm_fits(sms[i], ccs[j]), "sm_fits(%u, %u) is the arch_compat rule", sms[i], ccs[j]);
  CHECK(tinynv_sm_fits(86, 86) && tinynv_sm_fits(86, 89) && !tinynv_sm_fits(120, 86) && !tinynv_sm_fits(86, 120), "the 3060 cases");

  FILE *f = fopen(cubin_path, "rb");
  if (!f) { CHECK(0, "%s cannot be opened", cubin_path); return; }
  static unsigned char img[1 << 20];
  size_t len = fread(img, 1, sizeof img, f);
  fclose(f);
  tinynv_module_t m = NULL;
  CHECK(tinynv_module_load(dev, img, len, &m) == TINYNV_OK, "module_load: %s", tinynv_last_error());
  if (!m) return;
  int n = tinynv_module_kernel_count(m);
  CHECK(n >= 1, "the module lists its kernels (%d)", n);
  int vecadd = 0;
  for (int i = 0; i < n; i++) {
    const char *name = tinynv_module_kernel_name(m, i);
    tinynv_kernel_t k = NULL;
    CHECK(name && tinynv_get_kernel(m, name, &k) == TINYNV_OK && k, "kernel %d (%s) is one get_kernel finds", i, name ? name : "(null)");
    vecadd += name && !strcmp(name, "vecadd");
  }
  CHECK(vecadd == 1, "vecadd is listed once");
  CHECK(!tinynv_module_kernel_name(m, -1) && !tinynv_module_kernel_name(m, n), "out of range: NULL");
  CHECK(tinynv_module_kernel_count(NULL) == 0 && !tinynv_module_kernel_name(NULL, 0), "no module: none");
  tinynv_module_unload(m);
}

static void boot_gate(void) {
  attach_card(0);
  tinynv_devptr_t p = 0;
  tinynv_status_t st = tinynv_malloc(dev, 4096, &p);
  const char *e = tinynv_last_error();
  CHECK(st != TINYNV_OK, "a boot on a session that refuses every op does not succeed");
  CHECK(!strstr(e, "crash handler"), "the boot got past the crash handler's install (%s)", e);
  CHECK(nops > 0, "the boot reached the card's ops (%d)", nops);
  tinynv_test_attach(NULL);
}

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s <vecadd cubin> [ptr_kind|null_stream|lost|sm_fits|boot_gate|poisoned_event ...]\n", argv[0]); return 2; }
  cubin_path = argv[1];
  if (tinynv_init() != TINYNV_OK || tinynv_device_get(&dev, 0) != TINYNV_OK) { printf("init: %s\n", tinynv_last_error()); return 1; }
  static const struct { const char *name; void (*fn)(void); } cases[] = {
    {"ptr_kind", ptr_kind}, {"null_stream", null_stream}, {"lost", lost}, {"sm_fits", sm_fits}, {"boot_gate", boot_gate}, {"poisoned_event", poisoned_event}};
  for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
    int want = argc == 2;
    for (int a = 2; a < argc; a++) want |= !strcmp(argv[a], cases[i].name);
    if (!want) continue;
    int before = fails;
    cases[i].fn();
    printf("%s: %s\n", cases[i].name, fails == before ? "ok" : "FAILED");
  }
  printf(fails ? "%d of %d checks failed\n" : "shim api: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
