/*
 * test_git_context.c — Tests for cbm_git_context_resolve(), focusing on
 * the canonical_root derivation for git worktrees and subdirectory projects.
 *
 * Issue #659: canonical_root was computed incorrectly for linked worktrees
 * and projects indexed from a subdirectory of the repository root.
 * git rev-parse --git-common-dir outputs a path relative to the -C directory
 * (input_path), not to worktree_root. Joining it with worktree_root and then
 * string-stripping "/.git" left unresolved ".." components in the result.
 *
 * The canonical_root tests shell out to `git`, so they SKIP_PLATFORM on
 * Windows (the CI shell there cannot init a repo via system()). The root-path
 * existence test runs on every platform. The bounded worktree-status tests
 * below shell out through cbm_popen_git instead, so they run on every platform
 * that has git on PATH.
 *
 * Reproduce-first guard: canonical_root_subdir is the genuine RED-without-the-fix
 * guard — a repo indexed from a subdirectory yields a relative --git-common-dir
 * ("../.git"), so the unfixed code returns an un-normalized "<root>/subdir/.."
 * (verified FAIL on the unfixed derive_canonical_root; GREEN with the realpath
 * normalization). canonical_root_linked_worktree is a SUPPORTING INVARIANT, not
 * the #659 reproducer: on git that emits an *absolute* --git-common-dir for a
 * linked worktree (e.g. 2.48.x) the bug does not manifest there, so that test
 * passes with or without the fix. It still enforces the worktree->main-root
 * invariant and would catch the bug on git builds that emit a relative
 * worktree common-dir. canonical_root_repo_root is a baseline (no `..` to
 * normalize), not a guard.
 */
#include "test_framework.h"
#include "test_helpers.h"
#include "git/git_context.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/git_env.h"
#include "pipeline/pipeline_internal.h"
#include "yyjson/yyjson.h"

#include <stddef.h>
#include <stdlib.h>

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <sys/utime.h>
#else
#include <utime.h>
#endif

#ifndef _WIN32
#include <limits.h>
#endif

/* The Windows narrow stat() API interprets UTF-8 paths through the active ANSI
 * code page. That made an existing Unicode repository root appear absent and
 * stopped Git discovery before git was invoked (#1240). */
TEST(root_exists_non_ascii_directory) {
    /* UTF-8 for "Japanese language", written as bytes to keep the source ASCII. */
    char *tmp = th_mktempdir("cbm_gitctx_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
    if (!tmp)
        FAIL("th_mktempdir returned NULL for non-ASCII path");

    cbm_git_context_t ctx = {0};
    int rc = cbm_git_context_resolve(tmp, &ctx);
    bool root_exists = ctx.root_exists;
    cbm_git_context_free(&ctx);
    th_rmtree(tmp);

    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(root_exists);
    PASS();
}

TEST(git_project_root_requires_usable_local_anchor) {
    char *root = th_mktempdir("cbm_gitroot_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
    if (!root)
        FAIL("th_mktempdir returned NULL for non-ASCII path");

    ASSERT_FALSE(cbm_git_is_project_root(root));
    ASSERT_EQ(th_mkdir_p(TH_PATH(root, "main/.git")), 0);
    ASSERT_FALSE(cbm_git_is_project_root(TH_PATH(root, "main")));
    ASSERT_EQ(th_write_file(TH_PATH(root, "main/.git/HEAD"), "ref: refs/heads/main\n"), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(root, "main/.git/objects")), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(root, "main/.git/refs")), 0);
    ASSERT_TRUE(cbm_git_is_project_root(TH_PATH(root, "main")));
    ASSERT_EQ(th_mkdir_p(TH_PATH(root, "main/src")), 0);
    ASSERT_FALSE(cbm_git_is_project_root(TH_PATH(root, "main/src")));
    ASSERT_FALSE(cbm_git_is_project_root(root));

    ASSERT_EQ(th_write_file(TH_PATH(root, "main/.git/modules/sub/HEAD"), "ref: refs/heads/main\n"),
              0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(root, "main/.git/modules/sub/refs")), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(root, "main/.git/modules/sub/objects")), 0);
    ASSERT_EQ(th_write_file(TH_PATH(root, "main/sub/.git"), "gitdir: ../.git/modules/sub\r\n"), 0);
    ASSERT_TRUE(cbm_git_is_project_root(TH_PATH(root, "main/sub")));

    ASSERT_EQ(th_write_file(TH_PATH(root, "main/.git/worktrees/linked/HEAD"),
                            "0123456789abcdef0123456789abcdef01234567\n"),
              0);
    ASSERT_EQ(th_write_file(TH_PATH(root, "main/.git/worktrees/linked/commondir"), "../..\n"), 0);
    ASSERT_EQ(
        th_write_file(TH_PATH(root, "linked/.git"), "gitdir: ../main/.git/worktrees/linked\n"), 0);
    ASSERT_TRUE(cbm_git_is_project_root(TH_PATH(root, "linked")));

    ASSERT_EQ(th_write_file(TH_PATH(root, "broken/.git"), "gitdir: ../missing\n"), 0);
    ASSERT_FALSE(cbm_git_is_project_root(TH_PATH(root, "broken")));
    ASSERT_EQ(th_write_file(TH_PATH(root, "broken/.git"), "not a gitfile\ngitdir: ../main/.git\n"),
              0);
    ASSERT_FALSE(cbm_git_is_project_root(TH_PATH(root, "broken")));
#ifndef _WIN32
    ASSERT_EQ(th_mkdir_p(TH_PATH(root, "anchor_link")), 0);
    ASSERT_EQ(symlink("../main/.git", TH_PATH(root, "anchor_link/.git")), 0);
    ASSERT_FALSE(cbm_git_is_project_root(TH_PATH(root, "anchor_link")));
#endif

    th_rmtree(root);
    PASS();
}

typedef struct {
    const char *relative;
    const char *absolute;
    unsigned count;
    bool saw_relative;
    bool saw_absolute;
    bool stop;
} worktree_visit_test_t;

static bool record_linked_worktree(const char *root, void *ctx) {
    worktree_visit_test_t *observed = ctx;
    observed->count++;
    observed->saw_relative |= strcmp(root, observed->relative) == 0;
    observed->saw_absolute |= strcmp(root, observed->absolute) == 0;
    return !observed->stop;
}

TEST(git_linked_worktree_registry) {
    char *base = th_mktempdir("cbm_wt_registry");
    ASSERT_NOT_NULL(base);
    ASSERT_EQ(th_write_file(TH_PATH(base, "main/.git/HEAD"), "ref: refs/heads/main\n"), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "main/.git/objects")), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "main/.git/refs")), 0);
    char main_root[4096];
    ASSERT_TRUE(cbm_canonical_path(TH_PATH(base, "main"), main_root, sizeof(main_root)));
#ifdef _WIN32
    cbm_normalize_path_sep(main_root);
#endif
    char relative[4096];
    snprintf(relative, sizeof(relative), "%s/checkouts/topic", main_root);
#ifdef _WIN32
    /* This root may be on a different volume and need not exist. */
    const char *absolute = "Z:/moved/locked";
    const char *absolute_gitfile = "z:\\moved\\locked\\.git\r\n";
#else
    const char *absolute = "/lost-volume/moved/locked";
    const char *absolute_gitfile = "/lost-volume/moved/locked/.git\n";
#endif
    worktree_visit_test_t observed = {.relative = relative, .absolute = absolute};
    ASSERT_TRUE(cbm_git_visit_linked_worktrees(main_root, record_linked_worktree, &observed));
    ASSERT_EQ(observed.count, 0);

    ASSERT_EQ(th_write_file(TH_PATH(main_root, ".git/worktrees/topic/commondir"), "../..\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(main_root, ".git/worktrees/topic/gitdir"),
                            "../../../checkouts/./stale/../topic/.git\n"),
              0);
    ASSERT_EQ(th_write_file(TH_PATH(main_root, ".git/worktrees/locked/commondir"), "../..\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(main_root, ".git/worktrees/locked/gitdir"), absolute_gitfile),
              0);
    ASSERT_EQ(th_write_file(TH_PATH(main_root, ".git/worktrees/locked/locked"), "offline\n"), 0);
    ASSERT_TRUE(cbm_git_visit_linked_worktrees(main_root, record_linked_worktree, &observed));
    ASSERT_EQ(observed.count, 2);
    ASSERT_TRUE(observed.saw_relative);
    ASSERT_TRUE(observed.saw_absolute);

    ASSERT_FALSE(cbm_git_linked_worktree_belongs_to(relative, main_root));
    ASSERT_EQ(th_write_file(TH_PATH(relative, ".git"), "gitdir: ../../.git/worktrees/topic\n"), 0);
    ASSERT_TRUE(cbm_git_linked_worktree_belongs_to(relative, main_root));
    ASSERT_EQ(th_write_file(TH_PATH(relative, ".git"), "gitdir: ../../.git/worktrees/locked\n"), 0);
    ASSERT_FALSE(cbm_git_linked_worktree_belongs_to(relative, main_root));

    observed.count = 0;
    observed.stop = true;
    ASSERT_FALSE(cbm_git_visit_linked_worktrees(main_root, record_linked_worktree, &observed));
    ASSERT_EQ(observed.count, 1);

    ASSERT_EQ(th_write_file(TH_PATH(main_root, ".git/worktrees/locked/commondir"), "../../..\n"),
              0);
    observed.count = 0;
    observed.stop = false;
    ASSERT_FALSE(cbm_git_visit_linked_worktrees(main_root, record_linked_worktree, &observed));
    ASSERT_EQ(observed.count, 1);

    ASSERT_EQ(th_write_file(TH_PATH(main_root, ".git/worktrees/topic/gitdir"),
                            "../../../checkouts/topic/HEAD\n"),
              0);
    observed.count = 0;
    ASSERT_FALSE(cbm_git_visit_linked_worktrees(main_root, record_linked_worktree, &observed));
    ASSERT_EQ(observed.count, 0);

    th_cleanup(base);
    PASS();
}

