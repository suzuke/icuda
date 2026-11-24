// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/gsp.c.


// This mirrors tinygrad's NV_GSP.init_sw allocation by allocation, because the addresses end up inside the structures the
// boot firmware reads: the chain of trust message names the metadata block, the metadata block names the image, and the
// image is described by a page table the GPU walks.
#include "gpu.h"
#include "tinynv_internal.h"
#include "nv_regs.h"
#include "gspseq.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MB (1ull << 20)
#define PAGE 0x1000ull


static const char *GSP_SHA = "a8c3ebeed280323aedb51c061f321e73379cce7a9ae643a33dd03915df027f7f";


static const char *bl_sha(const char *fw_name) {
  if (!strcmp(fw_name, "gb202")) return "d40b48e431d1707dc77af3605db358ed7a32ebfc2830eb74de2eddb4d3025071";
  if (!strcmp(fw_name, "ga102")) return "82428f532240727e95bb3083fbaaba9b2cc7b937314323f2d546ce7245f27fad";
  if (!strcmp(fw_name, "ad102")) return "65ab2e6b6e0fca95365c4deac79a34582abcfeb15b6ae234138f22e7183118a8";
  return NULL;
}

static uint64_t round_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }
static uint64_t round_down(uint64_t v, uint64_t a) { return v / a * a; }


static char lower_ascii(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }


static uint64_t id8_of(const char *s) {
  uint64_t v = 0;
  for (; *s; s++) v = (v << 8) | (uint8_t)*s;
  return v;
}


static int seq_rd(void *ctx, uint32_t off, uint32_t *v) {
  tinynv_gpu_t *g = ctx;
  *v = tinynv_rd32(&g->dev, off);
  return nv_dead(g->dev.pci) ? -1 : 0;
}
static int seq_wr(void *ctx, uint32_t off, uint32_t v) {
  tinynv_gpu_t *g = ctx;
  tinynv_wr32(&g->dev, off, v);
  return nv_dead(g->dev.pci) ? -1 : 0;
}
static int seq_poll(void *ctx, uint32_t off, uint32_t mask, uint32_t val, double timeout_s) {
  tinynv_gpu_t *g = ctx;
  return tinynv_wait_reg(&g->dev, off, mask, val, (unsigned)(timeout_s * 1000.0), "a register poll gsp-rm asked for");
}
static void seq_sleep(void *ctx, uint32_t us) {
  (void)ctx;
  struct timespec ts = {.tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000L};
  nanosleep(&ts, NULL);
}
static double seq_now(void *ctx) { (void)ctx; return tinynv_now_s(); }

static int seq_falcon(void *ctx, uint32_t op) {
  tinynv_gpu_t *g = ctx;
  switch (op) {
    case 0x5:
      if (tinynv_flcn_reset(g, g->flcn.falcon, 0)) return tinynv_fail("the gsp falcon did not come out of reset");
      tinynv_flcn_disable_ctx_req(&g->dev, g->flcn.falcon);
      return 0;
    case 0x6: tinynv_flcn_start_cpu(&g->dev, g->flcn.falcon); return 0;
    case 0x7: return tinynv_flcn_wait_cpu_halted(&g->dev, g->flcn.falcon) ? tinynv_fail("the gsp falcon never halted") : 0;


    case 0x8: {
      if (tinynv_flcn_reset(g, g->flcn.falcon, 1)) return tinynv_fail("the gsp falcon did not come out of reset on its riscv core");
      tinynv_wr32(&g->dev, NV_PGSP_FALCON_MAILBOX0, (uint32_t)g->gsp.libos_args_sysmem);
      tinynv_wr32(&g->dev, NV_PGSP_FALCON_MAILBOX1, (uint32_t)(g->gsp.libos_args_sysmem >> 32));
      tinynv_flcn_start_cpu(&g->dev, g->flcn.sec2);
      if (tinynv_wait_reg(&g->dev, NV_PGC6_BSI_SECURE_SCRATCH_14, 1u << NV_PGC6_BSI_SECURE_SCRATCH_14_BOOT_STAGE_3_HANDOFF_LO,
                          1u << NV_PGC6_BSI_SECURE_SCRATCH_14_BOOT_STAGE_3_HANDOFF_LO, 10000, "waiting for sec2 to hand off"))
        return tinynv_fail("sec2 never handed off");
      uint32_t mbx = tinynv_rd32(&g->dev, g->flcn.sec2 + NV_PFALCON_FALCON_MAILBOX0);
      if (mbx) return tinynv_fail("sec2 refused the sequencer's resume step: mailbox %#x", mbx);
      return 0;
    }
  }
  return tinynv_fail("falcon step %#x", op);
}
static int run_cpu_seq(tinynv_gpu_t *g, const uint8_t *msg, size_t len, double budget_s) {


  g->gsp.cpu_seq_requests++;
  fprintf(stderr, "tinynv: gsp-rm asked the driver to run a register sequence (%zu bytes, request %u)\n", len, g->gsp.cpu_seq_requests);
  tinynv_seq_io_t io = {.ctx = g, .bar0_size = g->dev.mmio.size, .rd = seq_rd, .wr = seq_wr, .poll = seq_poll,
                        .sleep_us = seq_sleep, .now = seq_now, .falcon = seq_falcon};
  return tinynv_gsp_seq_run(&io, msg, len, budget_s, g->gsp.cpu_seq_saved, NULL);
}


static int gspq_rd(void *ctx, uint64_t off, void *dst, size_t n) {
  icd_bar_t *v = ctx;
  nv_rd_block(v, off, dst, n);
  return nv_dead(v->dev) ? -1 : 0;
}
static int gspq_wr(void *ctx, uint64_t off, const void *src, size_t n) {
  icd_bar_t *v = ctx;
  nv_wr_block(v, off, src, n);
  return nv_dead(v->dev) ? -1 : 0;
}
static int gsp_qio(tinynv_gsp_t *gsp, tinynv_gspq_io_t *io) {
  uint64_t span = gsp->cmd_q_off + 2 * gsp->queue_size;
  if (!gsp->queue_size || gsp->queue_size > (1ull << 30) || gsp->cmd_q_off > (1ull << 30) || span > gsp->queues.view.size) {
    tinynv_fail("the gsp queues (%#llx + 2 x %#llx bytes) are not inside their %#llx byte window",
                (unsigned long long)gsp->cmd_q_off, (unsigned long long)gsp->queue_size,
                (unsigned long long)gsp->queues.view.size);
    return -1;
  }
  *io = (tinynv_gspq_io_t){.rd = gspq_rd, .wr = gspq_wr, .ctx = &gsp->queues.view, .span = span};
  return 0;
}

static int gspq_corrupt(tinynv_gpu_t *g, const char *what, const char *why) {
  if (g->dev.pci) icd_latch(g->dev.pci, ICD_ST_LOST, "the gsp %s queue is corrupt: %s", what, why);
  return tinynv_fail("the gsp %s queue is corrupt (%s): the memory gsp-rm writes cannot be trusted, so the session is "
                     "ended", what, why);
}
static int gspq_status(tinynv_gpu_t *g, int rc, const char *what, const char *why) {
  if (rc == TINYNV_GSPQ_IO) return tinynv_fail_xport(g->dev.pci, ICD_ELOST, "the gsp queues");
  if (rc == TINYNV_GSPQ_CORRUPT) return gspq_corrupt(g, what, why);
  return 0;
}


static int rpcq_attach(tinynv_gpu_t *g, tinynv_rpcq_t *q, uint64_t base, const char *what) {
  tinynv_gsp_t *gsp = &g->gsp;
  tinynv_gspq_io_t io;
  if (gsp_qio(gsp, &io)) return -1;
  if (base > io.span || io.span - base < gsp->queue_size) return tinynv_fail("the %s queue is outside its allocation", what);
  double deadline = tinynv_now_s() + 60.0;
  uint32_t entry_off;
  do {
    entry_off = nv_rd32(&gsp->queues.view, base + offsetof(tinynv_msgq_tx_header_t, entryOff));
    if (entry_off != PAGE && nv_dead(g->dev.pci)) return tinynv_fail_xport(g->dev.pci, ICD_ELOST, "waiting for a gsp queue");


    if (entry_off != PAGE && entry_off != 0) {
      char why[96];
      snprintf(why, sizeof why, "its entry offset reads %#x, not %#llx", entry_off, (unsigned long long)PAGE);
      return gspq_corrupt(g, what, why);
    }
  } while (entry_off != PAGE && tinynv_now_s() < deadline);
  if (entry_off != PAGE) return tinynv_fail("the %s queue never initialised: its entry offset read %#x, not %#llx",
                                            what, entry_off, (unsigned long long)PAGE);
  char why[192] = "";
  tinynv_rpcq_t nq;
  int rc = tinynv_gspq_attach(&io, &nq, base, gsp->queue_size, why, sizeof why);
  if (rc != TINYNV_GSPQ_OK) return gspq_status(g, rc, what, why);
  *q = nq;
  return 0;
}


static int rpc_send_record(tinynv_gpu_t *g, uint32_t func, const void *payload, size_t len) {
  if (tinynv_gpu_lost(g)) return tinynv_gpu_lost_fail(g);
  tinynv_gsp_t *gsp = &g->gsp;
  tinynv_rpcq_t *q = &gsp->cmd_q;
  tinynv_gspq_io_t io;
  if (gsp_qio(gsp, &io)) return -1;
  uint8_t *rec = malloc(TINYNV_GSPQ_REC_MAX);
  if (!rec) return tinynv_fail("out of memory for an rpc record");
  uint32_t elem_count = tinynv_gspq_build(q, func, payload, len, rec);
  if (!elem_count) { free(rec); return tinynv_fail("a %zu byte rpc payload does not fit one record", len); }
  const uint32_t at = q->ptr, seq = q->seq;
  double deadline = tinynv_now_s() + 10.0;
  char why[192] = "";
  for (;;) {
    int rc = tinynv_gspq_send(&io, q, rec, elem_count, why, sizeof why);
    if (rc == TINYNV_GSPQ_OK) break;
    if (rc != TINYNV_GSPQ_FULL) { free(rec); return gspq_status(g, rc, "command", why); }
    if (tinynv_gpu_lost(g) || tinynv_gpu_note_transport(g, "waiting for room in the command queue")) {
      free(rec);
      return tinynv_gpu_lost_fail(g);
    }
    if (tinynv_now_s() > deadline) {
      free(rec);
      return tinynv_fail("the gsp command queue stayed full for 10 s: gsp-rm is not reading it (rpc %u)", func);
    }
    struct timespec ts = {0, 100000};
    nanosleep(&ts, NULL);
  }
  free(rec);
  __sync_synchronize();


  if (getenv("TINYNV_RPC_TRACE"))
  {

    char what[64] = "";
    if (func == TINYNV_MSG_FUNCTION_GSP_RM_ALLOC && len >= sizeof(tinynv_rpc_rm_alloc_t)) {
      tinynv_rpc_rm_alloc_t a;
      memcpy(&a, payload, sizeof(a));
      snprintf(what, sizeof(what), " class %#x object %#x parent %#x", a.hClass, a.hObject, a.hParent);
    }
    fprintf(stderr, "tinynv: rpc function %u, %zu bytes payload, %u element(s) at mem:0 %#llx (seq %u)%s\n",
            func, len, elem_count, (unsigned long long)(q->entries + (uint64_t)at * TINYNV_GSPQ_MSG_SIZE), seq, what);
  }

  tinynv_wr32(&g->dev, NV_PGSP_QUEUE_HEAD(0), 0);
  return 0;
}


