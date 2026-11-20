# The cubin reader and what it guarantees

Module D owns `libicuda/src/exec/cubin.c`, the reader. Module C owns `libicuda/src/bringup/image.c`, which lays
out and relocates what the reader returns. This page is the interface between them. The declarations are in
`libicuda/src/bringup/cubin.h`, and the comment above `tinynv_cubin_parse` there repeats the contract.

## Why there is a contract

A cubin is the application's. It arrives inside a fatbin the guest registered, or through `cuModuleLoadData`, so
every byte of it is untrusted. Before this rewrite the reader checked `off + size > len`, which wraps, and it exempted
NOBITS sections while still reading them. image.c then added `sh_addr`, `r_offset` and symbol values with no overflow
check. A crafted file made the driver:

- read before and past the image (D-H2: SIGSEGV or SIGBUS in the application);
- copy a section 192 bytes before the heap buffer (D-H1);
- write 4 bytes before it through a relocation (D-H1);
- hand out a global's address far outside the module (D-M7).

The reader now refuses all of these. `test/drv/test_cubin_malformed.c` has one arm per probe case of the audit.

## What a parsed cubin satisfies

`tinynv_cubin_parse` returns 0 only for a cubin that meets every rule below. Anything else is refused, with a reason
in `tinynv_last_error()`, and `out` is left empty.

| What | Guarantee |
|---|---|
| File | `len <= TINYNV_CUBIN_IMAGE_MAX` (256 MiB); ELF64 little-endian; `e_machine` is EM_CUDA. |
| Section table | `e_shentsize >= 64`; `1 <= nsections < 0xff00`, so there is no extended numbering, and a symbol's `st_shndx` below `nsections` is never also a `SHN_*` value; `shstrndx < nsections`; the table lies inside the file, checked without forming `shoff + size`. |
| In-file sections | Every section whose type is not NOBITS has `off <= len && size <= len - off`. |
| NOBITS sections | They have no bytes in the file, and nothing may read `img + off` for one. `tinynv_cubin_bytes()` returns NULL for them. |
| Layout bound | For every section, `addr + size` and `size + max(align, 128)` do not wrap. Also, `max(addr + size) + sum(size + max(align, 128)) <= TINYNV_CUBIN_IMAGE_MAX`. So any layout fits in 256 MiB if it places each section at its declared address or appends it at an alignment of at most `max(align, 128)`, and no sum it forms can wrap. |
| Declared addresses | A PROGBITS or NOBITS section with a declared address (`addr != 0`) holds at least one byte. image.c lays out nothing for an empty one, so an object in it would be handed out past the image. No cubin in the corpus declares an address. |
| Names | `sname` is never NULL, and it is NUL-terminated inside the in-file section-name table. A name that is not terminated there is `""`. |
| Symbol tables | A SYMTAB's `link` names an in-file section. An STT_OBJECT symbol defined in section `i` (`0 < i < nsections`) has `value <= size(i) && sz <= size(i) - value`. |
| Relocations | A REL or RELA section names its target twice, and both must agree: `sh_info` (`0 < info < nsections`), and the first section named after its `.rel`/`.rela` prefix, which is how image.c finds it. That includes an EMPTY name: a section called exactly `.rel` or `.rela` names `""`, which is section 0's name, and so never agrees with a valid `sh_info`. An `sh_info` of 0, past the table, or naming another section than the name does, is refused. Every REL/RELA section in a 230-ELF corpus agrees with itself (`ICUDA_CUBIN_CORPUS` in run.sh runs such a corpus through the accept check). The target is a PROGBITS section and not section 0. Every entry has `r_offset <= size(target) - 8`, so a relocation image.c follows always writes inside laid-out bytes. Eight bytes is the widest write (R_CUDA_64; the 32-bit halves write at `+4`). A symbol index is inside the linked SYMTAB. |
| Kernels | Names are unique (D-L4). Text is PROGBITS. `.nv.constant0.<k>` is PROGBITS. `.nv.info.<k>` is in the file. Every parameter's `offset + size <= param_size`. `param_base + param_size <= const0_size`, and a kernel with parameters but no constant bank 0 is refused (D-M4, the cubin half). `static_smem` is the section size, which is refused if it does not fit 32 bits (D-L3). `max_threads` is the 64-bit product, saturated at `UINT32_MAX` (D-L2). |
| Lifetime | `img` is borrowed, not copied, so it must outlive the cubin and every image laid out from it (D-L17). `tinynv_module_load` gives the reader its own private copy, so the application cannot change the bytes after the check. |

