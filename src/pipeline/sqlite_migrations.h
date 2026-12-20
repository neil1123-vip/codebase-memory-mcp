#ifndef CBM_PIPELINE_SQLITE_MIGRATIONS_H
#define CBM_PIPELINE_SQLITE_MIGRATIONS_H

#include "cbm.h"
#include "foundation/sha256.h"
#include "sqlite3.h"
#include "store/store.h"
#include <stdlib.h>

/* Called on the private publication database, inside the caller's transaction. */
static int sqlite_migration_project_sql(sqlite3 *db, const char *sql, const char *project) {
    sqlite3_stmt *stmt = NULL;
    bool ok = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
              sqlite3_bind_text(stmt, 1, project, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok ? 0 : -1;
}

static int sqlite_migrations_clear(cbm_store_t *store, const char *project) {
    sqlite3 *db = cbm_store_get_db(store);
    /* Edges can carry evidence from other passes. Only delete a migration-owned empty edge. */
    static const char delete_edges[] =
        "DELETE FROM edges WHERE project=?1 AND type='USAGE' "
        "AND json_extract(properties,'$.sql_migration_edge')=1 "
        "AND json_remove(properties,'$.sql_migration_edge','$.sql_migration_db',"
        "'$.sql_migration_sites')='{}'";
    static const char strip_edges[] =
        "UPDATE edges SET properties=json_remove(properties,'$.sql_migration_edge',"
        "'$.sql_migration_db','$.sql_migration_sites') WHERE project=?1 AND type='USAGE' "
        "AND json_type(properties,'$.sql_migration_db') IS NOT NULL";
    return sqlite_migration_project_sql(db, delete_edges, project) == 0 &&
                   sqlite_migration_project_sql(db, strip_edges, project) == 0
               ? 0
               : -1;
}

static int sqlite_migrations_prune(cbm_store_t *store, const char *project, bool *nodes_changed) {
    sqlite3 *db = cbm_store_get_db(store);
    /* Delay deletion until valid databases have reused their existing Field identities. */
    static const char delete_fields[] =
        "DELETE FROM nodes WHERE project=?1 AND label='Field' "
        "AND json_extract(properties,'$.sql_migration_field')=1 "
        "AND NOT EXISTS(SELECT 1 FROM edges WHERE source_id=nodes.id) "
        "AND NOT EXISTS(SELECT 1 FROM edges e JOIN nodes n ON n.id=e.source_id "
        "WHERE e.target_id=nodes.id AND (e.type<>'DEFINES' OR n.label<>'File' "
        "OR n.project<>nodes.project OR n.file_path IS NOT nodes.file_path))";
    if (sqlite_migration_project_sql(db, delete_fields, project) != 0)
        return -1;
    *nodes_changed |= sqlite3_changes(db) > 0;
    return 0;
}

static bool sqlite_migration_span_valid(const CBMSQLiteMigrationInput *files, uint32_t file_count,
                                        CBMSQLiteMigrationSpan span) {
    return span.file_index < file_count && span.start < span.end &&
           span.end <= files[span.file_index].length;
}

static int sqlite_migration_line(const char *source, uint32_t offset) {
    int line = 1;
    for (uint32_t i = 0; i < offset; i++)
        line += source[i] == '\n';
    return line;
}

/* Positive node id, zero for missing or ambiguous identity, negative for database error. */
static int64_t sqlite_migration_lookup_table(sqlite3 *db, const char *project, const char *path,
                                             const char *source, CBMSQLiteMigrationSpan span,
                                             char **qualified_name) {
    static const char sql[] =
        "SELECT id,qualified_name,start_line,end_line FROM nodes"
        " WHERE project=?1 AND file_path=?2 AND label='Table' AND name=?3 LIMIT 2";
    sqlite3_stmt *stmt = NULL;
    int64_t id = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 1, project, -1, SQLITE_STATIC) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 2, path, -1, SQLITE_STATIC) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 3, source + span.start, (int)(span.end - span.start),
                          SQLITE_STATIC) != SQLITE_OK)
        goto done;
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        id = 0;
    } else if (rc == SQLITE_ROW) {
        int line = sqlite_migration_line(source, span.start);
        if (line < sqlite3_column_int(stmt, 2) || line > sqlite3_column_int(stmt, 3)) {
            id = 0;
            goto done;
        }
        *qualified_name = sqlite3_mprintf("%s", sqlite3_column_text(stmt, 1));
        if (!*qualified_name)
            goto done;
        id = sqlite3_column_int64(stmt, 0);
        rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
            id = rc == SQLITE_ROW ? 0 : -1;
    }
done:
    sqlite3_finalize(stmt);
    return id;
}

