// New file (no upstream origin).
#pragma once
#include "../shim/include/icudart_compat.h"
#include <new>
#define ICS_MINMAX(R, A, B) \
  static inline __host__ R min(const A a, const B b) { return (R)a < (R)b ? (R)a : (R)b; } \
  static inline __host__ R max(const A a, const B b) { return (R)a > (R)b ? (R)a : (R)b; }
ICS_MINMAX(int, int, int)
ICS_MINMAX(unsigned int, unsigned int, unsigned int)
ICS_MINMAX(unsigned int, int, unsigned int)
ICS_MINMAX(unsigned int, unsigned int, int)
ICS_MINMAX(long int, long int, long int)
ICS_MINMAX(unsigned long int, unsigned long int, unsigned long int)
ICS_MINMAX(unsigned long int, long int, unsigned long int)
ICS_MINMAX(unsigned long int, unsigned long int, long int)
ICS_MINMAX(long long int, long long int, long long int)
ICS_MINMAX(unsigned long long int, unsigned long long int, unsigned long long int)
ICS_MINMAX(unsigned long long int, long long int, unsigned long long int)
ICS_MINMAX(unsigned long long int, unsigned long long int, long long int)
ICS_MINMAX(float, float, float)
ICS_MINMAX(double, double, double)
ICS_MINMAX(double, float, double)
ICS_MINMAX(double, double, float)
#undef ICS_MINMAX
