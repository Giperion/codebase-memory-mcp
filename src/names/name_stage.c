#include "names/name_stage.h"

#include "foundation/compat_fs.h"
#include "foundation/log.h"
#include "foundation/mem.h"
#include "foundation/platform.h"
#include "foundation/win_utf8.h"
#include "names/name_internal.h"
#include "names/name_source.h"
#include "names/pool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* More than 16 threads only queue up in the file system. */
enum { MAX_WORKERS = 128, AUTO_WORKERS = 16, WATCH_MS = 250, FILE_LIMIT_MS = 10000, MAX_WIDE_PATH = 32767 };

/* The low bits of scan_t.state; the rest counts the files of the thread, so a state says which file it belongs to. */
enum { IDLE = 0, SCANNING = 1, ABANDONED = 2, STATE_MASK = 3, NEXT_FILE = 4 };

/* What a thread needs while it scans. A thread that never comes back keeps it, so nothing here belongs to the stage. */
typedef struct {
    _Atomic uint64_t state;
    _Atomic uint64_t started_ms;
    cbm_listed_file_t file; /* being scanned; its path belongs to the stage */
    char *path;             /* a copy of its path */
    size_t path_cap;
    cbm_source_t source;
    cbm_sym_sink_t sink;
    cbm_token_sink_t tokens;
} scan_t;

/* The files to scan. The listing adds them folder by folder, and the rest at its end. */
typedef struct {
    SRWLOCK lock;
    CONDITION_VARIABLE filled;
    cbm_listed_file_t *files;
    size_t count, cap, next;
    bool complete;
} queue_t;

typedef struct {
    const cbm_name_stage_opts_t *opts;
    cbm_name_report_t *report;
    cbm_file_list_t list;
    queue_t queue;
    cbm_name_index_t *old;
    HANDLE old_checked; /* set when the check of its contents is done; NULL if there is none */
    bool old_damaged;
    bool replaced;                                    /* there is a new index */
    uint64_t file_version;                            /* of the file, before anything was read of it */
    uint64_t changed_before, old_bytes, most_changed; /* bytes of sources, for an index in memory */
    _Atomic uint64_t scanned_bytes, reused_bytes;
    atomic_bool too_much;
    cbm_name_builder_t *builder;
    wchar_t *root; /* extended form, with a slash at the end */
    HANDLE volume; /* the open root folder */
    SRWLOCK lock;  /* of the failures */
    size_t failure_cap;
    atomic_uint scanned, reused;
    atomic_int running;
    atomic_bool stop; /* out of memory, or no list */
    HANDLE done;      /* set by the last worker */
    scan_t *scans[MAX_WORKERS];
} stage_t;

typedef struct {
    stage_t *stage;
    int shard;
} worker_arg_t;

/* ---- the queue ---- */

static void add_files(void *context, const cbm_listed_file_t *files, size_t count) {
    stage_t *s = context;
    queue_t *q = &s->queue;
    AcquireSRWLockExclusive(&q->lock);
    if (q->count + count > q->cap) {
        size_t cap = 2 * (q->count + count) + 1024;
        cbm_listed_file_t *grown = realloc(q->files, cap * sizeof(*grown));
        if (grown) {
            q->files = grown;
            q->cap = cap;
        }
    }
    bool room = q->count + count <= q->cap;
    if (room && count) {
        memcpy(q->files + q->count, files, count * sizeof(*files));
        q->count += count;
    }
    ReleaseSRWLockExclusive(&q->lock);
    if (!room) {
        atomic_store(&s->stop, true);
    }
    WakeAllConditionVariable(&q->filled);
}

static void complete_queue(queue_t *q) {
    AcquireSRWLockExclusive(&q->lock);
    q->complete = true;
    ReleaseSRWLockExclusive(&q->lock);
    WakeAllConditionVariable(&q->filled);
}

/* Waits for the next file; false if there will be none. */
static bool next_file(queue_t *q, cbm_listed_file_t *file) {
    AcquireSRWLockExclusive(&q->lock);
    while (q->next == q->count && !q->complete) {
        SleepConditionVariableSRW(&q->filled, &q->lock, INFINITE, 0);
    }
    bool found = q->next < q->count;
    if (found) {
        *file = q->files[q->next++];
    }
    ReleaseSRWLockExclusive(&q->lock);
    return found;
}

/* ---- one file ---- */

static void add_failure(stage_t *s, const char *path, const char *reason, bool unread) {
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
        r->failures[r->failure_count++] = (cbm_name_failure_t){_strdup(path), reason, unread};
    }
    ReleaseSRWLockExclusive(&s->lock);
    cbm_log_warn("names.file_failed", "path", path, "reason", reason);
}

