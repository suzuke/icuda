// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/tinynv.c.


#include "tinynv.h"
#include "icuda_record.h"
#include "cubin.h"
#include "exec.h"
#include "qmd.h"
#include "tinynv_internal.h"
#ifndef ICUDA_TENSOR_UNLOCK
#include "tensor_cut.h"
#else
#include "tensor_unlock.h"
#endif
#include "mmu.h"
#include "nv_regs.h"
#include "fw_layout.h"
#include "arch_compat.h"
#include "fw.h"
#include <pthread.h>
#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/time.h>
#include <stdatomic.h>
#include <string.h>
#include <limits.h>


typedef struct { uint64_t va, size; tinynv_vmap_t map; } tinynv_alloc_t;

struct tinynv_device {
  icd_dev_t *pci;
  int has_pci;
  pid_t owner;
  atomic_int announced;


  int booted;


  int boot_failed;
  char boot_error[256];


  int exec_ready;


  int torn_down;
  int teardown_registered;


  tinynv_kernel_t download_kernel;
  unsigned download_block, download_bpt;
  int download_via_compute;

  tinynv_kernel_t keepalive_kernel;
  tinynv_gpu_t gpu;
  tinynv_exec_t exec;

  tinynv_alloc_t *allocs;
  int nallocs, cap_allocs;
};

struct tinynv_module {
  tinynv_device_t dev;
  void *image;
  size_t len;
  tinynv_cubin_t cubin;


  tinynv_exec_module_t loaded;
  int is_loaded;


  uint8_t *host_image;
  size_t host_len;
};

struct tinynv_kernel {
  tinynv_module_t mod;
  const tinynv_kernel_desc_t *desc;
  tinynv_image_t layout;
  int has_layout;
};


struct tinynv_stream { tinynv_device_t dev; uint64_t submitted; tinynv_exec_order_t ord; int legacy; };


struct tinynv_event { tinynv_device_t dev; uint64_t value, ce, q[2]; uint32_t epoch; };

static struct tinynv_device g_dev;
static int g_inited;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static void g_unlock(void *arg) { pthread_mutex_unlock((pthread_mutex_t *)arg); }
static void g_relock(void *arg) { pthread_mutex_lock((pthread_mutex_t *)arg); }

static void announce(tinynv_device_t d) {

  if (d->has_pci || atomic_exchange(&d->announced, 1)) return;
  fprintf(stderr, "tinynv: no gpu opened, running as a null device: memory is host memory and launches are reported, not executed\n");
}


static int put_down_lost(void) {
  int kind = tinynv_gpu_lost(&g_dev.gpu);
  if (!kind) return 0;
  g_dev.exec_ready = 0;
  if (kind == TINYNV_LOST_SERVER) {
    icd_say("teardown with the session to the card lost: no drain, no gsp unload; the session's owner (icudad) clears "
            "bus mastering as the session ends");
    return 1;
  }


  icd_say("teardown with the gpu lost but the session alive: no drain, no gsp unload; bus mastering is cleared before "
          "anything is let go");
  tinynv_gpu_close(&g_dev.gpu);
  return 1;
}


static void put_the_card_down_locked(void);


static void put_the_card_down(void *arg) {
  (void)arg;
  struct timespec ms = {0, 1000000};
  int got = 0;
  for (int i = 0; i < 35000 && !(got = !pthread_mutex_trylock(&g_lock)); i++) nanosleep(&ms, NULL);
  if (!got) {
    if (g_dev.booted)
      icd_say("the exit teardown could not take the driver lock in 35 s (another thread holds it); the card is NOT "
              "put down by this process, and icudad clears bus mastering as the session ends");
    return;
  }
  put_the_card_down_locked();
  pthread_mutex_unlock(&g_lock);
}
static void put_the_card_down_locked(void) {
  if (!g_dev.booted) return;

  g_dev.booted = 0;
  g_dev.torn_down = 1;


  if (g_dev.gpu.mm.leaked_n)
    icd_say("%llu bytes in %llu mappings were leaked rather than reused, because the mmu never acknowledged their "
            "invalidate. The card was not asked for memory again after that.",
            (unsigned long long)g_dev.gpu.mm.leaked_bytes, (unsigned long long)g_dev.gpu.mm.leaked_n);


  tinynv_gpu_note_transport(&g_dev.gpu, "the teardown");
  if (put_down_lost()) return;


  if (g_dev.exec_ready) {
    int drained = tinynv_exec_idle(&g_dev.exec);
    g_dev.exec.torn_down = 1;
    if (put_down_lost()) return;


    if (drained) {
      const char *skip = getenv("TINYNV_SKIP_UNLOAD_ON_DRAIN_FAIL");
      if (skip && *skip == '1') {
        icd_say("the exit-path drain failed; TINYNV_SKIP_UNLOAD_ON_DRAIN_FAIL=1, so the GSP is NOT unloaded and this "
                "process does NOT clear bus mastering (the card may still be executing); icudad clears it as the "
                "session ends");
        return;
      }
    }

    g_dev.exec.closing = 1;
    struct timespec ms = {0, 1000000};
    for (int i = 0; i < 2000 && g_dev.exec.waiters; i++) {
      pthread_mutex_unlock(&g_lock);
      nanosleep(&ms, NULL);
      pthread_mutex_lock(&g_lock);
    }
    if (g_dev.exec.waiters) {
      icd_say("%d waits did not leave the exec in 2 s; it is not torn down, and icudad clears bus mastering as the "
              "session ends", g_dev.exec.waiters);
      return;
    }


    tinynv_exec_put_down(&g_dev.exec);
    g_dev.exec_ready = 0;
  }
  tinynv_gpu_close(&g_dev.gpu);
}


#define WROTE_N 65536
static struct { const void *dst; size_t n; const char *what; } g_wrote[WROTE_N];
static _Atomic unsigned g_wrote_at;


#define REGION_N 8
static struct { const void *base; size_t n; const char *what; } g_regions[REGION_N];
static _Atomic unsigned g_regions_at;

void tinynv_note_host_region(const void *base, size_t n, const char *what) {
  if (!base || !n) return;
  unsigned i = atomic_fetch_add(&g_regions_at, 1);
  if (i < REGION_N) { g_regions[i].base = base; g_regions[i].n = n; g_regions[i].what = what; }
}

void tinynv_note_host_write(const void *dst, size_t n, const char *what) {
  unsigned i = atomic_fetch_add(&g_wrote_at, 1);
  if (i < WROTE_N) { g_wrote[i].dst = dst; g_wrote[i].n = n; g_wrote[i].what = what; }
}


void tinynv_dump_host_writes(int sig) {
  unsigned at = atomic_load(&g_wrote_at), nreg = atomic_load(&g_regions_at);
  if (!at && !nreg) return;


  const char *dir = getenv("TMPDIR");
  char path[512];
  snprintf(path, sizeof(path), "%stinynv-writes-%d.txt", dir && *dir ? dir : "/tmp/", (int)getpid());
  FILE *f = fopen(path, "w");
  fprintf(stderr, "tinynv: signal %d. every host span this driver wrote is in %s (%u writes, %u standing regions)\n",
          sig, f ? path : "(could not be written)", at, nreg);
  if (!f) return;
  fprintf(f, "# every host address libtinynv wrote, oldest first. signal %d, pid %d.\n", sig, (int)getpid());
  fprintf(f, "# an address inside one of these was written by this driver. inside none of them, it was not.\n");
  for (unsigned i = 0; i < nreg && i < REGION_N; i++)
    fprintf(f, "region %p %p %zu %s\n", g_regions[i].base,
            (const void *)((const char *)g_regions[i].base + g_regions[i].n), g_regions[i].n, g_regions[i].what);
  if (at > WROTE_N) fprintf(f, "# TRUNCATED: %u writes happened, %u recorded\n", at, WROTE_N);
  for (unsigned i = 0; i < at && i < WROTE_N; i++)
    fprintf(f, "write %p %p %zu %s\n", g_wrote[i].dst,
            (const void *)((const char *)g_wrote[i].dst + g_wrote[i].n), g_wrote[i].n, g_wrote[i].what);
  fclose(f);
}

