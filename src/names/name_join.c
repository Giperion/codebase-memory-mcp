#include "names/name_join.h"

#include "names/name_match.h"
#include "names/pool.h"

enum { FILE_CHUNK = 64, FEW_CHUNK = 256, SMALL_LEVEL = 20000 };

static int chunks(uint64_t count, uint32_t size) {
    return (int)((count + size - 1) / size);
}

bool ni_join_begin(ni_join_t *j, cbm_name_builder_t *b) {
    *j = (ni_join_t){.b = b, .old = b->old, .shards = b->shard_count};
    j->maps = calloc((size_t)j->shards, sizeof(*j->maps));
    for (int i = 0; j->maps && i < j->shards; i++) {
        const ni_shard_t *s = &b->shards[i];
        j->maps[i].names = malloc((s->name_count + 1ull) * sizeof(uint32_t));
        j->maps[i].scopes = malloc((s->scope_count + 1ull) * sizeof(uint32_t));
        if (s->failed || !j->maps[i].names || !j->maps[i].scopes) {
            return false;
        }
        ni_shard_free_tables(&b->shards[i]);
    }
    return j->maps != NULL;
}

void ni_join_end(ni_join_t *j) {
    for (int i = 0; j->maps && i < j->shards; i++) {
        free(j->maps[i].names);
        free(j->maps[i].scopes);
    }
    free(j->maps);
    free(j->old_names);
    free(j->old_scopes);
    free(j->names);
    free(j->files);
    free(j->placed);
    free(j->scopes);
    free(j->forced);
}

/* ---- files ---- */

static int compare_files(const void *left, const void *right) {
    const ni_file_row_t *a = left, *b = right;
    int order = ni_compare_folded(a->in->path, strlen(a->in->path), b->in->path, strlen(b->in->path));
    return order ? order : a->shard != b->shard ? (a->shard < b->shard ? -1 : 1) : a->in < b->in ? -1 : a->in > b->in;
}

static void place_files(ni_join_t *j) {
    uint32_t langs[NI_MAX_LANGS];
    for (uint32_t i = 0; i < j->b->lang_count; i++) {
        langs[i] = ni_lang_place(j->b, i);
    }
    for (uint32_t i = 0; i < j->file_count; i++) {
        const ni_new_file_t *in = j->files[i].in;
        j->placed[i] = (ni_file_t){.size = in->size,
                                   .mtime = in->mtime,
                                   .changed = in->changed,
                                   .path = j->path_bytes,
                                   .tokens = j->token_count,
                                   .lines = j->line_count,
                                   .names = j->local_name_count,
                                   .links = j->link_count,
                                   .lang = langs[in->lang],
                                   .first = j->symbol_count,
                                   .count = in->count,
                                   .token_count = in->token_count,
                                   .line_count = in->line_count,
                                   .name_count = in->name_count,
                                   .link_count = in->link_count,
                                   .marks = in->marks};
        j->path_bytes += strlen(in->path) + 1;
        j->token_count += in->token_count + 1ull; /* and a zero */
        j->line_count += in->line_count;
        j->local_name_count += in->name_count;
        j->link_count += in->link_count;
        j->symbol_count += in->count;
    }
}

bool ni_join_files(ni_join_t *j) {
    uint64_t total = 0, symbols = 0;
    for (int i = 0; i < j->shards; i++) {
        const ni_shard_t *s = &j->b->shards[i];
        total += s->file_count;
        for (uint32_t n = 0; n < s->file_count; n++) {
            symbols += s->files[n].count;
        }
    }
    bool fits = total < INT32_MAX && symbols < INT32_MAX;
    j->files = fits ? malloc((total + 1) * sizeof(*j->files)) : NULL;
    j->placed = fits ? malloc((total + 1) * sizeof(*j->placed)) : NULL;
    if (!j->files || !j->placed) {
        return false;
    }
    for (int i = 0; i < j->shards; i++) {
        for (uint32_t n = 0; n < j->b->shards[i].file_count; n++) {
            j->files[j->file_count++] = (ni_file_row_t){&j->b->shards[i].files[n], (uint32_t)i};
        }
    }
    if (!ni_parallel_sort(j->files, j->file_count, sizeof(*j->files), compare_files)) {
        return false;
    }
    place_files(j);
    return true;
}

/* ---- names of the shards, each once ---- */

