#include "tree_sitter/parser.h"
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

enum TokenType {
  DOLLAR_QUOTED_STRING_START_TAG,
  DOLLAR_QUOTED_STRING_END_TAG,
  DOLLAR_QUOTED_STRING,
  SQLITE_QUOTED_QUALIFIER,
  COLUMN_CONSTRAINT_NOT,
  DEFAULT_ERROR_SENTINEL
};

#define MALLOC_STRING_SIZE 1024

typedef struct LexerState {
  char* start_tag;
} LexerState;

void *tree_sitter_sql_external_scanner_create() {
  LexerState *state = malloc(sizeof(LexerState));
  state->start_tag = NULL;
  return state;
}

void tree_sitter_sql_external_scanner_destroy(void *payload) {
  LexerState *state = (LexerState*)payload;
  if (state->start_tag != NULL) {
    free(state->start_tag);
    state->start_tag = NULL;
  }
  free(payload);
}

static char* add_char(char* text, size_t* text_size, char c, int index) {
  if (text == NULL) {
    text = malloc(sizeof(char) * MALLOC_STRING_SIZE);
    *text_size = MALLOC_STRING_SIZE;
  }

  // will break when indexes advances more than MALLOC_STRING_SIZE
  if (index + 1 >= *text_size) {
    *text_size += MALLOC_STRING_SIZE;
    char* tmp = malloc(*text_size * sizeof(char));
    strncpy(tmp, text, *text_size);
    free(text);
    text = tmp;
  }

  text[index] = c;
  text[index + 1] = '\0';
  return text;
}

static char* scan_dollar_string_tag(TSLexer *lexer) {
  char* tag = NULL;
  int index = 0;
  size_t* text_size = malloc(sizeof(size_t));
  *text_size = 0;
  if (lexer->lookahead == '$') {
    tag = add_char(tag, text_size, '$', index);
    lexer->advance(lexer, false);
  } else {
    free(text_size);
    return NULL;
  }

  while (lexer->lookahead != '$' && !iswspace(lexer->lookahead) && !lexer->eof(lexer)) {
    tag = add_char(tag, text_size, lexer->lookahead, ++index);
    lexer->advance(lexer, false);
  }

  if (lexer->lookahead == '$') {
    tag = add_char(tag, text_size, lexer->lookahead, ++index);
    lexer->advance(lexer, false);
    free(text_size);
    return tag;
  } else {
    free(tag);
    free(text_size);
    return NULL;
  }
}

static bool skip_sql_trivia(TSLexer *lexer) {
  for (;;) {
    while (iswspace(lexer->lookahead)) lexer->advance(lexer, false);
    if (lexer->lookahead == '-') {
      lexer->advance(lexer, false);
      if (lexer->lookahead != '-') return false;
      while (lexer->lookahead != '\n' && !lexer->eof(lexer)) lexer->advance(lexer, false);
    } else if (lexer->lookahead == '/') {
      lexer->advance(lexer, false);
      if (lexer->lookahead != '*') return false;
      lexer->advance(lexer, false);
      for (;;) {
        if (lexer->eof(lexer)) return false;
        bool star = lexer->lookahead == '*';
        lexer->advance(lexer, false);
        if (star && lexer->lookahead == '/') break;
      }
      lexer->advance(lexer, false);
    } else {
      return true;
    }
  }
}

static bool scan_sqlite_quoted_qualifier(TSLexer *lexer) {
  int32_t delimiter = lexer->lookahead == '[' ? ']' : '\'';
  // A qualifier may contain up to 15 additional '[' characters. Stop at the
  // 16th so failed scans at nested array or subscript starts cannot repeatedly
  // traverse the same long suffix.
  unsigned bracket_lookahead = 16;
  lexer->advance(lexer, false);
  for (;;) {
    if (lexer->eof(lexer)) return false;
    if (lexer->lookahead != delimiter) {
      if (delimiter == ']' && lexer->lookahead == '[' && --bracket_lookahead == 0) return false;
      lexer->advance(lexer, false);
      continue;
    }
    lexer->advance(lexer, false);
    if (delimiter != '\'' || lexer->lookahead != delimiter) break;
    lexer->advance(lexer, false);
  }

  // Keep the identifier byte range even when whitespace or comments precede the dot.
  lexer->mark_end(lexer);
  if (!skip_sql_trivia(lexer) || lexer->lookahead != '.') return false;
  lexer->result_symbol = SQLITE_QUOTED_QUALIFIER;
  return true;
}

static bool scan_keyword(TSLexer *lexer, const char *keyword) {
  while (*keyword) {
    int32_t c = lexer->lookahead;
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (c != *keyword++) return false;
    lexer->advance(lexer, false);
  }
  int32_t c = lexer->lookahead;
  return !iswalnum(c) && c != '_' && c != '$' && c < 0x80;
}

