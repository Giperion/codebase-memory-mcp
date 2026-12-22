/* The index file: mapping it, checking it, replacing it while others read it. */
#include "names/name_internal.h"

#include <stdatomic.h>

#include "names/name_match.h"
#include "names/pool.h"

int ni_compare_folded(const char *a, size_t a_len, const char *b, size_t b_len) {
    size_t len = a_len < b_len ? a_len : b_len;
    for (size_t i = 0; i < len; i++) {
        if (a[i] != b[i]) {
            int difference = (uint8_t)cbm_name_lower(a[i]) - (uint8_t)cbm_name_lower(b[i]);
            if (difference) {
                return difference;
            }
        }
    }
    if (a_len != b_len) {
        return a_len < b_len ? -1 : 1;
    }
    return memcmp(a, b, len);
}

/* ---- opening ---- */

/* The checked part is one block: header, then root, languages and lengths. */
uint64_t ni_checksum(const ni_header_t *head, const char *base) {
    ni_header_t copy = *head;
    copy.checksum = 0;
    uint64_t hash = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < sizeof(copy); i++) {
        hash = (hash ^ ((const uint8_t *)&copy)[i]) * 0x100000001B3ull;
    }
    uint64_t end = head->span[NI_LENGTHS].offset + head->span[NI_LENGTHS].size;
    for (uint64_t i = sizeof(copy); i < end; i++) {
        hash = (hash ^ (uint8_t)base[i]) * 0x100000001B3ull;
    }
    return hash;
}

/* ---- the rest: read as a whole, so it is worth to be fast ---- */

enum { CHECK_BLOCK = 1024 * 1024 };

typedef struct {
    const char *data;
    uint64_t size;
    _Atomic uint64_t sum;
} body_t;

static uint64_t mix(uint64_t a, uint64_t b) {
    unsigned __int128 product = (unsigned __int128)a * b;
    return (uint64_t)product ^ (uint64_t)(product >> 64);
}

static void check_block(int index, void *context) {
    body_t *body = context;
    uint64_t from = (uint64_t)index * CHECK_BLOCK;
    uint64_t size = body->size - from < CHECK_BLOCK ? body->size - from : CHECK_BLOCK;
    uint64_t lanes[4] = {from + 1, size, 0x9E3779B97F4A7C15ull, 0xE7037ED1A0B428DBull};
    char last[32] = {0};
    for (uint64_t at = 0; at < size; at += sizeof(last)) {
        const char *data = body->data + from + at;
        if (size - at < sizeof(last)) {
            memcpy(last, data, size - at);
            data = last;
        }
        for (int i = 0; i < 4; i++) {
            uint64_t word;
            memcpy(&word, data + 8 * i, 8);
            lanes[i] = mix(lanes[i] ^ word, 0xA0761D6478BD642Full);
        }
    }
    atomic_fetch_add(&body->sum, mix(lanes[0] ^ lanes[1], 0x8EBC6AF09C88C6E3ull ^ lanes[2] ^ lanes[3]));
}

uint64_t ni_body_checksum(const ni_header_t *head, const char *base) {
    uint64_t from = head->span[NI_LENGTHS].offset + head->span[NI_LENGTHS].size;
    body_t body = {base + from, head->file_size - from, 0};
    cbm_pool_for((int)((body.size + CHECK_BLOCK - 1) / CHECK_BLOCK), 0, check_block, &body);
    return body.sum;
}

bool cbm_name_index_verify(const cbm_name_index_t *ix) {
    return ix && ni_body_checksum(ix->head, (const char *)ix->head) == ix->head->body;
}

static bool sizes_fit(const ni_header_t *head) {
    uint64_t names = head->names;
    uint64_t symbols = 4ull * head->symbols;
    const uint64_t wanted[NI_SECTION_COUNT] = {
        [NI_ROOT] = head->span[NI_ROOT].size,
        [NI_LANGS] = head->langs * sizeof(ni_lang_t),
        [NI_LENGTHS] = (head->lengths + 1ull) * sizeof(ni_length_t),
        [NI_LETTERS] = 8 * names,
        [NI_TEXT] = head->span[NI_TEXT].size,
        [NI_GROUPS] = 4 * (names + 1),
        [NI_VISIBLE] = 4 * names,
        [NI_KINDS] = 4 * names,
        [NI_SCOPES] = head->scopes * sizeof(ni_scope_t),
        [NI_SYM_FILE] = symbols,
        [NI_SYM_SCOPE] = symbols,
        [NI_SYM_LINE] = symbols,
        [NI_SYM_END] = symbols,
        [NI_SYM_META] = symbols,
        [NI_SYM_ORDER] = symbols / 2,
        [NI_FILES] = head->files * sizeof(ni_file_t),
        [NI_FILE_SYMS] = symbols,
        [NI_PATHS] = head->span[NI_PATHS].size,
    };
    uint64_t end = sizeof(*head);
    for (int i = 0; i < NI_SECTION_COUNT; i++) {
        const ni_span_t *span = &head->span[i];
        if (span->size != wanted[i] || span->offset < end || span->offset % NI_ALIGN ||
            span->offset > head->file_size || span->size > head->file_size - span->offset) {
            return false;
        }
        end = span->offset + span->size;
    }
    return head->file_size - end >= CBM_NM_READABLE;
}