typedef struct {
    uint32_t shard, local;
} name_ref_t;

typedef struct {
    ni_join_t *join;
    name_ref_t *refs; /* all names of all shards, by part */
    uint32_t part_first[NI_NAME_PARTS + 1];
    ni_name_row_t *rows[NI_NAME_PARTS]; /* the different names of each part */
    uint8_t *symbols[NI_NAME_PARTS];    /* for each of them: is it a symbol or a scope? */
    uint32_t count[NI_NAME_PARTS], base[NI_NAME_PARTS + 1];
    uint32_t *known; /* per different name: its number in the old index, or NI_NO_ID */

    /* of the old index: is the name still used? */
    uint8_t *old_symbols, *old_words, *old_scopes;

    ni_name_row_t *few; /* names to put between those that keep their order */
    uint32_t few_count;
    const ni_name_row_t *many;
    uint32_t many_count, *few_places;
    uint32_t *ids; /* old names, then the different names of the shards -> name */
} names_t;

static uint32_t part_of(uint64_t hash) {
    return (uint32_t)(hash >> 56);
}

static void count_names(int i, void *ctx) {
    names_t *n = ctx;
    const ni_shard_t *s = &n->join->b->shards[i];
    for (uint32_t k = 0; k < s->name_count; k++) {
        n->join->maps[i].name_part[part_of(s->names[k].hash)]++;
    }
}

static void place_names(int i, void *ctx) {
    names_t *n = ctx;
    const ni_shard_t *s = &n->join->b->shards[i];
    for (uint32_t k = 0; k < s->name_count; k++) {
        n->refs[n->join->maps[i].name_part[part_of(s->names[k].hash)]++] = (name_ref_t){(uint32_t)i, k};
    }
}

/* Turns the counts of all shards into the places where each shard writes. */
static uint32_t to_places(names_t *n) {
    uint32_t next = 0;
    for (int part = 0; part < NI_NAME_PARTS; part++) {
        n->part_first[part] = next;
        for (int i = 0; i < n->join->shards; i++) {
            uint32_t *counter = &n->join->maps[i].name_part[part];
            uint32_t count = *counter;
            *counter = next;
            next += count;
        }
    }
    return n->part_first[NI_NAME_PARTS] = next;
}

static uint64_t name_key(const char *text, uint32_t len) {
    uint64_t key = len;
    for (uint32_t i = 0; i < 6; i++) {
        key = key << 8 | (i < len ? (uint8_t)cbm_name_lower(text[i]) : 0);
    }
    return key;
}

static void unite_names(int part, void *ctx) {
    names_t *n = ctx;
    ni_join_t *j = n->join;
    uint32_t first = n->part_first[part];
    uint32_t count = n->part_first[part + 1] - first;
    uint32_t slots = 16;
    while (slots < count * 2ull && slots < 1u << 31) {
        slots *= 2;
    }
    struct {
        uint64_t hash;
        uint32_t row;
    } *table = calloc(slots, sizeof(*table));
    ni_name_row_t *rows = malloc((count + 1ull) * sizeof(*rows));
    uint8_t *symbols = calloc(count + 1ull, 1);
    n->rows[part] = rows;
    n->symbols[part] = symbols;
    if (!table || !rows || !symbols) {
        free(table);
        j->failed = true;
        return;
    }
    uint32_t used = 0;
    for (uint32_t i = first; i < first + count; i++) {
        name_ref_t ref = n->refs[i];
        const ni_new_name_t *name = &j->b->shards[ref.shard].names[ref.local];
        uint32_t slot = (uint32_t)name->hash & (slots - 1);
        for (; table[slot].row; slot = (slot + 1) & (slots - 1)) {
            const ni_name_row_t *row = &rows[table[slot].row - 1];
            if (table[slot].hash == name->hash && row->len == name->len &&
                memcmp(row->text, name->text, name->len) == 0) {
                break;
            }
        }
        if (!table[slot].row) {
            rows[used] = (ni_name_row_t){name_key(name->text, name->len), name->text, name->len, 0};
            table[slot].hash = name->hash;
            table[slot].row = ++used;
        }
        symbols[table[slot].row - 1] |= name->symbol;
        j->maps[ref.shard].names[ref.local] = table[slot].row - 1;
    }
    n->count[part] = used;
    free(table);
    ni_name_row_t *smaller = realloc(rows, (used + 1ull) * sizeof(*rows));
    n->rows[part] = smaller ? smaller : rows;
}

