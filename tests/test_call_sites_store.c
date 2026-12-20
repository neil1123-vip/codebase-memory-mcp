#include "test_framework.h"
#include "test_helpers.h"
#include "foundation/mem_core.h"
#include "pipeline/compiler_facts.h"
#include "store/call_sites.h"

#include <sqlite3.h>
#include <stdint.h>

typedef struct {
    char root[4096];
    char path[4096];
    cbm_store_t *baseline;
    cbm_store_t *target;
} call_site_fixture_t;

static bool call_site_fixture(call_site_fixture_t *fixture) {
    memset(fixture, 0, sizeof(*fixture));
    if (!cbm_mkdir_p(".tmp-resolution-tests", 0755)) {
        return false;
    }
    char pattern[] = ".tmp-resolution-tests/call-sites-XXXXXX";
    if (!cbm_mkdtemp(pattern) ||
        !cbm_canonical_path(pattern, fixture->root, sizeof(fixture->root))) {
        return false;
    }
    cbm_normalize_path_sep(fixture->root);
    snprintf(fixture->path, sizeof(fixture->path), "%s/baseline.db", fixture->root);
    fixture->baseline = cbm_store_open_path(fixture->path);
    fixture->target = cbm_store_open_memory();
    return fixture->baseline && fixture->target &&
           cbm_store_upsert_project(fixture->baseline, "sites", fixture->root) == CBM_STORE_OK &&
           cbm_store_upsert_project(fixture->target, "sites", fixture->root) == CBM_STORE_OK;
}

static void call_site_fixture_free(call_site_fixture_t *fixture) {
    cbm_store_close(fixture->baseline);
    cbm_store_close(fixture->target);
    if (fixture->root[0]) {
        th_rmtree(fixture->root);
    }
}

static int call_site_scalar(cbm_store_t *store, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &stmt, NULL) != SQLITE_OK) {
        return -1;
    }
    int result = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
    sqlite3_finalize(stmt);
    return result;
}

static cbm_call_site_t call_site(const char *leaf) {
    return (cbm_call_site_t){
        .start_byte = 11,
        .end_byte = 17,
        .origin = 2,
        .leaf = leaf,
        .caller_qn = "sites.module.Caller",
        .category = "internal",
        .target_qn = "sites.module.Target",
        .reason = "resolved",
        .strategy = "test",
    };
}

static int call_site_put(cbm_call_site_spool_t *spool, const char *path, const char *hash,
                         const char *leaf) {
    cbm_call_site_file_t file = {
        .rel_path = path,
        .source_hash = hash,
        .counts_complete = true,
    };
    cbm_call_site_t site = call_site(leaf);
    return cbm_call_site_spool_put_file(spool, &file, &site, 1);
}

