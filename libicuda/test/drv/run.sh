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
fixtures=${DRIVER_FIXTURE_DIR:-build/cuda/driver-fixtures}
s=$fixtures/spike
verifier=toolchain/verify-driver-fixtures.sh
bash "$verifier" required || exit 1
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
resolve_optional() {
  local rc
  optional_path=$(bash "$verifier" optional "$1") && return 0
  rc=$?
  [ "$rc" -eq 3 ] || exit "$rc"
  optional_path=-
}
skip_optional() { skip "$1" "$2 needs ptxas 12.8; supply it with NV_FIXTURES=<dir>"; }
run_optional() {
  local name=$1 fixture=$2 path=$3
  shift 3
  if [ "$path" = - ]; then skip_optional "$name" "$fixture"
  else run "$name" pass -- "$path" "$@"; fi
}

abi_paths=()
optional_cubins=()
for fixture in abi7-sm80.cubin abi7-sm90.cubin abi8-sm120-ptxas12.cubin; do
  resolve_optional "$fixture"
  abi_paths+=("$optional_path")
  if [ "$optional_path" = - ]; then skip_optional test_elf_abi "$fixture"
  else optional_cubins+=("$optional_path"); fi
done
printf_fixture=spike/printf_kernel.sm120.cubin
resolve_optional "$printf_fixture"
printf_path=$optional_path
if [ "$printf_path" != - ]; then optional_cubins+=("$printf_path"); fi

# ---- module D: execution ----
run test_arena pass
run test_tlsf_used pass
run test_exec_mode pass
run test_delta pass
run test_qmd_cost pass -- 20000
run test_submit pass -- $d/reference-submit.txt
run test_qmd pass -- $d/reference-qmd.txt "$s/vecadd.sm120.cubin"
run test_qmd_hw pass -- $d/reference-hw.txt
run test_qmd_hw pass -- $d/reference-hw-sm86.txt
run test_upload_order pass
run test_ce_route pass
run test_exec_poison pass
run test_submit_fail pass
run test_exec_life pass
run test_tlsf_bounds pass
run test_launch_geometry pass -- "$s/vecadd.sm86.cubin"
run test_exec_threads pass
run test_null_threads pass -- "$s/vecadd.sm86.cubin"
run test_shim_api pass -- "$s/vecadd.sm86.cubin"
run test_crash_gate pass -- control
run test_crash_gate pass -- refuse
run test_gpu_close pass
run test_err_slot pass
run test_qmd_field pass
for c in vecadd.sm86 vecadd.sm90 vecadd.sm120; do run test_cubin pass -- "$s/$c.cubin"; done
run_optional test_cubin "$printf_fixture" "$printf_path" -
run test_api pass -- "$s/vecadd.sm86.cubin" 0x160
run test_api pass -- "$s/vecadd.sm120.cubin" 0x380
run test_kernel_attrs pass -- "$fixtures"
run test_elf_abi pass -- --fixtures "${abi_paths[0]}" "$fixtures/abi8-sm80.cubin" "${abi_paths[1]}" "${abi_paths[2]}"
run test_module_unload pass -- "$fixtures"
run test_num_barriers pass -- "$fixtures/namedbar.sm120a.cubin"
run test_arch_compat pass
# a crafted cubin is refused, never walked or laid out (test_cubin_malformed.c says what each arm patches)
for a in shent offwrap nobits strwrap addrwrap relocwrap globalwrap kparam relaempty globalnowhere relinfo0 relinfofar relinfoother; do
  run test_cubin_malformed pass -- "$a" "$fixtures/abi8-sm80.cubin"
done
if [ "${#optional_cubins[@]}" -lt 4 ]; then
  skip "test_cubin_malformed accept" "$((4 - ${#optional_cubins[@]})) cubins need ptxas 12.8; supply them with NV_FIXTURES=<dir>"
fi
run test_cubin_malformed pass -- accept "$fixtures/abi8-sm80.cubin" "$fixtures/attrs-c120.cubin" \
  "$fixtures/attrs-p75v86.cubin" "$fixtures/attrs-p80.cubin" "$fixtures/namedbar.sm120a.cubin" \
  "$s/vecadd.sm86.cubin" "$s/vecadd.sm90.cubin" "$s/vecadd.sm120.cubin" \
  ${optional_cubins[@]+"${optional_cubins[@]}"}
