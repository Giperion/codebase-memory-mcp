/*
 * test_git_context.c — what the product learns from git about a folder: root,
 * canonical root of worktrees and subfolders, branch, worktree status.
 *
 * Needs git on PATH. The fixtures live in the runner's private TEMP folder, which
 * the runner deletes.
 */
#include "test_framework.h"
#include "test_helpers.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/git_env.h"
#include "git/git_context.h"

/* Runs `git -C dir <args>`. The first output line goes to out (may be NULL).
 * Returns git's exit code. */
static int git_line(const char *dir, const char *args, char *out, size_t out_size) {
    char cmd[2048];
    char drain[512];
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" %s 2>NUL", dir, args);
    FILE *fp = cbm_popen(cmd, "r");
    if (!fp) {
        return -1;
    }
    if (out) {
        out[0] = '\0';
        if (fgets(out, (int)out_size, fp)) {
            out[strcspn(out, "\r\n")] = '\0';
        }
    }
    while (fgets(drain, sizeof(drain), fp)) {
    }
    return cbm_pclose(fp);
}

static int git_run(const char *dir, const char *args) {
    return git_line(dir, args, NULL, 0);
}

/* A repository with one commit at <new temp folder>/<name>. */
static bool make_repo(const char *base, const char *name, char *out, size_t out_size) {
    snprintf(out, out_size, "%s/%s", base, name);
    return th_mkdir_p(out) == 0 && git_run(out, "init -q") == 0 &&
           git_run(out, "config user.email test@example.com") == 0 &&
           git_run(out, "config user.name Test") == 0 &&
           th_write_file(TH_PATH(out, "tracked.txt"), "v1") == 0 && git_run(out, "add -A") == 0 &&
           git_run(out, "commit -qm init") == 0;
}

static bool make_base(char *base, size_t size) {
    char *tmp = th_mktempdir("gitctx");
    snprintf(base, size, "%s", tmp ? tmp : "");
    return tmp != NULL;
}

/* The same path, whatever its slashes and letter case. */
static bool same_path(const char *a, const char *b) {
    char x[MAX_PATH];
    char y[MAX_PATH];
    return a && b && GetFullPathNameA(a, sizeof(x), x, NULL) &&
           GetFullPathNameA(b, sizeof(y), y, NULL) && _stricmp(x, y) == 0;
}

/* The canonical root of path is root, spelled without ".." and a last slash. */
static bool canonical_root_is(const char *path, const char *root) {
    cbm_git_context_t ctx = {0};
    int rc = cbm_git_context_resolve(path, &ctx);
    const char *got = ctx.canonical_root ? ctx.canonical_root : "";
    bool ok = rc == 0 && ctx.is_git && same_path(got, root) && !strstr(got, "..") &&
              got[strlen(got) - 1] != '/' && got[strlen(got) - 1] != '\\';
    if (!ok) {
        printf("\n  canonical root of %s: '%s', expected %s\n", path, got, root);
    }
    cbm_git_context_free(&ctx);
    return ok;
}

/* The narrow stat() reads UTF-8 paths in the ANSI code page, so an existing folder
 * with such a name looked absent (#1240). */
