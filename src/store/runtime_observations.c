#include "store/runtime_observations.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/sha256.h"

#include <errno.h>
#include <sqlite3.h>
#include <stdio.h>
#include <string.h>
#include <yyjson/yyjson.h>

enum { RUNTIME_PATH_SIZE = 4096, RUNTIME_BUSY_MS = 10000 };

static const char schema[] =
    "CREATE TABLE IF NOT EXISTS runtime_runs ("
    " root TEXT NOT NULL, report_sha256 TEXT NOT NULL, provenance TEXT NOT NULL,"
    " PRIMARY KEY(root,report_sha256)"
    ") WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS runtime_sites ("
    " root TEXT NOT NULL, report_sha256 TEXT NOT NULL,"
    " caller_path TEXT NOT NULL, caller_sha256 TEXT NOT NULL,"
    " caller_start INTEGER NOT NULL, caller_end INTEGER NOT NULL, caller_qn TEXT NOT NULL,"
    " target_path TEXT NOT NULL, target_sha256 TEXT NOT NULL,"
    " target_start INTEGER NOT NULL, target_end INTEGER NOT NULL, target_qn TEXT NOT NULL,"
    " caller_leaf TEXT NOT NULL, target_label TEXT NOT NULL, generation TEXT NOT NULL,"
    " first_seen TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
    " target_package TEXT, target_package_version TEXT, target_package_integrity TEXT,"
    " target_is_host INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY(root,report_sha256,caller_path,caller_start,caller_end),"
    " FOREIGN KEY(root,report_sha256) REFERENCES runtime_runs(root,report_sha256)"
    ") WITHOUT ROWID;";

static const char put_run[] =
    "INSERT INTO runtime_runs (root,report_sha256,provenance)"
    " SELECT ?1,?2,?3 WHERE NOT EXISTS ("
    " SELECT 1 FROM runtime_runs WHERE root=?1 AND report_sha256=?2 AND provenance=?3"
    ")";

/* Identical evidence skips the insert. A different payload with the same
 * primary key raises a conflict. Generation and time belong to the first insert. */
static const char put_site[] =
    "INSERT INTO runtime_sites (root,report_sha256,"
    " caller_path,caller_sha256,caller_start,caller_end,caller_qn,"
    " target_path,target_sha256,target_start,target_end,target_qn,caller_leaf,target_label,"
    " generation,target_package,target_package_version,target_package_integrity,target_is_host)"
    " SELECT ?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19"
    " WHERE NOT EXISTS ("
    " SELECT 1 FROM runtime_sites WHERE root=?1 AND report_sha256=?2"
    " AND caller_path=?3 AND caller_sha256=?4 AND caller_start=?5 AND caller_end=?6 AND "
    "caller_qn=?7"
    " AND target_path=?8 AND target_sha256=?9 AND target_start=?10 AND target_end=?11"
    " AND target_qn=?12 AND caller_leaf=?13 AND target_label=?14"
    " AND target_package IS ?16 AND target_package_version IS ?17 AND target_package_integrity IS "
    "?18"
    " AND target_is_host=?19"
    ")";

#define RUNTIME_SITE_SELECT                                                   \
    "SELECT r.provenance,s.generation,s.first_seen,"                          \
    " s.caller_path,s.caller_sha256,s.caller_start,s.caller_end,s.caller_qn," \
    " s.target_path,s.target_sha256,s.target_start,s.target_end,s.target_qn," \
    " s.caller_leaf,s.target_label,"
#define RUNTIME_SITE_FROM                                                 \
    " FROM runtime_runs r JOIN runtime_sites s USING(root,report_sha256)" \
    " WHERE root=?1 AND report_sha256=?2 ORDER BY s.caller_path,s.caller_start,s.caller_end"

#define RUNTIME_PACKAGE_SELECT \
    "s.target_package,s.target_package_version,s.target_package_integrity,"

typedef enum {
    RUNTIME_SCHEMA_INVALID,
    RUNTIME_SCHEMA_DECLARATION,
    RUNTIME_SCHEMA_PACKAGE,
    RUNTIME_SCHEMA_HOST,
} runtime_schema_t;

