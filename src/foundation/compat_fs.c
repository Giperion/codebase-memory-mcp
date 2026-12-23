/*
 * compat_fs.c — File system operations over UTF-8 paths.
 */
#include "foundation/constants.h"
#include "foundation/compat_fs.h"
#include "foundation/git_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <direct.h>   /* _wmkdir */
#include <errno.h>    /* errno for spawn-failure logging */
#include <fcntl.h>    /* _O_RDONLY */
#include <io.h>       /* _wunlink, _open_osfhandle, _close */
#include <share.h>    /* _SH_DENYRW */
#include <sys/stat.h> /* _S_IREAD */
#include <stdint.h>   /* intptr_t */
#include "foundation/log.h"
#include "foundation/win_utf8.h"

struct cbm_dir {
    HANDLE find_handle;
    WIN32_FIND_DATAW find_data;
    wchar_t wide_pattern[CBM_PATH_MAX];
    cbm_dirent_t entry;
    bool first;
    bool done;
};

cbm_dir_t *cbm_opendir(const char *path) {
    if (!path) {
        return NULL;
    }
    wchar_t *wpath = cbm_path_to_wide(path);
    if (!wpath) {
        return NULL;
    }

    size_t wlen = wcslen(wpath);
    if (wlen == 0 || wlen + 2 >= CBM_PATH_MAX) {
        free(wpath);
        return NULL;
    }

    cbm_dir_t *d = (cbm_dir_t *)calloc(CBM_ALLOC_ONE, sizeof(cbm_dir_t));
    if (!d) {
        free(wpath);
        return NULL;
    }

    wmemcpy(d->wide_pattern, wpath, wlen + 1);
    wchar_t *p = d->wide_pattern + wlen - SKIP_ONE;
    if (*p != L'\\' && *p != L'/') {
        ++p;
        *p++ = L'\\';
    } else {
        ++p;
    }
    *p++ = L'*';
    *p = L'\0';
    free(wpath);

    d->find_handle = FindFirstFileW(d->wide_pattern, &d->find_data);
    if (d->find_handle == INVALID_HANDLE_VALUE) {
        free(d);
        return NULL;
    }
    d->first = true;
    d->done = false;
    return d;
}

