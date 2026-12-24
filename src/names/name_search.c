/* The search. Every distinct name gets a penalty for every pattern of the query; that is a plain
 * loop over a few million names, most of them rejected by their letters. Then the symbols of the
 * names that are left are counted and the best are kept. */
#include "names/name_internal.h"

#include <ctype.h>
#include <stdatomic.h>
#include <xmmintrin.h>

#include "names/name_match.h"

enum {
    MAX_PATTERNS = 16,
    MAX_FRAGMENTS = 16,
    MAX_WORKERS = 16,
    MAX_LIMIT = 100000,
    BLOCK = 8192, /* names per task */
    PREFETCH = 8, /* names ahead: their text is rarely in the cache */

    SCOPE_MATCH = 5,  /* extra penalty of a fragment found in the scope only */
    SCOPE_LEVEL = 2,  /* per level between the symbol and the scope that matches */
    JOINED_MATCH = 2, /* "task graph" read as "taskgraph" */
    DEMOTED = 50,     /* overloads, and more than SAME_NAME symbols of one name: behind every other good
                         match */
    SAME_NAME = 3,
    MAX_PENALTY = 4095,
    LATER_AT = 24 /* bit of the rank: see `later` */
};

typedef struct {
    int name;          /* pattern for the name, or NI_NONE for "Scope::" */
    int scope;         /* first of the patterns for the scopes, outermost first */
    int scope_count;   /* 0: a plain fragment, which may be found in the name or in the scope */
    uint8_t *in_scope; /* per scope: penalty of the scopes of this fragment; NULL if not needed */
} fragment_t;

/* What a pattern asks for besides cbm_name_match(). */
typedef struct {
    bool by_letter; /* no abbreviations */
    cbm_name_anchor_t anchor;
} strict_t;

typedef struct {
    uint64_t rank, place;
    uint32_t symbol;
} candidate_t;

typedef struct {
    candidate_t *best; /* heap, the worst one on top */
    int count;
    uint64_t total;
    char apart[104]; /* every worker writes to cache lines of its own */
} collector_t;

typedef struct {
    const cbm_name_index_t *ix;
    const cbm_name_query_t *query;
    char *text;
    cbm_name_pattern_t patterns[MAX_PATTERNS];
    strict_t strict[MAX_PATTERNS];
    uint8_t *penalties[MAX_PATTERNS]; /* per name */
    int pattern_count;
    cbm_name_pattern_t unwanted[MAX_PATTERNS]; /* "-slate" */
    cbm_name_anchor_t unwanted_at[MAX_PATTERNS];
    int unwanted_count;
    uint8_t *unwanted_names, *unwanted_scopes; /* 1: leave it out; NULL if there are none */
    fragment_t fragments[MAX_FRAGMENTS];
    int fragment_count;
    int joined; /* pattern of all plain fragments together, or NI_NONE */
    bool any_name;
    _Atomic bool failed;
    uint32_t first_file, end_file;
    int32_t lang;
    uint32_t origins; /* of the query, or 0 */
    bool filter_files;
    int limit;
    _Atomic uint64_t bound; /* no hit can be worse than this rank */
    collector_t collectors[MAX_WORKERS];
} search_t;

/* ---- work shared with the thread pool of the process ---- */

typedef void (*block_fn)(search_t *s, uint32_t first, uint32_t end, int worker);

typedef struct {
    search_t *search;
    block_fn run;
    uint32_t count, size;
    volatile LONG next_block, next_worker;
} blocks_t;

static void take_blocks(blocks_t *b) {
    int worker = InterlockedIncrement(&b->next_worker) - 1;
    for (;;) {
        uint64_t first = (uint64_t)(InterlockedIncrement(&b->next_block) - 1) * b->size;
        if (worker >= MAX_WORKERS || first >= b->count) {
            return;
        }
        b->run(b->search, (uint32_t)first, first + b->size < b->count ? (uint32_t)first + b->size : b->count, worker);
    }
}

static void CALLBACK pool_callback(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WORK work) {
    take_blocks(context);
}

static int worker_count(void) {
    static volatile LONG known;
    if (!known) {
        LONG cores = (LONG)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        InterlockedExchange(&known, cores < MAX_WORKERS ? (cores > 0 ? cores : 1) : MAX_WORKERS);
    }
    return known;
}

static void for_blocks(search_t *s, uint32_t count, uint32_t size, block_fn run) {
    blocks_t blocks = {s, run, count, size, 0, 0};
    int helpers = (int)((count + size - 1) / size);
    helpers = (helpers < worker_count() ? helpers : worker_count()) - 1;
    PTP_WORK work = helpers > 0 ? CreateThreadpoolWork(pool_callback, &blocks, NULL) : NULL;
    for (int i = 0; work && i < helpers; i++) {
        SubmitThreadpoolWork(work);
    }
    take_blocks(&blocks);
    if (work) {
        WaitForThreadpoolWorkCallbacks(work, TRUE);
        CloseThreadpoolWork(work);
    }
}

/* ---- the query ---- */

static bool is_separator(const char *text) {
    return text[0] == '.' || (text[0] == ':' && text[1] == ':');
}