#ifndef _WIN32
TEST(git_linked_worktree_registry_refuses_linked_admin) {
    char *base = th_mktempdir("cbm_wt_linked_registry");
    ASSERT_NOT_NULL(base);
    ASSERT_EQ(th_write_file(TH_PATH(base, "main/.git/HEAD"), "ref: refs/heads/main\n"), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "main/.git/objects")), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "main/.git/refs")), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "other")), 0);
    ASSERT_EQ(symlink("../../other", TH_PATH(base, "main/.git/worktrees")), 0);
    worktree_visit_test_t observed = {.relative = "", .absolute = ""};
    ASSERT_FALSE(
        cbm_git_visit_linked_worktrees(TH_PATH(base, "main"), record_linked_worktree, &observed));
    ASSERT_EQ(observed.count, 0);
    ASSERT_EQ(cbm_unlink(TH_PATH(base, "main/.git/worktrees")), 0);

    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "main/.git/worktrees")), 0);
    ASSERT_EQ(symlink("../../../other", TH_PATH(base, "main/.git/worktrees/link")), 0);
    ASSERT_FALSE(
        cbm_git_visit_linked_worktrees(TH_PATH(base, "main"), record_linked_worktree, &observed));
    ASSERT_EQ(observed.count, 0);
    th_cleanup(base);
    PASS();
}
#endif

/* These helpers shell out to git and are only used by the non-Windows
 * canonical_root test bodies below; guard them here too or they'd be
 * unused-static functions and fail the -Werror build on Windows. */
#ifndef _WIN32
/* Run a git command inside dir, return 0 on success. */
static int git_run(const char *dir, const char *args) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" %s >/dev/null 2>&1", dir, args);
    return system(cmd);
}

/* Create a minimal git repo at dir (init + empty commit so HEAD exists). */
static int make_git_repo(const char *dir) {
    if (th_mkdir_p(dir) != 0)
        return -1;
    if (git_run(dir, "init -q") != 0)
        return -1;
    if (git_run(dir, "config user.email test@example.com") != 0)
        return -1;
    if (git_run(dir, "config user.name Test") != 0)
        return -1;
    /* Create a file so HEAD points to a real commit. */
    char path[1024];
    snprintf(path, sizeof(path), "%s/.keep", dir);
    th_write_file(path, "");
    if (git_run(dir, "add .keep") != 0)
        return -1;
    if (git_run(dir, "commit -q -m init") != 0)
        return -1;
    return 0;
}
#endif /* _WIN32 */

#ifndef _WIN32
/* ── Inherited repository-local git environment (#2003) ────────────
 * A cbm started from a git hook (or an editor that exports GIT_DIR) inherits
 * GIT_DIR/GIT_WORK_TREE/GIT_INDEX_FILE/..., which override `git -C <dir>`.
 * Production must clear them for its own git children (per spawn). These
 * tests set the hook set explicitly (the runner may clear it at startup) and
 * restore the caller's values before asserting, so a failure never leaks the
 * decoy environment into later tests. */

typedef struct {
    char *saved[CBM_GIT_REPO_ENV_VAR_COUNT];
    bool present[CBM_GIT_REPO_ENV_VAR_COUNT];
} git_env_snapshot_t;

static void git_env_hook_enter(git_env_snapshot_t *snap, const char *decoy) {
    for (int i = 0; i < CBM_GIT_REPO_ENV_VAR_COUNT; i++) {
        const char *v = getenv(cbm_git_repo_env_vars[i]);
        snap->present[i] = v != NULL;
        snap->saved[i] = v ? strdup(v) : NULL;
    }
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s/.git", decoy);
    cbm_setenv("GIT_DIR", buf, 1);
    cbm_setenv("GIT_COMMON_DIR", buf, 1);
    cbm_setenv("GIT_WORK_TREE", decoy, 1);
    snprintf(buf, sizeof(buf), "%s/.git/index", decoy);
    cbm_setenv("GIT_INDEX_FILE", buf, 1);
    snprintf(buf, sizeof(buf), "%s/.git/objects", decoy);
    cbm_setenv("GIT_OBJECT_DIRECTORY", buf, 1);
    cbm_setenv("GIT_PREFIX", "", 1);
}

static void git_env_hook_leave(git_env_snapshot_t *snap) {
    for (int i = 0; i < CBM_GIT_REPO_ENV_VAR_COUNT; i++) {
        if (snap->present[i]) {
            cbm_setenv(cbm_git_repo_env_vars[i], snap->saved[i], 1);
        } else {
            cbm_unsetenv(cbm_git_repo_env_vars[i]);
        }
        free(snap->saved[i]);
        snap->saved[i] = NULL;
    }
}

/* First output line of `git -C dir <args>` (run with the test's clean env). */
static void git_read_line(const char *dir, const char *args, char *out, size_t out_sz) {
    char cmd[1024];
    out[0] = '\0';
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" %s 2>/dev/null", dir, args);
    FILE *fp = popen(cmd, "r");
    if (!fp)
        return;
    if (fgets(out, (int)out_sz, fp)) {
        out[strcspn(out, "\r\n")] = '\0';
    }
    pclose(fp);
}

/* root/decoy: a repo on branch decoy-branch with coupled a.go+b.go commits;
 * root/fixture: a repo on branch fixture-branch; root/plain: not a repo. */
static int make_env_isolation_tree(const char *root) {
    char decoy[512], fixture[512], plain[512], path[600];
    snprintf(decoy, sizeof(decoy), "%s/decoy", root);
    snprintf(fixture, sizeof(fixture), "%s/fixture", root);
    snprintf(plain, sizeof(plain), "%s/plain", root);
    if (make_git_repo(decoy) != 0 || make_git_repo(fixture) != 0)
        return -1;
    if (git_run(decoy, "checkout -q -b decoy-branch") != 0)
        return -1;
    if (git_run(fixture, "checkout -q -b fixture-branch") != 0)
        return -1;
    for (int i = 0; i < 3; i++) {
        char content[32];
        snprintf(content, sizeof(content), "package a // %d\n", i);
        snprintf(path, sizeof(path), "%s/a.go", decoy);
        th_write_file(path, content);
        snprintf(path, sizeof(path), "%s/b.go", decoy);
        th_write_file(path, content);
        if (git_run(decoy, "add a.go b.go") != 0)
            return -1;
        if (git_run(decoy, "commit -q -m decoy") != 0)
            return -1;
    }
    return th_mkdir_p(plain);
}

#endif /* _WIN32 */

/* ── canonical_root: normal repo indexed from its root ──────────── */

TEST(canonical_root_repo_root) {
#ifdef _WIN32
    SKIP_PLATFORM("git-based canonical_root test not supported on Windows CI");
#else
    char *tmp = th_mktempdir("cbm_gitctx");
    if (!tmp)
        FAIL("th_mktempdir returned NULL");

    if (make_git_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }

    cbm_git_context_t ctx = {0};
    int rc = cbm_git_context_resolve(tmp, &ctx);
    if (rc != 0 || !ctx.is_git) {
        cbm_git_context_free(&ctx);
        th_rmtree(tmp);
        FAIL("cbm_git_context_resolve failed or not a git repo");
    }

    char expected[4096];
    if (realpath(tmp, expected) == NULL) {
        cbm_git_context_free(&ctx);
        th_rmtree(tmp);
        FAIL("realpath(tmp) failed");
    }

    ASSERT_STR_EQ(ctx.canonical_root, expected);

    cbm_git_context_free(&ctx);
    th_rmtree(tmp);
    PASS();
#endif /* _WIN32 */
}

/* ── canonical_root: indexed from a subdirectory (issue #659) ─────
 * THE reproduce-first guard: from a subdir, --git-common-dir is relative, so the
 * unfixed derive_canonical_root joins it against worktree_root and strips "/.git"
 * textually, leaving canonical_root = "<root>/subdir/.." (or "<root>/..") instead
 * of "<root>". Verified RED on the unfixed code, GREEN with the realpath fix. */

TEST(canonical_root_subdir) {
#ifdef _WIN32
    SKIP_PLATFORM("git-based canonical_root test not supported on Windows CI");
#else
    char *tmp = th_mktempdir("cbm_gitctx");
    if (!tmp)
        FAIL("th_mktempdir returned NULL");

    if (make_git_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }

    /* Create a subdirectory inside the repo. */
    char subdir[1024];
    snprintf(subdir, sizeof(subdir), "%s/scripts", tmp);
    if (th_mkdir_p(subdir) != 0) {
        th_rmtree(tmp);
        FAIL("failed to create subdir");
    }

    cbm_git_context_t ctx = {0};
    int rc = cbm_git_context_resolve(subdir, &ctx);
    if (rc != 0 || !ctx.is_git) {
        cbm_git_context_free(&ctx);
        th_rmtree(tmp);
        FAIL("cbm_git_context_resolve on subdir failed or not a git repo");
    }

    /* canonical_root must equal the repo root, NOT "<repo>/.." or "<subdir>/..". */
    char expected[4096];
    if (realpath(tmp, expected) == NULL) {
        cbm_git_context_free(&ctx);
        th_rmtree(tmp);
        FAIL("realpath(tmp) failed");
    }

    ASSERT_STR_EQ(ctx.canonical_root, expected);

    /* Sanity: canonical_root must not contain ".." or end with a slash. */
    ASSERT(strstr(ctx.canonical_root, "..") == NULL);
    ASSERT(ctx.canonical_root[strlen(ctx.canonical_root) - 1] != '/');

    cbm_git_context_free(&ctx);
    th_rmtree(tmp);
    PASS();
#endif /* _WIN32 */
}

