/*
 * pass_pkgmap.c — Package manifests and import resolution.
 *
 * Scans the repository for Cargo.toml manifests and builds a hash table mapping
 * crate names to resolved module QNs, plus the directory of every manifest.
 * This enables IMPORTS edges for imports like "use my_crate::foo". The import
 * resolver below turns C-family #include, C# using and Rust use paths into
 * graph nodes.
 *
 * Integration: the map is built once per run, before the registry build.
 */
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "discover/discover.h"
#include "cbm.h"
#include "helpers.h" /* cbm_fqn_module_source_lang */
#include "foundation/arena.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/hash_table.h"
#include "foundation/log.h"
#include "foundation/mem_core.h"
#include "foundation/platform.h"
#include "foundation/str_util.h"
#include "foundation/win_utf8.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Read an entire file into a core-owned buffer (class extract; release with
 * cbm_free(CBM_MEM_CLASS_EXTRACT, ...)). Returns NULL on failure. */
static char *pkgmap_read_file(const char *path, int *out_len) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    (void)fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > (long)CBM_SZ_1K * CBM_SZ_1K) { /* 1MB cap for manifests */
        (void)fclose(f);
        return NULL;
    }
    char *buf = (char *)cbm_alloc(CBM_MEM_CLASS_EXTRACT, (size_t)size + SKIP_ONE);
    if (!buf) {
        (void)fclose(f);
        return NULL;
    }
    size_t nread = fread(buf, SKIP_ONE, (size_t)size, f);
    (void)fclose(f);
    buf[nread] = '\0';
    *out_len = (int)nread;
    return buf;
}

/* ── Constants ─────────────────────────────────────────────────── */

enum {
    PKGMAP_INIT_CAP = 16,
    PKGMAP_PATH_BUF = 1024,
    PKGMAP_HT_INIT = 64,
    PKGMAP_ITOA_BUF = 16,
    /* Hard ceiling on recursive directory descent. This is the
     * non-negotiable termination guarantee for the manifest walk: even
     * if the filesystem contains directory junctions / symlink cycles
     * (the documented reason the walk was once disabled on Windows),
     * descent stops at this depth so the walk can never hang. 64 is far
     * deeper than any real source tree. */
    PKGMAP_WALK_MAX_DEPTH = 64,
    /* String lengths for manifest parsing (avoid magic numbers in memcmp) */
    TOML_NAME_SP = 5, /* strlen("name ") */
    TOML_NAME_EQ = 5, /* strlen("name=") */
};

/* The package map also records the directory of every Cargo.toml, each under
 * this prefix. No module specifier or crate name starts with a control byte, so
 * such a key never answers a module lookup; only rust_crate_dir reads them. */
#define PKGMAP_CRATE_DIR_KEY \
    "\x01"                   \
    "cargo-dir:"

/* Thread-local int→string for log key-value pairs */
static const char *pkgmap_itoa(int val) {
    static _Thread_local char buf[PKGMAP_ITOA_BUF];
    snprintf(buf, sizeof(buf), "%d", val);
    return buf;
}

/* Check if src at position p starts with literal str of known length. */
static bool at_prefix(const char *p, const char *end, const char *prefix, int prefix_len) {
    return p + prefix_len <= end && memcmp(p, prefix, (size_t)prefix_len) == 0;
}

/* ── Entry collection ─────────────────────────────────────── */

void cbm_pkg_entries_init(cbm_pkg_entries_t *e) {
    e->items = NULL;
    e->count = 0;
    e->cap = 0;
}

static void pkg_entries_push(cbm_pkg_entries_t *e, char *pkg_name, char *entry_rel) {
    if (e->count >= e->cap) {
        int new_cap = e->cap == 0 ? PKGMAP_INIT_CAP : e->cap * SKIP_ONE * PAIR_LEN;
        cbm_pkg_entry_t *tmp = realloc(e->items, new_cap * sizeof(cbm_pkg_entry_t));
        if (!tmp) {
            free(pkg_name);
            free(entry_rel);
            return;
        }
        e->items = tmp;
        e->cap = new_cap;
    }
    e->items[e->count].pkg_name = pkg_name;
    e->items[e->count].entry_rel = entry_rel;
    e->items[e->count].source_rel = NULL;
    e->items[e->count].source_seq = 0;
    e->count++;
}

void cbm_pkg_entries_free(cbm_pkg_entries_t *e) {
    for (int i = 0; i < e->count; i++) {
        free(e->items[i].pkg_name);
        free(e->items[i].entry_rel);
        cbm_free(CBM_MEM_CLASS_OTHER, e->items[i].source_rel);
    }
    free(e->items);
    e->items = NULL;
    e->count = 0;
    e->cap = 0;
}

/* ── Helpers ───────────────────────────────────────────────────── */

/* Get the directory part of a relative path (without trailing slash).
 * Returns heap-allocated string. For "foo.json" returns "". */
static char *path_dirname(const char *rel_path) {
    const char *last = strrchr(rel_path, '/');
    if (!last) {
        return strdup("");
    }
    return cbm_strndup(rel_path, (size_t)(last - rel_path));
}

/* Check if a string ends with a suffix. */
static bool ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    if (suflen > slen) {
        return false;
    }
    return strcmp(s + slen - suflen, suffix) == 0;
}

/* Find a line starting with a prefix in source. Returns pointer to first char
 * after prefix, or NULL. Handles leading whitespace. */
static const char *find_line_value(const char *src, int src_len, const char *prefix) {
    size_t plen = strlen(prefix);
    const char *p = src;
    const char *end = src + src_len;
    while (p < end) {
        /* Skip leading whitespace */
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (p + plen <= end && memcmp(p, prefix, plen) == 0) {
            return p + plen;
        }
        /* Skip to next line */
        while (p < end && *p != '\n') {
            p++;
        }
        if (p < end) {
            p++; /* skip \n */
        }
    }
    return NULL;
}

/* Extract a quoted string value from position. Handles both "..." and '...'
 * Returns heap-allocated string, or NULL. */
static char *extract_quoted(const char *p, const char *end) {
    /* Skip whitespace and = sign */
    while (p < end && (*p == ' ' || *p == '\t' || *p == '=')) {
        p++;
    }
    if (p >= end) {
        return NULL;
    }
    char quote = *p;
    if (quote != '"' && quote != '\'') {
        return NULL;
    }
    p++;
    const char *start = p;
    while (p < end && *p != quote && *p != '\n') {
        p++;
    }
    if (p >= end || *p != quote) {
        return NULL;
    }
    return cbm_strndup(start, (size_t)(p - start));
}

/* ── Manifest parser ───────────────────────────────────────────── */

/* Extract "name" value from a TOML section. Scans from section_start until
 * the next [...] header or EOF. Returns heap string or NULL. */
static char *toml_extract_name(const char *section_start, const char *end) {
    const char *p = section_start;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (p < end && *p == '[') {
            break;
        }
        if (at_prefix(p, end, "name ", TOML_NAME_SP)) {
            return extract_quoted(p + TOML_NAME_SP, end);
        }
        if (at_prefix(p, end, "name=", TOML_NAME_EQ)) {
            return extract_quoted(p + TOML_NAME_EQ, end);
        }
        while (p < end && *p != '\n') {
            p++;
        }
        if (p < end) {
            p++;
        }
    }
    return NULL;
}

/* Build entry path: dir/suffix or just suffix if dir is empty. */
static char *build_entry_path(const char *rel_path, const char *suffix) {
    char *dir = path_dirname(rel_path);
    char buf[PKGMAP_PATH_BUF];
    snprintf(buf, sizeof(buf), "%s%s%s", dir[0] ? dir : "", dir[0] ? "/" : "", suffix);
    free(dir);
    return strdup(buf);
}

/* Rust: Cargo.toml — its directory, and the [package] name when it has one */
static void parse_cargo_toml(const char *source, int source_len, const char *rel_path,
                             cbm_pkg_entries_t *entries) {
    char *dir = path_dirname(rel_path);
    char dir_key[PKGMAP_PATH_BUF];
    int key_len = snprintf(dir_key, sizeof(dir_key), "%s%s", PKGMAP_CRATE_DIR_KEY, dir);
    if (key_len > 0 && (size_t)key_len < sizeof(dir_key)) {
        pkg_entries_push(entries, strdup(dir_key), dir);
    } else {
        free(dir);
    }
    const char *section = find_line_value(source, source_len, "[package]");
    if (!section) {
        return;
    }
    char *name = toml_extract_name(section, source + source_len);
    if (!name) {
        return;
    }
    char *entry = build_entry_path(rel_path, "src/lib");
    pkg_entries_push(entries, name, entry);
}

/* ── Public: manifest detection + parsing ──────────────────────── */

/* Parse one manifest and stamp what it yielded with where it came from. The
 * merge orders manifests by that, and keeps one manifest's entries in the order
 * its parser pushed them. */
bool cbm_pkgmap_try_parse(const char *basename, const char *rel_path, const char *source,
                          int source_len, cbm_pkg_entries_t *entries) {
    if (!basename || !source || source_len <= 0 || !entries ||
        strcmp(basename, "Cargo.toml") != 0) {
        return false;
    }
    int before = entries->count;
    parse_cargo_toml(source, source_len, rel_path, entries);
    for (int i = before; rel_path && i < entries->count; i++) {
        entries->items[i].source_rel = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, rel_path);
        entries->items[i].source_seq = i - before;
    }
    return true;
}

/* ── Merge: entries → hash table ───────────────────────────────── */

/* How far below the repository root an entry sits: 0 for the root itself. */
static int pkgmap_entry_depth(const char *entry_rel) {
    if (!entry_rel[0] || strcmp(entry_rel, ".") == 0) {
        return 0;
    }
    int depth = SKIP_ONE;
    for (const char *p = entry_rel; *p; p++) {
        if (*p == '/') {
            depth++;
        }
    }
    return depth;
}

/* Merge order: by package name, then the manifest nearest the repository root,
 * then by manifest path, then the order in which that manifest's parser pushed
 * its entries. Two manifests can declare one package name (a repository's
 * crate and a test fixture's copy of it). Ordering the manifests here makes the winner a property
 * of the repository, not of the run. One manifest's own entries keep their order: its parser puts
 * the preferred candidate first. An entry no manifest stamped is ordered by its own path. */