static int device_boot(tinynv_device_t d) {
  if (d->boot_failed) return tinynv_fail("the gpu did not finish booting and this process will not try again: %s", d->boot_error);
  if (d->booted) return 0;
  if (d->torn_down) return tinynv_fail("the gpu has been put down for good; this process cannot use it again");
  if (!d->has_pci) return tinynv_fail("no gpu: this is the null device");
#ifdef ICUDA_TENSOR_UNLOCK
  if (tinynv_tensor_option_check()) return -1;
#else
  if (tinynv_tensor_unlock_cut()) return -1;
#endif


  if (!d->teardown_registered) {
    if (icd_atexit_teardown(d->pci, put_the_card_down, NULL) != ICD_OK)
      return tinynv_fail("the exit teardown could not be registered, so the card is not opened: %s", icd_last_error());
    d->teardown_registered = 1;
  }


  if (icd_crash_install() != ICD_OK)
    return tinynv_fail("the crash handler could not be installed, so the card is not opened: %s", icd_last_error());


  if (tinynv_gpu_open(&d->gpu, d->pci)) { tinynv_dev_open_failed(&d->gpu.dev); return -1; }
  d->booted = 1;


#define BOOT_STAGE(call) do { if (call) { d->boot_failed = 1; snprintf(d->boot_error, sizeof d->boot_error, "%s", tinynv_last_error()); \
    fprintf(stderr, "libtinynv: boot stage failed: %s\n", d->boot_error); return tinynv_fail("%s", d->boot_error); } } while (0)
  BOOT_STAGE(tinynv_gpu_boot_firmware(&d->gpu));
  BOOT_STAGE(tinynv_gsp_init_objects(&d->gpu) || tinynv_gsp_init_channel(&d->gpu) || tinynv_gsp_init_gr_context(&d->gpu) ||
             tinynv_gsp_open_client(&d->gpu) || tinynv_gsp_init_queues(&d->gpu));


  {
    uint32_t lo = tinynv_rd32(&d->gpu.dev, NV_PFB_PRI_MMU_WPR2_ADDR_LO);
    uint32_t hi = tinynv_rd32(&d->gpu.dev, NV_PFB_PRI_MMU_WPR2_ADDR_HI);


    uint64_t wlo = (uint64_t)(lo >> 4) << 12, whi = hi ? (((uint64_t)(hi >> 4) << 12) + 0x1000) : 0;
    char line[256];
    int rc = tinynv_mm_check_fw_carveout(&d->gpu.mm, wlo, whi, line, sizeof line);
    fprintf(stderr, "libtinynv: firmware carveout: held back %llu MB of %llu MB (the sizes handed to the firmware sum "
                    "to %llu MB); %s\n",
            (unsigned long long)(TINYNV_FW_RESERVE_TOP >> 20), (unsigned long long)(d->gpu.dev.vram_size >> 20),
            (unsigned long long)(TINYNV_FW_CARVEOUT_ESTIMATE >> 20), rc ? tinynv_last_error() : line);
    if (rc) {
      const char *e = getenv("TINYNV_FW_RESERVE_CHECK");
      if (!(e && *e == '0')) BOOT_STAGE(1);
      fprintf(stderr, "libtinynv: carrying on anyway (TINYNV_FW_RESERVE_CHECK=0 was asked for): nothing above the "
                      "manager's top is safe to touch this run\n");
    }
  }
  BOOT_STAGE(tinynv_exec_init(&d->gpu, &d->exec));
  d->exec.unlock = g_unlock;
  d->exec.relock = g_relock;
  d->exec.lock_arg = &g_lock;
  d->exec_ready = 1;

#undef BOOT_STAGE


  {


    { const char *e = getenv("TINYNV_DOWNLOAD_VIA_COMPUTE");
      d->download_via_compute = e && *e && *e != '0';


      if (d->download_via_compute)
        fprintf(stderr, "libtinynv: downloads are served by a caller's kernel on the compute engine (was asked for)%s\n",
                d->download_kernel ? "" : " - but NO KERNEL HAS BEEN REGISTERED, so the copy engine still serves them"); }

    const char *e = getenv("TINYNV_SENSORS");
    if (!e || *e != '0') {
      if (tinynv_gsp_sensors_init(&d->gpu, TINYNV_RUSD_POLL_THERMAL | TINYNV_RUSD_POLL_POWER |
                                           TINYNV_RUSD_POLL_CLOCK | TINYNV_RUSD_POLL_PERF, 1000))


        fprintf(stderr, "libtinynv: sensors are not available on this card (%s); everything else is unaffected\n",
                tinynv_last_error());
      else


        fprintf(stderr, "libtinynv: sensors are on (%s); tinynv-smi reads them without touching the card\n",
                e ? "was asked for" : "the default");
    } else {
      fprintf(stderr, "libtinynv: sensors are off (was asked for); tinynv-smi will have nothing to read\n");
    }
  }
  return 0;
}

static int booted(tinynv_device_t d) {


  pthread_mutex_lock(&g_lock);
  int rc = device_boot(d);
  pthread_mutex_unlock(&g_lock);
  return rc;
}


static int module_fits_card(tinynv_device_t d, tinynv_module_t m) {
  uint32_t cc = tinynv_arch_cc(d->gpu.dev.architecture), sm = m->cubin.sm_arch;
  if (tinynv_arch_sm_fits(sm, cc)) return 0;
  const char *v = getenv("TINYNV_ARCH_CHECK");
  if (v && *v == '0') {
    fprintf(stderr, "libtinynv: WARNING sm_%u code on %s (compute %u.%u) - TINYNV_ARCH_CHECK=0, loading anyway\n", sm,
            d->gpu.dev.chip_name, cc / 10, cc % 10);
    return 0;
  }
  return tinynv_fail("this binary carries sm_%u code, which cannot run on %s (compute %u.%u): rebuild for the card "
                     "(ARCH=%s), or select the matching build directory", sm, d->gpu.dev.chip_name, cc / 10, cc % 10,
                     cc == 120 ? "sm_120a" : cc == 89 ? "sm_89" : cc == 86 ? "sm_86" : "?");
}

static tinynv_alloc_t *find_alloc(tinynv_device_t d, uint64_t va) {
  for (int i = 0; i < d->nallocs; i++) if (d->allocs[i].va == va) return &d->allocs[i];
  return NULL;
}

tinynv_status_t tinynv_init(void) {
  pthread_mutex_lock(&g_lock);
  if (g_inited) { pthread_mutex_unlock(&g_lock); return TINYNV_OK; }
  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.owner = getpid();


  const char *pv = getenv("TINYNV_PATHS");
  if (pv && !strcmp(pv, "1")) fprintf(stderr, "libtinynv: paths (TINYNV_PATHS=1): firmware %s\n", tinynv_fw_root());

  const char *sock = getenv("TINYNV_SOCKET");


  if (sock && !*sock) sock = NULL;


  // port: pci_sysfs.c (Linux, TINYNV_PCI) is not ported (audit A-B: do not import).
  if (sock && icd_open_tinygpu(sock, &g_dev.pci) == ICD_OK) g_dev.has_pci = 1;
  else if (sock) tinynv_fail("%s", icd_last_error());


  const char *rec = getenv("ICUDA_RECORD");
  if (g_dev.has_pci && rec && *rec && icd_record_start(g_dev.pci, rec, tinynv_build_id()) != ICD_OK) {
    tinynv_fail("ICUDA_RECORD is set and the recording cannot start: %s", icd_last_error());
    icd_close(g_dev.pci);
    g_dev.pci = NULL;
    g_dev.has_pci = 0;
  }


  if (!g_dev.has_pci && sock) {
    g_inited = 1;
    pthread_mutex_unlock(&g_lock);
    return tinynv_fail("a gpu was named but could not be opened: %s", tinynv_last_error()), TINYNV_ERR_NODEV;
  }
  g_inited = 1;
  pthread_mutex_unlock(&g_lock);
  return TINYNV_OK;
}

void tinynv_test_attach(icd_dev_t *pci) {
  pthread_mutex_lock(&g_lock);
  g_dev.pci = pci;
  g_dev.has_pci = pci != NULL;
  g_dev.owner = getpid();
  g_inited = 1;
  pthread_mutex_unlock(&g_lock);
}
void tinynv_test_exec(int booted, const char *poison) {
  pthread_mutex_lock(&g_lock);
  g_dev.booted = booted;
  memset(&g_dev.exec, 0, sizeof g_dev.exec);
  g_dev.exec.g = booted ? &g_dev.gpu : NULL;
  if (poison) {
    g_dev.exec.poisoned = 1;
    snprintf(g_dev.exec.poison_why, sizeof g_dev.exec.poison_why, "%s", poison);
  }
  pthread_mutex_unlock(&g_lock);
}

int tinynv_device_count(void) { return 1; }

tinynv_status_t tinynv_device_get(tinynv_device_t *out, int ordinal) {
  if (ordinal != 0) return TINYNV_ERR_NODEV;
  if (!g_inited && tinynv_init() != TINYNV_OK) return TINYNV_ERR_DRIVER;
  *out = &g_dev;
  return TINYNV_OK;
}