TEST(git_root_exists_non_ascii_directory) {
    char *tmp = th_mktempdir("gitctx_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
    ASSERT_NOT_NULL(tmp);
    cbm_git_context_t ctx = {0};
    int rc = cbm_git_context_resolve(tmp, &ctx);
    bool root_exists = ctx.root_exists;
    bool is_git = ctx.is_git;
    cbm_git_context_free(&ctx);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(root_exists);
    ASSERT_FALSE(is_git);
    PASS();
}

/* #659: git prints --git-common-dir relative to the -C folder, not to the root. */
TEST(git_canonical_root_of_root_subdir_and_worktree) {
    char base[256];
    char repo[512];
    char path[600];
    char args[900];
    ASSERT_TRUE(make_base(base, sizeof(base)));
    ASSERT_TRUE(make_repo(base, "main", repo, sizeof(repo)));
    ASSERT_TRUE(canonical_root_is(repo, repo));

    snprintf(path, sizeof(path), "%s/scripts/deep", repo);
    ASSERT_EQ(th_mkdir_p(path), 0);
    ASSERT_TRUE(canonical_root_is(path, repo));

    snprintf(path, sizeof(path), "%s/linked", base);
    snprintf(args, sizeof(args), "worktree add -q -b wt \"%s\"", path);
    ASSERT_EQ(git_run(repo, args), 0);
    ASSERT_TRUE(canonical_root_is(path, repo));
    PASS();
}

/* Behind the ignore_worktrees setting: true for a linked worktree and the folders in
 * it, false for a main checkout, a plain folder and a submodule, whose .git is a file
 * as well. */
TEST(git_linked_worktree_is_told_from_repo_submodule_and_plain) {
    char base[256];
    char repo[512];
    char other[512];
    char path[600];
    char args[1800];
    ASSERT_TRUE(make_base(base, sizeof(base)));
    ASSERT_TRUE(make_repo(base, "main", repo, sizeof(repo)));
    ASSERT_TRUE(make_repo(base, "other", other, sizeof(other)));

    snprintf(path, sizeof(path), "%s/linked", base);
    snprintf(args, sizeof(args), "worktree add -q -b wt \"%s\"", path);
    ASSERT_EQ(git_run(repo, args), 0);
    ASSERT_TRUE(cbm_git_is_linked_worktree(path));
    snprintf(path, sizeof(path), "%s/linked/nested/deeper", base);
    ASSERT_EQ(th_mkdir_p(path), 0);
    ASSERT_TRUE(cbm_git_is_linked_worktree(path));

    ASSERT_FALSE(cbm_git_is_linked_worktree(repo));
    snprintf(path, sizeof(path), "%s/src", repo);
    ASSERT_EQ(th_mkdir_p(path), 0);
    ASSERT_FALSE(cbm_git_is_linked_worktree(path));

    snprintf(path, sizeof(path), "%s/plain", base);
    ASSERT_EQ(th_mkdir_p(path), 0);
    ASSERT_FALSE(cbm_git_is_linked_worktree(path));

    /* A submodule as `git submodule add` leaves it: .git is a file that names a folder
     * in the superproject's .git/modules. That command itself is a shell script, and
     * the shell of Git for Windows sometimes hangs in fork(). */
    ASSERT_EQ(th_mkdir_p(TH_PATH(repo, ".git/modules")), 0);
    snprintf(args, sizeof(args),
             "clone -q --separate-git-dir \"%s/.git/modules/subm\" \"%s\" \"%s/subm\"", repo,
             other, repo);
    ASSERT_EQ(git_run(repo, args), 0);
    snprintf(path, sizeof(path), "%s/subm/.git", repo);
    FILE *link = cbm_fopen(path, "rb");
    ASSERT_NOT_NULL(link);
    char gitdir[8] = {0};
    (void)fread(gitdir, 1, sizeof(gitdir) - 1, link);
    fclose(link);
    ASSERT_STR_EQ(gitdir, "gitdir:");
    snprintf(path, sizeof(path), "%s/subm", repo);
    ASSERT_FALSE(cbm_git_is_linked_worktree(path));
    snprintf(path, sizeof(path), "%s/subm/nested", repo);
    ASSERT_EQ(th_mkdir_p(path), 0);
    ASSERT_FALSE(cbm_git_is_linked_worktree(path));
    PASS();
}

/* The short branch query against the full context; want NULL = not a repository. */
static bool branch_is(const char *path, const char *want) {
    cbm_git_context_t ctx = {0};
    (void)cbm_git_context_resolve(path, &ctx);
    bool is_git = false;
    char branch[CBM_GIT_BRANCH_MAX];
    (void)cbm_git_branch_resolve(path, &is_git, branch, sizeof(branch));
    bool ok = is_git == ctx.is_git && is_git == (want != NULL) &&
              (want ? ctx.branch && strcmp(branch, want) == 0 && strcmp(ctx.branch, want) == 0
                    : branch[0] == '\0');
    if (!ok) {
        printf("\n  branch of %s: '%s' and '%s'\n", path, branch, ctx.branch ? ctx.branch : "");
    }
    cbm_git_context_free(&ctx);
    return ok;
}

TEST(git_branch_resolve_matches_full_context) {
    char base[256];
    char repo[512];
    char sub[600];
    ASSERT_TRUE(make_base(base, sizeof(base)));
    ASSERT_TRUE(branch_is(base, NULL));
    ASSERT_TRUE(branch_is(TH_PATH(base, "missing"), NULL));
    ASSERT_TRUE(make_repo(base, "main", repo, sizeof(repo)));
    snprintf(sub, sizeof(sub), "%s/sub", repo);
    ASSERT_EQ(th_mkdir_p(sub), 0);
    ASSERT_EQ(git_run(repo, "checkout -q -b feat/x"), 0);
    ASSERT_TRUE(branch_is(repo, "feat/x"));
    ASSERT_TRUE(branch_is(sub, "feat/x"));
    ASSERT_EQ(git_run(repo, "checkout -q --detach"), 0);
    ASSERT_TRUE(branch_is(repo, "DETACHED"));
    PASS();
}

/* #2003: a process started from a git hook inherits GIT_DIR and its relatives, which
 * override `git -C`. Everything asked about one folder must not be answered from the
 * repository they name. */
TEST(git_ignores_inherited_repository_environment) {
    char base[256];
    char decoy[512];
    char repo[512];
    char plain[512];
    char path[600];
    char head[128];
    ASSERT_TRUE(make_base(base, sizeof(base)));
    ASSERT_TRUE(make_repo(base, "decoy", decoy, sizeof(decoy)));
    ASSERT_TRUE(make_repo(base, "repo", repo, sizeof(repo)));
    snprintf(plain, sizeof(plain), "%s/plain", base);
    ASSERT_EQ(th_mkdir_p(plain), 0);
    ASSERT_EQ(git_run(decoy, "checkout -q -b decoy-branch"), 0);
    ASSERT_EQ(git_run(repo, "checkout -q -b repo-branch"), 0);
    ASSERT_EQ(git_run(repo, "commit -q --allow-empty -m second"), 0);
    ASSERT_EQ(git_line(repo, "rev-parse HEAD", head, sizeof(head)), 0);
    /* Only the decoy has changes. */
    ASSERT_EQ(th_write_file(TH_PATH(decoy, "tracked.txt"), "dirty"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(decoy, "untracked.txt"), "new"), 0);

    /* The runner has cleared these variables, so clearing them again restores them. */
    snprintf(path, sizeof(path), "%s/.git", decoy);
    cbm_setenv("GIT_DIR", path, 1);
    cbm_setenv("GIT_COMMON_DIR", path, 1);
    cbm_setenv("GIT_WORK_TREE", decoy, 1);
    snprintf(path, sizeof(path), "%s/.git/index", decoy);
    cbm_setenv("GIT_INDEX_FILE", path, 1);
    snprintf(path, sizeof(path), "%s/.git/objects", decoy);
    cbm_setenv("GIT_OBJECT_DIRECTORY", path, 1);

    cbm_git_context_t plain_ctx = {0};
    cbm_git_context_t ctx = {0};
    cbm_worktree_status_t status = {0};
    int plain_rc = cbm_git_context_resolve(plain, &plain_ctx);
    int rc = cbm_git_context_resolve(repo, &ctx);
    int status_rc = cbm_git_worktree_status(repo, 4, &status);
    th_clear_git_repo_env();

    ASSERT_EQ(plain_rc, 0);
    ASSERT_FALSE(plain_ctx.is_git);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(ctx.is_git);
    ASSERT_STR_EQ(ctx.head_sha, head);
    ASSERT_STR_EQ(ctx.branch, "repo-branch");
    ASSERT_EQ(status_rc, 0);
    ASSERT_TRUE(status.available);
    ASSERT_EQ(status.tracked_count, 0);
    ASSERT_EQ(status.untracked_count, 0);
    cbm_git_context_free(&plain_ctx);
    cbm_git_context_free(&ctx);
    cbm_git_worktree_status_free(&status);
    PASS();
}

/* ── Worktree status ───────────────────────────────────────────── */

TEST(git_status_counts_and_samples) {
    char base[256];
    char repo[512];
    cbm_worktree_status_t st = {0};
    ASSERT_TRUE(make_base(base, sizeof(base)));
    ASSERT_TRUE(make_repo(base, "main", repo, sizeof(repo)));

    ASSERT_EQ(cbm_git_worktree_status(repo, 8, &st), 0);
    ASSERT_TRUE(st.available);
    ASSERT_EQ(st.tracked_count, 0);
    ASSERT_EQ(st.untracked_count, 0);
    ASSERT_EQ(st.tracked_sample_count, 0);
    ASSERT_EQ(st.untracked_sample_count, 0);
    ASSERT_FALSE(st.tracked_truncated);
    ASSERT_FALSE(st.untracked_truncated);
    cbm_git_worktree_status_free(&st);

    ASSERT_EQ(th_write_file(TH_PATH(repo, "tracked.txt"), "v2"), 0);
    ASSERT_EQ(cbm_git_worktree_status(repo, 8, &st), 0);
    ASSERT_TRUE(st.available);
    ASSERT_EQ(st.tracked_count, 1);
    ASSERT_EQ(st.untracked_count, 0);
    ASSERT_EQ(st.tracked_sample_count, 1);
    ASSERT_STR_EQ(st.tracked_paths[0], "tracked.txt");
    cbm_git_worktree_status_free(&st);

    ASSERT_EQ(th_write_file(TH_PATH(repo, "untracked.txt"), "n"), 0);
    ASSERT_EQ(cbm_git_worktree_status(repo, 8, &st), 0);
    ASSERT_TRUE(st.available);
    ASSERT_EQ(st.tracked_count, 1);
    ASSERT_EQ(st.untracked_count, 1);
    ASSERT_STR_EQ(st.tracked_paths[0], "tracked.txt");
    ASSERT_STR_EQ(st.untracked_paths[0], "untracked.txt");
    cbm_git_worktree_status_free(&st);
    PASS();
}

TEST(git_status_rename_counts_once) {
    char base[256];
    char repo[512];
    cbm_worktree_status_t st = {0};
    ASSERT_TRUE(make_base(base, sizeof(base)));
    ASSERT_TRUE(make_repo(base, "main", repo, sizeof(repo)));
    ASSERT_EQ(git_run(repo, "mv tracked.txt new.txt"), 0);
    ASSERT_EQ(cbm_git_worktree_status(repo, 8, &st), 0);
    ASSERT_TRUE(st.available);
    ASSERT_EQ(st.tracked_count, 1);
    ASSERT_EQ(st.tracked_sample_count, 1);
    ASSERT_STR_EQ(st.tracked_paths[0], "new.txt"); /* the NEW path */
    ASSERT_EQ(st.untracked_count, 0);
    cbm_git_worktree_status_free(&st);
    PASS();
}

TEST(git_status_counts_all_and_keeps_bounded_samples) {
    enum { FILES = 5, SAMPLES = 2 };
    char base[256];
    char repo[512];
    char path[600];
    cbm_worktree_status_t st = {0};
    ASSERT_TRUE(make_base(base, sizeof(base)));
    ASSERT_TRUE(make_repo(base, "main", repo, sizeof(repo)));
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof(path), "%s/u%d.txt", repo, i);
        ASSERT_EQ(th_write_file(path, "u"), 0);
    }
    ASSERT_EQ(cbm_git_worktree_status(repo, SAMPLES, &st), 0);
    ASSERT_TRUE(st.available);
    ASSERT_EQ(st.untracked_count, FILES);
    ASSERT_EQ(st.untracked_sample_count, SAMPLES);
    ASSERT_TRUE(st.untracked_truncated);
    ASSERT_EQ(st.tracked_count, 0);
    ASSERT_FALSE(st.tracked_truncated);
    cbm_git_worktree_status_free(&st);
    PASS();
}

