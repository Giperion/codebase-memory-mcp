#include "mcp/mcp_update.h"

#include "foundation/compat.h"
#include "foundation/compat_thread.h"
#include "foundation/log.h"
#include "mcp/folder_watch.h"
#include "mcp/mcp_internal.h"
#include "names/name_project.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

enum { MAX_WATCHED = 4, RECHECK_MS = 5000 };

typedef struct {
    char *project, *root;
    cbm_folder_watch_t *watch; /* NULL: Windows cannot watch this folder */
    unsigned pending;          /* CBM_CHANGED_*: not yet in the index */
    ULONGLONG checked, asked;  /* GetTickCount64(); 0 = never */
    char *problem;             /* of the last update; NULL if it went well */
    char *told;                /* what cbm_index_update() returned */
    /* the update that cbm_index_update_begin() started */
    cbm_thread_t thread;
    bool running;
    char *result;
    const atomic_int *stop;
} watched_t;

struct cbm_index_updates {
    watched_t items[MAX_WATCHED];
    atomic_int stop;
};

cbm_index_updates_t *cbm_index_updates_new(void) {
    return calloc(1, sizeof(cbm_index_updates_t));
}

/* ---- one project ---- */

static void take_result(watched_t *w, char *result) {
    free(w->problem);
    w->problem = NULL;
    w->checked = GetTickCount64();
    if (cbm_mcp_result_is_error(result)) {
        w->problem = cbm_mcp_result_text(result);
        w->pending |= CBM_CHANGED_SYMBOLS;
        cbm_log_warn("names.update_failed", "project", w->project, "reason", w->problem ? w->problem : "");
    }
    free(result);
}

static void join(watched_t *w) {
    if (w->running) {
        (void)cbm_thread_join(&w->thread);
        w->running = false;
        take_result(w, w->result);
        w->result = NULL;
    }
}

static void clear(watched_t *w) {
    join(w);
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
    atomic_store(&u->stop, 1);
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
    } else if (GetTickCount64() - w->checked > RECHECK_MS) {
        w->pending = CBM_CHANGED_ALL;
    }
}

static void *update_thread(void *item) {
    watched_t *w = item;
    w->result = cbm_mcp_run_names_stage(w->project, w->stop);
    return NULL;
}

/* ---- public ---- */

const char *cbm_index_update(cbm_index_updates_t *u, const char *project, const atomic_int *cancelled) {
    watched_t *w = watch(u, project, NULL);
    if (!w) {
        return NULL; /* no index: the tool says so itself */
    }
    join(w);
    look(w);
    if (w->pending & CBM_CHANGED_SYMBOLS) {
        w->pending &= ~(unsigned)CBM_CHANGED_SYMBOLS; /* a change from now on counts for the next time */
        take_result(w, cbm_mcp_run_names_stage(project, cancelled));
    }
    if (!w->problem) {
        return NULL;
    }
    size_t cap = strlen(w->problem) + 256;
    cbm_name_project_t known;
    bool loaded = cbm_name_project_load(project, &known);
    free(w->told);
    w->told = malloc(cap);
    if (w->told) {
        snprintf(w->told, cap, "changes since %.40s are missing, the index could not be updated: %s",
                 loaded && known.indexed_at ? known.indexed_at : "the last index", w->problem);
    }
    if (loaded) {
        cbm_name_project_free(&known);
    }
    return w->told ? w->told : "the index could not be updated";
}

void cbm_index_update_begin(cbm_index_updates_t *u, const char *project) {
    watched_t *w = watch(u, project, NULL);
    if (w && !w->running && (w->pending & CBM_CHANGED_SYMBOLS)) {
        w->pending &= ~(unsigned)CBM_CHANGED_SYMBOLS;
        w->stop = &u->stop;
        w->running = cbm_thread_create(&w->thread, 0, update_thread, w) == 0;
        w->pending |= w->running ? 0 : CBM_CHANGED_SYMBOLS;
    }
}

void cbm_index_update_before(cbm_index_updates_t *u, const char *project, const char *root) {
    watched_t *w = watch(u, project, root);
    if (w) {
        join(w);
        look(w);
        w->pending = 0;
    }
}

void cbm_index_update_after(cbm_index_updates_t *u, const char *project, unsigned missing) {
    watched_t *w = find(u, project);
    if (w) {
        w->pending |= missing;
        w->checked = GetTickCount64();
        free(w->problem);
        w->problem = NULL;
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
    }
}
