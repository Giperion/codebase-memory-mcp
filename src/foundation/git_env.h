/*
 * git_env.h — the environment cbm hands to its OWN git child processes.
 *
 * Git exports repository-local variables into hooks and some editors export
 * them into their terminals (GIT_DIR, GIT_WORK_TREE, GIT_INDEX_FILE, ...). They
 * take precedence over `git -C <dir>`: a cbm started from such an environment
 * would otherwise resolve every indexed project against the CALLER's repository
 * (a non-git directory reported as is_git=true, history and branch data from
 * the wrong repo). Every git spawn therefore gets a child environment with
 * the variables `git rev-parse --local-env-vars` prints removed. GIT_DIFF_OPTS
 * is also removed so it cannot override explicit unified-context flags.
 * The scrub is per spawn: cbm's own environment is never modified (a change in the
 * parent would race every other thread reading the environment).
 */
#ifndef CBM_GIT_ENV_H
#define CBM_GIT_ENV_H

#include <stdbool.h>
#include <stddef.h>
#include <wchar.h>

/* `git rev-parse --local-env-vars` (git 2.50) — the single source of truth. */
enum { CBM_GIT_REPO_ENV_VAR_COUNT = 15 };
extern const char *const cbm_git_repo_env_vars[CBM_GIT_REPO_ENV_VAR_COUNT];

/* A CREATE_UNICODE_ENVIRONMENT block: the current environment minus the
 * repository-local git variables and GIT_DIFF_OPTS. One allocation; release with
 * cbm_git_child_env_free().
 * NULL on allocation/snapshot failure. */
wchar_t *cbm_git_child_env_block(void);

/* Release a block from cbm_git_child_env_block. NULL is a no-op. */
void cbm_git_child_env_free(void *env);

/* Absolute UTF-8 path of the git.exe found on PATH: CreateProcessW does not search
 * PATH when the application name is given. Only absolute PATH entries count. False
 * when there is none. */
bool cbm_git_find_executable(char *out, size_t out_len);

#endif /* CBM_GIT_ENV_H */
