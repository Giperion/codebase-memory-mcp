/* Writes the index file. Everything is filled in by many threads, each in its own part; what they write does not depend
 * on their order. */
#include "names/name_join.h"

#include "names/name_match.h"
#include "names/name_modules.h"
#include "names/name_rank.h"
#include "names/pool.h"

enum {
    SYMBOL_PARTS = 1024,
    SYMBOL_CHUNK = 32768,
    FILE_CHUNK = 32,
    NAME_CHUNK = 4096,
    REPEATS_SHOWN = 2, /* overloads listed among the best hits per scope and file */
    REPEAT_LOOKBACK = 32
};

typedef struct {
    uint64_t order; /* name, then the static part of the ranking */
    uint32_t file, line, decl;
} symbol_row_t;

typedef struct {
    ni_join_t join;
    ni_output_t out;
    ni_fame_t *fame; /* per name */
    symbol_row_t *symbols;
    uint32_t (*parts)[SYMBOL_PARTS]; /* per chunk of declarations: first how many, then where */
    uint32_t symbol_first[SYMBOL_PARTS + 1];
    uint32_t *cursor;          /* per name: where the next file goes in NI_POSTINGS */
    const ni_shared_t *shared; /* a version in memory takes these pages from the file; or NULL */
} writer_t;

static int chunks(uint64_t count, uint32_t size) {
    return (int)((count + size - 1) / size);
}

static uint32_t chunk_end(int chunk, uint32_t size, uint32_t count) {
    uint64_t end = (chunk + 1ull) * size;
    return end < count ? (uint32_t)end : count;
}

static void *section(const writer_t *w, ni_section_t id) {
    return w->out.base + ((const ni_header_t *)(const void *)w->out.base)->span[id].offset;
}

/* ---- the layout ---- */

/* Counts the lengths and the characters of names [first, first + count). */
static uint32_t count_lengths(const ni_join_t *j, uint32_t first, uint32_t count, uint64_t *text) {
    uint32_t lengths = 0;
    *text = 0;
    for (uint32_t i = first; i < first + count; i++) {
        lengths += i == first || j->names[i].len != j->names[i - 1].len;
        *text += j->names[i].len;
    }
    return lengths;
}

static const char *project_of(const ni_join_t *j) {
    return j->b->project ? j->b->project : "";
}

enum { PAGE = 64 * 1024 }; /* what Windows aligns addresses to */

static uint64_t whole_pages(uint64_t size) {
    return (size + PAGE - 1) / PAGE * PAGE;
}

/* A file that is taken over keeps its place in the shared pages, the others get one behind them. Returns the bytes that
 * these take. */
static uint64_t place_behind(ni_join_t *j, const ni_shared_t *s, bool write) {
    uint64_t token = (s->size - s->tokens) / sizeof(uint16_t), first = token;
    for (uint32_t i = 0; i < j->file_count; i++) {
        const ni_new_file_t *in = j->files[i].in;
        bool stays = in->taken_over && in->tokens + in->token_count < s->token_count;
        if (write) {
            j->placed[i].tokens = stays ? in->tokens : token;
        }
        token += stays ? 0 : in->token_count + 1ull; /* and a zero */
    }
    uint64_t line = s->size - s->lines + (token - first) * sizeof(uint16_t);
    for (uint32_t i = 0; i < j->file_count; i++) {
        const ni_new_file_t *in = j->files[i].in;
        bool stays = in->taken_over && in->lines + in->line_count <= s->line_count;
        if (write) {
            j->placed[i].lines = stays ? in->lines : line;
        }
        line += stays ? 0 : in->line_count;
    }
    return line - (s->size - s->lines);
}

/* A version in memory: own sections, the shared pages, and behind them what is new. Tokens and lines then lie in one
 * another, and their spans say only where they start and end. */
