/*
 * repro_harness.h — Shared helpers for cross-file and store-level bug
 * reproductions. Include AFTER test_framework.h.
 *
 * Single-file extraction bugs do NOT need this — use cbm_extract_file directly
 * (see repro_extraction.c). Use this when the bug only appears once a fixture is
 * indexed through the full production pipeline (CALLS/IMPORTS edges, cross-file
 * resolution, dedup/upsert, etc.).
 */
#ifndef REPRO_HARNESS_H
#define REPRO_HARNESS_H

#include <foundation/compat.h>
#include "test_helpers.h" /* th_rmtree */
#include "cbm.h"
#include <mcp/mcp.h>
#include <store/store.h>
#include <pipeline/pipeline.h> /* cbm_project_name_from_path */

#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

typedef struct {
    char tmpdir[256];
    char cachedir[256];
    char dbpath[512];
    char *project;
    cbm_mcp_server_t *srv;
} RProj;

typedef struct {
    const char *name; /* relative filename, may include '/' for subdirs */
    const char *content;
} RFile;

static inline void rh_to_fwd_slashes(char *p) {
    for (; *p; p++) {
        if (*p == '\\')
            *p = '/';
    }
}

/* Index lp->tmpdir (already populated) via the production index_repository flow
 * and open the resulting graph DB (NULL on failure). */
/* Says why there is no graph store before the first call of the server, or without one. */
static inline void rh_failed(const char *what, const char *path) {
    int code = errno;
    const char *temp = getenv("TEMP");
    printf("  cannot %s: %s: %s (errno %d); TEMP is %s and %s\n", what, path, strerror(code), code,
           temp ? temp : "not set", temp && cbm_file_exists(temp) ? "exists" : "does not exist");
}

static inline cbm_store_t *rh_open_indexed(RProj *lp) {
    lp->project = cbm_project_name_from_path(lp->tmpdir);
    if (!lp->project)
        return NULL;
    if (!lp->cachedir[0]) {
        snprintf(lp->cachedir, sizeof(lp->cachedir), "/tmp/cbm_repro_cache_XXXXXX");
        if (!cbm_mkdtemp(lp->cachedir)) {
            rh_failed("make a directory for the cache", lp->cachedir);
            return NULL;
        }
        rh_to_fwd_slashes(lp->cachedir);
    }
    snprintf(lp->dbpath, sizeof(lp->dbpath), "%s/%s.db", lp->cachedir, lp->project);
    cbm_unlink(lp->dbpath);

    const char *prior_cache_dir = getenv("CBM_CACHE_DIR");
    char *saved_cache_dir = prior_cache_dir ? cbm_strdup(prior_cache_dir) : NULL;
    cbm_setenv("CBM_CACHE_DIR", lp->cachedir, 1);

    cbm_store_t *store = NULL;
    lp->srv = cbm_mcp_server_new(NULL);
    if (!lp->srv) {
        rh_failed("start a server for", lp->dbpath);
    }
    if (lp->srv) {
        char args[700];
        snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", lp->tmpdir);
        char *resp = cbm_mcp_handle_tool(lp->srv, "index_repository", args);
        /* Repro consumers only inspect the graph. Keep this connection query-only
         * so the harness does not mutate the publisher's sealed journal mode. */
        store = cbm_store_open_path_query(lp->dbpath);
        if (!store) { /* the answer is the only thing that knows why */
            printf("  FAIL no graph at %s (%s), index_repository: %.600s\n", lp->dbpath,
                   cbm_file_exists(lp->dbpath) ? "the file exists" : "no file", resp ? resp : "no answer");
        }
        free(resp);
    }

    if (saved_cache_dir) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_dir, 1);
        free(saved_cache_dir);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    return store;
}

static inline void rh_cleanup(RProj *lp, cbm_store_t *store);

/* Write each fixture file into a fresh temp project, index it via the MCP
 * production flow, and open the resulting graph DB. Returns store (NULL on fail). */
static inline cbm_store_t *rh_index_files(RProj *lp, const RFile *files, int nfiles) {
    memset(lp, 0, sizeof(*lp));
    snprintf(lp->tmpdir, sizeof(lp->tmpdir), "/tmp/cbm_repro_XXXXXX");
    if (!cbm_mkdtemp(lp->tmpdir)) {
        rh_failed("make a directory for the files", lp->tmpdir);
        return NULL;
    }
    rh_to_fwd_slashes(lp->tmpdir);
    for (int i = 0; i < nfiles; i++) {
        char path[700];
        snprintf(path, sizeof(path), "%s/%s", lp->tmpdir, files[i].name);
        char *slash = strrchr(path, '/');
        if (slash && slash > path + strlen(lp->tmpdir)) {
            *slash = '\0';
            cbm_mkdir_p(path, 0755);
            *slash = '/';
        }
        FILE *f = cbm_fopen(path, "wb"); /* binary: keep "\n" exact */
        if (!f) {
            rh_failed("write", path);
            rh_cleanup(lp, NULL);
            return NULL;
        }
        fputs(files[i].content, f);
        fclose(f);
    }
    cbm_store_t *store = rh_open_indexed(lp);
    if (!store) {
        rh_cleanup(lp, NULL);
    }
    return store;
}

static inline cbm_store_t *rh_index(RProj *lp, const char *filename, const char *content) {
    RFile f = {filename, content};
    return rh_index_files(lp, &f, 1);
}

static inline void rh_cleanup(RProj *lp, cbm_store_t *store) {
    if (store)
        cbm_store_close(store);
    if (lp->srv) {
        cbm_mcp_server_free(lp->srv);
        lp->srv = NULL;
    }
    free(lp->project);
    lp->project = NULL;
    th_rmtree(lp->tmpdir);
    th_rmtree(lp->cachedir);
    if (lp->dbpath[0]) {
        cbm_unlink(lp->dbpath);
        char wal[600], shm[600];
        snprintf(wal, sizeof(wal), "%s-wal", lp->dbpath);
        cbm_unlink(wal);
        snprintf(shm, sizeof(shm), "%s-shm", lp->dbpath);
        cbm_unlink(shm);
    }
}

/* Count edges of a given type in the project graph. Returns -1 on query error. */
static inline int rh_count_edges(cbm_store_t *store, const char *project, const char *edge) {
    return store ? cbm_store_count_edges_by_type(store, project, edge) : -1;
}

/* Count nodes carrying `label`. Returns -1 on query error. */
static inline int rh_count_label(cbm_store_t *store, const char *project, const char *label) {
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_label(store, project, label, &nodes, &count) != CBM_STORE_OK)
        return -1;
    cbm_store_free_nodes(nodes, count);
    return count;
}

#endif /* REPRO_HARNESS_H */