static int add_pattern(search_t *s, const char *text, size_t len) {
    if (len == 0 || s->pattern_count == MAX_PATTERNS) {
        return NI_NONE;
    }
    if (!cbm_name_pattern_init(&s->patterns[s->pattern_count], text, len)) {
        s->failed = true;
        return NI_NONE;
    }
    s->strict[s->pattern_count].by_letter = s->query->no_abbreviations;
    return s->pattern_count++;
}

/* "-slate": true if the word is one of these. */
static bool add_unwanted(search_t *s, const char *text, size_t len) {
    if (!s->query->filters || len < 2 || text[0] != '-' ||
        !(isalnum((unsigned char)text[1]) || strchr("_.~", text[1]) || (text[1] & 0x80))) {
        return false;
    }
    text++;
    len--;
    if (s->unwanted_count < MAX_PATTERNS) {
        s->unwanted_at[s->unwanted_count] = cbm_name_take_anchor(&text, &len);
        if (cbm_name_pattern_init(&s->unwanted[s->unwanted_count], text, len)) {
            s->unwanted_count++;
        } else {
            s->failed = true;
        }
    }
    return true;
}

/* Queries are pasted from code: "Foo(int, bool)", "TMap<FName, int>::Add", "UWorld*". Removes what
 * is no name. */
static void drop_arguments(char *text) {
    int nesting = 0;
    char *to = text;
    for (const char *c = text; *c; c++) {
        if ((*c == '<' || *c == '(') && (nesting || (to > text && to[-1] != ' '))) {
            nesting++;
        } else if (!nesting) {
            bool arrow = c[0] == '-' && c[1] == '>';
            *to++ = arrow || strchr("*&;,", *c) ? ' ' : *c;
            c += arrow;
        } else if ((*c == '>' || *c == ')') && --nesting == 0 && c[1] != ':') {
            *to++ = ' ';
        }
    }
    *to = 0;
}

/* One word of the query, "A::B::Name". */
static void add_fragment(search_t *s, const char *text, size_t len) {
    if (s->fragment_count == MAX_FRAGMENTS) {
        return;
    }
    cbm_name_anchor_t anchor = {false, false};
    if (s->query->filters) {
        anchor = cbm_name_take_anchor(&text, &len);
    }
    fragment_t f = {NI_NONE, s->pattern_count, 0, NULL};
    size_t from = 0;
    bool has_scope = false;
    for (size_t i = 0; i < len; i++) {
        if (is_separator(text + i)) {
            f.scope_count += add_pattern(s, text + from, i - from) >= 0;
            has_scope = has_scope || f.scope_count;
            i += text[i] == ':';
            from = i + 1;
        }
    }
    f.name = add_pattern(s, text + from, len - from);
    if (f.name >= 0) {
        s->strict[f.name].anchor = anchor;
    }
    if (f.name >= 0 || has_scope) {
        s->fragments[s->fragment_count++] = f;
    }
}

static void add_joined(search_t *s) {
    size_t len = 0;
    for (int i = 0; i < s->fragment_count; i++) {
        const cbm_name_anchor_t *anchor = &s->strict[s->fragments[i].name >= 0 ? s->fragments[i].name : 0].anchor;
        if (s->fragments[i].scope_count || anchor->at_start || anchor->at_end) {
            return;
        }
        len += s->patterns[s->fragments[i].name].len;
    }
    char *joined = s->fragment_count > 1 ? s->text + strlen(s->text) + 1 : NULL;
    for (int i = 0; joined && i < s->fragment_count; i++) {
        const cbm_name_pattern_t *p = &s->patterns[s->fragments[i].name];
        memcpy(joined, p->text, p->len);
        joined += p->len;
    }
    s->joined = joined ? add_pattern(s, joined - len, len) : NI_NONE;
}

static bool parse(search_t *s, const char *text) {
    size_t len = strlen(text);
    s->text = calloc(2, len + 2); /* the second half is for add_joined() */
    if (!s->text) {
        return false;
    }
    memcpy(s->text, text, len);
    if (!strstr(text, "operator")) {
        drop_arguments(s->text);
        len = strlen(s->text);
    }
    for (size_t from = 0; from < len;) {
        while (from < len && isspace((unsigned char)s->text[from])) {
            from++;
        }
        size_t end = from;
        while (end < len && !isspace((unsigned char)s->text[end])) {
            end++;
        }
        if (end > from && !add_unwanted(s, s->text + from, end - from)) {
            add_fragment(s, s->text + from, end - from);
        }
        from = end;
    }
    s->joined = NI_NONE;
    add_joined(s);
    s->any_name = true;
    for (int i = 0; i < s->fragment_count; i++) {
        s->any_name = s->any_name && s->fragments[i].name < 0;
    }
    return !s->failed;
}

/* ---- filters ---- */

