/*
 * ts_lsp.c — TypeScript / JavaScript / JSX / TSX hybrid LSP type resolver.
 *
 * Phase 2 v1.0 resolver. Covers:
 *   - Categories 1–4: param type inference, return type propagation, method chaining,
 *                     multi-return / destructuring.
 *   - Categories 7–10: object literal property typing, type aliases, class field/method
 *                      dispatch (including `this`/`super`), interface dispatch.
 *   - Category 11 (partial): explicit/implicit generic instantiation via TEMPLATE types.
 *   - Category 12 (partial): hand-curated stdlib seeds (Promise, Array, Map, Set, etc.).
 *   - Category 13: optional chaining `obj?.member()` propagates type through.
 *   - Category 14: `await p` unwraps `Promise<T>` → T.
 *   - Category 15 (partial): `typeof` narrowing inside `if`/ternary.
 *   - Category 16: union member access tries each branch.
 *   - Category 17: literal types (string/number/bool literal types map to BUILTIN).
 *   - Category 20: imports surface `module.symbol` resolution against the registry.
 *   - Category 25: emits unresolved-call diagnostics (confidence 0).
 *
 * Cross-file (Phase 3) merges defs project-wide before per-file resolution; see
 * cbm_batch_ts_lsp_cross.
 *
 * Conventions (mirrors c_lsp / go_lsp):
 *   - Persistent results use ctx->arena; temporary walk/index buffers use tracked allocations.
 *   - Module initializer calls use the module QN, matching parser-backed calls.
 *   - eval_depth caps at TS_LSP_MAX_EVAL_DEPTH to defend against pathological recursion.
 */

#include "ts_lsp.h"
#include "lsp_work.h"
#include "../../../src/foundation/platform.h"
#include "../helpers.h"
#include "../spawn_patterns.h"
#include "../../../src/foundation/log.h"
#include "../../../src/foundation/mem_core.h"
#include "../../../src/foundation/hash_table.h"
#include "../../../src/foundation/constants.h"
#include "../../../src/foundation/sha256.h"
#include "../../../src/pipeline/compiler_facts.h"
#include <ctype.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "generated/ts_library_data.h"

static bool ts_library_qn(const char *qn) {
    return qn && strncmp(qn, "__cbm_lib.", 10) == 0;
}

static bool ts_library_builtin(const TSLSPContext *ctx, const CBMRegisteredFunc *function) {
    if (!ctx->has_library_facts || !function || !function->receiver_type)
        return false;
    if (ctx->isolated_page_context && strcmp(function->receiver_type, "Response") == 0)
        return true;
    static const char *const owners[] = {"String", "Array", "Promise", "Map", "Set", "Number",
        "Boolean", "Date", "RegExp", "Math", "JSON", "console", NULL};
    for (int i = 0; owners[i]; i++) {
        if (strcmp(function->receiver_type, owners[i]) == 0)
            return true;
    }
    return false;
}

static const char *ts_library_module(const char *name) {
    if (!name)
        return NULL;
    if (strcmp(name, "playwright") == 0 || strcmp(name, "playwright-core") == 0)
        return "__cbm_lib.playwright.Module";
    if (strcmp(name, "@playwright/test") == 0 || strcmp(name, "playwright/test") == 0)
        return "__cbm_lib.playwright.TestModule";
    if (strcmp(name, "url") == 0 || strcmp(name, "node:url") == 0)
        return "__cbm_lib.node.UrlModule";
    if (strcmp(name, "buffer") == 0 || strcmp(name, "node:buffer") == 0)
        return "__cbm_lib.node.BufferModule";
    return NULL;
}

static const CBMType *ts_library_decode(CBMArena *arena, int index, const CBMType **memo) {
    if (index < 0 || (size_t)index >= sizeof(ts_lib_types) / sizeof(ts_lib_types[0]))
        return cbm_type_unknown();
    if (memo[index])
        return memo[index];
    const TSLibType *fact = &ts_lib_types[index];
    const CBMType *children[17] = {0};
    const char *names[17] = {0};
    if (fact->count > 16)
        return cbm_type_unknown();
    for (int i = 0; i < fact->count; i++) {
        children[i] = ts_library_decode(arena, ts_lib_children[fact->first + i], memo);
        names[i] = ts_lib_keys[fact->first + i][0] ? ts_lib_keys[fact->first + i]
                                                  : cbm_arena_sprintf(arena, "_%d", i);
    }
    const CBMType *type = cbm_type_unknown();
    switch (fact->kind) {
    case CBM_TYPE_NAMED: type = cbm_type_named(arena, fact->name); break;
    case CBM_TYPE_BUILTIN: type = cbm_type_builtin(arena, fact->name); break;
    case CBM_TYPE_TYPE_PARAM: type = cbm_type_type_param(arena, fact->name); break;
    case CBM_TYPE_TEMPLATE:
        type = cbm_type_template(arena, fact->name, children, fact->count);
        break;
    case CBM_TYPE_UNION: type = cbm_type_union(arena, children, fact->count); break;
    case CBM_TYPE_STRUCT: type = cbm_type_object_lit(arena, names, children, NULL, NULL); break;
    case CBM_TYPE_FUNC:
        if (fact->count) {
            const CBMType *returns[] = {children[fact->count - 1], NULL};
            children[fact->count - 1] = NULL;
            names[fact->count - 1] = NULL;
            type = cbm_type_func(arena, names, children, returns);
        }
        break;
    default: break;
    }
    memo[index] = type;
    return type;
}

static void ts_library_register(CBMTypeRegistry *reg, CBMArena *arena) {
    const CBMType *memo[sizeof(ts_lib_types) / sizeof(ts_lib_types[0])] = {0};
    for (int i = 0; ts_lib_owners[i]; i++) {
        const char *owner = ts_lib_owners[i];
        const char *fields[64] = {0};
        const CBMType *field_types[64] = {0};
        const char *methods[128] = {0}, *method_qns[128] = {0};
        int field_count = 0, method_count = 0;
        for (size_t j = 0; j < sizeof(ts_lib_members) / sizeof(ts_lib_members[0]); j++) {
            const TSLibMember *member = &ts_lib_members[j];
            if (strcmp(member->owner, owner) != 0)
                continue;
            const CBMType *type = ts_library_decode(arena, member->type, memo);
            if (!member->method) {
                if (field_count < 63) {
                    fields[field_count] = member->name;
                    field_types[field_count++] = type;
                }
                continue;
            }
            CBMRegisteredFunc func = {0};
            func.receiver_type = owner;
            func.short_name = member->name;
            func.qualified_name = cbm_arena_sprintf(arena, "%s.%s", owner, member->name);
            func.signature = type;
            func.min_params = member->min;
            cbm_registry_add_func(reg, func);
            if (method_count < 127) {
                methods[method_count] = member->name;
                method_qns[method_count++] = func.qualified_name;
            }
        }
        for (size_t j = 0; j < sizeof(ts_lib_bindings) / sizeof(ts_lib_bindings[0]); j++) {
            const TSLibBinding *binding = &ts_lib_bindings[j];
            if (strcmp(binding->owner, owner) == 0 && field_count < 63) {
                fields[field_count] = binding->name;
                field_types[field_count++] = ts_library_decode(arena, binding->type, memo);
            }
        }
        CBMRegisteredType type = {0};
        type.qualified_name = owner;
        type.short_name = strrchr(owner, '.') + 1;
        type.field_names = cbm_arena_alloc(arena, (size_t)(field_count + 1) * sizeof(*fields));
        type.field_types = cbm_arena_alloc(arena, (size_t)(field_count + 1) * sizeof(*field_types));
        type.method_names = cbm_arena_alloc(arena, (size_t)(method_count + 1) * sizeof(*methods));
        type.method_qns = cbm_arena_alloc(arena, (size_t)(method_count + 1) * sizeof(*method_qns));
        if (!type.field_names || !type.field_types || !type.method_names || !type.method_qns)
            continue;
        memcpy(type.field_names, fields, (size_t)(field_count + 1) * sizeof(*fields));
        memcpy(type.field_types, field_types, (size_t)(field_count + 1) * sizeof(*field_types));
        memcpy(type.method_names, methods, (size_t)(method_count + 1) * sizeof(*methods));
        memcpy(type.method_qns, method_qns, (size_t)(method_count + 1) * sizeof(*method_qns));
        cbm_registry_add_type(reg, type);
    }
}

static const CBMType *ts_library_global(TSLSPContext *ctx, const char *name) {
    for (size_t i = 0; i < sizeof(ts_lib_bindings) / sizeof(ts_lib_bindings[0]); i++) {
        const TSLibBinding *binding = &ts_lib_bindings[i];
        if (binding->owner[0] ||
            (!(binding->env & ctx->library_environment) && binding->env != 3) ||
            strcmp(name, binding->name) != 0)
            continue;
        const TSLibType *type = &ts_lib_types[binding->type];
        if (type->kind == CBM_TYPE_NAMED)
            return cbm_type_named(ctx->arena, type->name);
    }
    return NULL;
}

/* TEST HOOK: full per-file cross-registry builds (stdlib + every cross-file
 * def registered + finalized, per file). This is the sequential-mode quadratic
 * that ground an 81k-file TS corpus for hours — the shared-registry dispatch
 * must keep it at ZERO; any nonzero count means a resolve path regressed to
 * the per-file build. */
static _Atomic long g_ts_full_reg_builds;
long cbm_ts_full_registry_builds(void) {
    return atomic_load(&g_ts_full_reg_builds);
}
void cbm_ts_full_registry_builds_reset(void) {
    atomic_store(&g_ts_full_reg_builds, 0);
}

/* Dynamic work budget for parse_ts_type_text (thread-local, reset at every
 * per-file/per-build entry point). The type-text parser is self-recursive
 * over string SLICES and re-derives lengths per call, so an adversarial or
 * generated type text can cost far more than its bytes suggest. Instead of
 * a fixed depth cap, the total work SCALES WITH THE INPUT: budget =
 * 1M + 64 x source_len units, each call charging 1 + slice_len/16 — i.e.
 * total scanned bytes are bounded at ~1024x the source size, generous
 * enough that no real-world file ever hits it. CBM_TS_TYPE_BUDGET (absolute
 * units) overrides. On exhaustion: WARN once per window, then return
 * UNKNOWN — the same graceful degradation the parser already uses for
 * constructs it does not model. -1 = unlimited (no entry point armed it).
 * 64-bit on every platform: `long` is 32 bits on Windows, where an input past
 * 32 MiB (a cross registry past 32,768 definitions) overflowed it. */
static _Thread_local int64_t g_ts_type_budget = -1;
static _Thread_local bool g_ts_type_budget_warned;
#ifdef CBM_ENABLE_TEST_SEAMS
static _Thread_local unsigned long g_ts_signature_lookup_work;
static _Thread_local int g_ts_max_member_lookup_steps;
static _Thread_local int g_ts_max_method_lookup_steps;
#endif

static void ts_type_budget_reset(uint64_t source_len) {
    const char *e = cbm_runtime_getenv("CBM_TS_TYPE_BUDGET");
    if (e && e[0]) {
        long long v = strtoll(e, NULL, 10);
        g_ts_type_budget = (v > 0) ? (int64_t)v : -1;
    } else {
        const uint64_t max_len = ((uint64_t)INT64_MAX - 1000000u) / 64u;
        g_ts_type_budget = source_len > max_len ? INT64_MAX : 1000000 + (int64_t)source_len * 64;
    }
    g_ts_type_budget_warned = false;
}

/* Bumped on every degraded eval return (depth cap or budget exhaustion). An
 * evaluation whose subtree bumped this counter must NOT be memoized: its value
 * embeds the degradation, and first-eval-wins would freeze it for call sites
 * that could have evaluated the node fully. */
static _Thread_local unsigned long g_ts_eval_degraded;

/* Expression-type memo (per file): node.id -> evaluated CBMType.
 *
 * ts_signature_for_call re-evaluates a call's argument expressions while
 * resolving overloads, and boolean/spread chains re-enter the same
 * subexpression once per enclosing alternative — the TS suite's
 * objectSpreadRepeatedComplexity.js builds a union of 2^(n-1) members and
 * measured 11+ s for a 3.6 KB file while emitting the same 5-node graph
 * v0.9.0 emits in 0.14 s. Expression types are position-pure within a file
 * pass (one node = one scope path, and the per-file walk is single-threaded
 * and deterministic), so one eval per node is the correct semantics, not a
 * cache trade-off. Degraded results are never stored (see
 * g_ts_eval_degraded). Arena-backed, linear-probed, power-of-two capacity;
 * grows by rehash and dies with the file pass. */
typedef struct TsEvalMemo {
    const void **keys; /* TSNode.id; NULL = empty slot */
    const CBMType **vals;
    uint32_t cap;
    uint32_t count;
} TsEvalMemo;

static uint32_t ts_memo_slot(const TsEvalMemo *m, const void *id) {
    uint64_t x = (uint64_t)(uintptr_t)id;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    uint32_t i = (uint32_t)x & (m->cap - 1);
    while (m->keys[i] && m->keys[i] != id)
        i = (i + 1) & (m->cap - 1);
    return i;
}

static const CBMType *ts_memo_get(const TsEvalMemo *m, const void *id) {
    if (!m || !m->cap)
        return NULL;
    uint32_t i = ts_memo_slot(m, id);
    return m->keys[i] ? m->vals[i] : NULL;
}

static void ts_memo_put(TSLSPContext *ctx, const void *id, const CBMType *t) {
    TsEvalMemo *m = ctx->eval_memo;
    if (!m) {
        m = (TsEvalMemo *)cbm_arena_alloc(ctx->arena, sizeof(*m));
        if (!m)
            return;
        m->cap = 1024;
        m->count = 0;
        m->keys = (const void **)cbm_arena_alloc(ctx->arena, m->cap * sizeof(*m->keys));
        m->vals = (const CBMType **)cbm_arena_alloc(ctx->arena, m->cap * sizeof(*m->vals));
        if (!m->keys || !m->vals)
            return;
        memset(m->keys, 0, m->cap * sizeof(*m->keys));
        memset(m->vals, 0, m->cap * sizeof(*m->vals));
        ctx->eval_memo = m;
    }
    if (m->count * 10 >= m->cap * 7) { /* grow at 70% load */
        TsEvalMemo bigger = {0};
        bigger.cap = m->cap * 2;
        bigger.keys = (const void **)cbm_arena_alloc(ctx->arena, bigger.cap * sizeof(*bigger.keys));
        bigger.vals =
            (const CBMType **)cbm_arena_alloc(ctx->arena, bigger.cap * sizeof(*bigger.vals));
        if (!bigger.keys || !bigger.vals)
            return; /* keep serving from the full table; stores stop */
        memset(bigger.keys, 0, bigger.cap * sizeof(*bigger.keys));
        memset(bigger.vals, 0, bigger.cap * sizeof(*bigger.vals));
        for (uint32_t i = 0; i < m->cap; i++) {
            if (!m->keys[i])
                continue;
            uint32_t j = ts_memo_slot(&bigger, m->keys[i]);
            bigger.keys[j] = m->keys[i];
            bigger.vals[j] = m->vals[i];
        }
        bigger.count = m->count;
        *m = bigger; /* old arrays stay in the arena */
    }
    uint32_t i = ts_memo_slot(m, id);
    if (!m->keys[i]) {
        m->keys[i] = id;
        m->vals[i] = t;
        m->count++;
    }
}

#ifdef CBM_ENABLE_TEST_SEAMS
void cbm_ts_lsp_test_reset_budget(uint64_t source_len) {
    ts_type_budget_reset(source_len);
}

/* Complexity-regression seam: expose the thread's remaining eval budget and
 * the warned flag after a cbm_run_ts_lsp call. Budget units consumed are a
 * deterministic work counter — the memo turns the spread-bomb class from
 * O(2^n) evals into O(nodes), which tests assert without wall-clock. */
int64_t cbm_ts_lsp_test_budget_remaining(void) {
    return g_ts_type_budget;
}
bool cbm_ts_lsp_test_budget_warned(void) {
    return g_ts_type_budget_warned;
}
unsigned long cbm_ts_lsp_test_signature_lookup_work(void) {
    return g_ts_signature_lookup_work;
}
int cbm_ts_lsp_test_max_member_lookup_steps(void) {
    return g_ts_max_member_lookup_steps;
}
int cbm_ts_lsp_test_max_method_lookup_steps(void) {
    return g_ts_max_method_lookup_steps;
}
#endif

#define TS_LSP_MAX_EVAL_DEPTH 64
#define TS_LSP_FIELD_LEN(s) ((uint32_t)(sizeof(s) - 1))

// Tree-sitter grammar entry points for the three TS dialects (compiled into the binary).
extern const TSLanguage *tree_sitter_typescript(void);
extern const TSLanguage *tree_sitter_tsx(void);
extern const TSLanguage *tree_sitter_javascript(void);

// ── Forward declarations ──────────────────────────────────────────────────────

static const CBMType *parse_ts_type_text(CBMArena *arena, const char *text, const char *module_qn);
static const CBMType *return_type_of(CBMArena *arena, const CBMType *sig);
static bool ts_node_is_setter(TSNode m);
static void process_node(TSLSPContext *ctx, TSNode node);
static void process_function_body(TSLSPContext *ctx, TSNode body, const char *func_qn,
                                  const char *class_qn);
typedef enum {
    TS_PROGRAM_CALLABLE_UNCHANGED,
    TS_PROGRAM_CALLABLE_HIDDEN,
    TS_PROGRAM_CALLABLE_SHADOWED,
} TSProgramCallableVisibility;

static TSProgramCallableVisibility ts_program_callable_visibility(TSLSPContext *ctx, TSNode site,
                                                                 const char *name, const char *qn);
static const CBMType *type_of_identifier(TSLSPContext *ctx, const char *name, TSNode site);
static const CBMType *lookup_member_type(TSLSPContext *ctx, const CBMType *recv, const char *name);
static const CBMRegisteredFunc *lookup_method(TSLSPContext *ctx, const CBMType *recv,
                                              const char *method_name);
typedef struct TSLookupState TSLookupState;
static const CBMRegisteredFunc *lookup_method_at(TSLSPContext *ctx, const CBMType *recv,
                                                 const char *method_name, int depth,
                                                 TSLookupState *state);
static char *node_text(TSLSPContext *ctx, TSNode node);

// Collect a node's children into an arena array via a single O(n) cursor pass.
// Returns NULL (and sets *out_n=0) for a childless node or on OOM. Use this in
// place of the `for (i=0; i<count; i++) ts_node_child(node, i)` idiom: in
// tree-sitter ts_node_child(node, i) is O(i), so that loop is O(n²) on a wide
// node — e.g. a program root holding hundreds of thousands of top-level nodes
// (the reallyLargeFile.ts fixture is 583K lines of comment markup → 583K
// children, which made the per-file LSP passes run for ~133 minutes).
static TSNode *collect_children(CBMArena *arena, TSNode node, uint32_t *out_n) {
    uint32_t nc = ts_node_child_count(node);
    *out_n = 0;
    if (nc == 0)
        return NULL;
    TSNode *kids = (TSNode *)cbm_arena_alloc(arena, (size_t)nc * sizeof(TSNode));
    if (!kids)
        return NULL;
    uint32_t kn = 0;
    TSTreeCursor cur = ts_tree_cursor_new(node);
    if (ts_tree_cursor_goto_first_child(&cur)) {
        do {
            kids[kn++] = ts_tree_cursor_current_node(&cur);
        } while (kn < nc && ts_tree_cursor_goto_next_sibling(&cur));
    }
    ts_tree_cursor_delete(&cur);
    *out_n = kn;
    return kids;
}
static const CBMType *simplify_type(TSLSPContext *ctx, const CBMType *t);
static const CBMType *unwrap_passthrough_template(const CBMType *t);

// ── Helpers ───────────────────────────────────────────────────────────────────

static char *node_text(TSLSPContext *ctx, TSNode node) {
    return cbm_node_text(ctx->arena, node, ctx->source);
}

static bool node_kind_is(TSNode node, const char *kind) {
    if (ts_node_is_null(node))
        return false;
    return strcmp(ts_node_type(node), kind) == 0;
}

// Find the first named child of `node` whose kind matches one of the listed kinds.
static TSNode find_first_kind(TSNode node, const char *kind) {
    if (ts_node_is_null(node))
        return node;
    uint32_t nc = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode c = ts_node_named_child(node, i);
        if (!ts_node_is_null(c) && strcmp(ts_node_type(c), kind) == 0)
            return c;
    }
    TSNode null_node = {0};
    return null_node;
}

/* `reason` carries the name written at the site when it differs from the
 * callee's leaf (`bar()` through `import { foo as bar }`): the pipeline joins an
 * alias strategy by that name instead of by the callee QN's last segment. */
static void ts_emit_resolved_call_reason_at(TSLSPContext *ctx, const char *callee_qn,
                                            const char *strategy, float confidence,
                                            const char *reason, TSNode site) {
    if (!ctx || !ctx->resolved_calls || !callee_qn || !ctx->enclosing_func_qn)
        return;
    CBMResolvedCall rc = {0};
    rc.caller_qn = ctx->enclosing_func_qn;
    rc.callee_qn = callee_qn;
    rc.strategy = strategy ? strategy : "lsp_ts";
    rc.confidence = confidence;
    rc.reason = reason;
    rc.kind = CBM_RESOLVED_INVOCATION;
    if (!ts_node_is_null(site)) {
        rc.site_start_byte = ts_node_start_byte(cbm_ts_call_start_node(site, ctx->source));
        rc.site_end_byte = ts_node_end_byte(site);
    }
    cbm_resolvedcall_push(ctx->resolved_calls, ctx->arena, rc);
}

static void ts_emit_resolved_call_at(TSLSPContext *ctx, const char *callee_qn, const char *strategy,
                                     float confidence, TSNode site) {
    ts_emit_resolved_call_reason_at(ctx, callee_qn, strategy, confidence, NULL, site);
}

static void ts_emit_resolved_reference_reason(TSLSPContext *ctx, const char *callee_qn,
                                              const char *strategy, float confidence,
                                              const char *reason, TSNode site) {
    if (!ctx || !ctx->resolved_calls || !callee_qn || !ctx->enclosing_func_qn ||
        ts_node_is_null(site)) {
        return;
    }
    CBMResolvedCall rc = {0};
    rc.caller_qn = ctx->enclosing_func_qn;
    rc.callee_qn = callee_qn;
    rc.strategy = strategy ? strategy : "lsp_ts_value_reference";
    rc.confidence = confidence;
    rc.reason = reason;
    rc.kind = CBM_RESOLVED_CALL_REFERENCE;
    rc.site_start_byte = ts_node_start_byte(site);
    rc.site_end_byte = ts_node_end_byte(site);
    cbm_resolvedcall_push(ctx->resolved_calls, ctx->arena, rc);
}

static void ts_emit_resolved_reference(TSLSPContext *ctx, const char *callee_qn,
                                       const char *strategy, float confidence, TSNode site) {
    ts_emit_resolved_reference_reason(ctx, callee_qn, strategy, confidence, NULL, site);
}

static void ts_emit_unresolved_call_at(TSLSPContext *ctx, const char *expr_text, const char *reason,
                                       TSNode site) {
    if (!ctx || !ctx->resolved_calls || !ctx->enclosing_func_qn)
        return;
    CBMResolvedCall rc = {0};
    rc.caller_qn = ctx->enclosing_func_qn;
    rc.callee_qn = expr_text ? expr_text : "?";
    rc.strategy = "lsp_unresolved";
    rc.confidence = 0.0f;
    rc.reason = reason;
    rc.kind = CBM_RESOLVED_INVOCATION;
    if (!ts_node_is_null(site)) {
        rc.site_start_byte = ts_node_start_byte(cbm_ts_call_start_node(site, ctx->source));
        rc.site_end_byte = ts_node_end_byte(site);
    }
    cbm_resolvedcall_push(ctx->resolved_calls, ctx->arena, rc);
}

const char *cbm_ts_type_keyword(const char *text, size_t len) {
    static const char *const keywords[] = {
        "string", "number", "boolean",   "bigint", "any",    "unknown", "void",
        "never",  "null",   "undefined", "object", "symbol", NULL,
    };
    for (int i = 0; keywords[i]; i++) {
        if (strlen(keywords[i]) == len && memcmp(text, keywords[i], len) == 0) {
            return keywords[i];
        }
    }
    return NULL;
}

// Parse a textual TS type into a CBMType. Pragmatic v1: handle the common cases
// (identifier, qualified.identifier, T[], T<U,V>, Promise<T>, T | U, T & U, predefined).
// Anything more complex falls back to NAMED with the original text.
//
// Trims leading whitespace, leading ":" (TS type-annotation prefix produced by
// `cbm_node_text` on a `type_annotation` AST node), and trailing whitespace/`;`.
static const CBMType *parse_ts_type_text(CBMArena *arena, const char *text, const char *module_qn) {
    if (!text || !text[0])
        return cbm_type_unknown();

    // Strip leading whitespace, then a leading ':' (type annotation), then more whitespace.
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r')
        text++;
    if (*text == ':')
        text++;
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r')
        text++;

    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == ' ' || text[len - 1] == '\t' || text[len - 1] == '\n' ||
                       text[len - 1] == '\r' || text[len - 1] == ';' || text[len - 1] == ','))
        len--;
    if (len == 0)
        return cbm_type_unknown();

    /* Dynamic budget (see g_ts_type_budget): charge proportional to this
     * slice; on exhaustion degrade to UNKNOWN instead of grinding. */
    if (g_ts_type_budget >= 0) {
        const int64_t charge = 1 + (int64_t)(len / 16);
        if (charge > g_ts_type_budget) {
            g_ts_type_budget = 0;
            if (!g_ts_type_budget_warned) {
                g_ts_type_budget_warned = true;
                fprintf(stderr,
                        "  [tslsp] type-text parse budget exhausted (module %s); "
                        "returning unknown\n",
                        module_qn ? module_qn : "?");
            }
            return cbm_type_unknown();
        }
        g_ts_type_budget -= charge;
    }

    // Function type `(params) => returnType` (TS function type literal).
    if (text[0] == '(') {
        int depth = 0;
        size_t close = (size_t)-1;
        for (size_t i = 0; i < len; i++) {
            if (text[i] == '(')
                depth++;
            else if (text[i] == ')') {
                depth--;
                if (depth == 0) {
                    close = i;
                    break;
                }
            }
        }
        if (close == (size_t)-1)
            return cbm_type_unknown();
        size_t after = close + 1;
        while (after < len && (text[after] == ' ' || text[after] == '\t'))
            after++;
        if (after + 2 <= len && text[after] == '=' && text[after + 1] == '>') {
            // Parse return type.
            const char *ret_text = text + after + 2;
            const CBMType *ret = parse_ts_type_text(arena, ret_text, module_qn);

            // Parse params: split by top-level commas, each "name: type" or just "type".
            const char *fn_param_names[16] = {0};
            const CBMType *fn_param_types[16] = {0};
            int pc = 0;
            const char *params_text = text + 1;
            size_t params_len = close - 1;
            if (params_len > 0) {
                size_t start = 0;
                int pdepth = 0;
                for (size_t i = 0; i <= params_len && pc < 15; i++) {
                    char c = (i < params_len) ? params_text[i] : ',';
                    if (c == '(' || c == '<' || c == '[')
                        pdepth++;
                    else if (c == ')' || c == '>' || c == ']')
                        pdepth--;
                    else if (c == ',' && pdepth == 0) {
                        if (i > start) {
                            char *part = cbm_arena_strndup(arena, params_text + start, i - start);
                            char *colon = strchr(part, ':');
                            if (colon) {
                                *colon = '\0';
                                const char *nm = part;
                                while (*nm == ' ' || *nm == '\t')
                                    nm++;
                                size_t nl = strlen(nm);
                                while (nl > 0 && (nm[nl - 1] == ' ' || nm[nl - 1] == '?'))
                                    nl--;
                                fn_param_names[pc] = cbm_arena_strndup(arena, nm, nl);
                                fn_param_types[pc] =
                                    parse_ts_type_text(arena, colon + 1, module_qn);
                            } else {
                                fn_param_names[pc] = cbm_arena_sprintf(arena, "_%d", pc);
                                fn_param_types[pc] = parse_ts_type_text(arena, part, module_qn);
                            }
                            pc++;
                        }
                        start = i + 1;
                    }
                }
            }
            fn_param_names[pc] = NULL;
            fn_param_types[pc] = NULL;
            const CBMType *rets[2] = {ret, NULL};
            return cbm_type_func(arena, fn_param_names, fn_param_types, rets);
        }
        // Parens without arrow → return UNKNOWN.
        return cbm_type_unknown();
    }

    // Object type literal `{...}` and other unhandled — return UNKNOWN.
    if (text[0] == '{')
        return cbm_type_unknown();

    // TS polymorphic `this` return type: emit a TYPE_PARAM("this") sentinel that
    // ts_eval_expr_type / lookup_method substitute back to the actual receiver at
    // call site. Used by fluent-builder patterns: `class C { a(): this { ... } }`.
    if (len == 4 && memcmp(text, "this", 4) == 0) {
        return cbm_type_type_param(arena, "this");
    }

    // Conditional type `T extends U ? X : Y` — split on top-level " extends "
    // (followed downstream by " ? " and " : "). Detection: must have all three
    // keywords at depth 0, in order.
    {
        int depth = 0;
        size_t ext_pos = (size_t)-1;
        size_t q_pos = (size_t)-1;
        size_t colon_pos = (size_t)-1;
        for (size_t i = 0; i < len; i++) {
            char c = text[i];
            if (c == '<' || c == '[' || c == '(')
                depth++;
            else if (c == '>' || c == ']' || c == ')')
                depth--;
            if (depth != 0)
                continue;
            if (ext_pos == (size_t)-1 && i > 0 && text[i] == ' ' && i + 9 <= len &&
                memcmp(text + i, " extends ", 9) == 0) {
                ext_pos = i;
                i += 8;
                continue;
            }
            if (ext_pos != (size_t)-1 && q_pos == (size_t)-1 && i + 3 <= len && text[i] == ' ' &&
                text[i + 1] == '?' && text[i + 2] == ' ') {
                q_pos = i;
                i += 2;
                continue;
            }
            if (q_pos != (size_t)-1 && colon_pos == (size_t)-1 && i + 3 <= len && text[i] == ' ' &&
                text[i + 1] == ':' && text[i + 2] == ' ') {
                colon_pos = i;
                break;
            }
        }
        if (ext_pos != (size_t)-1 && q_pos != (size_t)-1 && colon_pos != (size_t)-1) {
            char *check_text = cbm_arena_strndup(arena, text, ext_pos);
            char *extends_text =
                cbm_arena_strndup(arena, text + ext_pos + 9, q_pos - (ext_pos + 9));
            char *true_text = cbm_arena_strndup(arena, text + q_pos + 3, colon_pos - (q_pos + 3));
            char *false_text =
                cbm_arena_strndup(arena, text + colon_pos + 3, len - (colon_pos + 3));
            const CBMType *check = parse_ts_type_text(arena, check_text, module_qn);
            const CBMType *extends = parse_ts_type_text(arena, extends_text, module_qn);
            const CBMType *true_branch = parse_ts_type_text(arena, true_text, module_qn);
            const CBMType *false_branch = parse_ts_type_text(arena, false_text, module_qn);
            return cbm_type_conditional(arena, check, extends, true_branch, false_branch);
        }
    }

    // `infer X` — emit CBM_TYPE_INFER. Only meaningful inside conditional `extends`
    // patterns; emitted standalone here and matched later by eval_conditional.
    if (len > 6 && memcmp(text, "infer ", 6) == 0) {
        const char *rest = text + 6;
        while (*rest == ' ' || *rest == '\t')
            rest++;
        const char *end = rest;
        while (*end && *end != ' ' && *end != '\t')
            end++;
        char *name = cbm_arena_strndup(arena, rest, (size_t)(end - rest));
        return cbm_type_infer(arena, name);
    }

    // `keyof T` — emit CBM_TYPE_KEYOF for downstream evaluation.
    if (len > 6 && memcmp(text, "keyof ", 6) == 0) {
        const char *rest = text + 6;
        while (*rest == ' ' || *rest == '\t')
            rest++;
        char *rest_term = cbm_arena_strdup(arena, rest);
        const CBMType *operand = parse_ts_type_text(arena, rest_term, module_qn);
        return cbm_type_keyof(arena, operand);
    }

    // `typeof X` in type position — emit CBM_TYPE_TYPEOF_QUERY.
    if (len > 7 && memcmp(text, "typeof ", 7) == 0) {
        const char *rest = text + 7;
        while (*rest == ' ' || *rest == '\t')
            rest++;
        return cbm_type_typeof_query(arena, rest);
    }

    // Tuple `[T, U]` — first char `[`, balanced. Build TUPLE.
    if (text[0] == '[' && len >= 2 && text[len - 1] == ']') {
        const char *inner_text = text + 1;
        size_t inner_len = len - 2;
        const CBMType *elems[16] = {0};
        int ec = 0;
        size_t start = 0;
        int depth = 0;
        for (size_t i = 0; i <= inner_len && ec < 15; i++) {
            char c = (i < inner_len) ? inner_text[i] : ',';
            if (c == '<' || c == '[')
                depth++;
            else if (c == '>' || c == ']')
                depth--;
            else if (c == ',' && depth == 0) {
                char *part = cbm_arena_strndup(arena, inner_text + start, i - start);
                elems[ec++] = parse_ts_type_text(arena, part, module_qn);
                start = i + 1;
            }
        }
        elems[ec] = NULL;
        return cbm_type_tuple(arena, elems, ec);
    }

    // Top-level UNION ` | ` or INTERSECTION ` & ` — split at depth 0 (outside <>, []).
    {
        int depth = 0;
        const CBMType *members[16] = {0};
        int mc = 0;
        size_t start = 0;
        bool is_union = false;
        bool is_inter = false;
        for (size_t i = 0; i < len; i++) {
            char c = text[i];
            if (c == '<' || c == '[')
                depth++;
            else if (c == '>' || c == ']')
                depth--;
            else if (depth == 0 && (c == '|' || c == '&') && i > 0 &&
                     (text[i - 1] == ' ' || text[i - 1] == '\t')) {
                if (mc < 15) {
                    char *part = cbm_arena_strndup(arena, text + start, i - start);
                    members[mc++] = parse_ts_type_text(arena, part, module_qn);
                }
                if (c == '|')
                    is_union = true;
                else
                    is_inter = true;
                start = i + 1;
            }
        }
        if (mc > 0 && (is_union || is_inter)) {
            // Cap mirrors the in-loop guard: members[16] holds at most 15
            // real entries + the trailing NULL sentinel. Without this guard,
            // a union/intersection with >=16 members overflows the array
            // (UBSan: index 16 out of bounds for 'const CBMType *[16]').
            if (mc < 15) {
                char *part = cbm_arena_strndup(arena, text + start, len - start);
                members[mc++] = parse_ts_type_text(arena, part, module_qn);
            }
            members[mc] = NULL;
            return is_union ? cbm_type_union(arena, members, mc)
                            : cbm_type_intersection(arena, members, mc);
        }
    }

    // Builtins / predefined type keywords.
    const char *keyword = cbm_ts_type_keyword(text, len);
    if (keyword) {
        return cbm_type_builtin(arena, keyword);
    }

    // Trailing `[]` → Array<elem>. Strip and recurse.
    if (len >= 2 && text[len - 1] == ']' && text[len - 2] == '[') {
        char *inner = cbm_arena_strndup(arena, text, len - 2);
        const CBMType *elem = parse_ts_type_text(arena, inner, module_qn);
        const CBMType *args[2] = {elem, NULL};
        return cbm_type_template(arena, "Array", args, 1);
    }

    // Generic instantiation `Foo<...>` — find balanced `<...>` at the end.
    if (len > 2 && text[len - 1] == '>') {
        int depth = 0;
        size_t open = (size_t)-1;
        for (size_t i = len; i-- > 0;) {
            char c = text[i];
            if (c == '>')
                depth++;
            else if (c == '<') {
                depth--;
                if (depth == 0) {
                    open = i;
                    break;
                }
            }
        }
        if (open != (size_t)-1 && open > 0) {
            char *base = cbm_arena_strndup(arena, text, open);
            const char *args_text = text + open + 1;
            size_t args_len = (len - 1) - (open + 1);
            // Split args by top-level commas.
            const CBMType *args[16] = {0};
            int arg_count = 0;
            size_t start = 0;
            int adepth = 0;
            for (size_t i = 0; i <= args_len && arg_count < 15; i++) {
                char c = (i < args_len) ? args_text[i] : ',';
                if (c == '<')
                    adepth++;
                else if (c == '>')
                    adepth--;
                else if (c == ',' && adepth == 0) {
                    char *part = cbm_arena_strndup(arena, args_text + start, i - start);
                    args[arg_count++] = parse_ts_type_text(arena, part, module_qn);
                    start = i + 1;
                }
            }
            args[arg_count] = NULL;
            // Qualify project-local generic bases against the current module so
            // `Container<number>` becomes TEMPLATE("test.main.Container", [number]).
            // Stdlib bases (Array, Promise, Map, Set, Object) stay bare so they match
            // the stdlib registration.
            const char *qualified_base = base;
            static const char *const stdlib_names[] = {
                "Array",
                "Promise",
                "Map",
                "Set",
                "WeakMap",
                "WeakSet",
                "ReadonlyArray",
                "Iterable",
                "Iterator",
                "Generator",
                "AsyncIterable",
                "AsyncIterator",
                "AsyncGenerator",
                "Object",
                "String",
                "Number",
                "Boolean",
                "BigInt",
                "Symbol",
                "Function",
                "Date",
                "RegExp",
                "Error",
                "Partial",
                "Required",
                "Readonly",
                "Pick",
                "Omit",
                "Record",
                "Exclude",
                "Extract",
                "NonNullable",
                "Parameters",
                "ReturnType",
                "Awaited",
                "ThisType",
                "InstanceType",
                "ConstructorParameters",
                "Uppercase",
                "Lowercase",
                "Capitalize",
                "Uncapitalize",
                "NodeList",
                "HTMLCollection",
                NULL,
            };
            bool is_stdlib = false;
            for (int sl = 0; stdlib_names[sl]; sl++) {
                if (strcmp(base, stdlib_names[sl]) == 0) {
                    is_stdlib = true;
                    break;
                }
            }
            if (!is_stdlib && module_qn && strchr(base, '.') == NULL && base[0] >= 'A' &&
                base[0] <= 'Z') {
                qualified_base = cbm_arena_sprintf(arena, "%s.%s", module_qn, base);
            }
            return cbm_type_template(arena, qualified_base, args, arg_count);
        }
    }

    // Qualified identifier (a.b.c) → NAMED with whatever text we have. Caller-side lookup
    // will check both the QN as-given and module-qualified variants.
    if (module_qn && strchr(text, '.') == NULL) {
        // Stdlib names stay bare so they match the stdlib registration QNs.
        static const char *const bare_stdlib_names[] = {
            "Array",
            "Promise",
            "Map",
            "Set",
            "WeakMap",
            "WeakSet",
            "ReadonlyArray",
            "Iterable",
            "Iterator",
            "Generator",
            "AsyncIterable",
            "AsyncIterator",
            "AsyncGenerator",
            "Object",
            "String",
            "Number",
            "Boolean",
            "BigInt",
            "Symbol",
            "Function",
            "Date",
            "RegExp",
            "Error",
            "Math",
            "JSON",
            "console",
            // DOM essentials
            "Element",
            "HTMLElement",
            "Document",
            "Window",
            "Node",
            "EventTarget",
            "Event",
            "Response",
            "Request",
            "Headers",
            "URL",
            "URLSearchParams",
            "FormData",
            "Blob",
            "File",
            "NodeList",
            "HTMLCollection",
            "JSX",
            NULL,
        };
        char *terminated = cbm_arena_strndup(arena, text, len);
        if (!terminated)
            return cbm_type_unknown();
        for (int i = 0; bare_stdlib_names[i]; i++) {
            if (strcmp(terminated, bare_stdlib_names[i]) == 0) {
                return cbm_type_named(arena, terminated);
            }
        }
        // Bare uppercase identifier — qualify against the current module if it looks
        // like a TypeIdent. Lower-case names are likely params/values, fall back.
        if ((terminated[0] >= 'A' && terminated[0] <= 'Z')) {
            const char *qn = cbm_arena_sprintf(arena, "%s.%s", module_qn, terminated);
            return cbm_type_named(arena, qn);
        }
        return cbm_type_named(arena, terminated);
    }
    return cbm_type_named(arena, cbm_arena_strndup(arena, text, len));
}

typedef struct {
    const char *module_qn;
} CBMTSLSPSignatureParserContext;

static const CBMType *cbm_ts_lsp_parse_signature_param_text(CBMArena *arena, const char *text,
                                                            void *parser_ctx) {
    const CBMTSLSPSignatureParserContext *ctx = (const CBMTSLSPSignatureParserContext *)parser_ctx;
    const char *module_qn = ctx && ctx->module_qn ? ctx->module_qn : "";
    return parse_ts_type_text(arena, text, module_qn);
}

// Return param-type CBMType array from a CBMDefinition's param_types text array.
static const CBMType **parse_param_types_array(CBMArena *arena, const char **texts,
                                               const char *module_qn) {
    if (!texts)
        return NULL;
    int count = 0;
    while (texts[count])
        count++;
    if (count == 0)
        return NULL;
    const CBMType **arr =
        (const CBMType **)cbm_arena_alloc(arena, (size_t)(count + 1) * sizeof(const CBMType *));
    if (!arr)
        return NULL;
    for (int i = 0; i < count; i++) {
        arr[i] = parse_ts_type_text(arena, texts[i], module_qn);
    }
    arr[count] = NULL;
    return arr;
}

// ── Partial structural subtyping (relater) ────────────────────────────────────
//
// Answers `is A assignable to B?` for the subset of TS types we support. Modeled
// loosely on typescript-go's `internal/checker/relater.go` but limited to the cases
// that matter for call-edge resolution. NOT a full type-checker — many edge cases
// return false rather than recursing into undecidable territory.
//
// Used by:
// - Conditional type evaluation (`T extends U ? X : Y`)
// - Generic constraint checks (`<T extends Animal>`)
// - Future overload-by-types refinement
//
// Rules implemented:
// - any/unknown/never on either side: liberal acceptance
// - NAMED == NAMED: equal QN OR walk the source's `embedded_types` (extends chain)
// - BUILTIN: identical name; LITERAL("string", X) ≤ BUILTIN("string"), etc.
// - TUPLE: same arity, element-wise
// - UNION source: every member assignable to target
// - UNION target: source assignable to any member
// - INTERSECTION source: any member assignable to target
// - INTERSECTION target: source assignable to all members
// - FUNC: param contravariance, return covariance, parameter-count tolerance
// - TEMPLATE: same name + each arg assignable
// - TYPE_PARAM: same name → true; otherwise check constraint when known
// - ALIAS: resolve and recurse
// - any UNKNOWN type: false
//
// Cycle/depth guard: max 64 nested calls. Pair-cache keyed on pointer identity
// (sufficient given arena-stable types within a single resolver pass).

#define TS_RELATER_MAX_DEPTH 64
#define TS_RELATER_CACHE_SIZE 256

typedef struct {
    const CBMType *a;
    const CBMType *b;
    int8_t result; // -1 = unknown, 0 = false, 1 = true
} TSRelaterCacheSlot;

static int ts_is_assignable_inner(TSLSPContext *ctx, const CBMType *a, const CBMType *b, int depth,
                                  TSRelaterCacheSlot *cache);

static const CBMType *ts_relater_unwrap(const CBMType *t) {
    if (!t)
        return t;
    if (t->kind == CBM_TYPE_ALIAS)
        return cbm_type_resolve_alias(t);
    return t;
}

static bool ts_builtin_compatible(const char *a, const char *b) {
    if (!a || !b)
        return false;
    if (strcmp(a, b) == 0)
        return true;
    // `any` and `unknown` accept anything (handled by caller before this).
    return false;
}

static bool ts_literal_promotes_to_builtin(const CBMType *lit, const CBMType *bi) {
    if (!lit || lit->kind != CBM_TYPE_TS_LITERAL || !lit->data.literal_ts.tag)
        return false;
    if (!bi || bi->kind != CBM_TYPE_BUILTIN || !bi->data.builtin.name)
        return false;
    return strcmp(lit->data.literal_ts.tag, bi->data.builtin.name) == 0;
}

static bool ts_class_extends(TSLSPContext *ctx, const char *sub_qn, const char *super_qn,
                             int depth) {
    if (!ctx || !sub_qn || !super_qn)
        return false;
    if (depth > TS_RELATER_MAX_DEPTH)
        return false;
    if (strcmp(sub_qn, super_qn) == 0)
        return true;
    const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, sub_qn);
    if (!rt || !rt->embedded_types)
        return false;
    for (int i = 0; rt->embedded_types[i]; i++) {
        if (ts_class_extends(ctx, rt->embedded_types[i], super_qn, depth + 1))
            return true;
    }
    return false;
}

static int ts_is_assignable_inner(TSLSPContext *ctx, const CBMType *a, const CBMType *b, int depth,
                                  TSRelaterCacheSlot *cache) {
    if (depth > TS_RELATER_MAX_DEPTH)
        return 0;
    if (!a || !b)
        return 0;

    // Cache probe (pointer identity is sufficient — arena-stable within a resolver pass).
    int slot = (int)((((uintptr_t)a >> 4) ^ ((uintptr_t)b >> 4)) & (TS_RELATER_CACHE_SIZE - 1));
    if (cache[slot].a == a && cache[slot].b == b && cache[slot].result >= 0) {
        return cache[slot].result;
    }

    a = ts_relater_unwrap(a);
    b = ts_relater_unwrap(b);
    if (!a || !b)
        return 0;

    // any/unknown/never short-circuits.
    if (b->kind == CBM_TYPE_BUILTIN && b->data.builtin.name) {
        if (strcmp(b->data.builtin.name, "any") == 0 ||
            strcmp(b->data.builtin.name, "unknown") == 0)
            return 1;
    }
    if (a->kind == CBM_TYPE_BUILTIN && a->data.builtin.name) {
        if (strcmp(a->data.builtin.name, "any") == 0)
            return 1;
        if (strcmp(a->data.builtin.name, "never") == 0)
            return 1;
    }

    int result = 0;

    // Source unions: every member must be assignable to target.
    if (a->kind == CBM_TYPE_UNION && a->data.union_type.members) {
        result = 1;
        for (int i = 0; i < a->data.union_type.count; i++) {
            if (!ts_is_assignable_inner(ctx, a->data.union_type.members[i], b, depth + 1, cache)) {
                result = 0;
                break;
            }
        }
        goto done;
    }
    // Target unions: source assignable to any member.
    if (b->kind == CBM_TYPE_UNION && b->data.union_type.members) {
        for (int i = 0; i < b->data.union_type.count; i++) {
            if (ts_is_assignable_inner(ctx, a, b->data.union_type.members[i], depth + 1, cache)) {
                result = 1;
                break;
            }
        }
        goto done;
    }
    // Source intersection: any member assignable to target.
    if (a->kind == CBM_TYPE_INTERSECTION && a->data.union_type.members) {
        for (int i = 0; i < a->data.union_type.count; i++) {
            if (ts_is_assignable_inner(ctx, a->data.union_type.members[i], b, depth + 1, cache)) {
                result = 1;
                break;
            }
        }
        goto done;
    }
    // Target intersection: source assignable to all members.
    if (b->kind == CBM_TYPE_INTERSECTION && b->data.union_type.members) {
        result = 1;
        for (int i = 0; i < b->data.union_type.count; i++) {
            if (!ts_is_assignable_inner(ctx, a, b->data.union_type.members[i], depth + 1, cache)) {
                result = 0;
                break;
            }
        }
        goto done;
    }

    if (a->kind != b->kind) {
        // Cross-kind rules: LITERAL → BUILTIN, NAMED-class → NAMED-class via extends.
        if (a->kind == CBM_TYPE_TS_LITERAL && b->kind == CBM_TYPE_BUILTIN) {
            result = ts_literal_promotes_to_builtin(a, b) ? 1 : 0;
            goto done;
        }
        // TYPE_PARAM source: check constraint if known.
        if (a->kind == CBM_TYPE_TYPE_PARAM) {
            // Without registered constraint info available here, treat as "unknown" (fail).
            result = 0;
            goto done;
        }
        result = 0;
        goto done;
    }

    // Same-kind cases.
    switch (a->kind) {
    case CBM_TYPE_NAMED: {
        const char *aqn = a->data.named.qualified_name;
        const char *bqn = b->data.named.qualified_name;
        if (!aqn || !bqn) {
            result = 0;
            break;
        }
        if (strcmp(aqn, bqn) == 0) {
            result = 1;
            break;
        }
        // class hierarchy: A extends B?
        result = ts_class_extends(ctx, aqn, bqn, 0) ? 1 : 0;
        break;
    }
    case CBM_TYPE_BUILTIN:
        result = ts_builtin_compatible(a->data.builtin.name, b->data.builtin.name) ? 1 : 0;
        break;
    case CBM_TYPE_TS_LITERAL:
        if (a->data.literal_ts.tag && b->data.literal_ts.tag &&
            strcmp(a->data.literal_ts.tag, b->data.literal_ts.tag) == 0 &&
            a->data.literal_ts.value && b->data.literal_ts.value &&
            strcmp(a->data.literal_ts.value, b->data.literal_ts.value) == 0) {
            result = 1;
        } else {
            result = 0;
        }
        break;
    case CBM_TYPE_TUPLE: {
        int ac = a->data.tuple.count;
        int bc = b->data.tuple.count;
        if (ac != bc) {
            result = 0;
            break;
        }
        result = 1;
        for (int i = 0; i < ac; i++) {
            if (!ts_is_assignable_inner(ctx, a->data.tuple.elems[i], b->data.tuple.elems[i],
                                        depth + 1, cache)) {
                result = 0;
                break;
            }
        }
        break;
    }
    case CBM_TYPE_TEMPLATE: {
        const char *an = a->data.template_type.template_name;
        const char *bn = b->data.template_type.template_name;
        if (!an || !bn || strcmp(an, bn) != 0) {
            result = 0;
            break;
        }
        int ac = a->data.template_type.arg_count;
        int bcount = b->data.template_type.arg_count;
        if (ac != bcount) {
            result = 0;
            break;
        }
        result = 1;
        for (int i = 0; i < ac; i++) {
            if (!ts_is_assignable_inner(ctx, a->data.template_type.template_args[i],
                                        b->data.template_type.template_args[i], depth + 1, cache)) {
                result = 0;
                break;
            }
        }
        break;
    }
    case CBM_TYPE_FUNC: {
        // Return covariance.
        const CBMType *aret = (a->data.func.return_types && a->data.func.return_types[0])
                                  ? a->data.func.return_types[0]
                                  : NULL;
        const CBMType *bret = (b->data.func.return_types && b->data.func.return_types[0])
                                  ? b->data.func.return_types[0]
                                  : NULL;
        if (aret && bret && !ts_is_assignable_inner(ctx, aret, bret, depth + 1, cache)) {
            result = 0;
            break;
        }
        // Param contravariance + arity tolerance.
        int ap = 0, bp = 0;
        if (a->data.func.param_types)
            while (a->data.func.param_types[ap])
                ap++;
        if (b->data.func.param_types)
            while (b->data.func.param_types[bp])
                bp++;
        if (ap > bp) {
            result = 0;
            break;
        } // source needs more params than target supplies
        result = 1;
        for (int i = 0; i < ap; i++) {
            if (!ts_is_assignable_inner(ctx, b->data.func.param_types[i],
                                        a->data.func.param_types[i], depth + 1, cache)) {
                result = 0;
                break;
            }
        }
        break;
    }
    case CBM_TYPE_TYPE_PARAM: {
        const char *an = a->data.type_param.name;
        const char *bn = b->data.type_param.name;
        result = (an && bn && strcmp(an, bn) == 0) ? 1 : 0;
        break;
    }
    default:
        result = 0;
        break;
    }

done:
    cache[slot].a = a;
    cache[slot].b = b;
    cache[slot].result = (int8_t)result;
    return result;
}

// Public entry point. Allocates a small per-call cache on the stack.
static bool ts_is_assignable(TSLSPContext *ctx, const CBMType *a, const CBMType *b) {
    if (!ctx || !a || !b)
        return false;
    TSRelaterCacheSlot cache[TS_RELATER_CACHE_SIZE];
    for (int i = 0; i < TS_RELATER_CACHE_SIZE; i++) {
        cache[i].a = NULL;
        cache[i].b = NULL;
        cache[i].result = -1;
    }
    return ts_is_assignable_inner(ctx, a, b, 0, cache) ? true : false;
}

// ── Type evaluation ───────────────────────────────────────────────────────────

// `infer X` constraint solver — pattern-matches `source` against `pattern` (which
// may contain CBM_TYPE_INFER nodes) and records bindings into a small fixed-size
// table. Returns true on full match, false otherwise. Bindings table is OWNED by
// caller (typically stack-allocated).
typedef struct {
    const char *name;
    const CBMType *binding;
} TSInferBinding;

#define TS_INFER_MAX 8

static bool match_with_infer(TSLSPContext *ctx, const CBMType *source, const CBMType *pattern,
                             TSInferBinding *binds, int *bind_count, int depth) {
    if (depth > 16 || !source || !pattern)
        return false;

    // Pattern is `infer X`: bind X to source.
    if (pattern->kind == CBM_TYPE_INFER) {
        if (*bind_count >= TS_INFER_MAX)
            return false;
        const char *nm = pattern->data.infer.name;
        if (!nm)
            return false;
        // Re-bind same name → require identical existing binding (else fail).
        for (int i = 0; i < *bind_count; i++) {
            if (binds[i].name && strcmp(binds[i].name, nm) == 0) {
                return ts_is_assignable(ctx, source, binds[i].binding) &&
                       ts_is_assignable(ctx, binds[i].binding, source);
            }
        }
        binds[*bind_count].name = nm;
        binds[*bind_count].binding = source;
        (*bind_count)++;
        return true;
    }

    // Same kind required for structural recursion.
    if (source->kind != pattern->kind) {
        // Non-INFER pattern with different kind: fall back to assignability.
        return ts_is_assignable(ctx, source, pattern);
    }

    switch (pattern->kind) {
    case CBM_TYPE_TEMPLATE: {
        const char *sn = source->data.template_type.template_name;
        const char *pn = pattern->data.template_type.template_name;
        if (!sn || !pn || strcmp(sn, pn) != 0)
            return false;
        int sc = source->data.template_type.arg_count;
        int pc = pattern->data.template_type.arg_count;
        if (sc != pc)
            return false;
        for (int i = 0; i < pc; i++) {
            if (!match_with_infer(ctx, source->data.template_type.template_args[i],
                                  pattern->data.template_type.template_args[i], binds, bind_count,
                                  depth + 1))
                return false;
        }
        return true;
    }
    case CBM_TYPE_TUPLE: {
        int sc = source->data.tuple.count;
        int pc = pattern->data.tuple.count;
        if (sc != pc)
            return false;
        for (int i = 0; i < pc; i++) {
            if (!match_with_infer(ctx, source->data.tuple.elems[i], pattern->data.tuple.elems[i],
                                  binds, bind_count, depth + 1))
                return false;
        }
        return true;
    }
    case CBM_TYPE_FUNC: {
        const CBMType *sret =
            source->data.func.return_types ? source->data.func.return_types[0] : NULL;
        const CBMType *pret =
            pattern->data.func.return_types ? pattern->data.func.return_types[0] : NULL;
        if (sret && pret && !match_with_infer(ctx, sret, pret, binds, bind_count, depth + 1))
            return false;
        // Param-by-param match (positionally).
        int sp = 0, pp = 0;
        if (source->data.func.param_types)
            while (source->data.func.param_types[sp])
                sp++;
        if (pattern->data.func.param_types)
            while (pattern->data.func.param_types[pp])
                pp++;
        if (sp != pp)
            return sp >= pp; // tolerate source having more params than pattern
        for (int i = 0; i < pp; i++) {
            if (!match_with_infer(ctx, source->data.func.param_types[i],
                                  pattern->data.func.param_types[i], binds, bind_count, depth + 1))
                return false;
        }
        return true;
    }
    default:
        return ts_is_assignable(ctx, source, pattern);
    }
}

// Substitute `infer X` bindings into a type tree (recursive).
static const CBMType *subst_infer_bindings(TSLSPContext *ctx, const CBMType *t,
                                           const TSInferBinding *binds, int bind_count, int depth) {
    if (!t || depth > 16 || bind_count == 0)
        return t;
    // TYPE_PARAM matching the bound name → replace with binding's type.
    if (t->kind == CBM_TYPE_TYPE_PARAM && t->data.type_param.name) {
        for (int i = 0; i < bind_count; i++) {
            if (binds[i].name && strcmp(binds[i].name, t->data.type_param.name) == 0) {
                return binds[i].binding;
            }
        }
        return t;
    }
    // NAMED matching the bound name (the parser may module-qualify single-letter
    // names like `U` to `module.U` since it doesn't know about active infer binds).
    // Match on the bare short name.
    if (t->kind == CBM_TYPE_NAMED && t->data.named.qualified_name) {
        const char *qn = t->data.named.qualified_name;
        const char *dot = strrchr(qn, '.');
        const char *bare = dot ? dot + 1 : qn;
        for (int i = 0; i < bind_count; i++) {
            if (binds[i].name && strcmp(binds[i].name, bare) == 0) {
                return binds[i].binding;
            }
        }
        return t;
    }
    if (t->kind == CBM_TYPE_TEMPLATE && t->data.template_type.template_args &&
        t->data.template_type.arg_count > 0) {
        int ac = t->data.template_type.arg_count;
        const CBMType **new_args = (const CBMType **)cbm_arena_alloc(
            ctx->arena, (size_t)(ac + 1) * sizeof(const CBMType *));
        if (!new_args)
            return t;
        for (int i = 0; i < ac; i++) {
            new_args[i] = subst_infer_bindings(ctx, t->data.template_type.template_args[i], binds,
                                               bind_count, depth + 1);
        }
        new_args[ac] = NULL;
        return cbm_type_template(ctx->arena, t->data.template_type.template_name, new_args, ac);
    }
    if (t->kind == CBM_TYPE_TUPLE && t->data.tuple.count > 0) {
        int n = t->data.tuple.count;
        const CBMType **new_elems = (const CBMType **)cbm_arena_alloc(
            ctx->arena, (size_t)(n + 1) * sizeof(const CBMType *));
        if (!new_elems)
            return t;
        for (int i = 0; i < n; i++) {
            new_elems[i] =
                subst_infer_bindings(ctx, t->data.tuple.elems[i], binds, bind_count, depth + 1);
        }
        new_elems[n] = NULL;
        return cbm_type_tuple(ctx->arena, new_elems, n);
    }
    return t;
}

// Walk a type tree to detect any CBM_TYPE_INFER nodes.
static bool contains_infer(const CBMType *t, int depth) {
    if (!t || depth > 32)
        return false;
    if (t->kind == CBM_TYPE_INFER)
        return true;
    if (t->kind == CBM_TYPE_TEMPLATE && t->data.template_type.template_args) {
        for (int i = 0; i < t->data.template_type.arg_count; i++) {
            if (contains_infer(t->data.template_type.template_args[i], depth + 1))
                return true;
        }
    }
    if (t->kind == CBM_TYPE_TUPLE && t->data.tuple.elems) {
        for (int i = 0; i < t->data.tuple.count; i++) {
            if (contains_infer(t->data.tuple.elems[i], depth + 1))
                return true;
        }
    }
    if (t->kind == CBM_TYPE_FUNC) {
        if (t->data.func.return_types) {
            for (int i = 0; t->data.func.return_types[i]; i++) {
                if (contains_infer(t->data.func.return_types[i], depth + 1))
                    return true;
            }
        }
        if (t->data.func.param_types) {
            for (int i = 0; t->data.func.param_types[i]; i++) {
                if (contains_infer(t->data.func.param_types[i], depth + 1))
                    return true;
            }
        }
    }
    return false;
}

// Evaluate a CBM_TYPE_CONDITIONAL `T extends U ? X : Y`. With distribution: when T is
// a UNION, evaluate per member and union the results. Uses the partial relater for
// the extends check.
static const CBMType *eval_conditional(TSLSPContext *ctx, const CBMType *t, int depth) {
    if (!t || t->kind != CBM_TYPE_CONDITIONAL || depth > 16)
        return t;
    const CBMType *check = t->data.conditional.check;
    const CBMType *extends = t->data.conditional.extends;
    const CBMType *tb = t->data.conditional.true_branch;
    const CBMType *fb = t->data.conditional.false_branch;
    if (!check || !extends)
        return t;

    // Distribution: when check is a UNION, evaluate per member and union results.
    if (check->kind == CBM_TYPE_UNION && check->data.union_type.members &&
        check->data.union_type.count > 0) {
        const CBMType **results = (const CBMType **)cbm_arena_alloc(
            ctx->arena, (size_t)(check->data.union_type.count + 1) * sizeof(const CBMType *));
        if (!results)
            return t;
        int n = 0;
        for (int i = 0; i < check->data.union_type.count; i++) {
            const CBMType *member = check->data.union_type.members[i];
            const CBMType *sub = cbm_type_conditional(ctx->arena, member, extends, tb, fb);
            results[n++] = eval_conditional(ctx, sub, depth + 1);
        }
        results[n] = NULL;
        if (n == 1)
            return results[0];
        return cbm_type_union(ctx->arena, results, n);
    }

    // `infer X` in extends pattern: pattern-match check against extends, capturing
    // bindings, then substitute them in the true_branch.
    if (contains_infer(extends, 0)) {
        TSInferBinding binds[TS_INFER_MAX] = {{0}};
        int bind_count = 0;
        if (match_with_infer(ctx, check, extends, binds, &bind_count, 0)) {
            return subst_infer_bindings(ctx, tb, binds, bind_count, 0);
        }
        return fb;
    }

    // Non-distributive: single resolution.
    bool yes = ts_is_assignable(ctx, check, extends);
    return yes ? tb : fb;
}

// Resolve a CBMType against the registry's alias chain when it's a NAMED type that's a
// pure alias (`type Foo = Bar`). Also evaluates inline conditional types.
static const CBMType *simplify_type(TSLSPContext *ctx, const CBMType *t) {
    if (!t || !ctx || !ctx->registry)
        return t;
    if (t->kind == CBM_TYPE_CONDITIONAL) {
        const CBMType *evaluated = eval_conditional(ctx, t, 0);
        if (evaluated && evaluated != t)
            return simplify_type(ctx, evaluated);
        return t;
    }
    if (t->kind == CBM_TYPE_ALIAS)
        return cbm_type_resolve_alias(t);
    if (t->kind != CBM_TYPE_NAMED)
        return t;
    for (int i = 0; i < 16; i++) {
        if (!t || t->kind != CBM_TYPE_NAMED)
            return t;
        const CBMRegisteredType *rt =
            cbm_registry_lookup_type(ctx->registry, t->data.named.qualified_name);
        if (!rt || !rt->alias_of)
            return t;
        t = cbm_type_named(ctx->arena, rt->alias_of);
    }
    return t;
}

/* cbm_scope_lookup intentionally collapses an absent binding and an UNKNOWN
 * binding to the same type. Reference resolution needs the stronger question:
 * even an untyped local/parameter shadows an import and must block promotion. */
static const CBMScope *ts_scope_binding_owner(const CBMScope *scope, const char *name) {
    if (!name) {
        return NULL;
    }
    for (const CBMScope *s = scope; s; s = s->parent) {
        if (cbm_scope_lookup_local(s, name)) {
            return s;
        }
    }
    return NULL;
}

static bool ts_scope_has_binding(const CBMScope *scope, const char *name) {
    return ts_scope_binding_owner(scope, name) != NULL;
}

/* The member an import binding names in its module: the exported name of a
 * renamed named import (`foo` for `import { foo as bar }`, #2297), else the
 * binding itself. Callers have already matched `local` to an import binding. */
static const char *ts_import_export_name(const TSLSPContext *ctx, const char *local) {
    if (!ctx || !local)
        return local;
    for (int i = 0; i < ctx->import_alias_count; i++) {
        if (strcmp(ctx->import_alias_locals[i], local) == 0)
            return ctx->import_alias_exports[i];
    }
    return local;
}

/* True when `local` is bound by a namespace import (`import * as local`). */
static bool ts_is_namespace_import(const TSLSPContext *ctx, const char *local) {
    if (!ctx || !local)
        return false;
    for (int i = 0; i < ctx->namespace_import_count; i++) {
        if (strcmp(ctx->namespace_import_locals[i], local) == 0)
            return true;
    }
    return false;
}

static bool ts_has_named_import(const TSLSPContext *ctx, const char *local) {
    for (int i = 0; i < ctx->import_alias_count; i++) {
        if (strcmp(ctx->import_alias_locals[i], local) == 0)
            return true;
    }
    return false;
}

static const char *ts_exact_export_qn(const char *binding) {
    return binding && binding[0] == CBM_TS_EXACT_EXPORT_PREFIX[0] ? binding + 1 : NULL;
}

static const char *ts_export_instance_qn(const char *binding) {
    return binding && binding[0] == CBM_TS_EXPORT_INSTANCE_PREFIX[0] ? binding + 1 : NULL;
}

/* Full QN of an imported symbol. An import value is normally the module QN
 * (symbol = module + "." + name), but may already be the symbol QN. When the
 * module QN ends in ".name" the spelling is ambiguous: `Foo.ts` exporting
 * `Foo` (module `x.Foo`, symbol `x.Foo.Foo`) looks exactly like an
 * already-qualified value. Treating it as the symbol typed every imported
 * same-name class as its module (#1354), so the registry decides: a
 * registered `module.name` wins, else the value is the symbol. Two hashed
 * lookups on a finalized/sealed registry, only in the ambiguous case. */
static const char *ts_import_symbol_qn(TSLSPContext *ctx, const char *module_qn, const char *name) {
    if (!ctx || !module_qn || !name) {
        return NULL;
    }
    const char *export_qn = ts_exact_export_qn(module_qn);
    if (export_qn)
        return export_qn;
    if (ts_export_instance_qn(module_qn))
        return NULL;
    const char *library = ts_library_module(module_qn);
    if (library) {
        const char *package = strncmp(library, "__cbm_lib.playwright.", 21) == 0
                                  ? "__cbm_lib.playwright"
                                  : strcmp(name, "Buffer") == 0 ? "__cbm_lib.node"
                                                               : "__cbm_lib.web";
        const char *type = cbm_arena_sprintf(ctx->arena, "%s.%s", package, name);
        if (cbm_registry_lookup_type(ctx->registry, type))
            return type;
    }
    const char *appended = cbm_arena_sprintf(ctx->arena, "%s.%s", module_qn, name);
    size_t module_len = strlen(module_qn);
    size_t name_len = strlen(name);
    if (module_len > name_len + 1 && module_qn[module_len - name_len - 1] == '.' &&
        strcmp(module_qn + module_len - name_len, name) == 0) {
        if (appended && (cbm_registry_lookup_type(ctx->registry, appended) ||
                         cbm_registry_lookup_func(ctx->registry, appended))) {
            return appended;
        }
        return module_qn;
    }
    return appended;
}

/* Same-file function values use only the exact current-module QN. No short-name,
 * suffix, overload-arity, or project-wide uniqueness fallback is admissible. */
static const CBMRegisteredFunc *ts_exact_same_module_function(TSLSPContext *ctx, const char *name) {
    if (!ctx || !ctx->registry || !ctx->module_qn || !name ||
        ctx->isolated_page_context || ts_scope_has_binding(ctx->current_scope, name)) {
        return NULL;
    }
    const char *full_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name);
    return full_qn ? cbm_registry_lookup_func(ctx->registry, full_qn) : NULL;
}

static bool ts_node_require_available(const TSLSPContext *ctx) {
    return ctx && !ctx->isolated_page_context && !ctx->require_shadowed &&
           ctx->written_functions && !cbm_scope_contains(ctx->written_functions, "require") &&
           !ts_scope_has_binding(ctx->current_scope, "require");
}

/* Return a function only when the local import binding maps to one unambiguous
 * module and that module contains the exact QN of the member the binding names
 * (the exported name for `import { foo as bar }`). A renamed import of a name
 * the module does not export fails closed and remains USAGE. */
static const CBMRegisteredFunc *ts_exact_imported_function(TSLSPContext *ctx, const char *name) {
    if (!ctx || !ctx->registry || !name || ts_scope_has_binding(ctx->current_scope, name)) {
        return NULL;
    }
    const char *matched_module = NULL;
    for (int i = ctx->isolated_page_context ? -1 : ts_import_first(ctx, name); i >= 0;
         i = ts_import_next(ctx, name, i)) {
        const char *local = ctx->import_local_names ? ctx->import_local_names[i] : NULL;
        const char *module_qn = ctx->import_module_qns ? ctx->import_module_qns[i] : NULL;
        if (!local || !module_qn || strcmp(local, name) != 0) {
            continue;
        }
        if (matched_module && strcmp(matched_module, module_qn) != 0) {
            return NULL;
        }
        matched_module = module_qn;
    }
    if (!matched_module) {
        return NULL;
    }
    const char *full_qn =
        ts_import_symbol_qn(ctx, matched_module, ts_import_export_name(ctx, name));
    return full_qn ? cbm_registry_lookup_func(ctx->registry, full_qn) : NULL;
}

static void ts_block_shadowed_reference_usage(TSLSPContext *ctx, const char *name, TSNode site) {
    if (!ctx || ctx->collecting_callback_facts || !ctx->usages || !name ||
        !ctx->enclosing_func_qn || ts_node_is_null(site)) {
        return;
    }
    const CBMScope *binding_scope = ts_scope_binding_owner(ctx->current_scope, name);
    if (!binding_scope) {
        return;
    }
    uint32_t start = ts_node_start_byte(site);
    uint32_t end = ts_node_end_byte(site);
    for (int i = 0; i < ctx->usages->count; i++) {
        CBMUsage *usage = &ctx->usages->items[i];
        if (usage->kind == CBM_USAGE_VALUE && usage->may_be_call_reference && usage->ref_name &&
            usage->enclosing_func_qn && strcmp(usage->ref_name, name) == 0 &&
            strcmp(usage->enclosing_func_qn, ctx->enclosing_func_qn) == 0 &&
            usage->site_start_byte == start && usage->site_end_byte == end) {
            usage->semantic_reference_blocked = true;
            usage->semantic_reference_local_shadow |=
                ctx->isolated_page_context || binding_scope->parent != NULL;
            return;
        }
    }
}

static const CBMType *type_of_identifier(TSLSPContext *ctx, const char *name, TSNode site) {
    if (!ctx || !name)
        return cbm_type_unknown();

    // Scope lookup (params, locals).
    const CBMType *t = cbm_scope_lookup(ctx->current_scope, name);
    if (ts_scope_has_binding(ctx->current_scope, name))
        return t ? t : cbm_type_unknown();

    const char *candidate = ctx->module_qn && !ctx->isolated_page_context
                                ? cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name)
                                : NULL;
    const CBMRegisteredFunc *module_func = candidate ? cbm_registry_lookup_func(ctx->registry, candidate) : NULL;
    TSProgramCallableVisibility visibility = module_func
        ? ts_program_callable_visibility(ctx, site, name, module_func->qualified_name)
        : TS_PROGRAM_CALLABLE_UNCHANGED;
    if (visibility == TS_PROGRAM_CALLABLE_SHADOWED)
        return cbm_type_unknown();

    // Imports: bare identifier matching an import binding. Compute the full symbol QN
    // and look it up in the registry. If it's a registered func, return its signature;
    // if it's a registered type, return NAMED. Falls back to NAMED(module_qn) for
    // namespace-style imports where no specific symbol matches.
    for (int i = ctx->isolated_page_context ? -1 : ts_import_first(ctx, name); i >= 0;
         i = ts_import_next(ctx, name, i)) {
        const char *local = ctx->import_local_names ? ctx->import_local_names[i] : NULL;
        const char *mqn = ctx->import_module_qns ? ctx->import_module_qns[i] : NULL;
        if (!local || !mqn || strcmp(local, name) != 0)
            continue;

        const char *instance = ts_export_instance_qn(mqn);
        if (instance)
            return cbm_registry_lookup_type(ctx->registry, instance)
                       ? cbm_type_named(ctx->arena, instance) : cbm_type_unknown();
        const char *library = ts_library_module(mqn);
        if (library && ts_has_named_import(ctx, name)) {
            const char *member = ts_import_export_name(ctx, name);
            const CBMType *value = lookup_member_type(
                ctx, cbm_type_named(ctx->arena, library), member);
            if (!cbm_type_is_unknown(value))
                return value;
        }
        // Construct the full symbol QN using the same convention as exact
        // imported function-value resolution.
        const char *full_qn = ts_import_symbol_qn(ctx, mqn, ts_import_export_name(ctx, name));

        // Try the symbol lookup precedence: registered func, then registered type.
        const CBMRegisteredFunc *f = cbm_registry_lookup_func(ctx->registry, full_qn);
        if (f && f->signature)
            return f->signature;
        const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, full_qn);
        if (rt)
            return cbm_type_named(ctx->arena, full_qn);

        // No specific match — fall back to NAMED(module_qn), which is correct for
        // namespace-style imports (`import * as foo from './foo'`).
        return cbm_type_named(ctx->arena, library ? library : mqn);
    }

    // Module-local function or class.
    if (candidate) {
        const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, candidate);
        if (rt)
            return cbm_type_named(ctx->arena, candidate);
        if (visibility == TS_PROGRAM_CALLABLE_UNCHANGED && module_func && module_func->signature)
            return module_func->signature;
    }

    const CBMType *global = ts_library_global(ctx, name);
    if (global)
        return global;

    // Global / stdlib bare-name lookup (Promise, Array, Map, Set, console, JSON, Object, ...).
    // The TS stdlib registers these with QN equal to the bare name.
    {
        const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, name);
        if (rt)
            return cbm_type_named(ctx->arena, name);
        const CBMRegisteredFunc *f = cbm_registry_lookup_func(ctx->registry, name);
        if (f && f->signature)
            return f->signature;
    }

    return cbm_type_unknown();
}

// Map BUILTIN type names to their wrapper class for method dispatch.
// `"x".split(...)` works because TS treats string primitives as having String prototype.
static const char *builtin_wrapper_class(TSLSPContext *ctx, const char *builtin_name) {
    if (!builtin_name)
        return NULL;
    if (strcmp(builtin_name, "string") == 0)
        return ctx->has_library_facts ? "__cbm_lib.ecma.String" : "String";
    if (strcmp(builtin_name, "number") == 0)
        return "Number";
    if (strcmp(builtin_name, "boolean") == 0)
        return "Boolean";
    if (strcmp(builtin_name, "bigint") == 0)
        return "BigInt";
    if (strcmp(builtin_name, "symbol") == 0)
        return "Symbol";
    return NULL;
}

// Look up a property `name` on a receiver type. Returns the property type or UNKNOWN.
#define TS_LSP_MAX_MEMBER_DEPTH 64
#define TS_LSP_INLINE_VISITED_TYPES 16

typedef struct {
    const char *qn;
    int depth;
} TSVisitedType;

struct TSLookupState {
    TSVisitedType inline_visited[TS_LSP_INLINE_VISITED_TYPES];
    TSVisitedType *visited;
    int visited_count;
    int visited_capacity;
#ifdef CBM_ENABLE_TEST_SEAMS
    int steps;
#endif
};

/* A named type needs another visit only when reached along a shallower path.
 * Grow the visited table rather than silently dropping entries at a fixed cap:
 * the depth bound then limits each named type to at most 64 admitted visits. */
static bool ts_lookup_visit_named(CBMArena *arena, TSLookupState *state, const char *qn,
                                  int depth) {
    for (int i = 0; i < state->visited_count; i++) {
        if (strcmp(state->visited[i].qn, qn) == 0) {
            if (state->visited[i].depth <= depth)
                return false;
            state->visited[i].depth = depth;
            return true;
        }
    }
    if (!state->visited) {
        state->visited = state->inline_visited;
        state->visited_capacity = TS_LSP_INLINE_VISITED_TYPES;
    } else if (state->visited_count == state->visited_capacity) {
        int capacity = state->visited_capacity * 2;
        TSVisitedType *larger =
            (TSVisitedType *)cbm_arena_alloc(arena, (size_t)capacity * sizeof(*larger));
        if (!larger) {
            fprintf(stderr, "[tslsp] lookup visited allocation failed\n");
            return false;
        }
        memcpy(larger, state->visited, (size_t)state->visited_count * sizeof(*larger));
        state->visited = larger;
        state->visited_capacity = capacity;
    }
    state->visited[state->visited_count++] = (TSVisitedType){.qn = qn, .depth = depth};
    return true;
}

static const CBMType *lookup_member_type_at(TSLSPContext *ctx, const CBMType *recv,
                                            const char *name, int depth, TSLookupState *state);

/* Depth and shallower-only named-type visits bound work on cyclic inheritance. */
static const CBMType *lookup_member_type(TSLSPContext *ctx, const CBMType *recv, const char *name) {
    TSLookupState state = {0};
    const CBMType *result = lookup_member_type_at(ctx, recv, name, 0, &state);
#ifdef CBM_ENABLE_TEST_SEAMS
    if (state.steps > g_ts_max_member_lookup_steps)
        g_ts_max_member_lookup_steps = state.steps;
#endif
    return result;
}

/* A getter (`get prop(): T`) evaluates to its return type on property access;
 * an ordinary method evaluates to its function signature. */
static const CBMType *ts_member_func_type(CBMArena *arena, const CBMRegisteredFunc *f) {
    if (!f || !f->signature)
        return cbm_type_unknown();
    if (f->flags & CBM_FUNC_FLAG_PROPERTY) {
        const CBMType *ret = return_type_of(arena, f->signature);
        return (ret && !cbm_type_is_unknown(ret)) ? ret : cbm_type_unknown();
    }
    return f->signature;
}

static const CBMType *lookup_member_type_at(TSLSPContext *ctx, const CBMType *recv,
                                            const char *name, int depth, TSLookupState *state) {
#ifdef CBM_ENABLE_TEST_SEAMS
    if (state)
        state->steps++;
#endif
    if (!ctx || !recv || !name || !state || depth >= TS_LSP_MAX_MEMBER_DEPTH)
        return cbm_type_unknown();
    const CBMType *base = simplify_type(ctx, recv);
    if (!base)
        return cbm_type_unknown();
    base = unwrap_passthrough_template(base);
    if (!base)
        return cbm_type_unknown();

    // BUILTIN primitives delegate to their wrapper class (e.g. string → String).
    if (base->kind == CBM_TYPE_BUILTIN) {
        const char *wrap = builtin_wrapper_class(ctx, base->data.builtin.name);
        if (wrap) {
            const CBMType *wrapped = cbm_type_named(ctx->arena, wrap);
            return lookup_member_type_at(ctx, wrapped, name, depth + 1, state);
        }
        return cbm_type_unknown();
    }

    if (base->kind == CBM_TYPE_TEMPLATE) {
        // Look up on the template name (e.g., "Array", "Promise"); generic params are
        // applied via cbm_type_substitute when we know the registered type's params.
        const CBMRegisteredType *rt =
            cbm_registry_lookup_type(ctx->registry, base->data.template_type.template_name);
        if (rt) {
            // Field?
            if (rt->field_names && rt->field_types) {
                for (int i = 0; rt->field_names[i]; i++) {
                    if (strcmp(rt->field_names[i], name) == 0) {
                        return cbm_type_substitute(ctx->arena, rt->field_types[i],
                                                   rt->type_param_names,
                                                   base->data.template_type.template_args);
                    }
                }
            }
            // Method?
            if (rt->method_qns && rt->method_names) {
                for (int i = 0; rt->method_names[i]; i++) {
                    if (strcmp(rt->method_names[i], name) == 0) {
                        const CBMRegisteredFunc *f =
                            cbm_registry_lookup_func(ctx->registry, rt->method_qns[i]);
                        const CBMType *mt = ts_member_func_type(ctx->arena, f);
                        if (!cbm_type_is_unknown(mt)) {
                            return cbm_type_substitute(ctx->arena, mt, rt->type_param_names,
                                                       base->data.template_type.template_args);
                        }
                    }
                }
            }
        }
        /* Not in the type's own lists (a type registered from another file carries
         * no method list, and bases are not walked here): look the member up on the
         * generic by name, as for a plain named type, unsubstituted. */
        if (base->data.template_type.template_name)
            return lookup_member_type_at(
                ctx, cbm_type_named(ctx->arena, base->data.template_type.template_name), name,
                depth + 1, state);
        return cbm_type_unknown();
    }

    if (base->kind == CBM_TYPE_OBJECT_LIT) {
        if (base->data.object_lit.prop_names && base->data.object_lit.prop_types) {
            for (int i = 0; base->data.object_lit.prop_names[i]; i++) {
                if (strcmp(base->data.object_lit.prop_names[i], name) == 0) {
                    return base->data.object_lit.prop_types[i];
                }
            }
        }
        return cbm_type_unknown();
    }

    if (base->kind == CBM_TYPE_UNION) {
        // Try each branch; if any has the member, return that. (Pragmatic v1 — returns
        // first hit instead of building a union of results.)
        if (base->data.union_type.members) {
            for (int i = 0; i < base->data.union_type.count; i++) {
                if (depth + 1 >= TS_LSP_MAX_MEMBER_DEPTH)
                    break;
                const CBMType *m = lookup_member_type_at(ctx, base->data.union_type.members[i],
                                                         name, depth + 1, state);
                if (!cbm_type_is_unknown(m))
                    return m;
            }
        }
        return cbm_type_unknown();
    }

    if (base->kind == CBM_TYPE_INTERSECTION) {
        if (base->data.union_type.members) {
            for (int i = 0; i < base->data.union_type.count; i++) {
                if (depth + 1 >= TS_LSP_MAX_MEMBER_DEPTH)
                    break;
                const CBMType *m = lookup_member_type_at(ctx, base->data.union_type.members[i],
                                                         name, depth + 1, state);
                if (!cbm_type_is_unknown(m))
                    return m;
            }
        }
        return cbm_type_unknown();
    }

    if (base->kind != CBM_TYPE_NAMED)
        return cbm_type_unknown();

    const char *recv_qn = base->data.named.qualified_name;
    if (!recv_qn)
        return cbm_type_unknown();
    if (!ts_lookup_visit_named(ctx->arena, state, recv_qn, depth))
        return cbm_type_unknown();
    const CBMRegisteredType *rt = cbm_registry_resolve_alias(ctx->registry, recv_qn);
    if (!rt) {
        rt = cbm_registry_lookup_type(ctx->registry, recv_qn);
        if (!rt)
            return cbm_type_unknown();
    }

    // Direct field lookup.
    if (rt->field_names && rt->field_types) {
        for (int i = 0; rt->field_names[i]; i++) {
            if (strcmp(rt->field_names[i], name) == 0)
                return rt->field_types[i];
        }
    }
    // Method lookup -> getter return type for accessors, FUNC type otherwise.
    if (rt->method_qns && rt->method_names) {
        for (int i = 0; rt->method_names[i]; i++) {
            if (strcmp(rt->method_names[i], name) == 0) {
                const CBMRegisteredFunc *f =
                    cbm_registry_lookup_func(ctx->registry, rt->method_qns[i]);
                return ts_member_func_type(ctx->arena, f);
            }
        }
    }
    /* Cross-file classes carry no method_names_str list; look up methods
     * registered by receiver_type directly (mirrors lookup_method_at). */
    {
        const char *owner_qn = rt->qualified_name ? rt->qualified_name : recv_qn;
        const CBMRegisteredFunc *f =
            cbm_registry_lookup_method_aliased(ctx->registry, owner_qn, name);
        if (f) {
            return ts_member_func_type(ctx->arena, f);
        }
    }
    // Walk extends/implements.
    if (rt->embedded_types) {
        for (int i = 0; rt->embedded_types[i]; i++) {
            if (depth + 1 >= TS_LSP_MAX_MEMBER_DEPTH)
                break;
            const CBMType *parent = cbm_type_named(ctx->arena, rt->embedded_types[i]);
            const CBMType *m = lookup_member_type_at(ctx, parent, name, depth + 1, state);
            if (!cbm_type_is_unknown(m))
                return m;
        }
    }
    return cbm_type_unknown();
}

// TS utility types like Partial<T>, Readonly<T>, Required<T> are essentially
// transformations on T's properties — for call-edge resolution they pass through
// to T's own method/property surface. NonNullable<T> also unwraps to T.
static const CBMType *unwrap_passthrough_template(const CBMType *t) {
    if (!t || t->kind != CBM_TYPE_TEMPLATE)
        return t;
    const char *name = t->data.template_type.template_name;
    if (!name || !t->data.template_type.template_args || t->data.template_type.arg_count < 1)
        return t;
    // Single-arg utility types pass through to T's surface for method dispatch.
    if (strcmp(name, "Partial") == 0 || strcmp(name, "Required") == 0 ||
        strcmp(name, "Readonly") == 0 || strcmp(name, "NonNullable") == 0 ||
        strcmp(name, "Pick") == 0 || strcmp(name, "Omit") == 0 || strcmp(name, "Awaited") == 0) {
        return t->data.template_type.template_args[0];
    }
    // ReturnType<F>: when F is FUNC, surface F's return type for method dispatch.
    if (strcmp(name, "ReturnType") == 0) {
        const CBMType *f = t->data.template_type.template_args[0];
        if (f && f->kind == CBM_TYPE_FUNC && f->data.func.return_types &&
            f->data.func.return_types[0]) {
            return f->data.func.return_types[0];
        }
        return t;
    }
    // Exclude<T, U> / Extract<T, U>: T is a union; for method dispatch we treat the
    // result as T itself (any member's common methods still resolve via union dispatch).
    if (strcmp(name, "Exclude") == 0 || strcmp(name, "Extract") == 0) {
        return t->data.template_type.template_args[0];
    }
    // Promise<T> intentionally NOT unwrapped — methods (then/catch/finally) live on
    // the Promise registration. await-expression unwraps via ts_eval_expr_type.
    return t;
}

/* Depth-guarded entry, same contract as lookup_member_type: the method walk
 * recurses through wrapper classes, union members and the extends/implements
 * chain. A cyclic chain (#1743: the Effect idiom `class Service extends
 * Context.Service<Service, I>()(...)` whose base resolved to the class itself)
 * recursed without bound and overflowed the resolver thread's stack. Past the
 * cap the method is simply not found. */
static const CBMRegisteredFunc *lookup_method(TSLSPContext *ctx, const CBMType *recv,
                                              const char *method_name) {
    TSLookupState state = {0};
    const CBMRegisteredFunc *result = lookup_method_at(ctx, recv, method_name, 0, &state);
#ifdef CBM_ENABLE_TEST_SEAMS
    if (state.steps > g_ts_max_method_lookup_steps)
        g_ts_max_method_lookup_steps = state.steps;
#endif
    return result;
}

/* Depth and shallower-only named-type visits bound cyclic inheritance work. */
static const CBMRegisteredFunc *lookup_method_at(TSLSPContext *ctx, const CBMType *recv,
                                                 const char *method_name, int depth,
                                                 TSLookupState *state) {
#ifdef CBM_ENABLE_TEST_SEAMS
    if (state)
        state->steps++;
#endif
    if (!ctx || !recv || !method_name || !state || depth >= TS_LSP_MAX_MEMBER_DEPTH)
        return NULL;
    const CBMType *base = simplify_type(ctx, recv);
    if (!base)
        return NULL;
    base = unwrap_passthrough_template(base);
    if (!base)
        return NULL;

    // BUILTIN primitives → look up via the wrapper class (string → String, etc.).
    if (base->kind == CBM_TYPE_BUILTIN) {
        const char *wrap = builtin_wrapper_class(ctx, base->data.builtin.name);
        if (wrap) {
            const CBMType *wrapped = cbm_type_named(ctx->arena, wrap);
            return lookup_method_at(ctx, wrapped, method_name, depth + 1, state);
        }
        return NULL;
    }

    if (ctx->debug) {
        const char *base_qn = (base->kind == CBM_TYPE_NAMED) ? base->data.named.qualified_name
                              : (base->kind == CBM_TYPE_TEMPLATE)
                                  ? base->data.template_type.template_name
                                  : "<other>";
        fprintf(stderr, "[ts_lsp] lookup_method: recv_kind=%d recv_qn=%s method=%s\n",
                (int)base->kind, base_qn ? base_qn : "(null)", method_name);
    }

    if (base->kind == CBM_TYPE_TEMPLATE) {
        const CBMRegisteredType *rt =
            cbm_registry_lookup_type(ctx->registry, base->data.template_type.template_name);
        if (rt && rt->method_qns && rt->method_names) {
            for (int i = 0; rt->method_names[i]; i++) {
                if (strcmp(rt->method_names[i], method_name) == 0) {
                    return cbm_registry_lookup_func(ctx->registry, rt->method_qns[i]);
                }
            }
        }
        /* As for a named type: by receiver, then the bases (a type registered from
         * another file carries no method list). */
        if (base->data.template_type.template_name)
            return lookup_method_at(
                ctx, cbm_type_named(ctx->arena, base->data.template_type.template_name),
                method_name, depth + 1, state);
    }

    if (base->kind == CBM_TYPE_UNION || base->kind == CBM_TYPE_INTERSECTION) {
        if (base->data.union_type.members) {
            for (int i = 0; i < base->data.union_type.count; i++) {
                if (depth + 1 >= TS_LSP_MAX_MEMBER_DEPTH)
                    break;
                const CBMRegisteredFunc *f = lookup_method_at(ctx, base->data.union_type.members[i],
                                                              method_name, depth + 1, state);
                if (f)
                    return f;
            }
        }
        return NULL;
    }

    if (base->kind != CBM_TYPE_NAMED)
        return NULL;
    const char *recv_qn = base->data.named.qualified_name;
    if (!recv_qn)
        return NULL;

    if (!ts_lookup_visit_named(ctx->arena, state, recv_qn, depth))
        return NULL;

    const CBMRegisteredFunc *f =
        cbm_registry_lookup_method_aliased(ctx->registry, recv_qn, method_name);
    if (f)
        return f;

    // Walk extends/implements via the registered type.
    const CBMRegisteredType *rt = cbm_registry_lookup_type(ctx->registry, recv_qn);
    if (rt && rt->embedded_types) {
        for (int i = 0; rt->embedded_types[i]; i++) {
            if (depth + 1 >= TS_LSP_MAX_MEMBER_DEPTH)
                break;
            const CBMType *parent = cbm_type_named(ctx->arena, rt->embedded_types[i]);
            const CBMRegisteredFunc *pf =
                lookup_method_at(ctx, parent, method_name, depth + 1, state);
            if (pf)
                return pf;
        }
    }
    return NULL;
}

/* Select one overload for both edge emission and call-expression return
 * typing.  The first lookup preserves wrapper/alias/inheritance/template/union
 * traversal; its receiver identifies the concrete overload set. */
static const CBMRegisteredFunc *ts_lookup_method_for_call(TSLSPContext *ctx, const CBMType *recv,
                                                          const char *method_name, TSNode args) {
    const CBMRegisteredFunc *fallback = lookup_method(ctx, recv, method_name);
    if (!fallback || !fallback->receiver_type)
        return fallback;

    int arg_count = ts_node_is_null(args) ? 0 : (int)ts_node_named_child_count(args);
    const CBMRegisteredFunc *selected = NULL;
    if (arg_count > 0 && arg_count <= 16) {
        const CBMType *arg_types[16] = {0};
        for (int i = 0; i < arg_count; i++) {
            arg_types[i] = ts_eval_expr_type(ctx, ts_node_named_child(args, (uint32_t)i));
        }
        selected = cbm_registry_lookup_method_by_types(ctx->registry, fallback->receiver_type,
                                                       method_name, arg_types, arg_count);
    } else {
        selected = cbm_registry_lookup_method_by_args(ctx->registry, fallback->receiver_type,
                                                      method_name, arg_count);
    }
    return selected ? selected : fallback;
}

/* Select a free function/namespace export by the same ordered argument types
 * used for method overloads.  Edge emission and expression return typing must
 * share this decision; otherwise the graph can point at one overload while a
 * chained call is typed from another. */
static const CBMRegisteredFunc *ts_lookup_symbol_for_call(TSLSPContext *ctx, const char *module_qn,
                                                          const char *symbol_name, TSNode args) {
    if (!ctx || !ctx->registry || !module_qn || !symbol_name)
        return NULL;

    /* Import maps may carry either a module QN or a symbol QN. Let the
     * registry distinguish target.js exporting target from a symbol QN
     * before stripping the suffix required by the overload APIs. */
    const char *lookup_module = module_qn;
    size_t module_len = strlen(module_qn);
    size_t symbol_len = strlen(symbol_name);
    if (module_len > symbol_len + 1 && module_qn[module_len - symbol_len - 1] == '.' &&
        strcmp(module_qn + module_len - symbol_len, symbol_name) == 0 &&
        ts_import_symbol_qn(ctx, module_qn, symbol_name) == module_qn) {
        lookup_module = cbm_arena_strndup(ctx->arena, module_qn, module_len - symbol_len - 1);
    }

    int arg_count = ts_node_is_null(args) ? 0 : (int)ts_node_named_child_count(args);
    const CBMRegisteredFunc *selected = NULL;
    if (arg_count > 0 && arg_count <= 16) {
        const CBMType *arg_types[16] = {0};
        for (int i = 0; i < arg_count; i++)
            arg_types[i] = ts_eval_expr_type(ctx, ts_node_named_child(args, (uint32_t)i));
        selected = cbm_registry_lookup_symbol_by_types(ctx->registry, lookup_module, symbol_name,
                                                       arg_types, arg_count);
    }
    if (!selected) {
        selected = cbm_registry_lookup_symbol_by_args(ctx->registry, lookup_module, symbol_name,
                                                      arg_count);
    }
    return selected;
}

static const CBMRegisteredFunc *ts_lookup_import_for_call(TSLSPContext *ctx, const char *binding,
                                                          const char *name, TSNode args) {
    const char *qn = ts_exact_export_qn(binding);
    return qn ? cbm_registry_lookup_func(ctx->registry, qn)
              : ts_lookup_symbol_for_call(ctx, binding, name, args);
}

/* Map one local import binding to its module.  Duplicate bindings from
 * different modules are ambiguous and deliberately fail closed. */
static const char *ts_import_module_for_local(TSLSPContext *ctx, const char *local_name,
                                              bool *out_matched) {
    if (out_matched)
        *out_matched = false;
    if (!ctx || !local_name || ctx->isolated_page_context)
        return NULL;
    const char *matched = NULL;
    for (int i = ts_import_first(ctx, local_name); i >= 0; i = ts_import_next(ctx, local_name, i)) {
        const char *local = ctx->import_local_names ? ctx->import_local_names[i] : NULL;
        const char *module_qn = ctx->import_module_qns ? ctx->import_module_qns[i] : NULL;
        if (!local || !module_qn || strcmp(local, local_name) != 0)
            continue;
        if (out_matched)
            *out_matched = true;
        if (matched && strcmp(matched, module_qn) != 0)
            return NULL;
        matched = module_qn;
    }
    return matched;
}

/* The registered type a dotted name reaches through an import binding:
 * `M.Svc` with `import * as M from "./m"` names m.Svc, as `Svc` alone does
 * with `import { Svc } from "./m"`. A namespace import binds the module
 * itself; a named import binds the symbol it names, which must then be a
 * registered type. NULL when the head is not an unambiguous import binding,
 * is shadowed by a local, names neither a namespace nor a class, or the
 * result is not a registered type, so callers keep their own spelling. */
static const char *ts_import_qualified_type_qn(TSLSPContext *ctx, const char *dotted) {
    const char *dot = dotted ? strchr(dotted, '.') : NULL;
    if (!ctx || !dot || dot == dotted || !dot[1])
        return NULL;
    char *head = cbm_arena_strndup(ctx->arena, dotted, (size_t)(dot - dotted));
    if (!head || ts_scope_has_binding(ctx->current_scope, head))
        return NULL;
    const char *module = ts_import_module_for_local(ctx, head, NULL);
    if (!module)
        return NULL;
    /* A namespace import names the module itself, even when the module also
     * exports a class of the same name (`import * as Svc` over Svc.ts with
     * `export class Svc`). Any other binding names a symbol, which must be a
     * registered type: `new api.Client()` on `import { api }` is a member of a
     * value, not the module's class. */
    const char *base = module;
    if (!ts_is_namespace_import(ctx, head)) {
        base = ts_import_symbol_qn(ctx, module, ts_import_export_name(ctx, head));
        if (!base || !cbm_registry_lookup_type(ctx->registry, base))
            return NULL;
    }
    const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", base, dot + 1);
    return qn && cbm_registry_lookup_type(ctx->registry, qn) ? qn : NULL;
}

static bool ts_node_builtin_name(const char *name, size_t length) {
    static const char *const builtins[] = {
        "assert", "assert/strict", "async_hooks", "buffer", "child_process", "cluster",
        "console", "crypto", "dgram", "diagnostics_channel", "dns", "dns/promises", "domain",
        "events", "fs", "fs/promises", "http", "http2", "https", "inspector", "module", "net",
        "os", "path", "path/posix", "path/win32", "perf_hooks", "process", "punycode",
        "querystring", "readline", "readline/promises", "repl", "stream", "stream/consumers",
        "stream/promises", "stream/web", "string_decoder", "sys", "timers", "timers/promises",
        "tls", "trace_events", "tty", "url", "util", "util/types", "v8", "vm", "wasi",
        "worker_threads", "zlib"
    };
    for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
        if (strlen(builtins[i]) == length && memcmp(name, builtins[i], length) == 0)
            return true;
    }
    return false;
}

static bool ts_module_is_node_builtin(const char *module) {
    return module && (strncmp(module, "node:", 5) == 0 ||
                      ts_node_builtin_name(module, strlen(module)));
}

static bool ts_source_is(TSLSPContext *ctx, TSNode node, const char *text) {
    if (ts_node_is_null(node))
        return false;
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    return end - start == strlen(text) && memcmp(ctx->source + start, text, end - start) == 0;
}

typedef enum { TS_LOAD_NONE, TS_LOAD_BUILTIN, TS_LOAD_RELATIVE } TSNodeLoad;

static TSNode ts_node_require_argument(TSLSPContext *ctx, TSNode call) {
    if (!node_kind_is(call, "call_expression") ||
        !ts_source_is(ctx, ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function")),
                      "require") ||
        !ts_node_is_null(ts_node_child_by_field_name(call, "optional_chain",
                                                     TS_LSP_FIELD_LEN("optional_chain"))))
        return (TSNode){0};
    TSNode args = ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments"));
    TSNode arg = ts_node_named_child(args, 0);
    return ts_node_named_child_count(args) == 1 && node_kind_is(arg, "string") ? arg : (TSNode){0};
}

static bool ts_node_child_process(TSLSPContext *ctx, TSNode call) {
    TSNode arg = ts_node_require_argument(ctx, call);
    return ts_source_is(ctx, arg, "'child_process'") ||
           ts_source_is(ctx, arg, "\"child_process\"") ||
           ts_source_is(ctx, arg, "'node:child_process'") ||
           ts_source_is(ctx, arg, "\"node:child_process\"");
}

static TSNodeLoad ts_node_load(TSLSPContext *ctx, TSNode call) {
    TSNode arg = ts_node_require_argument(ctx, call);
    if (ts_node_is_null(arg))
        return TS_LOAD_NONE;
    uint32_t start = ts_node_start_byte(arg), length = ts_node_end_byte(arg) - start;
    const char *source = ctx->source + start;
    if (((length >= 4 && memcmp(source + 1, "./", 2) == 0) ||
         (length >= 5 && memcmp(source + 1, "../", 3) == 0)) &&
        !memchr(source + 1, '\\', length - 2))
        return TS_LOAD_RELATIVE;
    if (length < sizeof("'node:a'") - 1 || memcmp(source + 1, "node:", 5) != 0)
        return TS_LOAD_NONE;
    size_t name_length = length - 7;
    if (ts_node_builtin_name(source + 6, name_length) ||
        (name_length == 4 && memcmp(source + 6, "test", 4) == 0))
        return TS_LOAD_BUILTIN;
    return TS_LOAD_NONE;
}

static bool ts_node_load_binding(TSNode pattern) {
    if (node_kind_is(pattern, "identifier"))
        return true;
    if (!node_kind_is(pattern, "object_pattern"))
        return false;
    TSTreeCursor cursor = ts_tree_cursor_new(pattern);
    bool valid = true;
    for (bool more = ts_tree_cursor_goto_first_child(&cursor); more;
         more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        TSNode item = ts_tree_cursor_current_node(&cursor);
        if (!ts_node_is_named(item))
            continue;
        CBM_LSP_WORK(1);
        if (!node_kind_is(item, "shorthand_property_identifier_pattern") &&
            !(node_kind_is(item, "pair_pattern") &&
              node_kind_is(ts_node_child_by_field_name(item, "key", TS_LSP_FIELD_LEN("key")),
                           "property_identifier") &&
              node_kind_is(ts_node_child_by_field_name(item, "value", TS_LSP_FIELD_LEN("value")),
                           "identifier"))) {
            valid = false;
            break;
        }
    }
    ts_tree_cursor_delete(&cursor);
    return valid;
}

static uint32_t ts_leading_commonjs_loads(TSLSPContext *ctx, TSNode root, bool allow_child_process) {
    if (!ctx->js_mode || !ctx->file_defs || !ctx->file_defs->count || ts_node_has_error(root))
        return 0;
    const CBMDefinition *mod = &ctx->file_defs->items[0];
    const char *path = mod->file_path;
    size_t length = path ? strlen(path) : 0;
    bool cjs = length >= 4 && strcmp(path + length - 4, ".cjs") == 0;
    bool js = length >= 3 && strcmp(path + length - 3, ".js") == 0;
    if ((!cjs && !(js && allow_child_process)) || !mod->label || strcmp(mod->label, "Module") != 0)
        return 0;
    // Earlier user code or an unknown module could replace the loader.
    uint32_t end = 0;
    for (uint32_t i = 0; i < ts_node_named_child_count(root); ++i) {
        TSNode statement = ts_node_named_child(root, i);
        if (ts_node_is_extra(statement) || node_kind_is(statement, "hash_bang_line") ||
            node_kind_is(statement, "function_declaration") ||
            (node_kind_is(statement, "expression_statement") &&
             node_kind_is(ts_node_named_child(statement, 0), "string")))
            continue;
        if (!node_kind_is(statement, "lexical_declaration") ||
            !node_kind_is(ts_node_child(statement, 0), "const"))
            break;
        for (uint32_t j = 0; j < ts_node_named_child_count(statement); ++j) {
            TSNode decl = ts_node_named_child(statement, j);
            if (ts_node_is_extra(decl))
                continue;
            TSNode value = ts_node_child_by_field_name(decl, "value", TS_LSP_FIELD_LEN("value"));
            TSNode name = ts_node_child_by_field_name(decl, "name", TS_LSP_FIELD_LEN("name"));
            if (node_kind_is(name, "identifier") && node_kind_is(value, "array") &&
                ts_node_named_child_count(value) == 0)
                continue;
            if (!ts_node_load_binding(name))
                return end;
            bool child_process = allow_child_process && ts_node_child_process(ctx, value);
            TSNodeLoad load = child_process ? TS_LOAD_BUILTIN : ts_node_load(ctx, value);
            if (load != TS_LOAD_NONE) {
                if (!allow_child_process || (child_process && node_kind_is(name, "object_pattern")))
                    end = ts_node_end_byte(value);
                // The relative module can change loader state before the next initializer.
                if (load == TS_LOAD_RELATIVE)
                    return end;
                continue;
            }
            // The receiver's load precedes property access and argument evaluation.
            if (node_kind_is(value, "call_expression"))
                value = ts_node_child_by_field_name(value, "function", TS_LSP_FIELD_LEN("function"));
            if (node_kind_is(value, "member_expression")) {
                TSNode receiver = ts_node_child_by_field_name(value, "object",
                                                              TS_LSP_FIELD_LEN("object"));
                if (!allow_child_process && ts_node_load(ctx, receiver) != TS_LOAD_NONE)
                    return ts_node_end_byte(receiver);
            }
            return end;
        }
    }
    return end;
}

static bool ts_commonjs_prefix_contains(TSLSPContext *ctx, TSNode call) {
    if (ts_node_end_byte(call) > ctx->commonjs_load_end || ts_node_load(ctx, call) == TS_LOAD_NONE)
        return false;
    // A hoisted function can contain a call before the prefix's end byte and execute later.
    TSNode statement = call;
    TSNode parent = ts_node_parent(statement);
    while (!ts_node_is_null(parent) && !ts_node_eq(parent, ctx->file_root)) {
        statement = parent;
        parent = ts_node_parent(statement);
    }
    return !ts_node_is_null(parent) && node_kind_is(statement, "lexical_declaration");
}

static bool ts_commonjs_top_level_load(TSLSPContext *ctx, TSNode call) {
    TSNode value = call;
    TSNode decl = ts_node_parent(call);
    if (node_kind_is(decl, "member_expression") &&
        ts_node_eq(value, ts_node_child_by_field_name(decl, "object", TS_LSP_FIELD_LEN("object")))) {
        value = decl;
        decl = ts_node_parent(value);
        if (node_kind_is(decl, "call_expression") &&
            ts_node_eq(value, ts_node_child_by_field_name(decl, "function",
                                                        TS_LSP_FIELD_LEN("function")))) {
            value = decl;
            decl = ts_node_parent(value);
        }
    }
    TSNode statement = ts_node_parent(decl);
    return ctx->commonjs_load_end && node_kind_is(decl, "variable_declarator") &&
           ts_node_eq(value, ts_node_child_by_field_name(decl, "value", TS_LSP_FIELD_LEN("value"))) &&
           node_kind_is(statement, "lexical_declaration") &&
           node_kind_is(ts_node_child(statement, 0), "const") &&
           ts_node_eq(ts_node_parent(statement), ctx->file_root) &&
           ts_node_load(ctx, call) != TS_LOAD_NONE;
}

static const char *ts_commonjs_callable(TSLSPContext *ctx, TSNode decl) {
    TSNode load = ts_node_child_by_field_name(decl, "value", TS_LSP_FIELD_LEN("value"));
    if (!ctx->commonjs_load_end || !node_kind_is(load, "call_expression") ||
        !ts_commonjs_top_level_load(ctx, load) ||
        !ts_commonjs_prefix_contains(ctx, load))
        return NULL;
    TSNode name = ts_node_child_by_field_name(decl, "name", TS_LSP_FIELD_LEN("name"));
    TSNode args = ts_node_child_by_field_name(load, "arguments", TS_LSP_FIELD_LEN("arguments"));
    TSNode module = ts_node_named_child(args, 0);
    if (ts_source_is(ctx, name, "assert") &&
        (ts_source_is(ctx, module, "'node:assert/strict'") ||
         ts_source_is(ctx, module, "\"node:assert/strict\"")))
        return "__cbm_lib.node.assert/strict.assert";
    if (!ts_source_is(ctx, module, "'node:test'") &&
        !ts_source_is(ctx, module, "\"node:test\""))
        return NULL;
    if (node_kind_is(name, "object_pattern") && ts_node_named_child_count(name) == 1)
        name = ts_node_named_child(name, 0);
    return ts_source_is(ctx, name, "test") ? "__cbm_lib.node.test.test" : NULL;
}

static const char *ts_commonjs_callable_blocker(const char *name) {
    return strcmp(name, "assert") == 0 ? "@node:assert" :
           strcmp(name, "test") == 0 ? "@node:test" : NULL;
}

static bool ts_commonjs_callable_admitted(TSLSPContext *ctx, const char *name) {
    const char *blocker = ts_commonjs_callable_blocker(name);
    return blocker && ctx->commonjs_load_end && ts_node_require_available(ctx) &&
           !cbm_scope_contains(ctx->written_functions, "@node:blocked") &&
           !cbm_scope_contains(ctx->written_functions, blocker) &&
           !cbm_scope_contains(ctx->written_functions, name);
}

static bool ts_commonjs_callable_target(const char *qn, const char *name) {
    return qn && ((strcmp(name, "assert") == 0 &&
                   strcmp(qn, "__cbm_lib.node.assert/strict.assert") == 0) ||
                  (strcmp(name, "test") == 0 && strcmp(qn, "__cbm_lib.node.test.test") == 0));
}

static bool ts_commonjs_process_pattern(TSLSPContext *ctx, TSNode decl) {
    if (!ctx->commonjs_process_load_end || !ts_node_require_available(ctx) ||
        cbm_scope_contains(ctx->written_functions, "@node:blocked") ||
        !node_kind_is(decl, "variable_declarator"))
        return false;
    TSNode statement = ts_node_parent(decl);
    if (!node_kind_is(statement, "lexical_declaration") ||
        !node_kind_is(ts_node_child(statement, 0), "const") ||
        !ts_node_eq(ts_node_parent(statement), ctx->file_root))
        return false;
    // ts_leading_commonjs_loads already checked every binding in this prefix.
    TSNode init = ts_node_child_by_field_name(decl, "value", TS_LSP_FIELD_LEN("value"));
    return ts_node_child_process(ctx, init) &&
           ts_node_end_byte(init) <= ctx->commonjs_process_load_end;
}

static const char *ts_commonjs_process_member(const char *member) {
    CBMImport import = {.local_name = member, .module_path = "child_process"};
    const cbm_spawn_api_t *api = cbm_spawn_match(CBM_LANG_JAVASCRIPT, member, &import, 1);
    return api ? api->api : NULL;
}

static bool ts_is_function_boundary(TSNode node);

static bool ts_commonjs_nested_load(TSLSPContext *ctx, TSNode call) {
    if (!ctx->commonjs_load_end || !ts_node_require_available(ctx) ||
        ts_node_load(ctx, call) == TS_LOAD_NONE)
        return false;
    bool nested = false;
    for (TSNode node = ts_node_parent(call); !ts_node_is_null(node); node = ts_node_parent(node)) {
        if (node_kind_is(node, "with_statement"))
            return false;
        nested = nested || ts_is_function_boundary(node);
    }
    return nested;
}

static bool ts_import_is_node_builtin(TSLSPContext *ctx, const char *local_name) {
    return ts_module_is_node_builtin(ts_import_module_for_local(ctx, local_name, NULL));
}

/* Type of `new C()` for a bare class name, in TS scoping order: a class
 * declared in this module, else the class an unambiguous import binding
 * names, else the historical current-module spelling. Without the import
 * step (#1354) `new ImportedClass()` was typed as a phantom current-module
 * class, so every method call on the instance missed the registry and the
 * cross-file edge was lost while the same code in the class's own file
 * resolved. One hashed type lookup; the registry is only read. */
static const CBMType *ts_new_bare_class_type(TSLSPContext *ctx, const char *cname) {
    if (!ctx->module_qn)
        return cbm_type_named(ctx->arena, cname);
    const char *local_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, cname);
    if (!ctx->isolated_page_context && cbm_registry_lookup_type(ctx->registry, local_qn))
        return cbm_type_named(ctx->arena, local_qn);
    bool import_matched = false;
    const char *import_module = ts_import_module_for_local(ctx, cname, &import_matched);
    if (import_module)
        return cbm_type_named(
            ctx->arena, ts_import_symbol_qn(ctx, import_module, ts_import_export_name(ctx, cname)));
    if (!ts_scope_has_binding(ctx->current_scope, cname)) {
        const CBMType *global = ts_library_global(ctx, cname);
        if (global)
            return global;
    }
    if (ctx->isolated_page_context)
        return cbm_type_unknown();
    return cbm_type_named(ctx->arena, local_qn);
}

/* Type of a `new_expression`: a bare constructor name follows TS scoping
 * (ts_new_bare_class_type), a dotted one through an import binding
 * (ts_import_qualified_type_qn), else as spelled. NULL when the node carries
 * no constructor. Shared by expression evaluation and by the
 * field-initializer inference in ast_sweep_shapes, so `const t = new C()`
 * and `private t = new C()` type the instance identically. */
static const CBMType *ts_new_expression_type(TSLSPContext *ctx, TSNode node) {
    TSNode ctor = ts_node_child_by_field_name(node, "constructor", TS_LSP_FIELD_LEN("constructor"));
    if (ts_node_is_null(ctor))
        return NULL;
    char *cname = node_text(ctx, ctor);
    if (!cname)
        return NULL;
    if (strchr(cname, '.') == NULL)
        return ts_new_bare_class_type(ctx, cname);
    const char *imported = ts_import_qualified_type_qn(ctx, cname);
    return cbm_type_named(ctx->arena, imported ? imported : cname);
}

static const CBMRegisteredFunc *ts_lookup_namespace_call(TSLSPContext *ctx, const char *object_name,
                                                         const char *method_name, TSNode args,
                                                         bool *out_is_import) {
    if (out_is_import)
        *out_is_import = false;
    bool import_matched = false;
    const char *import_module = ts_import_module_for_local(ctx, object_name, &import_matched);
    if (out_is_import)
        *out_is_import = import_matched;
    if (import_matched) {
        if (ts_library_module(import_module) || ts_export_instance_qn(import_module)) {
            if (out_is_import)
                *out_is_import = false;
            return NULL; // value imports use their declared receiver type
        }
        /* An import binding lexically shadows a same-named local namespace.
         * Ambiguous imports and missing imported symbols both fail closed. */
        if (!import_module)
            return NULL;
        /* `import { C } from "./m"; C.create()`: a static member of the
         * imported class. When the binding names a registered class, its
         * member comes first, as the local lookup below does for a class
         * declared in this file, so a free `create` the module also exports
         * is not taken for it. A namespace import names no type and keeps
         * module semantics. */
        const char *class_qn =
            ts_import_symbol_qn(ctx, import_module, ts_import_export_name(ctx, object_name));
        if (class_qn && cbm_registry_lookup_type(ctx->registry, class_qn)) {
            const CBMRegisteredFunc *m =
                ts_lookup_symbol_for_call(ctx, class_qn, method_name, args);
            if (m)
                return m;
        }
        return ts_lookup_symbol_for_call(ctx, import_module, method_name, args);
    }
    /* TypeScript namespaces are module-like lexical scopes. Inside `namespace
     * App`, `Utils.fn()` addresses App.Utils.fn, not a typed instance named
     * Utils. Require an exact registered function so ordinary unknown objects
     * still fall through to receiver-type dispatch. */
    if (ctx && !ctx->isolated_page_context && ctx->module_qn && object_name) {
        const char *local_module =
            cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, object_name);
        return local_module ? ts_lookup_symbol_for_call(ctx, local_module, method_name, args)
                            : NULL;
    }
    return NULL;
}

/* Preserve the generic receiver substitution historically performed by
 * lookup_member_type().  Only substitute when the selected method belongs to
 * that template owner; inherited methods may declare unrelated type params. */
static const CBMType *ts_method_signature_for_receiver(TSLSPContext *ctx, const CBMType *recv,
                                                       const CBMRegisteredFunc *method) {
    if (!method || !method->signature)
        return NULL;
    const CBMType *base = simplify_type(ctx, recv);
    base = base ? unwrap_passthrough_template(base) : NULL;
    if (!base || base->kind != CBM_TYPE_TEMPLATE || !base->data.template_type.template_args) {
        return method->signature;
    }

    const CBMRegisteredType *registered =
        cbm_registry_lookup_type(ctx->registry, base->data.template_type.template_name);
    if (!registered || !registered->qualified_name || !registered->type_param_names ||
        !method->receiver_type || strcmp(registered->qualified_name, method->receiver_type) != 0) {
        return method->signature;
    }
    const CBMType *substituted =
        cbm_type_substitute(ctx->arena, method->signature, registered->type_param_names,
                            base->data.template_type.template_args);
    return substituted ? substituted : method->signature;
}

/* Return the function signature selected at this call site.  This is the
 * single boundary shared by chained return typing and contextual callback
 * typing; both must observe the same overload as edge resolution. */
static const CBMCompilerSite *ts_compiler_site(TSLSPContext *ctx, TSNode node) {
    if (!ctx->compiler_facts || ts_node_is_null(node))
        return NULL;
    return cbm_compiler_facts_find(ctx->compiler_facts, ctx->compiler_path,
                                   ctx->compiler_sha256,
                                   ts_node_start_byte(cbm_ts_call_start_node(node, ctx->source)),
                                   ts_node_end_byte(node));
}

static const CBMCompilerContextParams *ts_compiler_callback(const CBMCompilerSite *site,
                                                            uint32_t argument) {
    if (site && site->proof_partial && !site->types_authoritative)
        return NULL;
    for (size_t i = 0; site && i < site->contextual_param_count; i++) {
        if (site->contextual_params[i].argument == argument)
            return &site->contextual_params[i];
    }
    return NULL;
}

static const CBMType *ts_compiler_callback_type(TSLSPContext *ctx,
                                                const CBMCompilerContextParams *parameters,
                                                const CBMType *fallback) {
    if (!parameters)
        return fallback;
    size_t native_count = 0;
    if (fallback && fallback->kind == CBM_TYPE_FUNC && fallback->data.func.param_types) {
        while (fallback->data.func.param_types[native_count])
            native_count++;
    }
    size_t count = parameters->parameter_count;
    const char **names = cbm_arena_alloc(ctx->arena, (count + 1) * sizeof(*names));
    const CBMType **types = cbm_arena_alloc(ctx->arena, (count + 1) * sizeof(*types));
    if (!names || !types)
        return fallback;
    for (size_t i = 0; i < count; i++) {
        names[i] = parameters->param_names[i];
        const CBMType *type = parameters->param_types[i];
        types[i] = !cbm_type_is_unknown(type) ? type
                     : i < native_count ? fallback->data.func.param_types[i]
                                        : cbm_type_unknown();
    }
    names[count] = NULL;
    types[count] = NULL;
    const CBMType **returns = fallback && fallback->kind == CBM_TYPE_FUNC
                                 ? fallback->data.func.return_types : NULL;
    return cbm_type_func(ctx->arena, names, types, returns);
}

static bool ts_page_global_object(TSLSPContext *ctx, TSNode object) {
    if (!node_kind_is(object, "identifier"))
        return false;
    const char *name = node_text(ctx, object);
    return !name || strcmp(name, "window") == 0 || strcmp(name, "globalThis") == 0 ||
           strcmp(name, "self") == 0 || strchr(name, '\\');
}

static bool ts_page_fetch_key(TSLSPContext *ctx, TSNode node) {
    const char *key = node_kind_is(node, "string") ? node_text(ctx, node) : NULL;
    return !key || strcmp(key, "'fetch'") == 0 || strcmp(key, "\"fetch\"") == 0 ||
           strchr(key, '\\');
}

static bool ts_page_fetch_target(TSLSPContext *ctx, TSNode target, bool write, unsigned depth) {
    if (ts_node_is_null(target))
        return false;
    if (depth == TS_LSP_MAX_EVAL_DEPTH)
        return true;
    if (node_kind_is(target, "identifier") || node_kind_is(target, "type_identifier") ||
        node_kind_is(target, "shorthand_property_identifier_pattern")) {
        uint32_t start = ts_node_start_byte(target);
        uint32_t length = ts_node_end_byte(target) - start;
        const char *name = ctx->source + start;
        return (length == 5 && memcmp(name, "fetch", 5) == 0) || memchr(name, '\\', length);
    }
    if (write && (node_kind_is(target, "member_expression") ||
                  node_kind_is(target, "subscript_expression"))) {
        TSNode object = ts_node_child_by_field_name(target, "object", TS_LSP_FIELD_LEN("object"));
        if (!ts_page_global_object(ctx, object))
            return false;
        TSNode property = ts_node_child_by_field_name(target, "property",
                                                      TS_LSP_FIELD_LEN("property"));
        if (!ts_node_is_null(property)) {
            const char *name = node_text(ctx, property);
            return !name || strcmp(name, "fetch") == 0 || strchr(name, '\\');
        }
        TSNode index = ts_node_child_by_field_name(target, "index", TS_LSP_FIELD_LEN("index"));
        return ts_page_fetch_key(ctx, index);
    }
    const char *field = NULL;
    if (node_kind_is(target, "pair_pattern"))
        field = "value";
    else if (node_kind_is(target, "assignment_pattern") ||
             node_kind_is(target, "object_assignment_pattern"))
        field = "left";
    if (field) {
        TSNode child = ts_node_child_by_field_name(target, field, (uint32_t)strlen(field));
        return ts_page_fetch_target(ctx, child, write, depth + 1);
    }
    if (node_kind_is(target, "object_pattern") || node_kind_is(target, "array_pattern") ||
        node_kind_is(target, "rest_pattern") || node_kind_is(target, "parenthesized_expression")) {
        uint32_t count = ts_node_named_child_count(target);
        for (uint32_t i = 0; i < count; i++) {
            if (ts_page_fetch_target(ctx, ts_node_named_child(target, i), write, depth + 1))
                return true;
        }
    }
    return false;
}

static bool ts_page_fetch_reflective_write(TSLSPContext *ctx, TSNode call) {
    TSNode args = ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments"));
    if (ts_node_named_child_count(args) < 2 ||
        !ts_page_global_object(ctx, ts_node_named_child(args, 0)))
        return false;
    TSNode callee = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    if (!node_kind_is(callee, "member_expression"))
        return false;
    TSNode object = ts_node_child_by_field_name(callee, "object", TS_LSP_FIELD_LEN("object"));
    TSNode property = ts_node_child_by_field_name(callee, "property", TS_LSP_FIELD_LEN("property"));
    const char *base = node_text(ctx, object);
    const char *method = node_text(ctx, property);
    if (!base || !method)
        return true;
    bool mutation = (strcmp(base, "Object") == 0 && strcmp(method, "defineProperty") == 0) ||
                    (strcmp(base, "Reflect") == 0 &&
                     (strcmp(method, "set") == 0 || strcmp(method, "defineProperty") == 0 ||
                      strcmp(method, "deleteProperty") == 0));
    return mutation && ts_page_fetch_key(ctx, ts_node_named_child(args, 1));
}

/* shortcut: a declaration or direct global write anywhere in this serialized
 * callback blocks fetch. Recover safe sibling scopes when their sites need it. */
static bool ts_page_fetch_blocked(TSLSPContext *ctx, TSNode callback) {
    unsigned remaining = 4096;
    bool blocked = true;
    TSTreeCursor cursor = ts_tree_cursor_new(callback);
    while (remaining--) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const char *field = NULL;
        bool write = false;
        if (node_kind_is(node, "variable_declarator") ||
            node_kind_is(node, "class_declaration") || node_kind_is(node, "function_declaration") ||
            node_kind_is(node, "function_expression") ||
            node_kind_is(node, "generator_function_declaration") ||
            node_kind_is(node, "generator_function")) {
            field = "name";
        } else if (node_kind_is(node, "catch_clause")) {
            field = "parameter";
        } else if (node_kind_is(node, "assignment_expression") ||
                   node_kind_is(node, "augmented_assignment_expression") ||
                   node_kind_is(node, "for_in_statement")) {
            field = "left";
            write = true;
        } else if (node_kind_is(node, "update_expression") ||
                   (node_kind_is(node, "unary_expression") &&
                    node_kind_is(ts_node_child(node, 0), "delete"))) {
            field = "argument";
            write = true;
        } else if (node_kind_is(node, "call_expression") && ts_page_fetch_reflective_write(ctx, node)) {
            break;
        }
        if (field && ts_page_fetch_target(ctx, ts_node_child_by_field_name(
                                              node, field, (uint32_t)strlen(field)), write, 0))
            break;
        if (ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                blocked = false;
                goto done;
            }
        }
    }
done:
    ts_tree_cursor_delete(&cursor);
    return blocked;
}

static const CBMRegisteredFunc *ts_page_fetch(TSLSPContext *ctx, const char *name) {
    if (!ctx->isolated_page_context || ctx->page_fetch_blocked || !name || strcmp(name, "fetch") != 0 ||
        ts_scope_has_binding(ctx->current_scope, name))
        return NULL;
    return cbm_registry_lookup_func(ctx->registry, "Window.fetch");
}

static const CBMType *ts_page_fetch_then_signature(TSLSPContext *ctx, TSNode object,
                                                   const CBMType *receiver,
                                                   const CBMRegisteredFunc *method) {
    if (!ctx->isolated_page_context || !method || !method->qualified_name ||
        strcmp(method->qualified_name, "Promise.then") != 0 ||
        !receiver || receiver->kind != CBM_TYPE_TEMPLATE ||
        receiver->data.template_type.arg_count != 1 ||
        !receiver->data.template_type.template_args || !node_kind_is(object, "call_expression"))
        return NULL;
    TSNode callee = ts_node_child_by_field_name(object, "function", TS_LSP_FIELD_LEN("function"));
    if (!node_kind_is(callee, "identifier") || !ts_page_fetch(ctx, node_text(ctx, callee)))
        return NULL;

    const CBMType *value = receiver->data.template_type.template_args[0];
    const CBMType *unknown = cbm_type_unknown();
    const CBMType *on_fulfilled = cbm_type_func(
        ctx->arena, (const char *[]){"value", NULL}, (const CBMType *[]){value, NULL},
        (const CBMType *[]){unknown, NULL});
    /* The handler can replace the value before the next then. */
    const CBMType *result = cbm_type_template(ctx->arena, "Promise",
                                              (const CBMType *[]){unknown, NULL}, 1);
    return cbm_type_func(ctx->arena, (const char *[]){"onfulfilled", NULL},
                         (const CBMType *[]){on_fulfilled, NULL},
                         (const CBMType *[]){result, NULL});
}

static const CBMType *ts_native_signature_for_call(TSLSPContext *ctx, TSNode function, TSNode args,
                                                  const CBMCompilerSite *site) {
    if (node_kind_is(function, "member_expression")) {
        TSNode object = ts_node_child_by_field_name(function, "object", TS_LSP_FIELD_LEN("object"));
        TSNode property =
            ts_node_child_by_field_name(function, "property", TS_LSP_FIELD_LEN("property"));
        if (ts_node_is_null(object) || ts_node_is_null(property))
            return NULL;

        char *method_name = node_text(ctx, property);
        if (!method_name)
            return NULL;

        if (node_kind_is(object, "identifier")) {
            char *object_name = node_text(ctx, object);
            if (!ts_scope_has_binding(ctx->current_scope, object_name)) {
                bool is_import = false;
                const CBMRegisteredFunc *namespace_func =
                    ts_lookup_namespace_call(ctx, object_name, method_name, args, &is_import);
                if (namespace_func || is_import)
                    return namespace_func ? namespace_func->signature : NULL;
            }
        }

        const CBMType *recv = site && (!site->proof_partial || site->types_authoritative) &&
                                      !cbm_type_is_unknown(site->receiver)
                                  ? site->receiver : ts_eval_expr_type(ctx, object);
        const CBMRegisteredFunc *method = ts_lookup_method_for_call(ctx, recv, method_name, args);
        /* A getter invoked with `()` calls the function returned by the getter,
         * not the getter itself. Let member typing below unwrap it once. */
        if (method && (method->flags & CBM_FUNC_FLAG_PROPERTY)) {
            method = NULL;
        }
        const CBMType *page_signature = ts_page_fetch_then_signature(ctx, object, recv, method);
        if (page_signature)
            return page_signature;
        const CBMType *signature = ts_method_signature_for_receiver(ctx, recv, method);
        /* Callable fields still use ordinary member typing. Reuse the receiver
         * already evaluated above so deep fluent chains remain linear. */
        return signature ? signature : lookup_member_type(ctx, recv, method_name);
    }

    if (node_kind_is(function, "identifier")) {
        char *name = node_text(ctx, function);
        if (name && ts_scope_has_binding(ctx->current_scope, name))
            return type_of_identifier(ctx, name, function);
        const CBMRegisteredFunc *page_fetch = ts_page_fetch(ctx, name);
        if (page_fetch)
            return page_fetch->signature;
        if (name) {
            const CBMRegisteredFunc *registered = NULL;
            if (ctx->module_qn && !ctx->isolated_page_context)
                registered = ts_lookup_symbol_for_call(ctx, ctx->module_qn, name, args);
            if (registered) {
                TSProgramCallableVisibility visibility =
                    ts_program_callable_visibility(ctx, function, name, registered->qualified_name);
                if (visibility == TS_PROGRAM_CALLABLE_SHADOWED)
                    return cbm_type_unknown();
                if (visibility == TS_PROGRAM_CALLABLE_HIDDEN)
                    registered = NULL;
            }
            if (!registered) {
                const char *module_qn = ts_import_module_for_local(ctx, name, NULL);
                if (module_qn)
                    registered = ts_lookup_import_for_call(ctx, module_qn,
                                                           ts_import_export_name(ctx, name), args);
            }
            if (registered)
                return registered->signature;
        }
    }

    return ts_eval_expr_type(ctx, function);
}

/* Shallow proof rows can leave anonymous callback or return slots unknown. */
static const CBMType *ts_compiler_signature_fallback(TSLSPContext *ctx, const CBMType *compiler,
                                                     const CBMType *native, unsigned depth) {
    if (cbm_type_is_unknown(compiler))
        return native ? native : compiler;
    if (!native || compiler == native || compiler->kind != CBM_TYPE_FUNC ||
        native->kind != CBM_TYPE_FUNC)
        return compiler;
    if (depth >= TS_LSP_MAX_EVAL_DEPTH)
        return compiler;

    const CBMType **proof_slots[] = {
        compiler->data.func.param_types, compiler->data.func.return_types};
    const CBMType **native_slots[] = {
        native->data.func.param_types, native->data.func.return_types};
    const CBMType **merged[2] = {0};
    size_t counts[2] = {0}, proof_names = 0, native_names = 0;
    bool changed = false;
    for (size_t slot = 0; slot < 2; slot++) {
        size_t proof_count = 0, native_count = 0;
        while (proof_slots[slot] && proof_slots[slot][proof_count])
            proof_count++;
        while (native_slots[slot] && native_slots[slot][native_count])
            native_count++;
        counts[slot] = proof_count;
        merged[slot] = cbm_arena_alloc(ctx->arena, (counts[slot] + 1) * sizeof(**merged));
        if (!merged[slot])
            return compiler;
        for (size_t i = 0; i < counts[slot]; i++) {
            const CBMType *proof = proof_slots[slot][i];
            const CBMType *fallback = i < native_count ? native_slots[slot][i] : NULL;
            merged[slot][i] = ts_compiler_signature_fallback(ctx, proof, fallback, depth + 1);
            changed |= merged[slot][i] != proof;
        }
        merged[slot][counts[slot]] = NULL;
    }
    if (!changed)
        return compiler;
    while (compiler->data.func.param_names && compiler->data.func.param_names[proof_names])
        proof_names++;
    while (native->data.func.param_names && native->data.func.param_names[native_names])
        native_names++;
    const char **names = cbm_arena_alloc(ctx->arena, (counts[0] + 1) * sizeof(*names));
    if (!names)
        return compiler;
    for (size_t i = 0; i < counts[0]; i++)
        names[i] = i < proof_names ? compiler->data.func.param_names[i]
                     : i < native_names ? native->data.func.param_names[i] : "";
    names[counts[0]] = NULL;
    return cbm_type_func(ctx->arena, names, merged[0], merged[1]);
}

static const CBMType *ts_signature_for_call(TSLSPContext *ctx, TSNode function, TSNode args) {
    if (!ctx || ts_node_is_null(function))
        return NULL;
    const CBMCompilerSite *site = ts_compiler_site(ctx, function);
    /* A nested call is an expression whose type is the inner return value. */
    if (site && (site->callee_start_byte !=
                     ts_node_start_byte(cbm_ts_call_start_node(function, ctx->source)) ||
                 site->callee_end_byte != ts_node_end_byte(function)))
        site = NULL;
    if (site && (!site->proof_partial || site->types_authoritative) &&
        site->signature && site->signature->kind == CBM_TYPE_FUNC) {
        if (!site->proof_partial)
            return site->signature;
        return ts_compiler_signature_fallback(
            ctx, site->signature, ts_native_signature_for_call(ctx, function, args, site), 0);
    }
    return ts_native_signature_for_call(ctx, function, args, site);
}

// Pull the underlying return type out of a FUNC signature, collapsing single-element
// return arrays to that element.
static const CBMType *return_type_of(CBMArena *arena, const CBMType *sig) {
    if (!sig || sig->kind != CBM_TYPE_FUNC)
        return cbm_type_unknown();
    if (!sig->data.func.return_types || !sig->data.func.return_types[0])
        return cbm_type_unknown();
    if (!sig->data.func.return_types[1])
        return sig->data.func.return_types[0];
    int count = 0;
    while (sig->data.func.return_types[count])
        count++;
    // Multi-return → build a tuple. Needs a real arena: passing NULL here
    // crashed in cbm_arena_alloc when the cross-resolve path evaluated a
    // multi-return signature (only reachable once the per-file LSP O(n²) was
    // fixed and the resolve phase actually ran).
    return cbm_type_tuple(arena, sig->data.func.return_types, count);
}

static bool ts_await_operator_call(TSNode call, const char *source);

static const CBMType *ts_unwrap_promise(const CBMType *type) {
    if (type && type->kind == CBM_TYPE_TEMPLATE && type->data.template_type.template_name &&
        strcmp(type->data.template_type.template_name, "Promise") == 0 &&
        type->data.template_type.arg_count >= 1 && type->data.template_type.template_args)
        return type->data.template_type.template_args[0];
    return type;
}

static const CBMType *ts_await_chain_result(TSLSPContext *ctx, TSNode node,
                                          const CBMType *type) {
    const CBMType *awaited = ts_unwrap_promise(type);
    if (awaited == type)
        return type;
    TSNode parent = ts_node_parent(node);
    if (node_kind_is(parent, "call_expression") || node_kind_is(parent, "member_expression") ||
        node_kind_is(parent, "subscript_expression")) {
        const char *field = node_kind_is(parent, "call_expression") ? "function" : "object";
        if (ts_node_eq(node, ts_node_child_by_field_name(parent, field, (uint32_t)strlen(field))))
            return type;
    }
    // A recovered await applies to the entire chain, including its final result.
    return ts_node_eq(node, cbm_ts_call_start_node(node, ctx->source)) ? type : awaited;
}

const CBMType *ts_eval_expr_type(TSLSPContext *ctx, TSNode node) {
    if (!ctx || ts_node_is_null(node))
        return cbm_type_unknown();
    if (node_kind_is(node, "call_expression") || node_kind_is(node, "new_expression")) {
        const CBMCompilerSite *site = ts_compiler_site(ctx, node);
        if (site && (!site->proof_partial || site->types_authoritative) &&
            site->signature && site->signature->kind == CBM_TYPE_FUNC) {
            const CBMType *result = return_type_of(ctx->arena, site->signature);
            if (!cbm_type_is_unknown(result) &&
                (!site->proof_partial || result->kind != CBM_TYPE_FUNC))
                return ts_await_chain_result(ctx, node, result);
        }
    }
    /* Memo hit: O(1), charges no budget, ignores depth — the value came from a
     * completed, non-degraded evaluation of this exact node. */
    {
        const CBMType *memo = ts_memo_get(ctx->eval_memo, node.id);
        if (memo)
            return memo;
    }
    if (ctx->eval_depth > TS_LSP_MAX_EVAL_DEPTH) {
        g_ts_eval_degraded++;
        return cbm_type_unknown();
    }
    /* Depth alone does not bound WORK: crafted expressions (e.g. the TS test
     * suite's repeated object spreads) stay under the depth cap while fanning
     * out exponentially — one 3.6 KB baseline file measured 11 s here. Charge
     * the same per-file budget the type-text parser uses and degrade to
     * UNKNOWN on exhaustion, exactly like that path. */
    if (g_ts_type_budget >= 0) {
        /* An eval entry does ~two orders of magnitude more work than one
         * text-parse unit (allocations, lookups, recursion bookkeeping), so it
         * charges accordingly — otherwise the default per-file budget still
         * permits ~12 s of evaluation on a crafted file. Normal files run
         * hundreds-to-thousands of entries, far under any budget. */
        if (g_ts_type_budget < 16) {
            g_ts_type_budget = 0;
            if (!g_ts_type_budget_warned) {
                g_ts_type_budget_warned = true;
                fprintf(stderr, "  [tslsp] expression-eval budget exhausted; degrading to "
                                "unknown\n");
            }
            g_ts_eval_degraded++;
            return cbm_type_unknown();
        }
        g_ts_type_budget -= 16;
    }
    ctx->eval_depth++;
    /* Snapshot for the memo-store guard: any degraded return in this subtree
     * bumps the counter and blocks the store below. */
    unsigned long degraded_before = g_ts_eval_degraded;

    const CBMType *result = cbm_type_unknown();
    const char *kind = ts_node_type(node);

    if (strcmp(kind, "identifier") == 0 || strcmp(kind, "shorthand_property_identifier") == 0) {
        char *name = node_text(ctx, node);
        if (name)
            result = type_of_identifier(ctx, name, node);
    } else if (strcmp(kind, "this") == 0) {
        if (ctx->enclosing_class_qn) {
            result = cbm_type_named(ctx->arena, ctx->enclosing_class_qn);
        }
    } else if (strcmp(kind, "super") == 0) {
        if (ctx->enclosing_class_qn) {
            const CBMRegisteredType *rt =
                cbm_registry_lookup_type(ctx->registry, ctx->enclosing_class_qn);
            if (rt && rt->embedded_types && rt->embedded_types[0]) {
                result = cbm_type_named(ctx->arena, rt->embedded_types[0]);
            }
        }
    } else if (strcmp(kind, "parenthesized_expression") == 0) {
        TSNode inner = ts_node_named_child(node, 0);
        result = ts_eval_expr_type(ctx, inner);
    } else if (strcmp(kind, "non_null_expression") == 0) {
        // `expr!` — strip the assertion, type unchanged.
        TSNode inner = ts_node_named_child(node, 0);
        result = ts_eval_expr_type(ctx, inner);
    } else if (strcmp(kind, "as_expression") == 0 || strcmp(kind, "satisfies_expression") == 0 ||
               strcmp(kind, "type_assertion") == 0) {
        // `expr as T` / `<T>expr` / `expr satisfies T`: type-position field gives the type.
        // For satisfies, we keep the asserted-type (TS narrows it but for resolution that's fine).
        TSNode type_node = ts_node_child_by_field_name(node, "type", TS_LSP_FIELD_LEN("type"));
        if (!ts_node_is_null(type_node)) {
            char *text = node_text(ctx, type_node);
            result = parse_ts_type_text(ctx->arena, text, ctx->module_qn);
        } else {
            // Last named child is the type for older grammars.
            uint32_t nc = ts_node_named_child_count(node);
            if (nc >= 2) {
                TSNode tn = ts_node_named_child(node, nc - 1);
                char *text = node_text(ctx, tn);
                result = parse_ts_type_text(ctx->arena, text, ctx->module_qn);
            }
        }
    } else if (strcmp(kind, "member_expression") == 0 ||
               strcmp(kind, "subscript_expression") == 0) {
        TSNode obj = ts_node_child_by_field_name(node, "object", TS_LSP_FIELD_LEN("object"));
        TSNode prop = ts_node_child_by_field_name(node, "property", TS_LSP_FIELD_LEN("property"));
        if (!ts_node_is_null(obj) && !ts_node_is_null(prop)) {
            const CBMType *recv = ts_eval_expr_type(ctx, obj);
            char *pname = node_text(ctx, prop);
            if (pname)
                result = lookup_member_type(ctx, recv, pname);
            /* `M.Svc` on a namespace import is the class itself, so a static
             * call on it (`M.Svc.create()`) resolves as `Svc.create()` does. */
            if (pname && (!result || cbm_type_is_unknown(result)) &&
                node_kind_is(obj, "identifier") && strcmp(kind, "member_expression") == 0) {
                char *oname = node_text(ctx, obj);
                const char *imported =
                    oname ? ts_import_qualified_type_qn(
                                ctx, cbm_arena_sprintf(ctx->arena, "%s.%s", oname, pname))
                          : NULL;
                if (imported)
                    result = cbm_type_named(ctx->arena, imported);
            }
        }
    } else if (strcmp(kind, "new_expression") == 0) {
        const CBMType *nt = ts_new_expression_type(ctx, node);
        if (nt)
            result = nt;
    } else if (strcmp(kind, "call_expression") == 0) {
        TSNode fn = ts_node_child_by_field_name(node, "function", TS_LSP_FIELD_LEN("function"));
        if (!ts_node_is_null(fn)) {
            TSNode call_args =
                ts_node_child_by_field_name(node, "arguments", TS_LSP_FIELD_LEN("arguments"));
            if (node_kind_is(fn, "identifier") && ts_node_named_child_count(call_args) == 1 &&
                ts_await_operator_call(node, ctx->source)) {
                TSNode member = ts_node_parent(node);
                if (node_kind_is(member, "member_expression") &&
                    ts_node_eq(node, ts_node_child_by_field_name(member, "object",
                                                               TS_LSP_FIELD_LEN("object")))) {
                    /* In await (value).member, await applies to the member access. */
                    result = ts_eval_expr_type(ctx, ts_node_named_child(call_args, 0));
                    goto evaluated;
                }
            }
            if (node_kind_is(fn, "identifier") && ts_node_require_available(ctx)) {
                char *name = node_text(ctx, fn);
                TSNode arg = ts_node_named_child(call_args, 0);
                if (name && strcmp(name, "require") == 0 && node_kind_is(arg, "string")) {
                    char *quoted = node_text(ctx, arg);
                    size_t length = quoted ? strlen(quoted) : 0;
                    const char *module = length >= 2
                                             ? cbm_arena_strndup(ctx->arena, quoted + 1, length - 2)
                                             : NULL;
                    const char *library = ts_library_module(module);
                    if (library || ts_module_is_node_builtin(module))
                        ctx->library_environment = 1;
                    if (library) {
                        ctx->has_library_facts = true;
                        result = cbm_type_named(ctx->arena, library);
                        goto evaluated;
                    }
                }
            }
            const CBMType *fn_type = ts_signature_for_call(ctx, fn, call_args);
            if (ctx->debug) {
                fprintf(stderr, "[ts_lsp] eval call_expression: fn_kind=%s fn_type_kind=%d\n",
                        ts_node_type(fn), fn_type ? (int)fn_type->kind : -1);
            }
            if (fn_type && fn_type->kind == CBM_TYPE_FUNC) {
                result = return_type_of(ctx->arena, fn_type);

                // Polymorphic `this` return type: when the registered signature uses
                // `this` (TYPE_PARAM "this"), substitute the actual receiver type
                // from the call site (fn is a member_expression — its `object` is
                // the receiver). Powers fluent-builder patterns.
                if (result && result->kind == CBM_TYPE_TYPE_PARAM && result->data.type_param.name &&
                    strcmp(result->data.type_param.name, "this") == 0 &&
                    strcmp(ts_node_type(fn), "member_expression") == 0) {
                    TSNode obj =
                        ts_node_child_by_field_name(fn, "object", TS_LSP_FIELD_LEN("object"));
                    if (!ts_node_is_null(obj)) {
                        const CBMType *recv = ts_eval_expr_type(ctx, obj);
                        if (recv && !cbm_type_is_unknown(recv))
                            result = recv;
                    }
                }

                // Generic inference at call site: if the function has type parameters
                // referenced in return / param types, infer T from concrete arg types
                // and substitute. This is the simplest form of typescript-go's
                // inferTypeArguments — single-pass, argument-driven.
                if (result && result->kind == CBM_TYPE_TYPE_PARAM &&
                    fn_type->data.func.param_types) {
                    TSNode args = call_args;
                    if (!ts_node_is_null(args)) {
                        // Build a list of inferred type-param names + arg types.
                        const char *inf_names[8] = {0};
                        const CBMType *inf_args[8] = {0};
                        int ic = 0;
                        uint32_t pc = 0;
                        while (fn_type->data.func.param_types[pc])
                            pc++;
                        uint32_t argc = ts_node_named_child_count(args);
                        for (uint32_t i = 0; i < pc && i < argc && ic < 7; i++) {
                            const CBMType *pt = fn_type->data.func.param_types[i];
                            if (!pt || pt->kind != CBM_TYPE_TYPE_PARAM)
                                continue;
                            TSNode arg = ts_node_named_child(args, i);
                            if (ts_node_is_null(arg))
                                continue;
                            const CBMType *at = ts_eval_expr_type(ctx, arg);
                            if (cbm_type_is_unknown(at))
                                continue;
                            inf_names[ic] = pt->data.type_param.name;
                            inf_args[ic] = at;
                            ic++;
                        }
                        if (ic > 0) {
                            inf_names[ic] = NULL;
                            inf_args[ic] = NULL;
                            const CBMType *sub =
                                cbm_type_substitute(ctx->arena, result, inf_names, inf_args);
                            if (sub && !cbm_type_is_unknown(sub))
                                result = sub;
                        }
                    }
                }

                if (ctx->debug) {
                    const char *res_qn = (result && result->kind == CBM_TYPE_NAMED)
                                             ? result->data.named.qualified_name
                                             : "<other>";
                    fprintf(stderr, "[ts_lsp]   returns kind=%d qn=%s\n",
                            result ? (int)result->kind : -1, res_qn ? res_qn : "(null)");
                }
            }
        }
    } else if (strcmp(kind, "await_expression") == 0) {
        TSNode inner = ts_node_named_child(node, 0);
        result = ts_unwrap_promise(ts_eval_expr_type(ctx, inner));
    } else if (strcmp(kind, "string") == 0 || strcmp(kind, "template_string") == 0) {
        result = cbm_type_builtin(ctx->arena, "string");
    } else if (strcmp(kind, "number") == 0) {
        result = cbm_type_builtin(ctx->arena, "number");
    } else if (strcmp(kind, "true") == 0 || strcmp(kind, "false") == 0) {
        result = cbm_type_builtin(ctx->arena, "boolean");
    } else if (strcmp(kind, "null") == 0) {
        result = cbm_type_builtin(ctx->arena, "null");
    } else if (strcmp(kind, "undefined") == 0) {
        result = cbm_type_builtin(ctx->arena, "undefined");
    } else if (strcmp(kind, "array") == 0) {
        // Use first element's type as Array<T> argument.
        const CBMType *elem = cbm_type_unknown();
        uint32_t nc = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode c = ts_node_named_child(node, i);
            if (!ts_node_is_null(c)) {
                elem = ts_eval_expr_type(ctx, c);
                if (!cbm_type_is_unknown(elem))
                    break;
            }
        }
        const CBMType *args[2] = {elem, NULL};
        result = cbm_type_template(ctx->arena, "Array", args, 1);
    } else if (strcmp(kind, "object") == 0) {
        // Object literal — capture string-keyed property types.
        uint32_t nc = ts_node_named_child_count(node);
        const char *names[32] = {0};
        const CBMType *types[32] = {0};
        int count = 0;
        for (uint32_t i = 0; i < nc && count < 31; i++) {
            TSNode c = ts_node_named_child(node, i);
            if (ts_node_is_null(c))
                continue;
            const char *ck = ts_node_type(c);
            if (strcmp(ck, "pair") == 0) {
                TSNode key = ts_node_child_by_field_name(c, "key", TS_LSP_FIELD_LEN("key"));
                TSNode val = ts_node_child_by_field_name(c, "value", TS_LSP_FIELD_LEN("value"));
                if (!ts_node_is_null(key) && !ts_node_is_null(val)) {
                    char *k = node_text(ctx, key);
                    if (k) {
                        // Strip surrounding quotes if string key.
                        size_t kl = strlen(k);
                        if (kl >= 2 && (k[0] == '"' || k[0] == '\'') && k[kl - 1] == k[0]) {
                            k[kl - 1] = '\0';
                            k++;
                        }
                        names[count] = k;
                        types[count] = ts_eval_expr_type(ctx, val);
                        count++;
                    }
                }
            } else if (strcmp(ck, "shorthand_property_identifier") == 0) {
                char *k = node_text(ctx, c);
                if (k) {
                    names[count] = k;
                    types[count] = type_of_identifier(ctx, k, c);
                    count++;
                }
            }
        }
        names[count] = NULL;
        types[count] = NULL;
        result = cbm_type_object_lit(ctx->arena, names, types, NULL, NULL);
    } else if (strcmp(kind, "ternary_expression") == 0) {
        TSNode cons =
            ts_node_child_by_field_name(node, "consequence", TS_LSP_FIELD_LEN("consequence"));
        TSNode alt =
            ts_node_child_by_field_name(node, "alternative", TS_LSP_FIELD_LEN("alternative"));
        const CBMType *a = ts_eval_expr_type(ctx, cons);
        const CBMType *b = ts_eval_expr_type(ctx, alt);
        if (cbm_type_is_unknown(a))
            result = b;
        else if (cbm_type_is_unknown(b))
            result = a;
        else if (a == b)
            result = a;
        else {
            const CBMType *members[3] = {a, b, NULL};
            result = cbm_type_union(ctx->arena, members, 2);
        }
    } else if (strcmp(kind, "binary_expression") == 0) {
        // String concatenation `a + b` where either side is string → string.
        TSNode left = ts_node_child_by_field_name(node, "left", TS_LSP_FIELD_LEN("left"));
        TSNode right = ts_node_child_by_field_name(node, "right", TS_LSP_FIELD_LEN("right"));
        if (!ts_node_is_null(left) && !ts_node_is_null(right)) {
            const CBMType *l = ts_eval_expr_type(ctx, left);
            const CBMType *r = ts_eval_expr_type(ctx, right);
            if ((l && l->kind == CBM_TYPE_BUILTIN && l->data.builtin.name &&
                 strcmp(l->data.builtin.name, "string") == 0) ||
                (r && r->kind == CBM_TYPE_BUILTIN && r->data.builtin.name &&
                 strcmp(r->data.builtin.name, "string") == 0)) {
                result = cbm_type_builtin(ctx->arena, "string");
            } else {
                result = cbm_type_builtin(ctx->arena, "number");
            }
        }
    }

evaluated:;
    ctx->eval_depth--;
    result = ts_await_chain_result(ctx, node, result);
    /* Store only completed, non-degraded evaluations (see g_ts_eval_degraded);
     * result is never NULL here (initialized to unknown), so NULL stays the
     * empty-slot sentinel. */
    if (result && g_ts_eval_degraded == degraded_before)
        ts_memo_put(ctx, node.id, result);
    return result;
}

// Walk a parsed type and replace NAMED references whose bare name matches a known
// import binding. Recurses through TEMPLATE / UNION / INTERSECTION compound kinds.
//
// Naming convention: ctx->import_module_qns[i] is the imported module's QN (e.g.
// "test.conn"); to get the full type QN, we append the local-binding name. Falls back
// to the original type if no match.
static const CBMType *resolve_type_with_imports(TSLSPContext *ctx, const CBMType *t) {
    if (!t || !ctx)
        return t;

    if (t->kind == CBM_TYPE_NAMED && t->data.named.qualified_name) {
        const char *qn = t->data.named.qualified_name;
        const char *dot = strrchr(qn, '.');
        const char *bare = dot ? dot + 1 : qn;

        /* `M.Svc` with `import * as M`: the type the import reaches. */
        if (dot && !cbm_registry_lookup_type(ctx->registry, qn)) {
            const char *imported = ts_import_qualified_type_qn(ctx, qn);
            if (imported)
                return cbm_type_named(ctx->arena, imported);
        }

        // TS semantics: locally-declared types shadow ambient/stdlib types with the
        // same name. parse_ts_type_text leaves stdlib names bare to match the stdlib
        // registration QN; if the local module has a type with the same short name
        // (e.g. test files declaring their own `Response`/`File`/etc.), prefer that.
        if (!dot && ctx->module_qn) {
            const char *local_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, bare);
            const CBMRegisteredType *local_rt = cbm_registry_lookup_type(ctx->registry, local_qn);
            if (local_rt)
                return cbm_type_named(ctx->arena, local_qn);
        }

        for (int i = ts_import_first(ctx, bare); i >= 0; i = ts_import_next(ctx, bare, i)) {
            const char *lname = ctx->import_local_names ? ctx->import_local_names[i] : NULL;
            const char *mqn = ctx->import_module_qns ? ctx->import_module_qns[i] : NULL;
            if (!lname || !mqn)
                continue;
            if (strcmp(lname, bare) != 0)
                continue;
            return cbm_type_named(ctx->arena,
                                  ts_import_symbol_qn(ctx, mqn, ts_import_export_name(ctx, bare)));
        }
        return t;
    }
    if (t->kind == CBM_TYPE_TEMPLATE && t->data.template_type.template_args &&
        t->data.template_type.arg_count > 0) {
        int ac = t->data.template_type.arg_count;
        const CBMType **new_args = (const CBMType **)cbm_arena_alloc(
            ctx->arena, (size_t)(ac + 1) * sizeof(const CBMType *));
        if (!new_args)
            return t;
        for (int i = 0; i < ac; i++) {
            new_args[i] = resolve_type_with_imports(ctx, t->data.template_type.template_args[i]);
        }
        new_args[ac] = NULL;
        /* The generic itself may be imported too: `Internals<string>` with
         * `import { Internals } from './a'` names a.Internals, not this module's. */
        const char *tname = t->data.template_type.template_name;
        if (tname) {
            const CBMType *named =
                resolve_type_with_imports(ctx, cbm_type_named(ctx->arena, tname));
            if (named && named->kind == CBM_TYPE_NAMED && named->data.named.qualified_name)
                tname = named->data.named.qualified_name;
        }
        return cbm_type_template(ctx->arena, tname, new_args, ac);
    }
    if (t->kind == CBM_TYPE_UNION || t->kind == CBM_TYPE_INTERSECTION) {
        if (!t->data.union_type.members || t->data.union_type.count == 0)
            return t;
        int mc = t->data.union_type.count;
        const CBMType **new_members = (const CBMType **)cbm_arena_alloc(
            ctx->arena, (size_t)(mc + 1) * sizeof(const CBMType *));
        if (!new_members)
            return t;
        for (int i = 0; i < mc; i++) {
            new_members[i] = resolve_type_with_imports(ctx, t->data.union_type.members[i]);
        }
        new_members[mc] = NULL;
        return t->kind == CBM_TYPE_UNION ? cbm_type_union(ctx->arena, new_members, mc)
                                         : cbm_type_intersection(ctx->arena, new_members, mc);
    }
    return t;
}

const CBMType *ts_parse_type_node(TSLSPContext *ctx, TSNode node) {
    if (!ctx || ts_node_is_null(node))
        return cbm_type_unknown();
    char *text = node_text(ctx, node);
    const CBMType *parsed = parse_ts_type_text(ctx->arena, text, ctx->module_qn);
    return resolve_type_with_imports(ctx, parsed);
}

// ── Statement processing ──────────────────────────────────────────────────────

/* Bind a name destructured from a typed receiver: `const { a: b } = recv`.
 * When the member is a registered method, the name keeps that method's
 * identity, so `b(x)` resolves to it (`const { insert: hostInsert } = options`
 * with `options: RendererOptions`). */
static void ts_bind_destructured(TSLSPContext *ctx, const char *local, const CBMType *recv,
                                 const char *member) {
    const CBMType *mt = lookup_member_type(ctx, recv, member);
    const CBMRegisteredFunc *f = lookup_method(ctx, recv, member);
    if (f && f->qualified_name && !(f->flags & CBM_FUNC_FLAG_PROPERTY))
        cbm_scope_bind_callable(ctx->current_scope, local, mt, f->qualified_name);
    else
        cbm_scope_bind(ctx->current_scope, local, mt);
}

static void bind_parameter(TSLSPContext *ctx, TSNode param);

/* Bind every name of an object pattern destructured from `recv`, nested patterns
 * included: `{ o: { insert, parentNode } }: RendererInternals` binds `insert` from
 * `RendererInternals.o`'s type. */
static void ts_bind_object_pattern(TSLSPContext *ctx, TSNode pattern, const CBMType *recv) {
    TSNode decl = ts_node_parent(pattern);
    bool child_process = ts_commonjs_process_pattern(ctx, decl);
    TSTreeCursor cursor = ts_tree_cursor_new(pattern);
    for (bool more = ts_tree_cursor_goto_first_child(&cursor); more;
         more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        TSNode pn = ts_tree_cursor_current_node(&cursor);
        if (!ts_node_is_named(pn))
            continue;
        if (node_kind_is(pn, "shorthand_property_identifier_pattern")) {
            char *pnm = node_text(ctx, pn);
            if (!pnm)
                continue;
            const char *commonjs = node_kind_is(decl, "variable_declarator") &&
                                           ts_commonjs_callable_admitted(ctx, pnm)
                                       ? ts_commonjs_callable(ctx, decl)
                                       : NULL;
            if (!commonjs && child_process)
                commonjs = ts_commonjs_process_member(pnm);
            if (commonjs)
                cbm_scope_bind_callable(ctx->current_scope, pnm,
                                        lookup_member_type(ctx, recv, pnm), commonjs);
            else
                ts_bind_destructured(ctx, pnm, recv, pnm);
        } else if (node_kind_is(pn, "pair_pattern")) {
            TSNode key = ts_node_child_by_field_name(pn, "key", TS_LSP_FIELD_LEN("key"));
            TSNode val = ts_node_child_by_field_name(pn, "value", TS_LSP_FIELD_LEN("value"));
            if (ts_node_is_null(key) || ts_node_is_null(val))
                continue;
            char *knm = node_text(ctx, key);
            if (!knm)
                continue;
            if (node_kind_is(val, "identifier")) {
                char *vnm = node_text(ctx, val);
                if (!vnm)
                    continue;
                const char *process = child_process ? ts_commonjs_process_member(knm) : NULL;
                if (process)
                    cbm_scope_bind_callable(ctx->current_scope, vnm,
                                            lookup_member_type(ctx, recv, knm), process);
                else
                    ts_bind_destructured(ctx, vnm, recv, knm);
            } else if (node_kind_is(val, "object_pattern")) {
                ts_bind_object_pattern(ctx, val, lookup_member_type(ctx, recv, knm));
            } else {
                bind_parameter(ctx, val);
            }
        } else {
            bind_parameter(ctx, pn);
        }
    }
    ts_tree_cursor_delete(&cursor);
}

enum { TS_CALLBACK_LIMIT = 128, TS_CALLBACK_VALUE_LIMIT = 256, TS_CALLBACK_WORK = 4096 };
typedef struct {
    TSNode node;
    const CBMType *expected;
    unsigned environment;
    bool conflict;
} TSLibCallbackFact;
typedef struct TSLibCallbackValue {
    CBMScope *scope;
    const char *name;
    TSNode value;
    struct TSLibCallbackValue *next;
} TSLibCallbackValue;
typedef struct {
    TSNode function, value;
    uint32_t parameter;
    bool conflict;
} TSLibCallbackArgument;
struct TSLibCallbackFacts {
    TSLibCallbackFact items[TS_CALLBACK_LIMIT];
    TSLibCallbackArgument arguments[TS_CALLBACK_LIMIT];
    int count, argument_count, value_count, work;
    bool truncated;
    const struct TSLibCallbackFacts *previous;
    TSLibCallbackValue *values;
};

static const CBMType *ts_callback_callable(const CBMType *type) {
    if (type && type->kind == CBM_TYPE_FUNC)
        return type;
    if (!type || type->kind != CBM_TYPE_UNION)
        return NULL;
    const CBMType *found = NULL;
    for (int i = 0; i < type->data.union_type.count; i++) {
        const CBMType *member = type->data.union_type.members[i];
        if (member && member->kind == CBM_TYPE_FUNC) {
            if (found)
                return NULL;
            found = member;
        }
    }
    return found;
}

static bool ts_callback_type_equal(const CBMType *left, const CBMType *right,
                                    int depth, int *work);

static bool ts_callback_members_equal(const char **left_names, const CBMType **left_types,
                                       const char **right_names, const CBMType **right_types,
                                       int depth, int *work) {
    for (int i = 0;; i++) {
        const CBMType *left = left_types ? left_types[i] : NULL;
        const CBMType *right = right_types ? right_types[i] : NULL;
        const char *left_name = left_names ? left_names[i] : NULL;
        const char *right_name = right_names ? right_names[i] : NULL;
        if (!left || !right)
            return left == right && !left_name && !right_name;
        if ((left_name || right_name) &&
            (!left_name || !right_name || strcmp(left_name, right_name) != 0))
            return false;
        if (++*work > TS_CALLBACK_WORK)
            return false;
        if (!ts_callback_type_equal(left, right, depth + 1, work))
            return false;
    }
}

static bool ts_callback_type_equal(const CBMType *left, const CBMType *right,
                                    int depth, int *work) {
    if (left == right)
        return true;
    if (!left || !right || left->kind != right->kind ||
        depth > 8 || ++*work > TS_CALLBACK_WORK)
        return false;
    switch (left->kind) {
    case CBM_TYPE_OBJECT_LIT:
        return ts_callback_members_equal(
                   left->data.object_lit.prop_names, left->data.object_lit.prop_types,
                   right->data.object_lit.prop_names, right->data.object_lit.prop_types,
                   depth, work) &&
               ts_callback_type_equal(left->data.object_lit.call_signature,
                                       right->data.object_lit.call_signature, depth + 1, work) &&
               ts_callback_type_equal(left->data.object_lit.index_value,
                                       right->data.object_lit.index_value, depth + 1, work);
    case CBM_TYPE_FUNC:
        return ts_callback_members_equal(NULL, left->data.func.param_types,
                                          NULL, right->data.func.param_types, depth, work) &&
               ts_callback_members_equal(NULL, left->data.func.return_types,
                                          NULL, right->data.func.return_types, depth, work);
    case CBM_TYPE_SLICE:
        return ts_callback_type_equal(left->data.slice.elem, right->data.slice.elem,
                                       depth + 1, work);
    case CBM_TYPE_TUPLE:
        return left->data.tuple.count == right->data.tuple.count &&
               ts_callback_members_equal(NULL, left->data.tuple.elems,
                                          NULL, right->data.tuple.elems, depth, work);
    case CBM_TYPE_TEMPLATE:
        return left->data.template_type.arg_count == right->data.template_type.arg_count &&
               left->data.template_type.template_name && right->data.template_type.template_name &&
               strcmp(left->data.template_type.template_name,
                      right->data.template_type.template_name) == 0 &&
               ts_callback_members_equal(NULL, left->data.template_type.template_args,
                                          NULL, right->data.template_type.template_args,
                                          depth, work);
    case CBM_TYPE_UNION:
    case CBM_TYPE_INTERSECTION:
        return left->data.union_type.count == right->data.union_type.count &&
               ts_callback_members_equal(NULL, left->data.union_type.members,
                                          NULL, right->data.union_type.members, depth, work);
    default:
        return cbm_type_equal(left, right);
    }
}

static bool ts_callback_parameters_equal(const CBMType *left, const CBMType *right) {
    if (left == right)
        return true;
    if (!left || !right || left->kind != CBM_TYPE_FUNC || right->kind != CBM_TYPE_FUNC)
        return false;
    // Each pass allocates fresh object/function arguments; pointer identity cannot prove stability.
    int work = 0;
    return ts_callback_members_equal(NULL, left->data.func.param_types,
                                      NULL, right->data.func.param_types, 0, &work);
}

static const TSLibCallbackFact *ts_callback_fact(TSLSPContext *ctx, TSNode node) {
    const struct TSLibCallbackFacts *facts = ctx->callback_facts;
    if (facts && ctx->collecting_callback_facts)
        facts = facts->previous;
    if (!facts || facts->truncated)
        return NULL;
    for (int i = 0; i < facts->count; i++) {
        if (facts->items[i].node.id == node.id && !facts->items[i].conflict)
            return &facts->items[i];
    }
    return NULL;
}

static void ts_callback_record(TSLSPContext *ctx, TSNode node, const CBMType *expected,
                                unsigned environment) {
    struct TSLibCallbackFacts *facts = ctx->callback_facts;
    if (!facts || !ctx->collecting_callback_facts || facts->truncated || ts_node_is_null(node))
        return;
    for (int i = 0; i < facts->count; i++) {
        TSLibCallbackFact *fact = &facts->items[i];
        if (fact->node.id != node.id)
            continue;
        if (!expected || !fact->expected || fact->environment != environment ||
            !ts_callback_parameters_equal(fact->expected, expected))
            fact->conflict = true;
        return;
    }
    if (facts->count == TS_CALLBACK_LIMIT) {
        facts->truncated = true;
        return;
    }
    facts->items[facts->count++] = (TSLibCallbackFact){
        .node = node, .expected = expected, .environment = environment, .conflict = !expected};
}

static void ts_callback_bind_value(TSLSPContext *ctx, const char *name, TSNode value) {
    struct TSLibCallbackFacts *facts = ctx->callback_facts;
    if (!facts || !ctx->collecting_callback_facts || facts->truncated)
        return;
    if (facts->value_count == TS_CALLBACK_VALUE_LIMIT) {
        facts->truncated = true;
        return;
    }
    TSLibCallbackValue *entry = cbm_arena_alloc(ctx->arena, sizeof(*entry));
    if (!entry) {
        facts->truncated = true;
        return;
    }
    *entry = (TSLibCallbackValue){ctx->current_scope, name, value, facts->values};
    facts->values = entry;
    facts->value_count++;
}

static TSNode ts_callback_local_value(TSLSPContext *ctx, TSNode identifier,
                                       CBMScope **value_scope) {
    TSNode none = {0};
    struct TSLibCallbackFacts *facts = ctx->callback_facts;
    char *name = node_text(ctx, identifier);
    if (facts && !name)
        facts->truncated = true;
    if (!facts || !name || !ctx->written_functions ||
        cbm_scope_contains(ctx->written_functions->parent, name))
        return none;
    const CBMScope *owner = ts_scope_binding_owner(ctx->current_scope, name);
    for (TSLibCallbackValue *value = facts->values; value; value = value->next) {
        if (value->scope == owner && strcmp(value->name, name) == 0) {
            *value_scope = value->scope;
            return value->value;
        }
    }
    if (owner || ctx->isolated_page_context ||
        cbm_scope_contains(ctx->written_functions, name))
        return none;
    // Only an exact, unshadowed module declaration is admitted. No short-name search.
    TSNode found = {0};
    TSTreeCursor cursor = ts_tree_cursor_new(ctx->file_root);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        do {
            TSNode child = ts_tree_cursor_current_node(&cursor);
            if (node_kind_is(child, "export_statement"))
                child = ts_node_named_child(child, 0);
            if (!node_kind_is(child, "function_declaration"))
                continue;
            TSNode declared = ts_node_child_by_field_name(child, "name", TS_LSP_FIELD_LEN("name"));
            char *declared_name = node_text(ctx, declared);
            if (declared_name && strcmp(declared_name, name) == 0) {
                if (!ts_node_is_null(found)) {
                    found = none;
                    break;
                }
                found = child;
            }
        } while (ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
    return found;
}

static bool ts_callback_function(TSNode node) {
    return node_kind_is(node, "arrow_function") || node_kind_is(node, "function_expression") ||
           node_kind_is(node, "function_declaration");
}

static TSNode ts_callback_return(TSLSPContext *ctx, TSNode function) {
    struct TSLibCallbackFacts *facts = ctx->callback_facts;
    TSNode body = ts_node_child_by_field_name(function, "body", TS_LSP_FIELD_LEN("body"));
    if (!node_kind_is(body, "statement_block"))
        return body;
    TSNode returned = {0};
    uint32_t count = ts_node_named_child_count(body);
    for (uint32_t i = 0; i < count; i++) {
        TSNode statement = ts_node_named_child(body, i);
        if (node_kind_is(statement, "comment"))
            continue;
        if (node_kind_is(statement, "lexical_declaration") && ts_node_is_null(returned) &&
            node_kind_is(ts_node_child(statement, 0), "const")) {
            uint32_t declarations = ts_node_named_child_count(statement);
            for (uint32_t j = 0; j < declarations; j++) {
                TSNode declaration = ts_node_named_child(statement, j);
                TSNode name = ts_node_child_by_field_name(declaration, "name",
                                                            TS_LSP_FIELD_LEN("name"));
                TSNode value = ts_node_child_by_field_name(declaration, "value",
                                                             TS_LSP_FIELD_LEN("value"));
                if (!node_kind_is(name, "identifier") ||
                    (!ts_callback_function(value) && !node_kind_is(value, "identifier")))
                    return (TSNode){0};
            }
            continue;
        }
        // shortcut: only inert const aliases and one direct return are modeled;
        // add CFG facts before accepting guarded returns or side effects.
        if (!node_kind_is(statement, "return_statement") || !ts_node_is_null(returned))
            return (TSNode){0};
        returned = ts_node_named_child(statement, 0);
    }
    for (int depth = 0; node_kind_is(returned, "identifier"); depth++) {
        if (!facts || facts->truncated)
            return (TSNode){0};
        if (++facts->work > TS_CALLBACK_WORK || depth > 8) {
            facts->truncated = true;
            return (TSNode){0};
        }
        char *name = node_text(ctx, returned);
        if (!name) {
            facts->truncated = true;
            return (TSNode){0};
        }
        if (!ctx->written_functions ||
            cbm_scope_contains(ctx->written_functions->parent, name))
            return (TSNode){0};
        TSNode bound = {0};
        for (uint32_t i = 0; i < count; i++) {
            TSNode statement = ts_node_named_child(body, i);
            if (!node_kind_is(statement, "lexical_declaration"))
                continue;
            uint32_t declarations = ts_node_named_child_count(statement);
            for (uint32_t j = 0; j < declarations; j++) {
                TSNode declaration = ts_node_named_child(statement, j);
                if (ts_node_start_byte(declaration) >= ts_node_start_byte(returned))
                    break;
                if (++facts->work > TS_CALLBACK_WORK) {
                    facts->truncated = true;
                    return (TSNode){0};
                }
                TSNode declared = ts_node_child_by_field_name(declaration, "name",
                                                                TS_LSP_FIELD_LEN("name"));
                char *declared_name = node_text(ctx, declared);
                if (!declared_name) {
                    facts->truncated = true;
                    return (TSNode){0};
                }
                if (strcmp(declared_name, name) == 0)
                    bound = ts_node_child_by_field_name(declaration, "value",
                                                          TS_LSP_FIELD_LEN("value"));
            }
        }
        returned = bound;
    }
    return ts_callback_function(returned) ? returned : (TSNode){0};
}

static TSNode ts_callback_value(TSLSPContext *ctx, TSNode value, int depth) {
    struct TSLibCallbackFacts *facts = ctx->callback_facts;
    if (!facts || !ctx->collecting_callback_facts || facts->truncated || ts_node_is_null(value))
        return (TSNode){0};
    if (++facts->work > TS_CALLBACK_WORK || depth > 8) {
        facts->truncated = true;
        return (TSNode){0};
    }
    if (ts_callback_function(value))
        return value;
    if (node_kind_is(value, "parenthesized_expression"))
        return ts_callback_value(ctx, ts_node_named_child(value, 0), depth + 1);
    if (node_kind_is(value, "ternary_expression") || node_kind_is(value, "binary_expression")) {
        bool conditional = node_kind_is(value, "ternary_expression");
        TSNode op = ts_node_child_by_field_name(value, "operator", TS_LSP_FIELD_LEN("operator"));
        if (!conditional && !node_kind_is(op, "&&") && !node_kind_is(op, "||") &&
            !node_kind_is(op, "??"))
            return (TSNode){0};
        TSNode left = ts_node_child_by_field_name(value, conditional ? "consequence" : "left",
                                                   conditional ? TS_LSP_FIELD_LEN("consequence")
                                                               : TS_LSP_FIELD_LEN("left"));
        TSNode right = ts_node_child_by_field_name(value, conditional ? "alternative" : "right",
                                                    conditional ? TS_LSP_FIELD_LEN("alternative")
                                                                : TS_LSP_FIELD_LEN("right"));
        left = ts_callback_value(ctx, left, depth + 1);
        right = ts_callback_value(ctx, right, depth + 1);
        return left.id == right.id ? left : (TSNode){0};
    }
    if (node_kind_is(value, "identifier") ||
        node_kind_is(value, "shorthand_property_identifier")) {
        CBMScope *saved = ctx->current_scope, *scope = saved;
        TSNode bound = ts_callback_local_value(ctx, value, &scope);
        ctx->current_scope = scope;
        TSNode resolved = ts_callback_value(ctx, bound, depth + 1);
        ctx->current_scope = saved;
        return resolved;
    } else if (node_kind_is(value, "call_expression")) {
        TSNode function = ts_node_child_by_field_name(value, "function",
                                                      TS_LSP_FIELD_LEN("function"));
        if (node_kind_is(function, "identifier")) {
            function = ts_callback_value(ctx, function, depth + 1);
            // An async factory returns a Promise, not its returned callback value.
            if (!ts_callback_function(function) ||
                node_kind_is(ts_node_child(function, 0), "async"))
                return (TSNode){0};
            TSNode returned = ts_callback_return(ctx, function);
            // Returned identifiers belong to the factory's scope, not its caller's.
            if (ts_callback_function(returned))
                return ts_callback_value(ctx, returned, depth + 1);
        }
    }
    return (TSNode){0};
}

static void ts_callback_propagate(TSLSPContext *ctx, TSNode value, const CBMType *expected,
                                   unsigned environment, int depth) {
    TSNode resolved = ts_callback_value(ctx, value, depth);
    if (!ts_node_is_null(resolved)) {
        ts_callback_record(ctx, resolved, expected, environment);
        return;
    }
    if (!ctx->callback_facts || ctx->callback_facts->truncated || ts_node_is_null(value))
        return;
    if (node_kind_is(value, "identifier") ||
        node_kind_is(value, "shorthand_property_identifier")) {
        CBMScope *saved = ctx->current_scope, *scope = saved;
        TSNode bound = ts_callback_local_value(ctx, value, &scope);
        ctx->current_scope = scope;
        ts_callback_propagate(ctx, bound, NULL, environment, depth + 1);
        ctx->current_scope = saved;
    } else if (node_kind_is(value, "ternary_expression") ||
               node_kind_is(value, "binary_expression") ||
               node_kind_is(value, "sequence_expression") ||
               node_kind_is(value, "parenthesized_expression") ||
               node_kind_is(value, "spread_element") || node_kind_is(value, "await_expression") ||
               node_kind_is(value, "as_expression") || node_kind_is(value, "satisfies_expression") ||
               node_kind_is(value, "type_assertion") || node_kind_is(value, "non_null_expression")) {
        uint32_t count = ts_node_named_child_count(value);
        for (uint32_t i = 0; i < count; i++)
            ts_callback_propagate(ctx, ts_node_named_child(value, i), NULL, environment, depth + 1);
    }
}

static TSNode ts_callback_parameter(TSNode function, uint32_t index) {
    TSNode params = ts_node_child_by_field_name(function, "parameters",
                                                TS_LSP_FIELD_LEN("parameters"));
    TSNode parameter = !ts_node_is_null(params)
                           ? ts_node_named_child(params, index)
                           : index == 0 ? ts_node_child_by_field_name(
                                              function, "parameter", TS_LSP_FIELD_LEN("parameter"))
                                        : (TSNode){0};
    if (node_kind_is(parameter, "required_parameter") ||
        node_kind_is(parameter, "optional_parameter")) {
        if (!ts_node_is_null(ts_node_child_by_field_name(parameter, "value",
                                                         TS_LSP_FIELD_LEN("value"))))
            return (TSNode){0};
        TSNode pattern = ts_node_child_by_field_name(parameter, "pattern",
                                                      TS_LSP_FIELD_LEN("pattern"));
        if (ts_node_is_null(pattern))
            pattern = ts_node_child_by_field_name(parameter, "name", TS_LSP_FIELD_LEN("name"));
        parameter = pattern;
    }
    return node_kind_is(parameter, "identifier") ? parameter : (TSNode){0};
}

static void ts_callback_record_argument(TSLSPContext *ctx, TSNode function, uint32_t parameter,
                                          TSNode value) {
    struct TSLibCallbackFacts *facts = ctx->callback_facts;
    if (!facts || facts->truncated)
        return;
    for (int i = 0; i < facts->argument_count; i++) {
        TSLibCallbackArgument *argument = &facts->arguments[i];
        if (argument->function.id != function.id || argument->parameter != parameter)
            continue;
        if (argument->value.id != value.id)
            argument->conflict = true;
        if (argument->conflict) {
            ts_callback_record(ctx, argument->value, NULL, ctx->library_environment);
            if (!ts_node_is_null(value))
                ts_callback_record(ctx, value, NULL, ctx->library_environment);
        }
        return;
    }
    if (facts->argument_count == TS_CALLBACK_LIMIT) {
        facts->truncated = true;
        return;
    }
    facts->arguments[facts->argument_count++] = (TSLibCallbackArgument){
        .function = function, .value = value, .parameter = parameter,
        .conflict = ts_node_is_null(value)};
}

static void ts_callback_bind_arguments(TSLSPContext *ctx, TSNode function) {
    struct TSLibCallbackFacts *facts = ctx->callback_facts;
    const struct TSLibCallbackFacts *previous = facts ? facts->previous : NULL;
    if (!ctx->collecting_callback_facts || !previous || previous->truncated)
        return;
    bool conflict = false;
    for (int i = 0; i < previous->count; i++) {
        if (previous->items[i].node.id == function.id)
            conflict = previous->items[i].conflict;
    }
    for (int i = 0; i < previous->argument_count; i++) {
        const TSLibCallbackArgument *argument = &previous->arguments[i];
        if (argument->function.id != function.id || ts_node_is_null(argument->value))
            continue;
        if (conflict || argument->conflict) {
            ts_callback_record(ctx, argument->value, NULL, ctx->library_environment);
            continue;
        }
        TSNode parameter = ts_callback_parameter(function, argument->parameter);
        char *name = ts_node_is_null(parameter) ? NULL : node_text(ctx, parameter);
        if (!name || !cbm_scope_lookup_local(ctx->current_scope, name))
            facts->truncated = true;
        else
            ts_callback_bind_value(ctx, name, argument->value);
    }
}

static unsigned ts_callback_environment(TSLSPContext *ctx, TSNode function, uint32_t argument) {
    if (argument != 0 || !node_kind_is(function, "member_expression"))
        return ctx->library_environment;
    TSNode object = ts_node_child_by_field_name(function, "object", TS_LSP_FIELD_LEN("object"));
    TSNode property = ts_node_child_by_field_name(function, "property",
                                                  TS_LSP_FIELD_LEN("property"));
    char *name = node_text(ctx, property);
    const CBMRegisteredFunc *method = name
                                         ? lookup_method(ctx, ts_eval_expr_type(ctx, object), name)
                                         : NULL;
    if (!method || !ts_library_qn(method->qualified_name))
        return ctx->library_environment;
    for (size_t i = 0; i < sizeof(ts_lib_members) / sizeof(ts_lib_members[0]); i++) {
        const TSLibMember *member = &ts_lib_members[i];
        if (member->browser && method->receiver_type &&
            strcmp(member->owner, method->receiver_type) == 0 && strcmp(member->name, name) == 0)
            return 2;
    }
    return ctx->library_environment;
}

static void ts_collect_call_context(TSLSPContext *ctx, TSNode call) {
    if (!ctx->collecting_callback_facts || !ctx->callback_facts)
        return;
    TSNode function = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    TSNode args = ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments"));
    uint32_t argc = ts_node_named_child_count(args);
    if (argc > 15) {
        ctx->callback_facts->truncated = true;
        return;
    }
    TSNode local = node_kind_is(function, "identifier")
                       ? ts_callback_value(ctx, function, 0) : (TSNode){0};
    uint32_t formal_count = 0;
    if (ts_callback_function(local)) {
        TSNode formals = ts_node_child_by_field_name(local, "parameters",
                                                      TS_LSP_FIELD_LEN("parameters"));
        formal_count = !ts_node_is_null(formals) ? ts_node_named_child_count(formals)
                                                : !ts_node_is_null(ts_callback_parameter(local, 0));
        if (formal_count > 15) {
            ctx->callback_facts->truncated = true;
            return;
        }
        const CBMType *params[17] = {0};
        const char *names[17] = {0};
        for (uint32_t i = 0; i < argc; i++) {
            params[i] = ts_eval_expr_type(ctx, ts_node_named_child(args, i));
            names[i] = cbm_arena_sprintf(ctx->arena, "_%u", i);
            if (!names[i]) {
                ctx->callback_facts->truncated = true;
                return;
            }
        }
        const CBMType *returns[] = {cbm_type_unknown(), NULL};
        const CBMType *type = cbm_type_func(ctx->arena, names, params, returns);
        if (!type || type->kind != CBM_TYPE_FUNC || !type->data.func.param_names ||
            !type->data.func.param_types || !type->data.func.return_types) {
            ctx->callback_facts->truncated = true;
            return;
        }
        ts_callback_record(ctx, local, type, ctx->library_environment);
    }
    const CBMType *signature = ts_signature_for_call(ctx, function, args);
    const CBMCompilerSite *site = ts_compiler_site(ctx, call);
    int param_count = 0;
    if (signature && signature->kind == CBM_TYPE_FUNC && signature->data.func.param_types) {
        while (signature->data.func.param_types[param_count])
            param_count++;
    }
    bool spread = false;
    for (uint32_t i = 0; i < argc; i++)
        spread |= node_kind_is(ts_node_named_child(args, i), "spread_element");
    for (uint32_t i = 0; i < argc || i < formal_count; i++) {
        const CBMType *expected = (int)i < param_count
                                      ? ts_callback_callable(signature->data.func.param_types[i])
                                      : NULL;
        expected = ts_compiler_callback_type(ctx, ts_compiler_callback(site, i), expected);
        if (ts_callback_function(local) && !ts_node_is_null(ts_callback_parameter(local, i))) {
            TSNode actual = i < argc ? ts_callback_value(ctx, ts_node_named_child(args, i), 0)
                                    : (TSNode){0};
            char *name = node_text(ctx, ts_callback_parameter(local, i));
            if (!name)
                ctx->callback_facts->truncated = true;
            bool blocked = spread || !ctx->written_functions || !name ||
                           cbm_scope_contains(ctx->written_functions->parent, name);
            ts_callback_record_argument(ctx, local, i, blocked ? (TSNode){0} : actual);
            if (blocked && !ts_node_is_null(actual))
                ts_callback_record(ctx, actual, NULL, ctx->library_environment);
            if (!expected && !blocked)
                continue;
        }
        if (i < argc)
            ts_callback_propagate(ctx, ts_node_named_child(args, i), expected,
                                   ts_callback_environment(ctx, function, i), 0);
    }
}

static const CBMDefinition *ts_unique_raw_callable_def(TSLSPContext *ctx, const char *qn) {
    if (!ctx->file_defs)
        return NULL;
    const CBMDefinition *match = NULL;
    for (int i = 0; i < ctx->file_defs->count; i++) {
        const CBMDefinition *def = &ctx->file_defs->items[i];
        if (!def->qualified_name || strcmp(def->qualified_name, qn) != 0)
            continue;
        if (match || def->name_source_origin != CBM_SOURCE_ORIGIN_RAW)
            return NULL;
        match = def;
    }
    return match;
}

/* An isolated root is a callback scope. Its locals may share a graph QN
 * with a host declaration or another callback, so require the exact anchor. */
static bool ts_isolated_callable_matches(TSLSPContext *ctx, const char *qn, TSNode name) {
    const CBMDefinition *match = ts_unique_raw_callable_def(ctx, qn);
    return match && match->name_start_byte == ts_node_start_byte(name) &&
           match->name_end_byte == ts_node_end_byte(name);
}

/* Only the import walk can prove a scoped loader or escaped require.
 * The recorded declarators are already in source order. */
static void ts_collect_require_sites(TSLSPContext *ctx, const CBMImportArray *imports) {
    ctx->file_imports = imports;
    if (!imports)
        return;
    for (int i = 0; i < imports->count; i++) {
        const CBMImport *row = &imports->items[i];
        if (row->kind != CBM_IMPORT_KIND_REQUIRE_MEMBER || !row->start_byte)
            continue;
        if (!ctx->require_sites) {
            ctx->require_sites = cbm_arena_alloc(ctx->arena, (size_t)(imports->count - i) *
                                                                 sizeof(*ctx->require_sites));
            if (!ctx->require_sites)
                return;
        }
        ctx->require_sites[ctx->require_site_count++] = i;
    }
}

static bool ts_has_require_site(const TSLSPContext *ctx, TSNode decl) {
    int lo = 0, hi = ctx->require_site_count;
    uint32_t start = ts_node_start_byte(decl);
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        uint32_t offset = ctx->file_imports->items[ctx->require_sites[mid]].start_byte;
        if (offset == start)
            return true;
        if (offset < start)
            lo = mid + 1;
        else
            hi = mid;
    }
    return false;
}

static bool ts_flat_require_pattern(const TSLSPContext *ctx, TSNode decl) {
    if (!cbm_cjs_flat_require_pattern(decl, ctx->source))
        return ts_has_require_site(ctx, decl);
    TSNode keyword =
        ts_node_child_by_field_name(ts_node_parent(decl), "kind", TS_LSP_FIELD_LEN("kind"));
    return node_kind_is(keyword, "const");
}

static void ts_bind_unknown_pattern_name(TSLSPContext *ctx, TSNode local) {
    const char *name = node_text(ctx, local);
    if (name && !ts_has_named_import(ctx, name))
        cbm_scope_bind(ctx->current_scope, name, cbm_type_unknown());
}

static bool ts_repeated_require_var(TSLSPContext *ctx, TSNode decl) {
    if (!ctx->require_site_count)
        return false;
    TSNode statement = ts_node_parent(decl);
    if (!node_kind_is(statement, "variable_declaration") ||
        !node_kind_is(ts_node_parent(statement), "program") ||
        !ts_node_is_null(ts_node_child_by_field_name(decl, "value", TS_LSP_FIELD_LEN("value"))))
        return false;
    TSNode name = ts_node_child_by_field_name(decl, "name", TS_LSP_FIELD_LEN("name"));
    if (!node_kind_is(name, "identifier"))
        return false;
    const char *local = node_text(ctx, name);
    for (int i = 0; local && i < ctx->require_site_count; i++) {
        const CBMImport *row = &ctx->file_imports->items[ctx->require_sites[i]];
        if (row->member && row->local_name && !strcmp(row->local_name, local))
            return true;
    }
    return false;
}

/* Only the extraction pass knows which mutable names survive writes. The
 * other entries in the same pattern still introduce local bindings. */
static bool ts_bind_mutable_require_pattern(TSLSPContext *ctx, TSNode decl) {
    if (!cbm_cjs_flat_require_pattern(decl, ctx->source))
        return ts_repeated_require_var(ctx, decl);
    TSNode pattern = ts_node_child_by_field_name(decl, "name", TS_LSP_FIELD_LEN("name"));
    for (uint32_t i = 0; i < ts_node_named_child_count(pattern); i++) {
        TSNode member;
        TSNode local;
        if (!cbm_cjs_flat_pattern_entry(ts_node_named_child(pattern, i), &member, &local))
            continue;
        ts_bind_unknown_pattern_name(ctx, local);
    }
    return true;
}

// Bind a variable_declarator: `let x: T = init` / `const x = init` / `var x = ...`.
static void bind_variable_declarator(TSLSPContext *ctx, TSNode decl) {
    TSNode name = ts_node_child_by_field_name(decl, "name", TS_LSP_FIELD_LEN("name"));
    TSNode tann = ts_node_child_by_field_name(decl, "type", TS_LSP_FIELD_LEN("type"));
    TSNode value = ts_node_child_by_field_name(decl, "value", TS_LSP_FIELD_LEN("value"));
    if (ts_node_is_null(name))
        return;
    /* #3406: a flat relative require binds imports, not local values. */
    if (ts_flat_require_pattern(ctx, decl) || ts_bind_mutable_require_pattern(ctx, decl))
        return;

    const CBMType *declared = NULL;
    if (!ts_node_is_null(tann)) {
        // type_annotation contains the actual type as a named child.
        TSNode tch = ts_node_named_child(tann, 0);
        if (!ts_node_is_null(tch))
            declared = ts_parse_type_node(ctx, tch);
    }
    const CBMType *inferred =
        ts_node_is_null(value) ? cbm_type_unknown() : ts_eval_expr_type(ctx, value);
    const CBMType *bound = (declared && !cbm_type_is_unknown(declared)) ? declared : inferred;

    if (node_kind_is(name, "identifier")) {
        char *nm = node_text(ctx, name);
        if (nm) {
            const char *callable_qn = NULL;
            TSNode declaration = ts_node_parent(decl);
            /* A mutable value's signature does not prove which function it holds. */
            if (node_kind_is(ts_node_child(declaration, 0), "const")) {
                ts_callback_bind_value(ctx, nm, value);
                if (ts_commonjs_callable_admitted(ctx, nm))
                    callable_qn = ts_commonjs_callable(ctx, decl);
                if (!callable_qn && node_kind_is(value, "identifier")) {
                    char *target_name = node_text(ctx, value);
                    if (ctx->written_functions &&
                        !cbm_scope_contains(ctx->written_functions, target_name)) {
                        const CBMVarBinding *binding =
                            cbm_scope_lookup_binding(ctx->current_scope, target_name);
                        const CBMRegisteredFunc *target = NULL;
                        if (binding) {
                            callable_qn = binding->callable_qn;
                        } else {
                            target = ts_exact_imported_function(ctx, target_name);
                            if (!target)
                                target = ts_exact_same_module_function(ctx, target_name);
                            if (target)
                                callable_qn = target->qualified_name;
                        }
                    }
                } else if ((node_kind_is(value, "arrow_function") ||
                            node_kind_is(value, "function_expression")) &&
                           ctx->current_scope && !ctx->current_scope->parent && ctx->module_qn) {
                    const char *qn = cbm_js_object_owner(&ctx->js_object_owners, name);
                    if (!qn)
                        qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, nm);
                    const CBMRegisteredFunc *target = cbm_registry_lookup_func(ctx->registry, qn);
                    if (target && (!ctx->isolated_page_context ||
                                   ts_isolated_callable_matches(ctx, qn, name)))
                        callable_qn = target->qualified_name;
                } else if (node_kind_is(value, "call_expression")) {
                    TSNode fn = ts_node_child_by_field_name(value, "function",
                                                            TS_LSP_FIELD_LEN("function"));
                    TSNode args = ts_node_child_by_field_name(value, "arguments",
                                                              TS_LSP_FIELD_LEN("arguments"));
                    const char *module = ts_import_module_for_local(ctx, nm, NULL);
                    TSNode arg = ts_node_named_child(args, 0);
                    if (node_kind_is(fn, "identifier") && node_kind_is(arg, "string") &&
                        ts_module_is_node_builtin(module) &&
                        ts_node_require_available(ctx)) {
                        char *fn_name = node_text(ctx, fn);
                        char *specifier = node_text(ctx, arg);
                        size_t length = specifier ? strlen(specifier) : 0;
                        if (fn_name && strcmp(fn_name, "require") == 0 && length >= 2 &&
                            strlen(module) == length - 2 &&
                            strncmp(specifier + 1, module, length - 2) == 0)
                            bound = cbm_type_named(ctx->arena, module);
                    }
                }
            }
            cbm_scope_bind_callable(ctx->current_scope, nm, bound, callable_qn);
        }
    } else if (node_kind_is(name, "object_pattern")) {
        // Destructure object: `const { a, b } = obj` — bind a and b to obj.a and obj.b types.
        ts_bind_object_pattern(ctx, name, bound);
    } else if (node_kind_is(name, "array_pattern")) {
        // Destructure array / tuple: `const [a, b] = pair`.
        uint32_t nc = ts_node_named_child_count(name);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode pn = ts_node_named_child(name, i);
            if (ts_node_is_null(pn) || !node_kind_is(pn, "identifier"))
                continue;
            char *pnm = node_text(ctx, pn);
            if (!pnm)
                continue;
            const CBMType *et = cbm_type_unknown();
            if (bound && bound->kind == CBM_TYPE_TEMPLATE &&
                bound->data.template_type.template_args &&
                bound->data.template_type.arg_count >= 1) {
                et = bound->data.template_type.template_args[0];
            } else if (bound && bound->kind == CBM_TYPE_TUPLE && bound->data.tuple.elems &&
                       (int)i < bound->data.tuple.count) {
                et = bound->data.tuple.elems[i];
            }
            cbm_scope_bind(ctx->current_scope, pnm, et);
        }
    }
}

// JS exposes parameter patterns directly; TS wraps them with optional annotations.
static void bind_parameter(TSLSPContext *ctx, TSNode param) {
    if (ts_node_is_null(param))
        return;
    const char *pk = ts_node_type(param);
    /* The JS grammar exposes bare identifiers and patterns as parameters. */
    if (strcmp(pk, "identifier") == 0 ||
        strcmp(pk, "shorthand_property_identifier_pattern") == 0) {
        char *name = node_text(ctx, param);
        if (name)
            cbm_scope_bind(ctx->current_scope, name, cbm_type_unknown());
        return;
    }
    if (strcmp(pk, "assignment_pattern") == 0 ||
        strcmp(pk, "object_assignment_pattern") == 0) {
        bind_parameter(ctx, ts_node_child_by_field_name(param, "left", TS_LSP_FIELD_LEN("left")));
        return;
    }
    if (strcmp(pk, "rest_pattern") == 0) {
        bind_parameter(ctx, ts_node_named_child(param, 0));
        return;
    }
    if (strcmp(pk, "object_pattern") == 0 || strcmp(pk, "array_pattern") == 0) {
        uint32_t count = ts_node_named_child_count(param);
        for (uint32_t i = 0; i < count; i++) {
            TSNode child = ts_node_named_child(param, i);
            if (node_kind_is(child, "pair_pattern"))
                child = ts_node_child_by_field_name(child, "value", TS_LSP_FIELD_LEN("value"));
            bind_parameter(ctx, child);
        }
        return;
    }
    if (strcmp(pk, "required_parameter") != 0 && strcmp(pk, "optional_parameter") != 0 &&
        strcmp(pk, "tuple_parameter") != 0 && strcmp(pk, "optional_tuple_parameter") != 0)
        return;

    // Find pattern: try field "pattern", then "name", then first non-type named child.
    TSNode pattern = ts_node_child_by_field_name(param, "pattern", TS_LSP_FIELD_LEN("pattern"));
    if (ts_node_is_null(pattern)) {
        pattern = ts_node_child_by_field_name(param, "name", TS_LSP_FIELD_LEN("name"));
    }
    if (ts_node_is_null(pattern)) {
        uint32_t nc = ts_node_named_child_count(param);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode c = ts_node_named_child(param, i);
            if (ts_node_is_null(c))
                continue;
            const char *k = ts_node_type(c);
            if (strcmp(k, "type_annotation") == 0)
                continue;
            if (strcmp(k, "decorator") == 0)
                continue;
            pattern = c;
            break;
        }
    }
    if (ts_node_is_null(pattern))
        return;

    // Find the type annotation: prefer field "type", fall back to descending into a child
    // of kind "type_annotation".
    TSNode tann = ts_node_child_by_field_name(param, "type", TS_LSP_FIELD_LEN("type"));
    if (ts_node_is_null(tann)) {
        uint32_t nc = ts_node_named_child_count(param);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode c = ts_node_named_child(param, i);
            if (!ts_node_is_null(c) && strcmp(ts_node_type(c), "type_annotation") == 0) {
                tann = c;
                break;
            }
        }
    }

    const CBMType *t = cbm_type_unknown();
    if (!ts_node_is_null(tann)) {
        // The tree may give us either the type_annotation node or its inner type node.
        TSNode tch = (strcmp(ts_node_type(tann), "type_annotation") == 0)
                         ? ts_node_named_child(tann, 0)
                         : tann;
        if (!ts_node_is_null(tch)) {
            const char *tk = ts_node_type(tch);
            // Inline object type `{ a: T; b: U }` — walk members and build OBJECT_LIT
            // directly via AST. Falling back to text-parsing the node would yield UNKNOWN.
            if (strcmp(tk, "object_type") == 0) {
                const char *p_names[32] = {0};
                const CBMType *p_types[32] = {0};
                int pcount = 0;
                uint32_t omc = ts_node_named_child_count(tch);
                for (uint32_t oi = 0; oi < omc && pcount < 31; oi++) {
                    TSNode m = ts_node_named_child(tch, oi);
                    if (ts_node_is_null(m))
                        continue;
                    const char *mk = ts_node_type(m);
                    if (strcmp(mk, "property_signature") == 0) {
                        TSNode pname =
                            ts_node_child_by_field_name(m, "name", TS_LSP_FIELD_LEN("name"));
                        TSNode ptype =
                            ts_node_child_by_field_name(m, "type", TS_LSP_FIELD_LEN("type"));
                        if (ts_node_is_null(pname))
                            continue;
                        char *pnm_text = node_text(ctx, pname);
                        if (!pnm_text)
                            continue;
                        const CBMType *pt = cbm_type_unknown();
                        if (!ts_node_is_null(ptype)) {
                            TSNode ptch = (strcmp(ts_node_type(ptype), "type_annotation") == 0)
                                              ? ts_node_named_child(ptype, 0)
                                              : ptype;
                            if (!ts_node_is_null(ptch))
                                pt = ts_parse_type_node(ctx, ptch);
                        }
                        p_names[pcount] = pnm_text;
                        p_types[pcount] = pt;
                        pcount++;
                    }
                }
                p_names[pcount] = NULL;
                p_types[pcount] = NULL;
                t = cbm_type_object_lit(ctx->arena, p_names, p_types, NULL, NULL);
            } else {
                t = ts_parse_type_node(ctx, tch);
            }
        }
    }

    if (node_kind_is(pattern, "identifier")) {
        char *nm = node_text(ctx, pattern);
        if (nm)
            cbm_scope_bind(ctx->current_scope, nm, t);
    } else if (node_kind_is(pattern, "object_pattern")) {
        ts_bind_object_pattern(ctx, pattern, t);
    } else if (node_kind_is(pattern, "array_pattern")) {
        uint32_t nc = ts_node_named_child_count(pattern);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode p = ts_node_named_child(pattern, i);
            if (!node_kind_is(p, "identifier")) {
                bind_parameter(ctx, p);
                continue;
            }
            char *pnm = node_text(ctx, p);
            if (!pnm)
                continue;
            const CBMType *et = cbm_type_unknown();
            if (t && t->kind == CBM_TYPE_TEMPLATE && t->data.template_type.template_args &&
                t->data.template_type.arg_count >= 1) {
                et = t->data.template_type.template_args[0];
            }
            cbm_scope_bind(ctx->current_scope, pnm, et);
        }
    } else {
        bind_parameter(ctx, pattern);
    }
}

void ts_process_statement(TSLSPContext *ctx, TSNode node) {
    if (!ctx || ts_node_is_null(node))
        return;
    const char *kind = ts_node_type(node);

    if (strcmp(kind, "lexical_declaration") == 0 || strcmp(kind, "variable_declaration") == 0) {
        uint32_t nc = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode c = ts_node_named_child(node, i);
            if (node_kind_is(c, "variable_declarator"))
                bind_variable_declarator(ctx, c);
        }
    } else if (strcmp(kind, "for_in_statement") == 0 || strcmp(kind, "for_of_statement") == 0) {
        TSNode left = ts_node_child_by_field_name(node, "left", TS_LSP_FIELD_LEN("left"));
        TSNode right = ts_node_child_by_field_name(node, "right", TS_LSP_FIELD_LEN("right"));
        if (!ts_node_is_null(left) && !ts_node_is_null(right)) {
            const CBMType *iter = ts_eval_expr_type(ctx, right);
            const CBMType *elem = cbm_type_unknown();
            if (iter && iter->kind == CBM_TYPE_TEMPLATE && iter->data.template_type.template_args &&
                iter->data.template_type.arg_count >= 1) {
                elem = iter->data.template_type.template_args[0];
            }
            // left is typically `lexical_declaration` of `(let x of arr)` or bare identifier.
            if (node_kind_is(left, "lexical_declaration") ||
                node_kind_is(left, "variable_declaration")) {
                TSNode v = ts_node_named_child(left, 0);
                if (node_kind_is(v, "variable_declarator")) {
                    TSNode nm = ts_node_child_by_field_name(v, "name", TS_LSP_FIELD_LEN("name"));
                    if (node_kind_is(nm, "identifier")) {
                        char *s = node_text(ctx, nm);
                        if (s)
                            cbm_scope_bind(ctx->current_scope, s, elem);
                    }
                }
            } else if (node_kind_is(left, "identifier")) {
                char *s = node_text(ctx, left);
                if (s)
                    cbm_scope_bind(ctx->current_scope, s, elem);
            }
        }
    }
}

// ── Call resolution + tree walk ───────────────────────────────────────────────

static void resolve_value_references_at(TSLSPContext *ctx, TSNode call_node) {
    if (!ctx || !ctx->enclosing_func_qn) {
        return;
    }
    TSNode args =
        ts_node_child_by_field_name(call_node, "arguments", TS_LSP_FIELD_LEN("arguments"));
    if (ts_node_is_null(args)) {
        return;
    }
    uint32_t count = ts_node_named_child_count(args);
    for (uint32_t i = 0; i < count; i++) {
        TSNode arg = ts_node_named_child(args, i);
        if (node_kind_is(arg, "member_expression")) {
            /* A direct `receiver.method` value can be promoted only when a
             * lexical receiver has one concrete registered method.  Reject
             * unions/intersections here: lookup_method() otherwise returns the
             * first member, which would turn a multi-target value into false
             * precision. */
            if (!ctx->cross_file_mode) {
                continue;
            }
            TSNode object = ts_node_child_by_field_name(arg, "object", TS_LSP_FIELD_LEN("object"));
            TSNode property =
                ts_node_child_by_field_name(arg, "property", TS_LSP_FIELD_LEN("property"));
            if (!node_kind_is(object, "identifier") ||
                !node_kind_is(property, "property_identifier")) {
                continue;
            }
            char *object_name = node_text(ctx, object);
            char *method_name = node_text(ctx, property);
            if (!object_name || !method_name ||
                !ts_scope_has_binding(ctx->current_scope, object_name)) {
                continue;
            }
            const CBMType *receiver = ts_eval_expr_type(ctx, object);
            const CBMType *base = receiver ? simplify_type(ctx, receiver) : NULL;
            base = base ? unwrap_passthrough_template(base) : NULL;
            if (!base || (base->kind != CBM_TYPE_NAMED && base->kind != CBM_TYPE_TEMPLATE)) {
                continue;
            }
            const CBMRegisteredFunc *target = lookup_method(ctx, receiver, method_name);
            if (target && target->qualified_name && !(target->flags & CBM_FUNC_FLAG_PROPERTY)) {
                if (ts_library_qn(target->qualified_name) || ts_library_builtin(ctx, target)) {
                    ts_emit_resolved_reference_reason(ctx, target->qualified_name,
                        "lsp_ts_bound_method_value_reference", 0.0f,
                        "external_symbol_not_indexed", property);
                } else {
                    ts_emit_resolved_reference(ctx, target->qualified_name,
                        "lsp_ts_bound_method_value_reference", 0.95f, property);
                }
            }
            continue;
        }
        if (!node_kind_is(arg, "identifier")) {
            continue;
        }
        char *name = node_text(ctx, arg);
        if (ts_scope_has_binding(ctx->current_scope, name)) {
            const char *callable_qn = cbm_scope_lookup_callable(ctx->current_scope, name);
            if (callable_qn && cbm_registry_lookup_func(ctx->registry, callable_qn)) {
                ts_emit_resolved_reference_reason(ctx, callable_qn,
                                                  "lsp_callable_value_reference", 0.95f,
                                                  name, arg);
                continue;
            }
            ts_block_shadowed_reference_usage(ctx, name, arg);
            continue;
        }
        /* Per-file resolution still performs the scope/shadow check above, but
         * promotion waits for the project-wide registry phase where the graph
         * target can be proved and materialized. */
        if (!ctx->cross_file_mode) {
            continue;
        }
        const CBMRegisteredFunc *target = ts_exact_same_module_function(ctx, name);
        const char *strategy = "lsp_ts_same_module_value_reference";
        const char *reason = NULL;
        if (!target) {
            target = ts_exact_imported_function(ctx, name);
            strategy = "lsp_ts_import_value_reference";
            /* `import { foo as bar }`: the site names `bar`, the target is `foo`. */
            if (target && strcmp(ts_import_export_name(ctx, name), name) != 0) {
                strategy = "lsp_callable_value_reference";
                reason = name;
            }
        }
        if (target) {
            ts_emit_resolved_reference_reason(ctx, target->qualified_name, strategy, 0.95f, reason,
                                              arg);
        }
    }
}

static TSNode unwrap_await_callee(TSNode node) {
    if (ts_node_is_null(node) || strcmp(ts_node_type(node), "await_expression") != 0 ||
        ts_node_named_child_count(node) == 0) {
        return node;
    }
    return ts_node_named_child(node, 0);
}

static bool ts_is_function_boundary(TSNode node);

static bool ts_await_operator_context(TSNode node) {
    for (TSNode parent = ts_node_parent(node); !ts_node_is_null(parent);
         parent = ts_node_parent(parent)) {
        if (ts_is_function_boundary(parent)) {
            uint32_t count = ts_node_child_count(parent);
            for (uint32_t i = 0; i < count; i++)
                if (node_kind_is(ts_node_child(parent, i), "async"))
                    return true;
            return false;
        }
        if (node_kind_is(parent, "program")) {
            uint32_t count = ts_node_named_child_count(parent);
            for (uint32_t i = 0; i < count; i++) {
                TSNode child = ts_node_named_child(parent, i);
                if (node_kind_is(child, "import_statement") ||
                    node_kind_is(child, "export_statement"))
                    return true;
            }
        }
    }
    return false;
}

static bool ts_await_operator_call(TSNode call, const char *source) {
    TSNode function = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    // The JS grammar can parse `await (value).method()` as a call to await.
    return node_kind_is(function, "identifier") &&
           ts_node_end_byte(function) - ts_node_start_byte(function) == 5 &&
           memcmp(source + ts_node_start_byte(function), "await", 5) == 0 &&
           ts_await_operator_context(call);
}

TSNode cbm_ts_call_start_node(TSNode node, const char *source) {
    uint32_t start = ts_node_start_byte(node);
    if (ts_node_end_byte(node) - start < 5 || memcmp(source + start, "await", 5) != 0)
        return node;

    // In `await (x).m()`, the grammar can make `await (x)` the receiver call.
    // The checker starts the real invocation at the opening parenthesis.
    TSNode head = node;
    do {
        if (node_kind_is(head, "member_expression") || node_kind_is(head, "subscript_expression")) {
            head = ts_node_child_by_field_name(head, "object", TS_LSP_FIELD_LEN("object"));
        } else if (node_kind_is(head, "call_expression")) {
            head = ts_node_child_by_field_name(head, "function", TS_LSP_FIELD_LEN("function"));
        } else {
            break;
        }
        if (node_kind_is(head, "call_expression") && ts_node_start_byte(head) == start &&
            ts_await_operator_call(head, source)) {
            TSNode args =
                ts_node_child_by_field_name(head, "arguments", TS_LSP_FIELD_LEN("arguments"));
            return node_kind_is(args, "arguments") ? args : node;
        }
    } while (!ts_node_is_null(head) && ts_node_start_byte(head) == start);
    return node;
}

static bool ts_pattern_may_shadow(TSLSPContext *ctx, TSNode pattern, const char *name,
                                  unsigned depth, bool bindings_only, bool exact) {
    if (ts_node_is_null(pattern))
        return false;
    if (depth > 8)
        return !exact;
    if (node_kind_is(pattern, "identifier") ||
        node_kind_is(pattern, "shorthand_property_identifier_pattern")) {
        uint32_t start = ts_node_start_byte(pattern), end = ts_node_end_byte(pattern);
        return ts_source_is(ctx, pattern, name) ||
               (!exact && memchr(ctx->source + start, '\\', end - start));
    }
    if (bindings_only) {
        const char *field = NULL;
        if (node_kind_is(pattern, "assignment_pattern") ||
            node_kind_is(pattern, "object_assignment_pattern"))
            field = "left";
        else if (node_kind_is(pattern, "pair_pattern"))
            field = "value";
        if (field) {
            TSNode binding = ts_node_child_by_field_name(pattern, field, (uint32_t)strlen(field));
            return ts_pattern_may_shadow(ctx, binding, name, depth + 1, true, exact);
        }
    }
    if (ts_node_named_child_count(pattern) == 0)
        return false;
    TSTreeCursor cursor = ts_tree_cursor_new(pattern);
    bool shadows = false;
    for (bool has_child = ts_tree_cursor_goto_first_child(&cursor); has_child;
         has_child = ts_tree_cursor_goto_next_sibling(&cursor)) {
        TSNode child = ts_tree_cursor_current_node(&cursor);
        if (ts_node_is_named(child) &&
            ts_pattern_may_shadow(ctx, child, name, depth + 1, bindings_only, exact)) {
            shadows = true;
            break;
        }
    }
    ts_tree_cursor_delete(&cursor);
    return shadows;
}

static bool ts_shadow_budget_exhausted(unsigned *budget, uint32_t count) {
    if (!budget)
        return false;
    if (count > *budget) {
        *budget = 0;
        return true;
    }
    *budget -= count;
    return false;
}

static bool ts_const_pattern_may_shadow(TSLSPContext *ctx, TSNode pattern, const char *name,
                                        unsigned *budget) {
    if (budget && !ts_node_is_null(pattern) &&
        ts_shadow_budget_exhausted(budget, ts_node_descendant_count(pattern)))
        return true;
    return ts_pattern_may_shadow(ctx, pattern, name, 0, false, false);
}

static bool ts_const_declaration_may_shadow(TSLSPContext *ctx, TSNode node, const char *name,
                                            unsigned *budget) {
    if (node_kind_is(node, "lexical_declaration") || node_kind_is(node, "variable_declaration") ||
        node_kind_is(node, "using_declaration")) {
        uint32_t children = ts_node_named_child_count(node);
        if (ts_shadow_budget_exhausted(budget, children))
            return true;
        TSTreeCursor cursor = ts_tree_cursor_new(node);
        bool shadows = false;
        for (bool has_child = ts_tree_cursor_goto_first_child(&cursor); has_child;
             has_child = ts_tree_cursor_goto_next_sibling(&cursor)) {
            TSNode declarator = ts_tree_cursor_current_node(&cursor);
            if (!ts_node_is_named(declarator))
                continue;
            TSNode binding = ts_node_child_by_field_name(declarator, "name", TS_LSP_FIELD_LEN("name"));
            if (ts_const_pattern_may_shadow(ctx, binding, name, budget)) {
                shadows = true;
                break;
            }
        }
        ts_tree_cursor_delete(&cursor);
        return shadows;
    } else if (ts_is_function_boundary(node) || node_kind_is(node, "class_declaration")) {
        TSNode binding = ts_node_child_by_field_name(node, "name", TS_LSP_FIELD_LEN("name"));
        return ts_const_pattern_may_shadow(ctx, binding, name, budget);
    }
    return false;
}

static bool ts_const_scope_may_shadow(TSLSPContext *ctx, TSNode scope, const char *name,
                                     unsigned *budget) {
    if (node_kind_is(scope, "statement_block")) {
        TSTreeCursor cursor = ts_tree_cursor_new(scope);
        bool shadows = false;
        for (bool has_child = ts_tree_cursor_goto_first_child(&cursor); has_child;
             has_child = ts_tree_cursor_goto_next_sibling(&cursor)) {
            TSNode child = ts_tree_cursor_current_node(&cursor);
            if (ts_node_is_named(child) && ts_const_declaration_may_shadow(ctx, child, name, budget)) {
                shadows = true;
                break;
            }
        }
        ts_tree_cursor_delete(&cursor);
        return shadows;
    } else if (node_kind_is(scope, "for_statement")) {
        TSNode init = ts_node_child_by_field_name(scope, "initializer", TS_LSP_FIELD_LEN("initializer"));
        return ts_const_declaration_may_shadow(ctx, init, name, budget);
    } else if (node_kind_is(scope, "for_in_statement")) {
        TSNode left = ts_node_child_by_field_name(scope, "left", TS_LSP_FIELD_LEN("left"));
        return ts_const_pattern_may_shadow(ctx, left, name, budget);
    } else if (node_kind_is(scope, "catch_clause")) {
        TSNode param = ts_node_child_by_field_name(scope, "parameter", TS_LSP_FIELD_LEN("parameter"));
        return ts_const_pattern_may_shadow(ctx, param, name, budget);
    }
    return false;
}

static bool ts_direct_eval_callee(TSLSPContext *ctx, TSNode node) {
    if (!node_kind_is(node, "identifier"))
        return false;
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    if (!ts_source_is(ctx, node, "eval") && !memchr(ctx->source + start, '\\', end - start))
        return false;
    TSNode callee = node, parent = ts_node_parent(callee);
    while (node_kind_is(parent, "parenthesized_expression")) {
        callee = parent;
        parent = ts_node_parent(callee);
    }
    return node_kind_is(parent, "call_expression") &&
           ts_node_eq(ts_node_child_by_field_name(parent, "function", TS_LSP_FIELD_LEN("function")),
                      callee);
}

static bool ts_const_arrow_reference(TSNode node) {
    return node_kind_is(node, "identifier") || node_kind_is(node, "shorthand_property_identifier") ||
           node_kind_is(node, "shorthand_property_identifier_pattern");
}

static bool ts_const_arrow_next_sibling(TSTreeCursor *cursor) {
    while (!ts_tree_cursor_goto_next_sibling(cursor)) {
        if (!ts_tree_cursor_goto_parent(cursor))
            return false;
    }
    return true;
}

static bool ts_const_arrow_next(TSTreeCursor *cursor) {
    return ts_tree_cursor_goto_first_child(cursor) || ts_const_arrow_next_sibling(cursor);
}

bool cbm_ts_js_const_arrow_source_safe(TSNode root, const char *source) {
    if (ts_node_is_null(root) || ts_node_has_error(root))
        return false;
    TSLSPContext ctx = {.source = source};
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    unsigned remaining = 524288;
    bool safe;
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
        // shortcut: keep the extra file traversal bounded until the native inventory can be shared.
        safe = remaining-- && !node_kind_is(node, "with_statement") && !ts_direct_eval_callee(&ctx, node) &&
               (!ts_const_arrow_reference(node) || !memchr(source + start, '\\', end - start));
    } while (safe && ts_const_arrow_next(&cursor));
    ts_tree_cursor_delete(&cursor);
    return safe;
}

static bool ts_const_arrow_plain_call(TSNode call, TSNode callee) {
    return node_kind_is(call, "call_expression") && node_kind_is(callee, "identifier") &&
           ts_node_eq(ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function")), callee) &&
           node_kind_is(ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments")),
                        "arguments") &&
           ts_node_is_null(ts_node_child_by_field_name(call, "optional_chain",
                                                       TS_LSP_FIELD_LEN("optional_chain")));
}

static bool ts_const_arrow_loop_body(TSNode loop, TSNode child, unsigned *remaining) {
    if (!ts_node_eq(ts_node_child_by_field_name(loop, "body", TS_LSP_FIELD_LEN("body")), child))
        return false;
    uint32_t head = ts_node_start_byte(child) - ts_node_start_byte(loop);
    if (head > *remaining) {
        *remaining = 0;
        return false;
    }
    *remaining -= head;
    if (node_kind_is(loop, "while_statement"))
        return true;
    if (node_kind_is(loop, "for_statement")) {
        TSNode init = ts_node_child_by_field_name(loop, "initializer", TS_LSP_FIELD_LEN("initializer"));
        return node_kind_is(init, "lexical_declaration") &&
               (node_kind_is(ts_node_child(init, 0), "let") || node_kind_is(ts_node_child(init, 0), "const"));
    }
    TSNode op = ts_node_child_by_field_name(loop, "operator", TS_LSP_FIELD_LEN("operator"));
    TSNode kind = ts_node_child_by_field_name(loop, "kind", TS_LSP_FIELD_LEN("kind"));
    if (!node_kind_is(op, "of") || (!node_kind_is(kind, "let") && !node_kind_is(kind, "const")))
        return false;
    for (uint32_t i = 1; i < ts_node_child_count(loop); i++) {
        TSNode token = ts_node_child(loop, i);
        if (node_kind_is(token, "await"))
            return false;
        if (node_kind_is(token, "("))
            return true;
    }
    return false;
}

static bool ts_arrow_may_shadow(TSLSPContext *ctx, TSNode arrow, TSNode body, const char *name,
                                unsigned *budget);

bool cbm_ts_js_const_if_block(TSNode block) {
    if (!node_kind_is(block, "statement_block"))
        return false;
    TSNode parent = ts_node_parent(block);
    return node_kind_is(parent, "else_clause") ||
           (node_kind_is(parent, "if_statement") &&
            ts_node_eq(ts_node_child_by_field_name(parent, "consequence",
                                                   TS_LSP_FIELD_LEN("consequence")), block));
}

bool cbm_ts_js_const_program_block(TSNode block) {
    return node_kind_is(block, "statement_block") && node_kind_is(ts_node_parent(block), "program");
}

static bool ts_const_arrow_optional_member_argument(TSNode arrow, TSNode body) {
    TSNode args = ts_node_parent(arrow);
    TSNode params = ts_node_child_by_field_name(arrow, "parameters", TS_LSP_FIELD_LEN("parameters"));
    if (!node_kind_is(body, "statement_block") || !node_kind_is(params, "formal_parameters") ||
        ts_node_named_child_count(params) != 0 || !node_kind_is(args, "arguments") ||
        ts_node_named_child_count(args) != 1 || !ts_node_eq(ts_node_named_child(args, 0), arrow))
        return false;
    TSNode call = ts_node_parent(args);
    TSNode member = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    TSNode statement = ts_node_parent(call);
    return node_kind_is(call, "call_expression") &&
           ts_node_eq(ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments")), args) &&
           node_kind_is(member, "member_expression") &&
           !ts_node_is_null(ts_node_child_by_field_name(member, "optional_chain",
                                                        TS_LSP_FIELD_LEN("optional_chain"))) &&
           node_kind_is(statement, "expression_statement") &&
           node_kind_is(ts_node_parent(statement), "statement_block");
}

static bool ts_hoisted_click_assignment(TSLSPContext *ctx, TSNode rhs, unsigned *lookups,
                                        unsigned limit);

static bool ts_const_arrow_onclick_assignment(TSLSPContext *ctx, TSNode arrow, TSNode body,
                                              unsigned *remaining) {
    if (!node_kind_is(body, "statement_block") || node_kind_is(ts_node_child(arrow, 0), "async"))
        return false;
    TSNode statement = ts_node_parent(ts_node_parent(arrow));
    TSNode block = ts_node_parent(statement), loop = ts_node_parent(block);
    if (!node_kind_is(loop, "for_statement") ||
        !ts_node_eq(ts_node_child_by_field_name(loop, "body", TS_LSP_FIELD_LEN("body")), block))
        return false;
    unsigned lookups = 0;
    bool matches = ts_hoisted_click_assignment(ctx, arrow, &lookups, *remaining);
    return !ts_shadow_budget_exhausted(remaining, lookups) && matches;
}

static bool ts_js_const_arrow_at(TSNode root, const char *source, const CBMResolvedCall *row,
                                 TSNode *caller_name, TSNode *target_name, unsigned *remaining,
                                 bool *callback, bool onclick_self_only) {
    const bool cross_arrow = callback != NULL;
    const char *name = row->callee_qn;
    if (row->site_end_byte > ts_node_end_byte(root) || strcmp(name, "eval") == 0 ||
        strcmp(name, "arguments") == 0)
        return false;
    TSLSPContext ctx = {.source = source};
    TSNode call = ts_node_named_descendant_for_byte_range(root, row->site_start_byte, row->site_end_byte);
    if (!node_kind_is(call, "call_expression"))
        return false;
    TSNode callee = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    if (!ts_const_arrow_plain_call(call, callee) || ts_node_start_byte(call) != row->site_start_byte ||
        ts_node_end_byte(call) != row->site_end_byte || !ts_source_is(&ctx, callee, name))
        return false;

    TSNode statement = call, scope = ts_node_parent(statement);
    unsigned depth = 128;
    unsigned *shadow_budget = cross_arrow ? remaining : NULL;
    bool nested = false, unsupported_scope = false, crosses_catch = false, crossed_arrow = false;
    TSNode loop = {0}, loop_child = {0}, inner_name = {0};
    TSNode binding_scope = {0}, binding_statement = {0};
    for (; !ts_node_is_null(scope); scope = ts_node_parent(scope)) {
        if (!depth-- || node_kind_is(scope, "class") ||
            node_kind_is(scope, "class_declaration") || node_kind_is(scope, "class_static_block") ||
            node_kind_is(scope, "switch_statement") || node_kind_is(scope, "with_statement"))
            return false;
        if (ts_is_function_boundary(scope)) {
            if (!cross_arrow || crossed_arrow || !node_kind_is(scope, "arrow_function") ||
                !ts_node_eq(ts_node_child_by_field_name(scope, "body", TS_LSP_FIELD_LEN("body")), statement))
                return false;
            crossed_arrow = true;
            if (onclick_self_only) {
                if (!ts_const_arrow_onclick_assignment(&ctx, scope, statement, remaining))
                    return false;
            } else if (!ts_const_arrow_optional_member_argument(scope, statement)) {
                TSNode declarator = ts_node_parent(scope);
                if (!node_kind_is(declarator, "variable_declarator") ||
                    !ts_node_eq(ts_node_child_by_field_name(declarator, "value", TS_LSP_FIELD_LEN("value")), scope))
                    return false;
                TSNode declaration = ts_node_parent(declarator);
                if (!node_kind_is(declaration, "lexical_declaration") ||
                    !node_kind_is(ts_node_child(declaration, 0), "const") ||
                    !node_kind_is(ts_node_parent(declaration), "statement_block"))
                    return false;
                inner_name = ts_node_child_by_field_name(declarator, "name", TS_LSP_FIELD_LEN("name"));
                if (!node_kind_is(inner_name, "identifier"))
                    return false;
            }
            if (ts_arrow_may_shadow(&ctx, scope, statement, name, remaining))
                return false;
        }
        if (node_kind_is(scope, "statement_block")) {
            TSNode parent = ts_node_parent(scope);
            if (ts_is_function_boundary(parent) &&
                ts_node_eq(ts_node_child_by_field_name(parent, "body", TS_LSP_FIELD_LEN("body")), scope) &&
                (!cross_arrow || crossed_arrow))
                break;
            if (!cross_arrow && cbm_ts_js_const_program_block(scope)) {
                if (!node_kind_is(statement, "expression_statement") ||
                    !ts_node_eq(ts_node_parent(call), statement))
                    return false;
                break;
            }
            nested = true;
            uint32_t children = ts_node_named_child_count(scope);
            if (children > *remaining) {
                *remaining = 0;
                return false;
            }
            *remaining -= children;
        }
        bool is_while = node_kind_is(scope, "while_statement");
        bool inner_while = cross_arrow && !crossed_arrow && is_while;
        if (inner_while || node_kind_is(scope, "for_statement") || node_kind_is(scope, "for_in_statement")) {
            unsupported_scope |= crosses_catch || !ts_node_is_null(loop);
            loop = scope;
            loop_child = statement;
        } else if (node_kind_is(scope, "catch_clause")) {
            if (crossed_arrow || crosses_catch || !ts_node_is_null(loop) ||
                !ts_node_eq(ts_node_child_by_field_name(scope, "body", TS_LSP_FIELD_LEN("body")), statement))
                return false;
            crosses_catch = true;
        }
        unsupported_scope |= (is_while && !inner_while) || node_kind_is(scope, "do_statement");
        if (nested && unsupported_scope)
            return false;
        if (ts_node_is_null(binding_scope) && ts_const_scope_may_shadow(&ctx, scope, name, shadow_budget)) {
            if (cross_arrow || crosses_catch || !ts_node_is_null(loop) || !cbm_ts_js_const_if_block(scope))
                return false;
            binding_scope = scope;
            binding_statement = statement;
        }
        statement = scope;
    }
    if (ts_node_is_null(scope) || (cross_arrow && (!crossed_arrow || unsupported_scope)) ||
        (nested && !ts_node_is_null(loop) && !ts_const_arrow_loop_body(loop, loop_child, remaining)))
        return false;
    TSNode owner = ts_node_parent(scope);
    TSNode anchor = root;
    if (!ts_node_eq(owner, root)) {
        TSNode owner_decl = owner;
        if (node_kind_is(owner, "arrow_function")) {
            owner_decl = ts_node_parent(owner);
            if (!node_kind_is(owner_decl, "variable_declarator") ||
                !ts_node_eq(ts_node_child_by_field_name(owner_decl, "value", TS_LSP_FIELD_LEN("value")), owner))
                return false;
        } else if (!node_kind_is(owner, "function_declaration")) {
            return false;
        }
        anchor = ts_node_child_by_field_name(owner_decl, "name", TS_LSP_FIELD_LEN("name"));
        if (!node_kind_is(anchor, "identifier") ||
            !ts_node_eq(ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body")), scope))
            return false;
    }
    if (onclick_self_only) {
        // The handler is created during execution of this arrow, after its const is initialized.
        if (!callback || !node_kind_is(owner, "arrow_function") || !ts_source_is(&ctx, anchor, name))
            return false;
        TSNode declaration = ts_node_parent(ts_node_parent(owner));
        if (!node_kind_is(declaration, "lexical_declaration") ||
            !node_kind_is(ts_node_child(declaration, 0), "const") ||
            !node_kind_is(ts_node_parent(declaration), "statement_block") ||
            ts_const_scope_may_shadow(&ctx, scope, name, remaining) ||
            ts_arrow_may_shadow(&ctx, owner, scope, name, remaining))
            return false;
        *caller_name = anchor;
        *target_name = anchor;
        *callback = true;
        return true;
    }
    if (!ts_node_is_null(binding_scope)) {
        scope = binding_scope;
        statement = binding_statement;
    }

    TSNode binding = {0};
    TSTreeCursor cursor = ts_tree_cursor_new(scope);
    bool complete = ts_tree_cursor_goto_first_child(&cursor);
    for (; complete; complete = ts_tree_cursor_goto_next_sibling(&cursor)) {
        if (*remaining == 0)
            break;
        (*remaining)--;
        TSNode decl = ts_tree_cursor_current_node(&cursor);
        if (!ts_const_declaration_may_shadow(&ctx, decl, name, shadow_budget))
            continue;
        if (*remaining == 0)
            break;
        if (!ts_node_is_null(binding) || !node_kind_is(decl, "lexical_declaration") ||
            !node_kind_is(ts_node_child(decl, 0), "const") ||
            ts_node_end_byte(decl) > ts_node_start_byte(statement))
            break;
        uint32_t declarators = ts_node_named_child_count(decl);
        if (declarators > *remaining) {
            *remaining = 0;
            break;
        }
        *remaining -= declarators;
        TSTreeCursor items = ts_tree_cursor_new(decl);
        for (bool has_item = ts_tree_cursor_goto_first_child(&items); has_item;
             has_item = ts_tree_cursor_goto_next_sibling(&items)) {
            TSNode item = ts_tree_cursor_current_node(&items);
            if (!ts_node_is_named(item))
                continue;
            TSNode id = ts_node_child_by_field_name(item, "name", TS_LSP_FIELD_LEN("name"));
            TSNode value = ts_node_child_by_field_name(item, "value", TS_LSP_FIELD_LEN("value"));
            if (!node_kind_is(id, "identifier") || !ts_source_is(&ctx, id, name))
                continue;
            if (!ts_node_is_null(binding) || !node_kind_is(value, "arrow_function")) {
                binding = (TSNode){0};
                break;
            }
            binding = id;
        }
        ts_tree_cursor_delete(&items);
        if (ts_node_is_null(binding))
            break;
    }
    ts_tree_cursor_delete(&cursor);
    if (complete || ts_node_is_null(binding))
        return false;
    *caller_name = ts_node_is_null(inner_name) ? anchor : inner_name;
    *target_name = binding;
    if (callback)
        *callback = ts_node_is_null(inner_name);
    return true;
}

bool cbm_ts_js_function_body_const_arrow(TSNode root, const char *source, const CBMResolvedCall *row,
                                        TSNode *caller_name, TSNode *target_name, unsigned *remaining) {
    return ts_js_const_arrow_at(root, source, row, caller_name, target_name, remaining, NULL, false);
}

bool cbm_ts_js_nested_const_arrow(TSNode root, const char *source, const CBMResolvedCall *row,
                                 TSNode *caller_name, TSNode *target_name, unsigned *remaining,
                                 bool *callback, bool onclick_self_only) {
    return ts_js_const_arrow_at(root, source, row, caller_name, target_name, remaining, callback,
                               onclick_self_only);
}

static bool ts_const_arrow_positional_argument(TSNode node, TSNode decl, TSNode scope) {
    TSNode owner = ts_node_parent(scope);
    TSNode args = ts_node_parent(node), call = ts_node_parent(args), statement = ts_node_parent(call);
    return node_kind_is(owner, "function_declaration") &&
           ts_node_eq(ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body")), scope) &&
           node_kind_is(node, "identifier") && ts_node_end_byte(decl) <= ts_node_start_byte(node) &&
           ts_node_eq(ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments")), args) &&
           ts_const_arrow_plain_call(call, ts_node_child_by_field_name(call, "function",
                                                                       TS_LSP_FIELD_LEN("function"))) &&
           node_kind_is(statement, "expression_statement") && ts_node_eq(ts_node_parent(statement), scope);
}

static bool ts_const_arrow_self_argument(TSNode node, TSNode declarator) {
    TSNode arrow = ts_node_child_by_field_name(declarator, "value", TS_LSP_FIELD_LEN("value"));
    if (!node_kind_is(arrow, "arrow_function") || !node_kind_is(node, "identifier"))
        return false;
    TSNode parameters = ts_node_child_by_field_name(arrow, "parameters", TS_LSP_FIELD_LEN("parameters"));
    TSNode body = ts_node_child_by_field_name(arrow, "body", TS_LSP_FIELD_LEN("body"));
    if (!node_kind_is(parameters, "formal_parameters") || ts_node_named_child_count(parameters) != 0 ||
        !node_kind_is(body, "call_expression"))
        return false;

    TSNode args = ts_node_parent(node);
    if (!node_kind_is(args, "arguments"))
        return false;
    TSNode call = ts_node_parent(args);
    TSNode callee = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    if (!ts_const_arrow_plain_call(call, callee) ||
        !ts_node_eq(ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments")), args))
        return false;
    // A value passed by its own arrow is read after initialization.
    return ts_node_eq(body, call) ||
           ts_node_eq(ts_node_child_by_field_name(body, "arguments", TS_LSP_FIELD_LEN("arguments")),
                      ts_node_parent(call));
}

static bool ts_const_arrow_observer_argument(TSLSPContext *ctx, TSNode node, TSNode decl,
                                             TSNode scope, unsigned *remaining) {
    if (!cbm_ts_js_const_program_block(scope) || !node_kind_is(node, "identifier") ||
        ts_node_start_byte(node) < ts_node_end_byte(decl))
        return false;
    TSNode args = ts_node_parent(node), construction = ts_node_parent(args);
    if (!node_kind_is(args, "arguments") || !node_kind_is(construction, "new_expression") ||
        !ts_node_eq(ts_node_child_by_field_name(construction, "arguments",
                                               TS_LSP_FIELD_LEN("arguments")), args))
        return false;
    uint32_t children = ts_node_named_child_count(args);
    if (ts_shadow_budget_exhausted(remaining, children))
        return false;
    for (uint32_t i = 0; i < children; i++) {
        TSNode argument = ts_node_named_child(args, i);
        if (!ts_node_is_extra(argument) && !ts_node_eq(argument, node))
            return false;
    }
    TSNode ctor = ts_node_child_by_field_name(construction, "constructor", TS_LSP_FIELD_LEN("constructor"));
    if (!node_kind_is(ctor, "identifier") || !ts_source_is(ctx, ctor, "MutationObserver"))
        return false;
    TSNode binding = ts_node_parent(construction), statement = ts_node_parent(binding);
    if (!node_kind_is(binding, "variable_declarator") ||
        !node_kind_is(ts_node_child_by_field_name(binding, "name", TS_LSP_FIELD_LEN("name")), "identifier") ||
        !ts_node_eq(ts_node_child_by_field_name(binding, "value", TS_LSP_FIELD_LEN("value")), construction) ||
        !node_kind_is(statement, "lexical_declaration") || !node_kind_is(ts_node_child(statement, 0), "const") ||
        !ts_node_eq(ts_node_parent(statement), scope))
        return false;

    TSTreeCursor cursor = ts_tree_cursor_new(ts_node_parent(scope));
    bool complete = false;
    while (*remaining > 0) {
        (*remaining)--;
        TSNode item = ts_tree_cursor_current_node(&cursor);
        if ((ts_const_arrow_reference(item) || node_kind_is(item, "property_identifier") ||
             node_kind_is(item, "string_fragment")) && ts_source_is(ctx, item, "MutationObserver")) {
            TSNode parent = ts_node_parent(item);
            if (!node_kind_is(parent, "new_expression") ||
                !ts_node_eq(ts_node_child_by_field_name(parent, "constructor",
                                                       TS_LSP_FIELD_LEN("constructor")), item))
                break;
        }
        if (!ts_const_arrow_next(&cursor)) {
            complete = true;
            break;
        }
    }
    ts_tree_cursor_delete(&cursor);
    return complete;
}

CBMTSJSArrowClosure cbm_ts_js_const_arrow_closure(TSNode name, const char *source, const char *leaf,
                                                unsigned *remaining) {
    TSNode declarator = ts_node_parent(name);
    TSNode decl = ts_node_parent(declarator);
    TSNode scope = ts_node_parent(decl);
    TSLSPContext ctx = {.source = source};
    TSTreeCursor cursor = ts_tree_cursor_new(scope);
    CBMTSJSArrowClosure closure = CBM_TS_JS_ARROW_CLOSED;
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (*remaining == 0) {
            closure = CBM_TS_JS_ARROW_OPEN;
            break;
        }
        (*remaining)--;
        if (ts_const_arrow_reference(node) && !ts_node_eq(node, name) && ts_source_is(&ctx, node, leaf) &&
            !ts_const_arrow_plain_call(ts_node_parent(node), node)) {
            if (ts_const_arrow_positional_argument(node, decl, scope) ||
                ts_const_arrow_self_argument(node, declarator)) {
                closure = CBM_TS_JS_ARROW_DIRECT_ONLY;
            } else if (closure == CBM_TS_JS_ARROW_CLOSED &&
                       ts_const_arrow_observer_argument(&ctx, node, decl, scope, remaining)) {
                closure = CBM_TS_JS_ARROW_OBSERVER_ARGUMENT;
            } else {
                closure = CBM_TS_JS_ARROW_OPEN;
                break;
            }
        }
    } while (ts_const_arrow_next(&cursor));
    ts_tree_cursor_delete(&cursor);
    return closure;
}

bool cbm_ts_js_program_arrow_has_direct_call(TSNode root, TSNode block, TSNode name,
                                             const char *source, const char *leaf,
                                             unsigned *remaining) {
    TSLSPContext ctx = {.source = source};
    TSNode declaration = ts_node_parent(ts_node_parent(name));
    uint32_t children = ts_node_named_child_count(block);
    if (ts_shadow_budget_exhausted(remaining, children))
        return false;

    for (uint32_t i = 0; i < children; i++) {
        TSNode statement = ts_node_named_child(block, i);
        if (ts_node_start_byte(statement) < ts_node_end_byte(declaration) ||
            !node_kind_is(statement, "expression_statement"))
            continue;
        TSNode call = ts_node_named_child(statement, 0);
        if (!node_kind_is(call, "call_expression"))
            continue;
        TSNode callee = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
        if (!ts_const_arrow_plain_call(call, callee) || !ts_source_is(&ctx, callee, leaf))
            continue;
        CBMResolvedCall row = {.callee_qn = leaf, .site_start_byte = ts_node_start_byte(call),
                               .site_end_byte = ts_node_end_byte(call)};
        TSNode owner, target;
        if (!cbm_ts_js_function_body_const_arrow(root, source, &row, &owner, &target, remaining) ||
            !ts_node_eq(owner, root) || !ts_node_eq(target, name))
            return false;
        CBMTSJSArrowClosure closure = cbm_ts_js_const_arrow_closure(name, source, leaf, remaining);
        return (closure == CBM_TS_JS_ARROW_CLOSED || closure == CBM_TS_JS_ARROW_OBSERVER_ARGUMENT) &&
               cbm_ts_js_const_arrow_source_safe(root, source);
    }
    return false;
}

static TSNode ts_const_callable_declaration(TSLSPContext *ctx, TSNode body, const char *name,
                                            const CBMDefinition *def) {
    if (def->name_start_byte < ts_node_start_byte(body) ||
        def->name_end_byte > ts_node_end_byte(body))
        return (TSNode){0};
    TSNode id = ts_node_named_descendant_for_byte_range(body, def->name_start_byte, def->name_end_byte);
    if (!node_kind_is(id, "identifier") || !ts_source_is(ctx, id, name) ||
        ts_node_start_byte(id) != def->name_start_byte || ts_node_end_byte(id) != def->name_end_byte)
        return (TSNode){0};
    TSNode declarator = ts_node_parent(id), declaration = ts_node_parent(declarator);
    if (!node_kind_is(declarator, "variable_declarator") ||
        !ts_node_eq(ts_node_child_by_field_name(declarator, "name", TS_LSP_FIELD_LEN("name")), id) ||
        !node_kind_is(declaration, "lexical_declaration") ||
        !node_kind_is(ts_node_child(declaration, 0), "const") ||
        !ts_node_eq(ts_node_parent(declaration), body))
        return (TSNode){0};
    TSNode value = ts_node_child_by_field_name(declarator, "value", TS_LSP_FIELD_LEN("value"));
    return node_kind_is(value, "arrow_function") || node_kind_is(value, "function_expression")
               ? declaration : (TSNode){0};
}

static TSProgramCallableVisibility ts_program_callable_visibility(TSLSPContext *ctx, TSNode site,
                                                                 const char *name, const char *qn) {
    if (!ctx->js_mode || ctx->jsx_mode || !ctx->file_defs || !node_kind_is(ctx->file_root, "program"))
        return TS_PROGRAM_CALLABLE_UNCHANGED;

    bool block_declaration = false, module_declaration = false;
    uint32_t site_start = ts_node_start_byte(site), site_end = ts_node_end_byte(site);
    for (int i = 0; i < ctx->file_defs->count; i++) {
        const CBMDefinition *def = &ctx->file_defs->items[i];
        if (!def->qualified_name || strcmp(def->qualified_name, qn) != 0)
            continue;
        if (def->name_source_origin != CBM_SOURCE_ORIGIN_RAW ||
            def->name_start_byte >= def->name_end_byte || def->name_end_byte > ts_node_end_byte(ctx->file_root)) {
            module_declaration = true;
            continue;
        }
        TSNode id = ts_node_named_descendant_for_byte_range(ctx->file_root, def->name_start_byte,
                                                          def->name_end_byte);
        TSNode declarator = ts_node_is_null(id) ? id : ts_node_parent(id);
        TSNode declaration = ts_node_is_null(declarator) ? declarator : ts_node_parent(declarator);
        TSNode block = ts_node_is_null(declaration) ? declaration : ts_node_parent(declaration);
        if (cbm_ts_js_const_program_block(block) &&
            !ts_node_is_null(ts_const_callable_declaration(ctx, block, name, def)) &&
            node_kind_is(ts_node_child_by_field_name(declarator, "value", TS_LSP_FIELD_LEN("value")),
                         "arrow_function")) {
            if (ts_node_start_byte(block) <= site_start && site_end <= ts_node_end_byte(block))
                return TS_PROGRAM_CALLABLE_SHADOWED;
            block_declaration = true;
            continue;
        }
        TSNode binding = node_kind_is(declarator, "variable_declarator") ? declaration : declarator;
        TSNode parent = ts_node_is_null(binding) ? binding : ts_node_parent(binding);
        if (node_kind_is(parent, "export_statement"))
            parent = ts_node_parent(parent);
        module_declaration |= ts_node_eq(parent, ctx->file_root);
    }
    return block_declaration && !module_declaration ? TS_PROGRAM_CALLABLE_HIDDEN : TS_PROGRAM_CALLABLE_UNCHANGED;
}

static bool ts_case_block_may_shadow(TSLSPContext *ctx, TSNode body, const char *name,
                                    unsigned *budget) {
    uint32_t clauses = ts_node_named_child_count(body);
    if (ts_shadow_budget_exhausted(budget, clauses))
        return true;
    // All clauses share one lexical scope, including the case expressions.
    for (uint32_t i = 0; i < clauses; i++) {
        TSNode clause = ts_node_named_child(body, i);
        uint32_t children = ts_node_named_child_count(clause);
        if (ts_shadow_budget_exhausted(budget, children))
            return true;
        TSNode value = ts_node_child_by_field_name(clause, "value", TS_LSP_FIELD_LEN("value"));
        for (uint32_t j = 0; j < children; j++) {
            TSNode child = ts_node_named_child(clause, j);
            if (!ts_node_eq(child, value) &&
                (node_kind_is(child, "labeled_statement") ||
                 ts_const_declaration_may_shadow(ctx, child, name, budget)))
                return true;
        }
    }
    return false;
}

/* Prove initialization in the same block or before an enclosing synchronous statement. */
static const char *ts_direct_local_const_callable(TSLSPContext *ctx, TSNode call, const char *name,
                                                  bool declaration_first, bool *nested) {
    if (!ctx->js_mode || !ctx->module_qn || !ctx->file_defs)
        return NULL;
    TSNode statement = call, body = ts_node_parent(statement);
    bool crosses_class = false;
    while (!ts_node_is_null(body) && !node_kind_is(body, "statement_block")) {
        crosses_class |= node_kind_is(body, "class");
        if (ts_is_function_boundary(body) || node_kind_is(body, "with_statement") ||
            (!declaration_first && crosses_class))
            return NULL;
        statement = body;
        body = ts_node_parent(statement);
    }
    if (ts_node_is_null(body))
        return NULL;
    const bool direct_statement = node_kind_is(statement, "return_statement") ||
        node_kind_is(statement, "expression_statement") || node_kind_is(statement, "lexical_declaration");
    TSNode owner = ts_node_parent(body);
    bool function_body = ts_is_function_boundary(owner) &&
        ts_node_eq(ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body")), body);
    if (!function_body && crosses_class)
        return NULL;
    const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name);
    if (!qn || !cbm_registry_lookup_func(ctx->registry, qn))
        return NULL;
    const CBMDefinition *def = ts_unique_raw_callable_def(ctx, qn);
    if (!def || def->name_start_byte >= def->name_end_byte)
        return NULL;
    if (!declaration_first && def->name_start_byte < ts_node_end_byte(call))
        return NULL;
    bool nested_call = !direct_statement || def->name_start_byte < ts_node_start_byte(body) ||
        (!declaration_first && !function_body);
    if (nested_call) {
        if (ctx->isolated_page_context ||
            (declaration_first && def->name_end_byte > ts_node_start_byte(call)))
            return NULL;
        unsigned switch_budget = 8192;
        bool crosses_switch = false;
        TSNode scope = ts_node_parent(call);
        for (; !ts_node_is_null(scope); scope = ts_node_parent(scope)) {
            if (ts_is_function_boundary(scope) || node_kind_is(scope, "class") ||
                node_kind_is(scope, "class_declaration") || node_kind_is(scope, "with_statement") ||
                ts_node_has_error(scope))
                return NULL;
            if (node_kind_is(scope, "statement_block") &&
                def->name_start_byte >= ts_node_start_byte(scope) &&
                def->name_end_byte <= ts_node_end_byte(scope)) {
                body = scope;
                break;
            }
            crosses_switch |= node_kind_is(scope, "switch_statement");
            if ((declaration_first && node_kind_is(scope, "switch_body") &&
                 ts_case_block_may_shadow(ctx, scope, name, &switch_budget)) ||
                ts_const_scope_may_shadow(ctx, scope, name, NULL))
                return NULL;
            statement = scope;
        }
        if (ts_node_is_null(scope))
            return NULL;
        if (!declaration_first &&
            (!crosses_switch || !ts_is_function_boundary(ts_node_parent(body))))
            return NULL;
    } else if (declaration_first && !cbm_scope_lookup_local(ctx->current_scope, name)) {
        return NULL;
    }
    if (declaration_first ? def->name_end_byte > ts_node_start_byte(statement)
                         : def->name_start_byte < ts_node_end_byte(statement))
        return NULL;
    TSNode declaration = ts_const_callable_declaration(ctx, body, name, def);
    if (ts_node_is_null(declaration) ||
        (declaration_first ? ts_node_end_byte(declaration) > ts_node_start_byte(statement)
                           : ts_node_start_byte(declaration) < ts_node_end_byte(statement)))
        return NULL;
    if (nested)
        *nested = nested_call;
    return def->qualified_name;
}

struct TsHoistBodyMemo {
    TSNode body;
    unsigned max_nodes;
    bool may_hoist;
};

enum { TS_HOIST_BODY_MEMO_SLOTS = 64 };
#define TS_NODE_ALIGNMENT_BITS 3U

static struct TsHoistBodyMemo *ts_hoist_body_memo(TSLSPContext *ctx, TSNode body,
                                                  const unsigned *budget) {
    if (budget || !ctx->hoist_body_memo) {
        return NULL;
    }
    size_t slot = ((uintptr_t)body.id >> TS_NODE_ALIGNMENT_BITS) % TS_HOIST_BODY_MEMO_SLOTS;
    return &ctx->hoist_body_memo[slot];
}

static bool ts_arrow_body_may_hoist(TSLSPContext *ctx, TSNode body, const char *name,
                                   unsigned *budget, unsigned max_nodes) {
    if (!node_kind_is(body, "statement_block"))
        return false;
    struct TsHoistBodyMemo *memo = ts_hoist_body_memo(ctx, body, budget);
    if (memo && memo->max_nodes == max_nodes && ts_node_eq(memo->body, body)) {
        return memo->may_hoist;
    }

    TSTreeCursor cursor = ts_tree_cursor_new(body);
    bool has_binding = false;
    bool complete = false;
    unsigned remaining = max_nodes;
    for (; remaining > 0; remaining--) {
        if (ts_shadow_budget_exhausted(budget, 1))
            break;
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const bool function = ts_is_function_boundary(node);
        bool shadows = false;
        if (node_kind_is(node, "variable_declaration") ||
            node_kind_is(node, "function_declaration") ||
            node_kind_is(node, "generator_function_declaration")) {
            has_binding = true;
            shadows = ts_const_declaration_may_shadow(ctx, node, name, budget);
        } else if (node_kind_is(node, "for_in_statement") &&
                   node_kind_is(ts_node_child_by_field_name(node, "kind", TS_LSP_FIELD_LEN("kind")),
                                "var")) {
            has_binding = true;
            TSNode left = ts_node_child_by_field_name(node, "left", TS_LSP_FIELD_LEN("left"));
            shadows = ts_const_pattern_may_shadow(ctx, left, name, budget);
        }
        if (shadows)
            break;
        if ((!function && ts_tree_cursor_goto_first_child(&cursor)) ||
            ts_const_arrow_next_sibling(&cursor)) {
            continue;
        }
        complete = true;
        break;
    }
    ts_tree_cursor_delete(&cursor);
    // No binding can shadow, or all names reach the same conservative outcome at the cutoff.
    if (memo && ((complete && !has_binding) || !remaining)) {
        *memo = (struct TsHoistBodyMemo){body, max_nodes, !complete};
    }
    return !complete;
}

static bool ts_callable_parameters_may_shadow(TSLSPContext *ctx, TSNode callable, const char *name,
                                              unsigned *budget) {
    TSNode param = ts_node_child_by_field_name(callable, "parameter", TS_LSP_FIELD_LEN("parameter"));
    TSNode params = ts_node_child_by_field_name(callable, "parameters", TS_LSP_FIELD_LEN("parameters"));
    return ts_const_pattern_may_shadow(ctx, param, name, budget) ||
           ts_const_pattern_may_shadow(ctx, params, name, budget);
}

static bool ts_arrow_may_shadow(TSLSPContext *ctx, TSNode arrow, TSNode body, const char *name,
                                 unsigned *budget) {
    return ts_callable_parameters_may_shadow(ctx, arrow, name, budget) ||
           ts_arrow_body_may_hoist(ctx, body, name, budget, 4096);
}

struct TsLexicalLoop {
    const struct TsLexicalLoop *outer;
    TSNode node;
    TSNode pattern;
};

static bool ts_lexical_loop_binds_callee(TSLSPContext *ctx, TSNode call, const char *name) {
    if (ctx->isolated_page_context)
        return false;
    for (const struct TsLexicalLoop *loop = ctx->lexical_loop; loop; loop = loop->outer) {
        if (!ts_pattern_may_shadow(ctx, loop->pattern, name, 0, true, true))
            continue;

        unsigned budget = 8192;
        for (TSNode scope = ts_node_parent(call); !ts_node_eq(scope, loop->node);
             scope = ts_node_parent(scope)) {
            // shortcut: skip large scopes until their shadow checks can be shared across calls.
            if (ts_node_is_null(scope) || ts_shadow_budget_exhausted(&budget, 1) ||
                node_kind_is(scope, "with_statement") || node_kind_is(scope, "switch_body") ||
                node_kind_is(scope, "class") || node_kind_is(scope, "class_declaration") ||
                (node_kind_is(scope, "statement_block") && ts_node_named_child_count(scope) > 128) ||
                ts_const_scope_may_shadow(ctx, scope, name, &budget))
                return false;
            if (ts_is_function_boundary(scope)) {
                TSNode id = ts_node_child_by_field_name(scope, "name", TS_LSP_FIELD_LEN("name"));
                TSNode body = ts_node_child_by_field_name(scope, "body", TS_LSP_FIELD_LEN("body"));
                if (ts_const_pattern_may_shadow(ctx, id, name, &budget) ||
                    ts_arrow_may_shadow(ctx, scope, body, name, &budget))
                    return false;
            }
        }
        return true;
    }
    return false;
}

/* The completed const declaration must precede the statement that creates the outermost arrow. */
static const char *ts_arrow_const_callable(TSLSPContext *ctx, TSNode call, const char *name) {
    if (!ctx->js_mode || !ctx->module_qn || !ctx->file_defs || ctx->isolated_page_context ||
        !ctx->written_functions || ctx->js_closure_may_eval || ts_node_has_error(ctx->file_root))
        return NULL;
    unsigned remaining = 128;
    TSNode arrow_body = call, arrow = ts_node_parent(arrow_body);
    while (!ts_node_is_null(arrow) && !ts_is_function_boundary(arrow) && remaining > 0) {
        arrow_body = arrow;
        arrow = ts_node_parent(arrow_body);
        remaining--;
    }
    if (!node_kind_is(arrow, "arrow_function") ||
        !ts_node_eq(ts_node_child_by_field_name(arrow, "body", TS_LSP_FIELD_LEN("body")), arrow_body) ||
        !ts_node_is_null(ts_node_child_by_field_name(call, "optional_chain",
                                                     TS_LSP_FIELD_LEN("optional_chain"))))
        return NULL;
    const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name);
    if (!qn || !cbm_registry_lookup_func(ctx->registry, qn))
        return NULL;
    const CBMDefinition *def = ts_unique_raw_callable_def(ctx, qn);
    if (!def || def->name_start_byte >= def->name_end_byte ||
        def->name_end_byte > ts_node_start_byte(arrow))
        return NULL;

    bool nested = false;
    TSNode inner = arrow, block = ts_node_parent(inner);
    for (; !ts_node_is_null(block) && remaining > 0;
         inner = block, block = ts_node_parent(block), remaining--) {
        if (node_kind_is(block, "program"))
            return NULL;
        if (node_kind_is(block, "statement_block") && def->name_start_byte >= ts_node_start_byte(block))
            break;
        if (ts_is_function_boundary(block)) {
            if (!node_kind_is(block, "arrow_function") ||
                !ts_node_eq(ts_node_child_by_field_name(block, "body", TS_LSP_FIELD_LEN("body")), inner))
                return NULL;
            nested = true;
        }
    }
    if (!remaining || ts_node_is_null(block))
        return NULL;
    TSNode declaration = ts_const_callable_declaration(ctx, block, name, def);
    if (ts_node_is_null(declaration) || ts_node_end_byte(declaration) > ts_node_start_byte(inner))
        return NULL;

    if (nested && (!ctx->enclosing_func_qn || strcmp(ctx->enclosing_func_qn, ctx->module_qn) == 0))
        return NULL;
    TSNode child = call;
    for (TSNode scope = ts_node_parent(child); !ts_node_eq(scope, block);
         child = scope, scope = ts_node_parent(scope)) {
        if (node_kind_is(scope, "class") || node_kind_is(scope, "class_declaration") ||
            node_kind_is(scope, "with_statement") || node_kind_is(scope, "switch_body") ||
            node_kind_is(scope, "switch_statement") ||
            (node_kind_is(scope, "statement_block") && ts_node_named_child_count(scope) > 128) ||
            ts_const_scope_may_shadow(ctx, scope, name, NULL) ||
            (node_kind_is(scope, "arrow_function") && ts_arrow_may_shadow(ctx, scope, child, name, NULL)))
            return NULL;
    }
    return def->qualified_name;
}

static bool ts_ordinary_hoisted_function(TSNode node, TSNode block) {
    return node_kind_is(node, "function_declaration") && ts_node_eq(ts_node_parent(node), block) &&
           node_kind_is(ts_node_child(node, 0), "function");
}

enum {
    TS_HOISTED_MAX_OWNERS = 64,
    TS_HOISTED_MAX_NODES = 65536,
    TS_HOISTED_MAX_REFERENCES = 512,
    TS_HOISTED_MAX_SPAN_OWNERS = 256,
    TS_HOISTED_MAX_SPAN_BYTES = 1024 * 1024,
    TS_HOISTED_MAX_FILE_SPAN_BYTES = 128 * 1024 * 1024,
    TS_HOISTED_MAX_TIMER_SPAN_BYTES = 8 * 1024 * 1024,
    TS_HOISTED_MAX_PUBLICATION_SPAN_BYTES = 32 * 1024 * 1024,
    TS_HOISTED_MAX_INLINE_MAP_SPAN_BYTES = 8 * 1024 * 1024,
    TS_HOISTED_MAX_SPAN_LOOKUPS = 4096,
    TS_HOISTED_MAX_RECEIVER_NODES = 32768,
};

static TSNode ts_split_hoisted_declaration(TSLSPContext *ctx, const CBMDefinition *def) {
    if (!def || !def->js_object_collision || def->name_source_origin != CBM_SOURCE_ORIGIN_RAW ||
        def->name_start_byte >= def->name_end_byte)
        return (TSNode){0};
    TSNode id = ts_node_named_descendant_for_byte_range(ctx->file_root, def->name_start_byte,
                                                         def->name_end_byte);
    if (!node_kind_is(id, "identifier") || ts_node_start_byte(id) != def->name_start_byte ||
        ts_node_end_byte(id) != def->name_end_byte || !ts_source_is(ctx, id, def->name))
        return (TSNode){0};
    TSNode declaration = ts_node_parent(id), block = ts_node_parent(declaration);
    return node_kind_is(block, "statement_block") && ts_ordinary_hoisted_function(declaration, block) &&
           ts_node_eq(id, ts_node_child_by_field_name(declaration, "name", TS_LSP_FIELD_LEN("name")))
               ? declaration : (TSNode){0};
}

static bool ts_split_hoisted_plain_calls(TSLSPContext *ctx, TSNode block, TSNode declaration,
                                         const char *name) {
    TSNode id = ts_node_child_by_field_name(declaration, "name", TS_LSP_FIELD_LEN("name"));
    TSTreeCursor cursor = ts_tree_cursor_new(block);
    bool complete = false;
    for (unsigned remaining = TS_HOISTED_MAX_NODES; remaining > 0; remaining--) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (node_kind_is(node, "with_statement"))
            break;
        if (ts_const_arrow_reference(node)) {
            uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
            if (memchr(ctx->source + start, '\\', end - start) ||
                (ts_source_is(ctx, node, name) && !ts_node_eq(node, id) &&
                 !ts_const_arrow_plain_call(ts_node_parent(node), node)))
                break;
        }
        if (ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                complete = true;
                goto done;
            }
        }
    }
done:
    ts_tree_cursor_delete(&cursor);
    return complete;
}

static void ts_bind_split_hoisted(TSLSPContext *ctx, TSNode function, TSNode block) {
    if (!ctx->js_mode || !ctx->current_scope || ctx->js_object_owners.count == 0)
        return;
    for (int i = 0; i < ctx->js_object_owners.count; i++) {
        const CBMDefinition *def = ctx->js_object_owners.items[i];
        if (def->name_start_byte < ts_node_start_byte(block) || def->name_end_byte > ts_node_end_byte(block))
            continue;
        TSNode declaration = ts_split_hoisted_declaration(ctx, def);
        if (ts_node_is_null(declaration) || !ts_node_eq(ts_node_parent(declaration), block) ||
            cbm_scope_lookup_local(ctx->current_scope, def->name))
            continue;
        const char *target = NULL;
        if (ctx->written_functions && !ctx->js_closure_may_eval && !ts_node_has_error(ctx->file_root) &&
            !cbm_scope_contains(ctx->written_functions->parent, def->name) &&
            !ts_callable_parameters_may_shadow(ctx, function, def->name, NULL) &&
            ts_split_hoisted_plain_calls(ctx, block, declaration, def->name))
            target = def->qualified_name;
        /* Keep unproved uses from falling back to the homonymous module QN. */
        cbm_scope_bind_callable(ctx->current_scope, def->name, cbm_type_unknown(), target);
    }
}

struct TsHoistedOwnerFacts {
    struct TsHoistedOwnerFacts *next;
    TSNode owner;
    TSNode *dependencies;
    size_t dependency_count;
    uint32_t first_reference_statement;
    unsigned nodes, references;
    bool complete, spans, constructor_entry;
};

static bool ts_hoisted_needs_spans(TSNode block, TSNode owner) {
    // The traversal visits the owner's root but skips all of its descendants.
    return ts_node_descendant_count(block) - ts_node_descendant_count(owner) >= TS_HOISTED_MAX_NODES;
}

static bool ts_hoisted_note_reference(TSNode block, TSNode node, struct TsHoistedOwnerFacts *facts) {
    if (++facts->references > TS_HOISTED_MAX_REFERENCES)
        return false;
    TSNode statement = node, boundary = {0};
    for (TSNode parent = ts_node_parent(statement); !ts_node_eq(parent, block);
         statement = parent, parent = ts_node_parent(statement)) {
        if (ts_is_function_boundary(parent) || node_kind_is(parent, "class") ||
            node_kind_is(parent, "class_declaration"))
            boundary = parent;
    }
    uint32_t start = ts_node_start_byte(statement);
    if (start < facts->first_reference_statement)
        facts->first_reference_statement = start;
    // An async predecessor can enter the owner before its first await.
    if (ts_ordinary_hoisted_function(boundary, block) ||
        (node_kind_is(boundary, "function_declaration") && ts_node_eq(ts_node_parent(boundary), block) &&
         node_kind_is(ts_node_child(boundary, 0), "async") &&
         node_kind_is(ts_node_child(boundary, 1), "function"))) {
        size_t seen = 0;
        while (seen < facts->dependency_count && !ts_node_eq(facts->dependencies[seen], boundary))
            seen++;
        if (seen == facts->dependency_count) {
            if (seen == TS_HOISTED_MAX_OWNERS)
                return false;
            facts->dependencies[facts->dependency_count++] = boundary;
        }
        return true;
    }
    return ts_node_is_null(boundary) || node_kind_is(boundary, "arrow_function") ||
           node_kind_is(boundary, "function_expression");
}

static TSNode ts_hoisted_node_at(TSTreeCursor *cursor, uint32_t at) {
    TSNode node = ts_tree_cursor_current_node(cursor);
    // Hits arrive in byte order. Keep the cursor past subtrees already searched.
    while (ts_node_end_byte(node) <= at) {
        if (!ts_tree_cursor_goto_next_sibling(cursor) && !ts_tree_cursor_goto_parent(cursor))
            return (TSNode){0};
        node = ts_tree_cursor_current_node(cursor);
    }
    while (ts_node_start_byte(node) <= at) {
        if (ts_tree_cursor_goto_first_child_for_byte(cursor, at) < 0)
            return node;
        node = ts_tree_cursor_current_node(cursor);
    }
    return (TSNode){0};
}

static bool ts_hoisted_constructor_argument(TSLSPContext *ctx, TSNode block, TSNode node) {
    TSNode arguments = ts_node_parent(node);
    TSNode construction = ts_node_parent(arguments);
    if (!node_kind_is(construction, "new_expression") || !node_kind_is(arguments, "arguments") ||
        ts_node_named_child_count(arguments) != 1 ||
        !ts_node_eq(ts_node_named_child(arguments, 0), node))
        return false;
    TSNode constructor =
        ts_node_child_by_field_name(construction, "constructor", TS_LSP_FIELD_LEN("constructor"));
    if (!node_kind_is(constructor, "identifier") ||
        !ts_source_is(ctx, constructor, "MutationObserver"))
        return false;
    TSNode member = ts_node_parent(construction), call = ts_node_parent(member),
           statement = ts_node_parent(call);
    return node_kind_is(member, "member_expression") &&
           ts_node_eq(ts_node_child_by_field_name(member, "object", TS_LSP_FIELD_LEN("object")),
                      construction) &&
           ts_source_is(
               ctx, ts_node_child_by_field_name(member, "property", TS_LSP_FIELD_LEN("property")),
               "observe") &&
           ts_node_is_null(ts_node_child_by_field_name(member, "optional_chain",
                                                       TS_LSP_FIELD_LEN("optional_chain"))) &&
           node_kind_is(call, "call_expression") &&
           ts_node_eq(ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function")),
                      member) &&
           ts_node_is_null(ts_node_child_by_field_name(call, "optional_chain",
                                                       TS_LSP_FIELD_LEN("optional_chain"))) &&
           node_kind_is(statement, "expression_statement") &&
           ts_node_eq(ts_node_parent(statement), block);
}

static bool ts_hoisted_shadowed_in_sibling(TSLSPContext *ctx, TSNode block, TSNode node,
                                           const char *name, unsigned *lookups) {
    TSNode branch = node, owner = ts_node_parent(branch);
    while (!ts_node_eq(ts_node_parent(owner), block)) {
        if (++*lookups > TS_HOISTED_MAX_SPAN_LOOKUPS)
            return false;
        branch = owner;
        owner = ts_node_parent(owner);
    }
    if (!node_kind_is(owner, "function_declaration"))
        return false;
    TSNode body = ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body"));
    TSNode parameters =
        ts_node_child_by_field_name(owner, "parameters", TS_LSP_FIELD_LEN("parameters"));
    if (!ts_node_eq(branch, body) && !ts_node_eq(branch, parameters))
        return false;
    unsigned parameter_matches = 0;
    bool simple_parameters = true;
    for (uint32_t i = 0; i < ts_node_named_child_count(parameters); i++) {
        if (++*lookups > TS_HOISTED_MAX_SPAN_LOOKUPS)
            return false;
        TSNode parameter = ts_node_named_child(parameters, i);
        if (!node_kind_is(parameter, "identifier"))
            simple_parameters = false;
        else if (ts_source_is(ctx, parameter, name))
            parameter_matches++;
    }
    if (simple_parameters && parameter_matches == 1)
        return true;
    if (!ts_node_eq(branch, body))
        return false;
    for (uint32_t i = 0; i < ts_node_named_child_count(body); i++) {
        if (++*lookups > TS_HOISTED_MAX_SPAN_LOOKUPS)
            return false;
        TSNode statement = ts_node_named_child(body, i);
        if (!node_kind_is(statement, "lexical_declaration") ||
            !node_kind_is(ts_node_child(statement, 0), "const") ||
            ts_node_named_child_count(statement) != 1)
            continue;
        TSNode declaration = ts_node_named_child(statement, 0);
        TSNode id = ts_node_child_by_field_name(declaration, "name", TS_LSP_FIELD_LEN("name"));
        if (node_kind_is(id, "identifier") && ts_source_is(ctx, id, name))
            return true;
    }
    return false;
}

static bool ts_hoisted_map_argument(TSLSPContext *ctx, TSNode node, bool direct_owner_call) {
    TSNode args = ts_node_parent(node), call = ts_node_parent(args);
    if (!node_kind_is(args, "arguments") || ts_node_named_child_count(args) != 1 ||
        !ts_node_eq(ts_node_named_child(args, 0), node) ||
        !node_kind_is(call, "call_expression") ||
        !ts_node_is_null(ts_node_child_by_field_name(call, "optional_chain",
                                                    TS_LSP_FIELD_LEN("optional_chain"))))
        return false;
    TSNode member = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    if (!node_kind_is(member, "member_expression") ||
        !ts_node_is_null(ts_node_child_by_field_name(member, "optional_chain",
                                                    TS_LSP_FIELD_LEN("optional_chain"))) ||
        !ts_source_is(ctx, ts_node_child_by_field_name(member, "property", TS_LSP_FIELD_LEN("property")),
                      "map"))
        return false;
    TSNode receiver = ts_node_child_by_field_name(member, "object", TS_LSP_FIELD_LEN("object"));
    if (node_kind_is(receiver, "identifier"))
        return true;
    if (!direct_owner_call ||
        (!node_kind_is(receiver, "member_expression") && !node_kind_is(receiver, "call_expression")))
        return false;
    // Keep optional chains nested inside the receiver outside this proof shape.
    TSTreeCursor cursor = ts_tree_cursor_new(receiver);
    bool complete = false;
    unsigned visited = 0;
    for (;;) {
        TSNode part = ts_tree_cursor_current_node(&cursor);
        if (++visited > 256 || node_kind_is(part, "optional_chain") ||
            !ts_node_is_null(ts_node_child_by_field_name(part, "optional_chain",
                                                        TS_LSP_FIELD_LEN("optional_chain"))))
            break;
        if (ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                complete = true;
                goto done;
            }
        }
    }
done:
    ts_tree_cursor_delete(&cursor);
    return complete;
}

static bool ts_hoisted_frame_argument(TSLSPContext *ctx, TSNode node) {
    TSNode arguments = ts_node_parent(node);
    if (!node_kind_is(arguments, "arguments") || ts_node_named_child_count(arguments) != 1 ||
        !ts_node_eq(ts_node_named_child(arguments, 0), node))
        return false;
    TSNode call = ts_node_parent(arguments);
    TSNode callee = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    // Publication may call the owner synchronously, even through a replaced scheduler.
    return ts_const_arrow_plain_call(call, callee) &&
           ts_source_is(ctx, callee, "requestAnimationFrame");
}

static bool ts_hoisted_visibility_argument(TSLSPContext *ctx, TSNode block, TSNode node) {
    TSNode args = ts_node_parent(node), call = ts_node_parent(args), statement = ts_node_parent(call);
    if (!node_kind_is(node, "identifier") || !node_kind_is(args, "arguments") ||
        ts_node_named_child_count(args) != 2 || !ts_node_eq(ts_node_named_child(args, 1), node) ||
        !node_kind_is(call, "call_expression") ||
        !ts_node_is_null(ts_node_child_by_field_name(call, "optional_chain",
                                                     TS_LSP_FIELD_LEN("optional_chain"))) ||
        !node_kind_is(statement, "expression_statement") || !ts_node_eq(ts_node_parent(statement), block))
        return false;
    TSNode event = ts_node_named_child(args, 0);
    TSNode member = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    if ((!ts_source_is(ctx, event, "\"visibilitychange\"") &&
         !ts_source_is(ctx, event, "'visibilitychange'")) ||
        !node_kind_is(member, "member_expression") ||
        !ts_node_is_null(ts_node_child_by_field_name(member, "optional_chain",
                                                     TS_LSP_FIELD_LEN("optional_chain"))))
        return false;
    TSNode receiver = ts_node_child_by_field_name(member, "object", TS_LSP_FIELD_LEN("object"));
    TSNode method = ts_node_child_by_field_name(member, "property", TS_LSP_FIELD_LEN("property"));
    // The registration can enter the callback before returning.
    return node_kind_is(receiver, "identifier") && ts_source_is(ctx, receiver, "document") &&
           ts_source_is(ctx, method, "addEventListener");
}

static TSNode ts_hoisted_steady_owner(TSLSPContext *ctx, TSNode block, TSNode call) {
    if (!node_kind_is(call, "call_expression"))
        return (TSNode){0};
    TSNode callee = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    if (!ts_const_arrow_plain_call(call, callee) || !ts_source_is(ctx, callee, "steady"))
        return (TSNode){0};
    TSNode args = ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments"));
    if (ts_node_named_child_count(args) != 2 ||
        !node_kind_is(ts_node_named_child(args, 0), "identifier") ||
        node_kind_is(ts_node_named_child(args, 1), "spread_element"))
        return (TSNode){0};
    TSNode statement = ts_node_parent(call);
    if (!node_kind_is(statement, "expression_statement"))
        return (TSNode){0};
    TSNode body = ts_node_parent(statement), owner = ts_node_parent(body);
    if (!ts_ordinary_hoisted_function(owner, block) ||
        !ts_node_eq(ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body")), body))
        return (TSNode){0};
    return owner;
}

static bool ts_hoisted_steady_argument(TSLSPContext *ctx, TSNode block, TSNode node,
                                       uint32_t publication_after) {
    TSNode args = ts_node_parent(node);
    if (!node_kind_is(args, "arguments") || !ts_node_eq(ts_node_named_child(args, 0), node))
        return false;
    TSNode owner = ts_hoisted_steady_owner(ctx, block, ts_node_parent(args));
    return !ts_node_is_null(owner) && ts_node_start_byte(owner) == publication_after;
}

static TSNode ts_hoisted_const_id(TSNode statement) {
    if (node_kind_is(statement, "lexical_declaration") &&
        node_kind_is(ts_node_child(statement, 0), "const") &&
        ts_node_named_child_count(statement) == 1)
        return ts_node_child_by_field_name(ts_node_named_child(statement, 0), "name",
                                           TS_LSP_FIELD_LEN("name"));
    return (TSNode){0};
}

static bool ts_hoisted_scoped_const(TSLSPContext *ctx, TSNode block, TSNode node,
                                    const char *name, unsigned *lookups) {
    for (TSNode branch = node, scope = ts_node_parent(branch); !ts_node_eq(scope, block);
         branch = scope, scope = ts_node_parent(branch)) {
        if (++*lookups > TS_HOISTED_MAX_SPAN_LOOKUPS || node_kind_is(scope, "with_statement"))
            return false;
        if (!node_kind_is(scope, "statement_block"))
            continue;
        for (TSNode statement = branch; !ts_node_is_null(statement);
             statement = ts_node_prev_named_sibling(statement)) {
            if (++*lookups > TS_HOISTED_MAX_SPAN_LOOKUPS)
                return false;
            TSNode id = ts_hoisted_const_id(statement);
            if (node_kind_is(id, "identifier") && ts_source_is(ctx, id, name))
                return true;
        }
    }
    return false;
}

static bool ts_hoisted_click_assignment(TSLSPContext *ctx, TSNode rhs, unsigned *lookups,
                                        unsigned limit) {
    TSNode assign = ts_node_parent(rhs), statement = ts_node_parent(assign);
    if (!node_kind_is(assign, "assignment_expression") ||
        !ts_node_eq(ts_node_child_by_field_name(assign, "right", TS_LSP_FIELD_LEN("right")), rhs) ||
        !node_kind_is(statement, "expression_statement") ||
        !node_kind_is(ts_node_parent(statement), "statement_block"))
        return false;
    TSNode left = ts_node_child_by_field_name(assign, "left", TS_LSP_FIELD_LEN("left"));
    if (!node_kind_is(left, "member_expression") ||
        !ts_node_is_null(ts_node_child_by_field_name(left, "optional_chain",
                                                     TS_LSP_FIELD_LEN("optional_chain"))))
        return false;
    TSNode receiver = ts_node_child_by_field_name(left, "object", TS_LSP_FIELD_LEN("object"));
    TSNode member = ts_node_child_by_field_name(left, "property", TS_LSP_FIELD_LEN("property"));
    if (!node_kind_is(receiver, "identifier") || !ts_source_is(ctx, member, "onclick"))
        return false;
    uint32_t receiver_start = ts_node_start_byte(receiver);
    uint32_t receiver_length = ts_node_end_byte(receiver) - receiver_start;
    for (statement = ts_node_prev_named_sibling(statement); !ts_node_is_null(statement);
         statement = ts_node_prev_named_sibling(statement)) {
        if (++*lookups > limit)
            return false;
        TSNode id = ts_hoisted_const_id(statement);
        if (!node_kind_is(id, "identifier"))
            continue;
        uint32_t id_start = ts_node_start_byte(id);
        if (ts_node_end_byte(id) - id_start != receiver_length ||
            memcmp(ctx->source + id_start, ctx->source + receiver_start, receiver_length) != 0)
            continue;
        TSNode call = ts_node_child_by_field_name(ts_node_parent(id), "value", TS_LSP_FIELD_LEN("value"));
        if (!node_kind_is(call, "call_expression"))
            return false;
        TSNode callee = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
        if (!ts_const_arrow_plain_call(call, callee) || !ts_source_is(ctx, callee, "el"))
            return false;
        TSNode args = ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments"));
        TSNode tag = ts_node_named_child(args, 0);
        return ts_source_is(ctx, tag, "'button'") || ts_source_is(ctx, tag, "\"button\"");
    }
    return false;
}

static bool ts_hoisted_scan_spans(TSLSPContext *ctx, TSNode block, TSNode skip, const char *name,
                                  struct TsHoistedOwnerFacts *facts, bool direct_owner_call,
                                  bool plain_only, struct TsHoistedScanState *scan) {
    const char *source = ctx->source;
    const char *begin = source + ts_node_start_byte(block), *end = source + ts_node_end_byte(block);
    const char *skip_begin = begin, *skip_end = begin;
    if (!ts_node_is_null(skip)) {
        skip_begin = source + ts_node_start_byte(skip);
        skip_end = source + ts_node_end_byte(skip);
    }
    size_t bytes = (size_t)(end - begin), length = strlen(name);
    struct TsHoistedPublicationState *publication = NULL;
    if (scan == &ctx->hoisted_publication.scan)
        publication = &ctx->hoisted_publication;
    else if (scan == &ctx->hoisted_inline_publication.scan)
        publication = &ctx->hoisted_inline_publication;
    bool find_steady = publication && plain_only && strcmp(name, "steady") == 0;
    size_t limit = publication ? TS_HOISTED_MAX_PUBLICATION_SPAN_BYTES
                                : scan == &ctx->hoisted_timer_scan ? TS_HOISTED_MAX_TIMER_SPAN_BYTES
                                                                 : TS_HOISTED_MAX_FILE_SPAN_BYTES;
    if (scan == &ctx->hoisted_inline_map_scan)
        limit = TS_HOISTED_MAX_INLINE_MAP_SPAN_BYTES;
    // shortcut: bound repeated scope scans, index identifier spans if larger scopes need coverage.
    if (!length || length > bytes || bytes > TS_HOISTED_MAX_SPAN_BYTES ||
        bytes > limit - scan->span_bytes)
        return false;
    scan->span_bytes += bytes;
    TSTreeCursor probe = ts_tree_cursor_new(block);
    bool complete = false;
    unsigned lookups = 0;
    for (const char *p = begin; (p = memchr(p, '\\', (size_t)(end - p))) != NULL; p++) {
        if (p >= skip_begin && p < skip_end) {
            p = skip_end - 1;
            continue;
        }
        if (++lookups > TS_HOISTED_MAX_SPAN_LOOKUPS ||
            ts_const_arrow_reference(ts_hoisted_node_at(&probe, (uint32_t)(p - source))))
            goto done;
    }
    ts_tree_cursor_reset(&probe, block);
    size_t compare_budget = TS_HOISTED_MAX_SPAN_BYTES;
    for (const char *next = begin; (size_t)(end - next) >= length;) {
        const char *hit = memchr(next, name[0], (size_t)(end - next) - length + 1);
        if (!hit)
            break;
        next = hit + 1;
        if (hit >= skip_begin && hit < skip_end) {
            next = skip_end;
            continue;
        }
        if (length > compare_budget)
            goto done;
        compare_budget -= length;
        if (memcmp(hit, name, length) != 0)
            continue;
        if (++lookups > TS_HOISTED_MAX_SPAN_LOOKUPS)
            goto done;
        uint32_t at = (uint32_t)(hit - source);
        TSNode node = ts_hoisted_node_at(&probe, at);
        if (plain_only) {
            if (publication && (!ts_const_arrow_reference(node) || ts_node_start_byte(node) != at ||
                                ts_node_end_byte(node) != at + (uint32_t)length))
                continue;
            if (ts_node_is_null(node) || ts_node_start_byte(node) != at ||
                ts_node_end_byte(node) != at + (uint32_t)length ||
                !ts_const_arrow_plain_call(ts_node_parent(node), node))
                goto done;
            if (find_steady) {
                TSNode owner = ts_hoisted_steady_owner(ctx, block, ts_node_parent(node));
                if (!ts_node_is_null(owner)) {
                    if (publication->after)
                        goto done;
                    publication->after = ts_node_start_byte(owner);
                }
            }
            continue;
        }
        if (!ts_const_arrow_reference(node) || ts_node_start_byte(node) != at ||
            ts_node_end_byte(node) != at + (uint32_t)length)
            continue;
        if (!ts_const_arrow_plain_call(ts_node_parent(node), node) &&
            !(facts && (ts_hoisted_frame_argument(ctx, node) ||
                        ts_hoisted_visibility_argument(ctx, block, node)))) {
            if (!facts) {
                // Reading the immutable target as an argument does not add an owner entry.
                if (ts_hoisted_map_argument(ctx, node, direct_owner_call) ||
                    ts_hoisted_shadowed_in_sibling(ctx, block, node, name, &lookups))
                    continue;
                goto done;
            }
            if (publication && ts_hoisted_scoped_const(ctx, block, node, name, &lookups))
                continue;
            if (publication && (ts_hoisted_steady_argument(ctx, block, node, publication->after) ||
                                (publication->click_safe && node_kind_is(node, "identifier") &&
                                 ts_hoisted_click_assignment(ctx, node, &lookups,
                                                             TS_HOISTED_MAX_SPAN_LOOKUPS)))) {
                if (!ts_hoisted_note_reference(block, node, facts))
                    goto done;
                continue;
            }
            if (facts->constructor_entry) {
                if (!ts_hoisted_shadowed_in_sibling(ctx, block, node, name, &lookups))
                    goto done;
                continue;
            }
            if (!ts_hoisted_constructor_argument(ctx, block, node))
                goto done;
            // The constructor may call its argument synchronously.
            facts->constructor_entry = true;
        }
        if (facts && !ts_hoisted_note_reference(block, node, facts))
            goto done;
    }
    complete = true;
done:
    ts_tree_cursor_delete(&probe);
    if (facts)
        facts->nodes = lookups;
    return complete;
}

static bool ts_hoisted_interval_callback(TSLSPContext *ctx, TSNode arrow, TSNode owner) {
    TSNode params = ts_node_child_by_field_name(arrow, "parameters", TS_LSP_FIELD_LEN("parameters"));
    TSNode body = ts_node_child_by_field_name(arrow, "body", TS_LSP_FIELD_LEN("body"));
    if (!node_kind_is(params, "formal_parameters") || ts_node_named_child_count(params) != 0 ||
        !ts_node_eq(ts_node_child(arrow, 0), params) || !node_kind_is(body, "statement_block"))
        return false;
    TSNode args = ts_node_parent(arrow), call = ts_node_parent(args);
    if (!node_kind_is(args, "arguments") || ts_node_named_child_count(args) != 2 ||
        !ts_node_eq(ts_node_named_child(args, 0), arrow) ||
        !node_kind_is(ts_node_named_child(args, 1), "number"))
        return false;
    TSNode callee = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    TSNode assign = ts_node_parent(call), statement = ts_node_parent(assign);
    if (!ts_const_arrow_plain_call(call, callee) || !ts_source_is(ctx, callee, "setInterval") ||
        !node_kind_is(assign, "augmented_assignment_expression") ||
        !node_kind_is(ts_node_child_by_field_name(assign, "operator", TS_LSP_FIELD_LEN("operator")),
                      "||=") ||
        !node_kind_is(ts_node_child_by_field_name(assign, "left", TS_LSP_FIELD_LEN("left")),
                      "identifier") ||
        !ts_node_eq(ts_node_child_by_field_name(assign, "right", TS_LSP_FIELD_LEN("right")), call) ||
        !node_kind_is(statement, "expression_statement") ||
        !ts_node_eq(ts_node_parent(statement),
                    ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body"))))
        return false;
    for (TSNode scope = ts_node_parent(call); !ts_node_is_null(scope); scope = ts_node_parent(scope)) {
        if (node_kind_is(scope, "with_statement"))
            return false;
    }
    // Accept only bare calls in this file and assume the callback can run during registration.
    if (!ctx->hoisted_timer_checked) {
        ctx->hoisted_timer_checked = true;
        ctx->hoisted_timer_safe = ts_hoisted_scan_spans(ctx, ctx->file_root, (TSNode){0},
                                                       "setInterval", NULL, false, true,
                                                       &ctx->hoisted_timer_scan);
    }
    return ctx->hoisted_timer_safe;
}

static bool ts_hoisted_plain_member(TSLSPContext *ctx, TSNode member, const char *name) {
    return node_kind_is(member, "member_expression") &&
           ts_node_is_null(ts_node_child_by_field_name(member, "optional_chain",
                                                       TS_LSP_FIELD_LEN("optional_chain"))) &&
           ts_source_is(ctx, ts_node_child_by_field_name(member, "property",
                                                        TS_LSP_FIELD_LEN("property")), name);
}

static TSNode ts_hoisted_member_receiver(TSLSPContext *ctx, TSNode call, const char *name) {
    if (!node_kind_is(call, "call_expression") ||
        !ts_node_is_null(ts_node_child_by_field_name(call, "optional_chain",
                                                    TS_LSP_FIELD_LEN("optional_chain"))))
        return (TSNode){0};
    TSNode member = ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"));
    if (!ts_hoisted_plain_member(ctx, member, name))
        return (TSNode){0};
    return ts_node_child_by_field_name(member, "object", TS_LSP_FIELD_LEN("object"));
}

static bool ts_hoisted_inline_map_callback(TSLSPContext *ctx, TSNode arrow, TSNode owner,
                                          TSNode *output_receiver) {
    TSNode params = ts_node_child_by_field_name(arrow, "parameters", TS_LSP_FIELD_LEN("parameters"));
    TSNode body = ts_node_child_by_field_name(arrow, "body", TS_LSP_FIELD_LEN("body"));
    if (!node_kind_is(params, "formal_parameters") || ts_node_named_child_count(params) != 1 ||
        !node_kind_is(ts_node_named_child(params, 0), "identifier") ||
        !ts_node_eq(ts_node_child(arrow, 0), params) || !node_kind_is(body, "statement_block"))
        return false;
    TSNode args = ts_node_parent(arrow);
    if (!node_kind_is(args, "arguments") || ts_node_named_child_count(args) != 1 ||
        !ts_node_eq(ts_node_named_child(args, 0), arrow))
        return false;
    TSNode map = ts_node_parent(args);
    if (!node_kind_is(ts_hoisted_member_receiver(ctx, map, "map"), "identifier"))
        return false;
    TSNode spread = ts_node_parent(map);
    if (!node_kind_is(spread, "spread_element"))
        return false;
    TSNode output = ts_node_parent(spread);
    if (!node_kind_is(output, "arguments") || ts_node_named_child_count(output) != 1 ||
        !ts_node_eq(ts_node_named_child(output, 0), spread))
        return false;
    TSNode call = ts_node_parent(output);
    TSNode receiver = ts_hoisted_member_receiver(ctx, call, "replaceChildren");
    if (!node_kind_is(receiver, "identifier"))
        return false;
    TSNode statement = ts_node_parent(call);
    // The arrow is created within this entry and may run immediately when passed to map.
    if (!node_kind_is(statement, "expression_statement") ||
        !ts_node_eq(ts_node_parent(statement),
                    ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body"))))
        return false;
    if (output_receiver)
        *output_receiver = receiver;
    return true;
}

static TSNode ts_hoisted_unique_initialized_const(TSLSPContext *ctx, TSNode block, const char *name,
                                                unsigned *budget) {
    TSNode declaration = {0};
    for (TSNode statement = ts_node_named_child(block, 0); !ts_node_is_null(statement);
         statement = ts_node_next_named_sibling(statement)) {
        if (ts_shadow_budget_exhausted(budget, 1))
            return (TSNode){0};
        if (!ts_const_declaration_may_shadow(ctx, statement, name, budget))
            continue;
        if (!node_kind_is(statement, "lexical_declaration") ||
            !node_kind_is(ts_node_child(statement, 0), "const"))
            return (TSNode){0};
        for (TSNode declarator = ts_node_named_child(statement, 0); !ts_node_is_null(declarator);
             declarator = ts_node_next_named_sibling(declarator)) {
            TSNode binding = ts_node_child_by_field_name(declarator, "name", TS_LSP_FIELD_LEN("name"));
            if (!ts_const_pattern_may_shadow(ctx, binding, name, budget))
                continue;
            TSNode value = ts_node_child_by_field_name(declarator, "value", TS_LSP_FIELD_LEN("value"));
            if (!ts_node_is_null(declaration) || !node_kind_is(binding, "identifier") ||
                !ts_source_is(ctx, binding, name) || ts_node_is_null(value))
                return (TSNode){0};
            declaration = statement;
        }
    }
    return declaration;
}

static bool ts_hoisted_map_receiver_after_const(TSLSPContext *ctx, TSNode arrow, TSNode owner,
                                               TSNode block, TSNode target, const char *name) {
    TSNode receiver;
    if (!ts_hoisted_inline_map_callback(ctx, arrow, owner, &receiver))
        return false;
    const char *receiver_name = node_text(ctx, receiver);
    if (!receiver_name || strchr(receiver_name, '\\') || strchr(name, '\\') ||
        strcmp(receiver_name, "arguments") == 0 || strcmp(name, "arguments") == 0)
        return false;
    unsigned budget = TS_HOISTED_MAX_RECEIVER_NODES;
    TSNode declaration = ts_hoisted_unique_initialized_const(ctx, block, receiver_name, &budget);
    if (ts_node_is_null(declaration) || ts_node_start_byte(declaration) < ts_node_end_byte(target) ||
        ts_node_end_byte(declaration) > ts_node_start_byte(owner))
        return false;
    TSNode body = ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body"));
    TSNode enclosing = ts_node_parent(block);
    // The receiver is read before the arrow is passed to map, even if map runs it immediately.
    return !ts_const_scope_may_shadow(ctx, body, receiver_name, &budget) &&
           !ts_arrow_may_shadow(ctx, owner, body, receiver_name, &budget) &&
           ts_node_eq(target, ts_hoisted_unique_initialized_const(ctx, block, name, &budget)) &&
           !ts_callable_parameters_may_shadow(ctx, enclosing, receiver_name, &budget) &&
           !ts_callable_parameters_may_shadow(ctx, enclosing, name, &budget) &&
           !ts_arrow_body_may_hoist(ctx, block, receiver_name, &budget, TS_HOISTED_MAX_RECEIVER_NODES) &&
           !ts_arrow_body_may_hoist(ctx, block, name, &budget, TS_HOISTED_MAX_RECEIVER_NODES);
}

static bool ts_hoisted_inline_title_map_callback(TSLSPContext *ctx, TSNode arrow, TSNode owner) {
    TSNode params = ts_node_child_by_field_name(arrow, "parameters", TS_LSP_FIELD_LEN("parameters"));
    TSNode body = ts_node_child_by_field_name(arrow, "body", TS_LSP_FIELD_LEN("body"));
    if (!node_kind_is(params, "formal_parameters") || ts_node_named_child_count(params) != 2 ||
        !node_kind_is(ts_node_named_child(params, 0), "identifier") ||
        !node_kind_is(ts_node_named_child(params, 1), "identifier") ||
        !ts_node_eq(ts_node_child(arrow, 0), params) || !node_kind_is(body, "template_string"))
        return false;
    TSNode args = ts_node_parent(arrow);
    if (!node_kind_is(args, "arguments") || ts_node_named_child_count(args) != 1 ||
        !ts_node_eq(ts_node_named_child(args, 0), arrow))
        return false;
    TSNode map = ts_node_parent(args), receiver = ts_hoisted_member_receiver(ctx, map, "map");
    if (!node_kind_is(receiver, "member_expression") ||
        !ts_node_is_null(ts_node_child_by_field_name(receiver, "optional_chain",
                                                    TS_LSP_FIELD_LEN("optional_chain"))) ||
        !node_kind_is(ts_node_child_by_field_name(receiver, "object", TS_LSP_FIELD_LEN("object")),
                      "identifier"))
        return false;
    TSNode join = ts_node_parent(ts_node_parent(map));
    if (!ts_node_eq(ts_hoisted_member_receiver(ctx, join, "join"), map))
        return false;
    TSNode join_args = ts_node_child_by_field_name(join, "arguments", TS_LSP_FIELD_LEN("arguments"));
    if (!node_kind_is(join_args, "arguments") || ts_node_named_child_count(join_args) != 1)
        return false;
    TSNode separator = ts_node_named_child(join_args, 0);
    if (!ts_source_is(ctx, separator, "'\\n'") && !ts_source_is(ctx, separator, "\"\\n\""))
        return false;
    TSNode sum = ts_node_parent(join), assignment = ts_node_parent(sum);
    if (!node_kind_is(sum, "binary_expression") ||
        !node_kind_is(ts_node_child_by_field_name(sum, "operator", TS_LSP_FIELD_LEN("operator")), "+") ||
        !ts_node_eq(ts_node_child_by_field_name(sum, "right", TS_LSP_FIELD_LEN("right")), join) ||
        !node_kind_is(assignment, "assignment_expression") ||
        !ts_node_eq(ts_node_child_by_field_name(assignment, "right", TS_LSP_FIELD_LEN("right")), sum))
        return false;
    TSNode left = ts_node_child_by_field_name(assignment, "left", TS_LSP_FIELD_LEN("left"));
    if (!ts_hoisted_plain_member(ctx, left, "title") ||
        !node_kind_is(ts_node_child_by_field_name(left, "object", TS_LSP_FIELD_LEN("object")), "identifier"))
        return false;
    TSNode statement = ts_node_parent(assignment), consequence = ts_node_parent(statement);
    TSNode condition = ts_node_parent(consequence);
    // All map evaluation, including a synchronous callback, happens inside this owner.
    return node_kind_is(statement, "expression_statement") && node_kind_is(consequence, "statement_block") &&
           node_kind_is(condition, "if_statement") &&
           ts_node_eq(ts_node_child_by_field_name(condition, "consequence", TS_LSP_FIELD_LEN("consequence")),
                      consequence) &&
           ts_node_eq(ts_node_parent(condition), ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body")));
}

static bool ts_hoisted_inline_click_callback(TSLSPContext *ctx, TSNode arrow, TSNode owner) {
    TSNode statement = ts_node_parent(ts_node_parent(arrow));
    if (!ts_node_eq(ts_node_parent(statement),
                    ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body"))))
        return false;
    TSNode params = ts_node_child_by_field_name(arrow, "parameters", TS_LSP_FIELD_LEN("parameters"));
    TSNode body = ts_node_child_by_field_name(arrow, "body", TS_LSP_FIELD_LEN("body"));
    if (!node_kind_is(params, "formal_parameters") || ts_node_named_child_count(params) != 1 ||
        !node_kind_is(ts_node_named_child(params, 0), "identifier") ||
        !ts_node_eq(ts_node_child(arrow, 0), params) || !node_kind_is(body, "statement_block"))
        return false;
    unsigned lookups = 0;
    // The setter can invoke the arrow before the owner returns the button.
    return ts_hoisted_click_assignment(ctx, arrow, &lookups, TS_HOISTED_MAX_SPAN_LOOKUPS);
}

static bool ts_hoisted_steady_borrow(TSLSPContext *ctx, TSNode wrapper) {
    TSNode params = ts_node_child_by_field_name(wrapper, "parameters", TS_LSP_FIELD_LEN("parameters"));
    TSNode parameter = ts_node_named_child(params, 0);
    const char *name = node_kind_is(parameter, "identifier") ? node_text(ctx, parameter) : NULL;
    if (ts_node_named_child_count(params) != 2 || !name || !strcmp(name, "arguments"))
        return false;
    TSNode body = ts_node_child_by_field_name(wrapper, "body", TS_LSP_FIELD_LEN("body"));
    TSTreeCursor cursor = ts_tree_cursor_new(wrapper);
    unsigned remaining = 256, calls = 0;
    bool complete = false;
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (!remaining-- || node_kind_is(node, "with_statement") ||
            (ts_is_function_boundary(node) && !ts_node_eq(node, wrapper)))
            break;
        if (!ts_const_arrow_reference(node))
            continue;
        if (ts_source_is(ctx, node, "arguments"))
            break;
        if (ts_node_eq(node, parameter) || !ts_source_is(ctx, node, name))
            continue;
        TSNode call = ts_node_parent(node);
        TSNode args = ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments"));
        if (ts_node_start_byte(call) < ts_node_start_byte(body) ||
            !ts_const_arrow_plain_call(call, node) || ts_node_named_child_count(args) || ++calls > 1)
            break;
    } while (!(complete = !ts_const_arrow_next(&cursor)));
    ts_tree_cursor_delete(&cursor);
    return complete && calls == 1;
}

static bool ts_hoisted_publication_ready(TSLSPContext *ctx, TSNode block,
                                         struct TsHoistedPublicationState *publication) {
    if (!ts_node_is_null(publication->block))
        return ts_node_eq(publication->block, block) && publication->wrapper_safe;
    if (ts_node_end_byte(block) - ts_node_start_byte(block) > TS_HOISTED_MAX_SPAN_BYTES)
        return false;
    TSNode id = {0};
    TSTreeCursor cursor = ts_tree_cursor_new(block);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        do {
            TSNode wrapper = ts_tree_cursor_current_node(&cursor);
            if (!ts_ordinary_hoisted_function(wrapper, block))
                continue;
            TSNode name = ts_node_child_by_field_name(wrapper, "name", TS_LSP_FIELD_LEN("name"));
            if (ts_source_is(ctx, name, "steady") && ts_hoisted_steady_borrow(ctx, wrapper)) {
                id = name;
                break;
            }
        } while (ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
    if (ts_node_is_null(id))
        return false;
    publication->block = block;
    struct TsHoistedScanState *scan = &publication->scan;
    // Declaration and publication share a lexical block, with no same-name uses except calls.
    TSNode parent = ts_node_parent(block);
    for (TSNode scope = parent; !ts_node_is_null(scope); scope = ts_node_parent(scope)) {
        if (node_kind_is(scope, "with_statement"))
            return false;
    }
    TSNode parameter = ts_node_child_by_field_name(parent, "parameter", TS_LSP_FIELD_LEN("parameter"));
    TSNode parameters = ts_node_child_by_field_name(parent, "parameters", TS_LSP_FIELD_LEN("parameters"));
    if (ts_const_pattern_may_shadow(ctx, parameter, "steady", NULL) ||
        ts_const_pattern_may_shadow(ctx, parameters, "steady", NULL))
        return false;
    publication->wrapper_safe =
        ts_hoisted_scan_spans(ctx, block, id, "steady", NULL, false, true, scan) &&
        publication->after != 0;
    publication->click_safe = publication->wrapper_safe &&
        ts_hoisted_scan_spans(ctx, ctx->file_root, (TSNode){0}, "el", NULL, false, true, scan);
    return publication->wrapper_safe;
}

static bool ts_hoisted_scan_owner(TSLSPContext *ctx, TSNode block, TSNode owner,
                                  struct TsHoistedOwnerFacts *facts,
                                  struct TsHoistedScanState *scan) {
    TSNode id = ts_node_child_by_field_name(owner, "name", TS_LSP_FIELD_LEN("name"));
    const char *name = node_kind_is(id, "identifier") ? node_text(ctx, id) : NULL;
    if (!name || strchr(name, '\\'))
        return false;
    // Sloppy functions can also expose a redeclared parameter through arguments[i].
    TSNode parent = ts_node_parent(block);
    TSNode parameter =
        ts_node_child_by_field_name(parent, "parameter", TS_LSP_FIELD_LEN("parameter"));
    TSNode parameters =
        ts_node_child_by_field_name(parent, "parameters", TS_LSP_FIELD_LEN("parameters"));
    if (ts_const_pattern_may_shadow(ctx, parameter, name, NULL) ||
        ts_const_pattern_may_shadow(ctx, parameters, name, NULL))
        return false;
    if (facts->spans)
        return ts_hoisted_scan_spans(ctx, block, owner, name, facts, false, false, scan);

    TSTreeCursor cursor = ts_tree_cursor_new(block);
    bool complete = false;
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (++facts->nodes > TS_HOISTED_MAX_NODES)
            break;
        bool identifier =
            node_kind_is(node, "identifier") || node_kind_is(node, "shorthand_property_identifier");
        if (identifier) {
            uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
            if (memchr(ctx->source + start, '\\', end - start))
                break;
        }
        if (identifier && ts_source_is(ctx, node, name) && !ts_hoisted_note_reference(block, node, facts))
            break;
        if (!ts_node_eq(node, owner) && ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                complete = true;
                goto done;
            }
        }
    }
done:
    ts_tree_cursor_delete(&cursor);
    return complete;
}

static const struct TsHoistedOwnerFacts *ts_hoisted_owner_facts(
    TSLSPContext *ctx, TSNode block, TSNode owner, bool spans, struct TsHoistedOwnerFacts *scratch,
    struct TsHoistedScanState *scan) {
    unsigned count = 0, span_count = 0;
    for (const struct TsHoistedOwnerFacts *facts = scan->owner_facts; facts; facts = facts->next) {
        if (facts->spans == spans && ts_node_eq(facts->owner, owner))
            return facts;
        count += !facts->spans;
        span_count += facts->spans;
    }
    scratch->owner = owner;
    scratch->first_reference_statement = UINT32_MAX;
    scratch->spans = spans;
    if (spans ? span_count >= TS_HOISTED_MAX_SPAN_OWNERS : ts_hoisted_needs_spans(block, owner))
        return scratch;
    scratch->complete = ts_hoisted_scan_owner(ctx, block, owner, scratch, scan);
    // Small scans can still prove calls after their cache fills.
    if (!spans && count >= TS_HOISTED_MAX_OWNERS)
        return scratch;
    size_t bytes = scratch->complete ? scratch->dependency_count * sizeof(TSNode) : 0;
    struct TsHoistedOwnerFacts *facts = cbm_arena_alloc(ctx->arena, sizeof(*facts) + bytes);
    if (!facts)
        return scratch;
    *facts = *scratch;
    facts->dependencies = (TSNode *)(facts + 1);
    memcpy(facts->dependencies, scratch->dependencies, bytes);
    facts->next = scan->owner_facts;
    scan->owner_facts = facts;
    return facts;
}

static bool ts_hoisted_entry_after_const(TSLSPContext *ctx, TSNode block, TSNode owner,
                                         TSNode declaration, const CBMDefinition *def,
                                         const char *name, TSNode arrow,
                                         struct TsHoistedScanState *scan) {
    TSNode queue[TS_HOISTED_MAX_OWNERS] = {owner};
    size_t count = 1;
    unsigned nodes_left = TS_HOISTED_MAX_NODES, references_left = TS_HOISTED_MAX_REFERENCES;
    bool spans = ts_hoisted_needs_spans(block, owner);
    bool direct_owner_call = ts_node_is_null(arrow);
    if (spans && !ctx->resolved_calls)
        return false;
    uint32_t init_end = ts_node_end_byte(declaration);
    for (size_t i = 0; i < count; i++) {
        TSNode dependencies[TS_HOISTED_MAX_OWNERS];
        struct TsHoistedOwnerFacts scratch = {.dependencies = dependencies};
        const struct TsHoistedOwnerFacts *facts =
            ts_hoisted_owner_facts(ctx, block, queue[i], spans, &scratch, scan);
        if (!facts->complete || facts->first_reference_statement < init_end || facts->nodes > nodes_left ||
            facts->references > references_left)
            return false;
        if (facts->constructor_entry && !direct_owner_call && scan == &ctx->hoisted_scan) {
            if (ts_hoisted_interval_callback(ctx, arrow, owner))
                scan = &ctx->hoisted_timer_scan;
            else if (ts_hoisted_inline_map_callback(ctx, arrow, owner, NULL))
                scan = &ctx->hoisted_inline_map_scan;
            else
                return false;
        }
        nodes_left -= facts->nodes;
        references_left -= facts->references;
        for (size_t j = 0; j < facts->dependency_count; j++) {
            TSNode dependency = facts->dependencies[j];
            size_t seen = 0;
            while (seen < count && !ts_node_eq(queue[seen], dependency))
                seen++;
            if (seen == count) {
                if (count == TS_HOISTED_MAX_OWNERS)
                    return false;
                queue[count++] = dependency;
            }
        }
    }
    if (spans) {
        TSNode id = ts_node_named_descendant_for_byte_range(declaration, def->name_start_byte,
                                                           def->name_end_byte);
        if (!node_kind_is(id, "identifier"))
            return false;
        TSNode value = ts_node_child_by_field_name(ts_node_parent(id), "value", TS_LSP_FIELD_LEN("value"));
        return node_kind_is(value, "arrow_function") &&
               ts_hoisted_scan_spans(ctx, block, id, name, NULL, direct_owner_call, false, scan);
    }
    return true;
}

static TSNode ts_hoisted_direct_iife_call(TSNode factory) {
    TSNode callee = factory, parent = ts_node_parent(callee);
    while (node_kind_is(parent, "parenthesized_expression")) {
        callee = parent;
        parent = ts_node_parent(callee);
    }
    if (!node_kind_is(parent, "call_expression") ||
        !ts_node_eq(ts_node_child_by_field_name(parent, "function", TS_LSP_FIELD_LEN("function")),
                    callee) ||
        !node_kind_is(ts_node_child_by_field_name(parent, "arguments", TS_LSP_FIELD_LEN("arguments")),
                      "arguments") ||
        !ts_node_is_null(ts_node_child_by_field_name(parent, "optional_chain",
                                                    TS_LSP_FIELD_LEN("optional_chain"))))
        return (TSNode){0};
    return parent;
}

static bool ts_hoisted_prefix_private(TSLSPContext *ctx, TSNode block, TSNode declaration) {
    TSNode factory = ts_node_parent(block), parent = ts_node_parent(factory);
    if (!node_kind_is(factory, "arrow_function") || node_kind_is(ts_node_child(factory, 0), "async") ||
        ts_node_named_child_count(declaration) != 1)
        return false;
    if (!node_kind_is(parent, "arguments") || !node_kind_is(ts_node_parent(parent), "call_expression")) {
        parent = ts_hoisted_direct_iife_call(factory);
        if (ts_node_is_null(parent))
            return false;
    }
    TSNode params = ts_node_child_by_field_name(factory, "parameters", TS_LSP_FIELD_LEN("parameters"));
    uint32_t param_count = ts_node_named_child_count(params);
    if (param_count > 32)
        return false;
    for (uint32_t i = 0; i < param_count; i++) {
        TSNode param = ts_node_named_child(params, i);
        if (!node_kind_is(param, "identifier") && !node_kind_is(param, "comment"))
            return false;
    }
    for (TSNode scope = parent; !ts_node_is_null(scope); scope = ts_node_parent(scope)) {
        if (node_kind_is(scope, "with_statement"))
            return false;
    }

    struct { const char *bytes; size_t length; } names[64];
    size_t name_count = 0;
    uint32_t init_start = ts_node_start_byte(declaration);
    TSTreeCursor cursor = ts_tree_cursor_new(block);
    bool complete = false;
    // shortcut: bound each prefix walk and total prefix work across the file.
    for (unsigned remaining = 4096; remaining > 0 && ctx->hoisted_prefix_nodes < 32768; remaining--) {
        ctx->hoisted_prefix_nodes++;
        TSNode node = ts_tree_cursor_current_node(&cursor);
        bool prefix = ts_node_start_byte(node) < init_start;
        bool function = ts_is_function_boundary(node);
        bool class = node_kind_is(node, "class") || node_kind_is(node, "class_declaration");
        TSNode id = {0};
        if (prefix) {
            // Before initialization, no closure may be created or obtained from a hoisted name.
            // JSX can invoke a local factory whose name occurs only in a pragma.
            if (function || class || node_kind_is(node, "with_statement") ||
                node_kind_is(node, "using_declaration") || node_kind_is(node, "await_expression") ||
                node_kind_is(node, "yield_expression") || node_kind_is(node, "jsx_element") ||
                node_kind_is(node, "jsx_self_closing_element"))
                break;
            // A local binding can shadow the global undefined value.
            if (ts_const_arrow_reference(node) || node_kind_is(node, "undefined"))
                id = node;
        } else if (node_kind_is(node, "function_declaration") ||
                   node_kind_is(node, "generator_function_declaration")) {
            // Include Annex B block functions in the factory, including those nested in control flow.
            id = ts_node_child_by_field_name(node, "name", TS_LSP_FIELD_LEN("name"));
        }
        if (!ts_node_is_null(id)) {
            const char *bytes = ctx->source + ts_node_start_byte(id);
            size_t length = ts_node_end_byte(id) - ts_node_start_byte(id);
            if (!length || length > 128 || memchr(bytes, '\\', length))
                break;
            size_t i = 0;
            while (i < name_count && (names[i].length != length || memcmp(names[i].bytes, bytes, length)))
                i++;
            if (prefix) {
                if (ts_source_is(ctx, id, "arguments"))
                    break;
                if (i == name_count) {
                    if (name_count == sizeof(names) / sizeof(names[0]))
                        break;
                    names[name_count].bytes = bytes;
                    names[name_count++].length = length;
                }
            } else if (i != name_count) {
                break;
            }
        }
        if (!function && !class && !ts_node_eq(node, declaration) && ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                complete = true;
                goto done;
            }
        }
    }
done:
    ts_tree_cursor_delete(&cursor);
    return complete;
}

static bool ts_js_leading_strict_directive(TSLSPContext *ctx);

static bool ts_hoisted_plain_data(TSNode node, unsigned *budget, unsigned depth) {
    if (depth >= 16 || ts_shadow_budget_exhausted(budget, 1))
        return false;
    if (node_kind_is(node, "string") || node_kind_is(node, "number") || node_kind_is(node, "regex") ||
        node_kind_is(node, "true") || node_kind_is(node, "false") || node_kind_is(node, "null"))
        return true;
    bool object = node_kind_is(node, "object");
    if (!object && !node_kind_is(node, "array"))
        return false;
    TSTreeCursor cursor = ts_tree_cursor_new(node);
    bool safe = true;
    for (bool more = ts_tree_cursor_goto_first_child(&cursor); more; more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        TSNode child = ts_tree_cursor_current_node(&cursor);
        if (ts_shadow_budget_exhausted(budget, 1)) {
            safe = false;
            break;
        }
        if (!ts_node_is_named(child) || node_kind_is(child, "comment"))
            continue;
        if (object) {
            TSNode key = ts_node_child_by_field_name(child, "key", TS_LSP_FIELD_LEN("key"));
            if (!node_kind_is(child, "pair") || (!node_kind_is(key, "property_identifier") &&
                !node_kind_is(key, "string") && !node_kind_is(key, "number"))) {
                safe = false;
                break;
            }
            child = ts_node_child_by_field_name(child, "value", TS_LSP_FIELD_LEN("value"));
        }
        if (!ts_hoisted_plain_data(child, budget, depth + 1)) {
            safe = false;
            break;
        }
    }
    ts_tree_cursor_delete(&cursor);
    return safe;
}

static bool ts_hoisted_simple_arrow_parameters(TSNode arrow) {
    if (node_kind_is(ts_node_child(arrow, 0), "async"))
        return false;
    TSNode parameter = ts_node_child_by_field_name(arrow, "parameter", TS_LSP_FIELD_LEN("parameter"));
    if (!ts_node_is_null(parameter))
        return node_kind_is(parameter, "identifier");
    TSNode params = ts_node_child_by_field_name(arrow, "parameters", TS_LSP_FIELD_LEN("parameters"));
    uint32_t count = ts_node_named_child_count(params);
    if (!node_kind_is(params, "formal_parameters") || count > 32)
        return false;
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_named_child(params, i);
        if (!node_kind_is(child, "identifier") && !node_kind_is(child, "comment"))
            return false;
    }
    return true;
}

static bool ts_hoisted_independent_arrow(TSLSPContext *ctx, TSNode body, TSNode receiver, TSNode arrow,
                                        unsigned *budget) {
    TSNode names[16] = {receiver};
    size_t count = 1;
    TSTreeCursor cursor = ts_tree_cursor_new(arrow);
    bool safe = false;
    do {
        if (ts_shadow_budget_exhausted(budget, 1))
            goto done;
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (ts_is_function_boundary(node) &&
            (!node_kind_is(node, "arrow_function") || !ts_hoisted_simple_arrow_parameters(node)))
            goto done;
        if (node_kind_is(node, "this") || node_kind_is(node, "super") || node_kind_is(node, "meta_property") ||
            node_kind_is(node, "undefined") || node_kind_is(node, "with_statement") ||
            node_kind_is(node, "class") || node_kind_is(node, "class_declaration") ||
            node_kind_is(node, "jsx_element") || node_kind_is(node, "jsx_self_closing_element"))
            goto done;
        if (!ts_const_arrow_reference(node))
            continue;
        uint32_t at = ts_node_start_byte(node), len = ts_node_end_byte(node) - at;
        const char *bytes = ctx->source + at;
        if (!len || len > 128 || memchr(bytes, '\\', len))
            goto done;
        size_t i = 0;
        while (i < count && (ts_node_end_byte(names[i]) - ts_node_start_byte(names[i]) != len ||
                             memcmp(ctx->source + ts_node_start_byte(names[i]), bytes, len)))
            i++;
        if (i == count) {
            if (count == sizeof(names) / sizeof(names[0]))
                goto done;
            names[count++] = node;
        }
    } while (ts_const_arrow_next(&cursor));

    // An external setter may call the arrow before the next declaration runs.
    for (size_t i = 0; i < count; i++) {
        uint32_t at = ts_node_start_byte(names[i]), len = ts_node_end_byte(names[i]) - at;
        char name[129];
        if (!len || len >= sizeof(name) || memchr(ctx->source + at, '\\', len))
            goto done;
        memcpy(name, ctx->source + at, len);
        name[len] = '\0';
        if (strcmp(name, "eval") == 0 || strcmp(name, "arguments") == 0 || strcmp(name, "undefined") == 0 ||
            ts_arrow_body_may_hoist(ctx, body, name, budget, 4096) ||
            ts_const_scope_may_shadow(ctx, body, name, budget))
            goto done;
    }
    safe = true;
done:
    ts_tree_cursor_delete(&cursor);
    return safe;
}

static bool ts_hoisted_independent_publication_prefix(TSLSPContext *ctx, TSNode block, TSNode declaration,
                                                      struct TsHoistedIndependentPrefixState *state) {
    enum { max_work = 32768 };
    TSNode factory = ts_node_parent(block), call = ts_hoisted_direct_iife_call(factory);
    if (ts_node_is_null(call))
        return false;
    TSNode statement = ts_node_parent(call);
    if (!node_kind_is(statement, "expression_statement") || !ts_node_eq(ts_node_parent(statement), ctx->file_root) ||
        !ts_hoisted_simple_arrow_parameters(factory) ||
        !ts_node_is_null(ts_node_child_by_field_name(factory, "parameter", TS_LSP_FIELD_LEN("parameter"))) ||
        ts_node_named_child_count(ts_node_child_by_field_name(factory, "parameters", TS_LSP_FIELD_LEN("parameters"))) ||
        ts_node_named_child_count(ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments"))) ||
        state->nodes >= max_work || !ts_js_leading_strict_directive(ctx))
        return false;

    unsigned budget = max_work - state->nodes;
    TSNode published_arrow = {0}, published_receiver = {0};
    bool safe = false;
    TSTreeCursor cursor = ts_tree_cursor_new(block);
    for (bool more = ts_tree_cursor_goto_first_child(&cursor);
         more && !ts_shadow_budget_exhausted(&budget, 1); more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        TSNode stmt = ts_tree_cursor_current_node(&cursor);
        if (ts_node_eq(stmt, declaration)) {
            if (ts_node_is_null(published_arrow))
                break;
            if (!ts_node_eq(state->arrow, published_arrow)) {
                state->arrow = published_arrow;
                state->arrow_safe =
                    ts_hoisted_independent_arrow(ctx, block, published_receiver, published_arrow, &budget);
            }
            safe = state->arrow_safe;
            break;
        }
        if (!ts_node_is_named(stmt) || node_kind_is(stmt, "comment"))
            continue;
        if (!node_kind_is(stmt, "lexical_declaration") || !node_kind_is(ts_node_child(stmt, 0), "const") ||
            ts_node_named_child_count(stmt) != 1)
            break;
        TSNode binding = ts_node_named_child(stmt, 0);
        if (!node_kind_is(ts_node_child_by_field_name(binding, "name", TS_LSP_FIELD_LEN("name")), "identifier"))
            break;
        TSNode value = ts_node_child_by_field_name(binding, "value", TS_LSP_FIELD_LEN("value"));
        if (node_kind_is(value, "arrow_function") || ts_hoisted_plain_data(value, &budget, 0))
            continue;
        if (!ts_node_is_null(published_arrow) || !node_kind_is(value, "assignment_expression"))
            break;
        TSNode left = ts_node_child_by_field_name(value, "left", TS_LSP_FIELD_LEN("left"));
        TSNode arrow = ts_node_child_by_field_name(value, "right", TS_LSP_FIELD_LEN("right"));
        TSNode receiver = ts_node_child_by_field_name(left, "object", TS_LSP_FIELD_LEN("object"));
        if (!node_kind_is(left, "member_expression") || !node_kind_is(receiver, "identifier") ||
            !node_kind_is(ts_node_child_by_field_name(left, "property", TS_LSP_FIELD_LEN("property")),
                          "property_identifier") || !node_kind_is(arrow, "arrow_function"))
            break;
        published_arrow = arrow;
        published_receiver = receiver;
    }
    ts_tree_cursor_delete(&cursor);
    state->nodes = max_work - budget;
    return safe;
}

static bool ts_hoisted_inline_foreach_callback(TSLSPContext *ctx, TSNode arrow, TSNode owner_body) {
    TSNode params = ts_node_child_by_field_name(arrow, "parameters", TS_LSP_FIELD_LEN("parameters"));
    TSNode body = ts_node_child_by_field_name(arrow, "body", TS_LSP_FIELD_LEN("body"));
    if (!node_kind_is(params, "formal_parameters") || !ts_node_eq(ts_node_child(arrow, 0), params) ||
        ts_node_named_child_count(params) != 2 ||
        !node_kind_is(ts_node_named_child(params, 0), "identifier") ||
        !node_kind_is(ts_node_named_child(params, 1), "identifier") ||
        !node_kind_is(body, "statement_block"))
        return false;
    TSNode args = ts_node_parent(arrow);
    if (!node_kind_is(args, "arguments") || ts_node_named_child_count(args) != 1 ||
        !ts_node_eq(ts_node_named_child(args, 0), arrow))
        return false;
    TSNode call = ts_node_parent(args), statement = ts_node_parent(call);
    return node_kind_is(ts_hoisted_member_receiver(ctx, call, "forEach"), "identifier") &&
           node_kind_is(statement, "expression_statement") &&
           ts_node_eq(ts_node_parent(statement), owner_body);
}

static const char *ts_hoisted_const_callable(TSLSPContext *ctx, TSNode call, const char *name) {
    if (!ctx->js_mode || !ctx->module_qn || !ctx->file_defs || ctx->isolated_page_context ||
        !ctx->written_functions || ctx->js_closure_may_eval || ts_node_has_error(ctx->file_root) ||
        !ctx->enclosing_func_qn || strcmp(ctx->enclosing_func_qn, ctx->module_qn) == 0 ||
        !ts_node_is_null(ts_node_child_by_field_name(call, "optional_chain",
                                                     TS_LSP_FIELD_LEN("optional_chain"))))
        return NULL;
    unsigned remaining = 128;
    TSNode body = call, owner = ts_node_parent(body);
    while (!ts_node_is_null(owner) && !ts_is_function_boundary(owner) && remaining > 0) {
        body = owner;
        owner = ts_node_parent(body);
        remaining--;
    }
    TSNode arrow = {0}, arrow_body = {0};
    if (node_kind_is(owner, "arrow_function")) {
        arrow = owner;
        arrow_body = body;
        if (!ts_node_eq(ts_node_child_by_field_name(arrow, "body", TS_LSP_FIELD_LEN("body")),
                        arrow_body))
            return NULL;
        body = owner;
        owner = ts_node_parent(body);
        while (!ts_node_is_null(owner) && !ts_is_function_boundary(owner) && remaining > 0) {
            body = owner;
            owner = ts_node_parent(body);
            remaining--;
        }
    }
    if (!node_kind_is(owner, "function_declaration") ||
        !ts_node_eq(ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body")), body))
        return NULL;
    TSNode block = ts_node_parent(owner), parent = ts_node_parent(block);
    if (!node_kind_is(block, "statement_block") || !ts_ordinary_hoisted_function(owner, block) ||
        !ts_is_function_boundary(parent) ||
        !ts_node_eq(ts_node_child_by_field_name(parent, "body", TS_LSP_FIELD_LEN("body")), block))
        return NULL;
    const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name);
    if (!qn || !cbm_registry_lookup_func(ctx->registry, qn))
        return NULL;
    const CBMDefinition *def = ts_unique_raw_callable_def(ctx, qn);
    if (!def || def->name_start_byte >= def->name_end_byte)
        return NULL;
    TSNode declaration = ts_const_callable_declaration(ctx, block, name, def);
    if (ts_node_is_null(declaration) || ts_node_end_byte(declaration) > ts_node_start_byte(owner))
        return NULL;
    TSNode id = ts_node_child_by_field_name(owner, "name", TS_LSP_FIELD_LEN("name"));
    const CBMDefinition *caller = ts_unique_raw_callable_def(ctx, ctx->enclosing_func_qn);
    bool named_iife_capture = false;
    if (caller && caller->name && ctx->resolved_calls && !ts_node_is_null(arrow) &&
        node_kind_is(parent, "arrow_function") && !node_kind_is(ts_node_child(arrow, 0), "async") &&
        !ts_node_is_null(ts_hoisted_direct_iife_call(parent))) {
        TSNode binding = ts_node_parent(arrow), local = ts_node_parent(binding);
        if (node_kind_is(binding, "variable_declarator") && ts_node_named_child_count(local) == 1 &&
            ts_node_eq(ts_node_child_by_field_name(binding, "value", TS_LSP_FIELD_LEN("value")), arrow) &&
            ts_node_eq(ts_const_callable_declaration(ctx, body, caller->name, caller), local)) {
            id = ts_node_child_by_field_name(binding, "name", TS_LSP_FIELD_LEN("name"));
            named_iife_capture = true;
        }
    }
    if (!caller || !node_kind_is(id, "identifier") ||
        caller->name_start_byte != ts_node_start_byte(id) ||
        caller->name_end_byte != ts_node_end_byte(id))
        return NULL;
    for (TSNode scope = ts_node_parent(call); !ts_node_eq(scope, owner);
         scope = ts_node_parent(scope)) {
        if (node_kind_is(scope, "class") || node_kind_is(scope, "class_declaration") ||
            node_kind_is(scope, "with_statement") || node_kind_is(scope, "switch_body") ||
            node_kind_is(scope, "switch_statement") || ts_const_scope_may_shadow(ctx, scope, name, NULL))
            return NULL;
    }
    if ((!ts_node_is_null(arrow) && ts_arrow_may_shadow(ctx, arrow, arrow_body, name, NULL)) ||
        ts_arrow_may_shadow(ctx, owner, body, name, NULL))
        return NULL;
    if (!named_iife_capture &&
        ts_hoisted_entry_after_const(ctx, block, owner, declaration, def, name, arrow, &ctx->hoisted_scan))
        return def->qualified_name;
    if (!named_iife_capture && ts_hoisted_needs_spans(block, owner)) {
        struct TsHoistedPublicationState *publication = NULL;
        bool click = !ts_node_is_null(arrow) && ts_hoisted_inline_click_callback(ctx, arrow, owner);
        if (ts_node_is_null(arrow))
            publication = &ctx->hoisted_publication;
        else if (click || ts_hoisted_inline_map_callback(ctx, arrow, owner, NULL) ||
                 ts_hoisted_inline_title_map_callback(ctx, arrow, owner))
            publication = &ctx->hoisted_inline_publication;
        if (publication && ts_hoisted_publication_ready(ctx, block, publication) &&
            (!click || publication->click_safe) &&
            ts_node_start_byte(owner) >= publication->after &&
            ts_hoisted_entry_after_const(ctx, block, owner, declaration, def, name, arrow, &publication->scan))
            return def->qualified_name;
    }
    if (!named_iife_capture && !ts_node_is_null(arrow) &&
        ts_hoisted_map_receiver_after_const(ctx, arrow, owner, block, declaration, name))
        return def->qualified_name;
    // The private prefix prevents early access to the owner and therefore to its named capture.
    if (ctx->resolved_calls && (ts_node_is_null(arrow) || named_iife_capture) &&
        strcmp(name, "arguments") != 0) {
        uint32_t start = ts_node_start_byte(declaration);
        unsigned i = 0;
        while (i < ctx->hoisted_prefix_count && ctx->hoisted_prefixes[i].declaration_start != start)
            i++;
        bool is_private;
        if (i < ctx->hoisted_prefix_count) {
            is_private = ctx->hoisted_prefixes[i].is_private;
        } else {
            unsigned nodes_before = ctx->hoisted_prefix_nodes;
            is_private = ts_hoisted_prefix_private(ctx, block, declaration);
            // shortcut: keep the earliest scanned declarations until a file needs more slots.
            if (ctx->hoisted_prefix_nodes != nodes_before &&
                i < sizeof(ctx->hoisted_prefixes) / sizeof(ctx->hoisted_prefixes[0])) {
                ctx->hoisted_prefix_count++;
                ctx->hoisted_prefixes[i].declaration_start = start;
                ctx->hoisted_prefixes[i].is_private = is_private;
            }
        }
        if (is_private ||
            (named_iife_capture && ts_hoisted_independent_publication_prefix(
                 ctx, block, declaration, &ctx->hoisted_independent_prefix)))
            return def->qualified_name;
    }
    // The callback can only be created once the owner enters with the initialized binding.
    if (ctx->resolved_calls && !named_iife_capture && !ts_node_is_null(arrow) &&
        node_kind_is(parent, "arrow_function") && strcmp(name, "arguments") != 0 &&
        !cbm_scope_contains(ctx->written_functions->parent, name) &&
        ts_hoisted_inline_foreach_callback(ctx, arrow, body) &&
        ts_hoisted_independent_publication_prefix(ctx, block, declaration, &ctx->hoisted_foreach_prefix))
        return def->qualified_name;
    return NULL;
}

static bool ts_js_leading_strict_directive(TSLSPContext *ctx) {
    for (uint32_t i = 0; i < 32; i++) {
        TSNode statement = ts_node_named_child(ctx->file_root, i);
        if (node_kind_is(statement, "comment") || node_kind_is(statement, "hash_bang_line"))
            continue;
        if (!node_kind_is(statement, "expression_statement"))
            return false;
        TSNode literal = ts_node_named_child(statement, 0);
        return node_kind_is(literal, "string") &&
               (ts_source_is(ctx, literal, "'use strict'") || ts_source_is(ctx, literal, "\"use strict\""));
    }
    return false;
}

static TSNode ts_parameter_const_target_argument(TSLSPContext *ctx, TSNode function_name, uint32_t slot,
                                                 const char *name) {
    TSNode call = ts_node_parent(function_name);
    if (!ts_const_arrow_plain_call(call, function_name))
        return (TSNode){0};
    TSNode args = ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments"));
    uint32_t count = ts_node_named_child_count(args), position = 0;
    if (count > 32)
        return (TSNode){0};
    TSNode argument = {0};
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_named_child(args, i);
        if (node_kind_is(child, "comment"))
            continue;
        if (node_kind_is(child, "spread_element"))
            return (TSNode){0};
        if (position++ == slot)
            argument = child;
    }
    return node_kind_is(argument, "identifier") && ts_source_is(ctx, argument, name)
               ? argument : (TSNode){0};
}

static bool ts_parameter_const_entry(TSLSPContext *ctx, TSNode reference, TSNode block,
                                      const CBMDefinition *def, uint32_t slot, const char *name) {
    TSNode argument = ts_parameter_const_target_argument(ctx, reference, slot, name);
    if (ts_node_is_null(argument))
        return false;
    TSNode expression = ts_node_parent(reference), statement = ts_node_parent(expression);
    for (unsigned depth = 0; node_kind_is(statement, "ternary_expression"); depth++) {
        if (depth == 16 ||
            (!ts_node_eq(expression, ts_node_child_by_field_name(statement, "consequence",
                                                                 TS_LSP_FIELD_LEN("consequence"))) &&
             !ts_node_eq(expression, ts_node_child_by_field_name(statement, "alternative",
                                                                 TS_LSP_FIELD_LEN("alternative")))))
            return false;
        expression = statement;
        statement = ts_node_parent(statement);
    }
    if (node_kind_is(statement, "variable_declarator")) {
        if (!ts_node_eq(expression, ts_node_child_by_field_name(statement, "value", TS_LSP_FIELD_LEN("value"))))
            return false;
        statement = ts_node_parent(statement);
        if (!node_kind_is(statement, "lexical_declaration") || !node_kind_is(ts_node_child(statement, 0), "const"))
            return false;
    } else if (!node_kind_is(statement, "expression_statement") && !node_kind_is(statement, "return_statement")) {
        return false;
    }
    TSNode body = ts_node_parent(statement);
    TSNode caller = ts_node_parent(body);
    if (!ts_ordinary_hoisted_function(caller, block) ||
        !ts_node_eq(body, ts_node_child_by_field_name(caller, "body", TS_LSP_FIELD_LEN("body"))) ||
        ts_callable_parameters_may_shadow(ctx, caller, name, NULL))
        return false;
    TSNode declaration = ts_const_callable_declaration(ctx, body, name, def);
    if (ts_node_is_null(declaration) || ts_node_end_byte(declaration) > ts_node_start_byte(statement))
        return false;
    TSNode target_name = ts_node_named_descendant_for_byte_range(body, def->name_start_byte, def->name_end_byte);
    TSNode value = ts_node_child_by_field_name(ts_node_parent(target_name), "value", TS_LSP_FIELD_LEN("value"));
    return node_kind_is(value, "arrow_function");
}

static bool ts_parameter_const_references(TSLSPContext *ctx, TSNode block, TSNode consumer,
                                           TSNode parameter, const char *name, uint32_t slot,
                                           const CBMDefinition *def) {
    enum { max_scope_nodes = 65536, max_file_nodes = 1048576 };
    uint32_t nodes = ts_node_descendant_count(block);
    // shortcut: bound repeated inventories until the resolver can share lexical references.
    if (nodes > max_scope_nodes || nodes > max_file_nodes - ctx->js_parameter_scan_nodes)
        return false;
    ctx->js_parameter_scan_nodes += nodes;

    TSNode declaration = ts_node_child_by_field_name(consumer, "name", TS_LSP_FIELD_LEN("name"));
    uint32_t start = ts_node_start_byte(declaration), end = ts_node_end_byte(declaration);
    if (!node_kind_is(declaration, "identifier") || start >= end)
        return false;
    unsigned entries = 0;
    bool valid = true;
    TSTreeCursor cursor = ts_tree_cursor_new(block);
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (node_kind_is(node, "with_statement")) {
            valid = false;
            break;
        }
        if (!ts_const_arrow_reference(node))
            continue;
        uint32_t at = ts_node_start_byte(node), limit = ts_node_end_byte(node);
        if (memchr(ctx->source + at, '\\', limit - at)) {
            valid = false;
            break;
        }
        if (!ts_node_eq(node, declaration) && limit - at == end - start &&
            memcmp(ctx->source + at, ctx->source + start, end - start) == 0 &&
            (++entries > 8 || !ts_parameter_const_entry(ctx, node, block, def, slot, name))) {
            valid = false;
            break;
        }
        if (at >= ts_node_start_byte(consumer) && limit <= ts_node_end_byte(consumer) &&
            (ts_source_is(ctx, node, "arguments") ||
             (!ts_node_eq(node, parameter) && ts_source_is(ctx, node, name) &&
              !ts_const_arrow_plain_call(ts_node_parent(node), node)))) {
            valid = false;
            break;
        }
    } while (ts_const_arrow_next(&cursor));
    ts_tree_cursor_delete(&cursor);
    return valid && entries > 0;
}

static const char *ts_js_parameter_const_callable(TSLSPContext *ctx, TSNode call, TSNode callee,
                                                  const char *name) {
    if (!ctx->resolved_calls || !ctx->js_mode || !ctx->module_qn || !ctx->written_functions ||
        ctx->isolated_page_context || ctx->js_closure_may_eval || ts_node_has_error(ctx->file_root) ||
        !ts_const_arrow_plain_call(call, callee))
        return NULL;
    TSNode owner = ts_node_parent(call);
    for (unsigned depth = 0; !ts_is_function_boundary(owner); depth++) {
        if (depth == 64 || ts_node_is_null(owner))
            return NULL;
        owner = ts_node_parent(owner);
    }
    TSNode consumer = owner;
    if (node_kind_is(owner, "arrow_function")) {
        TSNode declarator = ts_node_parent(owner);
        if (!node_kind_is(declarator, "variable_declarator") ||
            !node_kind_is(ts_node_child_by_field_name(declarator, "name", TS_LSP_FIELD_LEN("name")), "identifier") ||
            !ts_node_eq(owner, ts_node_child_by_field_name(declarator, "value", TS_LSP_FIELD_LEN("value"))))
            return NULL;
        TSNode declaration = ts_node_parent(declarator), body = ts_node_parent(declaration);
        if (!node_kind_is(declaration, "lexical_declaration") || !node_kind_is(ts_node_child(declaration, 0), "const") ||
            !node_kind_is(body, "statement_block"))
            return NULL;
        consumer = ts_node_parent(body);
        if (!node_kind_is(consumer, "function_declaration") ||
            !ts_node_eq(body, ts_node_child_by_field_name(consumer, "body", TS_LSP_FIELD_LEN("body"))))
            return NULL;
    }
    if (!node_kind_is(consumer, "function_declaration"))
        return NULL;
    TSNode block = ts_node_parent(consumer), enclosing = ts_node_parent(block);
    if (!ts_ordinary_hoisted_function(consumer, block) || !ts_is_function_boundary(enclosing) ||
        !ts_node_eq(block, ts_node_child_by_field_name(enclosing, "body", TS_LSP_FIELD_LEN("body"))) ||
        !ts_js_leading_strict_directive(ctx))
        return NULL;

    TSNode params = ts_node_child_by_field_name(consumer, "parameters", TS_LSP_FIELD_LEN("parameters"));
    uint32_t count = ts_node_named_child_count(params), position = 0, slot = 0;
    if (!count || count > 32 || ts_node_start_byte(call) < ts_node_end_byte(params))
        return NULL;
    TSNode parameter = {0};
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_named_child(params, i);
        if (node_kind_is(child, "comment"))
            continue;
        if (!node_kind_is(child, "identifier"))
            return NULL;
        if (ts_source_is(ctx, child, name)) {
            if (!ts_node_is_null(parameter))
                return NULL;
            parameter = child;
            slot = position;
        }
        position++;
    }
    if (ts_node_is_null(parameter) || strcmp(name, "eval") == 0 || strcmp(name, "arguments") == 0)
        return NULL;
    const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name);
    const CBMDefinition *def = qn ? ts_unique_raw_callable_def(ctx, qn) : NULL;
    if (!def || !def->label || strcmp(def->label, "Function") != 0 ||
        def->name_start_byte >= def->name_end_byte || !cbm_registry_lookup_func(ctx->registry, qn))
        return NULL;
    return ts_parameter_const_references(ctx, block, consumer, parameter, name, slot, def) ? def->qualified_name : NULL;
}

static TSNode ts_js_object_call_block(TSNode call) {
    for (TSNode node = ts_node_parent(call); !ts_node_is_null(node); node = ts_node_parent(node)) {
        if (node_kind_is(node, "statement_block"))
            return node;
        if (ts_is_function_boundary(node) || node_kind_is(node, "class_static_block"))
            break;
    }
    return (TSNode){0};
}

TSNode cbm_ts_js_object_call_key(TSNode call, TSNode member, const char *source) {
    bool dotted = node_kind_is(member, "member_expression");
    if ((!dotted && !node_kind_is(member, "subscript_expression")) ||
        !node_kind_is(call, "call_expression") ||
        !ts_node_eq(member,
                    ts_node_child_by_field_name(call, "function", TS_LSP_FIELD_LEN("function"))) ||
        !node_kind_is(ts_node_child_by_field_name(call, "arguments", TS_LSP_FIELD_LEN("arguments")),
                      "arguments") ||
        !ts_node_is_null(ts_node_child_by_field_name(call, "optional_chain",
                                                     TS_LSP_FIELD_LEN("optional_chain"))) ||
        !ts_node_is_null(ts_node_child_by_field_name(member, "optional_chain",
                                                     TS_LSP_FIELD_LEN("optional_chain")))) {
        return (TSNode){0};
    }
    if (dotted) {
        TSNode key = ts_node_child_by_field_name(member, "property", TS_LSP_FIELD_LEN("property"));
        return node_kind_is(key, "property_identifier") ? key : (TSNode){0};
    }
    if (!node_kind_is(ts_node_child_by_field_name(member, "object", TS_LSP_FIELD_LEN("object")),
                      "identifier")) {
        return (TSNode){0};
    }

    enum { plain_key_children = 1 };
    TSNode index = ts_node_child_by_field_name(member, "index", TS_LSP_FIELD_LEN("index"));
    if (!node_kind_is(index, "string") || ts_node_named_child_count(index) != plain_key_children ||
        ts_node_has_error(index)) {
        return (TSNode){0};
    }
    TSNode key = ts_node_named_child(index, 0);
    if (!node_kind_is(key, "string_fragment")) {
        return (TSNode){0};
    }
    // shortcut: use plain ASCII identifier keys until quoted declarations share a canonical name.
    uint32_t start = ts_node_start_byte(key);
    uint32_t end = ts_node_end_byte(key);
    for (uint32_t i = start; i < end; i++) {
        unsigned char ch = (unsigned char)source[i];
        if (ch > 'z' || !(isalpha(ch) || ch == '_' || ch == '$' || (i > start && isdigit(ch)))) {
            return (TSNode){0};
        }
    }
    return start < end ? key : (TSNode){0};
}

static const char *ts_js_local_object_callable(TSLSPContext *ctx, TSNode call, TSNode member,
                                               TSNode receiver, const char *property) {
    if (!ctx->js_mode || !ctx->resolved_calls || !ctx->module_qn || !ctx->written_functions ||
        ctx->isolated_page_context || ctx->js_closure_may_eval ||
        ts_node_has_error(ctx->file_root) || !node_kind_is(receiver, "identifier") ||
        ts_node_is_null(cbm_ts_js_object_call_key(call, member, ctx->source))) {
        return NULL;
    }
    TSNode block = ts_js_object_call_block(call);
    if (ts_node_is_null(block)) {
        return NULL;
    }
    TSNode owner = ts_node_parent(block);
    if (!ts_is_function_boundary(owner) ||
        !ts_node_eq(block, ts_node_child_by_field_name(owner, "body", TS_LSP_FIELD_LEN("body"))))
        return NULL;

    enum { max_scope_nodes = 65536, max_file_nodes = 1048576, max_fields = 16 };
    uint32_t nodes = ts_node_descendant_count(block);
    // shortcut: cap repeated reference inventories until the local binding scan can be shared.
    if (nodes > max_scope_nodes || nodes > max_file_nodes - ctx->js_object_scan_nodes)
        return NULL;
    ctx->js_object_scan_nodes += nodes;

    const char *name = node_text(ctx, receiver);
    TSNode declaration_name = {0}, object = {0};
    if (!name)
        return NULL;
    for (TSNode statement = ts_node_named_child(block, 0); !ts_node_is_null(statement);
         statement = ts_node_next_named_sibling(statement)) {
        if (ts_node_end_byte(statement) > ts_node_start_byte(call))
            break;
        if (!node_kind_is(statement, "lexical_declaration") || !node_kind_is(ts_node_child(statement, 0), "const"))
            continue;
        for (TSNode decl = ts_node_named_child(statement, 0); !ts_node_is_null(decl);
             decl = ts_node_next_named_sibling(decl)) {
            TSNode id = ts_node_child_by_field_name(decl, "name", TS_LSP_FIELD_LEN("name"));
            if (!node_kind_is(id, "identifier") || !ts_source_is(ctx, id, name))
                continue;
            if (!ts_node_is_null(declaration_name))
                return NULL;
            declaration_name = id;
            object = ts_node_child_by_field_name(decl, "value", TS_LSP_FIELD_LEN("value"));
        }
    }
    if (!node_kind_is(object, "object"))
        return NULL;

    const char *fields[max_fields];
    unsigned count = 0;
    TSNode target = {0};
    for (TSNode pair = ts_node_named_child(object, 0); !ts_node_is_null(pair);
         pair = ts_node_next_named_sibling(pair)) {
        if (node_kind_is(pair, "comment"))
            continue;
        TSNode key = ts_node_child_by_field_name(pair, "key", TS_LSP_FIELD_LEN("key"));
        TSNode value = ts_node_child_by_field_name(pair, "value", TS_LSP_FIELD_LEN("value"));
        if (count == max_fields || !node_kind_is(pair, "pair") || !node_kind_is(key, "property_identifier") ||
            !node_kind_is(value, "arrow_function"))
            return NULL;
        const char *field = node_text(ctx, key);
        if (!field || strchr(field, '\\') || strcmp(field, "__proto__") == 0)
            return NULL;
        for (unsigned i = 0; i < count; i++) {
            if (strcmp(fields[i], field) == 0)
                return NULL;
        }
        fields[count++] = field;
        if (strcmp(field, property) == 0)
            target = key;
    }
    if (ts_node_is_null(target))
        return NULL;

    uint32_t initialized = ts_node_end_byte(ts_node_parent(ts_node_parent(declaration_name)));
    TSTreeCursor cursor = ts_tree_cursor_new(block);
    bool safe = true;
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (node_kind_is(node, "with_statement")) {
            safe = false;
            break;
        }
        if (!ts_const_arrow_reference(node) || ts_node_eq(node, declaration_name))
            continue;
        uint32_t start = ts_node_start_byte(node);
        if (memchr(ctx->source + start, '\\', ts_node_end_byte(node) - start)) {
            safe = false;
            break;
        }
        if (!ts_source_is(ctx, node, name)) {
            continue;
        }
        TSNode member_use = ts_node_parent(node);
        TSNode invocation = ts_node_parent(member_use);
        TSNode key = cbm_ts_js_object_call_key(invocation, member_use, ctx->source);
        safe = !ts_node_is_null(key) &&
               ts_node_eq(node, ts_node_child_by_field_name(member_use, "object",
                                                            TS_LSP_FIELD_LEN("object"))) &&
               start >= initialized && ts_node_eq(block, ts_js_object_call_block(invocation));
        if (safe) {
            unsigned i = 0;
            while (i < count && !ts_source_is(ctx, key, fields[i])) {
                i++;
            }
            safe = i < count;
        }
    } while (safe && ts_const_arrow_next(&cursor));
    ts_tree_cursor_delete(&cursor);
    if (!safe)
        return NULL;

    const char *qn = cbm_js_object_owner(&ctx->js_object_owners, target);
    if (!qn)
        qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, property);
    const CBMDefinition *def = qn ? ts_unique_raw_callable_def(ctx, qn) : NULL;
    return def && def->label && strcmp(def->label, "Function") == 0 &&
                   def->name_start_byte == ts_node_start_byte(target) &&
                   def->name_end_byte == ts_node_end_byte(target) &&
                   cbm_registry_lookup_func(ctx->registry, qn)
               ? def->qualified_name
               : NULL;
}

static void ts_resolve_js_subscript_call(TSLSPContext *ctx, TSNode call, TSNode callee) {
    if (!ctx->js_mode) {
        return;
    }
    TSNode key = cbm_ts_js_object_call_key(call, callee, ctx->source);
    if (ts_node_is_null(key)) {
        return;
    }
    const char *property = node_text(ctx, key);
    if (!property) {
        return;
    }
    TSNode receiver = ts_node_child_by_field_name(callee, "object", TS_LSP_FIELD_LEN("object"));
    const char *target = ts_js_local_object_callable(ctx, call, callee, receiver, property);
    if (target) {
        ts_emit_resolved_call_reason_at(ctx, target, CBM_TS_JS_LOCAL_OBJECT_CANDIDATE, 0.0F,
                                        property, call);
    } else {
        ts_emit_unresolved_call_at(ctx, property, "dynamic_callable_target_unknown", call);
    }
}

static bool ts_commonjs_process_call(TSLSPContext *ctx, TSNode call, TSNode callee,
                                     const char *name, const char *qn) {
    if (!ctx->commonjs_process_load_end || !qn ||
        strncmp(qn, "child_process.", sizeof("child_process.") - 1) != 0 ||
        ts_node_start_byte(call) < ctx->commonjs_process_load_end ||
        !ts_const_arrow_plain_call(call, callee))
        return false;

    // The sequential scope walk may not have seen a later lexical or hoisted binding.
    unsigned budget = 8192;
    for (TSNode scope = ts_node_parent(call); !ts_node_eq(scope, ctx->file_root);
         scope = ts_node_parent(scope)) {
        if (ts_node_is_null(scope) || ts_shadow_budget_exhausted(&budget, 1) ||
            ts_const_scope_may_shadow(ctx, scope, name, &budget) ||
            (node_kind_is(scope, "switch_body") && ts_case_block_may_shadow(ctx, scope, name, &budget)))
            return false;
        if (ts_is_function_boundary(scope)) {
            TSNode id = ts_node_child_by_field_name(scope, "name", TS_LSP_FIELD_LEN("name"));
            TSNode body = ts_node_child_by_field_name(scope, "body", TS_LSP_FIELD_LEN("body"));
            if (ts_const_pattern_may_shadow(ctx, id, name, &budget) ||
                ts_callable_parameters_may_shadow(ctx, scope, name, &budget) ||
                (node_kind_is(body, "statement_block") &&
                 ts_arrow_body_may_hoist(ctx, body, name, &budget, 4096)))
                return false;
        }
    }
    return true;
}

static void resolve_call_at(TSLSPContext *ctx, TSNode call_node) {
    const CBMCompilerSite *site = ts_compiler_site(ctx, call_node);
    TSNode fn = ts_node_child_by_field_name(call_node, "function", TS_LSP_FIELD_LEN("function"));
    fn = unwrap_await_callee(fn);
    if (ts_node_is_null(fn))
        return;

    TSNode args =
        ts_node_child_by_field_name(call_node, "arguments", TS_LSP_FIELD_LEN("arguments"));

    const char *fk = ts_node_type(fn);

    if (strcmp(fk, "subscript_expression") == 0) {
        ts_resolve_js_subscript_call(ctx, call_node, fn);
        return;
    }

    // member_expression: obj.method(...)
    if (strcmp(fk, "member_expression") == 0) {
        TSNode obj = ts_node_child_by_field_name(fn, "object", TS_LSP_FIELD_LEN("object"));
        TSNode prop = ts_node_child_by_field_name(fn, "property", TS_LSP_FIELD_LEN("property"));
        if (!ts_node_is_null(obj) && !ts_node_is_null(prop)) {
            char *mname = node_text(ctx, prop);
            if (mname) {
                // Identifier as namespace import: `name.fn()` or `mod.fn()`.
                if (node_kind_is(obj, "identifier")) {
                    char *on = node_text(ctx, obj);
                    if (on && !ts_scope_has_binding(ctx->current_scope, on)) {
                        bool is_import = false;
                        const CBMRegisteredFunc *f =
                            ts_lookup_namespace_call(ctx, on, mname, args, &is_import);
                        if (f) {
                            ts_emit_resolved_call_at(ctx, f->qualified_name, "lsp_ts_namespace",
                                                     0.95f, call_node);
                            return;
                        }
                        if (is_import) {
                            ts_emit_unresolved_call_at(
                                ctx, cbm_arena_sprintf(ctx->arena, "%s.%s", on, mname),
                                ts_import_is_node_builtin(ctx, on) ? "external_symbol_not_indexed"
                                                                  : "module_symbol_not_in_registry",
                                call_node);
                            return;
                        }
                    }
                }
                // Type-based dispatch.
                const CBMType *recv = site && (!site->proof_partial || site->types_authoritative) &&
                                              !cbm_type_is_unknown(site->receiver)
                                          ? site->receiver : ts_eval_expr_type(ctx, obj);
                const CBMRegisteredFunc *f = ts_lookup_method_for_call(ctx, recv, mname, args);

                if (f) {
                    if (ts_library_qn(f->qualified_name) || ts_library_builtin(ctx, f)) {
                        ts_emit_unresolved_call_at(ctx, f->qualified_name,
                                                   "external_symbol_not_indexed", call_node);
                    } else {
                        ts_emit_resolved_call_at(ctx, f->qualified_name, "lsp_ts_method", 0.95f,
                                                 call_node);
                    }
                    return;
                }
                if (recv && recv->kind == CBM_TYPE_OBJECT_LIT) {
                    const char *local = ts_js_local_object_callable(ctx, call_node, fn, obj, mname);
                    if (local) {
                        ts_emit_resolved_call_reason_at(ctx, local, CBM_TS_JS_LOCAL_OBJECT_CANDIDATE,
                                                        0.0f, node_text(ctx, fn), call_node);
                        return;
                    }
                }
                const char *reason = recv && recv->kind == CBM_TYPE_NAMED &&
                                             (ts_module_is_node_builtin(
                                                  recv->data.named.qualified_name) ||
                                              ts_library_qn(recv->data.named.qualified_name))
                                         ? "external_symbol_not_indexed"
                                         : "method_not_in_registry";
                if (ctx->isolated_page_context)
                    reason = "dynamic_callable_target_unknown";
                ts_emit_unresolved_call_at(ctx, node_text(ctx, fn), reason, call_node);
            }
        }
        return;
    }

    // identifier: free function call.
    if (strcmp(fk, "identifier") == 0) {
        char *name = node_text(ctx, fn);
        if (!name)
            return;
        if (ctx->resolved_calls && ts_lexical_loop_binds_callee(ctx, call_node, name)) {
            ts_emit_unresolved_call_at(ctx, name, "dynamic_callable_target_unknown", call_node);
            return;
        }
        bool local = ctx->js_mode && cbm_scope_lookup_local(ctx->current_scope, name);
        /* A later lexical declaration already shadows outer and registry names. */
        if (!local && ts_direct_local_const_callable(ctx, call_node, name, false, NULL)) {
            ts_emit_unresolved_call_at(ctx, name, "dynamic_callable_target_unknown", call_node);
            return;
        }
        if (ts_scope_has_binding(ctx->current_scope, name)) {
            const char *callable_qn = cbm_scope_lookup_callable(ctx->current_scope, name);
            if (ts_commonjs_process_call(ctx, call_node, fn, name, callable_qn)) {
                ts_emit_resolved_call_reason_at(ctx, callable_qn, "lsp_ts_node_spawn", 0.95f,
                                                name, call_node);
                return;
            }
            bool commonjs = ts_commonjs_callable_target(callable_qn, name);
            const CBMRegisteredFunc *target =
                commonjs ? NULL : cbm_registry_lookup_func(ctx->registry, callable_qn);
            if (commonjs && ts_node_start_byte(call_node) >= ctx->commonjs_load_end &&
                ts_commonjs_callable_admitted(ctx, name) &&
                ts_node_is_null(ts_node_child_by_field_name(call_node, "optional_chain",
                                                             TS_LSP_FIELD_LEN("optional_chain")))) {
                ts_emit_unresolved_call_at(ctx, callable_qn, "external_symbol_not_indexed", call_node);
            } else if (target && target->receiver_type) {
                /* A renamed member joins its call site by the written name. */
                const char *leaf = strrchr(callable_qn, '.');
                if (strcmp(leaf ? leaf + 1 : callable_qn, name) == 0)
                    ts_emit_resolved_call_at(ctx, callable_qn, "lsp_ts_destructured_member",
                                             0.95f, call_node);
                else
                    ts_emit_resolved_call_reason_at(ctx, callable_qn, "lsp_callable_alias",
                                                    0.95f, name, call_node);
            } else if (target) {
                const char *fence = ctx->js_mode ? strrchr(callable_qn, '#') : NULL;
                bool hoisted = fence && strncmp(fence, "#local:", sizeof("#local:") - 1) == 0 &&
                    !ts_node_is_null(ts_split_hoisted_declaration(ctx, ts_unique_raw_callable_def(ctx, callable_qn)));
                ts_emit_resolved_call_reason_at(ctx, callable_qn, hoisted ? "lsp_ts_local" : "lsp_import_alias",
                                                0.95f, name, call_node);
            } else {
                bool nested = false;
                const char *local_qn =
                    ts_direct_local_const_callable(ctx, call_node, name, true, &nested);
                if (local_qn)
                    ts_emit_resolved_call_at(ctx, local_qn,
                                             nested ? "lsp_ts_nested_const" : "lsp_ts_local_const",
                                             0.95f, call_node);
                else {
                    local_qn = ts_arrow_const_callable(ctx, call_node, name);
                    if (local_qn)
                        ts_emit_resolved_call_at(ctx, local_qn, "lsp_ts_closure_const", 0.95f, call_node);
                    else if ((local_qn = ts_hoisted_const_callable(ctx, call_node, name)))
                        ts_emit_resolved_call_at(ctx, local_qn, "lsp_ts_hoisted_const", 0.95f, call_node);
                    else if ((local_qn = ts_js_parameter_const_callable(ctx, call_node, fn, name)))
                        ts_emit_resolved_call_at(ctx, local_qn, "lsp_ts_parameter_const", 0.95f, call_node);
                    else
                        ts_emit_unresolved_call_at(ctx, name, "dynamic_callable_target_unknown", call_node);
                }
            }
            return;
        }
        if (ctx->isolated_page_context) {
            const CBMRegisteredFunc *fetch = ts_page_fetch(ctx, name);
            if (fetch)
                ts_emit_resolved_call_at(ctx, fetch->qualified_name, "lsp_ts_browser_fetch", 0.95f,
                                         call_node);
            else
                ts_emit_unresolved_call_at(ctx, name, "dynamic_callable_target_unknown",
                                           call_node);
            return;
        }

        /* A same-named member or nested definition in the module registry
         * cannot replace the import visible at this call site. */
        bool imported = false;
        (void)ts_import_module_for_local(ctx, name, &imported);
        bool block_registry_shadow = false;
        if (ctx->module_qn && !imported) {
            const CBMRegisteredFunc *f = ts_lookup_symbol_for_call(ctx, ctx->module_qn, name, args);
            if (f) {
                TSProgramCallableVisibility visibility =
                    ts_program_callable_visibility(ctx, call_node, name, f->qualified_name);
                if (visibility == TS_PROGRAM_CALLABLE_SHADOWED) {
                    ts_emit_unresolved_call_at(ctx, name, "dynamic_callable_target_unknown", call_node);
                    return;
                }
                if (visibility == TS_PROGRAM_CALLABLE_UNCHANGED) {
                    ts_emit_resolved_call_at(ctx, f->qualified_name, "lsp_ts_local", 0.95f, call_node);
                    return;
                }
                block_registry_shadow = true;
            }
        }
        if (ctx->resolved_calls && strcmp(name, "require") == 0 && ts_node_require_available(ctx)) {
            if (ts_commonjs_prefix_contains(ctx, call_node)) {
                ts_emit_unresolved_call_at(ctx, "__cbm_lib.node.require",
                                           "external_symbol_not_indexed", call_node);
                return;
            }
            if (ts_commonjs_top_level_load(ctx, call_node)) {
                ts_emit_unresolved_call_at(ctx, name, "commonjs_loader_context_unverified",
                                           call_node);
                return;
            }
        }
        // Imported default/named function.
        for (int i = ts_import_first(ctx, name); i >= 0; i = ts_import_next(ctx, name, i)) {
            const char *lname = ctx->import_local_names ? ctx->import_local_names[i] : NULL;
            const char *mqn = ctx->import_module_qns ? ctx->import_module_qns[i] : NULL;
            if (lname && mqn && strcmp(lname, name) == 0) {
                if (ts_export_instance_qn(mqn)) {
                    ts_emit_unresolved_call_at(ctx, name, "lexical_value_not_exact_callable",
                                               call_node);
                    return;
                }
                const char *member = ts_import_export_name(ctx, name);
                const char *library =
                    ts_library_module(ts_import_module_for_local(ctx, name, NULL));
                if (library && ts_has_named_import(ctx, name)) {
                    const CBMType *value = lookup_member_type(
                        ctx, cbm_type_named(ctx->arena, library), member);
                    if (value && value->kind == CBM_TYPE_FUNC) {
                        ts_emit_unresolved_call_at(
                            ctx, cbm_arena_sprintf(ctx->arena, "%s.%s", library, member),
                            "external_symbol_not_indexed", call_node);
                        return;
                    }
                }
                const CBMRegisteredFunc *f = ts_lookup_import_for_call(ctx, mqn, member, args);
                const char *leaf = f ? strrchr(f->qualified_name, '.') : NULL;
                if (f && (strcmp(member, name) != 0 ||
                          (leaf && strcmp(leaf + 1, name) != 0))) {
                    ts_emit_resolved_call_reason_at(ctx, f->qualified_name, "lsp_import_alias",
                                                    0.95f, name, call_node);
                    return;
                }
                if (f) {
                    ts_emit_resolved_call_at(ctx, f->qualified_name, "lsp_ts_import", 0.95f,
                                             call_node);
                    return;
                }
                // Fall through to qualified_name fallback.
                const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", mqn, member);
                bool external = ts_import_is_node_builtin(ctx, name);
                ts_emit_unresolved_call_at(ctx, external ? name : qn,
                                            external ? "external_symbol_not_indexed"
                                                     : "import_symbol_not_in_registry", call_node);
                return;
            }
        }
        const char *reason = block_registry_shadow ? "dynamic_callable_target_unknown"
                             : ctx->resolved_calls && strcmp(name, "require") == 0 &&
                                     ts_commonjs_nested_load(ctx, call_node)
                                 ? "commonjs_loader_context_unverified" : "func_not_in_registry";
        ts_emit_unresolved_call_at(ctx, name, reason, call_node);
    }
}

static void ts_bind_contextual_pattern(TSLSPContext *ctx, TSNode pattern,
                                        const CBMType *expected, int depth) {
    if (ts_node_is_null(pattern) || !expected || depth > 8)
        return;
    const char *kind = ts_node_type(pattern);
    if (strcmp(kind, "identifier") == 0 ||
        strcmp(kind, "shorthand_property_identifier_pattern") == 0) {
        char *name = node_text(ctx, pattern);
        const CBMVarBinding *local = name ? cbm_scope_lookup_local(ctx->current_scope, name) : NULL;
        if (name && (!local || cbm_type_is_unknown(local->type)))
            cbm_scope_bind(ctx->current_scope, name, expected);
    } else if (strcmp(kind, "required_parameter") == 0 ||
               strcmp(kind, "optional_parameter") == 0) {
        TSNode child = ts_node_child_by_field_name(pattern, "pattern", TS_LSP_FIELD_LEN("pattern"));
        if (ts_node_is_null(child))
            child = ts_node_child_by_field_name(pattern, "name", TS_LSP_FIELD_LEN("name"));
        ts_bind_contextual_pattern(ctx, child, expected, depth + 1);
    } else if (strcmp(kind, "object_pattern") == 0) {
        uint32_t count = ts_node_named_child_count(pattern);
        for (uint32_t i = 0; i < count; i++) {
            TSNode field = ts_node_named_child(pattern, i);
            TSNode key = field, value = field;
            if (node_kind_is(field, "pair_pattern")) {
                key = ts_node_child_by_field_name(field, "key", TS_LSP_FIELD_LEN("key"));
                value = ts_node_child_by_field_name(field, "value", TS_LSP_FIELD_LEN("value"));
            }
            char *name = node_text(ctx, key);
            if (name)
                ts_bind_contextual_pattern(ctx, value, lookup_member_type(ctx, expected, name),
                                             depth + 1);
        }
    }
}

static void ts_bind_callback_parameters(TSLSPContext *ctx, TSNode function,
                                         const CBMType *expected) {
    if (!expected || expected->kind != CBM_TYPE_FUNC || !expected->data.func.param_types)
        return;
    TSNode params = ts_node_child_by_field_name(function, "parameters",
                                                TS_LSP_FIELD_LEN("parameters"));
    TSNode bare = ts_node_child_by_field_name(function, "parameter", TS_LSP_FIELD_LEN("parameter"));
    int count = 0;
    while (expected->data.func.param_types[count])
        count++;
    if (!ts_node_is_null(bare) && count)
        ts_bind_contextual_pattern(ctx, bare, expected->data.func.param_types[0], 0);
    for (int i = 0; !ts_node_is_null(params) && i < count &&
                    (uint32_t)i < ts_node_named_child_count(params); i++)
        ts_bind_contextual_pattern(ctx, ts_node_named_child(params, (uint32_t)i),
                                     expected->data.func.param_types[i], 0);
}

// Process an arrow_function or function_expression as a callback whose param types are
// contextually typed by the enclosing call (e.g. `arr.map(x => x.length)` — `x` should
// be bound to `arr`'s element type via Array<T>.map's `(x: T) => U` signature). The
// caller passes `expected` = the FUNC type the callback must conform to.
static void process_callback_arrow(TSLSPContext *ctx, TSNode arrow, const CBMType *expected,
                                    unsigned environment,
                                    const CBMCompilerContextParams *compiler_parameters) {
    if (ts_node_is_null(arrow) || !expected || expected->kind != CBM_TYPE_FUNC)
        return;

    CBMScope *saved = ctx->current_scope;
    const char *saved_class = ctx->enclosing_class_qn;
    unsigned saved_environment = ctx->library_environment;
    bool saved_isolated = ctx->isolated_page_context;
    bool saved_page_fetch_blocked = ctx->page_fetch_blocked;
    struct TsEvalMemo *saved_memo = ctx->eval_memo;
    bool isolate = environment == 2 && saved_environment != 2;
    ctx->current_scope = cbm_scope_push(ctx->arena, isolate ? NULL : saved);
    if (ctx->current_scope == (isolate ? NULL : saved) &&
        ctx->collecting_callback_facts && ctx->callback_facts)
        ctx->callback_facts->truncated = true;
    if (isolate)
        ctx->enclosing_class_qn = NULL;
    ctx->library_environment = environment;
    ctx->isolated_page_context = saved_isolated || isolate;
    if (isolate)
        ctx->page_fetch_blocked = ts_page_fetch_blocked(ctx, arrow);
    ctx->eval_memo = NULL;

    // Tree-sitter typescript shapes for arrow functions:
    //   `(x, y) => body`  → parameters: formal_parameters
    //   `x => body`       → parameter: identifier (singular field)
    TSNode params =
        ts_node_child_by_field_name(arrow, "parameters", TS_LSP_FIELD_LEN("parameters"));
    TSNode bare_param =
        ts_node_child_by_field_name(arrow, "parameter", TS_LSP_FIELD_LEN("parameter"));
    uint32_t expected_count = 0;
    while (expected->data.func.param_types && expected->data.func.param_types[expected_count])
        expected_count++;
    int idx = 0;
    if (!ts_node_is_null(bare_param)) {
        // Single bare param: `x => ...`.
        const char *pk = ts_node_type(bare_param);
        if (strcmp(pk, "identifier") == 0) {
            char *nm = node_text(ctx, bare_param);
            const CBMType *pt =
                expected_count
                    ? expected->data.func.param_types[0]
                    : cbm_type_unknown();
            if (nm)
                cbm_scope_bind(ctx->current_scope, nm, pt);
        }
    } else if (!ts_node_is_null(params)) {
        uint32_t pc = ts_node_named_child_count(params);
        for (uint32_t i = 0; i < pc; i++) {
            TSNode p = ts_node_named_child(params, i);
            if (ts_node_is_null(p))
                continue;
            const char *pk = ts_node_type(p);
            const char *pname = NULL;
            const CBMType *expected_pt =
                ((uint32_t)idx < expected_count)
                    ? expected->data.func.param_types[idx]
                    : NULL;

            if (strcmp(pk, "identifier") == 0) {
                pname = node_text(ctx, p);
            } else {
                // required_parameter / optional_parameter — extract pattern.
                TSNode pp = ts_node_child_by_field_name(p, "pattern", TS_LSP_FIELD_LEN("pattern"));
                if (ts_node_is_null(pp)) {
                    pp = ts_node_child_by_field_name(p, "name", TS_LSP_FIELD_LEN("name"));
                }
                if (!ts_node_is_null(pp) && strcmp(ts_node_type(pp), "identifier") == 0) {
                    pname = node_text(ctx, pp);
                }
                // If the param has its own annotation, use that. Otherwise use expected.
                TSNode tann = ts_node_child_by_field_name(p, "type", TS_LSP_FIELD_LEN("type"));
                bool compiler_typed =
                    compiler_parameters && (size_t)idx < compiler_parameters->parameter_count &&
                    !cbm_type_is_unknown(compiler_parameters->param_types[idx]);
                if (!compiler_typed && !ts_node_is_null(tann)) {
                    TSNode tch = (strcmp(ts_node_type(tann), "type_annotation") == 0)
                                     ? ts_node_named_child(tann, 0)
                                     : tann;
                    if (!ts_node_is_null(tch)) {
                        const CBMType *annotated = ts_parse_type_node(ctx, tch);
                        if (!cbm_type_is_unknown(annotated)) {
                            expected_pt = annotated;
                        }
                    }
                }
            }
            if (pname) {
                cbm_scope_bind(ctx->current_scope, pname,
                               expected_pt ? expected_pt : cbm_type_unknown());
            } else {
                bind_parameter(ctx, p);
                ts_bind_contextual_pattern(ctx, p, expected_pt, 0);
            }
            idx++;
        }
    }

    ts_callback_bind_arguments(ctx, arrow);
    TSNode body = ts_node_child_by_field_name(arrow, "body", TS_LSP_FIELD_LEN("body"));
    if (!ts_node_is_null(body)) {
        if (strcmp(ts_node_type(body), "statement_block") == 0) {
            TSTreeCursor cursor = ts_tree_cursor_new(body);
            if (ts_tree_cursor_goto_first_child(&cursor)) {
                do {
                    process_node(ctx, ts_tree_cursor_current_node(&cursor));
                } while (ts_tree_cursor_goto_next_sibling(&cursor));
            }
            ts_tree_cursor_delete(&cursor);
        } else {
            if (ctx->collecting_callback_facts && !ts_callback_function(body))
                ts_callback_propagate(ctx, body, NULL, ctx->library_environment, 0);
            process_node(ctx, body);
        }
    }

    ctx->current_scope = saved;
    ctx->enclosing_class_qn = saved_class;
    ctx->library_environment = saved_environment;
    ctx->isolated_page_context = saved_isolated;
    ctx->page_fetch_blocked = saved_page_fetch_blocked;
    ctx->eval_memo = saved_memo;
}

// Try to extract a narrowing fact from an `if`-condition: `x instanceof Foo`,
// `typeof x === 'string'`, or `x.kind === 'lit'` (discriminated union).
// On success: writes the narrowed variable name and target type, plus whether the
// match polarity is `==` (true → consequence) or `!=` (true → alternative).
// Returns true if narrowing applies.
static bool extract_narrowing(TSLSPContext *ctx, TSNode condition, const char **out_var,
                              const CBMType **out_type, bool *out_inverted) {
    *out_var = NULL;
    *out_type = NULL;
    *out_inverted = false;
    if (ts_node_is_null(condition))
        return false;

    // Strip outer parens if any.
    while (!ts_node_is_null(condition) &&
           strcmp(ts_node_type(condition), "parenthesized_expression") == 0) {
        condition = ts_node_named_child(condition, 0);
    }
    if (ts_node_is_null(condition))
        return false;
    const char *k = ts_node_type(condition);

    // `x instanceof Foo`: binary_expression with operator "instanceof".
    if (strcmp(k, "binary_expression") == 0) {
        TSNode op =
            ts_node_child_by_field_name(condition, "operator", TS_LSP_FIELD_LEN("operator"));
        char *opt = ts_node_is_null(op) ? NULL : node_text(ctx, op);
        TSNode left = ts_node_child_by_field_name(condition, "left", TS_LSP_FIELD_LEN("left"));
        TSNode right = ts_node_child_by_field_name(condition, "right", TS_LSP_FIELD_LEN("right"));

        if (opt && strcmp(opt, "instanceof") == 0 && !ts_node_is_null(left) &&
            !ts_node_is_null(right) && strcmp(ts_node_type(left), "identifier") == 0 &&
            strcmp(ts_node_type(right), "identifier") == 0) {
            *out_var = node_text(ctx, left);
            char *class_name = node_text(ctx, right);
            if (class_name) {
                *out_type = parse_ts_type_text(ctx->arena, class_name, ctx->module_qn);
                *out_type = resolve_type_with_imports(ctx, *out_type);
            }
            return *out_var && *out_type;
        }

        // `typeof x === 'string'` / `typeof x !== 'number'`
        if (opt &&
            (strcmp(opt, "===") == 0 || strcmp(opt, "==") == 0 || strcmp(opt, "!==") == 0 ||
             strcmp(opt, "!=") == 0) &&
            !ts_node_is_null(left) && !ts_node_is_null(right)) {
            bool inverted = (strcmp(opt, "!==") == 0 || strcmp(opt, "!=") == 0);

            // typeof x === 'string'
            if (strcmp(ts_node_type(left), "unary_expression") == 0) {
                TSNode op2 =
                    ts_node_child_by_field_name(left, "operator", TS_LSP_FIELD_LEN("operator"));
                char *opt2 = ts_node_is_null(op2) ? NULL : node_text(ctx, op2);
                TSNode arg =
                    ts_node_child_by_field_name(left, "argument", TS_LSP_FIELD_LEN("argument"));
                if (opt2 && strcmp(opt2, "typeof") == 0 && !ts_node_is_null(arg) &&
                    strcmp(ts_node_type(arg), "identifier") == 0 &&
                    strcmp(ts_node_type(right), "string") == 0) {
                    *out_var = node_text(ctx, arg);
                    char *lit = node_text(ctx, right);
                    if (lit) {
                        // Strip surrounding quotes.
                        size_t ll = strlen(lit);
                        if (ll >= 2 && (lit[0] == '"' || lit[0] == '\'') && lit[ll - 1] == lit[0]) {
                            lit[ll - 1] = '\0';
                            lit++;
                        }
                        *out_type = cbm_type_builtin(ctx->arena, lit);
                    }
                    *out_inverted = inverted;
                    return *out_var && *out_type;
                }
            }
        }
    }

    return false;
}

// Look up a union member that satisfies a discriminant: when narrowed via `x.kind ===
// 'foo'`, find the member of x's type whose `kind` property is the literal 'foo'.
// Returns NULL if no match. Pragmatic v1: only handles `member_expression === string`.
static const CBMType *narrow_discriminated_union(TSLSPContext *ctx, TSNode condition,
                                                 const char **out_var) {
    *out_var = NULL;
    if (ts_node_is_null(condition))
        return NULL;
    while (!ts_node_is_null(condition) &&
           strcmp(ts_node_type(condition), "parenthesized_expression") == 0) {
        condition = ts_node_named_child(condition, 0);
    }
    if (ts_node_is_null(condition))
        return NULL;
    if (strcmp(ts_node_type(condition), "binary_expression") != 0)
        return NULL;

    TSNode op = ts_node_child_by_field_name(condition, "operator", TS_LSP_FIELD_LEN("operator"));
    char *opt = ts_node_is_null(op) ? NULL : node_text(ctx, op);
    if (!opt || (strcmp(opt, "===") != 0 && strcmp(opt, "==") != 0))
        return NULL;

    TSNode left = ts_node_child_by_field_name(condition, "left", TS_LSP_FIELD_LEN("left"));
    TSNode right = ts_node_child_by_field_name(condition, "right", TS_LSP_FIELD_LEN("right"));
    if (ts_node_is_null(left) || ts_node_is_null(right))
        return NULL;

    // left = `x.kind`, right = string literal.
    if (strcmp(ts_node_type(left), "member_expression") != 0 ||
        strcmp(ts_node_type(right), "string") != 0)
        return NULL;

    TSNode obj = ts_node_child_by_field_name(left, "object", TS_LSP_FIELD_LEN("object"));
    TSNode prop = ts_node_child_by_field_name(left, "property", TS_LSP_FIELD_LEN("property"));
    if (ts_node_is_null(obj) || strcmp(ts_node_type(obj), "identifier") != 0)
        return NULL;
    if (ts_node_is_null(prop))
        return NULL;
    char *var_name = node_text(ctx, obj);
    char *prop_name = node_text(ctx, prop);
    char *lit = node_text(ctx, right);
    if (!var_name || !prop_name || !lit)
        return NULL;
    size_t ll = strlen(lit);
    if (ll >= 2 && (lit[0] == '"' || lit[0] == '\'') && lit[ll - 1] == lit[0]) {
        lit[ll - 1] = '\0';
        lit++;
    }

    const CBMType *var_type = cbm_scope_lookup(ctx->current_scope, var_name);
    if (!var_type || var_type->kind != CBM_TYPE_UNION)
        return NULL;
    if (!var_type->data.union_type.members)
        return NULL;

    for (int i = 0; i < var_type->data.union_type.count; i++) {
        const CBMType *m = var_type->data.union_type.members[i];
        if (!m || m->kind != CBM_TYPE_NAMED)
            continue;
        const CBMRegisteredType *rt =
            cbm_registry_lookup_type(ctx->registry, m->data.named.qualified_name);
        if (!rt || !rt->field_names || !rt->field_types)
            continue;
        for (int j = 0; rt->field_names[j]; j++) {
            if (strcmp(rt->field_names[j], prop_name) != 0)
                continue;
            const CBMType *ft = rt->field_types[j];
            if (!ft)
                continue;
            // Discriminant fields are typically string-literal types (`'circle'`) or
            // the BUILTIN("string") fallback. For BUILTIN fallback we can't narrow
            // precisely, so skip unless the parsed text matches our literal.
            if (ft->kind == CBM_TYPE_TS_LITERAL && ft->data.literal_ts.value &&
                strcmp(ft->data.literal_ts.value, lit) == 0) {
                *out_var = var_name;
                return m;
            }
            // Some interfaces declare `kind: 'circle'` as NAMED("'circle'") via
            // text fall-through; handle that too.
            if (ft->kind == CBM_TYPE_NAMED && ft->data.named.qualified_name) {
                const char *qn = ft->data.named.qualified_name;
                size_t qnl = strlen(qn);
                if (qnl >= 2 && (qn[0] == '\'' || qn[0] == '"') && qn[qnl - 1] == qn[0]) {
                    if (strncmp(qn + 1, lit, qnl - 2) == 0 && strlen(lit) == qnl - 2) {
                        *out_var = var_name;
                        return m;
                    }
                }
            }
        }
    }
    return NULL;
}

// Resolve a JSX element opening — emits a resolved call edge for component invocations.
// `<Foo prop={x}/>` and `<Foo>...</Foo>` both invoke the component as a function.
// Lowercase first letter is treated as a JSX intrinsic (HTML element) and ignored.
static void resolve_jsx_element(TSLSPContext *ctx, TSNode element_node) {
    if (!ctx->jsx_mode)
        return;
    // The element's first named child is the opening element (or self-closing).
    const char *kind = ts_node_type(element_node);
    TSNode tag = element_node;
    if (strcmp(kind, "jsx_element") == 0) {
        TSNode opening = ts_node_named_child(element_node, 0);
        if (!ts_node_is_null(opening))
            tag = opening;
    }

    // Get the name from the opening / self_closing element. Field is "name".
    TSNode name_node = ts_node_child_by_field_name(tag, "name", TS_LSP_FIELD_LEN("name"));
    if (ts_node_is_null(name_node))
        return;
    char *tag_name = node_text(ctx, name_node);
    if (!tag_name || !tag_name[0])
        return;
    // Lowercase first → intrinsic (HTML element). Skip emission.
    if (tag_name[0] >= 'a' && tag_name[0] <= 'z')
        return;

    /* Parameters and locals own the JSX identifier before module/import
     * symbols.  They may still be callable at runtime, but without a graph
     * node for that lexical value we must fail closed instead of redirecting
     * the tag to a same-named component definition. */
    if (ts_scope_has_binding(ctx->current_scope, tag_name))
        return;

    /* A sibling's nested arrow can be registered under this module's QN.
     * A visible import owns the tag even before its target is available. */
    bool imported = false;
    const char *module = ts_import_module_for_local(ctx, tag_name, &imported);
    if (imported && module && module[0] == '.') {
        /* Only the cross-file pass has the resolved relative module QN. */
        ts_emit_unresolved_call_at(ctx, tag_name, "jsx_import_unresolved_path", tag);
        return;
    }
    if (!imported)
        module = ctx->module_qn;
    const char *member = imported ? ts_import_export_name(ctx, tag_name) : tag_name;
    const char *exact = ts_exact_export_qn(module);
    const CBMRegisteredFunc *f = exact ? cbm_registry_lookup_func(ctx->registry, exact)
                                     : module ? cbm_registry_lookup_symbol(ctx->registry, module, member) : NULL;
    if (!f) {
        ts_emit_unresolved_call_at(ctx, tag_name, "jsx_component_not_in_registry", tag);
    } else if (member != tag_name || exact) {
        ts_emit_resolved_call_reason_at(ctx, f->qualified_name, "lsp_import_alias", 0.95f, tag_name,
                                        tag);
    } else {
        ts_emit_resolved_call_at(ctx, f->qualified_name,
                                 imported ? "lsp_ts_jsx_import" : "lsp_ts_jsx", 0.95f, tag);
    }
}

/* The prefix of this file's own function QNs (callers); lookups use ctx->module_qn. */
static const char *ts_caller_scope(const TSLSPContext *ctx) {
    return ctx->caller_scope_qn ? ctx->caller_scope_qn : ctx->module_qn;
}

/* Namespace members need the same function boundary handling as top-level
 * declarations. Generic recursion can find their calls, but without setting
 * enclosing_func_qn it cannot attribute those calls to the namespace member. */
static void process_namespace_member(TSLSPContext *ctx, TSNode node) {
    if (!ctx || ts_node_is_null(node))
        return;

    const char *kind = ts_node_type(node);
    if (strcmp(kind, "export_statement") == 0) {
        uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; i++)
            process_namespace_member(ctx, ts_node_named_child(node, i));
        return;
    }

    if (strcmp(kind, "function_declaration") == 0 && ctx->module_qn) {
        TSNode name = ts_node_child_by_field_name(node, "name", TS_LSP_FIELD_LEN("name"));
        if (!ts_node_is_null(name)) {
            char *function_name = node_text(ctx, name);
            if (function_name) {
                const char *function_qn =
                    cbm_arena_sprintf(ctx->arena, "%s.%s", ts_caller_scope(ctx), function_name);
                process_function_body(ctx, node, function_qn, NULL);
                return;
            }
        }
    }

    process_node(ctx, node);
}

static int ts_import_local_occurrences(TSLSPContext *ctx, TSNode node, const char *name) {
    if (node_kind_is(node, "identifier"))
        return ts_source_is(ctx, node, name);
    if (node_kind_is(node, "import_specifier")) {
        TSNode local = ts_node_child_by_field_name(node, "alias", TS_LSP_FIELD_LEN("alias"));
        if (ts_node_is_null(local))
            local = ts_node_child_by_field_name(node, "name", TS_LSP_FIELD_LEN("name"));
        return node_kind_is(local, "identifier") && ts_source_is(ctx, local, name);
    }
    if (!node_kind_is(node, "import_statement") && !node_kind_is(node, "import_clause") &&
        !node_kind_is(node, "named_imports") && !node_kind_is(node, "namespace_import") &&
        !node_kind_is(node, "import_require_clause"))
        return 0;
    int count = 0;
    for (uint32_t i = 0; i < ts_node_named_child_count(node) && count < 2; i++)
        count += ts_import_local_occurrences(ctx, ts_node_named_child(node, i), name);
    return count;
}

/* Classify only constructor values with an exact, unshadowed ESM binding. */
static void resolve_node_constructor_at(TSLSPContext *ctx, TSNode node) {
    if (!ctx->node_constructor_imports || !ctx->resolved_calls || !ctx->written_functions ||
        ctx->node_constructor_escaped_binding || ctx->isolated_page_context ||
        ts_node_has_error(ctx->file_root))
        return;
    TSNode ctor = ts_node_child_by_field_name(node, "constructor", TS_LSP_FIELD_LEN("constructor"));
    if (!node_kind_is(ctor, "identifier"))
        return;
    const char *name = node_text(ctx, ctor);
    if (!name || !cbm_scope_contains(ctx->node_constructor_imports, name) ||
        ts_scope_has_binding(ctx->current_scope, name) ||
        cbm_scope_contains(ctx->written_functions, name))
        return;
    for (TSNode scope = ts_node_parent(node); !ts_node_is_null(scope); scope = ts_node_parent(scope)) {
        if (ts_const_scope_may_shadow(ctx, scope, name, NULL) || node_kind_is(scope, "switch_body") ||
            node_kind_is(scope, "internal_module") || node_kind_is(scope, "with_statement"))
            return;
    }
    int imports = 0;
    for (uint32_t i = 0; i < ts_node_named_child_count(ctx->file_root) && imports < 2; i++)
        imports += ts_import_local_occurrences(ctx, ts_node_named_child(ctx->file_root, i), name);
    if (imports != 1)
        return;
    ts_emit_unresolved_call_at(ctx, name, "external_symbol_not_indexed", node);
}

static void process_children(TSLSPContext *ctx, TSNode node) {
    TSTreeCursor cursor = ts_tree_cursor_new(node);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        for (;;) {
            TSNode child = ts_tree_cursor_current_node(&cursor);
            /* Binary operators only visit their children. Keep long operator
             * chains on the cursor stack in the original left-to-right order. */
            if (node_kind_is(child, "binary_expression") &&
                ts_tree_cursor_goto_first_child(&cursor))
                continue;
            process_node(ctx, child);
            while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
                if (!ts_tree_cursor_goto_parent(&cursor))
                    goto done;
            }
        }
    }
done:
    ts_tree_cursor_delete(&cursor);
}

static void process_for_in(TSLSPContext *ctx, TSNode node) {
    TSNode kind = ts_node_child_by_field_name(node, "kind", TS_LSP_FIELD_LEN("kind"));
    TSNode left = ts_node_child_by_field_name(node, "left", TS_LSP_FIELD_LEN("left"));
    const struct TsLexicalLoop loop = {ctx->lexical_loop, node, left};
    if (!ctx->js_closure_may_eval &&
        (node_kind_is(kind, "const") || node_kind_is(kind, "let")) &&
        (node_kind_is(left, "array_pattern") || node_kind_is(left, "object_pattern")) &&
        ts_node_descendant_count(left) <= 128 && !ts_node_has_error(node)) {
        ctx->lexical_loop = &loop;
    }
    process_children(ctx, node);
    ctx->lexical_loop = loop.outer;
}

static void process_node(TSLSPContext *ctx, TSNode node) {
    if (!ctx || ts_node_is_null(node))
        return;
    const char *kind = ts_node_type(node);

    if (strcmp(kind, "catch_clause") == 0) {
        CBMScope *saved = ctx->current_scope;
        ctx->current_scope = cbm_scope_push(ctx->arena, saved);
        if (ctx->current_scope == saved) {
            if (ctx->collecting_callback_facts && ctx->callback_facts)
                ctx->callback_facts->truncated = true;
            return;
        }
        bind_parameter(ctx, ts_node_child_by_field_name(node, "parameter",
                                                       TS_LSP_FIELD_LEN("parameter")));
        process_node(ctx, ts_node_child_by_field_name(node, "body", TS_LSP_FIELD_LEN("body")));
        ctx->current_scope = saved;
        return;
    }

    /* A nested statement block owns `let`/`const` declarations. Function-body
     * blocks are intentionally unwrapped by process_function_body(), so this
     * branch applies only to nested lexical blocks and cannot hide parameters. */
    if (strcmp(kind, "statement_block") == 0) {
        CBMScope *saved = ctx->current_scope;
        ctx->current_scope = cbm_scope_push(ctx->arena, saved);
        if (ctx->current_scope == saved && ctx->collecting_callback_facts && ctx->callback_facts)
            ctx->callback_facts->truncated = true;
        process_children(ctx, node);
        ctx->current_scope = saved;
        return;
    }

    // Scope-affecting statements bind first, then we recurse.
    ts_process_statement(ctx, node);

    if (ctx->collecting_callback_facts) {
        if (strcmp(kind, "assignment_expression") == 0 ||
            strcmp(kind, "augmented_assignment_expression") == 0) {
            ts_callback_propagate(ctx, ts_node_child_by_field_name(
                                           node, "left", TS_LSP_FIELD_LEN("left")),
                                   NULL, ctx->library_environment, 0);
            ts_callback_propagate(ctx, ts_node_child_by_field_name(
                                           node, "right", TS_LSP_FIELD_LEN("right")),
                                   NULL, ctx->library_environment, 0);
        } else if (strcmp(kind, "array") == 0 || strcmp(kind, "new_expression") == 0) {
            TSNode values = strcmp(kind, "new_expression") == 0
                                ? ts_node_child_by_field_name(node, "arguments",
                                                                 TS_LSP_FIELD_LEN("arguments"))
                                : node;
            uint32_t count = ts_node_named_child_count(values);
            for (uint32_t i = 0; i < count; i++)
                ts_callback_propagate(ctx, ts_node_named_child(values, i), NULL,
                                       ctx->library_environment, 0);
        } else if (strcmp(kind, "return_statement") == 0 ||
                   strcmp(kind, "throw_statement") == 0 || strcmp(kind, "pair") == 0 ||
                   strcmp(kind, "shorthand_property_identifier") == 0) {
            TSNode value = strcmp(kind, "pair") == 0
                               ? ts_node_child_by_field_name(node, "value", TS_LSP_FIELD_LEN("value"))
                           : strcmp(kind, "shorthand_property_identifier") == 0
                               ? node : ts_node_named_child(node, 0);
            TSNode body = ts_node_parent(node), factory = ts_node_parent(body);
            bool factory_return = strcmp(kind, "return_statement") == 0 &&
                                  (ts_callback_function(value) ||
                                   (node_kind_is(body, "statement_block") &&
                                    ts_callback_function(factory) &&
                                    !ts_node_is_null(ts_callback_return(ctx, factory))));
            if (!factory_return)
                ts_callback_propagate(ctx, value, NULL, ctx->library_environment, 0);
        }
    }

    if (strcmp(kind, "call_expression") == 0 && !ts_await_operator_call(node, ctx->source)) {
        ts_collect_call_context(ctx, node);
        resolve_call_at(ctx, node);
        resolve_value_references_at(ctx, node);

        // Contextual callback typing: when an arg is an arrow_function and the
        // corresponding param of the called function is itself a FUNC, propagate the
        // expected callback param types into the arrow's body before walking it.
        // Handle arg processing manually for this path to avoid double-walking via
        // default recurse below.
        do {
            TSNode fn_node =
                ts_node_child_by_field_name(node, "function", TS_LSP_FIELD_LEN("function"));
            if (ts_node_is_null(fn_node))
                break;
            TSNode args =
                ts_node_child_by_field_name(node, "arguments", TS_LSP_FIELD_LEN("arguments"));
            if (ts_node_is_null(args))
                break;
            const CBMType *fn_type = ts_signature_for_call(ctx, fn_node, args);
            const CBMCompilerSite *site = ts_compiler_site(ctx, node);
            bool has_signature = fn_type && fn_type->kind == CBM_TYPE_FUNC &&
                                 fn_type->data.func.param_types;
            if (!has_signature &&
                (!site || (site->proof_partial && !site->types_authoritative) ||
                 !site->contextual_param_count))
                break;

            // Process the function child for nested call resolution.
            process_node(ctx, fn_node);

            // param_types is NULL-terminated (no count field). Measure its
            // length so we never index past the terminator: a call may pass
            // more args than the function declares params (e.g. excess/variadic
            // args), and the extra args simply have no expected type. Indexing
            // param_types[i] by the raw arg count read out of bounds → garbage
            // CBMType* → crash on expected->kind.
            uint32_t param_count = 0;
            while (has_signature && fn_type->data.func.param_types[param_count])
                param_count++;

            uint32_t argc = ts_node_named_child_count(args);
            for (uint32_t i = 0; i < argc; i++) {
                TSNode arg = ts_node_named_child(args, i);
                if (ts_node_is_null(arg))
                    continue;
                const char *ak = ts_node_type(arg);
                const CBMType *expected =
                    (i < param_count)
                        ? ts_callback_callable(fn_type->data.func.param_types[i]) : NULL;
                const CBMCompilerContextParams *compiler_parameters =
                    ts_compiler_callback(site, i);
                expected = ts_compiler_callback_type(ctx, compiler_parameters, expected);
                if ((strcmp(ak, "arrow_function") == 0 || strcmp(ak, "function_expression") == 0) &&
                    expected && expected->kind == CBM_TYPE_FUNC) {
                    process_callback_arrow(ctx, arg, expected,
                                             ts_callback_environment(ctx, fn_node, i),
                                             compiler_parameters);
                } else {
                    process_node(ctx, arg);
                }
            }
            return; // Skip default recurse since we processed children manually.
        } while (0);
    }

    if (strcmp(kind, "new_expression") == 0)
        resolve_node_constructor_at(ctx, node);

    // JSX element resolution (TSX / JSX modes).
    if (ctx->jsx_mode &&
        (strcmp(kind, "jsx_element") == 0 || strcmp(kind, "jsx_self_closing_element") == 0)) {
        resolve_jsx_element(ctx, node);
    }

    // Switch-statement narrowing: `switch (x.kind) { case 'foo': ... }` — narrow x
    // to the union member whose discriminant property matches the case literal.
    if (strcmp(kind, "switch_statement") == 0) {
        TSNode value = ts_node_child_by_field_name(node, "value", TS_LSP_FIELD_LEN("value"));
        TSNode body = ts_node_child_by_field_name(node, "body", TS_LSP_FIELD_LEN("body"));
        // Walk the value expression so any nested calls resolve.
        if (!ts_node_is_null(value))
            process_node(ctx, value);

        // Identify discriminant: switch on `x.kind` member_expression.
        const char *disc_var = NULL;
        const char *disc_prop = NULL;
        const CBMType *var_union = NULL;
        if (!ts_node_is_null(value)) {
            // Strip parens.
            TSNode v = value;
            while (!ts_node_is_null(v) &&
                   strcmp(ts_node_type(v), "parenthesized_expression") == 0) {
                v = ts_node_named_child(v, 0);
            }
            if (!ts_node_is_null(v) && strcmp(ts_node_type(v), "member_expression") == 0) {
                TSNode obj = ts_node_child_by_field_name(v, "object", TS_LSP_FIELD_LEN("object"));
                TSNode prop =
                    ts_node_child_by_field_name(v, "property", TS_LSP_FIELD_LEN("property"));
                if (!ts_node_is_null(obj) && !ts_node_is_null(prop) &&
                    strcmp(ts_node_type(obj), "identifier") == 0) {
                    disc_var = node_text(ctx, obj);
                    disc_prop = node_text(ctx, prop);
                    if (disc_var) {
                        const CBMType *t = cbm_scope_lookup(ctx->current_scope, disc_var);
                        if (t && t->kind == CBM_TYPE_UNION)
                            var_union = t;
                    }
                }
            }
        }

        // Walk each switch_case in the body; narrow x in each case's scope.
        if (!ts_node_is_null(body)) {
            uint32_t bnc = ts_node_named_child_count(body);
            for (uint32_t i = 0; i < bnc; i++) {
                TSNode case_node = ts_node_named_child(body, i);
                if (ts_node_is_null(case_node))
                    continue;
                const char *ck = ts_node_type(case_node);
                if (strcmp(ck, "switch_case") != 0 && strcmp(ck, "switch_default") != 0) {
                    process_node(ctx, case_node);
                    continue;
                }

                // Find this case's literal value.
                const CBMType *narrowed = NULL;
                if (var_union && disc_prop && strcmp(ck, "switch_case") == 0) {
                    TSNode case_value =
                        ts_node_child_by_field_name(case_node, "value", TS_LSP_FIELD_LEN("value"));
                    if (!ts_node_is_null(case_value) &&
                        strcmp(ts_node_type(case_value), "string") == 0) {
                        char *lit = node_text(ctx, case_value);
                        if (lit) {
                            size_t ll = strlen(lit);
                            if (ll >= 2 && (lit[0] == '"' || lit[0] == '\'') &&
                                lit[ll - 1] == lit[0]) {
                                lit[ll - 1] = '\0';
                                lit++;
                            }
                            // Match member with matching discriminant field literal.
                            for (int mi = 0; mi < var_union->data.union_type.count; mi++) {
                                const CBMType *m = var_union->data.union_type.members[mi];
                                if (!m || m->kind != CBM_TYPE_NAMED)
                                    continue;
                                const CBMRegisteredType *rt = cbm_registry_lookup_type(
                                    ctx->registry, m->data.named.qualified_name);
                                if (!rt || !rt->field_names || !rt->field_types)
                                    continue;
                                for (int fj = 0; rt->field_names[fj]; fj++) {
                                    if (strcmp(rt->field_names[fj], disc_prop) != 0)
                                        continue;
                                    const CBMType *ft = rt->field_types[fj];
                                    if (!ft)
                                        continue;
                                    if (ft->kind == CBM_TYPE_TS_LITERAL &&
                                        ft->data.literal_ts.value &&
                                        strcmp(ft->data.literal_ts.value, lit) == 0) {
                                        narrowed = m;
                                        break;
                                    }
                                    if (ft->kind == CBM_TYPE_NAMED &&
                                        ft->data.named.qualified_name) {
                                        const char *qn = ft->data.named.qualified_name;
                                        size_t qnl = strlen(qn);
                                        if (qnl >= 2 && (qn[0] == '\'' || qn[0] == '"') &&
                                            qn[qnl - 1] == qn[0] &&
                                            strncmp(qn + 1, lit, qnl - 2) == 0 &&
                                            strlen(lit) == qnl - 2) {
                                            narrowed = m;
                                            break;
                                        }
                                    }
                                }
                                if (narrowed)
                                    break;
                            }
                        }
                    }
                }

                // Walk case body with narrowed scope if applicable.
                CBMScope *saved = ctx->current_scope;
                if (narrowed && disc_var) {
                    ctx->current_scope = cbm_scope_push(ctx->arena, saved);
                    cbm_scope_bind(ctx->current_scope, disc_var, narrowed);
                }
                // case_node's children include the value and the case body.
                uint32_t cnc = ts_node_child_count(case_node);
                for (uint32_t j = 0; j < cnc; j++) {
                    process_node(ctx, ts_node_child(case_node, j));
                }
                ctx->current_scope = saved;
            }
        }
        return;
    }

    // Flow-sensitive narrowing for `if (...) { consequence } else { alternative }`.
    // Recognises `x instanceof T`, `typeof x === 'string'`, and `x.kind === 'lit'`
    // (discriminated union). Narrowed binding is pushed into a child scope for the
    // matching branch; the other branch sees the original type.
    if (strcmp(kind, "if_statement") == 0) {
        TSNode condition =
            ts_node_child_by_field_name(node, "condition", TS_LSP_FIELD_LEN("condition"));
        TSNode consequence =
            ts_node_child_by_field_name(node, "consequence", TS_LSP_FIELD_LEN("consequence"));
        TSNode alt =
            ts_node_child_by_field_name(node, "alternative", TS_LSP_FIELD_LEN("alternative"));

        // Walk the condition itself so any nested calls there resolve too.
        if (!ts_node_is_null(condition))
            process_node(ctx, condition);

        // 1. Try simple narrowing (instanceof, typeof).
        const char *nv = NULL;
        const CBMType *nt = NULL;
        bool inverted = false;
        bool ok = extract_narrowing(ctx, condition, &nv, &nt, &inverted);

        // 2. Try discriminated-union narrowing if simple narrowing didn't apply.
        if (!ok) {
            const char *dv = NULL;
            const CBMType *dt = narrow_discriminated_union(ctx, condition, &dv);
            if (dv && dt) {
                nv = dv;
                nt = dt;
                inverted = false;
                ok = true;
            }
        }

        // Walk consequence with narrowed binding (for the truthy branch unless inverted).
        if (!ts_node_is_null(consequence)) {
            if (ok && nv && nt && !inverted) {
                CBMScope *saved = ctx->current_scope;
                ctx->current_scope = cbm_scope_push(ctx->arena, saved);
                cbm_scope_bind(ctx->current_scope, nv, nt);
                process_node(ctx, consequence);
                ctx->current_scope = saved;
            } else {
                process_node(ctx, consequence);
            }
        }

        // Walk alternative with negated narrowing for typeof case (instanceof+union
        // narrowing inverse is harder — skip).
        if (!ts_node_is_null(alt)) {
            if (ok && nv && nt && inverted) {
                CBMScope *saved = ctx->current_scope;
                ctx->current_scope = cbm_scope_push(ctx->arena, saved);
                cbm_scope_bind(ctx->current_scope, nv, nt);
                process_node(ctx, alt);
                ctx->current_scope = saved;
            } else {
                process_node(ctx, alt);
            }
        }

        return; // Skip default recurse.
    }

    // Function-introducing nodes get their own scope + enclosing_func_qn handling.
    if (strcmp(kind, "function_declaration") == 0 || strcmp(kind, "method_definition") == 0 ||
        strcmp(kind, "function_expression") == 0 || strcmp(kind, "arrow_function") == 0 ||
        strcmp(kind, "method_signature") == 0) {
        CBMLanguage lang = ctx->js_mode ? CBM_LANG_JAVASCRIPT : CBM_LANG_TYPESCRIPT;
        TSNode name_node = cbm_resolve_func_name(node, lang);
        const char *name = ts_node_is_null(name_node)
                               ? NULL
                               : cbm_func_name_node_text(ctx->arena, name_node, ctx->source, lang);
        const char *base =
            ctx->enclosing_class_qn ? ctx->enclosing_class_qn : ts_caller_scope(ctx);
        const char *qn = cbm_js_object_owner(&ctx->js_object_owners, name_node);
        if (!qn)
            qn = name && name[0] && base ? cbm_arena_sprintf(ctx->arena, "%s.%s", base, name)
                                        : ctx->enclosing_func_qn;
        process_function_body(ctx, node, qn, NULL);
        return;
    }

    if (strcmp(kind, "internal_module") == 0) {
        TSNode name = ts_node_child_by_field_name(node, "name", TS_LSP_FIELD_LEN("name"));
        const char *saved_module_qn = ctx->module_qn;
        const char *saved_caller_scope_qn = ctx->caller_scope_qn;
        if (!ts_node_is_null(name) && saved_module_qn) {
            char *namespace_name = node_text(ctx, name);
            if (namespace_name && namespace_name[0]) {
                ctx->module_qn =
                    cbm_arena_sprintf(ctx->arena, "%s.%s", saved_module_qn, namespace_name);
                if (saved_caller_scope_qn) {
                    ctx->caller_scope_qn = cbm_arena_sprintf(ctx->arena, "%s.%s",
                                                             saved_caller_scope_qn, namespace_name);
                }
            }
        }
        TSNode body = ts_node_child_by_field_name(node, "body", TS_LSP_FIELD_LEN("body"));
        if (!ts_node_is_null(body)) {
            uint32_t count = ts_node_named_child_count(body);
            for (uint32_t i = 0; i < count; i++)
                process_namespace_member(ctx, ts_node_named_child(body, i));
        }
        ctx->module_qn = saved_module_qn;
        ctx->caller_scope_qn = saved_caller_scope_qn;
        return;
    }

    // Class / interface declarations are walked by the registry pass; here we just dive
    // into method_definition bodies for inner call resolution.
    if (strcmp(kind, "class_declaration") == 0) {
        // Keep the module prefix for `this` lookup, but use the definition's
        // prefix for method callers: only the former keeps a nested index stem.
        TSNode name = ts_node_child_by_field_name(node, "name", TS_LSP_FIELD_LEN("name"));
        const char *cn = ts_node_is_null(name) ? NULL : node_text(ctx, name);
        TSNode body = ts_node_child_by_field_name(node, "body", TS_LSP_FIELD_LEN("body"));
        if (!ts_node_is_null(body) && cn && ctx->module_qn) {
            const char *class_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, cn);
            uint32_t nc = ts_node_named_child_count(body);
            for (uint32_t i = 0; i < nc; i++) {
                TSNode m = ts_node_named_child(body, i);
                if (!node_kind_is(m, "method_definition"))
                    continue;
                TSNode mname = ts_node_child_by_field_name(m, "name", TS_LSP_FIELD_LEN("name"));
                if (ts_node_is_null(mname))
                    continue;
                char *mn = node_text(ctx, mname);
                if (!mn)
                    continue;
                const char *mqn =
                    cbm_arena_sprintf(ctx->arena, "%s.%s.%s", ts_caller_scope(ctx), cn, mn);
                process_function_body(ctx, m, mqn, class_qn);
            }
        }
        return;
    }

    // Default: recurse into children via a cursor (O(n)). ts_node_child(node,i)
    // is O(i) in tree-sitter → O(n²) when `node` is a wide block/root.
    if (ctx->js_mode && strcmp(kind, "for_in_statement") == 0)
        process_for_in(ctx, node);
    else
        process_children(ctx, node);
}

/* A named ESM import binds independently of function-body declarations. */
static bool ts_exact_node_path_join(TSLSPContext *ctx, const char *local_name) {
    const char *module = ts_import_module_for_local(ctx, local_name, NULL);
    if (!module || strcmp(module, "node:path") != 0)
        return false;
    int imports = 0;
    bool named_join = false;
    uint32_t count = ts_node_named_child_count(ctx->file_root);
    for (uint32_t i = 0; i < count && imports < 2; i++) {
        TSNode statement = ts_node_named_child(ctx->file_root, i);
        if (!node_kind_is(statement, "import_statement"))
            continue;
        TSNode clause = find_first_kind(statement, "import_clause");
        if (!ts_node_is_null(clause) &&
            memchr(ctx->source + ts_node_start_byte(clause), '\\',
                   ts_node_end_byte(clause) - ts_node_start_byte(clause)))
            return false;
        imports += ts_import_local_occurrences(ctx, clause, local_name);
        TSNode source = ts_node_child_by_field_name(statement, "source", TS_LSP_FIELD_LEN("source"));
        if (!ts_source_is(ctx, source, "'node:path'") && !ts_source_is(ctx, source, "\"node:path\""))
            continue;
        TSNode named = find_first_kind(clause, "named_imports");
        if (ts_node_is_null(named))
            continue;
        for (uint32_t j = 0; j < ts_node_named_child_count(named); j++) {
            TSNode spec = ts_node_named_child(named, j);
            if (!node_kind_is(spec, "import_specifier"))
                continue;
            TSNode exported = ts_node_child_by_field_name(spec, "name", TS_LSP_FIELD_LEN("name"));
            TSNode alias = ts_node_child_by_field_name(spec, "alias", TS_LSP_FIELD_LEN("alias"));
            TSNode local = ts_node_is_null(alias) ? exported : alias;
            if (ts_source_is(ctx, exported, "join") && ts_source_is(ctx, local, local_name))
                named_join = true;
        }
    }
    return imports == 1 && named_join;
}

static void resolve_node_path_parameter_defaults(TSLSPContext *ctx, TSNode function, TSNode params) {
    if (!ctx->js_mode || !ctx->resolved_calls || ctx->isolated_page_context ||
        ts_node_is_null(params) || ts_node_has_error(ctx->file_root) ||
        !node_kind_is(function, "function_declaration"))
        return;
    TSNode parent = ts_node_parent(function);
    if (node_kind_is(parent, "export_statement"))
        parent = ts_node_parent(parent);
    if (!ts_node_eq(parent, ctx->file_root))
        return;

    uint32_t count = ts_node_named_child_count(params);
    for (uint32_t i = 0; i < count; i++) {
        TSNode param = ts_node_named_child(params, i);
        if (!node_kind_is(param, "assignment_pattern") ||
            !node_kind_is(ts_node_child_by_field_name(param, "left", TS_LSP_FIELD_LEN("left")),
                          "identifier"))
            continue;
        TSNode value = ts_node_child_by_field_name(param, "right", TS_LSP_FIELD_LEN("right"));
        if (!node_kind_is(value, "call_expression") ||
            !ts_node_is_null(ts_node_child_by_field_name(value, "optional_chain",
                                                        TS_LSP_FIELD_LEN("optional_chain"))))
            continue;
        TSNode callee = ts_node_child_by_field_name(value, "function", TS_LSP_FIELD_LEN("function"));
        const char *name = node_kind_is(callee, "identifier") ? node_text(ctx, callee) : NULL;
        if (!name || !ts_exact_node_path_join(ctx, name))
            continue;

        // Every parameter binding shadows the import, including before initialization.
        bool shadowed = ts_scope_has_binding(ctx->current_scope, name);
        for (uint32_t j = 0; j < count && !shadowed; j++)
            shadowed = ts_pattern_may_shadow(ctx, ts_node_named_child(params, j), name, 0, true, false);
        ts_emit_unresolved_call_at(ctx, name, shadowed ? "dynamic_callable_target_unknown"
                                                      : "external_symbol_not_indexed", value);
    }
}

/* Issue #3515: what a file passes for the plain parameters of its top-level
 * functions, `headings(["title", "date"])`: one entry per function name, noted in
 * one walk over the file. Only what the array itself shows counts, strings,
 * numbers and booleans. An element that names something means what it means in the
 * calling function, and its type is that function's to find (ts_eval_expr_type
 * remembers one type per node). A function that is named other than in a direct
 * call, or whose callers disagree, tells nothing. */
typedef struct {
    const void *func; /* TSNode.id of the declaration */
    const void *name; /* and of its name */
    uint32_t params;
    const CBMType **types; /* per parameter; NULL: no call yet, unknown: no answer */
} TsLiteralArgs;

/* No answer for the parameters from `from` on. */
static void ts_literal_args_unknown(TsLiteralArgs *a, uint32_t from) {
    for (uint32_t i = from; i < a->params; i++)
        a->types[i] = cbm_type_unknown();
}

/* The type a literal of this kind has, or NULL for anything else. */
static const char *ts_literal_type_name(const char *kind) {
    if (strcmp(kind, "string") == 0 || strcmp(kind, "template_string") == 0)
        return "string";
    if (strcmp(kind, "number") == 0)
        return "number";
    if (strcmp(kind, "true") == 0 || strcmp(kind, "false") == 0)
        return "boolean";
    return NULL;
}

/* Array<string>, Array<number> or Array<boolean> for an array of such literals. */
static const CBMType *ts_literal_array_type(TSLSPContext *ctx, TSNode array) {
    const char *element = NULL;
    bool one = node_kind_is(array, "array");
    TSTreeCursor cursor = ts_tree_cursor_new(array);
    for (bool more = one && ts_tree_cursor_goto_first_child(&cursor); one && more;
         more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        TSNode child = ts_tree_cursor_current_node(&cursor);
        CBM_LSP_WORK(1);
        if (!ts_node_is_named(child) || node_kind_is(child, "comment"))
            continue;
        const char *type = ts_literal_type_name(ts_node_type(child));
        one = type && (!element || strcmp(element, type) == 0);
        element = type;
    }
    ts_tree_cursor_delete(&cursor);
    if (!one || !element)
        return cbm_type_unknown();
    const CBMType *args[2] = {cbm_type_builtin(ctx->arena, element), NULL};
    return cbm_type_template(ctx->arena, "Array", args, 1);
}

/* Note what one direct call passes. */
static void ts_literal_args_call(TSLSPContext *ctx, TsLiteralArgs *a, TSNode arguments) {
    uint32_t at = 0;
    TSTreeCursor cursor = ts_tree_cursor_new(arguments);
    bool more = node_kind_is(arguments, "arguments") && ts_tree_cursor_goto_first_child(&cursor);
    for (; more && at < a->params; more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        TSNode arg = ts_tree_cursor_current_node(&cursor);
        if (!ts_node_is_named(arg) || node_kind_is(arg, "comment"))
            continue;
        if (node_kind_is(arg, "spread_element"))
            break;
        const CBMType *type = ts_literal_array_type(ctx, arg);
        const CBMType *was = a->types[at];
        a->types[at++] = !was || (!cbm_type_is_unknown(was) && cbm_type_equal(was, type))
                             ? type
                             : cbm_type_unknown();
    }
    ts_tree_cursor_delete(&cursor);
    ts_literal_args_unknown(a, at);
}

/* The entry of the function that `name` spells, or NULL. */
static TsLiteralArgs *ts_literal_args_of(TSLSPContext *ctx, const CBMHashTable *all, TSNode name) {
    char text[CBM_SZ_128];
    uint32_t start = ts_node_start_byte(name);
    uint32_t len = ts_node_end_byte(name) - start;
    if (len >= sizeof(text)) {
        const char *longer = node_text(ctx, name);
        return longer ? cbm_ht_get(all, longer) : NULL;
    }
    memcpy(text, ctx->source + start, len);
    text[len] = '\0';
    return cbm_ht_get(all, text);
}

/* Add the top-level function `func` to `*all` when it has a plain parameter: a
 * bare name, as only JavaScript has it. */
static void ts_literal_args_add(TSLSPContext *ctx, CBMHashTable **all, TSNode func) {
    TSNode name = ts_node_child_by_field_name(func, "name", TS_LSP_FIELD_LEN("name"));
    TSNode params = ts_node_child_by_field_name(func, "parameters", TS_LSP_FIELD_LEN("parameters"));
    if (ts_node_is_null(name) || ts_node_is_null(params))
        return;
    uint32_t count = ts_node_named_child_count(params);
    bool plain = false;
    for (uint32_t i = 0; i < count && !plain; i++)
        plain = node_kind_is(ts_node_named_child(params, i), "identifier");
    const char *text = plain ? node_text(ctx, name) : NULL;
    TsLiteralArgs *a = text ? cbm_arena_alloc(ctx->arena, sizeof(*a)) : NULL;
    const CBMType **types = a ? cbm_arena_alloc(ctx->arena, count * sizeof(*types)) : NULL;
    if (!types)
        return;
    memset(types, 0, count * sizeof(*types));
    *a = (TsLiteralArgs){.func = func.id, .name = name.id, .params = count, .types = types};
    *all = *all ? *all : cbm_ht_create(0);
    /* Of two functions with one name the later one stays, and the name of the
     * other is a mention that ends it (ts_literal_args_note). */
    cbm_ht_set(*all, text, a);
}

/* The entries of the file, or NULL when no function has a plain parameter. */
static CBMHashTable *ts_literal_args_note(TSLSPContext *ctx, TSNode root, const TSNode *kids,
                                          uint32_t count) {
    CBMHashTable *all = NULL;
    for (uint32_t i = 0; i < count; i++) {
        if (node_kind_is(kids[i], "function_declaration"))
            ts_literal_args_add(ctx, &all, kids[i]);
    }
    if (!all)
        return NULL;
    const void *callee = NULL; /* the name in the call that was noted last */
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    for (bool more = true; more;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const char *kind = ts_node_type(node);
        CBM_LSP_WORK(1);
        if (strcmp(kind, "call_expression") == 0) {
            TSNode fn = ts_node_child_by_field_name(node, "function", TS_LSP_FIELD_LEN("function"));
            TsLiteralArgs *a =
                node_kind_is(fn, "identifier") ? ts_literal_args_of(ctx, all, fn) : NULL;
            if (a) {
                callee = fn.id;
                ts_literal_args_call(
                    ctx, a,
                    ts_node_child_by_field_name(node, "arguments", TS_LSP_FIELD_LEN("arguments")));
            }
        } else if (node.id != callee &&
                   (strcmp(kind, "identifier") == 0 ||
                    strcmp(kind, "shorthand_property_identifier") == 0 ||
                    strcmp(kind, "shorthand_property_identifier_pattern") == 0)) {
            TsLiteralArgs *a = ts_literal_args_of(ctx, all, node);
            if (a && a->name != node.id)
                ts_literal_args_unknown(a, 0);
        }
        more = ts_tree_cursor_goto_first_child(&cursor);
        while (!more) {
            more = ts_tree_cursor_goto_next_sibling(&cursor);
            if (!more && !ts_tree_cursor_goto_parent(&cursor))
                break;
        }
    }
    ts_tree_cursor_delete(&cursor);
    return all;
}

/* What the file passes for parameter `at` of `func`: a known type, or NULL. */
static const CBMType *ts_literal_arg_type(TSLSPContext *ctx, TSNode func, uint32_t at) {
    TSNode name = ts_node_child_by_field_name(func, "name", TS_LSP_FIELD_LEN("name"));
    const TsLiteralArgs *a = ctx->literal_args && !ts_node_is_null(name)
                                 ? ts_literal_args_of(ctx, ctx->literal_args, name)
                                 : NULL;
    const CBMType *type = a && a->func == func.id && at < a->params ? a->types[at] : NULL;
    return type && !cbm_type_is_unknown(type) ? type : NULL;
}

static void process_function_body(TSLSPContext *ctx, TSNode func_node, const char *func_qn,
                                  const char *class_qn) {
    if (ts_node_is_null(func_node))
        return;
    CBMScope *saved_scope = ctx->current_scope;
    const char *saved_func = ctx->enclosing_func_qn;
    const char *saved_class = ctx->enclosing_class_qn;
    unsigned saved_environment = ctx->library_environment;
    bool saved_isolated = ctx->isolated_page_context;
    bool saved_page_fetch_blocked = ctx->page_fetch_blocked;
    struct TsEvalMemo *saved_memo = ctx->eval_memo;
    const TSLibCallbackFact *fact = ts_callback_fact(ctx, func_node);
    bool isolate = fact && fact->environment == 2 && saved_environment != 2;

    ctx->current_scope = cbm_scope_push(ctx->arena, isolate ? NULL : saved_scope);
    if (ctx->current_scope == (isolate ? NULL : saved_scope) &&
        ctx->collecting_callback_facts && ctx->callback_facts)
        ctx->callback_facts->truncated = true;
    ctx->enclosing_func_qn = func_qn;
    ctx->enclosing_class_qn = isolate ? NULL : class_qn ? class_qn : saved_class;
    ctx->library_environment = fact ? fact->environment : saved_environment;
    ctx->isolated_page_context = saved_isolated || isolate;
    if (isolate)
        ctx->page_fetch_blocked = ts_page_fetch_blocked(ctx, func_node);
    ctx->eval_memo = NULL;

    if (class_qn) {
        // Bind `this` to the class type for member resolution within methods.
        cbm_scope_bind(ctx->current_scope, "this", cbm_type_named(ctx->arena, class_qn));
    }

    TSNode params =
        ts_node_child_by_field_name(func_node, "parameters", TS_LSP_FIELD_LEN("parameters"));
    if (!ts_node_is_null(params)) {
        uint32_t nc = ts_node_named_child_count(params);
        for (uint32_t i = 0; i < nc; i++)
            bind_parameter(ctx, ts_node_named_child(params, i));

        // JSDoc / signature-derived param-type fallback: if bind_parameter left a
        // param bound to UNKNOWN (no inline TS annotation), use the registered func's
        // signature param_types[i] (which apply_jsdoc_signatures may have populated).
        if (func_qn) {
            const CBMRegisteredFunc *rf = cbm_registry_lookup_func(ctx->registry, func_qn);
            if (rf && rf->signature && rf->signature->kind == CBM_TYPE_FUNC &&
                rf->signature->data.func.param_names && rf->signature->data.func.param_types) {
                for (int i = 0; rf->signature->data.func.param_names[i] &&
                                rf->signature->data.func.param_types[i];
                     i++) {
                    const char *pname = rf->signature->data.func.param_names[i];
                    const CBMType *ptype = rf->signature->data.func.param_types[i];
                    if (cbm_type_is_unknown(ptype))
                        continue;
                    const CBMType *existing = cbm_scope_lookup(ctx->current_scope, pname);
                    if (existing && !cbm_type_is_unknown(existing))
                        continue;
                    cbm_scope_bind(ctx->current_scope, pname, ptype);
                }
            }
        }

        // Still-unknown plain identifier params: what the calls in this file pass.
        uint32_t at = 0;
        for (uint32_t i = 0; ctx->literal_args && i < nc; i++) {
            TSNode p = ts_node_named_child(params, i);
            if (node_kind_is(p, "comment"))
                continue;
            const CBMType *passed =
                node_kind_is(p, "identifier") ? ts_literal_arg_type(ctx, func_node, at) : NULL;
            at++;
            char *pn = passed ? node_text(ctx, p) : NULL;
            const CBMType *cur = pn ? cbm_scope_lookup(ctx->current_scope, pn) : NULL;
            if (pn && (!cur || cbm_type_is_unknown(cur)))
                cbm_scope_bind(ctx->current_scope, pn, passed);
        }
    } else {
        TSNode param =
            ts_node_child_by_field_name(func_node, "parameter", TS_LSP_FIELD_LEN("parameter"));
        if (!ts_node_is_null(param))
            bind_parameter(ctx, param);
    }
    if (fact)
        ts_bind_callback_parameters(ctx, func_node, fact->expected);
    ts_callback_bind_arguments(ctx, func_node);

    resolve_node_path_parameter_defaults(ctx, func_node, params);

    TSNode body = ts_node_child_by_field_name(func_node, "body", TS_LSP_FIELD_LEN("body"));
    if (!ts_node_is_null(body)) {
        // statement_block: walk every child statement. Expression body (concise
        // arrow): walk the expression directly — process_node on that handles
        // call_expression resolution.
        if (strcmp(ts_node_type(body), "statement_block") == 0) {
            if (ctx->current_scope != saved_scope)
                ts_bind_split_hoisted(ctx, func_node, body);
            TSTreeCursor cursor = ts_tree_cursor_new(body);
            if (ts_tree_cursor_goto_first_child(&cursor)) {
                do {
                    process_node(ctx, ts_tree_cursor_current_node(&cursor));
                } while (ts_tree_cursor_goto_next_sibling(&cursor));
            }
            ts_tree_cursor_delete(&cursor);
        } else {
            if (ctx->collecting_callback_facts && !ts_callback_function(body))
                ts_callback_propagate(ctx, body, NULL, ctx->library_environment, 0);
            process_node(ctx, body);
        }
    }

    ctx->enclosing_class_qn = saved_class;
    ctx->enclosing_func_qn = saved_func;
    ctx->current_scope = saved_scope;
    ctx->library_environment = saved_environment;
    ctx->isolated_page_context = saved_isolated;
    ctx->page_fetch_blocked = saved_page_fetch_blocked;
    ctx->eval_memo = saved_memo;
}

static void process_top_level_initializers(TSLSPContext *ctx, TSNode declaration) {
    if (!ctx || ts_node_is_null(declaration) || !ctx->module_qn)
        return;

    uint32_t count = ts_node_named_child_count(declaration);
    for (uint32_t i = 0; i < count; i++) {
        TSNode declarator = ts_node_named_child(declaration, i);
        if (!node_kind_is(declarator, "variable_declarator"))
            continue;

        TSNode name = ts_node_child_by_field_name(declarator, "name", TS_LSP_FIELD_LEN("name"));
        TSNode value = ts_node_child_by_field_name(declarator, "value", TS_LSP_FIELD_LEN("value"));
        if (ts_node_is_null(value))
            continue;
        if (node_kind_is(name, "identifier") &&
            (node_kind_is(value, "arrow_function") || node_kind_is(value, "function_expression"))) {
            char *function_name = node_text(ctx, name);
            if (function_name) {
                const char *function_qn =
                    cbm_arena_sprintf(ctx->arena, "%s.%s", ts_caller_scope(ctx), function_name);
                process_function_body(ctx, value, function_qn, NULL);
            }
            continue;
        }
        const char *saved_func = ctx->enclosing_func_qn;
        ctx->enclosing_func_qn = ctx->module_qn;
        process_node(ctx, value);
        ctx->enclosing_func_qn = saved_func;
    }
}

static void ts_record_alias_blocker(TSLSPContext *ctx, TSNode target, bool actual_write,
                                     bool registry_only, const CBMScope *module_names) {
    if (!ctx->written_functions || ts_node_is_null(target))
        return;
    if (node_kind_is(target, "identifier") || node_kind_is(target, "type_identifier") ||
        node_kind_is(target, "shorthand_property_identifier_pattern")) {
        char *name = node_text(ctx, target);
        const char *qn = registry_only && name && ctx->module_qn
                             ? cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, name)
                             : NULL;
        if (!name || (registry_only && !qn) ||
            ((!registry_only || cbm_scope_contains(module_names, name) ||
              cbm_scope_contains(ctx->node_constructor_imports, name) ||
              cbm_registry_lookup_func(ctx->registry, qn)) &&
             !cbm_scope_bind_checked(actual_write ? ctx->written_functions->parent
                                                  : ctx->written_functions,
                                     name, cbm_type_unknown())))
            ctx->written_functions = NULL;
        return;
    }
    if (node_kind_is(target, "pair_pattern") || node_kind_is(target, "assignment_pattern") ||
        node_kind_is(target, "object_assignment_pattern")) {
        const char *field = node_kind_is(target, "pair_pattern") ? "value" : "left";
        ts_record_alias_blocker(ctx, ts_node_child_by_field_name(target, field,
                                                                (uint32_t)strlen(field)),
                                 actual_write, registry_only, module_names);
        return;
    }
    if (node_kind_is(target, "array_pattern") || node_kind_is(target, "object_pattern") ||
        node_kind_is(target, "rest_pattern") || node_kind_is(target, "parenthesized_expression")) {
        uint32_t count = ts_node_named_child_count(target);
        for (uint32_t i = 0; i < count; i++)
            ts_record_alias_blocker(ctx, ts_node_named_child(target, i), actual_write,
                                     registry_only, module_names);
    }
}

static bool ts_collect_module_alias_names(TSLSPContext *ctx, TSNode declaration,
                                           CBMScope *module_names) {
    if (node_kind_is(declaration, "function_declaration")) {
        TSNode name =
            ts_node_child_by_field_name(declaration, "name", TS_LSP_FIELD_LEN("name"));
        char *text = node_text(ctx, name);
        return text && cbm_scope_bind_checked(module_names, text, cbm_type_unknown());
    }
    bool exported = node_kind_is(declaration, "export_statement");
    if (!exported && !node_kind_is(declaration, "lexical_declaration") &&
        !node_kind_is(declaration, "variable_declaration"))
        return true;
    bool ok = true;
    TSTreeCursor cursor = ts_tree_cursor_new(declaration);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        do {
            TSNode child = ts_tree_cursor_current_node(&cursor);
            if (exported) {
                ok = ts_collect_module_alias_names(ctx, child, module_names);
            } else if (node_kind_is(child, "variable_declarator")) {
                TSNode name =
                    ts_node_child_by_field_name(child, "name", TS_LSP_FIELD_LEN("name"));
                if (node_kind_is(name, "identifier")) {
                    char *text = node_text(ctx, name);
                    ok = text &&
                         cbm_scope_bind_checked(module_names, text, cbm_type_unknown());
                }
            }
            if (!ok)
                break;
        } while (ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
    return ok;
}

static bool ts_is_function_boundary(TSNode node) {
    return node_kind_is(node, "function_declaration") ||
           node_kind_is(node, "generator_function_declaration") ||
           node_kind_is(node, "function_expression") || node_kind_is(node, "generator_function") ||
           node_kind_is(node, "method_definition") || node_kind_is(node, "arrow_function");
}

static bool ts_commonjs_record_blocker(TSLSPContext *ctx, TSNode pattern, unsigned depth) {
    if (ts_node_is_null(pattern))
        return true;
    if (depth >= 64)
        return false;
    if (node_kind_is(pattern, "identifier") ||
        node_kind_is(pattern, "shorthand_property_identifier_pattern")) {
        const char *key = ts_source_is(ctx, pattern, "assert") ? "@node:assert" :
                          ts_source_is(ctx, pattern, "test") ? "@node:test" : NULL;
        return !key || cbm_scope_bind_checked(ctx->written_functions, key, cbm_type_unknown());
    }
    if (node_kind_is(pattern, "pair_pattern"))
        return ts_commonjs_record_blocker(ctx, ts_node_child_by_field_name(
                                                 pattern, "value", TS_LSP_FIELD_LEN("value")),
                                           depth + 1);
    if (node_kind_is(pattern, "assignment_pattern") ||
        node_kind_is(pattern, "object_assignment_pattern"))
        return ts_commonjs_record_blocker(ctx, ts_node_child_by_field_name(
                                                 pattern, "left", TS_LSP_FIELD_LEN("left")),
                                           depth + 1);
    if (node_kind_is(pattern, "array_pattern") || node_kind_is(pattern, "object_pattern") ||
        node_kind_is(pattern, "rest_pattern") || node_kind_is(pattern, "formal_parameters")) {
        for (uint32_t i = 0; i < ts_node_named_child_count(pattern); i++) {
            if (!ts_commonjs_record_blocker(ctx, ts_node_named_child(pattern, i), depth + 1))
                return false;
        }
    }
    return true;
}

static bool ts_commonjs_module_syntax(TSNode node, int function_depth) {
    if (node_kind_is(node, "import_statement") || node_kind_is(node, "export_statement"))
        return true;
    if (node_kind_is(node, "meta_property"))
        return node_kind_is(ts_node_child(node, 0), "import");
    if (!node_kind_is(node, "await_expression")) {
        if (!node_kind_is(node, "await"))
            return false;
        TSNode parent = ts_node_parent(node);
        if (!node_kind_is(parent, "for_in_statement") && !node_kind_is(parent, "using_declaration"))
            return false;
    }
    if (function_depth == 0)
        return true;
    // A method's computed name runs in the enclosing scope.
    for (TSNode child = node, parent = ts_node_parent(child); !ts_node_is_null(parent);
         child = parent, parent = ts_node_parent(parent)) {
        if (ts_is_function_boundary(parent) && !node_kind_is(child, "computed_property_name"))
            return false;
    }
    return true;
}

static bool ts_commonjs_collect_callable_blockers(TSLSPContext *ctx, TSNode node,
                                                 int function_depth) {
    if (node_kind_is(node, "with_statement") ||
        (node_kind_is(node, "identifier") && ts_source_is(ctx, node, "eval")) ||
        ts_commonjs_module_syntax(node, function_depth))
        return cbm_scope_bind_checked(ctx->written_functions, "@node:blocked", cbm_type_unknown());
    if (node_kind_is(node, "catch_clause"))
        return ts_commonjs_record_blocker(ctx, ts_node_child_by_field_name(
                                                 node, "parameter", TS_LSP_FIELD_LEN("parameter")), 0);
    if (node_kind_is(node, "for_in_statement"))
        return ts_commonjs_record_blocker(ctx, ts_node_child_by_field_name(
                                                 node, "left", TS_LSP_FIELD_LEN("left")), 0);
    if (ts_is_function_boundary(node)) {
        if (!ts_commonjs_record_blocker(ctx, ts_node_child_by_field_name(
                                                node, "parameter", TS_LSP_FIELD_LEN("parameter")), 0) ||
            !ts_commonjs_record_blocker(ctx, ts_node_child_by_field_name(
                                                node, "parameters", TS_LSP_FIELD_LEN("parameters")), 0))
            return false;
    }
    if ((node_kind_is(node, "variable_declarator") && !ts_commonjs_callable(ctx, node)) ||
        ts_is_function_boundary(node) || node_kind_is(node, "class") ||
        node_kind_is(node, "class_declaration"))
        return ts_commonjs_record_blocker(ctx, ts_node_child_by_field_name(
                                                 node, "name", TS_LSP_FIELD_LEN("name")), 0);
    return true;
}

static void ts_collect_written_functions(TSLSPContext *ctx, TSNode root) {
    /* shortcut: local writes and shadowing declarations also block same-name aliases
     * elsewhere; add binding identity if this limits recall. Direct calls keep their policy. */
    ctx->require_shadowed = true;
    ctx->file_root = root;
    ctx->js_closure_may_eval = false;
    ctx->commonjs_load_end = ts_leading_commonjs_loads(ctx, root, false);
    ctx->commonjs_process_load_end = 0;
    if (ctx->js_mode && ctx->source_len > 0 &&
        cbm_memmem(ctx->source, (size_t)ctx->source_len, "child_process", sizeof("child_process") - 1))
        ctx->commonjs_process_load_end = ts_leading_commonjs_loads(ctx, root, true);
    // Name fallback sees both frames; exact callback bindings consult only actual writes.
    CBMScope *writes = cbm_scope_push(ctx->arena, NULL);
    ctx->written_functions = writes ? cbm_scope_push(ctx->arena, writes) : NULL;
    if (!ctx->written_functions || ctx->written_functions == writes) {
        ctx->written_functions = NULL;
        return;
    }
    CBMScope *module_names = cbm_scope_push(ctx->arena, NULL);
    if (!module_names) {
        ctx->written_functions = NULL;
        return;
    }
    uint32_t child_count = 0;
    TSNode *children = collect_children(ctx->arena, root, &child_count);
    if (!children && (child_count || ts_node_child_count(root))) {
        ctx->written_functions = NULL;
        return;
    }
    for (uint32_t i = 0; i < child_count; i++) {
        if (!ts_collect_module_alias_names(ctx, children[i], module_names)) {
            ctx->written_functions = NULL;
            return;
        }
    }
    for (int i = 0; i < ctx->import_count; i++) {
        const char *name = ctx->import_local_names ? ctx->import_local_names[i] : NULL;
        if (name && !cbm_scope_bind_checked(module_names, name, cbm_type_unknown())) {
            ctx->written_functions = NULL;
            return;
        }
    }
    ctx->require_shadowed = cbm_scope_contains(module_names, "require");
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    int function_depth = 0;
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (ctx->node_constructor_imports && !ctx->node_constructor_escaped_binding &&
            (node_kind_is(node, "identifier") ||
             node_kind_is(node, "shorthand_property_identifier_pattern"))) {
            uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
            // The import and write tables compare raw identifier spellings.
            ctx->node_constructor_escaped_binding = memchr(ctx->source + start, '\\', end - start) != NULL;
        }
        if (ctx->js_mode && !ctx->js_closure_may_eval && ts_direct_eval_callee(ctx, node))
            ctx->js_closure_may_eval = true;
        if ((ctx->commonjs_load_end || ctx->commonjs_process_load_end) && ctx->written_functions &&
            !ts_commonjs_collect_callable_blockers(ctx, node, function_depth)) {
            ctx->commonjs_load_end = 0;
            ctx->commonjs_process_load_end = 0;
        }
        if ((ctx->commonjs_load_end || ctx->commonjs_process_load_end) &&
            (node_kind_is(node, "identifier") ||
             node_kind_is(node, "shorthand_property_identifier_pattern"))) {
            // A declaration or indirect reference can hide a change to the wrapper's loader.
            uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
            if (memchr(ctx->source + start, '\\', end - start)) {
                ctx->commonjs_load_end = 0;
                ctx->commonjs_process_load_end = 0;
            } else if (ts_source_is(ctx, node, "require")) {
                TSNode parent = ts_node_parent(node);
                TSNode callee =
                    ts_node_child_by_field_name(parent, "function", TS_LSP_FIELD_LEN("function"));
                if (!node_kind_is(parent, "call_expression") || !ts_node_eq(node, callee)) {
                    ctx->commonjs_load_end = 0;
                    ctx->commonjs_process_load_end = 0;
                }
            }
        }
        if (ts_is_function_boundary(node)) {
            if (function_depth > 0 &&
                (node_kind_is(node, "function_declaration") ||
                 node_kind_is(node, "generator_function_declaration")))
                ts_record_alias_blocker(ctx, ts_node_child_by_field_name(
                                                node, "name", TS_LSP_FIELD_LEN("name")), false,
                                         false, NULL);
            function_depth++;
        } else if (function_depth > 0 && node_kind_is(node, "variable_declarator") &&
                   node_kind_is(ts_node_parent(node), "variable_declaration")) {
            ts_record_alias_blocker(ctx, ts_node_child_by_field_name(
                                            node, "name", TS_LSP_FIELD_LEN("name")), false,
                                     false, NULL);
        } else if (function_depth > 0 &&
                   ((node_kind_is(node, "variable_declarator") &&
                     node_kind_is(ts_node_parent(node), "lexical_declaration")) ||
                    node_kind_is(node, "class_declaration"))) {
            ts_record_alias_blocker(ctx, ts_node_child_by_field_name(
                                            node, "name", TS_LSP_FIELD_LEN("name")), false, true,
                                     module_names);
        }
        if (node_kind_is(node, "assignment_expression") ||
            node_kind_is(node, "augmented_assignment_expression") ||
            node_kind_is(node, "for_in_statement") || node_kind_is(node, "for_of_statement")) {
            ts_record_alias_blocker(ctx, ts_node_child_by_field_name(
                                            node, "left", TS_LSP_FIELD_LEN("left")), true,
                                     false, NULL);
        } else if (node_kind_is(node, "update_expression")) {
            ts_record_alias_blocker(ctx, ts_node_child_by_field_name(
                                            node, "argument", TS_LSP_FIELD_LEN("argument")), true,
                                     false, NULL);
        }
        if (ts_tree_cursor_goto_first_child(&cursor))
            continue;
        for (;;) {
            if (ts_is_function_boundary(ts_tree_cursor_current_node(&cursor)))
                function_depth--;
            if (ts_tree_cursor_goto_next_sibling(&cursor))
                break;
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                ts_tree_cursor_delete(&cursor);
                return;
            }
        }
    }
}

static void ts_lsp_process_file_pass(TSLSPContext *ctx, TSNode root) {
    if (!ctx || ts_node_is_null(root))
        return;
    if (ctx->dts_mode)
        return;
    ctx->js_parameter_scan_nodes = 0;
    ctx->js_object_scan_nodes = 0;

    // Collect top-level children once (O(n)); both passes reuse the array.
    // See collect_children: indexing ts_node_child(root,i) here would be O(n²).
    uint32_t kn = 0;
    TSNode *kids = collect_children(ctx->arena, root, &kn);

    // Pass 1: bind module-level declarations into root scope.
    for (uint32_t i = 0; i < kn; i++) {
        TSNode child = kids[i];
        const char *kind = ts_node_type(child);
        if (strcmp(kind, "lexical_declaration") == 0 || strcmp(kind, "variable_declaration") == 0) {
            ts_process_statement(ctx, child);
        }
    }

    ctx->literal_args = ts_literal_args_note(ctx, root, kids, kn);

    // Pass 2: process functions, methods, and class bodies.
    for (uint32_t i = 0; i < kn; i++) {
        TSNode child = kids[i];
        const char *kind = ts_node_type(child);

        if (strcmp(kind, "lexical_declaration") == 0 || strcmp(kind, "variable_declaration") == 0) {
            process_top_level_initializers(ctx, child);
        } else if (strcmp(kind, "function_declaration") == 0) {
            TSNode name = ts_node_child_by_field_name(child, "name", TS_LSP_FIELD_LEN("name"));
            if (ts_node_is_null(name) || !ctx->module_qn)
                continue;
            char *fn = node_text(ctx, name);
            if (!fn)
                continue;
            const char *fqn = cbm_arena_sprintf(ctx->arena, "%s.%s", ts_caller_scope(ctx), fn);
            process_function_body(ctx, child, fqn, NULL);
        } else if (strcmp(kind, "class_declaration") == 0 || strcmp(kind, "internal_module") == 0) {
            process_node(ctx, child);
        } else if (strcmp(kind, "expression_statement") == 0) {
            /* tree-sitter-typescript wraps a namespace declaration in an
             * expression_statement; window-assigned functions also own a body. */
            uint32_t count = ts_node_named_child_count(child);
            for (uint32_t j = 0; j < count; j++) {
                TSNode inner = ts_node_named_child(child, j);
                if (node_kind_is(inner, "internal_module")) {
                    process_node(ctx, inner);
                } else if (node_kind_is(inner, "call_expression")) {
                    // Top-level test registration supplies callback types; the
                    // anonymous callback still needs an existing caller QN to emit.
                    const char *saved_func = ctx->enclosing_func_qn;
                    ctx->enclosing_func_qn = ctx->module_qn;
                    process_node(ctx, inner);
                    ctx->enclosing_func_qn = saved_func;
                } else if (node_kind_is(inner, "assignment_expression") && ctx->module_qn) {
                    TSNode value =
                        ts_node_child_by_field_name(inner, "right", TS_LSP_FIELD_LEN("right"));
                    if (!node_kind_is(value, "function_expression") &&
                        !node_kind_is(value, "arrow_function"))
                        continue;
                    CBMLanguage lang = ctx->js_mode ? CBM_LANG_JAVASCRIPT : CBM_LANG_TYPESCRIPT;
                    TSNode name_node = cbm_resolve_func_name(value, lang);
                    if (ts_node_is_null(name_node) ||
                        (!node_kind_is(name_node, "member_expression") &&
                         !node_kind_is(name_node, "identifier")))
                        continue;
                    const char *name =
                        cbm_func_name_node_text(ctx->arena, name_node, ctx->source, lang);
                    if (name && name[0]) {
                        const char *qn =
                            cbm_arena_sprintf(ctx->arena, "%s.%s", ts_caller_scope(ctx), name);
                        process_function_body(ctx, value, qn, NULL);
                    }
                }
            }
        } else if (strcmp(kind, "export_statement") == 0) {
            // Walk the wrapped declaration.
            uint32_t enc = ts_node_named_child_count(child);
            for (uint32_t j = 0; j < enc; j++) {
                TSNode inner = ts_node_named_child(child, j);
                if (ts_node_is_null(inner))
                    continue;
                const char *ik = ts_node_type(inner);
                if (strcmp(ik, "function_declaration") == 0) {
                    TSNode name =
                        ts_node_child_by_field_name(inner, "name", TS_LSP_FIELD_LEN("name"));
                    if (ts_node_is_null(name) || !ctx->module_qn)
                        continue;
                    char *fn = node_text(ctx, name);
                    if (!fn)
                        continue;
                    const char *fqn =
                        cbm_arena_sprintf(ctx->arena, "%s.%s", ts_caller_scope(ctx), fn);
                    process_function_body(ctx, inner, fqn, NULL);
                } else if (ctx->module_qn && strcmp(ik, "function_expression") == 0 &&
                           ts_node_eq(inner, ts_node_child_by_field_name(
                                                 child, "value", TS_LSP_FIELD_LEN("value"))) &&
                           ts_node_is_null(ts_node_child_by_field_name(
                               inner, "name", TS_LSP_FIELD_LEN("name")))) {
                    // An anonymous default export has the module's caller identity.
                    process_function_body(ctx, inner, ctx->module_qn, NULL);
                } else if (strcmp(ik, "lexical_declaration") == 0 ||
                           strcmp(ik, "variable_declaration") == 0) {
                    process_top_level_initializers(ctx, inner);
                } else if (strcmp(ik, "class_declaration") == 0 ||
                           strcmp(ik, "internal_module") == 0) {
                    process_node(ctx, inner);
                }
            }
        } else {
            // Top-level control statements execute in the module's lexical scope.
            const char *saved_func = ctx->enclosing_func_qn;
            ctx->enclosing_func_qn = ctx->module_qn;
            process_node(ctx, child);
            ctx->enclosing_func_qn = saved_func;
        }
    }
    cbm_ht_free(ctx->literal_args);
    ctx->literal_args = NULL;
}

static bool ts_callback_facts_equal(const struct TSLibCallbackFacts *a,
                                     const struct TSLibCallbackFacts *b) {
    if (!a || !b || a->count != b->count || a->argument_count != b->argument_count ||
        a->truncated != b->truncated)
        return false;
    for (int i = 0; i < a->count; i++) {
        const TSLibCallbackFact *left = &a->items[i], *right = &b->items[i];
        if (left->node.id != right->node.id || left->environment != right->environment ||
            left->conflict != right->conflict ||
            !ts_callback_parameters_equal(left->expected, right->expected))
            return false;
    }
    for (int i = 0; i < a->argument_count; i++) {
        const TSLibCallbackArgument *left = &a->arguments[i], *right = &b->arguments[i];
        if (left->function.id != right->function.id || left->value.id != right->value.id ||
            left->parameter != right->parameter || left->conflict != right->conflict)
            return false;
    }
    return true;
}

void ts_lsp_process_file(TSLSPContext *ctx, TSNode root) {
    if (!ctx || ts_node_is_null(root) || ctx->dts_mode)
        return;
    ctx->file_root = root;
    struct TsHoistBodyMemo hoist_body_memo[TS_HOIST_BODY_MEMO_SLOTS] = {0};
    ctx->hoist_body_memo = hoist_body_memo;
    if (!ctx->written_functions)
        ts_collect_written_functions(ctx, root);
    // Bind once to discover exact require() library identities before enabling
    // the optional bounded propagation passes.
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        do {
            TSNode child = ts_tree_cursor_current_node(&cursor);
            if (node_kind_is(child, "lexical_declaration") ||
                node_kind_is(child, "variable_declaration"))
                ts_process_statement(ctx, child);
        } while (ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
    if (ctx->has_library_facts) {
        CBMResolvedCallArray *saved_output = ctx->resolved_calls;
        ctx->resolved_calls = NULL;
        ctx->collecting_callback_facts = true;
        bool stable = false;
        bool limited = false;
        for (int round = 0; round < 4; round++) {
            struct TSLibCallbackFacts *facts = cbm_arena_alloc(ctx->arena, sizeof(*facts));
            if (!facts) {
                limited = true;
                if (ctx->callback_facts)
                    ctx->callback_facts->truncated = true;
                break;
            }
            memset(facts, 0, sizeof(*facts));
            facts->previous = ctx->callback_facts;
            ctx->callback_facts = facts;
            ctx->current_scope = cbm_scope_push(ctx->arena, NULL);
            if (!ctx->current_scope)
                facts->truncated = true;
            ctx->eval_memo = NULL;
            ts_lsp_process_file_pass(ctx, root);
            stable = ts_callback_facts_equal(facts, facts->previous);
            if (stable || facts->truncated)
                break;
        }
        if (!stable && ctx->callback_facts)
            ctx->callback_facts->truncated = true;
        limited |= ctx->callback_facts && ctx->callback_facts->truncated;
        ctx->collecting_callback_facts = false;
        ctx->resolved_calls = saved_output;
        if (limited && saved_output)
            saved_output->callback_context_limited = true;
        ctx->current_scope = cbm_scope_push(ctx->arena, NULL);
        if (!ctx->current_scope) {
            if (ctx->callback_facts)
                ctx->callback_facts->truncated = true;
            if (saved_output)
                saved_output->callback_context_limited = true;
        }
        ctx->eval_memo = NULL;
    }
    ts_lsp_process_file_pass(ctx, root);
    ctx->hoist_body_memo = NULL;
}

// ── Initialization ────────────────────────────────────────────────────────────

void ts_lsp_init(TSLSPContext *ctx, CBMArena *arena, const char *source, int source_len,
                 const CBMTypeRegistry *registry, const char *module_qn, bool js_mode,
                 bool jsx_mode, bool dts_mode, CBMResolvedCallArray *out) {
    if (!ctx)
        return;
#ifdef CBM_ENABLE_TEST_SEAMS
    g_ts_signature_lookup_work = 0;
    g_ts_max_member_lookup_steps = 0;
    g_ts_max_method_lookup_steps = 0;
#endif
    memset(ctx, 0, sizeof(TSLSPContext));
    ctx->arena = arena;
    ctx->source = source;
    ctx->source_len = source_len;
    ctx->registry = registry;
    ctx->module_qn = module_qn;
    ctx->resolved_calls = out;
    ctx->js_mode = js_mode;
    ctx->jsx_mode = jsx_mode;
    ctx->dts_mode = dts_mode;
    ctx->require_shadowed = true;
    ctx->current_scope = arena ? cbm_scope_push(arena, NULL) : NULL;

    const char *debug_env = getenv("CBM_LSP_DEBUG");
    ctx->debug = (debug_env && debug_env[0]);
}

enum { TS_IMPORT_FIRST_CAPACITY = 8, TS_SCRATCH_ARENA_BLOCK = 4096 };

void ts_lsp_add_import(TSLSPContext *ctx, const char *local_name, const char *module_qn) {
    if (!ctx || !ctx->arena || !local_name || !module_qn)
        return;
    /* The arrays double when full: copied on every import, a file of thousands of
     * imports was quadratic. */
    if (ctx->import_count == ctx->import_capacity) {
        int capacity = ctx->import_capacity ? ctx->import_capacity * 2 : TS_IMPORT_FIRST_CAPACITY;
        const char **names =
            (const char **)cbm_arena_alloc(ctx->arena, (size_t)capacity * sizeof(const char *));
        const char **qns =
            (const char **)cbm_arena_alloc(ctx->arena, (size_t)capacity * sizeof(const char *));
        if (!names || !qns)
            return;
        for (int i = 0; i < ctx->import_count; i++) {
            CBM_LSP_WORK(1);
            names[i] = ctx->import_local_names ? ctx->import_local_names[i] : NULL;
            qns[i] = ctx->import_module_qns ? ctx->import_module_qns[i] : NULL;
        }
        ctx->import_local_names = names;
        ctx->import_module_qns = qns;
        ctx->import_capacity = capacity;
    }
    ctx->import_local_names[ctx->import_count] = cbm_arena_strdup(ctx->arena, local_name);
    ctx->import_module_qns[ctx->import_count] = cbm_arena_strdup(ctx->arena, module_qn);
    ctx->import_count++;
}

static void ts_lsp_add_import_alias(TSLSPContext *ctx, const char *local, const char *exported) {
    if ((size_t)ctx->import_alias_count == ctx->import_alias_capacity) {
        /* The arena retains old arrays: grow geometrically so collecting A
         * aliases retains O(A) pointers instead of O(A squared). */
        size_t capacity = ctx->import_alias_capacity ? ctx->import_alias_capacity * 2 : 8;
        const char **locals =
            (const char **)cbm_arena_alloc(ctx->arena, capacity * sizeof(const char *));
        const char **exports =
            (const char **)cbm_arena_alloc(ctx->arena, capacity * sizeof(const char *));
        if (!locals || !exports)
            return;
        for (int i = 0; i < ctx->import_alias_count; i++) {
            locals[i] = ctx->import_alias_locals[i];
            exports[i] = ctx->import_alias_exports[i];
        }
        ctx->import_alias_locals = locals;
        ctx->import_alias_exports = exports;
        ctx->import_alias_capacity = capacity;
    }
    ctx->import_alias_locals[ctx->import_alias_count] = local;
    ctx->import_alias_exports[ctx->import_alias_count] = exported;
    ctx->import_alias_count++;
}

static void ts_lsp_add_namespace_import(TSLSPContext *ctx, const char *local) {
    if ((size_t)ctx->namespace_import_count == ctx->namespace_import_capacity) {
        size_t capacity = ctx->namespace_import_capacity ? ctx->namespace_import_capacity * 2 : 4;
        const char **locals =
            (const char **)cbm_arena_alloc(ctx->arena, capacity * sizeof(const char *));
        if (!locals)
            return;
        for (int i = 0; i < ctx->namespace_import_count; i++)
            locals[i] = ctx->namespace_import_locals[i];
        ctx->namespace_import_locals = locals;
        ctx->namespace_import_capacity = capacity;
    }
    ctx->namespace_import_locals[ctx->namespace_import_count++] = local;
}

static bool ts_import_has_type_modifier(TSNode node) {
    for (uint32_t i = 0; i < ts_node_child_count(node); i++) {
        if (node_kind_is(ts_node_child(node, i), "type"))
            return true;
    }
    return false;
}

static bool ts_node_constructor_export(const char *module, const char *member) {
    return module && member &&
           ((strcmp(module, "node:async_hooks") == 0 && strcmp(member, "AsyncLocalStorage") == 0) ||
            (strcmp(module, "node:stream") == 0 && strcmp(member, "Duplex") == 0));
}

static void ts_collect_require_aliases(TSLSPContext *ctx, TSNode declaration) {
    uint32_t count = 0;
    TSNode *decls = collect_children(ctx->arena, declaration, &count);
    for (uint32_t d = 0; d < count; d++) {
        if (!ts_flat_require_pattern(ctx, decls[d]))
            continue;
        TSNode pat = ts_node_child_by_field_name(decls[d], "name", TS_LSP_FIELD_LEN("name"));
        for (uint32_t p = 0; p < ts_node_named_child_count(pat); p++) {
            TSNode member;
            TSNode local;
            if (!cbm_cjs_flat_pattern_entry(ts_node_named_child(pat, p), &member, &local))
                continue;
            const char *exported = node_text(ctx, member);
            const char *name = node_text(ctx, local);
            if (exported && name && strcmp(exported, name) != 0)
                ts_lsp_add_import_alias(ctx, name, exported);
        }
    }
}

static void ts_add_require_alias_facts(TSLSPContext *ctx) {
    const CBMImportArray *facts = ctx->file_imports;
    for (int i = 0; facts && i < facts->count; i++) {
        const CBMImport *row = &facts->items[i];
        if (row->kind == CBM_IMPORT_KIND_REQUIRE_MEMBER && row->member && row->local_name)
            ts_lsp_add_import_alias(ctx, row->local_name, row->member);
    }
}

/* Record each `import { foo as bar }` binding of the file (#2297). The import
 * map holds only local bindings, so a renamed binding spelled `<module>.bar`,
 * named nothing, and every call through it lost its CALLS edge. Reading the
 * file's own import statements serves the per-file and both cross-file entry
 * points alike. `default as x` keeps today's local-name lookup (a default
 * import binds no exported member name); string export names and identity
 * aliases need no entry unless they prove a known library's named export.
 * The same walk records namespace imports. Run this before the type passes
 * that resolve imported names. */
static void ts_lsp_collect_import_aliases(TSLSPContext *ctx, TSNode root) {
    if (!ctx || !ctx->arena || ts_node_is_null(root))
        return;
    ts_add_require_alias_facts(ctx);
    uint32_t kn = 0;
    TSNode *kids = collect_children(ctx->arena, root, &kn);
    for (uint32_t i = 0; i < kn; i++) {
        if (!node_kind_is(kids[i], "import_statement")) {
            if (!ctx->file_imports && (node_kind_is(kids[i], "lexical_declaration") ||
                                       node_kind_is(kids[i], "variable_declaration")))
                ts_collect_require_aliases(ctx, kids[i]);
            continue;
        }
        TSNode source = ts_node_child_by_field_name(kids[i], "source", TS_LSP_FIELD_LEN("source"));
        if (ts_node_is_null(source))
            continue;
        char *quoted = node_text(ctx, source);
        size_t length = quoted ? strlen(quoted) : 0;
        const char *module = length >= 2
                                 ? cbm_arena_strndup(ctx->arena, quoted + 1, length - 2) : NULL;
        if (ts_library_module(module) || ts_module_is_node_builtin(module))
            ctx->library_environment = 1;
        if (ts_library_module(module))
            ctx->has_library_facts = true;
        TSNode clause = find_first_kind(kids[i], "import_clause");
        TSNode ns_id = find_first_kind(find_first_kind(clause, "namespace_import"), "identifier");
        if (!ts_node_is_null(ns_id)) {
            char *ns_local = node_text(ctx, ns_id);
            if (ns_local)
                ts_lsp_add_namespace_import(ctx, ns_local);
        }
        TSNode named = find_first_kind(clause, "named_imports");
        if (ts_node_is_null(named))
            continue;
        uint32_t sn = 0;
        TSNode *specs = collect_children(ctx->arena, named, &sn);
        for (uint32_t j = 0; j < sn; j++) {
            if (!node_kind_is(specs[j], "import_specifier"))
                continue;
            TSNode name = ts_node_child_by_field_name(specs[j], "name", TS_LSP_FIELD_LEN("name"));
            TSNode alias =
                ts_node_child_by_field_name(specs[j], "alias", TS_LSP_FIELD_LEN("alias"));
            if (!node_kind_is(name, "identifier"))
                continue;
            if (!node_kind_is(alias, "identifier"))
                alias = name;
            char *exported = node_text(ctx, name);
            char *local = node_text(ctx, alias);
            if (local && ts_node_constructor_export(module, exported) &&
                !ts_import_has_type_modifier(kids[i]) &&
                !ts_import_has_type_modifier(specs[j])) {
                if (!ctx->node_constructor_imports)
                    ctx->node_constructor_imports = cbm_scope_push(ctx->arena, NULL);
                if (!cbm_scope_bind_checked(ctx->node_constructor_imports, local, cbm_type_unknown()))
                    ctx->node_constructor_imports = NULL;
            }
            /* External packages may have no graph IMPORTS target. */
            if (local && ts_library_module(module) && ts_import_first(ctx, local) < 0)
                ts_lsp_add_import(ctx, local, module);
            if (exported && local && strcmp(exported, "default") != 0 &&
                (strcmp(exported, local) != 0 || ts_library_module(module)))
                ts_lsp_add_import_alias(ctx, local, exported);
        }
    }
}

// ── Stdlib seeds (Phase 5 will replace with generator) ────────────────────────

static const CBMType *tt_builtin(CBMArena *a, const char *n) {
    return cbm_type_builtin(a, n);
}
static const CBMType *tt_param(CBMArena *a, const char *n) {
    return cbm_type_type_param(a, n);
}

static void ts_reg_method(CBMTypeRegistry *reg, CBMArena *arena, const char *recv_qn,
                          const char *name, const CBMType *ret_type) {
    CBMRegisteredFunc rf;
    memset(&rf, 0, sizeof(rf));
    rf.qualified_name = cbm_arena_sprintf(arena, "%s.%s", recv_qn, name);
    rf.short_name = cbm_arena_strdup(arena, name);
    rf.receiver_type = cbm_arena_strdup(arena, recv_qn);
    rf.min_params = -1;
    const CBMType *rets[2] = {ret_type ? ret_type : cbm_type_unknown(), NULL};
    rf.signature = cbm_type_func(arena, NULL, NULL, rets);
    cbm_registry_add_func(reg, rf);
}

static void reg_type_with_methods(CBMTypeRegistry *reg, CBMArena *arena, const char *qn,
                                  const char *short_name, const char **type_params,
                                  const char **method_names, const CBMType **method_returns) {
    CBMRegisteredType rt;
    memset(&rt, 0, sizeof(rt));
    rt.qualified_name = cbm_arena_strdup(arena, qn);
    rt.short_name = cbm_arena_strdup(arena, short_name);
    rt.type_param_names = type_params;
    if (method_names) {
        int count = 0;
        while (method_names[count])
            count++;
        const char **mqns =
            (const char **)cbm_arena_alloc(arena, (size_t)(count + 1) * sizeof(const char *));
        const char **mnames_copy =
            (const char **)cbm_arena_alloc(arena, (size_t)(count + 1) * sizeof(const char *));
        if (mqns && mnames_copy) {
            for (int i = 0; i < count; i++) {
                mnames_copy[i] = cbm_arena_strdup(arena, method_names[i]);
                mqns[i] = cbm_arena_sprintf(arena, "%s.%s", qn, method_names[i]);
            }
            mnames_copy[count] = NULL;
            mqns[count] = NULL;
            rt.method_names = mnames_copy;
            rt.method_qns = mqns;
        }
    }
    cbm_registry_add_type(reg, rt);

    if (method_names && method_returns) {
        for (int i = 0; method_names[i]; i++) {
            ts_reg_method(reg, arena, qn, method_names[i], method_returns[i]);
        }
    }
}

void cbm_ts_stdlib_register(CBMTypeRegistry *reg, CBMArena *arena) {
    if (!reg || !arena)
        return;

    const CBMType *t_string = tt_builtin(arena, "string");
    const CBMType *t_number = tt_builtin(arena, "number");
    const CBMType *t_boolean = tt_builtin(arena, "boolean");
    const CBMType *t_void = tt_builtin(arena, "void");
    const CBMType *t_unknown = cbm_type_unknown();

    // Array<T>: minimal method surface for v1.
    {
        const CBMType *tparam_T = tt_param(arena, "T");
        const CBMType *tparam_U = tt_param(arena, "U");
        const char **tparams = (const char **)cbm_arena_alloc(arena, 2 * sizeof(const char *));
        tparams[0] = "T";
        tparams[1] = NULL;
        static const char *methods[] = {
            "push",    "pop",      "shift",   "unshift", "slice",  "splice", "concat",    "join",
            "indexOf", "includes", "forEach", "map",     "filter", "find",   "findIndex", "reduce",
            "some",    "every",    "sort",    "reverse", "at",     "flat",   "flatMap",   NULL,
        };
        const CBMType *returns[24];
        const CBMType *t_T = tparam_T;
        const CBMType *t_arr_T_args[2] = {t_T, NULL};
        const CBMType *t_arr_T = cbm_type_template(arena, "Array", t_arr_T_args, 1);
        returns[0] = t_number;  // push
        returns[1] = t_T;       // pop
        returns[2] = t_T;       // shift
        returns[3] = t_number;  // unshift
        returns[4] = t_arr_T;   // slice
        returns[5] = t_arr_T;   // splice
        returns[6] = t_arr_T;   // concat
        returns[7] = t_string;  // join
        returns[8] = t_number;  // indexOf
        returns[9] = t_boolean; // includes
        returns[10] = t_void;   // forEach
        returns[11] =
            cbm_type_template(arena, "Array", (const CBMType *[]){tparam_U, NULL}, 1); // map<U>
        returns[12] = t_arr_T;                                                         // filter
        returns[13] = t_T;                                                             // find
        returns[14] = t_number;                                                        // findIndex
        returns[15] = tparam_U;                                                        // reduce<U>
        returns[16] = t_boolean;                                                       // some
        returns[17] = t_boolean;                                                       // every
        returns[18] = t_arr_T;                                                         // sort
        returns[19] = t_arr_T;                                                         // reverse
        returns[20] = t_T;                                                             // at
        returns[21] = t_arr_T;                                                         // flat
        returns[22] = t_arr_T;                                                         // flatMap
        returns[23] = NULL;
        reg_type_with_methods(reg, arena, "Array", "Array", tparams, methods, returns);

        // Patch the registered Array.{forEach,map,filter,find,findIndex,some,every,
        // flatMap,sort,reduce} signatures with a typed callback (x: T) => U so that
        // contextual typing can bind the callback's first param to T inside the
        // closure body. We rebuild rf.signature carrying through the existing return
        // type. This unlocks `arr.map(x => x.length)`-style resolution.
        const char *p_names[] = {"callback", NULL};
        struct {
            const char *method;
            const CBMType *ret;
            const CBMType *cb_param0;
            const CBMType *cb_ret;
        } cb_specs[] = {
            {"forEach", t_void, t_T, t_void},
            {"map", returns[11], t_T, tparam_U},
            {"filter", t_arr_T, t_T, t_boolean},
            {"find", t_T, t_T, t_boolean},
            {"findIndex", t_number, t_T, t_boolean},
            {"some", t_boolean, t_T, t_boolean},
            {"every", t_boolean, t_T, t_boolean},
            {"flatMap", t_arr_T, t_T, tparam_U},
            {"sort", t_arr_T, t_T, t_number},
            {"reduce", tparam_U, t_T, tparam_U},
            {NULL, NULL, NULL, NULL},
        };
        for (int ci = 0; cb_specs[ci].method; ci++) {
            // Build callback FUNC type: (x: T) => returnType
            const CBMType *cb_param_types[2] = {cb_specs[ci].cb_param0, NULL};
            const CBMType *cb_returns[2] = {cb_specs[ci].cb_ret, NULL};
            const char *cb_param_names[2] = {"x", NULL};
            const CBMType *cb_func =
                cbm_type_func(arena, cb_param_names, cb_param_types, cb_returns);

            // Rebuild Array.<method>'s signature with this callback as param 0.
            const CBMType *outer_param_types[2] = {cb_func, NULL};
            const CBMType *outer_returns[2] = {cb_specs[ci].ret, NULL};
            const CBMType *new_sig =
                cbm_type_func(arena, p_names, outer_param_types, outer_returns);

            // Find Array.<method> in the registry and patch its signature.
            char *qn = cbm_arena_sprintf(arena, "Array.%s", cb_specs[ci].method);
            for (int fi = 0; fi < reg->func_count; fi++) {
                if (reg->funcs[fi].qualified_name &&
                    strcmp(reg->funcs[fi].qualified_name, qn) == 0) {
                    reg->funcs[fi].signature = new_sig;
                    break;
                }
            }
        }
    }

    // Promise<T>
    {
        const CBMType *tparam_T = tt_param(arena, "T");
        const char **tparams = (const char **)cbm_arena_alloc(arena, 2 * sizeof(const char *));
        tparams[0] = "T";
        tparams[1] = NULL;
        static const char *methods[] = {"then", "catch", "finally", NULL};
        const CBMType *returns[4];
        const CBMType *t_promise_T_args[2] = {tparam_T, NULL};
        const CBMType *t_promise_T = cbm_type_template(arena, "Promise", t_promise_T_args, 1);
        returns[0] = t_promise_T;
        returns[1] = t_promise_T;
        returns[2] = t_promise_T;
        returns[3] = NULL;
        reg_type_with_methods(reg, arena, "Promise", "Promise", tparams, methods, returns);
    }

    // Map<K,V>
    {
        const char **tparams = (const char **)cbm_arena_alloc(arena, 3 * sizeof(const char *));
        tparams[0] = "K";
        tparams[1] = "V";
        tparams[2] = NULL;
        static const char *methods[] = {"get", "set", "has", "delete", "clear", "forEach", NULL};
        const CBMType *returns[7] = {
            tt_param(arena, "V"),
            cbm_type_template(arena, "Map",
                              (const CBMType *[]){tt_param(arena, "K"), tt_param(arena, "V"), NULL},
                              2),
            t_boolean,
            t_boolean,
            t_void,
            t_void,
            NULL,
        };
        reg_type_with_methods(reg, arena, "Map", "Map", tparams, methods, returns);
    }

    // Set<T>
    {
        const char **tparams = (const char **)cbm_arena_alloc(arena, 2 * sizeof(const char *));
        tparams[0] = "T";
        tparams[1] = NULL;
        static const char *methods[] = {"add", "has", "delete", "clear", "forEach", NULL};
        const CBMType *returns[6] = {
            cbm_type_template(arena, "Set", (const CBMType *[]){tt_param(arena, "T"), NULL}, 1),
            t_boolean,
            t_boolean,
            t_void,
            t_void,
            NULL,
        };
        reg_type_with_methods(reg, arena, "Set", "Set", tparams, methods, returns);
    }

    // Iterator<T> / Iterable<T>
    {
        const CBMType *tparam_T = tt_param(arena, "T");
        const char **tparams = (const char **)cbm_arena_alloc(arena, 2 * sizeof(const char *));
        tparams[0] = "T";
        tparams[1] = NULL;
        // IteratorResult<T> is loose — we fold it to T-or-undefined via the iterator method's
        // return.
        static const char *iter_methods[] = {"next", "return", "throw", NULL};
        const CBMType *iter_returns[4] = {tparam_T, tparam_T, tparam_T, NULL};
        reg_type_with_methods(reg, arena, "Iterator", "Iterator", tparams, iter_methods,
                              iter_returns);

        const CBMType *iter_t =
            cbm_type_template(arena, "Iterator", (const CBMType *[]){tparam_T, NULL}, 1);
        static const char *iterable_methods[] = {NULL}; // [Symbol.iterator] not modeled by name
        const CBMType *iterable_returns[1] = {NULL};
        (void)iter_t;
        reg_type_with_methods(reg, arena, "Iterable", "Iterable", tparams, iterable_methods,
                              iterable_returns);
    }

    // AsyncIterator<T> / AsyncIterable<T> — methods return Promise<T>
    {
        const CBMType *tparam_T = tt_param(arena, "T");
        const char **tparams = (const char **)cbm_arena_alloc(arena, 2 * sizeof(const char *));
        tparams[0] = "T";
        tparams[1] = NULL;
        const CBMType *prom_T =
            cbm_type_template(arena, "Promise", (const CBMType *[]){tparam_T, NULL}, 1);
        static const char *methods[] = {"next", "return", "throw", NULL};
        const CBMType *returns[4] = {prom_T, prom_T, prom_T, NULL};
        reg_type_with_methods(reg, arena, "AsyncIterator", "AsyncIterator", tparams, methods,
                              returns);
        reg_type_with_methods(reg, arena, "AsyncIterable", "AsyncIterable", tparams, methods,
                              returns);
    }

    // Generator<T> — extends Iterator<T> with yield-based methods.
    {
        const CBMType *tparam_T = tt_param(arena, "T");
        const char **tparams = (const char **)cbm_arena_alloc(arena, 2 * sizeof(const char *));
        tparams[0] = "T";
        tparams[1] = NULL;
        static const char *methods[] = {"next", "return", "throw", NULL};
        const CBMType *returns[4] = {tparam_T, tparam_T, tparam_T, NULL};
        reg_type_with_methods(reg, arena, "Generator", "Generator", tparams, methods, returns);
        reg_type_with_methods(reg, arena, "AsyncGenerator", "AsyncGenerator", tparams, methods,
                              returns);
    }

    // String prototype methods (most common).
    {
        static const char *methods[] = {
            "charAt",      "charCodeAt",  "concat",     "includes",  "indexOf",
            "lastIndexOf", "padStart",    "padEnd",     "repeat",    "replace",
            "slice",       "split",       "startsWith", "endsWith",  "substring",
            "toLowerCase", "toUpperCase", "trim",       "trimStart", "trimEnd",
            "match",       "matchAll",    "normalize",  "at",        NULL,
        };
        // Simplified: most string methods return string or boolean — fold to string for v1.
        int mc = 0;
        while (methods[mc])
            mc++;
        const CBMType **returns =
            (const CBMType **)cbm_arena_alloc(arena, (size_t)(mc + 1) * sizeof(const CBMType *));
        for (int i = 0; i < mc; i++) {
            // booleans: includes, startsWith, endsWith
            const char *m = methods[i];
            if (strcmp(m, "includes") == 0 || strcmp(m, "startsWith") == 0 ||
                strcmp(m, "endsWith") == 0) {
                returns[i] = t_boolean;
            } else if (strcmp(m, "indexOf") == 0 || strcmp(m, "lastIndexOf") == 0 ||
                       strcmp(m, "charCodeAt") == 0) {
                returns[i] = t_number;
            } else if (strcmp(m, "split") == 0) {
                returns[i] =
                    cbm_type_template(arena, "Array", (const CBMType *[]){t_string, NULL}, 1);
            } else {
                returns[i] = t_string;
            }
        }
        returns[mc] = NULL;
        reg_type_with_methods(reg, arena, "String", "String", NULL, methods, returns);
    }

    // console — used so frequently that resolving `console.log` directly is high value.
    {
        static const char *methods[] = {"log", "error", "warn", "info", "debug", NULL};
        const CBMType *returns[6] = {t_void, t_void, t_void, t_void, t_void, NULL};
        reg_type_with_methods(reg, arena, "console", "console", NULL, methods, returns);
    }

    // JSON namespace.
    {
        static const char *methods[] = {"parse", "stringify", NULL};
        const CBMType *returns[3] = {t_unknown, t_string, NULL};
        reg_type_with_methods(reg, arena, "JSON", "JSON", NULL, methods, returns);
    }

    // Object — constructor namespace methods that are commonly chained.
    {
        static const char *methods[] = {"keys",     "values", "entries",        "assign", "freeze",
                                        "isFrozen", "create", "getPrototypeOf", NULL};
        const CBMType *returns[9] = {
            cbm_type_template(arena, "Array", (const CBMType *[]){t_string, NULL}, 1),
            cbm_type_template(arena, "Array", (const CBMType *[]){t_unknown, NULL}, 1),
            cbm_type_template(arena, "Array", (const CBMType *[]){t_unknown, NULL}, 1),
            t_unknown,
            t_unknown,
            t_boolean,
            t_unknown,
            t_unknown,
            NULL,
        };
        reg_type_with_methods(reg, arena, "Object", "Object", NULL, methods, returns);
    }

    // Number wrapper class (so `(42).toString()` and similar resolve).
    {
        static const char *methods[] = {
            "toString", "toFixed", "toExponential", "toPrecision", "valueOf", NULL,
        };
        const CBMType *returns[6] = {t_string, t_string, t_string, t_string, t_number, NULL};
        reg_type_with_methods(reg, arena, "Number", "Number", NULL, methods, returns);
    }

    // Boolean wrapper class.
    {
        static const char *methods[] = {"toString", "valueOf", NULL};
        const CBMType *returns[3] = {t_string, t_boolean, NULL};
        reg_type_with_methods(reg, arena, "Boolean", "Boolean", NULL, methods, returns);
    }

    // Date wrapper class — common date operations.
    {
        static const char *methods[] = {
            "toISOString", "toString", "toJSON",      "toDateString", "toTimeString",
            "getTime",     "valueOf",  "getFullYear", "getMonth",     "getDate",
            "getDay",      "getHours", "getMinutes",  "getSeconds",   "getMilliseconds",
            "setFullYear", "setMonth", "setDate",     "setHours",     "setMinutes",
            "setSeconds",  NULL,
        };
        int mc = 0;
        while (methods[mc])
            mc++;
        const CBMType **returns =
            (const CBMType **)cbm_arena_alloc(arena, (size_t)(mc + 1) * sizeof(const CBMType *));
        for (int i = 0; i < mc; i++) {
            const char *m = methods[i];
            if (strcmp(m, "toISOString") == 0 || strcmp(m, "toString") == 0 ||
                strcmp(m, "toJSON") == 0 || strcmp(m, "toDateString") == 0 ||
                strcmp(m, "toTimeString") == 0) {
                returns[i] = t_string;
            } else {
                returns[i] = t_number;
            }
        }
        returns[mc] = NULL;
        reg_type_with_methods(reg, arena, "Date", "Date", NULL, methods, returns);
    }

    // RegExp wrapper class.
    {
        static const char *methods[] = {"test", "exec", "toString", "compile", NULL};
        const CBMType *returns[5] = {t_boolean, t_unknown, t_string, t_unknown, NULL};
        reg_type_with_methods(reg, arena, "RegExp", "RegExp", NULL, methods, returns);
    }

    // Error class — used heavily in `throw new Error(...)` and catch handlers.
    {
        static const char *methods[] = {"toString", NULL};
        const CBMType *returns[2] = {t_string, NULL};
        reg_type_with_methods(reg, arena, "Error", "Error", NULL, methods, returns);
    }

    // Math namespace — static math operations.
    {
        static const char *methods[] = {
            "floor", "ceil", "round", "trunc",  "abs",   "sqrt", "cbrt", "pow",  "exp",
            "log",   "log2", "log10", "sin",    "cos",   "tan",  "asin", "acos", "atan",
            "atan2", "min",  "max",   "random", "hypot", "sign", NULL,
        };
        int mc = 0;
        while (methods[mc])
            mc++;
        const CBMType **returns =
            (const CBMType **)cbm_arena_alloc(arena, (size_t)(mc + 1) * sizeof(const CBMType *));
        for (int i = 0; i < mc; i++)
            returns[i] = t_number;
        returns[mc] = NULL;
        reg_type_with_methods(reg, arena, "Math", "Math", NULL, methods, returns);
    }

    // Static methods that don't fit reg_type_with_methods cleanly:
    // Promise.resolve(x): Promise<T> — generic in T derived from arg type
    // Promise.all(promises): Promise<T[]>
    // Promise.reject(reason): Promise<never>
    // Array.from(iter): Array<T>
    // Array.isArray(x): boolean
    // Array.of(...items): Array<T>
    {
        const CBMType *tparam_T = tt_param(arena, "T");
        const CBMType *t_T = tparam_T;
        const CBMType *prom_T =
            cbm_type_template(arena, "Promise", (const CBMType *[]){t_T, NULL}, 1);
        const CBMType *arr_T = cbm_type_template(arena, "Array", (const CBMType *[]){t_T, NULL}, 1);
        const CBMType *prom_arr_T =
            cbm_type_template(arena, "Promise", (const CBMType *[]){arr_T, NULL}, 1);
        ts_reg_method(reg, arena, "Promise", "resolve", prom_T);
        ts_reg_method(reg, arena, "Promise", "all", prom_arr_T);
        ts_reg_method(reg, arena, "Promise", "reject", prom_T);
        ts_reg_method(reg, arena, "Promise", "race", prom_T);
        ts_reg_method(reg, arena, "Promise", "allSettled", prom_arr_T);

        ts_reg_method(reg, arena, "Array", "from", arr_T);
        ts_reg_method(reg, arena, "Array", "isArray", t_boolean);
        ts_reg_method(reg, arena, "Array", "of", arr_T);
    }

    // ── DOM essentials ───────────────────────────────────────────────────────
    // Element + Document + Window + Event + Response cover the most-used DOM
    // surface for browser TS code. Hand-curated subset; full lib.dom.d.ts would
    // be Phase 5 (generator).
    {
        // EventTarget base
        static const char *et_methods[] = {
            "addEventListener",
            "removeEventListener",
            "dispatchEvent",
            NULL,
        };
        const CBMType *et_returns[4] = {t_void, t_void, t_boolean, NULL};
        reg_type_with_methods(reg, arena, "EventTarget", "EventTarget", NULL, et_methods,
                              et_returns);

        // Node
        static const char *node_methods[] = {
            "appendChild",   "removeChild",      "replaceChild",        "cloneNode",     "contains",
            "hasChildNodes", "addEventListener", "removeEventListener", "dispatchEvent", NULL,
        };
        const CBMType *node_t = cbm_type_named(arena, "Node");
        const CBMType *node_returns[10] = {
            node_t, node_t, node_t, node_t, t_boolean, t_boolean, t_void, t_void, t_boolean, NULL,
        };
        reg_type_with_methods(reg, arena, "Node", "Node", NULL, node_methods, node_returns);

        // Element
        static const char *el_methods[] = {
            "getAttribute",
            "setAttribute",
            "removeAttribute",
            "hasAttribute",
            "querySelector",
            "querySelectorAll",
            "closest",
            "matches",
            "appendChild",
            "removeChild",
            "replaceChild",
            "addEventListener",
            "removeEventListener",
            "dispatchEvent",
            "getBoundingClientRect",
            "scrollIntoView",
            "focus",
            "blur",
            "click",
            "remove",
            NULL,
        };
        const CBMType *el_t = cbm_type_named(arena, "Element");
        const CBMType *nodelist_t =
            cbm_type_template(arena, "NodeList", (const CBMType *[]){el_t, NULL}, 1);
        const CBMType *el_returns[21] = {
            t_string,  t_void, t_void, t_boolean, el_t,   nodelist_t, el_t,
            t_boolean, el_t,   el_t,   el_t,      t_void, t_void,     t_boolean,
            t_unknown, t_void, t_void, t_void,    t_void, t_void,     NULL,
        };
        reg_type_with_methods(reg, arena, "Element", "Element", NULL, el_methods, el_returns);

        // HTMLElement (extends Element)
        static const char *html_methods[] = {
            "getAttribute",
            "setAttribute",
            "querySelector",
            "querySelectorAll",
            "closest",
            "addEventListener",
            "removeEventListener",
            "click",
            "focus",
            "blur",
            "remove",
            NULL,
        };
        const CBMType *html_t = cbm_type_named(arena, "HTMLElement");
        const CBMType *html_returns[12] = {
            t_string, t_void,
            html_t,   cbm_type_template(arena, "NodeList", (const CBMType *[]){html_t, NULL}, 1),
            html_t,   t_void,
            t_void,   t_void,
            t_void,   t_void,
            t_void,   NULL,
        };
        reg_type_with_methods(reg, arena, "HTMLElement", "HTMLElement", NULL, html_methods,
                              html_returns);

        // Document
        static const char *doc_methods[] = {
            "getElementById",
            "querySelector",
            "querySelectorAll",
            "getElementsByClassName",
            "getElementsByTagName",
            "createElement",
            "createTextNode",
            "createDocumentFragment",
            "addEventListener",
            "removeEventListener",
            NULL,
        };
        const CBMType *doc_returns[11] = {
            html_t,
            html_t,
            cbm_type_template(arena, "NodeList", (const CBMType *[]){html_t, NULL}, 1),
            cbm_type_template(arena, "HTMLCollection", (const CBMType *[]){html_t, NULL}, 1),
            cbm_type_template(arena, "HTMLCollection", (const CBMType *[]){html_t, NULL}, 1),
            html_t,
            node_t,
            node_t,
            t_void,
            t_void,
            NULL,
        };
        reg_type_with_methods(reg, arena, "Document", "Document", NULL, doc_methods, doc_returns);

        // Event
        static const char *event_methods[] = {
            "preventDefault", "stopPropagation", "stopImmediatePropagation", "composedPath", NULL,
        };
        const CBMType *event_returns[5] = {
            t_void,
            t_void,
            t_void,
            cbm_type_template(
                arena, "Array",
                (const CBMType *[]){
                    et_methods[0] ? cbm_type_named(arena, "EventTarget") : t_unknown, NULL},
                1),
            NULL,
        };
        reg_type_with_methods(reg, arena, "Event", "Event", NULL, event_methods, event_returns);

        // Response (fetch API)
        static const char *resp_methods[] = {
            "json", "text", "blob", "arrayBuffer", "formData", "clone", NULL,
        };
        const CBMType *resp_returns[7] = {
            cbm_type_template(arena, "Promise", (const CBMType *[]){t_unknown, NULL}, 1),
            cbm_type_template(arena, "Promise", (const CBMType *[]){t_string, NULL}, 1),
            cbm_type_template(arena, "Promise", (const CBMType *[]){t_unknown, NULL}, 1),
            cbm_type_template(arena, "Promise", (const CBMType *[]){t_unknown, NULL}, 1),
            cbm_type_template(arena, "Promise", (const CBMType *[]){t_unknown, NULL}, 1),
            cbm_type_named(arena, "Response"),
            NULL,
        };
        reg_type_with_methods(reg, arena, "Response", "Response", NULL, resp_methods, resp_returns);

        // Window
        static const char *win_methods[] = {
            "addEventListener",
            "removeEventListener",
            "alert",
            "confirm",
            "prompt",
            "fetch",
            "setTimeout",
            "clearTimeout",
            "setInterval",
            "clearInterval",
            "requestAnimationFrame",
            "cancelAnimationFrame",
            NULL,
        };
        const CBMType *win_returns[13] = {
            t_void,
            t_void,
            t_void,
            t_boolean,
            t_string,
            cbm_type_template(arena, "Promise",
                              (const CBMType *[]){cbm_type_named(arena, "Response"), NULL}, 1),
            t_number,
            t_void,
            t_number,
            t_void,
            t_number,
            t_void,
            NULL,
        };
        reg_type_with_methods(reg, arena, "Window", "Window", NULL, win_methods, win_returns);
    }
}

// ── Single-file entry point ───────────────────────────────────────────────────

/* The next function after `row` (-1: the first) whose receiver is `owner`, in
 * registration order: by name over `receivers` when it could be listed, else by
 * a scan. */
static int ts_receiver_row_next(const CBMTypeRegistry *reg, CBMNameRows *rows, CBMArena *arena,
                                const char **receivers, const char *owner, int row) {
    if (receivers) {
        return row < 0 ? cbm_name_rows_first(rows, arena, receivers, reg->func_count, owner)
                       : cbm_name_rows_next(rows, receivers, reg->func_count, owner, row);
    }
    for (int fi = row + 1; fi < reg->func_count; fi++) {
        CBM_LSP_WORK(1);
        if (reg->funcs[fi].receiver_type && strcmp(reg->funcs[fi].receiver_type, owner) == 0)
            return fi;
    }
    return -1;
}

// Build a registry from result->defs: register Class/Interface as types; Function/Method
// as funcs. Walks AST briefly for class fields/extends.
static void register_file_defs(CBMArena *arena, CBMTypeRegistry *reg, CBMFileResult *result,
                               const char *module_qn) {
    for (int i = 0; i < result->defs.count; i++) {
        CBMDefinition *d = &result->defs.items[i];
        if (!d->qualified_name || !d->name || !d->label)
            continue;

        if (strcmp(d->label, "Class") == 0 || strcmp(d->label, "Interface") == 0) {
            CBMRegisteredType rt;
            memset(&rt, 0, sizeof(rt));
            rt.qualified_name = d->qualified_name;
            rt.short_name = d->name;
            rt.is_interface = (strcmp(d->label, "Interface") == 0);
            // base_classes → embedded_types (extends/implements).
            if (d->base_classes) {
                int bc = 0;
                while (d->base_classes[bc])
                    bc++;
                if (bc > 0) {
                    const char **emb = (const char **)cbm_arena_alloc(
                        arena, (size_t)(bc + 1) * sizeof(const char *));
                    if (emb) {
                        for (int j = 0; j < bc; j++) {
                            const char *b = d->base_classes[j];
                            // For TS, extract_defs returns base text like "extends Animal"
                            // or "extends Foo<Bar>" (raw class_heritage node text). Strip
                            // the keyword and pull the first identifier.
                            if (b) {
                                while (*b == ' ' || *b == '\t' || *b == '\n')
                                    b++;
                                if (strncmp(b, "extends", 7) == 0 &&
                                    (b[7] == ' ' || b[7] == '\t')) {
                                    b += 7;
                                }
                                if (strncmp(b, "implements", 10) == 0 &&
                                    (b[10] == ' ' || b[10] == '\t')) {
                                    b += 10;
                                }
                                while (*b == ' ' || *b == '\t' || *b == '\n')
                                    b++;
                                size_t bl = 0;
                                while (b[bl] && b[bl] != ' ' && b[bl] != ',' && b[bl] != '<' &&
                                       b[bl] != '(' && b[bl] != '\n' && b[bl] != '\t')
                                    bl++;
                                if (bl == 0) {
                                    emb[j] = NULL;
                                    continue;
                                }
                                char *base_name = cbm_arena_strndup(arena, b, bl);
                                if (strchr(base_name, '.') == NULL) {
                                    emb[j] =
                                        cbm_arena_sprintf(arena, "%s.%s", module_qn, base_name);
                                } else {
                                    emb[j] = base_name;
                                }
                            } else {
                                emb[j] = NULL;
                            }
                        }
                        emb[bc] = NULL;
                        rt.embedded_types = emb;
                    }
                }
            }
            cbm_registry_add_type(reg, rt);
        } else if (strcmp(d->label, "Function") == 0 || strcmp(d->label, "Method") == 0) {
            /* Setters (`set prop(v)`) are never callable methods or value reads;
             * registering them shadows a paired getter sharing the same QN and
             * lets destructuring / value-ref lookups treat them as methods. */
            if (strcmp(d->label, "Method") == 0 && d->is_setter) {
                continue;
            }
            CBMRegisteredFunc rf;
            memset(&rf, 0, sizeof(rf));
            rf.qualified_name = d->qualified_name;
            rf.short_name = d->name;
            rf.min_params = -1;

            // Build return type list.
            //
            // For TS, prefer the RAW d->return_type text over d->return_types[]: the
            // latter is post-cleaned via extract_defs.c::clean_type_name which truncates
            // at the first '<' (so `Promise<number>` becomes `Promise`, losing the
            // generic args). The raw text preserves generics; parse_ts_type_text strips
            // the leading `:` annotation prefix.
            const CBMType **rets = NULL;
            if (d->return_type && d->return_type[0]) {
                rets = (const CBMType **)cbm_arena_alloc(arena, 2 * sizeof(const CBMType *));
                if (rets) {
                    rets[0] = parse_ts_type_text(arena, d->return_type, module_qn);
                    rets[1] = NULL;
                }
            } else if (d->return_types) {
                int n = 0;
                while (d->return_types[n])
                    n++;
                if (n > 0) {
                    rets = (const CBMType **)cbm_arena_alloc(arena, (size_t)(n + 1) *
                                                                        sizeof(const CBMType *));
                    if (rets) {
                        for (int j = 0; j < n; j++) {
                            rets[j] = parse_ts_type_text(arena, d->return_types[j], module_qn);
                        }
                        rets[n] = NULL;
                    }
                }
            }
            /* The counted occurrence-preserving carrier wins even when its
             * explicit count is zero. Legacy names are only safe alongside the
             * legacy fallback because the two legacy projections share shape. */
            bool has_ordered_params =
                d->signature_param_types != NULL || d->signature_param_count > 0;
            const CBMType **params_t = NULL;
            const char **param_names = NULL;
            if (has_ordered_params) {
                CBMTSLSPSignatureParserContext param_parser_ctx = {module_qn};
                params_t = cbm_type_materialize_signature_params(
                    arena, d->signature_param_types, d->signature_param_count,
                    cbm_ts_lsp_parse_signature_param_text, &param_parser_ctx);
            } else {
                params_t = parse_param_types_array(arena, d->param_types, module_qn);
                param_names = d->param_names;
            }
            rf.signature = cbm_type_func(arena, param_names, params_t, rets);

            // Methods: deduce receiver from QN ("module.Class.method" → receiver "module.Class").
            if (strcmp(d->label, "Method") == 0) {
                if (d->is_getter) {
                    rf.flags |= CBM_FUNC_FLAG_PROPERTY;
                }
                const char *dot = strrchr(d->qualified_name, '.');
                if (dot && dot != d->qualified_name) {
                    char *recv = cbm_arena_strndup(arena, d->qualified_name,
                                                   (size_t)(dot - d->qualified_name));
                    rf.receiver_type = recv;

                    // Ensure the receiver type is registered (auto-create if missing).
                    const CBMRegisteredType *existing = cbm_registry_lookup_type(reg, recv);
                    if (!existing) {
                        CBMRegisteredType auto_rt;
                        memset(&auto_rt, 0, sizeof(auto_rt));
                        auto_rt.qualified_name = recv;
                        const char *short_name = strrchr(recv, '.');
                        auto_rt.short_name = short_name ? short_name + 1 : recv;
                        cbm_registry_add_type(reg, auto_rt);
                    }
                }
            }

            cbm_registry_add_func(reg, rf);
        }
    }

    // Second pass: attach method_names / method_qns to each registered type from
    // the registered methods. Lets dispatch find them via lookup_member_type.
    // A type's methods are found by receiver name (lsp_name_rows.h): a scan of every
    // function per type made a file of classes quadratic. The functions do not
    // change in this pass.
    CBMArena rows_arena;
    cbm_arena_init_lazy(&rows_arena, TS_SCRATCH_ARENA_BLOCK);
    CBMNameRows receiver_rows = {0};
    const char **receivers = reg->func_count > 0
                                 ? (const char **)cbm_arena_alloc(
                                       &rows_arena, (size_t)reg->func_count * sizeof(*receivers))
                                 : NULL;
    for (int fi = 0; receivers && fi < reg->func_count; fi++)
        receivers[fi] = reg->funcs[fi].receiver_type;
    for (int ti = 0; ti < reg->type_count; ti++) {
        CBMRegisteredType *rt = &reg->types[ti];
        if (!rt->qualified_name)
            continue;
        const char *owner = rt->qualified_name;

        // Count methods first.
        int mcount = 0;
        for (int fi = ts_receiver_row_next(reg, &receiver_rows, &rows_arena, receivers, owner, -1);
             fi >= 0;
             fi = ts_receiver_row_next(reg, &receiver_rows, &rows_arena, receivers, owner, fi)) {
            mcount++;
        }
        if (mcount == 0)
            continue;

        const char **mnames =
            (const char **)cbm_arena_alloc(arena, (size_t)(mcount + 1) * sizeof(const char *));
        const char **mqns =
            (const char **)cbm_arena_alloc(arena, (size_t)(mcount + 1) * sizeof(const char *));
        if (!mnames || !mqns)
            continue;
        int idx = 0;
        for (int fi = ts_receiver_row_next(reg, &receiver_rows, &rows_arena, receivers, owner, -1);
             fi >= 0 && idx < mcount;
             fi = ts_receiver_row_next(reg, &receiver_rows, &rows_arena, receivers, owner, fi)) {
            const CBMRegisteredFunc *f = &reg->funcs[fi];
            mnames[idx] = f->short_name;
            mqns[idx] = f->qualified_name;
            idx++;
        }
        mnames[mcount] = NULL;
        mqns[mcount] = NULL;
        rt->method_names = mnames;
        rt->method_qns = mqns;
    }
    cbm_arena_destroy(&rows_arena);
}

// AST walk stacks for the passes below. The first chunk lives on the C stack, the
// same 256 slots the old fixed arrays used; a wider pending set grows on the heap
// through cbm_walk_stack_reserve and is released when the walk ends, so nothing
// is cut from the per-file result arena. A fixed cap used to stop pushing without
// a word, which skipped every top-level declaration past the 256th and left the
// return walk short of returns it had never reached (#2388).
enum { TS_WALK_STACK_INLINE = 256 };

static int ts_walk_pending_count(int top, uint32_t count, const char *walker) {
    if (top < 0 || count > (uint32_t)(INT_MAX - top)) {
        char pending[24];
        snprintf(pending, sizeof(pending), "%llu", (unsigned long long)count + (unsigned)top);
        cbm_log_error("extract.walk_stack_alloc_failed", "walker", walker, "pending", pending);
        return -1;
    }
    return top + (int)count;
}

#ifdef CBM_ENABLE_TEST_SEAMS
int cbm_ts_lsp_test_walk_pending_count(int top, uint32_t count) {
    return ts_walk_pending_count(top, count, "ts_lsp_test");
}
#endif

// Push every child of n in cursor order (one O(N) pass). The walk pops the stack,
// so children are visited last-child first: the order these walks have always
// used. False means the stack could not grow; cbm_walk_stack_reserve has logged it.
static bool ts_walk_push_children(TSNode **stack, int *cap, int *top, TSNode n,
                                  const TSNode *inline_buf, const char *walker) {
    uint32_t count = ts_node_child_count(n);
    if (count == 0)
        return true;
    int need = ts_walk_pending_count(*top, count, walker);
    if (need < 0 ||
        !cbm_walk_stack_reserve((void **)stack, cap, need, sizeof(TSNode), inline_buf, walker))
        return false;
    TSTreeCursor cursor = ts_tree_cursor_new(n);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        uint32_t pushed = 0;
        do {
            (*stack)[(*top)++] = ts_tree_cursor_current_node(&cursor);
            pushed++;
        } while (pushed < count && ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
    return true;
}

static bool ts_walk_push(TSNode **stack, int *cap, int *top, TSNode n, const TSNode *inline_buf,
                         const char *walker) {
    int need = ts_walk_pending_count(*top, 1, walker);
    if (need < 0 ||
        !cbm_walk_stack_reserve((void **)stack, cap, need, sizeof(TSNode), inline_buf, walker))
        return false;
    (*stack)[(*top)++] = n;
    return true;
}

// Find a `return EXPR` inside a body and evaluate EXPR's type. Children are visited
// last-child first, so of several returns the one latest in the body is tried
// first; the first one that resolves wins. Returns UNKNOWN if the body has no
// return, every return is unresolvable, or the walk stack could not grow.
static const CBMType *infer_return_type_from_body(TSLSPContext *ctx, TSNode body) {
    if (ts_node_is_null(body))
        return cbm_type_unknown();

    TSNode inline_stack[TS_WALK_STACK_INLINE];
    TSNode *stack = inline_stack;
    int cap = TS_WALK_STACK_INLINE;
    int top = 0;
    const CBMType *found = cbm_type_unknown();
    stack[top++] = body;
    while (top > 0) {
        TSNode n = stack[--top];
        if (ts_node_is_null(n))
            continue;
        const char *k = ts_node_type(n);
        if (strcmp(k, "return_statement") == 0) {
            // The first named child is the return expression (if any).
            uint32_t rnc = ts_node_named_child_count(n);
            if (rnc == 0)
                continue;
            TSNode expr = ts_node_named_child(n, 0);
            if (ts_node_is_null(expr))
                continue;
            const CBMType *t = ts_eval_expr_type(ctx, expr);
            if (t && !cbm_type_is_unknown(t)) {
                found = t;
                break;
            }
            continue;
        }
        // Don't recurse into nested function bodies — their returns belong to them.
        if (strcmp(k, "function_declaration") == 0 || strcmp(k, "function_expression") == 0 ||
            strcmp(k, "arrow_function") == 0 || strcmp(k, "method_definition") == 0)
            continue;

        if (!ts_walk_push_children(&stack, &cap, &top, n, inline_stack, "ts_lsp_return_walk"))
            break; // "unknown" is the safe answer for a walk that could not finish
    }
    cbm_walk_stack_release(stack, inline_stack);
    return found;
}

// These two AST passes patch the FIRST matching local registration, even when
// the general registry index prefers the last duplicate. Do not follow fallback
// or copy its entries into the overlay. The snapshot lives only across these
// passes, which mutate signatures but never append or rename registered funcs.
typedef struct {
    CBMRegisteredFunc **slots;
    size_t capacity;
} TSSignatureIndex;

static void ts_signature_work(void) {
#ifdef CBM_ENABLE_TEST_SEAMS
    g_ts_signature_lookup_work++;
#endif
}

static size_t ts_signature_slot(const TSSignatureIndex *index, const char *qn) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (const unsigned char *p = (const unsigned char *)qn; *p; p++) {
        hash ^= *p;
        hash *= 0x100000001b3ULL;
    }
    size_t slot = (size_t)hash & (index->capacity - 1);
    for (;;) {
        ts_signature_work();
        if (!index->slots[slot] || strcmp(index->slots[slot]->qualified_name, qn) == 0)
            return slot;
        slot = (slot + 1) & (index->capacity - 1);
    }
}

static TSSignatureIndex ts_signature_index(CBMTypeRegistry *reg) {
    TSSignatureIndex index = {0};
    if (reg->func_count <= 0 || (size_t)reg->func_count > SIZE_MAX / 2)
        return index;
    size_t capacity = 16;
    while (capacity < (size_t)reg->func_count * 2) {
        if (capacity > SIZE_MAX / 2)
            return index;
        capacity *= 2;
    }
    if (capacity > SIZE_MAX / sizeof(*index.slots))
        return index;
    index.slots = cbm_alloc(CBM_MEM_CLASS_EXTRACT, capacity * sizeof(*index.slots));
    if (!index.slots)
        return index; // Preserve the original lookup on allocation failure.
    index.capacity = capacity;
    memset(index.slots, 0, capacity * sizeof(*index.slots));
    for (int i = 0; i < reg->func_count; i++) {
        ts_signature_work();
        CBMRegisteredFunc *func = &reg->funcs[i];
        if (!func->qualified_name)
            continue;
        size_t slot = ts_signature_slot(&index, func->qualified_name);
        if (!index.slots[slot])
            index.slots[slot] = func;
    }
    return index;
}

static CBMRegisteredFunc *ts_signature_func(CBMTypeRegistry *reg, const TSSignatureIndex *index,
                                            const char *qn) {
    if (!qn)
        return NULL;
    if (index->slots)
        return index->slots[ts_signature_slot(index, qn)];
    for (int i = 0; i < reg->func_count; i++) {
        ts_signature_work();
        if (reg->funcs[i].qualified_name && strcmp(reg->funcs[i].qualified_name, qn) == 0)
            return &reg->funcs[i];
    }
    return NULL;
}

#ifdef CBM_ENABLE_TEST_SEAMS
int cbm_ts_lsp_test_signature_func_index(CBMTypeRegistry *reg, const char *qn) {
    TSSignatureIndex index = ts_signature_index(reg);
    CBMRegisteredFunc *func = ts_signature_func(reg, &index, qn);
    int result = func ? (int)(func - reg->funcs) : -1;
    cbm_free(CBM_MEM_CLASS_EXTRACT, index.slots);
    return result;
}
#endif

// Rebuild a function's CBMRegisteredFunc signature from the AST directly. extract_defs
// only handles type_identifier / generic_type / predefined_type for params, so function
// types (`(x: Foo) => void`), object types, tuple types etc. are missing from
// def->param_types. This pass walks the AST and rebuilds signatures from scratch.
//
// Called after `register_file_defs` so the func entries already exist; we only mutate
// in place.
static void rebuild_signatures_from_ast(TSLSPContext *ctx, TSNode root, CBMTypeRegistry *reg,
                                        const TSSignatureIndex *index) {
    if (ts_node_is_null(root) || !reg || !ctx->module_qn)
        return;

    // Seeded with every top-level child, so a file with more than 256 of them
    // needs the growing stack (see TS_WALK_STACK_INLINE). If it cannot grow, the
    // walk stops and the declarations not yet reached keep extract_defs' signature.
    TSNode inline_stack[TS_WALK_STACK_INLINE];
    TSNode *stack = inline_stack;
    int cap = TS_WALK_STACK_INLINE;
    int top = 0;
    bool walking =
        ts_walk_push_children(&stack, &cap, &top, root, inline_stack, "ts_lsp_rebuild_signatures");

    while (walking && top > 0) {
        TSNode n = stack[--top];
        if (ts_node_is_null(n))
            continue;
        const char *k = ts_node_type(n);

        // Recurse into export_statement and class bodies.
        if (strcmp(k, "export_statement") == 0 || strcmp(k, "class_body") == 0) {
            walking = ts_walk_push_children(&stack, &cap, &top, n, inline_stack,
                                            "ts_lsp_rebuild_signatures");
            continue;
        }
        if (strcmp(k, "class_declaration") == 0) {
            TSNode body = ts_node_child_by_field_name(n, "body", TS_LSP_FIELD_LEN("body"));
            if (!ts_node_is_null(body))
                walking = ts_walk_push(&stack, &cap, &top, body, inline_stack,
                                       "ts_lsp_rebuild_signatures");
            continue;
        }

        bool is_func = (strcmp(k, "function_declaration") == 0);
        bool is_method = (strcmp(k, "method_definition") == 0);
        if (!is_func && !is_method)
            continue;
        if (is_method && ts_node_is_setter(n))
            continue;

        TSNode name_node = ts_node_child_by_field_name(n, "name", TS_LSP_FIELD_LEN("name"));
        if (ts_node_is_null(name_node))
            continue;
        char *fname = node_text(ctx, name_node);
        if (!fname)
            continue;

        // Resolve this declaration's FQN to find its registered func.
        const char *fqn = NULL;
        if (is_func) {
            fqn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, fname);
        } else {
            // Method: climb to enclosing class_declaration.
            TSNode parent = ts_node_parent(n);
            while (!ts_node_is_null(parent) &&
                   strcmp(ts_node_type(parent), "class_declaration") != 0) {
                parent = ts_node_parent(parent);
            }
            if (ts_node_is_null(parent))
                continue;
            TSNode cn = ts_node_child_by_field_name(parent, "name", TS_LSP_FIELD_LEN("name"));
            if (ts_node_is_null(cn))
                continue;
            char *cname = node_text(ctx, cn);
            if (!cname)
                continue;
            fqn = cbm_arena_sprintf(ctx->arena, "%s.%s.%s", ctx->module_qn, cname, fname);
        }

        // Rebuild parameters from AST.
        TSNode params =
            ts_node_child_by_field_name(n, "parameters", TS_LSP_FIELD_LEN("parameters"));
        const char *p_names[32] = {0};
        const CBMType *p_types[32] = {0};
        int pc = 0;
        if (!ts_node_is_null(params)) {
            uint32_t pnc = ts_node_named_child_count(params);
            for (uint32_t i = 0; i < pnc && pc < 31; i++) {
                TSNode p = ts_node_named_child(params, i);
                if (ts_node_is_null(p))
                    continue;
                const char *pk = ts_node_type(p);
                if (strcmp(pk, "required_parameter") != 0 && strcmp(pk, "optional_parameter") != 0)
                    continue;

                // Param name.
                TSNode pat = ts_node_child_by_field_name(p, "pattern", TS_LSP_FIELD_LEN("pattern"));
                if (ts_node_is_null(pat)) {
                    pat = ts_node_child_by_field_name(p, "name", TS_LSP_FIELD_LEN("name"));
                }
                if (ts_node_is_null(pat) || strcmp(ts_node_type(pat), "identifier") != 0)
                    continue;
                char *pn = node_text(ctx, pat);
                if (!pn)
                    continue;

                // Param type.
                const CBMType *pt = cbm_type_unknown();
                TSNode tann = ts_node_child_by_field_name(p, "type", TS_LSP_FIELD_LEN("type"));
                if (ts_node_is_null(tann)) {
                    // Fall back to kind-based search.
                    uint32_t pcnt = ts_node_named_child_count(p);
                    for (uint32_t j = 0; j < pcnt; j++) {
                        TSNode c = ts_node_named_child(p, j);
                        if (!ts_node_is_null(c) &&
                            strcmp(ts_node_type(c), "type_annotation") == 0) {
                            tann = c;
                            break;
                        }
                    }
                }
                if (!ts_node_is_null(tann)) {
                    TSNode tch = (strcmp(ts_node_type(tann), "type_annotation") == 0)
                                     ? ts_node_named_child(tann, 0)
                                     : tann;
                    if (!ts_node_is_null(tch))
                        pt = ts_parse_type_node(ctx, tch);
                }

                p_names[pc] = pn;
                p_types[pc] = pt;
                pc++;
            }
        }
        p_names[pc] = NULL;
        p_types[pc] = NULL;

        // Rebuild return type from AST.
        const CBMType *ret = cbm_type_unknown();
        TSNode rt_node =
            ts_node_child_by_field_name(n, "return_type", TS_LSP_FIELD_LEN("return_type"));
        if (!ts_node_is_null(rt_node)) {
            TSNode tch = (strcmp(ts_node_type(rt_node), "type_annotation") == 0)
                             ? ts_node_named_child(rt_node, 0)
                             : rt_node;
            if (!ts_node_is_null(tch))
                ret = ts_parse_type_node(ctx, tch);
        }

        // Build new signature and patch in registry.
        const CBMType *rets[2] = {ret, NULL};
        const CBMType *new_sig = cbm_type_func(ctx->arena, p_names, p_types, rets);
        CBMRegisteredFunc *func = ts_signature_func(reg, index, fqn);
        if (func) {
            // Preserve the ret type if AST gave UNKNOWN but the existing reg sig had one.
            if (cbm_type_is_unknown(ret) && func->signature &&
                func->signature->kind == CBM_TYPE_FUNC && func->signature->data.func.return_types &&
                func->signature->data.func.return_types[0] &&
                !cbm_type_is_unknown(func->signature->data.func.return_types[0])) {
                const CBMType *preserved[2] = {func->signature->data.func.return_types[0], NULL};
                new_sig = cbm_type_func(ctx->arena, p_names, p_types, preserved);
            }
            func->signature = new_sig;
        }
    }
    cbm_walk_stack_release(stack, inline_stack);
}

// Convert NAMED references to TYPE_PARAM for any function whose declaration has a
// `type_parameters` block. Without this, generic functions like `function id<T>(x: T): T`
// register T as NAMED("module.T") instead of TYPE_PARAM("T"), defeating substitution.
static void convert_signature_type_params(TSLSPContext *ctx, TSNode root, CBMTypeRegistry *reg,
                                          const TSSignatureIndex *index) {
    if (ts_node_is_null(root) || !reg || !ctx->module_qn)
        return;

    // Walk: function_declaration, class_declaration { method_definition }, plus exported.
    // Seeded with every top-level child, so a file with more than 256 of them needs
    // the growing stack (see TS_WALK_STACK_INLINE). If it cannot grow, the walk stops
    // and the generics not yet reached keep their NAMED parameters.
    TSNode inline_stack[TS_WALK_STACK_INLINE];
    TSNode *stack = inline_stack;
    int cap = TS_WALK_STACK_INLINE;
    int top = 0;
    bool walking =
        ts_walk_push_children(&stack, &cap, &top, root, inline_stack, "ts_lsp_type_params");

    while (walking && top > 0) {
        TSNode n = stack[--top];
        if (ts_node_is_null(n))
            continue;
        const char *k = ts_node_type(n);

        // Recurse into export_statement and class_body.
        if (strcmp(k, "export_statement") == 0 || strcmp(k, "class_body") == 0) {
            walking =
                ts_walk_push_children(&stack, &cap, &top, n, inline_stack, "ts_lsp_type_params");
            continue;
        }
        if (strcmp(k, "class_declaration") == 0) {
            TSNode body = ts_node_child_by_field_name(n, "body", TS_LSP_FIELD_LEN("body"));
            if (!ts_node_is_null(body))
                walking =
                    ts_walk_push(&stack, &cap, &top, body, inline_stack, "ts_lsp_type_params");
            continue;
        }

        bool is_func = (strcmp(k, "function_declaration") == 0);
        bool is_method = (strcmp(k, "method_definition") == 0);
        if (!is_func && !is_method)
            continue;
        if (is_method && ts_node_is_setter(n))
            continue;

        TSNode tparams =
            ts_node_child_by_field_name(n, "type_parameters", TS_LSP_FIELD_LEN("type_parameters"));
        if (ts_node_is_null(tparams))
            continue;

        // Collect type param names.
        const char *names[16] = {0};
        const CBMType *args[16] = {0};
        int tpc = 0;
        uint32_t tnc = ts_node_named_child_count(tparams);
        for (uint32_t i = 0; i < tnc && tpc < 15; i++) {
            TSNode tp = ts_node_named_child(tparams, i);
            if (ts_node_is_null(tp))
                continue;
            // type_parameter has child name (type_identifier or identifier).
            TSNode tname = ts_node_child_by_field_name(tp, "name", TS_LSP_FIELD_LEN("name"));
            if (ts_node_is_null(tname)) {
                // First named child fallback.
                if (ts_node_named_child_count(tp) > 0) {
                    tname = ts_node_named_child(tp, 0);
                }
            }
            if (ts_node_is_null(tname))
                continue;
            char *nm = node_text(ctx, tname);
            if (!nm)
                continue;
            names[tpc] = nm;
            args[tpc] = cbm_type_type_param(ctx->arena, nm);
            tpc++;
        }
        names[tpc] = NULL;
        args[tpc] = NULL;
        if (tpc == 0)
            continue;

        // Resolve the function's QN.
        TSNode name_node = ts_node_child_by_field_name(n, "name", TS_LSP_FIELD_LEN("name"));
        if (ts_node_is_null(name_node))
            continue;
        char *fname = node_text(ctx, name_node);
        if (!fname)
            continue;

        // For methods, the receiver class must be in QN. For free functions, just module.
        const char *fqn = NULL;
        if (is_func) {
            fqn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, fname);
        } else {
            // Climb to enclosing class_declaration.
            TSNode parent = ts_node_parent(n);
            while (!ts_node_is_null(parent) &&
                   strcmp(ts_node_type(parent), "class_declaration") != 0) {
                parent = ts_node_parent(parent);
            }
            if (ts_node_is_null(parent))
                continue;
            TSNode cn = ts_node_child_by_field_name(parent, "name", TS_LSP_FIELD_LEN("name"));
            if (ts_node_is_null(cn))
                continue;
            char *cname = node_text(ctx, cn);
            if (!cname)
                continue;
            fqn = cbm_arena_sprintf(ctx->arena, "%s.%s.%s", ctx->module_qn, cname, fname);
        }

        // Patch the registered func's signature: rewrite NAMED → TYPE_PARAM.
        CBMRegisteredFunc *func = ts_signature_func(reg, index, fqn);
        if (func) {
            const CBMType *old_sig = func->signature;
            if (!old_sig)
                continue;
            const CBMType *new_sig = cbm_type_substitute(ctx->arena, old_sig, names, args);
            if (new_sig)
                func->signature = new_sig;
            // Also store the type_param_names for later overload-by-types use.
            const char **stored = (const char **)cbm_arena_alloc(
                ctx->arena, (size_t)(tpc + 1) * sizeof(const char *));
            if (stored) {
                for (int ti = 0; ti < tpc; ti++)
                    stored[ti] = names[ti];
                stored[tpc] = NULL;
                func->type_param_names = stored;
            }
        }
    }
    cbm_walk_stack_release(stack, inline_stack);
}

// Build once after shape registration, then release before later passes may
// grow the registry. This keeps per-file lookup storage out of the result arena.
static void refine_ast_signatures(TSLSPContext *ctx, TSNode root, CBMTypeRegistry *reg) {
    TSSignatureIndex index = ts_signature_index(reg);
    rebuild_signatures_from_ast(ctx, root, reg, &index);
    convert_signature_type_params(ctx, root, reg, &index);
    cbm_free(CBM_MEM_CLASS_EXTRACT, index.slots);
}

// Parse a JSDoc comment block for `@param {T} name` and `@returns {T}` tags. For each
// match, returns the type as a parsed CBMType. Used in `js_mode` to infer signatures
// for JavaScript files where there are no inline type annotations.
//
// Pragmatic v1: scans the comment text linearly. Handles:
//   * @param {T} name — description
//   * @returns {T} — description
//   * @return {T}
// Skips: nested braces in the type, complex JSDoc syntax (callback definitions,
//        @typedef, etc.). Falls back gracefully on UNKNOWN.
typedef struct {
    const char *name;
    const CBMType *type;
} JSDocParam;

static void parse_jsdoc_block(TSLSPContext *ctx, const char *text, size_t len,
                              JSDocParam *out_params, int *out_param_count, int max_params,
                              const CBMType **out_return) {
    *out_return = NULL;
    *out_param_count = 0;
    if (!text || len == 0)
        return;

    const char *end = text + len;
    const char *p = text;
    while (p < end) {
        // Find next `@` that introduces a tag.
        while (p < end && *p != '@')
            p++;
        if (p >= end)
            return;
        p++; // skip @

        // Match "param" or "returns"/"return".
        const char *tag_start = p;
        while (p < end && (*p >= 'a' && *p <= 'z'))
            p++;
        size_t tag_len = (size_t)(p - tag_start);
        bool is_param = (tag_len == 5 && memcmp(tag_start, "param", 5) == 0);
        bool is_return = ((tag_len == 7 && memcmp(tag_start, "returns", 7) == 0) ||
                          (tag_len == 6 && memcmp(tag_start, "return", 6) == 0));
        if (!is_param && !is_return)
            continue;

        // Skip whitespace.
        while (p < end && (*p == ' ' || *p == '\t'))
            p++;
        if (p >= end || *p != '{')
            continue;
        p++; // skip {
        const char *type_start = p;
        int depth = 1;
        while (p < end && depth > 0) {
            if (*p == '{')
                depth++;
            else if (*p == '}')
                depth--;
            if (depth > 0)
                p++;
        }
        if (p >= end || *p != '}')
            continue;
        size_t type_len = (size_t)(p - type_start);
        char *type_text = cbm_arena_strndup(ctx->arena, type_start, type_len);
        const CBMType *parsed = parse_ts_type_text(ctx->arena, type_text, ctx->module_qn);
        p++; // skip }

        if (is_return) {
            *out_return = parsed;
            continue;
        }

        // Param: skip whitespace then read name.
        while (p < end && (*p == ' ' || *p == '\t'))
            p++;
        const char *name_start = p;
        while (p < end && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                           (*p >= '0' && *p <= '9') || *p == '_' || *p == '$' || *p == '.'))
            p++;
        size_t name_len = (size_t)(p - name_start);
        if (name_len == 0)
            continue;
        if (*out_param_count < max_params) {
            char *nm = cbm_arena_strndup(ctx->arena, name_start, name_len);
            out_params[*out_param_count].name = nm;
            out_params[*out_param_count].type = parsed;
            (*out_param_count)++;
        }
    }
}

// For each function_declaration in `js_mode` with a JSDoc-style comment immediately
// before it, parse the comment and patch the registered func's signature.
static void apply_jsdoc_signatures(TSLSPContext *ctx, TSNode root, CBMTypeRegistry *reg) {
    if (!ctx->js_mode || ts_node_is_null(root) || !reg || !ctx->module_qn)
        return;

    uint32_t kn = 0;
    TSNode *kids = collect_children(ctx->arena, root, &kn);
    for (uint32_t i = 0; i < kn; i++) {
        TSNode n = kids[i];
        if (strcmp(ts_node_type(n), "function_declaration") != 0)
            continue;

        // Find the immediate preceding comment sibling (skip whitespace nodes which
        // tree-sitter doesn't expose as named children, but unnamed children may include
        // comment nodes).
        TSNode prev = {0};
        for (int j = (int)i - 1; j >= 0; j--) {
            TSNode candidate = kids[j];
            const char *ck = ts_node_type(candidate);
            if (strcmp(ck, "comment") == 0) {
                prev = candidate;
                break;
            }
            // Anything else: stop — JSDoc must be immediately preceding.
            if (ts_node_is_named(candidate))
                break;
        }
        if (ts_node_is_null(prev))
            continue;

        // Get comment text and check JSDoc shape (`/** ... */`).
        char *ctext = node_text(ctx, prev);
        if (!ctext)
            continue;
        size_t clen = strlen(ctext);
        if (clen < 4 || ctext[0] != '/' || ctext[1] != '*' || ctext[2] != '*')
            continue;

        JSDocParam params[16];
        int pcount = 0;
        const CBMType *ret = NULL;
        parse_jsdoc_block(ctx, ctext + 3, clen - 3, params, &pcount, 16, &ret);

        // Resolve the function's QN and patch the registered signature.
        TSNode name_node = ts_node_child_by_field_name(n, "name", TS_LSP_FIELD_LEN("name"));
        if (ts_node_is_null(name_node))
            continue;
        char *fname = node_text(ctx, name_node);
        if (!fname)
            continue;
        const char *fqn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, fname);

        /* The loop patches the first registration of fqn; start there. */
        const CBMRegisteredFunc *own = cbm_registry_first_own_func(reg, fqn);
        for (int fi = own ? (int)(own - reg->funcs) : reg->func_count; fi < reg->func_count; fi++) {
            if (!reg->funcs[fi].qualified_name)
                continue;
            if (strcmp(reg->funcs[fi].qualified_name, fqn) != 0)
                continue;
            const CBMType *old_sig = reg->funcs[fi].signature;
            const CBMType **rets = NULL;
            if (ret && !cbm_type_is_unknown(ret)) {
                rets = (const CBMType **)cbm_arena_alloc(ctx->arena, 2 * sizeof(const CBMType *));
                if (rets) {
                    rets[0] = ret;
                    rets[1] = NULL;
                }
            } else if (old_sig && old_sig->kind == CBM_TYPE_FUNC) {
                rets = old_sig->data.func.return_types;
            }
            const CBMType **params_arr = NULL;
            const char **param_names_arr = NULL;
            if (pcount > 0) {
                params_arr = (const CBMType **)cbm_arena_alloc(
                    ctx->arena, (size_t)(pcount + 1) * sizeof(const CBMType *));
                param_names_arr = (const char **)cbm_arena_alloc(
                    ctx->arena, (size_t)(pcount + 1) * sizeof(const char *));
                if (params_arr && param_names_arr) {
                    for (int j = 0; j < pcount; j++) {
                        params_arr[j] = params[j].type;
                        param_names_arr[j] = params[j].name;
                    }
                    params_arr[pcount] = NULL;
                    param_names_arr[pcount] = NULL;
                }
            } else if (old_sig && old_sig->kind == CBM_TYPE_FUNC) {
                params_arr = old_sig->data.func.param_types;
                param_names_arr = old_sig->data.func.param_names;
            }
            reg->funcs[fi].signature = cbm_type_func(ctx->arena, param_names_arr, params_arr, rets);
            break;
        }
    }
}

// For each function_declaration whose registered signature has no return type, infer
// it from the body and rebuild the signature. This mirrors typescript-go's
// implicit return-type inference at a coarse level (single-return common case).
static void infer_implicit_returns(TSLSPContext *ctx, TSNode root, CBMTypeRegistry *reg) {
    if (ts_node_is_null(root) || !reg || !ctx->module_qn)
        return;
    uint32_t kn = 0;
    TSNode *kids = collect_children(ctx->arena, root, &kn);

    for (uint32_t i = 0; i < kn; i++) {
        TSNode n = kids[i];
        const char *k = ts_node_type(n);

        TSNode decl = n;
        if (strcmp(k, "export_statement") == 0) {
            TSNode d =
                ts_node_child_by_field_name(n, "declaration", TS_LSP_FIELD_LEN("declaration"));
            if (!ts_node_is_null(d)) {
                decl = d;
                k = ts_node_type(decl);
            }
        }

        if (strcmp(k, "function_declaration") != 0)
            continue;

        TSNode name_node = ts_node_child_by_field_name(decl, "name", TS_LSP_FIELD_LEN("name"));
        TSNode body = ts_node_child_by_field_name(decl, "body", TS_LSP_FIELD_LEN("body"));
        if (ts_node_is_null(name_node) || ts_node_is_null(body))
            continue;

        char *fname = node_text(ctx, name_node);
        if (!fname)
            continue;
        const char *fqn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, fname);
        const CBMRegisteredFunc *existing = cbm_registry_lookup_func(reg, fqn);
        if (!existing)
            continue;
        // Only infer when the existing signature lacks an explicit return type.
        if (existing->signature && existing->signature->kind == CBM_TYPE_FUNC &&
            existing->signature->data.func.return_types &&
            existing->signature->data.func.return_types[0] &&
            !cbm_type_is_unknown(existing->signature->data.func.return_types[0])) {
            continue;
        }

        const CBMType *inferred = infer_return_type_from_body(ctx, body);
        if (cbm_type_is_unknown(inferred))
            continue;

        // Build a new FUNC signature carrying over params from the existing one (if any).
        const char **param_names = NULL;
        const CBMType **param_types = NULL;
        if (existing->signature && existing->signature->kind == CBM_TYPE_FUNC) {
            param_names = existing->signature->data.func.param_names;
            param_types = existing->signature->data.func.param_types;
        }
        const CBMType *rets[2] = {inferred, NULL};
        const CBMType *new_sig = cbm_type_func(ctx->arena, param_names, param_types, rets);

        // Patch the registered func in place: its first registration.
        CBMRegisteredFunc *patched = cbm_registry_first_own_func(reg, fqn);
        if (patched)
            patched->signature = new_sig;
    }
    /* The return expressions above were evaluated without their function's
     * parameters and locals in scope: `return o.parentNode(x)` typed `o` as
     * unknown. The memo is keyed by node alone, so the file walk would read
     * those results back for the same nodes; drop them. */
    ctx->eval_memo = NULL;
}

/* Interface methods are synthesized after definition extraction and therefore
 * cannot consume the CBMLSPDef ordered carrier.  Build their FUNC type from the
 * AST without matching by QN (overloads intentionally share a QN). */
static const CBMType *interface_method_signature_from_ast(TSLSPContext *ctx, TSNode method,
                                                          int *out_min_params) {
    const CBMType *param_types[32] = {0};
    int param_count = 0;
    int min_params = 0;
    TSNode params =
        ts_node_child_by_field_name(method, "parameters", TS_LSP_FIELD_LEN("parameters"));
    if (!ts_node_is_null(params)) {
        uint32_t count = ts_node_named_child_count(params);
        for (uint32_t i = 0; i < count && param_count < 31; i++) {
            TSNode param = ts_node_named_child(params, i);
            const char *kind = ts_node_type(param);
            if (strcmp(kind, "required_parameter") != 0 &&
                strcmp(kind, "optional_parameter") != 0) {
                continue;
            }

            TSNode pattern =
                ts_node_child_by_field_name(param, "pattern", TS_LSP_FIELD_LEN("pattern"));
            if (ts_node_is_null(pattern)) {
                pattern = ts_node_child_by_field_name(param, "name", TS_LSP_FIELD_LEN("name"));
            }
            if (!ts_node_is_null(pattern)) {
                char *name = node_text(ctx, pattern);
                if (name && strcmp(name, "this") == 0)
                    continue;
            }

            const CBMType *param_type = cbm_type_unknown();
            TSNode annotation =
                ts_node_child_by_field_name(param, "type", TS_LSP_FIELD_LEN("type"));
            if (ts_node_is_null(annotation)) {
                uint32_t child_count = ts_node_named_child_count(param);
                for (uint32_t j = 0; j < child_count; j++) {
                    TSNode child = ts_node_named_child(param, j);
                    if (strcmp(ts_node_type(child), "type_annotation") == 0) {
                        annotation = child;
                        break;
                    }
                }
            }
            if (!ts_node_is_null(annotation)) {
                TSNode type_node = strcmp(ts_node_type(annotation), "type_annotation") == 0
                                       ? ts_node_named_child(annotation, 0)
                                       : annotation;
                if (!ts_node_is_null(type_node))
                    param_type = ts_parse_type_node(ctx, type_node);
            }
            param_types[param_count++] = param_type;

            if (strcmp(kind, "required_parameter") == 0) {
                TSNode value =
                    ts_node_child_by_field_name(param, "value", TS_LSP_FIELD_LEN("value"));
                bool rest =
                    !ts_node_is_null(pattern) && strcmp(ts_node_type(pattern), "rest_pattern") == 0;
                if (ts_node_is_null(value) && !rest)
                    min_params++;
            }
        }
    }
    param_types[param_count] = NULL;

    const CBMType *return_type = cbm_type_unknown();
    TSNode return_node =
        ts_node_child_by_field_name(method, "return_type", TS_LSP_FIELD_LEN("return_type"));
    if (!ts_node_is_null(return_node)) {
        TSNode type_node = strcmp(ts_node_type(return_node), "type_annotation") == 0
                               ? ts_node_named_child(return_node, 0)
                               : return_node;
        if (!ts_node_is_null(type_node))
            return_type = ts_parse_type_node(ctx, type_node);
    }
    const CBMType *return_types[2] = {return_type, NULL};
    if (out_min_params)
        *out_min_params = min_params;
    return cbm_type_func(ctx->arena, NULL, param_count ? param_types : NULL, return_types);
}

/* Parsed type of a `type_annotation` field (`: T`), or unknown. */
static const CBMType *ts_annotation_field_type(TSLSPContext *ctx, TSNode owner) {
    TSNode tann = ts_node_child_by_field_name(owner, "type", TS_LSP_FIELD_LEN("type"));
    if (ts_node_is_null(tann))
        return cbm_type_unknown();
    TSNode tn =
        strcmp(ts_node_type(tann), "type_annotation") == 0 ? ts_node_named_child(tann, 0) : tann;
    return ts_node_is_null(tn) ? cbm_type_unknown() : ts_parse_type_node(ctx, tn);
}

/* Declared type of a class field (`public_field_definition`) or interface
 * property: the annotation when present, else, for an unannotated field
 * initialised with `new C()`, the type of that instance (#514). No other
 * initializer is inferred: `new` names its type exactly, arbitrary
 * expressions do not. */
static const CBMType *ts_field_decl_type(TSLSPContext *ctx, TSNode m) {
    if (!ts_node_is_null(ts_node_child_by_field_name(m, "type", TS_LSP_FIELD_LEN("type"))))
        return ts_annotation_field_type(ctx, m);
    TSNode val = ts_node_child_by_field_name(m, "value", TS_LSP_FIELD_LEN("value"));
    if (ts_node_is_null(val) || strcmp(ts_node_type(val), "new_expression") != 0)
        return cbm_type_unknown();
    const CBMType *nt = ts_new_expression_type(ctx, val);
    return nt ? nt : cbm_type_unknown();
}

/* A constructor parameter is a TS parameter property, i.e. also declares a
 * class field, iff it carries an accessibility modifier, `readonly` or
 * `override`. */
static bool ts_param_is_property(TSNode p) {
    uint32_t pc = ts_node_child_count(p);
    for (uint32_t ci = 0; ci < pc; ci++) {
        const char *ck = ts_node_type(ts_node_child(p, ci));
        if (strcmp(ck, "accessibility_modifier") == 0 || strcmp(ck, "readonly") == 0 ||
            strcmp(ck, "override_modifier") == 0)
            return true;
    }
    return false;
}

/* Append the parameter properties of a `constructor` method_definition to
 * the field arrays (#514): `constructor(private readonly svc: Svc)` declares
 * field `svc: Svc`, the dominant NestJS injection shape. Any other member is
 * ignored. Returns the new field count. */
static int ts_collect_param_properties(TSLSPContext *ctx, TSNode m, const char **names,
                                       const CBMType **types, int count, int cap) {
    TSNode mname = ts_node_child_by_field_name(m, "name", TS_LSP_FIELD_LEN("name"));
    char *mnm = ts_node_is_null(mname) ? NULL : node_text(ctx, mname);
    if (!mnm || strcmp(mnm, "constructor") != 0)
        return count;
    TSNode params = ts_node_child_by_field_name(m, "parameters", TS_LSP_FIELD_LEN("parameters"));
    uint32_t pnc = ts_node_is_null(params) ? 0 : ts_node_named_child_count(params);
    for (uint32_t pi = 0; pi < pnc && count < cap; pi++) {
        TSNode p = ts_node_named_child(params, pi);
        const char *pk = ts_node_type(p);
        if ((strcmp(pk, "required_parameter") != 0 && strcmp(pk, "optional_parameter") != 0) ||
            !ts_param_is_property(p))
            continue;
        TSNode pat = ts_node_child_by_field_name(p, "pattern", TS_LSP_FIELD_LEN("pattern"));
        if (ts_node_is_null(pat) || strcmp(ts_node_type(pat), "identifier") != 0)
            continue;
        char *pnm = node_text(ctx, pat);
        if (!pnm)
            continue;
        names[count] = pnm;
        types[count] = ts_annotation_field_type(ctx, p);
        count++;
    }
    return count;
}

static bool ts_node_has_accessor_keyword(TSNode m, const char *keyword) {
    uint32_t cc = ts_node_child_count(m);
    for (uint32_t ci = 0; ci < cc; ci++) {
        TSNode c = ts_node_child(m, ci);
        if (!ts_node_is_named(c) && strcmp(ts_node_type(c), keyword) == 0) {
            return true;
        }
    }
    return false;
}

static bool ts_node_is_getter(TSNode m) {
    return ts_node_has_accessor_keyword(m, "get");
}

static bool ts_node_is_setter(TSNode m) {
    return ts_node_has_accessor_keyword(m, "set");
}

/* Return the declared type of a getter `method_definition` (`get prop(): T`),
 * or unknown for ordinary methods, setters, or untyped getters. */
static const CBMType *ts_getter_return_type(TSLSPContext *ctx, TSNode m) {
    if (!ts_node_is_getter(m))
        return cbm_type_unknown();
    TSNode rnode = ts_node_child_by_field_name(m, "return_type", TS_LSP_FIELD_LEN("return_type"));
    if (ts_node_is_null(rnode))
        return cbm_type_unknown();
    TSNode tn =
        strcmp(ts_node_type(rnode), "type_annotation") == 0 ? ts_node_named_child(rnode, 0) : rnode;
    return ts_node_is_null(tn) ? cbm_type_unknown() : ts_parse_type_node(ctx, tn);
}

// AST sweep: walk class/interface bodies to collect field names+types and refine
// embedded_types / type_param_names.
static void ast_sweep_shapes(TSLSPContext *ctx, TSNode root, CBMTypeRegistry *reg) {
    if (ts_node_is_null(root) || !reg)
        return;
    uint32_t kn = 0;
    TSNode *kids = collect_children(ctx->arena, root, &kn);

    for (uint32_t i = 0; i < kn; i++) {
        TSNode n = kids[i];
        const char *k = ts_node_type(n);
        TSNode decl = n;
        if (strcmp(k, "export_statement") == 0) {
            // Look for declaration field.
            TSNode d =
                ts_node_child_by_field_name(n, "declaration", TS_LSP_FIELD_LEN("declaration"));
            if (!ts_node_is_null(d)) {
                decl = d;
                k = ts_node_type(decl);
            }
        }

        if (strcmp(k, "type_alias_declaration") == 0) {
            TSNode name = ts_node_child_by_field_name(decl, "name", TS_LSP_FIELD_LEN("name"));
            TSNode val = ts_node_child_by_field_name(decl, "value", TS_LSP_FIELD_LEN("value"));
            if (ts_node_is_null(name) || ts_node_is_null(val) || !ctx->module_qn)
                continue;
            char *nm = node_text(ctx, name);
            if (!nm)
                continue;
            const char *qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, nm);
            // alias_of: resolved to QN if it's a NAMED text we can qualify.
            char *val_text = node_text(ctx, val);
            const char *alias_qn = NULL;
            if (val_text && val_text[0] && strchr(val_text, ' ') == NULL &&
                strchr(val_text, '|') == NULL && strchr(val_text, '&') == NULL) {
                if (strchr(val_text, '.') == NULL && val_text[0] >= 'A' && val_text[0] <= 'Z') {
                    alias_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, val_text);
                } else {
                    alias_qn = cbm_arena_strdup(ctx->arena, val_text);
                }
            }
            // Find or insert.
            CBMRegisteredType *known = cbm_registry_first_own_type(reg, qn);
            if (known && alias_qn)
                known->alias_of = alias_qn;
            if (!known) {
                CBMRegisteredType rt;
                memset(&rt, 0, sizeof(rt));
                rt.qualified_name = qn;
                rt.short_name = nm;
                rt.alias_of = alias_qn;
                cbm_registry_add_type(reg, rt);
            }
            continue;
        }

        if (strcmp(k, "class_declaration") != 0 && strcmp(k, "interface_declaration") != 0) {
            continue;
        }

        TSNode name_node = ts_node_child_by_field_name(decl, "name", TS_LSP_FIELD_LEN("name"));
        TSNode body = ts_node_child_by_field_name(decl, "body", TS_LSP_FIELD_LEN("body"));
        if (ts_node_is_null(name_node) || ts_node_is_null(body) || !ctx->module_qn)
            continue;
        char *cname = node_text(ctx, name_node);
        if (!cname)
            continue;
        const char *class_qn = cbm_arena_sprintf(ctx->arena, "%s.%s", ctx->module_qn, cname);

        // Find the registered type and augment with fields.
        CBMRegisteredType *rt = cbm_registry_first_own_type(reg, class_qn);
        if (!rt)
            continue;

        const char *field_names[64] = {0};
        const CBMType *field_types[64] = {0};
        int field_count = 0;
        // Interface method signatures we need to register as separate funcs.
        const char *iface_method_names[64] = {0};
        const char *iface_method_qns[64] = {0};
        int iface_method_count = 0;
        bool is_interface = (strcmp(k, "interface_declaration") == 0);
        int iface_existing[63];
        int iface_existing_count = 0;
        if (is_interface) {
            for (int fi = 0; fi < reg->func_count && iface_existing_count < 63; fi++) {
                const CBMRegisteredFunc *func = &reg->funcs[fi];
                if (func->receiver_type && strcmp(func->receiver_type, class_qn) == 0)
                    iface_existing[iface_existing_count++] = fi;
            }
        }

        uint32_t bnc = ts_node_named_child_count(body);
        for (uint32_t bi = 0; bi < bnc && field_count < 63; bi++) {
            TSNode m = ts_node_named_child(body, bi);
            if (ts_node_is_null(m))
                continue;
            const char *mk = ts_node_type(m);

            // public_field_definition: TS class fields.
            // property_signature: interface fields. Interface fields can be either
            // a bare property (string name) OR a callable property (function-type field).
            if (strcmp(mk, "public_field_definition") == 0 ||
                strcmp(mk, "property_signature") == 0) {
                TSNode fname = ts_node_child_by_field_name(m, "name", TS_LSP_FIELD_LEN("name"));
                if (ts_node_is_null(fname))
                    continue;
                char *fnm = node_text(ctx, fname);
                if (!fnm)
                    continue;
                field_names[field_count] = fnm;
                field_types[field_count] = ts_field_decl_type(ctx, m);
                field_count++;
                continue;
            }

            // Constructor parameter properties and typed getters are class fields too (#514,
            // #3009).
            if (!is_interface && strcmp(mk, "method_definition") == 0) {
                const CBMType *getter_type = ts_getter_return_type(ctx, m);
                if (!cbm_type_is_unknown(getter_type)) {
                    TSNode gname = ts_node_child_by_field_name(m, "name", TS_LSP_FIELD_LEN("name"));
                    char *gnm = ts_node_is_null(gname) ? NULL : node_text(ctx, gname);
                    if (gnm) {
                        field_names[field_count] = gnm;
                        field_types[field_count] = getter_type;
                        field_count++;
                    }
                }
                field_count =
                    ts_collect_param_properties(ctx, m, field_names, field_types, field_count, 63);
                continue;
            }

            // Interface method signature: `methodName(params): ReturnType;`
            // Or class method declaration in `.d.ts` ambient mode.
            if (is_interface && (strcmp(mk, "method_signature") == 0)) {
                if (ts_node_is_setter(m) || iface_method_count >= 63)
                    continue;
                TSNode mname = ts_node_child_by_field_name(m, "name", TS_LSP_FIELD_LEN("name"));
                if (ts_node_is_null(mname))
                    continue;
                char *mnm = node_text(ctx, mname);
                if (!mnm)
                    continue;

                int min_params = -1;
                const CBMType *sig = interface_method_signature_from_ast(ctx, m, &min_params);

                const char *mqn = cbm_arena_sprintf(ctx->arena, "%s.%s", class_qn, mnm);
                iface_method_names[iface_method_count] = mnm;
                iface_method_qns[iface_method_count] = mqn;
                iface_method_count++;

                // Refine each extracted occurrence once; duplicate registrations
                // would let overload lookup select the unrefined signature.
                CBMRegisteredFunc *existing = NULL;
                for (int ei = 0; ei < iface_existing_count; ei++) {
                    int fi = iface_existing[ei];
                    if (fi >= 0 && reg->funcs[fi].qualified_name &&
                        strcmp(reg->funcs[fi].qualified_name, mqn) == 0) {
                        existing = &reg->funcs[fi];
                        iface_existing[ei] = -1;
                        break;
                    }
                }
                if (existing) {
                    existing->signature = sig;
                    existing->min_params = min_params;
                    continue;
                }

                CBMRegisteredFunc rf;
                memset(&rf, 0, sizeof(rf));
                rf.qualified_name = mqn;
                rf.short_name = mnm;
                rf.receiver_type = class_qn;
                rf.signature = sig;
                rf.min_params = min_params;
                if (ts_node_is_getter(m)) {
                    rf.flags |= CBM_FUNC_FLAG_PROPERTY;
                }
                cbm_registry_add_func(reg, rf);
            }
        }
        if (field_count > 0) {
            const char **fn_arr = (const char **)cbm_arena_alloc(
                ctx->arena, (size_t)(field_count + 1) * sizeof(const char *));
            const CBMType **ft_arr = (const CBMType **)cbm_arena_alloc(
                ctx->arena, (size_t)(field_count + 1) * sizeof(const CBMType *));
            if (fn_arr && ft_arr) {
                for (int j = 0; j < field_count; j++) {
                    fn_arr[j] = field_names[j];
                    ft_arr[j] = field_types[j];
                }
                fn_arr[field_count] = NULL;
                ft_arr[field_count] = NULL;
                rt->field_names = fn_arr;
                rt->field_types = ft_arr;
            }
        }

        // Attach interface method names/qns to the registered type.
        if (iface_method_count > 0) {
            const char **mn_arr = (const char **)cbm_arena_alloc(
                ctx->arena, (size_t)(iface_method_count + 1) * sizeof(const char *));
            const char **mq_arr = (const char **)cbm_arena_alloc(
                ctx->arena, (size_t)(iface_method_count + 1) * sizeof(const char *));
            if (mn_arr && mq_arr) {
                for (int j = 0; j < iface_method_count; j++) {
                    mn_arr[j] = iface_method_names[j];
                    mq_arr[j] = iface_method_qns[j];
                }
                mn_arr[iface_method_count] = NULL;
                mq_arr[iface_method_count] = NULL;
                rt->method_names = mn_arr;
                rt->method_qns = mq_arr;
            }
        }
    }
}

static void ts_mark_lexical_call(CBMCall *call, const CBMResolvedCall *blocked) {
    if (!blocked || call->source_origin != blocked->source_origin || !call->callee_name ||
        !call->enclosing_func_qn || !blocked->caller_qn || !blocked->callee_qn ||
        call->site_start_byte != blocked->site_start_byte ||
        call->site_end_byte != blocked->site_end_byte ||
        strcmp(blocked->caller_qn, call->enclosing_func_qn) != 0)
        return;
    const char *call_leaf = strrchr(call->callee_name, '.');
    const char *blocked_leaf = strrchr(blocked->callee_qn, '.');
    if (strcmp(call_leaf ? call_leaf + 1 : call->callee_name,
               blocked_leaf ? blocked_leaf + 1 : blocked->callee_qn) == 0) {
        if (strcmp(blocked->reason, "dynamic_callable_target_unknown") == 0) {
            /* The lexical walk can prove a callback or identify its producer before
             * cross-file resolution. Both passes check that origin against the target. */
            if (!call->js_local_target && !call->js_producer_call &&
                !(call->js_loader && !call->callee_is_locally_bound))
                call->requires_lsp_resolution = true;
        } else {
            call->suppress_name_fallback = true;
        }
    }
}

static void ts_mark_lexical_calls(CBMArena *arena, CBMFileResult *result) {
    CBMHashTable *blocked_sites = NULL;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        CBMResolvedCall *resolved = &result->resolved_calls.items[i];
        if (resolved->kind != CBM_RESOLVED_INVOCATION ||
            resolved->source_origin != CBM_SOURCE_ORIGIN_RAW || !resolved->reason ||
            (strcmp(resolved->reason, "dynamic_callable_target_unknown") != 0 &&
             strcmp(resolved->reason, "external_symbol_not_indexed") != 0 &&
             strcmp(resolved->reason, "method_not_in_registry") != 0 &&
             strcmp(resolved->reason, "module_symbol_not_in_registry") != 0 &&
             strcmp(resolved->reason, "import_symbol_not_in_registry") != 0) ||
            resolved->site_end_byte <= resolved->site_start_byte)
            continue;
        if (!blocked_sites)
            blocked_sites = cbm_ht_create(0);
        const char *key = cbm_arena_sprintf(arena, "%u:%u", resolved->site_start_byte,
                                           resolved->site_end_byte);
        cbm_ht_set(blocked_sites, key, resolved);
        if (!key || cbm_ht_get(blocked_sites, key) != resolved) {
            for (int c = 0; c < result->calls.count; c++)
                ts_mark_lexical_call(&result->calls.items[c], resolved);
        }
    }
    if (!blocked_sites)
        return;
    for (int i = 0; i < result->calls.count; i++) {
        CBMCall *call = &result->calls.items[i];
        char key[32];
        snprintf(key, sizeof(key), "%u:%u", call->site_start_byte, call->site_end_byte);
        ts_mark_lexical_call(call, cbm_ht_get(blocked_sites, key));
    }
    cbm_ht_free(blocked_sites);
}

static bool ts_file_needs_library(TSNode root, const char *source, int source_len) {
    bool found = false;
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (node_kind_is(node, "identifier")) {
            uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
            for (size_t i = 0; end <= (uint32_t)source_len &&
                               i < sizeof(ts_lib_bindings) / sizeof(ts_lib_bindings[0]); i++) {
                const TSLibBinding *binding = &ts_lib_bindings[i];
                if (!binding->owner[0] && binding->env == 3 &&
                    strlen(binding->name) == end - start &&
                    memcmp(source + start, binding->name, end - start) == 0) {
                    found = true;
                    goto finished;
                }
            }
        }
        if (node_kind_is(node, "string")) {
            TSNode parent = ts_node_parent(node);
            bool module_source = node_kind_is(parent, "import_statement");
            if (node_kind_is(parent, "arguments")) {
                TSNode call = ts_node_parent(parent);
                TSNode function = ts_node_child_by_field_name(call, "function",
                                                              TS_LSP_FIELD_LEN("function"));
                if (node_kind_is(function, "identifier")) {
                    uint32_t start = ts_node_start_byte(function), end = ts_node_end_byte(function);
                    module_source = end <= (uint32_t)source_len && end - start == 7 &&
                                    memcmp(source + start, "require", 7) == 0;
                }
            }
            uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
            if (module_source && end <= (uint32_t)source_len && end > start + 1 &&
                end - start < 128) {
                char module[128] = {0};
                memcpy(module, source + start + 1, end - start - 2);
                if (ts_library_module(module) || ts_module_is_node_builtin(module)) {
                    found = true;
                    break;
                }
            }
        }
        if (ts_tree_cursor_goto_first_child(&cursor))
            continue;
        for (;;) {
            if (ts_tree_cursor_goto_next_sibling(&cursor))
                break;
            if (!ts_tree_cursor_goto_parent(&cursor))
                goto finished;
        }
    }
finished:
    ts_tree_cursor_delete(&cursor);
    return found;
}

void cbm_run_ts_lsp(CBMArena *arena, CBMFileResult *result, const char *source, int source_len,
                    TSNode root, bool js_mode, bool jsx_mode, bool dts_mode,
                    const char *caller_scope_qn) {
    if (!arena || !result || !source || ts_node_is_null(root))
        return;
    ts_type_budget_reset((size_t)source_len);

    // Diagnostic / benchmarking knob: setting `CBM_LSP_DISABLED=1` skips the resolver.
    // This is used by the baseline-vs-LSP comparison tests to measure how many calls
    // the LSP-augmented path adds over plain tree-sitter extraction.
    const char *disabled = getenv("CBM_LSP_DISABLED");
    if (disabled && disabled[0] && disabled[0] != '0')
        return;

    CBMTypeRegistry reg;
    cbm_registry_init(&reg, arena);
    cbm_ts_stdlib_register(&reg, arena);
    if (ts_file_needs_library(root, source, source_len))
        ts_library_register(&reg, arena);
    /* The passes below ask about every definition of the file, while it fills and
     * after. It is indexed once its defs are in, with the first registration
     * answering as a scan does, and what the passes add after that is found by
     * name behind the index. The index memory is scratch: nothing reads it later. */
    reg.index_first_registered = true;
    CBMArena idx_arena;
    cbm_arena_init_lazy(&idx_arena, TS_SCRATCH_ARENA_BLOCK);
    reg.tail_arena = &idx_arena;
    register_file_defs(arena, &reg, result, result->module_qn);
    cbm_registry_finalize_into(&reg, &idx_arena);

    TSLSPContext ctx;
    ts_lsp_init(&ctx, arena, source, source_len, &reg, result->module_qn, js_mode, jsx_mode,
                dts_mode, &result->resolved_calls);
    ctx.caller_scope_qn = caller_scope_qn;
    ctx.js_object_owners = cbm_js_object_owners(arena, &result->defs);
    ctx.file_defs = &result->defs;
    ctx.usages = &result->usages;

    // Add imports early so type-resolution passes can rewrite NAMED references that
    // refer to imported symbols. ts_parse_type_node consults these via
    // resolve_type_with_imports.
    for (int i = 0; i < result->imports.count; i++) {
        const CBMImport *imp = &result->imports.items[i];
        if (imp->local_name && imp->module_path) {
            ts_lsp_add_import(&ctx, imp->local_name, imp->module_path);
        }
    }
    ts_collect_require_sites(&ctx, &result->imports);
    ts_lsp_collect_import_aliases(&ctx, root);
    ts_collect_written_functions(&ctx, root);

    ast_sweep_shapes(&ctx, root, &reg);
    refine_ast_signatures(&ctx, root, &reg);
    apply_jsdoc_signatures(&ctx, root, &reg);
    infer_implicit_returns(&ctx, root, &reg);

    ts_lsp_process_file(&ctx, root);
    ts_mark_lexical_calls(arena, result);
    cbm_arena_destroy(&idx_arena);
}

// ── Cross-file entry point (Phase 3) ──────────────────────────────────────────

/* Register a batch of CBMLSPDef[] into a registry. Mirrors the inline
 * loop in cbm_run_ts_lsp_cross — KEEP IN SYNC. Shared by the Tier 2
 * pre-built registry builder + per-file overlay builder. Def-driven
 * (return/field/embedded/method info from def strings). */
static void ts_register_lsp_defs(CBMArena *arena, CBMTypeRegistry *reg, CBMLSPDef *defs,
                                 int def_count) {
    for (int i = 0; i < def_count; i++) {
        const CBMLSPDef *d = &defs[i];
        if (!d->qualified_name || !d->short_name || !d->label)
            continue;

        if (strcmp(d->label, "Class") == 0 || strcmp(d->label, "Interface") == 0) {
            CBMRegisteredType rt;
            memset(&rt, 0, sizeof(rt));
            rt.qualified_name = d->qualified_name;
            rt.short_name = d->short_name;
            rt.is_interface = (strcmp(d->label, "Interface") == 0);
            if (d->embedded_types && d->embedded_types[0]) {
                int n = 1;
                for (const char *s = d->embedded_types; *s; s++)
                    if (*s == '|')
                        n++;
                const char **arr =
                    (const char **)cbm_arena_alloc(arena, (size_t)(n + 1) * sizeof(const char *));
                if (arr) {
                    int idx = 0;
                    const char *start = d->embedded_types;
                    for (const char *s = d->embedded_types;; s++) {
                        if (*s == '|' || *s == '\0') {
                            arr[idx++] = cbm_arena_strndup(arena, start, (size_t)(s - start));
                            if (*s == '\0')
                                break;
                            start = s + 1;
                        }
                    }
                    arr[idx] = NULL;
                    rt.embedded_types = arr;
                }
            }
            if (d->field_defs && d->field_defs[0]) {
                int n = 1;
                for (const char *s = d->field_defs; *s; s++)
                    if (*s == '|')
                        n++;
                const char **fn_arr =
                    (const char **)cbm_arena_alloc(arena, (size_t)(n + 1) * sizeof(const char *));
                const CBMType **ft_arr = (const CBMType **)cbm_arena_alloc(
                    arena, (size_t)(n + 1) * sizeof(const CBMType *));
                if (fn_arr && ft_arr) {
                    int idx = 0;
                    const char *start = d->field_defs;
                    for (const char *s = d->field_defs;; s++) {
                        if (*s == '|' || *s == '\0') {
                            char *pair = cbm_arena_strndup(arena, start, (size_t)(s - start));
                            char *colon = pair ? strchr(pair, ':') : NULL;
                            if (pair && colon) {
                                *colon = '\0';
                                fn_arr[idx] = pair;
                                ft_arr[idx] =
                                    parse_ts_type_text(arena, colon + 1, d->def_module_qn);
                                idx++;
                            }
                            if (*s == '\0')
                                break;
                            start = s + 1;
                        }
                    }
                    fn_arr[idx] = NULL;
                    ft_arr[idx] = NULL;
                    rt.field_names = fn_arr;
                    rt.field_types = ft_arr;
                }
            }
            cbm_registry_add_type(reg, rt);
            if (d->method_names_str && d->method_names_str[0]) {
                int n = 1;
                for (const char *s = d->method_names_str; *s; s++)
                    if (*s == '|')
                        n++;
                const char **mn_arr =
                    (const char **)cbm_arena_alloc(arena, (size_t)(n + 1) * sizeof(const char *));
                const char **mqn_arr =
                    (const char **)cbm_arena_alloc(arena, (size_t)(n + 1) * sizeof(const char *));
                if (mn_arr && mqn_arr) {
                    int idx = 0;
                    const char *start = d->method_names_str;
                    for (const char *s = d->method_names_str;; s++) {
                        if (*s == '|' || *s == '\0') {
                            char *m = cbm_arena_strndup(arena, start, (size_t)(s - start));
                            mn_arr[idx] = m;
                            mqn_arr[idx] = cbm_arena_sprintf(arena, "%s.%s", d->qualified_name, m);
                            idx++;
                            if (*s == '\0')
                                break;
                            start = s + 1;
                        }
                    }
                    mn_arr[idx] = NULL;
                    mqn_arr[idx] = NULL;
                    if (reg->type_count > 0) {
                        CBMRegisteredType *rt_just = &reg->types[reg->type_count - 1];
                        rt_just->method_names = mn_arr;
                        rt_just->method_qns = mqn_arr;
                    }
                }
            }
        } else if (strcmp(d->label, "Function") == 0 || strcmp(d->label, "Method") == 0) {
            /* Setters (`set prop(v)`) are never callable methods or value reads;
             * registering them shadows a paired getter sharing the same QN and
             * lets destructuring / value-ref lookups treat them as methods. */
            if (strcmp(d->label, "Method") == 0 && d->is_setter) {
                continue;
            }
            CBMRegisteredFunc rf;
            memset(&rf, 0, sizeof(rf));
            rf.qualified_name = d->qualified_name;
            rf.short_name = d->short_name;
            rf.min_params = -1;
            const CBMType **rets = NULL;
            if (d->return_types && d->return_types[0]) {
                int n = 1;
                for (const char *s = d->return_types; *s; s++)
                    if (*s == '|')
                        n++;
                rets = (const CBMType **)cbm_arena_alloc(arena,
                                                         (size_t)(n + 1) * sizeof(const CBMType *));
                if (rets) {
                    int idx = 0;
                    const char *start = d->return_types;
                    for (const char *s = d->return_types;; s++) {
                        if (*s == '|' || *s == '\0') {
                            char *part = cbm_arena_strndup(arena, start, (size_t)(s - start));
                            rets[idx++] = parse_ts_type_text(arena, part, d->def_module_qn);
                            if (*s == '\0')
                                break;
                            start = s + 1;
                        }
                    }
                    rets[idx] = NULL;
                }
            }
            CBMTSLSPSignatureParserContext param_parser_ctx = {d->def_module_qn};
            const CBMType **params = cbm_type_materialize_signature_params(
                arena, d->signature_param_types, d->signature_param_count,
                cbm_ts_lsp_parse_signature_param_text, &param_parser_ctx);
            rf.signature = cbm_type_func(arena, NULL, params, rets);
            if (strcmp(d->label, "Method") == 0 && d->receiver_type) {
                rf.receiver_type = d->receiver_type;
            }
            if (strcmp(d->label, "Method") == 0 && d->is_getter) {
                rf.flags |= CBM_FUNC_FLAG_PROPERTY;
            }
            cbm_registry_add_func(reg, rf);
        }
    }
}

/* Tier 2: build a project-wide TS/JS/TSX registry ONCE from all defs
 * (filters by lang). Shared READ-ONLY *base* across resolve workers.
 * Per-file overlays (built by cbm_run_ts_lsp_cross_with_registry)
 * chain to this via the registry fallback pointer. */
CBMTypeRegistry *cbm_ts_build_cross_registry(CBMArena *arena, CBMLSPDef *defs, int def_count) {
    if (!arena)
        return NULL;
    CBMTypeRegistry *reg = (CBMTypeRegistry *)cbm_arena_alloc(arena, sizeof(*reg));
    if (!reg)
        return NULL;
    cbm_registry_init(reg, arena);
    cbm_ts_stdlib_register(reg, arena);
    ts_library_register(reg, arena);
    /* Budget scales with the def volume this build parses type texts for. */
    ts_type_budget_reset((uint64_t)(def_count > 0 ? def_count : 1) * 1024);
    for (int i = 0; i < def_count; i++) {
        CBMLSPDef *d = &defs[i];
        if (d->lang != CBM_LANG_JAVASCRIPT && d->lang != CBM_LANG_TYPESCRIPT &&
            d->lang != CBM_LANG_TSX) {
            continue;
        }
        ts_register_lsp_defs(arena, reg, d, 1);
    }
    cbm_registry_finalize(reg);
    reg->read_only = true; /* seal: shared Tier-2 registry is read-only during resolve */
    return reg;
}

/* Tier 2 per-file resolve. Builds a SMALL per-file overlay registry P
 * containing only this file's own-module defs (so the AST refinement
 * passes — which mutate type shapes/aliases of locally-declared types
 * — operate on P, not the shared base). P chains to the shared base
 * `reg` for cross-file + stdlib lookups. This preserves the per-file
 * AST refinement quality while avoiding re-registering imported
 * modules' defs in every file. */
void cbm_run_ts_lsp_cross_with_registry(CBMArena *arena, const char *source, int source_len,
                                        const char *module_qn, bool js_mode, bool jsx_mode,
                                        bool dts_mode, CBMTypeRegistry *reg, CBMLSPDef *defs,
                                        int def_count, const char **import_names,
                                        const char **import_qns, int import_count,
                                        TSTree *cached_tree, CBMResolvedCallArray *out) {
    cbm_run_ts_lsp_cross_with_registry_scoped(
        arena, source, source_len, module_qn, module_qn, js_mode, jsx_mode, dts_mode, reg, defs,
        def_count, import_names, import_qns, import_count, cached_tree, out);
}

void cbm_run_ts_lsp_cross_with_registry_scoped(CBMArena *arena, const char *source, int source_len,
                                               const char *module_qn, const char *caller_scope_qn,
                                               bool js_mode, bool jsx_mode, bool dts_mode,
                                               CBMTypeRegistry *reg, CBMLSPDef *defs, int def_count,
                                               const char **import_names, const char **import_qns,
                                               int import_count, TSTree *cached_tree,
                                               CBMResolvedCallArray *out) {
    cbm_run_ts_lsp_cross_with_compiler_scoped(arena, source, source_len, module_qn, caller_scope_qn,
                                              js_mode, jsx_mode, dts_mode, reg, defs, def_count,
                                              import_names, import_qns, import_count, cached_tree,
                                              out, NULL, NULL, NULL, NULL, NULL);
}

void cbm_run_ts_lsp_cross_with_compiler(
    CBMArena *arena, const char *source, int source_len, const char *module_qn, bool js_mode,
    bool jsx_mode, bool dts_mode, CBMTypeRegistry *reg, CBMLSPDef *defs, int def_count,
    const char **import_names, const char **import_qns, int import_count, TSTree *cached_tree,
    CBMResolvedCallArray *out, const CBMCompilerFacts *facts, const char *rel_path,
    const char *sha256, const CBMDefArray *file_defs) {
    cbm_run_ts_lsp_cross_with_compiler_scoped(arena, source, source_len, module_qn, module_qn,
                                              js_mode, jsx_mode, dts_mode, reg, defs, def_count,
                                              import_names, import_qns, import_count, cached_tree,
                                              out, facts, rel_path, sha256, file_defs, NULL);
}

void cbm_run_ts_lsp_cross_with_compiler_scoped(
    CBMArena *arena, const char *source, int source_len, const char *module_qn,
    const char *caller_scope_qn, bool js_mode, bool jsx_mode, bool dts_mode, CBMTypeRegistry *reg,
    CBMLSPDef *defs, int def_count, const char **import_names, const char **import_qns,
    int import_count, TSTree *cached_tree, CBMResolvedCallArray *out, const CBMCompilerFacts *facts,
    const char *rel_path, const char *sha256, const CBMDefArray *file_defs,
    const CBMImportArray *file_imports) {
    if (!arena || !out || !reg)
        return;

    char current_sha256[65];
    if (facts) {
        if (!source || source_len < 0)
            return;
        cbm_sha256_hex(source, (size_t)source_len, current_sha256);
        if (!rel_path || !sha256 || strcmp(current_sha256, sha256) != 0)
            facts = NULL;
    }
    ts_type_budget_reset((size_t)source_len);

    /* Per-file overlay: register only the file's own-module defs so the
     * AST passes can refine them. Imports/stdlib resolve via fallback. */
    CBMTypeRegistry overlay;
    cbm_registry_init(&overlay, arena);
    overlay.fallback = reg;
    for (int i = 0; i < def_count; i++) {
        CBMLSPDef *d = &defs[i];
        const char *dm = d->def_module_qn ? d->def_module_qn : "";
        if (module_qn && strcmp(dm, module_qn) == 0) {
            ts_register_lsp_defs(arena, &overlay, d, 1);
        }
    }

    TSTree *tree = cached_tree;
    bool owns_tree = false;
    if (!tree) {
        if (!source || source_len <= 0)
            return;
        TSParser *parser = ts_parser_new();
        if (!parser)
            return;
        const TSLanguage *lang =
            jsx_mode ? (js_mode ? tree_sitter_javascript() : tree_sitter_tsx())
                     : (js_mode ? tree_sitter_javascript() : tree_sitter_typescript());
        ts_parser_set_language(parser, lang);
        tree = cbm_parse_source(parser, source, (uint32_t)source_len, (TSParseOptions){0});
        ts_parser_delete(parser);
        if (!tree)
            return;
        owns_tree = true;
    }
    TSNode root = ts_tree_root_node(tree);
    if (ts_node_is_null(root)) {
        if (owns_tree)
            ts_tree_delete(tree);
        return;
    }

    cbm_registry_finalize(&overlay);

    TSLSPContext ctx;
    ts_lsp_init(&ctx, arena, source, source_len, &overlay, module_qn, js_mode, jsx_mode, dts_mode,
                out);
    ctx.caller_scope_qn = caller_scope_qn;
    ctx.js_object_owners = cbm_js_object_owners(arena, file_defs);
    ctx.file_defs = file_defs;
    ctx.cross_file_mode = true;
    for (int i = 0; i < import_count; i++) {
        if (import_names && import_qns && import_names[i] && import_qns[i]) {
            ts_lsp_add_import(&ctx, import_names[i], import_qns[i]);
        }
    }
    ts_collect_require_sites(&ctx, file_imports);
    ts_lsp_collect_import_aliases(&ctx, root);
    ts_collect_written_functions(&ctx, root);

    ast_sweep_shapes(&ctx, root, &overlay);
    refine_ast_signatures(&ctx, root, &overlay);
    apply_jsdoc_signatures(&ctx, root, &overlay);
    infer_implicit_returns(&ctx, root, &overlay);

    if (facts && cbm_compiler_facts_merge_registry(facts, &overlay, rel_path)) {
        ctx.compiler_facts = facts;
        ctx.compiler_path = rel_path;
        ctx.compiler_sha256 = sha256;
        cbm_registry_finalize(&overlay);
    }

    ts_lsp_process_file(&ctx, root);

    if (owns_tree)
        ts_tree_delete(tree);
}

void cbm_run_ts_lsp_cross_scoped(CBMArena *arena, const char *source, int source_len,
                                 const char *module_qn, const char *caller_scope_qn, bool js_mode,
                                 bool jsx_mode, bool dts_mode, CBMLSPDef *defs, int def_count,
                                 const char **import_names, const char **import_qns,
                                 int import_count, TSTree *cached_tree, CBMResolvedCallArray *out) {
    cbm_run_ts_lsp_cross_for_file_scoped(arena, source, source_len, module_qn, caller_scope_qn,
                                         js_mode, jsx_mode, dts_mode, defs, def_count, import_names,
                                         import_qns, import_count, cached_tree, out, NULL, NULL);
}

void cbm_run_ts_lsp_cross_for_file(
    CBMArena *arena, const char *source, int source_len, const char *module_qn, bool js_mode,
    bool jsx_mode, bool dts_mode, CBMLSPDef *defs, int def_count, const char **import_names,
    const char **import_qns, int import_count, TSTree *cached_tree, CBMResolvedCallArray *out,
    const CBMDefArray *file_defs) {
    cbm_run_ts_lsp_cross_for_file_scoped(
        arena, source, source_len, module_qn, module_qn, js_mode, jsx_mode, dts_mode, defs,
        def_count, import_names, import_qns, import_count, cached_tree, out, file_defs, NULL);
}

void cbm_run_ts_lsp_cross_for_file_scoped(CBMArena *arena, const char *source, int source_len,
                                          const char *module_qn, const char *caller_scope_qn,
                                          bool js_mode, bool jsx_mode, bool dts_mode,
                                          CBMLSPDef *defs, int def_count, const char **import_names,
                                          const char **import_qns, int import_count,
                                          TSTree *cached_tree, CBMResolvedCallArray *out,
                                          const CBMDefArray *file_defs,
                                          const CBMImportArray *file_imports) {
    if (!arena || !out)
        return;

    atomic_fetch_add(&g_ts_full_reg_builds, 1);
    ts_type_budget_reset((size_t)source_len);
    CBMTypeRegistry reg;
    cbm_registry_init(&reg, arena);
    cbm_ts_stdlib_register(&reg, arena);

    // Register cross-file defs.
    for (int i = 0; i < def_count; i++) {
        const CBMLSPDef *d = &defs[i];
        if (!d->qualified_name || !d->short_name || !d->label)
            continue;

        if (strcmp(d->label, "Class") == 0 || strcmp(d->label, "Interface") == 0) {
            CBMRegisteredType rt;
            memset(&rt, 0, sizeof(rt));
            rt.qualified_name = d->qualified_name;
            rt.short_name = d->short_name;
            rt.is_interface = (strcmp(d->label, "Interface") == 0);
            // Embedded types (extends list) — pipe-separated.
            if (d->embedded_types && d->embedded_types[0]) {
                int n = 1;
                for (const char *s = d->embedded_types; *s; s++)
                    if (*s == '|')
                        n++;
                const char **arr =
                    (const char **)cbm_arena_alloc(arena, (size_t)(n + 1) * sizeof(const char *));
                if (arr) {
                    int idx = 0;
                    const char *start = d->embedded_types;
                    for (const char *s = d->embedded_types;; s++) {
                        if (*s == '|' || *s == '\0') {
                            arr[idx++] = cbm_arena_strndup(arena, start, (size_t)(s - start));
                            if (*s == '\0')
                                break;
                            start = s + 1;
                        }
                    }
                    arr[idx] = NULL;
                    rt.embedded_types = arr;
                }
            }
            // Field defs (interface members, "name:type|name:type").
            if (d->field_defs && d->field_defs[0]) {
                int n = 1;
                for (const char *s = d->field_defs; *s; s++)
                    if (*s == '|')
                        n++;
                const char **fn_arr =
                    (const char **)cbm_arena_alloc(arena, (size_t)(n + 1) * sizeof(const char *));
                const CBMType **ft_arr = (const CBMType **)cbm_arena_alloc(
                    arena, (size_t)(n + 1) * sizeof(const CBMType *));
                if (fn_arr && ft_arr) {
                    int idx = 0;
                    const char *start = d->field_defs;
                    for (const char *s = d->field_defs;; s++) {
                        if (*s == '|' || *s == '\0') {
                            char *pair = cbm_arena_strndup(arena, start, (size_t)(s - start));
                            char *colon = pair ? strchr(pair, ':') : NULL;
                            if (pair && colon) {
                                *colon = '\0';
                                fn_arr[idx] = pair;
                                ft_arr[idx] =
                                    parse_ts_type_text(arena, colon + 1, d->def_module_qn);
                                idx++;
                            }
                            if (*s == '\0')
                                break;
                            start = s + 1;
                        }
                    }
                    fn_arr[idx] = NULL;
                    ft_arr[idx] = NULL;
                    rt.field_names = fn_arr;
                    rt.field_types = ft_arr;
                }
            }
            cbm_registry_add_type(&reg, rt);
            // Method names from method_names_str.
            if (d->method_names_str && d->method_names_str[0]) {
                int n = 1;
                for (const char *s = d->method_names_str; *s; s++)
                    if (*s == '|')
                        n++;
                const char **mn_arr =
                    (const char **)cbm_arena_alloc(arena, (size_t)(n + 1) * sizeof(const char *));
                const char **mqn_arr =
                    (const char **)cbm_arena_alloc(arena, (size_t)(n + 1) * sizeof(const char *));
                if (mn_arr && mqn_arr) {
                    int idx = 0;
                    const char *start = d->method_names_str;
                    for (const char *s = d->method_names_str;; s++) {
                        if (*s == '|' || *s == '\0') {
                            char *m = cbm_arena_strndup(arena, start, (size_t)(s - start));
                            mn_arr[idx] = m;
                            mqn_arr[idx] = cbm_arena_sprintf(arena, "%s.%s", d->qualified_name, m);
                            idx++;
                            if (*s == '\0')
                                break;
                            start = s + 1;
                        }
                    }
                    mn_arr[idx] = NULL;
                    mqn_arr[idx] = NULL;
                    // Find the type we just inserted and attach.
                    if (reg.type_count > 0) {
                        CBMRegisteredType *rt_just = &reg.types[reg.type_count - 1];
                        rt_just->method_names = mn_arr;
                        rt_just->method_qns = mqn_arr;
                    }
                }
            }
        } else if (strcmp(d->label, "Function") == 0 || strcmp(d->label, "Method") == 0) {
            /* Setters (`set prop(v)`) are never callable methods or value reads;
             * registering them shadows a paired getter sharing the same QN and
             * lets destructuring / value-ref lookups treat them as methods. */
            if (strcmp(d->label, "Method") == 0 && d->is_setter) {
                continue;
            }
            CBMRegisteredFunc rf;
            memset(&rf, 0, sizeof(rf));
            rf.qualified_name = d->qualified_name;
            rf.short_name = d->short_name;
            rf.min_params = -1;
            // Return types from pipe-separated return_types text.
            const CBMType **rets = NULL;
            if (d->return_types && d->return_types[0]) {
                int n = 1;
                for (const char *s = d->return_types; *s; s++)
                    if (*s == '|')
                        n++;
                rets = (const CBMType **)cbm_arena_alloc(arena,
                                                         (size_t)(n + 1) * sizeof(const CBMType *));
                if (rets) {
                    int idx = 0;
                    const char *start = d->return_types;
                    for (const char *s = d->return_types;; s++) {
                        if (*s == '|' || *s == '\0') {
                            char *part = cbm_arena_strndup(arena, start, (size_t)(s - start));
                            rets[idx++] = parse_ts_type_text(arena, part, d->def_module_qn);
                            if (*s == '\0')
                                break;
                            start = s + 1;
                        }
                    }
                    rets[idx] = NULL;
                }
            }
            CBMTSLSPSignatureParserContext param_parser_ctx = {d->def_module_qn};
            const CBMType **params = cbm_type_materialize_signature_params(
                arena, d->signature_param_types, d->signature_param_count,
                cbm_ts_lsp_parse_signature_param_text, &param_parser_ctx);
            rf.signature = cbm_type_func(arena, NULL, params, rets);
            if (strcmp(d->label, "Method") == 0 && d->receiver_type) {
                rf.receiver_type = d->receiver_type;
            }
            if (strcmp(d->label, "Method") == 0 && d->is_getter) {
                rf.flags |= CBM_FUNC_FLAG_PROPERTY;
            }
            cbm_registry_add_func(&reg, rf);
        }
    }

    // Use cached tree if available; otherwise parse internally and own it.
    TSTree *tree = cached_tree;
    bool owns_tree = false;
    if (!tree) {
        if (!source || source_len <= 0)
            return;
        TSParser *parser = ts_parser_new();
        if (!parser)
            return;
        const TSLanguage *lang =
            jsx_mode ? (js_mode ? tree_sitter_javascript() : tree_sitter_tsx())
                     : (js_mode ? tree_sitter_javascript() : tree_sitter_typescript());
        ts_parser_set_language(parser, lang);
        tree = cbm_parse_source(parser, source, (uint32_t)source_len, (TSParseOptions){0});
        ts_parser_delete(parser);
        if (!tree)
            return;
        owns_tree = true;
    }
    TSNode root = ts_tree_root_node(tree);
    if (ts_node_is_null(root)) {
        if (owns_tree)
            ts_tree_delete(tree);
        return;
    }

    if (ts_file_needs_library(root, source, source_len))
        ts_library_register(&reg, arena);
    // Build a faux CBMFileResult so register_file_defs's downstream paths work; we don't
    // need it here because cross-file defs already came in as CBMLSPDef.
    // Finalize registry — O(1) lookups. See go_lsp.c "3c. Finalize"
    // comment for the rationale.
    cbm_registry_finalize(&reg);

    TSLSPContext ctx;
    ts_lsp_init(&ctx, arena, source, source_len, &reg, module_qn, js_mode, jsx_mode, dts_mode, out);
    ctx.caller_scope_qn = caller_scope_qn;
    ctx.js_object_owners = cbm_js_object_owners(arena, file_defs);
    ctx.file_defs = file_defs;
    ctx.cross_file_mode = true;

    // Add imports early so type passes can resolve imported types.
    for (int i = 0; i < import_count; i++) {
        if (import_names && import_qns && import_names[i] && import_qns[i]) {
            ts_lsp_add_import(&ctx, import_names[i], import_qns[i]);
        }
    }
    ts_collect_require_sites(&ctx, file_imports);
    ts_lsp_collect_import_aliases(&ctx, root);
    ts_collect_written_functions(&ctx, root);

    ast_sweep_shapes(&ctx, root, &reg);
    refine_ast_signatures(&ctx, root, &reg);
    apply_jsdoc_signatures(&ctx, root, &reg);
    infer_implicit_returns(&ctx, root, &reg);

    ts_lsp_process_file(&ctx, root);

    if (owns_tree)
        ts_tree_delete(tree);
}

// ── Batch cross-file (Phase 3) ────────────────────────────────────────────────

void cbm_batch_ts_lsp_cross(CBMArena *arena, CBMBatchTSLSPFile *files, int file_count,
                            CBMResolvedCallArray *out) {
    if (!arena || !files || !out || file_count <= 0)
        return;
    // Project-scope merging happens implicitly: every file's CBMLSPDef set already
    // includes both same-file and cross-file defs (built by the caller). The plan §17
    // finding #4 fix ensures the *caller* (pass_calls.c) merges interface declarations
    // by QN before passing them in.
    for (int i = 0; i < file_count; i++) {
        CBMBatchTSLSPFile *f = &files[i];
        cbm_run_ts_lsp_cross(arena, f->source, f->source_len, f->module_qn, f->js_mode, f->jsx_mode,
                             f->dts_mode, f->defs, f->def_count, f->import_names, f->import_qns,
                             f->import_count, f->cached_tree, &out[i]);
    }
}
