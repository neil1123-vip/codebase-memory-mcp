#include "test_framework.h"
#include "test_helpers.h"

#include "foundation/compat_fs.h"
#include "store/runtime_observations.h"

#include <sqlite3.h>

static const char root[] = "/workspace/project";
static const char digest[] = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static const char provenance[] = "{ \"driver\" : \"playwright\" }\n";

static cbm_runtime_observation_t observation(uint32_t start) {
    return (cbm_runtime_observation_t){
        .caller = {"tests/browser.cjs", digest, start, start + 10, "project.tests.browser"},
        .target = {"assets/i18n.js", digest, 33, 41, "project.assets.i18n.intlLang"},
        .caller_leaf = "intlLang",
        .target_label = "Function",
    };
}

typedef struct {
    uint32_t starts[CBM_RUNTIME_OBSERVATION_MAX_SITES];
    size_t count;
    char first_seen[40];
    char generation[40];
} snapshot_t;

static bool collect_site(const cbm_runtime_observation_row_t *row, void *data) {
    snapshot_t *snapshot = data;
    cbm_runtime_observation_t expected = observation(row->site.caller.start_byte);
    if (snapshot->count >= CBM_RUNTIME_OBSERVATION_MAX_SITES ||
        row->site.target_is_host ||
        strcmp(row->provenance_json, provenance) != 0 ||
        strcmp(row->site.caller.path, expected.caller.path) != 0 ||
        strcmp(row->site.caller.sha256, expected.caller.sha256) != 0 ||
        strcmp(row->site.caller.qn, expected.caller.qn) != 0 ||
        row->site.caller.end_byte != expected.caller.end_byte ||
        strcmp(row->site.caller_leaf, expected.caller_leaf) != 0 ||
        strcmp(row->site.target.path, expected.target.path) != 0 ||
        strcmp(row->site.target.sha256, expected.target.sha256) != 0 ||
        strcmp(row->site.target.qn, expected.target.qn) != 0 ||
        row->site.target.start_byte != expected.target.start_byte ||
        row->site.target.end_byte != expected.target.end_byte ||
        strcmp(row->site.target_label, expected.target_label) != 0) {
        return false;
    }
    if (snapshot->count == 0) {
        snprintf(snapshot->first_seen, sizeof(snapshot->first_seen), "%s", row->first_seen);
        snprintf(snapshot->generation, sizeof(snapshot->generation), "%s",
                 row->accepted_generation);
    }
    snapshot->starts[snapshot->count++] = row->site.caller.start_byte;
    return true;
}

TEST(runtime_observations_replay_and_graph_replacement) {
    const char *dir = th_mktempdir("cbm-runtime-replay");
    ASSERT_NOT_NULL(dir);
    char graph[1024], sidecar[1024];
    snprintf(graph, sizeof(graph), "%s/graph.db", dir);
    snprintf(sidecar, sizeof(sidecar), "%s/graph.db.runtime.sqlite", dir);
    snapshot_t initial = {0}, after = {0};
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_site, &initial),
              CBM_STORE_NOT_FOUND);
    cbm_path_info_t path_info;
    ASSERT_EQ(cbm_path_info_utf8(sidecar, &path_info), CBM_PATH_INFO_ABSENT);

    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(graph, &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE first_generation(id INTEGER);", NULL, NULL, NULL),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    cbm_runtime_observation_t sites[] = {observation(7254), observation(6784)};
    size_t added = 0;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "generation-1", sites,
                                           2, &added),
              CBM_STORE_OK);
    ASSERT_EQ(added, 2);
    ASSERT_EQ(sqlite3_open(sidecar, &db), SQLITE_OK);
    const char expected_first[] = "2026-01-01T00:00:00.000Z";
    ASSERT_EQ(sqlite3_exec(db, "UPDATE runtime_sites SET first_seen='2026-01-01T00:00:00.000Z';",
                           NULL, NULL, NULL),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_site, &initial),
              CBM_STORE_OK);
    ASSERT_EQ(initial.count, 2);
    ASSERT_EQ(initial.starts[0], 6784);
    ASSERT_EQ(initial.starts[1], 7254);
    ASSERT_STR_EQ(initial.first_seen, expected_first);

    char replacement[1024];
    snprintf(replacement, sizeof(replacement), "%s/replacement.db", dir);
    ASSERT_EQ(sqlite3_open(replacement, &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE second_generation(id INTEGER);", NULL, NULL, NULL),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    ASSERT_EQ(cbm_rename_replace(replacement, graph), 0);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "generation-2", sites,
                                           2, &added),
              CBM_STORE_OK);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_site, &after),
              CBM_STORE_OK);
    ASSERT_EQ(after.count, initial.count);
    ASSERT_STR_EQ(after.first_seen, expected_first);
    ASSERT_STR_EQ(after.generation, "generation-1");
    ASSERT_EQ(cbm_runtime_observations_read(graph, "/other", digest, collect_site, &after),
              CBM_STORE_NOT_FOUND);
    ASSERT_EQ(cbm_runtime_observations_delete(graph), CBM_STORE_OK);
    ASSERT_EQ(cbm_runtime_observations_delete(graph), CBM_STORE_OK);
    ASSERT_EQ(cbm_path_info_utf8(graph, &path_info), CBM_PATH_INFO_OK);
    ASSERT_EQ(cbm_path_info_utf8(sidecar, &path_info), CBM_PATH_INFO_ABSENT);
    ASSERT_EQ(th_rmtree(dir), 0);
    PASS();
}

