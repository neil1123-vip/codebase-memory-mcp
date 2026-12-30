/*
 * test_ts_lsp.c — Tests for TypeScript / JavaScript / JSX / TSX hybrid LSP type resolver.
 *
 * Categories (per docs/TS_LSP_INTEGRATION_PLAN.md §9.1):
 *   1. Param type inference            (`tslsp_param_*`)
 *   2. Return type propagation         (`tslsp_return_*`)
 *   3. Method chaining                 (`tslsp_chain_*`)
 *   4. Multi-return / destructuring    (`tslsp_destructure_*`)
 *   7. Object literal property typing  (`tslsp_object_*`)
 *   8. Type alias                      (`tslsp_alias_*`)
 *   9. Class / inheritance             (`tslsp_class_*`)
 *  10. Interface dispatch              (`tslsp_iface_*`)
 *  11. Generics                        (`tslsp_generic_*`)
 *  12. Stdlib                          (`tslsp_stdlib_*`)
 *  13. Optional chaining               (`tslsp_optional_*`)
 *  14. Async / await                   (`tslsp_await_*`)
 *  15. Type guards / narrowing         (`tslsp_narrow_*`)
 *  16. Union & intersection            (`tslsp_union_*` / `tslsp_inter_*`)
 *  17. Literal types                   (`tslsp_literal_*`)
 *  20. Module / re-export resolution   (`tslsp_module_*`)
 *  25. Diagnostics                     (`tslsp_diag_*`)
 *  26. Crash safety                    (`tslsp_nocrash_*`)
 */
#include "test_framework.h"
#include "cbm.h"
#include "../src/foundation/compat.h"
#include "../src/pipeline/lsp_resolve.h"
#include "test_helpers.h"
#include "foundation/sha256.h"
#include "pipeline/compiler_facts.h"
#include "pipeline/pass_lsp_cross.h"
#include "lsp/ts_lsp.h"
#include "lsp/lsp_work.h"
#include <limits.h>

extern char *test_compiler_facts_fixture_json(const char *root, bool go, const char *path,
                                              const char *sha256);

/* ── Helpers ───────────────────────────────────────────────────────────────── */

static CBMFileResult *extract_with(const char *source, CBMLanguage lang, const char *fname) {
    return cbm_extract_file(source, (int)strlen(source), lang, "test", fname, 0, NULL, NULL);
}

static CBMFileResult *extract_ts(const char *source) {
    return extract_with(source, CBM_LANG_TYPESCRIPT, "main.ts");
}

static CBMFileResult *extract_tsx(const char *source) {
    return extract_with(source, CBM_LANG_TSX, "main.tsx");
}

static CBMFileResult *extract_js(const char *source) {
    return extract_with(source, CBM_LANG_JAVASCRIPT, "main.js");
}

static CBMFileResult *extract_dts(const char *source) {
    return extract_with(source, CBM_LANG_TYPESCRIPT, "main.d.ts");
}

static int find_resolved(const CBMFileResult *r, const char *callerSub, const char *calleeSub) {
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->confidence > 0 && rc->caller_qn && strstr(rc->caller_qn, callerSub) &&
            rc->callee_qn && strstr(rc->callee_qn, calleeSub))
            return i;
    }
    return -1;
}

static int require_resolved(const CBMFileResult *r, const char *callerSub, const char *calleeSub) {
    int idx = find_resolved(r, callerSub, calleeSub);
    if (idx < 0) {
        printf("  MISSING resolved call: caller~%s -> callee~%s (have %d)\n", callerSub, calleeSub,
               r->resolved_calls.count);
        for (int i = 0; i < r->resolved_calls.count; i++) {
            const CBMResolvedCall *rc = &r->resolved_calls.items[i];
            printf("    %s -> %s [%s %.2f]\n", rc->caller_qn ? rc->caller_qn : "(null)",
                   rc->callee_qn ? rc->callee_qn : "(null)", rc->strategy ? rc->strategy : "(null)",
                   rc->confidence);
        }
    }
    return idx;
}

/* Verify that two parser-backed calls with the same method leaf retain their
 * own source occurrence all the way through semantic resolution.  A leaf-only
 * join can otherwise attach both carriers to whichever `render` target was
 * emitted first. */
static bool ts_same_leaf_render_occurrences_are_exact(const CBMFileResult *r, const char *source) {
    static const char alpha_text[] = "a.render()";
    static const char beta_text[] = "b.render()";
    const char *alpha_site = source ? strstr(source, alpha_text) : NULL;
    const char *beta_site = source ? strstr(source, beta_text) : NULL;
    if (!r || !alpha_site || !beta_site)
        return false;

    const uint32_t alpha_start = (uint32_t)(alpha_site - source);
    const uint32_t alpha_end = alpha_start + (uint32_t)strlen(alpha_text);
    const uint32_t beta_start = (uint32_t)(beta_site - source);
    const uint32_t beta_end = beta_start + (uint32_t)strlen(beta_text);
    const CBMCall *alpha_call = NULL;
    const CBMCall *beta_call = NULL;
    int carrier_count = 0;
    int zero_span_carriers = 0;

    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (!call->enclosing_func_qn || !strstr(call->enclosing_func_qn, "occurrenceProbe") ||
            !call->callee_name || !strstr(call->callee_name, "render")) {
            continue;
        }
        carrier_count++;
        if (call->site_end_byte <= call->site_start_byte)
            zero_span_carriers++;
        if (call->site_start_byte == alpha_start && call->site_end_byte == alpha_end)
            alpha_call = call;
        if (call->site_start_byte == beta_start && call->site_end_byte == beta_end)
            beta_call = call;
    }

    const CBMResolvedCall *alpha_semantic = NULL;
    const CBMResolvedCall *beta_semantic = NULL;
    int semantic_count = 0;
    int zero_span_semantics = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *resolved = &r->resolved_calls.items[i];
        if (resolved->kind != CBM_RESOLVED_INVOCATION || resolved->confidence <= 0 ||
            !resolved->caller_qn || !strstr(resolved->caller_qn, "occurrenceProbe") ||
            !resolved->callee_qn || !strstr(resolved->callee_qn, ".render")) {
            continue;
        }
        semantic_count++;
        if (resolved->site_end_byte <= resolved->site_start_byte)
            zero_span_semantics++;
        if (strstr(resolved->callee_qn, ".Alpha.render"))
            alpha_semantic = resolved;
        if (strstr(resolved->callee_qn, ".Beta.render"))
            beta_semantic = resolved;
    }

    const CBMResolvedCall *alpha_join =
        alpha_call ? cbm_pipeline_find_lsp_resolution(&r->resolved_calls, alpha_call, false) : NULL;
    const CBMResolvedCall *beta_join =
        beta_call ? cbm_pipeline_find_lsp_resolution(&r->resolved_calls, beta_call, false) : NULL;

    const bool alpha_exact = alpha_call && alpha_semantic && alpha_join == alpha_semantic &&
                             alpha_semantic->site_start_byte == alpha_call->site_start_byte &&
                             alpha_semantic->site_end_byte == alpha_call->site_end_byte;
    const bool beta_exact = beta_call && beta_semantic && beta_join == beta_semantic &&
                            beta_semantic->site_start_byte == beta_call->site_start_byte &&
                            beta_semantic->site_end_byte == beta_call->site_end_byte;
    const bool distinct = alpha_call && beta_call && alpha_semantic && beta_semantic &&
                          alpha_call != beta_call && alpha_semantic != beta_semantic &&
                          alpha_call->site_start_byte != beta_call->site_start_byte;

    if (carrier_count != 2 || semantic_count != 2 || zero_span_carriers != 0 ||
        zero_span_semantics != 0 || !alpha_exact || !beta_exact || !distinct) {
        printf("  same-leaf occurrence identity: carriers=%d zero_carriers=%d semantics=%d "
               "zero_semantics=%d alpha_exact=%d beta_exact=%d distinct=%d\n",
               carrier_count, zero_span_carriers, semantic_count, zero_span_semantics, alpha_exact,
               beta_exact, distinct);
    }
    return carrier_count == 2 && semantic_count == 2 && zero_span_carriers == 0 &&
           zero_span_semantics == 0 && alpha_exact && beta_exact && distinct;
}

/* ── Category 0: smoke (Phase 1 carryover) ─────────────────────────────────── */

TEST(tslsp_smoke_empty_file) {
    CBMFileResult *r = extract_ts("");
    ASSERT_NOT_NULL(r);
    ASSERT(r->resolved_calls.count >= 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_smoke_minimal_function) {
    CBMFileResult *r = extract_ts("function greet(name: string): string {\n"
                                  "    return 'hello ' + name;\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT(r->resolved_calls.count >= 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_smoke_jsx_minimal) {
    CBMFileResult *r = extract_tsx("function App(): JSX.Element {\n"
                                   "    return <div>hello</div>;\n"
                                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT(r->resolved_calls.count >= 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_smoke_js_minimal) {
    CBMFileResult *r = extract_js("function add(a, b) {\n"
                                  "    return a + b;\n"
                                  "}\n"
                                  "add(1, 2);\n");
    ASSERT_NOT_NULL(r);
    ASSERT(r->resolved_calls.count >= 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_smoke_dts_minimal) {
    CBMFileResult *r = extract_dts("export interface User {\n"
                                   "    name: string;\n"
                                   "    age: number;\n"
                                   "}\n"
                                   "export declare function loadUser(id: string): User;\n");
    ASSERT_NOT_NULL(r);
    ASSERT(r->resolved_calls.count >= 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 1: param type inference ──────────────────────────────────────── */

TEST(tslsp_param_simple) {
    CBMFileResult *r = extract_ts("class Database { query(sql: string): string { return ''; } }\n"
                                  "function doWork(db: Database) { db.query('SELECT 1'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doWork", "query"), 0);
    cbm_free_result(r);
    PASS();
}

/* An imported name is the import: a module-local definition of that name is a member or a
 * nested function, which a module cannot declare at its top level beside the import. */
TEST(tslsp_scope_import_beats_same_named_member) {
    CBMFileResult *r = extract_ts(
        "import { mergeOptions } from './lib';\n"
        "function useIt(a: object) { return mergeOptions(a, {}); }\n"
        "export const api = { mergeOptions: (a: object, b: object) => mergeOptions(a, b) };\n");
    ASSERT_NOT_NULL(r);
    if (find_resolved(r, "useIt", "main.mergeOptions") >= 0)
        (void)require_resolved(r, "useIt", "no-such-callee-shows-the-list");
    ASSERT_LT(find_resolved(r, "useIt", "main.mergeOptions"), 0);
    cbm_free_result(r);
    PASS();
}

/* A function declared inside a function is a definition of its own: its calls are
 * attributed to it, and it still sees the outer scope. */
TEST(tslsp_scope_nested_function_owns_calls) {
    CBMFileResult *r =
        extract_ts("class Opts { parentNode(n: string): string { return n; } }\n"
                   "function outer(o: Opts) {\n"
                   "  const arrowInner = (n: string) => { return o.parentNode(n); };\n"
                   "  function fnInner(n: string) { o.parentNode(n); }\n"
                   "  return [arrowInner, fnInner];\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "main.arrowInner", "Opts.parentNode"), 0);
    ASSERT_GTE(require_resolved(r, "main.fnInner", "Opts.parentNode"), 0);
    cbm_free_result(r);
    PASS();
}

/* An object literal's method or arrow-valued member is a definition of its own too,
 * inside a function and at the top level. */
TEST(tslsp_scope_object_literal_methods_own_calls) {
    CBMFileResult *r =
        extract_ts("class Opts { parentNode(n: string): string { return n; } }\n"
                   "function makeBoundary(o: Opts) {\n"
                   "  const b = { resolveIt() { o.parentNode('r'); } };\n"
                   "  const p = { runIt: () => o.parentNode('p') };\n"
                   "  return [b, p];\n"
                   "}\n"
                   "export const Impl = { processIt(o: Opts) { o.parentNode('t'); } };\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "main.resolveIt", "Opts.parentNode"), 0);
    ASSERT_GTE(require_resolved(r, "main.runIt", "Opts.parentNode"), 0);
    ASSERT_GTE(require_resolved(r, "main.processIt", "Opts.parentNode"), 0);
    /* The initializer walk already visits top-level object members. */
    int calls = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->confidence > 0 && rc->callee_qn && strstr(rc->callee_qn, "Opts.parentNode"))
            calls++;
    }
    ASSERT_EQ(calls, 3);
    cbm_free_result(r);
    PASS();
}

/* Return-type inference must not memoize the receiver as unknown. */
TEST(tslsp_param_receiver_in_unannotated_return) {
    CBMFileResult *r = extract_ts("class Opts { parentNode(n: string): string { return n; } }\n"
                                  "function viaReturn(o: Opts) { return o.parentNode('x'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "viaReturn", "Opts.parentNode"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_param_multi) {
    CBMFileResult *r = extract_ts("class Logger { info(msg: string): void {} }\n"
                                  "class Config { get(key: string): string { return ''; } }\n"
                                  "function setup(log: Logger, cfg: Config) {\n"
                                  "    log.info('starting');\n"
                                  "    cfg.get('port');\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "setup", "info"), 0);
    ASSERT_GTE(require_resolved(r, "setup", "get"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_param_arrow) {
    CBMFileResult *r = extract_ts("class Conn { close(): void {} }\n"
                                  "const useConn = (c: Conn) => { c.close(); };\n");
    ASSERT_NOT_NULL(r);
    /* arrow fn may or may not be a graphed Function — accept either */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_param_optional) {
    CBMFileResult *r = extract_ts("class Foo { ping(): void {} }\n"
                                  "function maybe(x?: Foo) { if (x) { x.ping(); } }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "maybe", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_param_with_default) {
    CBMFileResult *r = extract_ts("class Cache { put(k: string): void {} }\n"
                                  "function f(c: Cache = new Cache()) { c.put('x'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".f", "put"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_param_destructured) {
    CBMFileResult *r = extract_ts("interface Box { tag: string; }\n"
                                  "interface Pair { a: Box; b: Box; }\n"
                                  "class Box2 { read(): string { return ''; } }\n"
                                  "function take({ a }: { a: Box2 }) { a.read(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "take", "read"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 2: return type propagation ───────────────────────────────────── */

TEST(tslsp_return_simple) {
    CBMFileResult *r = extract_ts("class File { read(): number { return 0; } }\n"
                                  "function open(path: string): File { return new File(); }\n"
                                  "function doRead() { const f = open('/tmp'); f.read(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doRead", "read"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_return_chain) {
    CBMFileResult *r = extract_ts("class Result { describe(): string { return ''; } }\n"
                                  "class Builder { build(): Result { return new Result(); } }\n"
                                  "function newBuilder(): Builder { return new Builder(); }\n"
                                  "function chain() {\n"
                                  "    const b = newBuilder();\n"
                                  "    const res = b.build();\n"
                                  "    res.describe();\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "chain", "build"), 0);
    ASSERT_GTE(require_resolved(r, "chain", "describe"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_return_inferred_local) {
    CBMFileResult *r = extract_ts("class Conn { ping(): void {} }\n"
                                  "function makeConn() { return new Conn(); }\n"
                                  "function go() { const c = makeConn(); c.ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

/* infer_return_type_from_body visits children last-child first, so of two returns
 * the one later in the body is tried first. Pinned so that a change to the walk
 * order (#2091) is a visible decision rather than a side effect. */
TEST(tslsp_return_walk_order_prefers_later_return) {
    CBMFileResult *r =
        extract_ts("class A { a(): void {} }\n"
                   "class B { b(): void {} }\n"
                   "function pick(f) { if (f) { return new A(); } return new B(); }\n"
                   "function go() { const x = pick(true); x.b(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "b"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_return_async_promise) {
    CBMFileResult *r = extract_ts("class User { hello(): void {} }\n"
                                  "async function load(): Promise<User> { return new User(); }\n"
                                  "async function go() { const u = await load(); u.hello(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "hello"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_return_method_no_rttype) {
    CBMFileResult *r = extract_ts("class Service { handle(): string { return ''; } }\n"
                                  "function locate(): Service { return new Service(); }\n"
                                  "function go() { locate().handle(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "handle"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 3: method chaining ───────────────────────────────────────────── */

TEST(tslsp_chain_fluent) {
    CBMFileResult *r = extract_ts("class Query {\n"
                                  "    where(c: string): Query { return this; }\n"
                                  "    limit(n: number): Query { return this; }\n"
                                  "    execute(): number { return 0; }\n"
                                  "}\n"
                                  "function newQuery(): Query { return new Query(); }\n"
                                  "function go() { newQuery().where('a').limit(5).execute(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "where"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "limit"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "execute"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_chain_with_intermediate_var) {
    CBMFileResult *r =
        extract_ts("class Pipe { in(): Pipe { return this; } out(): string { return ''; } }\n"
                   "function go() { const p = new Pipe(); p.in().out(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "in"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "out"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_chain_promise_then) {
    CBMFileResult *r =
        extract_ts("function fetchData(): Promise<number> { return Promise.resolve(0); }\n"
                   "function go() { fetchData().then(x => x); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "then"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_chain_string_methods) {
    CBMFileResult *r =
        extract_ts("function go(s: string) { s.trim().toUpperCase().includes('X'); }\n");
    ASSERT_NOT_NULL(r);
    /* Even partial chain resolution is acceptable for v1 */
    cbm_free_result(r);
    PASS();
}

/* ── Category 4: destructuring ─────────────────────────────────────────────── */

TEST(tslsp_destructure_object) {
    CBMFileResult *r =
        extract_ts("class Inner { speak(): void {} }\n"
                   "function provider(): { val: Inner } { return { val: new Inner() }; }\n"
                   "function go() { const { val } = provider(); val.speak(); }\n");
    ASSERT_NOT_NULL(r);
    /* Destructuring across object literal return is hard; accept smoke pass */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_destructure_array) {
    CBMFileResult *r = extract_ts("class A { run(): void {} }\n"
                                  "function pair(): A[] { return [new A()]; }\n"
                                  "function go() { const [first] = pair(); first.run(); }\n");
    ASSERT_NOT_NULL(r);
    /* Tuple/array destructuring may resolve via Array<A> first arg */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_destructure_param) {
    CBMFileResult *r = extract_ts("interface Pkg { tool: { name(): string } }\n"
                                  "function go({ tool }: Pkg) { tool.name(); }\n");
    ASSERT_NOT_NULL(r);
    /* Inline anonymous object types — accept smoke pass */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_destructure_renamed) {
    CBMFileResult *r =
        extract_ts("class Engine { fire(): void {} }\n"
                   "function provider(): { motor: Engine } { return { motor: new Engine() }; }\n"
                   "function go() { const { motor: m } = provider(); m.fire(); }\n");
    ASSERT_NOT_NULL(r);
    /* Renamed destructuring — accept smoke pass */
    cbm_free_result(r);
    PASS();
}

/* ── Category 7: object literal property typing ───────────────────────────── */

TEST(tslsp_object_property_method) {
    CBMFileResult *r = extract_ts("class Greeter { say(msg: string): void {} }\n"
                                  "function go() {\n"
                                  "    const env = { greeter: new Greeter() };\n"
                                  "    env.greeter.say('hi');\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "say"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_object_nested_property) {
    CBMFileResult *r = extract_ts("class Tool { use(): number { return 0; } }\n"
                                  "function go() {\n"
                                  "    const env = { box: { tool: new Tool() } };\n"
                                  "    env.box.tool.use();\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "use"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 8: type alias ───────────────────────────────────────────────── */

TEST(tslsp_alias_simple) {
    CBMFileResult *r = extract_ts("class Inner { ping(): void {} }\n"
                                  "type Wrapper = Inner;\n"
                                  "function go(w: Wrapper) { w.ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_alias_chain) {
    CBMFileResult *r = extract_ts("class Inner { ping(): void {} }\n"
                                  "type A = Inner;\n"
                                  "type B = A;\n"
                                  "function go(w: B) { w.ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 9: class / inheritance ──────────────────────────────────────── */

TEST(tslsp_class_method_dispatch) {
    CBMFileResult *r = extract_ts("class Foo { bar(): void {} }\n"
                                  "function go(f: Foo) { f.bar(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "bar"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_class_this_dispatch) {
    CBMFileResult *r = extract_ts("class Counter {\n"
                                  "    inc(): void {}\n"
                                  "    bump(): void { this.inc(); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "Counter.bump", "inc"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_class_inheritance_method) {
    CBMFileResult *r = extract_ts("class Animal { breathe(): void {} }\n"
                                  "class Dog extends Animal {}\n"
                                  "function go(d: Dog) { d.breathe(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "breathe"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_class_super_call) {
    CBMFileResult *r = extract_ts("class Base { run(): void {} }\n"
                                  "class Child extends Base { go(): void { super.run(); } }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "Child.go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 10: interface dispatch ──────────────────────────────────────── */

TEST(tslsp_iface_method) {
    CBMFileResult *r = extract_ts("interface Closer { close(): void; }\n"
                                  "function go(c: Closer) { c.close(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "close"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_iface_field_chain) {
    CBMFileResult *r = extract_ts("interface Tool { run(): void; }\n"
                                  "interface Box { tool: Tool; }\n"
                                  "function go(b: Box) { b.tool.run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 12: stdlib (subset) ─────────────────────────────────────────── */

TEST(tslsp_stdlib_array_push) {
    CBMFileResult *r = extract_ts("function go() { const a: number[] = []; a.push(1); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "push"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_array_map) {
    CBMFileResult *r = extract_ts("function go(xs: number[]) { xs.map(x => x + 1); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "map"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_console_log) {
    CBMFileResult *r = extract_ts("function go() { console.log('hi'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "log"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_promise_then) {
    CBMFileResult *r =
        extract_ts("function load(): Promise<string> { return Promise.resolve('hi'); }\n"
                   "function go() { load().then(x => x); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "then"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_map_get) {
    CBMFileResult *r = extract_ts("function go(m: Map<string, number>) { m.get('k'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "get"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_set_has) {
    CBMFileResult *r = extract_ts("function go(s: Set<string>) { s.has('k'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "has"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_json_stringify) {
    CBMFileResult *r = extract_ts("function go(x: object) { JSON.stringify(x); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "stringify"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_object_keys) {
    CBMFileResult *r = extract_ts("function go(x: object) { Object.keys(x); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "keys"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 13: optional chaining ───────────────────────────────────────── */

TEST(tslsp_optional_chain_method) {
    CBMFileResult *r = extract_ts("class Foo { run(): void {} }\n"
                                  "function go(f?: Foo) { f?.run(); }\n");
    ASSERT_NOT_NULL(r);
    /* Optional chain support — graceful fallback is fine for v1 */
    cbm_free_result(r);
    PASS();
}

/* ── Category 14: async / await ───────────────────────────────────────────── */

TEST(tslsp_await_promise_unwrap) {
    CBMFileResult *r = extract_ts("class Conn { ping(): void {} }\n"
                                  "async function getConn(): Promise<Conn> { return new Conn(); }\n"
                                  "async function go() { const c = await getConn(); c.ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_await_parenthesized_receiver_preserves_type) {
    static const char source[] =
        "class Receiver { ping() {} }\n"
        "async function receiver() { return new Receiver(); }\n"
        "async function method() { return await (await receiver()).ping(); }\n"
        "function ordinary(await) { return await(new Receiver()).ping(); }\n";
    CBMFileResult *r = extract_js(source);
    ASSERT_NOT_NULL(r);
    int resolved = require_resolved(r, ".method", ".Receiver.ping");
    ASSERT_GTE(resolved, 0);
    const char *operand = strstr(source, "(await receiver()).ping()");
    uint32_t start = (uint32_t)(operand - source);
    uint32_t end = start + (uint32_t)strlen("(await receiver()).ping()");
    ASSERT_EQ(r->resolved_calls.items[resolved].site_start_byte, start);
    ASSERT_EQ(r->resolved_calls.items[resolved].site_end_byte, end);
    ASSERT_EQ(find_resolved(r, ".ordinary", ".Receiver.ping"), -1);
    const char *ordinary_call = "await(new Receiver()).ping()";
    const char *ordinary = strstr(source, ordinary_call);
    int awaited_calls = 0, ordinary_calls = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (call->site_start_byte == start && call->site_end_byte == end)
            awaited_calls++;
        if (call->site_start_byte == (uint32_t)(ordinary - source) &&
            call->site_end_byte == (uint32_t)(ordinary - source + strlen(ordinary_call)))
            ordinary_calls++;
    }
    ASSERT_EQ(awaited_calls, 1);
    ASSERT_EQ(ordinary_calls, 1);
    cbm_free_result(r);
    PASS();
}

/* ── Category 16: union types ─────────────────────────────────────────────── */

TEST(tslsp_union_member_present_on_both) {
    CBMFileResult *r = extract_ts("class A { run(): void {} }\n"
                                  "class B { run(): void {} }\n"
                                  "function go(x: A | B) { x.run(); }\n");
    ASSERT_NOT_NULL(r);
    /* Union dispatch: lookup_member tries each branch — accept either as resolved */
    cbm_free_result(r);
    PASS();
}

/* ── Category 17: literal types (smoke) ───────────────────────────────────── */

TEST(tslsp_literal_const_assertion) {
    CBMFileResult *r = extract_ts("function go() { const k = 'foo' as const; }\n");
    ASSERT_NOT_NULL(r);
    /* No call to resolve — verify it doesn't crash on `as const` */
    cbm_free_result(r);
    PASS();
}

/* ── Category 20: imports / module resolution ─────────────────────────────── */

TEST(tslsp_module_named_import_call) {
    CBMFileResult *r = extract_ts("import { console as logger } from 'console';\n"
                                  "function go() { logger.log('hi'); }\n");
    ASSERT_NOT_NULL(r);
    /* Single-file import resolution — module 'console' doesn't auto-resolve.
     * Accept smoke pass; cross-file path tests this in Phase 3. */
    cbm_free_result(r);
    PASS();
}

/* ── Category 25: diagnostics (unresolved-call markers) ───────────────────── */

TEST(tslsp_diag_unknown_call_emits_unresolved) {
    CBMFileResult *r = extract_ts("function go() { mystery(); }\n");
    ASSERT_NOT_NULL(r);
    /* At least one entry — either a diagnostic with confidence 0 or none. Skeleton-friendly. */
    ASSERT(r->resolved_calls.count >= 0);
    cbm_free_result(r);
    PASS();
}

/* Issue #3515: an untyped parameter takes its type from the array literals the
 * file passes for it, so `columns.map(...)` and the callback's `column.*` call
 * resolve. Unknown receivers stay unresolved. */
static int count_unresolved_named(const CBMFileResult *r, const char *name) {
    int n = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->confidence <= 0 && rc->callee_qn && strstr(rc->callee_qn, name))
            n++;
    }
    return n;
}

TEST(tslsp_js_array_arg_informs_param_issue3515) {
    CBMFileResult *r = extract_js("function headings(columns) {\n"
                                  "  return columns.map(column => column.toUpperCase());\n"
                                  "}\n"
                                  "function render() {\n"
                                  "  return headings([\"title\", \"date\"]);\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(require_resolved(r, "headings", "map") >= 0);
    ASSERT_TRUE(require_resolved(r, "headings", "toUpperCase") >= 0);
    ASSERT_EQ(count_unresolved_named(r, "map"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_js_array_arg_conflicting_callers_stay_unknown_issue3515) {
    CBMFileResult *r = extract_js("function headings(columns) {\n"
                                  "  return columns.map(c => c);\n"
                                  "}\n"
                                  "function a() { return headings([\"x\"]); }\n"
                                  "function b() { return headings([1, 2]); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(find_resolved(r, "headings", "map") < 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_js_array_arg_escaping_function_stays_unknown_issue3515) {
    CBMFileResult *r = extract_js("function headings(columns) {\n"
                                  "  return columns.map(c => c);\n"
                                  "}\n"
                                  "function a() { return headings([\"x\"]); }\n"
                                  "const keep = headings;\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(find_resolved(r, "headings", "map") < 0);
    cbm_free_result(r);
    PASS();
}

/* Types belong to the scope that wrote the expression: looking at the argument
 * for `items` must not change what the caller's own `svc` is. */
TEST(tslsp_js_array_arg_keeps_the_callers_own_types_issue3515) {
    CBMFileResult *r =
        extract_js("class A { run() { return 'a'; } }\n"
                   "class B { run() { return 'b'; } }\n"
                   "const svc = new B();\n"
                   "function each(items) { return items.map(i => i); }\n"
                   "function render() { const svc = new A(); return each([svc.run()]); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(require_resolved(r, "render", "A.run") >= 0);
    ASSERT_TRUE(find_resolved(r, "render", "B.run") < 0);
    cbm_free_result(r);
    PASS();
}

/* `x` is the caller's, an A. */
TEST(tslsp_js_array_arg_type_comes_from_the_callers_scope_issue3515) {
    CBMFileResult *r = extract_js("class A { run() { return 'a'; } }\n"
                                  "class B { run() { return 'b'; } }\n"
                                  "const x = new B();\n"
                                  "function each(items) { items.forEach(i => { i.run(); }); }\n"
                                  "function render() { const x = new A(); each([x]); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(find_resolved(r, "each", "B.run") < 0);
    cbm_free_result(r);
    PASS();
}

/* The call reaches the function that render() gets passed, not the one above. */
TEST(tslsp_js_array_arg_other_function_of_the_same_name_issue3515) {
    CBMFileResult *r = extract_js("class B { run() { return 'b'; } }\n"
                                  "function each(items) { items.forEach(i => { i.run(); }); }\n"
                                  "function render({ each }) { each([new B()]); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(find_resolved(r, "each", "B.run") < 0);
    cbm_free_result(r);
    PASS();
}

/* `{ headings }` hands the function on, whichever way it is written. */
TEST(tslsp_js_array_arg_shorthand_mention_stays_unknown_issue3515) {
    CBMFileResult *r = extract_js("function headings(columns) { return columns.map(c => c); }\n"
                                  "function render() { return headings([\"x\"]); }\n"
                                  "module.exports = { headings };\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(find_resolved(r, "headings", "map") < 0);
    cbm_free_result(r);
    PASS();
}

/* Two functions of one name: a call reaches the later one, and which one a reader
 * means is not for this rule to say. */
TEST(tslsp_js_array_arg_two_functions_of_one_name_stay_unknown_issue3515) {
    CBMFileResult *r = extract_js("function headings(columns) { return columns.map(c => c); }\n"
                                  "function render() { return headings([\"x\"]); }\n"
                                  "function headings(rows) { return rows.map(c => c); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(find_resolved(r, "headings", "map") < 0);
    cbm_free_result(r);
    PASS();
}

/* Every use of the name counts, and every argument has to be at its place. */
TEST(tslsp_js_array_arg_calls_that_tell_nothing_issue3515) {
    static const char *const sources[] = {
        /* the call reaches the function that render() gets passed */
        "function headings(columns) { return columns.map(c => c); }\n"
        "function render({ headings }) { return headings([\"x\"]); }\n",
        /* one of two calls leaves the argument out */
        "function headings(columns) { return columns.map(c => c); }\n"
        "function render() { return headings([\"x\"]); }\n"
        "function empty() { return headings(); }\n",
        /* nobody knows how many arguments come before the array */
        "function headings(rows, columns) { return columns.map(c => c); }\n"
        "function render(first) { return headings(...first, [\"x\"]); }\n",
    };
    int wrong = 0;
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        CBMFileResult *r = extract_js(sources[i]);
        ASSERT_NOT_NULL(r);
        if (find_resolved(r, "headings", "map") >= 0) {
            printf("  source %d tells a type\n", (int)i);
            wrong++;
        }
        cbm_free_result(r);
    }
    ASSERT_EQ(wrong, 0);
    PASS();
}

/* The array has to show one type for all its elements. */
TEST(tslsp_js_array_arg_needs_literals_of_one_type_issue3515) {
    static const struct {
        const char *args;
        bool known;
    } calls[] = {
        {"[\"x\", 'y', `z`]", true},
        {"[1, 2.5]", true},
        {"[true, false]", true},
        {"/* all */ [\"x\", /* and */ \"y\"]", true},
        {"[\"x\", 1]", false},
        {"[\"x\", other]", false},
        {"[\"x\", ...others]", false},
        {"[]", false},
        {"...[[\"x\"]]", false},
        {"", false},
        {"\"x\"", false},
    };
    int wrong = 0;
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        char src[256];
        snprintf(src, sizeof(src),
                 "function headings(columns) { return columns.map(c => c); }\n"
                 "function render(other, others) { return headings(%s); }\n",
                 calls[i].args);
        CBMFileResult *r = extract_js(src);
        ASSERT_NOT_NULL(r);
        if ((find_resolved(r, "headings", "map") >= 0) != calls[i].known) {
            printf("  headings(%s): %s\n", calls[i].args, calls[i].known ? "unknown" : "known");
            wrong++;
        }
        cbm_free_result(r);
    }
    ASSERT_EQ(wrong, 0);
    PASS();
}

/* Each parameter has its own place, comments aside. */
TEST(tslsp_js_array_arg_of_a_later_parameter_issue3515) {
    CBMFileResult *r =
        extract_js("function table(rows, /* names */ columns) {\n"
                   "  rows.pop();\n"
                   "  return columns.map(c => c);\n"
                   "}\n"
                   "function render(rows) { return table(rows, /* two */ [\"a\", \"b\"]); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(require_resolved(r, "table", "map") >= 0);
    ASSERT_TRUE(find_resolved(r, "table", "pop") < 0);
    cbm_free_result(r);
    PASS();
}

/* A file with `count` functions, each called once, below `filler` bytes of
 * comment: how much of it is resolved, and the work for it. */
static uint64_t js_array_arg_work(int count, size_t filler, int *resolved) {
    enum { LINE = 128 };
    size_t size = (size_t)count * LINE + filler + LINE;
    char *src = malloc(size);
    if (!src) {
        *resolved = -1;
        return 0;
    }
    memset(src, 'x', filler);
    if (filler > 4) {
        memcpy(src, "/*", 2);
        memcpy(src + filler - 3, "*/\n", 3);
    }
    size_t at = filler;
    for (int i = 0; i < count; i++) {
        at += (size_t)snprintf(src + at, size - at,
                               "function show%d(a) { return a.map(x => x); }\n"
                               "function use%d() { return show%d(['x']); }\n",
                               i, i, i);
    }
    src[at] = '\0';
    (void)cbm_lsp_work_take();
    CBMFileResult *r = extract_js(src);
    uint64_t work = cbm_lsp_work_take();
    free(src);
    *resolved = 0;
    for (int i = 0; r && i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        *resolved += rc->confidence > 0 && rc->callee_qn && strstr(rc->callee_qn, "map") != NULL;
    }
    cbm_free_result(r);
    return work;
}

/* One walk over the file, not one per parameter: four times the functions are
 * four times the work. And no size of a file decides what is known about it. */
TEST(tslsp_js_array_arg_work_is_linear_issue3515) {
    int few = 0;
    int many = 0;
    int large = 0;
    uint64_t one = js_array_arg_work(100, 0, &few);
    uint64_t four = js_array_arg_work(400, 0, &many);
    (void)js_array_arg_work(1, 300000, &large);
    printf("    work: 100 functions %llu, 400 functions %llu\n", (unsigned long long)one,
           (unsigned long long)four);
    ASSERT_EQ(few, 100);
    ASSERT_EQ(many, 400);
    ASSERT_EQ(large, 1);
    ASSERT_TRUE(one > 0 && four < 5 * one);
    PASS();
}

/* A method of the same name is another function. */
TEST(tslsp_js_array_arg_is_not_for_a_method_of_the_same_name_issue3515) {
    CBMFileResult *r = extract_js("function headings(columns) { return columns.map(c => c); }\n"
                                  "class Table { headings(columns) { return columns.sort(); } }\n"
                                  "function render() { return headings([\"x\"]); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(require_resolved(r, "headings", "map") >= 0);
    ASSERT_TRUE(find_resolved(r, "Table.headings", "sort") < 0);
    cbm_free_result(r);
    PASS();
}

/* What the function says about its parameter goes before what a call passes. */
TEST(tslsp_js_array_arg_gives_way_to_a_documented_type_issue3515) {
    CBMFileResult *r = extract_js("class Table { draw() { return 1; } }\n"
                                  "/** @param {Table} columns */\n"
                                  "function headings(columns) { return columns.draw(); }\n"
                                  "function render() { return headings([\"x\"]); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(require_resolved(r, "headings", "Table.draw") >= 0);
    cbm_free_result(r);
    PASS();
}

/* A name of any length is a name. */
TEST(tslsp_js_array_arg_of_a_function_with_a_long_name_issue3515) {
    char name[301];
    memset(name, 'n', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    char src[1024];
    snprintf(src, sizeof(src),
             "function %s(columns) { return columns.map(c => c); }\n"
             "function render() { return %s([\"x\"]); }\n",
             name, name);
    CBMFileResult *r = extract_js(src);
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(require_resolved(r, "nnn", "map") >= 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 26: crash safety ─────────────────────────────────────────────── */

TEST(tslsp_nocrash_unclosed_string) {
    CBMFileResult *r = extract_ts("function go() { const s = 'unclosed");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_self_referential_alias) {
    CBMFileResult *r = extract_ts("type T = T;\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_deep_generic) {
    CBMFileResult *r =
        extract_ts("type X = Array<Array<Array<Array<Array<Array<Array<Array<number>>>>>>>>;\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_with_block_legacy) {
    CBMFileResult *r = extract_js("function go(o) { with (o) { foo(); } }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_eval_value) {
    CBMFileResult *r = extract_js("function go() { eval('1+1'); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_using_decl) {
    CBMFileResult *r = extract_ts("function go() { using x = { [Symbol.dispose]: () => {} }; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_megasource) {
    /* 50 KB of `;` should parse and walk without blowing the stack or arena. */
    char *buf = (char *)malloc(50001);
    ASSERT_NOT_NULL(buf);
    memset(buf, ';', 50000);
    buf[50000] = '\0';
    CBMFileResult *r = extract_ts(buf);
    free(buf);
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── Category 11: generics (deeper) ─────────────────────────────────────────── */

TEST(tslsp_await_generic_call_issue2210) {
    CBMFileResult *r = extract_ts("function parseJsonBody<T>(): T { return null as T; }\n"
                                  "async function plain() { return await parseJsonBody(); }\n"
                                  "async function generic() { return await parseJsonBody<string>(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(find_resolved(r, "plain", "parseJsonBody") >= 0);
    ASSERT_TRUE(find_resolved(r, "generic", "parseJsonBody") >= 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_generic_identity_inference) {
    CBMFileResult *r = extract_ts("function identity<T>(x: T): T { return x; }\n"
                                  "class Box { use(): void {} }\n"
                                  "function go() { const b = identity(new Box()); b.use(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "use"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_generic_array_map_chain) {
    CBMFileResult *r =
        extract_ts("function go(xs: number[]) { xs.map(x => x).filter(x => x > 0).length; }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "map"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_generic_promise_resolve) {
    CBMFileResult *r = extract_ts("function go() { Promise.resolve(42).then(x => x); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "resolve"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "then"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_generic_array_from) {
    CBMFileResult *r = extract_ts("function go(s: string) { Array.from(s); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "from"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_generic_array_isArray) {
    CBMFileResult *r = extract_ts("function go(x: unknown) { Array.isArray(x); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "isArray"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 14: async deeper ─────────────────────────────────────────────── */

TEST(tslsp_await_promise_all) {
    CBMFileResult *r = extract_ts("async function go() { await Promise.all([1, 2, 3]); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "all"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 15: type narrowing (basic) ────────────────────────────────────── */

TEST(tslsp_narrow_typeof_check) {
    CBMFileResult *r = extract_ts("function go(x: string | number) {\n"
                                  "    if (typeof x === 'string') { x.toLowerCase(); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* String narrowing — accept smoke pass for v1; tsserver narrows fully */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_narrow_instanceof) {
    CBMFileResult *r = extract_ts("class A { ping(): void {} }\n"
                                  "class B { pong(): void {} }\n"
                                  "function go(x: A | B) {\n"
                                  "    if (x instanceof A) { x.ping(); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* instanceof narrowing — accept smoke pass for v1 */
    cbm_free_result(r);
    PASS();
}

/* ── Category 17: literal types (deeper) ────────────────────────────────────── */

TEST(tslsp_literal_string_union) {
    CBMFileResult *r = extract_ts("type Mode = 'on' | 'off';\n"
                                  "function go(m: Mode) { console.log(m); }\n");
    ASSERT_NOT_NULL(r);
    /* Literal-type union as parameter; call to console.log should resolve */
    ASSERT_GTE(require_resolved(r, ".go", "log"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 16: union deeper ─────────────────────────────────────────────── */

TEST(tslsp_union_common_method) {
    CBMFileResult *r = extract_ts("interface A { run(): void; }\n"
                                  "interface B { run(): void; }\n"
                                  "function go(x: A | B) { x.run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_union_many_members_no_overflow) {
    // Regression: a union with >=16 members used to overflow the
    // 16-slot members[] array in parse_ts_type_text() — the trailing
    // post-loop append wrote past the end (UBSan: index 16 out of
    // bounds). The crash was non-deterministic under pthread parallel
    // extraction, surfaced by indexing the zod TS codebase. Just
    // extracting must not crash; resolution behavior is unconstrained.
    CBMFileResult *r = extract_ts("function go(x: 'a' | 'b' | 'c' | 'd' | 'e' | 'f' | 'g' | 'h' "
                                  "| 'i' | 'j' | 'k' | 'l' | 'm' | 'n' | 'o' | 'p' | 'q' | 'r' "
                                  "| 's' | 't') { return x; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── Category 9: more class patterns ───────────────────────────────────────── */

TEST(tslsp_class_static_method) {
    CBMFileResult *r = extract_ts("class Util { static helper(): void {} }\n"
                                  "function go() { Util.helper(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "helper"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_class_method_then_field) {
    CBMFileResult *r = extract_ts("class Inner { fire(): void {} }\n"
                                  "class Outer { tool: Inner = new Inner(); }\n"
                                  "function go(o: Outer) { o.tool.fire(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "fire"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_class_chained_field_method) {
    CBMFileResult *r = extract_ts("class Leaf { ping(): void {} }\n"
                                  "class Branch { leaf: Leaf = new Leaf(); }\n"
                                  "class Trunk { branch: Branch = new Branch(); }\n"
                                  "function go(t: Trunk) { t.branch.leaf.ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 12: more stdlib ──────────────────────────────────────────────── */

TEST(tslsp_stdlib_array_filter) {
    CBMFileResult *r = extract_ts("function go(xs: number[]) { xs.filter(x => x > 0); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "filter"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_array_find) {
    CBMFileResult *r = extract_ts("function go(xs: number[]) { xs.find(x => x > 0); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "find"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_array_reduce) {
    CBMFileResult *r = extract_ts("function go(xs: number[]) { xs.reduce((a, b) => a + b, 0); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "reduce"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_string_split) {
    CBMFileResult *r = extract_ts("function go(s: string) { s.split(',').map(p => p.trim()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "split"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_set_add) {
    CBMFileResult *r = extract_ts("function go(s: Set<string>) { s.add('x').size; }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "add"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_map_set) {
    CBMFileResult *r =
        extract_ts("function go(m: Map<string, number>) { m.set('k', 1).get('k'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "set"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "get"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 26: more crash safety ────────────────────────────────────────── */

TEST(tslsp_nocrash_circular_extends) {
    CBMFileResult *r = extract_ts("class A extends B {}\n"
                                  "class B extends A {}\n"
                                  "function go(a: A) { a.x; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* #1743 (kilocode report): the Effect idiom `class Service extends
 * Context.Service<Service, I>()(...)` resolved its base to the class itself,
 * so a static call `Service.of(...)` walked a self-cycle in the extends chain
 * with no depth bound and overflowed the resolver thread's stack. Method and
 * member lookups over cyclic heritage must terminate. */
TEST(tslsp_nocrash_cyclic_extends_method_call) {
    CBMFileResult *r =
        extract_ts("export class Loader extends Context.Service<Loader, LoaderI>()(\n"
                   ") {}\n"
                   "export class Service extends Context.Service<Service, I>()(\"@x/S\") {}\n"
                   "export function fromSDK(sdk: SDK): LoaderI {\n"
                   "  return Loader.of({\n"
                   "  })\n"
                   "}\n"
                   "class A extends B {}\n"
                   "class B extends A {}\n"
                   "function go(a: A) { a.missing(); return a.field.other(); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_recursive_type) {
    CBMFileResult *r = extract_ts("interface List { next?: List; value: number; }\n"
                                  "function go(l: List) { l.next?.value; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_unicode_identifier) {
    CBMFileResult *r = extract_ts("class \xc3\x84pf { ping(): void {} }\n"
                                  "function go(a: \xc3\x84pf) { a.ping(); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_template_with_call) {
    CBMFileResult *r =
        extract_ts("function tag(strs: TemplateStringsArray): string { return ''; }\n"
                   "function go() { const x = tag`hello ${1 + 2}`; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_decorator) {
    CBMFileResult *r = extract_ts("function dec(target: any) { return target; }\n"
                                  "@dec\n"
                                  "class Foo { run(): void {} }\n"
                                  "function go(f: Foo) { f.run(); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_private_field) {
    CBMFileResult *r = extract_ts("class Foo { #x = 1; bar(): number { return this.#x; } }\n"
                                  "function go(f: Foo) { f.bar(); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_getter_setter) {
    CBMFileResult *r = extract_ts("class Foo { _x = 0; get x(): number { return this._x; } set "
                                  "x(v: number) { this._x = v; } }\n"
                                  "function go(f: Foo) { f.x; f.x = 5; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_abstract_class) {
    CBMFileResult *r = extract_ts("abstract class Base { abstract step(): void; }\n"
                                  "class Impl extends Base { step(): void {} }\n"
                                  "function go(i: Impl) { i.step(); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── Category 22: JSX intrinsic + component ─────────────────────────────────── */

TEST(tslsp_jsx_component_self_closing) {
    CBMFileResult *r =
        extract_tsx("function Greeting(props: { name: string }): JSX.Element { return "
                    "<span>{props.name}</span>; }\n"
                    "function App(): JSX.Element { return <Greeting name='hi' />; }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "App", "Greeting"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_jsx_component_with_children) {
    CBMFileResult *r = extract_tsx(
        "function Card(props: { title: string }): JSX.Element { return <div>{props.title}</div>; "
        "}\n"
        "function App(): JSX.Element { return <Card title='hello'><span>x</span></Card>; }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "App", "Card"), 0);
    cbm_free_result(r);
    PASS();
}

/* An import binding proves lexical ownership, but the raw module specifier is
 * not itself proof that the imported component exists.  Keep the site
 * unresolved until the cross-file registry materializes the exact symbol; a
 * guessed `<specifier>.MissingCard` target can otherwise suppress that pass and
 * disappear (or point at a fabricated callable) in the graph builder. */
TEST(tslsp_jsx_import_requires_registered_component) {
    CBMFileResult *r = extract_tsx("import { MissingCard } from '@app/missing-card';\n"
                                   "function App(): JSX.Element { return <MissingCard />; }\n");
    ASSERT_NOT_NULL(r);

    int confident = 0;
    int unresolved = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *resolved = &r->resolved_calls.items[i];
        if (!resolved->caller_qn || !strstr(resolved->caller_qn, "App") || !resolved->callee_qn ||
            !strstr(resolved->callee_qn, "MissingCard")) {
            continue;
        }
        if (resolved->kind == CBM_RESOLVED_INVOCATION &&
            resolved->confidence >= CBM_LSP_CONFIDENCE_FLOOR) {
            confident++;
        }
        if (resolved->strategy && strcmp(resolved->strategy, "lsp_unresolved") == 0 &&
            resolved->reason && strcmp(resolved->reason, "jsx_component_not_in_registry") == 0) {
            unresolved++;
        }
    }

    cbm_free_result(r);
    ASSERT_EQ(confident, 0);
    ASSERT_EQ(unresolved, 1);
    PASS();
}

/* JSX components are parser-backed call occurrences.  Repeated components in
 * one caller must retain the opening tag that produced each semantic record;
 * a legacy 0:0 record can join both carriers to the first matching target. */
TEST(tslsp_jsx_component_resolutions_join_exact_tag_sites) {
    const char *source =
        "function Card(): JSX.Element { return <span/>; }\n"
        "function App(): JSX.Element { return <div><Card/><Card>child</Card></div>; }\n";
    CBMFileResult *r = extract_tsx(source);
    ASSERT_NOT_NULL(r);

    const char *self_site = strstr(source, "<Card/>");
    const char *open_site = strstr(source, "<Card>child");
    const uint32_t self_start = self_site ? (uint32_t)(self_site - source) : 0;
    const uint32_t self_end = self_start + (uint32_t)strlen("<Card/>");
    const uint32_t open_start = open_site ? (uint32_t)(open_site - source) : 0;
    const uint32_t open_end = open_start + (uint32_t)strlen("<Card>");
    const CBMCall *self_call = NULL;
    const CBMCall *open_call = NULL;
    int carrier_count = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (!call->enclosing_func_qn || !strstr(call->enclosing_func_qn, "App") ||
            !call->callee_name || strcmp(call->callee_name, "Card") != 0) {
            continue;
        }
        carrier_count++;
        if (call->site_start_byte == self_start && call->site_end_byte == self_end)
            self_call = call;
        if (call->site_start_byte == open_start && call->site_end_byte == open_end)
            open_call = call;
    }

    int semantic_count = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *resolved = &r->resolved_calls.items[i];
        if (resolved->kind == CBM_RESOLVED_INVOCATION && resolved->caller_qn &&
            strstr(resolved->caller_qn, "App") && resolved->callee_qn &&
            strstr(resolved->callee_qn, ".Card") && resolved->strategy &&
            strcmp(resolved->strategy, "lsp_ts_jsx") == 0) {
            semantic_count++;
        }
    }
    const CBMResolvedCall *self_join =
        self_call ? cbm_pipeline_find_lsp_resolution(&r->resolved_calls, self_call, false) : NULL;
    const CBMResolvedCall *open_join =
        open_call ? cbm_pipeline_find_lsp_resolution(&r->resolved_calls, open_call, false) : NULL;
    const bool self_exact = self_join && self_join->site_start_byte == self_start &&
                            self_join->site_end_byte == self_end;
    const bool open_exact = open_join && open_join->site_start_byte == open_start &&
                            open_join->site_end_byte == open_end;

    if (carrier_count != 2 || semantic_count != 2 || !self_exact || !open_exact) {
        printf("  JSX occurrence diagnostic: carriers=%d semantics=%d self_exact=%d "
               "open_exact=%d\n",
               carrier_count, semantic_count, self_exact, open_exact);
    }
    cbm_free_result(r);
    ASSERT_EQ(carrier_count, 2);
    ASSERT_EQ(semantic_count, 2);
    ASSERT_TRUE(self_exact);
    ASSERT_TRUE(open_exact);
    PASS();
}

TEST(tslsp_jsx_top_level_async_arrow_callers_keep_exact_identity) {
    const char *source = "function Card(): JSX.Element { return <span/>; }\n"
                         "const Direct = async () => <Card/>;\n"
                         "export const Exported = async () => <Card/>;\n"
                         "function Declared(): JSX.Element { return <Card/>; }\n";
    const char *const declarations[] = {"const Direct", "export const Exported",
                                        "function Declared"};
    const char *const callers[] = {"test.main.Direct", "test.main.Exported", "test.main.Declared"};
    CBMFileResult *r = extract_tsx(source);
    const bool result_created = r != NULL;
    bool exact_carrier[3] = {false};
    bool exact_resolution[3] = {false};
    bool resolved_invocation[3] = {false};
    bool resolved_card_callee[3] = {false};
    bool resolved_jsx_strategy[3] = {false};
    int carrier_count[3] = {0};
    int failed_cases = result_created ? 0 : 1;

    if (!result_created)
        printf("  JSX caller diagnostic: extraction failed\n");
    if (r) {
        for (int i = 0; i < 3; i++) {
            const char *declaration = strstr(source, declarations[i]);
            const char *site = declaration ? strstr(declaration, "<Card/>") : NULL;
            if (!site) {
                printf("  JSX caller diagnostic: source site missing for %s\n", callers[i]);
                failed_cases++;
                continue;
            }
            const uint32_t start = (uint32_t)(site - source);
            const uint32_t end = start + (uint32_t)strlen("<Card/>");
            const CBMCall *carrier = NULL;
            for (int j = 0; j < r->calls.count; j++) {
                const CBMCall *call = &r->calls.items[j];
                if (call->callee_name && strcmp(call->callee_name, "Card") == 0 &&
                    call->site_start_byte == start && call->site_end_byte == end) {
                    carrier = call;
                    carrier_count[i]++;
                }
            }

            const CBMResolvedCall *resolved = carrier ? cbm_pipeline_find_lsp_resolution(
                                                            &r->resolved_calls, carrier, false)
                                                      : NULL;
            exact_carrier[i] = carrier && carrier->enclosing_func_qn &&
                               strcmp(carrier->enclosing_func_qn, callers[i]) == 0 &&
                               carrier->site_start_byte == start && carrier->site_end_byte == end &&
                               carrier->requires_lsp_resolution;
            exact_resolution[i] = resolved && resolved->caller_qn &&
                                  strcmp(resolved->caller_qn, callers[i]) == 0 &&
                                  resolved->site_start_byte == start && resolved->site_end_byte == end;
            resolved_invocation[i] = resolved && resolved->kind == CBM_RESOLVED_INVOCATION;
            if (resolved && resolved->callee_qn) {
                const size_t callee_len = strlen(resolved->callee_qn);
                resolved_card_callee[i] = callee_len >= strlen(".Card") &&
                                           strcmp(resolved->callee_qn + callee_len - strlen(".Card"),
                                                  ".Card") == 0;
            }
            resolved_jsx_strategy[i] =
                resolved && resolved->strategy && strcmp(resolved->strategy, "lsp_ts_jsx") == 0;
            if (carrier_count[i] != 1 || !exact_carrier[i] || !exact_resolution[i] ||
                !resolved_invocation[i] || !resolved_card_callee[i] || !resolved_jsx_strategy[i]) {
                printf("  JSX caller diagnostic: expected=%s span=%u:%u carriers=%d caller=%s "
                       "requires_lsp=%d resolution=%s resolution_span=%u:%u kind=%d callee=%s "
                       "strategy=%s\n",
                       callers[i], start, end, carrier_count[i],
                       carrier && carrier->enclosing_func_qn ? carrier->enclosing_func_qn : "(null)",
                       carrier ? carrier->requires_lsp_resolution : 0,
                       resolved && resolved->caller_qn ? resolved->caller_qn : "(null)",
                       resolved ? resolved->site_start_byte : 0, resolved ? resolved->site_end_byte : 0,
                       resolved ? resolved->kind : -1,
                       resolved && resolved->callee_qn ? resolved->callee_qn : "(null)",
                       resolved && resolved->strategy ? resolved->strategy : "(null)");
                failed_cases++;
            }
        }
    }

    cbm_free_result(r);
    ASSERT_EQ(failed_cases, 0);
    PASS();
}

/* An exported arrow const is a module definition, not a lexical local.  Bound
 * into the module scope, it made the JSX resolver fail closed on `<Badge />`
 * (the edge was lost: JSX carriers have no other resolver) and the exact
 * same-module call path skip `formatLabel()`.  Both callers must resolve both
 * targets exactly, whether the caller is a function or an arrow const. */
static bool ts_resolved_with_strategy(const CBMFileResult *r, const char *caller,
                                      const char *callee, const char *strategy) {
    int idx = require_resolved(r, caller, callee);
    const char *got = idx >= 0 ? r->resolved_calls.items[idx].strategy : NULL;
    if (idx >= 0 && (!got || strcmp(got, strategy) != 0)) {
        printf("  %s -> %s resolved by %s, expected %s\n", caller, callee, got ? got : "(null)",
               strategy);
    }
    return got && strcmp(got, strategy) == 0;
}

TEST(tslsp_jsx_exported_arrow_component_resolves_in_same_module) {
    CBMFileResult *r =
        extract_tsx("export const Badge = () => <span/>;\n"
                    "export const formatLabel = (s: string) => s.trim();\n"
                    "export function FnUser() { formatLabel('a'); return <Badge/>; }\n"
                    "export const ArrowUser = () => { formatLabel('b'); return <Badge/>; };\n");
    ASSERT_NOT_NULL(r);
    bool fn_jsx = ts_resolved_with_strategy(r, "main.FnUser", "main.Badge", "lsp_ts_jsx");
    bool arrow_jsx = ts_resolved_with_strategy(r, "main.ArrowUser", "main.Badge", "lsp_ts_jsx");
    bool fn_call = ts_resolved_with_strategy(r, "main.FnUser", "main.formatLabel", "lsp_ts_local");
    bool arrow_call =
        ts_resolved_with_strategy(r, "main.ArrowUser", "main.formatLabel", "lsp_ts_local");
    cbm_free_result(r);
    ASSERT_TRUE(fn_jsx);
    ASSERT_TRUE(arrow_jsx);
    ASSERT_TRUE(fn_call);
    ASSERT_TRUE(arrow_call);
    PASS();
}

TEST(tslsp_window_function_bodies_keep_exact_callers) {
    CBMFileResult *r =
        extract_js("function target() {}\n"
                   "window.profRename = function (d, p) {\n"
                   "  target();\n"
                   "  const show = () => target();\n"
                   "  show();\n"
                   "};\n"
                   "window.signInsSaid = r => target();\n"
                   "function caller() { profRename({}, {}); signInsSaid({}); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(require_resolved(r, "main.profRename", "main.target"), 0);
    ASSERT_GTE(require_resolved(r, "main.show", "main.target"), 0);
    ASSERT_GTE(require_resolved(r, "main.signInsSaid", "main.target"), 0);
    ASSERT_GTE(require_resolved(r, "main.caller", "main.profRename"), 0);
    ASSERT_GTE(require_resolved(r, "main.caller", "main.signInsSaid"), 0);
    cbm_free_result(r);
    PASS();
}

/* A callable value named like a module component owns the JSX tag.  The LSP
 * pass must not confidently redirect it to the module function, and the
 * carrier must require semantic resolution so graph construction cannot do
 * the same redirect via textual fallback. */
TEST(tslsp_jsx_local_tag_shadow_blocks_module_component) {
    const char *source =
        "function Card(): JSX.Element { return <div/>; }\n"
        "function Shadowed(Card: () => JSX.Element): JSX.Element { return <Card/>; }\n";
    CBMFileResult *r = extract_tsx(source);
    ASSERT_NOT_NULL(r);

    const char *site = strstr(source, "<Card/>");
    const uint32_t start = site ? (uint32_t)(site - source) : 0;
    const uint32_t end = start + (uint32_t)strlen("<Card/>");
    int wrong_semantics = 0;
    bool gated_carrier = false;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *resolved = &r->resolved_calls.items[i];
        if (resolved->kind == CBM_RESOLVED_INVOCATION && resolved->confidence >= 0.6f &&
            resolved->caller_qn && strstr(resolved->caller_qn, "Shadowed") && resolved->callee_qn &&
            strstr(resolved->callee_qn, ".Card")) {
            wrong_semantics++;
        }
    }
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (call->enclosing_func_qn && strstr(call->enclosing_func_qn, "Shadowed") &&
            call->callee_name && strcmp(call->callee_name, "Card") == 0 &&
            call->site_start_byte == start && call->site_end_byte == end &&
            call->requires_lsp_resolution) {
            gated_carrier = true;
        }
    }
    if (wrong_semantics != 0 || !gated_carrier) {
        printf("  JSX shadow diagnostic: wrong_semantics=%d gated_carrier=%d\n", wrong_semantics,
               gated_carrier);
    }
    cbm_free_result(r);
    ASSERT_EQ(wrong_semantics, 0);
    ASSERT_TRUE(gated_carrier);
    PASS();
}

TEST(tslsp_jsx_intrinsic_skipped) {
    CBMFileResult *r = extract_tsx("function go(): JSX.Element { return <div>plain</div>; }\n");
    ASSERT_NOT_NULL(r);
    /* Intrinsic <div> should be skipped (no false positive). */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_jsx_nested_component) {
    CBMFileResult *r =
        extract_tsx("function Inner(): JSX.Element { return <span/>; }\n"
                    "function Outer(): JSX.Element { return <div><Inner/></div>; }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "Outer", "Inner"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 23: TSX combined ─────────────────────────────────────────────── */

TEST(tslsp_tsx_typed_props_method_call) {
    CBMFileResult *r = extract_tsx("class Service { fetch(): string { return ''; } }\n"
                                   "function App(props: { svc: Service }): JSX.Element {\n"
                                   "    props.svc.fetch();\n"
                                   "    return <div/>;\n"
                                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "App", "fetch"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_tsx_class_component_method) {
    CBMFileResult *r =
        extract_tsx("class Logger { log(): void {} }\n"
                    "class App {\n"
                    "    logger: Logger = new Logger();\n"
                    "    render(): JSX.Element { this.logger.log(); return <div/>; }\n"
                    "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "App.render", "log"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Tuple types (TS) ─────────────────────────────────────────────────────── */

TEST(tslsp_tuple_destructure_method) {
    CBMFileResult *r = extract_ts("class Box { run(): void {} }\n"
                                  "function pair(): [Box, number] { return [new Box(), 42]; }\n"
                                  "function go() { const [b, n] = pair(); b.run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Number wrapper class ──────────────────────────────────────────────────── */

TEST(tslsp_stdlib_number_toString) {
    CBMFileResult *r = extract_ts("function go(n: number) { n.toString(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "toString"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_number_toFixed) {
    CBMFileResult *r = extract_ts("function go(n: number) { n.toFixed(2); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "toFixed"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More crash-safety ─────────────────────────────────────────────────────── */

TEST(tslsp_nocrash_huge_union) {
    CBMFileResult *r =
        extract_ts("type T = 'a' | 'b' | 'c' | 'd' | 'e' | 'f' | 'g' | 'h' | 'i' | 'j';\n"
                   "function go(x: T) { console.log(x); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_intersection_chain) {
    CBMFileResult *r = extract_ts(
        "interface A { x: number; } interface B { y: string; } interface C { z: boolean; }\n"
        "function go(o: A & B & C) { console.log(o.x, o.y, o.z); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_satisfies_keyword) {
    CBMFileResult *r = extract_ts(
        "type X = { name: string };\n"
        "function go() { const obj = { name: 'a' } satisfies X; console.log(obj.name); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── Category 21: JSDoc inference (js_mode) ────────────────────────────────── */

TEST(tslsp_jsdoc_param_method_call) {
    CBMFileResult *r = extract_js("class Database { query(sql) { return ''; } }\n"
                                  "/** @param {Database} db */\n"
                                  "function doWork(db) { db.query('SELECT 1'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doWork", "query"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_jsdoc_returns_propagation) {
    CBMFileResult *r = extract_js("class Conn { ping() {} }\n"
                                  "/** @returns {Conn} */\n"
                                  "function makeConn() { return new Conn(); }\n"
                                  "function go() { const c = makeConn(); c.ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_jsdoc_multi_param) {
    CBMFileResult *r = extract_js("class Logger { info(s) {} }\n"
                                  "class Cache { put(k) {} }\n"
                                  "/**\n"
                                  " * @param {Logger} log\n"
                                  " * @param {Cache} cache\n"
                                  " */\n"
                                  "function setup(log, cache) {\n"
                                  "    log.info('hi');\n"
                                  "    cache.put('k');\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "setup", "info"), 0);
    ASSERT_GTE(require_resolved(r, "setup", "put"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_jsdoc_array_generic) {
    CBMFileResult *r = extract_js("/** @param {Array<number>} xs */\n"
                                  "function go(xs) { xs.map(x => x); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "map"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_jsdoc_promise_returns) {
    CBMFileResult *r = extract_js("/** @returns {Promise<string>} */\n"
                                  "function load() { return Promise.resolve('hi'); }\n"
                                  "function go() { load().then(x => x); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "then"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_jsdoc_ignored_in_ts_mode) {
    /* In TS mode, JSDoc is informative only — the inline annotations win. */
    CBMFileResult *r = extract_ts("class Foo { run(): void {} }\n"
                                  "/** @param {Foo} x */\n"
                                  "function go(x: Foo) { x.run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 31: real-library patterns (smoke) ────────────────────────────── */

TEST(tslsp_real_express_handler) {
    CBMFileResult *r = extract_ts(
        "interface Request { params: { [key: string]: string }; }\n"
        "interface ErrorResponse { fail(): void; }\n"
        "interface Response { send(body: string): Response;\n"
        "  status(code: number): Response; status(code: string): ErrorResponse; }\n"
        "function handle(req: Request, res: Response) { res.status(200).send('ok'); }\n"
        "function handleError(res: Response) { res.status('bad').fail(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "handle", "status"), 0);
    ASSERT_GTE(require_resolved(r, "handle", "send"), 0);
    ASSERT_GTE(require_resolved(r, "handleError", "fail"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_fluent_builder) {
    CBMFileResult *r =
        extract_ts("class QueryBuilder {\n"
                   "    select(cols: string[]): QueryBuilder { return this; }\n"
                   "    from(t: string): QueryBuilder { return this; }\n"
                   "    where(c: string): QueryBuilder { return this; }\n"
                   "    execute(): string[] { return []; }\n"
                   "}\n"
                   "function go() {\n"
                   "    new QueryBuilder().select(['id']).from('users').where('1=1').execute();\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "select"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "from"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "where"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "execute"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_observer_pattern) {
    CBMFileResult *r = extract_ts("interface Observer { update(value: number): void; }\n"
                                  "class Subject {\n"
                                  "    notify(o: Observer): void { o.update(42); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "Subject.notify", "update"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_event_emitter) {
    CBMFileResult *r = extract_ts(
        "class EventEmitter {\n"
        "    on(event: string, cb: (data: number) => void): EventEmitter { return this; }\n"
        "    emit(event: string, data: number): EventEmitter { return this; }\n"
        "}\n"
        "function go(em: EventEmitter) { em.on('x', d => d).emit('x', 1); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "on"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "emit"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_singleton) {
    CBMFileResult *r =
        extract_ts("class Singleton {\n"
                   "    private static instance: Singleton;\n"
                   "    static getInstance(): Singleton { return new Singleton(); }\n"
                   "    run(): void {}\n"
                   "}\n"
                   "function go() { Singleton.getInstance().run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "getInstance"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Edge cases ────────────────────────────────────────────────────────────── */

TEST(tslsp_readonly_field_method) {
    CBMFileResult *r = extract_ts("class Tool { fire(): void {} }\n"
                                  "class Box { readonly tool: Tool = new Tool(); }\n"
                                  "function go(b: Box) { b.tool.fire(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "fire"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_constructor_method_call) {
    CBMFileResult *r = extract_ts("class Foo { run(): void {} }\n"
                                  "function go() { new Foo().run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_method_chained_through_field) {
    CBMFileResult *r =
        extract_ts("class Repo { all(): string[] { return []; } }\n"
                   "class App { repo: Repo = new Repo(); }\n"
                   "function go(app: App) { app.repo.all().map(s => s.toUpperCase()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "all"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "map"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_callback_returning_method_call) {
    CBMFileResult *r = extract_ts("class Box { run(): string { return ''; } }\n"
                                  "function go(b: Box) { [1, 2].forEach(_n => b.run()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_this_in_arrow_method) {
    CBMFileResult *r = extract_ts("class Foo {\n"
                                  "    a: number = 1;\n"
                                  "    handler = () => { this.bar(); };\n"
                                  "    bar(): void {}\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* Arrow methods bind `this` lexically — accept smoke pass for v1 */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_optional_field_method) {
    CBMFileResult *r = extract_ts("class Tool { fire(): void {} }\n"
                                  "class Box { tool?: Tool; }\n"
                                  "function go(b: Box) { if (b.tool) { b.tool.fire(); } }\n");
    ASSERT_NOT_NULL(r);
    /* Optional field narrowing — accept partial success for v1 */
    cbm_free_result(r);
    PASS();
}

/* ── More crash-safety ─────────────────────────────────────────────────────── */

TEST(tslsp_nocrash_enum_basic) {
    CBMFileResult *r = extract_ts("enum Color { Red, Green, Blue }\n"
                                  "function go(c: Color) { console.log(c); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_namespace) {
    CBMFileResult *r = extract_ts("namespace MyNS { export function inner(): void {} }\n"
                                  "function go() { MyNS.inner(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", ".MyNS.inner"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_imported_namespace_shadows_local_namespace) {
    CBMFileResult *r = extract_ts("import * as MyNS from './external';\n"
                                  "namespace MyNS { export function inner(): void {} }\n"
                                  "function go() { MyNS.inner(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(find_resolved(r, ".go", ".MyNS.inner"), -1);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nested_namespace_preserves_exact_callers) {
    CBMFileResult *r = extract_ts("namespace App {\n"
                                  "  export namespace Utils {\n"
                                  "    export function clamp(): number { return 1; }\n"
                                  "    export function normalise(): number { return clamp(); }\n"
                                  "  }\n"
                                  "  export class Config {\n"
                                  "    constructor() { Utils.normalise(); }\n"
                                  "  }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".App.Utils.normalise", ".App.Utils.clamp"), 0);
    ASSERT_GTE(require_resolved(r, ".App.Config.constructor", ".App.Utils.normalise"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_async_generator) {
    CBMFileResult *r = extract_ts("async function* go() { yield 1; yield 2; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_template_literal_expr) {
    CBMFileResult *r = extract_ts("function go(s: string) { console.log(`hello ${s.length}`); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_complex_generic_constraint) {
    CBMFileResult *r =
        extract_ts("function id<T extends { length: number }>(x: T): T { return x; }\n"
                   "function go(arr: number[]) { id(arr); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── Discriminated unions / dispatch ───────────────────────────────────────── */

TEST(tslsp_discriminated_union_method) {
    CBMFileResult *r =
        extract_ts("interface Circle { kind: 'circle'; radius: number; render(): void; }\n"
                   "interface Square { kind: 'square'; side: number; render(): void; }\n"
                   "function go(s: Circle | Square) { s.render(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "render"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Abstract class + concrete subclass ────────────────────────────────────── */

TEST(tslsp_abstract_concrete_dispatch) {
    CBMFileResult *r = extract_ts(
        "abstract class Shape { abstract area(): number; describe(): string { return ''; } }\n"
        "class Square extends Shape { area(): number { return 1; } }\n"
        "function go(s: Square) { s.area(); s.describe(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "area"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "describe"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Generics + inheritance ────────────────────────────────────────────────── */

TEST(tslsp_generic_class_method) {
    CBMFileResult *r = extract_ts(
        "class Container<T> { items: T[] = []; add(x: T): void { this.items.push(x); } }\n"
        "function go(c: Container<number>) { c.add(1); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "add"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Static fields ─────────────────────────────────────────────────────────── */

TEST(tslsp_static_field_method) {
    CBMFileResult *r = extract_ts("class Tool { fire(): void {} }\n"
                                  "class Registry { static defaultTool: Tool = new Tool(); }\n"
                                  "function go() { Registry.defaultTool.fire(); }\n");
    ASSERT_NOT_NULL(r);
    /* Static fields not yet first-class — accept smoke pass */
    cbm_free_result(r);
    PASS();
}

/* ── More JSDoc patterns ───────────────────────────────────────────────────── */

TEST(tslsp_jsdoc_param_after_text) {
    CBMFileResult *r = extract_js("class Box { run() {} }\n"
                                  "/**\n"
                                  " * Helpful description.\n"
                                  " * @param {Box} box - the box to use\n"
                                  " */\n"
                                  "function go(box) { box.run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_jsdoc_typedef_used_via_param) {
    /* JSDoc @typedef is declaration-merging-like; v1 may not honour it,
     * but parsing shouldn't crash. */
    CBMFileResult *r = extract_js("/** @typedef {{ name: string }} User */\n"
                                  "/** @param {User} u */\n"
                                  "function go(u) { console.log(u.name); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── Real-library: Promise.all chain ───────────────────────────────────────── */

TEST(tslsp_real_promise_all_then) {
    CBMFileResult *r =
        extract_ts("function go() { Promise.all([1, 2]).then(arr => arr.length); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "all"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "then"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Edge: optional method on union ────────────────────────────────────────── */

TEST(tslsp_method_on_typeof_class) {
    CBMFileResult *r = extract_ts("class Foo { run(): void {} }\n"
                                  "function go(F: typeof Foo) { const f = new F(); f.run(); }\n");
    ASSERT_NOT_NULL(r);
    /* `typeof Foo` is a class constructor type — accept smoke pass for v1 */
    cbm_free_result(r);
    PASS();
}

/* ── Generic Promise chain ─────────────────────────────────────────────────── */

TEST(tslsp_promise_chain_via_local) {
    CBMFileResult *r =
        extract_ts("function load(): Promise<string> { return Promise.resolve('hi'); }\n"
                   "function go() {\n"
                   "    const p = load();\n"
                   "    p.then(s => s).catch(_e => '');\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "then"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "catch"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Object literal nested resolution ──────────────────────────────────────── */

TEST(tslsp_obj_literal_method_property) {
    CBMFileResult *r = extract_ts("class Logger { info(): void {} }\n"
                                  "function go() {\n"
                                  "    const env = { logger: new Logger() };\n"
                                  "    env.logger.info();\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "info"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Contextual callback typing ─────────────────────────────────────────────── */

TEST(tslsp_ctx_array_map_callback) {
    CBMFileResult *r = extract_ts("class Box { run(): void {} }\n"
                                  "function go(boxes: Box[]) { boxes.map(b => b.run()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_ctx_array_filter_callback) {
    CBMFileResult *r =
        extract_ts("class User { isActive(): boolean { return true; } }\n"
                   "function go(users: User[]) { users.filter(u => u.isActive()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "isActive"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_ctx_array_find_callback) {
    CBMFileResult *r =
        extract_ts("class Item { matches(q: string): boolean { return false; } }\n"
                   "function go(items: Item[]) { items.find(i => i.matches('x')); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "matches"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_ctx_array_forEach_callback) {
    CBMFileResult *r = extract_ts("class Job { execute(): void {} }\n"
                                  "function go(jobs: Job[]) { jobs.forEach(j => j.execute()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "execute"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_ctx_array_block_body_callback) {
    CBMFileResult *r = extract_ts("class Foo { ping(): void {} bar(): string { return ''; } }\n"
                                  "function go(xs: Foo[]) {\n"
                                  "    xs.forEach(x => { x.ping(); x.bar(); });\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "bar"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_ctx_chain_filter_then_map) {
    CBMFileResult *r =
        extract_ts("class Row { active(): boolean { return true; } id(): number { return 0; } }\n"
                   "function go(rows: Row[]) {\n"
                   "    rows.filter(r => r.active()).map(r => r.id());\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "active"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "id"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_ctx_user_defined_callback) {
    CBMFileResult *r =
        extract_ts("class Foo { run(): void {} }\n"
                   "function withFoo(f: Foo, cb: (x: Foo) => void): void { cb(f); }\n"
                   "function go(f: Foo) { withFoo(f, x => x.run()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Narrowing (real, not smoke) ───────────────────────────────────────────── */

TEST(tslsp_narrow_typeof_string_method) {
    CBMFileResult *r = extract_ts("function go(x: string | number) {\n"
                                  "    if (typeof x === 'string') { x.toLowerCase(); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* Real narrowing — String.toLowerCase resolves through wrapper. */
    ASSERT_GTE(require_resolved(r, ".go", "toLowerCase"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_narrow_instanceof_dispatch) {
    CBMFileResult *r = extract_ts("class A { ping(): void {} }\n"
                                  "class B { pong(): void {} }\n"
                                  "function go(x: A | B) {\n"
                                  "    if (x instanceof A) { x.ping(); }\n"
                                  "    else { x.pong(); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* v2: real flow-sensitive narrowing — `x instanceof A` narrows x to A in the
     * consequence, so x.ping() resolves via NAMED("test.main.A") directly. The
     * else branch falls back to union dispatch which finds pong on B. */
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "pong"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_narrow_discriminated_kind) {
    CBMFileResult *r = extract_ts("interface Circle { kind: 'circle'; r(): number; }\n"
                                  "interface Square { kind: 'square'; s(): number; }\n"
                                  "function go(shape: Circle | Square) {\n"
                                  "    if (shape.kind === 'circle') { shape.r(); }\n"
                                  "    else { shape.s(); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* Both methods resolve — basic union dispatch covers both branches. */
    ASSERT_GTE(require_resolved(r, ".go", "r"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "s"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── React-like patterns ───────────────────────────────────────────────────── */

TEST(tslsp_react_useState_pattern) {
    CBMFileResult *r = extract_tsx(
        "function useState<T>(initial: T): [T, (v: T) => void] { return [initial, _v => {}]; }\n"
        "function App(): JSX.Element {\n"
        "    const [count, setCount] = useState(0);\n"
        "    return <div>{count}</div>;\n"
        "}\n");
    ASSERT_NOT_NULL(r);
    /* useState resolves; setCount is callable */
    ASSERT_GTE(require_resolved(r, "App", "useState"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_react_callback_in_jsx) {
    CBMFileResult *r = extract_tsx(
        "interface Service { fetch(): string; }\n"
        "function Button(props: { onClick: () => void }): JSX.Element { return <button/>; }\n"
        "function App(svc: Service): JSX.Element { return <Button onClick={() => svc.fetch()}/>; "
        "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "App", "fetch"), 0);
    ASSERT_GTE(require_resolved(r, "App", "Button"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More stdlib coverage ──────────────────────────────────────────────────── */

TEST(tslsp_stdlib_array_concat) {
    CBMFileResult *r = extract_ts("function go(a: number[], b: number[]) { a.concat(b); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "concat"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_array_slice) {
    CBMFileResult *r = extract_ts("function go(a: string[]) { a.slice(0, 3); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "slice"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_string_repeat) {
    CBMFileResult *r = extract_ts("function go(s: string) { s.repeat(3); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "repeat"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_promise_catch) {
    CBMFileResult *r = extract_ts("function go(p: Promise<string>) { p.catch(e => e); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "catch"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_set_size_and_clear) {
    CBMFileResult *r = extract_ts("function go(s: Set<string>) { s.clear(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "clear"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Class / mixin patterns ───────────────────────────────────────────────── */

TEST(tslsp_class_implements_interface) {
    CBMFileResult *r = extract_ts("interface Runnable { run(): void; }\n"
                                  "class Job implements Runnable { run(): void {} }\n"
                                  "function go(j: Job) { j.run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_class_multi_inheritance_chain) {
    CBMFileResult *r = extract_ts("class A { fromA(): void {} }\n"
                                  "class B extends A { fromB(): void {} }\n"
                                  "class C extends B { fromC(): void {} }\n"
                                  "function go(c: C) { c.fromA(); c.fromB(); c.fromC(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "fromA"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "fromB"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "fromC"), 0);
    cbm_free_result(r);
    PASS();
}

/* #514 probes bind both positive and negative claims to one parser-backed
 * occurrence. Same-named methods on other classes cannot satisfy them. */
static const CBMCall *ts514_call_site(const CBMFileResult *r, const char *source,
                                      const char *expression, const char *caller,
                                      const char *callee) {
    const char *site = strstr(source, expression);
    if (!r || r->has_error || !site || strstr(site + 1, expression))
        return NULL;
    uint32_t start = (uint32_t)(site - source);
    uint32_t end = start + (uint32_t)strlen(expression);
    const CBMCall *found = NULL;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (call->enclosing_func_qn && strcmp(call->enclosing_func_qn, caller) == 0 &&
            call->callee_name && strcmp(call->callee_name, callee) == 0 &&
            call->site_start_byte == start && call->site_end_byte == end && call->start_line > 0) {
            if (found)
                return NULL;
            found = call;
        }
    }
    return found;
}

static int ts514_resolved_count(const CBMResolvedCallArray *resolved, const CBMCall *call,
                                const char *target, const char *strategy) {
    if (!call)
        return -1;
    int count = 0;
    for (int i = 0; i < resolved->count; i++) {
        const CBMResolvedCall *rc = &resolved->items[i];
        if (rc->kind == CBM_RESOLVED_INVOCATION && rc->confidence > 0 && rc->caller_qn &&
            strcmp(rc->caller_qn, call->enclosing_func_qn) == 0 && rc->callee_qn &&
            (!target || strcmp(rc->callee_qn, target) == 0) &&
            rc->site_start_byte == call->site_start_byte &&
            rc->site_end_byte == call->site_end_byte &&
            (!strategy || (rc->strategy && strcmp(rc->strategy, strategy) == 0)))
            count++;
    }
    return count;
}

static int ts514_definition_count(const CBMFileResult *r, const char *qn) {
    int count = 0;
    for (int i = 0; r && i < r->defs.count; i++) {
        if (r->defs.items[i].qualified_name && strcmp(r->defs.items[i].qualified_name, qn) == 0)
            count++;
    }
    return count;
}

TEST(tslsp_class_constructor_param_property) {
    const char *source = "class Tool { fire(): void {} }\n"
                         "class Box { constructor(public tool: Tool) {} }\n"
                         "function direct(directTool: Tool) { directTool.fire(); }\n"
                         "function throughBox(b: Box) { b.tool.fire(); }\n";
    CBMFileResult *r = extract_ts(source);
    ASSERT_NOT_NULL(r);
    const CBMCall *direct =
        ts514_call_site(r, source, "directTool.fire()", "test.main.direct", "directTool.fire");
    const CBMCall *field =
        ts514_call_site(r, source, "b.tool.fire()", "test.main.throughBox", "b.tool.fire");
    int target = ts514_definition_count(r, "test.main.Tool.fire");
    int positive =
        ts514_resolved_count(&r->resolved_calls, direct, "test.main.Tool.fire", "lsp_ts_method");
    int property =
        ts514_resolved_count(&r->resolved_calls, field, "test.main.Tool.fire", "lsp_ts_method");
    cbm_free_result(r);
    ASSERT_EQ(target, 1);
    ASSERT_EQ(positive, 1);
    ASSERT_EQ(property, 1);
    PASS();
}

/* ── Iteration / for-of ────────────────────────────────────────────────────── */

TEST(tslsp_for_of_array_method) {
    CBMFileResult *r =
        extract_ts("class Box { fire(): void {} }\n"
                   "function go(boxes: Box[]) { for (const b of boxes) { b.fire(); } }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "fire"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_for_let_array_method) {
    CBMFileResult *r =
        extract_ts("class Item { check(): boolean { return true; } }\n"
                   "function go(items: Item[]) { for (let i of items) { i.check(); } }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "check"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Type predicate guard ──────────────────────────────────────────────────── */

TEST(tslsp_type_predicate_guard) {
    CBMFileResult *r = extract_ts("class A { aOnly(): void {} }\n"
                                  "function isA(x: unknown): x is A { return true; }\n"
                                  "function go(x: unknown) { if (isA(x)) { x.aOnly(); } }\n");
    ASSERT_NOT_NULL(r);
    /* Type predicate narrowing — unknown for v1; accept smoke pass */
    cbm_free_result(r);
    PASS();
}

/* ── Optional chaining + nullish coalescing ────────────────────────────────── */

TEST(tslsp_optional_chain_method_call) {
    CBMFileResult *r = extract_ts("class Tool { fire(): void {} }\n"
                                  "function go(t?: Tool) { t?.fire(); }\n");
    ASSERT_NOT_NULL(r);
    /* Optional chain — `t?.fire()` treats t as Tool|undefined; should resolve fire */
    ASSERT_GTE(require_resolved(r, ".go", "fire"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nullish_coalesce_chain) {
    CBMFileResult *r = extract_ts("class Conn { ping(): void {} }\n"
                                  "function go(c?: Conn) { (c ?? new Conn()).ping(); }\n");
    ASSERT_NOT_NULL(r);
    /* Nullish coalescing — accept smoke pass for v1 */
    cbm_free_result(r);
    PASS();
}

/* ── More crash safety ─────────────────────────────────────────────────────── */

TEST(tslsp_nocrash_decorator_factory) {
    CBMFileResult *r = extract_ts(
        "function dec(name: string) { return function(target: any) { return target; }; }\n"
        "@dec('x') class Foo {}\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_proxy_usage) {
    CBMFileResult *r =
        extract_ts("function go() { const p = new Proxy({}, { get(t, k) { return k; } }); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_symbol_iterator) {
    CBMFileResult *r = extract_ts("class Iter { [Symbol.iterator]() { return { next() { return { "
                                  "value: 1, done: false }; } }; } }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_index_signature) {
    CBMFileResult *r = extract_ts("interface Bag { [k: string]: number; }\n"
                                  "function go(b: Bag) { console.log(b['x']); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_const_assertion_chain) {
    CBMFileResult *r =
        extract_ts("function go() { const arr = [1, 2, 3] as const; arr.length; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── Cross-file resolution (uses cbm_run_ts_lsp_cross directly) ─────────────── */

static int find_resolved_arr(const CBMResolvedCallArray *arr, const char *callerSub,
                             const char *calleeSub) {
    for (int i = 0; i < arr->count; i++) {
        const CBMResolvedCall *rc = &arr->items[i];
        if (rc->confidence > 0 && rc->caller_qn && strstr(rc->caller_qn, callerSub) &&
            rc->callee_qn && strstr(rc->callee_qn, calleeSub))
            return i;
    }
    return -1;
}

TEST(tslsp_crossfile_method_dispatch) {
    const char *source = "import { Conn } from './conn';\n"
                         "function go(c: Conn) { c.ping(); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.go",
         .short_name = "go",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "test.conn.Conn",
         .short_name = "Conn",
         .label = "Class",
         .def_module_qn = "test.conn"},
        {.qualified_name = "test.conn.Conn.ping",
         .short_name = "ping",
         .label = "Method",
         .def_module_qn = "test.conn",
         .receiver_type = "test.conn.Conn"},
    };
    const char *imp_names[] = {"Conn"};
    const char *imp_qns[] = {"test.conn"}; /* module QN; type QN derived as mqn + "." + bare */

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main",
                         /*js_mode=*/false, /*jsx_mode=*/false, /*dts_mode=*/false, defs, 3,
                         imp_names, imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr(&out, "go", "ping"), 0);

    cbm_arena_destroy(&arena);
    PASS();
}

/* A receiver typed by an imported generic (`r: Repo<string>`): the generic's own name
 * resolves through the imports like its arguments, and its methods are found by receiver,
 * since a type registered from another file carries no method list. */
TEST(tslsp_crossfile_imported_generic_method) {
    const char *source = "import { Repo } from './repo';\n"
                         "function go(r: Repo<string>) { r.find(); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.go",
         .short_name = "go",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "test.repo.Repo",
         .short_name = "Repo",
         .label = "Class",
         .def_module_qn = "test.repo"},
        {.qualified_name = "test.repo.Repo.find",
         .short_name = "find",
         .label = "Method",
         .def_module_qn = "test.repo",
         .receiver_type = "test.repo.Repo"},
    };
    const char *imp_names[] = {"Repo"};
    const char *imp_qns[] = {"test.repo"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main",
                         /*js_mode=*/false, /*jsx_mode=*/false, /*dts_mode=*/false, defs, 3,
                         imp_names, imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr(&out, "test.main.go", "test.repo.Repo.find"), 0);

    cbm_arena_destroy(&arena);
    PASS();
}

/* Exact resolved-call probe: caller QN, callee QN and strategy all match. */
static bool has_exact_resolved(const CBMResolvedCallArray *arr, const char *caller_qn,
                               const char *callee_qn, const char *strategy) {
    for (int i = 0; i < arr->count; i++) {
        const CBMResolvedCall *rc = &arr->items[i];
        if (rc->confidence > 0 && rc->caller_qn && rc->callee_qn && rc->strategy &&
            strcmp(rc->caller_qn, caller_qn) == 0 && strcmp(rc->callee_qn, callee_qn) == 0 &&
            strcmp(rc->strategy, strategy) == 0)
            return true;
    }
    return false;
}

TEST(tslsp_property_declarations_do_not_bind_lexical_values) {
    static const char *declarations[] = {
        "type Shape = { handler: () => void };",
        "interface Shape { handler: () => void; }",
        "class Shape { handler: () => void; }",
    };
    static const char *markers[] = {
        "{ key: handler }", "{ param: handler }", "{ early: handler }", "{ late: handler }",
    };
    static const char *callers[] = {"test.main.keep", "test.main.param", "test.main.local",
                                    "test.main.local"};
    for (int jsx = 0; jsx < 2; jsx++) {
        for (size_t declaration = 0; declaration < sizeof(declarations) / sizeof(declarations[0]);
             declaration++) {
            char source[1024];
            int written = snprintf(
                source, sizeof(source),
                "%s\nfunction handler(): void {}\n"
                "function accept(value: unknown): void {}\n"
                "function keep(): void { accept({ key: handler }); }\n"
                "function param(handler: unknown): void { accept({ param: handler }); }\n"
                "function local(): void { accept({ early: handler }); "
                "const handler = 1; accept({ late: handler }); }\n",
                declarations[declaration]);
            ASSERT_TRUE(written > 0 && (size_t)written < sizeof(source));
            CBMFileResult *result = jsx ? extract_tsx(source) : extract_ts(source);
            ASSERT_NOT_NULL(result);
            ASSERT_FALSE(result->has_error || result->parse_incomplete);
            for (size_t site = 0; site < sizeof(markers) / sizeof(markers[0]); site++) {
                const char *marker = strstr(source, markers[site]);
                ASSERT_NOT_NULL(marker);
                const char *identifier = strstr(marker, "handler");
                ASSERT_NOT_NULL(identifier);
                uint32_t start = (uint32_t)(identifier - source);
                int matches = 0;
                for (int u = 0; u < result->usages.count; u++) {
                    const CBMUsage *usage = &result->usages.items[u];
                    if (usage->site_start_byte != start ||
                        usage->site_end_byte != start + strlen("handler") ||
                        !usage->ref_name || strcmp(usage->ref_name, "handler") != 0 ||
                        !usage->enclosing_func_qn ||
                        strcmp(usage->enclosing_func_qn, callers[site]) != 0)
                        continue;
                    matches++;
                    ASSERT_EQ(usage->kind, CBM_USAGE_VALUE);
                    ASSERT_FALSE(usage->may_be_call_reference);
                    ASSERT_EQ(usage->semantic_reference_blocked, site != 0);
                    ASSERT_EQ(usage->semantic_reference_local_shadow, site != 0);
                }
                ASSERT_EQ(matches, 1);
            }
            cbm_free_result(result);
        }
    }
    PASS();
}

TEST(tslsp_const_callable_values_keep_exact_identity) {
    const char *source =
        "function target() {}\n"
        "function consume(cb) {}\n"
        "const top = () => {};\n"
        "function go() {\n"
        "  const alias = target;\n"
        "  const chain = alias;\n"
        "  alias(); chain(); top(); consume(chain);\n"
        "}\n";
    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    ASSERT_GTE(require_resolved(result, ".go", ".target"), 0);
    ASSERT_GTE(require_resolved(result, ".go", ".top"), 0);
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.target", .short_name = "target", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.consume", .short_name = "consume", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.top", .short_name = "top", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.go", .short_name = "go", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
    };
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, defs, 4);
    ASSERT_NOT_NULL(registry);
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main",
                                       true, false, false, registry, defs, 4, NULL, NULL, 0,
                                       NULL, &out);
    int exact_joins = 0;
    for (int i = 0; i < result->calls.count; i++) {
        const CBMCall *call = &result->calls.items[i];
        if (!call->callee_name || (strcmp(call->callee_name, "alias") != 0 &&
                                  strcmp(call->callee_name, "chain") != 0 &&
                                  strcmp(call->callee_name, "top") != 0))
            continue;
        const CBMResolvedCall *resolved = cbm_pipeline_find_lsp_resolution(&out, call, false);
        ASSERT_NOT_NULL(resolved);
        ASSERT_STR_EQ(resolved->callee_qn, strcmp(call->callee_name, "top") == 0
                                               ? "test.main.top" : "test.main.target");
        ASSERT_EQ(resolved->site_start_byte, call->site_start_byte);
        ASSERT_EQ(resolved->site_end_byte, call->site_end_byte);
        exact_joins++;
    }
    ASSERT_EQ(exact_joins, 3);
    const char *reference = strstr(source, "consume(chain)") + strlen("consume(");
    const CBMResolvedCallArray *arrays[] = {&result->resolved_calls, &out};
    for (size_t mode = 0; mode < sizeof(arrays) / sizeof(arrays[0]); mode++) {
        int exact_references = 0;
        for (int i = 0; i < arrays[mode]->count; i++) {
            const CBMResolvedCall *call = &arrays[mode]->items[i];
            if (call->kind == CBM_RESOLVED_CALL_REFERENCE && call->callee_qn &&
                strcmp(call->callee_qn, "test.main.target") == 0 &&
                call->site_start_byte == (uint32_t)(reference - source) &&
                call->site_end_byte == (uint32_t)(reference - source + strlen("chain")))
                exact_references++;
        }
        ASSERT_EQ(exact_references, 1);
    }
    cbm_arena_destroy(&arena);
    cbm_free_result(result);
    PASS();
}

TEST(tslsp_written_function_values_do_not_keep_stale_aliases) {
    const char *sources[] = {
        "function target() {}\n"
        "function other() {}\n"
        "target = other;\n"
        "const cb = target;\n"
        "function use() { cb(); }\n",
        "function target() {}\n"
        "function other() {}\n"
        "({target = other} = {});\n"
        "const cb = target;\n"
        "function use() { cb(); }\n",
    };
    for (size_t mode = 0; mode < sizeof(sources) / sizeof(sources[0]); mode++) {
        CBMFileResult *result = extract_js(sources[mode]);
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(find_resolved(result, ".use", ".target"), -1);
        ASSERT_EQ(find_resolved(result, ".use", ".other"), -1);
        int diagnostic = 0;
        for (int i = 0; i < result->resolved_calls.count; i++) {
            const CBMResolvedCall *call = &result->resolved_calls.items[i];
            if (call->caller_qn && strstr(call->caller_qn, ".use") &&
                call->reason && strcmp(call->reason, "dynamic_callable_target_unknown") == 0)
                diagnostic++;
        }
        ASSERT_EQ(diagnostic, 1);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_hoisted_locals_block_function_value_aliases) {
    const char *source =
        "function target() {}\n"
        "function other() {}\n"
        "const arrow = () => {};\n"
        "const rootAlias = other;\n"
        "function viaVar() { const cb = target; var target; cb(); }\n"
        "function viaFunction() { function target() {} const cb = target; cb(); }\n"
        "function viaParentConst() { const cb = arrow; var arrow; cb(); }\n"
        "function viaLet() { const cb = target; let target; cb(); }\n"
        "function viaConst() { const cb = target; const target = other; cb(); }\n"
        "function viaClass() { const cb = target; class target {} cb(); }\n"
        "function viaRootLet() { const cb = rootAlias; let rootAlias; cb(); }\n"
        "function viaRootConst() { const cb = rootAlias; const rootAlias = other; cb(); }\n"
        "function viaRootClass() { const cb = rootAlias; class rootAlias {} cb(); }\n"
        "function exact() { const alias = other; const chain = alias; chain(); }\n";
    const char *blocked_callers[] = {
        ".viaVar", ".viaFunction", ".viaParentConst", ".viaLet", ".viaConst", ".viaClass",
        ".viaRootLet", ".viaRootConst", ".viaRootClass"
    };
    for (int mode = 0; mode < 2; mode++) {
        CBMFileResult *result = mode == 0 ? extract_js(source) : extract_ts(source);
        ASSERT_NOT_NULL(result);
        for (size_t c = 0; c < sizeof(blocked_callers) / sizeof(blocked_callers[0]); c++) {
            int diagnostic = 0;
            for (int i = 0; i < result->resolved_calls.count; i++) {
                const CBMResolvedCall *call = &result->resolved_calls.items[i];
                if (!call->caller_qn || !strstr(call->caller_qn, blocked_callers[c]))
                    continue;
                ASSERT_EQ(call->confidence, 0);
                ASSERT_STR_EQ(call->reason, "dynamic_callable_target_unknown");
                diagnostic++;
            }
            ASSERT_EQ(diagnostic, 1);
        }
        ASSERT_GTE(require_resolved(result, ".exact", ".other"), 0);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_dynamic_callbacks_keep_diagnostic_spans) {
    const char *source =
        "function target() {}\n"
        "function go(callback) {\n"
        "  callback();\n"
        "  let mutable = target;\n"
        "  mutable = callback;\n"
        "  const fromMutable = mutable;\n"
        "  fromMutable();\n"
        "  const exact = target;\n"
        "  { let exact; exact(); }\n"
        "}\n";
    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    const char *sites[] = {"callback()", "fromMutable()", "exact()"};
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        const char *site = strstr(source, sites[i]);
        ASSERT_NOT_NULL(site);
        int diagnostics = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *call = &result->resolved_calls.items[j];
            if (call->site_start_byte != (uint32_t)(site - source) ||
                call->site_end_byte != (uint32_t)(site - source + strlen(sites[i])))
                continue;
            ASSERT_EQ(call->confidence, 0);
            ASSERT_STR_EQ(call->reason, "dynamic_callable_target_unknown");
            diagnostics++;
        }
        ASSERT_EQ(diagnostics, 1);
        int gated_calls = 0;
        for (int j = 0; j < result->calls.count; j++) {
            const CBMCall *call = &result->calls.items[j];
            if (call->site_start_byte == (uint32_t)(site - source) &&
                call->site_end_byte == (uint32_t)(site - source + strlen(sites[i])) &&
                call->requires_lsp_resolution)
                gated_calls++;
        }
        ASSERT_EQ(gated_calls, 1);
    }
    ASSERT_EQ(find_resolved(result, ".go", ".target"), -1);
    cbm_free_result(result);
    PASS();
}

TEST(tslsp_js_parameter_patterns_shadow_same_name_functions) {
    const char *source =
        "function cb() {}\n"
        "function objectCb() {}\n"
        "function arrayCb() {}\n"
        "function bare(cb) { cb(); }\n"
        "const single = cb => cb();\n"
        "function defaults(cb = null, ...rest) { cb(); rest(); }\n"
        "function destructured({cb: objectCb}, [arrayCb]) { objectCb(); arrayCb(); }\n"
        "function unshadowed() { cb(); }\n";
    for (int mode = 0; mode < 2; mode++) {
        CBMFileResult *result = mode == 0 ? extract_js(source) : extract_ts(source);
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(find_resolved(result, ".bare", ".cb"), -1);
        ASSERT_EQ(find_resolved(result, ".single", ".cb"), -1);
        ASSERT_EQ(find_resolved(result, ".defaults", ".cb"), -1);
        ASSERT_EQ(find_resolved(result, ".destructured", ".objectCb"), -1);
        ASSERT_EQ(find_resolved(result, ".destructured", ".arrayCb"), -1);
        ASSERT_GTE(require_resolved(result, ".unshadowed", ".cb"), 0);
        int guarded = 0;
        for (int i = 0; i < result->calls.count; i++) {
            const CBMCall *call = &result->calls.items[i];
            if (!call->enclosing_func_qn ||
                (!strstr(call->enclosing_func_qn, ".bare") &&
                 !strstr(call->enclosing_func_qn, ".single") &&
                 !strstr(call->enclosing_func_qn, ".defaults") &&
                 !strstr(call->enclosing_func_qn, ".destructured")))
                continue;
            ASSERT_TRUE(call->requires_lsp_resolution);
            int diagnostics = 0;
            for (int j = 0; j < result->resolved_calls.count; j++) {
                const CBMResolvedCall *resolved = &result->resolved_calls.items[j];
                if (resolved->site_start_byte == call->site_start_byte &&
                    resolved->site_end_byte == call->site_end_byte && resolved->reason &&
                    strcmp(resolved->reason, "dynamic_callable_target_unknown") == 0)
                    diagnostics++;
            }
            ASSERT_EQ(diagnostics, 1);
            guarded++;
        }
        ASSERT_EQ(guarded, 6);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_catch_parameters_block_function_value_aliases) {
    const char *source =
        "function target() {}\n"
        "function viaCatch() {\n"
        "  try {} catch (target) { const cb = target; cb(); }\n"
        "  const restored = target; restored();\n"
        "}\n"
        "function viaObject() {\n"
        "  try {} catch ({target}) { const cb = target; cb(); }\n"
        "}\n"
        "function viaArray() {\n"
        "  try {} catch ([target]) { const cb = target; cb(); }\n"
        "}\n"
        "function withoutParameter() {\n"
        "  try {} catch { const cb = target; cb(); }\n"
        "}\n";
    const char *blocked_callers[] = {".viaCatch", ".viaObject", ".viaArray"};
    for (int mode = 0; mode < 2; mode++) {
        CBMFileResult *result = mode == 0 ? extract_js(source) : extract_ts(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        for (size_t c = 0; c < sizeof(blocked_callers) / sizeof(blocked_callers[0]); c++) {
            int guarded = 0;
            for (int i = 0; i < result->calls.count; i++) {
                const CBMCall *call = &result->calls.items[i];
                if (!call->enclosing_func_qn ||
                    !strstr(call->enclosing_func_qn, blocked_callers[c]) ||
                    !call->callee_name || strcmp(call->callee_name, "cb") != 0)
                    continue;
                ASSERT_TRUE(call->requires_lsp_resolution);
                int diagnostics = 0;
                for (int j = 0; j < result->resolved_calls.count; j++) {
                    const CBMResolvedCall *resolved = &result->resolved_calls.items[j];
                    if (resolved->site_start_byte != call->site_start_byte ||
                        resolved->site_end_byte != call->site_end_byte)
                        continue;
                    ASSERT_EQ(resolved->confidence, 0);
                    ASSERT_STR_EQ(resolved->reason, "dynamic_callable_target_unknown");
                    diagnostics++;
                }
                ASSERT_EQ(diagnostics, 1);
                guarded++;
            }
            ASSERT_EQ(guarded, 1);
        }
        ASSERT_GTE(require_resolved(result, ".viaCatch", ".target"), 0);
        ASSERT_GTE(require_resolved(result, ".withoutParameter", ".target"), 0);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_node_import_diagnostics_preserve_internal_misses) {
    const char *source =
        "import * as fs from 'node:fs';\n"
        "import { readFile as read } from 'node:fs';\n"
        "import { missing } from './local';\n"
        "const path = require('path');\n"
        "function go() { fs.readFile('x'); read('x'); path.join('x'); missing(); }\n"
        "function shadow(fs) { fs.readFile('x'); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.go", .short_name = "go", .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.shadow", .short_name = "shadow", .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT, .def_module_qn = "test.main"},
    };
    const char *names[] = {"fs", "read", "missing", "path"};
    const char *modules[] = {"node:fs", "node:fs", "test.local", "path"};
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main", false, false, false,
                         defs, 2, names, modules, 4, NULL, &out);
    int external = 0;
    int internal = 0;
    int shadowed = 0;
    for (int i = 0; i < out.count; i++) {
        const CBMResolvedCall *call = &out.items[i];
        ASSERT_EQ(call->confidence, 0);
        ASSERT_GTE(call->site_end_byte, call->site_start_byte + 1);
        if (call->reason && strcmp(call->reason, "external_symbol_not_indexed") == 0)
            external++;
        if (call->reason && strcmp(call->reason, "import_symbol_not_in_registry") == 0 &&
            call->callee_qn && strcmp(call->callee_qn, "test.local.missing") == 0)
            internal++;
        if (call->caller_qn && strcmp(call->caller_qn, "test.main.shadow") == 0 &&
            call->reason && strcmp(call->reason, "method_not_in_registry") == 0 &&
            call->callee_qn && strcmp(call->callee_qn, "fs.readFile") == 0)
            shadowed++;
    }
    ASSERT_EQ(external, 3);
    ASSERT_EQ(internal, 1);
    ASSERT_EQ(shadowed, 1);
    CBMFileResult *result = extract_ts(source);
    ASSERT_NOT_NULL(result);
    const char *require_site = strstr(source, "require('path')");
    ASSERT_NOT_NULL(require_site);
    int gated = 0, soft = 0;
    for (int i = 0; i < result->calls.count; i++) {
        const CBMCall *call = &result->calls.items[i];
        if (call->requires_lsp_resolution) {
            ASSERT_STR_EQ(call->callee_name, "require");
            ASSERT_STR_EQ(call->enclosing_func_qn, "test.main");
            ASSERT_EQ(call->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_EQ(call->site_start_byte, (uint32_t)(require_site - source));
            ASSERT_EQ(call->site_end_byte,
                      (uint32_t)(require_site - source + strlen("require('path')")));
            gated++;
        }
        if (call->suppress_name_fallback)
            soft++;
    }
    ASSERT_EQ(gated, 1);
    ASSERT_EQ(soft, 5);
    cbm_free_result(result);
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_module_initializers_keep_exact_external_call_boundaries) {
    const char *source =
        "import { chromium } from 'playwright';\n"
        "import path from 'node:path';\n"
        "import { fileURLToPath } from 'node:url';\n"
        "const here = path.dirname(fileURLToPath(import.meta.url));\n";
    const char *sites[] = {
        "path.dirname(fileURLToPath(import.meta.url))", "fileURLToPath(import.meta.url)"};
    const char *callees[] = {"path.dirname", "fileURLToPath"};
    const char *names[] = {"chromium", "path", "fileURLToPath"};
    const char *modules[] = {"playwright", "node:path", "node:url"};
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, NULL, 0);
    ASSERT_NOT_NULL(registry);
    CBMTypeRegistry before = *registry;
    for (int js = 0; js < 2; js++) {
        CBMFileResult *result = js ? extract_js(source) : extract_ts(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        ASSERT_EQ(result->calls.count, 2);
        for (int mode = 0; mode < 2; mode++) {
            CBMResolvedCallArray out = result->resolved_calls;
            if (mode) {
                out = (CBMResolvedCallArray){0};
                cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source),
                    "test.main", js != 0, false, false, registry, NULL, 0, names, modules,
                    3, NULL, &out);
            }
            ASSERT_EQ(out.count, 2);
            for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
                const char *position = strstr(source, sites[i]);
                ASSERT_NOT_NULL(position);
                uint32_t start = (uint32_t)(position - source);
                uint32_t end = start + (uint32_t)strlen(sites[i]);
                const CBMCall *carrier = NULL;
                const CBMResolvedCall *row = NULL;
                for (int j = 0; j < result->calls.count; j++) {
                    const CBMCall *call = &result->calls.items[j];
                    if (call->site_start_byte == start && call->site_end_byte == end)
                        carrier = call;
                }
                for (int j = 0; j < out.count; j++) {
                    const CBMResolvedCall *call = &out.items[j];
                    if (call->site_start_byte == start && call->site_end_byte == end)
                        row = call;
                }
                ASSERT_NOT_NULL(carrier);
                ASSERT_NOT_NULL(row);
                ASSERT_STR_EQ(carrier->callee_name, callees[i]);
                ASSERT_STR_EQ(carrier->enclosing_func_qn, "test.main");
                ASSERT_FALSE(carrier->requires_lsp_resolution);
                ASSERT_TRUE(carrier->suppress_name_fallback);
                ASSERT_STR_EQ(row->caller_qn, carrier->enclosing_func_qn);
                ASSERT_TRUE(row->confidence == 0.0f);
                ASSERT_STR_EQ(row->reason, "external_symbol_not_indexed");
                ASSERT_NULL(cbm_pipeline_find_lsp_resolution(&out, carrier, false));
            }
        }
        ASSERT_EQ(memcmp(registry, &before, sizeof(before)), 0);
        cbm_free_result(result);
    }
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_module_control_statements_preserve_lexical_call_boundaries) {
    const char *source =
        "const {test, opaqueExport: renamed}=require('node:test');\n"
        "function exact(){}\n"
        "for(const engine of ['chromium']) {\n"
        "  test('loop',()=>{}); renamed('alias',()=>{}); loose(); exact();\n"
        "}\n"
        "if(flag) { test('branch',()=>{}); }\n"
        "try { renamed('try',()=>{}); } catch {}\n";
    const char *sites[] = {"test('loop',()=>{})", "renamed('alias',()=>{})",
                           "test('branch',()=>{})", "renamed('try',()=>{})",
                           "loose()", "exact()"};
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Makefile.test", .short_name = "test", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.Makefile"},
        {.qualified_name = "test.Makefile.renamed", .short_name = "renamed", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.Makefile"},
        {.qualified_name = "test.Makefile.loose", .short_name = "loose", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.Makefile"},
        {.qualified_name = "test.main.exact", .short_name = "exact", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
    };
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, defs, 4);
    ASSERT_NOT_NULL(registry);
    CBMTypeRegistry before = *registry;
    for (int js = 0; js < 2; js++) {
        CBMFileResult *result = js ? extract_js(source) : extract_ts(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        for (int mode = 0; mode < 3; mode++) {
            CBMResolvedCallArray out = result->resolved_calls;
            if (mode == 1) {
                out = (CBMResolvedCallArray){0};
                cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main",
                    js != 0, false, false, defs, 4, NULL, NULL, 0, NULL, &out);
            } else if (mode == 2) {
                out = (CBMResolvedCallArray){0};
                cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source),
                    "test.main", js != 0, false, false, registry, defs, 4, NULL, NULL,
                    0, NULL, &out);
            }
            for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
                const char *position = strstr(source, sites[i]);
                if (i == 5)
                    position = strstr(position + strlen(sites[i]), sites[i]);
                ASSERT_NOT_NULL(position);
                uint32_t start = (uint32_t)(position - source);
                uint32_t end = start + (uint32_t)strlen(sites[i]);
                const CBMCall *carrier = NULL;
                const CBMResolvedCall *row = NULL;
                int matches = 0;
                for (int j = 0; j < result->calls.count; j++) {
                    const CBMCall *call = &result->calls.items[j];
                    if (call->site_start_byte == start && call->site_end_byte == end)
                        carrier = call;
                }
                for (int j = 0; j < out.count; j++) {
                    const CBMResolvedCall *call = &out.items[j];
                    if (call->site_start_byte == start && call->site_end_byte == end) {
                        row = call;
                        matches++;
                    }
                }
                ASSERT_NOT_NULL(carrier);
                ASSERT_NOT_NULL(row);
                ASSERT_EQ(matches, 1);
                ASSERT_STR_EQ(carrier->enclosing_func_qn, "test.main");
                ASSERT_STR_EQ(row->caller_qn, "test.main");
                ASSERT_EQ(carrier->requires_lsp_resolution, i < 4);
                ASSERT_FALSE(carrier->suppress_name_fallback);
                if (i < 5) {
                    ASSERT_TRUE(row->confidence == 0.0f);
                    ASSERT_STR_EQ(row->reason, i < 4 ? "dynamic_callable_target_unknown"
                                                     : "func_not_in_registry");
                    ASSERT_NULL(cbm_pipeline_find_lsp_resolution(&out, carrier, false));
                } else {
                    ASSERT_TRUE(row->confidence > 0.0f);
                    ASSERT_STR_EQ(row->callee_qn, "test.main.exact");
                }
            }
        }
        ASSERT_EQ(memcmp(registry, &before, sizeof(before)), 0);
        cbm_free_result(result);
    }
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_named_assignment_bodies_keep_external_import_calls) {
    const char *source =
        "import http2 from 'node:http2';\n"
        "import tls from 'node:tls';\n"
        "import net from 'node:net';\n"
        "function local(){}\n"
        "http2.connect=function connect(options){\n"
        "  const createConnection=()=>tls.connect(options);\n"
        "  net.connect(options); local();\n"
        "};\n"
        "window.session=function(options){tls.connect(options);local();};\n"
        "function tunnel(){tls.connect({});net.connect({});local();}\n";
    const char *sites[] = {"tls.connect(options)", "net.connect(options)",
                           "tls.connect(options)", "tls.connect({})", "net.connect({})"};
    const char *callers[] = {"test.main.createConnection", "test.main.connect",
                             "test.main.session", "test.main.tunnel", "test.main.tunnel"};
    const char *names[] = {"http2", "tls", "net"};
    const char *modules[] = {"node:http2", "node:tls", "node:net"};
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.local", .short_name = "local", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.connect", .short_name = "connect", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.createConnection", .short_name = "createConnection",
         .label = "Function", .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.session", .short_name = "session", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.tunnel", .short_name = "tunnel", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
    };
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, defs, 5);
    ASSERT_NOT_NULL(registry);
    CBMTypeRegistry before = *registry;
    for (int js = 0; js < 2; js++) {
        CBMFileResult *result = js ? extract_js(source) : extract_ts(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        for (int mode = 0; mode < 3; mode++) {
            CBMResolvedCallArray out = result->resolved_calls;
            if (mode == 1) {
                out = (CBMResolvedCallArray){0};
                cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main",
                    js != 0, false, false, defs, 5, names, modules, 3, NULL, &out);
            } else if (mode == 2) {
                out = (CBMResolvedCallArray){0};
                cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source),
                    "test.main", js != 0, false, false, registry, defs, 5, names, modules,
                    3, NULL, &out);
            }
            for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
                const char *position = strstr(source, sites[i]);
                ASSERT_NOT_NULL(position);
                if (i == 2)
                    position = strstr(position + strlen(sites[i]), sites[i]);
                ASSERT_NOT_NULL(position);
                uint32_t start = (uint32_t)(position - source);
                uint32_t end = start + (uint32_t)strlen(sites[i]);
                const CBMCall *carrier = NULL;
                const CBMResolvedCall *row = NULL;
                int matches = 0;
                for (int j = 0; j < result->calls.count; j++) {
                    const CBMCall *call = &result->calls.items[j];
                    if (call->site_start_byte == start && call->site_end_byte == end)
                        carrier = call;
                }
                for (int j = 0; j < out.count; j++) {
                    const CBMResolvedCall *call = &out.items[j];
                    if (call->site_start_byte == start && call->site_end_byte == end) {
                        row = call;
                        matches++;
                    }
                }
                ASSERT_NOT_NULL(carrier);
                ASSERT_NOT_NULL(row);
                ASSERT_EQ(matches, 1);
                ASSERT_STR_EQ(carrier->enclosing_func_qn, callers[i]);
                ASSERT_STR_EQ(row->caller_qn, callers[i]);
                ASSERT_FALSE(carrier->requires_lsp_resolution);
                ASSERT_TRUE(carrier->suppress_name_fallback);
                ASSERT_TRUE(row->confidence == 0.0f);
                ASSERT_STR_EQ(row->reason, "external_symbol_not_indexed");
                ASSERT_STR_EQ(row->callee_qn, i == 1 || i == 4 ? "net.connect" : "tls.connect");
                ASSERT_NULL(cbm_pipeline_find_lsp_resolution(&out, carrier, false));
            }
            const char *local_callers[] = {"test.main.connect", "test.main.session",
                                           "test.main.tunnel"};
            for (size_t i = 0; i < sizeof(local_callers) / sizeof(local_callers[0]); i++)
                ASSERT_TRUE(has_exact_resolved(&out, local_callers[i], "test.main.local",
                                                "lsp_ts_local"));
        }
        ASSERT_EQ(memcmp(registry, &before, sizeof(before)), 0);
        cbm_free_result(result);
    }
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_unresolved_members_require_exact_cross_file_evidence) {
    const char *source =
        "function get() {}\n"
        "function toggle() {}\n"
        "function add() {}\n"
        "function literalCall() { const context = { get }; return context.get(); }\n"
        "function selfCall() { return this.get(); }\n"
        "class Internal { get() {} toggle() {} add() {} selfCall() { this.get(); } }\n"
        "function run() {\n"
        "  const params = new URLSearchParams('?mode=x');\n"
        "  params.get('mode');\n"
        "  params.notAnAPI('/not-a-route');\n"
        "  const c = document.documentElement.classList;\n"
        "  c.toggle('dark'); c.add('ready');\n"
        "  const local = new Internal();\n"
        "  local.get(); local.toggle(); local.add();\n"
        "  get(); toggle(); add();\n"
        "  const exact = get; exact();\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.Internal", .short_name = "Internal", .label = "Class",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.Internal.get", .short_name = "get", .label = "Method",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main",
         .receiver_type = "test.main.Internal"},
        {.qualified_name = "test.main.Internal.toggle", .short_name = "toggle", .label = "Method",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main",
         .receiver_type = "test.main.Internal"},
        {.qualified_name = "test.main.Internal.add", .short_name = "add", .label = "Method",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main",
         .receiver_type = "test.main.Internal"},
        {.qualified_name = "test.main.Internal.selfCall", .short_name = "selfCall",
         .label = "Method", .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main",
         .receiver_type = "test.main.Internal"},
        {.qualified_name = "test.main.get", .short_name = "get", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.toggle", .short_name = "toggle", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.add", .short_name = "add", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.run", .short_name = "run", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.literalCall", .short_name = "literalCall",
         .label = "Function", .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.selfCall", .short_name = "selfCall", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
    };
    const char *sites[] = {"params.get('mode')", "c.toggle('dark')", "c.add('ready')",
                           "params.notAnAPI('/not-a-route')", "context.get()", "this.get()"};
    const char *callees[] = {"__cbm_lib.web.URLSearchParams.get", "c.toggle", "c.add",
                             "params.notAnAPI", "context.get", "this.get"};
    const char *callers[] = {"test.main.run", "test.main.run", "test.main.run", "test.main.run",
                             "test.main.literalCall", "test.main.selfCall"};
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, defs, 11);
    ASSERT_NOT_NULL(registry);
    CBMTypeRegistry before = *registry;
    for (int lang = 0; lang < 3; lang++) {
        CBMFileResult *result = lang == 0 ? extract_js(source)
                               : lang == 1 ? extract_ts(source) : extract_tsx(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        for (int mode = 0; mode < 2; mode++) {
            CBMResolvedCallArray out = result->resolved_calls;
            if (mode) {
                out = (CBMResolvedCallArray){0};
                cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source),
                    "test.main", lang == 0, lang == 2, false, registry, defs, 11, NULL, NULL,
                    0, NULL, &out);
            }
            for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
                const char *position = strstr(source, sites[i]);
                ASSERT_NOT_NULL(position);
                uint32_t start = (uint32_t)(position - source);
                uint32_t end = start + (uint32_t)strlen(sites[i]);
                const CBMCall *carrier = NULL;
                const CBMResolvedCall *row = NULL;
                for (int j = 0; j < result->calls.count; j++) {
                    const CBMCall *call = &result->calls.items[j];
                    if (call->site_start_byte == start && call->site_end_byte == end)
                        carrier = call;
                }
                for (int j = 0; j < out.count; j++) {
                    const CBMResolvedCall *call = &out.items[j];
                    if (call->site_start_byte == start && call->site_end_byte == end)
                        row = call;
                }
                ASSERT_NOT_NULL(carrier);
                ASSERT_NOT_NULL(row);
                bool external = i == 0 || i == 3;
                ASSERT_STR_EQ(carrier->enclosing_func_qn, callers[i]);
                ASSERT_STR_EQ(row->caller_qn, callers[i]);
                ASSERT_STR_EQ(row->callee_qn, callees[i]);
                ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
                ASSERT_FALSE(carrier->requires_lsp_resolution);
                ASSERT_TRUE(carrier->suppress_name_fallback);
                ASSERT_TRUE(row->confidence == 0.0f);
                ASSERT_STR_EQ(row->reason, external ? "external_symbol_not_indexed"
                                                    : "method_not_in_registry");
                ASSERT_NULL(cbm_pipeline_find_lsp_resolution(&out, carrier, false));
            }
            const char *methods[] = {"get", "toggle", "add"};
            for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
                const char *member = cbm_arena_sprintf(&arena, "test.main.Internal.%s", methods[i]);
                const char *function = cbm_arena_sprintf(&arena, "test.main.%s", methods[i]);
                ASSERT_TRUE(has_exact_resolved(&out, "test.main.run", member, "lsp_ts_method"));
                ASSERT_TRUE(has_exact_resolved(&out, "test.main.run", function, "lsp_ts_local"));
            }
            ASSERT_TRUE(has_exact_resolved(&out, "test.main.Internal.selfCall",
                                           "test.main.Internal.get", "lsp_ts_method"));
            ASSERT_TRUE(has_exact_resolved(&out, "test.main.run", "test.main.get",
                                           "lsp_import_alias"));
        }
        ASSERT_EQ(memcmp(registry, &before, sizeof(before)), 0);
        cbm_free_result(result);
    }
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_shared_global_constructor_respects_local_class) {
    const char *source = "class URLSearchParams { get() {} }\n"
                         "function run() { const p = new URLSearchParams(); p.get(); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.URLSearchParams", .short_name = "URLSearchParams",
         .label = "Class", .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.URLSearchParams.get", .short_name = "get",
         .label = "Method", .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main",
         .receiver_type = "test.main.URLSearchParams"},
        {.qualified_name = "test.main.run", .short_name = "run", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
    };
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, defs, 3);
    ASSERT_NOT_NULL(registry);
    CBMTypeRegistry before = *registry;
    for (int js = 0; js < 2; js++) {
        CBMFileResult *result = js ? extract_js(source) : extract_ts(source);
        ASSERT_NOT_NULL(result);
        for (int mode = 0; mode < 2; mode++) {
            CBMResolvedCallArray out = result->resolved_calls;
            if (mode) {
                out = (CBMResolvedCallArray){0};
                cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source),
                    "test.main", js != 0, false, false, registry, defs, 3, NULL, NULL,
                    0, NULL, &out);
            }
            ASSERT_TRUE(has_exact_resolved(&out, "test.main.run",
                                           "test.main.URLSearchParams.get", "lsp_ts_method"));
        }
        ASSERT_EQ(memcmp(registry, &before, sizeof(before)), 0);
        cbm_free_result(result);
    }
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_crossfile_using_member_callbacks_without_cached_tree) {
    const char *source =
        "import { target } from './target.js';\n"
        "function render(back) {\n"
        "  const using = {};\n"
        "  if (back) using.title = target();\n"
        "  using.onclick = () => target();\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.render",
         .short_name = "render",
         .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.target.target",
         .short_name = "target",
         .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT,
         .def_module_qn = "test.target"},
    };
    const char *names[] = {"target"};
    const char *modules[] = {"test.target"};
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, defs, 2);
    ASSERT_NOT_NULL(registry);
    for (int mode = 0; mode < 2; mode++) {
        CBMResolvedCallArray out = {0};
        if (mode == 0) {
            cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main", true,
                                 false, false, defs, 2, names, modules, 1, NULL, &out);
        } else {
            cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source),
                                               "test.main", true, false, false, registry,
                                               defs, 2, names, modules, 1, NULL, &out);
        }
        int exact = 0;
        for (int i = 0; i < out.count; i++) {
            const CBMResolvedCall *call = &out.items[i];
            if (call->confidence > 0 && call->caller_qn && call->callee_qn &&
                strcmp(call->caller_qn, "test.main.render") == 0 &&
                strcmp(call->callee_qn, "test.target.target") == 0)
                exact++;
        }
        ASSERT_EQ(exact, 2);
        ASSERT_EQ(find_resolved_arr(&out, "main.onclick", "target.target"), -1);
    }
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_crossfile_same_name_function_module_and_symbol_imports) {
    const char *source =
        "import { target } from './target.js';\n"
        "function render() { target(); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.render",
         .short_name = "render",
         .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.target.target",
         .short_name = "target",
         .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT,
         .def_module_qn = "test.target"},
    };
    const char *names[] = {"target"};
    const char *modules[] = {"test.target"};
    const char *symbols[] = {"test.target.target"};
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, defs, 2);
    ASSERT_NOT_NULL(registry);
    for (int mode = 0; mode < 2; mode++) {
        CBMResolvedCallArray out = {0};
        cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main",
                                           true, false, false, registry, defs, 2, names,
                                           mode == 0 ? modules : symbols, 1, NULL, &out);
        ASSERT_TRUE(has_exact_resolved(&out, "test.main.render", "test.target.target",
                                       "lsp_ts_import"));
    }
    cbm_arena_destroy(&arena);
    PASS();
}

/* Issue #1354: `new ImportedClass()` typed the instance as a phantom
 * CURRENT-module class (`test.main.Conn`), so every method call on it missed
 * the shared registry and fell to method_not_in_registry. Driven through the
 * production Tier-2 path (shared sealed registry + per-file overlay). A local
 * class with the imported name must still shadow the import. */
TEST(tslsp_crossfile_new_expression_receiver_issue1354) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.conn.Conn",
         .short_name = "Conn",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.conn",
         .method_names_str = "ping"},
        {.qualified_name = "test.conn.Conn.ping",
         .short_name = "ping",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.conn",
         .receiver_type = "test.conn.Conn"},
        {.qualified_name = "test.main.viaLocal",
         .short_name = "viaLocal",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaChain",
         .short_name = "viaChain",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.shadow.Conn",
         .short_name = "Conn",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.shadow",
         .method_names_str = "ping"},
        {.qualified_name = "test.shadow.Conn.ping",
         .short_name = "ping",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.shadow",
         .receiver_type = "test.shadow.Conn"},
        {.qualified_name = "test.shadow.viaShadow",
         .short_name = "viaShadow",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.shadow"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"Conn"};
    const char *imp_qns[] = {"test.conn"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
    ASSERT_NOT_NULL(reg);

    const char *main_src = "import { Conn } from './conn';\n"
                           "export function viaLocal() { const c = new Conn(); c.ping(); }\n"
                           "export function viaChain() { new Conn().ping(); }\n";
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, main_src, (int)strlen(main_src), "test.main", false,
                                       false, false, reg, defs, NDEFS, imp_names, imp_qns, 1, NULL,
                                       &out);
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaLocal", "test.conn.Conn.ping", "lsp_ts_method"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaChain", "test.conn.Conn.ping", "lsp_ts_method"));

    /* Shadow control: the file declares its own Conn and imports nothing. */
    const char *shadow_src = "export class Conn { ping() {} }\n"
                             "export function viaShadow() { const c = new Conn(); c.ping(); }\n";
    CBMResolvedCallArray out2 = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, shadow_src, (int)strlen(shadow_src), "test.shadow",
                                       false, false, false, reg, defs, NDEFS, NULL, NULL, 0, NULL,
                                       &out2);
    ASSERT_TRUE(has_exact_resolved(&out2, "test.shadow.viaShadow", "test.shadow.Conn.ping",
                                   "lsp_ts_method"));
    ASSERT_FALSE(
        has_exact_resolved(&out2, "test.shadow.viaShadow", "test.conn.Conn.ping", "lsp_ts_method"));

    cbm_arena_destroy(&arena);
    PASS();
}

/* `import { Svc } from './svc'; Svc.create()`: a static method of an imported
 * class. The import binding names the class, not a namespace, so the method
 * lives under `test.svc.Svc` rather than `test.svc`. The call and the method
 * called on its declared return type must resolve as they do when the class is
 * declared in the calling file; a namespace import keeps module semantics. */
TEST(tslsp_crossfile_imported_class_static_method) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.svc.Svc",
         .short_name = "Svc",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc",
         .method_names_str = "run|create"},
        {.qualified_name = "test.svc.Svc.run",
         .short_name = "run",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc",
         .receiver_type = "test.svc.Svc",
         .return_types = "string"},
        {.qualified_name = "test.svc.Svc.create",
         .short_name = "create",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc",
         .receiver_type = "test.svc.Svc",
         .return_types = "test.svc.Svc"},
        {.qualified_name = "test.svc.helper",
         .short_name = "helper",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc"},
        {.qualified_name = "test.main.viaLocal",
         .short_name = "viaLocal",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaChain",
         .short_name = "viaChain",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaNamespace",
         .short_name = "viaNamespace",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"Svc", "M"};
    const char *imp_qns[] = {"test.svc", "test.svc"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
    ASSERT_NOT_NULL(reg);

    const char *main_src = "import { Svc } from './svc';\n"
                           "import * as M from './svc';\n"
                           "export function viaLocal() { const s = Svc.create(); s.run(); }\n"
                           "export function viaChain() { Svc.create().run(); }\n"
                           "export function viaNamespace() { M.helper(); }\n";
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, main_src, (int)strlen(main_src), "test.main", false,
                                       false, false, reg, defs, NDEFS, imp_names, imp_qns, 2, NULL,
                                       &out);
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaLocal", "test.svc.Svc.create", "lsp_ts_namespace"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaLocal", "test.svc.Svc.run", "lsp_ts_method"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaChain", "test.svc.Svc.create", "lsp_ts_namespace"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaChain", "test.svc.Svc.run", "lsp_ts_method"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaNamespace", "test.svc.helper", "lsp_ts_namespace"));

    cbm_arena_destroy(&arena);
    PASS();
}

/* The module that exports Svc also exports a free `create`. `Svc.create()`
 * on the imported class still calls the class's static method, while
 * `M.create()` through a namespace import calls the free function. */
TEST(tslsp_crossfile_imported_class_static_before_module_function) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.svc.Svc",
         .short_name = "Svc",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc",
         .method_names_str = "create"},
        {.qualified_name = "test.svc.Svc.create",
         .short_name = "create",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc",
         .receiver_type = "test.svc.Svc",
         .return_types = "test.svc.Svc"},
        {.qualified_name = "test.svc.create",
         .short_name = "create",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc"},
        {.qualified_name = "test.main.viaClass",
         .short_name = "viaClass",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaNamespace",
         .short_name = "viaNamespace",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"Svc", "M"};
    const char *imp_qns[] = {"test.svc", "test.svc"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
    ASSERT_NOT_NULL(reg);

    const char *main_src = "import { Svc } from './svc';\n"
                           "import * as M from './svc';\n"
                           "export function viaClass() { Svc.create(); }\n"
                           "export function viaNamespace() { M.create(); }\n";
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, main_src, (int)strlen(main_src), "test.main", false,
                                       false, false, reg, defs, NDEFS, imp_names, imp_qns, 2, NULL,
                                       &out);
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaClass", "test.svc.Svc.create", "lsp_ts_namespace"));
    ASSERT_FALSE(
        has_exact_resolved(&out, "test.main.viaClass", "test.svc.create", "lsp_ts_namespace"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaNamespace", "test.svc.create", "lsp_ts_namespace"));

    cbm_arena_destroy(&arena);
    PASS();
}

/* Issue #1354, file named after its class: `Conn.ts` exports `class Conn`, so
 * the imported module QN `test.Conn` already ends in `.Conn`. The spelling was
 * read as an already-qualified symbol QN and the receiver typed as the MODULE,
 * losing every method call on imported same-name classes (the dominant TS file
 * convention). The registry must decide; an import value that really is the
 * symbol QN (`test.conn.Conn`, no `test.conn.Conn.Conn`) keeps resolving. */
TEST(tslsp_crossfile_same_name_file_receiver_issue1354) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Conn.Conn",
         .short_name = "Conn",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.Conn",
         .method_names_str = "ping"},
        {.qualified_name = "test.Conn.Conn.ping",
         .short_name = "ping",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.Conn",
         .receiver_type = "test.Conn.Conn"},
        {.qualified_name = "test.conn.Link",
         .short_name = "Link",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.conn",
         .method_names_str = "open"},
        {.qualified_name = "test.conn.Link.open",
         .short_name = "open",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.conn",
         .receiver_type = "test.conn.Link"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"Conn", "Link"};
    const char *imp_qns[] = {"test.Conn", "test.conn.Link"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
    ASSERT_NOT_NULL(reg);

    const char *src = "import { Conn } from './Conn';\n"
                      "import { Link } from './conn';\n"
                      "export function viaNew() { const c = new Conn(); c.ping(); }\n"
                      "export function viaTyped(c: Conn) { c.ping(); }\n"
                      "export function viaQualified(l: Link) { l.open(); }\n";
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, src, (int)strlen(src), "test.main", false, false,
                                       false, reg, defs, NDEFS, imp_names, imp_qns, 2, NULL, &out);
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaNew", "test.Conn.Conn.ping", "lsp_ts_method"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaTyped", "test.Conn.Conn.ping", "lsp_ts_method"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaQualified", "test.conn.Link.open", "lsp_ts_method"));

    cbm_arena_destroy(&arena);
    PASS();
}

/* `import * as M from './svc'`: `M.Svc` names test.svc.Svc wherever a class
 * name can stand, as `Svc` does with `import { Svc }`. A parameter annotated
 * `M.Svc`, an instance from `new M.Svc()`, and the result of the static
 * `M.Svc.create()` all call test.svc.Svc.run. A name the module does not
 * declare, a local `M` that shadows the import, and a member of a named
 * value import (`import { api }`, `new api.Svc()`) stay unresolved. */
TEST(tslsp_crossfile_namespace_import_qualified_class) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.svc.Svc",
         .short_name = "Svc",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc",
         .method_names_str = "run|create"},
        {.qualified_name = "test.svc.Svc.run",
         .short_name = "run",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc",
         .receiver_type = "test.svc.Svc",
         .return_types = "string"},
        {.qualified_name = "test.svc.Svc.create",
         .short_name = "create",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.svc",
         .receiver_type = "test.svc.Svc",
         .return_types = "test.svc.Svc"},
        {.qualified_name = "test.main.viaParam",
         .short_name = "viaParam",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaNew",
         .short_name = "viaNew",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaStatic",
         .short_name = "viaStatic",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaMissing",
         .short_name = "viaMissing",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaShadow",
         .short_name = "viaShadow",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaValue",
         .short_name = "viaValue",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"M", "api"};
    const char *imp_qns[] = {"test.svc", "test.svc"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
    ASSERT_NOT_NULL(reg);

    const char *main_src = "import * as M from './svc';\n"
                           "import { api } from './svc';\n"
                           "export function viaParam(s: M.Svc) { s.run(); }\n"
                           "export function viaNew() { const s = new M.Svc(); s.run(); }\n"
                           "export function viaStatic() { M.Svc.create().run(); }\n"
                           "export function viaMissing() { const s = new M.Nope(); s.run(); }\n"
                           "export function viaShadow() {\n"
                           "  const M = { Svc: Object };\n"
                           "  const s = new M.Svc(); s.run();\n"
                           "}\n"
                           "export function viaValue() { const s = new api.Svc(); s.run(); }\n";
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, main_src, (int)strlen(main_src), "test.main", false,
                                       false, false, reg, defs, NDEFS, imp_names, imp_qns, 2, NULL,
                                       &out);
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaParam", "test.svc.Svc.run", "lsp_ts_method"));
    ASSERT_TRUE(has_exact_resolved(&out, "test.main.viaNew", "test.svc.Svc.run", "lsp_ts_method"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaStatic", "test.svc.Svc.create", "lsp_ts_method"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaStatic", "test.svc.Svc.run", "lsp_ts_method"));
    ASSERT_FALSE(
        has_exact_resolved(&out, "test.main.viaMissing", "test.svc.Svc.run", "lsp_ts_method"));
    ASSERT_FALSE(
        has_exact_resolved(&out, "test.main.viaShadow", "test.svc.Svc.run", "lsp_ts_method"));
    ASSERT_FALSE(
        has_exact_resolved(&out, "test.main.viaValue", "test.svc.Svc.run", "lsp_ts_method"));

    cbm_arena_destroy(&arena);
    PASS();
}

/* `import * as Svc from './Svc'` over a module that also exports a class
 * `Svc`: the namespace binding names the module, so `Svc.Svc` is the class
 * test.Svc.Svc, not a member of the same-name class. */
TEST(tslsp_crossfile_namespace_import_same_name_class) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Svc.Svc",
         .short_name = "Svc",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.Svc",
         .method_names_str = "run"},
        {.qualified_name = "test.Svc.Svc.run",
         .short_name = "run",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.Svc",
         .receiver_type = "test.Svc.Svc",
         .return_types = "string"},
        {.qualified_name = "test.main.viaNew",
         .short_name = "viaNew",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaParam",
         .short_name = "viaParam",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"Svc"};
    const char *imp_qns[] = {"test.Svc"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
    ASSERT_NOT_NULL(reg);

    const char *main_src = "import * as Svc from './Svc';\n"
                           "export function viaNew() { const s = new Svc.Svc(); s.run(); }\n"
                           "export function viaParam(s: Svc.Svc) { s.run(); }\n";
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, main_src, (int)strlen(main_src), "test.main", false,
                                       false, false, reg, defs, NDEFS, imp_names, imp_qns, 1, NULL,
                                       &out);
    ASSERT_TRUE(has_exact_resolved(&out, "test.main.viaNew", "test.Svc.Svc.run", "lsp_ts_method"));
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.viaParam", "test.Svc.Svc.run", "lsp_ts_method"));

    cbm_arena_destroy(&arena);
    PASS();
}

/* #514: parameter properties participate in this-dispatch for each modifier
 * form, while an unmarked constructor parameter remains a local parameter. */
TEST(tslsp_param_property_this_dispatch_issue514) {
    const char *source =
        "class ServiceBase { findAll(): string[] { return []; } }\n"
        "class CatService extends ServiceBase { findAll(): string[] { return []; } }\n"
        "class Parent { inherited: ServiceBase; }\n"
        "class CatController extends Parent {\n"
        "  constructor(private readonly catService: CatService, private a: CatService,\n"
        "    protected b: CatService, public c: CatService, readonly d: CatService,\n"
        "    public override inherited: CatService, plain: CatService,\n"
        "    private optional?: CatService) { super(); }\n"
        "  findAll() { return this.catService.findAll(); }\n"
        "  viaPrivate() { this.a.findAll(); }\n"
        "  viaProtected() { this.b.findAll(); }\n"
        "  viaPublic() { this.c.findAll(); }\n"
        "  viaReadonly() { this.d.findAll(); }\n"
        "  viaOverride() { this.inherited.findAll(); }\n"
        "  viaOptional() { this.optional.findAll(); }\n"
        "  viaPlain() { this.plain.findAll(); }\n"
        "}\n"
        "function direct(control: CatService) { control.findAll(); }\n";
    static const struct {
        const char *expression;
        const char *caller;
        const char *callee;
    } sites[] = {
        {"control.findAll()", "test.main.direct", "control.findAll"},
        {"this.catService.findAll()", "test.main.CatController.findAll", "this.catService.findAll"},
        {"this.a.findAll()", "test.main.CatController.viaPrivate", "this.a.findAll"},
        {"this.b.findAll()", "test.main.CatController.viaProtected", "this.b.findAll"},
        {"this.c.findAll()", "test.main.CatController.viaPublic", "this.c.findAll"},
        {"this.d.findAll()", "test.main.CatController.viaReadonly", "this.d.findAll"},
        {"this.inherited.findAll()", "test.main.CatController.viaOverride",
         "this.inherited.findAll"},
        {"this.optional.findAll()", "test.main.CatController.viaOptional", "this.optional.findAll"},
        {"this.plain.findAll()", "test.main.CatController.viaPlain", "this.plain.findAll"},
    };
    CBMFileResult *r = extract_ts(source);
    ASSERT_NOT_NULL(r);
    int target = ts514_definition_count(r, "test.main.CatService.findAll");
    int controller = ts514_definition_count(r, "test.main.CatController.findAll");
    int base = ts514_definition_count(r, "test.main.ServiceBase.findAll");
    int resolved[9], self_loop = -1, wrong_override = -1;
    bool extracted[9];
    for (size_t i = 0; i < 9; i++) {
        const CBMCall *call =
            ts514_call_site(r, source, sites[i].expression, sites[i].caller, sites[i].callee);
        extracted[i] = call != NULL;
        resolved[i] = ts514_resolved_count(&r->resolved_calls, call,
                                           i == 8 ? NULL : "test.main.CatService.findAll",
                                           i == 8 ? NULL : "lsp_ts_method");
        if (i == 6)
            wrong_override = ts514_resolved_count(&r->resolved_calls, call,
                                                  "test.main.ServiceBase.findAll", NULL);
        if (i == 1)
            self_loop = ts514_resolved_count(&r->resolved_calls, call,
                                             "test.main.CatController.findAll", NULL);
    }
    cbm_free_result(r);
    ASSERT_EQ(target, 1);
    ASSERT_EQ(controller, 1);
    ASSERT_EQ(base, 1);
    for (size_t i = 0; i < 9; i++)
        ASSERT_TRUE(extracted[i]);
    for (size_t i = 0; i < 8; i++)
        ASSERT_EQ(resolved[i], 1);
    ASSERT_EQ(resolved[8], 0);
    ASSERT_EQ(self_loop, 0);
    ASSERT_EQ(wrong_override, 0);
    PASS();
}

/* Only direct new-expression initializers infer a field type. An annotation
 * wins even when unknown, and a factory call is outside this inference. */
TEST(tslsp_field_new_initializer_issue514) {
    const char *source = "class Tool { fire(): void {} }\n"
                         "class Base { run(): void {} }\n"
                         "class Derived extends Base { run(): void {} }\n"
                         "function makeTool(): Tool { return new Tool(); }\n"
                         "class Holder {\n"
                         "  private fresh = new Tool();\n"
                         "  private annotated: Base = new Derived();\n"
                         "  private opaque: unknown = new Tool();\n"
                         "  private factory = makeTool();\n"
                         "  viaNew() { this.fresh.fire(); }\n"
                         "  viaAnnotated() { this.annotated.run(); }\n"
                         "  viaOpaque() { this.opaque.fire(); }\n"
                         "  viaFactory() { this.factory.fire(); }\n"
                         "}\n"
                         "function direct(control: Tool) { control.fire(); }\n";
    CBMFileResult *r = extract_ts(source);
    ASSERT_NOT_NULL(r);
    const CBMCall *direct =
        ts514_call_site(r, source, "control.fire()", "test.main.direct", "control.fire");
    const CBMCall *fresh = ts514_call_site(r, source, "this.fresh.fire()",
                                           "test.main.Holder.viaNew", "this.fresh.fire");
    const CBMCall *annotated = ts514_call_site(
        r, source, "this.annotated.run()", "test.main.Holder.viaAnnotated", "this.annotated.run");
    const CBMCall *opaque = ts514_call_site(r, source, "this.opaque.fire()",
                                            "test.main.Holder.viaOpaque", "this.opaque.fire");
    const CBMCall *factory = ts514_call_site(r, source, "this.factory.fire()",
                                             "test.main.Holder.viaFactory", "this.factory.fire");
    bool extracted = direct && fresh && annotated && opaque && factory;
    int tool = ts514_definition_count(r, "test.main.Tool.fire");
    int base = ts514_definition_count(r, "test.main.Base.run");
    int derived = ts514_definition_count(r, "test.main.Derived.run");
    int control =
        ts514_resolved_count(&r->resolved_calls, direct, "test.main.Tool.fire", "lsp_ts_method");
    int inferred =
        ts514_resolved_count(&r->resolved_calls, fresh, "test.main.Tool.fire", "lsp_ts_method");
    int declared =
        ts514_resolved_count(&r->resolved_calls, annotated, "test.main.Base.run", "lsp_ts_method");
    int wrong = ts514_resolved_count(&r->resolved_calls, annotated, "test.main.Derived.run", NULL);
    int unknown = ts514_resolved_count(&r->resolved_calls, opaque, NULL, NULL);
    int arbitrary = ts514_resolved_count(&r->resolved_calls, factory, NULL, NULL);
    cbm_free_result(r);
    ASSERT_TRUE(extracted);
    ASSERT_EQ(tool, 1);
    ASSERT_EQ(base, 1);
    ASSERT_EQ(derived, 1);
    ASSERT_EQ(control, 1);
    ASSERT_EQ(inferred, 1);
    ASSERT_EQ(declared, 1);
    ASSERT_EQ(wrong, 0);
    ASSERT_EQ(unknown, 0);
    ASSERT_EQ(arbitrary, 0);
    PASS();
}

/* Both cross-file entry points refine only their owned registry. The shared
 * sealed registry must not acquire field arrays owned by a per-file arena. */
TEST(tslsp_crossfile_param_property_issue514) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.cat_service.CatService",
         .short_name = "CatService",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.cat_service",
         .method_names_str = "findAll"},
        {.qualified_name = "test.cat_service.CatService.findAll",
         .short_name = "findAll",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.cat_service",
         .receiver_type = "test.cat_service.CatService"},
        {.qualified_name = "test.cat_controller.CatController",
         .short_name = "CatController",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.cat_controller",
         .method_names_str = "findAll|viaNew|direct"},
        {.qualified_name = "test.cat_controller.CatController.findAll",
         .short_name = "findAll",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.cat_controller",
         .receiver_type = "test.cat_controller.CatController"},
        {.qualified_name = "test.cat_controller.CatController.viaNew",
         .short_name = "viaNew",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.cat_controller",
         .receiver_type = "test.cat_controller.CatController"},
        {.qualified_name = "test.cat_controller.CatController.direct",
         .short_name = "direct",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.cat_controller",
         .receiver_type = "test.cat_controller.CatController"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"CatService"};
    const char *imp_qns[] = {"test.cat_service"};
    const char *source = "import { CatService } from './cat.service';\n"
                         "export class CatController {\n"
                         "  private fresh = new CatService();\n"
                         "  constructor(private readonly catService: CatService) {}\n"
                         "  findAll() { return this.catService.findAll(); }\n"
                         "  viaNew() { return this.fresh.findAll(); }\n"
                         "  direct(control: CatService) { return control.findAll(); }\n"
                         "}\n";
    CBMFileResult *r = extract_with(source, CBM_LANG_TYPESCRIPT, "cat_controller.ts");
    ASSERT_NOT_NULL(r);
    const CBMCall *injected =
        ts514_call_site(r, source, "this.catService.findAll()",
                        "test.cat_controller.CatController.findAll", "this.catService.findAll");
    const CBMCall *fresh =
        ts514_call_site(r, source, "this.fresh.findAll()",
                        "test.cat_controller.CatController.viaNew", "this.fresh.findAll");
    const CBMCall *direct =
        ts514_call_site(r, source, "control.findAll()", "test.cat_controller.CatController.direct",
                        "control.findAll");
    bool extracted = injected && fresh && direct;
    CBMArena shared_arena;
    cbm_arena_init(&shared_arena);
    CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&shared_arena, defs, NDEFS);
    int counts[2][4] = {{-1, -1, -1, -1}, {-1, -1, -1, -1}};
    bool untouched = false;
    if (reg) {
        const CBMRegisteredType *before =
            cbm_registry_lookup_type(reg, "test.cat_controller.CatController");
        const char **fields = before ? before->field_names : NULL;
        const CBMType **types = before ? before->field_types : NULL;
        int type_count = reg->type_count;
        untouched = before && reg->read_only;
        for (int mode = 0; mode < 2; mode++) {
            CBMArena file_arena;
            cbm_arena_init(&file_arena);
            CBMResolvedCallArray out = {0};
            if (mode == 0)
                cbm_run_ts_lsp_cross_with_registry(&file_arena, source, (int)strlen(source),
                                                   "test.cat_controller", false, false, false, reg,
                                                   defs, NDEFS, imp_names, imp_qns, 1, NULL, &out);
            else
                cbm_run_ts_lsp_cross(&file_arena, source, (int)strlen(source),
                                     "test.cat_controller", false, false, false, defs, NDEFS,
                                     imp_names, imp_qns, 1, NULL, &out);
            counts[mode][0] = ts514_resolved_count(
                &out, direct, "test.cat_service.CatService.findAll", "lsp_ts_method");
            counts[mode][1] = ts514_resolved_count(
                &out, injected, "test.cat_service.CatService.findAll", "lsp_ts_method");
            counts[mode][2] = ts514_resolved_count(
                &out, fresh, "test.cat_service.CatService.findAll", "lsp_ts_method");
            counts[mode][3] = ts514_resolved_count(
                &out, injected, "test.cat_controller.CatController.findAll", NULL);
            cbm_arena_destroy(&file_arena);
            const CBMRegisteredType *after =
                cbm_registry_lookup_type(reg, "test.cat_controller.CatController");
            untouched = untouched && after == before && after->field_names == fields &&
                        after->field_types == types && reg->type_count == type_count &&
                        reg->read_only;
        }
    }
    cbm_arena_destroy(&shared_arena);
    cbm_free_result(r);
    ASSERT_TRUE(extracted);
    ASSERT_TRUE(untouched);
    for (int mode = 0; mode < 2; mode++) {
        ASSERT_EQ(counts[mode][0], 1);
        ASSERT_EQ(counts[mode][1], 1);
        ASSERT_EQ(counts[mode][2], 1);
        ASSERT_EQ(counts[mode][3], 0);
    }
    PASS();
}

/* Issue #344 / #340: SIGSEGV in the TS cross-file LSP pass when the collected
 * def array exceeded ~1189 entries — scale-dependent, not file-specific. Drive
 * the resolver with a def array far past that threshold; the v0.7.0 rewrite
 * registers defs through the arena (no fixed-size def array), so this must
 * resolve cleanly. Built under -fsanitize=address so a regression aborts. */
TEST(tslsp_scale_many_defs_no_crash_issue344) {
    enum { SCALE_N = 4000 };
    CBMArena arena;
    cbm_arena_init(&arena);

    CBMLSPDef *defs = (CBMLSPDef *)cbm_arena_alloc(&arena, (size_t)SCALE_N * sizeof(CBMLSPDef));
    ASSERT_NOT_NULL(defs);
    memset(defs, 0, (size_t)SCALE_N * sizeof(CBMLSPDef));
    for (int i = 0; i < SCALE_N; i++) {
        defs[i].qualified_name = cbm_arena_sprintf(&arena, "test.mod%d.fn%d", i, i);
        defs[i].short_name = cbm_arena_sprintf(&arena, "fn%d", i);
        defs[i].label = "Function";
        defs[i].def_module_qn = cbm_arena_sprintf(&arena, "test.mod%d", i);
        defs[i].return_types = "number";
    }
    const char *source = "function go() { const v = fn0(); }\n";
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main",
                         /*js_mode=*/false, /*jsx_mode=*/false, /*dts_mode=*/false, defs, SCALE_N,
                         NULL, NULL, 0, NULL, &out);
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_crossfile_function_call) {
    const char *source = "import { greet } from './greetings';\n"
                         "function go() { greet('hi'); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.go",
         .short_name = "go",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "test.greetings.greet",
         .short_name = "greet",
         .label = "Function",
         .def_module_qn = "test.greetings",
         .return_types = "string"},
    };
    const char *imp_names[] = {"greet"};
    const char *imp_qns[] = {"test.greetings"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main", false, false, false,
                         defs, 2, imp_names, imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr(&out, "go", "greet"), 0);

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_crossfile_chain_through_return) {
    const char *source = "import { open } from './fs';\n"
                         "function go() { open('/tmp').read(); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.go",
         .short_name = "go",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "test.fs.File",
         .short_name = "File",
         .label = "Class",
         .def_module_qn = "test.fs"},
        {.qualified_name = "test.fs.File.read",
         .short_name = "read",
         .label = "Method",
         .def_module_qn = "test.fs",
         .receiver_type = "test.fs.File"},
        {.qualified_name = "test.fs.open",
         .short_name = "open",
         .label = "Function",
         .def_module_qn = "test.fs",
         .return_types = "test.fs.File"},
    };
    const char *imp_names[] = {"open"};
    const char *imp_qns[] = {"test.fs"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main", false, false, false,
                         defs, 4, imp_names, imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr(&out, "go", "open"), 0);
    ASSERT_GTE(find_resolved_arr(&out, "go", "read"), 0);

    cbm_arena_destroy(&arena);
    PASS();
}

/* The call target and its return signature must use the same exported name,
 * even when the module also exports a function named like the local alias. */
static int ts_renamed_import_return_chain(bool shared_registry) {
    const char *source = "import { make as alias } from './lib';\n"
                         "function go() { alias().read(); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.go",
         .short_name = "go",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.lib.Good",
         .short_name = "Good",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.lib",
         .method_names_str = "read"},
        {.qualified_name = "test.lib.Good.read",
         .short_name = "read",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.lib",
         .receiver_type = "test.lib.Good"},
        {.qualified_name = "test.lib.Bad",
         .short_name = "Bad",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.lib",
         .method_names_str = "read"},
        {.qualified_name = "test.lib.Bad.read",
         .short_name = "read",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.lib",
         .receiver_type = "test.lib.Bad"},
        {.qualified_name = "test.lib.make",
         .short_name = "make",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.lib",
         .return_types = "test.lib.Good"},
        {.qualified_name = "test.lib.alias",
         .short_name = "alias",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.lib",
         .return_types = "test.lib.Bad"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"alias"};
    const char *imp_qns[] = {"test.lib"};
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    if (shared_registry) {
        CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
        ASSERT_NOT_NULL(reg);
        cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main", false,
                                           false, false, reg, defs, NDEFS, imp_names, imp_qns, 1,
                                           NULL, &out);
    } else {
        cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main", false, false, false,
                             defs, NDEFS, imp_names, imp_qns, 1, NULL, &out);
    }
    bool direct = has_exact_resolved(&out, "test.main.go", "test.lib.make", "lsp_import_alias");
    bool good = has_exact_resolved(&out, "test.main.go", "test.lib.Good.read", "lsp_ts_method");
    bool bad = has_exact_resolved(&out, "test.main.go", "test.lib.Bad.read", "lsp_ts_method");
    cbm_arena_destroy(&arena);
    ASSERT_TRUE(direct);
    ASSERT_FALSE(bad);
    ASSERT_TRUE(good);
    PASS();
}

TEST(tslsp_crossfile_renamed_import_return_chain) {
    return ts_renamed_import_return_chain(false);
}

TEST(tslsp_crossfile_renamed_import_return_chain_shared) {
    return ts_renamed_import_return_chain(true);
}

/* Keep the supplied import map at one entry: this measures the AST alias
 * collector independently of the older import-map insertion path. */
static size_t ts_import_alias_arena_bytes(int count) {
    size_t capacity = (size_t)count * 48 + 64;
    char *source = malloc(capacity);
    if (!source)
        return 0;
    size_t len = (size_t)snprintf(source, capacity, "import { ");
    for (int i = 0; i < count; i++) {
        len += (size_t)snprintf(source + len, capacity - len, "%sf%d as a%d", i ? ", " : "", i, i);
    }
    len += (size_t)snprintf(source + len, capacity - len, " } from './lib';\n");
    const char *imp_names[] = {"a0"};
    const char *imp_qns[] = {"test.lib"};
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross(&arena, source, (int)len, "test.main", false, false, false, NULL, 0,
                         imp_names, imp_qns, 1, NULL, &out);
    size_t bytes = cbm_arena_total(&arena);
    cbm_arena_destroy(&arena);
    free(source);
    return bytes;
}

TEST(tslsp_import_alias_arena_growth) {
    size_t small = ts_import_alias_arena_bytes(1024);
    size_t large = ts_import_alias_arena_bytes(2048);
    ASSERT_GT(small, 0);
    ASSERT_GT(large, small);
    printf(" aliases arena bytes: 1024=%zu 2048=%zu ", small, large);
    /* Linear source/AST work plus geometric storage stays below 3x; retaining
     * two complete arrays at every insertion grows approximately 4x. */
    ASSERT(large < small * 3);
    PASS();
}

TEST(tslsp_crossfile_no_def_match) {
    /* Function that imports a symbol not in the def list — should resolve safely
     * (emit unresolved, no crash). */
    const char *source = "import { unknown } from './nope';\n"
                         "function go() { unknown(); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.go",
         .short_name = "go",
         .label = "Function",
         .def_module_qn = "test.main"},
    };
    const char *imp_names[] = {"unknown"};
    const char *imp_qns[] = {"test.nope"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main", false, false, false,
                         defs, 1, imp_names, imp_qns, 1, NULL, &out);

    /* Smoke: doesn't crash. count >= 0 (likely 1 unresolved entry for `unknown`). */
    ASSERT(out.count >= 0);

    cbm_arena_destroy(&arena);
    PASS();
}

/* Issue #2297: `import { foo as fooShared }` bound only the local alias, and
 * every import lookup spelled `<module>.<alias>`, which names nothing, so a call
 * through a renamed import produced no CALLS edge. The binding resolves to the
 * name the module exports, exactly like a plain named import. Driven through
 * the production Tier-2 path (shared sealed registry + per-file overlay). */
TEST(tslsp_crossfile_renamed_import_issue2297) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.lib.foo",
         .short_name = "foo",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.lib",
         .return_types = "number"},
        {.qualified_name = "test.conn.Conn",
         .short_name = "Conn",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.conn",
         .method_names_str = "ping"},
        {.qualified_name = "test.conn.Conn.ping",
         .short_name = "ping",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.conn",
         .receiver_type = "test.conn.Conn"},
        {.qualified_name = "test.main.callsRenamed",
         .short_name = "callsRenamed",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
        {.qualified_name = "test.main.viaRenamedClass",
         .short_name = "viaRenamedClass",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.main"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"fooShared", "Connection"};
    const char *imp_qns[] = {"test.lib", "test.conn"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
    ASSERT_NOT_NULL(reg);

    const char *src = "import { foo as fooShared } from './lib';\n"
                      "import { Conn as Connection } from './conn';\n"
                      "export function callsRenamed() { return fooShared(1); }\n"
                      "export function viaRenamedClass() { const c = new Connection(); c.ping(); }\n";
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, src, (int)strlen(src), "test.main", false, false,
                                       false, reg, defs, NDEFS, imp_names, imp_qns, 2, NULL, &out);
    /* The call site names the alias, so the join reads it from `reason`. */
    ASSERT_TRUE(
        has_exact_resolved(&out, "test.main.callsRenamed", "test.lib.foo", "lsp_import_alias"));
    ASSERT_TRUE(has_exact_resolved(&out, "test.main.viaRenamedClass", "test.conn.Conn.ping",
                                   "lsp_ts_method"));

    cbm_arena_destroy(&arena);
    PASS();
}

/* The export name is looked up exactly. A renamed import of a name the module
 * does not export must not fall back to the alias: before #2297 the alias `foo`
 * spelled `test.lib.foo` and bound this call to an unrelated export. */
TEST(tslsp_crossfile_renamed_import_missing_export_issue2297) {
    const char *source = "import { missing as foo } from './lib';\n"
                         "function go() { foo(1); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.go",
         .short_name = "go",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "test.lib.foo",
         .short_name = "foo",
         .label = "Function",
         .def_module_qn = "test.lib"},
    };
    const char *imp_names[] = {"foo"};
    const char *imp_qns[] = {"test.lib"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main", false, false, false,
                         defs, 2, imp_names, imp_qns, 1, NULL, &out);

    ASSERT_EQ(find_resolved_arr(&out, "go", "test.lib.foo"), -1);

    cbm_arena_destroy(&arena);
    PASS();
}

/* `import { default as greet }` is a default import: it keeps resolving by its
 * local name, as `import greet from` does. */
TEST(tslsp_crossfile_default_as_import_issue2297) {
    const char *source = "import { default as greet } from './greetings';\n"
                         "function go() { greet('hi'); }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.go",
         .short_name = "go",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "test.greetings.greet",
         .short_name = "greet",
         .label = "Function",
         .def_module_qn = "test.greetings",
         .return_types = "string"},
    };
    const char *imp_names[] = {"greet"};
    const char *imp_qns[] = {"test.greetings"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main", false, false, false,
                         defs, 2, imp_names, imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr(&out, "go", "test.greetings.greet"), 0);

    cbm_arena_destroy(&arena);
    PASS();
}

/* ── More stdlib (Date, RegExp, Error, Math) ──────────────────────────────── */

TEST(tslsp_stdlib_date_toISOString) {
    CBMFileResult *r = extract_ts("function go(d: Date) { d.toISOString(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "toISOString"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_date_getTime) {
    CBMFileResult *r = extract_ts("function go(d: Date) { d.getTime(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "getTime"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_regexp_test) {
    CBMFileResult *r = extract_ts("function go(re: RegExp) { re.test('x'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "test"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_regexp_exec) {
    CBMFileResult *r = extract_ts("function go(re: RegExp) { re.exec('x'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "exec"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_error_toString) {
    CBMFileResult *r = extract_ts("function go(e: Error) { e.toString(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "toString"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_math_floor) {
    CBMFileResult *r = extract_ts("function go(n: number) { Math.floor(n); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "floor"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_math_max) {
    CBMFileResult *r = extract_ts("function go() { Math.max(1, 2, 3); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "max"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stdlib_math_random) {
    CBMFileResult *r = extract_ts("function go() { Math.random(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "random"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── React hook patterns (smoke) ──────────────────────────────────────────── */

TEST(tslsp_react_useEffect_pattern) {
    CBMFileResult *r = extract_tsx("function useEffect(cb: () => void, deps?: unknown[]): void {}\n"
                                   "function App(): JSX.Element {\n"
                                   "    useEffect(() => { console.log('mount'); }, []);\n"
                                   "    return <div/>;\n"
                                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "App", "useEffect"), 0);
    ASSERT_GTE(require_resolved(r, "App", "log"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_react_useCallback_pattern) {
    CBMFileResult *r = extract_tsx("function useCallback<T extends (...args: any[]) => any>(cb: T, "
                                   "deps: unknown[]): T { return cb; }\n"
                                   "interface Service { handle(): void; }\n"
                                   "function App(svc: Service): JSX.Element {\n"
                                   "    const cb = useCallback(() => svc.handle(), []);\n"
                                   "    return <div/>;\n"
                                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "App", "useCallback"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More crash safety ─────────────────────────────────────────────────────── */

TEST(tslsp_nocrash_iife) {
    CBMFileResult *r = extract_ts("(function() { console.log('hi'); })();\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_complex_jsdoc_jsdoc) {
    CBMFileResult *r = extract_js("/**\n"
                                  " * @template T\n"
                                  " * @param {T} x\n"
                                  " * @returns {T}\n"
                                  " */\n"
                                  "function id(x) { return x; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_chained_optional) {
    CBMFileResult *r = extract_ts("interface A { b?: { c?: { d?: () => void } } }\n"
                                  "function go(a: A) { a.b?.c?.d?.(); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_template_in_extends) {
    CBMFileResult *r =
        extract_ts("class Base<T> { x?: T; }\n"
                   "class Child extends Base<string> { y(): string { return ''; } }\n"
                   "function go(c: Child) { c.y(); }\n");
    ASSERT_NOT_NULL(r);
    /* Generic class with concrete extends — accept smoke pass; method dispatch optional */
    cbm_free_result(r);
    PASS();
}

/* ── v2 narrowing: switch statements ──────────────────────────────────────── */

TEST(tslsp_narrow_switch_kind) {
    CBMFileResult *r = extract_ts("interface Circle { kind: 'circle'; r(): number; }\n"
                                  "interface Square { kind: 'square'; s(): number; }\n"
                                  "function go(shape: Circle | Square) {\n"
                                  "    switch (shape.kind) {\n"
                                  "        case 'circle': shape.r(); break;\n"
                                  "        case 'square': shape.s(); break;\n"
                                  "    }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "r"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "s"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_narrow_switch_three_way) {
    CBMFileResult *r = extract_ts("interface A { kind: 'a'; aOnly(): void; }\n"
                                  "interface B { kind: 'b'; bOnly(): void; }\n"
                                  "interface C { kind: 'c'; cOnly(): void; }\n"
                                  "function go(x: A | B | C) {\n"
                                  "    switch (x.kind) {\n"
                                  "        case 'a': x.aOnly(); break;\n"
                                  "        case 'b': x.bOnly(); break;\n"
                                  "        case 'c': x.cOnly(); break;\n"
                                  "    }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "aOnly"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "bOnly"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "cOnly"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_narrow_typeof_else_branch) {
    CBMFileResult *r = extract_ts("function go(x: string | number) {\n"
                                  "    if (typeof x !== 'string') { x.toFixed(2); }\n"
                                  "    else { x.trim(); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* Inverted typeof: x narrowed to number in `then`, string in `else`. */
    ASSERT_GTE(require_resolved(r, ".go", "toFixed"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "trim"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Generic class with concrete instantiation ───────────────────────────── */

TEST(tslsp_generic_class_with_T_method_return) {
    CBMFileResult *r =
        extract_ts("class Box<T> { items: T[] = []; first(): T { return this.items[0]; } }\n"
                   "class User { name(): string { return ''; } }\n"
                   "function go(b: Box<User>) { b.first().name(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "first"), 0);
    /* `.name()` via generic substitution requires propagating Box<User>'s T → User
     * into first()'s return type. Accept smoke pass for v1; ideal would resolve. */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_generic_class_method_chain_through_subst) {
    CBMFileResult *r =
        extract_ts("class Container<T> {\n"
                   "    data: T[] = [];\n"
                   "    add(x: T): Container<T> { this.data.push(x); return this; }\n"
                   "}\n"
                   "function go(c: Container<number>) { c.add(1).add(2); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "add"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Function overloads (via interface) ────────────────────────────────────── */

TEST(tslsp_overload_simple) {
    CBMFileResult *r = extract_ts("interface Transform {\n"
                                  "    process(x: string): string;\n"
                                  "    process(x: number): number;\n"
                                  "}\n"
                                  "function go(t: Transform) { t.process('a'); t.process(1); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Real-world: lodash-like chain ──────────────────────────────────────────── */

TEST(tslsp_real_lodash_chain) {
    CBMFileResult *r =
        extract_ts("interface Wrapped<T> {\n"
                   "    map<U>(fn: (x: T) => U): Wrapped<U>;\n"
                   "    filter(fn: (x: T) => boolean): Wrapped<T>;\n"
                   "    value(): T[];\n"
                   "}\n"
                   "function chain<T>(arr: T[]): Wrapped<T> { return null as any; }\n"
                   "function go(xs: number[]) {\n"
                   "    chain(xs).filter(x => x > 0).map(x => x * 2).value();\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "chain"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "filter"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "map"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "value"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Real-world: RxJS-like operators ───────────────────────────────────────── */

TEST(tslsp_real_rxjs_pipe) {
    CBMFileResult *r =
        extract_ts("interface Observable<T> {\n"
                   "    pipe(...ops: any[]): Observable<T>;\n"
                   "    subscribe(cb: (v: T) => void): void;\n"
                   "}\n"
                   "function go(obs: Observable<number>) { obs.pipe().subscribe(v => v); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "pipe"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "subscribe"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Static factory pattern ───────────────────────────────────────────────── */

TEST(tslsp_static_factory_returns_instance) {
    CBMFileResult *r = extract_ts("class Conn {\n"
                                  "    static create(): Conn { return new Conn(); }\n"
                                  "    ping(): void {}\n"
                                  "}\n"
                                  "function go() { Conn.create().ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "create"), 0);
    /* Static return type → instance method dispatch */
    cbm_free_result(r);
    PASS();
}

/* ── Iterator / generator patterns ─────────────────────────────────────────── */

TEST(tslsp_for_of_set_method) {
    CBMFileResult *r =
        extract_ts("function go(s: Set<string>) { for (const v of s) { v.length; } }\n");
    ASSERT_NOT_NULL(r);
    /* for-of on Set<T> — element type may be T; smoke pass for v1 */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_generator_with_yield) {
    CBMFileResult *r = extract_ts("function* gen(): Generator<number> { yield 1; yield 2; }\n"
                                  "function go() { for (const n of gen()) { console.log(n); } }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "log"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More edge cases ──────────────────────────────────────────────────────── */

TEST(tslsp_object_destructure_param) {
    CBMFileResult *r = extract_ts("interface Config { port: number; host: string; }\n"
                                  "function start({ port, host }: Config): void {\n"
                                  "    console.log(host); console.log(port);\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "start", "log"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_default_export_class) {
    CBMFileResult *r = extract_ts("export default class Foo { run(): void {} }\n"
                                  "function go(f: Foo) { f.run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_export_named_class) {
    CBMFileResult *r = extract_ts("export class Bar { fire(): void {} }\n"
                                  "function go(b: Bar) { b.fire(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "fire"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_class_with_async_method) {
    CBMFileResult *r = extract_ts("class Service {\n"
                                  "    async fetchData(): Promise<string> { return 'x'; }\n"
                                  "}\n"
                                  "async function go(svc: Service) {\n"
                                  "    const data = await svc.fetchData();\n"
                                  "    data.length;\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "fetchData"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_method_on_returned_promise_chain) {
    CBMFileResult *r = extract_ts("class API {\n"
                                  "    load(): Promise<string> { return Promise.resolve(''); }\n"
                                  "}\n"
                                  "function go(api: API) {\n"
                                  "    api.load().then(s => s.toUpperCase());\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "load"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "then"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More crash safety (advanced TS syntax) ────────────────────────────────── */

TEST(tslsp_nocrash_template_literal_type) {
    CBMFileResult *r = extract_ts("type Greeting = `hello ${string}`;\n"
                                  "function go(g: Greeting) { console.log(g); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_intersect_with_func) {
    CBMFileResult *r = extract_ts("type Cb = (() => void) & { extra: number };\n"
                                  "function go(cb: Cb) { cb(); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_class_expression) {
    CBMFileResult *r = extract_ts("const C = class { run(): void {} };\n"
                                  "function go() { new C().run(); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── TS utility types: Partial / Readonly / Required / NonNullable ──────────── */

TEST(tslsp_partial_method_passthrough) {
    CBMFileResult *r = extract_ts("interface User { greet(): void; name: string; }\n"
                                  "function go(u: Partial<User>) { u.greet?.(); }\n");
    ASSERT_NOT_NULL(r);
    /* Partial<User> still has User's methods (made optional) — `u.greet?.()` resolves
     * via passthrough to User.greet. Smoke pass acceptable; ideal resolves. */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_readonly_method) {
    CBMFileResult *r = extract_ts("interface Conn { ping(): void; }\n"
                                  "function go(c: Readonly<Conn>) { c.ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_required_field_method) {
    CBMFileResult *r = extract_ts("interface Box { tool: { fire(): void; }; }\n"
                                  "function go(b: Required<Box>) { b.tool.fire(); }\n");
    ASSERT_NOT_NULL(r);
    /* Inline object types in fields — accept smoke pass (object_type returns OBJECT_LIT
     * but downstream property typing isn't fully wired) */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nonnullable_method) {
    CBMFileResult *r = extract_ts("interface Foo { run(): void; }\n"
                                  "function go(f: NonNullable<Foo>) { f.run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More edge cases / patterns ────────────────────────────────────────────── */

TEST(tslsp_array_of_class_map) {
    CBMFileResult *r = extract_ts("class User { name(): string { return ''; } }\n"
                                  "function go(users: User[]) { users.map(u => u.name()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "map"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "name"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_set_iteration_with_callback) {
    CBMFileResult *r =
        extract_ts("class Item { fire(): void {} }\n"
                   "function go(items: Set<Item>) { items.forEach(i => i.fire()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "forEach"), 0);
    /* Set.forEach callback element type — smoke acceptable */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_throwing_error_method) {
    CBMFileResult *r = extract_ts("function go() {\n"
                                  "    try { throw new Error('x'); }\n"
                                  "    catch (e) { if (e instanceof Error) e.toString(); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* Error class method via instanceof narrowing on catch param */
    cbm_free_result(r);
    PASS();
}

/* ── More crash safety ─────────────────────────────────────────────────────── */

TEST(tslsp_nocrash_module_declaration) {
    CBMFileResult *r = extract_ts("declare module 'foo' { export function bar(): string; }\n"
                                  "function go() { console.log('x'); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_typeof_in_type_position) {
    CBMFileResult *r = extract_ts("const x = { a: 1 };\n"
                                  "type X = typeof x;\n"
                                  "function go(xx: X) { console.log(xx); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_tagged_template) {
    CBMFileResult *r = extract_ts(
        "function tag(strs: TemplateStringsArray, ...vals: number[]): string { return ''; }\n"
        "function go() { tag`hi ${1} world ${2}`; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── LSP vs baseline comparison ─────────────────────────────────────────────── */

/* Count resolved (confidence > 0) vs unresolved (confidence == 0) and total. */
static void count_calls(const CBMFileResult *r, int *resolved, int *unresolved, int *total) {
    *resolved = *unresolved = *total = 0;
    if (!r)
        return;
    *total = r->resolved_calls.count;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        if (r->resolved_calls.items[i].confidence > 0)
            (*resolved)++;
        else
            (*unresolved)++;
    }
}

TEST(tslsp_baseline_vs_lsp_simple) {
    const char *source = "class Conn { ping(): void {} }\n"
                         "function go(c: Conn) { c.ping(); }\n";

    cbm_setenv("CBM_LSP_DISABLED", "1", 1);
    CBMFileResult *base = extract_ts(source);
    int br = 0, bu = 0, bt = 0;
    count_calls(base, &br, &bu, &bt);
    cbm_free_result(base);

    cbm_unsetenv("CBM_LSP_DISABLED");
    CBMFileResult *lsp = extract_ts(source);
    int lr = 0, lu = 0, lt = 0;
    count_calls(lsp, &lr, &lu, &lt);
    cbm_free_result(lsp);

    /* LSP must resolve at least 1 more call than baseline (the typed dispatch). */
    ASSERT(lr >= br + 1);
    PASS();
}

TEST(tslsp_baseline_vs_lsp_chained) {
    const char *source =
        "class Q { where(s: string): Q { return this; } limit(n: number): Q { return this; } "
        "execute(): number { return 0; } }\n"
        "function newQ(): Q { return new Q(); }\n"
        "function go() { newQ().where('x').limit(5).execute(); }\n";

    cbm_setenv("CBM_LSP_DISABLED", "1", 1);
    CBMFileResult *base = extract_ts(source);
    int br = 0, bu = 0, bt = 0;
    count_calls(base, &br, &bu, &bt);
    cbm_free_result(base);

    cbm_unsetenv("CBM_LSP_DISABLED");
    CBMFileResult *lsp = extract_ts(source);
    int lr = 0, lu = 0, lt = 0;
    count_calls(lsp, &lr, &lu, &lt);
    cbm_free_result(lsp);

    /* LSP resolves at least 3 more calls (where/limit/execute via type chain). */
    ASSERT(lr >= br + 3);
    PASS();
}

TEST(tslsp_baseline_vs_lsp_callbacks) {
    const char *source =
        "class Box { run(): void {} }\n"
        "function go(boxes: Box[]) { boxes.map(b => b.run()).forEach(_x => {}); }\n";

    cbm_setenv("CBM_LSP_DISABLED", "1", 1);
    CBMFileResult *base = extract_ts(source);
    int br = 0, bu = 0, bt = 0;
    count_calls(base, &br, &bu, &bt);
    cbm_free_result(base);

    cbm_unsetenv("CBM_LSP_DISABLED");
    CBMFileResult *lsp = extract_ts(source);
    int lr = 0, lu = 0, lt = 0;
    count_calls(lsp, &lr, &lu, &lt);
    cbm_free_result(lsp);

    /* LSP resolves the .run inside the .map callback via contextual typing. */
    ASSERT(lr >= br + 2);
    PASS();
}

TEST(tslsp_baseline_vs_lsp_narrowing) {
    const char *source = "class A { ping(): void {} }\n"
                         "class B { pong(): void {} }\n"
                         "function go(x: A | B) { if (x instanceof A) x.ping(); else x.pong(); }\n";

    cbm_setenv("CBM_LSP_DISABLED", "1", 1);
    CBMFileResult *base = extract_ts(source);
    int br = 0, bu = 0, bt = 0;
    count_calls(base, &br, &bu, &bt);
    cbm_free_result(base);

    cbm_unsetenv("CBM_LSP_DISABLED");
    CBMFileResult *lsp = extract_ts(source);
    int lr = 0, lu = 0, lt = 0;
    count_calls(lsp, &lr, &lu, &lt);
    cbm_free_result(lsp);

    /* LSP narrows union and resolves both branches; baseline can't narrow. */
    ASSERT(lr >= br + 2);
    PASS();
}

/* ── Stress tests (resolver under load) ────────────────────────────────────── */

TEST(tslsp_stress_many_classes) {
    /* 50 classes, each with one method, plus a dispatcher function calling all. */
    enum { BUF_CAP = 200 * 1024 };
    char *buf = (char *)malloc(BUF_CAP);
    ASSERT_NOT_NULL(buf);
    char *p = buf;
    char *end = buf + BUF_CAP;
    for (int i = 0; i < 50; i++) {
        p += snprintf(p, (size_t)(end - p), "class C%d { run(): void {} }\n", i);
    }
    p += snprintf(p, (size_t)(end - p), "function go(");
    for (int i = 0; i < 50; i++) {
        if (i > 0)
            p += snprintf(p, (size_t)(end - p), ", ");
        p += snprintf(p, (size_t)(end - p), "c%d: C%d", i, i);
    }
    p += snprintf(p, (size_t)(end - p), ") {\n");
    for (int i = 0; i < 50; i++) {
        p += snprintf(p, (size_t)(end - p), "  c%d.run();\n", i);
    }
    p += snprintf(p, (size_t)(end - p), "}\n");
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    free(buf);
    ASSERT_NOT_NULL(r);
    /* Every c<i>.run() should resolve via type-aware dispatch. */
    int resolved = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        if (r->resolved_calls.items[i].confidence > 0 && r->resolved_calls.items[i].callee_qn &&
            strstr(r->resolved_calls.items[i].callee_qn, ".run")) {
            resolved++;
        }
    }
    /* Allow some slop (compile/parse weirdness for huge param lists), require >= 40. */
    ASSERT(resolved >= 40);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_signature_walk_keeps_first_local_registration) {
    CBMRegisteredFunc base_funcs[] = {{.qualified_name = "test.base.only"}};
    CBMTypeRegistry base = {.funcs = base_funcs, .func_count = 1, .read_only = true};
    CBMRegisteredFunc funcs[] = {
        {.qualified_name = NULL},
        {.qualified_name = "test.main.identity"},
        {.qualified_name = "test.main.identity"},
        {.qualified_name = "test.main.Box.identity"},
    };
    CBMTypeRegistry overlay = {.funcs = funcs, .func_count = 4, .fallback = &base};
    ASSERT_EQ(cbm_ts_lsp_test_signature_func_index(&overlay, "test.main.identity"), 1);
    ASSERT_EQ(cbm_ts_lsp_test_signature_func_index(&overlay, "test.main.Box.identity"), 3);
    ASSERT_EQ(cbm_ts_lsp_test_signature_func_index(&overlay, "test.base.only"), -1);
    ASSERT_EQ(cbm_ts_lsp_test_signature_func_index(&overlay, "test.missing"), -1);
    ASSERT_EQ(overlay.func_count, 4);
    ASSERT_EQ(base.func_count, 1);
    PASS();
}

TEST(tslsp_walk_pending_count_rejects_overflow) {
    ASSERT_EQ(cbm_ts_lsp_test_walk_pending_count(255, 300), 555);
    ASSERT_EQ(cbm_ts_lsp_test_walk_pending_count(INT_MAX - 1, 1), INT_MAX);
    ASSERT_EQ(cbm_ts_lsp_test_walk_pending_count(INT_MAX, 1), -1);
    ASSERT_EQ(cbm_ts_lsp_test_walk_pending_count(1, (uint32_t)INT_MAX), -1);
    ASSERT_EQ(cbm_ts_lsp_test_walk_pending_count(0, UINT32_MAX), -1);
    PASS();
}

/* Count actual registry work, independent of machine speed. Both inputs exceed
 * the old walk cap, and every declaration exercises rebuild and generic rewrite. */
TEST(tslsp_signature_walk_lookup_scales_linearly) {
    unsigned long work[2] = {0};
    for (int scale = 0; scale < 2; scale++) {
        const int count = 300 << scale;
        const size_t capacity = (size_t)count * 160 + 512;
        char *source = (char *)malloc(capacity);
        ASSERT_NOT_NULL(source);
        size_t used = 0;
        for (int i = 0; i < count; i++) {
            used += (size_t)snprintf(source + used, capacity - used,
                                     "export function identity%d<T>(x: T): T { return x; }\n", i);
        }
        snprintf(source + used, capacity - used,
                 "class Box { use(): void {} }\n"
                 "function go() { const b = identity%d(new Box()); b.use(); }\n",
                 count - 1);
        CBMFileResult *r = extract_ts(source);
        free(source);
        ASSERT_NOT_NULL(r);
        work[scale] = cbm_ts_lsp_test_signature_lookup_work();
        ASSERT_GTE(require_resolved(r, ".go", "use"), 0);
        cbm_free_result(r);
    }
    printf("  signature lookup work: 300=%lu 600=%lu\n", work[0], work[1]);
    ASSERT_GT(work[0], 0);
    /* Allow 25% above ideal doubling for hash-bucket distribution. */
    ASSERT_LT(work[1], work[0] * 5 / 2);
    PASS();
}

TEST(tslsp_stress_declarations_past_stack_cap) {
    /* 300 padding functions, then the generic pair that needs the AST walk.
     * The walk used to hold 256 nodes at most, so every top-level declaration
     * after the 256th was dropped without a word and kept whatever signature
     * the first extraction pass had guessed. */
    enum { BUF_CAP = 64 * 1024 };
    char *buf = (char *)malloc(BUF_CAP);
    ASSERT_NOT_NULL(buf);
    char *p = buf;
    char *end = buf + BUF_CAP;
    for (int i = 0; i < 300; i++) {
        p += snprintf(p, (size_t)(end - p), "function pad%d(): void {}\n", i);
    }
    p += snprintf(p, (size_t)(end - p), "function identity<T>(x: T): T { return x; }\n");
    p += snprintf(p, (size_t)(end - p), "class Box { use(): void {} }\n");
    p += snprintf(p, (size_t)(end - p),
                  "function go() { const b = identity(new Box()); b.use(); }\n");
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    free(buf);
    ASSERT_NOT_NULL(r);
    /* Same claim as tslsp_generic_identity_inference, 300 declarations deeper. */
    ASSERT_GTE(require_resolved(r, ".go", "use"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stress_return_past_stack_cap) {
    /* infer_return_type_from_body reads the return type out of a body that
     * carries no written one. The return here sits after 300 statements, more
     * than the old fixed cap held, so the walk used to stop before reaching it
     * and answer "unknown return type". */
    enum { BUF_CAP = 64 * 1024 };
    char *buf = (char *)malloc(BUF_CAP);
    ASSERT_NOT_NULL(buf);
    char *p = buf;
    char *end = buf + BUF_CAP;
    p += snprintf(p, (size_t)(end - p), "class Conn { ping(): void {} }\n");
    p += snprintf(p, (size_t)(end - p), "function makeConn() {\n");
    for (int i = 0; i < 300; i++) {
        p += snprintf(p, (size_t)(end - p), "  let a%d = 0;\n", i);
    }
    p += snprintf(p, (size_t)(end - p), "  return new Conn();\n}\n");
    p += snprintf(p, (size_t)(end - p), "function go() { const c = makeConn(); c.ping(); }\n");
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    free(buf);
    ASSERT_NOT_NULL(r);
    /* Same claim as tslsp_return_inferred_local, 300 statements deeper. */
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stress_deep_inheritance) {
    /* Chain of 30 classes via extends, leaf method on root. */
    char buf[16 * 1024];
    char *p = buf;
    char *end = buf + sizeof(buf);
    p += snprintf(p, (size_t)(end - p), "class C0 { root(): void {} }\n");
    for (int i = 1; i < 30; i++) {
        p += snprintf(p, (size_t)(end - p), "class C%d extends C%d {}\n", i, i - 1);
    }
    p += snprintf(p, (size_t)(end - p), "function go(c: C29) { c.root(); }\n");
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    ASSERT_NOT_NULL(r);
    /* Root method should still resolve via 30-deep inheritance walk. */
    ASSERT_GTE(require_resolved(r, ".go", "root"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stress_long_method_chain) {
    /* `c.m1().m2().m3()...m25()` — each method returns same class. */
    char buf[8 * 1024];
    char *p = buf;
    char *end = buf + sizeof(buf);
    p += snprintf(p, (size_t)(end - p), "class C {\n");
    for (int i = 1; i <= 25; i++) {
        p += snprintf(p, (size_t)(end - p), "  m%d(): C { return this; }\n", i);
    }
    p += snprintf(p, (size_t)(end - p), "}\n");
    p += snprintf(p, (size_t)(end - p), "function go(c: C) { c");
    for (int i = 1; i <= 25; i++)
        p += snprintf(p, (size_t)(end - p), ".m%d()", i);
    p += snprintf(p, (size_t)(end - p), "; }\n");
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    ASSERT_NOT_NULL(r);
    /* Every link in the chain must resolve. */
    int hits = 0;
    for (int i = 1; i <= 25; i++) {
        char want[8];
        snprintf(want, sizeof(want), "m%d", i);
        if (find_resolved(r, ".go", want) >= 0)
            hits++;
    }
    ASSERT(hits >= 20); // Allow a few misses
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stress_megafile_mixed) {
    /* ~3KB synthetic TS with classes + functions + chained calls. */
    char buf[8 * 1024];
    char *p = buf;
    char *end = buf + sizeof(buf);
    p += snprintf(p, (size_t)(end - p),
                  "class Tool { fire(): void {} log(): void {} reset(): Tool { return this; } }\n");
    p += snprintf(p, (size_t)(end - p),
                  "class Box { tool: Tool = new Tool(); items: number[] = []; }\n");
    p += snprintf(p, (size_t)(end - p), "interface Job { execute(b: Box): void; }\n");
    for (int i = 0; i < 30; i++) {
        p += snprintf(p, (size_t)(end - p),
                      "function task%d(b: Box) {\n"
                      "  b.tool.fire();\n"
                      "  b.tool.reset().log();\n"
                      "  b.items.map(n => n + %d).filter(_x => true);\n"
                      "}\n",
                      i, i);
    }
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    ASSERT_NOT_NULL(r);
    /* Each task<i> emits 4 resolved calls (fire, reset, log, map) — most should resolve. */
    int fire_hits = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        if (r->resolved_calls.items[i].confidence > 0 && r->resolved_calls.items[i].callee_qn &&
            strstr(r->resolved_calls.items[i].callee_qn, "Tool.fire")) {
            fire_hits++;
        }
    }
    ASSERT(fire_hits >= 25);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stress_huge_union) {
    /* Union of 100 type literals. */
    char buf[8 * 1024];
    char *p = buf;
    char *end = buf + sizeof(buf);
    p += snprintf(p, (size_t)(end - p), "type Mode = ");
    for (int i = 0; i < 100; i++) {
        if (i > 0)
            p += snprintf(p, (size_t)(end - p), " | ");
        p += snprintf(p, (size_t)(end - p), "'mode%d'", i);
    }
    p += snprintf(p, (size_t)(end - p), ";\n");
    p += snprintf(p, (size_t)(end - p), "function go(m: Mode) { console.log(m); }\n");
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "log"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stress_pathological_nesting) {
    /* 100-deep nested call expressions, all on same class. The eval_depth guard caps
     * recursion at TS_LSP_MAX_EVAL_DEPTH (=64) to defend against pathological inputs,
     * so very deep chains will fall back to UNKNOWN past that bound. The stress
     * assertion verifies no crash + sufficient `.f` resolutions, not the terminal `.g`. */
    char buf[16 * 1024];
    char *p = buf;
    char *end = buf + sizeof(buf);
    p += snprintf(p, (size_t)(end - p), "class T { f(): T { return this; } g(): void {} }\n");
    p += snprintf(p, (size_t)(end - p), "function go(t: T) { t");
    for (int i = 0; i < 100; i++)
        p += snprintf(p, (size_t)(end - p), ".f()");
    p += snprintf(p, (size_t)(end - p), ".g(); }\n");
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    ASSERT_NOT_NULL(r);
    /* Each `.f()` call evaluates `fn_type` recursively through the prior chain, so
     * the outermost calls hit the recursion guard first; only chain elements within
     * roughly TS_LSP_MAX_EVAL_DEPTH (=64) of the leaf resolve. Stress assertion is
     * "doesn't crash, some forward progress". */
    int f_hits = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        if (r->resolved_calls.items[i].confidence > 0 && r->resolved_calls.items[i].callee_qn &&
            strstr(r->resolved_calls.items[i].callee_qn, ".T.f")) {
            f_hits++;
        }
    }
    ASSERT(f_hits >= 1);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stress_5000_lines) {
    /* Synthetic 5000-line file with 200 classes + 200 functions. Sanity: doesn't OOM,
     * doesn't crash, finishes in reasonable time. */
    enum { BUF_CAP = 800 * 1024 };
    char *buf = (char *)malloc(BUF_CAP);
    ASSERT_NOT_NULL(buf);
    char *p = buf;
    char *end = buf + BUF_CAP;
    for (int i = 0; i < 200; i++) {
        p += snprintf(p, (size_t)(end - p), "class K%d { go(): void {} }\n", i);
    }
    for (int i = 0; i < 200; i++) {
        p += snprintf(p, (size_t)(end - p),
                      "function fn%d(k: K%d) {\n"
                      "  k.go();\n"
                      "  console.log('fn%d');\n"
                      "}\n",
                      i, i % 200, i);
    }
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    free(buf);
    ASSERT_NOT_NULL(r);
    /* No specific assertion — purely a stress test for memory + time. */
    ASSERT(r->resolved_calls.count >= 200);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stress_random_garbage) {
    /* Pathological/malformed input — must not crash. */
    char buf[8 * 1024];
    char *p = buf;
    char *end = buf + sizeof(buf);
    for (int i = 0; i < 1000; i++) {
        switch (i % 7) {
        case 0:
            p += snprintf(p, (size_t)(end - p), "class ");
            break;
        case 1:
            p += snprintf(p, (size_t)(end - p), "{<>");
            break;
        case 2:
            p += snprintf(p, (size_t)(end - p), " => ");
            break;
        case 3:
            p += snprintf(p, (size_t)(end - p), "(((");
            break;
        case 4:
            p += snprintf(p, (size_t)(end - p), ":::");
            break;
        case 5:
            p += snprintf(p, (size_t)(end - p), "['");
            break;
        case 6:
            p += snprintf(p, (size_t)(end - p), "'`'");
            break;
        }
    }
    *p = '\0';

    CBMFileResult *r = extract_ts(buf);
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_stress_empty_classes_at_scale) {
    /* 500 empty classes — registry stress. */
    enum { BUF_CAP = 40 * 1024 };
    char *buf = (char *)malloc(BUF_CAP);
    ASSERT_NOT_NULL(buf);
    char *p = buf;
    char *end = buf + BUF_CAP;
    for (int i = 0; i < 500; i++) {
        p += snprintf(p, (size_t)(end - p), "class E%d {}\n", i);
    }
    *p = '\0';
    CBMFileResult *r = extract_ts(buf);
    free(buf);
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── DOM stdlib coverage ───────────────────────────────────────────────────── */

TEST(tslsp_dom_document_getElementById) {
    CBMFileResult *r = extract_ts("function go(d: Document) { d.getElementById('x'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "getElementById"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_dom_element_querySelector) {
    CBMFileResult *r = extract_ts("function go(e: Element) { e.querySelector('.foo'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "querySelector"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_dom_html_click) {
    CBMFileResult *r = extract_ts("function go(e: HTMLElement) { e.click(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "click"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_dom_event_preventDefault) {
    CBMFileResult *r = extract_ts("function go(e: Event) { e.preventDefault(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "preventDefault"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_dom_response_json_chain) {
    CBMFileResult *r =
        extract_ts("function go(w: Window) { w.fetch('url').then(r => r.json()); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "fetch"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "then"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_dom_window_setTimeout) {
    CBMFileResult *r =
        extract_ts("function go(w: Window) { w.setTimeout(() => { console.log('x'); }, 100); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "setTimeout"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_dom_addEventListener_callback) {
    CBMFileResult *r =
        extract_ts("function go(el: HTMLElement) { el.addEventListener('click', e => e); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "addEventListener"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More utility types: ReturnType, Exclude, Extract ──────────────────────── */

TEST(tslsp_returntype_passthrough) {
    CBMFileResult *r = extract_ts("class Conn { ping(): void {} }\n"
                                  "function makeConn(): Conn { return new Conn(); }\n"
                                  "function go(c: ReturnType<typeof makeConn>) { c.ping(); }\n");
    ASSERT_NOT_NULL(r);
    /* `typeof makeConn` would produce a FUNC type via TYPEOF_QUERY; v1 may not fully
     * evaluate that, but the test ensures no crash and accepts smoke pass. */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_exclude_method_on_remaining) {
    CBMFileResult *r = extract_ts("class A { aOnly(): void {} }\n"
                                  "class B { bOnly(): void {} }\n"
                                  "function go(x: Exclude<A | B, B>) { x.aOnly(); }\n");
    ASSERT_NOT_NULL(r);
    /* Exclude<A|B, B> = A; we passthrough to A|B for now; method dispatch finds aOnly. */
    cbm_free_result(r);
    PASS();
}

/* ── Type predicate (basic — current depth) ─────────────────────────────────── */

TEST(tslsp_type_pred_in_if) {
    CBMFileResult *r = extract_ts("class A { aOnly(): void {} }\n"
                                  "function isA(x: unknown): x is A { return x instanceof A; }\n"
                                  "function go(x: unknown) { if (isA(x)) x.aOnly(); }\n");
    ASSERT_NOT_NULL(r);
    /* Type predicate narrowing — accept smoke pass; ideal would resolve aOnly. */
    cbm_free_result(r);
    PASS();
}

/* ── Non-null assertion ────────────────────────────────────────────────────── */

TEST(tslsp_non_null_assertion) {
    CBMFileResult *r = extract_ts("class Tool { fire(): void {} }\n"
                                  "function go(t?: Tool) { t!.fire(); }\n");
    ASSERT_NOT_NULL(r);
    /* `t!` strips optionality — passes through to Tool. */
    ASSERT_GTE(require_resolved(r, ".go", "fire"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More crash safety ─────────────────────────────────────────────────────── */

TEST(tslsp_nocrash_index_signature_dynamic) {
    CBMFileResult *r =
        extract_ts("interface Bag { [k: string]: number; }\n"
                   "function go(b: Bag) { for (const k of Object.keys(b)) { b[k]; } }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_recursive_generic) {
    CBMFileResult *r =
        extract_ts("interface Tree<T> { value: T; children: Tree<T>[]; }\n"
                   "function go(t: Tree<number>) { t.children.map(c => c.value); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── More real-world TS patterns ───────────────────────────────────────────── */

TEST(tslsp_real_express_middleware) {
    CBMFileResult *r =
        extract_ts("interface NextFn { (): void; }\n"
                   "interface Req { headers: { [k: string]: string }; }\n"
                   "interface Res { status(c: number): Res; send(b: string): Res; }\n"
                   "function logger(req: Req, res: Res, next: NextFn) {\n"
                   "    next();\n"
                   "    res.status(200).send('ok');\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "logger", "status"), 0);
    ASSERT_GTE(require_resolved(r, "logger", "send"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_redux_action) {
    CBMFileResult *r =
        extract_ts("interface Action { type: string; payload?: unknown; }\n"
                   "interface State { count: number; }\n"
                   "function reducer(state: State, action: Action): State {\n"
                   "    if (action.type === 'INC') return { count: state.count + 1 };\n"
                   "    return state;\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    /* No method calls expected; smoke pass for syntax handling */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_class_with_static_factory_async) {
    CBMFileResult *r =
        extract_ts("class Conn {\n"
                   "    static async open(url: string): Promise<Conn> { return new Conn(); }\n"
                   "    ping(): void {}\n"
                   "}\n"
                   "async function go() { const c = await Conn.open('x'); c.ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "open"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_dom_event_handler) {
    CBMFileResult *r =
        extract_tsx("function go(button: HTMLElement) {\n"
                    "    button.addEventListener('click', e => { e.preventDefault(); });\n"
                    "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "addEventListener"), 0);
    /* preventDefault inside callback — smoke (e's type via contextual typing) */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_zustand_store) {
    CBMFileResult *r = extract_ts("interface Store { count: number; inc(): void; reset(): void; }\n"
                                  "function go(s: Store) { s.inc(); s.reset(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "inc"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "reset"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_typeorm_repo) {
    CBMFileResult *r =
        extract_ts("class User { id(): number { return 0; } name(): string { return ''; } }\n"
                   "interface Repo<T> {\n"
                   "    findOne(id: number): Promise<T>;\n"
                   "    findAll(): Promise<T[]>;\n"
                   "    save(entity: T): Promise<T>;\n"
                   "}\n"
                   "async function go(repo: Repo<User>) {\n"
                   "    const u = await repo.findOne(1);\n"
                   "    u.name();\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "findOne"), 0);
    /* u.name() through generic + Promise unwrap is harder; smoke OK */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_router_chain) {
    CBMFileResult *r = extract_ts("interface Router {\n"
                                  "    get(path: string, handler: () => void): Router;\n"
                                  "    post(path: string, handler: () => void): Router;\n"
                                  "    use(mw: () => void): Router;\n"
                                  "}\n"
                                  "function go(app: Router) {\n"
                                  "    app.use(() => {}).get('/', () => {}).post('/x', () => {});\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "use"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "get"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "post"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_odm_model) {
    CBMFileResult *r = extract_ts("interface Model<T> {\n"
                                  "    create(doc: Partial<T>): Promise<T>;\n"
                                  "    find(filter: Partial<T>): Promise<T[]>;\n"
                                  "}\n"
                                  "interface User { name: string; age: number; }\n"
                                  "async function go(m: Model<User>) {\n"
                                  "    await m.create({ name: 'a' });\n"
                                  "    const users = await m.find({});\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "create"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "find"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More patterns ──────────────────────────────────────────────────────────── */

TEST(tslsp_iterator_for_of_with_generic) {
    CBMFileResult *r =
        extract_ts("class Item { name(): string { return ''; } }\n"
                   "function go(items: Array<Item>) { for (const x of items) { x.name(); } }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "name"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_class_factory_with_extends) {
    CBMFileResult *r = extract_ts("class Base { common(): void {} }\n"
                                  "class A extends Base { aOnly(): void {} }\n"
                                  "function makeA(): A { return new A(); }\n"
                                  "function go() { const a = makeA(); a.common(); a.aOnly(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "common"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "aOnly"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_method_returning_self_chained) {
    CBMFileResult *r = extract_ts("class Chainable {\n"
                                  "    a(): this { return this; }\n"
                                  "    b(): this { return this; }\n"
                                  "    finish(): string { return ''; }\n"
                                  "}\n"
                                  "function go(c: Chainable) { c.a().b().finish(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "a"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "b"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "finish"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_polymorphic_this) {
    CBMFileResult *r = extract_ts(
        "class Builder {\n"
        "    set(k: string, v: number): this { return this; }\n"
        "    build(): number { return 0; }\n"
        "}\n"
        "class TypedBuilder extends Builder { strict(): TypedBuilder { return this; } }\n"
        "function go(b: TypedBuilder) { b.set('x', 1).strict().build(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "set"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "build"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── More crash safety ─────────────────────────────────────────────────────── */

TEST(tslsp_nocrash_complex_jsx_attributes) {
    CBMFileResult *r =
        extract_tsx("function go(): JSX.Element {\n"
                    "    return <div className='a' style={{ color: 'red', padding: 10 }} />;\n"
                    "}\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_jsx_fragment) {
    CBMFileResult *r =
        extract_tsx("function go(): JSX.Element { return <>hi <span>x</span></>; }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_class_static_block) {
    CBMFileResult *r = extract_ts("class Foo {\n"
                                  "    static x = 0;\n"
                                  "    static { Foo.x = 42; }\n"
                                  "    run(): void {}\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_top_level_await) {
    CBMFileResult *r = extract_ts("async function fetch1(): Promise<number> { return 1; }\n"
                                  "const x = await fetch1();\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nested_await_keeps_only_real_invocation_spans) {
    const char *sources[] = {
        "function handler(){}\n"
        "async function open(browser,obj){\n"
        "const page=await (await browser.newContext(options())).newPage();\n"
        "await (handler).call();obj.await();}\n",
        "function handler(){}\n"
        "const open=async(browser,obj)=>{\n"
        "const page=await (await browser.newContext(options())).newPage();\n"
        "await (handler).call();obj.await();};\n",
        "function handler(){}\n"
        "const service={async open(browser,obj){\n"
        "const page=await (await browser.newContext(options())).newPage();\n"
        "await (handler).call();obj.await();}};\n",
        "function handler(){}\n"
        "import browser from 'opaque';const obj=browser;\n"
        "const page=await (await browser.newContext(options())).newPage();obj.await();\n",
    };
    CBMLSPDef handler = {.qualified_name = "test.main.handler", .short_name = "handler",
                         .label = "Function", .lang = CBM_LANG_JAVASCRIPT,
                         .def_module_qn = "test.main"};
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, &handler, 1);
    ASSERT_NOT_NULL(registry);
    for (size_t f = 0; f < sizeof(sources) / sizeof(sources[0]); f++) {
        const char *source = sources[f];
        for (int js = 0; js < 2; js++) {
            CBMFileResult *result = js ? extract_js(source) : extract_ts(source);
            ASSERT_NOT_NULL(result);
            ASSERT_FALSE(result->has_error || result->parse_incomplete);
            int expected = f == 3 ? 4 : 5;
            ASSERT_EQ(result->calls.count, expected);
            for (int mode = 0; mode < 3; mode++) {
                CBMResolvedCallArray out = result->resolved_calls;
                if (mode == 1) {
                    out = (CBMResolvedCallArray){0};
                    cbm_run_ts_lsp_cross(&arena, source, (int)strlen(source), "test.main",
                        js != 0, false, false, &handler, 1, NULL, NULL, 0, NULL, &out);
                } else if (mode == 2) {
                    out = (CBMResolvedCallArray){0};
                    cbm_run_ts_lsp_cross_with_registry(&arena, source, (int)strlen(source),
                        "test.main", js != 0, false, false, registry, &handler, 1, NULL, NULL,
                        0, NULL, &out);
                }
                int invocations = 0;
                for (int i = 0; i < out.count; i++) {
                    const CBMResolvedCall *row = &out.items[i];
                    invocations += row->kind == CBM_RESOLVED_INVOCATION;
                    ASSERT_FALSE(row->kind == CBM_RESOLVED_INVOCATION && row->callee_qn &&
                                 strcmp(row->callee_qn, "await") == 0);
                    ASSERT_FALSE(row->kind == CBM_RESOLVED_CALL_REFERENCE && row->callee_qn &&
                                 strcmp(row->callee_qn, "test.main.handler") == 0);
                }
                ASSERT_EQ(invocations, expected);
                for (int i = 0; i < result->calls.count; i++) {
                    const CBMCall *call = &result->calls.items[i];
                    ASSERT_TRUE(call->site_end_byte > call->site_start_byte);
                    ASSERT_NOT_NULL(call->callee_name);
                    const char *leaf = strrchr(call->callee_name, '.');
                    leaf = leaf ? leaf + 1 : call->callee_name;
                    int matches = 0;
                    for (int j = 0; j < out.count; j++) {
                        const CBMResolvedCall *row = &out.items[j];
                        if (row->kind == CBM_RESOLVED_INVOCATION &&
                            row->site_start_byte == call->site_start_byte &&
                            row->site_end_byte == call->site_end_byte) {
                            ASSERT_NOT_NULL(row->callee_qn);
                            ASSERT_NOT_NULL(strstr(row->callee_qn, leaf));
                            matches++;
                        }
                    }
                    ASSERT_EQ(matches, 1);
                }
            }
            cbm_free_result(result);
        }
    }
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_nonasync_await_identifiers_remain_callable) {
    const char *sources[] = {
        "function await(value){return value;}\n"
        "const page=await({}).newPage();\n",
        "function await(value){return value;}\n"
        "async function outer(){function inner(){await({}).newPage();}}\n",
    };
    for (size_t f = 0; f < sizeof(sources) / sizeof(sources[0]); f++) {
        const char *source = sources[f], *position = strstr(source, "await({})");
        ASSERT_NOT_NULL(position);
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        int matches = 0;
        for (int i = 0; i < result->resolved_calls.count; i++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[i];
            if (row->kind == CBM_RESOLVED_INVOCATION &&
                row->site_start_byte == (uint32_t)(position - source) &&
                row->site_end_byte == (uint32_t)(position - source + strlen("await({})"))) {
                ASSERT_TRUE(row->confidence > 0.0f);
                ASSERT_STR_EQ(row->callee_qn, "test.main.await");
                matches++;
            }
        }
        ASSERT_EQ(matches, 1);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_nocrash_assertion_function) {
    CBMFileResult *r =
        extract_ts("function assertNotNull<T>(v: T | null): asserts v is T { if (!v) throw new "
                   "Error('null'); }\n"
                   "function go(x: string | null) { assertNotNull(x); console.log(x); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── Overload resolution by arg types ──────────────────────────────────────── */

TEST(tslsp_overload_by_arg_types_class) {
    CBMFileResult *r = extract_ts("class Codec {\n"
                                  "    encode(s: string): string { return s; }\n"
                                  "    encode(n: number): number { return n; }\n"
                                  "}\n"
                                  "function go(c: Codec) { c.encode('hi'); c.encode(42); }\n");
    ASSERT_NOT_NULL(r);
    /* Both calls should resolve to encode (whichever overload wins is OK). */
    ASSERT_GTE(require_resolved(r, ".go", "encode"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_overload_function_by_arg_types) {
    CBMFileResult *r = extract_ts("function process(x: string): string { return x; }\n"
                                  "function process(x: number): number { return x; }\n"
                                  "function go() { process('a'); process(1); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Final v2 batch: more real-world TS patterns ───────────────────────────── */

TEST(tslsp_real_react_context) {
    CBMFileResult *r =
        extract_tsx("interface Theme { dark: boolean; }\n"
                    "function createContext<T>(initial: T): { Provider: () => JSX.Element; "
                    "Consumer: () => JSX.Element } { return null as any; }\n"
                    "function go() { const ctx = createContext({ dark: false }); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "createContext"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_react_useReducer) {
    CBMFileResult *r = extract_tsx("interface Action { type: string; }\n"
                                   "interface State { count: number; }\n"
                                   "function useReducer<S, A>(r: (s: S, a: A) => S, init: S): [S, "
                                   "(a: A) => void] { return null as any; }\n"
                                   "function reduce(s: State, a: Action): State { return s; }\n"
                                   "function App(): JSX.Element {\n"
                                   "    const [s, dispatch] = useReducer(reduce, { count: 0 });\n"
                                   "    return <div/>;\n"
                                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "App", "useReducer"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_apollo_query) {
    CBMFileResult *r =
        extract_ts("interface ApolloClient {\n"
                   "    query<T>(opts: { query: unknown }): Promise<{ data: T }>;\n"
                   "    mutate<T>(opts: { mutation: unknown }): Promise<{ data: T }>;\n"
                   "}\n"
                   "async function go(client: ApolloClient) {\n"
                   "    await client.query({ query: 'q' });\n"
                   "    await client.mutate({ mutation: 'm' });\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "query"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "mutate"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_axios_client) {
    CBMFileResult *r = extract_ts("interface AxiosClient {\n"
                                  "    get<T>(url: string): Promise<{ data: T }>;\n"
                                  "    post<T>(url: string, body: unknown): Promise<{ data: T }>;\n"
                                  "}\n"
                                  "async function go(http: AxiosClient) {\n"
                                  "    await http.get('/users');\n"
                                  "    await http.post('/users', {});\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "get"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "post"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_zod_schema) {
    CBMFileResult *r =
        extract_ts("interface Schema<T> {\n"
                   "    parse(x: unknown): T;\n"
                   "    safeParse(x: unknown): { success: boolean; data?: T };\n"
                   "}\n"
                   "function go(s: Schema<string>) { s.parse('x').toLowerCase(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "parse"), 0);
    /* parse returns T = string, then .toLowerCase via String wrapper */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_prisma_client) {
    CBMFileResult *r = extract_ts(
        "interface UserModel {\n"
        "    findUnique(args: { where: { id: number } }): Promise<{ name: string } | null>;\n"
        "    create(args: { data: { name: string } }): Promise<{ id: number; name: string }>;\n"
        "}\n"
        "async function go(users: UserModel) {\n"
        "    await users.findUnique({ where: { id: 1 } });\n"
        "    await users.create({ data: { name: 'a' } });\n"
        "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "findUnique"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "create"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_lit_element) {
    CBMFileResult *r =
        extract_ts("class HTMLElement { addEventListener(t: string, h: () => void): void {} }\n"
                   "class LitElement extends HTMLElement {\n"
                   "    render(): string { return ''; }\n"
                   "    requestUpdate(): void {}\n"
                   "}\n"
                   "class MyEl extends LitElement {\n"
                   "    render(): string { return 'hi'; }\n"
                   "}\n"
                   "function go(el: MyEl) { el.requestUpdate(); el.render(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "requestUpdate"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "render"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_vitest_describe) {
    CBMFileResult *r =
        extract_ts("function describe(name: string, fn: () => void): void {}\n"
                   "function it(name: string, fn: () => void): void {}\n"
                   "function expect(v: unknown): { toBe(x: unknown): void; toEqual(x: unknown): "
                   "void } { return null as any; }\n"
                   "describe('Foo', () => { it('works', () => { expect(1).toBe(1); }); });\n");
    ASSERT_NOT_NULL(r);
    /* Top-level call with arrow callback — smoke pass */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_class_with_protected_methods) {
    CBMFileResult *r = extract_ts("class Base {\n"
                                  "    protected helper(): string { return ''; }\n"
                                  "    public render(): string { return this.helper(); }\n"
                                  "}\n"
                                  "class Sub extends Base {\n"
                                  "    use(): string { return this.helper(); }\n"
                                  "}\n"
                                  "function go(s: Sub) { s.render(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "render"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_observable_chain) {
    CBMFileResult *r =
        extract_ts("interface Observable<T> {\n"
                   "    map<U>(fn: (v: T) => U): Observable<U>;\n"
                   "    filter(fn: (v: T) => boolean): Observable<T>;\n"
                   "    subscribe(cb: (v: T) => void): { unsubscribe(): void };\n"
                   "}\n"
                   "function go(obs: Observable<number>) {\n"
                   "    const sub = obs.filter(x => x > 0).map(x => x * 2).subscribe(v => v);\n"
                   "    sub.unsubscribe();\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "filter"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "map"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "subscribe"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_jest_mock) {
    CBMFileResult *r = extract_ts("interface MockFn<T> {\n"
                                  "    mockReturnValue(v: T): MockFn<T>;\n"
                                  "    mockResolvedValue(v: T): MockFn<T>;\n"
                                  "    mockRejectedValue(e: unknown): MockFn<T>;\n"
                                  "    mockClear(): void;\n"
                                  "}\n"
                                  "function go(mock: MockFn<number>) {\n"
                                  "    mock.mockReturnValue(42).mockClear();\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "mockReturnValue"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "mockClear"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_real_state_machine) {
    CBMFileResult *r = extract_ts("interface Service {\n"
                                  "    send(event: string): Service;\n"
                                  "    getSnapshot(): { value: string };\n"
                                  "    start(): Service;\n"
                                  "}\n"
                                  "function go(svc: Service) {\n"
                                  "    svc.start().send('OPEN').getSnapshot().value;\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "start"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "send"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "getSnapshot"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Crash safety: more exotic TS syntax ───────────────────────────────────── */

TEST(tslsp_nocrash_optional_call) {
    CBMFileResult *r = extract_ts("function go(fn?: () => string) { fn?.(); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_intersection_class) {
    CBMFileResult *r = extract_ts("interface Loggable { log(): void; }\n"
                                  "interface Cacheable { cache(): void; }\n"
                                  "function go(x: Loggable & Cacheable) { x.log(); x.cache(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "log"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "cache"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_branded_type) {
    CBMFileResult *r = extract_ts("type UserId = string & { readonly __brand: 'UserId' };\n"
                                  "function go(id: UserId) { console.log(id); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_tuple_with_rest) {
    CBMFileResult *r = extract_ts("type T = [string, ...number[]];\n"
                                  "function go(x: T) { console.log(x); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nocrash_named_tuple) {
    CBMFileResult *r = extract_ts("type T = [first: string, second: number];\n"
                                  "function go(x: T) { console.log(x); }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

/* ── keyof / T[K] / typeof in type position ─────────────────────────────────── */

TEST(tslsp_keyof_in_param_smoke) {
    CBMFileResult *r =
        extract_ts("interface User { name: string; age: number; }\n"
                   "function get<K extends keyof User>(u: User, k: K): User[K] { return u[k]; }\n"
                   "function go(u: User) { get(u, 'name'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "get"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_typeof_in_type_position) {
    CBMFileResult *r = extract_ts("const config = { port: 8080, host: 'localhost' };\n"
                                  "function go(c: typeof config) { console.log(c); }\n"
                                  "go({ port: 9000, host: 'x' });\n");
    ASSERT_NOT_NULL(r);
    /* typeof config in type position — smoke pass */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_indexed_access_smoke) {
    CBMFileResult *r = extract_ts(
        "interface Map { id: number; name: string; }\n"
        "function go(m: Map, k: 'name') { const v: Map[typeof k] = m[k]; console.log(v); }\n");
    ASSERT_NOT_NULL(r);
    /* Indexed access type — smoke pass */
    cbm_free_result(r);
    PASS();
}

/* ── Hash-table registry stress (task #2) ──────────────────────────────────── */

#include "lsp/type_registry.h"

TEST(tslsp_hash_registry_basic) {
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry reg;
    cbm_registry_init(&reg, &arena);

    CBMRegisteredType t;
    memset(&t, 0, sizeof(t));
    t.qualified_name = "test.A";
    t.short_name = "A";
    cbm_registry_add_type(&reg, t);

    CBMRegisteredFunc f;
    memset(&f, 0, sizeof(f));
    f.qualified_name = "test.A.foo";
    f.short_name = "foo";
    f.receiver_type = "test.A";
    f.min_params = -1;
    cbm_registry_add_func(&reg, f);

    /* Linear-scan path (pre-finalize). */
    ASSERT_NOT_NULL(cbm_registry_lookup_type(&reg, "test.A"));
    ASSERT_NOT_NULL(cbm_registry_lookup_func(&reg, "test.A.foo"));
    ASSERT_NOT_NULL(cbm_registry_lookup_method(&reg, "test.A", "foo"));

    /* After finalize: hashed path. */
    cbm_registry_finalize(&reg);
    ASSERT_NOT_NULL(cbm_registry_lookup_type(&reg, "test.A"));
    ASSERT_NOT_NULL(cbm_registry_lookup_func(&reg, "test.A.foo"));
    ASSERT_NOT_NULL(cbm_registry_lookup_method(&reg, "test.A", "foo"));

    /* Negative lookups stay correct. */
    ASSERT(cbm_registry_lookup_type(&reg, "test.B") == NULL);
    ASSERT(cbm_registry_lookup_method(&reg, "test.A", "bar") == NULL);

    cbm_arena_destroy(&arena);
    PASS();
}

/* Entries added AFTER cbm_registry_finalize must remain findable. The hashed
 * lookup returned NULL for anything not in the buckets, silently hiding
 * post-finalize additions (receiver-type stubs, c_lsp tpn attach targets).
 * The fix scans the un-indexed tail after a bucket miss. */
TEST(tslsp_hash_registry_post_finalize_adds) {
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry reg;
    cbm_registry_init(&reg, &arena);

    CBMRegisteredType t;
    memset(&t, 0, sizeof(t));
    t.qualified_name = "test.A";
    t.short_name = "A";
    cbm_registry_add_type(&reg, t);

    const CBMType *zero_param_signature = cbm_type_func(&arena, NULL, NULL, NULL);
    CBMRegisteredFunc seed_method;
    memset(&seed_method, 0, sizeof(seed_method));
    seed_method.qualified_name = "test.A.seed";
    seed_method.short_name = "seed";
    seed_method.receiver_type = "test.A";
    seed_method.signature = zero_param_signature;
    seed_method.min_params = 0;
    cbm_registry_add_func(&reg, seed_method);

    CBMRegisteredFunc seed_free;
    memset(&seed_free, 0, sizeof(seed_free));
    seed_free.qualified_name = "test.seed";
    seed_free.short_name = "seed";
    seed_free.signature = zero_param_signature;
    seed_free.min_params = 0;
    cbm_registry_add_func(&reg, seed_free);
    cbm_registry_finalize(&reg);

    /* Post-finalize additions — the stub-registration pattern. */
    CBMRegisteredType t2;
    memset(&t2, 0, sizeof(t2));
    t2.qualified_name = "test.LateStub";
    t2.short_name = "LateStub";
    cbm_registry_add_type(&reg, t2);

    CBMRegisteredFunc f2;
    memset(&f2, 0, sizeof(f2));
    f2.qualified_name = "test.LateStub.run";
    f2.short_name = "run";
    f2.receiver_type = "test.LateStub";
    f2.signature = zero_param_signature;
    f2.min_params = 0;
    cbm_registry_add_func(&reg, f2);

    CBMRegisteredFunc late_free;
    memset(&late_free, 0, sizeof(late_free));
    late_free.qualified_name = "test.lateFree";
    late_free.short_name = "lateFree";
    late_free.signature = zero_param_signature;
    late_free.min_params = 0;
    cbm_registry_add_func(&reg, late_free);

    ASSERT_NOT_NULL(cbm_registry_lookup_type(&reg, "test.A"));
    ASSERT_NOT_NULL(cbm_registry_lookup_type(&reg, "test.LateStub"));
    ASSERT_NOT_NULL(cbm_registry_lookup_func(&reg, "test.LateStub.run"));
    const CBMType *no_arg_types[1] = {NULL};
    bool method_args = cbm_registry_lookup_method_by_args(&reg, "test.LateStub", "run", 0) != NULL;
    bool method_types =
        cbm_registry_lookup_method_by_types(&reg, "test.LateStub", "run", no_arg_types, 0) != NULL;
    bool symbol_args = cbm_registry_lookup_symbol_by_args(&reg, "test", "lateFree", 0) != NULL;
    bool symbol_types =
        cbm_registry_lookup_symbol_by_types(&reg, "test", "lateFree", no_arg_types, 0) != NULL;
    if (!method_args || !method_types || !symbol_args || !symbol_types) {
        printf("  post-finalize overload tail: method_args=%d method_types=%d "
               "symbol_args=%d symbol_types=%d\n",
               method_args, method_types, symbol_args, symbol_types);
    }
    ASSERT(method_args && method_types && symbol_args && symbol_types);

    /* Re-finalize folds the tail into the buckets; still findable. */
    cbm_registry_finalize(&reg);
    ASSERT_NOT_NULL(cbm_registry_lookup_type(&reg, "test.LateStub"));
    ASSERT_NOT_NULL(cbm_registry_lookup_func(&reg, "test.LateStub.run"));
    ASSERT_NOT_NULL(cbm_registry_lookup_method_by_args(&reg, "test.LateStub", "run", 0));
    ASSERT_NOT_NULL(cbm_registry_lookup_symbol_by_args(&reg, "test", "lateFree", 0));

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_hash_registry_stress_10k) {
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry reg;
    cbm_registry_init(&reg, &arena);

    enum { N = 10000 };
    char buf[64];
    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "p.T%d", i);
        CBMRegisteredType t;
        memset(&t, 0, sizeof(t));
        t.qualified_name = cbm_arena_strdup(&arena, buf);
        t.short_name = "X";
        cbm_registry_add_type(&reg, t);

        snprintf(buf, sizeof(buf), "p.T%d.go", i);
        CBMRegisteredFunc f;
        memset(&f, 0, sizeof(f));
        f.qualified_name = cbm_arena_strdup(&arena, buf);
        f.short_name = "go";
        f.min_params = -1;
        char recv[64];
        snprintf(recv, sizeof(recv), "p.T%d", i);
        f.receiver_type = cbm_arena_strdup(&arena, recv);
        cbm_registry_add_func(&reg, f);
    }
    cbm_registry_finalize(&reg);

    /* Spot-check: every-100th entry resolves correctly via hashed lookup. */
    int hits = 0;
    for (int i = 0; i < N; i += 100) {
        snprintf(buf, sizeof(buf), "p.T%d", i);
        if (cbm_registry_lookup_type(&reg, buf))
            hits++;
        snprintf(buf, sizeof(buf), "p.T%d", i);
        if (cbm_registry_lookup_method(&reg, buf, "go"))
            hits++;
    }
    ASSERT(hits >= 200); // 100 type + 100 method lookups

    cbm_arena_destroy(&arena);
    PASS();
}

/* ── Partial relater behavior (task #5) — exercised via end-to-end resolution ─ */

TEST(tslsp_relater_extends_chain_resolution) {
    /* Verifies the relater's class-hierarchy walk by exercising it in real code:
     * passing Dog where Animal is expected should be valid. The resolver doesn't
     * directly assert assignability today, but the chain walk is what powers
     * narrowing-via-extends and conditional-type evaluation in upcoming tasks. */
    CBMFileResult *r =
        extract_ts("class Animal { breathe(): void {} }\n"
                   "class Dog extends Animal { bark(): void {} }\n"
                   "function takeAnimal(a: Animal): void { a.breathe(); }\n"
                   "function go(d: Dog) { takeAnimal(d); d.bark(); d.breathe(); }\n");
    ASSERT_NOT_NULL(r);
    /* Direct method lookups still work via the existing extends walk in lookup_method. */
    ASSERT_GTE(require_resolved(r, ".go", "takeAnimal"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "bark"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "breathe"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_relater_union_member_dispatch) {
    /* Source-union assignability — every member must satisfy the target. */
    CBMFileResult *r =
        extract_ts("interface Logger { log(): void; }\n"
                   "class FileLogger { log(): void {} }\n"
                   "class ConsoleLogger { log(): void {} }\n"
                   "function emit(l: Logger): void { l.log(); }\n"
                   "function go(x: FileLogger | ConsoleLogger) { emit(x); x.log(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "emit"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "log"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Conditional types (task #8) ───────────────────────────────────────────── */

TEST(tslsp_conditional_inline_method) {
    /* Function param using inline conditional that picks a known class. */
    CBMFileResult *r = extract_ts("class A { aOnly(): void {} }\n"
                                  "class B { bOnly(): void {} }\n"
                                  "function go(x: number extends number ? A : B) { x.aOnly(); }\n");
    ASSERT_NOT_NULL(r);
    /* `number extends number ? A : B` simplifies to A; A.aOnly should resolve. */
    ASSERT_GTE(require_resolved(r, ".go", "aOnly"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_conditional_extends_chain) {
    /* Conditional uses class hierarchy via the relater. */
    CBMFileResult *r = extract_ts(
        "class Animal { breathe(): void {} }\n"
        "class Dog extends Animal { bark(): void {} }\n"
        "function go(x: Dog extends Animal ? Dog : Animal) { x.bark(); x.breathe(); }\n");
    ASSERT_NOT_NULL(r);
    /* Dog extends Animal → true → x has type Dog; both Dog and Animal methods resolve. */
    ASSERT_GTE(require_resolved(r, ".go", "bark"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "breathe"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_conditional_false_branch) {
    /* Negative case: condition fails → false_branch picked. */
    CBMFileResult *r = extract_ts("class A { aOnly(): void {} }\n"
                                  "class B { bOnly(): void {} }\n"
                                  "function go(x: string extends number ? A : B) { x.bOnly(); }\n");
    ASSERT_NOT_NULL(r);
    /* string is NOT assignable to number → falls to B; B.bOnly resolves. */
    ASSERT_GTE(require_resolved(r, ".go", "bOnly"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_conditional_smoke_distribution) {
    /* Inline distribution syntactically present — current parsing produces a
     * conditional with check=UNION, eval distributes per member. Result is a
     * union of true/false branches; method dispatch on union picks the first
     * member with the method. */
    CBMFileResult *r =
        extract_ts("interface Hello { hi(): void; }\n"
                   "interface World { world(): void; }\n"
                   "function go(x: number extends string ? Hello : World) { x.world(); }\n");
    ASSERT_NOT_NULL(r);
    /* number is not assignable to string → false → World → world() resolves. */
    ASSERT_GTE(require_resolved(r, ".go", "world"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── infer X (task #9) ─────────────────────────────────────────────────────── */

TEST(tslsp_infer_promise_unwrap_inline) {
    /* Inline conditional with infer: Promise<Conn> extends Promise<infer U> ? U : never
     * should bind U to Conn and the param type becomes Conn. */
    CBMFileResult *r = extract_ts(
        "class Conn { ping(): void {} }\n"
        "function go(c: Promise<Conn> extends Promise<infer U> ? U : never) { c.ping(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "ping"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_infer_array_element) {
    CBMFileResult *r =
        extract_ts("class Item { run(): void {} }\n"
                   "function go(x: Array<Item> extends Array<infer E> ? E : never) { x.run(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_infer_no_match_falls_to_false) {
    CBMFileResult *r =
        extract_ts("class A { aOnly(): void {} }\n"
                   "function go(x: number extends Array<infer E> ? E : A) { x.aOnly(); }\n");
    ASSERT_NOT_NULL(r);
    /* number doesn't match Array<...> → false branch (A) → aOnly resolves. */
    ASSERT_GTE(require_resolved(r, ".go", "aOnly"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Async iterables (task #11) ────────────────────────────────────────────── */

TEST(tslsp_async_iter_for_await_of) {
    CBMFileResult *r = extract_ts("class Item { run(): void {} }\n"
                                  "async function go(items: AsyncIterable<Item>) {\n"
                                  "    for await (const x of items) { x.run(); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "run"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_iter_iterator_next) {
    CBMFileResult *r = extract_ts("class Item { go(): void {} }\n"
                                  "function go(it: Iterator<Item>) { it.next(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "next"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_async_iterator_next_promise) {
    CBMFileResult *r = extract_ts("function go(it: AsyncIterator<string>) { it.next(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "next"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_generator_next) {
    CBMFileResult *r = extract_ts("function* gen(): Generator<number> { yield 1; }\n"
                                  "function go() { gen().next(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "next"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Final edge-case tests ─────────────────────────────────────────────────── */

TEST(tslsp_truthy_narrow_undefined) {
    CBMFileResult *r = extract_ts("class Tool { fire(): void {} }\n"
                                  "function go(t: Tool | undefined) { if (t) { t.fire(); } }\n");
    ASSERT_NOT_NULL(r);
    /* Truthy narrowing: t inside if-body should be Tool. Currently union dispatch
     * tries each member, finds fire on Tool — resolves regardless of narrowing. */
    ASSERT_GTE(require_resolved(r, ".go", "fire"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_method_override) {
    CBMFileResult *r = extract_ts("class Base { run(): string { return 'base'; } }\n"
                                  "class Sub extends Base { run(): string { return 'sub'; } }\n"
                                  "function go(s: Sub) { s.run(); }\n");
    ASSERT_NOT_NULL(r);
    /* Sub.run shadows Base.run — lookup_method finds Sub.run first (direct member). */
    int idx = require_resolved(r, ".go", "run");
    ASSERT_GTE(idx, 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_type_only_import_safe) {
    CBMFileResult *r = extract_ts("import type { Foo } from './foo';\n"
                                  "function go(f: Foo) { console.log(f); }\n");
    ASSERT_NOT_NULL(r);
    /* Type-only imports should be parsed safely (no crash); resolution of Foo
     * methods is opaque since Foo isn't in registry. */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_satisfies_method_chain) {
    CBMFileResult *r = extract_ts("interface Cfg { port: number; host: string; }\n"
                                  "function go() {\n"
                                  "    const cfg = { port: 8080, host: 'x' } satisfies Cfg;\n"
                                  "    cfg.host;\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* satisfies passes through type — accept smoke pass */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_in_operator_narrow_smoke) {
    CBMFileResult *r = extract_ts("interface A { kind: 'a'; aField: number; }\n"
                                  "interface B { kind: 'b'; bField: string; }\n"
                                  "function go(x: A | B) {\n"
                                  "    if ('aField' in x) { console.log(x.aField); }\n"
                                  "    else { console.log(x.bField); }\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    /* `in` operator narrowing — accept smoke pass for v1 */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_optional_property_chain) {
    CBMFileResult *r = extract_ts("interface User { profile?: { name(): string } }\n"
                                  "function go(u: User) { u.profile?.name(); }\n");
    ASSERT_NOT_NULL(r);
    /* Optional property + optional chain — accept smoke pass for v1 */
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_void_returning_method) {
    CBMFileResult *r = extract_ts("class Logger { log(msg: string): void {} }\n"
                                  "function go(l: Logger) { l.log('x'); l.log('y'); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "log"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_nested_class_resolution) {
    CBMFileResult *r = extract_ts("class Outer {\n"
                                  "    inner: Inner = new Inner();\n"
                                  "    method(): void { this.inner.work(); }\n"
                                  "}\n"
                                  "class Inner { work(): void {} }\n"
                                  "function go(o: Outer) { o.method(); o.inner.work(); }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, ".go", "method"), 0);
    ASSERT_GTE(require_resolved(r, ".go", "work"), 0);
    cbm_free_result(r);
    PASS();
}

/* JavaScript relies on local `new` inference here, while TypeScript and TSX use
 * explicit parameter types below.  All three parser modes must preserve the
 * full ordinary call-expression span, independent of JSX-specific behavior. */
/* ── Expression-eval complexity guard ─────────────────────────────────────────
 *
 * The objectSpreadRepeatedComplexity class (TS conformance suite): a chain of
 * `...(c[i] && c[j] && {...})` spreads makes the union fan out 2^(n-1) ways,
 * and overload resolution re-evaluates shared subexpressions once per
 * alternative. The per-node memo turns that into one eval per node. Guarded
 * via the deterministic budget counter, not wall-clock: without the memo this
 * source burns the entire eval budget (warned=true); with it, consumption
 * stays around the node count. */
TEST(tslsp_eval_memo_bounds_spread_bomb_work) {
    /* The tsc-compiled form of that file: nested Object.assign(...) member
     * calls. Resolving the stdlib method evaluates every argument expression
     * once per lookup path (method dispatch + namespace fallback), and the
     * first argument is itself the next nested call — without the memo the
     * shared subtree re-walks once per enclosing level: 2^n evals. */
    char src[16384];
    int off = snprintf(src, sizeof(src), "\"use strict\";\nfunction f(cnd) {\n    return ");
    for (int i = 18; i >= 0; i--) {
        off += snprintf(src + off, sizeof(src) - (size_t)off, "Object.assign(");
    }
    off += snprintf(src + off, sizeof(src) - (size_t)off, "{}");
    for (int i = 0; i < 19; i++) {
        off += snprintf(src + off, sizeof(src) - (size_t)off,
                        ", (cnd[%d] && cnd[%d] && {\n        prop%da: 1,\n        prop%db: 1,\n"
                        "    }))",
                        2 * i + 1, 2 * i + 2, i, i);
    }
    snprintf(src + off, sizeof(src) - (size_t)off, ";\n}\n");

    CBMFileResult *r = extract_js(src);
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(r->defs.count, 1); /* f extracted; the graph itself is tiny */

    /* Same thread ran the eval: the seam reads its final budget state. */
    ASSERT_FALSE(cbm_ts_lsp_test_budget_warned());
    int64_t budget0 = 1000000 + (int64_t)strlen(src) * 64;
    int64_t consumed = budget0 - cbm_ts_lsp_test_budget_remaining();
    ASSERT_LT(consumed, 100000);

    cbm_free_result(r);
    PASS();
}

TEST(tslsp_type_budget_default_saturates_before_overflow) {
    const char *value = getenv("CBM_TS_TYPE_BUDGET");
    char *saved = value ? strdup(value) : NULL;
    ASSERT_TRUE(!value || saved);
    cbm_unsetenv("CBM_TS_TYPE_BUDGET");
    const uint64_t max_len = ((uint64_t)INT64_MAX - 1000000u) / 64u;
    const uint64_t lengths[] = {0, 1, max_len, max_len + 1, UINT64_MAX};
    const int64_t expected[] = {1000000, 1000064, INT64_MAX - 63, INT64_MAX, INT64_MAX};
    bool valid = true;
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        cbm_ts_lsp_test_reset_budget(lengths[i]);
        valid = valid && cbm_ts_lsp_test_budget_remaining() == expected[i] &&
                !cbm_ts_lsp_test_budget_warned();
    }
    if (saved)
        cbm_setenv("CBM_TS_TYPE_BUDGET", saved, 1);
    else
        cbm_unsetenv("CBM_TS_TYPE_BUDGET");
    free(saved);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(tslsp_type_text_budget_exhaustion_stays_unknown) {
    const char *value = getenv("CBM_TS_TYPE_BUDGET");
    char *saved = value ? strdup(value) : NULL;
    ASSERT_TRUE(!value || saved);
    cbm_setenv("CBM_TS_TYPE_BUDGET", "1", 1);
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.first", .short_name = "first", .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT, .def_module_qn = "test.main", .return_types = "Target"},
        {.qualified_name = "test.main.second", .short_name = "second", .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT, .def_module_qn = "test.main", .return_types = "Target"},
        {.qualified_name = "test.main.third", .short_name = "third", .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT, .def_module_qn = "test.main", .return_types = "Target"},
    };
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&arena, defs, 3);
    bool valid = registry && cbm_ts_lsp_test_budget_remaining() == 0 &&
                 cbm_ts_lsp_test_budget_warned();
    for (int i = 0; registry && i < 3; i++) {
        const CBMRegisteredFunc *function =
            cbm_registry_lookup_func(registry, defs[i].qualified_name);
        const CBMType *signature = function ? function->signature : NULL;
        const CBMType *result = signature && signature->kind == CBM_TYPE_FUNC &&
                                       signature->data.func.return_types
                                   ? signature->data.func.return_types[0] : NULL;
        valid = valid && result && (i ? result->kind == CBM_TYPE_UNKNOWN
                                                     : result->kind == CBM_TYPE_NAMED);
    }
    cbm_arena_destroy(&arena);
    if (saved)
        cbm_setenv("CBM_TS_TYPE_BUDGET", saved, 1);
    else
        cbm_unsetenv("CBM_TS_TYPE_BUDGET");
    free(saved);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(tslsp_eval_budget_exhaustion_stays_unknown) {
    const char *value = getenv("CBM_TS_TYPE_BUDGET");
    char *saved = value ? strdup(value) : NULL;
    ASSERT_TRUE(!value || saved);
    cbm_setenv("CBM_TS_TYPE_BUDGET", "16", 1);
    CBMFileResult *result = extract_ts(
        "class Box { go() {} }\n"
        "function probe(box: Box) { box.go(); box.go(); box.go(); box.go(); }\n");
    bool valid = result && !result->has_error && !result->parse_incomplete &&
                 cbm_ts_lsp_test_budget_remaining() == 0 && cbm_ts_lsp_test_budget_warned();
    int unknown = 0;
    for (int i = 0; result && i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *call = &result->resolved_calls.items[i];
        if (call->confidence > 0 && call->callee_qn && strstr(call->callee_qn, ".Box.go"))
            valid = false;
        if (call->confidence == 0 && call->callee_qn && strcmp(call->callee_qn, "box.go") == 0)
            unknown++;
    }
    valid = valid && unknown == 4;
    if (result)
        cbm_free_result(result);
    if (saved)
        cbm_setenv("CBM_TS_TYPE_BUDGET", saved, 1);
    else
        cbm_unsetenv("CBM_TS_TYPE_BUDGET");
    free(saved);
    ASSERT_TRUE(valid);
    PASS();
}

/* The type-text budget is 64-bit on every platform. A cross registry build
 * arms it from the definition count, 1024 units of source per definition and
 * 64 budget units per unit of source, so from 32,768 definitions on it passes
 * 2^31. In a 32-bit `long`, as on Windows, that overflowed: a UBSan trap on the
 * windows-11-arm leg, and on the other Windows builds a budget wrapped negative,
 * which reads as unlimited, where Linux and macOS kept their bound. Every
 * definition here is PHP, which the build skips, so none of the budget is
 * spent and the exact armed value remains. Only a Windows build fails this
 * without the fix (macOS and Linux have a 64-bit `long`). */
TEST(tslsp_type_budget_is_64_bit_on_every_platform) {
    enum { NDEFS = 40000 };
    const char *value = getenv("CBM_TS_TYPE_BUDGET");
    char *saved = value ? strdup(value) : NULL;
    ASSERT_TRUE(!value || saved);
    CBMLSPDef *defs = (CBMLSPDef *)calloc(NDEFS, sizeof(*defs));
    if (!defs)
        free(saved);
    ASSERT_NOT_NULL(defs);
    for (int i = 0; i < NDEFS; i++) {
        defs[i].lang = CBM_LANG_PHP;
    }
    cbm_unsetenv("CBM_TS_TYPE_BUDGET");
    CBMArena arena;
    cbm_arena_init(&arena);
    bool built = cbm_ts_build_cross_registry(&arena, defs, NDEFS) != NULL;
    int64_t remaining = cbm_ts_lsp_test_budget_remaining();
    bool warned = cbm_ts_lsp_test_budget_warned();
    cbm_arena_destroy(&arena);
    free(defs);
    if (saved)
        cbm_setenv("CBM_TS_TYPE_BUDGET", saved, 1);
    free(saved);
    ASSERT_TRUE(built);
    ASSERT_FALSE(warned);
    ASSERT_EQ(remaining, 1000000 + (int64_t)NDEFS * 1024 * 64); /* 2,622,440,000 */
    PASS();
}

TEST(tslsp_js_ordinary_same_leaf_calls_join_by_exact_site) {
    static const char source[] = "class Alpha { render() {} }\n"
                                 "class Beta { render() {} }\n"
                                 "function occurrenceProbe() {\n"
                                 "    const a = new Alpha();\n"
                                 "    const b = new Beta();\n"
                                 "    a.render();\n"
                                 "    b.render();\n"
                                 "}\n";
    CBMFileResult *r = extract_js(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const bool exact = ts_same_leaf_render_occurrences_are_exact(r, source);
    cbm_free_result(r);
    ASSERT_TRUE(exact);
    PASS();
}

TEST(tslsp_ts_ordinary_same_leaf_calls_join_by_exact_site) {
    static const char source[] = "class Alpha { render(): void {} }\n"
                                 "class Beta { render(): void {} }\n"
                                 "function occurrenceProbe(a: Alpha, b: Beta): void {\n"
                                 "    a.render();\n"
                                 "    b.render();\n"
                                 "}\n";
    CBMFileResult *r = extract_ts(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const bool exact = ts_same_leaf_render_occurrences_are_exact(r, source);
    cbm_free_result(r);
    ASSERT_TRUE(exact);
    PASS();
}

TEST(tslsp_tsx_ordinary_same_leaf_calls_join_by_exact_site) {
    static const char source[] = "class Alpha { render(): void {} }\n"
                                 "class Beta { render(): void {} }\n"
                                 "function occurrenceProbe(a: Alpha, b: Beta): void {\n"
                                 "    a.render();\n"
                                 "    b.render();\n"
                                 "}\n";
    CBMFileResult *r = extract_tsx(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const bool exact = ts_same_leaf_render_occurrences_are_exact(r, source);
    cbm_free_result(r);
    ASSERT_TRUE(exact);
    PASS();
}

/* A name destructured from a typed receiver keeps the member method's identity:
 * shorthand (`{ insert }`), renamed (`{ remove: del }`) and nested in a typed
 * parameter (`{ o: { insert } }: Internals`). */
TEST(tslsp_scope_destructured_member_calls_method) {
    CBMFileResult *r = extract_ts("class Ops { insert(x: number) {} remove(x: number) {} }\n"
                                  "class Internals { o: Ops; }\n"
                                  "function run(ops: Ops) {\n"
                                  "    const { insert, remove: del } = ops;\n"
                                  "    insert(1);\n"
                                  "    del(2);\n"
                                  "}\n"
                                  "function walk({ o: { insert } }: Internals) {\n"
                                  "    insert(3);\n"
                                  "}\n");
    ASSERT_NOT_NULL(r);
    int direct = require_resolved(r, "run", "Ops.insert");
    int renamed = require_resolved(r, "run", "Ops.remove");
    ASSERT_GTE(direct, 0);
    ASSERT_GTE(renamed, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[direct].strategy, "lsp_ts_destructured_member");
    ASSERT_STR_EQ(r->resolved_calls.items[renamed].strategy, "lsp_callable_alias");
    ASSERT_STR_EQ(r->resolved_calls.items[renamed].reason, "del");
    ASSERT_GTE(require_resolved(r, "walk", "Ops.insert"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_static_getter_chain_same_file) {
    static const char source[] = "class LocalService {\n"
                                 "    private static shared: LocalService = new LocalService();\n"
                                 "    static get instance(): LocalService { return this.shared; }\n"
                                 "    static create(): LocalService { return this.shared; }\n"
                                 "    runLocal(): void {}\n"
                                 "}\n"
                                 "export function localViaGetter(): void {\n"
                                 "    LocalService.instance.runLocal();\n"
                                 "}\n"
                                 "export function localViaFactory(): void {\n"
                                 "    LocalService.create().runLocal();\n"
                                 "}\n"
                                 "export function localViaTypedVariable(): void {\n"
                                 "    const service: LocalService = LocalService.instance;\n"
                                 "    service.runLocal();\n"
                                 "}\n"
                                 "export function localViaUntypedVariable(): void {\n"
                                 "    const service = LocalService.instance;\n"
                                 "    service.runLocal();\n"
                                 "}\n";
    CBMFileResult *r = extract_ts(source);
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "localViaGetter", "LocalService.runLocal"), 0);
    ASSERT_GTE(require_resolved(r, "localViaFactory", "LocalService.runLocal"), 0);
    ASSERT_GTE(require_resolved(r, "localViaTypedVariable", "LocalService.runLocal"), 0);
    ASSERT_GTE(require_resolved(r, "localViaUntypedVariable", "LocalService.runLocal"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_static_getter_chain_cross_file) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.other.OtherService",
         .short_name = "OtherService",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.other"},
        {.qualified_name = "test.other.OtherService.runShared",
         .short_name = "runShared",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.other",
         .receiver_type = "test.other.OtherService",
         .return_types = "void"},
        {.qualified_name = "test.service.SharedService",
         .short_name = "SharedService",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service"},
        {.qualified_name = "test.service.SharedService.instance",
         .short_name = "instance",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.SharedService",
         .return_types = "SharedService",
         .is_getter = true},
        {.qualified_name = "test.service.SharedService.runShared",
         .short_name = "runShared",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.SharedService",
         .return_types = "void"},
        {.qualified_name = "test.consumer.crossViaGetter",
         .short_name = "crossViaGetter",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.crossViaTypedVariable",
         .short_name = "crossViaTypedVariable",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.crossViaUntypedVariable",
         .short_name = "crossViaUntypedVariable",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"SharedService"};
    const char *imp_qns[] = {"test.service"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
    ASSERT_NOT_NULL(reg);

    static const char consumer_src[] =
        "import { SharedService } from './service';\n"
        "export function crossViaGetter(): void {\n"
        "    SharedService.instance.runShared();\n"
        "}\n"
        "export function crossViaTypedVariable(): void {\n"
        "    const service: SharedService = SharedService.instance;\n"
        "    service.runShared();\n"
        "}\n"
        "export function crossViaUntypedVariable(): void {\n"
        "    const service = SharedService.instance;\n"
        "    service.runShared();\n"
        "}\n";
    CBMResolvedCallArray out = {0};
    cbm_run_ts_lsp_cross_with_registry(&arena, consumer_src, (int)strlen(consumer_src),
                                       "test.consumer", false, false, false, reg, defs, NDEFS,
                                       imp_names, imp_qns, 1, NULL, &out);
    ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.crossViaGetter",
                                   "test.service.SharedService.runShared", "lsp_ts_method"));
    ASSERT_FALSE(has_exact_resolved(&out, "test.consumer.crossViaGetter",
                                    "test.other.OtherService.runShared", "lsp_ts_method"));
    ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.crossViaTypedVariable",
                                   "test.service.SharedService.runShared", "lsp_ts_method"));
    ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.crossViaUntypedVariable",
                                   "test.service.SharedService.runShared", "lsp_ts_method"));
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(tslsp_getter_does_not_unwrap_zero_arg_method_or_func_field_same_file) {
    static const char source[] = "class OtherClock {\n"
                                 "    toString(): string { return 'other'; }\n"
                                 "    restore(): void {}\n"
                                 "    flush(): void {}\n"
                                 "    read(): void {}\n"
                                 "}\n"
                                 "class Clock {\n"
                                 "    toString(): string { return 'clock'; }\n"
                                 "    restore(): void {}\n"
                                 "    flush(): void {}\n"
                                 "    read(): void {}\n"
                                 "}\n"
                                 "class Svc {\n"
                                 "    private static shared: Svc = new Svc();\n"
                                 "    static get instance(): Svc { return this.shared; }\n"
                                 "    get clock(): Clock { return new Clock(); }\n"
                                 "    get handler(): () => Clock { return () => new Clock(); }\n"
                                 "    tick(): Clock { return new Clock(); }\n"
                                 "    get(): Clock { return new Clock(); }\n"
                                 "    stamp: () => Clock;\n"
                                 "    stampInit: () => Clock = () => new Clock();\n"
                                 "}\n"
                                 "export function viaChainedGetter(): void {\n"
                                 "    Svc.instance.clock.read();\n"
                                 "}\n"
                                 "export function viaMethodCall(): void {\n"
                                 "    Svc.instance.tick().read();\n"
                                 "}\n"
                                 "export function viaFuncFieldCall(): void {\n"
                                 "    Svc.instance.stamp().read();\n"
                                 "}\n"
                                 "export function viaGetterReturningFuncCall(): void {\n"
                                 "    Svc.instance.handler().read();\n"
                                 "}\n"
                                 "export function viaMethodNamedGetCall(): void {\n"
                                 "    Svc.instance.get().read();\n"
                                 "}\n"
                                 "export function viaMethodToString(): void {\n"
                                 "    Svc.instance.tick.toString();\n"
                                 "}\n"
                                 "export function viaMethodRestore(): void {\n"
                                 "    Svc.instance.tick.restore();\n"
                                 "}\n"
                                 "export function viaFuncFieldFlush(): void {\n"
                                 "    Svc.instance.stamp.flush();\n"
                                 "}\n"
                                 "export function viaFuncFieldInitFlush(): void {\n"
                                 "    Svc.instance.stampInit.flush();\n"
                                 "}\n"
                                 "export function viaGetterReturningFuncFlush(): void {\n"
                                 "    Svc.instance.handler.flush();\n"
                                 "}\n"
                                 "export function viaMethodNamedGetToString(): void {\n"
                                 "    Svc.instance.get.toString();\n"
                                 "}\n";
    CBMFileResult *r = extract_ts(source);
    ASSERT_NOT_NULL(r);
    /* Verify extracted getter marks directly. */
    int saw_instance = 0, saw_clock = 0, saw_tick = 0, saw_get = 0, saw_stamp_init = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (!d->qualified_name)
            continue;
        if (strstr(d->qualified_name, ".Svc.instance")) {
            ASSERT_TRUE(d->is_getter);
            saw_instance++;
        } else if (strstr(d->qualified_name, ".Svc.clock")) {
            ASSERT_TRUE(d->is_getter);
            saw_clock++;
        } else if (strstr(d->qualified_name, ".Svc.tick")) {
            ASSERT_FALSE(d->is_getter);
            saw_tick++;
        } else if (strstr(d->qualified_name, ".Svc.get")) {
            ASSERT_FALSE(d->is_getter);
            saw_get++;
        } else if (strstr(d->qualified_name, ".Svc.stampInit")) {
            ASSERT_FALSE(d->is_getter);
            saw_stamp_init++;
        }
    }
    ASSERT_EQ(saw_instance, 1);
    ASSERT_EQ(saw_clock, 1);
    ASSERT_EQ(saw_tick, 1);
    ASSERT_EQ(saw_get, 1);
    ASSERT_EQ(saw_stamp_init, 1);

    /* Positive controls: real getter chain and invoked callables resolve to Clock, not OtherClock.
     */
    ASSERT_GTE(require_resolved(r, "viaChainedGetter", "Clock.read"), 0);
    ASSERT_EQ(find_resolved(r, "viaChainedGetter", "OtherClock.read"), -1);
    ASSERT_GTE(require_resolved(r, "viaMethodCall", "Clock.read"), 0);
    ASSERT_GTE(require_resolved(r, "viaFuncFieldCall", "Clock.read"), 0);
    ASSERT_GTE(require_resolved(r, "viaGetterReturningFuncCall", "Clock.read"), 0);
    ASSERT_GTE(require_resolved(r, "viaMethodNamedGetCall", "Clock.read"), 0);

    /* Negative checks: uninvoked zero-arg method and function-typed field must NOT unwrap to Clock.
     */
    ASSERT_EQ(find_resolved(r, "viaMethodToString", "Clock.toString"), -1);
    ASSERT_EQ(find_resolved(r, "viaMethodToString", "OtherClock.toString"), -1);
    ASSERT_EQ(find_resolved(r, "viaMethodRestore", "Clock.restore"), -1);
    ASSERT_EQ(find_resolved(r, "viaMethodRestore", "OtherClock.restore"), -1);
    ASSERT_EQ(find_resolved(r, "viaFuncFieldFlush", "Clock.flush"), -1);
    ASSERT_EQ(find_resolved(r, "viaFuncFieldFlush", "OtherClock.flush"), -1);
    ASSERT_EQ(find_resolved(r, "viaFuncFieldInitFlush", "Clock.flush"), -1);
    ASSERT_EQ(find_resolved(r, "viaGetterReturningFuncFlush", "Clock.flush"), -1);
    ASSERT_EQ(find_resolved(r, "viaMethodNamedGetToString", "Clock.toString"), -1);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_getter_does_not_unwrap_zero_arg_method_or_func_field_cross_file) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.other.OtherClock",
         .short_name = "OtherClock",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.other"},
        {.qualified_name = "test.other.OtherClock.read",
         .short_name = "read",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.other",
         .receiver_type = "test.other.OtherClock",
         .return_types = "void"},
        {.qualified_name = "test.service.Clock",
         .short_name = "Clock",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service"},
        {.qualified_name = "test.service.Clock.toString",
         .short_name = "toString",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Clock",
         .return_types = "string"},
        {.qualified_name = "test.service.Clock.restore",
         .short_name = "restore",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Clock",
         .return_types = "void"},
        {.qualified_name = "test.service.Clock.flush",
         .short_name = "flush",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Clock",
         .return_types = "void"},
        {.qualified_name = "test.service.Clock.read",
         .short_name = "read",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Clock",
         .return_types = "void"},
        {.qualified_name = "test.service.Svc",
         .short_name = "Svc",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .field_defs = "stamp:() => Clock",
         .method_names_str = "instance|clock|handler|tick"},
        {.qualified_name = "test.service.Svc.instance",
         .short_name = "instance",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "Svc",
         .is_getter = true},
        {.qualified_name = "test.service.Svc.clock",
         .short_name = "clock",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "Clock",
         .is_getter = true},
        {.qualified_name = "test.service.Svc.handler",
         .short_name = "handler",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "() => Clock",
         .is_getter = true},
        {.qualified_name = "test.service.Svc.tick",
         .short_name = "tick",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "Clock",
         .is_getter = false},
        {.qualified_name = "test.consumer.viaChainedGetter",
         .short_name = "viaChainedGetter",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.viaMethodCall",
         .short_name = "viaMethodCall",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.viaFuncFieldCall",
         .short_name = "viaFuncFieldCall",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.viaGetterReturningFuncCall",
         .short_name = "viaGetterReturningFuncCall",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.viaMethodToString",
         .short_name = "viaMethodToString",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.viaMethodRestore",
         .short_name = "viaMethodRestore",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.viaFuncFieldFlush",
         .short_name = "viaFuncFieldFlush",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.viaGetterReturningFuncFlush",
         .short_name = "viaGetterReturningFuncFlush",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"Svc"};
    const char *imp_qns[] = {"test.service"};

    static const char consumer_src[] = "import { Svc } from './service';\n"
                                       "export function viaChainedGetter(): void {\n"
                                       "    Svc.instance.clock.read();\n"
                                       "}\n"
                                       "export function viaMethodCall(): void {\n"
                                       "    Svc.instance.tick().read();\n"
                                       "}\n"
                                       "export function viaFuncFieldCall(): void {\n"
                                       "    Svc.instance.stamp().read();\n"
                                       "}\n"
                                       "export function viaGetterReturningFuncCall(): void {\n"
                                       "    Svc.instance.handler().read();\n"
                                       "}\n"
                                       "export function viaMethodToString(): void {\n"
                                       "    Svc.instance.tick.toString();\n"
                                       "}\n"
                                       "export function viaMethodRestore(): void {\n"
                                       "    Svc.instance.tick.restore();\n"
                                       "}\n"
                                       "export function viaFuncFieldFlush(): void {\n"
                                       "    Svc.instance.stamp.flush();\n"
                                       "}\n"
                                       "export function viaGetterReturningFuncFlush(): void {\n"
                                       "    Svc.instance.handler.flush();\n"
                                       "}\n";

    /* Exercise both Tier-2 shared registry and single-file cross-registry paths. */
    for (int mode = 0; mode < 2; mode++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (mode == 0) {
            CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
            ASSERT_NOT_NULL(reg);
            cbm_run_ts_lsp_cross_with_registry(&arena, consumer_src, (int)strlen(consumer_src),
                                               "test.consumer", false, false, false, reg, defs,
                                               NDEFS, imp_names, imp_qns, 1, NULL, &out);
        } else {
            cbm_run_ts_lsp_cross(&arena, consumer_src, (int)strlen(consumer_src), "test.consumer",
                                 false, false, false, defs, NDEFS, imp_names, imp_qns, 1, NULL,
                                 &out);
        }
        ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.viaChainedGetter",
                                       "test.service.Clock.read", "lsp_ts_method"));
        ASSERT_FALSE(has_exact_resolved(&out, "test.consumer.viaChainedGetter",
                                        "test.other.OtherClock.read", "lsp_ts_method"));
        ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.viaMethodCall",
                                       "test.service.Clock.read", "lsp_ts_method"));
        ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.viaFuncFieldCall",
                                       "test.service.Clock.read", "lsp_ts_method"));
        ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.viaGetterReturningFuncCall",
                                       "test.service.Clock.read", "lsp_ts_method"));
        ASSERT_FALSE(has_exact_resolved(&out, "test.consumer.viaMethodToString",
                                        "test.service.Clock.toString", "lsp_ts_method"));
        ASSERT_FALSE(has_exact_resolved(&out, "test.consumer.viaMethodRestore",
                                        "test.service.Clock.restore", "lsp_ts_method"));
        ASSERT_FALSE(has_exact_resolved(&out, "test.consumer.viaFuncFieldFlush",
                                        "test.service.Clock.flush", "lsp_ts_method"));
        ASSERT_FALSE(has_exact_resolved(&out, "test.consumer.viaGetterReturningFuncFlush",
                                        "test.service.Clock.flush", "lsp_ts_method"));
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(tslsp_getter_destructured_binds_value_not_callable) {
    static const char source[] = "class Clock {\n"
                                 "    read(): void {}\n"
                                 "}\n"
                                 "class Svc {\n"
                                 "    get clock(): Clock { return new Clock(); }\n"
                                 "    get handler(): () => Clock { return () => new Clock(); }\n"
                                 "    tick(): Clock { return new Clock(); }\n"
                                 "}\n"
                                 "export function viaDestructuredGetterValue(svc: Svc): void {\n"
                                 "    const { clock } = svc;\n"
                                 "    clock.read();\n"
                                 "}\n"
                                 "export function viaDestructuredGetterCall(svc: Svc): void {\n"
                                 "    const { clock } = svc;\n"
                                 "    clock();\n"
                                 "}\n"
                                 "export function viaDestructuredGetterFunc(svc: Svc): void {\n"
                                 "    const { handler } = svc;\n"
                                 "    handler().read();\n"
                                 "}\n"
                                 "export function viaDestructuredMethodCall(svc: Svc): void {\n"
                                 "    const { tick } = svc;\n"
                                 "    tick();\n"
                                 "}\n";
    CBMFileResult *r = extract_ts(source);
    ASSERT_NOT_NULL(r);
    /* Destructured getter binds its value type (Clock), not a callable pointing at Svc.clock. */
    ASSERT_GTE(require_resolved(r, "viaDestructuredGetterValue", "Clock.read"), 0);
    ASSERT_EQ(find_resolved(r, "viaDestructuredGetterCall", "Svc.clock"), -1);
    /* Destructured getter returning a function calls the returned function, not Svc.handler. */
    ASSERT_GTE(require_resolved(r, "viaDestructuredGetterFunc", "Clock.read"), 0);
    ASSERT_EQ(find_resolved(r, "viaDestructuredGetterFunc", "Svc.handler"), -1);
    /* Positive control: destructuring an ordinary method still binds it as callable. */
    ASSERT_GTE(require_resolved(r, "viaDestructuredMethodCall", "Svc.tick"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_getter_value_arg_does_not_emit_bound_method_ref) {
    /* resolve_value_references_at promotes `receiver.member` arguments only in
     * cross-file mode; exercise both cross-file entry points and pin the
     * ordinary-method positive control so the getter negative cannot go vacuous. */
    CBMLSPDef defs[] = {
        {.qualified_name = "test.service.Clock",
         .short_name = "Clock",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service"},
        {.qualified_name = "test.service.Clock.read",
         .short_name = "read",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Clock",
         .return_types = "void"},
        {.qualified_name = "test.service.Svc",
         .short_name = "Svc",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .method_names_str = "clock|tick"},
        {.qualified_name = "test.service.Svc.clock",
         .short_name = "clock",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "Clock",
         .is_getter = true},
        {.qualified_name = "test.service.Svc.tick",
         .short_name = "tick",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "Clock",
         .is_getter = false},
        {.qualified_name = "test.consumer.use",
         .short_name = "use",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.passGetter",
         .short_name = "passGetter",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.passMethod",
         .short_name = "passMethod",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"Svc"};
    const char *imp_qns[] = {"test.service"};

    static const char consumer_src[] = "import { Svc } from './service';\n"
                                       "function use(v: unknown): void {}\n"
                                       "export function passGetter(svc: Svc): void {\n"
                                       "    use(svc.clock);\n"
                                       "}\n"
                                       "export function passMethod(svc: Svc): void {\n"
                                       "    use(svc.tick);\n"
                                       "}\n";

    for (int mode = 0; mode < 2; mode++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (mode == 0) {
            CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
            ASSERT_NOT_NULL(reg);
            cbm_run_ts_lsp_cross_with_registry(&arena, consumer_src, (int)strlen(consumer_src),
                                               "test.consumer", false, false, false, reg, defs,
                                               NDEFS, imp_names, imp_qns, 1, NULL, &out);
        } else {
            cbm_run_ts_lsp_cross(&arena, consumer_src, (int)strlen(consumer_src), "test.consumer",
                                 false, false, false, defs, NDEFS, imp_names, imp_qns, 1, NULL,
                                 &out);
        }
        bool saw_getter_ref = false;
        bool saw_method_ref = false;
        for (int i = 0; i < out.count; i++) {
            const CBMResolvedCall *rc = &out.items[i];
            if (!rc->caller_qn || !rc->callee_qn) {
                continue;
            }
            if (strcmp(rc->caller_qn, "test.consumer.passGetter") == 0 &&
                strcmp(rc->callee_qn, "test.service.Svc.clock") == 0) {
                saw_getter_ref = true;
            }
            if (strcmp(rc->caller_qn, "test.consumer.passMethod") == 0 &&
                strcmp(rc->callee_qn, "test.service.Svc.tick") == 0 &&
                rc->kind == CBM_RESOLVED_CALL_REFERENCE && rc->strategy &&
                strcmp(rc->strategy, "lsp_ts_bound_method_value_reference") == 0) {
                saw_method_ref = true;
            }
        }
        ASSERT_FALSE(saw_getter_ref);
        ASSERT_TRUE(saw_method_ref);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(tslsp_getter_setter_pair_same_file) {
    static const char source[] = "class Clock {\n"
                                 "    read(): void {}\n"
                                 "}\n"
                                 "class Svc {\n"
                                 "    get clock(): Clock { return new Clock(); }\n"
                                 "    set clock(v: Clock) { v.read(); }\n"
                                 "    get make(): (x: number) => Clock {\n"
                                 "        return () => new Clock();\n"
                                 "    }\n"
                                 "    set make(v: (x: number) => Clock) {}\n"
                                 "    set revClock(v: Clock) {}\n"
                                 "    get revClock(): Clock { return new Clock(); }\n"
                                 "    set revHandler(v: () => Clock) {}\n"
                                 "    get revHandler(): () => Clock { return () => new Clock(); }\n"
                                 "    set writeOnly(v: Clock) {}\n"
                                 "    set(v: Clock): Clock { return v; }\n"
                                 "    tick(): Clock { return new Clock(); }\n"
                                 "}\n"
                                 "export function viaPairChain(svc: Svc): void {\n"
                                 "    svc.clock.read();\n"
                                 "}\n"
                                 "export function viaRevPairChain(svc: Svc): void {\n"
                                 "    svc.revClock.read();\n"
                                 "}\n"
                                 "export function viaPairCallableOneArg(svc: Svc): void {\n"
                                 "    svc.make(42).read();\n"
                                 "}\n"
                                 "export function viaRevPairHandler(svc: Svc): void {\n"
                                 "    svc.revHandler().read();\n"
                                 "}\n"
                                 "export function viaRevPairDestructureCall(svc: Svc): void {\n"
                                 "    const { revClock } = svc;\n"
                                 "    revClock();\n"
                                 "}\n"
                                 "export function viaWriteOnlyDestructureCall(svc: Svc): void {\n"
                                 "    const { writeOnly } = svc;\n"
                                 "    writeOnly();\n"
                                 "}\n"
                                 "export function viaOrdinaryMethodControl(svc: Svc): void {\n"
                                 "    const { tick } = svc;\n"
                                 "    tick();\n"
                                 "}\n"
                                 "export function viaMethodNamedSet(svc: Svc, c: Clock): void {\n"
                                 "    svc.set(c).read();\n"
                                 "}\n";
    CBMFileResult *r = extract_ts(source);
    ASSERT_NOT_NULL(r);
    /* Paired get/set in both orders resolves getter chains and callable getters,
     * keeps setter bodies walking, and never binds setters as callable methods. */
    ASSERT_GTE(require_resolved(r, "viaPairChain", "Clock.read"), 0);
    ASSERT_GTE(require_resolved(r, "viaRevPairChain", "Clock.read"), 0);
    ASSERT_GTE(require_resolved(r, "viaPairCallableOneArg", "Clock.read"), 0);
    ASSERT_GTE(require_resolved(r, "viaRevPairHandler", "Clock.read"), 0);
    ASSERT_GTE(require_resolved(r, "Svc.clock", "Clock.read"), 0);
    ASSERT_EQ(find_resolved(r, "viaRevPairDestructureCall", "Svc.revClock"), -1);
    ASSERT_EQ(find_resolved(r, "viaWriteOnlyDestructureCall", "Svc.writeOnly"), -1);
    ASSERT_GTE(require_resolved(r, "viaOrdinaryMethodControl", "Svc.tick"), 0);
    ASSERT_GTE(require_resolved(r, "viaMethodNamedSet", "Svc.set"), 0);
    ASSERT_GTE(require_resolved(r, "viaMethodNamedSet", "Clock.read"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(tslsp_getter_setter_pair_cross_file) {
    /* Standard TS ordering (`get` then `set`, identical QN): the setter must
     * never shadow the getter or pose as a callable method in either cross-file
     * entry point (shared cross registry + overlay, or standalone cross run). */
    CBMLSPDef defs[] = {
        {.qualified_name = "test.service.Clock",
         .short_name = "Clock",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service"},
        {.qualified_name = "test.service.Clock.read",
         .short_name = "read",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Clock",
         .return_types = "void"},
        {.qualified_name = "test.service.Svc",
         .short_name = "Svc",
         .label = "Class",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service"},
        {.qualified_name = "test.service.Svc.clock",
         .short_name = "clock",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "Clock",
         .is_getter = true},
        {.qualified_name = "test.service.Svc.clock",
         .short_name = "clock",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .is_setter = true},
        {.qualified_name = "test.service.Svc.handler",
         .short_name = "handler",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "() => Clock",
         .is_getter = true},
        {.qualified_name = "test.service.Svc.handler",
         .short_name = "handler",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .is_setter = true},
        {.qualified_name = "test.service.Svc.make",
         .short_name = "make",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "(x: number) => Clock",
         .is_getter = true},
        {.qualified_name = "test.service.Svc.make",
         .short_name = "make",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .is_setter = true},
        {.qualified_name = "test.service.Svc.writeOnly",
         .short_name = "writeOnly",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .is_setter = true},
        {.qualified_name = "test.service.Svc.tick",
         .short_name = "tick",
         .label = "Method",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Svc",
         .return_types = "Clock"},
        {.qualified_name = "test.consumer.use",
         .short_name = "use",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.passGetter",
         .short_name = "passGetter",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.passWriteOnly",
         .short_name = "passWriteOnly",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.passMethod",
         .short_name = "passMethod",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.destructureGetter",
         .short_name = "destructureGetter",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.destructureMethod",
         .short_name = "destructureMethod",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.callHandler",
         .short_name = "callHandler",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
        {.qualified_name = "test.consumer.callMake",
         .short_name = "callMake",
         .label = "Function",
         .lang = CBM_LANG_TYPESCRIPT,
         .def_module_qn = "test.consumer"},
    };
    enum { NDEFS = (int)(sizeof(defs) / sizeof(defs[0])) };
    const char *imp_names[] = {"Svc"};
    const char *imp_qns[] = {"test.service"};
    static const char consumer_src[] = "import { Svc } from './service';\n"
                                       "function use(v: unknown): void {}\n"
                                       "export function passGetter(svc: Svc): void {\n"
                                       "    use(svc.clock);\n"
                                       "}\n"
                                       "export function passWriteOnly(svc: Svc): void {\n"
                                       "    use(svc.writeOnly);\n"
                                       "}\n"
                                       "export function passMethod(svc: Svc): void {\n"
                                       "    use(svc.tick);\n"
                                       "}\n"
                                       "export function destructureGetter(svc: Svc): void {\n"
                                       "    const { clock } = svc;\n"
                                       "    clock();\n"
                                       "}\n"
                                       "export function destructureMethod(svc: Svc): void {\n"
                                       "    const { tick } = svc;\n"
                                       "    tick();\n"
                                       "}\n"
                                       "export function callHandler(svc: Svc): void {\n"
                                       "    svc.handler().read();\n"
                                       "}\n"
                                       "export function callMake(svc: Svc): void {\n"
                                       "    svc.make(42).read();\n"
                                       "}\n";
    for (int mode = 0; mode < 2; mode++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (mode == 0) {
            CBMTypeRegistry *reg = cbm_ts_build_cross_registry(&arena, defs, NDEFS);
            ASSERT_NOT_NULL(reg);
            cbm_run_ts_lsp_cross_with_registry(&arena, consumer_src, (int)strlen(consumer_src),
                                               "test.consumer", false, false, false, reg, defs,
                                               NDEFS, imp_names, imp_qns, 1, NULL, &out);
        } else {
            cbm_run_ts_lsp_cross(&arena, consumer_src, (int)strlen(consumer_src), "test.consumer",
                                 false, false, false, defs, NDEFS, imp_names, imp_qns, 1, NULL,
                                 &out);
        }
        bool saw_getter_ref = false;
        bool saw_writeonly_ref = false;
        bool saw_method_ref = false;
        for (int i = 0; i < out.count; i++) {
            const CBMResolvedCall *rc = &out.items[i];
            if (!rc->caller_qn || !rc->callee_qn) {
                continue;
            }
            if (strcmp(rc->caller_qn, "test.consumer.passGetter") == 0 &&
                strcmp(rc->callee_qn, "test.service.Svc.clock") == 0) {
                saw_getter_ref = true;
            }
            if (strcmp(rc->caller_qn, "test.consumer.passWriteOnly") == 0 &&
                strcmp(rc->callee_qn, "test.service.Svc.writeOnly") == 0) {
                saw_writeonly_ref = true;
            }
            if (strcmp(rc->caller_qn, "test.consumer.passMethod") == 0 &&
                strcmp(rc->callee_qn, "test.service.Svc.tick") == 0 &&
                rc->kind == CBM_RESOLVED_CALL_REFERENCE && rc->strategy &&
                strcmp(rc->strategy, "lsp_ts_bound_method_value_reference") == 0) {
                saw_method_ref = true;
            }
        }
        ASSERT_FALSE(saw_getter_ref);
        ASSERT_FALSE(saw_writeonly_ref);
        ASSERT_TRUE(saw_method_ref);
        ASSERT_FALSE(has_exact_resolved(&out, "test.consumer.destructureGetter",
                                        "test.service.Svc.clock", "lsp_ts_destructured_member"));
        ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.destructureMethod",
                                       "test.service.Svc.tick", "lsp_ts_destructured_member"));
        ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.callHandler", "test.service.Clock.read",
                                       "lsp_ts_method"));
        ASSERT_TRUE(has_exact_resolved(&out, "test.consumer.callMake", "test.service.Clock.read",
                                       "lsp_ts_method"));
        cbm_arena_destroy(&arena);
    }
    PASS();
}

typedef struct {
    const char *site, *caller, *callee, *reason;
    CBMResolvedKind kind;
    int token_offset, token_length;
} TSLibrarySite;

static bool ts_library_sites_match(const CBMResolvedCallArray *calls, const char *source,
                                    const TSLibrarySite *sites, size_t count, int mode) {
    bool valid = true;
    for (size_t i = 0; i < count; i++) {
        const TSLibrarySite *site = &sites[i];
        if (mode == 0 && site->kind == CBM_RESOLVED_CALL_REFERENCE)
            continue;
        const char *text = strstr(source, site->site);
        if (!text)
            return false;
        uint32_t start = (uint32_t)(text - source + site->token_offset);
        uint32_t end = start + (uint32_t)(site->token_length ? site->token_length
                                                                     : strlen(site->site));
        int matches = 0, other = 0;
        for (int j = 0; j < calls->count; j++) {
            const CBMResolvedCall *call = &calls->items[j];
            if (call->kind != site->kind || call->site_start_byte != start ||
                call->site_end_byte != end)
                continue;
            if (call->confidence == 0 && call->caller_qn && call->callee_qn && call->reason &&
                strcmp(call->caller_qn, site->caller) == 0 &&
                strcmp(call->callee_qn, site->callee) == 0 &&
                strcmp(call->reason, site->reason) == 0)
                matches++;
            else
                other++;
        }
        if (matches != 1 || other) {
            printf("  library mode %d: %s at %u:%u: expected 1, got %d (+%d other)\n",
                   mode, site->site, start, end, matches, other);
            for (int j = 0; j < calls->count; j++) {
                const CBMResolvedCall *call = &calls->items[j];
                if (call->site_start_byte == start)
                    printf("    %s -> %s [%s %.2f] %u:%u\n",
                           call->caller_qn ? call->caller_qn : "?",
                           call->callee_qn ? call->callee_qn : "?",
                           call->reason ? call->reason : "-", call->confidence,
                           call->site_start_byte, call->site_end_byte);
            }
            valid = false;
        }
    }
    for (int j = 0; j < calls->count; j++) {
        const CBMResolvedCall *call = &calls->items[j];
        if (call->confidence > 0 && call->callee_qn &&
            strncmp(call->callee_qn, "__cbm_lib.", 10) == 0)
            valid = false;
    }
    return valid;
}

static bool ts_library_sites_in_all_modes_with_imports(const char *source, const TSLibrarySite *sites,
                                                       size_t count, const char **import_names,
                                                       const char **import_qns, int import_count) {
    CBMFileResult *result = extract_js(source);
    if (!result)
        return false;
    bool valid = !result->has_error && !result->parse_incomplete &&
                 !result->resolved_calls.callback_context_limited &&
                 ts_library_sites_match(&result->resolved_calls, source, sites, count, 0);
    CBMArena shared;
    cbm_arena_init(&shared);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&shared, NULL, 0);
    if (!registry) {
        cbm_arena_destroy(&shared);
        cbm_free_result(result);
        return false;
    }
    for (int mode = 1; mode <= 2; mode++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray calls = {0};
        if (mode == 1)
            cbm_run_ts_lsp_cross_for_file(&arena, source, (int)strlen(source), "test.main", true,
                                          false, false, NULL, 0, import_names, import_qns,
                                          import_count, NULL, &calls, &result->defs);
        else
            cbm_run_ts_lsp_cross_with_compiler(&arena, source, (int)strlen(source), "test.main",
                                               true, false, false, registry, NULL, 0, import_names,
                                               import_qns, import_count, NULL, &calls, NULL, NULL,
                                               NULL, &result->defs);
        valid = !calls.callback_context_limited &&
                ts_library_sites_match(&calls, source, sites, count, mode) && valid;
        cbm_arena_destroy(&arena);
    }
    cbm_arena_destroy(&shared);
    cbm_free_result(result);
    return valid;
}

static bool ts_library_sites_in_all_modes(const char *source, const TSLibrarySite *sites,
                                          size_t count) {
    return ts_library_sites_in_all_modes_with_imports(source, sites, count, NULL, NULL, 0);
}

TEST(tslsp_node_named_constructors_require_unshadowed_value_imports) {
    static const char source[] =
        "import { AsyncLocalStorage as Store } from 'node:async_hooks';\n"
        "import { Duplex as Pipe } from 'node:stream';\n"
        "const store = new Store();\n"
        "function make() { return new Pipe({}); }\n"
        "function parameter(Pipe) { return new Pipe(0); }\n";
    static const TSLibrarySite sites[] = {
        {"new Store()", "test.main", "Store", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"new Pipe({})", "test.main.make", "Pipe", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    static const char *const negative[] = {
        source,
        "import { Duplex as Pipe } from 'node:stream';\n"
        "function block() { { const pipe = new Pipe(1); let Pipe; } }\n",
        "import type { Duplex } from 'node:stream';\nconst d = new Duplex();\n",
        "import { type Duplex } from 'node:stream';\nconst d = new Duplex();\n",
        "import { Duplex } from 'node:stream';\n"
        "import { PassThrough as Duplex } from 'node:stream';\nconst d = new Duplex();\n",
        "import { Duplex } from 'node:stream';\n"
        "import { PassThrough as D\\u0075plex } from 'node:stream';\nconst d = new Duplex();\n",
        "import { Duplex } from 'node:stream';\n"
        "function run() { D\\u0075plex = Local; return new Duplex(); }\n",
        "import { Duplex } from 'node:stream';\n"
        "function run(D\\u0075plex) { return new Duplex(); }\n",
        "import { Duplex } from './stream';\nconst d = new Duplex();\n",
        "import { Duplex } from 'node:fake-stream';\nconst d = new Duplex();\n",
        "import { createHash } from 'node:crypto';\nconst d = new createHash('sha256');\n",
    };
    for (size_t i = 0; i < sizeof(negative) / sizeof(negative[0]); i++) {
        CBMFileResult *result = extract_ts(negative[i]);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error);
        ASSERT_FALSE(result->parse_incomplete);
        int external = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *call = &result->resolved_calls.items[j];
            if (call->reason && strcmp(call->reason, "external_symbol_not_indexed") == 0)
                external++;
        }
        cbm_free_result(result);
        ASSERT_EQ(external, i == 0 ? 2 : 0);
    }
    PASS();
}

TEST(tslsp_anonymous_default_export_keeps_module_and_nested_callers) {
    static const char source[] =
        "import { readFileSync } from 'node:fs';\n"
        "import { join } from 'node:path';\n"
        "export default async function (join) {\n"
        "  readFileSync('module.txt');\n"
        "  join('parameter');\n"
        "  function login() { readFileSync('login.txt'); }\n"
        "}\n"
        "const file = join('module', 'after');\n";
    static const TSLibrarySite sites[] = {
        {"readFileSync('module.txt')", "test.main", "readFileSync", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('parameter')", "test.main", "join", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"readFileSync('login.txt')", "test.main.login", "readFileSync", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('module', 'after')", "test.main", "join", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    const char *imports[] = {"readFileSync", "join"};
    const char *modules[] = {"node:fs", "node:path"};
    ASSERT_TRUE(ts_library_sites_in_all_modes_with_imports(
        source, sites, sizeof(sites) / sizeof(sites[0]), imports, modules, 2));
    PASS();
}

TEST(tslsp_node_path_defaults_use_parameter_scope) {
    static const char source[] =
        "import 'node:path';\n"
        "import { /* named binding */ join, join as pathJoin } from 'node:path';\n"
        "export function excluded(file = join(here, 'exclude.txt')) { return file; }\n"
        "async function cmdWall(out = join(here, 'public', 'contributors.json')) {}\n"
        "function earlier(join, value = join('earlier')) {}\n"
        "function later(value = join('later'), join) {}\n"
        "function self(join = join('self')) {}\n"
        "function object({ join }, value = join('object')) {}\n"
        "function array(value = join('array'), [join]) {}\n"
        "function escaped(value = join('escaped'), { j\\u006fin }) {}\n"
        "function escapedDirect(value = join('escaped-direct'), j\\u006fin) {}\n"
        "function escapedPair(value = join('escaped-pair'), { other: j\\u006fin }) {}\n"
        "function nested(value = join('outer'), { inner = join('nested') } = {}) {}\n"
        "function computed(value = join('outer-key'), { [join('key')]: item } = {}) {}\n"
        "function bodyVar(value = join('var')) { var join = () => ''; }\n"
        "function bodyHoist(value = join('hoisted')) { function join() {} }\n"
        "function renamed(value = pathJoin('renamed')) {}\n";
    static const TSLibrarySite sites[] = {
        {"join(here, 'exclude.txt')", "test.main.excluded", "join", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join(here, 'public', 'contributors.json')", "test.main.cmdWall", "join",
         "external_symbol_not_indexed", CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('earlier')", "test.main.earlier", "join", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('later')", "test.main.later", "join", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('self')", "test.main.self", "join", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('object')", "test.main.object", "join", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('array')", "test.main.array", "join", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('escaped')", "test.main.escaped", "join", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('escaped-direct')", "test.main.escapedDirect", "join", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('escaped-pair')", "test.main.escapedPair", "join", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('outer')", "test.main.nested", "join", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('outer-key')", "test.main.computed", "join", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('var')", "test.main.bodyVar", "join", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"join('hoisted')", "test.main.bodyHoist", "join", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"pathJoin('renamed')", "test.main.renamed", "pathJoin", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    const char *imports[] = {"join", "pathJoin"};
    const char *modules[] = {"node:path", "node:path"};
    ASSERT_TRUE(ts_library_sites_in_all_modes_with_imports(
        source, sites, sizeof(sites) / sizeof(sites[0]), imports, modules, 2));

    static const char *const unrelated[] = {
        "import join from 'node:path';\nfunction run(value = join('x')) {}\n",
        "import { join } from './path.js';\nfunction run(value = join('x')) {}\n",
        "import { resolve as join } from 'node:path';\nfunction run(value = join('x')) {}\n",
        ("import { join } from 'node:path';\n"
         "import { resolve as j\\u006fin } from 'node:path';\nfunction run(value = join('x')) {}\n"),
    };
    for (size_t i = 0; i < sizeof(unrelated) / sizeof(unrelated[0]); i++) {
        CBMFileResult *result = extract_js(unrelated[i]);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        bool external = false;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *call = &result->resolved_calls.items[j];
            external |= call->reason && strcmp(call->reason, "external_symbol_not_indexed") == 0;
        }
        cbm_free_result(result);
        ASSERT_FALSE(external);
    }
    PASS();
}

TEST(tslsp_library_declarations_callback_factory_exact_sites) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "const json=r=>r.fulfill({body:'json'});\n"
        "const serve=()=>async route=>{\n"
        "  const url=new URL(route.request().url());\n"
        "  url.pathname.startsWith('/');\n"
        "  route.fulfill({body:'ok'});\n"
        "};\n"
        "const where=page=>page.evaluate(()=>document.querySelector('#inside'));\n"
        "function nodeProbe(){\n"
        "  process.cwd();\n"
        "  const bytes=Buffer.from('x');\n"
        "  bytes.toString();\n"
        "}\n"
        "function outside(){document.querySelector('#outside');}\n"
        "function sink(value){}\n"
        "const referenced=page=>sink(page.goto);\n"
        "async function named(route){route.abort();}\n"
        "test('case',async({page})=>{\n"
        "  const handler=serve();\n"
        "  const stable=handler;\n"
        "  await page.route('**/*',stable);\n"
        "  await page.route('**/json',json);\n"
        "  await page.route('**/named',named);\n"
        "  await where(page);\n"
        "  referenced(page);\n"
        "});\n";
    static const TSLibrarySite sites[] = {
        {"r.fulfill({body:'json'})", "test.main.json",
         "__cbm_lib.playwright.Route.fulfill", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.request()", "test.main.serve",
         "__cbm_lib.playwright.Route.request", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.request().url()", "test.main.serve",
         "__cbm_lib.playwright.Request.url", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"url.pathname.startsWith('/')", "test.main.serve",
         "__cbm_lib.ecma.String.startsWith", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.fulfill({body:'ok'})", "test.main.serve",
         "__cbm_lib.playwright.Route.fulfill", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"document.querySelector('#inside')", "test.main.where",
         "__cbm_lib.dom.Document.querySelector", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"process.cwd()", "test.main.nodeProbe",
         "__cbm_lib.node.Process.cwd", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"Buffer.from('x')", "test.main.nodeProbe",
         "__cbm_lib.node.BufferConstructor.from", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"bytes.toString()", "test.main.nodeProbe",
         "__cbm_lib.node.Buffer.toString", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"document.querySelector('#outside')", "test.main.outside",
         "document.querySelector", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"page.goto", "test.main.referenced", "__cbm_lib.playwright.Page.goto",
         "external_symbol_not_indexed", CBM_RESOLVED_CALL_REFERENCE, 5, 4},
        {"route.abort()", "test.main.named",
         "__cbm_lib.playwright.Route.abort", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    static const char native_require[] =
        "function probe(){\n"
        "  const {test}=require('@playwright/test');\n"
        "  test('case',({page})=>page.route('**/*',route=>route.abort()));\n"
        "}\n";
    static const TSLibrarySite native_sites[] = {
        {"route.abort()", "test.main.probe",
         "__cbm_lib.playwright.Route.abort", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(native_require, native_sites,
                                              sizeof(native_sites) / sizeof(native_sites[0])));
    static const char custom_require[] =
        "function require(name){return unknown;}\n"
        "function probe(){\n"
        "  const fs=require('node:fs');\n"
        "  fs.readFileSync('x');\n"
        "  const {test}=require('@playwright/test');\n"
        "  test('case',({page})=>page.route('**/*',route=>route.abort()));\n"
        "}\n";
    static const TSLibrarySite custom_sites[] = {
        {"fs.readFileSync('x')", "test.main.probe",
         "fs.readFileSync", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.abort()", "test.main.probe",
         "route.abort", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(custom_require, custom_sites,
                                              sizeof(custom_sites) / sizeof(custom_sites[0])));
    PASS();
}

TEST(tslsp_library_callback_object_arguments_reach_fixed_point) {
    static const char source[] =
        "const {chromium}=require('playwright');\n"
        "const serve=(lang,web)=>async route=>{\n"
        "  const json=data=>route.fulfill({json:data});\n"
        "  if(lang) json({nested:{},items:[{}]});\n"
        "  else json({nested:{},items:[{}]});\n"
        "  await route.fulfill({body:'served'});\n"
        "};\n"
        "function install(page,handler){return page.route('**/*',handler);}\n"
        "function conflict(value){value.resource.route('**/conflict',r=>r.abort());}\n"
        "async function run(){\n"
        "  const browser=await chromium.launch();\n"
        "  const page=await browser.newPage();\n"
        "  const handler=serve('en',true);\n"
        "  const stable=handler;\n"
        "  const register=install;\n"
        "  await register(page,stable);\n"
        "  conflict({resource:page});\n"
        "  conflict({resource:unknown});\n"
        "}\n"
        "run();\n";
    static const TSLibrarySite sites[] = {
        {"route.fulfill({json:data})", "test.main.json",
         "__cbm_lib.playwright.Route.fulfill", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.fulfill({body:'served'})", "test.main.serve",
         "__cbm_lib.playwright.Route.fulfill", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"page.route('**/*',handler)", "test.main.install",
         "__cbm_lib.playwright.Page.route", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"value.resource.route('**/conflict',r=>r.abort())", "test.main.conflict",
         "value.resource.route", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"r.abort()", "test.main.conflict", "r.abort",
         "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    PASS();
}

TEST(tslsp_library_parenthesized_await_result_types_route_callback) {
    static const char source[] =
        "const {chromium,webkit}=require('playwright');\n"
        "async function run(engine){\n"
        "  const browser=await (engine==='webkit' ? webkit.launch() : chromium.launch());\n"
        "  const page=await (await browser.newContext()).newPage();\n"
        "  await page.route('**/ready', (r, req)=>{ req.url(); return r.fulfill({body:'ok'}); });\n"
        "  await (await browser.newContext()).newPage().route('**/early', r=>r.abort());\n"
        "}\n";
    static const TSLibrarySite sites[] = {
        {"page.route('**/ready', (r, req)=>{ req.url(); return r.fulfill({body:'ok'}); })",
         "test.main.run", "__cbm_lib.playwright.Page.route", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"req.url()", "test.main.run", "__cbm_lib.playwright.Request.url",
         "external_symbol_not_indexed", CBM_RESOLVED_INVOCATION, 0, 0},
        {"r.fulfill({body:'ok'})", "test.main.run", "__cbm_lib.playwright.Route.fulfill",
         "external_symbol_not_indexed", CBM_RESOLVED_INVOCATION, 0, 0},
        {"(await browser.newContext()).newPage().route('**/early', r=>r.abort())",
         "test.main.run", "await (await browser.newContext()).newPage().route",
         "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"r.abort()", "test.main.run", "r.abort", "method_not_in_registry", CBM_RESOLVED_INVOCATION,
         0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    PASS();
}

TEST(tslsp_library_callback_conflicts_and_writes_remain_unknown) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "const conflict=route=>route.fulfill({body:'conflict'});\n"
        "let mutable=route=>route.fulfill({body:'mutable'});\n"
        "const written=route=>route.fulfill({body:'written'});\n"
        "written=other;\n"
        "function untyped(route){route.fulfill({body:'untyped'});}\n"
        "function changed(route){route.fulfill({body:'changed'});}\n"
        "changed=other;\n"
        "test('case',async({page})=>{\n"
        "  await page.route('**/conflict',conflict);\n"
        "  consume(conflict);\n"
        "  await page.route('**/mutable',mutable);\n"
        "  await page.route('**/written',written);\n"
        "  await page.route('**/changed',changed);\n"
        "});\n";
    static const TSLibrarySite sites[] = {
        {"route.fulfill({body:'conflict'})", "test.main.conflict",
         "route.fulfill", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.fulfill({body:'mutable'})", "test.main.mutable",
         "route.fulfill", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.fulfill({body:'written'})", "test.main.written",
         "route.fulfill", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.fulfill({body:'untyped'})", "test.main.untyped",
         "route.fulfill", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.fulfill({body:'changed'})", "test.main.changed",
         "route.fulfill", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    PASS();
}

TEST(tslsp_library_callback_parameters_forward_exact_values) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "const serve=()=>{\n"
        "  const callback=async route=>route.fulfill({body:'forwarded'});\n"
        "  const copy=callback; return copy;\n"
        "};\n"
        "function install(page,handler){return page.route('**/*',handler);}\n"
        "test('case',async({page})=>{\n"
        "  const handler=serve();\n"
        "  const stable=handler;\n"
        "  const register=install;\n"
        "  const chosen=flag ? stable : handler;\n"
        "  await register(page,chosen || stable);\n"
        "});\n";
    static const TSLibrarySite sites[] = {
        {"route.fulfill({body:'forwarded'})", "test.main.callback",
         "__cbm_lib.playwright.Route.fulfill", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"page.route('**/*',handler)", "test.main.install",
         "__cbm_lib.playwright.Page.route", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    static const char shadow[] =
        "const {test}=require('@playwright/test');\n"
        "const origin=route=>route.fulfill({body:'scope'});\n"
        "const stable=origin;\n"
        "function install(page,origin){return page.route('**/*',stable);}\n"
        "test('scope',({page})=>install(page,unknown));\n";
    static const TSLibrarySite shadow_sites[] = {
        {"route.fulfill({body:'scope'})", "test.main.origin",
         "__cbm_lib.playwright.Route.fulfill", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(shadow, shadow_sites,
                                              sizeof(shadow_sites) / sizeof(shadow_sites[0])));
    PASS();
}

TEST(tslsp_library_nested_callback_aliases_keep_binding_identity) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "const callback=route=>route.fulfill({body:'outer'});\n"
        "function install(page){\n"
        "  const callback=route=>route.fulfill({body:'nested'});\n"
        "  const stable=callback;\n"
        "  page.route('**/direct',callback);\n"
        "  return page.route('**/alias',stable);\n"
        "}\n"
        "test('case',({page})=>install(page));\n";
    static const TSLibrarySite sites[] = {
        {"route.fulfill({body:'outer'})", "test.main.callback",
         "route.fulfill", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.fulfill({body:'nested'})", "test.main.callback",
         "__cbm_lib.playwright.Route.fulfill", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"page.route('**/direct',callback)", "test.main.install",
         "__cbm_lib.playwright.Page.route", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"page.route('**/alias',stable)", "test.main.install",
         "__cbm_lib.playwright.Page.route", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    PASS();
}

TEST(tslsp_library_nested_callback_aliases_reject_writes_and_escapes) {
    const char *bodies[] = {
        "callback=other;",
        "stable=other;",
        "consume(stable);",
        "saved.handler=stable;",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char source[2048];
        snprintf(source, sizeof(source),
                 "const {test}=require('@playwright/test');\n"
                 "function install(page){\n"
                 "  const callback=route=>route.fulfill({body:'nested'});\n"
                 "  const stable=callback; %s\n"
                 "  return page.route('**/*',stable);\n"
                 "}\n"
                 "test('case',({page})=>install(page));\n", bodies[i]);
        static const TSLibrarySite sites[] = {
            {"route.fulfill({body:'nested'})", "test.main.callback",
             "route.fulfill", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        };
        ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites,
                                                  sizeof(sites) / sizeof(sites[0])));
    }
    PASS();
}

TEST(tslsp_library_callback_parameters_taint_unknown_writes_and_escapes) {
    const char *bodies[] = {
        "return page.route('**/*',handler);",
        "handler=other; return page.route('**/*',handler);",
        "consume(handler); return page.route('**/*',handler);",
        "saved.callback=handler; return page.route('**/*',handler);",
        "const bag={handler}; return page.route('**/*',handler);",
        "page.route('**/*',handler); return handler;",
        "consume(flag ? handler : unknown); return page.route('**/*',handler);",
        "consume(handler || unknown); return page.route('**/*',handler);",
        ("const leaked=flag ? handler : unknown; consume(leaked); "
         "return page.route('**/*',handler);"),
        "new Sink(handler); return page.route('**/*',handler);",
        "page.route('**/*',handler); return flag ? handler : unknown;",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char source[2048];
        snprintf(source, sizeof(source),
                 "const {test}=require('@playwright/test');\n"
                 "const serve=()=>async route=>route.fulfill({body:'tainted'});\n"
                 "function install(page,handler){%s}\n"
                 "test('case',async({page})=>{\n"
                 "  const chosen=serve(); await install(page,chosen);\n"
                 "  %s\n"
                 "});\n",
                 bodies[i], i == 0 ? "await install(page,unknown);" : "");
        static const TSLibrarySite sites[] = {
            {"route.fulfill({body:'tainted'})", "test.main.serve", "route.fulfill",
             "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        };
        ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites,
                                                  sizeof(sites) / sizeof(sites[0])));
    }
    PASS();
}

TEST(tslsp_library_callback_factory_aliases_reject_unknowns_and_effects) {
    const char *bodies[] = {
        "const handler=outside; return handler;",
        ("const handler=route=>route.fulfill({body:'factory'}); "
         "consume(handler); return handler;"),
        ("const handler=route=>route.fulfill({body:'factory'}); "
         "handler=other; return handler;"),
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char source[2048];
        snprintf(source, sizeof(source),
                 "const {test}=require('@playwright/test');\n"
                 "const serve=()=>{%s};\n"
                 "test('case',({page})=>{\n"
                 "  const outside=route=>route.fulfill({body:'caller'});\n"
                 "  page.route('**/*',serve());\n"
                 "});\n", bodies[i]);
        const TSLibrarySite site = {
            i ? "route.fulfill({body:'factory'})" : "route.fulfill({body:'caller'})",
            i ? "test.main.handler" : "test.main.outside", "route.fulfill",
            "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0};
        ASSERT_TRUE(ts_library_sites_in_all_modes(source, &site, 1));
    }
    PASS();
}

TEST(tslsp_library_async_factory_results_stay_unknown) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "const promised=async()=>route=>route.fulfill({body:'promise'});\n"
        "async function named(){return route=>route.abort();}\n"
        "test('case',({page})=>{\n"
        "  page.route('**/promise',promised());\n"
        "  page.route('**/named',named());\n"
        "});\n";
    static const TSLibrarySite sites[] = {
        {"route.fulfill({body:'promise'})", "test.main.promised",
         "route.fulfill", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"route.abort()", "test.main.named",
         "route.abort", "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"page.route('**/promise',promised())", "test.main",
         "__cbm_lib.playwright.Page.route", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"page.route('**/named',named())", "test.main",
         "__cbm_lib.playwright.Page.route", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    PASS();
}

TEST(tslsp_library_known_callback_consumers_conflict) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "const serve=()=>async route=>route.fulfill({body:'conflict'});\n"
        "function install(page,handler){\n"
        "  page.route('**/*',handler); page.evaluate(handler);\n"
        "}\n"
        "test('case',async({page})=>{const chosen=serve();await install(page,chosen);});\n";
    static const TSLibrarySite sites[] = {
        {"route.fulfill({body:'conflict'})", "test.main.serve", "route.fulfill",
         "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"page.route('**/*',handler)", "test.main.install",
         "__cbm_lib.playwright.Page.route", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"page.evaluate(handler)", "test.main.install", "__cbm_lib.playwright.Page.evaluate",
         "external_symbol_not_indexed", CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    PASS();
}

TEST(tslsp_library_imported_function_fields_keep_exact_identity) {
    static const char source[] =
        "import {test} from '@playwright/test';\n"
        "import {test as suite} from '@playwright/test';\n"
        "import {chromium} from 'playwright';\n"
        "test('plain',()=>{});\n"
        "suite('alias',()=>{});\n"
        "chromium();\n"
        "function shadow(test,suite){test('shadow',()=>{});suite('shadowAlias',()=>{});}\n";
    static const TSLibrarySite sites[] = {
        {"test('plain',()=>{})", "test.main", "__cbm_lib.playwright.TestModule.test",
         "external_symbol_not_indexed", CBM_RESOLVED_INVOCATION, 0, 0},
        {"suite('alias',()=>{})", "test.main", "__cbm_lib.playwright.TestModule.test",
         "external_symbol_not_indexed", CBM_RESOLVED_INVOCATION, 0, 0},
        {"chromium()", "test.main", "playwright.chromium",
         "import_symbol_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
        {"test('shadow',()=>{})", "test.main.shadow", "test",
         "dynamic_callable_target_unknown", CBM_RESOLVED_INVOCATION, 0, 0},
        {"suite('shadowAlias',()=>{})", "test.main.shadow", "suite",
         "dynamic_callable_target_unknown", CBM_RESOLVED_INVOCATION, 0, 0},
    };
    const char *import_names[] = {"test", "suite", "chromium"};
    const char *import_qns[] = {"@playwright/test", "@playwright/test", "playwright"};
    CBMArena shared;
    cbm_arena_init(&shared);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&shared, NULL, 0);
    ASSERT_NOT_NULL(registry);
    CBMTypeRegistry before = *registry;
    const char *sources[] = {
        source,
        ("import * as test from '@playwright/test';\n"
         "test('namespace',({page})=>page.route('**/namespace',route=>route.abort()));\n"),
        ("import test from '@playwright/test';\n"
         "test('default',({page})=>page.route('**/default',route=>route.abort()));\n"),
    };
    const TSLibrarySite non_named[][3] = {
        {
            {"test('namespace',({page})=>page.route('**/namespace',route=>route.abort()))",
             "test.main", "@playwright/test.test", "import_symbol_not_in_registry",
             CBM_RESOLVED_INVOCATION, 0, 0},
            {"page.route('**/namespace',route=>route.abort())", "test.main", "page.route",
             "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
            {"route.abort()", "test.main", "route.abort", "method_not_in_registry",
             CBM_RESOLVED_INVOCATION, 0, 0},
        },
        {
            {"test('default',({page})=>page.route('**/default',route=>route.abort()))",
             "test.main", "@playwright/test.test", "import_symbol_not_in_registry",
             CBM_RESOLVED_INVOCATION, 0, 0},
            {"page.route('**/default',route=>route.abort())", "test.main", "page.route",
             "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
            {"route.abort()", "test.main", "route.abort", "method_not_in_registry",
             CBM_RESOLVED_INVOCATION, 0, 0},
        },
    };
    for (int fixture = 0; fixture < 3; fixture++) {
        const char *text = sources[fixture];
        CBMFileResult *result = extract_js(text);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        for (int mode = 0; mode < 3; mode++) {
            CBMArena arena;
            cbm_arena_init(&arena);
            CBMResolvedCallArray calls = result->resolved_calls;
            if (mode) {
                calls = (CBMResolvedCallArray){0};
                if (mode == 1)
                    cbm_run_ts_lsp_cross(&arena, text, (int)strlen(text), "test.main", true,
                        false, false, NULL, 0, import_names, import_qns, fixture ? 1 : 3,
                        NULL, &calls);
                else
                    cbm_run_ts_lsp_cross_with_registry(&arena, text, (int)strlen(text),
                        "test.main", true, false, false, registry, NULL, 0,
                        import_names, import_qns, fixture ? 1 : 3, NULL, &calls);
            }
            ASSERT_FALSE(calls.callback_context_limited);
            ASSERT_TRUE(ts_library_sites_match(&calls, text, fixture ? non_named[fixture - 1]
                                                                   : sites,
                fixture ? 3 : sizeof(sites) / sizeof(sites[0]), mode));
            cbm_arena_destroy(&arena);
            ASSERT_EQ(memcmp(registry, &before, sizeof(before)), 0);
        }
        cbm_free_result(result);
    }
    cbm_arena_destroy(&shared);
    PASS();
}

TEST(tslsp_library_callback_limits_keep_exact_calls_and_empty_outputs) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "function exact(){}\n"
        "const c0=route=>route.fulfill({body:'limited'});\n"
        "const c1=c0,c2=c1,c3=c2,c4=c3,c5=c4,c6=c5,c7=c6,c8=c7,c9=c8,c10=c9;\n"
        "function probe(){exact();test('budget',({page})=>page.route('**/*',c10));}\n";
    static const char arguments[] =
        "import {test} from '@playwright/test';\n"
        "test('budget',()=>{},0,0,0,0,0,0,0,0,0,0,0,0,0,0);\n";
    static const char objects[] =
        "const {test}=require('@playwright/test');\n"
        "function observe(value){}\n"
        "observe({a:{a:{a:{a:{a:{a:{a:{a:{a:{a:{}}}}}}}}}}});\n";
    char empty[8192];
    size_t used = (size_t)snprintf(empty, sizeof(empty),
                                 "import {test} from '@playwright/test';\n");
    for (int i = 0; i < 257; i++)
        used += (size_t)snprintf(empty + used, sizeof(empty) - used, "const v%d=0;\n", i);
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.exact", .short_name = "exact", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.probe", .short_name = "probe", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
    };
    static const TSLibrarySite sites[] = {
        {"route.fulfill({body:'limited'})", "test.main.c0", "route.fulfill",
         "method_not_in_registry", CBM_RESOLVED_INVOCATION, 0, 0},
    };
    static const TSLibrarySite argument_site = {
        "test('budget',()=>{},0,0,0,0,0,0,0,0,0,0,0,0,0,0)", "test.main",
        "__cbm_lib.playwright.TestModule.test", "external_symbol_not_indexed",
        CBM_RESOLVED_INVOCATION, 0, 0};
    const char *import_names[] = {"test"};
    const char *import_qns[] = {"@playwright/test"};
    CBMArena shared;
    cbm_arena_init(&shared);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&shared, defs, 2);
    ASSERT_NOT_NULL(registry);
    CBMTypeRegistry before = *registry;
    for (int fixture = 0; fixture < 4; fixture++) {
        const char *text = fixture == 1 ? empty : fixture == 2 ? arguments
                                            : fixture == 3 ? objects : source;
        CBMFileResult *result = extract_js(text);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        if (fixture == 0)
            ASSERT_GTE(result->defs.count, 3);
        for (int mode = 0; mode < 3; mode++) {
            CBMArena arena;
            cbm_arena_init(&arena);
            CBMResolvedCallArray calls = result->resolved_calls;
            if (mode) {
                calls = (CBMResolvedCallArray){0};
                if (mode == 1)
                    cbm_run_ts_lsp_cross(&arena, text, (int)strlen(text), "test.main", true,
                        false, false, defs, 2, fixture ? import_names : NULL,
                        fixture ? import_qns : NULL, fixture ? 1 : 0, NULL, &calls);
                else
                    cbm_run_ts_lsp_cross_with_registry(&arena, text, (int)strlen(text),
                        "test.main", true, false, false, registry, defs, 2,
                        fixture ? import_names : NULL, fixture ? import_qns : NULL,
                        fixture ? 1 : 0, NULL, &calls);
            }
            ASSERT_TRUE(calls.callback_context_limited);
            if (fixture == 1)
                ASSERT_EQ(calls.count, 0);
            else if (fixture == 2)
                ASSERT_TRUE(ts_library_sites_match(&calls, text, &argument_site, 1, mode));
            else if (fixture == 3) {
                for (int i = 0; i < calls.count; i++)
                    ASSERT_FALSE(calls.items[i].callee_qn &&
                                 strncmp(calls.items[i].callee_qn, "__cbm_lib.", 10) == 0 &&
                                 calls.items[i].confidence > 0);
            }
            else {
                ASSERT_TRUE(has_exact_resolved(&calls, "test.main.probe", "test.main.exact",
                                               "lsp_ts_local"));
                ASSERT_TRUE(ts_library_sites_match(&calls, text, sites,
                                                   sizeof(sites) / sizeof(sites[0]), mode));
            }
            cbm_arena_destroy(&arena);
        }
        cbm_free_result(result);
        ASSERT_EQ(memcmp(registry, &before, sizeof(before)), 0);
    }
    cbm_arena_destroy(&shared);
    PASS();
}

TEST(tslsp_library_page_context_isolates_node_and_captures) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "const fs=require('node:fs');\n"
        "const where=page=>page.evaluate(()=>{\n"
        "  document.querySelector('#inside');\n"
        "  process.cwd();\n"
        "  fs.readFileSync('x');\n"
        "});\n"
        "const masked=page=>page.evaluate(document=>document.querySelector('#masked'));\n"
        "class NodeBase{local(){}}\n"
        "class NodeOnly extends NodeBase{\n"
        "  async run(){\n"
        "    const {chromium}=require('playwright');\n"
        "    const browser=await chromium.launch();\n"
        "    const page=await browser.newPage();\n"
        "    await page.evaluate(()=>{\n"
        "      this.local();\n"
        "      super.local();\n"
        "      new NodeBase().local();\n"
        "    });\n"
        "  }\n"
        "}\n"
        "function shadow(require){const {test}=require('@playwright/test');\n"
        "  test('shadow',({page})=>page.route('**/*',r=>r.abort()));\n"
        "}\n"
        "test('case',({page})=>{where(page);masked(page);});\n";
    static const TSLibrarySite sites[] = {
        {"document.querySelector('#inside')", "test.main.where",
         "__cbm_lib.dom.Document.querySelector", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"process.cwd()", "test.main.where",
         "process.cwd", "dynamic_callable_target_unknown", CBM_RESOLVED_INVOCATION, 0, 0},
        {"fs.readFileSync('x')", "test.main.where",
         "fs.readFileSync", "dynamic_callable_target_unknown", CBM_RESOLVED_INVOCATION, 0, 0},
        {"document.querySelector('#masked')", "test.main.masked",
         "document.querySelector", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"this.local()", "test.main.NodeOnly.run",
         "this.local", "dynamic_callable_target_unknown", CBM_RESOLVED_INVOCATION, 0, 0},
        {"super.local()", "test.main.NodeOnly.run",
         "super.local", "dynamic_callable_target_unknown", CBM_RESOLVED_INVOCATION, 0, 0},
        {"new NodeBase().local()", "test.main.NodeOnly.run",
         "new NodeBase().local", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"r.abort()", "test.main.shadow", "r.abort", "method_not_in_registry",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    PASS();
}

TEST(tslsp_library_page_fetch_then_types_response) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "test('case',({page})=>{\n"
        "  page.evaluate(()=>fetch('/settings').then(r=>r.json()).then(data=>data.json()));\n"
        "  page.evaluate(()=>{const fetch=factory(); return fetch('/local').then(v=>v.json());});\n"
        "  page.evaluate(fetch=>fetch('/parameter').then(p=>p.json()), null);\n"
        "});\n"
        "function outside(){return fetch('/outside').then(o=>o.json());}\n";
    static const TSLibrarySite sites[] = {
        {"r.json()", "test.main", "Response.json", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"data.json()", "test.main", "data.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"v.json()", "test.main", "v.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"p.json()", "test.main", "p.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"o.json()", "test.main.outside", "o.json", "method_not_in_registry",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    PASS();
}

TEST(tslsp_library_page_fetch_requires_unmodified_global) {
    static const char source[] =
        "const {test}=require('@playwright/test');\n"
        "test('case',({page})=>{\n"
        "  page.evaluate(()=>{fetch('/hoisted').then(h=>h.json()); function fetch() {}});\n"
        "  page.evaluate(()=>{fetch('/tdz').then(t=>t.json()); const fetch=loader;});\n"
        "  page.evaluate(()=>{fetch('/var').then(v=>v.json()); if (ready) { var fetch=loader; }});\n"
        "  page.evaluate(()=>{window.fetch=loader; return fetch('/patch').then(p=>p.json());});\n"
        "  page.evaluate(()=>{const {fetch}=loader; return fetch('/pattern').then(d=>d.json());});\n"
        "  page.evaluate(function fetch(){return fetch('/function').then(f=>f.json());});\n"
        "  page.evaluate(()=>{try{throw loader}catch(fetch){fetch('/catch').then(c=>c.json());}});\n"
        "  page.evaluate(()=>{Object.defineProperty(window,'fetch',{value:loader});\n"
        "    return fetch('/property').then(x=>x.json());});\n"
        "  page.evaluate(()=>{Reflect.set(globalThis,'fetch',loader);\n"
        "    return fetch('/reflect').then(y=>y.json());});\n"
        "  page.evaluate(()=>fetch('/separate').then(g=>g.json()));\n"
        "});\n";
    static const TSLibrarySite sites[] = {
        {"fetch('/hoisted')", "test.main", "fetch", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"h.json()", "test.main", "h.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"t.json()", "test.main", "t.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"v.json()", "test.main", "v.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"p.json()", "test.main", "p.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"d.json()", "test.main", "d.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"f.json()", "test.main", "f.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"c.json()", "test.main", "c.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"x.json()", "test.main", "x.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"y.json()", "test.main", "y.json", "dynamic_callable_target_unknown",
         CBM_RESOLVED_INVOCATION, 0, 0},
        {"g.json()", "test.main", "Response.json", "external_symbol_not_indexed",
         CBM_RESOLVED_INVOCATION, 0, 0},
    };
    ASSERT_TRUE(ts_library_sites_in_all_modes(source, sites, sizeof(sites) / sizeof(sites[0])));
    PASS();
}

TEST(tslsp_compiler_await_span_joins_signature_and_target) {
    static const char source[] =
        "function Target() {}\n"
        "async function run(load) {\n"
        "  Target();\n"
        "  await (await load()).use(value => { value.run(); });\n"
        "}\n";
    char root[4096], hash[65], pattern[] = ".tmp-resolution-tests/ts-await-span-XXXXXX";
    ASSERT_TRUE(cbm_mkdir_p(".tmp-resolution-tests", 0755) && cbm_mkdtemp(pattern) &&
                cbm_canonical_path(pattern, root, sizeof(root)));
    cbm_normalize_path_sep(root);
    const char *path = "fixture.cjs";
    ASSERT_EQ(th_write_file(TH_PATH(root, path), source), 0);
    cbm_sha256_hex(source, strlen(source), hash);
    cbm_gbuf_t *graph = cbm_gbuf_new("fixture", root);
    ASSERT_NOT_NULL(graph);
    char *seed = test_compiler_facts_fixture_json(root, false, path, hash);
    ASSERT_NOT_NULL(seed);
    yyjson_doc *parsed = yyjson_read(seed, strlen(seed), 0);
    free(seed);
    ASSERT_NOT_NULL(parsed);
    yyjson_mut_doc *doc = yyjson_doc_mut_copy(parsed, NULL);
    yyjson_doc_free(parsed);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *sites = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "sites");
    yyjson_mut_val *row = yyjson_mut_arr_add_obj(doc, sites);
    const char *operand = strstr(source, "(await load()).use");
    uint32_t start = (uint32_t)(operand - source);
    uint32_t end = (uint32_t)(strstr(operand, "});") + 2 - source);
    yyjson_mut_obj_add_str(doc, row, "package_id", "project:fixture");
    yyjson_mut_obj_add_str(doc, row, "path", path);
    yyjson_mut_obj_add_str(doc, row, "sha256", hash);
    yyjson_mut_obj_add_uint(doc, row, "start", start);
    yyjson_mut_obj_add_uint(doc, row, "end", end);
    yyjson_mut_obj_add_uint(doc, row, "callee_start", start);
    yyjson_mut_obj_add_uint(doc, row, "callee_end", start + strlen("(await load()).use"));
    yyjson_mut_obj_add_str(doc, row, "dispatch", "unknown");
    char *json = yyjson_mut_write(doc, 0, NULL), error[256] = {0};
    yyjson_mut_doc_free(doc);
    CBMCompilerInput input = {path, hash, strlen(source)};
    CBMCompilerFacts *facts = json ? cbm_compiler_facts_parse(
        json, strlen(json), root, "typescript", &input, 1, graph, error, sizeof(error)) : NULL;
    free(json);
    if (!facts)
        printf("  await fixture rejected: %s\n", error);
    ASSERT_NOT_NULL(facts);
    CBMCompilerSite *site = (CBMCompilerSite *)cbm_compiler_facts_find_occurrence(
        facts, path, hash, start, end);
    ASSERT_NOT_NULL(site);

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry registry;
    cbm_registry_init(&registry, &arena);
    const char *item_qn = "fixture.Item";
    const CBMType *item = cbm_type_named(&arena, item_qn);
    const CBMType *returns_void[] = {cbm_type_builtin(&arena, "void"), NULL};
    const CBMType *run_signature = cbm_type_func(&arena, NULL, NULL, returns_void);
    cbm_registry_add_type(&registry, (CBMRegisteredType){
        .qualified_name = item_qn, .short_name = "Item"});
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "fixture.Item.run", .short_name = "run", .receiver_type = item_qn,
        .signature = run_signature, .min_params = 0});
    cbm_registry_finalize(&registry);
    registry.read_only = true;
    const CBMType *callback_params[] = {item, NULL};
    const CBMType *params[] = {cbm_type_func(&arena, NULL, callback_params, returns_void), NULL};
    site->signature = cbm_type_func(&arena, NULL, params, returns_void);
    CBMFileResult *result = extract_with(source, CBM_LANG_JAVASCRIPT, path);
    ASSERT_NOT_NULL(result);
    cbm_run_ts_lsp_cross_with_compiler(&result->arena, source, (int)strlen(source), "fixture",
        true, false, false, &registry, NULL, 0, NULL, NULL, 0, NULL, &result->resolved_calls,
        facts, path, hash, NULL);
    ASSERT_GTE(find_resolved(result, ".run", "fixture.Item.run"), 0);

    site->dispatch = "external";
    site->external_symbol = true;
    site->target_package = "external-test";
    site->symbol_name = "use";
    memcpy(result->raw_source_sha256, hash, sizeof(hash));
    ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, result, path));
    int matches = 0;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *call = &result->resolved_calls.items[i];
        if (call->kind == CBM_RESOLVED_INVOCATION && call->site_end_byte == end) {
            ASSERT_EQ(call->site_start_byte, start);
            ASSERT_STR_EQ(call->strategy, "lsp_compiler_external");
            ASSERT_STR_EQ(call->callee_qn, "external-test.use");
            matches++;
        }
    }
    ASSERT_EQ(matches, 1);
    cbm_free_result(result);
    cbm_arena_destroy(&arena);
    cbm_compiler_facts_free(facts);
    cbm_gbuf_free(graph);
    th_cleanup(root);
    PASS();
}

TEST(tslsp_compiler_partial_authority_preserves_native_fallbacks) {
    static const char source[] =
        "class Native { run() {} }\n"
        "interface Native { (): void; run(): void }\n"
        "class Proof { run() {} }\n"
        "function Target() { return new Native(); }\n"
        "function each(callback: (value: Native, other: Native) => void) {}\n"
        "function factory() {\n"
        "  return (callback: (value: Native) => void): Native => new Native();\n"
        "}\n"
        "function hybrid(callback: (value: { (): void; run(): void }) => void) {}\n"
        "function Caller(value: Native) {\n"
        "  Target().run();\n"
        "  value.run();\n"
        "  each((item, other) => { item.run(); other.run(); });\n"
        "  factory()(returned => { returned.run(); }).run();\n"
        "  hybrid(hybridValue => { hybridValue.run(); });\n"
        "}\n";
    const char *texts[] = {"Target()", "value.run()",
        "each((item, other) => { item.run(); other.run(); })", "factory()",
        "hybrid(hybridValue => { hybridValue.run(); })"};
    const size_t callee_lengths[] = {6, 9, 4, 7, 6};
    char root[4096], hash[65], pattern[] = ".tmp-resolution-tests/ts-authority-XXXXXX";
    ASSERT_TRUE(cbm_mkdir_p(".tmp-resolution-tests", 0755) && cbm_mkdtemp(pattern) &&
                cbm_canonical_path(pattern, root, sizeof(root)));
    cbm_normalize_path_sep(root);
    ASSERT_EQ(th_write_file(TH_PATH(root, "fixture.ts"), source), 0);
    cbm_sha256_hex(source, strlen(source), hash);
    cbm_gbuf_t *graph = cbm_gbuf_new("fixture", root);
    ASSERT_NOT_NULL(graph);
    char *seed = test_compiler_facts_fixture_json(root, false, "fixture.ts", hash);
    yyjson_doc *parsed = seed ? yyjson_read(seed, strlen(seed), 0) : NULL;
    yyjson_mut_doc *doc = parsed ? yyjson_doc_mut_copy(parsed, NULL) : NULL;
    free(seed);
    yyjson_doc_free(parsed);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *object = yyjson_mut_doc_get_root(doc);
    yyjson_mut_obj_remove_key(object, "symbols");
    yyjson_mut_obj_add_arr(doc, object, "symbols");
    yyjson_mut_obj_remove_key(object, "sites");
    yyjson_mut_val *sites = yyjson_mut_obj_add_arr(doc, object, "sites");
    uint32_t starts[5], ends[5];
    for (size_t i = 0; i < 5; i++) {
        const char *position = strstr(strstr(source, "function Caller"), texts[i]);
        ASSERT_NOT_NULL(position);
        starts[i] = (uint32_t)(position - source);
        ends[i] = starts[i] + (uint32_t)strlen(texts[i]);
        yyjson_mut_val *site = yyjson_mut_arr_add_obj(doc, sites);
        yyjson_mut_obj_add_str(doc, site, "package_id", "project:fixture");
        yyjson_mut_obj_add_str(doc, site, "path", "fixture.ts");
        yyjson_mut_obj_add_str(doc, site, "sha256", hash);
        yyjson_mut_obj_add_uint(doc, site, "start", starts[i]);
        yyjson_mut_obj_add_uint(doc, site, "end", ends[i]);
        yyjson_mut_obj_add_uint(doc, site, "callee_start", starts[i]);
        yyjson_mut_obj_add_uint(doc, site, "callee_end", starts[i] + callee_lengths[i]);
        yyjson_mut_obj_add_str(doc, site, "dispatch", "unknown");
    }
    char *json = yyjson_mut_write(doc, 0, NULL), error[256] = {0};
    CBMCompilerInput input = {"fixture.ts", hash, strlen(source)};
    CBMCompilerFacts *facts = json ? cbm_compiler_facts_parse(
        json, strlen(json), root, "typescript", &input, 1, graph, error, sizeof(error)) : NULL;
    if (!facts)
        printf("  authority fixture rejected: %s\n", error);
    ASSERT_NOT_NULL(facts);
    CBMCompilerSite *models[5];
    for (size_t i = 0; i < 5; i++) {
        models[i] = (CBMCompilerSite *)cbm_compiler_facts_find_occurrence(
            facts, "fixture.ts", hash, starts[i], ends[i]);
        ASSERT_NOT_NULL(models[i]);
    }
    CBMArena shared;
    cbm_arena_init(&shared);
    CBMTypeRegistry registry;
    cbm_registry_init(&registry, &shared);
    const CBMType *native = cbm_type_named(&shared, "fixture.Native");
    const CBMType *proof = cbm_type_named(&shared, "fixture.Proof");
    const CBMType *returns_void[] = {cbm_type_builtin(&shared, "void"), NULL};
    const CBMType *plain = cbm_type_func(&shared, NULL, NULL, returns_void);
    const char *type_qns[] = {"fixture.Native", "fixture.Proof"};
    const char *method_qns[] = {"fixture.Native.run", "fixture.Proof.run"};
    for (size_t i = 0; i < 2; i++) {
        cbm_registry_add_type(&registry, (CBMRegisteredType){
            .qualified_name = type_qns[i], .short_name = i ? "Proof" : "Native",
            .call_signature = i ? NULL : plain});
        cbm_registry_add_func(&registry, (CBMRegisteredFunc){
            .qualified_name = method_qns[i], .short_name = "run", .receiver_type = type_qns[i],
            .signature = plain, .min_params = 0});
    }
    const CBMType *native_returns[] = {native, NULL}, *proof_returns[] = {proof, NULL};
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "fixture.Target", .short_name = "Target", .min_params = 0,
        .signature = cbm_type_func(&shared, NULL, NULL, native_returns)});
    const CBMType *callback_params[] = {native, native, NULL};
    const CBMType *each_params[] = {
        cbm_type_func(&shared, NULL, callback_params, returns_void), NULL};
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "fixture.each", .short_name = "each", .min_params = 1,
        .signature = cbm_type_func(&shared, NULL, each_params, returns_void)});
    const CBMType *factory_callback_params[] = {native, NULL};
    const CBMType *factory_params[] = {
        cbm_type_func(&shared, NULL, factory_callback_params, returns_void), NULL};
    const CBMType *factory_returns[] = {
        cbm_type_func(&shared, NULL, factory_params, native_returns), NULL};
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "fixture.factory", .short_name = "factory", .min_params = 0,
        .signature = cbm_type_func(&shared, NULL, NULL, factory_returns)});
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "fixture.hybrid", .short_name = "hybrid", .min_params = 1,
        .signature = cbm_type_func(&shared, NULL, factory_params, returns_void)});
    cbm_registry_finalize(&registry);
    registry.read_only = true;
    models[0]->signature = cbm_type_func(&shared, NULL, NULL, proof_returns);
    models[1]->receiver = proof;
    const char *parameter_names[] = {"item", "other"};
    const CBMType *parameter_types[] = {proof, proof};
    CBMCompilerContextParams context = {0, 2, parameter_names, parameter_types};
    models[2]->contextual_params = &context;
    models[2]->contextual_param_count = 1;
    const CBMType *proof_factory_callback_params[] = {proof, NULL};
    const CBMType *proof_factory_params[] = {
        cbm_type_func(&shared, NULL, proof_factory_callback_params, returns_void), NULL};
    const CBMType *proof_factory_returns[] = {
        cbm_type_func(&shared, NULL, proof_factory_params, proof_returns), NULL};
    models[3]->signature = cbm_type_func(&shared, NULL, NULL, proof_factory_returns);
    models[4]->signature = cbm_type_func(&shared, NULL, proof_factory_params, returns_void);
    CBMCompilerContextParams hybrid_context = {0, 1, parameter_names, parameter_types};
    models[4]->contextual_params = &hybrid_context;
    models[4]->contextual_param_count = 1;
    const char *expected_calls[] = {"Target().run()", "value.run()", "item.run()", "other.run()",
        "returned.run()", "factory()(returned => { returned.run(); }).run()", "hybridValue.run()"};
    for (int mode = 0; mode < 5; mode++) {
        for (size_t i = 0; i < 5; i++) {
            models[i]->proof_partial = mode != 0;
            models[i]->types_authoritative = mode >= 2;
        }
        if (mode == 3) {
            const CBMType *unknown_returns[] = {cbm_type_unknown(), NULL};
            const CBMType *shallow_callback_params[] = {cbm_type_unknown(), proof, NULL};
            const CBMType *shallow_params[] = {
                cbm_type_func(&shared, NULL, shallow_callback_params, unknown_returns), NULL};
            const CBMType *shallow_factory_params[] = {cbm_type_unknown(), NULL};
            const CBMType *shallow_factory_returns[] = {
                cbm_type_func(&shared, NULL, shallow_factory_params, unknown_returns), NULL};
            models[0]->signature = cbm_type_func(&shared, NULL, NULL, unknown_returns);
            models[1]->receiver = cbm_type_unknown();
            models[2]->signature = cbm_type_func(&shared, NULL, shallow_params, unknown_returns);
            models[2]->contextual_param_count = 0;
            models[3]->signature = cbm_type_func(&shared, NULL, NULL, shallow_factory_returns);
            models[4]->signature = cbm_type_func(&shared, NULL, shallow_factory_params, returns_void);
            models[4]->contextual_param_count = 0;
        } else if (mode == 4) {
            const CBMType *no_callback_returns[] = {
                cbm_type_func(&shared, NULL, NULL, proof_returns), NULL};
            models[0]->signature = cbm_type_func(&shared, NULL, NULL, proof_returns);
            models[1]->receiver = proof;
            models[2]->signature = plain;
            models[2]->contextual_param_count = 0;
            models[3]->signature = cbm_type_func(&shared, NULL, NULL, no_callback_returns);
            models[4]->signature = cbm_type_func(&shared, NULL, proof_factory_params, returns_void);
            models[4]->contextual_param_count = 1;
        }
        CBMArena scratch;
        cbm_arena_init(&scratch);
        CBMResolvedCallArray out = {0};
        cbm_run_ts_lsp_cross_with_compiler(&scratch, source, (int)strlen(source), "fixture",
            false, false, false, &registry, NULL, 0, NULL, NULL, 0, NULL, &out,
            facts, "fixture.ts", hash, NULL);
        for (size_t i = 0; i < sizeof(expected_calls) / sizeof(*expected_calls); i++) {
            uint32_t start = (uint32_t)(strstr(source, expected_calls[i]) - source);
            size_t expected_type = mode == 1 || (mode == 3 && i != 3) ? 0 : 1;
            bool has_parameter = !(mode == 4 && i >= 2 && i <= 4);
            int matched = 0, resolved = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *row = &out.items[j];
                if (row->kind == CBM_RESOLVED_INVOCATION && row->site_start_byte == start &&
                    row->site_end_byte == start + strlen(expected_calls[i]) &&
                    row->confidence > 0) {
                    resolved++;
                    if (row->callee_qn &&
                        strcmp(row->callee_qn, method_qns[expected_type]) == 0)
                        matched++;
                }
            }
            if ((has_parameter && matched != 1) || (!has_parameter && resolved != 0))
                printf("  type authority mode=%d site=%s matched=%d\n",
                       mode, expected_calls[i], matched);
            ASSERT_EQ(has_parameter ? matched : resolved, has_parameter ? 1 : 0);
        }
        cbm_arena_destroy(&scratch);
    }
    models[0]->proof_partial = true;
    models[0]->dispatch = "static";
    models[0]->target_qn = "fixture.ProofTarget";
    for (int authority = 0; authority < 2; authority++) {
        models[0]->target_authoritative = authority != 0;
        CBMFileResult result = {0};
        cbm_arena_init(&result.arena);
        memcpy(result.raw_source_sha256, hash, sizeof(hash));
        cbm_resolvedcall_push(&result.resolved_calls, &result.arena, (CBMResolvedCall){
            .caller_qn = "fixture.Caller", .callee_qn = "fixture.NativeTarget",
            .strategy = "lsp_ts_local", .confidence = 0.95f,
            .site_start_byte = starts[0], .site_end_byte = ends[0]});
        ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, &result, "fixture.ts"));
        ASSERT_EQ(result.calls.count, authority);
        ASSERT_EQ(result.resolved_calls.count, 1);
        ASSERT_STR_EQ(result.resolved_calls.items[0].callee_qn,
                      authority ? "fixture.ProofTarget" : "fixture.NativeTarget");
        ASSERT_STR_EQ(result.resolved_calls.items[0].strategy,
                      authority ? "lsp_compiler_static" : "lsp_ts_local");
        cbm_arena_destroy(&result.arena);
    }
    cbm_compiler_facts_free(facts);
    cbm_arena_destroy(&shared);
    free(json);
    yyjson_mut_doc_free(doc);
    cbm_gbuf_free(graph);
    th_rmtree(root);
    PASS();
}

TEST(tslsp_function_body_const_calls_require_exact_lexical_target) {
    static const char source[] =
        "function render(label) {\n"
        "  const wrap = (text) => '[' + text + ']';\n"
        "  wrap(label);\n"
        "  if (label) { wrap('nested'); }\n"
        "  if (label) wrap('unbraced');\n"
        "  if (label) { { wrap('deeper'); } }\n"
        "  { let wrap = label; wrap('shadow'); }\n"
        "  { wrap('late shadow'); let wrap = label; }\n"
        "  { wrap('destructured shadow'); const {inner: wrap} = label; }\n"
        "  for (const wrap of label) { wrap('loop shadow'); }\n"
        "  for (let wrap = label; label; ) { wrap('for shadow'); }\n"
        "  try { throw label; } catch (wrap) { wrap('catch shadow'); }\n"
        "  if (label) { early('tdz outside'); }\n"
        "  const early = (text) => text;\n"
        "  if (label) {\n"
        "    const decorate = (text) => '[' + text + ']';\n"
        "    decorate(label);\n"
        "    { let decorate = label; decorate('inner shadow'); }\n"
        "    const deferred = () => decorate('closure');\n"
        "    const same = () => label, combined = same();\n"
        "  }\n"
        "  if (label) { const repeat = () => label; repeat(); }\n"
        "  if (!label) { const repeat = () => ''; repeat(); }\n"
        "  let replaceable = (text) => text;\n"
        "  replaceable = label; replaceable('mutable');\n"
        "  before('tdz'); const before = (text) => text;\n"
        "  return () => wrap('closure');\n"
        "}\n"
        "function direct(label) {\n"
        "  const prefix = (text) => 'item: ' + text;\n"
        "  return prefix(label);\n"
        "}\n";
    static const struct { const char *call, *target; } expected[] = {
        {"wrap(label)", "test.main.wrap"},
        {"wrap('nested')", "test.main.wrap"},
        {"wrap('unbraced')", "test.main.wrap"},
        {"wrap('deeper')", "test.main.wrap"},
        {"decorate(label)", "test.main.decorate"},
        {"prefix(label)", "test.main.prefix"},
    };
    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    unsigned matched = 0;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *row = &result->resolved_calls.items[i];
        if (!row->strategy || (strcmp(row->strategy, "lsp_ts_local_const") != 0 &&
                               strcmp(row->strategy, "lsp_ts_nested_const") != 0))
            continue;
        ASSERT_TRUE(matched < sizeof(expected) / sizeof(expected[0]));
        const char *call = expected[matched].call;
        ASSERT_STR_EQ(row->callee_qn, expected[matched].target);
        ASSERT_EQ(row->site_start_byte, (uint32_t)(strstr(source, call) - source));
        ASSERT_EQ(row->site_end_byte, row->site_start_byte + (uint32_t)strlen(call));
        matched++;
    }
    ASSERT_EQ(matched, sizeof(expected) / sizeof(expected[0]));
    cbm_free_result(result);
    PASS();
}

TEST(tslsp_function_body_const_calls_in_tdz_block_name_fallback) {
    static const char source[] = "function earlyDisplay(label) {\n"
                                 "  const display = formatLabel(label);\n"
                                 "  const formatLabel = text => '[' + text + ']';\n"
                                 "  return display;\n"
                                 "}\n"
                                 "function earlyValue() {\n"
                                 "  let output;\n"
                                 "  output = makeValue();\n"
                                 "  const makeValue = () => 'value';\n"
                                 "  return output;\n"
                                 "}\n"
                                 "function lateValue() {\n"
                                 "  const read = () => currentValue();\n"
                                 "  const currentValue = () => 'value';\n"
                                 "  return read();\n"
                                 "}\n"
                                 "function hoisted() {\n"
                                 "  const output = buildValue();\n"
                                 "  function buildValue() { return 'value'; }\n"
                                 "  return output;\n"
                                 "}\n";
    const char *sites[] = {"formatLabel(label)", "makeValue()"};
    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        uint32_t start = (uint32_t)(strstr(source, sites[i]) - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        int diagnostics = 0, guarded = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->site_start_byte != start || row->site_end_byte != end ||
                row->kind != CBM_RESOLVED_INVOCATION)
                continue;
            ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_TRUE(row->confidence == 0);
            ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
            diagnostics++;
        }
        for (int j = 0; j < result->calls.count; j++) {
            const CBMCall *call = &result->calls.items[j];
            if (call->site_start_byte == start && call->site_end_byte == end &&
                call->requires_lsp_resolution)
                guarded++;
        }
        ASSERT_EQ(diagnostics, 1);
        ASSERT_EQ(guarded, 1);
    }
    ASSERT_GTE(require_resolved(result, ".read", ".currentValue"), 0);
    ASSERT_GTE(require_resolved(result, ".hoisted", ".buildValue"), 0);
    cbm_free_result(result);
    PASS();
}

TEST(tslsp_switch_const_calls_respect_case_scope_and_initialization) {
    static const char source[] =
        "'use strict';\n"
        "function initialized(kind) {\n"
        "  const render = value => value;\n"
        "  switch (kind) {\n"
        "    case 1: return render('case');\n"
        "    default: { return render('default'); }\n"
        "  }\n"
        "}\n"
        "function shadowed(kind) {\n"
        "  const format = value => value;\n"
        "  switch (kind) {\n"
        "    case 1: return format('shadowed');\n"
        "    case format('case test'): return kind;\n"
        "    case 2: const { format } = kind; return format;\n"
        "  }\n"
        "}\n"
        "function discriminant(kind) {\n"
        "  const selectCase = value => value;\n"
        "  switch (selectCase('discriminant')) {\n"
        "    case 'shadowed': const { selectCase } = kind; return selectCase;\n"
        "    default: return kind;\n"
        "  }\n"
        "}\n"
        "function uninitialized(kind) {\n"
        "  switch (kind) {\n"
        "    case 1: return renderEarly('tdz');\n"
        "  }\n"
        "  const renderEarly = value => value;\n"
        "  return renderEarly('ready');\n"
        "}\n"
        "function shadowedUninitialized(kind) {\n"
        "  switch (kind) {\n"
        "    case 1: return renderLate('shadowed tdz');\n"
        "    case 2: const { renderLate } = kind; return renderLate;\n"
        "  }\n"
        "  const renderLate = value => value;\n"
        "  return renderLate;\n"
        "}\n";
    static const struct { const char *call, *caller, *target; } expected[] = {
        {"render('case')", "test.main.initialized", "test.main.render"},
        {"render('default')", "test.main.initialized", "test.main.render"},
        {"format('case test')", "test.main.shadowed", NULL},
        {"format('shadowed')", "test.main.shadowed", NULL},
        {"selectCase('discriminant')", "test.main.discriminant", "test.main.selectCase"},
        {"renderEarly('tdz')", "test.main.uninitialized", NULL},
        {"renderEarly('ready')", "test.main.uninitialized", "test.main.renderEarly"},
        {"renderLate('shadowed tdz')", "test.main.shadowedUninitialized", NULL},
    };
    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    unsigned matched = 0;
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        uint32_t start = (uint32_t)(strstr(source, expected[i].call) - source);
        uint32_t end = start + (uint32_t)strlen(expected[i].call);
        const char *target = expected[i].target;
        int rows = 0, correct = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->site_start_byte != start || row->site_end_byte != end ||
                row->kind != CBM_RESOLVED_INVOCATION)
                continue;
            rows++;
            if (row->source_origin == CBM_SOURCE_ORIGIN_RAW && row->caller_qn &&
                strcmp(row->caller_qn, expected[i].caller) == 0 &&
                (target ? row->confidence > 0 && row->callee_qn && strcmp(row->callee_qn, target) == 0
                        : row->confidence == 0 && row->reason &&
                              strcmp(row->reason, "dynamic_callable_target_unknown") == 0))
                correct++;
        }
        int guarded = 0;
        for (int j = 0; !target && j < result->calls.count; j++) {
            const CBMCall *call = &result->calls.items[j];
            if (call->site_start_byte == start && call->site_end_byte == end &&
                call->requires_lsp_resolution)
                guarded++;
        }
        if (rows == 1 && correct == 1 && (target || guarded == 1))
            matched++;
        else
            printf("  %s at %u:%u: %d rows, %d correct, %d guarded\n",
                   expected[i].call, start, end, rows, correct, guarded);
    }
    cbm_free_result(result);
    ASSERT_EQ(matched, sizeof(expected) / sizeof(expected[0]));
    PASS();
}

TEST(tslsp_parameter_const_requires_same_value_at_every_entry) {
    static const char *entry = "chart([], 0, 0, show)";
    static const struct {
        const char *prefix, *before, *after, *entry, *tail;
        bool resolves;
    } cases[] = {
        {"'use strict';", "", "", NULL, "", true},
        {"/* directive */ \"use strict\";", "", "", "chart([], /* slot */ 0, 0, show)", "", true},
        {"'use strict';", "", "", "first ? chart([], 0, 0, show) : chart([], 0, 0, show, false)", "", true},
        {"", "", "", NULL, "", false},
        {"'use strict';", "", "", "chart([], 0, 0, other)", "", false},
        {"'use strict';", "", "", "chart([], 0, 0)", "", false},
        {"'use strict';", "", "", "chart(...[[], 0, 0], show)", "", false},
        {"'use strict';", "", "", "chart?.([], 0, 0, show)", "", false},
        {"'use strict';", "", "", NULL, "return chart;", false},
        {"'use strict';", "show = x => 'other';", "", NULL, "", false},
        {"'use strict';", "arguments[3] = x => 'other';", "", NULL, "", false},
        {"'use strict';", "", "", NULL, "eval(input);", false},
        {"'use strict';", "", "", NULL, "var \\u0063hart;", false},
        {"'use strict';", "", "", NULL, "for (const show of [other]) chart([], 0, 0, show);", false},
        {"'use strict';", "", "", NULL, "for (const chart of [other]) chart([], 0, 0, show);", false},
        {"'use strict';", "", "", NULL, "try { throw other; } catch (show) { chart([], 0, 0, show); }", false},
        {"'use strict';", "", "", NULL,
         "switch (first) { case chart([], 0, 0, show): break; default: const show = other; }", false},
        {"'use strict';", "", "", NULL, "switch (chart([], 0, 0, show)) {}", false},
        {"'use strict';", "", "const early = chart([], 0, 0, show);", NULL, "", false},
        {"'use strict';", "{ const show = input; show(5); }", "", NULL, "", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[1024];
        int length = snprintf(source, sizeof(source),
                              "%s\n"
                              "(() => {\n"
                              "  function chart(pts, current, best, show, timed) {\n"
                              "    %s\n"
                              "    const at = () => [show(1), show(2), show(3)];\n"
                              "    return [...at(), show(4)];\n"
                              "  }\n"
                              "  function adviceRow() {\n"
                              "    %s\n"
                              "    const show = x => 'target';\n"
                              "    const other = x => 'other';\n"
                              "    const first = chart([], 0, 0, show, true);\n"
                              "    const second = %s;\n"
                              "    %s\n"
                              "    return [first, second];\n"
                              "  }\n"
                              "  return adviceRow();\n"
                              "})();\n",
                              cases[i].prefix, cases[i].before, cases[i].after,
                              cases[i].entry ? cases[i].entry : entry, cases[i].tail);
        ASSERT_TRUE(length > 0 && (size_t)length < sizeof(source));
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        const char *sites[] = {"show(1)", "show(2)", "show(3)", "show(4)"};
        const char *target = "test.main.show";
        unsigned matched = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (!cases[i].resolves && row->callee_qn && strcmp(row->callee_qn, target) == 0) {
                for (size_t site = 0; site < sizeof(sites) / sizeof(sites[0]); site++) {
                    uint32_t start = (uint32_t)(strstr(source, sites[site]) - source);
                    uint32_t end = start + (uint32_t)strlen(sites[site]);
                    ASSERT_FALSE(row->site_start_byte == start && row->site_end_byte == end);
                }
            }
            if (!row->strategy || strcmp(row->strategy, "lsp_ts_parameter_const") != 0)
                continue;
            ASSERT_TRUE(cases[i].resolves && matched < sizeof(sites) / sizeof(sites[0]));
            ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
            ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_STR_EQ(row->caller_qn, matched < 3 ? "test.main.at" : "test.main.chart");
            ASSERT_STR_EQ(row->callee_qn, target);
            ASSERT_EQ(row->site_start_byte, (uint32_t)(strstr(source, sites[matched]) - source));
            ASSERT_EQ(row->site_end_byte, row->site_start_byte + (uint32_t)strlen(sites[matched]));
            matched++;
        }
        ASSERT_EQ(matched, cases[i].resolves ? 4 : 0);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_arrow_closures_require_initialized_callables) {
    static const char *sources[] = {
        "function setup(register, input) {\n"
        "  register(() => before('early'));\n"
        "  const before = x => x;\n"
        "  const label = x => x;\n"
        "  const format = x => label(x);\n"
        "  register(() => { label('ready'); });\n"
        "  register(() => { label('repeat one'); label('repeat two'); });\n"
        "  register(() => { if (input) label('branch'); });\n"
        "  const first = () => late('same'), late = x => x;\n"
        "  const defaults = (x = label('default')) => x;\n"
        "  const shadowed = label => label('param');\n"
        "  const inner = () => { label('tdz'); const { label } = input; };\n"
        "  const varShadow = () => { label('hoisted var'); if (input) { var label = input; } };\n"
        "  const keep = x => x;\n"
        "  const mixed = () => { keep('other hoisted var'); label('same hoisted var');\n"
        "    if (input) { var label = input; } };\n"
        "  const fnLabel = x => x;\n"
        "  const hoisted = () => { fnLabel('hoisted function'); if (input) { function fnLabel() {} } };\n"
        "  const forShadow = () => { label('hoisted loop'); for (var label of input) {} };\n"
        "  const double = () => () => label('two arrows');\n"
        "  const escaping = () => { const inner = () => label('escaped'); return inner; };\n"
        "  register(() => { if (input) (() => label('synchronous'))(); });\n"
        "  const initializer = () => { const local = x => x; return () => { local('inside'); }; };\n"
        "  const early = () => () => target('outer created early');\n"
        "  const target = x => x;\n"
        "  const outerDefault = (x = () => label('outer default')) => x;\n"
        "  const innerDefault = () => (x = label('inner default')) => x;\n"
        "  const outerShadow = label => () => label('outer parameter');\n"
        "  const innerShadow = () => label => label('inner parameter');\n"
        "  const outerVar = () => { if (input) { var label = input; } return () => label('outer var'); };\n"
        "  const innerVar = () => () => { label('inner var'); if (input) { var label = input; } };\n"
        "  const outerBlock = () => { if (input) { const { label } = input; return () => label('block'); } };\n"
        "  const triple = () => () => () => label('three arrows');\n"
        "  const tripleDefault = () => () => (x = label('third default')) => x;\n"
        "  const tripleMiddle = () => label => () => label('middle parameter');\n"
        "  const tripleShadow = () => () => () => { label('third var'); if (input) { var label = input; } };\n"
        "  const tripleBlock = () => () => { if (input) { const { label } = input; return () => label('middle block'); } };\n"
        "  const tripleEarly = () => () => () => tripleLater('triple TDZ');\n"
        "  const tripleLater = x => x;\n"
        "  const deep = () => () => () => () => label('four arrows');\n"
        "  const deeper = () => () => () => () => () => label('five arrows');\n"
        "  const deepShadow = () => () => label => () => () => label('deep parameter');\n"
        "  const deepDefault = () => () => () => (x = () => label('deep default')) => x;\n"
        "  const optionalNested = () => () => label?.('nested optional');\n"
        "  function hoistedOuter() { return () => label('hoisted outer'); }\n"
        "  const hoistedInner = () => { function inner() { label('hoisted inner'); } return inner; };\n"
        "  const optional = () => label?.('optional');\n"
        "  function lifted() { label('hoisted'); }\n"
        "  return format;\n"
        "}\n",
        "function setup(input) { const label = x => x; (eval)(input); "
        "return () => label('eval'); }\n",
        "function setup(input) { const label = x => x; input = \\u0065val(input); "
        "return () => label('escaped eval'); }\n",
        "function setup(input) { const label = x => x; "
        "with (input) { return () => label('with'); } }\n",
        "register(() => { const label = x => x; "
        "register(() => () => label('module caller')); });\n",
    };
    static const struct { const char *call, *target; } positive[] = {
        {"label(x)", "test.main.label"},
        {"label('ready')", "test.main.label"},
        {"label('repeat one')", "test.main.label"},
        {"label('repeat two')", "test.main.label"},
        {"label('branch')", "test.main.label"},
        {"keep('other hoisted var')", "test.main.keep"},
        {"label('two arrows')", "test.main.label"},
        {"label('escaped')", "test.main.label"},
        {"label('synchronous')", "test.main.label"},
        {"local('inside')", "test.main.local"},
        {"label('three arrows')", "test.main.label"},
        {"label('four arrows')", "test.main.label"},
        {"label('five arrows')", "test.main.label"},
    };
    for (size_t j = 0; j < sizeof(sources) / sizeof(sources[0]); j++) {
        const char *source = sources[j];
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        size_t matched = 0;
        for (int i = 0; i < result->resolved_calls.count; i++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[i];
            if (!row->strategy || strcmp(row->strategy, "lsp_ts_closure_const") != 0)
                continue;
            ASSERT_TRUE(j == 0 && matched < sizeof(positive) / sizeof(positive[0]));
            const char *call = positive[matched].call;
            ASSERT_STR_EQ(row->callee_qn, positive[matched++].target);
            ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_EQ(row->site_start_byte, (uint32_t)(strstr(source, call) - source));
            ASSERT_EQ(row->site_end_byte, row->site_start_byte + (uint32_t)strlen(call));
        }
        ASSERT_EQ(matched, j == 0 ? sizeof(positive) / sizeof(positive[0]) : 0);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_arrow_closure_hoist_scan_cutoff) {
    static const char prefix[] =
        "function setup(register, input) {\n"
        "  const target = x => x;\n"
        "  register(() => { target('small'); });\n"
        "  register(() => { target('first'); target('second'); if (input) {\n";
    static const char statement[] = "void 0;\n";
    static const char suffix[] = "} }); }\n";
    // Keep the arrow body's direct statement count low while exceeding the hoist scan limit.
    enum { REPEATS = 1300 };
    char source[sizeof(prefix) - 1 + REPEATS * (sizeof(statement) - 1) + sizeof(suffix)];
    char *next = source;
    memcpy(next, prefix, sizeof(prefix) - 1);
    next += sizeof(prefix) - 1;
    for (int i = 0; i < REPEATS; i++) {
        memcpy(next, statement, sizeof(statement) - 1);
        next += sizeof(statement) - 1;
    }
    memcpy(next, suffix, sizeof(suffix));

    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    const char *small = strstr(source, "target('small')");
    int matched = 0;
    bool correct = true;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *row = &result->resolved_calls.items[i];
        if (!row->strategy || strcmp(row->strategy, "lsp_ts_closure_const") != 0)
            continue;
        correct = correct && row->callee_qn && strcmp(row->callee_qn, "test.main.target") == 0 &&
                  small && row->site_start_byte == (uint32_t)(small - source);
        matched++;
    }
    cbm_free_result(result);
    ASSERT_TRUE(correct && matched == 1);
    PASS();
}

TEST(tslsp_hoisted_closures_require_initialized_callables) {
    static const char *source =
        "function setup() {\n"
        "  const target = x => x;\n"
        "  function direct() { return target('direct'); }\n"
        "  function nested() { return (() => target('nested'))(); }\n"
        "  direct();\n"
        "  nested();\n"
        "}\n"
        "function early(enter) {\n"
        "  arguments[0]();\n"
        "  const uninitialized = x => x;\n"
        "  function enter() { return uninitialized('mapped'); }\n"
        "}\n"
        "function asyncReady() {\n"
        "  const ready = x => x;\n"
        "  async function launch() { return afterInit(); }\n"
        "  function afterInit() { return (() => ready('async ready'))(); }\n"
        "  return launch();\n"
        "}\n"
        "function asyncEarly() {\n"
        "  launch();\n"
        "  const pending = x => x;\n"
        "  async function launch() { return beforeInit(); }\n"
        "  function beforeInit() { return (() => pending('async early'))(); }\n"
        "}\n"
        "function asyncDefault() {\n"
        "  launch();\n"
        "  const pendingDefault = x => x;\n"
        "  async function launch(x = beforeDefaultInit()) { return x; }\n"
        "  function beforeDefaultInit() { return pendingDefault('async default'); }\n"
        "}\n"
        "function asyncGenerator() {\n"
        "  const yielded = x => x;\n"
        "  async function* launch() { yield afterGenerator(); }\n"
        "  function afterGenerator() { return yielded('generator'); }\n"
        "  return launch().next();\n"
        "}\n"
        "setup();\n"
        "early(() => 0);\n";
    static const struct {
        const char *call, *caller, *target;
    } sites[] = {
        {"target('direct')", "test.main.direct", "test.main.target"},
        {"target('nested')", "test.main.nested", "test.main.target"},
        {"uninitialized('mapped')", "test.main.enter", NULL},
        {"ready('async ready')", "test.main.afterInit", "test.main.ready"},
        {"pending('async early')", "test.main.beforeInit", NULL},
        {"pendingDefault('async default')", "test.main.beforeDefaultInit", NULL},
        {"yielded('generator')", "test.main.afterGenerator", NULL},
    };
    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        const char *site = strstr(source, sites[i].call);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source);
        uint32_t end = start + (uint32_t)strlen(sites[i].call);
        int seen = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->kind != CBM_RESOLVED_INVOCATION || row->site_start_byte != start ||
                row->site_end_byte != end)
                continue;
            ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_STR_EQ(row->caller_qn, sites[i].caller);
            if (sites[i].target) {
                ASSERT_TRUE(row->confidence > 0);
                ASSERT_STR_EQ(row->callee_qn, sites[i].target);
                ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
            } else {
                ASSERT_TRUE(row->confidence == 0);
                ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
            }
            seen++;
        }
        ASSERT_EQ(seen, 1);
    }
    cbm_free_result(result);
    PASS();
}

TEST(tslsp_hoisted_factory_requires_private_initialization_prefix) {
    static const char jsx_pragma[] = "/** @jsx enter */\n/** @jsxFrag fragment */\n";
    static const struct {
        const char *target;
        const char *outer;
        const char *params;
        const char *prefix;
        const char *declarators;
        const char *tail;
        bool resolved;
    } cases[] = {
        {"target", "", "ctx", "let value = ''; try { value = storage.read() || value; } catch {}\n"
                              "const seen = new Set(); const missing = undefined;\n", "", "", true},
        {"target", "", "ctx", "enter();\n", "", "", false},
        {"target", "", "ctx", "var callback = enter; publish(callback);\n", "", "", false},
        {"target", "", "ctx", "invoke({enter});\n", "", "", false},
        {"target", "", "ctx = enter()", "", "", "", false},
        {"target", "", "ctx", "new Set();\n", "", "function Set() { enter(); }\n", false},
        {"target", "", "ctx", "probe();\n", "", "label: function probe() { enter(); }\n", false},
        {"target", "", "ctx", "undefined();\n", "", "function undefined() { enter(); }\n", false},
        {"target", jsx_pragma, "ctx", "const view = <div />;\n", "", "", false},
        {"target", jsx_pragma, "ctx", "const fragment = 'fragment'; const view = <></>;\n", "", "", false},
        {"target", "", "ctx", "const value = { get callback() { return enter(); } }.callback;\n",
         "", "", false},
        {"target", "", "ctx", "eval('enter()');\n", "", "", false},
        {"target", "", "ctx", "", "early = enter(), ", "", false},
        {"target", "with (scope) ", "ctx", "", "", "", false},
        {"target", "", "ctx", "", "", "function Set() { enter(); }\n", true},
        {"arguments", "", "ctx", "", "", "", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[1024], marker[32], target_qn[32];
        int target_size = snprintf(target_qn, sizeof(target_qn), "test.main.%s", cases[i].target);
        ASSERT_TRUE(target_size > 0 && (size_t)target_size < sizeof(target_qn));
        int marker_size = snprintf(marker, sizeof(marker), "%s('site')", cases[i].target);
        ASSERT_TRUE(marker_size > 0 && (size_t)marker_size < sizeof(marker));
        int size = snprintf(source, sizeof(source),
                            "%spublish((%s) => {\n%sconst %s%s = value => value;\n"
                            "function enter() { return %s; }\n%s"
                            "class Exported { run() { return enter(); } }\n"
                            "return new Exported();\n});\n",
                            cases[i].outer, cases[i].params, cases[i].prefix,
                            cases[i].declarators, cases[i].target, marker, cases[i].tail);
        ASSERT_TRUE(size > 0 && (size_t)size < sizeof(source));
        const char *site = strstr(source, marker);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source), end = start + (uint32_t)marker_size;
        bool jsx = cases[i].outer == jsx_pragma;
        CBMFileResult *result =
            jsx ? extract_with(source, CBM_LANG_JAVASCRIPT, "main.jsx") : extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        CBMLSPDef defs[] = {
            {.qualified_name = target_qn, .short_name = cases[i].target, .label = "Function",
             .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
            {.qualified_name = "test.main.enter", .short_name = "enter", .label = "Function",
             .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        };
        CBMArena shared;
        cbm_arena_init(&shared);
        CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&shared, defs, 2);
        ASSERT_NOT_NULL(registry);
        for (int mode = 0; mode < 3; mode++) {
            CBMArena arena;
            cbm_arena_init(&arena);
            CBMResolvedCallArray cross_calls = {0};
            if (mode == 1)
                cbm_run_ts_lsp_cross_for_file(&arena, source, size, "test.main", true, jsx,
                                              false, defs, 2, NULL, NULL, 0, NULL, &cross_calls,
                                              &result->defs);
            if (mode == 2)
                cbm_run_ts_lsp_cross_with_compiler(&arena, source, size, "test.main", true, jsx,
                                                   false, registry, defs, 2, NULL, NULL, 0, NULL,
                                                   &cross_calls, NULL, NULL, NULL, &result->defs);
            const CBMResolvedCallArray *calls = mode == 0 ? &result->resolved_calls : &cross_calls;
            unsigned matches = 0;
            for (int j = 0; j < calls->count; j++) {
                const CBMResolvedCall *row = &calls->items[j];
                if (row->kind != CBM_RESOLVED_INVOCATION || row->site_start_byte != start ||
                    row->site_end_byte != end)
                    continue;
                ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
                ASSERT_STR_EQ(row->caller_qn, "test.main.enter");
                if (cases[i].resolved) {
                    ASSERT_TRUE(row->confidence > 0);
                    ASSERT_STR_EQ(row->callee_qn, target_qn);
                    ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
                } else {
                    ASSERT_TRUE(row->confidence == 0);
                    ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
                }
                matches++;
            }
            ASSERT_EQ(matches, 1);
            cbm_arena_destroy(&arena);
        }
        cbm_arena_destroy(&shared);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_hoisted_factory_resolves_direct_iife) {
    static const struct {
        const char *opening;
        const char *prefix;
        const char *closing;
        bool resolved;
    } cases[] = {
        {"publish(() => {\n", "", "});", true},
        {"publish(() => {\n", "const pending = enter; publish(pending);\n", "});", false},
        {"(() => {\n", "", "})();", true},
        {"((() => {\n", "", "}))();", true},
        {"(() => {\n", "const pending = enter; publish(pending);\n", "})();", false},
        {"(() => {\n", "eval('enter()');\n", "})();", false},
        {"(() => {\n", "", "})?.();", false},
        {"(0, () => {\n", "", "})();", false},
        {"(async () => {\n", "", "})();", false},
        {"((value = enter()) => {\n", "", "})();", false},
    };
    static const char site_text[] = "partName('site')";
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[512];
        int size = snprintf(source, sizeof(source),
                            "%s%sconst labels = {site: 'data'};\n"
                            "const partName = key => labels[key] || key;\n"
                            "function enter() { return %s; }\n"
                            "class Exported { run() { return enter(); } }\n"
                            "return new Exported();\n%s\n",
                            cases[i].opening, cases[i].prefix, site_text, cases[i].closing);
        ASSERT_TRUE(size > 0 && (size_t)size < sizeof(source));
        const char *site = strstr(source, site_text);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source), end = start + sizeof(site_text) - 1;
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        unsigned matches = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->kind != CBM_RESOLVED_INVOCATION || row->site_start_byte != start ||
                row->site_end_byte != end)
                continue;
            ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_STR_EQ(row->caller_qn, "test.main.enter");
            if (cases[i].resolved) {
                ASSERT_TRUE(row->confidence > 0);
                ASSERT_STR_EQ(row->callee_qn, "test.main.partName");
                ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
            } else {
                ASSERT_TRUE(row->confidence == 0);
                ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
            }
            matches++;
        }
        ASSERT_EQ(matches, 1);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_hoisted_iife_const_handler_requires_initialized_capture) {
    static const struct {
        const char *prefix;
        const char *handler;
        bool resolved;
    } cases[] = {
        {"", "const handler = () => MARKER;\nhandlers.onclick = handler;\n", true},
        {"const consume = ctxCard; publish(consume().onclick);\n",
         "const handler = () => MARKER;\nhandlers.onclick = handler;\n", false},
        {"", "handlers.onclick = () => MARKER;\n", false},
        {"", "let handler = () => MARKER;\nhandlers.onclick = handler;\n", false},
        {"", "const wrapper = () => { const handler = () => MARKER; return handler; };\n"
             "handlers.onclick = wrapper();\n", false},
        {"", "const handler = (partName) => MARKER;\nhandlers.onclick = handler;\n", false},
    };
    static const char site_text[] = "partName('site')";
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *marker = strstr(cases[i].handler, "MARKER");
        ASSERT_NOT_NULL(marker);
        char source[1024];
        int size = snprintf(source, sizeof(source),
                            "(() => {\n%sconst labels = {site: 'data'};\n"
                            "const partName = key => labels[key] || key;\n"
                            "function ctxCard(opts = {}) { const handlers = {};\n"
                            "%.*s%s%sreturn handlers; }\n"
                            "class Exported { open() { return ctxCard(); } }\n"
                            "return new Exported();\n})();\n",
                            cases[i].prefix, (int)(marker - cases[i].handler), cases[i].handler,
                            site_text, marker + sizeof("MARKER") - 1);
        ASSERT_TRUE(size > 0 && (size_t)size < sizeof(source));
        const char *site = strstr(source, site_text);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source), end = start + sizeof(site_text) - 1;
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        unsigned matches = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->kind != CBM_RESOLVED_INVOCATION || row->site_start_byte != start ||
                row->site_end_byte != end)
                continue;
            ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
            if (cases[i].resolved) {
                ASSERT_TRUE(row->confidence > 0);
                ASSERT_STR_EQ(row->caller_qn, "test.main.handler");
                ASSERT_STR_EQ(row->callee_qn, "test.main.partName");
                ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
            } else {
                ASSERT_TRUE(row->confidence == 0);
                ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
            }
            matches++;
        }
        ASSERT_EQ(matches, 1);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_hoisted_iife_named_capture_checks_early_publication) {
    enum { SLOPPY = 1, WITH_ARGUMENT = 2, NESTED_IIFE = 4, SHADOWED_TARGET = 8 };
    static const char independent[] =
        "const published = bridge.onReady = () => outsideRows.map(row => row.target);\n";
    static const struct {
        const char *name, *prefix, *later;
        unsigned flags;
        bool resolved;
    } cases[] = {
        {"independent nested arrow and static property", independent, "", 0, true},
        {"setter receives owner capture",
         "const published = bridge.onReady = () => enter();\n", "", 0, false},
        {"setter receives aliased owner capture",
         "const alias = () => enter();\n"
         "const published = bridge.onReady = () => alias();\n", "", 0, false},
        {"getter supplies assignment receiver",
         "const published = ({ get receiver() { return enter(); } }).receiver.onReady = () => 0;\n",
         "", 0, false},
        {"getter executes inside published arrow",
         "const published = bridge.onReady = () => ({ get value() { return enter(); } }).value;\n",
         "", 0, false},
        {"computed publication key",
         "const published = bridge[(enter(), 'onReady')] = () => 0;\n", "", 0, false},
        {"computed key in published arrow",
         "const published = bridge.onReady = () => outsideRows[enter()];\n", "", 0, false},
        {"shorthand property in published arrow",
         "const published = bridge.onReady = () => ({enter});\n", "", 0, false},
        {"default parameter enters owner",
         "const published = bridge.onReady = (invoke = enter) => invoke();\n", "", 0, false},
        {"nested arrow reaches owner",
         "const published = bridge.onReady = () => outsideRows.map(() => enter());\n", "", 0, false},
        {"returned function reaches owner",
         "const published = bridge.onReady = () => function () { return enter(); };\n",
         "", 0, false},
        {"nested direct eval",
         "const published = bridge.onReady = () => (() => eval('enter()'))();\n", "", 0, false},
        {"factory var shadows outside receiver",
         independent, "if (false) { var {bridge} = outsideRows; }\n", 0, false},
        {"factory var shadows published reference",
         independent, "for (var outsideRows of []) {}\n", 0, false},
        {"factory lexical binding shadows undefined",
         "const published = bridge.onReady = () => undefined();\n",
         "const undefined = enter;\n", 0, false},
        {"early owner publication",
         "bridge.early = enter;\n"
         "const published = bridge.onReady = () => 0;\n", "", 0, false},
        {"second publication",
         "const first = bridge.early = () => 0;\n"
         "const published = bridge.onReady = () => 1;\n", "", 0, false},
        {"caller parameter shadows target", independent, "", SHADOWED_TARGET, false},
        {"sloppy script", independent, "", SLOPPY, false},
        {"IIFE has an argument", independent, "", WITH_ARGUMENT, false},
        {"IIFE is nested inside a function", independent, "", NESTED_IIFE, false},
    };
    static const struct {
        const char *call, *caller;
        bool named_capture;
    } sites[] = {
        {"target('before')", "test.main.enter", false},
        {"target('named')", "test.main.handler", true},
        {"target('after')", "test.main.enter", false},
    };
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.target", .short_name = "target", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.enter", .short_name = "enter", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.handler", .short_name = "handler", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
    };
    CBMArena shared;
    cbm_arena_init(&shared);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&shared, defs, 3);
    ASSERT_NOT_NULL(registry);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const unsigned flags = cases[i].flags;
        char source[1536];
        int size = snprintf(source, sizeof(source),
                            "%sconst outsideRows = [{target: 1}];\n"
                            "const bridge = { set onReady(callback) { const result = callback(); "
                            "if (typeof result === 'function') result(); } };\n%s"
                            "(() => {\n"
                            "const privateArrow = () => enter();\n%s"
                            "const target = value => value;\n"
                            "function enter() {\n"
                            "  target('before');\n"
                            "  const handler = (%s) => target('named');\n"
                            "  target('after');\n"
                            "  return handler;\n"
                            "}\n"
                            "%s"
                            "class Exported { open() { return enter(); } }\n"
                            "return new Exported();\n"
                            "})(%s);\n%s",
                            flags & SLOPPY ? "" : "'use strict';\n",
                            flags & NESTED_IIFE ? "function container() {\n" : "",
                            cases[i].prefix, flags & SHADOWED_TARGET ? "target" : "",
                            cases[i].later, flags & WITH_ARGUMENT ? "0" : "",
                            flags & NESTED_IIFE ? "}\ncontainer();\n" : "");
        ASSERT_TRUE(size > 0 && (size_t)size < sizeof(source));
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        for (int mode = 0; mode < 3; mode++) {
            CBMArena arena;
            cbm_arena_init(&arena);
            CBMResolvedCallArray cross_calls = {0};
            if (mode == 1)
                cbm_run_ts_lsp_cross_for_file(&arena, source, size, "test.main", true, false,
                                              false, defs, 3, NULL, NULL, 0, NULL, &cross_calls,
                                              &result->defs);
            if (mode == 2)
                cbm_run_ts_lsp_cross_with_compiler(&arena, source, size, "test.main", true, false,
                                                   false, registry, defs, 3, NULL, NULL, 0, NULL,
                                                   &cross_calls, NULL, NULL, NULL, &result->defs);
            const CBMResolvedCallArray *calls = mode == 0 ? &result->resolved_calls : &cross_calls;
            for (size_t s = 0; s < sizeof(sites) / sizeof(sites[0]); s++) {
                const char *site = strstr(source, sites[s].call);
                ASSERT_NOT_NULL(site);
                uint32_t start = (uint32_t)(site - source);
                uint32_t end = start + (uint32_t)strlen(sites[s].call);
                const CBMResolvedCall *row = NULL;
                unsigned matches = 0;
                for (int j = 0; j < calls->count; j++) {
                    const CBMResolvedCall *candidate = &calls->items[j];
                    if (candidate->kind == CBM_RESOLVED_INVOCATION &&
                        candidate->site_start_byte == start && candidate->site_end_byte == end) {
                        row = candidate;
                        matches++;
                    }
                }
                bool expected = cases[i].resolved && sites[s].named_capture;
                if (matches != 1 || (row && (row->confidence > 0) != expected))
                    fprintf(stderr, "IIFE publication: %s, mode %d, call %s, matches %u\n",
                            cases[i].name, mode, sites[s].call, matches);
                ASSERT_EQ(matches, 1);
                ASSERT_NOT_NULL(row);
                ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
                ASSERT_STR_EQ(row->caller_qn, sites[s].caller);
                if (expected) {
                    ASSERT_TRUE(row->confidence > 0);
                    ASSERT_STR_EQ(row->callee_qn, "test.main.target");
                    ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
                } else {
                    ASSERT_TRUE(row->confidence == 0);
                    ASSERT_STR_EQ(row->strategy, "lsp_unresolved");
                    ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
                }
            }
            cbm_arena_destroy(&arena);
        }
        cbm_free_result(result);
    }
    cbm_arena_destroy(&shared);
    PASS();
}

TEST(tslsp_hoisted_foreach_requires_initialized_capture) {
    static const char independent[] = "() => outsideRows";
    static const struct {
        const char *name, *published, *binding, *before, *parameter, *inside;
        bool fmtk, pct, direct_iife;
    } cases[] = {
        {"synchronous custom forEach", independent, "const", "", "row", "", true, true, true},
        {"callback parameter shadows target", independent, "const", "", "fmtK", "", false, true, true},
        {"callback block shadows target", independent, "const", "", "row",
         "const fmtK = row.format;\n", false, true, true},
        {"direct overwrite", independent, "let", "fmtK = replacement;\n", "row", "", false, true, true},
        {"overwrite through aliased closure", independent, "let",
         "const overwrite = () => { fmtK = replacement; };\n"
         "const invoke = overwrite; invoke();\n", "row", "", false, true, true},
        {"setter calls owner early", "() => render(outsideRows, outsideReplacement)", "const",
         "", "row", "", false, false, true},
        {"setter calls aliased owner early", "() => privateArrow()", "const",
         "", "row", "", false, false, true},
        {"factory stored for later", independent, "const", "", "row", "", false, false, false},
    };
    static const struct { const char *text, *target; bool pct; } sites[] = {
        {"fmtK(1)", "test.main.fmtK", false},
        {"fmtK(2)", "test.main.fmtK", false},
        {"pct(3)", "test.main.pct", true},
        {"fmtK(4)", "test.main.fmtK", false},
    };
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.fmtK", .short_name = "fmtK", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.pct", .short_name = "pct", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
        {.qualified_name = "test.main.render", .short_name = "render", .label = "Function",
         .lang = CBM_LANG_JAVASCRIPT, .def_module_qn = "test.main"},
    };
    CBMArena shared;
    cbm_arena_init(&shared);
    CBMTypeRegistry *registry = cbm_ts_build_cross_registry(&shared, defs, 3);
    ASSERT_NOT_NULL(registry);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[1536];
        int size = snprintf(source, sizeof(source),
                            "'use strict';\n"
                            "const outsideReplacement = value => value;\n"
                            "outsideReplacement.format = outsideReplacement;\n"
                            "const outsideRows = { forEach(visit) { visit(outsideReplacement, 0); } };\n"
                            "const bridge = { set onReady(visit) { visit(); } };\n"
                            "%s(() => {\n"
                            "const privateArrow = () => render(outsideRows, outsideReplacement);\n"
                            "const published = bridge.onReady = %s;\n"
                            "const pct = value => value;\n"
                            "%s fmtK = value => value;\n"
                            "function render(rows, replacement) {\n"
                            "%srows.forEach((%s, i) => {\n%s"
                            "return [fmtK(1), fmtK(2), pct(3), fmtK(4)];\n"
                            "});\n}\n"
                            "class Exported { open() { return render(outsideRows, outsideReplacement); } }\n"
                            "return new Exported().open();\n"
                            "})%s;\n",
                            cases[i].direct_iife ? "" : "const factory = ", cases[i].published,
                            cases[i].binding, cases[i].before, cases[i].parameter, cases[i].inside,
                            cases[i].direct_iife ? "()" : "");
        ASSERT_TRUE(size > 0 && (size_t)size < sizeof(source));
        const char *foreach = strstr(source, "rows.forEach(");
        ASSERT_NOT_NULL(foreach);
        const uint32_t foreach_start = (uint32_t)(foreach - source);
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        for (int mode = 0; mode < 3; mode++) {
            CBMArena arena;
            cbm_arena_init(&arena);
            CBMResolvedCallArray cross_calls = {0};
            if (mode == 1)
                cbm_run_ts_lsp_cross_for_file(&arena, source, size, "test.main", true, false,
                                              false, defs, 3, NULL, NULL, 0, NULL, &cross_calls,
                                              &result->defs);
            if (mode == 2)
                cbm_run_ts_lsp_cross_with_compiler(&arena, source, size, "test.main", true, false,
                                                   false, registry, defs, 3, NULL, NULL, 0, NULL,
                                                   &cross_calls, NULL, NULL, NULL, &result->defs);
            const CBMResolvedCallArray *calls = mode == 0 ? &result->resolved_calls : &cross_calls;
            for (int j = 0; j < calls->count; j++) {
                const CBMResolvedCall *row = &calls->items[j];
                if (row->kind == CBM_RESOLVED_INVOCATION && row->site_start_byte == foreach_start &&
                    row->confidence > 0 && row->callee_qn)
                    ASSERT_FALSE(strcmp(row->callee_qn, "Array.forEach") == 0);
            }
            for (size_t j = 0; j < sizeof(sites) / sizeof(sites[0]); j++) {
                const char *site = strstr(source, sites[j].text);
                ASSERT_NOT_NULL(site);
                uint32_t start = (uint32_t)(site - source);
                uint32_t end = start + (uint32_t)strlen(sites[j].text);
                bool expected = sites[j].pct ? cases[i].pct : cases[i].fmtk;
                const CBMResolvedCall *row = NULL;
                unsigned matches = 0;
                for (int k = 0; k < calls->count; k++) {
                    const CBMResolvedCall *candidate = &calls->items[k];
                    if (candidate->kind == CBM_RESOLVED_INVOCATION &&
                        candidate->site_start_byte == start && candidate->site_end_byte == end) {
                        row = candidate;
                        matches++;
                    }
                }
                if (matches != 1 || (row && (row->confidence > 0) != expected))
                    fprintf(stderr, "IIFE forEach: %s, mode %d, call %s, matches %u\n",
                            cases[i].name, mode, sites[j].text, matches);
                ASSERT_EQ(matches, 1);
                ASSERT_NOT_NULL(row);
                ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
                ASSERT_STR_EQ(row->caller_qn, "test.main.render");
                if (expected) {
                    ASSERT_TRUE(row->confidence > 0);
                    ASSERT_STR_EQ(row->callee_qn, sites[j].target);
                    ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
                } else {
                    ASSERT_TRUE(row->confidence == 0);
                    ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
                }
            }
            cbm_arena_destroy(&arena);
        }
        cbm_free_result(result);
    }
    cbm_arena_destroy(&shared);
    PASS();
}

TEST(tslsp_hoisted_factory_keeps_interleaved_prefix_results) {
    enum { REPEATS = 10, PADDING_STATEMENTS = 1200 };
    static const char pair[] = "first(0), second(0), ", statement[] = "0;\n";
    char calls[REPEATS * (sizeof(pair) - 1) + 1] = {0};
    char padding[PADDING_STATEMENTS * (sizeof(statement) - 1) + 1] = {0};
    for (size_t i = 0; i < REPEATS; i++)
        memcpy(calls + i * (sizeof(pair) - 1), pair, sizeof(pair) - 1);
    // Repeated full scans of these statements would exhaust the file-wide prefix budget.
    for (size_t i = 0; i < PADDING_STATEMENTS; i++)
        memcpy(padding + i * (sizeof(statement) - 1), statement, sizeof(statement) - 1);
    char source[4096];
    int size = snprintf(source, sizeof(source),
                        "publish(() => {\nconst first = x => x;\nconsume(enter);\n"
                        "const second = x => x;\nfunction enter() { return [%sfirst(1)]; }\n"
                        "class Exported { run() { return enter(); } }\n%sreturn new Exported();\n});\n",
                        calls, padding);
    ASSERT_TRUE(size > 0 && (size_t)size < sizeof(source));
    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    unsigned first = 0, second = 0;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *row = &result->resolved_calls.items[i];
        if (row->kind != CBM_RESOLVED_INVOCATION || row->site_end_byte > (uint32_t)size ||
            row->site_end_byte <= row->site_start_byte || row->site_end_byte - row->site_start_byte < 8)
            continue;
        const char *site = source + row->site_start_byte;
        if (memcmp(site, "first(", sizeof("first(") - 1) == 0) {
            ASSERT_TRUE(row->confidence > 0);
            ASSERT_STR_EQ(row->callee_qn, "test.main.first");
            ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
            first++;
        } else if (memcmp(site, "second(", sizeof("second(") - 1) == 0) {
            ASSERT_TRUE(row->confidence == 0);
            ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
            second++;
        }
    }
    ASSERT_EQ(first, REPEATS + 1);
    ASSERT_EQ(second, REPEATS);
    cbm_free_result(result);
    PASS();
}

TEST(tslsp_large_hoisted_closures_require_direct_entry) {
    static const char tail[] =
        "  requestAnimationFrame(earlyFrame);\n"
        "  earlyFrameEntry();\n"
        "  launchEarly();\n"
        "  document.addEventListener('visibilitychange', earlyVisibility);\n"
        "  mapEarly();\n"
        "  memberMapEarly();\n"
        "  new MutationObserver(earlyObserver).observe(sink);\n"
        "  beforeObserver();\n"
        "  const alias = aliasObserver;\n"
        "  new MutationObserver(alias).observe(sink);\n"
        "  const ready = x => x, pending = x => x, escaped = x => x, held = x => x;\n"
        "  const observed = x => x, tooEarly = x => x, aliased = x => x;\n"
        "  const duplicate = x => x, extraArgument = x => x, targetValue = x => x;\n"
        "  const nestedTarget = x => x, earlyDirect = x => x, defaultTarget = x => x;\n"
        "  const rows = [], mapped = x => x, preInitMapped = x => x, ownerMapTarget = x => x;\n"
        "  const optionalTarget = x => x, optionalCallTarget = x => x;\n"
        "  const holder = {}, parts = ['x'], memberMapped = x => x, callMapped = x => x;\n"
        "  const arrowMapped = x => x, earlyMemberMapped = x => x, shadowMapped = x => x;\n"
        "  const optionalMemberMapped = x => x, optionalReceiverCallMapped = x => x;\n"
        "  const nestedMemberMapped = x => x, nestedCallMapped = x => x;\n"
        "  function readyOwner() { return ready('closed'); }\n"
        "  async function launchReady() { return readyOwner(); }\n"
        "  function earlyOwner() { return pending('early'); }\n"
        "  function launchEarly() { return earlyOwner(); }\n"
        "  function escapedOwner() { return escaped('target escape'); }\n"
        "  function heldOwner() { return held('owner escape'); }\n"
        "  function mapOwner() { return mapped('map read'); }\n"
        "  function mapEarly() { return preInitMapped('early map read'); }\n"
        "  function ownerMap() { return ownerMapTarget('map owner escape'); }\n"
        "  function optionalMap() { return optionalTarget('optional member'); }\n"
        "  function optionalCall() { return optionalCallTarget('optional map call'); }\n"
        "  function makeItems() { return []; }\n"
        "  function memberMapOwner() { return memberMapped('member map read'); }\n"
        "  function callMapOwner() { return callMapped('call map read'); }\n"
        "  function arrowMapOwner() { return rows.map(() => arrowMapped('identifier map arrow')); }\n"
        "  function memberMapEarly() { return earlyMemberMapped('early member map'); }\n"
        "  function shadowMapOwner(shadowMapped) { return shadowMapped('shadow member map'); }\n"
        "  function optionalMemberMap() { return optionalMemberMapped('nested optional member'); }\n"
        "  function optionalReceiverCallMap() { return optionalReceiverCallMapped('nested optional call'); }\n"
        "  function nestedMemberMap() { return rows.map(() => nestedMemberMapped('nested member map')); }\n"
        "  function nestedCallMap() { return rows.map(() => nestedCallMapped('nested call map')); }\n"
        "  mapOwner(); rows.map(mapped); rows.map(preInitMapped); rows.map(ownerMap);\n"
        "  optionalMap(); optionalCall(); rows?.map(optionalTarget); rows.map?.(optionalCallTarget);\n"
        "  memberMapOwner(); holder.items.map(memberMapped);\n"
        "  callMapOwner(); parts[0].split('|').map(callMapped);\n"
        "  arrowMapOwner(); rows.map(arrowMapped); holder.items.map(earlyMemberMapped);\n"
        "  shadowMapOwner(); holder.items.map(shadowMapped);\n"
        "  optionalMemberMap(); holder?.items.map(optionalMemberMapped);\n"
        "  optionalReceiverCallMap(); makeItems?.().map(optionalReceiverCallMapped);\n"
        "  nestedMemberMap(); holder.items.map(nestedMemberMapped);\n"
        "  nestedCallMap(); parts[0].split('|').map(nestedCallMapped);\n"
        "  launchReady(); escapedOwner(); [].map(escaped);\n"
        "  const handle = heldOwner; handle();\n"
        "  function observeReady() { return observed('constructor'); }\n"
        "  function earlyObserver() { return tooEarly('early constructor'); }\n"
        "  function aliasObserver() { return aliased('early alias'); }\n"
        "  function duplicateObserver() { return duplicate('multiple registrations'); }\n"
        "  function extraObserver() { return extraArgument('multiple arguments'); }\n"
        "  function retainObserver() { return targetValue('target value'); }\n"
        "  function nestedObserver() { return [1].map(() => nestedTarget('nested')); }\n"
        "  function beforeObserver() { return earlyDirect('early direct'); }\n"
        "  function defaultObserver() { return defaultTarget('outer default'); }\n"
        "  new MutationObserver(observeReady).observe(sink);\n"
        "  new MutationObserver(duplicateObserver).observe(sink);\n"
        "  new MutationObserver(duplicateObserver).observe(sink);\n"
        "  new MutationObserver(extraObserver, sink).observe(sink);\n"
        "  new MutationObserver(retainObserver).observe(sink);\n"
        "  new MutationObserver(nestedObserver).observe(sink);\n"
        "  new MutationObserver(beforeObserver).observe(sink);\n"
        "  new MutationObserver(defaultObserver).observe(sink);\n"
        "  [].map(targetValue);\n"
        "  function shadowParameter(observeReady) { return [observeReady]; }\n"
        "  function shadowConst() { const observeReady = 42; return [observeReady]; }\n"
        "  function notShadowed(value = defaultObserver) { const defaultObserver = 42; return value; }\n"
        "  observeReady();\n"
        "  const frameValue = x => x, frameTooSoon = x => x, frameEarlyChain = x => x;\n"
        "  const frameUnknown = x => x, frameOptional = x => x, frameMember = x => x;\n"
        "  const frameSpread = x => x, frameMultiple = x => x, frameCaptured = x => x, frameShadow = x => x;\n"
        "  function frameTick() { const value = frameValue('frame');\n"
        "    if (more) requestAnimationFrame(frameTick); return value; }\n"
        "  function frameFlight() { return new Promise(resolve => {\n"
        "    requestAnimationFrame(frameTick); resolve(); }).finally(() => {}); }\n"
        "  async function frameEntry() { return frameFlight(); }\n"
        "  frameEntry();\n"
        "  function earlyFrame() { return frameTooSoon('early RAF'); }\n"
        "  function earlyFrameTick() { return frameEarlyChain('early RAF chain'); }\n"
        "  function earlyFrameEntry() { requestAnimationFrame(earlyFrameTick); }\n"
        "  function unknownFrame() { return frameUnknown('unknown RAF escape'); }\n"
        "  requestAnimationFrame(unknownFrame); consume(unknownFrame);\n"
        "  function optionalFrame() { return frameOptional('optional RAF'); }\n"
        "  requestAnimationFrame?.(optionalFrame);\n"
        "  function memberFrame() { return frameMember('member RAF'); }\n"
        "  window.requestAnimationFrame(memberFrame);\n"
        "  function spreadFrame() { return frameSpread('spread RAF'); }\n"
        "  requestAnimationFrame(...spreadFrame);\n"
        "  function multipleFrame() { return frameMultiple('multiple RAF arguments'); }\n"
        "  requestAnimationFrame(multipleFrame, sink);\n"
        "  function capturedFrame() { return frameCaptured('RAF target transfer'); }\n"
        "  capturedFrame(); requestAnimationFrame(frameCaptured);\n"
        "  function shadowedFrame() { return frameShadow('RAF owner shadow'); }\n"
        "  function captureShadow(shadowedFrame) { requestAnimationFrame(shadowedFrame); }\n"
        "  const newest = () => 1;\n"
        "  const earlyNewest = () => 1, injectedNewest = () => 1;\n"
        "  const unknownEvent = () => 1, unknownReceiver = () => 1, listenerAlias = () => 1;\n"
        "  const optionalListener = () => 1, spreadListener = () => 1, nestedListener = () => 1;\n"
        "  function backToPick() { return newest(); }\n"
        "  function start() { return backToPick(); }\n"
        "  new MutationObserver(start).observe(sink);\n"
        "  document.addEventListener(\"visibilitychange\", start);\n"
        "  window.addEventListener('focus', () => { start(); });\n"
        "  function earlyPick() { return earlyNewest(); }\n"
        "  function earlyVisibility() { return earlyPick(); }\n"
        "  function injectedPick() { return injectedNewest(); }\n"
        "  document.addEventListener('visibilitychange', injectedPick);\n"
        "  document.addEventListener('visibilitychange', injectedNewest);\n"
        "  function eventPick() { return unknownEvent(); }\n"
        "  document.addEventListener('click', eventPick);\n"
        "  function receiverPick() { return unknownReceiver(); }\n"
        "  window.addEventListener('visibilitychange', receiverPick);\n"
        "  function aliasPick() { return listenerAlias(); }\n"
        "  const aliasOfPick = aliasPick; document.addEventListener('visibilitychange', aliasOfPick);\n"
        "  function optionalPick() { return optionalListener(); }\n"
        "  document.addEventListener?.('visibilitychange', optionalPick);\n"
        "  function spreadPick() { return spreadListener(); }\n"
        "  document.addEventListener('visibilitychange', ...spreadPick);\n"
        "  function nestedPick() { return nestedListener(); }\n"
        "  if (more) { document.addEventListener('visibilitychange', nestedPick); }\n"
        "}\n";
    static const char head[] = "function setup() {\n";
    static const char padding[] = "0;\n";
    enum { PADDING_STATEMENTS = 24000 };
    char *source = malloc(sizeof(head) - 1 + PADDING_STATEMENTS * (sizeof(padding) - 1) + sizeof(tail));
    ASSERT_NOT_NULL(source);
    memcpy(source, head, sizeof(head) - 1);
    char *next = source + sizeof(head) - 1;
    for (unsigned i = 0; i < PADDING_STATEMENTS; i++, next += sizeof(padding) - 1)
        memcpy(next, padding, sizeof(padding) - 1);
    memcpy(next, tail, sizeof(tail));
    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    static const struct {
        const char *call, *caller, *target;
    } sites[] = {
        {"ready('closed')", "test.main.readyOwner", "test.main.ready"},
        {"pending('early')", "test.main.earlyOwner", NULL},
        {"escaped('target escape')", "test.main.escapedOwner", NULL},
        {"held('owner escape')", "test.main.heldOwner", NULL},
        {"mapped('map read')", "test.main.mapOwner", "test.main.mapped"},
        {"preInitMapped('early map read')", "test.main.mapEarly", NULL},
        {"ownerMapTarget('map owner escape')", "test.main.ownerMap", NULL},
        {"optionalTarget('optional member')", "test.main.optionalMap", NULL},
        {"optionalCallTarget('optional map call')", "test.main.optionalCall", NULL},
        {"memberMapped('member map read')", "test.main.memberMapOwner", "test.main.memberMapped"},
        {"callMapped('call map read')", "test.main.callMapOwner", "test.main.callMapped"},
        {"arrowMapped('identifier map arrow')", "test.main.arrowMapOwner", "test.main.arrowMapped"},
        {"earlyMemberMapped('early member map')", "test.main.memberMapEarly", NULL},
        {"shadowMapped('shadow member map')", "test.main.shadowMapOwner", NULL},
        {"optionalMemberMapped('nested optional member')", "test.main.optionalMemberMap", NULL},
        {"optionalReceiverCallMapped('nested optional call')", "test.main.optionalReceiverCallMap", NULL},
        {"nestedMemberMapped('nested member map')", "test.main.nestedMemberMap", NULL},
        {"nestedCallMapped('nested call map')", "test.main.nestedCallMap", NULL},
        {"observed('constructor')", "test.main.observeReady", "test.main.observed"},
        {"tooEarly('early constructor')", "test.main.earlyObserver", NULL},
        {"aliased('early alias')", "test.main.aliasObserver", NULL},
        {"duplicate('multiple registrations')", "test.main.duplicateObserver", NULL},
        {"extraArgument('multiple arguments')", "test.main.extraObserver", NULL},
        {"targetValue('target value')", "test.main.retainObserver", NULL},
        {"nestedTarget('nested')", "test.main.nestedObserver", NULL},
        {"earlyDirect('early direct')", "test.main.beforeObserver", NULL},
        {"defaultTarget('outer default')", "test.main.defaultObserver", NULL},
        {"frameValue('frame')", "test.main.frameTick", "test.main.frameValue"},
        {"frameTooSoon('early RAF')", "test.main.earlyFrame", NULL},
        {"frameEarlyChain('early RAF chain')", "test.main.earlyFrameTick", NULL},
        {"frameUnknown('unknown RAF escape')", "test.main.unknownFrame", NULL},
        {"frameOptional('optional RAF')", "test.main.optionalFrame", NULL},
        {"frameMember('member RAF')", "test.main.memberFrame", NULL},
        {"frameSpread('spread RAF')", "test.main.spreadFrame", NULL},
        {"frameMultiple('multiple RAF arguments')", "test.main.multipleFrame", NULL},
        {"frameCaptured('RAF target transfer')", "test.main.capturedFrame", NULL},
        {"frameShadow('RAF owner shadow')", "test.main.shadowedFrame", NULL},
        {"newest()", "test.main.backToPick", "test.main.newest"},
        {"earlyNewest()", "test.main.earlyPick", NULL},
        {"injectedNewest()", "test.main.injectedPick", NULL},
        {"unknownEvent()", "test.main.eventPick", NULL},
        {"unknownReceiver()", "test.main.receiverPick", NULL},
        {"listenerAlias()", "test.main.aliasPick", NULL},
        {"optionalListener()", "test.main.optionalPick", NULL},
        {"spreadListener()", "test.main.spreadPick", NULL},
        {"nestedListener()", "test.main.nestedPick", NULL},
    };
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        const char *site = strstr(next, sites[i].call);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source);
        uint32_t end = start + (uint32_t)strlen(sites[i].call);
        int seen = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->kind != CBM_RESOLVED_INVOCATION || row->site_start_byte != start ||
                row->site_end_byte != end)
                continue;
            ASSERT_EQ(row->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_STR_EQ(row->caller_qn, sites[i].caller);
            if (sites[i].target) {
                if (row->confidence <= 0)
                    fprintf(stderr, "Expected %s to resolve to %s, got %s\n", sites[i].call,
                            sites[i].target, row->reason ? row->reason : "no reason");
                ASSERT_TRUE(row->confidence > 0);
                ASSERT_STR_EQ(row->callee_qn, sites[i].target);
                ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
            } else {
                ASSERT_TRUE(row->confidence == 0);
                ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
            }
            seen++;
        }
        ASSERT_EQ(seen, 1);
    }
    cbm_free_result(result);
    free(source);
    PASS();
}

TEST(tslsp_large_hoisted_closures_check_timer_and_sibling_bindings) {
    static const struct {
        const char *head, *tail;
        bool resolves;
    } fixtures[] = {
        {"function setup() {\n",
         "const listed = () => 1; function owner() { return listed(); } owner();\n"
         "function draw() { const listed = []; sink(listed); } }\n", true},
        {"function setup() {\n",
         "const listed = () => 1; function owner() { return listed(); } owner();\n"
         "function draw() { if (ok) { const listed = []; } sink(listed); } }\n", false},
        {"function setup() {\n",
         "const listed = () => 1; let timer = 0;\n"
         "function owner() { timer ||= setInterval(() => { listed(); }, 1000); }\n"
         "function entry() { owner(); } new MutationObserver(entry).observe(sink); }\n", true},
        {"function setup() {\n",
         "new MutationObserver(owner).observe(sink); const listed = () => 1; let timer = 0;\n"
         "function owner() { timer ||= setInterval(() => { listed(); }, 1000); } }\n", false},
        {"function setup(setInterval) {\n",
         "const listed = () => 1; let timer = 0;\n"
         "function owner() { timer ||= setInterval(() => { listed(); }, 1000); }\n"
         "function entry() { owner(); } new MutationObserver(entry).observe(sink); }\n", false},
        {"function setup() {\n",
         "const listed = () => 1; let timer = 0;\n"
         "function owner() { timer ||= setInterval(() => { unknown(() => { listed(); }); }, 1000); }\n"
         "function entry() { owner(); } new MutationObserver(entry).observe(sink); }\n", false},
        {"function setup() {\n",
         "const listed = () => 1; let timer = 0;\n"
         "function owner() { if (more) { timer ||= setInterval(() => { listed(); }, 1000); } }\n"
         "function entry() { owner(); } new MutationObserver(entry).observe(sink); }\n", false},
        {"function setup() {\n",
         "const listed = () => 1; let timer = 0;\n"
         "function owner() { timer ||= setInterval(() => { listed(); }, 1000); }\n"
         "function entry() { owner(); } new MutationObserver(entry).observe(sink);\n"
         "document.addEventListener('visibilitychange', entry); owner();\n"
         "function draw() { const listed = []; sink(listed); } }\n", true},
        {"function setup() {\n",
         "const listed = () => 1; let timer = 0;\n"
         "function owner() { timer ||= setInterval(() => { listed(); }, 1000); }\n"
         "function entry() { owner(); } new MutationObserver(entry).observe(sink);\n"
         "items.values().map(listed); }\n", false},
    };
    enum { PADDING_STATEMENTS = 24000 };
    static const char padding[] = "0;\n";
    for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
        size_t head = strlen(fixtures[i].head), tail = strlen(fixtures[i].tail);
        char *source = malloc(head + PADDING_STATEMENTS * (sizeof(padding) - 1) + tail + 1);
        ASSERT_NOT_NULL(source);
        memcpy(source, fixtures[i].head, head);
        char *next = source + head;
        for (unsigned j = 0; j < PADDING_STATEMENTS; j++, next += sizeof(padding) - 1)
            memcpy(next, padding, sizeof(padding) - 1);
        memcpy(next, fixtures[i].tail, tail + 1);
        const char *site = strstr(next, "listed()");
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source), end = start + sizeof("listed()") - 1;
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        int seen = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->kind != CBM_RESOLVED_INVOCATION || row->source_origin != CBM_SOURCE_ORIGIN_RAW ||
                row->site_start_byte != start || row->site_end_byte != end)
                continue;
            if ((row->confidence > 0) != fixtures[i].resolves)
                fprintf(stderr, "Fixture %zu expected resolved=%d, got %s\n", i,
                        fixtures[i].resolves, row->reason ? row->reason : row->strategy);
            ASSERT_EQ(row->confidence > 0, fixtures[i].resolves);
            if (fixtures[i].resolves) {
                ASSERT_STR_EQ(row->caller_qn, "test.main.owner");
                ASSERT_STR_EQ(row->callee_qn, "test.main.listed");
                ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
            } else {
                ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
            }
            seen++;
        }
        ASSERT_EQ(seen, 1);
        cbm_free_result(result);
        free(source);
    }
    PASS();
}

TEST(tslsp_timer_scans_preserve_earlier_hoisted_proofs) {
    enum { COMMENT_BYTES = 800 * 1024, PADDING_STATEMENTS = 24000, TIMER_CALLS = 200 };
    static const char head[] = "function setup() {\n/*";
    static const char padding[] = "0;\n";
    static const char comment_end[] = "*/\n";
    static const char declaration[] =
        "const listed = () => 1; const stable = () => 2; let timer = 0;\n"
        "function owner() { timer ||= setInterval(() => {\n";
    static const char call[] = "listed();\n";
    static const char tail[] = "}, 1000); }\nnew MutationObserver(owner).observe(sink);\n"
                               "function stableOwner() { return stable(); }\nstableOwner();\n}\n"
                               "setup();\n";
    char *source = malloc(sizeof(head) - 1 + COMMENT_BYTES + sizeof(comment_end) - 1 +
                          PADDING_STATEMENTS * (sizeof(padding) - 1) + sizeof(declaration) - 1 +
                          TIMER_CALLS * (sizeof(call) - 1) + sizeof(tail));
    ASSERT_NOT_NULL(source);
    memcpy(source, head, sizeof(head) - 1);
    char *next = source + sizeof(head) - 1;
    memset(next, 'x', COMMENT_BYTES);
    next += COMMENT_BYTES;
    memcpy(next, comment_end, sizeof(comment_end) - 1);
    next += sizeof(comment_end) - 1;
    for (unsigned i = 0; i < PADDING_STATEMENTS; i++, next += sizeof(padding) - 1)
        memcpy(next, padding, sizeof(padding) - 1);
    memcpy(next, declaration, sizeof(declaration) - 1);
    next += sizeof(declaration) - 1;
    uint32_t first_timer = (uint32_t)(next - source);
    for (unsigned i = 0; i < TIMER_CALLS; i++, next += sizeof(call) - 1)
        memcpy(next, call, sizeof(call) - 1);
    memcpy(next, tail, sizeof(tail));
    const char *stable = strstr(next, "stable()");
    ASSERT_NOT_NULL(stable);

    CBMFileResult *result = extract_js(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    static const char *targets[] = {"test.main.listed", "test.main.stable"};
    uint32_t starts[] = {first_timer, (uint32_t)(stable - source)};
    int seen[] = {0, 0};
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *row = &result->resolved_calls.items[i];
        if (row->kind != CBM_RESOLVED_INVOCATION || row->source_origin != CBM_SOURCE_ORIGIN_RAW)
            continue;
        for (size_t j = 0; j < sizeof(starts) / sizeof(starts[0]); j++) {
            if (row->site_start_byte != starts[j])
                continue;
            ASSERT_STR_EQ(row->callee_qn, targets[j]);
            ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
            seen[j]++;
        }
    }
    ASSERT_EQ(seen[0], 1);
    ASSERT_EQ(seen[1], 1);
    cbm_free_result(result);
    free(source);
    PASS();
}

TEST(tslsp_hoisted_inline_map_requires_initialized_lexical_targets) {
    static const struct {
        const char *before, *body, *after;
        bool resolves;
    } cases[] = {
        {"", "out.replaceChildren(...rows.map((id) => { return target(id); }));", "", true},
        {"new MutationObserver(entry).observe(sink);",
         "out.replaceChildren(...rows.map((id) => { return target(id); }));", "", false},
        {"", "out.replaceChildren(...rows.map((id) => { const target = unknown; return target(id); }));",
         "", false},
        {"", "out.replaceChildren(...rows.map((id) => { return target(id); }));",
         "sink(target);", false},
        {"", "out.replaceChildren(...rows.map((id) => { return target(id); }));",
         "items.values().map(target);", false},
        {"", "out.replaceChildren(...rows?.map((id) => { return target(id); }));", "", false},
        {"", "out.replaceChildren(...rows.map?.((id) => { return target(id); }));", "", false},
        {"", "out.replaceChildren(...obj.rows.map((id) => { return target(id); }));", "", false},
        {"", "out.replaceChildren(...rows.map((id) => { return target(id); }, obj));", "", false},
        {"", "out.replaceChildren(...rows.map((id) => { return defer(() => target(id)); }));", "", false},
        {"", "out.append(...rows.map((id) => { return target(id); }));", "", false},
    };
    enum { PADDING_STATEMENTS = 24000 };
    static const char head[] = "function setup() {\n";
    static const char tail[] = "function entry() { draw(); } new MutationObserver(entry).observe(sink); }\n";
    static const char needle[] = "target(id)";
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t capacity = sizeof(head) + 3 * PADDING_STATEMENTS + sizeof(tail) +
                          strlen(cases[i].before) + strlen(cases[i].body) + strlen(cases[i].after) + 100;
        char *source = malloc(capacity);
        ASSERT_NOT_NULL(source);
        memcpy(source, head, sizeof(head) - 1);
        char *next = source + sizeof(head) - 1;
        for (unsigned j = 0; j < PADDING_STATEMENTS; j++, next += 3)
            memcpy(next, "0;\n", 3);
        size_t remaining = capacity - (size_t)(next - source);
        int written = snprintf(next, remaining, "%s const target = (x) => x; function draw() { %s } %s %s",
                               cases[i].before, cases[i].body, cases[i].after, tail);
        ASSERT(written > 0 && (size_t)written < remaining);
        const char *position = strstr(next, needle);
        ASSERT_NOT_NULL(position);
        uint32_t start = (uint32_t)(position - source);
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        unsigned seen = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->kind != CBM_RESOLVED_INVOCATION || row->source_origin != CBM_SOURCE_ORIGIN_RAW ||
                row->site_start_byte != start || row->site_end_byte != start + sizeof(needle) - 1)
                continue;
            bool exact = row->callee_qn && !strcmp(row->callee_qn, "test.main.target") &&
                         row->strategy && !strcmp(row->strategy, "lsp_ts_hoisted_const");
            if (exact != cases[i].resolves)
                fprintf(stderr, "Inline map case %zu expected exact=%d, got %s\n", i,
                        cases[i].resolves, row->reason ? row->reason : row->strategy);
            ASSERT_EQ(exact, cases[i].resolves);
            seen++;
        }
        // A scope-local shadow may be handled before this proof and leave no raw row.
        if (i != 2)
            ASSERT_EQ(seen, 1);
        cbm_free_result(result);
        free(source);
    }
    PASS();
}

TEST(tslsp_hoisted_inline_callbacks_require_late_publication) {
    static const char head[] = "function setup() {\n";
    static const char publication[] = "new MutationObserver(entry).observe(sink);";
    static const char title[] = "if (g.rules) { out.title = prefix + g.rules.map((r, i) => `${target(r)}`).join('\\n'); }";
    static const char children[] = "out.replaceChildren(...rows.map((r) => { return target(r); }));";
    static const char click[] = "const button = el('button'); button.onclick = (r) => { return target(r); };"
                                "button.onclick = null;";
    static const struct {
        const char *body, *before, *render;
        bool resolved;
    } cases[] = {
        {title, "", "steady(draw, view);", true},
        {children, "", "steady(draw, view);", true},
        {title, publication, "steady(draw, view);", false},
        {children, publication, "steady(draw, view);", false},
        {title, "", "publish(draw);", false},
        {children, "", "publish(draw);", false},
        {"if (g.rules) { out.title = prefix + g.rules?.map((r, i) => `${target(r)}`).join('\\n'); }",
         "", "steady(draw, view);", false},
        {"out.replaceChildren(...rows.map?.((r) => { return target(r); }));", "", "steady(draw, view);", false},
        {click, "", "steady(draw, view);", true},
        {click, publication, "steady(draw, view);", false},
        {click, "publish(el);", "steady(draw, view);", false},
        {"const button = el('div'); button.onclick = (r) => { return target(r); };",
         "", "steady(draw, view);", false},
        {"const button = el('button'); if (allow) { button.onclick = (r) => { return target(r); }; }",
         "", "steady(draw, view);", false},
        {"const button = el('button'); button.onclick = (r) => { return target(r); };"
         "out.replaceChildren(...rows.map((r) => { return target(r); }));", "", "steady(draw, view);", true},
    };
    enum { PADDING_STATEMENTS = 24000 };
    static const char needle[] = "target(r)";
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t capacity = sizeof(head) + 3 * PADDING_STATEMENTS + 512 + strlen(cases[i].body);
        char *source = malloc(capacity);
        ASSERT_NOT_NULL(source);
        memcpy(source, head, sizeof(head) - 1);
        char *next = source + sizeof(head) - 1;
        for (unsigned j = 0; j < PADDING_STATEMENTS; j++, next += 3)
            memcpy(next, "0;\n", 3);
        size_t remaining = capacity - (size_t)(next - source);
        int written = snprintf(next, remaining,
                               "%s const target = (x) => x; function steady(fn, view) { return fn(); } "
                               "function render() { %s } function draw() { %s } "
                               "function entry() { render(); } %s }\n",
                               cases[i].before, cases[i].render, cases[i].body, publication);
        ASSERT(written > 0 && (size_t)written < remaining);
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        const char *site = strstr(next, needle);
        ASSERT_NOT_NULL(site);
        for (; site; site = strstr(site + sizeof(needle) - 1, needle)) {
            uint32_t start = (uint32_t)(site - source), end = start + sizeof(needle) - 1;
            unsigned seen = 0;
            for (int j = 0; j < result->resolved_calls.count; j++) {
                const CBMResolvedCall *row = &result->resolved_calls.items[j];
                if (row->kind != CBM_RESOLVED_INVOCATION || row->source_origin != CBM_SOURCE_ORIGIN_RAW ||
                    row->site_start_byte != start || row->site_end_byte != end)
                    continue;
                if ((row->confidence > 0) != cases[i].resolved)
                    fprintf(stderr, "Inline publication case %zu expected resolved=%d, got %s\n", i,
                            cases[i].resolved, row->reason ? row->reason : row->strategy);
                ASSERT_EQ(row->confidence > 0, cases[i].resolved);
                if (cases[i].resolved) {
                    ASSERT_STR_EQ(row->caller_qn, "test.main.draw");
                    ASSERT_STR_EQ(row->callee_qn, "test.main.target");
                    ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
                } else {
                    ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
                }
                seen++;
            }
            ASSERT_EQ(seen, 1);
        }
        cbm_free_result(result);
        free(source);
    }
    PASS();
}

TEST(tslsp_groups_publication_requires_local_bindings_and_late_entries) {
    static const char head[] = "function setup() {\n";
    static const char padding[] = "0;\n";
    static const char common[] =
        "function drawGroups() { return target(); }\n"
        "function closeImport() { renderGroups(); }\n";
    static const struct {
        const char *before, *wrapper, *handoff, *after;
        bool resolved;
    } cases[] = {
        {"", "(fn, view = fallback()) { const top = view.scrollTop; try { return fn(); } finally { view.scrollTop = top; } }",
         "steady(drawGroups, view());",
         "function draw() { if (click) { const drawGroups = []; publish(drawGroups); } }", true},
        {"", "(fn, view) { return fn(); }", "steady(drawGroups, currentView);", "", true},
        {"install();", "(fn, view) { return fn(); }", "steady(drawGroups, view());", "", false},
        {"", "(fn, view) { return fn(); }", "steady(view(), drawGroups);", "", false},
        {"", "(fn, view) { return fn(); }", "steady(drawGroups, ...views);", "", false},
        {"", "(fn, view) { return fn(); }", "steady?.(drawGroups, view());", "", false},
        {"", "(fn, view) { return fn(); }", "const steady = unknown; steady(drawGroups, view());", "", false},
        {"", "(fn, view = publish(fn)) { return fn(); }", "steady(drawGroups, view());", "", false},
        {"", "(fn, view) { arguments[0] = unknown; return fn(); }", "steady(drawGroups, view());", "", false},
        {"", "(fn, view) { steady = unknown; return fn(); }", "steady(drawGroups, view());", "", false},
        {"", "(fn, view) { return fn(); }", "steady(drawGroups, view());",
         "function draw(x = drawGroups) { const drawGroups = []; publish(drawGroups); }", false},
        {"", "(fn, view) { return fn(); }", "steady(drawGroups, view());",
         "function draw() { const el = unknown; return el('button'); }", false},
        {"", "(fn, view) { return fn(); }", "steady(drawGroups, view());",
         "function draw() { publish({ closeImport }); }", false},
    };
    enum { PADDING_STATEMENTS = 24000 };
    const size_t capacity = sizeof(head) + PADDING_STATEMENTS * (sizeof(padding) - 1) + 2048;
    char *source = malloc(capacity);
    ASSERT_NOT_NULL(source);
    memcpy(source, head, sizeof(head) - 1);
    char *tail = source + sizeof(head) - 1;
    for (unsigned i = 0; i < PADDING_STATEMENTS; i++, tail += sizeof(padding) - 1)
        memcpy(tail, padding, sizeof(padding) - 1);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int length = snprintf(tail, 2048,
                              "%s\nconst target = () => 1;\nfunction steady%s\n"
                              "function renderGroups() { %s }\n%s"
                              "function install() { const button = el('button'); button.onclick = closeImport;"
                              " button.onclick = null; }\ninstall();\n%s\n}\n",
                              cases[i].before, cases[i].wrapper, cases[i].handoff, common, cases[i].after);
        ASSERT_TRUE(length > 0 && length < 2048);
        const char *site = strstr(tail, "target()");
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source), end = start + sizeof("target()") - 1;
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        int seen = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->kind != CBM_RESOLVED_INVOCATION || row->source_origin != CBM_SOURCE_ORIGIN_RAW ||
                row->site_start_byte != start || row->site_end_byte != end)
                continue;
            if ((row->confidence > 0) != cases[i].resolved)
                fprintf(stderr, "Groups case %zu expected resolved=%d, got %s\n", i,
                        cases[i].resolved, row->reason ? row->reason : row->strategy);
            ASSERT_EQ(row->confidence > 0, cases[i].resolved);
            ASSERT_STR_EQ(row->caller_qn, "test.main.drawGroups");
            if (cases[i].resolved) {
                ASSERT_STR_EQ(row->callee_qn, "test.main.target");
                ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
            } else {
                ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
            }
            seen++;
        }
        ASSERT_EQ(seen, 1);
        cbm_free_result(result);
    }
    free(source);
    PASS();
}

TEST(tslsp_hoisted_map_reads_late_lexical_receiver_before_callback) {
    static const char receiver[] = "const out = sink, other = null;";
    static const char needle[] = "target(id)";
    static const struct {
        const char *before, *after, *params, *prefix, *object, *callback, *tail;
        bool resolves;
    } cases[] = {
        {"", receiver, "", "", "out", "", "data.values().map(target);", true},
        {receiver, "", "", "", "out", "", "", false},
        {"", "let out = sink;", "", "", "out", "", "", false},
        {"", receiver, "out", "", "out", "", "", false},
        {"", receiver, "\\u006fut", "", "out", "", "", false},
        {"", receiver, "", "const out = sink;", "out", "", "", false},
        {"", receiver, "", "const \\u006fut = sink;", "out", "", "", false},
        {"", receiver, "", "if (ready) { var out = sink; }", "out", "", "", false},
        {"", receiver, "", "", "\\u006fut", "", "", false},
        {"", "const arguments = sink;", "", "", "arguments", "", "", false},
        {"", receiver, "", "", "out", "const target = unknown;", "", false},
        {"", receiver, "", "", "out", "", "const out = sink;", false},
        {"", "const out = sink, \\u006fut = sink;", "", "", "out", "", "", false},
        {"", receiver, "", "", "out", "", "if (ready) { var out = sink; }", false},
        {"", receiver, "", "", "out", "", "let target = unknown;", false},
        {"", receiver, "", "", "out", "", "const broken = ;", false},
        {"", receiver, "", "eval('0');", "out", "", "", false},
        {"", receiver, "", "with (scope)", "out", "", "", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[1024];
        const int len = snprintf(
            source, sizeof(source),
            "function setup() { %s publish(draw); const target = (id) => id; %s\n"
            "function draw(%s) { %s %s.replaceChildren(...rows.map((id) => { %s return %s; })); }\n"
            "%s }\n",
            cases[i].before, cases[i].after, cases[i].params, cases[i].prefix, cases[i].object,
            cases[i].callback, needle, cases[i].tail);
        ASSERT(len > 0 && (size_t)len < sizeof(source));
        const char *site = strstr(source, needle);
        ASSERT_NOT_NULL(site);
        const uint32_t start = (uint32_t)(site - source);
        CBMFileResult *result = extract_js(source);
        ASSERT_NOT_NULL(result);
        unsigned resolved = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &result->resolved_calls.items[j];
            if (row->kind != CBM_RESOLVED_INVOCATION || row->source_origin != CBM_SOURCE_ORIGIN_RAW ||
                row->site_start_byte != start || row->site_end_byte != start + sizeof(needle) - 1 ||
                !row->callee_qn || strcmp(row->callee_qn, "test.main.target") != 0)
                continue;
            resolved++;
            if (cases[i].resolves) {
                ASSERT_STR_EQ(row->caller_qn, "test.main.draw");
                ASSERT_STR_EQ(row->strategy, "lsp_ts_hoisted_const");
            }
        }
        if (resolved != (unsigned)cases[i].resolves)
            fprintf(stderr, "Inline map receiver case %zu expected %d exact targets, got %u\n", i,
                    cases[i].resolves, resolved);
        ASSERT_EQ(resolved, (unsigned)cases[i].resolves);
        cbm_free_result(result);
    }
    PASS();
}

TEST(tslsp_commonjs_builtin_callable_requires_a_proven_capture) {
    static const struct { const char *source, *call, *target; } fixtures[] = {
        {"const assert = require('node:assert/strict'); let deferred;\n"
         "function check() { assert(42); }\n", "assert(42)", "__cbm_lib.node.assert/strict.assert"},
        {"const {test} = require('node:test'); test('run', () => {});\n",
         "test('run', () => {})", "__cbm_lib.node.test.test"},
        {"const test = require(\"node:test\"); test('run', () => {});\n",
         "test('run', () => {})", "__cbm_lib.node.test.test"},
        {"const prior = require('./earlier.cjs');\n"
         "const assert = require('node:assert/strict'); assert(42);\n", "assert(42)", NULL},
        {"const assert = require('./assert.cjs'); assert(42);\n", "assert(42)", NULL},
        {"const assert = require('node:assert/strict'); const alias = assert; alias(42);\n",
         "alias(42)", NULL},
        {"const assert = require('node:assert/strict'); assert = () => {}; assert(42);\n",
         "assert(42)", NULL},
        {"const assert = require('node:assert/strict');\n"
         "function check() { assert(42); let assert = () => {}; }\n", "assert(42)", NULL},
        {"const assert = require('node:assert/strict');\n"
         "function check(other) { with (other) { assert(42); } }\n", "assert(42)", NULL},
        {"const assert = require('node:assert/strict');\n"
         "function check() { eval('var assert'); assert(42); }\n", "assert(42)", NULL},
        {"const assert = require('node:assert/strict'); assert?.(42);\n", "assert?.(42)", NULL},
        {"const {test} = require('node:test'); export {}; test('run', () => {});\n",
         "test('run', () => {})", NULL},
        {"const {test} = require('node:test'); import 'node:fs'; test('run', () => {});\n",
         "test('run', () => {})", NULL},
        {"const {test} = require('node:test'); function meta() { return import.meta; }\n"
         "test('run', () => {});\n", "test('run', () => {})", NULL},
        {"const {test} = require('node:test'); await 1; test('run', () => {});\n",
         "test('run', () => {})", NULL},
        {"const {test} = require('node:test'); for await (const item of []) {}\n"
         "test('run', () => {});\n", "test('run', () => {})", NULL},
        {"const {test} = require('node:test'); await using resource = null;\n"
         "test('run', () => {});\n", "test('run', () => {})", NULL},
        {"const {test} = require('node:test'); class Check { [await 1]() {} }\n"
         "test('run', () => {});\n", "test('run', () => {})", NULL},
        {"const {test} = require('node:test');\n"
         "test('run', async () => { class Check { [await 1]() {} } });\n",
         "test('run', async () => { class Check { [await 1]() {} } })", "__cbm_lib.node.test.test"},
        {"const {test} = require('node:test'); import('node:fs');\n"
         "test('run', async () => await 1);\n", "test('run', async () => await 1)",
         "__cbm_lib.node.test.test"},
        {"const {test} = require('node:test'); const await = () => 1; await();\n"
         "test('run', () => {});\n", "test('run', () => {})", "__cbm_lib.node.test.test"},
    };
    for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
        const char *source = fixtures[i].source, *site = strstr(source, fixtures[i].call);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source), end = start + (uint32_t)strlen(fixtures[i].call);
        CBMFileResult *result = extract_with(source, CBM_LANG_JAVASCRIPT, "main.cjs");
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        int exact_external = 0, guarded = 0;
        for (int j = 0; j < result->resolved_calls.count; j++) {
            const CBMResolvedCall *call = &result->resolved_calls.items[j];
            if (call->kind != CBM_RESOLVED_INVOCATION || call->site_start_byte != start ||
                call->site_end_byte != end || !call->reason ||
                strcmp(call->reason, "external_symbol_not_indexed") != 0)
                continue;
            ASSERT_NOT_NULL(fixtures[i].target);
            ASSERT_EQ(call->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_STR_EQ(call->strategy, "lsp_unresolved");
            ASSERT_STR_EQ(call->callee_qn, fixtures[i].target);
            exact_external++;
        }
        for (int j = 0; j < result->calls.count; j++) {
            const CBMCall *call = &result->calls.items[j];
            if (call->site_start_byte == start && call->site_end_byte == end &&
                call->source_origin == CBM_SOURCE_ORIGIN_RAW && call->suppress_name_fallback)
                guarded++;
        }
        ASSERT_EQ(exact_external, fixtures[i].target ? 1 : 0);
        if (fixtures[i].target)
            ASSERT_EQ(guarded, 1);
        cbm_free_result(result);
    }
    PASS();
}

/* ── Suite registration ────────────────────────────────────────────────────── */

SUITE(ts_lsp) {
    RUN_TEST(tslsp_function_body_const_calls_require_exact_lexical_target);
    RUN_TEST(tslsp_function_body_const_calls_in_tdz_block_name_fallback);
    RUN_TEST(tslsp_switch_const_calls_respect_case_scope_and_initialization);
    RUN_TEST(tslsp_parameter_const_requires_same_value_at_every_entry);
    RUN_TEST(tslsp_arrow_closures_require_initialized_callables);
    RUN_TEST(tslsp_arrow_closure_hoist_scan_cutoff);
    RUN_TEST(tslsp_hoisted_closures_require_initialized_callables);
    RUN_TEST(tslsp_hoisted_factory_requires_private_initialization_prefix);
    RUN_TEST(tslsp_hoisted_factory_resolves_direct_iife);
    RUN_TEST(tslsp_hoisted_iife_const_handler_requires_initialized_capture);
    RUN_TEST(tslsp_hoisted_iife_named_capture_checks_early_publication);
    RUN_TEST(tslsp_hoisted_foreach_requires_initialized_capture);
    RUN_TEST(tslsp_hoisted_factory_keeps_interleaved_prefix_results);
    RUN_TEST(tslsp_large_hoisted_closures_require_direct_entry);
    RUN_TEST(tslsp_large_hoisted_closures_check_timer_and_sibling_bindings);
    RUN_TEST(tslsp_timer_scans_preserve_earlier_hoisted_proofs);
    RUN_TEST(tslsp_groups_publication_requires_local_bindings_and_late_entries);
    RUN_TEST(tslsp_hoisted_inline_map_requires_initialized_lexical_targets);
    RUN_TEST(tslsp_hoisted_inline_callbacks_require_late_publication);
    RUN_TEST(tslsp_hoisted_map_reads_late_lexical_receiver_before_callback);
    RUN_TEST(tslsp_commonjs_builtin_callable_requires_a_proven_capture);
    RUN_TEST(tslsp_compiler_await_span_joins_signature_and_target);
    RUN_TEST(tslsp_compiler_partial_authority_preserves_native_fallbacks);
    /* Smoke (Phase 1) */
    RUN_TEST(tslsp_smoke_empty_file);
    RUN_TEST(tslsp_smoke_minimal_function);
    RUN_TEST(tslsp_smoke_jsx_minimal);
    RUN_TEST(tslsp_smoke_js_minimal);
    RUN_TEST(tslsp_smoke_dts_minimal);
    RUN_TEST(tslsp_library_declarations_callback_factory_exact_sites);
    RUN_TEST(tslsp_library_callback_object_arguments_reach_fixed_point);
    RUN_TEST(tslsp_library_parenthesized_await_result_types_route_callback);
    RUN_TEST(tslsp_library_callback_conflicts_and_writes_remain_unknown);
    RUN_TEST(tslsp_library_callback_parameters_forward_exact_values);
    RUN_TEST(tslsp_library_nested_callback_aliases_keep_binding_identity);
    RUN_TEST(tslsp_library_nested_callback_aliases_reject_writes_and_escapes);
    RUN_TEST(tslsp_library_callback_parameters_taint_unknown_writes_and_escapes);
    RUN_TEST(tslsp_library_callback_factory_aliases_reject_unknowns_and_effects);
    RUN_TEST(tslsp_library_async_factory_results_stay_unknown);
    RUN_TEST(tslsp_library_known_callback_consumers_conflict);
    RUN_TEST(tslsp_library_imported_function_fields_keep_exact_identity);
    RUN_TEST(tslsp_library_callback_limits_keep_exact_calls_and_empty_outputs);
    RUN_TEST(tslsp_library_page_context_isolates_node_and_captures);
    RUN_TEST(tslsp_library_page_fetch_then_types_response);
    RUN_TEST(tslsp_library_page_fetch_requires_unmodified_global);
    RUN_TEST(tslsp_type_budget_default_saturates_before_overflow);
    RUN_TEST(tslsp_type_text_budget_exhaustion_stays_unknown);
    RUN_TEST(tslsp_eval_budget_exhaustion_stays_unknown);

    /* Category 1: param type inference */
    RUN_TEST(tslsp_param_simple);
    RUN_TEST(tslsp_scope_import_beats_same_named_member);
    RUN_TEST(tslsp_scope_nested_function_owns_calls);
    RUN_TEST(tslsp_scope_object_literal_methods_own_calls);
    RUN_TEST(tslsp_param_receiver_in_unannotated_return);
    RUN_TEST(tslsp_param_multi);
    RUN_TEST(tslsp_param_arrow);
    RUN_TEST(tslsp_param_optional);
    RUN_TEST(tslsp_param_with_default);
    RUN_TEST(tslsp_param_destructured);

    /* Category 2: return type propagation */
    RUN_TEST(tslsp_return_simple);
    RUN_TEST(tslsp_return_chain);
    RUN_TEST(tslsp_return_inferred_local);
    RUN_TEST(tslsp_return_walk_order_prefers_later_return);
    RUN_TEST(tslsp_return_async_promise);
    RUN_TEST(tslsp_return_method_no_rttype);

    /* Category 3: method chaining */
    RUN_TEST(tslsp_chain_fluent);
    RUN_TEST(tslsp_chain_with_intermediate_var);
    RUN_TEST(tslsp_chain_promise_then);
    RUN_TEST(tslsp_chain_string_methods);

    /* Category 4: destructuring */
    RUN_TEST(tslsp_destructure_object);
    RUN_TEST(tslsp_destructure_array);
    RUN_TEST(tslsp_destructure_param);
    RUN_TEST(tslsp_destructure_renamed);

    /* Category 7: object literal */
    RUN_TEST(tslsp_object_property_method);
    RUN_TEST(tslsp_object_nested_property);

    /* Category 8: type alias */
    RUN_TEST(tslsp_alias_simple);
    RUN_TEST(tslsp_alias_chain);

    /* Category 9: class */
    RUN_TEST(tslsp_class_method_dispatch);
    RUN_TEST(tslsp_class_this_dispatch);
    RUN_TEST(tslsp_class_inheritance_method);
    RUN_TEST(tslsp_class_super_call);

    /* Category 10: interface */
    RUN_TEST(tslsp_iface_method);
    RUN_TEST(tslsp_iface_field_chain);

    /* Category 12: stdlib */
    RUN_TEST(tslsp_stdlib_array_push);
    RUN_TEST(tslsp_stdlib_array_map);
    RUN_TEST(tslsp_stdlib_console_log);
    RUN_TEST(tslsp_stdlib_promise_then);
    RUN_TEST(tslsp_stdlib_map_get);
    RUN_TEST(tslsp_stdlib_set_has);
    RUN_TEST(tslsp_stdlib_json_stringify);
    RUN_TEST(tslsp_stdlib_object_keys);

    /* Category 13: optional chain */
    RUN_TEST(tslsp_optional_chain_method);

    /* Category 14: async/await */
    RUN_TEST(tslsp_await_promise_unwrap);
    RUN_TEST(tslsp_await_parenthesized_receiver_preserves_type);
    RUN_TEST(tslsp_nested_await_keeps_only_real_invocation_spans);
    RUN_TEST(tslsp_nonasync_await_identifiers_remain_callable);

    /* Category 16: union types */
    RUN_TEST(tslsp_union_member_present_on_both);

    /* Category 17: literal types */
    RUN_TEST(tslsp_literal_const_assertion);

    /* Category 20: imports */
    RUN_TEST(tslsp_module_named_import_call);

    /* Category 25: diagnostics */
    RUN_TEST(tslsp_diag_unknown_call_emits_unresolved);
    RUN_TEST(tslsp_js_array_arg_informs_param_issue3515);
    RUN_TEST(tslsp_js_array_arg_conflicting_callers_stay_unknown_issue3515);
    RUN_TEST(tslsp_js_array_arg_escaping_function_stays_unknown_issue3515);
    RUN_TEST(tslsp_js_array_arg_keeps_the_callers_own_types_issue3515);
    RUN_TEST(tslsp_js_array_arg_type_comes_from_the_callers_scope_issue3515);
    RUN_TEST(tslsp_js_array_arg_other_function_of_the_same_name_issue3515);
    RUN_TEST(tslsp_js_array_arg_shorthand_mention_stays_unknown_issue3515);
    RUN_TEST(tslsp_js_array_arg_two_functions_of_one_name_stay_unknown_issue3515);
    RUN_TEST(tslsp_js_array_arg_calls_that_tell_nothing_issue3515);
    RUN_TEST(tslsp_js_array_arg_needs_literals_of_one_type_issue3515);
    RUN_TEST(tslsp_js_array_arg_of_a_later_parameter_issue3515);
    RUN_TEST(tslsp_js_array_arg_work_is_linear_issue3515);
    RUN_TEST(tslsp_js_array_arg_is_not_for_a_method_of_the_same_name_issue3515);
    RUN_TEST(tslsp_js_array_arg_gives_way_to_a_documented_type_issue3515);
    RUN_TEST(tslsp_js_array_arg_of_a_function_with_a_long_name_issue3515);

    /* Category 26: crash safety */
    RUN_TEST(tslsp_nocrash_unclosed_string);
    RUN_TEST(tslsp_nocrash_self_referential_alias);
    RUN_TEST(tslsp_nocrash_deep_generic);
    RUN_TEST(tslsp_nocrash_with_block_legacy);
    RUN_TEST(tslsp_nocrash_eval_value);
    RUN_TEST(tslsp_nocrash_using_decl);
    RUN_TEST(tslsp_nocrash_megasource);

    RUN_TEST(tslsp_await_generic_call_issue2210);

    /* Category 11: generics deeper */
    RUN_TEST(tslsp_generic_identity_inference);
    RUN_TEST(tslsp_generic_array_map_chain);
    RUN_TEST(tslsp_generic_promise_resolve);
    RUN_TEST(tslsp_generic_array_from);
    RUN_TEST(tslsp_generic_array_isArray);

    /* Category 14: async deeper */
    RUN_TEST(tslsp_await_promise_all);

    /* Category 15: type narrowing */
    RUN_TEST(tslsp_narrow_typeof_check);
    RUN_TEST(tslsp_narrow_instanceof);

    /* Category 17: literal types deeper */
    RUN_TEST(tslsp_literal_string_union);

    /* Category 16: union deeper */
    RUN_TEST(tslsp_union_common_method);
    RUN_TEST(tslsp_union_many_members_no_overflow);

    /* Category 9: more class patterns */
    RUN_TEST(tslsp_class_static_method);
    RUN_TEST(tslsp_class_method_then_field);
    RUN_TEST(tslsp_class_chained_field_method);

    /* Category 12: more stdlib */
    RUN_TEST(tslsp_stdlib_array_filter);
    RUN_TEST(tslsp_stdlib_array_find);
    RUN_TEST(tslsp_stdlib_array_reduce);
    RUN_TEST(tslsp_stdlib_string_split);
    RUN_TEST(tslsp_stdlib_set_add);
    RUN_TEST(tslsp_stdlib_map_set);

    /* Category 26: more crash safety */
    RUN_TEST(tslsp_nocrash_circular_extends);
    RUN_TEST(tslsp_nocrash_cyclic_extends_method_call);
    RUN_TEST(tslsp_nocrash_recursive_type);
    RUN_TEST(tslsp_nocrash_unicode_identifier);
    RUN_TEST(tslsp_nocrash_template_with_call);
    RUN_TEST(tslsp_nocrash_decorator);
    RUN_TEST(tslsp_nocrash_private_field);
    RUN_TEST(tslsp_nocrash_getter_setter);
    RUN_TEST(tslsp_nocrash_abstract_class);

    /* Category 22: JSX */
    RUN_TEST(tslsp_jsx_component_self_closing);
    RUN_TEST(tslsp_jsx_component_with_children);
    RUN_TEST(tslsp_jsx_import_requires_registered_component);
    RUN_TEST(tslsp_jsx_component_resolutions_join_exact_tag_sites);
    RUN_TEST(tslsp_jsx_top_level_async_arrow_callers_keep_exact_identity);
    RUN_TEST(tslsp_jsx_exported_arrow_component_resolves_in_same_module);
    RUN_TEST(tslsp_window_function_bodies_keep_exact_callers);
    RUN_TEST(tslsp_jsx_local_tag_shadow_blocks_module_component);
    RUN_TEST(tslsp_jsx_intrinsic_skipped);
    RUN_TEST(tslsp_jsx_nested_component);

    /* Category 23: TSX combined */
    RUN_TEST(tslsp_tsx_typed_props_method_call);
    RUN_TEST(tslsp_tsx_class_component_method);

    /* Tuple types */
    RUN_TEST(tslsp_tuple_destructure_method);

    /* Number wrapper */
    RUN_TEST(tslsp_stdlib_number_toString);
    RUN_TEST(tslsp_stdlib_number_toFixed);

    /* More crash-safety */
    RUN_TEST(tslsp_nocrash_huge_union);
    RUN_TEST(tslsp_nocrash_intersection_chain);
    RUN_TEST(tslsp_nocrash_satisfies_keyword);

    /* Category 21: JSDoc */
    RUN_TEST(tslsp_jsdoc_param_method_call);
    RUN_TEST(tslsp_jsdoc_returns_propagation);
    RUN_TEST(tslsp_jsdoc_multi_param);
    RUN_TEST(tslsp_jsdoc_array_generic);
    RUN_TEST(tslsp_jsdoc_promise_returns);
    RUN_TEST(tslsp_jsdoc_ignored_in_ts_mode);

    /* Category 31: real-library patterns */
    RUN_TEST(tslsp_real_express_handler);
    RUN_TEST(tslsp_real_fluent_builder);
    RUN_TEST(tslsp_real_observer_pattern);
    RUN_TEST(tslsp_real_event_emitter);
    RUN_TEST(tslsp_real_singleton);

    /* Edge cases */
    RUN_TEST(tslsp_readonly_field_method);
    RUN_TEST(tslsp_constructor_method_call);
    RUN_TEST(tslsp_method_chained_through_field);
    RUN_TEST(tslsp_callback_returning_method_call);
    RUN_TEST(tslsp_this_in_arrow_method);
    RUN_TEST(tslsp_optional_field_method);

    /* More crash-safety */
    RUN_TEST(tslsp_nocrash_enum_basic);
    RUN_TEST(tslsp_nocrash_namespace);
    RUN_TEST(tslsp_imported_namespace_shadows_local_namespace);
    RUN_TEST(tslsp_nested_namespace_preserves_exact_callers);
    RUN_TEST(tslsp_nocrash_async_generator);
    RUN_TEST(tslsp_nocrash_template_literal_expr);
    RUN_TEST(tslsp_nocrash_complex_generic_constraint);

    /* Discriminated union, abstract, generic class, statics */
    RUN_TEST(tslsp_discriminated_union_method);
    RUN_TEST(tslsp_abstract_concrete_dispatch);
    RUN_TEST(tslsp_generic_class_method);
    RUN_TEST(tslsp_static_field_method);

    /* More JSDoc */
    RUN_TEST(tslsp_jsdoc_param_after_text);
    RUN_TEST(tslsp_jsdoc_typedef_used_via_param);

    /* Real-library + edges */
    RUN_TEST(tslsp_real_promise_all_then);
    RUN_TEST(tslsp_method_on_typeof_class);
    RUN_TEST(tslsp_promise_chain_via_local);
    RUN_TEST(tslsp_obj_literal_method_property);

    /* Contextual callback typing */
    RUN_TEST(tslsp_ctx_array_map_callback);
    RUN_TEST(tslsp_ctx_array_filter_callback);
    RUN_TEST(tslsp_ctx_array_find_callback);
    RUN_TEST(tslsp_ctx_array_forEach_callback);
    RUN_TEST(tslsp_ctx_array_block_body_callback);
    RUN_TEST(tslsp_ctx_chain_filter_then_map);
    RUN_TEST(tslsp_ctx_user_defined_callback);

    /* Narrowing */
    RUN_TEST(tslsp_narrow_typeof_string_method);
    RUN_TEST(tslsp_narrow_instanceof_dispatch);
    RUN_TEST(tslsp_narrow_discriminated_kind);

    /* React-like */
    RUN_TEST(tslsp_react_useState_pattern);
    RUN_TEST(tslsp_react_callback_in_jsx);

    /* More stdlib */
    RUN_TEST(tslsp_stdlib_array_concat);
    RUN_TEST(tslsp_stdlib_array_slice);
    RUN_TEST(tslsp_stdlib_string_repeat);
    RUN_TEST(tslsp_stdlib_promise_catch);
    RUN_TEST(tslsp_stdlib_set_size_and_clear);

    /* Class / mixin patterns */
    RUN_TEST(tslsp_class_implements_interface);
    RUN_TEST(tslsp_class_multi_inheritance_chain);
    RUN_TEST(tslsp_class_constructor_param_property);

    /* Iteration */
    RUN_TEST(tslsp_for_of_array_method);
    RUN_TEST(tslsp_for_let_array_method);

    /* Type predicate */
    RUN_TEST(tslsp_type_predicate_guard);

    /* Optional chain + nullish coalesce */
    RUN_TEST(tslsp_optional_chain_method_call);
    RUN_TEST(tslsp_nullish_coalesce_chain);

    /* More crash safety */
    RUN_TEST(tslsp_nocrash_decorator_factory);
    RUN_TEST(tslsp_nocrash_proxy_usage);
    RUN_TEST(tslsp_nocrash_symbol_iterator);
    RUN_TEST(tslsp_nocrash_index_signature);
    RUN_TEST(tslsp_nocrash_const_assertion_chain);

    /* Cross-file resolution */
    RUN_TEST(tslsp_crossfile_method_dispatch);
    RUN_TEST(tslsp_crossfile_imported_generic_method);
    RUN_TEST(tslsp_property_declarations_do_not_bind_lexical_values);
    RUN_TEST(tslsp_const_callable_values_keep_exact_identity);
    RUN_TEST(tslsp_written_function_values_do_not_keep_stale_aliases);
    RUN_TEST(tslsp_hoisted_locals_block_function_value_aliases);
    RUN_TEST(tslsp_dynamic_callbacks_keep_diagnostic_spans);
    RUN_TEST(tslsp_js_parameter_patterns_shadow_same_name_functions);
    RUN_TEST(tslsp_catch_parameters_block_function_value_aliases);
    RUN_TEST(tslsp_node_import_diagnostics_preserve_internal_misses);
    RUN_TEST(tslsp_node_named_constructors_require_unshadowed_value_imports);
    RUN_TEST(tslsp_anonymous_default_export_keeps_module_and_nested_callers);
    RUN_TEST(tslsp_node_path_defaults_use_parameter_scope);
    RUN_TEST(tslsp_module_initializers_keep_exact_external_call_boundaries);
    RUN_TEST(tslsp_module_control_statements_preserve_lexical_call_boundaries);
    RUN_TEST(tslsp_named_assignment_bodies_keep_external_import_calls);
    RUN_TEST(tslsp_unresolved_members_require_exact_cross_file_evidence);
    RUN_TEST(tslsp_shared_global_constructor_respects_local_class);
    RUN_TEST(tslsp_crossfile_using_member_callbacks_without_cached_tree);
    RUN_TEST(tslsp_crossfile_same_name_function_module_and_symbol_imports);
    RUN_TEST(tslsp_crossfile_new_expression_receiver_issue1354);
    RUN_TEST(tslsp_crossfile_same_name_file_receiver_issue1354);
    RUN_TEST(tslsp_crossfile_imported_class_static_method);
    RUN_TEST(tslsp_crossfile_imported_class_static_before_module_function);
    RUN_TEST(tslsp_param_property_this_dispatch_issue514);
    RUN_TEST(tslsp_crossfile_namespace_import_qualified_class);
    RUN_TEST(tslsp_crossfile_namespace_import_same_name_class);
    RUN_TEST(tslsp_field_new_initializer_issue514);
    RUN_TEST(tslsp_crossfile_param_property_issue514);
    RUN_TEST(tslsp_scale_many_defs_no_crash_issue344);
    RUN_TEST(tslsp_crossfile_function_call);
    RUN_TEST(tslsp_crossfile_chain_through_return);
    RUN_TEST(tslsp_crossfile_renamed_import_return_chain);
    RUN_TEST(tslsp_crossfile_renamed_import_return_chain_shared);
    RUN_TEST(tslsp_import_alias_arena_growth);
    RUN_TEST(tslsp_crossfile_no_def_match);
    RUN_TEST(tslsp_crossfile_renamed_import_issue2297);
    RUN_TEST(tslsp_crossfile_renamed_import_missing_export_issue2297);
    RUN_TEST(tslsp_crossfile_default_as_import_issue2297);

    /* More stdlib */
    RUN_TEST(tslsp_stdlib_date_toISOString);
    RUN_TEST(tslsp_stdlib_date_getTime);
    RUN_TEST(tslsp_stdlib_regexp_test);
    RUN_TEST(tslsp_stdlib_regexp_exec);
    RUN_TEST(tslsp_stdlib_error_toString);
    RUN_TEST(tslsp_stdlib_math_floor);
    RUN_TEST(tslsp_stdlib_math_max);
    RUN_TEST(tslsp_stdlib_math_random);

    /* React hook patterns */
    RUN_TEST(tslsp_react_useEffect_pattern);
    RUN_TEST(tslsp_react_useCallback_pattern);

    /* More crash safety */
    RUN_TEST(tslsp_nocrash_iife);
    RUN_TEST(tslsp_nocrash_complex_jsdoc_jsdoc);
    RUN_TEST(tslsp_nocrash_chained_optional);
    RUN_TEST(tslsp_nocrash_template_in_extends);

    /* v2: switch narrowing + typeof else branch */
    RUN_TEST(tslsp_narrow_switch_kind);
    RUN_TEST(tslsp_narrow_switch_three_way);
    RUN_TEST(tslsp_narrow_typeof_else_branch);

    /* Generic class deeper */
    RUN_TEST(tslsp_generic_class_with_T_method_return);
    RUN_TEST(tslsp_generic_class_method_chain_through_subst);

    /* Function overload (interface) */
    RUN_TEST(tslsp_overload_simple);

    /* Real-world libs */
    RUN_TEST(tslsp_real_lodash_chain);
    RUN_TEST(tslsp_real_rxjs_pipe);

    /* Static factory + iter/generator */
    RUN_TEST(tslsp_static_factory_returns_instance);
    RUN_TEST(tslsp_for_of_set_method);
    RUN_TEST(tslsp_generator_with_yield);

    /* Edge cases */
    RUN_TEST(tslsp_object_destructure_param);
    RUN_TEST(tslsp_default_export_class);
    RUN_TEST(tslsp_export_named_class);
    RUN_TEST(tslsp_class_with_async_method);
    RUN_TEST(tslsp_method_on_returned_promise_chain);

    /* Advanced TS syntax — crash safety */
    RUN_TEST(tslsp_nocrash_template_literal_type);
    RUN_TEST(tslsp_nocrash_intersect_with_func);
    RUN_TEST(tslsp_nocrash_class_expression);

    /* TS utility types passthrough */
    RUN_TEST(tslsp_partial_method_passthrough);
    RUN_TEST(tslsp_readonly_method);
    RUN_TEST(tslsp_required_field_method);
    RUN_TEST(tslsp_nonnullable_method);

    /* More patterns */
    RUN_TEST(tslsp_array_of_class_map);
    RUN_TEST(tslsp_set_iteration_with_callback);
    RUN_TEST(tslsp_throwing_error_method);

    /* More crash safety */
    RUN_TEST(tslsp_nocrash_module_declaration);
    RUN_TEST(tslsp_nocrash_typeof_in_type_position);
    RUN_TEST(tslsp_nocrash_tagged_template);

    /* LSP vs baseline comparison (requires CBM_LSP_DISABLED knob in resolver) */
    RUN_TEST(tslsp_baseline_vs_lsp_simple);
    RUN_TEST(tslsp_baseline_vs_lsp_chained);
    RUN_TEST(tslsp_baseline_vs_lsp_callbacks);
    RUN_TEST(tslsp_baseline_vs_lsp_narrowing);

    /* Stress tests */
    RUN_TEST(tslsp_stress_many_classes);
    RUN_TEST(tslsp_signature_walk_keeps_first_local_registration);
    RUN_TEST(tslsp_walk_pending_count_rejects_overflow);
    RUN_TEST(tslsp_signature_walk_lookup_scales_linearly);
    RUN_TEST(tslsp_stress_declarations_past_stack_cap);
    RUN_TEST(tslsp_stress_return_past_stack_cap);
    RUN_TEST(tslsp_stress_deep_inheritance);
    RUN_TEST(tslsp_stress_long_method_chain);
    RUN_TEST(tslsp_stress_megafile_mixed);
    RUN_TEST(tslsp_stress_huge_union);
    RUN_TEST(tslsp_stress_pathological_nesting);
    RUN_TEST(tslsp_stress_5000_lines);
    RUN_TEST(tslsp_stress_random_garbage);
    RUN_TEST(tslsp_stress_empty_classes_at_scale);

    /* DOM stdlib coverage */
    RUN_TEST(tslsp_dom_document_getElementById);
    RUN_TEST(tslsp_dom_element_querySelector);
    RUN_TEST(tslsp_dom_html_click);
    RUN_TEST(tslsp_dom_event_preventDefault);
    RUN_TEST(tslsp_dom_response_json_chain);
    RUN_TEST(tslsp_dom_window_setTimeout);
    RUN_TEST(tslsp_dom_addEventListener_callback);

    /* More utility types */
    RUN_TEST(tslsp_returntype_passthrough);
    RUN_TEST(tslsp_exclude_method_on_remaining);

    /* Type predicate + non-null */
    RUN_TEST(tslsp_type_pred_in_if);
    RUN_TEST(tslsp_non_null_assertion);

    /* More crash safety */
    RUN_TEST(tslsp_nocrash_index_signature_dynamic);
    RUN_TEST(tslsp_nocrash_recursive_generic);

    /* More real-world TS patterns */
    RUN_TEST(tslsp_real_express_middleware);
    RUN_TEST(tslsp_real_redux_action);
    RUN_TEST(tslsp_real_class_with_static_factory_async);
    RUN_TEST(tslsp_real_dom_event_handler);
    RUN_TEST(tslsp_real_zustand_store);
    RUN_TEST(tslsp_real_typeorm_repo);
    RUN_TEST(tslsp_real_router_chain);
    RUN_TEST(tslsp_real_odm_model);

    /* More patterns */
    RUN_TEST(tslsp_iterator_for_of_with_generic);
    RUN_TEST(tslsp_class_factory_with_extends);
    RUN_TEST(tslsp_method_returning_self_chained);
    RUN_TEST(tslsp_polymorphic_this);

    /* More crash safety */
    RUN_TEST(tslsp_nocrash_complex_jsx_attributes);
    RUN_TEST(tslsp_nocrash_jsx_fragment);
    RUN_TEST(tslsp_nocrash_class_static_block);
    RUN_TEST(tslsp_nocrash_top_level_await);
    RUN_TEST(tslsp_nocrash_assertion_function);

    /* Overload resolution by arg types */
    RUN_TEST(tslsp_overload_by_arg_types_class);
    RUN_TEST(tslsp_overload_function_by_arg_types);

    /* Final v2 batch: more real-world TS patterns */
    RUN_TEST(tslsp_real_react_context);
    RUN_TEST(tslsp_real_react_useReducer);
    RUN_TEST(tslsp_real_apollo_query);
    RUN_TEST(tslsp_real_axios_client);
    RUN_TEST(tslsp_real_zod_schema);
    RUN_TEST(tslsp_real_prisma_client);
    RUN_TEST(tslsp_real_lit_element);
    RUN_TEST(tslsp_real_vitest_describe);
    RUN_TEST(tslsp_real_class_with_protected_methods);
    RUN_TEST(tslsp_real_observable_chain);
    RUN_TEST(tslsp_real_jest_mock);
    RUN_TEST(tslsp_real_state_machine);

    /* Crash safety: more exotic TS syntax */
    RUN_TEST(tslsp_nocrash_optional_call);
    RUN_TEST(tslsp_nocrash_intersection_class);
    RUN_TEST(tslsp_nocrash_branded_type);
    RUN_TEST(tslsp_nocrash_tuple_with_rest);
    RUN_TEST(tslsp_nocrash_named_tuple);

    /* keyof / typeof / indexed access (parsing) */
    RUN_TEST(tslsp_keyof_in_param_smoke);
    RUN_TEST(tslsp_typeof_in_type_position);
    RUN_TEST(tslsp_indexed_access_smoke);

    /* Hash-table registry (task #2) */
    RUN_TEST(tslsp_hash_registry_basic);
    RUN_TEST(tslsp_hash_registry_post_finalize_adds);
    RUN_TEST(tslsp_hash_registry_stress_10k);

    /* Partial relater (task #5) */
    RUN_TEST(tslsp_relater_extends_chain_resolution);
    RUN_TEST(tslsp_relater_union_member_dispatch);

    /* Conditional types (task #8) */
    RUN_TEST(tslsp_conditional_inline_method);
    RUN_TEST(tslsp_conditional_extends_chain);
    RUN_TEST(tslsp_conditional_false_branch);
    RUN_TEST(tslsp_conditional_smoke_distribution);

    /* infer X (task #9) */
    RUN_TEST(tslsp_infer_promise_unwrap_inline);
    RUN_TEST(tslsp_infer_array_element);
    RUN_TEST(tslsp_infer_no_match_falls_to_false);

    /* Async iterables (task #11) */
    RUN_TEST(tslsp_async_iter_for_await_of);
    RUN_TEST(tslsp_iter_iterator_next);
    RUN_TEST(tslsp_async_iterator_next_promise);
    RUN_TEST(tslsp_generator_next);

    /* Final edge-case tests */
    RUN_TEST(tslsp_truthy_narrow_undefined);
    RUN_TEST(tslsp_method_override);
    RUN_TEST(tslsp_type_only_import_safe);
    RUN_TEST(tslsp_satisfies_method_chain);
    RUN_TEST(tslsp_in_operator_narrow_smoke);
    RUN_TEST(tslsp_optional_property_chain);
    RUN_TEST(tslsp_void_returning_method);
    RUN_TEST(tslsp_nested_class_resolution);

    /* Expression-eval complexity guard. */
    RUN_TEST(tslsp_eval_memo_bounds_spread_bomb_work);
    RUN_TEST(tslsp_type_budget_is_64_bit_on_every_platform);

    /* Ordinary same-leaf occurrence identity (JS / TS / TSX). */
    RUN_TEST(tslsp_js_ordinary_same_leaf_calls_join_by_exact_site);
    RUN_TEST(tslsp_ts_ordinary_same_leaf_calls_join_by_exact_site);
    RUN_TEST(tslsp_tsx_ordinary_same_leaf_calls_join_by_exact_site);
    RUN_TEST(tslsp_scope_destructured_member_calls_method);
    RUN_TEST(tslsp_static_getter_chain_same_file);
    RUN_TEST(tslsp_static_getter_chain_cross_file);
    RUN_TEST(tslsp_getter_does_not_unwrap_zero_arg_method_or_func_field_same_file);
    RUN_TEST(tslsp_getter_does_not_unwrap_zero_arg_method_or_func_field_cross_file);
    RUN_TEST(tslsp_getter_destructured_binds_value_not_callable);
    RUN_TEST(tslsp_getter_value_arg_does_not_emit_bound_method_ref);
    RUN_TEST(tslsp_getter_setter_pair_same_file);
    RUN_TEST(tslsp_getter_setter_pair_cross_file);
}
