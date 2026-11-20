#!/usr/bin/env python3
# Module C header review (docs/audit/C-bringup.md, "Headers imported with the port"), reproducible.
#
#   python3 docs/audit/C-header-review.py <pinned NVIDIA tree> [--layouts]
#
# The pinned tree is open-gpu-kernel-modules at 81fe4fb417c8ac3b9bdcc1d56827d116743892a5 (570.86.16), the one macuda
# vendors under cuda-shim/libtinynv/third_party/. Run from the repository root.
#
# 1. nv_regs.h: every NV_* name a module C file (libicuda/src/bringup/*.c, *.h) uses, and every nv_regs.h macro that
#    extends it (fields _LO/_HI, values), is looked up among the #defines under src/common/inc/swref/published, PER
#    ARCHITECTURE: Ampere (ampere/ga100, ga102) and Blackwell (blackwell/gb202), each judged from its own headers. A
#    macro is compared by value (integers, and integer + and - expressions, evaluated; otherwise its text without
#    parentheses, spaces, a U suffix or case); a field pair NAME_LO/NAME_HI is compared with the vendor's NAME as "hi:lo". Each name is printed with one verdict per family, so the counts can be
#    checked line by line:
#      MATCH        that family's headers define it with the same value
#      DIFFERS[..]  they define it with another spelling (shown); each is checked by hand in the audit (expressions,
#                   padding, an offset folded onto its engine base) - the script does not evaluate them
#      absent       that family's headers do not define it
#    and for a name neither family defines:
#      ELSEWHERE    another family defines it (named), which is not evidence for either supported card
#      DRIVER-ONLY  no vendor macro of that name anywhere: the driver's own spelling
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

# PER ARCHITECTURE (the second fresh verifier): the vendor's #defines are collected per family directory, and a name is
# judged against the headers of the cards this driver brings up - Ampere (ampere/ga100, ga102) and Blackwell
# (blackwell/gb202) - each separately. A name the vendor spells one way for Hopper and another for Ampere used to count
# as a match on the Hopper spelling; now its Ampere verdict reads from Ampere's headers only. Other families are listed
# for a name neither supported family defines, so a match there is visible as what it is.
#
# The page-table format is the exception, taken where NVIDIA's own resource manager takes it: Ampere's (version 2) from
# pascal/gp100/dev_mmu.h (src/nvidia/src/kernel/gpu/mmu/arch/pascal/kern_gmmu_fmt_gp10x.c) and Blackwell's (version 3)
# from hopper/gh100/dev_mmu.h (.../hopper/kern_gmmu_fmt_gh10x.c), and only the NV_MMU_VER<n>_ names of that version.
# Turing and later override one version 2 field, the compression tag line, from turing/tu102/dev_mmu.h
# (.../turing/kern_gmmu_fmt_tu10x.c): a later source REPLACES an earlier one's value for the same name.
# Under both, first and so overridden by anything chip-specific: the published root's nv_ref.h and nv_arch.h, which
# NVIDIA writes for every chip (NV_PMC_BOOT_0's and NV_PMC_BOOT_42's fields are there).
COMMON = [("nv_ref.h", ""), ("nv_arch.h", "")]
ARCHES = {"ampere": COMMON + [("ampere/ga100", ""), ("ampere/ga102", ""), ("pascal/gp100/dev_mmu.h", "NV_MMU_VER2_"),
                     ("turing/tu102/dev_mmu.h", "NV_MMU_VER2_PTE_COMPTAGLINE")],
          "blackwell": COMMON + [("blackwell/gb202", ""), ("hopper/gh100/dev_mmu.h", "NV_MMU_VER3_")]}
FORMAT_FILES = {p for ds in ARCHES.values() for p, pre in ds if pre}


def defines(paths, prefix=""):
    found = {}
    for path in paths:
        if not os.path.exists(path):
            sys.exit(f"no {path}: the pinned tree is not the one this script was written against")
        out = subprocess.run(["grep", "-rhE", r"^#define NV_[A-Z0-9_]+", path], capture_output=True, text=True).stdout
        for h in out.splitlines():
            m = re.match(r"#define (NV_[A-Z0-9_]+)\s+(.+?)\s*(/\*.*)?$", h)
            if m and m.group(1).startswith(prefix):
                found.setdefault(m.group(1), set()).add(m.group(2).strip())
    return found


per_arch = {}
for a, ds in ARCHES.items():
    per_arch[a] = {}
    for d, pre in ds:
        per_arch[a].update(defines([os.path.join(pub, d)], pre))
others, other_vals = {}, {}
for fam in sorted(os.listdir(pub)):
    if os.path.isdir(os.path.join(pub, fam)) and fam not in ARCHES:
        for n, vals in defines([os.path.join(pub, fam)]).items():
            others.setdefault(n, set()).add(fam)
            other_vals.setdefault(n, set()).update(vals)


def value(v):
    """An integer, or an integer expression of + and - in parentheses (the vendor writes 53:(8-4) for 53:4), as a
    number; a field "hi:lo" as a pair; anything else as its normalised text. Evaluated with ast, never eval."""
    import ast
    def num(t):
        node = ast.parse(t.strip().rstrip("uU"), mode="eval").body
        def ev(n):
            if isinstance(n, ast.Constant) and isinstance(n.value, int):
                return n.value
            if isinstance(n, ast.BinOp) and isinstance(n.op, (ast.Add, ast.Sub)):
                return ev(n.left) + ev(n.right) if isinstance(n.op, ast.Add) else ev(n.left) - ev(n.right)
            raise ValueError(t)
        return ev(node)
    try:
        return tuple(num(x) for x in v.split(":"))
    except (ValueError, SyntaxError):
        return v.strip().rstrip("uU").replace("(", "").replace(")", "").replace(" ", "").lower()


def verdict(vd, name, want, field):
    if name not in vd:
        return "absent"
    return "MATCH" if any(value(want) == value(x) for x in vd[name]) else f"DIFFERS{sorted(vd[name])}"


tot = {a: {"MATCH": 0, "DIFFERS": 0, "absent": 0} for a in ARCHES}
only = elsewhere = elsewhere_differ = 0
for n in names:
    if n.endswith("_HI") and n[:-3] + "_LO" in ours:
        continue   # counted with its _LO
    field = n.endswith("_LO") and n[:-3] + "_HI" in ours
    base, want = (n[:-3], f"{ours[n[:-3] + '_HI']}:{ours[n]}") if field else (n, ours[n])
    vs = {a: verdict(per_arch[a], base, want, field) for a in ARCHES}
    for a, v in vs.items():
        tot[a][v.split("[")[0]] += 1
    if all(v == "absent" for v in vs.values()):
        if base in others:
            elsewhere += 1
            v = verdict(other_vals, base, want, field)
            elsewhere_differ += v != "MATCH"
            print(f"ELSEWHERE   {base} = {want}: not in a supported family's headers; {sorted(others[base])} {v}")
        else:
            only += 1
            print(f"DRIVER-ONLY {base} = {want}")
        continue
    print(f"{'  '.join(f'{a}={v}' for a, v in vs.items()):<40} {base} = {want}")
judged = len(names) - sum(1 for n in names if n.endswith("_HI") and n[:-3] + "_LO" in ours)
print(f"nv_regs.h: {judged} names")
for a in ARCHES:
    t = tot[a]
    print(f"  {a} ({', '.join(d for d, _ in ARCHES[a])}): {t['MATCH']} match, {t['DIFFERS']} differ in spelling, {t['absent']} absent")
print(f"  in neither family: {elsewhere} defined only by another family ({elsewhere_differ} of them differently), "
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
