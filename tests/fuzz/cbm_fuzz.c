/*
 * cbm_fuzz.c — libFuzzer target for the code that reads untrusted source files.
 *
 * Input: "<file name>\n<source>". The language comes from the file name exactly
 * as discovery would pick it, the source goes through the full per-file
 * extraction (tree-sitter grammar, extractors, type resolution), so one corpus
 * reaches every language.
 *
 * Build it with -fsanitize=address,fuzzer; the core and vendored libraries need
 * -fsanitize=address,fuzzer-no-link (they report the coverage) and
 * -D_DISABLE_STL_ANNOTATION; mimalloc must not replace malloc here
 * (MI_MALLOC_OVERRIDE=0). Run it as
 *   cbm_fuzz <directory for new inputs> tests/fuzz/corpus
 */
#include "cbm.h"
#include "discover/discover.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    FUZZ_NAME_MAX = 128,
    FUZZ_BUDGET_MICROS = 2000000, /* a hang is a finding; a slow parse is not */
};

int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc;
    (void)argv;
    cbm_alloc_init();
    return cbm_init();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t scan = size < FUZZ_NAME_MAX ? size : FUZZ_NAME_MAX;
    const uint8_t *newline = scan > 0 ? memchr(data, '\n', scan) : NULL;
    if (!newline) {
        return 0;
    }
    char name[FUZZ_NAME_MAX];
    size_t name_length = (size_t)(newline - data);
    memcpy(name, data, name_length);
    name[name_length] = '\0';
    if (name_length > 0 && name[name_length - 1] == '\r') {
        name[name_length - 1] = '\0'; /* a seed checked out with CRLF */
    }
    CBMLanguage language = cbm_language_for_filename(name);
    if (language == CBM_LANG_COUNT) {
        return 0;
    }

    /* The pipeline hands extraction a buffer with a terminator after source_len
     * bytes, and parts of it rely on that. Fuzz the contract production honours. */
    size_t length = size - name_length - 1;
    char *source = malloc(length + 1);
    if (!source) {
        return 0;
    }
    memcpy(source, newline + 1, length);
    source[length] = '\0';
    cbm_free_result(cbm_extract_file(source, (int)length, language, "fuzz", name,
                                     FUZZ_BUDGET_MICROS, NULL, NULL));
    free(source);
    return 0;
}