/* The file stays in the index as the last run saw it; the next run tries again. */
static void keep_old(stage_t *s, int shard, const cbm_listed_file_t *file, const char *reason, bool unread) {
    add_failure(s, file->path, reason, unread);
    if (s->old) {
        cbm_name_builder_reuse(s->builder, shard, s->old, file);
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
        cbm_name_builder_add(s->builder, shard, file, &unknown, NULL, 0, NULL); /* so that it counts as seen */
        return true;
    }
    if (!set_path(scan, file->path)) {
        atomic_store(&s->stop, true);
        return true;
    }
    uint64_t scanning = (atomic_load(&scan->state) & ~(uint64_t)STATE_MASK) + NEXT_FILE + SCANNING;
    scan->file = *file;
    atomic_store(&scan->started_ms, cbm_now_ms());
    atomic_store(&scan->state, scanning);
    bool sound = cbm_source_scan_tokens(lang, scan->path, &scan->source, &scan->sink, &scan->tokens);
    if (!atomic_compare_exchange_strong(&scan->state, &scanning, scanning - SCANNING + IDLE)) {
        return false;
    }
    if (!sound) {
        keep_old(s, shard, file, "crashed the scanner", false);
    } else if (scan->sink.failed || scan->tokens.failed ||
               !cbm_name_builder_add(s->builder, shard, file, lang, scan->sink.items, scan->sink.count,
                                     lang->tokenize ? &scan->tokens : NULL)) {
        atomic_store(&s->stop, true);
    }
    return true;
}

/* `path` holds the root folder and has room for the rest. */
static cbm_source_status_t read_file(const stage_t *s, scan_t *scan, wchar_t *path, size_t root_len,
                                     const cbm_listed_file_t *file) {
    if (file->id && s->volume != INVALID_HANDLE_VALUE) {
        cbm_source_status_t status = cbm_source_read_id(&scan->source, s->volume, file->id, file->size);
        if (status != CBM_SOURCE_UNREADABLE) {
            return status;
        }
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, file->path, -1, path + root_len, MAX_WIDE_PATH - (int)root_len);
    for (int i = 0; i < len; i++) {
        path[root_len + i] = path[root_len + i] == L'/' ? L'\\' : path[root_len + i];
    }
    return len ? cbm_source_read(&scan->source, path, file->size) : CBM_SOURCE_UNREADABLE;
}

static bool handle_file(stage_t *s, int shard, scan_t *scan, wchar_t *path, size_t root_len,
                        const cbm_listed_file_t *file) {
    if (s->old && cbm_name_index_file_current(s->old, file) &&
        cbm_name_builder_reuse(s->builder, shard, s->old, file)) {
        atomic_fetch_add(&s->reused, 1);
        atomic_fetch_add(&s->reused_bytes, file->size);
        return true;
    }
    if (s->opts->in_memory && atomic_fetch_add(&s->scanned_bytes, file->size) + file->size > s->most_changed) {
        atomic_store(&s->too_much, true);
        atomic_store(&s->stop, true);
        return true;
    }
    cbm_source_status_t status = read_file(s, scan, path, root_len, file);
    if (status == CBM_SOURCE_NO_TEXT || status == CBM_SOURCE_TOO_LARGE) { /* the old symbols are gone for certain */
        add_failure(s, file->path, cbm_source_status_text(status), false);
        return true;
    }
    if (status != CBM_SOURCE_OK) {
        keep_old(s, shard, file, cbm_source_status_text(status), true);
        return true;
    }
    atomic_fetch_add(&s->scanned, 1);
    return scan_file(s, shard, scan, file);
}

/* ---- the threads ---- */

static void free_scan(scan_t *scan) {
    if (!scan) {
        return;
    }
    cbm_source_free(&scan->source);
    cbm_sym_sink_free(&scan->sink);
    cbm_token_sink_free(&scan->tokens);
    free(scan->path);
    free(scan);
}

static bool stop_wanted(const stage_t *s) {
    return atomic_load(&s->stop) || (s->opts->cancelled && atomic_load(s->opts->cancelled));
}

static void leave(stage_t *s) {
    if (atomic_fetch_sub(&s->running, 1) == 1) {
        SetEvent(s->done);
    }
}