TEST(call_sites_store_wide_copy_and_file_replace) {
    cbm_store_t *store = cbm_store_open_memory();
    cbm_call_site_spool_t *spool = cbm_call_site_spool_new();
    ASSERT_NOT_NULL(store);
    ASSERT_NOT_NULL(spool);
    enum { site_count = 700 };
    cbm_call_site_t *sites = calloc(site_count, sizeof(*sites));
    ASSERT_NOT_NULL(sites);
    char leaf[] = "preserved_leaf";
    char source_hash[] = "raw-source";
    cbm_call_site_file_t file = {
        .rel_path = "wide.ts",
        .source_hash = source_hash,
        .counts_complete = true,
    };
    for (int i = 0; i < site_count; i++) {
        sites[i] = call_site(leaf);
        sites[i].start_byte = (uint32_t)i * 9;
        sites[i].end_byte = sites[i].start_byte + 8;
        sites[i].is_reference = (i % 2) != 0;
        sites[i].category = sites[i].is_reference ? "reference" : "internal";
    }
    ASSERT_EQ(cbm_call_site_spool_put_file(spool, &file, sites, site_count), CBM_STORE_OK);
    leaf[0] = 'X';
    source_hash[0] = 'X';
    free(sites);
    cbm_call_site_file_t empty = {
        .rel_path = "empty.ts",
        .source_hash = "raw-empty",
        .counts_complete = true,
    };
    ASSERT_EQ(cbm_call_site_spool_put_file(spool, &empty, NULL, 0), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(store, "sites", spool, NULL), CBM_STORE_OK);
    ASSERT_NULL(cbm_call_sites_last_error());
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites"), site_count);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_site_files"), 2);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites WHERE "
                                      "leaf='preserved_leaf' AND caller_qn='sites.module.Caller' "
                                      "AND target_qn='sites.module.Target' AND origin=2 "
                                      "AND reason='resolved' AND strategy='test'"),
              site_count);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_site_files "
                                      "WHERE source_hash='raw-source' AND counts_complete=1"),
              1);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites WHERE is_reference=1"), 350);
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(cbm_store_get_db(store),
                                 "SELECT site_index,start_byte,end_byte FROM call_sites "
                                 "WHERE rel_path='wide.ts' ORDER BY site_index",
                                 -1, &stmt, NULL),
              SQLITE_OK);
    for (int i = 0; i < site_count; i++) {
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
        ASSERT_EQ(sqlite3_column_int(stmt, 0), i);
        ASSERT_EQ(sqlite3_column_int(stmt, 1), i * 9);
        ASSERT_EQ(sqlite3_column_int(stmt, 2), i * 9 + 8);
    }
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    sqlite3_finalize(stmt);
    ASSERT_EQ(call_site_put(spool, "wide.ts", "new-raw", "new_leaf"), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(store, "sites", spool, NULL), CBM_STORE_OK);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites"), 1);
    ASSERT_EQ(call_site_scalar(store, "SELECT site_index FROM call_sites"), 0);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites WHERE leaf='new_leaf'"), 1);
    cbm_call_site_spool_free(spool);
    cbm_store_close(store);
    PASS();
}

TEST(call_sites_store_failure_preserves_rows_and_outer_transaction) {
    cbm_store_t *store = cbm_store_open_memory();
    cbm_call_site_spool_t *spool = cbm_call_site_spool_new();
    ASSERT_NOT_NULL(store);
    ASSERT_NOT_NULL(spool);
    ASSERT_EQ(call_site_put(spool, "a.ts", "old", "old_leaf"), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(store, "sites", spool, NULL), CBM_STORE_OK);
    sqlite3 *db = cbm_store_get_db(store);
    ASSERT_EQ(
        sqlite3_exec(db,
                     "CREATE TRIGGER reject_site BEFORE INSERT ON call_sites "
                     "WHEN NEW.leaf='fail' BEGIN SELECT RAISE(ABORT,'forced site failure'); END",
                     NULL, NULL, NULL),
        SQLITE_OK);
    ASSERT_EQ(cbm_store_begin(store), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_project(store, "outer-marker", "/tmp"), CBM_STORE_OK);
    ASSERT_EQ(call_site_put(spool, "a.ts", "new", "fail"), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(store, "sites", spool, NULL), CBM_STORE_ERR);
    ASSERT_NOT_NULL(cbm_call_sites_last_error());
    ASSERT_NOT_NULL(strstr(cbm_call_sites_last_error(), "forced site failure"));
    ASSERT_EQ(sqlite3_get_autocommit(db), 0);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM projects WHERE name='outer-marker'"),
              1);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites WHERE leaf='old_leaf'"), 1);
    ASSERT_EQ(
        call_site_scalar(store, "SELECT count(*) FROM call_site_files WHERE source_hash='old'"), 1);
    ASSERT_EQ(cbm_store_rollback(store), CBM_STORE_OK);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM projects WHERE name='outer-marker'"),
              0);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites WHERE leaf='old_leaf'"), 1);
    ASSERT_EQ(call_site_put(spool, "a.ts", "valid", "valid"), CBM_STORE_OK);
    cbm_call_site_t unlocated = call_site("bad");
    unlocated.end_byte = unlocated.start_byte;
    cbm_call_site_file_t metadata = {
        .rel_path = "a.ts",
        .source_hash = "bad",
        .counts_complete = true,
    };
    ASSERT_EQ(cbm_call_site_spool_put_file(spool, &metadata, &unlocated, 1), CBM_STORE_ERR);
    ASSERT_EQ(cbm_store_call_sites_publish(store, "sites", spool, NULL), CBM_STORE_OK);
    ASSERT_NULL(cbm_call_sites_last_error());
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites WHERE leaf='valid'"), 1);
    cbm_call_site_spool_free(spool);
    cbm_store_close(store);
    PASS();
}

