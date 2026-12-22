#include "names/name_stage.h"

#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/win_utf8.h"
#include "names/name_index.h"
#include "names/name_source.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_WORKERS = 128, WATCH_MS = 250, FILE_LIMIT_MS = 10000, MAX_WIDE_PATH = 32767 };

typedef enum { IDLE = 0, SCANNING, ABANDONED } worker_state_t;

/* What a thread needs while it scans. A thread that never comes back keeps it, so nothing here belongs to the stage. */
typedef struct {
    atomic_int state; /* worker_state_t */
    _Atomic uint64_t started_ms;
    uint32_t file; /* being scanned */
    char *path;    /* a copy of its path */
    size_t path_cap;
    cbm_source_t source;
    cbm_sym_sink_t sink;
} scan_t;

typedef struct {
    uint64_t size;
    uint32_t file;
} order_t;

typedef struct {
    const cbm_name_stage_opts_t *opts;
    cbm_name_report_t *report;
    cbm_file_list_t list;
    order_t *order; /* the largest first */
    cbm_name_index_t *old;
    cbm_name_builder_t *builder;
    wchar_t *root; /* extended form, with a slash at the end */
    SRWLOCK lock;  /* of the failures */
    size_t failure_cap;
    atomic_uint next;
    atomic_uint scanned, reused;
    atomic_int running;
    atomic_bool out_of_memory;
    HANDLE done; /* set by the last worker */
    scan_t *scans[MAX_WORKERS];
} stage_t;

typedef struct {
    stage_t *stage;
    int shard;
} worker_arg_t;

static void add_failure(stage_t *s, const char *path, const char *reason) {
    cbm_name_report_t *r = s->report;
    AcquireSRWLockExclusive(&s->lock);
    if (r->failure_count == s->failure_cap) {
        size_t cap = s->failure_cap ? s->failure_cap * 2 : 16;
        cbm_name_failure_t *grown = realloc(r->failures, cap * sizeof(*grown));
        if (grown) {
            r->failures = grown;
            s->failure_cap = cap;
        }
    }
    if (r->failure_count < s->failure_cap) {
        r->failures[r->failure_count++] = (cbm_name_failure_t){_strdup(path), reason};
    }
    ReleaseSRWLockExclusive(&s->lock);
    cbm_log_warn("names.file_failed", "path", path, "reason", reason);
}

/* The file stays in the index as the last run saw it; the next run tries again. */
static void keep_old(stage_t *s, int shard, const cbm_listed_file_t *file, const char *reason) {
    add_failure(s, file->path, reason);
    if (s->old) {
        cbm_name_builder_reuse(s->builder, shard, s->old, file->path);
    }
}

static bool set_path(scan_t *scan, const char *path) {
    size_t size = strlen(path) + 1;
    if (size > scan->path_cap) {
        free(scan->path);
        scan->path = malloc(size * 2);
        scan->path_cap = scan->path ? size * 2 : 0;
    }
    if (scan->path) {
        memcpy(scan->path, path, size);
    }
    return scan->path != NULL;
}

/* False if the watchdog gave this thread up in the meantime: then the stage may be gone already. */
static bool scan_file(stage_t *s, int shard, scan_t *scan, const cbm_listed_file_t *file) {
    const cbm_lang_module_t *lang = cbm_source_lang(file->path, &scan->source);
    static const cbm_lang_module_t unknown = {.name = "", .scope_separator = "::"};
    if (!lang) {
        cbm_name_builder_add(s->builder, shard, file, &unknown, NULL, 0); /* so that it counts as seen */
        return true;
    }
    if (!set_path(scan, file->path)) {
        atomic_store(&s->out_of_memory, true);
        return true;
    }
    atomic_store(&scan->started_ms, cbm_now_ms());
    atomic_store(&scan->state, SCANNING);
    bool sound = cbm_source_scan(lang, scan->path, &scan->source, &scan->sink);
    int expected = SCANNING;
    if (!atomic_compare_exchange_strong(&scan->state, &expected, IDLE)) {
        return false;
    }
    if (!sound) {
        keep_old(s, shard, file, "crashed the scanner");
    } else if (scan->sink.failed ||
               !cbm_name_builder_add(s->builder, shard, file, lang, scan->sink.items, scan->sink.count)) {
        atomic_store(&s->out_of_memory, true);
    }
    return true;
}

