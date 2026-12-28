#include "test_framework.h"
#include "test_helpers.h"

#include "foundation/log.h"
#include "foundation/mem.h"
#include "foundation/mem_core.h"
#include "foundation/sha256.h"
#include "foundation/subprocess.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/worker_pool.h"
#include "store/store.h"
#include "ui/http_server.h"
#include "sqlite3.h"

static const char compiler_pipeline_source[] =
    "// \xe4\xb8\xad\xe6\x96\x87\nfunction Target() {}\nfunction Caller() { Target(); }\n";
static const char *const compiler_pipeline_env[] = {
    "CBM_GO_FACTS_HELPER",     "CBM_TS_FACTS_HELPER", "CBM_NODE_COMMAND",
    "CBM_TYPESCRIPT_PATH",     "CBM_CACHE_DIR",       "CBM_COMPILER_RUNNER_TEST_MODE",
    "CBM_INDEX_SINGLE_THREAD", "CBM_WORKERS",         "CBM_MEM_SPILL",
    "CBM_COMPILER_GO_TEST_MODE", "CBM_COMPILER_GO_TEST_DEPENDENCY",
    "CBM_GO_FACTS_PROFILE", "CBM_TS_FACTS_PROFILE",
    "TEMP", "TMP", "TMPDIR",
};
extern char *test_compiler_facts_fixture_json(const char *root, bool go, const char *path,
                                              const char *sha256);
extern char *test_compiler_facts_package_index(const char *snapshot_json,
                                                const char *fragment_directory);
extern char *test_compiler_facts_chunk_index(const char *index_json, const char *directory);
extern char *test_compiler_facts_compact_chunk_index(const char *index_json,
                                                    const char *directory);
static const char *const compiler_pipeline_counts[] = {
    "observed_invocations", "call_references",    "internal_resolved",   "external_dependency",
    "unresolved",           "dynamic_callable",   "unclassified",        "unlocated_invocations",
    "unlocated_references", "ambiguous_carriers", "sampled_diagnostics",
};

typedef struct {
    char *saved[sizeof(compiler_pipeline_env) / sizeof(compiler_pipeline_env[0])];
    char base[4096], root[4096], marker[4096];
    char self[4096];
} CompilerPipelineFixture;

typedef struct {
    char *canonical, *report, *compiler;
    int compiler_rows, compiler_edges, target_edges, target_compiler_edges, summaries;
    uint64_t counts[sizeof(compiler_pipeline_counts) / sizeof(compiler_pipeline_counts[0])];
    bool coverage_complete, counts_complete, analysis_limited;
    size_t go_unselected_files;
    cbm_incremental_route_t route;
    int workers;
} CompilerPipelineSnapshot;

static bool compiler_pipeline_git_run(const char *root, const char *const *args) {
#ifdef _WIN32
    const char *git = "C:/Program Files/Git/cmd/git.exe";
#else
    const char *git = "git";
#endif
    const char *argv[24] = {git, "-C", root, "-c", "init.defaultBranch=master",
                            "-c", "core.hooksPath="};
    size_t at = 7;
    for (size_t i = 0; args[i]; i++) {
        if (at + 1 >= sizeof(argv) / sizeof(*argv))
            return false;
        argv[at++] = args[i];
    }
    argv[at] = NULL;
    cbm_proc_opts_t opts = {.bin = git, .argv = argv, .strip_git_repo_env = true};
    cbm_proc_result_t result = {0};
    return cbm_subprocess_run(&opts, &result) == 0 &&
           result.outcome == CBM_PROC_CLEAN && result.exit_code == 0;
}

#define compiler_pipeline_git(root, ...) \
    compiler_pipeline_git_run((root), (const char *const[]){__VA_ARGS__, NULL})

static void compiler_pipeline_snapshot_free(CompilerPipelineSnapshot *snapshot) {
    free(snapshot->canonical);
    free(snapshot->report);
    free(snapshot->compiler);
    memset(snapshot, 0, sizeof(*snapshot));
}

static void compiler_pipeline_fixture_free(CompilerPipelineFixture *fixture) {
    cbm_pipeline_incremental_test_reset_faults();
    for (size_t i = 0; i < sizeof(compiler_pipeline_env) / sizeof(compiler_pipeline_env[0]); i++) {
        if (fixture->saved[i]) {
            (void)cbm_setenv(compiler_pipeline_env[i], fixture->saved[i], 1);
            cbm_free(CBM_MEM_CLASS_OTHER, fixture->saved[i]);
        } else {
            (void)cbm_unsetenv(compiler_pipeline_env[i]);
        }
    }
    if (fixture->base[0])
        th_rmtree(fixture->base);
}

static bool compiler_pipeline_transport(const CompilerPipelineFixture *fixture) {
#ifdef _WIN32
    return cbm_setenv("TEMP", fixture->base, 1) == 0 &&
           cbm_setenv("TMP", fixture->base, 1) == 0;
#else
    return cbm_setenv("TMPDIR", fixture->base, 1) == 0;
#endif
}

static bool compiler_pipeline_fixture(CompilerPipelineFixture *fixture) {
    memset(fixture, 0, sizeof(*fixture));
    for (size_t i = 0; i < sizeof(compiler_pipeline_env) / sizeof(compiler_pipeline_env[0]); i++) {
        fixture->saved[i] = cbm_env_dup(compiler_pipeline_env[i]);
        (void)cbm_unsetenv(compiler_pipeline_env[i]);
    }
    char pattern[] = ".tmp-resolution-tests/compiler-pipeline-XXXXXX";
    if (!cbm_mkdir_p(".tmp-resolution-tests", 0755) || !cbm_mkdtemp(pattern) ||
        !cbm_canonical_path(pattern, fixture->base, sizeof(fixture->base)))
        return false;
    cbm_normalize_path_sep(fixture->base);
    snprintf(fixture->root, sizeof(fixture->root), "%s/repo", fixture->base);
    snprintf(fixture->marker, sizeof(fixture->marker), "%s/helper-runs.txt", fixture->root);
    if (th_write_file(TH_PATH(fixture->root, "a.ts"), compiler_pipeline_source) != 0 ||
        th_write_file(TH_PATH(fixture->root, "b.js"), "export const value = 1;\n") != 0 ||
        th_write_file(TH_PATH(fixture->root, "c.tsx"), "const View = () => <div/>;\n") != 0)
        return false;
    /* More than 50 inputs select the real parallel path without changing the
     * three-file manifest required by the self-hosted TypeScript helper. */
    for (int i = 0; i < 55; i++) {
        char path[4096], source[96];
        snprintf(path, sizeof(path), "%s/pad%02d.py", fixture->root, i);
        snprintf(source, sizeof(source), "def pad_%d():\n    return %d\n", i, i);
        if (th_write_file(path, source) != 0)
            return false;
    }
    char cache[4096];
    snprintf(cache, sizeof(cache), "%s/cache", fixture->base);
    return cbm_http_server_resolve_binary_path(NULL, fixture->self, sizeof(fixture->self)) &&
           compiler_pipeline_git(fixture->root, "init", "-q") &&
           compiler_pipeline_git(fixture->root, "add", "--", ".") &&
           compiler_pipeline_transport(fixture) &&
           cbm_setenv("CBM_NODE_COMMAND", fixture->self, 1) == 0 &&
           cbm_setenv("CBM_TS_FACTS_HELPER", "__cbm_compiler_runner_helper", 1) == 0 &&
           cbm_setenv("CBM_CACHE_DIR", cache, 1) == 0;
}

static int compiler_pipeline_marker_count(const CompilerPipelineFixture *fixture) {
    FILE *file = cbm_fopen(fixture->marker, "rb");
    if (!file)
        return 0;
    int count = 0, character;
    while ((character = fgetc(file)) != EOF) {
        if (character == '\n')
            count++;
    }
    if (ferror(file))
        count = -1;
    fclose(file);
    return count;
}

static bool compiler_pipeline_mode(int mode) {
    return cbm_setenv("CBM_WORKERS", "4", 1) == 0 &&
           (mode == 0 ? cbm_setenv("CBM_INDEX_SINGLE_THREAD", "1", 1)
                      : cbm_unsetenv("CBM_INDEX_SINGLE_THREAD")) == 0 &&
           cbm_setenv("CBM_MEM_SPILL", mode == 2 ? "1" : "0", 1) == 0;
}

static bool compiler_pipeline_language(const CompilerPipelineSnapshot *snapshot,
                                       const char *language, const char *status, int files,
                                       int sites) {
    yyjson_doc *doc =
        snapshot->compiler ? yyjson_read(snapshot->compiler, strlen(snapshot->compiler), 0) : NULL;
    yyjson_val *entry = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), language) : NULL;
    const char *actual = yyjson_get_str(yyjson_obj_get(entry, "status"));
    bool ok = actual && strcmp(actual, status) == 0 &&
              (files < 0 || yyjson_get_sint(yyjson_obj_get(entry, "files")) == files) &&
              (sites < 0 || yyjson_get_sint(yyjson_obj_get(entry, "sites")) == sites);
    yyjson_doc_free(doc);
    return ok;
}

static int compiler_pipeline_hash_compare(const void *left, const void *right) {
    const cbm_file_hash_t *a = left, *b = right;
    return strcmp(a->rel_path, b->rel_path);
}

/* Canonical names and complete per-file counters survive node-id/generation
 * changes, so the same output also compares real compiler-helper runs. */
static bool compiler_pipeline_read(const char *database, const char *project,
                                   CompilerPipelineSnapshot *snapshot) {
    cbm_store_t *store = cbm_store_open_path(database);
    cbm_coverage_row_t *rows = NULL;
    int count = 0;
    cbm_coverage_meta_t meta = {0};
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
    yyjson_mut_val *summaries = doc ? yyjson_mut_arr(doc) : NULL;
    yyjson_mut_val *calls = doc ? yyjson_mut_arr(doc) : NULL;
    bool ok = store && root && summaries && calls &&
              cbm_store_coverage_meta_get(store, project, &meta) == CBM_STORE_OK &&
              cbm_store_coverage_get(store, project, &rows, &count) == CBM_STORE_OK;
    snapshot->coverage_complete = meta.recording_status &&
                                  strcmp(meta.recording_status, "complete") == 0 &&
                                  meta.hash_records_complete && meta.unresolved_calls_complete;
    snapshot->counts_complete = true;
    if (root)
        yyjson_mut_doc_set_root(doc, root);
    for (int i = 0; ok && i < count; i++) {
        bool compiler = strcmp(rows[i].kind, "compiler_facts") == 0;
        bool summary = strcmp(rows[i].kind, "call_summary") == 0;
        if (!compiler && !summary)
            continue;
        yyjson_doc *detail = yyjson_read(rows[i].detail, strlen(rows[i].detail), 0);
        yyjson_val *value = detail ? yyjson_doc_get_root(detail) : NULL;
        ok = yyjson_is_obj(value);
        if (ok && compiler) {
            snapshot->compiler_rows++;
            ok = snapshot->compiler_rows == 1 &&
                 strcmp(rows[i].rel_path, CBM_COMPILER_FACTS_COVERAGE_PATH) == 0;
            if (ok)
                snapshot->compiler = strdup(rows[i].detail);
            ok = ok && snapshot->compiler &&
                 yyjson_mut_obj_add_val(doc, root, "compiler_facts",
                                        yyjson_val_mut_copy(doc, value));
        }
        if (ok && summary) {
            snapshot->summaries++;
            yyjson_val *selection = yyjson_obj_get(value, "go_selection");
            if (selection) {
                ok = yyjson_equals_str(selection, "not_selected_by_go_list");
                snapshot->go_unselected_files++;
            }
            snapshot->counts_complete &= yyjson_is_true(yyjson_obj_get(value, "counts_complete"));
            snapshot->analysis_limited |= yyjson_is_true(yyjson_obj_get(value, "analysis_limited"));
            for (size_t j = 0;
                 j < sizeof(compiler_pipeline_counts) / sizeof(compiler_pipeline_counts[0]); j++) {
                yyjson_val *number = yyjson_obj_get(value, compiler_pipeline_counts[j]);
                ok = ok && yyjson_is_uint(number);
                snapshot->counts[j] += yyjson_get_uint(number);
            }
            yyjson_mut_val *entry = yyjson_mut_arr_add_obj(doc, summaries);
            ok = ok && entry && yyjson_mut_obj_add_strcpy(doc, entry, "path", rows[i].rel_path) &&
                 yyjson_mut_obj_add_val(doc, entry, "counts", yyjson_val_mut_copy(doc, value));
        }
        yyjson_doc_free(detail);
    }
    sqlite3_stmt *statement = NULL;
    const char *sql =
        "SELECT s.file_path,s.qualified_name,s.name,t.file_path,t.qualified_name,t.name,"
        "e.properties FROM edges e JOIN nodes s ON s.id=e.source_id"
        " JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND e.type='CALLS'"
        " AND t.label NOT IN ('Route','Process')"
        " ORDER BY s.file_path,s.qualified_name,t.file_path,t.qualified_name,e.properties";
    if (ok)
        ok = sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &statement, NULL) == SQLITE_OK &&
             sqlite3_bind_text(statement, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK;
    int step = SQLITE_DONE;
    while (ok && (step = sqlite3_step(statement)) == SQLITE_ROW) {
        const char *text[7];
        for (int i = 0; i < 7; i++)
            text[i] = (const char *)sqlite3_column_text(statement, i);
        yyjson_doc *properties = text[6] ? yyjson_read(text[6], strlen(text[6]), 0) : NULL;
        const char *strategy =
            properties ? yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(properties), "strategy"))
                       : NULL;
        bool compiler = strategy && strcmp(strategy, "lsp_compiler_static") == 0;
        bool target = text[0] && text[2] && text[3] && text[5] && strcmp(text[0], "a.ts") == 0 &&
                      strcmp(text[2], "Caller") == 0 && strcmp(text[3], "a.ts") == 0 &&
                      strcmp(text[5], "Target") == 0;
        snapshot->compiler_edges += compiler;
        snapshot->target_edges += target;
        snapshot->target_compiler_edges += target && compiler;
        yyjson_mut_val *entry = yyjson_mut_arr_add_obj(doc, calls);
        ok = entry && text[0] && text[1] && text[3] && text[4] && strategy &&
             yyjson_mut_obj_add_strcpy(doc, entry, "source_file", text[0]) &&
             yyjson_mut_obj_add_strcpy(doc, entry, "source", text[1]) &&
             yyjson_mut_obj_add_strcpy(doc, entry, "target_file", text[3]) &&
             yyjson_mut_obj_add_strcpy(doc, entry, "target", text[4]) &&
             yyjson_mut_obj_add_strcpy(doc, entry, "strategy", strategy) &&
             yyjson_mut_obj_add_val(doc, entry, "properties",
                                    yyjson_val_mut_copy(doc, yyjson_doc_get_root(properties)));
        yyjson_doc_free(properties);
    }
    ok = ok && step == SQLITE_DONE;
    sqlite3_finalize(statement);
    if (ok) {
        yyjson_mut_val *totals = yyjson_mut_obj_add_obj(doc, root, "totals");
        ok = totals && yyjson_mut_obj_add_uint(doc, totals, "files", snapshot->summaries);
        for (size_t i = 0;
             ok && i < sizeof(compiler_pipeline_counts) / sizeof(compiler_pipeline_counts[0]); i++)
            ok = yyjson_mut_obj_add_uint(doc, totals, compiler_pipeline_counts[i],
                                         snapshot->counts[i]);
        ok = ok &&
             yyjson_mut_obj_add_bool(doc, root, "coverage_complete", snapshot->coverage_complete) &&
             yyjson_mut_obj_add_bool(doc, root, "counts_complete", snapshot->counts_complete) &&
             yyjson_mut_obj_add_bool(doc, root, "analysis_limited", snapshot->analysis_limited) &&
             yyjson_mut_obj_add_uint(doc, root, "compiler_edges", snapshot->compiler_edges) &&
             yyjson_mut_obj_add_val(doc, root, "call_summaries", summaries) &&
             yyjson_mut_obj_add_val(doc, root, "calls", calls);
        snapshot->canonical = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
        ok = ok && snapshot->canonical;
    }
    cbm_file_hash_t *hashes = NULL;
    int hash_count = 0;
    char store_generation[64];
    if (ok)
        ok = cbm_store_generation(store, store_generation, sizeof(store_generation)) ==
                 CBM_STORE_OK &&
             cbm_store_get_file_hashes(store, project, &hashes, &hash_count) == CBM_STORE_OK &&
             meta.generation && meta.generation[0] && hash_count > 0;
    if (ok) {
        qsort(hashes, (size_t)hash_count, sizeof(*hashes), compiler_pipeline_hash_compare);
        yyjson_mut_val *identity = yyjson_mut_obj_add_obj(doc, root, "snapshot");
        yyjson_mut_val *sources =
            identity ? yyjson_mut_obj_add_arr(doc, identity, "source_hashes") : NULL;
        ok = sources && yyjson_mut_obj_add_strcpy(doc, identity, "generation", meta.generation) &&
             yyjson_mut_obj_add_strcpy(doc, identity, "store_generation", store_generation);
        for (int i = 0; ok && i < hash_count; i++) {
            yyjson_mut_val *source = yyjson_mut_arr_add_obj(doc, sources);
            ok = source && yyjson_mut_obj_add_strcpy(doc, source, "path", hashes[i].rel_path) &&
                 yyjson_mut_obj_add_strcpy(doc, source, "sha256", hashes[i].sha256) &&
                 yyjson_mut_obj_add_sint(doc, source, "size", hashes[i].size);
        }
        snapshot->report = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
        ok = ok && snapshot->report;
    }
    cbm_store_free_file_hashes(hashes, hash_count);
    yyjson_mut_doc_free(doc);
    cbm_store_free_coverage(rows, count);
    cbm_store_coverage_meta_clear(&meta);
    cbm_store_close(store);
    return ok;
}

static bool compiler_pipeline_run(const CompilerPipelineFixture *fixture, const char *name,
                                  CompilerPipelineSnapshot *snapshot) {
    char database[4096];
    snprintf(database, sizeof(database), "%s/%s.db", fixture->base, name);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_worker_count_test_reset();
    cbm_pipeline_t *pipeline = cbm_pipeline_new(fixture->root, database, CBM_MODE_FULL);
    bool ok = pipeline && cbm_pipeline_run(pipeline) == 0;
    snapshot->route = cbm_pipeline_incremental_test_last_route();
    snapshot->workers = cbm_pipeline_worker_count_test_last();
    ok = ok && compiler_pipeline_read(database, cbm_pipeline_project_name(pipeline), snapshot);
    cbm_pipeline_free(pipeline);
    return ok;
}

static bool compiler_pipeline_expected(const CompilerPipelineSnapshot *snapshot, bool compiler) {
    bool ok = snapshot->coverage_complete && snapshot->counts_complete &&
              !snapshot->analysis_limited && snapshot->summaries == 58 &&
              snapshot->counts[0] == 1 && snapshot->counts[2] == 1 && snapshot->target_edges == 1 &&
              snapshot->target_compiler_edges == (compiler ? 1 : 0) &&
              snapshot->compiler_edges == (compiler ? 1 : 0);
    if (!ok)
        fprintf(stderr,
                "compiler pipeline: coverage=%d counts=%d limited=%d files=%d "
                "invocations=%llu internal=%llu target=%d compiler=%d\n",
                snapshot->coverage_complete, snapshot->counts_complete, snapshot->analysis_limited,
                snapshot->summaries, (unsigned long long)snapshot->counts[0],
                (unsigned long long)snapshot->counts[2], snapshot->target_edges,
                snapshot->compiler_edges);
    return ok;
}

TEST(compiler_pipeline_seq_parallel_and_spill_persist_same_evidence) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_fixture(&fixture);
    CompilerPipelineSnapshot snapshots[3] = {0};
    static const char *const names[] = {"sequential", "parallel", "spill"};
    for (int i = 0; ok && i < 3; i++) {
        ok = compiler_pipeline_mode(i) &&
             compiler_pipeline_run(&fixture, names[i], &snapshots[i]) &&
             compiler_pipeline_expected(&snapshots[i], true) && snapshots[i].compiler_rows == 1 &&
             compiler_pipeline_language(&snapshots[i], "typescript", "complete", 3, 1) &&
             compiler_pipeline_language(&snapshots[i], "go", "disabled", 0, 0) &&
             snapshots[i].workers == (i == 0 ? 1 : 4) &&
             compiler_pipeline_marker_count(&fixture) == i + 1;
        if (ok && i > 0)
            ok = strcmp(snapshots[0].canonical, snapshots[i].canonical) == 0;
    }
    for (int i = 0; i < 3; i++)
        compiler_pipeline_snapshot_free(&snapshots[i]);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_python_import_confidence_matches_modes) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_fixture(&fixture) &&
              th_write_file(TH_PATH(fixture.root, "pad00.py"),
                            "import json\nfor i in range(12):\n    pass\n"
                            "def Caller():\n    for i in range(12):\n        pass\n") == 0 &&
              th_write_file(TH_PATH(fixture.root, "b.js"),
                            "export const value = 1;\nfunction range() {}\n") == 0 &&
              th_write_file(TH_PATH(fixture.root, "c.tsx"),
                            "const View = () => <div/>;\nfunction range() {}\n") == 0;
    CompilerPipelineSnapshot snapshots[3] = {0};
    static const char *const names[] = {"python-sequential", "python-parallel", "python-spill"};
    for (int i = 0; ok && i < 3; i++) {
        ok = compiler_pipeline_mode(i) &&
             compiler_pipeline_run(&fixture, names[i], &snapshots[i]) &&
             snapshots[i].coverage_complete && snapshots[i].counts_complete &&
             snapshots[i].workers == (i == 0 ? 1 : 4);
    }
    for (int i = 0; ok && i < 3; i++) {
        yyjson_doc *doc = yyjson_read(snapshots[i].canonical, strlen(snapshots[i].canonical), 0);
        yyjson_val *calls = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "calls") : NULL;
        int range_calls = 0;
        size_t index, maximum;
        yyjson_val *call;
        yyjson_arr_foreach(calls, index, maximum, call) {
            const char *source_file = yyjson_get_str(yyjson_obj_get(call, "source_file"));
            const char *target = yyjson_get_str(yyjson_obj_get(call, "target"));
            if (source_file && target && strcmp(source_file, "pad00.py") == 0 &&
                strcmp(target, "builtins.range") == 0) {
                range_calls++;
            }
        }
        ok = doc && range_calls == 2;
        yyjson_doc_free(doc);
        if (ok && i > 0) {
            ok = strcmp(snapshots[0].canonical, snapshots[i].canonical) == 0;
            if (!ok)
                fprintf(stderr, "Python CALLS properties differ: sequential=%s\n%s=%s\n",
                        snapshots[0].canonical, names[i], snapshots[i].canonical);
        }
    }
    for (int i = 0; i < 3; i++)
        compiler_pipeline_snapshot_free(&snapshots[i]);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_unchanged_context_noops_and_helper_toggles_rebuild) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_fixture(&fixture) && compiler_pipeline_mode(0);
    for (int phase = 0; ok && phase < 4; phase++) {
        bool enabled = phase != 2;
        ok = (enabled ? cbm_setenv("CBM_TS_FACTS_HELPER", "__cbm_compiler_runner_helper", 1)
                      : cbm_unsetenv("CBM_TS_FACTS_HELPER")) == 0;
        CompilerPipelineSnapshot snapshot = {0};
        ok = ok && compiler_pipeline_run(&fixture, "unchanged", &snapshot) &&
             compiler_pipeline_expected(&snapshot, enabled) &&
             snapshot.compiler_rows == (enabled ? 1 : 0) &&
             compiler_pipeline_marker_count(&fixture) == (phase < 2 ? phase + 1 : phase);
        if (ok && enabled)
            ok = compiler_pipeline_language(&snapshot, "typescript", "complete", 3, 1);
        if (ok && phase > 0)
            ok = snapshot.route ==
                 (phase == 1 ? CBM_INCREMENTAL_ROUTE_NOOP : CBM_INCREMENTAL_ROUTE_FORCED_FULL);
        compiler_pipeline_snapshot_free(&snapshot);
    }
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_changed_dependency_key_rebuilds_unchanged_sources) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_fixture(&fixture) && compiler_pipeline_mode(0);
    static const int runs[] = {1, 2, 4, 5};
    for (int phase = 0; ok && phase < 4; phase++) {
        ok = cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE",
                        phase < 2 ? "cached" : "dependency_changed", 1) == 0;
        CompilerPipelineSnapshot snapshot = {0};
        ok = ok && compiler_pipeline_run(&fixture, "dependency-key", &snapshot) &&
             compiler_pipeline_expected(&snapshot, true) &&
             compiler_pipeline_language(&snapshot, "typescript", "complete", 3, 1) &&
             compiler_pipeline_marker_count(&fixture) == runs[phase];
        if (ok && phase)
            ok = snapshot.route ==
                 (phase == 2 ? CBM_INCREMENTAL_ROUTE_FORCED_FULL : CBM_INCREMENTAL_ROUTE_NOOP);
        compiler_pipeline_snapshot_free(&snapshot);
    }
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static bool compiler_pipeline_database_digest(const char *path, unsigned char digest[32]) {
    FILE *file = cbm_fopen(path, "rb");
    if (!file)
        return false;
    cbm_sha256_ctx hash;
    cbm_sha256_init(&hash);
    unsigned char buffer[8192];
    size_t length;
    while ((length = fread(buffer, 1, sizeof(buffer), file)) != 0)
        cbm_sha256_update(&hash, buffer, length);
    bool ok = !ferror(file);
    ok = fclose(file) == 0 && ok;
    if (ok)
        cbm_sha256_final(&hash, digest);
    return ok;
}