/* ── canonical_root: linked git worktree (supporting invariant) ────
 * NOT the #659 reproducer on modern git: git that emits an *absolute*
 * --git-common-dir for a linked worktree (e.g. 2.48.x) takes the path_is_absolute
 * branch, so the bug does not manifest and this passes with or without the fix.
 * It is kept as an invariant — canonical_root of a linked worktree must equal the
 * MAIN repo root (never the worktree root or its parent) — and would fail on a git
 * build that emits a *relative* worktree common-dir. The genuine RED-without-fix
 * guard for #659 is canonical_root_subdir above. */

TEST(canonical_root_linked_worktree) {
#ifdef _WIN32
    SKIP_PLATFORM("git worktree test not implemented for Windows");
#else
    /* th_mktempdir() returns a static buffer — copy before the second call. */
    char main_tmp[256];
    char *raw = th_mktempdir("cbm_main");
    if (!raw)
        FAIL("th_mktempdir returned NULL");
    strncpy(main_tmp, raw, sizeof(main_tmp) - 1);
    main_tmp[sizeof(main_tmp) - 1] = '\0';

    char wt_tmp[256];
    raw = th_mktempdir("cbm_worktree");
    if (!raw)
        FAIL("th_mktempdir returned NULL");
    strncpy(wt_tmp, raw, sizeof(wt_tmp) - 1);
    wt_tmp[sizeof(wt_tmp) - 1] = '\0';

    /* Remove the worktree dir first — git worktree add creates it. */
    th_rmtree(wt_tmp);

    if (make_git_repo(main_tmp) != 0) {
        th_rmtree(main_tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }

    /* Create a branch for the worktree. */
    if (git_run(main_tmp, "branch wt-branch") != 0) {
        th_rmtree(main_tmp);
        FAIL("failed to create branch for worktree");
    }

    /* Add a linked worktree. */
    char wt_cmd[1024];
    snprintf(wt_cmd, sizeof(wt_cmd), "worktree add \"%s\" wt-branch", wt_tmp);
    if (git_run(main_tmp, wt_cmd) != 0) {
        th_rmtree(wt_tmp);
        th_rmtree(main_tmp);
        SKIP_PLATFORM("git worktree add unavailable (git 2.5+ required)");
    }

    cbm_git_context_t ctx = {0};
    int rc = cbm_git_context_resolve(wt_tmp, &ctx);
    if (rc != 0 || !ctx.is_git) {
        cbm_git_context_free(&ctx);
        git_run(main_tmp, "worktree prune");
        th_rmtree(main_tmp);
        th_rmtree(wt_tmp);
        FAIL("cbm_git_context_resolve on linked worktree failed");
    }

    /* canonical_root must be the MAIN repo root, not the worktree root or its parent. */
    char expected[4096];
    if (realpath(main_tmp, expected) == NULL) {
        cbm_git_context_free(&ctx);
        git_run(main_tmp, "worktree prune");
        th_rmtree(main_tmp);
        th_rmtree(wt_tmp);
        FAIL("realpath(main_tmp) failed");
    }

    ASSERT_STR_EQ(ctx.canonical_root, expected);
    ASSERT(strstr(ctx.canonical_root, "..") == NULL);

    cbm_git_context_free(&ctx);
    git_run(main_tmp, "worktree prune");
    th_rmtree(main_tmp);
    th_rmtree(wt_tmp);
    PASS();
#endif /* _WIN32 */
}

/* ── cbm_git_is_linked_worktree ─────────────────────────────────── */
/* Detection backing the `ignore_worktrees` config gate. The predicate must be
 * TRUE only for a linked worktree (`git worktree add`) — never for the main
 * checkout, a plain directory, or a submodule. The submodule case is the one a
 * naive "is .git a regular file?" check gets wrong: a submodule's .git is also a
 * gitlink file, and it is separated here by the absence of a `commondir` entry
 * in the pointed-at gitdir. */

TEST(is_linked_worktree_true_for_linked_worktree) {
#ifdef _WIN32
    SKIP_PLATFORM("git worktree test not implemented for Windows");
#else
    /* th_mktempdir() returns a static buffer — copy before the second call. */
    char main_tmp[256];
    char *raw = th_mktempdir("cbm_wt_main");
    if (!raw) FAIL("th_mktempdir returned NULL");
    strncpy(main_tmp, raw, sizeof(main_tmp) - 1);
    main_tmp[sizeof(main_tmp) - 1] = '\0';

    char wt_tmp[256];
    raw = th_mktempdir("cbm_wt_linked");
    if (!raw) FAIL("th_mktempdir returned NULL");
    strncpy(wt_tmp, raw, sizeof(wt_tmp) - 1);
    wt_tmp[sizeof(wt_tmp) - 1] = '\0';
    th_rmtree(wt_tmp); /* git worktree add creates it */

    if (make_git_repo(main_tmp) != 0) {
        th_rmtree(main_tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }
    if (git_run(main_tmp, "branch wt-branch") != 0) {
        th_rmtree(main_tmp);
        FAIL("failed to create branch for worktree");
    }
    char wt_cmd[1024];
    snprintf(wt_cmd, sizeof(wt_cmd), "worktree add \"%s\" wt-branch", wt_tmp);
    if (git_run(main_tmp, wt_cmd) != 0) {
        th_rmtree(wt_tmp);
        th_rmtree(main_tmp);
        SKIP_PLATFORM("git worktree add unavailable (git 2.5+ required)");
    }

    bool worktree_detected = cbm_git_is_linked_worktree(wt_tmp);
    /* A subdirectory has no .git of its own. The predicate must still see the
     * linked worktree above it, or ignore_worktrees misses nested sessions. */
    char nested[1024];
    snprintf(nested, sizeof(nested), "%s/nested/deeper", wt_tmp);
    bool nested_ok = th_mkdir_p(nested) == 0;
    bool nested_detected = nested_ok && cbm_git_is_linked_worktree(nested);
    /* The MAIN checkout of the very same repo must NOT be flagged — otherwise
     * enabling ignore_worktrees would stop indexing ordinary repositories. */
    bool main_detected = cbm_git_is_linked_worktree(main_tmp);
    char main_nested[1024];
    snprintf(main_nested, sizeof(main_nested), "%s/src", main_tmp);
    bool main_nested_ok = th_mkdir_p(main_nested) == 0;
    bool main_nested_detected = main_nested_ok && cbm_git_is_linked_worktree(main_nested);
    /* A worktree nested inside another must not share the parent's anchor. */
    char inner[1024];
    snprintf(inner, sizeof(inner), "%s/inner-wt", wt_tmp);
    char inner_cmd[1200];
    snprintf(inner_cmd, sizeof(inner_cmd), "worktree add -b inner-branch \"%s\"", inner);
    bool inner_added = git_run(main_tmp, inner_cmd) == 0;
    char inner_sub[1200];
    snprintf(inner_sub, sizeof(inner_sub), "%s/sub", inner);
    bool inner_sub_ok = inner_added && th_mkdir_p(inner_sub) == 0;
    bool same_outer = cbm_git_same_linked_worktree(nested, wt_tmp);
    bool same_inner = inner_sub_ok && cbm_git_same_linked_worktree(inner_sub, inner);
    bool not_parent = inner_sub_ok && !cbm_git_same_linked_worktree(inner_sub, wt_tmp);
    bool not_main = !cbm_git_same_linked_worktree(nested, main_tmp);

    git_run(main_tmp, "worktree prune");
    th_rmtree(main_tmp);
    th_rmtree(wt_tmp);

    ASSERT(worktree_detected);
    ASSERT(nested_ok);
    ASSERT(nested_detected);
    ASSERT(!main_detected);
    ASSERT(main_nested_ok);
    ASSERT(!main_nested_detected);
    ASSERT(inner_added);
    ASSERT(same_outer);
    ASSERT(same_inner);
    ASSERT(not_parent);
    ASSERT(not_main);
    PASS();
#endif /* _WIN32 */
}

TEST(git_context_ignores_inherited_repo_env) {
#ifdef _WIN32
    SKIP_PLATFORM("git-based env-isolation test not supported on Windows CI");
#else
    char root[256];
    char *raw = th_mktempdir("cbm_gitenv");
    if (!raw)
        FAIL("th_mktempdir returned NULL");
    snprintf(root, sizeof(root), "%s", raw);
    if (make_env_isolation_tree(root) != 0) {
        th_rmtree(root);
        SKIP_PLATFORM("git not available to init a repo");
    }
    char decoy[512], fixture[512], plain[512];
    snprintf(decoy, sizeof(decoy), "%s/decoy", root);
    snprintf(fixture, sizeof(fixture), "%s/fixture", root);
    snprintf(plain, sizeof(plain), "%s/plain", root);

    char decoy_head[128], decoy_branch[128], fixture_head[128];
    git_read_line(decoy, "rev-parse HEAD", decoy_head, sizeof(decoy_head));
    git_read_line(decoy, "rev-parse --abbrev-ref HEAD", decoy_branch, sizeof(decoy_branch));
    git_read_line(fixture, "rev-parse HEAD", fixture_head, sizeof(fixture_head));

    git_env_snapshot_t snap;
    git_env_hook_enter(&snap, decoy);
    cbm_git_context_t plain_ctx = {0};
    int plain_rc = cbm_git_context_resolve(plain, &plain_ctx);
    cbm_git_context_t fix_ctx = {0};
    int fix_rc = cbm_git_context_resolve(fixture, &fix_ctx);
    git_env_hook_leave(&snap);

    bool plain_is_git = plain_ctx.is_git;
    char fix_head[128], fix_branch[128];
    snprintf(fix_head, sizeof(fix_head), "%s", fix_ctx.head_sha ? fix_ctx.head_sha : "");
    snprintf(fix_branch, sizeof(fix_branch), "%s", fix_ctx.branch ? fix_ctx.branch : "");
    bool fix_is_git = fix_ctx.is_git;
    cbm_git_context_free(&plain_ctx);
    cbm_git_context_free(&fix_ctx);

    char decoy_head_after[128], decoy_branch_after[128];
    git_read_line(decoy, "rev-parse HEAD", decoy_head_after, sizeof(decoy_head_after));
    git_read_line(decoy, "rev-parse --abbrev-ref HEAD", decoy_branch_after,
                  sizeof(decoy_branch_after));
    th_rmtree(root);

    ASSERT_EQ(plain_rc, 0);
    ASSERT_FALSE(plain_is_git); /* a plain dir is not the decoy's repo */
    ASSERT_EQ(fix_rc, 0);
    ASSERT_TRUE(fix_is_git);
    ASSERT_STR_EQ(fix_head, fixture_head); /* the fixture's HEAD, not the decoy's */
    ASSERT_STR_EQ(fix_branch, "fixture-branch");
    ASSERT_STR_EQ(decoy_head_after, decoy_head); /* the decoy is untouched */
    ASSERT_STR_EQ(decoy_branch_after, decoy_branch);
    PASS();
#endif /* _WIN32 */
}

TEST(is_linked_worktree_false_for_submodule_and_nongit) {
#ifdef _WIN32
    SKIP_PLATFORM("git worktree test not implemented for Windows");
#else
    char super_tmp[256];
    char *raw = th_mktempdir("cbm_wt_super");
    if (!raw) FAIL("th_mktempdir returned NULL");
    strncpy(super_tmp, raw, sizeof(super_tmp) - 1);
    super_tmp[sizeof(super_tmp) - 1] = '\0';

    char child_tmp[256];
    raw = th_mktempdir("cbm_wt_child");
    if (!raw) FAIL("th_mktempdir returned NULL");
    strncpy(child_tmp, raw, sizeof(child_tmp) - 1);
    child_tmp[sizeof(child_tmp) - 1] = '\0';

    if (make_git_repo(super_tmp) != 0 || make_git_repo(child_tmp) != 0) {
        th_rmtree(super_tmp);
        th_rmtree(child_tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }

    /* A plain directory that is not a git repo at all. */
    char plain[1024];
    snprintf(plain, sizeof(plain), "%s/plain", super_tmp);
    if (th_mkdir_p(plain) != 0) {
        th_rmtree(super_tmp);
        th_rmtree(child_tmp);
        FAIL("failed to create plain dir");
    }
    bool plain_detected = cbm_git_is_linked_worktree(plain);

    /* file:// submodules are refused by default since the CVE-2022-39253 fix. */
    char sub_cmd[1024];
    snprintf(sub_cmd, sizeof(sub_cmd),
             "-c protocol.file.allow=always submodule add -q \"%s\" subm", child_tmp);
    int sub_rc = git_run(super_tmp, sub_cmd);

    char subm[1024];
    snprintf(subm, sizeof(subm), "%s/subm", super_tmp);
    bool submodule_detected = sub_rc == 0 && cbm_git_is_linked_worktree(subm);
    char sub_nested[1024];
    snprintf(sub_nested, sizeof(sub_nested), "%s/nested", subm);
    bool sub_nested_made = sub_rc == 0 && th_mkdir_p(sub_nested) == 0;
    bool sub_nested_detected = sub_nested_made && cbm_git_is_linked_worktree(sub_nested);

    th_rmtree(super_tmp);
    th_rmtree(child_tmp);

    ASSERT(!plain_detected);
    if (sub_rc != 0) {
        SKIP_PLATFORM("git submodule add unavailable in this environment");
    }
    /* A submodule gitlink has no commondir, including a subdirectory which
     * must not walk into the superproject. */
    ASSERT(!submodule_detected);
    ASSERT(sub_nested_made);
    ASSERT(!sub_nested_detected);
    PASS();
#endif /* _WIN32 */
}

TEST(githistory_ignores_inherited_repo_env) {
#ifdef _WIN32
    SKIP_PLATFORM("git-based env-isolation test not supported on Windows CI");
#else
    char root[256];
    char *raw = th_mktempdir("cbm_gitenv_hist");
    if (!raw)
        FAIL("th_mktempdir returned NULL");
    snprintf(root, sizeof(root), "%s", raw);
    if (make_env_isolation_tree(root) != 0) {
        th_rmtree(root);
        SKIP_PLATFORM("git not available to init a repo");
    }
    char decoy[512], plain[512];
    snprintf(decoy, sizeof(decoy), "%s/decoy", root);
    snprintf(plain, sizeof(plain), "%s/plain", root);

    git_env_snapshot_t snap;
    git_env_hook_enter(&snap, decoy);
    cbm_githistory_result_t result = {0};
    (void)cbm_pipeline_githistory_compute(plain, &result);
    git_env_hook_leave(&snap);

    int commits = result.commit_count;
    int couplings = result.count;
    cbm_pipeline_githistory_free(&result);
    th_rmtree(root);

    /* A non-git directory has no history: the decoy's 3 coupled commits
     * must not be attributed to it. */
    ASSERT_EQ(commits, 0);
    ASSERT_EQ(couplings, 0);
    PASS();
#endif /* _WIN32 */
}

/* The branch-only resolver and full context must agree. */

#ifndef _WIN32
/* The branch resolver against the full context at `path`; NULL `want` = not git. */
static bool branch_resolve_agrees(const char *path, const char *want) {
    cbm_git_context_t ctx = {0};
    (void)cbm_git_context_resolve(path, &ctx);
    bool is_git = false;
    char branch[CBM_GIT_BRANCH_MAX];
    (void)cbm_git_branch_resolve(path, &is_git, branch, sizeof(branch));
    bool agrees = is_git == ctx.is_git && is_git == (want != NULL) &&
                  (want ? (ctx.branch && strcmp(branch, want) == 0 && strcmp(ctx.branch, want) == 0)
                        : branch[0] == '\0');
    cbm_git_context_free(&ctx);
    return agrees;
}
#endif /* _WIN32 */

TEST(git_branch_resolve_matches_full_context) {
#ifdef _WIN32
    SKIP_PLATFORM("git-based branch test not supported on Windows CI");
#else
    char plain[512];
    char *tmp = th_mktempdir("cbm_gitbranch_plain");
    if (!tmp)
        FAIL("th_mktempdir returned NULL");
    snprintf(plain, sizeof(plain), "%s", tmp);
    tmp = th_mktempdir("cbm_gitbranch");
    if (!tmp)
        FAIL("th_mktempdir returned NULL");
    if (make_git_repo(tmp) != 0) {
        th_rmtree(tmp);
        th_rmtree(plain);
        SKIP_PLATFORM("git not available to init a repo");
    }
    char sub[600];
    snprintf(sub, sizeof(sub), "%s/sub", tmp);
    ASSERT_EQ(th_mkdir_p(sub), 0);
    char missing[600];
    snprintf(missing, sizeof(missing), "%s/missing", plain);

    ASSERT_TRUE(branch_resolve_agrees(plain, NULL));
    ASSERT_TRUE(branch_resolve_agrees(missing, NULL));
    ASSERT_EQ(git_run(tmp, "checkout -q -b feat/x"), 0);
    ASSERT_TRUE(branch_resolve_agrees(tmp, "feat/x"));
    ASSERT_TRUE(branch_resolve_agrees(sub, "feat/x"));
    ASSERT_EQ(git_run(tmp, "checkout -q --detach"), 0);
    ASSERT_TRUE(branch_resolve_agrees(tmp, "DETACHED"));

    th_rmtree(tmp);
    th_rmtree(plain);
    PASS();
#endif /* _WIN32 */
}

/* The freshness verdict reads this snapshot, so an inherited GIT_DIR /
 * GIT_WORK_TREE pointing at a dirty decoy must not make a clean fixture
 * report the decoy's changes as its own (#2003). */
TEST(worktree_status_ignores_inherited_repo_env) {
#ifdef _WIN32
    SKIP_PLATFORM("git-based env-isolation test not supported on Windows CI");
#else
    char root[256];
    char *raw = th_mktempdir("cbm_gitenv_status");
    if (!raw)
        FAIL("th_mktempdir returned NULL");
    snprintf(root, sizeof(root), "%s", raw);
    if (make_env_isolation_tree(root) != 0) {
        th_rmtree(root);
        SKIP_PLATFORM("git not available to init a repo");
    }
    char decoy[512], fixture[512], path[600];
    snprintf(decoy, sizeof(decoy), "%s/decoy", root);
    snprintf(fixture, sizeof(fixture), "%s/fixture", root);
    /* Dirty only the decoy: one tracked edit and one untracked file. */
    snprintf(path, sizeof(path), "%s/a.go", decoy);
    th_write_file(path, "package a // dirty\n");
    snprintf(path, sizeof(path), "%s/untracked.go", decoy);
    th_write_file(path, "package a\n");

    git_env_snapshot_t snap;
    git_env_hook_enter(&snap, decoy);
    cbm_worktree_status_t st;
    int rc = cbm_git_worktree_status(fixture, 4, &st);
    git_env_hook_leave(&snap);
    bool available = st.available;
    int tracked = st.tracked_count;
    int untracked = st.untracked_count;
    cbm_git_worktree_status_free(&st);
    th_rmtree(root);

    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(available);
    ASSERT_EQ(tracked, 0); /* the fixture is clean; the decoy is not */
    ASSERT_EQ(untracked, 0);
    PASS();
#endif /* _WIN32 */
}

/* ── Bounded worktree status (BT-240 increment 3) ──────────────────────
 * These run on every platform with Git on PATH through cbm_popen_git. */

static int status_git_run(const char *dir, const char *args) {
    char cmd[1024];
#ifdef _WIN32
    const char *null_dev = "NUL";
#else
    const char *null_dev = "/dev/null";
#endif
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" %s 2>%s", dir, args, null_dev);
    FILE *fp = cbm_popen_git(cmd);
    if (!fp) {
        return -1;
    }
    char drain[256];
    while (fgets(drain, sizeof(drain), fp)) {
    }
    return cbm_pclose(fp);
}

static int status_make_repo(const char *dir) {
    if (th_mkdir_p(dir) != 0) return -1;
    if (status_git_run(dir, "init -q") != 0) return -1;
    if (status_git_run(dir, "config user.email test@example.com") != 0) return -1;
    if (status_git_run(dir, "config user.name Test") != 0) return -1;
    if (th_write_file(TH_PATH(dir, ".keep"), "") != 0) return -1;
    if (status_git_run(dir, "add -A") != 0) return -1;
    if (status_git_run(dir, "commit -qm init") != 0) return -1;
    return 0;
}

static int commit_githistory_fixture(const char *repo) {
    int rc = status_git_run(repo, "add -A");
    if (rc != 0) {
        return rc;
    }
    return status_git_run(repo, "-c user.name=Test -c user.email=test@example.com "
                                "-c commit.gpgsign=false commit -qm fixture");
}

static bool githistory_file_has_stats(const cbm_githistory_result_t *result, const char *path,
                                     int count) {
    for (int i = 0; i < result->file_temporal_count; i++) {
        const cbm_file_temporal_t *file = &result->file_temporal[i];
        if (strcmp(file->file_path, path) == 0) {
            return file->change_count == count && file->last_modified > 0;
        }
    }
    return false;
}

static bool githistory_node_has_stats(const cbm_gbuf_node_t *node, long long timestamp) {
    if (!node) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(node->properties_json, strlen(node->properties_json), 0);
    yyjson_val *props = yyjson_doc_get_root(doc);
    const char *package = yyjson_get_str(yyjson_obj_get(props, "package"));
    bool matches = package && strcmp(package, "fixture") == 0 &&
                   yyjson_get_int(yyjson_obj_get(props, "change_count")) == 3 &&
                   yyjson_get_sint(yyjson_obj_get(props, "last_modified")) == timestamp;
    yyjson_doc_free(doc);
    return matches;
}

static bool githistory_graph_has_pair(const cbm_gbuf_t *gb, int64_t source, int64_t target) {
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_source_type(gb, source, "FILE_CHANGES_WITH", &edges, &count);
    if (count != 1 || edges[0]->target_id != target) {
        return false;
    }
    const char *json = edges[0]->properties_json;
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    yyjson_val *props = yyjson_doc_get_root(doc);
    long long timestamp = yyjson_get_sint(yyjson_obj_get(props, "last_co_change"));
    bool matches = timestamp > 0 && yyjson_get_int(yyjson_obj_get(props, "co_changes")) == 3 &&
                   yyjson_get_num(yyjson_obj_get(props, "coupling_score")) == 1.0 &&
                   githistory_node_has_stats(cbm_gbuf_find_by_id(gb, source), timestamp) &&
                   githistory_node_has_stats(cbm_gbuf_find_by_id(gb, target), timestamp);
    yyjson_doc_free(doc);
    return matches;
}

static int64_t githistory_fixture_node(cbm_gbuf_t *gb, const char *path) {
    char *qn = cbm_pipeline_fqn_file("fixture", path);
    int64_t id = cbm_gbuf_upsert_node(gb, "File", path, qn, path, 0, 0, "{\"package\":\"fixture\"}");
    free(qn);
    return id;
}

TEST(githistory_preserves_queried_paths) {
    static const char *const paths[] = {
        "a/b.go",
#ifdef _WIN32
        "a b.go",
#else
        "a\\b.go",
#endif
        "z caf\xc3\xa9.go",
#ifndef _WIN32
        "\nfirst.go",
#endif
    };
    const char *repo = th_mktempdir("cbm_git_history_paths");
    ASSERT_NOT_NULL(repo);
    ASSERT_EQ(status_git_run(repo, "init -q"), 0);
    ASSERT_EQ(status_git_run(repo, "config user.name Test"), 0);
    ASSERT_EQ(status_git_run(repo, "config user.email test@example.com"), 0);
    ASSERT_EQ(status_git_run(repo, "config commit.gpgsign false"), 0);
    ASSERT_EQ(status_git_run(repo, "config core.quotePath true"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(repo, paths[0]), "package control\n"), 0);
#ifndef _WIN32
    ASSERT_EQ(th_write_file(TH_PATH(repo, paths[3]), "package newline\n"), 0);
#endif
    ASSERT_EQ(status_git_run(repo, "add -A"), 0);
    ASSERT_EQ(status_git_run(repo, "commit -qm control"), 0);
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ(th_append_file(TH_PATH(repo, paths[1]), "package a\n"), 0);
        ASSERT_EQ(th_append_file(TH_PATH(repo, paths[2]), "package b\n"), 0);
        ASSERT_EQ(status_git_run(repo, "add -A"), 0);
        ASSERT_EQ(status_git_run(repo, "commit -qm coupled"), 0);
        ASSERT_EQ(status_git_run(repo, "commit -qm empty --allow-empty"), 0);
    }

    cbm_githistory_result_t result = {0};
    int rc = cbm_pipeline_githistory_compute(repo, &result);
    const cbm_change_coupling_t *edge = result.couplings;
    bool coupled = result.count == 1 && strcmp(edge->file_a, paths[1]) == 0 &&
                   strcmp(edge->file_b, paths[2]) == 0 && edge->co_change_count == 3 &&
                   edge->last_co_change > 0 && edge->coupling_score == 1.0;
    int matches = 0;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        for (int j = 0; j < result.file_temporal_count; j++) {
            const cbm_file_temporal_t *file = &result.file_temporal[j];
            bool changed_together = i == 1 || i == 2;
            if (strcmp(file->file_path, paths[i]) == 0 &&
                file->change_count == (changed_together ? 3 : 1) && file->last_modified > 0) {
                matches++;
            }
        }
    }
    int commits = result.commit_count;
    int files = result.file_temporal_count;
    cbm_pipeline_githistory_free(&result);
    th_rmtree(repo);

    ASSERT_EQ(rc, 0);
    ASSERT_EQ(commits, 4);
    ASSERT_EQ(files, (int)(sizeof(paths) / sizeof(paths[0])));
    ASSERT_EQ(matches, files);
    ASSERT_TRUE(coupled);
    PASS();
}

