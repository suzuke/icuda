// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/tinynv.c.
// Audit: docs/audit/A-B-transport-teardown.md (teardown, handlers, atexit: rewrite; C1 H3 H5 M6 L3) for the teardown, which is replaced here; the API body is read only where docs/audit/D-execution.md (H9 M1 M2 M6) and docs/audit/C-bringup.md (H2, L11) cite it.
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// The driver interface libtinycudart calls (cuda-shim/include/tinynv.h).
//
// Two devices live behind this interface. A real one, opened through a PCI backend, which boots the card on first use and
// runs everything on it; and a null one, host memory and reported launches, which exists so the whole shim above can be
// exercised on any machine with no GPU. The null device names itself in tinynv_device_props and reports compute
// capability 0, and naming a device that cannot be opened is an error rather than a quiet fall back to it - a shim that
// thinks it has a GPU and does not gets right-looking answers out of whatever was in host memory.
//
// Every call here is synchronous on a real device: a batch is submitted and waited on before the call returns. That
// throws away the point of a command queue and it is where this starts, because the first question about a driver that
// has never run a kernel is whether the kernel ran.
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

// What a device pointer refers to on a real GPU. A virtual address on its own cannot be freed - the allocation behind it
// has a physical side and a mapping - so the allocations are kept. There are few of them and they are large: ggml asks
// for a handful of pools and suballocates inside them, so a linear scan here is not the cost it looks like.
// size: what the caller asked for (at least 1), which tinynv_ptr_kind answers by. The null device keeps its host-memory
// allocations here too (map unused), so the same question has the same answer there.
typedef struct { uint64_t va, size; tinynv_vmap_t map; } tinynv_alloc_t;

struct tinynv_device {
  icd_dev_t *pci;   // port: the session (icuda_pci.h), opened by tinynv_init
  int has_pci;      // false: the null device, host memory and reported launches
  atomic_int announced;

  // the gpu itself, brought up the first time something needs it rather than at init: opening the device should not
  // boot a card, and a shim that only asks what device is present should not pay for one
  int booted;
  // Set when a boot got past the pci open and then failed. `booted` stays set so the card is still put down on the way
  // out, but nothing else may proceed: before this, the second call after a failed init_hw returned 0 and the shim went
  // on to describe (name from the pci id, cc 0) and allocate against a card whose firmware never came up (2026-09-17).
  int boot_failed;
  char boot_error[256];
  // Set only once tinynv_exec_init has returned. put_the_card_down runs from atexit and the signal handler however far
  // the boot got, and a boot that failed in init_hw (gsp never posted INIT_DONE) never initialised the exec - idling a
  // zeroed exec spins forever in flush, which is what forced a physical replug after every failed boot on the 3060.
  int exec_ready;
  // Set once the card has been put down. Nothing may touch it after that, and the calls that would are not errors: a
  // cudart shim unregisters its fat binaries from its own atexit handler, and the order two atexit handlers run in is
  // not something either of them chooses. So freeing after teardown does the host-side half and stops.
  int torn_down;
  int teardown_registered;   // port: icd_atexit_teardown done (once per process)
  // A caller's kernel for serving downloads from the compute engine, and how to size its grid. See
  // tinynv_set_download_kernel.
  tinynv_kernel_t download_kernel;
  unsigned download_block, download_bpt;
  int download_via_compute;
  // A caller's keep-alive kernel, launched after every synchronisation under TINYNV_KEEPALIVE=1 (exec.c owns the knob).
  tinynv_kernel_t keepalive_kernel;
  tinynv_gpu_t gpu;
  tinynv_exec_t exec;

  tinynv_alloc_t *allocs;
  int nallocs, cap_allocs;
};

struct tinynv_module {
  tinynv_device_t dev;
  void *image;      // our copy: the caller's fatbin may not outlive the module
  size_t len;
  tinynv_cubin_t cubin;
  // The cubin's code and constants in device memory. One upload for the whole module: the layout is a property of the
  // cubin, not of a kernel, so every kernel in it shares these bytes and differs only in where its own code sits.
  tinynv_exec_module_t loaded;
  int is_loaded;
  // THE NULL DEVICE'S "DEVICE MEMORY" FOR THIS MODULE: its laid-out image in host memory, built on the first global
  // lookup. The null device's malloc hands out host memory too, so a global's address here is a host pointer a
  // caller's copies can read and write - consistent with every other pointer the null device gives out.
  uint8_t *host_image;
  size_t host_len;
};

struct tinynv_kernel {
  tinynv_module_t mod;
  const tinynv_kernel_desc_t *desc;
  tinynv_image_t layout;   // where this kernel's code and its constant banks sit inside the module's image
  int has_layout;
};

// ord: what this stream's next work is ordered after, against the dedicated copy channel (TINYNV_CE_ROUTE stage B; see
// tinynv_exec_order_t). legacy: the runtime's default stream, which is ordered after everything (tinynv_stream_set_legacy).
struct tinynv_stream { tinynv_device_t dev; uint64_t submitted; tinynv_exec_order_t ord; int legacy; };
// ce: the dedicated copy channel's value the recording stream was ordered after (TINYNV_CE_ROUTE), 0 when nothing was
// routed; q / epoch: the same on the graphics slots, which a GPU-side stream wait takes on
struct tinynv_event { tinynv_device_t dev; uint64_t value, ce, q[2]; uint32_t epoch; };

static struct tinynv_device g_dev;
static int g_inited;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
// D-M6: what the exec calls to give g_lock up while a top-level wait polls (exec.h: unlock, relock)
static void g_unlock(void *arg) { pthread_mutex_unlock((pthread_mutex_t *)arg); }
static void g_relock(void *arg) { pthread_mutex_lock((pthread_mutex_t *)arg); }

static void announce(tinynv_device_t d) {
  // D-M6: once, from whichever thread gets here first (test_null_threads caught two threads racing on a plain flag)
  if (d->has_pci || atomic_exchange(&d->announced, 1)) return;
  fprintf(stderr, "tinynv: no gpu opened, running as a null device: memory is host memory and launches are reported, not executed\n");
}

// Bring the GPU up. Every stage the recorded boot covers, in the order it covers them, and then the execution context:
// the semaphore, the command buffers and the staging memory that everything below needs.
//
// Called from whichever entry point first needs the card rather than from init, and it holds the same lock, so two
// threads racing to be first get one boot between them.
// The teardown of a gpu latched lost; 0 when it is not lost and the ordinary teardown should run.
// port: macuda's rescue for a lost server (tinynv.c:125-130, tinynv_gpu_rescue: a helper process clearing bus mastering
// through a fresh server connection) is DELETED. icudad owns the session and clears bus mastering as it ends
// (design.zh-TW.md, decided 1; libicuda/docs/transport.md).
static int put_down_lost(void) {
  int kind = tinynv_gpu_lost(&g_dev.gpu);
  if (!kind) return 0;
  g_dev.exec_ready = 0;
  if (kind == TINYNV_LOST_SERVER) {
    icd_say("teardown with the session to the card lost: no drain, no gsp unload; the session's owner (icudad) clears "
            "bus mastering as the session ends");
    return 1;
  }
  // The connection still works (a lost window, or a card off the bus): the order is kept - PCI_COMMAND read, bus
  // mastering cleared, read back - and only then are the mappings let go (the latch already tried the clear, audit
  // A-B L4). gpu_close's unload refuses on a lost gpu, so what it does here is the quiesce and then the frees, which it
  // skips unless the quiesce read back off.
  icd_say("teardown with the gpu lost but the session alive: no drain, no gsp unload; bus mastering is cleared before "
          "anything is let go");
  tinynv_gpu_close(&g_dev.gpu);
  return 1;
}

