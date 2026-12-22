/* The C/C++ scanner core for processors with AVX2. */
#include "lang/cpp_internal.h"

#include <immintrin.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#pragma clang attribute push(__attribute__((target("avx2,bmi,bmi2,popcnt"))), apply_to = function)
#define CPP_AVX2 1
#define CPP_SCAN cpp_scan_avx2
#include "lang/cpp_core.h"
#pragma clang attribute pop