/* Build a path whose full 511-byte prefix fit the old history records. */
static void githistory_boundary_path(char path[CBM_SZ_512]) {
    memset(path, 'd', CBM_SZ_512);
    for (size_t i = CBM_SZ_128 - 1; i < CBM_SZ_512 - 1; i += CBM_SZ_128) {
        path[i] = '/';
    }
    memcpy(path + CBM_SZ_512 - sizeof(".go"), ".go", sizeof(".go"));
}

TEST(githistory_path_capacity_avoids_aliases) {
    const char *repo = th_mktempdir("cbm_git_history_long");
    ASSERT_NOT_NULL(repo);
    ASSERT_EQ(status_git_run(repo, "init -q"), 0);
    ASSERT_EQ(status_git_run(repo, "config core.longpaths true"), 0);
    char boundary[CBM_SZ_512];
    githistory_boundary_path(boundary);
    char left[CBM_SZ_512 + sizeof(".a.go")];
    char right[CBM_SZ_512 + sizeof(".b.go")];
    snprintf(left, sizeof(left), "%s.a.go", boundary);
    snprintf(right, sizeof(right), "%s.b.go", boundary);
    ASSERT_EQ(th_write_file(TH_PATH(repo, boundary), "package boundary\n"), 0);
    ASSERT_EQ(commit_githistory_fixture(repo), 0);
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ(th_append_file(TH_PATH(repo, left), "// left\n"), 0);
        ASSERT_EQ(th_append_file(TH_PATH(repo, right), "// right\n"), 0);
        ASSERT_EQ(commit_githistory_fixture(repo), 0);
    }

    cbm_githistory_result_t result = {0};
    int rc = cbm_pipeline_githistory_compute(repo, &result);
    int commits = result.commit_count;
    int files = result.file_temporal_count;
    bool boundary_unchanged = githistory_file_has_stats(&result, boundary, 1);
    cbm_gbuf_t *gb = cbm_gbuf_new("fixture", repo);
    ASSERT_NOT_NULL(gb);
    int64_t left_id = githistory_fixture_node(gb, left);
    int64_t right_id = githistory_fixture_node(gb, right);
    githistory_fixture_node(gb, boundary);
    cbm_pipeline_ctx_t ctx = {.project_name = "fixture", .repo_path = repo, .gbuf = gb};
    int edges = cbm_pipeline_githistory_apply(&ctx, &result);
    bool coupled = githistory_graph_has_pair(gb, left_id, right_id);
    cbm_gbuf_free(gb);
    cbm_pipeline_githistory_free(&result);
    int cleanup = th_rmtree(repo);

    ASSERT_EQ(cleanup, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(commits, 4);
    ASSERT_EQ(files, 3);
    ASSERT_EQ(edges, 1);
    ASSERT_TRUE(boundary_unchanged);
    ASSERT_TRUE(coupled);
    PASS();
}

