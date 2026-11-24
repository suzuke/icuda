// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.


#include "exec_internal.h"

const char *const exi_prof_name[8] = {"a launch, all of it", "a flush, all of it",
                                         "  of which pushing the shadow across",
                                         "  of which submitting (ring, pointer, doorbell)",
                                         "  of which asking about faults",
                                         "  of which announcing (the fence read, the doorbells)",
                                         "waiting at a synchronisation, every call",
                                         "  of which actually stood still for the engine"};


int32_t exi_kprof_row(tinynv_exec_t *ex, const tinynv_kernel_desc_t *k) {
  uint64_t h = (uint64_t)(uintptr_t)k * 11400714819323198485ull;
  for (uint32_t i = (uint32_t)(h >> 40) % TINYNV_KPROF_INDEX;; i = (i + 1) % TINYNV_KPROF_INDEX) {
    int32_t r = ex->kindex[i];
    if (r < 0) {
      if (ex->nkrow >= TINYNV_KPROF_ROWS) return -1;
      r = ex->nkrow++;
      ex->krow[r].key = k;
      tinynv_kernel_short_name(k->name ? k->name : "?", ex->krow[r].name, sizeof(ex->krow[r].name));
      ex->kindex[i] = r;
      return r;
    }
    if (ex->krow[r].key == k) return r;
  }
}


void exi_kprof_harvest(tinynv_exec_t *ex, uint64_t reached, int window_end) {
  int final = window_end == 2, took = 0;
  int counted = ex->kwindows >= (uint64_t)ex->kprof_skip;
  while (ex->kharvest != ex->kwrite) {
    tinynv_kprof_slot_t *s = &ex->kslot[ex->kharvest];
    if (s->at > reached || (s->at == reached && s->tail && !final)) break;
    uint64_t rep[2] = {0, 0};
    nv_rd_block(&ex->kring.dma.view, (uint64_t)ex->kharvest * 16, rep, sizeof(rep));
    ex->kharvest = (ex->kharvest + 1) % TINYNV_KPROF_SLOTS;
    took++;


    if (rep[0] != s->at || !rep[1]) { ex->kmissing++; ex->kprev_valid = 0; continue; }
    if (ex->kprev_valid && !s->broken) {
      if (rep[1] <= ex->kprev_clock) ex->kbackwards++;
      else if (counted) {
        uint64_t dt = rep[1] - ex->kprev_clock;
        if (dt >= 100000000ull) ex->kskipped++;
        else if (s->boundary) { ex->kboundary_ns += dt; ex->kboundary_n++; }
        else {
          ex->kattr_ns += dt; ex->kattr_n++;
          if (s->first) { ex->kfirst_n++; ex->kfirst_ns += dt; }
          if (dt >= TINYNV_KPROF_LONG_NS) {
            ex->klong_n[s->first ? 1 : 0]++;
            ex->klong_ns[s->first ? 1 : 0] += dt;

            int t = TINYNV_KPROF_TOP - 1;
            if (dt > ex->ktop[t].ns) {
              for (; t > 0 && dt > ex->ktop[t - 1].ns; t--) ex->ktop[t] = ex->ktop[t - 1];
              ex->ktop[t].ns = dt; ex->ktop[t].row = s->row; ex->ktop[t].first = s->first;
            }
          }
          if (s->row >= 0) {
            tinynv_kprof_row_t *r = &ex->krow[s->row];
            r->n++; r->ns += dt;
            if (dt > r->max_ns) r->max_ns = dt;
          } else { ex->kunnamed_ns += dt; ex->kunnamed_n++; }
        }
      }
    } else if (ex->kprev_valid) ex->kskipped++;
    if (counted) ex->kstamped++;
    ex->kprev_clock = rep[1];
    ex->kprev_valid = 1;
  }
  if (window_end == 1 && took) ex->kwindows++;
}

