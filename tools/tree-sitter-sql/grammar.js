/*
 * cbm self-maintained fork of tree-sitter-sql (SQLite migration syntax, #2246)
 *
 * Copyright (c) 2021 Derek Stride              (tree-sitter-sql, MIT)
 * Copyright (c) 2026 DeusData                  (the "cbm fork (#2246)" hunks in grammar/)
 *
 * The VENDORED parser ships upstream's MIT LICENSE byte-identical; our copyright
 * for the patch lives here, with the source, and in THIRD_PARTY.md.
 *
 * Fork provenance (pinned; the commit this repo vendored before the fork):
 *   DerekStride/tree-sitter-sql @ 851e9cb257ba7c66cc8c14214a31c44d2f1e954e
 *   (v0.3.11; upstream's gh-pages "deploy: 3c99273f9b32" commit, whose grammar
 *   sources are byte-identical to main @ 3c99273f9b32a00e38a737e8a0dd37397f931916)
 *     grammar.js     -> upstream + patches/sqlite-dialect.patch
 *     grammar/*.js   -> upstream + patches/sqlite-dialect.patch
 *     src/scanner.c  -> upstream + patches/sqlite-dialect.patch, including the
 *                       start_tag leak fix and SQLite expression qualifiers
 *
 * The patch (and nothing else) differs from upstream. Upstream rejected forms
 * that valid SQLite migrations use, so those files became ERROR nodes and were
 * flagged parse_partial: PRAGMA; AUTOINCREMENT (upstream's own c042cde1e2a6,
 * after our pin); a column named `key` after the first column; WITHOUT ROWID;
 * a trigger's BEGIN ... END body and its unparenthesized WHEN; INSERT OR
 * <conflict>; CREATE VIRTUAL TABLE ... USING module(...), aliased to
 * create_table. Every upstream node keeps its type and shape; the new nodes
 * are pragma_statement and module_argument.
 * On an upstream bump: re-fetch the pinned grammar.js, grammar/ and src/scanner.c,
 * re-apply the patch, regenerate, re-run test/corpus plus upstream's corpus --
 * and drop each hunk upstream has absorbed.
 *
 * Regenerate with exactly this CLI version (ABI 15, the runtime ceiling; the
 * output is pinned by SHA-256 in scripts/vendored-checksums.txt):
 *   cd tools/tree-sitter-sql
 *   npx tree-sitter-cli@0.25.10 generate
 *   npx tree-sitter-cli@0.25.10 test
 *   python3 ../../scripts/compact-sql-parser.py src/parser.c
 *   cp src/scanner.c ../../internal/cbm/vendored/grammars/sql/scanner.c
 */

import keyword_rules from "./grammar/keywords.js";
import type_rules from "./grammar/types.js";
import column_list_rules from "./grammar/column-lists.js";
import expression_rules from "./grammar/expressions.js";
import transaction_rules from "./grammar/transactions.js";
import statement_rules from "./grammar/statements/index.js";

export default grammar({
  name: 'sql',

  extras: $ => [
    /\s\n/,
    /\s/,
    $.comment,
    $.marginalia,
  ],


  externals: $ => [
    $._dollar_quoted_string_start_tag,
    $._dollar_quoted_string_end_tag,
    $._dollar_quoted_string,
    $._sqlite_quoted_qualifier,
    $._column_constraint_not,
    $._default_error_sentinel,
  ],

  conflicts: $ => [
    // ALTER TABLE ADD name CHECK(...) can introduce a column or a constraint.
    [$._column, $.add_constraint],
    [$.object_reference, $._qualified_field],
    [$.object_reference, $.sqlite_column_qualifier],
    [$.sqlite_quoted_table_qualifier, $.sqlite_quoted_schema_qualifier],
    [$.object_reference, $.sqlite_column_qualifier, $.sqlite_quoted_schema_qualifier],
    [$.field, $._qualified_field],
    [$._column, $._qualified_field],
    [$.object_reference],
    [$.object_reference, $._sqlite_dml_table],
    [$._table_relation, $._sqlite_table_target],
    [$.delete, $._sqlite_indexed_delete],
    [$.join, $._join_without_constraint],
    [$.relation, $._join_without_constraint],
    [$._relation_source, $._join_without_constraint],
    // ON may belong to the CROSS JOIN or the surrounding INSERT.
    [$.cross_join],
    [$.between_expression, $.binary_expression],
    [$.binary_expression, $._alias],
    [$._integer],
    [$._decimal_number],
    [$.object_reference, $.update_columns],
    [$.time],
    [$.timestamp],
  ],

  precedences: $ => [
    [
      'unary_sign',
      'postfix_collate',
      'binary_is',
      'unary_not',
      'binary_exp',
      'binary_times',
      'binary_plus',
      'unary_other',
      'binary_other',
      'like_escape_operand',
      'binary_in',
      'binary_compare',
      'binary_relation',
      'pattern_matching',
      'between',
      'postfix_null',
      'clause_connective',
      'clause_disjunctive',
    ],
  ],

  word: $ => $._identifier,

  rules: {
    program: $ => choice(
      seq(
        // any number of transactions, statements, or blocks with a terminating ;
        repeat(
          seq(
            choice(
              $.transaction,
              alias($._end_transaction, $.transaction),
              alias($._sqlite_mode_transaction, $.transaction),
              alias($._program_statement, $.statement),
              alias($._program_block, $.block),
            ),
            ';',
          ),
        ),
        // A SQLite transaction command may be sent on its own at EOF.
        optional(
          choice(alias($._program_statement, $.statement), alias($._program_block, $.block),
                 alias($._end_transaction, $.transaction),
                 alias($._sqlite_mode_transaction, $.transaction),
                 seq(alias($._sqlite_mode_begin, $.begin_transaction), optional(';'))),
        ),
      ),
      seq(choice(alias($._commit, $.commit_transaction),
                 alias($._rollback, $.rollback_transaction)), optional(';')),
    ),

    comment: _ => /--.*/,
    // https://stackoverflow.com/questions/13014947/regex-to-match-a-c-style-multiline-comment
    marginalia: _ => /\/\*[^*]*\*+(?:[^/*][^*]*\*+)*\//,

    ...keyword_rules,
    ...type_rules,
    ...column_list_rules,
    ...expression_rules,
    ...transaction_rules,
    ...statement_rules,

  }

});