static bool lengths_fit(const ni_header_t *head, const ni_length_t *l) {
    if (l[0].first != 0 || l[0].text != 0) {
        return false;
    }
    for (uint32_t i = 0; i < head->lengths; i++) {
        if (l[i].len == 0 || l[i].len > NI_MAX_NAME || l[i + 1].first <= l[i].first ||
            l[i + 1].text != l[i].text + (uint64_t)(l[i + 1].first - l[i].first) * l[i].len) {
            return false;
        }
    }
    return l[head->lengths].first == head->names && l[head->lengths].text == head->span[NI_TEXT].size;
}

static bool texts_end(const ni_header_t *head, const char *base) {
    const ni_span_t *root = &head->span[NI_ROOT];
    const ni_span_t *paths = &head->span[NI_PATHS];
    if (!root->size || !paths->size || base[root->offset + root->size - 1] || base[paths->offset + paths->size - 1] ||
        strlen(base + root->offset) + 1 >= root->size) { /* it holds two texts */
        return false;
    }
    const ni_lang_t *langs = (const ni_lang_t *)(base + head->span[NI_LANGS].offset);
    for (uint32_t i = 0; i < head->langs; i++) {
        if (langs[i].name[sizeof(langs[i].name) - 1] || langs[i].separator[sizeof(langs[i].separator) - 1]) {
            return false;
        }
    }
    return true;
}

static bool is_sound(const char *base, uint64_t size) {
    const ni_header_t *head = (const ni_header_t *)base;
    return size >= sizeof(*head) && head->magic == NI_MAGIC && head->version == NI_VERSION &&
           head->sections == NI_SECTION_COUNT && head->file_size == size && head->scopes > 0 && sizes_fit(head) &&
           ni_checksum(head, base) == head->checksum && texts_end(head, base) &&
           lengths_fit(head, (const ni_length_t *)(base + head->span[NI_LENGTHS].offset));
}

enum { OPEN_TRIES = 10, OPEN_WAIT_MS = 10 };

static HANDLE open_shared(const wchar_t *path) {
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int i = 0; i < OPEN_TRIES; i++) {
        file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION) {
            break; /* only a virus scanner or a backup keeps it for itself, and not for long */
        }
        Sleep(OPEN_WAIT_MS);
    }
    return file;
}

static const char *map_file(const char *path, uint64_t *size) {
    const char *base = NULL;
    wchar_t *wide = cbm_path_to_wide(path);
    HANDLE file = wide ? open_shared(wide) : INVALID_HANDLE_VALUE;
    LARGE_INTEGER bytes = {0};
    if (file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &bytes) && bytes.QuadPart > 0) {
        HANDLE mapping = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
        if (mapping) {
            base = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, (SIZE_T)bytes.QuadPart);
            CloseHandle(mapping);
        }
    }
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file); /* the view keeps the data */
    }
    free(wide);
    *size = (uint64_t)bytes.QuadPart;
    return base;
}

char *ni_read_file(const char *path, size_t *size) {
    wchar_t *wide = cbm_path_to_wide(path);
    HANDLE file = wide ? open_shared(wide) : INVALID_HANDLE_VALUE;
    free(wide);
    LARGE_INTEGER bytes;
    DWORD done = 0;
    char *data = NULL;
    if (file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &bytes) && bytes.QuadPart < INT32_MAX) {
        data = malloc((size_t)bytes.QuadPart + 1);
    }
    if (data && !ReadFile(file, data, (DWORD)bytes.QuadPart, &done, NULL)) {
        free(data);
        data = NULL;
    }
    if (data) {
        data[done] = '\0';
    }
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
    }
    *size = done;
    return data;
}

#define SECTION(ix, base, id) (const void *)((base) + (ix)->head->span[id].offset)

