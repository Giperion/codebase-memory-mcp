#include "mcp/mcp_update.h"

#include "foundation/compat.h"
#include "foundation/compat_thread.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/win_utf8.h"
#include "mcp/folder_watch.h"
#include "mcp/mcp_internal.h"
#include "names/name_index.h"
#include "names/name_project.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <windows.h>

enum { MAX_WATCHED = 4, RECHECK_MS = 5000 };

typedef struct {
    char *project, *root;
    cbm_folder_watch_t *watch; /* NULL: Windows cannot watch this folder */
    unsigned pending;          /* CBM_CHANGED_*: not yet in the index */
    ULONGLONG checked, asked;  /* GetTickCount64(); 0 = never */
    char *problem;             /* of the last update; NULL if it went well */
    char *told;                /* what cbm_index_update() returned */
    char good_at[CBM_SZ_32];   /* when the last update that went well started; "" if there was none */
    /* What the last update left behind. Other numbers now: another process was here, perhaps with other options. */
    uint64_t file, description;
    char **unread; /* files and folders that could not be read, see cbm_name_project_t */
    size_t unread_count;
    /* the update that cbm_index_update_begin() started */
    cbm_thread_t thread;
    bool running;
    ULONGLONG begun;
    char *result;
    char started[CBM_SZ_32];
    atomic_int done, stop;
} watched_t;

struct cbm_index_updates {
    watched_t items[MAX_WATCHED];
};

cbm_index_updates_t *cbm_index_updates_new(void) {
    return calloc(1, sizeof(cbm_index_updates_t));
}

/* ---- one project ---- */

static void free_unread(watched_t *w) {
    for (size_t i = 0; i < w->unread_count; i++) {
        free(w->unread[i]);
    }
    free(w->unread);
    w->unread = NULL;
    w->unread_count = 0;
}

static uint64_t file_version(const watched_t *w) {
    char path[CBM_SZ_4K];
    return cbm_name_project_index_path(w->project, path, sizeof(path)) ? cbm_name_index_file_version(path) : 0;
}

/* What the disk has: if it is something else later, somebody was there. */
static void note_files(watched_t *w) {
    w->file = file_version(w);
    w->description = cbm_name_project_file_version(w->project);
}

/* After an update: what could not be read. */
static void note_unread(watched_t *w) {
    cbm_name_project_t known;
    free_unread(w);
    if (cbm_name_project_load(w->project, &known)) {
        w->unread = known.unread;
        w->unread_count = known.unread_count;
        known.unread = NULL;
        known.unread_count = 0;
        cbm_name_project_free(&known);
    }
}

/* Can one of them be read by now, or is it gone? */
static bool is_readable_again(const watched_t *w) {
    enum { SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE };
    bool again = false;
    for (size_t i = 0; i < w->unread_count && !again; i++) {
        char path[CBM_SZ_8K];
        snprintf(path, sizeof(path), "%s/%s", w->root, w->unread[i]);
        size_t len = strlen(path);
        bool folder = path[len - 1] == '/';
        path[len - folder] = '\0';
        wchar_t *wide = cbm_path_to_wide(path);
        HANDLE file = CreateFileW(wide ? wide : L"", folder ? FILE_LIST_DIRECTORY : GENERIC_READ, SHARE_ALL, NULL,
                                  OPEN_EXISTING, folder ? FILE_FLAG_BACKUP_SEMANTICS : 0, NULL);
        again = file != INVALID_HANDLE_VALUE || GetLastError() == ERROR_FILE_NOT_FOUND ||
                GetLastError() == ERROR_PATH_NOT_FOUND;
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
        }
        free(wide);
    }
    return again;
}

static void format_now(char *text, size_t cap) {
    time_t now = time(NULL);
    struct tm parts;
    text[0] = '\0';
    if (cbm_gmtime_r(&now, &parts)) {
        (void)strftime(text, cap, "%Y-%m-%dT%H:%M:%SZ", &parts);
    }
}

