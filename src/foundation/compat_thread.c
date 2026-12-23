/*
 * compat_thread.c — Threads, mutexes, and aligned allocation over Win32.
 */
#include "foundation/constants.h"
#include "foundation/compat_thread.h"

#include <mimalloc.h>

#include <stdlib.h>

/* Default 8MB stack for all threads: deep pipeline passes need it. */
#define CBM_DEFAULT_STACK_SIZE ((size_t)8 * CBM_SZ_1K * CBM_SZ_1K)

/* ── Thread ───────────────────────────────────────────────────── */

typedef struct {
    void *(*fn)(void *);
    void *arg;
} win_thread_arg_t;

/* Room for the handlers when the stack is used up: without it Windows ends the process on the spot,
 * and neither the guard of a scanner nor the crash marks get a chance. */
void cbm_thread_reserve_handler_stack(void) {
    ULONG bytes = 64 * 1024;
    (void)SetThreadStackGuarantee(&bytes);
}

static DWORD WINAPI win_thread_wrapper(LPVOID lpParam) {
    cbm_thread_reserve_handler_stack();
    win_thread_arg_t *a = (win_thread_arg_t *)lpParam;
    void *(*fn)(void *) = a->fn;
    void *arg = a->arg;
    free(a);
    fn(arg);
    return 0;
}

int cbm_thread_create(cbm_thread_t *t, size_t stack_size, void *(*fn)(void *), void *arg) {
    if (stack_size == 0) {
        stack_size = CBM_DEFAULT_STACK_SIZE;
    }
    win_thread_arg_t *a = (win_thread_arg_t *)malloc(sizeof(win_thread_arg_t));
    if (!a) {
        return CBM_NOT_FOUND;
    }
    a->fn = fn;
    a->arg = arg;
    /* Only the part of the stack that is used takes memory. */
    t->handle = CreateThread(NULL, stack_size, win_thread_wrapper, a, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t->handle) {
        free(a);
        return CBM_NOT_FOUND;
    }
    return 0;
}

int cbm_thread_join(cbm_thread_t *t) {
    if (WaitForSingleObject(t->handle, INFINITE) != WAIT_OBJECT_0) {
        return CBM_NOT_FOUND;
    }
    CloseHandle(t->handle);
    t->handle = NULL;
    return 0;
}

int cbm_thread_detach(cbm_thread_t *t) {
    if (t->handle) {
        CloseHandle(t->handle);
        t->handle = NULL;
    }
    return 0;
}

/* ── Mutex ────────────────────────────────────────────────────── */

void cbm_mutex_init(cbm_mutex_t *m) {
    InitializeCriticalSection(&m->cs);
}

void cbm_mutex_lock(cbm_mutex_t *m) {
    EnterCriticalSection(&m->cs);
}

void cbm_mutex_unlock(cbm_mutex_t *m) {
    LeaveCriticalSection(&m->cs);
}

void cbm_mutex_destroy(cbm_mutex_t *m) {
    DeleteCriticalSection(&m->cs);
}

/* ── Aligned allocation ───────────────────────────────────────── */

int cbm_aligned_alloc(void **ptr, size_t alignment, size_t size) {
    *ptr = mi_malloc_aligned(size, alignment);
    return *ptr ? 0 : -1;
}

void cbm_aligned_free(void *ptr) {
    mi_free(ptr);
}