static void worker(void *arg) {
    worker_arg_t own = *(worker_arg_t *)arg;
    free(arg);
    stage_t *s = own.stage;
    scan_t *scan = s->scans[own.shard];
    size_t root_len = wcslen(s->root);
    wchar_t *path = malloc((MAX_WIDE_PATH + 1) * sizeof(*path));
    bool ours = true;
    if (path) {
        wmemcpy(path, s->root, root_len);
        cbm_listed_file_t file;
        while (ours && !stop_wanted(s) && next_file(&s->queue, &file)) {
            ours = handle_file(s, own.shard, scan, path, root_len, &file);
        }
    }
    free(path);
    if (ours) {
        leave(s);
    } else {
        free_scan(scan);
    }
}

static bool start_worker(stage_t *s, int shard) {
    s->scans[shard] = calloc(1, sizeof(*s->scans[shard]));
    worker_arg_t *arg = malloc(sizeof(*arg));
    if (!s->scans[shard] || !arg) {
        free(arg);
        return false;
    }
    *arg = (worker_arg_t){s, shard};
    atomic_fetch_add(&s->running, 1);
    if (!cbm_pool_start(worker, arg)) {
        atomic_fetch_sub(&s->running, 1);
        free(arg);
        return false;
    }
    return true;
}

/* A scan that takes too long: report the file, give its thread up and let another one go on with the shard. What is
 * read of the scan before the exchange counts only if that succeeds: then the thread is still at the same file. */
static void replace_stuck_worker(stage_t *s, int shard) {
    scan_t *scan = s->scans[shard];
    uint64_t state = atomic_load(&scan->state);
    cbm_listed_file_t file = scan->file;
    int wanted = s->opts->file_limit_ms;
    /* At least 1 MB/s even on a loaded machine. */
    uint64_t limit = wanted < 0 ? 0 : (wanted ? (uint64_t)wanted : FILE_LIMIT_MS) + file.size / 1024;
    if ((state & STATE_MASK) != SCANNING || cbm_now_ms() - atomic_load(&scan->started_ms) < limit ||
        !atomic_compare_exchange_strong(&scan->state, &state, state - SCANNING + ABANDONED)) {
        return;
    }
    keep_old(s, shard, &file, "the scanner did not end", false);
    if (!start_worker(s, shard)) {
        atomic_store(&s->stop, true);
    }
    leave(s);
}

static int worker_count(const stage_t *s) {
    int cores = cbm_system_info().total_cores;
    int count = s->opts->threads > 0 ? s->opts->threads : cores < AUTO_WORKERS ? cores : AUTO_WORKERS;
    return count < 1 ? 1 : count > MAX_WORKERS ? MAX_WORKERS : count;
}

static int start_workers(stage_t *s, int workers) {
    int started = 0;
    atomic_store(&s->running, 1); /* this thread, so that `done` cannot be set before all are started */
    while (started < workers && start_worker(s, started)) {
        started++;
    }
    return started;
}

static void wait_for_workers(stage_t *s, int started) {
    leave(s);
    while (WaitForSingleObject(s->done, s->opts->file_limit_ms < 0 ? 1 : WATCH_MS) == WAIT_TIMEOUT) {
        for (int i = 0; i < started; i++) {
            replace_stuck_worker(s, i);
        }
    }
    for (int i = 0; i < MAX_WORKERS; i++) {
        free_scan(s->scans[i]);
    }
}

/* ---- the stage ---- */

static int compare_size(const void *left, const void *right) {
    const cbm_listed_file_t *a = left, *b = right;
    return a->size != b->size ? (a->size < b->size ? 1 : -1) : strcmp(a->path, b->path);
}

/* The files that the listing did not pass on while it ran, the largest first: so no thread is left alone with a big one
 * at the end. */
static bool add_rest(stage_t *s) {
    cbm_listed_file_t *rest = malloc((s->list.count + 1) * sizeof(*rest));
    size_t count = 0;
    for (size_t i = 0; rest && i < s->list.count; i++) {
        s->report->source_bytes += s->list.files[i].size;
        if (!s->list.files[i].early) {
            rest[count++] = s->list.files[i];
        }
    }
    if (count) {
        qsort(rest, count, sizeof(*rest), compare_size);
        add_files(s, rest, count);
    }
    free(rest);
    return rest != NULL;
}