static int rpc_send(tinynv_gpu_t *g, uint32_t func, const void *payload, size_t len) {
  const size_t max = TINYNV_GSPQ_REC_MAX - TINYNV_GSPQ_HDRS;
  const uint8_t *p = payload;
  if (rpc_send_record(g, func, p, len < max ? len : max)) return -1;
  for (size_t off = max; off < len; off += max)
    if (rpc_send_record(g, TINYNV_MSG_FUNCTION_CONTINUATION_RECORD, p + off, len - off < max ? len - off : max)) return -1;
  return 0;
}


static int rpc_drain(tinynv_gpu_t *g, uint32_t want, int *seen, uint8_t **reply, uint32_t *reply_len, double deadline) {
  tinynv_gsp_t *gsp = &g->gsp;
  tinynv_rpcq_t *q = &gsp->stat_q;
  tinynv_gspq_io_t io;
  if (gsp_qio(gsp, &io)) return -1;
  tinynv_gspq_rec_t *r = malloc(sizeof *r);
  if (!r) return tinynv_fail("out of memory for an rpc record");
  __sync_synchronize();
  for (uint32_t taken = 0;; taken++) {


    if (taken >= q->tx.msgCount) {
      free(r);
      return tinynv_fail("the status queue never empties (%u records taken): gsp-rm is writing faster than it is read",
                         taken);
    }
    char why[192] = "";
    int rc = tinynv_gspq_recv(&io, q, r, why, sizeof why);
    if (rc == TINYNV_GSPQ_EMPTY) { free(r); return 0; }
    if (rc != TINYNV_GSPQ_OK) { free(r); return gspq_status(g, rc, "status", why); }
    const uint8_t *msg = r->payload;
    const uint32_t len = r->payload_len, func = r->function, result = r->result;

    if (func == TINYNV_MSG_EVENT_GSP_RUN_CPU_SEQUENCER && run_cpu_seq(g, msg, len, deadline - tinynv_now_s())) { free(r); return -1; }
    else if (func == TINYNV_MSG_EVENT_OS_ERROR_LOG && len > 12)
      fprintf(stderr, "tinynv: gsp log: %.*s\n", (int)(len - 12), (const char *)msg + 12);
    if (func == TINYNV_MSG_EVENT_OS_ERROR_LOG || func == TINYNV_MSG_EVENT_MMU_FAULT_QUEUED) {
      gsp->err_state = 1;


      gsp->err_fn = func;
      gsp->err_len = len;
      uint32_t keep = len < sizeof(gsp->err_head) ? len : (uint32_t)sizeof(gsp->err_head);
      if (keep) memcpy(gsp->err_head, msg, keep);
      fprintf(stderr, "tinynv: gsp-rm reported %s (event %u, %u byte payload)\n",
              func == TINYNV_MSG_EVENT_MMU_FAULT_QUEUED ? "an mmu fault - some engine touched an address that is "
                                                          "not mapped, so look at what a descriptor points at"
                                                        : "an error log",
              func, len);
      for (uint32_t i = 0; i < keep; i += 16) {
        fprintf(stderr, "tinynv:   %04x:", i);
        for (uint32_t j = i; j < i + 16 && j < keep; j++) fprintf(stderr, " %02x", gsp->err_head[j]);
        fprintf(stderr, "\n");
      }
    }


    if (result) { free(r); return tinynv_fail("gsp-rm refused rpc %u with result %#x", func, result); }


    if (func == want) {
      if (seen) *seen = 1;
      if (reply) {
        uint8_t *copy = malloc(len ? len : 1);
        if (!copy) { free(r); return tinynv_fail("out of memory for a %u byte rpc reply", len); }
        memcpy(copy, msg, len);
        *reply = copy;
        *reply_len = len;
      }
      free(r);
      return 0;
    }
  }
}

static void fault_report(tinynv_gpu_t *g);


int tinynv_gsp_poll(tinynv_gpu_t *g) {
  int seen = 0;
  if (!g->gsp.stat_q.base || !g->gsp.stat_q.rx_off) return 0;
  if (rpc_drain(g, 0xffffffffu, &seen, NULL, NULL, tinynv_now_s() + 10.0)) return 1;


  if (g->gsp.err_state) fault_report(g);
  return g->gsp.err_state;
}