/* A path of the query as the index has it: relative to the root, with '/'. */
static char *relative_path(const cbm_name_index_t *ix, const char *path) {
    char *copy = _strdup(path);
    for (char *c = copy; c && *c; c++) {
        *c = *c == '\\' ? '/' : *c;
    }
    size_t root = strlen(ix->root);
    while (root && (ix->root[root - 1] == '/' || ix->root[root - 1] == '\\')) {
        root--;
    }
    size_t skip = copy && strncmp(copy, "./", 2) == 0 ? 2 : 0;
    size_t same = 0;
    while (copy && same < root && copy[same] &&
           (cbm_name_lower(copy[same]) == cbm_name_lower(ix->root[same]) ||
            (copy[same] == '/' && ix->root[same] == '\\'))) {
        same++;
    }
    if (root && same == root && (!copy[root] || copy[root] == '/')) {
        skip = root + (copy[root] == '/');
    }
    if (copy) {
        skip += strcmp(copy + skip, ".") == 0;
        memmove(copy, copy + skip, strlen(copy + skip) + 1);
    }
    return copy;
}

/* First file whose path is not before the prefix, or with `behind` the first one behind all that
 * start with it. */
static uint32_t prefix_bound(const cbm_name_index_t *ix, const char *prefix, bool behind) {
    uint32_t low = 0;
    for (uint32_t high = ix->head->files; low < high;) {
        uint32_t mid = low + (high - low) / 2;
        int order = _strnicmp(ni_file_path(ix, mid), prefix, strlen(prefix));
        if (order < 0 || (behind && order == 0)) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low;
}

bool ni_files_below(const cbm_name_index_t *ix, const char *path_prefix, uint32_t *first, uint32_t *end) {
    *first = 0;
    *end = ix->head->files;
    if (!path_prefix || !*path_prefix) {
        return true;
    }
    char *prefix = relative_path(ix, path_prefix);
    if (prefix) {
        *first = prefix_bound(ix, prefix, false);
        *end = prefix_bound(ix, prefix, true);
    }
    free(prefix);
    return prefix != NULL;
}

static bool set_filters(search_t *s) {
    const cbm_name_query_t *q = s->query;
    s->lang = NI_NONE;
    if (!ni_files_below(s->ix, q->path_prefix, &s->first_file, &s->end_file)) {
        return false;
    }
    if (q->lang && *q->lang) {
        s->lang = NI_MAX_LANGS; /* unknown: matches no file */
        for (uint32_t i = 0; i < s->ix->head->langs; i++) {
            s->lang = _stricmp(s->ix->langs[i].name, q->lang) == 0 ? (int32_t)i : s->lang;
        }
    }
    s->origins = q->origins;
    if (!s->ix->project[0] && (s->origins & CBM_ORIGIN_PROJECT)) {
        s->origins |= CBM_ORIGIN_ENGINE; /* no game: all own code is one project */
    }
    s->filter_files = s->lang >= 0 || s->first_file > 0 || s->end_file < s->ix->head->files || s->origins;
    return true;
}

static bool file_wanted(const search_t *s, uint32_t file) {
    return file >= s->first_file && file < s->end_file &&
           (s->lang < 0 || s->ix->files[file].lang == (uint32_t)s->lang) &&
           (!s->origins || (cbm_origin_of(s->ix->files[file].flags) & s->origins));
}

/* ---- penalties of names and scopes ---- */

/* Two or three initials fit hundreds of names; the common ones are meant more often. */
static uint8_t rarity(uint32_t symbols) {
    return symbols >= 1000 ? 0 : symbols >= 300 ? 1 : symbols >= 100 ? 2 : symbols >= 30 ? 3 : symbols >= 10 ? 4 : 5;
}

static bool is_strict(const strict_t *t) {
    return t->by_letter || t->anchor.at_start || t->anchor.at_end;
}

static void match_pattern(search_t *s, int pattern, uint32_t first, uint32_t end) {
    const cbm_name_index_t *ix = s->ix;
    const cbm_name_pattern_t *p = &s->patterns[pattern];
    const uint64_t *letters = ix->letters;
    const uint64_t wanted = p->letters;
    const strict_t *strict = is_strict(&s->strict[pattern]) ? &s->strict[pattern] : NULL;
    uint8_t *penalties = s->penalties[pattern];
    const ni_length_t *l = &ix->lengths[ni_find_length(ix, first)];
    uint32_t left[BLOCK + PREFETCH]; /* the names not rejected by their letters */
    memset(penalties + first, CBM_NM_NONE, end - first);
    for (; first < end; first = l->first) {
        uint32_t stop = l[1].first < end ? l[1].first : end;
        uint32_t count = 0;
        for (uint32_t name = first; l->len >= p->len && name < stop; name++) {
            left[count] = name;
            count += (wanted & ~letters[name]) == 0;
        }
        const char *text = ix->text + l->text;
        for (uint32_t i = 0; i < PREFETCH; i++) {
            left[count + i] = l->first;
        }
        for (uint32_t i = 0; i < count; i++) {
            _mm_prefetch(text + (uint64_t)(left[i + PREFETCH] - l->first) * l->len, _MM_HINT_T0);
            const char *name = text + (uint64_t)(left[i] - l->first) * l->len;
            uint8_t penalty = cbm_name_match(p, name, l->len);
            if (strict && penalty != CBM_NM_NONE && !cbm_name_has_part(p, strict->anchor, name, l->len)) {
                penalty = CBM_NM_NONE;
            }
            penalties[left[i]] = penalty == CBM_NM_ALL_INITIALS
                                     ? penalty + rarity(ix->groups[left[i] + 1] - ix->groups[left[i]])
                                     : penalty;
        }
        l++;
    }
}

static void match_names(search_t *s, uint32_t first, uint32_t end, int worker) {
    for (int i = 0; i < s->pattern_count; i++) {
        match_pattern(s, i, first, end);
    }
}

static void mark_unwanted(search_t *s, uint32_t first, uint32_t end, int worker) {
    const cbm_name_index_t *ix = s->ix;
    const ni_length_t *l = &ix->lengths[ni_find_length(ix, first)];
    for (uint32_t name = first; name < end; name++) {
        while (l[1].first <= name) {
            l++;
        }
        for (int i = 0; i < s->unwanted_count && !s->unwanted_names[name]; i++) {
            const cbm_name_pattern_t *p = &s->unwanted[i];
            s->unwanted_names[name] =
                !(p->letters & ~ix->letters[name]) &&
                cbm_name_has_part(p, s->unwanted_at[i], ix->text + l->text + (uint64_t)(name - l->first) * l->len,
                                  l->len);
        }
    }
}

/* What is in an unwanted scope is unwanted, too. */
static bool find_unwanted(search_t *s) {
    const cbm_name_index_t *ix = s->ix;
    s->unwanted_names = calloc(ix->head->names + 1ull, 1);
    s->unwanted_scopes = calloc(ix->head->scopes + 1ull, 1);
    if (!s->unwanted_names || !s->unwanted_scopes) {
        return false;
    }
    for_blocks(s, ix->head->names, BLOCK, mark_unwanted);
    for (uint32_t i = 1; i < ix->head->scopes; i++) {
        ni_scope_t scope = ix->scopes[i];
        s->unwanted_scopes[i] = (scope.name < ix->head->names && s->unwanted_names[scope.name]) ||
                                (scope.parent < i && s->unwanted_scopes[scope.parent]);
    }
    return true;
}

static uint8_t add_penalty(uint32_t a, uint32_t b) {
    return (uint8_t)(a == CBM_NM_NONE || b == CBM_NM_NONE ? CBM_NM_NONE
                     : a + b < CBM_NM_NONE                ? a + b
                                                          : CBM_NM_NONE - 1);
}

/* Penalties of all scopes for the patterns A, B of "A::B::": A must match somewhere above B. */
static void match_fragment_scopes(search_t *s, fragment_t *f) {
    uint32_t count = s->ix->head->scopes;
    int first = f->scope_count ? f->scope : f->name;
    int last = f->scope_count ? f->scope + f->scope_count : f->name + 1;
    uint8_t *above = NULL;
    for (int p = first; p < last; p++) {
        uint8_t *now = malloc(count);
        if (!now) {
            s->failed = true;
            break;
        }
        now[0] = CBM_NM_NONE;
        for (uint32_t i = 1; i < count; i++) {
            ni_scope_t scope = s->ix->scopes[i];
            bool sound = scope.parent < i && scope.name < s->ix->head->names;
            uint32_t parent = sound ? scope.parent : 0;
            uint8_t here = sound ? s->penalties[p][scope.name] : CBM_NM_NONE;
            here = above ? add_penalty(here, above[parent]) : here;
            uint8_t inherited = add_penalty(now[parent], SCOPE_LEVEL);
            now[i] = here < inherited ? here : inherited;
        }
        free(above);
        above = now;
    }
    f->in_scope = above;
}

static void match_scopes(search_t *s, uint32_t first, uint32_t end, int worker) {
    for (uint32_t i = first; i < end; i++) {
        match_fragment_scopes(s, &s->fragments[i]);
    }
}

/* ---- classes named by a macro ----
 * "#define UE_STRING_CLASS FString" stands before the #include of a shared file with "class
 * UE_STRING_CLASS { ... }". Its members have the scope UE_STRING_CLASS, and are what
 * "FString::Printf" means. */

/* The names that are the pattern but for the case: from the result to *end. */
static uint32_t same_names(const cbm_name_index_t *ix, const cbm_name_pattern_t *p, uint32_t *end) {
    *end = 0;
    for (uint32_t i = 0; i < ix->head->lengths; i++) {
        const ni_length_t *l = &ix->lengths[i];
        if (l->len != p->len) {
            continue;
        }
        const char *text = ix->text + l->text;
        uint32_t count = l[1].first - l->first;
        uint32_t low = 0;
        for (uint32_t high = count; low < high;) {
            uint32_t mid = low + (high - low) / 2;
            if (_strnicmp(text + (uint64_t)mid * p->len, p->text, p->len) < 0) {
                low = mid + 1;
            } else {
                high = mid;
            }
        }
        *end = l->first + low;
        while (*end < l[1].first && _strnicmp(text + (uint64_t)(*end - l->first) * p->len, p->text, p->len) == 0) {
            ++*end;
        }
        return l->first + low;
    }
    return 0;
}

/* The name of the macro that is defined in the line of the symbol, or NI_NONE. */
static int64_t macro_beside(const cbm_name_index_t *ix, uint32_t symbol) {
    uint32_t symbols = ix->head->symbols;
    const ni_file_t *file = ix->sym_file[symbol] < ix->head->files ? &ix->files[ix->sym_file[symbol]] : NULL;
    if (!file || file->first > symbols || file->count > symbols - file->first) {
        return NI_NONE;
    }
    for (uint32_t i = 0; i < file->count; i++) {
        const ni_decl_t *other = &ix->decls[file->first + i];
        if (other->line == ix->sym_line[symbol] && other->kind == CBM_SYM_MACRO && other->name < ix->head->names) {
            return other->name;
        }
    }
    return NI_NONE;
}

/* What fits the class as a scope fits the macro as well. */
static void match_macro_classes(search_t *s, int pattern) {
    const cbm_name_index_t *ix = s->ix;
    uint8_t *penalties = s->penalties[pattern];
    uint32_t end;
    for (uint32_t name = same_names(ix, &s->patterns[pattern], &end); name < end; name++) {
        uint32_t last;
        for (uint32_t i = ni_group(ix, name, false, &last); i < last; i++) {
            bool by_macro = (ix->sym_meta[i] & CBM_SYMF_VIA_MACRO) && ni_meta_kind(ix->sym_meta[i]) == CBM_SYM_CLASS;
            int64_t macro = by_macro ? macro_beside(ix, i) : NI_NONE;
            if (macro >= 0 && penalties[name] < penalties[macro]) {
                penalties[macro] = penalties[name];
            }
        }
    }
}

static bool match_patterns(search_t *s) {
    uint32_t names = s->ix->head->names;
    for (int i = 0; i < s->pattern_count; i++) {
        s->penalties[i] = malloc(names + 1ull);
        if (!s->penalties[i]) {
            return false;
        }
    }
    if (s->pattern_count) {
        for_blocks(s, names, BLOCK, match_names);
    }
    for (int i = 0; i < s->fragment_count; i++) {
        const fragment_t *f = &s->fragments[i];
        for (int p = f->scope; p < f->scope + f->scope_count; p++) {
            match_macro_classes(s, p);
        }
    }
    if (s->fragment_count > 1 || (s->fragment_count && s->fragments[0].scope_count)) {
        for_blocks(s, s->fragment_count, 1, match_scopes);
    }
    return !s->failed;
}

/* ---- the best hits ---- */

static bool is_better(const candidate_t *a, const candidate_t *b) {
    if (a->rank != b->rank) {
        return a->rank < b->rank;
    }
    return a->place != b->place ? a->place < b->place : a->symbol < b->symbol;
}

static void sift_down(candidate_t *heap, int count, int at) {
    candidate_t moved = heap[at];
    for (int child = 2 * at + 1; child < count; child = 2 * at + 1) {
        child += child + 1 < count && is_better(&heap[child], &heap[child + 1]);
        if (!is_better(&moved, &heap[child])) {
            break;
        }
        heap[at] = heap[child];
        at = child;
    }
    heap[at] = moved;
}

static void keep(collector_t *c, int limit, candidate_t candidate) {
    if (c->count == limit) {
        if (limit && is_better(&candidate, &c->best[0])) {
            c->best[0] = candidate;
            sift_down(c->best, limit, 0);
        }
        return;
    }
    int at = c->count++;
    for (; at && is_better(&c->best[(at - 1) / 2], &candidate); at = (at - 1) / 2) {
        c->best[at] = c->best[(at - 1) / 2];
    }
    c->best[at] = candidate;
}

/* Added to the penalty of the match. A field World is behind the class UWorld, but before
 * UWorldSettings. Third-party code and hidden symbols get less than the distance between two kinds
 * of matches. */
static const uint8_t step_penalties[2][NI_STEP_COUNT] = {{0, 0, 3, 0, 0, 4, 5, 5, 10, 10},
                                                         {0, 0, 3, 4, 4, 4, 5, 9, 10, 14}};
/* Of the same penalty: declarations of functions behind definitions, and mirrors behind all. */
static const uint8_t later[NI_STEP_COUNT] = {
    [NI_STEP_DECLARATION] = 1, [NI_STEP_THIRD_PARTY_DECLARATION] = 1, [NI_STEP_MIRROR] = 2};

/* Can the kind of a symbol change the penalty of this match? "World" means UWorld, and not some
 * method World(): the prefix letter of a famous type may be missing, and that the letters have the
 * same case says little for a member. */
static bool depends_on_kind(uint32_t penalty) {
    return penalty == CBM_NM_EXACT_NO_PREFIX || penalty == CBM_NM_EXACT_CASE;
}

static uint32_t adapt_to_kind(uint32_t penalty, uint32_t order, uint32_t kind) {
    bool to_exact = penalty == CBM_NM_EXACT_NO_PREFIX
                        ? ni_order_is_famous_type(order)
                        : penalty == CBM_NM_EXACT_CASE && ni_order_is_minor_function(order, kind);
    return to_exact ? CBM_NM_EXACT : penalty;
}

/* The ranking: match, definition or declaration, length, details (see name_rank.h). */
static uint64_t rank_of(const search_t *s, uint32_t penalty, uint32_t order, uint32_t kind, uint32_t len) {
    uint32_t step = ni_order_step(order);
    penalty = adapt_to_kind(penalty, order, kind);
    step = step < NI_STEP_COUNT ? step : 0; /* damaged */
    penalty += step_penalties[s->query->third_party_last][step];
    penalty = penalty < MAX_PENALTY ? penalty : MAX_PENALTY;
    len = s->any_name ? 0 : len < 255 ? len : 255;
    return (uint64_t)penalty << 32 | (uint32_t)later[step] << LATER_AT | len << NI_DETAIL_BITS | ni_order_detail(order);
}

/* What is known of a name before looking at its symbols. */
typedef struct {
    uint32_t penalty;  /* of the fragments found in the name */
    uint32_t in_scope; /* bit per fragment whose scope penalty counts */
    bool exact;
} name_match_t;

static bool match_name(const search_t *s, uint32_t name, name_match_t *m) {
    *m = (name_match_t){0, 0, true};
    bool found = s->fragment_count == 0;
    for (int i = 0; i < s->fragment_count; i++) {
        const fragment_t *f = &s->fragments[i];
        uint8_t penalty = f->name < 0 ? CBM_NM_EXACT_CASE : s->penalties[f->name][name];
        if (penalty == CBM_NM_NONE) {
            if (f->scope_count || s->fragment_count == 1) {
                return false;
            }
            m->in_scope |= 1u << i;
            continue;
        }
        found = true;
        m->penalty += penalty;
        m->exact = m->exact && penalty <= CBM_NM_EXACT_NO_PREFIX;
        m->in_scope |= f->scope_count ? 1u << i : 0;
    }
    if (s->joined >= 0 && !m->in_scope && s->penalties[s->joined][name] + JOINED_MATCH < m->penalty) {
        m->penalty = s->penalties[s->joined][name] + JOINED_MATCH;
        m->exact = s->penalties[s->joined][name] <= CBM_NM_EXACT_NO_PREFIX;
    }
    return found;
}

static bool scope_penalty(const search_t *s, uint32_t scope, uint32_t fragments, uint32_t *penalty) {
    for (; fragments; fragments &= fragments - 1) {
        const fragment_t *f = &s->fragments[__builtin_ctz(fragments)];
        uint8_t here = scope < s->ix->head->scopes ? f->in_scope[scope] : CBM_NM_NONE;
        if (here == CBM_NM_NONE) {
            return false;
        }
        *penalty += here + (f->scope_count ? 0 : SCOPE_MATCH);
    }
    return true;
}

/* The symbols of one name go here before the collector, so that only the SAME_NAME best keep their
 * place. */
typedef struct {
    candidate_t best[SAME_NAME];
    int count;
} name_best_t;

static void keep_few(collector_t *c, int limit, name_best_t *few, candidate_t candidate) {
    for (int i = 0; i < few->count; i++) {
        if (is_better(&candidate, &few->best[i])) {
            candidate_t swap = few->best[i];
            few->best[i] = candidate;
            candidate = swap;
        }
    }
    if (few->count < SAME_NAME) {
        few->best[few->count++] = candidate;
    } else {
        candidate.rank += (uint64_t)DEMOTED << 32;
        keep(c, limit, candidate);
    }
}

/* A group is sorted as the ranking wants it unless own code gets no preference. So when one of its
 * symbols is not good enough the rest need not be looked at. */
static bool rest_is_worse(const search_t *s, const collector_t *c, const name_match_t *m, uint64_t rank) {
    if (s->filter_files || s->unwanted_scopes || m->in_scope || s->query->kinds || !s->query->third_party_last ||
        depends_on_kind(m->penalty)) {
        return false;
    }
    return !s->limit || (c->count == s->limit && rank > c->best[0].rank) ||
           rank > atomic_load_explicit(&s->bound, memory_order_relaxed);
}

static void collect_group(search_t *s, collector_t *c, uint32_t name, uint32_t len, const name_match_t *m,
                          uint32_t first, uint32_t end) {
    const cbm_name_index_t *ix = s->ix;
    uint32_t kinds = s->query->kinds ? s->query->kinds : ~0u;
    name_best_t few = {.count = 0};
    for (uint32_t i = first; i < end; i++) {
        uint32_t meta = ix->sym_meta[i];
        uint32_t penalty = m->penalty;
        if (!(kinds >> ni_meta_kind(meta) & 1) || (s->filter_files && !file_wanted(s, ix->sym_file[i])) ||
            (s->unwanted_scopes && ix->sym_scope[i] < ix->head->scopes && s->unwanted_scopes[ix->sym_scope[i]]) ||
            (m->in_scope && !scope_penalty(s, ix->sym_scope[i], m->in_scope, &penalty))) {
            continue;
        }
        c->total++;
        bool repeat = meta & NI_META_REPEAT;
        uint64_t rank = rank_of(s, penalty, ix->sym_order[i], ni_meta_kind(meta), len);
        if (rest_is_worse(s, c, m, rank)) {
            c->total += end - i - 1;
            break;
        }
        candidate_t candidate = {rank + (repeat ? (uint64_t)DEMOTED << 32 : 0),
                                 (uint64_t)ix->sym_file[i] << 32 | ix->sym_line[i], i};
        if (repeat || m->exact) {
            keep(c, s->limit, candidate);
        } else {
            keep_few(c, s->limit, &few, candidate);
        }
    }
    for (int i = 0; i < few.count; i++) {
        keep(c, s->limit, few.best[i]);
    }
}

/* All symbols of the name count, and none can be among the best: no need to look at them. */
static bool only_count(search_t *s, const collector_t *c, uint32_t name, uint32_t len, const name_match_t *m) {
    uint32_t kinds = s->ix->kinds[name];
    if (s->filter_files || s->unwanted_scopes || m->in_scope ||
        (s->query->kinds && (kinds & s->query->kinds) != kinds)) {
        return false;
    }
    if (!s->limit) {
        return true;
    }
    uint64_t bound = atomic_load_explicit(&s->bound, memory_order_relaxed);
    if (c->count == s->limit && c->best[0].rank < bound) {
        bound = c->best[0].rank; /* a stale value written by another worker only costs time */
        atomic_store_explicit(&s->bound, bound, memory_order_relaxed);
    }
    uint32_t least_len = s->any_name ? 0 : len - 1 < 255 ? len - 1 : 255;
    uint32_t least_penalty = depends_on_kind(m->penalty) ? 0 : m->penalty;
    return ((uint64_t)least_penalty << 32 | least_len << NI_DETAIL_BITS) > bound;
}

static void collect_names(search_t *s, uint32_t first, uint32_t end, int worker) {
    const cbm_name_index_t *ix = s->ix;
    collector_t *c = &s->collectors[worker];
    const uint8_t *single =
        s->fragment_count == 1 && s->fragments[0].name >= 0 ? s->penalties[s->fragments[0].name] : NULL;
    const ni_length_t *l = &ix->lengths[ni_find_length(ix, first)];
    for (uint32_t name = first; name < end; name++) {
        name_match_t m;
        if ((single && single[name] == CBM_NM_NONE) || (s->query->kinds && !(ix->kinds[name] & s->query->kinds)) ||
            (s->unwanted_names && s->unwanted_names[name]) || !match_name(s, name, &m)) {
            continue;
        }
        while (l[1].first <= name) {
            l++;
        }
        uint32_t group_end;
        uint32_t group = ni_group(ix, name, s->query->include_forward, &group_end);
        if (only_count(s, c, name, l->len, &m)) {
            c->total += group_end - group;
        } else {
            const char *text = ix->text + l->text + (uint64_t)(name - l->first) * l->len;
            collect_group(s, c, name, l->len - cbm_name_prefix_len(text, l->len), &m, group, group_end);
        }
    }
}

/* ---- the result ---- */

static int compare_candidates(const void *a, const void *b) {
    return is_better(a, b) ? -1 : is_better(b, a);
}

static const char *scope_text(CBMArena *memory, const cbm_name_index_t *ix, uint32_t scope, const char *separator) {
    uint32_t chain[NI_MAX_DEPTH];
    int depth = 0;
    size_t size = 1;
    for (; scope && scope < ix->head->scopes && depth < NI_MAX_DEPTH; scope = ix->scopes[scope].parent) {
        uint32_t len = 0;
        chain[depth] = ix->scopes[scope].name;
        if (chain[depth] >= ix->head->names) {
            break;
        }
        ni_name(ix, chain[depth++], &len);
        size += len + strlen(separator);
    }
    char *text = cbm_arena_alloc(memory, size);
    char *to = text;
    while (text && depth) {
        uint32_t len = 0;
        const char *name = ni_name(ix, chain[--depth], &len);
        memcpy(to, name, len);
        to += len;
        size_t gap = depth ? strlen(separator) : 0;
        memcpy(to, separator, gap);
        to += gap;
    }
    if (text) {
        *to = 0;
    }
    return text;
}

/* What a hit says about a symbol. */
typedef struct {
    uint32_t name, file, scope, line, end_line;
    uint16_t flags;
    uint8_t kind;
} shown_t;

static shown_t show_symbol(const cbm_name_index_t *ix, uint32_t symbol) {
    uint32_t meta = ix->sym_meta[symbol];
    return (shown_t){ni_name_of_symbol(ix, symbol), ix->sym_file[symbol], ix->sym_scope[symbol],
                     ix->sym_line[symbol],          ix->sym_end[symbol],  (uint16_t)meta,
                     (uint8_t)ni_meta_kind(meta)};
}

static bool fill_hit(CBMArena *memory, const cbm_name_index_t *ix, const shown_t *s, uint64_t rank,
                     cbm_name_hit_t *hit) {
    uint32_t lang = s->file < ix->head->files ? ix->files[s->file].lang : NI_MAX_LANGS;
    uint32_t len = 0;
    const char *text = s->name < ix->head->names ? ni_name(ix, s->name, &len) : "";
    bool known = lang < ix->head->langs;
    *hit = (cbm_name_hit_t){.name = cbm_arena_strndup(memory, text, len),
                            .scope = scope_text(memory, ix, s->scope, known ? ix->langs[lang].separator : "::"),
                            .path = cbm_arena_strdup(memory, ni_file_path(ix, s->file)),
                            .lang = cbm_arena_strdup(memory, known ? ix->langs[lang].name : ""),
                            .line = s->line,
                            .end_line = s->end_line,
                            .flags = s->flags,
                            .kind = s->kind,
                            .score = 1.0f / (1.0f + (float)(rank >> 32) / 20.0f)};
    return hit->name && hit->scope && hit->path && hit->lang;
}

static bool fill_result(search_t *s, cbm_name_result_t *out) {
    int count = 0;
    for (int i = 0; i < MAX_WORKERS; i++) {
        out->total += s->collectors[i].total;
        count += s->collectors[i].count;
    }
    CBMArena *memory = malloc(sizeof(*memory));
    candidate_t *all = malloc((count + 1ull) * sizeof(*all));
    out->memory = memory;
    if (!memory || !all) {
        free(all);
        return false;
    }
    cbm_arena_init(memory);
    count = 0;
    for (int i = 0; i < MAX_WORKERS; i++) {
        memcpy(all + count, s->collectors[i].best, s->collectors[i].count * sizeof(*all));
        count += s->collectors[i].count;
    }
    qsort(all, count, sizeof(*all), compare_candidates);
    count = count < s->limit ? count : s->limit;
    out->hits = cbm_arena_alloc(memory, (count + 1ull) * sizeof(*out->hits));
    bool done = out->hits != NULL;
    for (; done && out->count < count; out->count++) {
        const shown_t shown = show_symbol(s->ix, all[out->count].symbol);
        done = fill_hit(memory, s->ix, &shown, all[out->count].rank, &out->hits[out->count]);
    }
    free(all);
    return done;
}

static bool run(search_t *s) {
    const cbm_name_query_t *q = s->query;
    s->limit = q->limit < 0 ? 0 : q->limit < MAX_LIMIT ? q->limit : MAX_LIMIT;
    if (!parse(s, q->text ? q->text : "") || !set_filters(s)) {
        return false;
    }
    for (int i = 0; i < MAX_WORKERS; i++) {
        s->collectors[i].best = malloc((s->limit + 1ull) * sizeof(candidate_t));
        if (!s->collectors[i].best) {
            return false;
        }
    }
    if (!s->ix->head->names) {
        return true;
    }
    if (!match_patterns(s) || (s->unwanted_count && !find_unwanted(s))) {
        return false;
    }
    for_blocks(s, s->ix->head->names, BLOCK, collect_names);
    return true;
}

bool cbm_name_index_search(const cbm_name_index_t *ix, const cbm_name_query_t *query, cbm_name_result_t *out) {
    if (!out) {
        return false;
    }
    *out = (cbm_name_result_t){0};
    search_t *s = ix && query ? calloc(1, sizeof(*s)) : NULL;
    if (!s) {
        return false;
    }
    s->ix = ix;
    s->query = query;
    s->bound = UINT64_MAX;
    bool done = run(s) && fill_result(s, out);
    if (!done) {
        cbm_name_result_free(out);
    }
    for (int i = 0; i < MAX_PATTERNS; i++) {
        cbm_name_pattern_free(&s->patterns[i]);
        cbm_name_pattern_free(&s->unwanted[i]);
        free(s->penalties[i]);
        free(s->fragments[i].in_scope);
    }
    for (int i = 0; i < MAX_WORKERS; i++) {
        free(s->collectors[i].best);
    }
    free(s->unwanted_names);
    free(s->unwanted_scopes);
    free(s->text);
    free(s);
    return done;
}

bool cbm_name_index_file_symbols(const cbm_name_index_t *ix, const char *path, cbm_name_result_t *out) {
    *out = (cbm_name_result_t){0};
    int32_t index = ix && path ? ni_find_file(ix, path) : NI_NONE;
    const ni_file_t *file = index >= 0 ? &ix->files[index] : NULL;
    uint32_t symbols = file ? ix->head->symbols : 0;
    uint32_t count = file && file->first <= symbols && file->count <= symbols - file->first ? file->count : 0;
    CBMArena *memory = malloc(sizeof(*memory));
    out->memory = memory;
    if (!memory) {
        return false;
    }
    cbm_arena_init(memory);
    out->hits = cbm_arena_alloc(memory, (count + 1ull) * sizeof(*out->hits));
    bool done = out->hits != NULL;
    for (uint32_t i = 0; done && i < count; i++) {
        const ni_decl_t *d = &ix->decls[file->first + i];
        const shown_t shown = {d->name, d->file, d->shown, d->line, d->end_line, d->flags, d->kind};
        done = fill_hit(memory, ix, &shown, 0, &out->hits[out->count++]);
    }
    out->total = (uint64_t)out->count;
    if (!done) {
        cbm_name_result_free(out);
    }
    return done;
}

void cbm_name_result_free(cbm_name_result_t *result) {
    if (result && result->memory) {
        cbm_arena_destroy(result->memory);
        free(result->memory);
    }
    if (result) {
        *result = (cbm_name_result_t){0};
    }
}