static bool list_files(stage_t *s) {
    /* C++ code calls its own ISPC kernels by name, but not those of a library: they are thousands of compiler tests. */
    static const char *const own_code[] = {".ispc", ".isph", NULL};
    const char **extensions = cbm_source_extensions();
    cbm_file_list_opts_t opts = {.root = s->opts->root,
                                 .extensions = extensions,
                                 .own_code = own_code,
                                 .uproject = s->opts->uproject,
                                 .find_uproject = s->opts->find_uproject,
                                 .third_party = s->opts->third_party,
                                 .on_files = add_files,
                                 .on_files_context = s};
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

static int compare_path(const void *path, const void *file) {
    return strcmp(path, ((const cbm_listed_file_t *)file)->path);
}

/* A folder that cannot be read has not lost its files: they stay in the index as the last run saw them. Runs when the
 * workers are done. */
static bool keep_unreadable_folders(stage_t *s) {
    for (size_t i = 0; i < s->list.unreadable_count; i++) {
        const char *folder = s->list.unreadable[i]; /* ends with a slash */
        uint32_t first = 0, end = 0;
        add_failure(s, folder, "folder cannot be read", true);
        if (s->old && !ni_files_below(s->old, folder, &first, &end)) {
            return false;
        }
        for (uint32_t k = first; k < end; k++) {
            const ni_file_t *known = &s->old->files[k];
            cbm_listed_file_t file = {.path = ni_file_path(s->old, k), .size = known->size, .flags = known->flags};
            if (bsearch(file.path, s->list.files, s->list.count, sizeof(file), compare_path)) {
                continue; /* read before the folder broke off */
            }
            if (!cbm_name_builder_reuse(s->builder, 0, s->old, &file)) {
                return false;
            }
            atomic_fetch_add(&s->reused_bytes, file.size);
            s->report->files++;
        }
    }
    return true;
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

enum { SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE };

/* The check takes as long as the listing, and beside it costs nothing. What is taken from the old index until then only
 * decides which files are not scanned. */
static void check_old(void *context) {
    stage_t *s = context;
    s->old_damaged = !cbm_name_index_verify(s->old);
    SetEvent(s->old_checked);
}

static bool is_old_damaged(stage_t *s) {
    if (s->old_checked) {
        WaitForSingleObject(s->old_checked, INFINITE);
    }
    return s->old_damaged;
}

/* The version in memory, unless somebody has replaced the file since: then most of what is in memory is probably there,
 * too. It is only a store of files that are known already; the sources decide what counts. */
static cbm_name_index_t *open_old(const char *path, uint64_t file) {
    cbm_name_index_t *old = cbm_name_index_open(path);
    if (old && old->memory && ni_memory_file(old->memory) != file) {
        cbm_name_index_close(old);
        old = ni_open_file(path);
    }
    return old;
}

static bool prepare(stage_t *s, int workers, bool reuse) {
    const cbm_name_stage_opts_t *opts = s->opts;
    InitializeSRWLock(&s->lock);
    InitializeSRWLock(&s->queue.lock);
    InitializeConditionVariable(&s->queue.filled);
    s->file_version = cbm_name_index_file_version(opts->index_path);
    s->old = reuse ? open_old(opts->index_path, s->file_version) : NULL;
    if (s->old && _stricmp(s->old->root, opts->root) != 0) { /* somebody has put another one there */
        cbm_name_index_close(s->old);
        s->old = NULL;
    }
    for (size_t i = 0; i < cbm_name_index_file_count(s->old); i++) {
        s->old_bytes += s->old->files[i].size;
    }
    s->changed_before = cbm_name_index_changed(s->old);
    s->most_changed = s->old_bytes / CBM_NAME_MEMORY_PART;
    s->old_checked = s->old ? CreateEventW(NULL, TRUE, FALSE, NULL) : NULL;
    if (s->old_checked && !cbm_pool_start(check_old, s)) {
        check_old(s);
    }
    s->root = extended_root(opts->root);
    s->volume = s->root ? CreateFileW(s->root, FILE_LIST_DIRECTORY, SHARE_ALL, NULL, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS, NULL)
                        : INVALID_HANDLE_VALUE;
    s->builder = cbm_name_builder_new(workers, opts->root);
    s->done = CreateEventW(NULL, TRUE, FALSE, NULL);
    return s->root && s->builder && s->done && (!s->old || s->old_checked);
}

/* How much of the sources the file on disk has not seen, at most: a file that is edited again and again counts every
 * time, and what is gone counts, too. */
static uint64_t changed_bytes(const stage_t *s) {
    uint64_t reused = atomic_load(&s->reused_bytes), gone = s->old_bytes > reused ? s->old_bytes - reused : 0;
    uint64_t scanned = atomic_load(&s->scanned_bytes);
    return s->changed_before + (scanned > gone ? scanned : gone);
}

static const char *run(stage_t *s, bool reuse) {
    const cbm_name_stage_opts_t *opts = s->opts;
    cbm_name_report_t *r = s->report;
    uint64_t clock = cbm_now_ms();
    int workers = worker_count(s);
    if (!prepare(s, workers, reuse)) {
        return "out of memory";
    }
    if (opts->in_memory && !s->old) {
        r->too_much = true;
        return "there is no index to start from";
    }
    int started = start_workers(s, workers);
    bool listed = list_files(s);
    r->list_ms = elapsed(&clock);
    char files[32];
    snprintf(files, sizeof(files), "%zu", r->files);
    cbm_log_info("names.listed", "files", files);
    if (!started || !listed || !add_rest(s)) {
        atomic_store(&s->stop, true);
    }
    complete_queue(&s->queue);
    wait_for_workers(s, started);
    r->scanned = atomic_load(&s->scanned);
    r->reused = atomic_load(&s->reused);
    r->scan_ms = elapsed(&clock);
    if (!listed) {
        return "the files could not be listed";
    }
    if (opts->cancelled && atomic_load(opts->cancelled)) {
        r->cancelled = true;
        return "cancelled";
    }
    if (is_old_damaged(s)) {
        return "the old index is damaged";
    }
    if (atomic_load(&s->too_much)) {
        r->too_much = true;
        return "too much has changed";
    }
    if (atomic_load(&s->stop) || !keep_unreadable_folders(s) ||
        !cbm_name_builder_set_project(s->builder, s->list.project_dir)) {
        return "out of memory";
    }
    bool on_disk = s->old && !s->old->memory;
    if ((opts->in_memory || on_disk) && cbm_name_builder_is_same(s->builder, s->old)) {
        if (on_disk) {
            cbm_name_index_forget(opts->index_path);
        }
        return NULL;
    }
    if (opts->in_memory) {
        uint64_t changed = changed_bytes(s);
        r->too_much = changed > s->most_changed;
        if (r->too_much) {
            return "too much has changed";
        }
        if (opts->on_new) {
            opts->on_new(opts->on_new_context);
        }
        if (!cbm_name_builder_finish_in_memory(s->builder, opts->index_path, s->file_version, changed)) {
            return "out of memory";
        }
    } else if (!cbm_name_builder_finish(s->builder, opts->index_path)) {
        return "the index file could not be written";
    }
    s->replaced = r->replaced = true;
    r->write_ms = elapsed(&clock);
    return NULL;
}

/* Why the index cannot be used, or NULL. */
static const char *describe_index(const char *path, cbm_name_report_t *r) {
    cbm_name_index_t *ix = cbm_name_index_open(path);
    if (!ix) {
        return "the new index cannot be opened";
    }
    r->symbols = cbm_name_index_symbol_count(ix);
    r->index_bytes = ix->head->file_size;
    cbm_name_index_close(ix);
    return NULL;
}

static int compare_failures(const void *left, const void *right) {
    return strcmp(((const cbm_name_failure_t *)left)->path, ((const cbm_name_failure_t *)right)->path);
}

/* `*damaged`: the old index cannot be used, and nothing has been done. */
static const char *run_once(const cbm_name_stage_opts_t *opts, cbm_name_report_t *report, bool reuse, bool *damaged) {
    stage_t *s = calloc(1, sizeof(*s));
    if (!s) {
        return "out of memory";
    }
    s->opts = opts;
    s->report = report;
    const char *error = run(s, reuse);
    *damaged = is_old_damaged(s);
    cbm_name_builder_free(s->builder);
    (s->replaced ? ni_close_later : cbm_name_index_close)(s->old);
    cbm_file_list_free(&s->list);
    free(s->queue.files);
    free(s->root);
    HANDLE const handles[] = {s->done, s->old_checked, s->volume};
    for (int i = 0; i < 3; i++) {
        if (handles[i] && handles[i] != INVALID_HANDLE_VALUE) {
            CloseHandle(handles[i]);
        }
    }
    free(s);
    cbm_mem_collect(); /* gigabytes, and the next run may be far */
    return error;
}

bool cbm_name_stage_run(const cbm_name_stage_opts_t *opts, cbm_name_report_t *report) {
    *report = (cbm_name_report_t){0};
    bool damaged = false;
    report->error = run_once(opts, report, opts->reuse, &damaged);
    if (damaged) {
        cbm_log_warn("names.old_index_damaged", "path", opts->index_path, "action", "scan everything");
        cbm_name_report_free(report);
        report->error = run_once(opts, report, false, &damaged);
    }
    if (report->failure_count) {
        qsort(report->failures, report->failure_count, sizeof(*report->failures), compare_failures);
    }
    if (!report->error) {
        report->error = describe_index(opts->index_path, report);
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
