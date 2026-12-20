#ifndef CBM_EXTRACT_SQLITE_H
#define CBM_EXTRACT_SQLITE_H

#include "foundation/hash_table.h"
#include "sqlite3.h"
#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* Project unsupported SQLite trigger wrappers only after validation;
 * the original WHEN expression and body still get parsed. */
typedef struct {
    uint32_t start, end, line;
    char kind;
} CBMSQLiteToken;

typedef struct {
    const char *source;
    uint32_t len, at, line;
    CBMSQLiteToken token;
    bool bracket_recovery;
} CBMSQLiteScan;

typedef struct {
    CBMSQLiteToken name, schema, table, table_schema, invalid_dml;
    uint32_t start, end, start_line, end_line;
    uint32_t update_of, update_of_end, condition, begin, closing;
    unsigned row_images;
    bool temporary, instead_of, indexed_write;
} CBMSQLiteTrigger;

enum { CBM_SQLITE_ROW_NEW = 1u, CBM_SQLITE_ROW_OLD = 2u };

static bool cbm_sqlite_word_char(unsigned char c) {
    return isalnum(c) || c == '_' || c == '$' || c >= 0x80;
}

static void cbm_sqlite_next(CBMSQLiteScan *s) {
    const char *src = s->source;
    while (s->at < s->len) {
        unsigned char c = (unsigned char)src[s->at];
        if (isspace(c)) {
            s->line += c == '\n';
            s->at++;
        } else if (c == '-' && s->at + 1 < s->len && src[s->at + 1] == '-') {
            while (s->at < s->len && src[s->at] != '\n')
                s->at++;
        } else if (c == '/' && s->at + 1 < s->len && src[s->at + 1] == '*') {
            uint32_t start = s->at;
            s->at += 2;
            while (s->at + 1 < s->len && !(src[s->at] == '*' && src[s->at + 1] == '/')) {
                if (s->bracket_recovery && src[s->at] == '/' && src[s->at + 1] == '*') {
                    s->token = (CBMSQLiteToken){start, s->at, s->line, '\x01'};
                    return;
                }
                s->line += src[s->at++] == '\n';
            }
            if (s->at + 1 >= s->len) {
                s->at = s->len;
                s->token = (CBMSQLiteToken){start, s->len, s->line, '\x01'};
                return;
            }
            s->at += 2;
        } else {
            break;
        }
    }
    CBMSQLiteToken t = {.start = s->at, .line = s->line};
    if (s->at < s->len) {
        unsigned char c = (unsigned char)src[s->at++];
        uint32_t tag_end = s->at;
        if (c == '$' && tag_end < s->len &&
            (src[tag_end] == '$' || isalpha((unsigned char)src[tag_end]) || src[tag_end] == '_')) {
            while (tag_end < s->len &&
                   (isalnum((unsigned char)src[tag_end]) || src[tag_end] == '_'))
                tag_end++;
        }
        if (c == '$' && tag_end < s->len && src[tag_end] == '$') {
            uint32_t tag_len = tag_end - t.start + 1;
            s->at = tag_end + 1;
            t.kind = '\x01';
            while (s->at < s->len) {
                if (s->len - s->at >= tag_len && memcmp(src + s->at, src + t.start, tag_len) == 0) {
                    s->at += tag_len;
                    t.kind = 's';
                    break;
                }
                s->line += src[s->at++] == '\n';
            }
        } else if (cbm_sqlite_word_char(c)) {
            t.kind = 'w';
            while (s->at < s->len && cbm_sqlite_word_char((unsigned char)src[s->at]))
                s->at++;
        } else if (c == '\'' || c == '"' || c == '`' || c == '[') {
            char close = c == '[' ? ']' : (char)c;
            t.kind = '\x01';
            while (s->at < s->len) {
                char ch = src[s->at++];
                s->line += ch == '\n';
                /* A quote after a backslash can close the SQLite string or
                 * continue an escape string in the shared grammar. */
                if (s->bracket_recovery && c != '[' && ch == '\\' && s->at < s->len &&
                    src[s->at] == close)
                    break;
                if (ch == close) {
                    if (c != '[' && s->at < s->len && src[s->at] == close) {
                        s->at++;
                        continue;
                    }
                    t.kind = c == '\'' ? 's' : 'q';
                    break;
                }
            }
        } else {
            t.kind = (char)c;
        }
    }
    t.end = s->at;
    s->token = t;
}

static bool cbm_sqlite_is(CBMSQLiteScan *s, const char *word) {
    CBMSQLiteToken t = s->token;
    size_t len = strlen(word);
    if (t.kind != 'w' || t.end - t.start != len)
        return false;
    for (size_t i = 0; i < len; i++) {
        if (toupper((unsigned char)s->source[t.start + i]) != word[i])
            return false;
    }
    return true;
}

static bool cbm_sqlite_take(CBMSQLiteScan *s, const char *word) {
    if (!cbm_sqlite_is(s, word))
        return false;
    cbm_sqlite_next(s);
    return true;
}

/* Error recovery can put DDL following a savepoint boundary at file scope. */
static void cbm_sqlite_discard_unproven_schema_usages(CBMExtractCtx *ctx) {
    if (!ts_node_has_error(ctx->root))
        return;
    CBMUsageArray *usages = &ctx->result->usages;
    bool has_schema_usage = false;
    for (int i = 0; i < usages->count && !has_schema_usage; i++) {
        CBMUsageKind kind = usages->items[i].kind;
        has_schema_usage =
            kind == CBM_USAGE_SQL_FOREIGN_TABLE || cbm_usage_is_sql_trigger_column(kind);
    }
    if (!has_schema_usage)
        return;

    CBMSQLiteScan scan = {.source = ctx->source, .len = (uint32_t)ctx->source_len};
    bool boundary = true;
    bool uncertain = false;
    for (cbm_sqlite_next(&scan); scan.token.kind; cbm_sqlite_next(&scan)) {
        if (boundary) {
            if (cbm_sqlite_is(&scan, "SAVEPOINT") || cbm_sqlite_is(&scan, "RELEASE")) {
                uncertain = true;
                break;
            }
            CBMSQLiteScan rollback = scan;
            if (cbm_sqlite_take(&rollback, "ROLLBACK")) {
                (void)cbm_sqlite_take(&rollback, "TRANSACTION");
                if (cbm_sqlite_is(&rollback, "TO")) {
                    uncertain = true;
                    break;
                }
            }
        }
        boundary = scan.token.kind == ';';
    }
    if (!uncertain)
        return;
    int kept = 0;
    for (int i = 0; i < usages->count; i++) {
        CBMUsage usage = usages->items[i];
        if (usage.kind != CBM_USAGE_SQL_FOREIGN_TABLE &&
            !cbm_usage_is_sql_trigger_column(usage.kind))
            usages->items[kept++] = usage;
    }
    usages->count = kept;
}

static bool cbm_sqlite_identifier(CBMSQLiteScan *s, CBMSQLiteToken *name) {
    if (s->token.kind != 'q' && s->token.kind != 'w')
        return false;
    unsigned char first = (unsigned char)s->source[s->token.start];
    if (s->token.kind != 'q' &&
        (s->token.kind != 'w' || (!isalpha(first) && first != '_' && first < 0x80)))
        return false;
    *name = s->token;
    cbm_sqlite_next(s);
    return true;
}

static bool cbm_sqlite_name_is_keyword(const char *source, CBMSQLiteToken name) {
    return name.kind == 'w' &&
           sqlite3_keyword_check(source + name.start, (int)(name.end - name.start));
}

static int cbm_sqlite_prepare_default(sqlite3 **db, const char *source, uint32_t len, bool column,
                                      int *error_offset);

static bool cbm_sqlite_name_is_reserved(const char *source, CBMSQLiteToken name) {
    if (!cbm_sqlite_name_is_keyword(source, name))
        return false;
    /* SQLite allows keyword fallback names such as KEY and INDEXED. */
    sqlite3 *db = NULL;
    int rc =
        cbm_sqlite_prepare_default(&db, source + name.start, name.end - name.start, true, NULL);
    sqlite3_close(db);
    return rc != SQLITE_OK;
}

static bool cbm_sqlite_object_name(CBMSQLiteScan *s, CBMSQLiteToken *name, CBMSQLiteToken *schema) {
    if (!cbm_sqlite_identifier(s, name))
        return false;
    if (s->token.kind == '.') {
        if (cbm_sqlite_name_is_reserved(s->source, *name))
            return false;
        if (schema)
            *schema = *name;
        cbm_sqlite_next(s);
        if (!cbm_sqlite_identifier(s, name))
            return false;
    }
    return !cbm_sqlite_name_is_reserved(s->source, *name);
}

static bool cbm_sqlite_trigger_name(CBMSQLiteScan *s, CBMSQLiteTrigger *t) {
    if (!cbm_sqlite_take(s, "CREATE"))
        return false;
    t->temporary = cbm_sqlite_take(s, "TEMP") || cbm_sqlite_take(s, "TEMPORARY");
    if (!cbm_sqlite_take(s, "TRIGGER"))
        return false;
    if (cbm_sqlite_take(s, "IF") && (!cbm_sqlite_take(s, "NOT") || !cbm_sqlite_take(s, "EXISTS")))
        return false;
    if (!cbm_sqlite_object_name(s, &t->name, &t->schema))
        return false;
    return !t->temporary || t->schema.end <= t->schema.start;
}

static bool cbm_sqlite_target_identifier(CBMSQLiteScan *scan, CBMSQLiteToken *name) {
    if (scan->token.kind == 's' && scan->source[scan->token.start] == '\'') {
        *name = scan->token;
        cbm_sqlite_next(scan);
        return true;
    }
    return cbm_sqlite_identifier(scan, name);
}

static bool cbm_sqlite_trigger_target_indexed(CBMSQLiteScan scan, CBMSQLiteTrigger *trigger,
                                              bool *conflict_update) {
    bool indexable = true;
    if (cbm_sqlite_take(&scan, "UPDATE")) {
        *conflict_update = cbm_sqlite_take(&scan, "OR");
        if (*conflict_update)
            cbm_sqlite_next(&scan);
    } else if (cbm_sqlite_take(&scan, "INSERT") || cbm_sqlite_take(&scan, "REPLACE")) {
        if (cbm_sqlite_take(&scan, "OR"))
            cbm_sqlite_next(&scan);
        if (!cbm_sqlite_take(&scan, "INTO"))
            return false;
        indexable = false;
    } else if (!cbm_sqlite_take(&scan, "DELETE") || !cbm_sqlite_take(&scan, "FROM")) {
        return false;
    }
    CBMSQLiteToken name;
    if (!cbm_sqlite_target_identifier(&scan, &name))
        return false;
    if (scan.token.kind == '.') {
        CBMSQLiteToken schema = name;
        cbm_sqlite_next(&scan);
        if (!cbm_sqlite_target_identifier(&scan, &name))
            return false;
        if (!trigger->invalid_dml.end &&
            (*conflict_update || schema.kind == 's' || name.kind == 's'))
            trigger->invalid_dml = schema;
    }
    if (*conflict_update && !trigger->invalid_dml.end && cbm_sqlite_is(&scan, "AS"))
        trigger->invalid_dml = scan.token;
    if (cbm_sqlite_take(&scan, "AS") && !cbm_sqlite_target_identifier(&scan, &name))
        return false;
    if (!indexable) {
        CBMSQLiteToken first = scan.token;
        if (!trigger->invalid_dml.end && cbm_sqlite_take(&scan, "DEFAULT") &&
            cbm_sqlite_is(&scan, "VALUES"))
            trigger->invalid_dml = first;
        return false;
    }
    return (cbm_sqlite_take(&scan, "INDEXED") && cbm_sqlite_is(&scan, "BY")) ||
           (cbm_sqlite_take(&scan, "NOT") && cbm_sqlite_is(&scan, "INDEXED"));
}

static bool cbm_sqlite_trigger(CBMSQLiteScan *s, CBMSQLiteTrigger *trigger) {
    CBMSQLiteTrigger t = {
        .start = s->token.start, .start_line = s->token.line, .condition = UINT32_MAX};
    if (!cbm_sqlite_trigger_name(s, &t))
        return false;
    if (!cbm_sqlite_take(s, "BEFORE") && !cbm_sqlite_take(s, "AFTER")) {
        t.instead_of = cbm_sqlite_take(s, "INSTEAD");
        if (t.instead_of && !cbm_sqlite_take(s, "OF"))
            return false;
    }
    if (cbm_sqlite_take(s, "UPDATE")) {
        t.row_images = CBM_SQLITE_ROW_NEW | CBM_SQLITE_ROW_OLD;
        if (cbm_sqlite_take(s, "OF")) {
            t.update_of = s->token.start;
            CBMSQLiteToken column;
            for (;;) {
                if (s->token.kind == 's' && s->source[s->token.start] == '\'') {
                    column = s->token;
                    cbm_sqlite_next(s);
                } else if (!cbm_sqlite_identifier(s, &column) ||
                           cbm_sqlite_name_is_keyword(s->source, column)) {
                    return false;
                }
                if (s->token.kind != ',')
                    break;
                cbm_sqlite_next(s);
            }
            t.update_of_end = column.end;
        }
    } else if (cbm_sqlite_take(s, "INSERT")) {
        t.row_images = CBM_SQLITE_ROW_NEW;
    } else if (cbm_sqlite_take(s, "DELETE")) {
        t.row_images = CBM_SQLITE_ROW_OLD;
    } else {
        return false;
    }
    if (!cbm_sqlite_take(s, "ON") || !cbm_sqlite_object_name(s, &t.table, &t.table_schema))
        return false;
    if (cbm_sqlite_take(s, "FOR") && (!cbm_sqlite_take(s, "EACH") || !cbm_sqlite_take(s, "ROW")))
        return false;
    int parens = 0, cases = 0;
    if (cbm_sqlite_take(s, "WHEN")) {
        t.condition = s->token.start;
        while (s->token.kind && s->token.kind != '\x01') {
            if (parens == 0 && cases == 0 && cbm_sqlite_is(s, "BEGIN"))
                break;
            if (s->token.kind == ';' || (s->token.kind == ',' && parens == 0))
                return false;
            if (s->token.kind == '(')
                parens++;
            else if (s->token.kind == ')' && --parens < 0)
                return false;
            else if (cbm_sqlite_is(s, "CASE"))
                cases++;
            else if (cbm_sqlite_is(s, "END") && --cases < 0)
                return false;
            cbm_sqlite_next(s);
        }
        if (s->token.start == t.condition || parens || cases)
            return false;
    }
    t.begin = s->token.start;
    if (!cbm_sqlite_take(s, "BEGIN"))
        return false;
    bool statement_start = true, conflict_update = false;
    int statements = 0;
    while (s->token.kind && s->token.kind != '\x01') {
        if (parens == 0 && cases == 0 && cbm_sqlite_is(s, "END")) {
            if (!statement_start || statements == 0)
                return false;
            t.closing = s->token.start;
            cbm_sqlite_next(s);
            if (s->token.kind != ';')
                return false;
            t.end = s->token.end;
            t.end_line = s->token.line;
            cbm_sqlite_next(s);
            *trigger = t;
            return true;
        }
        if (statement_start) {
            if (!cbm_sqlite_is(s, "UPDATE") && !cbm_sqlite_is(s, "INSERT") &&
                !cbm_sqlite_is(s, "DELETE") && !cbm_sqlite_is(s, "REPLACE") &&
                !cbm_sqlite_is(s, "SELECT"))
                return false;
            conflict_update = false;
            t.indexed_write |= cbm_sqlite_trigger_target_indexed(*s, &t, &conflict_update);
            statement_start = false;
            statements++;
        }
        if (s->token.kind == '(')
            parens++;
        else if (s->token.kind == ')' && --parens < 0)
            return false;
        else if (cbm_sqlite_is(s, "CASE"))
            cases++;
        else if (cbm_sqlite_is(s, "END") && --cases < 0)
            return false;
        else if (s->token.kind == ';') {
            if (parens || cases)
                return false;
            statement_start = true;
        } else if (conflict_update && !parens && !cases && !t.invalid_dml.end) {
            CBMSQLiteScan next = *s;
            if (cbm_sqlite_is(s, "RETURNING") || cbm_sqlite_is(s, "LIMIT") ||
                (cbm_sqlite_take(&next, "ORDER") && cbm_sqlite_is(&next, "BY")))
                t.invalid_dml = s->token;
        }
        cbm_sqlite_next(s);
    }
    return false;
}

static void cbm_sqlite_mask(char *source, uint32_t start, uint32_t end) {
    for (uint32_t i = start; i < end; i++) {
        if (source[i] != '\r' && source[i] != '\n')
            source[i] = ' ';
    }
}

static bool cbm_sqlite_default_not_null_column(TSNode column, const char *source, int source_len,
                                               char *masked) {
    uint32_t children = ts_node_named_child_count(column);
    for (uint32_t i = 0; i + 1 < children; i++) {
        if (strcmp(ts_node_type(ts_node_named_child(column, i)), "keyword_default") != 0)
            continue;
        TSNode expr = ts_node_named_child(column, i + 1);
        if (strcmp(ts_node_type(expr), "binary_expression") != 0)
            continue;
        TSNode left = ts_node_child_by_field_name(expr, "left", 4);
        TSNode op = ts_node_child_by_field_name(expr, "operator", 8);
        TSNode right = ts_node_child_by_field_name(expr, "right", 5);
        if (ts_node_is_null(left) || ts_node_is_null(op) || ts_node_is_null(right) ||
            ts_node_has_error(left) || ts_node_has_error(right) || !ts_node_has_error(op) ||
            (strcmp(ts_node_type(left), "literal") != 0 &&
             strcmp(ts_node_type(left), "parenthesized_expression") != 0) ||
            strcmp(ts_node_type(op), "not_like") != 0 ||
            strcmp(ts_node_type(right), "literal") != 0)
            continue;
        uint32_t start = ts_node_start_byte(op), end = ts_node_end_byte(right);
        if (end > (uint32_t)source_len || start >= end)
            continue;
        CBMSQLiteScan s = {.source = source, .len = end, .at = start, .line = 1};
        cbm_sqlite_next(&s);
        if (!cbm_sqlite_take(&s, "NOT") || !cbm_sqlite_take(&s, "NULL") || s.token.kind)
            continue;
        /* The grammar mistakes this constraint for NOT LIKE with a missing
         * LIKE token. Keep the valid DEFAULT expression at its original span. */
        cbm_sqlite_mask(masked, start, end);
        return true;
    }
    return false;
}

static bool cbm_sqlite_default_not_null_compat_source(TSNode root, const char *source,
                                                      int source_len, char *masked) {
    if (!source || source_len <= 0 || ts_node_is_null(root))
        return false;
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    bool changed = false;
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (ts_node_has_error(node) && strcmp(ts_node_type(node), "column_definition") == 0)
            changed |= cbm_sqlite_default_not_null_column(node, source, source_len, masked);
        if (ts_node_has_error(node) && ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                ts_tree_cursor_delete(&cursor);
                return changed;
            }
        }
    }
}

bool cbm_sqlite_dialect_evidence(const char *source, int source_len) {
    CBMSQLiteScan s = {.source = source, .len = (uint32_t)source_len, .line = 1};
    cbm_sqlite_next(&s);
    bool statement_start = true;
    bool previous_close = false, primary = false, primary_key = false;
    while (s.token.kind && s.token.kind != '\x01') {
        if (statement_start && cbm_sqlite_is(&s, "PRAGMA"))
            return true;
        if (previous_close && cbm_sqlite_is(&s, "WITHOUT")) {
            CBMSQLiteScan next = s;
            cbm_sqlite_next(&next);
            if (cbm_sqlite_is(&next, "ROWID"))
                return true;
        }
        if (primary_key && cbm_sqlite_is(&s, "AUTOINCREMENT"))
            return true;
        primary_key = primary && cbm_sqlite_is(&s, "KEY");
        primary = cbm_sqlite_is(&s, "PRIMARY");
        previous_close = s.token.kind == ')';
        statement_start = s.token.kind == ';';
        cbm_sqlite_next(&s);
    }
    return false;
}

