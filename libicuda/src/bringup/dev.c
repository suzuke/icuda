// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/dev.c.
// Audit: docs/audit/C-bringup.md (dev.c: keep, fix H2 M2 M7 L4-L6).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// Chip bring-up: identify the GPU, put it in a known state, and work out which boot path it needs.
//
// This mirrors tinygrad's NVDev._early_ip_init and _early_mmu_init operation for operation, because the python driver is
// the oracle: run this against a recorded boot and any difference is a difference in logic. Two architectures matter:
// Ampere (GA10x) boots its falcon from the VBIOS, Blackwell (GB20x) through the FSP chain of trust, and they differ in
// MMU version too. Everything here is register access plus config space, so it works over any of the PCI backends.
#include "dev.h"
#include "tinynv_internal.h"
#include <stdlib.h>
#include "nv_regs.h"
#include "nv_structs.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define PCI_COMMAND 0x04
#define PCI_COMMAND_MEMORY 0x2
#define PCI_COMMAND_MASTER 0x4

static void sleep_ms(int ms) {
  struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

// Config space through icuda_pci.h (port): a failed read leaves all ones in *v and says so in its status; a refused or
// failed write is a failure of its caller (libicuda/docs/transport.md, "Where macuda's call sites go").
static int cfg_rd(icd_dev_t *p, uint32_t off, uint32_t size, uint32_t *v) { return icd_cfg_rd(p, off, size, v); }
// the value alone, for a line that only reports it
#define cfg_peek tinynv_cfg_peek
static int cfg_fail(icd_dev_t *p, int rc, const char *what) { return tinynv_fail_xport(p, rc, what); }

// write a config value and read it back, so the write has landed before anything depends on it. 0, or -1 with the
// reason recorded: the write was refused or the session is lost
static int cfg_write_flush(tinynv_dev_t *d, uint32_t off, uint32_t val, uint32_t size) {
  uint32_t back;
  int rc = icd_cfg_wr(d->pci, off, size, val);
  if (rc == ICD_OK) rc = cfg_rd(d->pci, off, size, &back);
  return rc == ICD_OK ? 0 : cfg_fail(d->pci, rc, "a config write (and its read-back)");
}

uint32_t tinynv_rd32(tinynv_dev_t *d, uint64_t off) { return nv_rd32(&d->mmio, off); }
void tinynv_wr32(tinynv_dev_t *d, uint64_t off, uint32_t v) { nv_wr32(&d->mmio, off, v); }
int tinynv_rd32_chk(tinynv_dev_t *d, uint64_t off, uint32_t *v, const char *what) {
  *v = tinynv_rd32(d, off);
  if (nv_dead(d->pci)) { tinynv_fail_xport(d->pci, ICD_ELOST, what); return -1; }
  return 0;
}

// poll until a register satisfies a predicate. a boot that stalls here is a hardware state problem, not a logic one,
// so the message says which register and what it read rather than just timing out.
int tinynv_wait_reg(tinynv_dev_t *d, uint64_t off, uint32_t mask, uint32_t want, int timeout_ms, const char *what) {
  double deadline = tinynv_now_s() + timeout_ms / 1000.0;
  uint32_t v;
  do {
    // audit M7: the transport is asked before the value is: a refused read's all ones matched any `want` equal to its
    // mask and the wait reported success for a register it never read
    if (tinynv_rd32_chk(d, off, &v, what)) return -1;
    if ((v & mask) == want) return 0;
  } while (tinynv_now_s() < deadline);
  return tinynv_fail("%s: register %#llx read %#x (wanted %#x under %#x) after %d ms",
                     what, (unsigned long long)off, v, want, mask, timeout_ms);
}

// Ampere's power-on firmware signals it has finished through the always-on scratch group rather than the thermal one,
// and it takes TWO reads: the privilege mask on the group has to have dropped to level 0, and then the scratch's own low
// byte has to read 0xff. The ORDER is not incidental. The oracle tests the mask first and reads the scratch only once
// that has passed, so a recording taken from it contains no scratch read before the mask has dropped, and a driver that
// read them the other way round would diverge on the first poll of a replay while being perfectly correct on hardware.
static int wait_gfw_ampere(tinynv_dev_t *d, int timeout_ms) {
  double deadline = tinynv_now_s() + timeout_ms / 1000.0;
  uint32_t plm = 0, scratch = 0;
  do {
    if (tinynv_rd32_chk(d, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK, &plm, "waiting for the boot firmware")) return -1;
    if (!NV_GET(plm, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK, READ_PROTECTION_LEVEL0)) continue;
    // audit M7: the scratch's 0xff is exactly what a refused read returns, so the transport is asked first
    if (tinynv_rd32_chk(d, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05(0), &scratch, "waiting for the boot firmware")) return -1;
    if ((scratch & 0xff) == 0xff) return 0;
  } while (tinynv_now_s() < deadline);
  return tinynv_fail("the boot firmware did not finish in %d ms (privilege mask %#x, scratch %#x)", timeout_ms, plm, scratch);
}

static const char *arch_prefix(uint32_t arch) {
  switch (arch) {
    case 0x17: return "GA1";
    case 0x19: return "AD1";
    case 0x1b: return "GB2";
    default: return NULL;
  }
}

static const char *fw_dir(const char *chip_name) {
  if (!strncmp(chip_name, "GB2", 3)) return "gb202";
  if (!strncmp(chip_name, "AD1", 3)) return "ad102";
  if (!strncmp(chip_name, "GA1", 3)) return "ga102";
  return NULL;
}

// Reset a card that still has a firmware on it, and wait for it to be a card again.
//
// This used to be a reset and a 100 ms sleep, and on a 3060 over thunderbolt that was the beginning of every failed
// afternoon: the recorded boot never resets anything (the oracle opened a fresh card), so nothing on this path had
// ever been checked against anything. What tools/nv_e3_flr.py established by hand is done here: the config space is
// polled until the card answers to its own name rather than assumed back after a fixed sleep; the BARs are compared
// with what they were and put back if the reset cleared them; and the caller then checks that the region actually
// came down, because a reset that leaves it up is a reset that did nothing, and booting over it is what produced a
// firmware that came up, ran its register sequence and went silent - three times in one afternoon (2026-09-17).
static int warm_reset(tinynv_dev_t *d, icd_dev_t *pci, uint32_t wpr2_hi) {
  if (wpr2_hi)
    fprintf(stderr, "tinynv: a firmware is resident (write-protected region hi %#x) - the last run did not unload it. "
                    "Resetting the card\n", wpr2_hi);
  else
    fprintf(stderr, "tinynv: no resident firmware; bus mastering cleared and the card reset anyway (every open resets; "
                    "TINYNV_START_RESET=0 skips it)\n");
  // port: the snapshot's reads are checked, so a failure is not taken for a value (transport.md; dev.c:94-97)
  uint32_t vd, bars[ICD_MAX_BARS], cmd;
  int rc = cfg_rd(pci, 0x00, 4, &vd);
  for (int i = 0; i < ICD_MAX_BARS && rc == ICD_OK; i++) rc = cfg_rd(pci, 0x10 + 4 * i, 4, &bars[i]);
  if (rc == ICD_OK) rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "the config snapshot before the reset");
  // audit M7, L4: a snapshot that is not a card's. An all-ones (or zero) vendor/device would make the "came back" poll
  // below pass at once, reporting a reset nobody saw; a command register of 0xffff would be written back nearly whole.
  if ((vd & 0xffff) != 0x10de || cmd == 0xffff)
    return tinynv_fail("the config snapshot before the reset is not an nvidia function's (vendor/device %#x, command "
                       "%#x): the reset would have nothing to compare against", vd, cmd);

  if (cfg_write_flush(d, PCI_COMMAND, cmd & ~PCI_COMMAND_MASTER, 2)) return -1;
  double t0 = tinynv_now_s();
  if ((rc = icd_reset(pci)) != ICD_OK) return cfg_fail(pci, rc, "the function level reset");

  // back when it answers to its name. All ones is the function still in reset; anything else that is not the name is
  // a card that came back as something else, which is not a state to continue from
  uint32_t now = 0xffffffff;
  double deadline = tinynv_now_s() + 10.0;
  // port: a read the transport did not make (refused or a latched session) ends the poll at once (icd_state)
  while ((rc = cfg_rd(pci, 0x00, 4, &now)) == ICD_OK && now != vd && tinynv_now_s() < deadline) sleep_ms(10);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "waiting for the card to come back from its reset");
  if (now != vd) return tinynv_fail("the card did not come back from its reset in 10 s: vendor/device reads %#x, was %#x", now, vd);
  double back = tinynv_now_s() - t0;

  int restored = 0;
  for (int i = 0; i < ICD_MAX_BARS; i++) {
    uint32_t v;
    // port-status open item (dev.c:138): a refused read is a failed reset, not a cleared BAR
    if ((rc = cfg_rd(pci, 0x10 + 4 * i, 4, &v)) != ICD_OK) return cfg_fail(pci, rc, "reading a BAR after the reset");
    if (v == bars[i]) continue;
    // port: the BAR restore is checked (transport.md, dev.c:113): a refused restore is a failed reset
    if ((rc = icd_cfg_wr(pci, 0x10 + 4 * i, 4, bars[i])) != ICD_OK) return cfg_fail(pci, rc, "restoring a BAR after the reset");
    // audit L6: and read back, so a restore the function did not take is not reported as one
    if ((rc = cfg_rd(pci, 0x10 + 4 * i, 4, &v)) != ICD_OK) return cfg_fail(pci, rc, "reading back a restored BAR");
    if (v != bars[i]) return tinynv_fail("BAR %d reads %#x after it was restored to %#x", i, v, bars[i]);
    restored++;
  }
  fprintf(stderr, "tinynv: the card answered %.2f s after the reset%s\n", back,
          restored ? " and its bars had been cleared; put back from the snapshot" : "");
  return 0;
}