static int kprof_cmp(const void *a, const void *b) {
  const tinynv_kprof_row_t *x = a, *y = b;
  return x->ns < y->ns ? 1 : x->ns > y->ns ? -1 : 0;
}


void exi_kprof_report(tinynv_exec_t *ex) {
  uint64_t W = ex->kwindows > (uint64_t)ex->kprof_skip ? ex->kwindows - (uint64_t)ex->kprof_skip : 0;
  fprintf(stderr, "libtinynv: kernel profile from the engine's clock: %llu windows counted (%llu seen, the first %d not "
                  "counted; a window is a host wait that retired work, one a token on a decode)\n",
          (unsigned long long)W, (unsigned long long)ex->kwindows, ex->kprof_skip);
  if (ex->kmissing || ex->klost || ex->kskipped || ex->kbackwards || ex->kunnamed_n)
    fprintf(stderr, "libtinynv:   %llu stamps missing (slot not written or from another lap), %llu launches unstamped (ring "
                    "full), %llu intervals refused, %llu clocks backwards, %llu intervals of kernels past the %d rows\n",
            (unsigned long long)ex->kmissing, (unsigned long long)ex->klost, (unsigned long long)ex->kskipped,
            (unsigned long long)ex->kbackwards, (unsigned long long)ex->kunnamed_n, TINYNV_KPROF_ROWS);
  if (!W || !ex->kattr_n) {
    fprintf(stderr, "libtinynv:   nothing counted: the run ended inside the windows not counted, or no stamp was read back\n");
    return;
  }
  double w = (double)W;
  fprintf(stderr, "libtinynv:   per window: %.1f launches stamped; %.1f us in kernels over %.1f intervals, each a kernel's own "
                  "time plus the dispatch gap\n"
                  "libtinynv:   before it (%.1f of them a chain's first, carrying the chain seam as well); %.1f us at the "
                  "boundary (engine idle, host\n"
                  "libtinynv:   turnaround and the first kernel; %.2f boundaries a window)\n",
          (double)ex->kstamped / w, (double)ex->kattr_ns / 1e3 / w, (double)ex->kattr_n / w, (double)ex->kfirst_n / w,
          (double)ex->kboundary_ns / 1e3 / w, (double)ex->kboundary_n / w);
  fprintf(stderr, "libtinynv:   the chain's first intervals total %.1f us a window (the seam: the engine waiting for the host's next "
                  "chain, plus that kernel);\n"
                  "libtinynv:   intervals of %llu us and more inside a token: %.2f a window totalling %.1f us at a chain's first launch, "
                  "%.2f totalling %.1f us inside a chain\n",
          (double)ex->kfirst_ns / 1e3 / w, (unsigned long long)(TINYNV_KPROF_LONG_NS / 1000), (double)ex->klong_n[1] / w,
          (double)ex->klong_ns[1] / 1e3 / w, (double)ex->klong_n[0] / w, (double)ex->klong_ns[0] / 1e3 / w);
  for (int t = 0; t < TINYNV_KPROF_TOP && ex->ktop[t].ns; t++)
    fprintf(stderr, "libtinynv:   %s%8.1f us  %s%s\n", t ? "                " : "the longest:    ", (double)ex->ktop[t].ns / 1e3,
            ex->ktop[t].row >= 0 ? ex->krow[ex->ktop[t].row].name : "(unnamed)", ex->ktop[t].first ? "  (a chain's first)" : "");
  int n = ex->nkrow;
  tinynv_kprof_row_t *rows = malloc((size_t)(n ? n : 1) * sizeof(*rows));
  if (!rows) return;
  memcpy(rows, ex->krow, (size_t)n * sizeof(*rows));
  qsort(rows, (size_t)n, sizeof(*rows), kprof_cmp);
  double total = (double)ex->kattr_ns;
  fprintf(stderr, "libtinynv:   %6s %10s %9s %9s %9s  %s\n", "share", "us/window", "n/window", "mean us", "max us",
          "kernel, by instantiation (top 40)");
  uint64_t rest_ns = 0, rest_n = 0; int rest = 0;
  for (int i = 0; i < n; i++) {
    if (!rows[i].n) continue;
    if (i < 40)
      fprintf(stderr, "libtinynv:   %5.1f%% %10.1f %9.2f %9.2f %9.1f  %s\n", 100.0 * (double)rows[i].ns / total,
              (double)rows[i].ns / 1e3 / w, (double)rows[i].n / w, (double)rows[i].ns / 1e3 / (double)rows[i].n,
              (double)rows[i].max_ns / 1e3, rows[i].name);
    else { rest_ns += rows[i].ns; rest_n += rows[i].n; rest++; }
  }
  if (rest)
    fprintf(stderr, "libtinynv:   %5.1f%% %10.1f %9.2f %9s %9s  the other %d instantiations\n", 100.0 * (double)rest_ns / total,
            (double)rest_ns / 1e3 / w, (double)rest_n / w, "", "", rest);

  int nb = 0;
  for (int i = 0; i < n; i++) {
    if (!ex->krow[i].n) continue;
    char base[112];
    snprintf(base, sizeof(base), "%s", ex->krow[i].name);
    char *lt = strchr(base, '<');
    if (lt) *lt = 0;
    int j;
    for (j = 0; j < nb; j++) if (!strcmp(rows[j].name, base)) break;
    if (j == nb) { memset(&rows[nb], 0, sizeof(rows[nb])); snprintf(rows[nb].name, sizeof(rows[nb].name), "%s", base); nb++; }
    rows[j].n += ex->krow[i].n; rows[j].ns += ex->krow[i].ns;
    if (ex->krow[i].max_ns > rows[j].max_ns) rows[j].max_ns = ex->krow[i].max_ns;
  }
  qsort(rows, (size_t)nb, sizeof(*rows), kprof_cmp);
  fprintf(stderr, "libtinynv:   %6s %10s %9s %9s %9s  %s\n", "share", "us/window", "n/window", "mean us", "max us",
          "kernel, instantiations merged");
  for (int i = 0; i < nb && i < 32; i++)
    fprintf(stderr, "libtinynv:   %5.1f%% %10.1f %9.2f %9.2f %9.1f  %s\n", 100.0 * (double)rows[i].ns / total,
            (double)rows[i].ns / 1e3 / w, (double)rows[i].n / w, (double)rows[i].ns / 1e3 / (double)rows[i].n,
            (double)rows[i].max_ns / 1e3, rows[i].name);
  free(rows);
}