TEST(call_sites_store_incremental_inherits_replaces_and_prunes) {
    call_site_fixture_t fixture;
    ASSERT_TRUE(call_site_fixture(&fixture));
    cbm_call_site_spool_t *baseline = cbm_call_site_spool_new();
    cbm_call_site_spool_t *fresh = cbm_call_site_spool_new();
    ASSERT_NOT_NULL(baseline);
    ASSERT_NOT_NULL(fresh);
    const char *paths[] = {"same.ts", "changed.ts", "deleted.ts", "empty.ts"};
    for (int i = 0; i < 4; i++) {
        ASSERT_EQ(
            cbm_store_upsert_file_hash(fixture.baseline, "sites", paths[i], "semantic-old", 1, 1),
            CBM_STORE_OK);
        ASSERT_EQ(call_site_put(baseline, paths[i], "raw-old", "old"), CBM_STORE_OK);
    }
    ASSERT_EQ(cbm_store_call_sites_publish(fixture.baseline, "sites", baseline, NULL),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(fixture.target, "sites", "same.ts", "semantic-old", 1, 1),
              CBM_STORE_OK);
    ASSERT_EQ(
        cbm_store_upsert_file_hash(fixture.target, "sites", "changed.ts", "semantic-new", 2, 1),
        CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(fixture.target, "sites", "empty.ts", "semantic-new", 2, 0),
              CBM_STORE_OK);
    ASSERT_EQ(call_site_put(fresh, "changed.ts", "raw-new", "fresh"), CBM_STORE_OK);
    cbm_call_site_file_t empty = {
        .rel_path = "empty.ts",
        .source_hash = "raw-empty",
        .counts_complete = true,
    };
    ASSERT_EQ(cbm_call_site_spool_put_file(fresh, &empty, NULL, 0), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(fixture.target, "sites", fresh, fixture.path),
              CBM_STORE_OK);
    ASSERT_EQ(call_site_scalar(fixture.target, "SELECT count(*) FROM call_site_files"), 3);
    ASSERT_EQ(call_site_scalar(fixture.target, "SELECT count(*) FROM call_sites"), 2);
    ASSERT_EQ(call_site_scalar(fixture.target,
                               "SELECT count(*) FROM call_site_files "
                               "WHERE rel_path='same.ts' AND source_hash='raw-old'"),
              1);
    ASSERT_EQ(call_site_scalar(fixture.target, "SELECT count(*) FROM call_sites "
                                               "WHERE rel_path='changed.ts' AND leaf='fresh'"),
              1);
    ASSERT_EQ(call_site_scalar(fixture.target, "SELECT count(*) FROM call_sites "
                                               "WHERE rel_path IN ('deleted.ts','empty.ts')"),
              0);
    cbm_call_site_spool_free(baseline);
    cbm_call_site_spool_free(fresh);
    call_site_fixture_free(&fixture);
    PASS();
}

TEST(call_sites_store_incremental_rejects_missing_fresh_and_legacy_baseline) {
    call_site_fixture_t fixture;
    ASSERT_TRUE(call_site_fixture(&fixture));
    cbm_call_site_spool_t *spool = cbm_call_site_spool_new();
    ASSERT_NOT_NULL(spool);
    ASSERT_EQ(call_site_put(spool, "a.ts", "raw-old", "old"), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(fixture.target, "sites", spool, NULL), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(fixture.target, "sites", NULL, fixture.path),
              CBM_STORE_NOT_FOUND);
    ASSERT_EQ(call_site_scalar(fixture.target, "SELECT count(*) FROM call_sites WHERE leaf='old'"),
              1);
    ASSERT_EQ(cbm_store_upsert_file_hash(fixture.baseline, "sites", "a.ts", "manifest-old", 1, 1),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(fixture.target, "sites", "a.ts", "manifest-new", 2, 1),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(fixture.baseline, "sites", spool, NULL), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(fixture.target, "sites", NULL, fixture.path),
              CBM_STORE_ERR);
    ASSERT_NOT_NULL(strstr(cbm_call_sites_last_error(), "changed file"));
    ASSERT_EQ(call_site_scalar(fixture.target, "SELECT count(*) FROM call_sites WHERE leaf='old'"),
              1);
    ASSERT_EQ(sqlite3_exec(cbm_store_get_db(fixture.baseline), "UPDATE call_sites SET site_index=3",
                           NULL, NULL, NULL),
              SQLITE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(fixture.target, "sites", "a.ts", "manifest-old", 1, 1),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(fixture.target, "sites", NULL, fixture.path),
              CBM_STORE_ERR);
    ASSERT_NOT_NULL(strstr(cbm_call_sites_last_error(), "site index"));
    ASSERT_EQ(call_site_scalar(fixture.target, "SELECT count(*) FROM call_sites WHERE leaf='old'"),
              1);
    cbm_call_site_spool_free(spool);
    call_site_fixture_free(&fixture);
    PASS();
}

