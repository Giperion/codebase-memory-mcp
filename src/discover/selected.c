/* The files of the graph stage, taken from the listing that the name index uses. */
#include "discover/discover.h"
#include "foundation/compat.h"
#include "foundation/log.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    cbm_file_info_t *files;
    int count;
    char **excluded;
    int excluded_count;
    cbm_ignored_file_t *ignored;
    int ignored_count, ignored_total;
} result_t;

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

bool cbm_discover_mode_skips(const char *path, cbm_index_mode_t mode) {
    char part[256];
    if (mode == CBM_MODE_FULL) {
        return false;
    }
    for (const char *slash; (slash = strchr(path, '/')) != NULL; path = slash + 1) {
        snprintf(part, sizeof(part), "%.*s", (int)(slash - path), path);
        if (cbm_should_skip_dir(part, mode)) {
            return true;
        }
    }
    return cbm_should_skip_filename(path, mode) || cbm_matches_fast_pattern(path, mode);
}

static bool is_bad(const cbm_source_selection_t *selection, const char *path) {
    for (size_t i = 0; i < selection->bad_file_count; i++) {
        if (strcmp(selection->bad_files[i].path, path) == 0) {
            return true;
        }
    }
    return false;
}

static bool add_ignored(result_t *r, const char *path, const char *reason) {
    r->ignored_total++;
    if (r->ignored_count == CBM_DISCOVER_IGNORED_CAP) {
        return true;
    }
    cbm_ignored_file_t *file = &r->ignored[r->ignored_count++];
    file->rel_path = strdup(path);
    file->reason = strdup(reason);
    return file->rel_path && file->reason;
}

static bool add_file(result_t *r, const char *root, const cbm_listed_file_t *listed) {
    static const int64_t UNIX_EPOCH_S = 11644473600, FILETIME_PER_S = 10000000, NS_PER_S = 1000000000;
    size_t size = strlen(root) + strlen(listed->path) + 2;
    char *path = malloc(size);
    if (!path) {
        return false;
    }
    snprintf(path, size, "%s/%s", root, listed->path);
    CBMLanguage lang = cbm_language_for_file(base_name(listed->path), path);
    if (lang == CBM_LANG_COUNT) {
        free(path);
        return true;
    }
    cbm_file_info_t *file = &r->files[r->count++];
    *file = (cbm_file_info_t){.path = path,
                              .rel_path = strdup(listed->path),
                              .language = lang,
                              .size = (int64_t)listed->size,
                              .mtime_ns = ((int64_t)(listed->mtime / FILETIME_PER_S) - UNIX_EPOCH_S) * NS_PER_S};
    return file->rel_path != NULL;
}

/* As NTFS sorts names. */
static int compare_names(const char *a, size_t a_len, const char *b, size_t b_len) {
    int order = _strnicmp(a, b, a_len < b_len ? a_len : b_len);
    return order ? order : (a_len > b_len) - (a_len < b_len);
}

/* The order in which the walk of discover.c meets the files: those of a folder first, then its subfolders, the last
 * one first. Where several candidates are equally good the graph takes the first, so its edges depend on the order. */
static int compare_walk(const void *left, const void *right) {
    const char *a = ((const cbm_listed_file_t *)left)->path, *b = ((const cbm_listed_file_t *)right)->path;
    for (;;) {
        size_t a_len = strcspn(a, "/"), b_len = strcspn(b, "/");
        bool a_file = !a[a_len], b_file = !b[b_len];
        if (a_file != b_file) {
            return a_file ? -1 : 1;
        }
        int order = compare_names(a, a_len, b, b_len);
        if (order || a_file) {
            return a_file ? order : -order;
        }
        a += a_len + 1;
        b += b_len + 1;
    }
}

static bool fill(const char *root, const cbm_source_selection_t *selection, cbm_index_mode_t mode,
                 cbm_file_list_t *list, result_t *r) {
    if (list->count) {
        qsort(list->files, list->count, sizeof(*list->files), compare_walk);
    }
    r->files = calloc(list->count + 1, sizeof(*r->files));
    r->excluded = calloc(list->skipped_dirs + 1, sizeof(*r->excluded));
    r->ignored = calloc(CBM_DISCOVER_IGNORED_CAP, sizeof(*r->ignored));
    bool ok = r->files && r->excluded && r->ignored && list->count < INT32_MAX && list->skipped_dirs < INT32_MAX;
    for (size_t i = 0; ok && i < list->skipped_dirs; i++) {
        r->excluded[r->excluded_count++] = strdup(list->skipped_dir_paths[i]);
        ok = r->excluded[i] != NULL;
    }
    for (size_t i = 0; ok && i < list->left_out_file_count; i++) {
        ok = add_ignored(r, list->left_out_files[i].path, list->left_out_files[i].reason);
    }
    for (size_t i = 0; ok && i < list->count; i++) {
        const cbm_listed_file_t *file = &list->files[i];
        if (cbm_discover_mode_skips(file->path, mode)) {
            ok = add_ignored(r, file->path, "fast-pattern");
        } else if (!is_bad(selection, file->path)) {
            ok = add_file(r, root, file);
        }
    }
    return ok;
}

int cbm_discover_selected(const char *repo_path, const cbm_source_selection_t *selection, cbm_index_mode_t mode,
                          cbm_file_info_t **out, int *count, char ***excluded_out, int *excluded_count_out,
                          cbm_ignored_file_t **ignored_out, int *ignored_count_out, int *ignored_total_out) {
    static const CBMLanguage languages[] = {CBM_LANG_C, CBM_LANG_CPP, CBM_LANG_CSHARP, CBM_LANG_RUST};
    const char **extensions = cbm_language_extensions(languages, sizeof(languages) / sizeof(languages[0]));
    cbm_file_list_opts_t opts = {.root = repo_path,
                                 .extensions = extensions,
                                 .uproject = selection->uproject,
                                 .find_uproject = selection->find_uproject,
                                 .third_party = selection->third_party};
    cbm_file_list_t list = {0};
    result_t r = {0};
    bool listed = extensions && cbm_file_list_build(&opts, &list);
    bool ok = listed && fill(repo_path, selection, mode, &list, &r);
    if (!ok) {
        cbm_log_error("discover.selected", "root", repo_path, "reason",
                      list.warnings ? list.warnings : "out of memory");
        cbm_discover_free(r.files, r.count);
        cbm_discover_free_excluded(r.excluded, r.excluded_count);
        cbm_discover_free_ignored(r.ignored, r.ignored_count);
        r = (result_t){0};
    }
    if (listed || extensions) {
        cbm_file_list_free(&list);
    }
    free((void *)extensions);
    *out = r.files;
    *count = r.count;
    *excluded_out = r.excluded;
    *excluded_count_out = r.excluded_count;
    *ignored_out = r.ignored;
    *ignored_count_out = r.ignored_count;
    *ignored_total_out = r.ignored_total;
    return ok ? 0 : -1;
}
