const transactionBody = $ => seq(
  optional(';'),
  repeat(seq(alias($._program_statement, $.statement), ';')),
);

export default {

  transaction: $ => seq(
    $.keyword_begin,
    optional($.keyword_transaction),
    transactionBody($),
    choice($._commit, $._rollback),
  ),

  _sqlite_mode_begin: $ => seq(
    $.keyword_begin,
    choice($.keyword_deferred, $.keyword_immediate, $.keyword_exclusive),
    optional($.keyword_transaction),
  ),

  _sqlite_mode_transaction: $ => seq(
    $._sqlite_mode_begin,
    ';',
    repeat(seq(alias($._program_statement, $.statement), ';')),
    choice($._commit, $._rollback, seq(alias($.keyword_end, $.keyword_commit),
                                     optional($.keyword_transaction))),
  ),

  // Bare BEGIN ... END also forms a procedural block.
  _end_transaction: $ => choice(
    seq(
      $.keyword_begin,
      $.keyword_transaction,
      transactionBody($),
      alias($.keyword_end, $.keyword_commit),
      optional($.keyword_transaction),
    ),
    seq(
      $.keyword_begin,
      transactionBody($),
      alias($.keyword_end, $.keyword_commit),
      $.keyword_transaction,
    ),
  ),

  _commit: $ => seq(
    $.keyword_commit,
    optional(
      $.keyword_transaction,
    ),
  ),

  _rollback: $ => seq(
    $.keyword_rollback,
    optional(
      $.keyword_transaction,
    ),
  ),

};