TEST(call_sites_store_same_stage_pins_old_manifest_before_replacement) {
    call_site_fixture_t fixture;
    ASSERT_TRUE(call_site_fixture(&fixture));
    cbm_store_t *stage = fixture.baseline;
    cbm_call_site_spool_t *spool = cbm_call_site_spool_new();
    ASSERT_NOT_NULL(spool);
    ASSERT_EQ(call_site_put(spool, "a.ts", "raw-old", "old"), CBM_STORE_OK);
    ASSERT_EQ(call_site_put(spool, "b.ts", "raw-b", "retained"), CBM_STORE_OK);
    cbm_file_hash_t rows[] = {{"sites", "a.ts", "old-a", 1, 1}, {"sites", "b.ts", "same-b", 1, 1}};
    ASSERT_EQ(cbm_store_publish_manifest_and_call_sites(stage, "sites", spool, NULL, rows, 2),
              CBM_STORE_OK);
    cbm_call_site_spool_free(spool);

    rows[0].sha256 = "new-a";
    ASSERT_EQ(cbm_store_publish_manifest_and_call_sites(stage, "sites", NULL, fixture.path, rows, 2),
              CBM_STORE_ERR);
    ASSERT_NOT_NULL(strstr(cbm_call_sites_last_error(), "changed file"));
    ASSERT_EQ(call_site_scalar(stage, "SELECT count(*) FROM file_hashes WHERE sha256='old-a'"), 1);
    ASSERT_EQ(call_site_scalar(stage, "SELECT count(*) FROM call_sites WHERE leaf='old'"), 1);

    spool = cbm_call_site_spool_new();
    ASSERT_NOT_NULL(spool);
    ASSERT_EQ(call_site_put(spool, "a.ts", "raw-new", "fresh"), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_publish_manifest_and_call_sites(stage, "sites", spool, fixture.path, rows, 2),
              CBM_STORE_OK);
    ASSERT_EQ(call_site_scalar(stage, "SELECT count(*) FROM file_hashes WHERE sha256='new-a'"), 1);
    ASSERT_EQ(call_site_scalar(stage, "SELECT count(*) FROM call_sites WHERE leaf='fresh'"), 1);
    ASSERT_EQ(call_site_scalar(stage, "SELECT count(*) FROM call_sites WHERE leaf='retained'"), 1);
    ASSERT_EQ(call_site_scalar(stage, "SELECT count(*) FROM call_sites WHERE leaf='old'"), 0);
    cbm_call_site_spool_free(spool);
    call_site_fixture_free(&fixture);
    PASS();
}