static int pkgmap_candidate_cmp(const void *lhs, const void *rhs) {
    const cbm_pkg_entry_t *a = *(const cbm_pkg_entry_t *const *)lhs;
    const cbm_pkg_entry_t *b = *(const cbm_pkg_entry_t *const *)rhs;
    int by_name = strcmp(a->pkg_name, b->pkg_name);
    if (by_name != 0) {
        return by_name;
    }
    const char *from_a = a->source_rel ? a->source_rel : a->entry_rel;
    const char *from_b = b->source_rel ? b->source_rel : b->entry_rel;
    int depth_a = pkgmap_entry_depth(from_a);
    int depth_b = pkgmap_entry_depth(from_b);
    if (depth_a != depth_b) {
        return depth_a < depth_b ? -SKIP_ONE : SKIP_ONE;
    }
    int by_source = strcmp(from_a, from_b);
    if (by_source != 0) {
        return by_source;
    }
    if (a->source_seq != b->source_seq) {
        return a->source_seq < b->source_seq ? -SKIP_ONE : SKIP_ONE;
    }
    return strcmp(a->entry_rel, b->entry_rel);
}

CBMHashTable *cbm_pkgmap_build(cbm_pkg_entries_t *worker_entries, int worker_count,
                               const char *project_name) {
    /* Count total entries */
    int total = 0;
    for (int w = 0; w < worker_count; w++) {
        total += worker_entries[w].count;
    }
    if (total == 0) {
        return NULL;
    }

    const cbm_pkg_entry_t **candidates =
        cbm_calloc(CBM_MEM_CLASS_OTHER, (size_t)total * sizeof(*candidates));
    if (!candidates) {
        return NULL;
    }
    int candidate_count = 0;
    for (int w = 0; w < worker_count; w++) {
        const cbm_pkg_entries_t *we = &worker_entries[w];
        for (int i = 0; i < we->count; i++) {
            if (!we->items[i].pkg_name || !we->items[i].entry_rel) {
                continue;
            }
            candidates[candidate_count++] = &we->items[i];
        }
    }
    qsort(candidates, (size_t)candidate_count, sizeof(*candidates), pkgmap_candidate_cmp);

    CBMHashTable *map = cbm_ht_create(PKGMAP_HT_INIT);
    int merged = 0;

    for (int i = 0; i < candidate_count; i++) {
        const cbm_pkg_entry_t *entry = candidates[i];
        /* Duplicate name: the first in merge order wins. */
        if (cbm_ht_has(map, entry->pkg_name)) {
            continue;
        }
        /* Convert entry_rel to QN: project.dir.parts. */
        char *qn = cbm_pipeline_fqn_module(project_name, entry->entry_rel);
        if (!qn) {
            continue;
        }

        /* Transfer ownership: key = strdup'd pkg_name, value = qn */
        char *key = strdup(entry->pkg_name);
        cbm_ht_set(map, key, qn);
        merged++;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, candidates);
    if (merged == 0) {
        cbm_ht_free(map);
        return NULL;
    }
    cbm_log_info("pkgmap.build", "entries", pkgmap_itoa(merged));
    return map;
}

/* Stat a path with the UTF-8-safe wide stat (mirroring discover.c's
 * wide_stat). Returns 0 on success, -1 to skip. Reparse points
 * (junctions/symlinks) are detected separately by pkgmap_is_reparse_point
 * below before we descend. */
static int pkgmap_safe_stat(const char *abs_path, struct stat *st) {
    wchar_t *wpath = cbm_path_to_wide(abs_path);
    if (!wpath) {
        return CBM_NOT_FOUND;
    }
    struct _stat64 wst;
    int ret = _wstat64(wpath, &wst);
    free(wpath);
    if (ret != 0) {
        return CBM_NOT_FOUND;
    }
    st->st_mode = wst.st_mode;
    st->st_size = wst.st_size;
    st->st_mtime = wst.st_mtime;
    return 0;
}

/* True if abs_path is a Windows reparse point (directory junction or
 * symlink). Following these is the documented cause of the historic CI
 * hang, so we skip them before recursing.
 * Note: the PKGMAP_WALK_MAX_DEPTH bound below is the hard termination
 * guarantee; this check is a best-effort early skip on top of it. */