cbm_dirent_t *cbm_readdir(cbm_dir_t *d) {
    if (!d || d->done) {
        return NULL;
    }
    if (!d->first) {
        if (!FindNextFileW(d->find_handle, &d->find_data)) {
            d->done = true;
            return NULL;
        }
    }
    d->first = false;

    while (d->find_data.cFileName[0] == L'.' &&
           (d->find_data.cFileName[1] == L'\0' ||
            (d->find_data.cFileName[1] == L'.' && d->find_data.cFileName[2] == L'\0'))) {
        if (!FindNextFileW(d->find_handle, &d->find_data)) {
            d->done = true;
            return NULL;
        }
    }

    char *u8 = cbm_wide_to_utf8(d->find_data.cFileName);
    if (!u8) {
        d->done = true;
        return NULL;
    }
    size_t nlen = strlen(u8);
    if (nlen >= CBM_DIRENT_NAME_MAX) {
        nlen = CBM_DIRENT_NAME_MAX - SKIP_ONE;
    }
    memcpy(d->entry.name, u8, nlen);
    d->entry.name[nlen] = '\0';
    free(u8);
    d->entry.is_dir = (d->find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return &d->entry;
}

int cbm_path_info_utf8(const char *path, cbm_path_info_t *out) {
    if (!path || !out) {
        return CBM_PATH_INFO_UNAVAILABLE;
    }
    wchar_t *wpath = cbm_path_to_wide(path);
    if (!wpath) {
        return CBM_PATH_INFO_UNAVAILABLE;
    }
    WIN32_FILE_ATTRIBUTE_DATA data;
    BOOL ok = GetFileAttributesExW(wpath, GetFileExInfoStandard, &data);
    DWORD path_error = ok ? ERROR_SUCCESS : GetLastError();
    free(wpath);
    if (!ok) {
        return path_error == ERROR_FILE_NOT_FOUND || path_error == ERROR_PATH_NOT_FOUND
                   ? CBM_PATH_INFO_ABSENT
                   : CBM_PATH_INFO_UNAVAILABLE;
    }
    memset(out, 0, sizeof(*out));
    out->is_directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    out->is_symlink = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    out->is_regular = !out->is_directory && !out->is_symlink;
    uint64_t file_size = ((uint64_t)data.nFileSizeHigh << 32) | (uint64_t)data.nFileSizeLow;
    out->size = (int64_t)file_size;
    uint64_t written = ((uint64_t)data.ftLastWriteTime.dwHighDateTime << 32) |
                       (uint64_t)data.ftLastWriteTime.dwLowDateTime;
    enum { NANOSECONDS_PER_WINDOWS_TICK = 100 };
    const uint64_t windows_to_unix_ticks = UINT64_C(116444736000000000);
    out->mtime_ns =
        written >= windows_to_unix_ticks
            ? (int64_t)((written - windows_to_unix_ticks) * NANOSECONDS_PER_WINDOWS_TICK)
            : 0;
    return CBM_PATH_INFO_OK;
}

void cbm_closedir(cbm_dir_t *d) {
    if (d) {
        if (d->find_handle != INVALID_HANDLE_VALUE) {
            FindClose(d->find_handle);
        }
        free(d);
    }
}

/* _popen replacement that inherits ONLY the child's stdout pipe.
 *
 * The CRT's _popen uses CreateProcess(bInheritHandles=TRUE), which leaks EVERY
 * inheritable handle we hold into the child — listening/client sockets, the
 * Winsock/AFD helper handles created by WSAStartup, the MCP stdio pipe, etc.
 * When the child is git-for-Windows (MSYS2/Cygwin runtime), its startup walks
 * every inherited handle and calls NtQueryObject on each to classify it; on an
 * inherited socket/AFD handle NtQueryObject deadlocks, which wedges the server.
 *
 * The fix: spawn via CreateProcessW with STARTUPINFOEXW + an explicit
 * PROC_THREAD_ATTRIBUTE_HANDLE_LIST containing only the stdout write-end and a
 * NUL handle for stdin/stderr. Nothing else crosses into git, so there is no
 * foreign handle to deadlock on.
 *
 * There is deliberately NO fallback to _popen when the isolated spawn fails:
 * falling back would silently re-arm the deadlock. cbm_popen logs a structured
 * warning and returns NULL instead (every call site handles NULL). */

enum { CBM_POPEN_MAX = 16 };
static struct {
    FILE *fp;
    HANDLE proc;
} g_popen_tab[CBM_POPEN_MAX];
static CRITICAL_SECTION g_popen_lock;
static INIT_ONCE g_popen_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK cbm_popen_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_popen_lock);
    return TRUE;
}

/* Resolve the shell explicitly — %COMSPEC%, else <system dir>\cmd.exe — so it
 * can be passed as lpApplicationName and CreateProcess never walks the search
 * path (no cmd.exe planting from a hostile CWD). Heap string; caller frees. */
static wchar_t *cbm_resolve_comspec(void) {
    wchar_t buf[MAX_PATH];
    const wchar_t suffix[] = L"\\cmd.exe";
    DWORD n = GetEnvironmentVariableW(L"COMSPEC", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        UINT sn = GetSystemDirectoryW(buf, MAX_PATH);
        if (sn == 0 || (size_t)sn + wcslen(suffix) >= MAX_PATH) {
            return NULL;
        }
        wmemcpy(buf + sn, suffix, wcslen(suffix) + 1);
    }
    return _wcsdup(buf);
}

/* On failure returns NULL with *stage naming the failing step and *gle the
 * GetLastError value captured at that step (0 when errno is the signal). */
