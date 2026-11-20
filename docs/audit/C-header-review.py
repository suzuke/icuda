#!/usr/bin/env python3
# Module C header review (docs/audit/C-bringup.md, "Headers imported with the port"), reproducible.
#
#   python3 docs/audit/C-header-review.py <pinned NVIDIA tree> [--layouts]
#
# The pinned tree is open-gpu-kernel-modules at 81fe4fb417c8ac3b9bdcc1d56827d116743892a5 (570.86.16), the one macuda
# vendors under cuda-shim/libtinynv/third_party/. Run from the repository root.
#
# 1. nv_regs.h: every NV_* name a module C file (libicuda/src/bringup/*.c, *.h) uses, and every nv_regs.h macro that
#    extends it (fields _LO/_HI, values), is looked up among the #defines under src/common/inc/swref/published. A plain
#    macro is compared after normalisation (parentheses, a U suffix, case); a field pair NAME_LO/NAME_HI is compared
#    with the vendor's NAME as "hi:lo". Each name is printed with its verdict, so the counts can be checked line by line:
#      MATCH        the vendor defines it with the same value
#      DIFFERS      the vendor defines it with another spelling; each is checked by hand in the audit (expressions,
#                   padding, an offset folded onto its engine base) - the script does not evaluate them
#      DRIVER-ONLY  no vendor macro of that name: the driver's own spelling (the 11 the audit names)
# 2. --layouts: the structures card-written memory and GSP replies are read through, and the module's own ROM and
#    firmware headers, compiled with the driver's headers: sizeof and the offsets of the fields the code reads. The
#    vendor sizes they are checked against are in the audit (msgqTxHeader 32, GSP_MSG_QUEUE_ELEMENT 48, ...).
import os, re, subprocess, sys, tempfile

if len(sys.argv) < 2:
    sys.exit(__doc__ if __doc__ else "usage: C-header-review.py <pinned NVIDIA tree> [--layouts]")
vend = sys.argv[1]
pub = os.path.join(vend, "src/common/inc/swref/published")
if not os.path.isdir(pub):
    sys.exit(f"no {pub}: give the pinned open-gpu-kernel-modules tree")
src = "libicuda/src"

used = set()
for f in sorted(os.listdir(f"{src}/bringup")):
    if f.endswith((".c", ".h")):
        used |= set(re.findall(r"\bNV_[A-Z0-9_]+", open(f"{src}/bringup/{f}").read()))
ours = {}
for line in open(f"{src}/drv/nv_regs.h"):
    m = re.match(r"#define (NV_[A-Z0-9_]+)\s+(.+?)\s*(//.*)?$", line)
    if m:
        ours[m.group(1)] = m.group(2).strip()
names = sorted({k for k in ours for u in used if k == u or k.startswith(u + "_")})

vd = {}
out = subprocess.run(["grep", "-rhE", r"^#define NV_[A-Z0-9_]+", pub], capture_output=True, text=True).stdout
for h in out.splitlines():
    m = re.match(r"#define (NV_[A-Z0-9_]+)\s+(.+?)\s*(/\*.*)?$", h)
    if m:
        vd.setdefault(m.group(1), set()).add(m.group(2).strip())


def norm(v):
    return v.strip().rstrip("uU").replace("(", "").replace(")", "").lower()


ok = differ = only = 0
for n in names:
    if n.endswith("_HI") and n[:-3] + "_LO" in ours:
        continue   # counted with its _LO
    if n.endswith("_LO") and n[:-3] + "_HI" in ours:
        base = n[:-3]
        want = f"{ours[base + '_HI']}:{ours[base + '_LO']}"
        if base not in vd:
            only += 1; print(f"DRIVER-ONLY {base} (field {want})")
        elif want in {x.replace(' ', '') for x in vd[base]}:
            ok += 1; print(f"MATCH       {base} {want}")
        else:
            differ += 1; print(f"DIFFERS     {base} ours {want}, vendor {sorted(vd[base])}")
        continue
    if n not in vd:
        only += 1; print(f"DRIVER-ONLY {n} = {ours[n]}")
    elif any(norm(ours[n]) == norm(x) for x in vd[n]):
        ok += 1; print(f"MATCH       {n} {ours[n]}")
    else:
        differ += 1; print(f"DIFFERS     {n} ours {ours[n]}, vendor {sorted(vd[n])}")
print(f"nv_regs.h: {ok + differ} compared with the pinned tree: {ok} match, {differ} differ in spelling; "
      f"{only} driver-only names")

if "--layouts" in sys.argv:
    prog = r'''
#include "nv_structs.h"
#include "vbios.h"
#include "flcn.h"
#include <stddef.h>
#include <stdio.h>
#define S(t) printf("%-40s %zu\n", #t, sizeof(t))
#define O(t, f) printf("  %-38s %zu\n", #f, offsetof(t, f))
int main(void) {
  S(tinynv_msgq_tx_header_t); O(tinynv_msgq_tx_header_t, writePtr); O(tinynv_msgq_tx_header_t, rxHdrOff);
  O(tinynv_msgq_tx_header_t, entryOff);
  S(tinynv_msg_element_t); O(tinynv_msg_element_t, checkSum); O(tinynv_msg_element_t, seqNum);
  O(tinynv_msg_element_t, elemCount);
  S(tinynv_msg_header_t); O(tinynv_msg_header_t, length); O(tinynv_msg_header_t, function);
  O(tinynv_msg_header_t, rpc_result);
  S(tinynv_rpc_rm_alloc_t); O(tinynv_rpc_rm_alloc_t, status); S(tinynv_rpc_rm_control_t);
  O(tinynv_rpc_rm_control_t, status);
  S(tinynv_falcon_ucode_desc_v3_t); S(tinynv_bit_header_t); S(tinynv_bit_token_t); S(tinynv_falcon_ucode_table_hdr_t);
  S(tinynv_falcon_ucode_table_entry_t); S(tinynv_falcon_app_if_hdr_t); S(tinynv_falcon_app_if_entry_t);
  S(tinynv_falcon_dmem_mapper_t); S(tinynv_nvfw_bin_hdr_t); S(tinynv_nvfw_hs_header_v2_t);
  S(tinynv_nvfw_hs_load_header_v2_t); S(tinynv_nvfw_hs_load_header_app_t);
  return 0;
}
'''
    with tempfile.TemporaryDirectory() as d:
        c, exe = os.path.join(d, "layout.c"), os.path.join(d, "layout")
        open(c, "w").write(prog)
        inc = [f"-I{src}/../include", f"-I{src}/drv", f"-I{src}/bringup", f"-I{src}/exec"]
        subprocess.run(["cc", "-std=c11", "-D_DARWIN_C_SOURCE", *inc, "-o", exe, c], check=True)
        subprocess.run([exe], check=True)
