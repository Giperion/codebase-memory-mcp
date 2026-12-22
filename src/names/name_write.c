/* Joins the shards into one index file. The result does not depend on which shard got which file. */
#include "names/name_internal.h"

#include "names/name_match.h"
#include "foundation/platform.h"
#include "pipeline/worker_pool.h"

enum {
    NAME_PARTS = 256, /* names are made unique per part of the hash range */
    SYMBOL_PARTS = 1024,
    SORT_CHUNK = 8192,
    SMALL_LEVEL = 20000,
    REPEATS_SHOWN = 2, /* overloads listed among the best hits per scope and file */
    REPEAT_LOOKBACK = 32,
    FAME_GLOBAL = 4 /* a function outside of any type: LoadObject() */
};

typedef struct {
    uint64_t key;
    const char *text;
    uint32_t len, from; /* from: number before sorting */
} name_row_t;

typedef struct {
    const char *path;
    uint32_t shard, local;
} file_row_t;

typedef struct {
    uint64_t order; /* name, then the static part of the ranking */
    uint64_t place; /* file, line */
    uint32_t scope, end_line, meta, ordinal;
} symbol_row_t;

typedef struct {
    uint32_t shard, local;
} name_ref_t;

/* What finish() knows about one shard. */
typedef struct {
    uint32_t *names; /* local name -> name */
    uint32_t *scopes;
    uint32_t *files;
    uint32_t *by_depth; /* scopes ordered by depth */
    uint32_t depth_first[NI_MAX_DEPTH + 2];
    uint32_t name_part[NAME_PARTS + 1];
    uint32_t symbol_part[SYMBOL_PARTS + 1];
} shard_map_t;

typedef struct {
    cbm_name_builder_t *b;
    shard_map_t *maps;
    int shards;
    _Atomic bool failed;

    name_ref_t *refs; /* all shard names, by part */
    uint32_t part_first[NAME_PARTS + 1], part_names[NAME_PARTS], part_base[NAME_PARTS + 1];
    name_row_t *part_rows; /* unique names, each part at part_first[] */
    name_row_t *names;
    uint32_t *name_ids; /* number before sorting -> name */
    uint32_t name_count;

    file_row_t *files;
    uint32_t file_count;
    uint64_t path_bytes;

    ni_scope_t *scopes;
    uint64_t *scope_keys;
    uint32_t *level_first; /* per shard */
    uint32_t scope_count, level_scopes, depth;

    symbol_row_t *symbols;
    volatile LONG *forwards; /* per name: forward declarations */
    uint32_t symbol_count;
    uint32_t symbol_first[SYMBOL_PARTS + 1];

    char *out;
    uint64_t out_size;
} join_t;

static void parallel(int count, cbm_parallel_fn fn, void *ctx) {
    cbm_parallel_for(count, fn, ctx, (cbm_parallel_for_opts_t){0});
}

/* ---- parallel merge sort ---- */

typedef int (*compare_t)(const void *, const void *);

typedef struct {
    char *from, *to;
    size_t count, size, run;
    compare_t compare;
} sort_t;

static size_t smaller(size_t a, size_t b) {
    return a < b ? a : b;
}

static void sort_chunk(int i, void *ctx) {
    sort_t *s = ctx;
    size_t first = (size_t)i * s->run;
    qsort(s->from + first * s->size, smaller(s->run, s->count - first), s->size, s->compare);
}

/* Merges a[] and b[] up to `limit` elements. */
static void merge(const sort_t *s, const char *a, const char *a_end, const char *b, const char *b_end, char *to,
                  size_t limit) {
    for (; limit; limit--, to += s->size) {
        const char **best = b == b_end || (a != a_end && s->compare(a, b) <= 0) ? &a : &b;
        memcpy(to, *best, s->size);
        *best += s->size;
    }
}

/* How many elements of a[] are among the first `rank` of a[] and b[] together. */
static size_t split(const sort_t *s, const char *a, size_t a_count, const char *b, size_t b_count, size_t rank) {
    size_t low = rank > b_count ? rank - b_count : 0;
    size_t high = smaller(rank, a_count);
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (s->compare(a + mid * s->size, b + (rank - mid - 1) * s->size) <= 0) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low;
}

