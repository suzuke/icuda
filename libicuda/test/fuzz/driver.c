// The fallback when libFuzzer cannot be linked: run every file in the seed directory, then a deterministic mutation
// loop (bit flips, byte sets, inserts, truncations, splices of two seeds) of N inputs. Same harnesses, same ASan/UBSan.
//   usage: <harness> SEED_DIR N
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerInitialize(int *argc, char ***argv) __attribute__((weak));

static uint64_t s = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }

int main(int argc, char **argv) {
  if (argc != 3) { fprintf(stderr, "usage: %s SEED_DIR N\n", argv[0]); return 2; }
  if (LLVMFuzzerInitialize) LLVMFuzzerInitialize(&argc, &argv);
  long n = atol(argv[2]);
  uint8_t *seeds[256];
  size_t lens[256];
  int ns = 0;
  DIR *d = opendir(argv[1]);
  struct dirent *e;
  while (d && (e = readdir(d)) && ns < 256) {
    if (e->d_name[0] == '.') continue;
    char p[2048];
    snprintf(p, sizeof p, "%s/%s", argv[1], e->d_name);
    FILE *f = fopen(p, "rb");
    if (!f) continue;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    seeds[ns] = malloc(len > 0 ? (size_t)len : 1);
    lens[ns] = fread(seeds[ns], 1, (size_t)(len > 0 ? len : 0), f);
    fclose(f);
    LLVMFuzzerTestOneInput(seeds[ns], lens[ns]);
    ns++;
  }
  if (d) closedir(d);
  if (!ns) { seeds[0] = calloc(1, 64); lens[0] = 64; ns = 1; }
  static uint8_t buf[1 << 20];
  for (long i = 0; i < n; i++) {
    int k = (int)(rnd() % (uint64_t)ns);
    size_t len = lens[k] < sizeof buf ? lens[k] : sizeof buf;
    memcpy(buf, seeds[k], len);
    int muts = 1 + (int)(rnd() % 8);
    for (int m = 0; m < muts; m++) {
      uint64_t r = rnd();
      switch (r % 6) {
        case 0: if (len) buf[rnd() % len] ^= (uint8_t)(1u << (r >> 8) % 8); break;
        case 1: if (len) buf[rnd() % len] = (uint8_t)(r >> 16); break;
        case 2: if (len >= 4) { uint32_t v = (uint32_t)(rnd() % 3 == 0 ? 0xffffffffu : rnd()); memcpy(buf + rnd() % (len - 3), &v, 4); } break;
        case 3: if (len) len = rnd() % len; break;
        case 4: if (len < sizeof buf) buf[len++] = (uint8_t)r; break;
        case 5: { int j = (int)(rnd() % (uint64_t)ns); size_t at = len ? rnd() % len : 0, c = lens[j] < sizeof buf - at ? lens[j] : sizeof buf - at;
                  memcpy(buf + at, seeds[j], c); if (at + c > len) len = at + c; } break;
      }
    }
    LLVMFuzzerTestOneInput(buf, len);
  }
  printf("%s: %d seeds and %ld mutated inputs, no failure\n", argv[0], ns, n);
  return 0;
}