static bool cbm_sqlite_has_autoincrement(const char *source, uint32_t len) {
    CBMSQLiteScan s = {.source = source, .len = len, .line = 1};
    cbm_sqlite_next(&s);
    while (s.token.kind && s.token.kind != '\x01') {
        if (cbm_sqlite_is(&s, "AUTOINCREMENT"))
            return true;
        cbm_sqlite_next(&s);
    }
    return false;
}

static int cbm_sqlite_prepare_table(sqlite3 **db, const char *prefix, const char *source,
                                    uint32_t len, const char *suffix, int *error_offset) {
    size_t prefix_len = strlen(prefix);
    size_t suffix_len = strlen(suffix);
    if (error_offset)
        *error_offset = -1;
    if (!len || len > INT_MAX - prefix_len - suffix_len || memchr(source, '\0', len))
        return SQLITE_MISUSE;
    if (!*db) {
        int rc = sqlite3_open_v2(":memory:", db,
                                 SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MEMORY |
                                     SQLITE_OPEN_NOMUTEX,
                                 NULL);
        if (rc != SQLITE_OK) {
            sqlite3_close(*db);
            *db = NULL;
            return rc;
        }
        (void)sqlite3_db_config(*db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, NULL);
    }
    size_t sql_len = prefix_len + len + suffix_len;
    char *sql = cbm_alloc(CBM_MEM_CLASS_EXTRACT, sql_len + 1);
    if (!sql)
        return SQLITE_NOMEM;
    memcpy(sql, prefix, prefix_len);
    memcpy(sql + prefix_len, source, len);
    memcpy(sql + prefix_len + len, suffix, suffix_len + 1);
    sqlite3_stmt *statement = NULL;
    const char *tail = NULL;
    /* Prepare only this fixed CREATE TABLE shell. No user statement or
     * default function is executed, and no table is created. */
    int rc = sqlite3_prepare_v3(*db, sql, (int)sql_len, SQLITE_PREPARE_NO_VTAB, &statement, &tail);
    int offset = sqlite3_error_offset(*db);
    if (error_offset && offset >= (int)prefix_len && (size_t)offset < prefix_len + len)
        *error_offset = offset - (int)prefix_len;
    if (rc == SQLITE_OK && (!statement || tail != sql + sql_len))
        rc = SQLITE_MISUSE;
    sqlite3_finalize(statement);
    cbm_free(CBM_MEM_CLASS_EXTRACT, sql);
    return rc;
}

static int cbm_sqlite_prepare_default(sqlite3 **db, const char *source, uint32_t len, bool column,
                                      int *error_offset) {
    return cbm_sqlite_prepare_table(
        db, column ? "CREATE TABLE cbm_default(" : "CREATE TABLE cbm_default(x DEFAULT ", source,
        len, ")", error_offset);
}

static char *cbm_sqlite_index_name(CBMExtractCtx *ctx, CBMSQLiteScan *scan) {
    CBMSQLiteToken name;
    if (!cbm_sqlite_identifier(scan, &name) || cbm_sqlite_name_is_keyword(ctx->source, name))
        return NULL;
    return cbm_sql_identifier_key(ctx->arena, ctx->source + name.start, name.end - name.start);
}

typedef struct {
    TSNode table;
    CBMHashTable *columns;
} CBMSQLiteSchemaObject;

static char *cbm_sqlite_node_key(CBMExtractCtx *ctx, TSNode name) {
    if (ts_node_is_null(name))
        return NULL;
    uint32_t from = ts_node_start_byte(name), to = ts_node_end_byte(name);
    return cbm_sql_identifier_key(ctx->arena, ctx->source + from, to - from);
}

static bool cbm_sqlite_record_column(CBMSQLiteSchemaObject *object, const char *key) {
    if (!key || cbm_ht_has(object->columns, key))
        return false;
    cbm_ht_set(object->columns, key, object);
    return cbm_ht_has(object->columns, key);
}

static bool cbm_sqlite_index_columns(CBMExtractCtx *ctx, CBMSQLiteSchemaObject *object) {
    if (object->columns)
        return true;
    TSNode definitions = cbm_find_child_by_kind(object->table, "column_definitions");
    if (ts_node_is_null(definitions))
        return false;
    object->columns = cbm_ht_create(0);
    if (!object->columns)
        return false;
    for (uint32_t i = 0; i < ts_node_named_child_count(definitions); ++i) {
        TSNode column = ts_node_named_child(definitions, i);
        if (strcmp(ts_node_type(column), "column_definition") != 0)
            continue;
        TSNode name = ts_node_child_by_field_name(column, "name", 4);
        if (!cbm_sqlite_record_column(object, cbm_sqlite_node_key(ctx, name)))
            return false;
    }
    return true;
}

/* shortcut: bind only declared columns in an empty, earlier table until
 * constraints, expressions and mutable data can be evaluated. */
static const char *cbm_sqlite_bare_index(CBMExtractCtx *ctx, CBMSQLiteScan scan,
                                         CBMHashTable *objects, sqlite3 *db) {
    (void)cbm_sqlite_take(&scan, "UNIQUE");
    if (!db || !cbm_sqlite_take(&scan, "INDEX"))
        return NULL;
    const char *index = cbm_sqlite_index_name(ctx, &scan);
    if (!index || !index[0] || strncmp(index, "sqlite_", 7) == 0 || !cbm_sqlite_take(&scan, "ON"))
        return NULL;
    const char *target = cbm_sqlite_index_name(ctx, &scan);
    CBMSQLiteSchemaObject *object = target ? cbm_ht_get(objects, target) : NULL;
    if (!object || ts_node_is_null(object->table) || scan.token.kind != '(' ||
        !cbm_sqlite_index_columns(ctx, object))
        return NULL;
    const int limit = sqlite3_limit(db, SQLITE_LIMIT_COLUMN, -1);
    int count = 0;
    do {
        cbm_sqlite_next(&scan);
        const char *key = cbm_sqlite_index_name(ctx, &scan);
        if (!key || ++count > limit || !cbm_ht_has(object->columns, key))
            return NULL;
        (void)(cbm_sqlite_take(&scan, "ASC") || cbm_sqlite_take(&scan, "DESC"));
    } while (scan.token.kind == ',');
    if (scan.token.kind != ')')
        return NULL;
    cbm_sqlite_next(&scan);
    return !scan.token.kind && scan.token.start == scan.len ? index : NULL;
}

enum {
    CBM_SQLITE_MAX_REPLAY_BYTES = CBM_SQLITE_MIGRATION_MAX_FILE_BYTES,
    CBM_SQLITE_REPLAY_BUDGET = 1000,
};

static bool cbm_sqlite_take_foreign_keys_pragma(CBMSQLiteScan *scan) {
    if (!cbm_sqlite_take(scan, "PRAGMA"))
        return false;
    if (cbm_sqlite_take(scan, "MAIN")) {
        if (scan->token.kind != '.')
            return false;
        cbm_sqlite_next(scan);
    }
    if (!cbm_sqlite_take(scan, "FOREIGN_KEYS") ||
        (scan->token.kind != '=' && scan->token.kind != '('))
        return false;
    bool parentheses = scan->token.kind == '(';
    cbm_sqlite_next(scan);
    CBMSQLiteScan value = *scan;
    if (value.token.kind == 'q' || value.token.kind == 's') {
        value.token.kind = 'w';
        ++value.token.start;
        --value.token.end;
    }
    if (!cbm_sqlite_is(&value, "ON") && !cbm_sqlite_is(&value, "TRUE") &&
        !cbm_sqlite_is(&value, "YES") && !cbm_sqlite_is(&value, "1"))
        return false;
    cbm_sqlite_next(scan);
    if (parentheses) {
        if (scan->token.kind != ')')
            return false;
        cbm_sqlite_next(scan);
    }
    if (scan->token.kind != ';')
        return false;
    cbm_sqlite_next(scan);
    return true;
}

static bool cbm_sqlite_take_begin(CBMSQLiteScan *scan) {
    if (!cbm_sqlite_take(scan, "BEGIN"))
        return false;
    (void)(cbm_sqlite_take(scan, "DEFERRED") || cbm_sqlite_take(scan, "IMMEDIATE") ||
           cbm_sqlite_take(scan, "EXCLUSIVE"));
    (void)cbm_sqlite_take(scan, "TRANSACTION");
    if (scan->token.kind != ';')
        return false;
    cbm_sqlite_next(scan);
    return true;
}

/* The replay guard checks every tuple against the original source. */
static bool cbm_sqlite_keep_replay_values(const char *source, uint32_t length) {
    if (length > CBM_SQLITE_MAX_REPLAY_BYTES)
        return false;
    CBMSQLiteScan scan = {.source = source, .len = length};
    cbm_sqlite_next(&scan);
    return cbm_sqlite_take_foreign_keys_pragma(&scan) &&
           (cbm_sqlite_is(&scan, "CREATE") || cbm_sqlite_take_begin(&scan));
}

typedef struct {
    const char *table;
    const char *dropped_column;
    bool changes_existing_column;
} CBMSQLiteReplayAlter;

// sqlite3_set_authorizer requires void * for the callback context.
// cppcheck-suppress constParameterCallback
static int cbm_sqlite_replay_authorizer(void *userdata, int action, const char *arg,
                                        const char *detail, const char *database,
                                        const char *scope) {
    const CBMSQLiteReplayAlter *alter = userdata;
    if (scope)
        return SQLITE_DENY;
    if (action == SQLITE_ALTER_TABLE)
        return alter && arg && strcmp(arg, "main") == 0 && detail &&
                       sqlite3_stricmp(alter->table, detail) == 0 &&
                       ((!database && !alter->dropped_column) ||
                        (database && alter->dropped_column &&
                         sqlite3_stricmp(database, alter->dropped_column) == 0))
                   ? SQLITE_OK
                   : SQLITE_DENY;
    if (database && strcmp(database, "main") != 0) {
        /* SQLite reparses both catalogs when changing an existing column. */
        return alter && alter->changes_existing_column && strcmp(database, "temp") == 0 && arg &&
                       strcmp(arg, "sqlite_temp_master") == 0 &&
                       (action == SQLITE_READ ||
                        (action == SQLITE_UPDATE && detail && strcmp(detail, "sql") == 0))
                   ? SQLITE_OK
                   : SQLITE_DENY;
    }
    switch (action) {
    case SQLITE_TRANSACTION:
    case SQLITE_CREATE_TABLE:
    case SQLITE_CREATE_INDEX:
    case SQLITE_REINDEX: /* `CREATE INDEX` compiles an internal refill. */
    case SQLITE_INSERT:
    case SQLITE_READ:
    case SQLITE_SELECT: /* SQLite compiles multiple literal rows as an internal SELECT. */
        return SQLITE_OK;
    case SQLITE_PRAGMA:
        /* The closed replay loop issues this fixed check after COMMIT. */
        return arg && strcmp(arg, "foreign_key_check") == 0 && !detail ? SQLITE_OK : SQLITE_DENY;
    case SQLITE_UPDATE:
        return arg && strcmp(arg, "sqlite_master") == 0 ? SQLITE_OK : SQLITE_DENY;
    case SQLITE_FUNCTION:
        if (!alter || !detail)
            return SQLITE_DENY;
        if (!alter->changes_existing_column)
            return strcmp(detail, "printf") == 0 || strcmp(detail, "substr") == 0 ||
                           strcmp(detail, "length") == 0
                       ? SQLITE_OK
                       : SQLITE_DENY;
        return strcmp(detail, "like") == 0 || strcmp(detail, "sqlite_rename_test") == 0 ||
                       strcmp(detail, "sqlite_rename_quotefix") == 0 ||
                       strcmp(detail, "sqlite_rename_column") == 0 ||
                       strcmp(detail, "sqlite_drop_column") == 0
                   ? SQLITE_OK
                   : SQLITE_DENY;
    default:
        return SQLITE_DENY;
    }
}

static int cbm_sqlite_replay_progress(void *budget) {
    int *remaining = budget;
    return --*remaining <= 0;
}

static bool cbm_sqlite_replay_step(sqlite3 *db, const char *sql, int size) {
    sqlite3_stmt *statement = NULL;
    const char *tail = NULL;
    int rc = sqlite3_prepare_v3(db, sql, size, SQLITE_PREPARE_NO_VTAB, &statement, &tail);
    bool succeeded = rc == SQLITE_OK && statement && tail == sql + size &&
                     sqlite3_bind_parameter_count(statement) == 0 &&
                     sqlite3_step(statement) == SQLITE_DONE;
    sqlite3_finalize(statement);
    return succeeded;
}

static bool cbm_sqlite_replay_open(sqlite3 **db, int *budget) {
    if (sqlite3_open_v2(":memory:", db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MEMORY |
                            SQLITE_OPEN_NOMUTEX,
                        NULL) != SQLITE_OK ||
        sqlite3_db_config(*db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, NULL) != SQLITE_OK ||
        sqlite3_db_config(*db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, NULL) != SQLITE_OK ||
        sqlite3_db_config(*db, SQLITE_DBCONFIG_DEFENSIVE, 1, NULL) != SQLITE_OK ||
        sqlite3_db_config(*db, SQLITE_DBCONFIG_ENABLE_FKEY, 1, NULL) != SQLITE_OK ||
        sqlite3_set_authorizer(*db, cbm_sqlite_replay_authorizer, NULL) != SQLITE_OK)
        return false;
    (void)sqlite3_limit(*db, SQLITE_LIMIT_ATTACHED, 0);
    sqlite3_progress_handler(*db, 1024, cbm_sqlite_replay_progress, budget);
    return true;
}

static bool cbm_sqlite_replay_column_alter(CBMExtractCtx *ctx, sqlite3 *db, TSNode alter,
                                           CBMHashTable *objects, bool add_only) {
    TSNode object = cbm_find_child_by_kind(alter, "object_reference");
    if (ts_node_is_null(object))
        return false;
    CBMSQLColumnAlter change = cbm_sql_column_alter(ctx, alter, object);
    if (add_only && !ts_node_is_null(change.old_name))
        return false;
    const char *old_key = cbm_sqlite_node_key(ctx, change.old_name);
    const char *new_key = cbm_sqlite_node_key(ctx, change.new_name);
    if ((!old_key && !new_key) || (!old_key && !ts_node_is_null(change.old_name)) ||
        (!new_key && !ts_node_is_null(change.new_name)))
        return false;
    const char *target = cbm_sqlite_node_key(ctx, ts_node_child_by_field_name(object, "name", 4));
    CBMSQLiteSchemaObject *table = target ? cbm_ht_get(objects, target) : NULL;
    if (!table || ts_node_is_null(table->table) || !cbm_sqlite_index_columns(ctx, table) ||
        (old_key && !cbm_ht_has(table->columns, old_key)))
        return false;
    CBMSQLiteReplayAlter permission = {.table = target,
                                       .dropped_column = new_key ? NULL : old_key,
                                       .changes_existing_column = old_key != NULL};
    if (sqlite3_set_authorizer(db, cbm_sqlite_replay_authorizer, &permission) != SQLITE_OK)
        return false;
    uint32_t from = ts_node_start_byte(alter), to = ts_node_end_byte(alter);
    bool applied = cbm_sqlite_replay_step(db, ctx->source + from, (int)(to - from));
    if (sqlite3_set_authorizer(db, cbm_sqlite_replay_authorizer, NULL) != SQLITE_OK || !applied)
        return false;
    if (old_key)
        cbm_ht_delete(table->columns, old_key);
    return !new_key || cbm_sqlite_record_column(table, new_key);
}

static bool cbm_sqlite_replay_table_defaults(CBMSQLiteScan scan) {
    for (; scan.token.kind; cbm_sqlite_next(&scan)) {
        if (scan.token.kind == '\x01')
            return false;
        if (cbm_sqlite_is(&scan, "GENERATED") || cbm_sqlite_is(&scan, "AS"))
            return false;
        if (!cbm_sqlite_take(&scan, "DEFAULT"))
            continue;
        if (cbm_sqlite_is(&scan, "NULL") ||
            (scan.token.kind == 's' && scan.source[scan.token.start] == '\''))
            continue;
        if (scan.token.kind == '+' || scan.token.kind == '-')
            cbm_sqlite_next(&scan);
        if (!isdigit((unsigned char)scan.source[scan.token.start]) && scan.token.kind != '.')
            return false;
    }
    return true;
}

static TSNode cbm_sqlite_next_named(TSNode node) {
    if (ts_node_is_null(node))
        return node;
    do {
        node = ts_node_next_named_sibling(node);
    } while (!ts_node_is_null(node) && ts_node_is_extra(node));
    return node;
}

static TSNode cbm_sqlite_prev_token(TSNode node) {
    do {
        node = ts_node_prev_sibling(node);
    } while (!ts_node_is_null(node) && ts_node_is_extra(node));
    return node;
}

static bool cbm_sqlite_node_is(TSNode node, const char *kind) {
    return !ts_node_is_null(node) && strcmp(ts_node_type(node), kind) == 0;
}

/* Match the original spelling of an incomplete table constraint, including
 * when the recovery view has erased CONSTRAINT and its name. */
static bool cbm_sqlite_fk_without_parent(TSNode comma, TSNode columns, const char *source,
                                         uint32_t length, uint32_t *start, uint32_t *end) {
    if (!cbm_sqlite_node_is(comma, ",") || !cbm_sqlite_node_is(columns, "ordered_columns"))
        return false;
    CBMSQLiteScan scan = {.source = source, .len = length, .at = ts_node_end_byte(comma)};
    cbm_sqlite_next(&scan);
    *start = scan.token.start;
    CBMSQLiteToken name;
    if (!cbm_sqlite_take(&scan, "CONSTRAINT") || !cbm_sqlite_identifier(&scan, &name) ||
        !cbm_sqlite_take(&scan, "FOREIGN") || !cbm_sqlite_take(&scan, "KEY"))
        return false;
    if (scan.token.kind != '(') {
        CBMSQLiteToken index;
        if (!cbm_sqlite_identifier(&scan, &index))
            return false;
    }
    if (scan.token.kind != '(' || scan.token.start != ts_node_start_byte(columns))
        return false;

    scan.at = ts_node_end_byte(columns);
    cbm_sqlite_next(&scan);
    if (scan.token.kind == ',') {
        cbm_sqlite_next(&scan);
        if (!cbm_sqlite_is(&scan, "UNIQUE") && !cbm_sqlite_is(&scan, "CHECK"))
            return false;
        *end = name.end;
        return true;
    }
    if (scan.token.kind != ')')
        return false;
    cbm_sqlite_next(&scan);
    if (cbm_sqlite_take(&scan, "WITHOUT")) {
        if (!cbm_sqlite_take(&scan, "ROWID"))
            return false;
    } else {
        (void)cbm_sqlite_take(&scan, "STRICT");
    }
    if (scan.token.kind != ';' && scan.token.kind) {
        if (!cbm_sqlite_take(&scan, "CREATE") || !cbm_sqlite_take(&scan, "TABLE"))
            return false;
        CBMSQLiteToken next_table;
        if (!cbm_sqlite_identifier(&scan, &next_table) || scan.token.kind != '(')
            return false;
    }
    *end = name.end;
    return true;
}

typedef struct {
    uint32_t start, end, tail_start, tail_end;
} CBMSQLiteBracketEdit;

typedef struct {
    char *source;
    CBMSQLiteBracketEdit *edits;
    size_t count;
} CBMSQLiteBracketProjection;

static bool cbm_sqlite_cursor_next(TSTreeCursor *cursor, bool descend) {
    if (descend && ts_tree_cursor_goto_first_child(cursor))
        return true;
    while (!ts_tree_cursor_goto_next_sibling(cursor)) {
        if (!ts_tree_cursor_goto_parent(cursor))
            return false;
    }
    return true;
}

