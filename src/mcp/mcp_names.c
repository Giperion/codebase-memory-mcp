#include "mcp/mcp_names.h"

#include "discover/userconfig.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/mem.h"
#include "foundation/platform.h"
#include "foundation/win_utf8.h"
#include "mcp/index_supervisor.h"
#include "mcp/mcp_internal.h"
#include "names/name_index.h"
#include "names/pool.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <psapi.h>

static char *format_text(const char *format, ...) {
    va_list args, copy;
    va_start(args, format);
    va_copy(copy, args);
    int len = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    char *text = len >= 0 ? malloc((size_t)len + 1) : NULL;
    if (text) {
        vsnprintf(text, (size_t)len + 1, format, args);
    }
    va_end(args);
    return text;
}

static bool same_path(const char *a, const char *b) {
    return a && b && cbm_strcasecmp(a, b) == 0;
}

/* ---- the first stage ---- */

/* From the arguments, else from the last run, else the default. */
static char *option(const char *args, const char *key, const char *last, const char *fallback) {
    char *value = cbm_mcp_get_string_arg(args, key);
    if (value && value[0]) {
        return value;
    }
    free(value);
    return _strdup(last && last[0] ? last : fallback);
}

static void take_reported_files(cbm_name_project_t *project, const cbm_name_report_t *report) {
    project->failed_files = calloc(report->failure_count + 1, sizeof(*project->failed_files));
    project->unread = calloc(report->failure_count + 1, sizeof(*project->unread));
    for (size_t i = 0; project->failed_files && project->unread && i < report->failure_count; i++) {
        const cbm_name_failure_t *failure = &report->failures[i];
        char *text = format_text("%s: %s", failure->path ? failure->path : "?", failure->reason);
        if (text) {
            project->failed_files[project->failed_file_count++] = text;
        }
        char *path = failure->unread && failure->path ? _strdup(failure->path) : NULL;
        if (path) {
            project->unread[project->unread_count++] = path;
        }
    }
}

static int64_t file_mtime(const char *root, const char *path) {
    char full[CBM_SZ_4K];
    cbm_path_info_t info = {0};
    snprintf(full, sizeof(full), "%s/%s", root, path);
    return cbm_path_info_utf8(full, &info) == CBM_PATH_INFO_OK ? info.mtime_ns : 0;
}

/* The files that broke the graph stage: those of this call, and earlier ones that did not change since. */
static void take_graph_skips(cbm_name_project_t *project, const cbm_name_project_t *last, const char *args) {
    bool same_program = last->program && strcmp(last->program, cbm_name_program_id()) == 0;
    for (size_t i = 0; same_program && i < last->graph_skip_count; i++) {
        const cbm_graph_skip_t *skip = &last->graph_skips[i];
        if (file_mtime(project->root, skip->path) == skip->mtime) {
            cbm_name_project_add_skip(project, skip->path, skip->phase, skip->mtime);
        }
    }
    yyjson_doc *doc = yyjson_read(args, strlen(args), 0);
    size_t i, max;
    yyjson_val *item;
    yyjson_arr_foreach(yyjson_obj_get(yyjson_doc_get_root(doc), CBM_INDEX_BAD_FILES_ARG), i, max, item) {
        const char *path = yyjson_get_str(yyjson_obj_get(item, "path"));
        const char *phase = yyjson_get_str(yyjson_obj_get(item, "phase"));
        if (path && phase) {
            cbm_name_project_add_skip(project, path, phase, file_mtime(project->root, path));
        }
    }
    yyjson_doc_free(doc);
}

static bool set_selection(cbm_names_run_t *run, cbm_third_party_t third_party) {
    const cbm_name_project_t *project = &run->project;
    run->bad_files = calloc(project->graph_skip_count + 1, sizeof(*run->bad_files));
    for (size_t i = 0; run->bad_files && i < project->graph_skip_count; i++) {
        run->bad_files[i] = (cbm_bad_file_t){project->graph_skips[i].path, project->graph_skips[i].phase};
    }
    run->selection = (cbm_source_selection_t){.uproject = run->report.uproject,
                                              .third_party = third_party,
                                              .bad_files = run->bad_files,
                                              .bad_file_count = run->bad_files ? project->graph_skip_count : 0};
    return run->bad_files != NULL;
}