// Put the card down when the process ends.
//
// This is not tidiness. A process that exits with the GPU still bus mastering leaves it writing into mappings the kernel
// is about to reclaim; macOS latches that on the device as a fault flag that no reset clears, only re-enumerating the
// device does, and that means someone walking over to the box with a cable. It cost a session on 2026-09-14. The shim
// above this line is a library inside somebody else's program - llama.cpp - and cannot be relied on to call a teardown,
// so the teardown registers itself the moment there is a card to put down.
//
// port (the accepted teardown design, design.zh-TW.md decided 1-3; transport.md): this runs ONLY from
// icd_atexit_teardown, which runs it in the opener alone, never in a forked child and never after the crash handler
// (audit A-B H5), with SIGPIPE blocked (A-B M2). macuda also ran it from a signal handler (quiesce_and_continue); that
// path is gone (A-B C1, H3): a signal now ends the process through icd_crash_install's handler, which touches nothing,
// and icudad clears bus mastering when the session ends.
static void put_the_card_down_locked(void);
// D-M6: the teardown holds g_lock, so no other thread is inside the exec while the card is put down; a wait polling with
// the lock given up is told (exec.closing) and drained before tinynv_exec_fini frees what it polls. The lock is tried
// for a bounded time: a thread that holds it and never lets go (a wait inside a copy, up to 30 s) must not turn the
// process's exit into a hang - then nothing is touched and icudad clears bus mastering as the session ends, the same
// outcome as TINYNV_SKIP_UNLOAD_ON_DRAIN_FAIL.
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
  // Before anything that can fail: a second entry (an atexit handler of the host's that calls exit again) is a no-op.
  g_dev.booted = 0;
  g_dev.torn_down = 1;
  // Said on the way out whether or not anyone was watching for it. This is the one condition where memory the driver
  // owns was deliberately not given back, and a run that hit it should not have to be told by a test.
  if (g_dev.gpu.mm.leaked_n)
    icd_say("%llu bytes in %llu mappings were leaked rather than reused, because the mmu never acknowledged their "
            "invalidate. The card was not asked for memory again after that.",
            (unsigned long long)g_dev.gpu.mm.leaked_bytes, (unsigned long long)g_dev.gpu.mm.leaked_n);
  // A LOST GPU (lost.c; 2026-11-18 DART panic, M7) is not drained, its exec is not torn down and GSP-RM is not told to
  // unload: each of those waits on a card that cannot answer. A session loss the transport saw first is latched here
  // at no cost.
  tinynv_gpu_note_transport(&g_dev.gpu, "the teardown");
  if (put_down_lost()) return;
  // Only when there IS something submitted. A boot that failed before tinynv_exec_init has no ring, no timeline and
  // no `ex->g`, and idling it walks into a null dereference by way of tinynv_submit_ring.
  if (g_dev.exec_ready) {
    int drained = tinynv_exec_idle(&g_dev.exec);   // let what was submitted finish before the mappings under it go away
    g_dev.exec.torn_down = 1;
    if (put_down_lost()) return;                    // the drain itself found the loss
    // Opt-in (TINYNV_SKIP_UNLOAD_ON_DRAIN_FAIL=1, default off): a drain that timed out means the card may still be
    // executing. Unloading the GSP under live DMA is the known MMU-fault wedge, so this touches nothing: no exec_fini,
    // no gpu_close. The session's end is then the owner's (icudad) to turn into a bus-master clear.
    if (drained) {
      const char *skip = getenv("TINYNV_SKIP_UNLOAD_ON_DRAIN_FAIL");
      if (skip && *skip == '1') {
        icd_say("the exit-path drain failed; TINYNV_SKIP_UNLOAD_ON_DRAIN_FAIL=1, so the GSP is NOT unloaded and this "
                "process does NOT clear bus mastering (the card may still be executing); icudad clears it as the "
                "session ends");
        return;
      }
    }
    // D-M6: waits polling with g_lock given up are told and let finish before the exec is put down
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
    // D-H4: put down, not freed. exec_fini used to free the exec's host DMA memory here - after a failed drain too - and
    // before gpu_close's quiesce, so a card still mastering the bus could write into memory that had been given back.
    // The process is ending: the memory is left to the session's end, where icudad clears bus mastering first.
    tinynv_exec_put_down(&g_dev.exec);
    g_dev.exec_ready = 0;
  }
  tinynv_gpu_close(&g_dev.gpu);      // unload (Ampere), then the mastering clear, then the frees - see gpu.c
}

// port: macuda's signal path (tinynv.c:193-216 and 285-325: catch_the_ways_out installing quiesce_and_continue on
// SIGABRT, SIGSEGV, SIGBUS, SIGINT and SIGTERM, which quiesced over the shared session, ran the whole teardown and
// re-raised) is DELETED (audit A-B C1, H3, M6). device_boot installs icd_crash_install() instead: the handler marks
// the process crashed, writes one line, and _exits; icudad clears bus mastering when the session ends.

// Every host address this driver has written to, most recent first, and what wrote it.
//
// There is exactly one way tensor bytes can reach a caller's memory from here: the memcpy at the end of a download.
// Session A's crash is tensor floats sitting inside another library's hash table, and I have spent three rounds
// reasoning about how they got there and been wrong each time. So instead of another hypothesis, the crash is made to
// say it: if the faulting address falls inside one of these spans, this driver wrote it and the argument is over. If it
// falls inside none of them, this driver did not, and that is worth just as much.
//
// Deliberately not a debug build or a knob. It costs two stores per download on a path that already idles the engine
// and copies megabytes, and the thing it is for happens once in four runs on a good day.
// EVERY host span, not the last sixteen.
//
// Sixteen was two to four tests' worth, and A's corrupted address - the bucket array of a static hash table at
// 0x116d07710 - sat 12.9 MB above the nearest of them. That settled that the last sixteen downloads did not write it
// and nothing else, because the array is allocated at the map's first insert and reallocated at each rehash, which is
// early. An absence only means something if the list is complete.
//
// Fixed and large rather than grown, because this is appended to from whatever thread is copying and a realloc racing
// a reader is a second bug to debug inside the first. 64K entries is 1.5 MB and a few thousand is what a full
// op-verify run produces.
#define WROTE_N 65536
static struct { const void *dst; size_t n; const char *what; } g_wrote[WROTE_N];
static _Atomic unsigned g_wrote_at;

// And the buffers this driver writes into for the life of the device, recorded once rather than per write. The
// descriptor shadows are plain malloc and the stage and mirror are host memory the engine also touches, so an address
// landing in one of those is this driver's doing just as much as a download is - and recording them per write would
// put a store on the launch path.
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