cbm_name_index_t *cbm_name_index_open(const char *path) {
    uint64_t size = 0;
    const char *base = path ? map_file(path, &size) : NULL;
    if (!base) {
        return NULL;
    }
    cbm_name_index_t *ix = is_sound(base, size) ? calloc(1, sizeof(*ix)) : NULL;
    if (!ix) {
        UnmapViewOfFile(base);
        return NULL;
    }
    ix->head = (const ni_header_t *)base;
    ix->root = SECTION(ix, base, NI_ROOT);
    ix->project = ix->root + strlen(ix->root) + 1;
    ix->langs = SECTION(ix, base, NI_LANGS);
    ix->lengths = SECTION(ix, base, NI_LENGTHS);
    ix->letters = SECTION(ix, base, NI_LETTERS);
    ix->text = SECTION(ix, base, NI_TEXT);
    ix->groups = SECTION(ix, base, NI_GROUPS);
    ix->visible = SECTION(ix, base, NI_VISIBLE);
    ix->kinds = SECTION(ix, base, NI_KINDS);
    ix->scopes = SECTION(ix, base, NI_SCOPES);
    ix->sym_file = SECTION(ix, base, NI_SYM_FILE);
    ix->sym_scope = SECTION(ix, base, NI_SYM_SCOPE);
    ix->sym_line = SECTION(ix, base, NI_SYM_LINE);
    ix->sym_end = SECTION(ix, base, NI_SYM_END);
    ix->sym_meta = SECTION(ix, base, NI_SYM_META);
    ix->sym_order = SECTION(ix, base, NI_SYM_ORDER);
    ix->files = SECTION(ix, base, NI_FILES);
    ix->file_syms = SECTION(ix, base, NI_FILE_SYMS);
    ix->paths = SECTION(ix, base, NI_PATHS);
    ix->path_bytes = ix->head->span[NI_PATHS].size;
    return ix;
}

void cbm_name_index_close(cbm_name_index_t *ix) {
    if (ix) {
        UnmapViewOfFile(ix->head);
        free(ix);
    }
}

size_t cbm_name_index_symbol_count(const cbm_name_index_t *ix) {
    return ix ? ix->head->symbols : 0;
}

size_t cbm_name_index_file_count(const cbm_name_index_t *ix) {
    return ix ? ix->head->files : 0;
}

/* ---- files ---- */

const char *ni_file_path(const cbm_name_index_t *ix, uint32_t file) {
    return file < ix->head->files && ix->files[file].path < ix->path_bytes ? ix->paths + ix->files[file].path : "";
}