/* Every task writes SORT_CHUNK elements of the output, so the last merges run in parallel too. */
static void merge_chunk(int i, void *ctx) {
    sort_t *s = ctx;
    size_t first = (size_t)i * SORT_CHUNK;
    size_t pair = first / (2 * s->run) * (2 * s->run);
    const char *a = s->from + pair * s->size;
    size_t a_count = smaller(s->run, s->count - pair);
    const char *b = a + a_count * s->size;
    size_t b_count = smaller(s->run, s->count - pair - a_count);
    size_t skip_a = split(s, a, a_count, b, b_count, first - pair);
    size_t skip_b = first - pair - skip_a;
    merge(s, a + skip_a * s->size, a + a_count * s->size, b + skip_b * s->size, b + b_count * s->size,
          s->to + first * s->size, smaller(SORT_CHUNK, s->count - first));
}

static bool parallel_sort(void *items, size_t count, size_t size, compare_t compare) {
    if (count <= SORT_CHUNK) {
        qsort(items, count, size, compare);
        return true;
    }
    char *spare = malloc(count * size);
    if (!spare) {
        return false;
    }
    int chunks = (int)((count + SORT_CHUNK - 1) / SORT_CHUNK);
    sort_t s = {items, spare, count, size, SORT_CHUNK, compare};
    parallel(chunks, sort_chunk, &s);
    for (; s.run < count; s.run *= 2) {
        parallel(chunks, merge_chunk, &s);
        char *swap = s.from;
        s.from = s.to;
        s.to = swap;
    }
    if (s.from != items) {
        memcpy(items, s.from, count * size);
    }
    free(spare);
    return true;
}

/* ---- names ---- */

static uint32_t name_part_of(uint64_t hash) {
    return (uint32_t)(hash >> 56);
}

static void count_names(int i, void *ctx) {
    join_t *j = ctx;
    const ni_shard_t *s = &j->b->shards[i];
    for (uint32_t n = 0; n < s->name_count; n++) {
        j->maps[i].name_part[name_part_of(s->names[n].hash)]++;
    }
}

static void place_names(int i, void *ctx) {
    join_t *j = ctx;
    const ni_shard_t *s = &j->b->shards[i];
    for (uint32_t n = 0; n < s->name_count; n++) {
        j->refs[j->maps[i].name_part[name_part_of(s->names[n].hash)]++] = (name_ref_t){(uint32_t)i, n};
    }
}

/* Turns the counts of all shards into the places where each shard writes. */
static uint32_t to_places(join_t *j, size_t counters, int parts, uint32_t *part_first) {
    uint32_t next = 0;
    for (int part = 0; part < parts; part++) {
        part_first[part] = next;
        for (int i = 0; i < j->shards; i++) {
            uint32_t *counter = (uint32_t *)((char *)&j->maps[i] + counters) + part;
            uint32_t count = *counter;
            *counter = next;
            next += count;
        }
    }
    return part_first[parts] = next;
}

static uint64_t name_key(const char *text, uint32_t len) {
    uint64_t key = len;
    for (uint32_t i = 0; i < 6; i++) {
        key = key << 8 | (i < len ? (uint8_t)cbm_name_lower(text[i]) : 0);
    }
    return key;
}

static void unite_names(int part, void *ctx) {
    join_t *j = ctx;
    uint32_t first = j->part_first[part];
    uint32_t count = j->part_first[part + 1] - first;
    uint32_t slots = 16;
    while (slots < count * 2ull && slots < 1u << 31) {
        slots *= 2;
    }
    struct {
        uint64_t hash;
        uint32_t row;
    } *table = calloc(slots, sizeof(*table));
    if (!table) {
        j->failed = true;
        return;
    }
    name_row_t *rows = j->part_rows + first;
    uint32_t used = 0;
    for (uint32_t i = first; i < first + count; i++) {
        name_ref_t ref = j->refs[i];
        const ni_new_name_t *name = &j->b->shards[ref.shard].names[ref.local];
        uint32_t slot = (uint32_t)name->hash & (slots - 1);
        for (; table[slot].row; slot = (slot + 1) & (slots - 1)) {
            const name_row_t *row = &rows[table[slot].row - 1];
            if (table[slot].hash == name->hash && row->len == name->len &&
                memcmp(row->text, name->text, name->len) == 0) {
                break;
            }
        }
        if (!table[slot].row) {
            rows[used] = (name_row_t){name_key(name->text, name->len), name->text, name->len, 0};
            table[slot].hash = name->hash;
            table[slot].row = ++used;
        }
        j->maps[ref.shard].names[ref.local] = table[slot].row - 1;
    }
    j->part_names[part] = used;
    free(table);
}

