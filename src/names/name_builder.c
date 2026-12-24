/* Collects symbols. Every shard belongs to one thread and has its own tables of names and scopes; name_write.c joins
 * them. */
#include "names/name_internal.h"

#include "lang/name_hash.h"

#include <xmmintrin.h>

enum { UNKNOWN = 0xFFFFFFFFu, PENDING = 0xFFFFFFFEu, MAX_PARENT_JUMPS = 64, PREFETCH = 8 };

/* Room for `count` more elements at the end of a pile; NULL when out of memory. */
static void *add_to(ni_shard_t *s, ni_pile_id_t pile, uint64_t count, size_t size) {
    void *place = ni_pile_add(&s->piles[pile], count * size);
    s->failed |= !place;
    return place;
}

static const char *add_text(ni_shard_t *s, const char *text, size_t len) {
    char *copy = add_to(s, NI_PILE_TEXT, len + 1, 1);
    if (copy) {
        memcpy(copy, text, len);
        copy[len] = '\0';
    }
    return copy;
}

static void *new_table(uint64_t bytes) {
    return VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

static void free_table(void *table) {
    if (table) {
        VirtualFree(table, 0, MEM_RELEASE);
    }
}

/* Doubles a hash table when it is half full. */
static bool grow_slots(ni_shard_t *s, ni_slot_t **slots, uint32_t *slot_count, uint32_t used) {
    if (used < *slot_count / 2) {
        return true;
    }
    uint32_t count = *slot_count ? *slot_count * 2 : 4096;
    ni_slot_t *grown = count ? new_table(count * sizeof(*grown)) : NULL;
    if (!grown) {
        s->failed = true;
        return false;
    }
    for (uint32_t i = 0; i < *slot_count; i++) {
        if ((*slots)[i].number) {
            uint32_t slot = (uint32_t)(*slots)[i].hash & (count - 1);
            while (grown[slot].number) {
                slot = (slot + 1) & (count - 1);
            }
            grown[slot] = (*slots)[i];
        }
    }
    free_table(*slots);
    *slots = grown;
    *slot_count = count;
    return true;
}

/* The slot with the hash, or the empty one where it belongs. Equal hashes count as equal keys: among a few million of
 * them that is wrong once in many million indexes. */
static ni_slot_t *find_slot(ni_slot_t *slots, uint32_t slot_count, uint64_t hash) {
    uint32_t slot = (uint32_t)hash & (slot_count - 1);
    while (slots[slot].number && slots[slot].hash != hash) {
        slot = (slot + 1) & (slot_count - 1);
    }
    return &slots[slot];
}

/* `symbol`: see ni_new_name_t. */
static uint32_t intern_hashed(ni_shard_t *s, const char *text, size_t len, uint64_t hash, bool symbol) {
    if (!grow_slots(s, &s->name_slots, &s->name_slot_count, s->name_count)) {
        return UNKNOWN;
    }
    ni_slot_t *slot = find_slot(s->name_slots, s->name_slot_count, hash);
    if (slot->number) {
        if (symbol) {
            s->names[slot->number - 1].symbol = true;
        }
        return slot->number - 1;
    }
    const char *copy = add_text(s, text, len);
    ni_new_name_t *name = add_to(s, NI_PILE_NAMES, 1, sizeof(*name));
    if (!copy || !name) {
        return UNKNOWN;
    }
    *name = (ni_new_name_t){hash, copy, (uint32_t)len, symbol};
    *slot = (ni_slot_t){hash, ++s->name_count};
    return s->name_count - 1;
}

/* Of a symbol or a scope. */
static uint32_t intern_name(ni_shard_t *s, const char *text, size_t len) {
    len = len < NI_MAX_NAME ? len : NI_MAX_NAME;
    return intern_hashed(s, text, len, cbm_name_hash(text, len, false), true);
}

static uint32_t intern_scope(ni_shard_t *s, uint32_t parent, uint32_t name) {
    uint32_t depth = s->scopes[parent].depth + 1;
    if (name == UNKNOWN || depth > NI_MAX_DEPTH ||
        !grow_slots(s, &s->scope_slots, &s->scope_slot_count, s->scope_count)) {
        return parent;
    }
    /* Multiplied by an odd number: no two scopes have the same. */
    uint64_t hash = (((uint64_t)parent << 32 | name) + 1) * 0x9E3779B97F4A7C15ull;
    hash ^= hash >> 32;
    ni_slot_t *slot = find_slot(s->scope_slots, s->scope_slot_count, hash);
    if (!slot->number) {
        ni_new_scope_t *scope = add_to(s, NI_PILE_SCOPES, 1, sizeof(*scope));
        if (!scope) {
            return parent;
        }
        *scope = (ni_new_scope_t){parent, name, depth};
        *slot = (ni_slot_t){hash, ++s->scope_count};
    }
    return slot->number - 1;
}

/* ---- scopes written in the source: "A::B<int, C::D>" ---- */

static size_t separator_at(const char *text, size_t len, const char *separator) {
    size_t n = strlen(separator);
    if (len >= n && n && memcmp(text, separator, n) == 0) {
        return n;
    }
    return len >= 2 && text[0] == ':' && text[1] == ':' ? 2 : 0;
}

static bool is_blank(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* The name of a scope without template arguments: TArray<T>::Add and Add inside TArray share it. */
static uint32_t push_scope(ni_shard_t *s, uint32_t parent, const char *text, size_t len) {
    while (len && is_blank(*text)) {
        text++;
        len--;
    }
    const char *arguments = len ? memchr(text + 1, '<', len - 1) : NULL;
    if (arguments && !(len > 8 && memcmp(text, "operator", 8) == 0)) {
        len = (size_t)(arguments - text);
    }
    while (len && is_blank(text[len - 1])) {
        len--;
    }
    return len ? intern_scope(s, parent, intern_name(s, text, len)) : parent;
}

static uint32_t push_scopes(ni_shard_t *s, uint32_t scope, const char *text, size_t len, const char *separator) {
    size_t from = 0;
    int nesting = 0;
    for (size_t i = 0; i < len;) {
        size_t n = nesting ? 0 : separator_at(text + i, len - i, separator);
        if (n) {
            scope = push_scope(s, scope, text + from, i - from);
            from = i + n;
        } else {
            nesting += text[i] == '<' ? 1 : text[i] == '>' && nesting ? -1 : 0;
        }
        i += n ? n : 1;
    }
    return push_scope(s, scope, text + from, len - from);
}

/* "A::B" as the name of a namespace: returns the length of "A::". */
static size_t namespace_path(const cbm_symbol_t *symbol, const char *separator) {
    size_t from = 0;
    for (size_t i = 0; symbol->kind == CBM_SYM_NAMESPACE && i < symbol->name_len; i++) {
        size_t n = separator_at(symbol->name + i, symbol->name_len - i, separator);
        from = n ? i + n : from;
    }
    return from;
}

/* A symbol has two scopes. The groups show every parent, as in "EColor::Red". The declarations have the one where a
 * program finds the name: only types and namespaces have members, and those of a plain enum are visible around it. */
typedef struct {
    ni_shard_t *shard;
    const cbm_symbol_t *symbols;
    uint32_t count;
    const char *separator;
    const cbm_token_sink_t *tokens; /* or NULL */
    bool lookup;                    /* the second one */
    uint32_t *own, *inner;          /* results */
} scoping_t;

static bool has_members(uint8_t kind) {
    return kind == CBM_SYM_NAMESPACE || (kind >= CBM_SYM_CLASS && kind <= CBM_SYM_ENUM) || kind == CBM_SYM_DELEGATE ||
           kind == CBM_SYM_TEST;
}

static uint32_t inner_scope(const scoping_t *c, uint32_t i, int jumps);

/* The scope a symbol is in. */
static uint32_t own_scope(const scoping_t *c, uint32_t i, int jumps) {
    ni_shard_t *s = c->shard;
    const cbm_symbol_t *symbol = &c->symbols[i];
    if (c->own[i] == PENDING || jumps > MAX_PARENT_JUMPS) {
        return 0; /* the parents form a circle */
    }
    if (c->own[i] == UNKNOWN) {
        c->own[i] = PENDING;
        uint32_t parent = symbol->parent >= 0 ? (uint32_t)symbol->parent : UNKNOWN;
        bool open = c->lookup && c->tokens && parent < c->count && (c->tokens->places[parent].marks & CBM_PLACE_OPEN);
        uint32_t scope = parent >= c->count ? 0
                         : open             ? own_scope(c, parent, jumps + 1)
                                            : inner_scope(c, parent, jumps + 1);
        if (symbol->qualifier) {
            scope = push_scopes(s, scope, symbol->qualifier, symbol->qualifier_len, c->separator);
        }
        c->own[i] = push_scopes(s, scope, symbol->name, namespace_path(symbol, c->separator), c->separator);
    }
    return c->own[i];
}

/* The scope a symbol opens for its children. */
static uint32_t inner_scope(const scoping_t *c, uint32_t i, int jumps) {
    if (c->inner[i] == UNKNOWN) {
        const cbm_symbol_t *symbol = &c->symbols[i];
        uint32_t scope = own_scope(c, i, jumps);
        size_t skip = namespace_path(symbol, c->separator);
        bool opens = symbol->name && (!c->lookup || has_members(symbol->kind));
        c->inner[i] = opens ? push_scope(c->shard, scope, symbol->name + skip, symbol->name_len - skip) : scope;
    }
    return c->inner[i];
}

/* ---- public ---- */

static bool init_shard(ni_shard_t *s) {
    for (int i = 0; i < NI_PILE_COUNT; i++) {
        if (!ni_pile_init(&s->piles[i])) {
            return false;
        }
    }
    s->names = (void *)s->piles[NI_PILE_NAMES].data;
    s->scopes = (void *)s->piles[NI_PILE_SCOPES].data;
    s->files = (void *)s->piles[NI_PILE_FILES].data;
    s->symbols = (void *)s->piles[NI_PILE_SYMBOLS].data;
    s->tokens = (void *)s->piles[NI_PILE_TOKENS].data;
    s->lines = (void *)s->piles[NI_PILE_LINES].data;
    s->local_names = (void *)s->piles[NI_PILE_LOCAL_NAMES].data;
    s->links = (void *)s->piles[NI_PILE_LINKS].data;
    if (!add_to(s, NI_PILE_SCOPES, 1, sizeof(*s->scopes))) {
        return false;
    }
    s->scopes[0] = (ni_new_scope_t){0, UNKNOWN, 0};
    s->scope_count = 1;
    return true;
}

cbm_name_builder_t *cbm_name_builder_new(int shards, const char *root) {
    cbm_name_builder_t *b = calloc(1, sizeof(*b));
    if (!b || shards < 1) {
        free(b);
        return NULL;
    }
    b->shard_count = shards;
    b->root = _strdup(root ? root : "");
    b->shards = calloc((size_t)shards, sizeof(*b->shards));
    InitializeSRWLock(&b->lang_lock);
    bool done = b->root && b->shards;
    for (int i = 0; done && i < shards; i++) {
        done = init_shard(&b->shards[i]);
    }
    if (!done) {
        cbm_name_builder_free(b);
        return NULL;
    }
    return b;
}

void ni_shard_free_tables(ni_shard_t *s) {
    free_table(s->name_slots);
    free_table(s->scope_slots);
    s->name_slots = s->scope_slots = NULL;
    uint32_t **const arrays[] = {&s->own_scope, &s->inner_scope, &s->own_place, &s->inner_place, &s->stored};
    for (int i = 0; i < 5; i++) {
        free(*arrays[i]);
        *arrays[i] = NULL;
    }
    s->failed = true; /* it cannot take more files */
}

void ni_shard_free_piles(ni_shard_t *s, ni_pile_id_t first, ni_pile_id_t last) {
    for (int i = (int)first; i <= (int)last; i++) {
        ni_pile_free(&s->piles[i]);
    }
}

void cbm_name_builder_free(cbm_name_builder_t *b) {
    if (!b) {
        return;
    }
    for (int i = 0; b->shards && i < b->shard_count; i++) {
        ni_shard_free_tables(&b->shards[i]);
        ni_shard_free_piles(&b->shards[i], 0, NI_PILE_COUNT - 1);
    }
    free(b->shards);
    free(b->root);
    free(b->project);
    free(b->modules);
    free(b);
}

static int32_t intern_lang(cbm_name_builder_t *b, const char *name, const char *separator) {
    int32_t found = NI_NONE;
    AcquireSRWLockExclusive(&b->lang_lock);
    for (uint32_t i = 0; i < b->lang_count && found < 0; i++) {
        found = strncmp(b->langs[i].name, name, sizeof(b->langs[i].name) - 1) == 0 ? (int32_t)i : NI_NONE;
    }
    if (found < 0 && b->lang_count < NI_MAX_LANGS) {
        found = (int32_t)b->lang_count++;
        ni_lang_t *lang = &b->langs[found]; /* zeroed, so the copies end with a zero */
        strncpy(lang->name, name, sizeof(lang->name) - 1);
        strncpy(lang->separator, separator && *separator ? separator : "::", sizeof(lang->separator) - 1);
    }
    ReleaseSRWLockExclusive(&b->lang_lock);
    return found;
}

static ni_shard_t *begin_file(cbm_name_builder_t *b, int shard, const char *path) {
    if (!b || shard < 0 || shard >= b->shard_count || !path) {
        return NULL;
    }
    return b->shards[shard].failed ? NULL : &b->shards[shard];
}

static bool end_file(ni_shard_t *s, ni_new_file_t file, const char *path) {
    file.path = add_text(s, path, strlen(path));
    ni_new_file_t *entry = add_to(s, NI_PILE_FILES, 1, sizeof(*entry));
    if (s->failed) {
        return false;
    }
    *entry = file;
    s->file_count++;
    return true;
}

static bool reserve_per_symbol(ni_shard_t *s, uint32_t count) {
    uint32_t **const arrays[] = {&s->own_scope, &s->inner_scope, &s->own_place, &s->inner_place, &s->stored};
    if (count <= s->per_symbol_cap) {
        return true;
    }
    uint32_t cap = count < 1024 ? 1024 : count + count / 2;
    for (int i = 0; i < 5; i++) {
        free(*arrays[i]);
        *arrays[i] = malloc(cap * sizeof(uint32_t));
        s->failed |= !*arrays[i];
    }
    s->per_symbol_cap = s->failed ? 0 : cap;
    return !s->failed;
}

/* The parent among the stored symbols, counted from the first one of the file. Always before its members, so that the
 * way up ends. */
static uint32_t stored_parent(const ni_shard_t *s, const cbm_symbol_t *symbols, uint32_t count, uint32_t i) {
    int32_t parent = symbols[i].parent;
    for (int jumps = 0; parent >= 0 && (uint32_t)parent < count && jumps < MAX_PARENT_JUMPS; jumps++) {
        if (s->stored[parent] != UNKNOWN) {
            return s->stored[parent] < s->stored[i] ? s->stored[parent] : NI_NO_ID;
        }
        parent = symbols[parent].parent;
    }
    return NI_NO_ID;
}

/* Returns how many have a name, or UNKNOWN when out of memory. */
static uint32_t add_symbols(ni_shard_t *s, const cbm_symbol_t *symbols, uint32_t count, const char *separator,
                            const cbm_token_sink_t *tokens) {
    if (!reserve_per_symbol(s, count)) {
        return UNKNOWN;
    }
    uint32_t stored = 0;
    for (uint32_t i = 0; i < count; i++) { /* unnamed: nothing to find, its children keep its scope */
        bool named = symbols[i].name && symbols[i].name_len > namespace_path(&symbols[i], separator);
        s->stored[i] = named ? stored++ : UNKNOWN;
        s->own_scope[i] = s->inner_scope[i] = s->own_place[i] = s->inner_place[i] = UNKNOWN;
    }
    ni_decl_t *out = add_to(s, NI_PILE_SYMBOLS, stored, sizeof(*out));
    if (!out || stored > UINT32_MAX - s->symbol_count) {
        s->failed = true;
        return UNKNOWN;
    }
    const scoping_t shown = {s, symbols, count, separator, tokens, false, s->own_scope, s->inner_scope};
    const scoping_t found = {s, symbols, count, separator, tokens, true, s->own_place, s->inner_place};
    for (uint32_t i = 0; i < count; i++) {
        const cbm_symbol_t *in = &symbols[i];
        if (s->stored[i] == UNKNOWN) {
            continue;
        }
        size_t skip = namespace_path(in, separator);
        cbm_token_place_t none = {NI_NO_ID, NI_NO_ID, NI_NO_ID, NI_NO_ID, 0};
        const cbm_token_place_t *place = tokens ? &tokens->places[i] : &none;
        *out++ = (ni_decl_t){.name = intern_name(s, in->name + skip, in->name_len - skip),
                             .parent = stored_parent(s, symbols, count, i),
                             .shown = own_scope(&shown, i, 0),
                             .scope = own_scope(&found, i, 0),
                             .inner = inner_scope(&found, i, 0),
                             .line = in->line,
                             .end_line = in->end_line,
                             .name_token = place->name,
                             .decl_token = place->decl,
                             .body_token = place->body,
                             .end_token = place->end,
                             .flags = in->flags,
                             .kind = in->kind,
                             .marks = place->marks};
    }
    return stored;
}

/* Copies `count` elements to a pile and returns where they start there. */
static uint64_t copy_to(ni_shard_t *s, ni_pile_id_t pile, const void *from, uint32_t count, size_t size) {
    uint64_t start = s->piles[pile].used / size;
    void *to = add_to(s, pile, count, size);
    if (to && count) {
        memcpy(to, from, count * size);
    }
    return start;
}

static void add_tokens(ni_shard_t *s, const cbm_token_sink_t *tokens, ni_new_file_t *file) {
    file->marks = NI_FILE_TOKENS | (tokens->truncated ? NI_FILE_TRUNCATED : 0);
    file->token_count = tokens->count;
    file->line_count = tokens->line_count;
    file->name_count = tokens->name_count;
    file->link_count = tokens->link_count;
    file->tokens = copy_to(s, NI_PILE_TOKENS, tokens->tokens, tokens->count, sizeof(*tokens->tokens));
    file->lines = copy_to(s, NI_PILE_LINES, tokens->lines, tokens->line_count, sizeof(*tokens->lines));
    file->names = s->piles[NI_PILE_LOCAL_NAMES].used / sizeof(uint32_t);
    file->links = s->piles[NI_PILE_LINKS].used / sizeof(uint32_t);
    uint32_t *names = add_to(s, NI_PILE_LOCAL_NAMES, tokens->name_count, sizeof(uint32_t));
    uint32_t *links = add_to(s, NI_PILE_LINKS, tokens->link_count, sizeof(uint32_t));
    if (!names || !links) {
        return;
    }
    for (uint32_t i = 0; i < tokens->name_count; i++) {
        const cbm_token_name_t *name = &tokens->names[i];
        if (i + PREFETCH < tokens->name_count && s->name_slots) {
            _mm_prefetch((const char *)&s->name_slots[name[PREFETCH].hash & (s->name_slot_count - 1)], _MM_HINT_T0);
        }
        bool cut = name->len > NI_MAX_NAME;
        names[i] = cut ? intern_hashed(s, name->text, NI_MAX_NAME, cbm_name_hash(name->text, NI_MAX_NAME, true), false)
                       : intern_hashed(s, name->text, name->len, name->hash, false);
    }
    for (uint32_t i = 0; i < tokens->link_count; i++) {
        links[i] = names[tokens->links[i]];
    }
}

bool cbm_name_builder_add(cbm_name_builder_t *b, int shard, const cbm_listed_file_t *file,
                          const cbm_lang_module_t *lang, const cbm_symbol_t *symbols, uint32_t count,
                          const cbm_token_sink_t *tokens) {
    ni_shard_t *s = file && lang ? begin_file(b, shard, file->path) : NULL;
    int32_t lang_id = s ? intern_lang(b, lang->name, lang->scope_separator) : NI_NONE;
    if (lang_id < 0 || (tokens && tokens->place_count != count)) {
        return false;
    }
    uint32_t stored = add_symbols(s, symbols, count, b->langs[lang_id].separator, tokens);
    if (stored == UNKNOWN) {
        return false;
    }
    ni_new_file_t entry = {.size = file->size,
                           .mtime = file->mtime,
                           .changed = file->changed,
                           .flags = file->flags,
                           .lang = (uint32_t)lang_id,
                           .first = s->symbol_count,
                           .count = stored};
    if (tokens) {
        add_tokens(s, tokens, &entry);
    }
    s->symbol_count += stored;
    return end_file(s, entry, file->path);
}

/* ---- reuse ---- */

/* Which files belong to the game project is known at the end only, see cbm_name_builder_is_same(). */
static bool same_marks(uint32_t a, uint32_t b) {
    return ((a ^ b) & ~(uint32_t)CBM_FILEF_PROJECT) == 0;
}

/* Only a note: name_write.c takes the data directly from the old index. */
bool cbm_name_builder_reuse(cbm_name_builder_t *b, int shard, const cbm_name_index_t *old,
                            const cbm_listed_file_t *listed) {
    int32_t index = old && listed && listed->path ? ni_find_file(old, listed->path) : NI_NONE;
    if (index < 0) {
        return false;
    }
    const ni_file_t *file = &old->files[index];
    if (file->first > old->head->symbols || file->count > old->head->symbols - file->first ||
        file->lang >= old->head->langs) {
        return false;
    }
    ni_shard_t *s = begin_file(b, shard, listed->path);
    const ni_lang_t *lang = &old->langs[file->lang];
    int32_t lang_id = s ? intern_lang(b, lang->name, lang->separator) : NI_NONE;
    const void *known = lang_id < 0 ? NULL : InterlockedCompareExchangePointer((void *volatile *)&b->old, (void *)old, NULL);
    if (lang_id < 0 || (known && known != old)) {
        return false;
    }
    ni_new_file_t entry = {.size = file->size,
                           .mtime = file->mtime,
                           .changed = file->changed,
                           .tokens = file->tokens,
                           .lines = file->lines,
                           .names = file->names,
                           .links = file->links,
                           .flags = listed->flags,
                           .lang = (uint32_t)lang_id,
                           .first = file->first,
                           .count = file->count,
                           .token_count = file->token_count,
                           .line_count = file->line_count,
                           .name_count = file->name_count,
                           .link_count = file->link_count,
                           .marks = file->marks,
                           .taken_over = true,
                           .old_file = (uint32_t)index};
    s->same += same_marks(file->flags, listed->flags) && strcmp(ni_file_path(old, index), listed->path) == 0;
    return end_file(s, entry, listed->path);
}

bool cbm_name_builder_set_project(cbm_name_builder_t *b, const char *folder) {
    free(b->project);
    b->project = folder ? _strdup(*folder ? folder : ".") : NULL;
    return b->project || !folder;
}

bool cbm_name_builder_is_same(const cbm_name_builder_t *b, const cbm_name_index_t *old) {
    uint64_t files = 0;
    uint64_t same = 0;
    for (int i = 0; i < b->shard_count; i++) {
        files += b->shards[i].file_count;
        same += b->shards[i].same;
    }
    return old && same == files && files == old->head->files && strcmp(b->root, old->root) == 0 &&
           strcmp(b->project ? b->project : "", old->project) == 0 && b->module_bytes == old->module_bytes &&
           (!b->module_bytes || memcmp(b->modules, old->modules, b->module_bytes) == 0);
}