static bool handle_file(stage_t *s, int shard, scan_t *scan, wchar_t *path, size_t root_len, uint32_t index) {
    const cbm_listed_file_t *file = &s->list.files[index];
    if (s->old && cbm_name_index_file_current(s->old, file->path, file->size, file->mtime) &&
        cbm_name_builder_reuse(s->builder, shard, s->old, file->path)) {
        atomic_fetch_add(&s->reused, 1);
        return true;
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, file->path, -1, path + root_len, MAX_WIDE_PATH - (int)root_len);
    for (int i = 0; i < len; i++) {
        path[root_len + i] = path[root_len + i] == L'/' ? L'\\' : path[root_len + i];
    }
    cbm_source_status_t status = len ? cbm_source_read(&scan->source, path, file->size) : CBM_SOURCE_UNREADABLE;
    if (status != CBM_SOURCE_OK) {
        keep_old(s, shard, file, cbm_source_status_text(status));
        return true;
    }
    atomic_fetch_add(&s->scanned, 1);
    scan->file = index;
    return scan_file(s, shard, scan, file);
}

static void free_scan(scan_t *scan) {
    cbm_source_free(&scan->source);
    cbm_sym_sink_free(&scan->sink);
    free(scan->path);
    free(scan);
}

static bool stop_wanted(const stage_t *s) {
    return atomic_load(&s->out_of_memory) || (s->opts->cancelled && atomic_load(s->opts->cancelled));
}

static void *worker(void *arg) {
    worker_arg_t own = *(worker_arg_t *)arg;
    free(arg);
    stage_t *s = own.stage;
    scan_t *scan = s->scans[own.shard];
    size_t root_len = wcslen(s->root);
    wchar_t *path = malloc((MAX_WIDE_PATH + 1) * sizeof(*path));
    bool ours = true;
    if (path) {
        wmemcpy(path, s->root, root_len);
        while (ours && !stop_wanted(s)) {
            unsigned next = atomic_fetch_add(&s->next, 1);
            if (next >= s->list.count) {
                break;
            }
            ours = handle_file(s, own.shard, scan, path, root_len, s->order[next].file);
        }
    }
    free(path);
    if (!ours) {
        free_scan(scan);
        return NULL;
    }
    if (atomic_fetch_sub(&s->running, 1) == 1) {
        SetEvent(s->done);
    }
    return NULL;
}

static bool start_worker(stage_t *s, int shard) {
    s->scans[shard] = calloc(1, sizeof(*s->scans[shard]));
    worker_arg_t *arg = malloc(sizeof(*arg));
    cbm_thread_t thread;
    if (!s->scans[shard] || !arg) {
        free(arg);
        return false;
    }
    *arg = (worker_arg_t){s, shard};
    atomic_fetch_add(&s->running, 1);
    if (cbm_thread_create(&thread, 0, worker, arg) != 0) {
        atomic_fetch_sub(&s->running, 1);
        free(arg);
        return false;
    }
    cbm_thread_detach(&thread);
    return true;
}

