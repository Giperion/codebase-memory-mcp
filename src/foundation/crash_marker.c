#include "foundation/crash_marker.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "foundation/win_utf8.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SLOTS = 256 };
enum { FREE = 0, IN_WORK = 1, CULPRIT = 2 };

typedef struct {
    volatile LONG state;
    volatile LONG order; /* of the start; wraps only after two billion files */
    char path[CBM_CRASH_MARK_PATH];
} slot_t;

static slot_t *g_slots;
static volatile LONG g_order;
static CBM_TLS slot_t *tl_slot;

static void flag_own_slot(void) {
    if (tl_slot) {
        InterlockedExchange(&tl_slot->state, CULPRIT);
    }
}

static LONG WINAPI on_exception(EXCEPTION_POINTERS *info) {
    (void)info;
    flag_own_slot();
    return EXCEPTION_CONTINUE_SEARCH;
}

static void on_abort(int signal_number) {
    (void)signal_number;
    flag_own_slot();
}

bool cbm_crash_marker_open(const char *path) {
    wchar_t *wide = cbm_path_to_wide(path);
    HANDLE file = wide ? CreateFileW(wide, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
                       : INVALID_HANDLE_VALUE;
    free(wide);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    HANDLE mapping = CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, SLOTS * sizeof(slot_t), NULL);
    CloseHandle(file);
    if (mapping) {
        g_slots = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
        CloseHandle(mapping);
    }
    if (g_slots) {
        cbm_thread_reserve_handler_stack();
        SetUnhandledExceptionFilter(on_exception);
        signal(SIGABRT, on_abort);
    }
    return g_slots != NULL;
}

void cbm_crash_marker_leave(void) {
    if (tl_slot) {
        InterlockedExchange(&tl_slot->state, FREE);
        tl_slot = NULL;
    }
}

void cbm_crash_marker_enter(const char *rel_path) {
    cbm_crash_marker_leave();
    for (unsigned i = GetCurrentThreadId() / 4, n = 0; g_slots && rel_path && !tl_slot && n < SLOTS; i++, n++) {
        slot_t *slot = &g_slots[i % SLOTS];
        if (InterlockedCompareExchange(&slot->state, IN_WORK, FREE) == FREE) {
            slot->order = InterlockedIncrement(&g_order);
            snprintf(slot->path, sizeof(slot->path), "%s", rel_path);
            tl_slot = slot;
        }
    }
    cbm_test_fault("graph", rel_path);
}

static int compare_slots(const void *left, const void *right) {
    const slot_t *a = left, *b = right;
    return a->state != b->state ? (a->state == CULPRIT ? -1 : 1) : (a->order > b->order) - (a->order < b->order);
}

size_t cbm_crash_marker_read(const char *path, cbm_crash_mark_t *out, size_t cap) {
    FILE *file = cbm_fopen(path, "rb");
    slot_t *slots = calloc(SLOTS, sizeof(*slots));
    size_t count = file && slots ? fread(slots, sizeof(*slots), SLOTS, file) : 0;
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        if (slots[i].state != FREE && slots[i].path[0]) {
            slots[used++] = slots[i];
        }
    }
    if (used) {
        qsort(slots, used, sizeof(*slots), compare_slots);
    }
    used = used < cap ? used : cap;
    for (size_t i = 0; i < used; i++) {
        out[i].culprit = slots[i].state == CULPRIT;
        snprintf(out[i].path, sizeof(out[i].path), "%.*s", CBM_CRASH_MARK_PATH - 1, slots[i].path);
    }
    if (file) {
        fclose(file);
    }
    free(slots);
    return used;
}

#ifdef CBM_ENABLE_TEST_SEAMS
static __declspec(noinline) int use_up_the_stack(volatile char *outer) {
    volatile char own[4096];
    own[0] = outer[0];
    return outer[0] == 'x' ? 0 : use_up_the_stack(own) + own[1];
}

static void break_down(const char *kind) {
    if (strcmp(kind, "overflow") == 0) {
        volatile char first[1] = {0};
        (void)use_up_the_stack(first);
    }
    if (strcmp(kind, "abort") == 0) {
        abort();
    }
    while (strcmp(kind, "hang") == 0) {
        Sleep(50);
    }
    *(volatile int *)NULL = 0;
}

void cbm_test_fault(const char *stage, const char *path) {
    char fault[512];
    char kind[16];
    DWORD len = GetEnvironmentVariableA("CBM_TEST_FAULT", fault, sizeof(fault));
    char *colon = len && len < sizeof(fault) ? strchr(fault, ':') : NULL;
    char *tail = colon ? strchr(colon + 1, ':') : NULL;
    if (!tail || !path) {
        return;
    }
    *colon = *tail++ = '\0';
    snprintf(kind, sizeof(kind), "%s", colon + 1);
    size_t path_len = strlen(path), tail_len = strlen(tail);
    if (strcmp(fault, stage) == 0 && path_len >= tail_len && strcmp(path + path_len - tail_len, tail) == 0) {
        break_down(kind);
    }
}
#else
void cbm_test_fault(const char *stage, const char *path) {
    (void)stage;
    (void)path;
}
#endif