// Not static, and not because anything else calls it: it is only ever reached from a crash on a live card, which makes
// a bug in it cost a whole run to find. test_witness calls it directly and then asks the file the same question A will
// ask - is this address inside any of these - so the instrument is known to work before the crash it is for.
void tinynv_dump_host_writes(int sig) {
  unsigned at = atomic_load(&g_wrote_at), nreg = atomic_load(&g_regions_at);
  if (!at && !nreg) return;
  // To a file, because the whole list is thousands of lines and the useful question - is this one address inside any
  // of them - is asked with grep afterwards rather than read off a terminal during a crash.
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
  // port: the teardown runs from icd_atexit_teardown (opener only, never after a crash), and a signal ends the process
  // through icd_crash_install's handler, which touches no session (design.zh-TW.md, decided 1 and 3). Both before the
  // open, and the open refused without them: a card brought up with nothing to put it down is the failure they exist
  // to prevent. put_the_card_down does nothing until `booted` is set.
  if (!d->teardown_registered) {
    if (icd_atexit_teardown(d->pci, put_the_card_down, NULL) != ICD_OK)
      return tinynv_fail("the exit teardown could not be registered, so the card is not opened: %s", icd_last_error());
    d->teardown_registered = 1;
  }
  // ICD_OK only when every required signal is covered (icuda_pci.h); refused before tinynv_gpu_open, so before bus
  // mastering (test_crash_gate: an injected sigaction that refuses). It once returned a count compared with ICD_OK,
  // which refused every boot (test_shim_api boot_gate), and then a `< 0` test that nothing could fail.
  if (icd_crash_install() != ICD_OK)
    return tinynv_fail("the crash handler could not be installed, so the card is not opened: %s", icd_last_error());
  // audit C-H2: a failed open returns before `booted` hands the card to the teardown, so it is ended here: every step
  // of tinynv_gpu_open that runs after bus mastering went on already calls tinynv_dev_open_failed, and this call is
  // the backstop for one added later. It is idempotent: it latches only a live session with bus mastering on, and
  // closing a window twice is closing it once.
  if (tinynv_gpu_open(&d->gpu, d->pci)) { tinynv_dev_open_failed(&d->gpu.dev); return -1; }
  d->booted = 1; // from here the card is live and must be put down even if a later stage fails
// Said out loud as well as recorded: tinynv_fail STORES its message and returns -1 without printing, so a failure
// inside a boot stage used to leave this function with nothing on the terminal at all - and the first symptom was a
// memcpy to NULL several thousand lines of log later, in a function that was only ever the victim.
#define BOOT_STAGE(call) do { if (call) { d->boot_failed = 1; snprintf(d->boot_error, sizeof d->boot_error, "%s", tinynv_last_error()); \
    fprintf(stderr, "libtinynv: boot stage failed: %s\n", d->boot_error); return tinynv_fail("%s", d->boot_error); } } while (0)
  BOOT_STAGE(tinynv_gpu_boot_firmware(&d->gpu));
  BOOT_STAGE(tinynv_gsp_init_objects(&d->gpu) || tinynv_gsp_init_channel(&d->gpu) || tinynv_gsp_init_gr_context(&d->gpu) ||
             tinynv_gsp_open_client(&d->gpu) || tinynv_gsp_init_queues(&d->gpu));
  // Does the memory manager stop below what the firmware owns? The firmware has placed its write-protected region by
  // now, so the two registers describe the firmware THIS open booted and not a resident one from an earlier run
  // (dev.c resets that on arrival, before anything else). The reservation is arithmetic on the sizes we handed over
  // (fw_layout.h); this is the chip's own word on where they landed, and the open is refused if the two disagree -
  // the alternative is an allocator that hands out the firmware's heap the first time a model fills the card, which
  // fails as a garbled RPC hours later with nothing pointing here. Placed outside the recorded boot on purpose:
  // test_dev drives the gpu and gsp stages directly and ends after the queues, so these two reads never meet the
  // replay, which would count them as divergences. TINYNV_FW_RESERVE_CHECK=0 downgrades a refusal to the line, for a
  // diagnostic session that wants to see the numbers and carry on; nothing above the manager's top is safe that run.
  {
    uint32_t lo = tinynv_rd32(&d->gpu.dev, NV_PFB_PRI_MMU_WPR2_ADDR_LO);
    uint32_t hi = tinynv_rd32(&d->gpu.dev, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
    // VAL is bits 31:4 and the alignment is 12; HI names the region's last 4 KB page, so its exclusive limit is one
    // page past it. A hidden region reads zero in both.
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
  d->exec.unlock = g_unlock;   // D-M6: the synchronising waits give g_lock up while they poll
  d->exec.relock = g_relock;
  d->exec.lock_arg = &g_lock;
  d->exec_ready = 1; // from here, and not before, there is a ring for the teardown to idle
  // port: macuda's tinynv_rpc_stats_boot_done() (pci_tinygpu.c's TINYNV_RPC_STATS) has no counterpart in libicuda
#undef BOOT_STAGE

  // Sensors, unless refused. Arming costs one 464-byte host buffer, one object and two controls, all once; after that
  // the firmware refreshes the block on its own timer and reading it is a load. Nothing here touches the submission
  // path, which is why this is on by default where the publishing below is not.
  {
    // On by default since 2026-09-15. It was off for a day because test-backend-ops crashed on two of three runs at
    // 911e68e - the first build where the publish path actually ran - and 450/450 with it off, which read as this
    // feature corrupting ggml's heap. It was not. Session A found the writer: llama.cpp's own CPU backend strides a
    // per-thread rope cache by std::hardware_destructive_interference_size (256 here) from C++ while ggml-cpu.c pads
    // the work buffer by its own CACHE_LINE_SIZE of 64, so the last threads' caches run off the end of the allocation.
    // Every garbage value any of us saw was a unit vector, cos2+sin2 = 1.000 over six samples, and it reproduces with
    // no card and no driver at all. Upstream fixed it in 2f53959, one day after our checkout.
    //
    // What the sensors did was move the heap, which changed whether that stray write landed on something live. That is
    // worth naming rather than filing as exoneration: an innocent change can convert a latent bug into a crash, the
    // correlation is real, and "it correlates with our feature" is not the same claim as "our feature does it". A day
    // of suspicion went to the wrong place because I could not tell those apart from the outside.
    //
    // TINYNV_SENSORS=0 turns it off. It gates the publishing below as well as the arming here - it did not, once, and
    // that bug made a run with sensors "off" look like evidence the publish path was innocent when it was still running.
    { const char *e = getenv("TINYNV_DOWNLOAD_VIA_COMPUTE");
      d->download_via_compute = e && *e && *e != '0';
      // Named at start-up like every other mode, including when it is asked for and no kernel has been lent - which
      // is a run where the knob is on and nothing happens, and would otherwise look exactly like a knob that did not
      // help. That distinction has cost this project three card runs today.
      if (d->download_via_compute)
        fprintf(stderr, "libtinynv: downloads are served by a caller's kernel on the compute engine (was asked for)%s\n",
                d->download_kernel ? "" : " - but NO KERNEL HAS BEEN REGISTERED, so the copy engine still serves them"); }

    const char *e = getenv("TINYNV_SENSORS");
    if (!e || *e != '0') {
      if (tinynv_gsp_sensors_init(&d->gpu, TINYNV_RUSD_POLL_THERMAL | TINYNV_RUSD_POLL_POWER |
                                           TINYNV_RUSD_POLL_CLOCK | TINYNV_RUSD_POLL_PERF, 1000))
        // Not fatal. A card that will not report its temperature is still a card that runs models, and refusing to
        // start over a thermometer would be the wrong trade.
        fprintf(stderr, "libtinynv: sensors are not available on this card (%s); everything else is unaffected\n",
                tinynv_last_error());
      else
        // Naming what decided it, the way every other mode line does. A run started with no environment at all has to
        // be tellable from one whose harness is still exporting things - which is exactly the distinction that made a
        // knob-that-did-not-gate look like evidence about the feature it did not gate.
        fprintf(stderr, "libtinynv: sensors are on (%s); tinynv-smi reads them without touching the card\n",
                e ? "was asked for" : "the default");
    } else {
      fprintf(stderr, "libtinynv: sensors are off (was asked for); tinynv-smi will have nothing to read\n");
    }
  }
  return 0;
}

static int booted(tinynv_device_t d) {
  // D-M6: the boot keeps g_lock. Every other call on the card path asks booted() first and could do nothing useful until
  // the boot ends, so giving the lock up here would only let them in to wait elsewhere. The synchronising waits give it
  // up while they poll (tinynv_exec_wait_yield / idle_yield); waits inside a copy or a launch keep it (exec.h).
  pthread_mutex_lock(&g_lock);
  int rc = device_boot(d);
  pthread_mutex_unlock(&g_lock);
  return rc;
}

// Whether this module's machine code can run on the booted card, asked once, before its image first goes across.
// Refused by name with both architectures; TINYNV_ARCH_CHECK=0 lets a diagnostic session through with a warning. The
// caller holds g_lock and the card has booted, so BOOT_42's architecture is known (dev.c, early init).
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
  // TINYNV_PATHS=1: say which helper and firmware this process would use (src/exe_path.h), even on the null device,
  // which otherwise looks up neither - the one way to check a release's layout without a card.
  // port: the tinynv-bmclear helper is gone from this process (icudad owns recovery), so only the firmware is named
  const char *pv = getenv("TINYNV_PATHS");
  if (pv && !strcmp(pv, "1")) fprintf(stderr, "libtinynv: paths (TINYNV_PATHS=1): firmware %s\n", tinynv_fw_root());
  // a real device when one can be opened. the socket is how macOS reaches the gpu; TINYNV_PCI names a linux device instead
  const char *sock = getenv("TINYNV_SOCKET");
  // Empty is not a device name, it is the absence of one - which is how every other knob in this library reads its
  // environment, and the only reading that lets a caller say "definitely no card" in a variable. Without this, an
  // empty value is a name that cannot be opened, and the refusal below fires on a request nobody made.
  if (sock && !*sock) sock = NULL;
  // port: pci_sysfs.c (Linux, TINYNV_PCI) is not ported (audit A-B: do not import). The socket is libicuda's TinyGPU
  // backend, which refuses the real server's ${TMPDIR}tinygpu.sock: the card's session is icudad's.
  if (sock && icd_open_tinygpu(sock, &g_dev.pci) == ICD_OK) g_dev.has_pci = 1;
  else if (sock) tinynv_fail("%s", icd_last_error());
  // ICUDA_RECORD=<prefix>: record this session for the replay (include/icuda_record.h; docs/boot-trace.zh-TW.md). Read
  // once, here, before anything is sent, so the trace starts at the session's first op; unset, nothing else changes.
  // Asked for and impossible is a refusal, not a silent run without a trace: a card run made for its recording
  // and left without one is a run wasted.
  const char *rec = getenv("ICUDA_RECORD");
  if (g_dev.has_pci && rec && *rec && icd_record_start(g_dev.pci, rec, tinynv_build_id()) != ICD_OK) {
    tinynv_fail("ICUDA_RECORD is set and the recording cannot start: %s", icd_last_error());
    icd_close(g_dev.pci);
    g_dev.pci = NULL;
    g_dev.has_pci = 0;
  }

  // Naming a device and not getting one is an error, not a fallback. Without this, a wrong socket path or a server that
  // is not running turns the whole library into the null device: every call succeeds, every kernel is reported rather
  // than run, and the answers are whatever was already in host memory. That is a far worse outcome than refusing to
  // start, and it is indistinguishable from working until someone checks the numbers.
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
  g_inited = 1;
  pthread_mutex_unlock(&g_lock);
}