TEST(runtime_observations_roll_back_conflict) {
    const char *dir = th_mktempdir("cbm-runtime-conflict");
    ASSERT_NOT_NULL(dir);
    char graph[1024];
    snprintf(graph, sizeof(graph), "%s/graph.db", dir);
    cbm_runtime_observation_t sites[] = {observation(1), observation(21)};
    size_t added = 0;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g1", sites, 1, &added),
              CBM_STORE_OK);
    ASSERT_EQ(added, 1);
    cbm_runtime_observation_t attempt[] = {sites[1], sites[0]};
    attempt[1].target.qn = "project.assets.i18n.other";
    ASSERT_EQ(
        cbm_runtime_observations_put(graph, root, digest, provenance, "g2", attempt, 2, &added),
        CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, "{}", "g2", sites + 1, 1, &added),
              CBM_RUNTIME_OBSERVATION_CONFLICT);
    snapshot_t snapshot = {0};
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_site, &snapshot),
              CBM_STORE_OK);
    ASSERT_EQ(snapshot.count, 1);
    ASSERT_EQ(snapshot.starts[0], 1);
    ASSERT_STR_EQ(snapshot.generation, "g1");

    ASSERT_EQ(
        cbm_runtime_observations_put(graph, root, digest, provenance, "g2", sites + 1, 1, &added),
        CBM_STORE_OK);
    ASSERT_EQ(added, 1);
    ASSERT_EQ(th_rmtree(dir), 0);
    PASS();
}

TEST(runtime_observations_total_run_limit) {
    const char *dir = th_mktempdir("cbm-runtime-limit");
    ASSERT_NOT_NULL(dir);
    char graph[1024];
    snprintf(graph, sizeof(graph), "%s/graph.db", dir);
    cbm_runtime_observation_t sites[CBM_RUNTIME_OBSERVATION_MAX_SITES];
    for (uint32_t i = 0; i < CBM_RUNTIME_OBSERVATION_MAX_SITES; i++) {
        sites[i] = observation(i * 20);
    }
    size_t added = 0;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g1", sites,
                                           CBM_RUNTIME_OBSERVATION_MAX_SITES - 1, &added),
              CBM_STORE_OK);
    cbm_runtime_observation_t extension[] = {sites[CBM_RUNTIME_OBSERVATION_MAX_SITES - 1],
                                             observation(CBM_RUNTIME_OBSERVATION_MAX_SITES * 20)};
    ASSERT_EQ(
        cbm_runtime_observations_put(graph, root, digest, provenance, "g2", extension, 2, &added),
        CBM_RUNTIME_OBSERVATION_LIMIT);
    ASSERT_EQ(added, 0);
    snapshot_t snapshot = {0};
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_site, &snapshot),
              CBM_STORE_OK);
    ASSERT_EQ(snapshot.count, CBM_RUNTIME_OBSERVATION_MAX_SITES - 1);
    ASSERT_EQ(
        cbm_runtime_observations_put(graph, root, digest, provenance, "g2", extension, 1, &added),
        CBM_STORE_OK);
    ASSERT_EQ(added, 1);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g3", sites,
                                           CBM_RUNTIME_OBSERVATION_MAX_SITES, &added),
              CBM_STORE_OK);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(th_rmtree(dir), 0);
    PASS();
}