static void log_report(const char *project, const cbm_name_report_t *r) {
    char files[32], symbols[32], reused[32], times[96], memory[32];
    snprintf(files, sizeof(files), "%zu", r->files);
    snprintf(symbols, sizeof(symbols), "%zu", r->symbols);
    snprintf(reused, sizeof(reused), "%zu", r->reused);
    snprintf(times, sizeof(times), "%d+%d+%d", r->list_ms, r->scan_ms, r->write_ms);
    snprintf(memory, sizeof(memory), "%zu", cbm_mem_peak_rss() / (1024 * 1024));
    cbm_log_info("names.published", "project", project, "files", files, "symbols", symbols, "reused", reused,
                 "list_scan_write_ms", times, "peak_rss_mb", memory);
}

static void set_time(cbm_name_project_t *project) {
    time_t now = time(NULL);
    struct tm parts;
    char text[32] = "";
    if (cbm_gmtime_r(&now, &parts)) {
        strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &parts);
    }
    project->indexed_at = _strdup(text);
}

typedef struct {
    cbm_third_party_t third_party;
    bool rescan, in_memory;
    const atomic_int *cancelled;
    cbm_name_cache_t *cache; /* see cbm_names_run_in_memory() */
} stage_choice_t;

typedef struct {
    cbm_name_cache_t *cache;
    const char *project;
} holder_t;

static void let_go(void *context) {
    const holder_t *holder = context;
    cbm_name_cache_outdated(holder->cache, holder->project);
}

static bool run_stage(cbm_names_run_t *run, const cbm_name_project_t *last, stage_choice_t choice) {
    char index_path[CBM_SZ_4K];
    if (!cbm_name_project_index_path(run->project.name, index_path, sizeof(index_path))) {
        run->report.error = "the cache directory cannot be used";
        return false;
    }
    char directory[CBM_SZ_4K];
    snprintf(directory, sizeof(directory), "%s", cbm_resolve_cache_dir());
    (void)cbm_mkdir_p(directory, 0755);
    bool is_auto = _stricmp(run->project.uproject, "auto") == 0;
    bool is_none = _stricmp(run->project.uproject, "none") == 0;
    holder_t holder = {choice.cache, run->project.name};
    cbm_name_stage_opts_t opts = {
        .root = run->project.root,
        .index_path = index_path,
        .uproject = is_auto || is_none ? NULL : run->project.uproject,
        .find_uproject = is_auto,
        .third_party = choice.third_party,
        .reuse = !choice.rescan && last->program && strcmp(last->program, cbm_name_program_id()) == 0 &&
                 same_path(last->root, run->project.root),
        .cancelled = choice.cancelled,
        .in_memory = choice.in_memory,
        .on_new = let_go,
        .on_new_context = &holder,
    };
    long workers = 0;
    if (cbm_env_long("CBM_WORKERS", &workers) && workers > 0) {
        opts.threads = (int)(workers < 128 ? workers : 128);
    }
    const cbm_userconfig_t *previous = cbm_get_user_lang_config();
    cbm_userconfig_t *config = cbm_userconfig_load(run->project.root);
    cbm_set_user_lang_config(config);
    bool done = cbm_name_stage_run(&opts, &run->report);
    cbm_set_user_lang_config(previous);
    /* Another thread may just look something up in it: the last one stays until the next. */
    static cbm_userconfig_t *volatile last_config;
    cbm_userconfig_free(InterlockedExchangePointer((void *volatile *)&last_config, config));
    if (!done && opts.uproject && !run->report.uproject) {
        run->refusal = format_text("uproject cannot be read: %s", opts.uproject);
    } else if (!done && opts.uproject && run->report.files == 0 && run->report.warnings && !run->report.cancelled) {
        run->refusal = _strdup(run->report.warnings);
    }
    return done;
}

/* What the stage found out goes into the description of the project. */
static void take_report(cbm_name_project_t *p, const cbm_name_report_t *r) {
    p->uproject_used = r->uproject ? _strdup(r->uproject) : NULL;
    p->warnings = r->warnings ? _strdup(r->warnings) : NULL;
    p->files = (int64_t)r->files;
    p->symbols = (int64_t)r->symbols;
    p->unused_plugin_files = (int64_t)r->unused_plugin_files;
    p->unused_third_party_files = (int64_t)r->unused_third_party_files;
    take_reported_files(p, r);
}