/* A scan that takes too long: report the file, give its thread up and let another one go on with the shard. */
static void replace_stuck_worker(stage_t *s, int shard) {
    scan_t *scan = s->scans[shard];
    const cbm_listed_file_t *file = &s->list.files[scan->file];
    uint64_t base = s->opts->file_limit_ms > 0 ? (uint64_t)s->opts->file_limit_ms : FILE_LIMIT_MS;
    uint64_t limit = base + file->size / 1024; /* at least 1 MB/s even on a loaded machine */
    int expected = SCANNING;
    if (atomic_load(&scan->state) != SCANNING || cbm_now_ms() - atomic_load(&scan->started_ms) < limit ||
        !atomic_compare_exchange_strong(&scan->state, &expected, ABANDONED)) {
        return;
    }
    keep_old(s, shard, file, "the scanner did not end");
    if (!start_worker(s, shard)) {
        atomic_store(&s->out_of_memory, true);
    }
    if (atomic_fetch_sub(&s->running, 1) == 1) {
        SetEvent(s->done);
    }
}

static int worker_count(const stage_t *s) {
    int count = s->opts->threads > 0 ? s->opts->threads : cbm_system_info().total_cores;
    count = count < 1 ? 1 : count > MAX_WORKERS ? MAX_WORKERS : count;
    return s->list.count < (size_t)count ? (int)s->list.count + 1 : count;
}

static bool scan_all(stage_t *s, int workers) {
    /* One reference of this thread, so that `done` cannot be set before all are started. */
    atomic_store(&s->running, 1);
    int started = 0;
    while (started < workers && start_worker(s, started)) {
        started++;
    }
    if (atomic_fetch_sub(&s->running, 1) == 1) {
        SetEvent(s->done);
    }
    while (WaitForSingleObject(s->done, WATCH_MS) == WAIT_TIMEOUT) {
        for (int i = 0; i < started; i++) {
            replace_stuck_worker(s, i);
        }
    }
    for (int i = 0; i < workers; i++) {
        if (s->scans[i]) {
            free_scan(s->scans[i]);
        }
    }
    return started > 0 && !atomic_load(&s->out_of_memory);
}

static int compare_size(const void *left, const void *right) {
    const order_t *a = left, *b = right;
    return a->size != b->size ? (a->size < b->size ? 1 : -1) : (a->file > b->file) - (a->file < b->file);
}

/* The largest first, so that no thread is left alone with a big one at the end. */
static bool sort_by_size(stage_t *s) {
    s->order = malloc((s->list.count + 1) * sizeof(*s->order));
    if (!s->order || s->list.count >= UINT32_MAX) {
        return false;
    }
    for (uint32_t i = 0; i < s->list.count; i++) {
        s->order[i] = (order_t){s->list.files[i].size, i};
        s->report->source_bytes += s->list.files[i].size;
    }
    qsort(s->order, s->list.count, sizeof(*s->order), compare_size);
    return true;
}

static bool list_files(stage_t *s) {
    const char **extensions = cbm_source_extensions();
    cbm_file_list_opts_t opts = {.root = s->opts->root,
                                 .extensions = extensions,
                                 .uproject = s->opts->uproject,
                                 .find_uproject = s->opts->find_uproject,
                                 .third_party = s->opts->third_party};
    bool listed = extensions && cbm_file_list_build(&opts, &s->list);
    free((void *)extensions);
    cbm_name_report_t *r = s->report;
    r->warnings = s->list.warnings ? _strdup(s->list.warnings) : NULL;
    r->uproject = s->list.uproject ? _strdup(s->list.uproject) : NULL;
    r->files = s->list.count;
    r->unused_plugin_files = s->list.unused_plugin_files;
    r->unused_third_party_files = s->list.unused_third_party_files;
    return listed;
}

static wchar_t *extended_root(const char *root) {
    size_t size = strlen(root) + 2;
    char *with_slash = malloc(size);
    if (!with_slash) {
        return NULL;
    }
    snprintf(with_slash, size, "%s", root);
    for (char *p = with_slash; *p; p++) {
        *p = *p == '/' ? '\\' : *p;
    }
    size_t len = strlen(with_slash);
    if (len && with_slash[len - 1] != '\\') {
        memcpy(with_slash + len, "\\", 2);
    }
    wchar_t *wide = cbm_utf8_to_wide(with_slash);
    free(with_slash);
    size_t wide_size = wide ? wcslen(wide) + 9 : 0;
    wchar_t *full = wide ? malloc(wide_size * sizeof(*full)) : NULL;
    if (full) {
        bool unc = wcsncmp(wide, L"\\\\", 2) == 0, drive = wide[0] && wide[1] == L':';
        swprintf_s(full, wide_size, L"%ls%ls", unc ? L"\\\\?\\UNC" : drive ? L"\\\\?\\" : L"", unc ? wide + 1 : wide);
    }
    free(wide);
    return full;
}