static cbm_runtime_observation_t package_observation(void) {
    cbm_runtime_observation_t site = observation(301);
    site.caller_leaf = "fulfill";
    site.target = (cbm_runtime_endpoint_t){"lib/coreBundle.js", digest, 2802071, 2802078, NULL};
    site.target_label = "Route.fulfill";
    site.target_package = (cbm_runtime_package_identity_t){"playwright-core", "1.62.1", "sha512-a"};
    return site;
}

typedef struct {
    size_t declarations;
    size_t packages;
} package_snapshot_t;

static bool collect_package_run(const cbm_runtime_observation_row_t *row, void *data) {
    package_snapshot_t *snapshot = data;
    if (!row->site.target_package.name) {
        snapshot_t legacy = {0};
        if (row->site.target_package.version || row->site.target_package.integrity ||
            !collect_site(row, &legacy) || strcmp(row->accepted_generation, "g1") != 0) {
            return false;
        }
        snapshot->declarations++;
        return true;
    }
    cbm_runtime_observation_t expected = package_observation();
    const cbm_runtime_observation_t *site = &row->site;
    const cbm_runtime_endpoint_t *caller = &site->caller, *target = &site->target;
    if (site->target_is_host || target->qn || strcmp(row->accepted_generation, "g2") != 0 ||
        strcmp(row->provenance_json, provenance) != 0 ||
        strcmp(caller->path, expected.caller.path) != 0 ||
        strcmp(caller->sha256, expected.caller.sha256) != 0 ||
        strcmp(caller->qn, expected.caller.qn) != 0 ||
        caller->start_byte != expected.caller.start_byte ||
        caller->end_byte != expected.caller.end_byte ||
        strcmp(site->caller_leaf, expected.caller_leaf) != 0 ||
        strcmp(target->path, expected.target.path) != 0 ||
        strcmp(target->sha256, expected.target.sha256) != 0 ||
        target->start_byte != expected.target.start_byte ||
        target->end_byte != expected.target.end_byte ||
        strcmp(site->target_label, expected.target_label) != 0 ||
        strcmp(site->target_package.name, expected.target_package.name) != 0 ||
        strcmp(site->target_package.version, expected.target_package.version) != 0 ||
        strcmp(site->target_package.integrity, expected.target_package.integrity) != 0) {
        return false;
    }
    snapshot->packages++;
    return true;
}

static int count_target_columns(sqlite3 *db, const char *pattern) {
    sqlite3_stmt *stmt = NULL;
    int count = -1;
    const char sql[] =
        "SELECT count(*) FROM pragma_table_info('runtime_sites') WHERE name GLOB ?";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 1, pattern, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
        count = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return count;
}

