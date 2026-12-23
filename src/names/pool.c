/* Not the thread pool of Windows: that one holds back new threads while many of its threads wait, and here they do. */
#include "names/pool.h"

#include "foundation/compat_thread.h"
#include "foundation/mem_core.h"
#include "foundation/platform.h"

#include <stddef.h>
#include <stdlib.h>

enum { IDLE_MS = 5000 };                /* a thread without work for so long ends */
enum { STACK_BYTES = 8 * 1024 * 1024 }; /* what a deep source needs; only the part that is used takes memory */

/* Work for one or more threads. It belongs to the caller of cbm_pool_for(), or to the thread that does it. */
typedef struct task {
    void (*run)(void *context);
    void *context;
    int wanted; /* threads that may still join; the task is in the queue as long as it is not 0 */
    int active;
    bool owned; /* free() it when it is done */
    struct task *next;
} task_t;

/* All guarded by the lock. */
static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE work_added = CONDITION_VARIABLE_INIT;
static CONDITION_VARIABLE work_done = CONDITION_VARIABLE_INIT;
static task_t *first_task;
static int waiting; /* threads without a task, those that are just starting included */
static int wanted;  /* by all tasks in the queue */

/* False if it is not in the queue. */
static bool unlink_task(const task_t *task) {
    for (task_t **at = &first_task; *at; at = &(*at)->next) {
        if (*at == task) {
            *at = task->next;
            return true;
        }
    }
    return false;
}

static task_t *join_task(void) {
    task_t *task = first_task;
    task->active++;
    task->wanted--;
    if (!task->wanted) {
        unlink_task(task);
    }
    wanted--;
    waiting--;
    return task;
}

static void leave_task(task_t *task) {
    waiting++;
    task->active--;
    if (task->owned) {
        free(task);
    } else if (!task->active) {
        WakeAllConditionVariable(&work_done);
    }
}

static DWORD WINAPI thread_main(LPVOID unused) {
    cbm_thread_reserve_handler_stack();
    AcquireSRWLockExclusive(&lock);
    for (;;) {
        /* When one of them gives up waiting, Windows wakes the others, too: so the time is counted here. */
        for (ULONGLONG idle = GetTickCount64(); !first_task;) {
            ULONGLONG waited = GetTickCount64() - idle;
            if (waited >= IDLE_MS) {
                waiting--;
                ReleaseSRWLockExclusive(&lock);
                return 0;
            }
            (void)SleepConditionVariableSRW(&work_added, &lock, (DWORD)(IDLE_MS - waited) + 1, 0);
        }
        task_t *task = join_task();
        ReleaseSRWLockExclusive(&lock);
        task->run(task->context);
        cbm_mem_class_flush_thread();
        AcquireSRWLockExclusive(&lock);
        leave_task(task);
    }
}

static bool start_thread(void) {
    HANDLE thread = CreateThread(NULL, STACK_BYTES, thread_main, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (thread) {
        CloseHandle(thread);
    }
    return thread != NULL;
}

/* Queues the task and starts threads if too few are waiting. */
static void add_task(task_t *task) {
    AcquireSRWLockExclusive(&lock);
    task_t **last = &first_task;
    while (*last) {
        last = &(*last)->next;
    }
    *last = task;
    int count = task->wanted;
    wanted += count;
    int missing = wanted > waiting ? wanted - waiting : 0;
    waiting += missing;
    ReleaseSRWLockExclusive(&lock);
    for (int i = missing; i < count; i++) {
        WakeConditionVariable(&work_added);
    }
    while (missing && start_thread()) {
        missing--;
    }
    if (missing) {
        AcquireSRWLockExclusive(&lock);
        waiting -= missing;
        ReleaseSRWLockExclusive(&lock);
    }
}

/* ---- many calls ---- */

typedef struct {
    void (*run)(int index, void *context);
    void *context;
    LONG count;
    volatile LONG next;
} series_t;

static void take_part(void *context) {
    series_t *series = context;
    for (LONG i; (i = InterlockedIncrement(&series->next) - 1) < series->count;) {
        series->run((int)i, series->context);
    }
}

void cbm_pool_for(int count, int threads, void (*run)(int index, void *context), void *context) {
    series_t series = {run, context, count, 0};
    int helpers = threads > 0 ? threads : cbm_default_worker_count(true);
    helpers = (helpers < count ? helpers : count) - 1;
    if (helpers < 1) {
        take_part(&series);
        return;
    }
    task_t task = {.run = take_part, .context = &series, .wanted = helpers};
    add_task(&task);
    take_part(&series);
    AcquireSRWLockExclusive(&lock);
    if (unlink_task(&task)) {
        wanted -= task.wanted; /* nothing is left for these */
    }
    while (task.active) {
        SleepConditionVariableSRW(&work_done, &lock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&lock);
}

/* ---- one call ---- */

bool cbm_pool_start(void (*run)(void *context), void *context) {
    task_t *task = malloc(sizeof(*task));
    if (!task) {
        return false;
    }
    *task = (task_t){.run = run, .context = context, .wanted = 1, .owned = true};
    add_task(task);
    AcquireSRWLockExclusive(&lock);
    bool failed = !waiting && unlink_task(task); /* no thread could be started */
    wanted -= failed;
    ReleaseSRWLockExclusive(&lock);
    if (failed) {
        free(task);
    }
    return !failed;
}