#ifndef _WIN32
/* SOH filenames require a POSIX filesystem. */
TEST(githistory_soh_paths_keep_distinct_pairs) {
    /* Both pairs produce a.go<SOH>b.go<SOH>c.go with a literal separator. */
    const char *paths[] = {"a.go", "b.go\001c.go", "a.go\001b.go", "c.go"};
    const char *repo = th_mktempdir("cbm_git_history_soh");
    ASSERT_NOT_NULL(repo);
    ASSERT_EQ(status_git_run(repo, "init -q"), 0);
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i += 2) {
        for (int c = 0; c < 3; c++) {
            ASSERT_EQ(th_append_file(TH_PATH(repo, paths[i]), "// first\n"), 0);
            ASSERT_EQ(th_append_file(TH_PATH(repo, paths[i + 1]), "// second\n"), 0);
            ASSERT_EQ(commit_githistory_fixture(repo), 0);
        }
    }

    cbm_gbuf_t *gb = cbm_gbuf_new("fixture", repo);
    ASSERT_NOT_NULL(gb);
    int64_t ids[sizeof(paths) / sizeof(paths[0])];
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        ids[i] = githistory_fixture_node(gb, paths[i]);
    }
    cbm_pipeline_ctx_t ctx = {.project_name = "fixture", .repo_path = repo, .gbuf = gb};
    (void)cbm_pipeline_pass_githistory(&ctx);
    int edges = cbm_gbuf_edge_count_by_type(gb, "FILE_CHANGES_WITH");
    bool first_pair = githistory_graph_has_pair(gb, ids[0], ids[1]);
    bool second_pair = githistory_graph_has_pair(gb, ids[2], ids[3]);
    cbm_gbuf_free(gb);
    ASSERT_EQ(th_rmtree(repo), 0);

    ASSERT_EQ(edges, 2);
    ASSERT_TRUE(first_pair);
    ASSERT_TRUE(second_pair);
    PASS();
}
#endif

