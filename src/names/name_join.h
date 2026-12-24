/* Joining the shards, and what is left of the old index, to one table each of names, files and scopes. The result does
 * not depend on which shard got which file, nor on what was scanned again: every table is sorted by its contents. */
#ifndef CBM_NAME_JOIN_H
#define CBM_NAME_JOIN_H

#include "names/name_internal.h"

enum { NI_NAME_PARTS = 256 /* names are made unique per part of the hash range */ };

typedef struct {
    uint64_t key; /* length and first characters; 0 for the names of the old index */
    const char *text;
    uint32_t len, from; /* from: number before sorting */
} ni_name_row_t;

/* What each shard calls by its own numbers. */
typedef struct {
    uint32_t *names; /* name of the shard -> name */
    uint32_t *scopes;
    uint32_t name_part[NI_NAME_PARTS + 1];
} ni_shard_map_t;

typedef struct {
    ni_new_file_t *in;
    uint32_t shard;
} ni_file_row_t;

typedef struct {
    cbm_name_builder_t *b;
    const cbm_name_index_t *old; /* NULL if nothing is taken over */
    int shards;
    _Atomic bool failed;
    ni_shard_map_t *maps;
    uint32_t *old_names; /* name of the old index -> name; NI_NO_ID if it is gone */
    uint32_t *old_scopes;

    ni_name_row_t *names; /* names of symbols and scopes, then the words */
    uint32_t name_count, word_count;

    ni_file_row_t *files; /* in the order of the index */
    ni_file_t *placed;    /* the same as they will be written */
    uint32_t file_count;
    uint64_t path_bytes, token_count, line_count, local_name_count, link_count;
    uint32_t symbol_count;

    ni_scope_t *scopes;
    uint32_t scope_count;

    ni_forced_t *forced;
    uint32_t forced_count, forced_cap;
} ni_join_t;

bool ni_join_begin(ni_join_t *j, cbm_name_builder_t *b);
/* In this order. False when out of memory. */
bool ni_join_files(ni_join_t *j);
bool ni_join_names(ni_join_t *j);
bool ni_join_scopes(ni_join_t *j);
void ni_join_end(ni_join_t *j);

/* From number and scope of a shard, or of the old index, to those of the new one. */
static inline const uint32_t *ni_names_of(const ni_join_t *j, const ni_file_row_t *file) {
    return file->in->taken_over ? j->old_names : j->maps[file->shard].names;
}
static inline const uint32_t *ni_scopes_of(const ni_join_t *j, const ni_file_row_t *file) {
    return file->in->taken_over ? j->old_scopes : j->maps[file->shard].scopes;
}

/* The place of a language in the file: by name, because which thread met one first must not show. */
static inline uint32_t ni_lang_place(const cbm_name_builder_t *b, uint32_t lang) {
    uint32_t place = 0;
    for (uint32_t i = 0; i < b->lang_count; i++) {
        place += strcmp(b->langs[i].name, b->langs[lang].name) < 0;
    }
    return place;
}

/* The files that "#include" lines name, see name_links.c. `links`: for all files, already with the names. */
bool ni_resolve_links(const ni_join_t *j, ni_link_t *links);

#endif