TEST(compiler_pipeline_exact_partial_noops_and_evidence_changes_force_full) {
    CompilerPipelineFixture fixture;
    static const char source[] =
        "function Outer(){function Target(){};Target();const broken: Missing=1;} export{};\n";
    bool ok = compiler_pipeline_fixture(&fixture) && compiler_pipeline_mode(0) &&
              th_write_file(TH_PATH(fixture.root, "a.ts"), source) == 0 &&
              cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "local_targets", 1) == 0;
    CompilerPipelineSnapshot before = {0}, same = {0};
    char database[4096];
    snprintf(database, sizeof(database), "%s/partial-exact.db", fixture.base);
    unsigned char before_digest[32], same_digest[32];
    ok = ok && compiler_pipeline_run(&fixture, "partial-exact", &before) &&
         compiler_pipeline_language(&before, "typescript", "partial", 3, 1) &&
         before.compiler_edges == 1 && compiler_pipeline_marker_count(&fixture) == 1 &&
         compiler_pipeline_database_digest(database, before_digest) &&
         cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "local_targets_cached", 1) == 0 &&
         compiler_pipeline_run(&fixture, "partial-exact", &same) &&
         same.route == CBM_INCREMENTAL_ROUTE_NOOP &&
         compiler_pipeline_marker_count(&fixture) == 2 &&
         strcmp(before.report, same.report) == 0 &&
         compiler_pipeline_database_digest(database, same_digest) &&
         memcmp(before_digest, same_digest, sizeof(before_digest)) == 0;
    compiler_pipeline_snapshot_free(&before);
    compiler_pipeline_snapshot_free(&same);

    /* The package path changes verified evidence, with the same context, count and key. */
    const char *modes[] = {"local_targets_evidence", "local_targets_cached"};
    for (size_t i = 0; ok && i < sizeof(modes) / sizeof(*modes); i++) {
        CompilerPipelineSnapshot snapshot = {0};
        ok = cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", modes[i], 1) == 0 &&
             compiler_pipeline_run(&fixture, "partial-exact", &snapshot) &&
             snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
             compiler_pipeline_language(&snapshot, "typescript", "partial", 3, 1);
        compiler_pipeline_snapshot_free(&snapshot);
    }

    const char *mutations[] = {
        "UPDATE index_coverage SET detail=json_remove(detail,'$.typescript.evidence')"
        " WHERE rel_path='.compiler-facts' AND kind='compiler_facts'",
        "UPDATE index_coverage SET detail=json_set(detail,"
        "'$.typescript.context.projects[0].diagnostics[0].message','Changed diagnostic')"
        " WHERE rel_path='.compiler-facts' AND kind='compiler_facts'",
        "UPDATE index_coverage SET detail=json_set(detail,"
        "'$.typescript.profile','lexical_target_v2')"
        " WHERE rel_path='.compiler-facts' AND kind='compiler_facts'",
    };
    for (size_t i = 0; ok && i < sizeof(mutations) / sizeof(*mutations); i++) {
        cbm_store_t *store = cbm_store_open_path(database);
        ok = store && sqlite3_exec(cbm_store_get_db(store), mutations[i], NULL, NULL, NULL) ==
                          SQLITE_OK &&
             sqlite3_changes(cbm_store_get_db(store)) == 1;
        cbm_store_close(store);
        CompilerPipelineSnapshot snapshot = {0};
        ok = ok && compiler_pipeline_run(&fixture, "partial-exact", &snapshot) &&
             snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
             compiler_pipeline_language(&snapshot, "typescript", "partial", 3, 1);
        compiler_pipeline_snapshot_free(&snapshot);
    }
    CompilerPipelineSnapshot changed = {0};
    /* Any whole-manifest source change stays on full, even outside TypeScript. */
    ok = ok && th_write_file(TH_PATH(fixture.root, "pad00.py"), "def changed():\n    return 1\n") ==
                   0 &&
         compiler_pipeline_run(&fixture, "partial-exact", &changed) &&
         changed.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
         compiler_pipeline_language(&changed, "typescript", "partial", 3, 1);
    compiler_pipeline_snapshot_free(&changed);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_malformed_helper_downgrades_and_retains_native_call) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_fixture(&fixture) && compiler_pipeline_mode(1);
    for (int phase = 0; ok && phase < 2; phase++) {
        if (phase)
            ok = cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "malformed", 1) == 0;
        CompilerPipelineSnapshot snapshot = {0};
        ok = ok && compiler_pipeline_run(&fixture, "downgrade", &snapshot) &&
             compiler_pipeline_expected(&snapshot, phase == 0) && snapshot.compiler_rows == 1 &&
             compiler_pipeline_marker_count(&fixture) == (phase ? 3 : 1) &&
             compiler_pipeline_language(&snapshot, "typescript", phase ? "degraded" : "complete", 3,
                                        phase ? 0 : 1);
        if (ok && phase)
            ok = snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
                 strstr(snapshot.compiler, "unsupported or incomplete compiler snapshot");
        compiler_pipeline_snapshot_free(&snapshot);
    }
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static void compiler_go_set_str(yyjson_mut_doc *doc, yyjson_mut_val *object, const char *key,
                                const char *value) {
    yyjson_mut_obj_remove_key(object, key);
    yyjson_mut_obj_add_strcpy(doc, object, key, value);
}

static const char compiler_go_external_alias[] =
    "package leaf\n"
    "import (web \"net/http\"; proc \"os/exec\"; bad \"example.org/other\"; \"reflect\")\n"
    "func Target() {}\n"
    "func Health(w web.ResponseWriter, r *web.Request) {}\n"
    "func Caller(addr string) {\n"
    " Target()\n"
    " _ = reflect.TypeFor[string]()\n"
    " _ = reflect.TypeFor[int]()\n"
    " Health := func(w web.ResponseWriter, r *web.Request) {}\n"
    " web.HandleFunc(\"/alias\", Health)\n"
    " web.Handle(\"/alias-handle\", nil)\n"
    " proc.Command(\"alias-bin\")\n"
    " proc.CommandContext(nil, \"alias-context\")\n"
    " proc.Command(\"unproven-bin\" + addr)\n"
    " web.Get(\"https://api.example.org/real\")\n"
    " web.Get(\"http://\" + addr + \"/dynamic-middle\")\n"
    " web.Get(addr + \"/dynamic-suffix\")\n"
    " web.Get(\"https://api.example.org/dynamic-prefix\" + addr)\n"
    " web.HandleFunc(\"/dynamic-route\" + addr, Health)\n"
    " bad.HandleFunc(\"/other-library\", Health)\n"
    " bad.Command(\"other-bin\")\n"
    " header := web.Header{}\n"
    " header.Get(\"https://api.example.org/header\")\n"
    " header.Set(\"/header\", \"value\")\n"
    "}\n"
    "func Shadow(web interface{HandleFunc(string, any); Handle(string, any)}, "
    "proc interface{Command(string)}) {\n"
    " web.HandleFunc(\"/shadow\", nil)\n"
    " web.Handle(\"/dynamic\", nil)\n"
    " proc.Command(\"shadow-bin\")\n"
    "}\n"
    "func Indexed(callbacks []func(), i int) {\n"
    " callbacks[i]()\n"
    "}\n"
    "func IndexedArgument(callbacks []func(int), i int) {\n"
    " callbacks[i](1)\n"
    "}\n"
    "func Literal() { func() {}() }\n"
    "func Returned(makeFn func() func()) { makeFn()() }\n"
    "func Pointer(ptr *func()) { (*ptr)() }\n"
    "func Received(queue chan func()) { (<-queue)() }\n"
    "func Asserted(value any) { value.(func())() }\n"
    "func Parenthesized(fn func()) { (fn)() }\n"
    "var Global = func() int { return 1 }()\n"
    "type Count int\n"
    "func NonCalls(values []int) { _ = max(1, 2); _ = Count(1) }\n"
    "func ShadowedBuiltin(len func([]int) int, values []int) { _ = len(values[:]) }\n";
static const char compiler_go_external_dot[] =
    "package mid\n"
    "import (. \"net/http\"; . \"os/exec\")\n"
    "func Target() {}\n"
    "func Health(w ResponseWriter, r *Request) {}\n"
    "func Caller(addr string) {\n"
    " Target()\n"
    " HandleFunc(\"/dot\", Health)\n"
    " Handle(\"/dot-handle\", nil)\n"
    " Command(\"dot-bin\")\n"
    " CommandContext(nil, \"dot-context\")\n"
    " CommandContext(nil, \"unproven-context\" + addr)\n"
    "}\n"
    "func Count(value int) int { return value }\n"
    "func ShadowedConversion() { _ = Count(3) }\n";

static bool compiler_go_external_snapshot(yyjson_mut_doc *doc, yyjson_val *files) {
    static const struct {
        bool dot;
        const char *invocation, *package, *name, *dispatch;
        bool header;
        const char *callee;
    } cases[] = {
        {false, "reflect.TypeFor[string]()", "reflect", "TypeFor", "static", false, NULL},
        {false, "web.HandleFunc(\"/alias\", Health)", "net/http", "HandleFunc", "static", false,
         NULL},
        {false, "web.Handle(\"/alias-handle\", nil)", "net/http", "Handle", "static", false, NULL},
        {false, "proc.Command(\"alias-bin\")", "os/exec", "Command", "static", false, NULL},
        {false, "proc.CommandContext(nil, \"alias-context\")", "os/exec", "CommandContext",
         "static", false, NULL},
        {false, "proc.Command(\"unproven-bin\" + addr)", "os/exec", "Command", "static", false,
         NULL},
        {false, "web.Get(\"https://api.example.org/real\")", "net/http", "Get", "static", false,
         NULL},
        {false, "web.Get(\"http://\" + addr + \"/dynamic-middle\")", "net/http", "Get", "static",
         false, NULL},
        {false, "web.Get(addr + \"/dynamic-suffix\")", "net/http", "Get", "static", false, NULL},
        {false, "web.Get(\"https://api.example.org/dynamic-prefix\" + addr)", "net/http", "Get",
         "static", false, NULL},
        {false, "web.HandleFunc(\"/dynamic-route\" + addr, Health)", "net/http", "HandleFunc",
         "static", false, NULL},
        {false, "bad.HandleFunc(\"/other-library\", Health)", "example.org/other", "HandleFunc",
         "static", false, NULL},
        {false, "bad.Command(\"other-bin\")", "example.org/other", "Command", "static", false,
         NULL},
        {false, "header.Get(\"https://api.example.org/header\")", "net/http", "Get", "static", true,
         NULL},
        {false, "header.Set(\"/header\", \"value\")", "net/http", "Set", "static", true, NULL},
        {false, "web.HandleFunc(\"/shadow\", nil)", "net/http", "HandleFunc", "interface", false,
         NULL},
        {false, "web.Handle(\"/dynamic\", nil)", "net/http", "Handle", "dynamic", false, NULL},
        {false, "proc.Command(\"shadow-bin\")", "os/exec", "Command", "unknown", false, NULL},
        {false, "callbacks[i](1)", "example.org/other", "callbacks", "function_value", false, NULL},
        {false, "func() {}()", "example.org/other", "Literal", "function_value", false,
         "func() {}"},
        {false, "makeFn()()", "example.org/other", "Returned", "function_value", false, "makeFn()"},
        {false, "(*ptr)()", "example.org/other", "Pointer", "function_value", false, "(*ptr)"},
        {false, "(<-queue)()", "example.org/other", "Received", "function_value", false,
         "(<-queue)"},
        {false, "value.(func())()", "example.org/other", "Asserted", "function_value", false,
         "value.(func())"},
        {false, "(fn)()", "example.org/other", "Parenthesized", "function_value", false, "(fn)"},
        {false, "func() int { return 1 }()", "example.org/other", "Global", "function_value",
         false, "func() int { return 1 }"},
        {true, "HandleFunc(\"/dot\", Health)", "net/http", "HandleFunc", "static", false, NULL},
        {true, "Handle(\"/dot-handle\", nil)", "net/http", "Handle", "static", false, NULL},
        {true, "Command(\"dot-bin\")", "os/exec", "Command", "static", false, NULL},
        {true, "CommandContext(nil, \"dot-context\")", "os/exec", "CommandContext", "static", false,
         NULL},
        {true, "CommandContext(nil, \"unproven-context\" + addr)", "os/exec", "CommandContext",
         "static", false, NULL},
        {false, "max(1, 2)", "", "max", "builtin", false, NULL},
        {false, "Count(1)", "", "Count", "conversion", false, NULL},
        {false, "len(values[:])", "example.org/other", "len", "function_value", false, NULL},
        {true, "Count(3)", "example.org/fixture/mid", "Count", "static", false, NULL},
    };
    yyjson_mut_val *object = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *symbols = yyjson_mut_obj_get(object, "symbols");
    yyjson_mut_val *sites = yyjson_mut_obj_get(object, "sites");
    yyjson_mut_val *types = yyjson_mut_obj_get(object, "types");
    uint64_t header_id = yyjson_mut_arr_size(types) + 1;
    yyjson_mut_val *header = yyjson_mut_arr_add_obj(doc, types);
    yyjson_mut_obj_add_uint(doc, header, "id", header_id);
    yyjson_mut_obj_add_str(doc, header, "kind", "named");
    yyjson_mut_obj_add_str(doc, header, "package", "net/http");
    yyjson_mut_obj_add_str(doc, header, "name", "Header");
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        const char *source = cases[i].dot ? compiler_go_external_dot : compiler_go_external_alias;
        const char *path = cases[i].dot ? "mid/mid.go" : "leaf/leaf.go";
        const char *package_id = cases[i].dot ? "example.org/fixture/mid" : "example.org/fixture/leaf";
        const char *call = strstr(source, cases[i].invocation), *hash = NULL;
        for (size_t j = 0; j < yyjson_arr_size(files); j++) {
            yyjson_val *file = yyjson_arr_get(files, j);
            if (yyjson_equals_str(yyjson_obj_get(file, "path"), path))
                hash = yyjson_get_str(yyjson_obj_get(file, "sha256"));
        }
        if (!call || !hash)
            return false;
        bool noncall = strcmp(cases[i].dispatch, "builtin") == 0 ||
                       strcmp(cases[i].dispatch, "conversion") == 0;
        bool internal = strcmp(cases[i].package, package_id) == 0;
        uint64_t id = noncall ? 0 : yyjson_mut_arr_size(symbols) + 1;
        if (!noncall) {
            yyjson_mut_val *symbol = yyjson_mut_arr_add_obj(doc, symbols);
            yyjson_mut_obj_add_uint(doc, symbol, "id", id);
            yyjson_mut_obj_add_str(doc, symbol, "kind", cases[i].header ? "method" : "function");
            yyjson_mut_obj_add_str(doc, symbol, "name", cases[i].name);
            yyjson_mut_obj_add_str(doc, symbol, "package", cases[i].package);
            yyjson_mut_obj_add_uint(doc, symbol, "type", 1);
            if (cases[i].header)
                yyjson_mut_obj_add_uint(doc, symbol, "receiver", header_id);
            yyjson_mut_obj_add_bool(doc, symbol, "internal", internal);
            yyjson_mut_obj_add_str(doc, symbol, "location_status", internal ? "exact" : "export_only");
            if (internal) {
                const char *declaration = strstr(source, "func Count(");
                const char *end = declaration ? strchr(declaration, '}') : NULL;
                if (!end)
                    return false;
                yyjson_mut_obj_add_str(doc, symbol, "package_id", package_id);
                yyjson_mut_val *location = yyjson_mut_obj_add_obj(doc, symbol, "declaration");
                yyjson_mut_obj_add_str(doc, location, "path", path);
                yyjson_mut_obj_add_strcpy(doc, location, "sha256", hash);
                yyjson_mut_obj_add_uint(doc, location, "start", (uint64_t)(declaration - source));
                yyjson_mut_obj_add_uint(doc, location, "end", (uint64_t)(end - source + 1));
                yyjson_mut_obj_add_uint(doc, location, "name_start",
                                        (uint64_t)(declaration - source + 5));
                yyjson_mut_obj_add_uint(doc, location, "name_end",
                                        (uint64_t)(declaration - source + 10));
            }
        }
        yyjson_mut_val *site = yyjson_mut_arr_add_obj(doc, sites);
        yyjson_mut_obj_add_str(doc, site, "package_id", package_id);
        yyjson_mut_obj_add_str(doc, site, "path", path);
        yyjson_mut_obj_add_strcpy(doc, site, "sha256", hash);
        yyjson_mut_obj_add_uint(doc, site, "start", (uint64_t)(call - source));
        yyjson_mut_obj_add_uint(doc, site, "end",
                                (uint64_t)(call - source + strlen(cases[i].invocation)));
        yyjson_mut_obj_add_uint(doc, site, "callee_start", (uint64_t)(call - source));
        yyjson_mut_obj_add_uint(doc, site, "callee_end",
                                cases[i].callee ? (uint64_t)(call - source + strlen(cases[i].callee))
                                                : (uint64_t)(strchr(call, '(') - source));
        yyjson_mut_obj_add_str(doc, site, "dispatch", cases[i].dispatch);
        yyjson_mut_obj_add_str(doc, site, "target_package", cases[i].package);
        yyjson_mut_obj_add_uint(doc, site, "target_symbol", id);
        yyjson_mut_obj_add_uint(doc, site, "type", 1);
    }
    return true;
}

static char *compiler_go_index_snapshot(const char *root, const char *cache_directory,
                                       yyjson_val *files, bool partial) {
    const char *selected = "solo/solo.go", *failed = "leaf/leaf.go";
    const char *failed_id = "example.org/fixture/leaf";
    const char *failed_key =
        "1111111111111111111111111111111111111111111111111111111111111111";
    const char *hash = NULL;
    for (size_t i = 0; i < yyjson_arr_size(files); i++) {
        yyjson_val *file = yyjson_arr_get(files, i);
        if (yyjson_equals_str(yyjson_obj_get(file, "path"), selected))
            hash = yyjson_get_str(yyjson_obj_get(file, "sha256"));
    }
    char *snapshot = hash ? test_compiler_facts_fixture_json(root, true, selected, hash) : NULL;
    char *index = snapshot ? test_compiler_facts_package_index(snapshot, cache_directory) : NULL;
    yyjson_doc *base = index ? yyjson_read(index, strlen(index), 0) : NULL;
    yyjson_mut_doc *doc = base ? yyjson_doc_mut_copy(base, NULL) : NULL;
    free(snapshot);
    free(index);
    yyjson_doc_free(base);
    if (!doc)
        return NULL;
    yyjson_mut_val *object = yyjson_mut_doc_get_root(doc);
    yyjson_mut_obj_remove_key(object, "files");
    yyjson_mut_val *manifest = yyjson_mut_obj_add_arr(doc, object, "files");
    for (size_t i = 0; i < yyjson_arr_size(files); i++) {
        yyjson_val *file = yyjson_arr_get(files, i);
        const char *path = yyjson_get_str(yyjson_obj_get(file, "path"));
        bool complete = path && strcmp(path, selected) == 0;
        bool blocked = partial && path && strcmp(path, failed) == 0;
        yyjson_mut_val *entry = yyjson_val_mut_copy(doc, file);
        yyjson_mut_obj_add_str(doc, entry, "selection",
                               complete || blocked ? "selected" : "not_selected");
        yyjson_mut_val *members = yyjson_mut_obj_add_arr(doc, entry, "package_ids");
        if (complete || blocked)
            yyjson_mut_arr_add_str(doc, members,
                                   complete ? "example.org/fixture" : failed_id);
        else {
            yyjson_mut_obj_add_str(doc, entry, "reason", "not_selected_by_go_list");
            if (!cbm_file_exists(TH_PATH(root, ".git/selection-error")))
                yyjson_mut_obj_add_bool(doc, entry, "selection_verified", true);
        }
        yyjson_mut_arr_add_val(manifest, entry);
    }
    if (partial) {
        compiler_go_set_str(doc, object, "status", "partial");
        yyjson_mut_obj_remove_key(object, "complete");
        yyjson_mut_obj_add_bool(doc, object, "complete", false);
        yyjson_mut_val *entry = yyjson_mut_arr_add_obj(
            doc, yyjson_mut_obj_get(object, "packages"));
        yyjson_mut_obj_add_str(doc, entry, "id", failed_id);
        yyjson_mut_obj_add_str(doc, entry, "path", failed_id);
        char directory[4096];
        snprintf(directory, sizeof(directory), "%s/leaf", root);
        yyjson_mut_obj_add_strcpy(doc, entry, "dir", directory);
        yyjson_mut_obj_add_str(doc, entry, "name", "leaf");
        yyjson_mut_obj_add_str(doc, entry, "for_test", "");
        yyjson_mut_obj_add_bool(doc, entry, "ill_typed", true);
        yyjson_mut_obj_add_str(doc, entry, "status", "ill_typed");
        yyjson_mut_obj_add_str(doc, entry, "reason", "dependency_unavailable");
        yyjson_mut_obj_add_str(doc, entry, "key", failed_key);
        yyjson_mut_val *paths = yyjson_mut_obj_add_arr(doc, entry, "files");
        yyjson_mut_arr_add_str(doc, paths, failed);
        yyjson_mut_obj_add_null(doc, entry, "fragment");
        yyjson_mut_val *errors = yyjson_mut_obj_add_arr(doc, entry, "errors");
        yyjson_mut_arr_add_str(doc, errors, "offline dependency unavailable");
        yyjson_mut_val *cache = yyjson_mut_obj_get(object, "cache");
        yyjson_mut_obj_add_str(doc, yyjson_mut_obj_get(cache, "package_keys"), failed_id,
                               failed_key);
        paths = yyjson_mut_obj_add_arr(
            doc, yyjson_mut_obj_get(cache, "package_files"), failed_id);
        yyjson_mut_arr_add_str(doc, paths, failed);
    }
    yyjson_mut_obj_remove_key(object, "summary");
    yyjson_mut_val *summary = yyjson_mut_obj_add_obj(doc, object, "summary");
    uint64_t selected_count = partial ? 2 : 1;
    yyjson_mut_obj_add_uint(doc, summary, "manifest_files", yyjson_arr_size(files));
    yyjson_mut_obj_add_uint(doc, summary, "selected_files", selected_count);
    yyjson_mut_obj_add_uint(doc, summary, "not_selected_files",
                            yyjson_arr_size(files) - selected_count);
    yyjson_mut_obj_add_uint(doc, summary, "selected_packages", selected_count);
    yyjson_mut_obj_add_uint(doc, summary, "complete_packages", 1);
    yyjson_mut_obj_add_uint(doc, summary, "failed_packages", partial ? 1 : 0);
    yyjson_mut_obj_add_uint(doc, summary, "authoritative_files", 1);
    yyjson_mut_obj_add_uint(doc, summary, "variant_blocked_files", partial ? 1 : 0);
    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return json;
}

/* A supervised, deterministic compiler producer for native routing tests.
 * Package keys model leaf -> mid -> app plus a test variant and independent solo. */
int cbm_test_compiler_pipeline_go_helper(int argc, char **argv) {
    const char *mode = getenv("CBM_COMPILER_GO_TEST_MODE");
    if (!mode || !mode[0])
        return -1;
    const char *root = NULL, *manifest = NULL, *cache_directory = NULL;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--root") == 0)
            root = argv[i + 1];
        else if (strcmp(argv[i], "--manifest") == 0)
            manifest = argv[i + 1];
        else if (strcmp(argv[i], "--cache") == 0)
            cache_directory = argv[i + 1];
    }
    if (!root || !manifest)
        return 71;
    char marker[4096], data[65536];
    snprintf(marker, sizeof(marker), "%s/helper-runs.txt", root);
    FILE *output = cbm_fopen(marker, "ab"), *input = cbm_fopen(manifest, "rb");
    bool marked = output && fputs("run\n", output) >= 0;
    if (output)
        marked = fclose(output) == 0 && marked;
    size_t length = input ? fread(data, 1, sizeof(data), input) : 0;
    bool read = input && feof(input) && !ferror(input);
    if (input)
        fclose(input);
    yyjson_doc *manifest_doc = read ? yyjson_read(data, length, 0) : NULL;
    yyjson_val *files = yyjson_obj_get(yyjson_doc_get_root(manifest_doc), "files");
    if (marked && files && strcmp(mode, "timed_out") == 0) {
        yyjson_doc_free(manifest_doc);
        return puts("{\"schema\":4,\"kind\":\"go_chunk_index\",\"profile\":\"chunk_index_v2\","
                    "\"status\":\"partial\",\"complete\":false,\"inventory_complete\":false,"
                    "\"errors\":[\"context deadline exceeded\"]}") < 0 ? 72 : 0;
    }
    if (marked && cache_directory &&
        (strcmp(mode, "partial_index") == 0 || strcmp(mode, "complete_index") == 0 ||
         strcmp(mode, "chunk_index") == 0 || strcmp(mode, "compact_chunk_index") == 0)) {
        char *json = compiler_go_index_snapshot(root, cache_directory, files,
                                                strcmp(mode, "partial_index") == 0);
        if (json && (strcmp(mode, "chunk_index") == 0 ||
                     strcmp(mode, "compact_chunk_index") == 0)) {
            char *chunk = test_compiler_facts_chunk_index(json, cache_directory);
            free(json);
            json = chunk;
            if (json && strcmp(mode, "compact_chunk_index") == 0) {
                chunk = test_compiler_facts_compact_chunk_index(json, cache_directory);
                free(json);
                json = chunk;
            }
            if (json && th_write_file(TH_PATH(root, ".git/chunk-directory.txt"),
                                       cache_directory) != 0) {
                free(json);
                json = NULL;
            }
        }
        bool written = json && fputs(json, stdout) >= 0 && fflush(stdout) == 0;
        free(json);
        yyjson_doc_free(manifest_doc);
        return written ? 0 : 72;
    }
    bool physical_identity = strcmp(mode, "physical_identity") == 0;
    const char *leaf_path = physical_identity ? "leaf/leaf_linux.go" : "leaf/leaf.go";
    const char *leaf_hash = NULL;
    for (size_t i = 0; i < yyjson_arr_size(files); i++) {
        yyjson_val *file = yyjson_arr_get(files, i);
        if (yyjson_equals_str(yyjson_obj_get(file, "path"), leaf_path))
            leaf_hash = yyjson_get_str(yyjson_obj_get(file, "sha256"));
    }
    char *base = marked && leaf_hash
                     ? test_compiler_facts_fixture_json(root, true, leaf_path, leaf_hash)
                     : NULL;
    yyjson_doc *base_doc = base ? yyjson_read(base, strlen(base), 0) : NULL;
    yyjson_mut_doc *doc = base_doc ? yyjson_doc_mut_copy(base_doc, NULL) : NULL;
    free(base);
    yyjson_doc_free(base_doc);
    if (!doc) {
        yyjson_doc_free(manifest_doc);
        return 72;
    }
    yyjson_mut_val *object = yyjson_mut_doc_get_root(doc);
    yyjson_mut_obj_remove_key(object, "files");
    yyjson_mut_obj_add_val(doc, object, "files", yyjson_val_mut_copy(doc, files));
    yyjson_mut_val *packages = yyjson_mut_obj_get(object, "packages");
    yyjson_mut_val *symbols = yyjson_mut_obj_get(object, "symbols");
    yyjson_mut_val *sites = yyjson_mut_obj_get(object, "sites");
    yyjson_mut_arr_clear(packages);
    yyjson_mut_arr_clear(symbols);
    yyjson_mut_arr_clear(sites);
    yyjson_mut_val *cache = yyjson_mut_obj_get(object, "cache");
    yyjson_mut_obj_remove_key(cache, "package_keys");
    yyjson_mut_obj_remove_key(cache, "package_files");
    yyjson_mut_val *keys = yyjson_mut_obj_add_obj(doc, cache, "package_keys");
    yyjson_mut_val *members = yyjson_mut_obj_add_obj(doc, cache, "package_files");
    static const char *const names[] = {"leaf", "leaf_variant", "mid", "app", "solo"};
    static const char *const ids[] = {
        "example.org/fixture/leaf", "example.org/fixture/leaf [example.org/fixture/leaf.test]",
        "example.org/fixture/mid", "example.org/fixture/app", "example.org/fixture/solo"};
    char package_keys[5][65] = {{0}};
    const char *external = getenv("CBM_COMPILER_GO_TEST_DEPENDENCY");
    for (int p = 0; p < 5; p++) {
        cbm_sha256_ctx digest;
        cbm_sha256_init(&digest);
        if (p == 0 && external)
            cbm_sha256_update(&digest, external, strlen(external));
        if (p == 1 || p == 2)
            cbm_sha256_update(&digest, package_keys[0], 64);
        if (p == 3)
            cbm_sha256_update(&digest, package_keys[2], 64);
        yyjson_mut_val *entry = yyjson_mut_arr_add_obj(doc, packages);
        yyjson_mut_obj_add_str(doc, entry, "id", ids[p]);
        yyjson_mut_obj_add_str(doc, entry, "path", p == 1 ? ids[0] : ids[p]);
        yyjson_mut_obj_add_bool(doc, entry, "ill_typed", false);
        yyjson_mut_val *paths = yyjson_mut_obj_add_arr(doc, members, ids[p]);
        for (size_t i = 0; i < yyjson_arr_size(files); i++) {
            yyjson_val *file = yyjson_arr_get(files, i);
            const char *path = yyjson_get_str(yyjson_obj_get(file, "path"));
            const char *hash = yyjson_get_str(yyjson_obj_get(file, "sha256"));
            const char *group = p == 1 ? names[0] : names[p];
            size_t group_len = strlen(group), path_len = strlen(path);
            bool test = path_len >= 8 && strcmp(path + path_len - 8, "_test.go") == 0;
            if (strncmp(path, group, group_len) != 0 || path[group_len] != '/' ||
                (test && p != 1))
                continue;
            /* The synthetic variants own disjoint platform files. Target
             * declarations must remain members of their exact package ID. */
            if (physical_identity &&
                ((p == 0 && strcmp(path, "leaf/leaf_windows.go") == 0) ||
                 (p == 1 && strcmp(path, "leaf/leaf_windows.go") != 0)))
                continue;
            yyjson_mut_arr_add_strcpy(doc, paths, path);
            cbm_sha256_update(&digest, path, path_len);
            cbm_sha256_update(&digest, hash, strlen(hash));
            if ((p == 1 && !physical_identity) || test)
                continue;
            char *json = test_compiler_facts_fixture_json(root, true, path, hash);
            yyjson_doc *fragment = json ? yyjson_read(json, strlen(json), 0) : NULL;
            yyjson_val *value = yyjson_doc_get_root(fragment);
            if (value) {
                yyjson_mut_val *symbol = yyjson_val_mut_copy(
                    doc, yyjson_arr_get_first(yyjson_obj_get(value, "symbols")));
                yyjson_mut_val *site = yyjson_val_mut_copy(
                    doc, yyjson_arr_get_first(yyjson_obj_get(value, "sites")));
                size_t id = yyjson_mut_arr_size(symbols) + 1;
                yyjson_mut_obj_remove_key(symbol, "id");
                yyjson_mut_obj_add_uint(doc, symbol, "id", id);
                compiler_go_set_str(doc, symbol, "package_id", ids[p]);
                compiler_go_set_str(doc, symbol, "package", p == 1 ? ids[0] : ids[p]);
                compiler_go_set_str(doc, site, "package_id", ids[p]);
                compiler_go_set_str(doc, site, "target_package", p == 1 ? ids[0] : ids[p]);
                yyjson_mut_obj_remove_key(site, "target_symbol");
                yyjson_mut_obj_add_uint(doc, site, "target_symbol", id);
                yyjson_mut_arr_add_val(symbols, symbol);
                yyjson_mut_arr_add_val(sites, site);
            }
            yyjson_doc_free(fragment);
            free(json);
        }
        uint8_t bytes[32];
        cbm_sha256_final(&digest, bytes);
        static const char hex[] = "0123456789abcdef";
        for (int i = 0; i < 32; i++) {
            package_keys[p][i * 2] = hex[bytes[i] >> 4];
            package_keys[p][i * 2 + 1] = hex[bytes[i] & 15];
        }
        yyjson_mut_obj_add_strcpy(doc, keys, ids[p], package_keys[p]);
    }
    char snapshot_hash[65];
    char *key_json = yyjson_mut_val_write(keys, 0, NULL);
    cbm_sha256_hex(key_json, strlen(key_json), snapshot_hash);
    free(key_json);
    compiler_go_set_str(doc, cache, "key", snapshot_hash);
    yyjson_mut_val *context = yyjson_mut_obj_get(object, "context");
    static const char *const fingerprints[] = {"manifest_sha256", "source_sha256",
                                              "exports_sha256", "dependencies_sha256"};
    for (size_t i = 0; i < sizeof(fingerprints) / sizeof(*fingerprints); i++)
        compiler_go_set_str(doc, context, fingerprints[i], snapshot_hash);
    if (strcmp(mode, "context_changed") == 0)
        compiler_go_set_str(doc, context, "config_sha256", package_keys[4]);
    bool ready = strcmp(mode, "external_services") != 0 ||
                 compiler_go_external_snapshot(doc, files);
    char *json = ready ? yyjson_mut_write(doc, 0, NULL) : NULL;
    bool written = json && fputs(json, stdout) >= 0 && fflush(stdout) == 0;
    free(json);
    yyjson_mut_doc_free(doc);
    yyjson_doc_free(manifest_doc);
    return written ? 0 : 73;
}

