// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/fw.h.


#ifndef TINYNV_FW_H
#define TINYNV_FW_H
#include <stddef.h>
#include <stdint.h>


#define TINYNV_FW_VER "570.144"

typedef struct { uint8_t *data; size_t size; } tinynv_blob_t;


const char *tinynv_fw_root(void);
void tinynv_fw_set_root(const char *dir);


#define TINYNV_FW_FILE_MAX (256ull << 20)
int tinynv_fw_load(const char *chip_dir, const char *name, const char *sha256_hex, tinynv_blob_t *out);
void tinynv_fw_free(tinynv_blob_t *b);


int tinynv_elf_section(const tinynv_blob_t *b, const char *name, const uint8_t **out, size_t *out_len);

#endif