static int64_t sqlite_migration_bind_field(cbm_store_t *store, const char *project,
                                           const char *path, const char *source, const char *hash,
                                           CBMSQLiteMigrationSpan table,
                                           CBMSQLiteMigrationSpan column, bool *nodes_changed) {
    sqlite3 *db = cbm_store_get_db(store);
    char *owner = NULL;
    int64_t id = sqlite_migration_lookup_table(db, project, path, source, table, &owner);
    if (id <= 0) {
        sqlite3_free(owner);
        return id;
    }
    const char *name = source + column.start;
    int length = (int)(column.end - column.start);
    int line = sqlite_migration_line(source, column.start);
    char *qn = sqlite3_mprintf("%s.%.*s", owner, length, name);
    static const char lookup[] = "SELECT id,label='Field' AND file_path=?3 AND name=?4 "
                                 "AND json_extract(properties,'$.parent_class')=?5 "
                                 "AND json_extract(properties,'$.source_sha256')=?6 "
                                 "AND json_extract(properties,'$.name_start_byte')=?7 "
                                 "AND json_extract(properties,'$.name_end_byte')=?8 "
                                 "AND json_extract(properties,'$.name_source_origin')=?9 "
                                 "AND coalesce(json_extract(properties,'$.decl_ambiguous'),0)=0 "
                                 "FROM nodes WHERE project=?1 AND qualified_name=?2";
    static const char insert[] =
        "INSERT INTO "
        "nodes(project,qualified_name,file_path,name,label,start_line,end_line,properties) "
        "SELECT ?1,?2,?3,?4,'Field',?10,?10,json_object('parent_class',?5,'source_sha256',?6,"
        "'name_start_byte',?7,'name_end_byte',?8,'name_source_origin',?9,"
        "'sql_migration_field',json('true')) "
        "WHERE NOT EXISTS(SELECT 1 FROM nodes WHERE project=?1 AND qualified_name=?2) RETURNING id";
    bool missing = false;
    sqlite3_stmt *stmt = NULL;
    id = -1;
    for (int op = 0; qn && op < 2; op++) {
        if (sqlite3_prepare_v2(db, op ? insert : lookup, -1, &stmt, NULL) != SQLITE_OK ||
            sqlite3_bind_text(stmt, 1, project, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_text(stmt, 2, qn, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_text(stmt, 3, path, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_text(stmt, 4, name, length, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_text(stmt, 5, owner, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_text(stmt, 6, hash, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_int(stmt, 7, (int)column.start) != SQLITE_OK ||
            sqlite3_bind_int(stmt, 8, (int)column.end) != SQLITE_OK ||
            sqlite3_bind_int(stmt, 9, CBM_SOURCE_ORIGIN_RAW) != SQLITE_OK ||
            (op && sqlite3_bind_int(stmt, 10, line) != SQLITE_OK))
            break;
        int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE || op) {
            if (rc == SQLITE_ROW) {
                id = op || sqlite3_column_int(stmt, 1) ? sqlite3_column_int64(stmt, 0) : 0;
                if (sqlite3_step(stmt) != SQLITE_DONE)
                    id = -1;
                missing = op && id > 0;
            }
            break;
        }
        sqlite3_finalize(stmt);
        stmt = NULL;
    }
    sqlite3_finalize(stmt);
    sqlite3_free(qn);
    sqlite3_free(owner);
    if (!missing)
        return id;

    static const char defines[] = "INSERT INTO edges(project,source_id,target_id,type,properties) "
                                  "SELECT ?1,id,?3,'DEFINES','{}' FROM nodes WHERE project=?1 AND "
                                  "file_path=?2 AND label='File'";
    stmt = NULL;
    bool ok = sqlite3_prepare_v2(db, defines, -1, &stmt, NULL) == SQLITE_OK &&
              sqlite3_bind_text(stmt, 1, project, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_bind_text(stmt, 2, path, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_bind_int64(stmt, 3, id) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    if (!ok)
        return -1;
    if (sqlite3_changes(db) != 1)
        return 0;
    *nodes_changed = true;
    return id;
}

typedef struct {
    int64_t source, target;
    uint32_t start, end;
    bool implicit;
} SQLiteMigrationBinding;

static int sqlite_migration_order(const void *a, const void *b) {
    const SQLiteMigrationBinding *left = a, *right = b;
    if (left->source != right->source)
        return left->source < right->source ? -1 : 1;
    if (left->target != right->target)
        return left->target < right->target ? -1 : 1;
    if (left->start != right->start)
        return left->start < right->start ? -1 : 1;
    if (left->end != right->end)
        return left->end < right->end ? -1 : 1;
    return left->implicit - right->implicit;
}

static bool sqlite_migration_write_edge(sqlite3 *db, const char *project, const char *database,
                                        const SQLiteMigrationBinding *rows, uint32_t count) {
    sqlite3_str *sites = sqlite3_str_new(db);
    sqlite3_str_appendchar(sites, 1, '[');
    for (uint32_t i = 0; i < count; i++) {
        if (i && sqlite_migration_order(&rows[i - 1], &rows[i]) == 0)
            continue;
        sqlite3_str_appendf(sites, "%s[%u,%u,%s]", i ? "," : "", rows[i].start, rows[i].end,
                            rows[i].implicit ? "true" : "false");
    }
    sqlite3_str_appendchar(sites, 1, ']');
    char *json = sqlite3_str_finish(sites);
    static const char sql[] =
        "INSERT INTO edges(project,source_id,target_id,type,properties) "
        "VALUES(?1,?2,?3,'USAGE',json_object('sql_migration_db',?4,'sql_migration_sites',json(?5),"
        "'sql_migration_edge',json('true'))) "
        "ON CONFLICT(source_id,target_id,type,local_name_gen) DO UPDATE SET "
        "properties=json_patch(coalesce(edges.properties,'{}'),"
        "json_remove(excluded.properties,'$.sql_migration_edge'))";
    sqlite3_stmt *stmt = NULL;
    bool ok = json && sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
              sqlite3_bind_text(stmt, 1, project, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_bind_int64(stmt, 2, rows[0].source) == SQLITE_OK &&
              sqlite3_bind_int64(stmt, 3, rows[0].target) == SQLITE_OK &&
              sqlite3_bind_text(stmt, 4, database, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_bind_text(stmt, 5, json, -1, SQLITE_STATIC) == SQLITE_OK &&
              sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    sqlite3_free(json);
    return ok;
}

/* 1 rejects an unbound database, while -1 aborts the staged publication. */
static int sqlite_migrations_publish(cbm_store_t *store, const char *project, const char *database,
                                     const char *const *paths, const CBMSQLiteMigrationInput *files,
                                     uint32_t file_count, const CBMSQLiteMigrationFK *proofs,
                                     uint32_t proof_count, bool *nodes_changed) {
    if (file_count > CBM_SQLITE_MIGRATION_MAX_FILES ||
        proof_count > CBM_SQLITE_MIGRATION_MAX_PROOFS)
        return -1;
    if (!proof_count)
        return 0;
    sqlite3 *db = cbm_store_get_db(store);
    if (sqlite3_exec(db, "SAVEPOINT sqlite_migration_publish", NULL, NULL, NULL) != SQLITE_OK)
        return -1;
    char hashes[CBM_SQLITE_MIGRATION_MAX_FILES][CBM_SHA256_HEX_LEN + 1];
    for (uint32_t i = 0; i < file_count; i++)
        cbm_sha256_hex(files[i].source, files[i].length, hashes[i]);
    SQLiteMigrationBinding rows[CBM_SQLITE_MIGRATION_MAX_PROOFS];
    bool inserted = false;
    int result = -1;
    for (uint32_t i = 0; i < proof_count; i++) {
        const CBMSQLiteMigrationFK *proof = &proofs[i];
        uint32_t src = proof->source_table.file_index, dst = proof->target_table.file_index;
        if (src <= dst)
            goto done;
        if (proof->source_column.file_index != src || proof->site.file_index != src ||
            proof->target_column.file_index != dst ||
            !sqlite_migration_span_valid(files, file_count, proof->source_table) ||
            !sqlite_migration_span_valid(files, file_count, proof->source_column) ||
            !sqlite_migration_span_valid(files, file_count, proof->site) ||
            !sqlite_migration_span_valid(files, file_count, proof->target_table) ||
            !sqlite_migration_span_valid(files, file_count, proof->target_column))
            goto done;
        int64_t source =
            sqlite_migration_bind_field(store, project, paths[src], files[src].source, hashes[src],
                                        proof->source_table, proof->source_column, &inserted);
        if (source <= 0) {
            result = source == 0 ? 1 : -1;
            goto done;
        }
        int64_t target =
            sqlite_migration_bind_field(store, project, paths[dst], files[dst].source, hashes[dst],
                                        proof->target_table, proof->target_column, &inserted);
        if (target <= 0) {
            result = target == 0 ? 1 : -1;
            goto done;
        }
        rows[i] = (SQLiteMigrationBinding){source, target, proof->site.start, proof->site.end,
                                           proof->implicit};
    }
    qsort(rows, proof_count, sizeof(*rows), sqlite_migration_order);
    for (uint32_t start = 0, end; start < proof_count; start = end) {
        for (end = start + 1; end < proof_count && rows[end].source == rows[start].source &&
                              rows[end].target == rows[start].target;
             end++) {}
        if (!sqlite_migration_write_edge(db, project, database, rows + start, end - start))
            goto done;
    }
    result = 0;
done:
    if (result &&
        sqlite3_exec(db, "ROLLBACK TO sqlite_migration_publish", NULL, NULL, NULL) != SQLITE_OK)
        result = -1;
    if (sqlite3_exec(db, "RELEASE sqlite_migration_publish", NULL, NULL, NULL) != SQLITE_OK)
        return -1;
    if (!result)
        *nodes_changed |= inserted;
    return result;
}

#endif