int tinynv_device_count(void) { return 1; } // one device, real or null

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
    // A peek, not an open: the window is mapped for two reads and dropped. Nothing is written, the card's state is
    // unchanged, and the boot that follows maps its own window as before.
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
  // No device at all (the runtime's init failed and handed back NULL) is refused, never dereferenced: it used to crash
  // every caller that asked for properties after a failed init.
  if (!d) return tinynv_fail("no device to describe (driver init failed)"), TINYNV_ERR_INVALID;
  p->warp_size = 32;
  p->max_threads_per_block = 1024;
  p->max_shared_per_block = 48 * 1024;   // what a kernel gets without asking for more, as real cuda reports it
  // The opt-in ceiling, measured on this architecture rather than quoted from a table. A caller deriving its own
  // maximum from this gets the number the driver will actually refuse above, which is the point of reporting it.
  p->max_shared_per_sm = TINYNV_SMEM_MAX_PER_BLOCK;

  if (!d->has_pci) {
    snprintf(p->name, sizeof(p->name), "tinynv-null (no gpu)");
    return TINYNV_OK;   // cc_major stays 0, which marks a device that cannot run anything
  }
  // Answering this properly means booting, because every number below comes from the card. A caller that only wanted to
  // know what is present pays for a boot it was going to pay for anyway.
  if (booted(d)) return TINYNV_ERR_DRIVER;

  const tinynv_gsp_t *gsp = &d->gpu.gsp;
  // The same rule the oracle uses, special case and all: 0xa04 is sm_120 and does not follow from its own bits.
  unsigned sm = gsp->sm_version, lo = sm & 0xff;
  if (sm == 0xa04) { p->cc_major = 12; p->cc_minor = 0; }
  else { p->cc_major = (int)((sm >> 8) & 0xff); p->cc_minor = (int)(lo > 0xf ? lo >> 4 : lo); }

  snprintf(p->name, sizeof(p->name), "%s (sm_%d%d)", d->gpu.dev.chip_name, p->cc_major, p->cc_minor);
  // What the manager can actually hand out, not the size of the chip's memory: the firmware's reservation at the top
  // and the boot and page-table regions at the bottom are nobody's to allocate. Reporting the chip's figure (as this
  // did until 2026-09-19) overstated the budget by ~322 MB, which is exactly the kind of number a caller sizing a
  // model's residency plans against. Free space is still reported as this total (cudart_api.c); that is the next lie
  // to remove, and it needs a live-bytes counter this manager does not keep yet.
  p->total_mem = d->gpu.mm.pa.size;
  // The most cores the die could have, not the number this part has enabled: the count of enabled ones is a separate
  // query this driver does not make yet. A caller sizing a grid by it will overshoot, which costs occupancy and not
  // correctness - but it is an upper bound and says so here rather than pretending to be measured.
  p->sm_count = (int)(gsp->max_gpcs * gsp->max_tpc_per_gpc * gsp->max_sm_per_tpc);
  return TINYNV_OK;
}

tinynv_status_t tinynv_module_load(tinynv_device_t d, const void *cubin, size_t len, tinynv_module_t *out) {
  if (!cubin || !len) return TINYNV_ERR_INVALID;
  // module D: the cubin is the application's; the reader bounds everything in it (libicuda/docs/cubin.md), and it
  // reads this private copy, so the application cannot change the bytes under it after the check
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

// WHETHER A MODULE'S CODE MAY BE FREED NOW: 0 when nothing can still be executing it - never uploaded, the device torn
// down, or the device DRAINED - and nonzero when the drain FAILED, so a kernel from it may still be queued or running.
// A pointer only so a card-free test can stand in a drain that fails or succeeds (test/test_module_unload.c, tinynvd's
// selftest): the null device never uploads a module, so the real drain is not reachable without a card. Nothing else
// assigns it.
static int module_drained(tinynv_module_t m) {
  if (!m->is_loaded || m->dev->torn_down || !m->dev->booted) return 0;
  return tinynv_exec_idle(&m->dev->exec);
}
int (*tinynv_module_unload_drain)(tinynv_module_t) = module_drained;

// REFUSED, AND KEPT, WHEN THE DEVICE DID NOT DRAIN (G's review, finding 1; A). This used to ignore tinynv_exec_idle's
// result, free the module's code and return OK: an unload racing a hung or slow kernel freed memory the GPU could still
// be executing, and the daemon then dropped every handle under it. Now the module, its code and its kernels stay exactly
// as they were, the refusal says why, and a later unload - once the device has drained - frees it.
tinynv_status_t tinynv_module_unload(tinynv_module_t m) {
  if (!m) return TINYNV_ERR_INVALID;
  if (tinynv_module_unload_drain(m)) {
    char why[256];
    const char *said = tinynv_last_error();
    snprintf(why, sizeof why, "%s", strcmp(said, "no error") ? said : "the drain recorded no reason");
    tinynv_fail("module unload REFUSED: the device did not drain (%s), so a kernel from this module may still be "
                "running; the module, its code and its kernels stay loaded - unload it again once the device is idle", why);
    return TINYNV_ERR_DRIVER;
  }
  if (m->is_loaded && !m->dev->torn_down) tinynv_exec_unload(&m->dev->gpu.mm, &m->loaded);
  tinynv_cubin_free(&m->cubin);
  free(m->image);
  free(m->host_image);
  free(m);
  return TINYNV_OK;
}

// A module's data object by name: its device address and its size, both from the module itself - the size is the
// symbol's own, never guessed. On a card the module's image goes across first if no launch has taken it yet, exactly
// as the first launch would (one upload per module), so the address is where the bytes really are.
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
    if (off > len || sz > len - off)   // D-M7: never off + sz, which wraps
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
  if (off > m->host_len || sz > m->host_len - off)   // D-M7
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
  // the parameter base is the cubin's own: 0x160 on sm_8x, 0x210 on sm_90, 0x380 on sm_12x
  i->param_base = (int)d->param_base;
  i->regs = (int)d->regs;
  i->static_smem = (int)d->static_smem;
  i->max_threads = (int)tinynv_kernel_thread_limit(d);
  // The image-sourced cuFuncGetAttribute values (include/tinynv.h says which are driver-checked). PTX_VERSION is
  // reported only when the image carries it; otherwise its bit stays clear and the caller refuses it by name.
  const tinynv_cubin_t *cb = &k->mod->cubin;
  i->const_size_bytes = (int)cb->const3_size;
  i->local_size_bytes = (int)d->min_stack;
  i->cache_mode_ca = 0;
  i->cluster_size_must_be_set = d->explicit_cluster ? 1 : 0;
  for (int c = 0; c < 3; c++) i->required_cluster[c] = (int)d->cluster_dim[c];
  i->attr_reported = (1u << 2) | (1u << 3) | (1u << 7) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13);
  if (cb->ptx_version >= 0) { i->ptx_version = cb->ptx_version; i->attr_reported |= 1u << 5; }
  // 0 must keep meaning "not reported" (a daemon built before the field): a kernel no block size can hold is refused
  // here by name instead. Only a register count over 256 does that, which no cubin a real toolchain emits carries.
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