static int init_wait_report(tinynv_gpu_t *g, double elapsed) {
  tinynv_gsp_t *gsp = &g->gsp;
  tinynv_dev_t *d = &g->dev;
  icd_dev_t *pci = d->pci;

  uint32_t rp = gsp->stat_q.ptr;
  uint32_t wp = nv_rd32(&gsp->queues.view, gsp->stat_q.base + offsetof(tinynv_msgq_tx_header_t, writePtr));
  uint32_t took = nv_rd32(&gsp->queues.view, gsp->cmd_q.rx_off);
  uint32_t logput[3] = {0, 0, 0};
  for (int i = 0; i < 3; i++) logput[i] = nv_rd32(&gsp->logbuf.view, 0x10000u * (unsigned)i);
  uint32_t vd = tinynv_cfg_peek(pci, 0x00, 4), cmd = tinynv_cfg_peek(pci, 0x04, 2);
  uint32_t mbx0 = tinynv_rd32(d, NV_PGSP_FALCON_MAILBOX0), mbx1 = tinynv_rd32(d, NV_PGSP_FALCON_MAILBOX1);
  uint32_t rv = tinynv_rd32(d, g->flcn.falcon + NV_PRISCV_RISCV_CPUCTL);
  uint32_t sec = tinynv_rd32(d, g->flcn.sec2 + NV_PFALCON_FALCON_MAILBOX0);
  uint32_t wpr = tinynv_rd32(d, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
  unsigned lgen = 0, lw = 0;
  tinynv_dev_link(d, &lgen, &lw);


  fprintf(stderr, "tinynv: +%3.0fs no start-up notice yet | status rp %u wp %u, gsp read %u of our commands, log put INIT %u "
                  "INTR %u RM %u | %04x:%04x command %#06x (memory %s, bus master %s) | gsp mailbox %#x %#x, riscv %s%s, "
                  "sec2 mailbox %#x, wpr2 hi %#x, link x%u gen%u\n",
          elapsed, rp, wp, took, logput[0], logput[1], logput[2], vd & 0xffff, vd >> 16, cmd,
          (cmd & 0x2) ? "on" : "OFF", (cmd & 0x4) ? "on" : "OFF", mbx0, mbx1,
          NV_GET(rv, NV_PRISCV_RISCV_CPUCTL, ACTIVE_STAT) ? "active" : "NOT active",
          NV_GET(rv, NV_PRISCV_RISCV_CPUCTL, HALTED) ? " halted" : "", sec, wpr, lw, lgen);


  const char *knob = getenv("TINYNV_REASSERT_BME");
  if (knob && !strcmp(knob, "0")) {
    if ((cmd & 0x6) != 0x6)
      fprintf(stderr, "tinynv: the card has lost its windows under a booting gsp-rm and TINYNV_REASSERT_BME=0 leaves it "
                      "that way, so nothing it writes can reach this host\n");
    return 0;
  }
  return tinynv_dev_restore_decode(d) < 0 ? -1 : 0;
}

static int rpc_wait(tinynv_gpu_t *g, uint32_t want, double timeout_s, const char *what, uint8_t **reply, uint32_t *reply_len) {
  double start = tinynv_now_s(), deadline = start + timeout_s, next_report = start + 5.0;
  int seen = 0, gave_up = 0;
  const unsigned restored_before = g->dev.windows_restored;
  int report = want == TINYNV_MSG_EVENT_GSP_INIT_DONE && nv_live(g->dev.pci);
  if (reply) { *reply = NULL; *reply_len = 0; }


  double next_cfg = start + 0.25;
  do {


    if (tinynv_gpu_lost(g) || tinynv_gpu_note_transport(g, "an rpc wait")) return tinynv_gpu_lost_fail(g);
    if (rpc_drain(g, want, &seen, reply, reply_len, deadline)) return -1;
    if (seen) {
      if (report && tinynv_now_s() - start > 5.0)
        fprintf(stderr, "tinynv: the start-up notice arrived after %.1f s\n", tinynv_now_s() - start);
      return 0;
    }
    if (report && tinynv_now_s() >= next_cfg) {
      next_cfg += 0.25;


      uint32_t cmd = 0xffff;
      int crc = icd_cfg_rd_timed(g->dev.pci, 0x04, 2, &cmd);
      if (crc != ICD_OK) return tinynv_fail_xport(g->dev.pci, crc, "reading the command register during the start-up wait");
      if (cmd != 0xffff && (cmd & 0x6) != 0x6) {
        fprintf(stderr, "tinynv: %.2f s after the start-up wait began, the command register reads %#06x\n",
                tinynv_now_s() - start, cmd);
        if (init_wait_report(g, tinynv_now_s() - start)) return -1;
      }
    }


    if (report && !(g->dev.pci->caps & ICD_CAP_REPLAY_CLOCK) && tinynv_now_s() >= next_report) {
      if (init_wait_report(g, tinynv_now_s() - start)) return -1;
      next_report += 5.0;
    }


    if (report && g->dev.windows_restored > restored_before && tinynv_now_s() - g->dev.windows_restored_at > 10.0) {
      fprintf(stderr, "tinynv: ten seconds after the windows were put back there is still no start-up notice: giving this boot up\n");
      gave_up = 1;
      break;
    }
  } while (tinynv_now_s() < deadline);

  g->gsp.rpc_desync = 1;
  if (want == TINYNV_MSG_EVENT_GSP_INIT_DONE) g->gsp.init_timed_out = 1;


  tinynv_gsp_t *gsp = &g->gsp;
  if (want == TINYNV_MSG_EVENT_GSP_INIT_DONE && gsp->stat_q.base) {
    uint32_t rp = gsp->stat_q.ptr;
    uint32_t wp = nv_rd32(&gsp->queues.view, gsp->stat_q.base + offsetof(tinynv_msgq_tx_header_t, writePtr));
    fprintf(stderr, "tinynv: at the timeout the status queue read pointer is %u and gsp-rm's write pointer is %u (%s); "
                    "%u register sequence(s) were handled and the firmware %s reported an error\n",
            rp, wp, rp == wp ? "gsp-rm went silent after the register sequence - a hung or under-powered core, not a "
                               "message this driver mishandled" : "gsp-rm sent more than this driver consumed",
            gsp->cpu_seq_requests, gsp->err_state ? "HAS" : "has not");
  }
  if (gave_up)
    return tinynv_fail("gsp-rm never sent %s (message %u): its configuration was cleared under it %.1f s into the boot and "
                       "ten seconds after it was put back there was still nothing", what, want, g->dev.windows_restored_at - start);
  return tinynv_fail("gsp-rm never sent %s (message %u) in %.0f s", what, want, timeout_s);
}


static uint32_t next_handle(tinynv_gsp_t *gsp) { return gsp->next_handle++; }

static int rpc_call(tinynv_gpu_t *g, uint32_t func, void *head, size_t head_len, void *params, size_t params_len,
                    const char *what) {


  if (g->gsp.rpc_desync) {
    int seen = 0;
    fprintf(stderr, "tinynv: a previous rpc gave up waiting; emptying the reply queue so a late answer cannot be "
                    "mistaken for this one\n");
    if (rpc_drain(g, 0xffffffffu, &seen, NULL, NULL, tinynv_now_s() + 10.0)) return -1;
    g->gsp.rpc_desync = 0;
  }
  size_t total = head_len + params_len;
  uint8_t *buf = malloc(total ? total : 1);
  if (!buf) return tinynv_fail("out of memory for a %zu byte %s", total, what);
  memcpy(buf, head, head_len);
  if (params_len) memcpy(buf + head_len, params, params_len);
  int rc = rpc_send(g, func, buf, total);
  free(buf);
  if (rc) return -1;

  uint8_t *reply = NULL;
  uint32_t reply_len = 0;
  if (rpc_wait(g, func, 10.0, what, &reply, &reply_len)) return -1;


  int strict = (params && params_len) || func == TINYNV_MSG_FUNCTION_GSP_RM_ALLOC || func == TINYNV_MSG_FUNCTION_GSP_RM_CONTROL;
  if (strict && (uint64_t)reply_len < (uint64_t)head_len + (params ? params_len : 0)) {
    free(reply);
    return tinynv_fail("%s: gsp-rm's reply is %u bytes, short of the %zu the request was: refused rather than read as "
                       "the values that were sent", what, reply_len, head_len + (params ? params_len : 0));
  }

  if (params && params_len) memcpy(params, reply + head_len, params_len);


  if (reply_len >= head_len) memcpy(head, reply, head_len);
  free(reply);
  return 0;
}


static int alloc_status_fatal(uint32_t cls) {
  switch (cls) {
    case TINYNV_CLASS_ROOT: case TINYNV_CLASS_DEVICE: case TINYNV_CLASS_SUBDEVICE: case TINYNV_CLASS_VASPACE:
    case TINYNV_CLASS_CHANNEL_GROUP: case TINYNV_CLASS_CONTEXT_SHARE:
    case TINYNV_CLASS_GPFIFO_AMPERE: case TINYNV_CLASS_GPFIFO_BLACKWELL:
    case TINYNV_CLASS_COMPUTE_AMPERE: case TINYNV_CLASS_COMPUTE_ADA: case TINYNV_CLASS_COMPUTE_BLACKWELL:
    case TINYNV_CLASS_COMPUTE_BLACKWELL_A:
    case TINYNV_CLASS_DMA_COPY_AMPERE: case TINYNV_CLASS_DMA_COPY_BLACKWELL: return 1;
    default: return 0;
  }
}


int tinynv_gsp_control_status_fatal(uint32_t cmd, uint32_t status) {
  if (status == 0) return 0;
  if (cmd == TINYNV_CTRL_CMD_GPU_PROMOTE_CTX && status == 0x57u) return 0;
  switch (cmd) {
    case TINYNV_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE: case TINYNV_CTRL_CMD_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO:
    case TINYNV_CTRL_CMD_STATIC_KGR_GET_INFO: case TINYNV_CTRL_CMD_GPU_PROMOTE_CTX:
    case TINYNV_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES: case TINYNV_CTRL_GET_GSP_RM_FREE_HEAP: return 1;
    default: return 0;
  }
}


static int rm_alloc_as(tinynv_gpu_t *g, uint32_t client, uint32_t parent, uint32_t handle, uint32_t cls, void *params,
                       size_t params_len, uint32_t *out) {
  tinynv_gsp_t *gsp = &g->gsp;
  tinynv_rpc_rm_alloc_t head;
  memset(&head, 0, sizeof(head));
  head.hClient = client;
  head.hParent = parent;
  head.hObject = handle ? handle : next_handle(gsp);
  head.hClass = cls;
  head.paramsSize = (uint32_t)params_len;
  if (rpc_call(g, TINYNV_MSG_FUNCTION_GSP_RM_ALLOC, &head, sizeof(head), params, params_len, "object allocation")) return -1;


  gsp->last_alloc_status = head.status;
  if (head.status) {
    gsp->alloc_refused++;
    fprintf(stderr, "tinynv: gsp-rm returned status %#x allocating class %#x under parent %#x\n", head.status, cls, parent);
    if (alloc_status_fatal(cls))
      return tinynv_fail("gsp-rm refused to allocate class %#x under parent %#x: status %#x", cls, parent, head.status);
  }
  uint32_t made = cls == TINYNV_CLASS_ROOT ? client : head.hObject;
  if (out) *out = made;
  return 0;
}

static int rm_alloc(tinynv_gpu_t *g, uint32_t parent, uint32_t cls, void *params, size_t params_len, uint32_t *out) {
  return rm_alloc_as(g, TINYNV_RM_PRIV_ROOT, parent, 0, cls, params, params_len, out);
}

static int rm_control_as(tinynv_gpu_t *g, uint32_t client, uint32_t object, uint32_t cmd, void *params, size_t params_len) {
  tinynv_rpc_rm_control_t head;
  memset(&head, 0, sizeof(head));
  head.hClient = client;
  head.hObject = object;
  head.cmd = cmd;
  head.paramsSize = (uint32_t)params_len;
  if (rpc_call(g, TINYNV_MSG_FUNCTION_GSP_RM_CONTROL, &head, sizeof(head), params, params_len, "object control call"))
    return -1;
  g->gsp.last_ctrl_status = head.status;
  if (head.status) {
    fprintf(stderr, "tinynv: gsp-rm returned status %#x for control %#x on object %#x\n", head.status, cmd, object);
    if (tinynv_gsp_control_status_fatal(cmd, head.status))
      return tinynv_fail("gsp-rm refused control %#x on object %#x: status %#x", cmd, object, head.status);
  }
  return 0;
}

static int rm_control(tinynv_gpu_t *g, uint32_t object, uint32_t cmd, void *params, size_t params_len) {
  return rm_control_as(g, TINYNV_RM_PRIV_ROOT, object, cmd, params, params_len);
}


static int rusd_seq_ok(uint64_t seq) {
  return (seq < TINYNV_RUSD_SEQ_START && seq != TINYNV_RUSD_TS_INVALID) ||
         (seq >= TINYNV_RUSD_SEQ_START && (seq & 1) == 0);
}

int tinynv_gsp_free_heap(tinynv_gpu_t *g, uint64_t *out) {
  tinynv_gsp_free_heap_t p;
  memset(&p, 0, sizeof(p));
  if (rm_control(g, g->gsp.subdevice, TINYNV_CTRL_GET_GSP_RM_FREE_HEAP, &p, sizeof(p))) return -1;
  *out = p.freeHeapSize;
  return 0;
}

int tinynv_gsp_sensors_init(tinynv_gpu_t *g, uint64_t poll_mask, uint32_t freq_ms) {
  tinynv_gsp_t *gsp = &g->gsp;
  if (gsp->rusd_armed) return 0;


  if (tinynv_mm_alloc_buffer(&g->mm, sizeof(tinynv_rusd_t), 1, 1, 0, 0, 1, &gsp->rusd_mem)) return -1;


  tinynv_rusd_alloc_t ap = {.polledDataMask = poll_mask};
  if (rm_alloc(g, gsp->subdevice, TINYNV_CLASS_USER_SHARED_DATA, &ap, sizeof(ap), &gsp->rusd_obj))
    gsp->rusd_obj = 0;

  tinynv_rusd_init_t ip = {.physAddr = gsp->rusd_mem.ranges[0].paddr};
  if (rm_control(g, gsp->subdevice, TINYNV_CTRL_INIT_USER_SHARED_DATA, &ip, sizeof(ip))) goto undo;

  tinynv_rusd_poll_t pp = {.polledDataMask = poll_mask, .pollFrequencyMs = freq_ms};
  if (rm_control(g, gsp->subdevice, TINYNV_CTRL_USER_SHARED_DATA_POLL, &pp, sizeof(pp))) goto undo;

  gsp->rusd_armed = 1;
  return 0;

undo:


  gsp->rusd_obj = 0;
  gsp->rusd_armed = 0;
  if (gsp->rusd_mem.size) tinynv_vmap_free(&g->mm, &gsp->rusd_mem);
  return -1;
}

int tinynv_gsp_sensors_read(tinynv_gpu_t *g, tinynv_rusd_t *out) {
  tinynv_gsp_t *gsp = &g->gsp;
  memset(out, 0, sizeof(*out));
  if (!gsp->rusd_armed || !gsp->rusd_mem.dma.va) return tinynv_fail("sensors were not asked for on this device");
  const volatile tinynv_rusd_t *src = (const volatile tinynv_rusd_t *)gsp->rusd_mem.dma.va;


#define FIELD(f) do {                                                                  \
    for (int a = 0; a < 10; a++) {                                                     \
      uint64_t seq = src->f.ts;                                                        \
      __atomic_thread_fence(__ATOMIC_ACQUIRE);                                         \
      if (!rusd_seq_ok(seq)) continue;                                                 \
      memcpy(&out->f, (const void *)&src->f, sizeof(out->f));                          \
      __atomic_thread_fence(__ATOMIC_ACQUIRE);                                         \
      if (seq == src->f.ts) break;                                                     \
      memset(&out->f, 0, sizeof(out->f));                                              \
    }                                                                                  \
  } while (0)
  FIELD(bar1MemoryInfo); FIELD(pmaMemoryInfo); FIELD(clkPublicDomainInfos); FIELD(clkThrottleReason);
  FIELD(perfDevUtil); FIELD(memEcc); FIELD(perfCurrentPstate); FIELD(powerLimitGpu);
  FIELD(temperatures[0]); FIELD(temperatures[1]); FIELD(avgPowerUsage); FIELD(instPowerUsage); FIELD(pciBusData);
#undef FIELD
  return 0;
}


static const char *fault_type_name(uint32_t t) {
  switch (t) {
    case TINYNV_PFAULT_TYPE_PDE:                  return "no page directory entry";
    case TINYNV_PFAULT_TYPE_PDE_SIZE:             return "page directory entry of the wrong size";
    case TINYNV_PFAULT_TYPE_PTE:                  return "no page table entry - nothing is mapped there";
    case TINYNV_PFAULT_TYPE_VA_LIMIT_VIOLATION:   return "address beyond the end of the address space";
    case TINYNV_PFAULT_TYPE_UNBOUND_INST_BLOCK:   return "unbound instance block - the channel was never set up";
    case TINYNV_PFAULT_TYPE_PRIV_VIOLATION:       return "privilege violation";
    case TINYNV_PFAULT_TYPE_RO_VIOLATION:         return "wrote to a read-only mapping";
    case TINYNV_PFAULT_TYPE_WO_VIOLATION:         return "read from a write-only mapping";
    case TINYNV_PFAULT_TYPE_PITCH_MASK_VIOLATION: return "pitch mask violation";
    case TINYNV_PFAULT_TYPE_WORK_CREATION:        return "work creation fault";
    case TINYNV_PFAULT_TYPE_UNSUPPORTED_APERTURE: return "unsupported aperture - the memory is not of a kind this "
                                                         "engine can reach";
    case TINYNV_PFAULT_TYPE_CC_VIOLATION:         return "confidential computing violation";
    case TINYNV_PFAULT_TYPE_UNSUPPORTED_KIND:     return "unsupported kind";
    case TINYNV_PFAULT_TYPE_REGION_VIOLATION:     return "region violation";
    case TINYNV_PFAULT_TYPE_POISONED:             return "poisoned memory";
    case TINYNV_PFAULT_TYPE_ATOMIC_VIOLATION:     return "atomic on memory that does not support it";
    default:                                      return "a fault kind this driver does not name";
  }
}