TEST(githistory_wide_commits_count_all_trackable_paths) {
    const char *repo = th_mktempdir("cbm_git_history_width");
    ASSERT_NOT_NULL(repo);
    ASSERT_EQ(status_git_run(repo, "init -q"), 0);
    ASSERT_EQ(status_git_run(repo, "config core.longpaths true"), 0);
    for (int c = 0; c < 4; c++) {
        ASSERT_EQ(th_append_file(TH_PATH(repo, "left.go"), "// left\n"), 0);
        ASSERT_EQ(th_append_file(TH_PATH(repo, "right.go"), "// right\n"), 0);
        /* Commits 3 and 4 each track the coupled pair plus 18 fillers. */
        if (c >= 2) {
            for (int i = 0; i < 17; i++) {
                char filler[32];
                snprintf(filler, sizeof(filler), "filler-%02d.go", i);
                ASSERT_EQ(th_append_file(TH_PATH(repo, filler), "// filler\n"), 0);
            }
        }
        if (c == 2) {
            /* A .sum file leaves commit 3 at exactly 20 trackable paths. */
            ASSERT_EQ(th_write_file(TH_PATH(repo, "narrow.go"), "// narrow\n"), 0);
            ASSERT_EQ(th_write_file(TH_PATH(repo, "ignored.sum"), "hash\n"), 0);
        }
        if (c == 3) {
            /* This source path is the 21st trackable path of commit 4. */
            ASSERT_EQ(th_write_file(TH_PATH(repo, "wide.go"), "// wide\n"), 0);
            char boundary[CBM_SZ_512];
            githistory_boundary_path(boundary);
            char long_path[CBM_SZ_512 + sizeof(".go")];
            snprintf(long_path, sizeof(long_path), "%s.go", boundary);
            ASSERT_EQ(th_write_file(TH_PATH(repo, long_path), "// wide\n"), 0);
        }
        ASSERT_EQ(commit_githistory_fixture(repo), 0);
    }

    cbm_githistory_result_t result = {0};
    int rc = cbm_pipeline_githistory_compute(repo, &result);
    int commits = result.commit_count;
    int files = result.file_temporal_count;
    const cbm_change_coupling_t *edge = result.couplings;
    bool coupled = result.count == 1 && strcmp(edge->file_a, "left.go") == 0 &&
                   strcmp(edge->file_b, "right.go") == 0 && edge->co_change_count == 3 &&
                   edge->last_co_change > 0 && edge->coupling_score == 1.0;
    bool narrow_only = githistory_file_has_stats(&result, "left.go", 3) &&
                       githistory_file_has_stats(&result, "right.go", 3) &&
                       githistory_file_has_stats(&result, "filler-16.go", 1) &&
                       githistory_file_has_stats(&result, "narrow.go", 1);
    cbm_pipeline_githistory_free(&result);
    ASSERT_EQ(th_rmtree(repo), 0);

    ASSERT_EQ(rc, 0);
    ASSERT_EQ(commits, 4);
    ASSERT_EQ(files, 20);
    ASSERT_TRUE(coupled);
    ASSERT_TRUE(narrow_only);
    PASS();
}

static const char *check_unborn_git_context(const cbm_git_context_t *ctx) {
    if (!ctx->is_git) {
        return "expected is_git";
    }
    if (ctx->is_detached) {
        return "unexpected is_detached";
    }
    if (ctx->is_worktree) {
        return "unexpected is_worktree";
    }
    const struct {
        const char *message;
        const char *actual;
        const char *expected;
    } checks[] = {
        {"unexpected branch", ctx->branch, "cbm-unborn"},
        {"expected empty head_sha", ctx->head_sha, ""},
        {"expected empty base_sha", ctx->base_sha, ""},
        {"unexpected git_dir", ctx->git_dir, ".git"},
        {"unexpected git_common_dir", ctx->git_common_dir, ".git"},
        {"expected canonical_root to equal worktree_root", ctx->canonical_root, ctx->worktree_root},
    };
    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        if (!checks[i].actual || !checks[i].expected ||
            strcmp(checks[i].actual, checks[i].expected) != 0) {
            return checks[i].message;
        }
    }
    return NULL;
}

TEST(git_context_unborn_head_preserves_paths_and_branch) {
    char *tmp = th_mktempdir("cbm_gitctx_unborn");
    if (!tmp) {
        FAIL("th_mktempdir returned NULL");
    }
    if (status_git_run(tmp, "--version") != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }

    /* A custom temporary directory may itself be inside a repository. */
    bool expected_git = status_git_run(tmp, "rev-parse --show-toplevel") == 0;
    bool is_git = false;
    char branch[CBM_GIT_BRANCH_MAX];
    cbm_git_context_t ctx = {0};
    int rc = cbm_git_context_resolve(tmp, &ctx);
    bool initial_context_ok = rc == 0 && ctx.root_exists && ctx.is_git == expected_git &&
                              cbm_git_branch_resolve(tmp, &is_git, branch, sizeof(branch)) == 0 &&
                              is_git == expected_git && (is_git || branch[0] == '\0');
    cbm_git_context_free(&ctx);
    if (!initial_context_ok) {
        th_rmtree(tmp);
        FAIL("unexpected Git context before init");
    }
    if (status_git_run(tmp, "init -q") != 0 ||
        status_git_run(tmp, "symbolic-ref HEAD refs/heads/cbm-unborn") != 0) {
        th_rmtree(tmp);
        FAIL("could not initialize unborn Git fixture");
    }

    rc = cbm_git_context_resolve(tmp, &ctx);
    const char *error =
        rc == 0 ? check_unborn_git_context(&ctx) : "could not resolve Git context after init";
    bool branch_ok = cbm_git_branch_resolve(tmp, &is_git, branch, sizeof(branch)) == 0 && is_git &&
                     strcmp(branch, "cbm-unborn") == 0;
    cbm_git_context_free(&ctx);
    th_rmtree(tmp);
    ASSERT_TRUE(branch_ok);
    if (error) {
        FAIL(error);
    }
    PASS();
}

static bool git_context_matches_checkout(const char *path, bool linked) {
    cbm_git_context_t ctx = {0};
    bool ok = cbm_git_context_resolve(path, &ctx) == 0 && ctx.is_git && ctx.is_worktree == linked;
    cbm_git_context_free(&ctx);
    return ok;
}

static bool branch_resolve_equals(const char *path, const char *want) {
    bool is_git = false;
    char branch[CBM_GIT_BRANCH_MAX];
    int rc = cbm_git_branch_resolve(path, &is_git, branch, sizeof(branch));
    return rc == 0 && is_git == (want != NULL) && strcmp(branch, want ? want : "") == 0;
}

static bool branch_matches_git(const char *path) {
    cbm_git_context_t ctx = {0};
    bool ok = cbm_git_context_resolve(path, &ctx) == 0 && ctx.is_git && ctx.branch &&
              branch_resolve_equals(path, ctx.branch);
    cbm_git_context_free(&ctx);
    return ok;
}

