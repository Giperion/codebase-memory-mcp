/*
 * language.c — Language detection from filename and extension.
 *
 * Maps file extensions to CBMLanguage enum values. Consults the process-global
 * user config (set via cbm_set_user_lang_config) before the built-in lookup
 * table. A new language is an entry in EXT_TABLE and LANG_NAMES here and in
 * LANG_NAME_TABLE (userconfig.c).
 */
#include "discover/discover.h"
#include "discover/userconfig.h"
#include "cbm.h" // CBMLanguage, CBM_LANG_*

#include "foundation/constants.h"
#include "foundation/compat_fs.h"

#define SLEN(s) (sizeof(s) - 1)
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Extension → Language lookup table ───────────────────────────── */

typedef struct {
    const char *ext; /* including dot, e.g. ".cpp" */
    CBMLanguage language;
} ext_entry_t;

static const ext_entry_t EXT_TABLE[] = {
    /* C */
    {".c", CBM_LANG_C},

    /* C++ */
    {".cc", CBM_LANG_CPP},
    {".ccm", CBM_LANG_CPP},
    {".cpp", CBM_LANG_CPP},
    {".cppm", CBM_LANG_CPP},
    {".cxx", CBM_LANG_CPP},
    {".h", CBM_LANG_CPP},
    {".hh", CBM_LANG_CPP},
    {".hpp", CBM_LANG_CPP},
    {".hxx", CBM_LANG_CPP},
    {".inl", CBM_LANG_CPP},
    {".ipp", CBM_LANG_CPP},
    {".ixx", CBM_LANG_CPP},
    {".tpp", CBM_LANG_CPP},
    /* CUDA */
    {".cu", CBM_LANG_CPP},
    {".cuh", CBM_LANG_CPP},

    /* C# */
    {".cs", CBM_LANG_CSHARP},
    /* Razor components, pages and views. The C# grammar recovers the @code /
     * @{ } / @functions blocks; the surrounding markup parses as ERROR regions
     * and is reported via parse_partial, which is why this is a best-effort
     * mapping rather than a dedicated grammar. */
    {".razor", CBM_LANG_CSHARP},
    {".cshtml", CBM_LANG_CSHARP},

    /* Rust */
    {".rs", CBM_LANG_RUST},
};

#define EXT_TABLE_SIZE (sizeof(EXT_TABLE) / sizeof(EXT_TABLE[0]))

/* ── Language names ──────────────────────────────────────────────── */

static const char *LANG_NAMES[CBM_LANG_COUNT] = {
    [CBM_LANG_C] = "C",
    [CBM_LANG_CPP] = "C++",
    [CBM_LANG_CSHARP] = "C#",
    [CBM_LANG_RUST] = "Rust",
};

/* ── Public API ──────────────────────────────────────────────────── */

CBMLanguage cbm_language_for_extension(const char *ext) {
    if (!ext || !ext[0]) {
        return CBM_LANG_COUNT;
    }

    /* Check user-defined overrides first */
    const cbm_userconfig_t *ucfg = cbm_get_user_lang_config();
    if (ucfg) {
        CBMLanguage ulang = cbm_userconfig_lookup(ucfg, ext);
        if (ulang != CBM_LANG_COUNT) {
            return ulang;
        }
    }

    for (size_t i = 0; i < EXT_TABLE_SIZE; i++) {
        if (strcmp(EXT_TABLE[i].ext, ext) == 0) {
            return EXT_TABLE[i].language;
        }
    }
    return CBM_LANG_COUNT;
}

CBMLanguage cbm_language_for_filename(const char *filename) {
    if (!filename || !filename[0]) {
        return CBM_LANG_COUNT;
    }
    const char *last_dot = strrchr(filename, '.');
    if (!last_dot) {
        return CBM_LANG_COUNT;
    }

    /* Compound extensions (e.g. ".generated.h") come from the user config only:
     * scan from the first dot in the basename toward the last (#258). */
    const cbm_userconfig_t *ucfg = cbm_get_user_lang_config();
    for (const char *p = strchr(filename, '.'); ucfg && p && p < last_dot;
         p = strchr(p + SKIP_ONE, '.')) {
        CBMLanguage lang = cbm_userconfig_lookup(ucfg, p);
        if (lang != CBM_LANG_COUNT) {
            return lang;
        }
    }

    return cbm_language_for_extension(last_dot);
}

const char **cbm_language_extensions(const CBMLanguage *languages, size_t count) {
    const cbm_userconfig_t *ucfg = cbm_get_user_lang_config();
    size_t user_count = ucfg && ucfg->count > 0 ? (size_t)ucfg->count : 0;
    const char **list = malloc((EXT_TABLE_SIZE + user_count + 2) * sizeof(*list));
    size_t used = 0;
    for (size_t i = 0; list && i < EXT_TABLE_SIZE + user_count; i++) {
        bool builtin = i < EXT_TABLE_SIZE;
        const char *ext = builtin ? EXT_TABLE[i].ext : ucfg->entries[i - EXT_TABLE_SIZE].ext;
        CBMLanguage lang = builtin ? EXT_TABLE[i].language : ucfg->entries[i - EXT_TABLE_SIZE].lang;
        bool wanted = false;
        for (size_t k = 0; k < count && !wanted; k++) {
            wanted = languages[k] == lang;
        }
        if (wanted) {
            list[used++] = ext;
        }
    }
    if (list) {
        list[used++] = ".inc";
        list[used] = NULL;
    }
    return list;
}

const char *cbm_language_name(CBMLanguage lang) {
    if (lang < 0 || lang >= CBM_LANG_COUNT) {
        return "Unknown";
    }
    return LANG_NAMES[lang] ? LANG_NAMES[lang] : "Unknown";
}

