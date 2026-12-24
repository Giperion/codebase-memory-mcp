/* The index of a project in one memory-mapped file: every symbol, searched here by a fragment of the name, and the
 * tokens of every source, from which refs/refs.h answers who uses a symbol. Built before and independently of the call
 * graph. */
#ifndef CBM_NAME_INDEX_H
#define CBM_NAME_INDEX_H

#include "discover/file_list.h"
#include "lang/lang.h"

typedef struct cbm_name_builder cbm_name_builder_t;
typedef struct cbm_name_index cbm_name_index_t;

/* ---- building: shards are filled by different threads at the same time ---- */
cbm_name_builder_t *cbm_name_builder_new(int shards, const char *root);
/* Copies what it needs; the sinks can be reset afterwards. `tokens` belongs to the same symbols; NULL if the language
 * has no references. */
bool cbm_name_builder_add(cbm_name_builder_t *b, int shard, const cbm_listed_file_t *file,
                          const cbm_lang_module_t *lang, const cbm_symbol_t *symbols, uint32_t count,
                          const cbm_token_sink_t *tokens);
/* Takes over a file from the previous index without scanning it again; its marks (project, plugin, third party) are the
 * new ones. The previous index must be the same for all files, and stay open until the builder is freed. */
bool cbm_name_builder_reuse(cbm_name_builder_t *b, int shard, const cbm_name_index_t *old,
                            const cbm_listed_file_t *file);
/* The folder of the game project, relative to the root: all files below it get CBM_FILEF_PROJECT. NULL = none. */
bool cbm_name_builder_set_project(cbm_name_builder_t *b, const char *folder);
/* True if the new index would say the same as the old one. */
bool cbm_name_builder_is_same(const cbm_name_builder_t *b, const cbm_name_index_t *old);
/* Writes a temporary file next to `path` and renames it over `path`; readers of the old file are not disturbed. */
bool cbm_name_builder_finish(cbm_name_builder_t *b, const char *path);
/* Writes nothing: from now on cbm_name_index_open(path) in this process gives the new version, until
 * cbm_name_index_forget(). `file`: cbm_name_index_file_version() before the builder got its first file; if it is
 * another one later, somebody has replaced the file. `changed`: see cbm_name_index_changed(). */
bool cbm_name_builder_finish_in_memory(cbm_name_builder_t *b, const char *path, uint64_t file, uint64_t changed);
void cbm_name_builder_free(cbm_name_builder_t *b);
/* An index can be read as soon as it is finished; it gets to the disk in the background. Waits for that. Happens by
 * itself when the program ends. */
void cbm_name_index_settle(void);

/* ---- reading ---- */
cbm_name_index_t *cbm_name_index_open(const char *path); /* NULL if missing, damaged or of another version */
/* The next cbm_name_index_open() of this thread opens this one once more, whatever stands at the path by now. For what
 * has to fit together: the references are opened by their path, too. NULL = no longer. */
void cbm_name_index_pin(const cbm_name_index_t *ix);
/* Reads the whole file and compares its checksum. Opening does not, for the sake of the searches, which can live with
 * damage; so check an index before its data goes on into a new one or is used for references. */
bool cbm_name_index_verify(const cbm_name_index_t *ix);
void cbm_name_index_close(cbm_name_index_t *ix);
/* Deletes the file even while other processes have it open; they keep what they see. True if there is none. */
bool cbm_name_index_delete(const char *path);
/* Other numbers mean another version. The first is that of what cbm_name_index_open() would give, the second that of
 * the file; 0 if there is none. */
uint64_t cbm_name_index_version(const char *path);
uint64_t cbm_name_index_file_version(const char *path);
/* How many bytes of sources differ from what the file has seen, at most; 0 if this is the file itself. */
uint64_t cbm_name_index_changed(const cbm_name_index_t *ix);
void cbm_name_index_forget(const char *path);                /* the version in memory: the file counts again */
uint64_t cbm_name_index_memory(void);                        /* bytes that all versions in memory take */
const char *cbm_name_index_root(const cbm_name_index_t *ix); /* the folder that was indexed */
size_t cbm_name_index_symbol_count(const cbm_name_index_t *ix);
size_t cbm_name_index_file_count(const cbm_name_index_t *ix);
/* True if the index has the file with the same size and times. */
bool cbm_name_index_file_current(const cbm_name_index_t *ix, const cbm_listed_file_t *file);

typedef struct {
    const char *text;        /* fragment: "TaskGr", "gtwrld", "FTaskGraph::Wait", "array" */
    uint32_t kinds;          /* bit mask 1u << cbm_sym_kind_t, 0 = all */
    const char *path_prefix; /* or NULL */
    const char *lang;        /* or NULL */
    bool third_party_last;   /* rank third-party files below everything else of the same quality */
    bool include_forward;    /* also forward declarations of types */
    int limit;
    /* For the lists of an editor. `filters`: "-slate" leaves out what has it in the name or scope, ".tick" and "tick."
     * have to stand at the start and at the end. `no_abbreviations`: only names that have the text as it is typed.
     * `origins`: cbm_origin_t of the files, 0 = all. */
    bool filters, no_abbreviations;
    uint32_t origins;
} cbm_name_query_t;

typedef struct {
    const char *name, *scope, *path, *lang; /* valid until the result is freed */
    uint32_t line, end_line;
    uint16_t flags;
    uint8_t kind;
    float score;
} cbm_name_hit_t;

typedef struct {
    cbm_name_hit_t *hits;
    int count;
    uint64_t total; /* symbols that match at all */
    void *memory;
} cbm_name_result_t;

/* Every place where a name is written in code, whatever it means there; not in texts, comments and #include lines. */
typedef struct {
    const char *path; /* belongs to the index */
    uint32_t line;
} cbm_name_place_t;
typedef struct {
    uint64_t places, files;  /* all of them */
    cbm_name_place_t *items; /* those from `offset` on, by path and line */
    int count;
} cbm_name_places_t;
/* `path_prefix`: only files whose path starts like this, or NULL. False when out of memory. */
bool cbm_name_index_places(const cbm_name_index_t *ix, const char *name, const char *path_prefix, int offset, int limit,
                           cbm_name_places_t *out);
void cbm_name_places_free(cbm_name_places_t *places);

/* All symbols of one file in their order there, forward declarations included. `total` is 0 both for a file without
 * symbols and for one that the index does not have. */
bool cbm_name_index_file_symbols(const cbm_name_index_t *ix, const char *path, cbm_name_result_t *out);

bool cbm_name_index_search(const cbm_name_index_t *ix, const cbm_name_query_t *query, cbm_name_result_t *out);
void cbm_name_result_free(cbm_name_result_t *result);

#endif