/* Whoever writes the index waits for others who do, and lists the files after that: so an index that another process
 * publishes after ours is newer. An update in memory waits for nobody, and what comes to the disk while it runs may be
 * older or newer: then the next question compares again. */
static void run_update(watched_t *w, const atomic_int *cancelled, struct cbm_name_cache *cache) {
    bool written = false;
    format_now(w->started, sizeof(w->started));
    note_files(w);
    w->result = cbm_mcp_run_names_stage(w->project, cancelled, cache, &written);
    if (written) {
        char path[CBM_SZ_4K];
        if (!cbm_mcp_result_is_error(w->result) && cbm_name_project_index_path(w->project, path, sizeof(path))) {
            cbm_name_index_forget(path); /* another process wrote the file: ours in memory is older */
        }
        note_files(w);
    }
}

static void take_result(watched_t *w) {
    char *result = w->result;
    w->result = NULL;
    free(w->problem);
    w->problem = NULL;
    w->checked = GetTickCount64();
    if (cbm_mcp_result_is_error(result)) {
        w->problem = cbm_mcp_result_text(result);
        w->pending |= CBM_CHANGED_SYMBOLS;
        cbm_log_warn("names.update_failed", "project", w->project, "reason", w->problem ? w->problem : "");
    } else {
        snprintf(w->good_at, sizeof(w->good_at), "%s", w->started);
    }
    note_unread(w);
    free(result);
}

/* Waits for the update in the background, which ends early if `cancelled` is set. */
static void join(watched_t *w, const atomic_int *cancelled) {
    enum { LOOK_MS = 2 };
    if (w->running) {
        while (!atomic_load(&w->done)) {
            if (cancelled && atomic_load(cancelled)) {
                atomic_store(&w->stop, 1);
            }
            Sleep(LOOK_MS);
        }
        (void)cbm_thread_join(&w->thread);
        w->running = false;
        take_result(w);
    }
}

static void clear(watched_t *w) {
    atomic_store(&w->stop, 1);
    join(w, NULL);
    char path[CBM_SZ_4K];
    if (w->project && cbm_name_project_index_path(w->project, path, sizeof(path))) {
        cbm_name_index_forget(path); /* a gigabyte for a project that nobody asks for */
    }
    free_unread(w);
    cbm_folder_watch_close(w->watch);
    free(w->project);
    free(w->root);
    free(w->problem);
    free(w->told);
    *w = (watched_t){0};
}

void cbm_index_updates_free(cbm_index_updates_t *u) {
    if (!u) {
        return;
    }
    for (int i = 0; i < MAX_WATCHED; i++) {
        atomic_store(&u->items[i].stop, 1);
    }
    for (int i = 0; i < MAX_WATCHED; i++) {
        clear(&u->items[i]);
    }
    free(u);
}

static watched_t *find(const cbm_index_updates_t *u, const char *project) {
    for (int i = 0; u && project && i < MAX_WATCHED; i++) {
        if (u->items[i].project && _stricmp(u->items[i].project, project) == 0) {
            return (watched_t *)&u->items[i];
        }
    }
    return NULL;
}

/* The project, watched from now on; the one that was not asked for the longest time makes room. NULL if it has no
 * index. */
static watched_t *watch(cbm_index_updates_t *u, const char *project, const char *root) {
    watched_t *w = find(u, project);
    if (w && root && _stricmp(w->root, root) != 0) {
        clear(w);
        w = NULL;
    }
    if (!w && u) {
        cbm_name_project_t known = {0};
        if (!root && !cbm_name_project_load(project, &known)) {
            return NULL;
        }
        w = &u->items[0];
        for (int i = 1; i < MAX_WATCHED; i++) {
            w = u->items[i].asked < w->asked ? &u->items[i] : w;
        }
        clear(w);
        w->project = _strdup(project);
        w->root = _strdup(root ? root : known.root);
        w->watch = w->root ? cbm_folder_watch_open(w->root) : NULL;
        w->pending = CBM_CHANGED_ALL; /* what happened before is not known */
        cbm_name_project_free(&known);
        if (!w->project || !w->root) {
            clear(w);
            return NULL;
        }
    }
    if (w) {
        w->asked = GetTickCount64();
    }
    return w;
}