// *** memory. the null device answers with host memory so the whole shim path can be exercised without a gpu.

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
    tinynv_alloc_t *a = &d->allocs[d->nallocs];
    // Video memory, not host memory, and not visible from here: this is where a model's weights go. The allocator hands
    // back a virtual address whose alignment the page tables guarantee, which is far more than the 256 promised above.
    char tg[56];
    snprintf(tg, sizeof(tg), "cudaMalloc %zu bytes", n);
    tinynv_va_tag_set(tg);
    // SLACK PAST THE END. The address allocator packs buffers with nothing mapped between them, and a kernel that reads one
    // element past the end of its buffer then touches a page that is not there. Real CUDA never shows that: it hands out
    // buffers from heaps of 2 MB pages, so a read just past the end lands in the allocation's own padding. Caught by the
    // VA ledger: the fault address was exactly the end of a 1,042,944-byte cudaMalloc, the next buffer starting one page
    // later. TINYNV_ALLOC_SLACK_KB sets the pad (default 64, 0 = off).
    static long slack_kb = -1;
    if (slack_kb < 0) { const char *se = getenv("TINYNV_ALLOC_SLACK_KB"); slack_kb = se && *se ? atol(se) : 64; if (slack_kb < 0) slack_kb = 0; }
    // D-M1: the pad is bounded (1 GB) and the sum checked; an application size that overflows is out of memory, as in
    // CUDA, not a small mapping
    uint64_t pad = (uint64_t)(slack_kb < (1l << 20) ? slack_kb : (1l << 20)) * 1024, want = (uint64_t)(n ? n : 1);
    if (want > (1ull << 62) - pad) {
      tinynv_va_tag_set(NULL);
      pthread_mutex_unlock(&g_lock);
      return tinynv_fail("cudaMalloc of %zu bytes: no device has that much memory", n), TINYNV_ERR_OOM;
    }
    int mrc = tinynv_mm_alloc_buffer(&d->gpu.mm, want + pad, 0, 0, 0, 1, 0, &a->map);
    tinynv_va_tag_set(NULL);
    if (mrc) {
      pthread_mutex_unlock(&g_lock);
      return TINYNV_ERR_OOM;
    }
    a->va = a->map.va;
    a->size = n ? n : 1;
    d->nallocs++;
    *out = (tinynv_devptr_t)a->va;
    pthread_mutex_unlock(&g_lock);
    return TINYNV_OK;
  }
  // Aligned, and it is a guarantee rather than a convenience. Callers above this line lay tensors out from a buffer's
  // base assuming device pointers are aligned, and lose the difference to padding when they are not: ggml's allocator
  // assumes at least 128 and real CUDA promises 256. Plain malloc gives 16 on macOS, which passed one run on the luck of
  // the heap and failed the next with "needed 128, available 112". Found by session A running llama.cpp's op suite.
  void *p = NULL;
  if (posix_memalign(&p, TINYNV_DEVPTR_ALIGN, n ? n : 1)) p = NULL;
  *out = 0;
  if (!p) return TINYNV_ERR_OOM;
  // recorded, so tinynv_ptr_kind answers on the null device as it does on a card, and tinynv_free refuses what is not
  // an allocation instead of handing it to free()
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
    if (b > p && b < end) kind = TINYNV_PTR_BAD;   // a host range that runs into device memory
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
    // freeing after the card is down is not an error; there is simply nothing left to give back
    if (d->torn_down) return TINYNV_OK;
    pthread_mutex_lock(&g_lock);
    // Work is submitted without waiting now, so a buffer being freed may still be under a kernel that has not run. CUDA
    // makes cudaFree synchronising for exactly this reason; unmapping memory an engine is reading is not something to
    // leave to the caller's discipline.
    if (d->booted && tinynv_exec_idle(&d->exec)) { pthread_mutex_unlock(&g_lock); return TINYNV_ERR_DRIVER; }
    tinynv_alloc_t *a = find_alloc(d, (uint64_t)p);
    if (!a) {
      pthread_mutex_unlock(&g_lock);
      // A pointer into the middle of an allocation, or one already freed. Saying so beats freeing something else.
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

// Every copy on a real device goes through the copy engine, and host memory reaches it by being staged: the pages a
// caller hands us are its own, and the GPU can only read memory that has been mapped for it.
#define ON_GPU(s) ((s) && (s)->dev->has_pci)
#define NEED_GPU(s) do { if (booted((s)->dev)) return TINYNV_ERR_DRIVER; } while (0)
// A NULL stream is the null device's "host" stream and nothing on a card: there the calls below would memcpy to a
// device address from the host. Refused by name instead, so a runtime that lost its stream fails where it lost it.
static int null_stream_on_card(const char *what) {
  if (!g_dev.has_pci) return 0;
  tinynv_fail("%s: a NULL stream on a card (only the null device takes NULL, as host memory)", what);
  return 1;
}
#define NO_NULL_STREAM(s, what) do { if (!(s) && null_stream_on_card(what)) return TINYNV_ERR_INVALID; } while (0)

// Everything that touches the device holds the same lock, and that includes the calls that move memory.
//
// They did not, which was survivable only because ggml drives this from one thread: they share the scratch arena, the
// timeline and the command buffers with launches and allocations, so two threads would have handed the same command
// buffer to the engine twice. Nothing nests - the public entry points take this and the internals never do - so a plain
// mutex is enough.
static int put_down_fail(void) { tinynv_fail("the gpu has been put down for good; this process cannot use it again"); return -1; }
// D-M6: a thread that was blocked on the lock while the card was put down is refused, not let into a torn-down exec
#define WITH_LOCK(expr) ({ pthread_mutex_lock(&g_lock); int rc_ = g_dev.torn_down ? put_down_fail() : (expr); \
                           pthread_mutex_unlock(&g_lock); rc_; })
// The same, with the exec told which stream the work is for (TINYNV_CE_ROUTE stage B orders routed copies per stream).
// NULL for the legacy stream, which exec.c orders after everything; reset before the lock is let go, so no other call
// is ever attributed to a stream it did not name, and a destroyed stream's record is never reached.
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
// One chunk at a time through the staging buffer, exactly as the copy-engine path does - same buffer, same size, same
// wait-then-memcpy - with a kernel launch where the copy-engine batch used to be.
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
    // Placed at the offsets the CUBIN declares, not at 0/8/16. The registration already refused anything that is not
    // three 8-byte parameters, so the only thing left to get wrong is where they sit, and the kernel says where.
    memcpy(params + info.params[0].offset, &a, 8);
    memcpy(params + info.params[1].offset, &b, 8);
    memcpy(params + info.params[2].offset, &chunk, 8);
    uint64_t per_block = (uint64_t)d->download_block * d->download_bpt;
    uint64_t blocks = (chunk + per_block - 1) / per_block;
    if (blocks > 0xffffffffull) return tinynv_fail("a %llu byte download needs %llu blocks", (unsigned long long)chunk,
                                                   (unsigned long long)blocks), TINYNV_ERR_INVALID;
    // D-H9: one hold of g_lock from the claim to the copy out. The kernel WRITES into the staging buffer, so anything
    // still reading it has to be done first (an upload's copy can outlive the call that issued it); and between the
    // claim and the memcpy no other thread may claim it, or this copies out bytes another call put there. The driver's
    // own launch, marked so the profile does not stamp it as the token's last kernel, is marked under the same hold.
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
    if (rc == TINYNV_OK && tinynv_exec_idle(&d->exec)) rc = TINYNV_ERR_DRIVER;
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
  // Held against the cubin's own declaration, not against a convention we agreed in a message. A kernel whose
  // parameters are not what this path will write is refused HERE, where the error names the kernel, rather than at
  // the first download, where it would be a wrong copy with nothing pointing at the registration.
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