void cbm_names_run_in_memory(cbm_names_run_t *run, const cbm_name_project_t *last, const atomic_int *cancelled,
                             cbm_name_cache_t *cache) {
    *run = (cbm_names_run_t){0};
    cbm_name_project_t *p = &run->project;
    p->name = _strdup(last->name);
    p->root = _strdup(last->root);
    p->mode = _strdup(last->mode && last->mode[0] ? last->mode : "full");
    p->program = _strdup(cbm_name_program_id());
    p->uproject = _strdup(last->uproject && last->uproject[0] ? last->uproject : "auto");
    p->third_party = _strdup(last->third_party && last->third_party[0] ? last->third_party : "used");
    set_time(p);
    stage_choice_t choice = {.in_memory = true, .cancelled = cancelled, .cache = cache};
    if (!p->name || !p->root || !p->mode || !p->program || !p->uproject || !p->third_party) {
        run->report.error = "out of memory";
    } else if (!cbm_third_party_parse(p->third_party, &choice.third_party)) {
        run->report.too_much = true; /* the whole stage says what is wrong with it */
    } else {
        run->published = run_stage(run, last, choice);
    }
    if (!run->published) {
        return;
    }
    take_graph_skips(p, last, "{}");
    take_report(p, &run->report);
    if (!cbm_name_project_save_in_memory(p) && !cbm_name_project_save_changes(p)) {
        run->report.error = "the description of the project could not be written";
    }
    log_report(p->name, &run->report);
}

void cbm_names_run(cbm_names_run_t *run, const char *args, const char *project, const char *root, const char *mode,
                   const atomic_int *cancelled) {
    *run = (cbm_names_run_t){0};
    cbm_name_project_t last;
    (void)cbm_name_project_load(project, &last);
    cbm_name_project_t *p = &run->project;
    p->name = _strdup(project);
    p->root = _strdup(root);
    p->mode = _strdup(mode && mode[0] ? mode : "full");
    p->program = _strdup(cbm_name_program_id());
    p->uproject = option(args, "uproject", last.uproject, "auto");
    p->third_party = option(args, "third_party", last.third_party, "used");
    set_time(p);
    cbm_third_party_t third_party = CBM_THIRD_PARTY_USED;
    if (!p->name || !p->root || !p->mode || !p->program || !p->uproject || !p->third_party) {
        run->report.error = "out of memory";
    } else if (!cbm_third_party_parse(p->third_party, &third_party)) {
        run->refusal = format_text("third_party must be used, all or none, not '%s'", p->third_party);
    } else {
        cbm_normalize_path_sep(p->uproject);
        run->published = run_stage(run, &last,
                                   (stage_choice_t){.third_party = third_party,
                                                    .rescan = cbm_mcp_get_bool_arg(args, "rescan"),
                                                    .cancelled = cancelled});
        take_graph_skips(p, &last, args);
    }
    if (run->published) {
        take_report(p, &run->report);
        if (!(run->report.replaced ? cbm_name_project_save : cbm_name_project_save_changes)(p)) {
            run->report.error = "the description of the project could not be written";
        }
        log_report(project, &run->report);
    } else {
        cbm_log_warn("names.failed", "project", project, "reason",
                     run->refusal        ? run->refusal
                     : run->report.error ? run->report.error
                                         : "");
    }
    if (!set_selection(run, third_party)) {
        run->report.error = "out of memory";
    }
    cbm_name_project_free(&last);
}

static void add_text(yyjson_mut_doc *doc, yyjson_mut_val *object, const char *key, const char *text) {
    if (text && text[0]) {
        yyjson_mut_obj_add_strcpy(doc, object, key, text);
    }
}

static void add_count(yyjson_mut_doc *doc, yyjson_mut_val *object, const char *key, int64_t count) {
    if (count) {
        yyjson_mut_obj_add_sint(doc, object, key, count);
    }
}

