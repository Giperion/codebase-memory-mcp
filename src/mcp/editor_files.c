#include "mcp/editor_files.h"

#include "discover/file_list.h"
#include "foundation/compat_thread.h"
#include "foundation/platform.h"
#include "names/name_internal.h"
#include "names/name_match.h"
#include "names/name_project.h"
#include "names/pool.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* With the dot, in lower case. */
static const char *const OTHERS[] = {
    ".cs",   ".ini",  ".usf",    ".ush",   ".uproject", ".uplugin", ".natvis", ".rc",      ".json", ".xml",
    ".md",   ".txt",  ".hlsl",   ".hlsli", ".glsl",     ".metal",   ".verse",  ".py",      ".lua",  ".bat",
    ".cmd",  ".ps1",  ".sh",     ".cmake", ".props",    ".targets", ".csproj", ".vcxproj", ".sln",  ".config",
    ".yaml", ".yml",  ".toml",   ".xaml",  ".proto",    ".def",     ".rs",     ".js",      ".ts",   ".css",
    ".html", ".java", ".gradle", ".kt",    ".csv",      ".tps",     NULL};
/* Third-party folders are full of these, and nobody edits them. */
static const char *const OWN_ONLY[] = {".json", ".xml", ".md",  ".txt", ".html",  ".js",   ".ts", ".css", ".java",
                                       ".kt",   ".csv", ".yml", ".sh",  ".cmake", ".yaml", ".py", ".def", NULL};

typedef struct {
    const char *path;
    uint64_t letters;      /* of the file name, see cbm_name_letters() */
    uint64_t path_letters; /* of the whole path */
    uint32_t flags;
    uint16_t name, name_len, stem_len, path_len; /* `name`: where the file name starts */
} entry_t;

typedef struct {
    cbm_file_list_t list;
    char *text; /* the paths again, with readable bytes behind them */
    entry_t *entries;
    uint32_t count;
} others_t;

struct cbm_editor_files {
    entry_t *entries; /* those of the index */
    uint32_t count;
    const cbm_name_index_t *ix;
    uint64_t version;
    char *root;
    others_t *others;
    /* the listing in the background */
    cbm_thread_t thread;
    bool running, wanted;
    atomic_bool done;
    char *listed_root, *uproject, *third_party;
    others_t *next;
    uint64_t listed_ms;
};

static bool is_in(const char *extension, const char *const *list) {
    for (; *list; list++) {
        if (_stricmp(extension, *list) == 0) {
            return true;
        }
    }
    return false;
}

bool cbm_editor_lists(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot && is_in(dot, OTHERS);
}

static entry_t make_entry(const char *path, uint32_t flags) {
    size_t len = strlen(path);
    len = len < UINT16_MAX ? len : UINT16_MAX;
    size_t name = len;
    while (name && path[name - 1] != '/') {
        name--;
    }
    const char *dot = memchr(path + name, '.', len - name);
    return (entry_t){.path = path,
                     .letters = cbm_name_letters(path + name, len - name),
                     .path_letters = cbm_name_letters(path, len),
                     .flags = flags,
                     .name = (uint16_t)name,
                     .name_len = (uint16_t)(len - name),
                     .stem_len = (uint16_t)(dot ? (size_t)(dot - path) - name : len - name),
                     .path_len = (uint16_t)len};
}

/* ---- the files of the index ---- */

enum { BLOCK = 4096 };

typedef struct {
    const cbm_name_index_t *ix;
    entry_t *entries;
    uint32_t count;
} build_t;

static void build_block(int block, void *context) {
    const build_t *b = context;
    uint32_t end = ((uint32_t)block + 1) * BLOCK;
    for (uint32_t i = (uint32_t)block * BLOCK; i < b->count && i < end; i++) {
        b->entries[i] = make_entry(ni_file_path(b->ix, i), b->ix->files[i].flags);
    }
}