static bool pkgmap_is_reparse_point(const char *abs_path) {
    wchar_t *wpath = cbm_path_to_wide(abs_path);
    if (!wpath) {
        return false;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    free(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

/* Recursive filesystem walker that finds and parses package manifest
 * files independently of the main discovery, which lists source files
 * only. Skips directories matched by the shared cbm_should_skip_dir
 * helper so we don't walk .git, build, etc. Returns the number of
 * manifests parsed, accumulated across the whole walk.
 *
 * Uses the cbm_opendir/cbm_readdir/cbm_closedir API (same as
 * src/discover/discover.c). Termination is guaranteed by the
 * PKGMAP_WALK_MAX_DEPTH recursion bound — even directory junctions cannot
 * make it hang; reparse points are additionally skipped before descending
 * as a best-effort early-out. */
static bool pkgmap_dot_entry(const char *name) {
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

static bool pkgmap_walk_paths(const char *abs_dir, const char *rel_dir, const char *name,
                              char abs_path[PKGMAP_PATH_BUF], char rel_path[PKGMAP_PATH_BUF]) {
    int abs_len = snprintf(abs_path, PKGMAP_PATH_BUF, "%s/%s", abs_dir, name);
    int rel_len = rel_dir && rel_dir[0]
                      ? snprintf(rel_path, PKGMAP_PATH_BUF, "%s/%s", rel_dir, name)
                      : snprintf(rel_path, PKGMAP_PATH_BUF, "%s", name);
    return abs_len >= 0 && abs_len < PKGMAP_PATH_BUF && rel_len >= 0 && rel_len < PKGMAP_PATH_BUF;
}

static int pkgmap_walk_dir(const char *abs_dir, const char *rel_dir, cbm_pkg_entries_t *entries,
                           int depth, char **excluded_dirs, int excluded_count) {
    if (depth >= PKGMAP_WALK_MAX_DEPTH) {
        cbm_log_info("pkgmap.walk", "depth_cap", rel_dir[0] ? rel_dir : ".");
        return 0;
    }
    cbm_dir_t *dir = cbm_opendir(abs_dir);
    if (!dir) {
        return 0;
    }
    int parsed = 0;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        const char *name = entry->name;
        if (pkgmap_dot_entry(name)) {
            continue;
        }
        char abs_path[PKGMAP_PATH_BUF];
        char rel_path[PKGMAP_PATH_BUF];
        if (!pkgmap_walk_paths(abs_dir, rel_dir, name, abs_path, rel_path)) {
            continue;
        }
        struct stat st;
        if (pkgmap_safe_stat(abs_path, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (cbm_should_skip_dir(name, CBM_MODE_FULL) ||
                cbm_pipeline_relpath_is_excluded(rel_path, excluded_dirs, excluded_count)) {
                continue;
            }
            /* Don't follow directory junctions — they can form cycles. The
             * depth bound is the hard guarantee; this just avoids wasted
             * descent. */
            if (pkgmap_is_reparse_point(abs_path)) {
                continue;
            }
            parsed += pkgmap_walk_dir(abs_path, rel_path, entries, depth + 1, excluded_dirs,
                                      excluded_count);
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            continue;
        }
        if (strcmp(name, "Cargo.toml") != 0) {
            continue;
        }
        int source_len = 0;
        char *source = pkgmap_read_file(abs_path, &source_len);
        if (!source) {
            continue;
        }
        if (cbm_pkgmap_try_parse(name, rel_path, source, source_len, entries)) {
            parsed++;
        }
        cbm_free(CBM_MEM_CLASS_EXTRACT, source);
    }
    cbm_closedir(dir);
    return parsed;
}

/* Scan a repository for package manifest files via the filesystem
 * walker above. NULL-safe; returns 0 entries when repo_path is unset.
 * The walk is depth-bounded (PKGMAP_WALK_MAX_DEPTH) and skips reparse
 * points, so it cannot hang on directory junctions. */
int cbm_pkgmap_scan_repo(const char *repo_path, cbm_pkg_entries_t *entries, char **excluded_dirs,
                         int excluded_count) {
    if (!repo_path || !entries) {
        return 0;
    }
    int parsed = pkgmap_walk_dir(repo_path, "", entries, 0, excluded_dirs, excluded_count);
    cbm_log_info("pkgmap.scan_repo", "manifests", pkgmap_itoa(parsed));
    return parsed;
}

typedef struct {
    const char *repo_path;
    cbm_pkg_entries_t *entries;
    CBMHashTable *seen; /* folders above Rust files; keys are owned */
    int parsed;
} pkgmap_search_t;

static void pkgmap_look_in(pkgmap_search_t *search, const char *rel_dir) {
    char rel_path[PKGMAP_PATH_BUF];
    char abs_path[PKGMAP_PATH_BUF];
    int rel_len =
        snprintf(rel_path, sizeof(rel_path), "%s%sCargo.toml", rel_dir, rel_dir[0] ? "/" : "");
    int abs_len = snprintf(abs_path, sizeof(abs_path), "%s/%s", search->repo_path, rel_path);
    if (rel_len >= PKGMAP_PATH_BUF || abs_len >= PKGMAP_PATH_BUF || !cbm_file_exists(abs_path)) {
        return;
    }
    int source_len = 0;
    char *source = pkgmap_read_file(abs_path, &source_len);
    if (source &&
        cbm_pkgmap_try_parse("Cargo.toml", rel_path, source, source_len, search->entries)) {
        search->parsed++;
    }
    cbm_free(CBM_MEM_CLASS_EXTRACT, source);
}

/* The manifests of a Rust file stand in the folders above it. */
static void pkgmap_look_above(const char *key, void *value, void *userdata) {
    (void)value;
    pkgmap_search_t *search = userdata;
    char dir[PKGMAP_PATH_BUF];
    if (!key || !ends_with(key, ".rs") || strlen(key) >= sizeof(dir)) {
        return;
    }
    snprintf(dir, sizeof(dir), "%s", key);
    for (char *slash = NULL; dir[0];) {
        slash = strrchr(dir, '/');
        *(slash ? slash : dir) = '\0';
        if (cbm_ht_has(search->seen, dir)) {
            break; /* and so are those above */
        }
        cbm_ht_set(search->seen, strdup(dir), search);
        pkgmap_look_in(search, dir);
    }
}

static void pkgmap_free_key(const char *key, void *value, void *userdata) {
    (void)value;
    (void)userdata;
    free((void *)key);
}

/* The package map of the run's repository. Only Rust names packages through a manifest. The Rust
 * files are those of the whole discovery (ctx->indexed_files), so a pass handed only the changed
 * files builds the same map as a full build. Looking above them instead of walking the repository
 * saves 12 of 29 seconds in Unreal Engine. */
CBMHashTable *cbm_pkgmap_build_from_repo(const cbm_pipeline_ctx_t *ctx) {
    cbm_pkg_entries_t entries;
    cbm_pkg_entries_init(&entries);
    if (ctx->indexed_files) {
        pkgmap_search_t search = {.repo_path = ctx->repo_path,
                                  .entries = &entries,
                                  .seen = cbm_ht_create(PKGMAP_HT_INIT)};
        cbm_ht_foreach(ctx->indexed_files, pkgmap_look_above, &search);
        cbm_ht_foreach(search.seen, pkgmap_free_key, NULL);
        cbm_ht_free(search.seen);
        cbm_log_info("pkgmap.manifests", "count", pkgmap_itoa(search.parsed));
    } else {
        (void)cbm_pkgmap_scan_repo(ctx->repo_path, &entries, ctx->excluded_dirs,
                                   ctx->excluded_count);
    }
    CBMHashTable *map = cbm_pkgmap_build(&entries, SKIP_ONE, ctx->project_name);
    cbm_pkg_entries_free(&entries);
    return map;
}

static void pkgmap_free_entry(const char *key, void *value, void *userdata) {
    (void)userdata;
    free((void *)key);
    free(value);
}

void cbm_pkgmap_free(CBMHashTable *pkgmap) {
    if (!pkgmap) {
        return;
    }
    cbm_ht_foreach(pkgmap, pkgmap_free_entry, NULL);
    cbm_ht_free(pkgmap);
}

/* ── Resolver ──────────────────────────────────────────────────── */

/* Try slash-based prefix matching (my_crate/foo/bar).
 * Returns heap QN or NULL. */
static char *resolve_slash_prefix(CBMHashTable *map, const char *module_path) {
    char *buf = strdup(module_path);
    if (!buf) {
        return NULL;
    }
    for (char *slash = buf + strlen(buf) - SKIP_ONE; slash > buf; slash--) {
        if (*slash != '/') {
            continue;
        }
        *slash = '\0';
        const char *base_qn = (const char *)cbm_ht_get(map, buf);
        if (!base_qn) {
            continue;
        }
        const char *subpath = module_path + (size_t)(slash - buf) + SKIP_ONE;
        char result[PKGMAP_PATH_BUF];
        snprintf(result, sizeof(result), "%s.%s", base_qn, subpath);
        /* Replace / with . in the appended part */
        for (char *c = result + strlen(base_qn) + SKIP_ONE; *c; c++) {
            if (*c == '/') {
                *c = '.';
            }
        }
        free(buf);
        return strdup(result);
    }
    free(buf);
    return NULL;
}

char *cbm_pipeline_resolve_module(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                  const char *module_path) {
    if (!ctx || !module_path) {
        return cbm_pipeline_fqn_module(ctx ? ctx->project_name : NULL, module_path);
    }

    /* 1. Try relative import resolution (existing logic) */
    char *resolved = cbm_pipeline_resolve_relative_import(source_rel, module_path);
    if (resolved) {
        /* Keep dots in the resolved stem. */
        char *qn = cbm_pipeline_fqn_folder(ctx->project_name, resolved);
        free(resolved);
        return qn;
    }

    /* 2. No pkgmap → fall through immediately */
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (!pkgmap) {
        return cbm_pipeline_fqn_module(ctx->project_name, module_path);
    }

    /* 3. Exact lookup */
    const char *mapped_qn = (const char *)cbm_ht_get(pkgmap, module_path);
    if (mapped_qn) {
        return strdup(mapped_qn);
    }

    /* 4. Prefix matching */
    char *result = resolve_slash_prefix(pkgmap, module_path);
    if (result) {
        return result;
    }

    /* 5. Fallthrough to default resolution */
    return cbm_pipeline_fqn_module(ctx->project_name, module_path);
}

/* ── Import-target node resolver ─────────────────────────────────── */

/* Return the last path segment of an import string, recognizing the separators
 * used across languages: '.', '/', '\\', and "::".  Returns a pointer into
 * `path` (no allocation). */
static const char *import_last_segment(const char *path) {
    const char *seg = path;
    for (const char *p = path; *p; p++) {
        if (*p == '.' || *p == '/' || *p == '\\' || *p == ':') {
            seg = p + 1;
        }
    }
    return seg;
}

/* Derive a representative imported symbol name from a raw module/use path,
 * stripping language decorations so it can be matched against an in-graph node:
 *   - trailing alias " as X"      (Rust)
 *   - trailing glob "::*" / ".*"  (Rust wildcard)
 *   - brace groups "{a, b, ...}"  (Rust grouped use) → first member
 * Writes the result into `out` (size `outsz`) and returns it, or NULL if none.
 * For grouped/braced forms the first listed symbol is used as the representative
 * (the tests only require at least one resolved IMPORTS edge per statement). */
static const char *import_candidate_symbol(const char *module_path, char *out, size_t outsz) {
    if (!module_path || !module_path[0]) {
        return NULL;
    }
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", module_path);

    /* Brace group: `prefix::{a, b}` → take first member `a`. */
    char *brace = strchr(buf, '{');
    if (brace) {
        char *first = brace + 1;
        char *end = first;
        while (*end && *end != ',' && *end != '}') {
            end++;
        }
        *end = '\0';
        /* Trim whitespace. */
        while (*first == ' ' || *first == '\t') {
            first++;
        }
        char *t = first + strlen(first);
        while (t > first && (t[-1] == ' ' || t[-1] == '\t')) {
            *--t = '\0';
        }
        if (first[0] && strcmp(first, "self") != 0) {
            snprintf(out, outsz, "%s", first);
            return out;
        }
        /* `{self, ...}` → fall back to the path before the brace group. */
        *brace = '\0';
    }

    /* Strip trailing " as <alias>". */
    char *as = strstr(buf, " as ");
    if (as) {
        *as = '\0';
    }

    /* Strip trailing glob and separator noise. */
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '*' || buf[len - 1] == ':' || buf[len - 1] == '.' ||
                       buf[len - 1] == '/' || buf[len - 1] == '\\' || buf[len - 1] == ' ')) {
        buf[--len] = '\0';
    }
    if (!buf[0]) {
        return NULL;
    }
    const char *seg = import_last_segment(buf);
    if (!seg || !seg[0] || strcmp(seg, "*") == 0) {
        return NULL;
    }
    snprintf(out, outsz, "%s", seg);
    return out;
}

/* True for node labels that represent an importable definition (so a symbol-name
 * fallback does not link to, e.g., a Variable or Field). */
static bool import_targetable_label(const char *label) {
    if (!label) {
        return false;
    }
    static const char *ok[] = {"Class", "Interface", "Function", "Method", "Module", "Struct",
                               "Enum",  "Trait",     "Type",     "File",   NULL};
    for (const char **l = ok; *l; l++) {
        if (strcmp(*l, label) == 0) {
            return true;
        }
    }
    return false;
}

static const char *path_leaf(const char *path) {
    const char *leaf = path;
    for (const char *p = path; p && *p; p++) {
        if (*p == '/' || *p == '\\') {
            leaf = p + 1;
        }
    }
    return leaf;
}

static bool is_c_family_source(const char *source_rel) {
    if (!source_rel || !source_rel[0]) {
        return false;
    }
    static const char *exts[] = {".c", ".cc", ".cpp", ".cxx", ".c++",
                                 ".h", ".hh", ".hpp", ".hxx", NULL};
    for (const char **ext = exts; *ext; ext++) {
        size_t path_len = strlen(source_rel);
        size_t ext_len = strlen(*ext);
        if (path_len > ext_len && strcmp(source_rel + path_len - ext_len, *ext) == 0) {
            return true;
        }
    }
    return false;
}

/* Directory depth of a repo-relative path: how many directories sit above it. */
static int include_path_depth(const char *path) {
    int depth = 0;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            depth++;
        }
    }
    return depth;
}

/* Total order among nodes whose file path ends with the include path. The
 * by-name hits arrive in node-registration order, which under parallel
 * extraction is the workers' merge order and differs run to run; taking the
 * first hit made `#include <linux/device.h>` target include/linux/device.h in
 * one index of the kernel and tools/virtio/linux/device.h in the next (5,821
 * IMPORTS edges moved, and every CALLS edge resolved through those files'
 * import maps moved with them). The include names a file, so a File node
 * outranks a symbol declared in it; among files the least nested path wins
 * (include/ over tools/virtio/), then the smaller path, then the smaller QN
 * — a function of the candidate set alone (O9). */
static bool include_target_outranks(const cbm_gbuf_node_t *cand, const cbm_gbuf_node_t *best) {
    if (!best) {
        return true;
    }
    bool cand_file = strcmp(cand->label, "File") == 0;
    bool best_file = strcmp(best->label, "File") == 0;
    if (cand_file != best_file) {
        return cand_file;
    }
    int cd = include_path_depth(cand->file_path);
    int bd = include_path_depth(best->file_path);
    if (cd != bd) {
        return cd < bd;
    }
    int by_path = strcmp(cand->file_path, best->file_path);
    if (by_path != 0) {
        return by_path < 0;
    }
    return cand->qualified_name && best->qualified_name &&
           strcmp(cand->qualified_name, best->qualified_name) < 0;
}

