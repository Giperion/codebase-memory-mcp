/* Versions of an index that only this process has. An edit of one file changes most of a gigabyte: names and files get
 * other numbers everywhere. In memory that costs nothing but time, on an SSD it wears. So the file is only written when
 * a good part of the sources has changed (see name_stage.h), and what differs from it is scanned again by the next
 * process. Tokens and lines of unchanged files have no such numbers: they stay in the file, see ni_shared_t.
 *
 * Such a version was made from one state of the file. Somebody may replace that at any time, with an index that is
 * newer or older than this one: so the version stays until cbm_name_stage_run() has compared both with the sources. */
#include "names/name_internal.h"

#include <stdatomic.h>

struct ni_memory {
    ni_memory_t *next;
    wchar_t *path;    /* of the file */
    uint64_t file;    /* the version of the file that it was compared with */
    uint64_t version; /* of itself */
    uint64_t changed; /* bytes of sources, see cbm_name_index_changed() */
    ni_region_t region;
    ni_shared_t shared; /* with a handle of its own */
    char *description;
    uint64_t description_version;
    int users; /* open indexes, and the list */
};

static SRWLOCK lock = SRWLOCK_INIT;
static ni_memory_t *first;
static _Atomic uint64_t all_bytes;

/* A file keeps its times when it is settled, see settle(). */
uint64_t ni_file_version(const wchar_t *path) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!path || !GetFileAttributesExW(path, GetFileExInfoStandard, &data)) {
        return 0;
    }
    const DWORD parts[] = {data.nFileSizeHigh,
                           data.nFileSizeLow,
                           data.ftLastWriteTime.dwHighDateTime,
                           data.ftLastWriteTime.dwLowDateTime,
                           data.ftCreationTime.dwHighDateTime,
                           data.ftCreationTime.dwLowDateTime};
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        hash = (hash ^ parts[i]) * 1099511628211ull;
    }
    return hash ? hash : 1;
}

/* ---- a region ---- */

typedef PVOID(WINAPI *alloc_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *map_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);

static void free_part(char *part, uint64_t size) {
    enum { STEP = 4 * 1024 * 1024 }; /* Windows lets no other thread get memory while it takes a piece back */
    for (uint64_t from = 0; from + STEP <= size; from += STEP) {
        VirtualFree(part + from, STEP, MEM_DECOMMIT);
    }
    VirtualFree(part, 0, MEM_RELEASE);
}

/* Reserves all of it, cuts that into three and fills each part. Windows 10 1803 can do that. */
static bool alloc_around(ni_region_t *r, const ni_shared_t *shared) {
    enum { RESERVE = MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, CUT = MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER };
    enum { OWN = MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER };
    HMODULE system = GetModuleHandleW(L"kernelbase.dll");
    alloc_t alloc = system ? (alloc_t)(void *)GetProcAddress(system, "VirtualAlloc2") : NULL;
    map_t map = system ? (map_t)(void *)GetProcAddress(system, "MapViewOfFile3") : NULL;
    HANDLE self = GetCurrentProcess();
    char *base =
        alloc && map ? alloc(self, NULL, r->front + r->shared + r->back, RESERVE, PAGE_NOACCESS, NULL, 0) : NULL;
    if (!base) {
        return false;
    }
    char *middle = base + r->front, *back = middle + r->shared;
    if (!VirtualFree(base, r->front, CUT)) {
        VirtualFree(base, 0, MEM_RELEASE);
        return false;
    }
    if (!VirtualFree(middle, r->shared, CUT)) {
        VirtualFree(base, 0, MEM_RELEASE);
        VirtualFree(middle, 0, MEM_RELEASE);
        return false;
    }
    bool mapped = map(shared->section, self, middle, shared->offset, r->shared, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY,
                      NULL, 0) != NULL;
    if (mapped && alloc(self, base, r->front, OWN, PAGE_READWRITE, NULL, 0) &&
        alloc(self, back, r->back, OWN, PAGE_READWRITE, NULL, 0)) {
        r->base = base;
        return true;
    }
    (void)(mapped ? UnmapViewOfFile(middle) : VirtualFree(middle, 0, MEM_RELEASE));
    VirtualFree(base, 0, MEM_RELEASE);
    VirtualFree(back, 0, MEM_RELEASE);
    return false;
}