static bool take_index(cbm_editor_files_t *f, const cbm_name_index_t *ix, uint64_t version) {
    if (f->entries && f->version == version && f->ix == ix) {
        return true;
    }
    build_t b = {.ix = ix, .count = ix->head->files};
    b.entries = malloc(((size_t)b.count + 1) * sizeof(*b.entries));
    if (!b.entries) {
        return false;
    }
    cbm_pool_for((int)((b.count + BLOCK - 1) / BLOCK), 0, build_block, &b);
    free(f->entries);
    f->entries = b.entries;
    f->count = b.count;
    f->ix = ix;
    f->version = version;
    return true;
}

/* ---- the others ---- */

static void free_others(others_t *o) {
    if (o) {
        cbm_file_list_free(&o->list);
        free(o->text);
        free(o->entries);
        free(o);
    }
}

static others_t *list_others(const char *root, const char *uproject, const char *third_party) {
    others_t *o = calloc(1, sizeof(*o));
    cbm_third_party_t choice = CBM_THIRD_PARTY_USED;
    (void)cbm_third_party_parse(third_party, &choice);
    cbm_file_list_opts_t opts = {
        .root = root, .extensions = OTHERS, .own_code = OWN_ONLY, .uproject = uproject, .third_party = choice};
    if (!o || !cbm_file_list_build(&opts, &o->list)) {
        free_others(o);
        return NULL;
    }
    size_t bytes = CBM_NM_READABLE;
    for (size_t i = 0; i < o->list.count; i++) {
        bytes += strlen(o->list.files[i].path) + 1;
    }
    o->text = calloc(1, bytes);
    o->entries = malloc((o->list.count + 1) * sizeof(*o->entries));
    char *to = o->text;
    for (size_t i = 0; to && o->entries && i < o->list.count; i++) {
        size_t size = strlen(o->list.files[i].path) + 1;
        memcpy(to, o->list.files[i].path, size);
        o->entries[o->count++] = make_entry(to, o->list.files[i].flags);
        to += size;
    }
    return o;
}

static void *listing_thread(void *context) {
    cbm_editor_files_t *f = context;
    f->next = list_others(f->listed_root, f->uproject, f->third_party);
    atomic_store(&f->done, true);
    return NULL;
}

static void take_listing(cbm_editor_files_t *f) {
    (void)cbm_thread_join(&f->thread);
    f->running = false;
    f->listed_ms = cbm_now_ms();
    if (f->next && f->root && f->listed_root && _stricmp(f->root, f->listed_root) == 0) {
        free_others(f->others);
        f->others = f->next;
    } else {
        free_others(f->next);
    }
    f->next = NULL;
}

static void set_text(char **at, const char *text) {
    free(*at);
    *at = text && *text ? _strdup(text) : NULL;
}

static void start_listing(cbm_editor_files_t *f, const char *uproject, const char *third_party) {
    set_text(&f->listed_root, f->root);
    set_text(&f->uproject, uproject);
    set_text(&f->third_party, third_party);
    atomic_store(&f->done, false);
    f->wanted = false;
    f->running = f->listed_root && cbm_thread_create(&f->thread, 0, listing_thread, f) == 0;
}

/* ---- public ---- */

cbm_editor_files_t *cbm_editor_files_new(void) {
    return calloc(1, sizeof(cbm_editor_files_t));
}

void cbm_editor_files_free(cbm_editor_files_t *f) {
    if (!f) {
        return;
    }
    if (f->running) {
        take_listing(f);
    }
    free_others(f->others);
    free(f->entries);
    free(f->root);
    free(f->listed_root);
    free(f->uproject);
    free(f->third_party);
    free(f);
}

bool cbm_editor_files_use(cbm_editor_files_t *f, const cbm_name_index_t *ix, uint64_t version, const char *uproject,
                          const char *third_party, bool changed) {
    enum { PAUSE_MS = 5000 }; /* between two listings */
    if (!f || !ix || !take_index(f, ix, version)) {
        return false;
    }
    if (!f->root || _stricmp(f->root, ix->root) != 0) {
        set_text(&f->root, ix->root);
        free_others(f->others);
        f->others = NULL;
        f->listed_ms = 0;
        changed = true;
    }
    f->wanted |= changed;
    if (f->running && atomic_load(&f->done)) {
        take_listing(f);
    }
    if (f->wanted && !f->running && (!f->listed_ms || cbm_now_ms() - f->listed_ms > PAUSE_MS)) {
        start_listing(f, uproject, third_party);
    }
    return true;
}