static bool compiler_go_fixture(CompilerPipelineFixture *fixture, bool large) {
    memset(fixture, 0, sizeof(*fixture));
    for (size_t i = 0; i < sizeof(compiler_pipeline_env) / sizeof(compiler_pipeline_env[0]); i++) {
        fixture->saved[i] = cbm_env_dup(compiler_pipeline_env[i]);
        (void)cbm_unsetenv(compiler_pipeline_env[i]);
    }
    char pattern[] = ".tmp-resolution-tests/go-audit/native-XXXXXX";
    if (!cbm_mkdir_p(".tmp-resolution-tests/go-audit", 0755) || !cbm_mkdtemp(pattern) ||
        !cbm_canonical_path(pattern, fixture->base, sizeof(fixture->base)))
        return false;
    cbm_normalize_path_sep(fixture->base);
    snprintf(fixture->root, sizeof(fixture->root), "%s/repo", fixture->base);
    snprintf(fixture->marker, sizeof(fixture->marker), "%s/helper-runs.txt", fixture->root);
    const char *paths[] = {"leaf/leaf.go", "mid/mid.go", "app/app.go", "solo/solo.go"};
    const char *packages[] = {"leaf", "mid", "app", "solo"};
    for (int i = 0; i < 4; i++) {
        char source[512];
        snprintf(source, sizeof(source),
                 "package %s\nfunc Target() {}\nfunc Caller() { Target(); }\n", packages[i]);
        if (th_write_file(TH_PATH(fixture->root, paths[i]), source) != 0)
            return false;
    }
    if (th_write_file(TH_PATH(fixture->root, "leaf/leaf_test.go"),
                      "package leaf\nfunc Probe() { Caller() }\n") != 0 ||
        th_write_file(TH_PATH(fixture->root, "go.mod"),
                      "module example.org/fixture\n\ngo 1.26\n") != 0)
        return false;
    int pads = large ? 20 : 0;
    for (int i = 0; i < pads; i++) {
        char path[4096], source[96];
        snprintf(path, sizeof(path), "%s/leaf/pad%02d.go", fixture->root, i);
        snprintf(source, sizeof(source), "package leaf\nfunc Pad%d() {}\n", i);
        if (th_write_file(path, source) != 0)
            return false;
    }
    /* Keep the large reverse closure below the production percentage budget. */
    for (int i = 0; i < (large ? 100 : 0); i++) {
        char path[4096], source[96];
        snprintf(path, sizeof(path), "%s/pad%03d.py", fixture->root, i);
        snprintf(source, sizeof(source), "def pad_%d():\n    return %d\n", i, i);
        if (th_write_file(path, source) != 0)
            return false;
    }
    char cache[4096];
    snprintf(cache, sizeof(cache), "%s/cache", fixture->base);
    return cbm_http_server_resolve_binary_path(NULL, fixture->self, sizeof(fixture->self)) &&
           compiler_pipeline_git(fixture->root, "init", "-q") &&
           compiler_pipeline_git(fixture->root, "add", "--", ".") &&
           compiler_pipeline_transport(fixture) &&
           cbm_setenv("CBM_GO_FACTS_HELPER", fixture->self, 1) == 0 &&
           cbm_setenv("CBM_COMPILER_GO_TEST_MODE", "packages", 1) == 0 &&
           cbm_setenv("CBM_COMPILER_GO_TEST_DEPENDENCY", "initial", 1) == 0 &&
           cbm_setenv("CBM_CACHE_DIR", cache, 1) == 0;
}