// Whether an open resets the card first. Pure, so test_exec_mode drives it; `chain_of_trust` is whether the card boots
// through the FSP (architecture 0x1a and later, the 5090) and is only consulted for a genuine zero with no knob set.
//
//   firmware resident (WPR2 neither 0 nor all ones)  always: gsp-rm cannot be booted over a live region
//   all ones                                          never: a window that is not decoding (the loop warm_reset names)
//   a genuine zero, TINYNV_START_RESET set            it decides: 0 no, anything else yes
//   a genuine zero, TINYNV_UNLOAD=1                   no. On a chain-of-trust card that knob says its reset-on-open does
//                                                     not come back (GB203 in a Razer Core X: GSP_INIT_DONE
//                                                     NV_ERR_TIMEOUT after it), so it unloads at exit and opens cold
//   a genuine zero, a VBIOS-boot card (Ampere, Ada)   no. Those unload at exit by default, so the zero is our own clean
//                                                     teardown - and a reset-on-open is exactly what failed on the 3060
//   a genuine zero, a chain-of-trust card             yes: the DART case above, a card a previous owner left behind
int tinynv_dev_start_reset_rule(uint32_t wpr2, const char *start_reset, const char *unload, int chain_of_trust) {
  if (wpr2 == 0xffffffff) return 0;
  if (wpr2 != 0) return 1;
  if (start_reset && *start_reset) return *start_reset != '0';
  if (unload && !strcmp(unload, "1")) return 0;
  return chain_of_trust;
}

