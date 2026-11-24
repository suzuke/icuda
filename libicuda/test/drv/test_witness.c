// Ported from macuda 4dfe821 cuda-shim/libtinynv/test/test_witness.c (phase 1b skeleton; libicuda/docs/port-status.md).


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <stdint.h>
#include "tinynv_internal.h"

static int checks, bad;
#define CHECK(c, ...) do { checks++; if (!(c)) { bad++; printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)


static const char *who_wrote(const char *path, unsigned long long addr, char *what, size_t whatn) {
  FILE *f = fopen(path, "r");
  if (!f) return NULL;
  static char kind[16];
  char line[512];
  const char *found = NULL;
  while (fgets(line, sizeof(line), f)) {
    unsigned long long lo, hi; size_t n; char k[16], desc[256];
    if (line[0] == '#') continue;
    if (sscanf(line, "%15s %llx %llx %zu %255[^\n]", k, &lo, &hi, &n, desc) != 5) continue;
    if (addr >= lo && addr < hi) {
      snprintf(kind, sizeof(kind), "%s", k);
      snprintf(what, whatn, "%s", desc);
      found = kind;
    }
  }
  fclose(f);
  return found;
}

static int line_count(const char *path, const char *prefix) {
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  char line[512]; int n = 0;
  while (fgets(line, sizeof(line), f)) if (!strncmp(line, prefix, strlen(prefix))) n++;
  fclose(f);
  return n;
}

int main(void) {
  char path[512];
  const char *dir = getenv("TMPDIR");
  snprintf(path, sizeof(path), "%stinynv-writes-%d.txt", dir && *dir ? dir : "/tmp/", (int)getpid());
  remove(path);


  static char region[4096];
  tinynv_note_host_region(region, sizeof(region), "a pretend staging buffer");


  char *heap = malloc(1 << 20);
  CHECK(heap != NULL, "the test could not get a megabyte");
  if (!heap) return 1;
  for (int i = 0; i < 300; i++) tinynv_note_host_write(heap + i * 3072, 2048, "download: stage -> caller");

  tinynv_dump_host_writes(SIGSEGV);

  char what[256] = "";

  CHECK(who_wrote(path, (unsigned long long)(uintptr_t)(heap + 3072), what, sizeof(what)) != NULL,
        "the first byte of a recorded write was not found in the file");
  CHECK(who_wrote(path, (unsigned long long)(uintptr_t)(heap + 3072 + 1000), what, sizeof(what)) != NULL,
        "the middle of a recorded write was not found");
  CHECK(who_wrote(path, (unsigned long long)(uintptr_t)(heap + 3072 + 2047), what, sizeof(what)) != NULL,
        "the last byte of a recorded write was not found");
  CHECK(!strcmp(what, "download: stage -> caller"), "the file named '%s' rather than the download", what);


  CHECK(who_wrote(path, (unsigned long long)(uintptr_t)(heap + 3072 + 2048), what, sizeof(what)) == NULL,
        "the byte just past a write was claimed as ours");
  CHECK(who_wrote(path, (unsigned long long)(uintptr_t)(heap + 3072 + 2500), what, sizeof(what)) == NULL,
        "the gap between two chunks was claimed as ours");


  const char *kind = who_wrote(path, (unsigned long long)(uintptr_t)(region + 100), what, sizeof(what));
  CHECK(kind && !strcmp(kind, "region"), "the standing buffer came back as '%s'", kind ? kind : "(not found)");
  CHECK(!strcmp(what, "a pretend staging buffer"), "the region was named '%s'", what);


  CHECK(who_wrote(path, 0x116d07710ull, what, sizeof(what)) == NULL ||
        (unsigned long long)(uintptr_t)heap <= 0x116d07710ull,
        "an address in none of our spans was claimed as ours");

  CHECK(line_count(path, "write ") == 300, "the file holds %d writes rather than 300", line_count(path, "write "));
  CHECK(line_count(path, "region ") == 1, "the file holds %d regions rather than 1", line_count(path, "region "));
  CHECK(line_count(path, "# TRUNCATED") == 0, "300 writes should not have truncated the list");


  for (int i = 0; i < 70000; i++) tinynv_note_host_write(heap + (i % 256) * 4, 4, "a flood");
  tinynv_dump_host_writes(SIGSEGV);
  CHECK(line_count(path, "# TRUNCATED") == 1, "a list that overflowed did not say it had overflowed");


  {
    FILE *f = fopen(path, "r");
    unsigned happened = 0, recorded = 0;
    char line[512];
    if (f) {
      while (fgets(line, sizeof(line), f))
        if (sscanf(line, "# TRUNCATED: %u writes happened, %u recorded", &happened, &recorded) == 2) break;
      fclose(f);
    }
    CHECK(happened == 70300, "the file says %u writes happened; the test made 70300", happened);
    CHECK(recorded > 300, "the file says only %u were recorded, which is fewer than the 300 kept before the flood - "
                          "the cap is not where it claims to be", recorded);
    CHECK((int)recorded == line_count(path, "write "),
          "the header claims %u writes were recorded and the body holds %d - the count and the contents disagree",
          recorded, line_count(path, "write "));
  }

  free(heap);
  remove(path);
  printf("%s: %d checks, %d failed\n", bad ? "test_witness FAILED" : "test_witness", checks, bad);
  printf("  every host span is recorded and a dumped file answers containment both ways\n");
  return bad ? 1 : 0;
}
