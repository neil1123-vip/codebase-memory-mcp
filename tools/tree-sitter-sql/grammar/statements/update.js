import { comma_list, paren_list, wrapped_in_parenthesis } from "../helpers.js";

export default {

  _update_statement: $ => seq(
    $.update,
    optional($.returning),
  ),

  update: $ => seq(
    $.keyword_update,
    optional($.keyword_only),
    choice(
      $._mysql_update_statement,
      $._postgres_update_statement,
    ),
  ),

  _sqlite_update_conflict: $ => seq($.keyword_or, choice($.keyword_abort, $.keyword_fail,
    $.keyword_ignore, $.keyword_replace, $.keyword_rollback)),

  _sqlite_conflict_update_target: $ => seq(
    $._sqlite_table_target,
    optional($._sqlite_dml_alias),
    optional($.sqlite_index_selection),
  ),

  update_columns: $ => paren_list(choice(
    $.identifier,
    alias($._bracket_name, $.identifier),
    alias($._single_quoted_ddl_name, $.identifier),
  ), true),

  _tuple_assignment: $ => seq(
    field('left', $.update_columns),
    '=',
    field('right', choice($._expression, prec.dynamic(1, alias($._tuple_values, $.subquery)))),
  ),

  _tuple_values: $ => wrapped_in_parenthesis($.values),

  _update_set_values: $ => seq(
    $.keyword_set,
    comma_list(choice($.assignment, alias($._tuple_assignment, $.assignment)), true),
  ),

  _mysql_update_statement: $ => prec(0,
    seq(
      comma_list(alias($._unindexed_relation, $.relation), true),
      repeat($.join),
      $._update_set_values,
      optional($.where),
    ),
  ),

  _postgres_update_statement: $ => prec(1,
    seq(
      alias($._unindexed_relation, $.relation),
      $._update_set_values,
      optional($.from),
    ),
  ),

  _sqlite_indexed_update_statement: $ => seq(
    alias($._sqlite_indexed_update, $.update),
    optional($.returning),
  ),

  _sqlite_indexed_update: $ => seq(
    $.keyword_update,
    choice(
      alias($._sqlite_indexed_target, $.relation),
      seq($._sqlite_update_conflict, alias($._sqlite_conflict_update_target, $.relation)),
    ),
    $._update_set_values,
    optional(choice($.from, $.where)),
  ),

};