static bool lay_out_shared(writer_t *w, const char *path, ni_header_t *head, const uint64_t *sizes) {
    const ni_shared_t *s = w->shared;
    uint64_t end = sizeof(*head);
    for (int i = 0; i < NI_SECTION_COUNT; i++) {
        if (i != NI_TOKENS && i != NI_LINES) {
            head->span[i] = (ni_span_t){(end + NI_ALIGN - 1) / NI_ALIGN * NI_ALIGN, sizes[i]};
            end = head->span[i].offset + sizes[i];
        }
    }
    uint64_t front = whole_pages(end + CBM_NM_READABLE), more = place_behind(&w->join, s, false);
    uint64_t back = whole_pages(more + CBM_NM_READABLE);
    head->span[NI_TOKENS] = (ni_span_t){front + s->tokens, s->size - s->tokens + more};
    head->span[NI_LINES] = (ni_span_t){front + s->lines, s->size - s->lines + more};
    head->file_size = front + s->size + back;
    if (!ni_output_open_memory(&w->out, path, front, s, back)) {
        ni_output_drop(&w->out);
        return false;
    }
    (void)place_behind(&w->join, s, true);
    return true;
}

static bool lay_out(writer_t *w, const char *path, bool in_memory) {
    ni_join_t *j = &w->join;
    uint64_t text, word_text;
    ni_header_t head = {.magic = NI_MAGIC,
                        .version = NI_VERSION,
                        .sections = NI_SECTION_COUNT,
                        .settled = ni_system_start(),
                        .names = j->name_count,
                        .words = j->word_count,
                        .scopes = j->scope_count,
                        .symbols = j->symbol_count,
                        .files = j->file_count,
                        .langs = j->b->lang_count,
                        .lengths = count_lengths(j, 0, j->name_count, &text),
                        .word_lengths = count_lengths(j, j->name_count, j->word_count, &word_text)};
    uint64_t names = 4ull * j->name_count;
    uint64_t symbols = 4ull * j->symbol_count;
    const uint64_t sizes[NI_SECTION_COUNT] = {[NI_ROOT] = strlen(j->b->root) + 1 + strlen(project_of(j)) + 1,
                                              [NI_LANGS] = head.langs * sizeof(ni_lang_t),
                                              [NI_LENGTHS] = (head.lengths + 1ull) * sizeof(ni_length_t),
                                              [NI_WORD_LENGTHS] = (head.word_lengths + 1ull) * sizeof(ni_length_t),
                                              [NI_LETTERS] = 2 * names,
                                              [NI_TEXT] = text,
                                              [NI_WORD_TEXT] = word_text,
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
                                              [NI_PATHS] = j->path_bytes + 1,
                                              [NI_DECLS] = j->symbol_count * sizeof(ni_decl_t),
                                              [NI_BY_SCOPE] = symbols,
                                              [NI_NAME_FILES] = names + 4ull * j->word_count + 4,
                                              [NI_POSTINGS] = 4 * j->local_name_count,
                                              [NI_TOKENS] = 2 * j->token_count,
                                              [NI_LINES] = j->line_count,
                                              [NI_LOCAL_NAMES] = 4 * j->local_name_count,
                                              [NI_LINKS] = j->link_count * sizeof(ni_link_t),
                                              [NI_MODULES] = j->b->module_bytes,
                                              [NI_FORCED] = j->forced_count * sizeof(ni_forced_t)};
    if (j->local_name_count >= UINT32_MAX) {
        return false;
    }
    w->shared = in_memory && j->old && j->old->shared.section ? &j->old->shared : NULL;
    if (!w->shared || !lay_out_shared(w, path, &head, sizes)) {
        w->shared = NULL;
        uint64_t end = sizeof(head);
        for (int i = 0; i < NI_SECTION_COUNT; i++) {
            head.span[i].offset = (end + NI_ALIGN - 1) / NI_ALIGN * NI_ALIGN;
            head.span[i].size = sizes[i];
            end = head.span[i].offset + sizes[i];
        }
        head.file_size = end + CBM_NM_READABLE;
        if (!(in_memory ? ni_output_open_memory(&w->out, path, head.file_size, NULL, 0)
                        : ni_output_open(&w->out, path, head.file_size))) {
            return false;
        }
    }
    memcpy(w->out.base, &head, sizeof(head));
    return true;
}

