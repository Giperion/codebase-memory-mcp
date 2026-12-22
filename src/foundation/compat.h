/*
 * compat.h — Windows/MSVC-CRT compatibility macros and shims.
 *
 * Provides TLS, sleep, strdup/strndup, getline and the POSIX names the
 * MSVC CRT lacks.
 */
#ifndef CBM_COMPAT_H
#define CBM_COMPAT_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* ── Thread-local storage ─────────────────────────────────────── */
#define CBM_TLS _Thread_local

/* ── POSIX names the MSVC CRT lacks ───────────────────────────── */
#include <BaseTsd.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
typedef SSIZE_T ssize_t;
#endif
#define cbm_strcasecmp _stricmp
#define cbm_strncasecmp _strnicmp
#define cbm_strtok_r strtok_s
#ifndef S_ISDIR
#define S_ISDIR(mode) (((mode) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(mode) (((mode) & _S_IFMT) == _S_IFREG)
#endif

/* ── Sleep ────────────────────────────────────────────────────── */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define cbm_usleep(us) Sleep((DWORD)((us) / 1000))

/* ── strdup / strndup ─────────────────────────────────────────── */
#define cbm_strdup _strdup
/* Implemented in compat.c */
char *cbm_strndup(const char *s, size_t n);

/* ── fileno ───────────────────────────────────────────────────── */
#define cbm_fileno _fileno

/* ── mkdir portability ───────────────────────────────────────── */
#include <direct.h>
#define cbm_mkdir(path) _mkdir(path)

/* ── clock_gettime / nanosleep ───────────────────────────────── */
#include <time.h>
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
/* Implemented in compat.c */
int cbm_clock_gettime(int clk_id, struct timespec *tp);
static inline int cbm_nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)rem;
    Sleep((DWORD)(req->tv_sec * 1000 + req->tv_nsec / 1000000));
    return 0;
}

/* Per-CALLING-THREAD CPU time in nanoseconds. Unlike cbm_clock_gettime (WALL
 * time) this advances only while the calling thread is actually scheduled on a CPU, so
 * a descheduled/starved thread accrues (almost) none. Use it to budget work
 * against real CPU consumed rather than wall-clock, which a contended host
 * inflates without the thread doing any work. GetThreadTimes kernel+user.
 * Returns 0 if the clock is unavailable. Implemented in compat.c. */
uint64_t cbm_thread_cpu_time_ns(void);

/* ── gmtime_r ────────────────────────────────────────────────── */
static inline struct tm *cbm_gmtime_r(const time_t *timep, struct tm *result) {
    return gmtime_s(result, timep) == 0 ? result : NULL;
}

/* ── mkdtemp ─────────────────────────────────────────────────── */
/* Translates /tmp/ to %TEMP%\ and copies result back to tmpl.
 * Callers MUST use char buf[CBM_SZ_256] or larger. */
char *cbm_mkdtemp(char *tmpl);

/* ── mkstemp ─────────────────────────────────────────────────── */
int cbm_mkstemp(char *tmpl);

/* Rewrite an absolute path into the form the platform's file APIs accept at
 * any length. Absolute drive paths beyond the legacy 260-char limit are
 * canonicalized and given the extended-length \\?\ prefix (SQLite passes such
 * UTF-8 paths through to CreateFileW unchanged). Returns false if the buffer
 * is too small or the path cannot be canonicalized. */
bool cbm_path_for_file_api(const char *path, char *out, size_t out_size);

/* ── setenv / unsetenv ───────────────────────────────────────── */
static inline int cbm_setenv(const char *name, const char *value, int overwrite) {
    (void)overwrite;
    if (!name || !value) {
        return EINVAL;
    }
    int name_chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, NULL, 0);
    int value_chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1, NULL, 0);
    wchar_t *wide_name =
        name_chars > 0 ? (wchar_t *)malloc((size_t)name_chars * sizeof(*wide_name)) : NULL;
    wchar_t *wide_value =
        value_chars > 0 ? (wchar_t *)malloc((size_t)value_chars * sizeof(*wide_value)) : NULL;
    bool converted =
        wide_name && wide_value &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wide_name, name_chars) > 0 &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1, wide_value, value_chars) > 0;
    if (!converted) {
        free(wide_name);
        free(wide_value);
        return EINVAL;
    }
    /* _putenv_s can reject UTF-8 bytes outside the active ANSI code page.
     * Narrow getenv returns bytes in that code page after this wide update. */
    int status = _wputenv_s(wide_name, wide_value);
    if (status == 0 && !SetEnvironmentVariableW(wide_name, wide_value)) {
        status = EINVAL;
    }
    free(wide_name);
    free(wide_value);
    return status;
}
static inline int cbm_unsetenv(const char *name) {
    if (!name) {
        return EINVAL;
    }
    int name_chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, NULL, 0);
    wchar_t *wide_name =
        name_chars > 0 ? (wchar_t *)malloc((size_t)name_chars * sizeof(*wide_name)) : NULL;
    if (!wide_name ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wide_name, name_chars) <= 0) {
        free(wide_name);
        return EINVAL;
    }
    int status = _putenv_s(name, "");
    if (status == 0) {
        SetLastError(ERROR_SUCCESS);
        if (!SetEnvironmentVariableW(wide_name, NULL) && GetLastError() != ERROR_ENVVAR_NOT_FOUND) {
            status = EINVAL;
        }
    }
    free(wide_name);
    return status;
}

/* ── Temp directory helper ───────────────────────────────────── */
static inline const char *cbm_tmpdir(void) {
    const char *t = getenv("TEMP");
    if (!t)
        t = getenv("TMP");
    return t ? t : ".";
}

#endif /* CBM_COMPAT_H */