static int compare_names(const void *left, const void *right) {
    const name_row_t *a = left;
    const name_row_t *b = right;
    if (a->key != b->key) {
        return a->key < b->key ? -1 : 1;
    }
    return ni_compare_folded(a->text, a->len, b->text, b->len);
}

static void number_names(int i, void *ctx) {
    join_t *j = ctx;
    const ni_shard_t *s = &j->b->shards[i];
    for (uint32_t n = 0; n < s->name_count; n++) {
        uint32_t *name = &j->maps[i].names[n];
        *name = j->name_ids[j->part_base[name_part_of(s->names[n].hash)] + *name];
    }
}

static bool join_names(join_t *j) {
    parallel(j->shards, count_names, j);
    uint32_t total = to_places(j, offsetof(shard_map_t, name_part), NAME_PARTS, j->part_first);
    j->refs = malloc((total + 1ull) * sizeof(*j->refs));
    j->part_rows = malloc((total + 1ull) * sizeof(*j->part_rows));
    if (!j->refs || !j->part_rows) {
        return false;
    }
    parallel(j->shards, place_names, j);
    parallel(NAME_PARTS, unite_names, j);
    if (j->failed) {
        return false;
    }
    for (int part = 0; part < NAME_PARTS; part++) {
        name_row_t *rows = j->part_rows + j->part_first[part];
        j->part_base[part] = j->name_count;
        for (uint32_t i = 0; i < j->part_names[part]; i++) {
            rows[i].from = j->name_count + i;
        }
        memmove(j->part_rows + j->name_count, rows, j->part_names[part] * sizeof(*rows));
        j->name_count += j->part_names[part];
    }
    j->names = j->part_rows;
    j->name_ids = malloc((j->name_count + 1ull) * sizeof(*j->name_ids));
    if (!j->name_ids || !parallel_sort(j->names, j->name_count, sizeof(*j->names), compare_names)) {
        return false;
    }
    for (uint32_t i = 0; i < j->name_count; i++) {
        j->name_ids[j->names[i].from] = i;
    }
    parallel(j->shards, number_names, j);
    return true;
}

/* ---- files ---- */

static int compare_files(const void *left, const void *right) {
    const file_row_t *a = left;
    const file_row_t *b = right;
    int order = ni_compare_folded(a->path, strlen(a->path), b->path, strlen(b->path));
    return order ? order : a->shard != b->shard ? (a->shard < b->shard ? -1 : 1) : a->local < b->local ? -1 : 1;
}

static bool join_files(join_t *j) {
    uint64_t total = 0;
    for (int i = 0; i < j->shards; i++) {
        total += j->b->shards[i].file_count;
    }
    j->files = total < UINT32_MAX ? malloc((total + 1) * sizeof(*j->files)) : NULL;
    if (!j->files) {
        return false;
    }
    for (int i = 0; i < j->shards; i++) {
        const ni_shard_t *s = &j->b->shards[i];
        for (uint32_t n = 0; n < s->file_count; n++) {
            j->files[j->file_count++] = (file_row_t){s->files[n].path, (uint32_t)i, n};
            j->path_bytes += strlen(s->files[n].path) + 1;
        }
    }
    if (!parallel_sort(j->files, j->file_count, sizeof(*j->files), compare_files)) {
        return false;
    }
    for (uint32_t i = 0; i < j->file_count; i++) {
        j->maps[j->files[i].shard].files[j->files[i].local] = i;
    }
    return true;
}

/* ---- scopes: level by level, so that parents are numbered first ---- */

static void sort_by_depth(int i, void *ctx) {
    join_t *j = ctx;
    const ni_shard_t *s = &j->b->shards[i];
    shard_map_t *m = &j->maps[i];
    for (uint32_t n = 0; n < s->scope_count; n++) {
        m->depth_first[s->scopes[n].depth + 1]++;
    }
    for (int d = 0; d <= NI_MAX_DEPTH; d++) {
        m->depth_first[d + 1] += m->depth_first[d];
    }
    uint32_t next[NI_MAX_DEPTH + 1];
    memcpy(next, m->depth_first, sizeof(next));
    for (uint32_t n = 0; n < s->scope_count; n++) {
        m->by_depth[next[s->scopes[n].depth]++] = n;
    }
}

