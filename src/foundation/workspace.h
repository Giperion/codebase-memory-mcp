#ifndef CBM_FOUNDATION_WORKSPACE_H
#define CBM_FOUNDATION_WORKSPACE_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Workspace boundary policy — classify a directory as an indexing root.
 *
 * Rejects roots that are too broad or too sensitive to be indexed as a unit: a
 * volume root, the home directory, credential and system directories.
 *
 * Every function takes an ALREADY-CANONICALIZED absolute path: classifying
 * before link resolution would let a deep link to a refused directory through.
 *
 * home_dir and cache_dir are passed in rather than read from the environment so
 * the policy is a pure function and can be tested without touching the host.
 * Either may be NULL, which disables the checks that depend on it.
 */

typedef enum {
    CBM_WS_ALLOW = 0,
    /* A drive root or a UNC share root. */
    CBM_WS_DENY_ABSOLUTE,
    /* The home directory itself, or a credential/system directory. */
    CBM_WS_DENY_SENSITIVE,
} cbm_ws_verdict_t;

/* Classify canonical_path as a candidate indexing root. */
cbm_ws_verdict_t cbm_workspace_classify_root(const char *canonical_path, const char *home_dir,
                                             const char *cache_dir);

/* Stable, human-facing reason for a verdict. Never NULL. */
const char *cbm_workspace_verdict_reason(cbm_ws_verdict_t verdict);

/* Number of path components below the volume root, ignoring repeated and
 * trailing separators. "C:/" is 0, "C:/repos" is 1, "//srv/share" is 0 (the
 * share root itself). Exposed for tests. */
int cbm_workspace_path_depth(const char *canonical_path);

/* Canonical containment check: is abs_path at or below root_path, after symlink
 * and junction resolution? Defined in src/mcp/mcp.c. */
bool cbm_path_within_root(const char *root_path, const char *abs_path);

/* The whole decision, used by every entry point that accepts a repo path.
 * canonical_path must already be canonicalized. configured_root is the
 * CBM_ALLOWED_ROOT / session policy, or NULL. On refusal, err receives the
 * reason. */
bool cbm_workspace_root_allowed(const char *canonical_path, const char *home_dir,
                                const char *cache_dir, const char *configured_root, char *err,
                                size_t err_sz);

/* The home and cache directories the policy should be evaluated against. Shared
 * so two callers cannot derive them differently and reach different verdicts for
 * the same path. Either may return NULL. */
const char *cbm_workspace_home_dir(void);
const char *cbm_workspace_cache_dir(void);

#endif /* CBM_FOUNDATION_WORKSPACE_H */
