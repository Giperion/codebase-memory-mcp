/* Where a name is written, whatever it means there: for names that nothing in the index declares. */
#include "names/name_internal.h"

typedef struct {
    const cbm_name_index_t *ix;
    uint32_t file;
    const uint8_t *at, *end;
    uint32_t line, first, next; /* the tokens [first, next) stand on the line */
} line_reader_t;

static line_reader_t read_lines(const cbm_name_index_t *ix, uint32_t file) {
    const uint8_t *lines = ix->lines + ix->files[file].lines;
    return (line_reader_t){.ix = ix, .file = file, .at = lines, .end = lines + ix->files[file].line_count};
}

/* The line of a token; ask in ascending order. See cbm_token_sink_t.lines. */
static uint32_t line_of(line_reader_t *r, uint32_t token) {
    uint32_t line = r->line ? r->line : 1;
    while (r->at < r->end) {
        if (r->next + *r->at > token) {
            break;
        }
        r->next += *r->at;
        line += *r->at++ != UINT8_MAX;
    }
    return r->line = line;
}

/* Is the name written in this file, and as which token? */
static uint16_t token_of(const cbm_name_index_t *ix, const ni_file_t *f, uint32_t name) {
    const uint32_t *names = ix->local_names + f->names;
    for (uint32_t i = 0; i < f->name_count; i++) {
        if (names[i] == name) {
            return (uint16_t)(CBM_FIRST_NAME + i);
        }
    }
    return 0;
}

/* The files with the name in [*file, *end) of NI_POSTINGS. */
static void find_postings(const cbm_name_index_t *ix, uint32_t name, uint32_t first_file, uint32_t end_file,
                          uint32_t *from, uint32_t *to) {
    *from = ix->name_files[name];
    *to = ix->name_files[name + 1];
    while (*from < *to && ix->postings[*from] < first_file) {
        ++*from;
    }
    while (*to > *from && ix->postings[*to - 1] >= end_file) {
        --*to;
    }
}

bool cbm_name_index_places(const cbm_name_index_t *ix, const char *name, const char *path_prefix, int offset, int limit,
                           cbm_name_places_t *out) {
    *out = (cbm_name_places_t){0};
    uint32_t id = ni_find_name(ix, name, strlen(name)), first, end, from, to;
    if (!ni_files_below(ix, path_prefix, &first, &end)) {
        return false;
    }
    out->items = limit > 0 ? calloc((size_t)limit, sizeof(*out->items)) : NULL;
    if (limit > 0 && !out->items) {
        return false;
    }
    if (id == NI_NO_ID) {
        return true;
    }
    find_postings(ix, id, first, end, &from, &to);
    for (uint32_t i = from; i < to; i++) {
        const ni_file_t *f = &ix->files[ix->postings[i]];
        const uint16_t *tokens = ix->tokens + f->tokens, wanted = token_of(ix, f, id);
        line_reader_t lines = read_lines(ix, ix->postings[i]);
        uint64_t before = out->places;
        for (uint32_t k = 0; wanted && k < f->token_count; k++) {
            if (tokens[k] != wanted) {
                continue;
            }
            if (out->places++ >= (uint64_t)offset && out->count < limit) {
                out->items[out->count++] = (cbm_name_place_t){ni_file_path(ix, ix->postings[i]), line_of(&lines, k)};
            }
        }
        out->files += out->places > before;
    }
    return true;
}

void cbm_name_places_free(cbm_name_places_t *places) {
    free(places->items);
    *places = (cbm_name_places_t){0};
}