/* env: a CREATE_UNICODE_ENVIRONMENT block for the child, or NULL to inherit. */
static FILE *cbm_popen_isolated(const char *cmd, const wchar_t *env, const char **stage,
                                DWORD *gle) {
    *stage = "";
    *gle = 0;
    InitOnceExecuteOnce(&g_popen_once, cbm_popen_init, NULL, NULL);

    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;

    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        *stage = "pipe";
        *gle = GetLastError();
        return NULL;
    }
    /* The parent read-end must never cross into the child. */
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    /* NUL for the child's stdin/stderr so it never touches our real stdin
     * pipe. If NUL cannot be opened, fail: STARTF_USESTDHANDLES slots must
     * never carry INVALID_HANDLE_VALUE. */
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (nul == INVALID_HANDLE_VALUE) {
        *stage = "nul";
        *gle = GetLastError();
        CloseHandle(rd);
        CloseHandle(wr);
        return NULL;
    }

    HANDLE inherit[2];
    inherit[0] = wr;
    inherit[1] = nul;

    SIZE_T attr_sz = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_sz);
    LPPROC_THREAD_ATTRIBUTE_LIST attr = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attr_sz);
    BOOL attr_init = attr && InitializeProcThreadAttributeList(attr, 1, 0, &attr_sz);
    BOOL prepared =
        attr_init && UpdateProcThreadAttribute(attr, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                               sizeof(inherit), NULL, NULL);
    DWORD attr_gle = prepared ? 0 : GetLastError();

    STARTUPINFOEXW si;
    ZeroMemory(&si, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = nul;
    si.lpAttributeList = attr;

    /* Run through cmd.exe /c so command quoting and `2>NUL` behave as under
     * _popen. The command line is heap-composed (no fixed-size truncation)
     * and widened via UTF-8 so non-ASCII repo paths survive intact. */
    wchar_t *app = cbm_resolve_comspec();
    wchar_t *wcmdline = NULL;
    if (app) {
        size_t u8len = strlen(cmd) + sizeof("cmd.exe /c ");
        char *u8 = (char *)malloc(u8len);
        if (u8) {
            snprintf(u8, u8len, "cmd.exe /c %s", cmd);
            wcmdline = cbm_utf8_to_wide(u8);
            free(u8);
        }
    }

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    BOOL created = FALSE;
    if (!prepared) {
        *stage = "attr";
        *gle = attr_gle;
    } else if (!app || !wcmdline) {
        *stage = "cmdline";
        *gle = ERROR_NOT_ENOUGH_MEMORY;
    } else {
        DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW;
        if (env) {
            flags |= CREATE_UNICODE_ENVIRONMENT;
        }
        created = CreateProcessW(app, wcmdline, NULL, NULL, TRUE, flags, (LPVOID)env, NULL,
                                 &si.StartupInfo, &pi);
        if (!created) {
            *stage = "spawn";
            *gle = GetLastError();
        }
    }

    free(app);
    free(wcmdline);
    if (attr) {
        if (attr_init) {
            DeleteProcThreadAttributeList(attr);
        }
        free(attr);
    }
    CloseHandle(wr); /* the child owns the write-end now */
    CloseHandle(nul);
    if (!created) {
        CloseHandle(rd);
        return NULL;
    }
    CloseHandle(pi.hThread);

    int fd = _open_osfhandle((intptr_t)rd, _O_RDONLY);
    if (fd == -1) {
        *stage = "osfhandle";
        CloseHandle(rd);
        CloseHandle(pi.hProcess);
        return NULL;
    }
    FILE *fp = _fdopen(fd, "r"); /* takes ownership of fd/rd */
    if (!fp) {
        *stage = "fdopen";
        _close(fd);
        CloseHandle(pi.hProcess);
        return NULL;
    }

    EnterCriticalSection(&g_popen_lock);
    for (int i = 0; i < CBM_POPEN_MAX; i++) {
        if (!g_popen_tab[i].fp) {
            g_popen_tab[i].fp = fp;
            g_popen_tab[i].proc = pi.hProcess;
            LeaveCriticalSection(&g_popen_lock);
            return fp;
        }
    }
    LeaveCriticalSection(&g_popen_lock);
    /* Table full (shouldn't happen): don't leak the process handle. */
    *stage = "table";
    CloseHandle(pi.hProcess);
    fclose(fp);
    return NULL;
}

