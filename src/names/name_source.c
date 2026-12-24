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
    static const char *const texts[] = {"", "cannot be read", "larger than CBM_MAX_FILE_BYTES",
                                        "no text: many zero bytes", "out of memory"};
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

typedef enum { PLAIN = 0, UTF16_LITTLE, UTF16_BIG, NO_TEXT } encoding_t;

/* Source text is mostly ASCII, so in UTF-16 every other byte is zero. In UTF-8 a zero byte is an
 * accident. */
static encoding_t guess_encoding(const cbm_source_t *source) {
    enum { LOOK_AT = 4096 };
    size_t pairs = (source->len < LOOK_AT ? source->len : LOOK_AT) / 2;
    size_t zeros[2] = {0, 0};
    if (!pairs || !memchr(source->text, 0, pairs * 2)) {
        return PLAIN;
    }
    for (size_t i = 0; i < pairs * 2; i++) {
        zeros[i & 1] += source->text[i] == 0;
    }
    for (int high = 0; high < 2; high++) {
        if (zeros[high] * 4 > pairs * 3 && zeros[!high] * 50 < pairs) {
            return high ? UTF16_LITTLE : UTF16_BIG;
        }
    }
    return (zeros[0] + zeros[1]) * 10 > pairs * 2 ? NO_TEXT : PLAIN;
}