tinynv_status_t tinynv_device_cc(tinynv_device_t d, unsigned *cc) {
  if (!d || !cc) return TINYNV_ERR_INVALID;
  *cc = 0;
  if (!d->has_pci) return tinynv_fail("the null device has no card to read an architecture from"), TINYNV_ERR_NODEV;
  pthread_mutex_lock(&g_lock);
  uint32_t arch = 0;
  int bad = 0;
  if (d->booted) {
    arch = d->gpu.dev.architecture;
  } else {


    icd_bar_t m;
    if (icd_bar_open(d->pci, 0, 0, 0x1000, &m) != ICD_OK) {
      tinynv_fail("opening BAR0 for a peek: %s", icd_last_error());
      bad = 1;
    } else {
      uint32_t boot0 = nv_rd32(&m, NV_PMC_BOOT_0), boot42 = nv_rd32(&m, NV_PMC_BOOT_42);
      icd_bar_close(&m);
      if (boot0 == 0xffffffff || boot42 == 0xffffffff) bad = 2;
      else arch = NV_GET(boot42, NV_PMC_BOOT_42, ARCHITECTURE);
    }
  }
  pthread_mutex_unlock(&g_lock);
  if (bad == 1) return TINYNV_ERR_DRIVER;
  if (bad == 2) return tinynv_fail("the card's register window reads all ones: it is not decoding"), TINYNV_ERR_DRIVER;
  *cc = tinynv_arch_cc(arch);
  if (!*cc) return tinynv_fail("architecture %#x is not one this driver knows", arch), TINYNV_ERR_DRIVER;
  return TINYNV_OK;
}

tinynv_status_t tinynv_device_props(tinynv_device_t d, tinynv_device_props_t *p) {
  if (!p) return TINYNV_ERR_INVALID;
  memset(p, 0, sizeof(*p));


  if (!d) return tinynv_fail("no device to describe (driver init failed)"), TINYNV_ERR_INVALID;
  p->warp_size = 32;
  p->max_threads_per_block = 1024;
  p->max_shared_per_block = 48 * 1024;


  p->max_shared_per_sm = TINYNV_SMEM_MAX_PER_BLOCK;

  if (!d->has_pci) {
    snprintf(p->name, sizeof(p->name), "tinynv-null (no gpu)");
    return TINYNV_OK;
  }


  if (booted(d)) return TINYNV_ERR_DRIVER;

  const tinynv_gsp_t *gsp = &d->gpu.gsp;

  unsigned sm = gsp->sm_version, lo = sm & 0xff;
  if (sm == 0xa04) { p->cc_major = 12; p->cc_minor = 0; }
  else { p->cc_major = (int)((sm >> 8) & 0xff); p->cc_minor = (int)(lo > 0xf ? lo >> 4 : lo); }

  snprintf(p->name, sizeof(p->name), "%s (sm_%d%d)", d->gpu.dev.chip_name, p->cc_major, p->cc_minor);


  p->total_mem = d->gpu.mm.pa.size;


  uint64_t sms = (uint64_t)gsp->num_tpcs * gsp->max_sm_per_tpc;
  if (!sms || sms > INT_MAX || gsp->num_tpcs > (uint64_t)gsp->max_gpcs * gsp->max_tpc_per_gpc)
    return tinynv_fail("the GPU reports %u enabled TPCs of %u SMs on a die of %u partitions of %u", gsp->num_tpcs,
                       gsp->max_sm_per_tpc, gsp->max_gpcs, gsp->max_tpc_per_gpc), TINYNV_ERR_DRIVER;
  p->sm_count = (int)sms;
  return TINYNV_OK;
}

tinynv_status_t tinynv_module_load(tinynv_device_t d, const void *cubin, size_t len, tinynv_module_t *out) {
  if (!cubin || !len) return TINYNV_ERR_INVALID;


  tinynv_module_t m = calloc(1, sizeof(*m));
  if (!m) return tinynv_fail("out of memory for a module"), TINYNV_ERR_INVALID;
  m->dev = d;
  m->image = malloc(len);
  if (!m->image) { free(m); return tinynv_fail("out of memory for a %zu-byte module", len), TINYNV_ERR_INVALID; }
  memcpy(m->image, cubin, m->len = len);
  if (tinynv_cubin_parse(m->image, m->len, &m->cubin)) {
    free(m->image);
    free(m);
    return TINYNV_ERR_INVALID;
  }
  *out = m;
  return TINYNV_OK;
}


static int module_drained(tinynv_module_t m) {
  if (!m->is_loaded || m->dev->torn_down || !m->dev->booted) return 0;
  return tinynv_exec_idle_yield(&m->dev->exec);
}
int (*tinynv_module_unload_drain)(tinynv_module_t) = module_drained;


static int foreign(tinynv_device_t d) { return d->pci ? icd_foreign(d->pci) : getpid() != d->owner; }

tinynv_status_t tinynv_module_unload(tinynv_module_t m) {
  if (!m) return TINYNV_ERR_INVALID;
  if (!foreign(m->dev)) {
    pthread_mutex_lock(&g_lock);
    if (tinynv_module_unload_drain(m)) {
      char why[256];
      const char *said = tinynv_last_error();
      snprintf(why, sizeof why, "%s", strcmp(said, "no error") ? said : "the drain recorded no reason");
      tinynv_fail("module unload REFUSED: the device did not drain (%s), so a kernel from this module may still be "
                  "running; the module, its code and its kernels stay loaded - unload it again once the device is idle", why);
      pthread_mutex_unlock(&g_lock);
      return TINYNV_ERR_DRIVER;
    }
    if (m->is_loaded && !m->dev->torn_down) tinynv_exec_unload(&m->dev->gpu.mm, &m->loaded);
    pthread_mutex_unlock(&g_lock);
  }
  tinynv_cubin_free(&m->cubin);
  free(m->image);
  free(m->host_image);
  free(m);
  return TINYNV_OK;
}


tinynv_status_t tinynv_get_global(tinynv_module_t m, const char *name, tinynv_devptr_t *addr, size_t *size) {
  if (!m || !name || !addr || !size) return TINYNV_ERR_INVALID;
  uint64_t off = 0, sz = 0;
  if (tinynv_cubin_global(&m->cubin, name, &off, &sz)) return TINYNV_ERR_INVALID;
  if (!m->cubin.nkernels) return tinynv_fail("module has no kernels to lay its image out by"), TINYNV_ERR_INVALID;
  tinynv_device_t d = m->dev;
  if (d->has_pci) {
    if (booted(d)) return TINYNV_ERR_DRIVER;
    pthread_mutex_lock(&g_lock);
    if (!m->is_loaded) {
      if (module_fits_card(d, m) || tinynv_exec_load(&d->exec, &m->cubin, m->cubin.kernels[0].name, &m->loaded)) {
        pthread_mutex_unlock(&g_lock);
        return TINYNV_ERR_DRIVER;
      }
      m->is_loaded = 1;
    }
    uint64_t base = m->loaded.mem.va, len = m->loaded.layout.len;
    pthread_mutex_unlock(&g_lock);
    if (off > len || sz > len - off)
      return tinynv_fail("global '%s' at %llu+%llu falls outside the %llu byte image", name, (unsigned long long)off,
                         (unsigned long long)sz, (unsigned long long)len), TINYNV_ERR_DRIVER;
    *addr = base + off;
    *size = (size_t)sz;
    return TINYNV_OK;
  }
  if (!m->host_image) {
    tinynv_image_t im;
    if (tinynv_cubin_image(&m->cubin, m->cubin.kernels[0].name, 1, &im)) return TINYNV_ERR_INVALID;
    m->host_image = im.bytes; m->host_len = im.len;
    im.bytes = NULL;
    tinynv_image_free(&im);
  }
  if (off > m->host_len || sz > m->host_len - off)
    return tinynv_fail("global '%s' at %llu+%llu falls outside the %zu byte image", name, (unsigned long long)off,
                       (unsigned long long)sz, m->host_len), TINYNV_ERR_DRIVER;
  *addr = (tinynv_devptr_t)(uintptr_t)(m->host_image + off);
  *size = (size_t)sz;
  return TINYNV_OK;
}

tinynv_status_t tinynv_get_kernel(tinynv_module_t m, const char *name, tinynv_kernel_t *out) {
  if (!m || !name) return TINYNV_ERR_INVALID;
  const tinynv_kernel_desc_t *d = tinynv_cubin_kernel(&m->cubin, name);
  if (!d) return TINYNV_ERR_INVALID;
  tinynv_kernel_t k = calloc(1, sizeof(*k));
  if (!k) return tinynv_fail("out of memory for a kernel handle"), TINYNV_ERR_INVALID;
  k->mod = m;
  k->desc = d;
  *out = k;
  return TINYNV_OK;
}

