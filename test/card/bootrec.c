// The boot recorder's client (docs/boot-trace.zh-TW.md): boots the card through libicuda's public API and exits, so that
// ICUDA_RECORD=<prefix> records a cold boot and nothing else - no model, no weights, no work submission. The exit
// teardown (unload, the mastering clear) runs as for any client and is recorded after the boot.
//   bootrec                     boot (TINYNV_SOCKET names icudad's socket), print the build and the device, exit 0 on a
//                               booted card, 1 otherwise
//   bootrec --check <prefix>    offline: <prefix>.trace is complete (the recorder's last line) and every recorded read's
//                               bytes are in <prefix>.blob with the recorded hash (icd_replay_selftest); exit 0 / 1
#include "icuda_replay.h"
#include "tinynv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int check(const char *prefix) {
  char path[1100];
  snprintf(path, sizeof(path), "%s.trace", prefix);
  FILE *f = fopen(path, "r");
  if (!f) { printf("bootrec --check: %s: no such trace\n", path); return 1; }
  char line[512], last[512] = "";
  int recorder = 0;
  while (fgets(line, sizeof(line), f)) {
    if (!strncmp(line, "# icuda-record v1", 17)) recorder = 1;
    if (line[0] == '#') snprintf(last, sizeof(last), "%s", line);
  }
  fclose(f);
  if (!recorder) { printf("bootrec --check: %s was not written by libicuda's recorder\n", path); return 1; }
  if (strncmp(last, "# icuda-record: complete", 24)) { printf("bootrec --check: %s does not end complete\n", path); return 1; }
  if (icd_replay_selftest(prefix, stdout)) { printf("bootrec --check: %s: the trace does not parse, or a read's bytes do not match its blob\n", prefix); return 1; }
  printf("bootrec --check: %s: complete, parses, every read matches its blob\n", prefix);
  return 0;
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--check")) return check(argv[2]);
  if (argc != 1) { fprintf(stderr, "usage: bootrec | bootrec --check <prefix>\n"); return 2; }
  fprintf(stderr, "[bootrec] libicuda build %s\n", tinynv_build_id());
  if (tinynv_init() != TINYNV_OK) { fprintf(stderr, "bootrec: tinynv_init failed: %s\n", tinynv_last_error()); return 1; }
  tinynv_device_t d;
  if (tinynv_device_get(&d, 0) != TINYNV_OK) { fprintf(stderr, "bootrec: no device: %s\n", tinynv_last_error()); return 1; }
  uint64_t free_b = 0, total_b = 0;
  // the first call that needs a booted card: it boots it (tinynv.c device_boot) and asks nothing more of it
  if (tinynv_mem_info(d, &free_b, &total_b) != TINYNV_OK) { fprintf(stderr, "bootrec: boot failed: %s\n", tinynv_last_error()); return 1; }
  tinynv_device_props_t p;
  if (tinynv_device_props(d, &p) == TINYNV_OK) fprintf(stderr, "bootrec: device %s\n", p.name);
  fprintf(stderr, "bootrec: booted; %llu MB under the memory manager\n", (unsigned long long)(total_b >> 20));
  return 0;
}