bool cbm_editor_files_partial(const cbm_editor_files_t *f) {
    return !f->others && f->running;
}

/* ---- the search ---- */

enum { MAX_WORDS = 16, IN_PATH = 30, IN_PATH_WITH_GAPS = 50, EXTENSION = 1, STEM = 2, NOT_OPEN = 16 };

typedef struct {
    cbm_name_pattern_t pattern;
    bool path;               /* has a '/': only the path counts */
    bool unwanted;           /* "-test" */
    cbm_name_pattern_t bare; /* "world" for ".world", which is the start of a name, too; else empty */
    int choice;              /* "a b, c" are two */
} word_t;

typedef struct {
    uint64_t rank; /* less is better */
    const entry_t *entry;
} hit_t;

typedef struct {
    hit_t *best; /* a heap, the worst one on top */
    int count;
    uint32_t total;
} part_t;

typedef struct {
    const cbm_editor_files_t *files;
    const cbm_editor_files_query_t *query;
    word_t words[MAX_WORDS]; /* sorted by `choice` */
    int word_count, limit;
    bool choices;  /* there are words that are wanted */
    entry_t *open; /* the files that are open in the editor */
    uint32_t open_count;
    char *open_text;
    bool no_project; /* there is no game: what is empty means all own files */
    part_t *parts;   /* one per block */
} search_t;

/* Where the lower-case `text` stands in the path, at or behind `from`; -1 if it does not. */
static int find_in_path(const entry_t *e, uint32_t from, const char *text, uint32_t len) {
    for (uint32_t i = from; i + len <= e->path_len; i++) {
        uint32_t k = 0;
        while (k < len && cbm_name_lower(e->path[i + k]) == text[k]) {
            k++;
        }
        if (k == len) {
            return (int)i;
        }
    }
    return -1;
}

static uint32_t match_path(const cbm_name_pattern_t *p, const entry_t *e) {
    if (p->letters & ~e->path_letters) {
        return CBM_NM_NONE;
    }
    if (find_in_path(e, 0, p->lower, p->len) >= 0) {
        return IN_PATH;
    }
    if (!memchr(p->lower, '/', p->len)) {
        return CBM_NM_NONE;
    }
    uint32_t at = 0; /* "engine/world": the parts one after the other, with folders between them */
    for (const char *part = p->lower, *end = p->lower + p->len; part < end;) {
        const char *slash = memchr(part, '/', (size_t)(end - part));
        uint32_t len = (uint32_t)((slash ? slash : end) - part);
        int found = len ? find_in_path(e, at, part, len) : (int)at;
        const char *next =
            found >= 0 && slash ? memchr(e->path + found + len, '/', e->path_len - (size_t)found - len) : "";
        if (found < 0 || !next) {
            return CBM_NM_NONE;
        }
        at = slash ? (uint32_t)(next - e->path) + 1 : at;
        part = slash ? slash + 1 : end;
    }
    return IN_PATH_WITH_GAPS;
}

static const cbm_name_anchor_t ANYWHERE = {false, false}, AT_START = {true, false};

static uint32_t match_word(const word_t *w, const entry_t *e, bool by_letter) {
    const cbm_name_pattern_t *p = &w->pattern;
    if (w->path) {
        return match_path(p, e);
    }
    const char *name = e->path + e->name;
    uint32_t penalty = CBM_NM_NONE;
    if (w->bare.len && !(w->bare.letters & ~e->letters) && cbm_name_has_part(&w->bare, AT_START, name, e->name_len)) {
        return w->bare.len == e->stem_len ? STEM : CBM_NM_PREFIX;
    }
    if (!(p->letters & ~e->letters)) {
        if (p->len == e->stem_len && _strnicmp(name, p->text, p->len) == 0) {
            return STEM; /* "world" is World.h and World.cpp */
        }
        uint32_t tail = e->name_len - e->stem_len; /* "h", ".h" */
        if (tail && (p->len == tail || p->len + 1 == tail) &&
            _strnicmp(name + e->name_len - p->len, p->text, p->len) == 0) {
            return EXTENSION;
        }
        penalty = cbm_name_match(p, name, e->name_len);
        if (by_letter && penalty != CBM_NM_NONE && !cbm_name_has_part(p, ANYWHERE, name, e->name_len)) {
            penalty = CBM_NM_NONE;
        }
    }
    /* A bare abbreviation is worth less than a folder of this name. */
    uint32_t in_path = penalty >= CBM_NM_ABBREVIATION ? match_path(p, e) : CBM_NM_NONE;
    return in_path < penalty ? in_path + IN_PATH : penalty;
}