static bool unite_all(names_t *n) {
    cbm_pool_for(n->join->shards, 0, count_names, n);
    n->refs = malloc((to_places(n) + 1ull) * sizeof(*n->refs));
    if (!n->refs) {
        return false;
    }
    cbm_pool_for(n->join->shards, 0, place_names, n);
    cbm_pool_for(NI_NAME_PARTS, 0, unite_names, n);
    free(n->refs);
    n->refs = NULL;
    for (int part = 0; part < NI_NAME_PARTS; part++) {
        n->base[part + 1] = n->base[part] + n->count[part];
    }
    return !n->join->failed;
}

/* ---- names of the old index that are still used ---- */

static void mark_used(int chunk, void *ctx) {
    names_t *n = ctx;
    const ni_join_t *j = n->join;
    const cbm_name_index_t *old = j->old;
    uint32_t end = (uint32_t)(chunk + 1) * FILE_CHUNK;
    for (uint32_t i = (uint32_t)chunk * FILE_CHUNK; i < end && i < j->file_count; i++) {
        const ni_new_file_t *file = j->files[i].in;
        if (!file->taken_over) {
            continue;
        }
        for (uint32_t k = 0; k < file->count; k++) {
            const ni_decl_t *d = &old->decls[file->first + k];
            __atomic_store_n(&n->old_symbols[d->name], 1, __ATOMIC_RELAXED);
            __atomic_store_n(&n->old_scopes[d->shown], 1, __ATOMIC_RELAXED);
            __atomic_store_n(&n->old_scopes[d->scope], 1, __ATOMIC_RELAXED);
            __atomic_store_n(&n->old_scopes[d->inner], 1, __ATOMIC_RELAXED);
        }
        for (uint32_t k = 0; k < file->name_count; k++) {
            __atomic_store_n(&n->old_words[old->local_names[file->names + k]], 1, __ATOMIC_RELAXED);
        }
    }
}

static bool mark_old(names_t *n) {
    const ni_join_t *j = n->join;
    const cbm_name_index_t *old = j->old;
    size_t names = (size_t)old->head->names + old->head->words;
    n->old_symbols = calloc(names + 1, 1);
    n->old_words = calloc(names + 1, 1);
    n->old_scopes = calloc(old->head->scopes + 1ull, 1);
    if (!n->old_symbols || !n->old_words || !n->old_scopes) {
        return false;
    }
    cbm_pool_for(chunks(j->file_count, FILE_CHUNK), 0, mark_used, n);
    n->old_scopes[0] = 1;
    for (uint32_t i = old->head->scopes; i-- > 1;) {
        if (n->old_scopes[i]) { /* parents come first */
            n->old_scopes[old->scopes[i].parent] = 1;
            n->old_symbols[old->scopes[i].name] = 1;
        }
    }
    return true;
}

/* A name of the shards that the old index has, too, keeps its place there. */
static void find_known(int part, void *ctx) {
    names_t *n = ctx;
    for (uint32_t i = 0; i < n->count[part]; i++) {
        const ni_name_row_t *row = &n->rows[part][i];
        uint32_t known = ni_find_name(n->join->old, row->text, row->len);
        n->known[n->base[part] + i] = known;
        if (known != NI_NO_ID) {
            __atomic_store_n(n->symbols[part][i] ? &n->old_symbols[known] : &n->old_words[known], 1, __ATOMIC_RELAXED);
        }
    }
}

/* ---- the sorted list ---- */

static int compare_texts(const ni_name_row_t *a, const ni_name_row_t *b) {
    return a->len != b->len ? (a->len < b->len ? -1 : 1) : ni_compare_folded(a->text, a->len, b->text, b->len);
}

static int compare_names(const void *left, const void *right) {
    const ni_name_row_t *a = left, *b = right;
    return a->key != b->key ? (a->key < b->key ? -1 : 1) : ni_compare_folded(a->text, a->len, b->text, b->len);
}

