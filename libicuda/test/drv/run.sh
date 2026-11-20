#!/bin/bash
# The driver's offline tests (phase 1b skeleton; libicuda/docs/port-status.md has the table). Each line below is one
# run: a test, its arguments, and what is expected of it.
#   pass        must exit 0
#   xfail ID    must exit non-zero, because a module fix (audit ID) has not landed; counted apart. If it passes, the
#               expectation is stale and the run FAILS: move it to `pass` in the commit that fixes ID
#   fixture     needs an input that is not in this tree; runs when the variable named on the line points at it, else
#               it is counted as a skip and named
# Nothing here opens a socket: TINYNV_SOCKET is empty, so tinynv_init never opens a device from the environment, and
# no test is handed a path. Passes only when nothing failed and at least one test passed.
#   usage: run.sh BUILD      (BUILD holds drv/<test>, as `make drv-tests` builds them)
set -u
b=${1:?usage: run.sh BUILD}
d=libicuda/test/drv
s=$d/fixtures/spike
logs=$b/drv-logs
mkdir -p "$logs" || exit 2
export TINYNV_SOCKET=
unset TINYNV_PCI TINYNV_TENSOR_UNLOCK TINYNV_FW_DIR

npass=0 nxfail=0 nskip=0 nfail=0 xids="" skips=""
run() {   # run NAME KIND [ID] -- ARGS...
  local name=$1 kind=$2 id="" log
  shift 2
  if [ "$kind" = xfail ]; then id=$1; shift; fi
  [ "${1:-}" = -- ] && shift
  log=$logs/$name.$((npass + nxfail + nfail)).log
  # every test is bounded (perl's alarm: macOS has no timeout(1)); a hang is a failure, not a wait
  perl -e 'alarm shift; exec @ARGV or exit 127' 300 "$b/drv/$name" "$@" >"$log" 2>&1
  local rc=$?
  if [ "$kind" = xfail ]; then
    if [ $rc -ne 0 ]; then nxfail=$((nxfail + 1)); xids="$xids $name($id)"; echo "drv: XFAIL $name $* ($id, rc $rc)"
    else nfail=$((nfail + 1)); echo "drv: FAIL $name $*: expected to fail until $id is fixed, and it passed (stale expectation)"; fi
  elif [ $rc -eq 0 ]; then npass=$((npass + 1)); echo "drv: pass $name $* | $(tail -1 "$log" | cut -c1-110)"
  else nfail=$((nfail + 1)); echo "drv: FAIL $name $* (rc $rc), last lines of $log:"; tail -15 "$log" | sed 's/^/    /'; fi
}
skip() { nskip=$((nskip + 1)); skips="$skips $1"; echo "drv: SKIP $1: $2"; }

# ---- module D: execution ----
run test_arena pass
run test_tlsf_used pass
run test_exec_mode pass
run test_delta pass
run test_qmd_cost pass -- 20000
run test_submit pass -- $d/reference-submit.txt
run test_qmd pass -- $d/reference-qmd.txt $s/vecadd.sm120.cubin
run test_qmd_hw pass -- $d/reference-hw.txt
run test_qmd_hw pass -- $d/reference-hw-sm86.txt
run test_upload_order pass
run test_ce_route pass
run test_exec_poison pass
# every ring call in the exec poisons on failure (verifier, 2026-11-20): outside submit.c the only ones are exi_ring and
# exi_ring_complete (timeline.c) and the submit path's own (batch.c), which poisons too. test_exec_poison drives two.
ringcalls=$(grep -nE 'tinynv_submit_ring(_complete|_send)?\(' libicuda/src/exec/*.c | grep -v '^libicuda/src/exec/submit.c' |
  grep -vE '^[^:]+:[0-9]+:[[:space:]]*//' |
  grep -vE 'if \(!tinynv_submit_ring(_complete)?\(ex->g\)\) return 0;|ring_async \? tinynv_submit_ring_send')
if [ -z "$ringcalls" ] && grep -q 'int exi_ring(tinynv_exec_t \*ex)' libicuda/src/exec/timeline.c; then
  npass=$((npass + 1)); echo "drv: pass ring-calls | every exec ring call goes through exi_ring or the submit path"
