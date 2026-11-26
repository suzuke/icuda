// New file (no upstream origin).
#pragma once
#include "../shim/include/icudart_compat.h"
static inline __host__ int max(int a, int b) { return a > b ? a : b; }
static inline __host__ int min(int a, int b) { return a < b ? a : b; }