tinynv_status_t tinynv_kernel_info(tinynv_kernel_t k, tinynv_kernel_info_t *i) {
  if (!k) return TINYNV_ERR_INVALID;
  memset(i, 0, sizeof(*i));
  const tinynv_kernel_desc_t *d = k->desc;

  i->param_base = (int)d->param_base;
  i->regs = (int)d->regs;
  i->static_smem = (int)d->static_smem;
  i->max_threads = (int)tinynv_kernel_thread_limit(d);


  const tinynv_cubin_t *cb = &k->mod->cubin;
  i->const_size_bytes = (int)cb->const3_size;
  i->local_size_bytes = (int)d->min_stack;
  i->cache_mode_ca = 0;
  i->cluster_size_must_be_set = d->explicit_cluster ? 1 : 0;
  for (int c = 0; c < 3; c++) i->required_cluster[c] = (int)d->cluster_dim[c];
  i->attr_reported = (1u << 2) | (1u << 3) | (1u << 7) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13);
  if (cb->ptx_version >= 0) { i->ptx_version = cb->ptx_version; i->attr_reported |= 1u << 5; }


  if (!i->max_threads)
    return tinynv_fail("kernel %s declares %u registers per thread, more than any block can hold", d->name, d->regs),
           TINYNV_ERR_INVALID;
  int n = d->nparams;
  if (n > (int)(sizeof(i->params) / sizeof(i->params[0]))) return tinynv_fail("kernel %s has %d parameters, the interface carries %zu",
                                                                              d->name, n, sizeof(i->params) / sizeof(i->params[0])),
                                                                   TINYNV_ERR_INVALID;
  i->num_params = n;
  for (int j = 0; j < n; j++) {
    i->params[j].offset = (int)d->params[j].offset;
    i->params[j].size = (int)d->params[j].size;
  }
  return TINYNV_OK;
}


tinynv_status_t tinynv_malloc(tinynv_device_t d, size_t n, tinynv_devptr_t *out) {
  announce(d);
  if (d->has_pci) {
    if (booted(d)) return TINYNV_ERR_DRIVER;
    pthread_mutex_lock(&g_lock);
    if (d->nallocs == d->cap_allocs) {
      int cap = d->cap_allocs ? d->cap_allocs * 2 : 16;
      tinynv_alloc_t *a = realloc(d->allocs, (size_t)cap * sizeof(*a));
      if (!a) { pthread_mutex_unlock(&g_lock); return TINYNV_ERR_OOM; }
      d->allocs = a;
      d->cap_allocs = cap;
    }
    char tg[56];
    snprintf(tg, sizeof(tg), "cudaMalloc %zu bytes", n);
    tinynv_va_tag_set(tg);


    static long slack_kb = -1;
    if (slack_kb < 0) { const char *se = getenv("TINYNV_ALLOC_SLACK_KB"); slack_kb = se && *se ? atol(se) : 64; if (slack_kb < 0) slack_kb = 0; }


    uint64_t pad = (uint64_t)(slack_kb < (1l << 20) ? slack_kb : (1l << 20)) * 1024, want = (uint64_t)(n ? n : 1);
    if (want > (1ull << 62) - pad) {
      tinynv_va_tag_set(NULL);
      pthread_mutex_unlock(&g_lock);
      return tinynv_fail("cudaMalloc of %zu bytes: no device has that much memory", n), TINYNV_ERR_OOM;
    }
    if (d->torn_down) {
      tinynv_va_tag_set(NULL);
      pthread_mutex_unlock(&g_lock);
      return tinynv_fail("cudaMalloc of %zu bytes: the gpu has been put down", n), TINYNV_ERR_DRIVER;
    }
    tinynv_vmap_t map;
    int mrc = tinynv_exec_alloc_zeroed(&d->exec, want + pad, &map);
    tinynv_va_tag_set(NULL);
    if (mrc == TINYNV_EXEC_ALLOC_NOMEM) {
      pthread_mutex_unlock(&g_lock);
      return TINYNV_ERR_OOM;
    }
    if (mrc) {
      pthread_mutex_unlock(&g_lock);
      return tinynv_fail("cudaMalloc of %zu bytes: %s", n, tinynv_last_error()), TINYNV_ERR_DRIVER;
    }
    tinynv_alloc_t *a = &d->allocs[d->nallocs];
    a->map = map;
    a->va = a->map.va;
    a->size = n ? n : 1;
    d->nallocs++;
    *out = (tinynv_devptr_t)a->va;
    pthread_mutex_unlock(&g_lock);
    return TINYNV_OK;
  }


  void *p = NULL;
  if (posix_memalign(&p, TINYNV_DEVPTR_ALIGN, n ? n : 1)) p = NULL;
  *out = 0;
  if (!p) return TINYNV_ERR_OOM;
  memset(p, 0, n ? n : 1);


  pthread_mutex_lock(&g_lock);
  if (d->nallocs == d->cap_allocs) {
    int cap = d->cap_allocs ? d->cap_allocs * 2 : 16;
    tinynv_alloc_t *a = realloc(d->allocs, (size_t)cap * sizeof(*a));
    if (!a) { pthread_mutex_unlock(&g_lock); free(p); return TINYNV_ERR_OOM; }
    d->allocs = a;
    d->cap_allocs = cap;
  }
  d->allocs[d->nallocs++] = (tinynv_alloc_t){ .va = (uint64_t)(uintptr_t)p, .size = n ? n : 1 };
  pthread_mutex_unlock(&g_lock);
  *out = (tinynv_devptr_t)(uintptr_t)p;
  return TINYNV_OK;
}

tinynv_ptr_kind_t tinynv_ptr_kind(tinynv_device_t d, const void *ptr, size_t n) {
  uint64_t p = (uint64_t)(uintptr_t)ptr, end;
  if (!n) n = 1;
  if (__builtin_add_overflow(p, (uint64_t)n, &end)) return TINYNV_PTR_BAD;
  if (!d) return TINYNV_PTR_HOST;
  tinynv_ptr_kind_t kind = TINYNV_PTR_HOST;
  pthread_mutex_lock(&g_lock);
  for (int i = 0; i < d->nallocs; i++) {
    uint64_t b = d->allocs[i].va, sz = d->allocs[i].size;
    if (p >= b && p - b < sz) { kind = end - b <= sz ? TINYNV_PTR_DEVICE : TINYNV_PTR_BAD; break; }
    if (b > p && b < end) kind = TINYNV_PTR_BAD;
  }
  pthread_mutex_unlock(&g_lock);
  return kind;
}

int tinynv_device_last_fault(tinynv_device_t d, uint64_t *va, uint32_t *type, uint32_t *access, uint32_t *sm_esr) {
  if (!d || !d->has_pci || !d->booted) return 0;
  const tinynv_gsp_t *gsp = &d->gpu.gsp;
  if (gsp->fault_have) {
    if (va) *va = gsp->fault_va;
    if (type) *type = gsp->fault_type;
    if (access) *access = gsp->fault_access;
    return 1;
  }
  if (gsp->fault_sm_have) {
    if (sm_esr) *sm_esr = gsp->fault_sm_esr;
    return 2;
  }
  return 0;
}

tinynv_status_t tinynv_free(tinynv_device_t d, tinynv_devptr_t p) {
  if (d->has_pci) {

    if (d->torn_down) return TINYNV_OK;
    pthread_mutex_lock(&g_lock);


    if (d->booted && tinynv_exec_idle(&d->exec)) { pthread_mutex_unlock(&g_lock); return TINYNV_ERR_DRIVER; }
    if (d->booted) tinynv_exec_release_parked(&d->exec);
    tinynv_alloc_t *a = find_alloc(d, (uint64_t)p);
    if (!a) {
      pthread_mutex_unlock(&g_lock);

      return tinynv_fail("free: %#llx is not the base of any allocation", (unsigned long long)p), TINYNV_ERR_INVALID;
    }
    tinynv_vmap_free(&d->gpu.mm, &a->map);
    *a = d->allocs[--d->nallocs];
    pthread_mutex_unlock(&g_lock);
    return TINYNV_OK;
  }
  pthread_mutex_lock(&g_lock);
  tinynv_alloc_t *a = find_alloc(d, (uint64_t)p);
  if (a) *a = d->allocs[--d->nallocs];
  pthread_mutex_unlock(&g_lock);
  if (!a) return tinynv_fail("free: %#llx is not the base of any allocation", (unsigned long long)p), TINYNV_ERR_INVALID;
  free((void *)(uintptr_t)p);
  return TINYNV_OK;
}


#define ON_GPU(s) ((s) && (s)->dev->has_pci)
#define NEED_GPU(s) do { if (booted((s)->dev)) return TINYNV_ERR_DRIVER; } while (0)


static int null_stream_on_card(const char *what) {
  if (!g_dev.has_pci) return 0;
  tinynv_fail("%s: a NULL stream on a card (only the null device takes NULL, as host memory)", what);
  return 1;
}
#define NO_NULL_STREAM(s, what) do { if (!(s) && null_stream_on_card(what)) return TINYNV_ERR_INVALID; } while (0)


static int put_down_fail(void) { tinynv_fail("the gpu has been put down for good; this process cannot use it again"); return -1; }