static FILE *cbm_popen_read_isolated(const char *cmd, const wchar_t *env) {
    const char *stage = "";
    DWORD gle = 0;
    FILE *fp = cbm_popen_isolated(cmd, env, &stage, &gle);
    if (!fp) {
        char glebuf[CBM_SZ_16];
        char errnobuf[CBM_SZ_16];
        snprintf(glebuf, sizeof(glebuf), "%lu", (unsigned long)gle);
        snprintf(errnobuf, sizeof(errnobuf), "%d", errno);
        cbm_log_warn("compat.popen_isolated_failed", "stage", stage, "gle", glebuf, "errno",
                     errnobuf);
    }
    return fp;
}

FILE *cbm_popen(const char *cmd, const char *mode) {
    /* Our git shell-outs are all read-mode; they MUST use the isolated
     * spawn. On failure, log and fail the call — never fall back to
     * _popen, whose full handle inheritance re-arms the hang (#798). */
    if (mode && mode[0] == 'r' && mode[1] == '\0') {
        return cbm_popen_read_isolated(cmd, NULL);
    }
    return _popen(cmd, mode);
}

FILE *cbm_popen_git(const char *cmd) {
    /* Fail closed: without the scrubbed block the child would inherit a
     * caller's GIT_DIR and read the wrong repository (#2003). */
    wchar_t *env = cbm_git_child_env_block();
    if (!env) {
        cbm_log_warn("compat.popen_git_env_failed", "stage", "env_block");
        return NULL;
    }
    FILE *fp = cbm_popen_read_isolated(cmd, env);
    cbm_git_child_env_free(env); /* CreateProcessW copies the block into the child */
    return fp;
}

int cbm_pclose(FILE *f) {
    InitOnceExecuteOnce(&g_popen_once, cbm_popen_init, NULL, NULL);

    HANDLE proc = NULL;
    EnterCriticalSection(&g_popen_lock);
    for (int i = 0; i < CBM_POPEN_MAX; i++) {
        if (g_popen_tab[i].fp == f) {
            proc = g_popen_tab[i].proc;
            g_popen_tab[i].fp = NULL;
            g_popen_tab[i].proc = NULL;
            break;
        }
    }
    LeaveCriticalSection(&g_popen_lock);

    if (!proc) {
        return _pclose(f); /* opened via _popen (non-read mode) */
    }
    fclose(f);
    WaitForSingleObject(proc, INFINITE);
    DWORD code = 0;
    BOOL got = GetExitCodeProcess(proc, &code);
    CloseHandle(proc);
    return got ? (int)code : -1;
}

FILE *cbm_fopen(const char *path, const char *mode) {
    wchar_t *wpath = cbm_path_to_wide(path);
    if (!wpath) {
        return NULL;
    }
    wchar_t *wmode = cbm_utf8_to_wide(mode);
    if (!wmode) {
        free(wpath);
        return NULL;
    }
    FILE *f = _wfopen(wpath, wmode);
    free(wpath);
    free(wmode);
    return f;
}