# a wider accept corpus (cubins not in the tree): every file in it must still parse, lay out and relocate
corp=${ICUDA_CUBIN_CORPUS:-}
if [ -n "$corp" ] && [ -d "$corp" ]; then
  cubins=()
  while IFS= read -r f; do cubins+=("$f"); done < <(find "$corp" -type f \( -name '*.cubin' -o -name '*.elf' \) | sort)
  if [ ${#cubins[@]} -gt 0 ]; then run test_cubin_malformed pass -- accept-corpus "${cubins[@]}"
  else skip test_cubin_malformed "ICUDA_CUBIN_CORPUS has no cubins"; fi
else skip test_cubin_malformed "no optional corpus directory (set ICUDA_CUBIN_CORPUS)"
fi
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
run_optional test_reloc "$printf_fixture" "$printf_path"
run test_fwsec_signature pass
run test_open_null pass
run test_gspq pass
run test_gspq pass -- seq
run test_parsers pass
run test_image_bounds pass
run test_mm_bounds pass
run test_bringup_checks pass
# the hash vectors always; the firmware half only with NVIDIA's images (ICUDA_FW_DIR), which are not in this tree
if [ -n "${ICUDA_FW_DIR:-}" ] && [ -d "$ICUDA_FW_DIR" ]; then TINYNV_FW_DIR=$ICUDA_FW_DIR run test_fw pass
else TINYNV_ALLOW_NO_FIRMWARE=1 run test_fw pass; skip "test_fw(firmware)" "the firmware half: no firmware images (set ICUDA_FW_DIR)"; fi
if [ -n "${ICUDA_NORM_CUBIN:-}" ] && [ -f "$ICUDA_NORM_CUBIN" ]; then run test_image pass -- $d/reference-image.txt "$ICUDA_NORM_CUBIN"
else skip test_image "no norm.cubin, the ggml build output it checks against the oracle's reference (set ICUDA_NORM_CUBIN)"; fi
# the recorded boot: the only test that drives dev.c, flcn.c and gsp.c end to end over the replay backend
# (the firmware from ICUDA_FW_DIR, as test_fw: without it test_dev stops after the open and fails unless told to). A
# trace libicuda's recorder wrote (docs/boot-trace.zh-TW.md) is replayed once, under the knobs it was recorded under,
# which test_dev reads from its header; the oracle's trace in both of its modes, as before.
if [ -n "${ICUDA_TRACE:-}" ] && [ -f "$ICUDA_TRACE.trace" ] && grep -q '^# icuda-record v1' "$ICUDA_TRACE.trace"; then
  TINYNV_FW_DIR=${ICUDA_FW_DIR:-} run test_dev pass -- "$ICUDA_TRACE"
elif [ -n "${ICUDA_TRACE:-}" ] && [ -f "$ICUDA_TRACE.trace" ]; then
  TINYNV_FW_DIR=${ICUDA_FW_DIR:-} TINYNV_START_RESET=0 TINYNV_FAITHFUL=1 run test_dev pass -- "$ICUDA_TRACE"
  TINYNV_FW_DIR=${ICUDA_FW_DIR:-} TINYNV_START_RESET=0 run test_dev pass -- "$ICUDA_TRACE"
elif [ -n "${ICUDA_TRACE:-}" ]; then   # asked for a replay and there is nothing to replay: a failure, never a skip
  nfail=$((nfail + 1)); echo "drv: FAIL test_dev: ICUDA_TRACE=$ICUDA_TRACE, but there is no $ICUDA_TRACE.trace"
else skip test_dev "no recorded boot trace (set ICUDA_TRACE to the <prefix> of <prefix>.trace and .blob)"; fi

# ---- glue ----
run test_events pass
run test_witness pass
run test_xport_fail pass
if [ -x "$b/drv/test_tensor_unlock_state" ]; then run test_tensor_unlock_state pass; fi

echo "drv: $((npass + nxfail + nfail)) runs: $npass passed, $nxfail expected-fail${xids:+ [$xids ]}, $nfail failed; $nskip skipped${skips:+ [$skips ]}"
[ $nfail -eq 0 ] && [ $npass -gt 0 ]