static void add_failed(yyjson_mut_doc *doc, yyjson_mut_val *object, const cbm_name_project_t *project) {
    enum { SHOWN = 20 };
    if (!project->failed_file_count) {
        return;
    }
    yyjson_mut_obj_add_sint(doc, object, "failed_count", (int64_t)project->failed_file_count);
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, object, "failed_files");
    for (size_t i = 0; i < project->failed_file_count && i < SHOWN; i++) {
        yyjson_mut_arr_add_strcpy(doc, list, project->failed_files[i]);
    }
}

static void add_project(yyjson_mut_doc *doc, yyjson_mut_val *object, const cbm_name_project_t *p) {
    yyjson_mut_obj_add_sint(doc, object, "files", p->files);
    yyjson_mut_obj_add_sint(doc, object, "symbols", p->symbols);
    add_text(doc, object, "uproject", p->uproject_used ? p->uproject_used : "none");
    add_text(doc, object, "third_party", p->third_party);
    add_count(doc, object, "left_out_unused_plugin_files", p->unused_plugin_files);
    add_count(doc, object, "left_out_unused_third_party_files", p->unused_third_party_files);
    add_failed(doc, object, p);
    add_text(doc, object, "warnings", p->warnings);
}

void cbm_names_run_describe(const cbm_names_run_t *run, yyjson_mut_doc *doc, yyjson_mut_val *root) {
    const cbm_name_report_t *r = &run->report;
    yyjson_mut_val *names = yyjson_mut_obj_add_obj(doc, root, "names");
    yyjson_mut_obj_add_str(doc, names, "status", run->published ? "ready" : "failed");
    if (run->published) {
        add_project(doc, names, &run->project);
        yyjson_mut_obj_add_sint(doc, names, "scanned", (int64_t)r->scanned);
        yyjson_mut_obj_add_sint(doc, names, "reused", (int64_t)r->reused);
        yyjson_mut_obj_add_sint(doc, names, "list_ms", r->list_ms);
        yyjson_mut_obj_add_sint(doc, names, "scan_ms", r->scan_ms);
        yyjson_mut_obj_add_sint(doc, names, "write_ms", r->write_ms);
    } else {
        add_text(doc, names, "warnings", r->warnings);
    }
    add_text(doc, names, "error", run->refusal ? run->refusal : r->error);
}

bool cbm_names_run_load(cbm_names_run_t *run, const char *args, const char *project) {
    *run = (cbm_names_run_t){0};
    cbm_name_project_t *p = &run->project;
    cbm_name_project_t last = {0};
    cbm_third_party_t third_party;
    if (!cbm_name_project_load(project, p) || !cbm_third_party_parse(p->third_party, &third_party)) {
        cbm_names_run_free(run);
        return false;
    }
    /* The files to leave out are chosen anew: some may have changed, and this attempt may add one. */
    last.program = p->program;
    last.graph_skips = p->graph_skips;
    last.graph_skip_count = p->graph_skip_count;
    p->graph_skips = NULL;
    p->graph_skip_count = 0;
    take_graph_skips(p, &last, args);
    last.program = NULL;
    cbm_name_project_free(&last);
    run->published = true;
    run->report.uproject = p->uproject_used ? _strdup(p->uproject_used) : NULL;
    if (!cbm_name_project_save_changes(p) || !set_selection(run, third_party)) {
        cbm_names_run_free(run);
        return false;
    }
    return true;
}

void cbm_names_run_free(cbm_names_run_t *run) {
    cbm_name_project_free(&run->project);
    cbm_name_report_free(&run->report);
    free(run->bad_files);
    free(run->refusal);
    *run = (cbm_names_run_t){0};
}

bool cbm_names_describe_project(const char *project, yyjson_mut_doc *doc, yyjson_mut_val *root) {
    cbm_name_project_t p;
    if (!cbm_name_project_load(project, &p)) {
        return false;
    }
    yyjson_mut_val *names = yyjson_mut_obj_add_obj(doc, root, "names");
    yyjson_mut_obj_add_str(doc, names, "status", cbm_name_project_exists(project) ? "ready" : "missing");
    add_text(doc, names, "indexed_at", p.indexed_at);
    add_project(doc, names, &p);
    if (p.graph_skip_count) { /* files of C# and Rust that broke the graph stage, until they change */
        yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, root, "graph_without");
        for (size_t i = 0; i < p.graph_skip_count; i++) {
            char *text = format_text("%s: %s", p.graph_skips[i].path, p.graph_skips[i].phase);
            yyjson_mut_arr_add_strcpy(doc, list, text ? text : "");
            free(text);
        }
    }
    cbm_name_project_free(&p);
    return true;
}