static bool scan_column_constraint_not(TSLexer *lexer) {
  if (!scan_keyword(lexer, "not")) return false;
  // Leave the NULL and any intervening comments to the regular lexer.
  lexer->mark_end(lexer);
  if (!skip_sql_trivia(lexer) || !scan_keyword(lexer, "null")) return false;
  // Preserve recovery when the input ends inside a CREATE TABLE column list.
  if (!skip_sql_trivia(lexer) || lexer->eof(lexer)) return false;
  lexer->result_symbol = COLUMN_CONSTRAINT_NOT;
  return true;
}

bool tree_sitter_sql_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
  LexerState *state = (LexerState*)payload;
  if (valid_symbols[COLUMN_CONSTRAINT_NOT] && !valid_symbols[DEFAULT_ERROR_SENTINEL]) {
    while (iswspace(lexer->lookahead)) lexer->advance(lexer, true);
    if (lexer->lookahead == 'N' || lexer->lookahead == 'n')
      return scan_column_constraint_not(lexer);
  }
  if (valid_symbols[SQLITE_QUOTED_QUALIFIER]) {
    while (iswspace(lexer->lookahead)) lexer->advance(lexer, true);
    if (lexer->lookahead == '\'' || lexer->lookahead == '[') return scan_sqlite_quoted_qualifier(lexer);
  }
  if (valid_symbols[DOLLAR_QUOTED_STRING_START_TAG] && state->start_tag == NULL) {
    while (iswspace(lexer->lookahead)) lexer->advance(lexer, true);

    char* start_tag = scan_dollar_string_tag(lexer);
    if (start_tag == NULL) {
      return false;
    }
    if (state->start_tag != NULL) {
      free(state->start_tag);
      state->start_tag = NULL;
    }
    state->start_tag = start_tag;
    lexer->result_symbol = DOLLAR_QUOTED_STRING_START_TAG;
    return true;
  }

  if (valid_symbols[DOLLAR_QUOTED_STRING_END_TAG] && state->start_tag != NULL) {
    while (iswspace(lexer->lookahead)) lexer->advance(lexer, true);

    char* end_tag = scan_dollar_string_tag(lexer);
    if (end_tag != NULL && strcmp(end_tag, state->start_tag) == 0) {
      free(state->start_tag);
      state->start_tag = NULL;
      lexer->result_symbol = DOLLAR_QUOTED_STRING_END_TAG;
      free(end_tag);
      return true;
    }
    if (end_tag != NULL) {
      free(end_tag);
    }
    return false;
  }

  if (valid_symbols[DOLLAR_QUOTED_STRING]) {
    lexer->mark_end(lexer);
    while (iswspace(lexer->lookahead)) lexer->advance(lexer, true);

    char* start_tag = scan_dollar_string_tag(lexer);
    if (start_tag == NULL) {
      return false;
    }

    if (state->start_tag != NULL && strcmp(state->start_tag, start_tag) == 0) {
      return false;
    }

    char* end_tag = NULL;
    while (true) {
      if (lexer->eof(lexer)) {
        free(start_tag);
        free(end_tag);
        return false;
      }

      end_tag = scan_dollar_string_tag(lexer);
      if (end_tag == NULL) {
        lexer->advance(lexer, false);
        continue;
      }

      if (strcmp(end_tag, start_tag) == 0) {
        free(start_tag);
        free(end_tag);
        lexer->mark_end(lexer);
        lexer->result_symbol = DOLLAR_QUOTED_STRING;
        return true;
      }

      free(end_tag);
      end_tag = NULL;
    }
  }

  return false;
}

unsigned tree_sitter_sql_external_scanner_serialize(void *payload, char *buffer) {
  LexerState *state = (LexerState *)payload;
  if (state == NULL || state->start_tag == NULL) {
    return 0;
  }
  // + 1 for the '\0'
  int tag_length = strlen(state->start_tag) + 1;
  if (tag_length >= TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
    return 0;
  }

  memcpy(buffer, state->start_tag, tag_length);
  if (state->start_tag != NULL) {
    free(state->start_tag);
    state->start_tag = NULL;
  }
  return tag_length;
}

void tree_sitter_sql_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
  LexerState *state = (LexerState *)payload;
  free(state->start_tag); /* deserialize is called repeatedly; free the prior tag first */
  state->start_tag = NULL;
  // A length of 1 can't exists.
  if (length > 1) {
    state->start_tag = malloc(length);
    memcpy(state->start_tag, buffer, length);
  }
}