/* Not a repository: "unavailable", never a clean tree. */
TEST(git_status_unavailable_outside_a_repository) {
    char base[256];
    cbm_worktree_status_t st = {0};
    ASSERT_TRUE(make_base(base, sizeof(base)));
    ASSERT_EQ(cbm_git_worktree_status(base, 8, &st), 0);
    ASSERT_FALSE(st.available);
    ASSERT_EQ(st.tracked_count, 0);
    ASSERT_EQ(st.untracked_count, 0);
    ASSERT_EQ(st.tracked_sample_count, 0);
    ASSERT_EQ(st.untracked_sample_count, 0);
    cbm_git_worktree_status_free(&st);
    PASS();
}

SUITE(git_context) {
    RUN_TEST(git_root_exists_non_ascii_directory);
    RUN_TEST(git_canonical_root_of_root_subdir_and_worktree);
    RUN_TEST(git_linked_worktree_is_told_from_repo_submodule_and_plain);
    RUN_TEST(git_branch_resolve_matches_full_context);
    RUN_TEST(git_ignores_inherited_repository_environment);
    RUN_TEST(git_status_counts_and_samples);
    RUN_TEST(git_status_rename_counts_once);
    RUN_TEST(git_status_counts_all_and_keeps_bounded_samples);
    RUN_TEST(git_status_unavailable_outside_a_repository);
}