static void look(watched_t *w) {
    if (w->watch) {
        w->pending |= cbm_folder_watch_poll(w->watch);
        return;
    }
    w->watch = cbm_folder_watch_open(w->root); /* perhaps it was only gone for a while */
    if (w->watch || !cbm_is_dir(w->root) || GetTickCount64() - w->checked > RECHECK_MS) {
        w->pending = CBM_CHANGED_ALL;
    }
}

/* Something that no notification tells: another process, or a file that can be read again. */
static void look_for_others(watched_t *w) {
    if (w->file != file_version(w) || w->description != cbm_name_project_file_version(w->project) ||
        is_readable_again(w)) {
        w->pending |= CBM_CHANGED_SYMBOLS;
    }
}

static void *update_thread(void *item) {
    watched_t *w = item;
    run_update(w, &w->stop, NULL);
    atomic_store(&w->done, 1);
    return NULL;
}

/* ---- public ---- */

static const char *tell_problem(watched_t *w) {
    size_t cap = strlen(w->problem) + 256;
    cbm_name_project_t known;
    bool loaded = !w->good_at[0] && cbm_name_project_load(w->project, &known);
    w->told = malloc(cap);
    if (w->told) {
        snprintf(w->told, cap, "changes since %.40s are missing, the index could not be updated: %s",
                 w->good_at[0]                ? w->good_at
                 : loaded && known.indexed_at ? known.indexed_at
                                              : "the last index",
                 w->problem);
    }
    if (loaded) {
        cbm_name_project_free(&known);
    }
    return w->told ? w->told : "the index could not be updated";
}

static const char *tell_unread(watched_t *w) {
    enum { NAMED = 3 };
    size_t cap = 256;
    for (size_t i = 0; i < w->unread_count && i < NAMED; i++) {
        cap += strlen(w->unread[i]) + 2;
    }
    w->told = malloc(cap);
    if (!w->told) {
        return "files could not be read";
    }
    int used =
        snprintf(w->told, cap,
                 "changes in %zu files or folders are missing, they cannot be read at the moment: ", w->unread_count);
    for (size_t i = 0; i < w->unread_count && i < NAMED; i++) {
        used += snprintf(w->told + used, cap - (size_t)used, "%s%s", i ? ", " : "", w->unread[i]);
    }
    snprintf(w->told + used, cap - (size_t)used, "%s. The next question tries again.",
             w->unread_count > NAMED ? ", ..." : "");
    return w->told;
}

/* Why the index may be behind, or NULL. */
static const char *tell(watched_t *w) {
    free(w->told);
    w->told = NULL;
    return w->problem ? tell_problem(w) : w->unread_count ? tell_unread(w) : NULL;
}

const char *cbm_index_update(cbm_index_updates_t *u, const char *project, const atomic_int *cancelled,
                             struct cbm_name_cache *cache) {
    watched_t *w = watch(u, project, NULL);
    if (!w) {
        return NULL; /* no index: the tool says so itself */
    }
    join(w, cancelled);
    look(w);
    look_for_others(w);
    if (w->pending & CBM_CHANGED_SYMBOLS) {
        w->pending &= ~(unsigned)CBM_CHANGED_SYMBOLS; /* a change from now on counts for the next time */
        run_update(w, cancelled, cache);
        take_result(w);
    }
    if (w->problem && cancelled && atomic_load(cancelled)) { /* nothing is wrong: the next question goes on */
        free(w->problem);
        w->problem = NULL;
    }
    return tell(w);
}