static const cbm_gbuf_node_t *resolve_exact_file_node(const cbm_pipeline_ctx_t *ctx,
                                                      const char *file_path,
                                                      const char *source_file_qn) {
    if (!ctx || !file_path || !file_path[0]) {
        return NULL;
    }

    const char *leaf = path_leaf(file_path);
    if (!leaf || !leaf[0]) {
        return NULL;
    }

    char stem[PKGMAP_PATH_BUF];
    snprintf(stem, sizeof(stem), "%s", leaf);
    char *last_dot = strrchr(stem, '.');
    if (last_dot && last_dot != stem) {
        *last_dot = '\0';
    }

    const char *names[2] = {stem[0] ? stem : NULL, leaf};
    const cbm_gbuf_node_t *best = NULL;
    for (int ni = 0; ni < 2; ni++) {
        const char *name = names[ni];
        if (!name || !name[0]) {
            continue;
        }

        const cbm_gbuf_node_t **hits = NULL;
        int hit_count = 0;
        if (cbm_gbuf_find_by_name(ctx->gbuf, name, &hits, &hit_count) != 0 || !hits) {
            continue;
        }

        for (int i = 0; i < hit_count; i++) {
            const cbm_gbuf_node_t *cand = hits[i];
            if (!cand || !cand->file_path) {
                continue;
            }

            /* Tie-breaker: Ensure the candidate's actual file_path ends with the
             * specific include path requested (e.g., 'a/util.h' instead of just 'util.h'). */
            if (!ends_with(cand->file_path, file_path)) {
                continue;
            }

            if (!cand->label || !import_targetable_label(cand->label)) {
                continue;
            }
            if (source_file_qn && cand->qualified_name &&
                strcmp(cand->qualified_name, source_file_qn) == 0) {
                continue;
            }
            if (include_target_outranks(cand, best)) {
                best = cand;
            }
        }
    }
    return best;
}

static const cbm_gbuf_node_t *resolve_header_include(const cbm_pipeline_ctx_t *ctx,
                                                     const char *source_rel,
                                                     const char *source_file_qn,
                                                     const char *module_path) {
    if (!is_c_family_source(source_rel)) {
        return NULL;
    }

    const char *base = module_path;
    if (base[0] == '.' && base[1] == '/') {
        base += 2;
    }

    const cbm_gbuf_node_t *exact = resolve_exact_file_node(ctx, base, source_file_qn);
    if (exact) {
        return exact;
    }

    if (source_rel && source_rel[0]) {
        char *dir = path_dirname(source_rel);
        if (dir) {
            char candidate[PKGMAP_PATH_BUF];
            if (dir[0]) {
                snprintf(candidate, sizeof(candidate), "%s/%s", dir, base);
            } else {
                snprintf(candidate, sizeof(candidate), "%s", base);
            }
            free(dir);
            exact = resolve_exact_file_node(ctx, candidate, source_file_qn);
            if (exact) {
                return exact;
            }
        }
    }

    return NULL;
}

static bool explicit_relative_path(const char *p) {
    return strncmp(p, "./", PAIR_LEN) == 0 || strncmp(p, "../", PAIR_LEN + SKIP_ONE) == 0;
}

enum { SIBLING_MAX_CANDS = 2 };

/* The paths resolve_sibling_file tries for module_path, relative to the
 * importer's directory `dir`, in priority order. Returns how many it wrote. */
static int sibling_file_candidates(const char *dir, const char *module_path,
                                   char cands[SIBLING_MAX_CANDS][PKGMAP_PATH_BUF]) {
    int ncand = 0;
    const char *sep = dir[0] ? "/" : "";
    const char *base = module_path;
    /* Skip a leading "./". */
    if (strncmp(base, "./", PAIR_LEN) == 0) {
        base += PAIR_LEN;
    }
    const char *slash = strrchr(base, '/');
    /* 1. Direct sibling: dir/<module_path>. */
    snprintf(cands[ncand++], PKGMAP_PATH_BUF, "%s%s%s", dir, sep, base);
    /* 2. Basename sibling: dir/<basename(module_path)>.  Covers include paths
     *    that carry a non-relative prefix (absolute include paths) but reference a file sitting
     * beside the importer. An explicit `./` or `../` path names one location, which Strategy 1c
     *    resolves exactly; its basename beside the importer is another file (#2797). */
    if (slash && slash[SKIP_ONE] && !explicit_relative_path(module_path)) {
        snprintf(cands[ncand++], PKGMAP_PATH_BUF, "%s%s%s", dir, sep, slash + SKIP_ONE);
    }
    return ncand;
}

/* Resolve a sibling-file import: a bare path/name (no leading "./") that names
 * a file relative to the importer's directory. Builds a path relative to
 * source_rel's directory, then looks up the resulting File/Module-node QN
 * (extension is stripped by fqn_module).  Returns a borrowed node or NULL.
 * Several filename conventions are tried in turn. */
static const cbm_gbuf_node_t *resolve_sibling_file(const cbm_pipeline_ctx_t *ctx,
                                                   const char *source_rel,
                                                   const char *source_file_qn,
                                                   const char *module_path) {
    if (!module_path || !module_path[0]) {
        return NULL;
    }
    /* Directory of the importing file (empty for repo-root files). */
    char *dir = path_dirname(source_rel ? source_rel : "");
    if (!dir) {
        return NULL;
    }

    char cands[SIBLING_MAX_CANDS][PKGMAP_PATH_BUF];
    int ncand = sibling_file_candidates(dir, module_path, cands);

    const cbm_gbuf_node_t *found = NULL;
    for (int i = 0; i < ncand; i++) {
        char *qn = cbm_pipeline_fqn_module(ctx->project_name, cands[i]);
        if (!qn) {
            continue;
        }
        const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(ctx->gbuf, qn);
        free(qn);
        if (n && import_targetable_label(n->label) &&
            (!source_file_qn || !n->qualified_name ||
             strcmp(n->qualified_name, source_file_qn) != 0)) {
            found = n;
            break;
        }
    }
    free(dir);
    return found;
}

/* `v` (a path; "./" and "../" allowed) from repository directory `dir`, as a
 * repository path into out; false past the root or when it does not fit. */
static bool repo_rel_join(const char *dir, const char *v, char *out, size_t sz) {
    char buf[CBM_SZ_2K];
    snprintf(buf, sizeof(buf), "%s%s%s", dir, dir[0] ? "/" : "", v);
    size_t n = 0;
    out[0] = '\0';
    for (const char *p = buf; *p;) {
        while (*p == '/') {
            p++;
        }
        size_t sl = strcspn(p, "/");
        if (sl == 0) {
            break;
        }
        if (sl == SKIP_ONE && p[0] == '.') {
            p += sl;
            continue;
        }
        if (sl == PAIR_LEN && p[0] == '.' && p[SKIP_ONE] == '.') {
            if (n == 0) {
                return false;
            }
            while (n > 0 && out[n - SKIP_ONE] != '/') {
                n--;
            }
            if (n > 0) {
                n--;
            }
            out[n] = '\0';
            p += sl;
            continue;
        }
        if (n + sl + PAIR_LEN > sz) {
            return false;
        }
        if (n) {
            out[n++] = '/';
        }
        memcpy(out + n, p, sl);
        n += sl;
        out[n] = '\0';
        p += sl;
    }
    return true;
}

/* Join a path from the source file's directory without allocating it. */
static bool join_source_dir(const char *source_rel, const char *path, char *out, size_t cap) {
    char dir[CBM_SZ_4K];
    const char *slash = strrchr(source_rel, '/');
    size_t len = slash ? (size_t)(slash - source_rel) : 0;
    if (len >= sizeof(dir)) {
        return false;
    }
    memcpy(dir, source_rel, len);
    dir[len] = '\0';
    return repo_rel_join(dir, path, out, cap);
}

/* The File an explicit relative import (`./x`, `../x`) names exactly, for
 * files whose File QN differs from the module QN Strategy 1 tries (#2558). */
static const cbm_gbuf_node_t *resolve_relative_file(const cbm_pipeline_ctx_t *ctx,
                                                    const char *source_rel,
                                                    const char *module_path) {
    char path[PKGMAP_PATH_BUF];
    if (!source_rel || !module_path || !explicit_relative_path(module_path) ||
        strlen(source_rel) >= PKGMAP_PATH_BUF ||
        !join_source_dir(source_rel, module_path, path, sizeof(path))) {
        return NULL;
    }
    return cbm_pipeline_file_node(ctx->gbuf, ctx->project_name, path);
}

/* Import of a member: module_path may name "mod.symbol" while module
 * resolution lands on the Module node "mod". Prefer the member
 * Function/Class when it exists, so CALLS can import_map to it. */
static const cbm_gbuf_node_t *prefer_import_member(const cbm_pipeline_ctx_t *ctx,
                                                   const CBMImport *imp,
                                                   const cbm_gbuf_node_t *target) {
    if (!target->label ||
        (strcmp(target->label, "Module") != 0 && strcmp(target->label, "File") != 0)) {
        return target;
    }
    char symbuf[256];
    const char *sym = import_candidate_symbol(imp->module_path, symbuf, sizeof(symbuf));
    if (!sym || !sym[0] || strcmp(sym, "*") == 0) {
        return target;
    }
    const char *mod_tail =
        import_last_segment(target->qualified_name ? target->qualified_name : "");
    if (mod_tail && strcmp(mod_tail, sym) == 0) {
        return target;
    }
    char member_qn[CBM_SZ_512];
    snprintf(member_qn, sizeof(member_qn), "%s.%s", target->qualified_name, sym);
    const cbm_gbuf_node_t *member = cbm_gbuf_find_by_qn(ctx->gbuf, member_qn);
    if (member && import_targetable_label(member->label) && strcmp(member->label, "Module") != 0 &&
        strcmp(member->label, "File") != 0) {
        return member;
    }
    return target;
}

/* The first import-targetable node the module path in `work` names, trying
 * successively shorter parent paths while a cut keeps at least `keep` bytes
 * (Strategy 4 below, and the Rust crate tree). rust_tree: `work` is a
 * repository path inside a Rust crate, naming work.rs or work/mod.rs
 * directly, so no module resolver is involved. */
