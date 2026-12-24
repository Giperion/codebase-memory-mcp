/* Layout of the index file and what the parts of src/names share. */
#ifndef CBM_NAME_INTERNAL_H
#define CBM_NAME_INTERNAL_H

#include "names/name_index.h"

#include <stdlib.h>
#include <string.h>

#include "foundation/arena.h"
#include "foundation/win_utf8.h"

#define NI_MAGIC 0x31584449454D414Eull /* "NAMEIDX1" */

enum {
    /* Raise it with every change of the layout, of the name order, of cbm_name_letters() or of what
     * the scanners report: unchanged files are never scanned again. */
    NI_VERSION = 9,
    NI_MAX_NAME = 4096,
    NI_MAX_DEPTH = 200, /* deeper scopes are attached here: only broken code gets there */
    NI_ALIGN = 64,
    NI_NONE = -1
};
#define NI_NO_ID UINT32_MAX
#define NI_SETTLED 1ull

/* One file for the names and for the references: both need the same names, symbols and files, and an answer must not
 * mix two states of the project.
 *
 * Names are sorted by length, then case-insensitively, then by bytes. So a name needs no offset, and an exact name is
 * found by bisection. The symbols of one name are a group, best first, forward declarations last. Behind the names of
 * symbols and scopes come, sorted in the same way, the words: names that only occur in the tokens. No search looks at
 * them.
 *
 * A symbol has two numbers: its place in the group, and its place in the source, called declaration. */
typedef enum {
    NI_ROOT = 0,     /* char[]: the root folder, then the folder of the game project below it; "" if
                        there is none */
    NI_LANGS,        /* ni_lang_t[] */
    NI_LENGTHS,      /* ni_length_t[]: one per length that occurs, plus an end marker */
    NI_WORD_LENGTHS, /* the same for the words, counted from 0 */
    NI_LETTERS,      /* uint64_t[names]: cbm_name_letters() */
    NI_TEXT,         /* the names, back to back */
    NI_WORD_TEXT,
    NI_GROUPS,    /* uint32_t[names + 1]: first symbol */
    NI_VISIBLE,   /* uint32_t[names]: symbols of the group that are no forward declarations */
    NI_KINDS,     /* uint32_t[names]: bit mask of the kinds in the group */
    NI_SCOPES,    /* ni_scope_t[scopes]: parents come first, 0 is the file level */
    NI_SYM_FILE,  /* uint32_t[symbols] */
    NI_SYM_SCOPE, /* uint32_t[symbols] */
    NI_SYM_LINE,  /* uint32_t[symbols] */
    NI_SYM_END,   /* uint32_t[symbols] */
    NI_SYM_META,  /* uint32_t[symbols]: ni_meta_* */
    NI_SYM_ORDER, /* uint16_t[symbols]: ni_order_*, ascending in every group */
    NI_FILES,     /* ni_file_t[files], sorted by path, case-insensitively */
    NI_PATHS,     /* the paths, each with a final zero */
    /* references */
    NI_DECLS,       /* ni_decl_t[symbols]: file by file, in the order of the source */
    NI_BY_SCOPE,    /* uint32_t[symbols]: the declarations of each group, by scope, forward declarations last in each */
    NI_NAME_FILES,  /* uint32_t[names + words + 1]: start in NI_POSTINGS */
    NI_POSTINGS,    /* uint32_t[]: files whose tokens have the name, ascending */
    NI_TOKENS,      /* uint16_t[]: see cbm_token_sink_t; each file ends with a zero */
    NI_LINES,       /* uint8_t[] */
    NI_LOCAL_NAMES, /* uint32_t[]: name or word for each of cbm_token_sink_t.names */
    NI_LINKS,       /* ni_link_t[]: the files that each file includes */
    NI_MODULES,     /* char[]: what the *.Build.cs say, see name_modules.c */
    NI_FORCED,      /* ni_forced_t[]: lists of headers that the build puts in front of a source; the first is empty */
    NI_SECTION_COUNT
} ni_section_t;
#define NI_LAST_CHECKED NI_WORD_LENGTHS /* the sections up to here are checked when the file is opened */

