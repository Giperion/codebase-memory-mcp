/* Names the file that a worker process was busy with when it crashed or was stopped.
 *
 * The marks live in a memory-mapped file, so they outlast the process and setting one costs a copy of the path. The
 * thread that crashes flags its own mark: the culprit is then known for certain. */
#ifndef CBM_CRASH_MARKER_H
#define CBM_CRASH_MARKER_H

#include <stdbool.h>
#include <stddef.h>

enum { CBM_CRASH_MARK_PATH = 1016 };

typedef struct {
    char path[CBM_CRASH_MARK_PATH];
    bool culprit; /* its thread raised the exception */
} cbm_crash_mark_t;

/* In the worker: creates `path` and marks from now on. Without this call the marks are no-ops. */
bool cbm_crash_marker_open(const char *path);
/* This thread works on a file until the next call. Marks do not nest. */
void cbm_crash_marker_enter(const char *rel_path);
void cbm_crash_marker_leave(void);

/* In the supervisor: the files in work when the process ended, culprits first, then the oldest first. Returns their
 * number; 0 also when there is no such file. */
size_t cbm_crash_marker_read(const char *path, cbm_crash_mark_t *out, size_t cap);

/* Test builds only, else a no-op: CBM_TEST_FAULT="<stage>:<crash|abort|hang|overflow>:<end of the path>" breaks the
 * process, or only this thread, when `stage` works on that file. */
void cbm_test_fault(const char *stage, const char *path);

#endif