static const char *fault_access_name(uint32_t a) {
  switch (a) {
    case TINYNV_PFAULT_ACCESS_READ:          return "read";
    case TINYNV_PFAULT_ACCESS_WRITE:         return "write";
    case TINYNV_PFAULT_ACCESS_ATOMIC:        return "atomic";
    case TINYNV_PFAULT_ACCESS_PREFETCH:      return "prefetch, so the fault is past the end of something rather than "
                                                    "at a pointer that was wrong";
    case TINYNV_PFAULT_ACCESS_ATOMIC_WEAK:   return "weak atomic";
    case TINYNV_PFAULT_ACCESS_PHYS_READ:     return "read of a PHYSICAL address";
    case TINYNV_PFAULT_ACCESS_PHYS_WRITE:    return "write to a PHYSICAL address";
    case TINYNV_PFAULT_ACCESS_PHYS_ATOMIC:   return "atomic on a PHYSICAL address";
    case TINYNV_PFAULT_ACCESS_PHYS_PREFETCH: return "prefetch of a PHYSICAL address";
    default:                                 return "an access kind this driver does not name";
  }
}

static void fault_report(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  if (gsp->fault_reported) return;


  if (!gsp->user_debugger || !gsp->compute_q.channel) return;
  gsp->fault_reported = 1;


  tinynv_sm_error_states_t *st = calloc(1, sizeof(*st));
  if (!st) return;
  st->hTargetChannel = gsp->compute_q.channel;
  st->numSMsToRead = TINYNV_DEBUG_MAX_SMS_PER_CALL;
  if (rm_control_as(g, TINYNV_RM_USER_ROOT, gsp->user_debugger, TINYNV_CTRL_CMD_DEBUG_READ_ALL_SM_ERROR_STATES, st,
                    sizeof(*st))) {


    fprintf(stderr, "tinynv: asked the debugger what faulted and it did not answer (%s)\n", tinynv_last_error());
    free(st);
    return;
  }

  if (st->mmuFault.valid) {
    tinynv_mmu_fault_info_t info;
    memset(&info, 0, sizeof(info));
    if (rm_control_as(g, TINYNV_RM_USER_ROOT, gsp->user_debugger, TINYNV_CTRL_CMD_DEBUG_READ_MMU_FAULT_INFO, &info,
                      sizeof(info))) {
      fprintf(stderr, "tinynv: an mmu fault is flagged on the compute channel but its addresses did not come back "
                      "(%s); the fault word is %#x\n", tinynv_last_error(), st->mmuFault.faultInfo);
      free(st);
      return;
    }
    uint32_t n = info.count < TINYNV_MMU_FAULT_ENTRIES ? info.count : TINYNV_MMU_FAULT_ENTRIES;
    if (n) {


      gsp->fault_have = 1;
      gsp->fault_va = info.mmuFaultInfoList[0].faultAddress;
      gsp->fault_type = info.mmuFaultInfoList[0].faultType;
      gsp->fault_access = info.mmuFaultInfoList[0].accessType;
    }
    fprintf(stderr, "tinynv: mmu fault on the compute channel, %u address%s recorded:\n", n, n == 1 ? "" : "es");
    for (uint32_t i = 0; i < n; i++)
      fprintf(stderr, "tinynv:   %#018llx  %s (%s)\n", (unsigned long long)info.mmuFaultInfoList[i].faultAddress,
              fault_type_name(info.mmuFaultInfoList[i].faultType),
              fault_access_name(info.mmuFaultInfoList[i].accessType));


    if (n > 1) fprintf(stderr, "tinynv:   (this list is kept until newer faults push entries out, so an older one may "
                               "be a repeat rather than a separate fault)\n");
  } else {


    int shown = 0;
    for (uint32_t i = 0; i < st->numSMsToRead && i < TINYNV_DEBUG_MAX_SMS_PER_CALL; i++) {
      const tinynv_sm_error_state_t *e = &st->smErrorStateArray[i];
      if (!e->hwwGlobalEsr && !e->hwwWarpEsr && !e->hwwCgaEsr) continue;
      if (!gsp->fault_sm_have) { gsp->fault_sm_have = 1; gsp->fault_sm_esr = e->hwwWarpEsr ? e->hwwWarpEsr : e->hwwGlobalEsr; }
      if (shown == 8) { fprintf(stderr, "tinynv:   (more SMs report the same; the first eight are enough)\n"); break; }
      fprintf(stderr, "tinynv:   SM %u: global esr %#x, warp esr %#x, warp pc %#llx, address %#llx\n", i,
              e->hwwGlobalEsr, e->hwwWarpEsr, (unsigned long long)e->hwwWarpEsrPc64,
              (unsigned long long)e->hwwEsrAddr);
      shown++;
    }
    if (!shown)
      fprintf(stderr, "tinynv: the debugger reports no mmu fault and no SM error, so whatever gsp-rm is complaining "
                      "about did not happen inside a kernel on the compute channel\n");
  }
  free(st);
}


int tinynv_gsp_init_objects(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  gsp->next_handle = TINYNV_RM_FIRST_HANDLE;

  tinynv_nv0000_alloc_t root;
  memset(&root, 0, sizeof(root));
  if (rm_alloc(g, 0, TINYNV_CLASS_ROOT, &root, sizeof(root), &gsp->priv_root)) return -1;

  tinynv_nv0080_alloc_t dev;
  memset(&dev, 0, sizeof(dev));
  dev.hClientShare = TINYNV_RM_PRIV_ROOT;
  if (rm_alloc(g, gsp->priv_root, TINYNV_CLASS_DEVICE, &dev, sizeof(dev), &gsp->device)) return -1;

  tinynv_nv2080_alloc_t sub;
  memset(&sub, 0, sizeof(sub));
  if (rm_alloc(g, gsp->device, TINYNV_CLASS_SUBDEVICE, &sub, sizeof(sub), &gsp->subdevice)) return -1;

  tinynv_vaspace_alloc_t va;
  memset(&va, 0, sizeof(va));
  if (rm_alloc(g, gsp->device, TINYNV_CLASS_VASPACE, &va, sizeof(va), &gsp->vaspace)) return -1;


  tinynv_fifo_device_info_t *info = calloc(1, sizeof(*info));
  if (!info) return tinynv_fail("out of memory for the engine table");
  if (rm_control(g, gsp->subdevice, TINYNV_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE, info, sizeof(*info))) { free(info); return -1; }
  gsp->nengines = info->numEntries < TINYNV_FIFO_DEVICE_ENTRIES ? info->numEntries : TINYNV_FIFO_DEVICE_ENTRIES;
  for (uint32_t i = 0; i < gsp->nengines; i++) {
    gsp->engines[i] = info->entries[i].engineData[2];
    gsp->runlists[i] = info->entries[i].engineData[3];
  }


  for (uint32_t i = 0; i < gsp->nengines; i++)
    fprintf(stderr, "tinynv: engine %-16.16s type 0x%x runlist %u numPbdmas %u pbdmaIds [%u,%u]\n",
            info->entries[i].engineName, gsp->engines[i], gsp->runlists[i],
            info->entries[i].numPbdmas, info->entries[i].pbdmaIds[0], info->entries[i].pbdmaIds[1]);
  free(info);


  uint64_t res_size = 512ull << 20;
  uint64_t res_va = tinynv_mm_alloc_va(&g->mm, res_size, 0);
  if (res_va == TINYNV_BAD_ADDR) return -1;

  tinynv_pt_t levels[TINYNV_MAX_PT_LEVELS];
  int nlevels = 0;
  if (tinynv_mm_page_tables(&g->mm, g->mm.root_page_table, res_va, res_size, levels, &nlevels)) return -1;
  if (nlevels > TINYNV_MAX_PDE_LEVELS) return tinynv_fail("the page table is %d levels deep, more than the %d gsp-rm takes",
                                                          nlevels, TINYNV_MAX_PDE_LEVELS);

  tinynv_copy_pdes_t pdes;
  memset(&pdes, 0, sizeof(pdes));
  pdes.pageSize = res_size;
  pdes.numLevelsToCopy = 3;
  pdes.virtAddrLo = res_va;
  pdes.virtAddrHi = res_va + res_size - 1;
  for (int i = 0; i < nlevels; i++) {
    pdes.levels[i].physAddress = levels[i].paddr;
    pdes.levels[i].size = i == 0 ? (uint64_t)g->mm.pte_cnt[0] * 8 : 0x1000;
    pdes.levels[i].aperture = 1;

    uint64_t covers = g->mm.pte_covers[i];
    uint8_t shift = 0;
    while (covers > 1) { covers >>= 1; shift++; }
    pdes.levels[i].pageShift = shift;
  }
  if (rm_control(g, gsp->vaspace, TINYNV_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES, &pdes, sizeof(pdes))) return -1;
  gsp->reserved_va = res_va;
  gsp->reserved_levels = nlevels;
  return 0;
}


static int fill_channel_state(tinynv_gpu_t *g, uint32_t client, tinynv_gpfifo_alloc_t *p, tinynv_vmap_t *ramfc_out,
                              tinynv_bootmem_t *mthd_out) {
  tinynv_vmap_t ramfc;
  if (tinynv_mm_valloc(&g->mm, 0x1000, 0x1000, 1, 0, &ramfc)) return -1;
  tinynv_bootmem_t mthd;
  if (tinynv_alloc_boot_mem(&g->mm, 0x5000, NULL, 0, &mthd)) return -1;
  p->ramfcMem = (tinynv_memory_desc_t){.base = ramfc.ranges[0].paddr, .size = 0x200, .addressSpace = 2};
  p->instanceMem = (tinynv_memory_desc_t){.base = ramfc.ranges[0].paddr, .size = 0x1000, .addressSpace = 2};
  p->mthdbufMem = (tinynv_memory_desc_t){.base = mthd.paddr, .size = 0x5000, .addressSpace = 2};


  if (client != TINYNV_RM_PRIV_ROOT && p->hObjectError) {


    p->errorNotifierMem = (tinynv_memory_desc_t){.base = p->hObjectError, .size = 48, .addressSpace = 2};
    p->internalFlags |= (3u << 2);
    p->userdMem = (tinynv_memory_desc_t){.base = p->hUserdMemory[0] + p->userdOffset[0], .size = 0x400, .addressSpace = 2};
  }
  if (ramfc_out) *ramfc_out = ramfc;
  if (mthd_out) *mthd_out = mthd;
  return 0;
}

int tinynv_gsp_init_channel(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  const uint32_t entries = 32;

  if (tinynv_mm_valloc(&g->mm, 4 << 10, 0x1000, 1, 0, &gsp->gpfifo)) return -1;

  tinynv_gpfifo_alloc_t p;
  memset(&p, 0, sizeof(p));
  p.gpFifoOffset = gsp->gpfifo.va;
  p.gpFifoEntries = entries;
  p.engineType = 1;
  p.cid = 3;
  p.hVASpace = gsp->vaspace;
  p.internalFlags = 0x1a;
  p.flags = 0x200320;

  uint64_t userd_off = (uint64_t)entries * 8;
  p.userdOffset[0] = userd_off;
  if (fill_channel_state(g, TINYNV_RM_PRIV_ROOT, &p, &gsp->ramfc, &gsp->mthdbuf)) return -1;
  p.userdMem = (tinynv_memory_desc_t){.base = gsp->gpfifo.ranges[0].paddr + userd_off, .size = 0x20, .addressSpace = 2};

  if (rm_alloc(g, gsp->device, g->dev.class_gpfifo, &p, sizeof(p), &gsp->channel)) return -1;


  gsp->channel_runlist = 0;
  for (uint32_t i = 0; i < gsp->nengines; i++)
    if (gsp->engines[i] == p.engineType) gsp->channel_runlist = gsp->runlists[i];
  return 0;
}

