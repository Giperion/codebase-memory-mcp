/* The C/C++ scanner core for any x64 processor. */
#include "lang/cpp_internal.h"

#include <emmintrin.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define CPP_SCAN cpp_scan_sse2
#define CPP_TOKENIZE cpp_tokenize_sse2
#include "lang/cpp_core.h"
#include "lang/cpp_tokenize.h"