static uint64_t scope_key(const join_t *j, int shard, uint32_t place) {
    const ni_new_scope_t *scope = &j->b->shards[shard].scopes[j->maps[shard].by_depth[place]];
    return (uint64_t)j->maps[shard].scopes[scope->parent] << 32 | j->maps[shard].names[scope->name];
}

static void collect_level(int i, void *ctx) {
    join_t *j = ctx;
    const shard_map_t *m = &j->maps[i];
    uint64_t *to = j->scope_keys + j->level_first[i];
    for (uint32_t n = m->depth_first[j->depth]; n < m->depth_first[j->depth + 1]; n++) {
        *to++ = scope_key(j, i, n);
    }
}

static int compare_keys(const void *left, const void *right) {
    uint64_t a = *(const uint64_t *)left;
    uint64_t b = *(const uint64_t *)right;
    return a < b ? -1 : a > b;
}

/* The unique keys of the level are in scope_keys[0 .. level_scopes). */
static void number_level(int i, void *ctx) {
    join_t *j = ctx;
    shard_map_t *m = &j->maps[i];
    for (uint32_t n = m->depth_first[j->depth]; n < m->depth_first[j->depth + 1]; n++) {
        uint64_t key = scope_key(j, i, n);
        uint32_t low = 0;
        for (uint32_t high = j->level_scopes; high - low > 1;) {
            uint32_t mid = low + (high - low) / 2;
            *(j->scope_keys[mid] <= key ? &low : &high) = mid;
        }
        m->scopes[m->by_depth[n]] = j->scope_count + low;
    }
}

static bool join_level(join_t *j) {
    uint32_t count = 0;
    for (int i = 0; i < j->shards; i++) {
        j->level_first[i] = count;
        count += j->maps[i].depth_first[j->depth + 1] - j->maps[i].depth_first[j->depth];
    }
    cbm_parallel_for_opts_t threads = {.max_workers = count < SMALL_LEVEL ? 1 : 0};
    cbm_parallel_for(j->shards, collect_level, j, threads);
    if (!parallel_sort(j->scope_keys, count, sizeof(uint64_t), compare_keys)) {
        return false;
    }
    uint32_t unique = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t key = j->scope_keys[i];
        if (!unique || j->scope_keys[unique - 1] != key) {
            j->scopes[j->scope_count + unique] = (ni_scope_t){(uint32_t)(key >> 32), (uint32_t)key};
            j->scope_keys[unique++] = key;
        }
    }
    j->level_scopes = unique;
    cbm_parallel_for(j->shards, number_level, j, threads);
    j->scope_count += unique;
    return true;
}

static bool join_scopes(join_t *j) {
    uint64_t total = 1;
    for (int i = 0; i < j->shards; i++) {
        total += j->b->shards[i].scope_count;
    }
    j->scopes = total < UINT32_MAX ? malloc(total * sizeof(*j->scopes)) : NULL;
    j->scope_keys = malloc(total * sizeof(*j->scope_keys));
    j->level_first = malloc((size_t)j->shards * sizeof(*j->level_first));
    if (!j->scopes || !j->scope_keys || !j->level_first) {
        return false;
    }
    parallel(j->shards, sort_by_depth, j);
    j->scopes[0] = (ni_scope_t){0, 0};
    j->scope_count = 1;
    for (int i = 0; i < j->shards; i++) {
        j->maps[i].scopes[0] = 0;
    }
    for (j->depth = 1; j->depth <= NI_MAX_DEPTH; j->depth++) {
        if (!join_level(j)) {
            return false;
        }
        if (!j->level_scopes) {
            break;
        }
    }
    return true;
}

/* ---- symbols ---- */

enum { FINE_TYPE = 0, FINE_ALIAS, FINE_MACRO, FINE_FUNCTION, FINE_CONSTRUCTOR, FINE_VALUE, FINE_NAMESPACE };

static uint32_t fine_rank(uint32_t kind, bool constructor) {
    switch (kind) {
    case CBM_SYM_CLASS:
    case CBM_SYM_STRUCT:
    case CBM_SYM_UNION:
    case CBM_SYM_INTERFACE:
    case CBM_SYM_ENUM:
        return FINE_TYPE;
    case CBM_SYM_ALIAS:
    case CBM_SYM_DELEGATE:
        return FINE_ALIAS;
    case CBM_SYM_MACRO:
        return FINE_MACRO;
    case CBM_SYM_FUNCTION:
    case CBM_SYM_METHOD:
    case CBM_SYM_TEST:
        return constructor ? FINE_CONSTRUCTOR : FINE_FUNCTION;
    case CBM_SYM_NAMESPACE:
        return FINE_NAMESPACE;
    default:
        return FINE_VALUE;
    }
}