The reader is reentrant: it keeps no global state, and its kernel index is sorted with a comparator that needs no
context.

## What stays with image.c (module C)

The rules above make image.c's present arithmetic safe without any change to image.c:

- `place()`. Every `addr[i] + size` and every `len + pad + size` is bounded by the layout bound, so the image buffer
  covers every `memcpy`. `grow()` asks for at most 256 MiB, and its doubling cannot run away.
- `tinynv_image_relocate`. `at = addr[t] + r_offset` is below 512 MiB, so `r->at + 8 > im->len` cannot wrap and
  catches every write past the image.
- `tinynv_cubin_global`. `value + sz` cannot wrap, and the symbol already lies inside its section.
- `strtab_name`. The string table is in the file, so `str->off + at` with `at < str->size` stays inside it.

The fuzz harness (`make fuzz-d`, `test/drv/fuzz_cubin.c`) holds image.c to this. It runs parse, then image with
bytes, then relocate, then every global lookup, on each mutated input, under ASan and UBSan. The image stage runs for
layouts under 32 MiB, and is skipped for an input that reaches one of the leaking refusals below.

Some checks are image.c's to keep, and some changes are recommended to module C. None of them can be reached as a
memory error once the reader's contract holds.

1. Write the bounds as `off <= len && size <= len - off`, not `off + size <= len`, for example `value + sz > s->size`
   in `tinynv_cubin_global` and `r->at + 8 > im->len` in `tinynv_image_relocate`. That way each check is correct on
   its own and not only under this contract.
2. The reader now refuses a relocation whose target is not PROGBITS, or is section 0. Section 0 is what image.c's
   name match finds for a section called exactly `.rel` or `.rela`; the verifier's crash1, an 8-byte WRITE before the
   image, is now `test_cubin_malformed relaempty` and a fuzz seed. image.c should still skip such targets on its own
   (`t <= 0`, or a type other than PROGBITS) and not rely on the reader alone.
4. `place()` copies a zero-size PROGBITS section to `bytes + len` while `bytes` is still NULL (image.c:108). That is
   NULL + 0, undefined behaviour that UBSan stops on. Skip empty sections in the copy. fuzz_cubin skips the image
   stage for such inputs until this is fixed.
5. Bound `tinynv_cubin_global`'s answer against the layout length, as `tinynv_get_global` does (tinynv.c). The reader
   now refuses the one way an answer could fall outside the layout: an empty section with a declared address.
3. Read section bytes through `tinynv_cubin_bytes()`, which refuses NOBITS, rather than through `img + off`.

### Leaks on refusal (found by fuzz_cubin, for module C to fix)

`tinynv_cubin_image` has two refusals in its relocation loop that return without freeing anything: a relocation whose
symbol index is past the symbol table (image.c:201), and one against an undefined symbol other than `vprintf` and
`__assertfail` (image.c:238). Each leaks the laid-out image (`bytes`, up to the 256 MiB layout bound), the section
addresses (`addr`), and the relocations collected so far (`out->relocs`). Neither caller (tinynv.c:658,
launch.c:63) calls `tinynv_image_free` after a failure, and it could not free `bytes` anyway, since that is still local.

The impact is that a guest can repeat `cuModuleLoadData` with such a cubin and grow the daemon's memory by up to
256 MiB per attempt. libFuzzer's RSS limit found it: 7 GB after 167k inputs. macOS `leaks` showed the stacks through
`tinynv_cubin_image`, image.c:157 (`place`).

The fix belongs in image.c: free `addr` and `bytes` and call `tinynv_image_free(out)` on both paths, ideally through
one cleanup label. Once that is in, remove `image_would_leak()` from fuzz_cubin.c so the harness covers these paths
again.

## Errors

The reader writes one sentence to `tinynv_last_error()`, naming the section, the symbol or the kernel. The caller
`tinynv_module_load` maps any refusal to `TINYNV_ERR_INVALID`.
