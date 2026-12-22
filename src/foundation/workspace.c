/*
 * workspace.c — workspace boundary policy. See workspace.h for the contract.
 */
#include "foundation/workspace.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/platform.h"

#include <stdio.h>
#include <string.h>

static bool ws_is_sep(char c) {
    return c == '/' || c == '\\';
}

/* Length of the volume prefix: "C:/" for a drive, "//srv/share"
 * for a UNC share. Returns 0 when the path is not absolute. */
static size_t ws_volume_prefix_len(const char *path) {
    if (!path || !path[0]) {
        return 0;
    }
    /* UNC: two separators, a host, then a share. */
    if (ws_is_sep(path[0]) && ws_is_sep(path[1])) {
        size_t i = 2;
        while (path[i] && !ws_is_sep(path[i])) { /* host */
            i++;
        }
        while (ws_is_sep(path[i])) {
            i++;
        }
        while (path[i] && !ws_is_sep(path[i])) { /* share */
            i++;
        }
        return i;
    }
    /* Drive-letter root, with or without a trailing separator. */
    if (path[1] == ':' &&
        ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z'))) {
        return ws_is_sep(path[2]) ? 3 : 2;
    }
    return 0;
}

static bool ws_is_drive_path(const char *path) {
    if (!path || !path[0]) {
        return false;
    }
    return path[1] == ':' &&
           ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z'));
}