static uint32_t step_of(uint32_t fine, uint32_t flags, bool third_party) {
    if (flags & CBM_SYMF_FORWARD) {
        return NI_STEP_FORWARD + third_party;
    }
    if (fine >= FINE_CONSTRUCTOR) {
        return NI_STEP_VALUE + third_party; /* a constructor tells no more than its class */
    }
    bool declared = fine == FINE_FUNCTION && !(flags & CBM_SYMF_DEFINITION);
    return (third_party ? NI_STEP_THIRD_PARTY : NI_STEP_DEFINITION) + declared;
}

static uint32_t symbol_part_of(const join_t *j, uint32_t name) {
    return (uint32_t)((uint64_t)name * SYMBOL_PARTS / j->name_count);
}

static void count_symbols(int i, void *ctx) {
    join_t *j = ctx;
    const ni_shard_t *s = &j->b->shards[i];
    for (uint32_t n = 0; n < s->symbol_count; n++) {
        uint32_t name = j->maps[i].names[s->symbols[n].name];
        j->maps[i].symbol_part[symbol_part_of(j, name)]++;
        if (s->symbols[n].flags & CBM_SYMF_FORWARD) {
            InterlockedIncrementNoFence(&j->forwards[name]);
        }
    }
}

/* 0 for the most famous: 512 forward declarations and more, 7 for less than 8. */
static uint32_t fame_of(const join_t *j, uint32_t name) {
    uint32_t declared = (uint32_t)j->forwards[name] >> 3;
    uint32_t bits = declared ? 32 - (uint32_t)__builtin_clz(declared) : 0;
    return bits < 7 ? 7 - bits : 0;
}

/* A type named by a macro (#define UE_STRING_CLASS FString): the lines are those of the macro. */
enum { UNKNOWN_SIZE_RANK = 1 };

static uint32_t size_rank(const ni_new_symbol_t *symbol) {
    if (symbol->flags & CBM_SYMF_VIA_MACRO) {
        return UNKNOWN_SIZE_RANK;
    }
    uint32_t lines = symbol->end_line > symbol->line ? symbol->end_line - symbol->line : 0;
    return lines >= 500 ? 0 : lines >= 100 ? 1 : lines >= 20 ? 2 : 3;
}

/* Is one of the folders of the path called `name`? With `first` only the outermost one. */
static bool in_folder(const char *path, const char *name, bool first) {
    size_t len = strlen(name);
    for (const char *slash; (slash = strchr(path, '/')) != NULL && !first; path = slash + 1) {
        if ((size_t)(slash - path) == len && _strnicmp(path, name, len) == 0) {
            return true;
        }
    }
    return first && _strnicmp(path, name, len) == 0 && path[len] == '/';
}

/* Code that repeats names of the real code: tests, samples, programs with their own copies of the basic types. */
static bool is_aside(const char *path) {
    static const char *const names[] = {"Tests", "Test", "Extras", "Programs", "Samples", "Examples"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (in_folder(path, names[i], false)) {
            return true;
        }
    }
    return in_folder(path, "Templates", true);
}

enum { ORIGIN_PROJECT = 0, ORIGIN_ENGINE, ORIGIN_TOOLS, ORIGIN_PLUGIN };

static void rank_file(ni_new_file_t *file) {
    bool project = file->flags & CBM_FILEF_PROJECT;
    file->aside = (file->flags & CBM_FILEF_THIRD_PARTY) || (!project && is_aside(file->path));
    file->origin = project                          ? ORIGIN_PROJECT
                   : file->flags & CBM_FILEF_PLUGIN ? ORIGIN_PLUGIN
                   : in_folder(file->path, "Developer", false) || in_folder(file->path, "Editor", false)
                       ? ORIGIN_TOOLS
                       : ORIGIN_ENGINE;
}