TEST(runtime_observations_package_migrates_and_revalidates_schema) {
    const char *dir = th_mktempdir("cbm-runtime-package");
    ASSERT_NOT_NULL(dir);
    char graph[1024], sidecar[1024];
    snprintf(graph, sizeof(graph), "%s/graph.db", dir);
    snprintf(sidecar, sizeof(sidecar), "%s/graph.db.runtime.sqlite", dir);
    cbm_runtime_observation_t declaration = observation(21), package = package_observation();
    size_t added = 0;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g1", &declaration,
                                           1, &added), CBM_STORE_OK);
    ASSERT_EQ(added, 1);

    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(sidecar, &db), SQLITE_OK);
    /* Restore the original sidecar schema around an unchanged declaration row. */
    ASSERT_EQ(sqlite3_exec(db,
        "ALTER TABLE runtime_sites DROP COLUMN target_is_host;"
        "ALTER TABLE runtime_sites DROP COLUMN target_package;"
        "ALTER TABLE runtime_sites DROP COLUMN target_package_version;"
        "ALTER TABLE runtime_sites DROP COLUMN target_package_integrity;",
        NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(count_target_columns(db, "target_package*"), 0);
    package_snapshot_t snapshot = {0};
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_package_run, &snapshot),
              CBM_STORE_OK);
    ASSERT_EQ(snapshot.declarations, 1);
    ASSERT_EQ(snapshot.packages, 0);
    ASSERT_EQ(count_target_columns(db, "target_package*"), 0);
    ASSERT_EQ(count_target_columns(db, "target_is_host"), 0);

    cbm_runtime_observation_t mixed[] = {package, declaration};
    mixed[1].target.qn = "project.other";
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g2", mixed, 2, &added),
              CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(count_target_columns(db, "target_package*"), 0);
    ASSERT_EQ(count_target_columns(db, "target_is_host"), 0);
    mixed[1] = declaration;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g2", mixed, 2, &added),
              CBM_STORE_OK);
    ASSERT_EQ(added, 1);
    ASSERT_EQ(count_target_columns(db, "target_package*"), 3);
    ASSERT_EQ(count_target_columns(db, "target_is_host"), 1);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g3", mixed, 2, &added),
              CBM_STORE_OK);
    ASSERT_EQ(added, 0);
    snapshot = (package_snapshot_t){0};
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_package_run, &snapshot),
              CBM_STORE_OK);
    ASSERT_EQ(snapshot.declarations, 1);
    ASSERT_EQ(snapshot.packages, 1);

    const cbm_runtime_package_identity_t conflicts[] = {
        {"other", "1.62.1", "sha512-a"},
        {"playwright-core", "2.0", "sha512-a"},
        {"playwright-core", "1.62.1", "sha512-b"},
    };
    for (size_t i = 0; i < sizeof(conflicts) / sizeof(conflicts[0]); i++) {
        cbm_runtime_observation_t conflict = package;
        conflict.target_package = conflicts[i];
        ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g3", &conflict,
                                               1, &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
        ASSERT_EQ(added, 0);
    }
    cbm_runtime_observation_t partial = package;
    partial.target_package.version = NULL;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g3", &partial,
                                           1, &added), CBM_STORE_ERR);
    partial = package;
    partial.target.qn = "fake.package.qn";
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g3", &partial,
                                           1, &added), CBM_STORE_ERR);

    const struct {
        const char *change;
        const char *restore;
    } corruptions[] = {
        {"UPDATE runtime_sites SET target_package_version=NULL WHERE target_package IS NOT NULL",
         "UPDATE runtime_sites SET target_package_version='1.62.1' WHERE target_package IS NOT NULL"},
        {"UPDATE runtime_sites SET target_qn='fake.package.qn' WHERE target_package IS NOT NULL",
         "UPDATE runtime_sites SET target_qn='' WHERE target_package IS NOT NULL"},
        {"UPDATE runtime_sites SET target_qn=char(0)||'qn' WHERE target_package IS NOT NULL",
         "UPDATE runtime_sites SET target_qn='' WHERE target_package IS NOT NULL"},
        {"UPDATE runtime_sites SET target_start=target_start+4294967296,"
         " target_end=target_end+4294967296 WHERE target_package IS NOT NULL",
         "UPDATE runtime_sites SET target_start=target_start-4294967296,"
         " target_end=target_end-4294967296 WHERE target_package IS NOT NULL"},
        {"ALTER TABLE runtime_sites DROP COLUMN target_package_integrity", NULL},
    };
    for (size_t i = 0; i < sizeof(corruptions) / sizeof(corruptions[0]); i++) {
        ASSERT_EQ(sqlite3_exec(db, corruptions[i].change, NULL, NULL, NULL), SQLITE_OK);
        snapshot = (package_snapshot_t){0};
        ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_package_run, &snapshot),
                  CBM_STORE_ERR);
        ASSERT_EQ(snapshot.packages, 0);
        if (corruptions[i].restore) {
            ASSERT_EQ(sqlite3_exec(db, corruptions[i].restore, NULL, NULL, NULL), SQLITE_OK);
        }
    }
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g3", &package,
                                           1, &added), CBM_STORE_ERR);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    ASSERT_EQ(th_rmtree(dir), 0);
    PASS();
}

