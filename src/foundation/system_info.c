/*
 * system_info.c — CPU core count and RAM detection (GetSystemInfo +
 * GlobalMemoryStatusEx).
 *
 * Results are cached after first call (immutable hardware properties).
 */
#include "foundation/constants.h"

enum { MIN_WORKERS = 1, CBM_WORKERS_MAX = 256 };
#include "foundation/log.h"
#include "foundation/mem_core.h" /* cbm_alloc: one accounted allocation path */
#include "foundation/platform.h"
#include <stdatomic.h> // the system-info cache is published across worker threads
#include <stdint.h>    // uint64_t
#include <stdlib.h>    // strtol
#include <string.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

static cbm_system_info_t detect_system_now(void) {
    cbm_system_info_t info;
    memset(&info, 0, sizeof(info));

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    info.total_cores = (int)si.dwNumberOfProcessors;
    if (info.total_cores < 1) {
        info.total_cores = SKIP_ONE;
    }
    info.perf_cores = info.total_cores;

    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        info.total_ram = (size_t)ms.ullTotalPhys;
    }

    return info;
}

/* ── Public API ──────────────────────────────────────────────────── */

/* The cache is published once, by whichever thread gets there first: the
 * extract workers ask concurrently, and a struct assignment is not atomic.
 *
 * Three states rather than a flag, so the winner of the compare-exchange is the
 * only writer of cached_info: a loser returns the copy it detected itself,
 * which is the same answer, and a later reader sees the published struct
 * through the acquire/release pair. No mutex, so nothing has to be initialised
 * before first use, and no reader can observe a half-written struct. */
enum { INFO_EMPTY = 0, INFO_CLAIMED = 1, INFO_READY = 2 };
static _Atomic int info_state = INFO_EMPTY;
static cbm_system_info_t cached_info;

cbm_system_info_t cbm_system_info(void) {
    if (atomic_load_explicit(&info_state, memory_order_acquire) == INFO_READY) {
        return cached_info;
    }
    /* Detection only reads the OS (GetSystemInfo), so racing
     * threads doing it twice during startup costs a little and changes nothing. */
    cbm_system_info_t local = detect_system_now();
    int expected = INFO_EMPTY;
    if (atomic_compare_exchange_strong_explicit(&info_state, &expected, INFO_CLAIMED,
                                                memory_order_acq_rel, memory_order_relaxed)) {
        cached_info = local;
        atomic_store_explicit(&info_state, INFO_READY, memory_order_release);
    }
    return local;
}

int cbm_default_worker_count(bool initial) {
    /* CBM_WORKERS env override (clamped to [1, CBM_WORKERS_MAX]).
     * Same precedence shape as other CBM_* env overrides:
     * explicit override > implicit detection. */
    char buf[CBM_SZ_32];
    if (cbm_safe_getenv("CBM_WORKERS", buf, sizeof(buf), NULL) != NULL) {
        long n = strtol(buf, NULL, CBM_DECIMAL_BASE);
        if (n >= MIN_WORKERS && n <= CBM_WORKERS_MAX) {
            return (int)n;
        }
        cbm_log_warn("workers.env.invalid", "value", buf, "fallback", "detected");
    }

    cbm_system_info_t info = cbm_system_info();
    if (initial) {
        /* Use all cores for initial indexing — user is waiting */
        return info.total_cores;
    }
    /* Incremental: leave headroom for user's apps */
    int workers = info.perf_cores - SKIP_ONE;
    return workers > 0 ? workers : MIN_WORKERS;
}

/* -- Available RAM --------------------------------------------------
 *
 * Bytes the system could hand out right now, or 0 when the platform cannot
 * answer. Deliberately NOT cached: core counts and total RAM are immutable
 * hardware facts, but this changes continuously and the entire point is to
 * observe it DURING an index.
 *
 * Why this exists: the indexer decided "out of memory" by comparing its own
 * RSS against a static fraction of TOTAL ram. That refuses work a machine can
 * plainly do -- measured 2026-09-13, the linux kernel needs 31.75 GB on a
 * 48 GB host (66 percent) against a 0.5 default budget, and the same index
 * completed on the previous release by overshooting to 33.56 GB. Whether
 * memory is actually scarce is a property of the SYSTEM, not of a constant. */
size_t cbm_system_available_ram(void) {
    MEMORYSTATUSEX status;
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) {
        return (size_t)status.ullAvailPhys;
    }
    return 0;
}

size_t cbm_fs_free_bytes(const char *path) {
    if (!path || !path[0]) {
        return 0;
    }
    /* The QUOTA figure, not the volume's: on a disk with per-user quotas the
     * volume's free space is not what this process may actually write. */
    ULARGE_INTEGER avail = {0};
    /* Widened through the memory core rather than cbm_utf8_to_wide(), which
     * allocates with raw malloc: every allocation in this binary goes through
     * one accounted path (src/foundation/mem_core.h). */
    int wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (wide_len <= 0) {
        return 0;
    }
    wchar_t *wide = cbm_alloc(CBM_MEM_CLASS_OTHER, (size_t)wide_len * sizeof(wchar_t));
    if (!wide) {
        return 0;
    }
    size_t free_bytes = 0;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, wide_len) == wide_len &&
        GetDiskFreeSpaceExW(wide, &avail, NULL, NULL)) {
        free_bytes = (size_t)avail.QuadPart;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, wide);
    return free_bytes;
}
