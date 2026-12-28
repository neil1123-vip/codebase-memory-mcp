# SQLite Support Matrix

This corpus is the SQLite acceptance boundary for the generic SQL extractor.
The syntax reference is the bundled SQLite **3.51.3**
(`vendored/sqlite3/sqlite3.h`), not a claim to support every SQL dialect or every
SQLite statement. The parser is the repository's vendored SQL tree-sitter
grammar; the bounded compatibility projections live in
`internal/cbm/extract_sqlite.h` and `internal/cbm/cbm.c`.

| Construct | Accepted corpus | Structure and position contract |
| --- | --- | --- |
| CREATE TABLE, foreign key, CHECK | `schema.sql` | Table entities; column names, referenced table/column tokens, and CHECK field nodes retain original byte spans. |
| Ordinary typeless CREATE TABLE columns | `sqlite_typeless_columns_keep_constraints_and_spans` | Bare columns and columns with supported constraints retain the `column_definition` node and original source spans. |
| Named and unnamed column and table foreign keys with optional deferral | `sqlite_foreign_key_compat_preserves_reference_and_call_spans` | Prepare validates the original SQLite CREATE TABLE. References, comments, and CHECK calls keep their original spans. |
| Implicit column and table foreign keys | `pipeline_sqlite_foreign_columns_sequential`, `pipeline_sqlite_foreign_columns_parallel` | Child columns bind to a proven primary key in the same file in declared column order when the lists have equal length. Each Field usage records the parent table token and sets `sql_foreign_implicit`. |
| Multiple inline foreign keys on one column | `pipeline_sqlite_foreign_columns_sequential`, `pipeline_sqlite_foreign_columns_parallel` | Each distinct proven parent receives its own table and Field usage. Explicit references use the named parent column's span. Implicit references use the parent table's span. |
| Multiple foreign keys between the same two columns | `pipeline_sqlite_foreign_columns_sequential`, `pipeline_sqlite_foreign_columns_parallel` | One Field usage preserves the original representative span and adds `sql_foreign_sites` for multiple distinct occurrences. Entries are `[start_byte, end_byte, implicit]` tuples in source order. |
| Quoted table and column binding | `pipeline_sqlite_quoted_schema_bindings_sequential`, `pipeline_sqlite_quoted_schema_bindings_parallel`, `sqlite_doubled_identifier_quotes_preserve_foreign_key_spans` | Double quotes and backticks bind across equivalent spellings in complete AST nodes, including spaces, dots, and doubled quote delimiters in names. Single quotes also bind in column declarations recognized as names. Duplicate declarations and graph identities remain ambiguous. |
| Bracketed schema identifiers | `sqlite_bracketed_schema_names_preserve_foreign_key_spans` | CREATE TABLE, ALTER TABLE, and foreign-key name positions preserve bracketed identifiers and their original byte ranges. Explicit and implicit foreign keys follow the same same-file binding rules as other quoted names. |
| Foreign keys in transaction-wrapped dumps | `pipeline_sqlite_quoted_schema_bindings_sequential`, `pipeline_sqlite_quoted_schema_bindings_parallel`, `sqlite_explicit_end_transactions_preserve_foreign_key_spans` | Complete top-level `BEGIN` / `COMMIT` transactions and `BEGIN` / `END` transactions with an explicit `TRANSACTION` keyword contribute same-file bindings. Bare `BEGIN` / `END` remains a SQL block. Rollback and unsupported savepoint boundaries stay outside schema binding. |
| SQLite CREATE TABLE constraint conflict clauses | `sqlite_conflict_clauses_preserve_constraint_calls` | Prepare validates the original statement. The compatibility parse preserves comments and CHECK call spans. |
| Typed and typeless generated columns in SQLite CREATE TABLE | `sqlite_generated_columns_keep_call_spans_and_report_errors` | The grammar preserves expression call spans. With SQLite dialect evidence, prepare checks the original column list and reports invalid generated clauses. |
| CREATE VIEW with FROM/JOIN aliases | `schema.sql` | View entity and table lineage usages; each relation occurrence has its own original token span. |
| CREATE TABLE AS SELECT | `schema.sql` | Table entity and source-table lineage with an original token span. |
| ALTER TABLE ADD COLUMN, including typeless columns | `schema.sql`, `sqlite_typeless_alter_keeps_collation_calls_and_errors` | Column names, defaults, collations and CHECK calls retain original spans. SQLite-specific diagnostics cover typeless PRIMARY KEY/UNIQUE and proven same-file STRICT tables. |
| Column COLLATE in CREATE TABLE and ADD COLUMN | `sqlite_typeless_alter_keeps_collation_calls_and_errors` | The collation name retains its own source span, including when an application registers it separately. |
| ALTER TABLE RENAME COLUMN, DROP COLUMN | `schema.sql` | Grammar-owned ALTER nodes and old/new column tokens retain original spans. These statements do not simulate schema changes. |
| Literal, signed, bare, NULL/boolean, CURRENT_TIMESTAMP, and parenthesized function defaults | `schema.sql` | Original default/call spans remain usable; grammar-owned literals/keywords are preserved and bare SQLite defaults are literals, never column references. |
| AUTOINCREMENT, WITHOUT ROWID, DEFAULT before NOT NULL | `schema.sql` | Bounded compatibility preserves column-name and expression positions. Projected keywords are not promised as AST nodes. |
| STRICT and STRICT combined with WITHOUT ROWID in either order | `sqlite_strict_options_preserve_calls_and_real_errors` | SQLite prepare validates the original CREATE TABLE statement before projection. CHECK calls keep their original spans. |
| AFTER UPDATE OF, WHEN, CASE, UPDATE/INSERT/DELETE/SELECT body | `triggers.sql` | Trigger Function entity; header/body table usages and calls retain their exact scope and byte spans. NEW/OLD fields remain grammar expression nodes. |
| TEMP INSTEAD OF INSERT trigger on a view | `triggers.sql` | Separate temporary-trigger identity; view target and inserted table are separate occurrences. |
| Broken DEFAULT, ALTER, trigger header/body | `malformed.sql` | Parse diagnostics remain visible; valid neighboring Table/trigger entities, calls, table references, and scope boundaries survive. |

