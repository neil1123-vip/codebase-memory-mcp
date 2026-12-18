import { comma_list, optional_parenthesis, paren_list, wrapped_in_parenthesis } from "../helpers.js";

const outer_join_type = $ => choice(
  $.keyword_left,
  seq($.keyword_full, $.keyword_outer),
  seq($.keyword_left, $.keyword_outer),
  $.keyword_right,
  seq($.keyword_right, $.keyword_outer),
  $.keyword_full,
);

const join_type = $ => choice(outer_join_type($), $.keyword_inner);

const join_target = $ => seq(
  optional(join_type($)),
  $.keyword_join,
  $._relation_source,
  optional($.index_hint),
);

export default {

  _cte: $ => seq(
      $.keyword_with,
      optional($.keyword_recursive),
      $.cte,
      repeat(
          seq(
            ',',
            $.cte,
          ),
      ),
  ),

  cte: $ => seq(
    $._schema_identifier,
    optional(paren_list(field("argument", $.identifier))),
    $.keyword_as,
    optional(
      seq(
        optional($.keyword_not),
        $.keyword_materialized,
      ),
    ),
    wrapped_in_parenthesis(
      alias(
        choice($._dml_read, $._dml_write),
        $.statement,
      ),
    ),
  ),

  set_operation: $ => seq(
    $._select_statement,
    repeat1(
      seq(
        field(
          "operation",
          choice(
            seq($.keyword_union, optional($.keyword_all)),
            $.keyword_except,
            $.keyword_intersect,
          ),
        ),
        $._select_statement,
      ),
    ),
  ),

  _select_statement: $ => optional_parenthesis($._bare_select_statement),

  _bare_select_statement: $ => seq(
    $.select,
    optional(seq($.keyword_into, $.select_expression)),
    optional($.from),
  ),

  select: $ => seq(
    $.keyword_select,
    seq(
      optional($.keyword_distinct),
      $.select_expression,
    ),
  ),

  select_expression: $ => seq(
    $._select_term,
    repeat(
      seq(
        ',',
        $._select_term,
      ),
    ),
  ),

  _select_term: $ => choice($.term, alias($._quoted_projection_term, $.term)),

  _quoted_projection_term: $ => choice(
    seq(field('value', $._expression), $.keyword_as, $._quoted_projection_alias),
    seq(field('value', choice(
      alias($._number_or_boolean_literal, $.literal),
      $.case,
      $.cast,
      $.parenthesized_expression,
    )), $._quoted_projection_alias),
  ),

  _number_or_boolean_literal: $ => choice(
    $._integer, $._decimal_number, $.keyword_true, $.keyword_false, $.keyword_null,
  ),

  _quoted_projection_alias: $ => field('alias', alias($._single_quoted_ddl_name, $.identifier)),

  term: $ => seq(
    field(
      'value',
      choice(
        $.all_fields,
        $._expression,
      ),
    ),
    optional($._alias),
  ),

  all_fields: $ => seq(
    optional(
      seq(
        choice($.object_reference, alias($.sqlite_quoted_table_qualifier, $.object_reference)),
        '.',
      ),
    ),
    '*',
  ),

  partition_by: $ => seq(
      $.keyword_partition,
      $.keyword_by,
      comma_list($._expression, true),
  ),

  frame_definition: $ => seq(
      choice(
        seq(
          $.keyword_unbounded,
          $.keyword_preceding,
        ),
        seq(
            field("start",
              choice(
                $.identifier,
                $.binary_expression,
                alias($._literal_string, $.literal),
                alias($._integer, $.literal)
              )
            ),
            $.keyword_preceding,
        ),
        $._current_row,
        seq(
            field("end",
              choice(
                $.identifier,
                $.binary_expression,
                alias($._literal_string, $.literal),
                alias($._integer, $.literal)
              )
            ),
            $.keyword_following,
        ),
        seq(
          $.keyword_unbounded,
          $.keyword_following,
        ),
      ),
  ),

  window_frame: $ => seq(
      choice(
          $.keyword_range,
          $.keyword_rows,
          $.keyword_groups,
      ),

      choice(
          seq(
              $.keyword_between,
              $.frame_definition,
              optional(
                seq(
                  $.keyword_and,
                  $.frame_definition,
                )
              )
          ),
          seq(
              $.frame_definition,
          )
      ),
      optional(
          choice(
              $._exclude_current_row,
              $._exclude_group,
              $._exclude_ties,
              $._exclude_no_others,
          ),
      ),
  ),

  window_clause: $ => seq(
      $.keyword_window,
      $.identifier,
      $.keyword_as,
      $.window_specification,
  ),

  window_specification: $ => wrapped_in_parenthesis(
    seq(
      optional($.partition_by),
      optional($.order_by),
      optional($.window_frame),
    ),
  ),

  window_function: $ => seq(
      $.invocation,
      $.keyword_over,
      choice(
          $.identifier,
          $.window_specification,
      ),
  ),

  _alias: $ => seq(
    optional($.keyword_as),
    field('alias', choice(
      $.identifier,
      prec.dynamic(1, alias($.keyword_glob, $.identifier)),
      prec.dynamic(1, alias($.keyword_match, $.identifier)),
      prec.dynamic(1, alias($.keyword_collate, $.identifier)),
    )),
  ),

  _relation_alias: $ => choice(
    $._relation_alias_with_columns,
    $._implicit_string_relation_alias,
  ),

  _relation_alias_with_columns: $ => choice(
    seq(optional($.keyword_as), field('alias', $._schema_identifier)),
    seq($.keyword_as, field('alias', alias($._single_quoted_ddl_name, $.identifier))),
  ),

  _implicit_string_relation_alias: $ =>
    field('alias', alias($._single_quoted_ddl_name, $.identifier)),

  from: $ => prec.right(seq(
    $.keyword_from,
    optional(
      $.keyword_only,
    ),
    comma_list($._relation_source, true),
    optional($.index_hint),
    repeat(
      choice(
        $.join,
        alias($._join_without_constraint, $.join),
        $.cross_join,
        $.lateral_join,
        $.lateral_cross_join,
      ),
    ),
    optional($.where),
    optional($.group_by),
    optional($.having),
    optional($.window_clause),
    optional($.order_by),
    optional($.limit),
  )),

  _relation_source: $ => choice($.relation, alias($._sqlite_grouped_relation, $.relation)),

  _sqlite_grouped_relation: $ => seq($.sqlite_relation_group, optional($._relation_alias)),

  sqlite_relation_group: $ => wrapped_in_parenthesis(choice(
    seq($._relation_source, repeat($._sqlite_group_tail)),
    seq(alias($._sqlite_group_subquery_relation, $.relation), repeat1($._sqlite_group_tail)),
    seq(alias($._sqlite_group_aliased_subquery, $.relation), repeat($._sqlite_group_tail)),
  )),

  _sqlite_group_tail: $ => choice(
    seq(',', $._relation_source, optional($._join_constraint)),
    alias($._sqlite_group_join, $.join),
    alias($._sqlite_group_cross_join, $.cross_join),
  ),

  // The alias or join distinguishes a grouped SELECT from a doubly parenthesized subquery.
  _sqlite_group_subquery: $ => wrapped_in_parenthesis(
    choice($._bare_select_statement, $.set_operation),
  ),

  _sqlite_group_subquery_relation: $ => alias($._sqlite_group_subquery, $.subquery),

  _sqlite_group_aliased_subquery: $ => seq(
    alias($._sqlite_group_subquery, $.subquery), $._relation_alias,
  ),

  _sqlite_group_join: $ => choice(
    seq($.keyword_natural, optional(choice(join_type($), $.keyword_cross)), $.keyword_join,
      $._relation_source),
    seq(optional(join_type($)), $.keyword_join, $._relation_source, optional($._join_constraint)),
  ),

  _sqlite_group_cross_join: $ => seq(
    $.keyword_cross, $.keyword_join, $._relation_source, optional($._join_constraint),
  ),

  relation: $ => prec.right(choice($._unindexed_relation, $._sqlite_indexed_relation)),

  _sqlite_indexed_relation: $ => seq(
    $._table_relation,
    optional($._relation_alias),
    $.sqlite_index_selection,
  ),

  _unindexed_relation: $ => prec.right(seq(
    choice($.subquery, $.invocation, $._table_relation, wrapped_in_parenthesis($.values)),
    optional(choice(
      seq(
        choice($._relation_alias_with_columns, field('alias', alias($.keyword_indexed, $.identifier))),
        optional(alias($._column_list, $.list)),
      ),
      $._implicit_string_relation_alias,
    )),
  )),

  _table_relation: $ => choice(
    $.object_reference, alias($._bracket_relation, $.object_reference),
    alias($._sqlite_single_quoted_relation, $.object_reference),
  ),

  _sqlite_single_quoted_relation: $ => choice(
    field('name', alias($._single_quoted_ddl_name, $.identifier)),
    seq(field('schema', choice($.identifier, alias($._bracket_name, $.identifier))), '.',
      field('name', alias($._single_quoted_ddl_name, $.identifier))),
    seq(field('schema', alias($._single_quoted_ddl_name, $.identifier)), '.',
      field('name', choice($._schema_identifier, alias($._single_quoted_ddl_name, $.identifier)))),
  ),

  sqlite_index_selection: $ => choice(
    seq($.keyword_indexed, $.keyword_by,
      field('index', choice($._schema_identifier, alias($._single_quoted_ddl_name, $.identifier)))),
    seq($.keyword_not, $.keyword_indexed),
  ),

  _bracket_relation: $ => choice(
    seq(
      field('schema', alias($._bracket_name, $.identifier)),
      '.',
      field('name', $._schema_identifier),
    ),
    seq(
      field('schema', $.identifier),
      '.',
      field('name', alias($._bracket_name, $.identifier)),
    ),
    field('name', alias($._bracket_name, $.identifier)),
  ),

  values: $ => seq(
    $.keyword_values,
    $.list,
    optional(
        repeat(
        seq(
          ',',
          $.list,
        ),
      ),
    ),
  ),

  index_hint: $ => seq(
    choice(
      $.keyword_force,
      $.keyword_use,
      $.keyword_ignore,
    ),
    $.keyword_index,
    optional(
      seq(
        $.keyword_for,
        $.keyword_join,
      ),
    ),
    wrapped_in_parenthesis(
      field('index_name', $.identifier),
    ),
  ),

  join: $ => choice(
    // Prefer the JOIN constraint over an INSERT SELECT ON CONFLICT clause.
    prec(1, seq(join_target($), $._join_constraint)),
    seq($.keyword_natural, join_target($), $._join_constraint),
    seq(optional($.keyword_natural), join_target($), $.join, $._join_constraint),
  ),

  _join_without_constraint: $ => choice(
    seq(
      choice(
        seq($.keyword_natural, optional(choice(join_type($), $.keyword_cross)), $.keyword_join),
        seq(optional($.keyword_inner), $.keyword_join),
      ),
      $._relation_source,
      optional($.index_hint),
    ),
    prec.right(seq(outer_join_type($), $.keyword_join,
      alias($._sqlite_indexed_relation, $.relation), optional($._join_constraint))),
    seq(outer_join_type($), $.keyword_join, choice(
      alias($._unindexed_relation, $.relation),
      alias($._sqlite_grouped_relation, $.relation),
    )),
  ),

  _join_constraint: $ => choice(
    seq($.keyword_on, field("predicate", $._expression)),
    seq($.keyword_using, alias($._column_list, $.list)),
  ),

  cross_join: $ => seq(
    $.keyword_cross,
    $.keyword_join,
    $._relation_source,
    optional(choice(
      $._join_constraint,
      prec.right(seq(
        $.keyword_with,
        $.keyword_ordinality,
        optional(seq(
          $.keyword_as,
          field("alias", $.identifier),
          paren_list($.identifier),
        )),
      )),
    )),
  ),

  lateral_join: $ => seq(
    optional(
      choice(
        // lateral joins cannot be right!
        $.keyword_left,
        seq($.keyword_left, $.keyword_outer),
        $.keyword_inner,
      ),
    ),
    $.keyword_join,
    $.keyword_lateral,
    choice(
      $.invocation,
      $.subquery,
    ),
    optional(
      choice(
        seq(
          $.keyword_as,
          field('alias', $.identifier),
        ),
        field('alias', $.identifier),
      ),
    ),
    $.keyword_on,
    choice(
      $._expression,
      $.keyword_true,
      $.keyword_false,
    ),
  ),

  lateral_cross_join: $ => seq(
    $.keyword_cross,
    $.keyword_join,
    $.keyword_lateral,
    choice(
      $.invocation,
      $.subquery,
    ),
    optional(
      choice(
        seq(
          $.keyword_as,
          field('alias', $.identifier),
        ),
        field('alias', $.identifier),
      ),
    ),
  ),

  where: $ => seq(
    $.keyword_where,
    field("predicate", $._expression),
  ),

  group_by: $ => seq(
    $.keyword_group,
    $.keyword_by,
    comma_list($._expression, true),
  ),

  having: $ => seq(
    $.keyword_having,
    $._expression,
  ),

  order_by: $ => prec.right(seq(
    $.keyword_order,
    $.keyword_by,
    comma_list($.order_target, true),
  )),

  order_target: $ => seq(
    $._expression,
    optional(
      seq(
        choice(
          $.direction,
          seq(
            $.keyword_using,
            choice('<', '>', '<=', '>='),
          ),
        ),
        optional(
          seq(
            $.keyword_nulls,
            choice(
              $.keyword_first,
              $.keyword_last,
            ),
          ),
        ),
      ),
    ),
  ),

  limit: $ => seq(
    $.keyword_limit,
    $.literal,
    optional($.offset),
  ),

  offset: $ => seq(
    $.keyword_offset,
    $.literal,
  ),

  returning: $ => seq(
    $.keyword_returning,
    $.select_expression,
  ),

};
