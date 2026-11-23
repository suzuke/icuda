#!/usr/bin/env python3
"""Compile specific broken variants and require the regular tests to reject each."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
source = Path("core.c").read_text()
mutants = {
    "skip failed readback": ("|| o->disable_and_verify(o->ctx))", "|| (o->disable_and_verify(o->ctx), 0))"),
    "allow a second open": ("c->state != D0_READY || c->terminating || c->creating || c->generation == UINT64_MAX", "c->terminating || c->creating || c->generation == UINT64_MAX"),
    "reopen during create": ("|| c->creating ||", "|| 0 ||"),
    "accept stale generation": ("generation == c->generation;", "generation <= c->generation;"),
    "drop termination": ("c->terminating ? D0_DEAD : D0_READY", "D0_READY"),
    "accept extra selector": ("s == 0 &&", "s <= 1 &&"),
    "range overflow": ("width <= size - off", "width <= size"),
}
with tempfile.TemporaryDirectory(prefix="icuda-d0-mutants-") as temp:
    for label, (old, new) in mutants.items():
        if source.count(old) != 1:
            sys.exit(f"mutant {label}: source pattern not unique")
        variant = Path(temp) / "variant.c"
        binary = Path(temp) / "test"
        variant.write_text(source.replace(old, new))
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I.", str(variant), "core-test.c", "-o", str(binary)], check=True)
        result = subprocess.run([str(binary)], text=True, capture_output=True)
        line = result.stdout.strip()
        match = re.fullmatch(r"d0-core: (\d+) checks run, (\d+) failed", line)
        if result.returncode == 0 or not match or int(match.group(2)) == 0:
            sys.exit(f"mutant {label}: unexpectedly survived: {line}\n{result.stderr}")
        print(f"mutant {label}: rejected; {line}")
print(f"d0-mutants: {len(mutants)} checks run, 0 failed")
