// New file (no macuda origin).
#ifndef SHIM_FIXTURE_H
#define SHIM_FIXTURE_H
#include <stdint.h>
#include <string.h>
static struct { unsigned char b[16 + 64 + 128]; } g_fat;
static struct { int magic, version; const void *data; void *filename; } g_wrap;
static void make_fatbin(void) {
  unsigned char *f = g_fat.b, *e = f + 16, *elf = e + 64;
  uint32_t u32; uint16_t u16; uint64_t u64;
  memset(&g_fat, 0, sizeof g_fat);
  u32 = 0xBA55ED50u; memcpy(f, &u32, 4); u16 = 1; memcpy(f + 4, &u16, 2); u16 = 16; memcpy(f + 6, &u16, 2); u64 = 64 + 128; memcpy(f + 8, &u64, 8);
  u16 = 2; memcpy(e, &u16, 2); u32 = 64; memcpy(e + 4, &u32, 4); u64 = 128; memcpy(e + 8, &u64, 8); u32 = 120; memcpy(e + 28, &u32, 4);
  memcpy(elf, "\x7f" "ELF", 4); elf[4] = 2; elf[5] = 1; elf[6] = 1; elf[7] = 0x33;
  u32 = 120; memcpy(elf + 0x30, &u32, 4); u16 = 64; memcpy(elf + 0x34, &u16, 2);
  u64 = 64; memcpy(elf + 0x28, &u64, 8); u16 = 64; memcpy(elf + 0x3a, &u16, 2); u16 = 1; memcpy(elf + 0x3c, &u16, 2);
  g_wrap.magic = 0x466243b1; g_wrap.version = 1; g_wrap.data = g_fat.b;
}
#endif
