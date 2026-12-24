/* The index file: mapping it, checking it, replacing it while others read it. */
#include "names/name_internal.h"

#include <stdatomic.h>

#include "lang/name_hash.h"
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

/* The checked part is one block: header, then root, languages and both tables of lengths. */
uint64_t ni_checksum(const ni_header_t *head, const char *base) {
    ni_header_t copy = *head;
    copy.checksum = copy.settled = 0;
    uint64_t hash = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < sizeof(copy); i++) {
        hash = (hash ^ ((const uint8_t *)&copy)[i]) * 0x100000001B3ull;
    }
    uint64_t end = head->span[NI_LAST_CHECKED].offset + head->span[NI_LAST_CHECKED].size;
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
            lanes[i] = cbm_hash_mix(lanes[i] ^ word, 0xA0761D6478BD642Full);
        }
    }
    atomic_fetch_add(&body->sum, cbm_hash_mix(lanes[0] ^ lanes[1], 0x8EBC6AF09C88C6E3ull ^ lanes[2] ^ lanes[3]));
}

uint64_t ni_body_checksum(const ni_header_t *head, const char *base) {
    uint64_t from = head->span[NI_LAST_CHECKED].offset + head->span[NI_LAST_CHECKED].size;
    body_t body = {base + from, head->file_size - from, 0};
    cbm_pool_for((int)((body.size + CHECK_BLOCK - 1) / CHECK_BLOCK), 0, check_block, &body);
    return body.sum;
}

bool cbm_name_index_verify(const cbm_name_index_t *ix) {
    return ix && (ix->memory || ni_body_checksum(ix->head, (const char *)ix->head) == ix->head->body);
}