/* Letter by letter, and no folders unless the word has a '/': "-engine" must not hide the whole engine. */
static bool is_unwanted(const word_t *w, const entry_t *e) {
    const char *name = e->path + e->name;
    return w->path ? match_path(&w->pattern, e) != CBM_NM_NONE
                   : cbm_name_has_part(&w->pattern, ANYWHERE, name, e->name_len) ||
                         (w->bare.len && cbm_name_has_part(&w->bare, AT_START, name, e->name_len));
}

/* All words of one of the choices have to fit; the best choice counts. */
static uint32_t match_words(const search_t *s, const entry_t *e) {
    uint32_t best = s->choices ? CBM_NM_NONE : 0;
    for (int k = 0; k < s->word_count;) {
        int choice = s->words[k].choice;
        uint32_t penalty = 0;
        for (; k < s->word_count && s->words[k].choice == choice; k++) {
            if (s->words[k].unwanted) {
                if (is_unwanted(&s->words[k], e)) {
                    return CBM_NM_NONE;
                }
            } else if (penalty != CBM_NM_NONE) {
                uint32_t own = match_word(&s->words[k], e, s->query->no_abbreviations);
                penalty = own == CBM_NM_NONE ? own : penalty + own + (penalty + own == CBM_NM_NONE);
            }
        }
        if (choice && penalty != CBM_NM_NONE && (best == CBM_NM_NONE || penalty < best)) {
            best = penalty;
        }
    }
    return best;
}

static bool is_open(const search_t *s, const entry_t *e) {
    for (uint32_t i = 0; i < s->open_count; i++) {
        if (s->open[i].path_len == e->path_len && _stricmp(s->open[i].path, e->path) == 0) {
            return true;
        }
    }
    return false;
}

static uint32_t origin_penalty(uint32_t flags) {
    return flags & CBM_FILEF_PROJECT ? 0 : flags & CBM_FILEF_THIRD_PARTY ? 16 : flags & CBM_FILEF_PLUGIN ? 4 : 3;
}

static bool is_worse(const hit_t *a, const hit_t *b) {
    return a->rank != b->rank ? a->rank > b->rank : a->entry > b->entry;
}

static void sift_down(hit_t *heap, int count, int at) {
    hit_t moved = heap[at];
    for (int child = 2 * at + 1; child < count; child = 2 * at + 1) {
        child += child + 1 < count && is_worse(&heap[child + 1], &heap[child]);
        if (!is_worse(&heap[child], &moved)) {
            break;
        }
        heap[at] = heap[child];
        at = child;
    }
    heap[at] = moved;
}

static void keep(part_t *part, int limit, hit_t hit) {
    if (part->count == limit) {
        if (is_worse(&part->best[0], &hit)) {
            part->best[0] = hit;
            sift_down(part->best, limit, 0);
        }
        return;
    }
    int at = part->count++;
    for (; at && is_worse(&hit, &part->best[(at - 1) / 2]); at = (at - 1) / 2) {
        part->best[at] = part->best[(at - 1) / 2];
    }
    part->best[at] = hit;
}

static const entry_t *entry_at(const cbm_editor_files_t *f, uint32_t i) {
    return i < f->count ? &f->entries[i] : &f->others->entries[i - f->count];
}

static uint32_t entry_count(const cbm_editor_files_t *f) {
    return f->count + (f->others ? f->others->count : 0);
}

