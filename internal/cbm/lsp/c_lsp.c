#include "c_lsp.h"
#include "scope.h"
#include "type_rep.h"
#include "../../../src/foundation/constants.h"
#include "../cbm.h"
#include "lsp_node_iter.h"
#include "lsp_work.h"
#include "../cpp_ast.h"
#include "../preprocessor.h"
#include "../helpers.h"
#include "../../../src/foundation/hash_table.h" /* C++ base resolution */
#include "../../../src/foundation/mem_core.h"
#include "../../../src/foundation/str_util.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <limits.h>

#ifdef CBM_ENABLE_TEST_SEAMS
static _Thread_local int c_test_memo_allocations_left = -1;
static _Thread_local bool c_test_depth_failure;
void cbm_c_lsp_test_depth_fail(bool enabled) {
    c_test_depth_failure = enabled;
}
static _Thread_local uint32_t c_test_walks;
uint32_t cbm_c_lsp_test_walks_take(void) {
    uint32_t walks = c_test_walks;
    c_test_walks = 0;
    return walks;
}
void cbm_c_lsp_test_memo_fail_after(int successful_allocations) {
    c_test_memo_allocations_left = successful_allocations;
}
#endif

static void c_memo_test_stage(CLSPContext *ctx, const char *stage) {
#ifdef CBM_ENABLE_TEST_SEAMS
    c_test_walks++;
    const char *depth_stage = getenv("CBM_TEST_C_LSP_DEPTH_FAIL_STAGE");
    if (depth_stage && strcmp(depth_stage, stage) == 0)
        ctx->eval_depth = 257;
    const char *fail_stage = getenv("CBM_TEST_C_LSP_MEMO_FAIL_STAGE");
    if (fail_stage && strcmp(fail_stage, stage) == 0)
        ctx->test_memo_allocations_left = 0;
#else
    (void)ctx;
    (void)stage;
#endif
}

void cbm_c_lsp_record_failure(CBMFileResult *result, CBMLSPStatus status) {
    result->has_error = true;
    result->lsp_skipped = true;
    /* Static lifetime keeps the reason available even when the arena is full.
     * Result compaction/spilling copies strings, including non-arena strings. */
    result->error_msg =
        status == CBM_LSP_DEPTH_EXCEEDED ? CBM_C_LSP_DEPTH_ERROR : CBM_C_LSP_MEMO_ERROR;
}

// Forward declarations
static void c_resolve_calls_in_node(CLSPContext *ctx, TSNode node);
static void c_emit_resolved_call(CLSPContext *ctx, const char *callee_qn, const char *strategy,
                                 float confidence);
static void c_emit_unresolved_call(CLSPContext *ctx, const char *expr_text, const char *reason,
                                   TSNode site);
static const CBMType *c_lookup_field_type(CLSPContext *ctx, const char *type_qn,
                                          const char *field_name, int depth);
static const CBMRegisteredType *c_resolve_field_owner_type(CLSPContext *ctx, const char *type_qn);
static void c_process_function(CLSPContext *ctx, TSNode func_node);
static bool c_process_configured_test_body(CLSPContext *ctx, TSNode scope);
static void c_process_namespace(CLSPContext *ctx, TSNode ns_node);
static void c_process_class(CLSPContext *ctx, TSNode class_node);
static void c_process_body_child(CLSPContext *ctx, TSNode child);
static const char *type_to_qn(const CBMType *t);
const CBMType *c_simplify_type(CLSPContext *ctx, const CBMType *t, bool unwrap_pointer);
const CBMType *c_eval_expr_type(CLSPContext *ctx, TSNode node);

// External tree-sitter language functions (defined in grammar_*.c)
extern const TSLanguage *tree_sitter_c(void);
extern const TSLanguage *tree_sitter_cpp(void);

// --- Smart pointer names for deref ---
// Checks suffix: "std.shared_ptr", "test.main.std.shared_ptr" both match
static bool is_smart_ptr(const char *name) {
    if (!name)
        return false;
    // Extract short name after last dot (or use full name)
    const char *short_name = strrchr(name, '.');
    short_name = short_name ? short_name + 1 : name;
    // Check if the short name is a smart pointer type AND the QN contains "std"
    if (strcmp(short_name, "unique_ptr") == 0 || strcmp(short_name, "shared_ptr") == 0 ||
        strcmp(short_name, "weak_ptr") == 0 || strcmp(short_name, "auto_ptr") == 0 ||
        strcmp(short_name, "scoped_ptr") == 0) {
        return strstr(name, "std") != NULL || strstr(name, "boost") != NULL;
    }
    return false;
}

// --- Helper: get node text ---
static char *c_node_text(CLSPContext *ctx, TSNode node) {
    return cbm_node_text(ctx->arena, node, ctx->source);
}

// --- Initialization ---

void c_lsp_init(CLSPContext *ctx, CBMArena *arena, const char *source, int source_len,
                const CBMTypeRegistry *registry, const char *module_qn, bool cpp_mode,
                CBMResolvedCallArray *out) {
    memset(ctx, 0, sizeof(CLSPContext));
#ifdef CBM_ENABLE_TEST_SEAMS
    ctx->test_memo_allocations_left = c_test_memo_allocations_left;
    if (c_test_depth_failure)
        ctx->eval_depth = 257;
#endif
    ctx->arena = arena;
    ctx->source = source;
    ctx->source_len = source_len;
    ctx->registry = registry;
    ctx->registry_head = (CBMTypeRegistry *)registry;
    ctx->module_qn = module_qn;
    ctx->module_qn_len = module_qn ? strlen(module_qn) : 0;
    ctx->enclosing_func_qn = module_qn;
    ctx->cpp_mode = cpp_mode;
    ctx->resolved_calls = out;
    ctx->source_origin = CBM_SOURCE_ORIGIN_RAW;
    ctx->current_scope = cbm_scope_push(arena, NULL);

    const char *debug_env = getenv("CBM_LSP_DEBUG");
    ctx->debug = (debug_env && debug_env[0]);
}

void c_lsp_add_include(CLSPContext *ctx, const char *header_path, const char *ns_qn) {
    if (ctx->include_count % 32 == 0) {
        int new_cap = ctx->include_count + 32;
        const char **new_paths =
            (const char **)cbm_arena_alloc(ctx->arena, (new_cap + 1) * sizeof(const char *));
        const char **new_qns =
            (const char **)cbm_arena_alloc(ctx->arena, (new_cap + 1) * sizeof(const char *));
        if (!new_paths || !new_qns)
            return;
        if (ctx->include_paths && ctx->include_count > 0) {
            memcpy(new_paths, ctx->include_paths, ctx->include_count * sizeof(const char *));
            memcpy(new_qns, ctx->include_ns_qns, ctx->include_count * sizeof(const char *));
        }
        ctx->include_paths = new_paths;
        ctx->include_ns_qns = new_qns;
    }
    ctx->include_paths[ctx->include_count] = cbm_arena_strdup(ctx->arena, header_path);
    ctx->include_ns_qns[ctx->include_count] = cbm_arena_strdup(ctx->arena, ns_qn);
    ctx->include_count++;
}

// --- Helper: add using namespace ---
static void c_add_using_namespace(CLSPContext *ctx, const char *ns_qn) {
    if (ctx->using_ns_count >= ctx->using_ns_cap) {
        int new_cap = ctx->using_ns_cap == 0 ? 16 : ctx->using_ns_cap * 2;
        const char **new_arr =
            (const char **)cbm_arena_alloc(ctx->arena, new_cap * sizeof(const char *));
        if (!new_arr)
            return;
        if (ctx->using_namespaces && ctx->using_ns_count > 0)
            memcpy(new_arr, ctx->using_namespaces, ctx->using_ns_count * sizeof(const char *));
        ctx->using_namespaces = new_arr;
        ctx->using_ns_cap = new_cap;
    }
    ctx->using_namespaces[ctx->using_ns_count++] = cbm_arena_strdup(ctx->arena, ns_qn);
}

// --- Helper: add using declaration ---
static void c_add_using_decl(CLSPContext *ctx, const char *short_name, const char *full_qn) {
    if (ctx->using_decl_count >= ctx->using_decl_cap) {
        int new_cap = ctx->using_decl_cap == 0 ? 16 : ctx->using_decl_cap * 2;
        const char **new_names =
            (const char **)cbm_arena_alloc(ctx->arena, new_cap * sizeof(const char *));
        const char **new_qns =
            (const char **)cbm_arena_alloc(ctx->arena, new_cap * sizeof(const char *));
        if (!new_names || !new_qns)
            return;
        if (ctx->using_decl_names && ctx->using_decl_count > 0) {
            memcpy(new_names, ctx->using_decl_names, ctx->using_decl_count * sizeof(const char *));
            memcpy(new_qns, ctx->using_decl_qns, ctx->using_decl_count * sizeof(const char *));
        }
        ctx->using_decl_names = new_names;
        ctx->using_decl_qns = new_qns;
        ctx->using_decl_cap = new_cap;
    }
    ctx->using_decl_names[ctx->using_decl_count] = cbm_arena_strdup(ctx->arena, short_name);
    ctx->using_decl_qns[ctx->using_decl_count] = cbm_arena_strdup(ctx->arena, full_qn);
    ctx->using_decl_count++;
}

// --- Helper: add namespace alias ---
static void c_add_ns_alias(CLSPContext *ctx, const char *alias, const char *full_qn) {
    if (ctx->ns_alias_count >= ctx->ns_alias_cap) {
        int new_cap = ctx->ns_alias_cap == 0 ? 8 : ctx->ns_alias_cap * 2;
        const char **new_names =
            (const char **)cbm_arena_alloc(ctx->arena, new_cap * sizeof(const char *));
        const char **new_qns =
            (const char **)cbm_arena_alloc(ctx->arena, new_cap * sizeof(const char *));
        if (!new_names || !new_qns)
            return;
        if (ctx->ns_alias_names && ctx->ns_alias_count > 0) {
            memcpy(new_names, ctx->ns_alias_names, ctx->ns_alias_count * sizeof(const char *));
            memcpy(new_qns, ctx->ns_alias_qns, ctx->ns_alias_count * sizeof(const char *));
        }
        ctx->ns_alias_names = new_names;
        ctx->ns_alias_qns = new_qns;
        ctx->ns_alias_cap = new_cap;
    }
    ctx->ns_alias_names[ctx->ns_alias_count] = cbm_arena_strdup(ctx->arena, alias);
    ctx->ns_alias_qns[ctx->ns_alias_count] = cbm_arena_strdup(ctx->arena, full_qn);
    ctx->ns_alias_count++;
}

// --- Helper: track function pointer target ---
static void c_add_fp_target(CLSPContext *ctx, const char *var_name, const char *target_qn) {
    if (ctx->fp_count >= ctx->fp_cap) {
        int new_cap = ctx->fp_cap == 0 ? 16 : ctx->fp_cap * 2;
        const char **new_names =
            (const char **)cbm_arena_alloc(ctx->arena, new_cap * sizeof(const char *));
        const char **new_qns =
            (const char **)cbm_arena_alloc(ctx->arena, new_cap * sizeof(const char *));
        const CBMScope **new_scopes =
            (const CBMScope **)cbm_arena_alloc(ctx->arena, new_cap * sizeof(const CBMScope *));
        if (!new_names || !new_qns || !new_scopes)
            return;
        if (ctx->fp_var_names && ctx->fp_count > 0) {
            memcpy(new_names, ctx->fp_var_names, ctx->fp_count * sizeof(const char *));
            memcpy(new_qns, ctx->fp_target_qns, ctx->fp_count * sizeof(const char *));
            memcpy(new_scopes, ctx->fp_binding_scopes, ctx->fp_count * sizeof(const CBMScope *));
        }
        ctx->fp_var_names = new_names;
        ctx->fp_target_qns = new_qns;
        ctx->fp_binding_scopes = new_scopes;
        ctx->fp_cap = new_cap;
    }
    ctx->fp_var_names[ctx->fp_count] = cbm_arena_strdup(ctx->arena, var_name);
    ctx->fp_target_qns[ctx->fp_count] = target_qn ? cbm_arena_strdup(ctx->arena, target_qn) : NULL;
    ctx->fp_binding_scopes[ctx->fp_count] = ctx->current_scope;
    ctx->fp_count++;
}

static bool c_scope_declares_name(const CBMScope *scope, const char *var_name) {
    if (!scope || !var_name) {
        return false;
    }
    return cbm_scope_lookup_local(scope, var_name) != NULL;
}

/* Return the exact fp-state entry for the nearest lexical declaration. An
 * ordinary declaration in an intervening scope blocks an outer fp target even
 * though it has no fp-state entry of its own. */
static int c_find_fp_binding_index(CLSPContext *ctx, const char *var_name) {
    if (!ctx || !var_name) {
        return -1;
    }
    for (int i = ctx->fp_count - 1; i >= 0; i--) {
        if (!ctx->fp_var_names[i] || strcmp(ctx->fp_var_names[i], var_name) != 0) {
            continue;
        }
        const CBMScope *binding_scope = ctx->fp_binding_scopes[i];
        for (const CBMScope *scope = ctx->current_scope; scope; scope = scope->parent) {
            if (scope == binding_scope) {
                return i;
            }
            if (c_scope_declares_name(scope, var_name)) {
                return -1;
            }
        }
    }
    return -1;
}

// Look up an exact target; NULL also represents a present but ambiguous binding.
static const char *c_lookup_fp_target(CLSPContext *ctx, const char *var_name) {
    int index = c_find_fp_binding_index(ctx, var_name);
    return index >= 0 ? ctx->fp_target_qns[index] : NULL;
}

// Reassignment updates the nearest visible fp binding. `target_qn == NULL`
// records an explicit unknown state rather than leaking the previous target.
static void c_update_fp_target(CLSPContext *ctx, const char *var_name, const char *target_qn) {
    if (!ctx || !var_name)
        return;
    int index = c_find_fp_binding_index(ctx, var_name);
    if (index >= 0) {
        ctx->fp_target_qns[index] = target_qn ? cbm_arena_strdup(ctx->arena, target_qn) : NULL;
    }
}

// --- Helper: extract function name from DLL/dynamic resolver call ---
// Heuristic: if an expression is a call (possibly cast-wrapped) with a string
// literal argument, the string is likely an external function name being resolved
// dynamically (GetProcAddress, dlsym, or custom resolver).
// Returns the function name string (without quotes), or NULL.
// Sets *out_has_cast to true if the expression was wrapped in a cast.
static const char *c_extract_dll_resolve_name(CLSPContext *ctx, TSNode expr, bool *out_has_cast) {
    if (ts_node_is_null(expr))
        return NULL;
    *out_has_cast = false;

    // Unwrap cast expressions to find inner call
    TSNode inner = expr;
    const char *ik = ts_node_type(inner);
    for (int unwrap_depth = 0; unwrap_depth < 8; unwrap_depth++) {
        // Standard cast nodes: (Type)expr, static_cast<T>(expr) etc.
        if (strcmp(ik, "cast_expression") == 0 || strcmp(ik, "static_cast_expression") == 0 ||
            strcmp(ik, "reinterpret_cast_expression") == 0 ||
            strcmp(ik, "dynamic_cast_expression") == 0 ||
            strcmp(ik, "const_cast_expression") == 0) {
            *out_has_cast = true;
            uint32_t nc = ts_node_named_child_count(inner);
            if (nc == 0)
                return NULL;
            inner = ts_node_named_child(inner, nc - 1);
            if (ts_node_is_null(inner))
                return NULL;
            ik = ts_node_type(inner);
            continue;
        }
        // C++ named casts may parse as call_expression with template_function:
        // static_cast<T>(expr) → call_expression(template_function("static_cast",<T>), (expr))
        if (strcmp(ik, "call_expression") == 0) {
            TSNode fn = ts_node_child_by_field_name(inner, "function", 8);
            if (!ts_node_is_null(fn)) {
                char *fname = NULL;
                const char *fk = ts_node_type(fn);
                if (strcmp(fk, "template_function") == 0) {
                    TSNode nn = ts_node_child_by_field_name(fn, "name", 4);
                    if (!ts_node_is_null(nn))
                        fname = c_node_text(ctx, nn);
                } else if (strcmp(fk, "identifier") == 0) {
                    fname = c_node_text(ctx, fn);
                }
                if (fname &&
                    (strcmp(fname, "static_cast") == 0 || strcmp(fname, "reinterpret_cast") == 0 ||
                     strcmp(fname, "dynamic_cast") == 0 || strcmp(fname, "const_cast") == 0)) {
                    *out_has_cast = true;
                    TSNode cargs = ts_node_child_by_field_name(inner, "arguments", 9);
                    if (!ts_node_is_null(cargs) && ts_node_named_child_count(cargs) > 0) {
                        inner = ts_node_named_child(cargs, 0);
                        if (ts_node_is_null(inner))
                            return NULL;
                        ik = ts_node_type(inner);
                        continue;
                    }
                    return NULL;
                }
            }
        }
        break;
    }

    // Must be a call_expression
    if (strcmp(ik, "call_expression") != 0)
        return NULL;

    // Scan call arguments for a string literal
    TSNode args = ts_node_child_by_field_name(inner, "arguments", 9);
    if (ts_node_is_null(args))
        return NULL;

    uint32_t anc = ts_node_named_child_count(args);
    for (uint32_t i = 0; i < anc; i++) {
        TSNode arg = ts_node_named_child(args, i);
        if (ts_node_is_null(arg))
            continue;
        const char *ak = ts_node_type(arg);
        if (strcmp(ak, "string_literal") != 0 && strcmp(ak, "raw_string_literal") != 0)
            continue;
        char *text = c_node_text(ctx, arg);
        if (!text)
            continue;
        size_t len = strlen(text);
        if (len < 2 || text[0] != '"' || text[len - 1] != '"')
            continue;
        char *name = cbm_arena_strndup(ctx->arena, text + 1, len - 2);
        if (!name || !name[0])
            continue;
        // Validate: function names are identifiers (no spaces, path separators, dots)
        bool valid = true;
        for (const char *p = name; *p; p++) {
            if (*p == ' ' || *p == '/' || *p == '\\' || *p == '.') {
                valid = false;
                break;
            }
        }
        if (valid)
            return name;
    }
    return NULL;
}

// --- Helper: pending template calls (member calls on TYPE_PARAM inside templates) ---
static void c_add_pending_template_call(CLSPContext *ctx, const char *func_qn,
                                        const char *type_param, const char *method_name,
                                        int arg_count) {
    if (!func_qn || !type_param || !method_name)
        return;
    if (ctx->pending_tc_count >= ctx->pending_tc_cap) {
        int new_cap = ctx->pending_tc_cap == 0 ? 16 : ctx->pending_tc_cap * 2;
        size_t sz = new_cap * sizeof(ctx->pending_template_calls[0]);
        void *new_arr = cbm_arena_alloc(ctx->arena, sz);
        if (!new_arr)
            return;
        if (ctx->pending_template_calls && ctx->pending_tc_count > 0)
            memcpy(new_arr, ctx->pending_template_calls,
                   ctx->pending_tc_count * sizeof(ctx->pending_template_calls[0]));
        ctx->pending_template_calls = new_arr;
        ctx->pending_tc_cap = new_cap;
    }
    const char *func_qn_copy = cbm_arena_strdup(ctx->arena, func_qn);
    const char *type_param_copy = cbm_arena_strdup(ctx->arena, type_param);
    const char *method_name_copy = cbm_arena_strdup(ctx->arena, method_name);
    if (!func_qn_copy || !type_param_copy || !method_name_copy)
        return;

    int i = ctx->pending_tc_count++;
    ctx->pending_template_calls[i].func_qn = func_qn_copy;
    ctx->pending_template_calls[i].type_param = type_param_copy;
    ctx->pending_template_calls[i].method_name = method_name_copy;
    ctx->pending_template_calls[i].arg_count = arg_count;
}

// Resolve pending template calls for a function being called with known arg types.
// Deduces type params from call-site args and resolves stored method calls.
static void c_resolve_pending_template_calls(CLSPContext *ctx, const CBMRegisteredFunc *callee,
                                             const CBMType **call_arg_types, int call_arg_count) {
    if (!callee || !callee->type_param_names || !call_arg_types)
        return;

    // Build type param → concrete type mapping from call-site arguments
    const char **tpn = callee->type_param_names;
    const CBMType *param_map[8] = {0};
    int tpn_count = 0;
    while (tpn[tpn_count] && tpn_count < 8)
        tpn_count++;

    // Match call arg types against function param types to deduce type params.
    // The call site may contain more arguments than the parsed function signature
    // knows about (invalid code, macros, variadic calls, or parser recovery).  The
    // signature arrays are NULL-terminated, so never index past the sentinel.
    if (callee->signature && callee->signature->kind == CBM_TYPE_FUNC &&
        callee->signature->data.func.param_types) {
        int formal_count = 0;
        while (callee->signature->data.func.param_types[formal_count])
            formal_count++;
        int limit = call_arg_count < formal_count ? call_arg_count : formal_count;
        for (int i = 0; i < limit; i++) {
            const CBMType *formal = callee->signature->data.func.param_types[i];
            if (!formal || !call_arg_types[i])
                continue;
            // Unwrap references/pointers
            while (formal &&
                   (formal->kind == CBM_TYPE_REFERENCE || formal->kind == CBM_TYPE_RVALUE_REF ||
                    formal->kind == CBM_TYPE_POINTER)) {
                formal = (formal->kind == CBM_TYPE_POINTER) ? formal->data.pointer.elem
                                                            : formal->data.reference.elem;
            }
            if (formal && formal->kind == CBM_TYPE_TYPE_PARAM) {
                for (int j = 0; j < tpn_count; j++) {
                    if (strcmp(tpn[j], formal->data.type_param.name) == 0) {
                        const CBMType *arg = call_arg_types[i];
                        arg = c_simplify_type(ctx, arg, false);
                        param_map[j] = arg;
                    }
                }
            }
        }
    }

    // Resolve pending calls for this function — emit with template func as caller
    const char *saved_func_qn = ctx->enclosing_func_qn;
    ctx->enclosing_func_qn = callee->qualified_name;
    for (int i = 0; i < ctx->pending_tc_count; i++) {
        if (!ctx->pending_template_calls[i].func_qn || !ctx->pending_template_calls[i].type_param ||
            !ctx->pending_template_calls[i].method_name)
            continue;
        if (strcmp(ctx->pending_template_calls[i].func_qn, callee->qualified_name) != 0)
            continue;
        const char *tp = ctx->pending_template_calls[i].type_param;
        const char *method = ctx->pending_template_calls[i].method_name;

        // Find which type param this is
        for (int j = 0; j < tpn_count; j++) {
            if (strcmp(tpn[j], tp) != 0 || !param_map[j])
                continue;
            const char *concrete_qn = type_to_qn(param_map[j]);
            if (!concrete_qn)
                continue;
            // Look up the method on the concrete type
            const CBMRegisteredFunc *m = c_lookup_member(ctx, concrete_qn, method);
            if (m) {
                c_emit_resolved_call(ctx, m->qualified_name, "lsp_template_instantiation", 0.90f);
            }
            break;
        }
    }
    ctx->enclosing_func_qn = saved_func_qn;
}

// --- Helper: extract call argument types for overload scoring ---
static const CBMType **c_extract_call_arg_types(CLSPContext *ctx, TSNode call_node,
                                                int *out_count) {
    TSNode args = ts_node_child_by_field_name(call_node, "arguments", 9);
    if (ts_node_is_null(args)) {
        *out_count = 0;
        return NULL;
    }
    uint32_t nc = ts_node_named_child_count(args);
    if (nc == 0) {
        *out_count = 0;
        return NULL;
    }
    const CBMType **types =
        (const CBMType **)cbm_arena_alloc(ctx->arena, (nc + 1) * sizeof(const CBMType *));
    if (!types) {
        *out_count = 0;
        return NULL;
    }
    int count = 0;
    for (uint32_t i = 0; i < nc; i++) {
        TSNode child = ts_node_named_child(args, i);
        if (!ts_node_is_null(child)) {
            types[count++] = c_eval_expr_type(ctx, child);
        }
    }
    types[count] = NULL;
    *out_count = count;
    return types;
}

// --- Helper: parse template parameter defaults ---
static void c_parse_template_params(CLSPContext *ctx, TSNode template_decl) {
    TSNode params = ts_node_child_by_field_name(template_decl, "parameters", 10);
    if (ts_node_is_null(params))
        return;

    ctx->template_param_count = 0;
    uint32_t nc = ts_node_named_child_count(params);
    if (nc == 0)
        return;

    const char **names =
        (const char **)cbm_arena_alloc(ctx->arena, (nc + 1) * sizeof(const char *));
    const CBMType **defaults =
        (const CBMType **)cbm_arena_alloc(ctx->arena, (nc + 1) * sizeof(const CBMType *));
    if (!names || !defaults)
        return;

    int idx = 0;
    for (uint32_t i = 0; i < nc && idx < 16; i++) {
        TSNode param = ts_node_named_child(params, i);
        if (ts_node_is_null(param))
            continue;
        const char *pk = ts_node_type(param);

        // type_parameter_declaration: template<class T = int>
        // optional_type_parameter_declaration: template<class T = Default>
        if (strcmp(pk, "type_parameter_declaration") == 0 ||
            strcmp(pk, "optional_type_parameter_declaration") == 0) {
            // Get parameter name
            TSNode name_node = ts_node_child_by_field_name(param, "name", 4);
            if (ts_node_is_null(name_node)) {
                // Some grammars put the identifier as a direct child
                name_node = cbm_type_param_child_name(param);
            }

            char *pname = NULL;
            if (!ts_node_is_null(name_node))
                pname = c_node_text(ctx, name_node);
            if (!pname)
                pname = cbm_arena_sprintf(ctx->arena, "T%d", idx);

            names[idx] = pname;

            // Get default type
            TSNode default_node = ts_node_child_by_field_name(param, "default_type", 12);
            if (ts_node_is_null(default_node)) {
                // Try "default_value" field
                default_node = ts_node_child_by_field_name(param, "default", 7);
            }
            if (!ts_node_is_null(default_node)) {
                defaults[idx] = c_parse_type_node(ctx, default_node);
            } else {
                defaults[idx] = NULL;
            }
            idx++;
        }
    }

    names[idx] = NULL;
    defaults[idx] = NULL;
    ctx->template_param_names = names;
    ctx->template_param_defaults = defaults;
    ctx->template_param_count = idx;
}

// Resolve a template type parameter using defaults from current template scope
static const CBMType *c_resolve_template_param(CLSPContext *ctx, const char *param_name) {
    if (!param_name || !ctx->template_param_names)
        return NULL;
    for (int i = 0; i < ctx->template_param_count; i++) {
        if (ctx->template_param_names[i] && strcmp(ctx->template_param_names[i], param_name) == 0) {
            return ctx->template_param_defaults[i]; // may be NULL if no default
        }
    }
    return NULL;
}

// --- Helper: resolve namespace alias ---
static const char *c_resolve_ns_alias(CLSPContext *ctx, const char *name) {
    for (int i = 0; i < ctx->ns_alias_count; i++) {
        if (strcmp(ctx->ns_alias_names[i], name) == 0)
            return ctx->ns_alias_qns[i];
    }
    return NULL;
}

// --- C/C++ builtin check ---
static bool is_c_builtin_type(const char *name) {
    static const char *builtins[] = {
        "int",     "char",     "short",    "long",      "float",    "double",    "void",
        "bool",    "size_t",   "ssize_t",  "ptrdiff_t", "intptr_t", "uintptr_t", "int8_t",
        "int16_t", "int32_t",  "int64_t",  "uint8_t",   "uint16_t", "uint32_t",  "uint64_t",
        "wchar_t", "char16_t", "char32_t", "char8_t",   "unsigned", "signed",    NULL};
    for (const char **b = builtins; *b; b++) {
        if (strcmp(name, *b) == 0)
            return true;
    }
    return false;
}

static bool is_c_builtin_func(const char *name) {
    // C stdlib functions are registered in the registry, not hardcoded here.
    // But we skip certain compiler builtins that should not generate CALLS edges.
    static const char *skip[] = {"__builtin_expect",
                                 "__builtin_unreachable",
                                 "__builtin_offsetof",
                                 "__builtin_va_start",
                                 "__builtin_va_end",
                                 "__builtin_va_arg",
                                 "sizeof",
                                 "alignof",
                                 "_Alignof",
                                 "typeof",
                                 "decltype",
                                 "static_assert",
                                 "_Static_assert",
                                 NULL};
    for (const char **b = skip; *b; b++) {
        if (strcmp(name, *b) == 0)
            return true;
    }
    return false;
}

// --- Qualified name construction ---

// Build a qualified name from a namespace-qualified identifier.
// Converts "::" to "." for our QN format.
// Inline ABI namespaces to strip during QN construction.
// Only ABI-internal segments, NOT __detail (contains internal types).
static bool is_inline_abi_ns(const char *seg, size_t seg_len) {
    return (seg_len == 3 && memcmp(seg, "__1", 3) == 0) ||
           (seg_len == 7 && memcmp(seg, "__cxx11", 7) == 0) ||
           (seg_len == 9 && memcmp(seg, "__gnu_cxx", 9) == 0);
}

static const char *c_build_qn(CLSPContext *ctx, const char *text) {
    if (!text)
        return NULL;
    // Replace :: with . and strip inline ABI namespaces
    size_t len = strlen(text);
    char *buf = (char *)cbm_arena_alloc(ctx->arena, len + 1);
    if (!buf)
        return text;
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] == ':' && i + 1 < len && text[i + 1] == ':') {
            // Peek at next segment to check for inline ABI namespace
            size_t seg_start = i + 2;
            size_t seg_end = seg_start;
            while (seg_end < len && text[seg_end] != ':')
                seg_end++;
            size_t seg_len = seg_end - seg_start;
            if (seg_len > 0 && is_inline_abi_ns(text + seg_start, seg_len) && seg_end + 1 < len &&
                text[seg_end] == ':' && text[seg_end + 1] == ':') {
                // Skip ABI ns + its trailing ::
                i = seg_end + 1; // loop increments to seg_end+2 = after "::"
                // Don't emit a dot — we're removing this segment
                continue;
            }
            buf[j++] = '.';
            i++; // skip second ':'
        } else {
            buf[j++] = text[i];
        }
    }
    buf[j] = '\0';
    return buf;
}

// --- Name lookup (C++ multi-scope resolution) ---

// Look up a name following C++ name resolution order:
// 1. Current scope chain
// 2. Using declarations
// 3. Enclosing class (implicit this)
// 4. Using namespaces
// 5. Current namespace
// 6. Module scope
static const char *c_resolve_name(CLSPContext *ctx, const char *name) {
    if (!name)
        return NULL;

    // 1. Scope lookup
    const CBMType *t = cbm_scope_lookup(ctx->current_scope, name);
    if (!cbm_type_is_unknown(t))
        return NULL; // found in scope, not a function

    // 2. Using declarations
    for (int i = 0; i < ctx->using_decl_count; i++) {
        if (strcmp(ctx->using_decl_names[i], name) == 0)
            return ctx->using_decl_qns[i];
    }

    // 3. Enclosing class (implicit this)
    if (ctx->enclosing_class_qn) {
        const CBMRegisteredFunc *f =
            cbm_registry_lookup_method(ctx->registry, ctx->enclosing_class_qn, name);
        if (f)
            return f->qualified_name;
    }

    // 4. Using namespaces
    for (int i = 0; i < ctx->using_ns_count; i++) {
        const CBMRegisteredFunc *f =
            cbm_registry_lookup_symbol(ctx->registry, ctx->using_namespaces[i], name);
        if (f)
            return f->qualified_name;
    }

    // 5. Current namespace + parent namespaces
    if (ctx->current_namespace) {
        const char *ns = ctx->current_namespace;
        while (ns && ns[0]) {
            const CBMRegisteredFunc *f = cbm_registry_lookup_symbol(ctx->registry, ns, name);
            if (f)
                return f->qualified_name;
            // Walk up: "a.b.c" -> "a.b" -> "a"
            const char *dot = strrchr(ns, '.');
            if (!dot)
                break;
            char *parent = (char *)cbm_arena_alloc(ctx->arena, (size_t)(dot - ns) + 1);
            if (!parent)
                break;
            memcpy(parent, ns, (size_t)(dot - ns));
            parent[dot - ns] = '\0';
            ns = parent;
        }
    }

    // 6. Module scope
    if (ctx->module_qn) {
        const CBMRegisteredFunc *f =
            cbm_registry_lookup_symbol(ctx->registry, ctx->module_qn, name);
        if (f)
            return f->qualified_name;
    }

    // 7. Global scope (no prefix — C stdlib functions)
    const CBMRegisteredFunc *f = cbm_registry_lookup_func(ctx->registry, name);
    if (f)
        return f->qualified_name;

    return NULL;
}

// --- ADL (Argument-Dependent Lookup) ---
// Extract the namespace from a qualified name: "std.vector" → "std", "boost.asio.ip" → "boost.asio"
static const char *extract_namespace_from_qn(CBMArena *arena, const char *qn) {
    if (!qn)
        return NULL;
    const char *dot = strrchr(qn, '.');
    if (!dot || dot == qn)
        return NULL;
    size_t len = (size_t)(dot - qn);
    char *ns = (char *)cbm_arena_alloc(arena, len + 1);
    if (!ns)
        return NULL;
    memcpy(ns, qn, len);
    ns[len] = '\0';
    return ns;
}

// ADL: resolve unqualified function call by searching namespaces of argument types.
// E.g., swap(a, b) where a is std::string → look up std::swap.
static const char *c_adl_resolve(CLSPContext *ctx, const char *name, TSNode call_node) {
    if (!ctx->cpp_mode || !name)
        return NULL;

    TSNode args = ts_node_child_by_field_name(call_node, "arguments", 9);
    if (ts_node_is_null(args))
        return NULL;

    uint32_t nc = ts_node_named_child_count(args);
    if (nc == 0)
        return NULL;

    // Collect unique namespace QNs from argument types (max 8 to bound work)
    const char *namespaces[8];
    int ns_count = 0;

    for (uint32_t i = 0; i < nc && ns_count < 8; i++) {
        TSNode arg = ts_node_named_child(args, i);
        if (ts_node_is_null(arg))
            continue;

        const CBMType *arg_type = c_eval_expr_type(ctx, arg);
        const char *qn = type_to_qn(c_simplify_type(ctx, arg_type, false));
        if (!qn)
            continue;

        const char *ns = extract_namespace_from_qn(ctx->arena, qn);
        if (!ns)
            continue;

        // Deduplicate
        bool dup = false;
        for (int j = 0; j < ns_count; j++) {
            if (strcmp(namespaces[j], ns) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup)
            namespaces[ns_count++] = ns;
    }

    // Try each namespace, then the module-prefixed form of it. An argument type
    // written as `ns::Data` evaluates to the namespace QN `ns`, but the function
    // is registered under the module-qualified `<module>.ns.serialize`; without
    // the module-prefixed retry the namespace-scoped overload is never found.
    for (int i = 0; i < ns_count; i++) {
        const CBMRegisteredFunc *f = cbm_registry_lookup_symbol(ctx->registry, namespaces[i], name);
        if (!f && ctx->module_qn) {
            const char *prefixed =
                cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, namespaces[i]);
            f = cbm_registry_lookup_symbol(ctx->registry, prefixed, name);
        }
        if (f)
            return f->qualified_name;
    }

    return NULL;
}

// Resolve a name to a function QN via registry only (skips scope check).
// Used for function pointer target resolution where the name IS in scope
// as a function definition but we need the registry QN, not NULL.
static const char *c_resolve_name_to_func_qn(CLSPContext *ctx, const char *name) {
    if (!name)
        return NULL;

    // Using declarations
    for (int i = 0; i < ctx->using_decl_count; i++) {
        if (strcmp(ctx->using_decl_names[i], name) == 0)
            return ctx->using_decl_qns[i];
    }

    // Enclosing class
    if (ctx->enclosing_class_qn) {
        const CBMRegisteredFunc *f =
            cbm_registry_lookup_method(ctx->registry, ctx->enclosing_class_qn, name);
        if (f)
            return f->qualified_name;
    }

    // Using namespaces
    for (int i = 0; i < ctx->using_ns_count; i++) {
        const CBMRegisteredFunc *f =
            cbm_registry_lookup_symbol(ctx->registry, ctx->using_namespaces[i], name);
        if (f)
            return f->qualified_name;
    }

    // Current namespace + parents
    if (ctx->current_namespace) {
        const char *ns = ctx->current_namespace;
        while (ns && ns[0]) {
            const CBMRegisteredFunc *f = cbm_registry_lookup_symbol(ctx->registry, ns, name);
            if (f)
                return f->qualified_name;
            const char *dot = strrchr(ns, '.');
            if (!dot)
                break;
            char *parent = (char *)cbm_arena_alloc(ctx->arena, (size_t)(dot - ns) + 1);
            if (!parent)
                break;
            memcpy(parent, ns, (size_t)(dot - ns));
            parent[dot - ns] = '\0';
            ns = parent;
        }
    }

    // Module scope
    if (ctx->module_qn) {
        const CBMRegisteredFunc *f =
            cbm_registry_lookup_symbol(ctx->registry, ctx->module_qn, name);
        if (f)
            return f->qualified_name;
    }

    // Global scope
    const CBMRegisteredFunc *gf = cbm_registry_lookup_func(ctx->registry, name);
    if (gf)
        return gf->qualified_name;

    return NULL;
}

/* Keep prototypes unknown to type inference while distinguishing linkage. */
static const CBMType c_prototype = {.kind = CBM_TYPE_UNKNOWN};
static const CBMType c_static_prototype = {.kind = CBM_TYPE_UNKNOWN};

static bool c_value_shadows_function(CLSPContext *ctx, const char *name) {
    const CBMVarBinding *binding = cbm_scope_lookup_binding(ctx->current_scope, name);
    return binding && binding->type != &c_prototype && binding->type != &c_static_prototype;
}

static void c_bind_prototype(CLSPContext *ctx, const char *name, bool declared_static) {
    if (ctx->prescanning_file_scope || !name || !name[0]) {
        return;
    }
    const CBMType *previous = cbm_scope_lookup(ctx->current_scope, name);
    const CBMType *type =
        declared_static || previous == &c_static_prototype ? &c_static_prototype : &c_prototype;
    cbm_scope_bind(ctx->current_scope, name, type);
}

/* Resolve only the two C-family expression shapes that denote one named
 * function without evaluation: `handler` and `&handler`. Casts, conditionals,
 * comma expressions, dereferences, and calls are intentionally non-exact. */
static const char *c_exact_function_target_from_expr(CLSPContext *ctx, TSNode expr) {
    if (!ctx || ts_node_is_null(expr)) {
        return NULL;
    }
    const char *kind = ts_node_type(expr);
    if (strcmp(kind, "identifier") == 0) {
        char *name = c_node_text(ctx, expr);
        if (!name) {
            return NULL;
        }
        int fp_index = c_find_fp_binding_index(ctx, name);
        if (fp_index >= 0) {
            return ctx->fp_target_qns[fp_index];
        }
        if (c_value_shadows_function(ctx, name)) {
            return NULL;
        }
        return c_resolve_name_to_func_qn(ctx, name);
    }
    if (strcmp(kind, "pointer_expression") != 0 && strcmp(kind, "unary_expression") != 0) {
        return NULL;
    }

    bool address_of = false;
    TSNode operand = (TSNode){0};
    uint32_t child_count = ts_node_child_count(expr);
    for (uint32_t i = 0; i < child_count; i++) {
        TSNode child = ts_node_child(expr, i);
        if (ts_node_is_named(child)) {
            if (!ts_node_is_null(operand)) {
                return NULL;
            }
            operand = child;
            continue;
        }
        char *token = c_node_text(ctx, child);
        if (token && strcmp(token, "&") == 0) {
            address_of = true;
        }
    }
    if (!address_of || ts_node_is_null(operand) ||
        strcmp(ts_node_type(operand), "identifier") != 0) {
        return NULL;
    }
    char *name = c_node_text(ctx, operand);
    if (!name || c_value_shadows_function(ctx, name)) {
        return NULL;
    }
    return c_resolve_name_to_func_qn(ctx, name);
}

// Resolve a name to a type (for identifiers used as types)
static const CBMType *c_resolve_name_to_type(CLSPContext *ctx, const char *name) {
    if (!name)
        return cbm_type_unknown();

    // Builtin types
    if (is_c_builtin_type(name))
        return cbm_type_builtin(ctx->arena, name);

    // Scope lookup: typedef/using aliases are bound here.
    // If the name resolves to an alias, follow it to the underlying type.
    {
        const CBMType *scoped = cbm_scope_lookup(ctx->current_scope, name);
        if (scoped && scoped->kind == CBM_TYPE_ALIAS) {
            const CBMType *resolved = cbm_type_resolve_alias(scoped);
            if (resolved && !cbm_type_is_unknown(resolved))
                return resolved;
        }
    }

    // Template type parameters (T, U, etc.)
    if (ctx->in_template && ctx->template_param_names) {
        for (int i = 0; i < ctx->template_param_count; i++) {
            if (ctx->template_param_names[i] && strcmp(ctx->template_param_names[i], name) == 0) {
                // Return default if available, otherwise TYPE_PARAM
                if (ctx->template_param_defaults && ctx->template_param_defaults[i])
                    return ctx->template_param_defaults[i];
                return cbm_type_type_param(ctx->arena, name);
            }
        }
    }

    // Using declarations
    for (int i = 0; i < ctx->using_decl_count; i++) {
        if (strcmp(ctx->using_decl_names[i], name) == 0) {
            const CBMRegisteredType *rt =
                cbm_registry_lookup_type(ctx->registry, ctx->using_decl_qns[i]);
            if (rt)
                return cbm_type_named(ctx->arena, rt->qualified_name);
        }
    }

    // Enclosing class (nested types: Factory::Product)
    if (ctx->enclosing_class_qn) {
        const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->enclosing_class_qn, name);
        const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, qn);
        if (rt)
            return cbm_type_named(ctx->arena, qn);
    }

    // Current namespace
    if (ctx->current_namespace) {
        const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->current_namespace, name);
        const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, qn);
        if (rt)
            return cbm_type_named(ctx->arena, qn);
    }

    // Module scope
    if (ctx->module_qn) {
        const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name);
        const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, qn);
        if (rt)
            return cbm_type_named(ctx->arena, qn);
    }

    // Using namespaces
    for (int i = 0; i < ctx->using_ns_count; i++) {
        const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->using_namespaces[i], name);
        const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, qn);
        if (rt)
            return cbm_type_named(ctx->arena, qn);
    }

    // Try std:: prefix (very common)
    if (ctx->cpp_mode) {
        const char *std_qn = cbm_arena_sprintf(ctx->arena, "std.%s", name);
        const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, std_qn);
        if (rt)
            return cbm_type_named(ctx->arena, std_qn);
    }

    // Unresolved — return named with module prefix
    if (ctx->module_qn) {
        return cbm_type_named(ctx->arena,
                              cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name));
    }
    return cbm_type_named(ctx->arena, name);
}

static const char *c_enclosing_ns_qn(CLSPContext *ctx, size_t *at, const char *tail) {
    size_t mlen = ctx->module_qn ? ctx->module_qn_len : 0;
    const char *ns = ctx->current_namespace;
    if (!mlen || !ns || strncmp(ns, ctx->module_qn, mlen) != 0 || ns[mlen] != '.') {
        return NULL;
    }
    size_t len = *at ? *at : strlen(ns);
    if (len <= mlen) {
        return NULL;
    }
    const char *qn = cbm_arena_sprintf(ctx->arena, "%.*s.%s", (int)len, ns, tail);
    while (len > mlen && ns[len - 1] != '.' && ns[len - 1] != ':') {
        len--;
    }
    *at = len > mlen ? len - (ns[len - 1] == ':' ? 2 : 1) : mlen;
    return qn;
}

static const CBMType *c_named_registered_type(CLSPContext *ctx, const char *scope_qn) {
    if (cbm_registry_lookup_type(ctx->registry, scope_qn)) {
        return cbm_type_named(ctx->arena, scope_qn);
    }
    const char *mod_qn =
        cbm_registry_type_under(ctx->registry, ctx->arena, ctx->module_qn, scope_qn);
    if (mod_qn) {
        return cbm_type_named(ctx->arena, mod_qn);
    }
    size_t at = 0;
    const char *ns_qn;
    while ((ns_qn = c_enclosing_ns_qn(ctx, &at, scope_qn))) {
        if (cbm_registry_lookup_type(ctx->registry, ns_qn)) {
            return cbm_type_named(ctx->arena, ns_qn);
        }
    }
    return NULL;
}

static const char *c_module_bare_name(const CLSPContext *ctx, const char *type_qn) {
    size_t mlen = ctx->module_qn ? ctx->module_qn_len : 0;
    if (!mlen || strncmp(type_qn, ctx->module_qn, mlen) != 0 || type_qn[mlen] != '.' ||
        strchr(type_qn + mlen + 1, '.')) {
        return NULL;
    }
    return type_qn + mlen + 1;
}

static bool c_same_origin_class(const CLSPContext *ctx, const char *receiver,
                                const char *type_qn) {
    const char *dot = strrchr(type_qn, '.');
    if (!receiver || !dot) {
        return false;
    }
    size_t mlen = ctx->module_qn ? ctx->module_qn_len : 0;
    bool in_module = mlen && strncmp(type_qn, ctx->module_qn, mlen) == 0 && type_qn[mlen] == '.';
    const char *tail = in_module ? type_qn + mlen : dot;
    size_t tlen = strlen(tail);
    size_t rlen = strlen(receiver);
    if (rlen <= tlen || strcmp(receiver + rlen - tlen, tail) != 0) {
        return false;
    }
    size_t olen = (size_t)(dot - type_qn);
    return in_module ||
           (rlen > olen + tlen && strncmp(receiver, type_qn, olen) == 0 && receiver[olen] == '.');
}

static const char *c_resolve_scope_class_qn(CLSPContext *ctx, const char *scope_qn) {
    if (!ctx->registry || !scope_qn || !scope_qn[0]) {
        return NULL;
    }
    if (cbm_registry_lookup_type(ctx->registry, scope_qn)) {
        return scope_qn;
    }
    if (ctx->module_qn) {
        const char *mod_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, scope_qn);
        if (cbm_registry_lookup_type(ctx->registry, mod_qn)) {
            return mod_qn;
        }
    }
    const char *last_dot = strrchr(scope_qn, '.');
    const char *short_name = last_dot ? last_dot + 1 : scope_qn;
    size_t scope_len = strlen(scope_qn);
    const char *found = NULL;
    CBMTypeShortIter it;
    cbm_registry_types_by_short_name_chain(ctx->registry, short_name, &it);
    int i;
    while ((i = cbm_type_short_iter_next(&it)) >= 0) {
        const char *q = it.reg->types[i].qualified_name;
        size_t qlen = q ? strlen(q) : 0;
        if (qlen <= scope_len || q[qlen - scope_len - 1] != '.' ||
            strcmp(q + qlen - scope_len, scope_qn) != 0) {
            continue;
        }
        if (found && strcmp(found, q) != 0) {
            return NULL;
        }
        found = q;
    }
    return found;
}

static const CBMRegisteredFunc *c_lookup_scope_member(CLSPContext *ctx, const char *class_qn,
                                                      const char *member_name);

// ============================================================================
// c_parse_type_node: AST type node -> CBMType
// ============================================================================

const CBMType *c_parse_type_node(CLSPContext *ctx, TSNode node) {
    if (ts_node_is_null(node))
        return cbm_type_unknown();
    const char *kind = ts_node_type(node);

    // primitive_type: int, double, char, void, bool
    if (strcmp(kind, "primitive_type") == 0) {
        char *name = c_node_text(ctx, node);
        return name ? cbm_type_builtin(ctx->arena, name) : cbm_type_unknown();
    }

    // sized_type_specifier: unsigned int, long long, etc.
    if (strcmp(kind, "sized_type_specifier") == 0) {
        char *name = c_node_text(ctx, node);
        return name ? cbm_type_builtin(ctx->arena, name) : cbm_type_unknown();
    }

    // type_identifier: Foo, MyClass
    if (strcmp(kind, "type_identifier") == 0) {
        char *name = c_node_text(ctx, node);
        if (!name)
            return cbm_type_unknown();
        return c_resolve_name_to_type(ctx, name);
    }

    // qualified_identifier: std::vector, ns::Foo
    if (strcmp(kind, "qualified_identifier") == 0 || strcmp(kind, "scoped_type_identifier") == 0) {
        // Check if name field is a template_type (e.g., std::vector<Widget>)
        // If so, build scoped QN prefix and delegate to template_type handler
        TSNode name_child = ts_node_child_by_field_name(node, "name", 4);
        if (!ts_node_is_null(name_child) &&
            strcmp(ts_node_type(name_child), "template_type") == 0) {
            // Build scope prefix from scope chain
            TSNode scope_node = ts_node_child_by_field_name(node, "scope", 5);
            char *scope_text = NULL;
            if (!ts_node_is_null(scope_node)) {
                scope_text = c_node_text(ctx, scope_node);
                if (scope_text) {
                    const char *alias_qn = c_resolve_ns_alias(ctx, scope_text);
                    if (alias_qn)
                        scope_text = (char *)alias_qn;
                }
            }
            // Parse the template_type's own name
            TSNode tmpl_name = ts_node_child_by_field_name(name_child, "name", 4);
            TSNode tmpl_args = ts_node_child_by_field_name(name_child, "arguments", 9);
            char *tmpl_name_text = NULL;
            if (!ts_node_is_null(tmpl_name))
                tmpl_name_text = c_node_text(ctx, tmpl_name);
            if (!tmpl_name_text)
                return cbm_type_unknown();

            // Build full QN: scope.template_name
            const char *template_qn;
            if (scope_text) {
                const char *scoped =
                    cbm_arena_sprintf(ctx->arena, "%s::%s", scope_text, tmpl_name_text);
                template_qn = c_build_qn(ctx, scoped);
            } else {
                template_qn = c_build_qn(ctx, tmpl_name_text);
            }

            // Resolve against registry
            const CBMRegisteredType *trt = cbm_registry_lookup_type(ctx->registry, template_qn);
            if (!trt && ctx->module_qn) {
                const char *mod_qn =
                    cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, template_qn);
                trt = cbm_registry_lookup_type(ctx->registry, mod_qn);
                if (trt)
                    template_qn = mod_qn;
            }

            // Parse template arguments
            const CBMType *targs[16] = {
                NULL}; /* zero-fill: cbm_type_substitute requires NULL-terminated args
                          (uninitialized tail bound T to stack garbage -> corrupt type graph,
                          bitcoin serialize.h) */
            int targ_count = 0;
            if (!ts_node_is_null(tmpl_args)) {
                uint32_t nc = ts_node_named_child_count(tmpl_args);
                for (uint32_t i = 0; i < nc && targ_count < 15; i++) {
                    TSNode arg = ts_node_named_child(tmpl_args, i);
                    if (ts_node_is_null(arg))
                        continue;
                    const char *ak = ts_node_type(arg);
                    if (strcmp(ak, "type_descriptor") == 0) {
                        if (ts_node_named_child_count(arg) > 0)
                            targs[targ_count++] =
                                c_parse_type_node(ctx, ts_node_named_child(arg, 0));
                    } else {
                        targs[targ_count++] = c_parse_type_node(ctx, arg);
                    }
                }
            }

            if (targ_count > 0)
                return cbm_type_template(ctx->arena, template_qn, targs, targ_count);
            return cbm_type_named(ctx->arena, template_qn);
        }

        char *text = c_node_text(ctx, node);
        if (!text)
            return cbm_type_unknown();

        // Check for namespace alias at start
        TSNode scope_node = ts_node_child_by_field_name(node, "scope", 5);
        if (!ts_node_is_null(scope_node)) {
            char *scope_text = c_node_text(ctx, scope_node);
            if (scope_text) {
                const char *alias_qn = c_resolve_ns_alias(ctx, scope_text);
                if (alias_qn) {
                    if (!ts_node_is_null(name_child)) {
                        char *name = c_node_text(ctx, name_child);
                        if (name)
                            text = (char *)cbm_arena_sprintf(ctx->arena, "%s::%s", alias_qn, name);
                    }
                }
            }
        }

        const char *qn = c_build_qn(ctx, text);
        // Check registry
        const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, qn);
        if (rt)
            return cbm_type_named(ctx->arena, qn);
        return cbm_type_named(ctx->arena, qn);
    }

    // template_type: vector<int>, map<K,V>
    if (strcmp(kind, "template_type") == 0) {
        TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
        TSNode args_node = ts_node_child_by_field_name(node, "arguments", 9);

        char *name_text = NULL;
        if (!ts_node_is_null(name_node)) {
            name_text = c_node_text(ctx, name_node);
        }
        if (!name_text)
            return cbm_type_unknown();

        const char *template_qn = c_build_qn(ctx, name_text);

        // Try resolving short name to full QN
        const CBMRegisteredType *trt = cbm_registry_lookup_type(ctx->registry, template_qn);
        if (!trt && ctx->module_qn) {
            // Try with module prefix
            const char *mod_qn =
                cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, template_qn);
            trt = cbm_registry_lookup_type(ctx->registry, mod_qn);
            if (trt)
                template_qn = mod_qn;
        }
        if (!trt && ctx->current_namespace) {
            // Try with current namespace prefix (e.g., inside namespace std, "shared_ptr" →
            // "std.shared_ptr")
            const char *ns_qn =
                cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->current_namespace, template_qn);
            trt = cbm_registry_lookup_type(ctx->registry, ns_qn);
            if (trt)
                template_qn = ns_qn;
            // Also try module + namespace
            if (!trt && ctx->module_qn) {
                const char *full_qn = cbm_arena_sprintf(ctx->arena, "%s.%s.%s", ctx->module_qn,
                                                        ctx->current_namespace, template_qn);
                trt = cbm_registry_lookup_type(ctx->registry, full_qn);
                if (trt)
                    template_qn = full_qn;
            }
        }
        if (!trt) {
            // Try with std:: prefix
            const char *std_qn = cbm_arena_sprintf(ctx->arena, "std.%s", template_qn);
            trt = cbm_registry_lookup_type(ctx->registry, std_qn);
            if (trt)
                template_qn = std_qn;
        }

        // Parse template arguments
        const CBMType *targs[16] = {
            NULL}; /* zero-fill: cbm_type_substitute requires NULL-terminated args (uninitialized
                      tail bound T to stack garbage -> corrupt type graph, bitcoin serialize.h) */
        int targ_count = 0;
        if (!ts_node_is_null(args_node)) {
            uint32_t nc = ts_node_named_child_count(args_node);
            for (uint32_t i = 0; i < nc && targ_count < 15; i++) {
                TSNode arg = ts_node_named_child(args_node, i);
                if (ts_node_is_null(arg))
                    continue;
                const char *ak = ts_node_type(arg);
                if (strcmp(ak, "type_descriptor") == 0) {
                    // type_descriptor wraps a type node
                    if (ts_node_named_child_count(arg) > 0) {
                        targs[targ_count++] = c_parse_type_node(ctx, ts_node_named_child(arg, 0));
                    }
                } else {
                    targs[targ_count++] = c_parse_type_node(ctx, arg);
                }
            }
        }

        if (targ_count > 0) {
            return cbm_type_template(ctx->arena, template_qn, targs, targ_count);
        }
        return cbm_type_named(ctx->arena, template_qn);
    }

    // pointer_declarator / pointer (*) in type context
    if (strcmp(kind, "pointer_declarator") == 0 || strcmp(kind, "pointer_type") == 0) {
        if (ts_node_named_child_count(node) > 0) {
            return cbm_type_pointer(ctx->arena,
                                    c_parse_type_node(ctx, ts_node_named_child(node, 0)));
        }
        return cbm_type_pointer(ctx->arena, cbm_type_unknown());
    }

    // reference_declarator / reference_type (&)
    if (strcmp(kind, "reference_declarator") == 0 ||
        strcmp(kind, "abstract_reference_declarator") == 0) {
        if (ts_node_named_child_count(node) > 0) {
            return cbm_type_reference(ctx->arena,
                                      c_parse_type_node(ctx, ts_node_named_child(node, 0)));
        }
        return cbm_type_reference(ctx->arena, cbm_type_unknown());
    }

    // auto keyword
    if (strcmp(kind, "auto") == 0 || strcmp(kind, "placeholder_type_specifier") == 0) {
        return cbm_type_unknown(); // will be resolved from initializer
    }

    // decltype
    if (strcmp(kind, "decltype") == 0) {
        if (ts_node_named_child_count(node) > 0) {
            return c_eval_expr_type(ctx, ts_node_named_child(node, 0));
        }
        return cbm_type_unknown();
    }

    // const/volatile qualifier — strip and recurse
    if (strcmp(kind, "type_qualifier") == 0) {
        return cbm_type_unknown(); // qualifier itself has no type
    }

    // array_declarator: int[10]
    if (strcmp(kind, "array_declarator") == 0 || strcmp(kind, "array_type") == 0) {
        if (ts_node_named_child_count(node) > 0) {
            return cbm_type_slice(ctx->arena, c_parse_type_node(ctx, ts_node_named_child(node, 0)));
        }
        return cbm_type_unknown();
    }

    // function_declarator: int (*)(int)
    if (strcmp(kind, "function_declarator") == 0 ||
        strcmp(kind, "abstract_function_declarator") == 0) {
        return cbm_type_func(ctx->arena, NULL, NULL, NULL);
    }

    // struct_specifier / class_specifier (inline struct/class type)
    if (strcmp(kind, "struct_specifier") == 0 || strcmp(kind, "class_specifier") == 0) {
        TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
        if (!ts_node_is_null(name_node)) {
            char *name = c_node_text(ctx, name_node);
            if (name)
                return c_resolve_name_to_type(ctx, name);
        }
        // Anonymous struct
        CBMType *t = (CBMType *)cbm_arena_alloc(ctx->arena, sizeof(CBMType));
        memset(t, 0, sizeof(CBMType));
        t->kind = CBM_TYPE_STRUCT;
        return t;
    }

    // enum_specifier
    if (strcmp(kind, "enum_specifier") == 0) {
        TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
        if (!ts_node_is_null(name_node)) {
            char *name = c_node_text(ctx, name_node);
            if (name)
                return c_resolve_name_to_type(ctx, name);
        }
        return cbm_type_builtin(ctx->arena, "int");
    }

    // type_descriptor: wraps a type with optional qualifiers
    if (strcmp(kind, "type_descriptor") == 0) {
        uint32_t nc = ts_node_named_child_count(node);
        // Find the actual type node (skip qualifiers)
        for (uint32_t i = 0; i < nc; i++) {
            TSNode child = ts_node_named_child(node, i);
            const char *ck = ts_node_type(child);
            if (strcmp(ck, "type_qualifier") != 0) {
                return c_parse_type_node(ctx, child);
            }
        }
        return cbm_type_unknown();
    }

    // parenthesized_type: (T)
    if (strcmp(kind, "parenthesized_type") == 0 && ts_node_named_child_count(node) > 0) {
        return c_parse_type_node(ctx, ts_node_named_child(node, 0));
    }

    // dependent_type: in template scope
    if (strcmp(kind, "dependent_type") == 0 || strcmp(kind, "dependent_name") == 0) {
        char *text = c_node_text(ctx, node);
        if (text)
            return cbm_type_named(ctx->arena, c_build_qn(ctx, text));
        return cbm_type_unknown();
    }

    return cbm_type_unknown();
}

// ============================================================================
// c_simplify_type: multi-step type unwrapping (clangd simplifyType)
// ============================================================================

const CBMType *c_simplify_type(CLSPContext *ctx, const CBMType *t, bool unwrap_pointer) {
    for (int i = 0; i < 64 && t; i++) {
        // Resolve aliases
        if (t->kind == CBM_TYPE_ALIAS) {
            if (t->data.alias.underlying) {
                t = t->data.alias.underlying;
                continue;
            }
            break;
        }

        // Resolve template type parameters using defaults
        if (t->kind == CBM_TYPE_TYPE_PARAM && ctx->in_template) {
            const CBMType *resolved = c_resolve_template_param(ctx, t->data.type_param.name);
            if (resolved) {
                t = resolved;
                continue;
            }
            break; // no default available
        }

        // Unwrap references
        if (t->kind == CBM_TYPE_REFERENCE || t->kind == CBM_TYPE_RVALUE_REF) {
            t = t->data.reference.elem;
            continue;
        }

        if (!unwrap_pointer)
            break;

        // Unwrap pointer
        if (t->kind == CBM_TYPE_POINTER) {
            t = t->data.pointer.elem;
            break;
        }

        // Smart pointer: extract first template arg
        if (t->kind == CBM_TYPE_TEMPLATE && is_smart_ptr(t->data.template_type.template_name)) {
            if (t->data.template_type.arg_count > 0 && t->data.template_type.template_args) {
                t = t->data.template_type.template_args[0];
                break;
            }
        }

        // Named type with operator->
        if (t->kind == CBM_TYPE_NAMED) {
            const CBMRegisteredFunc *op = cbm_registry_lookup_method(
                ctx->registry, t->data.named.qualified_name, "operator->");
            if (op && op->signature && op->signature->kind == CBM_TYPE_FUNC &&
                op->signature->data.func.return_types && op->signature->data.func.return_types[0]) {
                t = op->signature->data.func.return_types[0];
                // deref the pointer return
                if (t->kind == CBM_TYPE_POINTER)
                    t = t->data.pointer.elem;
                break;
            }
        }

        // Template type with operator-> (e.g., optional<Widget>::operator->)
        if (t->kind == CBM_TYPE_TEMPLATE) {
            const char *tqn = t->data.template_type.template_name;
            const CBMRegisteredFunc *op = c_lookup_member(ctx, tqn, "operator->");
            if (op && op->signature && op->signature->kind == CBM_TYPE_FUNC &&
                op->signature->data.func.return_types && op->signature->data.func.return_types[0]) {
                const CBMType *ret = op->signature->data.func.return_types[0];
                // Substitute template params using receiver's template args
                if (ret->kind == CBM_TYPE_TYPE_PARAM || ret->kind == CBM_TYPE_POINTER ||
                    ret->kind == CBM_TYPE_REFERENCE) {
                    const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, tqn);
                    if (!rt && ctx->module_qn) {
                        rt = cbm_registry_lookup_type(
                            ctx->registry,
                            cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, tqn));
                    }
                    if (rt && rt->type_param_names) {
                        ret = cbm_type_substitute(ctx->arena, ret, rt->type_param_names,
                                                  t->data.template_type.template_args);
                    } else {
                        const char *fb[] = {"T", "K", "V", NULL};
                        const CBMType *fa[3] = {NULL};
                        int na = t->data.template_type.arg_count;
                        if (na > 0)
                            fa[0] = t->data.template_type.template_args[0];
                        if (na > 1)
                            fa[1] = t->data.template_type.template_args[1];
                        if (na > 2)
                            fa[2] = t->data.template_type.template_args[2];
                        ret = cbm_type_substitute(ctx->arena, ret, fb, fa);
                    }
                }
                t = ret;
                if (t->kind == CBM_TYPE_POINTER)
                    t = t->data.pointer.elem;
                break;
            }
            // Fallback: known smart pointer types — use first template arg
            if (is_smart_ptr(tqn) && t->data.template_type.arg_count > 0 &&
                t->data.template_type.template_args[0]) {
                t = t->data.template_type.template_args[0];
                break;
            }
        }

        break;
    }
    return t ? t : cbm_type_unknown();
}

// Get the QN string from a type (for member lookup)
static const char *type_to_qn(const CBMType *t) {
    if (!t)
        return NULL;
    switch (t->kind) {
    case CBM_TYPE_NAMED:
        return t->data.named.qualified_name;
    case CBM_TYPE_TEMPLATE:
        return t->data.template_type.template_name;
    default:
        return NULL;
    }
}

// ============================================================================
// c_eval_expr_type: recursive expression type evaluator
// ============================================================================

static const CBMType *c_eval_expr_type_inner(CLSPContext *ctx, TSNode node);

/* Stack guard: the evaluator recurses once per expression NESTING level (a
 * call argument, a lambda body, an operand outside a chain). The links of a
 * left-associative chain are not nesting and do not count against it; see
 * c_eval_chain_operands.
 * There is deliberately NO per-file work budget (#1527): the 10000-step cap
 * that used to sit here (#323) left every later expression in a large file
 * unresolved while the file still reported status `indexed`. What it was
 * containing -- a fluent chain re-evaluating its receiver at every link, 2^N
 * evaluations (the Bitcoin versionbits hang) -- is removed at the root by the
 * per-evaluation memo below. */
#define C_EVAL_DEPTH_LIMIT 256
enum { C_EVAL_MEMO_INITIAL_CAP = 64, C_EVAL_CHAIN_INITIAL_CAP = 64 };

static uint32_t c_eval_memo_hash(const void *id) {
    uintptr_t v = (uintptr_t)id >> 3; /* node structs are >=8-byte aligned */
    return (uint32_t)((v ^ (v >> 29)) * 2654435761u);
}

/* Empty the memo for a new outermost evaluation: O(slots the last one used). */
static void c_eval_memo_reset(CLSPContext *ctx) {
    for (int i = 0; i < ctx->eval_memo_count; i++) {
        ctx->eval_memo[ctx->eval_memo_used[i]].node_id = NULL;
    }
    ctx->eval_memo_count = 0;
}

static const CBMType *c_eval_memo_lookup(const CLSPContext *ctx, const void *id) {
    if (ctx->eval_memo_cap == 0) {
        return NULL;
    }
    uint32_t mask = (uint32_t)ctx->eval_memo_cap - 1;
    for (uint32_t i = c_eval_memo_hash(id) & mask;; i = (i + 1) & mask) {
        const struct CLSPEvalMemoSlot *e = &ctx->eval_memo[i];
        if (!e->node_id) {
            return NULL;
        }
        if (e->node_id == id) {
            return e->result;
        }
    }
}

static void c_eval_memo_place(CLSPContext *ctx, const void *id, const CBMType *result) {
    uint32_t mask = (uint32_t)ctx->eval_memo_cap - 1;
    uint32_t i = c_eval_memo_hash(id) & mask;
    while (ctx->eval_memo[i].node_id) {
        i = (i + 1) & mask;
    }
    ctx->eval_memo[i].node_id = id;
    ctx->eval_memo[i].result = result;
    ctx->eval_memo_used[ctx->eval_memo_count++] = (int)i;
}

static void *c_eval_memo_alloc(CLSPContext *ctx, size_t size) {
#ifdef CBM_ENABLE_TEST_SEAMS
    if (ctx->test_memo_allocations_left == 0)
        return NULL;
    if (ctx->test_memo_allocations_left > 0)
        ctx->test_memo_allocations_left--;
#endif
    return cbm_arena_alloc(ctx->arena, size);
}

/* Memoization is required to bound receiver re-evaluation. An allocation
 * failure stops this file's refinement and is reported to the caller. */
static bool c_eval_memo_insert(CLSPContext *ctx, const void *id, const CBMType *result) {
    if (ctx->eval_memo_count >= ctx->eval_memo_cap / 2) {
        if (ctx->eval_memo_cap > INT_MAX / 2)
            return false;
        int new_cap = ctx->eval_memo_cap ? ctx->eval_memo_cap * 2 : C_EVAL_MEMO_INITIAL_CAP;
        if ((size_t)new_cap > SIZE_MAX / sizeof(struct CLSPEvalMemoSlot) ||
            (size_t)(new_cap / 2) > SIZE_MAX / sizeof(int))
            return false;
        struct CLSPEvalMemoSlot *slots = c_eval_memo_alloc(ctx, (size_t)new_cap * sizeof(*slots));
        if (!slots)
            return false;
        int *used = c_eval_memo_alloc(ctx, (size_t)(new_cap / 2) * sizeof(int));
        if (!used)
            return false;
        memset(slots, 0, (size_t)new_cap * sizeof(*slots));
        struct CLSPEvalMemoSlot *old = ctx->eval_memo;
        const int *old_used = ctx->eval_memo_used;
        int old_count = ctx->eval_memo_count;
        ctx->eval_memo = slots;
        ctx->eval_memo_used = used;
        ctx->eval_memo_cap = new_cap;
        ctx->eval_memo_count = 0;
        for (int k = 0; k < old_count; k++) {
            const struct CLSPEvalMemoSlot *e = &old[old_used[k]];
            c_eval_memo_place(ctx, e->node_id, e->result);
        }
    }
    c_eval_memo_place(ctx, id, result);
    return true;
}

/* --- Left-associative chains are evaluated iteratively ------------------
 * A chain's length is not nesting. `a + b + ... + z`, `x.a().b()...`,
 * `p->f->g`, `m[i][j]`, consequence-nested `c ? (d ? ..) : e`, runs of
 * parentheses and comma lists are left-deep trees in which every link first
 * evaluates ONE operand and derives its own type from that operand's type.
 * Recursing through them spent native stack and a C_EVAL_DEPTH_LIMIT unit per
 * link, so a 300-term sum exceeded the guard and rolled back the whole file.
 *
 * c_eval_expr_type therefore first walks down the chain operands below the
 * node, then evaluates them innermost first, each at the caller's depth. When
 * a link is evaluated, its chain operand is already memoized, so the
 * evaluator's own recursive call into it is a memo hit one frame deep. The
 * types are exactly the recursive ones: every node is still evaluated by
 * c_eval_expr_type_inner, evaluation never mutates scope or context within
 * one outermost call (the memo relies on the same fact), and only an operand
 * the inner evaluator evaluates first and unconditionally is pre-evaluated,
 * so no node is evaluated that the recursion would not have evaluated.
 * Operands in any other position (call arguments, lambda bodies, std::move
 * operands, unary operands, ...) are genuine nesting and still count depth. */

/* A binary operator whose result is bool: c_eval_expr_type_inner returns
 * bool for it WITHOUT evaluating the left operand. Mirrors its operator test
 * (the first anonymous child's source text). */
static bool c_binary_yields_bool(const CLSPContext *ctx, TSNode node) {
    static const char *const bool_ops[] = {"==", "!=", "<", ">", "<=", ">=", "&&", "||"};
    uint32_t nc = ts_node_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode child = ts_node_child(node, i);
        if (ts_node_is_named(child)) {
            continue;
        }
        uint32_t start = ts_node_start_byte(child);
        uint32_t end = ts_node_end_byte(child);
        if (end > (uint32_t)ctx->source_len) {
            return true; /* unreadable operator: do not pre-evaluate */
        }
        size_t len = end > start ? (size_t)(end - start) : 0;
        for (size_t k = 0; k < sizeof(bool_ops) / sizeof(bool_ops[0]); k++) {
            if (strlen(bool_ops[k]) == len && memcmp(ctx->source + start, bool_ops[k], len) == 0) {
                return true;
            }
        }
        return false;
    }
    return false;
}

/* The chain operand of a link: the operand c_eval_expr_type_inner evaluates
 * first and unconditionally, whose type the link's type is derived from. A
 * null node when `node` is not a chain link. */
static TSNode c_chain_operand(const CLSPContext *ctx, TSNode node) {
    const TSNode none = {0};
    const char *kind = ts_node_type(node);
    if (strcmp(kind, "field_expression") == 0) {
        if (ts_node_is_null(ts_node_child_by_field_name(node, "field", 5))) {
            return none;
        }
        return ts_node_child_by_field_name(node, "argument", 8);
    }
    if (strcmp(kind, "call_expression") == 0) {
        TSNode fn = ts_node_child_by_field_name(node, "function", 8);
        if (ts_node_is_null(fn)) {
            return none;
        }
        /* A callee name is a leaf, and std::move/std::forward evaluate their
         * argument instead of the callee: neither continues a chain. */
        const char *fk = ts_node_type(fn);
        if (strcmp(fk, "identifier") == 0 || strcmp(fk, "qualified_identifier") == 0 ||
            strcmp(fk, "scoped_identifier") == 0 || strcmp(fk, "template_function") == 0) {
            return none;
        }
        return fn;
    }
    if (strcmp(kind, "subscript_expression") == 0) {
        return ts_node_child_by_field_name(node, "argument", 8);
    }
    if (strcmp(kind, "binary_expression") == 0) {
        return c_binary_yields_bool(ctx, node) ? none
                                               : ts_node_child_by_field_name(node, "left", 4);
    }
    if (strcmp(kind, "conditional_expression") == 0) {
        return ts_node_child_by_field_name(node, "consequence", 11);
    }
    if (strcmp(kind, "parenthesized_expression") == 0) {
        return ts_node_named_child_count(node) > 0 ? ts_node_named_child(node, 0) : none;
    }
    if (strcmp(kind, "comma_expression") == 0) {
        return ts_node_child_by_field_name(node, "right", 5);
    }
    return none;
}

/* Push a pending link. On allocation failure the caller stops collecting:
 * the rest of the chain is then evaluated recursively, under the depth
 * guard, exactly as before -- slower to fail, never a wrong type. */
static bool c_eval_chain_push(CLSPContext *ctx, TSNode link) {
    if (ctx->eval_chain_len == ctx->eval_chain_cap) {
        if (ctx->eval_chain_cap > INT_MAX / 2) {
            return false;
        }
        int new_cap = ctx->eval_chain_cap ? ctx->eval_chain_cap * 2 : C_EVAL_CHAIN_INITIAL_CAP;
        if ((size_t)new_cap > SIZE_MAX / sizeof(TSNode)) {
            return false;
        }
        TSNode *grown = cbm_arena_alloc(ctx->arena, (size_t)new_cap * sizeof(TSNode));
        if (!grown) {
            return false;
        }
        if (ctx->eval_chain_len > 0) {
            memcpy(grown, ctx->eval_chain, (size_t)ctx->eval_chain_len * sizeof(TSNode));
        }
        ctx->eval_chain = grown;
        ctx->eval_chain_cap = new_cap;
    }
    ctx->eval_chain[ctx->eval_chain_len++] = link;
    return true;
}

/* One real evaluation of a node that has no memo entry. */
static const CBMType *c_eval_expr_type_node(CLSPContext *ctx, TSNode node) {
    CBM_LSP_WORK(1); /* one real evaluation (complexity tests) */
    uint32_t trunc_before = ctx->eval_truncations;
    ctx->eval_depth++;
    const CBMType *result = c_eval_expr_type_inner(ctx, node);
    ctx->eval_depth--;
    if (!result) {
        result = cbm_type_unknown();
    }
    /* Never memoize a result a depth cutoff may have truncated: the incomplete walk
     * must stop before a second receiver branch repeats the truncated work. */
    if (!ctx->eval_failure && ctx->eval_truncations == trunc_before &&
        !c_eval_memo_insert(ctx, node.id, result)) {
        ctx->eval_failure = CBM_LSP_MEMO_FAILED;
    }
    return ctx->eval_failure ? cbm_type_unknown() : result;
}

/* Evaluate the not-yet-memoized chain operands below `node`, innermost first.
 * Nested evaluations push above the links still pending, so the stack is
 * shared; a link's index is re-read after each evaluation (it may grow). */
static void c_eval_chain_operands(CLSPContext *ctx, TSNode node) {
    int base = ctx->eval_chain_len;
    for (TSNode op = c_chain_operand(ctx, node); !ts_node_is_null(op);
         op = c_chain_operand(ctx, op)) {
        if (c_eval_memo_lookup(ctx, op.id) || !c_eval_chain_push(ctx, op)) {
            break;
        }
    }
    for (int i = ctx->eval_chain_len - 1; i >= base && !ctx->eval_failure; i--) {
        TSNode link = ctx->eval_chain[i];
        ctx->eval_chain_len = i;
        if (!c_eval_memo_lookup(ctx, link.id)) {
            (void)c_eval_expr_type_node(ctx, link);
        }
    }
    ctx->eval_chain_len = base;
}

const CBMType *c_eval_expr_type(CLSPContext *ctx, TSNode node) {
    if (ctx->eval_failure || ts_node_is_null(node))
        return cbm_type_unknown();
    if (ctx->eval_depth > C_EVAL_DEPTH_LIMIT) {
        ctx->eval_truncations++;
        ctx->eval_failure = CBM_LSP_DEPTH_EXCEEDED;
        return cbm_type_unknown();
    }
    if (ctx->eval_depth == 0) {
        c_eval_memo_reset(ctx); /* scope may have changed since the last evaluation */
    }
    const CBMType *cached = c_eval_memo_lookup(ctx, node.id);
    if (cached) {
        return cached;
    }
    c_eval_chain_operands(ctx, node);
    if (ctx->eval_failure) {
        return cbm_type_unknown();
    }
    return c_eval_expr_type_node(ctx, node);
}

/* A member call's name node: `op->Cast<LogicalGet>()` names Cast through its
 * template_method's `name` field; any other field is its own name. */
static TSNode c_member_name_node(TSNode field) {
    return strcmp(ts_node_type(field), "template_method") == 0
               ? ts_node_child_by_field_name(field, "name", 4)
               : field;
}

/* `f` called with explicit template arguments (`args_node`, the `<...>`): its
 * return type with them substituted for its registered parameter names. With
 * no names registered, a free function guesses the positional T, U, V, W; a
 * member call (`positional` false) guesses nothing, since a member's explicit
 * arguments are its own template's and the class's T is no fallback for them
 * (`b.with<Foo>(1)` on a Box<Bar> never makes T Foo). */
static const CBMType *c_func_with_explicit_args(CLSPContext *ctx, const CBMRegisteredFunc *f,
                                                TSNode args_node, bool positional) {
    // Get the base return type from the function signature
    const CBMType *base_ret = NULL;
    if (f->signature->kind == CBM_TYPE_FUNC && f->signature->data.func.return_types &&
        f->signature->data.func.return_types[0]) {
        base_ret = f->signature->data.func.return_types[0];
    }
    if (!base_ret)
        return f->signature;

    // Parse explicit template arguments from <...>
    const CBMType *targs[16] = {
        NULL}; /* zero-fill: cbm_type_substitute requires NULL-terminated args (uninitialized
                  tail bound T to stack garbage -> corrupt type graph, bitcoin serialize.h) */
    int targ_count = 0;
    if (!ts_node_is_null(args_node)) {
        uint32_t nc = ts_node_named_child_count(args_node);
        for (uint32_t i = 0; i < nc && targ_count < 15; i++) {
            TSNode arg = ts_node_named_child(args_node, i);
            if (ts_node_is_null(arg))
                continue;
            const char *ak = ts_node_type(arg);
            if (strcmp(ak, "type_descriptor") == 0) {
                if (ts_node_named_child_count(arg) > 0)
                    targs[targ_count++] = c_parse_type_node(ctx, ts_node_named_child(arg, 0));
            } else {
                targs[targ_count++] = c_parse_type_node(ctx, arg);
            }
        }
    }

    // Substitute explicit template args into return type
    if (targ_count > 0) {
        const char **tpn = f->type_param_names;
        if (tpn) {
            // Use registered type param names (e.g., ["T", NULL])
            base_ret = cbm_type_substitute(ctx->arena, base_ret, tpn, targs);
        } else if (positional) {
            // Fallback: positional T, U, V
            const char *fallback_names[] = {"T", "U", "V", "W", NULL};
            base_ret = cbm_type_substitute(ctx->arena, base_ret, fallback_names, targs);
        }
    }

    // Wrap return type in FUNC signature
    const CBMType **rets = cbm_arena_alloc(ctx->arena, 2 * sizeof(CBMType *));
    rets[0] = base_ret;
    rets[1] = NULL;
    return cbm_type_func_replace_returns(ctx->arena, f->signature, rets);
}

static const CBMType *c_eval_expr_type_inner(CLSPContext *ctx, TSNode node) {
    const char *kind = ts_node_type(node);

    // --- identifier: scope lookup ---
    if (strcmp(kind, "identifier") == 0) {
        char *name = c_node_text(ctx, node);
        if (!name)
            return cbm_type_unknown();

        // Scope lookup
        const CBMType *t = cbm_scope_lookup(ctx->current_scope, name);
        if (!cbm_type_is_unknown(t))
            return t;

        // Check if it's a registered function (before type check — functions
        // return FUNC type which lets call_expression extract return types)
        const char *fqn = c_resolve_name(ctx, name);
        if (fqn) {
            const CBMRegisteredFunc *f = cbm_registry_lookup_func(ctx->registry, fqn);
            if (f && f->signature)
                return f->signature;
        }

        // Check if it's a type name (for constructor calls / casts)
        const CBMType *type = c_resolve_name_to_type(ctx, name);
        if (type && type->kind == CBM_TYPE_NAMED) {
            // Could be a constructor call — return as type
            return type;
        }

        return cbm_type_unknown();
    }

    // --- this ---
    if (strcmp(kind, "this") == 0) {
        if (ctx->enclosing_class_qn) {
            return cbm_type_pointer(ctx->arena,
                                    cbm_type_named(ctx->arena, ctx->enclosing_class_qn));
        }
        return cbm_type_unknown();
    }

    // --- field_expression: a.b or a->b ---
    if (strcmp(kind, "field_expression") == 0) {
        TSNode arg_node = ts_node_child_by_field_name(node, "argument", 8);
        TSNode field_node = ts_node_child_by_field_name(node, "field", 5);
        if (ts_node_is_null(arg_node) || ts_node_is_null(field_node))
            return cbm_type_unknown();

        char *field_name = c_node_text(ctx, c_member_name_node(field_node));
        if (!field_name)
            return cbm_type_unknown();

        const CBMType *obj_type = c_eval_expr_type(ctx, arg_node);
        if (cbm_type_is_unknown(obj_type))
            return cbm_type_unknown();

        // Determine if this is . or -> access
        // Check for "->" operator in node text
        bool is_arrow = false;
        uint32_t nc = ts_node_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode child = ts_node_child(node, i);
            if (!ts_node_is_named(child)) {
                char *op = c_node_text(ctx, child);
                if (op && strcmp(op, "->") == 0) {
                    is_arrow = true;
                    break;
                }
            }
        }

        // Simplify type for member lookup
        const CBMType *base;
        if (is_arrow) {
            base = c_simplify_type(ctx, obj_type, true); // unwrap pointer/smart ptr
        } else {
            base = c_simplify_type(ctx, obj_type, false); // just unwrap refs/aliases
        }

        const char *type_qn = type_to_qn(base);
        if (!type_qn)
            return cbm_type_unknown();

        // Look up method
        const CBMRegisteredFunc *method = c_lookup_member(ctx, type_qn, field_name);
        if (method && method->signature) {
            TSNode targs = strcmp(ts_node_type(field_node), "template_method") == 0
                               ? ts_node_child_by_field_name(field_node, "arguments", 9)
                               : (TSNode){0};
            return ts_node_is_null(targs) ? method->signature
                                          : c_func_with_explicit_args(ctx, method, targs, false);
        }

        // Look up field
        const CBMType *field_type = c_lookup_field_type(ctx, type_qn, field_name, 0);
        if (field_type && !cbm_type_is_unknown(field_type)) {
            // Template field substitution: if field type is TYPE_PARAM (or NAMED matching
            // a template param name) and receiver is a TEMPLATE type, substitute using
            // receiver's template args.
            // e.g., pair<int, Foo>.second where second has type V → substitute V=Foo
            bool is_tparam = (field_type->kind == CBM_TYPE_TYPE_PARAM);
            // Also check NAMED types that match template param names (extract_defs
            // may register template fields as NAMED("V") rather than TYPE_PARAM("V"))
            if (!is_tparam && field_type->kind == CBM_TYPE_NAMED &&
                base->kind == CBM_TYPE_TEMPLATE) {
                const CBMRegisteredType *trt = cbm_registry_lookup_type(ctx->registry, type_qn);
                if (!trt && ctx->module_qn) {
                    trt = cbm_registry_lookup_type(
                        ctx->registry,
                        cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, type_qn));
                }
                if (trt && trt->type_param_names) {
                    const char *fname_qn = field_type->data.named.qualified_name;
                    // Extract short name from QN (after last dot)
                    const char *short_fn = strrchr(fname_qn, '.');
                    short_fn = short_fn ? short_fn + 1 : fname_qn;
                    for (int tpi = 0; trt->type_param_names[tpi]; tpi++) {
                        if (strcmp(trt->type_param_names[tpi], short_fn) == 0) {
                            is_tparam = true;
                            // Convert to TYPE_PARAM for substitution
                            field_type = cbm_type_type_param(ctx->arena, short_fn);
                            break;
                        }
                    }
                }
            }
            if (is_tparam && base->kind == CBM_TYPE_TEMPLATE &&
                base->data.template_type.template_args) {
                const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, type_qn);
                if (!rt && ctx->module_qn) {
                    rt = cbm_registry_lookup_type(
                        ctx->registry,
                        cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, type_qn));
                }
                if (rt && rt->type_param_names) {
                    field_type = cbm_type_substitute(ctx->arena, field_type, rt->type_param_names,
                                                     base->data.template_type.template_args);
                } else {
                    // Fallback: positional T, K, V
                    const char *params[] = {"T", "K", "V", "T1", "T2", NULL};
                    const CBMType *args[5] = {NULL};
                    int nargs = base->data.template_type.arg_count;
                    if (nargs > 0)
                        args[0] = base->data.template_type.template_args[0];
                    if (nargs > 0)
                        args[1] = base->data.template_type.template_args[0];
                    if (nargs > 1)
                        args[2] = base->data.template_type.template_args[1];
                    if (nargs > 0)
                        args[3] = base->data.template_type.template_args[0];
                    if (nargs > 1)
                        args[4] = base->data.template_type.template_args[1];
                    field_type = cbm_type_substitute(ctx->arena, field_type, params, args);
                }
            }
            return field_type;
        }

        return cbm_type_unknown();
    }

    // --- qualified_identifier / scoped_identifier: ns::Class::method or Enum::Value ---
    if (strcmp(kind, "qualified_identifier") == 0 || strcmp(kind, "scoped_identifier") == 0) {
        char *text = c_node_text(ctx, node);
        if (!text)
            return cbm_type_unknown();

        // Check if name child is template_function: ns::func<T> → strip template args
        TSNode qi_name_child = ts_node_child_by_field_name(node, "name", 4);
        bool qi_has_tmpl_args = false;
        TSNode qi_tmpl_args = (TSNode){0};
        if (!ts_node_is_null(qi_name_child) &&
            strcmp(ts_node_type(qi_name_child), "template_function") == 0) {
            qi_has_tmpl_args = true;
            qi_tmpl_args = ts_node_child_by_field_name(qi_name_child, "arguments", 9);
            // Build scope::bare_name without template args
            TSNode scope_node = ts_node_child_by_field_name(node, "scope", 5);
            TSNode tmpl_bare = ts_node_child_by_field_name(qi_name_child, "name", 4);
            char *scope_text = !ts_node_is_null(scope_node) ? c_node_text(ctx, scope_node) : NULL;
            char *bare_name = !ts_node_is_null(tmpl_bare) ? c_node_text(ctx, tmpl_bare) : NULL;
            if (bare_name) {
                text = scope_text
                           ? (char *)cbm_arena_sprintf(ctx->arena, "%s::%s", scope_text, bare_name)
                           : bare_name;
            }
        }

        const char *qn = c_build_qn(ctx, text);

        // Try as function: module-prefixed first (shadows stdlib stubs), then bare QN
        const CBMRegisteredFunc *f = NULL;
        if (ctx->module_qn) {
            f = cbm_registry_lookup_func(
                ctx->registry, cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, qn));
        }
        if (!f)
            f = cbm_registry_lookup_func(ctx->registry, qn);
        size_t ns_at = 0;
        const char *nq;
        while (!f && (nq = c_enclosing_ns_qn(ctx, &ns_at, qn))) {
            f = cbm_registry_lookup_func(ctx->registry, nq);
        }
        // Namespace fallback: extract_defs may omit namespace from QN.
        // "utils.create_logger" → try just "create_logger" with module prefix
        if (!f) {
            const char *ns_dot = strrchr(qn, '.');
            if (ns_dot && ctx->module_qn) {
                const char *bare = ns_dot + 1;
                f = cbm_registry_lookup_func(
                    ctx->registry, cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, bare));
                if (!f)
                    f = cbm_registry_lookup_func(ctx->registry, bare);
            }
        }
        if (f && f->signature) {
            // If template args present, substitute into return type
            if (qi_has_tmpl_args && !ts_node_is_null(qi_tmpl_args) &&
                f->signature->kind == CBM_TYPE_FUNC && f->signature->data.func.return_types &&
                f->signature->data.func.return_types[0]) {
                const CBMType *base_ret = f->signature->data.func.return_types[0];
                const CBMType *targs[16] = {
                    NULL}; /* zero-fill: cbm_type_substitute requires NULL-terminated args
                              (uninitialized tail bound T to stack garbage -> corrupt type graph,
                              bitcoin serialize.h) */
                int targ_count = 0;
                uint32_t tnc = ts_node_named_child_count(qi_tmpl_args);
                for (uint32_t ti = 0; ti < tnc && targ_count < 15; ti++) {
                    TSNode targ = ts_node_named_child(qi_tmpl_args, ti);
                    if (ts_node_is_null(targ))
                        continue;
                    const char *tak = ts_node_type(targ);
                    if (strcmp(tak, "type_descriptor") == 0) {
                        if (ts_node_named_child_count(targ) > 0)
                            targs[targ_count++] =
                                c_parse_type_node(ctx, ts_node_named_child(targ, 0));
                    } else {
                        targs[targ_count++] = c_parse_type_node(ctx, targ);
                    }
                }
                if (targ_count > 0) {
                    const char **tpn = f->type_param_names;
                    if (tpn) {
                        base_ret = cbm_type_substitute(ctx->arena, base_ret, tpn, targs);
                    } else {
                        const char *fallback[] = {"T", "U", "V", "W", NULL};
                        base_ret = cbm_type_substitute(ctx->arena, base_ret, fallback, targs);
                    }
                    // If return type is still NAMED after substitution (no TYPE_PARAM was
                    // present), wrap as TEMPLATE with explicit args so downstream code
                    // (e.g., smart pointer dereference) can extract inner types.
                    // e.g., make_shared<Widget> returns NAMED("std.shared_ptr") →
                    //        TEMPLATE("std.shared_ptr", [Widget])
                    if (base_ret->kind == CBM_TYPE_NAMED) {
                        const CBMType **final_targs = (const CBMType **)cbm_arena_alloc(
                            ctx->arena, (targ_count + 1) * sizeof(const CBMType *));
                        for (int i = 0; i < targ_count; i++)
                            final_targs[i] = targs[i];
                        final_targs[targ_count] = NULL;
                        base_ret =
                            cbm_type_template(ctx->arena, base_ret->data.named.qualified_name,
                                              final_targs, targ_count);
                    }
                }
                const CBMType **rets =
                    (const CBMType **)cbm_arena_alloc(ctx->arena, 2 * sizeof(const CBMType *));
                rets[0] = base_ret;
                rets[1] = NULL;
                return cbm_type_func_replace_returns(ctx->arena, f->signature, rets);
            }
            return f->signature;
        }

        // Try as type (bare QN then module-prefixed)
        const CBMType *as_type = c_named_registered_type(ctx, qn);
        if (as_type)
            return as_type;

        // Try as enum member: Enum::Value → look up Enum type, return int/enum type
        const char *dot = strrchr(qn, '.');
        if (dot) {
            size_t prefix_len = (size_t)(dot - qn);
            char *enum_qn = (char *)cbm_arena_alloc(ctx->arena, prefix_len + 1);
            if (enum_qn) {
                memcpy(enum_qn, qn, prefix_len);
                enum_qn[prefix_len] = '\0';
                const CBMType *enum_type = c_named_registered_type(ctx, enum_qn);
                if (enum_type) {
                    return enum_type;
                }
            }

            // Template heuristic: T::member where T is a template param with default
            if (ctx->in_template && dot) {
                size_t prefix_len2 = (size_t)(dot - qn);
                char *scope_name = (char *)cbm_arena_alloc(ctx->arena, prefix_len2 + 1);
                if (scope_name) {
                    memcpy(scope_name, qn, prefix_len2);
                    scope_name[prefix_len2] = '\0';
                    const CBMType *default_type = c_resolve_template_param(ctx, scope_name);
                    if (default_type) {
                        default_type = c_simplify_type(ctx, default_type, false);
                        const char *default_qn = type_to_qn(default_type);
                        if (default_qn) {
                            // Try as method: DefaultType::member
                            const char *member = dot + 1;
                            const CBMRegisteredFunc *mf =
                                cbm_registry_lookup_method(ctx->registry, default_qn, member);
                            if (mf && mf->signature)
                                return mf->signature;
                            // Try as static function
                            const char *dep_qn =
                                cbm_arena_sprintf(ctx->arena, "%s.%s", default_qn, member);
                            const CBMRegisteredFunc *sf =
                                cbm_registry_lookup_func(ctx->registry, dep_qn);
                            if (sf && sf->signature)
                                return sf->signature;
                        }
                    }
                }
            }

            // Class::member of a class declared in another file: its signature
            // carries the return type a chained or auto receiver dispatches on.
            const char *scope_class =
                c_resolve_scope_class_qn(ctx, cbm_arena_strndup(ctx->arena, qn, prefix_len));
            const CBMRegisteredFunc *sm =
                scope_class ? c_lookup_scope_member(ctx, scope_class, dot + 1) : NULL;
            if (sm && sm->signature) {
                return sm->signature;
            }
        }

        return cbm_type_unknown();
    }

    // --- template_function: make_shared<Widget>, make_unique<Foo> ---
    // Returns a FUNC type whose return type is TEMPLATE(base_return, [explicit_args]).
    if (strcmp(kind, "template_function") == 0) {
        TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
        TSNode args_node = ts_node_child_by_field_name(node, "arguments", 9);
        if (ts_node_is_null(name_node))
            return cbm_type_unknown();

        char *name = c_node_text(ctx, name_node);
        if (!name)
            return cbm_type_unknown();

        // Look up the function — handle both simple and qualified names
        const CBMRegisteredFunc *f = NULL;
        const char *nk = ts_node_type(name_node);
        if (strcmp(nk, "qualified_identifier") == 0 || strcmp(nk, "scoped_identifier") == 0) {
            // Qualified: std::make_shared → std.make_shared
            const char *qn = c_build_qn(ctx, name);
            f = cbm_registry_lookup_func(ctx->registry, qn);
            if (!f && ctx->module_qn) {
                const char *mod_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, qn);
                f = cbm_registry_lookup_func(ctx->registry, mod_qn);
            }
        } else {
            const char *fqn = c_resolve_name(ctx, name);
            if (fqn)
                f = cbm_registry_lookup_func(ctx->registry, fqn);
        }
        if (!f || !f->signature)
            return cbm_type_unknown();
        return c_func_with_explicit_args(ctx, f, args_node, true);
    }

    // --- call_expression: f(args) ---
    if (strcmp(kind, "call_expression") == 0) {
        TSNode func_node = ts_node_child_by_field_name(node, "function", 8);
        if (ts_node_is_null(func_node))
            return cbm_type_unknown();

        // Special-case std::move/std::forward: return operand's type (rvalue ref)
        {
            const char *fk = ts_node_type(func_node);
            char *fname = NULL;
            if (strcmp(fk, "qualified_identifier") == 0 || strcmp(fk, "scoped_identifier") == 0 ||
                strcmp(fk, "identifier") == 0) {
                fname = c_node_text(ctx, func_node);
            } else if (strcmp(fk, "template_function") == 0) {
                TSNode name_node = ts_node_child_by_field_name(func_node, "name", 4);
                if (!ts_node_is_null(name_node))
                    fname = c_node_text(ctx, name_node);
            }
            if (fname && (strcmp(fname, "std::move") == 0 || strcmp(fname, "move") == 0 ||
                          strcmp(fname, "std::forward") == 0 || strcmp(fname, "forward") == 0)) {
                TSNode call_args = ts_node_child_by_field_name(node, "arguments", 9);
                if (!ts_node_is_null(call_args) && ts_node_named_child_count(call_args) > 0) {
                    TSNode first_arg = ts_node_named_child(call_args, 0);
                    if (!ts_node_is_null(first_arg)) {
                        const CBMType *arg_type = c_eval_expr_type(ctx, first_arg);
                        // Unwrap to base type — move/forward preserves the type
                        arg_type = c_simplify_type(ctx, arg_type, false);
                        if (!cbm_type_is_unknown(arg_type))
                            return arg_type;
                    }
                }
            }
        }

        const CBMType *func_type = c_eval_expr_type(ctx, func_node);
        if (!func_type)
            return cbm_type_unknown();
        // FUNC type -> return its return type
        if (func_type->kind == CBM_TYPE_FUNC && func_type->data.func.return_types &&
            func_type->data.func.return_types[0]) {
            const CBMType *ret = func_type->data.func.return_types[0];

            // Template param substitution: try receiver's template args (method calls)
            // then try TAD from call-site argument types (free function calls)
            bool needs_subst = (ret->kind == CBM_TYPE_TYPE_PARAM || ret->kind == CBM_TYPE_NAMED ||
                                ret->kind == CBM_TYPE_POINTER || ret->kind == CBM_TYPE_REFERENCE ||
                                ret->kind == CBM_TYPE_RVALUE_REF ||
                                ret->kind == CBM_TYPE_TEMPLATE || ret->kind == CBM_TYPE_SLICE);

            if (needs_subst) {
                bool substituted = false;

                // Strategy 1: method call on templated receiver — use receiver's template args
                if (strcmp(ts_node_type(func_node), "field_expression") == 0) {
                    TSNode arg_node = ts_node_child_by_field_name(func_node, "argument", 8);
                    if (!ts_node_is_null(arg_node)) {
                        const CBMType *obj_type = c_eval_expr_type(ctx, arg_node);
                        // Use false to preserve TEMPLATE type — we need template args
                        // for substitution, not the pointed-to type from operator->
                        obj_type = c_simplify_type(ctx, obj_type, false);
                        if (obj_type && obj_type->kind == CBM_TYPE_TEMPLATE &&
                            obj_type->data.template_type.template_args) {
                            /* The receiver's arguments are its CLASS's (Box<Bar>: T = Bar),
                             * so they bind to the class's parameter names, never to the
                             * method's own: a member template's names (`template <class U>
                             * U as(U)`) take explicit arguments only
                             * (c_func_with_explicit_args). Binding Bar to U typed
                             * `b.as(foo)` as Bar, and the out-of-line
                             * `template <class T> template <class... A> T &Box<T>::emplace`,
                             * registered with its own [A], lost T. */
                            const char *recv_qn = type_to_qn(obj_type);
                            const char **tpn = NULL;
                            if (recv_qn) {
                                const CBMRegisteredType *rrt =
                                    cbm_registry_lookup_type(ctx->registry, recv_qn);
                                if (!rrt && ctx->module_qn) {
                                    rrt = cbm_registry_lookup_type(
                                        ctx->registry, cbm_arena_sprintf(ctx->arena, "%s.%s",
                                                                         ctx->module_qn, recv_qn));
                                }
                                if (rrt && rrt->type_param_names)
                                    tpn = rrt->type_param_names;
                            }

                            // Build substitution from receiver template args
                            int nargs = obj_type->data.template_type.arg_count;
                            if (tpn) {
                                // Use actual type param names from class/function registration
                                ret =
                                    cbm_type_substitute(ctx->arena, ret, tpn,
                                                        obj_type->data.template_type.template_args);
                                substituted = true;
                            } else {
                                // Fallback: positional params T, K, V, T1, T2
                                const char *params[] = {"T", "K", "V", "T1", "T2", NULL};
                                const CBMType *pargs[5] = {NULL};
                                if (nargs > 0)
                                    pargs[0] = obj_type->data.template_type.template_args[0];
                                if (nargs > 0)
                                    pargs[1] = obj_type->data.template_type.template_args[0];
                                if (nargs > 1)
                                    pargs[2] = obj_type->data.template_type.template_args[1];
                                if (nargs > 0)
                                    pargs[3] = obj_type->data.template_type.template_args[0];
                                if (nargs > 1)
                                    pargs[4] = obj_type->data.template_type.template_args[1];
                                ret = cbm_type_substitute(ctx->arena, ret, params, pargs);
                                substituted = true;
                            }
                        }
                    }
                }

                // Strategy 2: TAD — deduce template params from call-site argument types
                if (!substituted) {
                    // Find the registered function to get its type_param_names and param_types
                    const CBMRegisteredFunc *rf = NULL;
                    const char *fn_type = ts_node_type(func_node);
                    if (strcmp(fn_type, "identifier") == 0) {
                        char *fname = c_node_text(ctx, func_node);
                        if (fname) {
                            const char *fqn = c_resolve_name(ctx, fname);
                            if (fqn)
                                rf = cbm_registry_lookup_func(ctx->registry, fqn);
                        }
                    } else if (strcmp(fn_type, "qualified_identifier") == 0 ||
                               strcmp(fn_type, "scoped_identifier") == 0) {
                        char *fname = c_node_text(ctx, func_node);
                        if (fname) {
                            const char *qn = c_build_qn(ctx, fname);
                            rf = cbm_registry_lookup_func(ctx->registry, qn);
                        }
                    } else if (strcmp(fn_type, "template_function") == 0) {
                        TSNode name_node = ts_node_child_by_field_name(func_node, "name", 4);
                        if (!ts_node_is_null(name_node)) {
                            char *fname = c_node_text(ctx, name_node);
                            if (fname) {
                                const char *nk = ts_node_type(name_node);
                                if (strcmp(nk, "qualified_identifier") == 0 ||
                                    strcmp(nk, "scoped_identifier") == 0) {
                                    const char *qn = c_build_qn(ctx, fname);
                                    rf = cbm_registry_lookup_func(ctx->registry, qn);
                                    if (!rf && ctx->module_qn) {
                                        rf = cbm_registry_lookup_func(
                                            ctx->registry, cbm_arena_sprintf(ctx->arena, "%s.%s",
                                                                             ctx->module_qn, qn));
                                    }
                                } else {
                                    const char *fqn = c_resolve_name(ctx, fname);
                                    if (fqn)
                                        rf = cbm_registry_lookup_func(ctx->registry, fqn);
                                }
                            }
                        }
                    }

                    if (rf && rf->type_param_names && rf->signature &&
                        rf->signature->kind == CBM_TYPE_FUNC &&
                        rf->signature->data.func.param_types) {
                        // Deduce: match call-site arg types against param types
                        // to bind type_param_names
                        int tp_count = 0;
                        while (rf->type_param_names[tp_count])
                            tp_count++;
                        if (tp_count > 0 && tp_count <= 8) {
                            const CBMType *deduced[8] = {NULL};
                            TSNode call_args = ts_node_child_by_field_name(node, "arguments", 9);
                            int pi = 0;
                            if (!ts_node_is_null(call_args)) {
                                uint32_t anc = ts_node_named_child_count(call_args);
                                for (uint32_t ai = 0;
                                     ai < anc && rf->signature->data.func.param_types[pi]; ai++) {
                                    TSNode carg = ts_node_named_child(call_args, ai);
                                    if (ts_node_is_null(carg))
                                        continue;
                                    const CBMType *arg_t = c_eval_expr_type(ctx, carg);
                                    if (cbm_type_is_unknown(arg_t)) {
                                        pi++;
                                        continue;
                                    }
                                    // Unwrap ref/ptr from param type
                                    const CBMType *param_t =
                                        rf->signature->data.func.param_types[pi];
                                    while (param_t && (param_t->kind == CBM_TYPE_REFERENCE ||
                                                       param_t->kind == CBM_TYPE_RVALUE_REF ||
                                                       param_t->kind == CBM_TYPE_POINTER)) {
                                        if (param_t->kind == CBM_TYPE_POINTER)
                                            param_t = param_t->data.pointer.elem;
                                        else
                                            param_t = param_t->data.reference.elem;
                                    }
                                    // If param type is TYPE_PARAM, bind it
                                    if (param_t && param_t->kind == CBM_TYPE_TYPE_PARAM) {
                                        for (int ti = 0; ti < tp_count; ti++) {
                                            if (strcmp(rf->type_param_names[ti],
                                                       param_t->data.type_param.name) == 0) {
                                                // Unwrap ref/ptr from actual arg too
                                                const CBMType *unwrapped = arg_t;
                                                while (unwrapped &&
                                                       (unwrapped->kind == CBM_TYPE_REFERENCE ||
                                                        unwrapped->kind == CBM_TYPE_RVALUE_REF ||
                                                        unwrapped->kind == CBM_TYPE_POINTER)) {
                                                    if (unwrapped->kind == CBM_TYPE_POINTER)
                                                        unwrapped = unwrapped->data.pointer.elem;
                                                    else
                                                        unwrapped = unwrapped->data.reference.elem;
                                                }
                                                if (!deduced[ti])
                                                    deduced[ti] = unwrapped;
                                                break;
                                            }
                                        }
                                    }
                                    pi++;
                                }
                            }
                            // Apply deduced substitutions
                            bool any_deduced = false;
                            for (int ti = 0; ti < tp_count; ti++) {
                                if (deduced[ti]) {
                                    any_deduced = true;
                                    break;
                                }
                            }
                            if (any_deduced) {
                                const CBMType *substituted_ret = cbm_type_substitute(
                                    ctx->arena, ret, rf->type_param_names, deduced);
                                if (substituted_ret)
                                    ret = substituted_ret;
                            }
                        }
                    }
                }
            }

            // Unwrap references in return type
            if (!ret)
                return cbm_type_unknown();
            if (ret->kind == CBM_TYPE_REFERENCE || ret->kind == CBM_TYPE_RVALUE_REF)
                ret = ret->data.reference.elem;
            return ret;
        }

        // Constructor call: Type(args) — if func_node resolves to a named type
        if (func_type->kind == CBM_TYPE_NAMED) {
            return func_type;
        }

        return cbm_type_unknown();
    }

    // --- new_expression: new Foo(args) ---
    if (strcmp(kind, "new_expression") == 0) {
        TSNode type_node = ts_node_child_by_field_name(node, "type", 4);
        if (!ts_node_is_null(type_node)) {
            return cbm_type_pointer(ctx->arena, c_parse_type_node(ctx, type_node));
        }
        // Try first named child
        uint32_t nc = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode child = ts_node_named_child(node, i);
            const char *ck = ts_node_type(child);
            if (strcmp(ck, "type_identifier") == 0 || strcmp(ck, "template_type") == 0 ||
                strcmp(ck, "scoped_type_identifier") == 0 || strcmp(ck, "primitive_type") == 0) {
                return cbm_type_pointer(ctx->arena, c_parse_type_node(ctx, child));
            }
        }
        return cbm_type_pointer(ctx->arena, cbm_type_unknown());
    }

    // --- delete_expression ---
    if (strcmp(kind, "delete_expression") == 0) {
        return cbm_type_unknown(); // void
    }

    // --- subscript_expression: a[i] ---
    if (strcmp(kind, "subscript_expression") == 0) {
        TSNode arg_node = ts_node_child_by_field_name(node, "argument", 8);
        if (ts_node_is_null(arg_node))
            return cbm_type_unknown();
        const CBMType *arr_type = c_eval_expr_type(ctx, arg_node);
        if (!arr_type)
            return cbm_type_unknown();

        // Array/slice: return element
        if (arr_type->kind == CBM_TYPE_SLICE)
            return arr_type->data.slice.elem;
        if (arr_type->kind == CBM_TYPE_POINTER)
            return arr_type->data.pointer.elem;

        // Template with operator[]: return via method lookup
        const char *qn = type_to_qn(c_simplify_type(ctx, arr_type, false));
        if (qn) {
            const CBMRegisteredFunc *op =
                cbm_registry_lookup_method(ctx->registry, qn, "operator[]");
            if (op && op->signature && op->signature->kind == CBM_TYPE_FUNC &&
                op->signature->data.func.return_types && op->signature->data.func.return_types[0]) {
                const CBMType *ret = op->signature->data.func.return_types[0];
                if (ret->kind == CBM_TYPE_REFERENCE)
                    ret = ret->data.reference.elem;

                // Substitute template params
                if (ret->kind == CBM_TYPE_TYPE_PARAM && arr_type->kind == CBM_TYPE_TEMPLATE) {
                    const char *params[] = {"T", "K", "V", NULL};
                    const CBMType *args[3] = {NULL};
                    int nargs = arr_type->data.template_type.arg_count;
                    if (nargs > 0)
                        args[0] = arr_type->data.template_type.template_args[0];
                    if (nargs > 0)
                        args[1] = arr_type->data.template_type.template_args[0];
                    if (nargs > 1)
                        args[2] = arr_type->data.template_type.template_args[1];
                    ret = cbm_type_substitute(ctx->arena, ret, params, args);
                }
                return ret;
            }
        }
        return cbm_type_unknown();
    }

    // --- cast expressions ---
    if (strcmp(kind, "cast_expression") == 0) {
        TSNode type_node = ts_node_child_by_field_name(node, "type", 4);
        if (!ts_node_is_null(type_node))
            return c_parse_type_node(ctx, type_node);
        // Fallback: first named child might be type_descriptor
        if (ts_node_named_child_count(node) > 0) {
            TSNode first = ts_node_named_child(node, 0);
            if (strcmp(ts_node_type(first), "type_descriptor") == 0)
                return c_parse_type_node(ctx, first);
        }
        return cbm_type_unknown();
    }
    if (strcmp(kind, "static_cast_expression") == 0 ||
        strcmp(kind, "dynamic_cast_expression") == 0 ||
        strcmp(kind, "reinterpret_cast_expression") == 0 ||
        strcmp(kind, "const_cast_expression") == 0) {
        TSNode type_node = ts_node_child_by_field_name(node, "type", 4);
        if (!ts_node_is_null(type_node))
            return c_parse_type_node(ctx, type_node);
        return cbm_type_unknown();
    }

    // --- unary_expression: *p, &x, !x, -x ---
    if (strcmp(kind, "unary_expression") == 0) {
        TSNode operand = ts_node_child_by_field_name(node, "argument", 8);
        if (ts_node_is_null(operand)) {
            // Try "operand" field name
            operand = ts_node_child_by_field_name(node, "operand", 7);
        }
        if (ts_node_is_null(operand))
            return cbm_type_unknown();

        // Get operator from first non-named child
        for (uint32_t i = 0; i < ts_node_child_count(node); i++) {
            TSNode child = ts_node_child(node, i);
            if (!ts_node_is_named(child)) {
                char *op = c_node_text(ctx, child);
                if (!op)
                    continue;
                if (strcmp(op, "*") == 0) {
                    const CBMType *inner = c_eval_expr_type(ctx, operand);
                    inner = c_simplify_type(ctx, inner, false);
                    // TEMPLATE with operator*(): look up and substitute return type
                    if (inner && inner->kind == CBM_TYPE_TEMPLATE) {
                        const char *tqn = inner->data.template_type.template_name;
                        const CBMRegisteredFunc *opf = c_lookup_member(ctx, tqn, "operator*");
                        if (opf && opf->signature && opf->signature->kind == CBM_TYPE_FUNC &&
                            opf->signature->data.func.return_types &&
                            opf->signature->data.func.return_types[0]) {
                            const CBMType *ret = opf->signature->data.func.return_types[0];
                            const CBMRegisteredType *rt =
                                cbm_registry_lookup_type(ctx->registry, tqn);
                            if (!rt && ctx->module_qn) {
                                rt = cbm_registry_lookup_type(
                                    ctx->registry,
                                    cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, tqn));
                            }
                            if (rt && rt->type_param_names) {
                                ret = cbm_type_substitute(ctx->arena, ret, rt->type_param_names,
                                                          inner->data.template_type.template_args);
                            } else {
                                const char *fb[] = {"T", "K", "V", NULL};
                                const CBMType *fa[3] = {NULL};
                                int na = inner->data.template_type.arg_count;
                                if (na > 0)
                                    fa[0] = inner->data.template_type.template_args[0];
                                if (na > 1)
                                    fa[1] = inner->data.template_type.template_args[1];
                                if (na > 2)
                                    fa[2] = inner->data.template_type.template_args[2];
                                ret = cbm_type_substitute(ctx->arena, ret, fb, fa);
                            }
                            if (ret->kind == CBM_TYPE_REFERENCE)
                                ret = ret->data.reference.elem;
                            return ret;
                        }
                    }
                    return cbm_type_deref(inner);
                }
                if (strcmp(op, "&") == 0) {
                    return cbm_type_pointer(ctx->arena, c_eval_expr_type(ctx, operand));
                }
                if (strcmp(op, "!") == 0 || strcmp(op, "~") == 0) {
                    return c_eval_expr_type(ctx, operand);
                }
                if (strcmp(op, "-") == 0 || strcmp(op, "+") == 0) {
                    return c_eval_expr_type(ctx, operand);
                }
                break;
            }
        }
        return cbm_type_unknown();
    }

    // --- pointer_expression: *p or &x (C tree-sitter uses this instead of unary_expression) ---
    if (strcmp(kind, "pointer_expression") == 0) {
        TSNode arg = ts_node_child_by_field_name(node, "argument", 8);
        if (ts_node_is_null(arg))
            return cbm_type_unknown();
        // Check operator
        for (uint32_t i = 0; i < ts_node_child_count(node); i++) {
            TSNode child = ts_node_child(node, i);
            if (!ts_node_is_named(child)) {
                char *op = c_node_text(ctx, child);
                if (op && strcmp(op, "*") == 0) {
                    const CBMType *inner = c_eval_expr_type(ctx, arg);
                    inner = c_simplify_type(ctx, inner, false);
                    if (inner && inner->kind == CBM_TYPE_TEMPLATE) {
                        const char *tqn = inner->data.template_type.template_name;
                        const CBMRegisteredFunc *opf = c_lookup_member(ctx, tqn, "operator*");
                        if (opf && opf->signature && opf->signature->kind == CBM_TYPE_FUNC &&
                            opf->signature->data.func.return_types &&
                            opf->signature->data.func.return_types[0]) {
                            const CBMType *ret = opf->signature->data.func.return_types[0];
                            const CBMRegisteredType *rt =
                                cbm_registry_lookup_type(ctx->registry, tqn);
                            if (!rt && ctx->module_qn) {
                                rt = cbm_registry_lookup_type(
                                    ctx->registry,
                                    cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, tqn));
                            }
                            if (rt && rt->type_param_names) {
                                ret = cbm_type_substitute(ctx->arena, ret, rt->type_param_names,
                                                          inner->data.template_type.template_args);
                            } else {
                                const char *fb[] = {"T", "K", "V", NULL};
                                const CBMType *fa[3] = {NULL};
                                int na = inner->data.template_type.arg_count;
                                if (na > 0)
                                    fa[0] = inner->data.template_type.template_args[0];
                                if (na > 1)
                                    fa[1] = inner->data.template_type.template_args[1];
                                if (na > 2)
                                    fa[2] = inner->data.template_type.template_args[2];
                                ret = cbm_type_substitute(ctx->arena, ret, fb, fa);
                            }
                            if (ret->kind == CBM_TYPE_REFERENCE)
                                ret = ret->data.reference.elem;
                            return ret;
                        }
                    }
                    return cbm_type_deref(inner);
                }
                if (op && strcmp(op, "&") == 0)
                    return cbm_type_pointer(ctx->arena, c_eval_expr_type(ctx, arg));
                break;
            }
        }
        return cbm_type_unknown();
    }

    // --- update_expression: ++i, i++ ---
    if (strcmp(kind, "update_expression") == 0) {
        TSNode operand = ts_node_child_by_field_name(node, "argument", 8);
        if (!ts_node_is_null(operand))
            return c_eval_expr_type(ctx, operand);
        return cbm_type_unknown();
    }

    // --- binary_expression ---
    if (strcmp(kind, "binary_expression") == 0) {
        TSNode left = ts_node_child_by_field_name(node, "left", 4);
        // Check operator for comparison (returns bool)
        for (uint32_t i = 0; i < ts_node_child_count(node); i++) {
            TSNode child = ts_node_child(node, i);
            if (!ts_node_is_named(child)) {
                char *op = c_node_text(ctx, child);
                if (op && (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 || strcmp(op, "<") == 0 ||
                           strcmp(op, ">") == 0 || strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0 ||
                           strcmp(op, "&&") == 0 || strcmp(op, "||") == 0)) {
                    return cbm_type_builtin(ctx->arena, "bool");
                }
                break;
            }
        }
        if (!ts_node_is_null(left))
            return c_eval_expr_type(ctx, left);
        return cbm_type_unknown();
    }

    // --- conditional_expression: a ? b : c ---
    if (strcmp(kind, "conditional_expression") == 0) {
        TSNode consequence = ts_node_child_by_field_name(node, "consequence", 11);
        if (!ts_node_is_null(consequence))
            return c_eval_expr_type(ctx, consequence);
        return cbm_type_unknown();
    }

    // --- parenthesized_expression: (expr) ---
    if (strcmp(kind, "parenthesized_expression") == 0 && ts_node_named_child_count(node) > 0) {
        return c_eval_expr_type(ctx, ts_node_named_child(node, 0));
    }

    // --- comma_expression ---
    if (strcmp(kind, "comma_expression") == 0) {
        TSNode right = ts_node_child_by_field_name(node, "right", 5);
        if (!ts_node_is_null(right))
            return c_eval_expr_type(ctx, right);
        return cbm_type_unknown();
    }

    // --- sizeof / alignof ---
    if (strcmp(kind, "sizeof_expression") == 0 || strcmp(kind, "alignof_expression") == 0) {
        return cbm_type_builtin(ctx->arena, "size_t");
    }

    // --- lambda_expression ---
    if (strcmp(kind, "lambda_expression") == 0) {
        const CBMType *ret_type = NULL;

        // Phase A: trailing return type on declarator (e.g., [](int x) -> Widget { ... })
        TSNode declarator = ts_node_child_by_field_name(node, "declarator", 10);
        if (!ts_node_is_null(declarator)) {
            uint32_t dnc = ts_node_named_child_count(declarator);
            for (uint32_t di = 0; di < dnc; di++) {
                TSNode ch = ts_node_named_child(declarator, di);
                if (strcmp(ts_node_type(ch), "trailing_return_type") == 0) {
                    TSNode type_desc =
                        ts_node_named_child_count(ch) > 0 ? ts_node_named_child(ch, 0) : ch;
                    ret_type = c_parse_type_node(ctx, type_desc);
                    break;
                }
            }
        }

        // Phase B: infer from body's immediate return statements (no descent into nested lambdas)
        if (!ret_type || cbm_type_is_unknown(ret_type)) {
            TSNode body = ts_node_child_by_field_name(node, "body", 4);
            if (!ts_node_is_null(body)) {
                uint32_t bnc = ts_node_named_child_count(body);
                for (uint32_t bi = 0; bi < bnc; bi++) {
                    TSNode stmt = ts_node_named_child(body, bi);
                    if (ts_node_is_null(stmt))
                        continue;
                    const char *sk = ts_node_type(stmt);
                    // Skip nested lambdas, loops, etc. — only immediate returns
                    if (strcmp(sk, "return_statement") == 0) {
                        if (ts_node_named_child_count(stmt) > 0) {
                            TSNode ret_expr = ts_node_named_child(stmt, 0);
                            ret_type = c_eval_expr_type(ctx, ret_expr);
                        }
                        break; // first return only
                    }
                }
            }
        }

        if (ret_type && !cbm_type_is_unknown(ret_type)) {
            const CBMType **ret_types =
                (const CBMType **)cbm_arena_alloc(ctx->arena, 2 * sizeof(const CBMType *));
            if (ret_types) {
                ret_types[0] = ret_type;
                ret_types[1] = NULL;
                return cbm_type_func(ctx->arena, NULL, NULL, ret_types);
            }
        }
        return cbm_type_func(ctx->arena, NULL, NULL, NULL);
    }

    // --- co_await_expression: co_await expr → evaluate operand, return await_resume type ---
    if (strcmp(kind, "co_await_expression") == 0) {
        if (ts_node_named_child_count(node) > 0) {
            TSNode operand = ts_node_named_child(node, 0);
            const CBMType *op_type = c_eval_expr_type(ctx, operand);
            // co_await returns the result of operator co_await or the awaitable's await_resume
            // Heuristic: if operand is a template type (e.g., Task<T>), return first template arg
            op_type = c_simplify_type(ctx, op_type, false);
            if (op_type && op_type->kind == CBM_TYPE_TEMPLATE &&
                op_type->data.template_type.arg_count > 0) {
                return op_type->data.template_type.template_args[0];
            }
            // Fallback: check for await_resume method
            const char *op_qn = type_to_qn(op_type);
            if (op_qn) {
                const CBMRegisteredFunc *ar = c_lookup_member(ctx, op_qn, "await_resume");
                if (ar && ar->signature && ar->signature->kind == CBM_TYPE_FUNC &&
                    ar->signature->data.func.return_types &&
                    ar->signature->data.func.return_types[0]) {
                    return ar->signature->data.func.return_types[0];
                }
            }
        }
        return cbm_type_unknown();
    }

    // --- fold_expression: (args op ...) → return type of operand ---
    if (strcmp(kind, "fold_expression") == 0) {
        // Fold expressions apply a binary operator across a parameter pack.
        // The result type is the type of the operator applied to the pack elements.
        // Heuristic: return the type of the first named child that isn't an operator.
        uint32_t fnc = ts_node_named_child_count(node);
        for (uint32_t fi = 0; fi < fnc; fi++) {
            TSNode child = ts_node_named_child(node, fi);
            if (!ts_node_is_null(child)) {
                const CBMType *ct = c_eval_expr_type(ctx, child);
                if (!cbm_type_is_unknown(ct))
                    return ct;
            }
        }
        return cbm_type_unknown();
    }

    // --- requires_expression: requires(T x) { x.method(); } → bool ---
    if (strcmp(kind, "requires_expression") == 0) {
        return cbm_type_builtin(ctx->arena, "bool");
    }

    // --- generic_expression: _Generic(expr, type1: val1, type2: val2, ...) ---
    if (strcmp(kind, "generic_expression") == 0) {
        // C11 _Generic: evaluate the controlling expression's type,
        // then match against the association list.
        // Heuristic: return the type of the first non-default association value.
        uint32_t gnc = ts_node_named_child_count(node);
        for (uint32_t gi = 1; gi < gnc; gi++) {
            TSNode assoc = ts_node_named_child(node, gi);
            if (!ts_node_is_null(assoc)) {
                // Each association may have type + value children
                uint32_t anc = ts_node_named_child_count(assoc);
                if (anc > 0) {
                    TSNode val = ts_node_named_child(assoc, anc - 1);
                    const CBMType *vt = c_eval_expr_type(ctx, val);
                    if (!cbm_type_is_unknown(vt))
                        return vt;
                }
            }
        }
        return cbm_type_unknown();
    }

    // --- Literals ---
    if (strcmp(kind, "number_literal") == 0) {
        char *text = c_node_text(ctx, node);
        if (text) {
            // Check for float suffix or decimal point
            for (const char *p = text; *p; p++) {
                if (*p == '.' || *p == 'f' || *p == 'F' || *p == 'e' || *p == 'E')
                    return cbm_type_builtin(ctx->arena, "double");
            }
        }
        return cbm_type_builtin(ctx->arena, "int");
    }
    if (strcmp(kind, "string_literal") == 0 || strcmp(kind, "concatenated_string") == 0 ||
        strcmp(kind, "raw_string_literal") == 0) {
        // C and C++ string literals are const char*, not std::string
        // (std::string requires explicit construction or "hello"s suffix)
        return cbm_type_pointer(ctx->arena, cbm_type_builtin(ctx->arena, "char"));
    }
    if (strcmp(kind, "char_literal") == 0) {
        return cbm_type_builtin(ctx->arena, "char");
    }
    if (strcmp(kind, "true") == 0 || strcmp(kind, "false") == 0) {
        return cbm_type_builtin(ctx->arena, "bool");
    }
    if (strcmp(kind, "null") == 0 || strcmp(kind, "nullptr") == 0) {
        return cbm_type_pointer(ctx->arena, cbm_type_unknown());
    }

    // --- compound_literal_expression: (Type){...} ---
    if (strcmp(kind, "compound_literal_expression") == 0) {
        TSNode type_node = ts_node_child_by_field_name(node, "type", 4);
        if (!ts_node_is_null(type_node))
            return c_parse_type_node(ctx, type_node);
        return cbm_type_unknown();
    }

    // --- assignment_expression: a = b (returns LHS type) ---
    if (strcmp(kind, "assignment_expression") == 0) {
        TSNode left = ts_node_child_by_field_name(node, "left", 4);
        if (!ts_node_is_null(left))
            return c_eval_expr_type(ctx, left);
        return cbm_type_unknown();
    }

    // --- initializer_list: {1, 2, 3} ---
    if (strcmp(kind, "initializer_list") == 0) {
        return cbm_type_unknown(); // context-dependent
    }

    return cbm_type_unknown();
}

// ============================================================================
// c_lookup_member: method/field lookup with base class traversal
// ============================================================================

// Build "<module_qn>.<type_qn>" into a caller-provided stack buffer, replacing the
// vsnprintf("%s.%s") path (whose %s does a strlen of both args) that otherwise
// dominates the kernel cross-file resolve miss cascade. Uses the cached module_qn_len.
// Returns buf on success, or NULL if the result would not fit (caller falls back to
// cbm_arena_sprintf). The buffer is only read by the immediate registry lookup — a
// stack lifetime is sufficient (the QN is never retained).
static const char *c_build_module_prefixed(const CLSPContext *ctx, const char *type_qn, char *buf,
                                           size_t bufsz) {
    size_t mlen = ctx->module_qn_len;
    size_t tlen = strlen(type_qn);
    if (mlen + 1 + tlen + 1 > bufsz)
        return NULL; // would truncate → fall back to arena sprintf
    memcpy(buf, ctx->module_qn, mlen);
    buf[mlen] = '.';
    memcpy(buf + mlen + 1, type_qn, tlen);
    buf[mlen + 1 + tlen] = '\0';
    return buf;
}

// FNV-1a over (type_qn, 0xff separator, member_name) for the negative-lookup memo.
// 0 is remapped to 1 so it can serve as the empty-slot sentinel.
static uint64_t c_neg_memo_hash(const char *type_qn, const char *member_name) {
    uint64_t h = 1469598103934665603ULL; // FNV-1a offset basis
    for (const unsigned char *p = (const unsigned char *)type_qn; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    h ^= (uint64_t)0xffu;
    h *= 1099511628211ULL;
    for (const unsigned char *p = (const unsigned char *)member_name; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

// Open-addressing uint64 hash set, 0 = empty slot. Shared by the negative-lookup
// memo and the emitted-field-reference set; both are malloc-owned by the context.
static bool c_u64_set_contains(const uint64_t *table, int cap, uint64_t h) {
    if (!table || cap == 0)
        return false;
    uint64_t mask = (uint64_t)cap - 1;
    for (uint64_t i = h & mask;; i = (i + 1) & mask) {
        uint64_t slot = table[i];
        if (slot == 0)
            return false; // empty slot → not present
        if (slot == h)
            return true;
    }
}

// Returns true when h was not in the set before this call. Lazy alloc /
// grow-by-rehash at 70% load. On OOM the set stays as it is and h counts as new:
// every caller is correct without the set, it only saves repeated work.
static bool c_u64_set_insert(uint64_t **table, int *cap, int *count, uint64_t h) {
    if (*table == NULL) {
        uint64_t *nm = (uint64_t *)calloc(1024, sizeof(uint64_t));
        if (!nm)
            return true;
        *table = nm;
        *cap = 1024;
        *count = 0;
    } else if ((*count + 1) * 10 >= *cap * 7) {
        int new_cap = *cap * 2;
        uint64_t *nm = (uint64_t *)calloc((size_t)new_cap, sizeof(uint64_t));
        if (nm) {
            uint64_t nmask = (uint64_t)new_cap - 1;
            for (int j = 0; j < *cap; j++) {
                uint64_t v = (*table)[j];
                if (v == 0)
                    continue;
                uint64_t k = v & nmask;
                while (nm[k] != 0)
                    k = (k + 1) & nmask;
                nm[k] = v;
            }
            free(*table);
            *table = nm;
            *cap = new_cap;
        }
        // if calloc failed: keep the existing table (load may exceed 70%, still correct)
    }
    uint64_t mask = (uint64_t)*cap - 1;
    for (uint64_t i = h & mask;; i = (i + 1) & mask) {
        if ((*table)[i] == 0) {
            (*table)[i] = h;
            (*count)++;
            return true;
        }
        if ((*table)[i] == h)
            return false; // already recorded
    }
}

static bool c_neg_memo_contains(const CLSPContext *ctx, uint64_t h) {
    return c_u64_set_contains(ctx->neg_memo, ctx->neg_memo_cap, h);
}

static void c_neg_memo_insert(CLSPContext *ctx, uint64_t h) {
    // On OOM the memo is silently disabled (correctness is unaffected — the full
    // cascade still runs).
    (void)c_u64_set_insert(&ctx->neg_memo, &ctx->neg_memo_cap, &ctx->neg_memo_count, h);
}

static void c_u64_set_free(uint64_t **table, int *cap, int *count) {
    free(*table);
    *table = NULL;
    *cap = 0;
    *count = 0;
}

static void c_neg_memo_free(CLSPContext *ctx) {
    c_u64_set_free(&ctx->neg_memo, &ctx->neg_memo_cap, &ctx->neg_memo_count);
    c_u64_set_free(&ctx->field_ref_seen, &ctx->field_ref_seen_cap, &ctx->field_ref_seen_count);
}

static const char *c_short_name_candidate(CBMTypeShortIter *it, const char *shortn,
                                          const char *type_qn) {
    size_t slen = strlen(shortn);
    int i;
    while ((i = cbm_type_short_iter_next(it)) >= 0) {
        const char *q = it->reg->types[i].qualified_name;
        size_t qlen = q ? strlen(q) : 0;
        if (qlen > slen + 1 && q[qlen - slen - 1] == '.' && strcmp(q + qlen - slen, shortn) == 0 &&
            strcmp(q, type_qn) != 0) {
            return q;
        }
    }
    return NULL;
}

static const CBMRegisteredFunc *c_lookup_member_depth(CLSPContext *ctx, const char *type_qn,
                                                      const char *member_name, int depth) {
    if (!type_qn || !member_name)
        return NULL;
    if (depth > CBM_LSP_MAX_LOOKUP_DEPTH)
        return NULL;

    // Direct method lookup. Runs FIRST, before consulting the memo, so a real
    // direct-resolvable member (incl. a hash-collision victim, or one registered
    // mid-file) can never be skipped: it is returned here regardless of the memo.
    const CBMRegisteredFunc *f = cbm_registry_lookup_method(ctx->registry, type_qn, member_name);
    if (f)
        return f;

    // Negative-lookup memo (depth==0, shared read-only registry only). A recorded
    // hit means this exact (type_qn, member) already failed the whole cascade. Under
    // the sealed Tier-2 registry the module-prefix (below), base-class and short-name
    // cascades are pure, immutable functions of (type_qn, registry), so they are
    // provably still NULL and can be skipped. Only the SCOPE-ALIAS and namespace paths are
    // context-dependent, so they are still evaluated below before we trust the memo.
    // The direct lookup above already served as the collision/staleness verification.
    bool neg_memo_hit = false;
    uint64_t neg_h = 0;
    if (depth == 0 && ctx->registry_shared) {
        neg_h = c_neg_memo_hash(type_qn, member_name);
        neg_memo_hit = c_neg_memo_contains(ctx, neg_h);
    }

    // Try module-prefixed QN (e.g., "Container" -> "test.main.Container").
    // Skipped on a memo hit: provably NULL under the read-only shared registry.
    if (!neg_memo_hit && ctx->module_qn) {
        char sbuf[1024];
        const char *prefixed = c_build_module_prefixed(ctx, type_qn, sbuf, sizeof(sbuf));
        if (!prefixed)
            prefixed = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, type_qn);
        f = cbm_registry_lookup_method(ctx->registry, prefixed, member_name);
        if (f)
            return f;
    }

    // Scope-based alias: using Vec = std::vector<T>;
    // Vec is in scope as ALIAS → follow to underlying type's QN.
    // ALWAYS evaluated (scope is context-dependent — not covered by the memo).
    {
        const CBMType *scoped = cbm_scope_lookup(ctx->current_scope, type_qn);
        if (scoped && scoped->kind == CBM_TYPE_ALIAS) {
            const CBMType *underlying = cbm_type_resolve_alias(scoped);
            if (underlying && !cbm_type_is_unknown(underlying)) {
                const char *alias_target_qn = type_to_qn(underlying);
                if (alias_target_qn) {
                    f = c_lookup_member_depth(ctx, alias_target_qn, member_name, depth + 1);
                    if (f)
                        return f;
                }
            }
        }
    }

    {
        const char *bare = c_module_bare_name(ctx, type_qn);
        size_t ns_at = 0;
        const char *nq;
        while (bare && (nq = c_enclosing_ns_qn(ctx, &ns_at, bare))) {
            f = cbm_registry_lookup_method(ctx->registry, nq, member_name);
            if (f)
                return f;
        }
    }

    // Memo hit and the scope-alias path also missed: the remaining base-class and
    // short-name cascades are registry-only and provably NULL → skip them (this is
    // where the O(type_count) short-name scan is avoided). Idempotent re-insert is
    // unnecessary since neg_h is already present.
    if (neg_memo_hit)
        return NULL;

    // Check registered type for alias and base classes
    const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, type_qn);
    if (!rt && ctx->module_qn) {
        char sbuf[1024];
        const char *prefixed = c_build_module_prefixed(ctx, type_qn, sbuf, sizeof(sbuf));
        if (!prefixed)
            prefixed = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, type_qn);
        rt = cbm_registry_lookup_type(ctx->registry, prefixed);
    }
    if (rt) {
        // Alias chain
        if (rt->alias_of) {
            f = c_lookup_member_depth(ctx, rt->alias_of, member_name, depth + 1);
            if (f)
                return f;
        }

        // Base classes (embedded_types stores base class QNs)
        if (rt->embedded_types) {
            for (int i = 0; rt->embedded_types[i]; i++) {
                f = c_lookup_member_depth(ctx, rt->embedded_types[i], member_name, depth + 1);
                if (f)
                    return f;
            }
        }
    }

    /* Namespaced-type short-name fallback: a type name that resolves nowhere may
     * be a type declared inside a namespace whose registered QN carries the
     * namespace ("<module>.<ns>.Logger"), while the use site only knew the
     * file-scoped "<module>.Logger" or the bare "Logger" (e.g. the return type of
     * a namespace-scoped factory used outside that namespace). Resolve by the
     * SHORT name (last segment) against the registry and retry with the full QN.
     * Reached only after the direct/module/alias/base lookups all miss; prefers
     * a candidate from the written name's own module, then the one sharing the
     * most trailing segments with it (Scalar.ExecInput, not Table.ExecInput),
     * then an in-module match. Mirrors the C# short-name type fallback. */
    if (depth == 0 && ctx->registry) {
        const char *dot = strrchr(type_qn, '.');
        const char *shortn = dot ? dot + 1 : type_qn;
        size_t origin_len = dot ? (size_t)(dot - type_qn) : 0;
        const char *best_qn = NULL;
        size_t best_shared = 0;
        bool best_in_module = false;
        bool best_origin = false;
        const char *ns_hints[16];
        int ns_hint_count = 0;
        const char *bare_for_ns = c_module_bare_name(ctx, type_qn);
        if (bare_for_ns && ctx->current_namespace) {
            size_t ns_at = 0;
            const char *nq;
            while (ns_hint_count < 16 && (nq = c_enclosing_ns_qn(ctx, &ns_at, bare_for_ns))) {
                ns_hints[ns_hint_count++] = nq;
            }
        }
        CBMTypeShortIter it;
        cbm_registry_types_by_short_name_chain(ctx->registry, shortn, &it);
        const char *q;
        while ((q = c_short_name_candidate(&it, shortn, type_qn))) {
            size_t shared = cbm_qn_shared_tail(q, type_qn);
            for (int hi = 0; hi < ns_hint_count; hi++) {
                size_t ns_shared = cbm_qn_shared_tail(q, ns_hints[hi]);
                if (ns_shared > shared) {
                    shared = ns_shared;
                }
            }
            bool in_module =
                ctx->module_qn && strncmp(q, ctx->module_qn, strlen(ctx->module_qn)) == 0;
            bool origin =
                origin_len > 0 && strncmp(q, type_qn, origin_len) == 0 && q[origin_len] == '.';
            if (best_qn && origin != best_origin && !origin) {
                continue;
            }
            if (best_qn && origin == best_origin &&
                (shared < best_shared || (shared == best_shared && best_in_module))) {
                continue;
            }
            best_qn = q;
            best_shared = shared;
            best_in_module = in_module;
            best_origin = origin;
        }
        if (best_qn) {
            f = c_lookup_member_depth(ctx, best_qn, member_name, depth + 1);
            if (f) {
                return f;
            }
        }
    }

    // Whole cascade missed: record the negative result so a repeat of this exact
    // (type_qn, member) can skip the module-prefix/base-class/short-name work.
    if (depth == 0 && ctx->registry_shared)
        c_neg_memo_insert(ctx, neg_h);
    return NULL;
}

const CBMRegisteredFunc *c_lookup_member(CLSPContext *ctx, const char *type_qn,
                                         const char *member_name) {
    return c_lookup_member_depth(ctx, type_qn, member_name, 0);
}

/* A member of a class c_resolve_scope_class_qn already pinned down: direct,
 * then through its aliases and base classes. Entering below depth 0 skips the
 * short-name fallback, which would re-anchor the lookup onto a same-named
 * class elsewhere -- the scope names exactly this class. */
static const CBMRegisteredFunc *c_lookup_scope_member(CLSPContext *ctx, const char *class_qn,
                                                      const char *member_name) {
    return c_lookup_member_depth(ctx, class_qn, member_name, 1);
}

// True if any BASE class of type_qn (not type_qn itself) declares member_name —
// i.e. a method found directly on type_qn is an OVERRIDE of an inherited method.
// This mirrors the existing virtual-dispatch notion (a derived override of a base
// method) for the case where the override is resolved directly on the derived
// type rather than through the base.
static bool c_base_declares_member(CLSPContext *ctx, const char *type_qn, const char *member_name) {
    const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, type_qn);
    if (!rt && ctx->module_qn) {
        rt = cbm_registry_lookup_type(
            ctx->registry, cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, type_qn));
    }
    if (!rt || !rt->embedded_types)
        return false;
    for (int i = 0; rt->embedded_types[i]; i++) {
        if (c_lookup_member(ctx, rt->embedded_types[i], member_name))
            return true;
    }
    return false;
}

/* Type of the idx-th declared field, for structured-binding decomposition.
 * field_types[] is parallel to field_names[] and may hold NULL entries, so
 * only field_names[] bounds it: a binding list longer than the field list
 * (ill-formed, but present in compiler test suites) must yield NULL, never
 * read past the array into the next arena object (#1743). */
static const CBMType *c_struct_field_type_at(const CBMRegisteredType *rt, int idx) {
    if (!rt || !rt->field_names || !rt->field_types || idx < 0) {
        return NULL;
    }
    for (int i = 0; i < idx; i++) {
        if (!rt->field_names[i]) {
            return NULL;
        }
    }
    return rt->field_names[idx] ? rt->field_types[idx] : NULL;
}

// Field type lookup
static const CBMType *c_lookup_field_type(CLSPContext *ctx, const char *type_qn,
                                          const char *field_name, int depth) {
    if (!type_qn || !field_name || depth > 5)
        return NULL;

    /* The same type lookup the field-owner rows use: a use site names the
     * struct under its own module, the registry holds it under the header
     * that declares it. Without it `d->ops->shut` loses its type at the first
     * step whenever `d`'s struct comes from a header. */
    const CBMRegisteredType *rt = c_resolve_field_owner_type(ctx, type_qn);
    if (!rt)
        return NULL;

    if (rt->alias_of)
        return c_lookup_field_type(ctx, rt->alias_of, field_name, depth + 1);

    if (rt->field_names) {
        for (int i = 0; rt->field_names[i]; i++) {
            if (strcmp(rt->field_names[i], field_name) == 0 && rt->field_types &&
                rt->field_types[i])
                return rt->field_types[i];
        }
    }

    // Base classes
    if (rt->embedded_types) {
        for (int i = 0; rt->embedded_types[i]; i++) {
            const CBMType *f =
                c_lookup_field_type(ctx, rt->embedded_types[i], field_name, depth + 1);
            if (f)
                return f;
        }
    }
    return NULL;
}

// True when qn is `prefix` followed by a '.' segment boundary.
static bool c_qn_in_module(const char *qn, const char *prefix) {
    size_t plen = prefix ? strlen(prefix) : 0;
    return plen > 0 && strncmp(qn, prefix, plen) == 0 && qn[plen] == '.';
}

// The registered type a member access is made on: as written, then
// module-qualified, then by short name -- a C use site names `struct Alpha`
// while the struct is registered under the header that declares it.
//
// A short name several modules declare is taken from this module, else from a
// directly included header, else only when it is the single candidate. Two
// same-named structs with no evidence between them resolve to NOTHING: binding
// a field of the wrong struct is the defect this lookup exists to remove.
//
// Only a type that HAS members can own one. `struct Ops *ops;` inside another
// struct, a forward declaration and a parameter type each register a memberless
// `Ops` of their own scope; counted as candidates they made every such name
// ambiguous and left the object untyped. They are considered only when no
// candidate with members exists (the "typed, declares no such field" answer).
static bool c_type_has_members(const CBMRegisteredType *t) {
    return (t->field_names && t->field_names[0]) || (t->embedded_types && t->embedded_types[0]) ||
           t->alias_of;
}

// One short-name scan of c_resolve_field_owner_type. *found says whether the
// scan decided anything, including "ambiguous" (NULL with *found set).
static const CBMRegisteredType *c_field_owner_by_short_name(CLSPContext *ctx, const char *type_qn,
                                                            const char *shortn, bool members_only,
                                                            bool *found) {
    size_t slen = strlen(shortn);
    const CBMRegisteredType *included = NULL;
    const CBMRegisteredType *only = NULL;
    bool included_ambiguous = false;
    bool only_ambiguous = false;
    size_t best = 0;
    CBMTypeShortIter it;
    cbm_registry_types_by_short_name_chain(ctx->registry, shortn, &it);
    int i;
    while ((i = cbm_type_short_iter_next(&it)) >= 0) {
        const CBMRegisteredType *cand = &it.reg->types[i];
        size_t shared = cbm_qn_shared_tail(cand->qualified_name, type_qn);
        if ((!members_only || c_type_has_members(cand)) && shared > best)
            best = shared;
    }
    cbm_registry_types_by_short_name_chain(ctx->registry, shortn, &it);
    *found = false;
    while ((i = cbm_type_short_iter_next(&it)) >= 0) {
        const CBMRegisteredType *cand = &it.reg->types[i];
        const char *q = cand->qualified_name;
        size_t qlen = q ? strlen(q) : 0;
        if (qlen <= slen + 1 || q[qlen - slen - 1] != '.' || strcmp(q + qlen - slen, shortn) != 0)
            continue;
        if (members_only && !c_type_has_members(cand))
            continue;
        if (cbm_qn_shared_tail(q, type_qn) < best)
            continue;
        *found = true;
        if (c_qn_in_module(q, ctx->module_qn))
            return cand;
        if (only && strcmp(only->qualified_name, q) != 0)
            only_ambiguous = true;
        only = cand;
        for (int inc = 0; inc < ctx->include_count; inc++) {
            if (!c_qn_in_module(q, ctx->include_ns_qns[inc]))
                continue;
            if (included && strcmp(included->qualified_name, q) != 0)
                included_ambiguous = true;
            included = cand;
            break;
        }
    }
    if (included)
        return included_ambiguous ? NULL : included;
    return only_ambiguous ? NULL : only;
}

static const CBMRegisteredType *c_resolve_field_owner_type(CLSPContext *ctx, const char *type_qn) {
    const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, type_qn);
    if (!rt && ctx->module_qn) {
        char sbuf[1024];
        const char *prefixed = c_build_module_prefixed(ctx, type_qn, sbuf, sizeof(sbuf));
        if (!prefixed)
            prefixed = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, type_qn);
        rt = cbm_registry_lookup_type(ctx->registry, prefixed);
    }
    if (!ctx->registry || (rt && c_type_has_members(rt)))
        return rt;

    const char *dot = strrchr(type_qn, '.');
    const char *shortn = dot ? dot + 1 : type_qn;
    bool found = false;
    const CBMRegisteredType *owner =
        c_field_owner_by_short_name(ctx, type_qn, shortn, true, &found);
    if (found)
        return owner;
    if (rt)
        return rt;
    return c_field_owner_by_short_name(ctx, type_qn, shortn, false, &found);
}

// The registered type that DECLARES field_name, reached from type_qn through
// aliases and base classes as c_lookup_field_type walks them. A field whose
// type text did not parse still has an owner, so only the name decides.
static const CBMRegisteredType *c_lookup_field_owner(CLSPContext *ctx, const char *type_qn,
                                                     const char *field_name, int depth) {
    if (!type_qn || !field_name || depth > 5)
        return NULL;

    const CBMRegisteredType *rt = c_resolve_field_owner_type(ctx, type_qn);
    if (!rt)
        return NULL;

    if (rt->alias_of)
        return c_lookup_field_owner(ctx, rt->alias_of, field_name, depth + 1);

    if (rt->field_names) {
        for (int i = 0; rt->field_names[i]; i++) {
            if (strcmp(rt->field_names[i], field_name) == 0)
                return rt;
        }
    }

    if (rt->embedded_types) {
        for (int i = 0; rt->embedded_types[i]; i++) {
            const CBMRegisteredType *owner =
                c_lookup_field_owner(ctx, rt->embedded_types[i], field_name, depth + 1);
            if (owner)
                return owner;
        }
    }
    return NULL;
}

// ============================================================================
// c_process_statement: bind variables from statements
// ============================================================================

// Parse a declaration to extract type and declarators
static const CBMType *c_parse_declaration_type(CLSPContext *ctx, TSNode decl_node) {
    // Look for type node in declaration children
    uint32_t nc = ts_node_named_child_count(decl_node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode child = ts_node_named_child(decl_node, i);
        const char *ck = ts_node_type(child);

        // Skip declarators and non-type specifiers
        if (strcmp(ck, "init_declarator") == 0 || strcmp(ck, "identifier") == 0 ||
            strcmp(ck, "pointer_declarator") == 0 || strcmp(ck, "reference_declarator") == 0 ||
            strcmp(ck, "array_declarator") == 0 || strcmp(ck, "function_declarator") == 0 ||
            strcmp(ck, "storage_class_specifier") == 0 || strcmp(ck, "type_qualifier") == 0 ||
            strcmp(ck, "virtual") == 0 || strcmp(ck, "explicit") == 0 ||
            strcmp(ck, "virtual_function_specifier") == 0 || strcmp(ck, "access_specifier") == 0 ||
            strcmp(ck, "friend") == 0 || strcmp(ck, "comment") == 0)
            continue;

        // Found a type node
        return c_parse_type_node(ctx, child);
    }
    return cbm_type_unknown();
}

/* A local variable, a parameter or a data member. It hides any type of the same
 * name. */
static bool c_names_a_value(CLSPContext *ctx, const char *name) {
    const CBMVarBinding *local = cbm_scope_lookup_binding(ctx->current_scope, name);
    if (local) {
        return !local->type || local->type->kind != CBM_TYPE_ALIAS;
    }
    return name && ctx->enclosing_class_qn &&
           c_lookup_field_type(ctx, ctx->enclosing_class_qn, name, 0) != NULL;
}

/* `Widget w(size);` has the syntax of a prototype, so the grammar reports `size`
 * as a parameter type. A prototype lists types only: one argument that names a
 * value settles that this is a variable with constructor arguments. */
static bool c_declares_constructed_variable(CLSPContext *ctx, TSNode function_declarator) {
    TSNode name = ts_node_child_by_field_name(function_declarator, "declarator", 10);
    TSNode params = ts_node_child_by_field_name(function_declarator, "parameters", 10);
    if (!ctx->cpp_mode || ts_node_is_null(name) || ts_node_is_null(params) ||
        strcmp(ts_node_type(name), "identifier") != 0) {
        return false;
    }
    uint32_t count = ts_node_named_child_count(params);
    for (uint32_t i = 0; i < count; i++) {
        TSNode type = ts_node_child_by_field_name(ts_node_named_child(params, i), "type", 4);
        if (!ts_node_is_null(type) && strcmp(ts_node_type(type), "type_identifier") == 0 &&
            c_names_a_value(ctx, c_node_text(ctx, type))) {
            return true;
        }
    }
    return false;
}

/* A pointer outside the function declarator describes its return type.
 * The declarator inside distinguishes int *f(int) from int (*f)(int). */
static TSNode c_function_declarator(TSNode decl) {
    while (!ts_node_is_null(decl) && strcmp(ts_node_type(decl), "pointer_declarator") == 0) {
        decl = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
    }
    return !ts_node_is_null(decl) && strcmp(ts_node_type(decl), "function_declarator") == 0
               ? decl
               : (TSNode){0};
}

static TSNode c_declarator_tail(TSNode node) {
    uint32_t nc = ts_node_named_child_count(node);
    return nc > 0 ? ts_node_named_child(node, nc - 1) : (TSNode){0};
}

static char *c_declarator_identifier(CLSPContext *ctx, TSNode node) {
    if (ts_node_is_null(node) || strcmp(ts_node_type(node), "identifier") != 0)
        return NULL;
    return c_node_text(ctx, node);
}

static char *c_pointer_identifier(CLSPContext *ctx, TSNode decl, int *depth) {
    *depth = 0;
    while (!ts_node_is_null(decl) && strcmp(ts_node_type(decl), "pointer_declarator") == 0) {
        (*depth)++;
        decl = c_declarator_tail(decl);
    }
    return c_declarator_identifier(ctx, decl);
}

static const CBMType *c_wrap_pointer_type(CLSPContext *ctx, const CBMType *type, int depth) {
    for (int i = 0; i < depth; i++)
        type = cbm_type_pointer(ctx->arena, type);
    return type;
}

static char *c_array_identifier(CLSPContext *ctx, TSNode decl) {
    return c_declarator_identifier(ctx, ts_node_child_by_field_name(decl, TS_FIELD("declarator")));
}

static const CBMType *c_structured_element_type(CLSPContext *ctx, const CBMType *type, int pos) {
    const CBMType *element = cbm_type_unknown();
    if (!type)
        return element;
    if (type->kind == CBM_TYPE_TEMPLATE && type->data.template_type.template_args &&
        pos < type->data.template_type.arg_count)
        element = type->data.template_type.template_args[pos];
    if (!cbm_type_is_unknown(element))
        return element;
    if (type->kind == CBM_TYPE_SLICE)
        return type->data.slice.elem;

    const char *qn = type_to_qn(type);
    const CBMRegisteredType *rt = qn ? cbm_registry_lookup_type(ctx->registry, qn) : NULL;
    if (!rt && qn && ctx->module_qn)
        rt = cbm_registry_lookup_type(ctx->registry,
                                      cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, qn));
    const CBMType *field = c_struct_field_type_at(rt, pos);
    return field ? field : element;
}

static void c_bind_structured_declarator(CLSPContext *ctx, TSNode decl, const CBMType *type) {
    int pos = 0;
    for (uint32_t i = 0; i < ts_node_named_child_count(decl); i++) {
        char *name = c_declarator_identifier(ctx, ts_node_named_child(decl, i));
        if (name)
            cbm_scope_bind(ctx->current_scope, name, c_structured_element_type(ctx, type, pos++));
    }
}

static TSNode c_function_name_declarator(TSNode fn, bool allow_reference, bool *saw_pointer) {
    TSNode decl = ts_node_child_by_field_name(fn, TS_FIELD("declarator"));
    *saw_pointer = false;
    while (!ts_node_is_null(decl)) {
        const char *kind = ts_node_type(decl);
        if (strcmp(kind, "identifier") == 0)
            return decl;
        if (strcmp(kind, "pointer_declarator") == 0)
            *saw_pointer = true;
        else if (strcmp(kind, "parenthesized_declarator") != 0 &&
                 !(allow_reference && strcmp(kind, "reference_declarator") == 0))
            break;
        decl = c_declarator_tail(decl);
    }
    return (TSNode){0};
}

static void c_bind_initialized_name(CLSPContext *ctx, const char *name, const CBMType *type,
                                    TSNode value) {
    if (!name || !name[0] || strcmp(name, "_") == 0)
        return;

    cbm_scope_bind(ctx->current_scope, name, type);
    bool callable = type && (type->kind == CBM_TYPE_FUNC || type->kind == CBM_TYPE_POINTER);
    const char *fp_target = NULL;
    if (!ts_node_is_null(value)) {
        fp_target = c_exact_function_target_from_expr(ctx, value);
        if (!fp_target) {
            /* DLL/dynamic resolver: a cast or callable type corroborates the string target. */
            bool has_cast = false;
            const char *dll_func = c_extract_dll_resolve_name(ctx, value, &has_cast);
            if (dll_func && (callable || has_cast))
                fp_target = cbm_arena_sprintf(ctx->arena, "external.%s", dll_func);
        }
    }

    /* An unknown target shadows an outer exact target and permits a later exact assignment. */
    if (callable || fp_target)
        c_add_fp_target(ctx, name, fp_target);
}

static TSNode c_structured_declarator(TSNode decl, const char *kind) {
    if (strcmp(kind, "reference_declarator") == 0 && ts_node_named_child_count(decl) > 0)
        decl = ts_node_named_child(decl, 0);
    if (strcmp(ts_node_type(decl), "structured_binding_declarator") == 0)
        return decl;
    return (TSNode){0};
}

static void c_bind_initialized_declarator(CLSPContext *ctx, TSNode node, const CBMType *type,
                                          bool has_auto) {
    TSNode decl = ts_node_child_by_field_name(node, TS_FIELD("declarator"));
    TSNode value = ts_node_child_by_field_name(node, TS_FIELD("value"));
    if (has_auto && !ts_node_is_null(value))
        type = c_eval_expr_type(ctx, value);
    if (ts_node_is_null(decl))
        return;

    const char *kind = ts_node_type(decl);
    TSNode structured = c_structured_declarator(decl, kind);
    if (!ts_node_is_null(structured)) {
        const CBMType *rhs = cbm_type_unknown();
        if (!ts_node_is_null(value))
            rhs = c_simplify_type(ctx, c_eval_expr_type(ctx, value), false);
        c_bind_structured_declarator(ctx, structured, rhs);
        return;
    }

    char *name = NULL;
    if (strcmp(kind, "identifier") == 0) {
        name = c_node_text(ctx, decl);
    } else if (strcmp(kind, "pointer_declarator") == 0) {
        int depth;
        name = c_pointer_identifier(ctx, decl, &depth);
        /* An inferred auto* type already includes its pointer depth. */
        if (!has_auto)
            type = c_wrap_pointer_type(ctx, type, depth);
    } else if (strcmp(kind, "reference_declarator") == 0) {
        name = c_declarator_identifier(ctx, ts_node_named_child(decl, 0));
        if (!has_auto)
            type = cbm_type_reference(ctx->arena, type);
    } else if (strcmp(kind, "function_declarator") == 0) {
        bool saw_pointer;
        TSNode id = c_function_name_declarator(decl, false, &saw_pointer);
        /* A malformed C++ class can recover a method body as an initializer.
         * Without a pointer declarator that recovery supplies no value binding. */
        if (ctx->cpp_mode && !saw_pointer && ts_node_has_error(node)) {
            return;
        }
        name = c_declarator_identifier(ctx, id);
        type = cbm_type_pointer(ctx->arena, type);
    } else if (strcmp(kind, "array_declarator") == 0) {
        name = c_array_identifier(ctx, decl);
        type = cbm_type_slice(ctx->arena, type);
    }
    c_bind_initialized_name(ctx, name, type, value);
}

static void c_bind_pointer_declarator(CLSPContext *ctx, TSNode decl, const CBMType *type) {
    int depth;
    char *name = c_pointer_identifier(ctx, decl, &depth);
    if (name)
        cbm_scope_bind(ctx->current_scope, name, c_wrap_pointer_type(ctx, type, depth));
}

static void c_bind_function_declarator(CLSPContext *ctx, TSNode fn, const CBMType *type,
                                       bool declared_static) {
    /* Distinguish int (*fp)(void) from int f(void). */
    bool saw_pointer;
    TSNode id = c_function_name_declarator(fn, true, &saw_pointer);
    if (ts_node_is_null(id))
        return;
    char *name = c_node_text(ctx, id);
    if (!saw_pointer && c_declares_constructed_variable(ctx, fn)) {
        cbm_scope_bind(ctx->current_scope, name, type);
    } else if (!saw_pointer) {
        c_bind_prototype(ctx, name, declared_static);
    } else if (name && name[0]) {
        cbm_scope_bind(ctx->current_scope, name, cbm_type_pointer(ctx->arena, type));
        c_add_fp_target(ctx, name, NULL);
    }
}

static void c_bind_declarator(CLSPContext *ctx, TSNode child, const CBMType *type, bool has_auto,
                              bool declared_static) {
    const char *kind = ts_node_type(child);
    if (strcmp(kind, "init_declarator") == 0) {
        c_bind_initialized_declarator(ctx, child, type, has_auto);
        return;
    }
    if (strcmp(kind, "identifier") == 0) {
        char *name = c_node_text(ctx, child);
        if (!ctx->cpp_mode && type && type->kind == CBM_TYPE_FUNC)
            c_bind_prototype(ctx, name, declared_static);
        else if (name && name[0])
            cbm_scope_bind(ctx->current_scope, name, type);
        return;
    }

    TSNode fn = c_function_declarator(child);
    if (!ts_node_is_null(fn)) {
        c_bind_function_declarator(ctx, fn, type, declared_static);
    } else if (strcmp(kind, "pointer_declarator") == 0) {
        c_bind_pointer_declarator(ctx, child, type);
    } else if (strcmp(kind, "array_declarator") == 0) {
        char *name = c_array_identifier(ctx, child);
        if (name)
            cbm_scope_bind(ctx->current_scope, name, cbm_type_slice(ctx->arena, type));
    }
}

static bool c_is_auto_type(const char *kind) {
    return strcmp(kind, "placeholder_type_specifier") == 0 || strcmp(kind, "auto") == 0;
}

static void c_process_declaration(CLSPContext *ctx, TSNode node) {
    if (!ctx->cpp_mode && cbm_c_branch_activity(node, ctx->source) == CBM_C_BRANCH_DEAD)
        return;
    const CBMType *type = c_parse_declaration_type(ctx, node);
    bool has_auto = false;
    uint32_t nc = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode child = ts_node_named_child(node, i);
        const char *kind = ts_node_type(child);
        if (c_is_auto_type(kind)) {
            has_auto = true;
            break;
        }
        if (strcmp(kind, "decltype") == 0) {
            type = c_parse_type_node(ctx, child);
            break;
        }
    }

    bool declared_static = !ctx->cpp_mode && cbm_c_has_static_storage(node);
    for (uint32_t i = 0; i < nc; i++)
        c_bind_declarator(ctx, ts_node_named_child(node, i), type, has_auto, declared_static);
}

/* Function-pointer reassignment. Only a plain, unconditional assignment to
 * one named function preserves exact identity. Every other assignment to a
 * tracked fp explicitly invalidates the old target. Inside control flow we
 * also invalidate after an exact-looking assignment: without path merging,
 * the pre-branch value remains a possible runtime target. */
static void c_process_assignment(CLSPContext *ctx, TSNode node) {
    bool simple_assignment = false;
    for (uint32_t i = 0; i < ts_node_child_count(node); i++) {
        TSNode child = ts_node_child(node, i);
        if (!ts_node_is_named(child)) {
            char *op = c_node_text(ctx, child);
            if (op && strcmp(op, "=") == 0) {
                simple_assignment = true;
                break;
            }
        }
    }
    TSNode left = ts_node_child_by_field_name(node, "left", 4);
    TSNode right = ts_node_child_by_field_name(node, "right", 5);
    if (!ts_node_is_null(left) && strcmp(ts_node_type(left), "identifier") == 0) {
        char *var_name = c_node_text(ctx, left);
        if (var_name && c_find_fp_binding_index(ctx, var_name) >= 0) {
            const char *target_qn = simple_assignment && !ts_node_is_null(right)
                                        ? c_exact_function_target_from_expr(ctx, right)
                                        : NULL;
            c_update_fp_target(ctx, var_name, ctx->control_flow_depth == 0 ? target_qn : NULL);
        }
    }
}

static void c_add_using_enum(CLSPContext *ctx, const char *name) {
    const char *qn = c_build_qn(ctx, name);
    const CBMRegisteredType *type = cbm_registry_lookup_type(ctx->registry, qn);
    if (!type && ctx->module_qn) {
        qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, qn);
        type = cbm_registry_lookup_type(ctx->registry, qn);
    }
    if (!type && ctx->current_namespace)
        qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->current_namespace, name);

    /* Preserve unresolved enum names for name lookup. */
    c_add_using_namespace(ctx, qn);
}

static void c_import_using_name(CLSPContext *ctx, TSNode child, bool is_namespace, bool is_enum) {
    const char *kind = ts_node_type(child);
    bool qualified =
        strcmp(kind, "qualified_identifier") == 0 || strcmp(kind, "scoped_identifier") == 0;
    bool namespace_or_enum_identifier =
        (is_namespace || is_enum) && strcmp(kind, "identifier") == 0;
    if (!qualified && !namespace_or_enum_identifier &&
        !(is_enum && strcmp(kind, "type_identifier") == 0))
        return;
    const char *name = c_node_text(ctx, child);
    if (!name)
        return;

    if (is_enum) {
        c_add_using_enum(ctx, name);
    } else if (is_namespace) {
        c_add_using_namespace(ctx, c_build_qn(ctx, name));
    } else {
        const char *qn = c_build_qn(ctx, name);
        const char *dot = strrchr(qn, '.');
        c_add_using_decl(ctx, dot ? dot + 1 : qn, qn);
    }
}

static void c_process_using_declaration(CLSPContext *ctx, TSNode node) {
    char *text = c_node_text(ctx, node);
    if (!text)
        return;
    bool is_namespace = strstr(text, "namespace") != NULL;
    bool is_enum = !is_namespace && strstr(text, "enum") != NULL;
    uint32_t nc = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < nc; i++)
        c_import_using_name(ctx, ts_node_named_child(node, i), is_namespace, is_enum);
}

static void c_bind_type_alias(CLSPContext *ctx, const char *name, const CBMType *target) {
    const char *scope = ctx->current_namespace ? ctx->current_namespace : ctx->module_qn;
    const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", scope, name);
    cbm_scope_bind(ctx->current_scope, name, cbm_type_alias(ctx->arena, qn, target));
}

// alias_declaration: using Foo = Bar;
static void c_process_alias_declaration(CLSPContext *ctx, TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    TSNode type_node = ts_node_child_by_field_name(node, "type", 4);
    if (!ts_node_is_null(name_node) && !ts_node_is_null(type_node)) {
        char *alias_name = c_node_text(ctx, name_node);
        const CBMType *target = c_parse_type_node(ctx, type_node);
        if (alias_name && target) {
            c_bind_type_alias(ctx, alias_name, target);
        }
    }
}

// namespace_alias_definition: namespace fs = std::filesystem;
static void c_process_namespace_alias(CLSPContext *ctx, TSNode node) {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    TSNode value_node = ts_node_child_by_field_name(node, "value", 5);
    if (ts_node_is_null(value_node)) {
        // Try last named child
        uint32_t nc = ts_node_named_child_count(node);
        if (nc >= 2) {
            name_node = ts_node_named_child(node, 0);
            value_node = ts_node_named_child(node, nc - 1);
        }
    }
    if (!ts_node_is_null(name_node) && !ts_node_is_null(value_node)) {
        char *alias = c_node_text(ctx, name_node);
        char *target = c_node_text(ctx, value_node);
        if (alias && target) {
            c_add_ns_alias(ctx, alias, c_build_qn(ctx, target));
        }
    }
}

static void c_bind_function_typedef(CLSPContext *ctx, TSNode decl, const CBMType *target) {
    TSNode id = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
    if (ts_node_is_null(id) || strcmp(ts_node_type(id), "type_identifier") != 0)
        return;
    const char *name = c_node_text(ctx, id);
    const CBMType *returns[] = {target, NULL};
    if (name) {
        const CBMType *type = cbm_type_func(ctx->arena, NULL, NULL, returns);
        cbm_scope_bind(ctx->current_scope, name, cbm_type_alias(ctx->arena, name, type));
    }
}

static void c_bind_typedef_declarator(CLSPContext *ctx, TSNode child, const CBMType *target) {
    const char *kind = ts_node_type(child);
    if (!ctx->cpp_mode && strcmp(kind, "function_declarator") == 0) {
        c_bind_function_typedef(ctx, child, target);
        return;
    }

    /* An anonymous aggregate is registered under its declared name. */
    if (strcmp(kind, "type_identifier") == 0 && !(target && target->kind == CBM_TYPE_STRUCT)) {
        const char *name = c_node_text(ctx, child);
        if (name)
            c_bind_type_alias(ctx, name, target);
    }
}

static void c_process_typedef(CLSPContext *ctx, TSNode node) {
    const CBMType *target = cbm_type_unknown();
    bool found_type = false;
    uint32_t nc = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode child = ts_node_named_child(node, i);
        const char *kind = ts_node_type(child);
        /* A type_identifier before any specifier is the aliased type. */
        if (!found_type && strcmp(kind, "pointer_declarator") != 0 &&
            strcmp(kind, "identifier") != 0) {
            target = c_parse_type_node(ctx, child);
            found_type = true;
        } else if (found_type) {
            c_bind_typedef_declarator(ctx, child, target);
        }
    }
}

static const CBMType *c_range_member_return(CLSPContext *ctx, const char *qn, const char *name) {
    const CBMRegisteredFunc *fn = c_lookup_member(ctx, qn, name);
    if (fn && fn->signature && fn->signature->kind == CBM_TYPE_FUNC &&
        fn->signature->data.func.return_types)
        return fn->signature->data.func.return_types[0];
    return NULL;
}

static const CBMType *c_range_element_type(CLSPContext *ctx, const CBMType *container) {
    if (!container)
        return cbm_type_unknown();
    if (container->kind == CBM_TYPE_SLICE)
        return container->data.slice.elem;
    if (container->kind == CBM_TYPE_TEMPLATE && container->data.template_type.arg_count > 0) {
        const char *name = container->data.template_type.template_name;
        const CBMType **args = container->data.template_type.template_args;
        if (name && container->data.template_type.arg_count >= 2 &&
            (strstr(name, "map") || strstr(name, "Map"))) {
            const CBMType *pair[] = {args[0], args[1], NULL};
            return cbm_type_template(ctx->arena, "std.pair", pair, 2);
        }
        return args[0];
    }
    if (container->kind == CBM_TYPE_NAMED) {
        /* Iterator protocol: begin() returns an iterator whose operator* yields the element. */
        const CBMType *iter =
            c_range_member_return(ctx, container->data.named.qualified_name, "begin");
        const char *iter_qn = type_to_qn(iter);
        const CBMType *elem = iter_qn ? c_range_member_return(ctx, iter_qn, "operator*") : NULL;
        if (elem)
            return elem;
    }
    return cbm_type_unknown();
}

static void c_process_range_loop(CLSPContext *ctx, TSNode node) {
    TSNode decl = ts_node_child_by_field_name(node, TS_FIELD("declarator"));
    TSNode type = ts_node_child_by_field_name(node, TS_FIELD("type"));
    TSNode right = ts_node_child_by_field_name(node, TS_FIELD("right"));

    const CBMType *elem = cbm_type_unknown();
    if (!ts_node_is_null(right))
        elem = c_range_element_type(ctx, c_eval_expr_type(ctx, right));
    if (!ts_node_is_null(type) && !c_is_auto_type(ts_node_type(type)))
        elem = c_parse_type_node(ctx, type);
    if (ts_node_is_null(decl))
        return;

    if (strcmp(ts_node_type(decl), "reference_declarator") == 0 &&
        ts_node_named_child_count(decl) > 0)
        decl = ts_node_named_child(decl, 0);
    if (strcmp(ts_node_type(decl), "structured_binding_declarator") == 0) {
        c_bind_structured_declarator(ctx, decl, elem);
    } else {
        const char *name = c_declarator_identifier(ctx, decl);
        if (name)
            cbm_scope_bind(ctx->current_scope, name, elem);
    }
}

static void c_bind_callback_parameter(CLSPContext *ctx, TSNode node, const CBMType *type) {
    /* Both int (*cb)(int) and int cb(int) bind a callback parameter. */
    const char *name = c_declarator_identifier(ctx, cbm_resolve_c_declarator_name_node(node));
    if (name) {
        cbm_scope_bind(ctx->current_scope, name, cbm_type_pointer(ctx->arena, type));
        c_add_fp_target(ctx, name, NULL);
    }
}

static void c_process_parameter(CLSPContext *ctx, TSNode node) {
    TSNode type_node = ts_node_child_by_field_name(node, TS_FIELD("type"));
    TSNode decl = ts_node_child_by_field_name(node, TS_FIELD("declarator"));
    if (ts_node_is_null(type_node))
        return;
    const CBMType *type = c_parse_type_node(ctx, type_node);
    if (ts_node_is_null(decl))
        return;

    const char *kind = ts_node_type(decl);
    if (strcmp(kind, "identifier") == 0) {
        const char *name = c_node_text(ctx, decl);
        if (name)
            cbm_scope_bind(ctx->current_scope, name, type);
    } else if (!ts_node_is_null(c_function_declarator(decl))) {
        c_bind_callback_parameter(ctx, node, type);
    } else if (strcmp(kind, "pointer_declarator") == 0) {
        c_bind_pointer_declarator(ctx, decl, type);
    } else if (strcmp(kind, "reference_declarator") == 0) {
        const char *name = c_declarator_identifier(ctx, ts_node_named_child(decl, 0));
        if (name)
            cbm_scope_bind(ctx->current_scope, name, cbm_type_reference(ctx->arena, type));
    }
}

void c_process_statement(CLSPContext *ctx, TSNode node) {
    if (ctx->eval_failure || ts_node_is_null(node))
        return;
    const char *kind = ts_node_type(node);

    if (strcmp(kind, "declaration") == 0)
        c_process_declaration(ctx, node);
    else if (strcmp(kind, "assignment_expression") == 0)
        c_process_assignment(ctx, node);
    else if (strcmp(kind, "using_declaration") == 0)
        c_process_using_declaration(ctx, node);
    else if (strcmp(kind, "alias_declaration") == 0)
        c_process_alias_declaration(ctx, node);
    else if (strcmp(kind, "type_definition") == 0 &&
             (ctx->cpp_mode || cbm_c_branch_activity(node, ctx->source) != CBM_C_BRANCH_DEAD))
        c_process_typedef(ctx, node);
    else if (strcmp(kind, "namespace_alias_definition") == 0)
        c_process_namespace_alias(ctx, node);
    else if (strcmp(kind, "for_range_loop") == 0)
        c_process_range_loop(ctx, node);
    else if (strcmp(kind, "parameter_declaration") == 0)
        c_process_parameter(ctx, node);
}

// ============================================================================
// Emit helpers
// ============================================================================

static bool c_qn_has_exact_scope(const char *qualified_name, const char *scope) {
    if (!qualified_name || !scope || !scope[0])
        return false;
    const char *dot = strrchr(qualified_name, '.');
    size_t qn_scope_len = dot ? (size_t)(dot - qualified_name) : 0;
    return qn_scope_len == strlen(scope) && strncmp(qualified_name, scope, qn_scope_len) == 0;
}

static int c_operator_param_count(const CBMRegisteredFunc *candidate) {
    if (!candidate || !candidate->signature || candidate->signature->kind != CBM_TYPE_FUNC) {
        return -1;
    }
    int count = 0;
    const CBMType *const *params = candidate->signature->data.func.param_types;
    while (params && params[count]) {
        count++;
    }
    return count;
}

static bool c_operator_signature_matches(CLSPContext *ctx, const CBMRegisteredFunc *candidate,
                                         const CBMType *const *actuals, int actual_count) {
    if (!candidate || candidate->receiver_type || !candidate->signature ||
        candidate->signature->kind != CBM_TYPE_FUNC || actual_count < 0 ||
        c_operator_param_count(candidate) != actual_count) {
        return false;
    }
    const CBMType *const *params = candidate->signature->data.func.param_types;
    for (int i = 0; i < actual_count; i++) {
        const CBMType *expected = c_simplify_type(ctx, params[i], false);
        const CBMType *actual = c_simplify_type(ctx, actuals[i], false);
        const char *expected_qn = type_to_qn(expected);
        const char *actual_qn = type_to_qn(actual);
        if (!expected_qn || !actual_qn || strcmp(expected_qn, actual_qn) != 0) {
            return false;
        }
    }
    return true;
}

/* Resolve a non-member C++ operator only when both operand types exactly match
 * a unique free overload in the current/associated namespace. Ambiguous,
 * templated, or otherwise unprovable cases deliberately stay unresolved. */
static const CBMRegisteredFunc *c_lookup_free_operator(CLSPContext *ctx, const char *operator_name,
                                                       const CBMType *left_type,
                                                       const CBMType *right_type) {
    if (!ctx || !ctx->registry || !operator_name || !left_type || !right_type)
        return NULL;

    const char *left_qn = type_to_qn(c_simplify_type(ctx, left_type, false));
    const char *right_qn = type_to_qn(c_simplify_type(ctx, right_type, false));
    const char *left_ns = extract_namespace_from_qn(ctx->arena, left_qn);
    const char *right_ns = extract_namespace_from_qn(ctx->arena, right_qn);
    const CBMRegisteredFunc *match = NULL;
    CBMFreeFuncIter it;
    cbm_registry_free_funcs_by_short_name_chain(ctx->registry, operator_name, &it);
    for (int index = cbm_free_func_iter_next(&it); index >= 0;
         index = cbm_free_func_iter_next(&it)) {
        if (index >= it.reg->func_count)
            continue;
        const CBMRegisteredFunc *candidate = &it.reg->funcs[index];
        if (candidate->receiver_type || !candidate->short_name ||
            strcmp(candidate->short_name, operator_name) != 0 || !candidate->qualified_name) {
            continue;
        }
        bool associated = c_qn_has_exact_scope(candidate->qualified_name, ctx->current_namespace) ||
                          c_qn_has_exact_scope(candidate->qualified_name, ctx->module_qn) ||
                          c_qn_has_exact_scope(candidate->qualified_name, left_ns) ||
                          c_qn_has_exact_scope(candidate->qualified_name, right_ns);
        const CBMType *actuals[2] = {left_type, right_type};
        bool signature_matches = c_operator_signature_matches(ctx, candidate, actuals, 2);
        if (ctx->debug) {
            const CBMType *const *params =
                candidate->signature && candidate->signature->kind == CBM_TYPE_FUNC
                    ? candidate->signature->data.func.param_types
                    : NULL;
            int param_count = 0;
            while (params && params[param_count]) {
                param_count++;
            }
            const char *p0 =
                param_count > 0 ? type_to_qn(c_simplify_type(ctx, params[0], false)) : NULL;
            const char *p1 =
                param_count > 1 ? type_to_qn(c_simplify_type(ctx, params[1], false)) : NULL;
            fprintf(stderr,
                    "  [clsp] free operator candidate=%s lhs=%s rhs=%s associated=%d "
                    "signature=%d p0=%s p1=%s extra=%d\n",
                    candidate->qualified_name, left_qn ? left_qn : "?", right_qn ? right_qn : "?",
                    associated, signature_matches, p0 ? p0 : "?", p1 ? p1 : "?", param_count > 2);
        }
        if (!associated || !signature_matches) {
            continue;
        }
        if (match && strcmp(match->qualified_name, candidate->qualified_name) != 0) {
            return NULL;
        }
        match = candidate;
    }
    return match;
}

/* Unary ADL is intentionally narrower than ordinary free-function lookup: the
 * operand type must exactly match a single one-parameter overload in the
 * current or associated namespace. Unknown/ambiguous cases stay unresolved. */
static const CBMRegisteredFunc *c_lookup_free_unary_operator(CLSPContext *ctx,
                                                             const char *operator_name,
                                                             const CBMType *operand_type) {
    if (!ctx || !ctx->registry || !operator_name || !operand_type) {
        return NULL;
    }
    const char *operand_qn = type_to_qn(c_simplify_type(ctx, operand_type, false));
    const char *operand_ns = extract_namespace_from_qn(ctx->arena, operand_qn);
    const CBMRegisteredFunc *match = NULL;
    const CBMType *actuals[1] = {operand_type};
    CBMFreeFuncIter it;
    cbm_registry_free_funcs_by_short_name_chain(ctx->registry, operator_name, &it);
    for (int index = cbm_free_func_iter_next(&it); index >= 0;
         index = cbm_free_func_iter_next(&it)) {
        if (index >= it.reg->func_count) {
            continue;
        }
        const CBMRegisteredFunc *candidate = &it.reg->funcs[index];
        if (candidate->receiver_type || !candidate->short_name ||
            strcmp(candidate->short_name, operator_name) != 0 || !candidate->qualified_name) {
            continue;
        }
        bool associated = c_qn_has_exact_scope(candidate->qualified_name, ctx->current_namespace) ||
                          c_qn_has_exact_scope(candidate->qualified_name, ctx->module_qn) ||
                          c_qn_has_exact_scope(candidate->qualified_name, operand_ns);
        if (!associated || !c_operator_signature_matches(ctx, candidate, actuals, 1)) {
            continue;
        }
        if (match && strcmp(match->qualified_name, candidate->qualified_name) != 0) {
            return NULL;
        }
        match = candidate;
    }
    return match;
}

/* Operator syntax has a fixed explicit arity. Refuse the registry API's
 * permissive "any overload" fallback when no exact-arity method exists. */
static const CBMRegisteredFunc *c_lookup_member_operator_by_arity(CLSPContext *ctx,
                                                                  const char *type_qn,
                                                                  const char *operator_name,
                                                                  int explicit_arg_count) {
    if (!ctx || !ctx->registry || !type_qn || !operator_name) {
        return NULL;
    }
    const CBMRegisteredFunc *candidate = cbm_registry_lookup_method_by_args(
        ctx->registry, type_qn, operator_name, explicit_arg_count);
    if (candidate && c_operator_param_count(candidate) == explicit_arg_count) {
        return candidate;
    }
    if (ctx->module_qn) {
        const char *prefixed = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, type_qn);
        candidate = cbm_registry_lookup_method_by_args(ctx->registry, prefixed, operator_name,
                                                       explicit_arg_count);
        if (candidate && c_operator_param_count(candidate) == explicit_arg_count) {
            return candidate;
        }
    }
    candidate = c_lookup_member(ctx, type_qn, operator_name);
    return candidate && c_operator_param_count(candidate) == explicit_arg_count ? candidate : NULL;
}

static bool c_is_compound_assignment_operator(const char *operator_token) {
    return operator_token &&
           (strcmp(operator_token, "+=") == 0 || strcmp(operator_token, "-=") == 0 ||
            strcmp(operator_token, "*=") == 0 || strcmp(operator_token, "/=") == 0 ||
            strcmp(operator_token, "%=") == 0 || strcmp(operator_token, "<<=") == 0 ||
            strcmp(operator_token, ">>=") == 0 || strcmp(operator_token, "&=") == 0 ||
            strcmp(operator_token, "|=") == 0 || strcmp(operator_token, "^=") == 0);
}

/* The additive owner APIs publish rows that outlive their input owner,
 * definition and registry arenas. A registry entry may borrow a caller's QN,
 * so copy the published strings at the common emission boundary. NULL-owner
 * legacy calls retain their existing allocation and borrowing behavior. */
static void c_publish_resolved_call(CLSPContext *ctx, CBMResolvedCall call) {
    if (ctx->test_definition_owners) {
        const char **strings[] = {&call.caller_qn, &call.callee_qn, &call.strategy, &call.reason};
        for (size_t i = 0; i < sizeof(strings) / sizeof(strings[0]); i++) {
            if (!*strings[i])
                continue;
            *strings[i] = cbm_arena_strdup(ctx->arena, *strings[i]);
            if (!*strings[i]) {
                ctx->test_owner_error = true;
                return; /* No row containing a borrowed or failed string escapes. */
            }
        }
    }
    cbm_resolvedcall_push(ctx->resolved_calls, ctx->arena, call);
}

static void c_emit_resolved_call_orig_at(CLSPContext *ctx, const char *callee_qn, const char *orig,
                                         const char *strategy, float confidence, TSNode site) {
    if (!ctx->resolved_calls || !callee_qn || !ctx->enclosing_func_qn)
        return;
    CBMResolvedCall rc = {0};
    rc.caller_qn = ctx->enclosing_func_qn;
    rc.callee_qn = callee_qn;
    rc.strategy = strategy;
    rc.confidence = confidence;
    // For a data-flow resolution (e.g. a function pointer `fp` resolved to its
    // target), `reason` carries the ORIGINAL textual callee name the LSP
    // resolved FROM, so the pipeline join can match the call site on that name
    // even though it differs from the resolved callee_qn's short name. `reason`
    // is otherwise NULL for resolved calls and is never read for them by the
    // pipeline consumers, so this overload is side-effect-free.
    rc.reason = orig;
    rc.source_origin = ctx->source_origin;
    if (!ts_node_is_null(site)) {
        rc.site_start_byte = ts_node_start_byte(site);
        rc.site_end_byte = ts_node_end_byte(site);
    }
    c_publish_resolved_call(ctx, rc);
}

static void c_emit_resolved_call_orig(CLSPContext *ctx, const char *callee_qn, const char *orig,
                                      const char *strategy, float confidence) {
    c_emit_resolved_call_orig_at(ctx, callee_qn, orig, strategy, confidence, (TSNode){0});
}

static void c_emit_resolved_call(CLSPContext *ctx, const char *callee_qn, const char *strategy,
                                 float confidence) {
    c_emit_resolved_call_orig(ctx, callee_qn, NULL, strategy, confidence);
}

static void c_emit_resolved_call_at(CLSPContext *ctx, const char *callee_qn, const char *strategy,
                                    float confidence, TSNode site) {
    c_emit_resolved_call_orig_at(ctx, callee_qn, NULL, strategy, confidence, site);
}

static void c_emit_resolved_reference_at(CLSPContext *ctx, const char *callee_qn,
                                         const char *source_name, TSNode site) {
    if (!ctx->resolved_calls || !callee_qn || !ctx->enclosing_func_qn || ts_node_is_null(site)) {
        return;
    }
    const char *target_leaf = strrchr(callee_qn, '.');
    target_leaf = target_leaf ? target_leaf + 1 : callee_qn;
    CBMResolvedCall resolved = {0};
    resolved.caller_qn = ctx->enclosing_func_qn;
    resolved.callee_qn = callee_qn;
    resolved.strategy = source_name && strcmp(source_name, target_leaf) != 0 ? "lsp_callable_alias"
                                                                             : "lsp_callable_value";
    resolved.confidence = 0.95f;
    resolved.reason = source_name;
    resolved.kind = CBM_RESOLVED_CALL_REFERENCE;
    resolved.site_start_byte = ts_node_start_byte(site);
    resolved.site_end_byte = ts_node_end_byte(site);
    resolved.source_origin = ctx->source_origin;
    c_publish_resolved_call(ctx, resolved);
}

// FNV-1a over (caller, type, field) with 0xff separators; 0 is remapped to 1
// because it is the set's empty-slot sentinel.
static uint64_t c_field_ref_hash(const char *caller_qn, const char *type_qn,
                                 const char *field_name) {
    const char *parts[] = {caller_qn, type_qn, field_name};
    uint64_t h = 1469598103934665603ULL;
    for (int part = 0; part < 3; part++) {
        for (const unsigned char *p = (const unsigned char *)parts[part]; *p; p++) {
            h ^= (uint64_t)*p;
            h *= 1099511628211ULL;
        }
        h ^= (uint64_t)0xffu;
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

/* `a.b` / `a->b`: only the type of `a` says WHICH struct's `b` is meant. The
 * usage and read/write resolvers see the member name alone, and a bare-name
 * lookup of `b` returns whichever Field happens to be called `b`. Publish the
 * owner here so they bind the member through its object's type.
 *
 * One row per (enclosing function, object type, field): the pipeline edge is
 * function -> Field, so repeating the row for every occurrence would add a
 * record per member access in the corpus and no edge. An object whose type is
 * unknown, or whose type declares no such field, publishes nothing. */
static void c_publish_field_owner(CLSPContext *ctx, const char *type_qn, const char *field_name);

static void c_emit_field_reference(CLSPContext *ctx, TSNode node) {
    if (!ctx->resolved_calls || !ctx->enclosing_func_qn)
        return;
    TSNode arg_node = ts_node_child_by_field_name(node, "argument", 8);
    TSNode field_node = ts_node_child_by_field_name(node, "field", 5);
    if (ts_node_is_null(arg_node) || ts_node_is_null(field_node) ||
        strcmp(ts_node_type(field_node), "field_identifier") != 0)
        return;
    char *field_name = c_node_text(ctx, field_node);
    if (!field_name || !field_name[0])
        return;

    const CBMType *obj_type = c_eval_expr_type(ctx, arg_node);
    if (cbm_type_is_unknown(obj_type))
        return;
    bool is_arrow = false;
    uint32_t nc = ts_node_child_count(node);
    for (uint32_t i = 0; i < nc && !is_arrow; i++) {
        TSNode child = ts_node_child(node, i);
        is_arrow = !ts_node_is_named(child) && strcmp(ts_node_type(child), "->") == 0;
    }
    c_publish_field_owner(ctx, type_to_qn(c_simplify_type(ctx, obj_type, is_arrow)), field_name);
}

/* Publish the owner of member `field_name` of the type `type_qn` for the
 * enclosing function (the module, at file scope). */
static void c_publish_field_owner(CLSPContext *ctx, const char *type_qn, const char *field_name) {
    if (!ctx->resolved_calls || !ctx->enclosing_func_qn || !type_qn || !field_name ||
        !field_name[0])
        return;

    /* Decided once per (function, type, field), hit or miss: the owner lookup
     * below formats a module-qualified name on its way. */
    if (!c_u64_set_insert(&ctx->field_ref_seen, &ctx->field_ref_seen_cap,
                          &ctx->field_ref_seen_count,
                          c_field_ref_hash(ctx->enclosing_func_qn, type_qn, field_name)))
        return;

    const CBMRegisteredType *owner = c_lookup_field_owner(ctx, type_qn, field_name, 0);
    if (!owner && ctx->cpp_mode) {
        /* C++: an object of a KNOWN type that declares no such field
         * (`text.size()` on a std::string) is evidence that no project Field
         * is meant. Publish the type anyway: the row names no node, so the
         * resolvers bind nothing instead of falling back to the member name.
         * C keeps the fallback, since a C aggregate's nested anonymous members
         * are not all registered on it. */
        owner = c_resolve_field_owner_type(ctx, type_qn);
    }
    if (!owner || !owner->qualified_name)
        return;

    CBMResolvedCall resolved = {0};
    resolved.caller_qn = ctx->enclosing_func_qn;
    resolved.callee_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", owner->qualified_name, field_name);
    resolved.strategy = "lsp_field_access";
    resolved.confidence = 0.95f;
    resolved.kind = CBM_RESOLVED_FIELD_REFERENCE;
    resolved.source_origin = ctx->source_origin;
    if (resolved.callee_qn)
        c_publish_resolved_call(ctx, resolved);
}

/* ── Designated initializers ─────────────────────────────────────────
 * `.open = my_open` names a member with no object expression: the type being
 * initialized says whose member it is. That type is known where the list
 * starts (a declarator, a compound literal, an enclosing list) and is handed
 * down the walk; nothing here looks upward, so a table of ten thousand entries
 * costs ten thousand steps. */

/* Hand `type` to the walk of `list`, when `list` is an initializer list. */
static void c_hint_initializer_list(CLSPContext *ctx, TSNode list, const CBMType *type) {
    if (ts_node_is_null(list) || !type || cbm_type_is_unknown(type) ||
        strcmp(ts_node_type(list), "initializer_list") != 0)
        return;
    ctx->init_list_type = type;
    ctx->init_list_id = list.id;
}

/* `Type name[N] = {...}` / `Type *name = ...`: the declared type of one
 * init_declarator, its declarator's pointer and array levels applied to the
 * declaration's base type. */
static void c_hint_declared_initializer(CLSPContext *ctx, TSNode init_declarator) {
    TSNode value = ts_node_child_by_field_name(init_declarator, "value", 5);
    if (ts_node_is_null(value) || strcmp(ts_node_type(value), "initializer_list") != 0)
        return;
    TSNode declaration = ts_node_parent(init_declarator);
    if (ts_node_is_null(declaration) || strcmp(ts_node_type(declaration), "declaration") != 0)
        return;
    const CBMType *type = c_parse_declaration_type(ctx, declaration);
    TSNode decl = ts_node_child_by_field_name(init_declarator, "declarator", 10);
    for (int depth = 0; depth < 8 && !ts_node_is_null(decl); depth++) {
        const char *dk = ts_node_type(decl);
        if (strcmp(dk, "identifier") == 0) {
            c_hint_initializer_list(ctx, value, type);
            return;
        }
        if (strcmp(dk, "pointer_declarator") == 0)
            type = cbm_type_pointer(ctx->arena, type);
        else if (strcmp(dk, "array_declarator") == 0)
            type = cbm_type_slice(ctx->arena, type);
        else
            return; /* a parenthesized or function declarator: not followed */
        decl = ts_node_child_by_field_name(decl, "declarator", 10);
    }
}

/* One `.name` step of a designator on a value of type `type`: publish the
 * member's owner and return the member's type (NULL when unknown). */
static const CBMType *c_designate_member(CLSPContext *ctx, const CBMType *type, TSNode name_node) {
    if (!type || ts_node_is_null(name_node))
        return NULL;
    const char *type_qn = type_to_qn(c_simplify_type(ctx, type, false));
    char *name = c_node_text(ctx, name_node);
    if (!type_qn || !name || !name[0])
        return NULL;
    c_publish_field_owner(ctx, type_qn, name);
    return c_lookup_field_type(ctx, type_qn, name, 0);
}

/* The type of one element of an array being initialized, NULL otherwise. */
static const CBMType *c_initialized_element_type(CLSPContext *ctx, const CBMType *type) {
    if (!type)
        return NULL;
    const CBMType *base = c_simplify_type(ctx, type, false);
    return base && base->kind == CBM_TYPE_SLICE ? base->data.slice.elem : NULL;
}

static void c_walk_initializer_pair(CLSPContext *ctx, TSNode pair, const CBMType *list_type) {
    TSNode value = ts_node_child_by_field_name(pair, "value", 5);
    const CBMType *type = list_type;
    uint32_t nc = ts_node_named_child_count(pair);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode part = ts_node_named_child(pair, i);
        if (!ts_node_is_null(value) && part.id == value.id)
            continue;
        const char *pk = ts_node_type(part);
        if (strcmp(pk, "field_designator") == 0) {
            type = c_designate_member(ctx, type, ts_node_named_child(part, 0));
        } else if (strcmp(pk, "field_identifier") == 0) {
            type = c_designate_member(ctx, type, part); /* GNU `name: value` */
        } else if (strcmp(pk, "subscript_designator") == 0 ||
                   strcmp(pk, "subscript_range_designator") == 0) {
            type = c_initialized_element_type(ctx, type);
            c_resolve_calls_in_node(ctx, part); /* the index is an expression */
        }
    }
    if (!ts_node_is_null(value)) {
        c_hint_initializer_list(ctx, value, type);
        c_resolve_calls_in_node(ctx, value);
    }
}

static void c_walk_initializer_list(CLSPContext *ctx, TSNode list) {
    const CBMType *list_type = ctx->init_list_id == list.id ? ctx->init_list_type : NULL;
    ctx->init_list_type = NULL;
    ctx->init_list_id = NULL;

    const CBMType *elem_type = c_initialized_element_type(ctx, list_type);
    /* A positional nested list initializes the member at its position, as
     * long as no designator has moved the position. */
    const CBMRegisteredType *record = NULL;
    if (list_type && !elem_type) {
        const char *record_qn = type_to_qn(c_simplify_type(ctx, list_type, false));
        record = record_qn ? c_resolve_field_owner_type(ctx, record_qn) : NULL;
        for (int hop = 0; record && record->alias_of && hop < 5; hop++)
            record = c_resolve_field_owner_type(ctx, record->alias_of);
    }
    int position = 0;
    uint32_t nc = ts_node_named_child_count(list);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode child = ts_node_named_child(list, i);
        const char *ck = ts_node_type(child);
        if (strcmp(ck, "comment") == 0)
            continue;
        if (strcmp(ck, "initializer_pair") == 0) {
            record = NULL;
            c_walk_initializer_pair(ctx, child, list_type);
            continue;
        }
        if (strcmp(ck, "initializer_list") == 0) {
            c_hint_initializer_list(ctx, child,
                                    elem_type ? elem_type
                                              : c_struct_field_type_at(record, position));
        }
        position++;
        c_resolve_calls_in_node(ctx, child);
    }
}

/* A direct identifier argument denotes a precise callable value only when its
 * nearest lexical binding is a tracked function pointer target, or when no
 * lexical value shadows one exact registered function. Conditional/composite
 * expressions are intentionally not walked here and remain ordinary USAGE. */
static void c_resolve_callable_argument_references(CLSPContext *ctx, TSNode call) {
    TSNode arguments = ts_node_child_by_field_name(call, "arguments", 9);
    if (ts_node_is_null(arguments)) {
        return;
    }
    uint32_t count = ts_node_named_child_count(arguments);
    for (uint32_t i = 0; i < count; i++) {
        TSNode argument = ts_node_named_child(arguments, i);
        if (strcmp(ts_node_type(argument), "identifier") != 0) {
            continue;
        }
        char *name = c_node_text(ctx, argument);
        if (!name || !name[0]) {
            continue;
        }
        const char *target = c_lookup_fp_target(ctx, name);
        if (!target && c_value_shadows_function(ctx, name)) {
            continue;
        }
        if (!target) {
            target = c_resolve_name_to_func_qn(ctx, name);
        }
        if (target) {
            c_emit_resolved_reference_at(ctx, target, name, argument);
        }
    }
}

static void c_emit_unresolved_call(CLSPContext *ctx, const char *expr_text, const char *reason,
                                   TSNode site) {
    c_emit_resolved_call_orig_at(ctx, expr_text ? expr_text : "?", reason, "lsp_unresolved", 0.0f,
                                 site);
}

// ============================================================================
// resolve_calls_in_node: walk AST and resolve calls
// ============================================================================

static void c_resolve_calls_in_node_inner(CLSPContext *ctx, TSNode node);

#define C_LSP_MAX_WALK_DEPTH 512

/* Depth-guarded entry: the AST walk recurses per nesting level and crashed
 * with a stack overflow on deeply nested real-world C++ (bitcoin, SIGSEGV in
 * cbm_type_substitute under hundreds of recursive c_resolve_calls_in_node
 * frames via c_adl_resolve). Past the cap the subtree is skipped — its calls
 * stay unresolved, which is graceful degradation, not a crash. */
static void c_resolve_calls_in_node(CLSPContext *ctx, TSNode node) {
    if (ctx->eval_failure)
        return;
    if (ctx->walk_depth >= C_LSP_MAX_WALK_DEPTH)
        return;
    ctx->walk_depth++;
    c_resolve_calls_in_node_inner(ctx, node);
    ctx->walk_depth--;
}

static bool c_field_access_is_arrow(CLSPContext *ctx, TSNode node) {
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(node, i);
        if (ts_node_is_named(child))
            continue;
        const char *text = c_node_text(ctx, child);
        if (text && strcmp(text, "->") == 0)
            return true;
    }
    return false;
}

static const CBMRegisteredFunc *c_lookup_call_method(CLSPContext *ctx, TSNode node,
                                                     const char *type_qn, const char *field) {
    int arg_count = 0;
    const CBMType **arg_types = c_extract_call_arg_types(ctx, node, &arg_count);
    if (ctx->debug)
        fprintf(stderr, "  [clsp] member call: type_qn=%s field=%s args=%d\n", type_qn, field,
                arg_count);
    const CBMRegisteredFunc *method =
        cbm_registry_lookup_method_by_types(ctx->registry, type_qn, field, arg_types, arg_count);
    if (!method)
        method = c_lookup_member(ctx, type_qn, field);
    if (ctx->debug)
        fprintf(stderr, "  [clsp] member call result: %s\n",
                method ? method->qualified_name : "NULL");
    return method;
}

static const char *c_select_member_dispatch(CLSPContext *ctx, const CBMRegisteredFunc **method,
                                            const char *type_qn, const char *field) {
    const char *receiver = (*method)->receiver_type;
    const char *self_qn = c_same_origin_class(ctx, receiver, type_qn) ? receiver : type_qn;
    if (receiver && strcmp(receiver, self_qn) != 0) {
        const CBMRegisteredFunc *override =
            cbm_registry_lookup_method(ctx->registry, self_qn, field);
        if (!override)
            return "lsp_base_dispatch";
        *method = override;
        return "lsp_virtual_dispatch";
    }
    if (c_base_declares_member(ctx, self_qn, field))
        return "lsp_virtual_dispatch";
    return "lsp_type_dispatch";
}

static void c_resolve_member_call(CLSPContext *ctx, TSNode node, TSNode func_node) {
    TSNode arg_node = ts_node_child_by_field_name(func_node, "argument", 8);
    TSNode field_node = ts_node_child_by_field_name(func_node, "field", 5);
    if (ts_node_is_null(arg_node) || ts_node_is_null(field_node))
        return;
    const char *field_name = c_node_text(ctx, c_member_name_node(field_node));
    if (!field_name)
        return;

    const CBMType *obj_type = c_eval_expr_type(ctx, arg_node);
    bool is_arrow = c_field_access_is_arrow(ctx, func_node);
    const CBMType *base = c_simplify_type(ctx, obj_type, is_arrow);
    const char *type_qn = type_to_qn(base);
    const CBMRegisteredFunc *method =
        type_qn ? c_lookup_call_method(ctx, node, type_qn, field_name) : NULL;
    if (method) {
        const char *strategy = c_select_member_dispatch(ctx, &method, type_qn, field_name);
        if (is_arrow && obj_type->kind == CBM_TYPE_TEMPLATE &&
            is_smart_ptr(obj_type->data.template_type.template_name))
            strategy = "lsp_smart_ptr_dispatch";
        c_emit_resolved_call_at(ctx, method->qualified_name, strategy, 0.95f, node);
        return;
    }

    if (base && base->kind == CBM_TYPE_TYPE_PARAM && ctx->enclosing_func_qn && ctx->in_template) {
        int arg_count = 0;
        c_extract_call_arg_types(ctx, node, &arg_count);
        c_add_pending_template_call(ctx, ctx->enclosing_func_qn, base->data.type_param.name,
                                    field_name, arg_count);
    }
    if (cbm_type_is_unknown(obj_type)) {
        const char *arg_text = c_node_text(ctx, arg_node);
        const char *name =
            cbm_arena_sprintf(ctx->arena, "%s.%s", arg_text ? arg_text : "?", field_name);
        c_emit_unresolved_call(ctx, name, "unknown_receiver_type", node);
    } else if (type_qn) {
        const char *name = cbm_arena_sprintf(ctx->arena, "%s.%s", type_qn, field_name);
        c_emit_unresolved_call(ctx, name, "method_not_found", node);
    }
}

static const char *c_scoped_call_qn(CLSPContext *ctx, const char *text) {
    const char *qn = c_build_qn(ctx, text);
    const char *angle = strchr(qn, '<');
    if (!angle)
        return qn;
    const char *dot_after = strchr(angle, '.');
    if (!dot_after)
        return cbm_arena_strndup(ctx->arena, qn, (size_t)(angle - qn));

    // Preserve the suffix for a templated scope such as Registry<int>.init.
    const char *close = strchr(angle, '>');
    if (!close || close >= dot_after)
        return qn;
    size_t prefix_len = (size_t)(angle - qn);
    size_t suffix_len = strlen(dot_after);
    char *stripped = cbm_arena_alloc(ctx->arena, prefix_len + suffix_len + 1);
    memcpy(stripped, qn, prefix_len);
    memcpy(stripped + prefix_len, dot_after, suffix_len + 1);
    return stripped;
}

static const CBMRegisteredFunc *c_lookup_scoped_call_method(CLSPContext *ctx, const char *class_qn,
                                                            const char *name,
                                                            const CBMType **arg_types,
                                                            int arg_count) {
    const CBMRegisteredFunc *method =
        cbm_registry_lookup_method_by_types(ctx->registry, class_qn, name, arg_types, arg_count);
    if (!method && ctx->module_qn) {
        const char *module_class = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, class_qn);
        method = cbm_registry_lookup_method_by_types(ctx->registry, module_class, name, arg_types,
                                                     arg_count);
    }
    return method;
}

static const CBMRegisteredFunc *c_lookup_imported_scoped_call_method(CLSPContext *ctx,
                                                                     const char *class_qn,
                                                                     const char *name,
                                                                     const CBMType **arg_types,
                                                                     int arg_count) {
    const char *scope = c_resolve_scope_class_qn(ctx, class_qn);
    if (!scope)
        return NULL;
    const CBMRegisteredFunc *method =
        cbm_registry_lookup_method_by_types(ctx->registry, scope, name, arg_types, arg_count);
    return method ? method : c_lookup_scope_member(ctx, scope, name);
}

static void c_resolve_scoped_call(CLSPContext *ctx, TSNode node, TSNode func_node) {
    const char *text = c_node_text(ctx, func_node);
    if (!text)
        return;
    const char *qn = c_scoped_call_qn(ctx, text);
    int arg_count = 0;
    const CBMType **arg_types = c_extract_call_arg_types(ctx, node, &arg_count);

    // Module-prefixed first (shadows stdlib stubs), then bare QN.
    const CBMRegisteredFunc *f = NULL;
    if (ctx->module_qn) {
        f = cbm_registry_lookup_func(ctx->registry,
                                     cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, qn));
    }
    if (!f)
        f = cbm_registry_lookup_func(ctx->registry, qn);
    if (f) {
        c_emit_resolved_call_at(ctx, f->qualified_name, "lsp_scoped", 0.95f, node);
        return;
    }

    const char *dot = strrchr(qn, '.');
    if (dot) {
        const char *name = dot + 1;
        const char *class_qn = cbm_arena_strndup(ctx->arena, qn, (size_t)(dot - qn));
        f = c_lookup_scoped_call_method(ctx, class_qn, name, arg_types, arg_count);
        if (f) {
            c_emit_resolved_call_at(ctx, f->qualified_name, "lsp_scoped", 0.95f, node);
            return;
        }
        // Definition extraction may have omitted the namespace.
        if (ctx->module_qn) {
            f = cbm_registry_lookup_func(ctx->registry, name);
            if (!f) {
                const char *local = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name);
                f = cbm_registry_lookup_func(ctx->registry, local);
            }
            if (f) {
                c_emit_resolved_call_at(ctx, f->qualified_name, "lsp_scoped", 0.90f, node);
                return;
            }
        }
        f = c_lookup_imported_scoped_call_method(ctx, class_qn, name, arg_types, arg_count);
        if (f) {
            c_emit_resolved_call_at(ctx, f->qualified_name, "lsp_scoped", 0.95f, node);
            return;
        }
    }
    c_emit_unresolved_call(ctx, qn, "scoped_not_in_registry", node);
}

static void c_resolve_pending_at_call(CLSPContext *ctx, TSNode node,
                                      const CBMRegisteredFunc *func) {
    if (!func || !func->type_param_names)
        return;
    int arg_count = 0;
    const CBMType **arg_types = c_extract_call_arg_types(ctx, node, &arg_count);
    if (arg_types)
        c_resolve_pending_template_calls(ctx, func, arg_types, arg_count);
}

static const CBMRegisteredFunc *c_lookup_scoped_template_call(CLSPContext *ctx, const char *name) {
    const char *qn = c_build_qn(ctx, name);
    const CBMRegisteredFunc *f = cbm_registry_lookup_func(ctx->registry, qn);
    if (!f && ctx->module_qn) {
        const char *module_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, qn);
        f = cbm_registry_lookup_func(ctx->registry, module_qn);
    }
    if (f)
        return f;
    const char *dot = strrchr(qn, '.');
    if (!dot)
        return NULL;
    const char *class_qn = cbm_arena_strndup(ctx->arena, qn, (size_t)(dot - qn));
    f = cbm_registry_lookup_method(ctx->registry, class_qn, dot + 1);
    if (!f && ctx->module_qn) {
        const char *module_class = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, class_qn);
        f = cbm_registry_lookup_method(ctx->registry, module_class, dot + 1);
    }
    return f;
}

static void c_resolve_template_call(CLSPContext *ctx, TSNode node, TSNode func_node) {
    TSNode name_node = ts_node_child_by_field_name(func_node, "name", 4);
    if (ts_node_is_null(name_node))
        return;
    const char *name = c_node_text(ctx, name_node);
    if (!name)
        return;

    const char *kind = ts_node_type(name_node);
    const CBMRegisteredFunc *f = NULL;
    if (strcmp(kind, "qualified_identifier") == 0 || strcmp(kind, "scoped_identifier") == 0) {
        f = c_lookup_scoped_template_call(ctx, name);
    } else {
        const char *qn = c_resolve_name(ctx, name);
        if (qn)
            f = cbm_registry_lookup_func(ctx->registry, qn);
    }
    if (!f) {
        c_emit_unresolved_call(ctx, c_build_qn(ctx, name), "template_not_in_registry", node);
        return;
    }
    c_emit_resolved_call_at(ctx, f->qualified_name, "lsp_template", 0.95f, node);
    if (ctx->pending_tc_count > 0)
        c_resolve_pending_at_call(ctx, node, f);
}

static const char *c_unique_external_definition(CLSPContext *ctx, const char *name) {
    CBMFreeFuncIter candidates;
    cbm_registry_free_funcs_by_short_name_chain(ctx->registry, name, &candidates);
    const char *qn = NULL;
    int index;
    while ((index = cbm_free_func_iter_next(&candidates)) >= 0) {
        const CBMRegisteredFunc *def = &candidates.reg->funcs[index];
        if (!(def->flags & CBM_FUNC_FLAG_C_EXTERNAL) || !def->short_name ||
            strcmp(def->short_name, name) != 0) {
            continue;
        }
        if (qn && strcmp(qn, def->qualified_name) != 0) {
            return NULL;
        }
        qn = def->qualified_name;
    }
    return qn;
}

static const char *cpp_site_signature(const CBMFileResult *file, const CBMCCallee *site) {
    if (!file || !site || !site->cpp_signature_offset ||
        site->cpp_signature_offset >= file->cpp_signatures_size)
        return NULL;
    return file->cpp_signatures + site->cpp_signature_offset;
}

static const char *cpp_external_definition(CLSPContext *ctx, const CBMCCallee *site) {
    const char *signature = cpp_site_signature(ctx->test_definition_owners, site);
    if (!signature || !site->name)
        return NULL;
    CBMFreeFuncIter candidates;
    cbm_registry_free_funcs_by_short_name_chain(ctx->registry, site->name, &candidates);
    const CBMRegisteredFunc *winner = NULL;
    int index;
    while ((index = cbm_free_func_iter_next(&candidates)) >= 0) {
        const CBMRegisteredFunc *def = &candidates.reg->funcs[index];
        if (!(def->flags & CBM_FUNC_FLAG_CPP_EXTERNAL))
            continue;
        if (winner || !def->cpp_external_signature ||
            strcmp(def->cpp_external_signature, signature) != 0)
            return NULL;
        winner = def;
    }
    return winner ? winner->qualified_name : NULL;
}

static const char *cpp_included_function(CLSPContext *ctx, const char *name) {
    const char *qn = NULL;
    for (int i = 0; i < ctx->include_count; i++) {
        const CBMRegisteredFunc *f =
            cbm_registry_lookup_symbol(ctx->registry, ctx->include_ns_qns[i], name);
        if (!f || (f->flags & CBM_FUNC_FLAG_C_PROTOTYPE))
            continue;
        if (qn && strcmp(qn, f->qualified_name) != 0)
            return NULL;
        qn = f->qualified_name;
    }
    return qn;
}

static const char *c_resolve_wrapped_function(CLSPContext *ctx, const char *name, const char *qn) {
    const CBMRegisteredFunc *f = qn ? cbm_registry_lookup_func(ctx->registry, qn) : NULL;
    /* A local placeholder supplies type information even without a local body. */
    if (f && (f->flags & CBM_FUNC_FLAG_C_PROTOTYPE)) {
        qn = NULL;
    }
    if (ctx->cpp_mode)
        return qn;
    const CBMType *binding = cbm_scope_lookup(ctx->current_scope, name);
    if (binding == &c_static_prototype) {
        return qn && c_qn_in_module(qn, ctx->module_qn) ? qn : NULL;
    }
    if (!qn && binding == &c_prototype) {
        return c_unique_external_definition(ctx, name);
    }
    return qn;
}

static void c_resolve_named_call(CLSPContext *ctx, TSNode node, const char *name, bool wrapped) {
    const char *qn = c_resolve_name(ctx, name);
    if (wrapped)
        qn = c_resolve_wrapped_function(ctx, name, qn);
    if (!qn) {
        // Parentheses suppress argument-dependent lookup in C++.
        const char *adl_qn = wrapped ? NULL : c_adl_resolve(ctx, name, node);
        if (adl_qn) {
            c_emit_resolved_call_at(ctx, adl_qn, "lsp_adl", 0.90f, node);
        } else if (wrapped && ctx->source_origin == CBM_SOURCE_ORIGIN_PREPROCESSED &&
                   cbm_scope_lookup(ctx->current_scope, name) == &c_prototype) {
            c_emit_unresolved_call(ctx, name, "c_expanded_prototype", node);
        } else {
            c_emit_unresolved_call(ctx, name, "function_not_in_registry", node);
        }
        return;
    }
    const char *strategy = "lsp_direct";
    if (ctx->enclosing_class_qn) {
        const CBMRegisteredFunc *method =
            cbm_registry_lookup_method(ctx->registry, ctx->enclosing_class_qn, name);
        if (method && strcmp(qn, method->qualified_name) == 0)
            strategy = "lsp_implicit_this";
    }
    c_emit_resolved_call_at(ctx, qn, strategy, 0.95f, node);
    if (ctx->pending_tc_count > 0)
        c_resolve_pending_at_call(ctx, node, cbm_registry_lookup_func(ctx->registry, qn));
}

static bool cpp_header_call_scope(CLSPContext *ctx, TSNode call) {
    const CBMFileResult *file = ctx->test_definition_owners;
    return file && ctx->resolved_calls == &file->resolved_calls && !ctx->current_namespace &&
           !ctx->enclosing_class_qn && !ctx->using_ns_count && !ctx->using_decl_count &&
           !ctx->in_template && cbm_c_branch_activity(call, ctx->source) == CBM_C_BRANCH_ACTIVE;
}

/* Both forms need exact arity. Only bare calls can add ADL candidates. */
static bool cpp_header_call_matches(CLSPContext *ctx, TSNode call, const CBMCCallee *site,
                                    bool wrapped) {
    const char *signature = cpp_site_signature(ctx->test_definition_owners, site);
    if (!signature || !cpp_header_call_scope(ctx, call))
        return false;
    TSNode args = ts_node_child_by_field_name(call, TS_FIELD("arguments"));
    if (ts_node_is_null(args))
        return false;
    const char *param = signature + CBM_CPP_RESULT_PREFIX;
    uint32_t count = ts_node_named_child_count(args);
    for (uint32_t i = 0; i < count; i++) {
        TSNode arg = ts_node_named_child(args, i);
        if (ts_node_is_extra(arg))
            continue;
        if (!*param)
            return false;
        if (!wrapped) {
            const CBMType *type = c_eval_expr_type(ctx, arg);
            if (!type || type->kind != CBM_TYPE_BUILTIN)
                return false;
        }
        param++;
    }
    return !*param;
}

static bool cpp_resolve_direct_header_call(CLSPContext *ctx, TSNode call, TSNode function,
                                           const char *name) {
    if (!ctx->cpp_mode || ctx->source_origin != CBM_SOURCE_ORIGIN_RAW)
        return false;
    const CBMCCallee *site =
        cbm_c_callee_at(ctx->test_definition_owners, ts_node_start_byte(function));
    if (!site || site->header_linkage != CBM_CPP_EXTERNAL_DECLARATION ||
        c_resolve_name_to_func_qn(ctx, name) || cbm_scope_lookup_binding(ctx->current_scope, name))
        return false;
    if (cpp_header_call_matches(ctx, call, site, false)) {
        c_emit_unresolved_call(ctx, name, "cpp_header_declaration", call);
        return true;
    }
    return false;
}

static bool c_resolve_callable_value(CLSPContext *ctx, TSNode node, const char *name) {
    if (!ctx->cpp_mode && c_value_shadows_function(ctx, name)) {
        c_emit_unresolved_call(ctx, name, "lexical_value_not_exact_callable", node);
        return true;
    }
    const CBMType *type = cbm_scope_lookup(ctx->current_scope, name);
    if (cbm_type_is_unknown(type))
        return false;
    if (type->kind == CBM_TYPE_FUNC) {
        c_emit_unresolved_call(ctx, name, "lexical_value_not_exact_callable", node);
        return true;
    }
    const CBMType *base = c_simplify_type(ctx, type, false);
    const char *type_qn = type_to_qn(base);
    const CBMRegisteredFunc *op = type_qn ? c_lookup_member(ctx, type_qn, "operator()") : NULL;
    if (!op)
        return false;
    c_emit_resolved_call_at(ctx, op->qualified_name, "lsp_operator", 0.90f, node);
    return true;
}

static void c_resolve_direct_call(CLSPContext *ctx, TSNode node, TSNode func_node,
                                  const char *wrapped_name) {
    bool wrapped = wrapped_name != NULL;
    const char *name = wrapped ? wrapped_name : c_node_text(ctx, func_node);
    if (!name || is_c_builtin_func(name))
        return;

    // A tracked pointer target takes precedence over the variable's inferred type.
    int fp_index = c_find_fp_binding_index(ctx, name);
    const char *fp_target = fp_index >= 0 ? ctx->fp_target_qns[fp_index] : NULL;
    if (fp_target) {
        bool is_dll = strncmp(fp_target, "external.", 9) == 0;
        c_emit_resolved_call_orig_at(ctx, fp_target, name,
                                     is_dll ? "lsp_dll_resolve" : "lsp_func_ptr",
                                     is_dll ? 0.80f : 0.85f, node);
        return;
    }
    if (c_resolve_callable_value(ctx, node, name))
        return;
    if (fp_index >= 0 || (wrapped && c_value_shadows_function(ctx, name))) {
        c_emit_unresolved_call(ctx, name, "lexical_value_not_exact_callable", node);
        return;
    }
    if (!wrapped && cpp_resolve_direct_header_call(ctx, node, func_node, name))
        return;

    const CBMType *type = wrapped ? NULL : c_resolve_name_to_type(ctx, name);
    if (type && type->kind == CBM_TYPE_NAMED) {
        const char *type_qn = type->data.named.qualified_name;
        const CBMRegisteredType *registered = cbm_registry_lookup_type(ctx->registry, type_qn);
        if (registered && !registered->is_interface) {
            const char *ctor = cbm_arena_sprintf(ctx->arena, "%s.%s", type_qn, name);
            c_emit_resolved_call_at(ctx, ctor, "lsp_constructor", 0.95f, node);
            return;
        }
    }
    c_resolve_named_call(ctx, node, name, wrapped);
}

static TSNode c_unwrap_raw_c_call(CLSPContext *ctx, TSNode call, TSNode function,
                                  const char **wrapped_name) {
    TSNode id = cbm_c_unwrap_callee(function);
    if (ts_node_eq(id, function))
        return function;
    /* Only the original file walk can distinguish a local C++ declaration
     * from a same-stem header. Replay its proven header sites below. */
    const CBMFileResult *file = ctx->test_definition_owners;
    if (ctx->cpp_mode && (!file || ctx->resolved_calls != &file->resolved_calls))
        return (TSNode){0};
    const CBMCCallee *site = ctx->source_origin == CBM_SOURCE_ORIGIN_RAW
                                 ? cbm_c_callee_at(file, ts_node_start_byte(function))
                                 : NULL;
    const char *name = site ? site->name : c_node_text(ctx, id);
    if (!name)
        return (TSNode){0};
    /* (T)(expr) can be a cast through an imported typedef. */
    const CBMVarBinding *binding = cbm_scope_lookup_binding(ctx->current_scope, name);
    if (site && site->header_linkage && (!binding || binding->type == &c_prototype)) {
        if (ctx->cpp_mode) {
            /* A visible local overload would require parameter matching. */
            if (!binding && site->header_linkage != CBM_CPP_MULTIPLE_DECLS &&
                !c_resolve_name_to_func_qn(ctx, name)) {
                if (site->header_linkage != CBM_CPP_EXTERNAL_DECLARATION)
                    c_emit_unresolved_call(ctx, name, "cpp_header_function", call);
                else if (cpp_header_call_matches(ctx, call, site, true))
                    c_emit_unresolved_call(ctx, name, "cpp_header_declaration", call);
            }
            return (TSNode){0};
        }
        c_bind_prototype(ctx, name, site->header_linkage < 0);
    } else if (binding ? binding->type && binding->type->kind == CBM_TYPE_ALIAS
                       : !c_resolve_name_to_func_qn(ctx, name)) {
        return (TSNode){0};
    }
    *wrapped_name = name;
    return id;
}

static void c_resolve_call_expression(CLSPContext *ctx, TSNode node) {
    c_resolve_callable_argument_references(ctx, node);
    TSNode func_node = ts_node_child_by_field_name(node, "function", 8);
    const char *wrapped_name = NULL;
    func_node = c_unwrap_raw_c_call(ctx, node, func_node, &wrapped_name);
    if (ctx->cpp_mode && cbm_cpp_is_conversion_callee(func_node, ctx->source))
        return;
    if (ts_node_is_null(func_node))
        return;

    const char *kind = ts_node_type(func_node);
    if (strcmp(kind, "field_expression") == 0) {
        c_resolve_member_call(ctx, node, func_node);
    } else if (strcmp(kind, "qualified_identifier") == 0 ||
               strcmp(kind, "scoped_identifier") == 0) {
        c_resolve_scoped_call(ctx, node, func_node);
    } else if (strcmp(kind, "template_function") == 0) {
        c_resolve_template_call(ctx, node, func_node);
    } else if (ctx->cpp_mode && cbm_cpp_contextual_type_name(func_node, ctx->source)) {
        const char *target = c_resolve_name(ctx, "char8_t");
        if (target)
            c_emit_resolved_call_at(ctx, target, "lsp_direct", 0.95f, node);
    } else if (strcmp(kind, "identifier") == 0) {
        c_resolve_direct_call(ctx, node, func_node, wrapped_name);
    }
}

static void c_resolve_decl_constructor(CLSPContext *ctx, TSNode node) {
    const char *type_qn = NULL;
    bool has_type = false;
    uint32_t count = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_named_child(node, i);
        const char *kind = ts_node_type(child);
        if (!has_type &&
            (strcmp(kind, "type_identifier") == 0 || strcmp(kind, "scoped_type_identifier") == 0 ||
             strcmp(kind, "template_type") == 0)) {
            type_qn = type_to_qn(c_parse_type_node(ctx, child));
            has_type = true;
        }
        if (!type_qn)
            continue;
        if (strcmp(kind, "init_declarator") == 0) {
            TSNode value = ts_node_child_by_field_name(child, "value", 5);
            if (ts_node_is_null(value))
                continue;
            const char *value_kind = ts_node_type(value);
            if (strcmp(value_kind, "argument_list") != 0 &&
                strcmp(value_kind, "initializer_list") != 0)
                continue;
        } else if (strcmp(kind, "function_declarator") != 0 ||
                   !c_declares_constructed_variable(ctx, child)) {
            continue;
        }
        const char *short_name = strrchr(type_qn, ':');
        if (!short_name)
            short_name = strrchr(type_qn, '.');
        const char *ctor =
            cbm_arena_sprintf(ctx->arena, "%s.%s", type_qn, short_name ? short_name + 1 : type_qn);
        c_emit_resolved_call(ctx, ctor, "lsp_constructor", 0.90f);
    }
}

static void c_resolve_new_constructor(CLSPContext *ctx, TSNode node) {
    TSNode type_node = ts_node_child_by_field_name(node, "type", 4);
    if (ts_node_is_null(type_node)) {
        uint32_t nc = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode child = ts_node_named_child(node, i);
            const char *ck = ts_node_type(child);
            if (strcmp(ck, "type_identifier") == 0 || strcmp(ck, "template_type") == 0 ||
                strcmp(ck, "scoped_type_identifier") == 0) {
                type_node = child;
                break;
            }
        }
    }
    if (!ts_node_is_null(type_node)) {
        const CBMType *t = c_parse_type_node(ctx, type_node);
        const char *type_qn = type_to_qn(t);
        if (type_qn) {
            const char *short_name = strrchr(type_qn, '.');
            short_name = short_name ? short_name + 1 : type_qn;
            const char *ctor_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", type_qn, short_name);
            c_emit_resolved_call_at(ctx, ctor_qn, "lsp_constructor", 0.95f, node);
        }
    }
}

static void c_resolve_delete_destructor(CLSPContext *ctx, TSNode node) {
    TSNode operand = ts_node_child_by_field_name(node, "argument", 8);
    if (ts_node_is_null(operand)) {
        if (ts_node_named_child_count(node) > 0)
            operand = ts_node_named_child(node, 0);
    }
    if (!ts_node_is_null(operand)) {
        const CBMType *ptr_type = c_eval_expr_type(ctx, operand);
        const CBMType *base = c_simplify_type(ctx, ptr_type, true);
        const char *type_qn = type_to_qn(base);
        if (type_qn) {
            const char *short_name = strrchr(type_qn, '.');
            short_name = short_name ? short_name + 1 : type_qn;
            const char *dtor_name = cbm_arena_sprintf(ctx->arena, "~%s", short_name);
            const CBMRegisteredFunc *dtor =
                c_lookup_member_operator_by_arity(ctx, type_qn, dtor_name, 0);
            if (dtor) {
                c_emit_resolved_call_at(ctx, dtor->qualified_name, "lsp_destructor", 0.90f, node);
            }
        }
    }
}

static const char *c_first_operator_token(CLSPContext *ctx, TSNode node) {
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(node, i);
        if (!ts_node_is_named(child))
            return c_node_text(ctx, child);
    }
    return NULL;
}

static void c_resolve_binary_operator(CLSPContext *ctx, TSNode node, bool compound_assignment) {
    TSNode left = ts_node_child_by_field_name(node, "left", 4);
    TSNode right = ts_node_child_by_field_name(node, "right", 5);
    if (ts_node_is_null(left) || ts_node_is_null(right))
        return;
    const CBMType *lhs_type = c_eval_expr_type(ctx, left);
    const CBMType *rhs_type = c_eval_expr_type(ctx, right);
    const CBMType *base = c_simplify_type(ctx, lhs_type, false);
    const char *token = c_first_operator_token(ctx, node);
    if (!token || (compound_assignment && !c_is_compound_assignment_operator(token)))
        return;
    const char *name = cbm_arena_sprintf(ctx->arena, "operator%s", token);

    // Try a member overload first, then perform argument-dependent lookup.
    const CBMRegisteredFunc *method = NULL;
    if (base && base->kind != CBM_TYPE_BUILTIN && !cbm_type_is_unknown(base)) {
        const char *type_qn = type_to_qn(base);
        if (type_qn) {
            method = compound_assignment ? c_lookup_member_operator_by_arity(ctx, type_qn, name, 1)
                                         : c_lookup_member(ctx, type_qn, name);
        }
    }
    if (method) {
        c_emit_resolved_call_at(ctx, method->qualified_name, "lsp_operator", 0.90f, node);
        return;
    }
    method = c_lookup_free_operator(ctx, name, lhs_type, rhs_type);
    if (method)
        c_emit_resolved_call_at(ctx, method->qualified_name, "lsp_operator_adl", 0.90f, node);
}

static void c_resolve_arrow_operator(CLSPContext *ctx, TSNode node) {
    TSNode receiver = ts_node_child_by_field_name(node, "argument", 8);
    TSNode member = ts_node_child_by_field_name(node, "field", 5);
    bool is_arrow = c_field_access_is_arrow(ctx, node);
    if (is_arrow && !ts_node_is_null(receiver) && !ts_node_is_null(member)) {
        const CBMType *receiver_type = c_eval_expr_type(ctx, receiver);
        const CBMType *base = c_simplify_type(ctx, receiver_type, false);
        if (base && base->kind != CBM_TYPE_BUILTIN && base->kind != CBM_TYPE_POINTER &&
            !cbm_type_is_unknown(base)) {
            const char *type_qn = type_to_qn(base);
            const CBMRegisteredFunc *method =
                type_qn ? c_lookup_member_operator_by_arity(ctx, type_qn, "operator->", 0) : NULL;
            if (method) {
                c_emit_resolved_call_at(ctx, method->qualified_name, "lsp_operator", 0.90f, node);
            }
        }
    }
}

static void c_resolve_subscript_operator(CLSPContext *ctx, TSNode node) {
    TSNode arg_node = ts_node_child_by_field_name(node, "argument", 8);
    if (!ts_node_is_null(arg_node)) {
        const CBMType *arr_type = c_eval_expr_type(ctx, arg_node);
        const CBMType *base = c_simplify_type(ctx, arr_type, false);
        if (base && base->kind != CBM_TYPE_BUILTIN && !cbm_type_is_unknown(base) &&
            base->kind != CBM_TYPE_POINTER && base->kind != CBM_TYPE_SLICE) {
            const char *type_qn = type_to_qn(base);
            if (type_qn) {
                const CBMRegisteredFunc *m =
                    c_lookup_member_operator_by_arity(ctx, type_qn, "operator[]", 1);
                if (m) {
                    c_emit_resolved_call_at(ctx, m->qualified_name, "lsp_operator", 0.90f, node);
                }
            }
        }
    }
}

static const char *c_unary_operator_name(CLSPContext *ctx, TSNode node, TSNode *operator_node) {
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(node, i);
        if (ts_node_is_named(child))
            continue;
        const char *op = c_node_text(ctx, child);
        if (!op)
            continue;
        *operator_node = child;
        if (strcmp(op, "*") == 0)
            return "operator*";
        if (strcmp(op, "-") == 0)
            return "operator-";
        if (strcmp(op, "++") == 0)
            return "operator++";
        if (strcmp(op, "--") == 0)
            return "operator--";
        if (strcmp(op, "!") == 0)
            return "operator!";
        break;
    }
    return NULL;
}

static void c_resolve_unary_operator(CLSPContext *ctx, TSNode node, const char *kind) {
    TSNode operand = ts_node_child_by_field_name(node, "argument", 8);
    if (ts_node_is_null(operand))
        operand = ts_node_child_by_field_name(node, "operand", 7);
    if (ts_node_is_null(operand))
        return;
    const CBMType *op_type = c_eval_expr_type(ctx, operand);
    const CBMType *base = c_simplify_type(ctx, op_type, false);
    if (!base || base->kind == CBM_TYPE_BUILTIN || cbm_type_is_unknown(base) ||
        base->kind == CBM_TYPE_POINTER)
        return;
    const char *type_qn = type_to_qn(base);
    if (!type_qn)
        return;

    TSNode operator_node = {0};
    const char *op_name = c_unary_operator_name(ctx, node, &operator_node);
    if (!op_name)
        return;

    // Postfix ++/-- carries a dummy int argument.
    bool postfix = strcmp(kind, "update_expression") == 0 &&
                   ts_node_start_byte(operator_node) >= ts_node_end_byte(operand);
    const CBMRegisteredFunc *method =
        c_lookup_member_operator_by_arity(ctx, type_qn, op_name, postfix ? 1 : 0);
    if (method) {
        c_emit_resolved_call_at(ctx, method->qualified_name, "lsp_operator", 0.90f, node);
    } else if (!postfix) {
        method = c_lookup_free_unary_operator(ctx, op_name, op_type);
        if (method)
            c_emit_resolved_call_at(ctx, method->qualified_name, "lsp_operator_adl", 0.90f, node);
    }
}

static void c_resolve_copy_constructor(CLSPContext *ctx, TSNode node) {
    const CBMType *decl_type = c_parse_declaration_type(ctx, node);
    if (!decl_type || decl_type->kind != CBM_TYPE_NAMED)
        return;
    uint32_t count = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_named_child(node, i);
        if (strcmp(ts_node_type(child), "init_declarator") != 0)
            continue;
        TSNode value = ts_node_child_by_field_name(child, "value", 5);
        if (ts_node_is_null(value))
            continue;
        const char *kind = ts_node_type(value);
        // Explicit constructors were handled by c_resolve_decl_constructor.
        if (strcmp(kind, "argument_list") == 0 || strcmp(kind, "initializer_list") == 0)
            continue;
        const CBMType *value_type = c_eval_expr_type(ctx, value);
        const char *value_qn = type_to_qn(c_simplify_type(ctx, value_type, false));
        const char *type_qn = type_to_qn(decl_type);
        if (type_qn && value_qn && strcmp(type_qn, value_qn) == 0) {
            const char *short_name = strrchr(type_qn, '.');
            const char *ctor = cbm_arena_sprintf(ctx->arena, "%s.%s", type_qn,
                                                 short_name ? short_name + 1 : type_qn);
            c_emit_resolved_call_at(ctx, ctor, "lsp_copy_constructor", 0.85f, node);
        }
    }
}

static void c_resolve_condition_conversion(CLSPContext *ctx, TSNode node) {
    TSNode cond = ts_node_child_by_field_name(node, "condition", 9);
    if (!ts_node_is_null(cond)) {
        // The `condition` field is a `condition_clause` wrapping the `( expr )`;
        // unwrap it to the inner expression so its type evaluates (a clause
        // node has no type, so `if (obj)` would never resolve obj's type).
        if (strcmp(ts_node_type(cond), "condition_clause") == 0 &&
            ts_node_named_child_count(cond) == 1) {
            cond = ts_node_named_child(cond, 0);
        }
        // If condition is a single expression of a custom type with operator bool
        const CBMType *cond_type = c_eval_expr_type(ctx, cond);
        const CBMType *base = c_simplify_type(ctx, cond_type, false);
        if (base && base->kind != CBM_TYPE_BUILTIN && !cbm_type_is_unknown(base) &&
            base->kind != CBM_TYPE_POINTER) {
            const char *type_qn = type_to_qn(base);
            if (type_qn) {
                const CBMRegisteredFunc *m = c_lookup_member(ctx, type_qn, "operator bool");
                if (m) {
                    c_emit_resolved_call_at(ctx, m->qualified_name, "lsp_conversion", 0.85f, node);
                }
            }
        }
    }
}

static void c_resolve_cpp_implicit_call(CLSPContext *ctx, TSNode node, const char *kind) {
    if (strcmp(kind, "declaration") == 0) {
        c_resolve_decl_constructor(ctx, node);
        c_resolve_copy_constructor(ctx, node);
    } else if (strcmp(kind, "delete_expression") == 0) {
        c_resolve_delete_destructor(ctx, node);
    } else if (strcmp(kind, "binary_expression") == 0) {
        c_resolve_binary_operator(ctx, node, false);
    } else if (strcmp(kind, "assignment_expression") == 0) {
        c_resolve_binary_operator(ctx, node, true);
    } else if (strcmp(kind, "field_expression") == 0) {
        c_resolve_arrow_operator(ctx, node);
    } else if (strcmp(kind, "subscript_expression") == 0) {
        c_resolve_subscript_operator(ctx, node);
    } else if (strcmp(kind, "unary_expression") == 0 || strcmp(kind, "pointer_expression") == 0 ||
               strcmp(kind, "update_expression") == 0) {
        c_resolve_unary_operator(ctx, node, kind);
    } else if (strcmp(kind, "if_statement") == 0 || strcmp(kind, "while_statement") == 0 ||
               strcmp(kind, "do_statement") == 0) {
        c_resolve_condition_conversion(ctx, node);
    }
}

static void c_bind_catch_parameters(CLSPContext *ctx, TSNode node) {
    TSNode params = ts_node_child_by_field_name(node, "parameters", 10);
    if (!ts_node_is_null(params)) {
        uint32_t pnc = ts_node_named_child_count(params);
        for (uint32_t pi = 0; pi < pnc; pi++) {
            c_process_statement(ctx, ts_node_named_child(params, pi));
        }
    }
}

static void c_bind_lambda_init_capture(CLSPContext *ctx, TSNode capture) {
    TSNode name = ts_node_child_by_field_name(capture, "name", 4);
    TSNode value = ts_node_child_by_field_name(capture, "value", 5);
    if (ts_node_is_null(name) && ts_node_named_child_count(capture) >= 2) {
        name = ts_node_named_child(capture, 0);
        value = ts_node_named_child(capture, 1);
    }
    if (ts_node_is_null(name) || ts_node_is_null(value))
        return;
    const char *binding = c_node_text(ctx, name);
    const CBMType *type = c_eval_expr_type(ctx, value);
    if (binding && !cbm_type_is_unknown(type))
        cbm_scope_bind(ctx->current_scope, binding, type);
}

static void c_bind_lambda_init_captures(CLSPContext *ctx, TSNode node) {
    uint32_t count = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_named_child(node, i);
        if (ts_node_is_null(child) || strcmp(ts_node_type(child), "lambda_capture_specifier") != 0)
            continue;
        uint32_t capture_count = ts_node_named_child_count(child);
        for (uint32_t j = 0; j < capture_count; j++) {
            TSNode capture = ts_node_named_child(child, j);
            if (!ts_node_is_null(capture) &&
                strcmp(ts_node_type(capture), "lambda_capture_initializer") == 0)
                c_bind_lambda_init_capture(ctx, capture);
        }
        break;
    }
}

static void c_resolve_child_calls(CLSPContext *ctx, TSNode node, const char *kind) {
    // Parameter names in a local prototype end at the function declarator.
    bool push_scope =
        (strcmp(kind, "function_declarator") == 0 || strcmp(kind, "compound_statement") == 0 ||
         strcmp(kind, "if_statement") == 0 || strcmp(kind, "for_statement") == 0 ||
         strcmp(kind, "for_range_loop") == 0 || strcmp(kind, "while_statement") == 0 ||
         strcmp(kind, "do_statement") == 0 || strcmp(kind, "switch_statement") == 0 ||
         strcmp(kind, "catch_clause") == 0 || strcmp(kind, "lambda_expression") == 0);
    bool control_flow_scope =
        strcmp(kind, "if_statement") == 0 || strcmp(kind, "for_statement") == 0 ||
        strcmp(kind, "for_range_loop") == 0 || strcmp(kind, "while_statement") == 0 ||
        strcmp(kind, "do_statement") == 0 || strcmp(kind, "switch_statement") == 0 ||
        strcmp(kind, "catch_clause") == 0;

    int saved_fp_count = ctx->fp_count;
    if (push_scope) {
        ctx->current_scope = cbm_scope_push(ctx->arena, ctx->current_scope);
    }
    if (control_flow_scope) {
        ctx->control_flow_depth++;
    }

    if (strcmp(kind, "catch_clause") == 0) {
        c_bind_catch_parameters(ctx, node);
    } else if (strcmp(kind, "lambda_expression") == 0) {
        c_bind_lambda_init_captures(ctx, node);
    }

    // Recurse into children via a cursor (O(n)); ts_node_child(node,i) is O(i)
    // in tree-sitter → O(n²) on a wide node.
    {
        TSTreeCursor cursor = ts_tree_cursor_new(node);
        if (ts_tree_cursor_goto_first_child(&cursor)) {
            do {
                c_resolve_calls_in_node(ctx, ts_tree_cursor_current_node(&cursor));
            } while (ts_tree_cursor_goto_next_sibling(&cursor));
        }
        ts_tree_cursor_delete(&cursor);
    }

    if (push_scope) {
        ctx->current_scope = cbm_scope_pop(ctx->current_scope);
        ctx->fp_count = saved_fp_count;
    }
    if (control_flow_scope) {
        ctx->control_flow_depth--;
    }
}

static void c_resolve_calls_in_node_inner(CLSPContext *ctx, TSNode node) {
    if (ts_node_is_null(node))
        return;
    const char *kind = ts_node_type(node);

    if (ctx->test_definition_owners && ctx->test_definition_owners->has_test_definition_owners &&
        (ctx->test_definition_owners->test_owner_language == CBM_LANG_C ||
         (ctx->test_definition_owners->test_owner_language == CBM_LANG_CPP &&
          strcmp(kind, "compound_statement") == 0))) {
        if (c_process_configured_test_body(ctx, node))
            return;
        /* Nested native functions are independent owners even when they occur
         * inside the raw body of a configured C definition. */
        if (strcmp(kind, "function_definition") == 0) {
            c_process_function(ctx, node);
            return;
        }
    }

    // Process statements for scope building
    c_process_statement(ctx, node);

    // --- Initializers: hand the initialized type down to the list ---
    if (strcmp(kind, "initializer_list") == 0) {
        c_walk_initializer_list(ctx, node);
        return;
    }
    if (strcmp(kind, "init_declarator") == 0) {
        c_hint_declared_initializer(ctx, node);
    } else if (strcmp(kind, "compound_literal_expression") == 0) {
        TSNode literal_type = ts_node_child_by_field_name(node, "type", 4);
        if (!ts_node_is_null(literal_type))
            c_hint_initializer_list(ctx, ts_node_child_by_field_name(node, "value", 5),
                                    c_parse_type_node(ctx, literal_type));
    }

    // --- Member access: publish which type owns the field ---
    if (strcmp(kind, "field_expression") == 0) {
        c_emit_field_reference(ctx, node);
    }

    if (strcmp(kind, "call_expression") == 0) {
        c_resolve_call_expression(ctx, node);
    } else if (strcmp(kind, "new_expression") == 0) {
        c_resolve_new_constructor(ctx, node);
    } else if (ctx->cpp_mode) {
        c_resolve_cpp_implicit_call(ctx, node, kind);
    }

    c_resolve_child_calls(ctx, node, kind);
}

// ============================================================================
// Process function: set enclosing QN, bind params, walk body
// ============================================================================

/* The source digest and RAW origin have already been checked by the entry
 * point, which reparses the source. The shared candidate then proves exact
 * name/body spans against an owner row in that fresh tree. Macro arguments are
 * not native function parameters: enter the proved body directly. */
static bool c_process_configured_test_body(CLSPContext *ctx, TSNode scope) {
    const char *kind = ts_node_type(scope);
    if (!ctx->test_definition_owners ||
        (ctx->test_definition_owners->test_owner_language != CBM_LANG_C &&
         (ctx->test_definition_owners->test_owner_language != CBM_LANG_CPP ||
          strcmp(kind, "compound_statement") != 0)))
        return false;
    if (strcmp(kind, "function_definition") != 0 && strcmp(kind, "compound_statement") != 0)
        return false;
    const char *qn = cbm_test_definition_owner_qn(ctx->test_definition_owners, scope);
    if (!qn)
        return false;
    TSNode name, body;
    if (!cbm_test_definition_candidate(scope, ctx->test_definition_owners->test_owner_language,
                                       &name, &body) ||
        ts_node_is_null(body)) {
        ctx->test_owner_error = true;
        return true;
    }
    ctx->test_owner_seen_count++;
    if (ctx->arena != &ctx->test_definition_owners->arena) {
        qn = cbm_arena_strdup(ctx->arena, qn);
        if (!qn) {
            ctx->test_owner_error = true;
            return true;
        }
    }
    const char *saved_func = ctx->enclosing_func_qn;
    CBMScope *saved_scope = ctx->current_scope;
    int saved_fp_count = ctx->fp_count;
    ctx->enclosing_func_qn = qn;
    ctx->current_scope = cbm_scope_push(ctx->arena, saved_scope);
    if (!ctx->current_scope) {
        ctx->test_owner_error = true;
    } else {
        /* The compound node itself may be the owner scope. Walk its children
         * once so entering it cannot recursively re-enter the same owner. */
        TSTreeCursor cursor = ts_tree_cursor_new(body);
        if (ts_tree_cursor_goto_first_child(&cursor)) {
            do {
                c_resolve_calls_in_node(ctx, ts_tree_cursor_current_node(&cursor));
            } while (ts_tree_cursor_goto_next_sibling(&cursor));
        }
        ts_tree_cursor_delete(&cursor);
    }
    ctx->fp_count = saved_fp_count;
    ctx->current_scope = saved_scope;
    ctx->enclosing_func_qn = saved_func;
    return true;
}

// #946: a macro-wrapped definition (`Cls::__API_HOOK(Spawn)`, `FNAME(first)`) is
// named by the macro's argument, keeping any class qualifier: replace the last
// `::` segment of the walked name (or the whole unqualified name) with it, the
// same name cbm_resolve_c_declarator_name_node gives the def.
static char *c_macro_wrapped_func_name(CLSPContext *ctx, char *func_name, TSNode macro_arg) {
    char *arg = c_node_text(ctx, macro_arg);
    if (!func_name || !arg || !arg[0])
        return func_name;
    const char *last_sep = NULL;
    for (const char *p = strstr(func_name, "::"); p; p = strstr(p + 2, "::"))
        last_sep = p;
    if (!last_sep)
        return arg;
    return cbm_arena_sprintf(ctx->arena, "%.*s::%s", (int)(last_sep - func_name), func_name, arg);
}

/* The namespace of the definition at `node`: the walk's own, plus the segments
 * the raw tree lost there and the extraction gave back (#3335). The file's
 * definitions and calls carry those, and the pipeline joins callers by exact QN. */
static const char *c_restored_namespace(CLSPContext *ctx, TSNode node) {
    const char *cur = ctx->current_namespace ? ctx->current_namespace : ctx->module_qn;
    const CBMScopeMoveArray *moves = ctx->scope_moves;
    if (!moves || moves->count == 0 || !cur) {
        return ctx->current_namespace;
    }
    uint32_t line = ts_node_start_point(node).row + 1;
    int lo = 0;
    int hi = moves->count;
    while (lo < hi) { /* the first entry that ends at or after `line` */
        int mid = lo + (hi - lo) / 2;
        if (moves->items[mid].end_line < line) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == moves->count || moves->items[lo].start_line > line) {
        return ctx->current_namespace;
    }
    const CBMScopeMove *mv = &moves->items[lo];
    size_t cur_len = strlen(cur);
    if (strncmp(mv->from, cur, cur_len) != 0 || mv->from[cur_len] != '.') {
        return ctx->current_namespace; /* already corrected by an enclosing class */
    }
    const char *tail = mv->from + cur_len; /* what the namespace holds: ".Class.method" */
    size_t to_len = strlen(mv->to);
    size_t tail_len = strlen(tail);
    if (to_len <= tail_len || strcmp(mv->to + to_len - tail_len, tail) != 0) {
        return ctx->current_namespace;
    }
    const char *ns = cbm_arena_strndup(ctx->arena, mv->to, to_len - tail_len);
    return ns ? ns : ctx->current_namespace;
}

static void c_process_function_in_namespace(CLSPContext *ctx, TSNode func_node) {
    TSNode decl = ts_node_child_by_field_name(func_node, "declarator", 10);
    if (ts_node_is_null(decl))
        return;

    // Extract function name from declarator chain
    char *func_name = NULL;
    const char *saved_class_qn = ctx->enclosing_class_qn;
    const char *saved_func_qn = ctx->enclosing_func_qn;
    TSNode params_node = (TSNode){0};
    TSNode macro_arg = (TSNode){0};
    const char *owner_qn = NULL;
    const char *owner_member = NULL;

    // Navigate declarator to find name and parameters
    TSNode cur = decl;
    // Set after stepping through a recovered `RetT::name` (see
    // cbm_c_qualifier_is_recovered): that path names the function with a
    // type_identifier, and the "scope" is the return type, not a class.
    bool recovered = false;
    for (int depth = 0; depth < 10 && !ts_node_is_null(cur); depth++) {
        const char *dk = ts_node_type(cur);

        if (strcmp(dk, "function_declarator") == 0) {
            TSNode fdecl = ts_node_child_by_field_name(cur, "declarator", 10);
            params_node = ts_node_child_by_field_name(cur, "parameters", 10);
            // `API RetT name(...)`: the real name sits in an ERROR before the
            // parameters; the declarator identifier is the return type.
            TSNode real = cbm_c_recovered_func_name(cur);
            if (!ts_node_is_null(real)) {
                func_name = c_node_text(ctx, real);
                break;
            }
            /* #946: the nested declarator is a macro call. These parameters are
             * the real ones; step past the macro's own argument list to the
             * (possibly class-qualified) macro name, which still scopes it. */
            macro_arg = cbm_c_macro_wrapped_name_node(cur);
            if (!ts_node_is_null(macro_arg))
                fdecl = ts_node_child_by_field_name(fdecl, "declarator", 10);
            cur = fdecl;
            continue;
        }
        if (strcmp(dk, "pointer_declarator") == 0 || strcmp(dk, "reference_declarator") == 0 ||
            (recovered && strcmp(dk, "pointer_type_declarator") == 0)) {
            if (ts_node_named_child_count(cur) > 0)
                cur = ts_node_named_child(cur, ts_node_named_child_count(cur) - 1);
            else
                break;
            continue;
        }
        if (recovered && strcmp(dk, "type_identifier") == 0) {
            func_name = c_node_text(ctx, cur);
            break;
        }
        if ((strcmp(dk, "qualified_identifier") == 0 || strcmp(dk, "scoped_identifier") == 0) &&
            cbm_c_qualifier_is_recovered(cur)) {
            cur = ts_node_child_by_field_name(cur, "name", 4);
            recovered = true;
            continue;
        }
        if (strcmp(dk, "qualified_identifier") == 0 || strcmp(dk, "scoped_identifier") == 0) {
            func_name = c_node_text(ctx, cur);
            // Check if this is a method (has Class:: prefix)
            char *path = cbm_cpp_out_of_line_parent_class(ctx->arena, func_node, ctx->source);
            TSNode last = cur;
            for (TSNode inner = ts_node_child_by_field_name(last, "name", 4);
                 !ts_node_is_null(inner) &&
                 (strcmp(ts_node_type(inner), "qualified_identifier") == 0 ||
                  strcmp(ts_node_type(inner), "scoped_identifier") == 0);
                 inner = ts_node_child_by_field_name(last, "name", 4)) {
                last = inner;
            }
            char *member = c_node_text(ctx, ts_node_is_null(macro_arg)
                                                ? ts_node_child_by_field_name(last, "name", 4)
                                                : macro_arg);
            owner_member = member;
            if (!path && member) {
                func_name = member;
            }
            if (path && owner_member) {
                const char *base = ctx->current_namespace ? ctx->current_namespace : ctx->module_qn;
                owner_qn = base ? cbm_arena_sprintf(ctx->arena, "%s.%s", base, path) : path;
                // Try as a type for enclosing class
                if (cbm_registry_lookup_type(ctx->registry, owner_qn)) {
                    ctx->enclosing_class_qn = owner_qn;
                } else if (cbm_registry_lookup_type(ctx->registry, path)) {
                    ctx->enclosing_class_qn = path;
                    owner_qn = path;
                }
            }
            break;
        }
        if (strcmp(dk, "identifier") == 0) {
            func_name = c_node_text(ctx, cur);
            break;
        }
        if (strcmp(dk, "field_identifier") == 0) {
            func_name = c_node_text(ctx, cur);
            break;
        }
        // Destructor
        if (strcmp(dk, "destructor_name") == 0) {
            func_name = c_node_text(ctx, cur);
            break;
        }
        break;
    }
    if (!ts_node_is_null(macro_arg))
        func_name = c_macro_wrapped_func_name(ctx, func_name, macro_arg);

    // A keyword "name" is an error-recovery artifact (see cbm_c_reserved_func_name):
    // the def extractor mints no node for it, so no caller QN may name it either.
    if (!func_name || !func_name[0] || cbm_c_reserved_func_name(func_name))
        return;

    const char *func_qn = cbm_test_definition_owner_qn(ctx->test_definition_owners, func_node);
    if (func_qn) {
        ctx->test_owner_seen_count++;
        if (ctx->arena != &ctx->test_definition_owners->arena) {
            func_qn = cbm_arena_strdup(ctx->arena, func_qn);
            if (!func_qn) {
                ctx->test_owner_error = true;
                ctx->enclosing_class_qn = saved_class_qn;
                return;
            }
        }
    }
    if (!func_qn && ctx->pp_test_spans) {
        /* The preprocessed view: a raw GoogleTest definition's body is that
         * test, whatever its expanded head reads (cbm_test_span_owner_qn). */
        func_qn = cbm_test_span_owner_qn(ctx->pp_test_spans, func_node);
    }
    if (!func_qn) {
        /* GoogleTest `TEST(Suite, Case)`: the definition is TEST_Suite_Case
         * (#1266), named by the same helper as the def walk and the call
         * scope; the pipeline joins this caller with theirs by exact QN. */
        const char *test_name = cbm_cpp_test_macro_name(ctx->arena, ctx->test_macro_names,
                                                        func_name, func_node, ctx->source);
        // Build enclosing function QN
        func_qn = c_build_qn(ctx, test_name ? test_name : func_name);
        // For a method defined INLINE inside its class body, func_name is a bare
        // identifier ("compute") and enclosing_class_qn was inherited from
        // c_process_class (saved_class_qn == enclosing_class_qn). The textual
        // extractor and the registry qualify the method as module.Class.method, so
        // building func_qn as module.method here (no class) made the LSP-resolved
        // call's caller_qn disagree with the textual call's enclosing_func_qn and
        // cbm_pipeline_find_lsp_resolution never joined them — every in-method call
        // (e.g. lsp_implicit_this) silently lost its type-aware strategy. Prepend
        // the enclosing class, mirroring the Go receiver-QN fix. Out-of-line
        // definitions (Widget::compute) already carry the class in func_name (a
        // qualified_identifier), so c_build_qn produces module.Class.method and the
        // enclosing_class_qn was set HERE (saved_class_qn != enclosing_class_qn);
        // skip those, and skip names that already contain the class scope.
        if (ctx->enclosing_class_qn && saved_class_qn == ctx->enclosing_class_qn &&
            !strchr(func_qn, '.')) {
            func_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->enclosing_class_qn, func_qn);
        } else if (ctx->enclosing_class_qn && saved_class_qn != ctx->enclosing_class_qn &&
                   strchr(func_qn, '.')) {
            /* Out-of-line method `Class::method`: c_build_qn yields the bare
             * "Class.method" (no module) — the class scope was resolved HERE to the
             * full module-qualified class QN (saved_class_qn != enclosing_class_qn).
             * Rebuild as <class QN>.<method short name> so the caller_qn matches the
             * def walk and call-scope QN, which qualify out-of-line methods the same
             * way. Without this the caller_qn stays "Class.method", the exact-equality
             * lsp_resolve join misses, and the LSP rescue is discarded (gap #5a). */
            const char *dot = strrchr(func_qn, '.');
            func_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->enclosing_class_qn, dot + 1);
        } else if (!strchr(func_qn, '.')) {
            /* A free function in a namespace is qualified by the namespace scope
             * (current_namespace is module_qn.ns), matching the def QN the extractor
             * now produces; outside any namespace this falls back to the file module
             * so non-namespaced free functions are unchanged. */
            const char *scope = ctx->current_namespace ? ctx->current_namespace : ctx->module_qn;
            if (scope) {
                func_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", scope, func_qn);
            }
        }
        if (owner_qn && owner_member) {
            func_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", owner_qn, owner_member);
        }
    }
    ctx->enclosing_func_qn = func_qn;

    // If inside a template, attach type_param_names to the registered function
    // so pending template calls can be resolved at call sites. NEVER do this
    // against the shared Tier-2 cross registry: resolve workers walk files
    // concurrently, so the write races other readers AND stores a pointer to
    // THIS worker's per-file arena into shared state — once that arena is
    // recycled the registry holds dangling memory (intermittent SIGSEGV
    // indexing bitcoin). Cross-phase template deduction then relies on the
    // positional fallback, which is graceful degradation.
    if (ctx->in_template && ctx->template_param_count > 0 && !ctx->registry_shared) {
        // Set type_param_names on the registered function -- on the head's
        // own copy of it (copy-on-write), never on a shared base entry.
        CBMRegisteredFunc *rf = cbm_registry_func_for_update(ctx->registry_head, func_qn);
        if (rf && !rf->type_param_names) {
            const char **tpn = (const char **)cbm_arena_alloc(
                ctx->arena, (ctx->template_param_count + 1) * sizeof(const char *));
            for (int ti = 0; ti < ctx->template_param_count; ti++)
                tpn[ti] = ctx->template_param_names[ti];
            tpn[ctx->template_param_count] = NULL;
            rf->type_param_names = tpn;
        }
    }

    // Push function scope
    CBMScope *saved_scope = ctx->current_scope;
    int saved_fp_count = ctx->fp_count;
    ctx->current_scope = cbm_scope_push(ctx->arena, ctx->current_scope);

    // Bind 'this' if in a method
    if (ctx->enclosing_class_qn) {
        cbm_scope_bind(
            ctx->current_scope, "this",
            cbm_type_pointer(ctx->arena, cbm_type_named(ctx->arena, ctx->enclosing_class_qn)));
    }

    // Bind parameters and count defaults for min_params
    int total_params = 0, defaulted_params = 0;
    if (!ts_node_is_null(params_node)) {
        uint32_t pnc = ts_node_named_child_count(params_node);
        for (uint32_t i = 0; i < pnc; i++) {
            TSNode param = ts_node_named_child(params_node, i);
            if (!ts_node_is_null(param)) {
                const char *pk = ts_node_type(param);
                if (strcmp(pk, "parameter_declaration") == 0 ||
                    strcmp(pk, "optional_parameter_declaration") == 0) {
                    total_params++;
                    TSNode dv = ts_node_child_by_field_name(param, "default_value", 13);
                    if (!ts_node_is_null(dv))
                        defaulted_params++;
                }
                c_process_statement(ctx, param);
            }
        }
    }
    // Set min_params on the registered function (for default-arg overload matching)
    if (total_params > 0 && defaulted_params > 0) {
        CBMRegisteredFunc *rf = cbm_registry_func_for_update(ctx->registry_head, func_qn);
        if (rf && rf->min_params < 0) {
            rf->min_params = total_params - defaulted_params;
        }
    }

    // Walk function body
    TSNode body = ts_node_child_by_field_name(func_node, "body", 4);
    if (!ts_node_is_null(body)) {
        c_resolve_calls_in_node(ctx, body);
    }

    // Restore
    ctx->current_scope = saved_scope;
    ctx->fp_count = saved_fp_count;
    ctx->enclosing_class_qn = saved_class_qn;
    ctx->enclosing_func_qn = saved_func_qn;
}

static void c_process_function(CLSPContext *ctx, TSNode func_node) {
    if (ctx->eval_failure)
        return;
    if (c_process_configured_test_body(ctx, func_node))
        return;
    const char *saved_ns = ctx->current_namespace;
    ctx->current_namespace = c_restored_namespace(ctx, func_node);
    c_process_function_in_namespace(ctx, func_node);
    ctx->current_namespace = saved_ns;
}

// ============================================================================
// Process namespace
// ============================================================================

// Node kinds that only group top-level items: the branches of `#if` / `#ifdef`
// (an include guard is one) and the body of `extern "C" { ... }`.
static bool c_is_body_container(const char *kind) {
    return strcmp(kind, "preproc_if") == 0 || strcmp(kind, "preproc_ifdef") == 0 ||
           strcmp(kind, "preproc_else") == 0 || strcmp(kind, "preproc_elif") == 0 ||
           strcmp(kind, "preproc_elifdef") == 0 || strcmp(kind, "linkage_specification") == 0 ||
           strcmp(kind, "declaration_list") == 0;
}

// Process a top-level or nested declaration within a namespace/class body,
// handling template_declaration wrapping.
static void c_process_body_child(CLSPContext *ctx, TSNode child) {
    if (ctx->eval_failure)
        return;
    if (ts_node_is_null(child))
        return;
    const char *ck = ts_node_type(child);

    if (c_process_configured_test_body(ctx, child))
        return;
    if (strcmp(ck, "function_definition") == 0) {
        c_process_function(ctx, child);
    } else if (strcmp(ck, "namespace_definition") == 0) {
        c_process_namespace(ctx, child);
    } else if (strcmp(ck, "class_specifier") == 0 || strcmp(ck, "struct_specifier") == 0) {
        c_process_class(ctx, child);
    } else if (strcmp(ck, "declaration") == 0) {
        // declaration may contain class/struct specifier: class Foo { ... };
        if (!ctx->cpp_mode && cbm_c_branch_activity(child, ctx->source) == CBM_C_BRANCH_DEAD)
            return;
        // Extract and process the class before resolving calls.
        bool has_class = false;
        uint32_t dnc = ts_node_named_child_count(child);
        for (uint32_t di = 0; di < dnc; di++) {
            TSNode dch = ts_node_named_child(child, di);
            const char *dk = ts_node_type(dch);
            if (strcmp(dk, "class_specifier") == 0 || strcmp(dk, "struct_specifier") == 0) {
                c_process_class(ctx, dch);
                has_class = true;
            }
            // Register bare function declarations: ReturnType func_name(params);
            // Unwrap reference_declarator/pointer_declarator to find function_declarator
            {
                TSNode func_decl_node = dch;
                bool is_ref_ret = false;
                bool is_ptr_ret = false;
                if (strcmp(dk, "reference_declarator") == 0 && ts_node_named_child_count(dch) > 0) {
                    TSNode inner = ts_node_named_child(dch, 0);
                    if (strcmp(ts_node_type(inner), "function_declarator") == 0) {
                        func_decl_node = inner;
                        is_ref_ret = true;
                    }
                } else if (strcmp(dk, "pointer_declarator") == 0 &&
                           ts_node_named_child_count(dch) > 0) {
                    TSNode inner = ts_node_named_child(dch, ts_node_named_child_count(dch) - 1);
                    if (strcmp(ts_node_type(inner), "function_declarator") == 0) {
                        func_decl_node = inner;
                        is_ptr_ret = true;
                    }
                }
                if (strcmp(ts_node_type(func_decl_node), "function_declarator") == 0) {
                    TSNode fn_name = ts_node_child_by_field_name(func_decl_node, "declarator", 10);
                    if (!ts_node_is_null(fn_name)) {
                        char *fname = c_node_text(ctx, fn_name);
                        if (fname && fname[0]) {
                            // Parse return type from declaration's type specifier
                            const CBMType *ret_type = NULL;
                            for (uint32_t ri = 0; ri < dnc; ri++) {
                                TSNode rch = ts_node_named_child(child, ri);
                                const char *rk = ts_node_type(rch);
                                if (strcmp(rk, "function_declarator") != 0 &&
                                    strcmp(rk, "identifier") != 0 &&
                                    strcmp(rk, "pointer_declarator") != 0 &&
                                    strcmp(rk, "reference_declarator") != 0) {
                                    ret_type = c_parse_type_node(ctx, rch);
                                    if (!cbm_type_is_unknown(ret_type))
                                        break;
                                }
                            }
                            if (ret_type && !cbm_type_is_unknown(ret_type)) {
                                if (is_ref_ret)
                                    ret_type = cbm_type_reference(ctx->arena, ret_type);
                                if (is_ptr_ret)
                                    ret_type = cbm_type_pointer(ctx->arena, ret_type);
                                const char *func_qn = c_build_qn(ctx, fname);
                                if (ctx->module_qn && !strchr(func_qn, '.'))
                                    func_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn,
                                                                func_qn);
                                // Use namespace if available
                                if (ctx->current_namespace &&
                                    !strstr(func_qn, ctx->current_namespace))
                                    func_qn = cbm_arena_sprintf(ctx->arena, "%s.%s",
                                                                ctx->current_namespace, fname);
                                // Only register if not already registered. On the
                                // shared Tier-2 registry, skip entirely: it is
                                // finalized + read-only, the def is already present
                                // from the project-wide build, and the lookup + add
                                // would otherwise hit/grow the post-finalize tail ->
                                // O(files*defs) on large C codebases (the Linux-kernel
                                // full-index hang) plus a cross-worker heap race.
                                if (!ctx->registry_shared &&
                                    !cbm_registry_lookup_func(ctx->registry, func_qn)) {
                                    const CBMType **rets = (const CBMType **)cbm_arena_alloc(
                                        ctx->arena, 2 * sizeof(const CBMType *));
                                    rets[0] = ret_type;
                                    rets[1] = NULL;
                                    CBMRegisteredFunc rf = {0};
                                    rf.qualified_name = func_qn;
                                    rf.short_name = fname;
                                    rf.signature = cbm_type_func(ctx->arena, NULL, NULL, rets);
                                    rf.flags |= CBM_FUNC_FLAG_C_PROTOTYPE;
                                    // Copy template params if in template context
                                    if (ctx->in_template && ctx->template_param_count > 0) {
                                        const char **tpn = (const char **)cbm_arena_alloc(
                                            ctx->arena,
                                            (ctx->template_param_count + 1) * sizeof(char *));
                                        for (int tp = 0; tp < ctx->template_param_count; tp++)
                                            tpn[tp] = ctx->template_param_names[tp];
                                        tpn[ctx->template_param_count] = NULL;
                                        rf.type_param_names = tpn;
                                    }
                                    cbm_registry_add_func(ctx->registry_head, rf);
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!has_class) {
            c_resolve_calls_in_node(ctx, child);
        } else {
            /* The specifier was handled as a class above; what the declaration
             * DECLARES is still code. `static struct Ops table = { .open = f };`
             * names a struct and never opened its initializer. */
            if (!ctx->cpp_mode)
                c_process_declaration(ctx, child);
            for (uint32_t di = 0; di < dnc; di++) {
                TSNode dch = ts_node_named_child(child, di);
                if (strcmp(ts_node_type(dch), "init_declarator") == 0)
                    c_resolve_calls_in_node(ctx, dch);
            }
        }
    } else if (strcmp(ck, "concept_definition") == 0) {
        // C++20 concept: concept Sortable = requires(T a) { a.sort(); };
        // No CALLS edges from concept definitions — they are constraints, not runtime calls.
        // Skip processing to avoid false positive CALLS from requires-expressions.
        return;
    } else if (strcmp(ck, "template_declaration") == 0) {
        // Save template state, parse params for defaults, set flag
        bool saved_template = ctx->in_template;
        const char **saved_tpn = ctx->template_param_names;
        const CBMType **saved_tpd = ctx->template_param_defaults;
        int saved_tpc = ctx->template_param_count;

        ctx->in_template = true;
        c_parse_template_params(ctx, child);

        uint32_t tnc = ts_node_named_child_count(child);
        for (uint32_t ti = 0; ti < tnc; ti++) {
            TSNode inner = ts_node_named_child(child, ti);
            c_process_body_child(ctx, inner);
        }

        ctx->in_template = saved_template;
        ctx->template_param_names = saved_tpn;
        ctx->template_param_defaults = saved_tpd;
        ctx->template_param_count = saved_tpc;
    } else if (c_is_body_container(ck)) {
        /* A preprocessor branch or an `extern "C"` block holds top-level
         * items, not statements: its functions are functions. Walked as an
         * expression they kept the FILE as their enclosing scope, so every
         * typed row of a function behind an include guard or an `#ifdef` was
         * attributed to the module and matched no call or member site.
         * Cursor walk (O(n)): an include guard holds the whole header. */
        TSTreeCursor cursor = ts_tree_cursor_new(child);
        if (ts_tree_cursor_goto_first_child(&cursor)) {
            do {
                TSNode inner = ts_tree_cursor_current_node(&cursor);
                if (ts_node_is_named(inner))
                    c_process_body_child(ctx, inner);
            } while (ts_tree_cursor_goto_next_sibling(&cursor));
        }
        ts_tree_cursor_delete(&cursor);
    } else {
        c_resolve_calls_in_node(ctx, child);
    }
}

static void c_process_namespace(CLSPContext *ctx, TSNode ns_node) {
    const char *saved_ns = ctx->current_namespace;

    TSNode name_node = ts_node_child_by_field_name(ns_node, "name", 4);
    if (!ts_node_is_null(name_node)) {
        char *ns_name = c_node_text(ctx, name_node);
        if (ns_name) {
            if (saved_ns) {
                ctx->current_namespace = cbm_arena_sprintf(ctx->arena, "%s.%s", saved_ns, ns_name);
            } else if (ctx->module_qn) {
                ctx->current_namespace =
                    cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, ns_name);
            } else {
                ctx->current_namespace = ns_name;
            }
        }
    }

    TSNode body = ts_node_child_by_field_name(ns_node, "body", 4);
    if (!ts_node_is_null(body)) {
        // Cursor walk (O(n)); namespace bodies can be very wide.
        TSTreeCursor cursor = ts_tree_cursor_new(body);
        if (ts_tree_cursor_goto_first_child(&cursor)) {
            do {
                c_process_body_child(ctx, ts_tree_cursor_current_node(&cursor));
            } while (ts_tree_cursor_goto_next_sibling(&cursor));
        }
        ts_tree_cursor_delete(&cursor);
    }

    ctx->current_namespace = saved_ns;
}

// ============================================================================
// Process class/struct: process method bodies
// ============================================================================

static void c_process_class(CLSPContext *ctx, TSNode class_node) {
    const char *saved_ns = ctx->current_namespace;
    ctx->current_namespace = c_restored_namespace(ctx, class_node);
    const char *saved_class = ctx->enclosing_class_qn;
    const char **saved_tpn = ctx->template_param_names;
    const CBMType **saved_tpd = ctx->template_param_defaults;
    int saved_tpc = ctx->template_param_count;

    char *class_name = NULL;
    TSNode name_node = ts_node_child_by_field_name(class_node, "name", 4);
    if (!ts_node_is_null(name_node)) {
        class_name = c_node_text(ctx, name_node);
        if (class_name) {
            const char *class_qn;
            if (ctx->current_namespace) {
                class_qn =
                    cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->current_namespace, class_name);
            } else if (ctx->module_qn) {
                class_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, class_name);
            } else {
                class_qn = class_name;
            }
            ctx->enclosing_class_qn = class_qn;

            // Store template param names on the registered type (for substitution)
            if (ctx->in_template && ctx->template_param_names && ctx->template_param_count > 0) {
                CBMRegisteredType *rt = cbm_registry_type_for_update(ctx->registry_head, class_qn);
                if (rt && !rt->type_param_names) {
                    const char **tpn = (const char **)cbm_arena_alloc(
                        ctx->arena, (ctx->template_param_count + 1) * sizeof(const char *));
                    for (int pi = 0; pi < ctx->template_param_count; pi++)
                        tpn[pi] = ctx->template_param_names[pi];
                    tpn[ctx->template_param_count] = NULL;
                    rt->type_param_names = tpn;
                }
            }
        }
    }

    // CRTP detection: class Derived : Base<Derived>
    // When a base class template argument matches the class name,
    // bind that template parameter to the derived class type.
    if (class_name && ctx->enclosing_class_qn) {
        // Walk base_class_clause children looking for template base classes
        uint32_t cnc = ts_node_named_child_count(class_node);
        for (uint32_t ci = 0; ci < cnc; ci++) {
            TSNode child = ts_node_named_child(class_node, ci);
            if (ts_node_is_null(child))
                continue;
            const char *ck = ts_node_type(child);
            if (strcmp(ck, "base_class_clause") != 0)
                continue;
            // Iterate base specifiers
            uint32_t bnc = ts_node_named_child_count(child);
            for (uint32_t bi = 0; bi < bnc; bi++) {
                TSNode base_spec = ts_node_named_child(child, bi);
                if (ts_node_is_null(base_spec))
                    continue;
                // Look for template_type as base: Base<Derived>
                TSNode type_node = base_spec;
                if (strcmp(ts_node_type(base_spec), "access_specifier") == 0)
                    continue;
                // The base type might be directly a template_type or wrapped
                if (strcmp(ts_node_type(type_node), "template_type") != 0) {
                    // Try walking children for template_type
                    uint32_t snc = ts_node_named_child_count(type_node);
                    bool found = false;
                    for (uint32_t si = 0; si < snc; si++) {
                        TSNode sc = ts_node_named_child(type_node, si);
                        if (strcmp(ts_node_type(sc), "template_type") == 0) {
                            type_node = sc;
                            found = true;
                            break;
                        }
                    }
                    if (!found)
                        continue;
                }
                // type_node is template_type: check arguments for CRTP
                TSNode targs = ts_node_child_by_field_name(type_node, "arguments", 9);
                if (ts_node_is_null(targs))
                    continue;
                // Check each template argument for CRTP pattern
                uint32_t tanc = ts_node_named_child_count(targs);
                for (uint32_t ti = 0; ti < tanc; ti++) {
                    TSNode ta = ts_node_named_child(targs, ti);
                    if (ts_node_is_null(ta))
                        continue;
                    TSNode ta_inner = ta;
                    // type_descriptor wraps the actual type
                    if (strcmp(ts_node_type(ta), "type_descriptor") == 0 &&
                        ts_node_named_child_count(ta) > 0) {
                        ta_inner = ts_node_named_child(ta, 0);
                    }
                    char *arg_text = c_node_text(ctx, ta_inner);
                    if (arg_text && strcmp(arg_text, class_name) == 0) {
                        // CRTP detected! Map template param at position ti to derived class
                        // For now, bind using positional names (T0, T1, ...)
                        // Also check existing template params
                        if (ctx->template_param_names) {
                            for (int pi = 0; pi < ctx->template_param_count; pi++) {
                                if (ctx->template_param_names[pi] && ctx->template_param_defaults &&
                                    !ctx->template_param_defaults[pi]) {
                                    // Bind unbound template param to derived class
                                    // Only bind the first unbound one at position ti
                                    if (pi == (int)ti) {
                                        ctx->template_param_defaults[pi] =
                                            cbm_type_named(ctx->arena, ctx->enclosing_class_qn);
                                        break;
                                    }
                                }
                            }
                        }
                        break; // found CRTP for this base
                    }
                }
            }
            break; // only one base_class_clause
        }
    }

    TSNode body = ts_node_child_by_field_name(class_node, "body", 4);
    if (!ts_node_is_null(body)) {
        // Pre-pass: register method declarations (no body) as methods in registry.
        // This allows template return type substitution for methods like T& value();
        if (ctx->enclosing_class_qn) {
            uint32_t bkn = 0;
            TSNode *bkids = cbm_lsp_collect_children(ctx->arena, body, &bkn);
            for (uint32_t i = 0; i < bkn; i++) {
                TSNode child = bkids[i];
                if (!ts_node_is_named(child))
                    continue;
                const char *ck = ts_node_type(child);
                // field_declaration, declaration, or function_definition = method
                if (strcmp(ck, "field_declaration") != 0 && strcmp(ck, "declaration") != 0 &&
                    strcmp(ck, "function_definition") != 0)
                    continue;
                // Parse return type from type specifier
                const CBMType *ret_type = c_parse_declaration_type(ctx, child);
                // Walk declarator chain to find function_declarator + method name
                uint32_t dnc = ts_node_named_child_count(child);
                for (uint32_t di = 0; di < dnc; di++) {
                    TSNode decl = ts_node_named_child(child, di);
                    // Navigate through reference_declarator, pointer_declarator to
                    // function_declarator
                    TSNode cur = decl;
                    const CBMType *actual_ret = ret_type;
                    for (int depth = 0; depth < 5 && !ts_node_is_null(cur); depth++) {
                        const char *dk = ts_node_type(cur);
                        if (strcmp(dk, "function_declarator") == 0) {
                            // Found method declaration — extract name
                            TSNode name_node = ts_node_child_by_field_name(cur, "declarator", 10);
                            if (ts_node_is_null(name_node))
                                break;
                            char *method_name = NULL;
                            const char *nk = ts_node_type(name_node);
                            if (strcmp(nk, "field_identifier") == 0 ||
                                strcmp(nk, "identifier") == 0) {
                                method_name = c_node_text(ctx, name_node);
                            } else if (strcmp(nk, "destructor_name") == 0 ||
                                       strcmp(nk, "operator_name") == 0) {
                                method_name = c_node_text(ctx, name_node);
                            }
                            if (!method_name || !method_name[0])
                                break;
                            const char *method_qn = cbm_arena_sprintf(
                                ctx->arena, "%s.%s", ctx->enclosing_class_qn, method_name);
                            // Check if already registered — if so, upgrade return type
                            // if pre-pass has a more specific type (e.g., TEMPLATE vs NAMED)
                            // Check both full QN and short QN (extract_defs may use shorter)
                            const CBMRegisteredFunc *existing = cbm_registry_lookup_method(
                                ctx->registry, ctx->enclosing_class_qn, method_name);
                            if (!existing && ctx->module_qn) {
                                // Try without module prefix: "test.main.std.X" -> "std.X"
                                const char *class_qn = ctx->enclosing_class_qn;
                                size_t mod_len = strlen(ctx->module_qn);
                                if (strncmp(class_qn, ctx->module_qn, mod_len) == 0 &&
                                    class_qn[mod_len] == '.') {
                                    existing = cbm_registry_lookup_method(
                                        ctx->registry, class_qn + mod_len + 1, method_name);
                                }
                            }
                            if (existing) {
                                // Upgrade: if existing return type is NAMED but we have
                                // TEMPLATE/TYPE_PARAM/POINTER(TYPE_PARAM), update in-place
                                bool should_upgrade = false;
                                if (existing->signature &&
                                    existing->signature->kind == CBM_TYPE_FUNC &&
                                    existing->signature->data.func.return_types &&
                                    existing->signature->data.func.return_types[0]) {
                                    int ek = existing->signature->data.func.return_types[0]->kind;
                                    int nk2 = actual_ret ? actual_ret->kind : CBM_TYPE_UNKNOWN;
                                    // Upgrade if existing is NAMED and new is more specific
                                    if (ek == CBM_TYPE_NAMED &&
                                        (nk2 == CBM_TYPE_TEMPLATE || nk2 == CBM_TYPE_TYPE_PARAM ||
                                         nk2 == CBM_TYPE_POINTER || nk2 == CBM_TYPE_REFERENCE))
                                        should_upgrade = true;
                                }
                                if (should_upgrade) {
                                    /* Refine the return type on the HEAD copy only
                                     * (copy-on-write). `existing` may live in the
                                     * sealed shared base; writing a scratch-arena
                                     * signature into it was read by other workers
                                     * after this file's arena died (ASan heap-use-
                                     * after-free in c_adl_resolve on dotnet/runtime,
                                     * 2026-09-14). NULL = the head is sealed too:
                                     * skip the refinement. */
                                    CBMRegisteredFunc *mut = cbm_registry_func_for_update(
                                        ctx->registry_head, existing->qualified_name);
                                    if (mut) {
                                        const CBMType **new_rets =
                                            (const CBMType **)cbm_arena_alloc(
                                                ctx->arena, 2 * sizeof(const CBMType *));
                                        new_rets[0] = actual_ret;
                                        new_rets[1] = NULL;
                                        mut->signature = cbm_type_func_replace_returns(
                                            ctx->arena, mut->signature, new_rets);
                                    }
                                }
                                break;
                            }
                            // Build return type with ref/ptr wrapping
                            const CBMType **rets = (const CBMType **)cbm_arena_alloc(
                                ctx->arena, 2 * sizeof(const CBMType *));
                            rets[0] = actual_ret;
                            rets[1] = NULL;
                            CBMRegisteredFunc rf;
                            memset(&rf, 0, sizeof(rf));
                            rf.qualified_name = method_qn;
                            rf.short_name = method_name;
                            rf.receiver_type = ctx->enclosing_class_qn;
                            rf.signature = cbm_type_func(ctx->arena, NULL, NULL, rets);
                            rf.min_params = -1;
                            cbm_registry_add_func(ctx->registry_head, rf);
                            break;
                        } else if (strcmp(dk, "reference_declarator") == 0) {
                            actual_ret = cbm_type_reference(ctx->arena, actual_ret);
                            cur = ts_node_named_child_count(cur) > 0 ? ts_node_named_child(cur, 0)
                                                                     : (TSNode){0};
                        } else if (strcmp(dk, "pointer_declarator") == 0) {
                            actual_ret = cbm_type_pointer(ctx->arena, actual_ret);
                            cur = ts_node_named_child_count(cur) > 0 ? ts_node_named_child(cur, 0)
                                                                     : (TSNode){0};
                        } else {
                            break;
                        }
                    }
                }
            }
        }

        uint32_t bkn = 0;
        TSNode *bkids = cbm_lsp_collect_children(ctx->arena, body, &bkn);
        for (uint32_t i = 0; i < bkn; i++) {
            TSNode child = bkids[i];
            if (!ts_node_is_named(child))
                continue;
            c_process_body_child(ctx, child);
        }
    }

    ctx->current_namespace = saved_ns;
    ctx->enclosing_class_qn = saved_class;
    ctx->template_param_names = saved_tpn;
    ctx->template_param_defaults = saved_tpd;
    ctx->template_param_count = saved_tpc;
}

// Need forward declaration since c_process_namespace and c_process_class reference each other
// Already defined above via forward declaration pattern — both reference c_resolve_calls_in_node

// ============================================================================
// Process file: top-level walk
// ============================================================================

/* Pass 1 for one file-scope item: bind using declarations, typedefs and global
 * variables before any function body is walked. Preprocessor branches and
 * `extern "C"` blocks are descended: everything in a header sits inside its
 * include guard, and a global behind an `#ifdef` is a global. */
static void c_bind_file_scope_item(CLSPContext *ctx, TSNode item, int depth) {
    const char *ck = ts_node_type(item);
    if (strcmp(ck, "using_declaration") == 0 || strcmp(ck, "alias_declaration") == 0 ||
        strcmp(ck, "type_definition") == 0 || strcmp(ck, "namespace_alias_definition") == 0 ||
        strcmp(ck, "declaration") == 0) {
        c_process_statement(ctx, item);
    } else if (strcmp(ck, "template_declaration") == 0) {
        // template<class T> using Vec = std::vector<T>;
        // Unwrap template_declaration to process inner alias/typedef
        uint32_t tnc = ts_node_named_child_count(item);
        for (uint32_t ti = 0; ti < tnc; ti++) {
            TSNode inner = ts_node_named_child(item, ti);
            const char *ik = ts_node_type(inner);
            if (strcmp(ik, "alias_declaration") == 0 || strcmp(ik, "type_definition") == 0) {
                c_process_statement(ctx, inner);
            }
        }
    } else if (c_is_body_container(ck) && depth < C_LSP_MAX_WALK_DEPTH) {
        // Cursor walk (O(n)): an include guard holds the whole header.
        TSTreeCursor cursor = ts_tree_cursor_new(item);
        if (ts_tree_cursor_goto_first_child(&cursor)) {
            do {
                TSNode inner = ts_tree_cursor_current_node(&cursor);
                if (ts_node_is_named(inner))
                    c_bind_file_scope_item(ctx, inner, depth + 1);
            } while (ts_tree_cursor_goto_next_sibling(&cursor));
        }
        ts_tree_cursor_delete(&cursor);
    }
}

void c_lsp_process_file(CLSPContext *ctx, TSNode root) {
    if (ts_node_is_null(root))
        return;

    int resolved_before = ctx->resolved_calls ? ctx->resolved_calls->count : 0;
    // Collect top-level children once (O(n)); both passes reuse the array.
    // Indexing ts_node_child(root,i) per iteration is O(i) → O(n²) on a wide root.
    uint32_t kn = 0;
    TSNode *kids = cbm_lsp_collect_children(ctx->arena, root, &kn);
    TSNode child; // Hoisted: prevents ASan stack-use-after-scope between passes

    // Pass 1: process using declarations and global variables
    ctx->prescanning_file_scope = true;
    for (uint32_t i = 0; i < kn && !ctx->eval_failure; i++) {
        child = kids[i];
        c_bind_file_scope_item(ctx, child, 0);
    }
    ctx->prescanning_file_scope = false;

    // Pass 2: process functions, namespaces, classes, templates
    for (uint32_t i = 0; i < kn && !ctx->eval_failure; i++) {
        child = kids[i];
        c_process_body_child(ctx, child);
    }

    // Release the per-file negative-lookup memo (malloc-owned; only allocated in
    // shared-registry mode). No-op when it was never populated.
    c_neg_memo_free(ctx);
    if (ctx->eval_failure && ctx->resolved_calls)
        ctx->resolved_calls->count = resolved_before;
}

// ============================================================================
// Parse C/C++ return type text into CBMType (for cross-file defs)
// ============================================================================

static const CBMType *c_parse_return_type_text(CBMArena *a, const char *text,
                                               const char *module_qn) {
    if (!text || !text[0])
        return cbm_type_unknown();

    // Skip const/volatile qualifiers and the elaborated-type keyword: a member
    // declared `struct Ops *ops;` has the type text `struct Ops`, and the
    // struct is registered as `Ops`.
    static const char *const skipped[] = {"const ", "volatile ", "struct ", "union ", "enum "};
    for (bool again = true; again;) {
        again = false;
        for (size_t k = 0; k < sizeof(skipped) / sizeof(skipped[0]); k++) {
            size_t klen = strlen(skipped[k]);
            if (strncmp(text, skipped[k], klen) == 0) {
                text += klen;
                again = true;
            }
        }
    }

    // Pointer to function, the way the extractor spells the type of an inline
    // pointer-to-function member: `ret (*)(params)`, `ret (*[4])(params)`. A
    // call through it yields `ret`.
    size_t len = strlen(text);
    const char *fp_open = strstr(text, "(*");
    if (fp_open && fp_open > text && len > 0 && text[len - 1] == ')' &&
        strncmp(text, "decltype(", 9) != 0) {
        char *ret_text = cbm_arena_strndup(a, text, (size_t)(fp_open - text));
        size_t rlen = ret_text ? strlen(ret_text) : 0;
        while (rlen > 0 && ret_text[rlen - 1] == ' ')
            ret_text[--rlen] = '\0';
        const CBMType *rets[2] = {
            rlen > 0 ? c_parse_return_type_text(a, ret_text, module_qn) : cbm_type_unknown(), NULL};
        return cbm_type_func(a, NULL, NULL, rets);
    }

    // A qualifier on the outermost pointer level (`char *const`) says nothing
    // about the type's shape.
    static const char *const trailing[] = {"const", "volatile", "restrict", "__restrict"};
    for (size_t k = 0; k < sizeof(trailing) / sizeof(trailing[0]); k++) {
        size_t klen = strlen(trailing[k]);
        if (len > klen && strcmp(text + len - klen, trailing[k]) == 0 &&
            (text[len - klen - 1] == '*' || text[len - klen - 1] == ' ')) {
            char *inner = cbm_arena_strndup(a, text, len - klen);
            size_t ilen = inner ? strlen(inner) : 0;
            while (ilen > 0 && inner[ilen - 1] == ' ')
                inner[--ilen] = '\0';
            return c_parse_return_type_text(a, inner, module_qn);
        }
    }

    // Array member (`int [8]`, `char *[4]`): indexing it yields the element.
    if (len > 0 && text[len - 1] == ']') {
        const char *open = strrchr(text, '[');
        if (open && open > text) {
            char *inner = cbm_arena_strndup(a, text, (size_t)(open - text));
            size_t ilen = inner ? strlen(inner) : 0;
            while (ilen > 0 && inner[ilen - 1] == ' ')
                inner[--ilen] = '\0';
            return cbm_type_slice(a, c_parse_return_type_text(a, inner, module_qn));
        }
    }

    // Pointer
    if (len > 0 && text[len - 1] == '*') {
        char *inner = cbm_arena_strndup(a, text, len - 1);
        // Trim trailing space
        size_t ilen = strlen(inner);
        while (ilen > 0 && inner[ilen - 1] == ' ')
            inner[--ilen] = '\0';
        return cbm_type_pointer(a, c_parse_return_type_text(a, inner, module_qn));
    }

    // Reference
    if (len > 0 && text[len - 1] == '&') {
        char *inner = cbm_arena_strndup(a, text, len - 1);
        size_t ilen = strlen(inner);
        while (ilen > 0 && inner[ilen - 1] == ' ')
            inner[--ilen] = '\0';
        // Check for rvalue ref
        if (ilen > 0 && inner[ilen - 1] == '&') {
            inner[ilen - 1] = '\0';
            while (ilen > 1 && inner[ilen - 2] == ' ')
                inner[--ilen - 1] = '\0';
            return cbm_type_rvalue_ref(a, c_parse_return_type_text(a, inner, module_qn));
        }
        return cbm_type_reference(a, c_parse_return_type_text(a, inner, module_qn));
    }

    // decltype(expr) — extract the type from the expression
    if (strncmp(text, "decltype(", 9) == 0 && len > 10 && text[len - 1] == ')') {
        char *inner = cbm_arena_strndup(a, text + 9, len - 10);
        size_t ilen = strlen(inner);
        // decltype(auto) — auto deduction, can't resolve statically
        if (strcmp(inner, "auto") == 0)
            return cbm_type_unknown();
        // decltype(TypeName()) — constructor call → type is TypeName
        if (ilen >= 2 && inner[ilen - 1] == ')' && inner[ilen - 2] == '(') {
            inner[ilen - 2] = '\0';
            return c_parse_return_type_text(a, inner, module_qn);
        }
        // decltype(expr) — try to interpret as type name (covers decltype(x) where x is a type)
        return c_parse_return_type_text(a, inner, module_qn);
    }

    // Builtins
    if (is_c_builtin_type(text))
        return cbm_type_builtin(a, text);

    // Template type parameters: only T, U, V, K, W (common conventions) or T1-T9.
    // Do NOT treat all single uppercase letters as type params — A, B, C, etc.
    // are legitimate class names (especially in C++ code with short names).
    if (len == 1 &&
        (text[0] == 'T' || text[0] == 'U' || text[0] == 'V' || text[0] == 'K' || text[0] == 'W')) {
        return cbm_type_type_param(a, text);
    }
    if (len == 2 && text[0] == 'T' && text[1] >= '1' && text[1] <= '9') {
        return cbm_type_type_param(a, text);
    }

    // Template type: Name<Arg1, Arg2, ...>
    {
        const char *angle = strchr(text, '<');
        if (angle && len > 0 && text[len - 1] == '>') {
            // Extract template name
            size_t name_len = (size_t)(angle - text);
            char *tmpl_name = cbm_arena_strndup(a, text, name_len);
            while (name_len > 0 && tmpl_name[name_len - 1] == ' ')
                tmpl_name[--name_len] = '\0';
            // Replace :: with .
            for (char *p = tmpl_name; *p; p++) {
                if (p[0] == ':' && p[1] == ':') {
                    p[0] = '.';
                    memmove(p + 1, p + 2, strlen(p + 2) + 1);
                }
            }

            // Extract args between < and >
            const char *args_start = angle + 1;
            size_t args_len = (size_t)((text + len - 1) - args_start);
            char *args_text = cbm_arena_strndup(a, args_start, args_len);

            // Split by comma at nesting depth 0
            const CBMType *arg_types[16];
            int arg_count = 0;
            int depth = 0;
            const char *arg_begin = args_text;
            for (const char *p = args_text;; p++) {
                if (*p == '<')
                    depth++;
                else if (*p == '>')
                    depth--;
                if ((*p == ',' && depth == 0) || *p == '\0') {
                    if (arg_count < 16) {
                        size_t alen = (size_t)(p - arg_begin);
                        char *arg = cbm_arena_strndup(a, arg_begin, alen);
                        // Trim whitespace
                        while (*arg == ' ')
                            arg++;
                        size_t al = strlen(arg);
                        while (al > 0 && arg[al - 1] == ' ')
                            arg[--al] = '\0';
                        if (arg[0]) {
                            arg_types[arg_count++] = c_parse_return_type_text(a, arg, module_qn);
                        }
                    }
                    if (*p == '\0')
                        break;
                    arg_begin = p + 1;
                }
            }

            // Qualify with module if unqualified
            const char *qname = tmpl_name;
            if (!strchr(tmpl_name, '.') && module_qn && module_qn[0]) {
                qname = cbm_arena_sprintf(a, "%s.%s", module_qn, tmpl_name);
            }
            return cbm_type_template(a, qname, arg_types, arg_count);
        }
    }

    // Qualified name (has ::)
    if (strstr(text, "::")) {
        // Replace :: with .
        char *qn = cbm_arena_strdup(a, text);
        for (char *p = qn; *p; p++) {
            if (p[0] == ':' && p[1] == ':') {
                p[0] = '.';
                memmove(p + 1, p + 2, strlen(p + 2) + 1);
            }
        }
        return cbm_type_named(a, qn);
    }

    // Named type: qualify with module
    if (module_qn && module_qn[0]) {
        return cbm_type_named(a, cbm_arena_sprintf(a, "%s.%s", module_qn, text));
    }
    return cbm_type_named(a, text);
}

/* Materialize the extractor's counted, positional parameter-type carrier.
 * A NULL slot is meaningful (unknown), so never scan for a NULL terminator
 * before `count` and never leave an interior hole in the CBMType array. */
static const CBMType **c_parse_signature_param_types(CBMArena *arena, const char **type_texts,
                                                     int count, const char *module_qn) {
    if (!arena || count <= 0)
        return NULL;
    const CBMType **types =
        (const CBMType **)cbm_arena_alloc(arena, (size_t)(count + 1) * sizeof(const CBMType *));
    if (!types)
        return NULL;
    for (int i = 0; i < count; i++) {
        const char *text = type_texts ? type_texts[i] : NULL;
        const CBMType *type = NULL;
        if (text && text[0] && !(text[0] == '?' && text[1] == '\0')) {
            type = c_parse_return_type_text(arena, text, module_qn);
        }
        types[i] = type ? type : cbm_type_unknown();
    }
    types[count] = NULL;
    return types;
}

// ============================================================================
// Entry point: single-file LSP
// ============================================================================

/* Both walks visit C calls in source order. Keep the arguments and branch
 * information of a parenthesized candidate only at a proven invocation. */
static void c_keep_proved_wrapped_calls(CBMFileResult *result, CBMSourceOrigin origin) {
    int out = 0;
    int ri = 0;
    for (int i = 0; i < result->calls.count; i++) {
        CBMCall *call = &result->calls.items[i];
        if (call->requires_lsp_resolution && call->source_origin == origin) {
            while (ri < result->resolved_calls.count) {
                const CBMResolvedCall *row = &result->resolved_calls.items[ri];
                if (row->source_origin == origin && row->kind == CBM_RESOLVED_INVOCATION &&
                    row->site_start_byte >= call->site_start_byte) {
                    break;
                }
                ri++;
            }
            if (ri == result->resolved_calls.count ||
                result->resolved_calls.items[ri].site_start_byte != call->site_start_byte ||
                result->resolved_calls.items[ri].site_end_byte != call->site_end_byte) {
                continue;
            }
        }
        if (out != i) {
            result->calls.items[out] = *call;
        }
        out++;
    }
    result->calls.count = out;
}

static void c_rewrite_proved_destructor_candidates(CBMFileResult *result) {
    if (!result) {
        return;
    }
    for (int ci = 0; ci < result->calls.count; ci++) {
        CBMCall *call = &result->calls.items[ci];
        if (!call->requires_lsp_resolution || !call->callee_name ||
            strcmp(call->callee_name, "~") != 0 || call->site_end_byte <= call->site_start_byte) {
            continue;
        }
        for (int ri = 0; ri < result->resolved_calls.count; ri++) {
            const CBMResolvedCall *resolved = &result->resolved_calls.items[ri];
            if (!resolved->strategy || strcmp(resolved->strategy, "lsp_destructor") != 0 ||
                !resolved->callee_qn || !resolved->caller_qn || !call->enclosing_func_qn ||
                strcmp(resolved->caller_qn, call->enclosing_func_qn) != 0 ||
                resolved->site_start_byte != call->site_start_byte ||
                resolved->site_end_byte != call->site_end_byte ||
                resolved->source_origin != call->source_origin) {
                continue;
            }
            const char *leaf = strrchr(resolved->callee_qn, '.');
            leaf = leaf ? leaf + 1 : resolved->callee_qn;
            if (leaf[0] == '~' && leaf[1]) {
                call->callee_name = leaf;
            }
            break;
        }
    }
}

/* Every configured owner must have been visited in this exact raw tree.
 * A stale/mismatched cached tree cannot quietly fall back to bare macro QNs. */
static bool c_test_owners_complete(const CLSPContext *ctx) {
    if (ctx->test_owner_error) return false;
    if (!ctx->test_definition_owners ||
        !ctx->test_definition_owners->has_test_definition_owners) return true;
    int expected = 0;
    for (int i = 0; i < ctx->test_definition_owners->defs.count; i++)
        if (ctx->test_definition_owners->defs.items[i].test_role != CBM_TEST_ROLE_NONE) expected++;
    return expected == ctx->test_owner_seen_count;
}

/* QN -> index of its FIRST registration in reg->types, for the single-file
 * registration loop below (#1527). That loop asked "is this type registered
 * yet, and where?" by scanning every registered type per Field and per
 * Method -- O(defs x types) before the registry was indexed. Tracking the
 * first index as types are added answers the same question in O(1); the
 * types array may be reallocated as it grows, so indices, not pointers. */
typedef struct {
    const char **qn; /* NULL = empty slot */
    int *first;
    int cap; /* power of two, or 0 when unavailable */
    int count;
} CTypeFirstIndex;

static uint32_t c_type_first_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

/* Slot holding qn, or the empty slot where it belongs. */
static int c_type_first_slot(const CTypeFirstIndex *ix, const char *qn) {
    uint32_t mask = (uint32_t)ix->cap - 1;
    uint32_t i = c_type_first_hash(qn) & mask;
    while (ix->qn[i] && strcmp(ix->qn[i], qn) != 0) {
        CBM_LSP_WORK(1);
        i = (i + 1) & mask;
    }
    return (int)i;
}

static bool c_type_first_alloc(CTypeFirstIndex *ix, CBMArena *arena, int cap) {
    const char **qn = (const char **)cbm_arena_alloc(arena, (size_t)cap * sizeof(*qn));
    int *first = (int *)cbm_arena_alloc(arena, (size_t)cap * sizeof(*first));
    if (!qn || !first) {
        return false;
    }
    memset(qn, 0, (size_t)cap * sizeof(*qn));
    ix->qn = qn;
    ix->first = first;
    ix->cap = cap;
    ix->count = 0;
    return true;
}

/* Record reg->types[idx]; an existing QN keeps its first index. On OOM the
 * index turns itself off (cap 0) and callers fall back to the scan. */
static void c_type_first_note(CTypeFirstIndex *ix, CBMArena *arena, const CBMTypeRegistry *reg,
                              int idx) {
    const char *qn = reg->types[idx].qualified_name;
    if (ix->cap == 0 || !qn) {
        return;
    }
    if ((ix->count + 1) * 2 > ix->cap) {
        CTypeFirstIndex grown = {0};
        if (!c_type_first_alloc(&grown, arena, ix->cap * 2)) {
            ix->cap = 0;
            return;
        }
        for (int i = 0; i < ix->cap; i++) {
            if (ix->qn[i]) {
                int s = c_type_first_slot(&grown, ix->qn[i]);
                grown.qn[s] = ix->qn[i];
                grown.first[s] = ix->first[i];
                grown.count++;
            }
        }
        *ix = grown;
    }
    int s = c_type_first_slot(ix, qn);
    if (!ix->qn[s]) {
        ix->qn[s] = qn;
        ix->first[s] = idx;
        ix->count++;
    }
}

/* Index of the first registered type named qn, or -1. Same answer as the
 * linear scan it replaces (which also serves as the OOM fallback). */
static int c_type_first_find(const CTypeFirstIndex *ix, const CBMTypeRegistry *reg,
                             const char *qn) {
    if (ix->cap > 0) {
        int s = c_type_first_slot(ix, qn);
        return ix->qn[s] ? ix->first[s] : -1;
    }
    for (int ri = 0; ri < reg->type_count; ri++) {
        CBM_LSP_WORK(1);
        if (strcmp(reg->types[ri].qualified_name, qn) == 0) {
            return ri;
        }
    }
    return -1;
}

/* cbm_registry_add_type plus the first-index bookkeeping. */
static void c_add_type_indexed(CBMTypeRegistry *reg, CTypeFirstIndex *ix, CBMArena *arena,
                               CBMRegisteredType rt) {
    int before = reg->type_count;
    cbm_registry_add_type(reg, rt);
    if (reg->type_count > before) {
        c_type_first_note(ix, arena, reg, before);
    }
}

/* A supplied TSNode has no authenticated source-byte provenance. Configured
 * owners require a fresh parse of the verified source buffer. */
static TSTree *c_parse_owner_tree(const char *source, int source_len, bool cpp_mode,
                                  const CBMFileResult *test_owners) {
    TSParser *parser = ts_parser_new();
    if (!parser)
        return NULL;
    const TSLanguage *lang = cpp_mode ? tree_sitter_cpp() : tree_sitter_c();
    TSTree *tree = NULL;
    if (ts_parser_set_language(parser, lang))
        tree = cbm_parse_c_owner_source(parser, source, source_len, test_owners);
    ts_parser_delete(parser);
    return tree;
}

static const char **c_file_embedded_types(CBMArena *arena, const char **bases,
                                          const char *module_qn) {
    if (!bases || !bases[0])
        return NULL;
    int count = 0;
    while (bases[count])
        count++;
    const char **embedded = cbm_arena_alloc(arena, (count + 1) * sizeof(*embedded));
    if (!embedded)
        return NULL;
    for (int i = 0; i < count; i++) {
        const char *base = bases[i];
        embedded[i] = strchr(base, '.') || strstr(base, "::")
                          ? base
                          : cbm_arena_sprintf(arena, "%s.%s", module_qn, base);
    }
    embedded[count] = NULL;
    return embedded;
}

static void c_register_file_field(CBMTypeRegistry *reg, const CTypeFirstIndex *first_ix,
                                  const CBMDefinition *d, const char *module_qn) {
    int parent_idx = c_type_first_find(first_ix, reg, d->parent_class);
    if (parent_idx < 0)
        return;
    CBMRegisteredType *parent = &reg->types[parent_idx];
    int count = 0;
    while (parent->field_names && parent->field_names[count])
        count++;

    const char **names = cbm_arena_alloc(reg->arena, (count + 2) * sizeof(*names));
    const CBMType **types = cbm_arena_alloc(reg->arena, (count + 2) * sizeof(*types));
    if (!names || !types)
        return;
    for (int i = 0; i < count; i++) {
        names[i] = parent->field_names[i];
        types[i] = parent->field_types ? parent->field_types[i] : NULL;
    }
    names[count] = d->name;
    types[count] = c_parse_return_type_text(reg->arena, d->return_type, module_qn);
    names[count + 1] = NULL;
    types[count + 1] = NULL;
    parent->field_names = names;
    parent->field_types = types;
}

static const CBMType **c_file_return_types(CBMArena *arena, const CBMDefinition *d,
                                           const char *module_qn) {
    /* Cleaned return_types may have lost template arguments. Prefer the raw return type. */
    const char *raw[] = {d->return_type, NULL};
    const char *const *texts = d->return_type && d->return_type[0] ? raw : d->return_types;
    if (!texts || !texts[0])
        return NULL;
    int count = 0;
    while (texts[count])
        count++;
    const CBMType **types = cbm_arena_alloc(arena, (count + 1) * sizeof(*types));
    if (!types)
        return NULL;
    for (int i = 0; i < count; i++)
        types[i] = c_parse_return_type_text(arena, texts[i], module_qn);
    types[count] = NULL;
    return types;
}

static void c_register_file_function(CBMTypeRegistry *reg, CTypeFirstIndex *first_ix,
                                     CBMArena *idx_arena, const CBMDefinition *d,
                                     const char *module_qn) {
    const CBMType **returns = c_file_return_types(reg->arena, d, module_qn);
    const CBMType **params = c_parse_signature_param_types(reg->arena, d->signature_param_types,
                                                           d->signature_param_count, module_qn);
    CBMRegisteredFunc fn = {
        .qualified_name = d->qualified_name,
        .short_name = d->name,
        .min_params = -1,
        .signature = cbm_type_func(reg->arena, NULL, params, returns),
    };
    if (strcmp(d->label, "Method") == 0 && d->parent_class) {
        fn.receiver_type = d->parent_class;
        if (c_type_first_find(first_ix, reg, d->parent_class) < 0) {
            const char *dot = strrchr(d->parent_class, '.');
            CBMRegisteredType type = {
                .qualified_name = d->parent_class,
                .short_name = dot ? dot + 1 : d->parent_class,
            };
            c_add_type_indexed(reg, first_ix, idx_arena, type);
        }
    }
    int type_param_count = 0;
    fn.type_param_names = (const char **)cbm_str_split(
        reg->arena, d->type_facts ? d->type_facts->type_params : NULL, '|', &type_param_count);
    cbm_registry_add_func(reg, fn);
}

static void c_register_file_definitions(CBMTypeRegistry *reg, CBMArena *idx_arena,
                                        const CBMFileResult *result) {
    CTypeFirstIndex first_ix = {0};
    if (c_type_first_alloc(&first_ix, idx_arena, 256)) {
        for (int i = 0; i < reg->type_count; i++)
            c_type_first_note(&first_ix, idx_arena, reg, i);
    }

    const char *module_qn = result->module_qn;
    for (int i = 0; i < result->defs.count; i++) {
        const CBMDefinition *d = &result->defs.items[i];
        if (!d->qualified_name || !d->name || !d->label || d->c_inactive_definition)
            continue;

        if (strcmp(d->label, "Class") == 0 || strcmp(d->label, "Type") == 0) {
            CBMRegisteredType type = {
                .qualified_name = d->qualified_name,
                .short_name = d->name,
                .embedded_types = c_file_embedded_types(reg->arena, d->base_classes, module_qn),
            };
            c_add_type_indexed(reg, &first_ix, idx_arena, type);
        } else if (strcmp(d->label, "Field") == 0 && d->parent_class && d->return_type) {
            c_register_file_field(reg, &first_ix, d, module_qn);
        } else if (strcmp(d->label, "Function") == 0 || strcmp(d->label, "Method") == 0) {
            c_register_file_function(reg, &first_ix, idx_arena, d, module_qn);
        }
    }
}

static bool c_lsp_file_run(CBMArena *arena, CBMFileResult *result, const char *source,
                           int source_len, TSNode root, bool cpp_mode,
                           CBMSourceOrigin source_origin, const CBMFileResult *test_owners,
                           const CBMTestSpanMap *pp_test_spans);

void cbm_run_c_lsp(CBMArena *arena, CBMFileResult *result, const char *source, int source_len,
                   TSNode root, bool cpp_mode, CBMSourceOrigin source_origin,
                   const CBMTestSpanMap *pp_test_spans) {
    (void)c_lsp_file_run(arena, result, source, source_len, root, cpp_mode, source_origin, NULL,
                         pp_test_spans);
}

bool cbm_run_c_lsp_with_test_owners(CBMArena *arena, CBMFileResult *result, const char *source,
                                    int source_len, TSNode root, bool cpp_mode,
                                    CBMSourceOrigin source_origin,
                                    const CBMFileResult *test_owners) {
    return c_lsp_file_run(arena, result, source, source_len, root, cpp_mode, source_origin,
                          test_owners, NULL);
}

static bool c_lsp_file_run(CBMArena *arena, CBMFileResult *result, const char *source,
                           int source_len, TSNode root, bool cpp_mode,
                           CBMSourceOrigin source_origin, const CBMFileResult *test_owners,
                           const CBMTestSpanMap *pp_test_spans) {
    if ((test_owners && test_owners->has_test_definition_owners &&
         source_origin != CBM_SOURCE_ORIGIN_RAW) ||
        !cbm_test_definition_owners_match(test_owners, source, source_len, cpp_mode,
                                          result->module_qn))
        return false;

    /* An earlier walk of this file stopped on a memo or depth failure
     * (#1527) and is not repeated. The failure is already reported through
     * lsp_skipped, which the pipeline treats as unverifiable owners for a
     * file with configured owners. */
    if (result->lsp_skipped)
        return true;

    TSTree *owner_tree = NULL;
    if (test_owners && test_owners->has_test_definition_owners) {
        owner_tree = c_parse_owner_tree(source, source_len, cpp_mode, test_owners);
        if (!owner_tree)
            return false;
        root = ts_tree_root_node(owner_tree);
    }

    CBMTypeRegistry reg;
    cbm_registry_init(&reg, arena);

    // Register stdlib
    cbm_c_stdlib_register(&reg, arena);
    if (cpp_mode)
        cbm_cpp_stdlib_register(&reg, arena);

    const char *module_qn = result->module_qn;

    /* Scratch for the registration index and the registry's hash index; both
     * die with this call (quadratic-pattern #6: never per-file index memory in
     * a longer-lived arena). */
    CBMArena idx_arena;
    cbm_arena_init(&idx_arena);
    c_register_file_definitions(&reg, &idx_arena, result);

    /* Hash-index the registry before the walk (#1527): unindexed, every
     * resolver lookup scanned the stdlib plus all of this file's definitions,
     * O(calls x defs) per file. First-registered chains keep each duplicated
     * name resolving to the entry the scan returned; resolver additions after
     * this point stay visible through the registry's tail scan. */
    reg.index_first_registered = true;
    cbm_registry_finalize_into(&reg, &idx_arena);

    // Initialize context and run
    CLSPContext ctx;
    c_lsp_init(&ctx, arena, source, source_len, &reg, module_qn, cpp_mode, &result->resolved_calls);
    ctx.source_origin = source_origin;
    ctx.test_definition_owners = test_owners;
    ctx.test_macro_names = cpp_mode && result->cpp_test_macro_names;
    ctx.pp_test_spans = pp_test_spans;
    c_memo_test_stage(&ctx,
                      source_origin == CBM_SOURCE_ORIGIN_PREPROCESSED ? "preprocessed" : "raw");

    c_lsp_process_file(&ctx, root);
    bool owners_complete;
    if (ctx.eval_failure) {
        /* The walk stopped early and dropped its output (#1527). The failure
         * is reported through lsp_skipped, which the pipeline already treats
         * as unverifiable owners for a file with configured owners; an
         * owner error found before the stop is still returned. */
        cbm_c_lsp_record_failure(result, ctx.eval_failure);
        owners_complete = !ctx.test_owner_error;
    } else {
        if (cpp_mode) {
            c_rewrite_proved_destructor_candidates(result);
        } else {
            c_keep_proved_wrapped_calls(result, source_origin);
        }
        owners_complete = c_test_owners_complete(&ctx);
    }
    cbm_arena_destroy(&idx_arena);
    if (owner_tree)
        ts_tree_delete(owner_tree);
    return owners_complete;
}

// ============================================================================
// Entry point: cross-file LSP
// ============================================================================

/* Register one batch of CBMLSPDef[] into a registry. Shared by the
 * per-file cross-LSP path and the Tier 2 pre-built registry builder.
 * Reads field/return/embedded info from the def strings (def-driven —
 * no per-file AST mutation), so the same defs always yield the same
 * registry entries regardless of which file is being processed. */
static void c_register_lsp_defs(CBMArena *arena, CBMTypeRegistry *reg, const char *module_qn,
                                CBMLSPDef *defs, int def_count) {
    for (int i = 0; i < def_count; i++) {
        CBMLSPDef *d = &defs[i];
        if (!d->qualified_name || !d->short_name)
            continue;

        if (d->label && (strcmp(d->label, "Class") == 0 || strcmp(d->label, "Type") == 0 ||
                         strcmp(d->label, "Interface") == 0)) {
            CBMRegisteredType rt;
            memset(&rt, 0, sizeof(rt));
            rt.qualified_name = d->qualified_name; /* borrowed — d outlives this call */
            rt.short_name = d->short_name;
            rt.is_interface = d->is_interface;

            // Embedded/base types
            if (d->embedded_types) {
                // Parse "|"-separated list
                const char *src = d->embedded_types;
                const char *embeds[32];
                int embed_count = 0;
                while (*src && embed_count < 31) {
                    const char *sep = strchr(src, '|');
                    if (sep) {
                        embeds[embed_count++] = cbm_arena_strndup(arena, src, sep - src);
                        src = sep + 1;
                    } else {
                        embeds[embed_count++] = cbm_arena_strdup(arena, src);
                        break;
                    }
                }
                if (embed_count > 0) {
                    const char **arr = (const char **)cbm_arena_alloc(
                        arena, (embed_count + 1) * sizeof(const char *));
                    for (int j = 0; j < embed_count; j++)
                        arr[j] = embeds[j];
                    arr[embed_count] = NULL;
                    rt.embedded_types = arr;
                }
            }

            // Field defs. Sized from the list itself: a fixed cap here would
            // silently drop the later fields of a large struct, and with them
            // every member-access edge onto those fields.
            if (d->field_defs) {
                int fcap = 1;
                for (const char *c = d->field_defs; *c; c++) {
                    if (*c == '|')
                        fcap++;
                }
                const char **fnarr =
                    (const char **)cbm_arena_alloc(arena, (fcap + 1) * sizeof(const char *));
                const CBMType **ftarr =
                    (const CBMType **)cbm_arena_alloc(arena, (fcap + 1) * sizeof(const CBMType *));
                const char *fsrc = d->field_defs;
                int fcount = 0;
                while (fnarr && ftarr && *fsrc && fcount < fcap) {
                    const char *sep = strchr(fsrc, '|');
                    const char *end = sep ? sep : fsrc + strlen(fsrc);
                    char *pair = cbm_arena_strndup(arena, fsrc, end - fsrc);
                    char *colon = pair ? strchr(pair, ':') : NULL;
                    if (colon) {
                        *colon = '\0';
                        fnarr[fcount] = pair;
                        ftarr[fcount] = c_parse_return_type_text(
                            arena, colon + 1, d->def_module_qn ? d->def_module_qn : module_qn);
                        fcount++;
                    }
                    if (!sep)
                        break;
                    fsrc = sep + 1;
                }
                if (fcount > 0) {
                    fnarr[fcount] = NULL;
                    ftarr[fcount] = NULL;
                    rt.field_names = fnarr;
                    rt.field_types = ftarr;
                }
            }

            cbm_registry_add_type(reg, rt);
        }

        if (d->label && (strcmp(d->label, "Function") == 0 || strcmp(d->label, "Method") == 0)) {
            CBMRegisteredFunc rf;
            memset(&rf, 0, sizeof(rf));
            rf.min_params = -1;
            rf.qualified_name = d->qualified_name; /* borrowed */
            rf.short_name = d->short_name;
            if (d->c_external_definition)
                rf.flags |=
                    d->lang == CBM_LANG_CPP ? CBM_FUNC_FLAG_CPP_EXTERNAL : CBM_FUNC_FLAG_C_EXTERNAL;
            rf.cpp_external_signature = d->cpp_external_signature;

            const char *def_module = d->def_module_qn ? d->def_module_qn : module_qn;

            // Return types
            if (d->return_types) {
                // Parse "|"-separated
                const char *rsrc = d->return_types;
                const CBMType *rets[16];
                int rcount = 0;
                while (*rsrc && rcount < 15) {
                    const char *sep = strchr(rsrc, '|');
                    const char *end = sep ? sep : rsrc + strlen(rsrc);
                    char *rt_text = cbm_arena_strndup(arena, rsrc, end - rsrc);
                    rets[rcount++] = c_parse_return_type_text(arena, rt_text, def_module);
                    if (!sep)
                        break;
                    rsrc = sep + 1;
                }
                if (rcount > 0) {
                    const CBMType **rarr = (const CBMType **)cbm_arena_alloc(
                        arena, (rcount + 1) * sizeof(const CBMType *));
                    for (int j = 0; j < rcount; j++)
                        rarr[j] = rets[j];
                    rarr[rcount] = NULL;
                    rf.signature = cbm_type_func(arena, NULL, NULL, rarr);
                }
            }
            if (!rf.signature)
                rf.signature = cbm_type_func(arena, NULL, NULL, NULL);

            const CBMType **param_types_arr = c_parse_signature_param_types(
                arena, d->signature_param_types, d->signature_param_count, def_module);
            const CBMType **return_types_arr =
                rf.signature ? rf.signature->data.func.return_types : NULL;
            rf.signature = cbm_type_func(arena, NULL, param_types_arr, return_types_arr);

            if (d->receiver_type) {
                rf.receiver_type = d->receiver_type; /* borrowed */
            }
            int tp_count = 0;
            rf.type_param_names =
                (const char **)cbm_str_split(arena, d->type_params, '|', &tp_count);

            cbm_registry_add_func(reg, rf);
        }
    }
}

/* -- C++ base resolution (Tier 2) --
 *
 * A base is registered as written ("Base", "detail::buffer"), and the member
 * and field walks try that text as a type QN, then with the CALLER's module in
 * front. That misses every base declared in another file and every base
 * written with "::". So each C++ base entry is resolved here, once per
 * registry and before finalize builds the indexes, to the QN of the C++ type
 * the spelling names from the DERIVED class's position, the way C++ looks a
 * qualified name up: at each enclosing scope of the derived class, innermost
 * first ("ns.Outer", "ns", then the global scope; only the global scope for a
 * spelling that starts with "::"), the spelling under that scope is tried
 *   (a) in the derived class's own file, as an exact QN (its module QN, which
 *       a header and its source file share), then
 *   (b) across files, as a scoped name (a QN without its file's module part),
 *       which exactly one C++ type must carry. Two or more is ambiguous and the
 *       base stays as written: no guess between them. At the global scope a
 *       bare spelling ("Base" alone) is not tried across files.
 * What is not known here also leaves the base as written, as before: `using
 * namespace` directives and namespace aliases (they live in the files, not in
 * the defs), the headers a file includes, and types of C or other languages
 * (only C++ and CUDA type defs are candidates). A base never resolves to its
 * own derived class, and the walks through bases keep their depth bounds
 * (CBM_LSP_MAX_LOOKUP_DEPTH, the field walks' own), so a diamond or a cycle
 * cannot loop. The answer is the project's: cbm_c_resolve_def_bases runs over
 * every def, for the shared registry and for an update that registers only
 * one file's view (its per-file registry), so both name the same base.
 * Memory: a class with a resolved base gets a new `|`-joined base list in the
 * arena (the QNs copied, so roughly the length of its bases' QNs); three
 * tables over the C++ type defs are transient. A project without a C++ class
 * with bases builds none of them. */
typedef struct {
    const char *qn;    /* a C++ type with this scoped name */
    const char *other; /* a second, distinct one */
    bool more;         /* and a third */
} c_base_slot_t;

typedef struct {
    CBMHashTable *types;    /* C++/CUDA type QN -> that QN (the def's string) */
    CBMHashTable *scoped;   /* scoped name ("ns.Outer.B") -> c_base_slot_t */
    CBMHashTable *unplaced; /* short name of a type with no known scope -> itself */
} c_base_index_t;

enum { C_BASE_UNRESOLVED = 0, C_BASE_FOUND = 1, C_BASE_AMBIGUOUS = 2 };
enum { C_BASE_SPELLING_CAP = 512, C_BASE_QN_CAP = 1024 };

static bool c_base_def_is_cpp_type(const CBMLSPDef *d) {
    return (d->lang == CBM_LANG_CPP || d->lang == CBM_LANG_CUDA) && d->qualified_name &&
           d->short_name && d->label &&
           (strcmp(d->label, "Class") == 0 || strcmp(d->label, "Type") == 0 ||
            strcmp(d->label, "Interface") == 0);
}

static bool c_base_def_has_bases(const CBMLSPDef *d) {
    return d->embedded_types && d->embedded_types[0] && c_base_def_is_cpp_type(d);
}

/* Where d's scoped name ("ns.Outer.B") starts in its QN: after the module
 * prefix its file's definitions carry (cbm_fqn_module_symbol_scope_len, whole
 * module QN first). false when that prefix is not there. */
static bool c_base_scope_at(const CBMLSPDef *d, size_t *at) {
    const char *qn = d->qualified_name;
    const char *mod = d->def_module_qn;
    size_t len = mod ? strlen(mod) : 0;
    if (len == 0) {
        return false;
    }
    if (strncmp(qn, mod, len) != 0 || qn[len] != '.' || qn[len + 1] == '\0') {
        len = cbm_fqn_module_symbol_scope_len(mod, d->lang);
        if (len == 0 || strncmp(qn, mod, len) != 0 || qn[len] != '.' || qn[len + 1] == '\0') {
            return false;
        }
    }
    *at = len + 1;
    return true;
}

/* "::detail::buffer" -> "detail.buffer" in out; *rooted for the leading "::",
 * *qualified for any "::". false when the spelling holds anything but
 * identifier characters and "::" (it is left as written). */
static bool c_base_normalize(const char *spelled, char *out, size_t cap, bool *rooted,
                             bool *qualified) {
    const char *p = spelled;
    *rooted = p[0] == ':' && p[1] == ':';
    *qualified = *rooted;
    if (*rooted) {
        p += 2;
    }
    size_t n = 0;
    while (*p) {
        if (p[0] == ':' && p[1] == ':') {
            if (n == 0 || n + 1 >= cap || out[n - 1] == '.') {
                return false;
            }
            out[n++] = '.';
            p += 2;
            *qualified = true;
        } else if (isalnum((unsigned char)*p) || *p == '_') {
            if (n + 1 >= cap) {
                return false;
            }
            out[n++] = *p++;
        } else {
            return false;
        }
    }
    if (n == 0 || out[n - 1] == '.') {
        return false;
    }
    out[n] = '\0';
    return true;
}

/* The one QN in s other than self: C_BASE_FOUND with *out set, else
 * C_BASE_AMBIGUOUS or C_BASE_UNRESOLVED. */
static int c_base_slot_pick(const c_base_slot_t *s, const char *self, const char **out) {
    const char *a = strcmp(s->qn, self) != 0 ? s->qn : NULL;
    const char *b = s->other && strcmp(s->other, self) != 0 ? s->other : NULL;
    if (s->more || (a && b)) {
        return C_BASE_AMBIGUOUS;
    }
    *out = a ? a : b;
    return *out ? C_BASE_FOUND : C_BASE_UNRESOLVED;
}

/* The QN `spelled` names as a base of d, whose scoped name starts at `at` in
 * its QN; NULL leaves the base as written. */
static const char *c_base_resolve(const c_base_index_t *ix, const CBMLSPDef *d, size_t at,
                                  const char *spelled) {
    char norm[C_BASE_SPELLING_CAP];
    bool rooted = false;
    bool qualified = false;
    if (!c_base_normalize(spelled, norm, sizeof(norm), &rooted, &qualified)) {
        return NULL;
    }
    const char *self = d->qualified_name;
    const char *scope = self + at; /* "ns.Outer.D" */
    const char *own = strrchr(scope, '.');
    size_t k = own && !rooted ? (size_t)(own - scope) : 0; /* scope[0..k): "ns.Outer" */
    const char *short_name = strrchr(norm, '.');
    short_name = short_name ? short_name + 1 : norm;
    bool unplaced = cbm_ht_get(ix->unplaced, short_name) != NULL;
    char cand[C_BASE_QN_CAP];
    for (;;) {
        CBM_LSP_WORK(1);
        /* "<module>.<scope[0..k)>.<norm>"; its scoped part starts at `at`. */
        int w = k > 0 ? snprintf(cand, sizeof(cand), "%.*s.%s", (int)(at + k), self, norm)
                      : snprintf(cand, sizeof(cand), "%.*s%s", (int)at, self, norm);
        if (w > 0 && (size_t)w < sizeof(cand)) {
            const char *hit = cbm_ht_get(ix->types, cand);
            if (hit && strcmp(hit, self) != 0) {
                return hit; /* (a) the derived class's own file */
            }
            const c_base_slot_t *s = k > 0 || qualified ? cbm_ht_get(ix->scoped, cand + at) : NULL;
            int r = s ? c_base_slot_pick(s, self, &hit) : C_BASE_UNRESOLVED;
            if (r == C_BASE_AMBIGUOUS || (r == C_BASE_FOUND && unplaced)) {
                return NULL; /* (b) more than one candidate: no edge */
            }
            if (r == C_BASE_FOUND) {
                return hit;
            }
        }
        if (k == 0) {
            return NULL;
        }
        while (k > 0 && scope[k - 1] != '.') {
            k--;
        }
        k = k > 0 ? k - 1 : 0;
    }
}

/* cbm_ht_set of a new key; false when the table could not take it. */
static bool c_base_ht_add(CBMHashTable *ht, const char *key, void *value) {
    uint32_t before = cbm_ht_count(ht);
    cbm_ht_set(ht, key, value);
    return cbm_ht_count(ht) == before + 1;
}

/* Index d if it is a C++ type. false on an allocation failure. */
static bool c_base_index_add(c_base_index_t *ix, CBMArena *tmp, const CBMLSPDef *d) {
    if (!c_base_def_is_cpp_type(d) || cbm_ht_get(ix->types, d->qualified_name)) {
        return true;
    }
    if (!c_base_ht_add(ix->types, d->qualified_name, (void *)d->qualified_name)) {
        return false;
    }
    size_t at = 0;
    if (!c_base_scope_at(d, &at)) {
        return cbm_ht_get(ix->unplaced, d->short_name) ||
               c_base_ht_add(ix->unplaced, d->short_name, (void *)d->short_name);
    }
    const char *key = d->qualified_name + at;
    c_base_slot_t *s = cbm_ht_get(ix->scoped, key);
    if (s) { /* a distinct QN: `types` holds each one once */
        if (s->other) {
            s->more = true;
        } else {
            s->other = d->qualified_name;
        }
        return true;
    }
    s = (c_base_slot_t *)cbm_arena_calloc(tmp, sizeof(*s));
    if (!s) {
        return false;
    }
    s->qn = d->qualified_name;
    return c_base_ht_add(ix->scoped, key, s);
}

/* The bases of d, a C++ type def with bases, with each one the resolver names
 * replaced by its QN: a new `|`-joined list in `arena`, or NULL when none
 * changed (the list stays as written). */
static const char *c_base_resolve_def(CBMArena *arena, CBMArena *tmp, const c_base_index_t *ix,
                                      const CBMLSPDef *d) {
    size_t at = 0;
    if (!c_base_scope_at(d, &at)) {
        return NULL;
    }
    const char *src = d->embedded_types;
    int n = 1;
    for (const char *p = src; *p; p++) {
        n += *p == '|';
    }
    const char **hit = (const char **)cbm_arena_calloc(tmp, (size_t)n * sizeof(*hit));
    if (!hit) {
        return NULL;
    }
    size_t total = 0;
    bool changed = false;
    const char *p = src;
    for (int i = 0; i < n; i++) {
        const char *sep = strchr(p, '|');
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        char spelled[C_BASE_SPELLING_CAP];
        if (len > 0 && len < sizeof(spelled)) {
            memcpy(spelled, p, len);
            spelled[len] = '\0';
            hit[i] = c_base_resolve(ix, d, at, spelled);
            changed = changed || hit[i];
        }
        total += (hit[i] ? strlen(hit[i]) : len) + 1;
        p = sep ? sep + 1 : p + len;
    }
    char *out = changed ? (char *)cbm_arena_alloc(arena, total) : NULL;
    if (!out) {
        return NULL;
    }
    size_t w = 0;
    p = src;
    for (int i = 0; i < n; i++) {
        const char *sep = strchr(p, '|');
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        size_t piece = hit[i] ? strlen(hit[i]) : len;
        if (i > 0) {
            out[w++] = '|';
        }
        memcpy(out + w, hit[i] ? hit[i] : p, piece);
        w += piece;
        p = sep ? sep + 1 : p + len;
    }
    out[w] = '\0';
    return out;
}

/* Resolve the bases of every C++ type def in `defs`, against all of them: the
 * project-wide answer, whatever later registers a subset of these defs (the
 * per-file registry of an update that builds no shared one). Rewrites each
 * changed def's embedded_types to a list in `arena`; the old string is left
 * alone. Idempotent: a resolved QN names nothing further. Call it after the
 * surface rows are built from these defs: a stored surface keeps the bases
 * as written, so it depends on its own file only. An allocation failure
 * leaves every base as written: an incomplete index could make an ambiguous
 * name look unique. */
void cbm_c_resolve_def_bases(CBMArena *arena, CBMLSPDef *defs, int def_count) {
    int with_bases = 0;
    for (int i = 0; i < def_count; i++) {
        with_bases += c_base_def_has_bases(&defs[i]);
    }
    if (!arena || with_bases == 0) {
        return; /* a project without such a type builds nothing */
    }
    c_base_index_t ix = {cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0),
                         cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0),
                         cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0)};
    CBMArena tmp;
    cbm_arena_init(&tmp);
    bool ok = ix.types && ix.scoped && ix.unplaced;
    for (int i = 0; ok && i < def_count; i++) {
        ok = c_base_index_add(&ix, &tmp, &defs[i]);
    }
    for (int i = 0; ok && i < def_count; i++) {
        if (c_base_def_has_bases(&defs[i])) {
            const char *resolved = c_base_resolve_def(arena, &tmp, &ix, &defs[i]);
            if (resolved) {
                defs[i].embedded_types = resolved;
            }
        }
    }
    cbm_ht_free(ix.types);
    cbm_ht_free(ix.scoped);
    cbm_ht_free(ix.unplaced);
    cbm_arena_destroy(&tmp);
}

/* Where `qn` carries its scoped symbol name after `mod` (whole module QN first,
 * then cbm_fqn_module_symbol_scope_len). NULL when `mod` is not a prefix. */
static const char *c_scoped_after_module(const char *qn, const char *mod, CBMLanguage lang) {
    size_t len = mod ? strlen(mod) : 0;
    if (!qn || len == 0) {
        return NULL;
    }
    if (strncmp(qn, mod, len) != 0 || qn[len] != '.' || qn[len + 1] == '\0') {
        len = cbm_fqn_module_symbol_scope_len(mod, lang);
        if (len == 0 || strncmp(qn, mod, len) != 0 || qn[len] != '.' || qn[len + 1] == '\0') {
            return NULL;
        }
    }
    return qn + len + 1;
}

/* Decide project-wide declaring-class aliases for C++/CUDA out-of-line methods
 * (#3476), storing the result on CBMLSPDef.cpp_decl_owner_qn, which the shared
 * registry (cbm_c_build_cross_registry) and the per-file filter
 * (cbm_pxc_filter_defs_for_file) both read.
 *
 * A Method `d` receives `d->cpp_decl_owner_qn = class_qn` only when:
 *   1. Its own receiver_type is not already a C++ type in `d`'s module.
 *   2. Its scoped owner name after def_module_qn does not name a namespace
 *      seen anywhere in the C++/CUDA defs (avoids aliasing `void util::Log()`
 *      onto an unrelated `class util`).
 *   3. That scoped owner name uniquely identifies one C++/CUDA type across all
 *      defs, with no unplaced type sharing its short name (matching #3490).
 *   4. Only one defining module defines that method name on that class (avoids
 *      order-dependent aliasing across platform/test-double implementations). */
void cbm_c_resolve_out_of_line_methods(CBMLSPDef *defs, int def_count) {
    if (!defs || def_count <= 0) {
        return;
    }
    bool has_type = false;
    bool has_method = false;
    for (int i = 0; i < def_count; i++) {
        if ((defs[i].lang == CBM_LANG_CPP || defs[i].lang == CBM_LANG_CUDA) && defs[i].label &&
            strcmp(defs[i].label, "Method") == 0) {
            defs[i].cpp_decl_owner_qn = NULL;
            if (defs[i].receiver_type && defs[i].def_module_qn && defs[i].short_name) {
                has_method = true;
            }
        } else if (!has_type && c_base_def_is_cpp_type(&defs[i])) {
            has_type = true;
        }
    }
    if (!has_type || !has_method) {
        return;
    }

    c_base_index_t ix = {cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0),
                         cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0),
                         cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0)};
    CBMHashTable *ns_names = cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0);
    CBMHashTable *method_claims = cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0);
    CBMArena tmp;
    cbm_arena_init(&tmp);
    bool ok = ix.types && ix.scoped && ix.unplaced && ns_names && method_claims;

    for (int i = 0; ok && i < def_count; i++) {
        ok = c_base_index_add(&ix, &tmp, &defs[i]);
    }

    /* Record every non-type enclosing scope prefix across C++/CUDA defs as a
     * namespace name (e.g. `db` from `proj.a.db.Parser`, `util` from
     * `proj.a.util.Helper`), so an out-of-line namespace function stored as
     * Method (`void util::Log() {}`) is never aliased onto a class named
     * `util`. */
    for (int i = 0; ok && i < def_count; i++) {
        const CBMLSPDef *d = &defs[i];
        if ((d->lang != CBM_LANG_CPP && d->lang != CBM_LANG_CUDA) || !d->qualified_name ||
            !d->def_module_qn || !d->label) {
            continue;
        }
        bool is_type_or_func = c_base_def_is_cpp_type(d) || strcmp(d->label, "Function") == 0;
        if (!is_type_or_func) {
            continue;
        }
        const char *scoped = c_scoped_after_module(d->qualified_name, d->def_module_qn, d->lang);
        if (!scoped) {
            continue;
        }
        const char *mod_end = scoped - 1; /* points to '.' right after module */
        size_t mod_prefix_len = (size_t)(mod_end - d->qualified_name);
        for (const char *dot = strchr(scoped, '.'); dot; dot = strchr(dot + 1, '.')) {
            size_t pref_len = (size_t)(dot - scoped);
            size_t full_len = mod_prefix_len + 1 + pref_len;
            char *full = cbm_arena_strndup(&tmp, d->qualified_name, full_len);
            if (!full) {
                ok = false;
                break;
            }
            if (!cbm_ht_get(ix.types, full)) {
                char *ns_key = cbm_arena_strndup(&tmp, scoped, pref_len);
                if (!ns_key) {
                    ok = false;
                    break;
                }
                cbm_ht_set(ns_names, ns_key, ns_key);
            }
        }
    }

    /* Sentinel indicating >1 defining module claimed (class_qn, method_name). */
    static const char k_method_claim_conflict = 1;
    const void *conflict_val = &k_method_claim_conflict;

    /* Pass 1: track defining-module claims per (declaring_class_qn, short_name). */
    for (int i = 0; ok && i < def_count; i++) {
        const CBMLSPDef *d = &defs[i];
        if ((d->lang != CBM_LANG_CPP && d->lang != CBM_LANG_CUDA) || !d->label ||
            strcmp(d->label, "Method") != 0 || !d->receiver_type || !d->def_module_qn ||
            !d->short_name) {
            continue;
        }
        if (cbm_ht_get(ix.types, d->receiver_type)) {
            continue;
        }
        const char *scoped = c_scoped_after_module(d->receiver_type, d->def_module_qn, d->lang);
        if (!scoped || cbm_ht_get(ns_names, scoped)) {
            continue;
        }
        const c_base_slot_t *slot = (const c_base_slot_t *)cbm_ht_get(ix.scoped, scoped);
        if (!slot || !slot->qn || slot->other || slot->more ||
            strcmp(slot->qn, d->receiver_type) == 0) {
            continue;
        }
        const char *short_cls = strrchr(scoped, '.');
        short_cls = short_cls ? short_cls + 1 : scoped;
        if (cbm_ht_get(ix.unplaced, short_cls)) {
            continue;
        }
        char *key = cbm_arena_sprintf(&tmp, "%s\x1f%s", slot->qn, d->short_name);
        if (!key) {
            ok = false;
            break;
        }
        const void *prev = cbm_ht_get(method_claims, key);
        if (!prev) {
            cbm_ht_set(method_claims, key, (void *)d->def_module_qn);
        } else if (prev != conflict_val && strcmp((const char *)prev, d->def_module_qn) != 0) {
            cbm_ht_set(method_claims, key, (void *)conflict_val);
        }
    }

    /* Pass 2: assign cpp_decl_owner_qn only to unambiguous single-module claims. */
    for (int i = 0; ok && i < def_count; i++) {
        CBMLSPDef *d = &defs[i];
        if ((d->lang != CBM_LANG_CPP && d->lang != CBM_LANG_CUDA) || !d->label ||
            strcmp(d->label, "Method") != 0 || !d->receiver_type || !d->def_module_qn ||
            !d->short_name) {
            continue;
        }
        if (cbm_ht_get(ix.types, d->receiver_type)) {
            continue;
        }
        const char *scoped = c_scoped_after_module(d->receiver_type, d->def_module_qn, d->lang);
        if (!scoped || cbm_ht_get(ns_names, scoped)) {
            continue;
        }
        const c_base_slot_t *slot = (const c_base_slot_t *)cbm_ht_get(ix.scoped, scoped);
        if (!slot || !slot->qn || slot->other || slot->more ||
            strcmp(slot->qn, d->receiver_type) == 0) {
            continue;
        }
        const char *short_cls = strrchr(scoped, '.');
        short_cls = short_cls ? short_cls + 1 : scoped;
        if (cbm_ht_get(ix.unplaced, short_cls)) {
            continue;
        }
        char *key = cbm_arena_sprintf(&tmp, "%s\x1f%s", slot->qn, d->short_name);
        if (!key) {
            break;
        }
        const void *claim = cbm_ht_get(method_claims, key);
        if (claim && claim != conflict_val) {
            d->cpp_decl_owner_qn = slot->qn;
        }
    }

    cbm_ht_free(ix.types);
    cbm_ht_free(ix.scoped);
    cbm_ht_free(ix.unplaced);
    cbm_ht_free(ns_names);
    cbm_ht_free(method_claims);
    cbm_arena_destroy(&tmp);
}

/* Register pre-resolved out-of-line method aliases BEFORE regular defs so that
 * any inline overload declared in the header itself (registered later, and
 * thus found first by type_registry.c) is never shadowed. */
static void c_register_out_of_line_method_aliases(CBMArena *arena, CBMTypeRegistry *reg,
                                                  const CBMLSPDef *defs, int def_count) {
    if (!arena || !reg || !defs || def_count <= 0) {
        return;
    }
    for (int i = 0; i < def_count; i++) {
        const CBMLSPDef *d = &defs[i];
        if (!d->cpp_decl_owner_qn) {
            continue;
        }
        if (d->lang != CBM_LANG_CPP && d->lang != CBM_LANG_CUDA) {
            continue;
        }
        CBMLSPDef alias = *d;
        alias.receiver_type = d->cpp_decl_owner_qn;
        c_register_lsp_defs(arena, reg, "", &alias, 1);
    }
}

/* Tier 2: build a project-wide C/C++/CUDA registry ONCE from all defs.
 * Registers both C and C++ stdlibs (C is a subset; harmless overlap)
 * and all C-family defs. Shared READ-ONLY across resolve workers.
 * Def-driven (no AST field collection) so produces identical entries
 * to the per-file build — zero quality loss. */
CBMTypeRegistry *cbm_c_build_cross_registry(CBMArena *arena, CBMLSPDef *defs, int def_count) {
    if (!arena)
        return NULL;
    CBMTypeRegistry *reg = (CBMTypeRegistry *)cbm_arena_alloc(arena, sizeof(*reg));
    if (!reg)
        return NULL;
    cbm_registry_init(reg, arena);
    cbm_c_stdlib_register(reg, arena);
    cbm_cpp_stdlib_register(reg, arena);
    /* Bases resolved project-wide before any type is registered, so every
     * index finalize builds sees the result. */
    cbm_c_resolve_def_bases(arena, defs, def_count);
    cbm_c_resolve_out_of_line_methods(defs, def_count);
    c_register_out_of_line_method_aliases(arena, reg, defs, def_count);
    for (int i = 0; i < def_count; i++) {
        CBMLSPDef *d = &defs[i];
        if (d->lang != CBM_LANG_C && d->lang != CBM_LANG_CPP && d->lang != CBM_LANG_CUDA) {
            continue;
        }
        c_register_lsp_defs(arena, reg, "", d, 1);
    }
    cbm_registry_finalize(reg);
    cbm_registry_build_type_short_index(reg);
    reg->read_only = true; /* seal: shared Tier-2 registry is read-only during resolve */
    return reg;
}

/* Resolve the same declaration for the expanded occurrence, using its own
 * coordinates and caller identity. */
static void cpp_resolve_expanded_header_calls(CLSPContext *ctx, const CBMFileResult *file) {
    for (int i = 0; i < file->calls.count; i++) {
        const CBMCall *call = &file->calls.items[i];
        if (call->is_macro_invocation || call->source_origin != CBM_SOURCE_ORIGIN_PREPROCESSED ||
            !call->cpp_raw_header_start_plus_one || !call->enclosing_func_qn)
            continue;
        const CBMCCallee *site = cbm_c_callee_at(file, call->cpp_raw_header_start_plus_one - 1);
        const char *target = cpp_external_definition(ctx, site);
        if (target) {
            CBMResolvedCall resolved = {.caller_qn = call->enclosing_func_qn,
                                        .callee_qn = target,
                                        .strategy = "lsp_direct",
                                        .confidence = 0.95f,
                                        .site_start_byte = call->site_start_byte,
                                        .site_end_byte = call->site_end_byte,
                                        .source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED};
            c_publish_resolved_call(ctx, resolved);
        }
    }
}

/* Keep the original site for a proven C++ header use and the surviving
 * expanded site for a C macro argument that might be renamed or discarded. */
static void c_resolve_saved_prototypes(CLSPContext *ctx) {
    const CBMFileResult *file = ctx->test_definition_owners;
    if (!file || !file->c_callee_count || ctx->eval_failure ||
        ctx->resolved_calls == &file->resolved_calls)
        return;
    if (ctx->cpp_mode)
        cpp_resolve_expanded_header_calls(ctx, file);
    for (int i = 0; i < file->resolved_calls.count; i++) {
        CBMResolvedCall call = file->resolved_calls.items[i];
        if (!call.reason)
            continue;
        const char *target = NULL;
        if (ctx->cpp_mode && call.source_origin == CBM_SOURCE_ORIGIN_RAW) {
            if (strcmp(call.reason, "cpp_header_function") == 0)
                target = cpp_included_function(ctx, call.callee_qn);
            else if (strcmp(call.reason, "cpp_header_declaration") == 0)
                target = cpp_external_definition(ctx, cbm_c_callee_at(file, call.site_start_byte));
        } else if (!ctx->cpp_mode && call.source_origin == CBM_SOURCE_ORIGIN_PREPROCESSED &&
                   strcmp(call.reason, "c_expanded_prototype") == 0)
            target = c_unique_external_definition(ctx, call.callee_qn);
        if (target) {
            call.callee_qn = target;
            call.confidence = 0.95f;
            call.strategy = "lsp_direct";
            call.reason = NULL;
            c_publish_resolved_call(ctx, call);
        }
    }
}

/* Shared body of the Tier-2 cross entry points. Returns false when the
 * configured owner proof cannot be applied (see c_lsp.h); *status reports a
 * memo or depth failure of the walk (#1527), which dropped the walk's output. */
static bool c_lsp_cross_with_registry_run(
    CBMArena *arena, const char *source, int source_len, const char *module_qn, bool cpp_mode,
    CBMTypeRegistry *reg, const char **include_paths, const char **include_ns_qns,
    int include_count, TSTree *cached_tree, CBMResolvedCallArray *out,
    CBMSourceOrigin source_origin, const CBMFileResult *test_owners, bool test_macro_names,
    const CBMScopeMoveArray *scope_moves, CBMLSPStatus *status) {
    *status = CBM_LSP_COMPLETE;
    /* The retained or re-read source is the file on disk; read it the way the
     * per-file extract did (#1546), so the owner digest, the cached tree and
     * node text agree. */
    source = cbm_c_mask_crlf_splices(arena, source, source_len);
    if ((test_owners && test_owners->has_test_definition_owners &&
         source_origin != CBM_SOURCE_ORIGIN_RAW) ||
        !cbm_test_definition_owners_match(test_owners, source, source_len, cpp_mode,
                                          module_qn)) return false;

    if (!source || source_len == 0 || !out || !reg)
        return false;

    TSParser *parser = NULL;
    /* No source provenance is carried by cached_tree. Preserve the legacy
     * cache fast path only when no configured owner proof is being used. */
    TSTree *tree = test_owners && test_owners->has_test_definition_owners ? NULL : cached_tree;
    bool owns_tree = false;
    if (!tree) {
        parser = ts_parser_new();
        if (!parser)
            return false;
        const TSLanguage *ts_lang = cpp_mode ? tree_sitter_cpp() : tree_sitter_c();
        ts_parser_set_language(parser, ts_lang);
        tree = cbm_parse_c_owner_source(parser, source, source_len, test_owners);
        ts_parser_delete(parser);
        owns_tree = true;
        if (!tree)
            return false;
    }
    TSNode root = ts_tree_root_node(tree);

    CLSPContext ctx;
    c_lsp_init(&ctx, arena, source, source_len, reg, module_qn, cpp_mode, out);
    ctx.source_origin = source_origin;
    ctx.test_definition_owners = test_owners;
    ctx.test_macro_names = cpp_mode && test_macro_names;
    ctx.scope_moves = scope_moves;
    ctx.registry_shared = true; /* Tier-2 shared registry: read-only, see flag doc */
    for (int i = 0; i < include_count; i++) {
        c_lsp_add_include(&ctx, include_paths[i], include_ns_qns[i]);
    }
    c_memo_test_stage(&ctx, "cross");
    c_lsp_process_file(&ctx, root);
    c_resolve_saved_prototypes(&ctx);

    if (owns_tree) {
        ts_tree_delete(tree);
    }
    *status = ctx.eval_failure;
    return c_test_owners_complete(&ctx);
}

/* Without a file result the extraction default holds: no configuration, so a
 * C++ file's GoogleTest heads are named (cbm_cpp_test_macro_names_on). */
bool cbm_run_c_lsp_cross_with_registry(CBMArena *arena, const char *source, int source_len,
                                       const char *module_qn, bool cpp_mode, CBMTypeRegistry *reg,
                                       const char **include_paths, const char **include_ns_qns,
                                       int include_count, TSTree *cached_tree,
                                       CBMResolvedCallArray *out) {
    return cbm_run_c_lsp_cross_with_registry_status(
               arena, source, source_len, module_qn, cpp_mode, reg, include_paths, include_ns_qns,
               include_count, cached_tree, out, cpp_mode, NULL) == CBM_LSP_COMPLETE;
}

CBMLSPStatus cbm_run_c_lsp_cross_with_registry_status(
    CBMArena *arena, const char *source, int source_len, const char *module_qn, bool cpp_mode,
    CBMTypeRegistry *reg, const char **include_paths, const char **include_ns_qns,
    int include_count, TSTree *cached_tree, CBMResolvedCallArray *out, bool test_macro_names,
    const CBMScopeMoveArray *scope_moves) {
    CBMLSPStatus status;
    (void)c_lsp_cross_with_registry_run(arena, source, source_len, module_qn, cpp_mode, reg,
                                        include_paths, include_ns_qns, include_count, cached_tree,
                                        out, CBM_SOURCE_ORIGIN_RAW, NULL, test_macro_names,
                                        scope_moves, &status);
    return status;
}

/* A walk stopped by a memo or depth failure (#1527) cannot have proved every
 * configured owner, so it returns false: the caller discards the output and
 * reports the owners as unverified. */
bool cbm_run_c_lsp_cross_with_registry_with_test_owners(
    CBMArena *arena, const char *source, int source_len, const char *module_qn, bool cpp_mode,
    CBMTypeRegistry *reg, const char **include_paths, const char **include_ns_qns,
    int include_count, TSTree *cached_tree, CBMResolvedCallArray *out,
    CBMSourceOrigin source_origin, const CBMFileResult *test_owners, bool test_macro_names) {
    CBMLSPStatus status;
    bool owners_ok = c_lsp_cross_with_registry_run(
        arena, source, source_len, module_qn, cpp_mode, reg, include_paths, include_ns_qns,
        include_count, cached_tree, out, source_origin, test_owners, test_macro_names,
        test_owners ? &test_owners->scope_moves : NULL, &status);
    return owners_ok && status == CBM_LSP_COMPLETE;
}

/* Shared body of the per-file-registry cross entry points; same contract as
 * c_lsp_cross_with_registry_run. */
static bool c_lsp_cross_run(CBMArena *arena, const char *source, int source_len,
                            const char *module_qn, bool cpp_mode, CBMLSPDef *defs, int def_count,
                            const char **include_paths, const char **include_ns_qns,
                            int include_count, TSTree *cached_tree, CBMResolvedCallArray *out,
                            CBMSourceOrigin source_origin, const CBMFileResult *test_owners,
                            bool test_macro_names, const CBMScopeMoveArray *scope_moves,
                            CBMLSPStatus *status) {
    *status = CBM_LSP_COMPLETE;
    /* Same bytes as the per-file extract (#1546); see
     * c_lsp_cross_with_registry_run. */
    source = cbm_c_mask_crlf_splices(arena, source, source_len);
    if ((test_owners && test_owners->has_test_definition_owners &&
         source_origin != CBM_SOURCE_ORIGIN_RAW) ||
        !cbm_test_definition_owners_match(test_owners, source, source_len, cpp_mode,
                                          module_qn)) return false;

    if (!source || source_len == 0 || !out)
        return false;

    CBMTypeRegistry reg;
    cbm_registry_init(&reg, arena);

    // Register stdlib
    cbm_c_stdlib_register(&reg, arena);
    if (cpp_mode)
        cbm_cpp_stdlib_register(&reg, arena);

    // Register pre-resolved out-of-line method aliases first so inline header
    // methods registered below always win plain name lookup.
    if (cpp_mode)
        c_register_out_of_line_method_aliases(arena, &reg, defs, def_count);
    // Register all defs (shared helper — def-driven)
    c_register_lsp_defs(arena, &reg, module_qn, defs, def_count);

    // Use cached tree if available, otherwise parse fresh
    TSParser *parser = NULL;
    /* No source provenance is carried by cached_tree. Preserve the legacy
     * cache fast path only when no configured owner proof is being used. */
    TSTree *tree = test_owners && test_owners->has_test_definition_owners ? NULL : cached_tree;
    bool owns_tree = false;
    if (!tree) {
        parser = ts_parser_new();
        if (!parser)
            return false;
        const TSLanguage *ts_lang = cpp_mode ? tree_sitter_cpp() : tree_sitter_c();
        ts_parser_set_language(parser, ts_lang);
        tree = cbm_parse_c_owner_source(parser, source, source_len, test_owners);
        ts_parser_delete(parser);
        owns_tree = true;
        if (!tree)
            return false;
    }

    TSNode root = ts_tree_root_node(tree);

    // Finalize registry — O(1) lookups. See go_lsp.c "3c. Finalize"
    // comment for the rationale (linear-scan fallback otherwise).
    cbm_registry_finalize(&reg);
    cbm_registry_build_type_short_index(&reg);

    // Initialize context and run
    CLSPContext ctx;
    c_lsp_init(&ctx, arena, source, source_len, &reg, module_qn, cpp_mode, out);
    ctx.source_origin = source_origin;
    ctx.test_definition_owners = test_owners;
    ctx.test_macro_names = cpp_mode && test_macro_names;
    ctx.scope_moves = scope_moves;

    // Add include mappings
    for (int i = 0; i < include_count; i++) {
        c_lsp_add_include(&ctx, include_paths[i], include_ns_qns[i]);
    }

    c_memo_test_stage(&ctx, "cross");
    c_lsp_process_file(&ctx, root);
    c_resolve_saved_prototypes(&ctx);

    if (owns_tree) {
        ts_tree_delete(tree);
    }
    *status = ctx.eval_failure;
    return c_test_owners_complete(&ctx);
}

/* No file result: the extraction default without configuration, as for
 * cbm_run_c_lsp_cross_with_registry. */
bool cbm_run_c_lsp_cross(CBMArena *arena, const char *source, int source_len, const char *module_qn,
                         bool cpp_mode, CBMLSPDef *defs, int def_count, const char **include_paths,
                         const char **include_ns_qns, int include_count, TSTree *cached_tree,
                         CBMResolvedCallArray *out) {
    return cbm_run_c_lsp_cross_status(arena, source, source_len, module_qn, cpp_mode, defs,
                                      def_count, include_paths, include_ns_qns, include_count,
                                      cached_tree, out, cpp_mode, NULL) == CBM_LSP_COMPLETE;
}

CBMLSPStatus cbm_run_c_lsp_cross_status(CBMArena *arena, const char *source, int source_len,
                                        const char *module_qn, bool cpp_mode, CBMLSPDef *defs,
                                        int def_count, const char **include_paths,
                                        const char **include_ns_qns, int include_count,
                                        TSTree *cached_tree, CBMResolvedCallArray *out,
                                        bool test_macro_names,
                                        const CBMScopeMoveArray *scope_moves) {
    CBMLSPStatus status;
    (void)c_lsp_cross_run(arena, source, source_len, module_qn, cpp_mode, defs, def_count,
                          include_paths, include_ns_qns, include_count, cached_tree, out,
                          CBM_SOURCE_ORIGIN_RAW, NULL, test_macro_names, scope_moves, &status);
    return status;
}

/* Same owner contract as cbm_run_c_lsp_cross_with_registry_with_test_owners. */
bool cbm_run_c_lsp_cross_with_test_owners(CBMArena *arena, const char *source, int source_len,
                                          const char *module_qn, bool cpp_mode, CBMLSPDef *defs,
                                          int def_count, const char **include_paths,
                                          const char **include_ns_qns, int include_count,
                                          TSTree *cached_tree, CBMResolvedCallArray *out,
                                          CBMSourceOrigin source_origin,
                                          const CBMFileResult *test_owners, bool test_macro_names) {
    CBMLSPStatus status;
    bool owners_ok = c_lsp_cross_run(arena, source, source_len, module_qn, cpp_mode, defs,
                                     def_count, include_paths, include_ns_qns, include_count,
                                     cached_tree, out, source_origin, test_owners, test_macro_names,
                                     test_owners ? &test_owners->scope_moves : NULL, &status);
    return owners_ok && status == CBM_LSP_COMPLETE;
}

bool cbm_run_c_lsp_cross_for_file(CBMArena *arena, const char *source, int source_len,
                                  const char *module_qn, bool cpp_mode, CBMTypeRegistry *reg,
                                  CBMLSPDef *defs, int def_count, const char **include_paths,
                                  const char **include_ns_qns, int include_count,
                                  CBMFileResult *file, CBMResolvedCallArray *out) {
    CBMLSPStatus status;
    const CBMFileResult *evidence =
        file->has_test_definition_owners || file->c_callee_count ? file : NULL;
    bool complete;
    if (reg) {
        complete = c_lsp_cross_with_registry_run(arena, source, source_len, module_qn, cpp_mode,
                                                 reg, include_paths, include_ns_qns, include_count,
                                                 file->cached_tree, out, CBM_SOURCE_ORIGIN_RAW,
                                                 evidence, file->cpp_test_macro_names, &file->scope_moves, &status);
    } else {
        complete =
            c_lsp_cross_run(arena, source, source_len, module_qn, cpp_mode, defs, def_count,
                            include_paths, include_ns_qns, include_count, file->cached_tree, out,
                            CBM_SOURCE_ORIGIN_RAW, evidence, file->cpp_test_macro_names, &file->scope_moves, &status);
    }
    if (file->has_test_definition_owners)
        return complete && status == CBM_LSP_COMPLETE;
    if (status != CBM_LSP_COMPLETE)
        cbm_c_lsp_record_failure(file, status);
    return true;
}

// --- Batch cross-file LSP ---

bool cbm_batch_c_lsp_cross(CBMArena *arena, CBMBatchCLSPFile *files, int file_count,
                           CBMResolvedCallArray *out) {
    if (!files || file_count <= 0 || !out)
        return true;

    bool complete = true;
    for (int f = 0; f < file_count; f++) {
        CBMBatchCLSPFile *file = &files[f];
        memset(&out[f], 0, sizeof(CBMResolvedCallArray));

        if (!file->source || file->source_len <= 0 || file->def_count <= 0)
            continue;

        // Per-file arena: registry + temp data freed after each file
        CBMArena file_arena;
        cbm_arena_init(&file_arena);

        CBMResolvedCallArray file_out;
        memset(&file_out, 0, sizeof(file_out));

        // Delegate to existing per-file function
        bool file_complete = cbm_run_c_lsp_cross(
            &file_arena, file->source, file->source_len, file->module_qn, file->cpp_mode,
            file->defs, file->def_count, file->include_paths, file->include_ns_qns,
            file->include_count, file->cached_tree, &file_out);

        complete = complete && file_complete;

        // Copy results to output arena (must outlive per-file arena)
        if (file_out.count > 0) {
            out[f].count = file_out.count;
            out[f].items =
                (CBMResolvedCall *)cbm_arena_alloc(arena, file_out.count * sizeof(CBMResolvedCall));
            for (int j = 0; j < file_out.count; j++) {
                CBMResolvedCall *src = &file_out.items[j];
                CBMResolvedCall *dst = &out[f].items[j];
                memset(dst, 0, sizeof(*dst));
                dst->caller_qn = src->caller_qn ? cbm_arena_strdup(arena, src->caller_qn) : NULL;
                dst->callee_qn = src->callee_qn ? cbm_arena_strdup(arena, src->callee_qn) : NULL;
                dst->strategy = src->strategy ? cbm_arena_strdup(arena, src->strategy) : NULL;
                dst->confidence = src->confidence;
                dst->reason = src->reason ? cbm_arena_strdup(arena, src->reason) : NULL;
                dst->kind = src->kind;
                dst->site_start_byte = src->site_start_byte;
                dst->site_end_byte = src->site_end_byte;
                dst->source_origin = src->source_origin;
            }
        }

        cbm_arena_destroy(&file_arena);
    }
    return complete;
}