static void write_lengths(const ni_join_t *j, uint32_t first, uint32_t count, ni_length_t *next) {
    uint64_t text = 0;
    for (uint32_t i = 0; i < count; i++) {
        const ni_name_row_t *name = &j->names[first + i];
        if (i == 0 || name->len != name[-1].len) {
            *next++ = (ni_length_t){name->len, i, text};
        }
        text += name->len;
    }
    *next = (ni_length_t){0, count, text};
}

static void write_langs(writer_t *w) {
    const cbm_name_builder_t *b = w->join.b;
    ni_lang_t *langs = section(w, NI_LANGS);
    for (uint32_t i = 0; i < b->lang_count; i++) {
        langs[ni_lang_place(b, i)] = b->langs[i];
    }
}

static void write_small_sections(writer_t *w) {
    const ni_join_t *j = &w->join;
    char *root = section(w, NI_ROOT);
    memcpy(root, j->b->root, strlen(j->b->root) + 1);
    memcpy(root + strlen(j->b->root) + 1, project_of(j), strlen(project_of(j)) + 1);
    write_langs(w);
    write_lengths(j, 0, j->name_count, section(w, NI_LENGTHS));
    write_lengths(j, j->name_count, j->word_count, section(w, NI_WORD_LENGTHS));
    memcpy(section(w, NI_SCOPES), j->scopes, j->scope_count * sizeof(ni_scope_t));
    if (j->b->module_bytes) {
        memcpy(section(w, NI_MODULES), j->b->modules, j->b->module_bytes);
    }
    memcpy(section(w, NI_FORCED), j->forced, j->forced_count * sizeof(ni_forced_t));
}

/* ---- file by file ---- */

/* Where the data of a file is: in the shard that scanned it, or in the old index. */
typedef struct {
    const ni_decl_t *decls;
    const uint16_t *tokens;
    const uint8_t *lines;
    const uint32_t *local_names;
} file_source_t;

static file_source_t source_of(const ni_join_t *j, const ni_file_row_t *row) {
    const ni_new_file_t *in = row->in;
    if (in->taken_over) {
        return (file_source_t){j->old->decls + in->first, j->old->tokens + in->tokens, j->old->lines + in->lines,
                               j->old->local_names + in->names};
    }
    const ni_shard_t *s = &j->b->shards[row->shard];
    return (file_source_t){s->symbols + in->first, s->tokens + in->tokens, s->lines + in->lines,
                           s->local_names + in->names};
}

static void write_decls(writer_t *w, uint32_t file, const ni_decl_t *from) {
    const ni_join_t *j = &w->join;
    const ni_file_row_t *row = &j->files[file];
    const ni_file_t *placed = &j->placed[file];
    const uint32_t *names = ni_names_of(j, row), *scopes = ni_scopes_of(j, row);
    uint32_t parents_from = row->in->taken_over ? row->in->first : 0;
    ni_decl_t *to = (ni_decl_t *)section(w, NI_DECLS) + placed->first;
    for (uint32_t i = 0; i < placed->count; i++) {
        ni_decl_t d = from[i];
        d.name = names[d.name];
        d.file = file;
        d.parent = d.parent == NI_NO_ID ? NI_NO_ID : d.parent - parents_from + placed->first;
        d.shown = scopes[d.shown];
        d.scope = scopes[d.scope];
        d.inner = scopes[d.inner];
        to[i] = d;
        ni_count_fame(row->in, &d, &w->fame[d.name]);
    }
}

static void write_links(writer_t *w, uint32_t file) {
    const ni_join_t *j = &w->join;
    const ni_file_row_t *row = &j->files[file];
    const uint32_t *names = ni_names_of(j, row);
    const uint32_t *fresh = j->b->shards[row->shard].links;
    ni_link_t *to = (ni_link_t *)section(w, NI_LINKS) + j->placed[file].links;
    for (uint32_t i = 0; i < row->in->link_count; i++) {
        uint64_t from = row->in->links + i;
        to[i] = (ni_link_t){names[row->in->taken_over ? j->old->links[from].name : fresh[from]], NI_NO_ID};
    }
}