static uint64_t round_up_to(uint64_t v, uint64_t a) { return a ? (v + a - 1) / a * a : v; }


int tinynv_gsp_init_gr_context(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;

  tinynv_kgr_ctx_info_t *info = calloc(1, sizeof(*info));
  if (!info) return tinynv_fail("out of memory for the context buffer sizes");
  if (rm_control(g, gsp->subdevice, TINYNV_CTRL_CMD_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO, info, sizeof(*info))) {
    free(info);
    return -1;
  }
  const tinynv_ctx_buffer_info_t *e = info->engineContextBuffersInfo[0].engine;


  uint64_t gr_size = gsp->gr_size = round_up_to((uint64_t)e[0].size + 0x40000, e[0].alignment);
  uint64_t patch_size = gsp->patch_size = round_up_to(e[16].size, e[16].alignment);
  uint64_t cfg[11];
  for (int x = 3; x <= 10; x++) cfg[x] = round_up_to(e[x + 14].size, x == 5 ? (2u << 20) : e[x + 14].alignment);


  const struct { uint16_t id; uint64_t size; int phys, virt; } WANT[] = {
    {0, gr_size, 1, 1},    {2, patch_size, 1, 1},
    {3, cfg[3], 0, 1},     {4, cfg[4], 0, 1},   {5, cfg[5], 0, 1},   {6, cfg[6], 0, 1},
    {9, cfg[9], 1, 1},     {10, cfg[10], 1, 0}, {11, cfg[10], 1, 1},
  };
  const size_t n = sizeof(WANT) / sizeof(*WANT);

  tinynv_promote_ctx_t *prom = calloc(1, sizeof(*prom));
  if (!prom) { free(info); return tinynv_fail("out of memory for the context promotion"); }
  prom->engineType = 1;
  prom->hChanClient = TINYNV_RM_PRIV_ROOT;
  prom->hObject = gsp->channel;
  prom->entryCount = (uint32_t)n;
  for (size_t i = 0; i < n; i++) {
    tinynv_vmap_t *m = &gsp->grctx[i];
    if (tinynv_mm_valloc(&g->mm, WANT[i].size, 0x1000, 1, 0, m)) { free(prom); free(info); return -1; }
    prom->promoteEntry[i].bufferId = WANT[i].id;
    prom->promoteEntry[i].gpuVirtAddr = WANT[i].virt ? m->va : 0;
    prom->promoteEntry[i].bInitialize = (uint8_t)WANT[i].phys;
    prom->promoteEntry[i].gpuPhysAddr = WANT[i].phys ? m->ranges[0].paddr : 0;
    prom->promoteEntry[i].size = WANT[i].phys ? WANT[i].size : 0;
    prom->promoteEntry[i].physAttr = WANT[i].phys ? 4 : 0;
    prom->promoteEntry[i].bNonmapped = (uint8_t)(WANT[i].phys && !WANT[i].virt);
  }
  gsp->ngrctx = (int)n;

  int rc = rm_control(g, gsp->subdevice, TINYNV_CTRL_CMD_GPU_PROMOTE_CTX, prom, sizeof(*prom));
  free(prom);
  free(info);
  if (rc) return -1;


  if (rm_alloc(g, gsp->channel, g->dev.class_compute, NULL, 0, &gsp->compute_obj)) return -1;
  return rm_alloc(g, gsp->channel, g->dev.class_dma_copy, NULL, 0, &gsp->dma_copy_obj);
}


int tinynv_gsp_open_client(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  const uint32_t cl = TINYNV_RM_USER_ROOT;


  if (tinynv_mm_reserve_bar_pool(&g->mm)) return -1;

  tinynv_nv0000_alloc_t root;
  memset(&root, 0, sizeof(root));
  if (rm_alloc_as(g, cl, 0, 0, TINYNV_CLASS_ROOT, &root, sizeof(root), &gsp->user_root)) return -1;

  tinynv_nv0080_alloc_t dev;
  memset(&dev, 0, sizeof(dev));
  dev.hClientShare = cl;
  dev.vaMode = 0;
  if (rm_alloc_as(g, cl, cl, 0, TINYNV_CLASS_DEVICE, &dev, sizeof(dev), &gsp->user_device)) return -1;

  tinynv_nv2080_alloc_t sub;
  memset(&sub, 0, sizeof(sub));
  if (rm_alloc_as(g, cl, gsp->user_device, 0, TINYNV_CLASS_SUBDEVICE, &sub, sizeof(sub), &gsp->user_subdevice)) return -1;

  tinynv_memory_virtual_alloc_t vm;
  memset(&vm, 0, sizeof(vm));
  vm.limit = 0x1ffffffffffffull;
  if (rm_alloc_as(g, cl, gsp->user_device, 0, TINYNV_CLASS_MEMORY_VIRTUAL, &vm, sizeof(vm), &gsp->user_virtmem)) return -1;


  tinynv_perf_boost_t boost;
  memset(&boost, 0, sizeof(boost));
  boost.duration = 0xffffffff;
  boost.flags = (TINYNV_PERF_BOOST_CUDA_YES << 4) | (TINYNV_PERF_BOOST_CUDA_PRIORITY_HIGH << 6) | TINYNV_PERF_BOOST_CMD_BOOST_TO_MAX;
  if (rm_control_as(g, cl, gsp->user_subdevice, TINYNV_CTRL_CMD_PERF_BOOST, &boost, sizeof(boost))) return -1;


  tinynv_vaspace_alloc_t va;
  memset(&va, 0, sizeof(va));
  va.vaBase = 0x1000;
  va.vaSize = 0x1fffffb000000ull;
  va.flags = TINYNV_VASPACE_FLAGS_ENABLE_PAGE_FAULTING | TINYNV_VASPACE_FLAGS_IS_EXTERNALLY_OWNED;
  if (rm_alloc_as(g, cl, gsp->user_device, 0, TINYNV_CLASS_VASPACE, &va, sizeof(va), &gsp->user_vaspace)) return -1;


  tinynv_set_page_directory_t pd;
  memset(&pd, 0, sizeof(pd));
  pd.hClient = cl;
  pd.hDevice = gsp->user_device;
  pd.pasid = 0xffffffff;
  pd.params.physAddress = g->mm.root_page_table;
  pd.params.numEntries = g->mm.pte_cnt[0];
  pd.params.flags = 0x8;
  pd.params.hVASpace = gsp->user_vaspace;
  pd.params.subDeviceId = 1;
  pd.params.pasid = 0xffffffff;
  if (rpc_call(g, TINYNV_MSG_FUNCTION_SET_PAGE_DIRECTORY, &pd, sizeof(pd), NULL, 0, "handing over the page tables")) return -1;

  tinynv_channel_group_alloc_t grp;
  memset(&grp, 0, sizeof(grp));
  grp.engineType = TINYNV_ENGINE_TYPE_GRAPHICS;
  if (rm_alloc_as(g, cl, gsp->user_device, 0, TINYNV_CLASS_CHANNEL_GROUP, &grp, sizeof(grp), &gsp->user_group)) return -1;


  {
    const char *ce = getenv("TINYNV_CE_GROUP"), *route = getenv("TINYNV_CE_ROUTE");
    gsp->ce_route_asked = route && *route && *route != '0';
    uint32_t et = 0;
    int ask = 0;
    if (ce) {
      et = (uint32_t)strtoul(ce, NULL, 0);
      ask = 1;
    } else if (gsp->ce_route_asked) {
      et = tinynv_ce_route_pick(gsp->engines, gsp->runlists, gsp->nengines, gsp->channel_runlist);
      if (et)
        fprintf(stderr, "tinynv: TINYNV_CE_ROUTE: picked copy engine type 0x%x (CE%u), the first not on the compute "
                        "channel's runlist %u\n", et, et - 0x9, gsp->channel_runlist);
      else
        fprintf(stderr, "tinynv: TINYNV_CE_ROUTE: every copy engine is on the compute channel's runlist %u, so none can "
                        "overlap a kernel; not allocating a copy-engine group\n", gsp->channel_runlist);
      ask = et != 0;
    }
    if (ask) {
      uint32_t rl = 0xffffffffu;
      for (uint32_t i = 0; i < gsp->nengines; i++) if (gsp->engines[i] == et) rl = gsp->runlists[i];
      if (rl == 0xffffffffu) {
        fprintf(stderr, "tinynv: CE group probe: no engine of type 0x%x in the table; not asking\n", et);
      } else {


        if (ce && rl == gsp->channel_runlist)
          fprintf(stderr, "tinynv: WARNING: TINYNV_CE_GROUP=0x%x is on runlist %u, the compute channel's own: copies on it "
                          "are not expected to overlap kernels (the runlist is shared with GR0); honoured as asked, "
                          "unset TINYNV_CE_GROUP to let TINYNV_CE_ROUTE pick an engine on another runlist\n", et, rl);
        tinynv_channel_group_alloc_t g2;
        memset(&g2, 0, sizeof(g2));
        g2.engineType = et;
        uint32_t h = 0;
        uint32_t refused0 = gsp->alloc_refused;
        int rc = rm_alloc_as(g, cl, gsp->user_device, 0, TINYNV_CLASS_CHANNEL_GROUP, &g2, sizeof(g2), &h);
        fprintf(stderr, "tinynv: CE group probe: engineType 0x%x (runlist %u) -> rc %d, rm status %#x, handle 0x%x\n", et,
                rl, rc, gsp->last_alloc_status, h);
        if (!rc) {
          gsp->ce_group = h; gsp->ce_runlist = rl; gsp->ce_engine = et;
          tinynv_ctxshare_alloc_t cs;
          memset(&cs, 0, sizeof(cs));
          cs.hVASpace = gsp->user_vaspace;


          cs.flags = TINYNV_CTXSHARE_FLAGS_SUBCONTEXT_SYNC;
          if (rm_alloc_as(g, cl, h, 0, TINYNV_CLASS_CONTEXT_SHARE, &cs, sizeof(cs), &gsp->ce_ctxshare))
            fprintf(stderr, "tinynv: CE group probe: context share FAILED\n");
          else
            gsp->ce_alloc_ok = gsp->alloc_refused == refused0;
        }
      }
    }
  }


  { const char *e = getenv("TINYNV_TIMESLICE_US");
    uint64_t us = e && *e ? strtoull(e, NULL, 10) : 0;
    if (us) {
      tinynv_timeslice_t ts = {.timesliceUs = us};
      if (rm_control_as(g, cl, gsp->user_group, TINYNV_CTRL_CMD_SET_TIMESLICE, &ts, sizeof(ts))) return -1;
      fprintf(stderr, "libtinynv: the channel group's timeslice was asked to be %llu us\n", (unsigned long long)us);
    } }

  tinynv_ctxshare_alloc_t share;
  memset(&share, 0, sizeof(share));
  share.hVASpace = gsp->user_vaspace;
  share.flags = TINYNV_CTXSHARE_FLAGS_SUBCONTEXT_ASYNC;
  if (rm_alloc_as(g, cl, gsp->user_group, 0, TINYNV_CLASS_CONTEXT_SHARE, &share, sizeof(share), &gsp->user_ctxshare)) return -1;
  { const char *e = getenv("TINYNV_SPLIT_CTXSHARE");
    if (e && *e && *e != '0') {
      tinynv_ctxshare_alloc_t cs;
      memset(&cs, 0, sizeof(cs));
      cs.hVASpace = gsp->user_vaspace;
      cs.flags = TINYNV_CTXSHARE_FLAGS_SUBCONTEXT_ASYNC;
      if (rm_alloc_as(g, cl, gsp->user_group, 0, TINYNV_CLASS_CONTEXT_SHARE, &cs, sizeof(cs), &gsp->copy_ctxshare))
        return -1;
      fprintf(stderr, "libtinynv: the copy channel was given a context share of its own (was asked for)\n");
    } }


  tinynv_gr_static_info_t *info = calloc(1, sizeof(*info));
  if (!info) return tinynv_fail("out of memory for the chip's geometry");
  if (rm_control_as(g, cl, gsp->user_subdevice, TINYNV_CTRL_CMD_STATIC_KGR_GET_INFO, info, sizeof(*info))) { free(info); return -1; }
  const tinynv_gr_info_t *il = info->engineInfo[0].infoList;

  gsp->max_gpcs = il[TINYNV_GR_INFO_NUM_GPCS].data;
  gsp->max_tpc_per_gpc = il[TINYNV_GR_INFO_NUM_TPC_PER_GPC].data;
  gsp->max_sm_per_tpc = il[TINYNV_GR_INFO_NUM_SM_PER_TPC].data;
  gsp->max_warps_per_sm = il[TINYNV_GR_INFO_MAX_WARPS_PER_SM].data;
  gsp->sm_version = il[TINYNV_GR_INFO_SM_VERSION].data;
  free(info);


  if (tinynv_mm_alloc_buffer(&g->mm, 0x1000, 0, 0, 0, 0, 0, &gsp->scratch)) return -1;


  return tinynv_mm_alloc_buffer(&g->mm, 128ull << 20, 1, 0, 0, 0, 0, &gsp->staging);
}