static const char *const read_runs[] = {
    [RUNTIME_SCHEMA_DECLARATION] = RUNTIME_SITE_SELECT "NULL,NULL,NULL,0" RUNTIME_SITE_FROM,
    [RUNTIME_SCHEMA_PACKAGE] = RUNTIME_SITE_SELECT RUNTIME_PACKAGE_SELECT "0" RUNTIME_SITE_FROM,
    [RUNTIME_SCHEMA_HOST] =
        RUNTIME_SITE_SELECT RUNTIME_PACKAGE_SELECT "s.target_is_host" RUNTIME_SITE_FROM,
};

enum {
    BIND_CALLER = 3,
    BIND_TARGET = 8,
    BIND_CALLER_LEAF = 13,
    BIND_TARGET_LABEL,
    BIND_GENERATION,
    BIND_PACKAGE,
    BIND_PACKAGE_VERSION,
    BIND_PACKAGE_INTEGRITY,
    BIND_TARGET_IS_HOST,
};

enum {
    READ_PROVENANCE = 0,
    READ_GENERATION,
    READ_FIRST_SEEN,
    READ_CALLER,
    READ_TARGET = 8,
    READ_CALLER_LEAF = 13,
    READ_TARGET_LABEL,
    READ_PACKAGE,
    READ_PACKAGE_VERSION,
    READ_PACKAGE_INTEGRITY,
    READ_TARGET_IS_HOST,
};

static bool sidecar_path(const char *graph_path, char out[RUNTIME_PATH_SIZE]) {
    if (!graph_path || !*graph_path || strcmp(graph_path, ":memory:") == 0) {
        return false;
    }
    int n = snprintf(out, RUNTIME_PATH_SIZE, "%s" CBM_RUNTIME_OBSERVATION_SUFFIX, graph_path);
    return n > 0 && (size_t)n <= (size_t)RUNTIME_PATH_SIZE - sizeof("-journal");
}

static sqlite3 *open_sidecar(const char *path, int flags) {
    char api[RUNTIME_PATH_SIZE];
    if (!cbm_path_for_file_api(path, api, sizeof(api))) {
        return NULL;
    }
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(api, &db, flags | SQLITE_OPEN_NOFOLLOW, NULL) != SQLITE_OK ||
        sqlite3_busy_timeout(db, RUNTIME_BUSY_MS) != SQLITE_OK) {
        sqlite3_close(db);
        return NULL;
    }
    return db;
}

static bool is_digest(const char *text) {
    return text && strlen(text) == CBM_SHA256_HEX_LEN &&
           strspn(text, "0123456789abcdef") == CBM_SHA256_HEX_LEN;
}

static bool valid_endpoint(const cbm_runtime_endpoint_t *endpoint, bool package) {
    return endpoint->path && *endpoint->path && is_digest(endpoint->sha256) &&
           (package ? !endpoint->qn : endpoint->qn && *endpoint->qn) &&
           endpoint->end_byte > endpoint->start_byte;
}

static bool valid_site(const cbm_runtime_observation_t *site) {
    const cbm_runtime_package_identity_t *id = &site->target_package;
    bool package = id->name || id->version || id->integrity;
    if (!valid_endpoint(&site->caller, false) || !site->caller_leaf || !*site->caller_leaf ||
        !site->target_label || !*site->target_label) {
        return false;
    }
    const cbm_runtime_endpoint_t *target = &site->target;
    if (site->target_is_host) {
        return !package && !target->qn && target->start_byte == 0 && target->end_byte == 0 &&
               target->path && *target->path && is_digest(target->sha256);
    }
    return valid_endpoint(target, package) &&
           (!package || (id->name && *id->name && id->version && *id->version && id->integrity &&
                         *id->integrity));
}

static bool valid_provenance(const char *json) {
    if (!json) {
        return false;
    }
    size_t length = strlen(json);
    if (length > CBM_RUNTIME_OBSERVATION_MAX_PROVENANCE) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(json, length, 0);
    bool valid = yyjson_is_obj(yyjson_doc_get_root(doc));
    yyjson_doc_free(doc);
    return valid;
}