uint64_t exi_qmd_sum(const uint8_t *b) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < TINYNV_QMD_BYTES; i++) { h ^= b[i]; h *= 1099511628211ull; }
  return h;
}


static int rd_desc_region(tinynv_exec_t *ex, const tinynv_exec_region_t *rg, uint64_t off, uint8_t *dst, uint64_t n,
                          uint64_t *outside) {
  uint64_t win = ex->g->dev.vram.size;
  for (int pass = 0; pass < 2; pass++) {
    uint64_t base = 0, o = off, left = n;
    uint8_t *d = dst;
    for (int i = 0; i < rg->mem.nranges && left; i++) {
      uint64_t sz = rg->mem.ranges[i].size;
      if (o < base + sz) {
        uint64_t take = base + sz - o < left ? base + sz - o : left;
        uint64_t pa = rg->mem.ranges[i].paddr + (o - base);
        if (pass == 0 && (pa > win || take > win - pa)) { *outside = pa; return -1; }
        if (pass == 1) nv_rd_block(&ex->g->dev.vram, pa, d, (size_t)take);
        d += take; o += take; left -= take;
      }
      base += sz;
    }
  }
  return 0;
}

void exi_postmortem_desc(tinynv_exec_t *ex, uint64_t head_off) {
  if (ex->g->gsp.fault_have) tinynv_va_ledger_describe(ex->g->gsp.fault_va);
  tinynv_exec_region_t *rg = &ex->region[AR_DESC];
  if (!ex->arena_vram || !rg->shadow || !rg->mem.ranges) return;
  const char *e = getenv("TINYNV_POSTMORTEM_KB");
  uint64_t cap = (uint64_t)(e && *e ? atoi(e) : 1024) << 10;

  uint64_t lo = head_off & ~3ull;
  if (lo >= rg->size) lo = 0;
  if (cap > rg->size - lo) cap = rg->size - lo;
  if (!cap) return;
  uint8_t *vr = malloc((size_t)cap);
  if (!vr) return;
  double t0 = exi_now();
  uint64_t outside = 0;
  int unreadable = rd_desc_region(ex, rg, lo, vr, cap, &outside) != 0;
  double dt = exi_now() - t0;
  if (unreadable) {
    fprintf(stderr, "tinynv: POST-MORTEM: the descriptor region at physical %#llx lies outside the processor's %llu MB window "
            "onto video memory, so it cannot be read back from here and the shadow is scanned instead (what the driver "
            "built and sent, not what the engine read)\n", (unsigned long long)outside,
            (unsigned long long)(ex->g->dev.vram.size >> 20));
    memcpy(vr, rg->shadow + lo, (size_t)cap);
  }


  int vram_dead = !unreadable && ((const uint32_t *)vr)[0] == 0xffffffffu && ((const uint32_t *)vr)[cap / 8] == 0xffffffffu &&
                  ((const uint32_t *)vr)[cap / 4 - 1] == 0xffffffffu;
  if (vram_dead) {
    fprintf(stderr, "tinynv: POST-MORTEM: the read-back from video memory returned all ones (the card is not answering), "
            "so the shadow is scanned instead\n");
    memcpy(vr, rg->shadow + lo, (size_t)cap);
  }
  const uint32_t *V = (const uint32_t *)vr, *S = (const uint32_t *)(rg->shadow + lo);
  const uint32_t *L = rg->last_delivered ? (const uint32_t *)(rg->last_delivered + lo) : NULL;
  uint64_t dlo = rg->dirty_lo, dhi = rg->dirty_hi;
  unsigned n_vs = 0, n_vl = 0, n_sl = 0, shown = 0;
  fprintf(stderr, "tinynv: POST-MORTEM: descriptor region %#llx..%#llx (from the head of the oldest unfinished compute "
          "batch) read back from video memory in %.2f s (span being built, %#llx..%#llx, skipped)\n",
          (unsigned long long)lo, (unsigned long long)(lo + cap), dt, (unsigned long long)dlo, (unsigned long long)dhi);
  for (uint64_t i = 0; i < cap / 4; i++) {
    uint64_t off = lo + i * 4;
    if (off >= dlo && off < dhi) continue;
    int vs = V[i] != S[i], vl = L && V[i] != L[i], sl = L && S[i] != L[i];
    n_vs += vs; n_vl += vl; n_sl += sl;
    if ((vs || vl) && shown < 12) {
      fprintf(stderr, "tinynv:   +%#08llx  vram %#010x  shadow %#010x  last_delivered %#010x\n",
              (unsigned long long)off, V[i], S[i], L ? L[i] : 0u);
      shown++;
    }
  }
  fprintf(stderr, "tinynv:   dwords differing: vram!=shadow %u, vram!=last_delivered %u, shadow!=last_delivered %u\n",
          n_vs, n_vl, n_sl);
  if (ex->g->gsp.fault_have) {
    uint64_t fva = ex->g->gsp.fault_va;
    unsigned hits = 0;

    for (uint64_t off = 0; off + 8 <= cap && hits < 24; off += 4) {
      uint64_t v;
      memcpy(&v, vr + off, 8);
      if (v >= 0x1000000000ull && v + 0x200000 >= fva && v <= fva + 0x200000) {
        fprintf(stderr, "tinynv:   descriptor +%#llx (%+lld from the chain head) holds %#llx, %+lld bytes from the faulting address %#llx\n",
                (unsigned long long)(lo + off), (long long)(lo + off) - (long long)head_off, (unsigned long long)v,
                (long long)(v - fva), (unsigned long long)fva);


        char tg[56];
        for (uint64_t o2 = off > 1024 ? off - 1024 : 0; o2 + 8 <= cap && o2 < off + 1024; o2 += 4) {
          uint64_t w;
          memcpy(&w, vr + o2, 8);
          if (w >= 0x1000000000ull && tinynv_va_ledger_tag(w, tg, sizeof(tg)) && !strncmp(tg, "image ", 6)) {
            fprintf(stderr, "tinynv:     nearby descriptor value %#llx is inside %s (%+lld bytes away)\n",
                    (unsigned long long)w, tg, (long long)o2 - (long long)off);
            break;
          }
        }
        hits++;
      }
    }
    if (!hits) fprintf(stderr, "tinynv:   no 8-byte value in %llu KB of descriptors from the chain head is within 2 MB of the faulting address %#llx\n",
                       (unsigned long long)(cap >> 10), (unsigned long long)fva);
  }
  static const char *pn[] = {"none", "delta", "delta-skip", "inline", "copy"};
  uint64_t tot = ex->frec_n;
  fprintf(stderr, "tinynv: last descriptor flushes, newest first (path, span, launches, patches, upto, lap, flags: 1=delta fell back, 2=after a standstill):\n");
  for (unsigned k = 0; k < 16 && k < tot && k < 64; k++) {
    unsigned ix = (unsigned)((tot - 1 - k) % 64);
    fprintf(stderr, "tinynv:   #%llu %-10s %#llx..%#llx  n=%u patches=%u upto=%llu lap=%llu flags=%u\n",
            (unsigned long long)ex->frec[ix].seq, pn[ex->frec[ix].path < 5 ? ex->frec[ix].path : 0],
            (unsigned long long)ex->frec[ix].lo, (unsigned long long)ex->frec[ix].hi, ex->frec[ix].n, ex->frec[ix].ns,
            (unsigned long long)ex->frec[ix].upto, (unsigned long long)ex->frec[ix].wraps, ex->frec[ix].flags);
  }
  free(vr);
}