void tinynv_dev_open_failed(tinynv_dev_t *d) {
  if (d->master_on && d->pci && !nv_dead(d->pci))
    icd_latch(d->pci, ICD_ST_LOST, "the open failed after bus mastering was turned on (%s); the session ends so that its "
              "owner clears bus mastering", tinynv_last_error());
  icd_bar_close(&d->mmio);
  icd_bar_close(&d->vram);
}

static int early_init(tinynv_dev_t *d, icd_dev_t *pci);
int tinynv_dev_early_init(tinynv_dev_t *d, icd_dev_t *pci) {
  if (!early_init(d, pci)) return 0;
  tinynv_dev_open_failed(d);
  return -1;
}

static int early_init(tinynv_dev_t *d, icd_dev_t *pci) {
  memset(d, 0, sizeof(*d));
  d->pci = pci;
  int rc = icd_bar_open(pci, 0, 0, 0, &d->mmio);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "opening BAR0");

  // a GPU whose write-protected region is still up has a live firmware on it from a previous run: reset it, but stop it
  // mastering the bus first, or it keeps writing into host memory that is about to be unmapped underneath it
  // ALL ONES IS NOT A FIRMWARE. This read is the first thing the driver does, and if the memory window is not decoding
  // it answers 0xffffffff - which is non-zero, so it used to read as "a firmware is resident", which asked for a reset,
  // which clears the window again. A loop that sustains itself: every open after the first one reset a healthy card and
  // then found it unreadable, and the only thing that ever broke it was a physical replug, because re-enumeration is
  // what reprograms the command register. Cost most of a day on a 3060 and was blamed on the enclosure's power supply.
  uint32_t wpr2 = tinynv_rd32(d, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
  d->wpr2_was_up = wpr2 != 0 && wpr2 != 0xffffffff;
  // RESET ON EVERY OPEN, not only when firmware is resident (B, 2026-10-14; ported from EGPU/cuda-shim 7655bf9). A card
  // a VM session leaves behind (580 in a guest through tinynvd) reads WPR2 = 0, and the old rule then set bus mastering
  // with no reset: on the 5090, 2 of 2 such opens latched a DART fault at an IOVA inside the host copy of our GSP-RM
  // image, while 0 of 10+ opens after one of our own sessions (WPR2 up, reset taken) did; with the reset taken after a
  // VM session, 1 of 1 stayed clean (10-15). So a genuine zero resets too. All ones still does NOT: that is a window
  // that is not decoding, and resetting on it is the self-sustaining loop described above. TINYNV_START_RESET=0
  // restores the old rule (reset only when a firmware is resident).
  const char *sr = getenv("TINYNV_START_RESET"), *ul = getenv("TINYNV_UNLOAD");
  int unload_flow = ul && !strcmp(ul, "1");
  // The family, asked only when it decides something: a genuine zero with neither knob said. One register read the
  // recorded boot never made - so the replays, which run under TINYNV_START_RESET=0, never make it either.
  int cot = 0;
  if (wpr2 == 0 && !(sr && *sr) && !unload_flow)
    cot = NV_GET(tinynv_rd32(d, NV_PMC_BOOT_42), NV_PMC_BOOT_42, ARCHITECTURE) >= 0x1a;
  d->start_reset = tinynv_dev_start_reset_rule(wpr2, sr, ul, cot);
  if (wpr2 == 0 && !d->start_reset && !(sr && *sr))
    fprintf(stderr, "tinynv: no resident firmware and %s, so the card opens cold without a reset (TINYNV_START_RESET=1 "
                    "forces one)\n", unload_flow ? "TINYNV_UNLOAD=1 (this board unloads at exit)"
                                               : "a VBIOS-boot card (it unloads at exit by default)");
  if (d->start_reset && warm_reset(d, pci, d->wpr2_was_up ? wpr2 : 0)) return -1;

  // Bus mastering AND the memory window. The window was the backend's business, settled when it opened the device - but
  // the reset above happens after that, and a reset clears the command register outright. So on the one path where this
  // matters nobody was restoring it, and the driver went on to read a card whose window was off.
  //
  // This cannot diverge from the recording, which is why it is safe to widen: the recorded boot reads 0x7 here and
  // writes 0x7, and 0x7 with these two bits set is still 0x7. It only does anything on a register the oracle never saw,
  // because the oracle never opened a card it had just reset.
  // port: checked (transport.md, dev.c:183-184): a refused PCI_COMMAND write means the card never became a bus master
  // audit H2: every failure from here on goes through tinynv_dev_open_failed (the wrapper above)
  uint32_t cmd;
  if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "reading PCI_COMMAND");
  // audit L4: 0xffff is no command register (a function not answering), and OR-ing bits into it would write every one
  if (cmd == 0xffff) return tinynv_fail("PCI_COMMAND reads 0xffff: the function does not answer in config space");
  d->master_on = 1;   // before the write: a write that landed and a read-back that did not still leaves it on
  if (cfg_write_flush(d, PCI_COMMAND, cmd | PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY, 2)) return -1;

  // THE FIRST READING WAS MADE THROUGH A WINDOW THAT MAY HAVE BEEN OFF. If it answered all ones, it said nothing about
  // whether a firmware is resident - and a card left with its window switched off is exactly the state a previous run
  // that could not finish leaves behind (see gsp.c's init_wait_report). So ask again now that the window is on. This
  // cannot diverge from the recording: there, the first read answers zero and this never runs.
  if (wpr2 == 0xffffffff) {
    wpr2 = tinynv_rd32(d, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
    if (wpr2 && wpr2 != 0xffffffff) {
      fprintf(stderr, "tinynv: with the memory window back on, the write-protected region reads %#x: a firmware IS "
                      "resident and the first reading could not see it\n", wpr2);
      d->wpr2_was_up = 1;
      if (warm_reset(d, pci, wpr2)) return -1;
      uint32_t cmd2;
      if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd2)) != ICD_OK) return cfg_fail(pci, rc, "reading PCI_COMMAND");
      if (cmd2 == 0xffff) return tinynv_fail("PCI_COMMAND reads 0xffff after the reset: the function does not answer");
      if (cfg_write_flush(d, PCI_COMMAND, cmd2 | PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY, 2)) return -1;
    }
  }

  // Two impossible answers, not one. All ones is a window that is not decoding or a card that has gone; ZERO is a chip
  // that is present and not answering - halted, still in reset, or not yet back from having been put down at the end of
  // a previous run. Only the first was checked, so the second fell through to the architecture table and came out as
  // "architecture 0 is not one this driver knows", which reads like an unsupported GPU and sent a day's debugging after
  // the wrong thing. A real NV_PMC_BOOT_0 is never either value.
  d->chip_id = tinynv_rd32(d, NV_PMC_BOOT_0);
  if (d->chip_id == 0xffffffff)
    return tinynv_fail("the gpu reads all ones: it has fallen off the bus, or its memory window is not enabled");
  if (d->chip_id == 0)
    return tinynv_fail("the gpu reads zero: it is on the bus but not answering - halted, in reset, or not yet back from "
                       "being put down. A replug re-enumerates it; tools/nv_quiesce.sh does not wake it.");

  // WHAT GOOD LOOKS LIKE, remembered while it is still true. On this machine a card can lose its command register and
  // all six base address registers WHILE A FIRMWARE IS RUNNING ON IT (2026-09-21, every second boot in an enumeration):
  // config space stays readable, the card stays on the bus, macOS logs nothing, and the windows are simply gone. With
  // the windows gone every register reads all ones and every page table entry written through them is lost. macOS will
  // not reassign them - only re-enumeration does, which means a person and a cable - but the values it assigned are
  // right here in config space, so the driver can write them back itself. Live cards only: these six reads are
  // operations the recorded boot never made.
  if (nv_live(pci)) {
    // port: the snapshot is the one copy restore_decode and reset_cold write back, so a failed read is a failed open
    if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &d->cfg_cmd)) != ICD_OK) return cfg_fail(pci, rc, "the config snapshot");
    for (int i = 0; i < 6; i++)
      if ((rc = cfg_rd(pci, 0x10 + 4 * i, 4, &d->cfg_bars[i])) != ICD_OK) return cfg_fail(pci, rc, "the config snapshot");
    d->cfg_saved = 1;
    // The PCI Express capability, for the link registers. Walked the standard way: the pointer at 0x34, then each
    // capability's id and next pointer, stopping at id 0x10 or at the end of the list.
    // port-status open item (dev.c:266-271): a read the transport did not make fails the open, as every other config
    // read here does, rather than ending the walk as if the list had ended
    uint32_t cap = 0, id;
    if ((rc = cfg_rd(pci, 0x34, 1, &cap)) != ICD_OK) return cfg_fail(pci, rc, "reading the capability pointer");
    cap &= 0xfc;
    for (int guard = 0; cap && cap != 0xfc && guard < 48; guard++) {
      if ((rc = cfg_rd(pci, cap, 1, &id)) != ICD_OK) return cfg_fail(pci, rc, "walking the capability list");
      if (id == 0x10) { d->pcie_cap = cap; break; }
      if ((rc = cfg_rd(pci, cap + 1, 1, &cap)) != ICD_OK) return cfg_fail(pci, rc, "walking the capability list");
      cap &= 0xfc;
    }
    unsigned gen = 0, width = 0;
    tinynv_dev_link(d, &gen, &width);
    // TINYNV_LINK_TARGET=<gen> writes the endpoint's target link speed (Link Control 2, bits 3:0), which bounds the
    // speed the next retrain settles at - the retrain itself is the upstream port's, or the firmware's, to start.
    const char *t = getenv("TINYNV_LINK_TARGET");
    if (t && *t && d->pcie_cap) {
      uint32_t lc2, want = (uint32_t)atoi(t) & 0xf;
      // port: checked (transport.md, dev.c:239-240)
      if ((rc = cfg_rd(pci, d->pcie_cap + 0x30, 2, &lc2)) != ICD_OK) return cfg_fail(pci, rc, "reading link control 2");
      if ((rc = icd_cfg_wr(pci, d->pcie_cap + 0x30, 2, (lc2 & ~0xfu) | want)) != ICD_OK)
        return cfg_fail(pci, rc, "TINYNV_LINK_TARGET: writing link control 2");
      fprintf(stderr, "tinynv: link control 2 target speed set to gen%u (was gen%u)\n", want, lc2 & 0xf);
    }
    fprintf(stderr, "tinynv: pcie link x%u at gen%u (%s), target gen%u\n", width, gen,
            gen == 1 ? "2.5 GT/s" : gen == 2 ? "5 GT/s" : gen == 3 ? "8 GT/s" : gen == 4 ? "16 GT/s" : gen == 5 ? "32 GT/s" : "?",
            d->pcie_cap ? cfg_peek(pci, d->pcie_cap + 0x30, 2) & 0xf : 0);
  }

  uint32_t boot42 = tinynv_rd32(d, NV_PMC_BOOT_42);
  d->architecture = NV_GET(boot42, NV_PMC_BOOT_42, ARCHITECTURE);
  d->implementation = NV_GET(boot42, NV_PMC_BOOT_42, IMPLEMENTATION);

  const char *prefix = arch_prefix(d->architecture);
  if (!prefix) return tinynv_fail("architecture %#x is not one this driver knows (boot42 %#x)", d->architecture, boot42);
  snprintf(d->chip_name, sizeof(d->chip_name), "%s%02u", prefix, d->implementation);
  const char *fw = fw_dir(d->chip_name);
  if (!fw) return tinynv_fail("no firmware directory for %s", d->chip_name);
  snprintf(d->fw_name, sizeof(d->fw_name), "%s", fw);

  // Blackwell and later boot the falcon through the FSP chain of trust and use the third MMU generation
  d->fmc_boot = d->architecture >= 0x1a;
  d->mmu_ver = d->fmc_boot ? 3 : 2;

  // The channel, compute and copy classes the engines answer to. Ampere's are the base set, because that is how the
  // oracle spells it: Ada keeps Ampere's channel and copy classes and moves only compute, Blackwell moves all three.
  d->class_gpfifo = TINYNV_CLASS_GPFIFO_AMPERE;
  d->class_compute = TINYNV_CLASS_COMPUTE_AMPERE;
  d->class_dma_copy = TINYNV_CLASS_DMA_COPY_AMPERE;
  if (d->architecture == 0x19) d->class_compute = TINYNV_CLASS_COMPUTE_ADA;
  else if (d->architecture >= 0x1b) {
    d->class_gpfifo = TINYNV_CLASS_GPFIFO_BLACKWELL;
    d->class_compute = TINYNV_CLASS_COMPUTE_BLACKWELL;
    d->class_dma_copy = TINYNV_CLASS_DMA_COPY_BLACKWELL;
  }

  // The firmware that runs at power-on signals it has finished; until then the chip is not ready to be driven. Where it
  // signals differs by architecture, which is the whole of the difference here.
  //
  // The refusal for an architecture whose falcon boot is not implemented used to be on this line. It is in flcn.c now,
  // because that is where the gap is: identifying the chip and setting up its page tables are the same work whatever
  // boots the falcon, so they should run for any chip this driver can name, and a replay should get as far as the thing
  // that is actually missing rather than stopping three reads in.
  if (d->fmc_boot ? tinynv_wait_reg(d, NV_THERM_I2CS_SCRATCH, 0xffffffff, 0xff, 10000, "waiting for the boot firmware")
                  : wait_gfw_ampere(d, 10000)) return -1;

  // What the falcon boot may assume about the region. On the recorded path it is the read made on arrival, so nothing
  // new is read; after a reset it is read again, because changing it was the whole point of the reset. NVIDIA's driver
  // refuses to boot GSP-RM over a region that is up ("unexpected WPR2 already up, cannot proceed") and so does this,
  // here, where the reason is known, rather than sixty seconds later as a start-up notice that never comes.
  d->wpr2_hi_now = wpr2;
  if (d->wpr2_was_up) {
    d->wpr2_hi_now = tinynv_rd32(d, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
    if (d->wpr2_hi_now == 0xffffffff) return tinynv_fail("the gpu reads all ones after its reset: the memory window did not come back");
    if (d->wpr2_hi_now)
      return tinynv_fail("the reset did not tear the write-protected region down (hi still %#x): gsp-rm cannot be booted "
                         "over a live one, and NVIDIA's own driver refuses to try. A replug re-enumerates the card. To need "
                         "no reset at all, let a run unload the firmware on its way out (TINYNV_UNLOAD=1, the default)",
                         d->wpr2_hi_now);
    fprintf(stderr, "tinynv: the write-protected region is down after the reset; booting the card cold\n");
  }
  return 0;
}

