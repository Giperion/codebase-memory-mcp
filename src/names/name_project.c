#include "names/name_project.h"

#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/platform.h"
#include "foundation/str_util.h"
#include "names/name_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson/yyjson.h>

static const char INDEX_TAIL[] = ".names";
static const char INFO_TAIL[] = ".names.json";

/* ---- paths ---- */

static bool make_path(const char *project, const char *tail, char *out, size_t cap) {
    const char *cache = cbm_resolve_cache_dir();
    if (!cache || !project || !cbm_validate_project_name(project)) {
        return false;
    }
    int len = snprintf(out, cap, "%s/%s%s", cache, project, tail);
    return len > 0 && (size_t)len < cap;
}

bool cbm_name_project_index_path(const char *project, char *out, size_t cap) {
    return make_path(project, INDEX_TAIL, out, cap);
}

bool cbm_name_project_info_path(const char *project, char *out, size_t cap) {
    return make_path(project, INFO_TAIL, out, cap);
}

bool cbm_name_project_exists(const char *project) {
    char path[CBM_SZ_4K];
    return make_path(project, INFO_TAIL, path, sizeof(path)) && cbm_file_exists(path) &&
           make_path(project, INDEX_TAIL, path, sizeof(path)) && cbm_file_exists(path);
}

bool cbm_name_project_delete(const char *project) {
    char path[CBM_SZ_4K];
    if (!make_path(project, INDEX_TAIL, path, sizeof(path))) {
        return true;
    }
    bool gone = cbm_name_index_delete(path);
    if (make_path(project, INFO_TAIL, path, sizeof(path)) && cbm_file_exists(path)) {
        gone = cbm_unlink(path) == 0 && gone;
    }
    return gone;
}

