# Audit: module C (bring-up)

Source: macuda `4dfe821` (`cuda-shim/libtinynv/src`): `dev.c`, `vbios.c`, `flcn.c`, `gsp.c`, `fw.c`, `mmu.c`, `pt.c`,
`image.c`, `sha256.c`, and their headers (`dev.h`, `vbios.h`, `vbios_structs.h`, `fwsec_signature.h`, `flcn.h`, `gsp.h`,
`fw.h`, `fw_layout.h`, `mmu.h`, `cubin.h`, `sha256.h`). `tensor_unlock.c` is out of scope and was not read; `flcn.c:396`
calls it and that call is not assessed. Audited 2026-11-20 against the checklist in [import-plan.md](../import-plan.md).
This was a read-only audit: neither repo was modified.

Callers outside the scope were read only where a finding depends on them, and each such place is named:
`gpu.c` (boot, retry, close), `tinynv.c:322-367` and `:715-745` (boot stages, cudaMalloc), `cubin.c:100-117` (section
table), `pci_tinygpu.c` (what a failed read returns), `include/tinynv_pci.h`.

## What was run (evidence)

- **macuda's offline tests, rebuilt with `-fsanitize=address,undefined -fno-sanitize-recover=undefined`.** They ran in a
  `mktemp` copy of `cuda-shim/libtinynv` (with `third_party` symlinked to the real one). The environment was the
  Makefile's isolating one (`TINYNV_EMERGENCY_BM=0`, `TINYNV_WATCHDOG=0`, `TINYGPU_APP` and `TINYGPU_SERVER_SCRIPT`
  pointing at nonexistent paths), with `TMPDIR` set to a scratch directory. No test opens a socket. Each test that ran
  passed with no sanitizer report:

  | test | result |
  |---|---|
  | test_fw | all checks passed (NIST vectors, pinned hashes, ELF sections of the real images) |
  | test_fwsec_signature | 13 offline cases passed |
  | test_mm | all checks passed |
  | test_mm test/allocseq-k129.txt | 106 mallocs, 106 frees, 1968 launches replayed; all checks passed |
  | test_exec_mode | 170 checks, 0 failed (includes `tinynv_dev_start_reset_rule`) |
  | test_tlsf_used | 113 checks passed |
  | test_elf_abi | 12 checks passed |
  | test_headers | 26 structures, 100 fields, 48 constants against the pinned NVIDIA tree |
  | test_cubin (vecadd sm86, sm90, sm120) | all checks passed, 3 of 3 |
  | test_api (vecadd sm86 0x160, sm120 0x380) | all checks passed, 2 of 2 |
  | test_reloc ../spike/printf_kernel.sm120.cubin | all checks passed |

  **Did not run, for missing fixtures:**
  - `test_dev`, the boot replay: there is no trace at `traces/5090-boot-smoke`. This is the only offline test that drives
    `dev.c`, `flcn.c` and `gsp.c` end to end.
  - `test_image`: needs `../spike/norm.cubin`.
  - `test_global`: needs the NVIDIA-built fixture.

  So **nothing in this audit executed the boot path** (dev/vbios/flcn/gsp) under the sanitizers except through the probes
  below.
- **Server pid.** `pgrep -f "TinyGPU server"` returned 57296 before the first build and 57296 after the last probe.
  Separately, the very first `pgrep` of the session, at orientation and before any build, test or probe, listed
  **49568 and 57296**. Every later call, including the "before" and "after" records, listed only 57296. What 49568
  was is undetermined. It was not this session's own shell: macOS `pgrep` excludes its ancestors unless `-a` is
  given. It was gone before anything was built or run. No probe or test process was left behind. Neither
  the card nor `${TMPDIR}tinygpu.sock` was touched.
