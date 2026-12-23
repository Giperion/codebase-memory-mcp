/* Versions of an index that only this process has. An edit of one file changes a gigabyte: names and files get other
 * numbers everywhere. In memory that costs nothing but time, on an SSD it wears. So the file is only written when a
 * good part of the sources has changed (see name_stage.h), and what differs from it is scanned again by the next
 * process.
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
    char *base;
    uint64_t size;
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

static void free_version(void *version) {
    enum { STEP = 4 * 1024 * 1024 }; /* Windows lets no other thread get memory while it takes a piece back */
    ni_memory_t *m = version;
    for (uint64_t from = 0; from + STEP <= m->size; from += STEP) {
        VirtualFree(m->base + from, STEP, MEM_DECOMMIT);
    }
    VirtualFree(m->base, 0, MEM_RELEASE);
    atomic_fetch_sub(&all_bytes, m->size);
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
    return m->base;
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

bool ni_memory_publish(const wchar_t *path, uint64_t file, uint64_t changed, char *base, uint64_t size) {
    static uint64_t versions; /* below the lock */
    ni_memory_t *m = calloc(1, sizeof(*m));
    wchar_t *copy = m ? _wcsdup(path) : NULL;
    if (!copy) {
        free(m);
        return false;
    }
    forget(path);
    AcquireSRWLockExclusive(&lock);
    *m = (ni_memory_t){.next = first,
                       .path = copy,
                       .file = file,
                       .version = file ^ (++versions * 0x9E3779B97F4A7C15ull),
                       .changed = changed,
                       .base = base,
                       .size = size,
                       .users = 1};
    first = m;
    atomic_fetch_add(&all_bytes, size);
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