static bool bind_text(sqlite3_stmt *stmt, int index, const char *text) {
    return sqlite3_bind_text(stmt, index, text, -1, SQLITE_STATIC) == SQLITE_OK;
}

static bool prepare_run(sqlite3 *db, sqlite3_stmt **stmt, const char *sql, const char *root,
                        const char *digest) {
    return sqlite3_prepare_v2(db, sql, -1, stmt, NULL) == SQLITE_OK && bind_text(*stmt, 1, root) &&
           bind_text(*stmt, 2, digest);
}

static bool bind_endpoint(sqlite3_stmt *stmt, int index, const cbm_runtime_endpoint_t *endpoint) {
    return bind_text(stmt, index, endpoint->path) && bind_text(stmt, index + 1, endpoint->sha256) &&
           sqlite3_bind_int64(stmt, index + 2, endpoint->start_byte) == SQLITE_OK &&
           sqlite3_bind_int64(stmt, index + 3, endpoint->end_byte) == SQLITE_OK &&
           bind_text(stmt, index + 4, endpoint->qn ? endpoint->qn : "");
}

static int write_row(sqlite3 *db, sqlite3_stmt *stmt) {
    if (sqlite3_step(stmt) == SQLITE_DONE) {
        return CBM_STORE_OK;
    }
    return sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_PRIMARYKEY
               ? CBM_RUNTIME_OBSERVATION_CONFLICT
               : CBM_STORE_ERR;
}

static int write_run(sqlite3 *db, const char *root, const char *digest, const char *provenance) {
    sqlite3_stmt *stmt = NULL;
    int rc = CBM_STORE_ERR;
    if (prepare_run(db, &stmt, put_run, root, digest) && bind_text(stmt, 3, provenance)) {
        rc = write_row(db, stmt);
    }
    sqlite3_finalize(stmt);
    return rc;
}