typedef struct {
    uint64_t offset, size;
} ni_span_t;

typedef struct {
    uint64_t magic;
    uint32_t version, sections;
    uint64_t file_size;
    uint64_t checksum; /* over this header without `settled`, and the sections up to NI_LAST_CHECKED */
    uint64_t body;     /* the same for the rest of the file: only checked before the data is copied to a
                          new index, and by the references */
    uint64_t settled;  /* NI_SETTLED: the data is on the disk; else when the system that wrote it was started. If that
                        * was another start, the data may have been lost: see is_whole() */
    uint32_t names, words, scopes, symbols, files, langs, lengths, word_lengths;
    ni_span_t span[NI_SECTION_COUNT];
} ni_header_t;

typedef struct {
    char name[24];
    char separator[8];
} ni_lang_t;

typedef struct {
    uint32_t len, first; /* first name of this length */
    uint64_t text;       /* where its characters start */
} ni_length_t;

typedef struct {
    uint32_t parent, name;
} ni_scope_t;

typedef struct {
    uint64_t size, mtime, changed, path;
    uint64_t tokens, lines, names, links; /* starts in the sections */
    uint32_t flags, lang, first, count;   /* first, count: in NI_DECLS */
    uint32_t token_count, line_count, name_count, link_count;
    uint32_t marks;  /* NI_FILE_* */
    uint32_t forced; /* first of its rows in NI_FORCED */
} ni_file_t;
enum { NI_FILE_TOKENS = 1 /* has tokens, even if none */, NI_FILE_TRUNCATED = 2 };

/* A symbol where it stands. Token numbers count from the start of the file; NI_NO_ID = none. */
typedef struct {
    uint32_t name, file, parent;
    uint32_t shown; /* the scope of NI_SYM_SCOPE, for people */
    uint32_t scope; /* where a program looks for the name: another one for the members of a plain enum */
    uint32_t inner; /* of types and namespaces: the scope of their members; else the same as `scope` */
    uint32_t line, end_line;
    uint32_t name_token, decl_token, body_token, end_token; /* see cbm_token_place_t */
    uint16_t flags;                                         /* CBM_SYMF_* */
    uint8_t kind;                                           /* cbm_sym_kind_t */
    uint8_t marks;                                          /* CBM_PLACE_* */
} ni_decl_t;

typedef struct {
    uint32_t name; /* as written */
    uint32_t file; /* NI_NO_ID = not in the index */
} ni_link_t;

typedef struct {
    uint32_t file; /* NI_NO_ID = the list ends here */
    uint32_t likely;
} ni_forced_t;

/* The part of an index file that does not change with the numbers of names and files: NI_TOKENS and NI_LINES, 40 % of
 * it. A version in memory maps these pages instead of copying them. */
typedef struct {
    HANDLE section;         /* of the file; NULL: nothing can be shared */
    uint64_t offset, size;  /* of the pages in the file */
    uint64_t tokens, lines; /* where both sections start in these pages, in bytes */
    uint64_t token_count, line_count;
} ni_shared_t;

/* One range of addresses: own memory, then pages of the file, then own memory again. */
typedef struct {
    char *base;
    uint64_t front, shared, back; /* bytes, all in whole pages if there is a shared part */
} ni_region_t;
/* `shared` may be NULL. False: no memory, or this Windows cannot do it with a shared part. */
bool ni_region_alloc(ni_region_t *region, uint64_t front, const ni_shared_t *shared, uint64_t back);
bool ni_region_protect(const ni_region_t *region); /* read only from now on */
void ni_region_free(ni_region_t *region);