static int elapsed(uint64_t *since) {
    uint64_t now = cbm_now_ms();
    int ms = (int)(now - *since);
    *since = now;
    return ms;
}

static const char *run(stage_t *s) {
    const cbm_name_stage_opts_t *opts = s->opts;
    cbm_name_report_t *r = s->report;
    uint64_t clock = cbm_now_ms();
    if (!list_files(s)) {
        return "the files could not be listed";
    }
    r->list_ms = elapsed(&clock);
    char files[32];
    snprintf(files, sizeof(files), "%zu", r->files);
    cbm_log_info("names.listed", "files", files);

    bool same_project = _stricmp(r->uproject ? r->uproject : "", opts->reuse_uproject ? opts->reuse_uproject : "") == 0;
    s->old = opts->reuse && same_project ? cbm_name_index_open(opts->index_path) : NULL;
    int workers = worker_count(s);
    s->root = extended_root(opts->root);
    s->builder = cbm_name_builder_new(workers, opts->root);
    s->done = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!s->root || !s->builder || !s->done || !sort_by_size(s) || !scan_all(s, workers)) {
        return "out of memory";
    }
    r->scanned = atomic_load(&s->scanned);
    r->reused = atomic_load(&s->reused);
    r->scan_ms = elapsed(&clock);
    if (opts->cancelled && atomic_load(opts->cancelled)) {
        r->cancelled = true;
        return "cancelled";
    }
    if (s->old && r->reused == r->files && cbm_name_index_file_count(s->old) == r->files) {
        return NULL; /* nothing was added, changed or removed: the same index would be written */
    }
    if (!cbm_name_builder_finish(s->builder, opts->index_path)) {
        return "the index file could not be written";
    }
    r->write_ms = elapsed(&clock);
    return NULL;
}

static void describe_index(const char *path, cbm_name_report_t *r) {
    cbm_name_index_t *ix = cbm_name_index_open(path);
    r->symbols = cbm_name_index_symbol_count(ix);
    cbm_name_index_close(ix);
    int64_t size = cbm_file_size(path);
    r->index_bytes = size > 0 ? (uint64_t)size : 0;
}

static int compare_failures(const void *left, const void *right) {
    return strcmp(((const cbm_name_failure_t *)left)->path, ((const cbm_name_failure_t *)right)->path);
}

bool cbm_name_stage_run(const cbm_name_stage_opts_t *opts, cbm_name_report_t *report) {
    *report = (cbm_name_report_t){0};
    stage_t *s = calloc(1, sizeof(*s));
    if (!s) {
        report->error = "out of memory";
        return false;
    }
    s->opts = opts;
    s->report = report;
    InitializeSRWLock(&s->lock);
    report->error = run(s);
    cbm_name_builder_free(s->builder);
    cbm_name_index_close(s->old);
    cbm_file_list_free(&s->list);
    free(s->order);
    free(s->root);
    if (s->done) {
        CloseHandle(s->done);
    }
    free(s);
    if (report->failure_count) {
        qsort(report->failures, report->failure_count, sizeof(*report->failures), compare_failures);
    }
    if (!report->error) {
        describe_index(opts->index_path, report);
    }
    return !report->error;
}

void cbm_name_report_free(cbm_name_report_t *report) {
    for (size_t i = 0; i < report->failure_count; i++) {
        free(report->failures[i].path);
    }
    free(report->failures);
    free(report->uproject);
    free(report->warnings);
    *report = (cbm_name_report_t){0};
}