// The keep-alive launch: the driver's own work, after the engine has been idled by a synchronisation. Outside the lock,
// because tinynv_launch takes it. Any failure is reported once and the knob is dropped rather than retried per token.
static void keepalive_launch(tinynv_stream_t s) {
  tinynv_device_t d = s->dev;
  // Only after a token's worth of the caller's kernels: the small read-backs inside a token synchronise too (the shim
  // syncs the stream after every synchronous host copy), and those must not each start a spin the next wait pays for.
  // D-H9: one hold of g_lock for the whole of it - the count read, the arm, the launch marked internal, the flush and
  // the value the waits ignore - so another thread's launch is neither marked internal nor taken for the keep-alive.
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
  uint64_t cycles = (uint64_t)d->exec.keepalive_us * 3000ull;   // ~3 cycles a nanosecond at the boost clock: a ceiling
  memcpy(params + info.params[0].offset, &flag_va, 8);
  memcpy(params + info.params[1].offset, &cycles, 8);
  tinynv_status_t rc = launch_locked(s, d->keepalive_kernel, 1, 1, 1, 32, 1, 1, 0, params, (size_t)info.params[1].offset + 8, 1);
  tinynv_exec_set_internal(&d->exec, 1);   // the flush hands over the keep-alive, the driver's own work
  if (rc == TINYNV_OK && tinynv_exec_flush(&d->exec)) rc = TINYNV_ERR_DRIVER;
  tinynv_exec_set_internal(&d->exec, 0);
  d->exec.ka_value = d->exec.timeline;   // the keep-alive was the last thing submitted; waits up to here ignore it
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
    // Served by the caller's kernel on the COMPUTE engine when asked for, so the copy engine is not in the picture at
    // a token boundary and the handoff that follows is compute after compute - a queue, not a switch.
    //
    // The unknown Session A named and neither of us should assume away: an SM writing host memory over Thunderbolt
    // may well be slower per byte than the copy engine's bursts, so this can trade a ~500-1,100 us handoff for a
    // slower transfer. The raw columns say which in one run - tail->copy-start should collapse, and copy-start to
    // copy-end becomes a real interval because this path's release does wait for its kernel.
    tinynv_status_t rc = (s->dev->download_via_compute && s->dev->download_kernel && n)
                             ? download_by_kernel(s, dst, (uint64_t)src, n)
                             : WITH_STREAM(s, tinynv_exec_download(&s->dev->exec, dst, (uint64_t)src, n)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
    // A download waits for itself, so the engine is idle here - on a decode this is the token boundary, and the stream
    // synchronisation the caller issues next is answered without a wait. TINYNV_KEEPALIVE: keep the engine scheduled.
    // Only a download the size of the logits: the ~24 small read-backs a token are not the boundary, and a keep-alive
    // after each of them cost the decode 20% (measured 15:28, 2,287 launches for 96 tokens, 2,192 released by a wait).
    if (rc == TINYNV_OK && s->dev->exec.keepalive && s->dev->keepalive_kernel && !s->dev->torn_down &&
        n >= (size_t)s->dev->exec.keepalive_min_kb * 1024u)
      keepalive_launch(s);
    return rc;
  }
  memcpy(dst, (const void *)(uintptr_t)src, n);
  return TINYNV_OK;
}

// A device-to-device copy served by the lent copy kernel on the COMPUTE queue instead of the copy engine.
//
// Why it matters, measured 2026-09-19 on Nemotron Nano 9B (a Mamba hybrid): its token is 611 launches with 81 of
// these copies interleaved among them, and every copy that goes to the copy queue makes batch_begin hand over the
// launch chain first - so the chain averages 8 launches instead of 128, the token pays ~74 chain seams, and those
// seams are 3.7 ms of a 10 ms token. Expressed as a kernel the copy simply joins the chain: it is ordered after the
// launches before it because the chain orders them, the engine never switches queues, and nothing is handed over.
// The bytes still move at the same rate; what goes away is the seam.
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
  // Deliberately NOT marked internal: this is the caller's work, it belongs in the caller's chain, and marking it
  // internal would take it out of the very chain this exists to keep together.
  return tinynv_launch(s, d->download_kernel, (unsigned)blocks, 1, 1, d->download_block, 1, 1, 0,
                       params, (size_t)info.params[2].offset + 8);
}