TEST(call_sites_store_incomplete_and_project_isolation) {
    cbm_store_t *store = cbm_store_open_memory();
    cbm_call_site_spool_t *spool = cbm_call_site_spool_new();
    ASSERT_NOT_NULL(store);
    ASSERT_NOT_NULL(spool);
    cbm_call_site_file_t file = {
        .rel_path = "unlocated.ts",
        .counts_complete = true,
        .analysis_limited = true,
    };
    cbm_call_site_t site = call_site("unknown");
    site.start_byte = site.end_byte = 0;
    ASSERT_EQ(cbm_call_site_spool_put_file(spool, &file, &site, 1), CBM_STORE_ERR);
    file.counts_complete = false;
    ASSERT_EQ(cbm_call_site_spool_put_file(spool, &file, &site, 1), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(store, "sites", spool, NULL), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(store, "other", spool, NULL), CBM_STORE_OK);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_site_files "
                                      "WHERE source_hash='' AND counts_complete=0 "
                                      "AND analysis_limited=1"),
              2);
    ASSERT_EQ(cbm_store_call_sites_publish(store, "sites", NULL, NULL), CBM_STORE_OK);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites WHERE project='sites'"), 0);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_sites WHERE project='other'"), 1);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_site_files WHERE project='sites'"),
              0);
    ASSERT_EQ(call_site_scalar(store, "SELECT count(*) FROM call_site_files WHERE project='other'"),
              1);
    cbm_call_site_spool_free(spool);
    cbm_store_close(store);
    PASS();
}

TEST(call_sites_store_matches_unique_raw_span) {
    cbm_store_t *store = cbm_store_open_memory();
    cbm_call_site_spool_t *spool = cbm_call_site_spool_new();
    ASSERT_NOT_NULL(store);
    ASSERT_NOT_NULL(spool);
    const char *project = "sites";
    const char *path = "source.ts";
    const char *digest = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    ASSERT_EQ(cbm_store_upsert_project(store, project, "."), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_project(store, "other", "."), CBM_STORE_OK);
    cbm_node_t caller = {
        .project = project,
        .label = "Function",
        .name = "Caller",
        .qualified_name = "sites.module.Caller",
        .file_path = "other.ts",
    };
    ASSERT_GT(cbm_store_upsert_node(store, &caller), 0);
    caller.project = "other";
    caller.file_path = path;
    ASSERT_GT(cbm_store_upsert_node(store, &caller), 0);

    cbm_call_site_t match = {0};
    ASSERT_EQ(cbm_store_call_site_match(store, project, path, digest, 11, 17, "run", &match),
              CBM_STORE_ERR);
    ASSERT_NOT_NULL(cbm_call_sites_last_error());

    cbm_call_site_t sites[] = {call_site("run"), call_site("run"), call_site("run"),
                               call_site("other")};
    sites[0].origin = 0;
    sites[1].origin = 0;
    sites[1].is_reference = true;
    sites[3].origin = 0;
    cbm_call_site_file_t file = {.rel_path = path, .source_hash = digest, .counts_complete = true};
    ASSERT_EQ(cbm_call_site_spool_put_file(spool, &file, sites, 4), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(store, project, spool, NULL), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, path, digest, 1, 20), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_site_match(store, project, path, digest, 11, 17, "run", &match),
              CBM_STORE_NOT_FOUND);
    ASSERT_NULL(match.caller_qn);
    ASSERT_NULL(cbm_call_sites_last_error());

    caller.project = project;
    ASSERT_GT(cbm_store_upsert_node(store, &caller), 0);
    ASSERT_EQ(cbm_store_call_site_match(store, project, path, digest, 11, 16, "run", &match),
              CBM_STORE_NOT_FOUND);
    ASSERT_EQ(cbm_store_call_site_match(store, project, path, "wrong", 11, 17, "run", &match),
              CBM_STORE_NOT_FOUND);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, path, "changed", 2, 20), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_site_match(store, project, path, digest, 11, 17, "run", &match),
              CBM_STORE_NOT_FOUND);
    ASSERT_EQ(cbm_store_call_site_match(store, project, path, "changed", 11, 17, "run", &match),
              CBM_STORE_NOT_FOUND);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, path, digest, 1, 20), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_site_match(store, project, path, digest, 11, 17, "run", &match),
              CBM_STORE_OK);
    ASSERT_EQ(match.start_byte, 11);
    ASSERT_EQ(match.end_byte, 17);
    ASSERT_EQ(match.origin, 0);
    ASSERT_FALSE(match.is_reference);
    ASSERT_STR_EQ(match.leaf, "run");
    ASSERT_STR_EQ(match.caller_qn, "sites.module.Caller");
    ASSERT_STR_EQ(match.category, "internal");
    ASSERT_STR_EQ(match.target_qn, "sites.module.Target");
    ASSERT_STR_EQ(match.reason, "resolved");
    ASSERT_STR_EQ(match.strategy, "test");
    cbm_call_site_match_free(&match);
    ASSERT_NULL(match.caller_qn);

    sites[3] = sites[0];
    ASSERT_EQ(cbm_call_site_spool_put_file(spool, &file, sites, 4), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(store, project, spool, NULL), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_site_match(store, project, path, digest, 11, 17, "run", &match),
              CBM_STORE_NOT_FOUND);
    ASSERT_NULL(match.leaf);
    sites[3].caller_qn = "sites.missing.Caller";
    ASSERT_EQ(cbm_call_site_spool_put_file(spool, &file, sites, 4), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_sites_publish(store, project, spool, NULL), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_site_match(store, project, path, digest, 11, 17, "run", &match),
              CBM_STORE_NOT_FOUND);

    cbm_call_site_spool_free(spool);
    cbm_store_close(store);
    PASS();
}

