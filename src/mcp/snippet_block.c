/* Optional read-time selection. Never parse an entire repository file for
 * a small question, or use a cached tree from a different publication. */
#include "mcp/snippet_block.h"
#include "discover/discover.h"
#include "foundation/platform.h"
#include "lang_specs.h"

#include <string.h>

enum {
    BLOCK_BYTES = 128 * 1024,
    BLOCK_PARSE_MS = 50,
    BLOCK_DEPTH = 64,
    BLOCK_LOOKBACK = 48,
    BLOCK_NAMES = 24,
};

/* TSParseOptions.progress_callback requires a mutable state pointer. */
// cppcheck-suppress constParameterCallback
static bool block_timeout(TSParseState *state) {
    return cbm_now_ms() >= *(const uint64_t *)state->payload;
}

static bool node_is(TSNode n, const char *type) {
    return !ts_node_is_null(n) && strcmp(ts_node_type(n), type) == 0;
}

static bool callable(TSNode n) {
    return node_is(n, "function_definition") || node_is(n, "function_declaration") ||
           node_is(n, "method_declaration") || node_is(n, "method_definition") ||
           node_is(n, "constructor_declaration") || node_is(n, "local_function_statement") ||
           node_is(n, "generator_function_declaration") || node_is(n, "generator_function") ||
           node_is(n, "lambda_expression") || node_is(n, "func_literal") ||
           node_is(n, "closure_expression") || node_is(n, "lambda") ||
           node_is(n, "function_item") || node_is(n, "arrow_function") ||
           node_is(n, "function_expression");
}

static bool control(TSNode n) {
    return node_is(n, "if_statement") || node_is(n, "if_expression") ||
           node_is(n, "for_statement") || node_is(n, "for_expression") ||
           node_is(n, "while_statement") || node_is(n, "while_expression") ||
           node_is(n, "do_statement") || node_is(n, "for_in_statement") ||
           node_is(n, "case_statement") || node_is(n, "expression_case") ||
           node_is(n, "switch_case") || node_is(n, "match_arm");
}

static bool declaration(TSNode n) {
    return node_is(n, "declaration") || node_is(n, "lexical_declaration") ||
           node_is(n, "variable_declaration") || node_is(n, "short_var_declaration") ||
           node_is(n, "var_declaration") || node_is(n, "let_declaration") ||
           node_is(n, "local_variable_declaration");
}

static bool statement(TSNode n) {
    return declaration(n) || node_is(n, "return_statement") || node_is(n, "expression_statement") ||
           node_is(n, "assignment_statement") || node_is(n, "throw_statement") ||
           node_is(n, "raise_statement");
}

static bool ambiguous_binding(TSNode n) {
    /* An unhandled declarator could shadow any older binding. */
    uint32_t children = ts_node_child_count(n);
    if (children > 32)
        return true;
    for (uint32_t i = 0; i < children; i++) {
        if (node_is(ts_node_child(n, i), ","))
            return true;
    }
    return false;
}

/* Restrict declaration hints to simple local bindings. Do not treat a
 * field, callee, initializer or a destructuring pattern as a declared name. */
static TSNode binding(TSNode n) {
    if (ambiguous_binding(n))
        return (TSNode){0};
    if (node_is(n, "expression_statement") && node_is(ts_node_named_child(n, 0), "assignment"))
        n = ts_node_named_child(n, 0);
    if (node_is(n, "assignment") || node_is(n, "short_var_declaration")) {
        n = ts_node_child_by_field_name(n, "left", 4);
        if (node_is(n, "expression_list") && ts_node_named_child_count(n) == 1)
            n = ts_node_named_child(n, 0);
    } else if (node_is(n, "let_declaration")) {
        n = ts_node_child_by_field_name(n, "pattern", 7);
    } else if (node_is(n, "declaration")) {
        n = ts_node_child_by_field_name(n, "declarator", 10);
        for (int i = 0;
             i < 6 && (node_is(n, "init_declarator") || node_is(n, "pointer_declarator") ||
                       node_is(n, "array_declarator"));
             i++)
            n = ts_node_child_by_field_name(n, "declarator", 10);
    } else if (declaration(n)) {
        for (uint32_t i = 0; i < ts_node_named_child_count(n); i++) {
            TSNode item = ts_node_named_child(n, i);
            if (node_is(item, "variable_declarator") || node_is(item, "var_spec")) {
                n = ts_node_child_by_field_name(item, "name", 4);
                break;
            }
        }
    } else {
        return (TSNode){0};
    }
    return node_is(n, "identifier") ? n : (TSNode){0};
}