static symbol_row_t symbol_row(const join_t *j, int shard, const ni_new_file_t *file, uint32_t file_id,
                               uint32_t ordinal) {
    const ni_shard_t *s = &j->b->shards[shard];
    const ni_new_symbol_t *in = &s->symbols[file->first + ordinal];
    const ni_new_scope_t *scope = &s->scopes[in->scope];
    const uint32_t *names = j->maps[shard].names;
    uint32_t fine = fine_rank(in->kind, in->scope && scope->name == in->name);
    uint32_t fame = fine == FINE_TYPE ? fame_of(j, names[in->name])
                    : in->scope       ? fame_of(j, names[scope->name])
                                      : FAME_GLOBAL;
    uint32_t size = fine == FINE_TYPE ? size_rank(in) : fine == FINE_CONSTRUCTOR && !(in->flags & CBM_SYMF_DEFINITION);
    uint32_t order = step_of(fine, in->flags, file->aside) << NI_DETAIL_BITS;
    order |= fine << 7 | fame << 4 | size << 2 | file->origin;
    return (symbol_row_t){.order = (uint64_t)names[in->name] << 32 | order,
                          .place = (uint64_t)file_id << 32 | in->line,
                          .scope = j->maps[shard].scopes[in->scope],
                          .end_line = in->end_line,
                          .meta = ni_meta(in->flags, in->kind),
                          .ordinal = ordinal};
}

static void place_symbols(int i, void *ctx) {
    join_t *j = ctx;
    const ni_shard_t *s = &j->b->shards[i];
    for (uint32_t f = 0; f < s->file_count; f++) {
        rank_file(&s->files[f]);
        for (uint32_t n = 0; n < s->files[f].count; n++) {
            symbol_row_t row = symbol_row(j, i, &s->files[f], j->maps[i].files[f], n);
            j->symbols[j->maps[i].symbol_part[symbol_part_of(j, (uint32_t)(row.order >> 32))]++] = row;
        }
    }
}

static int compare_symbols(const void *left, const void *right) {
    const symbol_row_t *a = left;
    const symbol_row_t *b = right;
    if (a->order != b->order) {
        return a->order < b->order ? -1 : 1;
    }
    if (a->place != b->place) {
        return a->place < b->place ? -1 : 1;
    }
    return a->ordinal < b->ordinal ? -1 : 1;
}

static bool join_symbols(join_t *j) {
    uint64_t total = 0;
    for (int i = 0; i < j->shards; i++) {
        total += j->b->shards[i].symbol_count;
    }
    j->symbols = total < UINT32_MAX ? malloc((total + 1) * sizeof(*j->symbols)) : NULL;
    j->forwards = calloc(j->name_count + 1ull, sizeof(*j->forwards));
    if (!j->symbols || !j->forwards) {
        return false;
    }
    if (total) {
        parallel(j->shards, count_symbols, j);
        to_places(j, offsetof(shard_map_t, symbol_part), SYMBOL_PARTS, j->symbol_first);
        parallel(j->shards, place_symbols, j);
    }
    j->symbol_count = (uint32_t)total;
    return true;
}

/* ---- the file ---- */

static void *section(join_t *j, ni_section_t id) {
    return j->out + ((ni_header_t *)j->out)->span[id].offset;
}

static uint32_t count_lengths(const join_t *j) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < j->name_count; i++) {
        count += i == 0 || j->names[i].len != j->names[i - 1].len;
    }
    return count;
}

static bool lay_out(join_t *j) {
    uint64_t text = 0;
    for (uint32_t i = 0; i < j->name_count; i++) {
        text += j->names[i].len;
    }
    ni_header_t head = {.magic = NI_MAGIC,
                        .version = NI_VERSION,
                        .sections = NI_SECTION_COUNT,
                        .names = j->name_count,
                        .scopes = j->scope_count,
                        .symbols = j->symbol_count,
                        .files = j->file_count,
                        .langs = j->b->lang_count,
                        .lengths = count_lengths(j)};
    uint64_t names = 4ull * j->name_count;
    uint64_t symbols = 4ull * j->symbol_count;
    const uint64_t sizes[NI_SECTION_COUNT] = {[NI_ROOT] = strlen(j->b->root) + 1,
                                              [NI_LANGS] = head.langs * sizeof(ni_lang_t),
                                              [NI_LENGTHS] = (head.lengths + 1ull) * sizeof(ni_length_t),
                                              [NI_LETTERS] = 2 * names,
                                              [NI_TEXT] = text,
                                              [NI_GROUPS] = names + 4,
                                              [NI_VISIBLE] = names,
                                              [NI_KINDS] = names,
                                              [NI_SCOPES] = j->scope_count * sizeof(ni_scope_t),
                                              [NI_SYM_FILE] = symbols,
                                              [NI_SYM_SCOPE] = symbols,
                                              [NI_SYM_LINE] = symbols,
                                              [NI_SYM_END] = symbols,
                                              [NI_SYM_META] = symbols,
                                              [NI_SYM_ORDER] = symbols / 2,
                                              [NI_FILES] = j->file_count * sizeof(ni_file_t),
                                              [NI_FILE_SYMS] = symbols,
                                              [NI_PATHS] = j->path_bytes + 1};
    uint64_t end = sizeof(head);
    for (int i = 0; i < NI_SECTION_COUNT; i++) {
        head.span[i].offset = (end + NI_ALIGN - 1) / NI_ALIGN * NI_ALIGN;
        head.span[i].size = sizes[i];
        end = head.span[i].offset + sizes[i];
    }
    j->out_size = head.file_size = end + CBM_NM_READABLE;
    j->out = VirtualAlloc(NULL, j->out_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!j->out) {
        return false;
    }
    memcpy(j->out, &head, sizeof(head));
    return true;
}