static int promote(tinynv_gpu_t *g, uint32_t client, uint32_t object, tinynv_vmap_t *bufs, const uint64_t *sizes, int n,
                   int by_phys) {
  tinynv_gsp_t *gsp = &g->gsp;
  tinynv_promote_ctx_t *prom = calloc(1, sizeof(*prom));
  if (!prom) return tinynv_fail("out of memory for a context promotion");
  prom->engineType = 1;
  prom->hChanClient = client;
  prom->hObject = object;
  prom->entryCount = (uint32_t)n;
  for (int i = 0; i < n; i++) {
    prom->promoteEntry[i].bufferId = (uint16_t)i;
    prom->promoteEntry[i].gpuVirtAddr = by_phys ? 0 : bufs[i].va;
    prom->promoteEntry[i].bInitialize = (uint8_t)by_phys;
    prom->promoteEntry[i].gpuPhysAddr = by_phys ? bufs[i].ranges[0].paddr : 0;
    prom->promoteEntry[i].size = by_phys ? sizes[i] : 0;
    prom->promoteEntry[i].physAttr = by_phys ? 4 : 0;
    prom->promoteEntry[i].bNonmapped = (uint8_t)by_phys;
  }
  int rc = rm_control_as(g, client, gsp->user_subdevice, TINYNV_CTRL_CMD_GPU_PROMOTE_CTX, prom, sizeof(*prom));
  free(prom);
  return rc;
}


#define TINYNV_NOTIFIER_BYTES (48ull << 20)

static int new_queue(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t offset, uint32_t entries, int compute,
                     uint32_t group, uint32_t runlist, uint32_t ctxshare, uint32_t engine, uint64_t notifier_bytes) {
  tinynv_gsp_t *gsp = &g->gsp;
  const uint32_t cl = TINYNV_RM_USER_ROOT;


  if (tinynv_mm_alloc_buffer(&g->mm, notifier_bytes, 0, 0, 1, 0, 0, &q->notifier))
    return tinynv_fail("a queue's %llu MB error notifier could not be allocated - the reserve is exhausted, not RM "
                       "refusing", (unsigned long long)(notifier_bytes >> 20));

  tinynv_gpfifo_alloc_t p;
  memset(&p, 0, sizeof(p));
  p.gpFifoOffset = gsp->fifo_mem.va + offset;
  p.gpFifoEntries = entries;


  p.flags |= (1u << 27);

  if (q->notifier.ranges[0].paddr > 0xffffffffull)
    return tinynv_fail("the error notifier is at %#llx, above what this field can carry in 32 bits",
                       (unsigned long long)q->notifier.ranges[0].paddr);
  p.hObjectError = (uint32_t)q->notifier.ranges[0].paddr;

  if (gsp->fifo_mem.ranges[0].paddr > 0xffffffffull)
    return tinynv_fail("the channel's ring memory is at %#llx, above what its handle can carry in 32 bits",
                       (unsigned long long)gsp->fifo_mem.ranges[0].paddr);
  p.hObjectBuffer = (uint32_t)gsp->fifo_mem.ranges[0].paddr;
  p.hUserdMemory[0] = (uint32_t)gsp->fifo_mem.ranges[0].paddr;
  p.userdOffset[0] = (uint64_t)entries * 8 + offset;


  if (engine) p.engineType = engine;
  p.hContextShare = ctxshare ? ctxshare : gsp->user_ctxshare;
  if (!ctxshare && !compute && gsp->copy_ctxshare) p.hContextShare = gsp->copy_ctxshare;


  { const char *e = getenv("TINYNV_RUNQUEUE_SPLIT");
    if (e && *e && *e != '0' && !compute) {
      p.flags |= (1u << 4);
      fprintf(stderr, "libtinynv: the copy channel was put on runqueue ONE (was asked for)\n");
    } }


  if (fill_channel_state(g, cl, &p, NULL, NULL)) {
    fprintf(stderr, "tinynv: fill_channel_state failed for group %#x: %s\n", group, tinynv_last_error());
    return -1;
  }
  if (rm_alloc_as(g, cl, group, 0, g->dev.class_gpfifo, &p, sizeof(p), &q->channel))
    return tinynv_fail("GSP-RM refused a GPFIFO channel in group %#x (engine %#x, runlist %u)", group, engine, runlist);

  if (compute) {
    if (rm_alloc_as(g, cl, q->channel, 0, g->dev.class_compute, NULL, 0, &q->object)) return -1;


    const uint64_t sizes[3] = {gsp->gr_size, gsp->patch_size, gsp->patch_size};
    for (int i = 0; i < 3; i++)
      if (tinynv_mm_valloc(&g->mm, sizes[i], 0x1000, 1, 0, &q->grctx[i])) return -1;
    if (promote(g, cl, q->channel, q->grctx, sizes, 3, 1)) return -1;


    tinynv_vmap_t discarded[3];
    for (int i = 0; i < 3; i++)
      if (tinynv_mm_valloc(&g->mm, sizes[i], 0x1000, 1, 0, &discarded[i])) return -1;
    if (promote(g, cl, q->channel, q->grctx, sizes, 3, 0)) return -1;

    tinynv_debugger_alloc_t dbg;
    memset(&dbg, 0, sizeof(dbg));
    dbg.hAppClient = cl;
    dbg.hClass3dObject = q->object;
    if (rm_alloc_as(g, cl, gsp->user_device, 0, TINYNV_CLASS_DEBUGGER, &dbg, sizeof(dbg), &gsp->user_debugger)) return -1;
  } else {


    tinynv_dma_copy_alloc_t ce;
    memset(&ce, 0, sizeof(ce));
    ce.version = TINYNV_DMA_COPY_PARAMS_VERSION_1;
    ce.engineType = engine;


    uint32_t cls = g->dev.class_dma_copy;
    if (engine) { const char *cs2 = getenv("TINYNV_CE_CLASS"); if (cs2) cls = (uint32_t)strtoul(cs2, NULL, 0); }
    if (rm_alloc_as(g, cl, q->channel, 0, cls, engine ? &ce : NULL, engine ? sizeof(ce) : 0, &q->object))
      return tinynv_fail("GSP-RM refused copy class %#x on the channel in group %#x (engine %#x)", cls, group, engine);
  }


  tinynv_work_submit_token_t tok;
  memset(&tok, 0, sizeof(tok));
  tok.workSubmitToken = 0xffffffffu;
  if (rm_control_as(g, cl, q->channel, TINYNV_CTRL_CMD_GET_WORK_SUBMIT_TOKEN, &tok, sizeof(tok))) return -1;


  if (tok.workSubmitToken == 0xffffffffu)
    return tinynv_fail("gsp-rm did not fill in a work submit token for channel %#x (rm status %#x); the doorbell "
                       "would be invented, and an invented doorbell is never rung by anything real", q->channel,
                       gsp->last_ctrl_status);
  if (gsp->last_ctrl_status)
    fprintf(stderr, "tinynv: gsp-rm answered the work submit token control with status %#x but did fill the token "
                    "in (%#x) - using it, and that is luck rather than contract\n",
            gsp->last_ctrl_status, tok.workSubmitToken);


  { uint32_t rm_rl = (tok.workSubmitToken >> 16) & 0x7f;
    if (rm_rl && rm_rl != runlist)
      fprintf(stderr, "tinynv: gsp-rm put runlist %u in the token for a channel this driver placed on runlist %u - "
                      "one of the two is wrong, and the doorbell can only be built from one of them\n", rm_rl, runlist); }
  q->token = (tok.workSubmitToken & 0xfffu) | (runlist << 16) | (1u << 30);
  q->entries = entries;
  q->ring_va = gsp->fifo_mem.va + offset;


  q->gpput_off = offset + (uint64_t)entries * 8 + TINYNV_GPFIFO_GPPUT_OFF;
  return 0;
}


int tinynv_gsp_init_queues(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;


  if (tinynv_mm_alloc_buffer(&g->mm, 3ull << 20, 0, 1, 0, 1, 0, &gsp->fifo_mem)) return -1;

  if (new_queue(g, &gsp->compute_q, 0, 0x10000, 1, gsp->user_group, gsp->channel_runlist, 0, 0, TINYNV_NOTIFIER_BYTES)) return -1;
  if (new_queue(g, &gsp->copy_q, 0x100000, 0x10000, 0, gsp->user_group, gsp->channel_runlist, 0, 0, TINYNV_NOTIFIER_BYTES)) return -1;


  if (gsp->ce_group) {
    uint32_t refused0 = gsp->alloc_refused;
    if (new_queue(g, &gsp->ce_copy_q, 0x200000, 0x10000, 0, gsp->ce_group, gsp->ce_runlist, gsp->ce_ctxshare,
                  gsp->ce_engine, TINYNV_NOTIFIER_BYTES)) {
      fprintf(stderr, "tinynv: CE channel probe: FAILED in group 0x%x: %s\n", gsp->ce_group, tinynv_last_error());
      gsp->ce_copy_q.entries = 0;
    } else {
      int queue_ok = gsp->alloc_refused == refused0;
      tinynv_gpfifo_schedule_t cesched;
      memset(&cesched, 0, sizeof(cesched));
      cesched.bEnable = 1;
      int rc = rm_control_as(g, TINYNV_RM_USER_ROOT, gsp->ce_group, TINYNV_CTRL_CMD_GPFIFO_SCHEDULE, &cesched, sizeof(cesched));
      uint32_t st = rc ? 0xffffffffu : gsp->last_ctrl_status;
      gsp->ce_ready = gsp->ce_alloc_ok && queue_ok && !rc && !st;
      fprintf(stderr, "tinynv: CE channel probe: channel 0x%x token 0x%x on runlist %u, schedule rc %d rm status %#x; "
                      "%s\n", gsp->ce_copy_q.channel, gsp->ce_copy_q.token, gsp->ce_runlist, rc, st,
              gsp->ce_ready ? "every allocation and the schedule returned status 0"
                            : "NOT ready: an allocation or the schedule was refused (see the status lines above)");
    }
  }

  tinynv_gpfifo_schedule_t sched;
  memset(&sched, 0, sizeof(sched));
  sched.bEnable = 1;
  return rm_control_as(g, TINYNV_RM_USER_ROOT, gsp->user_group, TINYNV_CTRL_CMD_GPFIFO_SCHEDULE, &sched, sizeof(sched));
}