int cbm_workspace_path_depth(const char *canonical_path) {
    size_t prefix = ws_volume_prefix_len(canonical_path);
    if (prefix == 0) {
        return 0;
    }
    int depth = 0;
    const char *p = canonical_path + prefix;
    while (*p) {
        while (ws_is_sep(*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        depth++;
        while (*p && !ws_is_sep(*p)) {
            p++;
        }
    }
    return depth;
}

/* NTFS is case-insensitive, so ".SSH" must not slip past a case-sensitive compare. */
static bool ws_component_equals(const char *component, size_t len, const char *name) {
    if (strlen(name) != len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char a = component[i];
        char b = name[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

/* Directory and file names that carry credentials. Matched against every
 * component, so both "…/.ssh" and "…/.ssh/sub" are refused. Additive by design:
 * a pull request appending a name here needs no design authority. */
static const char *const WS_CREDENTIAL_NAMES[] = {
    ".ssh",
    ".aws",
    ".gnupg",
    ".gpg",
    ".kube",
    ".docker",
    ".netrc",
    "_netrc",
    ".git-credentials",
    ".azure",
    ".gcloud",
    "Keychains",
    ".password-store",
    ".authinfo",
};

/* Windows system trees, matched only as the FIRST component below the drive.
 * Nothing legitimate is indexed inside them at any depth.
 *
 * "Users" is deliberately NOT here. Every Windows user's files live under
 * C:\Users\<name>, so matching it the way credential names are matched — against
 * every component — refuses every ordinary Windows project path. It is handled
 * below as the tree root only. */
static const char *const WS_WINDOWS_SYSTEM_TREES[] = {
    "Windows",
    "ProgramData",
    "Program Files",
    "Program Files (x86)",
};

/* Roots that are the tree itself rather than something inside it. */
static const char *const WS_WINDOWS_USER_TREE = "Users";

/* Match only the first component below the volume prefix. */
static bool ws_first_component_matches(const char *path, const char *const *names, size_t count) {
    const char *p = path + ws_volume_prefix_len(path);
    while (ws_is_sep(*p)) {
        p++;
    }
    const char *start = p;
    while (*p && !ws_is_sep(*p)) {
        p++;
    }
    size_t len = (size_t)(p - start);
    for (size_t i = 0; i < count; i++) {
        if (ws_component_equals(start, len, names[i])) {
            return true;
        }
    }
    return false;
}

static bool ws_any_component_matches(const char *path, const char *const *names, size_t count) {
    size_t prefix = ws_volume_prefix_len(path);
    const char *p = path + prefix;
    while (*p) {
        while (ws_is_sep(*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *start = p;
        while (*p && !ws_is_sep(*p)) {
            p++;
        }
        size_t len = (size_t)(p - start);
        for (size_t i = 0; i < count; i++) {
            if (ws_component_equals(start, len, names[i])) {
                return true;
            }
        }
    }
    return false;
}

/* The default per-user Windows application prefix. Match from the drive root,
 * by whole segments, so a project merely containing the same sequence (or a
 * sibling such as Programs-src) is not captured. The second segment is the one
 * and only user name; its spelling is deliberately unrestricted. */
static bool ws_is_windows_user_programs_tree(const char *path) {
    if (!ws_is_drive_path(path)) {
        return false;
    }
    static const char *const expected[] = {"Users", NULL, "AppData", "Local", "Programs"};
    const char *p = path + ws_volume_prefix_len(path);
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        while (ws_is_sep(*p)) {
            p++;
        }
        if (!*p) {
            return false;
        }
        const char *start = p;
        while (*p && !ws_is_sep(*p)) {
            p++;
        }
        if (expected[i] && !ws_component_equals(start, (size_t)(p - start), expected[i])) {
            return false;
        }
    }
    return true;
}

/* strncmp that treats "/" and "\" as the same character: a
 * canonical path arrives with backslashes from the resolver and with forward
 * slashes from callers that normalize, and both spell one directory. Stops at
 * the end of either string like strncmp does. */
static bool ws_prefix_equal(const char *a, const char *b, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (a[i] != b[i] && !(ws_is_sep(a[i]) && ws_is_sep(b[i]))) {
            return false;
        }
        if (a[i] == '\0') {
            break;
        }
    }
    return true;
}

/* True when b is a or lives under a. Compares on a separator boundary so
 * "/a/bc" is not treated as living under "/a/b".
 *
 * '/' and '\' are equivalent here, as they are everywhere else in this module
 * (ws_is_sep). */
static bool ws_is_ancestor_or_equal(const char *a, const char *b) {
    if (!a || !b || !a[0] || !b[0]) {
        return false;
    }
    size_t la = strlen(a);
    while (la > 1 && ws_is_sep(a[la - 1])) {
        la--;
    }
    if (!ws_prefix_equal(a, b, la)) {
        return false;
    }
    return b[la] == '\0' || ws_is_sep(b[la]);
}

static bool ws_paths_equal(const char *a, const char *b) {
    return ws_is_ancestor_or_equal(a, b) && ws_is_ancestor_or_equal(b, a);
}

cbm_ws_verdict_t cbm_workspace_classify_root(const char *canonical_path, const char *home_dir,
                                             const char *cache_dir) {
    if (!canonical_path || !canonical_path[0] || ws_volume_prefix_len(canonical_path) == 0) {
        /* A relative or empty path is not a usable root; refuse it the same way
         * as a volume root rather than letting it fall through as allowed. */
        return CBM_WS_DENY_ABSOLUTE;
    }

    bool drive_path = ws_is_drive_path(canonical_path);
    int depth = cbm_workspace_path_depth(canonical_path);

    /* A drive or share root. Below it the first component is already user space
     * ("D:/repos", "//srv/share/proj"). */
    if (depth == 0) {
        return CBM_WS_DENY_ABSOLUTE;
    }

    if (home_dir && home_dir[0] && ws_paths_equal(canonical_path, home_dir)) {
        return CBM_WS_DENY_SENSITIVE;
    }

    /* A root that contains the cache directory is allowed: the walk skips the
     * cache itself. */
    (void)cache_dir;

    if (ws_any_component_matches(canonical_path, WS_CREDENTIAL_NAMES,
                                 sizeof(WS_CREDENTIAL_NAMES) / sizeof(WS_CREDENTIAL_NAMES[0]))) {
        return CBM_WS_DENY_SENSITIVE;
    }

    if (drive_path && ws_first_component_matches(canonical_path, WS_WINDOWS_SYSTEM_TREES,
                                                 sizeof(WS_WINDOWS_SYSTEM_TREES) /
                                                     sizeof(WS_WINDOWS_SYSTEM_TREES[0]))) {
        return CBM_WS_DENY_SENSITIVE;
    }

    if (ws_is_windows_user_programs_tree(canonical_path)) {
        return CBM_WS_DENY_SENSITIVE;
    }

    /* "C:/Users" is the user tree itself — refuse it as a root, but leave the
     * projects below it alone; that is where Windows users actually work. */
    if (drive_path && depth == 1 &&
        ws_first_component_matches(canonical_path, &WS_WINDOWS_USER_TREE, 1)) {
        return CBM_WS_DENY_SENSITIVE;
    }

    return CBM_WS_ALLOW;
}

const char *cbm_workspace_verdict_reason(cbm_ws_verdict_t verdict) {
    switch (verdict) {
    case CBM_WS_ALLOW:
        return "allowed";
    case CBM_WS_DENY_ABSOLUTE:
        return "path is a volume root; it cannot be indexed";
    case CBM_WS_DENY_SENSITIVE:
        return "path is a home, credential, system, or application-install directory";
    default:
        break;
    }
    return "refused";
}

bool cbm_workspace_root_allowed(const char *canonical_path, const char *home_dir,
                                const char *cache_dir, const char *configured_root, char *err,
                                size_t err_sz) {
    if (err && err_sz) {
        err[0] = '\0';
    }
    if (!canonical_path || !canonical_path[0]) {
        if (err) {
            snprintf(err, err_sz, "no repository path given");
        }
        return false;
    }

    /* A path outside a configured root is best explained as exactly that; the
     * policy above then applies to paths that ARE inside it. */
    if (configured_root && configured_root[0] &&
        !cbm_path_within_root(configured_root, canonical_path)) {
        if (err) {
            snprintf(err, err_sz, "%s is outside the allowed root", canonical_path);
        }
        return false;
    }

    cbm_ws_verdict_t verdict = cbm_workspace_classify_root(canonical_path, home_dir, cache_dir);
    if (verdict == CBM_WS_ALLOW) {
        return true;
    }
    if (err) {
        snprintf(err, err_sz, "%s: %s", canonical_path, cbm_workspace_verdict_reason(verdict));
    }
    return false;
}

/* ── Environment helpers ──────────────────────────────────────────────────── */

/* Callers should not each re-derive these; a caller that resolved the home
 * directory differently would classify the same path differently.
 *
 * The value is the CANONICAL form of $HOME (then %USERPROFILE%), through the
 * same resolver callers apply to the path they classify. The policy compares
 * the two byte for byte, and a home reached through a link differs
 * from its resolved form, so the raw value would never match and the home
 * rule would not fire. A home that cannot be resolved (it does not exist)
 * falls back to the raw value, which is all the comparison could use anyway.
 *
 * Storage is per thread and recomputed on every call, as cbm_resolve_cache_dir
 * does: no lock, a changed environment is seen at once, and the pointer stays
 * valid until the next call on the same thread. */
const char *cbm_workspace_home_dir(void) {
    static CBM_TLS char resolved[CBM_SZ_4K];
    char raw[CBM_SZ_4K];
    const char *home = cbm_safe_getenv("HOME", raw, sizeof(raw), NULL);
    if (!home || !home[0]) {
        home = cbm_safe_getenv("USERPROFILE", raw, sizeof(raw), NULL);
    }
    if (!home || !home[0]) {
        return NULL;
    }
    if (!cbm_canonical_path(home, resolved, sizeof(resolved))) {
        memcpy(resolved, raw, strlen(raw) + 1);
    }
    cbm_normalize_path_sep(resolved);
    return resolved;
}

const char *cbm_workspace_cache_dir(void) {
    return cbm_resolve_cache_dir();
}