static cbm_source_status_t from_utf16(cbm_source_t *source, size_t mark, bool big_endian) {
    size_t count = source->len / sizeof(wchar_t) - mark;
    wchar_t *wide = (wchar_t *)(void *)(source->text + mark * sizeof(wchar_t));
    if (big_endian) {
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

/* Closes the file. */
static cbm_source_status_t read_text(cbm_source_t *source, HANDLE file, uint64_t size) {
    source->text = NULL;
    source->len = 0;
    if (file == INVALID_HANDLE_VALUE) {
        return CBM_SOURCE_UNREADABLE;
    }
    cbm_source_status_t status = read_all(source, file, size);
    CloseHandle(file);
    if (status != CBM_SOURCE_OK || source->len < 2) {
        return status;
    }
    if (memcmp(source->text, "\xFF\xFE", 2) == 0 || memcmp(source->text, "\xFE\xFF", 2) == 0) {
        return from_utf16(source, 1, source->text[0] == '\xFE');
    }
    if (source->len >= 3 && memcmp(source->text, "\xEF\xBB\xBF", 3) == 0) {
        source->text += 3;
        source->len -= 3;
        return CBM_SOURCE_OK;
    }
    encoding_t encoding = guess_encoding(source);
    if (encoding == UTF16_LITTLE || encoding == UTF16_BIG) {
        return from_utf16(source, 0, encoding == UTF16_BIG);
    }
    return encoding == NO_TEXT ? CBM_SOURCE_NO_TEXT : CBM_SOURCE_OK;
}

enum { SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE };

cbm_source_status_t cbm_source_read(cbm_source_t *source, const wchar_t *path, uint64_t size) {
    enum { TRIES = 5, WAIT_MS = 20 }; /* somebody is saving it just now */
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int i = 0; i < TRIES && file == INVALID_HANDLE_VALUE; i++) {
        Sleep(i ? WAIT_MS : 0);
        file = CreateFileW(path, GENERIC_READ, SHARE_ALL, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (file == INVALID_HANDLE_VALUE && GetLastError() != ERROR_SHARING_VIOLATION) {
            break;
        }
    }
    return read_text(source, file, size);
}

cbm_source_status_t cbm_source_read_id(cbm_source_t *source, void *volume, uint64_t id, uint64_t size) {
    FILE_ID_DESCRIPTOR file = {.dwSize = sizeof(file), .Type = FileIdType, .FileId.QuadPart = (LONGLONG)id};
    return read_text(source, OpenFileById(volume, &file, GENERIC_READ, SHARE_ALL, NULL, FILE_FLAG_SEQUENTIAL_SCAN),
                     size);
}

cbm_source_status_t cbm_source_read_below(cbm_source_t *source, void *volume, wchar_t *path, size_t folder_len,
                                          const char *file, uint64_t id, uint64_t size) {
    if (id && volume != INVALID_HANDLE_VALUE) {
        cbm_source_status_t status = cbm_source_read_id(source, volume, id, size);
        if (status != CBM_SOURCE_UNREADABLE) {
            return status;
        }
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, file, -1, path + folder_len, CBM_SOURCE_PATH - 1 - (int)folder_len);
    for (int i = 0; i < len; i++) {
        path[folder_len + i] = path[folder_len + i] == L'/' ? L'\\' : path[folder_len + i];
    }
    return len ? cbm_source_read(source, path, size) : CBM_SOURCE_UNREADABLE;
}

static bool holds(const char *const *list, const char *wanted) {
    while (*list && strcmp(*list, wanted) != 0) {
        list++;
    }
    return *list != NULL;
}

const char **cbm_source_extensions(void) {
    static const CBMLanguage languages[] = {CBM_LANG_C, CBM_LANG_CPP};
    const char **known = cbm_language_extensions(languages, sizeof(languages) / sizeof(languages[0]));
    size_t used = 0, more = 1;
    while (known && known[used]) {
        used++;
    }
    for (size_t m = 0; cbm_lang_modules[m]; m++) {
        for (const char *const *e = cbm_lang_modules[m]->extensions; *e; e++) {
            more++;
        }
    }
    const char **all = known ? realloc((void *)known, (used + more) * sizeof(*all)) : NULL;
    if (!all) {
        free((void *)known);
        return NULL;
    }
    for (size_t m = 0; cbm_lang_modules[m]; m++) { /* they read more than the graph stage: ".mm", ".ispc" */
        for (const char *const *e = cbm_lang_modules[m]->extensions; *e; e++) {
            if (!holds(all, *e)) {
                all[used++] = *e;
                all[used] = NULL;
            }
        }
    }
    return all;
}

/* The first text that is neither blank nor a comment. */
static const char *skip_comments(const char *text) {
    for (;;) {
        text += strspn(text, " \t\r\n\f\v");
        const char *end = strncmp(text, "//", 2) == 0   ? strchr(text, '\n')
                          : strncmp(text, "/*", 2) == 0 ? strstr(text + 2, "*/")
                                                        : text;
        if (end == text) {
            return text;
        }
        if (!end) {
            return text + strlen(text);
        }
        text = end + (*end == '\n' ? 1 : 2);
    }
}

/* An .inc file may be written in any language. C and C++ show themselves where the text begins:
 * with a directive, or with a word that starts no line elsewhere. Not "# define": in other
 * languages that is a comment. */
static bool begins_like_cpp(const char *text) {
    static const char *const words[] = {"#define", "#if",   "#ifdef", "#ifndef",   "#include", "#undef",    "#pragma",
                                        "#error",  "#line", "static", "constexpr", "inline",   "namespace", "template",
                                        "typedef", "using", "extern", "struct",    "class",    "enum",      NULL};
    text = skip_comments(text);
    size_t len = *text == '#';
    len += strspn(text + len, "abcdefghijklmnopqrstuvwxyz");
    for (size_t i = 0; words[i]; i++) {
        if (strlen(words[i]) == len && memcmp(text, words[i], len) == 0) {
            return strchr(" \t\r\n(\"<", text[len]) != NULL && text[len];
        }
    }
    return false;
}

/* ".m" is Objective-C, but MATLAB and Mathematica use it too. */
static bool is_other_m_file(const char *path, const char *text) {
    size_t len = strlen(path);
    if (len < 2 || _stricmp(path + len - 2, ".m") != 0) {
        return false;
    }
    text = skip_comments(text);
    return *text && *text != '#' && *text != '@' && !begins_like_cpp(text);
}

const cbm_lang_module_t *cbm_source_lang(const char *path, const cbm_source_t *source) {
    const cbm_lang_module_t *lang = cbm_lang_for_path(path);
    if (lang) {
        return is_other_m_file(path, source->text) ? NULL : lang;
    }
    const char *name = path;
    for (const char *p = path; *p; p++) {
        name = *p == '/' || *p == '\\' ? p + 1 : name;
    }
    CBMLanguage known = cbm_language_for_filename(name);
    const char *dot = strrchr(name, '.');
    if (known == CBM_LANG_COUNT && dot && _stricmp(dot, ".inc") == 0 && *skip_comments(source->text) != '<') { /* PHP */
        char start[4096];
        size_t len = source->len < sizeof(start) - 1 ? source->len : sizeof(start) - 1;
        memcpy(start, source->text, len);
        start[len] = '\0';
        known = cbm_language_for_inc_text(start);
        known = known == CBM_LANG_COUNT && begins_like_cpp(source->text) ? CBM_LANG_CPP : known;
    }
    return known == CBM_LANG_C || known == CBM_LANG_CPP ? cbm_lang_for_path("x.cpp") : NULL;
}

static __declspec(noinline) void call_scan(const cbm_lang_module_t *lang, const char *path, const cbm_source_t *source,
                                           cbm_sym_sink_t *sink, cbm_token_sink_t *tokens) {
    cbm_test_fault("names", path);
    lang->scan(path, source->text, source->len, sink);
    if (tokens && lang->tokenize) {
        lang->tokenize(path, source->text, source->len, sink, tokens);
    }
}

bool cbm_source_scan(const cbm_lang_module_t *lang, const char *path, const cbm_source_t *source,
                     cbm_sym_sink_t *sink) {
    return cbm_source_scan_tokens(lang, path, source, sink, NULL);
}

bool cbm_source_scan_tokens(const cbm_lang_module_t *lang, const char *path, const cbm_source_t *source,
                            cbm_sym_sink_t *sink, cbm_token_sink_t *tokens) {
    cbm_sym_sink_reset(sink);
    if (tokens) {
        cbm_token_sink_reset(tokens);
    }
    unsigned long code = 0;
    __try {
        call_scan(lang, path, source, sink, tokens);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        code = GetExceptionCode();
    }
    if (code == EXCEPTION_STACK_OVERFLOW) {
        _resetstkoflw();
    }
    if (code) {
        cbm_sym_sink_init(sink); /* what they pointed to may be damaged: leaked on purpose */
        if (tokens) {
            cbm_token_sink_init(tokens);
        }
    }
    return !code;
}