static bool origin_wanted(const search_t *s, const entry_t *e) {
    uint32_t origin = cbm_origin_of(e->flags);
    if (s->no_project && origin == CBM_ORIGIN_ENGINE) {
        origin |= CBM_ORIGIN_PROJECT; /* no game: all own code is one project */
    }
    return !s->query->origins || (origin & s->query->origins);
}

/* The files that are open in the editor, and also those that the project does not have. */
static void search_open(search_t *s, part_t *part) {
    for (uint32_t i = 0; i < s->open_count; i++) {
        const entry_t *e = &s->open[i];
        uint32_t penalty = origin_wanted(s, e) ? match_words(s, e) : CBM_NM_NONE;
        if (penalty != CBM_NM_NONE) {
            uint64_t rank = s->choices ? (uint64_t)(penalty + origin_penalty(e->flags)) << 32 |
                                             (uint64_t)e->name_len << 16 | e->path_len
                                       : i;
            part->total++;
            keep(part, s->limit, (hit_t){rank, e});
        }
    }
}

static void search_block(int block, void *context) {
    search_t *s = context;
    part_t *part = &s->parts[block];
    uint32_t end = entry_count(s->files), i = (uint32_t)block * BLOCK;
    end = i + BLOCK < end ? i + BLOCK : end;
    part->best = malloc((size_t)(s->limit < BLOCK ? s->limit : BLOCK) * sizeof(*part->best));
    for (; part->best && i < end; i++) {
        const entry_t *e = entry_at(s->files, i);
        if (!origin_wanted(s, e) ||
            (!s->choices && (s->no_project ? e->flags & CBM_FILEF_THIRD_PARTY : !(e->flags & CBM_FILEF_PROJECT)))) {
            continue;
        }
        uint32_t penalty = match_words(s, e);
        if (penalty == CBM_NM_NONE || is_open(s, e) ||
            /* extra extensions of the user's config are in both lists */
            (i >= s->files->count && ni_find_file(s->files->ix, e->path) >= 0)) {
            continue;
        }
        part->total++;
        uint64_t rank = (uint64_t)(penalty + NOT_OPEN + origin_penalty(e->flags)) << 32;
        rank |= s->choices ? (uint64_t)e->name_len << 16 | e->path_len : i >= s->files->count; /* C and C++ first */
        keep(part, s->limit < BLOCK ? s->limit : BLOCK, (hit_t){rank, e});
    }
}

static int compare_hits(const void *a, const void *b) {
    const hit_t *x = a, *y = b;
    if (x->rank == y->rank) {
        return _stricmp(x->entry->path, y->entry->path);
    }
    return x->rank < y->rank ? -1 : 1;
}

/* The paths are copied behind the items. */
static bool finish(hit_t *hits, size_t count, int limit, cbm_editor_file_list_t *out) {
    qsort(hits, count, sizeof(*hits), compare_hits);
    out->count = count < (size_t)limit ? (int)count : limit;
    size_t items = ((size_t)out->count + 1) * sizeof(*out->items), bytes = items;
    for (int i = 0; i < out->count; i++) {
        bytes += strlen(hits[i].entry->path) + 1;
    }
    out->items = calloc(1, bytes);
    char *to = (char *)out->items + items;
    for (int i = 0; out->items && i < out->count; i++) {
        size_t size = strlen(hits[i].entry->path) + 1;
        memcpy(to, hits[i].entry->path, size);
        out->items[i] = (cbm_editor_file_t){to, hits[i].entry->flags};
        to += size;
    }
    return out->items != NULL;
}

