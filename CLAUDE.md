# iCuda — Claude Code Project Rules

## Comments Policy

- **No technical comments.** The code is the ground truth; technical comments go stale.
- **Provenance and legal headers only.** Every file ported from an upstream
  (macuda, tinygrad, NVIDIA open-gpu-kernel-modules, nv-uefi-unlocker)
  must carry a header naming the upstream and commit it came from.
  SPDX-License-Identifier, Copyright and redistribution notices stay.
- When adding new code: no comments. When porting: add the provenance header,
  nothing else.

## Build & Test

- Gate: `nice -n 19 make -j2 gate ICUDA_FW_DIR="$PWD/build/firmware"`
- Firmware is never committed; fetch with `toolchain/fetch-firmware.sh`.
- Never commit firmware, CUDA headers, cubins, models or third_party/llama.cpp.

## Git

- Never work directly on main. Use `git worktree add` with a feature branch.
- Merge with `--no-ff`.
- After merge: `git worktree remove` + `git branch -d` immediately.

## Environment

- `nice -n 19`, at most `-j2`.
- No installs, no network except `git push`.
- Docker only through repo scripts (pinned digest, `--pull=never`, `--network=none`).
- Never touch `~/Library/Application Support/icuda/` except through real preflight.
- Never kill or restart the real TinyGPU server
  (`~/.local/libexec/icuda/*`, `/Applications/TinyGPU.app`, launchd `local.icuda.icudad`).
- Never execute `launchd/README.md` shell blocks.
- Never write into the macuda checkout.