// Have the windows gone, and if so put them back. The card answers config space either way, so this is cheap and safe
// to ask; the answer is only ever acted on when a base address register has actually been zeroed.
int tinynv_dev_restore_decode(tinynv_dev_t *d) {
  icd_dev_t *pci = d->pci;
  if (!d->cfg_saved) return 0;
  // port: a card reading all ones is not answering (nothing to put back into); a read the transport did not make is a
  // failure of this function, propagated (transport.md), not a card that is fine
  uint32_t vd, cmd, v;
  int rc;
  if ((rc = cfg_rd(pci, 0x00, 4, &vd)) != ICD_OK) return cfg_fail(pci, rc, "reading vendor/device to check the windows");
  if (vd == 0xffffffffu || vd == 0) return 0;
  if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "reading PCI_COMMAND to check the windows");
  int lost = (cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) != (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
  for (int i = 0; i < 6; i++) {
    if ((rc = cfg_rd(pci, 0x10 + 4 * i, 4, &v)) != ICD_OK) return cfg_fail(pci, rc, "reading a BAR to check the windows");
    lost |= v != d->cfg_bars[i];
  }
  if (!lost) return 0;

  // port: the restore's writes are checked (transport.md, dev.c:315); a refused one is reported as not taken
  // audit L6: memory decode goes off before the BARs are rewritten, so no half-written 64-bit BAR is ever decoded
  int back = icd_cfg_wr(pci, PCI_COMMAND, 2, cmd & ~(uint32_t)PCI_COMMAND_MEMORY) == ICD_OK;
  for (int i = 0; i < 6; i++) back &= icd_cfg_wr(pci, 0x10 + 4 * i, 4, d->cfg_bars[i]) == ICD_OK;
  back &= cfg_write_flush(d, PCI_COMMAND, d->cfg_cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER, 2) == 0;

  for (int i = 0; i < 6; i++) back &= cfg_rd(pci, 0x10 + 4 * i, 4, &v) == ICD_OK && v == d->cfg_bars[i];
  uint32_t now = cfg_peek(pci, PCI_COMMAND, 2);
  d->windows_restored++;
  d->windows_restored_at = tinynv_now_s();
  unsigned lgen = 0, lw = 0;
  tinynv_dev_link(d, &lgen, &lw);
  fprintf(stderr, "tinynv: the card had lost its windows under a running firmware (command %#06x, first base address "
                  "%#x, link now x%u gen%u); written back from what it reported when it was opened - command %#06x, %s\n",
          cmd, d->cfg_bars[0], lw, lgen, now, back ? "all six base address registers read back correctly" : "THEY DID NOT TAKE");
  // port: a restore that did not take is a failure of the caller's boot, not a line (transport.md)
  if (!back) return tinynv_fail("the card's windows were cleared and could not be put back (command %#06x after the restore)", now);
  return 1;
}