/* "-word", ".word", "folder/", and a choice of them after each comma. */
static bool add_words(search_t *s, char *text) {
    static const char blanks[] = " \t\r\n\"";
    int choice = 1;
    for (char *c = text; *c; c++) {
        *c = *c == '\\' ? '/' : *c;
    }
    for (char *at = text; *(at += strspn(at, blanks));) {
        if (*at == ',') {
            choice++;
            at++;
            continue;
        }
        size_t len = strcspn(at, " \t\r\n\",");
        char *word = at;
        at += len;
        if (s->word_count == MAX_WORDS) {
            break;
        }
        word_t *w = &s->words[s->word_count];
        w->unwanted = len > 1 && word[0] == '-';
        word += w->unwanted;
        len -= w->unwanted;
        w->path = memchr(word, '/', len) != NULL;
        w->choice = w->unwanted ? 0 : choice; /* what is unwanted is so for all choices */
        s->choices |= !w->unwanted;
        s->word_count++;
        if (!cbm_name_pattern_init(&w->pattern, word, len) ||
            (!w->path && len > 1 && word[0] == '.' && !cbm_name_pattern_init(&w->bare, word + 1, len - 1))) {
            return false;
        }
        for (; w > s->words && w[-1].choice > w->choice; w--) {
            word_t swap = w[-1];
            w[-1] = *w;
            *w = swap;
        }
    }
    return true;
}

