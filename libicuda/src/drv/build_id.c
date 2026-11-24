// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/build_id.c.


#include "tinynv.h"

#ifndef TINYNV_BUILD_ID
#define TINYNV_BUILD_ID "unknown (built outside the makefile)"
#endif

const char *tinynv_build_id(void) { return TINYNV_BUILD_ID; }
