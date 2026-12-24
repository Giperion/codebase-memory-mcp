#include "names/name_modules.h"

#include "discover/ue_module.h"
#include "names/name_match.h"
#include "names/name_source.h"
#include "names/pool.h"
#include "refs/refs_data.h"

enum { MODULE_CHUNK = 32 };

/* NI_MODULES has for each header of a module, or once if there is none: a mark, the folder of the module, the header.
 * Both paths are relative to the root and end with a zero. */
enum { MARK_NONE = '0', MARK_CERTAIN = '1', MARK_LIKELY = '2' };

typedef struct {
    const char *path, *dir;
    cbm_ue_module_t found;
    const char *unread; /* why */
} module_t;

typedef struct {
    const ni_modules_from_t *from;
    module_t *modules;
    size_t count;
    CBMArena *arenas; /* one per chunk */
    _Atomic bool failed;
} reading_t;

typedef struct {
    char *text;
    size_t len, cap;
} text_t;

static bool add(text_t *out, char mark, const char *dir, const char *header) {
    size_t dir_size = strlen(dir) + 1, header_size = strlen(header) + 1, need = out->len + 1 + dir_size + header_size;
    if (need > out->cap) {
        char *grown = realloc(out->text, need * 2);
        if (!grown) {
            return false;
        }
        out->text = grown;
        out->cap = need * 2;
    }
    out->text[out->len] = mark;
    memcpy(out->text + out->len + 1, dir, dir_size);
    memcpy(out->text + out->len + 1 + dir_size, header, header_size);
    out->len = need;
    return true;
}

typedef struct {
    char mark;
    const char *dir, *header;
} entry_t;

/* The entry at `*at`; false at the end, or where the text is damaged. */
static bool next_entry(const char *text, uint64_t size, uint64_t *at, entry_t *entry) {
    if (*at + 1 >= size) {
        return false;
    }
    const char *dir = text + *at + 1, *end = text + size;
    const char *dir_end = memchr(dir, 0, (size_t)(end - dir));
    const char *header_end = dir_end && dir_end + 1 < end ? memchr(dir_end + 1, 0, (size_t)(end - dir_end - 1)) : NULL;
    if (!header_end) {
        return false;
    }
    *entry = (entry_t){text[*at], dir, dir_end + 1};
    *at = (uint64_t)(header_end + 1 - text);
    return true;
}

/* ---- reading ---- */

static void read_chunk(int chunk, void *context) {
    reading_t *r = context;
    const ni_modules_from_t *from = r->from;
    CBMArena *arena = &r->arenas[chunk];
    cbm_arena_init(arena);
    size_t root_len = wcslen(from->root);
    wchar_t *path = malloc(CBM_SOURCE_PATH * sizeof(*path));
    if (!path) {
        r->failed = true;
        return;
    }
    wmemcpy(path, from->root, root_len);
    cbm_source_t source = {0};
    size_t end = (size_t)(chunk + 1) * MODULE_CHUNK;
    for (size_t i = (size_t)chunk * MODULE_CHUNK; i < end && i < r->count; i++) {
        const cbm_listed_file_t *file = &from->list->modules[i];
        module_t *m = &r->modules[i];
        const char *slash = strrchr(file->path, '/');
        m->path = file->path;
        m->dir = cbm_arena_strndup(arena, file->path, slash ? (size_t)(slash - file->path) : 0);
        cbm_source_status_t status =
            cbm_source_read_below(&source, from->volume, path, root_len, file->path, file->id, file->size);
        if (!m->dir || status == CBM_SOURCE_NO_MEMORY) {
            r->failed = true;
        } else if (status == CBM_SOURCE_UNREADABLE) {
            m->unread = cbm_source_status_text(status);
        } else if (status == CBM_SOURCE_OK) {
            cbm_ue_module_read(arena, source.text, &m->found);
            for (size_t k = 0; k < m->found.count; k++) {
                m->found.headers[k].path = cbm_ue_module_path(arena, m->dir, m->found.headers[k].path);
            }
        }
    }
    cbm_source_free(&source);
    free(path);
}

static int compare_modules(const void *left, const void *right) {
    const module_t *a = left, *b = right;
    int order = ni_compare_folded(a->dir, strlen(a->dir), b->dir, strlen(b->dir));
    return order ? order : ni_compare_folded(a->path, strlen(a->path), b->path, strlen(b->path));
}

static bool same_headers(const cbm_ue_module_t *a, const cbm_ue_module_t *b) {
    bool same = a->count == b->count;
    for (size_t i = 0; same && i < a->count; i++) {
        const char *one = a->headers[i].path, *other = b->headers[i].path;
        same = one && other && strcmp(one, other) == 0;
    }
    return same;
}