#define WITH_LOCK(expr) ({ pthread_mutex_lock(&g_lock); int rc_ = g_dev.torn_down ? put_down_fail() : (expr); \
                           pthread_mutex_unlock(&g_lock); rc_; })


static tinynv_exec_order_t *ord_of(tinynv_stream_t s) { return s && !s->legacy ? &s->ord : NULL; }
#define WITH_STREAM(s, expr) ({ pthread_mutex_lock(&g_lock); int rc_; if (g_dev.torn_down) rc_ = put_down_fail(); \
                                else { (s)->dev->exec.ord = ord_of(s); rc_ = (expr); (s)->dev->exec.ord = NULL; } \
                                pthread_mutex_unlock(&g_lock); rc_; })

tinynv_status_t tinynv_memcpy_htod(tinynv_stream_t s, tinynv_devptr_t dst, const void *src, size_t n) {
  NO_NULL_STREAM(s, "memcpy_htod");
  if (ON_GPU(s)) {
    NEED_GPU(s);
    return WITH_STREAM(s, tinynv_exec_upload(&s->dev->exec, (uint64_t)dst, src, n)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
  }
  memcpy((void *)(uintptr_t)dst, src, n);
  return TINYNV_OK;
}

static tinynv_status_t launch_locked(tinynv_stream_t s, tinynv_kernel_t k, unsigned gx, unsigned gy, unsigned gz,
                                     unsigned bx, unsigned by, unsigned bz, unsigned dyn_smem, const void *params,
                                     size_t params_len, int internal);


static tinynv_status_t download_by_kernel(tinynv_stream_t s, void *dst, uint64_t src_va, size_t n) {
  tinynv_device_t d = s->dev;
  tinynv_kernel_info_t info;
  if (tinynv_kernel_info(d->download_kernel, &info) != TINYNV_OK) return TINYNV_ERR_DRIVER;
  const size_t stage = tinynv_exec_stage_bytes();
  uint8_t *p = dst;
  for (size_t off = 0; off < n; off += stage) {
    uint64_t chunk = n - off < stage ? n - off : stage;
    uint8_t params[64];
    memset(params, 0, sizeof(params));
    uint64_t a = tinynv_exec_stage_va(&d->exec), b = src_va + off;


    memcpy(params + info.params[0].offset, &a, 8);
    memcpy(params + info.params[1].offset, &b, 8);
    memcpy(params + info.params[2].offset, &chunk, 8);
    uint64_t per_block = (uint64_t)d->download_block * d->download_bpt;
    uint64_t blocks = (chunk + per_block - 1) / per_block;
    if (blocks > 0xffffffffull) return tinynv_fail("a %llu byte download needs %llu blocks", (unsigned long long)chunk,
                                                   (unsigned long long)blocks), TINYNV_ERR_INVALID;


    pthread_mutex_lock(&g_lock);
    tinynv_status_t rc = TINYNV_OK;
    if (d->torn_down) rc = (put_down_fail(), TINYNV_ERR_DRIVER);
    if (rc == TINYNV_OK) {
      d->exec.ord = ord_of(s);
      if (tinynv_exec_stage_claim(&d->exec)) rc = TINYNV_ERR_DRIVER;
      d->exec.ord = NULL;
    }
    if (rc == TINYNV_OK)
      rc = launch_locked(s, d->download_kernel, (unsigned)blocks, 1, 1, d->download_block, 1, 1, 0, params,
                         (size_t)info.params[2].offset + 8, 1);
    if (rc == TINYNV_OK && tinynv_exec_stage_idle(&d->exec)) rc = TINYNV_ERR_DRIVER;
    if (rc == TINYNV_OK) {
      tinynv_note_host_write(p + off, (size_t)chunk, "download by kernel: stage -> caller");
      memcpy(p + off, tinynv_exec_stage_host(&d->exec), (size_t)chunk);
    }
    pthread_mutex_unlock(&g_lock);
    if (rc != TINYNV_OK) return rc;
  }
  return TINYNV_OK;
}

tinynv_status_t tinynv_set_download_kernel(tinynv_device_t d, tinynv_kernel_t k, unsigned block_threads,
                                           unsigned bytes_per_thread) {
  if (!d || !k) return TINYNV_ERR_INVALID;


  tinynv_kernel_info_t info;
  if (tinynv_kernel_info(k, &info) != TINYNV_OK) return TINYNV_ERR_INVALID;
  if (info.num_params != 3)
    return tinynv_fail("a download kernel takes exactly three parameters - destination, source, byte count - and this "
                       "one declares %d", info.num_params), TINYNV_ERR_INVALID;
  for (int i = 0; i < 3; i++)
    if (info.params[i].size != 8)
      return tinynv_fail("a download kernel's parameter %d is %d bytes; all three must be 8", i, info.params[i].size),
             TINYNV_ERR_INVALID;
  if (!block_threads || !bytes_per_thread)
    return tinynv_fail("a download kernel needs a non-zero block size and bytes per thread; got %u and %u",
                       block_threads, bytes_per_thread), TINYNV_ERR_INVALID;
  d->download_kernel = k;
  d->download_block = block_threads;
  d->download_bpt = bytes_per_thread;
  return TINYNV_OK;
}

tinynv_status_t tinynv_set_keepalive_kernel(tinynv_device_t d, tinynv_kernel_t k) {
  if (!d || !k) return TINYNV_ERR_INVALID;
  tinynv_kernel_info_t info;
  if (tinynv_kernel_info(k, &info) != TINYNV_OK) return TINYNV_ERR_INVALID;
  if (info.num_params != 2 || info.params[0].size != 8 || info.params[1].size != 8)
    return tinynv_fail("a keep-alive kernel takes exactly two 8-byte parameters - the flag's address and a cycle budget - "
                       "and this one declares %d", info.num_params), TINYNV_ERR_INVALID;
  d->keepalive_kernel = k;
  if (d->exec.keepalive)
    fprintf(stderr, "libtinynv: keep-alive on (was asked for): after every synchronisation a lent kernel keeps the compute "
                    "engine scheduled until the next chain is handed over, %u us at most\n", d->exec.keepalive_us);
  return TINYNV_OK;
}


static void keepalive_launch(tinynv_stream_t s) {
  tinynv_device_t d = s->dev;


  tinynv_kernel_info_t info;
  if (tinynv_kernel_info(d->keepalive_kernel, &info) != TINYNV_OK) {
    fprintf(stderr, "libtinynv: the keep-alive kernel cannot be described (%s); it is off from here\n", tinynv_last_error());
    pthread_mutex_lock(&g_lock);
    d->exec.keepalive = 0;
    pthread_mutex_unlock(&g_lock);
    return;
  }
  pthread_mutex_lock(&g_lock);
  if (d->torn_down || d->exec.launches_since_ka < TINYNV_KEEPALIVE_MIN_LAUNCHES) { pthread_mutex_unlock(&g_lock); return; }
  uint64_t flag_va = 0;
  if (tinynv_exec_keepalive_arm(&d->exec, &flag_va)) {
    fprintf(stderr, "libtinynv: the keep-alive could not be armed (%s); it is off from here\n", tinynv_last_error());
    d->exec.keepalive = 0;
    pthread_mutex_unlock(&g_lock);
    return;
  }
  uint8_t params[64];
  memset(params, 0, sizeof(params));
  uint64_t cycles = (uint64_t)d->exec.keepalive_us * 3000ull;
  memcpy(params + info.params[0].offset, &flag_va, 8);
  memcpy(params + info.params[1].offset, &cycles, 8);
  tinynv_status_t rc = launch_locked(s, d->keepalive_kernel, 1, 1, 1, 32, 1, 1, 0, params, (size_t)info.params[1].offset + 8, 1);
  tinynv_exec_set_internal(&d->exec, 1);
  if (rc == TINYNV_OK && tinynv_exec_flush(&d->exec)) rc = TINYNV_ERR_DRIVER;
  tinynv_exec_set_internal(&d->exec, 0);
  d->exec.ka_value = d->exec.timeline;
  if (rc != TINYNV_OK) {
    fprintf(stderr, "libtinynv: the keep-alive launch failed (%s); it is off from here\n", tinynv_last_error());
    tinynv_exec_keepalive_release(&d->exec, 1);
    d->exec.keepalive = 0;
  }
  pthread_mutex_unlock(&g_lock);
}

tinynv_status_t tinynv_graph_begin(tinynv_stream_t s) {
  if (!ON_GPU(s)) return TINYNV_ERR_UNSUPPORTED;
  NEED_GPU(s);
  int rc = WITH_LOCK(tinynv_exec_graph_begin(&s->dev->exec));
  return rc == 1 ? TINYNV_ERR_UNSUPPORTED : rc ? TINYNV_ERR_DRIVER : TINYNV_OK;
}
tinynv_status_t tinynv_graph_end(tinynv_stream_t s, tinynv_graph_t *out) {
  if (out) *out = NULL;
  if (!ON_GPU(s) || !out) return TINYNV_ERR_UNSUPPORTED;
  tinynv_graph_rec_t *r = NULL;
  int rc = WITH_LOCK(tinynv_exec_graph_end(&s->dev->exec, &r));
  *out = (tinynv_graph_t)r;
  return rc ? TINYNV_ERR_DRIVER : TINYNV_OK;
}
tinynv_status_t tinynv_graph_launch(tinynv_stream_t s, tinynv_graph_t g) {
  if (!ON_GPU(s) || !g) return TINYNV_ERR_INVALID;
  NEED_GPU(s);
  s->submitted++;
  return WITH_LOCK(tinynv_exec_graph_launch(&s->dev->exec, (tinynv_graph_rec_t *)g)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
}
void tinynv_graph_free(tinynv_stream_t s, tinynv_graph_t g) {
  if (!g || !s) return;
  s->dev->exec.torn_down = s->dev->torn_down;
  WITH_LOCK((tinynv_exec_graph_free(&s->dev->exec, (tinynv_graph_rec_t *)g), 0));
}

tinynv_status_t tinynv_memcpy_dtoh(tinynv_stream_t s, void *dst, tinynv_devptr_t src, size_t n) {
  NO_NULL_STREAM(s, "memcpy_dtoh");
  if (ON_GPU(s)) {
    NEED_GPU(s);


    tinynv_status_t rc = (s->dev->download_via_compute && s->dev->download_kernel && n)
                             ? download_by_kernel(s, dst, (uint64_t)src, n)
                             : WITH_STREAM(s, tinynv_exec_download(&s->dev->exec, dst, (uint64_t)src, n)) ? TINYNV_ERR_DRIVER : TINYNV_OK;


    if (rc == TINYNV_OK && s->dev->exec.keepalive && s->dev->keepalive_kernel && !s->dev->torn_down &&
        n >= (size_t)s->dev->exec.keepalive_min_kb * 1024u)
      keepalive_launch(s);
    return rc;
  }
  memcpy(dst, (const void *)(uintptr_t)src, n);
  return TINYNV_OK;
}


static tinynv_status_t dtod_by_kernel(tinynv_stream_t s, tinynv_devptr_t dst, tinynv_devptr_t src, size_t n) {
  tinynv_device_t d = s->dev;
  tinynv_kernel_info_t info;
  if (tinynv_kernel_info(d->download_kernel, &info) != TINYNV_OK) return TINYNV_ERR_DRIVER;
  uint8_t params[64];
  memset(params, 0, sizeof(params));
  uint64_t a = (uint64_t)dst, b = (uint64_t)src, c = (uint64_t)n;
  memcpy(params + info.params[0].offset, &a, 8);
  memcpy(params + info.params[1].offset, &b, 8);
  memcpy(params + info.params[2].offset, &c, 8);
  uint64_t per_block = (uint64_t)d->download_block * d->download_bpt;
  uint64_t blocks = (n + per_block - 1) / per_block;
  if (!blocks || blocks > 0xffffffffull)
    return tinynv_fail("a %zu byte device-to-device copy needs %llu blocks", n, (unsigned long long)blocks), TINYNV_ERR_INVALID;


  return tinynv_launch(s, d->download_kernel, (unsigned)blocks, 1, 1, d->download_block, 1, 1, 0,
                       params, (size_t)info.params[2].offset + 8);
}

tinynv_status_t tinynv_memcpy_dtod(tinynv_stream_t s, tinynv_devptr_t dst, tinynv_devptr_t src, size_t n) {
  NO_NULL_STREAM(s, "memcpy_dtod");
  if (ON_GPU(s)) {
    NEED_GPU(s);


    if (dst != src && dst < src + n && src < dst + n)
      return tinynv_fail("device to device copy of %zu bytes overlaps: the copy engine has no defined order for that", n),
             TINYNV_ERR_INVALID;
    if (s->dev->exec.dtod_via_compute && s->dev->download_kernel && n) return dtod_by_kernel(s, dst, src, n);
    return WITH_STREAM(s, tinynv_exec_copy(&s->dev->exec, (uint64_t)dst, (uint64_t)src, n)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
  }
  memmove((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n);
  return TINYNV_OK;
}

tinynv_status_t tinynv_memset(tinynv_stream_t s, tinynv_devptr_t dst, int v, size_t n) {
  NO_NULL_STREAM(s, "memset");
  if (ON_GPU(s)) {
    NEED_GPU(s);


    tinynv_exec_t *ex = &s->dev->exec;
    if (!v) return WITH_STREAM(s, tinynv_exec_zero(ex, (uint64_t)dst, n)) ? TINYNV_ERR_DRIVER : TINYNV_OK;


    pthread_mutex_lock(&g_lock);
    ex->ord = ord_of(s);
    size_t chunk = ex->stage[0].size < n ? (size_t)ex->stage[0].size : n;

    if (tinynv_exec_stage_claim(ex)) { ex->ord = NULL; pthread_mutex_unlock(&g_lock); return TINYNV_ERR_DRIVER; }
    memset(ex->stage[0].dma.va, v, chunk);
    int bad = 0;
    for (size_t off = 0; off < n && !bad; off += chunk) {
      size_t m = n - off < chunk ? n - off : chunk;
      bad = tinynv_exec_copy(ex, (uint64_t)dst + off, ex->stage[0].va, m);
    }


    ex->stage_pend[0] = bad ? ex->reserved : ex->q_last[1];
    ex->ord = NULL;
    pthread_mutex_unlock(&g_lock);
    return bad ? TINYNV_ERR_DRIVER : TINYNV_OK;
  }
  memset((void *)(uintptr_t)dst, v, n);
  return TINYNV_OK;
}

tinynv_status_t tinynv_host_alloc(tinynv_device_t d, size_t n, void **out) {
  announce(d);


  void *p = NULL;
  if (posix_memalign(&p, TINYNV_DEVPTR_ALIGN, n ? n : 1)) p = NULL;
  return (*out = p) ? TINYNV_OK : TINYNV_ERR_OOM;
}

tinynv_status_t tinynv_host_free(tinynv_device_t d, void *p) {
  (void)d;
  free(p);
  return TINYNV_OK;
}


tinynv_status_t tinynv_stream_create(tinynv_device_t d, tinynv_stream_t *out) {
  tinynv_stream_t s = calloc(1, sizeof(*s));
  s->dev = d;
  *out = s;
  return TINYNV_OK;
}
tinynv_status_t tinynv_stream_destroy(tinynv_stream_t s) { free(s); return TINYNV_OK; }
void tinynv_stream_set_legacy(tinynv_stream_t s, int legacy) { if (s) s->legacy = legacy; }


static double rusd_celsius(int32_t t) { return (double)t / 256.0; }


#define SENSOR_OK(f) ((f).ts != 0)

int tinynv_device_gsp_free_heap(tinynv_device_t d, uint64_t *out) {
  if (!d || !out) return -1;
  if (!d->has_pci) return -1;
  if (booted(d)) return -1;
  return WITH_LOCK(tinynv_gsp_free_heap(&d->gpu, out));
}


int tinynv_device_wpr2_range(tinynv_device_t d, uint64_t *base, uint64_t *limit, uint64_t *vram, uint64_t *managed_end) {
  if (!d || !base || !limit || !vram || !managed_end) return -1;
  if (!d->has_pci) return -1;
  if (booted(d)) return -1;

  uint32_t lo = tinynv_rd32(&d->gpu.dev, NV_PFB_PRI_MMU_WPR2_ADDR_LO);
  uint32_t hi = tinynv_rd32(&d->gpu.dev, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
  *base = (uint64_t)(lo >> 4) << 12;
  *limit = (uint64_t)(hi >> 4) << 12;
  *vram = d->gpu.dev.vram_size;
  *managed_end = d->gpu.mm.pa.base + d->gpu.mm.pa.size;
  return 0;
}

tinynv_status_t tinynv_sensors(tinynv_device_t d, tinynv_sensors_t *out) {
  if (!d || !out) return TINYNV_ERR_INVALID;
  memset(out, 0, sizeof(*out));
  if (!d->has_pci) return TINYNV_ERR_NODEV;
  if (booted(d)) return TINYNV_ERR_DRIVER;

  tinynv_rusd_t r;
  if (WITH_LOCK(tinynv_gsp_sensors_read(&d->gpu, &r))) return TINYNV_ERR_DRIVER;

  if ((out->gpu_temp_ok = SENSOR_OK(r.temperatures[0]))) out->gpu_temp_c = rusd_celsius(r.temperatures[0].temperature);
  if ((out->mem_temp_ok = SENSOR_OK(r.temperatures[1]))) out->mem_temp_c = rusd_celsius(r.temperatures[1].temperature);
  if ((out->power_ok = SENSOR_OK(r.avgPowerUsage))) {
    out->gpu_power_mw = r.avgPowerUsage.averageGpuPower;
    out->mem_power_mw = r.avgPowerUsage.averageMemoryPower;
  }
  if ((out->limit_ok = SENSOR_OK(r.powerLimitGpu))) out->power_limit_mw = r.powerLimitGpu.enforcedmW;
  if ((out->clock_ok = SENSOR_OK(r.clkPublicDomainInfos))) {
    out->graphics_mhz = r.clkPublicDomainInfos.targetClkMHz[0];
    out->memory_mhz = r.clkPublicDomainInfos.targetClkMHz[1];
    out->video_mhz = r.clkPublicDomainInfos.targetClkMHz[2];
    out->sm_mhz = r.clkPublicDomainInfos.targetClkMHz[3];
  }
  if ((out->util_ok = SENSOR_OK(r.perfDevUtil))) {
    out->gpu_busy_pct = r.perfDevUtil.gpuPercentBusy;
    out->mem_busy_pct = r.perfDevUtil.memoryPercentBusy;
  }
  if ((out->pstate_ok = SENSOR_OK(r.perfCurrentPstate))) out->pstate = r.perfCurrentPstate.currentPstate;
  if ((out->throttle_ok = SENSOR_OK(r.clkThrottleReason))) out->throttle = r.clkThrottleReason.reasonMask;
  return TINYNV_OK;
}

int tinynv_throttle_str(unsigned mask, const char **out, int max) {


  static const char *const names[] = {
    "idle", "application clock setting", "power cap", "hardware slowdown", "sync boost",
    "thermal (software)", "thermal (hardware)", "power brake", "display clock setting",
  };
  int n = 0;
  for (unsigned i = 0; i < sizeof(names) / sizeof(*names) && n < max; i++)
    if (mask & (1u << i)) out[n++] = names[i];
  return n;
}


static int tinynv_device_sensors_armed(tinynv_device_t d) { return d->has_pci && d->booted && d->gpu.gsp.rusd_armed; }

static void publish_sensors(tinynv_device_t d) {


  static _Atomic double last;
  static _Atomic int busy;
  static int off = -1;
  if (off < 0) { const char *e = getenv("TINYNV_SENSOR_FILE"); off = (e && !*e); }
  if (off) return;


  if (!d || !tinynv_device_sensors_armed(d)) return;
  struct timeval tv;
  gettimeofday(&tv, NULL);
  double now = (double)tv.tv_sec + tv.tv_usec / 1e6;
  if (now - atomic_load(&last) < 0.25) return;
  int expected = 0;
  if (!atomic_compare_exchange_strong(&busy, &expected, 1)) return;
  atomic_store(&last, now);

  tinynv_sensors_t s;
  if (tinynv_sensors(d, &s) != TINYNV_OK) { atomic_store(&busy, 0); return; }

  const char *path = getenv("TINYNV_SENSOR_FILE");
  char fixed[512], tmp[540];
  if (!path || !*path) {
    const char *dir = getenv("TMPDIR");
    snprintf(fixed, sizeof(fixed), "%stinynv-sensors", dir && *dir ? dir : "/tmp/");
    path = fixed;
  }
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE *f = fopen(tmp, "w");
  if (!f) { atomic_store(&busy, 0); return; }
  fprintf(f, "time %.3f\npid %d\n", now, (int)getpid());
  if (s.gpu_temp_ok) fprintf(f, "gpu_temp_c %.1f\n", s.gpu_temp_c);
  if (s.mem_temp_ok) fprintf(f, "mem_temp_c %.1f\n", s.mem_temp_c);
  if (s.power_ok) fprintf(f, "gpu_power_w %.1f\nmem_power_w %.1f\n", s.gpu_power_mw / 1000.0, s.mem_power_mw / 1000.0);
  if (s.limit_ok) fprintf(f, "power_limit_w %.1f\n", s.power_limit_mw / 1000.0);
  if (s.clock_ok) fprintf(f, "graphics_mhz %u\nmemory_mhz %u\nsm_mhz %u\n", s.graphics_mhz, s.memory_mhz, s.sm_mhz);
  if (s.util_ok) fprintf(f, "gpu_busy_pct %u\nmem_busy_pct %u\n", s.gpu_busy_pct, s.mem_busy_pct);
  if (s.pstate_ok) fprintf(f, "pstate %u\n", s.pstate);
  if (s.throttle_ok) {
    const char *why[9];
    int n = tinynv_throttle_str(s.throttle, why, 9);
    fprintf(f, "throttle %s", n ? "" : "none");
    for (int i = 0; i < n; i++) fprintf(f, "%s%s", i ? ", " : "", why[i]);
    fprintf(f, "\n");
  }
  fclose(f);
  if (rename(tmp, path)) unlink(tmp);
  atomic_store(&busy, 0);
}


int tinynv_stream_needs_wait(tinynv_stream_t s) {
  if (!s && null_stream_on_card("stream_needs_wait")) return 1;
  if (!ON_GPU(s)) return 0;
  if (booted(s->dev)) return 1;
  return WITH_LOCK(tinynv_exec_needs_wait(&s->dev->exec));
}

tinynv_status_t tinynv_stream_flush(tinynv_stream_t s) {
  NO_NULL_STREAM(s, "stream_flush");
  if (!ON_GPU(s)) return TINYNV_OK;
  NEED_GPU(s);


  publish_sensors(s->dev);
  return WITH_LOCK(tinynv_exec_flush(&s->dev->exec)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
}

tinynv_status_t tinynv_stream_sync(tinynv_stream_t s) {
  NO_NULL_STREAM(s, "stream_sync");
  if (!ON_GPU(s)) return TINYNV_OK;
  NEED_GPU(s);
  publish_sensors(s->dev);


  if (WITH_LOCK(tinynv_exec_idle_yield(&s->dev->exec))) return TINYNV_ERR_DRIVER;

  if (s->dev->exec.keepalive && s->dev->keepalive_kernel && !s->dev->torn_down) keepalive_launch(s);
  return TINYNV_OK;
}

tinynv_status_t tinynv_event_create(tinynv_device_t d, tinynv_event_t *out) {
  tinynv_event_t e = calloc(1, sizeof(*e));
  e->dev = d;
  *out = e;
  return TINYNV_OK;
}
tinynv_status_t tinynv_event_record(tinynv_event_t e, tinynv_stream_t s) {
  NO_NULL_STREAM(s, "event_record");
  if (!e || !s) return TINYNV_ERR_INVALID;


  if (s->dev->has_pci && s->dev->booted) {
    pthread_mutex_lock(&g_lock);
    tinynv_exec_t *ex = &s->dev->exec;
    if (tinynv_exec_flush(ex)) { pthread_mutex_unlock(&g_lock); return TINYNV_ERR_DRIVER; }
    e->value = ex->timeline;


    ex->ord = ord_of(s);
    tinynv_exec_order_record(ex, e->q, &e->ce, &e->epoch);
    ex->ord = NULL;
    pthread_mutex_unlock(&g_lock);
  } else {
    pthread_mutex_lock(&g_lock);
    e->value = s->submitted;
    pthread_mutex_unlock(&g_lock);
  }
  return TINYNV_OK;
}
tinynv_status_t tinynv_event_sync(tinynv_event_t e) {
  if (!e || !e->dev->has_pci || !e->dev->booted) return TINYNV_OK;
  return WITH_LOCK(tinynv_exec_wait_yield(&e->dev->exec, e->value, 30.0) ||
                   tinynv_exec_wait_ce(&e->dev->exec, e->ce, 30.0)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
}


tinynv_status_t tinynv_event_query(tinynv_event_t e, int *complete) {
  if (!e || !complete) return TINYNV_ERR_INVALID;
  if (!e->dev->has_pci || !e->dev->booted) { *complete = 1; return TINYNV_OK; }
  if (!e->value && !e->ce) {
    if (WITH_LOCK(tinynv_exec_refused(&e->dev->exec))) return TINYNV_ERR_DRIVER;
    *complete = 1;
    return TINYNV_OK;
  }
  int r = WITH_LOCK(tinynv_exec_reached(&e->dev->exec, e->value));
  if (r < 0) return TINYNV_ERR_DRIVER;
  if (r && e->ce) { r = WITH_LOCK(tinynv_exec_reached_ce(&e->dev->exec, e->ce)); if (r < 0) return TINYNV_ERR_DRIVER; }
  *complete = r;
  return TINYNV_OK;
}
tinynv_status_t tinynv_event_destroy(tinynv_event_t e) {
  if (!e) return TINYNV_ERR_INVALID;
  free(e);
  return TINYNV_OK;
}
tinynv_status_t tinynv_event_elapsed(float *ms, tinynv_event_t start, tinynv_event_t end) {
  if (!ms || !start || !end) return TINYNV_ERR_INVALID;
  return tinynv_fail("event elapsed time is not recorded by this driver: an event is a timeline value, and no timestamp "
                     "is taken at the point it names, so there is nothing true to subtract"),
         TINYNV_ERR_INVALID;
}
tinynv_status_t tinynv_mem_info(tinynv_device_t d, uint64_t *free_bytes, uint64_t *total_bytes) {
  if (!d || !free_bytes || !total_bytes) return TINYNV_ERR_INVALID;
  if (!d->has_pci)
    return tinynv_fail("the null device has no memory allocator to report free memory from"), TINYNV_ERR_NODEV;
  if (booted(d)) return TINYNV_ERR_DRIVER;
  pthread_mutex_lock(&g_lock);
  uint64_t total = tinynv_tlsf_size(d->gpu.mm.pa.alloc), used = tinynv_tlsf_used(d->gpu.mm.pa.alloc);
  pthread_mutex_unlock(&g_lock);
  *total_bytes = total;
  *free_bytes = used < total ? total - used : 0;
  return TINYNV_OK;
}


tinynv_status_t tinynv_stream_wait_event(tinynv_stream_t s, tinynv_event_t e) {
  NO_NULL_STREAM(s, "stream_wait_event");
  if (!ON_GPU(s) || !e) return TINYNV_OK;
  NEED_GPU(s);


  if (s->dev->exec.ce_route) {
    pthread_mutex_lock(&g_lock);
    s->dev->exec.ord = ord_of(s);
    tinynv_exec_order_wait(&s->dev->exec, e->q, e->ce, e->epoch);
    s->dev->exec.ord = NULL;
    pthread_mutex_unlock(&g_lock);
    return TINYNV_OK;
  }
  return WITH_LOCK(tinynv_exec_wait_yield(&s->dev->exec, e->value, 30.0) ||
                   tinynv_exec_wait_ce(&s->dev->exec, e->ce, 30.0)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
}

int tinynv_device_copy_route(tinynv_device_t d, unsigned *engine_type, unsigned *runlist) {
  int on = d && d->has_pci && d->booted && d->exec.ce_route;
  if (engine_type) *engine_type = on ? d->gpu.gsp.ce_engine : 0;
  if (runlist) *runlist = on ? d->gpu.gsp.ce_runlist : 0;
  return on;
}


static tinynv_status_t launch_locked(tinynv_stream_t s, tinynv_kernel_t k, unsigned gx, unsigned gy, unsigned gz,
                                     unsigned bx, unsigned by, unsigned bz, unsigned dyn_smem, const void *params,
                                     size_t params_len, int internal) {
  const tinynv_kernel_desc_t *d = k->desc;
  tinynv_device_t dev = s->dev;
  s->submitted++;


  if (!k->mod->is_loaded) {
    if (module_fits_card(dev, k->mod) || tinynv_exec_load(&dev->exec, &k->mod->cubin, d->name, &k->mod->loaded))
      return TINYNV_ERR_DRIVER;
    k->mod->is_loaded = 1;
  }

  if (!k->has_layout) {
    if (tinynv_cubin_image(&k->mod->cubin, d->name, 0, &k->layout)) return TINYNV_ERR_DRIVER;
    k->has_layout = 1;
  }
  tinynv_exec_module_t m = k->mod->loaded;
  m.layout = k->layout;
  uint32_t grid[3] = {gx, gy, gz}, block[3] = {bx, by, bz};
  dev->exec.ord = ord_of(s);
  tinynv_exec_set_internal(&dev->exec, internal);
  int rc = tinynv_exec_run(&dev->exec, &m, d, grid, block, dyn_smem, params, params_len);
  tinynv_exec_set_internal(&dev->exec, 0);
  dev->exec.ord = NULL;
  return rc ? TINYNV_ERR_LAUNCH : TINYNV_OK;
}

tinynv_status_t tinynv_launch(tinynv_stream_t s, tinynv_kernel_t k, unsigned gx, unsigned gy, unsigned gz,
                              unsigned bx, unsigned by, unsigned bz, unsigned dyn_smem, const void *params, size_t params_len) {
  NO_NULL_STREAM(s, "launch");
  if (!k || !s) return TINYNV_ERR_INVALID;
  const tinynv_kernel_desc_t *d = k->desc;
  if (params_len > d->param_size)
    return tinynv_fail("launch %s: %zu bytes of parameters, the cubin declares %u", d->name, params_len, d->param_size), TINYNV_ERR_INVALID;


  if (!gx || !gy || !gz || !bx || !by || !bz)
    return tinynv_fail("launch refused: grid (%u, %u, %u) block (%u, %u, %u) has a zero dimension - kernel %s", gx, gy, gz,
                       bx, by, bz, d->name), TINYNV_ERR_INVALID;
  uint64_t threads64 = (uint64_t)bx * by * bz;
  unsigned bound = tinynv_kernel_thread_limit(d);
  if (threads64 > bound) {
    unsigned threads = threads64 > 0xffffffffull ? 0xffffffffu : (unsigned)threads64;
    unsigned declared = d->max_threads ? d->max_threads : 1024;


    if (bound < declared)
      return tinynv_fail("launch refused: %u threads per block, but %u registers per thread allow at most %u (NVIDIA's "
                         "occupancy rule; %s %u) - kernel %s", threads, d->regs, bound,
                         d->max_threads ? "its __launch_bounds__ says" : "it declares no bound, the ceiling is", declared,
                         d->name),
             TINYNV_ERR_LAUNCH;
    return tinynv_fail("launch refused: %u threads per block, the kernel allows %u - kernel %s", threads, bound, d->name),
           TINYNV_ERR_LAUNCH;
  }
  if (s->dev->has_pci) {
    if (!s->dev->booted) NEED_GPU(s);
    pthread_mutex_lock(&g_lock);
    tinynv_status_t rc = g_dev.torn_down ? (put_down_fail(), TINYNV_ERR_DRIVER)
                                         : launch_locked(s, k, gx, gy, gz, bx, by, bz, dyn_smem, params, params_len, 0);
    pthread_mutex_unlock(&g_lock);
    return rc;
  }


  announce(s->dev);
  pthread_mutex_lock(&g_lock);
  s->submitted++;
  fprintf(stderr, "tinynv: would launch %s sm_%u grid=(%u,%u,%u) block=(%u,%u,%u) smem=%u regs=%u, %zu bytes of parameters at c[0][%#x]\n",
          d->name, k->mod->cubin.sm_arch, gx, gy, gz, bx, by, bz, dyn_smem, d->regs, params_len, d->param_base);
  pthread_mutex_unlock(&g_lock);
  return TINYNV_OK;
}

_Static_assert(TINYNV_LOST_TRANSPORT == ICD_LOST_TRANSPORT && TINYNV_LOST_CARD == ICD_LOST_CARD &&
               TINYNV_LOST_WINDOW == ICD_LOST_WINDOW, "tinynv_lost_t is icuda_lost.h's numbering");
tinynv_lost_t tinynv_device_lost(tinynv_device_t d) {
  if (!d || !d->has_pci) return TINYNV_LOST_NONE;
  pthread_mutex_lock(&g_lock);
  int k = atomic_load(&d->gpu.lost.kind);

  if (!k && !d->torn_down) k = tinynv_gpu_note_transport(&d->gpu, "tinynv_device_lost");

  if (!k && !d->torn_down && !d->gpu.lost.dev && d->pci) {
    int st = icd_state(d->pci, NULL, 0);
    if (st == ICD_ST_LOST || st == ICD_ST_MISUSE) k = TINYNV_LOST_TRANSPORT;
  }
  pthread_mutex_unlock(&g_lock);
  return (tinynv_lost_t)k;
}

int tinynv_sm_fits(unsigned cubin_sm, unsigned card_cc) { return tinynv_arch_sm_fits(cubin_sm, card_cc); }
int tinynv_module_kernel_count(tinynv_module_t m) { return m ? m->cubin.nkernels : 0; }
const char *tinynv_module_kernel_name(tinynv_module_t m, int i) {
  return m && i >= 0 && i < m->cubin.nkernels ? m->cubin.kernels[i].name : NULL;
}

const char *tinynv_status_str(tinynv_status_t s) {
  switch (s) {
    case TINYNV_OK: return "ok";
    case TINYNV_ERR_NODEV: return "no such device";
    case TINYNV_ERR_OOM: return "out of memory";
    case TINYNV_ERR_LAUNCH: return "bad launch";
    case TINYNV_ERR_INVALID: return "invalid argument";
    case TINYNV_ERR_DRIVER: return "the driver could not do it: tinynv_last_error() says what went wrong";
    case TINYNV_ERR_UNSUPPORTED: return "not supported here";
  }
  return "unknown";
}