static void write_lengths(join_t *j) {
    ni_length_t *next = section(j, NI_LENGTHS);
    uint64_t text = 0;
    for (uint32_t i = 0; i < j->name_count; i++) {
        if (i == 0 || j->names[i].len != j->names[i - 1].len) {
            *next++ = (ni_length_t){j->names[i].len, i, text};
        }
        text += j->names[i].len;
    }
    *next = (ni_length_t){0, j->name_count, text};
}

static void write_files(join_t *j) {
    ni_file_t *files = section(j, NI_FILES);
    char *paths = section(j, NI_PATHS);
    uint64_t path = 0;
    uint32_t symbols = 0;
    for (uint32_t i = 0; i < j->file_count; i++) {
        const ni_new_file_t *in = &j->b->shards[j->files[i].shard].files[j->files[i].local];
        files[i] = (ni_file_t){in->size, in->mtime, path, in->flags, in->lang, symbols, in->count};
        size_t bytes = strlen(in->path) + 1;
        memcpy(paths + path, in->path, bytes);
        path += bytes;
        symbols += in->count;
    }
}

/* Overloads and the like: from the third one on in the same scope of the same file, and for a namespace, which is
 * opened again and again, in any file. Such symbols are listed behind the better places. Rows of one rank and file
 * stand together, so a short look back is enough. */
static bool is_repeat(const symbol_row_t *rows, uint32_t i) {
    int same = 0;
    bool any_file = ni_meta_kind(rows[i].meta) == CBM_SYM_NAMESPACE;
    for (uint32_t k = 1; k <= REPEAT_LOOKBACK && k <= i && same < REPEATS_SHOWN; k++) {
        const symbol_row_t *row = &rows[i - k];
        if (row->order != rows[i].order || (!any_file && row->place >> 32 != rows[i].place >> 32)) {
            break;
        }
        same += row->scope == rows[i].scope;
    }
    return same >= REPEATS_SHOWN;
}

static void write_symbols(join_t *j, uint32_t first, uint32_t end) {
    uint32_t *file = section(j, NI_SYM_FILE);
    uint32_t *scope = section(j, NI_SYM_SCOPE);
    uint32_t *line = section(j, NI_SYM_LINE);
    uint32_t *end_line = section(j, NI_SYM_END);
    uint32_t *meta = section(j, NI_SYM_META);
    uint16_t *order = section(j, NI_SYM_ORDER);
    uint32_t *file_syms = section(j, NI_FILE_SYMS);
    const ni_file_t *files = section(j, NI_FILES);
    const symbol_row_t *rows = j->symbols + first;
    for (uint32_t i = 0; i < end - first; i++) {
        const symbol_row_t *row = &rows[i];
        file[first + i] = (uint32_t)(row->place >> 32);
        scope[first + i] = row->scope;
        line[first + i] = (uint32_t)row->place;
        end_line[first + i] = row->end_line;
        meta[first + i] = row->meta | (is_repeat(rows, i) ? NI_META_REPEAT : 0);
        order[first + i] = (uint16_t)row->order;
        file_syms[files[row->place >> 32].first + row->ordinal] = first + i;
    }
}