TEST(call_sites_store_matches_unique_raw_target) {
    cbm_store_t *store = cbm_store_open_memory();
    ASSERT_NOT_NULL(store);
    const char *project = "sites";
    const char *path = "target.ts";
    const char *digest = "raw-digest";
    ASSERT_EQ(cbm_store_upsert_project(store, project, "."), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, path, digest, 1, 40), CBM_STORE_OK);
    static const char physical[] = "{\"source_sha256\":\"raw-digest\",\"name_source_origin\":0,"
                                   "\"name_start_byte\":1,\"name_end_byte\":7}";
    cbm_node_t node = {
        .project = project,
        .label = "Function",
        .name = "target",
        .qualified_name = "sites.target",
        .file_path = path,
        .properties_json = physical,
    };
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    char *qn = NULL;
    ASSERT_EQ(cbm_store_call_site_target_match(store, project, path, digest, "Function", 1, 7, &qn),
              CBM_STORE_OK);
    ASSERT_STR_EQ(qn, "sites.target");
    cbm_free(CBM_MEM_CLASS_STORE, qn);
    ASSERT_EQ(cbm_store_call_site_target_match(store, project, path, digest, "Class", 1, 7, &qn),
              CBM_STORE_NOT_FOUND);
    ASSERT_EQ(cbm_store_call_site_target_match(store, project, path, digest, "Function", 1, 6, &qn),
              CBM_STORE_NOT_FOUND);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, path, "new-digest", 1, 40), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_call_site_target_match(store, project, path, digest, "Function", 1, 7, &qn),
              CBM_STORE_NOT_FOUND);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, path, digest, 1, 40), CBM_STORE_OK);

    static const char *const incompatible[] = {
        "{\"source_sha256\":\"raw-digest\",\"name_source_origin\":1,"
        "\"name_start_byte\":1,\"name_end_byte\":7}",
        "{\"source_sha256\":\"raw-digest\",\"name_source_origin\":0,"
        "\"name_start_byte\":true,\"name_end_byte\":7}",
        "{\"source_sha256\":\"stale-digest\",\"name_source_origin\":0,"
        "\"name_start_byte\":1,\"name_end_byte\":7}",
        "{\"source_sha256\":\"raw-digest\",\"name_source_origin\":0,"
        "\"name_start_byte\":2,\"name_end_byte\":8}",
        "{}",
    };
    for (size_t i = 0; i < sizeof(incompatible) / sizeof(incompatible[0]); i++) {
        node.properties_json = incompatible[i];
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
        ASSERT_EQ(
            cbm_store_call_site_target_match(store, project, path, digest, "Function", 1, 7, &qn),
            CBM_STORE_NOT_FOUND);
        ASSERT_NULL(qn);
    }
    node.properties_json = physical;
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    node.qualified_name = "sites.ambiguous";
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    ASSERT_EQ(cbm_store_call_site_target_match(store, project, path, digest, "Function", 1, 7, &qn),
              CBM_STORE_NOT_FOUND);
    ASSERT_NULL(qn);
    cbm_store_close(store);
    PASS();
}