static int write_sites(sqlite3 *db, const char *root, const char *digest, const char *generation,
                       const cbm_runtime_observation_t *sites, size_t count, size_t *added) {
    sqlite3_stmt *stmt = NULL;
    if (!prepare_run(db, &stmt, put_site, root, digest) ||
        !bind_text(stmt, BIND_GENERATION, generation)) {
        sqlite3_finalize(stmt);
        return CBM_STORE_ERR;
    }
    int rc = CBM_STORE_OK;
    for (size_t i = 0; i < count; i++) {
        const cbm_runtime_observation_t *site = &sites[i];
        if (!bind_endpoint(stmt, BIND_CALLER, &site->caller) ||
            !bind_endpoint(stmt, BIND_TARGET, &site->target) ||
            !bind_text(stmt, BIND_CALLER_LEAF, site->caller_leaf) ||
            !bind_text(stmt, BIND_TARGET_LABEL, site->target_label) ||
            !bind_text(stmt, BIND_PACKAGE, site->target_package.name) ||
            !bind_text(stmt, BIND_PACKAGE_VERSION, site->target_package.version) ||
            !bind_text(stmt, BIND_PACKAGE_INTEGRITY, site->target_package.integrity) ||
            sqlite3_bind_int(stmt, BIND_TARGET_IS_HOST, site->target_is_host) != SQLITE_OK) {
            rc = CBM_STORE_ERR;
            break;
        }
        rc = write_row(db, stmt);
        if (rc != CBM_STORE_OK) {
            break;
        }
        *added += (size_t)sqlite3_changes(db);
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
    return rc;
}

static int check_run_limit(sqlite3 *db, const char *root, const char *digest) {
    const char sql[] =
        "SELECT count(*),max(target_is_host),"
        " count(*) FILTER (WHERE target_is_host=1 AND target_path GLOB "
        "'" CBM_RUNTIME_REPOSITORY_MODULE_PREFIX "*'),count(DISTINCT target_path),"
        " count(DISTINCT target_sha256),"
        " count(*) FILTER (WHERE target_is_host=1 AND target_path='" CBM_RUNTIME_EDGE_MODULE
        "' AND target_label IN ('" CBM_RUNTIME_EDGE_DOM_APPEND_MEMBER
        "','" CBM_RUNTIME_EDGE_DOM_FRAGMENT_APPEND_MEMBER "')),"
        " (SELECT CASE WHEN json_valid(provenance) THEN "
        "json_extract(provenance,'$.schema')='" CBM_RUNTIME_EDGE_DOM_APPEND_SCHEMA
        "' END FROM runtime_runs WHERE root=?1 AND report_sha256=?2),"
        " count(*) FILTER (WHERE target_is_host=1 AND target_path='" CBM_RUNTIME_NODE_TEST_MODULE
        "' AND caller_leaf IN ('after','test') AND "
        "target_label='" CBM_RUNTIME_NODE_TEST_MEMBER_PREFIX "'||caller_leaf),"
        " count(DISTINCT target_label),"
        " (SELECT CASE WHEN json_valid(provenance) THEN "
        "json_extract(provenance,'$.schema')='" CBM_RUNTIME_NODE_TEST_SCHEMA
        "' END FROM runtime_runs WHERE root=?1 AND report_sha256=?2)"
        " FROM runtime_sites "
        "WHERE root=?1 AND report_sha256=?2";
    sqlite3_stmt *stmt = NULL;
    int rc = CBM_STORE_ERR;
    if (prepare_run(db, &stmt, sql, root, digest) && sqlite3_step(stmt) == SQLITE_ROW) {
        sqlite3_int64 count = sqlite3_column_int64(stmt, 0);
        bool host = sqlite3_column_int(stmt, 1) != 0;
        bool one_module = sqlite3_column_int(stmt, 3) == 1 && sqlite3_column_int(stmt, 4) == 1;
        bool one_repo_module = one_module && count == sqlite3_column_int64(stmt, 2);
        bool one_dom_member = one_module && count == sqlite3_column_int64(stmt, 5) &&
                              sqlite3_column_int(stmt, 6) == 1 && sqlite3_column_int(stmt, 8) == 1;
        bool one_test_member = one_module && count == sqlite3_column_int64(stmt, 7) &&
                               sqlite3_column_int(stmt, 8) == 1 && sqlite3_column_int(stmt, 9) == 1;
        rc = count > CBM_RUNTIME_OBSERVATION_MAX_SITES ? CBM_RUNTIME_OBSERVATION_LIMIT
                                                       : CBM_STORE_OK;
        if (host && count > 1 && !one_repo_module && !one_dom_member && !one_test_member) {
            rc = CBM_RUNTIME_OBSERVATION_CONFLICT;
        }
    }
    sqlite3_finalize(stmt);
    return rc;
}

/* Use the same transaction for detection and migration, including on replay. */
static runtime_schema_t runtime_schema(sqlite3 *db) {
    const char sql[] = "SELECT count(*) FILTER (WHERE name IN"
                       " ('target_package','target_package_version','target_package_integrity')),"
                       " count(*) FILTER (WHERE name='target_is_host')"
                       " FROM pragma_table_info('runtime_sites','main')";
    sqlite3_stmt *stmt = NULL;
    runtime_schema_t version = RUNTIME_SCHEMA_INVALID;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
        int package = sqlite3_column_int(stmt, 0);
        int host = sqlite3_column_int(stmt, 1);
        if (package == 3) {
            version = host ? RUNTIME_SCHEMA_HOST : RUNTIME_SCHEMA_PACKAGE;
        } else if (package == 0 && host == 0) {
            version = RUNTIME_SCHEMA_DECLARATION;
        }
    }
    sqlite3_finalize(stmt);
    return version;
}