static bool same_name(const char *text, TSNode a, TSNode b) {
    uint32_t len = ts_node_end_byte(a) - ts_node_start_byte(a);
    return len == ts_node_end_byte(b) - ts_node_start_byte(b) &&
           memcmp(text + ts_node_start_byte(a), text + ts_node_start_byte(b), len) == 0;
}

static int name_index(const char *text, const TSNode *names, int count, TSNode name) {
    int i = 0;
    while (i < count && !same_name(text, names[i], name))
        i++;
    return i;
}

/* Find names in syntax nodes, never in the raw text of strings or comments.
 * The small limits affect only the optional declaration hints. */
static int used_names(const char *text, TSNode source, TSNode names[BLOCK_NAMES]) {
    TSTreeCursor cursor = ts_tree_cursor_new(source);
    int count = 0;
    for (int steps = 0; steps < 256 && count < BLOCK_NAMES; steps++) {
        TSNode n = ts_tree_cursor_current_node(&cursor);
        if (node_is(n, "identifier") && name_index(text, names, count, n) == count)
            names[count++] = n;
        if (!callable(n) && ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor))
                goto done;
        }
    }
done:
    ts_tree_cursor_delete(&cursor);
    return count;
}

static cbm_snippet_span_t span(TSNode n, int first) {
    TSPoint end = ts_node_end_point(n);
    return (cbm_snippet_span_t){first + (int)ts_node_start_point(n).row,
                                first + ((int)end.row - (end.column == 0))};
}

/* Hints only. Restrict name matching to the condition, never declarations
 * inside the branch. Do not cross a scope or ambiguous declaration. */
static void add_declarations(const char *text, TSNode source, int first, int remaining,
                             cbm_snippet_block_t *out) {
    TSNode condition = ts_node_child_by_field_name(source, "condition", 9);
    if (ts_node_is_null(condition) || remaining == 0 ||
        !ts_node_is_null(ts_node_child_by_field_name(source, "initializer", 11)) ||
        node_is(condition, "condition_clause") || node_is(condition, "let_condition"))
        return;
    TSNode names[BLOCK_NAMES] = {0};
    int count = used_names(text, condition, names);
    int before = out->source.start;
    int left = BLOCK_LOOKBACK;
    TSNode parent = ts_node_parent(source);
    if (!node_is(parent, "compound_statement") && !node_is(parent, "statement_list") &&
        !node_is(parent, "block"))
        return;
    for (TSNode prev = ts_node_prev_named_sibling(source);
         !ts_node_is_null(prev) && count && left-- > 0; prev = ts_node_prev_named_sibling(prev)) {
        cbm_snippet_span_t lines = span(prev, first);
        if (out->source.start - lines.start > BLOCK_LOOKBACK)
            break;
        TSNode id = binding(prev);
        if (ts_node_is_null(id)) {
            if (declaration(prev) || node_is(prev, "assignment_statement") ||
                node_is(ts_node_named_child(prev, 0), "assignment"))
                break;
            continue;
        }
        int i = name_index(text, names, count, id);
        if (i == count)
            continue;
        names[i] = names[--count];
        int size = lines.end - lines.start + 1;
        if (size <= 0 || size > 4 || size > remaining || lines.end >= before ||
            lines.start <= out->context[0].end)
            continue;
        if (out->count == 2)
            out->context[2] = out->context[1];
        out->context[1] = lines;
        out->count++;
        if (out->count == 3)
            return;
        before = lines.start;
        remaining -= size;
    }
}