static int init_rm_args(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  const uint64_t queue_size = gsp->queue_size = 0x40000;


  uint64_t queue_pte_cnt = (queue_size * 2) / PAGE;
  uint64_t pte_cnt = queue_pte_cnt + round_up(queue_pte_cnt * 8, PAGE) / PAGE;
  uint64_t pt_size = round_up(pte_cnt * 8, PAGE);
  if (tinynv_alloc_boot_mem(&g->mm, pt_size + queue_size * 2, NULL, 1, &gsp->queues)) return -1;
  gsp->cmd_q_off = pt_size;


  if (gsp->queues.in_sysmem && gsp->queues.dma.va && gsp->queues.dma.size >= pt_size + queue_size * 2)
    memset((uint8_t *)gsp->queues.dma.va + pt_size, 0, queue_size * 2);

  for (size_t i = 0; i < gsp->queues.naddrs; i++) nv_wr_block(&gsp->queues.view, i * 8, &gsp->queues.addrs[i], 8);

  tinynv_gsp_args_cached_t args;
  memset(&args, 0, sizeof(args));
  args.bDmemStack = 1;
  args.messageQueueInitArguments.sharedMemPhysAddr = gsp->queues.addrs[0];
  args.messageQueueInitArguments.pageTableEntryCount = (uint32_t)pte_cnt;
  args.messageQueueInitArguments.cmdQueueOffset = pt_size;
  args.messageQueueInitArguments.statQueueOffset = pt_size + queue_size;
  if (tinynv_alloc_boot_mem(&g->mm, sizeof(args), &args, -1, &gsp->rm_args)) return -1;
  gsp->rm_args_sysmem = gsp->rm_args.addrs[0];

  tinynv_msgq_tx_header_t hdr;
  memset(&hdr, 0, sizeof(hdr));
  hdr.version = 0;
  hdr.size = (uint32_t)queue_size;
  hdr.msgSize = (uint32_t)PAGE;
  hdr.msgCount = (uint32_t)((queue_size - PAGE) / PAGE);
  hdr.writePtr = 0;
  hdr.flags = 1;
  hdr.rxHdrOff = (uint32_t)sizeof(hdr);
  hdr.entryOff = (uint32_t)PAGE;
  nv_wr_block(&gsp->queues.view, pt_size, &hdr, sizeof(hdr));


  return rpcq_attach(g, &gsp->cmd_q, pt_size, "command");
}


static int init_libos_args(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  static const char *LOGS[] = {"INIT", "INTR", "RM", "MNOC", "KRNL"};

  if (tinynv_alloc_boot_mem(&g->mm, 2 * MB, NULL, -1, &gsp->logbuf)) return -1;
  if (tinynv_alloc_boot_mem(&g->mm, PAGE, NULL, -1, &gsp->libos_args)) return -1;
  gsp->libos_args_sysmem = gsp->libos_args.addrs[0];

  tinynv_libos_region_t regions[6];
  memset(regions, 0, sizeof(regions));
  for (int i = 0; i < 5; i++) {
    char name[16];
    snprintf(name, sizeof(name), "LOG%s", LOGS[i]);
    regions[i].kind = TINYNV_LIBOS_MEMORY_REGION_CONTIGUOUS;
    regions[i].loc = TINYNV_LIBOS_MEMORY_REGION_LOC_SYSMEM;
    regions[i].size = 0x10000;
    regions[i].id8 = id8_of(name);
    regions[i].pa = gsp->logbuf.addrs[0] + 0x10000ull * i;
  }
  regions[5].kind = TINYNV_LIBOS_MEMORY_REGION_CONTIGUOUS;
  regions[5].loc = TINYNV_LIBOS_MEMORY_REGION_LOC_SYSMEM;
  regions[5].size = PAGE;
  regions[5].id8 = id8_of("RMARGS");
  regions[5].pa = gsp->rm_args_sysmem;
  nv_wr_block(&gsp->libos_args.view, 0, regions, sizeof(regions));
  return 0;
}


static int init_gsp_image(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;

  if (tinynv_fw_load("ga102", "gsp-" TINYNV_FW_VER ".bin", GSP_SHA, &gsp->gsp_fw)) return -1;

  const uint8_t *image, *sig;
  size_t image_len, sig_len;
  char sig_name[64];

  snprintf(sig_name, sizeof(sig_name), ".fwsignature_%c%c%c%cx", lower_ascii(g->dev.chip_name[0]), lower_ascii(g->dev.chip_name[1]),
           lower_ascii(g->dev.chip_name[2]), lower_ascii(g->dev.chip_name[3]));
  if (tinynv_elf_section(&gsp->gsp_fw, ".fwimage", &image, &image_len)) return -1;
  if (tinynv_elf_section(&gsp->gsp_fw, sig_name, &sig, &sig_len)) return -1;
  gsp->gsp_image_size = image_len;


  if (image_len > TINYNV_FW_IMAGE_BOUND)
    return tinynv_fail("the GSP-RM image is %zu bytes, past the %llu MB the firmware reservation was sized for - raise "
                       "TINYNV_FW_IMAGE_BOUND and the reservation with it (fw_layout.h)",
                       image_len, (unsigned long long)(TINYNV_FW_IMAGE_BOUND >> 20));

  size_t npages[4], offsets[4] = {0, 0, 0, 0};
  npages[3] = round_up(image_len, PAGE) / PAGE;
  for (int i = 3; i > 0; i--) npages[i - 1] = ((npages[i] - 1) >> (TINYNV_LIBOS_MEMORY_REGION_RADIX_PAGE_LOG2 - 3)) + 1;
  for (int i = 1; i < 4; i++) offsets[i] = offsets[i - 1] + npages[i - 1] * PAGE;

  if (tinynv_alloc_boot_mem(&g->mm, offsets[3] + image_len, NULL, -1, &gsp->radix3)) return -1;
  nv_wr_block(&gsp->radix3.view, offsets[3], image, image_len);


  size_t cur = 0;
  for (int i = 0; i < 3; i++) {
    cur += npages[i];
    if (cur + npages[i + 1] > gsp->radix3.naddrs) return tinynv_fail("the gsp image page table does not fit its allocation");
    nv_wr_block(&gsp->radix3.view, offsets[i], &gsp->radix3.addrs[cur], npages[i + 1] * 8);
  }

  return tinynv_alloc_boot_mem(&g->mm, sig_len, sig, -1, &gsp->signature);
}


static int init_boot_binary_image(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  const char *sha = bl_sha(g->dev.fw_name);
  if (!sha) return tinynv_fail("no riscv bootloader hash is pinned for %s, so its image cannot be trusted", g->dev.fw_name);
  if (tinynv_fw_load(g->dev.fw_name, "bootloader-" TINYNV_FW_VER ".bin", sha, &gsp->bl_fw)) return -1;

  const uint8_t *data;
  size_t data_len;
  if (tinynv_gsp_bl_parse(gsp->bl_fw.data, gsp->bl_fw.size, &gsp->bl_desc, &data, &data_len)) return -1;
  gsp->bootloader_size = data_len;
  return tinynv_alloc_boot_mem(&g->mm, data_len, data, -1, &gsp->bootloader);
}


int tinynv_gsp_bl_parse(const uint8_t *b, size_t n, tinynv_riscv_ucode_desc_t *desc, const uint8_t **data, size_t *data_len) {
  tinynv_nvfw_bin_hdr_t h;
  if (!b || n < sizeof(h)) { tinynv_fail("the riscv bootloader is truncated"); return -1; }
  memcpy(&h, b, sizeof(h));
  if ((uint64_t)h.data_offset + h.data_size > n || (uint64_t)h.header_offset + sizeof(*desc) > n) {
    tinynv_fail("the riscv bootloader's header points outside the file");
    return -1;
  }
  if (h.data_size > TINYNV_FW_BOOTBIN_BOUND) {
    tinynv_fail("the riscv bootloader is %u bytes, past the %llu MB the firmware reservation was sized for "
                "(fw_layout.h)", h.data_size, (unsigned long long)(TINYNV_FW_BOOTBIN_BOUND >> 20));
    return -1;
  }
  memcpy(desc, b + h.header_offset, sizeof(*desc));
  *data = b + h.data_offset;
  *data_len = h.data_size;
  return 0;
}


static int init_wpr_meta(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  if (init_gsp_image(g)) return -1;
  if (init_boot_binary_image(g)) return -1;

  tinynv_wpr_meta_t m;
  memset(&m, 0, sizeof(m));
  m.magic = TINYNV_GSP_FW_WPR_META_MAGIC;
  m.revision = TINYNV_GSP_FW_WPR_META_REVISION;
  m.sysmemAddrOfRadix3Elf = gsp->radix3.addrs[0];
  m.sizeOfRadix3Elf = gsp->gsp_image_size;
  m.sysmemAddrOfBootloader = gsp->bootloader.addrs[0];
  m.sizeOfBootloader = gsp->bootloader_size;
  m.sysmemAddrOfSignature = gsp->signature.addrs[0];
  m.sizeOfSignature = 0x1000;
  m.bootloaderCodeOffset = gsp->bl_desc.monitorCodeOffset;
  m.bootloaderDataOffset = gsp->bl_desc.monitorDataOffset;
  m.bootloaderManifestOffset = gsp->bl_desc.manifestOffset;

  if (g->dev.fmc_boot) {


    m.vgaWorkspaceSize = TINYNV_FW_VGA_WORKSPACE;
    m.pmuReservedSize = TINYNV_FW_PMU_RESERVED;
    m.nonWprHeapSize = TINYNV_FW_NONWPR_HEAP;
    m.gspFwHeapSize = TINYNV_FW_HEAP_SIZE;
    m.frtsSize = TINYNV_FW_FRTS_SIZE;
  } else {


    uint64_t vga_sz = 0x100000, vga_off = g->dev.vram_size - vga_sz;
    uint64_t frts_sz = 0x100000, frts_off = vga_off - frts_sz;
    uint64_t boot_off = frts_off - gsp->bootloader_size;
    uint64_t gsp_off = round_down(boot_off - gsp->gsp_image_size, 0x10000);
    uint64_t heap_sz = 0x8100000, heap_off = round_down(gsp_off - heap_sz, 0x100000);
    uint64_t wpr_start = round_down(heap_off - PAGE, 0x100000);
    uint64_t non_wpr_sz = 0x100000, non_wpr_off = round_down(wpr_start - non_wpr_sz, 0x100000);

    m.vgaWorkspaceSize = vga_sz;
    m.vgaWorkspaceOffset = vga_off;
    m.gspFwWprEnd = vga_off;
    m.frtsSize = frts_sz;
    m.frtsOffset = frts_off;
    m.bootBinOffset = boot_off;
    m.gspFwOffset = gsp_off;
    m.gspFwHeapSize = heap_sz;
    m.gspFwHeapOffset = heap_off;
    m.gspFwWprStart = wpr_start;
    m.nonWprHeapSize = non_wpr_sz;
    m.nonWprHeapOffset = non_wpr_off;
    m.gspFwRsvdStart = non_wpr_off;
    m.fbSize = g->dev.vram_size;


    if (g->flcn.frts_offset != m.frtsOffset)
      return tinynv_fail("fwsec was told to place the protected region at %#llx but the metadata says %#llx",
                         (unsigned long long)g->flcn.frts_offset, (unsigned long long)m.frtsOffset);
  }

  if (tinynv_alloc_boot_mem(&g->mm, sizeof(m), &m, -1, &gsp->wpr_meta)) return -1;
  gsp->wpr_meta_sysmem = gsp->wpr_meta.addrs[0];
  return 0;
}


