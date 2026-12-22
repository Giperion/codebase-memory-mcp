#include "discover/gitignore_internal.h"

#include <string.h>

static bool glob_match(const char *pat, const char *str, int *budget);

static bool glob_match_doublestar_slash(const char *pat, const char *str, int *budget) {
    if (glob_match(pat, str, budget)) {
        return true;
    }
    for (const char *s = str;; s++) {
        if (!*s) {
            return false;
        }
        if (*s == '/' && glob_match(pat, s + 1, budget)) {
            return true;
        }
    }
}

static bool glob_match_doublestar_any(const char *pat, const char *str, int *budget) {
    for (const char *s = str;; s++) {
        if (glob_match(pat, s, budget)) {
            return true;
        }
        if (!*s) {
            return false;
        }
    }
}

static bool glob_match_star(const char *pat, const char *str, int *budget) {
    for (const char *s = str;; s++) {
        if (glob_match(pat, s, budget)) {
            return true;
        }
        if (!*s || *s == '/') {
            return false;
        }
    }
}

static bool glob_match_charclass(const char *pat, char ch, const char **pat_out) {
    bool negate_class = false;
    if (*pat == '!' || *pat == '^') {
        negate_class = true;
        pat++;
    }
    bool matched = false;
    char prev = 0;
    while (*pat && *pat != ']') {
        bool range = *pat == '-' && prev && pat[1] && pat[1] != ']';
        if (range) {
            pat++;
        }
        if (*pat == '\\') {
            pat++;
            if (!*pat) {
                return false;
            }
        }
        if (range ? ch >= prev && ch <= *pat : ch == *pat) {
            matched = true;
        }
        prev = *pat;
        pat++;
    }
    if (*pat != ']') {
        return false;
    }
    pat++;
    *pat_out = pat;
    return negate_class ? !matched : matched;
}

/* pat is at a '*'. As in git, a run of two or more stars crosses '/' only when
 * it is a whole path component; any other run is an ordinary '*'. Like git, an
 * escaped '/' also ends the component, but the run then matches at least up to
 * a '/' and never zero directories. */
static bool glob_match_doublestar(const char *pat, const char *str, bool component_start,
                                  int *budget) {
    const char *end = pat;
    while (*end == '*') {
        end++;
    }
    if (component_start && end - pat > 1) {
        if (*end == '\0') {
            return true;
        }
        if (*end == '/') {
            return glob_match_doublestar_slash(end + 1, str, budget);
        }
        if (*end == '\\' && end[1] == '/') {
            return glob_match_doublestar_any(end, str, budget);
        }
    }
    return glob_match_star(end, str, budget);
}

static bool glob_match(const char *pat, const char *str, int *budget) {
    if (--*budget <= 0) {
        return false;
    }
    const char *start = pat;
    while (*pat && *str) {
        if (*pat == '*') {
            /* A recursive call never starts inside a run of stars, so a run at
             * `start` follows a '/' or begins the pattern. */
            return glob_match_doublestar(pat, str, pat == start || pat[-1] == '/', budget);
        }
        if (*pat == '?') {
            if (*str == '/') {
                return false;
            }
            pat++;
            str++;
            continue;
        }
        if (*pat == '[') {
            const char *next = NULL;
            if (*str == '/' || !glob_match_charclass(pat + 1, *str, &next)) {
                return false;
            }
            pat = next;
            str++;
            continue;
        }
        /* A backslash makes the next character literal; a trailing one leaves
         * the NUL here, which matches nothing. */
        if (*pat == '\\') {
            pat++;
        }
        if (*pat != *str) {
            return false;
        }
        pat++;
        str++;
    }
    while (*pat == '*') {
        pat++;
    }
    return *pat == '\0' && *str == '\0';
}

static bool glob_match_bounded(const char *pat, const char *str) {
    int budget = GI_MATCH_MAX_STEPS;
    return glob_match(pat, str, &budget);
}

static const char *gi_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static bool match_unrooted(const char *pattern, const char *path, const char *basename) {
    if (glob_match_bounded(pattern, basename)) {
        return true;
    }
    if (!strchr(path, '/')) {
        return false;
    }
    const char *suffix = path;
    while (*suffix) {
        if (glob_match_bounded(pattern, suffix)) {
            return true;
        }
        const char *next = strchr(suffix, '/');
        if (!next) {
            break;
        }
        suffix = next + 1;
    }
    return false;
}

int gi_core_match(const gi_pattern_t *rows, size_t count, const char *path, bool is_directory) {
    const char *basename = gi_basename(path);
    int matched = 0;
    for (size_t i = 0; i < count; i++) {
        const gi_pattern_t *pattern = &rows[i];
        if (pattern->dir_only && !is_directory) {
            continue;
        }
        bool this_match = pattern->rooted ? glob_match_bounded(pattern->pattern, path)
                                          : match_unrooted(pattern->pattern, path, basename);
        if (this_match) {
            matched = pattern->negated ? -1 : 1;
        }
    }
    return matched;
}