static const cbm_gbuf_node_t *resolve_module_prefixes(const cbm_pipeline_ctx_t *ctx,
                                                      const char *source_rel,
                                                      const char *source_file_qn, char *work,
                                                      size_t keep, bool rust_tree) {
    for (;;) {
        for (int form = 0; form < (rust_tree ? PAIR_LEN : SKIP_ONE); form++) {
            char mod_rs[PKGMAP_PATH_BUF];
            int len = form ? snprintf(mod_rs, sizeof(mod_rs), "%s/mod", work) : 0;
            if (len < 0 || (size_t)len >= sizeof(mod_rs)) {
                continue;
            }
            const char *path = form ? mod_rs : work;
            char *rqn = rust_tree ? cbm_pipeline_fqn_module(ctx->project_name, path)
                                  : cbm_pipeline_resolve_module(ctx, source_rel, path);
            const cbm_gbuf_node_t *n = rqn ? cbm_gbuf_find_by_qn(ctx->gbuf, rqn) : NULL;
            free(rqn);
            if (n && import_targetable_label(n->label) &&
                (!source_file_qn || !n->qualified_name ||
                 strcmp(n->qualified_name, source_file_qn) != 0)) {
                return n;
            }
        }
        char *sl = strrchr(work, '/');
        if (!sl || (size_t)(sl - work) < keep) {
            return NULL;
        }
        *sl = '\0';
    }
}

/* ── Rust `use` paths resolve inside one crate ─────────────────────── */

/* A Rust `use` path names an item of exactly one crate: `crate::` is the
 * importing crate's root module, `self::`/`super::` are relative to the
 * importing file's module, a workspace member's crate name is that member, a
 * child module of the importing module is that module, and anything else
 * (std, core, a dependency) is outside the repository. The generic strategies
 * below instead matched the last segment against every same-named definition
 * in the project and took the smallest QN: in a Cargo workspace,
 * `crate::util::helper` bound a SIBLING crate's util::helper, and
 * `serde_json::json` bound the project's own `json` function. The crate of a
 * file is its nearest Cargo.toml; without one the generic strategies stay. */

enum {
    RUST_USE_MAX_SEGS = 64,
    RUST_USE_CANDS = 8,
    RUST_RS_EXT_LEN = 3,       /* strlen(".rs") */
    RUST_MOD_TAIL_LEN = 4,     /* strlen("/mod") */
    RUST_KEYWORD_LEN = 3,      /* strlen("pub") == strlen("use") */
    RUST_SELF_LEN = 4,         /* strlen("self") */
    RUST_NON_ASCII_MIN = 0x80, /* identifiers admit any byte >= 0x80 */
};

typedef enum {
    RUST_USE_UNSCOPED = 0, /* no crate known for the importer: generic strategies */
    RUST_USE_NO_TARGET,    /* an external crate, or a path above the crate root */
    RUST_USE_SCOPED,       /* resolved inside one crate's module tree */
} rust_use_kind_t;

typedef struct {
    char buf[PKGMAP_PATH_BUF]; /* the segments, NUL-separated */
    const char *seg[RUST_USE_MAX_SEGS];
    int n;
    bool glob;   /* trailing `::*` */
    bool global; /* leading `::`: an extern crate */
} rust_path_t;

typedef struct {
    const char *name; /* a written segment of the path */
    size_t mod_len;   /* bytes of the path naming the modules above it */
    int nmod;         /* segments in those bytes */
} rust_cand_t;

typedef struct {
    rust_path_t p;
    char root[PKGMAP_PATH_BUF]; /* module root of the crate target ("crates/x/src") */
    char path[PKGMAP_PATH_BUF]; /* module path inside root, '/'-joined, written segments last */
    bool has_leaf;              /* cands[0] is the named item (no glob) */
    rust_cand_t cands[RUST_USE_CANDS]; /* the written segments, innermost first */
    int ncands;
} rust_use_t;

static bool rust_ident_byte(unsigned char c) {
    return isalnum(c) || c == '_' || c >= RUST_NON_ASCII_MIN;
}