static int compare_names(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

char **cbm_name_project_list(size_t *count) {
    *count = 0;
    const char *cache = cbm_resolve_cache_dir();
    cbm_dir_t *dir = cache ? cbm_opendir(cache) : NULL;
    char **names = NULL;
    size_t cap = 0;
    for (cbm_dirent_t *entry; dir && (entry = cbm_readdir(dir)) != NULL;) {
        size_t len = strlen(entry->name), tail = sizeof(INFO_TAIL) - 1;
        if (len <= tail || strcmp(entry->name + len - tail, INFO_TAIL) != 0) {
            continue;
        }
        if (*count == cap) {
            cap = cap ? cap * 2 : 16;
            char **grown = realloc(names, cap * sizeof(*names));
            if (!grown) {
                break;
            }
            names = grown;
        }
        char *name = _strdup(entry->name);
        if (name) {
            name[len - tail] = '\0';
            names[(*count)++] = name;
        }
    }
    if (dir) {
        cbm_closedir(dir);
    }
    if (*count) {
        qsort(names, *count, sizeof(*names), compare_names);
    }
    return names;
}

/* ---- reading ---- */

typedef struct {
    const char *key;
    size_t offset;
} text_field_t;

static const text_field_t TEXTS[] = {
    {"project", offsetof(cbm_name_project_t, name)},
    {"root_path", offsetof(cbm_name_project_t, root)},
    {"uproject", offsetof(cbm_name_project_t, uproject)},
    {"third_party", offsetof(cbm_name_project_t, third_party)},
    {"uproject_used", offsetof(cbm_name_project_t, uproject_used)},
    {"indexed_at", offsetof(cbm_name_project_t, indexed_at)},
    {"program", offsetof(cbm_name_project_t, program)},
    {"mode", offsetof(cbm_name_project_t, mode)},
    {"warnings", offsetof(cbm_name_project_t, warnings)},
};

static const text_field_t NUMBERS[] = {
    {"files", offsetof(cbm_name_project_t, files)},
    {"symbols", offsetof(cbm_name_project_t, symbols)},
    {"unused_plugin_files", offsetof(cbm_name_project_t, unused_plugin_files)},
    {"unused_third_party_files", offsetof(cbm_name_project_t, unused_third_party_files)},
};

enum { TEXT_COUNT = sizeof(TEXTS) / sizeof(TEXTS[0]), NUMBER_COUNT = sizeof(NUMBERS) / sizeof(NUMBERS[0]) };

static char **text_at(const cbm_name_project_t *p, size_t i) {
    return (char **)(void *)((char *)p + TEXTS[i].offset);
}

static int64_t *number_at(const cbm_name_project_t *p, size_t i) {
    return (int64_t *)(void *)((char *)p + NUMBERS[i].offset);
}

bool cbm_name_project_add_skip(cbm_name_project_t *p, const char *path, const char *phase, int64_t mtime) {
    for (size_t i = 0; i < p->graph_skip_count; i++) {
        if (strcmp(p->graph_skips[i].path, path) == 0) {
            return true;
        }
    }
    cbm_graph_skip_t *grown = realloc(p->graph_skips, (p->graph_skip_count + 1) * sizeof(*grown));
    if (!grown) {
        return false;
    }
    p->graph_skips = grown;
    cbm_graph_skip_t *skip = &grown[p->graph_skip_count];
    *skip = (cbm_graph_skip_t){_strdup(path), _strdup(phase), mtime};
    if (!skip->path || !skip->phase) {
        free(skip->path);
        free(skip->phase);
        return false;
    }
    p->graph_skip_count++;
    return true;
}

static char **read_texts(yyjson_val *list, size_t *count) {
    size_t i, max;
    yyjson_val *item;
    char **texts = calloc(yyjson_arr_size(list) + 1, sizeof(*texts));
    yyjson_arr_foreach(list, i, max, item) {
        const char *text = yyjson_get_str(item);
        if (texts && text && (texts[*count] = _strdup(text)) != NULL) {
            ++*count;
        }
    }
    return texts;
}

static void read_lists(yyjson_val *root, cbm_name_project_t *p) {
    size_t i, max;
    yyjson_val *item;
    p->failed_files = read_texts(yyjson_obj_get(root, "failed_files"), &p->failed_file_count);
    p->unread = read_texts(yyjson_obj_get(root, "unread"), &p->unread_count);
    yyjson_arr_foreach(yyjson_obj_get(root, "graph_skips"), i, max, item) {
        const char *path = yyjson_get_str(yyjson_obj_get(item, "path"));
        const char *phase = yyjson_get_str(yyjson_obj_get(item, "phase"));
        if (path && phase) {
            cbm_name_project_add_skip(p, path, phase, yyjson_get_sint(yyjson_obj_get(item, "mtime")));
        }
    }
}

uint64_t cbm_name_project_file_version(const char *project) {
    char path[CBM_SZ_4K];
    return make_path(project, INFO_TAIL, path, sizeof(path)) ? cbm_name_index_file_version(path) : 0;
}

uint64_t cbm_name_project_version(const char *project) {
    char path[CBM_SZ_4K];
    uint64_t version = make_path(project, INDEX_TAIL, path, sizeof(path)) ? ni_memory_description(path, NULL) : 0;
    return version ? version : cbm_name_project_file_version(project);
}

static bool parse(char *json, size_t size, cbm_name_project_t *out);

bool cbm_name_project_load(const char *project, cbm_name_project_t *out) {
    char path[CBM_SZ_4K];
    char *json = NULL;
    if (make_path(project, INDEX_TAIL, path, sizeof(path)) && ni_memory_description(path, &json) && json) {
        return parse(json, strlen(json), out);
    }
    return cbm_name_project_load_file(project, out);
}

bool cbm_name_project_load_file(const char *project, cbm_name_project_t *out) {
    char path[CBM_SZ_4K];
    size_t size = 0;
    char *json = make_path(project, INFO_TAIL, path, sizeof(path)) ? ni_read_file(path, &size) : NULL;
    return parse(json, size, out);
}

/* Frees the text. */
static bool parse(char *json, size_t size, cbm_name_project_t *out) {
    *out = (cbm_name_project_t){0};
    if (!json) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(json, size, 0);
    free(json);
    yyjson_val *root = yyjson_doc_get_root(doc);
    for (size_t i = 0; i < TEXT_COUNT; i++) {
        const char *text = yyjson_get_str(yyjson_obj_get(root, TEXTS[i].key));
        *text_at(out, i) = text ? _strdup(text) : NULL;
    }
    for (size_t i = 0; i < NUMBER_COUNT; i++) {
        *number_at(out, i) = yyjson_get_sint(yyjson_obj_get(root, NUMBERS[i].key));
    }
    read_lists(root, out);
    yyjson_doc_free(doc);
    if (!out->name || !out->root) {
        cbm_name_project_free(out);
        return false;
    }
    return true;
}

void cbm_name_project_free(cbm_name_project_t *p) {
    for (size_t i = 0; i < TEXT_COUNT; i++) {
        free(*text_at(p, i));
    }
    for (size_t i = 0; i < p->failed_file_count; i++) {
        free(p->failed_files[i]);
    }
    for (size_t i = 0; i < p->unread_count; i++) {
        free(p->unread[i]);
    }
    for (size_t i = 0; i < p->graph_skip_count; i++) {
        free(p->graph_skips[i].path);
        free(p->graph_skips[i].phase);
    }
    free(p->failed_files);
    free(p->unread);
    free(p->graph_skips);
    *p = (cbm_name_project_t){0};
}

/* ---- writing ---- */

static void add_texts(yyjson_mut_doc *doc, yyjson_mut_val *root, const char *key, char *const *texts, size_t count) {
    yyjson_mut_val *list = yyjson_mut_arr(doc);
    for (size_t i = 0; i < count; i++) {
        yyjson_mut_arr_add_str(doc, list, texts[i]);
    }
    yyjson_mut_obj_add_val(doc, root, key, list);
}

static yyjson_mut_doc *to_json(const cbm_name_project_t *p) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    for (size_t i = 0; i < TEXT_COUNT; i++) {
        if (*text_at(p, i)) {
            yyjson_mut_obj_add_str(doc, root, TEXTS[i].key, *text_at(p, i));
        }
    }
    for (size_t i = 0; i < NUMBER_COUNT; i++) {
        yyjson_mut_obj_add_sint(doc, root, NUMBERS[i].key, *number_at(p, i));
    }
    add_texts(doc, root, "failed_files", p->failed_files, p->failed_file_count);
    add_texts(doc, root, "unread", p->unread, p->unread_count);
    yyjson_mut_val *skips = yyjson_mut_arr(doc);
    for (size_t i = 0; i < p->graph_skip_count; i++) {
        yyjson_mut_val *skip = yyjson_mut_arr_add_obj(doc, skips);
        yyjson_mut_obj_add_str(doc, skip, "path", p->graph_skips[i].path);
        yyjson_mut_obj_add_str(doc, skip, "phase", p->graph_skips[i].phase);
        yyjson_mut_obj_add_sint(doc, skip, "mtime", p->graph_skips[i].mtime);
    }
    yyjson_mut_obj_add_val(doc, root, "graph_skips", skips);
    return doc;
}