/* As ni_find_file(), but in any case: an editor knows a file by the name it was opened with. */
static int32_t find_in_any_case(const cbm_name_index_t *ix, const char *path) {
    uint32_t low = 0;
    for (uint32_t high = ix->head->files; low < high;) {
        uint32_t mid = low + (high - low) / 2;
        int order = _stricmp(ni_file_path(ix, mid), path);
        if (order == 0) {
            return (int32_t)mid;
        }
        if (order < 0) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return NI_NONE;
}

/* Of a file that is not in the index; a path with ':' is outside of the root. */
static uint32_t flags_of_path(const cbm_name_index_t *ix, const char *path) {
    size_t project = strlen(ix->project);
    return project && !strchr(path, ':') &&
                   (strcmp(ix->project, ".") == 0 ||
                    (_strnicmp(path, ix->project, project) == 0 && path[project] == '/'))
               ? CBM_FILEF_PROJECT
               : 0;
}

static bool add_open(search_t *s) {
    size_t bytes = CBM_NM_READABLE;
    for (int i = 0; i < s->query->open_count; i++) {
        bytes += strlen(s->query->open[i]) + 1;
    }
    s->open = malloc(((size_t)s->query->open_count + 1) * sizeof(*s->open));
    char *to = s->open_text = calloc(1, bytes);
    const cbm_name_index_t *ix = s->files->ix;
    for (int i = 0; to && s->open && i < s->query->open_count; i++) {
        size_t size = strlen(s->query->open[i]) + 1;
        memcpy(to, s->query->open[i], size);
        int32_t file = find_in_any_case(ix, to);
        entry_t e = file >= 0 ? make_entry(ni_file_path(ix, file), ix->files[file].flags)
                              : make_entry(to, flags_of_path(ix, to));
        if (size > 1 && !is_open(s, &e)) {
            s->open[s->open_count++] = e;
        }
        to += size;
    }
    return s->open && s->open_text;
}

bool cbm_editor_files_find(const cbm_editor_files_t *f, const cbm_editor_files_query_t *query,
                           cbm_editor_file_list_t *out) {
    *out = (cbm_editor_file_list_t){0};
    search_t s = {.files = f, .query = query, .limit = query->limit < 1 ? 1 : query->limit};
    s.no_project = !f->ix->project[0];
    int blocks = (int)((entry_count(f) + BLOCK - 1) / BLOCK);
    char *text = _strdup(query->text ? query->text : "");
    s.parts = calloc((size_t)blocks + 1, sizeof(*s.parts));
    bool done = text && s.parts && add_words(&s, text) && add_open(&s);
    if (done) {
        cbm_pool_for(blocks, 0, search_block, &s);
        s.parts[blocks].best = malloc((size_t)s.limit * sizeof(hit_t)); /* one more part, for the open files */
        if (s.parts[blocks].best) {
            search_open(&s, &s.parts[blocks]);
        }
    }
    size_t count = 0;
    blocks++;
    for (int i = 0; done && i < blocks; i++) {
        done = s.parts[i].best != NULL;
        count += (size_t)s.parts[i].count;
        out->total += s.parts[i].total;
    }
    hit_t *all = done ? malloc((count + 1) * sizeof(*all)) : NULL;
    count = 0;
    for (int i = 0; s.parts && i < blocks; i++) {
        if (all) {
            memcpy(all + count, s.parts[i].best, (size_t)s.parts[i].count * sizeof(*all));
            count += (size_t)s.parts[i].count;
        }
        free(s.parts[i].best);
    }
    done = all && finish(all, count, s.limit, out);
    for (int i = 0; i < s.word_count; i++) {
        cbm_name_pattern_free(&s.words[i].pattern);
        cbm_name_pattern_free(&s.words[i].bare);
    }
    free(s.open);
    free(s.open_text);
    free(all);
    free(s.parts);
    free(text);
    return done;
}

/* ---- header and source ---- */

typedef enum { NO_SIDE = 0, HEADER, SOURCE, PART /* .inl */ } side_t;

static side_t side_of(const char *path) {
    static const char *const headers[] = {".h", ".hpp", ".hh", ".hxx", ".h++", ".isph", NULL};
    static const char *const sources[] = {".cpp", ".c", ".cc", ".cxx", ".c++", ".m", ".mm", ".ispc", NULL};
    static const char *const parts[] = {".inl", ".inc", ".ipp", ".tpp", NULL};
    const char *dot = strrchr(path, '.');
    return !dot                  ? NO_SIDE
           : is_in(dot, headers) ? HEADER
           : is_in(dot, sources) ? SOURCE
           : is_in(dot, parts)   ? PART
                                 : NO_SIDE;
}

/* The next folder of a path that says more than "headers are here"; its length in *len, NULL at the
 * end. */
static const char *next_folder(const char **at, size_t *len) {
    static const char *const plain[] = {"Public", "Private", "Classes", "Internal", "Include",
                                        "Inc",    "Src",     "Source",  NULL};
    for (const char *end; (end = strchr(*at, '/')) != NULL;) {
        const char *folder = *at;
        *len = (size_t)(end - folder);
        *at = end + 1;
        bool skip = false;
        for (int i = 0; plain[i] && !skip; i++) {
            skip = strlen(plain[i]) == *len && _strnicmp(plain[i], folder, *len) == 0;
        }
        if (!skip) {
            return folder;
        }
    }
    return NULL;
}

/* How many folders lie between two files. */
static int distance(const char *a, const char *b) {
    int steps = 0;
    bool apart = false;
    for (;;) {
        size_t a_len = 0, b_len = 0;
        const char *x = next_folder(&a, &a_len), *y = next_folder(&b, &b_len);
        if (!x && !y) {
            return steps;
        }
        apart |= !x || !y || a_len != b_len || _strnicmp(x, y, a_len) != 0;
        steps += apart * ((x != NULL) + (y != NULL));
    }
}

bool cbm_editor_files_counterpart(const cbm_editor_files_t *f, const char *path, cbm_editor_file_list_t *out) {
    enum { MOST = 64, NEAR_BY = 2, FAR_AWAY = 4 };
    *out = (cbm_editor_file_list_t){0};
    entry_t own = make_entry(path, 0);
    side_t side = side_of(path);
    hit_t hits[MOST];
    size_t count = 0, near_by = 0;
    for (uint32_t i = 0; side && i < f->count && count < MOST; i++) {
        const entry_t *e = &f->entries[i];
        if (e->stem_len != own.stem_len || _strnicmp(e->path + e->name, path + own.name, own.stem_len) != 0) {
            continue;
        }
        side_t other = side_of(e->path);
        int far_away = distance(e->path, path);
        if (!other || other == side || far_away > FAR_AWAY) {
            continue;
        }
        uint64_t order = other == PART ? 1 : 0;
        uint64_t rank = order << 32 | (uint64_t)far_away << 16 | e->path_len;
        if (far_away <= NEAR_BY) {
            hits[near_by++] = (hit_t){rank, e}; /* those further away are other files of the same name */
            count = near_by;
        } else if (!near_by) {
            hits[count++] = (hit_t){rank, e};
        }
    }
    out->total = (uint32_t)count;
    return finish(hits, count, MOST, out);
}