static void find_places(int chunk, void *ctx) {
    names_t *n = ctx;
    uint32_t end = (uint32_t)(chunk + 1) * FEW_CHUNK;
    for (uint32_t i = (uint32_t)chunk * FEW_CHUNK; i < end && i < n->few_count; i++) {
        uint32_t low = 0;
        for (uint32_t high = n->many_count; low < high;) {
            uint32_t mid = low + (high - low) / 2;
            if (compare_texts(&n->many[mid], &n->few[i]) < 0) {
                low = mid + 1;
            } else {
                high = mid;
            }
        }
        n->few_places[i] = low;
    }
}

/* Appends to `out` the names of the old index from `first` on that belong to this half of the table. They are in order;
 * those that stood in the other half go to `few`. */
static uint32_t take_old(names_t *n, bool words, bool moved, ni_name_row_t *out) {
    const cbm_name_index_t *old = n->join->old;
    bool in_words = words != moved;
    const ni_length_t *l = in_words ? old->word_lengths : old->lengths;
    const char *all = in_words ? old->word_text : old->text;
    uint32_t base = in_words ? old->head->names : 0;
    uint32_t count = in_words ? old->head->words : old->head->names;
    uint32_t taken = 0;
    for (uint32_t i = 0; i < count; i++) {
        while (l[1].first <= i) {
            l++;
        }
        bool symbol = n->old_symbols[base + i];
        if (words ? !symbol && n->old_words[base + i] : symbol) {
            const char *text = all + l->text + (uint64_t)(i - l->first) * l->len;
            out[taken++] = (ni_name_row_t){moved ? name_key(text, l->len) : 0, text, l->len, base + i};
        }
    }
    return taken;
}

/* Writes one half of the table, names or words, and returns how many they are. */
static uint32_t write_half(names_t *n, bool words, ni_name_row_t *many, ni_name_row_t *out) {
    const ni_join_t *j = n->join;
    uint32_t old_names = j->old ? j->old->head->names + j->old->head->words : 0;
    n->many = many;
    n->many_count = j->old ? take_old(n, words, false, many) : 0;
    n->few_count = j->old ? take_old(n, words, true, n->few) : 0;
    for (int part = 0; part < NI_NAME_PARTS; part++) {
        for (uint32_t i = 0; i < n->count[part]; i++) {
            uint32_t number = n->base[part] + i;
            if (n->symbols[part][i] == !words && !(j->old && n->known[number] != NI_NO_ID)) {
                n->few[n->few_count] = n->rows[part][i];
                n->few[n->few_count++].from = old_names + number;
            }
        }
    }
    if (!ni_parallel_sort(n->few, n->few_count, sizeof(*n->few), compare_names)) {
        n->join->failed = true;
        return 0;
    }
    cbm_pool_for(chunks(n->few_count, FEW_CHUNK), 0, find_places, n);
    uint32_t from = 0, written = 0;
    for (uint32_t i = 0; i <= n->few_count; i++) {
        uint32_t to = i < n->few_count ? n->few_places[i] : n->many_count;
        memcpy(out + written, many + from, (to - from) * sizeof(*out));
        written += to - from;
        from = to;
        if (i < n->few_count) {
            out[written++] = n->few[i];
        }
    }
    return written;
}

static void number_names(int i, void *ctx) {
    names_t *n = ctx;
    ni_join_t *j = n->join;
    const ni_shard_t *s = &j->b->shards[i];
    uint32_t old_names = j->old ? j->old->head->names + j->old->head->words : 0;
    for (uint32_t k = 0; k < s->name_count; k++) {
        uint32_t *name = &j->maps[i].names[k];
        uint32_t number = n->base[part_of(s->names[k].hash)] + *name;
        uint32_t known = j->old ? n->known[number] : NI_NO_ID;
        *name = n->ids[known != NI_NO_ID ? known : old_names + number];
    }
}

static bool sort_names(names_t *n) {
    ni_join_t *j = n->join;
    uint32_t fresh = n->base[NI_NAME_PARTS];
    uint32_t old = j->old ? j->old->head->names + j->old->head->words : 0;
    if ((uint64_t)fresh + old >= UINT32_MAX) {
        return false;
    }
    ni_name_row_t *many = malloc((old + 1ull) * sizeof(*many));
    j->names = malloc((fresh + (uint64_t)old + 1) * sizeof(*j->names));
    n->few = malloc((fresh + (uint64_t)old + 1) * sizeof(*n->few));
    n->few_places = malloc((fresh + (uint64_t)old + 1) * sizeof(*n->few_places));
    n->ids = malloc((fresh + (uint64_t)old + 1) * sizeof(*n->ids));
    if (many && j->names && n->few && n->few_places && n->ids) {
        j->name_count = write_half(n, false, many, j->names);
        j->word_count = write_half(n, true, many, j->names + j->name_count);
        memset(n->ids, 0xFF, old * sizeof(*n->ids));
        for (uint32_t i = 0; i < j->name_count + j->word_count; i++) {
            n->ids[j->names[i].from] = i;
        }
        cbm_pool_for(j->shards, 0, number_names, n);
    } else {
        j->failed = true;
    }
    free(many);
    if (j->old && !j->failed) {
        j->old_names = n->ids; /* its first part */
        n->ids = NULL;
    }
    return !j->failed;
}