## Checks

`tests/test_parse_coverage.c` runs these corpus tests:

- `sqlite_corpus_schema_keeps_ddl_columns_references_and_spans`
- `sqlite_corpus_trigger_entities_relations_and_spans`
- `sqlite_corpus_damage_preserves_adjacent_entities_and_scopes`
- `sqlite_corpus_prepare_is_a_syntax_reference_without_execution`

The first checks grammar structures independently from extraction diagnostics.
The next two check extracted entities, per-occurrence usages, calls, and scope.
`tests/test_extraction.c` additionally checks repeated references to the same
table from a view and CREATE TABLE AS SELECT, so one zero-span or collapsed
lineage occurrence cannot pass.

The prepare test opens an isolated in-memory SQLite connection, disables
extension loading, prepares selected original statements, and finalizes them.
It never calls `sqlite3_step` or executes fixture SQL. Accepted CREATE TABLE and
CREATE VIEW statements must prepare; malformed CREATE TABLE DEFAULT syntax
must fail at a syntax offset. A metadata check confirms that the
prepared CREATE TABLE created no table.

ALTER and trigger preparation also depends on an existing schema, including
some syntax errors that SQLite reaches only after looking up the table.
This prepare-only test does not create that schema or treat a missing-table
error as proof of syntax acceptance. Their original grammar structure and
extracted relationships are checked by the other corpus tests.

## Limits

SQL references here are static extraction facts. Explicit foreign-key columns
and trigger NEW/OLD references can produce Field usages when extraction proves
their identity in the same file. References that depend on schema history stay
outside column binding.
ALTER does not maintain a historical schema or resolve renamed columns.
User function calls are extracted without executing or registering them.
The corpus does not cover virtual tables, attached-database name binding, or
all SQLite trigger rules. Bracketed names in general SQL expressions and
single-quoted table names still have grammar gaps. Named transactions such as `END TRANSACTION name`
stay outside schema binding. Bare `ADD name CHECK`
shares syntax with another dialect's named constraint; `ADD COLUMN name CHECK`
selects the SQLite column form unambiguously.

SQLite default diagnostics require existing dialect evidence such as PRAGMA,
WITHOUT ROWID, or INTEGER PRIMARY KEY AUTOINCREMENT. Other SQL dialects retain
their generic grammar behavior. Existing SQL tests separately verify that
SQLite recovery does not silently apply to unmarked generic SQL.

A clean parse is not a completeness proof. A recovered definition inside a
damaged statement is not proof that SQLite accepts that statement. ERROR/MISSING
diagnostics and structure assertions are separate acceptance checks.

Syntax references:

- https://www.sqlite.org/lang_createtable.html
- https://www.sqlite.org/lang_altertable.html
- https://www.sqlite.org/lang_createtrigger.html
- https://www.sqlite.org/c3ref/prepare.html
