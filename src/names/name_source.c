#include "names/name_source.h"

#include "discover/discover.h"
#include "foundation/crash_marker.h"
#include "foundation/limits.h"
#include "foundation/win_utf8.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

enum { PADDING = 64, FIRST_BUFFER = 1024 * 1024 };

static bool reserve(cbm_source_t *source, size_t needed, size_t keep) {
    if (needed <= source->cap) {
        return true;
    }
    size_t cap = needed < FIRST_BUFFER ? FIRST_BUFFER : needed + needed / 8;
    char *grown = malloc(cap);
    if (!grown) {
        return false;
    }
    if (keep) {
        memcpy(grown, source->memory, keep);
    }
    free(source->memory);
    source->memory = grown;
    source->cap = cap;
    return true;
}

void cbm_source_free(cbm_source_t *source) {
    free(source->memory);
    *source = (cbm_source_t){0};
}

const char *cbm_source_status_text(cbm_source_status_t status) {
    static const char *const texts[] = {"", "cannot be read", "larger than CBM_MAX_FILE_BYTES", "out of memory"};
    return texts[status];
}

static cbm_source_status_t read_all(cbm_source_t *source, HANDLE file, uint64_t size) {
    size_t used = 0;
    for (;;) {
        /* One byte more than expected: a short read then shows the end, without another call. */
        if (used >= size) {
            size = used ? used * 2ull : size;
        }
        if (size > (uint64_t)cbm_max_file_bytes()) {
            return CBM_SOURCE_TOO_LARGE;
        }
        size_t wanted = (size_t)(size + 1 - used);
        DWORD done = 0;
        if (!reserve(source, used + wanted + PADDING, used)) {
            return CBM_SOURCE_NO_MEMORY;
        }
        if (!ReadFile(file, source->memory + used, wanted < MAXDWORD / 2 ? (DWORD)wanted : MAXDWORD / 2, &done, NULL)) {
            return CBM_SOURCE_UNREADABLE;
        }
        used += done;
        if (used <= size && done < wanted) {
            break;
        }
    }
    source->text = source->memory;
    source->len = used;
    memset(source->memory + used, 0, PADDING);
    return CBM_SOURCE_OK;
}

static cbm_source_status_t from_utf16(cbm_source_t *source) {
    size_t count = source->len / sizeof(wchar_t) - 1;
    wchar_t *wide = (wchar_t *)(void *)(source->text + sizeof(wchar_t));
    if (source->text[0] == '\xFE') {
        for (size_t i = 0; i < count; i++) {
            wide[i] = _byteswap_ushort(wide[i]);
        }
    }
    int len = count && count < INT32_MAX ? WideCharToMultiByte(CP_UTF8, 0, wide, (int)count, NULL, 0, NULL, NULL) : 0;
    char *utf8 = malloc((size_t)len + PADDING);
    if (!utf8) {
        return CBM_SOURCE_NO_MEMORY;
    }
    if (len) {
        WideCharToMultiByte(CP_UTF8, 0, wide, (int)count, utf8, len, NULL, NULL);
    }
    memset(utf8 + len, 0, PADDING);
    free(source->memory);
    *source = (cbm_source_t){.memory = utf8, .cap = (size_t)len + PADDING, .text = utf8, .len = (size_t)len};
    return CBM_SOURCE_OK;
}

cbm_source_status_t cbm_source_read(cbm_source_t *source, const wchar_t *path, uint64_t size) {
    source->text = NULL;
    source->len = 0;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return CBM_SOURCE_UNREADABLE;
    }
    cbm_source_status_t status = read_all(source, file, size);
    CloseHandle(file);
    if (status != CBM_SOURCE_OK || source->len < 2) {
        return status;
    }
    if (memcmp(source->text, "\xFF\xFE", 2) == 0 || memcmp(source->text, "\xFE\xFF", 2) == 0) {
        return from_utf16(source);
    }
    if (source->len >= 3 && memcmp(source->text, "\xEF\xBB\xBF", 3) == 0) {
        source->text += 3;
        source->len -= 3;
    }
    return CBM_SOURCE_OK;
}

const char **cbm_source_extensions(void) {
    static const CBMLanguage languages[] = {CBM_LANG_C, CBM_LANG_CPP};
    return cbm_language_extensions(languages, sizeof(languages) / sizeof(languages[0]));
}

const cbm_lang_module_t *cbm_source_lang(const char *path, const cbm_source_t *source) {
    const cbm_lang_module_t *lang = cbm_lang_for_path(path);
    if (lang) {
        return lang;
    }
    const char *name = path;
    for (const char *p = path; *p; p++) {
        name = *p == '/' || *p == '\\' ? p + 1 : name;
    }
    CBMLanguage known = cbm_language_for_filename(name);
    const char *dot = strrchr(name, '.');
    if (known == CBM_LANG_COUNT && dot && _stricmp(dot, ".inc") == 0) {
        char start[4096];
        size_t len = source->len < sizeof(start) - 1 ? source->len : sizeof(start) - 1;
        memcpy(start, source->text, len);
        start[len] = '\0';
        known = cbm_language_for_inc_text(start);
    }
    return known == CBM_LANG_C || known == CBM_LANG_CPP ? cbm_lang_for_path("x.cpp") : NULL;
}

static __declspec(noinline) void call_scan(const cbm_lang_module_t *lang, const char *path, const cbm_source_t *source,
                                           cbm_sym_sink_t *sink) {
    cbm_test_fault("names", path);
    lang->scan(path, source->text, source->len, sink);
}

bool cbm_source_scan(const cbm_lang_module_t *lang, const char *path, const cbm_source_t *source,
                     cbm_sym_sink_t *sink) {
    cbm_sym_sink_reset(sink);
    unsigned long code = 0;
    __try {
        call_scan(lang, path, source, sink);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        code = GetExceptionCode();
    }
    if (code == EXCEPTION_STACK_OVERFLOW) {
        _resetstkoflw();
    }
    if (code) {
        cbm_sym_sink_init(sink); /* what it pointed to may be damaged: leaked on purpose */
    }
    return !code;
}