static bool write_schema(sqlite3 *db) {
    if (sqlite3_exec(db, schema, NULL, NULL, NULL) != SQLITE_OK) {
        return false;
    }
    runtime_schema_t version = runtime_schema(db);
    if (version == RUNTIME_SCHEMA_HOST) {
        return true;
    }
    const char package_migration[] =
        "ALTER TABLE runtime_sites ADD COLUMN target_package TEXT;"
        "ALTER TABLE runtime_sites ADD COLUMN target_package_version TEXT;"
        "ALTER TABLE runtime_sites ADD COLUMN target_package_integrity TEXT;";
    const char host_migration[] =
        "ALTER TABLE runtime_sites ADD COLUMN target_is_host INTEGER NOT NULL DEFAULT 0;";
    if (version == RUNTIME_SCHEMA_DECLARATION &&
        sqlite3_exec(db, package_migration, NULL, NULL, NULL) != SQLITE_OK) {
        return false;
    }
    return version != RUNTIME_SCHEMA_INVALID &&
           sqlite3_exec(db, host_migration, NULL, NULL, NULL) == SQLITE_OK;
}

int cbm_runtime_observations_put(const char *graph_path, const char *root_path,
                                 const char *report_sha256, const char *provenance_json,
                                 const char *accepted_generation,
                                 const cbm_runtime_observation_t *sites, size_t count,
                                 size_t *added) {
    if (added) {
        *added = 0;
    }
    char path[RUNTIME_PATH_SIZE];
    if (!sidecar_path(graph_path, path) || !root_path || !*root_path || !is_digest(report_sha256) ||
        !valid_provenance(provenance_json) || !accepted_generation || !*accepted_generation ||
        !sites || count == 0 || count > CBM_RUNTIME_OBSERVATION_MAX_SITES) {
        return CBM_STORE_ERR;
    }
    for (size_t i = 0; i < count; i++) {
        if (!valid_site(&sites[i])) {
            return CBM_STORE_ERR;
        }
    }

    sqlite3 *db = open_sidecar(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        return CBM_STORE_ERR;
    }
    int rc = CBM_STORE_ERR;
    size_t inserted = 0;
    if (sqlite3_exec(db, "PRAGMA foreign_keys=ON; BEGIN IMMEDIATE;", NULL, NULL, NULL) ==
            SQLITE_OK &&
        write_schema(db)) {
        rc = write_run(db, root_path, report_sha256, provenance_json);
        if (rc == CBM_STORE_OK) {
            rc = write_sites(db, root_path, report_sha256, accepted_generation, sites, count,
                             &inserted);
        }
        if (rc == CBM_STORE_OK) {
            rc = check_run_limit(db, root_path, report_sha256);
        }
        if (rc == CBM_STORE_OK && sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
            rc = CBM_STORE_ERR;
        }
    }
    if (rc != CBM_STORE_OK) {
        (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    } else if (added) {
        *added = inserted;
    }
    sqlite3_close(db);
    return rc;
}

static const char *read_text(sqlite3_stmt *stmt, int index) {
    if (sqlite3_column_type(stmt, index) != SQLITE_TEXT) {
        return NULL;
    }
    const char *text = (const char *)sqlite3_column_text(stmt, index);
    return text && strlen(text) == (size_t)sqlite3_column_bytes(stmt, index) ? text : NULL;
}

static cbm_runtime_endpoint_t read_endpoint(sqlite3_stmt *stmt, int index) {
    if (sqlite3_column_type(stmt, index + 2) != SQLITE_INTEGER ||
        sqlite3_column_type(stmt, index + 3) != SQLITE_INTEGER) {
        return (cbm_runtime_endpoint_t){0};
    }
    sqlite3_int64 start = sqlite3_column_int64(stmt, index + 2);
    sqlite3_int64 end = sqlite3_column_int64(stmt, index + 3);
    if (start < 0 || end < start || end > UINT32_MAX) {
        return (cbm_runtime_endpoint_t){0};
    }
    return (cbm_runtime_endpoint_t){
        .path = read_text(stmt, index),
        .sha256 = read_text(stmt, index + 1),
        .start_byte = (uint32_t)start,
        .end_byte = (uint32_t)end,
        .qn = read_text(stmt, index + 4),
    };
}

static bool read_target_metadata(sqlite3_stmt *stmt, cbm_runtime_observation_t *site) {
    if (sqlite3_column_type(stmt, READ_TARGET_IS_HOST) != SQLITE_INTEGER) {
        return false;
    }
    sqlite3_int64 host = sqlite3_column_int64(stmt, READ_TARGET_IS_HOST);
    if (host != 0 && host != 1) {
        return false;
    }
    site->target_is_host = host == 1;
    bool no_package = sqlite3_column_type(stmt, READ_PACKAGE) == SQLITE_NULL &&
                      sqlite3_column_type(stmt, READ_PACKAGE_VERSION) == SQLITE_NULL &&
                      sqlite3_column_type(stmt, READ_PACKAGE_INTEGRITY) == SQLITE_NULL;
    if (!site->target_is_host && no_package) {
        return true;
    }
    if (!site->target.qn || *site->target.qn) {
        return false;
    }
    site->target.qn = NULL;
    if (site->target_is_host) {
        return no_package;
    }
    site->target_package = (cbm_runtime_package_identity_t){
        read_text(stmt, READ_PACKAGE),
        read_text(stmt, READ_PACKAGE_VERSION),
        read_text(stmt, READ_PACKAGE_INTEGRITY),
    };
    return site->target_package.name && site->target_package.version &&
           site->target_package.integrity;
}

int cbm_runtime_observations_read(const char *graph_path, const char *root_path,
                                  const char *report_sha256, cbm_runtime_observation_visit_fn visit,
                                  void *userdata) {
    char path[RUNTIME_PATH_SIZE];
    if (!sidecar_path(graph_path, path) || !root_path || !*root_path || !is_digest(report_sha256) ||
        !visit) {
        return CBM_STORE_ERR;
    }
    cbm_path_info_t info;
    int status = cbm_path_info_utf8(path, &info);
    if (status == CBM_PATH_INFO_ABSENT) {
        return CBM_STORE_NOT_FOUND;
    }
    if (status != CBM_PATH_INFO_OK || !info.is_regular || info.is_symlink) {
        return CBM_STORE_ERR;
    }
    sqlite3 *db = open_sidecar(path, SQLITE_OPEN_READONLY);
    if (!db) {
        return CBM_STORE_ERR;
    }
    int rc = CBM_STORE_ERR;
    sqlite3_stmt *stmt = NULL;
    runtime_schema_t version = sqlite3_exec(db, "BEGIN", NULL, NULL, NULL) == SQLITE_OK
                                   ? runtime_schema(db)
                                   : RUNTIME_SCHEMA_INVALID;
    const char *select = read_runs[version];
    if (select &&
        (version != RUNTIME_SCHEMA_HOST ||
         check_run_limit(db, root_path, report_sha256) == CBM_STORE_OK) &&
        prepare_run(db, &stmt, select, root_path, report_sha256)) {
        rc = CBM_STORE_NOT_FOUND;
        size_t seen = 0;
        int step;
        while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
            cbm_runtime_observation_row_t row = {
                .provenance_json = read_text(stmt, READ_PROVENANCE),
                .accepted_generation = read_text(stmt, READ_GENERATION),
                .first_seen = read_text(stmt, READ_FIRST_SEEN),
                .site =
                    {
                        .caller = read_endpoint(stmt, READ_CALLER),
                        .target = read_endpoint(stmt, READ_TARGET),
                        .caller_leaf = read_text(stmt, READ_CALLER_LEAF),
                        .target_label = read_text(stmt, READ_TARGET_LABEL),
                    },
            };
            if (++seen > CBM_RUNTIME_OBSERVATION_MAX_SITES || !row.provenance_json ||
                !row.accepted_generation || !row.first_seen ||
                !read_target_metadata(stmt, &row.site) || !valid_site(&row.site) ||
                !visit(&row, userdata)) {
                break;
            }
            rc = CBM_STORE_OK;
        }
        if (step != SQLITE_DONE) {
            rc = CBM_STORE_ERR;
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return rc;
}

int cbm_runtime_observations_delete(const char *graph_path) {
    char path[RUNTIME_PATH_SIZE];
    if (!sidecar_path(graph_path, path)) {
        return CBM_STORE_ERR;
    }
    errno = 0;
    if (cbm_unlink(path) != 0 && errno != ENOENT) {
        return CBM_STORE_ERR;
    }
    return cbm_remove_db_sidecars(path) == 0 ? CBM_STORE_OK : CBM_STORE_ERR;
}
