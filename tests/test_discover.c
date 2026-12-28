/*
 * test_discover.c — Tests for directory skip logic, suffix filters, and file walk.
 *
 * RED phase: Tests define expected filtering behavior for the discover module.
 */
#include "test_framework.h"
#include "test_helpers.h"
#include "discover/discover.h"
#include "discover/userconfig.h"
#include "discover/discover_policy_internal.h"
#include "foundation/constants.h"
#include "foundation/platform.h"
#include "foundation/subprocess.h"
#include "pipeline/pipeline_internal.h"

static int disc_git_run(const char *dir, const char *const *args) {
#ifdef _WIN32
    const char *git = "C:/Program Files/Git/cmd/git.exe";
#else
    const char *git = "git";
#endif
    const char *argv[32] = {git, "-C", dir, "-c", "user.name=t", "-c", "user.email=t@t.io",
                            "-c", "commit.gpgsign=false", "-c", "init.defaultBranch=master",
                            "-c", "core.hooksPath="};
    size_t at = 13;
    for (size_t i = 0; args[i]; i++) {
        if (at + 1 >= sizeof(argv) / sizeof(argv[0])) {
            return -1;
        }
        argv[at++] = args[i];
    }
    argv[at] = NULL;
    cbm_proc_opts_t opts = {.bin = git, .argv = argv, .strip_git_repo_env = true};
    cbm_proc_result_t result = {0};
    return cbm_subprocess_run(&opts, &result) == 0 && result.outcome == CBM_PROC_CLEAN
               ? result.exit_code
               : -1;
}

#define disc_git(dir, ...) disc_git_run((dir), (const char *const[]){__VA_ARGS__, NULL})

typedef struct {
    char *home;
    char *xdg_config_home;
} git_env_snapshot_t;

#ifdef CBM_ENABLE_TEST_SEAMS
typedef struct {
    uint64_t first;
    uint64_t second;
    uint64_t later;
    int calls;
} discover_clock_fake_t;

static uint64_t discover_clock_fake(void *context) {
    discover_clock_fake_t *fake = context;
    int call = fake->calls++;
    return call == 0 ? fake->first : call == 1 ? fake->second : fake->later;
}
#endif

static git_env_snapshot_t save_git_env(void) {
    git_env_snapshot_t snapshot = {0};
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_CONFIG_HOME");
    snapshot.home = home ? cbm_strdup(home) : NULL;
    snapshot.xdg_config_home = xdg ? cbm_strdup(xdg) : NULL;
    return snapshot;
}

static void restore_git_env(git_env_snapshot_t *snapshot) {
    if (snapshot->home) {
        cbm_setenv("HOME", snapshot->home, 1);
        free(snapshot->home);
    } else {
        cbm_unsetenv("HOME");
    }

    if (snapshot->xdg_config_home) {
        cbm_setenv("XDG_CONFIG_HOME", snapshot->xdg_config_home, 1);
        free(snapshot->xdg_config_home);
    } else {
        cbm_unsetenv("XDG_CONFIG_HOME");
    }
}

static bool discover_has_rel_path(const cbm_file_info_t *files, int count, const char *rel_path) {
    for (int i = 0; i < count; i++) {
        if (strcmp(files[i].rel_path, rel_path) == 0) {
            return true;
        }
    }
    return false;
}

/* ── Directory skip (always skipped) ───────────────────────────── */

TEST(skip_git) {
    ASSERT_TRUE(cbm_should_skip_dir(".git", CBM_MODE_FULL));
    PASS();
}
TEST(skip_node_modules) {
    ASSERT_TRUE(cbm_should_skip_dir("node_modules", CBM_MODE_FULL));
    PASS();
}
TEST(skip_pycache) {
    ASSERT_TRUE(cbm_should_skip_dir("__pycache__", CBM_MODE_FULL));
    PASS();
}
TEST(skip_venv) {
    ASSERT_TRUE(cbm_should_skip_dir("venv", CBM_MODE_FULL));
    PASS();
}
TEST(skip_dist) {
    ASSERT_TRUE(cbm_should_skip_dir("dist", CBM_MODE_FULL));
    PASS();
}
TEST(skip_target) {
    ASSERT_TRUE(cbm_should_skip_dir("target", CBM_MODE_FULL));
    PASS();
}
TEST(skip_vendor) {
    ASSERT_TRUE(cbm_should_skip_dir("vendor", CBM_MODE_FULL));
    PASS();
}
TEST(skip_vendored) {
    ASSERT_TRUE(cbm_should_skip_dir("vendored", CBM_MODE_FULL));
    PASS();
}
TEST(skip_terraform) {
    ASSERT_TRUE(cbm_should_skip_dir(".terraform", CBM_MODE_FULL));
    PASS();
}
TEST(skip_coverage) {
    ASSERT_TRUE(cbm_should_skip_dir("coverage", CBM_MODE_FULL));
    PASS();
}
TEST(skip_idea) {
    ASSERT_TRUE(cbm_should_skip_dir(".idea", CBM_MODE_FULL));
    PASS();
}
TEST(skip_claude) {
    ASSERT_TRUE(cbm_should_skip_dir(".claude", CBM_MODE_FULL));
    PASS();
}

/* Not skipped in full mode */
TEST(no_skip_src) {
    ASSERT_FALSE(cbm_should_skip_dir("src", CBM_MODE_FULL));
    PASS();
}
TEST(no_skip_lib) {
    ASSERT_FALSE(cbm_should_skip_dir("lib", CBM_MODE_FULL));
    PASS();
}
TEST(no_skip_docs_full) {
    ASSERT_FALSE(cbm_should_skip_dir("docs", CBM_MODE_FULL));
    PASS();
}
TEST(no_skip_test_full) {
    ASSERT_FALSE(cbm_should_skip_dir("__tests__", CBM_MODE_FULL));
    PASS();
}