static void write_file(writer_t *w, uint32_t file) {
    const ni_join_t *j = &w->join;
    const ni_file_row_t *row = &j->files[file];
    ni_file_t *placed = &j->placed[file];
    file_source_t from = source_of(j, row);
    ni_rank_file(row->in, j->b->project);
    placed->flags = row->in->flags;
    memcpy((char *)section(w, NI_PATHS) + placed->path, row->in->path, strlen(row->in->path) + 1);
    write_decls(w, file, from.decls);
    write_links(w, file);
    bool in_place = w->shared && placed->tokens < w->shared->token_count;
    if (placed->token_count && !in_place) {
        memcpy((uint16_t *)section(w, NI_TOKENS) + placed->tokens, from.tokens, placed->token_count * sizeof(uint16_t));
    }
    in_place = w->shared && placed->lines < w->shared->line_count;
    if (placed->line_count && !in_place) {
        memcpy((uint8_t *)section(w, NI_LINES) + placed->lines, from.lines, placed->line_count);
    }
    const uint32_t *names = ni_names_of(j, row);
    uint32_t *local_names = (uint32_t *)section(w, NI_LOCAL_NAMES) + placed->names;
    uint32_t *files_of = section(w, NI_NAME_FILES);
    for (uint32_t i = 0; i < placed->name_count; i++) {
        uint32_t name = local_names[i] = names[from.local_names[i]];
        __atomic_fetch_add(&files_of[name + 1], 1, __ATOMIC_RELAXED);
    }
}

static void write_files(int chunk, void *ctx) {
    writer_t *w = ctx;
    uint32_t end = chunk_end(chunk, FILE_CHUNK, w->join.file_count);
    for (uint32_t i = (uint32_t)chunk * FILE_CHUNK; i < end; i++) {
        write_file(w, i);
    }
}

/* ---- the files of each name ---- */

static void add_postings(int chunk, void *ctx) {
    writer_t *w = ctx;
    const uint32_t *local_names = section(w, NI_LOCAL_NAMES);
    uint32_t *postings = section(w, NI_POSTINGS);
    uint32_t end = chunk_end(chunk, FILE_CHUNK, w->join.file_count);
    for (uint32_t i = (uint32_t)chunk * FILE_CHUNK; i < end; i++) {
        const ni_file_t *file = &w->join.placed[i];
        for (uint32_t k = 0; k < file->name_count; k++) {
            uint32_t name = local_names[file->names + k];
            postings[__atomic_fetch_add(&w->cursor[name], 1, __ATOMIC_RELAXED)] = i;
        }
    }
}

static int compare_ids(const void *left, const void *right) {
    uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return a < b ? -1 : a > b;
}

static void sort_ids(uint32_t *ids, uint32_t count) {
    enum { FEW = 16 };
    if (count > FEW) {
        qsort(ids, count, sizeof(*ids), compare_ids);
        return;
    }
    for (uint32_t i = 1; i < count; i++) {
        uint32_t id = ids[i], k = i;
        for (; k && ids[k - 1] > id; k--) {
            ids[k] = ids[k - 1];
        }
        ids[k] = id;
    }
}

static void sort_postings(int chunk, void *ctx) {
    writer_t *w = ctx;
    const uint32_t *files_of = section(w, NI_NAME_FILES);
    uint32_t *postings = section(w, NI_POSTINGS);
    uint32_t end = chunk_end(chunk, NAME_CHUNK, w->join.name_count + w->join.word_count);
    for (uint32_t i = (uint32_t)chunk * NAME_CHUNK; i < end; i++) {
        sort_ids(postings + files_of[i], files_of[i + 1] - files_of[i]);
    }
}

static bool write_postings(writer_t *w) {
    uint32_t names = w->join.name_count + w->join.word_count;
    uint32_t *files_of = section(w, NI_NAME_FILES);
    w->cursor = malloc((names + 1ull) * sizeof(*w->cursor));
    if (!w->cursor) {
        return false;
    }
    for (uint32_t i = 0; i < names; i++) {
        files_of[i + 1] += files_of[i];
    }
    memcpy(w->cursor, files_of, names * sizeof(*files_of));
    cbm_pool_for(chunks(w->join.file_count, FILE_CHUNK), 0, add_postings, w);
    cbm_pool_for(chunks(names, NAME_CHUNK), 0, sort_postings, w);
    return true;
}