TEST(call_sites_store_matches_js_physical_target) {
    cbm_store_t *store = cbm_store_open_memory();
    ASSERT_NOT_NULL(store);
    const char *project = "sites";
    const char *path = "target.ts";
    const char *digest = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    ASSERT_EQ(cbm_store_upsert_project(store, project, "."), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, path, digest, 1, 40), CBM_STORE_OK);

    char raw[256], props[384];
    snprintf(raw, sizeof(raw), "\"source_sha256\":\"%s\",\"name_source_origin\":0,"
             "\"name_start_byte\":1,\"name_end_byte\":7", digest);
    snprintf(props, sizeof(props), "{%s,\"decl_ambiguous\":true}", raw);
    cbm_node_t node = {.project = project,
                       .label = "Function",
                       .name = "target",
                       .qualified_name = "sites.target",
                       .file_path = path,
                       .properties_json = props};
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);

    CBMArena arena;
    cbm_arena_init(&arena);
    const char *physical_qn = cbm_compiler_js_declaration_qn(
        &arena, node.qualified_name, path, node.label, digest, 1, 7, 0);
    ASSERT_NOT_NULL(physical_qn);
    char *qn = NULL;
    snprintf(props, sizeof(props), "{%s,\"js_physical_decl\":1,\"js_logical_qn\":\"sites.target\"}",
             raw);
    node.qualified_name = "sites.target.@js:invalid";
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    ASSERT_EQ(cbm_store_call_site_target_match(store, project, path, digest, node.label, 1, 7, &qn),
              CBM_STORE_NOT_FOUND);
    ASSERT_NULL(qn);
    ASSERT_EQ(sqlite3_exec(cbm_store_get_db(store),
                          "DELETE FROM nodes WHERE qualified_name='sites.target.@js:invalid'",
                          NULL, NULL, NULL), SQLITE_OK);
    node.qualified_name = physical_qn;

    static const char *const mismatches[] = {
        "\"js_physical_decl\":true,\"js_logical_qn\":\"sites.target\"",
        "\"js_physical_decl\":1,\"js_logical_qn\":\"sites.other\"",
        "\"js_physical_decl\":1,\"js_logical_qn\":\"sites.target\",\"decl_ambiguous\":true",
    };
    for (size_t i = 0; i < sizeof(mismatches) / sizeof(mismatches[0]); i++) {
        snprintf(props, sizeof(props), "{%s,%s}", raw, mismatches[i]);
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
        ASSERT_EQ(
            cbm_store_call_site_target_match(store, project, path, digest, node.label, 1, 7, &qn),
            CBM_STORE_NOT_FOUND);
        ASSERT_NULL(qn);
    }

    snprintf(props, sizeof(props), "{%s,\"js_physical_decl\":1,\"js_logical_qn\":\"sites.target\"}",
             raw);
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    ASSERT_EQ(cbm_store_call_site_target_match(store, project, path, digest, node.label, 1, 7, &qn),
              CBM_STORE_OK);
    ASSERT_STR_EQ(qn, physical_qn);
    cbm_free(CBM_MEM_CLASS_STORE, qn);

    snprintf(props, sizeof(props), "{%s}", raw);
    node.qualified_name = "sites.target_extra";
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    ASSERT_EQ(cbm_store_call_site_target_match(store, project, path, digest, node.label, 1, 7, &qn),
              CBM_STORE_NOT_FOUND);
    ASSERT_NULL(qn);

    cbm_arena_destroy(&arena);
    cbm_store_close(store);
    PASS();
}

SUITE(call_sites_store) {
    RUN_TEST(call_sites_store_wide_copy_and_file_replace);
    RUN_TEST(call_sites_store_failure_preserves_rows_and_outer_transaction);
    RUN_TEST(call_sites_store_incremental_inherits_replaces_and_prunes);
    RUN_TEST(call_sites_store_incremental_rejects_missing_fresh_and_legacy_baseline);
    RUN_TEST(call_sites_store_same_stage_pins_old_manifest_before_replacement);
    RUN_TEST(call_sites_store_incomplete_and_project_isolation);
    RUN_TEST(call_sites_store_matches_unique_raw_span);
    RUN_TEST(call_sites_store_matches_unique_raw_target);
    RUN_TEST(call_sites_store_matches_js_physical_target);
}