TEST(git_branch_resolve_revalidates_head_aliases_and_config) {
    char *tmp = th_mktempdir("cbm_branch_cache");
    if (!tmp)
        FAIL("th_mktempdir returned NULL");
    if (status_make_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }

    ASSERT_EQ(status_git_run(tmp, "branch -m cbm-branch-main"), 0);
    ASSERT_TRUE(branch_resolve_equals(tmp, "cbm-branch-main"));
    ASSERT_TRUE(branch_resolve_equals(tmp, "cbm-branch-main"));
    ASSERT_EQ(status_git_run(tmp, "checkout -qb cbm-branch-new"), 0);
    ASSERT_TRUE(branch_resolve_equals(tmp, "cbm-branch-new"));
    ASSERT_TRUE(branch_resolve_equals(tmp, "cbm-branch-new"));

    /* A same-name tag changes Git's short result while HEAD stays byte-identical.
     * Exercise both loose and packed representations. */
    ASSERT_EQ(status_git_run(tmp, "config core.warnAmbiguousRefs true"), 0);
    ASSERT_TRUE(branch_resolve_equals(tmp, "cbm-branch-new"));
    ASSERT_EQ(status_git_run(tmp, "tag cbm-branch-new"), 0);
    ASSERT_TRUE(branch_resolve_equals(tmp, "heads/cbm-branch-new"));
    ASSERT_EQ(status_git_run(tmp, "pack-refs --all"), 0);
    ASSERT_TRUE(branch_resolve_equals(tmp, "heads/cbm-branch-new"));
    ASSERT_EQ(status_git_run(tmp, "tag -d cbm-branch-new"), 0);
    ASSERT_TRUE(branch_resolve_equals(tmp, "cbm-branch-new"));

    /* Compare against Git's symbolic-ref, whose abbreviation rules differ
     * from rev-parse --abbrev-ref for a same-name packed remote. */
    ASSERT_EQ(status_git_run(tmp, "config --unset core.warnAmbiguousRefs"), 0);
    ASSERT_EQ(status_git_run(tmp, "update-ref refs/remotes/cbm-branch-new HEAD"), 0);
    ASSERT_EQ(status_git_run(tmp, "pack-refs --all"), 0);
    char config[CBM_GIT_BRANCH_MAX];
    snprintf(config, sizeof(config), "%s/ambiguous.gitconfig", tmp);
    const char *global = getenv("GIT_CONFIG_GLOBAL");
    char *saved = global ? strdup(global) : NULL;
    ASSERT_TRUE(!global || saved);
    bool changed = cbm_setenv("GIT_CONFIG_GLOBAL", config, 1) == 0 &&
                   th_write_file(config, "[core]\nwarnAmbiguousRefs = false\n") == 0 &&
                   branch_matches_git(tmp) &&
                   th_write_file(config, "[core]\nwarnAmbiguousRefs = true\n") == 0 &&
                   branch_matches_git(tmp) &&
                   th_write_file(config, "[invalid config\n") == 0 &&
                   branch_resolve_equals(tmp, NULL);
    if (saved)
        cbm_setenv("GIT_CONFIG_GLOBAL", saved, 1);
    else
        cbm_unsetenv("GIT_CONFIG_GLOBAL");
    free(saved);
    ASSERT_TRUE(changed);
    ASSERT_EQ(status_git_run(tmp, "update-ref -d refs/remotes/cbm-branch-new"), 0);

    ASSERT_EQ(status_git_run(tmp, "config core.bare true"), 0);
    ASSERT_TRUE(branch_resolve_equals(tmp, NULL));
    ASSERT_EQ(status_git_run(tmp, "config core.bare false"), 0);
    ASSERT_TRUE(branch_resolve_equals(tmp, "cbm-branch-new"));
    ASSERT_EQ(status_git_run(tmp, "checkout --quiet --detach"), 0);
    ASSERT_TRUE(branch_resolve_equals(tmp, "DETACHED"));
    ASSERT_TRUE(branch_resolve_equals(tmp, "DETACHED"));

    th_rmtree(tmp);
    PASS();
}

TEST(git_branch_resolve_reads_linked_checkout_head) {
    char *tmp = th_mktempdir("cbm_branch_worktree");
    if (!tmp)
        FAIL("th_mktempdir returned NULL");
    if (status_make_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }

    char linked[CBM_GIT_BRANCH_MAX];
    snprintf(linked, sizeof(linked), "%s/linked", tmp);
    const char *error = NULL;
    if (status_git_run(tmp, "branch -m cbm-branch-main") != 0 ||
        status_git_run(tmp, "worktree add -q -b cbm-branch-linked linked") != 0) {
        error = "could not create linked checkout";
    } else if (th_mkdir_p(TH_PATH(tmp, "main/sub")) != 0 ||
               !git_context_matches_checkout(TH_PATH(tmp, "main/sub"), false)) {
        error = "main checkout subdirectory marked as linked";
    } else if (th_mkdir_p(TH_PATH(linked, "sub")) != 0 ||
               !git_context_matches_checkout(TH_PATH(linked, "sub"), true)) {
        error = "linked checkout subdirectory not recognized";
    } else if (!branch_resolve_equals(tmp, "cbm-branch-main") ||
               !branch_resolve_equals(linked, "cbm-branch-linked") ||
               !branch_resolve_equals(linked, "cbm-branch-linked")) {
        error = "unexpected branch before detaching the linked checkout";
    } else if (status_git_run(linked, "checkout --quiet --detach") != 0 ||
               !branch_resolve_equals(linked, "DETACHED") ||
               !branch_resolve_equals(tmp, "cbm-branch-main")) {
        error = "unexpected branch after detaching the linked checkout";
    }
    th_rmtree(tmp);
    if (error) {
        FAIL(error);
    }
    PASS();
}

TEST(worktree_status_clean) {
    char *tmp = th_mktempdir("cbm_wtstatus");
    if (!tmp) FAIL("th_mktempdir returned NULL");

    if (status_make_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }

    cbm_worktree_status_t st = {0};
    int rc = cbm_git_worktree_status(tmp, 8, &st);
    if (rc != 0 || !st.available) {
        cbm_git_worktree_status_free(&st);
        th_rmtree(tmp);
        FAIL("clean repo status not available");
    }
    ASSERT_EQ(st.tracked_count, 0);
    ASSERT_EQ(st.untracked_count, 0);
    ASSERT_EQ(st.tracked_sample_count, 0);
    ASSERT_EQ(st.untracked_sample_count, 0);
    ASSERT_FALSE(st.tracked_truncated);
    ASSERT_FALSE(st.untracked_truncated);

    cbm_git_worktree_status_free(&st);
    th_rmtree(tmp);
    PASS();
}

TEST(worktree_status_tracked_modified) {
    char *tmp = th_mktempdir("cbm_wtstatus");
    if (!tmp) FAIL("th_mktempdir returned NULL");

    if (status_make_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }
    if (th_write_file(TH_PATH(tmp, "tracked.txt"), "v1") != 0 ||
        status_git_run(tmp, "add -f -- tracked.txt") != 0 ||
        status_git_run(tmp, "commit -q -m add-tracked") != 0) {
        th_rmtree(tmp);
        FAIL("failed to commit tracked file");
    }
    if (th_write_file(TH_PATH(tmp, "tracked.txt"), "v2") != 0) {
        th_rmtree(tmp);
        FAIL("failed to modify tracked file");
    }

    cbm_worktree_status_t st = {0};
    int rc = cbm_git_worktree_status(tmp, 8, &st);
    if (rc != 0 || !st.available) {
        cbm_git_worktree_status_free(&st);
        th_rmtree(tmp);
        FAIL("status not available");
    }
    ASSERT_EQ(st.tracked_count, 1);
    ASSERT_EQ(st.untracked_count, 0);
    ASSERT_EQ(st.tracked_sample_count, 1);
    ASSERT_STR_EQ(st.tracked_paths[0], "tracked.txt");
    ASSERT_FALSE(st.tracked_truncated);

    cbm_git_worktree_status_free(&st);
    th_rmtree(tmp);
    PASS();
}

TEST(worktree_status_untracked) {
    char *tmp = th_mktempdir("cbm_wtstatus");
    if (!tmp) FAIL("th_mktempdir returned NULL");

    if (status_make_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }
    if (th_write_file(TH_PATH(tmp, "newfile.txt"), "n") != 0) {
        th_rmtree(tmp);
        FAIL("failed to create untracked file");
    }

    cbm_worktree_status_t st = {0};
    int rc = cbm_git_worktree_status(tmp, 8, &st);
    if (rc != 0 || !st.available) {
        cbm_git_worktree_status_free(&st);
        th_rmtree(tmp);
        FAIL("status not available");
    }
    ASSERT_EQ(st.untracked_count, 1);
    ASSERT_EQ(st.tracked_count, 0);
    ASSERT_EQ(st.untracked_sample_count, 1);
    ASSERT_STR_EQ(st.untracked_paths[0], "newfile.txt");
    ASSERT_FALSE(st.untracked_truncated);

    cbm_git_worktree_status_free(&st);
    th_rmtree(tmp);
    PASS();
}

TEST(worktree_status_rename_counts_once) {
    char *tmp = th_mktempdir("cbm_wtstatus");
    if (!tmp) FAIL("th_mktempdir returned NULL");

    if (status_make_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }
    if (th_write_file(TH_PATH(tmp, "old.txt"), "o") != 0 ||
        th_write_file(TH_PATH(tmp, "other.txt"), "x") != 0 ||
        status_git_run(tmp, "add -A") != 0 ||
        status_git_run(tmp, "commit -qm base") != 0 ||
        status_git_run(tmp, "mv old.txt new.txt") != 0) {
        th_rmtree(tmp);
        FAIL("failed to stage a rename");
    }

    cbm_worktree_status_t st = {0};
    int rc = cbm_git_worktree_status(tmp, 8, &st);
    if (rc != 0 || !st.available) {
        cbm_git_worktree_status_free(&st);
        th_rmtree(tmp);
        FAIL("status not available");
    }
    ASSERT_EQ(st.tracked_count, 1); /* rename/copy counts ONCE, not twice */
    ASSERT_EQ(st.tracked_sample_count, 1);
    ASSERT_STR_EQ(st.tracked_paths[0], "new.txt"); /* sampled NEW path */
    ASSERT_EQ(st.untracked_count, 0);

    cbm_git_worktree_status_free(&st);
    th_rmtree(tmp);
    PASS();
}

TEST(worktree_status_sample_cap_truncates) {
    char *tmp = th_mktempdir("cbm_wtstatus");
    if (!tmp) FAIL("th_mktempdir returned NULL");

    if (status_make_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }
    enum { N_FILES = 5, SAMPLE_MAX = 2 };
    for (int i = 0; i < N_FILES; i++) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/u%d.txt", tmp, i);
        if (th_write_file(path, "u") != 0) {
            th_rmtree(tmp);
            FAIL("failed to create untracked file");
        }
    }

    cbm_worktree_status_t st = {0};
    int rc = cbm_git_worktree_status(tmp, SAMPLE_MAX, &st);
    if (rc != 0 || !st.available) {
        cbm_git_worktree_status_free(&st);
        th_rmtree(tmp);
        FAIL("status not available");
    }
    ASSERT_EQ(st.untracked_count, N_FILES); /* full stream counted... */
    ASSERT_EQ(st.untracked_sample_count, SAMPLE_MAX); /* ...samples bounded */
    ASSERT_TRUE(st.untracked_truncated);
    ASSERT_EQ(st.tracked_count, 0);
    ASSERT_FALSE(st.tracked_truncated);

    cbm_git_worktree_status_free(&st);
    th_rmtree(tmp);
    PASS();
}