/* ---- the open index ---- */

struct cbm_name_cache {
    cbm_name_project_t project;
    cbm_name_index_t *index;
    cbm_refs_t *refs;
    uint64_t version, project_version;
    bool checked; /* that there is no newer version, for this request */
};

cbm_name_cache_t *cbm_name_cache_new(void) {
    return calloc(1, sizeof(cbm_name_cache_t));
}

void cbm_name_cache_drop(cbm_name_cache_t *cache) {
    if (cache) {
        cbm_refs_close(cache->refs);
        cbm_name_index_close(cache->index);
        cbm_name_project_free(&cache->project);
        *cache = (cbm_name_cache_t){0};
    }
}

static void close_in_background(void *refs) {
    cbm_refs_close(refs);
    cbm_mem_collect();
}

/* Millions of pieces: that takes a second or two. */
static void close_refs_later(cbm_name_cache_t *cache) {
    cbm_refs_t *refs = cache->refs;
    cache->refs = NULL;
    if (refs && !cbm_pool_start(close_in_background, refs)) {
        close_in_background(refs);
    }
}

void cbm_name_cache_outdated(cbm_name_cache_t *cache, const char *project) {
    if (cache && same_path(cache->project.name, project)) {
        close_refs_later(cache);
        cbm_name_cache_drop(cache);
    }
}

void cbm_name_cache_free(cbm_name_cache_t *cache) {
    cbm_name_cache_drop(cache);
    free(cache);
}

void cbm_name_cache_renew(cbm_name_cache_t *cache) {
    if (cache) {
        cache->checked = false;
    }
}

static const cbm_name_index_t *open_index(cbm_name_cache_t *cache, const char *project) {
    char path[CBM_SZ_4K];
    if (cache && cache->checked && cache->index && same_path(cache->project.name, project)) {
        return cache->index;
    }
    if (!cache || !cbm_name_project_index_path(project, path, sizeof(path))) {
        return NULL;
    }
    uint64_t version = cbm_name_index_version(path), project_version = cbm_name_project_version(project);
    bool other = !cache->index || !same_path(cache->project.name, project) || cache->version != version;
    if (other) {
        close_refs_later(cache);
        cbm_name_cache_drop(cache);
    }
    cache->checked = true;
    if (!version || (!other && cache->project_version == project_version)) {
        return cache->index;
    }
    cbm_name_project_free(&cache->project);
    if (!cbm_name_project_load(project, &cache->project)) {
        cbm_name_cache_drop(cache);
        return NULL;
    }
    cache->project_version = project_version;
    if (other) {
        cache->index = cbm_name_index_open(path);
        cache->version = version;
    }
    if (cache->index && !same_path(cbm_name_index_root(cache->index), cache->project.root)) {
        cbm_log_warn("names.foreign_index", "project", project, "root", cbm_name_index_root(cache->index));
        cbm_name_cache_drop(cache);
    }
    return cache->index;
}

const cbm_name_index_t *cbm_name_cache_index(cbm_name_cache_t *cache, const char *project) {
    return open_index(cache, project);
}

const cbm_name_project_t *cbm_name_cache_project(const cbm_name_cache_t *cache) {
    return cache && cache->index ? &cache->project : NULL;
}

uint64_t cbm_name_cache_version(const cbm_name_cache_t *cache) {
    return cache && cache->index ? cache->version : 0;
}

cbm_refs_t *cbm_name_cache_refs(cbm_name_cache_t *cache, const char *project, const char **why) {
    char path[CBM_SZ_4K];
    *why = "there is no index, or it is one of another folder";
    if (!open_index(cache, project) || !cbm_name_project_index_path(project, path, sizeof(path))) {
        return NULL;
    }
    if (!cache->refs) {
        cbm_name_index_pin(cache->index);
        cache->refs = cbm_refs_open(path, 0, why);
        cbm_name_index_pin(NULL);
    }
    return cache->refs;
}

