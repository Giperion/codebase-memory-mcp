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
    NI_VERSION = 4,
    NI_MAX_NAME = 4096,
    NI_MAX_DEPTH = 200, /* deeper scopes are attached here: only broken code gets there */
    NI_ALIGN = 64,
    NI_NONE = -1
};

/* Names are sorted by length, then case-insensitively, then by bytes. So a name needs no offset,
 * and an exact name is found by bisection. The symbols of one name are a group, best first, forward
 * declarations last. */
typedef enum {
    NI_ROOT = 0,  /* char[]: the root folder, then the folder of the game project below it; "" if
                     there is none */
    NI_LANGS,     /* ni_lang_t[] */
    NI_LENGTHS,   /* ni_length_t[]: one per length that occurs, plus an end marker */
    NI_LETTERS,   /* uint64_t[names]: cbm_name_letters() */
    NI_TEXT,      /* the names, back to back */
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
    NI_FILE_SYMS, /* uint32_t[symbols]: the symbols of each file in their original order */
    NI_PATHS,     /* the paths, each with a final zero */
    NI_SECTION_COUNT
} ni_section_t;

typedef struct {
    uint64_t offset, size;
} ni_span_t;

typedef struct {
    uint64_t magic;
    uint32_t version, sections;
    uint64_t file_size;
    uint64_t checksum; /* over this header and the sections up to NI_LENGTHS */
    uint64_t body;     /* the same for the rest of the file: only checked before the data is copied to a
                          new index */
    uint32_t names, scopes, symbols, files, langs, lengths;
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
    uint32_t flags, lang, first, count; /* first, count: in NI_FILE_SYMS */
} ni_file_t;

struct cbm_name_index {
    const ni_header_t *head;
    const char *root;
    const char *project; /* folder below the root, "." for the root itself, "" for none */
    const ni_lang_t *langs;
    const ni_length_t *lengths;
    const uint64_t *letters;
    const char *text;
    const uint32_t *groups, *visible, *kinds;
    const ni_scope_t *scopes;
    const uint32_t *sym_file, *sym_scope, *sym_line, *sym_end, *sym_meta;
    const uint16_t *sym_order;
    const ni_file_t *files;
    const uint32_t *file_syms;
    const char *paths;
    uint64_t path_bytes;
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
static inline uint32_t ni_find_length(const cbm_name_index_t *ix, uint32_t name) {
    uint32_t low = 0;
    for (uint32_t high = ix->head->lengths; high - low > 1;) {
        uint32_t mid = low + (high - low) / 2;
        *(ix->lengths[mid].first <= name ? &low : &high) = mid;
    }
    return low;
}

static inline const char *ni_name(const cbm_name_index_t *ix, uint32_t name, uint32_t *len) {
    const ni_length_t *l = &ix->lengths[ni_find_length(ix, name)];
    *len = l->len;
    return ix->text + l->text + (uint64_t)(name - l->first) * l->len;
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

int32_t ni_find_file(const cbm_name_index_t *ix, const char *path);
const char *ni_file_path(const cbm_name_index_t *ix, uint32_t file);
int ni_compare_folded(const char *a, size_t a_len, const char *b, size_t b_len); /* then by bytes */
uint64_t ni_checksum(const ni_header_t *head, const char *base);
uint64_t ni_body_checksum(const ni_header_t *head, const char *base);
bool ni_publish(const char *path, const void *data, uint64_t size); /* writes the file and replaces `path` */
/* The whole file with a zero behind it; free() it. Does not disturb ni_publish(). */
char *ni_read_file(const char *path, size_t *size);

/* ---- the builder ---- */
typedef struct {
    uint64_t hash;
    const char *text;
    uint32_t len;
} ni_new_name_t;

typedef struct {
    uint32_t parent, name, depth;
} ni_new_scope_t;

typedef struct {
    uint32_t name, scope, line, end_line;
    uint16_t flags;
    uint8_t kind;
} ni_new_symbol_t;

typedef struct {
    const char *path;
    uint64_t size, mtime, changed;
    uint32_t flags, lang, first, count;
    uint8_t place, origin; /* for the ranking, see name_rank.h */
    bool aside, foreign;   /* foreign: for another platform or for ISPC */
} ni_new_file_t;

typedef struct {
    CBMArena text;
    ni_new_name_t *names;
    ni_new_scope_t *scopes; /* 0 is the file level */
    ni_new_symbol_t *symbols;
    ni_new_file_t *files;
    uint32_t *name_slots, *scope_slots; /* hash tables of index + 1 */
    uint32_t *own_scope, *inner_scope;  /* per symbol of the file being added */
    uint32_t name_count, name_cap, name_slot_count;
    uint32_t scope_count, scope_cap, scope_slot_count;
    uint32_t symbol_count, symbol_cap, file_count, file_cap, own_cap, inner_cap;
    uint32_t taken_over; /* files with the same data as in the old index */
    bool failed;
} ni_shard_t;

enum { NI_MAX_LANGS = 32 };

struct cbm_name_builder {
    ni_shard_t *shards;
    int shard_count;
    char *root, *project;
    SRWLOCK lang_lock;
    ni_lang_t langs[NI_MAX_LANGS];
    uint32_t lang_count;
};

#endif
