// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/fw.h.
// Audit: docs/audit/C-bringup.md (fw.c).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// Loading NVIDIA's signed firmware images, and picking the pieces out of them.
//
// Three images boot a Blackwell card: the FMC that the FSP authorises and runs, GSP-RM itself, and the RISC-V bootloader
// that starts GSP-RM. Two of the three are ELF containers holding raw sections; the third is NVIDIA's own container.
#ifndef TINYNV_FW_H
#define TINYNV_FW_H
#include <stddef.h>
#include <stdint.h>

// The firmware release this driver is pinned to. Deliberately skewed against the headers (570.86.16) because that is the
// pairing the recorded boot proves works; see tools/fetch_nv_headers.sh.
#define TINYNV_FW_VER "570.144"

typedef struct { uint8_t *data; size_t size; } tinynv_blob_t;

// Where firmware images live, in order: a root the program set explicitly, then $TINYNV_FW_DIR, then a release's
// <prefix>/share/macuda/firmware beside the executable (exe_path.h), then the directory the library was built against.
// Never the working directory: a relative default means the same binary finds the firmware
// from one directory and silently does not from another, and "not found" here degrades into a test that passes without
// testing anything. Session A hit exactly that and nearly reported a boot as verified from a run that never reached it.
const char *tinynv_fw_root(void);
void tinynv_fw_set_root(const char *dir);

// Load <root>/nvidia/<chip_dir>/gsp/<name> and refuse it unless it hashes to sha256_hex. A firmware image is code the
// GPU's secure boot will execute, so "the file was there" is not good enough: the version is pinned by content.
// The SHA-256 is mandatory (audit L14): a load with no pinned hash is refused. Files over TINYNV_FW_FILE_MAX are refused
// before they are read.
#define TINYNV_FW_FILE_MAX (256ull << 20)
int tinynv_fw_load(const char *chip_dir, const char *name, const char *sha256_hex, tinynv_blob_t *out);
void tinynv_fw_free(tinynv_blob_t *b);

// One ELF section by its exact name, pointing into the blob. Handles both 32 and 64 bit containers: NVIDIA ships the FMC
// as ELF32 and GSP-RM as ELF64.
int tinynv_elf_section(const tinynv_blob_t *b, const char *name, const uint8_t **out, size_t *out_len);

#endif
