/*
 * compat_fs.h — Directory iteration, popen, and file operations over UTF-8 paths.
 */
#ifndef CBM_COMPAT_FS_H
#define CBM_COMPAT_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ── Directory iteration ──────────────────────────────────────── */

/* Max filename length in UTF-8 bytes. */
#define CBM_DIRENT_NAME_MAX 1024

typedef struct cbm_dir cbm_dir_t;

typedef struct {
    char name[CBM_DIRENT_NAME_MAX];
    bool is_dir;
} cbm_dirent_t;

/* Locale-independent metadata for a UTF-8 path. Symlinks/reparse points are
 * reported rather than followed so semantic-input walkers cannot leave the
 * repository through an alias. mtime_ns is Unix-epoch nanoseconds. */
typedef struct {
    bool is_regular;
    bool is_directory;
    bool is_symlink;
    int64_t size;
    int64_t mtime_ns;
} cbm_path_info_t;

enum {
    CBM_PATH_INFO_OK = 0,
    CBM_PATH_INFO_UNAVAILABLE = -1,
    CBM_PATH_INFO_ABSENT = -2,
};

/* Distinguishes a proven absent path from permission, encoding, and transient
 * inspection failures. Existing callers that only test zero/nonzero retain
 * their behavior. */
int cbm_path_info_utf8(const char *path, cbm_path_info_t *out);

/* Open a directory for iteration. Returns NULL on error. */
cbm_dir_t *cbm_opendir(const char *path);

/* Read next entry. Returns NULL when done. The returned pointer is
 * valid until the next cbm_readdir call on the same handle. */
cbm_dirent_t *cbm_readdir(cbm_dir_t *d);

/* Close directory handle. */
void cbm_closedir(cbm_dir_t *d);

/* ── popen/pclose ────────────────────────────────────── */

FILE *cbm_popen(const char *cmd, const char *mode);

/* Read-mode cbm_popen for a `git ...` command line: the child environment
 * omits git's repository-local variables (foundation/git_env.h), so an
 * inherited GIT_DIR/GIT_WORK_TREE/... can never override `git -C <repo>`.
 * The caller's own environment is untouched. Close with cbm_pclose. */
FILE *cbm_popen_git(const char *cmd);

int cbm_pclose(FILE *f);

/* ── File operations ──────────────────────────────────────────── */

/* Create directory (and parents). mode is ignored. Returns true on success. */
bool cbm_mkdir_p(const char *path, int mode);

/* Delete a file. Returns 0 on success. */
int cbm_unlink(const char *path);
/* Remove <db_path>-wal/-shm/-journal. MUST be called by any path installing a fresh
 * DB file where a previous generation lived — a leftover WAL is otherwise
 * replayed on top of the new file at the next open (#897). Returns 0 when
 * every artifact is absent, -1 when cleanup could not be safely completed. */
int cbm_remove_db_sidecars(const char *db_path);
/* rename() that replaces an existing destination (write-through MoveFileExW). */
int cbm_rename_replace(const char *src, const char *dst);

/* Copy src to dst (dst truncated/created). Returns 0 on success. */
int cbm_clone_or_copy_file(const char *src, const char *dst);
/* Move a regular file only when dst does not exist. Never overwrites dst.
 * Used for collision-safe evidence quarantine beside a database. */
int cbm_rename_noreplace(const char *src, const char *dst);
/* Canonicalize an EXISTING path and resolve links/junctions (wide
 * GetFinalPathNameByHandleW). Locale-independent — never routes UTF-8
 * through the ANSI CRT (#973). out must be >= 4096 bytes. Returns 1 on
 * success, 0 otherwise. */
int cbm_canonical_path(const char *path, char *out, size_t out_sz);

/* Delete an empty directory. Returns 0 on success. */
int cbm_rmdir(const char *path);

/* Exclusive lock file. Opens `path` and takes an exclusive lock the KERNEL
 * releases on any process death -- _wsopen with _SH_DENYRW (deny every other
 * open) and _O_NOINHERIT -- so ownership never outlives its holder and is
 * never inherited by a spawned child. `create` false never creates the file.
 * Returns the descriptor, or -1 with errno: EACCES (sharing violation) when
 * another holder is live, ENOENT when absent, otherwise the open error. */
int cbm_lockfile_open(const char *path, bool create);
void cbm_lockfile_close(int fd);

/* Open a file by UTF-8 path.
 * Converts to wide-char and calls _wfopen so paths with non-ASCII characters
 * (accents, CJK, etc.) are handled correctly. mode must be an ASCII string. */
FILE *cbm_fopen(const char *path, const char *mode);

#endif /* CBM_COMPAT_FS_H */