static const char *rust_skip_ws(const char *p) {
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

/* Skip a `pub`, `pub(crate)`, `pub(in path)` visibility and a `use` keyword
 * that an import's text may still carry. */
static const char *rust_skip_use_prefix(const char *p) {
    p = rust_skip_ws(p);
    if (strncmp(p, "pub", RUST_KEYWORD_LEN) == 0 &&
        !rust_ident_byte((unsigned char)p[RUST_KEYWORD_LEN])) {
        p = rust_skip_ws(p + RUST_KEYWORD_LEN);
        if (*p == '(') {
            const char *close = strchr(p, ')');
            p = close ? rust_skip_ws(close + SKIP_ONE) : p;
        }
    }
    if (strncmp(p, "use", RUST_KEYWORD_LEN) == 0 && isspace((unsigned char)p[RUST_KEYWORD_LEN])) {
        p = rust_skip_ws(p + RUST_KEYWORD_LEN);
    }
    return p;
}

/* The written path of an import as text: a group `a::{B, C}` stands for its
 * first member (as import_candidate_symbol does), ` as alias` is dropped. */
static bool rust_path_text(const char *module_path, char *out, size_t outsz) {
    const char *p = rust_skip_use_prefix(module_path);
    const char *brace = strchr(p, '{');
    int n;
    if (!brace) {
        n = snprintf(out, outsz, "%s", p);
    } else {
        const char *m = rust_skip_ws(brace + SKIP_ONE);
        size_t mlen = strcspn(m, ",}{");
        while (mlen > 0 &&
               (isspace((unsigned char)m[mlen - SKIP_ONE]) || m[mlen - SKIP_ONE] == ':')) {
            mlen--;
        }
        bool self_member = mlen == RUST_SELF_LEN && strncmp(m, "self", RUST_SELF_LEN) == 0;
        if (mlen == 0 || self_member) {
            n = snprintf(out, outsz, "%.*s", (int)(brace - p), p);
        } else {
            n = snprintf(out, outsz, "%.*s%.*s", (int)(brace - p), p, (int)mlen, m);
        }
    }
    if (n < 0 || (size_t)n >= outsz) {
        return false;
    }
    char *as = strstr(out, " as ");
    if (as) {
        *as = '\0';
    }
    return true;
}

/* Split a Rust use path into its segments. False when the text is no plain
 * path (an unparsed form keeps the generic strategies). */
static bool rust_path_split(const char *module_path, rust_path_t *out) {
    memset(out, 0, sizeof(*out));
    if (!module_path || !rust_path_text(module_path, out->buf, sizeof(out->buf))) {
        return false;
    }
    char *p = (char *)rust_skip_ws(out->buf);
    size_t len = strlen(p);
    while (len > 0 && (isspace((unsigned char)p[len - SKIP_ONE]) || p[len - SKIP_ONE] == ':')) {
        p[--len] = '\0';
    }
    if (len > 0 && p[len - SKIP_ONE] == '*') {
        out->glob = true;
        p[--len] = '\0';
        while (len > 0 && (isspace((unsigned char)p[len - SKIP_ONE]) || p[len - SKIP_ONE] == ':')) {
            p[--len] = '\0';
        }
    }
    if (p[0] == ':' && p[SKIP_ONE] == ':') {
        out->global = true;
        p += PAIR_LEN;
    }
    while (*p) {
        p = (char *)rust_skip_ws(p);
        if (strncmp(p, "r#", PAIR_LEN) == 0) {
            p += PAIR_LEN;
        }
        char *start = p;
        while (rust_ident_byte((unsigned char)*p)) {
            p++;
        }
        char *end = p;
        p = (char *)rust_skip_ws(p);
        if (end == start || out->n >= RUST_USE_MAX_SEGS) {
            return false;
        }
        if (*p == ':' && p[SKIP_ONE] == ':') {
            p += PAIR_LEN;
        } else if (*p) {
            return false;
        }
        *end = '\0';
        out->seg[out->n++] = start;
    }
    return out->n > 0;
}

/* The directory of the nearest Cargo.toml above source_rel ("" = the
 * repository root). False when no manifest lies above the file. */
static bool rust_crate_dir(const char *source_rel, char *out, size_t outsz) {
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (!pkgmap) {
        return false;
    }
    int n = snprintf(out, outsz, "%s", source_rel);
    if (n < 0 || (size_t)n >= outsz) {
        return false;
    }
    for (;;) {
        char *slash = strrchr(out, '/');
        if (slash) {
            *slash = '\0';
        } else {
            out[0] = '\0';
        }
        char key[PKGMAP_PATH_BUF];
        n = snprintf(key, sizeof(key), "%s%s", PKGMAP_CRATE_DIR_KEY, out);
        if (n > 0 && (size_t)n < sizeof(key) && cbm_ht_has(pkgmap, key)) {
            return true;
        }
        if (!slash) {
            return false;
        }
    }
}

/* The module root of the crate target holding source_rel in the package at
 * crate_dir: the package's first directory on the way down (src/ for the
 * library and binaries, tests/, benches/, examples/), or crate_dir itself
 * for a file directly in it (build.rs, a crate root: *is_root = true). */
static bool rust_module_root(const char *source_rel, const char *crate_dir, char *out, size_t outsz,
                             bool *is_root) {
    size_t dl = strlen(crate_dir);
    const char *slash = strchr(source_rel + (dl ? dl + SKIP_ONE : 0), '/');
    size_t n = slash ? (size_t)(slash - source_rel) : dl;
    if (n >= outsz) {
        return false;
    }
    memcpy(out, source_rel, n);
    out[n] = '\0';
    *is_root = !slash;
    return true;
}

/* root/rel, or rel when root is the repository root (""). */
static bool rust_join(char *out, size_t outsz, const char *root, const char *rel) {
    int n = snprintf(out, outsz, "%s%s%s", root, root[0] ? "/" : "", rel);
    return n > 0 && (size_t)n < outsz;
}

/* The module path of the Rust file at path inside root, '/'-joined:
 * root/a/b.rs and root/a/b/mod.rs are "a/b", root/lib.rs and root/main.rs
 * are "". False when path is no .rs file under root. */
static bool rust_file_module(const char *path, const char *root, char *out, size_t outsz) {
    size_t rl = strlen(root);
    if (!path || (rl && (strncmp(path, root, rl) != 0 || path[rl] != '/'))) {
        return false;
    }
    const char *rel = path + (rl ? rl + SKIP_ONE : 0);
    size_t n = strlen(rel);
    if (n <= RUST_RS_EXT_LEN || strcmp(rel + n - RUST_RS_EXT_LEN, ".rs") != 0 ||
        n - RUST_RS_EXT_LEN >= outsz) {
        return false;
    }
    n -= RUST_RS_EXT_LEN;
    memcpy(out, rel, n);
    out[n] = '\0';
    if (strcmp(out, "lib") == 0 || strcmp(out, "main") == 0 || strcmp(out, "mod") == 0) {
        out[0] = '\0';
    } else if (n > RUST_MOD_TAIL_LEN && strcmp(out + n - RUST_MOD_TAIL_LEN, "/mod") == 0) {
        out[n - RUST_MOD_TAIL_LEN] = '\0';
    }
    return true;
}

/* The module root of the workspace member whose crate name is `name` (a
 * Cargo package name spells '_' as '-' too). False when no member of that
 * name has a Rust library root in the graph. */
static bool rust_member_root(const cbm_pipeline_ctx_t *ctx, const char *name, char *out,
                             size_t outsz) {
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (!pkgmap) {
        return false;
    }
    const char *qn = (const char *)cbm_ht_get(pkgmap, name);
    char dashed[CBM_SZ_256];
    int dn = qn || !strchr(name, '_') ? -1 : snprintf(dashed, sizeof(dashed), "%s", name);
    if (dn > 0 && (size_t)dn < sizeof(dashed)) {
        for (char *c = dashed; *c; c++) {
            *c = *c == '_' ? '-' : *c;
        }
        qn = (const char *)cbm_ht_get(pkgmap, dashed);
    }
    const cbm_gbuf_node_t *lib = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
    const char *fp = lib ? lib->file_path : NULL;
    const char *slash = fp ? strrchr(fp, '/') : NULL;
    if (!slash || !ends_with(fp, ".rs") || (size_t)(slash - fp) >= outsz) {
        return false;
    }
    memcpy(out, fp, (size_t)(slash - fp));
    out[slash - fp] = '\0';
    return true;
}

/* Whether `name` is a child module of the module at root/own: a file
 * root/own/name.rs or root/own/name/mod.rs is indexed. */
static bool rust_child_module(const cbm_pipeline_ctx_t *ctx, const char *root, const char *own,
                              const char *name) {
    static const char *const tails[] = {".rs", "/mod.rs"};
    char dir[PKGMAP_PATH_BUF];
    if (!rust_join(dir, sizeof(dir), root, own)) {
        return false;
    }
    for (size_t i = 0; i < sizeof(tails) / sizeof(tails[0]); i++) {
        char rel[PKGMAP_PATH_BUF];
        int n = snprintf(rel, sizeof(rel), "%s%s%s%s", dir, dir[0] ? "/" : "", name, tails[i]);
        if (n > 0 && (size_t)n < sizeof(rel) &&
            cbm_pipeline_file_node(ctx->gbuf, ctx->project_name, rel)) {
            return true;
        }
    }
    return false;
}

/* Append the segments seg[from..n) to u->path and record each one with the
 * module path above it. False when nothing is named. */
static bool rust_use_finish(rust_use_t *u, int from) {
    if (!u->p.glob && from >= u->p.n) {
        return false; /* `use super;`, `use crate::{self}`: no item */
    }
    size_t len = strlen(u->path);
    int nseg = len ? SKIP_ONE : 0;
    for (size_t i = 0; i < len; i++) {
        nseg += u->path[i] == '/';
    }
    rust_cand_t seen[RUST_USE_MAX_SEGS];
    int nseen = 0;
    for (int i = from; i < u->p.n; i++) {
        seen[nseen++] = (rust_cand_t){u->p.seg[i], len, nseg++};
        int n = snprintf(u->path + len, sizeof(u->path) - len, "%s%s", len ? "/" : "", u->p.seg[i]);
        if (n < 0 || (size_t)n >= sizeof(u->path) - len) {
            return false;
        }
        len += (size_t)n;
    }
    u->has_leaf = !u->p.glob;
    u->ncands = 0;
    for (int i = nseen - SKIP_ONE; i >= 0 && u->ncands < RUST_USE_CANDS; i--) {
        u->cands[u->ncands++] = seen[i];
    }
    return true;
}

/* Classify one Rust import of source_rel and, for SCOPED, fill *u. */
static rust_use_kind_t rust_use_scope(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                      const char *module_path, rust_use_t *u) {
    char crate_dir[PKGMAP_PATH_BUF];
    char own[PKGMAP_PATH_BUF] = "";
    bool is_root = false;
    if (!source_rel || !rust_path_split(module_path, &u->p) ||
        !rust_crate_dir(source_rel, crate_dir, sizeof(crate_dir)) ||
        !rust_module_root(source_rel, crate_dir, u->root, sizeof(u->root), &is_root) ||
        (!is_root && !rust_file_module(source_rel, u->root, own, sizeof(own)))) {
        return RUST_USE_UNSCOPED;
    }
    u->path[0] = '\0';
    u->ncands = 0;
    const char *head = u->p.seg[0];
    int from = SKIP_ONE;
    if (!u->p.global && strcmp(head, "crate") == 0) {
        /* the crate root: path starts empty */
    } else if (!u->p.global && strcmp(head, "self") == 0) {
        snprintf(u->path, sizeof(u->path), "%s", own);
    } else if (!u->p.global && strcmp(head, "super") == 0) {
        snprintf(u->path, sizeof(u->path), "%s", own);
        for (from = 0; from < u->p.n && strcmp(u->p.seg[from], "super") == 0; from++) {
            if (!u->path[0]) {
                return RUST_USE_NO_TARGET; /* above the crate root */
            }
            char *up = strrchr(u->path, '/');
            *(up ? up : u->path) = '\0';
        }
    } else if (!u->p.global && rust_child_module(ctx, u->root, own, head)) {
        snprintf(u->path, sizeof(u->path), "%s", own);
        from = 0;
    } else if (!rust_member_root(ctx, head, u->root, sizeof(u->root))) {
        return RUST_USE_NO_TARGET; /* std, core, a dependency */
    }
    return rust_use_finish(u, from) ? RUST_USE_SCOPED : RUST_USE_NO_TARGET;
}

int cbm_pipeline_rust_project_import_names(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                           const CBMImportArray *imports, const char **out,
                                           int cap) {
    int n = 0;
    for (int i = 0; imports && i < imports->count && n < cap; i++) {
        const CBMImport *imp = &imports->items[i];
        rust_use_t use;
        if (imp->local_name && imp->module_path && strcmp(imp->local_name, "*") != 0 &&
            rust_use_scope(ctx, source_rel, imp->module_path, &use) == RUST_USE_SCOPED) {
            out[n++] = imp->local_name;
        }
    }
    return n;
}

/* How well a definition in the module cand_mod fits the module path
 * want[0..want_len): leading segments in common, and segments it adds. */
static void rust_module_fit(const char *cand_mod, const char *want, size_t want_len, int *common,
                            int *extra) {
    *common = 0;
    *extra = 0;
    const char *a = cand_mod;
    size_t bi = 0;
    bool diverged = false;
    while (*a) {
        size_t al = strcspn(a, "/");
        size_t bl = 0;
        while (bi + bl < want_len && want[bi + bl] != '/') {
            bl++;
        }
        if (!diverged && bi < want_len && al == bl && strncmp(a, want + bi, al) == 0) {
            (*common)++;
            bi += bl + (bi + bl < want_len ? SKIP_ONE : 0);
        } else {
            diverged = true;
            (*extra)++;
        }
        a += al + (a[al] ? SKIP_ONE : 0);
    }
}

typedef struct {
    const cbm_gbuf_node_t *node;
    int extra; /* module segments below the named module */
    bool tied; /* another definition of the name fits with the same extra */
} rust_pick_t;

/* The definition named c->name inside the module subtree the path names above
 * it (the module itself or a submodule that re-exports through it): fewest
 * extra segments, then smallest QN; `tied` reports a second definition at
 * the same depth. type_only: a segment before the last names a module or a
 * type, never a function. */
static rust_pick_t rust_use_pick(const cbm_pipeline_ctx_t *ctx, const char *source_file_qn,
                                 const rust_use_t *u, const rust_cand_t *c, bool type_only) {
    rust_pick_t best = {NULL, 0, false};
    const cbm_gbuf_node_t **hits = NULL;
    int n = 0;
    if (cbm_gbuf_find_by_name(ctx->gbuf, c->name, &hits, &n) != 0 || !hits) {
        return best;
    }
    for (int i = 0; i < n; i++) {
        const cbm_gbuf_node_t *cand = hits[i];
        char cand_mod[PKGMAP_PATH_BUF];
        /* A `use` names an item of a module; a method is reached through its
         * type and is never a candidate. Without this a method of the name
         * in the module's own file beat the function: `Project::process`
         * sorts before `process`, and a `Budget::unconstrained` in `mod.rs`
         * sits one level above the submodule's `fn unconstrained`. */
        if (!cand || !cand->qualified_name || !import_targetable_label(cand->label) ||
            strcmp(cand->label, "Method") == 0 ||
            (type_only && !cbm_label_is_type_like(cand->label)) ||
            (source_file_qn && strcmp(cand->qualified_name, source_file_qn) == 0) ||
            !rust_file_module(cand->file_path, u->root, cand_mod, sizeof(cand_mod))) {
            continue;
        }
        int common = 0;
        int extra = 0;
        rust_module_fit(cand_mod, u->path, c->mod_len, &common, &extra);
        if (common != c->nmod) {
            continue;
        }
        if (!best.node || extra < best.extra) {
            best = (rust_pick_t){cand, extra, false};
        } else if (extra == best.extra) {
            best.tied = true;
            if (strcmp(cand->qualified_name, best.node->qualified_name) < 0) {
                best.node = cand;
            }
        }
    }
    return best;
}

/* Resolve a SCOPED Rust import inside u->root, never outside it: the item at
 * its module, else the module the full path names (`use crate::a::b;`, a
 * glob), else the item re-exported from a submodule of its module, else the
 * type an associated item or enum variant belongs to. Nothing else: an item
 * the crate re-exports from another crate is no item of this crate.
 *
 * A submodule item is taken only when it is the one definition of the name at
 * its depth. Which of two the module re-exports is written in its `pub use`
 * lines, which this does not read: `sync::Semaphore` can be
 * `sync/semaphore.rs`'s while the smallest QN names a private type of that
 * name in `sync/batch_semaphore.rs`. Two candidates are no target. */
static const cbm_gbuf_node_t *rust_use_resolve(const cbm_pipeline_ctx_t *ctx,
                                               const char *source_rel, const char *source_file_qn,
                                               const rust_use_t *u) {
    rust_pick_t leaf = {NULL, 0, false};
    if (u->has_leaf) {
        leaf = rust_use_pick(ctx, source_file_qn, u, &u->cands[0], false);
        if (leaf.node && leaf.extra == 0) {
            return leaf.node;
        }
        if (leaf.tied) {
            leaf.node = NULL;
        }
    }
    char work[PKGMAP_PATH_BUF];
    if (u->path[0] && rust_join(work, sizeof(work), u->root, u->path)) {
        const cbm_gbuf_node_t *mod =
            resolve_module_prefixes(ctx, source_rel, source_file_qn, work, strlen(work), true);
        if (mod) {
            return mod;
        }
    }
    if (leaf.node) {
        return leaf.node;
    }
    for (int i = u->has_leaf ? SKIP_ONE : 0; i < u->ncands; i++) {
        rust_pick_t owner = rust_use_pick(ctx, source_file_qn, u, &u->cands[i], true);
        if (owner.node) {
            return owner.node;
        }
    }
    return NULL;
}

static const cbm_gbuf_node_t *resolve_import_after_path(
    const cbm_pipeline_ctx_t *ctx, const char *source_rel, const char *source_file_qn,
    const CBMImport *imp, CBMHashTable *namespace_map, CBMLanguage src_lang) {
    /* Rust: a `use` path names an item of one crate, never a same-named
     * definition of another crate (see rust_use_scope). */
    if (src_lang == CBM_LANG_RUST) {
        rust_use_t ru;
        switch (rust_use_scope(ctx, source_rel, imp->module_path, &ru)) {
        case RUST_USE_NO_TARGET:
            return NULL;
        case RUST_USE_SCOPED:
            return rust_use_resolve(ctx, source_rel, source_file_qn, &ru);
        case RUST_USE_UNSCOPED:
            break;
        }
    }

    /* Strategy 1b: sibling-file resolution for an import string that is a
     * sibling filename. */
    const cbm_gbuf_node_t *sib =
        resolve_sibling_file(ctx, source_rel, source_file_qn, imp->module_path);
    if (sib) {
        return sib;
    }

    /* Strategy 1c: relative non-module files can have a File QN that does not
     * match the module QN above. Resolve the exact file after module and
     * sibling lookup. */
    const cbm_gbuf_node_t *rel_file = resolve_relative_file(ctx, source_rel, imp->module_path);
    if (rel_file) {
        return rel_file;
    }

    /* Strategy 2: namespace map.  `using App.Utils` names a NAMESPACE (or a
     * member of it) that the path-based QN cannot express.  Try the full module
     * path and progressively shorter prefixes (dropping the trailing member segment) so both a bare
     * namespace import and a member import resolve to the declaring file. */
    if (namespace_map) {
        /* Normalize separators to '.' for namespace keys. Strip decorations
         * first so `a.b.Util as U` and `crate::ops::*` reduce to a clean
         * dotted path. */
        char norm[1024];
        snprintf(norm, sizeof(norm), "%s", imp->module_path);
        char *brace = strchr(norm, '{');
        if (brace) {
            *brace = '\0'; /* drop the group; the prefix is the namespace */
        }
        char *as = strstr(norm, " as ");
        if (as) {
            *as = '\0';
        }
        for (char *p = norm; *p; p++) {
            if (*p == '\\' || *p == ':' || *p == '/') {
                *p = '.';
            }
        }
        /* Strip trailing glob/separator noise. */
        size_t nl = strlen(norm);
        while (nl > 0 && (norm[nl - 1] == '*' || norm[nl - 1] == '.' || norm[nl - 1] == ' ')) {
            norm[--nl] = '\0';
        }
        /* Collapse any "::"-induced empty segments ("a..b" → "a.b"). */
        for (;;) {
            char *dd = strstr(norm, "..");
            if (!dd) {
                break;
            }
            memmove(dd, dd + 1, strlen(dd + 1) + 1);
        }
        for (;;) {
            /* The map value is a '\n'-delimited list of __file__ QNs declaring
             * this namespace. Return the FIRST that is not the importing file,
             * so an import of the file's own namespace resolves to a sibling,
             * deterministically. */
            const char *list = (const char *)cbm_ht_get(namespace_map, norm);
            for (const char *seg = list; seg && *seg;) {
                const char *eol = strchr(seg, '\n');
                size_t len = eol ? (size_t)(eol - seg) : strlen(seg);
                char qbuf[1024];
                if (len > 0 && len < sizeof(qbuf)) {
                    memcpy(qbuf, seg, len);
                    qbuf[len] = '\0';
                    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(ctx->gbuf, qbuf);
                    if (n && (!source_file_qn || strcmp(n->qualified_name, source_file_qn) != 0)) {
                        return n;
                    }
                }
                seg = eol ? eol + 1 : NULL;
            }
            char *dot = strrchr(norm, '.');
            if (!dot) {
                break;
            }
            *dot = '\0';
        }
    }

    /* Strategy 3: symbol-name fallback.  Derive a representative imported
     * symbol (handling alias / glob / grouped forms) and match it against an
     * in-graph definition of the same simple name in another file
     * (Rust `helper`, ...). */
    char symbuf[256];
    /* Prefer the clean candidate from the module path; the local_name may be an
     * alias (Rust `as h`) that names no real symbol. */
    const char *seg = import_candidate_symbol(imp->module_path, symbuf, sizeof(symbuf));
    if (!seg && imp->local_name && imp->local_name[0] && strcmp(imp->local_name, "*") != 0) {
        seg = imp->local_name;
    }
    /* Build the candidate symbol list: the derived symbol plus, when the import
     * is a dotted member path like `App.Config.Default`, the enclosing
     * type segments (`Config`).  This resolves object/class-member imports to
     * the declaring type when the leaf member isn't an importable node. */
    const char *cands[8];
    int ncands = 0;
    if (seg && seg[0] && strcmp(seg, "*") != 0) {
        cands[ncands++] = seg;
    }
    {
        /* Strip decorations, normalize separators to '.', and collect the
         * trailing path segments (last first) as fallback candidates. */
        char mp[1024];
        snprintf(mp, sizeof(mp), "%s", imp->module_path);
        char *br = strchr(mp, '{');
        if (br) {
            *br = '\0';
        }
        char *as3 = strstr(mp, " as ");
        if (as3) {
            *as3 = '\0';
        }
        for (char *p = mp; *p; p++) {
            if (*p == '\\' || *p == ':' || *p == '/') {
                *p = '.';
            }
        }
        /* Walk segments from the end. */
        char *end = mp + strlen(mp);
        while (end > mp && ncands < 8) {
            char *dot = NULL;
            for (char *p = end - 1; p >= mp; p--) {
                if (*p == '.') {
                    dot = p;
                    break;
                }
            }
            const char *s = dot ? dot + 1 : mp;
            if (s[0] && strcmp(s, "*") != 0) {
                bool dup = false;
                for (int k = 0; k < ncands; k++) {
                    if (strcmp(cands[k], s) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    cands[ncands++] = s;
                }
            }
            if (!dot) {
                break;
            }
            *dot = '\0';
            end = dot;
        }
        for (int ci = 0; ci < ncands; ci++) {
            const cbm_gbuf_node_t **hits = NULL;
            int n = 0;
            if (cbm_gbuf_find_by_name(ctx->gbuf, cands[ci], &hits, &n) == 0 && hits) {
                /* Deterministic winner: hits[] is in node-registration order,
                 * which under parallel extraction varies run to run — taking
                 * the FIRST targetable hit made the same import resolve to
                 * different same-named nodes across runs (xfs: 360 flickering
                 * IMPORTS diff lines between two MT runs). Pick the candidate
                 * with the lexicographically smallest qualified name instead:
                 * stable, content-derived, identical for ST and MT. */
                const cbm_gbuf_node_t *best = NULL;
                for (int i = 0; i < n; i++) {
                    const cbm_gbuf_node_t *cand = hits[i];
                    if (!cand || !import_targetable_label(cand->label)) {
                        continue;
                    }
                    if (source_file_qn && cand->qualified_name &&
                        strcmp(cand->qualified_name, source_file_qn) == 0) {
                        continue; /* self */
                    }
                    if (!best || (cand->qualified_name && best->qualified_name &&
                                  strcmp(cand->qualified_name, best->qualified_name) < 0)) {
                        best = cand;
                    }
                }
                if (best) {
                    return best;
                }
            }
        }
    }

    /* Strategy 4: crate-relative module path → File/Module node.  Rust glob
     * `use crate::ops::*` names a module, not a symbol; strip the glob and the
     * `crate::`/`self::`/`super::` prefix, convert `::`→`/`, then resolve the
     * remaining path (and successive prefixes) to a Module/File node. */
    {
        char mp[1024];
        snprintf(mp, sizeof(mp), "%s", imp->module_path);
        char *brace = strchr(mp, '{');
        if (brace) {
            *brace = '\0';
        }
        char *as2 = strstr(mp, " as ");
        if (as2) {
            *as2 = '\0';
        }
        /* Convert "::" → "/" (drop the doubled colon cleanly). */
        char clean[1024] = ""; /* first byte defined even on the zero-write path */
        size_t ci = 0;
        for (const char *p = mp; *p && ci + 1 < sizeof(clean); p++) {
            if (*p == ':') {
                if (ci > 0 && clean[ci - 1] == '/') {
                    continue; /* collapse "::" → single "/" */
                }
                clean[ci++] = '/';
            } else if (*p == '*' || *p == ' ') {
                continue;
            } else {
                clean[ci++] = *p;
            }
        }
        clean[ci] = '\0';
        /* Drop trailing slashes. */
        while (ci > 0 && clean[ci - 1] == '/') {
            clean[--ci] = '\0';
        }
        /* Strip a leading crate-relative prefix. */
        const char *body = clean;
        static const char *prefixes[] = {"crate/", "self/", "super/", NULL};
        for (const char **pf = prefixes; *pf; pf++) {
            size_t pl = strlen(*pf);
            if (strncmp(body, *pf, pl) == 0) {
                body += pl;
                break;
            }
        }
        if (body[0]) {
            char work[1024];
            snprintf(work, sizeof(work), "%s", body);
            return resolve_module_prefixes(ctx, source_rel, source_file_qn, work, 0, false);
        }
    }

    return NULL;
}

/* Strategy 1: an existing node at the module QN decides the import; the
 * strategies of resolve_import_after_path run only when there is none. */
static const cbm_gbuf_node_t *resolve_import_strategies(
    const cbm_pipeline_ctx_t *ctx, const char *source_rel, const char *source_file_qn,
    const CBMImport *imp, CBMHashTable *namespace_map, CBMLanguage src_lang) {
    char *target_qn = cbm_pipeline_resolve_module(ctx, source_rel, imp->module_path);
    const cbm_gbuf_node_t *target = cbm_gbuf_find_by_qn(ctx->gbuf, target_qn);
    free(target_qn);
    if (target) {
        return prefer_import_member(ctx, imp, target);
    }
    return resolve_import_after_path(ctx, source_rel, source_file_qn, imp, namespace_map, src_lang);
}

const cbm_gbuf_node_t *cbm_pipeline_resolve_import_node(const cbm_pipeline_ctx_t *ctx,
                                                        const char *source_rel,
                                                        const char *source_file_qn,
                                                        CBMLanguage language, const CBMImport *imp,
                                                        CBMHashTable *namespace_map) {
    if (!ctx || !imp || !imp->module_path) {
        return NULL;
    }

    /* Prefer exact header-file nodes for C/C++ includes so same-stem source or
     * module nodes do not steal the edge target. */
    const cbm_gbuf_node_t *header_target =
        resolve_header_include(ctx, source_rel, source_file_qn, imp->module_path);
    if (header_target) {
        return header_target;
    }
    const cbm_gbuf_node_t *t =
        resolve_import_strategies(ctx, source_rel, source_file_qn, imp, namespace_map, language);
    if (is_c_family_source(source_rel)) {
        return t && t->label && strcmp(t->label, "File") == 0 ? t : NULL;
    }
    return t;
}

/* ── File node package property ──────────────────────────────────── */

/* Persist a file's package clause on its File node so an incremental run
 * can rebuild the namespace map for the files it does not re-extract (see
 * incr_load_stored_namespaces). */
static void file_node_set_package(const cbm_pipeline_ctx_t *ctx, const char *file_qn,
                                  const char *namespace_name) {
    cbm_gbuf_node_t *node = (cbm_gbuf_node_t *)cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    if (!node || !node->label || strcmp(node->label, "File") != 0) {
        return;
    }
    /* Append to the existing object ({"extension":".cs"}); the previous
     * generation's value is gone with the purge of a changed file, so a
     * `package` key already present means this pass set it, or the file is
     * one the pass does not re-extract. */
    const char *props = node->properties_json ? node->properties_json : "{}";
    if (strstr(props, "\"package\"")) {
        return;
    }
    size_t props_len = strlen(props);
    if (props_len < 2 || props[props_len - 1] != '}') {
        return;
    }
    char escaped[PKGMAP_PATH_BUF];
    cbm_json_escape(escaped, sizeof(escaped), namespace_name);
    char json[PKGMAP_PATH_BUF * 2];
    int n = snprintf(json, sizeof(json), "%.*s%s\"package\":\"%s\"}", (int)props_len - 1, props,
                     props_len > 2 ? "," : "", escaped);
    if (n < 0 || n >= (int)sizeof(json)) {
        return;
    }
    cbm_gbuf_node_set_properties_json(ctx->gbuf, node, json);
}

/* ── Namespace map ───────────────────────────────────────────────── */

/* The namespace names themselves, so a caller that has parked some results on
 * disk can still contribute their namespaces (see
 * cbm_result_spill_namespace). A file missing from this map does not fail to
 * resolve -- it resolves DIFFERENTLY, through the looser fallback, which is why
 * an incomplete map changed edge counts in both directions rather than only
 * losing edges. */
static CBMHashTable *namespace_map_build(const cbm_pipeline_ctx_t *ctx, const char *project_name,
                                         const char *const *namespaces, const char *const *rels,
                                         int count) {
    /* NULL means no namespace information (e.g. the CALLS import map), while
     * an empty map means no project file declares a namespace. Every
     * construction failure returns NULL after releasing the accumulated
     * entries. */
    if (count < 0 || (count > 0 && (!namespaces || !rels)))
        return NULL;
    CBMHashTable *map = cbm_ht_create(CBM_SZ_64);
    if (!map) {
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        const char *namespace_name = namespaces[i];
        if (!namespace_name || !namespace_name[0]) {
            continue;
        }
        char *file_qn = NULL;
        char *key = NULL;
        bool ok = false;
        if (!rels[i])
            goto item_done;
        file_qn = cbm_pipeline_fqn_compute(project_name, rels[i], "__file__");
        if (!file_qn) {
            goto item_done;
        }
        if (ctx) {
            file_node_set_package(ctx, file_qn, namespace_name);
        }
        /* Normalize the namespace key to dot-separated form so it matches the
         * dot-normalized lookups in cbm_pipeline_resolve_import_node. */
        key = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, namespace_name);
        if (!key) {
            goto item_done;
        }
        for (char *p = key; *p; p++) {
            if (*p == '\\' || *p == ':' || *p == '/') {
                *p = '.';
            }
        }
        /* Store ALL files declaring a namespace as a '\n'-delimited list so the
         * resolver can pick a non-importer sibling (see resolve loop). The hash
         * table does not copy keys. The map owns memory-core keys and libc
         * values from fqn_compute or the combined allocation below. */
        if (!cbm_ht_has(map, key)) {
            cbm_ht_set(map, key, file_qn); /* map owns key + file_qn */
            /* set returns NULL for both insertion and allocation failure.
             * These lookups allocate nothing and verify ownership transfer. */
            const char *stored_key = cbm_ht_get_key(map, key);
            void *stored_value = cbm_ht_get(map, key);
            ok = stored_key == key && stored_value == file_qn;
            if (stored_key == key)
                key = NULL;
            if (stored_value == file_qn)
                file_qn = NULL;
        } else {
            /* Append to the existing list. Re-key with the STORED key pointer
             * (not our fresh copy) so the map's key pointer never changes —
             * otherwise Verstable would adopt the new key and our cleanup
             * below would free the live key (use-after-free). */
            const char *stored_key = cbm_ht_get_key(map, key);
            const char *cur = (const char *)cbm_ht_get(map, key);
            char *combined = NULL;
            if (stored_key && cur) {
                size_t cur_len = strlen(cur), file_len = strlen(file_qn);
                if (file_len > SIZE_MAX - 2 || cur_len > SIZE_MAX - file_len - 2) {
                    goto item_done;
                }
                size_t need = cur_len + 1 + file_len + 1;
                combined = malloc(need);
                if (combined) {
                    snprintf(combined, need, "%s\n%s", cur, file_qn);
                    (void)cbm_ht_set(map, stored_key, combined);
                    if (cbm_ht_get(map, stored_key) != combined) {
                        free(combined);
                        combined = NULL;
                    } else {
                        free((void *)cur); /* replaced value string */
                    }
                }
            }
            ok = combined != NULL;
        }
    item_done:
        cbm_free(CBM_MEM_CLASS_OTHER, key);
        free(file_qn);
        if (!ok) {
            cbm_pipeline_namespace_map_free(map);
            return NULL;
        }
    }
    return map;
}

static void ns_map_free_entry(const char *key, void *value, void *ud) {
    (void)ud;
    cbm_free(CBM_MEM_CLASS_OTHER, (void *)key);
    free(value);
}

void cbm_pipeline_namespace_map_free(CBMHashTable *map) {
    if (!map) {
        return;
    }
    cbm_ht_foreach(map, ns_map_free_entry, NULL);
    cbm_ht_free(map);
}

/* ── Import maps ─────────────────────────────────────────────────── */

static int compare_file_namespaces(const void *left, const void *right) {
    const char *a = ((const cbm_file_namespace_t *)left)->rel_path;
    const char *b = ((const cbm_file_namespace_t *)right)->rel_path;
    return strcmp(a ? a : "", b ? b : "");
}

void cbm_pipeline_import_maps_build(const cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                    int file_count, const char *const *namespaces,
                                    CBMHashTable **namespace_map) {
    *namespace_map = NULL;
    if (!ctx || !ctx->gbuf || !files || !namespaces) {
        return;
    }
    /* The fresh files, and the previous generation's clauses for the
     * files this pass does not re-extract (incremental routes only; the
     * caller guarantees the two sets are disjoint). */
    int stored = ctx->stored_namespaces ? ctx->stored_namespace_count : 0;
    size_t total = (size_t)file_count + (size_t)stored;
    cbm_file_namespace_t *all = cbm_calloc(CBM_MEM_CLASS_OTHER, (total ? total : 1) * sizeof(*all));
    const char **all_ns = cbm_calloc(CBM_MEM_CLASS_OTHER, (total ? total : 1) * sizeof(char *));
    const char **all_rels = cbm_calloc(CBM_MEM_CLASS_OTHER, (total ? total : 1) * sizeof(char *));
    if (!all || !all_ns || !all_rels) {
        cbm_free(CBM_MEM_CLASS_OTHER, all);
        cbm_free(CBM_MEM_CLASS_OTHER, all_ns);
        cbm_free(CBM_MEM_CLASS_OTHER, all_rels);
        return;
    }
    for (int i = 0; i < file_count; i++) {
        all[i] = (cbm_file_namespace_t){.rel_path = files[i].rel_path,
                                        .namespace_name = (char *)namespaces[i]};
    }
    for (int i = 0; i < stored; i++) {
        all[file_count + i] = ctx->stored_namespaces[i];
    }
    /* The first file of a namespace stands for it, so the order must not
     * depend on which files this run happens to parse. */
    qsort(all, total, sizeof(*all), compare_file_namespaces);
    for (size_t i = 0; i < total; i++) {
        all_ns[i] = all[i].namespace_name;
        all_rels[i] = all[i].rel_path;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, all);
    *namespace_map = namespace_map_build(ctx, ctx->project_name, all_ns, all_rels, (int)total);
    cbm_free(CBM_MEM_CLASS_OTHER, all_ns);
    cbm_free(CBM_MEM_CLASS_OTHER, all_rels);
}
