/* The C/C++ language module: picks the build of the scanner core that fits the processor. */
#include "lang/cpp_internal.h"

#include <immintrin.h>
#include <intrin.h>
#include <string.h>

__attribute__((target("xsave"))) static bool os_saves_ymm(void) {
    return (_xgetbv(0) & 6) == 6;
}

static bool has_avx2(void) {
    enum { OSXSAVE = 1 << 27, AVX = 1 << 28, AVX2 = 1 << 5, BMI1 = 1 << 3, BMI2 = 1 << 8 };
    int regs[4];
    __cpuid(regs, 0);
    if (regs[0] < 7) {
        return false;
    }
    __cpuid(regs, 1);
    if ((regs[2] & (OSXSAVE | AVX)) != (OSXSAVE | AVX) || !os_saves_ymm()) {
        return false;
    }
    __cpuidex(regs, 7, 0);
    return (regs[1] & (AVX2 | BMI1 | BMI2)) == (AVX2 | BMI1 | BMI2);
}

/* The same for both functions of the module. */
static bool prepare(size_t *len) {
    static volatile signed char avx2 = -1; /* every thread finds the same answer */
    if (avx2 < 0) {
        avx2 = has_avx2();
    }
    cpp_tables_init();
    *len = *len > UINT32_MAX - 64 ? UINT32_MAX - 64 : *len;
    return avx2;
}

static void scan_cpp(const char *path, const char *source, size_t len, cbm_sym_sink_t *sink) {
    bool avx2 = prepare(&len);
    bool (*scan)(const char *, const char *, size_t, cbm_sym_sink_t *, bool) = avx2 ? cpp_scan_avx2 : cpp_scan_sse2;
    uint32_t first = sink->count;
    if (!scan(path, source, len, sink, false)) {
        sink->count = first;
        scan(path, source, len, sink, true);
    }
}

static void tokenize_cpp(const char *path, const char *source, size_t len, const cbm_sym_sink_t *symbols,
                         cbm_token_sink_t *out) {
    bool avx2 = prepare(&len);
    size_t path_len = path ? strlen(path) : 0;
    bool plain_c = path_len > 2 && strcmp(path + path_len - 2, ".c") == 0;
    (avx2 ? cpp_tokenize_avx2 : cpp_tokenize_sse2)(source, len, plain_c, out);
    cpp_place_symbols(symbols, out);
}

/* ISPC kernels are close enough to C, and C++ calls their exported functions by name. ".m" and ".mm" are Objective-C
 * (cpp_objc.h). ".inc" is missing because only the text tells its language. */
static const char *const extensions[] = {".h",    ".hh",  ".hpp", ".hxx",  ".hpp11", ".inl", ".ipp",
                                         ".tpp",  ".tcc", ".c",   ".cc",   ".cpp",   ".cxx", ".ixx",
                                         ".cppm", ".m",   ".mm",  ".ispc", ".isph",  NULL};

const cbm_lang_module_t cbm_lang_cpp = {"c++", extensions, "::", scan_cpp, tokenize_cpp};