/* ── .inc content probe ──────────────────────────────────────────── */

/* A complete leading token, followed by whitespace or punctuation, within a
 * single line. In particular #include_extra is not #include. */
static const char *lang_inc_word(const char *line, const char *end, const char *word) {
    size_t n = strlen(word);
    if ((size_t)(end - line) < n || strncmp(line, word, n) != 0 ||
        (line + n < end && (isalnum((unsigned char)line[n]) || line[n] == '_'))) {
        return NULL;
    }
    line += n;
    while (line < end && isspace((unsigned char)*line)) {
        line++;
    }
    return line;
}

/* Recipes can embed C in quoted strings or shell/Python tasks. Recognize the
 * recipe's own syntax before inspecting those bodies as standalone C code. */
static bool lang_inc_recipe_line(const char *line, const char *end) {
    static const char *const words[] = {"require", "include", "inherit", "addtask", "python", NULL};
    for (int i = 0; words[i]; i++) {
        const char *tail = lang_inc_word(line, end, words[i]);
        if (tail && tail > line + strlen(words[i])) {
            return true;
        }
    }
    if ((size_t)(end - line) >= SLEN("do_") && strncmp(line, "do_", SLEN("do_")) == 0) {
        return true;
    }
    const char *p = line;
    while (p < end && (isalnum((unsigned char)*p) || *p == '_' || *p == ':' || *p == '[' ||
                       *p == ']' || *p == '-' || *p == '.')) {
        p++;
    }
    if (p == line) {
        return false;
    }
    while (p < end && isspace((unsigned char)*p)) {
        p++;
    }
    return p < end && (*p == '=' || ((*p == '?' || *p == '+' || *p == ':' || *p == '.') &&
                                     p + SKIP_ONE < end && p[SKIP_ONE] == '='));
}

/* Skip only leading whitespace and C comments, keeping block-comment state
 * across lines. Recipe strings and bodies are handled before looking for C. */
static const char *lang_inc_code(const char *line, const char *end, bool *block_comment) {
    while (line < end) {
        if (*block_comment) {
            const char *close = strstr(line, "*/");
            if (!close || close >= end) {
                return end;
            }
            line = close + SLEN("*/");
            *block_comment = false;
            continue;
        }
        if (isspace((unsigned char)*line)) {
            line++;
            continue;
        }
        if ((size_t)(end - line) >= SLEN("/*") && strncmp(line, "/*", SLEN("/*")) == 0) {
            *block_comment = true;
            line += SLEN("/*");
            continue;
        }
        break;
    }
    return line;
}

static bool lang_inc_c_code(const char *line, const char *end) {
    static const char *const words[] = {
        "extern", "static", "typedef", "namespace", "template",
        "struct", "class",  "int",     "void",      NULL,
    };
    for (int i = 0; words[i]; i++) {
        const char *tail = lang_inc_word(line, end, words[i]);
        if (tail && tail < end && *tail != '=') {
            return true;
        }
    }
    const char *tail = lang_inc_word(line, end, "if");
    return tail && tail < end && *tail == '(';
}

/* `#include "..."` or `#include <...>`; line is at the '#'. */
static bool lang_inc_include(const char *line, const char *end) {
    line += SKIP_ONE;
    while (line < end && isspace((unsigned char)*line)) {
        line++;
    }
    const char *tail = lang_inc_word(line, end, "include");
    return tail && tail < end && (*tail == '"' || *tail == '<');
}

/* .inc is shared by C/C++ and other languages (BitBake recipes among them).
 * Select C++ for explicit C-family code (including C fragments); do not infer
 * an enclosing include context. Anything else is not indexed. */
static CBMLanguage lang_inc_text(const char *buf) {
    bool c_family = false;
    bool block_comment = false;
    const char *line = buf;
    while (*line) {
        const char *end = strchr(line, '\n');
        if (!end) {
            end = line + strlen(line);
        }
        const char *code = lang_inc_code(line, end, &block_comment);
        line = *end ? end + SKIP_ONE : end;
        if (code == end) {
            continue;
        }
        if (*code == '#') {
            c_family = c_family || lang_inc_include(code, end);
            continue;
        }
        if ((size_t)(end - code) >= SLEN("//") && strncmp(code, "//", SLEN("//")) == 0) {
            continue;
        }
        if (!c_family && lang_inc_recipe_line(code, end)) {
            return CBM_LANG_COUNT;
        }
        c_family = c_family || lang_inc_c_code(code, end);
    }
    return c_family ? CBM_LANG_CPP : CBM_LANG_COUNT;
}

CBMLanguage cbm_language_for_inc_text(const char *text) {
    return lang_inc_text(text);
}

CBMLanguage cbm_disambiguate_inc(const char *path) {
    enum { INC_PROBE = CBM_SZ_4K };
    char buf[INC_PROBE + SKIP_ONE];
    FILE *f = path ? cbm_fopen(path, "rb") : NULL;
    if (!f) {
        return CBM_LANG_COUNT;
    }
    size_t n = fread(buf, SKIP_ONE, INC_PROBE, f);
    (void)fclose(f);
    buf[n] = '\0';
    return lang_inc_text(buf);
}

CBMLanguage cbm_language_for_file(const char *filename, const char *path) {
    CBMLanguage lang = cbm_language_for_filename(filename);
    if (lang == CBM_LANG_COUNT && filename) {
        const char *dot = strrchr(filename, '.');
        if (dot && strcmp(dot, ".inc") == 0) {
            return cbm_disambiguate_inc(path);
        }
    }
    return lang;
}