- **Seven probe cases in two probe programs, outside both repos** (appendix). They are linked against the sanitizer build of `libtinynv.a`, with no
  device and no socket:

  | probe | input | result |
  |---|---|---|
  | `gsp` | a status-queue record whose header claims 1 MB, inside the 256 KB queue | **ASan heap-buffer-overflow READ** at `gsp.c:296` (`rpc_drain` → `nv_rd_block` on the queue's host pointer), "0 bytes after 262144-byte region" |
  | `place` | a PROGBITS section with `sh_addr` 0xfffffffffffff000 and size 0x2000 | **UBSan pointer overflow** at `image.c:96`: the `memcpy` destination is the image buffer minus 0x1000 |
  | `reloc` | a relocation at offset 0xfffffffffffffffc in a 64-byte image | **UBSan pointer overflow** at `image.c:264`: the 8-byte write lands 4 bytes before the buffer |
  | `elf` | an ELF64 header with `e_shoff` = 2^64 - 28 | **UBSan pointer overflow** at `fw.c:85`: the read starts 4 bytes before the blob |
  | `grow` | a PROGBITS section with `sh_addr` 2^63 | still running after 5 s, then killed. By code reading, the loop is `image.c:67`'s `cap2 *= 2` reaching 0 |
  | `va` | `tinynv_mm_alloc_va(mm, 1ull << 63, 0)` | still running after 5 s, then killed. By code reading, the loop is `mmu.c:162`'s `want <<= 1` reaching 0 |
  | `vawrap` | `tinynv_mm_alloc_va(mm, 0xfffffffffffff001, 0)` | returns success, va 0x1000000000, for a request rounded to 0 bytes |

  Without the sanitizers, the `place` and `reloc` cases are heap writes of attacker-chosen bytes outside the
  allocation, and the `elf` case is a heap read outside it.
- Everything else is by code reading, and each finding says which kind of evidence it rests on.

## Counts

| severity | count |
|---|---|
| critical | 0 |
| high | 4 |
| medium | 9 |
| low | 16 |

**The ranking rule** is the one A-B used. Severity counts the consequence *and* whether today's code reaches it on a
realistic trigger.

- **Critical** means: it can panic the Mac, corrupt the card, or corrupt host memory on a trigger that happens in
  ordinary use, with today's code. None was found.
- **H1 and H2 can have critical consequences.**
  - H1 is a host-memory overrun driven by memory the GPU writes.
  - H2 leaves bus mastering on, with no owner, over a firmware that may be resident.

  They are ranked **high** only because their triggers are narrow:
  - H1 needs corrupted queue memory. That has been seen on this hardware (the 2026-09-21 window loss), but not in every
    run.
  - H2 needs a reset that does not take the write-protected region down.

  Treat both as **must fix before import**.

---

## Critical

None.

---

## High

### H1. The GSP message queues are parsed from GPU-written memory with no bound on any field

- **Where (`src/gsp.c`):**
  - `:169-172` (`rpcq_attach`): `msgSize` and `msgCount` are taken from the queue header and checked only for non-zero.
    Nothing compares them with the 0x40000-byte queue (`:1477`). For the status queue, GSP-RM writes this header.
  - `:289-296` (`rpc_drain`): `mh.length` (u32, from GSP-RM) goes to `malloc(mh.length)` and then to
    `nv_rd_block(view, slot + hdrs, msg, mh.length)`, with no check against the queue's end. A record that wraps the ring
    end is not handled: the read runs linearly past the ring.
  - `:324-326`: the read pointer advances by `ceil(mh.length / msgSize)`. The element header's own `elemCount`,
    `seqNum` and `checkSum` (`nv_structs.h:179`) are never read, so a record whose length disagrees with its element
    count desynchronises the ring silently.
  - `:1811-1812`: `cmd_q.rx_off = stat_q.base + stat_q.tx.rxHdrOff`, a GSP-written u32 used as an offset. It is read at
    `:372` (`init_wait_report`) with no bound.
  - `:223-227` (`rpc_send_record`): `wp` is read back from shared memory. It is not checked against `msgCount`, so
    `ring_len - off` underflows, `first = total`, and the record is **written** at `ring + wp * msgSize`, outside the
    ring.
  - `:224-228`: there is no check against GSP-RM's read pointer, so an unread command can be overwritten (L7).
- **The view is a host pointer.** The queues are host memory (`init_rm_args`, `tinynv_alloc_boot_mem(..., 1, ...)` at
  `:1483`). The TinyGPU backend binds DMA views straight to the mapping (`pci_tinygpu.c:471`, `tinynv_dma_bind_host`).
  So `nv_rd_block` and `nv_wr_block` here are plain loads and stores into this process's memory: a bad offset is a host
  out-of-bounds access, not a refused RPC.
- **Failure scenario.** The 2026-09-21 boot whose card lost and regained its windows left garbage in this queue (the
  comment at `:276-279`; the guard at `:280-285` was added for it). Garbage with a non-zero length makes the next drain:
  - allocate up to 4 GB;
  - read up to 4 GB past a 256 KB mapping, which is SIGSEGV;
  - and then run the crash handler, the A-B C1 path, on a live session.

  A corrupted `writePtr` in our own command-queue header makes the next RPC write a page-sized record past the queue
  allocation, into whatever the allocator placed next.
- **Evidence:** the read overrun was demonstrated (probe `gsp`: an ASan heap-buffer-overflow at `gsp.c:296`, 0 bytes
  past the 262144-byte queue). The write overrun and the `rxHdrOff` read are by code reading.
- **Decision: rewrite** the queue layer as its own module with one validated reader:
  - Snapshot the header once at attach.
  - Require `msgSize == 4096`, `msgCount * msgSize + entryOff <= queue_size`, and `rxHdrOff` inside the header page.
  - Per record:
    - `rp` and `wp` must be below `msgCount`;
    - `elemCount` must be at least 1 and no more than the slots available;
    - `mh.length + sizeof(element)` must be at most `elemCount * msgSize`;
    - a wrapping copy is done in two parts, as the send side already does;
    - the checksum is verified;
    - the sequence number is checked for monotonicity.
  - Refusing a record latches the queue as corrupt; it does not skip.
  - On send, check `wp` and the free slots against the peer's read pointer.
  - The reader takes a byte span and is fuzzed (fuzz target F5).

### H2. A failed open leaves bus mastering on, with nobody to turn it off

- **Where:**
  - `src/dev.c:184` sets `PCI_COMMAND_MASTER | MEMORY` early in `tinynv_dev_early_init`, on every path. `:198` sets it
    again on the one branch where the first WPR2 read was all ones and the second shows a resident firmware.
  - Every later failure in that function returns −1 with mastering still on: `:209`, `:211` (chip id all ones or
    zero), `:253`, `:256` (unknown architecture), `:282-283` (the boot firmware wait), `:292`, `:294-297` (the reset
    left WPR2 up). So do `tinynv_dev_mmu_init` (`:375-379`) and `tinynv_mm_init`.
  - `src/tinynv.c:327-329`: `if (tinynv_gpu_open(...)) return -1;` comes *before* `d->booted = 1` and before `atexit` and
    the signal handlers are installed. So nothing quiesces after a failed open.
- **Failure scenario:** the case `:292-297` names. A previous run left GSP-RM resident, and the warm reset did not tear
  WPR2 down (the comment at `:84-86` records this "three times in one afternoon").
  - The driver resets (`:174`), turns mastering on (`:184`), finds WPR2 still up (`:291-297`), and returns an error.
  - The host application (llama.cpp falls back to CPU) keeps running for minutes. All that time the card has bus
    mastering on and a firmware of uncertain state in it. Its DMA targets are IOVAs from the previous process, now
    unmapped.
  - That is the DART-fault shape A-B describes as the panic class. Only the watchdog's client-gone clear, at process
    exit, ends it.
- **Evidence:** code reading. The ordering is unambiguous; whether a firmware in that state actually issues DMA was not
  determined.
- **Decision: fix.**
  - Bring-up is a transaction. Every exit from `early_init`, `mmu_init`, `mm_init` and the boot stages must leave
    MASTER cleared and read back. Use one `fail:` path that calls quiesce, or set MASTER only once the boot is about to
    hand the card DMA addresses, as late as possible.
  - In iCuda, icudad owns the session. A failed open is reported to icudad, which quiesces.
  - Also keep the failed-open state sticky, as `boot_failed` is today, so a retry does not re-enable mastering
    implicitly.

### H3. Cubin layout and relocation arithmetic is not overflow-safe: heap writes outside the image

- **Where (`src/image.c`):**
  - `:89`: `addr[i] + c->sections[i].size > len` wraps. `len` becomes the wrapped sum, and `:96`
    `memcpy(bytes + addr[i], img + off, size)` writes `size` file bytes at a wild offset.
  - `:99-103`: the section alignment comes from the file. A huge `align` makes `len + pad + s->size` wrap, `grow` sees
    a small `want`, and `:103` copies to `bytes + len` past the allocation.
  - `:123-125` is the same for NOBITS with a declared address.
  - `:64-67` (`grow`): `while (cap2 < want) cap2 *= 2;` never ends for `want > 2^63`, because `cap2` overflows to 0.
  - `:263` and `:269` (`tinynv_image_relocate`): `r->at + 8 > im->len` wraps for `at` near 2^64, and `wr64` or `wr32`
    writes before the buffer. `r->at = addr[t] + r_offset` (`:245`) is never range-checked when it is built.
  - `:316` (`tinynv_cubin_global`): `value + sz > s->size` wraps (L13).
  - The section table these trust comes from `cubin.c:116`, `sec[i].off + sec[i].size > len`, which also wraps. That
    is module D, but `image.c:96` and `:103` copy from `c->img + s->off` on the strength of it.
- **Failure scenario:** any cubin with a crafted `sh_addr`, `sh_addralign` or relocation offset, loaded by
  `cuModuleLoad`, `cuModuleLoadData` or a fatbin. The process gets a heap write of file-controlled bytes at a
  file-controlled offset, or a hang.
  - The cubins in today's binaries are the application's own, which lowers the realistic trigger.
  - But `cuModuleLoad(path)` and JIT caches load cubins from files.
  - And the import plan names cubins as outside data to fuzz.
- **Evidence:** demonstrated:
  - probe `place`: UBSan at `image.c:96`, destination the buffer minus 0x1000;
  - probe `reloc`: UBSan at `image.c:264`, 4 bytes before the buffer;
  - probe `grow`: no exit within 5 s.
- **Decision: fix**, with a small rewrite of `place()` and `relocate()`:
  - Use checked adds (`__builtin_add_overflow`) everywhere.
  - Cap the image (for example 1 GB) and `align` (a power of two, at most 1 MB).
  - Bound `r->at` against the target section's own size when the relocation is recorded.
  - Use `at <= len && len - at >= 8` at apply time.
  - Make `grow` refuse `want` over the cap.
  - Fix `cubin.c:116` in module D.
  - Fuzz the parse, layout and relocate path as one target (F7).

### H4. Two allocators hand out addresses in one GPU address space, and an observed collision is masked, not fixed

- **Where:**
  - `src/gsp.c:1044-1056`: the user address space is "externally owned", and GSP-RM is handed **our** root page table
    (`pd.params.physAddress = g->mm.root_page_table`).
  - `src/gsp.c:834-866`: a 512 MB range is reserved through `tinynv_mm_alloc_va` and its tables are shared with GSP-RM.
  - `src/gsp.c:1231-1241`: the code's own record. Shrinking the 48 MB notifier to a page made `fill_channel_state` fail
    with "mapping 0x1020011000+0x1000: 0x1020011000 is already mapped". It was reverted, and the code says: "The
    boot-memory allocator and the general VA allocator hand out overlapping addresses ... Until then the waste stays."
  - `src/pt.c:295-320` (`range_is_mapped`): this is what caught it.
- **What is going on.** The boot-memory allocator (`mmu.c:219`) hands out no virtual addresses at all. So the only other
  writer of entries in our tree is GSP-RM itself, mapping its own buffers into the shared, externally owned space at
  addresses our TLSF believes are free.
  - This is an inference. The code's comment names a different culprit, and nobody has root-caused it.
  - **Rival causes in this module can produce the same "already mapped" refusal.** The root-cause step should rule out
    each before blaming GSP-RM:
    - a table page left unzeroed, so stale entries survive (M4: `zero_vram` skips silently);
    - valid PTEs left behind by an earlier `map_range` that failed halfway (L11). Today that VA is leaked rather than
      reused, so this needs a path that releases it, and none was found. The L11 unwinding fix must not create one;
    - a corrupted but plausible PDE (M3).
  - Whichever it is, a page-table entry exists for an address the VA allocator would hand out.
- **Failure scenario:**
  - Direction 1, caught: we allocate where GSP-RM already mapped. `range_is_mapped` refuses, loudly (the observed
    case).
  - Direction 2, silent: GSP-RM maps after us over an address we already handed out. It rewrites our entries, and one
    buffer's virtual address then reaches another's memory. That is wrong results or DMA into the wrong buffer.
  - Today's 48 MB pad makes both unlikely only because of where the cursor happens to sit. Any change in allocation sizes
    (a bigger model, another channel, `TINYNV_CE_GROUP`) moves it.
- **Evidence:** the collision is recorded in the code's comment, not reproduced here. The mechanism is by code reading
  and inference.
- **Decision: fix before import (root-cause first).** Find which RM objects map into the client VA space. Then pick one:
  - (a) reserve that range in our TLSF before the first user allocation;
  - (b) give GSP-RM a VA window disjoint from ours, by setting `vaBase` and `vaSize` (`:1039-1040`) and our TLSF range
    so they do not overlap, and say so in one place;
  - (c) keep GSP-RM out of the user tree entirely.

  Add a test asserting the disjointness invariant (test gap 9). Only then remove the 48 MB pad.

---

## Medium

- **M1. The allocators' size arithmetic overflows: a hang under `g_lock`, or success for an impossible size.**
  - Where:
    - `mmu.c:161-162`: `while ((want << 1) <= sz) want <<= 1;` spins forever for `sz >= 2^63`, because `want` becomes 0.
    - `mmu.c:23`, `pt.c:489`, `:543`, `:563`, `:587`, `:594`: `round_up` wraps near 2^64 to 0 or a small value.
    - The caller is `tinynv.c:737`, which passes `n + slack` (itself unchecked) while holding `g_lock`.
  - What happens:
    - `cudaMalloc(1ull << 63)` hangs the process and every thread that takes `g_lock`.
    - A size within 2 MB of 2^64 rounds to 0 and returns a valid-looking pointer with nothing mapped (probe `vawrap`:
      success, va 0x1000000000).
  - Evidence: probes `va` (hang) and `vawrap`.
  - Decision: **fix**. Cap every size at entry, at no more than VRAM size or `va` size, with checked rounding. Return
    OOM, not a pointer.
- **M2. The VRAM size is trusted from one register, and everything below the top is computed from it.**
  - Where:
    - `dev.c:371` reads `vram_size = SCRATCH_GROUP_42 << 20`, and `:379` rejects only 0.
    - The consumers subtract from it without checking: `mmu.c:179` (`vram_size - 256 MB`), `:186`
      (`managed - rest`), `flcn.c:266` (`vram_size - 2 MB`), `gsp.c:1642-1648` (the whole WPR layout).
  - What happens:
    - A failed read returns 0xffffffff (`pci_tinygpu.c:353` for config, and the same sentinel for MMIO), so the size
      comes out as 4 PB.
    - Under 256 MB, `managed` underflows.
    - The allocators then manage memory that does not exist. FWSEC is told to place the FRTS at a nonsense offset, and
      GSP-RM gets a nonsensical WPR layout.
    - The likely result is a boot failure 10-60 s later that names the wrong cause.
  - Decision: **fix**. Bound the value (for example 1 GB up to 256 GB, a multiple of 1 MB, not all ones). Check every
    subtraction against a minimum (`vram_size >= TINYNV_FW_RESERVE_TOP + 2 MB + ptable`).
- **M3. The page-table walk follows table pointers read back from the card.**
  - Where: `pt.c:86-97` (`entry_target`) and `:200` (`level_down`). The child address is decoded from a PDE read
    through BAR1, and nothing checks that it is one of the driver's own table pages.
  - **A failed read fails closed here, not open.** `tg_rd_block` fills 0xff on failure (`pci_tinygpu.c:408`). An
    all-ones entry has bit 0 set, so `tinynv_pt_is_page` answers "a page" (`pt.c:62-67`). `level_down` then refuses
    with "is a page where a table was needed" (`pt.c:195-196`), and `range_is_mapped` reports a clash (`pt.c:303-310`).
    So the transport-failure case is a refusal, not a redirect.
  - What happens: the case that survives is a **plausible-looking** corrupted PDE (bit 0 clear, aperture non-zero,
    arbitrary address). The sources are a stray engine write, a partially landed write after a window loss, or GSP-RM
    writing into the shared tree (H4).
    - Inside the window, the next mapping's PTE writes are redirected to that VRAM address: another buffer, a page
      table, or a context buffer.
    - Outside the window, the server drops the posted write silently (A-B M4), and the mapping is missing with no error.
  - Rank: medium, not high, because the trigger needs memory corruption of a specific shape. The consequence is silent
    corruption of other VRAM.
  - Decision: **fix**. The driver allocates every table outside GSP-RM's reserved range, so it can keep a host-side
    shadow of the tree and never read PDEs back. Failing that, validate every decoded child against the ptable and boot
    regions, and latch on mismatch.
- **M4. Boot images are written into VRAM without checking the window, and "zeroed" memory may not be.**
  - Where:
    - `mmu.c:239-255`: on the VRAM path of `tinynv_alloc_boot_mem` there is no `paddr + sz <= dev->vram.size` check
      before `nv_wr_block`. The explicit VRAM callers are `vbios.c:215` (FWSEC), `flcn.c:251` (booter_load, scrubber)
      and `gsp.c:880` (method buffer).
    - `mmu.c:42`: `zero_vram` silently skips a range outside the window.
    - `mmu.c:45-46`: it also skips when `calloc` fails, and `tinynv_mm_palloc` still returns success (`:69-70`).
  - What happens:
    - On a small-BAR card, a boot image placed past 256 MB is dropped by the server, and the falcon executes zeros. That
      shows up as a "booter_load refused" or halt timeout naming nothing.
    - A page table or root table that should be zero may hold stale PTEs, which the GPU then follows.
  - Decision: **fix**. Refuse out-of-window CPU-initialised allocations, and make the zero flag a contract (fail if it
    cannot be honoured). Zero through a CE or sysmem bounce when it is outside the window.
- **M5. FWSEC's load sizes come from the card's ROM and drive an unbounded loop.**
  - Where:
    - `flcn.c:383-386` and `:533-536` pass `IMEMLoadSize`, `DMEMLoadSize` and the phys/virt bases from the VBIOS
      descriptor (`vbios.c:172`) unchecked.
    - `flcn.c:72`: `for (uint32_t done = 0; done < size; done += 256)` never ends when `size > 0xffffff00`.
    - `vbios.c:195`: `image_len` is never compared with `IMEMLoadSize + DMEMLoadSize`.
  - What happens:
    - A corrupt or hostile descriptor makes the falcon DMA past the FRTS image (VRAM reads of unrelated buffers). The
      boot ROM will probably refuse the signature.
    - The u32 wrap makes the host loop forever: each iteration's wait is bounded, the loop is not.
  - Decision: **fix**. In the parser, require:
    - `IMEMLoadSize + DMEMLoadSize <= image_len`, overflow-checked;
    - both are multiples of 256 and fit the falcon's IMEM and DMEM size (`HWCFG`);
    - the loop runs in u64.

    Keep the rest of `vbios.c` (see verdicts).
- **M6. The register sequencer runs whatever GSP-RM sends, for as long as it says.**
  - Where: `gsp.c:90-105`.
    - Op 0 and op 1 write any 32-bit BAR0 offset. There is no window check here; that is left to the transport (A-B M4).
      On a mapped backend it is `ptr[off/4]`, `tinynv_pci.h:75-80`.
    - Op 3 sleeps up to 4294 s per operation.
    - Op 2 polls 10 s per operation, and the number of operations is bounded only by the record length.
    - `rpc_wait`'s deadline (`:426-457`) is checked between drains, not inside one.
  - What happens: one malformed sequence (corrupted queue, H1) stalls the boot for hours inside a "60 s" wait. With a
    mapped BAR0 it can also access far outside the BAR.
  - Decision: **fix**.
    - Bound the offset against BAR0's size.
    - Cap each delay (for example 100 ms, NVIDIA's own sequencer uses microseconds).
    - Give the whole sequence a budget that is part of the caller's deadline.
    - Refuse anything over it as a corrupt request.
- **M7. The all-ones sentinel is read as data in success checks (dependence on the transport).**
  - Where. Every register and config access returns `uint32_t` and every write is `void` (`tinynv_pci.h:21-22`,
    `:53-54`), and a failure reads 0xffffffff. Places where that passes a check it should fail:
    - `flcn.c:391`: "WPR2 placed" is any non-zero value.
    - `flcn.c:431`: "GSP core running" is any value with `ACTIVE_STAT` set.
    - `dev.c:94-107`: if the vendor/device snapshot `vd` was read as all ones, `warm_reset`'s "came back" check passes at
      once, and the function reports a successful reset that it did not observe.
      - With reads still failing, the BAR loop compares all ones with all ones (`:112`) and writes nothing.
      - Writing 0xffffffff (BAR sizing values) needs the snapshot reads to fail and the later reads to succeed. That
        happens with an intermittent transport.
    - `gsp.c:93`: op 1 read-modify-write on a failed read writes all ones under the mask.
    - By contrast, `pt.c:47-53` fails closed on all ones (see M3), and the VBIOS walk refuses a 0xff ROM.
    - `tinynv_wait_reg` (`dev.c:36-44`) never consults transport loss. On a dead server it spins hot for its whole
      timeout (5-10 s per wait, dozens of waits in a boot), then reports "register read 0xffffffff". The only wait that
      checks is `rpc_wait` (`gsp.c:429`).
  - Decision: **fix with the transport rewrite**. Bring-up uses a checked accessor (`rd(d, off, &v)` returning a latched
    status), every wait loop returns on loss with the loss as its message, and success checks compare against the exact
    expected value, not "non-zero".
- **M8. The firmware ELF reader's bound checks overflow (latent behind the hash pin).**
  - Where: `fw.c:83` (`off + width > b->size`), `:103-104` (`strtab_off + strtab_size`), `:116` (`off + size`). Every
    offset is a u64 from the file.
  - What happens: a crafted `e_shoff` or section offset passes the check after wrapping. Then the reader runs before the
    blob (probe `elf`: UBSan at `fw.c:85`, 4 bytes before), or it returns `*out` pointing outside the blob, and the
    caller copies megabytes from it (`gsp.c:1575`, `flcn.c:299`).
  - Today every caller loads through `tinynv_fw_load` with a pinned SHA-256 before parsing (`flcn.c:287`, `gsp.c:1551`),
    so the file is NVIDIA's.
  - Decision: **fix**. Use checked arithmetic, `e_shentsize >= 40/64`, and `EI_CLASS`/`EI_DATA` validated, then fuzz it
    (F2). The pin is the right policy and stays, but the parser must not depend on it.
- **M9. RPC replies are accepted whatever their length, and RM's status is not enforced.**
  - Where: `gsp.c:518` (params are copied back only if the reply is long enough; otherwise they are silently left as
    sent), `:523`, and `:545-549`, `:568-570` (a non-zero RM status is printed and ignored, documented as deliberate).
  - What happens: a short reply to `GET_DEVICE_INFO_TABLE`, `KGR_GET_CONTEXT_BUFFERS_INFO` or `KGR_GET_INFO` leaves the
    caller's zeroed struct in place. Then:
    - `nengines` is 0, and the channel lands on runlist 0;
    - the context buffer sizes are 0 plus `0x40000`;
    - the GR geometry is 0.

    The boot then "succeeds" with wrong values. Only `GET_WORK_SUBMIT_TOKEN` guards with a sentinel (`:1404`).
  - Decision: **fix**. A reply must be exactly `head_len + params_len` for these calls, or a refusal. RM status becomes
    fatal per call, starting with the boot-critical ones (root, device, subdevice, vaspace, channel, promote), keeping a
    per-call allow-list for the ones known to return non-zero harmlessly (measured first, as the comment asks).

## Low

| id | where | finding | decision |
|---|---|---|---|
| L1 | vbios.c:127, :150, :155 | `IMEMLoadSize + InterfaceOffset` (and `+ cmd_in_buffer_offset`, `+ PKCDataOffset`) is computed in u32 and can wrap before widening; the later bound check then accepts a wrong in-bounds offset (mis-patch, not overrun) | fix (widen first) |
| L2 | flcn.c:237-240 | booter `code_off`/`code_sz`/`data_off`/`data_sz` not checked against `bh.data_size` before driving falcon DMA (hash-pinned input) | fix (cheap, same parser) |
| L3 | flcn.c:347-350 | the FSP's reply to the chain of trust message is discarded unread; a refusal shows up only as the 10 s lockdown timeout with no reason | fix (decode the NVDM status) |
| L4 | dev.c:97-98, :183-184, :197-198, :344-345 | `cfg_read(COMMAND, 2)` failing returns 0xffffffff; `cmd & ~MASTER` / `cmd \| MASTER \| MEMORY` then writes 0xfffb/0xffff into COMMAND (the bug `tg_quiesce` documents, A-B L14) | fix |
| L5 | dev.c:376-377 | `bar_unmap(mmio)` then a failing `bar_map` leaves `d->mmio` zeroed (`tg_bar_unmap` memsets it), so any later register access calls a NULL `rd32` | fix (map the new window before dropping the old) |
| L6 | dev.c:111-115, :315-316 | `warm_reset` restores BARs without reading them back; `restore_decode` rewrites BARs low-then-high while decode may be on | fix (decode off, write, read back, then decode on) |
| L7 | gsp.c:222-228 | `rpc_send_record` never checks free space against GSP-RM's read pointer, and a record larger than the ring is not refused | fix (part of H1) |
| L8 | gsp.c:829-830 | `engineName[16]` printed with `%-16s`; GSP-RM need not terminate it | fix (`%.16s`) |
| L9 | gsp.c:1269-1270 | `hObjectBuffer`/`hUserdMemory` truncate a physical address to 32 bits unchecked (`hObjectError` is checked at :1265) | fix |
| L10 | mmu.c:259-264; gpu.c:40-54 | `tinynv_free_boot_mem` never returns VRAM to the allocator; each boot retry (up to 6, gpu.c:64) leaks FWSEC, booter and method buffers | fix |
| L11 | pt.c:506, :540, :569-582; gsp.c:975, :1357, :1371; tinynv.c:737-741 | on `map_range` failure the vmap is returned populated and the callers drop it, which leaks VA and physical memory and leaves partially written PTEs; the host path also leaks the DMA buffer and VA on `alloc_va` or `calloc` failure | fix (unwind inside the allocator) |
| L12 | pt.c:223-226, :169-196 | a sub-page size or unaligned vaddr descends past the leaf, writes a PDE-format entry into a leaf slot, then fails; unreachable today (every caller rounds) | fix (assert page alignment at entry) |
| L13 | image.c:196, :233; :59; :316 | error returns leak `addr`, `bytes` and relocs; `constbank_of` signed overflow on a long digit run (UB); `cubin_global` `value + sz` wraps | fix |
| L14 | fw.c:48-59 | `fseek`/`ftell` unchecked, no size cap before the full read, a NULL `sha256_hex` silently skips the pin, path truncation unchecked | fix (make the hash mandatory in the signature) |
| L15 | dev.c:39-41, :54-58; flcn.c:340-344; pt.c:344-349; gsp.c:164-166, :426-457, :1862-1869 | every wait is a hot spin with no backoff: a round trip per iteration over RPC; on a mapped backend a core at 100% and continuous bus reads | fix (poll interval, with the deadline kept) |
| L16 | gsp.c:1817-1818 | `TINYNV_INIT_TIMEOUT=inf` passes `atof > 0`, making the start-up wait unbounded; flcn.c:503-512 calling `unload_prepare` twice leaks `f->unload.fw` | fix (clamp; free before re-parse) |

---

## Checklist coverage, per file

| checklist item | dev.c | vbios.c | flcn.c | gsp.c | fw.c | mmu.c | pt.c | image.c | sha256.c |
|---|---|---|---|---|---|---|---|---|---|
| outside lengths, offsets, counts validated, overflow-safe | M2 (vram), L4 | good (`rom_get`, signature bounds); L1, M5 (load sizes) | M5, L2 | **H1**, M6, M9 | M8, L14 | M1, M2 (consumer) | M1, M3 | **H3**, L13 | n/a (no outside lengths) |
| error paths fail closed, release in order | **H2** | good (frees on every path) | good order in unload; L16 | `sensors_init` undo good; boot order in gpu.c good (reset before free) | good | M4 (zero not honoured), L10 | L11 | L13 | n/a |
| signal-handler safety | not reached from handlers except `tinynv_dev_quiesce` (A-B) | n/a | `tinynv_flcn_fini` frees (A-B H3) | `tinynv_gsp_fini` frees (A-B H3) | n/a | n/a | n/a | n/a | n/a |
| threads: shared state locked or atomic | single-threaded bring-up | same | same | `clash_*` statics at pt.c:292 are written unlocked; the boot is single-threaded | `pthread_once` for the root: good | VA ledger statics (mmu.c:79-82) unlocked; callers hold `g_lock` | under `g_lock` via callers | pure | pure |
| fds | n/a | n/a | n/a | n/a | `fopen` not O_CLOEXEC (no spawn between open and close; acceptable) | n/a | n/a | n/a | n/a |
| no UB | ok | ok | ok | `(const uint32_t *)(msg + hdr)` at :79 only feeds `memcpy`: ok | M8 | ok | ok | H3 (pointer overflow), L13 (signed overflow) | ok |
| every wait bounded, with a message | bounded (10 s); M7 (no loss check), L15 | n/a | bounded except **M5** loop; L15 | bounded except **M6** and L16; good messages | n/a | n/a | `mmu_invalidate` bounded 1 s, fails closed (wedge): good | n/a | n/a |

## The requested cross-cuts

### Data read from the card or from firmware files

| source | trust today | reader | state |
|---|---|---|---|
| VBIOS ROM (1 MB over BAR0) | none (not signed for us) | `vbios.c` | walk is fully bounds-checked (`rom_get`, 64-image cap, signature selection in `fwsec_signature.h` checks `index < count` and the end against both block and ROM); gaps are L1 and M5 |
| fuse register for signature choice | none | `vbios.c:183` | all ones gives `version 32`, which is refused: good |
| FMC, GSP-RM, bootloader, booters, scrubber | SHA-256 pinned before parse (`fw.c:66`) | `fw.c` ELF, `flcn.c:193-244`, `gsp.c:1595-1605` | bootloader and booter headers checked with u64 sums: good; the ELF reader (M8) and the booter app offsets (L2) are not |
| GSP status queue | none | `gsp.c:158-340` | **H1** |
| RPC reply payloads | none | `gsp.c:488-526` and callers | M9; `fault_report` clamps `count` and `numSMsToRead`: good |
| cpu sequencer requests | none | `gsp.c:65-146` | header and word bounds good (`NEXT`); M6 |
| PDEs read back | none | `pt.c` | M3 |
| VRAM size, WPR2 | none | `dev.c:371`, `tinynv.c:349-350` | M2; `tinynv_mm_check_fw_carveout` refuses nonsense WPR2 values: good |
| cubins | none | `image.c` (+ `cubin.c`) | **H3** |

### Error paths during bring-up

- **Good, keep:**
  - `gpu.c:40-54` `unmake_boot` does reset first, then frees, which is the right order.
  - `tinynv_gpu_close` (`gpu.c:145-166`) does unload, then quiesce, then free, with the reasoning written down.
  - `tinynv_vmap_free` (`pt.c:421-468`) leaks and wedges rather than recycling memory after an unacknowledged
    invalidate.
  - The `vbios.c` and `flcn.c` frees are complete.
- **Not good:**
  - H2: a failed open has no owner.
  - M4: zero is not a contract.
  - L10, L11: leaks on failure.
  - `tinynv_gpu_boot_firmware`'s non-timeout failure returns with GSP-RM possibly running and DMAing into the queues.
    That is safe only because the queues stay allocated until `gpu_close`, which atexit runs (`booted` is set by then).
    Note the dependency: if a later change frees boot memory on failure without quiescing first, it becomes the
    2026-09 DART shape.

### Waits on the microcontrollers

| wait | where | bound | says what it waited for | notes |
|---|---|---|---|---|
| boot firmware (GFW) | dev.c:51-60, :282 | 10 s | yes (mask and scratch) | M7 |
| reset comes back | dev.c:105-107, :349-351 | 10 s | yes | M7 (`vd` all ones) |
| falcon DMA queue, drain | flcn.c:61-80 | 5 s, 10 s per wait | yes | **M5** (outer loop) |
| scrub, halt, core select | flcn.c:112, :89-92, :120 | 10 s | yes | |
| FSP reply | flcn.c:338-345 | 10 s | yes (head and tail) | L3 |
| FSP lockdown release | flcn.c:471-473 | 10 s | yes | |
| queue attach | gsp.c:162-168 | 60 s | yes | L15 |
| RPC reply and start-up | gsp.c:416-479 | 10 s / 60 s / env | yes, with a diagnostic report | **M6**, L16 |
| sequencer poll and delay | gsp.c:95-106 | 10 s per poll; delay **unbounded per op** | yes / no | **M6** |
| GSP-RM halt on unload | gsp.c:1860-1869 | 10 s | yes | |
| MMU invalidate | pt.c:343-349 | 1 s | yes; caller wedges | good |
| chain-of-trust halt | gpu.c:125-126 (outside scope) | 5 s | yes | |

### Page-table construction: do mappings cover only the intended buffers?

- **Correct by construction for the driver's own allocations:**
  - The VA comes from the TLSF.
  - The walk descends until one entry covers no more than what is left, at an aligned VA and PA (`pt.c:223`).
  - Runs never exceed the remaining size (`pt.c:235-236`).
  - `range_is_mapped` refuses an overlap before writing, and looks under tables left behind (`pt.c:295-320`).
  - Unmap clears entries before the invalidate, and the invalidate is waited for.
  - `map_range` refuses a range list whose total differs from `size` (`pt.c:354-357`). That is what makes a short DMA
    page list from the server (A-B M3) fail rather than map a partial buffer.
  - `test_mm` exercises awkward sizes and a real allocation sequence, and passes under ASan.
- **Where it can still map the wrong thing:**
  - H4: a second writer in the same tree.
  - M3: following read-back PDEs.
  - M4: tables left unzeroed.
  - M1: a size that wraps maps nothing but returns success.
- **The 128-bit dual entries are written valid-half-last (`pt.c:55-59`).** That is correct over the socket. Over a
  mapped BAR the two 8-byte stores need a store barrier between them to keep that property (A-B M8).

### Dependence on the transport

Bring-up assumes every call succeeds; nothing in scope checks a write. The specific assumptions the rewrite must
replace:

1. A read's failure is all ones, and code must spot it by value (M7). That is wrong for half the checks above.
2. Writes always land. FWSEC and booter images (M4), PTEs (`pt.c:57-58`) and `mmu_invalidate`'s trigger are posted
   with no status, so a dropped write appears as a later timeout.
3. `nv_rd_block` on failure fills 0xff (`pci_tinygpu.c:408`). The VBIOS walk then fails cleanly (good). The PDE reader
   then sees "a page where a table was needed" and refuses (good, by accident of bit 0 rather than by design; M3).
4. Only `rpc_wait` consults `tinynv_gpu_note_transport`. Every other wait burns its full timeout on a dead server.
5. Window bounds (BAR0 offsets from GSP-RM, BAR1 offsets from the allocators) are left to the server (A-B M4). Under a
   mapped backend, nothing bounds them.

The interface A-B recommends (`icd_bar_ops` returning status, an `icd_dev_ops.state()` latch, a deadline per call)
covers all five, provided bring-up is ported to propagate the status rather than wrapping it back into `uint32_t`.

---

## Per-file verdicts

| file | verdict | one-line reason |
|---|---|---|
| src/dev.c (+ dev.h) | **keep, fix** (H2, M2, M7, L4-L6) | the hard-won policies are right and tested (all ones vs zero, polling for identity after reset, `start_reset_rule`, refusing a live WPR2); the open is not a transaction and the accessors trust the sentinel |
| src/vbios.c (+ vbios.h, vbios_structs.h, fwsec_signature.h) | **keep** (fix L1, add M5's load-size check) | the best-validated parser in scope: every read through `rom_get`, a capped walk, fuse-matched signature with full bounds; make the parse pure (ROM bytes in) so it can be fuzzed |
| src/flcn.c (+ flcn.h) | **keep, fix** (M5, M7, L2, L3, L16) | the falcon and FSP sequences are NVIDIA's and the unload's ordering is correct; validate descriptor sizes and stop treating "non-zero" as success |
| src/gsp.c (+ gsp.h) | **rewrite the queue layer** (H1, M6, L7) as a separate validated module; **keep, fix** the object-tree and boot code (H4, M9, L8, L9) | the message-queue reader is the one place card-written memory is parsed with no bounds; the RPC sequence, WPR layout and diagnostics are valuable and stay |
| src/fw.c (+ fw.h, fw_layout.h) | **fix** (M8, L14) | keep the loader policy verbatim (no cwd, pinned hash, refusal names both hashes, `fw_layout.h`'s static assert); rewrite the 30-line ELF reader with checked arithmetic |
| src/mmu.c (+ mmu.h) | **keep, fix** (M1, M2, M4, L10) | the region split, the firmware carveout check and the wedge rule are sound; size arithmetic and the zero contract are not |
| src/pt.c | **keep, fix** (M1, M3, L11, L12); H4 belongs to its ownership model | the walk, the overlap check and the fenced, waited unmap are correct and tested; add a host-side shadow so the tree is never read back |
| src/image.c (+ cubin.h) | **fix** (H3, L13) | the layout logic (declared addresses, NOBITS appended, absolute zero for undefined symbols) is right and oracle-checked; every addition needs an overflow check; fuzz with cubin.c |
| src/sha256.c (+ sha256.h) | **keep** | straightforward FIPS 180-4, checked against NIST vectors in test_fw (passes under ASan/UBSan); no outside lengths beyond `size_t` |

---

## Fuzz plan

Homebrew LLVM libFuzzer, one target per parser, each with `-fsanitize=address,undefined`. Each harness asserts:
termination within a step budget, no access outside the input, and that refusal is the only alternative to a result
satisfying the invariants listed.

| # | target | harness input | refactor needed | invariants checked | seeds |
|---|---|---|---|---|---|
| F1 | VBIOS FWSEC | ROM bytes (up to 1 MB), then a 4-byte fuse value and an 8-byte FRTS offset taken from the tail | split `tinynv_vbios_fwsec_frts` into a pure `fwsec_parse(rom, len, fuse, frts, &desc, image, sb)` with no gpu and no allocation in VRAM | every patched offset inside `image_len`; `IMEM + DMEM <= image_len` (M5); signature slice inside the block | ROM dumps from the 3060 and the Ada card, plus minimal synthetic ROMs built from `vbios_structs.h` |
| F2 | firmware ELF | arbitrary bytes; the section name chosen from {`.fwimage`, `.fwsignature_ga10x`, `image`, `hash`, `signature`, `publickey`} by the first byte | none (`tinynv_elf_section` is pure) | `*out .. *out+len` inside the blob | the FMC and GSP-RM images' first 64 KB plus their section tables, truncated at random |
| F3 | booter container | arbitrary bytes | split the parsing half of `flcn_parse_booter` (after `tinynv_fw_load`) into `booter_parse(bytes, len, &out, image)` | the patch slot, signature and app code/data inside the payload (L2) | booter_load, booter_unload, scrubber |
| F4 | bootloader container | arbitrary bytes | lift `init_boot_binary_image`'s header check into a pure function | `data` and descriptor inside the file | the three bootloader images |
| F5 | GSP status queue | a 256 KB queue snapshot (header + slots) plus `rp` and `wp` | the rewritten queue reader from H1 takes `(span, rp, wp, callback)` | no read outside the span; at most `msgCount` records per drain; `rp` advances by `elemCount`; a corrupt record latches | queues captured from a recorded boot (`tools/nv_trace.py`), plus a synthetic ring with wrapped records |
| F6 | cpu sequencer | message bytes (40-byte header + ops) | `run_cpu_seq` against a fake device that records ops and has a virtual clock | BAR0 offsets inside the window; total virtual time inside the budget (M6); no read past the message | the 3060's recorded sequence request |
| F7 | cubin load path | cubin bytes plus a kernel-name selector | none: `tinynv_cubin_parse` → `tinynv_cubin_image(with_bytes=1)` → `tinynv_image_relocate(va)` → `tinynv_cubin_global` for every OBJECT symbol | no write outside `bytes`; `len` at most the cap; every reloc inside the image | `../spike/*.cubin`, `test/fixtures/abi*`, `attrs*`, the longname cubin, the torch and cuBLASLt fixtures where present |
| F8 | allocator arithmetic | a sequence of `(op, size, align)` triples | a fake `tinynv_pci_t` with BAR1 and DMA backed by host memory | termination (M1); a returned allocation covers at least the requested size or the call refused; no VA handed out twice | `test/allocseq-k129.txt` |
| F9 | page-table model | a sequence of map/unmap ops on a fake VRAM | as F8, plus a reference model | the GPU-visible translation of every page equals the model's; injected PDE corruption is detected (M3) | the same |
| F10 | sha256 | arbitrary bytes | none | equals CommonCrypto `CC_SHA256` (differential) | low priority |

Order: F5, F7 and F2 first (they parse data with the least trust, or code that runs in a live process). Then F1 and F6.
Then F8 and F9, which guard the resource model, not a parser.

## Test gaps (behaviour the tests in `libtinynv/test` do not cover)

(red) marks a test that fails on the macuda code, shown by a probe or by direct reading.

1. `gsp_queue_corrupt_length` (red, probe `gsp`): a status record whose length runs past the queue. It must be refused
   and latched, with no read outside the queue.
2. `gsp_queue_bad_header`: `msgSize`/`msgCount`/`rxHdrOff` out of range, `elemCount` 0 or mismatched, a bad checksum,
   a wrapped record. Each one is refused, or read correctly for the wrapped record.
3. `gsp_cmdq_bad_writeptr` (red): our own `writePtr` corrupted to `>= msgCount`. The send refuses; no write outside the
   ring.
4. `gsp_cpu_seq_limits` (red): a delay op of 0xffffffff µs, a poll op repeated 10,000 times, an op 0 at offset
   0xfffffffc. Each is refused within the caller's deadline.
5. `open_failure_quiesces` (red): `tinynv_dev_early_init` against the replay or a fake backend that leaves WPR2 up after
   the reset. After the failure, COMMAND has MASTER clear, confirmed by read-back.
6. `cubin_wrapping_addr`, `cubin_huge_align`, `reloc_wrapping_offset`, `cubin_addr_past_2_63` (red, probes `place`,
   `reloc`, `grow`): each one is refused, with no write outside the image and no hang.
7. `alloc_huge_sizes` (red, probes `va`, `vawrap`): `tinynv_mm_alloc_va` and `tinynv_mm_alloc_buffer` with 2^63 and
   2^64 - 1. Each returns OOM promptly; none succeeds.
8. `vram_size_bounds`: `SCRATCH_GROUP_42` reading all ones, 0x80 (128 MB), and 0. Each open is refused with that
   reason.
9. `va_disjoint_from_rm` (H4): after the boot (replay or card), every PTE in the user tree belongs to a range the TLSF
   handed out, or to the reserved 512 MB range. A shrunken notifier boots.
10. `pde_readback_corrupt` (M3): a fake VRAM where one PDE is corrupted between two mappings. The second mapping
    refuses, or rebuilds from the shadow; no PTE is written outside the ptable region.
11. `boot_image_outside_window` (M4): a small BAR1 and a pa region whose next allocation is past it. `alloc_boot_mem`
    refuses; `palloc(zero=1)` refuses rather than skipping.
12. `fwsec_desc_sizes` (M5): a VBIOS whose descriptor has `IMEMLoadSize` 0xffffff80 or `IMEM + DMEM > image_len`. The
    parse refuses.
13. `elf_wrapping_offsets` (red, probe `elf`): `e_shoff`, `sh_offset` and `sh_size` that wrap. Each is refused.
14. `transport_lost_during_wait` (M7): the transport latches loss in the middle of `tinynv_wait_reg`, `kfsp_send_msg` and
    `mmu_invalidate`. Each returns within one poll interval, naming the loss.
15. `allones_is_not_success` (M7): a fake device that answers every read with 0xffffffff. `flcn_vbios_init_hw` must not
    pass the WPR2 or `ACTIVE_STAT` checks, and `warm_reset` must not report "came back".
16. `rpc_short_reply` (M9): a reply shorter than `head + params` to `GET_DEVICE_INFO_TABLE`. The call fails.
17. `boot_retry_leaks` (L10): six `unmake_boot` rounds against the replay. The VRAM allocator's used count returns to
    its first-boot value.
18. `map_failure_unwinds` (L11): `map_range` failing halfway (ptable region exhausted). No VA, physical or DMA memory
    is leaked, and no PTE stays valid.
19. Fixtures: put a recorded boot trace (`traces/5090-boot-smoke`, plus a 3060 trace) and `norm.cubin` where CI can
    reach them. Without them `test_dev` and `test_image` say SKIP, and the boot path has no offline test at all.

---

## Status after the module C work (branch feat/module-c)

One row per finding: what was done, and the test that was red before the fix and is green after it (`make test`,
`libicuda/test/drv/run.sh`, module C section). "Card" names what only a run on the card can confirm.

| ID | Status | Red-to-green test | Card |
|---|---|---|---|
| H1 | **fixed (rewritten)**: `bringup/gspq.c` holds the queue rules (NVIDIA 570.86.16 `msgqRxLink`, `msgqTxGetFreeSpace`, `GspMsgQueueReceiveStatus`); every header field, pointer, element count, length, checksum and sequence number is checked on a private copy before use; the pointers this side owns are kept, never read back; a corrupt queue latches the session `ICD_ST_LOST`. The literal probe still reproduces on macuda 4dfe821 (ASan heap-buffer-overflow, `rpc_drain gsp.c:296`); in iCuda the same record read past the queue allocation, which test_gspq sees through a window with slack | test_gspq (28 of 65 checks red before) | checksum and sequence enforcement were never exercised by a recorded boot (the old reader never read the element header); the firmware is 570.144, the source tree 570.86.16 |
| H3 | **fixed** in image.c (cubin.c is module D's and is not relied on): every section's bytes inside the file, every declared address + size and every appended offset checked against a block bound (1 GB then; since the merge with module D, the reader's `TINYNV_CUBIN_IMAGE_MAX`, 256 MiB) before it is added, alignment zero or a power of two up to 1 MB, `grow` capped, a relocation's 8 bytes checked inside the block when the image is built and again when it is applied (no wrap), the symbol, relocation and string tables inside the file, `cubin_global`'s value + size without a wrap, `constbank_of` without overflow. No shared reader was needed, so nothing went under `common_rd/`. Analyzer finding C-SA4 (rd32) no longer reported, baseline line deleted | test_image_bounds (10 cases: on the unfixed file 2 hang, 6 are ASan/UBSan reports, 2 accept the bad input; the control passes on both) | |
| H3 (follow-up) | two reports from module D's verifier against the base image.c, both already closed by the H3 rewrite (D's crash input, `.rela` with r_offset 2^64 - 8 in vecadd.sm90.cubin, parses, lays out and relocates cleanly on 06ef061+), now closed explicitly as well: a relocation target is never section 0 (a section called just `.rela` names "", the null section's name) nor a section that is not placed, and a relocation writes 8 bytes inside its target section as placed, not merely inside the block; an empty first PROGBITS section forms no NULL + 0 | test_image_bounds reloc_null_target (on 06ef061^: relocation kept, UBSan pointer overflow at image.c:269, D's line; on 06ef061+: the relocation against section 0 still kept), reloc_past_its_section (red: a write at the end of `.text.k` landed in the next section), empty_first_progbits (on 06ef061^: UBSan "applying zero offset to null pointer" at image.c:108, D's line; green since H3) | |
| H3 (verifier, a25e58a) | **the rule: a loaded kernel never comes out silently wrong.** An inconsistent or ambiguous cubin is refused; a relocation is skipped only when its target is unambiguously not loaded (logged once per image). (1) Targets are resolved by index (`sh_info`), whose name must match the relocation section's own; without a usable `sh_info`, by name, where exactly one section may have it (introduced by a4e9414: the first of two `.nv.constant3`s won and the placed bank's relocations were dropped). (2) Refused, not ignored: a symbol in an unplaced section, an empty NOBITS section, past its section's end or with a special index; a relocation section whose `sh_link` is not a symbol table, or whose target exists nowhere; two placed sections that overlap (a declared NOBITS over `.text.k`), in the image and in the global lookup. (3) Every byte of the image no section fills is zero: `grow()` zeroed only past the length it was handed, and the first call is handed the whole declared length, so gaps and declared NOBITS data went to the device as heap. A skip also requires that exactly one section has the target's name, on the `sh_info` path too (an `sh_info` naming the unplaced of two `.nv.constant3`s is refused). `.eh_frame` is the one kept exception: the oracle skips its relocations although it is PROGBITS (unwinding data, which nothing on the device reads); the skip is logged and comes after the target and symbol-table checks, so a `.rela.eh_frame` whose `sh_info` names `.text.k` is refused. **Validated** on every cubin on this machine outside the repo: the 12 fixtures and the other on-disk cubins (57 files, 275 kernels), and the 208 cubins in macuda's ggml sm_86 fatbins (10,229 kernels): none refused by image.c (4 of the ggml cubins hold no kernel and are refused by the reader, as before) | test_image_bounds dup_name_target (its two later arms, the unplaced twin by `sh_info` and `.rela.eh_frame`, red on 43edf97), sym_not_in_image, reloc_section_broken, sections_overlap (each red on a25e58a), gaps_are_zero (red under ASan, whose allocator fills new memory; in the plain build the heap happened to come back zeroed) | |
| H3 (second verifier, 698cda9) | **fixed, same rule** (refuse whatever is ambiguous): (1) a kernel's code must be exactly one section named `.text.<kernel>` and PROGBITS: with two, image.c took the last and cubin.c's descriptor the first, so the launch and the image could disagree; refused, so the two can only ever name the same one. (2) Each constant bank of a kernel is bound by exactly one PROGBITS section: `.nv.constant3` beside `.nv.constant03`, two `.nv.constant0.<k>`, or a module bank 2 beside `<k>`'s bank 2 used to let the last win; a NOBITS bank (no bytes; chosen over binding a zeroed bank, since no compiler output has one: 0 of the 265 cubins on this machine) and a bank numbered 8 or more are refused too. Bank numbers are parsed strictly: decimal, no leading zero, at most six digits, then nothing or `.<kernel>`. (3) SHT_REL: **implemented**, not refused: the addend is the 64 bits already stored where an R_CUDA_64 writes (the ELF rule); it was overwritten with S + 0. The 265 cubins carry 9,103 non-zero implicit addends, all in `.rel.debug_frame`; their `.rel.nv.constant4` addends are all zero. A REL record of a 32-bit half (which cannot carry its addend implicitly; none in the corpus) is refused. (4) A REL/RELA section that is not a whole number of records, and two records that write overlapping bytes, are refused (0 of either in the corpus). The 265-cubin corpus (57 on disk, 208 from macuda's ggml fatbins): 258 parse, 10,498 kernels, none refused by image.c, before or after | test_image_bounds one_section_per_role, rel_implicit_addend, reloc_records (13 of 15 checks red on 698cda9's image.c); dup_name_target now uses a non-bank twin, as two `.nv.constant3` are refused by (2). fuzz_image (below), red on 698cda9's image.c within 60 s | |
| H4 (second verifier, 698cda9) | **fixed**: the walk (`level_down`, the looking walk in `tinynv_pt_walk_next`, `range_is_mapped`, the build and unmap loops) checks the session after every read of the tables and reports a lost session first (`pt_lost`), before an entry's bits mean anything; and `entry_read` latches the session `ICD_ST_LOST` when a word reads all ones with the transport unaware (a card off the bus), at every level, not only at a leaf. Neither adds a device operation. Before, a window that went away mid-walk came out as `AUDIT C-M3 ... corrupted or foreign entry`, "a page where a table was needed" or "already mapped" | test_mm_bounds h4_lost_sweep: the verifier's h4new.c sweep (every read position of one 4 KB `map_range`, both MMU versions, LOST-latched and silent all-ones, with and without an earlier mapping; 480 cases) - 256 of 480 misreported on 698cda9's pt.c, 0 after. Widened after the merge to a multi-run map (2 MB + 8 KB) and an unmap, every read position measured by an uncut run (1,068 cases): the unmap's invalidate fence read (`mmu_invalidate`, the root's first word) discarded its value, so with video memory silent and BAR0 answering the unmap reported success with its entry writes lost and the invalidate acknowledged - a freed page still reachable through the old translation. The fence's value is now checked like an entry (all ones latches LOST, reported before the invalidate): 4 of 1,068 red before, 0 after | a real hot-unplug mid-map |
| L13 | fixed with H3: every refusal after the block exists goes through one cleanup that frees the block, the addresses and the relocations, and leaves `out` empty. Module D's fuzz_cubin found the same leak independently (up to the 256 MiB layout bound per refused `cuModuleLoadData`; libicuda/docs/cubin.md on feat/module-d). Also from that page, recommendation 2: a relocation of a section that is not placed (neither PROGBITS nor NOBITS) is skipped instead of patching the first bytes of the image | test_image_bounds refused_load_leak (4 refusals x 500 loads of a 64 KiB layout; live heap bytes, read from ASan's allocator or the malloc zone, must not grow past 1 MiB: on 06ef061^ three refusals grow it by 65.9 MB each, and the fourth is red on a mutant of the cleanup), reloc_target_not_loaded (red: the relocation was kept and rewrote `.text.k`) | |
| M6 | **fixed**: the sequencer is `bringup/gspseq.c`, over an ops/clock interface (F6). A register must be 4-byte aligned and inside BAR0, a delay at most 100 ms, and the whole sequence runs inside a budget taken from the caller's own deadline (the start-up wait's, or 10 s); a poll waits at most what is left. A failed read in a read-modify-write is not written back (M7, op 1) | test_gspq seq (6 of 16 checks red before: a write outside BAR0 latched MISUSE, a 5 s delay and a 10 s poll ran inside a 0.5 s wait) | the 100 ms and budget bounds against the 3060's real sequence (its delays and polls are not in this tree) |
| M5 | **fixed** in the parser and the loop: `IMEMLoadSize < image_len` and `IMEMLoadSize + DMEMLoadSize <= image_len` (NVIDIA's own v3 checks); `flcn_dma` counts in u64. **Deferred:** the 256-byte multiple (NVIDIA does not require it, and nothing offline says a real ROM satisfies it) and the falcon's own IMEM/DMEM size from HWCFG (a register read at launch; only the card can say the field layout per architecture is right) | test_parsers fwsec_dmem_past_image | HWCFG bound |
| M8 | **fixed**: `rd` and every offset + size checked without a wrap, `EI_CLASS` 1 or 2, `EI_DATA` little-endian, `e_shentsize` at least 40/64, the section table inside the file | test_parsers elf_section_wrap (red in a plain build), elf_shoff_wrap (the audit probe: red under UBSan, fw.c:122) | |
| L1 | fixed: the sums are widened before they are added | test_parsers fwsec_imem_wrap (refused before too: the mapper's size_t sum did not wrap; kept as a regression check) | |
| L2 | fixed: the booter's code and data inside its payload | test_parsers booter_code_outside, booter_data_outside | |
| L14 | fixed: the hash is mandatory, `fseek`/`ftell` checked, a 256 MB cap before the read, path truncation refused. test_dev's firmware presence probe opens the path instead | by reading; test_fw (hash half) still passes | |
| M1 | **fixed**: every allocator entry (`alloc_buffer`, `valloc`, `alloc_va`, `palloc`, `alloc_boot_mem`, `reserve_cpu_region`) refuses a size or alignment past the 2^44 byte address space (`tinynv_mm_size_ok`) before any rounding, so no rounding wraps and the alignment loop ends. `tinynv.c:737`'s unchecked `n + slack` is module D's caller; with this cap a wrapped sum is refused here | test_mm_bounds buffer_near_2_64, va_2_63, valloc_near_2_64 (hangs before), palloc_wrap; control. Fuzz F9 found the same on its first seed | |
| H2 | **fixed in the driver, with the split documented**: bring-up never clears bus mastering itself. An open that fails after it asked for MASTER (`early_init`, `mmu_init`) goes through `tinynv_dev_open_failed`, which latches the session LOST naming bus mastering (the backend's `on_lost` disconnects, and icudad clears MASTER for every session that ends), keeps the cause as the driver's error and drops the windows. After module D merged: `gpu.c`'s open calls `tinynv_dev_open_failed` when `tinynv_mm_init` fails (the third step, also after MASTER), `tinynv_mm_init` gives back its allocators on failure, and `tinynv.c`'s failed open calls it as an idempotent backstop | test_bringup_checks open_fails_after_master (red: not latched, a retry wrote config space), open_fails_before_master (L4; nothing latched before MASTER), open_control; open_fails_in_mm_init (a 2 KB video memory window, so the page-table root cannot be zeroed, with no transport latch: 4 checks red on main's gpu.c and mmu.c - allocators kept, not latched, no bus-mastering cause, a retry wrote config space) | the owner's clear on a real disconnect |
| M2 | **fixed**: the size register read is checked, and 1 GB .. 256 GB (`TINYNV_VRAM_MIN_MB`/`MAX_MB`) is required; `tinynv_mm_init` also refuses a size its subtractions cannot take | test_bringup_checks vram_all_ones, vram_small (red), vram_refused (failed closed before too, at BAR1 on the latched session), vram_ok | |
| M7 | **fixed**: `tinynv_rd32_chk` (asks the transport before the value is used) in `tinynv_wait_reg`, `wait_gfw_ampere` (both reads), the WPR2 checks after FWSEC, booter_unload and reset_cold, ACTIVE_STAT, the scrubber handoff, reset_cold's chip id; the FSP poll asks before comparing; warm_reset refuses a snapshot that is not an NVIDIA function's (vendor 0x10de, command not 0xffff). gsp.c op 1 was fixed with M6. L15 (the hot spin): **deferred**, each read is a transport round trip, so the loop is paced by the link; a sleep would change the replays' timing for no measured gain | test_bringup_checks wait_reg_refused, reset_cold_scratch_refused (red); warm_reset's snapshot check by reading (static, reached only from an open that resets) | |
| L4 | fixed: 0xffff in PCI_COMMAND is refused in early_init (both reads), warm_reset and reset_cold | test_bringup_checks reset_cold_cmd_ffff, open_fails_before_master (red) | |
| L5 | fixed: mmu_init opens the new BAR0 window before dropping the old (closing is no device operation, so the recorded order is unchanged) | by reading | |
| L6 | fixed: warm_reset reads back each restored BAR; restore_decode turns memory decode off before rewriting the BARs | by reading (no stub reaches warm_reset's restore: it needs a reset that clears BARs) | |
| L18 | fixed: reset_cold's WPR2 read is checked and all ones is "unknown", a failure, not "down" | test_bringup_checks reset_cold_wpr2_all_ones, reset_cold_wpr2_refused (red) | |
| open: config statuses | fixed: warm_reset's BAR read (dev.c:138) and the capability walk (266-271) fail on a refused read; gsp.c:446's start-up wait fails on a refused command read rather than skipping the check. `tinynv_dev_link` (390) stays report-only: no decision depends on it, and the line says gen 0. dev.c:369-378 is mmu_init, rewritten with M2 (the read's own reason now stands) | by reading | |
| M4 | **fixed**: zeroing is a contract: `zero_vram` refuses a range past the window (or a failed calloc, or a lost transport) and `palloc` then gives the memory back and refuses; `alloc_boot_mem`'s VRAM path gives its allocation back on every refusal; `alloc_buffer` honours `zero` for host memory (memset of the host mapping, no device operation) and refuses it for video memory (no caller asks; zeroing past the window needs a copy engine). **Deferred:** zeroing through a CE or a sysmem bounce for memory past the window: nothing needs it today, and the refusal makes the gap loud | test_mm_bounds palloc_zero_past_window, boot_mem_past_window, buffer_zero_host (red); boot_mem_control | |
| L11 | fixed: `alloc_buffer`'s host path frees the DMA buffer (and the address range) when the range or the range list is refused | test_mm_bounds buffer_host_va_refused (red) | |
| L17 | fixed: faithful mode's per-page `bar_info` passes the base in the base slot | by reading (faithful mode with a non-zero BAR1 base is not in a stub) | |
| H4 | **deferred, needs the card; pad kept; collisions now logged and classified.** Offline: (a) unzeroed tables ruled out by layout (the table reservation is inside the always-zeroed window; M4 now refuses anyway); (b) stale entries of a freed mapping need a release path that skips the unmap, none exists; (c) a corrupted PDE does not fit an on-demand repro, and M3 now refuses one; (d) GSP-RM writing into the externally owned space rooted at our table fits and only the card can show it; (e) new: the recorded message predates the detailed collision report, and the false "already mapped" that the per-entry walk later fixed gives the same symptom (not datable from this tree). The collision VA, 0x1020011000, is 0x11000 past the end of the 512 MB range reserved for GSP-RM's server PDEs if that reserve was the first range handed out (its 512 MB alignment, and the fact that the general allocator handed 0x1020011000 out as free, point that way; not measured). `map_range` now logs "AUDIT C-H4 collision" with the class (ledger live / freed / never ours; target inside our range, the firmware's carveout, or host memory) and counts `mm.h4_collisions`. Next step on the card: shrink `TINYNV_NOTIFIER_BYTES` to a page and read the class. **After the fresh verifier (a25e58a):** (1) a lost session or a window reading all ones was counted as a collision and reported as "already mapped" as candidate c/d, which on the card run would have looked like evidence for GSP-RM; the walk now checks the transport before an entry means anything, an all-ones entry latches the session LOST, and neither is counted. (2) A foreign entry at a range this driver unmapped, invalidated and freed, then handed out again, was reported as candidate b; the ledger now records whether a freed range's entries were confirmed cleared (`tinynv_va_ledger_free_cleared`: a successful unmap, or never mapped), so that case is reported as an entry written after ours were cleared (c/d). Plain `tinynv_va_ledger_free` (not confirmed) still classifies as b. A valloc refused before mapping gave its range back without telling the ledger, which kept it live ("handed out twice"); it now records it as cleared. The all-ones check uses the entry read the walk already made, so the walk's device reads are unchanged. **What the check cannot see (direction 2):** it runs only when this driver maps a range and finds an entry already there, so it detects foreign entries in ranges WE are about to use. GSP-RM overwriting an entry of OURS that is live (a mapping we made and still use) is invisible to it: the entry is ours by the ledger, and nothing reads it back. Detecting that needs a card run with a read-back sweep: after GSP-RM's boot (INIT_DONE) and after each RM_ALLOC/RM_CONTROL that can touch the address space (server-reserved PDEs, channel and context-buffer allocation), walk every live ledger range and compare each leaf entry with what `map_range` wrote (a shadow copy or a recomputation from the vmap's ranges); a difference names the RPC after which it appeared | test_mm_bounds h4_stale_ours (class b), h4_foreign_writer (class c/d, carveout target), h4_freed_then_foreign (red: classed b), h4_lost_session (red: counted, "already mapped"), h4_all_ones (red: counted, not latched), h4_refused_valloc (red: "handed out twice") | one run with the pad shrunk; the read-back sweep for direction 2 |
| M3 | **fixed**: `level_down` refuses a child table address outside the page-table reservation (or, on a large-BAR card, outside the managed and boot regions), by name; an unmap that hits it wedges the memory manager as any failed teardown does. Refused rather than latched: the danger is the write through the entry, and the refusal prevents it. **Deferred:** the host-side shadow tree (no read-back at all), a larger change to pt.c's ownership model that belongs with H4's resolution | test_mm_bounds m3_corrupt_pde (red: the unmap wrote 8 bytes into another allocation) | |
| M9 | **fixed**: `rpc_call` refuses a reply shorter than the request wherever it reads from it (output parameters, or the echoed header of an alloc or control, whose status is read); RM's status is fatal for the core objects (root, device, subdevice, vaspace, channel group, context share, GPFIFO, compute and copy classes) and for the controls whose output is used (device info table, KGR context buffers and info, promote, server-reserved PDEs, free heap). Others stay reported, not enforced; GET_WORK_SUBMIT_TOKEN's known 0x40 is in neither list. **Card check:** that no boot-path call in those lists returns a non-zero status on a working boot (none of the recorded boots in this tree carries RPC replies) | test_gspq m9_short_reply, m9_control_status, m9_root_status (red), m9_control_ok | a boot with the lists enforced |
| open: tests for port fixes | pt.c:352 (the invalidate's acknowledgement on a latched session) and gsp.c:1850 (the restore after INIT_DONE propagates) now have tests; red shown by removing the fix in a scratch build (mutation), since the port fixed both before this branch | test_mm_bounds invalidate_refused (mutated: waited 1.00 s), test_gspq restore_fails (mutated: rc 0) | |
| L8 | fixed: `%-16.16s` | by reading | |
| L9 | fixed: `hObjectBuffer`/`hUserdMemory` checked to fit 32 bits like `hObjectError` | by reading | |
| L12 | fixed: `map_range` refuses an unaligned address, size or physical range before touching a table | test_mm_bounds map_unaligned (red: 17 bytes of page tables written) | |
| L16 | fixed: `TINYNV_INIT_TIMEOUT` must be finite and is clamped to 600 s; `unload_prepare` frees the previous booter_unload blob before re-parsing | by reading (a test of the clamp would wait its 600 s) | |
| L10 | **deferred to module D's retry rewrite**: returning a boot image's video memory is safe only once no falcon or gsp-rm holds its address, and that ordering is `gpu.c`'s retry path. Module C added the unwind for allocations refused before they were handed out (M4), and kept `tinynv_free_boot_mem`'s semantics | | |
| L3 | **deferred, needs the card**: decoding the FSP's NVDM reply needs its format checked against a real answer; no recording in this tree has one | | an FSP reply |
| L15 | **deferred**: each poll iteration is a transport round trip, which paces the loop on the RPC backend; a sleep would change the replays' timing for no measured gain. Revisit with a mapped backend | | |
| H1 (verifier, a25e58a; low) | a status-queue header whose entry offset GSP-RM has written and is not 0x1000 was waited on for 60 s and refused without latching. Zero means "not written yet" and is waited for; any other value is refused at once and latches the session like any corrupt queue. Both queues are now zeroed in host memory before GSP-RM is given them, since the transport does not promise zeroed DMA memory | test_gspq bad_entry_off (red: 60.0 s, not latched) | that GSP-RM never leaves an intermediate value in entryOff while it builds the header (an aligned 32-bit read cannot tear, but a header written in two steps would latch a healthy boot) |
| L7 | fixed with H1: free space against GSP-RM's read pointer, a 10 s bounded wait that a lost session ends, a record larger than the ring refused | test_gspq send_full, send_bad_peer | |

### Fuzzing (plan F1-F6, F9, F10)

`make fuzz-c [FUZZ_SECONDS=N]` (libicuda/test/fuzz/run.sh): libFuzzer from Homebrew LLVM when it links
(`-fsanitize=fuzzer,address,undefined -Wl,-ld_classic`; probed, nothing installed), every target in parallel from synthetic
seeds (seeds.c; no NVIDIA ROM or firmware in the tree). Without libFuzzer the same harnesses run their seeds and a
deterministic 100,000-input mutation loop (driver.c) under ASan/UBSan. F7 (cubin.c) is module D's; F8 is folded into F9
(the allocator sequence drives the page tables). That fallback did not link on macOS for any target but fuzz_pt before
the second verifier's round (driver.c's weak `LLVMFuzzerInitialize` reference, which Apple's linker refuses unresolved;
run.sh now passes `-Wl,-U,_LLVMFuzzerInitialize` there).

| Target | What it holds | Found and fixed |
|---|---|---|
| F1 fuzz_fwsec | `tinynv_vbios_fwsec_parse` on ROM bytes (fuse and FRTS offset from the tail): IMEM + DMEM inside the image, patches inside it | a ROM-sized malloc from StoredSize (4 GB), now bounded by the ROM first |
| F2 fuzz_elf | `tinynv_elf_section`: a found section lies inside the blob | none after M8 |
| F3 fuzz_booter | `tinynv_flcn_booter_parse`: payload, code and data inside the file | none after L2 |
| F4 fuzz_bl | `tinynv_gsp_bl_parse`: payload inside the file and its bound | none |
| F5 fuzz_gspq | the queue core over a snapshot, with a racing writer: no access outside the span, element counts, pointer advance and write-out, free space on send, checksum of a built record | none after H1 |
| F6 fuzz_seq | the register sequencer on a fake device with a virtual clock: BAR0 bounds, alignment, budget | none after M6 |
| F9 fuzz_pt | allocate/free sequences on a fake card: coverage, no overlap, both ends mapped, freed ranges unmapped, sizes near 2^64 refused | M1 (the seed itself); a timeout that was state carried across inputs (the harness now starts each input from a fresh manager); low throughput (the second verifier: 4,424 inputs in 60 s): sampled, 70% of the time was `tinynv_tlsf_release` (module D's tlsf.c), which finds a block by walking the whole block list, over up to 16k 4 KB blocks per input (op 0 asked for up to 4096 pages, and the remainder past 2 MB chunks is taken a page at a time), so frees were quadratic. Op 0 now asks for a small size or 2 MB chunks plus a small remainder: 52,854 inputs in 60 s (7,069 at 698cda9), worst input 23 ms to 2.5 ms under ASan. The O(n) release is module D's to fix |
| fuzz_image | `tinynv_cubin_image` + `tinynv_image_relocate` on generated section tables (the second verifier's generator, choices taken from the fuzzer's bytes) against an independent reference model of the refusal rules: refused or not, the image's bytes and length, the text offset, every bank's offset, size and use, and the layout-only request agreeing with the full one | the H3 second-verifier items: on 698cda9's image.c it breaks within 60 s (`relocated == !r.refuse`); 1.4M inputs in 90 s on the fix with no disagreement |
| F10 fuzz_sha | sha256.c against CommonCrypto | none |

The final campaign before the second verifier's round (`make fuzz-c FUZZ_SECONDS=300`, the 8 targets in parallel, 300 s each, no failure): fwsec 27.7M
inputs, elf 78.2M, booter 96.4M, bl 79.5M, gspq 10.6M, seq 47.3M, pt 57k (each input a whole fresh manager and
allocation sequence), sha 21.5M.

image.c is driven by module D's fuzz_cubin (F7), which found the L13 leak. Since the merge its skip is removed in the tree
and its image stage checks image.c against the reader (the descriptor's code and bank 0 are the image's; everything
inside the image; layout-only agrees); image.c reads section bytes through the reader's `tinynv_cubin_bytes` and lays
out against `TINYNV_CUBIN_IMAGE_MAX` (256 MiB), keeping its own bounds. Before the merge, on a merge of the two branches
made outside the repo, with its leak skip removed, it ran 12.9M inputs in 5 minutes (1.5M images relocated, on 43edf97's image.c; fewer than before the refusal rules, which refuse more mutants) at a peak
RSS of 338 MB, with no report; D's `make test` on that merge passed (51 runs).

### Headers imported with the port, reviewed for module C's use

- **nv_regs.h**, judged per architecture (the second verifier: the first version pooled every family's headers, so a
  name could match on a Hopper or Turing spelling). `python3 docs/audit/C-header-review.py <tree> [--layouts]` (the
  tree is open-gpu-kernel-modules 81fe4fb, vendored by macuda under cuda-shim/libtinynv/third_party/) judges each of
  the 204 names bring-up uses (values and fields) against each supported family's own headers: Ampere (ga100, ga102)
  and Blackwell (gb202), each over the published root's nv_ref.h and nv_arch.h, plus the page-table format where
  NVIDIA's resource manager takes it (Ampere's version 2 from pascal/gp100/dev_mmu.h, kern_gmmu_fmt_gp10x.c, with
  Turing's compression tag line override from turing/tu102, kern_gmmu_fmt_tu10x.c; Blackwell's version 3 from
  hopper/gh100/dev_mmu.h, kern_gmmu_fmt_gh10x.c). Values are compared as numbers, and `+`/`-` expressions are
  evaluated (`(35-3):8` is `32:8`). Result: **Ampere 121 match, 7 differ, 76 absent; Blackwell 37 match, 0 differ,
  167 absent**. The 7 Ampere differences are all an offset folded onto its engine base: falcon2 and RISC-V registers
  at falcon + 0x1000 (`NV_FALCON2_GSP_BASE` 0x111000), FBIF at + 0x600, and the virtual-function registers at
  0xB80000 (`NV_VIRTUAL_FUNCTION_FULL_PHYS_OFFSET`). 41 names are defined by neither family's headers, only by
  another's: Hopper's falcon HWCFG2 fields, FSP queue and EMEM registers and the BAR1 block register, and Turing's
  invalidate-PDB fields. They match there, except the BAR1 block register, which is also folded onto 0xB80000. Those
  41 are not evidence for either card; the card runs are. 11 names are the driver's own spelling, with no vendor
  macro anywhere: the VER2 PDE and dual-PDE fields `IS_PDE`, `IS_PTE`, `VALID` (0:0), `NO_ATS` (5:5) and
  `ADDRESS_VID_PEER` / `ADDRESS_BIG_VID_PEER` / `ADDRESS_SMALL_VID_PEER` (35:33, 99:97); the page-table tests
  (test_mm, test_mm_bounds) exercise them. No wrong value was found. COMPTAGLINE (55:36) matches Ampere only through
  the Turing override; Pascal's is 53:36, and the driver never uses the field.
- **nv_structs.h**: the layouts that card-written memory and GSP replies are read through match NVIDIA 570.86.16:
  `msgqTxHeader` (32 bytes; writePtr 16, rxHdrOff 24, entryOff 28), `GSP_MSG_QUEUE_ELEMENT` (48; checkSum 32, seqNum
  36, elemCount 40), `rpc_message_header_v` (32; length 8, function 12, rpc_result 16), `rpc_gsp_rm_alloc_v03_00`
  (32; status 16), `rpc_gsp_rm_control_v03_00` (24; status 12). The module's own `vbios_structs.h` (FWSEC v3 44
  bytes, static-asserted; BIT header 12; ucode table header and entry 6; app interface 4 and 8; DMEM mapper v3 64;
  nvfw bin header 24, HS header v2 36, load header v2 20) matches too. Two layouts are wider than the vendor's,
  harmlessly: the BIT token reads a 32-bit DataPtr where the vendor's is 16 bits (vbios.c masks it to 16, and the
  stride is the header's TokenSize), and the booter's load-header app entry is 16 bytes where nouveau's is 8 (only
  the first entry's offset and size are read, both checked by L2).
- **arch_compat.h**: correct for the three architectures it names. One gap, low and recorded here: BOOT_42
  architecture 0x17 is all of GA10x, so a GA100 (compute 8.0) would be reported as 8.6, and dev.c would name it GA100
  and send it to the ga102 firmware directory. The signed images would be refused at boot, so the failure is a
  confusing boot error, not a wrong instruction set reaching the card. Fix when a GA100 path exists (key on the
  implementation field).

## Assumptions (for checking)

- **The queues are host memory reached through a direct pointer** (`pci_tinygpu.c:471`). H1's "host out-of-bounds"
  depends on this.
  - On a large-BAR card, `alloc_boot_mem(-1)` puts other boot structures in VRAM. The queues are always `sysmem = 1`
    (`gsp.c:1483`).
  - Under the replay backend the view is checked against the recording instead.
- **H4's mechanism (GSP-RM mapping into the externally owned space) is inferred.** It rests on two facts: the only
  writers of the tree are this driver and GSP-RM, and the boot-memory allocator hands out no VAs. The comment at
  `gsp.c:1236-1239` attributes the collision differently. The collision itself is documented there, not reproduced here.
- **H2 assumes a firmware left in place with WPR2 still up can still issue DMA after an FLR.** This was not determined.
  Mastering on with no owner is a defect either way.
- **The queue rewrite in H1 needs NVIDIA's actual record rules.** It assumes GSP-RM can wrap a record across the ring
  end, as NVIDIA's `msgq` allows, and that `elemCount` is authoritative. Confirm both against
  `src/common/shared/msgq/inc` in the pinned tree before writing the reader.
- **M5 assumes the boot ROM refuses a FWSEC image with a wrong load size.** The host-side loop is unbounded regardless.
- **Severity of H3:** cubins in today's binaries come from the application itself. The rank assumes iCuda will load
  cubins from files (`cuModuleLoad`, caches), as the import plan's fuzz requirement implies.

## Needs a human security review

- **H1's decision to latch on the first corrupt record** instead of resynchronising. A latch turns a corrupted queue into
  a failed run (safe). A resync could keep a run alive that is reading garbage.
- **H4's choice between a disjoint VA window and a reservation in our TLSF.** It decides who owns which part of the GPU
  address space for every later tenant (the C4b guest design in `pt.c:153-156` depends on it).
- **H2's ownership rule for iCuda.** Whether icudad, the library, or both quiesce after a failed open, and which one
  reads back.

---

## Appendix: the probes behind H1, H3, M1 and M8

Built in a scratch directory against a sanitizer build of macuda 4dfe821's `libtinynv.a` in a mktemp copy:

```sh
cc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -I<lib>/include -I<lib>/../include -I<lib>/src probe_parsers.c <lib>/build/libtinynv.a -o probe_parsers
cc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -I<lib>/include -I<lib>/../include -I<lib>/src probe_gsp.c <lib>/build/libtinynv.a -o probe_gsp
```

The hanging cases ran under an outside 5 s kill.

Output:

```
probe_gsp:        ERROR: AddressSanitizer: heap-buffer-overflow ... READ of size 4
                  #0 nv_rd_block tinynv_pci.h:96  #1 rpc_drain gsp.c:296
                  0x...0800 is located 0 bytes after 262144-byte region
probe place:      src/image.c:96:36: runtime error: addition of unsigned offset to 0x625000000100 overflowed to 0x624ffffff100
probe reloc:      src/image.c:264:24: runtime error: addition of unsigned offset to 0x606000000260 overflowed to 0x60600000025c
probe elf:        src/fw.c:85:53: runtime error: addition of unsigned offset to 0x606000000260 overflowed to 0x60600000025c
probe grow:       still running after 5 s: killed
probe va:         still running after 5 s: killed
probe vawrap:     vawrap: a 0xfffffffffffff001-byte request got va 0x1000000000
```

```c
// probe_gsp.c - gsp.c's rpc_drain against a status queue whose record length is corrupt.
#include "gsp.c"
int main(void) {
  static tinynv_gpu_t g;
  size_t qbytes = 0x40000;                               // one queue, as init_rm_args sizes it
  uint8_t *q = calloc(1, qbytes);
  g.gsp.queues.view = (tinynv_mmio_t){.ptr = (volatile uint32_t *)q, .bar = -1, .size = qbytes};
  tinynv_rpcq_t *s = &g.gsp.stat_q;
  s->base = 0; s->entries = 0x1000; s->rx_off = 0x20;    // read pointer kept at 0x20 in this buffer, value 0
  s->tx.msgSize = 0x1000; s->tx.msgCount = 63;
  uint32_t wp = 1; memcpy(q + offsetof(tinynv_msgq_tx_header_t, writePtr), &wp, 4);
  tinynv_msg_header_t mh; memset(&mh, 0, sizeof mh);
  mh.length = 0x100000; mh.function = 77;               // 1 MB claimed in a 256 KB queue
  memcpy(q + 0x1000 + sizeof(tinynv_msg_element_t), &mh, sizeof mh);
  int seen = 0;
  int rc = rpc_drain(&g, 0xffffffffu, &seen, NULL, NULL);
  printf("drain rc=%d seen=%d\n", rc, seen);
  return 0;
}
```

```c
// probe_parsers.c - bring-up parsers and allocators with crafted inputs.
#include "fw.h"
#include "cubin.h"
#include "mmu.h"
#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
  const char *c = argc > 1 ? argv[1] : "";
  if (!strcmp(c, "elf")) {          // ELF64 header whose e_shoff wraps: rd() bound check overflows
    uint8_t *b = calloc(1, 64);
    memcpy(b, "\x7f" "ELF", 4); b[4] = 2;
    uint64_t shoff = 0xffffffffffffffe4ull; /* shoff + 24 = 2^64 - 4 */ memcpy(b + 0x28, &shoff, 8);
    uint16_t ent = 64, num = 1, str = 0; memcpy(b + 0x3a, &ent, 2); memcpy(b + 0x3c, &num, 2); memcpy(b + 0x3e, &str, 2);
    tinynv_blob_t bl = {b, 64}; const uint8_t *o; size_t n;
    int rc = tinynv_elf_section(&bl, ".fwimage", &o, &n);
    printf("elf rc=%d (%s)\n", rc, tinynv_last_error());
  } else if (!strcmp(c, "place")) { // PROGBITS sh_addr near 2^64: addr+size wraps, memcpy lands before the buffer
    static uint8_t img[0x2000];
    tinynv_section_t s[2] = {{.sname = ".text.k", .type = 1, .addr = 0, .off = 0, .size = 0x100},
                             {.sname = ".nv.global.init", .type = 1, .addr = 0xfffffffffffff000ull, .off = 0, .size = 0x2000}};
    tinynv_cubin_t cb = {.img = img, .len = sizeof img, .nsections = 2, .sections = s};
    tinynv_image_t im; int rc = tinynv_cubin_image(&cb, "k", 1, &im);
    printf("place rc=%d\n", rc);
  } else if (!strcmp(c, "grow")) {  // PROGBITS sh_addr past 2^63: grow() doubles cap2 to 0 and never ends
    static uint8_t img[0x100];
    tinynv_section_t s[1] = {{.sname = ".text.k", .type = 1, .addr = 0x8000000000000000ull, .off = 0, .size = 0x10}};
    tinynv_cubin_t cb = {.img = img, .len = sizeof img, .nsections = 1, .sections = s};
    tinynv_image_t im; int rc = tinynv_cubin_image(&cb, "k", 1, &im);
    printf("grow rc=%d\n", rc);
  } else if (!strcmp(c, "reloc")) { // relocation offset near 2^64: at + 8 > len wraps and passes
    tinynv_image_t im; memset(&im, 0, sizeof im);
    im.bytes = calloc(1, 64); im.len = 64;
    tinynv_reloc_t r = {.at = 0xfffffffffffffffcull, .target = 0, .type = 2, .addend = 0};
    im.relocs = &r; im.nrelocs = 1;
    int rc = tinynv_image_relocate(&im, 0x1000);
    printf("reloc rc=%d\n", rc);
  } else if (!strcmp(c, "va")) {    // a 2^63-byte request: the alignment loop shifts want to 0 and spins
    tinynv_mm_t mm; memset(&mm, 0, sizeof mm);
    uint64_t va = tinynv_mm_alloc_va(&mm, 1ull << 63, 0);
    printf("va %#llx\n", (unsigned long long)va);
  } else if (!strcmp(c, "vawrap")) { // a size within a page of 2^64: round_up wraps to 0 first
    tinynv_mm_t mm; memset(&mm, 0, sizeof mm);
    mm.va = tinynv_tlsf_new(1ull << 44, 0x1000000000ull);
    uint64_t va = tinynv_mm_alloc_va(&mm, 0xfffffffffffff001ull, 0);
    printf("vawrap: a %#llx-byte request got va %#llx\n", 0xfffffffffffff001ull, (unsigned long long)va);
  }
  return 0;
}
```