/* What the old index has of a folder. `below`: it ends with a slash, and all folders in it that have no module now
 * count, too. */
static bool take_old(const reading_t *r, const char *folder, bool below, text_t *out) {
    const cbm_name_index_t *old = r->from->old;
    entry_t entry;
    size_t len = strlen(folder);
    len -= below && len; /* the slash at its end */
    for (uint64_t at = 0; old && next_entry(old->modules, old->module_bytes, &at, &entry);) {
        bool wanted = below
                          ? _strnicmp(entry.dir, folder, len) == 0 && (!len || !entry.dir[len] || entry.dir[len] == '/')
                          : _stricmp(entry.dir, folder) == 0;
        for (size_t i = 0; below && wanted && i < r->count; i++) {
            wanted = _stricmp(r->modules[i].dir, entry.dir) != 0;
        }
        if (wanted && !add(out, entry.mark, entry.dir, entry.header)) {
            return false;
        }
    }
    return true;
}

/* All modules of one folder: UnrealBuildTool compiles its sources for each of them. */
static bool write_folder(const reading_t *r, const module_t *first, const module_t *end, text_t *out) {
    bool agree = true, any = false;
    for (const module_t *m = first; m < end; m++) {
        if (m->unread) {
            return take_old(r, first->dir, false, out);
        }
        agree &= same_headers(&m->found, &first->found);
    }
    for (const module_t *m = first; m < (agree ? first + 1 : end); m++) {
        for (size_t i = 0; i < m->found.count; i++) {
            const cbm_forced_header_t *h = &m->found.headers[i];
            any |= h->path != NULL;
            if (h->path && !add(out, h->likely || !agree ? MARK_LIKELY : MARK_CERTAIN, first->dir, h->path)) {
                return false;
            }
        }
    }
    return any || add(out, MARK_NONE, first->dir, "");
}

typedef struct {
    entry_t entry;
    uint64_t number;
} sorted_t;

static int compare_entries(const void *left, const void *right) {
    const sorted_t *a = left, *b = right;
    int order = ni_compare_folded(a->entry.dir, strlen(a->entry.dir), b->entry.dir, strlen(b->entry.dir));
    return order ? order : a->number < b->number ? -1 : a->number > b->number;
}

/* Those of folders that cannot be read stand at the end: put them where they belong. */
static bool sort_entries(text_t *text) {
    text_t out = {0};
    entry_t entry;
    uint64_t count = 0;
    for (uint64_t at = 0; next_entry(text->text, text->len, &at, &entry);) {
        count++;
    }
    sorted_t *all = malloc((count + 1) * sizeof(*all));
    bool ok = all != NULL;
    for (uint64_t at = 0, i = 0; ok && next_entry(text->text, text->len, &at, &entry); i++) {
        all[i] = (sorted_t){entry, i};
    }
    if (ok) {
        qsort(all, count, sizeof(*all), compare_entries);
    }
    for (uint64_t i = 0; ok && i < count; i++) {
        ok = add(&out, all[i].entry.mark, all[i].entry.dir, all[i].entry.header);
    }
    free(all);
    free(text->text);
    *text = out;
    return ok;
}

static bool write_modules(reading_t *r, text_t *out) {
    qsort(r->modules, r->count, sizeof(*r->modules), compare_modules);
    for (size_t i = 0, end; i < r->count; i = end) {
        for (end = i + 1; end < r->count && _stricmp(r->modules[end].dir, r->modules[i].dir) == 0;) {
            end++;
        }
        if (!write_folder(r, &r->modules[i], &r->modules[end], out)) {
            return false;
        }
    }
    for (size_t i = 0; i < r->from->list->unreadable_count; i++) {
        if (!take_old(r, r->from->list->unreadable[i], true, out)) {
            return false;
        }
    }
    return !r->from->list->unreadable_count || !out->len || sort_entries(out);
}

bool ni_read_modules(cbm_name_builder_t *b, const ni_modules_from_t *from) {
    size_t count = from->list->module_count, chunks = (count + MODULE_CHUNK - 1) / MODULE_CHUNK;
    reading_t r = {.from = from, .count = count};
    r.modules = calloc(count + 1, sizeof(*r.modules));
    r.arenas = calloc(chunks + 1, sizeof(*r.arenas));
    text_t text = {0};
    bool done = r.modules && r.arenas;
    if (done) {
        cbm_pool_for((int)chunks, 0, read_chunk, &r);
        for (size_t i = 0; i < count; i++) {
            if (r.modules[i].unread) {
                from->on_unread(from->context, r.modules[i].path, r.modules[i].unread);
            }
        }
        done = !r.failed && write_modules(&r, &text);
        for (size_t i = 0; i < chunks; i++) {
            cbm_arena_destroy(&r.arenas[i]);
        }
    }
    free(r.modules);
    free(r.arenas);
    free(b->modules);
    b->modules = text.text;
    b->module_bytes = done ? text.len : 0;
    return done;
}