static int compare_keys(const void *left, const void *right) {
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return a < b ? -1 : a > b;
}

/* ---- the groups: symbols by name ---- */

static uint32_t symbol_part_of(const ni_join_t *j, uint32_t name) {
    return (uint32_t)((uint64_t)name * SYMBOL_PARTS / j->name_count);
}

static void count_symbols(int chunk, void *ctx) {
    writer_t *w = ctx;
    const ni_decl_t *decls = section(w, NI_DECLS);
    uint32_t end = chunk_end(chunk, SYMBOL_CHUNK, w->join.symbol_count);
    for (uint32_t i = (uint32_t)chunk * SYMBOL_CHUNK; i < end; i++) {
        w->parts[chunk][symbol_part_of(&w->join, decls[i].name)]++;
    }
}

static ni_new_name_t text_of(const ni_join_t *j, uint32_t name) {
    return (ni_new_name_t){.text = j->names[name].text, .len = j->names[name].len};
}

static symbol_row_t symbol_row(const writer_t *w, const ni_decl_t *d, uint32_t number) {
    const ni_join_t *j = &w->join;
    ni_new_name_t name = text_of(j, d->name);
    uint32_t outer = d->shown ? j->scopes[d->shown].name : 0;
    ni_new_name_t scope = d->shown ? text_of(j, outer) : name;
    uint32_t order = ni_rank_symbol(j->files[d->file].in, d, &name, d->shown ? &scope : NULL, &w->fame[d->name],
                                    d->shown ? &w->fame[outer] : NULL);
    return (symbol_row_t){(uint64_t)d->name << 32 | order, d->file, d->line, number};
}

static void place_symbols(int chunk, void *ctx) {
    writer_t *w = ctx;
    const ni_decl_t *decls = section(w, NI_DECLS);
    uint32_t end = chunk_end(chunk, SYMBOL_CHUNK, w->join.symbol_count);
    for (uint32_t i = (uint32_t)chunk * SYMBOL_CHUNK; i < end; i++) {
        w->symbols[w->parts[chunk][symbol_part_of(&w->join, decls[i].name)]++] = symbol_row(w, &decls[i], i);
    }
}

static int compare_symbols(const void *left, const void *right) {
    const symbol_row_t *a = left, *b = right;
    if (a->order != b->order) {
        return a->order < b->order ? -1 : 1;
    }
    if (a->file != b->file) {
        return a->file < b->file ? -1 : 1;
    }
    return a->line != b->line ? (a->line < b->line ? -1 : 1) : a->decl < b->decl ? -1 : a->decl > b->decl;
}

static bool sort_symbols(writer_t *w) {
    uint32_t count = w->join.symbol_count;
    int chunk_count = chunks(count, SYMBOL_CHUNK);
    w->symbols = malloc((count + 1ull) * sizeof(*w->symbols));
    w->parts = calloc((size_t)chunk_count + 1, sizeof(*w->parts));
    if (!w->symbols || !w->parts) {
        return false;
    }
    cbm_pool_for(chunk_count, 0, count_symbols, w);
    uint32_t next = 0;
    for (int part = 0; part < SYMBOL_PARTS; part++) {
        w->symbol_first[part] = next;
        for (int i = 0; i < chunk_count; i++) {
            uint32_t here = w->parts[i][part];
            w->parts[i][part] = next;
            next += here;
        }
    }
    w->symbol_first[SYMBOL_PARTS] = next;
    cbm_pool_for(chunk_count, 0, place_symbols, w);
    return true;
}

/* Overloads and the like: from the third one on in the same scope of the same file, and for a namespace, which is
 * opened again and again, in any file. Such symbols are listed behind the better places. Rows of one rank and file
 * stand together, so a short look back is enough. */
static bool is_repeat(const symbol_row_t *rows, const ni_decl_t *decls, uint32_t i) {
    int same = 0;
    const ni_decl_t *own = &decls[rows[i].decl];
    bool any_file = own->kind == CBM_SYM_NAMESPACE;
    for (uint32_t k = 1; k <= REPEAT_LOOKBACK && k <= i && same < REPEATS_SHOWN; k++) {
        const symbol_row_t *row = &rows[i - k];
        if (row->order != rows[i].order || (!any_file && row->file != rows[i].file)) {
            break;
        }
        same += decls[row->decl].shown == own->shown;
    }
    return same >= REPEATS_SHOWN;
}

