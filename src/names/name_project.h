/* What is known about a project besides the name index itself: <cache>/<project>.names is the index,
 * <cache>/<project>.names.json this description. It exists as soon as the first stage has run, long before there is a
 * graph database, and keeps the options for the next run. */
#ifndef CBM_NAME_PROJECT_H
#define CBM_NAME_PROJECT_H

#include "discover/file_list.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A file that broke the graph stage. It stays left out until it changes or another program version indexes. */
typedef struct {
    char *path;
    char *phase; /* "crash" or "hang" */
    int64_t mtime;
} cbm_graph_skip_t;

typedef struct {
    char *name;
    char *root;
    char *uproject;      /* the option: a path, "auto" or "none" */
    char *third_party;   /* the option: "used", "all" or "none" */
    char *uproject_used; /* absolute; NULL if none */
    char *indexed_at;
    char *program; /* identifies the program that scanned */
    char *mode;    /* of the last index_repository: "symbols", "full", ... */
    char *warnings;
    int64_t files, symbols;
    int64_t unused_plugin_files, unused_third_party_files;
    char **failed_files; /* "path: reason" */
    size_t failed_file_count;
    char **unread; /* those of them that could not be read, which may be over in a moment: only the paths, folders with
                    * a slash at the end */
    size_t unread_count;
    cbm_graph_skip_t *graph_skips;
    size_t graph_skip_count;
} cbm_name_project_t;

/* The paths; false if the name is no project name or the buffer is too small. */
bool cbm_name_project_index_path(const char *project, char *out, size_t cap);
bool cbm_name_project_info_path(const char *project, char *out, size_t cap);

bool cbm_name_project_load(const char *project, cbm_name_project_t *out);
/* What the file says, whatever is in memory: the options may have been changed by another process. */
bool cbm_name_project_load_file(const char *project, cbm_name_project_t *out);
bool cbm_name_project_save(const cbm_name_project_t *project); /* replaces the file at once */
/* The same, but not if only `indexed_at` is another: a new file makes other servers look for changes. */
bool cbm_name_project_save_changes(const cbm_name_project_t *project);
/* Keeps it with the version of the index that only this process has: as long as there is that, cbm_name_project_load()
 * gives this description. False if there is no such version. */
bool cbm_name_project_save_in_memory(const cbm_name_project_t *project);
/* Other numbers mean that cbm_name_project_load() may give something else; 0 if there is no description. */
uint64_t cbm_name_project_version(const char *project);
uint64_t cbm_name_project_file_version(const char *project); /* the same for cbm_name_project_load_file() */
bool cbm_name_project_exists(const char *project);
/* Deletes both files. False if one is still there afterwards. */
bool cbm_name_project_delete(const char *project);
void cbm_name_project_free(cbm_name_project_t *project);

/* The names of all projects with a name index, sorted. free() each and the array. */
char **cbm_name_project_list(size_t *count);

bool cbm_name_project_add_skip(cbm_name_project_t *project, const char *path, const char *phase, int64_t mtime);

/* Identifies the running program: another build may find other symbols in the same file. */
const char *cbm_name_program_id(void);
bool cbm_third_party_parse(const char *text, cbm_third_party_t *out);

#endif
