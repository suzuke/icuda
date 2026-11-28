// New file (no macuda origin).
#pragma once
#include <cmath>
#include <cstdio>

static inline unsigned char ppm_byte(double v) {
  if (v <= 0.0) return 0;
  if (v >= 1.0) return 255;
  return (unsigned char)(v * 255.0 + 0.5);
}

static inline double iter_level(unsigned it, unsigned max_iter) {
  return std::log((double)it + 1.0) / std::log((double)max_iter + 1.0);
}

static inline void mandel_rgb(unsigned it, unsigned max_iter, unsigned char rgb[3]) {
  if (it >= max_iter) { rgb[0] = rgb[1] = rgb[2] = 0; return; }
  double t = iter_level(it, max_iter), u = 1.0 - t;
  rgb[0] = ppm_byte(9.0 * u * t * t * t);
  rgb[1] = ppm_byte(15.0 * u * u * t * t);
  rgb[2] = ppm_byte(8.5 * u * u * u * t);
}

static inline void hsv_rgb(double h, double s, double v, unsigned char rgb[3]) {
  h = (h - std::floor(h)) * 6.0;
  int k = (int)h;
  double f = h - k, p = v * (1.0 - s), q = v * (1.0 - s * f), r = v * (1.0 - s * (1.0 - f));
  double c[6][3] = {{v, r, p}, {q, v, p}, {p, v, r}, {p, q, v}, {r, p, v}, {v, p, q}};
  for (int i = 0; i < 3; i++) rgb[i] = ppm_byte(c[k % 6][i]);
}

struct SmPalette {
  double c[64][3];
  SmPalette() {
    enum { HUES = 72, SATS = 4, N = HUES * SATS };
    double cand[N][3], dmin[N];
    for (int i = 0; i < N; i++) {
      unsigned char rgb[3];
      hsv_rgb((double)(i % HUES) / HUES, 1.0 - 0.22 * (i / HUES), 1.0, rgb);
      for (int k = 0; k < 3; k++) cand[i][k] = rgb[k] / 255.0;
      dmin[i] = 1e9;
    }
    int pick = 0;
    for (int n = 0; n < 64; n++) {
      for (int k = 0; k < 3; k++) c[n][k] = cand[pick][k];
      int next = 0;
      for (int i = 0; i < N; i++) {
        double d = 0;
        for (int k = 0; k < 3; k++) d += (cand[i][k] - c[n][k]) * (cand[i][k] - c[n][k]);
        if (d < dmin[i]) dmin[i] = d;
        if (dmin[i] > dmin[next]) next = i;
      }
      pick = next;
    }
  }
};

static inline void sm_rgb(unsigned sm, unsigned it, unsigned max_iter, unsigned char rgb[3]) {
  if (it >= max_iter) { rgb[0] = rgb[1] = rgb[2] = 0; return; }
  if (sm == 0xffffffffu) { rgb[0] = rgb[1] = rgb[2] = 128; return; }
  static const SmPalette pal;
  double v = 0.25 + 0.75 * std::sqrt(iter_level(it, max_iter));
  for (int i = 0; i < 3; i++) rgb[i] = ppm_byte(pal.c[sm % 64][i] * v);
}

template <class Colour>
static inline int write_ppm(const char *path, int w, int h, Colour colour) {
  FILE *f = std::fopen(path, "wb");
  if (!f) return -1;
  std::fprintf(f, "P6\n%d %d\n255\n", w, h);
  unsigned char rgb[3];
  int ok = 1;
  for (int i = 0; i < w * h && ok; i++) {
    colour(i, rgb);
    ok = std::fwrite(rgb, 1, 3, f) == 3;
  }
  if (std::fclose(f) != 0) ok = 0;
  return ok ? 0 : -1;
}

static inline int write_mandelbrot_ppm(const char *path, int w, int h, const unsigned *iters, unsigned max_iter) {
  return write_ppm(path, w, h, [&](int i, unsigned char rgb[3]) { mandel_rgb(iters[i], max_iter, rgb); });
}

static inline int write_sm_map_ppm(const char *path, int w, int h, const unsigned *iters, const unsigned *sms,
                                   unsigned max_iter) {
  return write_ppm(path, w, h, [&](int i, unsigned char rgb[3]) { sm_rgb(sms[i], iters[i], max_iter, rgb); });
}