/* Does the file say this already, apart from the time? */
static bool is_same_text(const char *path, const char *text) {
    size_t size = 0;
    char *old = ni_read_file(path, &size);
    const char *a = old ? strstr(old, "\"indexed_at\"") : NULL, *b = strstr(text, "\"indexed_at\"");
    const char *a_end = a ? strchr(a, '\n') : NULL, *b_end = b ? strchr(b, '\n') : NULL;
    bool same =
        a_end && b_end && a - old == b - text && memcmp(old, text, (size_t)(a - old)) == 0 && strcmp(a_end, b_end) == 0;
    free(old);
    return same;
}

static bool save(const cbm_name_project_t *p, bool always) {
    char path[CBM_SZ_4K];
    if (!make_path(p->name, INFO_TAIL, path, sizeof(path))) {
        return false;
    }
    yyjson_mut_doc *doc = to_json(p);
    size_t size = 0;
    char *text = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &size);
    bool done = text && ((!always && is_same_text(path, text)) || ni_publish(path, text, size));
    free(text);
    yyjson_mut_doc_free(doc);
    return done;
}

bool cbm_name_project_save(const cbm_name_project_t *p) {
    return save(p, true);
}

bool cbm_name_project_save_changes(const cbm_name_project_t *p) {
    return save(p, false);
}

bool cbm_name_project_save_in_memory(const cbm_name_project_t *p) {
    char path[CBM_SZ_4K];
    yyjson_mut_doc *doc = to_json(p);
    char *text = yyjson_mut_write(doc, 0, NULL);
    bool done = text && make_path(p->name, INDEX_TAIL, path, sizeof(path)) && ni_memory_describe(path, text);
    free(text);
    yyjson_mut_doc_free(doc);
    return done;
}

/* ---- small things ---- */

const char *cbm_name_program_id(void) {
    static char id[64];
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending = FALSE;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        wchar_t path[4096];
        WIN32_FILE_ATTRIBUTE_DATA data = {0};
        DWORD len = GetModuleFileNameW(NULL, path, 4096);
        if (len && len < 4096) {
            GetFileAttributesExW(path, GetFileExInfoStandard, &data);
        }
        snprintf(id, sizeof(id), "%lu-%08lx%08lx", data.nFileSizeLow, data.ftLastWriteTime.dwHighDateTime,
                 data.ftLastWriteTime.dwLowDateTime);
        InitOnceComplete(&once, 0, NULL);
    }
    return id;
}

bool cbm_third_party_parse(const char *text, cbm_third_party_t *out) {
    static const char *const names[] = {"used", "all", "none"}; /* in the order of cbm_third_party_t */
    for (int i = 0; text && i < 3; i++) {
        if (_stricmp(text, names[i]) == 0) {
            *out = (cbm_third_party_t)i;
            return true;
        }
    }
    return false;
}
