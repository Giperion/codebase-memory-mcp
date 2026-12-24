/* Fast listing of the source files of a tree: parallel, one directory read per folder. Of the files only descriptors
 * are opened: .cbmignore, .gitignore and, for a .uproject, *.uplugin, *.Target.cs and *.Build.cs.
 *
 * Never listed: generated files and folders (Intermediate, Binaries, Saved, DerivedDataCache, *.generated.h ...), the
 * folders of tools (.git, .vs, node_modules ...), what .cbmignore in the root names. In .cbmignore "!folder/" brings
 * back a folder that would be left out. A .gitignore counts only for folders, and only outside Unreal Engine trees:
 * the one of the engine hides game projects and downloaded third-party sources. Links (symbolic links, junctions) are
 * not followed, but counted. */
#ifndef CBM_FILE_LIST_H
#define CBM_FILE_LIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    CBM_THIRD_PARTY_USED = 0, /* default: with a .uproject only what its plugins and modules use, else all of it */
    CBM_THIRD_PARTY_ALL,
    CBM_THIRD_PARTY_NONE
} cbm_third_party_t;

enum { CBM_FILEF_THIRD_PARTY = 1u << 0, CBM_FILEF_PLUGIN = 1u << 1, CBM_FILEF_PROJECT = 1u << 2 /* game project */ };

/* The one of these that people mean; a bit each, for masks. */
typedef enum {
    CBM_ORIGIN_PROJECT = 1,
    CBM_ORIGIN_ENGINE = 2,
    CBM_ORIGIN_PLUGIN = 4,
    CBM_ORIGIN_THIRD_PARTY = 8
} cbm_origin_t;
static inline cbm_origin_t cbm_origin_of(uint32_t file_flags) {
    return file_flags & CBM_FILEF_PROJECT       ? CBM_ORIGIN_PROJECT
           : file_flags & CBM_FILEF_THIRD_PARTY ? CBM_ORIGIN_THIRD_PARTY
           : file_flags & CBM_FILEF_PLUGIN      ? CBM_ORIGIN_PLUGIN
                                                : CBM_ORIGIN_ENGINE;
}

typedef struct {
    const char *path; /* relative to root, forward slashes, UTF-8 */
    uint64_t size;
    uint64_t mtime;   /* FILETIME */
    uint32_t flags;   /* CBM_FILEF_* */
    uint64_t changed; /* FILETIME of the last change of any kind; also moves when a program sets `mtime` back */
    uint64_t id;      /* for OpenFileById(); 0 = unknown */
    bool early;       /* was passed to on_files() */
} cbm_listed_file_t;

typedef struct {
    const char *root;
    const char *const *extensions; /* wanted extensions with the dot, lower case, NULL-terminated */
    const char *const *own_code;   /* those of them not wanted in third-party folders unless `third_party` is all */
    const char *uproject; /* path of the game project whose plugins count, absolute or relative to root; NULL = none */
    bool find_uproject;   /* without `uproject`: take the only one below root that is no template, sample or tool */
    cbm_third_party_t third_party;
    int threads; /* 0 = automatic */
    /* Called by several threads while the listing runs, once per folder, with files that will be in the list for
     * certain: not those of plugins and third-party code that may turn out to be unused. Their flags lack
     * CBM_FILEF_PROJECT. The paths stay valid as long as the list. */
    void (*on_files)(void *context, const cbm_listed_file_t *files, size_t count);
    void *on_files_context;
} cbm_file_list_opts_t;

typedef struct {
    const char *path;
    const char *reason; /* "generated", "cbmignore" */
} cbm_left_out_file_t;

typedef struct {
    cbm_listed_file_t *files; /* sorted by path */
    size_t count;
    cbm_listed_file_t *modules; /* the *.Build.cs in the same folders, sorted by path */
    size_t module_count;
    size_t skipped_dirs;                 /* generated, ignored, unused plugins, third party */
    const char **skipped_dir_paths;      /* `skipped_dirs` paths relative to root */
    cbm_left_out_file_t *left_out_files; /* wanted by extension, in a folder that was read, but left out */
    size_t left_out_file_count;
    size_t unused_plugin_files;      /* wanted files left out because their plugin is not used */
    size_t unused_third_party_files; /* the same for third party */
    const char *uproject;            /* the project that was used, absolute; NULL if none */
    const char *project_dir; /* its folder, relative to root, "" for root itself; NULL if it is not below root */
    char **enabled_plugins;  /* names; NULL without a .uproject */
    size_t enabled_plugin_count;
    const char **unreadable; /* folders, relative to root, with a slash at the end; "" is root itself */
    size_t unreadable_count;
    size_t links; /* to folders and to wanted files */
    char *warnings; /* text for the user, NULL if none: missing plugins, unreadable folders, links */
    void *memory;
} cbm_file_list_t;

/* False: `warnings` says why, if it is known. The list must be freed in any case. */
bool cbm_file_list_build(const cbm_file_list_opts_t *opts, cbm_file_list_t *out);
void cbm_file_list_free(cbm_file_list_t *list);

#endif