static void write_symbols(writer_t *w, uint32_t first, uint32_t end) {
    const ni_decl_t *decls = section(w, NI_DECLS);
    uint32_t *file = section(w, NI_SYM_FILE);
    uint32_t *scope = section(w, NI_SYM_SCOPE);
    uint32_t *line = section(w, NI_SYM_LINE);
    uint32_t *end_line = section(w, NI_SYM_END);
    uint32_t *meta = section(w, NI_SYM_META);
    uint16_t *order = section(w, NI_SYM_ORDER);
    const symbol_row_t *rows = w->symbols + first;
    for (uint32_t i = 0; i < end - first; i++) {
        const ni_decl_t *d = &decls[rows[i].decl];
        file[first + i] = d->file;
        scope[first + i] = d->shown;
        line[first + i] = d->line;
        end_line[first + i] = d->end_line;
        meta[first + i] = ni_meta(d->flags, d->kind) | (is_repeat(rows, decls, i) ? NI_META_REPEAT : 0);
        order[first + i] = (uint16_t)rows[i].order;
    }
}

/* The declarations of one group for NI_BY_SCOPE. `keys` has room for them. */
static void write_by_scope(writer_t *w, uint32_t first, uint32_t end, uint64_t *keys) {
    const ni_decl_t *decls = section(w, NI_DECLS);
    uint32_t *out = (uint32_t *)section(w, NI_BY_SCOPE) + first;
    uint32_t count = end - first;
    /* A key has room for the scope, the forward mark and a number below 2^31: so numbers of declarations fit. */
    for (uint32_t i = 0; i < count; i++) {
        uint32_t decl = w->symbols[first + i].decl;
        keys[i] = (uint64_t)decls[decl].scope << 32 | (decls[decl].flags & CBM_SYMF_FORWARD ? 1u << 31 : 0) | decl;
    }
    if (count > 1) {
        qsort(keys, count, sizeof(*keys), compare_keys);
    }
    for (uint32_t i = 0; i < count; i++) {
        out[i] = (uint32_t)keys[i] & INT32_MAX;
    }
}

/* One range of names with all their symbols. */
static void write_part(int part, void *ctx) {
    writer_t *w = ctx;
    const ni_join_t *j = &w->join;
    uint32_t symbol = w->symbol_first[part];
    uint32_t end = w->symbol_first[part + 1];
    uint64_t *keys = malloc((end - symbol + 1ull) * sizeof(*keys));
    if (!keys) {
        w->join.failed = true;
        return;
    }
    if (end > symbol) {
        qsort(w->symbols + symbol, end - symbol, sizeof(*w->symbols), compare_symbols);
        write_symbols(w, symbol, end);
    }
    uint64_t *letters = section(w, NI_LETTERS);
    char *text = section(w, NI_TEXT);
    uint32_t *groups = section(w, NI_GROUPS);
    uint32_t *visible = section(w, NI_VISIBLE);
    uint32_t *kinds = section(w, NI_KINDS);
    const ni_decl_t *decls = section(w, NI_DECLS);
    /* The names with symbol_part_of(name) == part. */
    uint32_t name = (uint32_t)(((uint64_t)part * j->name_count + SYMBOL_PARTS - 1) / SYMBOL_PARTS);
    uint32_t last = (uint32_t)(((uint64_t)(part + 1) * j->name_count + SYMBOL_PARTS - 1) / SYMBOL_PARTS);
    const ni_length_t *length = section(w, NI_LENGTHS);
    while (name < last && length[1].first <= name) {
        length++;
    }
    for (; name < last; name++) {
        length += length[1].first == name;
        const ni_name_row_t *row = &j->names[name];
        letters[name] = cbm_name_letters(row->text, row->len);
        memcpy(text + length->text + (uint64_t)(name - length->first) * row->len, row->text, row->len);
        uint32_t first = groups[name] = symbol;
        for (; symbol < end && w->symbols[symbol].order >> 32 == name; symbol++) {
            kinds[name] |= 1u << decls[w->symbols[symbol].decl].kind;
            visible[name] += ni_order_step((uint32_t)w->symbols[symbol].order) < NI_STEP_FORWARD;
        }
        write_by_scope(w, first, symbol, keys);
    }
    free(keys);
}