int tinynv_exec_inline_upload_mode(const char *e) { return !e || !*e || *e != '0'; }


unsigned tinynv_exec_pend_entries(const char *e) {
  if (!e || !*e) return 16;
  int n = atoi(e);
  if (n < 1) n = 1;
  if (n > TINYNV_INLINE_PEND_CAP_N) n = TINYNV_INLINE_PEND_CAP_N;
  return (unsigned)n;
}


uint32_t tinynv_exec_delta_gap(const char *e) {
  if (!e || !*e) return 32;
  long n = atol(e);
  if (n < 0) n = 0;
  if (n > 65536) n = 65536;
  return (uint32_t)n & ~3u;
}


uint32_t tinynv_exec_delta_aggregate(const char *e) {
  if (!e || !*e) return 128u * 1024u;
  long kb = atol(e);
  if (kb <= 0) return 128u * 1024u;
  if (kb > 256) kb = 256;
  return (uint32_t)kb * 1024u;
}


unsigned tinynv_exec_short_chain(const char *e) {
  if (!e || !*e) return 0;
  int n = atoi(e);
  if (n < 0) n = 0;
  if (n > TINYNV_EXEC_CHAIN_MAX) n = TINYNV_EXEC_CHAIN_MAX;
  return (unsigned)n;
}