void cbm_index_update_begin(cbm_index_updates_t *u, const char *project) {
    watched_t *w = watch(u, project, NULL);
    if (w && !w->running && (w->pending & CBM_CHANGED_SYMBOLS)) {
        w->pending &= ~(unsigned)CBM_CHANGED_SYMBOLS;
        atomic_store(&w->stop, 0);
        atomic_store(&w->done, 0);
        w->begun = GetTickCount64();
        w->running = cbm_thread_create(&w->thread, 0, update_thread, w) == 0;
        w->pending |= w->running ? 0 : CBM_CHANGED_SYMBOLS;
    }
}

bool cbm_index_update_later(cbm_index_updates_t *u, const char *project, const char **notice, uint64_t *since_ms) {
    watched_t *w = watch(u, project, NULL);
    *notice = NULL;
    if (!w) {
        return false;
    }
    if (w->running && atomic_load(&w->done)) {
        join(w, NULL);
    }
    if (!w->running) { /* else only that thread may look at the changes */
        look(w);
        look_for_others(w);
        if (!w->problem || GetTickCount64() - w->checked > RECHECK_MS) { /* what fails is not tried all the time */
            cbm_index_update_begin(u, project);
        }
        *notice = tell(w);
    }
    *since_ms = w->running ? GetTickCount64() - w->begun : 0;
    return w->running;
}

bool cbm_index_files_changed(cbm_index_updates_t *u, const char *project) {
    watched_t *w = find(u, project);
    if (!w || w->running) {
        return false;
    }
    look(w);
    bool changed = (w->pending & CBM_CHANGED_FILES) != 0;
    w->pending &= ~(unsigned)CBM_CHANGED_FILES;
    return changed;
}

void cbm_index_update_before(cbm_index_updates_t *u, const char *project, const char *root) {
    watched_t *w = watch(u, project, root);
    if (w) {
        join(w, NULL);
        look(w);
        w->pending &= CBM_CHANGED_FILES;
    }
}

void cbm_index_update_after(cbm_index_updates_t *u, const char *project, unsigned missing) {
    watched_t *w = find(u, project);
    if (w) {
        char path[CBM_SZ_4K];
        w->pending |= missing;
        w->checked = GetTickCount64();
        free(w->problem);
        w->problem = NULL;
        if (!missing && cbm_name_project_index_path(project, path, sizeof(path))) {
            cbm_name_index_forget(path); /* the file is newer */
            note_files(w);
            note_unread(w);
        }
    }
}

void cbm_index_update_forget(cbm_index_updates_t *u, const char *project) {
    watched_t *w = find(u, project);
    if (w) {
        clear(w);
    }
}

bool cbm_index_graph_changed(cbm_index_updates_t *u, const char *project) {
    watched_t *w = watch(u, project, NULL);
    if (!w) {
        return false;
    }
    look(w);
    bool changed = (w->pending & CBM_CHANGED_GRAPH) != 0;
    w->pending &= ~(unsigned)CBM_CHANGED_GRAPH;
    return changed;
}

void cbm_index_updates_describe(const cbm_index_updates_t *u, const char *project, yyjson_mut_doc *doc,
                                yyjson_mut_val *root) {
    const watched_t *w = find(u, project);
    yyjson_mut_val *update = yyjson_mut_obj_add_obj(doc, root, "update");
    yyjson_mut_obj_add_str(doc, update, "when", u ? "before every question about C and C++" : "off");
    if (w) {
        yyjson_mut_obj_add_str(doc, update, "changes_seen_by",
                               w->watch ? "Windows notifications" : "listing the files");
        if (w->checked) {
            yyjson_mut_obj_add_uint(doc, update, "last_check_s_ago", (GetTickCount64() - w->checked) / 1000);
        }
        if (w->problem) {
            yyjson_mut_obj_add_strcpy(doc, update, "problem", w->problem);
        }
        char path[CBM_SZ_4K];
        bool known = cbm_name_project_index_path(project, path, sizeof(path));
        if (known && cbm_name_index_version(path) != cbm_name_index_file_version(path)) {
            yyjson_mut_obj_add_str(doc, update, "newest_version", "in the memory of this server");
        }
    }
}