static int64_t compiler_go_target_id(const CompilerPipelineFixture *fixture, const char *database,
                                      const char *path) {
    cbm_store_t *store = cbm_store_open_path_query(database);
    char *project = cbm_project_name_from_path(fixture->root);
    sqlite3_stmt *statement = NULL;
    int64_t id = 0;
    if (store && project &&
        sqlite3_prepare_v2(cbm_store_get_db(store),
                           "SELECT id FROM nodes WHERE project=?1 AND file_path=?2"
                           " AND name='Target' AND label='Function'",
                           -1, &statement, NULL) == SQLITE_OK &&
        sqlite3_bind_text(statement, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(statement, 2, path, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW)
        id = sqlite3_column_int64(statement, 0);
    sqlite3_finalize(statement);
    cbm_store_close(store);
    free(project);
    return id;
}

static bool compiler_go_top_level_file_caller(const CompilerPipelineFixture *fixture,
                                              const char *database, const char *path,
                                              const char *leaf) {
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3 *db = store ? cbm_store_get_db(store) : NULL;
    char *project = cbm_project_name_from_path(fixture->root);
    char *file_qn = project ? cbm_pipeline_fqn_compute(project, path, "__file__") : NULL;
    sqlite3_stmt *statement = NULL;
    bool ok = db && file_qn &&
              sqlite3_prepare_v2(db,
                  "SELECT n.label,n.file_path,n.qualified_name FROM call_sites s"
                  " JOIN nodes n ON n.qualified_name=s.caller_qn AND n.project=s.project"
                  " WHERE s.rel_path=?1 AND s.leaf=?2 AND s.origin=0 AND s.is_reference=0",
                  -1, &statement, NULL) == SQLITE_OK &&
              sqlite3_bind_text(statement, 1, path, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_bind_text(statement, 2, leaf, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_step(statement) == SQLITE_ROW &&
              strcmp((const char *)sqlite3_column_text(statement, 0), "File") == 0 &&
              strcmp((const char *)sqlite3_column_text(statement, 1), path) == 0 &&
              strcmp((const char *)sqlite3_column_text(statement, 2), file_qn) == 0 &&
              sqlite3_step(statement) == SQLITE_DONE;
    sqlite3_finalize(statement);
    cbm_store_close(store);
    free(file_qn);
    free(project);
    return ok;
}

static bool compiler_go_physical_identity(const CompilerPipelineFixture *fixture,
                                          const char *database) {
    static const char *const paths[] = {"leaf/leaf_linux.go", "leaf/leaf_windows.go"};
    static const char *const names[] = {"Target", "Caller"};
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3 *db = store ? cbm_store_get_db(store) : NULL;
    sqlite3_stmt *node = NULL, *aggregate = NULL, *edge = NULL, *site = NULL, *reference = NULL;
    sqlite3_stmt *write = NULL;
    char *physical[2][2] = {{0}}, *logical[2][2] = {{0}};
    int64_t ids[2][2] = {{0}};
    bool ok = db &&
              sqlite3_prepare_v2(db,
                  "SELECT id,qualified_name,properties FROM nodes WHERE file_path=?1"
                  " AND name=?2 AND label='Function'"
                  " AND json_extract(properties,'$.go_physical_decl')=1",
                  -1, &node, NULL) == SQLITE_OK &&
              sqlite3_prepare_v2(db,
                  "SELECT properties FROM nodes WHERE qualified_name=?1",
                  -1, &aggregate, NULL) == SQLITE_OK &&
              sqlite3_prepare_v2(db,
                  "SELECT s.id,t.id,e.properties FROM edges e"
                  " JOIN nodes s ON s.id=e.source_id JOIN nodes t ON t.id=e.target_id"
                  " WHERE e.type='CALLS' AND s.file_path=?1"
                  " AND s.name='Caller' AND t.name='Target'",
                  -1, &edge, NULL) == SQLITE_OK &&
              sqlite3_prepare_v2(db,
                  "SELECT category,target_qn,is_reference FROM call_sites"
                  " WHERE rel_path=?1 AND start_byte=?2 AND end_byte=?3",
                  -1, &site, NULL) == SQLITE_OK &&
              sqlite3_prepare_v2(db,
                  "SELECT s.id,t.file_path=s.file_path,t.name=?2,e.type='CALL_REFERENCE'"
                  " FROM edges e"
                  " JOIN nodes s ON s.id=e.source_id JOIN nodes t ON t.id=e.target_id"
                  " WHERE s.file_path=?1 AND s.name='Caller'"
                  " AND t.name IN ('CallbackLinux','CallbackWindows','Target')"
                  " AND e.type IN ('CALL_REFERENCE','USAGE')",
                  -1, &reference, NULL) == SQLITE_OK &&
              sqlite3_prepare_v2(db,
                  "SELECT e.source_id,t.file_path=?2 FROM edges e"
                  " JOIN nodes t ON t.id=e.target_id"
                  " WHERE e.type='WRITES' AND t.name=?1",
                  -1, &write, NULL) == SQLITE_OK;
    for (int p = 0; ok && p < 2; p++) {
        char source[1024], hash[65];
        FILE *input = cbm_fopen(TH_PATH(fixture->root, paths[p]), "rb");
        size_t length = input ? fread(source, 1, sizeof(source) - 1, input) : 0;
        ok = input && feof(input) && !ferror(input);
        if (input)
            fclose(input);
        source[length] = '\0';
        cbm_sha256_hex(source, length, hash);
        for (int n = 0; ok && n < 2; n++) {
            char declaration[32];
            snprintf(declaration, sizeof(declaration), "func %s", names[n]);
            const char *name = strstr(source, declaration);
            name = name ? name + 5 : NULL;
            ok = name &&
                 sqlite3_bind_text(node, 1, paths[p], -1, SQLITE_STATIC) == SQLITE_OK &&
                 sqlite3_bind_text(node, 2, names[n], -1, SQLITE_STATIC) == SQLITE_OK &&
                 sqlite3_step(node) == SQLITE_ROW;
            const char *qn = ok ? (const char *)sqlite3_column_text(node, 1) : NULL;
            const char *props = ok ? (const char *)sqlite3_column_text(node, 2) : NULL;
            yyjson_doc *doc = props ? yyjson_read(props, strlen(props), 0) : NULL;
            yyjson_val *root = yyjson_doc_get_root(doc);
            const char *legacy = yyjson_get_str(yyjson_obj_get(root, "go_logical_qn"));
            size_t prefix = legacy ? strlen(legacy) : 0;
            ok = ok && qn && legacy && strlen(qn) == prefix + 5 + 64 &&
                 strncmp(qn, legacy, prefix) == 0 &&
                 strncmp(qn + prefix, ".@go:", 5) == 0 &&
                 strspn(qn + prefix + 5, "0123456789abcdef") == 64 &&
                 yyjson_equals_str(yyjson_obj_get(root, "source_sha256"), hash) &&
                 yyjson_get_uint(yyjson_obj_get(root, "name_start_byte")) ==
                     (uint64_t)(name - source) &&
                 yyjson_get_uint(yyjson_obj_get(root, "name_end_byte")) ==
                     (uint64_t)(name - source + strlen(names[n])) &&
                 yyjson_get_uint(yyjson_obj_get(root, "name_source_origin")) ==
                     CBM_SOURCE_ORIGIN_RAW &&
                 !yyjson_is_true(yyjson_obj_get(root, "decl_ambiguous"));
            if (ok) {
                ids[p][n] = sqlite3_column_int64(node, 0);
                physical[p][n] = strdup(qn);
                logical[p][n] = strdup(legacy);
                ok = ids[p][n] > 0 && physical[p][n] && logical[p][n] &&
                     sqlite3_step(node) == SQLITE_DONE;
            }
            yyjson_doc_free(doc);
            sqlite3_reset(node);
            sqlite3_clear_bindings(node);
            ok = ok && sqlite3_bind_text(aggregate, 1, logical[p][n], -1, SQLITE_STATIC) ==
                           SQLITE_OK &&
                 sqlite3_step(aggregate) == SQLITE_ROW;
            props = ok ? (const char *)sqlite3_column_text(aggregate, 0) : NULL;
            doc = props ? yyjson_read(props, strlen(props), 0) : NULL;
            ok = ok && yyjson_is_true(
                           yyjson_obj_get(yyjson_doc_get_root(doc), "decl_ambiguous")) &&
                 sqlite3_step(aggregate) == SQLITE_DONE;
            yyjson_doc_free(doc);
            sqlite3_reset(aggregate);
            sqlite3_clear_bindings(aggregate);
        }
        ok = ok && sqlite3_bind_text(edge, 1, paths[p], -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_step(edge) == SQLITE_ROW &&
             sqlite3_column_int64(edge, 0) == ids[p][1] &&
             sqlite3_column_int64(edge, 1) == ids[p][0];
        const char *props = ok ? (const char *)sqlite3_column_text(edge, 2) : NULL;
        yyjson_doc *doc = props ? yyjson_read(props, strlen(props), 0) : NULL;
        ok = ok && yyjson_equals_str(
                       yyjson_obj_get(yyjson_doc_get_root(doc), "strategy"),
                       "lsp_compiler_static") &&
             sqlite3_step(edge) == SQLITE_DONE;
        yyjson_doc_free(doc);
        sqlite3_reset(edge);
        sqlite3_clear_bindings(edge);
        const char *callback = p == 0 ? "CallbackLinux" : "CallbackWindows";
        ok = ok && sqlite3_bind_text(reference, 1, paths[p], -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_text(reference, 2, callback, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_step(reference) == SQLITE_ROW &&
             sqlite3_column_int64(reference, 0) == ids[p][1] &&
             sqlite3_column_int(reference, 1) == 1 &&
             sqlite3_column_int(reference, 2) == 1 &&
             sqlite3_column_int(reference, 3) == 1 &&
             sqlite3_step(reference) == SQLITE_DONE;
        sqlite3_reset(reference);
        sqlite3_clear_bindings(reference);
        const char *counter = p == 0 ? "CounterLinux" : "CounterWindows";
        ok = ok && sqlite3_bind_text(write, 1, counter, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_text(write, 2, paths[p], -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_step(write) == SQLITE_ROW &&
             sqlite3_column_int64(write, 0) == ids[p][1] &&
             sqlite3_column_int(write, 1) == 1 &&
             sqlite3_step(write) == SQLITE_DONE;
        sqlite3_reset(write);
        sqlite3_clear_bindings(write);
        const char *call = strstr(source, "Target();");
        ok = ok && call &&
             sqlite3_bind_text(site, 1, paths[p], -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_int64(site, 2, call - source) == SQLITE_OK &&
             sqlite3_bind_int64(site, 3, call - source + 8) == SQLITE_OK &&
             sqlite3_step(site) == SQLITE_ROW;
        const char *category = ok ? (const char *)sqlite3_column_text(site, 0) : NULL;
        const char *target = ok ? (const char *)sqlite3_column_text(site, 1) : NULL;
        ok = ok && category && strcmp(category, "internal_resolved") == 0 && target &&
             strcmp(target, physical[p][0]) == 0 && sqlite3_column_int(site, 2) == 0 &&
             sqlite3_step(site) == SQLITE_DONE;
        sqlite3_reset(site);
        sqlite3_clear_bindings(site);
        ok = ok && compiler_go_top_level_file_caller(
                       fixture, database, paths[p], p == 0 ? "InitialLinux" : "InitialWindows");
    }
    for (int n = 0; ok && n < 2; n++)
        ok = ids[0][n] != ids[1][n] && strcmp(physical[0][n], physical[1][n]) != 0 &&
             strcmp(logical[0][n], logical[1][n]) == 0;
    sqlite3_stmt *recursive = NULL;
    ok = ok && sqlite3_prepare_v2(db,
        "SELECT count(*),sum(c.reason='ambiguous_declaration'),"
        " (SELECT count(*) FROM nodes WHERE label='Route'),"
        " (SELECT count(*) FROM edges e JOIN nodes s ON s.id=e.source_id"
        "  JOIN nodes t ON t.id=e.target_id WHERE e.type='CALLS'"
        "  AND s.name=t.name AND t.name IN ('Target','Get')) FROM call_sites c"
        " JOIN nodes n ON n.project=c.project AND n.qualified_name=c.caller_qn"
        " WHERE n.name=c.leaf AND c.leaf IN ('Target','Get') AND c.is_reference=0"
        " AND c.rel_path IN ('leaf/leaf_linux.go','leaf/leaf_windows.go')",
        -1, &recursive, NULL) == SQLITE_OK &&
        sqlite3_step(recursive) == SQLITE_ROW &&
        sqlite3_column_int(recursive, 0) == 4 && sqlite3_column_int(recursive, 1) == 0 &&
        sqlite3_column_int(recursive, 2) == 0 && sqlite3_column_int(recursive, 3) == 0;
    sqlite3_finalize(recursive);
    for (int p = 0; p < 2; p++)
        for (int n = 0; n < 2; n++) {
            free(physical[p][n]);
            free(logical[p][n]);
        }
    sqlite3_finalize(node);
    sqlite3_finalize(aggregate);
    sqlite3_finalize(edge);
    sqlite3_finalize(site);
    sqlite3_finalize(reference);
    sqlite3_finalize(write);
    cbm_store_close(store);
    return ok;
}

TEST(compiler_pipeline_go_physical_identity_matches_modes_and_forces_full) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, true) &&
              cbm_unlink(TH_PATH(fixture.root, "leaf/leaf.go")) == 0 &&
              th_write_file(TH_PATH(fixture.root, "leaf/leaf_linux.go"),
                  "//go:build linux\n\npackage leaf\nfunc Target() { Target() }\n"
                  "type R struct{}\nfunc (r R) Get(path string) { r.Get(\"/recursive\") }\n"
                  "func CallbackLinux() {}\nvar CounterLinux int\n"
                  "func Caller() { Target(); take := func(func()) {}; take(CallbackLinux);"
                  " take(Target); CounterLinux = 1 }\nfunc InitialLinux() int { return 1 }\n"
                  "var initial = InitialLinux()\n") == 0 &&
              th_write_file(TH_PATH(fixture.root, "leaf/leaf_windows.go"),
                  "//go:build windows\n\npackage leaf\n// windows variant\n"
                  "func Target() { Target() }\n"
                  "type R struct{}\nfunc (r R) Get(path string) { r.Get(\"/recursive\") }\n"
                  "func CallbackWindows() {}\nvar CounterWindows int\n"
                  "func Caller() { Target(); take := func(func()) {}; take(CallbackWindows);"
                  " take(Target); CounterWindows = 1 }\nfunc InitialWindows() int { return 1 }\n"
                  "var initial = InitialWindows()\n") == 0 &&
              th_write_file(TH_PATH(fixture.root, "leaf.js"),
                  "function Target() {}\nfunction Caller() { Target(); }\n") == 0 &&
              th_write_file(TH_PATH(fixture.root, "leaf/Target/pad.py"), "value = 1\n") == 0 &&
              th_write_file(TH_PATH(fixture.root, "leaf/Caller/pad.py"), "value = 1\n") == 0 &&
              compiler_pipeline_git(fixture.root, "add", "-A", "--", "leaf/leaf.go",
                  "leaf/leaf_linux.go", "leaf/leaf_windows.go", "leaf.js",
                  "leaf/Target/pad.py", "leaf/Caller/pad.py") &&
              cbm_setenv("CBM_COMPILER_GO_TEST_MODE", "physical_identity", 1) == 0;
    static const char *const names[] = {"identity-seq", "identity-par", "identity-spill"};
    char *canonical = NULL;
    for (int mode = 0; ok && mode < 3; mode++) {
        CompilerPipelineSnapshot snapshot = {0};
        char database[4096];
        snprintf(database, sizeof(database), "%s/%s.db", fixture.base, names[mode]);
        ok = compiler_pipeline_mode(mode) &&
             compiler_pipeline_run(&fixture, names[mode], &snapshot) &&
             snapshot.workers == (mode == 0 ? 1 : 4) && snapshot.compiler_edges == 5 &&
             snapshot.coverage_complete && snapshot.counts_complete &&
             compiler_pipeline_language(&snapshot, "go", "complete", 26, 5) &&
             compiler_go_physical_identity(&fixture, database);
        if (ok && mode == 0)
            canonical = strdup(snapshot.canonical);
        else if (ok)
            ok = canonical && strcmp(canonical, snapshot.canonical) == 0;
        if (!ok)
            fprintf(stderr, "Go identity mode=%d workers=%d edges=%d compiler=%s\n",
                    mode, snapshot.workers, snapshot.compiler_edges,
                    snapshot.compiler ? snapshot.compiler : "(missing)");
        compiler_pipeline_snapshot_free(&snapshot);
    }
    CompilerPipelineSnapshot noop = {0}, upgraded = {0}, dependency = {0}, dependency_full = {0},
                             changed = {0}, full = {0};
    char database[4096];
    snprintf(database, sizeof(database), "%s/identity-seq.db", fixture.base);
    ok = ok && compiler_pipeline_mode(0) &&
         compiler_pipeline_run(&fixture, "identity-seq", &noop) &&
         noop.route == CBM_INCREMENTAL_ROUTE_NOOP && canonical &&
         strcmp(noop.canonical, canonical) == 0;
    /* Unchanged inputs must not preserve the old recursion diagnostics. */
    cbm_store_t *legacy = ok ? cbm_store_open_path(database) : NULL;
    ok = ok && legacy && cbm_store_exec(legacy,
        "UPDATE index_coverage_meta SET coverage_version=50") == CBM_STORE_OK;
    cbm_store_close(legacy);
    ok = ok && compiler_pipeline_run(&fixture, "identity-seq", &upgraded) &&
         upgraded.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
         compiler_go_physical_identity(&fixture, database) &&
         strcmp(upgraded.canonical, canonical) == 0 &&
         cbm_setenv("CBM_COMPILER_GO_TEST_DEPENDENCY", "changed", 1) == 0 &&
         compiler_pipeline_run(&fixture, "identity-seq", &dependency) &&
         dependency.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
         compiler_go_physical_identity(&fixture, database) &&
         compiler_pipeline_run(&fixture, "identity-dependency-full", &dependency_full) &&
         strcmp(dependency.canonical, dependency_full.canonical) == 0 &&
         th_append_file(TH_PATH(fixture.root, "leaf/leaf_linux.go"), "// changed source\n") == 0 &&
         compiler_pipeline_run(&fixture, "identity-seq", &changed) &&
         changed.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
         compiler_go_physical_identity(&fixture, database) &&
         compiler_pipeline_run(&fixture, "identity-full", &full) &&
         strcmp(changed.canonical, full.canonical) == 0;
    if (!ok)
        fprintf(stderr, "Go identity incremental noop=%d upgraded=%d dependency=%d changed=%d\n",
                noop.route, upgraded.route, dependency.route, changed.route);
    compiler_pipeline_snapshot_free(&noop);
    compiler_pipeline_snapshot_free(&upgraded);
    compiler_pipeline_snapshot_free(&dependency);
    compiler_pipeline_snapshot_free(&dependency_full);
    compiler_pipeline_snapshot_free(&changed);
    compiler_pipeline_snapshot_free(&full);
    free(canonical);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static bool compiler_go_native_owners(const CompilerPipelineFixture *fixture,
                                       const char *database, int variants,
                                       unsigned char digest[32]) {
    cbm_store_t *store = cbm_store_open_path_query(database);
    char *project = cbm_project_name_from_path(fixture->root);
    sqlite3_stmt *statement = NULL;
    const char *sql =
        "SELECT count(*),sum(s.label='Function' AND s.name='Caller'"
        " AND s.file_path=c.rel_path AND s.file_path=t.file_path AND t.name=c.leaf"
        " AND coalesce(json_extract(s.properties,'$.go_physical_decl'),0)=?2),"
        " (SELECT count(*) FROM nodes WHERE project=?1 AND name='Caller'"
        "  AND json_extract(properties,'$.go_physical_decl')=1)"
        " FROM call_sites c LEFT JOIN nodes s ON s.project=c.project"
        " AND s.qualified_name=c.caller_qn LEFT JOIN nodes t ON t.project=c.project"
        " AND t.qualified_name=c.target_qn"
        " JOIN edges e ON e.source_id=s.id AND e.target_id=t.id AND e.type='CALLS'"
        " WHERE c.project=?1 AND c.category='internal_resolved' AND c.is_reference=0"
        " AND c.rel_path IN ('leaf/leaf_linux.go','leaf/leaf_windows.go')"
        " AND c.leaf IN ('LinuxTarget','WindowsTarget')";
    bool ok = store && project &&
              sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &statement, NULL) == SQLITE_OK &&
              sqlite3_bind_text(statement, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
              sqlite3_bind_int(statement, 2, variants == 2 ? 1 : 0) == SQLITE_OK &&
              sqlite3_step(statement) == SQLITE_ROW &&
              sqlite3_column_int(statement, 0) == variants &&
              sqlite3_column_int(statement, 1) == variants &&
              sqlite3_column_int(statement, 2) == (variants == 2 ? 2 : 0);
    sqlite3_finalize(statement);
    statement = NULL;
    ok = ok && sqlite3_prepare_v2(cbm_store_get_db(store),
        "SELECT count(*),sum(reason='ambiguous_declaration'),"
        " (SELECT count(*) FROM edges e JOIN nodes s ON s.id=e.source_id"
        "  JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND e.type='CALLS'"
        "  AND s.name='Caller' AND t.name='Caller' AND s.file_path LIKE 'leaf/%')"
        " FROM call_sites WHERE project=?1 AND leaf='Caller' AND is_reference=0"
        " AND rel_path IN ('leaf/leaf_linux.go','leaf/leaf_windows.go')",
        -1, &statement, NULL) == SQLITE_OK &&
        sqlite3_bind_text(statement, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW &&
        sqlite3_column_int(statement, 0) == variants &&
        sqlite3_column_int(statement, 1) == 0 && sqlite3_column_int(statement, 2) == 0;
    sqlite3_finalize(statement);
    statement = NULL;
    ok = ok && sqlite3_prepare_v2(cbm_store_get_db(store),
        "SELECT count(*),sum(s.label='Function' AND s.name='Caller'"
        " AND coalesce(json_extract(s.properties,'$.go_physical_decl'),0)=?2"
        " AND ((e.type='CONFIGURES' AND t.label='EnvVar'"
        " AND json_extract(e.properties,'$.strategy')='env_access'"
        " AND ((s.file_path='leaf/leaf_linux.go' AND t.name='NATIVE_LINUX_KEY')"
        " OR (s.file_path='leaf/leaf_windows.go' AND t.name='NATIVE_WINDOWS_KEY')))"
        " OR (e.type IN ('EMITS','LISTENS_ON') AND t.label='Channel'"
        " AND t.name='Caller'"
        " AND s.file_path IN ('leaf/leaf_linux.go','leaf/leaf_windows.go')"
        " AND json_extract(e.properties,'$.transport')='websocket'))),"
        " sum(e.type='CONFIGURES'),sum(e.type='EMITS'),sum(e.type='LISTENS_ON')"
        " FROM edges e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON t.id=e.target_id"
        " WHERE e.project=?1 AND"
        " ((e.type='CONFIGURES' AND t.label='EnvVar'"
        " AND t.name IN ('NATIVE_LINUX_KEY','NATIVE_WINDOWS_KEY'))"
        " OR (e.type IN ('EMITS','LISTENS_ON') AND t.label='Channel' AND t.name='Caller'))",
        -1, &statement, NULL) == SQLITE_OK &&
        sqlite3_bind_text(statement, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_int(statement, 2, variants == 2 ? 1 : 0) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW &&
        sqlite3_column_int(statement, 0) == variants * 3 &&
        sqlite3_column_int(statement, 1) == variants * 3 &&
        sqlite3_column_int(statement, 2) == variants &&
        sqlite3_column_int(statement, 3) == variants &&
        sqlite3_column_int(statement, 4) == variants &&
        cbm_store_graph_content_digest(store, project, digest) == CBM_STORE_OK;
    sqlite3_finalize(statement);
    free(project);
    cbm_store_close(store);
    return ok;
}

TEST(compiler_pipeline_go_native_owners_match_modes_and_lifecycle) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, true) &&
              cbm_unsetenv("CBM_GO_FACTS_HELPER") == 0 &&
              cbm_unlink(TH_PATH(fixture.root, "leaf/leaf.go")) == 0 &&
              th_write_file(TH_PATH(fixture.root, "leaf/leaf_linux.go"),
                  "//go:build linux\n\npackage leaf\nimport \"os\"\nfunc LinuxTarget() {}\n"
                  "func Caller() { LinuxTarget(); Caller();"
                  " _ = os.Getenv(\"NATIVE_LINUX_KEY\");"
                  " var conn interface { WriteJSON(any) error; ReadJSON(any) error };"
                  " conn.WriteJSON(nil); conn.ReadJSON(nil) }\n") == 0 &&
              th_write_file(TH_PATH(fixture.root, "leaf/leaf_windows.go"),
                  "//go:build windows\n\npackage leaf\nimport \"os\"\nfunc WindowsTarget() {}\n"
                  "func Caller() { WindowsTarget(); Caller();"
                  " _ = os.Getenv(\"NATIVE_WINDOWS_KEY\");"
                  " var conn interface { WriteJSON(any) error; ReadJSON(any) error };"
                  " conn.WriteJSON(nil); conn.ReadJSON(nil) }\n") == 0 &&
              compiler_pipeline_git(fixture.root, "add", "-A", "--", "leaf/leaf.go",
                                      "leaf/leaf_linux.go", "leaf/leaf_windows.go");
    static const char *const names[] = {"native-owners-seq", "native-owners-par",
                                        "native-owners-spill"};
    unsigned char baseline[32] = {0}, current[32] = {0}, reference[32] = {0};
    char *canonical = NULL;
    char database[4096];
    int stage = 0;
    for (int mode = 0; ok && mode < 3; mode++) {
        CompilerPipelineSnapshot snapshot = {0};
        snprintf(database, sizeof(database), "%s/%s.db", fixture.base, names[mode]);
        ok = compiler_pipeline_mode(mode) &&
             compiler_pipeline_run(&fixture, names[mode], &snapshot) &&
             snapshot.workers == (mode == 0 ? 1 : 4) && snapshot.compiler_rows == 0 &&
             snapshot.coverage_complete && snapshot.counts_complete &&
             compiler_go_native_owners(&fixture, database, 2, current);
        if (ok && mode == 0) {
            canonical = strdup(snapshot.canonical);
            memcpy(baseline, current, sizeof(baseline));
            ok = canonical != NULL;
        } else if (ok) {
            ok = strcmp(canonical, snapshot.canonical) == 0 &&
                 memcmp(baseline, current, sizeof(baseline)) == 0;
        }
        if (!ok)
            fprintf(stderr, "Native Go owners mode=%d workers=%d\n", mode, snapshot.workers);
        compiler_pipeline_snapshot_free(&snapshot);
    }
    snprintf(database, sizeof(database), "%s/%s.db", fixture.base, names[0]);
    CompilerPipelineSnapshot snapshot = {0};
    stage = 1;
    ok = ok && compiler_pipeline_mode(0) &&
         compiler_pipeline_run(&fixture, names[0], &snapshot) &&
         snapshot.route == CBM_INCREMENTAL_ROUTE_NOOP &&
         strcmp(canonical, snapshot.canonical) == 0 &&
         compiler_go_native_owners(&fixture, database, 2, current) &&
         memcmp(baseline, current, sizeof(baseline)) == 0;
    compiler_pipeline_snapshot_free(&snapshot);
    cbm_store_t *legacy = ok ? cbm_store_open_path(database) : NULL;
    ok = ok && legacy && cbm_store_exec(legacy,
        "UPDATE index_coverage_meta SET coverage_version=52") == CBM_STORE_OK;
    cbm_store_close(legacy);
    stage = ok ? 2 : stage;
    ok = ok && compiler_pipeline_run(&fixture, names[0], &snapshot) &&
         snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
         strcmp(canonical, snapshot.canonical) == 0 &&
         compiler_go_native_owners(&fixture, database, 2, current) &&
         memcmp(baseline, current, sizeof(baseline)) == 0;
    compiler_pipeline_snapshot_free(&snapshot);
    stage = ok ? 3 : stage;
    ok = ok &&
         th_append_file(TH_PATH(fixture.root, "leaf/leaf_linux.go"), "// changed source\n") == 0 &&
         compiler_pipeline_run(&fixture, names[0], &snapshot) &&
         snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
         compiler_go_native_owners(&fixture, database, 2, current);
    compiler_pipeline_snapshot_free(&snapshot);
    char fresh[4096];
    snprintf(fresh, sizeof(fresh), "%s/native-owners-changed-full.db", fixture.base);
    ok = ok && compiler_pipeline_run(&fixture, "native-owners-changed-full", &snapshot) &&
         compiler_go_native_owners(&fixture, fresh, 2, reference) &&
         memcmp(current, reference, sizeof(current)) == 0;
    compiler_pipeline_snapshot_free(&snapshot);
    stage = ok ? 4 : stage;
    char missing[4096];
    snprintf(missing, sizeof(missing), "%s/missing-go-helper", fixture.base);
    snprintf(fresh, sizeof(fresh), "%s/native-owners-fallback.db", fixture.base);
    ok = ok && cbm_setenv("CBM_GO_FACTS_HELPER", missing, 1) == 0 &&
         compiler_pipeline_run(&fixture, "native-owners-fallback", &snapshot) &&
         snapshot.compiler_edges == 0 && snapshot.coverage_complete && snapshot.counts_complete &&
         compiler_pipeline_language(&snapshot, "go", "degraded", -1, -1) &&
         compiler_go_native_owners(&fixture, fresh, 2, reference);
    compiler_pipeline_snapshot_free(&snapshot);
    stage = ok ? 5 : stage;
    ok = ok && cbm_unsetenv("CBM_GO_FACTS_HELPER") == 0 &&
         cbm_unlink(TH_PATH(fixture.root, "leaf/leaf_windows.go")) == 0 &&
         compiler_pipeline_git(fixture.root, "add", "-A", "--", "leaf/leaf_windows.go") &&
         compiler_pipeline_run(&fixture, names[0], &snapshot) &&
         snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
         compiler_go_native_owners(&fixture, database, 1, current);
    compiler_pipeline_snapshot_free(&snapshot);
    snprintf(fresh, sizeof(fresh), "%s/native-owners-deleted-full.db", fixture.base);
    ok = ok && compiler_pipeline_run(&fixture, "native-owners-deleted-full", &snapshot) &&
         compiler_go_native_owners(&fixture, fresh, 1, reference) &&
         memcmp(current, reference, sizeof(current)) == 0;
    compiler_pipeline_snapshot_free(&snapshot);
    if (!ok)
        fprintf(stderr, "Native Go owners lifecycle stage=%d\n", stage);
    free(canonical);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static const char js_go_host_source[] =
    "function JsAliveTarget() {}\n"
    "function JsCancelTarget() {}\n"
    "function alive() { JsAliveTarget(); }\n"
    "function cancel() { JsCancelTarget(); }\n"
    "function JsCaller() { alive(); cancel(); }\n"
    "function JsModuleTarget() {}\n"
    "JsModuleTarget();\n"
    "missingModuleTarget();\n";

static const char js_go_host_abort[] =
    "function JsFirstTarget() {}\n"
    "function JsSecondTarget() {}\n"
    "function first() { const abort = () => { JsFirstTarget(); }; } "
    "function second() { const abort = () => { JsSecondTarget(); }; }\n";

static const char js_go_receiver_source[] =
    "package mixed\n"
    "type host struct { cancel func() }\n"
    "func GoAliveTarget() {}\n"
    "func GoAbortTarget() {}\n"
    "func (h *host) alive() { GoAliveTarget() }\n"
    "func (h *host) abort() { GoAbortTarget() }\n";

static bool compiler_js_go_identity(const char *database, const char *js, const char *go_path,
                                    bool duplicate_abort) {
    static const struct {
        const char *leaf, *owner, *anchor;
    } sites[] = {
        {"JsAliveTarget", "alive", "alive() {"},
        {"JsCancelTarget", "cancel", "cancel() {"},
        {"alive", "JsCaller", "JsCaller() {"},
        {"cancel", "JsCaller", "JsCaller() {"},
        {"JsFirstTarget", "abort", "abort = () => { JsFirstTarget"},
        {"JsSecondTarget", "abort", "abort = () => { JsSecondTarget"},
        {"GoAliveTarget", "alive", "alive() {"},
        {"GoAbortTarget", "abort", "abort() {"},
    };
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3 *db = store ? cbm_store_get_db(store) : NULL;
    sqlite3_stmt *stmt = NULL;
    bool ok = db && sqlite3_prepare_v2(db,
        "SELECT c.name=?3 AND c.file_path=s.rel_path AND c.label=?4"
        " AND json_extract(c.properties,'$.name_start_byte')=?5"
        " AND s.category='internal_resolved' AND t.name=s.leaf AND t.file_path=s.rel_path,"
        " (SELECT count(*) FROM edges e JOIN nodes dest ON dest.id=e.target_id"
        "  WHERE e.source_id=c.id AND e.type='CALLS' AND dest.name=s.leaf),"
        " (SELECT count(*) FROM edges e"
        "  WHERE e.source_id=c.id AND e.target_id=t.id AND e.type='CALLS')"
        " FROM call_sites s LEFT JOIN nodes c ON c.project=s.project AND c.qualified_name=s.caller_qn"
        " LEFT JOIN nodes t ON t.project=s.project AND t.qualified_name=s.target_qn"
        " WHERE s.rel_path=?1 AND s.leaf=?2 AND s.origin=0 AND s.is_reference=0",
        -1, &stmt, NULL) == SQLITE_OK;
    for (size_t i = 0; ok && i < sizeof(sites) / sizeof(*sites); i++) {
        bool go = i >= 6;
        if ((go && !go_path) || (!duplicate_abort && i >= 4 && !go))
            continue;
        const char *source = go ? js_go_receiver_source : js;
        const char *anchor = strstr(source, sites[i].anchor);
        ok = anchor && sqlite3_reset(stmt) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 1, go ? go_path : "mixed/host.js", -1, SQLITE_STATIC) ==
                 SQLITE_OK &&
             sqlite3_bind_text(stmt, 2, sites[i].leaf, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 3, sites[i].owner, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 4, go ? "Method" : "Function", -1, SQLITE_STATIC) ==
                 SQLITE_OK &&
             sqlite3_bind_int64(stmt, 5, anchor - source) == SQLITE_OK &&
             sqlite3_step(stmt) == SQLITE_ROW &&
             sqlite3_column_int(stmt, 0) == 1 && sqlite3_column_int(stmt, 1) == 1 &&
             sqlite3_column_int(stmt, 2) == 1 && sqlite3_step(stmt) == SQLITE_DONE;
        if (!ok)
            fprintf(stderr, "JS/Go identity witness %s -> %s (%s)\n",
                    sites[i].owner, sites[i].leaf, go ? go_path : "mixed/host.js");
    }
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (ok) {
        /* The earlier file wins the logical module QN. */
        const char *owner_label = go_path && strcmp(go_path, "mixed/a.go") == 0 ? "File" : "Module";
        ok = sqlite3_prepare_v2(db,
            "SELECT count(*), sum(c.label=?1 AND c.file_path=s.rel_path),"
            " sum(s.category='internal_resolved' AND t.name='JsModuleTarget' AND EXISTS"
            " (SELECT 1 FROM edges e WHERE e.source_id=c.id AND e.target_id=t.id AND e.type='CALLS')),"
            " sum(s.leaf='missingModuleTarget' AND s.category='unresolved' AND EXISTS"
            " (SELECT 1 FROM index_coverage v, json_each(v.detail) d"
            "  WHERE v.project=s.project AND v.rel_path=s.rel_path AND v.kind='unresolved_calls'"
            "  AND json_extract(d.value,'$.leaf')=s.leaf"
            "  AND json_extract(d.value,'$.caller')=s.caller_qn))"
            " FROM call_sites s LEFT JOIN nodes c ON c.project=s.project AND c.qualified_name=s.caller_qn"
            " LEFT JOIN nodes t ON t.project=s.project AND t.qualified_name=s.target_qn"
            " WHERE s.rel_path='mixed/host.js' AND s.leaf IN ('JsModuleTarget','missingModuleTarget')",
            -1, &stmt, NULL) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 1, owner_label, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_step(stmt) == SQLITE_ROW &&
             sqlite3_column_int(stmt, 0) == 2 && sqlite3_column_int(stmt, 1) == 2 &&
             sqlite3_column_int(stmt, 2) == 1 && sqlite3_column_int(stmt, 3) == 1;
        if (!ok)
            fprintf(stderr, "JS module caller must be %s (%s): %s\n", owner_label,
                    go_path ? go_path : "JS only", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        stmt = NULL;
    }
    ok = ok && sqlite3_prepare_v2(db,
        "SELECT count(*) FROM nodes WHERE file_path GLOB 'mixed/*.go' AND label='Field'"
        " AND name='cancel' AND (?1 IS NULL OR file_path=?1)",
        -1, &stmt, NULL) == SQLITE_OK &&
         sqlite3_bind_text(stmt, 1, go_path, -1, SQLITE_STATIC) == SQLITE_OK &&
         sqlite3_step(stmt) == SQLITE_ROW &&
         sqlite3_column_int(stmt, 0) == (go_path ? 1 : 0);
    sqlite3_finalize(stmt);
    cbm_store_close(store);
    return ok;
}

TEST(compiler_pipeline_js_go_identity_matches_modes_and_lifecycle) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_fixture(&fixture) &&
              cbm_unsetenv("CBM_TS_FACTS_HELPER") == 0 &&
              th_write_file(TH_PATH(fixture.root, "mixed/host.js"), js_go_host_source) == 0 &&
              compiler_pipeline_git(fixture.root, "add", "--", "mixed/host.js") &&
              compiler_pipeline_mode(0);
    char database[4096], fresh[4096], js[sizeof(js_go_host_source) + sizeof(js_go_host_abort)];
    snprintf(js, sizeof(js), "%s%s", js_go_host_source, js_go_host_abort);
    snprintf(database, sizeof(database), "%s/js-go-lifecycle.db", fixture.base);
    CompilerPipelineSnapshot initial = {0};
    ok = ok && compiler_pipeline_run(&fixture, "js-go-lifecycle", &initial) &&
         initial.compiler_rows == 0 &&
         compiler_js_go_identity(database, js_go_host_source, NULL, false);
    static const char *const paths[] = {"mixed/a.go", "mixed/z.go"};
    static const char *const names[][2] = {
        {"js-go-a-serial", "js-go-a-parallel"},
        {"js-go-z-serial", "js-go-z-parallel"},
    };
    for (int i = 0; ok && i < 2; i++) {
        CompilerPipelineSnapshot seq = {0}, par = {0}, changed = {0};
        const char *path = paths[i];
        ok = compiler_pipeline_mode(0) &&
             th_write_file(TH_PATH(fixture.root, path), js_go_receiver_source) == 0 &&
             compiler_pipeline_git(fixture.root, "add", "--", path) &&
             compiler_pipeline_run(&fixture, "js-go-lifecycle", &changed) &&
             changed.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
             compiler_js_go_identity(database, js_go_host_source, path, false);
        if (ok && i == 0) {
            CompilerPipelineSnapshot unchanged = {0};
            ok = compiler_pipeline_run(&fixture, "js-go-lifecycle", &unchanged) &&
                 unchanged.route == CBM_INCREMENTAL_ROUTE_NOOP &&
                 strcmp(changed.canonical, unchanged.canonical) == 0;
            compiler_pipeline_snapshot_free(&unchanged);
        }
        compiler_pipeline_snapshot_free(&changed);
        snprintf(fresh, sizeof(fresh), "%s/%s.db", fixture.base, names[i][0]);
        ok = ok && th_write_file(TH_PATH(fixture.root, "mixed/host.js"), js) == 0 &&
             compiler_pipeline_run(&fixture, names[i][0], &seq) && seq.workers == 1 &&
             compiler_js_go_identity(fresh, js, path, true);
        snprintf(fresh, sizeof(fresh), "%s/%s.db", fixture.base, names[i][1]);
        ok = ok && compiler_pipeline_mode(1) &&
             compiler_pipeline_run(&fixture, names[i][1], &par) && par.workers == 4 &&
             compiler_js_go_identity(fresh, js, path, true) &&
             strcmp(seq.canonical, par.canonical) == 0;
        ok = ok && compiler_pipeline_mode(0) &&
             th_write_file(TH_PATH(fixture.root, "mixed/host.js"), js_go_host_source) == 0 &&
             cbm_unlink(TH_PATH(fixture.root, path)) == 0 &&
             compiler_pipeline_git(fixture.root, "add", "-A", "--", path) &&
             compiler_pipeline_run(&fixture, "js-go-lifecycle", &changed) &&
             changed.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL &&
             compiler_js_go_identity(database, js_go_host_source, NULL, false) &&
             strcmp(initial.canonical, changed.canonical) == 0;
        compiler_pipeline_snapshot_free(&changed);
        compiler_pipeline_snapshot_free(&par);
        compiler_pipeline_snapshot_free(&seq);
    }
    compiler_pipeline_snapshot_free(&initial);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static const char js_local_const_source[] =
    "// caf\xc3\xa9\n"
    "function first() {\n"
    "  const /*first target*/ draw = () => 1;\n"
    "  return /*first call*/ draw();\n"
    "}\n"
    "function second() {\n"
    "  const /*second target*/ draw = () => 2;\n"
    "  return /*second call*/ draw();\n"
    "}\n"
    "function optionalCallback(got, connected) {\n"
    "  const /*optional callback target*/ draw = () => 2;\n"
    "  if (connected) /*optional direct*/ draw();\n"
    "  got.wait?.then(() => { if (connected) /*optional callback*/ draw(); });\n"
    "}\n"
    "function optionalShadow(got) {\n"
    "  const /*optional shadow target*/ draw = () => 2;\n"
    "  /*optional shadow direct*/ draw();\n"
    "  got.wait?.then(() => { var draw = got.draw; /*optional shadow*/ draw(); });\n"
    "}\n"
    "function optionalOverwrite(got) {\n"
    "  const draw = () => 2;\n"
    "  draw = got.draw;\n"
    "  got.wait?.then(() => { /*optional overwrite*/ draw(); });\n"
    "}\n"
    "function optionalAliasOverwrite(got) {\n"
    "  const draw = () => 2;\n"
    "  let alias = draw; alias = got.draw;\n"
    "  got.wait?.then(() => { /*optional alias overwrite*/ draw(); });\n"
    "}\n"
    "function optionalBeforeInitialization(got) {\n"
    "  got.wait?.then(() => { /*optional before initialization*/ draw(); });\n"
    "  const /*optional later target*/ draw = () => 2;\n"
    "  /*optional later direct*/ draw();\n"
    "}\n"
    "function optionalWithoutDirect(got) {\n"
    "  const draw = () => 2;\n"
    "  got.wait?.then(() => { /*optional no direct evidence*/ draw(); });\n"
    "}\n"
    "function optionalDynamic(got) {\n"
    "  const draw = got.draw;\n"
    "  got.wait?.then(() => { /*optional dynamic*/ draw(); });\n"
    "}\n"
    "function unanchoredExpression() {\n"
    "  const draw = function () { return 3; };\n"
    "  return /*unanchored call*/ draw();\n"
    "}\n"
    "function loopShadow() {\n"
    "  const draw = () => 4;\n"
    "  for (const draw of globalThis.callbacks) /*loop call*/ draw();\n"
    "}\n"
    "function nestedIf(flag) {\n"
    "  const /*nested target*/ draw = () => 5;\n"
    "  if (flag) { if (flag) /*nested call*/ draw(); }\n"
    "}\n"
    "function nestedFinally() {\n"
    "  const /*finally target*/ draw = () => 6;\n"
    "  try {} finally { /*finally call*/ draw(); }\n"
    "}\n"
    "function nestedShadow(flag) {\n"
    "  const draw = () => 7;\n"
    "  if (flag) { /*shadow call*/ draw(); let draw = globalThis.other; }\n"
    "}\n"
    "function nestedLoop() {\n"
    "  const /*loop target*/ draw = () => 8;\n"
    "  for (const [item] of globalThis.items) { /*nested loop call*/ draw(); }\n"
    "}\n"
    "function nestedClassicLoop(flag) {\n"
    "  const /*classic loop target*/ draw = () => 9;\n"
    "  if (flag) { for (let i = 0; i < 1; i++) /*classic loop call*/ draw(); }\n"
    "}\n"
    "function nestedLoopShadow() {\n"
    "  const draw = () => 10;\n"
    "  for (const [draw] of globalThis.items) { /*loop shadow call*/ draw(); }\n"
    "}\n"
    "function nestedBlockMaker() {\n"
    "  const /*block closure target*/ draw = () => 11;\n"
    "  const runBlock = () => { return /*block closure call*/ draw(); };\n"
    "  return runBlock;\n"
    "}\n"
    "function nestedExpressionMaker() {\n"
    "  const /*expression closure target*/ draw = () => 12;\n"
    "  const runExpression = () => /*expression closure call*/ draw();\n"
    "  return runExpression;\n"
    "}\n"
    "function nestedParameterMaker() {\n"
    "  const draw = () => 13;\n"
    "  const runParameter = (draw) => /*closure parameter call*/ draw();\n"
    "  return runParameter;\n"
    "}\n"
    "function nestedHoistMaker() {\n"
    "  const draw = () => 14;\n"
    "  const runHoist = () => { if (false) { var draw; } return /*closure var call*/ draw(); };\n"
    "  return runHoist;\n"
    "}\n"
    "function localCatch() {\n"
    "  const /*catch target*/ draw = () => 15;\n"
    "  try { throw 1; } catch (err) { return /*catch call*/ draw(); }\n"
    "}\n"
    "function nestedCatchMaker() {\n"
    "  const /*closure catch target*/ draw = () => 16;\n"
    "  const runCatch = () => { try { throw 1; } catch { return /*closure catch call*/ draw(); } };\n"
    "  return runCatch;\n"
    "}\n"
    "function nestedWhileMaker() {\n"
    "  const /*closure while target*/ draw = () => 17;\n"
    "  const runWhile = () => { while (globalThis.active) { /*closure while call*/ draw(); } };\n"
    "  return runWhile;\n"
    "}\n"
    "function nestedWhileHeadMaker() {\n"
    "  const draw = () => 18;\n"
    "  const runWhileHead = () => { while (/*while head call*/ draw()) break; };\n"
    "  return runWhileHead;\n"
    "}\n"
    "function branchLocals(flag, defer, draw) {\n"
    "  if (flag) {\n"
    "    /*before branch declaration*/ draw();\n"
    "    const /*then branch target*/ draw = () => 19;\n"
    "    const branchDeferred = () => /*branch closure call*/ draw(); if (defer) return /*then branch call*/ draw();\n"
    "    return branchDeferred;\n"
    "  } else {\n"
    "    const /*else branch target*/ draw = () => 20;\n"
    "    if (defer) { return /*nested else branch call*/ draw(); }\n"
    "  }\n"
    "}\n"
    "function branchShadow(flag, deeper) {\n"
    "  if (flag) {\n"
    "    const draw = () => 21;\n"
    "    if (deeper) { /*shadowed branch call*/ draw(); let draw = globalThis.other; }\n"
    "  }\n"
    "}\n"
    "function branchIsolation(flag, draw) {\n"
    "  if (flag) { const draw = () => 22; }\n"
    "  else { return /*sibling branch call*/ draw(); }\n"
    "}\n"
    "function branchInLoop(items) {\n"
    "  for (const item of items) {\n"
    "    if (item) {\n"
    "      const /*loop branch target*/ draw = () => 23;\n"
    "      /*loop branch call*/ draw();\n"
    "    }\n"
    "  }\n"
    "}\n"
    "function branchEscape(flag, publish) {\n"
    "  if (flag) {\n"
    "    const draw = () => 24;\n"
    "    publish(draw);\n"
    "    return /*branch escape call*/ draw();\n"
    "  }\n"
    "}\n"
    "function branchBeforeInitialization(flag) {\n"
    "  if (flag) {\n"
    "    const premature = /*branch initializer call*/ draw(), draw = () => 25;\n"
    "    return premature;\n"
    "  }\n"
    "}\n"
    "function consumeDraw(_prefix, draw) { return /*argument parameter call*/ draw(); }\n"
    "function localArgument() {\n"
    "  const /*argument target*/ draw = () => 26;\n"
    "  const argumentClosure = () => /*argument closure call*/ draw();\n"
    "  consumeDraw(0, draw);\n"
    "  return /*argument local call*/ draw();\n"
    "}\n"
    "function memberArgument(receiver) {\n"
    "  const draw = () => 27;\n"
    "  receiver.consumeDraw(0, draw);\n"
    "  return /*member argument call*/ draw();\n"
    "}\n"
    "function constructorArgument(Sink) {\n"
    "  const draw = () => 28;\n"
    "  new Sink(draw);\n"
    "  return /*constructor argument call*/ draw();\n"
    "}\n"
    "function wrappedArgument() {\n"
    "  const draw = () => 29;\n"
    "  consumeDraw(0, draw);\n"
    "  consumeDraw(0, [draw]);\n"
    "  return /*wrapped argument call*/ draw();\n"
    "}\n"
    "function conditionalArgument(flag) {\n"
    "  const draw = () => 30;\n"
    "  if (flag) consumeDraw(0, draw);\n"
    "  return /*conditional argument call*/ draw();\n"
    "}\n"
    "function selfArgument(flag, receiver) {\n"
    "  if (flag) {\n"
    "    const /*self argument target*/ draw = () => receiver.replaceChildren(consumeDraw(0, draw));\n"
    "    return /*self argument call*/ draw();\n"
    "  }\n"
    "}\n"
    "function selfArgumentDeferred() {\n"
    "  const draw = () => consumeDraw(0, draw);\n"
    "  const deferred = () => /*self argument deferred call*/ draw();\n"
    "  return deferred();\n"
    "}\n"
    "function selfArgumentShadow() {\n"
    "  const draw = (draw) => consumeDraw(0, draw);\n"
    "  return /*self argument shadow call*/ draw();\n"
    "}\n"
    "function selfArgumentNested(sink) {\n"
    "  const draw = () => sink(() => consumeDraw(0, draw));\n"
    "  return /*self argument nested call*/ draw();\n"
    "}\n"
    "function selfArgumentOverwrite(other) {\n"
    "  const draw = () => consumeDraw(0, draw);\n"
    "  draw = other;\n"
    "  return /*self argument overwrite call*/ draw();\n"
    "}\n"
    "function selfArgumentAliasOverwrite(other) {\n"
    "  const draw = () => consumeDraw(0, draw);\n"
    "  let alias = draw;\n"
    "  alias = other;\n"
    "  return /*self argument alias overwrite call*/ draw();\n"
    "}\n"
    "\n"
    "{\n"
    "  /* first TDZ */ draw();\n"
    "  const /* first target */ draw = () => 1;\n"
    "  /* first call */ draw();\n"
    "}\n"
    "\n"
    "{\n"
    "  /* sibling TDZ */ draw();\n"
    "  const /* sibling target */ draw = () => 2;\n"
    "  const watch = new MutationObserver(/* observer argument */ draw);\n"
    "  /* sibling call */ draw();\n"
    "}\n"
    "\n"
    "{\n"
    "  /* outside both bindings */ draw();\n"
    "}\n"
    "\n"
    "function shadow(draw) {\n"
    "  return /* shadowed call */ draw();\n"
    "}\n"
    "\n"
    "{\n"
    "  const /* direct overwrite target */ draw = () => 3;\n"
    "  const watch = new MutationObserver(draw);\n"
    "  draw = globalThis.other;\n"
    "  /* observer direct overwrite */ draw();\n"
    "}\n"
    "\n"
    "{\n"
    "  const /* alias overwrite target */ draw = () => 4;\n"
    "  const watch = new MutationObserver(draw);\n"
    "  let alias = draw;\n"
    "  alias = globalThis.other;\n"
    "  /* observer alias overwrite */ draw();\n"
    "}\n"
    "\n"
    "{\n"
    "  const /* cross closure target */ draw = () => 5;\n"
    "  const watch = new MutationObserver(draw);\n"
    "  const deferred = () => /* observer cross closure */ draw();\n"
    "}\n"
    "{\n"
    "  const /* computed overwrite target */ draw = () => 6;\n"
    "  const watch = new MutationObserver(draw);\n"
    "  const alias = {draw};\n"
    "  alias['draw'] = globalThis.other;\n"
    "  /* observer computed overwrite */ draw();\n"
    "}\n"
    "{\n"
    "  const /* mutation callback target */ draw = () => 7;\n"
    "  const watch = new MutationObserver(draw);\n"
    "}\n"
    "{\n"
    "  const /* resize callback target */ draw = () => 8;\n"
    "  const watch = new ResizeObserver(draw);\n"
    "}\n";

static bool compiler_js_local_const_sites(const char *database, const char *path) {
    static const struct {
        const char *caller, *site, *target;
        int draw_targets;
    } cases[] = {
        {"unanchoredExpression", "/*unanchored call*/ ", NULL, 0},
        {"loopShadow", "/*loop call*/ ", NULL, 0},
        {"first", "/*first call*/ ", "/*first target*/ ", 1},
        {"second", "/*second call*/ ", "/*second target*/ ", 1},
        {"optionalCallback", "/*optional direct*/ ", "/*optional callback target*/ ", 1},
        {"optionalCallback", "/*optional callback*/ ", "/*optional callback target*/ ", 1},
        {"optionalShadow", "/*optional shadow direct*/ ", NULL, 0},
        {"optionalShadow", "/*optional shadow*/ ", NULL, 0},
        {"optionalOverwrite", "/*optional overwrite*/ ", NULL, 0},
        {"optionalAliasOverwrite", "/*optional alias overwrite*/ ", NULL, 0},
        {"optionalBeforeInitialization", "/*optional before initialization*/ ", NULL, 1},
        {"optionalBeforeInitialization", "/*optional later direct*/ ", "/*optional later target*/ ", 1},
        {"optionalWithoutDirect", "/*optional no direct evidence*/ ", NULL, 0},
        {"optionalDynamic", "/*optional dynamic*/ ", NULL, 0},
        {"nestedIf", "/*nested call*/ ", "/*nested target*/ ", 1},
        {"nestedFinally", "/*finally call*/ ", "/*finally target*/ ", 1},
        {"nestedShadow", "/*shadow call*/ ", NULL, 0},
        {"nestedLoop", "/*nested loop call*/ ", "/*loop target*/ ", 1},
        {"nestedClassicLoop", "/*classic loop call*/ ", "/*classic loop target*/ ", 1},
        {"nestedLoopShadow", "/*loop shadow call*/ ", NULL, 0},
        {"runBlock", "/*block closure call*/ ", "/*block closure target*/ ", 1},
        {"runExpression", "/*expression closure call*/ ", "/*expression closure target*/ ", 1},
        {"runParameter", "/*closure parameter call*/ ", NULL, 0},
        {"runHoist", "/*closure var call*/ ", NULL, 0},
        {"localCatch", "/*catch call*/ ", "/*catch target*/ ", 1},
        {"runCatch", "/*closure catch call*/ ", "/*closure catch target*/ ", 1},
        {"runWhileHead", "/*while head call*/ ", NULL, 0},
        {"runWhile", "/*closure while call*/ ", "/*closure while target*/ ", 1},
        {"branchLocals", "/*before branch declaration*/ ", NULL, 2},
        {"branchLocals", "/*then branch call*/ ", "/*then branch target*/ ", 2},
        {"branchLocals", "/*nested else branch call*/ ", "/*else branch target*/ ", 2},
        {"branchDeferred", "/*branch closure call*/ ", NULL, 0},
        {"branchShadow", "/*shadowed branch call*/ ", NULL, 0},
        {"branchIsolation", "/*sibling branch call*/ ", NULL, 0},
        {"branchInLoop", "/*loop branch call*/ ", "/*loop branch target*/ ", 1},
        {"branchEscape", "/*branch escape call*/ ", NULL, 0},
        {"branchBeforeInitialization", "/*branch initializer call*/ ", NULL, 0},
        {"localArgument", "/*argument local call*/ ", "/*argument target*/ ", 1},
        {"argumentClosure", "/*argument closure call*/ ", NULL, 0},
        {"consumeDraw", "/*argument parameter call*/ ", NULL, 0},
        {"memberArgument", "/*member argument call*/ ", NULL, 0},
        {"constructorArgument", "/*constructor argument call*/ ", NULL, 0},
        {"wrappedArgument", "/*wrapped argument call*/ ", NULL, 0},
        {"conditionalArgument", "/*conditional argument call*/ ", NULL, 0},
        {"selfArgument", "/*self argument call*/ ", "/*self argument target*/ ", 1},
        {"deferred", "/*self argument deferred call*/ ", NULL, 0},
        {"selfArgumentShadow", "/*self argument shadow call*/ ", NULL, 0},
        {"selfArgumentNested", "/*self argument nested call*/ ", NULL, 0},
        {"selfArgumentOverwrite", "/*self argument overwrite call*/ ", NULL, 0},
        {"selfArgumentAliasOverwrite", "/*self argument alias overwrite call*/ ", NULL, 0},
        {NULL, "/* first TDZ */ ", NULL, 0},
        {NULL, "/* sibling TDZ */ ", NULL, 0},
        {NULL, "/* first call */ ", "/* first target */ ", 1},
        {NULL, "/* sibling call */ ", "/* sibling target */ ", 1},
        {NULL, "/* outside both bindings */ ", NULL, 0},
        {"shadow", "/* shadowed call */ ", NULL, 0},
        {NULL, "/* observer direct overwrite */ ", NULL, 0},
        {NULL, "/* observer alias overwrite */ ", NULL, 0},
        {"deferred", "/* observer cross closure */ ", NULL, 0},
        {NULL, "/* observer computed overwrite */ ", NULL, 0},
    };
    char sha[65];
    cbm_sha256_hex(js_local_const_source, sizeof(js_local_const_source) - 1, sha);
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3_stmt *stmt = NULL;
    const char *sql =
        "SELECT s.origin=0 AND s.is_reference=0 AND s.leaf='draw' AND c.file_path=s.rel_path"
        " AND CASE WHEN ?1 IS NULL THEN c.label='Module' AND EXISTS("
        " SELECT 1 FROM call_site_files f WHERE f.project=s.project AND f.rel_path=s.rel_path"
        " AND f.source_hash=?7 AND f.counts_complete=1 AND f.analysis_limited=0)"
        " ELSE c.label='Function' AND c.name=?1 END,"
        " CASE WHEN ?4>=0 THEN s.category='internal_resolved' AND t.label='Function'"
        " AND t.name='draw' AND t.file_path=s.rel_path AND t.qualified_name GLOB '*.@js:*'"
        " AND json_extract(t.properties,'$.js_physical_decl')=1"
        " AND json_extract(t.properties,'$.name_start_byte')=?4"
        " AND json_extract(t.properties,'$.name_end_byte')=?4+4"
        " AND json_extract(e.properties,'$.strategy')='lsp_ts_local_const'"
        " AND json_extract(e.properties,'$.callee')='draw'"
        " AND (?1 IS NOT NULL OR (s.strategy='graph_calls' AND s.reason=''"
        " AND json_extract(t.properties,'$.source_sha256')=?7"
        " AND json_extract(t.properties,'$.name_source_origin')=0"
        " AND json_extract(t.properties,'$.js_logical_qn')=c.qualified_name||'.draw'"
        " AND COALESCE(json_extract(t.properties,'$.decl_ambiguous'),0)=0"
        " AND json_extract(e.properties,'$.line')=?6"
        " AND 1=(SELECT count(*) FROM edges d JOIN nodes f ON f.id=d.source_id"
        " WHERE d.project=s.project AND d.target_id=t.id AND d.type='DEFINES'"
        " AND f.label='File' AND f.file_path=s.rel_path)))"
        " ELSE s.category='dynamic_callable' AND s.target_qn='' AND s.strategy='lsp_unresolved'"
        " AND s.reason='dynamic_callable_target_unknown' END,"
        " (SELECT count(*) FROM edges a JOIN nodes dest ON dest.id=a.target_id"
        "  WHERE a.source_id=c.id AND a.type='CALLS' AND dest.name='draw'"
        "  AND (?1 IS NOT NULL OR json_extract(a.properties,'$.line')=?6)),"
        " EXISTS(SELECT 1 FROM index_coverage v, json_each(v.detail) d"
        "  WHERE v.project=s.project AND v.rel_path=s.rel_path AND v.kind='unresolved_calls'"
        "  AND json_extract(d.value,'$.caller')=s.caller_qn"
        "  AND json_extract(d.value,'$.start_byte')=s.start_byte"
        "  AND json_extract(d.value,'$.end_byte')=s.end_byte"
        "  AND json_extract(d.value,'$.category')='dynamic_callable'"
        "  AND json_extract(d.value,'$.reason')='dynamic_callable_target_unknown')"
        " FROM call_sites s JOIN nodes c ON c.project=s.project AND c.qualified_name=s.caller_qn"
        " LEFT JOIN nodes t ON t.project=s.project AND t.qualified_name=s.target_qn"
        " LEFT JOIN edges e ON e.source_id=c.id AND e.target_id=t.id AND e.type='CALLS'"
        " WHERE s.rel_path=?5 AND s.start_byte=?2 AND s.end_byte=?3"
        " AND NOT EXISTS(SELECT 1 FROM call_sites r WHERE r.project=s.project AND r.rel_path=s.rel_path"
        " AND r.start_byte=?8 AND r.end_byte=?8+4 AND r.leaf='draw' AND r.is_reference=0)";
    bool ok = store && sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &stmt, NULL) ==
                           SQLITE_OK;
    const char *argument = strstr(js_local_const_source, "/* observer argument */ draw");
    if (!argument)
        ok = false;
    for (size_t i = 0; ok && i < sizeof(cases) / sizeof(*cases); i++) {
        const char *site = strstr(js_local_const_source, cases[i].site);
        const char *target = cases[i].target ? strstr(js_local_const_source, cases[i].target) : NULL;
        if (!site || (cases[i].target && !target)) {
            ok = false;
            break;
        }
        sqlite3_int64 start = site - js_local_const_source + (sqlite3_int64)strlen(cases[i].site);
        sqlite3_int64 decl = target ? target - js_local_const_source +
                                          (sqlite3_int64)strlen(cases[i].target) : -1;
        int line = 1;
        for (const char *p = js_local_const_source; p < site; p++)
            line += *p == '\n';
        ok = sqlite3_reset(stmt) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 1, cases[i].caller, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_int64(stmt, 2, start) == SQLITE_OK &&
             sqlite3_bind_int64(stmt, 3, start + (sqlite3_int64)(sizeof("draw()") - 1)) == SQLITE_OK &&
             sqlite3_bind_int64(stmt, 4, decl) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 5, path, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_int(stmt, 6, line) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 7, sha, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_int64(stmt, 8, argument - js_local_const_source +
                                            (sqlite3_int64)(sizeof("/* observer argument */ ") - 1)) == SQLITE_OK &&
             sqlite3_step(stmt) == SQLITE_ROW &&
             sqlite3_column_int(stmt, 0) == 1 && sqlite3_column_int(stmt, 1) == 1 &&
             sqlite3_column_int(stmt, 2) == cases[i].draw_targets &&
             sqlite3_column_int(stmt, 3) == (decl < 0) &&
             sqlite3_step(stmt) == SQLITE_DONE;
        if (!ok)
            fprintf(stderr, "JS local const witness %s in %s (%s)\n", cases[i].site, database, path);
    }
    sqlite3_finalize(stmt);
    stmt = NULL;
    const char *physical_sql =
        "SELECT 1 FROM nodes WHERE file_path=?1 AND name='draw'"
        " AND json_extract(properties,'$.js_physical_decl')=1"
        " AND json_extract(properties,'$.name_start_byte')=?2";
    const char *const excluded[] = {
        "/* direct overwrite target */ ", "/* alias overwrite target */ ",
        "/* cross closure target */ ", "/* computed overwrite target */ ",
        "/* mutation callback target */ ", "/* resize callback target */ ",
    };
    ok = ok && sqlite3_prepare_v2(cbm_store_get_db(store), physical_sql, -1, &stmt, NULL) == SQLITE_OK;
    for (size_t i = 0; ok && i < sizeof(excluded) / sizeof(*excluded); i++) {
        const char *target = strstr(js_local_const_source, excluded[i]);
        ok = target && sqlite3_reset(stmt) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_int64(stmt, 2, target - js_local_const_source +
                                         (sqlite3_int64)strlen(excluded[i])) == SQLITE_OK &&
             sqlite3_step(stmt) == SQLITE_DONE;
        if (!ok)
            fprintf(stderr, "Unexpected JS physical declaration %s in %s (%s)\n", excluded[i], database, path);
    }
    sqlite3_finalize(stmt);
    cbm_store_close(store);
    return ok;
}

static const struct {
    const char *path;
    const char *source;
    const char *target_path;
    const char *target_name;
    int target_line;
} js_visibility_cases[] = {
    {.path = "visibility-lib.js", .source = "export function draw() {}\nexport function paint() {}\n"},
    {.path = "visibility-load.cjs", .source = "const assert = require('node:assert/strict');\n"
                                              "{ const draw = () => 1; }\nassert(42);\n"},
    {"visibility-top.js", "{ const draw = () => 1; }\nexport function draw() {}\ndraw();\n",
     "visibility-top.js", "draw", 2},
    {"visibility-named.mjs", "import {draw} from './visibility-lib.js';\n"
                             "{ const draw = () => 1; }\ndraw();\n",
     "visibility-lib.js", "draw", 1},
    {"visibility-alias.mjs", "import {paint as draw} from './visibility-lib.js';\n"
                             "{ const draw = () => 1; }\ndraw();\n",
     "visibility-lib.js", "paint", 2},
};

static bool compiler_js_visibility_controls(const char *database) {
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3_stmt *stmt = NULL;
    const char *sql =
        "SELECT s.category='internal_resolved' AND s.origin=0 AND s.is_reference=0"
        " AND t.file_path=?4 AND t.name=?5 AND t.start_line=?6"
        " FROM call_sites s LEFT JOIN nodes t ON t.project=s.project AND t.qualified_name=s.target_qn"
        " WHERE s.rel_path=?1 AND s.start_byte=?2 AND s.end_byte=?3";
    bool ok = store && sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &stmt, NULL) == SQLITE_OK;
    for (size_t i = 0; ok && i < sizeof(js_visibility_cases) / sizeof(*js_visibility_cases); i++) {
        if (!js_visibility_cases[i].target_path)
            continue;
        const char *source = js_visibility_cases[i].source;
        const char *site = strstr(source, "\ndraw();");
        ok = site && sqlite3_reset(stmt) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 1, js_visibility_cases[i].path, -1, SQLITE_STATIC) == SQLITE_OK;
        if (ok) {
            sqlite3_int64 start = site + 1 - source;
            ok = sqlite3_bind_int64(stmt, 2, start) == SQLITE_OK &&
                 sqlite3_bind_int64(stmt, 3, start + (sqlite3_int64)(sizeof("draw()") - 1)) == SQLITE_OK &&
                 sqlite3_bind_text(stmt, 4, js_visibility_cases[i].target_path, -1, SQLITE_STATIC) == SQLITE_OK &&
                 sqlite3_bind_text(stmt, 5, js_visibility_cases[i].target_name, -1, SQLITE_STATIC) == SQLITE_OK &&
                 sqlite3_bind_int(stmt, 6, js_visibility_cases[i].target_line) == SQLITE_OK &&
                 sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 1 &&
                 sqlite3_step(stmt) == SQLITE_DONE;
        }
        if (!ok)
            fprintf(stderr, "JS visibility control for %s (%s)\n", js_visibility_cases[i].path, database);
    }
    sqlite3_finalize(stmt);
    const char *loader_sql =
        "SELECT count(*) FROM call_sites WHERE rel_path='visibility-load.cjs' AND origin=0"
        " AND is_reference=0 AND category='external_dependency' AND reason='external_symbol_not_indexed'"
        " AND ((leaf='require' AND start_byte=15 AND end_byte=44)"
        "   OR (leaf='assert' AND start_byte=72 AND end_byte=82))";
    stmt = NULL;
    ok = ok && sqlite3_prepare_v2(cbm_store_get_db(store), loader_sql, -1, &stmt, NULL) == SQLITE_OK &&
         sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 2;
    sqlite3_finalize(stmt);
    cbm_store_close(store);
    return ok;
}

static const char js_local_object_source[] =
    "async function closedObject(assert) {\n"
    "  const panel = { /* await field */ open: async () => 1, /* assertion field */ check: async "
    "() => true,\n"
    "    /* chain field */ read: async () => ' value ' };\n"
    "  await /* await object */ panel['open']();\n"
    "  assert.equal(await /* assertion object */ panel.check(), true);\n"
    "  return (await /* chain object */ panel[\"read\"]()).trim();\n"
    "}\n"
    "function localHttpName() {\n"
    "  const axios = { /* local get field */ get: url => url };\n"
    "  return /* local get object */ axios['get']('/literal-local');\n"
    "}\n"
    "function directObjectWrite(other) {\n"
    "  const panel = { /* direct field */ openDirect: () => 1 };\n"
    "  panel.openDirect = other;\n"
    "  return /* direct object */ panel.openDirect();\n"
    "}\n"
    "function bracketObjectWrite(other) {\n"
    "  const panel = { /* bracket field */ openBracket: () => 1 };\n"
    "  panel['openBracket'] = other;\n"
    "  return /* bracket object */ panel['openBracket']();\n"
    "}\n"
    "function dynamicObjectCall(key) {\n"
    "  const panel = { /* dynamic field */ openDynamic: () => 1 };\n"
    "  panel[key]();\n"
    "  return /* dynamic object */ panel['openDynamic']();\n"
    "}\n"
    "function escapedObjectCall() {\n"
    "  const panel = { /* escaped field */ openEscaped: () => 1 };\n"
    "  panel['\\u006fpenEscaped']();\n"
    "  return /* escaped object */ panel.openEscaped();\n"
    "}\n"
    "function aliasObjectWrite(other) {\n"
    "  const panel = { /* alias field */ openAlias: () => 1 };\n"
    "  const alias = panel;\n"
    "  alias.openAlias = other;\n"
    "  return /* alias object */ panel.openAlias();\n"
    "}\n"
    "function consumedObject(consume) {\n"
    "  const panel = { /* consume field */ openConsumed: () => 1 };\n"
    "  consume(panel);\n"
    "  return /* consume object */ panel.openConsumed();\n"
    "}\n"
    "function computedObject(key) {\n"
    "  const panel = { /* computed field */ openComputed: () => 1, [key]: () => 2 };\n"
    "  return /* computed object */ panel.openComputed();\n"
    "}\n"
    "function spreadObject(extra) {\n"
    "  const panel = { /* spread field */ openSpread: () => 1, ...extra };\n"
    "  return /* spread object */ panel.openSpread();\n"
    "}\n"
    "function extendedObject(other) {\n"
    "  const panel = { /* extended field */ openExtended: () => 1 };\n"
    "  panel.extra = other;\n"
    "  return /* extended object */ panel.openExtended();\n"
    "}\n"
    "function capturedObject(defer) {\n"
    "  const panel = { /* captured field */ openCaptured: () => 1 };\n"
    "  return defer(function capturedCallback() { return /* captured object */ "
    "panel.openCaptured(); });\n"
    "}\n"
    "function shadowedObject(defer) {\n"
    "  const panel = { /* shadowed field */ openShadowed: () => 1 };\n"
    "  return defer(function shadowedCallback(panel) { return /* shadowed object */ "
    "panel.openShadowed(); });\n"
    "}\n"
    "function nestedObject(enabled) {\n"
    "  const panel = { /* nested field */ openNested: () => 1 };\n"
    "  if (enabled) { return /* nested object */ panel.openNested(); }\n"
    "}\n"
    "function duplicateObject() {\n"
    "  const panel = { /* duplicate field */ openDuplicate: () => 1, openDuplicate: () => 2 };\n"
    "  return /* duplicate object */ panel.openDuplicate();\n"
    "}\n";

static const char *const js_local_object_paths[] = {"local-object.js", "local-object-commonjs.cjs"};

static const char js_local_rpc_source[] = "function localRpcName() {\n"
                                          "  const DemoServiceClient = { GetDemo: () => 1 };\n"
                                          "  return DemoServiceClient['GetDemo']();\n"
                                          "}\n";

static const char js_object_collision_source[] =
    "function callerJs() { const panel = { sharedObjectMethod: () => 1 }; return "
    "panel.sharedObjectMethod(); }\n"
    "function collidingCaller() { const panel = { uniqueJs: () => 1 }; return panel.uniqueJs(); }\n"
    "run(async () => { const panel = { moduleJs: () => 1 }; await panel.moduleJs(); });\n";

static const char cjs_object_collision_source[] =
    "function callerCjs() { const panel = { sharedObjectMethod: () => 2 }; return "
    "panel.sharedObjectMethod(); }\n"
    "function collidingCaller() { const panel = { uniqueCjs: () => 2 }; return panel.uniqueCjs(); "
    "}\n"
    "run(async () => { const panel = { moduleCjs: () => 2 }; await panel.moduleCjs(); });\n";

static bool compiler_js_local_object_controls(const char *database) {
    const char *sql =
        "WITH expected(path,leaf) AS (VALUES"
        " ('object-collision.js','sharedObjectMethod'),('object-collision.cjs','sharedObjectMethod'"
        "),"
        " ('object-collision.js','uniqueJs'),('object-collision.cjs','uniqueCjs'),"
        " ('object-collision.js','moduleJs'),('object-collision.cjs','moduleCjs'))"
        " SELECT (SELECT count(*) FROM expected e WHERE 1=(SELECT count(*) FROM call_sites s"
        " WHERE s.rel_path=e.path AND s.leaf=e.leaf AND s.origin=0 AND s.is_reference=0"
        " AND s.category='unresolved' AND s.target_qn='' AND s.reason='ambiguous_declaration'"
        " AND s.strategy='lsp_unresolved'))=6"
        " AND NOT EXISTS(SELECT 1 FROM edges e JOIN nodes t ON t.id=e.target_id"
        " WHERE e.type='CALLS' AND (t.file_path,t.name) IN (SELECT path,leaf FROM expected)),"
        " (SELECT count(*) FROM edges e JOIN nodes c ON c.id=e.source_id"
        " JOIN nodes t ON t.id=e.target_id WHERE e.type='CALLS'"
        " AND c.file_path='ServiceClient.js' AND c.name='localRpcName'"
        " AND t.file_path=c.file_path AND t.name='GetDemo'),"
        " (SELECT count(*) FROM edges e JOIN nodes c ON c.id=e.source_id"
        " WHERE c.file_path='ServiceClient.js' AND e.type='GRPC_CALLS')";
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3_stmt *stmt = NULL;
    bool found = store &&
                 sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &stmt, NULL) == SQLITE_OK &&
                 sqlite3_step(stmt) == SQLITE_ROW;
    bool ok = found && sqlite3_column_int(stmt, 0) == 1 && sqlite3_column_int(stmt, 1) == 1 &&
              sqlite3_column_int(stmt, 2) == 0;
    if (found && !ok)
        fprintf(stderr, "JS local object controls in %s: identity=%d CALLS=%d GRPC_CALLS=%d\n",
                database, sqlite3_column_int(stmt, 0), sqlite3_column_int(stmt, 1),
                sqlite3_column_int(stmt, 2));
    sqlite3_finalize(stmt);
    cbm_store_close(store);
    return ok;
}

static bool compiler_js_local_object_sites(const char *database, const char *path) {
    static const struct {
        const char *caller, *site, *target, *leaf;
        bool resolves;
    } cases[] = {
        {"closedObject", "/* await object */ ", "/* await field */ ", "open", true},
        {"closedObject", "/* assertion object */ ", "/* assertion field */ ", "check", true},
        {"closedObject", "/* chain object */ ", "/* chain field */ ", "read", true},
        {"localHttpName", "/* local get object */ ", "/* local get field */ ", "get", true},
        {"directObjectWrite", "/* direct object */ ", "/* direct field */ ", "openDirect", false},
        {"bracketObjectWrite", "/* bracket object */ ", "/* bracket field */ ", "openBracket",
         false},
        {"dynamicObjectCall", "/* dynamic object */ ", "/* dynamic field */ ", "openDynamic",
         false},
        {"escapedObjectCall", "/* escaped object */ ", "/* escaped field */ ", "openEscaped",
         false},
        {"aliasObjectWrite", "/* alias object */ ", "/* alias field */ ", "openAlias", false},
        {"consumedObject", "/* consume object */ ", "/* consume field */ ", "openConsumed", false},
        {"computedObject", "/* computed object */ ", "/* computed field */ ", "openComputed",
         false},
        {"spreadObject", "/* spread object */ ", "/* spread field */ ", "openSpread", false},
        {"extendedObject", "/* extended object */ ", "/* extended field */ ", "openExtended",
         false},
        {"capturedCallback", "/* captured object */ ", "/* captured field */ ", "openCaptured",
         false},
        {"shadowedCallback", "/* shadowed object */ ", "/* shadowed field */ ", "openShadowed",
         false},
        {"nestedObject", "/* nested object */ ", "/* nested field */ ", "openNested", false},
        {"duplicateObject", "/* duplicate object */ ", "/* duplicate field */ ", "openDuplicate",
         false},
    };
    const char *sql =
        "WITH old_target AS (SELECT id,qualified_name FROM nodes WHERE file_path=?1 AND "
        "label='Function'"
        " AND name=?4 AND json_extract(properties,'$.name_start_byte')=?6"
        " AND json_extract(properties,'$.name_end_byte')=?6+length(?4)"
        " AND json_extract(properties,'$.name_source_origin')=0"
        " AND json_extract(properties,'$.source_sha256')=?7"
        " AND COALESCE(json_extract(properties,'$.js_physical_decl'),0)=0)"
        " SELECT s.origin=0 AND s.is_reference=0 AND s.leaf=?4 AND c.label='Function' AND c.name=?5"
        " AND c.file_path=s.rel_path,"
        " CASE WHEN ?8 THEN s.category='internal_resolved' AND s.strategy='graph_calls'"
        " AND s.target_qn IN (SELECT qualified_name FROM old_target)"
        " AND 1=(SELECT count(*) FROM edges e WHERE e.project=s.project AND e.type='CALLS'"
        " AND e.source_id=c.id AND e.target_id IN (SELECT id FROM old_target)"
        " AND json_extract(e.properties,'$.strategy')='lsp_ts_local_const'"
        " AND (?5<>'localHttpName' OR json_extract(e.properties,'$.args[0].v')='/literal-local'))"
        " AND NOT EXISTS(SELECT 1 FROM edges e WHERE e.project=s.project AND e.source_id=c.id"
        " AND e.type IN ('HTTP_CALLS','GRPC_CALLS'))"
        " ELSE s.target_qn NOT IN (SELECT qualified_name FROM old_target) AND NOT EXISTS("
        " SELECT 1 FROM edges e JOIN nodes t ON t.id=e.target_id"
        " WHERE e.project=s.project AND e.type='CALLS' AND e.source_id=c.id AND t.name=?4"
        " AND (t.id IN (SELECT id FROM old_target) OR "
        "json_extract(e.properties,'$.strategy')='lsp_ts_local_const'))"
        " END FROM call_sites s JOIN nodes c ON c.project=s.project AND "
        "c.qualified_name=s.caller_qn"
        " WHERE s.rel_path=?1 AND s.start_byte=?2 AND s.end_byte=?3";
    char sha[65];
    cbm_sha256_hex(js_local_object_source, sizeof(js_local_object_source) - 1, sha);
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3_stmt *stmt = NULL;
    bool ok =
        store && sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &stmt, NULL) == SQLITE_OK;
    for (size_t i = 0; ok && i < sizeof(cases) / sizeof(*cases); i++) {
        const char *site = strstr(js_local_object_source, cases[i].site);
        const char *closing = site ? strchr(site, ')') : NULL;
        const char *target = strstr(js_local_object_source, cases[i].target);
        if (!closing || !target) {
            ok = false;
            break;
        }
        sqlite3_int64 start = site - js_local_object_source + (sqlite3_int64)strlen(cases[i].site);
        sqlite3_int64 end = closing - js_local_object_source + 1;
        sqlite3_int64 decl =
            target - js_local_object_source + (sqlite3_int64)strlen(cases[i].target);
        ok = sqlite3_reset(stmt) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_int64(stmt, 2, start) == SQLITE_OK &&
             sqlite3_bind_int64(stmt, 3, end) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 4, cases[i].leaf, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 5, cases[i].caller, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_int64(stmt, 6, decl) == SQLITE_OK &&
             sqlite3_bind_text(stmt, 7, sha, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_int(stmt, 8, cases[i].resolves) == SQLITE_OK &&
             sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 1 &&
             sqlite3_column_int(stmt, 1) == 1 && sqlite3_step(stmt) == SQLITE_DONE;
        if (!ok)
            fprintf(stderr, "JS local object witness %s in %s (%s)\n", cases[i].site, database, path);
    }
    sqlite3_finalize(stmt);
    cbm_store_close(store);
    return ok;
}

TEST(compiler_pipeline_js_local_const_preserves_physical_identity) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_fixture(&fixture) && cbm_unsetenv("CBM_TS_FACTS_HELPER") == 0 &&
              th_write_file(TH_PATH(fixture.root, "b.js"), js_local_const_source) == 0 &&
              th_write_file(TH_PATH(fixture.root, "local.cjs"), js_local_const_source) == 0 &&
              th_write_file(TH_PATH(fixture.root, "ServiceClient.js"), js_local_rpc_source) == 0 &&
              th_write_file(TH_PATH(fixture.root, "object-collision.js"),
                            js_object_collision_source) == 0 &&
              th_write_file(TH_PATH(fixture.root, "object-collision.cjs"),
                            cjs_object_collision_source) == 0;
    for (size_t i = 0; ok && i < sizeof(js_visibility_cases) / sizeof(*js_visibility_cases); i++)
        ok = th_write_file(TH_PATH(fixture.root, js_visibility_cases[i].path),
                           js_visibility_cases[i].source) == 0;
    for (size_t i = 0; ok && i < sizeof(js_local_object_paths) / sizeof(*js_local_object_paths);
         i++)
        ok = th_write_file(TH_PATH(fixture.root, js_local_object_paths[i]),
                           js_local_object_source) == 0;
    ok = ok && compiler_pipeline_git(fixture.root, "add", "--", ".");
    static const char *const names[] = {"js-local-const-serial", "js-local-const-parallel",
                                        "js-local-const-spill"};
    for (int mode = 0; ok && mode < (int)(sizeof(names) / sizeof(*names)); mode++) {
        char database[4096];
        snprintf(database, sizeof(database), "%s/%s.db", fixture.base, names[mode]);
        CompilerPipelineSnapshot snapshot = {0};
        ok = compiler_pipeline_mode(mode) &&
             compiler_pipeline_run(&fixture, names[mode], &snapshot) &&
             snapshot.workers == (mode == 0 ? 1 : 4) &&
             compiler_js_local_const_sites(database, "b.js") &&
             compiler_js_local_const_sites(database, "local.cjs") &&
             compiler_js_visibility_controls(database);
        for (size_t i = 0; ok && i < sizeof(js_local_object_paths) / sizeof(*js_local_object_paths);
             i++)
            ok = compiler_js_local_object_sites(database, js_local_object_paths[i]);
        ok = ok && compiler_js_local_object_controls(database);
        compiler_pipeline_snapshot_free(&snapshot);
    }
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static bool compiler_onclick_source(char *source, size_t capacity, const char *receiver,
                                    const char *modifier, unsigned repeat) {
    int head = snprintf(source, capacity,
        "function install() {\n"
        "  const /* self target */ draw = () => {\n"
        "    for (let i = 0; i < 1; i++) {\n"
        "      const b = %s;\n"
        "      b.onclick = %s(event) => {\n"
        "        if (event) /* new self */ draw();\n", receiver, modifier);
    static const char extra[] = "      draw();\n";
    static const char tail[] =
        "      };\n    }\n  };\n  /* self direct */ draw();\n}\n"
        "function optionalCallback(got, connected) {\n"
        "  const /* old target */ good = () => 2;\n"
        "  if (connected) /* old direct */ good();\n"
        "  got.wait?.then(() => { if (connected) /* old callback */ good(); });\n}\n"
        "function other() {\n"
        "  const /* different draw */ draw = () => 3;\n"
        "  const /* different good */ good = () => 4;\n"
        "  draw();\n  good();\n}\n"
        "function Target() {}\nfunction Caller() { Target(); }\n";
    if (head < 0 || (size_t)head + repeat * (sizeof(extra) - 1) + sizeof(tail) > capacity)
        return false;
    char *end = source + head;
    for (unsigned i = 0; i < repeat; i++) {
        memcpy(end, extra, sizeof(extra) - 1);
        end += sizeof(extra) - 1;
    }
    memcpy(end, tail, sizeof(tail));
    return true;
}

static sqlite3_int64 compiler_onclick_span(const char *source, const char *marker) {
    const char *found = strstr(source, marker);
    return found ? (sqlite3_int64)(found - source + strlen(marker)) : -1;
}

typedef enum {
    ONCLICK_SELF, ONCLICK_EXCLUDED_SHAPE, ONCLICK_UNKNOWN, ONCLICK_STATIC,
} CompilerOnclickExpected;

static bool compiler_onclick_rows(const char *database, const char *path, const char *source,
                                   CompilerOnclickExpected expected) {
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3_stmt *stmt = NULL;
    const char *sql =
        "SELECT s.origin=0 AND s.is_reference=0 AND s.leaf='draw' AND CASE ?4"
        " WHEN 0 THEN s.category='internal_resolved' AND s.strategy='compiler_self' AND s.reason=''"
        " AND s.caller_qn=p.qualified_name AND s.target_qn=p.qualified_name"
        " WHEN 1 THEN s.strategy<>'compiler_self'"
        " WHEN 2 THEN s.category='dynamic_callable' AND s.strategy='lsp_unresolved'"
        " AND s.reason='dynamic_callable_target_unknown' AND s.target_qn=''"
        " AND s.caller_qn=json_extract(p.properties,'$.js_logical_qn')"
        " WHEN 3 THEN s.category='internal_resolved' AND s.strategy='graph_calls'"
        " AND t.name='Target' AND t.file_path=s.rel_path"
        " AND s.caller_qn=json_extract(p.properties,'$.js_logical_qn')"
        " AND EXISTS(SELECT 1 FROM edges e JOIN nodes c ON c.id=e.source_id"
        " WHERE e.type='CALLS' AND c.qualified_name=s.caller_qn AND e.target_id=t.id"
        " AND json_extract(e.properties,'$.strategy')='lsp_compiler_static') END,"
        " NOT EXISTS(SELECT 1 FROM edges e JOIN nodes c ON c.id=e.source_id"
        " WHERE e.type='CALLS' AND e.target_id=p.id AND (e.source_id=p.id"
        " OR c.qualified_name=json_extract(p.properties,'$.js_logical_qn'))),"
        " EXISTS(SELECT 1 FROM nodes d WHERE d.project=s.project AND d.file_path=s.rel_path"
        " AND d.name='draw' AND d.qualified_name<>p.qualified_name"
        " AND json_extract(d.properties,'$.name_start_byte')=?5)"
        " FROM call_sites s JOIN nodes p ON p.project=s.project AND p.file_path=s.rel_path"
        " AND p.name='draw' AND json_extract(p.properties,'$.js_physical_decl')=1"
        " AND json_extract(p.properties,'$.name_start_byte')=?3"
        " LEFT JOIN nodes t ON t.project=s.project AND t.qualified_name=s.target_qn"
        " WHERE s.rel_path=?1 AND s.start_byte=?2 AND s.end_byte=?2+6";
    bool ok = store && sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &stmt, NULL) == SQLITE_OK &&
              sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_bind_int64(stmt, 2, compiler_onclick_span(source, "/* new self */ ")) == SQLITE_OK &&
              sqlite3_bind_int64(stmt, 3, compiler_onclick_span(source, "/* self target */ ")) == SQLITE_OK &&
              sqlite3_bind_int(stmt, 4, expected) == SQLITE_OK &&
              sqlite3_bind_int64(stmt, 5, compiler_onclick_span(source, "/* different draw */ ")) == SQLITE_OK &&
              sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 1 &&
              sqlite3_column_int(stmt, 1) == 1 && sqlite3_column_int(stmt, 2) == 1 &&
              sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    cbm_store_close(store);
    if (!ok)
        fprintf(stderr, "JS onclick witness %s (%s), expected state %d\n", path, database, expected);
    return ok;
}

static bool compiler_onclick_old_calls(const char *database, const char *path, const char *source) {
    sqlite3_int64 direct = compiler_onclick_span(source, "/* old direct */ ");
    if (direct < 0)
        return false;
    int line = 1;
    for (sqlite3_int64 i = 0; i < direct; i++)
        line += source[i] == '\n';
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3_stmt *stmt = NULL;
    const char *sql =
        "SELECT count(*)=2 AND count(DISTINCT s.start_byte)=2 FROM call_sites s"
        " JOIN nodes t ON t.project=s.project AND t.qualified_name=s.target_qn"
        " JOIN nodes c ON c.project=s.project AND c.qualified_name=s.caller_qn"
        " JOIN edges e ON e.type='CALLS' AND e.source_id=c.id AND e.target_id=t.id"
        " WHERE s.rel_path=?1 AND s.start_byte IN (?2,?3) AND s.end_byte=s.start_byte+6"
        " AND s.is_reference=0 AND s.origin=0 AND s.leaf='good' AND s.category='internal_resolved'"
        " AND c.name='optionalCallback' AND t.name='good' AND t.file_path=s.rel_path"
        " AND json_extract(t.properties,'$.js_physical_decl')=1"
        " AND json_extract(t.properties,'$.name_start_byte')=?4"
        " AND json_extract(e.properties,'$.strategy')='lsp_ts_local_const'"
        " AND json_extract(e.properties,'$.line')=?5";
    bool ok = store && sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &stmt, NULL) == SQLITE_OK &&
              sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_bind_int64(stmt, 2, direct) == SQLITE_OK &&
              sqlite3_bind_int64(stmt, 3, compiler_onclick_span(source, "/* old callback */ ")) == SQLITE_OK &&
              sqlite3_bind_int64(stmt, 4, compiler_onclick_span(source, "/* old target */ ")) == SQLITE_OK &&
              sqlite3_bind_int(stmt, 5, line) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW &&
              sqlite3_column_int(stmt, 0) == 1 && sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    cbm_store_close(store);
    if (!ok)
        fprintf(stderr, "JS onclick earlier callback lost or changed in %s (%s)\n", path, database);
    return ok;
}

TEST(compiler_pipeline_js_onclick_self_preserves_physical_identity) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_fixture(&fixture);
    const struct {
        const char *path, *receiver, *modifier;
        unsigned repeat;
        CompilerOnclickExpected expected;
    } files[] = {{"a.js", "el(\"button\")", "", 0, ONCLICK_SELF},
                 {"stress.cjs", "el(\"button\")", "", 479, ONCLICK_SELF},
                 {"literal.js", "{}", "", 0, ONCLICK_EXCLUDED_SHAPE},
                 {"async.cjs", "el(\"button\")", "async ", 0, ONCLICK_EXCLUDED_SHAPE}};
    char sources[sizeof(files) / sizeof(*files)][8192];
    for (size_t i = 0; ok && i < sizeof(files) / sizeof(*files); i++)
        ok = compiler_onclick_source(sources[i], sizeof(sources[i]), files[i].receiver,
                                     files[i].modifier, files[i].repeat) &&
             th_write_file(TH_PATH(fixture.root, files[i].path), sources[i]) == 0;
    ok = ok && compiler_pipeline_git(fixture.root, "add", "--", ".");
    const struct {
        const char *profile, *helper_mode, *status;
        CompilerOnclickExpected expected;
    } cases[] = {{NULL, NULL, NULL, ONCLICK_SELF},
                 {"file_index_v1", "file_index_onclick_nearby", "complete", ONCLICK_SELF},
                 {"file_index_v1", "file_index_onclick_unknown", "complete", ONCLICK_UNKNOWN},
                 {"file_index_v1", "file_index_onclick_static", "complete", ONCLICK_STATIC},
                 {"proof_index_v1", "proof_index_onclick_partial", "partial", ONCLICK_UNKNOWN}};
    for (size_t i = 0; ok && i < sizeof(cases) / sizeof(*cases); i++) {
        if (cases[i].profile) {
            ok = cbm_setenv("CBM_TS_FACTS_HELPER", "__cbm_compiler_runner_helper", 1) == 0 &&
                 cbm_setenv("CBM_TS_FACTS_PROFILE", cases[i].profile, 1) == 0 &&
                 cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", cases[i].helper_mode, 1) == 0;
        } else {
            ok = cbm_unsetenv("CBM_TS_FACTS_HELPER") == 0;
        }
        for (int mode = 0; ok && mode < 2; mode++) {
            char name[64], database[4096];
            snprintf(name, sizeof(name), "onclick-%zu-%d", i, mode);
            snprintf(database, sizeof(database), "%s/%s.db", fixture.base, name);
            int marks_before = compiler_pipeline_marker_count(&fixture);
            CompilerPipelineSnapshot snapshot = {0};
            ok = compiler_pipeline_mode(mode) && compiler_pipeline_run(&fixture, name, &snapshot) &&
                 snapshot.workers == (mode == 0 ? 1 : 4);
            int marks_after = compiler_pipeline_marker_count(&fixture);
            if (cases[i].profile) {
                ok = ok && marks_before >= 0 && marks_after == marks_before + 1 &&
                     snapshot.compiler_rows == 1 &&
                     compiler_pipeline_language(&snapshot, "typescript", cases[i].status, 7, 1) &&
                     strstr(snapshot.compiler, cases[i].profile);
            } else {
                ok = ok && marks_before == 0 && marks_after == 0 && snapshot.compiler_rows == 0 &&
                     !snapshot.compiler;
            }
            for (size_t f = 0; ok && f < sizeof(files) / sizeof(*files); f++)
                ok = compiler_onclick_rows(database, files[f].path, sources[f],
                                           f ? files[f].expected : cases[i].expected) &&
                     compiler_onclick_old_calls(database, files[f].path, sources[f]);
            if (!ok)
                fprintf(stderr, "JS onclick case %zu mode %d status=%s\n", i, mode,
                        snapshot.compiler ? snapshot.compiler : "(missing)");
            compiler_pipeline_snapshot_free(&snapshot);
        }
    }
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static char *compiler_go_services(const char *database) {
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3_stmt *statement = NULL;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *rows = doc ? yyjson_mut_arr(doc) : NULL;
    if (rows)
        yyjson_mut_doc_set_root(doc, rows);
    const char *sql =
        "SELECT 'node',label,qualified_name,name FROM nodes WHERE label IN ('Route','Process')"
        " UNION ALL SELECT 'edge',e.type,s.qualified_name,t.qualified_name FROM edges e"
        " JOIN nodes s ON s.id=e.source_id JOIN nodes t ON t.id=e.target_id"
        " WHERE e.type IN ('HANDLES','SPAWNS','HTTP_CALLS')"
        " OR (e.type='CALLS' AND (t.label IN ('Route','Process')"
        " OR t.name IN ('Handle','HandleFunc','Command','CommandContext','Get','Set',"
        "'TypeFor','callbacks','i')))"
        " ORDER BY 1,2,3,4";
    bool ok = store && rows &&
              sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &statement, NULL) == SQLITE_OK;
    int routes = 0, processes = 0, handles = 0, spawns = 0, http = 0, false_calls = 0;
    unsigned spawned = 0;
    int step = SQLITE_DONE;
    while (ok && (step = sqlite3_step(statement)) == SQLITE_ROW) {
        const char *kind = (const char *)sqlite3_column_text(statement, 0);
        const char *type = (const char *)sqlite3_column_text(statement, 1);
        const char *target = (const char *)sqlite3_column_text(statement, 3);
        bool node = strcmp(kind, "node") == 0;
        routes += node && strcmp(type, "Route") == 0;
        processes += node && strcmp(type, "Process") == 0;
        handles += !node && strcmp(type, "HANDLES") == 0;
        spawns += !node && strcmp(type, "SPAWNS") == 0;
        http += !node && strcmp(type, "HTTP_CALLS") == 0;
        false_calls += !node && strcmp(type, "CALLS") == 0 &&
                       strncmp(target, "__route__", 9) != 0;
        if (!node && strcmp(type, "SPAWNS") == 0) {
            static const char *const programs[] = {
                "__process__alias-bin", "__process__alias-context",
                "__process__dot-bin", "__process__dot-context"};
            for (unsigned i = 0; i < 4; i++)
                if (strcmp(target, programs[i]) == 0)
                    spawned |= 1u << i;
        }
        yyjson_mut_val *row = yyjson_mut_arr_add_arr(doc, rows);
        for (int i = 0; ok && i < 4; i++) {
            const char *text = (const char *)sqlite3_column_text(statement, i);
            ok = text && yyjson_mut_arr_add_strcpy(doc, row, text);
        }
    }
    ok = ok && step == SQLITE_DONE && routes == 5 && processes == 5 && handles == 0 &&
         spawns == 6 && http == 1 && false_calls == 0 && spawned == 15u;
    char *json = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
    if (!ok)
        fprintf(stderr, "Go services: routes=%d processes=%d handles=%d spawns=%d http=%d "
                        "false_calls=%d\n", routes, processes, handles, spawns, http, false_calls);
    sqlite3_finalize(statement);
    yyjson_mut_doc_free(doc);
    cbm_store_close(store);
    return json;
}

static bool compiler_go_index_callee_sites(const char *database) {
    static const char *const invocations[] = {
        "reflect.TypeFor[string]()", "reflect.TypeFor[int]()", "callbacks[i]()"};
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3_stmt *statement = NULL;
    const char *sql =
        "SELECT category,target_qn,reason,is_reference FROM call_sites"
        " WHERE rel_path='leaf/leaf.go' AND start_byte=?1 AND end_byte=?2";
    bool ok = store &&
              sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &statement, NULL) == SQLITE_OK;
    for (size_t i = 0; ok && i < sizeof(invocations) / sizeof(*invocations); i++) {
        const char *position = strstr(compiler_go_external_alias, invocations[i]);
        ok = position &&
             sqlite3_bind_int64(statement, 1, position - compiler_go_external_alias) == SQLITE_OK &&
             sqlite3_bind_int64(statement, 2,
                                position - compiler_go_external_alias + strlen(invocations[i])) ==
                 SQLITE_OK &&
             sqlite3_step(statement) == SQLITE_ROW &&
             sqlite3_column_int(statement, 3) == 0;
        if (ok) {
            const char *category = (const char *)sqlite3_column_text(statement, 0);
            const char *target = (const char *)sqlite3_column_text(statement, 1);
            const char *reason = (const char *)sqlite3_column_text(statement, 2);
            ok = category && (i == 0
                     ? strcmp(category, "external_dependency") == 0 &&
                           target && strcmp(target, "reflect.TypeFor") == 0 &&
                           reason && strcmp(reason, "external_symbol_not_indexed") == 0
                     : strcmp(category, "internal_resolved") != 0 &&
                           strcmp(category, "external_dependency") != 0 &&
                           (!target || !target[0]));
        }
        ok = ok && sqlite3_step(statement) == SQLITE_DONE;
        sqlite3_reset(statement);
        sqlite3_clear_bindings(statement);
    }
    sqlite3_finalize(statement);
    cbm_store_close(store);
    return ok;
}

static bool compiler_go_value_sites(const CompilerPipelineFixture *fixture, const char *database,
                                    bool compiler) {
    static const struct {
        const char *invocation, *callee, *caller, *label;
    } cases[] = {
        {"callbacks[i](1)", "callbacks", "IndexedArgument", "Function"},
        {"func() {}()", "func() {}", "Literal", "Function"},
        {"makeFn()()", "makeFn()", "Returned", "Function"},
        {"(*ptr)()", "(*ptr)", "Pointer", "Function"},
        {"(<-queue)()", "(<-queue)", "Received", "Function"},
        {"value.(func())()", "(func())", "Asserted", "Function"},
        {"(fn)()", "(fn)", "Parenthesized", "Function"},
        {"func() int { return 1 }()", "func() int { return 1 }", "leaf.go", "File"},
    };
    char hash[65];
    cbm_sha256_hex(compiler_go_external_alias, sizeof(compiler_go_external_alias) - 1, hash);
    cbm_store_t *store = cbm_store_open_path_query(database);
    char *project = cbm_project_name_from_path(fixture->root);
    sqlite3_stmt *statement = NULL;
    const char *sql =
        "SELECT s.category,s.target_qn,s.reason,s.strategy,s.leaf,s.start_byte,s.end_byte,"
        "s.origin,s.is_reference,n.name,n.file_path,n.label,f.source_hash,"
        "NOT EXISTS(SELECT 1 FROM edges e WHERE e.project=s.project"
        " AND e.source_id=n.id AND e.type='CALLS') FROM call_sites s"
        " JOIN call_site_files f ON f.project=s.project AND f.rel_path=s.rel_path"
        " JOIN nodes n ON n.project=s.project AND n.qualified_name=s.caller_qn"
        " WHERE s.project=?1 AND s.rel_path='leaf/leaf.go'"
        " AND s.start_byte=?2 AND s.end_byte=?3";
    bool ok = store && project &&
              sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &statement, NULL) == SQLITE_OK;
    for (size_t c = 0; ok && c < sizeof(cases) / sizeof(*cases); c++) {
        const char *position = strstr(compiler_go_external_alias, cases[c].invocation);
        sqlite3_int64 start = position - compiler_go_external_alias;
        sqlite3_int64 end = start + strlen(cases[c].invocation);
        ok = sqlite3_bind_text(statement, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
             sqlite3_bind_int64(statement, 2, start) == SQLITE_OK &&
             sqlite3_bind_int64(statement, 3, end) == SQLITE_OK &&
             sqlite3_step(statement) == SQLITE_ROW;
        if (ok) {
            const char *expected[] = {"dynamic_callable",
                                      "",
                                      compiler ? "dynamic_callable_target_unknown"
                                               : "lexical_value_not_exact_callable",
                                      "lsp_unresolved",
                                      cases[c].callee,
                                      cases[c].caller,
                                      "leaf/leaf.go",
                                      cases[c].label,
                                      hash};
            const int columns[] = {0, 1, 2, 3, 4, 9, 10, 11, 12};
            for (size_t i = 0; ok && i < sizeof(columns) / sizeof(*columns); i++) {
                const char *text = (const char *)sqlite3_column_text(statement, columns[i]);
                ok = text && strcmp(text, expected[i]) == 0;
            }
            ok = ok && sqlite3_column_int64(statement, 5) == start &&
                 sqlite3_column_int64(statement, 6) == end &&
                 sqlite3_column_int(statement, 7) == 0 && sqlite3_column_int(statement, 8) == 0 &&
                 sqlite3_column_int(statement, 13) == 1 && sqlite3_step(statement) == SQLITE_DONE;
        }
        if (!ok)
            fprintf(stderr, "Go value site: compiler=%d caller=%s span=%lld:%lld\n", compiler,
                    cases[c].caller, (long long)start, (long long)end);
        sqlite3_reset(statement);
        sqlite3_clear_bindings(statement);
    }
    sqlite3_finalize(statement);
    cbm_store_close(store);
    free(project);
    return ok;
}

static bool compiler_go_shadowed_write_is_local(const char *database) {
    cbm_store_t *store = cbm_store_open_path_query(database);
    sqlite3_stmt *statement = NULL;
    const char *sql =
        "SELECT NOT EXISTS(SELECT 1 FROM edges e WHERE e.source_id=s.id AND e.target_id=t.id"
        " AND e.type='WRITES') FROM nodes s JOIN nodes t USING(project,file_path)"
        " WHERE s.file_path='leaf/leaf.go' AND s.name='Caller' AND s.label='Function'"
        " AND t.name='Health' AND t.label='Function'";
    bool ok = store &&
              sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &statement, NULL) == SQLITE_OK &&
              sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_int(statement, 0) == 1 &&
              sqlite3_step(statement) == SQLITE_DONE;
    if (!ok)
        fprintf(stderr, "Go local callback write must not bind package function Health\n");
    sqlite3_finalize(statement);
    cbm_store_close(store);
    return ok;
}

static bool compiler_go_noncall_sites(const CompilerPipelineFixture *fixture, const char *database) {
    static const struct {
        bool dot;
        const char *invocation, *caller, *category, *reason, *strategy;
    } cases[] = {
        {false, "max(1, 2)", "NonCalls", "unclassified", "", ""},
        {false, "Count(1)", "NonCalls", "unclassified", "", ""},
        {false, "len(values[:])", "ShadowedBuiltin", "dynamic_callable",
         "dynamic_callable_target_unknown", "lsp_unresolved"},
        {true, "Count(3)", "ShadowedConversion", "internal_resolved", "", "graph_calls"},
    };
    cbm_store_t *store = cbm_store_open_path_query(database);
    char *project = cbm_project_name_from_path(fixture->root);
    sqlite3_stmt *statement = NULL;
    const char *sql =
        "SELECT s.category,s.reason,s.strategy,s.target_qn,n.name,f.source_hash,"
        "s.origin,s.is_reference,EXISTS(SELECT 1 FROM edges e"
        " JOIN nodes t ON t.id=e.target_id WHERE e.project=s.project AND e.source_id=n.id"
        " AND e.type='CALLS' AND t.qualified_name=s.target_qn AND t.name='Count'"
        " AND t.file_path='mid/mid.go'"
        " AND json_extract(e.properties,'$.strategy')='lsp_compiler_static'),"
        "NOT EXISTS(SELECT 1 FROM edges e WHERE e.project=s.project"
        " AND e.source_id=n.id AND e.type='CALLS')"
        " FROM call_sites s JOIN call_site_files f USING(project,rel_path)"
        " JOIN nodes n ON n.project=s.project AND n.qualified_name=s.caller_qn"
        " WHERE s.project=?1 AND s.rel_path=?2 AND s.start_byte=?3 AND s.end_byte=?4";
    bool ok = store && project &&
              sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &statement, NULL) == SQLITE_OK;
    for (size_t c = 0; ok && c < sizeof(cases) / sizeof(*cases); c++) {
        const char *source = cases[c].dot ? compiler_go_external_dot : compiler_go_external_alias;
        const char *position = strstr(source, cases[c].invocation);
        char hash[65];
        cbm_sha256_hex(source, strlen(source), hash);
        ok = position &&
             sqlite3_bind_text(statement, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
             sqlite3_bind_text(statement, 2, cases[c].dot ? "mid/mid.go" : "leaf/leaf.go",
                               -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_int64(statement, 3, position - source) == SQLITE_OK &&
             sqlite3_bind_int64(statement, 4,
                                position - source + strlen(cases[c].invocation)) == SQLITE_OK &&
             sqlite3_step(statement) == SQLITE_ROW;
        const char *expected[] = {cases[c].category, cases[c].reason, cases[c].strategy,
                                  cases[c].caller, hash};
        const int columns[] = {0, 1, 2, 4, 5};
        for (size_t i = 0; ok && i < sizeof(columns) / sizeof(*columns); i++) {
            const char *text = (const char *)sqlite3_column_text(statement, columns[i]);
            ok = text && strcmp(text, expected[i]) == 0;
        }
        if (ok) {
            const char *target = (const char *)sqlite3_column_text(statement, 3);
            ok = target && (cases[c].dot ? target[0] != '\0' : target[0] == '\0') &&
                 sqlite3_column_int(statement, 6) == 0 &&
                 sqlite3_column_int(statement, 7) == 0 &&
                 sqlite3_column_int(statement, cases[c].dot ? 8 : 9) == 1 &&
                 sqlite3_step(statement) == SQLITE_DONE;
        }
        if (!ok)
            fprintf(stderr, "Go noncall site: caller=%s invocation=%s\n",
                    cases[c].caller, cases[c].invocation);
        sqlite3_reset(statement);
        sqlite3_clear_bindings(statement);
    }
    sqlite3_finalize(statement);
    cbm_store_close(store);
    free(project);
    return ok;
}

TEST(compiler_pipeline_go_external_services_preserve_architecture_without_false_calls) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, true) &&
              th_write_file(TH_PATH(fixture.root, "leaf/leaf.go"), compiler_go_external_alias) == 0 &&
              th_write_file(TH_PATH(fixture.root, "mid/mid.go"), compiler_go_external_dot) == 0 &&
              th_append_file(TH_PATH(fixture.root, "solo/solo.go"),
                             "func Handle() {}\nfunc HandleFunc() {}\nfunc Command() {}\n"
                             "func CommandContext() {}\nfunc Get() {}\nfunc Set() {}\n"
                             "func TypeFor() {}\nfunc callbacks() {}\nfunc i() {}\n") == 0 &&
              cbm_setenv("CBM_COMPILER_GO_TEST_MODE", "external_services", 1) == 0;
    char *canonical = NULL;
    static const char *const names[] = {"external-seq", "external-par", "external-spill"};
    for (int mode = 0; ok && mode < 3; mode++) {
        CompilerPipelineSnapshot snapshot = {0};
        char database[4096];
        snprintf(database, sizeof(database), "%s/%s.db", fixture.base, names[mode]);
        ok = compiler_pipeline_mode(mode) &&
             compiler_pipeline_run(&fixture, names[mode], &snapshot) &&
             snapshot.compiler_rows == 1 && snapshot.compiler_edges == 5 &&
             snapshot.workers == (mode == 0 ? 1 : 4) &&
             compiler_pipeline_language(&snapshot, "go", "complete", 25, 39) &&
             compiler_go_index_callee_sites(database) &&
             compiler_go_value_sites(&fixture, database, true) &&
             compiler_go_shadowed_write_is_local(database) &&
             compiler_go_noncall_sites(&fixture, database);
        char *services = ok ? compiler_go_services(database) : NULL;
        ok = ok && services && strstr(services, "__route__ANY__/alias") &&
             strstr(services, "__route__ANY__/alias-handle") &&
             strstr(services, "__route__ANY__/dot") &&
             strstr(services, "__route__ANY__/dot-handle") &&
             strstr(services, "api.example.org/real") &&
             strstr(services, "__process__alias-bin") &&
             strstr(services, "__process__alias-context") &&
             strstr(services, "__process__dot-bin") &&
             strstr(services, "__process__dot-context") &&
             strstr(services, "__process__<dynamic>") &&
             !strstr(services, "other-library") && !strstr(services, "other-bin") &&
             !strstr(services, "shadow") && !strstr(services, "/dynamic") &&
             !strstr(services, "unproven") &&
             !strstr(services, "header");
        if (ok && mode == 0)
            canonical = strdup(services);
        else if (ok)
            ok = canonical && strcmp(canonical, services) == 0;
        if (!ok)
            fprintf(stderr, "Go external services mode=%d workers=%d compiler=%s\n", mode,
                    snapshot.workers, snapshot.compiler ? snapshot.compiler : "(missing)");
        free(services);
        compiler_pipeline_snapshot_free(&snapshot);
    }
    free(canonical);
    CompilerPipelineSnapshot native = {0};
    char database[4096];
    snprintf(database, sizeof(database), "%s/external-native.db", fixture.base);
    ok = ok && cbm_unsetenv("CBM_GO_FACTS_HELPER") == 0 &&
         compiler_pipeline_mode(0) &&
         compiler_pipeline_run(&fixture, "external-native", &native) &&
         native.compiler_rows == 0 && native.compiler_edges == 0 && native.workers == 1 &&
         native.coverage_complete && native.counts_complete &&
         compiler_go_value_sites(&fixture, database, false) &&
         compiler_go_shadowed_write_is_local(database);
    compiler_pipeline_snapshot_free(&native);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_go_recomputes_package_reverse_closure_and_reuses_preflight) {
    for (int mode = 0; mode < 3; mode++) {
        CompilerPipelineFixture fixture;
        bool ok = compiler_go_fixture(&fixture, mode == 2) && compiler_pipeline_mode(mode) &&
                  th_append_file(TH_PATH(fixture.root, "solo/solo.go"),
                                   "func InitialValue() int { return 1 }\n"
                                   "var initial = InitialValue()\n") == 0 &&
                  th_append_file(TH_PATH(fixture.root, "leaf/leaf.go"),
                                   "func InitialValue() int { return 1 }\n"
                                   "var initial = InitialValue()\n") == 0;
        char database[4096];
        snprintf(database, sizeof(database), "%s/closure.db", fixture.base);
        CompilerPipelineSnapshot initial = {0}, solo = {0}, reverse = {0}, full = {0};
        ok = ok && compiler_pipeline_run(&fixture, "closure", &initial) &&
             initial.compiler_edges == 4 && compiler_pipeline_marker_count(&fixture) == 1 &&
             compiler_go_top_level_file_caller(&fixture, database, "solo/solo.go", "InitialValue") &&
             compiler_go_top_level_file_caller(&fixture, database, "leaf/leaf.go", "InitialValue");
        int64_t leaf_before = compiler_go_target_id(&fixture, database, "leaf/leaf.go");
        int64_t solo_before = compiler_go_target_id(&fixture, database, "solo/solo.go");
        ok = ok && th_append_file(TH_PATH(fixture.root, "solo/solo.go"), "// solo edit\n") == 0 &&
             compiler_pipeline_run(&fixture, "closure", &solo) &&
             solo.route == CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR && solo.compiler_edges == 4 &&
             compiler_pipeline_marker_count(&fixture) == 2 &&
             compiler_go_target_id(&fixture, database, "leaf/leaf.go") == leaf_before &&
             compiler_go_target_id(&fixture, database, "solo/solo.go") != solo_before &&
             compiler_go_top_level_file_caller(&fixture, database, "solo/solo.go", "InitialValue") &&
             compiler_go_top_level_file_caller(&fixture, database, "leaf/leaf.go", "InitialValue");
        solo_before = compiler_go_target_id(&fixture, database, "solo/solo.go");
        int64_t mid_before = compiler_go_target_id(&fixture, database, "mid/mid.go");
        int64_t app_before = compiler_go_target_id(&fixture, database, "app/app.go");
        /* No source change, and no recorded leaf imports: only compiler keys
         * can discover these unchanged and previously unconnected consumers. */
        ok = ok && cbm_setenv("CBM_COMPILER_GO_TEST_DEPENDENCY", "changed", 1) == 0 &&
             compiler_pipeline_run(&fixture, "closure", &reverse) &&
             reverse.route == CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR &&
             reverse.compiler_edges == 4 && compiler_pipeline_marker_count(&fixture) == 3 &&
             compiler_go_target_id(&fixture, database, "solo/solo.go") == solo_before &&
             compiler_go_target_id(&fixture, database, "leaf/leaf.go") != leaf_before &&
             compiler_go_target_id(&fixture, database, "mid/mid.go") != mid_before &&
             compiler_go_target_id(&fixture, database, "app/app.go") != app_before &&
             compiler_go_top_level_file_caller(&fixture, database, "solo/solo.go", "InitialValue") &&
             compiler_go_top_level_file_caller(&fixture, database, "leaf/leaf.go", "InitialValue") &&
             compiler_pipeline_run(&fixture, "full", &full) &&
             strcmp(reverse.canonical, full.canonical) == 0;
        if (!ok)
            fprintf(stderr, "Go closure mode=%d routes=%d/%d markers=%d edges=%d/%d/%d\n",
                    mode, solo.route, reverse.route, compiler_pipeline_marker_count(&fixture),
                    initial.compiler_edges, solo.compiler_edges, reverse.compiler_edges);
        compiler_pipeline_snapshot_free(&initial);
        compiler_pipeline_snapshot_free(&solo);
        compiler_pipeline_snapshot_free(&reverse);
        compiler_pipeline_snapshot_free(&full);
        compiler_pipeline_fixture_free(&fixture);
        ASSERT_TRUE(ok);
    }
    PASS();
}

