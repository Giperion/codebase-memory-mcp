/* Collects symbols. Every shard belongs to one thread and has its own tables of names and scopes; name_write.c joins
 * them. */
#include "names/name_internal.h"

enum { UNKNOWN = 0xFFFFFFFFu, PENDING = 0xFFFFFFFEu, MAX_PARENT_JUMPS = 64 };

static uint64_t mix(uint64_t a, uint64_t b) {
    unsigned __int128 product = (unsigned __int128)a * b;
    return (uint64_t)product ^ (uint64_t)(product >> 64);
}

static uint64_t hash_text(const char *text, size_t len) {
    uint64_t hash = len * 0x9E3779B97F4A7C15ull;
    uint64_t part;
    for (; len > 8; text += 8, len -= 8) {
        memcpy(&part, text, 8);
        hash = mix(hash ^ part, 0xA0761D6478BD642Full);
    }
    part = 0;
    memcpy(&part, text, len);
    return mix(hash ^ part ^ 0xE7037ED1A0B428DBull, 0x8EBC6AF09C88C6E3ull);
}

/* Makes room for one more element. */
static bool reserve(ni_shard_t *s, void **items, uint32_t *cap, uint32_t needed, size_t size) {
    if (needed <= *cap) {
        return true;
    }
    uint64_t wanted = *cap < 1024 ? 1024 : (uint64_t)*cap * 2;
    wanted = wanted < needed ? needed : wanted;
    void *grown = wanted < UINT32_MAX ? realloc(*items, wanted * size) : NULL;
    if (!grown) {
        s->failed = true;
        return false;
    }
    *items = grown;
    *cap = (uint32_t)wanted;
    return true;
}

static uint64_t scope_hash(const ni_new_scope_t *scope) {
    return mix((uint64_t)scope->parent << 32 | scope->name, 0x9E3779B97F4A7C15ull);
}

/* Doubles a hash table when it is half full. */
static bool grow_slots(ni_shard_t *s, uint32_t **slots, uint32_t *slot_count, uint32_t used, bool of_names) {
    if (used < *slot_count / 2) {
        return true;
    }
    uint32_t count = *slot_count ? *slot_count * 2 : 4096;
    uint32_t *grown = count ? calloc(count, sizeof(*grown)) : NULL;
    if (!grown) {
        s->failed = true;
        return false;
    }
    for (uint32_t i = 0; i < used; i++) {
        uint64_t hash = of_names ? s->names[i].hash : scope_hash(&s->scopes[i]);
        uint32_t slot = (uint32_t)hash & (count - 1);
        while (grown[slot]) {
            slot = (slot + 1) & (count - 1);
        }
        grown[slot] = i + 1;
    }
    free(*slots);
    *slots = grown;
    *slot_count = count;
    return true;
}

static uint32_t intern_name(ni_shard_t *s, const char *text, size_t len) {
    len = len < NI_MAX_NAME ? len : NI_MAX_NAME;
    if (!grow_slots(s, &s->name_slots, &s->name_slot_count, s->name_count, true) ||
        !reserve(s, (void **)&s->names, &s->name_cap, s->name_count + 1, sizeof(*s->names))) {
        return UNKNOWN;
    }
    uint64_t hash = hash_text(text, len);
    uint32_t slot = (uint32_t)hash & (s->name_slot_count - 1);
    for (; s->name_slots[slot]; slot = (slot + 1) & (s->name_slot_count - 1)) {
        const ni_new_name_t *name = &s->names[s->name_slots[slot] - 1];
        if (name->hash == hash && name->len == len && memcmp(name->text, text, len) == 0) {
            return s->name_slots[slot] - 1;
        }
    }
    const char *copy = cbm_arena_strndup(&s->text, text, len);
    if (!copy) {
        s->failed = true;
        return UNKNOWN;
    }
    s->names[s->name_count] = (ni_new_name_t){hash, copy, (uint32_t)len};
    s->name_slots[slot] = ++s->name_count;
    return s->name_count - 1;
}

