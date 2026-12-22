/*
 * git_env.c — how cbm finds git and the environment it gives it. See git_env.h.
 */
#include "foundation/git_env.h"
#include "foundation/compat_fs.h"
#include "foundation/mem_core.h"
#include "foundation/platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

const char *const cbm_git_repo_env_vars[CBM_GIT_REPO_ENV_VAR_COUNT] = {
    "GIT_ALTERNATE_OBJECT_DIRECTORIES",
    "GIT_CONFIG",
    "GIT_CONFIG_PARAMETERS",
    "GIT_CONFIG_COUNT",
    "GIT_OBJECT_DIRECTORY",
    "GIT_DIR",
    "GIT_WORK_TREE",
    "GIT_IMPLICIT_WORK_TREE",
    "GIT_GRAFT_FILE",
    "GIT_INDEX_FILE",
    "GIT_NO_REPLACE_OBJECTS",
    "GIT_REPLACE_REF_BASE",
    "GIT_PREFIX",
    "GIT_SHALLOW_FILE",
    "GIT_COMMON_DIR",
};

static char git_env_fold(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

/* Does the name part of `entry` (up to '=' or `name_len` chars) equal `var`? */
static bool git_env_name_equals(const char *entry, size_t name_len, const char *var) {
    size_t var_len = strlen(var);
    if (name_len != var_len) {
        return false;
    }
    for (size_t i = 0; i < var_len; i++) {
        if (git_env_fold(entry[i]) != var[i]) {
            return false;
        }
    }
    return true;
}

static bool git_env_name_is_repo_local(const char *name, size_t name_len) {
    for (size_t i = 0; i < CBM_GIT_REPO_ENV_VAR_COUNT; i++) {
        if (git_env_name_equals(name, name_len, cbm_git_repo_env_vars[i])) {
            return true;
        }
    }
    return false;
}

/* Explicit diff flags must not be overridden by the caller's environment.
 * Keep the public repository-local classification and its Git-derived list
 * unchanged; this extra removal belongs only to child construction. */
static bool git_env_name_should_strip(const char *name, size_t name_len) {
    return git_env_name_is_repo_local(name, name_len) ||
           git_env_name_equals(name, name_len, "GIT_DIFF_OPTS");
}

/* Wide entry name → should the child omit it? Names we match are ASCII, so any
 * non-ASCII code unit is an immediate mismatch. Windows keeps per-drive cwd
 * entries ("=C:=C:\\dir") whose name starts with '='; the search for the
 * separator starts at index 1 so they are kept untouched. */
static bool git_env_wide_entry_should_strip(const wchar_t *entry) {
    char name[64] = {0};
    size_t n = 0;
    for (size_t i = 0; entry[i] && (i == 0 || entry[i] != L'='); i++) {
        if (entry[i] > 0x7F || n + 1 >= sizeof(name)) {
            return false;
        }
        name[n++] = (char)entry[i];
    }
    return git_env_name_should_strip(name, n);
}

wchar_t *cbm_git_child_env_block(void) {
    wchar_t *current = GetEnvironmentStringsW();
    if (!current) {
        return NULL;
    }
    size_t kept = 0;
    for (const wchar_t *e = current; *e; e += wcslen(e) + 1) {
        if (!git_env_wide_entry_should_strip(e)) {
            kept += wcslen(e) + 1;
        }
    }
    /* +2: a block that keeps nothing still needs its double terminator. */
    wchar_t *block = (wchar_t *)cbm_alloc(CBM_MEM_CLASS_OTHER, (kept + 2) * sizeof(wchar_t));
    if (!block) {
        FreeEnvironmentStringsW(current);
        return NULL;
    }
    size_t pos = 0;
    for (const wchar_t *e = current; *e; e += wcslen(e) + 1) {
        if (!git_env_wide_entry_should_strip(e)) {
            size_t len = wcslen(e) + 1;
            memcpy(block + pos, e, len * sizeof(wchar_t));
            pos += len;
        }
    }
    block[pos] = L'\0';
    if (pos == 0) {
        block[1] = L'\0';
    }
    FreeEnvironmentStringsW(current);
    return block;
}

void cbm_git_child_env_free(void *env) {
    cbm_free(CBM_MEM_CLASS_OTHER, env);
}

static bool git_env_blank(char c) {
    return c == ' ' || c == '\t';
}

/* Trim blanks and one pair of quotes from a PATH entry. */
static void git_env_trim_entry(const char **entry, size_t *length) {
    bool quoted = false;
    for (;;) {
        while (*length > 0 && git_env_blank((*entry)[0])) {
            (*entry)++;
            (*length)--;
        }
        while (*length > 0 && git_env_blank((*entry)[*length - 1])) {
            (*length)--;
        }
        if (quoted || *length < 2 || (*entry)[0] != '"' || (*entry)[*length - 1] != '"') {
            return;
        }
        (*entry)++;
        *length -= 2;
        quoted = true;
    }
}

/* Drive ("C:\\x") or UNC ("\\\\host"). Empty and relative PATH entries would
 * bring back the current-directory search. */
static bool git_env_path_absolute(const char *path, size_t length) {
    if (length < 3) {
        return false;
    }
    bool drive = ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
                 path[1] == ':' && (path[2] == '\\' || path[2] == '/');
    bool unc = (path[0] == '\\' || path[0] == '/') && (path[1] == '\\' || path[1] == '/') &&
               path[2] != '\\' && path[2] != '/';
    return drive || unc;
}

bool cbm_git_find_executable(char *out, size_t out_len) {
    static const char exe[] = "git.exe";
    if (!out || out_len == 0) {
        return false;
    }
    out[0] = '\0';
    char *path = cbm_env_dup("PATH");
    if (!path) {
        return false;
    }
    bool found = false;
    for (const char *p = path; *p && !found;) {
        const char *end = strchr(p, ';');
        const char *entry = p;
        size_t length = end ? (size_t)(end - p) : strlen(p);
        p = end ? end + 1 : p + length;
        git_env_trim_entry(&entry, &length);
        if (!git_env_path_absolute(entry, length) || length + 1 + sizeof(exe) > out_len) {
            continue;
        }
        snprintf(out, out_len, "%.*s/%s", (int)length, entry, exe);
        cbm_path_info_t info;
        found = cbm_path_info_utf8(out, &info) == CBM_PATH_INFO_OK && !info.is_directory;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, path);
    if (!found) {
        out[0] = '\0';
    }
    return found;
}