else nfail=$((nfail + 1)); echo "drv: FAIL ring-calls: a ring call that does not poison on failure:"; echo "$ringcalls" | sed 's/^/    /'; fi
run test_submit_fail pass
run test_exec_life pass
run test_tlsf_bounds pass
run test_launch_geometry pass -- $s/vecadd.sm86.cubin
run test_exec_threads pass
run test_null_threads pass -- $s/vecadd.sm86.cubin
run test_gpu_close pass
run test_err_slot pass
run test_qmd_field pass
for c in vecadd.sm86 vecadd.sm90 vecadd.sm120; do run test_cubin pass -- $s/$c.cubin; done
run test_cubin pass -- $s/printf_kernel.sm120.cubin -
run test_api pass -- $s/vecadd.sm86.cubin 0x160
run test_api pass -- $s/vecadd.sm120.cubin 0x380
run test_kernel_attrs pass -- $d/fixtures
run test_elf_abi pass -- $d/fixtures
run test_module_unload pass -- $d/fixtures
run test_num_barriers pass -- $d/fixtures/namedbar.sm120a.cubin
run test_arch_compat pass
# a crafted cubin is refused, never walked or laid out (test_cubin_malformed.c says what each arm patches)
for a in shent offwrap nobits strwrap; do run test_cubin_malformed pass -- $a $d/fixtures/abi8-sm80.cubin; done
for a in addrwrap relocwrap; do run test_cubin_malformed pass -- $a $d/fixtures/abi8-sm80.cubin; done
run test_cubin_malformed pass -- globalwrap $d/fixtures/abi8-sm80.cubin
run test_cubin_malformed pass -- kparam $d/fixtures/abi8-sm80.cubin
for a in relaempty globalnowhere; do run test_cubin_malformed pass -- $a $d/fixtures/abi8-sm80.cubin; done
run test_cubin_malformed pass -- accept $d/fixtures/*.cubin $s/*.cubin
# NVIDIA-built images, not redistributable (macuda's test/fixtures/README.md says where each comes from)
nvf=${ICUDA_NV_FIXTURES:-}
if [ -n "$nvf" ] && [ -f "$nvf/cublaslt-cu128-deviceconstants.sm120.cubin" ]; then run test_global pass -- "$nvf/cublaslt-cu128-deviceconstants.sm120.cubin"
else skip test_global "no cuBLASLt device-constants image (set ICUDA_NV_FIXTURES)"; fi
if [ -n "$nvf" ] && [ -f "$nvf/torch-cu128-unbounded-regs.sm120.cubin" ]; then run test_thread_limit pass -- "$nvf/torch-cu128-unbounded-regs.sm120.cubin"
else skip test_thread_limit "no torch unbounded-register image (set ICUDA_NV_FIXTURES)"; fi

# ---- module C: bring-up ----
run test_mm pass
run test_mm pass -- $d/allocseq-k129.txt
TINYNV_TEST_MMU_VER=2 run test_mm pass
run test_reloc pass -- $s/printf_kernel.sm120.cubin
run test_fwsec_signature pass
run test_open_null pass
# the hash vectors always; the firmware half only with NVIDIA's images (ICUDA_FW_DIR), which are not in this tree
if [ -n "${ICUDA_FW_DIR:-}" ] && [ -d "$ICUDA_FW_DIR" ]; then TINYNV_FW_DIR=$ICUDA_FW_DIR run test_fw pass
else TINYNV_ALLOW_NO_FIRMWARE=1 run test_fw pass; skip "test_fw(firmware)" "the firmware half: no firmware images (set ICUDA_FW_DIR)"; fi
if [ -n "${ICUDA_NORM_CUBIN:-}" ] && [ -f "$ICUDA_NORM_CUBIN" ]; then run test_image pass -- $d/reference-image.txt "$ICUDA_NORM_CUBIN"
else skip test_image "no norm.cubin, the ggml build output it checks against the oracle's reference (set ICUDA_NORM_CUBIN)"; fi
# the recorded boot: the only test that drives dev.c, flcn.c and gsp.c end to end over the replay backend
if [ -n "${ICUDA_TRACE:-}" ] && [ -f "$ICUDA_TRACE.trace" ]; then
  TINYNV_START_RESET=0 TINYNV_FAITHFUL=1 run test_dev pass -- "$ICUDA_TRACE"
  TINYNV_START_RESET=0 run test_dev pass -- "$ICUDA_TRACE"
else skip test_dev "no recorded boot trace (set ICUDA_TRACE to the <prefix> of <prefix>.trace and .blob)"; fi

# ---- glue ----
run test_events pass
run test_witness pass
run test_xport_fail pass

echo "drv: $((npass + nxfail + nfail)) runs: $npass passed, $nxfail expected-fail${xids:+ [$xids ]}, $nfail failed; $nskip skipped${skips:+ [$skips ]}"
[ $nfail -eq 0 ] && [ $npass -gt 0 ]