void tinynv_dev_link(tinynv_dev_t *d, unsigned *gen, unsigned *width) {
  *gen = 0; *width = 0;
  if (!d->pcie_cap) return;
  uint32_t ls;   // Link Status: speed 3:0, width 9:4
  if (cfg_rd(d->pci, d->pcie_cap + 0x12, 2, &ls) != ICD_OK || ls == 0xffff) return;
  *gen = ls & 0xf; *width = (ls >> 4) & 0x3f;
}

static int reset_cold(tinynv_dev_t *d, int no_master) {
  icd_dev_t *pci = d->pci;
  if (!d->cfg_saved) return tinynv_fail("no configuration snapshot to put back after a reset");
  uint32_t vd, cmd;
  int rc = cfg_rd(pci, 0x00, 4, &vd);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "reading vendor/device before a reset");
  if (vd == 0xffffffffu || vd == 0) return tinynv_fail("the card does not answer in config space (%#x): a reset cannot reach it", vd);
  if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "reading PCI_COMMAND before a reset");
  if (cmd == 0xffff) return tinynv_fail("PCI_COMMAND reads 0xffff before a reset: the function does not answer");   // audit L4
  if (cfg_write_flush(d, PCI_COMMAND, cmd & ~PCI_COMMAND_MASTER, 2)) return -1;
  if (no_master) {
    if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "verifying bus master off before the reset");
    if (cmd == 0xffff || (cmd & PCI_COMMAND_MASTER)) return tinynv_fail("bus master not verified off before the reset (PCI_COMMAND %#x)", cmd);
  }
  double t0 = tinynv_now_s();
  if ((rc = icd_reset(pci)) != ICD_OK) return cfg_fail(pci, rc, "the function level reset");
  uint32_t now = 0xffffffff;
  double deadline = tinynv_now_s() + 10.0;
  while ((rc = cfg_rd(pci, 0x00, 4, &now)) == ICD_OK && now != vd && tinynv_now_s() < deadline) sleep_ms(10);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "waiting for the card to come back from its reset");
  if (now != vd) return tinynv_fail("the card did not come back from its reset in 10 s: vendor/device reads %#x, was %#x", now, vd);
  // the snapshot from the open, not from now: a reset clears the base address registers and this is the one copy
  // port: checked (transport.md): a refused restore is a failed reset
  for (int i = 0; i < 6; i++)
    if ((rc = icd_cfg_wr(pci, 0x10 + 4 * i, 4, d->cfg_bars[i])) != ICD_OK) return cfg_fail(pci, rc, "restoring a BAR after the reset");
  uint32_t restore_cmd = d->cfg_cmd | PCI_COMMAND_MEMORY;
  restore_cmd = no_master ? restore_cmd & ~PCI_COMMAND_MASTER : restore_cmd | PCI_COMMAND_MASTER;
  if (cfg_write_flush(d, PCI_COMMAND, restore_cmd, 2)) return -1;
  if (no_master) {
    if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "verifying memory decode and bus master after the reset");
    if (cmd == 0xffff || (cmd & (PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY)) != PCI_COMMAND_MEMORY)
      return tinynv_fail("memory decode or bus master not verified after the reset (PCI_COMMAND %#x)", cmd);
  }
  uint32_t id;
  if (tinynv_rd32_chk(d, NV_PMC_BOOT_0, &id, "reading the chip id after the reset")) return -1;
  if (id == 0xffffffffu || id == 0) return tinynv_fail("after the reset the chip id reads %#x: the windows did not come back", id);
  if (d->fmc_boot ? tinynv_wait_reg(d, NV_THERM_I2CS_SCRATCH, 0xffffffff, 0xff, 10000, "waiting for the boot firmware after the reset")
                  : wait_gfw_ampere(d, 10000)) return -1;
  // audit L18: all ones is not "down" - it is a read that was refused, or a window that stopped decoding - so only a
  // genuine zero is a cold card
  uint32_t wpr2;
  if (tinynv_rd32_chk(d, NV_PFB_PRI_MMU_WPR2_ADDR_HI, &wpr2, "reading the write-protected region after the reset")) return -1;
  if (wpr2 == 0xffffffffu)
    return tinynv_fail("after the reset the write-protected region reads all ones: the window is not decoding, so whether "
                       "the card is cold is unknown");
  if (wpr2) return tinynv_fail("the reset left the write-protected region up (hi %#x): the card is not cold", wpr2);
  d->wpr2_hi_now = 0;
  d->wpr2_was_up = 1;
  fprintf(stderr, "tinynv: the card was reset and is cold again %.2f s later: configuration put back, boot firmware done, region down\n",
          tinynv_now_s() - t0);
  return 0;
}
int tinynv_dev_reset_cold(tinynv_dev_t *d) { return reset_cold(d, 0); }
int tinynv_dev_reset_cold_no_master(tinynv_dev_t *d) { return reset_cold(d, 1); }