void cbm_name_cache_close_refs(cbm_name_cache_t *cache) {
    cbm_refs_close(cache->refs);
    cache->refs = NULL;
}

void cbm_name_cache_trim(cbm_name_cache_t *cache) {
    static const size_t MOST = (size_t)2 << 30; /* what is known about classes only grows */
    PROCESS_MEMORY_COUNTERS memory = {0};
    if (cache && cache->refs && GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)) &&
        memory.PagefileUsage > MOST + cbm_name_index_memory()) {
        close_refs_later(cache);
    }
}

static bool contains_path(const char *root, const char *path) {
    size_t len = strlen(root);
    return cbm_strncasecmp(root, path, len) == 0 && (path[len] == '/' || path[len] == '\0');
}

char *cbm_names_default_project(const char *directory) {
    size_t count = 0;
    char **names = cbm_name_project_list(&count);
    char here[CBM_SZ_4K] = "";
    if (!cbm_canonical_path(directory && directory[0] ? directory : ".", here, sizeof(here))) {
        here[0] = '\0';
    }
    cbm_normalize_path_sep(here);
    char *best = count == 1 ? _strdup(names[0]) : NULL;
    size_t best_len = 0;
    for (size_t i = 0; count > 1 && i < count; i++) {
        cbm_name_project_t p;
        if (cbm_name_project_load(names[i], &p)) {
            if (contains_path(p.root, here) && strlen(p.root) > best_len) {
                best_len = strlen(p.root);
                free(best);
                best = _strdup(p.name);
            }
            cbm_name_project_free(&p);
        }
    }
    for (size_t i = 0; i < count; i++) {
        free(names[i]);
    }
    free(names);
    return best;
}

/* ---- find_symbol ---- */

typedef struct {
    const char *name;
    uint32_t kinds;
} kind_group_t;

#define KIND(name) (1u << CBM_SYM_##name)

/* From a single file a scanner cannot always tell a function of a namespace from a method, so what is easily taken for
 * each other is searched together. */
static const kind_group_t KIND_GROUPS[] = {
    {"class", KIND(CLASS) | KIND(STRUCT)},
    {"struct", KIND(CLASS) | KIND(STRUCT)},
    {"union", KIND(UNION)},
    {"interface", KIND(INTERFACE)},
    {"enum", KIND(ENUM)},
    {"enum_member", KIND(ENUM_MEMBER)},
    {"alias", KIND(ALIAS)},
    {"typedef", KIND(ALIAS)},
    {"delegate", KIND(DELEGATE)},
    {"type", KIND(CLASS) | KIND(STRUCT) | KIND(UNION) | KIND(INTERFACE) | KIND(ENUM) | KIND(ALIAS) | KIND(DELEGATE)},
    {"function", KIND(FUNCTION) | KIND(METHOD)},
    {"method", KIND(FUNCTION) | KIND(METHOD)},
    {"field", KIND(FIELD) | KIND(PROPERTY) | KIND(VARIABLE)},
    {"property", KIND(FIELD) | KIND(PROPERTY) | KIND(VARIABLE)},
    {"variable", KIND(FIELD) | KIND(PROPERTY) | KIND(VARIABLE)},
    {"macro", KIND(MACRO)},
    {"namespace", KIND(NAMESPACE)},
    {"test", KIND(TEST)},
};

static bool parse_kinds(const char *text, uint32_t *kinds) {
    *kinds = 0;
    while (text && *text) {
        size_t skip = strspn(text, ", |");
        size_t len = strcspn(text += skip, ", |");
        bool known = len == 0;
        for (size_t i = 0; len && i < sizeof(KIND_GROUPS) / sizeof(KIND_GROUPS[0]); i++) {
            if (strlen(KIND_GROUPS[i].name) == len && cbm_strncasecmp(KIND_GROUPS[i].name, text, len) == 0) {
                *kinds |= KIND_GROUPS[i].kinds;
                known = true;
            }
        }
        if (!known) {
            return false;
        }
        text += len;
    }
    return true;
}

static void add_flag(char *text, size_t cap, const char *flag) {
    size_t used = strlen(text);
    snprintf(text + used, cap - used, "%s%s", used ? " " : "", flag);
}

