#!/usr/bin/env python3


# The pinned tree is open-gpu-kernel-modules at 81fe4fb417c8ac3b9bdcc1d56827d116743892a5 (570.86.16), the one macuda
# vendors under cuda-shim/libtinynv/third_party/.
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
