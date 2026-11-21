// Written for iCuda (no macuda origin): the boot's crash-handler gate (tinynv.c device_boot). A card is opened only
// when icd_crash_install says every required signal is covered, and the refusal comes before tinynv_gpu_open, so
// before bus mastering. This executable defines sigaction itself, which the static link binds libicuda's calls to;
// with REFUSE set every install fails (EINVAL), as a real installation failure would, and queries still answer.
//   control  sigaction is libc's: the boot gets past the gate and asks the session for its first op (BAR0; refused
//            here, so the boot then fails)
//   refuse   every install refused: the boot is refused naming the crash handler, and not one op reaches the session,
//            so bus mastering (a config write, after BAR0 and a reset) cannot have gone on
//   usage: test_crash_gate control|refuse      (one case per process: the gate's state is process-wide)
#include "tinynv.h"
#include "tinynv_internal.h"
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static int refuse, refused_installs;
int sigaction(int sig, const struct sigaction *restrict act, struct sigaction *restrict oact) {
  if (refuse && act) { refused_installs++; errno = EINVAL; return -1; }
  static int (*real)(int, const struct sigaction *restrict, struct sigaction *restrict);
  if (!real) real = (int (*)(int, const struct sigaction *restrict, struct sigaction *restrict))dlsym(RTLD_NEXT, "sigaction");
  if (!real) { errno = ENOSYS; return -1; }
  return real(sig, act, oact);
}

static int nops, ncfgw, bm_on;
static int m_cfg_rd(icd_dev_t *d, uint32_t o, uint32_t s, uint32_t *v) { (void)d; (void)o; (void)s; *v = 0; nops++; return ICD_OK; }
static int m_cfg_wr(icd_dev_t *d, uint32_t o, uint32_t s, uint32_t v) {
  (void)d; (void)s; nops++; ncfgw++;
  if (o == 4 && (v & 4)) bm_on++;
  return ICD_OK;
}
static int m_bar_info(icd_dev_t *d, int b, uint64_t *x, uint64_t *y) { (void)d; (void)b; (void)x; (void)y; nops++; return ICD_REFUSED; }
static int m_bar_open(icd_dev_t *d, int b, uint64_t o, uint64_t s, icd_bar_t *w) { (void)d; (void)b; (void)o; (void)s; (void)w; nops++; return ICD_REFUSED; }
static int m_dma_alloc(icd_dev_t *d, size_t s, icd_dma_t *o) { (void)d; (void)s; (void)o; nops++; return ICD_REFUSED; }
static void m_dma_free(icd_dev_t *d, icd_dma_t *o) { (void)d; (void)o; nops++; }
static int m_dev(icd_dev_t *d) { (void)d; nops++; return ICD_REFUSED; }
static int m_quiesce(icd_dev_t *d) { (void)d; nops++; return ICD_BM_UNKNOWN; }
static void m_close(icd_dev_t *d) { (void)d; nops++; }
static const struct icd_dev_ops ops = {m_cfg_rd, m_cfg_wr, m_bar_info, m_bar_open, m_dma_alloc, m_dma_free,
                                       m_dev, m_quiesce, m_dev, m_close, NULL, NULL};
static icd_dev_t card;

int main(int argc, char **argv) {
  if (argc != 2 || (strcmp(argv[1], "control") && strcmp(argv[1], "refuse"))) { fprintf(stderr, "usage: %s control|refuse\n", argv[0]); return 2; }
  refuse = !strcmp(argv[1], "refuse");
  tinynv_device_t dev;
  if (tinynv_init() != TINYNV_OK || tinynv_device_get(&dev, 0) != TINYNV_OK) { printf("init: %s\n", tinynv_last_error()); return 1; }
  card = (icd_dev_t){.ops = &ops, .name = "test card", .gen = atomic_load(&icd_proc_gen), .owner = getpid(),
                     .timeout_ms = ICD_TIMEOUT_DEFAULT_MS};
  tinynv_test_attach(&card);
  tinynv_devptr_t p = 0;
  tinynv_status_t st = tinynv_malloc(dev, 4096, &p);
  const char *e = tinynv_last_error();
  CHECK(st != TINYNV_OK, "the boot does not succeed on this session");
  if (refuse) {
    CHECK(refused_installs > 0, "the install was attempted and refused (%d)", refused_installs);
    CHECK(strstr(e, "crash handler") != NULL, "the boot is refused naming the crash handler (%s)", e);
    CHECK(nops == 0 && ncfgw == 0 && bm_on == 0, "not one op reached the session: no bus mastering (%d ops, %d config writes)", nops, ncfgw);
  } else {
    CHECK(!strstr(e, "crash handler"), "the boot got past the gate (%s)", e);
    CHECK(nops > 0, "and went on to the session's ops (%d): the refuse case's zero is the gate's doing", nops);
  }
  tinynv_test_attach(NULL);
  printf("%s: %s\n", argv[1], fails ? "FAILED" : "ok");
  printf(fails ? "%d of %d checks failed\n" : "crash gate: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