int tinynv_dev_resume_master(tinynv_dev_t *d) {
  uint32_t cmd;
  int rc = cfg_rd(d->pci, PCI_COMMAND, 2, &cmd);
  if (rc != ICD_OK) return cfg_fail(d->pci, rc, "reading PCI_COMMAND before resuming bus mastering");
  if (cmd == 0xffff || !(cmd & PCI_COMMAND_MEMORY) || (cmd & PCI_COMMAND_MASTER))
    return tinynv_fail("the cold card is not ready to resume bus mastering (PCI_COMMAND %#x)", cmd);
  // Mark the open as potentially mastering before the write: a lost read-back
  // cannot establish whether the write reached the card.
  d->master_on = 1;
  if (cfg_write_flush(d, PCI_COMMAND, cmd | PCI_COMMAND_MASTER, 2)) return -1;
  if ((rc = cfg_rd(d->pci, PCI_COMMAND, 2, &cmd)) != ICD_OK)
    return cfg_fail(d->pci, rc, "verifying bus mastering after the cold reset");
  if (cmd == 0xffff || !(cmd & PCI_COMMAND_MASTER))
    return tinynv_fail("bus mastering did not resume after the cold reset (PCI_COMMAND %#x)", cmd);
  return 0;
}

static int mmu_init(tinynv_dev_t *d) {
  // how much video memory there is, asked before the window onto it is mapped, in that order, because the oracle does.
  // audit M2: one register says it, and everything below the top of memory is computed from it, so it is bounded: a
  // read the transport did not make is refused, and a size outside 1 GB .. 256 GB (all ones reads as 4 PB, a small one
  // underflows the reservations under the top) is not one this driver can lay the firmware out in.
  uint32_t mb = 0;
  if (tinynv_rd32_chk(d, NV_PGC6_AON_SECURE_SCRATCH_GROUP_42, &mb, "reading the video memory size")) return -1;
  if (mb < TINYNV_VRAM_MIN_MB || mb > TINYNV_VRAM_MAX_MB)
    return tinynv_fail("the gpu reports %u MB of video memory (%#x): outside the %u MB .. %u MB this driver lays out", mb, mb,
                       TINYNV_VRAM_MIN_MB, TINYNV_VRAM_MAX_MB);
  d->vram_size = (uint64_t)mb << 20;

  // the second BAR is the window onto video memory. over thunderbolt, and on boards without resizable BARs, it shows
  // only the first 256 MB of it, which is why page tables and anything the cpu must reach have to live down there.
  int rc = icd_bar_open(d->pci, 1, 0, 0, &d->vram);
  if (rc != ICD_OK) return cfg_fail(d->pci, rc, "opening BAR1");
  // audit L5: the new BAR0 window is opened before the old one is dropped, so a refusal leaves the early one in place.
  // Closing a window is no device operation, so the order the recording sees is unchanged.
  icd_bar_t mmio;
  if ((rc = icd_bar_open(d->pci, 0, 0, 0, &mmio)) != ICD_OK) return cfg_fail(d->pci, rc, "re-opening BAR0");
  icd_bar_close(&d->mmio);
  d->mmio = mmio;
  d->large_bar = d->vram.size >= d->vram_size;
  return 0;
}
int tinynv_dev_mmu_init(tinynv_dev_t *d) {
  if (!mmu_init(d)) return 0;
  tinynv_dev_open_failed(d);   // audit H2
  return -1;
}

// port: icd_quiesce's answer is returned (transport.md): ICD_BM_UNKNOWN means the card may still reach host memory,
// and a caller must not free DMA memory on the assumption that it cannot. No device opened: nothing of ours masters.
int tinynv_dev_quiesce(tinynv_dev_t *d) {
  return d->pci ? icd_quiesce(d->pci) : ICD_BM_OFF;
}