struct cbm_name_index {
    const ni_header_t *head;
    const char *root;
    const char *project; /* folder below the root, "." for the root itself, "" for none */
    const ni_lang_t *langs;
    const ni_length_t *lengths, *word_lengths;
    const uint64_t *letters;
    const char *text, *word_text;
    const uint32_t *groups, *visible, *kinds;
    const ni_scope_t *scopes;
    const uint32_t *sym_file, *sym_scope, *sym_line, *sym_end, *sym_meta;
    const uint16_t *sym_order;
    const ni_file_t *files;
    const char *paths;
    uint64_t path_bytes;
    const ni_decl_t *decls;
    const uint32_t *by_scope, *name_files, *postings;
    const uint16_t *tokens;
    const uint8_t *lines;
    const uint32_t *local_names;
    const ni_link_t *links;
    const char *modules;
    uint64_t module_bytes;
    const ni_forced_t *forced;
    struct ni_memory *memory; /* where the data is, if not in the file */
    ni_shared_t shared;       /* what a newer version can take from the file */
    long volatile *users;     /* of this data: several of these structures can share it */
};

/* ---- flags, kind and one mark of a symbol ---- */
static inline uint32_t ni_meta(uint32_t flags, uint32_t kind) {
    return (flags & 0xFFFF) | (kind & 31) << 16;
}
static inline uint32_t ni_meta_kind(uint32_t meta) {
    return meta >> 16 & 31;
}
#define NI_META_REPEAT (1u << 31) /* the same name was listed twice already in this scope and file */

/* ---- the part of the ranking that does not depend on the query, see name_rank.h ---- */
typedef enum {
    NI_STEP_DEFINITION = 0,
    NI_STEP_DECLARATION,
    NI_STEP_HIDDEN, /* types nobody else can use, code for other platforms */
    NI_STEP_THIRD_PARTY,
    NI_STEP_THIRD_PARTY_DECLARATION,
    NI_STEP_MIRROR, /* CBM_SYMF_MIRROR */
    NI_STEP_VALUE,  /* constructors, fields, variables, enum members, and namespaces */
    NI_STEP_THIRD_PARTY_VALUE,
    NI_STEP_FORWARD,
    NI_STEP_THIRD_PARTY_FORWARD,
    NI_STEP_COUNT
} ni_step_t;
enum { NI_DETAIL_BITS = 12 };

static inline uint32_t ni_order_step(uint32_t order) {
    return order >> NI_DETAIL_BITS;
}
static inline uint32_t ni_order_detail(uint32_t order) {
    return order & ((1u << NI_DETAIL_BITS) - 1);
}
/* A type that hundreds of files declare forward: UWorld, AActor. */
bool ni_order_is_famous_type(uint32_t order);
/* A member function, or a helper that no header offers. */
bool ni_order_is_minor_function(uint32_t order, uint32_t kind);

/* ---- access that is safe with any file content ---- */
static inline uint32_t ni_find_in_lengths(const ni_length_t *lengths, uint32_t count, uint32_t name) {
    uint32_t low = 0;
    for (uint32_t high = count; high - low > 1;) {
        uint32_t mid = low + (high - low) / 2;
        *(lengths[mid].first <= name ? &low : &high) = mid;
    }
    return low;
}

static inline uint32_t ni_find_length(const cbm_name_index_t *ix, uint32_t name) {
    return ni_find_in_lengths(ix->lengths, ix->head->lengths, name);
}

/* Of a name or a word. */
static inline const char *ni_name(const cbm_name_index_t *ix, uint32_t name, uint32_t *len) {
    bool word = name >= ix->head->names;
    name -= word ? ix->head->names : 0;
    const ni_length_t *lengths = word ? ix->word_lengths : ix->lengths;
    const ni_length_t *l =
        &lengths[ni_find_in_lengths(lengths, word ? ix->head->word_lengths : ix->head->lengths, name)];
    *len = l->len;
    return (word ? ix->word_text : ix->text) + l->text + (uint64_t)(name - l->first) * l->len;
}

/* The symbols of a name; `end` excludes forward declarations unless wanted. */
static inline uint32_t ni_group(const cbm_name_index_t *ix, uint32_t name, bool forward, uint32_t *end) {
    uint32_t first = ix->groups[name];
    uint32_t last = ix->groups[name + 1];
    if (first > last || last > ix->head->symbols) {
        return *end = 0;
    }
    *end = !forward && ix->visible[name] <= last - first ? first + ix->visible[name] : last;
    return first;
}

