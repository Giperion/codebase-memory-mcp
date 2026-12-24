/* Which file an "#include" means. The include paths of the build are not known: it is the file next to the source, or
 * the one whose path ends as written, the nearest first. */
#include "names/name_join.h"

#include "names/name_match.h"
#include "names/pool.h"
#include "refs/refs_data.h"

enum { FILE_CHUNK = 128, BUCKET_BITS = 18 };
/* How well a file fits to an #include. */
enum { SAME_FOLDER = 1000, PER_FOLDER = 4, OPEN_FOLDER = 10, ROOT_FOLDER = 10, ASIDE_FOLDER = -8, OTHER_PLATFORM = -6 };

typedef struct {
    uint64_t hash; /* of the last part of the path, whatever its case */
    uint32_t file;
} named_file_t;

typedef struct {
    const ni_join_t *join;
    ni_link_t *links;
    named_file_t *files; /* sorted */
    uint32_t *lengths;
    int8_t *bonus;
    uint32_t bucket[(1 << BUCKET_BITS) + 1]; /* first of `files` by the high bits of the hash */
} resolver_t;

static uint64_t lower_hash(const char *text, size_t len) {
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < len; i++) {
        hash = (hash ^ (uint8_t)cbm_name_lower(text[i])) * 1099511628211ull;
    }
    return hash;
}

/* Where the last part of a path starts. */
static size_t file_part(const char *path, size_t len) {
    while (len && path[len - 1] != '/') {
        len--;
    }
    return len;
}

static bool is_below(const char *path, const char *const *folders) {
    while (*folders && !strstr(path, *folders)) {
        folders++;
    }
    return *folders != NULL;
}

static void describe_files(int chunk, void *ctx) {
    resolver_t *r = ctx;
    uint32_t end = (uint32_t)(chunk + 1) * FILE_CHUNK;
    for (uint32_t i = (uint32_t)chunk * FILE_CHUNK; i < end && i < r->join->file_count; i++) {
        const char *path = r->join->files[i].in->path;
        r->lengths[i] = (uint32_t)strlen(path);
        r->bonus[i] = (int8_t)((is_below(path, cbm_refs_open_folders) ? OPEN_FOLDER : 0) +
                               (is_below(path, cbm_refs_aside_folders) ? ASIDE_FOLDER : 0) +
                               (is_below(path, cbm_refs_platform_folders) ? OTHER_PLATFORM : 0));
        size_t start = file_part(path, r->lengths[i]);
        r->files[i] = (named_file_t){lower_hash(path + start, r->lengths[i] - start), i};
    }
}

static int compare_named(const void *left, const void *right) {
    const named_file_t *a = left, *b = right;
    return a->hash != b->hash ? (a->hash < b->hash ? -1 : 1) : a->file < b->file ? -1 : a->file > b->file;
}

/* The path as written, with '/' and without leading "./" and "../". Returns its length, 0 if it is too long. */
static size_t clean_path(const char *text, uint32_t len, char *out, size_t cap) {
    if (len >= cap) {
        return 0;
    }
    for (uint32_t i = 0; i < len; i++) {
        out[i] = text[i] == '\\' ? '/' : text[i];
    }
    out[len] = '\0';
    size_t skip = 0;
    while (strncmp(out + skip, "../", 3) == 0 || strncmp(out + skip, "./", 2) == 0) {
        skip += out[skip + 1] == '/' ? 2 : 3;
    }
    memmove(out, out + skip, len - skip + 1);
    return len - skip;
}

/* Does `folder`, which ends with a slash, end with one of these? Then headers are written relative to it. */
static bool is_root(const char *path, size_t folder) {
    for (const char *const *f = cbm_refs_root_folders; *f; f++) {
        size_t len = strlen(*f);
        if (folder >= len && _strnicmp(path + folder - len, *f, len) == 0) {
            return true;
        }
    }
    return false;
}

/* How near `path` is to the file `own`, whose folder is `folder` characters long. */
static int score_of(const char *path, size_t len, const char *own, size_t folder, size_t wanted) {
    int score = 0;
    for (size_t i = 0; i < folder && path[i] == own[i]; i++) {
        score += own[i] == '/' ? PER_FOLDER : 0;
    }
    return score + (len == folder + wanted && _strnicmp(path, own, folder) == 0 ? SAME_FOLDER : 0);
}

static uint32_t find_file(const resolver_t *r, uint32_t from, const char *wanted, size_t len) {
    const char *own = r->join->files[from].in->path;
    size_t folder = file_part(own, r->lengths[from]), start = file_part(wanted, len);
    uint64_t hash = lower_hash(wanted + start, len - start);
    uint32_t best = NI_NO_ID;
    int best_score = -1;
    for (uint32_t i = r->bucket[hash >> (64 - BUCKET_BITS)]; i < r->join->file_count && r->files[i].hash <= hash; i++) {
        uint32_t file = r->files[i].file;
        const char *path = r->join->files[file].in->path;
        size_t path_len = r->lengths[file];
        if (r->files[i].hash != hash || path_len < len || _strnicmp(path + path_len - len, wanted, len) != 0 ||
            (path_len > len && path[path_len - len - 1] != '/')) {
            continue;
        }
        int score = score_of(path, path_len, own, folder, len) + r->bonus[file] +
                    (is_root(path, path_len - len) ? ROOT_FOLDER : 0);
        if (score > best_score) {
            best_score = score;
            best = file;
        }
    }
    return best;
}

static void resolve_files(int chunk, void *ctx) {
    resolver_t *r = ctx;
    char wanted[1024];
    uint32_t end = (uint32_t)(chunk + 1) * FILE_CHUNK;
    for (uint32_t i = (uint32_t)chunk * FILE_CHUNK; i < end && i < r->join->file_count; i++) {
        const ni_file_t *file = &r->join->placed[i];
        for (uint32_t k = 0; k < file->link_count; k++) {
            ni_link_t *link = &r->links[file->links + k];
            const ni_name_row_t *name = &r->join->names[link->name];
            size_t len = clean_path(name->text, name->len, wanted, sizeof(wanted));
            link->file = len ? find_file(r, i, wanted, len) : NI_NO_ID;
        }
    }
}

static void fill_buckets(resolver_t *r) {
    uint32_t file = 0;
    for (uint32_t i = 0; i <= 1 << BUCKET_BITS; i++) {
        while (file < r->join->file_count && r->files[file].hash >> (64 - BUCKET_BITS) < i) {
            file++;
        }
        r->bucket[i] = file;
    }
}

bool ni_resolve_links(const ni_join_t *j, ni_link_t *links) {
    resolver_t *r = calloc(1, sizeof(*r));
    if (!r) {
        return false;
    }
    r->join = j;
    r->links = links;
    r->files = malloc((j->file_count + 1ull) * sizeof(*r->files));
    r->lengths = malloc((j->file_count + 1ull) * sizeof(*r->lengths));
    r->bonus = malloc(j->file_count + 1ull);
    int chunks = (int)((j->file_count + FILE_CHUNK - 1) / FILE_CHUNK);
    bool done = r->files && r->lengths && r->bonus;
    if (done) {
        cbm_pool_for(chunks, 0, describe_files, r);
        done = ni_parallel_sort(r->files, j->file_count, sizeof(*r->files), compare_named);
    }
    if (done) {
        fill_buckets(r);
        cbm_pool_for(chunks, 0, resolve_files, r);
    }
    free(r->files);
    free(r->lengths);
    free(r->bonus);
    free(r);
    return done;
}