static bool cbm_windows_mkdir_component(wchar_t *path) {
    if (_wmkdir(path) != 0 && errno != EEXIST) {
        return false;
    }
    DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U &&
           (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U;
}

bool cbm_mkdir_p(const char *path, int mode) {
    (void)mode;
    if (!path || path[0] == '\0') {
        return false;
    }
    wchar_t *wpath = cbm_path_to_wide(path);
    if (!wpath) {
        return false;
    }

    size_t wlen = wcslen(wpath);
    wchar_t *tmp = (wchar_t *)malloc((wlen + 1) * sizeof(wchar_t));
    if (!tmp) {
        free(wpath);
        return false;
    }
    wmemcpy(tmp, wpath, wlen + 1);
    size_t start = wlen > 0U && cbm_win_path_separator(tmp[0]) ? 1U : 0U;
    if (wlen >= 8U && _wcsnicmp(tmp, L"\\\\?\\UNC\\", 8U) == 0) {
        /* Extended UNC roots are \\?\UNC\server\share\. Neither the server
         * nor share component is creatable; begin with the first descendant. */
        size_t separators = 0U;
        start = 8U;
        while (start < wlen && separators < 2U) {
            if (cbm_win_path_separator(tmp[start])) {
                separators++;
            }
            start++;
        }
    } else if (wlen >= 7U && wcsncmp(tmp, L"\\\\?\\", 4U) == 0 && tmp[5] == L':' &&
               cbm_win_path_separator(tmp[6])) {
        start = 7U;
    } else if (wlen >= 3U && tmp[1] == L':' && cbm_win_path_separator(tmp[2])) {
        start = 3U;
    } else if (wlen >= 2U && cbm_win_path_separator(tmp[0]) && cbm_win_path_separator(tmp[1])) {
        size_t separators = 0U;
        start = 2U;
        while (start < wlen && separators < 2U) {
            if (cbm_win_path_separator(tmp[start])) {
                separators++;
            }
            start++;
        }
    }
    bool ok = true;
    for (wchar_t *p = tmp + start; ok && *p; p++) {
        if (cbm_win_path_separator(*p)) {
            if (p == tmp || cbm_win_path_separator(p[-1])) {
                continue;
            }
            wchar_t separator = *p;
            *p = L'\0';
            ok = cbm_windows_mkdir_component(tmp);
            *p = separator;
        }
    }
    if (ok) {
        ok = cbm_windows_mkdir_component(tmp);
    }
    free(tmp);
    free(wpath);
    return ok;
}

int cbm_unlink(const char *path) {
    wchar_t *wpath = cbm_path_to_wide(path);
    if (!wpath) {
        return CBM_NOT_FOUND;
    }
    int ret = _wunlink(wpath);
    free(wpath);
    return ret;
}

int cbm_rmdir(const char *path) {
    wchar_t *wpath = cbm_path_to_wide(path);
    if (!wpath) {
        return CBM_NOT_FOUND;
    }
    int ret = _wrmdir(wpath);
    free(wpath);
    return ret;
}

int cbm_lockfile_open(const char *path, bool create) {
    wchar_t *wpath = cbm_path_to_wide(path);
    if (!wpath) {
        errno = EINVAL;
        return -1;
    }
    int flags = _O_RDWR | _O_BINARY | _O_NOINHERIT | (create ? _O_CREAT : 0);
    /* _SH_DENYRW: every other open of this file, from any process, fails
     * with EACCES until this descriptor closes -- including at death. */
    int fd = _wsopen(wpath, flags, _SH_DENYRW, _S_IREAD | _S_IWRITE);
    free(wpath);
    return fd;
}

void cbm_lockfile_close(int fd) {
    if (fd >= 0) {
        (void)_close(fd);
    }
}

/* Canonicalize an EXISTING path (collapse `..`, resolve links/junctions):
 * the final path is queried from an opened handle.
 * The previous callers used the ANSI CRT (_access/_fullpath) on UTF-8
 * input — locale-dependent by construction: on a CJK system codepage (e.g.
 * Big5) the UTF-8 bytes of a CJK path re-decode into different characters and
 * canonicalization corrupts the path (#973).  GetFullPathNameW alone is also
 * only lexical and would let an allowed-root check follow a junction outside
 * the root.  Returns 0 when the path does not exist or cannot be resolved. */
int cbm_canonical_path(const char *path, char *out, size_t out_sz) {
    if (!path || !out || out_sz == 0) {
        return 0;
    }
    wchar_t *wpath = cbm_path_to_wide(path);
    if (!wpath) {
        return 0;
    }
    HANDLE handle = CreateFileW(wpath, FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wpath);
    if (handle == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD needed =
        GetFinalPathNameByHandleW(handle, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    /* MAXDWORD keeps the +1 below safe; calloc rejects an unrepresentable
     * capacity * sizeof(wchar_t) allocation on narrower size_t targets. */
    if (needed == 0 || needed == MAXDWORD) {
        (void)CloseHandle(handle);
        return 0;
    }
    size_t capacity = (size_t)needed + 1;
    wchar_t *wfull = calloc(capacity, sizeof(*wfull));
    if (!wfull) {
        (void)CloseHandle(handle);
        return 0;
    }
    DWORD n = GetFinalPathNameByHandleW(handle, wfull, (DWORD)capacity,
                                        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    (void)CloseHandle(handle);
    if (n == 0 || (size_t)n >= capacity) {
        free(wfull);
        return 0;
    }

    /* Preserve the conventional DOS/UNC form returned by the old API while
     * retaining the handle-based resolution. */
    if (wcsncmp(wfull, L"\\\\?\\UNC\\", 8) == 0) {
        size_t tail_length = wcslen(wfull + 8);
        wmemmove(wfull + 2, wfull + 8, tail_length + 1);
        wfull[0] = L'\\';
        wfull[1] = L'\\';
    } else if (wcsncmp(wfull, L"\\\\?\\", 4) == 0) {
        size_t tail_length = wcslen(wfull + 4);
        wmemmove(wfull, wfull + 4, tail_length + 1);
    }
    char *utf8 = cbm_wide_to_utf8(wfull);
    free(wfull);
    if (!utf8) {
        return 0;
    }
    size_t len = strlen(utf8);
    if (len >= out_sz) {
        free(utf8);
        return 0;
    }
    memcpy(out, utf8, len + 1);
    free(utf8);
    return 1;
}

/* rename() with overwrite semantics: the CRT rename fails with EEXIST when the
 * target exists, so use write-through MoveFileExW(MOVEFILE_REPLACE_EXISTING)
 * (wide paths — raw MoveFileExA would re-mangle non-ASCII cache paths). */
int cbm_rename_replace(const char *src, const char *dst) {
    wchar_t *wsrc = cbm_path_to_wide(src);
    wchar_t *wdst = cbm_path_to_wide(dst);
    int ret = CBM_NOT_FOUND;
    if (wsrc && wdst) {
        /* A virus scanner looks at a new file, and at one that is replaced, for a moment. */
        enum { TRIES = 20, WAIT_MS = 10 };
        BOOL moved = FALSE;
        for (int i = 0; !moved && i < TRIES; i++) {
            if (i > 0) {
                Sleep(WAIT_MS);
            }
            moved = MoveFileExW(wsrc, wdst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
            if (!moved && GetLastError() != ERROR_ACCESS_DENIED && GetLastError() != ERROR_SHARING_VIOLATION) {
                break;
            }
        }
        if (moved) {
            ret = 0;
        } else {
            /* Translate the Win32 error into errno so callers can report WHY.
             *
             * Callers log `errno` after a failed rename (see
             * finalize.rename_failed in the pipeline). Without this the value
             * is whatever happened to be left there by an unrelated CRT call,
             * so the one field that should explain an atomic-publish
             * failure was noise. #1620 is exactly that: an ACL problem surfaced
             * to the user as "Pipeline failed. Check repo_path exists and
             * contains source files" — blaming their repository — because
             * ERROR_ACCESS_DENIED never reached the log.
             *
             * ERROR_ACCESS_DENIED is the interesting one here: MoveFileEx needs
             * DELETE on the destination, which a cache file created under an
             * empty or foreign DACL does not grant. */
            DWORD error = GetLastError();
            switch (error) {
            case ERROR_ACCESS_DENIED:
            case ERROR_WRITE_PROTECT:
                errno = EACCES;
                break;
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
                errno = ENOENT;
                break;
            case ERROR_SHARING_VIOLATION:
            case ERROR_LOCK_VIOLATION:
            case ERROR_USER_MAPPED_FILE:
                errno = EBUSY;
                break;
            case ERROR_NOT_SAME_DEVICE:
                errno = EXDEV;
                break;
            case ERROR_DISK_FULL:
                errno = ENOSPC;
                break;
            case ERROR_INVALID_NAME:
            case ERROR_FILENAME_EXCED_RANGE:
                errno = ENAMETOOLONG;
                break;
            default:
                errno = EIO;
                break;
            }
            ret = CBM_NOT_FOUND;
        }
    }
    free(wsrc);
    free(wdst);
    return ret;
}

int cbm_rename_noreplace(const char *src, const char *dst) {
    if (!src || !dst || !src[0] || !dst[0]) {
        return CBM_NOT_FOUND;
    }
    wchar_t *wsrc = cbm_path_to_wide(src);
    wchar_t *wdst = cbm_path_to_wide(dst);
    int ret = CBM_NOT_FOUND;
    if (wsrc && wdst) {
        ret = MoveFileExW(wsrc, wdst, MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH)
                  ? 0
                  : CBM_NOT_FOUND;
    }
    free(wsrc);
    free(wdst);
    return ret;
}

/* Remove a SQLite database's -wal/-shm/-journal sidecars. Any code
 * path that installs a FRESH database file at a path where a previous
 * generation lived must call this first: SQLite decides whether to replay a
 * WAL purely from the sidecar's own header/checksums, so a leftover WAL
 * from a crashed session is recovered ON TOP of the freshly installed file
 * at the next open, splicing old-generation pages into it (#897). */
int cbm_remove_db_sidecars(const char *db_path) {
    if (!db_path || !db_path[0]) {
        return CBM_NOT_FOUND;
    }
    enum { SIDECAR_PATH_MAX = 4096 };
    char side[SIDECAR_PATH_MAX];
    /* Validate the longest suffix before unlinking anything. Otherwise a
     * near-limit path can remove -wal/-shm, silently skip a truncated
     * -journal, and report success after partially mutating the generation. */
    if (strlen(db_path) > sizeof(side) - sizeof("-journal")) {
        return CBM_NOT_FOUND;
    }
    int result = 0;
    int n = snprintf(side, sizeof(side), "%s-wal", db_path);
    if (n <= 0 || (size_t)n >= sizeof(side)) {
        return CBM_NOT_FOUND;
    }
    errno = 0;
    int unlink_rc = cbm_unlink(side);
    int unlink_error = errno;
    if (unlink_rc != 0 && unlink_error != ENOENT) {
        result = CBM_NOT_FOUND;
    }
    n = snprintf(side, sizeof(side), "%s-shm", db_path);
    if (n <= 0 || (size_t)n >= sizeof(side)) {
        return CBM_NOT_FOUND;
    }
    errno = 0;
    unlink_rc = cbm_unlink(side);
    unlink_error = errno;
    if (unlink_rc != 0 && unlink_error != ENOENT) {
        result = CBM_NOT_FOUND;
    }
    n = snprintf(side, sizeof(side), "%s-journal", db_path);
    if (n <= 0 || (size_t)n >= sizeof(side)) {
        return CBM_NOT_FOUND;
    }
    errno = 0;
    unlink_rc = cbm_unlink(side);
    unlink_error = errno;
    if (unlink_rc != 0 && unlink_error != ENOENT) {
        result = CBM_NOT_FOUND;
    }
    return result;
}

int cbm_clone_or_copy_file(const char *src, const char *dst) {
    if (!src || !dst) {
        return CBM_NOT_FOUND;
    }
    FILE *in = cbm_fopen(src, "rb");
    if (!in) {
        return CBM_NOT_FOUND;
    }
    FILE *out = cbm_fopen(dst, "wb");
    if (!out) {
        (void)fclose(in);
        return CBM_NOT_FOUND;
    }
    char buf[CBM_SZ_64K];
    size_t n;
    int rc = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            rc = CBM_NOT_FOUND;
            break;
        }
    }
    if (ferror(in)) {
        rc = CBM_NOT_FOUND;
    }
    (void)fclose(in);
    if (fclose(out) != 0) {
        rc = CBM_NOT_FOUND;
    }
    if (rc != 0) {
        (void)cbm_unlink(dst);
    }
    return rc;
}