/* Fast mode additional skips */
TEST(skip_fast_docs) {
    ASSERT_TRUE(cbm_should_skip_dir("docs", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_examples) {
    ASSERT_TRUE(cbm_should_skip_dir("examples", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_tests) {
    ASSERT_TRUE(cbm_should_skip_dir("__tests__", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_fixtures) {
    ASSERT_TRUE(cbm_should_skip_dir("fixtures", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_testdata) {
    ASSERT_TRUE(cbm_should_skip_dir("testdata", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_generated) {
    ASSERT_TRUE(cbm_should_skip_dir("generated", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_assets) {
    ASSERT_TRUE(cbm_should_skip_dir("assets", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_3rdparty) {
    ASSERT_TRUE(cbm_should_skip_dir("third_party", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_e2e) {
    ASSERT_TRUE(cbm_should_skip_dir("e2e", CBM_MODE_FAST));
    PASS();
}
TEST(no_skip_fast_external) {
    ASSERT_FALSE(cbm_should_skip_dir("external", CBM_MODE_FAST));
    ASSERT_FALSE(cbm_should_skip_dir("external", CBM_MODE_MODERATE));
    ASSERT_FALSE(cbm_should_skip_dir("shop-external-api", CBM_MODE_FAST));
    PASS();
}

/* ── Suffix filters ────────────────────────────────────────────── */

TEST(suffix_pyc) {
    ASSERT_TRUE(cbm_has_ignored_suffix("module.pyc", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_o) {
    ASSERT_TRUE(cbm_has_ignored_suffix("main.o", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_so) {
    ASSERT_TRUE(cbm_has_ignored_suffix("lib.so", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_png) {
    ASSERT_TRUE(cbm_has_ignored_suffix("icon.png", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_jpg) {
    ASSERT_TRUE(cbm_has_ignored_suffix("photo.jpg", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_wasm) {
    ASSERT_TRUE(cbm_has_ignored_suffix("app.wasm", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_db) {
    ASSERT_TRUE(cbm_has_ignored_suffix("data.db", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_sqlite) {
    ASSERT_TRUE(cbm_has_ignored_suffix("store.sqlite3", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_tmp) {
    ASSERT_TRUE(cbm_has_ignored_suffix("file.tmp", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_tilde) {
    ASSERT_TRUE(cbm_has_ignored_suffix("file~", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_pickle) {
    /* .pkl also names Pkl source; the content classifier rejects binary caches. */
    ASSERT_FALSE(cbm_has_ignored_suffix("cache.pkl", CBM_MODE_FULL));
    ASSERT_TRUE(cbm_has_ignored_suffix("cache.pickle", CBM_MODE_FULL));
    PASS();
}

/* Not ignored */
TEST(suffix_go) {
    ASSERT_FALSE(cbm_has_ignored_suffix("main.go", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_py) {
    ASSERT_FALSE(cbm_has_ignored_suffix("app.py", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_c) {
    ASSERT_FALSE(cbm_has_ignored_suffix("lib.c", CBM_MODE_FULL));
    PASS();
}

/* Fast mode additional suffixes */
TEST(suffix_fast_zip) {
    ASSERT_TRUE(cbm_has_ignored_suffix("archive.zip", CBM_MODE_FAST));
    PASS();
}
TEST(suffix_fast_pdf) {
    ASSERT_TRUE(cbm_has_ignored_suffix("manual.pdf", CBM_MODE_FAST));
    PASS();
}
TEST(suffix_fast_mp3) {
    ASSERT_TRUE(cbm_has_ignored_suffix("sound.mp3", CBM_MODE_FAST));
    PASS();
}
TEST(suffix_fast_pem) {
    ASSERT_TRUE(cbm_has_ignored_suffix("cert.pem", CBM_MODE_FAST));
    PASS();
}

/* ── Filename skip (fast mode) ─────────────────────────────────── */

TEST(fn_skip_license) {
    ASSERT_TRUE(cbm_should_skip_filename("LICENSE", CBM_MODE_FAST));
    PASS();
}
TEST(fn_skip_changelog) {
    ASSERT_TRUE(cbm_should_skip_filename("CHANGELOG.md", CBM_MODE_FAST));
    PASS();
}
TEST(fn_skip_gosum) {
    ASSERT_TRUE(cbm_should_skip_filename("go.sum", CBM_MODE_FAST));
    PASS();
}
TEST(fn_skip_yarnlock) {
    ASSERT_TRUE(cbm_should_skip_filename("yarn.lock", CBM_MODE_FAST));
    PASS();
}
TEST(fn_skip_pkglock) {
    ASSERT_TRUE(cbm_should_skip_filename("package-lock.json", CBM_MODE_FAST));
    PASS();
}

/* Not skipped in full mode */
TEST(fn_no_skip_license_full) {
    ASSERT_FALSE(cbm_should_skip_filename("LICENSE", CBM_MODE_FULL));
    PASS();
}

/* ── Fast mode patterns ────────────────────────────────────────── */

TEST(pattern_dts) {
    ASSERT_TRUE(cbm_matches_fast_pattern("types.d.ts", CBM_MODE_FAST));
    PASS();
}
TEST(pattern_pbgo) {
    ASSERT_TRUE(cbm_matches_fast_pattern("service.pb.go", CBM_MODE_FAST));
    PASS();
}
TEST(pattern_pb2py) {
    ASSERT_TRUE(cbm_matches_fast_pattern("api_pb2.py", CBM_MODE_FAST));
    PASS();
}
TEST(pattern_mock) {
    ASSERT_TRUE(cbm_matches_fast_pattern("mock_service.go", CBM_MODE_FAST));
    PASS();
}
TEST(pattern_test_dot) {
    ASSERT_TRUE(cbm_matches_fast_pattern("App.test.js", CBM_MODE_FAST));
    PASS();
}
TEST(pattern_spec) {
    ASSERT_TRUE(cbm_matches_fast_pattern("App.spec.ts", CBM_MODE_FAST));
    PASS();
}
TEST(pattern_stories) {
    ASSERT_TRUE(cbm_matches_fast_pattern("Button.stories.tsx", CBM_MODE_FAST));
    PASS();
}

/* Not matched in full mode */
TEST(pattern_dts_full) {
    ASSERT_FALSE(cbm_matches_fast_pattern("types.d.ts", CBM_MODE_FULL));
    PASS();
}

/* ── File discovery (integration) — cross-platform via test_helpers.h ── */

/* A custom CBM_CACHE_DIR may legitimately sit inside a repository — tests do it
 * routinely. Walking into it would pull every other project's graph database into
 * this project's file list, so the walk prunes it by absolute path. */
TEST(discover_prunes_the_cache_tree) {
    char *base = th_mktempdir("cbm_disc_cache");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "src/main.go"), "package main\n");
    /* Source-looking files inside the cache must not be discovered. */
    th_write_file(TH_PATH(base, "cache/other_project/leaked.go"), "package leaked\n");

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    char cache_dir[1024];
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", base);
    cbm_setenv("CBM_CACHE_DIR", cache_dir, 1);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);

    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }

    ASSERT_EQ(rc, 0);
    for (int i = 0; i < count; i++) {
        ASSERT(strstr(files[i].rel_path, "leaked.go") == NULL);
    }
    ASSERT_EQ(count, 1); /* only src/main.go */
    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_simple) {
    char *base = th_mktempdir("cbm_disc_simple");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "src/main.go"), "package main\n");
    th_write_file(TH_PATH(base, "src/app.py"), "print(1)\n");
    th_write_file(TH_PATH(base, "src/icon.png"), "binary\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2); /* main.go + app.py, not icon.png */

    bool found_go = false, found_py = false;
    for (int i = 0; i < count; i++) {
        if (files[i].language == CBM_LANG_GO)
            found_go = true;
        if (files[i].language == CBM_LANG_PYTHON)
            found_py = true;
    }
    ASSERT_TRUE(found_go);
    ASSERT_TRUE(found_py);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* The files come by the bytes of their relative path, whatever order the
 * directories are listed in: '/' sorts before every letter (a backslash
 * between the parts would put a/x.c after aB.c), capitals before small
 * letters, and bytes above ASCII last. */
TEST(discover_lists_files_by_path_bytes) {
    static const char *const want[] = {"Z.c", "a-b.c", "a.c",     "a/x.c",
                                       "aB.c", "b.c",  "b/c/d.c", "\xc3\xa9.c"};
    enum { WANT = sizeof(want) / sizeof(want[0]) };
    char *base = th_mktempdir("cbm_disc_order");
    ASSERT(base != NULL);
    for (int i = 0; i < WANT; i++) {
        th_write_file(TH_PATH(base, want[i]), "int x;\n");
    }
    int wrong = 0;
    for (uint32_t seed = 0; seed < 4; seed++) {
        cbm_discover_opts_t opts = {0};
        cbm_file_info_t *files = NULL;
        int count = 0;
        cbm_discover_set_shuffle_for_testing(seed);
        int rc = cbm_discover(base, &opts, &files, &count);
        cbm_discover_set_shuffle_for_testing(0);
        if (rc != 0 || count != WANT) {
            printf("  order %u: rc %d, %d files\n", seed, rc, count);
            wrong++;
        }
        for (int i = 0; rc == 0 && count == WANT && i < count; i++) {
            if (strcmp(files[i].rel_path, want[i]) != 0) {
                printf("  order %u: %s at %d, want %s\n", seed, files[i].rel_path, i, want[i]);
                wrong++;
            }
        }
        cbm_discover_free(files, count);
    }
    th_cleanup(base);
    ASSERT_EQ(wrong, 0);
    PASS();
}

/* A directory with more immediate subdirectories than the walk stack's
 * initial capacity must still be fully discovered — dotnet/runtime's
 * src/tests/JIT/Regression/JitBlue holds 855 sibling dirs and made the whole
 * pipeline hard-fail with files=0 (walk_push_subdir treated the fixed cap as
 * a hard error instead of growing). */
TEST(discover_wide_sibling_fanout_exceeds_initial_walk_stack) {
    char *base = th_mktempdir("cbm_disc_wide");
    ASSERT(base != NULL);

    enum { WIDE_SIBLINGS = 600 };
    for (int i = 0; i < WIDE_SIBLINGS; i++) {
        char rel[64];
        (void)snprintf(rel, sizeof(rel), "wide/d%03d/f.py", i);
        th_write_file(TH_PATH(base, rel), "x = 1\n");
    }

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, WIDE_SIBLINGS);
    for (int i = 1; i < count; i++)
        ASSERT_LT(strcmp(files[i - 1].rel_path, files[i].rel_path), 0);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

#if defined(_WIN32) || defined(__linux__)
static bool discover_make_deep_dir(char *path, const char *base, size_t length) {
    size_t end = strlen(base);
    if (end >= length) {
        return false;
    }
    enum { SEGMENT_LENGTH = 126 };
    memcpy(path, base, end);
    while (end < length) {
        path[end++] = '/';
        size_t remaining = length - end;
        size_t segment = remaining <= SEGMENT_LENGTH + 1 ? remaining : SEGMENT_LENGTH;
        memset(path + end, 'd', segment);
        end += segment;
    }
    path[end] = '\0';
    return cbm_mkdir_p(path, 0700);
}

/* The fixture has already created the parent directories. */
static bool discover_write_fixture_file(const char *path, const char *text) {
    FILE *file = cbm_fopen(path, "wb");
    if (!file) {
        return false;
    }
    int written = fputs(text, file);
    return fclose(file) == 0 && written >= 0;
}

static int discover_expect_one_file(const char *root, const char *path) {
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    cbm_discover_status_t status = cbm_discover(root, &opts, &files, &count);
    bool exact = files && count == 1 && strcmp(files[0].path, path) == 0;
    cbm_discover_free(files, count);
    ASSERT_EQ(status, CBM_DISCOVER_OK);
    ASSERT_TRUE(exact);
    return 0;
}
#endif

#ifdef _WIN32
static int discover_write_deep_sources(char *path, size_t size) {
    const struct {
        const char *name;
        const char *text;
    } entries[] = {{"/.gitignore", "/ignored.py\n"},
                   {"/conf.py", "source_suffix = '.docrst'\n"},
                   {"/ignored.py", "ignored = 0\n"},
                   {"/value.docrst", "Long absolute path\n==================\n"}};
    size_t len = strlen(path);
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        int written = snprintf(path + len, size - len, "%s", entries[i].name);
        ASSERT_TRUE(written > 0 && (size_t)written < size - len);
        ASSERT_TRUE(discover_write_fixture_file(path, entries[i].text));
    }
    return 0;
}

static int discover_check_deep_sources(const char *root, const char *path) {
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    cbm_discover_status_t status = cbm_discover(root, &opts, &files, &count);
    const char *relative = path + strlen(root) + 1;
    bool exact_path_found = false;
    for (int i = 0; i < count; i++) {
        exact_path_found |= strcmp(files[i].path, path) == 0 &&
                            strcmp(files[i].rel_path, relative) == 0 &&
                            files[i].language == CBM_LANG_RST;
    }
    cbm_file_hash_t *manifest = NULL;
    int input_count = 0;
    int manifest_rc = cbm_pipeline_build_semantic_manifest(
        NULL, "long-path", root, files, count, NULL, 0, NULL, NULL, &manifest, &input_count);
    cbm_pipeline_free_semantic_manifest(manifest, input_count);
    cbm_discover_free(files, count);
    int bounded_count = -1;
    cbm_discover_status_t bounded = cbm_discover_count_bounded(root, &opts, 2, 0, &bounded_count);
    ASSERT_EQ(status, CBM_DISCOVER_OK);
    ASSERT_TRUE(exact_path_found);
    ASSERT_EQ(manifest_rc, 0);
    ASSERT_EQ(count, 2); /* conf.py and the configured reST suffix */
    ASSERT_EQ(bounded, CBM_DISCOVER_OK);
    ASSERT_EQ(bounded_count, count);
    return 0;
}

static int discover_check_deep_gitlink(const char *root, const char *path) {
    ASSERT_TRUE(discover_write_fixture_file(path, "gitdir: ../worktrees/linked\n"));
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int status = cbm_discover(root, &opts, &files, &count);
    cbm_discover_free(files, count);
    int linked_count = -1;
    cbm_discover_status_t linked = cbm_discover_count_bounded(root, &opts, 2, 0, &linked_count);
    ASSERT_EQ(cbm_unlink(path), 0);
    ASSERT_EQ(status, CBM_DISCOVER_ERROR);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(linked, CBM_DISCOVER_ERROR);
    ASSERT_EQ(linked_count, -1);
    return 0;
}

static int discover_check_deep_tracked(const char *root, const char *path) {
    /* Git for Windows can read such an index but its own directory walk fails here. */
    ASSERT_EQ(disc_git(root, "init", "-q", "--object-format=sha1"), 0);
    ASSERT_EQ(disc_git(root, "update-index", "--add", "--cacheinfo", "100644",
                       "e69de29bb2d1d6434b8b29ae775ad8c2e48c5391", path + strlen(root) + 1),
              0);
    return discover_expect_one_file(root, path);
}
#endif

TEST(discover_absolute_path_boundaries) {
#if !defined(_WIN32) && !defined(__linux__)
    SKIP_PLATFORM("Windows extended paths and Linux PATH_MAX");
#else
    char *base = th_mktempdir("cbm_disc_long");
    ASSERT_NOT_NULL(base);
    char root[CBM_SZ_512];
    char root_segment[CBM_SZ_64];
    memset(root_segment, 'r', sizeof(root_segment) - 1);
    root_segment[sizeof(root_segment) - 1] = '\0';
    int written = snprintf(root, sizeof(root), "%s/%s", base, root_segment);
    ASSERT_TRUE(written > 0 && (size_t)written < sizeof(root));
#ifdef _WIN32
    enum { DIRECTORY_LENGTH = CBM_SZ_4K + 24 };
#else
    enum { DIRECTORY_LENGTH = CBM_SZ_4K - sizeof("/x.c") };
#endif
    char path[DIRECTORY_LENGTH + CBM_SZ_32];
    ASSERT_TRUE(discover_make_deep_dir(path, root, DIRECTORY_LENGTH));
#ifdef _WIN32
    ASSERT_EQ(discover_write_deep_sources(path, sizeof(path)), 0);
    ASSERT_TRUE(strlen(path + (size_t)written + 1) < CBM_SZ_4K);
    int sources = discover_check_deep_sources(root, path);
    memcpy(path + DIRECTORY_LENGTH, "/.git", sizeof("/.git"));
    int linked = discover_check_deep_gitlink(root, path);
    memcpy(path + DIRECTORY_LENGTH, "/conf.py", sizeof("/conf.py"));
    int tracked = discover_check_deep_tracked(root, path);
    bool ok = sources == 0 && linked == 0 && tracked == 0;
#else
    /* The file fits even though the speculative .git and .gitignore paths do not. */
    memcpy(path + DIRECTORY_LENGTH, "/x.c", sizeof("/x.c"));
    ASSERT_TRUE(discover_write_fixture_file(path, "int x;\n"));
    bool ok = discover_expect_one_file(root, path) == 0;
#endif
    ASSERT_EQ(th_rmtree(base), 0);
    ASSERT_TRUE(ok);
    PASS();
#endif
}

#ifdef _WIN32
TEST(discover_windows_deep_root_ignore_files) {
    char *base = th_mktempdir("cbm_disc_long_ignore");
    ASSERT_NOT_NULL(base);
    /* The root and its .git marker fit the Git reader's path limit. */
    enum { ROOT_LENGTH = CBM_SZ_4K - sizeof("/.git") };
    char root[ROOT_LENGTH + 1];
    ASSERT_TRUE(discover_make_deep_dir(root, base, ROOT_LENGTH));
    char path[ROOT_LENGTH + sizeof("/.cbmignore")];
    memcpy(path, root, ROOT_LENGTH);
    memcpy(path + ROOT_LENGTH, "/.gitignore", sizeof("/.gitignore"));
    bool ready = discover_write_fixture_file(path, "/g.py\n");
    memcpy(path + ROOT_LENGTH, "/.cbmignore", sizeof("/.cbmignore"));
    ready &= discover_write_fixture_file(path, "/c.py\n");
    memcpy(path + ROOT_LENGTH, "/g.py", sizeof("/g.py"));
    ready &= discover_write_fixture_file(path, "g = 1\n");
    memcpy(path + ROOT_LENGTH, "/c.py", sizeof("/c.py"));
    ready &= discover_write_fixture_file(path, "c = 1\n");
    memcpy(path + ROOT_LENGTH, "/k.py", sizeof("/k.py"));
    ready &= discover_write_fixture_file(path, "k = 1\n");
    ASSERT_TRUE(ready);
    int status = discover_expect_one_file(root, path);
    int count = -1;
    cbm_discover_status_t bounded = cbm_discover_count_bounded(root, NULL, 1, 0, &count);
    ASSERT_EQ(th_rmtree(base), 0);
    ASSERT_EQ(status, 0);
    ASSERT_EQ(bounded, CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    PASS();
}

TEST(discover_windows_deep_root_git_marker) {
    char *base = th_mktempdir("cbm_disc_long_root");
    ASSERT_NOT_NULL(base);
    /* Truncating the appended /.git to 4 KiB here leaves the root directory. */
    enum { ROOT_LENGTH = CBM_SZ_4K - 2 };
    char root[ROOT_LENGTH + 1];
    ASSERT_TRUE(discover_make_deep_dir(root, base, ROOT_LENGTH));
    char path[ROOT_LENGTH + sizeof("/.git")];
    memcpy(path, root, ROOT_LENGTH);
    memcpy(path + ROOT_LENGTH, "/x.c", sizeof("/x.c"));
    ASSERT_TRUE(discover_write_fixture_file(path, "int x;\n"));
    int discover_rc = discover_expect_one_file(root, path);
    int count = -1;
    cbm_discover_status_t bounded = cbm_discover_count_bounded(root, NULL, 1, 0, &count);
    memcpy(path + ROOT_LENGTH, "/.git", sizeof("/.git"));
    int gitlink_rc = discover_check_deep_gitlink(root, path);
    ASSERT_EQ(th_rmtree(base), 0);
    ASSERT_EQ(discover_rc, 0);
    ASSERT_EQ(bounded, CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(gitlink_rc, 0);
    PASS();
}
#endif

TEST(discover_bounded_count_is_allocation_free_and_limit_exact) {
    char *base = th_mktempdir("cbm_disc_bounded");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "src/first.c"), "int first;\n");
    th_write_file(TH_PATH(base, "src/second.py"), "second = 2\n");
    th_write_file(TH_PATH(base, "src/ignored.png"), "not source\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    int limited_count = -1;
    cbm_discover_status_t limited =
        cbm_discover_count_bounded(base, &opts, 1, cbm_now_ms() + 2000, &limited_count);
    int exact_count = -1;
    cbm_discover_status_t exact =
        cbm_discover_count_bounded(base, &opts, 2, cbm_now_ms() + 2000, &exact_count);

    th_cleanup(base);
    ASSERT_EQ(limited, CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT_EQ(limited_count, 1);
    ASSERT_EQ(exact, CBM_DISCOVER_OK);
    ASSERT_EQ(exact_count, 2);
    PASS();
}

TEST(discover_bounded_count_fails_closed_after_deadline) {
    char *base = th_mktempdir("cbm_disc_deadline");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "source.c"), "int source;\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    int count = 99;
    cbm_discover_status_t status = cbm_discover_count_bounded(base, &opts, 100, 1, &count);

    th_cleanup(base);
    ASSERT_EQ(status, CBM_DISCOVER_ERROR);
    ASSERT_EQ(count, -1);
    PASS();
}

TEST(discover_temporary_path_uses_component_boundaries) {
    ASSERT_FALSE(cbm_discover_is_temporary_path(NULL));
    ASSERT_FALSE(cbm_discover_is_temporary_path(""));
    ASSERT_FALSE(cbm_discover_is_temporary_path("/tmp/temp/proj.tmp-data/.tmpfiles/"));
    ASSERT_TRUE(cbm_discover_is_temporary_path(".tmp"));
    ASSERT_TRUE(cbm_discover_is_temporary_path("project//.tmp-run/source/"));
#ifdef _WIN32
    ASSERT_TRUE(cbm_discover_is_temporary_path("C:.TMP-run"));
    ASSERT_TRUE(cbm_discover_is_temporary_path("C:\\project/.TmP-run\\source/"));
    ASSERT_FALSE(cbm_discover_is_temporary_path("C:\\Users\\user\\Temp\\repo"));
#else
    ASSERT_FALSE(cbm_discover_is_temporary_path("project/.TMP-run/source"));
    ASSERT_FALSE(cbm_discover_is_temporary_path("project\\.tmp-run/source"));
#endif
    PASS();
}

TEST(discover_temporary_dirs_are_opt_in_for_source_files) {
    char *base = th_mktempdir("cbm_disc_temp_dirs");
    ASSERT_NOT_NULL(base);
    ASSERT_EQ(th_write_file(TH_PATH(base, ".cbmignore"), "!.tmp/\n!.tmp-*/\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "src/keep.c"), "int keep;\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "src/.tmp-file.c"), "int keep_dotted;\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "src/.tmp-run/other.c"), "int other;\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, ".tmp/another.c"), "int another;\n"), 0);

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 4);
    cbm_discover_free(files, count);

    opts.exclude_temporary_dirs = true;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/keep.c"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/.tmp-file.c"));
    cbm_discover_free(files, count);
    ASSERT_EQ(cbm_discover_count_bounded(base, &opts, 2, 0, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 2);

    th_cleanup(base);
    PASS();
}

TEST(discover_git_roots_prunes_temporary_subtrees_and_roots) {
    char *base = th_mktempdir("cbm_git_roots_temp_dirs");
    ASSERT_NOT_NULL(base);
    ASSERT_EQ(th_write_file(TH_PATH(base, ".cbmignore"), "!.tmp/\n!.tmp-*/\n"), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "group/.tmp-files/repo/.git")), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "group/.tmp-files/.gitignore")), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, ".tmp/repo/.git")), 0);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "group/.git")), 0); /* stale parent marker */
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, "group/.tmpfiles/normal")), 0);
    ASSERT_EQ(disc_git(TH_PATH(base, "group/.tmpfiles/normal"), "init", "-q"), 0);

    char **roots = NULL;
    int count = -1;
    ASSERT_EQ(cbm_discover_git_roots(base, NULL, 0, NULL, NULL, &roots, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    char normal[4096];
    ASSERT_TRUE(
        cbm_canonical_path(TH_PATH(base, "group/.tmpfiles/normal"), normal, sizeof(normal)));
    cbm_normalize_path_sep(normal);
    ASSERT_EQ(strcmp(roots[0], normal), 0);
    cbm_discover_free_excluded(roots, count);

    const char *temporary_repo = TH_PATH(base, "group/.tmp-files/repo");
    ASSERT_EQ(cbm_discover_git_roots(temporary_repo, NULL, 0, NULL, NULL, &roots, &count),
              CBM_DISCOVER_OK);
    ASSERT_EQ(count, 0);
    ASSERT(roots == NULL);

    th_cleanup(base);
    PASS();
}

TEST(discover_git_roots_reuses_filters_and_stops_at_repositories) {
    char *base = th_mktempdir("cbm_git_roots");
    ASSERT(base != NULL);
    th_mkdir_p(TH_PATH(base, "one/.git"));
    ASSERT_EQ(disc_git(TH_PATH(base, "one"), "init", "-q"), 0);
    th_mkdir_p(TH_PATH(base, "one/nested/.git"));
    ASSERT_EQ(disc_git(TH_PATH(base, "one/nested"), "init", "-q"), 0);
    th_write_file(TH_PATH(base, "group/two/.git"), "gitdir: ../../one/.git\n");
    th_write_file(TH_PATH(base, ".gitignore"), "root_ignored/\n");
    th_write_file(TH_PATH(base, "group/.gitignore"), "ignored/\n");
    th_write_file(TH_PATH(base, "group/deep/.gitignore"), "blocked/\n");
    th_write_file(TH_PATH(base, ".cbmignore"), "private/\n!vendor/\n");
    const char *excluded[] = {"root_ignored", "group/ignored", "group/deep/blocked", "private",
                              "node_modules", ".worktrees",    ".codebase-memory"};
    for (size_t i = 0; i < sizeof(excluded) / sizeof(excluded[0]); i++) {
        char rel[128];
        snprintf(rel, sizeof(rel), "%s/repo/.git", excluded[i]);
        char anchor[4096];
        snprintf(anchor, sizeof(anchor), "gitdir: %s/one/.git\n", base);
        ASSERT_EQ(th_write_file(TH_PATH(base, rel), anchor), 0);
    }
    th_mkdir_p(TH_PATH(base, "vendor/.git"));
    ASSERT_EQ(disc_git(TH_PATH(base, "vendor"), "init", "-q"), 0);
    th_write_file(TH_PATH(base, "loose/source.c"), "int unrelated;\n");
#ifndef _WIN32
    char link[512];
    snprintf(link, sizeof(link), "%s/link", base);
    ASSERT_EQ(symlink(TH_PATH(base, "one"), link), 0);
#endif

    char **roots = NULL;
    int count = -1;
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    ASSERT_EQ(cbm_discover_git_roots(base, &opts, cbm_now_ms() + 5000, NULL, NULL, &roots, &count),
              CBM_DISCOVER_OK);
    ASSERT_EQ(count, 3);
    const char *expected[] = {"one", "group/two", "vendor"};
    for (int i = 0; i < count; i++) {
        char absolute[4096];
        ASSERT_TRUE(cbm_canonical_path(TH_PATH(base, expected[i]), absolute, sizeof(absolute)));
        cbm_normalize_path_sep(absolute);
        bool found = false;
        for (int j = 0; j < count; j++) {
            found = found || strcmp(roots[j], absolute) == 0;
        }
        ASSERT_TRUE(found);
    }
    cbm_discover_free_excluded(roots, count);

    /* An explicit ignore file uses the same overrides as source discovery. */
    th_write_file(TH_PATH(base, "custom.ignore"), "one/\ngroup/\nprivate/\n");
    opts.ignore_file = TH_PATH(base, "custom.ignore");
    ASSERT_EQ(cbm_discover_git_roots(base, &opts, 0, NULL, NULL, &roots, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 0);
    cbm_discover_free_excluded(roots, count);
    th_cleanup(base);
    PASS();
}

static bool cancel_git_root_discovery(void *context) {
    int *checks = context;
    return ++*checks >= 5;
}

TEST(discover_git_roots_empty_and_incomplete_results) {
    char *base = th_mktempdir("cbm_git_roots_fail");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "loose/source.c"), "int unrelated;\n");
    char **roots = NULL;
    int count = -1;
    ASSERT_EQ(cbm_discover_git_roots(base, NULL, 0, NULL, NULL, &roots, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 0);
    ASSERT(roots == NULL);

    th_mkdir_p(TH_PATH(base, "one/.git"));
    int checks = 0;
    ASSERT_EQ(
        cbm_discover_git_roots(base, NULL, 0, cancel_git_root_discovery, &checks, &roots, &count),
        CBM_DISCOVER_ERROR);
    ASSERT(checks >= 5);
    ASSERT(roots == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(cbm_discover_git_roots(base, NULL, 1, NULL, NULL, &roots, &count),
              CBM_DISCOVER_ERROR);
    ASSERT(roots == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(cbm_discover_git_roots(TH_PATH(base, "missing"), NULL, 0, NULL, NULL, &roots, &count),
              CBM_DISCOVER_ERROR);
    ASSERT(roots == NULL);
    ASSERT_EQ(count, 0);

#ifndef _WIN32
    /* Unreadable/symlinked rules must not silently remove an existing root. */
    th_write_file(TH_PATH(base, "rules"), "!vendor/\n");
    char ignore_link[512];
    snprintf(ignore_link, sizeof(ignore_link), "%s/.cbmignore", base);
    ASSERT_EQ(symlink(TH_PATH(base, "rules"), ignore_link), 0);
    ASSERT_EQ(cbm_discover_git_roots(base, NULL, 0, NULL, NULL, &roots, &count),
              CBM_DISCOVER_ERROR);
    ASSERT(roots == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(unlink(ignore_link), 0);
#endif

    /* A malformed ignore control path cannot turn a failed scan into an empty set. */
    th_mkdir_p(TH_PATH(base, "loose/.gitignore"));
    ASSERT_EQ(cbm_discover_git_roots(base, NULL, 0, NULL, NULL, &roots, &count),
              CBM_DISCOVER_ERROR);
    ASSERT(roots == NULL);
    ASSERT_EQ(count, 0);
    th_cleanup(base);
    PASS();
}

TEST(discover_git_roots_limit_discards_partial_results) {
    char *base = th_mktempdir("cbm_git_roots_limit");
    ASSERT(base != NULL);
    ASSERT_EQ(th_mkdir_p(TH_PATH(base, ".tmp-git")), 0);
    ASSERT_EQ(disc_git(TH_PATH(base, ".tmp-git"), "init", "-q"), 0);
    for (int i = 0; i < 1025; i++) {
        char rel[64];
        snprintf(rel, sizeof(rel), "repo%04d/.git", i);
        ASSERT_EQ(th_write_file(TH_PATH(base, rel), "gitdir: ../.tmp-git/.git\n"), 0);
    }
    char **roots = NULL;
    int count = -1;
    ASSERT_EQ(cbm_discover_git_roots(base, NULL, 0, NULL, NULL, &roots, &count),
              CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT(roots == NULL);
    ASSERT_EQ(count, 0);
    th_cleanup(base);
    PASS();
}

/* The allocation-free bounded count must apply the same shebang fallback as
 * full discovery (issue #1199): extensionless scripts count, extensionless
 * plain text does not, and the limit boundary stays exact over that mix. */
TEST(discover_bounded_count_matches_shebang_discovery) {
    char *base = th_mktempdir("cbm_disc_bounded_sb");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "keep.c"), "int keep;\n");
    th_write_file(TH_PATH(base, "bin/build"), "#!/usr/bin/env python3\nprint(1)\n");
    th_write_file(TH_PATH(base, "bin/deploy"), "#!/bin/bash\necho hi\n");
    th_write_file(TH_PATH(base, "bin/notes"), "just some plain text\nno shebang here\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int full_rc = cbm_discover(base, &opts, &files, &count);
    bool has_build = discover_has_rel_path(files, count, "bin/build");
    bool has_deploy = discover_has_rel_path(files, count, "bin/deploy");
    bool has_notes = discover_has_rel_path(files, count, "bin/notes");
    cbm_discover_free(files, count);

    int exact_count = -1;
    cbm_discover_status_t exact =
        cbm_discover_count_bounded(base, &opts, 3, cbm_now_ms() + 2000, &exact_count);
    int limited_count = -1;
    cbm_discover_status_t limited =
        cbm_discover_count_bounded(base, &opts, 2, cbm_now_ms() + 2000, &limited_count);

    th_cleanup(base);

    ASSERT_EQ(full_rc, 0);
    ASSERT_TRUE(has_build);
    ASSERT_TRUE(has_deploy);
    ASSERT_FALSE(has_notes);
    ASSERT_EQ(count, 3);
    ASSERT_EQ(exact, CBM_DISCOVER_OK);
    ASSERT_EQ(exact_count, 3);
    ASSERT_EQ(limited, CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT_EQ(limited_count, 2);
    PASS();
}

TEST(discover_resource_policy_off_matches_legacy_discovery) {
    char *base = th_mktempdir("cbm_disc_policy_off");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "src/first.c"), "int first;\n");
    th_write_file(TH_PATH(base, "src/second.py"), "second = 2\n");
    th_write_file(TH_PATH(base, "src/ignored.png"), "not source\n");

    cbm_file_info_t *legacy_files = NULL;
    int legacy_count = 0;
    cbm_discover_opts_t legacy_opts = {.mode = CBM_MODE_FULL};
    ASSERT_EQ(cbm_discover(base, &legacy_opts, &legacy_files, &legacy_count), CBM_DISCOVER_OK);

    cbm_index_resource_policy_t policy;
    cbm_index_policy_init(&policy);
    cbm_index_resource_violation_t violation = {0};
    cbm_file_info_t *policy_files = NULL;
    int policy_count = 0;
    cbm_discover_opts_t policy_opts = {
        .mode = CBM_MODE_FULL,
        .resource_policy = &policy,
        .resource_violation = &violation,
    };
    cbm_discover_status_t status = cbm_discover(base, &policy_opts, &policy_files, &policy_count);

    ASSERT_EQ(status, CBM_DISCOVER_OK);
    ASSERT_EQ(policy_count, legacy_count);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_NONE);
    for (int index = 0; index < legacy_count; index++) {
        ASSERT_STR_EQ(policy_files[index].rel_path, legacy_files[index].rel_path);
        ASSERT_EQ(policy_files[index].size, legacy_files[index].size);
    }

    cbm_discover_free(legacy_files, legacy_count);
    cbm_discover_free(policy_files, policy_count);
    th_cleanup(base);
    PASS();
}

TEST(discover_resource_file_limit_is_exact_and_counts_only_accepted_sources) {
    char *base = th_mktempdir("cbm_disc_policy_files");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, ".gitignore"), "ignored.c\n");
    th_write_file(TH_PATH(base, "accepted.c"), "int accepted;\n");
    th_write_file(TH_PATH(base, "ignored.c"), "int ignored;\n");
    th_write_file(TH_PATH(base, "unsupported.png"), "not source\n");

    cbm_index_resource_policy_t policy;
    cbm_index_policy_init(&policy);
    policy.max_files = (cbm_index_limit_u64_t){.enabled = true, .value = 1};
    cbm_index_resource_violation_t violation = {0};
    cbm_discover_opts_t opts = {
        .mode = CBM_MODE_FULL,
        .resource_policy = &policy,
        .resource_violation = &violation,
    };
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_NONE);
    cbm_discover_free(files, count);

    th_write_file(TH_PATH(base, "second.py"), "second = 2\n");
    files = NULL;
    count = 99;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT(files == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_FILES);
    ASSERT_EQ(violation.observed, 2);
    ASSERT_EQ(violation.limit, 1);

    th_cleanup(base);
    PASS();
}

TEST(discover_resource_source_bytes_allows_equality_and_rejects_one_more_byte) {
    char *base = th_mktempdir("cbm_disc_policy_bytes");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "exact.c"), "1234567");

    cbm_index_resource_policy_t policy;
    cbm_index_policy_init(&policy);
    policy.max_source_bytes = (cbm_index_limit_u64_t){.enabled = true, .value = 7};
    cbm_index_resource_violation_t violation = {0};
    cbm_discover_opts_t opts = {
        .mode = CBM_MODE_FULL,
        .resource_policy = &policy,
        .resource_violation = &violation,
    };
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    cbm_discover_free(files, count);

    th_write_file(TH_PATH(base, "plus.py"), "x");
    files = NULL;
    count = 99;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT(files == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_SOURCE_BYTES);
    ASSERT_EQ(violation.observed, 8);
    ASSERT_EQ(violation.limit, 7);

    th_cleanup(base);
    PASS();
}

TEST(discover_profile_directory_limit_counts_root_and_admitted_directories) {
    char *base = th_mktempdir("cbm_disc_policy_dirs");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "first/source.c"), "int first;\n");

    cbm_index_resource_policy_t policy;
    cbm_index_policy_init(&policy);
    policy.max_directories = (cbm_index_limit_u64_t){.enabled = true, .value = 2};
    cbm_index_resource_violation_t violation = {0};
    cbm_discover_opts_t opts = {
        .mode = CBM_MODE_FULL,
        .resource_policy = &policy,
        .resource_violation = &violation,
    };
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    cbm_discover_free(files, count);

    th_write_file(TH_PATH(base, "second/source.py"), "second = 2\n");
    files = NULL;
    count = 99;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT(files == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_DIRECTORIES);
    ASSERT_EQ(violation.observed, 3);
    ASSERT_EQ(violation.limit, 2);
    th_cleanup(base);
    PASS();
}

TEST(discover_profile_entry_limit_counts_before_ignore_and_language_filters) {
    char *base = th_mktempdir("cbm_disc_policy_entries");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, ".gitignore"), "ignored.c\n");
    th_write_file(TH_PATH(base, "ignored.c"), "int ignored;\n");
    th_write_file(TH_PATH(base, "asset.png"), "not source\n");
    th_write_file(TH_PATH(base, "accepted.c"), "int accepted;\n");

    cbm_index_resource_policy_t policy;
    cbm_index_policy_init(&policy);
    policy.max_entries = (cbm_index_limit_u64_t){.enabled = true, .value = 4};
    cbm_index_resource_violation_t violation = {0};
    cbm_discover_opts_t opts = {
        .mode = CBM_MODE_FULL,
        .resource_policy = &policy,
        .resource_violation = &violation,
    };
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    cbm_discover_free(files, count);

    policy.max_entries.value = 3;
    files = NULL;
    count = 99;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT(files == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_ENTRIES);
    ASSERT_EQ(violation.observed, 4);
    ASSERT_EQ(violation.limit, 3);
    th_cleanup(base);
    PASS();
}

TEST(discover_profile_depth_limit_allows_equality_and_rejects_child) {
    char *base = th_mktempdir("cbm_disc_policy_depth");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "one/two/source.c"), "int source;\n");

    cbm_index_resource_policy_t policy;
    cbm_index_policy_init(&policy);
    policy.max_depth = (cbm_index_limit_u64_t){.enabled = true, .value = 2};
    cbm_index_resource_violation_t violation = {0};
    cbm_discover_opts_t opts = {
        .mode = CBM_MODE_FULL,
        .resource_policy = &policy,
        .resource_violation = &violation,
    };
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    cbm_discover_free(files, count);

    policy.max_depth.value = 1;
    files = NULL;
    count = 99;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT(files == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_DEPTH);
    ASSERT_EQ(violation.observed, 2);
    ASSERT_EQ(violation.limit, 1);

    th_cleanup(base);
    PASS();
}

TEST(discover_profile_deadline_uses_monotonic_test_clock) {
#ifndef CBM_ENABLE_TEST_SEAMS
    SKIP_PLATFORM("discovery clock seam unavailable");
#else
    char *base = th_mktempdir("cbm_disc_policy_deadline");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "source.c"), "int source;\n");

    cbm_index_resource_policy_t policy;
    cbm_index_policy_init(&policy);
    policy.discovery_deadline_ms = (cbm_index_limit_u64_t){.enabled = true, .value = 1};
    cbm_index_resource_violation_t violation = {0};
    cbm_discover_opts_t opts = {
        .mode = CBM_MODE_FULL,
        .resource_policy = &policy,
        .resource_violation = &violation,
    };
    discover_clock_fake_t clock = {.first = 1000, .second = 1001, .later = 1002};
    cbm_discover_set_now_ms_for_testing(discover_clock_fake, &clock);
    cbm_file_info_t *files = NULL;
    int count = 99;
    cbm_discover_status_t status = cbm_discover(base, &opts, &files, &count);
    cbm_discover_set_now_ms_for_testing(NULL, NULL);

    ASSERT_EQ(status, CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT(files == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_DISCOVERY_DURATION_MS);
    ASSERT_EQ(violation.observed, 2);
    ASSERT_EQ(violation.limit, 1);

    char empty[4096];
    (void)snprintf(empty, sizeof(empty), "%s/empty", base);
    ASSERT_EQ(th_mkdir_p(empty), 0);
    violation = (cbm_index_resource_violation_t){0};
    clock = (discover_clock_fake_t){.first = 2000, .second = 2001, .later = 2002};
    cbm_discover_set_now_ms_for_testing(discover_clock_fake, &clock);
    status = cbm_discover(empty, &opts, &files, &count);
    cbm_discover_set_now_ms_for_testing(NULL, NULL);
    ASSERT_EQ(status, CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT(files == NULL);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_DISCOVERY_DURATION_MS);
    ASSERT_EQ(violation.observed, 2);
    ASSERT_EQ(violation.limit, 1);

    violation = (cbm_index_resource_violation_t){0};
    clock = (discover_clock_fake_t){.first = 3000, .second = 3001, .later = 3001};
    cbm_discover_set_now_ms_for_testing(discover_clock_fake, &clock);
    status = cbm_discover(empty, &opts, &files, &count);
    cbm_discover_set_now_ms_for_testing(NULL, NULL);
    ASSERT_EQ(status, CBM_DISCOVER_OK);
    ASSERT_EQ(count, 0);
    ASSERT(files == NULL);
    ASSERT_EQ(violation.resource, CBM_INDEX_RESOURCE_NONE);
    th_cleanup(base);
    PASS();
#endif
}

TEST(discover_resource_file_budget_excludes_existing_oversized_skip) {
    char *base = th_mktempdir("cbm_disc_policy_oversized");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "accepted.c"), "x");
    th_write_file(TH_PATH(base, "oversized.py"), "123");
    const char *saved_limit = getenv("CBM_MAX_FILE_BYTES");
    char *saved_limit_copy = saved_limit ? strdup(saved_limit) : NULL;
    cbm_setenv("CBM_MAX_FILE_BYTES", "2", 1);

    cbm_index_resource_policy_t policy;
    cbm_index_policy_init(&policy);
    policy.max_files = (cbm_index_limit_u64_t){.enabled = true, .value = 1};
    cbm_index_resource_violation_t violation = {0};
    cbm_discover_opts_t opts = {
        .mode = CBM_MODE_FULL,
        .resource_policy = &policy,
        .resource_violation = &violation,
    };
    cbm_file_info_t *files = NULL;
    int count = 0;
    cbm_discover_status_t initial_status = cbm_discover(base, &opts, &files, &count);
    bool oversized_did_not_consume_budget = initial_status == CBM_DISCOVER_OK && count == 2 &&
                                            violation.resource == CBM_INDEX_RESOURCE_NONE;
    cbm_discover_free(files, count);

    th_write_file(TH_PATH(base, "second.c"), "y");
    files = NULL;
    count = 0;
    cbm_discover_status_t exceeded_status = cbm_discover(base, &opts, &files, &count);
    bool accepted_sources_exceeded = exceeded_status == CBM_DISCOVER_LIMIT_EXCEEDED &&
                                     files == NULL && count == 0 &&
                                     violation.resource == CBM_INDEX_RESOURCE_FILES &&
                                     violation.observed == 2 && violation.limit == 1;

    if (saved_limit_copy) {
        cbm_setenv("CBM_MAX_FILE_BYTES", saved_limit_copy, 1);
    } else {
        cbm_unsetenv("CBM_MAX_FILE_BYTES");
    }
    free(saved_limit_copy);
    th_cleanup(base);

    ASSERT_TRUE(oversized_did_not_consume_budget);
    ASSERT_TRUE(accepted_sources_exceeded);
    PASS();
}

TEST(discover_skips_git_dir) {
    char *base = th_mktempdir("cbm_disc_git");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, "src/main.go"), "package main\n");
    ASSERT_EQ(disc_git(base, "add", "src/main.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_with_gitignore) {
    char *base = th_mktempdir("cbm_disc_gi");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".gitignore"), "*.log\n");
    th_write_file(TH_PATH(base, "src/main.go"), "package main\n");
    th_write_file(TH_PATH(base, "src/debug.log"), "error\n");
    ASSERT_EQ(disc_git(base, "add", "src/main.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(files[0].language, CBM_LANG_GO);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_with_global_xdg_ignore) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_global_xdg");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512], xdg[512], xdg_env[512];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(xdg, sizeof(xdg), "%s/xdg", base);
    snprintf(xdg_env, sizeof(xdg_env), "%s/", xdg);

    cbm_setenv("HOME", home, 1);
    cbm_setenv("XDG_CONFIG_HOME", xdg_env, 1);

    th_mkdir_p(repo);
    ASSERT_EQ(disc_git(repo, "init", "-q"), 0);
    th_write_file(TH_PATH(xdg, "git/ignore"), "secret.go\nignored_dir/\n");
    th_write_file(TH_PATH(repo, "main.go"), "package main\n");
    th_write_file(TH_PATH(repo, "secret.go"), "package secret\n");
    th_write_file(TH_PATH(repo, "ignored_dir/thing.go"), "package ignored\n");
    ASSERT_EQ(disc_git(repo, "add", "main.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "secret.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "ignored_dir/thing.go"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

TEST(discover_global_excludesfile_from_gitconfig_tilde) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_global_cfg");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);

    cbm_setenv("HOME", home, 1);
    cbm_unsetenv("XDG_CONFIG_HOME");

    th_mkdir_p(repo);
    ASSERT_EQ(disc_git(repo, "init", "-q"), 0);
    th_write_file(TH_PATH(home, ".gitconfig"), "[core]\n    excludesFile = ~/custom-ignore\n");
    th_write_file(TH_PATH(home, "custom-ignore"), "skip-me.go\n");
    th_write_file(TH_PATH(repo, "keep.go"), "package keep\n");
    th_write_file(TH_PATH(repo, "skip-me.go"), "package skip\n");
    ASSERT_EQ(disc_git(repo, "add", "keep.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "skip-me.go"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

TEST(discover_repo_local_excludesfile_is_ignored) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_repo_cfg_ignored");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512], secret[512], config[1024];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(secret, sizeof(secret), "%s/secret-ignore", home);
    snprintf(config, sizeof(config), "[core]\n    excludesFile = %s\n", secret);

    cbm_setenv("HOME", home, 1);
    cbm_unsetenv("XDG_CONFIG_HOME");

    th_mkdir_p(repo);
    ASSERT_EQ(disc_git(repo, "init", "-q"), 0);
    th_write_file(TH_PATH(repo, ".git/config"), config);
    th_write_file(secret, "skip-me.go\n");
    th_write_file(TH_PATH(repo, "keep.go"), "package keep\n");
    th_write_file(TH_PATH(repo, "skip-me.go"), "package skip\n");
    ASSERT_EQ(disc_git(repo, "add", "-f", "keep.go", "skip-me.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.go"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "skip-me.go"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

TEST(discover_missing_global_excludes_is_noop) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_global_missing");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);

    cbm_setenv("HOME", home, 1);
    cbm_unsetenv("XDG_CONFIG_HOME");

    th_mkdir_p(repo);
    ASSERT_EQ(disc_git(repo, "init", "-q"), 0);
    th_write_file(TH_PATH(repo, "main.go"), "package main\n");
    th_write_file(TH_PATH(repo, "would-be-global.go"), "package global\n");
    ASSERT_EQ(disc_git(repo, "add", "main.go", "would-be-global.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.go"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "would-be-global.go"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

TEST(discover_cbmignore_cannot_include_untracked_global_ignored) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_global_neg");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512], xdg[512];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(xdg, sizeof(xdg), "%s/xdg", base);

    cbm_setenv("HOME", home, 1);
    cbm_setenv("XDG_CONFIG_HOME", xdg, 1);

    th_mkdir_p(repo);
    ASSERT_EQ(disc_git(repo, "init", "-q"), 0);
    th_write_file(TH_PATH(xdg, "git/ignore"), "rescued.go\nblocked.go\n");
    th_write_file(TH_PATH(repo, ".cbmignore"), "!rescued.go\n");
    th_write_file(TH_PATH(repo, "main.go"), "package main\n");
    th_write_file(TH_PATH(repo, "rescued.go"), "package rescued\n");
    th_write_file(TH_PATH(repo, "blocked.go"), "package blocked\n");
    ASSERT_EQ(disc_git(repo, "add", "main.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "rescued.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "blocked.go"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

/* issue #234: a directory listed in the root .gitignore (e.g. "vendor/") must
 * be excluded from discovery even when untracked — Composer/PHP projects rely
 * on this. */
TEST(discover_gitignore_dir_excluded_issue234) {
    char *base = th_mktempdir("cbm_disc_gi234");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".gitignore"), "vendor/\n");
    th_write_file(TH_PATH(base, "src/main.php"), "<?php\nfunction appmain() {}\n");
    th_write_file(TH_PATH(base, "vendor/autoload.php"), "<?php\nfunction autoload() {}\n");
    th_write_file(TH_PATH(base, "vendor/pkg/lib.php"), "<?php\nfunction lib() {}\n");
    ASSERT_EQ(disc_git(base, "add", "src/main.php"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* Nothing under vendor/ should be discovered. */
    for (int i = 0; i < count; i++) {
        ASSERT_TRUE(strstr(files[i].rel_path, "vendor") == NULL);
    }
    ASSERT_EQ(count, 1); /* only src/main.php */

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

static bool disc_has(const cbm_file_info_t *files, int count, const char *rel_path) {
    for (int i = 0; i < count; i++) {
        if (strcmp(files[i].rel_path, rel_path) == 0) {
            return true;
        }
    }
    return false;
}

/* A .gitignore never hides a file git tracks: git applies ignore rules to
 * untracked paths only. cluster-api's nested `.gitignore` line `manager`,
 * meant for a built binary, hid its tracked config/manager/ kustomization.
 * Untracked ignored files stay out, also inside a directory that is entered
 * only for its tracked content. */
TEST(discover_gitignore_never_hides_tracked_files) {
    char *base = th_mktempdir("cbm_disc_tracked");
    ASSERT(base != NULL);
    if (disc_git(base, "init", "-q") != 0) {
        th_cleanup(base);
        FAIL("git init failed");
    }
    th_write_file(TH_PATH(base, ".gitignore"), "manager\n*.gen.go\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n\nfunc main() {}\n");
    th_write_file(TH_PATH(base, "config/manager/manager.go"), "package manager\n\nfunc Run() {}\n");
    th_write_file(TH_PATH(base, "config/manager/scratch.go"), "package manager\n\nfunc S() {}\n");
    th_write_file(TH_PATH(base, "config/manager/sub/deep.go"), "package sub\n\nfunc Deep() {}\n");
    th_write_file(TH_PATH(base, "config/manager/tmp/build.go"), "package tmp\n\nfunc B() {}\n");
    th_write_file(TH_PATH(base, "api/types.gen.go"), "package api\n\nfunc Gen() {}\n");
    th_write_file(TH_PATH(base, "api/other.gen.go"), "package api\n\nfunc Other() {}\n");
    int add_rc = disc_git(base, "add", ".gitignore", "main.go");
    int force_rc = disc_git(base, "add", "-f", "config/manager/manager.go",
                            "config/manager/sub/deep.go", "api/types.gen.go");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    bool main_found = rc == 0 && disc_has(files, count, "main.go");
    bool manager_found = rc == 0 && disc_has(files, count, "config/manager/manager.go");
    bool deep_found = rc == 0 && disc_has(files, count, "config/manager/sub/deep.go");
    bool gen_found = rc == 0 && disc_has(files, count, "api/types.gen.go");
    bool scratch_found = rc == 0 && disc_has(files, count, "config/manager/scratch.go");
    bool build_found = rc == 0 && disc_has(files, count, "config/manager/tmp/build.go");
    bool other_found = rc == 0 && disc_has(files, count, "api/other.gen.go");
    cbm_discover_free(files, count);
    th_cleanup(base);

    ASSERT_EQ(add_rc, 0);
    ASSERT_EQ(force_rc, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(main_found);
    /* Tracked: kept although .gitignore matches them or a directory above. */
    ASSERT_TRUE(manager_found);
    ASSERT_TRUE(deep_found);
    ASSERT_TRUE(gen_found);
    /* Untracked and ignored: still out, also below the entered directory. */
    ASSERT_FALSE(scratch_found);
    ASSERT_FALSE(build_found);
    ASSERT_FALSE(other_found);
    PASS();
}

TEST(discover_git_tracked_paths_only) {
    char *base = th_mktempdir("cbm_disc_git_scope");
    ASSERT(base != NULL);
    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, ".gitignore"), "ignored.go\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "main.go"), "package main\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "nested/kept.go"), "package nested\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "scratch.go"), "package scratch\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "nested/scratch.go"), "package nested\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "untracked/other.go"), "package other\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "ignored.go"), "package ignored\n"), 0);
    ASSERT_EQ(disc_git(base, "add", "main.go", "nested/kept.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.go"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "nested/kept.go"));
    cbm_discover_free(files, count);

    int bounded_count = -1;
    ASSERT_EQ(cbm_discover_count_bounded(base, &opts, 2, 0, &bounded_count), CBM_DISCOVER_OK);
    ASSERT_EQ(bounded_count, 2);

    ASSERT_EQ(cbm_discover(TH_PATH(base, "nested"), &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "kept.go"));
    cbm_discover_free(files, count);

    ASSERT_EQ(disc_git(base, "add", "scratch.go"), 0);
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 3);
    ASSERT_TRUE(discover_has_rel_path(files, count, "scratch.go"));
    cbm_discover_free(files, count);

    ASSERT_EQ(disc_git(base, "rm", "--cached", "-q", "-f", "scratch.go"), 0);
    ASSERT_TRUE(cbm_file_exists(TH_PATH(base, "scratch.go")));
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 2);
    ASSERT_FALSE(discover_has_rel_path(files, count, "scratch.go"));
    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

#ifdef _WIN32
TEST(discover_git_tracks_case_only_worktree_renames) {
    char *base = th_mktempdir("cbm_disc_git_case");
    ASSERT(base != NULL);
    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    ASSERT_EQ(disc_git(base, "config", "core.ignorecase", "true"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "main.go"), "package main\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "nested/kept.go"), "package nested\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "nested/scratch.go"), "package scratch\n"), 0);
    ASSERT_EQ(disc_git(base, "add", "main.go", "nested/kept.go"), 0);

    ASSERT_EQ(cbm_rename_replace(TH_PATH(base, "main.go"), TH_PATH(base, "renaming.go")), 0);
    ASSERT_EQ(cbm_rename_replace(TH_PATH(base, "renaming.go"), TH_PATH(base, "Main.go")), 0);
    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "Main.go"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "nested/kept.go"));
    cbm_discover_free(files, count);

    ASSERT_EQ(cbm_rename_replace(TH_PATH(base, "nested"), TH_PATH(base, "renaming")), 0);
    ASSERT_EQ(cbm_rename_replace(TH_PATH(base, "renaming"), TH_PATH(base, "Nested")), 0);
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "Main.go"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "Nested/kept.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "Nested/scratch.go"));
    cbm_discover_free(files, count);

    ASSERT_EQ(cbm_discover_count_bounded(base, &opts, 2, 0, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 2);
    ASSERT_EQ(cbm_discover(TH_PATH(base, "Nested"), &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "kept.go"));
    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_git_tracked_junction_does_not_include_untracked_target) {
    char *base = th_mktempdir("cbm_disc_git_junction");
    ASSERT(base != NULL);
    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "main.go"), "package main\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "tracked/kept.go"), "package tracked\n"), 0);
    ASSERT_EQ(disc_git(base, "add", "main.go", "tracked/kept.go"), 0);
    ASSERT_EQ(cbm_unlink(TH_PATH(base, "tracked/kept.go")), 0);
    ASSERT_EQ(cbm_rmdir(TH_PATH(base, "tracked")), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "untracked/kept.go"), "package untracked\n"), 0);

    char junction[512], target[512];
    snprintf(junction, sizeof(junction), "%s/tracked", base);
    snprintf(target, sizeof(target), "%s/untracked", base);
    for (char *cursor = junction; *cursor; cursor++) {
        if (*cursor == '/') {
            *cursor = '\\';
        }
    }
    for (char *cursor = target; *cursor; cursor++) {
        if (*cursor == '/') {
            *cursor = '\\';
        }
    }
    const char *argv[] = {"cmd.exe", "/d", "/c", "mklink", "/J", junction, target, NULL};
    ASSERT_EQ(cbm_exec_no_shell(argv), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    bool kept_main = discover_has_rel_path(files, count, "main.go");
    bool included_target = discover_has_rel_path(files, count, "untracked/kept.go");
    cbm_discover_free(files, count);
    int bounded_count = -1;
    cbm_discover_status_t bounded =
        cbm_discover_count_bounded(base, &opts, 1, 0, &bounded_count);
    ASSERT_EQ(cbm_rmdir(junction), 0);
    bool target_survived = cbm_file_exists(TH_PATH(base, "untracked/kept.go"));
    th_cleanup(base);

    ASSERT_EQ(rc, CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(kept_main);
    ASSERT_FALSE(included_target);
    ASSERT_EQ(bounded, CBM_DISCOVER_OK);
    ASSERT_EQ(bounded_count, 1);
    ASSERT_TRUE(target_survived);
    PASS();
}
#endif

TEST(discover_git_empty_index_excludes_untracked_paths) {
    char *base = th_mktempdir("cbm_disc_git_empty");
    ASSERT(base != NULL);
    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "main.go"), "package main\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "nested/file.go"), "package nested\n"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = -1;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 0);
    cbm_discover_free(files, count);

    ASSERT_EQ(cbm_discover_count_bounded(base, &opts, 0, 0, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 0);
    th_cleanup(base);
    PASS();
}

TEST(discover_git_enumeration_failure_does_not_scan_untracked_paths) {
    char *base = th_mktempdir("cbm_disc_git_failure");
    ASSERT(base != NULL);
    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "main.go"), "package main\n"), 0);
    ASSERT_EQ(disc_git(base, "add", "main.go"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, ".git/index"), "broken\n"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = -1;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), CBM_DISCOVER_ERROR);
    ASSERT_NULL(files);
    ASSERT_EQ(count, 0);
    ASSERT_EQ(cbm_discover_count_bounded(base, &opts, 10, 0, &count), CBM_DISCOVER_ERROR);
    ASSERT_EQ(count, -1);
    th_cleanup(base);
    PASS();
}

TEST(discover_max_file_size) {
    char *base = th_mktempdir("cbm_disc_size");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "small.go"), "small\n");
    /* Create a large file (> 1KB) */
    char bigpath[512];
    snprintf(bigpath, sizeof(bigpath), "%s/big.go", base);
    FILE *f = fopen(bigpath, "w");
    ASSERT(f != NULL);
    for (int i = 0; i < 200; i++) {
        fprintf(f, "// padding line %d to exceed 1KB\n", i);
    }
    fclose(f);

    cbm_discover_opts_t opts = {0};
    opts.max_file_size = 1024;
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
#ifdef _WIN32
    wchar_t *wide = cbm_path_to_wide(files[0].path);
    ASSERT_NOT_NULL(wide);
    struct _stat64 expected;
    int stat_rc = _wstat64(wide, &expected);
    free(wide);
    ASSERT_EQ(stat_rc, 0);
    ASSERT_EQ(files[0].size, expected.st_size);
    ASSERT_EQ(files[0].mtime_ns, expected.st_mtime * 1000000000LL);
#endif

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_null_path) {
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(NULL, NULL, &files, &count);
    ASSERT_EQ(rc, -1);
    PASS();
}

TEST(discover_nonexistent_path) {
    char *base = th_mktempdir("cbm_disc_noexist");
    char fake[512];
    snprintf(fake, sizeof(fake), "%s/nonexistent_12345", base ? base : "/tmp");
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(fake, NULL, &files, &count);
    ASSERT_EQ(rc, -1);
    th_cleanup(base);
    PASS();
}

TEST(discover_free_null) {
    cbm_discover_free(NULL, 0);
    PASS();
}

TEST(discover_skips_worktrees) {
    char *base = th_mktempdir("cbm_disc_wt");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "src/main.go"), "package main\n");
    th_write_file(TH_PATH(base, ".worktrees/feature/src/app.go"), "package app\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    bool found_main = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, "main.go"))
            found_main = true;
        ASSERT_NULL(strstr(files[i].rel_path, ".worktrees"));
    }
    ASSERT_TRUE(found_main);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_cbmignore) {
    char *base = th_mktempdir("cbm_disc_cbmi");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "generated/\n*.pb.go\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "generated/types.go"), "package gen\n");
    th_write_file(TH_PATH(base, "api.pb.go"), "package api\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.go") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_cbmignore_stacks) {
    char *base = th_mktempdir("cbm_disc_stack");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".gitignore"), "*.log\n");
    th_write_file(TH_PATH(base, ".cbmignore"), "docs/\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "docs/api.go"), "package docs\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    bool found_docs = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, "docs/"))
            found_docs = true;
    }
    ASSERT_FALSE(found_docs);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_symlink_skipped) {
#ifdef _WIN32
    /* Symlinks require elevated privileges on Windows — skip.
     * Guard the entire body: symlink() doesn't exist on Windows. */
    SKIP_PLATFORM("Windows: symlinks need admin / symlink() unavailable");
#else
    char *base = th_mktempdir("cbm_disc_sym");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "real.go"), "package main\n");
    char real_path[512], link_path[512];
    snprintf(real_path, sizeof(real_path), "%s/real.go", base);
    snprintf(link_path, sizeof(link_path), "%s/link.go", base);
    symlink(real_path, link_path);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    bool found_real = false, found_link = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, "real.go"))
            found_real = true;
        if (strstr(files[i].rel_path, "link.go"))
            found_link = true;
    }
    ASSERT_TRUE(found_real);
    ASSERT_FALSE(found_link);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