static uint64_t bdf_as_int(const char *name) {
  unsigned dom, bus, dev, fn;
  if (!name || sscanf(name, "%4x:%2x:%2x.%1x", &dom, &bus, &dev, &fn) != 4) return 0;
  return ((uint64_t)bus << 8) | ((uint64_t)dev << 3) | fn;
}


static int rpc_set_gsp_system_info(tinynv_gpu_t *g) {
  icd_dev_t *pci = g->dev.pci;
  tinynv_gsp_system_info_t info;
  memset(&info, 0, sizeof(info));
  if (tinynv_bar_info(pci, 0, &info.gpuPhysAddr, NULL) || tinynv_bar_info(pci, 1, &info.gpuPhysFbAddr, NULL) ||
      tinynv_bar_info(pci, 3, &info.gpuPhysInstAddr, NULL))
    return -1;

  info.pciConfigMirrorBase = g->dev.fmc_boot ? 0x92000 : 0x88000;
  info.pciConfigMirrorSize = 0x1000;
  info.nvDomainBusDeviceFunc = bdf_as_int(pci->name);
  info.bIsPassthru = 1;

  uint32_t did, sdid, rev;
  int rc = icd_cfg_rd(pci, 0x00, 4, &did);
  if (rc == ICD_OK) rc = icd_cfg_rd(pci, 0x2c, 4, &sdid);
  if (rc == ICD_OK) rc = icd_cfg_rd(pci, 0x08, 1, &rev);
  if (rc != ICD_OK) return tinynv_fail_xport(pci, rc, "reading the ids gsp-rm is told");
  info.PCIDeviceID = did;
  info.PCISubDeviceID = sdid;
  info.PCIRevisionID = rev;
  info.maxUserVa = 0x7ffffffff000ull;
  return rpc_send(g, TINYNV_MSG_FUNCTION_GSP_SET_SYSTEM_INFO, &info, sizeof(info));
}


static int rpc_set_registry_table(tinynv_gpu_t *g) {
  static const struct { const char *name; uint32_t value; } TABLE[] = {
    {"RMForcePcieConfigSave", 1},
    {"RMSecBusResetEnable", 1},
  };


  size_t n = sizeof(TABLE) / sizeof(*TABLE), first = 0;
  const char *pick = getenv("TINYNV_REGISTRY");
  if (pick && !strcmp(pick, "none")) n = 0;
  else if (pick && !strcmp(pick, "nosave")) { first = 1; n = 1; }
  else if (pick && !strcmp(pick, "nosbr")) n = 1;
  if (pick) fprintf(stderr, "tinynv: registry table: TINYNV_REGISTRY=%s, %zu of 2 entries sent\n", pick, n);


  struct { const char *name; uint32_t value; } extra = {NULL, 0};


  const char *ls = getenv("TINYNV_PCIE_LINK_SPEED");
  if (!ls && nv_live(g->dev.pci) && !g->dev.fmc_boot) ls = "auto";
  if (ls && !strcmp(ls, "auto")) {
    unsigned lgen = 0, lw = 0;
    tinynv_dev_link(&g->dev, &lgen, &lw);


    (void)lgen; (void)lw;
    ls = "gen3";
  }
  if (ls && *ls && strcmp(ls, "off") && nv_live(g->dev.pci)) {
    uint32_t v = 1u << 31;
    int gen = !strncmp(ls, "gen", 3) ? atoi(ls + 3) : 0;
    if (gen >= 1 && gen < 2) v |= 2u << 0;
    if (gen >= 1 && gen < 3) v |= 2u << 2;
    if (gen >= 1 && gen < 4) v |= 2u << 4;
    if (gen >= 1 && gen < 5) v |= 2u << 6;
    extra.name = "RMPcieLinkSpeed"; extra.value = v;
    fprintf(stderr, "tinynv: registry table: RMPcieLinkSpeed=%#x (%s, locked at load)\n", v, ls);
  }
  size_t n_extra = extra.name ? 1 : 0;
  size_t hdr_size = sizeof(tinynv_registry_table_t), entries_size = sizeof(tinynv_registry_entry_t) * (n + n_extra), names_size = 0;
  for (size_t i = 0; i < n; i++) names_size += strlen(TABLE[first + i].name) + 1;
  if (n_extra) names_size += strlen(extra.name) + 1;

  size_t total = hdr_size + entries_size + names_size;
  uint8_t *buf = calloc(1, total);
  if (!buf) return tinynv_fail("out of memory for the registry table");
  tinynv_registry_table_t *h = (tinynv_registry_table_t *)buf;
  h->size = (uint32_t)total;
  h->numEntries = (uint32_t)(n + n_extra);
  tinynv_registry_entry_t *e = (tinynv_registry_entry_t *)(buf + hdr_size);
  size_t at = 0;
  for (size_t i = 0; i < n; i++) {
    size_t len = strlen(TABLE[first + i].name) + 1;
    e[i].nameOffset = (uint32_t)(hdr_size + entries_size + at);
    e[i].type = TINYNV_REGISTRY_TYPE_DWORD;
    e[i].data = TABLE[first + i].value;
    e[i].length = 4;
    memcpy(buf + hdr_size + entries_size + at, TABLE[first + i].name, len);
    at += len;
  }
  if (n_extra) {
    size_t len = strlen(extra.name) + 1;
    e[n].nameOffset = (uint32_t)(hdr_size + entries_size + at);
    e[n].type = TINYNV_REGISTRY_TYPE_DWORD;
    e[n].data = extra.value;
    e[n].length = 4;
    memcpy(buf + hdr_size + entries_size + at, extra.name, len);
    at += len;
  }
  int rc = rpc_send(g, TINYNV_MSG_FUNCTION_SET_REGISTRY, buf, total);
  free(buf);
  return rc;
}

int tinynv_gsp_init_hw(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;


  if (rpcq_attach(g, &gsp->stat_q, gsp->cmd_q_off + gsp->queue_size, "status")) return -1;


  tinynv_gspq_io_t io;
  char why[192] = "";
  if (gsp_qio(gsp, &io)) return -1;
  if (gsp->cmd_q.base != gsp->cmd_q_off ||
      tinynv_gspq_check_header(&gsp->cmd_q.tx, gsp->cmd_q.base, gsp->queue_size, io.span, why, sizeof why))
    return gspq_corrupt(g, "command", *why ? why : "it is not where init_rm_args put it");
  gsp->cmd_q.entries = gsp->cmd_q.base + gsp->cmd_q.tx.entryOff;
  gsp->stat_q.rx_off = gsp->cmd_q.base + gsp->cmd_q.tx.rxHdrOff;
  gsp->cmd_q.rx_off = gsp->stat_q.base + gsp->stat_q.tx.rxHdrOff;


  double init_timeout = 60.0;
  const char *t = getenv("TINYNV_INIT_TIMEOUT");

  if (t && isfinite(atof(t)) && atof(t) > 0) init_timeout = atof(t) < 600.0 ? atof(t) : 600.0;
  if (nv_live(g->dev.pci)) {

    const tinynv_bootmem_t *m[] = {&gsp->queues, &gsp->logbuf, &gsp->rm_args, &gsp->libos_args};
    const char *n[] = {"queues", "logs", "rm args", "libos args"};
    fprintf(stderr, "tinynv: host buffers gsp-rm writes:");
    for (int i = 0; i < 4; i++) {
      size_t split = 0;
      for (size_t k = 1; k < m[i]->naddrs; k++) split += m[i]->addrs[k] != m[i]->addrs[k - 1] + 0x1000;
      fprintf(stderr, " %s %#llx+%#zx%s", n[i], m[i]->naddrs ? (unsigned long long)m[i]->addrs[0] : 0ull,
              m[i]->naddrs * (size_t)0x1000, split ? " (NOT contiguous)" : "");
    }
    fprintf(stderr, "\n");
  }
  if (rpc_wait(g, TINYNV_MSG_EVENT_GSP_INIT_DONE, init_timeout, "its start-up notice", NULL, NULL)) return -1;
  if (gsp->err_state) return tinynv_fail("gsp-rm started but reported an error on the way up");


  if (nv_live(g->dev.pci) && tinynv_dev_restore_decode(&g->dev) < 0) return -1;


  tinynv_wr32(&g->dev, NV_PBUS_BAR1_BLOCK, 0);
  if (g->dev.fmc_boot) tinynv_wr32(&g->dev, NV_VIRTUAL_FUNCTION_PRIV_FUNC_BAR1_BLOCK_LOW_ADDR, 0);
  gsp->up = 1;
  return 0;
}


int tinynv_gsp_unload(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  if (!gsp->up) return 0;
  double t0 = tinynv_now_s();
  tinynv_unloading_guest_driver_t u = {.bInPMTransition = 0, .bGc6Entering = 0, .newLevel = 1u << 6};
  if (rpc_call(g, TINYNV_MSG_FUNCTION_UNLOADING_GUEST_DRIVER, &u, sizeof u, NULL, 0, "the unload notice")) return -1;


  double deadline = tinynv_now_s() + 10.0;
  uint32_t mbx;
  for (;;) {
    int seen = 0;
    if (rpc_drain(g, 0xffffffffu, &seen, NULL, NULL, tinynv_now_s() + 10.0)) return -1;
    mbx = tinynv_rd32(&g->dev, NV_PGSP_FALCON_MAILBOX0);
    if (mbx == 0x80000000u) break;
    if (nv_dead(g->dev.pci)) return tinynv_fail_xport(g->dev.pci, ICD_ELOST, "waiting for gsp-rm to halt");
    if (tinynv_now_s() > deadline)
      return tinynv_fail("gsp-rm acknowledged the unload notice but did not halt in 10 s (gsp mailbox %#x)", mbx);
  }
  gsp->up = 0;
  fprintf(stderr, "tinynv: gsp-rm acknowledged the unload notice and halted, %.2f s\n", tinynv_now_s() - t0);
  return 0;
}

int tinynv_gsp_init_sw(tinynv_gpu_t *g) {
  g->gsp.gpu = g;
  if (init_rm_args(g)) return -1;
  if (init_libos_args(g)) return -1;
  if (init_wpr_meta(g)) return -1;

  if (rpc_set_gsp_system_info(g)) return -1;
  return rpc_set_registry_table(g);
}

void tinynv_gsp_fini(tinynv_gpu_t *g) {
  tinynv_gsp_t *gsp = &g->gsp;
  tinynv_bootmem_t *all[] = {&gsp->queues, &gsp->rm_args, &gsp->logbuf, &gsp->libos_args,
                             &gsp->radix3, &gsp->signature, &gsp->bootloader, &gsp->wpr_meta};
  for (size_t i = 0; i < sizeof(all) / sizeof(*all); i++) if (all[i]->size) tinynv_free_boot_mem(&g->mm, all[i]);
  tinynv_fw_free(&gsp->gsp_fw);
  tinynv_fw_free(&gsp->bl_fw);
}