bool cbm_names_parse_kinds(const char *text, uint32_t *kinds, char **error) {
    bool known = parse_kinds(text, kinds);
    if (!known) {
        *error = format_text("unknown kind '%s'; use type, class, struct, union, interface, enum, enum_member, alias, "
                             "delegate, function, method, field, variable, macro, namespace or test",
                             text);
    }
    return known;
}

void cbm_names_describe_flags(uint8_t kind, uint16_t flags, char *text, size_t cap) {
    text[0] = '\0';
    bool callable = kind == CBM_SYM_FUNCTION || kind == CBM_SYM_METHOD;
    if (flags & CBM_SYMF_FORWARD) {
        add_flag(text, cap, "forward");
    }
    if (callable && !(flags & CBM_SYMF_DEFINITION)) {
        add_flag(text, cap, "declaration");
    }
    if (flags & CBM_SYMF_DEPRECATED) {
        add_flag(text, cap, "deprecated");
    }
    if (flags & CBM_SYMF_NON_PUBLIC) {
        add_flag(text, cap, "non-public");
    }
    if (flags & CBM_SYMF_VIRTUAL) {
        add_flag(text, cap, "virtual");
    }
    if (flags & CBM_SYMF_REFLECTED) {
        add_flag(text, cap, "reflected");
    }
}

static void add_hits(yyjson_mut_doc *doc, yyjson_mut_val *root, const cbm_name_result_t *result) {
    char flags[128];
    bool any_flags = false;
    for (int i = 0; i < result->count && !any_flags; i++) {
        cbm_names_describe_flags(result->hits[i].kind, result->hits[i].flags, flags, sizeof(flags));
        any_flags = flags[0] != '\0';
    }
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(doc, root, "symbols");
    for (int i = 0; i < result->count; i++) {
        const cbm_name_hit_t *hit = &result->hits[i];
        yyjson_mut_val *row = yyjson_mut_arr_add_obj(doc, rows);
        char *at = format_text("%s:%u", hit->path, hit->line);
        yyjson_mut_obj_add_strcpy(doc, row, "name", hit->name);
        yyjson_mut_obj_add_str(doc, row, "kind", cbm_sym_kind_name((cbm_sym_kind_t)hit->kind));
        yyjson_mut_obj_add_strcpy(doc, row, "scope", hit->scope);
        yyjson_mut_obj_add_strcpy(doc, row, "at", at ? at : "");
        if (any_flags) {
            cbm_names_describe_flags(hit->kind, hit->flags, flags, sizeof(flags));
            yyjson_mut_obj_add_strcpy(doc, row, "flags", flags);
        }
        free(at);
    }
}

static const char *nothing_found_hint(const cbm_name_project_t *project, const char *text, bool filtered) {
    if (filtered) {
        return "Nothing matches with these filters; try without kind, path and lang.";
    }
    if (text && strstr(text, "::")) {
        return "Nothing in that scope; try the name alone. Names from a list in an included file have no scope.";
    }
    if (project->unused_plugin_files || project->unused_third_party_files) {
        return "Not in the indexed files. Unused plugins and third-party code are left out: index_repository with "
               "third_party=all and uproject=none includes them. A name may also be glued together by macros: grep.";
    }
    return "Not in the indexed files. Try a shorter fragment; a name may also be glued together by macros: grep.";
}

static char *answer(const cbm_name_project_t *project, const cbm_name_query_t *query, const cbm_name_result_t *result,
                    const char *notice) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "project", project->name);
    yyjson_mut_obj_add_str(doc, root, "root", project->root);
    add_text(doc, root, "outdated", notice);
    yyjson_mut_obj_add_uint(doc, root, "total", result->total);
    yyjson_mut_obj_add_int(doc, root, "shown", result->count);
    if (result->count) {
        add_hits(doc, root, result);
    } else {
        yyjson_mut_obj_add_str(
            doc, root, "hint",
            nothing_found_hint(project, query->text, query->kinds || query->path_prefix || query->lang));
    }
    char *json = cbm_mcp_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    return json;
}