#endif
}

/* #1815: a symlink skip must be as visible as the other two skip paths in
 * the same walk (gitignore/cbmignore/skip-list files, excluded dirs): a
 * subtree dropped because it's a symlink must not look identical to a
 * complete index. */
TEST(discover_symlink_skip_is_reported) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows: symlinks need admin / symlink() unavailable");
#else
    char *base = th_mktempdir("cbm_disc_sym_rep");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "real.go"), "package main\n");
    char real_path[512], link_path[512];
    snprintf(real_path, sizeof(real_path), "%s/real.go", base);
    snprintf(link_path, sizeof(link_path), "%s/link.go", base);
    symlink(real_path, link_path);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    cbm_ignored_file_t *ignored = NULL;
    int ignored_count = 0;
    int ignored_total = 0;

    int rc = cbm_discover_ex2(base, &opts, &files, &count, NULL, NULL, &ignored, &ignored_count,
                              &ignored_total);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1); /* real.go only, same as discover_symlink_skipped */
    ASSERT_EQ(ignored_total, 1);
    ASSERT_EQ(ignored_count, 1);
    ASSERT_STR_EQ(ignored[0].rel_path, "link.go");
    ASSERT_STR_EQ(ignored[0].reason, "symlink");

    cbm_discover_free(files, count);
    cbm_discover_free_ignored(ignored, ignored_count);
    th_cleanup(base);
    PASS();
