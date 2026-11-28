// New file (no macuda origin).
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <cuda_runtime.h>
#include "sm_map_ppm.h"

#define CHECK(x) do { cudaError_t e_ = (x); if (e_ != cudaSuccess) { \
  printf("%s failed: %s\n", #x, cudaGetErrorString(e_)); return 1; } } while (0)

enum { W = 1024, H = 1024, TILE = 16, MAX_ITER = 1000, MAX_SM = 1024 };

__global__ void mandelbrot(unsigned *iters, unsigned *sms, int w, int h, unsigned max_iter) {
  unsigned id;
  asm volatile("mov.u32 %0, %%smid;" : "=r"(id));
  int px = blockIdx.x * blockDim.x + threadIdx.x;
  int py = blockIdx.y * blockDim.y + threadIdx.y;
  if (px >= w || py >= h) return;
  float cx = -2.2f + 3.0f * px / w;
  float cy = -1.5f + 3.0f * py / h;
  float x = 0.0f, y = 0.0f;
  unsigned it = 0;
  while (it < max_iter && x * x + y * y <= 4.0f) {
    float t = x * x - y * y + cx;
    y = 2.0f * x * y + cy;
    x = t;
    it++;
  }
  iters[py * w + px] = it;
  sms[py * w + px] = id;
}

int main(int argc, char **argv) {
  if (argc > 2) { printf("usage: %s [outdir]\n", argv[0]); return 2; }
  std::string dir = argc == 2 ? argv[1] : ".";

  cudaDeviceProp p;
  CHECK(cudaGetDeviceProperties(&p, 0));
  printf("device: %s\n", p.name);
  printf("multiProcessorCount: %d\n", p.multiProcessorCount);

  const size_t bytes = (size_t)W * H * sizeof(unsigned);
  unsigned *d_iters, *d_sms;
  CHECK(cudaMalloc(&d_iters, bytes));
  CHECK(cudaMalloc(&d_sms, bytes));
  CHECK(cudaMemset(d_iters, 0, bytes));
  CHECK(cudaMemset(d_sms, 0xff, bytes));
  dim3 block(TILE, TILE), grid((W + TILE - 1) / TILE, (H + TILE - 1) / TILE);
  mandelbrot<<<grid, block>>>(d_iters, d_sms, W, H, MAX_ITER);
  CHECK(cudaGetLastError());
  CHECK(cudaDeviceSynchronize());
  std::vector<unsigned> iters((size_t)W * H), sms((size_t)W * H);
  CHECK(cudaMemcpy(iters.data(), d_iters, bytes, cudaMemcpyDeviceToHost));
  CHECK(cudaMemcpy(sms.data(), d_sms, bytes, cudaMemcpyDeviceToHost));
  CHECK(cudaFree(d_iters));
  CHECK(cudaFree(d_sms));

  std::vector<unsigned long> count(MAX_SM, 0);
  unsigned long unrecorded = 0, out_of_range = 0;
  unsigned max_id = 0;
  for (unsigned s : sms) {
    if (s == 0xffffffffu) { unrecorded++; continue; }
    if (s >= MAX_SM) { out_of_range++; continue; }
    count[s]++;
    if (s > max_id) max_id = s;
  }
  int distinct = 0;
  for (unsigned long c : count) distinct += c != 0;
  printf("distinct SM ids: %d\n", distinct);
  if (distinct) printf("max SM id: %u\n", max_id);
  else printf("max SM id: none\n");
  printf("pixels per SM (%dx%d image, %dx%d-pixel tiles, %d tiles):\n", W, H, TILE, TILE, grid.x * grid.y);
  printf("  %5s %9s %6s\n", "SM", "pixels", "tiles");
  for (int s = 0; s < MAX_SM; s++)
    if (count[s]) printf("  %5d %9lu %6lu\n", s, count[s], count[s] / (TILE * TILE));
  if (unrecorded) printf("  pixels with no SM id recorded: %lu\n", unrecorded);
  if (out_of_range) printf("  pixels with an SM id >= %d: %lu\n", MAX_SM, out_of_range);

  std::string m = dir + "/mandelbrot.ppm", s = dir + "/sm_map.ppm";
  if (write_mandelbrot_ppm(m.c_str(), W, H, iters.data(), MAX_ITER)) {
    printf("cannot write %s: %s\n", m.c_str(), std::strerror(errno));
    return 1;
  }
  if (write_sm_map_ppm(s.c_str(), W, H, iters.data(), sms.data(), MAX_ITER)) {
    printf("cannot write %s: %s\n", s.c_str(), std::strerror(errno));
    return 1;
  }
  printf("wrote %s and %s\n", m.c_str(), s.c_str());
  return unrecorded || out_of_range ? 1 : 0;
}