static cbm_runtime_observation_t host_observation(uint32_t start) {
    cbm_runtime_observation_t site = observation(start);
    site.target = (cbm_runtime_endpoint_t){"node:internal/deps/undici/undici", digest, 0, 0, NULL};
    site.target_label = "Response.prototype.json";
    site.caller_leaf = "json";
    site.target_is_host = true;
    return site;
}

static bool collect_host(const cbm_runtime_observation_row_t *row, void *data) {
    snapshot_t *snapshot = data;
    const cbm_runtime_observation_t *site = &row->site;
    cbm_runtime_observation_t expected = host_observation(401);
    if (snapshot->count != 0 || !site->target_is_host || site->target.qn ||
        site->target.start_byte || site->target.end_byte || site->target_package.name ||
        site->target_package.version || site->target_package.integrity ||
        strcmp(site->target.path, expected.target.path) != 0 ||
        strcmp(site->target.sha256, expected.target.sha256) != 0 ||
        strcmp(site->target_label, expected.target_label) != 0 ||
        strcmp(site->caller_leaf, expected.caller_leaf) != 0 ||
        strcmp(site->caller.qn, expected.caller.qn) != 0 ||
        strcmp(row->provenance_json, provenance) != 0 ||
        site->caller.start_byte != expected.caller.start_byte ||
        site->caller.end_byte != expected.caller.end_byte) {
        return false;
    }
    snapshot->count++;
    snprintf(snapshot->first_seen, sizeof(snapshot->first_seen), "%s", row->first_seen);
    snprintf(snapshot->generation, sizeof(snapshot->generation), "%s", row->accepted_generation);
    return true;
}

TEST(runtime_observations_host_migrates_and_replays) {
    static const char host_digest[] = "edcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210f";
    const char *dir = th_mktempdir("cbm-runtime-host");
    ASSERT_NOT_NULL(dir);
    char graph[1024], sidecar[1024];
    snprintf(graph, sizeof(graph), "%s/graph.db", dir);
    snprintf(sidecar, sizeof(sidecar), "%s/graph.db.runtime.sqlite", dir);
    cbm_runtime_observation_t package = package_observation(), host = host_observation(401);
    size_t added = 0;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g2", &package, 1,
                                           &added), CBM_STORE_OK);
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(sidecar, &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "ALTER TABLE runtime_sites DROP COLUMN target_is_host",
                           NULL, NULL, NULL), SQLITE_OK);
    package_snapshot_t previous = {0};
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_package_run, &previous),
              CBM_STORE_OK);
    ASSERT_EQ(previous.packages, 1);
    ASSERT_EQ(count_target_columns(db, "target_is_host"), 0);

    cbm_runtime_observation_t attempt[] = {host, package};
    attempt[1].target_label = "Route.other";
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g3", attempt, 2,
                                           &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(count_target_columns(db, "target_is_host"), 0);

    ASSERT_EQ(cbm_runtime_observations_put(graph, root, host_digest, provenance, "g3", &host, 1,
                                           &added), CBM_STORE_OK);
    ASSERT_EQ(added, 1);
    ASSERT_EQ(count_target_columns(db, "target_is_host"), 1);
    snapshot_t initial = {0}, after = {0};
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, host_digest, collect_host, &initial),
              CBM_STORE_OK);
    ASSERT_EQ(initial.count, 1);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, host_digest, provenance, "g4", &host, 1,
                                           &added), CBM_STORE_OK);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, host_digest, collect_host, &after),
              CBM_STORE_OK);
    ASSERT_STR_EQ(after.first_seen, initial.first_seen);
    ASSERT_STR_EQ(after.generation, "g3");

    cbm_runtime_observation_t conflict = host;
    conflict.target_label = "Response.prototype.text";
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, host_digest, provenance, "g4", &conflict,
                                           1, &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, host_digest, "{}", "g4", &host, 1,
                                           &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, host_digest, provenance, "g4", &package,
                                           1, &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g4", &host,
                                           1, &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    cbm_runtime_observation_t second_host = host_observation(501);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, host_digest, provenance, "g4", &second_host,
                                           1, &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);

    cbm_runtime_observation_t invalid[] = {host, host, host, host};
    invalid[0].target_package = package.target_package;
    invalid[1].target.qn = "project.invalid";
    invalid[2].target.end_byte = 1;
    invalid[3].target_is_host = false;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        ASSERT_EQ(cbm_runtime_observations_put(graph, root, host_digest, provenance, "g4",
                                               &invalid[i], 1, &added), CBM_STORE_ERR);
        ASSERT_EQ(added, 0);
    }

    const char *const corruptions[] = {
        "target_is_host=4294967297", "target_is_host='host'", "target_is_host=0",
        "target_start=1,target_end=1", "target_qn=char(0)||'qn'", "target_package=x'FF'",
    };
    for (size_t i = 0; i < sizeof(corruptions) / sizeof(corruptions[0]); i++) {
        char sql[256];
        snprintf(sql, sizeof(sql), "BEGIN; UPDATE runtime_sites SET %s WHERE target_is_host=1",
                 corruptions[i]);
        ASSERT_EQ(sqlite3_exec(db, sql, NULL, NULL, NULL), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, "COMMIT", NULL, NULL, NULL), SQLITE_OK);
        after = (snapshot_t){0};
        ASSERT_EQ(cbm_runtime_observations_read(graph, root, host_digest, collect_host, &after),
                  CBM_STORE_ERR);
        ASSERT_EQ(after.count, 0);
        ASSERT_EQ(sqlite3_exec(db, "UPDATE runtime_sites SET target_is_host=1,target_start=0,"
                                   "target_end=0,target_qn='',target_package=NULL "
                                   "WHERE caller_start=401", NULL, NULL, NULL), SQLITE_OK);
    }
    after = (snapshot_t){0};
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, host_digest, collect_host, &after),
              CBM_STORE_OK);
    ASSERT_EQ(after.count, 1);
    previous = (package_snapshot_t){0};
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_package_run, &previous),
              CBM_STORE_OK);
    ASSERT_EQ(previous.packages, 1);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    ASSERT_EQ(th_rmtree(dir), 0);
    PASS();
}