static TSNode cbm_sqlite_next_parse_error(TSTreeCursor *cursor, bool descend) {
    while (cbm_sqlite_cursor_next(cursor, descend)) {
        TSNode node = ts_tree_cursor_current_node(cursor);
        if (ts_node_is_error(node))
            return node;
        descend = ts_node_has_error(node);
    }
    return (TSNode){0};
}

static bool cbm_sqlite_long_bracket(CBMSQLiteToken token, const char *source) {
    if (token.kind != 'q' || source[token.start] != '[' || token.end - token.start < 18)
        return false;
    unsigned inner_brackets = 0;
    for (uint32_t i = token.start + 1; i + 1 < token.end; i++) {
        char ch = source[i];
        /* These can hide a list's delimiter inside a literal or comment. */
        if (ch == '\'' || ch == '"' || ch == '`' || ch == '$' ||
            (ch == '-' && source[i + 1] == '-') || (ch == '/' && source[i + 1] == '*'))
            return false;
        inner_brackets += ch == '[';
    }
    return inner_brackets >= 16;
}

static CBMSQLiteBracketProjection cbm_sqlite_bracket_projection(TSNode raw, const char *source,
                                                                const char *view, uint32_t len) {
    CBMSQLiteBracketProjection projection = {0};
    if (memchr(source, '\0', len))
        return projection;
    TSTreeCursor errors = ts_tree_cursor_new(raw);
    TSNode error = ts_node_is_error(raw) ? raw : cbm_sqlite_next_parse_error(&errors, true);
    if (ts_node_is_null(error)) {
        ts_tree_cursor_delete(&errors);
        return projection;
    }
    CBMSQLiteScan scan = {.source = source, .len = len, .bracket_recovery = true};
    CBMSQLiteToken qualifier = {0}, dot = {0};
    size_t capacity = 0;
    bool failed = false;
    for (cbm_sqlite_next(&scan); scan.token.kind; cbm_sqlite_next(&scan)) {
        CBMSQLiteToken tail = scan.token;
        if (tail.kind == '\x01') {
            failed = true;
            break;
        }
        if (dot.kind == '.' &&
            (tail.kind == '*' || (tail.kind == 'q' && source[tail.start] == '[')) &&
            cbm_sqlite_long_bracket(qualifier, source)) {
            while (!ts_node_is_null(error) && ts_node_end_byte(error) <= qualifier.start)
                error = cbm_sqlite_next_parse_error(&errors, false);
            if (!ts_node_is_null(error) && ts_node_start_byte(error) < tail.end &&
                memcmp(source + qualifier.start, view + qualifier.start,
                       tail.end - qualifier.start) == 0) {
                if (projection.count == capacity) {
                    size_t next = capacity ? capacity * 2 : 8;
                    CBMSQLiteBracketEdit *edits =
                        next <= SIZE_MAX / sizeof(*edits)
                            ? cbm_realloc(CBM_MEM_CLASS_EXTRACT, projection.edits,
                                          next * sizeof(*edits))
                            : NULL;
                    if (!edits) {
                        failed = true;
                        break;
                    }
                    projection.edits = edits;
                    capacity = next;
                }
                projection.edits[projection.count++] =
                    (CBMSQLiteBracketEdit){qualifier.start, qualifier.end, tail.start, tail.end};
            }
        }
        qualifier = dot;
        dot = tail;
    }
    ts_tree_cursor_delete(&errors);

    if (!failed && projection.count) {
        projection.source = cbm_alloc(CBM_MEM_CLASS_EXTRACT, (size_t)len + 1);
        if (projection.source) {
            memcpy(projection.source, view, len);
            projection.source[len] = '\0';
            for (size_t i = 0; i < projection.count; i++) {
                CBMSQLiteBracketEdit edit = projection.edits[i];
                for (uint32_t at = edit.start + 1; at + 1 < edit.end; at++) {
                    if (projection.source[at] == '[')
                        projection.source[at] = '_';
                }
            }
            return projection;
        }
    }
    cbm_free(CBM_MEM_CLASS_EXTRACT, projection.edits);
    return (CBMSQLiteBracketProjection){0};
}

static bool cbm_sqlite_bracket_projection_valid(TSNode root,
                                                const CBMSQLiteBracketProjection *projection) {
    if (ts_node_has_error(root))
        return false;
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    size_t matched = 0;
    do {
        CBMSQLiteBracketEdit edit = projection->edits[matched];
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (ts_node_start_byte(node) > edit.start)
            break;
        bool field = projection->source[edit.tail_start] == '[';
        if (ts_node_end_byte(node) != edit.tail_end ||
            !cbm_sqlite_node_is(node, field ? "field" : "all_fields"))
            continue;
        TSNode qualifier = cbm_find_child_by_kind(node, "object_reference");
        TSNode name = ts_node_child_by_field_name(qualifier, "name", 4);
        if (!cbm_sqlite_node_is(name, "identifier") || ts_node_start_byte(name) != edit.start ||
            ts_node_end_byte(name) != edit.end)
            continue;
        if (field) {
            TSNode column = ts_node_child_by_field_name(node, "name", 4);
            if (!cbm_sqlite_node_is(column, "identifier") ||
                ts_node_start_byte(column) != edit.tail_start ||
                ts_node_end_byte(column) != edit.tail_end)
                continue;
        }
        matched++;
    } while (matched < projection->count && cbm_sqlite_cursor_next(&cursor, true));
    ts_tree_cursor_delete(&cursor);
    return matched == projection->count;
}

static bool cbm_sqlite_replay_literal(TSNode node, const char *source) {
    if (!cbm_sqlite_node_is(node, "literal"))
        return false;
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    CBMSQLiteScan scan = {.source = source, .len = end, .at = start};
    cbm_sqlite_next(&scan);
    if (cbm_sqlite_take(&scan, "NULL"))
        return scan.token.start == end;
    if (source[start] == '\'' && scan.token.kind == 's')
        return scan.token.start == start && scan.token.end == end;
    const char *digits = source + start;
    if (*digits == '+' || *digits == '-')
        ++digits;
    if (digits >= source + end || (!isdigit((unsigned char)*digits) && *digits != '.'))
        return false;
    for (; digits < source + end; ++digits) {
        if (!strchr("0123456789abcdefABCDEFxX+-. _", (unsigned char)*digits))
            return false;
    }
    return true;
}

static bool cbm_sqlite_name_matches(TSNode name, const char *source, const char *text,
                                    uint32_t len);

static bool cbm_sqlite_replay_insert(sqlite3 *db, TSNode op, CBMSQLiteScan scan) {
    uint32_t from = ts_node_start_byte(op), to = ts_node_end_byte(op);
    if (!cbm_sqlite_take(&scan, "INSERT") || !cbm_sqlite_take(&scan, "INTO"))
        return false;
    CBMSQLiteToken identifier, schema = {0};
    if (!cbm_sqlite_object_name(&scan, &identifier, &schema) ||
        (scan.token.kind != '(' && !cbm_sqlite_is(&scan, "VALUES")))
        return false;
    uint32_t first = identifier.start + (identifier.kind == 'q');
    if (identifier.end - first >= 7 && sqlite3_strnicmp(scan.source + first, "sqlite_", 7) == 0)
        return false;
    TSNode node = ts_node_named_child(op, 0);
    while (ts_node_is_extra(node))
        node = cbm_sqlite_next_named(node);
    if (!cbm_sqlite_node_is(node, "keyword_insert"))
        return false;
    node = cbm_sqlite_next_named(node);
    if (!cbm_sqlite_node_is(node, "keyword_into"))
        return false;
    node = cbm_sqlite_next_named(node);
    if (!cbm_sqlite_node_is(node, "object_reference"))
        return false;
    TSNode name = ts_node_child_by_field_name(node, "name", 4);
    TSNode qualifier = ts_node_child_by_field_name(node, "schema", 6);
    if (ts_node_is_null(name) || ts_node_start_byte(name) != identifier.start ||
        ts_node_end_byte(name) != identifier.end ||
        ts_node_start_byte(node) != (schema.kind ? schema.start : identifier.start) ||
        ts_node_end_byte(node) != identifier.end ||
        (schema.kind ? (ts_node_start_byte(qualifier) != schema.start ||
                        ts_node_end_byte(qualifier) != schema.end ||
                        !cbm_sqlite_name_matches(qualifier, scan.source, "main", 4))
                     : !ts_node_is_null(qualifier)))
        return false;
    node = cbm_sqlite_next_named(node);
    if (cbm_sqlite_node_is(node, "list")) {
        for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
            TSNode column = ts_node_named_child(node, i);
            if (!ts_node_is_extra(column) && !cbm_sqlite_node_is(column, "column"))
                return false;
        }
        node = cbm_sqlite_next_named(node);
    }
    if (!cbm_sqlite_node_is(node, "keyword_values"))
        return false;
    enum { MAX_REPLAY_VALUES = 128 };
    int rows = 0, values = 0;
    for (node = cbm_sqlite_next_named(node); !ts_node_is_null(node);
         node = cbm_sqlite_next_named(node)) {
        if (!cbm_sqlite_node_is(node, "list"))
            return false;
        ++rows;
        for (uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
            TSNode value = ts_node_named_child(node, i);
            if (!ts_node_is_extra(value) &&
                (++values > MAX_REPLAY_VALUES || !cbm_sqlite_replay_literal(value, scan.source)))
                return false;
        }
    }
    if (!rows || !values)
        return false;
    return cbm_sqlite_replay_step(db, scan.source + from, (int)(to - from)) &&
           sqlite3_changes64(db) == rows;
}

enum { CBM_SQLITE_MIGRATION_MAX_TABLES = 32 };

typedef struct {
    CBMSQLiteMigrationSpan name, primary_key;
} CBMSQLiteMigrationTable;

typedef struct {
    const CBMSQLiteMigrationInput *files;
    CBMSQLiteMigrationTable tables[CBM_SQLITE_MIGRATION_MAX_TABLES];
    CBMSQLiteMigrationFK proofs[CBM_SQLITE_MIGRATION_MAX_PROOFS];
    uint32_t table_count, proof_count;
} CBMSQLiteMigrationCatalog;

static CBMSQLiteMigrationSpan cbm_sqlite_migration_span(uint32_t file, TSNode node) {
    return (CBMSQLiteMigrationSpan){file, ts_node_start_byte(node), ts_node_end_byte(node)};
}

static bool cbm_sqlite_migration_name(CBMSQLiteScan scan, TSNode node) {
    if (!cbm_sqlite_node_is(node, "identifier"))
        return false;
    scan.at = ts_node_start_byte(node);
    cbm_sqlite_next(&scan);
    CBMSQLiteToken name;
    return scan.token.kind == 'w' && cbm_sqlite_identifier(&scan, &name) &&
           name.start == ts_node_start_byte(node) && name.end == ts_node_end_byte(node);
}

static bool cbm_sqlite_migration_same_name(const CBMSQLiteMigrationCatalog *catalog,
                                           CBMSQLiteMigrationSpan left,
                                           CBMSQLiteMigrationSpan right) {
    uint32_t length = left.end - left.start;
    return length && length == right.end - right.start &&
           sqlite3_strnicmp(catalog->files[left.file_index].source + left.start,
                            catalog->files[right.file_index].source + right.start,
                            (int)length) == 0;
}

static const CBMSQLiteMigrationTable *cbm_sqlite_migration_find_table(
    const CBMSQLiteMigrationCatalog *catalog, CBMSQLiteMigrationSpan name) {
    for (uint32_t i = 0; i < catalog->table_count; ++i) {
        if (cbm_sqlite_migration_same_name(catalog, catalog->tables[i].name, name))
            return &catalog->tables[i];
    }
    return NULL;
}

static bool cbm_sqlite_migration_record_fk(CBMSQLiteMigrationCatalog *catalog, CBMSQLiteScan scan,
                                           TSNode reference, CBMSQLiteMigrationSpan table,
                                           CBMSQLiteMigrationSpan column) {
    TSNode object = cbm_sqlite_next_named(reference);
    TSNode name = ts_node_child_by_field_name(object, "name", 4);
    if (!cbm_sqlite_node_is(object, "object_reference") ||
        ts_node_start_byte(object) != ts_node_start_byte(name) ||
        ts_node_end_byte(object) != ts_node_end_byte(name) ||
        !cbm_sqlite_migration_name(scan, name))
        return false;
    CBMSQLiteMigrationSpan site = cbm_sqlite_migration_span(table.file_index, name);
    const CBMSQLiteMigrationTable *parent = cbm_sqlite_migration_find_table(catalog, site);
    if (!parent || parent->primary_key.start == parent->primary_key.end)
        return false;
    scan.at = site.end;
    cbm_sqlite_next(&scan);
    bool implicit = scan.token.kind != '(';
    if (!implicit) {
        TSNode key = cbm_sqlite_next_named(object);
        cbm_sqlite_next(&scan);
        if (ts_node_start_byte(key) != scan.token.start || !cbm_sqlite_migration_name(scan, key))
            return false;
        site = cbm_sqlite_migration_span(table.file_index, key);
        scan.at = site.end;
        cbm_sqlite_next(&scan);
        if (scan.token.kind != ')' ||
            !cbm_sqlite_migration_same_name(catalog, parent->primary_key, site))
            return false;
    }
    if (parent->name.file_index == table.file_index)
        return true;
    if (catalog->proof_count == CBM_SQLITE_MIGRATION_MAX_PROOFS)
        return false;
    catalog->proofs[catalog->proof_count++] = (CBMSQLiteMigrationFK){
        .source_table = table,
        .source_column = column,
        .site = site,
        .target_table = parent->name,
        .target_column = parent->primary_key,
        .implicit = implicit,
    };
    return true;
}

static bool cbm_sqlite_migration_record_table(CBMSQLiteMigrationCatalog *catalog, uint32_t file,
                                              TSNode create, CBMSQLiteScan scan) {
    TSNode object = cbm_find_child_by_kind(create, "object_reference");
    TSNode name = ts_node_child_by_field_name(object, "name", 4);
    TSNode columns = cbm_find_child_by_kind(create, "column_definitions");
    CBMSQLiteToken table_token;
    if (catalog->table_count == CBM_SQLITE_MIGRATION_MAX_TABLES ||
        !cbm_sqlite_take(&scan, "CREATE") || !cbm_sqlite_take(&scan, "TABLE") ||
        scan.token.kind != 'w' || !cbm_sqlite_identifier(&scan, &table_token) ||
        !cbm_sqlite_node_is(name, "identifier") || scan.token.kind != '(' ||
        table_token.start != ts_node_start_byte(name) ||
        table_token.end != ts_node_end_byte(name) ||
        ts_node_start_byte(columns) != scan.token.start || !cbm_sqlite_replay_table_defaults(scan))
        return false;
    CBMSQLiteMigrationTable table = {.name = cbm_sqlite_migration_span(file, name)};
    if (cbm_sqlite_migration_find_table(catalog, table.name))
        return false;
    for (TSNode col = ts_node_named_child(columns, 0); !ts_node_is_null(col);
         col = cbm_sqlite_next_named(col)) {
        if (ts_node_is_extra(col))
            continue;
        TSNode local = ts_node_child_by_field_name(col, "name", 4);
        // shortcut: bind bare inline keys until replay can prove quoted and table constraints.
        if (!cbm_sqlite_node_is(col, "column_definition") ||
            !cbm_sqlite_migration_name(scan, local))
            return false;
        CBMSQLiteMigrationSpan column = cbm_sqlite_migration_span(file, local);
        for (TSNode item = cbm_sqlite_next_named(local); !ts_node_is_null(item);
             item = cbm_sqlite_next_named(item)) {
            if (cbm_sqlite_node_is(item, "keyword_primary")) {
                if (table.primary_key.end)
                    return false;
                table.primary_key = column;
            }
            if (cbm_sqlite_node_is(item, "keyword_references") &&
                !cbm_sqlite_migration_record_fk(catalog, scan, item, table.name, column))
                return false;
        }
    }
    catalog->tables[catalog->table_count++] = table;
    return true;
}

static TSNode cbm_sqlite_transaction_body(TSNode transaction) {
    TSNode child = cbm_sqlite_next_named(cbm_find_child_by_kind(transaction, "keyword_begin"));
    if (cbm_sqlite_node_is(child, "keyword_deferred") ||
        cbm_sqlite_node_is(child, "keyword_immediate") ||
        cbm_sqlite_node_is(child, "keyword_exclusive"))
        child = cbm_sqlite_next_named(child);
    if (cbm_sqlite_node_is(child, "keyword_transaction"))
        child = cbm_sqlite_next_named(child);
    return child;
}

static bool cbm_sqlite_migration_replay_file(sqlite3 *db, CBMSQLiteMigrationCatalog *catalog,
                                             uint32_t file, TSNode root) {
    const CBMSQLiteMigrationInput *input = &catalog->files[file];
    TSNode transaction = cbm_find_child_by_kind(root, "transaction");
    CBMSQLiteScan scan = {.source = input->source, .len = input->length};
    cbm_sqlite_next(&scan);
    if (ts_node_has_error(root) || ts_node_is_null(transaction) ||
        !cbm_sqlite_take_foreign_keys_pragma(&scan) ||
        scan.token.start != ts_node_start_byte(transaction) || !cbm_sqlite_take_begin(&scan) ||
        !cbm_sqlite_replay_step(db, "BEGIN", 5))
        return false;
    TSNode statement = cbm_sqlite_transaction_body(transaction);
    for (; cbm_sqlite_node_is(statement, "statement");
         statement = cbm_sqlite_next_named(statement)) {
        uint32_t from = ts_node_start_byte(statement), to = ts_node_end_byte(statement);
        if (scan.token.start != from || to <= from || to >= scan.len)
            return false;
        CBMSQLiteScan operation = scan;
        operation.len = to;
        TSNode insert = cbm_find_child_by_kind(statement, "insert");
        TSNode create = cbm_find_child_by_kind(statement, "create_table");
        if (!ts_node_is_null(insert)) {
            if (ts_node_start_byte(insert) != from || ts_node_end_byte(insert) != to ||
                !cbm_sqlite_replay_insert(db, insert, operation))
                return false;
        } else if (ts_node_is_null(create) || ts_node_start_byte(create) != from ||
                   ts_node_end_byte(create) != to ||
                   !cbm_sqlite_migration_record_table(catalog, file, create, operation) ||
                   !cbm_sqlite_replay_step(db, input->source + from, (int)(to - from))) {
            return false;
        }
        scan.at = to;
        cbm_sqlite_next(&scan);
        if (scan.token.kind != ';')
            return false;
        cbm_sqlite_next(&scan);
    }
    if (!cbm_sqlite_node_is(statement, "keyword_commit") ||
        scan.token.start != ts_node_start_byte(statement) || !cbm_sqlite_take(&scan, "COMMIT") ||
        scan.token.kind != ';')
        return false;
    cbm_sqlite_next(&scan);
    static const char check[] = "PRAGMA main.foreign_key_check";
    return scan.token.start == scan.len && !scan.token.kind &&
           cbm_sqlite_replay_step(db, "COMMIT", 6) && sqlite3_get_autocommit(db) &&
           cbm_sqlite_replay_step(db, check, (int)sizeof(check) - 1);
}

/* Creating the trigger records its definition without executing its body. */
static int cbm_sqlite_replay_trigger_authorizer(void *userdata, int action, const char *arg,
                                                const char *detail, const char *database,
                                                const char *scope) {
    (void)userdata;
    (void)detail;
    if (scope || !database || strcmp(database, "main") != 0)
        return SQLITE_DENY;
    return action == SQLITE_CREATE_TRIGGER ||
                   (action == SQLITE_INSERT && arg && strcmp(arg, "sqlite_master") == 0)
               ? SQLITE_OK
               : SQLITE_DENY;
}