bool ni_region_alloc(ni_region_t *r, uint64_t front, const ni_shared_t *shared, uint64_t back) {
    *r = (ni_region_t){NULL, front, shared ? shared->size : 0, back};
    if (shared) {
        return alloc_around(r, shared);
    }
    r->base = VirtualAlloc(NULL, front, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return r->base != NULL;
}

bool ni_region_protect(const ni_region_t *r) {
    DWORD before;
    return VirtualProtect(r->base, r->front, PAGE_READONLY, &before) &&
           (!r->shared || VirtualProtect(r->base + r->front + r->shared, r->back, PAGE_READONLY, &before));
}

void ni_region_free(ni_region_t *r) {
    if (r->base) {
        free_part(r->base, r->front);
    }
    if (r->base && r->shared) {
        UnmapViewOfFile(r->base + r->front);
        free_part(r->base + r->front + r->shared, r->back);
    }
    *r = (ni_region_t){0};
}

/* ---- the versions ---- */

static void free_version(void *version) {
    ni_memory_t *m = version;
    atomic_fetch_sub(&all_bytes, m->region.front + m->region.back);
    ni_region_free(&m->region);
    if (m->shared.section) {
        CloseHandle(m->shared.section);
    }
    free(m->description);
    free(m->path);
    free(m);
}

/* With the lock held. */
static void release(ni_memory_t *m) {
    if (--m->users == 0) {
        ni_run_later(free_version, m); /* a gigabyte takes a while */
    }
}

static void unlink_and_release(ni_memory_t **at) {
    ni_memory_t *m = *at;
    *at = m->next;
    release(m);
}

/* With the lock held. */
static ni_memory_t *find(const wchar_t *path) {
    ni_memory_t *m = first;
    while (m && (!path || _wcsicmp(m->path, path) != 0)) {
        m = m->next;
    }
    return m;
}

ni_memory_t *ni_memory_take(const wchar_t *path) {
    AcquireSRWLockExclusive(&lock);
    ni_memory_t *m = find(path);
    if (m) {
        m->users++;
    }
    ReleaseSRWLockExclusive(&lock);
    return m;
}

const char *ni_memory_base(const ni_memory_t *m) {
    return m->region.base;
}

ni_shared_t ni_memory_shared(const ni_memory_t *m) {
    return m->shared;
}

void ni_memory_release(ni_memory_t *m) {
    AcquireSRWLockExclusive(&lock);
    release(m);
    ReleaseSRWLockExclusive(&lock);
}

static void forget(const wchar_t *path) {
    AcquireSRWLockExclusive(&lock);
    for (ni_memory_t **at = &first; path && *at; at = &(*at)->next) {
        if (_wcsicmp((*at)->path, path) == 0) {
            unlink_and_release(at);
            break;
        }
    }
    ReleaseSRWLockExclusive(&lock);
}

bool ni_memory_publish(const wchar_t *path, uint64_t file, uint64_t changed, const ni_region_t *region,
                       const ni_shared_t *shared) {
    static uint64_t versions; /* below the lock */
    ni_memory_t *m = calloc(1, sizeof(*m));
    wchar_t *copy = m ? _wcsdup(path) : NULL;
    if (!copy) {
        free(m);
        return false;
    }
    ni_shared_t own = shared ? *shared : (ni_shared_t){0};
    HANDLE self = GetCurrentProcess(), handle = NULL;
    if (own.section && !DuplicateHandle(self, own.section, self, &handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        own = (ni_shared_t){0}; /* the next version is a whole one again */
    }
    own.section = handle;
    forget(path);
    AcquireSRWLockExclusive(&lock);
    *m = (ni_memory_t){.next = first,
                       .path = copy,
                       .file = file,
                       .version = file ^ (++versions * 0x9E3779B97F4A7C15ull),
                       .changed = changed,
                       .region = *region,
                       .shared = own,
                       .users = 1};
    first = m;
    atomic_fetch_add(&all_bytes, region->front + region->back);
    ReleaseSRWLockExclusive(&lock);
    return true;
}

/* ---- public ---- */

uint64_t cbm_name_index_memory(void) {
    return atomic_load(&all_bytes);
}

void cbm_name_index_forget(const char *path) {
    wchar_t *wide = ni_full_path(path);
    forget(wide);
    free(wide);
}

uint64_t cbm_name_index_version(const char *path) {
    wchar_t *wide = ni_full_path(path);
    AcquireSRWLockExclusive(&lock);
    ni_memory_t *m = find(wide);
    uint64_t version = m ? m->version : ni_file_version(wide);
    ReleaseSRWLockExclusive(&lock);
    free(wide);
    return version;
}

uint64_t cbm_name_index_file_version(const char *path) {
    wchar_t *wide = ni_full_path(path);
    uint64_t version = ni_file_version(wide);
    free(wide);
    return version;
}

uint64_t cbm_name_index_changed(const cbm_name_index_t *ix) {
    return ix && ix->memory ? ix->memory->changed : 0;
}

uint64_t ni_memory_file(const ni_memory_t *m) {
    return m->file;
}

bool ni_memory_describe(const char *path, const char *text) {
    wchar_t *wide = ni_full_path(path);
    char *copy = text ? _strdup(text) : NULL;
    AcquireSRWLockExclusive(&lock);
    ni_memory_t *m = copy ? find(wide) : NULL;
    if (m) {
        free(m->description);
        m->description = copy;
        m->description_version++;
    }
    ReleaseSRWLockExclusive(&lock);
    if (!m) {
        free(copy);
    }
    free(wide);
    return m != NULL;
}

uint64_t ni_memory_description(const char *path, char **text) {
    wchar_t *wide = ni_full_path(path);
    AcquireSRWLockExclusive(&lock);
    ni_memory_t *m = find(wide);
    bool counts = m && m->description;
    uint64_t version = counts ? m->version + m->description_version : 0;
    if (text) {
        *text = counts ? _strdup(m->description) : NULL;
    }
    ReleaseSRWLockExclusive(&lock);
    free(wide);
    return version;
}
