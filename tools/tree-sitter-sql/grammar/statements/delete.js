export default {

  _delete_statement: $ => seq(
    $.delete,
    alias($._delete_from, $.from),
    optional($.returning),
  ),

  _delete_from: $ => seq(
    $.keyword_from,
    choice(
      seq($.keyword_only, $.object_reference),
      $._table_relation,
    ),
    optional($._sqlite_dml_alias),
    optional($.where),
    optional($.order_by),
    optional($.limit),
  ),

  delete: $ => seq(
    $.keyword_delete,
    optional($.index_hint),
  ),

  _sqlite_indexed_delete_statement: $ => seq(
    alias($._sqlite_indexed_delete, $.delete),
    alias($._sqlite_indexed_delete_from, $.from),
    optional($.returning),
  ),

  _sqlite_indexed_delete: $ => seq($.keyword_delete),

  _sqlite_indexed_delete_from: $ => seq(
    $.keyword_from,
    $._sqlite_indexed_target,
    optional($.where),
  ),

};