static uint32_t intern_scope(ni_shard_t *s, uint32_t parent, uint32_t name) {
    uint32_t depth = s->scopes[parent].depth + 1;
    if (name == UNKNOWN || depth > NI_MAX_DEPTH ||
        !grow_slots(s, &s->scope_slots, &s->scope_slot_count, s->scope_count, false) ||
        !reserve(s, (void **)&s->scopes, &s->scope_cap, s->scope_count + 1, sizeof(*s->scopes))) {
        return parent;
    }
    ni_new_scope_t scope = {parent, name, depth};
    uint32_t slot = (uint32_t)scope_hash(&scope) & (s->scope_slot_count - 1);
    for (; s->scope_slots[slot]; slot = (slot + 1) & (s->scope_slot_count - 1)) {
        const ni_new_scope_t *known = &s->scopes[s->scope_slots[slot] - 1];
        if (known->parent == parent && known->name == name) {
            return s->scope_slots[slot] - 1;
        }
    }
    s->scopes[s->scope_count] = scope;
    s->scope_slots[slot] = ++s->scope_count;
    return s->scope_count - 1;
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

typedef struct {
    ni_shard_t *shard;
    const cbm_symbol_t *symbols;
    uint32_t count;
    const char *separator;
} scoping_t;

static uint32_t inner_scope(const scoping_t *c, uint32_t i, int jumps);

/* The scope a symbol is in. */
static uint32_t own_scope(const scoping_t *c, uint32_t i, int jumps) {
    ni_shard_t *s = c->shard;
    const cbm_symbol_t *symbol = &c->symbols[i];
    if (s->own_scope[i] == PENDING || jumps > MAX_PARENT_JUMPS) {
        return 0; /* the parents form a circle */
    }
    if (s->own_scope[i] == UNKNOWN) {
        s->own_scope[i] = PENDING;
        bool has_parent = symbol->parent >= 0 && (uint32_t)symbol->parent < c->count;
        uint32_t scope = has_parent ? inner_scope(c, (uint32_t)symbol->parent, jumps + 1) : 0;
        if (symbol->qualifier) {
            scope = push_scopes(s, scope, symbol->qualifier, symbol->qualifier_len, c->separator);
        }
        s->own_scope[i] = push_scopes(s, scope, symbol->name, namespace_path(symbol, c->separator), c->separator);
    }
    return s->own_scope[i];
}

/* The scope a symbol opens for its children. */
static uint32_t inner_scope(const scoping_t *c, uint32_t i, int jumps) {
    ni_shard_t *s = c->shard;
    if (s->inner_scope[i] == UNKNOWN) {
        const cbm_symbol_t *symbol = &c->symbols[i];
        uint32_t scope = own_scope(c, i, jumps);
        size_t skip = namespace_path(symbol, c->separator);
        s->inner_scope[i] = symbol->name ? push_scope(s, scope, symbol->name + skip, symbol->name_len - skip) : scope;
    }
    return s->inner_scope[i];
}

/* ---- public ---- */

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
    for (int i = 0; b->shards && i < shards; i++) {
        ni_shard_t *s = &b->shards[i];
        cbm_arena_init_lazy(&s->text, 256 * 1024);
        s->scopes = calloc(1024, sizeof(*s->scopes));
        s->scope_cap = 1024;
        s->failed = !s->scopes || !reserve(s, (void **)&s->files, &s->file_cap, 1, sizeof(*s->files));
        if (!s->failed) {
            s->scopes[0] = (ni_new_scope_t){0, UNKNOWN, 0};
            s->scope_count = 1;
        }
    }
    if (!b->shards || !b->root) {
        cbm_name_builder_free(b);
        return NULL;
    }
    return b;
}