#endif
}

TEST(discover_new_ignore_patterns) {
    char *base = th_mktempdir("cbm_disc_newign");
    ASSERT(base != NULL);

    const char *dirs[] = {".next", ".terraform", "zig-cache", ".cargo", "elm-stuff", "bazel-out"};
    for (int i = 0; i < 6; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s/file.go", base, dirs[i]);
        th_write_file(path, "package x\n");
    }
    th_write_file(TH_PATH(base, "main.go"), "package main\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.go") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_generic_dirs_full_mode) {
    char *base = th_mktempdir("cbm_disc_genfull");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "bin/main.go"), "package bin\n");
    th_write_file(TH_PATH(base, "build/main.go"), "package build\n");
    th_write_file(TH_PATH(base, "out/main.go"), "package out\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 3);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_generic_dirs_fast_mode) {
    char *base = th_mktempdir("cbm_disc_genfast");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "bin/main.go"), "package bin\n");
    th_write_file(TH_PATH(base, "build/main.go"), "package build\n");
    th_write_file(TH_PATH(base, "out/main.go"), "package out\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FAST};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 0);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_deploy_excluded_full_mode) {
    char *base = th_mktempdir("cbm_disc_deploy");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "src/main.go"), "package main\n");
    th_write_file(TH_PATH(base, "deploy/main.go"), "package deploy\n");
    th_write_file(TH_PATH(base, "deployed/main.go"), "package deployed\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

typedef struct {
    const char *path;
    const char *content;
    CBMLanguage language; /* the language discovery gives it; CBM_LANG_COUNT: not discovered */
} discover_case_t;

/* The language discovery gave rel_path, or CBM_LANG_COUNT when it is absent. */
static CBMLanguage discover_language_of(const cbm_file_info_t *files, int count,
                                        const char *rel_path) {
    for (int i = 0; i < count; i++) {
        if (strcmp(files[i].rel_path, rel_path) == 0) {
            return files[i].language;
        }
    }
    return CBM_LANG_COUNT;
}

/* Writes the cases under base, discovers in full mode and checks each case's
 * language (CBM_LANG_COUNT: not discovered). Returns the number of mismatches,
 * each printed, or -1 when discovery fails. */
static int discover_check_cases(const char *base, const discover_case_t *cases, size_t n) {
    for (size_t i = 0; i < n; i++) {
        th_write_file(TH_PATH(base, cases[i].path), cases[i].content);
    }
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    if (cbm_discover(base, &opts, &files, &count) != 0) {
        return -1;
    }
    int mismatches = 0;
    for (size_t i = 0; i < n; i++) {
        CBMLanguage got = discover_language_of(files, count, cases[i].path);
        if (got != cases[i].language) {
            fprintf(stderr, "  %s: language %d, expected %d\n", cases[i].path, (int)got,
                    (int)cases[i].language);
            mismatches++;
        }
    }
    cbm_discover_free(files, count);
    return mismatches;
}

/* Inside deploy/ and deployed/ discovery indexes deployment and configuration
 * files, one of each family here, and keeps skipping program source: build
 * copies of source there (discover_deploy_excluded_full_mode) still make no
 * duplicate classes. A file is admitted by its language, never by its
 * folder: a .py beside a chart stays out. Below a JVM source root `deploy` is
 * a package like any other and is indexed in full, as before. */
TEST(discover_deploy_indexes_config_files_only) {
    static const discover_case_t cases[] = {
        {"deploy/k8s/deployment.yaml", "apiVersion: apps/v1\nkind: Deployment\n", CBM_LANG_YAML},
        {"deploy/k8s/service.json", "{\"apiVersion\": \"v1\", \"kind\": \"Service\"}\n",
         CBM_LANG_JSON},
        {"deploy/overlays/prod/kustomization.yaml", "resources:\n  - ../../k8s\n",
         CBM_LANG_KUSTOMIZE},
        {"deploy/chart/Chart.yaml", "apiVersion: v2\nname: web\nversion: 0.1.0\n", CBM_LANG_YAML},
        {"deploy/chart/templates/deployment.yaml", "kind: Deployment\n", CBM_LANG_YAML},
        {"deploy/chart/templates/_helpers.tpl", "{{- define \"web.name\" -}}web{{- end }}\n",
         CBM_LANG_GOTEMPLATE},
        {"deploy/terraform/main.tf", "resource \"null_resource\" \"x\" {}\n", CBM_LANG_HCL},
        {"deploy/packer/image.pkr.hcl", "source \"null\" \"x\" {}\n", CBM_LANG_HCL},
        {"deploy/Dockerfile", "FROM alpine:3.20\n", CBM_LANG_DOCKERFILE},
        {"deploy/docker-compose.yml", "services:\n  web:\n    image: alpine\n", CBM_LANG_YAML},
        {"deploy/install.sh", "kubectl apply -f k8s\n", CBM_LANG_BASH},
        {"deploy/bootstrap", "#!/bin/bash\necho up\n", CBM_LANG_BASH},
        {"deploy/prod.env", "MODE=prod\n", CBM_LANG_DOTENV},
        {"deployed/stack/main.tf", "variable \"x\" {}\n", CBM_LANG_HCL},
        {"deployed/.env.production", "MODE=prod\n", CBM_LANG_DOTENV},
        /* the registry's build and configuration languages */
        {"deploy/Makefile", "deploy:\n\tkubectl apply -f k8s\n", CBM_LANG_MAKEFILE},
        {"deploy/cmake/CMakeLists.txt", "project(web)\n", CBM_LANG_CMAKE},
        {"deploy/config.toml", "[server]\nport = 8080\n", CBM_LANG_TOML},
        {"deploy/app.ini", "[app]\nmode = prod\n", CBM_LANG_INI},
        {"deploy/nginx/nginx.conf", "worker_processes = 2\n", CBM_LANG_INI},
        /* the other configuration and infrastructure languages */
        {"deploy/app.properties", "server.port=8080\n", CBM_LANG_PROPERTIES},
        {"deploy/web.xml", "<web-app></web-app>\n", CBM_LANG_XML},
        {"deploy/settings.json5", "{port: 8080}\n", CBM_LANG_JSON5},
        {"deploy/stack.jsonnet", "{ port: 8080 }\n", CBM_LANG_JSONNET},
        {"deploy/templates/app.conf.j2", "port = {{ port }}\n", CBM_LANG_JINJA2},
        {"deploy/main.bicep", "param location string\n", CBM_LANG_BICEP},
        {"deploy/shell.nix", "{ pkgs }: pkgs.mkShell {}\n", CBM_LANG_NIX},
        {"deploy/site.pp", "node default {}\n", CBM_LANG_PUPPET},
        {"deploy/config.pkl", "port = 8080\n", CBM_LANG_PKL},
        /* the rest of the shell family */
        {"deploy/run.ps1", "Write-Host up\n", CBM_LANG_POWERSHELL},
        {"deploy/setup.fish", "echo up\n", CBM_LANG_FISH},
        /* dropped: SQL, Groovy, and the dependency manifests the package-map
         * walk skips there (by name, whatever their language) */
        {"deploy/schema.sql", "CREATE TABLE users (id int);\n", CBM_LANG_COUNT},
        {"deploy/pipeline.groovy", "def run() {}\n", CBM_LANG_COUNT},
        {"deploy/requirements.txt", "ansible==9.0\n", CBM_LANG_COUNT},
        {"deploy/tool/go.mod", "module example.com/tool\n", CBM_LANG_COUNT},
        {"deploy/tool/Cargo.toml", "[package]\nname = \"tool\"\n", CBM_LANG_COUNT},
        {"deploy/tool/pyproject.toml", "[project]\nname = \"tool\"\n", CBM_LANG_COUNT},
        {"deploy/tool/pom.xml", "<project></project>\n", CBM_LANG_COUNT},
        {"deploy/tool/pubspec.yaml", "name: tool\n", CBM_LANG_COUNT},
        /* the same names outside: indexed, so the rule is what drops them */
        {"ops/schema.sql", "CREATE TABLE users (id int);\n", CBM_LANG_SQL},
        {"ops/Cargo.toml", "[package]\nname = \"ops\"\n", CBM_LANG_TOML},
        {"ops/pom.xml", "<project></project>\n", CBM_LANG_XML},
        /* program source stays out, wherever it sits below the directory; each
         * has a configuration file beside it, so its directory is walked */
        {"deploy/main.go", "package deploy\n", CBM_LANG_COUNT},
        {"deploy/chart/plugin.py", "def hook():\n    pass\n", CBM_LANG_COUNT},
        {"deploy/lib/App.java", "class App {}\n", CBM_LANG_COUNT},
        {"deploy/lib/replicas.json", "{\"replicas\": 2}\n", CBM_LANG_JSON},
        {"deploy/run", "#!/usr/bin/env python3\nprint(1)\n", CBM_LANG_COUNT},
        {"deployed/web/index.ts", "export class Web {}\n", CBM_LANG_COUNT},
        {"deployed/web/Dockerfile", "FROM nginx:1.27\n", CBM_LANG_DOCKERFILE},
        /* the same program files outside: indexed, so the rule is what drops them */
        {"src/main.go", "package main\n", CBM_LANG_GO},
        {"src/plugin.py", "def hook():\n    pass\n", CBM_LANG_PYTHON},
        {"src/App.java", "class App {}\n", CBM_LANG_JAVA},
        {"src/run", "#!/usr/bin/env python3\nprint(1)\n", CBM_LANG_PYTHON},
        {"web/index.ts", "export class Web {}\n", CBM_LANG_TYPESCRIPT},
        {"src/main/java/com/acme/deploy/Tool.java", "package com.acme.deploy;\nclass Tool {}\n",
         CBM_LANG_JAVA},
    };
    char *base = th_mktempdir("cbm_disc_deploy_cfg");
    ASSERT(base != NULL);
    int mismatches = discover_check_cases(base, cases, sizeof(cases) / sizeof(cases[0]));
    /* The walk reached each dropped file and recorded why (#963), as it
     * records every built-in skip-list drop. */
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    char **excluded = NULL;
    int excluded_count = 0;
    cbm_ignored_file_t *ignored = NULL;
    int ignored_count = 0;
    int ignored_total = 0;
    int rc = cbm_discover_ex2(base, &opts, &files, &count, &excluded, &excluded_count, &ignored,
                              &ignored_count, &ignored_total);
    static const char *const dropped[] = {"deploy/main.go",
                                          "deploy/chart/plugin.py",
                                          "deploy/lib/App.java",
                                          "deploy/run",
                                          "deployed/web/index.ts",
                                          "deploy/schema.sql",
                                          "deploy/pipeline.groovy",
                                          "deploy/requirements.txt",
                                          "deploy/tool/go.mod",
                                          "deploy/tool/Cargo.toml",
                                          "deploy/tool/pyproject.toml",
                                          "deploy/tool/pom.xml",
                                          "deploy/tool/pubspec.yaml"};
    int recorded = 0;
    for (size_t d = 0; d < sizeof(dropped) / sizeof(dropped[0]); d++) {
        for (int i = 0; i < ignored_count; i++) {
            recorded += strcmp(ignored[i].rel_path, dropped[d]) == 0 &&
                        strcmp(ignored[i].reason, "skip-list") == 0;
        }
    }
    int deploy_excluded = 0;
    for (int i = 0; i < excluded_count; i++) {
        deploy_excluded += strncmp(excluded[i], "deploy", strlen("deploy")) == 0;
    }
    cbm_discover_free(files, count);
    cbm_discover_free_excluded(excluded, excluded_count);
    cbm_discover_free_ignored(ignored, ignored_count);
    th_cleanup(base);
    ASSERT_EQ(mismatches, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(recorded, (int)(sizeof(dropped) / sizeof(dropped[0])));
    ASSERT_EQ(deploy_excluded, 0); /* no deploy or deployed subtree is excluded any more */
    PASS();
}

/* A directory named env is skipped only when it is a Python virtual
 * environment: python -m venv writes pyvenv.cfg, virtualenv an activate
 * script in bin/ (POSIX) or Scripts/ (Windows). Any other env directory, a Go
 * package or a folder of settings, is walked like any other. */
TEST(discover_env_skipped_only_as_virtualenv) {
    static const discover_case_t cases[] = {
        {"a/env/pyvenv.cfg", "home = /usr/bin\n", CBM_LANG_COUNT},
        {"a/env/lib/tool.py", "def tool():\n    pass\n", CBM_LANG_COUNT},
        {"b/env/bin/activate", "# This file must be used with source\n", CBM_LANG_COUNT},
        {"b/env/bin/tool.py", "def tool():\n    pass\n", CBM_LANG_COUNT},
        {"c/env/Scripts/activate", "# This file must be used with source\n", CBM_LANG_COUNT},
        {"c/env/Scripts/tool.py", "def tool():\n    pass\n", CBM_LANG_COUNT},
        /* conda writes conda-meta/history into every environment, and no
         * pyvenv.cfg or activate script into a named one */
        {"d/env/conda-meta/history", "==> 2026-11-18 <==\n", CBM_LANG_COUNT},
        {"d/env/lib/python3.12/os.py", "def getenv(key):\n    pass\n", CBM_LANG_COUNT},
        /* beside each virtual environment: walked */
        {"a/tool.py", "def tool():\n    pass\n", CBM_LANG_PYTHON},
        {"b/tool.py", "def tool():\n    pass\n", CBM_LANG_PYTHON},
        {"c/tool.py", "def tool():\n    pass\n", CBM_LANG_PYTHON},
        {"d/tool.py", "def tool():\n    pass\n", CBM_LANG_PYTHON},
        /* a marker is its exact stored name: one that differs in letter case
         * makes no virtual environment, on any platform */
        {"e/env/PYVENV.CFG", "home = /usr/bin\n", CBM_LANG_COUNT},
        {"e/env/e.py", "x = 1\n", CBM_LANG_PYTHON},
        {"f/env/scripts/activate", "# activate\n", CBM_LANG_COUNT},
        {"f/env/f.py", "x = 1\n", CBM_LANG_PYTHON},
        {"g/env/bin/Activate", "# activate\n", CBM_LANG_COUNT},
        {"g/env/g.py", "x = 1\n", CBM_LANG_PYTHON},
        {"h/env/Bin/activate", "# activate\n", CBM_LANG_COUNT},
        {"h/env/h.py", "x = 1\n", CBM_LANG_PYTHON},
        {"pkg/util/env/env.go", "package env\n", CBM_LANG_GO},
        {"config/env/app.yaml", "mode: prod\n", CBM_LANG_YAML},
        {"env/settings.py", "DEBUG = False\n", CBM_LANG_PYTHON},
        /* a marker name in a directory that is not env proves nothing */
        {"tools/bin/activate.py", "def activate():\n    pass\n", CBM_LANG_PYTHON},
    };
    char *base = th_mktempdir("cbm_disc_env_venv");
    ASSERT(base != NULL);
    int mismatches = discover_check_cases(base, cases, sizeof(cases) / sizeof(cases[0]));
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    char **excluded = NULL;
    int excluded_count = 0;
    int rc = cbm_discover_ex(base, &opts, &files, &count, &excluded, &excluded_count);
    int venvs_reported = 0;
    int env_excluded = 0;
    for (int i = 0; i < excluded_count; i++) {
        venvs_reported += strcmp(excluded[i], "a/env") == 0 || strcmp(excluded[i], "b/env") == 0 ||
                          strcmp(excluded[i], "c/env") == 0 || strcmp(excluded[i], "d/env") == 0;
        size_t len = strlen(excluded[i]);
        env_excluded +=
            len >= strlen("/env") && strcmp(excluded[i] + len - strlen("/env"), "/env") == 0;
    }
    cbm_discover_free(files, count);
    cbm_discover_free_excluded(excluded, excluded_count);
    th_cleanup(base);
    ASSERT_EQ(mismatches, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(venvs_reported, 4); /* each virtual environment is an excluded subtree */
    ASSERT_EQ(env_excluded, 4);   /* and no other env directory is */
    PASS();
}

/* The virtual-environment test only looks at entries inside the repository:
 * a marker reached through a symlink, or a marker that is itself a symlink,
 * proves nothing, as discovery never follows either. */
TEST(discover_env_venv_marker_through_symlink_not_followed) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows: symlinks need admin / symlink() unavailable");
#else
    /* th_mktempdir returns one static buffer: keep the first path. */
    char outside[256];
    const char *made = th_mktempdir("cbm_disc_env_outside");
    ASSERT(made != NULL);
    snprintf(outside, sizeof(outside), "%s", made);
    th_write_file(TH_PATH(outside, "bin/activate"), "# activate\n");
    th_write_file(TH_PATH(outside, "pyvenv.cfg"), "home = /usr/bin\n");
    char *base = th_mktempdir("cbm_disc_env_link");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "d/env/env.go"), "package env\n");
    th_write_file(TH_PATH(base, "e/env/env.go"), "package env\n");
    /* the same layout with the marker inside the repository is a venv */
    th_write_file(TH_PATH(base, "f/env/bin/activate"), "# activate\n");
    th_write_file(TH_PATH(base, "f/env/env.go"), "package env\n");
    char target[512];
    char link[512];
    snprintf(target, sizeof(target), "%s/bin", outside);
    snprintf(link, sizeof(link), "%s/d/env/bin", base);
    int linked_dir = symlink(target, link);
    snprintf(target, sizeof(target), "%s/pyvenv.cfg", outside);
    snprintf(link, sizeof(link), "%s/e/env/pyvenv.cfg", base);
    int linked_file = symlink(target, link);

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    bool has_d = rc == 0 && discover_has_rel_path(files, count, "d/env/env.go");
    bool has_e = rc == 0 && discover_has_rel_path(files, count, "e/env/env.go");
    bool has_f = rc == 0 && discover_has_rel_path(files, count, "f/env/env.go");
    cbm_discover_free(files, count);
    th_cleanup(base);
    th_cleanup(outside);

    ASSERT_EQ(linked_dir, 0);
    ASSERT_EQ(linked_file, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(has_d);
    ASSERT_TRUE(has_e);
    ASSERT_FALSE(has_f);
    PASS();
#endif
}

TEST(discover_cbmignore_no_git) {
    char *base = th_mktempdir("cbm_disc_nogit");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "scratch/\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "scratch/tmp.go"), "package scratch\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.go") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── .cbmignore negation vs built-in skip dirs (issue #500) ────── */

static bool discover_excluded_contains(char **excluded, int count, const char *rel_path) {
    for (int i = 0; i < count; i++) {
        if (strcmp(excluded[i], rel_path) == 0) {
            return true;
        }
    }
    return false;
}

/* A "!obj/" negation in .cbmignore must un-skip the built-in ALWAYS_SKIP
 * "obj" dir so files inside it get discovered — and the un-skipped dir must
 * not be reported as an excluded subtree (#411 list stays coherent). */
TEST(discover_cbmignore_negates_always_skip_dir) {
    char *base = th_mktempdir("cbm_disc_cbmi_neg_obj");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "!obj/\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "obj/generated.go"), "package obj\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    char **excluded = NULL;
    int excluded_count = 0;

    int rc = cbm_discover_ex(base, &opts, &files, &count, &excluded, &excluded_count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.go"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "obj/generated.go"));
    ASSERT_FALSE(discover_excluded_contains(excluded, excluded_count, "obj"));

    cbm_discover_free_excluded(excluded, excluded_count);
    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── JVM packages named like build output (issue #2661) ─────────── */

/* Below src/<set>/{java,kotlin,scala,groovy}/ every directory is a package, so
 * "target", "tmp", "vendor" there are package names, not build output. */
TEST(jvm_package_path_predicate_issue2661) {
    ASSERT_TRUE(cbm_discover_path_in_jvm_package("src/main/java/com/acme/target"));
    ASSERT_TRUE(cbm_discover_path_in_jvm_package("app/src/test/kotlin/x/tmp"));
    ASSERT_TRUE(cbm_discover_path_in_jvm_package("src/main/scala/vendor"));
    /* The language root itself and its siblings are not packages. */
    ASSERT_FALSE(cbm_discover_path_in_jvm_package("src/main/java"));
    ASSERT_FALSE(cbm_discover_path_in_jvm_package("src/main/target"));
    ASSERT_FALSE(cbm_discover_path_in_jvm_package("target"));
    ASSERT_FALSE(cbm_discover_path_in_jvm_package("module/target/classes"));
    ASSERT_FALSE(cbm_discover_path_in_jvm_package("src/java/main/tmp"));
    ASSERT_FALSE(cbm_discover_path_in_jvm_package(NULL));
    PASS();
}

TEST(discover_keeps_jvm_packages_named_like_build_dirs_issue2661) {
    char *base = th_mktempdir("cbm_disc_jvm_pkg");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "src/main/java/com/acme/target/Foo.java"),
                  "package com.acme.target;\nclass Foo {}\n");
    th_write_file(TH_PATH(base, "src/test/java/com/acme/tmp/T.java"),
                  "package com.acme.tmp;\nclass T {}\n");
    th_write_file(TH_PATH(base, "src/main/kotlin/com/acme/vendor/V.kt"),
                  "package com.acme.vendor\nclass V\n");
    /* Real build output stays skipped. */
    th_write_file(TH_PATH(base, "target/classes/Gen.java"), "class Gen {}\n");
    th_write_file(TH_PATH(base, "src/main/target/Out.java"), "class Out {}\n");
    /* The safety core is never un-skipped, even below a package root. */
    th_write_file(TH_PATH(base, "src/main/java/com/.git/H.java"), "class H {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/main/java/com/acme/target/Foo.java"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/test/java/com/acme/tmp/T.java"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/main/kotlin/com/acme/vendor/V.kt"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "target/classes/Gen.java"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "src/main/target/Out.java"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "src/main/java/com/.git/H.java"));
    ASSERT_EQ(count, 3);
    cbm_discover_free(files, count);

    /* Moderate/fast mode: a package named like a fast-mode skip dir is kept
     * below a JVM source root, while the same name at the top stays skipped. */
    th_write_file(TH_PATH(base, "src/main/java/com/acme/integration/I.java"),
                  "package com.acme.integration;\nclass I {}\n");
    th_write_file(TH_PATH(base, "integration/Top.java"), "class Top {}\n");

    cbm_discover_opts_t mod_opts = {.mode = CBM_MODE_MODERATE};
    files = NULL;
    count = 0;
    rc = cbm_discover(base, &mod_opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/main/java/com/acme/integration/I.java"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "integration/Top.java"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── Laravel compiled Blade view cache (issue #1735) ─────────────── */

/* storage/framework/views/ holds Laravel's compiled Blade templates: generated
 * PHP with no source value that the php_only grammar flags as parse damage.
 * It is skipped by default even when Laravel's stock .gitignore in that folder
 * is missing. The match is on the path suffix, component-aligned, so ordinary
 * views/ dirs (resources/views, app/views, app/framework/views) and look-alike
 * prefixes (mystorage/...) stay indexed. */
TEST(discover_skips_laravel_compiled_views_issue1735) {
    char *base = th_mktempdir("cbm_disc_laravel_views");
    ASSERT(base != NULL);

    /* No .gitignore anywhere: the skip must come from the built-in rule. */
    th_write_file(TH_PATH(base, "storage/framework/views/abc123.php"),
                  "<?php $__env->startSection('title'); ?>\n"
                  "<?php echo e($title); ?>\n"
                  "<?php $__env->stopSection(); ?>\n");
    th_write_file(TH_PATH(base, "backend/storage/framework/views/def456.php"),
                  "<?php echo e($x); ?>\n");
    th_write_file(TH_PATH(base, "resources/views/welcome.blade.php"), "<h1>{{ $title }}</h1>\n");
    th_write_file(TH_PATH(base, "app/views/x.php"), "<?php function x() { return 1; }\n");
    th_write_file(TH_PATH(base, "app/framework/views/y.php"), "<?php function y() {}\n");
    th_write_file(TH_PATH(base, "mystorage/framework/views/z.php"), "<?php function z() {}\n");
    th_write_file(TH_PATH(base, "storage/framework/views_old/w.php"), "<?php function w() {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    char **excluded = NULL;
    int excluded_count = 0;

    int rc = cbm_discover_ex(base, &opts, &files, &count, &excluded, &excluded_count);
    ASSERT_EQ(rc, 0);
    ASSERT_FALSE(discover_has_rel_path(files, count, "storage/framework/views/abc123.php"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "backend/storage/framework/views/def456.php"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "resources/views/welcome.blade.php"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "app/views/x.php"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "app/framework/views/y.php"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "mystorage/framework/views/z.php"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "storage/framework/views_old/w.php"));
    ASSERT_EQ(count, 5);
    /* Reported as an excluded subtree (#411), like every built-in skip dir. */
    ASSERT_TRUE(discover_excluded_contains(excluded, excluded_count, "storage/framework/views"));
    ASSERT_TRUE(
        discover_excluded_contains(excluded, excluded_count, "backend/storage/framework/views"));
    ASSERT_FALSE(discover_excluded_contains(excluded, excluded_count, "app/views"));
    ASSERT_FALSE(discover_excluded_contains(excluded, excluded_count, "resources/views"));

    cbm_discover_free_excluded(excluded, excluded_count);
    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Like the other ordinary built-in skip dirs (#500), a .cbmignore negation
 * un-skips the compiled-view cache for a user who really wants it indexed. */
TEST(discover_cbmignore_negates_laravel_compiled_views_issue1735) {
    char *base = th_mktempdir("cbm_disc_laravel_views_neg");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "!storage/framework/views/\n");
    th_write_file(TH_PATH(base, "storage/framework/views/abc123.php"), "<?php echo 1; ?>\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(discover_has_rel_path(files, count, "storage/framework/views/abc123.php"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* An anchored negation ("!src/target/") un-skips only that nested dir; other
 * dirs with the same basename stay built-in-skipped. */
TEST(discover_cbmignore_negates_only_nested_skip_dir) {
    char *base = th_mktempdir("cbm_disc_cbmi_neg_nested");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "!src/target/\n");
    th_write_file(TH_PATH(base, "src/main.go"), "package src\n");
    th_write_file(TH_PATH(base, "src/target/lib.go"), "package target\n");
    th_write_file(TH_PATH(base, "other/target/lib.go"), "package other\n");
    th_write_file(TH_PATH(base, "target/root.go"), "package root\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/main.go"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/target/lib.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "other/target/lib.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "target/root.go"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Negation also un-skips FAST-mode skip dirs ("docs" is in FAST_SKIP_DIRS). */
TEST(discover_cbmignore_negates_fast_skip_dir) {
    char *base = th_mktempdir("cbm_disc_cbmi_neg_fast");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "!docs/\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "docs/guide.go"), "package docs\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FAST};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.go"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "docs/guide.go"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Last-match-wins ordering: "obj/" then "!obj/" un-skips; "!obj/" then
 * "obj/" re-ignores, so the built-in skip stands. */
TEST(discover_cbmignore_negation_last_match_wins) {
    char *base = th_mktempdir("cbm_disc_cbmi_order1");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "obj/\n!obj/\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "obj/generated.go"), "package obj\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "obj/generated.go"));

    cbm_discover_free(files, count);
    th_cleanup(base);

    base = th_mktempdir("cbm_disc_cbmi_order2");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "!obj/\nobj/\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "obj/generated.go"), "package obj\n");

    files = NULL;
    count = 0;

    rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "obj/generated.go"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Safety-core policy (#489, #802): .git, node_modules, and the
 * worktree-internal dirs can never be un-skipped, even by an explicit
 * .cbmignore negation. Green by construction; guards the policy. */
TEST(discover_cbmignore_negation_cannot_unskip_safety_core) {
    char *base = th_mktempdir("cbm_disc_cbmi_safety");
    ASSERT(base != NULL);
    ASSERT_EQ(disc_git(base, "init", "-q"), 0);

    th_write_file(TH_PATH(base, ".cbmignore"),
                  "!.git/\n!node_modules/\n!.worktrees/\n!.claude-worktrees/\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, ".git/hooks/hook.go"), "package hooks\n");
    th_write_file(TH_PATH(base, "node_modules/pkg/index.js"), "module.exports = 1;\n");
    th_write_file(TH_PATH(base, ".worktrees/wt/dup.go"), "package dup\n");
    th_write_file(TH_PATH(base, ".claude-worktrees/wt/dup.go"), "package dup\n");
    ASSERT_EQ(disc_git(base, "add", "-f", "main.go", "node_modules/pkg/index.js",
                       ".worktrees/wt/dup.go", ".claude-worktrees/wt/dup.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, ".git/hooks/hook.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "node_modules/pkg/index.js"));
    ASSERT_FALSE(discover_has_rel_path(files, count, ".worktrees/wt/dup.go"));
    ASSERT_FALSE(discover_has_rel_path(files, count, ".claude-worktrees/wt/dup.go"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── .git/info/exclude tests (issue #489) ─────────────────────── */

/* Per-clone excludes written to .git/info/exclude (not committed) must be
 * honored the same as .gitignore.  Without this, repos that keep worktrees
 * under a path excluded only via info/exclude hit OOM during indexing. */
TEST(discover_git_info_exclude) {
    char *base = th_mktempdir("cbm_disc_exc");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".git/info/exclude"), "worktrees/\n");
    th_write_file(TH_PATH(base, "src/main.go"), "package main\n");
    th_write_file(TH_PATH(base, "worktrees/feature/app.go"), "package app\n");
    ASSERT_EQ(disc_git(base, "add", "src/main.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.go") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_git_info_exclude_stacks_with_gitignore) {
    char *base = th_mktempdir("cbm_disc_exc_stack");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".gitignore"), "*.log\n");
    th_write_file(TH_PATH(base, ".git/info/exclude"), "scratch/\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "debug.log"), "log\n");
    th_write_file(TH_PATH(base, "scratch/tmp.go"), "package scratch\n");
    ASSERT_EQ(disc_git(base, "add", "main.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    bool found_log = false;
    bool found_scratch = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, ".log"))
            found_log = true;
        if (strstr(files[i].rel_path, "scratch"))
            found_scratch = true;
    }
    ASSERT_FALSE(found_log);
    ASSERT_FALSE(found_scratch);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.go") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── Linked-worktree ignore tests ──────────────────────────────── */

TEST(discover_excludes_nested_linked_worktree) {
    char *base = th_mktempdir("cbm_disc_nested_wt");
    ASSERT_NOT_NULL(base);
    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, "src/main.go"), "package main\n"), 0);
    ASSERT_EQ(disc_git(base, "add", "src/main.go"), 0);
    ASSERT_EQ(disc_git(base, "commit", "-q", "-m", "fixture"), 0);

    /* Leave a tracked path in the main index at a location now occupied by
     * the linked checkout. A tracked-only walk must still honor the boundary. */
    const char *nested = "checkouts/topic";
    const char *overlap = "checkouts/topic/shadow.go";
    ASSERT_EQ(th_write_file(TH_PATH(base, overlap), "package original\n"), 0);
    ASSERT_EQ(disc_git(base, "add", overlap), 0);
    ASSERT_EQ(cbm_unlink(TH_PATH(base, overlap)), 0);
    ASSERT_EQ(cbm_rmdir(TH_PATH(base, nested)), 0);
    ASSERT_EQ(disc_git(base, "worktree", "add", "-q", "--detach", nested), 0);
    ASSERT_EQ(th_write_file(TH_PATH(base, overlap), "package linked\n"), 0);

    char worktree[1024];
    snprintf(worktree, sizeof(worktree), "%s/%s", base, nested);
    ASSERT_EQ(disc_git(worktree, "add", "shadow.go"), 0);

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    char **excluded = NULL;
    int count = 0;
    int excluded_count = 0;
    ASSERT_EQ(cbm_discover_ex(base, &opts, &files, &count, &excluded, &excluded_count),
              CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/main.go"));
    ASSERT_TRUE(discover_excluded_contains(excluded, excluded_count, nested));
    cbm_discover_free(files, count);
    cbm_discover_free_excluded(excluded, excluded_count);

    ASSERT_EQ(cbm_discover_count_bounded(base, &opts, 1, 0, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(cbm_discover(worktree, &opts, &files, &count), CBM_DISCOVER_OK);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/main.go"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "shadow.go"));
    cbm_discover_free(files, count);

    th_cleanup(base);
    PASS();
}

/* In a linked worktree, <repo>/.git is a regular file ("gitdir: <path>"), not a
 * directory, and info/exclude + config live in the shared common dir named by
 * <gitdir>/commondir. The discover step must follow the gitlink so per-clone
 * excludes are honored exactly as in an ordinary checkout. Regression for the
 * worktree gap left by issue #489 (which only handled .git as a directory). */
TEST(discover_worktree_info_exclude) {
    char *tmp = th_mktempdir("cbm_disc_wt_exc");
    ASSERT(tmp != NULL);
    char root[512], repo[512], worktree[512];
    snprintf(root, sizeof(root), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/main", root);
    snprintf(worktree, sizeof(worktree), "%s/wt", root);
    th_mkdir_p(repo);
    ASSERT_EQ(disc_git(repo, "init", "-q"), 0);
    th_write_file(TH_PATH(repo, "src/main.go"), "package main\n");
    th_write_file(TH_PATH(repo, ".git/info/exclude"), "build/\n");
    ASSERT_EQ(disc_git(repo, "add", "src/main.go"), 0);
    ASSERT_EQ(disc_git(repo, "commit", "-q", "-m", "fixture"), 0);
    ASSERT_EQ(disc_git(repo, "worktree", "add", "-q", "--detach", worktree), 0);
    th_write_file(TH_PATH(worktree, "build/gen.go"), "package build\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(worktree, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.go") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(root);
    PASS();
}

/* A separate git directory has a gitlink without commondir; root ignore rules
 * still apply while discovery uses that checkout's index. */
TEST(discover_worktree_committed_gitignore) {
    char *base = th_mktempdir("cbm_disc_wt_gi");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q", "--separate-git-dir", "maingit"), 0);
    th_write_file(TH_PATH(base, ".gitignore"), "build/\n");

    th_write_file(TH_PATH(base, "src/main.go"), "package main\n");
    th_write_file(TH_PATH(base, "build/gen.go"), "package build\n");
    ASSERT_EQ(disc_git(base, "add", "src/main.go"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.go") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── Enclosing-repo .gitignore tests (issue #510, second half) ──── */

/* repo_path itself has no .git (indexing a git-less subfolder of a larger
 * repo). The enclosing repo's root .gitignore must still be honored, exactly
 * as `git status`/`git check-ignore` run from that subfolder would. Before
 * this fix, resolve_git_common_dir() only ever stat'd repo_path/.git
 * directly and gave up, so the enclosing repo's rules were silently never
 * consulted. */
TEST(discover_enclosing_repo_gitignore_issue510) {
    char *base = th_mktempdir("cbm_disc_enc_gi");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".gitignore"), "secret.py\n");
    th_write_file(TH_PATH(base, "pkg/secret.py"), "TOKEN = 1\n");
    th_write_file(TH_PATH(base, "pkg/keep.py"), "pass\n");
    ASSERT_EQ(disc_git(base, "add", "pkg/keep.py"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "keep.py") != NULL);
    ASSERT_FALSE(discover_has_rel_path(files, count, "secret.py"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* The enclosing repo's <common>/info/exclude (per-clone, uncommitted) must
 * be honored the same way once the enclosing root is found, exactly as it
 * already is for a repo_path that carries its own .git (issue #489). */
TEST(discover_enclosing_repo_info_exclude) {
    char *base = th_mktempdir("cbm_disc_enc_exc");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".git/info/exclude"), "scratch/\n");
    th_write_file(TH_PATH(base, "pkg/main.py"), "pass\n");
    th_write_file(TH_PATH(base, "pkg/scratch/tmp.py"), "pass\n");
    ASSERT_EQ(disc_git(base, "add", "pkg/main.py"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.py") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Precedence: the indexed directory's own .gitignore is more specific than
 * the enclosing repo's root .gitignore and must still win on conflict,
 * matching git's shallow-to-deep rule (a later, deeper pattern overrides an
 * earlier, shallower one). Without this, folding the enclosing root in
 * ahead of repo_path's own .gitignore in the wrong order would let a root
 * pattern silently re-ignore a file the subfolder's own .gitignore
 * un-ignores. */
TEST(discover_enclosing_repo_gitignore_local_overrides) {
    char *base = th_mktempdir("cbm_disc_enc_gi_ovr");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".gitignore"), "*.py\n");
    th_write_file(TH_PATH(base, "pkg/.gitignore"), "!keep.py\n");
    th_write_file(TH_PATH(base, "pkg/keep.py"), "pass\n");
    th_write_file(TH_PATH(base, "pkg/drop.py"), "pass\n");
    ASSERT_EQ(disc_git(base, "add", "pkg/keep.py"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "keep.py") != NULL);
    ASSERT_FALSE(discover_has_rel_path(files, count, "drop.py"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* An enclosing repo's patterns are ANCHORED to the enclosing repo's own root,
 * never to the indexed subfolder. Folding them into the subfolder's matcher
 * re-anchors every rooted pattern one or more levels too deep, in both
 * directions. The four tests below pin the four cases; each expectation was
 * taken from `git check-ignore` run inside the subfolder on an identical
 * fixture, so they encode git's behaviour, not ours.
 *
 * Direction 1 — silent index loss, the worst failure mode for discovery:
 * `/secret.py` at the enclosing root means "secret.py in the ROOT", so git
 * indexes pkg/secret.py. Re-anchored onto pkg it becomes "secret.py in pkg"
 * and the file vanishes from the index with no diagnostic. */
TEST(discover_enclosing_rooted_pattern_not_reanchored) {
    char *base = th_mktempdir("cbm_disc_enc_anchor");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".gitignore"), "/secret.py\n");
    th_write_file(TH_PATH(base, "pkg/secret.py"), "TOKEN = 1\n");
    th_write_file(TH_PATH(base, "pkg/keep.py"), "pass\n");
    ASSERT_EQ(disc_git(base, "add", "pkg/keep.py", "pkg/secret.py"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* git check-ignore inside pkg: both files INDEXED. */
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "secret.py"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.py"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Direction 2 — the mirror: a pattern the enclosing repo anchors THROUGH the
 * indexed subfolder ("pkg/scratch/") no longer matches once rel_path is
 * relative to pkg, so a directory git excludes gets walked and indexed. */
TEST(discover_enclosing_info_exclude_rooted_subpath) {
    char *base = th_mktempdir("cbm_disc_enc_exc_sub");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".git/info/exclude"), "pkg/scratch/\n");
    th_write_file(TH_PATH(base, "pkg/main.py"), "pass\n");
    th_write_file(TH_PATH(base, "pkg/scratch/tmp.py"), "pass\n");
    ASSERT_EQ(disc_git(base, "add", "pkg/main.py"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* git check-ignore inside pkg: scratch/tmp.py IGNORED, main.py indexed. */
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.py"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "scratch/tmp.py"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* git consults the .gitignore of EVERY directory between the enclosing root
 * and the indexed one, not just the root's. Here only <root>/a/.gitignore has
 * an opinion, and it is rooted at a/ — so it needs both the intermediate file
 * to be loaded at all and its patterns to be matched relative to a/. */
TEST(discover_enclosing_intermediate_gitignore) {
    char *base = th_mktempdir("cbm_disc_enc_mid");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, "a/.gitignore"), "/b/drop.py\n");
    th_write_file(TH_PATH(base, "a/b/drop.py"), "pass\n");
    th_write_file(TH_PATH(base, "a/b/keep.py"), "pass\n");
    ASSERT_EQ(disc_git(base, "add", "a/b/keep.py"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "a/b"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* git check-ignore inside a/b: drop.py IGNORED, keep.py indexed. */
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.py"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "drop.py"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Precedence among ancestors: the deeper .gitignore wins over the shallower
 * one, negations included. <root>/.gitignore ignores every *.py;
 * <root>/a/.gitignore re-includes b/keep.py. Merging both into one matcher
 * would decide this by file order instead of by depth. */
TEST(discover_enclosing_deeper_ancestor_negation_wins) {
    char *base = th_mktempdir("cbm_disc_enc_neg");
    ASSERT(base != NULL);

    ASSERT_EQ(disc_git(base, "init", "-q"), 0);
    th_write_file(TH_PATH(base, ".gitignore"), "*.py\n");
    th_write_file(TH_PATH(base, "a/.gitignore"), "!/b/keep.py\n");
    th_write_file(TH_PATH(base, "a/b/drop.py"), "pass\n");
    th_write_file(TH_PATH(base, "a/b/keep.py"), "pass\n");
    ASSERT_EQ(disc_git(base, "add", "a/b/keep.py"), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "a/b"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* git check-ignore inside a/b: drop.py IGNORED, keep.py indexed. */
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.py"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "drop.py"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── Nested .gitignore tests (issue #178) ──────────────────────── */

TEST(discover_nested_gitignore) {
    char *base = th_mktempdir("cbm_disc_ngi");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "webapp/.gitignore"), "generated/\n");
    th_write_file(TH_PATH(base, "webapp/src/routes.js"), "export default []\n");
    th_write_file(TH_PATH(base, "webapp/generated/types.js"), "export {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);

    bool found_generated = false;
    bool found_routes = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, "generated"))
            found_generated = true;
        if (strstr(files[i].rel_path, "routes.js"))
            found_routes = true;
    }
    ASSERT_FALSE(found_generated);
    ASSERT_TRUE(found_routes);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_nested_gitignore_stacks_with_root) {
    char *base = th_mktempdir("cbm_disc_ngi_stack");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".gitignore"), "*.log\n");
    th_write_file(TH_PATH(base, "webapp/.gitignore"), ".output/\n");
    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "error.log"), "error log\n");
    th_write_file(TH_PATH(base, "webapp/src/app.js"), "const x = 1\n");
    th_write_file(TH_PATH(base, "webapp/.output/data.js"), "output data\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);

    bool found_log = false;
    bool found_output = false;
    bool found_main = false;
    bool found_app = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, ".log"))
            found_log = true;
        if (strstr(files[i].rel_path, ".output"))
            found_output = true;
        if (strstr(files[i].rel_path, "main.go"))
            found_main = true;
        if (strstr(files[i].rel_path, "app.js"))
            found_app = true;
    }
    ASSERT_FALSE(found_log);
    ASSERT_FALSE(found_output);
    ASSERT_TRUE(found_main);
    ASSERT_TRUE(found_app);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* A repository may have one nested .gitignore per package. Ownership is
 * cumulative across the walk, not bounded by the traversal depth, so more than
 * 64 sibling matchers must remain valid for both full discovery and the
 * allocation-free bounded count used by daemon auto-index admission. */
TEST(discover_many_nested_gitignores_do_not_exhaust_matcher_ownership) {
    enum { PACKAGE_COUNT = 65 };
    char *base = th_mktempdir("cbm_disc_many_ngi");
    ASSERT(base != NULL);

    bool fixture_ready = true;
    for (int i = 0; i < PACKAGE_COUNT; i++) {
        char ignore_path[1024];
        char source_path[1024];
        int ignore_written =
            snprintf(ignore_path, sizeof(ignore_path), "%s/package-%02d/.gitignore", base, i);
        int source_written =
            snprintf(source_path, sizeof(source_path), "%s/package-%02d/source.go", base, i);
        fixture_ready = fixture_ready && ignore_written > 0 &&
                        (size_t)ignore_written < sizeof(ignore_path) && source_written > 0 &&
                        (size_t)source_written < sizeof(source_path) &&
                        th_write_file(ignore_path, "ignored.tmp\n") == 0 &&
                        th_write_file(source_path, "package fixture\n") == 0;
    }

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int discover_rc = fixture_ready ? cbm_discover(base, &opts, &files, &count) : -1;
    int bounded_count = -1;
    cbm_discover_status_t bounded_status =
        fixture_ready
            ? cbm_discover_count_bounded(base, &opts, PACKAGE_COUNT + 1, 0, &bounded_count)
            : CBM_DISCOVER_ERROR;

    cbm_discover_free(files, count);
    th_cleanup(base);

    ASSERT_TRUE(fixture_ready);
    ASSERT_EQ(discover_rc, 0);
    ASSERT_EQ(count, PACKAGE_COUNT);
    ASSERT_EQ(bounded_status, CBM_DISCOVER_OK);
    ASSERT_EQ(bounded_count, PACKAGE_COUNT);
    PASS();
}

/* ── Nested .gitignore BELOW another .gitignore (issue #1973) ─────── */

/* Laravel layout: storage/.gitignore exists (here: EMPTY) and
 * storage/dump/.gitignore contains "*". git ignores every file under
 * storage/dump/; the walk used to load only the SHALLOWEST nested .gitignore
 * on a path (try_load_nested_gitignore() bailed once a frame carried a
 * local matcher), so the deeper "*" was never consulted and thousands of
 * ignored JSON dumps were discovered — the #1973 OOM kill. The bounded count
 * (daemon auto-index admission) walks the same frames and must agree. */
TEST(discover_nested_gitignore_below_ancestor_gitignore_issue1973) {
    enum { DUMP_FILES = 20 };
    char *base = th_mktempdir("cbm_disc_ngi_1973");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".gitignore"), "node_modules/\n");
    th_write_file(TH_PATH(base, "storage/.gitignore"), "");
    th_write_file(TH_PATH(base, "storage/dump/.gitignore"), "*\n");
    th_write_file(TH_PATH(base, "app/x.php"), "<?php\nfunction appFn() { return 1; }\n");
    th_write_file(TH_PATH(base, "storage/dump/nested/deep.json"), "{\"deep\": true}\n");
    bool fixture_ready = true;
    for (int i = 0; i < DUMP_FILES; i++) {
        char rel[64];
        snprintf(rel, sizeof(rel), "storage/dump/%05d.json", i);
        fixture_ready = fixture_ready &&
                        th_write_file(TH_PATH(base, rel), "{\"route\": \"/api/v1/thing\"}\n") == 0;
    }
    ASSERT_TRUE(fixture_ready);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    for (int i = 0; i < count; i++) {
        ASSERT(strstr(files[i].rel_path, "storage/dump/") == NULL);
    }
    ASSERT_TRUE(discover_has_rel_path(files, count, "app/x.php"));
    ASSERT_EQ(count, 1);
    cbm_discover_free(files, count);

    int bounded_count = -1;
    cbm_discover_status_t bounded_status =
        cbm_discover_count_bounded(base, &opts, DUMP_FILES + 2, 0, &bounded_count);
    ASSERT_EQ(bounded_status, CBM_DISCOVER_OK);
    ASSERT_EQ(bounded_count, 1);

    th_cleanup(base);
    PASS();
}

/* Precedence between .gitignore files on one path is git's: patterns in a
 * deeper file override those in a shallower one, and every ancestor's
 * patterns still apply to the subtree. A negation in the deepest file
 * re-includes a file its ancestor ignores; siblings the deeper file does not
 * mention stay ignored; a root pattern still reaches two levels down. */
TEST(discover_nested_gitignore_negation_overrides_ancestor_pattern) {
    char *base = th_mktempdir("cbm_disc_ngi_neg");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".gitignore"), "*.log\n");
    th_write_file(TH_PATH(base, "storage/.gitignore"), "*.json\n");
    th_write_file(TH_PATH(base, "storage/dump/.gitignore"), "!keep.json\n");
    th_write_file(TH_PATH(base, "app/x.php"), "<?php\nfunction appFn() { return 1; }\n");
    th_write_file(TH_PATH(base, "storage/top.json"), "{\"top\": 1}\n");
    th_write_file(TH_PATH(base, "storage/dump/keep.json"), "{\"keep\": 1}\n");
    th_write_file(TH_PATH(base, "storage/dump/drop.json"), "{\"drop\": 1}\n");
    th_write_file(TH_PATH(base, "storage/dump/run.log"), "log line\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(discover_has_rel_path(files, count, "app/x.php"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "storage/dump/keep.json"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "storage/top.json"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "storage/dump/drop.json"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "storage/dump/run.log"));
    ASSERT_EQ(count, 2);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Three nesting levels: the deepest file wins for the paths it names, an
 * intermediate negation reaches through an EMPTY .gitignore below it, and the
 * root pattern still governs everything outside the re-included subtree. */
TEST(discover_nested_gitignore_three_levels_deeper_file_wins) {
    char *base = th_mktempdir("cbm_disc_ngi_3lvl");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".gitignore"), "*.json\n");
    th_write_file(TH_PATH(base, "a/.gitignore"), "!*.json\n");
    th_write_file(TH_PATH(base, "a/b/.gitignore"), "");
    th_write_file(TH_PATH(base, "a/b/c/.gitignore"), "drop.json\n");
    th_write_file(TH_PATH(base, "main.py"), "x = 1\n");
    th_write_file(TH_PATH(base, "root.json"), "{\"root\": 1}\n");
    th_write_file(TH_PATH(base, "a/x.json"), "{\"a\": 1}\n");
    th_write_file(TH_PATH(base, "a/b/x.json"), "{\"b\": 1}\n");
    th_write_file(TH_PATH(base, "a/b/c/keep.json"), "{\"keep\": 1}\n");
    th_write_file(TH_PATH(base, "a/b/c/drop.json"), "{\"drop\": 1}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.py"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "a/x.json"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "a/b/x.json"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "a/b/c/keep.json"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "root.json"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "a/b/c/drop.json"));
    ASSERT_EQ(count, 4);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── Shebang fallback for extensionless scripts (issue #1199) ────── */

/* Language detected for a discovered file by relative path, or CBM_LANG_COUNT
 * if the file was not indexed. */
static CBMLanguage discover_lang_of(const cbm_file_info_t *files, int count, const char *rel) {
    for (int i = 0; i < count; i++) {
        if (strcmp(files[i].rel_path, rel) == 0) {
            return files[i].language;
        }
    }
    return CBM_LANG_COUNT;
}

/* #1803: a symlink is skipped by policy on every walk. A bounded count must
 * skip it too, not abort: aborting made auto-index admission refuse every
 * repository containing any symlink ("unsafe_or_unavailable_path"), while
 * an explicit index of the same tree succeeded. */
TEST(discover_count_bounded_survives_a_symlink) {
#ifdef _WIN32
    SKIP_PLATFORM("Windows: symlinks need admin / symlink() unavailable");
#else
    char *base = th_mktempdir("cbm_disc_link");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "main.go"), "package main\n");
    th_write_file(TH_PATH(base, "sub/helper.go"), "package sub\n");
    ASSERT_EQ(symlink("sub", TH_PATH(base, "linkdir")), 0);

    cbm_discover_opts_t opts = {0};
    int count = -1;
    /* deadline 0 = no deadline: only the symlink can decide this count. */
    cbm_discover_status_t status = cbm_discover_count_bounded(base, &opts, 50000, 0, &count);
    ASSERT_EQ(status, CBM_DISCOVER_OK);
    ASSERT_EQ(count, 2);

    th_cleanup(base);
    PASS();
#endif
}

/* Write raw bytes (may contain embedded NUL) to base/rel. Parent must exist. */
static int write_bytes_file(const char *path, const void *data, size_t n) {
    FILE *f = cbm_fopen(path, "wb");
    if (!f) {
        return -1;
    }
    size_t w = fwrite(data, 1, n, f);
    fclose(f);
    return w == n ? 0 : -1;
}

/* Discover a single file with the given first-line content and report the
 * language it was classified as via *out_lang (CBM_LANG_COUNT if unindexed).
 * Returns true only when temp-dir creation, the file write, and discovery all
 * succeeded, so callers can assert setup success before asserting the language
 * -- otherwise a negative expectation (CBM_LANG_COUNT) could pass vacuously
 * when setup silently failed. */
static bool shebang_probe(const char *prefix, const char *rel, const char *content,
                          CBMLanguage *out_lang) {
    *out_lang = CBM_LANG_COUNT;
    char *base = th_mktempdir(prefix);
    if (!base) {
        return false;
    }
    bool ok = false;
    if (th_write_file(TH_PATH(base, rel), content) == 0) {
        cbm_discover_opts_t opts = {0};
        cbm_file_info_t *files = NULL;
        int count = 0;
        if (cbm_discover(base, &opts, &files, &count) == 0) {
            *out_lang = discover_lang_of(files, count, rel);
            ok = true;
        }
        cbm_discover_free(files, count);
    }
    th_cleanup(base);
    return ok;
}

TEST(shebang_direct_python_path) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_dpy", "bin/run", "#!/usr/bin/python3\nprint(1)\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_PYTHON);
    PASS();
}

TEST(shebang_env_python) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_epy", "bin/run", "#!/usr/bin/env python3\nprint(1)\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_PYTHON);
    PASS();
}

TEST(shebang_env_split_string_python_args) {
    CBMLanguage lang;
    ASSERT(
        shebang_probe("cbm_sb_spy", "bin/run", "#!/usr/bin/env -S python3 -u\nprint(1)\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_PYTHON);
    PASS();
}

TEST(shebang_versioned_python) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_vpy", "bin/run", "#!/usr/bin/python3.12\nprint(1)\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_PYTHON);
    PASS();
}

TEST(shebang_bash_direct) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_bash", "bin/run", "#!/bin/bash\necho hi\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_BASH);
    PASS();
}

TEST(shebang_env_node_javascript) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_node", "bin/run", "#!/usr/bin/env node\nconsole.log(1)\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_JAVASCRIPT);
    PASS();
}

TEST(shebang_crlf_first_line) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_crlf", "bin/run", "#!/usr/bin/env python3\r\nprint(1)\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_PYTHON);
    PASS();
}

/* Recognized extension stays authoritative even with a conflicting shebang. */
TEST(shebang_extension_authoritative) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_ext", "weird.py", "#!/bin/bash\nprint(1)\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_PYTHON);
    PASS();
}

/* Special filename stays authoritative even with a conflicting shebang. */
TEST(shebang_special_filename_authoritative) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_mk", "Makefile", "#!/usr/bin/env python3\nall:\n\techo\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_MAKEFILE);
    PASS();
}

TEST(shebang_plain_text_unindexed) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_txt", "notes", "just some plain text\nno shebang here\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    PASS();
}

TEST(shebang_malformed_unindexed) {
    /* Missing '!' — not a shebang. */
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_mal", "notes", "#/usr/bin/python3\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    PASS();
}

TEST(shebang_unknown_interpreter_unindexed) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_unk", "notes", "#!/usr/bin/frobnicate\ndata\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    PASS();
}

/* Guard against arbitrary prefix matches (python-wrapper must NOT map). */
TEST(shebang_prefix_not_matched_unindexed) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_pw", "notes", "#!/usr/bin/python-wrapper\nx\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    PASS();
}

/* Numeric version components must be non-empty (reject trailing/doubled dots). */
TEST(shebang_malformed_python_version_unindexed) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_pdot", "notes", "#!/usr/bin/python3.\nx\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    ASSERT(shebang_probe("cbm_sb_pddot", "notes", "#!/usr/bin/python3..12\nx\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    PASS();
}

