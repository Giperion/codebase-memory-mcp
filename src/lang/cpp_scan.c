/* The C/C++ language module: picks the build of the scanner core that fits the processor. */
#include "lang/cpp_internal.h"

#include <immintrin.h>
#include <intrin.h>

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

static void scan_cpp(const char *path, const char *source, size_t len, cbm_sym_sink_t *sink) {
    static volatile signed char avx2 = -1; /* every thread finds the same answer */
    if (avx2 < 0) {
        avx2 = has_avx2();
    }
    cpp_tables_init();
    if (len > UINT32_MAX - 64) {
        len = UINT32_MAX - 64;
    }
    bool (*scan)(const char *, const char *, size_t, cbm_sym_sink_t *, bool) = avx2 ? cpp_scan_avx2 : cpp_scan_sse2;
    uint32_t first = sink->count;
    if (!scan(path, source, len, sink, false)) {
        sink->count = first;
        scan(path, source, len, sink, true);
    }
}

/* ISPC kernels are close enough to C, and C++ calls their exported functions by name. ".m" and ".mm" are Objective-C
 * (cpp_objc.h). ".inc" is missing because only the text tells its language. */
static const char *const extensions[] = {".h",    ".hh",  ".hpp", ".hxx",  ".hpp11", ".inl", ".ipp",
                                         ".tpp",  ".tcc", ".c",   ".cc",   ".cpp",   ".cxx", ".ixx",
                                         ".cppm", ".m",   ".mm",  ".ispc", ".isph",  NULL};

const cbm_lang_module_t cbm_lang_cpp = {"c++", extensions, "::", scan_cpp};