static bool collect_repository_site(const cbm_runtime_observation_row_t *row, void *data) {
    size_t *count = data;
    if (!row->site.target_is_host || row->site.target.qn ||
        strcmp(row->site.target.path, CBM_RUNTIME_REPOSITORY_MODULE_PREFIX "tests/reader.cjs") != 0 ||
        strcmp(row->site.target.sha256, digest) != 0 ||
        strcmp(row->site.target_label, "module.exports") != 0) {
        return false;
    }
    (*count)++;
    return true;
}

TEST(runtime_observations_repository_batch_requires_one_module) {
    const char *dir = th_mktempdir("cbm-runtime-module-batch");
    ASSERT_NOT_NULL(dir);
    char graph[1024];
    snprintf(graph, sizeof(graph), "%s/graph.db", dir);
    cbm_runtime_observation_t sites[CBM_RUNTIME_OBSERVATION_MAX_SITES];
    for (size_t i = 0; i < CBM_RUNTIME_OBSERVATION_MAX_SITES; i++) {
        sites[i] = host_observation((uint32_t)(i * 32));
        sites[i].target.path = CBM_RUNTIME_REPOSITORY_MODULE_PREFIX "tests/reader.cjs";
        sites[i].target.sha256 = digest;
        sites[i].target_label = "module.exports";
        sites[i].caller_leaf = "require";
    }
    size_t added = 0;
    sites[1].target.path = CBM_RUNTIME_REPOSITORY_MODULE_PREFIX "tests/other.cjs";
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g1", sites, 2,
                                           &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    sites[1].target.path = sites[0].target.path;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g1", sites,
                                           CBM_RUNTIME_OBSERVATION_MAX_SITES, &added), CBM_STORE_OK);
    ASSERT_EQ(added, CBM_RUNTIME_OBSERVATION_MAX_SITES);
    size_t count = 0;
    ASSERT_EQ(cbm_runtime_observations_read(graph, root, digest, collect_repository_site, &count),
              CBM_STORE_OK);
    ASSERT_EQ(count, CBM_RUNTIME_OBSERVATION_MAX_SITES);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g2", sites,
                                           CBM_RUNTIME_OBSERVATION_MAX_SITES, &added), CBM_STORE_OK);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(th_rmtree(dir), 0);
    PASS();
}