/* env NAME=value assignment (with a slash in the value) must NOT be mistaken
 * for an interpreter: env would set the var, not run "python" (issue #1199,
 * Finding 2). */
TEST(shebang_env_assignment_not_matched_unindexed) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_asn", "notes",
                         "#!/usr/bin/env PYTHON=/usr/bin/python python-wrapper\nx\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    /* Same shape behind -S must also stay unindexed. */
    ASSERT(shebang_probe("cbm_sb_asn2", "notes",
                         "#!/usr/bin/env -S PYTHON=/usr/bin/python python\nx\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    PASS();
}

/* Unsupported env option forms (a leading '-' token that is not -S/
 * --split-string) must stay unindexed rather than be treated as the
 * interpreter (issue #1199, Finding 2). */
TEST(shebang_env_unsupported_option_unindexed) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_sb_eopt", "notes", "#!/usr/bin/env -i python3\nx\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    ASSERT(shebang_probe("cbm_sb_eopt2", "notes", "#!/usr/bin/env -S -i python3\nx\n", &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    PASS();
}

TEST(shebang_embedded_nul_unindexed) {
    char *base = th_mktempdir("cbm_sb_nul");
    ASSERT(base != NULL);
    /* NUL embedded within the first line -> fail closed. */
    static const char bytes[] = "#!/usr/bin/py\0thon3\nprint(1)\n";
    ASSERT_EQ(write_bytes_file(TH_PATH(base, "run"), bytes, sizeof(bytes) - 1), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), 0);
    ASSERT_FALSE(discover_has_rel_path(files, count, "run"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* A first line longer than the bounded read window (255 bytes) with no
 * newline inside that window must fail closed even when it begins with an
 * otherwise-valid Python shebang: the interpreter token is truncated, so the
 * file must remain unindexed (issue #1199, Finding 1). */
TEST(shebang_oversized_first_line_unindexed) {
    char *base = th_mktempdir("cbm_sb_long");
    ASSERT(base != NULL);

    /* "#!/usr/bin/python3 " + padding to push the newline past byte 255. */
    char content[512];
    int off = snprintf(content, sizeof(content), "#!/usr/bin/python3 ");
    ASSERT(off > 0 && off < (int)sizeof(content));
    for (int i = off; i < 400; i++) {
        content[i] = 'a';
    }
    content[400] = '\n';
    content[401] = '\0';
    ASSERT_EQ(write_bytes_file(TH_PATH(base, "run"), content, 401), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    ASSERT_EQ(cbm_discover(base, &opts, &files, &count), 0);
    ASSERT_FALSE(discover_has_rel_path(files, count, "run"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── .d: D source vs make/cargo dep-info ───────────────────────── */

/* rustc/cargo dep-info (and gcc -MD, CMake .o.d) files share .d with D source
 * but are Makefile rules the D grammar parses slowly into nothing useful, so
 * they must not be indexed as D. */
static const char CARGO_DEP_INFO[] = "/home/u/proj/t/debug/deps/foo-abc123.d: src/lib.rs src/a.rs\n"
                                     "\n"
                                     "src/lib.rs:\n"
                                     "src/a.rs:\n";

TEST(discover_d_dep_info_not_indexed_as_dlang) {
    CBMLanguage dep;
    CBMLanguage src;
    ASSERT(shebang_probe("cbm_disc_dotd", "t/debug/deps/foo-abc123.d", CARGO_DEP_INFO, &dep));
    ASSERT(shebang_probe("cbm_disc_dotd", "app.d", "module app;\nimport std.stdio : writeln;\n",
                         &src));
    ASSERT_EQ(dep, CBM_LANG_COUNT);
    ASSERT_EQ(src, CBM_LANG_DLANG);
    PASS();
}

/* The probe runs only while .d maps to D, so a user override to another
 * language wins. */
TEST(discover_d_user_override_skips_dep_info_probe) {
    char *cfg_dir = th_mktempdir("cbm_disc_dotd_uc");
    ASSERT(cfg_dir != NULL);
    ASSERT_EQ(th_write_file(TH_PATH(cfg_dir, ".codebase-memory.json"),
                            "{\"extra_extensions\":{\".d\":\"makefile\"}}"),
              0);
    cbm_userconfig_t *cfg = cbm_userconfig_load(cfg_dir);
    th_cleanup(cfg_dir);
    ASSERT_NOT_NULL(cfg);

    cbm_set_user_lang_config(cfg);
    CBMLanguage lang;
    bool ok = shebang_probe("cbm_disc_dotd_uc", "foo-abc123.d", CARGO_DEP_INFO, &lang);
    cbm_set_user_lang_config(NULL);
    cbm_userconfig_free(cfg);
    ASSERT(ok);
    ASSERT_EQ(lang, CBM_LANG_MAKEFILE);
    PASS();
}

/* .st is shared by IEC 61131-3 Structured Text, Pharo/Tonel and GNU Smalltalk
 * and StringTemplate: only a file whose head opens with an IEC declaration
 * keyword is indexed as Structured Text. */
TEST(st_smalltalk_tonel_unindexed) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_st_tonel", "Foo.class.st",
                         "\"A Foo is a sample class\"\n"
                         "Class {\n\t#name : #Foo,\n\t#superclass : #Object,\n"
                         "\t#category : #Sample\n}\n\n"
                         "{ #category : #accessing }\nFoo >> bar [\n\t^ 42\n]\n",
                         &lang));
    ASSERT_EQ(lang, CBM_LANG_COUNT);
    PASS();
}

TEST(st_structured_text_indexed) {
    CBMLanguage lang;
    ASSERT(shebang_probe("cbm_st_iec", "FB_Motor.st",
                         "// Motor control\n// Licensed under MIT\n"
                         "FUNCTION_BLOCK FB_Motor\nVAR\n\tbOn : BOOL;\nEND_VAR\n"
                         "END_FUNCTION_BLOCK\n",
                         &lang));
    ASSERT_EQ(lang, CBM_LANG_ST);
    PASS();
}

/* ── Suite ─────────────────────────────────────────────────────── */

SUITE(discover) {
    RUN_TEST(discover_prunes_the_cache_tree);
    /* Directory skip — always */
    RUN_TEST(skip_git);
    RUN_TEST(skip_node_modules);
    RUN_TEST(skip_pycache);
    RUN_TEST(skip_venv);
    RUN_TEST(skip_dist);
    RUN_TEST(skip_target);
    RUN_TEST(jvm_package_path_predicate_issue2661);
    RUN_TEST(discover_keeps_jvm_packages_named_like_build_dirs_issue2661);
    RUN_TEST(skip_vendor);
    RUN_TEST(skip_vendored);
    RUN_TEST(skip_terraform);
    RUN_TEST(skip_coverage);
    RUN_TEST(skip_idea);
    RUN_TEST(skip_claude);

    /* Not skipped */
    RUN_TEST(no_skip_src);
    RUN_TEST(no_skip_lib);
    RUN_TEST(no_skip_docs_full);
    RUN_TEST(no_skip_test_full);

    /* Fast mode directory skips */
    RUN_TEST(skip_fast_docs);
    RUN_TEST(skip_fast_examples);
    RUN_TEST(skip_fast_tests);
    RUN_TEST(skip_fast_fixtures);
    RUN_TEST(skip_fast_testdata);
    RUN_TEST(skip_fast_generated);
    RUN_TEST(skip_fast_assets);
    RUN_TEST(skip_fast_3rdparty);
    RUN_TEST(skip_fast_e2e);
    RUN_TEST(no_skip_fast_external);

    /* Suffix filters */
    RUN_TEST(suffix_pyc);
    RUN_TEST(suffix_o);
    RUN_TEST(suffix_so);
    RUN_TEST(suffix_png);
    RUN_TEST(suffix_jpg);
    RUN_TEST(suffix_wasm);
    RUN_TEST(suffix_db);
    RUN_TEST(suffix_sqlite);
    RUN_TEST(suffix_tmp);
    RUN_TEST(suffix_tilde);
    RUN_TEST(suffix_pickle);
    RUN_TEST(suffix_go);
    RUN_TEST(suffix_py);
    RUN_TEST(suffix_c);
    RUN_TEST(suffix_fast_zip);
    RUN_TEST(suffix_fast_pdf);
    RUN_TEST(suffix_fast_mp3);
    RUN_TEST(suffix_fast_pem);

    /* Filename skip */
    RUN_TEST(fn_skip_license);
    RUN_TEST(fn_skip_changelog);
    RUN_TEST(fn_skip_gosum);
    RUN_TEST(fn_skip_yarnlock);
    RUN_TEST(fn_skip_pkglock);
    RUN_TEST(fn_no_skip_license_full);

    /* Fast mode patterns */
    RUN_TEST(pattern_dts);
    RUN_TEST(pattern_pbgo);
    RUN_TEST(pattern_pb2py);
    RUN_TEST(pattern_mock);
    RUN_TEST(pattern_test_dot);
    RUN_TEST(pattern_spec);
    RUN_TEST(pattern_stories);
    RUN_TEST(pattern_dts_full);

    /* Shebang fallback for extensionless scripts (issue #1199) */
    RUN_TEST(shebang_direct_python_path);
    RUN_TEST(shebang_env_python);
    RUN_TEST(shebang_env_split_string_python_args);
    RUN_TEST(shebang_versioned_python);
    RUN_TEST(shebang_bash_direct);
    RUN_TEST(shebang_env_node_javascript);
    RUN_TEST(shebang_crlf_first_line);
    RUN_TEST(shebang_extension_authoritative);
    RUN_TEST(shebang_special_filename_authoritative);
    RUN_TEST(shebang_plain_text_unindexed);
    RUN_TEST(shebang_malformed_unindexed);
    RUN_TEST(shebang_unknown_interpreter_unindexed);
    RUN_TEST(shebang_prefix_not_matched_unindexed);
    RUN_TEST(shebang_malformed_python_version_unindexed);
    RUN_TEST(shebang_env_assignment_not_matched_unindexed);
    RUN_TEST(shebang_env_unsupported_option_unindexed);
    RUN_TEST(shebang_embedded_nul_unindexed);
    RUN_TEST(shebang_oversized_first_line_unindexed);
    RUN_TEST(st_smalltalk_tonel_unindexed);
    RUN_TEST(st_structured_text_indexed);

    /* .d: D source vs make/cargo dep-info */
    RUN_TEST(discover_d_dep_info_not_indexed_as_dlang);
    RUN_TEST(discover_d_user_override_skips_dep_info_probe);

    /* Integration tests (cross-platform) */
    RUN_TEST(discover_simple);
    RUN_TEST(discover_lists_files_by_path_bytes);
    RUN_TEST(discover_wide_sibling_fanout_exceeds_initial_walk_stack);
    RUN_TEST(discover_absolute_path_boundaries);
#ifdef _WIN32
    RUN_TEST(discover_windows_deep_root_ignore_files);
    RUN_TEST(discover_windows_deep_root_git_marker);
#endif
    RUN_TEST(discover_bounded_count_is_allocation_free_and_limit_exact);
    RUN_TEST(discover_bounded_count_fails_closed_after_deadline);
    RUN_TEST(discover_temporary_path_uses_component_boundaries);
    RUN_TEST(discover_temporary_dirs_are_opt_in_for_source_files);
    RUN_TEST(discover_git_roots_prunes_temporary_subtrees_and_roots);
    RUN_TEST(discover_git_roots_reuses_filters_and_stops_at_repositories);
    RUN_TEST(discover_git_roots_empty_and_incomplete_results);
    RUN_TEST(discover_git_roots_limit_discards_partial_results);
    RUN_TEST(discover_bounded_count_matches_shebang_discovery);
    RUN_TEST(discover_resource_policy_off_matches_legacy_discovery);
    RUN_TEST(discover_resource_file_limit_is_exact_and_counts_only_accepted_sources);
    RUN_TEST(discover_resource_source_bytes_allows_equality_and_rejects_one_more_byte);
    RUN_TEST(discover_profile_directory_limit_counts_root_and_admitted_directories);
    RUN_TEST(discover_profile_entry_limit_counts_before_ignore_and_language_filters);
    RUN_TEST(discover_profile_depth_limit_allows_equality_and_rejects_child);
    RUN_TEST(discover_profile_deadline_uses_monotonic_test_clock);
    RUN_TEST(discover_resource_file_budget_excludes_existing_oversized_skip);
    RUN_TEST(discover_skips_git_dir);
    RUN_TEST(discover_with_gitignore);
    RUN_TEST(discover_with_global_xdg_ignore);
    RUN_TEST(discover_global_excludesfile_from_gitconfig_tilde);
    RUN_TEST(discover_repo_local_excludesfile_is_ignored);
    RUN_TEST(discover_missing_global_excludes_is_noop);
    RUN_TEST(discover_cbmignore_cannot_include_untracked_global_ignored);
    RUN_TEST(discover_gitignore_dir_excluded_issue234);
    RUN_TEST(discover_gitignore_never_hides_tracked_files);
    RUN_TEST(discover_git_tracked_paths_only);
#ifdef _WIN32
    RUN_TEST(discover_git_tracks_case_only_worktree_renames);
    RUN_TEST(discover_git_tracked_junction_does_not_include_untracked_target);
#endif
    RUN_TEST(discover_git_empty_index_excludes_untracked_paths);
    RUN_TEST(discover_git_enumeration_failure_does_not_scan_untracked_paths);
    RUN_TEST(discover_max_file_size);
    RUN_TEST(discover_null_path);
    RUN_TEST(discover_nonexistent_path);
    RUN_TEST(discover_free_null);

    /* Go test ports (cross-platform) */
    RUN_TEST(discover_skips_worktrees);
    RUN_TEST(discover_cbmignore);
    RUN_TEST(discover_cbmignore_stacks);
    RUN_TEST(discover_symlink_skipped);
    RUN_TEST(discover_symlink_skip_is_reported);
    RUN_TEST(discover_new_ignore_patterns);
    RUN_TEST(discover_generic_dirs_full_mode);
    RUN_TEST(discover_generic_dirs_fast_mode);
    RUN_TEST(discover_deploy_excluded_full_mode);
    RUN_TEST(discover_deploy_indexes_config_files_only);
    RUN_TEST(discover_env_skipped_only_as_virtualenv);
    RUN_TEST(discover_env_venv_marker_through_symlink_not_followed);
    RUN_TEST(discover_cbmignore_no_git);

    /* .cbmignore negation vs built-in skip dirs (issue #500) */
    RUN_TEST(discover_cbmignore_negates_always_skip_dir);
    RUN_TEST(discover_cbmignore_negates_only_nested_skip_dir);
    RUN_TEST(discover_cbmignore_negates_fast_skip_dir);
    RUN_TEST(discover_cbmignore_negation_last_match_wins);
    RUN_TEST(discover_cbmignore_negation_cannot_unskip_safety_core);

    /* Laravel compiled Blade view cache (issue #1735) */
    RUN_TEST(discover_skips_laravel_compiled_views_issue1735);
    RUN_TEST(discover_cbmignore_negates_laravel_compiled_views_issue1735);

    /* .git/info/exclude support (issue #489) */
    RUN_TEST(discover_git_info_exclude);
    RUN_TEST(discover_git_info_exclude_stacks_with_gitignore);

    /* Linked-worktree ignore resolution (gitlink + commondir) */
    RUN_TEST(discover_excludes_nested_linked_worktree);
    RUN_TEST(discover_worktree_info_exclude);
    RUN_TEST(discover_worktree_committed_gitignore);

    /* Enclosing-repo .gitignore resolution (issue #510, second half) */
    RUN_TEST(discover_enclosing_repo_gitignore_issue510);
    RUN_TEST(discover_enclosing_repo_info_exclude);
    RUN_TEST(discover_enclosing_repo_gitignore_local_overrides);
    RUN_TEST(discover_enclosing_rooted_pattern_not_reanchored);
    RUN_TEST(discover_enclosing_info_exclude_rooted_subpath);
    RUN_TEST(discover_enclosing_intermediate_gitignore);
    RUN_TEST(discover_enclosing_deeper_ancestor_negation_wins);

    /* Nested .gitignore tests (issue #178) */
    RUN_TEST(discover_nested_gitignore);
    RUN_TEST(discover_nested_gitignore_stacks_with_root);
    RUN_TEST(discover_many_nested_gitignores_do_not_exhaust_matcher_ownership);

    /* Nested .gitignore below another .gitignore (issue #1973) */
    RUN_TEST(discover_nested_gitignore_below_ancestor_gitignore_issue1973);
    RUN_TEST(discover_nested_gitignore_negation_overrides_ancestor_pattern);
    RUN_TEST(discover_nested_gitignore_three_levels_deeper_file_wins);

    /* A symlink must not abort a bounded count (auto-index admission, #1803) */
    RUN_TEST(discover_count_bounded_survives_a_symlink);
}