static const char *select_block(TSNode root, CBMLanguage lang, const char *text, uint32_t offset,
                                int first, int last, int focus, int max_lines,
                                cbm_snippet_block_t *out) {
    if (ts_node_has_error(root))
        return "parse_error";
    TSNode node = ts_node_named_descendant_for_byte_range(root, offset, offset + 1);
    TSNode branch = {0}, stmt = {0};
    for (int depth = 0; !ts_node_is_null(node) && depth < BLOCK_DEPTH; depth++) {
        if (callable(node))
            break;
        if (ts_node_is_null(branch) && control(node))
            branch = node;
        if (ts_node_is_null(stmt) && statement(node))
            stmt = node;
        node = ts_node_parent(node);
    }
    TSNode source = ts_node_is_null(branch) ? stmt : branch;
    if (!callable(node) || ts_node_is_null(source))
        return "no_block";
    TSNode body = ts_node_child_by_field_name(node, "body", 4);
    if (ts_node_is_null(body) || ts_node_start_byte(source) < ts_node_start_byte(body) ||
        ts_node_end_byte(source) > ts_node_end_byte(body))
        return "no_body";

    cbm_snippet_span_t lines = span(source, first);
    int signature_start = first + (int)ts_node_start_point(node).row;
    int signature_end = first + (int)ts_node_start_point(body).row;
    /* Python's block starts at the first statement, after the signature. */
    if (lang == CBM_LANG_PYTHON)
        signature_end--;
    if (lines.start > focus || lines.end < focus || lines.end > last ||
        signature_start > signature_end || signature_end >= lines.start)
        return "overlapping_lines";
    int remaining = max_lines - (lines.end - lines.start + 1);
    if (remaining < signature_end - signature_start + 1)
        return "line_budget";
    out->source = lines;
    out->context[0] = (cbm_snippet_span_t){signature_start, signature_end};
    out->count = 1;
    add_declarations(text, source, first, remaining - (signature_end - signature_start + 1), out);
    return NULL;
}

/* Bound the parser input to the symbol's physical lines and byte budget. */
static const char *symbol_text_range(const char *text, const char *end, int first, int last,
                                     int focus, const char **symbol_end, const char **position) {
    const char *stop = text, *target = NULL;
    for (int line = first;; line++) {
        if (stop >= end)
            return "invalid_span";
        if (line == focus)
            target = stop;
        size_t left = BLOCK_BYTES - (size_t)(stop - text);
        size_t available = (size_t)(end - stop);
        const char *nl = memchr(stop, '\n', available < left ? available : left);
        if (!nl && available > left)
            return "symbol_too_large";
        stop = nl ? nl + 1 : end;
        if (line == last)
            break;
    }
    if (memchr(text, '\0', (size_t)(stop - text)))
        return "invalid_text";
    while (target < stop && (*target == ' ' || *target == '\t'))
        target++;
    if (target == stop || *target == '\r' || *target == '\n')
        return "blank_line";
    *symbol_end = stop;
    *position = target;
    return NULL;
}

const char *cbm_snippet_block(const char *path, const char *bytes, size_t length, int first,
                              int last, int focus, int max_lines, cbm_snippet_block_t *out) {
    if (!bytes || !path || first < 1 || focus < first || focus > last || max_lines < 1)
        return "invalid_span";
    CBMLanguage lang = cbm_language_for_filename(path);
    switch (lang) {
    case CBM_LANG_C:
    case CBM_LANG_CPP:
    case CBM_LANG_GO:
    case CBM_LANG_PYTHON:
    case CBM_LANG_JAVASCRIPT:
    case CBM_LANG_TYPESCRIPT:
    case CBM_LANG_TSX:
    case CBM_LANG_RUST:
    case CBM_LANG_JAVA:
    case CBM_LANG_CSHARP:
        break;
    default:
        return "unsupported_language";
    }
    const char *end = bytes + length;
    const char *text = bytes;
    for (int line = 1; line < first; line++) {
        const char *nl = memchr(text, '\n', (size_t)(end - text));
        if (!nl)
            return "invalid_span";
        text = nl + 1;
    }
    out->byte_offset = (size_t)(text - bytes);
    const char *stop = NULL, *target = NULL;
    const char *reason = symbol_text_range(text, end, first, last, focus, &stop, &target);
    if (reason)
        return reason;

    TSParser *parser = ts_parser_new();
    const TSLanguage *grammar = cbm_ts_language(lang);
    if (!parser || !grammar || !ts_parser_set_language(parser, grammar)) {
        ts_parser_delete(parser);
        return "parser_unavailable";
    }
    uint64_t deadline = cbm_now_ms() + BLOCK_PARSE_MS;
    TSParseOptions opts = {.payload = &deadline, .progress_callback = block_timeout};
    TSTree *tree = cbm_parse_source(parser, text, (uint32_t)(stop - text), opts);
    reason = "parse_timeout";
    if (tree && cbm_now_ms() < deadline)
        reason = select_block(ts_tree_root_node(tree), lang, text, (uint32_t)(target - text), first,
                              last, focus, max_lines, out);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    return reason;
}