TEST(compiler_pipeline_go_membership_and_build_context_changes_force_full) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, false) && compiler_pipeline_mode(0);
    CompilerPipelineSnapshot snapshot = {0};
    ok = ok && compiler_pipeline_run(&fixture, "fallback", &snapshot);
    compiler_pipeline_snapshot_free(&snapshot);
    ok = ok && th_write_file(TH_PATH(fixture.root, "leaf/new.go"),
                              "package leaf\nfunc New() {}\n") == 0 &&
         compiler_pipeline_git(fixture.root, "add", "-A", "--", "leaf/new.go") &&
         compiler_pipeline_run(&fixture, "fallback", &snapshot) &&
         snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL;
    compiler_pipeline_snapshot_free(&snapshot);
    ok = ok && cbm_unlink(TH_PATH(fixture.root, "leaf/new.go")) == 0 &&
         compiler_pipeline_git(fixture.root, "add", "-A", "--", "leaf/new.go") &&
         compiler_pipeline_run(&fixture, "fallback", &snapshot) &&
         snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL;
    compiler_pipeline_snapshot_free(&snapshot);
    ok = ok && cbm_setenv("CBM_COMPILER_GO_TEST_MODE", "context_changed", 1) == 0 &&
         compiler_pipeline_run(&fixture, "fallback", &snapshot) &&
         snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL;
    compiler_pipeline_snapshot_free(&snapshot);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_go_partial_index_preserves_native_and_forces_full) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, true) &&
              cbm_setenv("CBM_COMPILER_GO_TEST_MODE", "partial_index", 1) == 0;
    char *canonical = NULL;
    for (int mode = 0; ok && mode < 3; mode++) {
        CompilerPipelineSnapshot snapshot = {0};
        const char *name = mode == 0 ? "partial" : mode == 1 ? "parallel" : "spill";
        ok = compiler_pipeline_mode(mode) && compiler_pipeline_run(&fixture, name, &snapshot) &&
             snapshot.compiler_edges == 1 && snapshot.coverage_complete &&
             snapshot.counts_complete &&
             snapshot.go_unselected_files == 0 &&
             compiler_pipeline_language(&snapshot, "go", "partial", 25, 1) &&
             strstr(snapshot.compiler, "\"facts_schema\":2") &&
             strstr(snapshot.compiler, "\"failed_packages\":1") &&
             strstr(snapshot.compiler, "\"authoritative_files\":1");
        if (ok && mode == 0)
            canonical = strdup(snapshot.canonical);
        else if (ok)
            ok = canonical && strcmp(canonical, snapshot.canonical) == 0 &&
                 snapshot.workers > 1;
        compiler_pipeline_snapshot_free(&snapshot);
    }
    static const char *const modes[] = {
        "partial_index", "complete_index", "complete_index", "complete_index", "complete_index",
        "partial_index",
    };
    for (size_t i = 0; ok && i < sizeof(modes) / sizeof(modes[0]); i++) {
        bool partial = strcmp(modes[i], "partial_index") == 0;
        CompilerPipelineSnapshot snapshot = {0};
        ok = (i != 3 || th_write_file(TH_PATH(fixture.root, ".git/selection-error"), "") == 0) &&
             compiler_pipeline_mode(0) &&
             cbm_setenv("CBM_COMPILER_GO_TEST_MODE", modes[i], 1) == 0 &&
             compiler_pipeline_run(&fixture, "partial", &snapshot) &&
             snapshot.route == (i == 2 || i == 4 ? CBM_INCREMENTAL_ROUTE_NOOP
                                                 : CBM_INCREMENTAL_ROUTE_FORCED_FULL) &&
             snapshot.compiler_edges == 1 &&
             snapshot.go_unselected_files == (i == 1 || i == 2 ? 24U : 0U) &&
             compiler_pipeline_language(&snapshot, "go", partial ? "partial" : "complete",
                                        25, 1) &&
             (!partial || (canonical && strcmp(canonical, snapshot.canonical) == 0));
        if (!ok)
            fprintf(stderr, "Go index phase=%zu route=%d edges=%d status=%s\n", i,
                    snapshot.route, snapshot.compiler_edges,
                    snapshot.compiler ? snapshot.compiler : "(missing)");
        compiler_pipeline_snapshot_free(&snapshot);
    }
    free(canonical);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static bool compiler_go_chunk_profile(bool compact) {
    return cbm_setenv("CBM_COMPILER_GO_TEST_MODE",
                       compact ? "compact_chunk_index" : "chunk_index", 1) == 0 &&
           cbm_setenv("CBM_GO_FACTS_PROFILE",
                       compact ? "chunk_index_v2" : "chunk_index_v1", 1) == 0;
}