/* One range of names with all their symbols. */
static void write_part(int part, void *ctx) {
    join_t *j = ctx;
    uint32_t symbol = j->symbol_first[part];
    uint32_t end = j->symbol_first[part + 1];
    if (end > symbol) {
        qsort(j->symbols + symbol, end - symbol, sizeof(*j->symbols), compare_symbols);
        write_symbols(j, symbol, end);
    }
    uint64_t *letters = section(j, NI_LETTERS);
    char *text = section(j, NI_TEXT);
    uint32_t *groups = section(j, NI_GROUPS);
    uint32_t *visible = section(j, NI_VISIBLE);
    uint32_t *kinds = section(j, NI_KINDS);
    /* The names with symbol_part_of(name) == part. */
    uint32_t name = (uint32_t)(((uint64_t)part * j->name_count + SYMBOL_PARTS - 1) / SYMBOL_PARTS);
    uint32_t last = (uint32_t)(((uint64_t)(part + 1) * j->name_count + SYMBOL_PARTS - 1) / SYMBOL_PARTS);
    if (name == last) {
        return;
    }
    const ni_length_t *length = section(j, NI_LENGTHS);
    while (length[1].first <= name) {
        length++;
    }
    for (; name < last; name++) {
        length += length[1].first == name;
        const name_row_t *row = &j->names[name];
        letters[name] = cbm_name_letters(row->text, row->len);
        memcpy(text + length->text + (uint64_t)(name - length->first) * row->len, row->text, row->len);
        groups[name] = symbol;
        for (; symbol < end && j->symbols[symbol].order >> 32 == name; symbol++) {
            uint32_t meta = j->symbols[symbol].meta;
            kinds[name] |= 1u << ni_meta_kind(meta);
            visible[name] += ni_order_step((uint32_t)j->symbols[symbol].order) < NI_STEP_FORWARD;
        }
    }
}

static void write_index(join_t *j) {
    ni_header_t *head = (ni_header_t *)j->out;
    memcpy(section(j, NI_ROOT), j->b->root, head->span[NI_ROOT].size);
    memcpy(section(j, NI_LANGS), j->b->langs, head->span[NI_LANGS].size);
    memcpy(section(j, NI_SCOPES), j->scopes, head->span[NI_SCOPES].size);
    write_lengths(j);
    write_files(j);
    parallel(SYMBOL_PARTS, write_part, j);
    ((uint32_t *)section(j, NI_GROUPS))[j->name_count] = j->symbol_count;
    head->checksum = ni_checksum(head, j->out);
}

static bool allocate_maps(join_t *j) {
    j->maps = calloc((size_t)j->shards, sizeof(*j->maps));
    for (int i = 0; j->maps && i < j->shards; i++) {
        const ni_shard_t *s = &j->b->shards[i];
        shard_map_t *m = &j->maps[i];
        m->names = malloc((s->name_count + 1ull) * sizeof(uint32_t));
        m->scopes = malloc((s->scope_count + 1ull) * sizeof(uint32_t));
        m->files = malloc((s->file_count + 1ull) * sizeof(uint32_t));
        m->by_depth = malloc((s->scope_count + 1ull) * sizeof(uint32_t));
        if (s->failed || !m->names || !m->scopes || !m->files || !m->by_depth) {
            return false;
        }
    }
    return j->maps != NULL;
}

static void free_join(join_t *j) {
    for (int i = 0; j->maps && i < j->shards; i++) {
        free(j->maps[i].names);
        free(j->maps[i].scopes);
        free(j->maps[i].files);
        free(j->maps[i].by_depth);
    }
    free(j->maps);
    free(j->refs);
    free(j->part_rows);
    free(j->name_ids);
    free(j->files);
    free(j->scopes);
    free(j->scope_keys);
    free(j->level_first);
    free(j->symbols);
    free((void *)j->forwards);
    if (j->out) {
        VirtualFree(j->out, 0, MEM_RELEASE);
    }
    free(j);
}

bool cbm_name_builder_finish(cbm_name_builder_t *b, const char *path) {
    join_t *j = b && path ? calloc(1, sizeof(*j)) : NULL;
    if (!j) {
        return false;
    }
    j->b = b;
    j->shards = b->shard_count;
    bool done = allocate_maps(j) && join_names(j) && join_files(j) && join_scopes(j) && join_symbols(j) && lay_out(j);
    if (done) {
        write_index(j);
        done = ni_publish(path, j->out, j->out_size);
    }
    free_join(j);
    return done;
}