/* ---- which files have which headers ---- */

static int compare_start(const char *path, const char *start, size_t len) {
    for (size_t i = 0; i < len; i++) {
        int difference = (uint8_t)cbm_name_lower(path[i]) - (uint8_t)cbm_name_lower(start[i]);
        if (difference || !path[i]) {
            return difference;
        }
    }
    return 0;
}

/* The first file whose path does not start like `start` or anything before it; with `after` also not like `start`. */
static uint32_t bound(const ni_join_t *j, const char *start, size_t len, bool after) {
    uint32_t low = 0;
    for (uint32_t high = j->file_count; low < high;) {
        uint32_t mid = low + (high - low) / 2;
        int order = compare_start(j->files[mid].in->path, start, len);
        if (order < 0 || (after && !order)) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low;
}

static uint32_t find_header(const ni_join_t *j, const char *path) {
    uint32_t file = bound(j, path, strlen(path) + 1, false); /* with the zero */
    return file < j->file_count && _stricmp(j->files[file].in->path, path) == 0 ? file : NI_NO_ID;
}

/* Nobody compiles C or Objective-C with a header for C++ in front of it. */
static bool takes_forced(const char *path) {
    const char *tail = strrchr(path, '.');
    for (const char *const *t = cbm_refs_unforced_tails; tail && *t; t++) {
        if (_stricmp(tail, *t) == 0) {
            return false;
        }
    }
    return true;
}

static bool add_row(ni_join_t *j, uint32_t file, bool likely) {
    if (j->forced_count == j->forced_cap) {
        uint32_t cap = j->forced_cap ? j->forced_cap * 2 : 64;
        ni_forced_t *grown = realloc(j->forced, cap * sizeof(*grown));
        if (!grown) {
            return false;
        }
        j->forced = grown;
        j->forced_cap = cap;
    }
    j->forced[j->forced_count++] = (ni_forced_t){file, likely};
    return true;
}

bool ni_join_modules(ni_join_t *j) {
    const cbm_name_builder_t *b = j->b;
    entry_t entry, next;
    uint64_t at = 0;
    bool more = next_entry(b->modules, b->module_bytes, &at, &next);
    if (!add_row(j, NI_NO_ID, false)) {
        return false;
    }
    while (more) { /* a folder comes in front of those in it: the inner ones have the last word */
        char start[4096];
        uint32_t row = j->forced_count;
        entry = next;
        do {
            uint32_t header = next.mark == MARK_NONE ? NI_NO_ID : find_header(j, next.header);
            if (header != NI_NO_ID && !add_row(j, header, next.mark == MARK_LIKELY)) {
                return false;
            }
            more = next_entry(b->modules, b->module_bytes, &at, &next);
        } while (more && _stricmp(next.dir, entry.dir) == 0);
        row = j->forced_count > row ? row : 0;
        if (row && !add_row(j, NI_NO_ID, false)) {
            return false;
        }
        int len = snprintf(start, sizeof(start), "%s%s", entry.dir, *entry.dir ? "/" : "");
        if (len >= (int)sizeof(start)) {
            continue;
        }
        uint32_t end = bound(j, start, (size_t)len, true);
        for (uint32_t i = bound(j, start, (size_t)len, false); i < end; i++) {
            j->placed[i].forced = row && takes_forced(j->files[i].in->path) ? row : 0;
        }
    }
    return true;
}

bool ni_exclude_included(const ni_join_t *j, ni_file_t *files, const ni_link_t *links) {
    uint32_t *queue = j->forced_count > 1 ? malloc((j->file_count + 1ull) * sizeof(*queue)) : NULL;
    uint32_t *seen = queue ? calloc(j->file_count + 1ull, sizeof(*seen)) : NULL;
    for (uint32_t row = 1; seen && row < j->forced_count; row++) { /* until NI_NO_ID */
        uint32_t own = row, count = 0;
        for (; j->forced[row].file != NI_NO_ID; row++) {
            if (seen[j->forced[row].file] != own) {
                seen[j->forced[row].file] = own;
                queue[count++] = j->forced[row].file;
            }
        }
        for (uint32_t i = 0; i < count; i++) {
            ni_file_t *file = &files[queue[i]];
            file->forced = file->forced == own ? 0 : file->forced;
            for (uint32_t k = 0; k < file->link_count; k++) {
                uint32_t to = links[file->links + k].file;
                if (to != NI_NO_ID && seen[to] != own) {
                    seen[to] = own;
                    queue[count++] = to;
                }
            }
        }
    }
    bool done = seen || j->forced_count <= 1;
    free(queue);
    free(seen);
    return done;
}
