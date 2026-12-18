import { comma_list, paren_list, wrapped_in_parenthesis } from "./helpers.js";

export default {

  _column_list: $ => paren_list(alias($._column, $.column), true),

  _column: $ => choice(
    $.identifier,
    alias($._bracket_name, $.identifier),
    alias($._literal_string, $.literal),
  ),

  _key_value_pair: $ => seq(
    field('key',$.identifier),
    '=',
    field('value', alias($._literal_string, $.literal)),
  ),

  column_definitions: $ => seq(
    '(',
    comma_list($.column_definition, true),
    optional($.constraints),
    ')',
  ),

  _create_column_definitions: $ => seq(
    '(',
    comma_list(choice($.column_definition, alias($._typeless_column_definition, $.column_definition)), true),
    optional($.constraints),
    ')',
  ),

  _typeless_column_definition: $ => prec.left(seq(
    field('name', choice($._column, alias($.keyword_key, $.identifier))),
    repeat(choice(
      $._common_column_constraint,
      seq($._primary_key, optional($.direction), optional($.keyword_auto_increment)),
    )),
  )),

  column_definition: $ => prec.left(seq(
    // cbm fork (#2246): SQLite does not reserve `key`, so it is a common column
    // name, but after the first column it lexes as the keyword of MySQL's
    // `KEY name (cols)` index. Accept that keyword as a column name too.
    field('name', choice($._column, alias($.keyword_key, $.identifier))),
    choice(
      field('type', $._type),
      seq(
        field('custom_type', alias($._keyword_column_type, $.object_reference)),
        optional(field('type', $.array_size_definition)),
      ),
      // SQLite generated columns can omit the type.
      $._generated_column,
    ),
    repeat($._column_constraint),
  )),

  // AS and GENERATED are also ordinary custom type names in this position.
  _keyword_column_type: $ => prec.right(choice(
    seq(
      field('database', $._column_type_keyword),
      '.',
      field('schema', $.identifier),
      '.',
      field('name', $.identifier),
    ),
    seq(field('schema', $._column_type_keyword), '.', field('name', $.identifier)),
    field('name', $._column_type_keyword),
  )),

  _column_type_keyword: $ => prec.right(choice(
    alias($.keyword_as, $.identifier),
    alias($.keyword_generated, $.identifier),
  )),

  _generated_column: $ => seq(
    optional(seq($.keyword_generated, $.keyword_always)),
    $.keyword_as,
    $.parenthesized_expression,
  ),

  _column_comment: $ => seq(
    $.keyword_comment,
    alias($._literal_string, $.literal)
  ),

  _common_column_constraint: $ => prec.left(choice(
    choice(
      $.keyword_null,
      $._not_null,
    ),
    seq(
      $.keyword_references,
      alias($._sqlite_ddl_object_reference, $.object_reference),
      optional(paren_list($._schema_identifier, true)),
      repeat(
        seq(
          $.keyword_on,
          choice($.keyword_delete, $.keyword_update),
          choice(
            seq($.keyword_no, $.keyword_action),
            $.keyword_restrict,
            $.keyword_cascade,
            seq(
              $.keyword_set,
              choice($.keyword_null, $.keyword_default),
                optional(paren_list($.identifier, true))
            ),
          ),
        ),
      ),
    ),
    $._default_expression,
    $._check_constraint,
    $.keyword_unique,
    seq($.keyword_collate, field('collation', $._sqlite_collation_name)),
  )),

  _column_constraint: $ => prec.left(choice(
    $._common_column_constraint,
    $._primary_key,
    $.keyword_auto_increment,
    $.direction,
    $._column_comment,
    seq(
      optional(seq($.keyword_generated, $.keyword_always)),
      $.keyword_as,
      $._expression,
    ),
    choice(
      $.keyword_stored,
      $.keyword_virtual,
    ),
  )),

  _check_constraint: $ => seq(
    optional(
      seq(
        $.keyword_constraint,
        $.literal
      )
    ),
    $.keyword_check,
    wrapped_in_parenthesis(choice($.binary_expression, $.postfix_null_expression, $.invocation))
  ),

  _default_expression: $ => seq(
    $.keyword_default,
    prec.right(choice(
      $._inner_default_expression,
      seq($.literal, $._default_not_null),
      wrapped_in_parenthesis($._inner_default_expression),
      seq(alias($.parenthesized_expression, $.list), $._default_not_null),
    )),
  ),
  _default_not_null: $ => seq(alias($._column_constraint_not, $.keyword_not), $.keyword_null),
  _inner_default_expression: $ => choice(
      $.literal,
      $.list,
      $.cast,
      $.binary_expression,
      $.unary_expression,
      $.array,
      $.invocation,
      $.keyword_current_timestamp,
      alias($.implicit_cast, $.cast),
  ),

  constraints: $ => seq(
    ',',
    $.constraint,
    repeat(
      seq(',', $.constraint),
    ),
  ),

  constraint: $ => choice(
    $._constraint_literal,
    $._key_constraint,
    $._primary_key_constraint,
    $._check_constraint
  ),

  _constraint_literal: $ => seq(
    $.keyword_constraint,
    field('name', $.identifier),
    choice(
      seq(
        $._primary_key,
        alias($._collated_key_columns, $.ordered_columns),
      ),
      seq(
        $.keyword_unique,
        alias($._collated_key_columns, $.ordered_columns),
      ),
      seq(
        $.keyword_foreign,
        $.keyword_key,
        optional($._key_name),
        $.ordered_columns,
        $._key_references,
      ),
      seq(
        $._check_constraint
      )
    )
  ),

  _primary_key_constraint: $ => seq(
    $._primary_key,
    alias($._collated_key_columns, $.ordered_columns),
  ),

  _key_constraint: $ => seq(
    choice(
      seq(
        $.keyword_unique,
        optional(seq($.keyword_nulls, optional($.keyword_not), $.keyword_distinct)),
        optional($._key_name),
        alias($._collated_key_columns, $.ordered_columns),
      ),
      seq(
        choice(
          seq($.keyword_unique, choice($.keyword_index, $.keyword_key)),
          seq(optional($.keyword_foreign), $.keyword_key, optional($._if_not_exists)),
          $.keyword_index,
        ),
        optional($._key_name),
        $.ordered_columns,
      ),
    ),
    optional($._key_references),
  ),

  _key_references: $ => prec.right(seq(
    $.keyword_references,
    alias($._sqlite_ddl_object_reference, $.object_reference),
    optional(paren_list($._schema_identifier, true)),
    repeat(
      seq(
        $.keyword_on,
        choice($.keyword_delete, $.keyword_update),
        choice(
          seq($.keyword_no, $.keyword_action),
          $.keyword_restrict,
          $.keyword_cascade,
          seq(
            $.keyword_set,
            choice($.keyword_null, $.keyword_default),
            optional(paren_list($.identifier, true)),
          ),
        ),
      ),
    ),
  )),

  // cbm fork (#2246): with `key` also a column name (column_definition), a
  // type keyword after KEY now lexes as that type, so accept the types that
  // take no arguments as index names too (MySQL `KEY name (name)`). A type
  // that takes arguments (int, varchar, time, ...) is not in the list.
  _key_name: $ => field('name', choice(
    $.identifier,
    ...[
      'boolean', 'image', 'smallserial', 'serial', 'bigserial', 'money',
      'smallmoney', 'string', 'text', 'uuid', 'json', 'jsonb', 'xml', 'bytea',
      'inet', 'date', 'datetime', 'datetime2', 'smalldatetime', 'timestamptz',
      'interval', 'geometry', 'geography', 'box2d', 'box3d', 'oid', 'name',
      'regclass', 'regnamespace', 'regproc', 'regtype',
    ].map((type) => alias($['keyword_' + type], $.identifier)),
  )),

  ordered_columns: $ => paren_list(alias($.ordered_column, $.column), true),

  _collated_key_columns: $ => paren_list(alias($._collated_key_column, $.column), true),

  _collated_key_column: $ => seq(
    field('name', $._column),
    optional(seq($.keyword_collate, field('collation', $._sqlite_collation_name))),
    optional($.direction),
  ),

  ordered_column: $ => seq(
    field('name', $._column),
    optional($.direction),
  ),

};