int tinynv_exec_kernel_profile(const char *e) { return e && *e && *e != '0'; }


int tinynv_exec_ring_async(const char *e) { return e && *e && *e != '0'; }


int tinynv_exec_dtod_via_compute(const char *e) { return !e || !*e || *e != '0'; }


int tinynv_exec_graph_resident(const char *e) { return e && *e && *e != '0'; }
int tinynv_exec_keepalive(const char *e) { return e && *e && *e != '0'; }
unsigned tinynv_exec_keepalive_us(const char *e) {
  if (!e || !*e) return 2000;
  long n = atol(e);
  if (n < 50) return 2000;
  if (n > 20000) n = 20000;
  return (unsigned)n;
}

unsigned tinynv_exec_keepalive_min_kb(const char *e) {
  if (!e || !*e) return 64;
  long n = atol(e);
  if (n < 0) return 64;
  if (n > 1048576) n = 1048576;
  return (unsigned)n;
}

int tinynv_exec_keepalive_arm(tinynv_exec_t *ex, uint64_t *flag_va) {
  if (!ex->ka_flag.size) return tinynv_fail("the keep-alive flag was never allocated (TINYNV_KEEPALIVE is off)");
  uint32_t zero = 0;
  nv_wr_block(&ex->ka_flag.dma.view, 0, &zero, sizeof(zero));
  ex->ka_pending = 1;
  ex->ka_launched++;
  ex->launches_since_ka = 0;
  *flag_va = ex->ka_flag.va;
  return 0;
}