static void free_names(names_t *n) {
    for (int part = 0; part < NI_NAME_PARTS; part++) {
        free(n->rows[part]);
        free(n->symbols[part]);
    }
    free(n->refs);
    free(n->known);
    free(n->old_symbols);
    free(n->old_words);
    free(n->few);
    free(n->few_places);
    free(n->ids);
    free(n);
}

bool ni_join_names(ni_join_t *j) {
    names_t *n = calloc(1, sizeof(*n));
    if (!n) {
        return false;
    }
    n->join = j;
    bool done = unite_all(n);
    if (done && j->old) {
        n->known = malloc((n->base[NI_NAME_PARTS] + 1ull) * sizeof(*n->known));
        done = n->known && mark_old(n);
        if (done) {
            cbm_pool_for(NI_NAME_PARTS, 0, find_known, n);
        }
    }
    done = done && sort_names(n);
    if (done && j->old) { /* for ni_join_scopes(): NI_NO_ID = gone */
        j->old_scopes = malloc((j->old->head->scopes + 1ull) * sizeof(*j->old_scopes));
        for (uint32_t i = 0; j->old_scopes && i < j->old->head->scopes; i++) {
            j->old_scopes[i] = n->old_scopes[i] ? 0 : NI_NO_ID;
        }
        done = j->old_scopes != NULL;
    }
    free(n->old_scopes);
    free_names(n);
    return done;
}

/* ---- scopes: level by level, so that parents are numbered first ---- */

/* The scopes of a shard, or those of the old index. */
typedef struct {
    const ni_new_scope_t *scopes;
    const uint32_t *names; /* its names -> names */
    uint32_t *ids;         /* its scopes -> scopes; NI_NO_ID = left out */
    uint32_t count;
    uint32_t *by_depth;
    uint32_t depth_first[NI_MAX_DEPTH + 2];
    uint32_t level_first;
} scope_source_t;

typedef struct {
    ni_join_t *join;
    scope_source_t *sources;
    int source_count;
    ni_new_scope_t *old; /* those of the old index, with their depth */
    uint64_t *keys;
    uint32_t level_scopes, depth;
} scopes_t;

static void sort_by_depth(int i, void *ctx) {
    scope_source_t *s = &((scopes_t *)ctx)->sources[i];
    for (uint32_t n = 0; n < s->count; n++) {
        s->depth_first[s->scopes[n].depth + 1] += s->ids[n] != NI_NO_ID;
    }
    for (int d = 0; d <= NI_MAX_DEPTH; d++) {
        s->depth_first[d + 1] += s->depth_first[d];
    }
    uint32_t next[NI_MAX_DEPTH + 1];
    memcpy(next, s->depth_first, sizeof(next));
    for (uint32_t n = 0; n < s->count; n++) {
        if (s->ids[n] != NI_NO_ID) {
            s->by_depth[next[s->scopes[n].depth]++] = n;
        }
    }
}

static uint64_t scope_key(const scope_source_t *s, uint32_t place) {
    const ni_new_scope_t *scope = &s->scopes[s->by_depth[place]];
    return (uint64_t)s->ids[scope->parent] << 32 | s->names[scope->name];
}

static void collect_level(int i, void *ctx) {
    scopes_t *all = ctx;
    const scope_source_t *s = &all->sources[i];
    uint64_t *to = all->keys + s->level_first;
    for (uint32_t n = s->depth_first[all->depth]; n < s->depth_first[all->depth + 1]; n++) {
        *to++ = scope_key(s, n);
    }
}

static int compare_keys(const void *left, const void *right) {
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return a < b ? -1 : a > b;
}