static bool sizes_fit(const ni_header_t *head) {
    uint64_t names = head->names;
    uint64_t symbols = 4ull * head->symbols;
    const uint64_t wanted[NI_SECTION_COUNT] = {
        [NI_ROOT] = head->span[NI_ROOT].size,
        [NI_LANGS] = head->langs * sizeof(ni_lang_t),
        [NI_LENGTHS] = (head->lengths + 1ull) * sizeof(ni_length_t),
        [NI_WORD_LENGTHS] = (head->word_lengths + 1ull) * sizeof(ni_length_t),
        [NI_LETTERS] = 8 * names,
        [NI_TEXT] = head->span[NI_TEXT].size,
        [NI_WORD_TEXT] = head->span[NI_WORD_TEXT].size,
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
        [NI_PATHS] = head->span[NI_PATHS].size,
        [NI_DECLS] = head->symbols * sizeof(ni_decl_t),
        [NI_BY_SCOPE] = symbols,
        [NI_NAME_FILES] = 4 * (names + head->words + 1),
        [NI_POSTINGS] = head->span[NI_POSTINGS].size / 4 * 4,
        [NI_TOKENS] = head->span[NI_TOKENS].size / 2 * 2,
        [NI_LINES] = head->span[NI_LINES].size,
        [NI_LOCAL_NAMES] = head->span[NI_POSTINGS].size,
        [NI_LINKS] = head->span[NI_LINKS].size / sizeof(ni_link_t) * sizeof(ni_link_t),
        [NI_MODULES] = head->span[NI_MODULES].size,
        [NI_FORCED] = head->span[NI_FORCED].size / sizeof(ni_forced_t) * sizeof(ni_forced_t),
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

static bool lengths_fit(const ni_length_t *l, uint32_t count, uint32_t names, uint64_t text) {
    if (l[0].first != 0 || l[0].text != 0) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (l[i].len == 0 || l[i].len > NI_MAX_NAME || l[i + 1].first <= l[i].first ||
            l[i + 1].text != l[i].text + (uint64_t)(l[i + 1].first - l[i].first) * l[i].len) {
            return false;
        }
    }
    return l[count].first == names && l[count].text == text;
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
           lengths_fit((const ni_length_t *)(base + head->span[NI_LENGTHS].offset), head->lengths, head->names,
                       head->span[NI_TEXT].size) &&
           lengths_fit((const ni_length_t *)(base + head->span[NI_WORD_LENGTHS].offset), head->word_lengths,
                       head->words, head->span[NI_WORD_TEXT].size) &&
           head->words < UINT32_MAX - head->names;
}

uint64_t ni_system_start(void) {
    enum { UNIT = 10000000 }; /* seconds */
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return (((uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime) - GetTickCount64() * 10000) / UNIT;
}

/* After a power failure a file may have holes full of zeros. That is only possible if it was written before this start
 * of the system, and not known to be on the disk. */
static bool is_whole(const cbm_name_index_t *ix) {
    enum { CLOCK_CHANGES = 120 };
    uint64_t written = ix->head->settled, now = ni_system_start();
    return written == NI_SETTLED || (written > now ? written - now : now - written) < CLOCK_CHANGES ||
           cbm_name_index_verify(ix);
}

enum { OPEN_TRIES = 10, OPEN_WAIT_MS = 10, SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE };

/* Has a writer moved the file aside just now? See move_aside_and_rename(). */
static bool is_moved_aside(const wchar_t *path) {
    WIN32_FIND_DATAW entry;
    size_t size = wcslen(path) + 8;
    wchar_t *name = malloc(size * sizeof(*name));
    HANDLE find = INVALID_HANDLE_VALUE;
    if (name) {
        _snwprintf_s(name, size, _TRUNCATE, L"%s.old-*", path);
        find = FindFirstFileW(name, &entry);
    }
    if (find != INVALID_HANDLE_VALUE) {
        FindClose(find);
    }
    free(name);
    return find != INVALID_HANDLE_VALUE;
}

static HANDLE open_shared(const wchar_t *path) {
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int i = 0; i < OPEN_TRIES; i++) {
        file = CreateFileW(path, GENERIC_READ, SHARE_ALL, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD error = file == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        bool gone = error == ERROR_FILE_NOT_FOUND; /* or it was replaced between the open and the look around */
        bool moved = gone && is_moved_aside(path);
        /* Only a virus scanner or a backup keeps it for itself, and not for long; and what is being replaced is denied
         * for a moment. */
        if (!moved && !(gone && !i) && error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) {
            break;
        }
        Sleep(gone && !moved ? 0 : OPEN_WAIT_MS);
    }
    return file;
}

/* `section`: CloseHandle() it. */
static const char *map_file(const char *path, uint64_t *size, HANDLE *section) {
    const char *base = NULL;
    wchar_t *wide = cbm_path_to_wide(path);
    HANDLE file = wide ? open_shared(wide) : INVALID_HANDLE_VALUE;
    LARGE_INTEGER bytes = {0};
    if (file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &bytes) && bytes.QuadPart > 0) {
        *section = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
        if (*section) {
            base = MapViewOfFile(*section, FILE_MAP_READ, 0, 0, (SIZE_T)bytes.QuadPart);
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

static void set_sections(cbm_name_index_t *ix, const char *base) {
    ix->head = (const ni_header_t *)base;
    ix->root = SECTION(ix, base, NI_ROOT);
    ix->project = ix->root + strlen(ix->root) + 1;
    ix->langs = SECTION(ix, base, NI_LANGS);
    ix->lengths = SECTION(ix, base, NI_LENGTHS);
    ix->word_lengths = SECTION(ix, base, NI_WORD_LENGTHS);
    ix->letters = SECTION(ix, base, NI_LETTERS);
    ix->text = SECTION(ix, base, NI_TEXT);
    ix->word_text = SECTION(ix, base, NI_WORD_TEXT);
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
    ix->paths = SECTION(ix, base, NI_PATHS);
    ix->path_bytes = ix->head->span[NI_PATHS].size;
    ix->decls = SECTION(ix, base, NI_DECLS);
    ix->by_scope = SECTION(ix, base, NI_BY_SCOPE);
    ix->name_files = SECTION(ix, base, NI_NAME_FILES);
    ix->postings = SECTION(ix, base, NI_POSTINGS);
    ix->tokens = SECTION(ix, base, NI_TOKENS);
    ix->lines = SECTION(ix, base, NI_LINES);
    ix->local_names = SECTION(ix, base, NI_LOCAL_NAMES);
    ix->links = SECTION(ix, base, NI_LINKS);
    ix->modules = SECTION(ix, base, NI_MODULES);
    ix->module_bytes = ix->head->span[NI_MODULES].size;
    ix->forced = SECTION(ix, base, NI_FORCED);
}

static cbm_name_index_t *new_index(void) {
    cbm_name_index_t *ix = calloc(1, sizeof(*ix));
    long volatile *users = ix ? malloc(sizeof(*users)) : NULL;
    if (!users) {
        free(ix);
        return NULL;
    }
    *users = 1;
    ix->users = users;
    return ix;
}

static _Thread_local const cbm_name_index_t *pinned;

void cbm_name_index_pin(const cbm_name_index_t *ix) {
    pinned = ix;
}

static cbm_name_index_t *open_again(const cbm_name_index_t *other) {
    cbm_name_index_t *ix = malloc(sizeof(*ix));
    if (ix) {
        *ix = *other;
        InterlockedIncrement(ix->users);
    }
    return ix;
}

static cbm_name_index_t *open_in_memory(const char *path) {
    wchar_t *wide = ni_full_path(path);
    ni_memory_t *memory = ni_memory_take(wide);
    free(wide);
    cbm_name_index_t *ix = memory ? new_index() : NULL;
    if (ix) {
        ix->memory = memory;
        ix->shared = ni_memory_shared(memory);
        set_sections(ix, ni_memory_base(memory));
    } else if (memory) {
        ni_memory_release(memory);
    }
    return ix;
}

cbm_name_index_t *cbm_name_index_open(const char *path) {
    if (pinned) {
        return open_again(pinned);
    }
    cbm_name_index_t *ix = path ? open_in_memory(path) : NULL;
    return ix ? ix : ni_open_file(path);
}

/* The pages with the tokens and the lines, which stand next to each other. A small index is not worth it. */
static ni_shared_t find_shared(const ni_header_t *head, HANDLE section) {
    enum { STEP = 64 * 1024 };
    const ni_span_t *tokens = &head->span[NI_TOKENS], *lines = &head->span[NI_LINES];
    uint64_t from = tokens->offset / STEP * STEP;
    uint64_t end = (lines->offset + lines->size + STEP - 1) / STEP * STEP;
    if (end > head->file_size) {
        return (ni_shared_t){0};
    }
    return (ni_shared_t){.section = section,
                         .offset = from,
                         .size = end - from,
                         .tokens = tokens->offset - from,
                         .lines = lines->offset - from,
                         .token_count = tokens->size / sizeof(uint16_t),
                         .line_count = lines->size};
}

cbm_name_index_t *ni_open_file(const char *path) {
    uint64_t size = 0;
    HANDLE section = NULL;
    const char *base = path ? map_file(path, &size, &section) : NULL;
    cbm_name_index_t *ix = base && is_sound(base, size) ? new_index() : NULL;
    if (ix) {
        ix->shared = find_shared((const ni_header_t *)base, section);
    }
    if (section && !(ix && ix->shared.section)) {
        CloseHandle(section);
    }
    if (!ix) {
        if (base) {
            UnmapViewOfFile(base);
        }
        return NULL;
    }
    set_sections(ix, base);
    if (!is_whole(ix)) {
        cbm_name_index_close(ix);
        return NULL;
    }
    return ix;
}

void cbm_name_index_close(cbm_name_index_t *ix) {
    if (ix && InterlockedDecrement(ix->users) == 0) {
        if (ix->memory) {
            ni_memory_release(ix->memory);
        } else {
            UnmapViewOfFile(ix->head);
            if (ix->shared.section) {
                CloseHandle(ix->shared.section);
            }
        }
        free((void *)ix->users);
    }
    free(ix);
}

const char *cbm_name_index_root(const cbm_name_index_t *ix) {
    return ix->root;
}

size_t cbm_name_index_symbol_count(const cbm_name_index_t *ix) {
    return ix ? ix->head->symbols : 0;
}

size_t cbm_name_index_file_count(const cbm_name_index_t *ix) {
    return ix ? ix->head->files : 0;
}

/* ---- names ---- */

static uint32_t find_text(const ni_length_t *lengths, uint32_t count, const char *all, const char *text, size_t len) {
    uint32_t low = 0, high = count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        *(lengths[mid].len < len ? &low : &high) = lengths[mid].len < len ? mid + 1 : mid;
    }
    if (low == count || lengths[low].len != len) {
        return NI_NO_ID;
    }
    const ni_length_t *l = &lengths[low];
    const char *names = all + l->text;
    low = 0;
    for (high = l[1].first - l->first; low < high;) {
        uint32_t mid = low + (high - low) / 2;
        int order = ni_compare_folded(names + (uint64_t)mid * len, len, text, len);
        if (!order) {
            return l->first + mid;
        }
        *(order < 0 ? &low : &high) = order < 0 ? mid + 1 : mid;
    }
    return NI_NO_ID;
}

uint32_t ni_find_name(const cbm_name_index_t *ix, const char *text, size_t len) {
    uint32_t name = find_text(ix->lengths, ix->head->lengths, ix->text, text, len);
    if (name == NI_NO_ID) {
        name = find_text(ix->word_lengths, ix->head->word_lengths, ix->word_text, text, len);
        name += name == NI_NO_ID ? 0 : ix->head->names;
    }
    return name;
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
    if (MoveFileExW(temporary, path, MOVEFILE_REPLACE_EXISTING)) { /* nobody has it mapped: no moment without it */
        return true;
    }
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

wchar_t *ni_full_path(const char *path) {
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

/* Shared for reading: it gets its final name while it is still open here, and a reader may come at once. Not for
 * deletion: another writer clears away what looks forgotten. */
static HANDLE create_temporary(const wchar_t *target, wchar_t **name) {
    HANDLE file = INVALID_HANDLE_VALUE;
    for (unsigned i = 0; i < 16 && file == INVALID_HANDLE_VALUE; i++) {
        free(*name);
        *name = sibling_name(target, L"tmp", i);
        file = *name ? CreateFileW(*name, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ, NULL, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, NULL)
                     : INVALID_HANDLE_VALUE;
        if (file == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) {
            break;
        }
    }
    return file;
}

static bool create_output(ni_output_t *out, const char *path) {
    *out = (ni_output_t){.file = INVALID_HANDLE_VALUE, .target = ni_full_path(path)};
    if (out->target) {
        delete_leftovers(out->target);
        out->file = create_temporary(out->target, &out->temporary);
    }
    return out->file != INVALID_HANDLE_VALUE;
}

/* Gives the open file its final name. */
static bool rename_output(ni_output_t *out) {
    bool renamed = false;
    for (int i = 0; !renamed && i < RENAME_TRIES; i++) {
        Sleep(i ? RENAME_WAIT_MS : 0);
        renamed = rename_open_file(out->file, out->target);
        if (!renamed && GetLastError() != ERROR_ACCESS_DENIED && GetLastError() != ERROR_SHARING_VIOLATION) {
            break;
        }
    }
    if (!renamed) {
        CloseHandle(out->file);
        out->file = INVALID_HANDLE_VALUE;
        renamed = move_aside_and_rename(out->temporary, out->target);
    }
    if (renamed) {
        free(out->temporary);
        out->temporary = NULL; /* nothing to delete */
    }
    return renamed;
}

/* ---- settling ---- */

static volatile LONG unsettled; /* files that are being written to the disk, and old ones that are being closed */

typedef struct {
    char *view;
    uint64_t size;
    HANDLE file;
    HANDLE replaced; /* the old version: it is deleted when the last handle is closed, and that takes a while */
} settling_t;

void cbm_name_index_settle(void) {
    while (InterlockedCompareExchange(&unsettled, 0, 0)) {
        Sleep(1);
    }
}

static BOOL CALLBACK settle_at_exit(PINIT_ONCE once, PVOID param, PVOID *context) {
    return atexit(cbm_name_index_settle) == 0;
}

typedef struct {
    void (*run)(void *context);
    void *context;
} later_t;

static void run_and_count(void *item) {
    later_t later = *(later_t *)item;
    free(item);
    later.run(later.context);
    InterlockedDecrement(&unsettled);
}

void ni_run_later(void (*run)(void *context), void *context) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, settle_at_exit, NULL, NULL);
    later_t *later = malloc(sizeof(*later));
    if (!later) {
        run(context);
        return;
    }
    *later = (later_t){run, context};
    InterlockedIncrement(&unsettled);
    if (!cbm_pool_start(run_and_count, later)) {
        run_and_count(later);
    }
}

static void settle(void *context) {
    enum { STEP = 16 * 1024 * 1024 }; /* nobody can open the file while a step is written */
    settling_t *s = context;
    const uint64_t settled = NI_SETTLED;
    const FILETIME keep = {MAXDWORD, MAXDWORD}; /* the times stay: they tell one version from another */
    OVERLAPPED at = {.Offset = offsetof(ni_header_t, settled)};
    DWORD done;
    bool flushed = true;
    for (uint64_t from = 0; from < s->size && flushed; from += STEP) {
        flushed = FlushViewOfFile(s->view + from, s->size - from < STEP ? s->size - from : STEP);
    }
    flushed = UnmapViewOfFile(s->view) && flushed;
    if (s->file != INVALID_HANDLE_VALUE) {
        if (flushed && FlushFileBuffers(s->file)) {
            SetFileTime(s->file, NULL, NULL, &keep);
            WriteFile(s->file, &settled, sizeof(settled), &done, &at);
        }
        CloseHandle(s->file);
    }
    if (s->replaced != INVALID_HANDLE_VALUE) {
        CloseHandle(s->replaced);
    }
    free(s);
}

static void close_index(void *index) {
    cbm_name_index_close(index);
}

void ni_close_later(cbm_name_index_t *ix) {
    if (ix) {
        ni_run_later(close_index, ix);
    }
}

/* ---- writing ---- */

bool ni_output_open(ni_output_t *out, const char *path, uint64_t size) {
    HANDLE mapping = create_output(out, path)
                         ? CreateFileMappingW(out->file, NULL, PAGE_READWRITE, (DWORD)(size >> 32), (DWORD)size, NULL)
                         : NULL;
    if (mapping) {
        out->base = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0);
        CloseHandle(mapping);
    }
    out->size = size;
    return out->base != NULL;
}

bool ni_output_open_memory(ni_output_t *out, const char *path, uint64_t front, const ni_shared_t *shared,
                           uint64_t back) {
    *out = (ni_output_t){.file = INVALID_HANDLE_VALUE, .target = ni_full_path(path)};
    if (out->target && ni_region_alloc(&out->region, front, shared, back)) {
        out->base = out->region.base;
        out->size = front + out->region.shared + back;
    }
    return out->base != NULL;
}

bool ni_output_publish_memory(ni_output_t *out, uint64_t file, uint64_t changed, const ni_shared_t *shared) {
    bool done = ni_region_protect(&out->region) && ni_memory_publish(out->target, file, changed, &out->region, shared);
    if (done) {
        out->base = NULL;
        out->region = (ni_region_t){0};
    }
    return done;
}

bool ni_output_publish(ni_output_t *out) {
    settling_t *s = malloc(sizeof(*s));
    if (!s || !out->base) {
        free(s);
        return false;
    }
    *s = (settling_t){out->base, out->size, INVALID_HANDLE_VALUE,
                      CreateFileW(out->target, FILE_READ_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING, 0, NULL)};
    bool renamed = rename_output(out);
    if (out->file != INVALID_HANDLE_VALUE) {
        CloseHandle(out->file);
        out->file = INVALID_HANDLE_VALUE;
    }
    if (renamed) {
        /* Opened again without the right to delete: programs that do not share that could not read the file. */
        s->file =
            CreateFileW(out->target, GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING, 0, NULL);
        out->base = NULL;
        ni_run_later(settle, s);
    } else {
        if (s->replaced != INVALID_HANDLE_VALUE) {
            CloseHandle(s->replaced);
        }
        free(s);
    }
    return renamed;
}

void ni_output_drop(ni_output_t *out) {
    if (out->region.base) {
        ni_region_free(&out->region);
    } else if (out->base) {
        UnmapViewOfFile(out->base);
    }
    if (out->file && out->file != INVALID_HANDLE_VALUE) {
        CloseHandle(out->file);
    }
    if (out->temporary) {
        DeleteFileW(out->temporary);
    }
    free(out->temporary);
    free(out->target);
    *out = (ni_output_t){.file = INVALID_HANDLE_VALUE};
}

bool ni_publish(const char *path, const void *data, uint64_t size) {
    ni_output_t out;
    /* On disk before it gets the name: after a power failure the old or the new file is there, never a hole. */
    bool done = create_output(&out, path) && write_all(out.file, data, size) && FlushFileBuffers(out.file) &&
                rename_output(&out);
    ni_output_drop(&out);
    return done;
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