static bool cbm_sqlite_replay_triggers(sqlite3 *db, CBMSQLiteScan scan, CBMSQLiteTrigger trigger) {
    if (sqlite3_set_authorizer(db, cbm_sqlite_replay_trigger_authorizer, NULL) != SQLITE_OK)
        return false;
    do {
        if (!cbm_sqlite_replay_step(db, scan.source + trigger.start,
                                    (int)(trigger.end - trigger.start)))
            return false;
        if (!scan.token.kind)
            return scan.token.start == scan.len;
    } while (cbm_sqlite_trigger(&scan, &trigger));
    return false;
}

static bool cbm_sqlite_has_trigger_columns(CBMExtractCtx *ctx) {
    const CBMUsageArray *usages = &ctx->result->usages;
    for (int i = 0; i < usages->count; ++i) {
        CBMUsageKind kind = usages->items[i].kind;
        if (cbm_usage_is_sql_trigger_column(kind))
            return true;
    }
    return false;
}

/* shortcut: require any prior schema to be declared by supported DDL in this file. */
static TSNode cbm_sqlite_verified_schema(CBMExtractCtx *ctx, bool *require_replay,
                                         TSNode *verified_top_level_alter) {
    TSNode none = {0};
    TSNode block = cbm_find_child_by_kind(ctx->root, "block");
    TSNode transaction = cbm_find_child_by_kind(ctx->root, "transaction");
    bool top_level = ts_node_is_null(block) && ts_node_is_null(transaction);
    *require_replay = false;
    *verified_top_level_alter = none;
    if (top_level && ctx->source_len > CBM_SQLITE_MAX_REPLAY_BYTES)
        return none;

    enum { MAX_SCHEMA_BYTES = 1024 * 1024, MAX_SCHEMA_STATEMENTS = 128 };
    uint32_t length = (uint32_t)ctx->source_len;
    CBMSQLiteScan scan = {.source = ctx->source, .len = length};
    cbm_sqlite_next(&scan);
    bool fk_pragma = cbm_sqlite_is(&scan, "PRAGMA");
    bool fk_enforced = fk_pragma && cbm_sqlite_take_foreign_keys_pragma(&scan);
    *require_replay = !top_level && fk_enforced;

    if (length > MAX_SCHEMA_BYTES || memchr(ctx->source, '\0', length) ||
        memchr(ctx->source, '\v', length) || ts_node_has_error(ctx->root) ||
        (fk_pragma && !fk_enforced))
        return none;

    if (*require_replay && !ts_node_is_null(transaction) &&
        (ts_node_is_null(block) || ts_node_start_byte(transaction) < ts_node_start_byte(block)))
        block = transaction;
    if (top_level ? !fk_enforced || !cbm_sqlite_has_trigger_columns(ctx) : ts_node_is_null(block))
        return none;

    const uint32_t start = top_level ? 0 : ts_node_start_byte(block);
    const uint32_t end = top_level ? 0 : ts_node_end_byte(block);
    bool prefix = !top_level && *require_replay && scan.token.start < start;
    if (!top_level &&
        ((!prefix && (scan.token.start != start || !cbm_sqlite_take_begin(&scan))) ||
         (!fk_pragma && !cbm_sqlite_dialect_evidence(ctx->source + start, (int)(end - start)))))
        return none;

    bool replay = top_level || prefix || cbm_sqlite_node_is(block, "transaction");
    for (TSNode stmt = replay ? none : ts_node_named_child(block, 0);
         !replay && !ts_node_is_null(stmt); stmt = ts_node_next_named_sibling(stmt)) {
        if (cbm_sqlite_node_is(stmt, "statement") &&
            (!ts_node_is_null(cbm_find_child_by_kind(stmt, "insert")) ||
             !ts_node_is_null(cbm_find_child_by_kind(stmt, "alter_table")))) {
            replay = true;
            break;
        }
    }
    /* shortcut: replay bounded scripts with explicit FK enforcement and literal writes. */
    if (replay && (!fk_enforced || length > CBM_SQLITE_MAX_REPLAY_BYTES))
        return none;

    CBMHashTable *objects = cbm_ht_create(0);
    if (!objects)
        return none;
    CBMSQLiteSchemaObject declarations[MAX_SCHEMA_STATEMENTS] = {0};
    sqlite3 *db = NULL;
    int budget = CBM_SQLITE_REPLAY_BUDGET;
    if (replay && !cbm_sqlite_replay_open(&db, &budget)) {
        sqlite3_close(db);
        cbm_ht_free(objects);
        return none;
    }
    unsigned count = 0;
    bool valid = false, altered = false;
    TSNode body = top_level ? none : cbm_sqlite_transaction_body(block);
    TSNode child = (prefix || top_level) ? ts_node_named_child(ctx->root, 0) : body;
    if (prefix || top_level) {
        while (!ts_node_is_null(child) && ts_node_end_byte(child) <= scan.token.start)
            child = cbm_sqlite_next_named(child);
    } else if (replay && !cbm_sqlite_replay_step(db, "BEGIN", 5)) {
        child = none;
    }
    unsigned prefix_count = 0;
    TSNode last_alter = none;
    const char check[] = "PRAGMA main.foreign_key_check";
    for (; !ts_node_is_null(child); child = cbm_sqlite_next_named(child)) {
        /* Trigger compatibility can project the body to top-level statements.
         * Validate the original trigger DDL in the isolated schema instead. */
        CBMSQLiteScan suffix = scan;
        CBMSQLiteTrigger trigger;
        if (top_level && !ts_node_is_null(last_alter) && cbm_sqlite_trigger(&suffix, &trigger)) {
            if (cbm_sqlite_replay_step(db, check, (int)sizeof(check) - 1) &&
                cbm_sqlite_replay_triggers(db, suffix, trigger))
                *verified_top_level_alter = last_alter;
            break;
        }
        if (prefix && ts_node_eq(child, block)) {
            if (scan.token.start != start || !cbm_sqlite_take_begin(&scan) ||
                !cbm_sqlite_replay_step(db, "BEGIN", 5) || ts_node_is_null(body))
                break;
            prefix_count = count;
            prefix = false;
            child = body;
        }
        if (cbm_sqlite_node_is(child, "keyword_end") ||
            cbm_sqlite_node_is(child, "keyword_commit")) {
            if (scan.token.start != ts_node_start_byte(child) ||
                !(cbm_sqlite_is(&scan, "END") || cbm_sqlite_is(&scan, "COMMIT")))
                break;
            uint32_t close = scan.token.end;
            cbm_sqlite_next(&scan);
            if (close < end && cbm_sqlite_is(&scan, "TRANSACTION")) {
                close = scan.token.end;
                cbm_sqlite_next(&scan);
            }
            if (close != end)
                break;
            if (scan.token.kind == ';')
                cbm_sqlite_next(&scan);
            valid = count > prefix_count && !scan.token.kind && scan.token.start == length &&
                    (!replay ||
                     (cbm_sqlite_replay_step(db, "COMMIT", 6) && sqlite3_get_autocommit(db)));
            if (valid && (altered || prefix_count))
                valid = cbm_sqlite_replay_step(db, check, (int)sizeof(check) - 1);
            break;
        }
        TSNode create = cbm_find_child_by_kind(child, "create_table");
        const bool table = !ts_node_is_null(create);
        if (!table)
            create = cbm_find_child_by_kind(child, "create_index");
        TSNode insert =
            replay && !prefix && !top_level ? cbm_find_child_by_kind(child, "insert") : none;
        TSNode alter = replay && !prefix ? cbm_find_child_by_kind(child, "alter_table") : none;
        TSNode operation = !ts_node_is_null(insert)  ? insert
                           : !ts_node_is_null(alter) ? alter
                                                     : create;
        uint32_t from = ts_node_start_byte(child), to = ts_node_end_byte(child);
        if (strcmp(ts_node_type(child), "statement") != 0 || ts_node_is_null(operation) ||
            ts_node_start_byte(operation) != from || ts_node_end_byte(operation) != to ||
            count == MAX_SCHEMA_STATEMENTS || scan.token.start != from)
            break;
        CBMSQLiteScan statement = scan;
        statement.len = to;
        const char *key = NULL;
        if (!ts_node_is_null(insert)) {
            if (!cbm_sqlite_replay_insert(db, insert, statement))
                break;
        } else if (!ts_node_is_null(alter)) {
            if (!cbm_sqlite_replay_column_alter(ctx, db, alter, objects, top_level))
                break;
            altered = true;
            last_alter = child;
        } else if (!cbm_sqlite_take(&statement, "CREATE")) {
            break;
        } else if (table) {
            CBMSQLiteToken name;
            if (!cbm_sqlite_take(&statement, "TABLE") ||
                !cbm_sqlite_identifier(&statement, &name) || statement.token.kind != '(')
                break;
            if (replay) {
                TSNode columns = cbm_find_child_by_kind(create, "column_definitions");
                if (ts_node_is_null(columns) ||
                    ts_node_start_byte(columns) != statement.token.start ||
                    !cbm_sqlite_replay_table_defaults(statement) ||
                    !cbm_sqlite_replay_step(db, ctx->source + from, (int)(to - from)))
                    break;
            } else if (cbm_sqlite_prepare_table(&db, "", ctx->source + from, to - from, "", NULL) !=
                       SQLITE_OK) {
                break;
            }
            key =
                cbm_sql_identifier_key(ctx->arena, ctx->source + name.start, name.end - name.start);
            declarations[count].table = create;
        } else {
            key = cbm_sqlite_bare_index(ctx, statement, objects, db);
            if (replay && key && !cbm_sqlite_replay_step(db, ctx->source + from, (int)(to - from)))
                break;
        }
        if (!ts_node_is_null(create)) {
            if (!key || cbm_ht_has(objects, key))
                break;
            cbm_ht_set(objects, key, &declarations[count]);
            if (!cbm_ht_has(objects, key))
                break;
        }
        ++count;
        scan.at = to;
        cbm_sqlite_next(&scan);
        if (scan.token.kind != ';')
            break;
        cbm_sqlite_next(&scan);
    }
    sqlite3_close(db);
    for (unsigned i = 0; i < count; ++i)
        cbm_ht_free(declarations[i].columns);
    cbm_ht_free(objects);
    return valid ? block : none;
}

static bool cbm_sqlite_strict_compat(TSNode table, TSNode definitions, const char *source,
                                     int source_len, sqlite3 **db, char *masked) {
    uint32_t start = ts_node_start_byte(definitions), end = ts_node_end_byte(definitions);
    if (end <= start + 2 || end > (uint32_t)source_len || source[start] != '(' ||
        source[end - 1] != ')' || ts_node_has_error(definitions))
        return false;

    CBMSQLiteScan scan = {.source = source, .len = (uint32_t)source_len, .at = end};
    cbm_sqlite_next(&scan);
    CBMSQLiteToken mask_first = scan.token, mask_last = scan.token;
    if (cbm_sqlite_take(&scan, "STRICT")) {
        if (scan.token.kind == ',') {
            mask_last = scan.token;
            cbm_sqlite_next(&scan);
            if (!cbm_sqlite_take(&scan, "WITHOUT") || !cbm_sqlite_take(&scan, "ROWID"))
                return false;
        }
    } else if (cbm_sqlite_take(&scan, "WITHOUT") && cbm_sqlite_take(&scan, "ROWID") &&
               scan.token.kind == ',') {
        mask_first = scan.token;
        cbm_sqlite_next(&scan);
        mask_last = scan.token;
        if (!cbm_sqlite_take(&scan, "STRICT"))
            return false;
    } else {
        return false;
    }
    if (scan.token.kind && scan.token.kind != ';')
        return false;
    if (masked && masked[mask_first.start] == ' ' && masked[mask_last.start] == ' ')
        return false;
    uint32_t statement_end = scan.token.end;
    uint32_t statement_start = ts_node_start_byte(table);
    scan.at = statement_start;
    cbm_sqlite_next(&scan);
    if (!cbm_sqlite_take(&scan, "CREATE"))
        return false;
    (void)(cbm_sqlite_take(&scan, "TEMP") || cbm_sqlite_take(&scan, "TEMPORARY"));
    if (!cbm_sqlite_take(&scan, "TABLE") ||
        cbm_sqlite_prepare_table(db, "", source + statement_start, statement_end - statement_start,
                                 "", NULL) != SQLITE_OK)
        return false;
    if (masked) {
        cbm_sqlite_mask(masked, mask_first.start, mask_first.end);
        cbm_sqlite_mask(masked, mask_last.start, mask_last.end);
    }
    return true;
}

static bool cbm_sqlite_strict_compat_source(TSNode root, const char *source, int source_len,
                                            char *masked) {
    sqlite3 *db = NULL;
    bool changed = false;
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    if (!ts_tree_cursor_goto_first_child(&cursor)) {
        ts_tree_cursor_delete(&cursor);
        return false;
    }
    do {
        TSNode statement = ts_tree_cursor_current_node(&cursor);
        if (strcmp(ts_node_type(statement), "statement") != 0)
            continue;
        TSNode table = ts_node_named_child(statement, 0);
        if (ts_node_is_null(table) || strcmp(ts_node_type(table), "create_table") != 0)
            continue;
        uint32_t children = ts_node_named_child_count(table);
        for (uint32_t j = 0; j < children; j++) {
            TSNode child = ts_node_named_child(table, j);
            if (strcmp(ts_node_type(child), "column_definitions") == 0) {
                changed |= cbm_sqlite_strict_compat(table, child, source, source_len, &db, masked);
                break;
            }
        }
    } while (ts_tree_cursor_goto_next_sibling(&cursor));
    ts_tree_cursor_delete(&cursor);
    sqlite3_close(db);
    return changed;
}

/* The complete original column list is validated before projecting a column. */
static bool cbm_sqlite_column_compat(const char *source, uint32_t start, uint32_t end,
                                     char *masked) {
    CBMSQLiteScan s = {.source = source, .len = end, .at = start, .line = 1};
    CBMSQLiteToken name, bare = {0}, autoincrement = {0};
    cbm_sqlite_next(&s);
    if (!cbm_sqlite_identifier(&s, &name) || cbm_sqlite_name_is_keyword(source, name))
        return false;
    int parens = 0;
    while (s.token.kind && s.token.kind != '\x01') {
        if (parens == 0 && cbm_sqlite_take(&s, "DEFAULT")) {
            CBMSQLiteToken value;
            CBMSQLiteScan candidate = s;
            /* SQLite accepts some keywords as default strings; preparing
             * the complete original column list validates their context. */
            bool grammar_literal = cbm_sqlite_is(&candidate, "NULL") ||
                                   cbm_sqlite_is(&candidate, "TRUE") ||
                                   cbm_sqlite_is(&candidate, "FALSE") ||
                                   cbm_sqlite_is(&candidate, "CURRENT_TIMESTAMP");
            if (!grammar_literal && candidate.token.kind == 'w' &&
                cbm_sqlite_identifier(&candidate, &value) &&
                (!candidate.token.kind || candidate.token.kind == 'w')) {
                bare = value;
                s = candidate;
                continue;
            }
        }
        if (parens == 0 && cbm_sqlite_is(&s, "AUTOINCREMENT"))
            autoincrement = s.token;
        if (s.token.kind == '(')
            parens++;
        else if (s.token.kind == ')' && --parens < 0)
            return false;
        cbm_sqlite_next(&s);
    }
    if (!bare.end && !autoincrement.end)
        return false;
    /* Bare SQLite defaults are strings, not field references. Keep
     * their spans; a following NOT NULL uses the existing projection. */
    if (bare.end)
        memset(masked + bare.start, '0', bare.end - bare.start);
    if (autoincrement.end)
        cbm_sqlite_mask(masked, autoincrement.start, autoincrement.end);
    return true;
}

static bool cbm_sqlite_fk_deferral(TSNode error, uint32_t definitions_end, const char *source,
                                   CBMSQLiteScan *clause) {
    TSNode parent = ts_node_parent(error);
    const char *parent_kind = ts_node_type(parent);
    bool inline_constraint = strcmp(parent_kind, "column_definition") == 0;
    if (!inline_constraint && strcmp(parent_kind, "column_definitions") != 0 &&
        strcmp(parent_kind, "constraints") != 0)
        return false;
    uint32_t start = ts_node_start_byte(error), end = ts_node_end_byte(error);
    TSNode wrapped = ts_node_named_child(error, 0);
    bool split = ts_node_named_child_count(error) == 1 && ts_node_start_byte(wrapped) == start &&
                 ts_node_end_byte(wrapped) == end &&
                 (strcmp(ts_node_type(wrapped), "column_definition") == 0 ||
                  strcmp(ts_node_type(wrapped), "constraint") == 0);
    TSNode owner = wrapped;
    if (split) {
        /* A comment between keywords can make the parser wrap the intact reference in ERROR. */
        start = end;
        end = definitions_end;
    } else {
        TSNode previous = ts_node_prev_sibling(error);
        while (!ts_node_is_null(previous) && ts_node_is_extra(previous))
            previous = ts_node_prev_sibling(previous);
        if (ts_node_is_null(previous) || strcmp(ts_node_type(previous), ",") == 0)
            return false;
        owner = inline_constraint ? parent : previous;
        if (strcmp(ts_node_type(owner), "constraints") == 0) {
            owner = ts_node_named_child(owner, ts_node_named_child_count(owner) - 1);
            while (!ts_node_is_null(owner) && ts_node_is_extra(owner))
                owner = ts_node_prev_named_sibling(owner);
        }
    }
    if (ts_node_is_null(owner))
        return false;
    bool column = strcmp(ts_node_type(owner), "column_definition") == 0;
    if (!column && strcmp(ts_node_type(owner), "constraint") != 0)
        return false;
    CBMSQLiteScan scan = {.source = source, .len = end, .at = start};
    cbm_sqlite_next(&scan);
    uint32_t first = scan.token.start;
    (void)cbm_sqlite_take(&scan, "NOT");
    if (!cbm_sqlite_take(&scan, "DEFERRABLE") ||
        (cbm_sqlite_take(&scan, "INITIALLY") && !cbm_sqlite_take(&scan, "DEFERRED") &&
         !cbm_sqlite_take(&scan, "IMMEDIATE")) ||
        (!split && scan.token.kind) ||
        (split && scan.token.kind != ',' && scan.token.kind != ')' &&
         !(column && scan.token.kind == 'w')))
        return false;
    uint32_t count = ts_node_named_child_count(owner);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_named_child(owner, i);
        if (ts_node_start_byte(child) >= start)
            break;
        if (strcmp(ts_node_type(child), "keyword_references") == 0) {
            *clause = (CBMSQLiteScan){.source = source, .len = scan.token.start, .at = first};
            return true;
        }
    }
    return false;
}

static bool cbm_sqlite_fk_constraint_name(TSNode error, uint32_t definitions_end,
                                          const char *source, CBMSQLiteScan *clause) {
    TSNode owner = ts_node_parent(error);
    const char *parent = ts_node_type(owner);
    uint32_t start = ts_node_start_byte(error);
    if (strcmp(parent, "constraint") == 0 &&
        cbm_sqlite_node_is(ts_node_named_child(owner, 0), "keyword_constraint")) {
        start = ts_node_start_byte(owner);
    } else if (strcmp(parent, "column_definition") != 0 &&
               strcmp(parent, "column_definitions") != 0 && strcmp(parent, "constraints") != 0) {
        return false;
    }
    CBMSQLiteScan scan = {.source = source, .len = definitions_end, .at = start};
    cbm_sqlite_next(&scan);
    if (!cbm_sqlite_take(&scan, "CONSTRAINT"))
        return false;
    CBMSQLiteToken name = scan.token;
    if (name.kind == 's') {
        cbm_sqlite_next(&scan);
    } else if (!cbm_sqlite_identifier(&scan, &name)) {
        return false;
    }
    if (ts_node_start_byte(error) > name.end)
        return false;
    if (!cbm_sqlite_is(&scan, "REFERENCES") &&
        !(cbm_sqlite_take(&scan, "FOREIGN") && cbm_sqlite_is(&scan, "KEY")))
        return false;
    *clause = (CBMSQLiteScan){.source = source, .len = name.end, .at = start};
    return true;
}