void tinynv_exec_keepalive_release(tinynv_exec_t *ex, int by_wait) {
  if (!ex->ka_pending) return;
  uint32_t one = 1;
  nv_wr_block(&ex->ka_flag.dma.view, 0, &one, sizeof(one));
  ex->ka_pending = 0;
  if (by_wait) ex->ka_released_wait++; else ex->ka_released_chain++;
}


int tinynv_exec_kernel_profile_skip(const char *e) {
  if (!e || !*e) return 4;
  long n = atol(e);
  return n < 0 ? 4 : n > 100000 ? 100000 : (int)n;
}


const char *tinynv_kernel_short_name(const char *m, char *out, size_t cap) {
  size_t o = 0;
  if (!cap) return out;
#define PUT(c) do { if (o + 1 < cap) out[o++] = (c); } while (0)
#define PUTS(s, n) do { for (size_t i_ = 0; i_ < (n); i_++) PUT((s)[i_]); } while (0)
  if (!m || m[0] != '_' || m[1] != 'Z') { snprintf(out, cap, "%s", m ? m : "?"); return out; }
  const char *p = m + 2;
  int nested = *p == 'N';
  if (nested) p++;
  int parts = 0;
  while (*p >= '0' && *p <= '9') {
    char *end;
    size_t n = strtoul(p, &end, 10);
    p = end;
    if (strlen(p) < n) { PUTS("...", 3); goto done; }
    if (parts++) PUTS("::", 2);
    PUTS(p, n);
    p += n;
    if (!nested) break;
  }
  if (nested && *p == 'E') p++;
  if (*p == 'I') {
    p++;
    PUT('<');
    char last_enum[48] = "";
    int args = 0;
    while (*p && *p != 'E') {
      if (args++) PUTS(", ", 2);
      if (*p != 'L') { PUTS("...", 3); break; }
      p++;
      char en[48] = "";
      int is_bool = 0;
      if (*p >= '0' && *p <= '9') {
        char *end;
        size_t n = strtoul(p, &end, 10);
        p = end;
        if (strlen(p) < n || n >= sizeof(en)) { PUTS("...", 3); break; }
        memcpy(en, p, n);
        en[n] = 0;
        p += n;
        memcpy(last_enum, en, sizeof(en));
      } else if (*p == 'S') {
        while (*p && *p != '_') p++;
        if (*p == '_') p++;
        memcpy(en, last_enum, sizeof(en));
      } else if (*p == 'b') { is_bool = 1; p++; }
      else if (*p && strchr("ijlmxyst", *p)) p++;
      else { PUTS("...", 3); break; }
      const char *v = p;
      if (*p == 'n') p++;
      while (*p >= '0' && *p <= '9') p++;
      if (*p != 'E') { PUTS("...", 3); break; }
      if (en[0]) { PUT('('); PUTS(en, strlen(en)); PUT(')'); }
      if (is_bool) { const char *b = v[0] == '1' ? "true" : "false"; PUTS(b, strlen(b)); }
      else {
        if (*v == 'n') { PUT('-'); v++; }
        PUTS(v, (size_t)(p - v));
      }
      p++;
    }
    PUT('>');
  }
done:
  out[o < cap ? o : cap - 1] = 0;
  return out;
#undef PUT
#undef PUTS
}