TEST(runtime_observations_dom_batch_requires_one_native_member) {
    const char *dir = th_mktempdir("cbm-runtime-dom-batch");
    ASSERT_NOT_NULL(dir);
    char graph[1024];
    snprintf(graph, sizeof(graph), "%s/graph.db", dir);
    const char *report = "{\"schema\":\"" CBM_RUNTIME_EDGE_DOM_APPEND_SCHEMA "\"}";
    cbm_runtime_observation_t sites[] = {host_observation(32), host_observation(64)};
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        sites[i].caller_leaf = "append";
        sites[i].target.path = CBM_RUNTIME_EDGE_MODULE;
        sites[i].target_label = CBM_RUNTIME_EDGE_DOM_APPEND_MEMBER;
    }
    size_t added = 0;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g1", sites, 2,
                                           &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    sites[1].target_label = "Response.prototype.json";
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, report, "g1", sites, 2,
                                           &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    sites[1].target_label = CBM_RUNTIME_EDGE_DOM_APPEND_MEMBER;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, report, "g1", sites, 2,
                                           &added), CBM_STORE_OK);
    ASSERT_EQ(added, 2);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, report, "g2", sites, 2,
                                           &added), CBM_STORE_OK);
    ASSERT_EQ(added, 0);
    const char *fragments = "{\"schema\":\"" CBM_RUNTIME_EDGE_DOM_APPEND_SCHEMA "\",\"fragment\":true}";
    const char *fragment_digest = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    sites[1].target_label = CBM_RUNTIME_EDGE_DOM_FRAGMENT_APPEND_MEMBER;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, fragment_digest, fragments, "g2", sites, 2,
                                           &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    sites[0].target_label = CBM_RUNTIME_EDGE_DOM_FRAGMENT_APPEND_MEMBER;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, fragment_digest, fragments, "g2", sites, 2,
                                           &added), CBM_STORE_OK);
    ASSERT_EQ(added, 2);
    ASSERT_EQ(th_rmtree(dir), 0);
    PASS();
}

TEST(runtime_observations_node_test_batch_requires_one_native_member) {
    const char *dir = th_mktempdir("cbm-runtime-node-test-batch");
    ASSERT_NOT_NULL(dir);
    char graph[1024];
    snprintf(graph, sizeof(graph), "%s/graph.db", dir);
    const char *report = "{\"schema\":\"" CBM_RUNTIME_NODE_TEST_SCHEMA "\"}";
    cbm_runtime_observation_t sites[] = {host_observation(32), host_observation(64)};
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        sites[i].caller_leaf = "after";
        sites[i].target.path = CBM_RUNTIME_NODE_TEST_MODULE;
        sites[i].target_label = CBM_RUNTIME_NODE_TEST_MEMBER_PREFIX "after";
    }
    size_t added = 0;
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, provenance, "g1", sites, 2,
                                           &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    sites[1].caller_leaf = "test";
    sites[1].target_label = CBM_RUNTIME_NODE_TEST_MEMBER_PREFIX "test";
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, report, "g1", sites, 2,
                                           &added), CBM_RUNTIME_OBSERVATION_CONFLICT);
    ASSERT_EQ(added, 0);
    sites[0].caller_leaf = "test";
    sites[0].target_label = CBM_RUNTIME_NODE_TEST_MEMBER_PREFIX "test";
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, report, "g1", sites, 2,
                                           &added), CBM_STORE_OK);
    ASSERT_EQ(added, 2);
    ASSERT_EQ(cbm_runtime_observations_put(graph, root, digest, report, "g2", sites, 2,
                                           &added), CBM_STORE_OK);
    ASSERT_EQ(added, 0);
    ASSERT_EQ(th_rmtree(dir), 0);
    PASS();
}

SUITE(runtime_observations) {
    RUN_TEST(runtime_observations_replay_and_graph_replacement);
    RUN_TEST(runtime_observations_roll_back_conflict);
    RUN_TEST(runtime_observations_total_run_limit);
    RUN_TEST(runtime_observations_package_migrates_and_revalidates_schema);
    RUN_TEST(runtime_observations_host_migrates_and_replays);
    RUN_TEST(runtime_observations_repository_batch_requires_one_module);
    RUN_TEST(runtime_observations_dom_batch_requires_one_native_member);
    RUN_TEST(runtime_observations_node_test_batch_requires_one_native_member);
}