static bool cbm_sqlite_table_unique_constraint(TSNode owner, const char *parent) {
    if (cbm_sqlite_node_is(owner, "constraints") && strcmp(parent, "column_definitions") == 0) {
        uint32_t count = ts_node_child_count(owner);
        owner = count ? ts_node_child(owner, count - 1) : (TSNode){0};
        while (!ts_node_is_null(owner) && ts_node_is_extra(owner) && !ts_node_has_error(owner))
            owner = ts_node_prev_sibling(owner);
    } else if (strcmp(parent, "constraints") != 0) {
        return false;
    }
    if (!cbm_sqlite_node_is(owner, "constraint") || ts_node_has_error(owner))
        return false;
    TSNode token = ts_node_named_child(owner, 0);
    if (!ts_node_is_null(token) && ts_node_is_extra(token))
        token = cbm_sqlite_next_named(token);
    if (cbm_sqlite_node_is(token, "keyword_constraint")) {
        TSNode name = ts_node_child_by_field_name(owner, "name", 4);
        if (!ts_node_eq(name, cbm_sqlite_next_named(token)))
            return false;
        token = cbm_sqlite_next_named(name);
    }
    TSNode columns = cbm_sqlite_next_named(token);
    return cbm_sqlite_node_is(token, "keyword_unique") &&
           cbm_sqlite_node_is(columns, "ordered_columns") &&
           ts_node_is_null(cbm_sqlite_next_named(columns));
}

static bool cbm_sqlite_conflict_clause(TSNode error, uint32_t definitions_end, const char *source,
                                       bool sqlite_dialect, CBMSQLiteScan *clause) {
    const char *parent = ts_node_type(ts_node_parent(error));
    if (strcmp(parent, "column_definition") != 0 && strcmp(parent, "column_definitions") != 0 &&
        strcmp(parent, "constraints") != 0 && strcmp(parent, "constraint") != 0)
        return false;
    uint32_t start = ts_node_start_byte(error), end = ts_node_end_byte(error);
    TSNode wrapped = ts_node_named_child(error, 0);
    bool split = ts_node_named_child_count(error) == 1 && ts_node_start_byte(wrapped) == start &&
                 ts_node_end_byte(wrapped) == end &&
                 (strcmp(ts_node_type(wrapped), "column_definition") == 0 ||
                  strcmp(ts_node_type(wrapped), "constraint") == 0);
    if (!sqlite_dialect) {
        TSNode previous = split ? wrapped : ts_node_prev_sibling(error);
        while (cbm_sqlite_node_is(previous, "column_definition") ||
               (!ts_node_is_null(previous) && ts_node_is_extra(previous) &&
                !ts_node_has_error(previous))) {
            if (cbm_sqlite_node_is(previous, "column_definition")) {
                uint32_t count = ts_node_child_count(previous);
                previous = count ? ts_node_child(previous, count - 1) : (TSNode){0};
            } else {
                previous = ts_node_prev_sibling(previous);
            }
        }
        bool column_unique = cbm_sqlite_node_is(previous, "keyword_unique") &&
                             cbm_sqlite_node_is(ts_node_parent(previous), "column_definition");
        if (!column_unique && (split || !cbm_sqlite_table_unique_constraint(previous, parent)))
            return false;
    }
    if (split) {
        start = end;
        end = definitions_end;
    }
    CBMSQLiteScan scan = {.source = source, .len = end, .at = start};
    cbm_sqlite_next(&scan);
    uint32_t first = scan.token.start;
    if (!cbm_sqlite_take(&scan, "ON") || !cbm_sqlite_take(&scan, "CONFLICT") ||
        !(cbm_sqlite_take(&scan, "ROLLBACK") || cbm_sqlite_take(&scan, "ABORT") ||
          cbm_sqlite_take(&scan, "FAIL") || cbm_sqlite_take(&scan, "IGNORE") ||
          cbm_sqlite_take(&scan, "REPLACE")) ||
        (!split && scan.token.kind))
        return false;
    *clause = (CBMSQLiteScan){.source = source, .len = scan.token.start, .at = first};
    return true;
}

static bool cbm_sqlite_constraints_compat(TSNode definitions, const char *source, int source_len,
                                          bool sqlite_dialect, sqlite3 **db, char *masked) {
    bool changed = false;
    TSTreeCursor cursor = ts_tree_cursor_new(definitions);
    uint32_t end = ts_node_end_byte(definitions);
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        CBMSQLiteScan clause;
        if (ts_node_is_error(node) && masked[ts_node_start_byte(node)] != ' ' &&
            ((sqlite_dialect && (cbm_sqlite_fk_deferral(node, end, source, &clause) ||
                                 cbm_sqlite_fk_constraint_name(node, end, source, &clause))) ||
             cbm_sqlite_conflict_clause(node, end, source, sqlite_dialect, &clause))) {
            if (!changed) {
                uint32_t start = ts_node_start_byte(ts_node_parent(definitions));
                CBMSQLiteScan scan = {.source = source, .len = (uint32_t)source_len, .at = start};
                cbm_sqlite_next(&scan);
                bool create = cbm_sqlite_take(&scan, "CREATE");
                (void)(cbm_sqlite_take(&scan, "TEMP") || cbm_sqlite_take(&scan, "TEMPORARY"));
                if (!create || !cbm_sqlite_take(&scan, "TABLE"))
                    break;
                scan.at = end;
                cbm_sqlite_next(&scan);
                while (scan.token.kind && scan.token.kind != ';' && scan.token.kind != '\x01')
                    cbm_sqlite_next(&scan);
                if (scan.token.kind == '\x01' ||
                    cbm_sqlite_prepare_table(db, "", source + start, scan.token.end - start, "",
                                             NULL) != SQLITE_OK)
                    break;
            }
            for (cbm_sqlite_next(&clause); clause.token.kind; cbm_sqlite_next(&clause))
                cbm_sqlite_mask(masked, clause.token.start, clause.token.end);
            changed = true;
        }
        if (ts_node_has_error(node) && ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor))
                goto done;
        }
    }
done:
    ts_tree_cursor_delete(&cursor);
    return changed;
}

static bool cbm_sqlite_columns_compat(TSNode definitions, const char *source, int source_len,
                                      sqlite3 **db, char *masked) {
    uint32_t start = ts_node_start_byte(definitions), end = ts_node_end_byte(definitions);
    if (start >= end || end > (uint32_t)source_len)
        return false;
    CBMSQLiteScan s = {.source = source, .len = end, .at = start, .line = 1};
    cbm_sqlite_next(&s);
    if (s.token.kind != '(')
        return false;
    uint32_t column_start = s.token.end;
    CBMSQLiteScan columns = s;
    int parens = 1;
    while (parens && s.token.kind && s.token.kind != '\x01') {
        cbm_sqlite_next(&s);
        if (s.token.kind == '(')
            parens++;
        else if (s.token.kind == ')')
            parens--;
    }
    /* Preparing the whole original list resolves sibling CHECK references
     * and prevents valid columns from hiding invalid sibling declarations. */
    if (parens || cbm_sqlite_prepare_default(db, source + column_start,
                                             s.token.start - column_start, true, NULL) != SQLITE_OK)
        return false;
    s = columns;
    cbm_sqlite_next(&s);
    bool changed = cbm_sqlite_constraints_compat(definitions, source, source_len, true, db, masked);
    parens = 1;
    while (s.token.kind && s.token.kind != '\x01') {
        if (s.token.kind == '(')
            parens++;
        else if (s.token.kind == ')')
            parens--;
        if ((s.token.kind == ',' && parens == 1) || parens == 0) {
            changed |= cbm_sqlite_column_compat(source, column_start, s.token.start, masked);
            if (parens == 0)
                return changed;
            column_start = s.token.end;
        }
        cbm_sqlite_next(&s);
    }
    return changed;
}

/* shortcut: the diagnostic probe needs a contiguous name without escaped delimiters. */
static bool cbm_sqlite_name_span(TSNode node, const char *source, CBMSQLiteToken *name) {
    if (ts_node_is_null(node))
        return false;
    CBMSQLiteScan s = {
        .source = source, .len = ts_node_end_byte(node), .at = ts_node_start_byte(node)};
    cbm_sqlite_next(&s);
    if (!cbm_sqlite_identifier(&s, name) || s.token.kind)
        return false;
    if (name->kind == 'q') {
        char quote = source[name->start] == '[' ? ']' : source[name->start];
        name->start++;
        name->end--;
        if (memchr(source + name->start, quote, name->end - name->start))
            return false;
    }
    return name->end > name->start;
}

static bool cbm_sqlite_name_matches(TSNode name, const char *source, const char *text,
                                    uint32_t len) {
    if (ts_node_is_null(name))
        return false;
    uint32_t start = ts_node_start_byte(name), end = ts_node_end_byte(name);
    if (end - start >= 2 && strchr("\"`['", source[start])) {
        start++;
        end--;
    }
    return end - start == len && sqlite3_strnicmp(source + start, text, (int)len) == 0;
}

static bool cbm_sqlite_append_column_name(sqlite3_str *columns, const char *source, TSNode column) {
    CBMSQLiteToken name;
    if (!cbm_sqlite_name_span(ts_node_child_by_field_name(column, "name", 4), source, &name))
        return false;
    sqlite3_str_appendf(columns, "\"%.*w\",", (int)(name.end - name.start), source + name.start);
    return sqlite3_str_errcode(columns) == SQLITE_OK;
}

static TSNode cbm_sqlite_added_column(TSNode add) {
    if (ts_node_is_null(add))
        return (TSNode){0};
    uint32_t count = ts_node_named_child_count(add);
    if (count != 2 &&
        (count != 3 || strcmp(ts_node_type(ts_node_named_child(add, 1)), "keyword_column") != 0))
        return (TSNode){0};
    TSNode column = ts_node_named_child(add, count - 1);
    if (strcmp(ts_node_type(column), "column_definition") != 0)
        return (TSNode){0};
    return column;
}

/* shortcut: the preceding same-file DDL can prove a plain table and simple
 * added columns; schema changes, table renames and ambiguous owners need replay. */
static bool cbm_sqlite_prior_columns(sqlite3_str *columns, const char *source, TSNode target,
                                     sqlite3 **db, int source_len, bool *strict) {
    TSNode object = cbm_find_child_by_kind(target, "object_reference");
    if (ts_node_is_null(object))
        return false;
    TSNode schema = ts_node_child_by_field_name(object, "schema", 6);
    bool explicit_main = cbm_sqlite_name_matches(schema, source, "main", 4);
    CBMSQLiteToken table;
    if ((!ts_node_is_null(schema) && !explicit_main) ||
        ts_node_named_child_count(object) != (explicit_main ? 2u : 1u) ||
        !cbm_sqlite_name_span(ts_node_child_by_field_name(object, "name", 4), source, &table))
        return false;
    TSNode current = ts_node_parent(target);
    TSNode root = ts_node_parent(current);
    if (ts_node_is_null(current) || ts_node_is_null(root) ||
        strcmp(ts_node_type(current), "statement") != 0 ||
        strcmp(ts_node_type(root), "program") != 0)
        return false;
    bool found = false, temp_shadow = false;
    for (TSNode stmt = ts_node_named_child(root, 0);
         !ts_node_is_null(stmt) && !ts_node_eq(stmt, current);
         stmt = ts_node_next_named_sibling(stmt)) {
        if (ts_node_has_error(stmt))
            return false;
        if (ts_node_is_extra(stmt))
            continue;
        if (strcmp(ts_node_type(stmt), "statement") != 0)
            return false;
        CBMSQLiteScan s = {
            .source = source, .len = ts_node_end_byte(stmt), .at = ts_node_start_byte(stmt)};
        cbm_sqlite_next(&s);
        if (cbm_sqlite_is(&s, "ATTACH") || cbm_sqlite_is(&s, "DETACH") ||
            cbm_sqlite_is(&s, "ROLLBACK") || cbm_sqlite_is(&s, "RENAME"))
            return false;
        if (cbm_sqlite_take(&s, "PRAGMA")) {
            if (s.token.kind != 'w' || cbm_sqlite_is(&s, "WRITABLE_SCHEMA"))
                return false;
            cbm_sqlite_next(&s);
            if (s.token.kind == '.')
                return false;
            continue;
        }
        TSNode ddl = ts_node_named_child(stmt, 0);
        if (ts_node_is_null(ddl))
            return false;
        const char *kind = ts_node_type(ddl);
        bool create = strcmp(kind, "create_table") == 0;
        bool alter = strcmp(kind, "alter_table") == 0;
        if (!create && !alter && strcmp(kind, "create_view") != 0 &&
            strcmp(kind, "drop_table") != 0 && strcmp(kind, "drop_view") != 0) {
            if (cbm_sqlite_is(&s, "ALTER") ||
                (cbm_sqlite_is(&s, "CREATE") && strcmp(kind, "create_trigger") != 0 &&
                 strcmp(kind, "create_index") != 0) ||
                (cbm_sqlite_is(&s, "DROP") && strcmp(kind, "drop_trigger") != 0 &&
                 strcmp(kind, "drop_index") != 0))
                return false;
            continue;
        }
        if (alter && !ts_node_is_null(cbm_find_child_by_kind(ddl, "rename_object")))
            return false;
        object = cbm_find_child_by_kind(ddl, "object_reference");
        if (ts_node_is_null(object))
            return false;
        if (!cbm_sqlite_name_matches(ts_node_child_by_field_name(object, "name", 4), source,
                                     source + table.start, table.end - table.start))
            continue;
        schema = ts_node_child_by_field_name(object, "schema", 6);
        bool qualified = !ts_node_is_null(schema);
        bool temp = !ts_node_is_null(cbm_find_child_by_kind(ddl, "keyword_temp")) ||
                    !ts_node_is_null(cbm_find_child_by_kind(ddl, "keyword_temporary"));
        bool temp_schema = cbm_sqlite_name_matches(schema, source, "temp", 4);
        if (ts_node_named_child_count(object) != (qualified ? 2u : 1u) ||
            (temp && qualified && !temp_schema))
            return false;
        if (explicit_main && (temp || temp_schema)) {
            temp_shadow = true;
            continue;
        }
        if (ts_node_named_child_count(ddl) != 4 ||
            (qualified && !cbm_sqlite_name_matches(schema, source, "main", 4)) ||
            (!qualified && !create && temp_shadow))
            return false;
        if (create && !found) {
            TSNode definitions = cbm_find_child_by_kind(ddl, "column_definitions");
            if (ts_node_is_null(definitions))
                return false;
            uint32_t start = ts_node_start_byte(definitions), end = ts_node_end_byte(definitions);
            if (end - start <= 2 || source[start] != '(' || source[end - 1] != ')' ||
                cbm_sqlite_prepare_default(db, source + start + 1, end - start - 2, true, NULL) !=
                    SQLITE_OK)
                return false;
            for (TSNode col = ts_node_named_child(definitions, 0); !ts_node_is_null(col);
                 col = ts_node_next_named_sibling(col)) {
                if (strcmp(ts_node_type(col), "column_definition") == 0 &&
                    !cbm_sqlite_append_column_name(columns, source, col))
                    return false;
            }
            found = sqlite3_str_length(columns) > 0;
            if (found && strict)
                *strict = cbm_sqlite_strict_compat(ddl, definitions, source, source_len, db, NULL);
        } else if (alter && found) {
            TSNode col = cbm_sqlite_added_column(cbm_find_child_by_kind(ddl, "add_column"));
            if (ts_node_is_null(col))
                return false;
            uint32_t n = ts_node_named_child_count(col);
            if (n != 1 && n != 2 &&
                (n != 4 ||
                 strcmp(ts_node_type(ts_node_named_child(col, 2)), "keyword_default") != 0 ||
                 strcmp(ts_node_type(ts_node_named_child(col, 3)), "literal") != 0))
                return false;
            uint32_t start = ts_node_start_byte(col), end = ts_node_end_byte(col);
            if (cbm_sqlite_prepare_default(db, source + start, end - start, true, NULL) !=
                    SQLITE_OK ||
                !cbm_sqlite_append_column_name(columns, source, col))
                return false;
        } else {
            return false;
        }
    }
    return found;
}

static bool cbm_sqlite_check_added_column(TSNode alter, const char *source, uint32_t start,
                                          uint32_t end, sqlite3 **db) {
    int status = cbm_sqlite_prepare_default(db, source + start, end - start, true, NULL);
    if (status != SQLITE_ERROR)
        return status == SQLITE_OK;
    sqlite3_str *columns = sqlite3_str_new(*db);
    bool prior = cbm_sqlite_prior_columns(columns, source, alter, db, 0, NULL);
    if (prior)
        sqlite3_str_append(columns, source + start, (int)(end - start));
    int len = sqlite3_str_length(columns);
    char *list = sqlite3_str_finish(columns);
    bool ok = prior && list &&
              cbm_sqlite_prepare_default(db, list, (uint32_t)len, true, NULL) == SQLITE_OK;
    sqlite3_free(list);
    return ok;
}

static bool cbm_sqlite_add_column_compat(TSNode add, const char *source, int source_len,
                                         sqlite3 **db, char *masked) {
    TSNode alter = ts_node_parent(add);
    if (ts_node_is_null(alter) || strcmp(ts_node_type(alter), "alter_table") != 0 ||
        ts_node_named_child_count(alter) != 4)
        return false;
    TSNode column = cbm_sqlite_added_column(add);
    if (ts_node_is_null(column) || ts_node_named_child_count(column) < 4 ||
        strcmp(ts_node_type(ts_node_named_child(column, 2)), "keyword_default") != 0)
        return false;
    TSNode expr = ts_node_named_child(column, 3);
    uint32_t children = ts_node_named_child_count(column);
    bool split = children == 5 && ts_node_is_error(expr) &&
                 strcmp(ts_node_type(ts_node_named_child(column, 4)), "list") == 0;
    uint32_t start = ts_node_start_byte(column), end = ts_node_end_byte(column);
    if (start >= end || end > (uint32_t)source_len ||
        !(split || (children == 4 && strcmp(ts_node_type(expr), "invocation") == 0 &&
                    ts_node_has_error(expr))))
        return false;
    CBMSQLiteScan s = {.source = source, .len = end, .at = ts_node_start_byte(expr)};
    CBMSQLiteToken value;
    cbm_sqlite_next(&s);
    if (s.token.kind != 'w' || !cbm_sqlite_identifier(&s, &value) ||
        !cbm_sqlite_take(&s, "CHECK") || s.token.kind != '(' ||
        !cbm_sqlite_check_added_column(alter, source, start, end, db))
        return false;
    memset(masked + value.start, '0', value.end - value.start);
    return true;
}

static bool cbm_sqlite_column_compat_source(TSNode root, const char *source, int source_len,
                                            bool sqlite_dialect, char *masked) {
    sqlite3 *db = NULL;
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    bool changed = false;
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const char *kind = ts_node_type(node);
        if (ts_node_has_error(node) && strcmp(kind, "column_definitions") == 0) {
            TSNode table = ts_node_parent(node);
            if (cbm_sqlite_node_is(table, "create_table")) {
                changed |= sqlite_dialect
                               ? cbm_sqlite_columns_compat(node, source, source_len, &db, masked)
                               : cbm_sqlite_constraints_compat(node, source, source_len, false, &db,
                                                               masked);
            }
        } else if (sqlite_dialect && ts_node_has_error(node) && strcmp(kind, "add_column") == 0) {
            changed |= cbm_sqlite_add_column_compat(node, source, source_len, &db, masked);
        }
        if (ts_node_has_error(node) && ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                ts_tree_cursor_delete(&cursor);
                sqlite3_close(db);
                return changed;
            }
        }
    }
}