static bool compiler_pipeline_chunk_modes(bool compact) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, true) &&
              compiler_go_chunk_profile(compact);
    char *canonical = NULL;
    for (int mode = 0; ok && mode < 3; mode++) {
        CompilerPipelineSnapshot snapshot = {0};
        const char *name = mode == 0 ? "chunk" : mode == 1 ? "chunk-par" : "chunk-spill";
        ok = compiler_pipeline_mode(mode) && compiler_pipeline_run(&fixture, name, &snapshot) &&
             snapshot.compiler_edges == 1 && snapshot.coverage_complete &&
             snapshot.counts_complete &&
             snapshot.go_unselected_files == 24 &&
             compiler_pipeline_language(&snapshot, "go", "complete", 25, 1) &&
             strstr(snapshot.compiler, compact ? "\"facts_schema\":4" : "\"facts_schema\":3") &&
             strstr(snapshot.compiler, compact ? "\"profile\":\"chunk_index_v2\"" :
                                                 "\"profile\":\"chunk_index_v1\"");
        if (ok && mode == 0)
            canonical = strdup(snapshot.canonical);
        else if (ok)
            ok = canonical && strcmp(canonical, snapshot.canonical) == 0;
        if (!ok)
            fprintf(stderr, "Go chunk mode=%d status=%s\n", mode,
                    snapshot.compiler ? snapshot.compiler : "(missing)");
        compiler_pipeline_snapshot_free(&snapshot);
    }
    CompilerPipelineSnapshot repeat = {0};
    ok = ok && compiler_pipeline_mode(0) && compiler_pipeline_run(&fixture, "chunk", &repeat) &&
         repeat.route == CBM_INCREMENTAL_ROUTE_NOOP &&
         canonical && strcmp(canonical, repeat.canonical) == 0;
    compiler_pipeline_snapshot_free(&repeat);
    free(canonical);
    compiler_pipeline_fixture_free(&fixture);
    return ok;
}