static char *search(cbm_name_cache_t *cache, const char *project, cbm_name_query_t *query, const char *notice,
                    char **error) {
    const cbm_name_index_t *index = open_index(cache, project);
    cbm_name_result_t result;
    if (!index) {
        *error = format_text("Project '%s' has no name index. Run index_repository on it; mode=symbols takes seconds.",
                             project);
        return NULL;
    }
    bool done = cbm_name_index_search(index, query, &result);
    if (done && !result.total && !query->include_forward) {
        cbm_name_result_free(&result); /* a type whose definition a macro hides may still be declared somewhere */
        query->include_forward = true;
        done = cbm_name_index_search(index, query, &result);
    }
    char *json = done ? answer(&cache->project, query, &result, notice) : NULL;
    if (done) {
        cbm_name_result_free(&result);
    }
    if (!json) {
        *error = _strdup("out of memory");
    }
    return json;
}

char *cbm_names_find(cbm_name_cache_t *cache, const char *project, const char *args, const char *notice, char **error) {
    enum { DEFAULT_LIMIT = 20, MAX_LIMIT = 200 };
    *error = NULL;
    char *name = cbm_mcp_get_string_arg(args, "name");
    char *kind = cbm_mcp_get_string_arg(args, "kind");
    char *path = cbm_mcp_get_string_arg(args, "path");
    char *lang = cbm_mcp_get_string_arg(args, "lang");
    int limit = cbm_mcp_get_int_arg(args, "limit", DEFAULT_LIMIT);
    uint32_t kinds = 0;
    char *json = NULL;
    if (!name || !name[strspn(name, " \t")]) {
        *error = _strdup("name is required: a fragment of the symbol's name");
    } else if (cbm_names_parse_kinds(kind, &kinds, error)) {
        bool cpp = lang && (cbm_strcasecmp(lang, "cpp") == 0 || cbm_strcasecmp(lang, "c") == 0);
        cbm_name_query_t query = {.text = name,
                                  .kinds = kinds,
                                  .path_prefix = path && path[0] ? path : NULL,
                                  .lang = cpp               ? "c++"
                                          : lang && lang[0] ? lang
                                                            : NULL,
                                  .third_party_last = true,
                                  .limit = limit < 1           ? 1
                                           : limit > MAX_LIMIT ? MAX_LIMIT
                                                               : limit};
        json = search(cache, project, &query, notice, error);
    }
    free(name);
    free(kind);
    free(path);
    free(lang);
    return json;
}

/* ---- the outline of a file ---- */

static bool has_label(const char *kind, const char *const *labels, int count) {
    for (int i = 0; i < count; i++) {
        if (cbm_strcasecmp(kind, labels[i]) == 0) {
            return true;
        }
    }
    return count == 0;
}

bool cbm_names_outline(cbm_name_cache_t *cache, const char *project, const char *path, const char *const *labels,
                       int label_count, int limit, int offset, cbm_file_outline_row_t **rows, int *count, int *total) {
    const cbm_name_index_t *index = open_index(cache, project);
    cbm_name_result_t result;
    if (!index || !cbm_name_index_file_symbols(index, path, &result)) {
        return false;
    }
    cbm_file_outline_row_t *found = result.count ? calloc((size_t)limit, sizeof(*found)) : NULL;
    int used = 0, seen = 0;
    for (int i = 0; found && i < result.count; i++) {
        const cbm_name_hit_t *hit = &result.hits[i];
        const char *kind = cbm_sym_kind_name((cbm_sym_kind_t)hit->kind);
        if ((hit->flags & CBM_SYMF_FORWARD) || !has_label(kind, labels, label_count)) {
            continue;
        }
        if (seen++ < offset || used == limit) {
            continue;
        }
        const char *separator = hit->scope[0] ? "::" : "";
        found[used++] =
            (cbm_file_outline_row_t){.name = _strdup(hit->name),
                                     .label = _strdup(kind),
                                     .qualified_name = format_text("%s%s%s", hit->scope, separator, hit->name),
                                     .start_line = (int)hit->line,
                                     .end_line = (int)hit->end_line};
    }
    cbm_name_result_free(&result);
    if (!seen) {
        free(found);
        return false;
    }
    *rows = found;
    *count = used;
    *total = seen;
    return true;
}