static bool cbm_sqlite_default_syntax_error(sqlite3 **db, TSNode expr, const char *source,
                                            int source_len) {
    uint32_t start = ts_node_start_byte(expr), end = ts_node_end_byte(expr);
    if (ts_node_has_error(expr) || start >= end || end > (uint32_t)source_len)
        return false;
    int offset;
    int rc = cbm_sqlite_prepare_default(db, source + start, end - start, false, &offset);
    return rc == SQLITE_ERROR && offset >= 0;
}

static bool cbm_sqlite_has_generated_column(TSNode definitions) {
    uint32_t columns = ts_node_named_child_count(definitions);
    for (uint32_t i = 0; i < columns; i++) {
        TSNode column = ts_node_named_child(definitions, i);
        if (strcmp(ts_node_type(column), "column_definition") != 0)
            continue;
        uint32_t children = ts_node_named_child_count(column);
        for (uint32_t j = 0; j < children; j++) {
            if (strcmp(ts_node_type(ts_node_named_child(column, j)), "keyword_as") == 0)
                return true;
        }
    }
    return false;
}

static bool cbm_sqlite_typeless_add_error(TSNode add, const char *source, int source_len,
                                          bool dialect, sqlite3 **db) {
    TSNode alter = ts_node_parent(add);
    if (ts_node_is_null(alter) || ts_node_has_error(add) ||
        strcmp(ts_node_type(alter), "alter_table") != 0 || ts_node_named_child_count(alter) != 4 ||
        strcmp(ts_node_type(ts_node_named_child(add, 0)), "keyword_add") != 0)
        return false;
    TSNode column = cbm_sqlite_added_column(add);
    if (ts_node_is_null(column) ||
        !ts_node_is_null(ts_node_child_by_field_name(column, "type", 4)) ||
        !ts_node_is_null(ts_node_child_by_field_name(column, "custom_type", 11)) ||
        !ts_node_is_null(cbm_find_child_by_kind(column, "keyword_as")))
        return false;
    if (dialect && (!ts_node_is_null(cbm_find_child_by_kind(column, "keyword_primary")) ||
                    !ts_node_is_null(cbm_find_child_by_kind(column, "keyword_unique"))))
        return true;
    bool strict = false;
    sqlite3_str *columns = sqlite3_str_new(*db);
    bool prior = cbm_sqlite_prior_columns(columns, source, alter, db, source_len, &strict);
    sqlite3_free(sqlite3_str_finish(columns));
    return prior && strict;
}

static bool cbm_sqlite_column_list_error(sqlite3 **db, TSNode definitions, const char *source,
                                         int source_len) {
    uint32_t start = ts_node_start_byte(definitions), end = ts_node_end_byte(definitions);
    if (start + 1 >= end || end > (uint32_t)source_len || source[start] != '(' ||
        source[end - 1] != ')' ||
        (!cbm_sqlite_has_autoincrement(source + start, end - start) &&
         !cbm_sqlite_has_generated_column(definitions)))
        return false;
    uint32_t list_start = start + 1, len = end - start - 2;
    char *masked = NULL;
    uint32_t columns = ts_node_named_child_count(definitions);
    for (uint32_t i = 0; i < columns; i++) {
        TSNode column = ts_node_named_child(definitions, i);
        if (strcmp(ts_node_type(column), "column_definition") != 0)
            continue;
        uint32_t children = ts_node_named_child_count(column);
        for (uint32_t j = 0; j + 1 < children; j++) {
            if (strcmp(ts_node_type(ts_node_named_child(column, j)), "keyword_default") != 0)
                continue;
            TSNode expr = ts_node_named_child(column, j + 1);
            uint32_t expr_start = ts_node_start_byte(expr), expr_end = ts_node_end_byte(expr);
            if (expr_start < list_start || expr_end > end - 1 ||
                !cbm_sqlite_default_syntax_error(db, expr, source, source_len))
                continue;
            if (!masked) {
                masked = cbm_alloc(CBM_MEM_CLASS_EXTRACT, len);
                if (!masked)
                    return false;
                memcpy(masked, source + list_start, len);
            }
            /* Diagnose this DEFAULT separately; still validate every sibling. */
            cbm_sqlite_mask(masked, expr_start - list_start, expr_end - list_start);
            masked[expr_start - list_start] = '0';
        }
    }
    int rc = cbm_sqlite_prepare_default(db, masked ? masked : source + list_start, len, true, NULL);
    cbm_free(CBM_MEM_CLASS_EXTRACT, masked);
    if (rc != SQLITE_ERROR)
        return false;
    /* The isolated database cannot resolve application extensions. */
    const char *error = sqlite3_errmsg(*db);
    return strncmp(error, "no such function:", sizeof("no such function:") - 1) != 0 &&
           strncmp(error,
                   "no such collation sequence:", sizeof("no such collation sequence:") - 1) != 0;
}

static TSNode cbm_sqlite_last_semantic_child(TSNode node) {
    for (uint32_t i = ts_node_named_child_count(node); i > 0; --i) {
        TSNode child = ts_node_named_child(node, i - 1);
        if (!ts_node_is_extra(child))
            return child;
    }
    return (TSNode){0};
}

static TSNode cbm_sqlite_insert_error_site(TSNode insert, const char *source, bool dialect) {
    TSNode first = ts_node_named_child(insert, 0);
    bool sqlite_insert =
        dialect || (cbm_sqlite_node_is(first, "keyword_insert") &&
                    cbm_sqlite_node_is(cbm_sqlite_next_named(first), "keyword_or"));
    TSNode query = {0};
    for (TSNode child = first; !ts_node_is_null(child); child = cbm_sqlite_next_named(child)) {
        if (cbm_sqlite_node_is(child, "keyword_default")) {
            TSNode object = cbm_find_child_by_kind(insert, "object_reference");
            if (ts_node_is_null(object))
                break;
            TSNode schema = ts_node_child_by_field_name(object, "schema", 6);
            TSNode name = ts_node_child_by_field_name(object, "name", 4);
            TSNode alias = ts_node_child_by_field_name(insert, "alias", 5);
            bool sqlite_defaults =
                sqlite_insert || cbm_sqlite_node_is(first, "keyword_replace") ||
                (!ts_node_is_null(schema) && source[ts_node_start_byte(schema)] == '\'') ||
                (!ts_node_is_null(name) && source[ts_node_start_byte(name)] == '\'') ||
                (!ts_node_is_null(alias) && source[ts_node_start_byte(alias)] == '\'');
            if (sqlite_defaults) {
                TSNode into = cbm_find_child_by_kind(insert, "keyword_into");
                if (ts_node_is_null(into))
                    return child;
                TSNode on = cbm_find_child_by_kind(insert, "keyword_on");
                if (!ts_node_is_null(on))
                    return on;
            }
            break;
        }
        if (cbm_sqlite_node_is(child, "keyword_on") &&
            cbm_sqlite_node_is(cbm_sqlite_next_named(child), "keyword_conflict")) {
            if (cbm_sqlite_node_is(query, "set_operation"))
                query = cbm_sqlite_last_semantic_child(query);
            if (!cbm_sqlite_node_is(query, "from"))
                break;
            TSNode tail = cbm_sqlite_last_semantic_child(query);
            bool regular_join = cbm_sqlite_node_is(tail, "join");
            TSNode join_type = ts_node_named_child(tail, 0);
            bool outer = regular_join && (cbm_sqlite_node_is(join_type, "keyword_left") ||
                                          cbm_sqlite_node_is(join_type, "keyword_right") ||
                                          cbm_sqlite_node_is(join_type, "keyword_full"));
            bool bare_join = (regular_join || cbm_sqlite_node_is(tail, "cross_join")) &&
                             cbm_sqlite_node_is(cbm_sqlite_last_semantic_child(tail), "relation");
            if (!(outer && bare_join) &&
                !(sqlite_insert && (bare_join || cbm_sqlite_node_is(tail, "relation"))))
                break;
            /* SQLite takes an immediate ON as a FROM constraint. An outer join
             * also requires a predicate before PostgreSQL's ON CONFLICT. */
            CBMSQLiteScan scan = {
                .source = source, .at = ts_node_end_byte(tail), .len = ts_node_end_byte(child)};
            cbm_sqlite_next(&scan);
            if (scan.token.start == ts_node_start_byte(child) && cbm_sqlite_is(&scan, "ON"))
                return child;
            break;
        }
        query = child;
    }
    return (TSNode){0};
}

static uint32_t cbm_sqlite_tuple_size(TSNode list) {
    uint32_t size = 0;
    for (uint32_t i = 0; i < ts_node_named_child_count(list); i++) {
        if (!ts_node_is_extra(ts_node_named_child(list, i)))
            size++;
    }
    return size;
}

static bool cbm_sqlite_bare_default(TSNode node, const char *source) {
    if (!cbm_sqlite_node_is(node, "field"))
        return false;
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    return end - start == 7 && sqlite3_strnicmp(source + start, "DEFAULT", 7) == 0;
}

static TSNode cbm_sqlite_tuple_assignment_error(TSNode assignment, const char *source,
                                                bool sqlite_dialect) {
    TSNode left = ts_node_child_by_field_name(assignment, "left", 4);
    if (!cbm_sqlite_node_is(left, "update_columns"))
        return (TSNode){0};
    TSNode right = ts_node_child_by_field_name(assignment, "right", 5);
    if (ts_node_is_null(right) || ts_node_has_error(right))
        return (TSNode){0};
    while (cbm_sqlite_node_is(right, "parenthesized_expression"))
        right = cbm_sqlite_last_semantic_child(right);

    uint32_t expected = cbm_sqlite_tuple_size(left);
    if (cbm_sqlite_node_is(right, "subquery")) {
        TSNode values = cbm_find_child_by_kind(right, "values");
        if (!ts_node_is_null(values)) {
            for (uint32_t i = 0; i < ts_node_named_child_count(values); i++) {
                TSNode row = ts_node_named_child(values, i);
                if (cbm_sqlite_node_is(row, "list") && cbm_sqlite_tuple_size(row) != expected)
                    return row;
            }
            return (TSNode){0};
        }
        TSNode query = cbm_find_child_by_kind(right, "set_operation");
        if (ts_node_is_null(query))
            query = right;
        for (uint32_t i = 0; i < ts_node_named_child_count(query); i++) {
            TSNode select = ts_node_named_child(query, i);
            if (!cbm_sqlite_node_is(select, "select"))
                continue;
            TSNode terms = cbm_find_child_by_kind(select, "select_expression");
            if (ts_node_is_null(terms))
                continue;
            bool wildcard = false;
            for (uint32_t j = 0; j < ts_node_named_child_count(terms); j++) {
                TSNode term = ts_node_named_child(terms, j);
                if (cbm_sqlite_node_is(ts_node_child_by_field_name(term, "value", 5),
                                       "all_fields")) {
                    wildcard = true;
                    break;
                }
            }
            if (!wildcard && cbm_sqlite_tuple_size(terms) != expected)
                return terms;
        }
        return (TSNode){0};
    }
    if (cbm_sqlite_node_is(right, "list")) {
        if (cbm_sqlite_tuple_size(right) != expected)
            return right;
        for (uint32_t i = 0; sqlite_dialect && i < ts_node_named_child_count(right); i++) {
            TSNode value = ts_node_named_child(right, i);
            if (cbm_sqlite_bare_default(value, source))
                return value;
        }
        return (TSNode){0};
    }
    if (cbm_sqlite_node_is(right, "invocation") && !sqlite_dialect) {
        TSNode object = cbm_find_child_by_kind(right, "object_reference");
        uint32_t start = ts_node_start_byte(object), end = ts_node_end_byte(object);
        if (end - start == 3 && sqlite3_strnicmp(source + start, "ROW", 3) == 0)
            return cbm_sqlite_tuple_size(right) - 1 != expected ? right : (TSNode){0};
    }
    return expected != 1 || (sqlite_dialect && cbm_sqlite_bare_default(right, source))
               ? right
               : (TSNode){0};
}

static TSNode cbm_sqlite_update_error(TSNode update, const char *source, bool dialect) {
    if (!cbm_sqlite_node_is(update, "update"))
        return (TSNode){0};
    bool conflict = !ts_node_is_null(cbm_find_child_by_kind(update, "keyword_or"));
    uint32_t count = ts_node_named_child_count(update);
    for (uint32_t i = 0; i < count; i++) {
        TSNode assignment = ts_node_named_child(update, i);
        if (!cbm_sqlite_node_is(assignment, "assignment"))
            continue;
        TSNode tuple_error =
            cbm_sqlite_tuple_assignment_error(assignment, source, conflict || dialect);
        if (!ts_node_is_null(tuple_error))
            return tuple_error;
        if (!conflict)
            continue;
        TSNode left = ts_node_child_by_field_name(assignment, "left", 4);
        if (!ts_node_is_null(left) &&
            !ts_node_is_null(cbm_find_child_by_kind(left, "object_reference")))
            return left;
        TSNode right = ts_node_child_by_field_name(assignment, "right", 5);
        if (cbm_sqlite_bare_default(right, source))
            return right;
    }
    return (TSNode){0};
}

TSNode cbm_sqlite_conflict_update_error(TSNode update, const char *source) {
    return cbm_sqlite_update_error(update, source, false);
}

static bool cbm_sqlite_operator_expression(TSNode node) {
    return cbm_sqlite_node_is(node, "binary_expression") ||
           cbm_sqlite_node_is(node, "unary_expression") ||
           cbm_sqlite_node_is(node, "postfix_null_expression") ||
           cbm_sqlite_node_is(node, "collate_expression") ||
           cbm_sqlite_node_is(node, "between_expression");
}

static int cbm_sqlite_operator_precedence(TSNode expr, const char *source, TSNode *pattern) {
    /* The shared SQL grammar preserves other dialects' operator precedence. */
    if (cbm_sqlite_node_is(expr, "collate_expression"))
        return 10;
    if (cbm_sqlite_node_is(expr, "between_expression") ||
        cbm_sqlite_node_is(expr, "postfix_null_expression"))
        return 4;
    TSNode op = ts_node_child_by_field_name(expr, "operator", 8);
    if (ts_node_is_null(op))
        return 0;
    const char *kind = ts_node_type(op);
    if (strcmp(kind, "keyword_glob") == 0 || strcmp(kind, "not_glob") == 0 ||
        strcmp(kind, "keyword_match") == 0 || strcmp(kind, "not_match") == 0) {
        if (!cbm_sqlite_node_is(*pattern, "keyword_escape"))
            *pattern = op;
        return 4;
    }
    if (strcmp(kind, "keyword_or") == 0)
        return 1;
    if (strcmp(kind, "keyword_and") == 0)
        return 2;
    if (strcmp(kind, "keyword_not") == 0)
        return 3;
    uint32_t start = ts_node_start_byte(op), end = ts_node_end_byte(op);
    if (start >= end)
        return 0;
    const char *operator_text = source + start;
    uint32_t length = end - start;
    if (cbm_sqlite_node_is(expr, "unary_expression")) {
        return length == 1 && strchr("~+-", operator_text[0]) ? 11 : 0;
    }
    if (strcmp(kind, "keyword_in") == 0 || strcmp(kind, "not_in") == 0 ||
        strcmp(kind, "keyword_is") == 0 || strcmp(kind, "is_not") == 0 ||
        strcmp(kind, "distinct_from") == 0 || strcmp(kind, "not_distinct_from") == 0)
        return 4;
    if ((strcmp(kind, "keyword_like") == 0 || strcmp(kind, "not_like") == 0) && end - start >= 4 &&
        sqlite3_strnicmp(source + end - 4, "LIKE", 4) == 0 &&
        (end - start == 4 || !cbm_sqlite_word_char((unsigned char)source[end - 5]))) {
        TSNode escape = cbm_find_child_by_kind(expr, "keyword_escape");
        if (!ts_node_is_null(escape))
            *pattern = escape;
        return 4;
    }
    if ((strcmp(kind, "keyword_rlike") == 0 || strcmp(kind, "not_rlike") == 0) &&
        end - start >= 6 && sqlite3_strnicmp(source + end - 6, "REGEXP", 6) == 0)
        return 4;
    if ((length == 1 && operator_text[0] == '=') ||
        (length == 2 &&
         (memcmp(operator_text, "!=", 2) == 0 || memcmp(operator_text, "<>", 2) == 0 ||
          memcmp(operator_text, "==", 2) == 0)))
        return 4;
    if ((operator_text[0] == '<' || operator_text[0] == '>') &&
        (length == 1 || (length == 2 && operator_text[1] == '=')))
        return 5;
    if ((length == 1 && strchr("&|", operator_text[0])) ||
        (length == 2 &&
         (memcmp(operator_text, "<<", 2) == 0 || memcmp(operator_text, ">>", 2) == 0)))
        return 6;
    if (length == 1 && strchr("+-", operator_text[0]))
        return 7;
    if (length == 1 && strchr("*/%", operator_text[0]))
        return 8;
    if ((length == 2 &&
         (memcmp(operator_text, "||", 2) == 0 || memcmp(operator_text, "->", 2) == 0)) ||
        (length == 3 && memcmp(operator_text, "->>", 3) == 0))
        return 9;
    return 0;
}

static TSNode cbm_sqlite_right_operand(TSNode node) {
    if (cbm_sqlite_node_is(node, "between_expression"))
        return ts_node_child_by_field_name(node, "high", 4);
    if (cbm_sqlite_node_is(node, "unary_expression"))
        return ts_node_child_by_field_name(node, "operand", 7);
    return ts_node_child_by_field_name(node, "right", 5);
}

static TSNode cbm_sqlite_operator_tail(TSNode node) {
    TSNode escape = ts_node_child_by_field_name(node, "escape", 6);
    return ts_node_is_null(escape) ? cbm_sqlite_right_operand(node) : escape;
}

static TSNode cbm_sqlite_operator_binding_error(TSNode expression, const char *source,
                                                bool dialect) {
    TSNode pattern = {0};
    TSNode postfix = {0};
    bool shared_unparenthesized_comparison = false;
    bool incompatible = false;
    TSTreeCursor cursor = ts_tree_cursor_new(expression);
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (cbm_sqlite_operator_expression(node)) {
            bool is_postfix = cbm_sqlite_node_is(node, "postfix_null_expression");
            if (is_postfix)
                postfix = ts_node_child_by_field_name(node, "operator", 8);
            int precedence = cbm_sqlite_operator_precedence(node, source, &pattern);
            incompatible |= precedence == 0;
            /* BETWEEN's AND delimiter closes the low operand independently. */
            TSNode right = cbm_sqlite_right_operand(node);
            TSNode escape = ts_node_child_by_field_name(node, "escape", 6);
            TSNode low = ts_node_child_by_field_name(node, "low", 3);
            uint32_t children = ts_node_named_child_count(node);
            for (uint32_t i = 0; i < children; i++) {
                TSNode child = ts_node_named_child(node, i);
                if (!cbm_sqlite_operator_expression(child) || ts_node_eq(child, low))
                    continue;
                int inner = cbm_sqlite_operator_precedence(child, source, &pattern);
                bool on_right = ts_node_eq(child, right) || ts_node_eq(child, escape);
                bool prefix_on_right = on_right && cbm_sqlite_node_is(child, "unary_expression");
                /* A completed postfix operand cannot consume a following operator. */
                if (!on_right && cbm_sqlite_node_is(child, "postfix_null_expression"))
                    continue;
                incompatible |= (!prefix_on_right && inner < precedence) ||
                                (on_right && !prefix_on_right && inner == precedence);
            }
            /* A prefix at the end of the left operand may absorb this operator. */
            TSNode left = is_postfix ? ts_node_child_by_field_name(node, "operand", 7)
                                     : ts_node_child_by_field_name(node, "left", 4);
            TSNode op = ts_node_child_by_field_name(node, "operator", 8);
            if (!dialect && cbm_sqlite_node_is(left, "binary_expression") &&
                (cbm_sqlite_node_is(op, "keyword_like") || cbm_sqlite_node_is(op, "not_like"))) {
                TSNode left_op = ts_node_child_by_field_name(left, "operator", 8);
                TSNode ignored = {0};
                int inner = cbm_sqlite_operator_precedence(left, source, &ignored);
                /* Other dialects may bind LIKE before a bare comparison or IN. */
                shared_unparenthesized_comparison |=
                    inner == 5 ||
                    (inner == 4 &&
                     (!ts_node_is_named(left_op) || cbm_sqlite_node_is(left_op, "keyword_in") ||
                      cbm_sqlite_node_is(left_op, "not_in") ||
                      cbm_sqlite_node_is(left_op, "keyword_is") ||
                      cbm_sqlite_node_is(left_op, "is_not") ||
                      cbm_sqlite_node_is(left_op, "distinct_from") ||
                      cbm_sqlite_node_is(left_op, "not_distinct_from")));
            }
            while (cbm_sqlite_operator_expression(left)) {
                if (cbm_sqlite_node_is(left, "unary_expression") &&
                    cbm_sqlite_operator_precedence(left, source, &pattern) < precedence) {
                    incompatible = true;
                    break;
                }
                left = cbm_sqlite_operator_tail(left);
            }
            if (ts_tree_cursor_goto_first_child(&cursor))
                continue;
        }
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                ts_tree_cursor_delete(&cursor);
                if (shared_unparenthesized_comparison &&
                    cbm_sqlite_node_is(pattern, "keyword_escape"))
                    return pattern;
                if (!incompatible)
                    return (TSNode){0};
                return ts_node_is_null(pattern) ? postfix : pattern;
            }
        }
    }
}