TEST(worktree_status_mixed_tracked_and_untracked) {
    char *tmp = th_mktempdir("cbm_wtstatus");
    if (!tmp) FAIL("th_mktempdir returned NULL");

    if (status_make_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }
    if (th_write_file(TH_PATH(tmp, "tracked.txt"), "v1") != 0 ||
        status_git_run(tmp, "add -f -- tracked.txt") != 0 ||
        status_git_run(tmp, "commit -q -m add-tracked") != 0) {
        th_rmtree(tmp);
        FAIL("failed to commit tracked file");
    }
    if (th_write_file(TH_PATH(tmp, "tracked.txt"), "v2") != 0 ||
        th_write_file(TH_PATH(tmp, "untracked.txt"), "n") != 0) {
        th_rmtree(tmp);
        FAIL("failed to prepare mixed worktree");
    }

    cbm_worktree_status_t st = {0};
    int rc = cbm_git_worktree_status(tmp, 8, &st);
    if (rc != 0 || !st.available) {
        cbm_git_worktree_status_free(&st);
        th_rmtree(tmp);
        FAIL("status not available");
    }
    ASSERT_EQ(st.tracked_count, 1);
    ASSERT_EQ(st.untracked_count, 1);
    ASSERT_STR_EQ(st.tracked_paths[0], "tracked.txt");
    ASSERT_STR_EQ(st.untracked_paths[0], "untracked.txt");

    cbm_git_worktree_status_free(&st);
    th_rmtree(tmp);
    PASS();
}

/* Fail-closed contract: a non-repo directory must report unavailable with
 * zero counts — never a silent "clean" tree. Does not need git on PATH. */
TEST(worktree_status_unavailable_non_repo) {
    char *tmp = th_mktempdir("cbm_wtstatus");
    if (!tmp) FAIL("th_mktempdir returned NULL");

    cbm_worktree_status_t st = {0};
    int rc = cbm_git_worktree_status(tmp, 8, &st);
    if (rc != 0) {
        th_rmtree(tmp);
        FAIL("status call returned an error");
    }
    ASSERT_FALSE(st.available);
    ASSERT_EQ(st.tracked_count, 0);
    ASSERT_EQ(st.untracked_count, 0);
    ASSERT_EQ(st.tracked_sample_count, 0);
    ASSERT_EQ(st.untracked_sample_count, 0);

    cbm_git_worktree_status_free(&st);
    th_rmtree(tmp);
    PASS();
}

/* Read <repo>/.git/index whole into buf: its length, or -1. */
static long status_read_index(const char *repo, unsigned char *buf, size_t cap) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/.git/index", repo);
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return -1;
    }
    size_t n = fread(buf, 1, cap, f);
    bool whole = n < cap && feof(f);
    (void)fclose(f);
    return whole ? (long)n : -1;
}

/* Back-date a file to a fixed instant (2001-01-01): its content is unchanged,
 * but the stat data git recorded for it no longer matches. */
static bool status_age_file(const char *path) {
#ifdef _WIN32
    struct _utimbuf times = {(time_t)978307200, (time_t)978307200};
    return _utime(path, &times) == 0;
#else
    struct utimbuf times = {(time_t)978307200, (time_t)978307200};
    return utime(path, &times) == 0;
#endif
}

/* A status probe is a read. Plain `git status` refreshes stale stat data and
 * writes the index back whenever it can take .git/index.lock: a repository
 * write on every freshness check, and a lock a user's own git command can run
 * into. With --no-optional-locks the refresh stays in memory, so the answer is
 * the same and the index is byte-identical afterwards. The tracked file is
 * back-dated to a fixed instant, so the stat data is stale by construction,
 * not by timing; the closing plain `git status` is the control that shows the
 * fixture really was stale. */
TEST(worktree_status_never_writes_the_index) {
    char *tmp = th_mktempdir("cbm_wtstatus");
    if (!tmp) {
        FAIL("th_mktempdir returned NULL");
    }

    if (status_make_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }
    char keep[1024];
    snprintf(keep, sizeof(keep), "%s/.keep", tmp);
    /* The control needs git's default optional locking. */
    const char *inherited = getenv("GIT_OPTIONAL_LOCKS");
    char saved[16] = {0};
    bool had_inherited = inherited != NULL;
    if (had_inherited) {
        snprintf(saved, sizeof(saved), "%s", inherited);
        (void)cbm_unsetenv("GIT_OPTIONAL_LOCKS");
    }

    unsigned char before[4096];
    unsigned char after[4096];
    unsigned char control[4096];
    bool aged = status_age_file(keep);
    long before_len = status_read_index(tmp, before, sizeof(before));
    cbm_worktree_status_t st = {0};
    int rc = cbm_git_worktree_status(tmp, 8, &st);
    bool available = rc == 0 && st.available;
    int tracked = st.tracked_count;
    int untracked = st.untracked_count;
    cbm_git_worktree_status_free(&st);
    long after_len = status_read_index(tmp, after, sizeof(after));
    int control_rc = status_git_run(tmp, "status --porcelain");
    long control_len = status_read_index(tmp, control, sizeof(control));
    if (had_inherited) {
        (void)cbm_setenv("GIT_OPTIONAL_LOCKS", saved, 1);
    }
    th_rmtree(tmp);

    ASSERT_TRUE(aged);
    ASSERT_TRUE(before_len > 0);
    ASSERT_TRUE(available);
    ASSERT_EQ(tracked, 0); /* same content: clean, however stale the stat data */
    ASSERT_EQ(untracked, 0);
    ASSERT_TRUE(after_len == before_len && memcmp(before, after, (size_t)before_len) == 0);
    ASSERT_EQ(control_rc, 0);
    ASSERT_TRUE(control_len != before_len || memcmp(before, control, (size_t)before_len) != 0);
    PASS();
}

TEST(git_snapshot_reports_head_and_dirty_state_read_only) {
#ifdef _WIN32
    SKIP_PLATFORM("git snapshot test not supported on Windows CI");
#else
    char *tmp = th_mktempdir("cbm_git_snapshot");
    ASSERT_NOT_NULL(tmp);
    if (make_git_repo(tmp) != 0) {
        th_rmtree(tmp);
        SKIP_PLATFORM("git not available to init a repo");
    }

    cbm_git_snapshot_t clean = {0};
    ASSERT_EQ(cbm_git_snapshot_read(tmp, &clean), 0);
    ASSERT_TRUE(clean.available);
    ASSERT_NOT_NULL(clean.head_sha);
    ASSERT_EQ(strlen(clean.head_sha), 40);
    ASSERT_FALSE(clean.dirty);

    ASSERT_EQ(th_write_file(TH_PATH(tmp, "untracked.c"), "int untracked;\n"), 0);
    cbm_git_snapshot_t dirty = {0};
    ASSERT_EQ(cbm_git_snapshot_read(tmp, &dirty), 0);
    ASSERT_TRUE(dirty.available);
    ASSERT_STR_EQ(dirty.head_sha, clean.head_sha);
    ASSERT_TRUE(dirty.dirty);

    cbm_git_snapshot_free(&dirty);
    cbm_git_snapshot_free(&clean);
    th_rmtree(tmp);
    PASS();
#endif
}

/* ── Suite ──────────────────────────────────────────────────────── */

/* All cases here are direct TEST declarations. Keep their registrations in
 * one flat suite for both test-impact selectors. */
#undef RUN_TEST
#define RUN_TEST(name)        \
    if (tf_begin_test(#name)) \
    TF_RUN_SELECTED_TEST(#name, test_##name)

SUITE(git_context) {
    RUN_TEST(git_context_unborn_head_preserves_paths_and_branch);
    RUN_TEST(git_branch_resolve_matches_full_context);
    RUN_TEST(git_branch_resolve_revalidates_head_aliases_and_config);
    RUN_TEST(git_branch_resolve_reads_linked_checkout_head);
    RUN_TEST(root_exists_non_ascii_directory);
    RUN_TEST(git_project_root_requires_usable_local_anchor);
    RUN_TEST(git_linked_worktree_registry);
#ifndef _WIN32
    RUN_TEST(git_linked_worktree_registry_refuses_linked_admin);
#endif
    RUN_TEST(canonical_root_repo_root);
    RUN_TEST(canonical_root_subdir);
    RUN_TEST(canonical_root_linked_worktree);
    RUN_TEST(is_linked_worktree_true_for_linked_worktree);
    RUN_TEST(is_linked_worktree_false_for_submodule_and_nongit);
    RUN_TEST(git_context_ignores_inherited_repo_env);
    RUN_TEST(githistory_ignores_inherited_repo_env);
    RUN_TEST(githistory_preserves_queried_paths);
    RUN_TEST(githistory_path_capacity_avoids_aliases);
#ifndef _WIN32
    RUN_TEST(githistory_soh_paths_keep_distinct_pairs);
#endif
    RUN_TEST(githistory_wide_commits_count_all_trackable_paths);
    RUN_TEST(worktree_status_ignores_inherited_repo_env);
    RUN_TEST(worktree_status_clean);
    RUN_TEST(worktree_status_tracked_modified);
    RUN_TEST(worktree_status_untracked);
    RUN_TEST(worktree_status_rename_counts_once);
    RUN_TEST(worktree_status_sample_cap_truncates);
    RUN_TEST(worktree_status_mixed_tracked_and_untracked);
    RUN_TEST(worktree_status_unavailable_non_repo);
    RUN_TEST(worktree_status_never_writes_the_index);
    RUN_TEST(git_snapshot_reports_head_and_dirty_state_read_only);
}