TEST(compiler_pipeline_go_chunk_index_matches_modes_and_reuses_preflight) {
    ASSERT_TRUE(compiler_pipeline_chunk_modes(false));
    ASSERT_TRUE(compiler_pipeline_chunk_modes(true));
    PASS();
}

TEST(compiler_pipeline_go_chunk_profile_rejects_legacy_helper_output) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, false) && compiler_pipeline_mode(0);
    const char *profiles[] = {"", "chunk_index_v1", "chunk_index_v2"};
    const char *modes[] = {"packages", "complete_index", "chunk_index", "compact_chunk_index"};
    for (size_t p = 0; ok && p < sizeof(profiles) / sizeof(profiles[0]); p++) {
        ok = cbm_setenv("CBM_GO_FACTS_PROFILE", profiles[p], 1) == 0;
        for (size_t i = 0; ok && i < sizeof(modes) / sizeof(modes[0]); i++) {
            if ((!p && i < 2) || (p && i == p + 1))
                continue;
            CompilerPipelineSnapshot snapshot = {0};
            ok = cbm_setenv("CBM_COMPILER_GO_TEST_MODE", modes[i], 1) == 0 &&
                 compiler_pipeline_run(&fixture, modes[i], &snapshot) &&
                 snapshot.compiler_edges == 0 &&
                 compiler_pipeline_language(&snapshot, "go", "degraded", 5, 0) &&
                 strstr(snapshot.compiler, p ? "requested compiler chunk profile missing" :
                                               "unrequested compiler chunk profile");
            compiler_pipeline_snapshot_free(&snapshot);
        }
    }
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_go_helper_deadline_keeps_native_fallback) {
    CompilerPipelineFixture fixture;
    CompilerPipelineSnapshot snapshot = {0};
    bool ok = compiler_go_fixture(&fixture, false) && compiler_pipeline_mode(0) &&
              cbm_setenv("CBM_GO_FACTS_PROFILE", "chunk_index_v2", 1) == 0 &&
              cbm_setenv("CBM_COMPILER_GO_TEST_MODE", "timed_out", 1) == 0 &&
              compiler_pipeline_run(&fixture, "timed_out", &snapshot) &&
              snapshot.compiler_edges == 0 &&
              compiler_pipeline_language(&snapshot, "go", "degraded", 5, 0) &&
              strstr(snapshot.compiler, "helper_timeout");
    compiler_pipeline_snapshot_free(&snapshot);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static bool compiler_pipeline_chunk_directory(const CompilerPipelineFixture *fixture,
                                               char directory[4096]) {
    FILE *file = cbm_fopen(TH_PATH(fixture->root, ".git/chunk-directory.txt"), "rb");
    size_t bytes = file ? fread(directory, 1, 4095, file) : 0;
    bool valid = file && bytes && feof(file) && !ferror(file);
    if (file)
        fclose(file);
    directory[bytes] = '\0';
    return valid;
}

static bool compiler_pipeline_chunk_rebind(bool compact) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, false) &&
              compiler_go_chunk_profile(compact);
    const char *paths[] = {"leaf/leaf.go", "leaf/leaf_test.go", "mid/mid.go",
                           "app/app.go", "solo/solo.go"};
    cbm_file_info_t files[5] = {0};
    char absolute[5][4096];
    for (size_t i = 0; i < 5; i++) {
        snprintf(absolute[i], sizeof(absolute[i]), "%s/%s", fixture.root, paths[i]);
        files[i] = (cbm_file_info_t){
            .path = absolute[i], .rel_path = (char *)paths[i], .language = CBM_LANG_GO};
    }
    cbm_gbuf_t *graph = ok ? cbm_gbuf_new("fixture", fixture.root) : NULL;
    char error[256], directory[4096] = {0};
    CBMCompilerRun *original = graph
        ? cbm_compiler_runner_prepare(fixture.root, files, 5, graph, NULL, error, sizeof(error))
        : NULL;
    ok = ok && cbm_compiler_runner_has_chunk_index(original) &&
         compiler_pipeline_chunk_directory(&fixture, directory);
    CBMCompilerRun *rebound = ok
        ? cbm_compiler_runner_rebind(original, fixture.root, files, 5, graph, NULL,
                                      error, sizeof(error)) : NULL;
    cbm_compiler_runner_free(original);
    cbm_gbuf_free(graph);
    char hash[65];
    static const char source[] =
        "package solo\nfunc Target() {}\nfunc Caller() { Target(); }\n";
    cbm_sha256_hex(source, sizeof(source) - 1, hash);
    const CBMCompilerFacts *view = NULL;
    ok = ok && rebound && cbm_compiler_runner_has_chunk_index(rebound) &&
         cbm_compiler_runner_acquire_file(rebound, CBM_LANG_GO, "solo/solo.go", hash, &view) &&
         view && cbm_compiler_facts_count(view) == 1;
    cbm_compiler_runner_release_file(rebound, CBM_LANG_GO);
    ok = ok && cbm_compiler_runner_finish_files(rebound);
    cbm_compiler_runner_free(rebound);
    cbm_dir_t *remaining = directory[0] ? cbm_opendir(directory) : NULL;
    ok = ok && !remaining;
    if (remaining)
        cbm_closedir(remaining);
    compiler_pipeline_fixture_free(&fixture);
    return ok;
}

TEST(compiler_pipeline_go_chunk_rebind_retains_transport_until_last_owner) {
    ASSERT_TRUE(compiler_pipeline_chunk_rebind(false));
    ASSERT_TRUE(compiler_pipeline_chunk_rebind(true));
    PASS();
}

static bool compiler_pipeline_chunk_reuse(bool compact) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, false) && compiler_pipeline_mode(0) &&
              compiler_go_chunk_profile(compact);
    char database[4096];
    snprintf(database, sizeof(database), "%s/chunk-reuse.db", fixture.base);
    cbm_pipeline_t *pipeline = ok
        ? cbm_pipeline_new(fixture.root, database, CBM_MODE_FULL) : NULL;
    for (int phase = 0; ok && phase < 3; phase++) {
        if (phase == 1)
            ok = th_write_file(TH_PATH(fixture.root, "solo/solo.go"),
                               "package solo\nfunc Target() {}\nfunc Caller() { Target(); }\n"
                               "// changed source\n") == 0;
        CompilerPipelineSnapshot snapshot = {0};
        ok = ok && pipeline && cbm_pipeline_run(pipeline) == 0 &&
             compiler_pipeline_read(database, cbm_pipeline_project_name(pipeline), &snapshot) &&
             snapshot.compiler_edges == 1 &&
             compiler_pipeline_language(&snapshot, "go", "complete", 5, 1);
        if (ok && phase == 2)
            ok = cbm_pipeline_incremental_test_last_route() == CBM_INCREMENTAL_ROUTE_NOOP;
        compiler_pipeline_snapshot_free(&snapshot);
    }
    cbm_pipeline_free(pipeline);
    compiler_pipeline_fixture_free(&fixture);
    return ok;
}

TEST(compiler_pipeline_go_chunk_reused_pipeline_keeps_current_owner) {
    ASSERT_TRUE(compiler_pipeline_chunk_reuse(false));
    ASSERT_TRUE(compiler_pipeline_chunk_reuse(true));
    PASS();
}

static void compiler_pipeline_corrupt_chunk(void *userdata) {
    CompilerPipelineFixture *fixture = userdata;
    char directory[4096];
    bool valid = compiler_pipeline_chunk_directory(fixture, directory);
    cbm_dir_t *entries = valid ? cbm_opendir(directory) : NULL;
    cbm_dirent_t *entry;
    while (entries && (entry = cbm_readdir(entries))) {
        if (strncmp(entry->name, "chunk-", 6) == 0) {
            (void)th_write_file(TH_PATH(directory, entry->name), "changed");
        }
    }
    if (entries)
        cbm_closedir(entries);
}

static void compiler_pipeline_corrupt_chunk_before_publish(cbm_pipeline_t *pipeline,
                                                            const char *stage, void *userdata) {
    (void)pipeline;
    (void)stage;
    compiler_pipeline_corrupt_chunk(userdata);
}

static bool compiler_pipeline_chunk_late_mutation(bool compact) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_go_fixture(&fixture, true) &&
              compiler_go_chunk_profile(compact) &&
              compiler_pipeline_mode(0);
    CompilerPipelineSnapshot baseline = {0};
    ok = ok && compiler_pipeline_run(&fixture, "chunk-seal", &baseline);
    compiler_pipeline_snapshot_free(&baseline);
    char database[4096];
    snprintf(database, sizeof(database), "%s/chunk-seal.db", fixture.base);
    for (int phase = 0; ok && phase < 6; phase++) {
        int mode = phase / 2;
        unsigned char before[32], after[32];
        char source[160];
        snprintf(source, sizeof(source),
                 "package solo\nfunc Target() {}\nfunc Caller() { Target(); }\n// seal %d\n", phase);
        ok = compiler_pipeline_mode(mode) &&
             th_write_file(TH_PATH(fixture.root, "solo/solo.go"), source) == 0 &&
             compiler_pipeline_database_digest(database, before);
        cbm_pipeline_t *pipeline = ok
            ? cbm_pipeline_new(fixture.root, database, CBM_MODE_FULL) : NULL;
        if (phase % 2 == 0)
            cbm_pipeline_incremental_test_before_final_manifest_once(
                compiler_pipeline_corrupt_chunk, &fixture);
        else
            cbm_pipeline_set_before_publish_hook_for_tests(
                pipeline, compiler_pipeline_corrupt_chunk_before_publish, &fixture);
        int rc = pipeline ? cbm_pipeline_run(pipeline) : -1;
        ok = ok && rc == CBM_PIPELINE_ABORT_PRESERVE_DB &&
             compiler_pipeline_database_digest(database, after) &&
             memcmp(before, after, sizeof(before)) == 0;
        if (!ok)
            fprintf(stderr, "chunk late seal mode=%d boundary=%d rc=%d\n", mode, phase % 2, rc);
        cbm_pipeline_free(pipeline);
        cbm_pipeline_incremental_test_reset_faults();
    }
    compiler_pipeline_fixture_free(&fixture);
    return ok;
}

TEST(compiler_pipeline_go_chunk_late_mutation_preserves_database) {
    ASSERT_TRUE(compiler_pipeline_chunk_late_mutation(false));
    ASSERT_TRUE(compiler_pipeline_chunk_late_mutation(true));
    PASS();
}

TEST(compiler_pipeline_go_chunk_noop_late_mutation_preserves_database) {
    for (unsigned compact = 0; compact < 2; compact++) {
        CompilerPipelineFixture fixture;
        bool ok = compiler_go_fixture(&fixture, false) && compiler_pipeline_mode(0) &&
                  compiler_go_chunk_profile(compact);
        CompilerPipelineSnapshot baseline = {0};
        ok = ok && compiler_pipeline_run(&fixture, "chunk-noop-seal", &baseline);
        compiler_pipeline_snapshot_free(&baseline);
        char database[4096];
        snprintf(database, sizeof(database), "%s/chunk-noop-seal.db", fixture.base);
        unsigned char before[32], after[32];
        ok = ok && compiler_pipeline_database_digest(database, before);
        cbm_pipeline_t *pipeline = ok
            ? cbm_pipeline_new(fixture.root, database, CBM_MODE_FULL) : NULL;
        cbm_pipeline_incremental_test_before_final_manifest_once(
            compiler_pipeline_corrupt_chunk, &fixture);
        int rc = pipeline ? cbm_pipeline_run(pipeline) : -1;
        ok = ok && rc == CBM_PIPELINE_ABORT_PRESERVE_DB &&
             cbm_pipeline_incremental_test_last_route() == CBM_INCREMENTAL_ROUTE_NOOP &&
             compiler_pipeline_database_digest(database, after) &&
             memcmp(before, after, sizeof(before)) == 0;
        cbm_pipeline_free(pipeline);
        cbm_pipeline_incremental_test_reset_faults();
        compiler_pipeline_fixture_free(&fixture);
        ASSERT_TRUE(ok);
    }
    PASS();
}