/* The name whose group has the symbol. */
static inline uint32_t ni_name_of_symbol(const cbm_name_index_t *ix, uint32_t symbol) {
    uint32_t low = 0;
    for (uint32_t high = ix->head->names; high - low > 1;) {
        uint32_t mid = low + (high - low) / 2;
        *(ix->groups[mid] <= symbol ? &low : &high) = mid;
    }
    return low;
}

cbm_name_index_t *ni_open_file(const char *path); /* cbm_name_index_open() without what is in memory */
uint32_t ni_find_name(const cbm_name_index_t *ix, const char *text, size_t len); /* or word; NI_NO_ID if none */
int32_t ni_find_file(const cbm_name_index_t *ix, const char *path);
const char *ni_file_path(const cbm_name_index_t *ix, uint32_t file);
/* The files whose path starts like `path_prefix`: relative to the root or absolute, with any slashes. NULL = all. False
 * when out of memory. */
bool ni_files_below(const cbm_name_index_t *ix, const char *path_prefix, uint32_t *first, uint32_t *end);
int ni_compare_folded(const char *a, size_t a_len, const char *b, size_t b_len); /* then by bytes */
bool ni_parallel_sort(void *items, size_t count, size_t size, int (*compare)(const void *, const void *));
uint64_t ni_checksum(const ni_header_t *head, const char *base);
uint64_t ni_body_checksum(const ni_header_t *head, const char *base);
bool ni_publish(const char *path, const void *data, uint64_t size); /* writes the file and replaces `path` */
/* The whole file with a zero behind it; free() it. Does not disturb ni_publish(). */
char *ni_read_file(const char *path, size_t *size);

/* A new version of a file: written through a view of the memory, so that many threads can fill it, and then put in the
 * place of the old one. */
typedef struct {
    char *base; /* zeros at first */
    uint64_t size;
    HANDLE file;
    wchar_t *target, *temporary;
    ni_region_t region; /* for a version in memory, else empty */
} ni_output_t;
bool ni_output_open(ni_output_t *out, const char *path, uint64_t size);
/* The same for a version that stays in the memory of this process. `shared` may be NULL. */
bool ni_output_open_memory(ni_output_t *out, const char *path, uint64_t front, const ni_shared_t *shared,
                           uint64_t back);
/* The file gets its name at once, and the header its NI_SETTLED later, when everything is on the disk. Closes it in any
 * case. */
bool ni_output_publish(ni_output_t *out);
/* See ni_memory_publish(). */
bool ni_output_publish_memory(ni_output_t *out, uint64_t file, uint64_t changed, const ni_shared_t *shared);
uint64_t ni_system_start(void);            /* for ni_header_t.settled */
void ni_close_later(cbm_name_index_t *ix); /* a large index takes a while; only for one whose file has been replaced */
void ni_output_drop(ni_output_t *out);     /* the old file stays; also after ni_output_publish() */
void ni_run_later(void (*run)(void *context), void *context); /* cbm_name_index_settle() waits for it */
wchar_t *ni_full_path(const char *path);                      /* free() it */

/* ---- versions that only this process has, see name_memory.c. `path`: ni_full_path() ---- */
typedef struct ni_memory ni_memory_t;
uint64_t ni_file_version(const wchar_t *path); /* 0 if there is no file */
/* Takes over the region as the version that stands for the file `path`, which has the version `file`. `shared`: what
 * the region has from a file, or NULL. */
bool ni_memory_publish(const wchar_t *path, uint64_t file, uint64_t changed, const ni_region_t *region,
                       const ni_shared_t *shared);