tinynv_status_t tinynv_memcpy_dtod(tinynv_stream_t s, tinynv_devptr_t dst, tinynv_devptr_t src, size_t n) {
  NO_NULL_STREAM(s, "memcpy_dtod");
  if (ON_GPU(s)) {
    NEED_GPU(s);
    // The engine copies forward, so overlapping ranges are not the memmove the null device gives. CUDA does not promise
    // it either, but a caller that relied on the null device's behaviour would find out on hardware and not before.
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
    // The copy engine has a fill, and this does not use it yet: a pattern is written into the staging buffer once and
    // copied across in chunks. Correct, and one transfer per chunk more than it needs to be.
    tinynv_exec_t *ex = &s->dev->exec;
    if (!v) return WITH_STREAM(s, tinynv_exec_zero(ex, (uint64_t)dst, n)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
    // held across the whole fill: the staging buffer holds the pattern, so another caller copying through it between
    // chunks would write its own bytes into the rest of this one
    pthread_mutex_lock(&g_lock);
    ex->ord = ord_of(s);
    size_t chunk = ex->stage[0].size < n ? (size_t)ex->stage[0].size : n;
    // An upload may still have a copy reading this buffer: uploads no longer drain the device between chunks.
    if (tinynv_exec_stage_claim(ex)) { ex->ord = NULL; pthread_mutex_unlock(&g_lock); return TINYNV_ERR_DRIVER; }
    memset(ex->stage[0].dma.va, v, chunk);
    int bad = 0;
    for (size_t off = 0; off < n && !bad; off += chunk) {
      size_t m = n - off < chunk ? n - off : chunk;
      bad = tinynv_exec_copy(ex, (uint64_t)dst + off, ex->stage[0].va, m);
    }
    // Those copies read the pattern out of staging buffer 0 after this returns, so the next writer of that buffer (an
    // upload chunk, whose claim waits only for what stage_pend names) must wait for them. Nothing recorded it: an upload
    // straight after a non-zero fill could memcpy over the pattern while the fill's copies still read it.
    if (!bad) ex->stage_pend[0] = ex->q_last[1];
    ex->ord = NULL;
    pthread_mutex_unlock(&g_lock);
    return bad ? TINYNV_ERR_DRIVER : TINYNV_OK;
  }
  memset((void *)(uintptr_t)dst, v, n);
  return TINYNV_OK;
}

tinynv_status_t tinynv_host_alloc(tinynv_device_t d, size_t n, void **out) {
  announce(d);
  // TODO(M3.5): dma memory, which the dext describes in at most 32 segments. above that this returns INVALID by contract.
  // aligned for the same reason device memory is: a caller that stages through this then copies has the same layout
  // assumptions on both sides
  void *p = NULL;
  if (posix_memalign(&p, TINYNV_DEVPTR_ALIGN, n ? n : 1)) p = NULL;
  return (*out = p) ? TINYNV_OK : TINYNV_ERR_OOM;
}

tinynv_status_t tinynv_host_free(tinynv_device_t d, void *p) {
  (void)d;   // port: -Wunused-parameter (macuda built with -Wno-unused-parameter); the device is not needed to free
  free(p);
  return TINYNV_OK;
}

// *** streams, events, launch

tinynv_status_t tinynv_stream_create(tinynv_device_t d, tinynv_stream_t *out) {
  tinynv_stream_t s = calloc(1, sizeof(*s));
  s->dev = d;
  *out = s;
  return TINYNV_OK;
}
tinynv_status_t tinynv_stream_destroy(tinynv_stream_t s) { free(s); return TINYNV_OK; }
void tinynv_stream_set_legacy(tinynv_stream_t s, int legacy) { if (s) s->legacy = legacy; }
// Every batch this driver submits is waited on before the call that made it returns, so by the time anything can ask,
// the work is done. Waiting on the timeline anyway costs one read and keeps this honest if that ever stops being true.
// Celsius from the card's fixed point: signed, eight fractional bits, so 256ths of a degree.
static double rusd_celsius(int32_t t) { return (double)t / 256.0; }

// A reading counts as present when its timestamp is not the "never written" zero. See tinynv_gsp_sensors_read, which
// leaves a field zeroed when the firmware was mid-write every time it looked - so a caller cannot tell those two apart,
// and should not: both mean do not trust this number.
#define SENSOR_OK(f) ((f).ts != 0)

int tinynv_device_gsp_free_heap(tinynv_device_t d, uint64_t *out) {
  if (!d || !out) return -1;
  if (!d->has_pci) return -1;
  if (booted(d)) return -1;
  return WITH_LOCK(tinynv_gsp_free_heap(&d->gpu, out));
}

// Where the firmware's write-protected region ACTUALLY sits, read off the chip rather than computed from what we
// asked for. Diagnostic; see test/test_hw_wpr.c for why that difference is the whole point.
int tinynv_device_wpr2_range(tinynv_device_t d, uint64_t *base, uint64_t *limit, uint64_t *vram, uint64_t *managed_end) {
  if (!d || !base || !limit || !vram || !managed_end) return -1;
  if (!d->has_pci) return -1;
  if (booted(d)) return -1;
  // VAL is bits 31:4 of each register and the alignment is 12, so the address is the field shifted up by 12.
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
  // Bit order and meanings from RUSD_CLK_THROTTLE_REASON_* in the pinned tree. Worth having as words rather than a
  // number, because "why is it slow" is the question these readings exist to answer, and a bitmask does not answer it.
  static const char *const names[] = {
    "idle", "application clock setting", "power cap", "hardware slowdown", "sync boost",
    "thermal (software)", "thermal (hardware)", "power brake", "display clock setting",
  };
  int n = 0;
  for (unsigned i = 0; i < sizeof(names) / sizeof(*names) && n < max; i++)
    if (mask & (1u << i)) out[n++] = names[i];
  return n;
}

// Publishing, and why it exists at all.
//
// The broker accepts ONE client at a time - listen(fd, 1), one connection served to completion - so a separate tool
// cannot open the card while a model is running, which is exactly when you want to know the temperature. Worse, it
// would sit in the backlog holding the only slot. So the process that holds the card writes what it sees, and the tool
// reads that. Plain text, because then it is useful with cat and needs no tool at all.
//
// Written by rename, which is atomic, so a reader never sees half a file. Driven from the synchronisation points the
// host is already waiting at, rate limited, so the cost on a decode is one clock read per sync - about 25 ns against a
// sync that costs tens of microseconds. TINYNV_SENSOR_FILE moves it; TINYNV_SENSOR_FILE= (empty) turns it off.
// Whether the firmware ever agreed to keep the block fresh. Cheap, and asked before anything else, because this runs
// from every synchronisation and a card that refused sensors should pay nothing at all for them.
static int tinynv_device_sensors_armed(tinynv_device_t d) { return d->has_pci && d->booted && d->gpu.gsp.rusd_armed; }

static void publish_sensors(tinynv_device_t d) {
  // Every static here is reached from whatever thread happened to synchronise, and llama.cpp has several. The rate
  // limit was a plain double read and written without synchronisation, which is a data race and therefore undefined
  // behaviour, not merely a sloppy timer - and this path is under suspicion for corrupting another library's memory, so
  // guessing that a race here is harmless is exactly the move not to make. One thread publishes at a time and the
  // winner is decided by an atomic exchange rather than by luck.
  static _Atomic double last;
  static _Atomic int busy;
  static int off = -1;
  if (off < 0) { const char *e = getenv("TINYNV_SENSOR_FILE"); off = (e && !*e); }
  if (off) return;
  // TINYNV_SENSORS=0 has to turn this off too, and it did not.
  //
  // This is the whole explanation for the one result that looked anomalous in A's data: at 911e68e, op-verify crashed
  // once in three WITH TINYNV_SENSORS=0, which made no sense if the knob disabled the feature. It did not. It gated
  // ARMING, while this function ran from every synchronisation regardless, did its clock read and its statics, called
  // in, and only then found nothing armed. So the knob named a thing it did not control, and anybody switching it off
  // to test a hypothesis - which is exactly what it was for - was testing the wrong thing.
  if (!d || !tinynv_device_sensors_armed(d)) return;
  struct timeval tv;
  gettimeofday(&tv, NULL);
  double now = (double)tv.tv_sec + tv.tv_usec / 1e6;   // wall clock: a reader in another process compares it
  if (now - atomic_load(&last) < 0.25) return;
  int expected = 0;
  if (!atomic_compare_exchange_strong(&busy, &expected, 1)) return;   // somebody else is already writing it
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

// See tinynv.h. Zero means a caller that wants its own host buffer back need only flush; non-zero means something
// outstanding has to finish first.
int tinynv_stream_needs_wait(tinynv_stream_t s) {
  if (!s && null_stream_on_card("stream_needs_wait")) return 1;   // refused, and answered the safe way
  if (!ON_GPU(s)) return 0;
  if (booted(s->dev)) return 1;   // cannot answer, so answer the safe way
  return WITH_LOCK(tinynv_exec_needs_wait(&s->dev->exec));
}

tinynv_status_t tinynv_stream_flush(tinynv_stream_t s) {
  NO_NULL_STREAM(s, "stream_flush");
  if (!ON_GPU(s)) return TINYNV_OK;
  NEED_GPU(s);
  // Published from here as well as from the waiting sync, since 2026-09-19: a decode's synchronisations are answered
  // without a wait (the shim flushes and returns when nothing outstanding needs the engine - 15,431 of 15,431 in a
  // tg256 run), so with the publisher only on the waiting path every reading of clocks, power and busy this driver
  // had ever produced was from an idle moment between steps. Antonio's ear caught it: the fans never spin up under a
  // model. The rate limit inside publish_sensors (four a second) bounds the cost to one read of the firmware's own
  // utilisation block; it is not a control call.
  publish_sensors(s->dev);
  return WITH_LOCK(tinynv_exec_flush(&s->dev->exec)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
}

tinynv_status_t tinynv_stream_sync(tinynv_stream_t s) {
  NO_NULL_STREAM(s, "stream_sync");
  if (!ON_GPU(s)) return TINYNV_OK;
  NEED_GPU(s);
  publish_sensors(s->dev);
  // exec_idle, not a bare wait on the timeline: launches may be built and not yet handed over, and those carry timeline
  // values nothing has been told to release. Waiting on one without flushing first waits out the whole timeout.
  if (WITH_LOCK(tinynv_exec_idle_yield(&s->dev->exec))) return TINYNV_ERR_DRIVER;   // D-M6: g_lock given up while it polls
  // The engine is idle now and the host is about to go away and think. TINYNV_KEEPALIVE: keep it scheduled meanwhile.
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
  // The value the engine will have released once everything submitted so far is done. On the null device there is no
  // engine and the submission count is all there is to remember.
  //
  // Recording has to hand over any chain still being built first. An event names a point in the stream, and a launch
  // that has been built but not submitted is already behind that point as far as the caller is concerned - but its
  // timeline value will not be released until something hands it over, so an event recorded without flushing names a
  // value that may never arrive.
  if (s->dev->has_pci && s->dev->booted) {
    pthread_mutex_lock(&g_lock);
    tinynv_exec_t *ex = &s->dev->exec;
    if (tinynv_exec_flush(ex)) { pthread_mutex_unlock(&g_lock); return TINYNV_ERR_DRIVER; }
    e->value = ex->timeline;
    // TINYNV_CE_ROUTE: what the recording stream is ordered after on every timeline - its own work and the legacy
    // stream's; everything, for the legacy stream or under TINYNV_CE_CONSERVATIVE. The flush above put every launch it
    // names on a ring, so a GPU-side wait on these never names an unsubmitted value.
    ex->ord = ord_of(s);
    tinynv_exec_order_record(ex, e->q, &e->ce, &e->epoch);
    ex->ord = NULL;
    pthread_mutex_unlock(&g_lock);
  } else {
    pthread_mutex_lock(&g_lock);   // the null device's launches count under the same lock (tinynv_launch)
    e->value = s->submitted;
    pthread_mutex_unlock(&g_lock);
  }
  return TINYNV_OK;
}
tinynv_status_t tinynv_event_sync(tinynv_event_t e) {
  if (!e || !e->dev->has_pci || !e->dev->booted) return TINYNV_OK;
  return WITH_LOCK(tinynv_exec_wait_yield(&e->dev->exec, e->value, 30.0) ||   // D-M6
                   tinynv_exec_wait_ce(&e->dev->exec, e->ce, 30.0)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
}
// Whether tinynv_event_sync would return at once, without waiting. The answer is tinynv_exec_reached - the predicate the
// wait itself exits on - so "complete" cannot be said of work the engine has not retired. A caching allocator polls
// this to decide when a block freed on one stream may be reused, and a wrong 1 hands out memory a kernel still writes.
tinynv_status_t tinynv_event_query(tinynv_event_t e, int *complete) {
  if (!e || !complete) return TINYNV_ERR_INVALID;
  if (!e->dev->has_pci || !e->dev->booted || (!e->value && !e->ce)) { *complete = 1; return TINYNV_OK; }
  int r = WITH_LOCK(tinynv_exec_reached(&e->dev->exec, e->value));
  if (r < 0) return TINYNV_ERR_DRIVER;
  if (r && e->ce) { r = WITH_LOCK(tinynv_exec_reached_ce(&e->dev->exec, e->ce)); if (r < 0) return TINYNV_ERR_DRIVER; }
  *complete = r;
  return TINYNV_OK;
}
tinynv_status_t tinynv_event_destroy(tinynv_event_t e) {
  if (!e) return TINYNV_ERR_INVALID;
  free(e);                 // an event is a remembered timeline value: there is nothing on the device to release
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
// Wait until the work an event was recorded after has finished.
//
// ggml's scheduler calls this on every llama.cpp run, not only across several GPUs: token embeddings live on the CPU
// backend, so every graph has cross-backend copies with an event recorded on one side and waited on the other. Refusing
// here aborts the run before it starts, which is why this is a real wait rather than the error it used to be.
//
// One in-order queue, and everything submitted to it is already waited on, so waiting for the event's timeline value is
// both correct now and still correct if a second queue ever appears - at which point this should become a semaphore
// acquire in the queue rather than a spin here, and the value it waits on is already the right one.
tinynv_status_t tinynv_stream_wait_event(tinynv_stream_t s, tinynv_event_t e) {
  NO_NULL_STREAM(s, "stream_wait_event");
  if (!ON_GPU(s) || !e) return TINYNV_OK;
  NEED_GPU(s);
  // TINYNV_CE_ROUTE: that second queue exists - the dedicated copy channel - and the wait becomes what this comment
  // anticipated: no CPU wait, the stream takes on the event's values and its next batches acquire them on the GPU
  // (the graphics queues are one in-order stream of batches, so only the CE ones ever need an acquire). Routing off:
  // the CPU wait, unchanged.
  if (s->dev->exec.ce_route) {
    pthread_mutex_lock(&g_lock);
    s->dev->exec.ord = ord_of(s);
    tinynv_exec_order_wait(&s->dev->exec, e->q, e->ce, e->epoch);
    s->dev->exec.ord = NULL;
    pthread_mutex_unlock(&g_lock);
    return TINYNV_OK;
  }
  return WITH_LOCK(tinynv_exec_wait_yield(&s->dev->exec, e->value, 30.0) ||   // D-M6
                   tinynv_exec_wait_ce(&s->dev->exec, e->ce, 30.0)) ? TINYNV_ERR_DRIVER : TINYNV_OK;
}

int tinynv_device_copy_route(tinynv_device_t d, unsigned *engine_type, unsigned *runlist) {
  int on = d && d->has_pci && d->booted && d->exec.ce_route;
  if (engine_type) *engine_type = on ? d->gpu.gsp.ce_engine : 0;
  if (runlist) *runlist = on ? d->gpu.gsp.ce_runlist : 0;
  return on;
}

// The card half of a launch, with g_lock held by the caller (D-H9: the driver's own launches - a download served by a
// kernel, the keep-alive - run inside the caller's hold, so the staging buffer and the internal mark cannot change hands
// between the steps). `internal` marks the driver's own work for the profile and the keep-alive's count, and is set
// and cleared under the same hold.
static tinynv_status_t launch_locked(tinynv_stream_t s, tinynv_kernel_t k, unsigned gx, unsigned gy, unsigned gz,
                                     unsigned bx, unsigned by, unsigned bz, unsigned dyn_smem, const void *params,
                                     size_t params_len, int internal) {
  const tinynv_kernel_desc_t *d = k->desc;
  tinynv_device_t dev = s->dev;
  s->submitted++;
  // The module's image goes across once, on the first launch out of it rather than at load: a ggml cubin is megabytes
  // of code and a run touches a fraction of it, so loading a module should not be a transfer.
  if (!k->mod->is_loaded) {
    if (module_fits_card(dev, k->mod) || tinynv_exec_load(&dev->exec, &k->mod->cubin, d->name, &k->mod->loaded))
      return TINYNV_ERR_DRIVER;
    k->mod->is_loaded = 1;
  }
  // and this kernel's own offsets into it, which the first kernel already has from the upload
  if (!k->has_layout) {
    if (tinynv_cubin_image(&k->mod->cubin, d->name, 0, &k->layout)) return TINYNV_ERR_DRIVER;
    k->has_layout = 1;
  }
  tinynv_exec_module_t m = k->mod->loaded;
  m.layout = k->layout;
  uint32_t grid[3] = {gx, gy, gz}, block[3] = {bx, by, bz};
  dev->exec.ord = ord_of(s);   // the module upload above ran as the driver's own (legacy) work; the launch is s's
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
  // the cubin's own __launch_bounds__ when it declares one, else the hardware ceiling: a 256-bound kernel run at 512
  // faults - AND capped by the kernel's registers, which the hardware does not refuse but never schedules
  // (tinynv_kernel_thread_limit, NVIDIA's occupancy rule). The refusal says which of the two set the limit.
  // D-M2: a zero dimension is refused, as CUDA refuses it, and the product is formed in 64 bits: (1024, 1024, 4096) and
  // (32768, 32768, 4) wrapped to 0 in 32 and passed the bound
  if (!gx || !gy || !gz || !bx || !by || !bz)
    return tinynv_fail("launch refused: grid (%u, %u, %u) block (%u, %u, %u) has a zero dimension - kernel %s", gx, gy, gz,
                       bx, by, bz, d->name), TINYNV_ERR_INVALID;
  uint64_t threads64 = (uint64_t)bx * by * bz;
  unsigned bound = tinynv_kernel_thread_limit(d);
  if (threads64 > bound) {
    unsigned threads = threads64 > 0xffffffffull ? 0xffffffffu : (unsigned)threads64;
    unsigned declared = d->max_threads ? d->max_threads : 1024;
    // THE REASON COMES BEFORE THE NAME. A CUTLASS kernel's mangled name runs past 1800 characters and the error
    // buffer does not, so a message that led with the name lost everything after it - including why.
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
    if (!s->dev->booted) NEED_GPU(s);   // the boot check takes the lock; once booted, a flag says so
    pthread_mutex_lock(&g_lock);
    tinynv_status_t rc = g_dev.torn_down ? (put_down_fail(), TINYNV_ERR_DRIVER)
                                         : launch_locked(s, k, gx, gy, gz, bx, by, bz, dyn_smem, params, params_len, 0);
    pthread_mutex_unlock(&g_lock);
    return rc;
  }
  // The null device: the count and its line under g_lock, as the card's launch_locked counts, so two threads launching
  // on one stream neither lose an increment nor interleave the line with another stream's count (a race TSan saw).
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
  // the latch, and the session's own latch noted on it (no bus operation); after teardown only what is held
  if (!k && !d->torn_down) k = tinynv_gpu_note_transport(&d->gpu, "tinynv_device_lost");
  // before a boot opened the gpu there is no latch to ask: the session's state is the whole answer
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