TEST(compiler_pipeline_go_chunk_frozen_late_mutation_rejects_candidate) {
    for (unsigned compact = 0; compact < 2; compact++) {
        CompilerPipelineFixture fixture;
        bool ok = compiler_go_fixture(&fixture, false) && compiler_go_chunk_profile(compact);
        char database[4096];
        const cbm_pipeline_frozen_file_t files[] = {
            {"leaf/leaf.go", CBM_LANG_GO}, {"leaf/leaf_test.go", CBM_LANG_GO},
            {"mid/mid.go", CBM_LANG_GO}, {"app/app.go", CBM_LANG_GO},
            {"solo/solo.go", CBM_LANG_GO}};
        cbm_git_context_t git = {
            .is_git = true, .is_detached = true, .root_exists = true,
            .input_path = fixture.root, .worktree_root = fixture.root,
            .git_dir = "", .git_common_dir = "", .canonical_root = fixture.root,
            .branch = "frozen", .branch_slug = "frozen",
            .head_sha = "abcdef0123456789abcdef0123456789abcdef01",
            .base_sha = "1234567890abcdef1234567890abcdef12345678"};
        for (unsigned changed = 0; ok && changed < 2; changed++) {
            snprintf(database, sizeof(database), "%s/frozen-%u.db", fixture.base, changed);
            cbm_pipeline_frozen_inputs_t inputs = {
                .source_root = fixture.root, .candidate_db_path = database,
                .project = "compiler-frozen", .config_state = CBM_USERCONFIG_SOURCE_ABSENT,
                .pinned_git = &git, .files = files, .file_count = 5};
            cbm_pipeline_frozen_t *owner = NULL;
            ok = cbm_pipeline_frozen_create(&inputs, &owner) == CBM_PIPELINE_FROZEN_OK;
            if (ok && changed)
                ok = cbm_pipeline_frozen_set_publish_hooks_for_tests(
                    owner, compiler_pipeline_corrupt_chunk_before_publish, NULL,
                    &fixture) == CBM_PIPELINE_FROZEN_OK;
            cbm_pipeline_frozen_status_t status =
                ok ? cbm_pipeline_frozen_build(owner) : CBM_PIPELINE_FROZEN_INVALID;
            if (changed) {
                cbm_path_info_t info;
                ok = ok && status == CBM_PIPELINE_FROZEN_INPUT_CHANGED &&
                     cbm_path_info_utf8(database, &info) == CBM_PATH_INFO_ABSENT;
            } else {
                CompilerPipelineSnapshot snapshot = {0};
                ok = ok && status == CBM_PIPELINE_FROZEN_OK &&
                     compiler_pipeline_read(database, "compiler-frozen", &snapshot) &&
                     snapshot.compiler_edges == 1 &&
                     compiler_pipeline_language(&snapshot, "go", "complete", 5, 1);
                compiler_pipeline_snapshot_free(&snapshot);
            }
            cbm_pipeline_frozen_free(owner);
        }
        compiler_pipeline_fixture_free(&fixture);
        ASSERT_TRUE(ok);
    }
    PASS();
}

int cbm_test_compiler_pipeline_real_probe(int argc, char **argv) {
    bool index_only = argc == 5 && strcmp(argv[4], "--index-only") == 0;
    if (argc != 4 && !index_only)
        return 71;
    const char *go = getenv("CBM_GO_FACTS_HELPER"), *ts = getenv("CBM_TS_FACTS_HELPER");
    bool go_enabled = go && go[0], ts_enabled = ts && ts[0];
    cbm_pipeline_t *pipeline = cbm_pipeline_new(argv[2], argv[3], CBM_MODE_FULL);
    bool ok = pipeline && cbm_pipeline_run(pipeline) == 0;
    /* Large-repository acceptance reads persisted evidence without copying every edge to JSON. */
    if (index_only) {
        cbm_pipeline_free(pipeline);
        return ok ? 0 : 73;
    }
    CompilerPipelineSnapshot snapshot = {0};
    ok = ok && compiler_pipeline_read(argv[3], cbm_pipeline_project_name(pipeline), &snapshot);
    if (snapshot.report)
        puts(snapshot.report);
    ok = ok && snapshot.coverage_complete && snapshot.counts_complete && snapshot.summaries > 0;
    if (go_enabled || ts_enabled)
        ok = ok && snapshot.compiler_rows == 1 && snapshot.compiler_edges > 0 &&
             compiler_pipeline_language(&snapshot, "go", go_enabled ? "complete" : "disabled",
                                        -1, -1) &&
             compiler_pipeline_language(&snapshot, "typescript",
                                        ts_enabled ? "complete" : "disabled", -1, -1);
    else
        ok = ok && snapshot.compiler_rows == 0 && snapshot.compiler_edges == 0;
    compiler_pipeline_snapshot_free(&snapshot);
    cbm_pipeline_free(pipeline);
    return ok ? 0 : 73;
}

static bool compiler_pipeline_ts_chunk_fixture(CompilerPipelineFixture *fixture, bool mixed,
                                                bool large) {
    bool ok = mixed ? compiler_go_fixture(fixture, large) &&
                      compiler_go_chunk_profile(false)
                    : compiler_pipeline_fixture(fixture);
    if (mixed) {
        ok = th_write_file(TH_PATH(fixture->root, "a.ts"), compiler_pipeline_source) == 0 && ok;
        ok = th_write_file(TH_PATH(fixture->root, "b.js"), "export const value = 1;\n") == 0 && ok;
        ok = th_write_file(TH_PATH(fixture->root, "c.tsx"), "const View = () => <div/>;\n") == 0 &&
             ok;
        ok = ok && compiler_pipeline_git(fixture->root, "add", "--", "a.ts", "b.js", "c.tsx");
    }
    return ok && cbm_setenv("CBM_NODE_COMMAND", fixture->self, 1) == 0 &&
           cbm_setenv("CBM_TS_FACTS_HELPER", "__cbm_compiler_runner_helper", 1) == 0 &&
           cbm_setenv("CBM_TS_FACTS_PROFILE", "file_index_v1", 1) == 0 &&
           cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "file_index", 1) == 0;
}

static bool compiler_pipeline_ts_chunk_directory(const CompilerPipelineFixture *fixture,
                                                   char directory[4096]) {
    FILE *file = cbm_fopen(TH_PATH(fixture->root, "ts-chunk-directory.txt"), "rb");
    size_t bytes = file ? fread(directory, 1, 4095, file) : 0;
    bool valid = file && bytes && feof(file) && !ferror(file);
    if (file)
        fclose(file);
    directory[bytes] = '\0';
    return valid;
}

#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
typedef struct {
    size_t saved_budget;
    size_t charged;
    int resolve_starts;
    int lane_dispatches;
} CompilerResolveProbe;

static CBM_TLS CompilerResolveProbe *compiler_resolve_probe;

static void compiler_resolve_spawned(int count, int helpers, void *arg) {
    CompilerResolveProbe *probe = arg;
    (void)helpers;
    if (count == 2)
        probe->lane_dispatches++;
}

static void compiler_resolve_probe_stop(const CompilerResolveProbe *probe) {
    cbm_parallel_test_set_spawn_observer(NULL, NULL);
    cbm_mem_set_charged_for_tests(0);
    cbm_mem_set_budget_for_tests(probe->saved_budget);
}

static void compiler_resolve_log(const char *line) {
    CompilerResolveProbe *probe = compiler_resolve_probe;
    if (!probe)
        return;
    if (strstr(line, "msg=parallel.resolve.start ")) {
        probe->resolve_starts++;
        /* Extraction and helper admission have already finished. */
        cbm_mem_set_budget_for_tests((size_t)1 << 30);
        cbm_mem_set_charged_for_tests(probe->charged);
        cbm_parallel_test_set_spawn_observer(compiler_resolve_spawned, probe);
    } else if (strstr(line, "msg=parallel.resolve.done ")) {
        compiler_resolve_probe_stop(probe);
    }
}

static bool compiler_pipeline_run_serial_lanes(const CompilerPipelineFixture *fixture,
                                               const char *name, CompilerPipelineSnapshot *snapshot,
                                               bool low_headroom) {
    /* With four workers, a charge of 768 MiB + 1 leaves less than one share. */
    CompilerResolveProbe probe = {.saved_budget = cbm_mem_budget(),
                                  .charged = low_headroom ? (size_t)3 * (1U << 28) + 1 : 1};
    CBMLogLevel saved_level = cbm_log_get_level();
    CBMLogFormat saved_format = cbm_log_get_format();
    compiler_resolve_probe = &probe;
    cbm_log_set_level(CBM_LOG_INFO);
    cbm_log_set_format(CBM_LOG_FORMAT_TEXT);
    cbm_log_set_sink(compiler_resolve_log);
    bool ok = compiler_pipeline_run(fixture, name, snapshot);
    cbm_log_set_sink(NULL);
    cbm_log_set_format(saved_format);
    cbm_log_set_level(saved_level);
    compiler_resolve_probe = NULL;
    compiler_resolve_probe_stop(&probe);
    return ok && probe.resolve_starts == 1 && probe.lane_dispatches == 0;
}
#endif

TEST(compiler_pipeline_ts_file_index_matches_modes_with_and_without_go_chunks) {
    for (unsigned mixed = 0; mixed < 2; mixed++) {
        CompilerPipelineFixture fixture;
        bool ok = compiler_pipeline_ts_chunk_fixture(&fixture, mixed != 0, true);
        char *canonical = NULL;
        int modes = 3;
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
        if (mixed)
            modes++;
#endif
        const char *names[] = {"ts-chunk", "ts-chunk-par", "ts-chunk-spill", "ts-chunk-low"};
        for (int mode = 0; ok && mode < modes; mode++) {
            CompilerPipelineSnapshot snapshot = {0};
            ok = compiler_pipeline_mode(mode);
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
            if (mixed && mode >= 2) {
                ok = ok && compiler_pipeline_run_serial_lanes(&fixture, names[mode], &snapshot,
                                                              mode == 3);
            } else
#endif
            {
                ok = ok && compiler_pipeline_run(&fixture, names[mode], &snapshot);
            }
            ok = ok && snapshot.coverage_complete && snapshot.counts_complete &&
                 snapshot.compiler_edges == (mixed ? 2 : 1) &&
                 compiler_pipeline_language(&snapshot, "typescript", "complete", 3, 1) &&
                 compiler_pipeline_language(&snapshot, "go", mixed ? "complete" : "disabled",
                                              mixed ? 25 : 0, mixed ? 1 : 0) &&
                 strstr(snapshot.compiler, "\"profile\":\"file_index_v1\"");
            if (ok && mode == 0)
                canonical = strdup(snapshot.canonical);
            else if (ok)
                ok = canonical && strcmp(canonical, snapshot.canonical) == 0;
            if (!ok)
                fprintf(stderr, "TS file index mixed=%u mode=%d status=%s\n", mixed, mode,
                        snapshot.compiler ? snapshot.compiler : "(missing)");
            compiler_pipeline_snapshot_free(&snapshot);
        }
        CompilerPipelineSnapshot repeat = {0};
        ok = ok && compiler_pipeline_mode(0) &&
             compiler_pipeline_run(&fixture, "ts-chunk", &repeat) &&
             repeat.route == CBM_INCREMENTAL_ROUTE_NOOP && canonical &&
             strcmp(canonical, repeat.canonical) == 0;
        compiler_pipeline_snapshot_free(&repeat);
        free(canonical);
        compiler_pipeline_fixture_free(&fixture);
        ASSERT_TRUE(ok);
    }
    PASS();
}

static void compiler_pipeline_change_proof_dependency(cbm_gbuf_t *graph, void *path) {
    (void)graph;
    cbm_pipeline_set_id_sync_hook_for_tests(NULL, NULL);
    (void)th_write_file(path, "declare const dependency: boolean;\n");
}

TEST(compiler_pipeline_ts_proof_index_noops_only_with_equal_evidence) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_ts_chunk_fixture(&fixture, false, false) &&
              compiler_pipeline_mode(0) &&
              cbm_setenv("CBM_TS_FACTS_PROFILE", "proof_index_v1", 1) == 0;
    const char *modes[] = {"proof_index", "proof_index", "proof_index_evidence",
                          "proof_index_dependency_changed", "proof_index_dependency_changed",
                          "proof_index_evidence"};
    const int helper_counts[] = {1, 2, 3, 4, 5, 7};
    char dependency[4096];
    snprintf(dependency, sizeof(dependency), "%s/proof-dependency.d.ts", fixture.base);
    ok = ok && cbm_setenv("CBM_TYPESCRIPT_PATH", fixture.base, 1) == 0 &&
         th_write_file(dependency, "declare const dependency: number;\n") == 0;
    char database[4096];
    snprintf(database, sizeof(database), "%s/proof-no-cache.db", fixture.base);
    unsigned char prior[32], digest[32];
    char *previous = NULL;
    for (size_t run = 0; ok && run < sizeof(modes) / sizeof(*modes); run++) {
        CompilerPipelineSnapshot snapshot = {0};
        if (run == 5) {
            /* Change an external input after preflight, before full binding. */
            ok = compiler_pipeline_mode(1);
            cbm_pipeline_set_id_sync_hook_for_tests(compiler_pipeline_change_proof_dependency,
                                                     dependency);
        }
        ok = ok &&
             (run != 3 || th_write_file(dependency, "declare const dependency: string;\n") == 0) &&
             cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", modes[run], 1) == 0 &&
             compiler_pipeline_run(&fixture, "proof-no-cache", &snapshot) &&
             compiler_pipeline_language(&snapshot, "typescript", "partial", 3, 1) &&
             snapshot.compiler_edges == 1 && snapshot.target_compiler_edges == 1 &&
             strstr(snapshot.compiler, "\"profile\":\"proof_index_v1\"") &&
             strstr(snapshot.compiler, "\"complete\":false") &&
             strstr(snapshot.compiler, "\"evidence\":") &&
             compiler_pipeline_database_digest(database, digest);
        cbm_pipeline_set_id_sync_hook_for_tests(NULL, NULL);
        int helper_runs = compiler_pipeline_marker_count(&fixture);
        ok = ok && helper_runs == helper_counts[run];
        if (ok && run > 0) {
            bool noop = run == 1 || run == 4;
            ok = snapshot.route == (noop ? CBM_INCREMENTAL_ROUTE_NOOP
                                         : CBM_INCREMENTAL_ROUTE_FORCED_FULL) &&
                 (memcmp(prior, digest, sizeof(prior)) == 0) == noop &&
                 (!noop || strcmp(previous, snapshot.canonical) == 0);
        }
        if (ok) {
            memcpy(prior, digest, sizeof(prior));
            free(previous);
            previous = snapshot.canonical;
            snapshot.canonical = NULL;
        }
        if (!ok)
            fprintf(stderr, "proof index run=%zu route=%d helper_runs=%d status=%s\n",
                    run, snapshot.route, helper_runs,
                    snapshot.compiler ? snapshot.compiler : "(missing)");
        compiler_pipeline_snapshot_free(&snapshot);
    }
    free(previous);
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_ts_proof_index_keeps_evidence_on_deferred_timeout) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_ts_chunk_fixture(&fixture, false, false) &&
              compiler_pipeline_mode(0) &&
              cbm_setenv("CBM_TS_FACTS_PROFILE", "proof_index_v1", 1) == 0 &&
              cbm_setenv("CBM_TYPESCRIPT_PATH", fixture.base, 1) == 0;
    const char *modes[] = {"proof_index",       "proof_index_timed", "proof_index_timed_full",
                          "proof_index_timed", "proof_index",       "proof_index_short"};
    const int helper_counts[] = {1, 2, 3, 4, 5, 6};
    const int sites[] = {1, 1, 1, 0, 1, 0};
    char dependency[4096], database[4096];
    snprintf(dependency, sizeof(dependency), "%s/proof-dependency.d.ts", fixture.base);
    snprintf(database, sizeof(database), "%s/proof-time-limit.db", fixture.base);
    ok = ok && th_write_file(dependency, "declare const dependency: number;\n") == 0;
    unsigned char full[32], digest[32];
    for (size_t i = 0; ok && i < sizeof(modes) / sizeof(*modes); i++) {
        CompilerPipelineSnapshot snapshot = {0};
        ok = (i != 3 || th_write_file(dependency, "declare const dependency: string;\n") == 0) &&
             cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", modes[i], 1) == 0 &&
             compiler_pipeline_run(&fixture, "proof-time-limit", &snapshot) &&
             compiler_pipeline_language(&snapshot, "typescript", "partial", 3, sites[i]) &&
             snapshot.target_compiler_edges == sites[i] &&
             compiler_pipeline_marker_count(&fixture) == helper_counts[i] &&
             compiler_pipeline_database_digest(database, i ? digest : full);
        if (ok && i)
            ok = snapshot.route ==
                     (i <= 2 ? CBM_INCREMENTAL_ROUTE_NOOP : CBM_INCREMENTAL_ROUTE_FORCED_FULL) &&
                 (memcmp(full, digest, sizeof(full)) == 0) == (i <= 2);
        if (!ok)
            fprintf(stderr, "proof timeout run=%zu route=%d helper_runs=%d status=%s\n", i,
                    snapshot.route, compiler_pipeline_marker_count(&fixture),
                    snapshot.compiler ? snapshot.compiler : "(missing)");
        compiler_pipeline_snapshot_free(&snapshot);
    }
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_full_rebind_reuses_both_healthy_helpers) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_ts_chunk_fixture(&fixture, true, true) &&
              cbm_setenv("CBM_TS_FACTS_PROFILE", "proof_index_v1", 1) == 0;
    const char *modes[] = {"proof_index", "proof_index_evidence", "proof_index_timed",
                           "malformed"};
    const int helper_counts[] = {2, 4, 8, 12};
    for (int phase = 0; ok && phase < 4; phase++) {
        CompilerPipelineSnapshot snapshot = {0};
        ok = compiler_pipeline_mode(phase % 3) &&
             (phase != 2 || compiler_go_chunk_profile(true)) &&
             cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", modes[phase], 1) == 0 &&
             compiler_pipeline_run(&fixture, "mixed-proof", &snapshot) &&
             snapshot.compiler_edges == (phase < 2 ? 2 : 1) &&
             compiler_pipeline_language(&snapshot, "go", "complete", 25, 1) &&
             compiler_pipeline_language(&snapshot, "typescript",
                                        phase == 3 ? "degraded" : "partial", 3,
                                        phase < 2 ? 1 : 0) &&
             compiler_pipeline_marker_count(&fixture) == helper_counts[phase] &&
             (phase == 0 || snapshot.route == CBM_INCREMENTAL_ROUTE_FORCED_FULL);
        if (!ok)
            fprintf(stderr, "mixed proof phase=%d route=%d helper_runs=%d status=%s\n",
                    phase, snapshot.route, compiler_pipeline_marker_count(&fixture),
                    snapshot.compiler ? snapshot.compiler : "(missing)");
        compiler_pipeline_snapshot_free(&snapshot);
    }
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_pipeline_go_ts_chunk_rebind_shares_both_storage_owners) {
    CompilerPipelineFixture fixture;
    bool ok = compiler_pipeline_ts_chunk_fixture(&fixture, true, false);
    const char *paths[] = {"a.ts", "solo/solo.go", "c.tsx", "leaf/leaf.go",
                           "b.js", "leaf/leaf_test.go", "mid/mid.go", "app/app.go"};
    const CBMLanguage languages[] = {
        CBM_LANG_TYPESCRIPT, CBM_LANG_GO, CBM_LANG_TSX, CBM_LANG_GO,
        CBM_LANG_JAVASCRIPT, CBM_LANG_GO, CBM_LANG_GO, CBM_LANG_GO};
    cbm_file_info_t files[8] = {0};
    char absolute[8][4096];
    for (size_t i = 0; i < 8; i++) {
        snprintf(absolute[i], sizeof(absolute[i]), "%s/%s", fixture.root, paths[i]);
        files[i] = (cbm_file_info_t){
            .path = absolute[i], .rel_path = (char *)paths[i], .language = languages[i]};
    }
    cbm_gbuf_t *graph = ok ? cbm_gbuf_new("fixture", fixture.root) : NULL;
    char error[256] = {0}, go_directory[4096] = {0}, ts_directory[4096] = {0};
    CBMCompilerRun *original = graph ? cbm_compiler_runner_prepare(
        fixture.root, files, 8, graph, NULL, error, sizeof(error)) : NULL;
    int *order = NULL;
    ok = ok && original && !error[0] &&
         cbm_compiler_runner_language_has_chunk_index(original, CBM_LANG_GO) &&
         cbm_compiler_runner_language_has_chunk_index(original, CBM_LANG_TYPESCRIPT) &&
         compiler_pipeline_chunk_directory(&fixture, go_directory) &&
         compiler_pipeline_ts_chunk_directory(&fixture, ts_directory) &&
         strcmp(go_directory, ts_directory) != 0 &&
         cbm_compiler_runner_order_files(original, files, 8, &order) && order;
    for (int i = 0; ok && i < 8; i++)
        ok = (i < 5) == (files[order[i]].language == CBM_LANG_GO);
    cbm_free(CBM_MEM_CLASS_RESOLVE, order);
    CBMCompilerRun *bound = ok ? cbm_compiler_runner_rebind(
        original, fixture.root, files, 8, graph, NULL, error, sizeof(error)) : NULL;
    cbm_compiler_runner_free(original);
    cbm_gbuf_free(graph);
    static const char go_source[] =
        "package solo\nfunc Target() {}\nfunc Caller() { Target(); }\n";
    const char *sources[] = {go_source, compiler_pipeline_source};
    const char *selected[] = {"solo/solo.go", "a.ts"};
    const CBMLanguage selected_languages[] = {CBM_LANG_GO, CBM_LANG_TYPESCRIPT};
    for (size_t i = 0; ok && i < 2; i++) {
        char hash[65];
        cbm_sha256_hex(sources[i], strlen(sources[i]), hash);
        const CBMCompilerFacts *view = NULL;
        ok = bound && !error[0] &&
             cbm_compiler_runner_acquire_file(bound, selected_languages[i], selected[i], hash,
                                               &view) && view &&
             cbm_compiler_facts_count(view) == 1;
        cbm_compiler_runner_release_file(bound, selected_languages[i]);
    }
    ok = cbm_compiler_runner_finish_files(bound) && ok;
    cbm_compiler_runner_free(bound);
    const char *directories[] = {go_directory, ts_directory};
    for (size_t i = 0; i < 2; i++) {
        cbm_dir_t *remaining = directories[i][0] ? cbm_opendir(directories[i]) : NULL;
        ok = !remaining && ok;
        if (remaining)
            cbm_closedir(remaining);
    }
    compiler_pipeline_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static void compiler_pipeline_corrupt_ts_chunk_before_publish(cbm_pipeline_t *pipeline,
                                                               const char *stage,
                                                               void *userdata) {
    (void)pipeline;
    (void)stage;
    CompilerPipelineFixture *fixture = userdata;
    char directory[4096];
    if (compiler_pipeline_ts_chunk_directory(fixture, directory))
        (void)th_append_file(TH_PATH(directory, "facts.jsonl"), "changed");
}

TEST(compiler_pipeline_ts_file_index_late_mutation_preserves_database) {
    for (unsigned mixed = 0; mixed < 2; mixed++) {
        CompilerPipelineFixture fixture;
        bool ok = compiler_pipeline_ts_chunk_fixture(&fixture, mixed != 0, true) &&
                  compiler_pipeline_mode(0);
        CompilerPipelineSnapshot baseline = {0};
        ok = ok && compiler_pipeline_run(&fixture, "ts-chunk-seal", &baseline);
        compiler_pipeline_snapshot_free(&baseline);
        char database[4096];
        snprintf(database, sizeof(database), "%s/ts-chunk-seal.db", fixture.base);
        for (int mode = 0; ok && mode < 3; mode++) {
            unsigned char before[32], after[32];
            char source[256];
            snprintf(source, sizeof(source), "%s// seal %d\n", compiler_pipeline_source, mode);
            ok = compiler_pipeline_mode(mode) &&
                 th_write_file(TH_PATH(fixture.root, "a.ts"), source) == 0 &&
                 compiler_pipeline_database_digest(database, before);
            cbm_pipeline_t *pipeline = ok
                ? cbm_pipeline_new(fixture.root, database, CBM_MODE_FULL) : NULL;
            if (pipeline)
                cbm_pipeline_set_before_publish_hook_for_tests(
                    pipeline, compiler_pipeline_corrupt_ts_chunk_before_publish, &fixture);
            int rc = pipeline ? cbm_pipeline_run(pipeline) : -1;
            ok = ok && rc == CBM_PIPELINE_ABORT_PRESERVE_DB &&
                 compiler_pipeline_database_digest(database, after) &&
                 memcmp(before, after, sizeof(before)) == 0;
            if (!ok)
                fprintf(stderr, "TS file index late seal mixed=%u mode=%d rc=%d\n",
                        mixed, mode, rc);
            cbm_pipeline_free(pipeline);
            cbm_pipeline_incremental_test_reset_faults();
        }
        compiler_pipeline_fixture_free(&fixture);
        ASSERT_TRUE(ok);
    }
    PASS();
}

SUITE(compiler_pipeline) {
    RUN_TEST(compiler_pipeline_seq_parallel_and_spill_persist_same_evidence);
    RUN_TEST(compiler_pipeline_python_import_confidence_matches_modes);
    RUN_TEST(compiler_pipeline_unchanged_context_noops_and_helper_toggles_rebuild);
    RUN_TEST(compiler_pipeline_changed_dependency_key_rebuilds_unchanged_sources);
    RUN_TEST(compiler_pipeline_exact_partial_noops_and_evidence_changes_force_full);
    RUN_TEST(compiler_pipeline_malformed_helper_downgrades_and_retains_native_call);
    RUN_TEST(compiler_pipeline_go_physical_identity_matches_modes_and_forces_full);
    RUN_TEST(compiler_pipeline_go_native_owners_match_modes_and_lifecycle);
    RUN_TEST(compiler_pipeline_js_go_identity_matches_modes_and_lifecycle);
    RUN_TEST(compiler_pipeline_js_local_const_preserves_physical_identity);
    RUN_TEST(compiler_pipeline_js_onclick_self_preserves_physical_identity);
    RUN_TEST(compiler_pipeline_go_external_services_preserve_architecture_without_false_calls);
    RUN_TEST(compiler_pipeline_go_recomputes_package_reverse_closure_and_reuses_preflight);
    RUN_TEST(compiler_pipeline_go_membership_and_build_context_changes_force_full);
    RUN_TEST(compiler_pipeline_go_partial_index_preserves_native_and_forces_full);
    RUN_TEST(compiler_pipeline_go_chunk_index_matches_modes_and_reuses_preflight);
    RUN_TEST(compiler_pipeline_go_chunk_profile_rejects_legacy_helper_output);
    RUN_TEST(compiler_pipeline_go_helper_deadline_keeps_native_fallback);
    RUN_TEST(compiler_pipeline_go_chunk_rebind_retains_transport_until_last_owner);
    RUN_TEST(compiler_pipeline_go_chunk_reused_pipeline_keeps_current_owner);
    RUN_TEST(compiler_pipeline_go_chunk_late_mutation_preserves_database);
    RUN_TEST(compiler_pipeline_go_chunk_noop_late_mutation_preserves_database);
    RUN_TEST(compiler_pipeline_go_chunk_frozen_late_mutation_rejects_candidate);
    RUN_TEST(compiler_pipeline_ts_file_index_matches_modes_with_and_without_go_chunks);
    RUN_TEST(compiler_pipeline_ts_proof_index_noops_only_with_equal_evidence);
    RUN_TEST(compiler_pipeline_ts_proof_index_keeps_evidence_on_deferred_timeout);
    RUN_TEST(compiler_pipeline_full_rebind_reuses_both_healthy_helpers);
    RUN_TEST(compiler_pipeline_go_ts_chunk_rebind_shares_both_storage_owners);
    RUN_TEST(compiler_pipeline_ts_file_index_late_mutation_preserves_database);
}