ni_memory_t *ni_memory_take(const wchar_t *path); /* NULL if there is none */
const char *ni_memory_base(const ni_memory_t *memory);
ni_shared_t ni_memory_shared(const ni_memory_t *memory); /* its handle belongs to `memory` */
uint64_t ni_memory_file(const ni_memory_t *memory);
void ni_memory_release(ni_memory_t *memory);
/* The description of the project that belongs to it, see name_project.c. `path` as for cbm_name_index_open(). */
bool ni_memory_describe(const char *path, const char *text); /* false if there is no such version */
/* Returns its version, 0 if there is none. `text`: free() it, or NULL. */
uint64_t ni_memory_description(const char *path, char **text);

/* ---- the builder ---- */

/* An array that grows without being copied. */
typedef struct {
    char *data;
    uint64_t used, committed; /* bytes */
} ni_pile_t;
bool ni_pile_init(ni_pile_t *pile);                 /* takes no memory yet */
void *ni_pile_add(ni_pile_t *pile, uint64_t bytes); /* NULL when out of memory */
void ni_pile_free(ni_pile_t *pile);

typedef struct {
    uint64_t hash; /* cbm_name_hash() */
    const char *text;
    uint32_t len;
    bool symbol; /* of a symbol or a scope, not only a word */
} ni_new_name_t;

/* Of a hash table; `number` + 1, 0 = empty. */
typedef struct {
    uint64_t hash;
    uint32_t number;
} ni_slot_t;

typedef struct {
    uint32_t parent, name, depth;
} ni_new_scope_t;

typedef struct {
    const char *path;
    uint64_t size, mtime, changed;
    uint64_t tokens, lines, names, links; /* starts in the piles of the shard, or in the old index */
    uint32_t flags, lang, first, count;
    uint32_t token_count, line_count, name_count, link_count, marks;
    bool taken_over;       /* unchanged: all the rest is in the old index, and `first` counts there */
    uint32_t old_file;     /* its number there */
    uint8_t place, origin; /* for the ranking, see name_rank.h */
    bool aside, foreign;   /* foreign: for another platform or for ISPC */
} ni_new_file_t;

/* The piles of a shard; most have a typed pointer to the same data below. */
typedef enum {
    NI_PILE_TEXT, /* names and paths */
    NI_PILE_NAMES,
    NI_PILE_SCOPES,
    NI_PILE_FILES,
    NI_PILE_SYMBOLS,
    NI_PILE_TOKENS,
    NI_PILE_LINES,
    NI_PILE_LOCAL_NAMES,
    NI_PILE_LINKS,
    NI_PILE_COUNT
} ni_pile_id_t;

typedef struct {
    ni_pile_t piles[NI_PILE_COUNT];
    ni_new_name_t *names;
    ni_new_scope_t *scopes; /* 0 is the file level */
    ni_new_file_t *files;
    ni_decl_t *symbols; /* without `file`; `parent` counts from the first symbol of the file */
    uint16_t *tokens;
    uint8_t *lines;
    uint32_t *local_names, *links; /* names of the shard */
    ni_slot_t *name_slots, *scope_slots;
    uint32_t *own_scope, *inner_scope; /* per symbol of the file being added */
    uint32_t *own_place, *inner_place; /* the same for ni_decl_t.scope instead of `shown` */
    uint32_t *stored;                  /* number among the symbols that have a name */
    uint32_t name_count, name_slot_count, scope_count, scope_slot_count;
    uint32_t symbol_count, file_count, per_symbol_cap;
    uint32_t same; /* files with the same data as in the old index */
    bool failed;
} ni_shard_t;

void ni_shard_free_tables(ni_shard_t *shard); /* what only the builder needs */
void ni_shard_free_piles(ni_shard_t *shard, ni_pile_id_t first, ni_pile_id_t last);

enum { NI_MAX_LANGS = 32 };

struct cbm_name_builder {
    ni_shard_t *shards;
    int shard_count;
    char *root, *project;
    char *modules; /* NI_MODULES */
    uint64_t module_bytes;
    const cbm_name_index_t *volatile old; /* where unchanged files are */
    SRWLOCK lang_lock;
    ni_lang_t langs[NI_MAX_LANGS];
    uint32_t lang_count;
};

#endif