/* The unique keys of the level are in keys[0 .. level_scopes). */
static void number_level(int i, void *ctx) {
    scopes_t *all = ctx;
    scope_source_t *s = &all->sources[i];
    for (uint32_t n = s->depth_first[all->depth]; n < s->depth_first[all->depth + 1]; n++) {
        uint64_t key = scope_key(s, n);
        uint32_t low = 0;
        for (uint32_t high = all->level_scopes; high - low > 1;) {
            uint32_t mid = low + (high - low) / 2;
            *(all->keys[mid] <= key ? &low : &high) = mid;
        }
        s->ids[s->by_depth[n]] = all->join->scope_count + low;
    }
}

static bool join_level(scopes_t *all) {
    ni_join_t *j = all->join;
    uint32_t count = 0;
    for (int i = 0; i < all->source_count; i++) {
        scope_source_t *s = &all->sources[i];
        s->level_first = count;
        count += s->depth_first[all->depth + 1] - s->depth_first[all->depth];
    }
    int threads = count < SMALL_LEVEL ? 1 : 0;
    cbm_pool_for(all->source_count, threads, collect_level, all);
    if (!ni_parallel_sort(all->keys, count, sizeof(uint64_t), compare_keys)) {
        return false;
    }
    uint32_t unique = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t key = all->keys[i];
        if (!unique || all->keys[unique - 1] != key) {
            j->scopes[j->scope_count + unique] = (ni_scope_t){(uint32_t)(key >> 32), (uint32_t)key};
            all->keys[unique++] = key;
        }
    }
    all->level_scopes = unique;
    cbm_pool_for(all->source_count, threads, number_level, all);
    j->scope_count += unique;
    return true;
}

static bool set_sources(scopes_t *all) {
    ni_join_t *j = all->join;
    all->sources = calloc((size_t)j->shards + 1, sizeof(*all->sources));
    if (!all->sources) {
        return false;
    }
    for (int i = 0; i < j->shards; i++) {
        const ni_shard_t *s = &j->b->shards[i];
        all->sources[i] = (scope_source_t){
            .scopes = s->scopes, .names = j->maps[i].names, .ids = j->maps[i].scopes, .count = s->scope_count};
        memset(j->maps[i].scopes, 0, s->scope_count * sizeof(uint32_t));
    }
    all->source_count = j->shards;
    if (j->old) {
        uint32_t count = j->old->head->scopes;
        all->old = malloc((count + 1ull) * sizeof(*all->old));
        if (!all->old) {
            return false;
        }
        all->old[0] = (ni_new_scope_t){0, 0, 0};
        for (uint32_t i = 1; i < count; i++) {
            ni_scope_t scope = j->old->scopes[i];
            all->old[i] = (ni_new_scope_t){scope.parent, scope.name, all->old[scope.parent].depth + 1};
        }
        all->sources[all->source_count++] =
            (scope_source_t){.scopes = all->old, .names = j->old_names, .ids = j->old_scopes, .count = count};
    }
    return true;
}

static bool join_all(scopes_t *all) {
    ni_join_t *j = all->join;
    uint64_t total = 1;
    if (!set_sources(all)) {
        return false;
    }
    for (int i = 0; i < all->source_count; i++) {
        total += all->sources[i].count;
        all->sources[i].by_depth = malloc((all->sources[i].count + 1ull) * sizeof(uint32_t));
        if (!all->sources[i].by_depth) {
            return false;
        }
    }
    j->scopes = total < UINT32_MAX ? malloc(total * sizeof(*j->scopes)) : NULL;
    all->keys = malloc(total * sizeof(*all->keys));
    if (!j->scopes || !all->keys) {
        return false;
    }
    cbm_pool_for(all->source_count, 0, sort_by_depth, all);
    j->scopes[0] = (ni_scope_t){0, 0};
    j->scope_count = 1;
    for (all->depth = 1; all->depth <= NI_MAX_DEPTH; all->depth++) {
        if (!join_level(all)) {
            return false;
        }
        if (!all->level_scopes) {
            break;
        }
    }
    return true;
}

bool ni_join_scopes(ni_join_t *j) {
    scopes_t all = {.join = j};
    bool done = join_all(&all);
    for (int i = 0; i < all.source_count; i++) {
        free(all.sources[i].by_depth);
    }
    free(all.sources);
    free(all.old);
    free(all.keys);
    return done;
}