int tinynv_exec_delta_delivery(const char *e) { return e && *e && *e != '0'; }


uint32_t tinynv_exec_inline_max(const char *e) {
  if (!e || !*e) return TINYNV_INLINE_MAX;
  long n = atol(e);
  if (n < 4) return TINYNV_INLINE_MAX;
  if (n > TINYNV_INLINE_MAX) n = TINYNV_INLINE_MAX;
  return (uint32_t)n & ~3u;
}


int tinynv_exec_qmd_membar(const char *e) {
  if (!e || !*e) return TINYNV_QMD_MEMBAR_NONE;
  if (!strcmp(e, "sys")) return TINYNV_QMD_MEMBAR_SYS;
  if (!strcmp(e, "gpu")) return TINYNV_QMD_MEMBAR_GPU;
  return TINYNV_QMD_MEMBAR_NONE;
}
int tinynv_exec_qmd_invalidate(const char *e) {
  if (!e || !*e) return TINYNV_QMD_INVALIDATE_ALL;
  if (!strcmp(e, "cb0")) return TINYNV_QMD_INVALIDATE_CB0;
  if (!strcmp(e, "none")) return TINYNV_QMD_INVALIDATE_NONE;
  return TINYNV_QMD_INVALIDATE_ALL;
}
int tinynv_exec_delta_rewind(int delivery, const char *e) { return delivery && (!e || !*e || *e != '0'); }


int tinynv_exec_download_sync_first(const char *e) { return e && *e && *e != '0'; }

int tinynv_exec_chain_depth(const char *e) {
  if (!e || !*e) return TINYNV_EXEC_CHAIN_DEFAULT;
  int n = atoi(e);
  if (n < 1) n = 1;
  if (n > TINYNV_EXEC_CHAIN_MAX) n = TINYNV_EXEC_CHAIN_MAX;
  return n;
}


int tinynv_exec_arena_dma(const char *e, int arena_vram, const char **why) {
  int on = !(e && *e && *e == '0');
  if (!on) { if (why) *why = "TINYNV_ARENA_DMA=0 was asked for"; return 0; }
  if (!arena_vram) { if (why) *why = "the arena is in host memory, so there is nothing to deliver"; return 0; }
  if (why) *why = (e && *e) ? "TINYNV_ARENA_DMA was asked for" : "the default";
  return 1;
}


int tinynv_exec_sync_mode(const char *async, const char *sync, const char **why) {
  int on_async = async && *async, on_sync = sync && *sync;
  int ask_sync  = (on_sync && *sync != '0') || (on_async && *async == '0');
  int ask_async = (on_async && *async != '0') || (on_sync && *sync == '0');
  if (ask_sync && ask_async) {
    *why = "TINYNV_SYNC and TINYNV_ASYNC ask for opposite things; taking the synchronous path";
    return 1;
  }
  if (ask_sync)  { *why = on_sync ? "TINYNV_SYNC was asked for" : "TINYNV_ASYNC=0 was asked for"; return 1; }
  if (ask_async) { *why = on_async ? "TINYNV_ASYNC was asked for" : "TINYNV_SYNC=0 was asked for"; return 0; }
  *why = "the default";
  return 0;
}