void cbm_name_builder_free(cbm_name_builder_t *b) {
    if (!b) {
        return;
    }
    for (int i = 0; b->shards && i < b->shard_count; i++) {
        ni_shard_t *s = &b->shards[i];
        cbm_arena_destroy(&s->text);
        free(s->names);
        free(s->scopes);
        free(s->symbols);
        free(s->files);
        free(s->name_slots);
        free(s->scope_slots);
        free(s->own_scope);
        free(s->inner_scope);
    }
    free(b->shards);
    free(b->root);
    free(b->project);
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

static ni_shard_t *begin_file(cbm_name_builder_t *b, int shard, const char *path, uint32_t symbols) {
    if (!b || shard < 0 || shard >= b->shard_count || !path) {
        return NULL;
    }
    ni_shard_t *s = &b->shards[shard];
    if (s->failed || symbols > UINT32_MAX - s->symbol_count ||
        !reserve(s, (void **)&s->symbols, &s->symbol_cap, s->symbol_count + symbols, sizeof(*s->symbols)) ||
        !reserve(s, (void **)&s->files, &s->file_cap, s->file_count + 1, sizeof(*s->files))) {
        return NULL;
    }
    return s;
}

static bool end_file(ni_shard_t *s, ni_new_file_t file, const char *path) {
    file.path = cbm_arena_strdup(&s->text, path);
    s->failed |= !file.path;
    if (s->failed) {
        return false;
    }
    s->files[s->file_count++] = file;
    s->symbol_count += file.count;
    return true;
}

bool cbm_name_builder_add(cbm_name_builder_t *b, int shard, const cbm_listed_file_t *file,
                          const cbm_lang_module_t *lang, const cbm_symbol_t *symbols, uint32_t count) {
    ni_shard_t *s = file && lang ? begin_file(b, shard, file->path, count) : NULL;
    int32_t lang_id = s ? intern_lang(b, lang->name, lang->scope_separator) : NI_NONE;
    if (lang_id < 0 || !reserve(s, (void **)&s->own_scope, &s->own_cap, count, sizeof(*s->own_scope)) ||
        !reserve(s, (void **)&s->inner_scope, &s->inner_cap, count, sizeof(*s->inner_scope))) {
        return false;
    }
    memset(s->own_scope, 0xFF, count * sizeof(*s->own_scope));
    memset(s->inner_scope, 0xFF, count * sizeof(*s->inner_scope));
    scoping_t scoping = {s, symbols, count, b->langs[lang_id].separator};
    uint32_t stored = 0;
    for (uint32_t i = 0; i < count; i++) {
        const cbm_symbol_t *in = &symbols[i];
        size_t skip = namespace_path(in, scoping.separator);
        if (!in->name || in->name_len <= skip) {
            continue; /* unnamed: nothing to find, its children keep its scope */
        }
        s->symbols[s->symbol_count + stored++] =
            (ni_new_symbol_t){.name = intern_name(s, in->name + skip, in->name_len - skip),
                              .scope = own_scope(&scoping, i, 0),
                              .line = in->line,
                              .end_line = in->end_line,
                              .flags = in->flags,
                              .kind = in->kind};
    }
    ni_new_file_t entry = {.size = file->size,
                           .mtime = file->mtime,
                           .changed = file->changed,
                           .flags = file->flags,
                           .lang = (uint32_t)lang_id,
                           .first = s->symbol_count,
                           .count = stored};
    return end_file(s, entry, file->path);
}

/* ---- reuse ---- */

/* Which files belong to the game project is known at the end only, see cbm_name_builder_is_same(). */
static bool same_marks(uint32_t a, uint32_t b) {
    return ((a ^ b) & ~(uint32_t)CBM_FILEF_PROJECT) == 0;
}

/* UNKNOWN if the old index is damaged. */
static uint32_t copy_name(ni_shard_t *s, const cbm_name_index_t *old, uint32_t name) {
    uint32_t len = 0;
    const char *text = name < old->head->names ? ni_name(old, name, &len) : NULL;
    return text ? intern_name(s, text, len) : UNKNOWN;
}

static uint32_t copy_scope(ni_shard_t *s, const cbm_name_index_t *old, uint32_t scope) {
    uint32_t chain[NI_MAX_DEPTH];
    uint32_t depth = 0;
    while (scope && scope < old->head->scopes && depth < NI_MAX_DEPTH) {
        chain[depth++] = scope;
        scope = old->scopes[scope].parent;
    }
    uint32_t copy = 0;
    while (depth) {
        copy = intern_scope(s, copy, copy_name(s, old, old->scopes[chain[--depth]].name));
    }
    return copy;
}

bool cbm_name_builder_reuse(cbm_name_builder_t *b, int shard, const cbm_name_index_t *old,
                            const cbm_listed_file_t *listed) {
    int32_t index = old && listed && listed->path ? ni_find_file(old, listed->path) : NI_NONE;
    if (index < 0) {
        return false;
    }
    const ni_file_t *file = &old->files[index];
    uint32_t symbols = old->head->symbols;
    if (file->first > symbols || file->count > symbols - file->first || file->lang >= old->head->langs) {
        return false;
    }
    ni_shard_t *s = begin_file(b, shard, listed->path, file->count);
    const ni_lang_t *lang = &old->langs[file->lang];
    int32_t lang_id = s ? intern_lang(b, lang->name, lang->separator) : NI_NONE;
    if (lang_id < 0) {
        return false;
    }
    uint32_t old_scope = 0;
    uint32_t scope = 0;
    for (uint32_t i = 0; i < file->count; i++) {
        uint32_t from = old->file_syms[file->first + i];
        if (from >= symbols) {
            return false; /* damaged: let the caller scan the file */
        }
        if (old->sym_scope[from] != old_scope) {
            old_scope = old->sym_scope[from];
            scope = copy_scope(s, old, old_scope);
        }
        uint32_t meta = old->sym_meta[from];
        uint32_t name = copy_name(s, old, ni_name_of_symbol(old, from));
        if (name == UNKNOWN) {
            return false;
        }
        s->symbols[s->symbol_count + i] = (ni_new_symbol_t){.name = name,
                                                            .scope = scope,
                                                            .line = old->sym_line[from],
                                                            .end_line = old->sym_end[from],
                                                            .flags = (uint16_t)meta,
                                                            .kind = (uint8_t)ni_meta_kind(meta)};
    }
    ni_new_file_t entry = {.size = file->size,
                           .mtime = file->mtime,
                           .changed = file->changed,
                           .flags = listed->flags,
                           .lang = (uint32_t)lang_id,
                           .first = s->symbol_count,
                           .count = file->count};
    s->taken_over += same_marks(file->flags, listed->flags) && strcmp(ni_file_path(old, index), listed->path) == 0;
    return end_file(s, entry, listed->path);
}

bool cbm_name_builder_set_project(cbm_name_builder_t *b, const char *folder) {
    free(b->project);
    b->project = folder ? _strdup(*folder ? folder : ".") : NULL;
    return b->project || !folder;
}

bool cbm_name_builder_is_same(const cbm_name_builder_t *b, const cbm_name_index_t *old) {
    uint64_t files = 0;
    uint64_t taken_over = 0;
    for (int i = 0; i < b->shard_count; i++) {
        files += b->shards[i].file_count;
        taken_over += b->shards[i].taken_over;
    }
    return old && taken_over == files && files == old->head->files && strcmp(b->root, old->root) == 0 &&
           strcmp(b->project ? b->project : "", old->project) == 0;
}
