/*
 * compat.c — Implementations of the shims declared in compat.h.
 */
#include "foundation/compat.h"
#include "foundation/constants.h"
#include "foundation/secure_random.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>

/* ── strndup ───────────────────────────────── */

char *cbm_strndup(const char *s, size_t n) {
    if (!s) {
        return NULL;
    }
    size_t len = 0;
    while (len < n && s[len]) {
        len++;
    }
    char *d = (char *)malloc(len + SKIP_ONE);
    if (d) {
        memcpy(d, s, len);
        d[len] = '\0';
    }
    return d;
}

/* ── mkdtemp ───────────────────────────────── */

#include <direct.h>
#include "foundation/win_utf8.h"

char *cbm_mkdtemp(char *tmpl) {
    /* Per-call storage: concurrent callers must not share a buffer. */
    char buf[CBM_SZ_512];
    int written;
    if (strncmp(tmpl, "/tmp/", 5) == 0) {
        const char *tmp = getenv("TEMP");
        if (!tmp)
            tmp = getenv("TMP");
        if (!tmp)
            tmp = ".";
        written = snprintf(buf, sizeof(buf), "%s\\%s", tmp, tmpl + 5);
    } else {
        written = snprintf(buf, sizeof(buf), "%s", tmpl);
    }
    if (written < 0 || (size_t)written >= sizeof(buf)) {
        errno = ENAMETOOLONG;
        return NULL;
    }

    size_t length = strlen(buf);
    if (length < 6 || strcmp(buf + length - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return NULL;
    }

    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    bool created = false;
    for (int attempt = 0; attempt < 128; attempt++) {
        unsigned char random_suffix[6];
        if (!cbm_secure_random(random_suffix, sizeof(random_suffix))) {
            errno = EIO;
            return NULL;
        }
        for (size_t index = 0; index < sizeof(random_suffix); index++) {
            buf[length - sizeof(random_suffix) + index] =
                alphabet[random_suffix[index] % (sizeof(alphabet) - 1)];
        }

        /* A name collision is retried; any other filesystem refusal is returned
         * to the caller immediately. */
        wchar_t *wide_directory = cbm_utf8_to_wide(buf);
        errno = 0;
        int mkdir_result = wide_directory ? _wmkdir(wide_directory) : -1;
        int mkdir_error = errno;
        free(wide_directory);
        if (mkdir_result == 0) {
            created = true;
            break;
        }
        if (mkdir_error == EEXIST) {
            continue;
        }
        errno = mkdir_error != 0 ? mkdir_error : EACCES;
        return NULL;
    }
    if (!created) {
        errno = EEXIST;
        return NULL;
    }
    /* Normalize to forward slashes. Callers embed this path in JSON repo_path
     * (where "\t"/"\a" are invalid escapes → index fails) and pass it to git -C.
     * Windows file APIs accept forward slashes, so the created dir is unaffected. */
    for (char *p = buf; *p; p++) {
        if (*p == '\\') {
            *p = '/';
        }
    }
    /* Copy result back — callers now use char[CBM_SZ_256]+ buffers */
    strcpy(tmpl, buf);
    return tmpl;
}

bool cbm_path_for_file_api(const char *path, char *out, size_t out_size) {
    if (!path || !out || out_size == 0) {
        return false;
    }
    wchar_t *wide = cbm_path_to_wide(path);
    char *narrow = wide ? cbm_wide_to_utf8(wide) : NULL;
    free(wide);
    if (!narrow) {
        return false;
    }
    size_t needed = strlen(narrow);
    bool fits = needed < out_size;
    if (fits) {
        memcpy(out, narrow, needed + 1U);
    }
    free(narrow);
    return fits;
}

/* ── mkstemp ───────────────────────────────── */

int cbm_mkstemp(char *tmpl) {
    /* Rewrite /tmp/ to %TEMP%\ like cbm_mkdtemp */
    /* Per-call storage: staging files can be created concurrently, so a
     * process-global scratch buffer is a data race. */
    char buf[CBM_SZ_4K];
    int written;
    if (strncmp(tmpl, "/tmp/", 5) == 0) {
        const char *tmp = getenv("TEMP");
        if (!tmp)
            tmp = getenv("TMP");
        if (!tmp)
            tmp = ".";
        written = snprintf(buf, sizeof(buf), "%s\\%s", tmp, tmpl + 5);
    } else {
        written = snprintf(buf, sizeof(buf), "%s", tmpl);
    }
    if (written < 0 || (size_t)written >= sizeof(buf)) {
        errno = ENAMETOOLONG;
        return CBM_NOT_FOUND;
    }
    /* Keep the six-character mkstemp contract, but do not use _wmktemp:
     * that CRT helper has a tiny name space on Windows and retained worker
     * logs can exhaust it during recovery. The exclusive open closes races
     * with other processes; collisions simply draw another random name. */
    wchar_t *wide_template = cbm_utf8_to_wide(buf);
    if (!wide_template) {
        errno = EINVAL;
        return CBM_NOT_FOUND;
    }
    size_t wide_len = wcslen(wide_template);
    if (wide_len < 6 || wcscmp(wide_template + wide_len - 6, L"XXXXXX") != 0) {
        free(wide_template);
        errno = EINVAL;
        return CBM_NOT_FOUND;
    }
    static const wchar_t hex[] = L"0123456789abcdef";
    int saved_errno = EEXIST;
    for (int attempt = 0; attempt < 128; attempt++) {
        unsigned int random_bits = 0;
        if (!cbm_secure_random(&random_bits, sizeof(random_bits))) {
            saved_errno = EIO;
            break;
        }
        for (int digit = 0; digit < 6; digit++) {
            wide_template[wide_len - 6 + digit] = hex[(random_bits >> (digit * 4)) & 0xf];
        }
        char *expanded = cbm_wide_to_utf8(wide_template);
        wchar_t *wide_open = expanded ? cbm_path_to_wide(expanded) : NULL;
        if (!expanded || !wide_open || strlen(expanded) >= sizeof(buf)) {
            free(expanded);
            free(wide_open);
            saved_errno = ENAMETOOLONG;
            break;
        }
        int fd = _wopen(wide_open, _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY, _S_IREAD | _S_IWRITE);
        saved_errno = errno;
        free(wide_open);
        if (fd >= 0) {
            strcpy(tmpl, expanded);
            free(expanded);
            free(wide_template);
            return fd;
        }
        free(expanded);
        if (saved_errno != EEXIST) {
            break;
        }
    }
    free(wide_template);
    errno = saved_errno;
    return CBM_NOT_FOUND;
}

/* ── clock_gettime ─────────────────────────── */

int cbm_clock_gettime(int clk_id, struct timespec *tp) {
    (void)clk_id;
    LARGE_INTEGER freq, count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    tp->tv_sec = (time_t)(count.QuadPart / freq.QuadPart);
    tp->tv_nsec = (long)((count.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart);
    return 0;
}

/* ── Per-thread CPU time ──────────────────────────────────────── */

uint64_t cbm_thread_cpu_time_ns(void) {
    FILETIME creation, exit_time, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &creation, &exit_time, &kernel, &user)) {
        return 0;
    }
    /* kernel/user each carry a 64-bit count of 100-ns ticks split across a
     * FILETIME's two DWORDs; recombine, sum, and scale to nanoseconds. The
     * shift-combine avoids casting to ULARGE_INTEGER (alignment-unsafe per
     * MSDN). */
    uint64_t kernel_ticks = ((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
    uint64_t user_ticks = ((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime;
    return (kernel_ticks + user_ticks) * 100ULL;
}