static void write_words(int chunk, void *ctx) {
    writer_t *w = ctx;
    const ni_join_t *j = &w->join;
    const ni_header_t *head = (const ni_header_t *)(const void *)w->out.base;
    uint32_t word = (uint32_t)chunk * NAME_CHUNK, end = chunk_end(chunk, NAME_CHUNK, j->word_count);
    const ni_length_t *lengths = section(w, NI_WORD_LENGTHS);
    const ni_length_t *l = &lengths[ni_find_in_lengths(lengths, head->word_lengths, word)];
    char *text = section(w, NI_WORD_TEXT);
    for (; word < end; word++) {
        l += l[1].first == word;
        memcpy(text + l->text + (uint64_t)(word - l->first) * l->len, j->names[j->name_count + word].text, l->len);
    }
}

/* ---- all of it ---- */

/* Their contents are in the new file. */
static void free_piles(int shard, void *ctx) {
    ni_shard_free_piles(&((writer_t *)ctx)->join.b->shards[shard], NI_PILE_SYMBOLS, NI_PILE_LINKS);
}

static bool write_index(writer_t *w) {
    ni_join_t *j = &w->join;
    write_small_sections(w);
    cbm_pool_for(chunks(j->file_count, FILE_CHUNK), 0, write_files, w);
    memcpy(section(w, NI_FILES), j->placed, j->file_count * sizeof(*j->placed));
    cbm_pool_for(j->shards, 0, free_piles, w);
    if (!ni_resolve_links(j, section(w, NI_LINKS)) ||
        !ni_exclude_included(j, section(w, NI_FILES), section(w, NI_LINKS)) || !write_postings(w)) {
        return false;
    }
    cbm_pool_for(chunks(j->word_count, NAME_CHUNK), 0, write_words, w);
    if (j->name_count) {
        if (!sort_symbols(w)) {
            return false;
        }
        cbm_pool_for(SYMBOL_PARTS, 0, write_part, w);
    }
    ((uint32_t *)section(w, NI_GROUPS))[j->name_count] = j->symbol_count;
    ni_header_t *head = (ni_header_t *)(void *)w->out.base;
    head->body = w->out.region.base ? 0 : ni_body_checksum(head, w->out.base); /* nobody checks a version in memory */
    head->checksum = ni_checksum(head, w->out.base);
    return !j->failed;
}

typedef struct {
    bool in_memory;
    uint64_t file, changed; /* see cbm_name_builder_finish_in_memory() */
} goal_t;

static bool finish(cbm_name_builder_t *b, const char *path, goal_t goal) {
    writer_t *w = b && path ? calloc(1, sizeof(*w)) : NULL;
    if (!w) {
        return false;
    }
    ni_join_t *j = &w->join;
    bool done = ni_join_begin(j, b) && ni_join_files(j) && ni_join_names(j) && ni_join_scopes(j) && ni_join_modules(j);
    w->fame = done ? calloc(j->name_count + 1ull, sizeof(*w->fame)) : NULL;
    done = w->fame && lay_out(w, path, goal.in_memory) && write_index(w) &&
           (goal.in_memory ? ni_output_publish_memory(&w->out, goal.file, goal.changed, w->shared)
                           : ni_output_publish(&w->out));
    ni_output_drop(&w->out);
    ni_join_end(j);
    free(w->fame);
    free(w->symbols);
    free(w->parts);
    free(w->cursor);
    free(w);
    return done;
}

bool cbm_name_builder_finish(cbm_name_builder_t *b, const char *path) {
    bool done = finish(b, path, (goal_t){0});
    if (done) {
        cbm_name_index_forget(path);
    }
    return done;
}

bool cbm_name_builder_finish_in_memory(cbm_name_builder_t *b, const char *path, uint64_t file, uint64_t changed) {
    return finish(b, path, (goal_t){true, file, changed});
}