static bool cbm_sql_like_operand_is_clause(TSNode node, const char *source) {
    /* The shared identifier rule can consume clause keywords as operands. */
    static const char *const blocked[] = {
        "AND",  "AS",    "CHECK",  "COLLATE", "CONSTRAINT", "DISTINCT", "ELSE",  "EXCEPT",
        "FROM", "GROUP", "HAVING", "IN",      "INTERSECT",  "INTO",     "LIMIT", "ON",
        "OR",   "ORDER", "SELECT", "THEN",    "UNION",      "USING",    "WHEN",  "WHERE",
    };
    bool field = cbm_sqlite_node_is(node, "field");
    if (!field && !cbm_sqlite_node_is(node, "invocation") &&
        !(cbm_sqlite_node_is(node, "literal") &&
          !ts_node_is_null(cbm_find_child_by_kind(node, "identifier"))))
        return false;
    CBMSQLiteScan scan = {
        .source = source, .at = ts_node_start_byte(node), .len = ts_node_end_byte(node)};
    cbm_sqlite_next(&scan);
    /* PostgreSQL and DuckDB allow these words as functions or typed literal names. */
    if (field && (cbm_sqlite_is(&scan, "IS") || cbm_sqlite_is(&scan, "JOIN")))
        return true;
    for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
        if (cbm_sqlite_is(&scan, blocked[i]))
            return true;
    }
    return false;
}

bool cbm_sql_like_escape_call_error(TSNode node, const char *source) {
    if (!cbm_sql_like_operand_is_clause(node, source))
        return false;
    for (TSNode parent = ts_node_parent(node); !ts_node_is_null(parent);
         parent = ts_node_parent(parent)) {
        if (!ts_node_is_null(ts_node_child_by_field_name(parent, "escape", 6)))
            return true;
    }
    return false;
}

static TSNode cbm_sql_like_escape_error(TSNode operand, const char *source) {
    TSTreeCursor cursor = ts_tree_cursor_new(operand);
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (cbm_sql_like_operand_is_clause(node, source)) {
            ts_tree_cursor_delete(&cursor);
            return node;
        }
        /* Nested ESCAPE expressions check their own operands. */
        if (ts_node_is_null(ts_node_child_by_field_name(node, "escape", 6)) &&
            ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                ts_tree_cursor_delete(&cursor);
                return (TSNode){0};
            }
        }
    }
}

static bool cbm_sqlite_sign_keyword(TSNode operand, const char *source, bool dialect) {
    CBMSQLiteScan scan = {
        .source = source, .at = ts_node_start_byte(operand), .len = ts_node_end_byte(operand)};
    cbm_sqlite_next(&scan);
    if (scan.token.kind != 'w' || scan.token.end != scan.len)
        return false;
    if (dialect) {
        /* CASE and CAST may be names in DDL but introduce expressions here. */
        return cbm_sqlite_is(&scan, "CASE") || cbm_sqlite_is(&scan, "CAST") ||
               cbm_sqlite_name_is_reserved(source, scan.token);
    }
    /* A shared expression can consume one of these words as a missing operand. */
    static const char *const blocked[] = {
        "ALL",    "AND",       "ANY",        "AS",        "ASC",    "BETWEEN",  "CASE",  "CAST",
        "CHECK",  "COLLATE",   "CONSTRAINT", "CROSS",     "DESC",   "DISTINCT", "DO",    "ELSE",
        "END",    "EXCEPT",    "EXISTS",     "FETCH",     "FOR",    "FROM",     "FULL",  "GROUP",
        "HAVING", "IN",        "INNER",      "INTERSECT", "INTO",   "IS",       "JOIN",  "LATERAL",
        "LEFT",   "LIKE",      "LIMIT",      "NOT",       "OFFSET", "ON",       "OR",    "ORDER",
        "OUTER",  "RETURNING", "RIGHT",      "SELECT",    "SOME",   "THEN",     "UNION", "USING",
        "WHEN",   "WHERE",     "WINDOW",     "WITH",
    };
    for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
        if (cbm_sqlite_is(&scan, blocked[i]))
            return true;
    }
    return false;
}

static bool cbm_sqlite_sign_operator_conflict(TSNode sign, TSNode other, const char *source,
                                              bool dialect) {
    if (ts_node_is_null(other))
        return false;
    uint32_t start = ts_node_start_byte(other), end = ts_node_end_byte(other);
    if (dialect) {
        return cbm_sqlite_node_is(other, "bang") || (cbm_sqlite_node_is(other, "op_unary_other") &&
                                                     (end != start + 1 || source[start] != '~'));
    }
    /* PostgreSQL combines adjacent operators with these symbolic characters. */
    if (end != ts_node_start_byte(sign) && start != ts_node_end_byte(sign))
        return false;
    for (uint32_t i = start; i < end; i++) {
        if (strchr("~!@#%^&|?", source[i]))
            return true;
    }
    return false;
}

static TSNode cbm_sqlite_sign_error(TSNode unary, TSNode parent, const char *source, bool dialect) {
    TSNode op = ts_node_child_by_field_name(unary, "operator", 8);
    uint32_t start = ts_node_start_byte(op), end = ts_node_end_byte(op);
    if (end != start + 1 || (source[start] != '+' && source[start] != '-'))
        return (TSNode){0};
    TSNode operand = ts_node_child_by_field_name(unary, "operand", 7);
    if (cbm_sqlite_node_is(operand, "list")) {
        /* SQLite unary signs take scalar expressions. */
        TSNode item = ts_node_named_child(operand, 0);
        if (!ts_node_is_null(item) && ts_node_is_extra(item))
            item = cbm_sqlite_next_named(item);
        if (ts_node_is_null(item) || !ts_node_is_null(cbm_sqlite_next_named(item)))
            return operand;
    } else if (cbm_sqlite_node_is(operand, "field") &&
               cbm_sqlite_sign_keyword(operand, source, dialect))
        return operand;
    if (cbm_sqlite_node_is(parent, "subscript") &&
        ts_node_eq(unary, ts_node_child_by_field_name(parent, "expression", 10)))
        return op;
    TSNode before = ts_node_child_by_field_name(parent, "operator", 8);
    TSNode after = ts_node_child_by_field_name(operand, "operator", 8);
    if (cbm_sqlite_sign_operator_conflict(op, before, source, dialect) ||
        cbm_sqlite_sign_operator_conflict(op, after, source, dialect))
        return op;
    return (TSNode){0};
}

static void cbm_sqlite_diagnostics(TSNode root, const char *source, int source_len,
                                   void (*report)(TSNode, void *), void *arg) {
    if (!source || source_len <= 0 || ts_node_is_null(root) || !report)
        return;
    bool dialect = cbm_sqlite_dialect_evidence(source, source_len);
    sqlite3 *db = NULL;
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const char *kind = ts_node_type(node);
        if (strcmp(kind, "keyword_references") == 0) {
            TSNode site = cbm_sql_foreign_key_error(node, source);
            if (!ts_node_is_null(site))
                report(site, arg);
        }
        if (strcmp(kind, "keyword_foreign") == 0) {
            TSNode owner = ts_node_parent(node);
            if (cbm_sqlite_node_is(owner, "constraint") && !ts_node_has_error(owner) &&
                cbm_sqlite_node_is(ts_node_parent(owner), "constraints")) {
                TSNode columns = cbm_sqlite_next_named(cbm_sqlite_next_named(node));
                if (cbm_sqlite_node_is(columns, "identifier"))
                    columns = cbm_sqlite_next_named(columns);
                uint32_t start, end;
                if (cbm_sqlite_fk_without_parent(cbm_sqlite_prev_token(owner), columns, source,
                                                 (uint32_t)source_len, &start, &end))
                    report(node, arg);
            }
        }
        if (cbm_sqlite_operator_expression(node) && !ts_node_has_error(node)) {
            TSNode parent = ts_node_parent(node);
            TSNode escape = ts_node_child_by_field_name(node, "escape", 6);
            if (!ts_node_is_null(escape)) {
                TSNode op = ts_node_child_by_field_name(node, "operator", 8);
                uint32_t start = ts_node_start_byte(op), end = ts_node_end_byte(op);
                if (end - start >= 5 && sqlite3_strnicmp(source + end - 5, "ILIKE", 5) == 0) {
                    TSNode parent_op = ts_node_child_by_field_name(parent, "operator", 8);
                    /* Shared ILIKE precedence is only established at explicit operand boundaries.
                     */
                    if (dialect || cbm_sqlite_operator_expression(escape) ||
                        cbm_sqlite_operator_expression(
                            ts_node_child_by_field_name(node, "left", 4)) ||
                        cbm_sqlite_operator_expression(
                            ts_node_child_by_field_name(node, "right", 5)) ||
                        (cbm_sqlite_operator_expression(parent) &&
                         !cbm_sqlite_node_is(parent_op, "keyword_and") &&
                         !cbm_sqlite_node_is(parent_op, "keyword_or")))
                        report(op, arg);
                }
                static const char *const fields[] = {"left", "right", "escape"};
                for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
                    TSNode operand =
                        ts_node_child_by_field_name(node, fields[i], (uint32_t)strlen(fields[i]));
                    TSNode site = cbm_sql_like_escape_error(operand, source);
                    if (!ts_node_is_null(site))
                        report(site, arg);
                }
            }
            if (strcmp(kind, "unary_expression") == 0) {
                TSNode site = cbm_sqlite_sign_error(node, parent, source, dialect);
                if (!ts_node_is_null(site))
                    report(site, arg);
            }
            if (!cbm_sqlite_operator_expression(parent)) {
                TSNode site = cbm_sqlite_operator_binding_error(node, source, dialect);
                if (!ts_node_is_null(site))
                    report(site, arg);
            } else if (dialect && strcmp(kind, "collate_expression") == 0 &&
                       cbm_sqlite_node_is(parent, "unary_expression")) {
                TSNode op = ts_node_child_by_field_name(parent, "operator", 8);
                uint32_t start = ts_node_start_byte(op), end = ts_node_end_byte(op);
                /* SQLite binds unary bitwise complement before a postfix collation. */
                if (end == start + 1 && source[start] == '~')
                    report(op, arg);
            }
        }
        if (strcmp(kind, "update") == 0 && !ts_node_has_error(node)) {
            TSNode site = cbm_sqlite_update_error(node, source, dialect);
            if (!ts_node_is_null(site))
                report(site, arg);
        }
        if (strcmp(kind, "assignment") == 0 &&
            !cbm_sqlite_node_is(ts_node_parent(node), "update")) {
            TSNode site = cbm_sqlite_tuple_assignment_error(node, source, dialect);
            if (!ts_node_is_null(site))
                report(site, arg);
        }
        if (strcmp(kind, "add_column") == 0 &&
            cbm_sqlite_typeless_add_error(node, source, source_len, dialect, &db))
            report(node, arg);
        if (strcmp(kind, "relation") == 0 && !ts_node_has_error(node)) {
            TSNode alias = cbm_sqlite_relation_blob_alias(node, source);
            if (!ts_node_is_null(alias))
                report(alias, arg);
        }
        if (strcmp(kind, "insert") == 0 && !ts_node_has_error(node)) {
            TSNode site = cbm_sqlite_insert_error_site(node, source, dialect);
            if (!ts_node_is_null(site))
                report(site, arg);
        }
        if (strcmp(kind, "create_trigger") == 0) {
            bool sqlite_body = false;
            uint32_t children = ts_node_named_child_count(node);
            for (uint32_t i = 0; i < children; i++) {
                TSNode child = ts_node_named_child(node, i);
                if (strcmp(ts_node_type(child), "block") == 0 &&
                    ts_node_named_child_count(child) > 0 &&
                    strcmp(ts_node_type(ts_node_named_child(child, 0)), "keyword_begin") == 0)
                    sqlite_body = true;
            }
            CBMSQLiteScan s = {.source = source,
                               .len = (uint32_t)source_len,
                               .at = ts_node_start_byte(node),
                               .line = 1};
            cbm_sqlite_next(&s);
            CBMSQLiteScan prefix = s;
            if (sqlite_body && dialect && cbm_sqlite_take(&prefix, "CREATE")) {
                (void)(cbm_sqlite_take(&prefix, "TEMP") || cbm_sqlite_take(&prefix, "TEMPORARY"));
                CBMSQLiteTrigger trigger = {0};
                CBMSQLiteScan name_scan = s;
                if (cbm_sqlite_is(&prefix, "TRIGGER") &&
                    !cbm_sqlite_trigger_name(&name_scan, &trigger))
                    report(node, arg);
            }
            if (sqlite_body) {
                CBMSQLiteTrigger trigger = {0};
                if (cbm_sqlite_trigger(&s, &trigger) && trigger.invalid_dml.end) {
                    TSNode site = ts_node_named_descendant_for_byte_range(
                        node, trigger.invalid_dml.start, trigger.invalid_dml.end);
                    report(site, arg);
                }
            }
        }
        /* The grammar accepts some invalid AUTOINCREMENT and generated clauses. */
        if (dialect && strcmp(kind, "column_definitions") == 0) {
            TSNode table = ts_node_parent(node);
            if (!ts_node_is_null(table) && strcmp(ts_node_type(table), "create_table") == 0 &&
                cbm_sqlite_column_list_error(&db, node, source, source_len))
                report(node, arg);
        }
        if (dialect && strcmp(kind, "column_definition") == 0) {
            TSNode definitions = ts_node_parent(node);
            TSNode table = ts_node_parent(definitions);
            if (ts_node_is_null(table) || strcmp(ts_node_type(table), "create_table") != 0)
                goto sqlite_default_next;
            uint32_t children = ts_node_named_child_count(node);
            for (uint32_t i = 0; i + 1 < children; i++) {
                if (strcmp(ts_node_type(ts_node_named_child(node, i)), "keyword_default") != 0)
                    continue;
                TSNode expr = ts_node_named_child(node, i + 1);
                if (cbm_sqlite_default_syntax_error(&db, expr, source, source_len))
                    report(expr, arg);
            }
        }
    sqlite_default_next:
        if (ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                ts_tree_cursor_delete(&cursor);
                sqlite3_close(db);
                return;
            }
        }
    }
}

static void cbm_sqlite_table_usage(CBMExtractCtx *ctx, const char *qn, uint32_t start, uint32_t end,
                                   CBMUsageKind kind) {
    for (int i = 0; i < ctx->result->usages.count; i++) {
        CBMUsage *usage = &ctx->result->usages.items[i];
        if (usage->site_start_byte == start && usage->site_end_byte == end) {
            if (kind == CBM_USAGE_SQL_TABLE_TARGET)
                usage->kind = kind;
            return;
        }
    }
    CBMUsage usage = {
        .ref_name = cbm_arena_strndup(ctx->arena, ctx->source + start, end - start),
        .enclosing_func_qn = qn,
        .site_start_byte = start,
        .site_end_byte = end,
        .kind = kind,
    };
    cbm_usages_push(&ctx->result->usages, ctx->arena, usage);
}

static bool cbm_sqlite_trigger_table_visible(CBMExtractCtx *ctx, TSNode object, TSNode name) {
    TSNode parent = ts_node_parent(object);
    if (!ts_node_is_null(cbm_sqlite_relation_blob_alias(parent, ctx->source)))
        return false;
    if (cbm_sqlite_node_is(parent, "relation") &&
        !ts_node_is_null(cbm_sqlite_conflict_update_error(ts_node_parent(parent), ctx->source)))
        return false;
    if (cbm_sqlite_node_is(parent, "insert") &&
        !ts_node_is_null(cbm_find_child_by_kind(parent, "keyword_default")))
        return false;
    TSNode schema = ts_node_child_by_field_name(object, "schema", 6);
    if (!ts_node_is_null(schema)) {
        const char *kind = ts_node_type(parent);
        if ((strcmp(kind, "insert") == 0 || strcmp(kind, "from") == 0 ||
             (strcmp(kind, "relation") == 0 &&
              cbm_sqlite_node_is(ts_node_parent(parent), "update"))) &&
            (ctx->source[ts_node_start_byte(schema)] == '\'' ||
             ctx->source[ts_node_start_byte(name)] == '\''))
            return false;
        return cbm_sqlite_name_matches(schema, ctx->source, "main", 4);
    }
    return strcmp(ts_node_type(parent), "relation") != 0 ||
           !cbm_sql_relation_is_cte(ctx, parent, name, ctx->root);
}

static void cbm_sqlite_body_tables(CBMExtractCtx *ctx, TSNode node, const CBMSQLiteTrigger *trigger,
                                   const char *qn) {
    if (ts_node_end_byte(node) <= trigger->start || ts_node_start_byte(node) >= trigger->end)
        return;
    if (strcmp(ts_node_type(node), "object_reference") == 0) {
        TSNode relation = ts_node_parent(node);
        const char *parent = ts_node_type(relation);
        if (strcmp(parent, "relation") == 0 || strcmp(parent, "insert") == 0 ||
            strcmp(parent, "from") == 0) {
            TSNode name = ts_node_child_by_field_name(node, "name", 4);
            if (!ts_node_is_null(name) && cbm_sqlite_trigger_table_visible(ctx, node, name)) {
                TSNode update = ts_node_parent(relation);
                bool conflict = !trigger->temporary && !trigger->schema.end &&
                                !trigger->table_schema.end && !trigger->invalid_dml.end &&
                                !trigger->indexed_write && !ts_node_has_error(ctx->root) &&
                                cbm_sqlite_node_is(update, "update") &&
                                !ts_node_is_null(cbm_find_child_by_kind(update, "keyword_or"));
                cbm_sqlite_table_usage(ctx, qn, ts_node_start_byte(name), ts_node_end_byte(name),
                                       conflict ? CBM_USAGE_SQL_TABLE_TARGET : CBM_USAGE_VALUE);
            }
        }
        return;
    }
    uint32_t children = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < children; i++)
        cbm_sqlite_body_tables(ctx, ts_node_named_child(node, i), trigger, qn);
}

static bool cbm_sqlite_in_trigger(uint32_t start, uint32_t end, const CBMSQLiteTrigger *t) {
    return end > start && start >= t->start && end <= t->end;
}

