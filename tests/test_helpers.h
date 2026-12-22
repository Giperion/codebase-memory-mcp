/*
 * test_helpers.h — Test fixture helpers: files, directories, temp paths.
 *
 * Built on compat.h/compat_fs.h, the same layer as the product code.
 */
#ifndef TEST_HELPERS_H
#define TEST_HELPERS_H

#include "../src/foundation/compat.h"
#include "../src/foundation/compat_fs.h"
#include "../src/foundation/platform.h"
#include "../src/foundation/win_utf8.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ── Path building ────────────────────────────────────────────── */

/* Build a path from base + relative. Uses a static buffer — not reentrant.
 * Usage: th_write_file(TH_PATH(base, "src/main.cpp"), "content"); */
#define TH_PATH(base, rel) th_path_join(base, rel)

static inline const char *th_path_join(const char *base, const char *rel) {
    static char buf[4][1024];
    static int idx = 0;
    int i = idx;
    idx = (idx + 1) & 3;
    snprintf(buf[i], sizeof(buf[i]), "%s/%s", base, rel);
    return buf[i];
}

/* ── File writing ─────────────────────────────────────────────── */

/* Write content to a file, creating parent directories as needed. */
static inline int th_write_file(const char *path, const char *content) {
    /* Create parent directories */
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s", path);
    char *last_slash = strrchr(dir, '/');
    char *last_bslash = strrchr(dir, '\\');
    if (last_bslash && (!last_slash || last_bslash > last_slash)) {
        last_slash = last_bslash;
    }
    if (last_slash) {
        *last_slash = '\0';
        cbm_mkdir_p(dir, 0755);
    }

    FILE *f = cbm_fopen(path, "wb");
    if (!f) {
        return -1;
    }
    if (content && content[0]) {
        fputs(content, f);
    }
    fclose(f);
    return 0;
}

/* Append content to a file. */
static inline int th_append_file(const char *path, const char *content) {
    FILE *f = cbm_fopen(path, "ab");
    if (!f) {
        return -1;
    }
    if (content && content[0]) {
        fputs(content, f);
    }
    fclose(f);
    return 0;
}

/* ── Directory creation ───────────────────────────────────────── */

/* Create a directory and all parents. Returns 0 on success. */
static inline int th_mkdir_p(const char *path) {
    return cbm_mkdir_p(path, 0755) ? 0 : -1;
}

/* ── Recursive directory removal ──────────────────────────────── */

/* Delete a file or a junction, also a read-only one (Git for Windows marks loose
 * objects read-only). */
static inline int th_unlink_force(const char *path) {
    int result = cbm_unlink(path);
    if (result != 0) {
        wchar_t *wide = cbm_path_to_wide(path);
        DWORD attributes = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            result = RemoveDirectoryW(wide) ? 0 : -1;
        } else if (attributes != INVALID_FILE_ATTRIBUTES &&
                   (attributes & FILE_ATTRIBUTE_READONLY) != 0U &&
                   SetFileAttributesW(wide, attributes & ~((DWORD)FILE_ATTRIBUTE_READONLY))) {
            result = cbm_unlink(path);
        }
        free(wide);
    }
    return result;
}

/* Make `link` a junction to the existing directory `target`: the one kind of
 * link that needs no privilege. Returns 0 on success. */
static inline int th_make_junction(const char *target, const char *link) {
    char command[2200];
    snprintf(command, sizeof(command), "mklink /J \"%s\" \"%s\" >nul", link, target);
    for (char *p = command + sizeof("mklink /J"); *p; p++) {
        if (*p == '/') {
            *p = '\\';
        }
    }
    return system(command);
}

/* Remove a file or directory tree recursively. */
static inline int th_rmtree(const char *path) {
    /* The product's wrappers preserve UTF-8 and add the extended-length prefix;
     * narrow CRT stat() silently treats paths beyond MAX_PATH as absent and
     * leaves their parents nonempty. */
    if (!cbm_file_exists(path)) {
        return 0; /* doesn't exist — success */
    }

    if (!cbm_is_dir(path)) {
        return th_unlink_force(path);
    }

    /* Directory — recurse into children */
    cbm_dir_t *d = cbm_opendir(path);
    if (!d) {
        return -1;
    }

    cbm_dirent_t *entry;
    int rc = 0;
    while ((entry = cbm_readdir(d)) != NULL) {
        if (strcmp(entry->name, ".") == 0 || strcmp(entry->name, "..") == 0) {
            continue;
        }
        char child[1024];
        snprintf(child, sizeof(child), "%s/%s", path, entry->name);
        if (entry->is_dir) {
            if (th_rmtree(child) != 0) {
                rc = -1;
            }
        } else {
            if (th_unlink_force(child) != 0) {
                rc = -1;
            }
        }
    }
    cbm_closedir(d);
    if (cbm_rmdir(path) != 0) {
        rc = -1;
    }
    return rc;
}

/* ── Temp directory creation ──────────────────────────────────── */

/* Create a temporary directory. Returns static buffer with path.
 * Pattern: prefix is used as part of the dirname. */
static inline char *th_mktempdir(const char *prefix) {
    static char buf[256];
    snprintf(buf, sizeof(buf), "%s\\%s_XXXXXX", cbm_tmpdir(), prefix);
    if (!cbm_mkdtemp(buf)) {
        return NULL;
    }
    return buf;
}

/* ── Cleanup helper ───────────────────────────────────────────── */

/* Remove a temp directory tree. Safe to call with NULL. */
static inline void th_cleanup(const char *path) {
    if (path && path[0]) {
        th_rmtree(path);
    }
}

/* ── Inherited git repository environment (#2003) ─────────────── */

/* Git exports repository-local variables into hooks (GIT_DIR, GIT_INDEX_FILE,
 * ...), and they take precedence over `git -C <dir>`: a test runner started
 * from a hook would run every fixture's git command on the caller's real
 * repository. This is the list `git rev-parse --local-env-vars` prints; the
 * runner clears it once at startup. */
static const char *const th_git_repo_env_vars[] = {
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

static inline void th_clear_git_repo_env(void) {
    for (size_t i = 0U; i < sizeof(th_git_repo_env_vars) / sizeof(th_git_repo_env_vars[0]); i++) {
        (void)cbm_unsetenv(th_git_repo_env_vars[i]);
    }
}

#endif /* TEST_HELPERS_H */