int32_t ni_find_file(const cbm_name_index_t *ix, const char *path) {
    size_t len = strlen(path);
    uint32_t low = 0;
    for (uint32_t high = ix->head->files; low < high;) {
        uint32_t mid = low + (high - low) / 2;
        const char *there = ni_file_path(ix, mid);
        int order = ni_compare_folded(there, strlen(there), path, len);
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

bool cbm_name_index_file_current(const cbm_name_index_t *ix, const cbm_listed_file_t *file) {
    int32_t index = ix && file ? ni_find_file(ix, file->path) : NI_NONE;
    const ni_file_t *known = index >= 0 ? &ix->files[index] : NULL;
    return known && known->size == file->size && known->mtime == file->mtime && known->changed == file->changed;
}

/* ---- replacing ----
 * Readers map the file and share it for deletion, so NTFS lets a new file take over the name at once while they keep
 * the old data (POSIX semantics, Windows 10 1709). Where that is refused, the old file is moved aside first; the next
 * writer removes it. */

enum { RENAME_TRIES = 50, RENAME_WAIT_MS = 20, WRITE_BLOCK = 32 * 1024 * 1024 };

static bool write_all(HANDLE file, const char *data, uint64_t size) {
    while (size) {
        DWORD wanted = size < WRITE_BLOCK ? (DWORD)size : WRITE_BLOCK;
        DWORD done = 0;
        if (!WriteFile(file, data, wanted, &done, NULL) || !done) {
            return false;
        }
        data += done;
        size -= done;
    }
    return true;
}

static bool rename_open_file(HANDLE file, const wchar_t *target) {
    size_t bytes = wcslen(target) * sizeof(wchar_t);
    size_t total = sizeof(FILE_RENAME_INFO) + bytes;
    FILE_RENAME_INFO *info = calloc(1, total);
    if (!info) {
        return false;
    }
    info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    info->FileNameLength = (DWORD)bytes;
    memcpy(info->FileName, target, bytes);
    bool done = SetFileInformationByHandle(file, FileRenameInfoEx, info, (DWORD)total);
    free(info);
    return done;
}

static wchar_t *sibling_name(const wchar_t *path, const wchar_t *kind, unsigned attempt) {
    size_t size = wcslen(path) + 48;
    wchar_t *name = malloc(size * sizeof(*name));
    if (name) {
        _snwprintf_s(name, size, _TRUNCATE, L"%s.%s-%lu-%llx-%u", path, kind, GetCurrentProcessId(),
                     (unsigned long long)GetTickCount64(), attempt);
    }
    return name;
}

static bool move_aside_and_rename(const wchar_t *temporary, const wchar_t *path) {
    wchar_t *aside = sibling_name(path, L"old", 0);
    bool moved = aside && MoveFileExW(path, aside, 0);
    bool done = MoveFileExW(temporary, path, MOVEFILE_REPLACE_EXISTING);
    if (moved && !done) {
        MoveFileExW(aside, path, 0);
    }
    free(aside);
    return done;
}

/* Deletes what earlier writers left behind; files in use refuse. */
static void delete_leftovers(const wchar_t *path) {
    static const wchar_t *const kinds[] = {L".old-*", L".tmp-*"};
    size_t size = wcslen(path) + MAX_PATH + 1;
    wchar_t *name = malloc(size * sizeof(*name));
    const wchar_t *slash = wcsrchr(path, L'\\');
    const wchar_t *other = wcsrchr(path, L'/');
    slash = other && (!slash || other > slash) ? other : slash;
    int folder = slash ? (int)(slash - path + 1) : 0;
    for (int i = 0; name && i < 2; i++) {
        WIN32_FIND_DATAW entry;
        _snwprintf_s(name, size, _TRUNCATE, L"%s%s", path, kinds[i]);
        HANDLE find = FindFirstFileW(name, &entry);
        for (BOOL more = find != INVALID_HANDLE_VALUE; more; more = FindNextFileW(find, &entry)) {
            _snwprintf_s(name, size, _TRUNCATE, L"%.*s%s", folder, path, entry.cFileName);
            DeleteFileW(name);
        }
        if (find != INVALID_HANDLE_VALUE) {
            FindClose(find);
        }
    }
    free(name);
}

static wchar_t *full_path(const char *path) {
    wchar_t *wide = cbm_path_to_wide(path);
    DWORD size = wide ? GetFullPathNameW(wide, 0, NULL, NULL) : 0;
    wchar_t *full = size ? malloc(size * sizeof(*full)) : NULL;
    if (full && GetFullPathNameW(wide, size, full, NULL) >= size) {
        free(full);
        full = NULL;
    }
    free(wide);
    return full;
}

/* Shared for reading: it gets its final name while it is still open here, and a reader may come at once. */
static HANDLE create_temporary(const wchar_t *target, wchar_t **name) {
    HANDLE file = INVALID_HANDLE_VALUE;
    for (unsigned i = 0; i < 16 && file == INVALID_HANDLE_VALUE; i++) {
        free(*name);
        *name = sibling_name(target, L"tmp", i);
        file = *name ? CreateFileW(*name, GENERIC_WRITE | DELETE, FILE_SHARE_READ, NULL, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, NULL)
                     : INVALID_HANDLE_VALUE;
        if (file == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) {
            break;
        }
    }
    return file;
}

bool ni_publish(const char *path, const void *data, uint64_t size) {
    wchar_t *target = full_path(path);
    wchar_t *temporary = NULL;
    HANDLE file = INVALID_HANDLE_VALUE;
    bool written = false;
    bool renamed = false;
    if (target) {
        delete_leftovers(target);
        file = create_temporary(target, &temporary);
    }
    if (file != INVALID_HANDLE_VALUE) {
        /* On disk before it gets the name: after a power failure the old or the new index is there, never a hole. */
        written = write_all(file, data, size) && FlushFileBuffers(file);
        for (int i = 0; written && !renamed && i < RENAME_TRIES; i++) {
            Sleep(i ? RENAME_WAIT_MS : 0);
            renamed = rename_open_file(file, target);
            if (!renamed && GetLastError() != ERROR_ACCESS_DENIED && GetLastError() != ERROR_SHARING_VIOLATION) {
                break;
            }
        }
        CloseHandle(file);
    }
    if (written && !renamed) {
        renamed = move_aside_and_rename(temporary, target);
    }
    if (temporary && !renamed) {
        DeleteFileW(temporary);
    }
    free(temporary);
    free(target);
    return renamed;
}

bool cbm_name_index_delete(const char *path) {
    wchar_t *wide = cbm_path_to_wide(path);
    if (!wide) {
        return false;
    }
    bool gone = DeleteFileW(wide) || GetLastError() == ERROR_FILE_NOT_FOUND;
    if (!gone) {
        /* Windows does not delete a file that is mapped, but lets another one take over its name. */
        gone = ni_publish(path, "", 0) && DeleteFileW(wide);
    }
    free(wide);
    return gone;
}