static unsigned cbm_sqlite_row_image(const char *source, uint32_t start, uint32_t end) {
    if (end - start == 5) {
        char open = source[start], close = source[end - 1];
        if (((open == '"' || open == '`' || open == '\'') && close == open) ||
            (open == '[' && close == ']')) {
            start++;
            end--;
        }
    }
    CBMSQLiteScan scan = {.source = source, .token = {start, end, 0, 'w'}};
    if (cbm_sqlite_is(&scan, "NEW"))
        return CBM_SQLITE_ROW_NEW;
    return cbm_sqlite_is(&scan, "OLD") ? CBM_SQLITE_ROW_OLD : 0;
}

static unsigned cbm_sqlite_node_row_image(const char *source, TSNode node) {
    return ts_node_is_null(node)
               ? 0
               : cbm_sqlite_row_image(source, ts_node_start_byte(node), ts_node_end_byte(node));
}

/* Preserve offsets for SQLite row names the grammar cannot parse.
 * The lexer keeps comments and literal contents out of this pass. */
static void cbm_sqlite_project_row_names(const char *source, uint32_t start, uint32_t begin,
                                         uint32_t end, char *masked) {
    CBMSQLiteScan scan = {.source = source, .len = end, .at = start};
    CBMSQLiteToken previous = {0}, before_previous = {0}, third_previous = {0};
    bool body_started = false, select_statement = false;
    cbm_sqlite_next(&scan);
    while (scan.token.kind && scan.token.kind != '\x01') {
        CBMSQLiteToken token = scan.token;
        if (token.start >= begin && (!body_started || previous.kind == ';')) {
            body_started = true;
            select_statement = cbm_sqlite_is(&scan, "SELECT");
        }
        cbm_sqlite_next(&scan);
        if ((token.kind == 'q' || token.kind == 's') &&
            (source[token.start] == '[' || source[token.start] == '\'') &&
            cbm_sqlite_row_image(source, token.start, token.end)) {
            bool project = false;
            if (previous.kind != '.' && (previous.kind != 'w' || previous.end < token.start) &&
                scan.token.kind == '.') {
                CBMSQLiteScan after_dot = scan;
                CBMSQLiteToken column;
                cbm_sqlite_next(&after_dot);
                project = cbm_sqlite_identifier(&after_dot, &column);
            } else if (select_statement && scan.token.kind != '.') {
                /* shortcut: simple FROM/JOIN table aliases only, until the
                 * SQL grammar represents quoted aliases on other relations. */
                CBMSQLiteScan prefix = {.source = source, .token = previous};
                bool explicit_alias = cbm_sqlite_is(&prefix, "AS");
                CBMSQLiteToken table = explicit_alias ? before_previous : previous;
                prefix.token = explicit_alias ? third_previous : before_previous;
                project = (table.kind == 'w' || table.kind == 'q') &&
                          (cbm_sqlite_is(&prefix, "FROM") || cbm_sqlite_is(&prefix, "JOIN"));
            }
            if (project) {
                masked[token.start] = '"';
                masked[token.end - 1] = '"';
            }
        }
        third_previous = before_previous;
        before_previous = previous;
        previous = token;
    }
}

/* shortcut: combine compound SELECT arms until the grammar exposes each
 * arm's FROM clause as part of its own query node. */
static unsigned cbm_sqlite_shadowed_images(const char *source, TSNode node) {
    TSNode alias = ts_node_child_by_field_name(node, "alias", 5);
    unsigned images = cbm_sqlite_node_row_image(source, alias);
    if (strcmp(ts_node_type(node), "object_reference") == 0 &&
        strcmp(ts_node_type(ts_node_parent(node)), "field") != 0) {
        TSNode name = ts_node_child_by_field_name(node, "name", 4);
        images |= cbm_sqlite_node_row_image(source, name);
    }
    uint32_t n = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < n; i++) {
        TSNode child = ts_node_named_child(node, i);
        if (strcmp(ts_node_type(child), "subquery") != 0)
            images |= cbm_sqlite_shadowed_images(source, child);
    }
    return images;
}

static void cbm_sqlite_row_columns(CBMExtractCtx *ctx, TSNode node, unsigned row_images,
                                   unsigned visible, const char *table, const char *owner) {
    const char *kind = ts_node_type(node);
    /* SQLite checks the trigger row before looking in an enclosing query. */
    if (strcmp(kind, "subquery") == 0)
        visible = row_images & ~cbm_sqlite_shadowed_images(ctx->source, node);
    if (visible && strcmp(kind, "field") == 0) {
        TSNode qualifier = cbm_find_child_by_kind(node, "object_reference");
        if (!ts_node_is_null(qualifier) && ts_node_named_child_count(qualifier) == 1) {
            TSNode prefix = ts_node_child_by_field_name(qualifier, "name", 4);
            TSNode column = ts_node_child_by_field_name(node, "name", 4);
            if (!ts_node_is_null(column) &&
                (visible & cbm_sqlite_node_row_image(ctx->source, prefix))) {
                CBMUsage usage = {
                    .ref_name = table,
                    .enclosing_func_qn = owner,
                    .site_start_byte = ts_node_start_byte(column),
                    .site_end_byte = ts_node_end_byte(column),
                    .kind = CBM_USAGE_SQL_TRIGGER_COLUMN,
                    .source_origin = CBM_SOURCE_ORIGIN_RAW,
                };
                cbm_usages_push(&ctx->result->usages, ctx->arena, usage);
            }
        }
        return;
    }
    uint32_t n = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < n; i++)
        cbm_sqlite_row_columns(ctx, ts_node_named_child(node, i), row_images, visible, table,
                               owner);
}

static void cbm_sqlite_statement_columns(CBMExtractCtx *ctx, TSNode node, const CBMSQLiteTrigger *t,
                                         const char *table, const char *owner) {
    unsigned visible = t->row_images & ~cbm_sqlite_shadowed_images(ctx->source, node);
    cbm_sqlite_row_columns(ctx, node, t->row_images, visible, table, owner);
}

static void cbm_sqlite_trigger_where_columns(CBMExtractCtx *ctx, TSNode where, const char *table,
                                             const char *owner) {
    if (ts_node_is_null(where))
        return;
    TSNode predicate = ts_node_child_by_field_name(where, "predicate", 9);
    /* shortcut: direct operands only, until nested expression scopes have a column binder. */
    if (!cbm_sqlite_node_is(predicate, "binary_expression"))
        return;
    TSNode operands[] = {ts_node_child_by_field_name(predicate, "left", 4),
                         ts_node_child_by_field_name(predicate, "right", 5)};
    for (size_t i = 0; i < sizeof(operands) / sizeof(operands[0]); i++) {
        TSNode field = operands[i];
        if (!cbm_sqlite_node_is(field, "field") || ts_node_named_child_count(field) != 1)
            continue;
        TSNode name = ts_node_child_by_field_name(field, "name", 4);
        if (!cbm_sqlite_node_is(name, "identifier") ||
            ctx->source[ts_node_start_byte(name)] == '\'')
            continue;
        CBMUsage usage = {
            .ref_name = table,
            .enclosing_func_qn = owner,
            .site_start_byte = ts_node_start_byte(name),
            .site_end_byte = ts_node_end_byte(name),
            .kind = CBM_USAGE_SQL_TRIGGER_WHERE_COLUMN,
            .source_origin = CBM_SOURCE_ORIGIN_RAW,
        };
        cbm_usages_push(&ctx->result->usages, ctx->arena, usage);
    }
}

/* Prove a single-target UPDATE on the trigger's own unqualified table. */
static void cbm_sqlite_trigger_update_columns(CBMExtractCtx *ctx, TSNode statement,
                                              const CBMSQLiteTrigger *t, const char *table,
                                              const char *owner) {
    TSNode update = ts_node_named_child(statement, 0);
    if (!cbm_sqlite_node_is(update, "update") || t->indexed_write || t->invalid_dml.end ||
        !ts_node_is_null(cbm_sqlite_next_named(update)))
        return;
    TSNode keyword = ts_node_named_child(update, 0);
    if (!cbm_sqlite_node_is(keyword, "keyword_update"))
        return;
    TSNode relation = cbm_sqlite_next_named(keyword);
    if (!cbm_sqlite_node_is(relation, "relation") || ts_node_named_child_count(relation) != 1)
        return;
    TSNode set = cbm_sqlite_next_named(relation);
    TSNode object = cbm_find_child_by_kind(relation, "object_reference");
    if (!cbm_sqlite_node_is(set, "keyword_set") || ts_node_is_null(object) ||
        ts_node_named_child_count(object) != 1)
        return;
    TSNode name = ts_node_child_by_field_name(object, "name", 4);
    const char *target_key = cbm_sqlite_node_key(ctx, name);
    const char *table_key = cbm_sql_identifier_key(ctx->arena, table, strlen(table));
    if (!target_key || !table_key || strcmp(target_key, table_key) != 0)
        return;

    TSNode where = {0};
    for (TSNode entry = cbm_sqlite_next_named(set); !ts_node_is_null(entry);
         entry = cbm_sqlite_next_named(entry)) {
        if (cbm_sqlite_node_is(entry, "where") && ts_node_is_null(cbm_sqlite_next_named(entry))) {
            where = entry;
            break;
        }
        if (!cbm_sqlite_node_is(entry, "assignment"))
            return;
        TSNode left = ts_node_child_by_field_name(entry, "left", 4);
        if (!cbm_sqlite_node_is(left, "field") || ts_node_named_child_count(left) != 1)
            return;
        TSNode right = ts_node_child_by_field_name(entry, "right", 5);
        TSNode column = ts_node_child_by_field_name(left, "name", 4);
        if (ts_node_is_null(column) || ts_node_is_null(right) ||
            cbm_sqlite_bare_default(right, ctx->source))
            return;
    }
    for (TSNode entry = cbm_sqlite_next_named(set); cbm_sqlite_node_is(entry, "assignment");
         entry = cbm_sqlite_next_named(entry)) {
        TSNode left = ts_node_child_by_field_name(entry, "left", 4);
        TSNode column = ts_node_child_by_field_name(left, "name", 4);
        CBMUsage usage = {
            .ref_name = table,
            .enclosing_func_qn = owner,
            .site_start_byte = ts_node_start_byte(column),
            .site_end_byte = ts_node_end_byte(column),
            .kind = CBM_USAGE_SQL_TRIGGER_SET_COLUMN,
            .source_origin = CBM_SOURCE_ORIGIN_RAW,
        };
        cbm_usages_push(&ctx->result->usages, ctx->arena, usage);
    }
    cbm_sqlite_trigger_where_columns(ctx, where, table, owner);
}

static void cbm_sqlite_native_trigger_columns(CBMExtractCtx *ctx, TSNode node,
                                              const CBMSQLiteTrigger *t, const char *table,
                                              const char *owner) {
    TSNode block = cbm_find_child_by_kind(node, "block");
    if (ts_node_is_null(block) || ts_node_start_byte(block) != t->begin)
        return;
    if (t->condition != UINT32_MAX) {
        TSNode when = cbm_find_child_by_kind(node, "keyword_when");
        TSNode condition = ts_node_is_null(when) ? when : ts_node_next_named_sibling(when);
        if (ts_node_is_null(condition) || ts_node_start_byte(condition) != t->condition ||
            ts_node_end_byte(condition) > t->begin)
            return;
        cbm_sqlite_statement_columns(ctx, condition, t, table, owner);
    }
    uint32_t n = ts_node_named_child_count(block);
    for (uint32_t i = 0; i < n; i++) {
        TSNode statement = ts_node_named_child(block, i);
        if (strcmp(ts_node_type(statement), "statement") == 0 &&
            ts_node_end_byte(statement) <= t->closing) {
            cbm_sqlite_statement_columns(ctx, statement, t, table, owner);
            cbm_sqlite_trigger_update_columns(ctx, statement, t, table, owner);
        }
    }
}

static void cbm_sqlite_trigger_columns(CBMExtractCtx *ctx, const CBMSQLiteTrigger *t,
                                       const char *owner) {
    CBMSQLiteScan trigger_schema = {.source = ctx->source, .token = t->schema};
    CBMSQLiteScan table_schema = {.source = ctx->source, .token = t->table_schema};
    /* shortcut: the same-file table map only proves unqualified main declarations. */
    if (!owner || t->temporary || t->instead_of ||
        (t->schema.end && !cbm_sqlite_is(&trigger_schema, "MAIN")) ||
        (t->table_schema.end && !cbm_sqlite_is(&table_schema, "MAIN")))
        return;
    /* The projected statements are children of the file, even for WHEN. */
    TSNode first = ts_node_first_named_child_for_byte(ctx->root, t->start);
    TSNode statement = first;
    for (; !ts_node_is_null(statement) && ts_node_start_byte(statement) < t->closing;
         statement = ts_node_next_named_sibling(statement)) {
        if (ts_node_has_error(statement))
            return;
    }
    const char *table =
        cbm_arena_strndup(ctx->arena, ctx->source + t->table.start, t->table.end - t->table.start);
    if (!table)
        return;
    if (t->update_of_end) {
        CBMSQLiteScan scan = {.source = ctx->source, .at = t->update_of, .len = t->update_of_end};
        for (cbm_sqlite_next(&scan); scan.token.kind; cbm_sqlite_next(&scan)) {
            if (scan.token.kind == ',')
                continue;
            CBMUsage usage = {
                .ref_name = table,
                .enclosing_func_qn = owner,
                .site_start_byte = scan.token.start,
                .site_end_byte = scan.token.end,
                .kind = CBM_USAGE_SQL_TRIGGER_OF_COLUMN,
                .source_origin = CBM_SOURCE_ORIGIN_RAW,
            };
            cbm_usages_push(&ctx->result->usages, ctx->arena, usage);
        }
    }
    for (statement = first;
         !ts_node_is_null(statement) && ts_node_start_byte(statement) < t->closing;
         statement = ts_node_next_named_sibling(statement)) {
        if (strcmp(ts_node_type(statement), "statement") != 0 ||
            !cbm_sqlite_in_trigger(ts_node_start_byte(statement), ts_node_end_byte(statement), t))
            continue;
        TSNode native = cbm_find_child_by_kind(statement, "create_trigger");
        if (!ts_node_is_null(native)) {
            if (ts_node_start_byte(native) == t->start)
                cbm_sqlite_native_trigger_columns(ctx, native, t, table, owner);
        } else {
            cbm_sqlite_statement_columns(ctx, statement, t, table, owner);
            if (ts_node_start_byte(statement) >= t->begin + 5)
                cbm_sqlite_trigger_update_columns(ctx, statement, t, table, owner);
        }
    }
}

static void cbm_sqlite_extract_trigger(CBMExtractCtx *ctx, const CBMSQLiteTrigger *t) {
    const char *name =
        cbm_arena_strndup(ctx->arena, ctx->source + t->name.start, t->name.end - t->name.start);
    const char *schema = t->schema.end > t->schema.start
                             ? cbm_arena_strndup(ctx->arena, ctx->source + t->schema.start,
                                                 t->schema.end - t->schema.start)
                         : t->temporary ? "temp"
                                        : "main";
    const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s.%s", ctx->module_qn, schema, name);
    CBMDefinition def = {
        .name = name,
        .qualified_name = qn,
        .label = "Function",
        .file_path = ctx->rel_path,
        .start_line = t->start_line,
        .end_line = t->end_line,
        .lines = (int)(t->end_line - t->start_line + 1),
        .is_exported = true,
        .is_test = ctx->result->is_test_file,
    };
    cbm_defs_push(&ctx->result->defs, ctx->arena, def);
    for (int i = 0; i < ctx->result->calls.count; i++) {
        CBMCall *call = &ctx->result->calls.items[i];
        if (cbm_sqlite_in_trigger(call->site_start_byte, call->site_end_byte, t))
            call->enclosing_func_qn = qn;
    }
    CBMUsageArray *usages = &ctx->result->usages;
    int kept = 0;
    for (int i = 0; i < usages->count; i++) {
        CBMUsage usage = usages->items[i];
        if (cbm_sqlite_in_trigger(usage.site_start_byte, usage.site_end_byte, t)) {
            TSNode usage_name = ts_node_named_descendant_for_byte_range(
                ctx->root, usage.site_start_byte, usage.site_end_byte);
            TSNode parent = ts_node_parent(usage_name);
            if (!ts_node_is_null(parent) && strcmp(ts_node_type(parent), "cte") == 0 &&
                ts_node_eq(usage_name, cbm_find_child_by_kind(parent, "identifier")))
                continue;
            if (!ts_node_is_null(parent) && strcmp(ts_node_type(parent), "object_reference") == 0 &&
                ts_node_eq(usage_name, ts_node_child_by_field_name(parent, "name", 4)) &&
                !cbm_sqlite_trigger_table_visible(ctx, parent, usage_name))
                continue;
            usage.enclosing_func_qn = qn;
        }
        usages->items[kept++] = usage;
    }
    usages->count = kept;
    for (int i = 0; i < ctx->result->resolved_calls.count; i++) {
        CBMResolvedCall *call = &ctx->result->resolved_calls.items[i];
        if (cbm_sqlite_in_trigger(call->site_start_byte, call->site_end_byte, t))
            call->caller_qn = qn;
    }
    cbm_sqlite_table_usage(ctx, qn, t->table.start, t->table.end, CBM_USAGE_VALUE);
    cbm_sqlite_body_tables(ctx, ctx->root, t, qn);
    cbm_sqlite_trigger_columns(ctx, t, qn);
}

static bool cbm_sqlite_walk_triggers(const char *source, int source_len, char *masked,
                                     CBMExtractCtx *ctx) {
    if (!source || source_len <= 0)
        return false;
    CBMSQLiteScan s = {.source = source, .len = (uint32_t)source_len, .line = 1};
    cbm_sqlite_next(&s);
    bool changed = false, statement_start = true;
    while (s.token.kind && s.token.kind != '\x01') {
        CBMSQLiteScan candidate = s;
        CBMSQLiteTrigger trigger;
        if (statement_start && cbm_sqlite_is(&s, "CREATE") &&
            cbm_sqlite_trigger(&candidate, &trigger)) {
            /* Projecting a trigger as top-level SQL would accept forbidden DML forms. */
            if (masked && !trigger.indexed_write && !trigger.invalid_dml.end) {
                uint32_t header_end =
                    trigger.condition == UINT32_MAX ? trigger.begin + 5 : trigger.condition;
                cbm_sqlite_mask(masked, trigger.start, header_end);
                if (trigger.condition != UINT32_MAX) {
                    memcpy(masked + trigger.start, "SELECT", 6);
                    uint32_t opening = trigger.start + 6;
                    while (opening < trigger.condition &&
                           (masked[opening] == '\r' || masked[opening] == '\n'))
                        opening++;
                    masked[opening] = '(';
                    cbm_sqlite_mask(masked, trigger.begin, trigger.begin + 5);
                    memcpy(masked + trigger.begin, ");", 2);
                }
                cbm_sqlite_mask(masked, trigger.closing, trigger.end);
                uint32_t qualifier_start =
                    trigger.condition == UINT32_MAX ? trigger.begin + 5 : trigger.condition;
                cbm_sqlite_project_row_names(source, qualifier_start, trigger.begin + 5,
                                             trigger.closing, masked);
                changed = true;
            }
            if (ctx)
                cbm_sqlite_extract_trigger(ctx, &trigger);
            s = candidate;
            statement_start = true;
            continue;
        }
        statement_start = s.token.kind == ';';
        cbm_sqlite_next(&s);
    }
    return changed;
}

static bool cbm_sqlite_trigger_compat_source(const char *source, int source_len, char *masked) {
    return cbm_sqlite_walk_triggers(source, source_len, masked, NULL);
}

static void cbm_extract_sqlite_triggers(CBMExtractCtx *ctx) {
    if (ctx->language == CBM_LANG_SQL)
        (void)cbm_sqlite_walk_triggers(ctx->source, ctx->source_len, NULL, ctx);
}

#endif
