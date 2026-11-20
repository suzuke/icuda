// Written for module C (docs/audit/C-bringup.md M6, M7, F6): GSP-RM's register sequences, bounded. gspseq.h has the
// rules; the operations and their encoding are the oracle's (tinygrad NV_GSP.run_cpu_seq) and NVIDIA's
// (rpc_run_cpu_sequencer_v17_00, GSP_SEQ_BUF_OPCODE_*).
#include "gspseq.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <string.h>

static int seq_fail(uint32_t op, unsigned nops, size_t i, size_t have, const char *why) {
  char inner[256];
  snprintf(inner, sizeof inner, "%s", tinynv_last_error());
  fprintf(stderr, "tinynv: register sequence ABORTED at operation %u (op %#x, word %zu of %zu): %s%s%s\n",
          nops, op, i, have, why, *inner ? " - " : "", inner);
  tinynv_fail("register sequence aborted at operation %u (op %#x): %s%s%s", nops, op, why, *inner ? " - " : "", inner);
  return -1;
}

static int reg_ok(const tinynv_seq_io_t *io, uint32_t addr) { return !(addr & 3) && (uint64_t)addr + 4 <= io->bar0_size; }

int tinynv_gsp_seq_run(const tinynv_seq_io_t *io, const uint8_t *msg, size_t len, double budget_s,
                       uint32_t saved[TINYNV_SEQ_SAVE_SLOTS], unsigned *nops_out) {
  // rpc_run_cpu_sequencer_v17_00 is FORTY bytes, not thirty-two: bufferSizeDWord at 0, cmdIndex at 4, then a register
  // save area of EIGHT words, and only then the commands.
  if (nops_out) *nops_out = 0;
  if (len < TINYNV_SEQ_HDR) {
    tinynv_fail("register sequence request is %zu bytes, shorter than its %d byte header", len, TINYNV_SEQ_HDR);
    return -1;
  }
  uint32_t cmd_index;
  memcpy(&cmd_index, msg + 4, 4);
  const uint8_t *w = msg + TINYNV_SEQ_HDR;
  size_t have = (len - TINYNV_SEQ_HDR) / 4, i = 0;
  if (cmd_index < have) have = cmd_index;
  const double t0 = io->now(io->ctx), deadline = t0 + budget_s;

#define NEXT(out) do { if (i >= have) return seq_fail(op, nops, i, have, "the sequence ended inside an operation"); memcpy(&(out), w + 4 * i++, 4); } while (0)
#define STEP(call, why) do { if (call) return seq_fail(op, nops, i, have, why); } while (0)
#define REG(a) do { if (!reg_ok(io, a)) { tinynv_fail("register %#x is not a 4-byte register inside the %#llx byte BAR0", a, (unsigned long long)io->bar0_size); return seq_fail(op, nops, i, have, "a register outside BAR0"); } } while (0)
  uint32_t op = 0;
  unsigned nops = 0;
  while (i < have) {
    uint32_t addr, val, mask, us;
    if (io->now(io->ctx) > deadline) {
      tinynv_fail("the sequence ran past its %.1f s budget", budget_s);
      return seq_fail(op, nops, i, have, "out of time");
    }
    NEXT(op);
    nops++;
    if (nops_out) *nops_out = nops;
    switch (op) {
      case 0x0: NEXT(addr); NEXT(val); REG(addr); STEP(io->wr(io->ctx, addr, val), "a register write failed"); break;
      case 0x1: {
        NEXT(addr); NEXT(val); NEXT(mask);
        REG(addr);
        uint32_t cur;
        STEP(io->rd(io->ctx, addr, &cur), "the read of a read-modify-write failed");   // M7: nothing written back
        STEP(io->wr(io->ctx, addr, (cur & ~mask) | (val & mask)), "a register write failed");
        break;
      }
      case 0x2: {
        uint32_t ignored;
        NEXT(addr); NEXT(mask); NEXT(val); NEXT(ignored); NEXT(ignored);
        REG(addr);
        double left = deadline - io->now(io->ctx);
        if (left > 10.0) left = 10.0;
        if (left < 0) left = 0;
        STEP(io->poll(io->ctx, addr, mask, val, left), "a register poll never matched");
        break;
      }
      case 0x3: {
        NEXT(us);
        if (us > TINYNV_SEQ_DELAY_MAX_US) {
          tinynv_fail("a %u us delay, past the %u us any sequence asks for", us, TINYNV_SEQ_DELAY_MAX_US);
          return seq_fail(op, nops, i, have, "a delay too long");
        }
        io->sleep_us(io->ctx, us);
        break;
      }
      // Save a register into the request's own save area. The oracle decodes that area into a local copy and writes
      // there, so the stored value goes nowhere and is never read back - but the READ happens, and on a replay a read
      // that does not happen is a divergence. So the read is what matters and the value is kept beside it.
      case 0x4: {
        uint32_t index, v;
        NEXT(addr); NEXT(index);
        REG(addr);
        STEP(io->rd(io->ctx, addr, &v), "a register save failed");
        if (index < TINYNV_SEQ_SAVE_SLOTS) saved[index] = v;
        break;
      }
      case 0x5: case 0x6: case 0x7: case 0x8: STEP(io->falcon(io->ctx, op), "a falcon step failed"); break;
      default:
        tinynv_fail("gsp-rm asked for register operation %#x, which this driver does not know", op);
        return seq_fail(op, nops, i, have, "unknown operation");
    }
  }
#undef NEXT
#undef STEP
#undef REG
  fprintf(stderr, "tinynv: register sequence done: %u operations, %zu of %zu words\n", nops, i, have);
  return 0;
}
