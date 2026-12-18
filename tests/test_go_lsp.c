/*
 * test_go_lsp.c — Tests for Go LSP type-aware call resolution.
 *
 * Ports from internal/cbm/lsp_test.go (49 tests).
 * Categories:
 *   - Single-file: param type inference, return type propagation, method chaining,
 *     multi-return, channels, range, type switch, closures, composites, builtins,
 *     type assertions, embedding, interfaces, generics, stdlib, diagnostics, etc.
 *   - Cross-file: method dispatch, return type chains, interface dispatch,
 *     field chains, map index, stdlib interfaces
 */
#include "test_framework.h"
#include "cbm.h"
#include "lsp/go_lsp.h"
#include "pipeline/lsp_resolve.h"

/* ── Helpers ───────────────────────────────────────────────────── */

/* Extract a Go file using cbm_extract_file (runs single-file LSP internally) */
static CBMFileResult *extract_go(const char *source) {
    return cbm_extract_file(source, (int)strlen(source), CBM_LANG_GO, "test", "main.go", 0, NULL,
                            NULL);
}

/* Search resolved_calls for a match where caller contains callerSub
 * and callee contains calleeSub. Returns index or -1. */
static int find_resolved(const CBMFileResult *r, const char *callerSub, const char *calleeSub) {
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->caller_qn && strstr(rc->caller_qn, callerSub) && rc->callee_qn &&
            strstr(rc->callee_qn, calleeSub))
            return i;
    }
    return -1;
}

/* Assert that a resolved call exists. Returns the index. */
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

/* Count resolved calls matching pattern */
static int count_resolved(const CBMFileResult *r, const char *callerSub, const char *calleeSub) {
    int n = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->caller_qn && strstr(rc->caller_qn, callerSub) && rc->callee_qn &&
            strstr(rc->callee_qn, calleeSub))
            n++;
    }
    return n;
}

/* Search cross-file resolved calls array */
static int find_resolved_arr(const CBMResolvedCallArray *arr, const char *callerSub,
                             const char *calleeSub) {
    for (int i = 0; i < arr->count; i++) {
        const CBMResolvedCall *rc = &arr->items[i];
        if (rc->caller_qn && strstr(rc->caller_qn, callerSub) && rc->callee_qn &&
            strstr(rc->callee_qn, calleeSub))
            return i;
    }
    return -1;
}

static int find_resolved_arr_confident(const CBMResolvedCallArray *arr, const char *callerSub,
                                       const char *calleeSub) {
    for (int i = 0; i < arr->count; i++) {
        const CBMResolvedCall *rc = &arr->items[i];
        if (rc->confidence > 0 && rc->caller_qn && strstr(rc->caller_qn, callerSub) &&
            rc->callee_qn && strstr(rc->callee_qn, calleeSub))
            return i;
    }
    return -1;
}

/* ── Category 1: Parameter type inference ──────────────────────── */

TEST(golsp_param_type_simple) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Database struct{}\n\n"
                                  "func (d *Database) Query(sql string) string { return \"\" }\n\n"
                                  "func doWork(db *Database) {\n\tdb.Query(\"SELECT 1\")\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doWork", "Query"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_param_type_multi) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Logger struct{}\ntype Config struct{}\n\n"
                                  "func (l *Logger) Info(msg string) {}\n"
                                  "func (c *Config) Get(key string) string { return \"\" }\n\n"
                                  "func setup(log *Logger, cfg *Config) {\n"
                                  "\tlog.Info(\"starting\")\n\tcfg.Get(\"port\")\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "setup", "Info"), 0);
    ASSERT_GTE(require_resolved(r, "setup", "Get"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 2: Return type propagation ───────────────────────── */

TEST(golsp_return_type) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type File struct{}\n\n"
                   "func (f *File) Read(buf []byte) int { return 0 }\n"
                   "func Open(path string) *File { return nil }\n\n"
                   "func doRead() {\n\tf := Open(\"/tmp/test\")\n\tf.Read(nil)\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doRead", "Read"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_return_type_chain) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Builder struct{}\ntype Result struct{}\n\n"
                   "func (b *Builder) Build() *Result { return nil }\n"
                   "func (r *Result) String() string { return \"\" }\n"
                   "func NewBuilder() *Builder { return nil }\n\n"
                   "func doChain() {\n\tb := NewBuilder()\n\tr := b.Build()\n\tr.String()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doChain", "Build"), 0);
    ASSERT_GTE(require_resolved(r, "doChain", "String"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 3: Method chaining ───────────────────────────────── */

TEST(golsp_method_chaining) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Query struct{}\n\n"
                   "func (q *Query) Where(cond string) *Query { return q }\n"
                   "func (q *Query) Limit(n int) *Query { return q }\n"
                   "func (q *Query) Execute() int { return 0 }\n"
                   "func NewQuery() *Query { return nil }\n\n"
                   "func doQuery() {\n\tNewQuery().Where(\"x=1\").Limit(10).Execute()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doQuery", "Where"), 0);
    ASSERT_GTE(require_resolved(r, "doQuery", "Limit"), 0);
    ASSERT_GTE(require_resolved(r, "doQuery", "Execute"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 4: Multi-return ──────────────────────────────────── */

TEST(golsp_multi_return) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Conn struct{}\n\n"
                   "func (c *Conn) Close() error { return nil }\n"
                   "func Dial(addr string) (*Conn, error) { return nil, nil }\n\n"
                   "func doConnect() {\n\tc, _ := Dial(\"localhost\")\n\tc.Close()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doConnect", "Close"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 5: Channel receive ───────────────────────────────── */

TEST(golsp_channel_receive) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Event struct{}\n\n"
                   "func (e *Event) Process() {}\n\n"
                   "func handleEvents(ch chan *Event) {\n\te := <-ch\n\te.Process()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "handleEvents", "Process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 6: Range variables ───────────────────────────────── */

TEST(golsp_range_slice) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type User struct{}\n\n"
                                  "func (u *User) Name() string { return \"\" }\n\n"
                                  "func listNames(users []*User) {\n"
                                  "\tfor _, u := range users {\n\t\tu.Name()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "listNames", "Name"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_range_map) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Service struct{}\n\n"
                                  "func (s *Service) Start() {}\n\n"
                                  "func startAll(services map[string]*Service) {\n"
                                  "\tfor _, svc := range services {\n\t\tsvc.Start()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "startAll", "Start"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 7: Type switch ───────────────────────────────────── */

TEST(golsp_type_switch) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Dog struct{}\ntype Cat struct{}\n\n"
                                  "func (d *Dog) Speak() string { return \"woof\" }\n"
                                  "func (c *Cat) Speak() string { return \"meow\" }\n\n"
                                  "func describe(animal interface{}) {\n"
                                  "\tswitch a := animal.(type) {\n"
                                  "\tcase *Dog:\n\t\ta.Speak()\n"
                                  "\tcase *Cat:\n\t\ta.Speak()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    int n = count_resolved(r, "describe", "Speak");
    ASSERT_GT(n, 0);
    /* Verify strategy is type_dispatch */
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->caller_qn && strstr(rc->caller_qn, "describe") && rc->callee_qn &&
            strstr(rc->callee_qn, "Speak") && rc->confidence > 0) {
            ASSERT_STR_EQ(rc->strategy, "lsp_type_dispatch");
        }
    }
    cbm_free_result(r);
    PASS();
}

/* ── Category 8: Closures ──────────────────────────────────────── */

TEST(golsp_closure) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Database struct{}\n\n"
                                  "func (db *Database) Query() {}\n\n"
                                  "func startWorker(db *Database) {\n"
                                  "\tgo func() {\n\t\tdb.Query()\n\t}()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "startWorker", "Query"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_local_closure_targets_preserve_lexical_callers) {
    const char *source =
        "package main\n"
        "func first() {}\n"
        "func second() {}\n"
        "func run() {\n"
        "  call := (/* binding */ func() { first() })\n"
        "  call()\n"
        "  { call := func() { second() }; call() }\n"
        "  _ = func() { first() }\n"
        "}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const char *targets[2] = {NULL, NULL};
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->name, "func") != 0)
            continue;
        int which = d->name_start_byte == (uint32_t)(strstr(source, "func() { first()") - source)
                        ? 0 : 1;
        ASSERT_EQ(d->name_start_byte,
                  (uint32_t)(strstr(source, which == 0 ? "func() { first()" : "func() { second()") -
                             source));
        ASSERT_NULL(targets[which]);
        ASSERT_EQ(d->name_end_byte - d->name_start_byte, 4);
        ASSERT_EQ(d->name_source_origin, CBM_SOURCE_ORIGIN_RAW);
        ASSERT_STR_EQ(d->label, "Function");
        targets[which] = d->qualified_name;
    }
    ASSERT_NOT_NULL(targets[0]);
    ASSERT_NOT_NULL(targets[1]);
    ASSERT_TRUE(strcmp(targets[0], targets[1]) != 0);
    ASSERT_EQ(count_resolved(r, ".run", ".first"), 2);
    ASSERT_EQ(count_resolved(r, ".run", ".second"), 1);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_closure_parameters_isolate_captured_scope) {
    const char *source =
        "package main\n"
        "type Stamp struct{}\n"
        "type Decoy struct{}\n"
        "type effortOld struct { cut *Stamp; since *Stamp }\n"
        "type outside struct { cut *Decoy }\n"
        "func (s *Stamp) Equal() bool { return true }\n"
        "func (d *Decoy) Equal() bool { return false }\n"
        "func known() {}\n"
        "func inspect(o *outside, captured *Stamp) {\n"
        "    callback := known\n"
        "    same := func(o *effortOld) bool { return o.cut.Equal() && o.since.Equal() }\n"
        "    _ = same\n"
        "    o.cut.Equal()\n"
        "    _ = func(callback func()) (result *Stamp) {\n"
        "        callback()\n"
        "        result.Equal()\n"
        "        captured.Equal()\n"
        "        return\n"
        "    }\n"
        "    _ = func(items ...*Stamp) { items[0].Equal() }\n"
        "    callback()\n"
        "}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const char *sites[] = {"o.cut.Equal()", "o.since.Equal()", "o.cut.Equal()", "callback()",
                            "result.Equal()", "captured.Equal()", "items[0].Equal()",
                            "callback()"};
    const char *targets[] = {"test.Stamp.Equal", "test.Stamp.Equal", "test.Decoy.Equal",
                              "callback", "test.Stamp.Equal", "test.Stamp.Equal",
                              "test.Stamp.Equal", "test.known"};
    const char *next = strstr(source, "func inspect");
    ASSERT_NOT_NULL(next);
    ASSERT_EQ(r->resolved_calls.count, 8);
    for (int i = 0; i < 8; i++) {
        const char *site = strstr(next, sites[i]);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        int matches = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *rc = &r->resolved_calls.items[j];
            if (rc->site_start_byte != start || rc->site_end_byte != end)
                continue;
            ASSERT_STR_EQ(rc->caller_qn, "test.inspect");
            ASSERT_STR_EQ(rc->callee_qn, targets[i]);
            if (i == 3) {
                ASSERT_TRUE(rc->confidence == 0.0f);
                ASSERT_STR_EQ(rc->reason, "lexical_value_not_exact_callable");
            } else {
                ASSERT_TRUE(rc->confidence > 0.0f);
            }
            matches++;
        }
        ASSERT_EQ(matches, 1);
        if (i == 3) {
            int guarded = 0;
            for (int j = 0; j < r->calls.count; j++) {
                const CBMCall *call = &r->calls.items[j];
                if (call->site_start_byte == start && call->site_end_byte == end) {
                    ASSERT_TRUE(call->requires_lsp_resolution);
                    guarded++;
                }
            }
            ASSERT_EQ(guarded, 1);
        }
        next = site + strlen(sites[i]);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_crossfile_closure_parameters_shadow_outer_values) {
    const char *source =
        "package main\n"
        "func inspect(o *Outer) {\n"
        "    accept(func(o *Inner) { o.Touch() })\n"
        "    func(o *Inner) { o.Touch() }(nil)\n"
        "    o.Touch()\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Outer", .short_name = "Outer", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Inner", .short_name = "Inner", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Outer.Touch", .short_name = "Touch", .label = "Method",
         .def_module_qn = "test", .receiver_type = "test.Outer", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Inner.Touch", .short_name = "Touch", .label = "Method",
         .def_module_qn = "test", .receiver_type = "test.Inner", .lang = CBM_LANG_GO},
        {.qualified_name = "test.accept", .short_name = "accept", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
    };
    for (int prebuilt = 0; prebuilt < 2; prebuilt++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (prebuilt) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 5);
            ASSERT_NOT_NULL(reg);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                               "main.go", reg, NULL, NULL, 0, NULL, &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go", defs,
                                 5, NULL, NULL, 0, NULL, &out);
        }
        ASSERT_EQ(out.count, 5);
        const char *next = source;
        for (int i = 0; i < 3; i++) {
            const char *site = strstr(next, "o.Touch()");
            ASSERT_NOT_NULL(site);
            uint32_t start = (uint32_t)(site - source);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *rc = &out.items[j];
                if (rc->site_start_byte != start ||
                    rc->site_end_byte != start + (uint32_t)strlen("o.Touch()"))
                    continue;
                ASSERT_STR_EQ(rc->callee_qn, i < 2 ? "test.Inner.Touch" : "test.Outer.Touch");
                ASSERT_TRUE(rc->confidence > 0.0f);
                matches++;
            }
            ASSERT_EQ(matches, 1);
            next = site + strlen("o.Touch()");
        }
        cbm_arena_destroy(&arena);
    }
    PASS();
}

/* ── Category 9: Composite literals ────────────────────────────── */

TEST(golsp_composite_literal) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Config struct{}\n\n"
                                  "func (c *Config) Validate() bool { return true }\n\n"
                                  "func makeConfig() {\n\tc := &Config{}\n\tc.Validate()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "makeConfig", "Validate"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_composite_literal_direct) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Handler struct{}\n\n"
                                  "func (h *Handler) ServeHTTP() {}\n\n"
                                  "func serve() {\n\t(&Handler{}).ServeHTTP()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "serve", "ServeHTTP"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 10: Builtins (make) ──────────────────────────────── */

TEST(golsp_make_slice) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Item struct{}\n\n"
                   "func (it *Item) Process() {}\n\n"
                   "func work() {\n\titems := make([]*Item, 0)\n\titems[0].Process()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "work", "Process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 11: Type assertions ──────────────────────────────── */

TEST(golsp_type_assertion) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Writer struct{}\n\n"
                   "func (w *Writer) Write(data []byte) int { return 0 }\n\n"
                   "func writeData(x interface{}) {\n\tw := x.(*Writer)\n\tw.Write(nil)\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "writeData", "Write"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Category 12: Struct embedding ─────────────────────────────── */

TEST(golsp_struct_embedding) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Base struct{}\n\n"
                                  "func (b *Base) Save() {}\n\n"
                                  "type Extended struct {\n\tBase\n}\n\n"
                                  "func persist(e *Extended) {\n\te.Save()\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "persist", "Save");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].strategy, "lsp_embed_dispatch");
    cbm_free_result(r);
    PASS();
}

/* ── Category 13: Interface dispatch ───────────────────────────── */

TEST(golsp_interface_dispatch) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Writer interface {\n\tWrite(data []byte) int\n}\n\n"
                                  "func writeAll(w Writer) {\n\tw.Write(nil)\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "writeAll", "Write");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].strategy, "lsp_interface_dispatch");
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence == 0.0f);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].reason, "dynamic_callable_target_unknown");
    cbm_free_result(r);
    PASS();
}

/* ── Category 14-15: Generics ──────────────────────────────────── */

TEST(golsp_explicit_generics) {
    CBMFileResult *r = extract_go(
        "package main\n\n"
        "type User struct{}\nfunc (u User) Name() string { return \"\" }\n\n"
        "type Result struct{}\nfunc (r Result) Value() int { return 0 }\n\n"
        "func Filter[T any, U any](s []T, pred func(T) bool) []U {\n\treturn nil\n}\n\n"
        "func Transform[T any, R any](input T, f func(T) R) R {\n\treturn f(input)\n}\n\n"
        "func main() {\n"
        "\tvar users []User\n"
        "\tu := Filter[User, User](users, nil)\n"
        "\t_ = u\n\n"
        "\tr := Transform[User, Result](users[0], func(u User) Result { return Result{} })\n"
        "\tr.Value()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "main", "Filter"), 0);
    ASSERT_GTE(require_resolved(r, "main", "Transform"), 0);
    ASSERT_GTE(require_resolved(r, "main", "Value"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_implicit_generics) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type User struct{}\nfunc (u User) Name() string { return \"\" }\n\n"
                   "func Filter[T any](s []T, pred func(T) bool) []T { return nil }\n\n"
                   "func main() {\n"
                   "\tvar users []User\n"
                   "\tresult := Filter(users, func(u User) bool { return true })\n"
                   "\tfor _, u := range result {\n\t\tu.Name()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "main", "Filter"), 0);
    ASSERT_GTE(require_resolved(r, "main", "Name"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_generic_signatures_preserve_nested_and_grouped_results) {
    const char *source =
        "package main\n"
        "type Left struct{}\n"
        "type Right struct{}\n"
        "func (Right) Mark() {}\n"
        "func Pair[A, B any](a A, b B) (A, B) { return a, b }\n"
        "func Nest[T any](v T) map[string][]T { return nil }\n"
        "func Wrap[T any](v T) func(a, b T, /* extra */ rest ...T) "
            "(x, /* result */ y T) { return nil }\n"
        "func Split[T any](v T) (first, /* grouped */ second T) { return v, v }\n"
        "func First[T any](v ...T) T { return v[0] }\n"
        "func Other[U any](v U) U { return v }\n"
        "func main() {\n"
        "  _, p := Pair[Left, Right](Left{}, Right{}); p.Mark()\n"
        "  _, q := Pair(Left{}, Right{}); q.Mark()\n"
        "  n := Nest(Right{}); n[\"key\"][0].Mark()\n"
        "  cb := Wrap(Right{}); _, r := cb(Right{}, Right{}); r.Mark()\n"
        "  _, s := Split(Right{}); s.Mark()\n"
        "  f := First(Right{}); f.Mark()\n"
        "  o := Other(Right{}); o.Mark()\n"
        "}\n";
    const char *sites[] = {"p.Mark()", "q.Mark()", "n[\"key\"][0].Mark()", "r.Mark()",
                           "s.Mark()", "f.Mark()", "o.Mark()"};
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        uint32_t start = (uint32_t)(strstr(source, sites[i]) - source);
        int matches = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *call = &r->resolved_calls.items[j];
            if (call->confidence <= 0 || call->site_start_byte != start ||
                call->site_end_byte != start + strlen(sites[i]))
                continue;
            ASSERT_STR_EQ(call->caller_qn, "test.main");
            ASSERT_STR_EQ(call->callee_qn, "test.Right.Mark");
            matches++;
        }
        ASSERT_EQ(matches, 1);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_partial_type_arguments_preserve_inferred_return_types) {
    const char *source =
        "package main\n"
        "import tm \"time\"\n"
        "type Left struct{}\n"
        "func (Left) LeftOnly() {}\n"
        "type Right struct{}\n"
        "func (Right) Mark() {}\n"
        "func Pair[A, B any](a A, b B) (A, B) { return a, b }\n"
        "func Keep[A, B any](a A, b B) A { return a }\n"
        "func Map[A, B any](a A, f func(A) B) B { return f(a) }\n"
        "func Get[A, B any](b B) B { return b }\n"
        "func Missing[A, B any](a A) B { var b B; return b }\n"
        "type Items []Right\n"
        "func (Items) ListOnly() {}\n"
        "func Head[T any](values []T) T { return values[0] }\n"
        "func Deep[T any](values [][]T) T { return values[0][0] }\n"
        "func SpreadSlices[T any](values ...[]T) T { return values[0][0] }\n"
        "func Spread[A, B any](a A, b ...B) B { return b[0] }\n"
        "func use() {\n"
        "  _, one := Pair[Left](Left{}, Right{}); one.Mark()\n"
        "  _, comments := Pair[/* type */ Left](/* first */ Left{}, /* second */ Right{}); "
            "comments.Mark()\n"
        "  left := Keep[Left](Left{}, Right{}); left.LeftOnly()\n"
        "  mapped := Map[Left](Left{}, func(Left) Right { return Right{} }); mapped.Mark()\n"
        "  _, nested := Pair[Left](Left{}, []Right{}); nested[0].Mark()\n"
        "  _, implicit := Pair(/* first */ Left{}, /* second */ Right{}); implicit.Mark()\n"
        "  single := Get[int](Right{}); single.Mark()\n"
        "  missing := Missing[Left](Left{}); missing.Mark()\n"
        "  fixed := Keep[any](Left{}, Right{}); fixed.LeftOnly()\n"
        "  { Pair := map[int]func(Left, Right) (Left, Right){}\n"
        "    _, table := Pair[0](Left{}, Right{}); table.Mark() }\n"
        "  qualified := Keep[tm.Time](tm.Time{}, Right{}); qualified.IsZero()\n"
        "  expanded := Spread[Left](Left{}, []Right{}...); expanded.Mark()\n"
        "  implicitSpread := Spread(Left{}, []Right{}...); implicitSpread.Mark()\n"
        "  nestedSpread := Spread[Left](Left{}, [][]Right{}...); nestedSpread[0].Mark()\n"
        "  namedSpread := Spread[Left](Left{}, Items{}...); namedSpread.Mark()\n"
        "  plainSpread := Spread[Left](Left{}, Right{}); plainSpread.Mark()\n"
        "  anySpread := Spread[Left, any](Left{}, []any{}...); anySpread.Mark()\n"
        "  unknownSpread := Spread[Left](Left{}, []any{}...); unknownSpread.Mark()\n"
        "  invalidSpread := Spread[Left](Left{}, map[int]Right{}...); invalidSpread.Mark()\n"
        "  namedSlice := Head(Items{}); namedSlice.Mark()\n"
        "  var values Items; namedVariable := Head(values); namedVariable.Mark()\n"
        "  keptName := Keep(Items{}, Right{}); keptName.ListOnly()\n"
        "  nestedName := Head([]Items{}); nestedName.ListOnly()\n"
        "  invalidNested := Deep([]Items{}); invalidNested.Mark()\n"
        "  invalidSpreadSlices := SpreadSlices([]Items{}...); invalidSpreadSlices.Mark()\n"
        "}\n"
        "func shadow(Left Left, next Left, tm int, stamp tm.Time) {\n"
        "  next.LeftOnly(); stamp.IsZero()\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Left", .short_name = "Left", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Left.LeftOnly", .short_name = "LeftOnly", .label = "Method",
         .receiver_type = "test.Left", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Right", .short_name = "Right", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Right.Mark", .short_name = "Mark", .label = "Method",
         .receiver_type = "test.Right", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Pair", .short_name = "Pair", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Pair[A, B any](a A, b B) (A, B)"},
        {.qualified_name = "test.Keep", .short_name = "Keep", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Keep[A, B any](a A, b B) A"},
        {.qualified_name = "test.Map", .short_name = "Map", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Map[A, B any](a A, f func(A) B) B"},
        {.qualified_name = "test.Missing", .short_name = "Missing", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Missing[A, B any](a A) B"},
        {.qualified_name = "test.Get", .short_name = "Get", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Get[A, B any](b B) B"},
        {.qualified_name = "test.Items", .short_name = "Items", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_underlying_type = "[]Right"},
        {.qualified_name = "test.Spread", .short_name = "Spread", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Spread[A, B any](a A, b ...B) B"},
        {.qualified_name = "test.Items.ListOnly", .short_name = "ListOnly", .label = "Method",
         .receiver_type = "test.Items", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Head", .short_name = "Head", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Head[T any](values []T) T"},
        {.qualified_name = "test.Deep", .short_name = "Deep", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Deep[T any](values [][]T) T"},
        {.qualified_name = "test.SpreadSlices", .short_name = "SpreadSlices", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func SpreadSlices[T any](values ...[]T) T"},
    };
    const struct {
        const char *text;
        const char *target;
        const char *caller;
    } sites[] = {
        {"one.Mark()", "test.Right.Mark", "test.use"},
        {"comments.Mark()", "test.Right.Mark", "test.use"},
        {"left.LeftOnly()", "test.Left.LeftOnly", "test.use"},
        {"mapped.Mark()", "test.Right.Mark", "test.use"},
        {"nested[0].Mark()", "test.Right.Mark", "test.use"},
        {"implicit.Mark()", "test.Right.Mark", "test.use"},
        {"single.Mark()", "test.Right.Mark", "test.use"},
        {"missing.Mark()", NULL, "test.use"},
        {"fixed.LeftOnly()", NULL, "test.use"},
        {"table.Mark()", "test.Right.Mark", "test.use"},
        {"qualified.IsZero()", "time.Time.IsZero", "test.use"},
        {"next.LeftOnly()", "test.Left.LeftOnly", "test.shadow"},
        {"stamp.IsZero()", "time.Time.IsZero", "test.shadow"},
        {"expanded.Mark()", "test.Right.Mark", "test.use"},
        {"implicitSpread.Mark()", "test.Right.Mark", "test.use"},
        {"nestedSpread[0].Mark()", "test.Right.Mark", "test.use"},
        {"namedSpread.Mark()", "test.Right.Mark", "test.use"},
        {"plainSpread.Mark()", "test.Right.Mark", "test.use"},
        {"anySpread.Mark()", NULL, "test.use"},
        {"unknownSpread.Mark()", NULL, "test.use"},
        {"invalidSpread.Mark()", NULL, "test.use"},
        {"namedSlice.Mark()", "test.Right.Mark", "test.use"},
        {"namedVariable.Mark()", "test.Right.Mark", "test.use"},
        {"keptName.ListOnly()", "test.Items.ListOnly", "test.use"},
        {"nestedName.ListOnly()", "test.Items.ListOnly", "test.use"},
        {"invalidNested.Mark()", NULL, "test.use"},
        {"invalidSpreadSlices.Mark()", NULL, "test.use"},
    };
    for (int path = 0; path < 3; path++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMFileResult *file = path == 0 ? extract_go(source) : NULL;
        CBMResolvedCallArray out = {0};
        if (path == 0) {
            ASSERT_NOT_NULL(file);
            ASSERT_FALSE(file->has_error || file->parse_incomplete);
            out = file->resolved_calls;
        } else if (path == 1) {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                 defs, (int)(sizeof(defs) / sizeof(*defs)), NULL, NULL, 0, NULL, &out);
        } else {
            CBMTypeRegistry *registry =
                cbm_go_build_cross_registry(&arena, defs, (int)(sizeof(defs) / sizeof(*defs)));
            ASSERT_NOT_NULL(registry);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                               "main.go", registry, NULL, NULL, 0, NULL, &out);
        }
        for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); i++) {
            uint32_t start = (uint32_t)(strstr(source, sites[i].text) - source);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != start ||
                    call->site_end_byte != start + strlen(sites[i].text))
                    continue;
                ASSERT_STR_EQ(call->caller_qn, sites[i].caller);
                if (sites[i].target) {
                    ASSERT_TRUE(call->confidence > 0.0f);
                    ASSERT_STR_EQ(call->callee_qn, sites[i].target);
                } else {
                    /* Neither missing inference nor an explicit any proves a method. */
                    ASSERT_TRUE(call->confidence == 0.0f);
                }
                matches++;
            }
            ASSERT_EQ(matches, 1);
        }
        const char *invocations[] = {
            "Pair[Left](Left{}, Right{})",
            "Pair[/* type */ Left](/* first */ Left{}, /* second */ Right{})",
            "Keep[Left](Left{}, Right{})",
            "Map[Left](Left{}, func(Left) Right { return Right{} })",
            "Get[int](Right{})",
            "Pair[0](Left{}, Right{})",
        };
        const char *targets[] = {"test.Pair", "test.Pair", "test.Keep", "test.Map", "test.Get"};
        for (size_t i = 0; i < sizeof(invocations) / sizeof(*invocations); i++) {
            uint32_t start = (uint32_t)(strstr(source, invocations[i]) - source);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != start ||
                    call->site_end_byte != start + strlen(invocations[i]))
                    continue;
                ASSERT_STR_EQ(call->caller_qn, "test.use");
                if (i < 5) {
                    ASSERT_TRUE(call->confidence > 0.0f);
                    ASSERT_STR_EQ(call->callee_qn, targets[i]);
                } else {
                    ASSERT_TRUE(call->confidence == 0.0f);
                    ASSERT_STR_EQ(call->reason, "lexical_value_not_exact_callable");
                }
                matches++;
            }
            ASSERT_EQ(matches, 1);
        }
        if (file)
            cbm_free_result(file);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_generic_callbacks_require_matching_arity) {
    const char *declarations =
        "type Right struct{}\nfunc (Right) Mark() {}\n"
        "type Fn func()\n"
        "type Named func(Right) Right\n"
        "type Alias = func(Right) Right\n"
        "func Legacy(v Right) Right { return v }\n"
        "func Callback[T any](v T, f func(T) T) T { return v }\n"
        "func Nested[T any](v T, f func() func(T) T) T { return v }\n"
        "func UseFn[T any](f func(), t T) T { return t }\n"
        "func Map[A, B any](a A, f func(A) B) B { return f(a) }\n";
    const char *uses =
        "func use() {\n"
        "  namedFn := UseFn(Fn(nil), Right{}); namedFn.Mark()\n"
        "  var f Named; named := Callback(Right{}, f); named.Mark()\n"
        "  var a Alias; alias := Callback(Right{}, a); alias.Mark()\n"
        "  legacy := Callback(Right{}, Legacy); legacy.Mark()\n"
        "  callback := Callback(Right{}, func(Right) Right { return Right{} }); callback.Mark()\n"
        "  callbackArity := Callback(Right{}, func(Right, Right) Right { return Right{} }); "
            "callbackArity.Mark()\n"
        "  resultArity := Callback(Right{}, func(Right) (Right, Right) { "
            "return Right{}, Right{} }); resultArity.Mark()\n"
        "  shortArity := Callback(Right{}, func() Right { return Right{} }); shortArity.Mark()\n"
        "  noResult := Callback(Right{}, func(Right) {}); noResult.Mark()\n"
        "  nested := Nested(Right{}, func() func(Right) Right { return nil }); nested.Mark()\n"
        "  nestedArity := Nested(Right{}, func() func(Right, Right) Right { return nil }); "
            "nestedArity.Mark()\n"
        "  partial := Map[int](0, func(int) Right { return Right{} }); partial.Mark()\n"
        "  partialArity := Map[int](0, func(int, int) Right { return Right{} }); partialArity.Mark()\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Right", .short_name = "Right", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Right.Mark", .short_name = "Mark", .label = "Method",
         .receiver_type = "test.Right", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Fn", .short_name = "Fn", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "func()"},
        {.qualified_name = "test.Named", .short_name = "Named", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "func(Right) Right"},
        {.qualified_name = "test.Alias", .short_name = "Alias", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .alias_target = "func(Right) Right", .go_underlying_type = "func(Right) Right"},
        {.qualified_name = "test.Legacy", .short_name = "Legacy", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Callback", .short_name = "Callback", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Callback[T any](v T, f func(T) T) T"},
        {.qualified_name = "test.Nested", .short_name = "Nested", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Nested[T any](v T, f func() func(T) T) T"},
        {.qualified_name = "test.UseFn", .short_name = "UseFn", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func UseFn[T any](f func(), t T) T"},
        {.qualified_name = "test.Map", .short_name = "Map", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Map[A, B any](a A, f func(A) B) B"},
    };
    const struct {
        const char *text;
        const char *target;
    } sites[] = {
        {"namedFn.Mark()", "test.Right.Mark"},
        {"named.Mark()", "test.Right.Mark"},
        {"alias.Mark()", "test.Right.Mark"},
        {"legacy.Mark()", "test.Right.Mark"},
        {"callback.Mark()", "test.Right.Mark"},
        {"callbackArity.Mark()", NULL},
        {"resultArity.Mark()", NULL},
        {"shortArity.Mark()", NULL},
        {"noResult.Mark()", NULL},
        {"nested.Mark()", "test.Right.Mark"},
        {"nestedArity.Mark()", NULL},
        {"partial.Mark()", "test.Right.Mark"},
        {"partialArity.Mark()", NULL},
    };
    for (int path = 0; path < 3; path++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        const char *source = cbm_arena_sprintf(&arena, "package main\n%s%s",
                                             path == 0 ? declarations : "", uses);
        ASSERT_NOT_NULL(source);
        CBMFileResult *file = path == 0 ? extract_go(source) : NULL;
        CBMResolvedCallArray out = {0};
        if (path == 0) {
            ASSERT_NOT_NULL(file);
            ASSERT_FALSE(file->has_error || file->parse_incomplete);
            out = file->resolved_calls;
        } else if (path == 1) {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                 defs, (int)(sizeof(defs) / sizeof(*defs)), NULL, NULL, 0, NULL, &out);
        } else {
            CBMTypeRegistry *registry =
                cbm_go_build_cross_registry(&arena, defs, (int)(sizeof(defs) / sizeof(*defs)));
            ASSERT_NOT_NULL(registry);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                               "main.go", registry, NULL, NULL, 0, NULL, &out);
        }
        for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); i++) {
            uint32_t start = (uint32_t)(strstr(source, sites[i].text) - source);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != start ||
                    call->site_end_byte != start + strlen(sites[i].text))
                    continue;
                ASSERT_STR_EQ(call->caller_qn, "test.use");
                if (sites[i].target) {
                    ASSERT_TRUE(call->confidence > 0.0f);
                    ASSERT_STR_EQ(call->callee_qn, sites[i].target);
                } else {
                    ASSERT_TRUE(call->confidence == 0.0f);
                }
                matches++;
            }
            ASSERT_EQ(matches, 1);
        }
        if (file)
            cbm_free_result(file);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_repeated_type_parameters_reject_proven_identity_conflicts) {
    const char *declarations =
        "type Right struct{}\nfunc (Right) Mark() {}\n"
        "type Left struct{}\nfunc (Left) Mark() {}\n"
        "type Alias = Right\n"
        "type EmptyA = struct{}\ntype EmptyB = struct{}\n"
        "type FuncA = func() Right\ntype FuncB = func() Right\n"
        "type List = []Right\ntype Items []Right\n"
        "type Rows[T any] = []T\n"
        "type Box[T any] struct{ Value T }\n"
        "type Speaker interface{ Mark() }\ntype Other Speaker\n"
        "type Number int\n"
        "func Pair[T any](a, b T) T { return a }\n"
        "func Witness[T any](a, b T) Right { return Right{} }\n"
        "func KeyValue[T comparable](m map[T]T) T { var t T; return t }\n"
        "func Callback[T any](f func(T) T) T { var t T; return t }\n"
        "func First[T any](a []T, b T) T { return b }\n"
        "func Choose[T, U any](a, b T, u U) U { return u }\n";
    const char *uses =
        "func use() {\n"
        "  same := Pair(Right{}, Right{}); same.Mark()\n"
        "  left := Pair(Left{}, Left{}); left.Mark()\n"
        "  alias := Pair(Right{}, Alias{}); alias.Mark()\n"
        "  reverseAlias := Pair(Alias{}, Right{}); reverseAlias.Mark()\n"
        "  empty := Witness(EmptyA{}, EmptyB{}); empty.Mark()\n"
        "  funcs := Witness(FuncA(nil), FuncB(nil)); funcs.Mark()\n"
        "  list := Witness(List{}, []Right{}); list.Mark()\n"
        "  rows := Witness(Rows[Right]{}, []Right{}); rows.Mark()\n"
        "  items := Witness(Items{}, []Right{}); items.Mark()\n"
        "  reverseItems := Witness([]Right{}, Items{}); reverseItems.Mark()\n"
        "  box := Witness(Box[Right]{}, Box[Right]{}); box.Mark()\n"
        "  iface := Choose[Speaker](Speaker(Right{}), Other(Left{}), Right{}); iface.Mark()\n"
        "  number := Witness(Number(1), 1); number.Mark()\n"
        "  reverseNumber := Witness(1, Number(1)); reverseNumber.Mark()\n"
        "  explicit := Choose[any](Right{}, Left{}, Right{}); explicit.Mark()\n"
        "  mapped := KeyValue(map[Right]Right{}); mapped.Mark()\n"
        "  callback := Callback(func(v Right) Right { return v }); callback.Mark()\n"
        "  badPair := Pair(Right{}, Left{}); badPair.Mark()\n"
        "  badReverse := Pair(Left{}, Right{}); badReverse.Mark()\n"
        "  badAlias := Pair(Alias{}, Left{}); badAlias.Mark()\n"
        "  badMap := KeyValue(map[Right]Left{}); badMap.Mark()\n"
        "  badReverseMap := KeyValue(map[Left]Right{}); badReverseMap.Mark()\n"
        "  badCallback := Callback(func(Right) Left { return Left{} }); badCallback.Mark()\n"
        "  badReverseCallback := Callback(func(Left) Right { return Right{} }); badReverseCallback.Mark()\n"
        "  badFirst := First([]Right{}, Left{}); badFirst.Mark()\n"
        "  badBox := Witness(Box[Right]{}, Box[Left]{}); badBox.Mark()\n"
        "  badSlices := Witness([]Right{}, []Left{}); badSlices.Mark()\n"
        "  badFuncs := Witness(func() Right { return Right{} }, func() Left { return Left{} }); badFuncs.Mark()\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Right", .short_name = "Right", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Left", .short_name = "Left", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Right.Mark", .short_name = "Mark", .label = "Method",
         .receiver_type = "test.Right", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Left.Mark", .short_name = "Mark", .label = "Method",
         .receiver_type = "test.Left", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Alias", .short_name = "Alias", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .alias_target = "Right",
         .go_underlying_type = "Right"},
        {.qualified_name = "test.EmptyA", .short_name = "EmptyA", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .alias_target = "struct{}"},
        {.qualified_name = "test.EmptyB", .short_name = "EmptyB", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .alias_target = "struct{}"},
        {.qualified_name = "test.FuncA", .short_name = "FuncA", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .alias_target = "func() Right", .go_underlying_type = "func() Right"},
        {.qualified_name = "test.FuncB", .short_name = "FuncB", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .alias_target = "func() Right", .go_underlying_type = "func() Right"},
        {.qualified_name = "test.List", .short_name = "List", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .alias_target = "[]Right", .go_underlying_type = "[]Right"},
        {.qualified_name = "test.Items", .short_name = "Items", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "[]Right"},
        {.qualified_name = "test.Rows", .short_name = "Rows", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .alias_target = "[]T",
         .go_generic_declaration = "type Rows[T any] = []T"},
        {.qualified_name = "test.Box", .short_name = "Box", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "type Box[T any] struct{ Value T }"},
        {.qualified_name = "test.Speaker", .short_name = "Speaker", .label = "Interface",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .is_interface = true,
         .method_names_str = "Mark"},
        {.qualified_name = "test.Other", .short_name = "Other", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "Speaker"},
        {.qualified_name = "test.Number", .short_name = "Number", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "int"},
        {.qualified_name = "test.Pair", .short_name = "Pair", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Pair[T any](a, b T) T"},
        {.qualified_name = "test.Witness", .short_name = "Witness", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Witness[T any](a, b T) Right"},
        {.qualified_name = "test.KeyValue", .short_name = "KeyValue", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func KeyValue[T comparable](m map[T]T) T"},
        {.qualified_name = "test.Callback", .short_name = "Callback", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Callback[T any](f func(T) T) T"},
        {.qualified_name = "test.First", .short_name = "First", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func First[T any](a []T, b T) T"},
        {.qualified_name = "test.Choose", .short_name = "Choose", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Choose[T, U any](a, b T, u U) U"},
    };
    const struct { const char *text; const char *target; } sites[] = {
        {"same.Mark()", "test.Right.Mark"}, {"left.Mark()", "test.Left.Mark"},
        {"alias.Mark()", "test.Right.Mark"}, {"reverseAlias.Mark()", "test.Right.Mark"},
        {"empty.Mark()", "test.Right.Mark"}, {"funcs.Mark()", "test.Right.Mark"},
        {"list.Mark()", "test.Right.Mark"}, {"rows.Mark()", "test.Right.Mark"},
        {"items.Mark()", "test.Right.Mark"}, {"reverseItems.Mark()", "test.Right.Mark"},
        {"box.Mark()", "test.Right.Mark"}, {"iface.Mark()", "test.Right.Mark"},
        {"number.Mark()", "test.Right.Mark"}, {"reverseNumber.Mark()", "test.Right.Mark"},
        {"explicit.Mark()", "test.Right.Mark"}, {"mapped.Mark()", "test.Right.Mark"},
        {"callback.Mark()", "test.Right.Mark"},
        {"badPair.Mark()", NULL}, {"badReverse.Mark()", NULL}, {"badAlias.Mark()", NULL},
        {"badMap.Mark()", NULL}, {"badReverseMap.Mark()", NULL},
        {"badCallback.Mark()", NULL}, {"badReverseCallback.Mark()", NULL},
        {"badFirst.Mark()", NULL}, {"badBox.Mark()", NULL},
        {"badSlices.Mark()", NULL}, {"badFuncs.Mark()", NULL},
    };
    for (int path = 0; path < 3; path++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        const char *source = cbm_arena_sprintf(&arena, "package main\n%s%s",
                                             path == 0 ? declarations : "", uses);
        ASSERT_NOT_NULL(source);
        CBMFileResult *file = path == 0 ? extract_go(source) : NULL;
        CBMResolvedCallArray out = {0};
        if (path == 0) {
            ASSERT_NOT_NULL(file);
            ASSERT_FALSE(file->has_error || file->parse_incomplete);
            out = file->resolved_calls;
        } else if (path == 1) {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                 defs, (int)(sizeof(defs) / sizeof(*defs)), NULL, NULL, 0, NULL, &out);
        } else {
            CBMTypeRegistry *registry =
                cbm_go_build_cross_registry(&arena, defs, (int)(sizeof(defs) / sizeof(*defs)));
            ASSERT_NOT_NULL(registry);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                               "main.go", registry, NULL, NULL, 0, NULL, &out);
        }
        for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); i++) {
            const char *site = strstr(source, sites[i].text);
            ASSERT_NOT_NULL(site);
            uint32_t start = (uint32_t)(site - source);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != start ||
                    call->site_end_byte != start + strlen(sites[i].text))
                    continue;
                ASSERT_STR_EQ(call->caller_qn, "test.use");
                if (sites[i].target) {
                    ASSERT_TRUE(call->confidence > 0.0f);
                    ASSERT_STR_EQ(call->callee_qn, sites[i].target);
                } else {
                    ASSERT_TRUE(call->confidence == 0.0f);
                }
                matches++;
            }
            ASSERT_EQ(matches, 1);
        }
        if (file)
            cbm_free_result(file);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_named_composite_arguments_preserve_inference_boundaries) {
    const char *declarations =
        "type Right struct{}\nfunc (Right) Mark() {}\n"
        "type Dict map[string]Right\nfunc (Dict) DictOnly() {}\n"
        "type Keys map[Right]int\n"
        "type Maker func() Right\nfunc (Maker) MakerOnly() {}\n"
        "type Wide func(Right, Right) Right\n"
        "type Pipe chan Right\nfunc (Pipe) PipeOnly() {}\n"
        "type Reader <-chan Right\n"
        "type Writer chan<- Right\n"
        "type Ptr *Right\n"
        "type Table[T any] map[string]T\n"
        "type Factory[T any] func() T\n"
        "type Stream[T any] chan T\n"
        "type Pointer[T any] *T\n"
        "func Value[T any](m map[string]T) T { return m[\"\"] }\n"
        "func Key[T comparable](m map[T]int) T { var t T; return t }\n"
        "func Build[T any](f func() T) T { return f() }\n"
        "func Deref[T any](p *T) T { return *p }\n"
        "func Receive[T any](c <-chan T) T { return <-c }\n"
        "func Send[T any](c chan<- T) T { var t T; return t }\n"
        "func Both[T any](c chan T) T { return <-c }\n"
        "func Nested[T any](f func(<-chan T)) T { var t T; return t }\n"
        "func Spread[T any](v ...<-chan T) T { return <-v[0] }\n"
        "func Keep[T any](v T) T { return v }\n"
        "func Deep[T any](m map[string]map[string]T) T { return m[\"\"][\"\"] }\n"
        "func Callback[T any](v T, f func(T) T) T { return v }\n";
    const char *uses =
        "func use() {\n"
        "  value := Value(Dict{}); value.Mark()\n"
        "  key := Key(Keys{}); key.Mark()\n"
        "  var factory Maker; built := Build(factory); built.Mark()\n"
        "  var ptr Ptr; pointed := Deref(ptr); pointed.Mark()\n"
        "  table := Value(Table[Right]{}); table.Mark()\n"
        "  genericFn := Build(Factory[Right](nil)); genericFn.Mark()\n"
        "  genericPtr := Deref(Pointer[Right](nil)); genericPtr.Mark()\n"
        "  genericChan := Receive(Stream[Right](nil)); genericChan.Mark()\n"
        "  received := Receive(Pipe(nil)); received.Mark()\n"
        "  sent := Send(Pipe(nil)); sent.Mark()\n"
        "  both := Both(Pipe(nil)); both.Mark()\n"
        "  var reader Reader; read := Receive(reader); read.Mark()\n"
        "  badBoth := Both(reader); badBoth.Mark()\n"
        "  badSend := Send(reader); badSend.Mark()\n"
        "  var writer Writer; write := Send(writer); write.Mark()\n"
        "  badReceive := Receive(writer); badReceive.Mark()\n"
        "  nested := Nested(func(<-chan Right) {}); nested.Mark()\n"
        "  badNested := Nested(func(chan Right) {}); badNested.Mark()\n"
        "  spread := Spread([]<-chan Right{}...); spread.Mark()\n"
        "  badSpread := Spread([]chan Right{}...); badSpread.Mark()\n"
        "  single := Spread(Pipe(nil)); single.Mark()\n"
        "  keptMap := Keep(Dict{}); keptMap.DictOnly()\n"
        "  keptFn := Keep(Maker(nil)); keptFn.MakerOnly()\n"
        "  keptChan := Keep(Pipe(nil)); keptChan.PipeOnly()\n"
        "  keptPtr := Keep(Ptr(nil)); keptPtr.Mark()\n"
        "  nestedName := Value(map[string]Dict{}); nestedName.DictOnly()\n"
        "  badMap := Deep(map[string]Dict{}); badMap.Mark()\n"
        "  badCallback := Callback(Right{}, Wide(nil)); badCallback.Mark()\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Right", .short_name = "Right", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Right.Mark", .short_name = "Mark", .label = "Method",
         .receiver_type = "test.Right", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Dict", .short_name = "Dict", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "map[string]Right"},
        {.qualified_name = "test.Dict.DictOnly", .short_name = "DictOnly", .label = "Method",
         .receiver_type = "test.Dict", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Keys", .short_name = "Keys", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "map[Right]int"},
        {.qualified_name = "test.Maker", .short_name = "Maker", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "func() Right"},
        {.qualified_name = "test.Maker.MakerOnly", .short_name = "MakerOnly", .label = "Method",
         .receiver_type = "test.Maker", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Wide", .short_name = "Wide", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_underlying_type = "func(Right, Right) Right"},
        {.qualified_name = "test.Pipe", .short_name = "Pipe", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "chan Right"},
        {.qualified_name = "test.Pipe.PipeOnly", .short_name = "PipeOnly", .label = "Method",
         .receiver_type = "test.Pipe", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Reader", .short_name = "Reader", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "<-chan Right"},
        {.qualified_name = "test.Writer", .short_name = "Writer", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "chan<- Right"},
        {.qualified_name = "test.Ptr", .short_name = "Ptr", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .go_underlying_type = "*Right"},
        {.qualified_name = "test.Table", .short_name = "Table", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "type Table[T any] map[string]T"},
        {.qualified_name = "test.Factory", .short_name = "Factory", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "type Factory[T any] func() T"},
        {.qualified_name = "test.Stream", .short_name = "Stream", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "type Stream[T any] chan T"},
        {.qualified_name = "test.Pointer", .short_name = "Pointer", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "type Pointer[T any] *T"},
        {.qualified_name = "test.Value", .short_name = "Value", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Value[T any](m map[string]T) T"},
        {.qualified_name = "test.Key", .short_name = "Key", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Key[T comparable](m map[T]int) T"},
        {.qualified_name = "test.Build", .short_name = "Build", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Build[T any](f func() T) T"},
        {.qualified_name = "test.Deref", .short_name = "Deref", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Deref[T any](p *T) T"},
        {.qualified_name = "test.Receive", .short_name = "Receive", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Receive[T any](c <-chan T) T"},
        {.qualified_name = "test.Send", .short_name = "Send", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Send[T any](c chan<- T) T"},
        {.qualified_name = "test.Both", .short_name = "Both", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Both[T any](c chan T) T"},
        {.qualified_name = "test.Nested", .short_name = "Nested", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Nested[T any](f func(<-chan T)) T"},
        {.qualified_name = "test.Spread", .short_name = "Spread", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Spread[T any](v ...<-chan T) T"},
        {.qualified_name = "test.Keep", .short_name = "Keep", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Keep[T any](v T) T"},
        {.qualified_name = "test.Deep", .short_name = "Deep", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Deep[T any](m map[string]map[string]T) T"},
        {.qualified_name = "test.Callback", .short_name = "Callback", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .go_generic_declaration = "func Callback[T any](v T, f func(T) T) T"},
    };
    const struct {
        const char *text;
        const char *target;
    } sites[] = {
        {"value.Mark()", "test.Right.Mark"},
        {"key.Mark()", "test.Right.Mark"},
        {"built.Mark()", "test.Right.Mark"},
        {"pointed.Mark()", "test.Right.Mark"},
        {"table.Mark()", "test.Right.Mark"},
        {"genericFn.Mark()", "test.Right.Mark"},
        {"genericPtr.Mark()", "test.Right.Mark"},
        {"genericChan.Mark()", "test.Right.Mark"},
        {"received.Mark()", "test.Right.Mark"},
        {"sent.Mark()", "test.Right.Mark"},
        {"both.Mark()", "test.Right.Mark"},
        {"read.Mark()", "test.Right.Mark"},
        {"badBoth.Mark()", NULL},
        {"badSend.Mark()", NULL},
        {"write.Mark()", "test.Right.Mark"},
        {"badReceive.Mark()", NULL},
        {"nested.Mark()", "test.Right.Mark"},
        {"badNested.Mark()", NULL},
        {"spread.Mark()", "test.Right.Mark"},
        {"badSpread.Mark()", NULL},
        {"single.Mark()", "test.Right.Mark"},
        {"keptMap.DictOnly()", "test.Dict.DictOnly"},
        {"keptFn.MakerOnly()", "test.Maker.MakerOnly"},
        {"keptChan.PipeOnly()", "test.Pipe.PipeOnly"},
        {"keptPtr.Mark()", NULL},
        {"nestedName.DictOnly()", "test.Dict.DictOnly"},
        {"badMap.Mark()", NULL},
        {"badCallback.Mark()", NULL},
    };
    for (int path = 0; path < 3; path++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        const char *source = cbm_arena_sprintf(&arena, "package main\n%s%s",
                                             path == 0 ? declarations : "", uses);
        ASSERT_NOT_NULL(source);
        CBMFileResult *file = path == 0 ? extract_go(source) : NULL;
        CBMResolvedCallArray out = {0};
        if (path == 0) {
            ASSERT_NOT_NULL(file);
            ASSERT_FALSE(file->has_error || file->parse_incomplete);
            out = file->resolved_calls;
        } else if (path == 1) {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                 defs, (int)(sizeof(defs) / sizeof(*defs)), NULL, NULL, 0, NULL, &out);
        } else {
            CBMTypeRegistry *registry =
                cbm_go_build_cross_registry(&arena, defs, (int)(sizeof(defs) / sizeof(*defs)));
            ASSERT_NOT_NULL(registry);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                               "main.go", registry, NULL, NULL, 0, NULL, &out);
        }
        for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); i++) {
            const char *site = strstr(source, sites[i].text);
            ASSERT_NOT_NULL(site);
            uint32_t start = (uint32_t)(site - source);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != start ||
                    call->site_end_byte != start + strlen(sites[i].text))
                    continue;
                ASSERT_STR_EQ(call->caller_qn, "test.use");
                if (sites[i].target) {
                    ASSERT_TRUE(call->confidence > 0.0f);
                    ASSERT_STR_EQ(call->callee_qn, sites[i].target);
                } else {
                    ASSERT_TRUE(call->confidence == 0.0f);
                }
                matches++;
            }
            ASSERT_EQ(matches, 1);
        }
        if (file)
            cbm_free_result(file);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_closure_signatures_keep_grouped_variadic_and_long_positions) {
    const char *sources[] = {
        "package main\nvar fn = func(a, b int, /* extra */ rest ...int) "
            "(x, /* result */ y int) { return a, b }\n",
        "package main\nvar fn = func(a int, b int, c int, d int, e int, f int, g int, h int, "
            "i int, j int, k int, l int, m int, n int, o int, p int) "
            "(int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int) "
            "{ return 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }\n",
        "package main\nvar fn = func() {}\n",
        "package main\nvar fn = func() () {}\n",
        "package main\nvar fn = func() (/*empty*/) {}\n",
    };
    const int param_counts[] = {3, 16, 0, 0, 0}, result_counts[] = {2, 16, 0, 0, 0};
    extern const TSLanguage *tree_sitter_go(void);
    for (size_t i = 0; i < sizeof(sources) / sizeof(*sources); i++) {
        const char *source = sources[i];
        TSParser *parser = ts_parser_new();
        ASSERT_NOT_NULL(parser);
        ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_go()));
        TSTree *tree = cbm_parse_source(parser, source, (uint32_t)strlen(source),
                                       (TSParseOptions){0});
        ASSERT_NOT_NULL(tree);
        TSNode root = ts_tree_root_node(tree);
        ASSERT_FALSE(ts_node_has_error(root));
        TSNode spec = ts_node_named_child(ts_node_named_child(root, 1), 0);
        ASSERT_STR_EQ(ts_node_type(spec), "var_spec");
        TSNode value = ts_node_child_by_field_name(spec, "value", 5);
        TSNode literal = ts_node_named_child(value, 0);
        ASSERT_STR_EQ(ts_node_type(literal), "func_literal");
        CBMArena arena;
        cbm_arena_init(&arena);
        GoLSPContext ctx;
        go_lsp_init(&ctx, &arena, source, (int)strlen(source), NULL, "test", NULL);
        const CBMType *signature = go_eval_expr_type(&ctx, literal);
        ASSERT_EQ(signature->kind, CBM_TYPE_FUNC);
        const CBMType **params = signature->data.func.param_types;
        for (int j = 0; j < param_counts[i]; j++) {
            ASSERT_NOT_NULL(params);
            ASSERT_NOT_NULL(params[j]);
            const CBMType *type = params[j];
            if (i == 0 && j == 2) {
                ASSERT_EQ(type->kind, CBM_TYPE_SLICE);
                type = type->data.slice.elem;
            }
            ASSERT_EQ(type->kind, CBM_TYPE_BUILTIN);
            ASSERT_STR_EQ(type->data.builtin.name, "int");
        }
        if (params)
            ASSERT_NULL(params[param_counts[i]]);
        const CBMType **returns = signature->data.func.return_types;
        for (int j = 0; j < result_counts[i]; j++) {
            ASSERT_NOT_NULL(returns);
            ASSERT_NOT_NULL(returns[j]);
            ASSERT_EQ(returns[j]->kind, CBM_TYPE_BUILTIN);
            ASSERT_STR_EQ(returns[j]->data.builtin.name, "int");
        }
        if (returns)
            ASSERT_NULL(returns[result_counts[i]]);
        ts_tree_delete(tree);
        ts_parser_delete(parser);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_closure_grouped_results_preserve_exact_downstream_calls) {
    const char *source =
        "package main\n"
        "type Item struct{}\n"
        "func (Item) Mark() {}\n"
        "func inspect() {\n"
        "  pair := func() (first, second Item) { return }\n"
        "  first, second := pair()\n"
        "  first.Mark()\n"
        "  second.Mark()\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Item", .short_name = "Item", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Item.Mark", .short_name = "Mark", .label = "Method",
         .def_module_qn = "test", .receiver_type = "test.Item", .lang = CBM_LANG_GO},
    };
    const char *sites[] = {"first.Mark()", "second.Mark()", "pair()"};
    for (int path = 0; path < 3; path++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMFileResult *file = path == 0 ? extract_go(source) : NULL;
        CBMResolvedCallArray out = {0};
        if (path == 0) {
            ASSERT_NOT_NULL(file);
            ASSERT_FALSE(file->has_error || file->parse_incomplete);
            out = file->resolved_calls;
        } else if (path == 1) {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                 defs, 2, NULL, NULL, 0, NULL, &out);
        } else {
            CBMTypeRegistry *registry = cbm_go_build_cross_registry(&arena, defs, 2);
            ASSERT_NOT_NULL(registry);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                               "main.go", registry, NULL, NULL, 0, NULL, &out);
        }
        for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); i++) {
            const char *position = strstr(source, sites[i]);
            ASSERT_NOT_NULL(position);
            uint32_t start = (uint32_t)(position - source);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != start ||
                    call->site_end_byte != start + strlen(sites[i]))
                    continue;
                ASSERT_STR_EQ(call->caller_qn, "test.inspect");
                if (i < 2) {
                    ASSERT_EQ(call->kind, CBM_RESOLVED_INVOCATION);
                    ASSERT_TRUE(call->confidence > 0.0f);
                    ASSERT_STR_EQ(call->callee_qn, "test.Item.Mark");
                } else {
                    ASSERT_TRUE(call->confidence == 0.0f);
                    ASSERT_STR_EQ(call->reason, "lexical_value_not_exact_callable");
                }
                matches++;
            }
            ASSERT_EQ(matches, 1);
        }
        if (file)
            cbm_free_result(file);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_generic_signatures_keep_canonical_imports_and_type_arguments) {
    const char *source =
        "package main\n"
        "import alias \"example.invalid/model\"\n"
        "func Choose[T any](v T) (T, alias.T) { return v, alias.T{} }\n"
        "func Box[T any](v T) alias.Box[T] { return alias.Box[T]{} }\n"
        "func Fixed[U any](v U) alias.T { return alias.T{} }\n"
        "func use() {\n"
        "  _, c := Choose(1); c.Mark()\n"
        "  f := Fixed(1); f.Mark()\n"
        "}\n";
    const char *imports[] = {"alias"};
    const char *packages[] = {"test.model"};
    const char *sites[] = {"c.Mark()", "f.Mark()"};
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Choose", .short_name = "Choose", .label = "Function",
         .def_module_qn = "test", .return_types = "T|alias.T", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Fixed", .short_name = "Fixed", .label = "Function",
         .def_module_qn = "test", .return_types = "alias.T", .lang = CBM_LANG_GO},
        {.qualified_name = "test.model.T", .short_name = "T", .label = "Struct",
         .def_module_qn = "test.model", .lang = CBM_LANG_GO},
        {.qualified_name = "test.model.T.Mark", .short_name = "Mark", .label = "Method",
         .receiver_type = "test.model.T", .def_module_qn = "test.model", .lang = CBM_LANG_GO},
    };
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", NULL, defs, 4,
                        imports, packages, 1, NULL, &out);
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        uint32_t start = (uint32_t)(strstr(source, sites[i]) - source);
        int matches = 0;
        for (int j = 0; j < out.count; j++) {
            const CBMResolvedCall *call = &out.items[j];
            if (call->confidence <= 0 || call->site_start_byte != start ||
                call->site_end_byte != start + strlen(sites[i]))
                continue;
            ASSERT_STR_EQ(call->caller_qn, "test.use");
            ASSERT_STR_EQ(call->callee_qn, "test.model.T.Mark");
            matches++;
        }
        ASSERT_EQ(matches, 1);
    }
    /* The public parser must retain the instance inside a signature as well. */
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    extern const TSLanguage *tree_sitter_go(void);
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_go()));
    TSTree *tree = cbm_parse_source(parser, source, (uint32_t)strlen(source),
                                   (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    TSNode box = ts_node_named_child(root, 3);
    GoLSPContext ctx;
    go_lsp_init(&ctx, &arena, source, (int)strlen(source), NULL, "test", NULL);
    go_lsp_add_import(&ctx, "alias", "test.model");
    const char *params[] = {"T", NULL};
    ctx.signature_type_params = params;
    const CBMType *type = go_parse_type_node(
        &ctx, ts_node_child_by_field_name(box, "result", 6));
    ASSERT_EQ(type->kind, CBM_TYPE_TEMPLATE);
    ASSERT_STR_EQ(type->data.template_type.template_name, "test.model.Box");
    ASSERT_EQ(type->data.template_type.arg_count, 1);
    ASSERT_EQ(type->data.template_type.template_args[0]->kind, CBM_TYPE_TYPE_PARAM);
    ASSERT_STR_EQ(type->data.template_type.template_args[0]->data.type_param.name, "T");
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_grouped_type_parameters_keep_the_sixteenth_argument) {
    const char *source =
        "package main\n"
        "type Right struct{}\n"
        "func (Right) Mark() {}\n"
        "type Q struct{}\n"
        "func (Q) Wrong() {}\n"
        "func Limit[A,B,C,D,E,F,G,H,I,J,K,L,M,N,O,P any]() P { var p P; return p }\n"
        "func Overflow[A,B,C,D,E,F,G,H,I,J,K,L,M,N,O,P,Q any]() Q { var q Q; return q }\n"
        "func use() {\n"
        "  p := Limit[int,int,int,int,int,int,int,int,int,int,int,int,int,int,int,Right](); "
            "p.Mark()\n"
        "  q := Overflow[int,int,int,int,int,int,int,int,int,int,int,int,int,int,int,int,Right](); "
            "q.Mark(); q.Wrong()\n"
        "}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "use", "Right.Mark");
    ASSERT_GTE(idx, 0);
    ASSERT_EQ(r->resolved_calls.items[idx].site_start_byte,
              (uint32_t)(strstr(source, "p.Mark()") - source));
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence > 0.0f);
    ASSERT_EQ(count_resolved(r, "use", "Right.Mark"), 1);
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *call = &r->resolved_calls.items[i];
        if (call->site_start_byte == (uint32_t)(strstr(source, "q.Wrong()") - source))
            ASSERT_TRUE(call->confidence == 0.0f);
    }
    cbm_free_result(r);
    PASS();
}

/* ── Return types + param names ────────────────────────────────── */

TEST(golsp_return_types_extracted) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Foo struct{}\n\n"
                                  "func GetFoo() *Foo { return nil }\n"
                                  "func Multi() (int, error) { return 0, nil }\n");
    ASSERT_NOT_NULL(r);
    /* Verify that return_types are populated on definitions */
    int found_getfoo = 0, found_multi = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "GetFoo") == 0) {
            found_getfoo = 1;
            /* return_type should contain "Foo" or "*Foo" */
            ASSERT_NOT_NULL(r->defs.items[i].return_type);
        }
        if (strcmp(r->defs.items[i].name, "Multi") == 0) {
            found_multi = 1;
        }
    }
    ASSERT_TRUE(found_getfoo);
    ASSERT_TRUE(found_multi);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_param_names_extracted) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "func Process(name string, count int, verbose bool) {}\n");
    ASSERT_NOT_NULL(r);
    /* Verify param_names on the Process def */
    int found = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, "Process") == 0) {
            found = 1;
            /* param_names should be populated in signature */
            ASSERT_NOT_NULL(r->defs.items[i].signature);
        }
    }
    ASSERT_TRUE(found);
    cbm_free_result(r);
    PASS();
}

/* ── Direct function calls ─────────────────────────────────────── */

TEST(golsp_direct_func_call) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "func helper() int { return 42 }\n\n"
                                  "func caller() {\n\thelper()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "caller", "helper"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Stdlib integration ────────────────────────────────────────── */

TEST(golsp_stdlib_os_open) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "import \"os\"\n\n"
                                  "func readFile(path string) {\n"
                                  "\tf, _ := os.Open(path)\n\tf.Close()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "readFile", "os.Open"), 0);
    ASSERT_GTE(require_resolved(r, "readFile", "Close"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_stdlib_fmt_sprintf) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "import \"fmt\"\n\n"
                                  "func format(name string) string {\n"
                                  "\treturn fmt.Sprintf(\"hello %s\", name)\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "format", "fmt.Sprintf"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_stdlib_declarations_keep_signatures_embeds_and_aliases) {
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry reg;
    cbm_registry_init(&reg, &arena);
    cbm_go_stdlib_register(&reg, &arena);
    cbm_registry_finalize(&reg);
    const CBMRegisteredFunc *request = cbm_registry_lookup_func(&reg, "net/http.NewRequest");
    ASSERT_NOT_NULL(request);
    ASSERT_EQ(request->min_params, 3);
    ASSERT_EQ(request->signature->kind, CBM_TYPE_FUNC);
    const CBMType **params = request->signature->data.func.param_types;
    ASSERT_NOT_NULL(params);
    ASSERT_STR_EQ(params[0]->data.builtin.name, "string");
    ASSERT_STR_EQ(params[1]->data.builtin.name, "string");
    ASSERT_STR_EQ(params[2]->data.named.qualified_name, "io.Reader");
    ASSERT_NULL(params[3]);
    const CBMType **returns = request->signature->data.func.return_types;
    ASSERT_EQ(returns[0]->kind, CBM_TYPE_POINTER);
    ASSERT_STR_EQ(returns[0]->data.pointer.elem->data.named.qualified_name, "net/http.Request");
    ASSERT_STR_EQ(returns[1]->data.named.qualified_name, "builtin.error");
    ASSERT_NULL(returns[2]);
    const CBMRegisteredFunc *read = cbm_registry_lookup_func(&reg, "encoding/csv.Reader.Read");
    ASSERT_NOT_NULL(read);
    ASSERT_NULL(read->signature->data.func.param_types);
    ASSERT_EQ(read->signature->data.func.return_types[0]->kind, CBM_TYPE_SLICE);
    ASSERT_STR_EQ(read->signature->data.func.return_types[0]->data.slice.elem->data.builtin.name,
                  "string");
    ASSERT_STR_EQ(read->signature->data.func.return_types[1]->data.named.qualified_name,
                  "builtin.error");
    const CBMRegisteredFunc *header =
        cbm_registry_lookup_func(&reg, "net/http.ResponseWriter.Header");
    ASSERT_NOT_NULL(header);
    ASSERT_STR_EQ(header->signature->data.func.return_types[0]->data.named.qualified_name,
                  "net/http.Header");
    const CBMRegisteredType *pair = cbm_registry_lookup_type(&reg, "bufio.ReadWriter");
    ASSERT_NOT_NULL(pair);
    ASSERT_STR_EQ(pair->field_names[0], "Reader");
    ASSERT_STR_EQ(pair->field_names[1], "Writer");
    ASSERT_EQ(pair->field_types[0]->kind, CBM_TYPE_POINTER);
    ASSERT_STR_EQ(pair->embedded_types[0], "bufio.Reader");
    ASSERT_STR_EQ(pair->embedded_types[1], "bufio.Writer");
    ASSERT_NULL(pair->embedded_types[2]);
    const CBMRegisteredType *mode = cbm_registry_lookup_type(&reg, "os.FileMode");
    ASSERT_NOT_NULL(mode);
    ASSERT_STR_EQ(mode->alias_of, "io/fs.FileMode");
    const CBMRegisteredFunc *mode_string =
        cbm_registry_lookup_method_aliased(&reg, "os.FileMode", "String");
    ASSERT_NOT_NULL(mode_string);
    ASSERT_STR_EQ(mode_string->qualified_name, "io/fs.FileMode.String");
    const CBMRegisteredType *error = cbm_registry_lookup_type(&reg, "builtin.error");
    ASSERT_NOT_NULL(error);
    ASSERT_TRUE(error->is_interface);
    ASSERT_STR_EQ(error->method_names[0], "Error");
    const CBMRegisteredFunc *sprintf = cbm_registry_lookup_func(&reg, "fmt.Sprintf");
    ASSERT_NOT_NULL(sprintf);
    ASSERT_EQ(sprintf->min_params, 1);
    ASSERT_EQ(sprintf->signature->data.func.param_types[1]->kind, CBM_TYPE_SLICE);
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_stdlib_field_and_interface_chains_keep_exact_sites) {
    const char *source =
        "package main\n"
        "import \"bufio\"\n"
        "import \"encoding/csv\"\n"
        "import \"net/http\"\n"
        "import \"net/http/httptest\"\n"
        "import \"os\"\n"
        "import \"strings\"\n"
        "type Decoy struct{}\n"
        "func (*Decoy) Set(string, string) {}\n"
        "func (*Decoy) String() {}\n"
        "func (*Decoy) Error() {}\n"
        "func (*Decoy) Query() {}\n"
        "func (*Decoy) Get(string) {}\n"
        "func (*Decoy) Read() {}\n"
        "func (*Decoy) ReadAll() {}\n"
        "func (*Decoy) Flush() {}\n"
        "func inspect(w http.ResponseWriter, err error, pair *bufio.ReadWriter, mode os.FileMode) {\n"
        "    w.Header().Set(\"X\", \"v\")\n"
        "    req, reqErr := http.NewRequest(\"GET\", \"https://example.test/?q=v\", nil)\n"
        "    req.Header.Set(\"X\", \"v\")\n"
        "    req.URL.Query().Get(\"q\")\n"
        "    reqErr.Error()\n"
        "    rec := httptest.NewRecorder()\n"
        "    rec.Body.String()\n"
        "    rec.Header().Set(\"X\", \"v\")\n"
        "    reader := csv.NewReader(strings.NewReader(\"a,b\\n\"))\n"
        "    row, csvErr := reader.Read()\n"
        "    csvErr.Error()\n"
        "    reader.ReadAll()\n"
        "    pair.ReadString('\\n')\n"
        "    pair.Writer.Flush()\n"
        "    mode.String()\n"
        "    err.Error()\n"
        "    converted := error(err)\n"
        "    converted.Error()\n"
        "    _ = row\n"
        "}\n";
    const char *sites[] = {
        "w.Header().Set(\"X\", \"v\")", "w.Header()",
        "http.NewRequest(\"GET\", \"https://example.test/?q=v\", nil)",
        "req.Header.Set(\"X\", \"v\")", "req.URL.Query().Get(\"q\")", "req.URL.Query()",
        "reqErr.Error()", "httptest.NewRecorder()", "rec.Body.String()",
        "rec.Header().Set(\"X\", \"v\")", "rec.Header()",
        "csv.NewReader(strings.NewReader(\"a,b\\n\"))", "strings.NewReader(\"a,b\\n\")",
        "reader.Read()", "csvErr.Error()", "reader.ReadAll()", "pair.ReadString('\\n')",
        "pair.Writer.Flush()", "mode.String()", "err.Error()", "error(err)", "converted.Error()",
    };
    const char *targets[] = {
        "net/http.Header.Set", "net/http.ResponseWriter.Header", "net/http.NewRequest",
        "net/http.Header.Set", "net/url.Values.Get", "net/url.URL.Query", "builtin.error.Error",
        "net/http/httptest.NewRecorder", "bytes.Buffer.String", "net/http.Header.Set",
        "net/http/httptest.ResponseRecorder.Header", "encoding/csv.NewReader",
        "strings.NewReader", "encoding/csv.Reader.Read", "builtin.error.Error",
        "encoding/csv.Reader.ReadAll", "bufio.Reader.ReadString", "bufio.Writer.Flush",
        "io/fs.FileMode.String", "builtin.error.Error", "error", "builtin.error.Error",
    };
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Decoy", .short_name = "Decoy", .label = "Struct"},
        {.qualified_name = "test.Decoy.Set", .short_name = "Set", .label = "Method",
         .receiver_type = "test.Decoy"},
        {.qualified_name = "test.Decoy.String", .short_name = "String", .label = "Method",
         .receiver_type = "test.Decoy"},
        {.qualified_name = "test.Decoy.Error", .short_name = "Error", .label = "Method",
         .receiver_type = "test.Decoy"},
        {.qualified_name = "test.Decoy.Query", .short_name = "Query", .label = "Method",
         .receiver_type = "test.Decoy"},
        {.qualified_name = "test.Decoy.Get", .short_name = "Get", .label = "Method",
         .receiver_type = "test.Decoy"},
        {.qualified_name = "test.Decoy.Read", .short_name = "Read", .label = "Method",
         .receiver_type = "test.Decoy"},
        {.qualified_name = "test.Decoy.ReadAll", .short_name = "ReadAll", .label = "Method",
         .receiver_type = "test.Decoy"},
        {.qualified_name = "test.Decoy.Flush", .short_name = "Flush", .label = "Method",
         .receiver_type = "test.Decoy"},
    };
    for (int mode = 0; mode < 3; mode++) {
        CBMFileResult *r = extract_go(source);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error || r->parse_incomplete);
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = r->resolved_calls;
        if (mode) {
            out = (CBMResolvedCallArray){0};
            if (mode == 1) {
                cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                     defs, 9, NULL, NULL, 0, NULL, &out);
            } else {
                CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 9);
                ASSERT_NOT_NULL(reg);
                cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                                   "main.go", reg, NULL, NULL, 0, NULL, &out);
            }
        }
        ASSERT_EQ(out.count, 22);
        for (int i = 0; i < 22; i++) {
            const CBMResolvedCall *call = &out.items[i];
            ASSERT_STR_EQ(call->caller_qn, "test.inspect");
            ASSERT_STR_EQ(call->callee_qn, targets[i]);
            ASSERT_EQ(call->site_start_byte, (uint32_t)(strstr(source, sites[i]) - source));
            ASSERT_EQ(call->site_end_byte, call->site_start_byte + strlen(sites[i]));
            if (i == 20) {
                ASSERT_STR_EQ(call->strategy, "lsp_type_conversion");
                ASSERT_TRUE(call->confidence == 0.0f);
            } else if (i == 1 || i == 6 || i == 14 || i == 19 || i == 21) {
                ASSERT_TRUE(call->confidence == 0.0f);
                ASSERT_STR_EQ(call->reason, "dynamic_callable_target_unknown");
            } else {
                ASSERT_TRUE(call->confidence > 0.0f);
                ASSERT_NULL(call->reason);
            }
            if (i == 1 || i == 6 || i == 14 || i == 19 || i == 21)
                ASSERT_STR_EQ(call->strategy, "lsp_interface_dispatch");
        }
        cbm_arena_destroy(&arena);
        cbm_free_result(r);
    }
    PASS();
}

/* ── Select receive ────────────────────────────────────────────── */

TEST(golsp_select_receive) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Msg struct{}\n\n"
                                  "func (m *Msg) Process() {}\n\n"
                                  "func worker(ch chan *Msg, done chan bool) {\n"
                                  "\tselect {\n\tcase msg := <-ch:\n\t\tmsg.Process()\n"
                                  "\tcase <-done:\n\t\treturn\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "worker", "Process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Struct field access ───────────────────────────────────────── */

TEST(golsp_struct_field_access) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type User struct {\n\tName    string\n\tAge     int\n\tProfile *Profile\n}\n\n"
                   "type Profile struct {\n\tBio string\n}\n\n"
                   "func (p *Profile) Summary() string { return \"\" }\n\n"
                   "func showUser(u *User) {\n\t_ = u.Name\n\tp := u.Profile\n\tp.Summary()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "showUser", "Summary"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Pointer/value receivers ───────────────────────────────────── */

TEST(golsp_imported_struct_fields_retain_types_in_closures) {
    const char *source =
        "package main\n"
        "import tm \"time\"\n"
        "import mh \"hash/maphash\"\n"
        "type Holder struct { At tm.Time; Hash *mh.Hash }\n"
        "type Embedded struct { tm.Time }\n"
        "func inspect(h *Holder) {\n"
        "    h.At.Equal(tm.Time{})\n"
        "    h.Hash.WriteString(\"x\")\n"
        "    _ = func(h *Holder) { h.At.Before(tm.Time{}) }\n"
        "}\n"
        "func inspectEmbedded(h *Embedded) { h.Before(tm.Time{}) }\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    ASSERT_EQ(r->resolved_calls.count, 4);
    const char *targets[] = {"time.Time.Equal", "hash/maphash.Hash.WriteString",
                              "time.Time.Before", "time.Time.Before"};
    const char *sites[] = {"h.At.Equal(tm.Time{})", "h.Hash.WriteString(\"x\")",
                            "h.At.Before(tm.Time{})", "h.Before(tm.Time{})"};
    for (int i = 0; i < 4; i++) {
        int found = require_resolved(r, i == 3 ? "inspectEmbedded" : "inspect", targets[i]);
        ASSERT_GTE(found, 0);
        const CBMResolvedCall *rc = &r->resolved_calls.items[found];
        ASSERT_STR_EQ(rc->callee_qn, targets[i]);
        if (i == 1)
            ASSERT_STR_EQ(rc->reason, "external_symbol_not_indexed");
        else
            ASSERT_TRUE(rc->confidence > 0.0f);
        ASSERT_EQ(rc->site_start_byte, (uint32_t)(strstr(source, sites[i]) - source));
        ASSERT_EQ(rc->site_end_byte, rc->site_start_byte + (uint32_t)strlen(sites[i]));
    }
    ASSERT_EQ(r->calls.count, 4);
    for (int i = 0; i < r->calls.count; i++) {
        ASSERT_TRUE(r->calls.items[i].suppress_name_fallback);
        ASSERT_FALSE(r->calls.items[i].requires_lsp_resolution);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_crossfile_imported_struct_fields_keep_source_and_canonical_imports) {
    const char *source =
        "package main\n"
        "import tm \"time\"\n"
        "import svc \"example.org/project\"\n"
        "type Holder struct { At tm.Time; Client *svc.Client }\n"
        "type Embedded struct { tm.Time }\n"
        "func inspect(h *Holder) { h.At.Before(tm.Time{}); h.Client.Do() }\n"
        "func inspectEmbedded(h *Embedded) { h.Before(tm.Time{}) }\n"
        "func inspectDeclared(h *Declared) { h.Before(tm.Time{}) }\n"
        "func inspectScoped(h *Scoped) { h.Before(tm.Time{}) }\n";
    const char *decl_names[] = {"clock", NULL};
    const char *decl_imports[] = {"time", NULL};
    const char *decoy_imports[] = {"test.service", NULL};
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.Holder", .short_name = "Holder", .label = "Struct",
         .def_module_qn = "test.main", .field_defs = "At:tm.Time|Client:*svc.Client",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.service.Client", .short_name = "Client", .label = "Struct",
         .def_module_qn = "test.service", .lang = CBM_LANG_GO},
        {.qualified_name = "test.service.Client.Do", .short_name = "Do", .label = "Method",
         .def_module_qn = "test.service", .receiver_type = "test.service.Client",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.main.Embedded", .short_name = "Embedded", .label = "Struct",
         .def_module_qn = "test.main", .embedded_types = "test.main.tm.Time",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.main.Declared", .short_name = "Declared", .label = "Struct",
         .def_module_qn = "test.main", .embedded_types = "clock.Time", .lang = CBM_LANG_GO,
         .go_type_import_names = decl_names, .go_type_import_qns = decl_imports},
        {.qualified_name = "test.main.Scoped", .short_name = "Scoped", .label = "Struct",
         .def_module_qn = "test.main", .embedded_types = "clock.Time", .lang = CBM_LANG_GO,
         .go_type_import_names = decl_names, .go_type_import_qns = decoy_imports,
         .type_scope = "clock.Time=time.Time"},
    };
    const char *import_names[] = {"svc"};
    const char *import_qns[] = {"test.service"};
    for (int prebuilt = 0; prebuilt < 2; prebuilt++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (prebuilt) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 6);
            ASSERT_NOT_NULL(reg);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main",
                                               "main.go", reg, import_names, import_qns, 1, NULL,
                                               &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", "main.go", defs,
                                 6, import_names, import_qns, 1, NULL, &out);
        }
        ASSERT_EQ(out.count, 5);
        ASSERT_GTE(find_resolved_arr_confident(&out, "inspect", "time.Time.Before"), 0);
        ASSERT_GTE(find_resolved_arr_confident(&out, "inspect", "test.service.Client.Do"), 0);
        ASSERT_GTE(find_resolved_arr_confident(&out, "inspectEmbedded", "time.Time.Before"), 0);
        ASSERT_GTE(find_resolved_arr_confident(&out, "inspectDeclared", "time.Time.Before"), 0);
        ASSERT_GTE(find_resolved_arr_confident(&out, "inspectScoped", "time.Time.Before"), 0);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_anonymous_struct_fields_keep_types_and_exact_sites) {
    const char *source =
        "package main\n"
        "import tm \"time\"\n"
        "var held struct { First, Last tm.Time; Inner struct { At *tm.Time }; Unknown any }\n"
        "func inspect() {\n"
        "    held.First.IsZero()\n"
        "    held.Last.Equal(tm.Time{})\n"
        "    held.Inner.At.Before(tm.Time{})\n"
        "    local := &struct { At tm.Time }{}\n"
        "    local.At.IsZero()\n"
        "    held.Unknown.IsZero()\n"
        "    held.Missing.IsZero()\n"
        "}\n";
    for (int mode = 0; mode < 3; mode++) {
        CBMFileResult *r = extract_go(source);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error || r->parse_incomplete);
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = r->resolved_calls;
        if (mode) {
            out = (CBMResolvedCallArray){0};
            if (mode == 1) {
                cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                     NULL, 0, NULL, NULL, 0, NULL, &out);
            } else {
                CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, NULL, 0);
                ASSERT_NOT_NULL(reg);
                cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                                   "main.go", reg, NULL, NULL, 0, NULL, &out);
            }
        }
        ASSERT_EQ(out.count, 6);
        const char *sites[] = {"held.First.IsZero()", "held.Last.Equal(tm.Time{})",
                                "held.Inner.At.Before(tm.Time{})", "local.At.IsZero()",
                                "held.Unknown.IsZero()", "held.Missing.IsZero()"};
        const char *targets[] = {"time.Time.IsZero", "time.Time.Equal", "time.Time.Before",
                                  "time.Time.IsZero"};
        for (int i = 0; i < 6; i++) {
            const CBMResolvedCall *call = &out.items[i];
            ASSERT_EQ(call->site_start_byte, (uint32_t)(strstr(source, sites[i]) - source));
            ASSERT_EQ(call->site_end_byte, call->site_start_byte + strlen(sites[i]));
            if (i < 4) {
                ASSERT_TRUE(call->confidence > 0.0f);
                ASSERT_STR_EQ(call->callee_qn, targets[i]);
            } else {
                ASSERT_TRUE(call->confidence == 0.0f);
                ASSERT_STR_EQ(call->reason, "unknown_receiver_type");
            }
        }
        cbm_arena_destroy(&arena);
        cbm_free_result(r);
    }
    PASS();
}

TEST(golsp_anonymous_embedded_stdlib_methods_keep_exact_sites) {
    const char *source =
        "package main\n"
        "import syn \"sync\"\n"
        "var value struct { syn.Mutex }\n"
        "var pointer struct { *syn.Mutex }\n"
        "func inspect() {\n"
        "    value.Lock()\n"
        "    value.Unlock()\n"
        "    pointer.Lock()\n"
        "    pointer.Mutex.Unlock()\n"
        "}\n";
    const char *sites[] = {"value.Lock()", "value.Unlock()", "pointer.Lock()",
                            "pointer.Mutex.Unlock()"};
    const char *targets[] = {"sync.Mutex.Lock", "sync.Mutex.Unlock", "sync.Mutex.Lock",
                              "sync.Mutex.Unlock"};
    for (int mode = 0; mode < 3; mode++) {
        CBMFileResult *r = extract_go(source);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error || r->parse_incomplete);
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = r->resolved_calls;
        if (mode) {
            out = (CBMResolvedCallArray){0};
            if (mode == 1) {
                cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                     NULL, 0, NULL, NULL, 0, NULL, &out);
            } else {
                CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, NULL, 0);
                ASSERT_NOT_NULL(reg);
                cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                                   "main.go", reg, NULL, NULL, 0, NULL, &out);
            }
        }
        ASSERT_EQ(out.count, 4);
        for (int i = 0; i < 4; i++) {
            const CBMResolvedCall *call = &out.items[i];
            ASSERT_STR_EQ(call->caller_qn, "test.inspect");
            ASSERT_STR_EQ(call->callee_qn, targets[i]);
            ASSERT_STR_EQ(call->strategy, i < 3 ? "lsp_embed_dispatch" : "lsp_type_dispatch");
            ASSERT_TRUE(call->confidence > 0.0f);
            ASSERT_EQ(call->site_start_byte, (uint32_t)(strstr(source, sites[i]) - source));
            ASSERT_EQ(call->site_end_byte, call->site_start_byte + strlen(sites[i]));
        }
        cbm_arena_destroy(&arena);
        cbm_free_result(r);
    }
    PASS();
}

TEST(golsp_anonymous_embedded_members_respect_depth_and_ambiguity) {
    const char *source =
        "package main\n"
        "import tm \"time\"\n"
        "type Leaf struct { At tm.Time }\n"
        "func (l *Leaf) Make() *tm.Time { return nil }\n"
        "type Left struct { Leaf }\n"
        "type Right struct { Leaf }\n"
        "type Other struct {}\n"
        "func (o *Other) Make() *tm.Time { return nil }\n"
        "type WithField struct { Make func() *tm.Time }\n"
        "type Loop struct { *Loop }\n"
        "type Factory interface { Make() *tm.Time }\n"
        "var plain struct { Leaf }\n"
        "var pointer struct { *Leaf }\n"
        "var shallow struct { Leaf; Right }\n"
        "var deep struct { Left }\n"
        "var shadow struct { Leaf; Make func() *tm.Time }\n"
        "var ambiguous struct { Leaf; Other }\n"
        "var diamond struct { Left; Right }\n"
        "var conflict struct { Leaf; WithField }\n"
        "var cyclic struct { Loop }\n"
        "var interf struct { Factory }\n"
        "func inspect() {\n"
        "    plain.Make().IsZero()\n"
        "    pointer.Make().IsZero()\n"
        "    shallow.Make().IsZero()\n"
        "    deep.At.IsZero()\n"
        "    shadow.Make().IsZero()\n"
        "    ambiguous.Make()\n"
        "    diamond.Make()\n"
        "    conflict.Make()\n"
        "    cyclic.Missing()\n"
        "    interf.Make()\n"
        "}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    ASSERT_EQ(r->resolved_calls.count, 14);
    const char *sites[] = {
        "plain.Make().IsZero()", "plain.Make()", "pointer.Make().IsZero()", "pointer.Make()",
        "shallow.Make().IsZero()", "shallow.Make()", "deep.At.IsZero()",
        "shadow.Make().IsZero()", "shadow.Make()", "ambiguous.Make()", "diamond.Make()",
        "conflict.Make()", "cyclic.Missing()", "interf.Make()",
    };
    const char *targets[] = {
        "time.Time.IsZero", "test.Leaf.Make", "time.Time.IsZero", "test.Leaf.Make",
        "time.Time.IsZero", "test.Leaf.Make", "time.Time.IsZero", "time.Time.IsZero",
    };
    for (int i = 0; i < 14; i++) {
        uint32_t start = (uint32_t)(strstr(source, sites[i]) - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        const CBMResolvedCall *call = NULL;
        int matches = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            if (r->resolved_calls.items[j].site_start_byte == start &&
                r->resolved_calls.items[j].site_end_byte == end) {
                call = &r->resolved_calls.items[j];
                matches++;
            }
        }
        ASSERT_EQ(matches, 1);
        ASSERT_STR_EQ(call->caller_qn, "test.inspect");
        if (i < 8) {
            ASSERT_TRUE(call->confidence > 0.0f);
            ASSERT_STR_EQ(call->callee_qn, targets[i]);
            if (i == 1 || i == 3 || i == 5)
                ASSERT_STR_EQ(call->strategy, "lsp_embed_dispatch");
        } else {
            ASSERT_TRUE(call->confidence == 0.0f);
            ASSERT_STR_EQ(call->strategy, "lsp_unresolved");
            ASSERT_STR_EQ(call->reason, i == 8 ? "lexical_value_not_exact_callable"
                                               : "unknown_receiver_type");
        }
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_function_results_keep_container_shapes_and_exact_sites) {
    const char *source =
        "package main\n"
        "import tm \"time\"\n"
        "type Item struct { At tm.Time }\n"
        "func values() []Item { return nil }\n"
        "func pointers() []*Item { return nil }\n"
        "func mapping() map[string]*Item { return nil }\n"
        "func pair() ([]Item, error) { return nil, nil }\n"
        "func grouped() (a, b []*Item) { return nil, nil }\n"
        "func imported() []tm.Time { return nil }\n"
        "func channel() <-chan *Item { return nil }\n"
        "func (i *Item) Children() []*Item { return nil }\n"
        "func inspect(root *Item) {\n"
        "    for _, v := range values() { v.At.IsZero() }\n"
        "    for _, p := range pointers() { p.At.Before(tm.Time{}) }\n"
        "    for _, m := range mapping() { m.At.Equal(tm.Time{}) }\n"
        "    a, err := pair()\n"
        "    for _, t := range a { t.At.IsZero() }\n"
        "    first, second := grouped()\n"
        "    for _, f := range first { f.At.IsZero() }\n"
        "    second[0].At.IsZero()\n"
        "    for _, stamp := range imported() { stamp.IsZero() }\n"
        "    received := <-channel()\n"
        "    received.At.IsZero()\n"
        "    for _, child := range root.Children() { child.At.IsZero() }\n"
        "    _ = err\n"
        "}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    ASSERT_EQ(r->resolved_calls.count, 17);
    const char *sites[] = {"v.At.IsZero()", "p.At.Before(tm.Time{})", "m.At.Equal(tm.Time{})",
                            "t.At.IsZero()", "f.At.IsZero()", "second[0].At.IsZero()",
                            "stamp.IsZero()", "received.At.IsZero()", "child.At.IsZero()"};
    for (int i = 0; i < 9; i++) {
        uint32_t start = (uint32_t)(strstr(source, sites[i]) - source);
        int matches = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *call = &r->resolved_calls.items[j];
            ASSERT_TRUE(call->confidence > 0.0f);
            if (call->site_start_byte != start)
                continue;
            ASSERT_STR_EQ(call->caller_qn, "test.inspect");
            ASSERT_STR_EQ(call->callee_qn, i == 1 ? "time.Time.Before"
                                         : i == 2 ? "time.Time.Equal" : "time.Time.IsZero");
            ASSERT_EQ(call->site_end_byte, start + strlen(sites[i]));
            matches++;
        }
        ASSERT_EQ(matches, 1);
    }
    cbm_free_result(r);
    r = extract_go("package main\ntype Item struct {}\nfunc () Make() *Item { return nil }\n");
    ASSERT_NOT_NULL(r);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_crossfile_embedded_record_fields_keep_metadata_and_ambiguity) {
    const char *single_source =
        "package main\n"
        "import tm \"time\"\n"
        "func (r *Record) Failed() bool { return false }\n"
        "type Record struct { Time tm.Time }\n"
        "type Row struct { Record; Nested struct { *Record } }\n"
        "type PtrRow struct { *Record }\n"
        "func inspect(row *Row, ptr *PtrRow) {\n"
        "    row.Time.Before(tm.Time{})\n"
        "    ptr.Time.Equal(tm.Time{})\n"
        "}\n";
    CBMFileResult *r = extract_go(single_source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    int embedded_defs = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (!d->qualified_name || (strcmp(d->qualified_name, "test.Row") != 0 &&
                                   strcmp(d->qualified_name, "test.PtrRow") != 0))
            continue;
        ASSERT_NOT_NULL(d->base_classes);
        ASSERT_STR_EQ(d->base_classes[0],
                      strcmp(d->name, "Row") == 0 ? "Record" : "*Record");
        ASSERT_NULL(d->base_classes[1]);
        embedded_defs++;
    }
    ASSERT_EQ(embedded_defs, 2);
    ASSERT_EQ(r->resolved_calls.count, 2);
    const char *single_sites[] = {"row.Time.Before(tm.Time{})", "ptr.Time.Equal(tm.Time{})"};
    for (int i = 0; i < 2; i++) {
        const CBMResolvedCall *call = &r->resolved_calls.items[i];
        ASSERT_TRUE(call->confidence > 0.0f);
        ASSERT_STR_EQ(call->callee_qn, i == 0 ? "time.Time.Before" : "time.Time.Equal");
        ASSERT_EQ(call->site_start_byte,
                  (uint32_t)(strstr(single_source, single_sites[i]) - single_source));
        ASSERT_EQ(call->site_end_byte, call->site_start_byte + strlen(single_sites[i]));
    }
    cbm_free_result(r);

    const char *source =
        "package usage\n"
        "import tm \"time\"\n"
        "func inspect(row *Row, ptr *PtrRow, diamond *Diamond, shadow *Shadow) {\n"
        "    row.Time.Before(tm.Time{})\n"
        "    ptr.Time.Equal(tm.Time{})\n"
        "    diamond.Time.Before(tm.Time{})\n"
        "    shadow.Time.Before(tm.Time{})\n"
        "    row.Failed()\n"
        "    ptr.Ready()\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.usage.Record.Failed", .short_name = "Failed", .label = "Method",
         .def_module_qn = "test.usage", .receiver_type = "test.usage.Record",
         .return_types = "bool", .lang = CBM_LANG_GO},
        {.qualified_name = "test.usage.Record", .short_name = "Record", .label = "Struct",
         .def_module_qn = "test.usage", .field_defs = "Time:tm.Time", .lang = CBM_LANG_GO},
        {.qualified_name = "test.usage.Row", .short_name = "Row", .label = "Struct",
         .def_module_qn = "test.usage", .embedded_types = "Record", .lang = CBM_LANG_GO},
        {.qualified_name = "test.usage.PtrRow", .short_name = "PtrRow", .label = "Struct",
         .def_module_qn = "test.usage", .embedded_types = "*Record", .lang = CBM_LANG_GO},
        {.qualified_name = "test.usage.Left", .short_name = "Left", .label = "Struct",
         .def_module_qn = "test.usage", .embedded_types = "Record", .lang = CBM_LANG_GO},
        {.qualified_name = "test.usage.Right", .short_name = "Right", .label = "Struct",
         .def_module_qn = "test.usage", .embedded_types = "test.usage.Record",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.usage.Diamond", .short_name = "Diamond", .label = "Struct",
         .def_module_qn = "test.usage", .embedded_types = "Left|Right", .lang = CBM_LANG_GO},
        {.qualified_name = "test.usage.Shadow", .short_name = "Shadow", .label = "Struct",
         .def_module_qn = "test.usage", .embedded_types = "Record", .field_defs = "Time:any",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.usage.Record.Ready", .short_name = "Ready", .label = "Method",
         .def_module_qn = "test.usage", .receiver_type = "test.usage.Record",
         .return_types = "bool", .lang = CBM_LANG_GO},
    };
    const char *sites[] = {"row.Time.Before(tm.Time{})", "ptr.Time.Equal(tm.Time{})",
                            "diamond.Time.Before(tm.Time{})", "shadow.Time.Before(tm.Time{})",
                            "row.Failed()", "ptr.Ready()"};
    /* A method may create a receiver placeholder before the real type arrives. */
    for (int mode = 0; mode < 4; mode++) {
        CBMLSPDef ordered[9];
        if (mode < 2) {
            memcpy(ordered, defs, sizeof(ordered));
        } else {
            memcpy(ordered, defs + 1, 8 * sizeof(*ordered));
            ordered[8] = defs[0];
        }
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (mode % 2) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, ordered, 9);
            ASSERT_NOT_NULL(reg);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.usage",
                                               "usage/inspect.go", reg, NULL, NULL, 0, NULL,
                                               &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.usage",
                                 "usage/inspect.go", ordered, 9, NULL, NULL, 0, NULL, &out);
        }
        ASSERT_EQ(out.count, 6);
        for (int i = 0; i < 6; i++) {
            const CBMResolvedCall *call = &out.items[i];
            ASSERT_EQ(call->site_start_byte, (uint32_t)(strstr(source, sites[i]) - source));
            ASSERT_EQ(call->site_end_byte, call->site_start_byte + strlen(sites[i]));
            if (i < 2) {
                ASSERT_TRUE(call->confidence > 0.0f);
                ASSERT_STR_EQ(call->callee_qn, i == 0 ? "time.Time.Before" : "time.Time.Equal");
            } else if (i < 4) {
                ASSERT_TRUE(call->confidence == 0.0f);
                ASSERT_STR_EQ(call->strategy, "lsp_unresolved");
            } else {
                ASSERT_TRUE(call->confidence > 0.0f);
                ASSERT_STR_EQ(call->callee_qn,
                              i == 4 ? "test.usage.Record.Failed" : "test.usage.Record.Ready");
                ASSERT_STR_EQ(call->strategy, "lsp_embed_dispatch");
            }
        }
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_unresolved_embed_alias_does_not_select_the_root_module) {
    const char *source = "package app\nfunc inspect(w *Wrap) { w.Method() }\n";
    /* Wrap's declaration imports an unindexed package under the name repo.
     * The repository root also contains a Record type with this method. */
    CBMLSPDef defs[] = {
        {.qualified_name = "repo.Wrap", .short_name = "Wrap", .label = "Struct",
         .def_module_qn = "repo", .embedded_types = "repo.Record", .lang = CBM_LANG_GO},
        {.qualified_name = "repo.Record", .short_name = "Record", .label = "Struct",
         .def_module_qn = "repo", .lang = CBM_LANG_GO},
        {.qualified_name = "repo.Record.Method", .short_name = "Method", .label = "Method",
         .def_module_qn = "repo", .receiver_type = "repo.Record", .lang = CBM_LANG_GO},
    };
    for (int prebuilt = 0; prebuilt < 2; prebuilt++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (prebuilt) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 3);
            ASSERT_NOT_NULL(reg);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "repo",
                                               "use.go", reg, NULL, NULL, 0, NULL, &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "repo", "use.go", defs, 3,
                                 NULL, NULL, 0, NULL, &out);
        }
        ASSERT_EQ(out.count, 1);
        ASSERT_TRUE(out.items[0].confidence == 0.0f);
        ASSERT_STR_EQ(out.items[0].strategy, "lsp_unresolved");
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_function_type_results_propagate_without_exact_callback_targets) {
    const char *source =
        "package main\n"
        "import tm \"time\"\n"
        "var hooks struct { Make func() *tm.Time }\n"
        "type Decoy struct {}\n"
        "func (d *Decoy) IsZero() bool { return false }\n"
        "type Base struct {}\n"
        "func (b *Base) Make() *Decoy { return nil }\n"
        "type Hooks struct { *Base; Make func() *tm.Time }\n"
        "type Child struct { Make func() *Decoy }\n"
        "type Outer struct { Child }\n"
        "func (o *Outer) Make() *tm.Time { return nil }\n"
        "func Make() {}\n"
        "func inspect(full func() *tm.Time, pair func() (*tm.Time, error),\n"
        "             named func() (a, b *tm.Time), h *Hooks, o *Outer) {\n"
        "    full().IsZero()\n"
        "    a, err := pair()\n"
        "    a.Before(tm.Time{})\n"
        "    first, second := named()\n"
        "    first.IsZero()\n"
        "    second.IsZero()\n"
        "    hooks.Make().IsZero()\n"
        "    h.Make().IsZero()\n"
        "    o.Make().IsZero()\n"
        "    _ = err\n"
        "}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    ASSERT_EQ(r->resolved_calls.count, 13);
    int typed = 0, dynamic = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *call = &r->resolved_calls.items[i];
        if (call->confidence > 0.0f) {
            ASSERT_TRUE(strcmp(call->callee_qn, "time.Time.IsZero") == 0 ||
                        strcmp(call->callee_qn, "time.Time.Before") == 0 ||
                        strstr(call->callee_qn, ".Outer.Make") != NULL);
            typed++;
        } else {
            ASSERT_STR_EQ(call->reason, "lexical_value_not_exact_callable");
            ASSERT_TRUE(strcmp(call->callee_qn, "full") == 0 ||
                        strcmp(call->callee_qn, "pair") == 0 ||
                        strcmp(call->callee_qn, "named") == 0 ||
                        strcmp(call->callee_qn, "hooks.Make") == 0 ||
                        strcmp(call->callee_qn, "h.Make") == 0);
            dynamic++;
        }
    }
    ASSERT_EQ(typed, 8);
    ASSERT_EQ(dynamic, 5);
    int guarded = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (strcmp(r->calls.items[i].callee_name, "hooks.Make") == 0 ||
            strcmp(r->calls.items[i].callee_name, "h.Make") == 0) {
            ASSERT_TRUE(r->calls.items[i].requires_lsp_resolution);
            guarded++;
        }
    }
    ASSERT_EQ(guarded, 2);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_pointer_value_receivers) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Conn struct{}\n\n"
                                  "func (c *Conn) Close() {}\n"
                                  "func (c Conn) Status() string { return \"\" }\n\n"
                                  "func usePointer(c *Conn) {\n\tc.Close()\n\tc.Status()\n}\n\n"
                                  "func useValue(c Conn) {\n\tc.Status()\n\tc.Close()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "usePointer", "Close"), 0);
    ASSERT_GTE(require_resolved(r, "usePointer", "Status"), 0);
    ASSERT_GTE(require_resolved(r, "useValue", "Status"), 0);
    ASSERT_GTE(require_resolved(r, "useValue", "Close"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Diagnostics ───────────────────────────────────────────────── */

TEST(golsp_diagnostics) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "import \"unknownpkg\"\n\n"
                                  "func doStuff() {\n"
                                  "\tunknownpkg.Foo()\n\tx := getUnknown()\n\tx.Bar()\n}\n");
    ASSERT_NOT_NULL(r);
    /* Should have at least one diagnostic (confidence==0, reason non-null) */
    int diag_count = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->confidence == 0 && rc->reason != NULL && strlen(rc->reason) > 0) {
            diag_count++;
            ASSERT_STR_EQ(rc->strategy, "lsp_unresolved");
        }
    }
    ASSERT_GT(diag_count, 0);
    cbm_free_result(r);
    PASS();
}

/* ── Variadic args ─────────────────────────────────────────────── */

TEST(golsp_variadic_args) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Logger struct{}\n\n"
                                  "func (l *Logger) Info(msg string) {}\n\n"
                                  "func logAll(loggers ...*Logger) {\n"
                                  "\tfor _, l := range loggers {\n\t\tl.Info(\"hello\")\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "logAll", "Info");
    ASSERT_GTE(idx, 0);
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence > 0);
    cbm_free_result(r);
    PASS();
}

/* ── Named returns ─────────────────────────────────────────────── */

TEST(golsp_named_returns) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Conn struct{}\n\n"
                                  "func (c *Conn) Close() {}\n\n"
                                  "func open() (conn *Conn, err error) {\n"
                                  "\tconn = &Conn{}\n\tconn.Close()\n\treturn\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "open", "Close");
    ASSERT_GTE(idx, 0);
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence > 0);
    cbm_free_result(r);
    PASS();
}

/* ── Type alias ────────────────────────────────────────────────── */

TEST(golsp_type_alias) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Base struct{}\n\n"
                                  "func (b *Base) DoWork() {}\n\n"
                                  "type Alias = Base\n\n"
                                  "func useAlias(a *Alias) {\n\ta.DoWork()\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = require_resolved(r, "useAlias", "DoWork");
    ASSERT_GTE(idx, 0);
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence > 0);
    cbm_free_result(r);
    PASS();
}

/* An interface parameter stays dynamic even with one matching implementation. */

TEST(golsp_interface_satisfaction) {
    CBMFileResult *r = extract_go(
        "package main\n\n"
        "type DataProcessor interface {\n"
        "\tProcessChunk(data []byte) (int, error)\n"
        "\tFinalize() error\n}\n\n"
        "type MyProcessor struct{}\n\n"
        "func (p *MyProcessor) ProcessChunk(data []byte) (int, error) { return 0, nil }\n"
        "func (p *MyProcessor) Finalize() error { return nil }\n\n"
        "func runProcessor(dp DataProcessor) {\n"
        "\tdp.ProcessChunk([]byte(\"hello\"))\n"
        "\tdp.Finalize()\n}\n"
        "func runConcrete(dp *MyProcessor) { dp.Finalize() }\n");
    ASSERT_NOT_NULL(r);
    int idx = find_resolved(r, "runProcessor", "ProcessChunk");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].strategy, "lsp_interface_dispatch");
    ASSERT_STR_EQ(r->resolved_calls.items[idx].callee_qn, "test.DataProcessor.ProcessChunk");
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence == 0.0f);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].reason, "dynamic_callable_target_unknown");

    int idx2 = find_resolved(r, "runProcessor", "Finalize");
    ASSERT_GTE(idx2, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx2].strategy, "lsp_interface_dispatch");
    ASSERT_STR_EQ(r->resolved_calls.items[idx2].callee_qn, "test.DataProcessor.Finalize");
    ASSERT_TRUE(r->resolved_calls.items[idx2].confidence == 0.0f);
    ASSERT_STR_EQ(r->resolved_calls.items[idx2].reason, "dynamic_callable_target_unknown");
    int concrete = find_resolved(r, "runConcrete", "Finalize");
    ASSERT_GTE(concrete, 0);
    ASSERT_TRUE(r->resolved_calls.items[concrete].confidence > 0.0f);
    ASSERT_STR_EQ(r->resolved_calls.items[concrete].strategy, "lsp_type_dispatch");
    cbm_free_result(r);
    PASS();
}

TEST(golsp_interface_method_never_selects_unrelated_concrete_receiver) {
    const char *source =
        "package main\n"
        "import \"database/sql\"\n"
        "type Pinger interface { Ping() string }\n"
        "type Alias = Pinger\n"
        "type Holder struct { receiver Pinger }\n"
        "func Dynamic(receiver Pinger) { receiver.Ping() }\n"
        "func Aliased(receiver Alias) { receiver.Ping() }\n"
        "func Inline(receiver interface { Ping() string }) { receiver.Ping() }\n"
        "func Field(holder Holder) { holder.receiver.Ping() }\n"
        "func Concrete(db *sql.DB) { db.Ping() }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Pinger", .short_name = "Pinger", .label = "Interface",
         .def_module_qn = "test", .is_interface = true, .method_names_str = "Ping"},
        {.qualified_name = "test.Pinger.Ping", .short_name = "Ping", .label = "Method",
         .def_module_qn = "test", .receiver_type = "test.Pinger", .return_types = "string"},
        {.qualified_name = "test.Alias", .short_name = "Alias", .label = "Type",
         .def_module_qn = "test", .alias_target = "Pinger"},
        {.qualified_name = "test.Holder", .short_name = "Holder", .label = "Struct",
         .def_module_qn = "test", .field_defs = "receiver:Pinger"},
    };
    const char *callers[] = {"Dynamic", "Aliased", "Inline", "Field"};
    const char *targets[] = {
        "test.Pinger.Ping", "test.Pinger.Ping", "interface.Ping", "test.Pinger.Ping"};
    for (int mode = 0; mode < 4; mode++) {
        CBMFileResult *result = extract_go(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = result->resolved_calls;
        if (mode) {
            out = (CBMResolvedCallArray){0};
            if (mode == 1) {
                cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                     defs, 4, NULL, NULL, 0, NULL, &out);
            } else {
                CBMTypeRegistry *registry = cbm_go_build_cross_registry(&arena, defs, 4);
                ASSERT_NOT_NULL(registry);
                if (mode == 2) {
                    cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                        "main.go", registry, NULL, NULL, 0, NULL, &out);
                } else {
                    int count = result->resolved_calls.count;
                    ASSERT_EQ(cbm_go_fast_resolve_qualified_calls(result, registry,
                                                                  NULL, NULL, 0), 0);
                    ASSERT_EQ(result->resolved_calls.count, count);
                    out = result->resolved_calls;
                }
            }
        }
        for (size_t i = 0; i < sizeof(callers) / sizeof(callers[0]); i++) {
            int index = find_resolved_arr(&out, callers[i], ".Ping");
            ASSERT_GTE(index, 0);
            const CBMResolvedCall *row = &out.items[index];
            ASSERT_STR_EQ(row->callee_qn, targets[i]);
            ASSERT_STR_EQ(row->strategy, "lsp_interface_dispatch");
            ASSERT_TRUE(row->confidence == 0.0f);
            ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
            int carriers = 0;
            for (int j = 0; j < result->calls.count; j++) {
                const CBMCall *call = &result->calls.items[j];
                if (call->site_start_byte == row->site_start_byte &&
                    call->site_end_byte == row->site_end_byte) {
                    ASSERT_TRUE(call->requires_lsp_resolution);
                    ASSERT_NULL(cbm_pipeline_find_lsp_resolution(&out, call, false));
                    carriers++;
                }
            }
            ASSERT_EQ(carriers, 1);
            ASSERT_EQ(find_resolved_arr_confident(&out, callers[i], ".Ping"), -1);
        }
        int concrete = find_resolved_arr_confident(&out, "Concrete", "database/sql.DB.Ping");
        ASSERT_GTE(concrete, 0);
        ASSERT_STR_EQ(out.items[concrete].strategy, "lsp_type_dispatch");
        cbm_arena_destroy(&arena);
        cbm_free_result(result);
    }
    PASS();
}

TEST(golsp_fast_then_full_crossfile_interfaces_keep_dynamic_sites) {
    static const char source[] =
        "package main\n"
        "func Dynamic(receiver Pinger) { receiver.Ping() }\n"
        "func Aliased(receiver Alias) { receiver.Ping() }\n"
        "func Concrete(receiver *ConcretePinger) { receiver.Ping() }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Pinger", .short_name = "Pinger", .label = "Interface",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .is_interface = true,
         .method_names_str = "Ping"},
        {.qualified_name = "test.Pinger.Ping", .short_name = "Ping", .label = "Method",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .receiver_type = "test.Pinger"},
        {.qualified_name = "test.Alias", .short_name = "Alias", .label = "Type",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .alias_target = "Pinger"},
        {.qualified_name = "test.ConcretePinger", .short_name = "ConcretePinger",
         .label = "Struct", .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.ConcretePinger.Ping", .short_name = "Ping", .label = "Method",
         .def_module_qn = "test", .lang = CBM_LANG_GO,
         .receiver_type = "test.ConcretePinger"},
    };
    CBMFileResult *result = extract_go(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    int unresolved = find_resolved(result, "Dynamic", "test.Pinger.Ping");
    ASSERT_GTE(unresolved, 0);
    ASSERT_STR_EQ(result->resolved_calls.items[unresolved].strategy, "lsp_unresolved");
    ASSERT_STR_EQ(result->resolved_calls.items[unresolved].reason, "method_not_found");
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *registry = cbm_go_build_cross_registry(&arena, defs, 5);
    ASSERT_NOT_NULL(registry);
    ASSERT_EQ(cbm_go_fast_resolve_qualified_calls(result, registry, NULL, NULL, 0), 0);
    ASSERT_EQ(find_resolved_arr_confident(&result->resolved_calls, "Dynamic", ".Ping"), -1);
    ASSERT_EQ(find_resolved_arr_confident(&result->resolved_calls, "Aliased", ".Ping"), -1);
    ASSERT_GTE(find_resolved_arr_confident(&result->resolved_calls, "Concrete",
                                          "test.ConcretePinger.Ping"), 0);

    CBMResolvedCallArray out = {0};
    cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test", "main.go",
                                       registry, NULL, NULL, 0, NULL, &out);
    for (int i = 0; i < out.count; i++)
        cbm_resolvedcall_push(&result->resolved_calls, &result->arena, out.items[i]);
    const char *callers[] = {"Dynamic", "Aliased"};
    for (size_t i = 0; i < sizeof(callers) / sizeof(callers[0]); i++) {
        int index = find_resolved_arr(&out, callers[i], "test.Pinger.Ping");
        ASSERT_GTE(index, 0);
        const CBMResolvedCall *row = &out.items[index];
        ASSERT_STR_EQ(row->strategy, "lsp_interface_dispatch");
        ASSERT_TRUE(row->confidence == 0.0f);
        ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
        ASSERT_EQ(find_resolved_arr_confident(&result->resolved_calls, callers[i], ".Ping"), -1);
        int carriers = 0;
        for (int j = 0; j < result->calls.count; j++) {
            const CBMCall *call = &result->calls.items[j];
            if (call->site_start_byte != row->site_start_byte ||
                call->site_end_byte != row->site_end_byte)
                continue;
            /* This raw row retains the per-file method_not_found guard; the
             * cross-file rows above were appended without re-marking it. */
            ASSERT_TRUE(call->suppress_name_fallback);
            ASSERT_FALSE(call->requires_lsp_resolution);
            ASSERT_NULL(cbm_pipeline_find_lsp_resolution(&result->resolved_calls, call, false));
            carriers++;
        }
        ASSERT_EQ(carriers, 1);
    }
    cbm_arena_destroy(&arena);
    cbm_free_result(result);
    PASS();
}

/* ── Package-level var/const ───────────────────────────────────── */

TEST(golsp_package_level_var) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Database struct{}\n\n"
                                  "func (d *Database) Query(sql string) string { return \"\" }\n\n"
                                  "func NewDatabase() *Database { return &Database{} }\n\n"
                                  "var db = NewDatabase()\n\n"
                                  "func handler() {\n\tdb.Query(\"SELECT 1\")\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "handler", "Query"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_package_level_const) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Logger struct{}\n\n"
                                  "func (l *Logger) Info(msg string) {}\n\n"
                                  "func NewLogger() *Logger { return &Logger{} }\n\n"
                                  "var logger = NewLogger()\n\n"
                                  "func doWork() {\n\tlogger.Info(\"starting\")\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doWork", "Info"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_mutable_package_callables_block_unrelated_methods_in_var_groups) {
    const char *declarations[] = {
        "var now = time.Now\nvar alias = actual\n",
        "var (\n  now = time.Now\n  alias = actual\n)\n",
    };
    for (size_t form = 0; form < sizeof(declarations) / sizeof(declarations[0]); form++) {
        char source[1024];
        snprintf(source, sizeof(source),
                 "package main\nimport \"time\"\n"
                 "type unrelated struct{}\n"
                 "func (unrelated) now() time.Time { return time.Time{} }\n"
                 "func actual() time.Time { return time.Time{} }\n"
                 "%s"
                 "func replace() { now = actual; alias = time.Now }\n"
                 "func observe() { now(); alias() }\n", declarations[form]);
        CBMFileResult *result = extract_go(source);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMTypeRegistry registry;
        cbm_registry_init(&registry, &arena);
        const CBMType *signature = cbm_type_func(&arena, NULL, NULL, NULL);
        cbm_registry_add_func(&registry, (CBMRegisteredFunc){
            .qualified_name = "test.other.unrelated.now", .short_name = "now",
            .receiver_type = "test.other.unrelated", .signature = signature});
        cbm_registry_add_func(&registry, (CBMRegisteredFunc){
            .qualified_name = "test.actual", .short_name = "actual", .signature = signature});
        cbm_registry_finalize(&registry);
        ASSERT_EQ(cbm_go_fast_resolve_qualified_calls(result, &registry, NULL, NULL, 0), 0);
        CBMResolvedCallArray cross = {0};
        const char *imports[] = {"time"}, *packages[] = {"time"};
        cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                           "main.go", &registry, imports, packages, 1, NULL, &cross);
        const char *sites[] = {"now();", "alias() }"};
        const char *names[] = {"now", "alias"};
        const CBMResolvedCallArray *outputs[] = {&result->resolved_calls, &cross};
        for (size_t site = 0; site < sizeof(sites) / sizeof(sites[0]); site++) {
            const char *position = strstr(source, sites[site]);
            ASSERT_NOT_NULL(position);
            uint32_t start = (uint32_t)(position - source);
            uint32_t end = start + (uint32_t)strlen(names[site]) + 2;
            for (size_t pass = 0; pass < sizeof(outputs) / sizeof(outputs[0]); pass++) {
                int matches = 0;
                for (int i = 0; i < outputs[pass]->count; i++) {
                    const CBMResolvedCall *row = &outputs[pass]->items[i];
                    if (row->kind != CBM_RESOLVED_INVOCATION ||
                        row->site_start_byte != start || row->site_end_byte != end)
                        continue;
                    ASSERT_STR_EQ(row->caller_qn, "test.observe");
                    ASSERT_STR_EQ(row->callee_qn, names[site]);
                    ASSERT_STR_EQ(row->strategy, "lsp_unresolved");
                    ASSERT_STR_EQ(row->reason, "lexical_value_not_exact_callable");
                    ASSERT_TRUE(row->confidence == 0.0f);
                    matches++;
                }
                ASSERT_EQ(matches, 1);
            }
            int carriers = 0;
            for (int i = 0; i < result->calls.count; i++) {
                const CBMCall *call = &result->calls.items[i];
                if (call->site_start_byte != start || call->site_end_byte != end)
                    continue;
                ASSERT_TRUE(call->requires_lsp_resolution);
                ASSERT_NULL(cbm_pipeline_find_lsp_resolution(&result->resolved_calls, call, false));
                carriers++;
            }
            ASSERT_EQ(carriers, 1);
        }
        cbm_arena_destroy(&arena);
        cbm_free_result(result);
    }
    PASS();
}

/* ── If-init ───────────────────────────────────────────────────── */

TEST(golsp_if_init) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type MyError struct{}\n\n"
                                  "func (e *MyError) Error() string { return \"\" }\n"
                                  "func (e *MyError) Code() int { return 0 }\n\n"
                                  "func getError() *MyError { return nil }\n\n"
                                  "func handle() {\n"
                                  "\tif err := getError(); err != nil {\n\t\terr.Code()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "handle", "Code"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Embedded field promotion ──────────────────────────────────── */

TEST(golsp_embedded_field_promotion) {
    CBMFileResult *r = extract_go(
        "package main\n\n"
        "type Inner struct {\n\tName string\n}\n\n"
        "type Outer struct {\n\tInner\n}\n\n"
        "type Processor struct{}\n\n"
        "func (p *Processor) Process(name string) {}\n\n"
        "func doWork() {\n\to := &Outer{}\n\tp := &Processor{}\n\tp.Process(o.Name)\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "doWork", "Process"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── For-init ──────────────────────────────────────────────────── */

TEST(golsp_for_init) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Counter struct{}\n\n"
                   "func (c *Counter) Value() int { return 0 }\n\n"
                   "func NewCounter() *Counter { return &Counter{} }\n\n"
                   "func loop() {\n"
                   "\tfor c := NewCounter(); c.Value() < 10; {\n\t\tc.Value()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "loop", "Value"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Type conversion ───────────────────────────────────────────── */

TEST(golsp_type_conversion) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type MyString string\n\n"
                                  "func (s MyString) Upper() string { return \"\" }\n\n"
                                  "func convert() {\n\ts := MyString(\"hello\")\n\ts.Upper()\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "convert", "Upper"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_named_function_conversions_keep_identity_and_value_results) {
    const char *source =
        "package main\n"
        "type R struct{}\n"
        "func (R) Ping() {}\n"
        "type F func() R\n"
        "func (F) Ping() {}\n"
        "type Void func()\n"
        "func (Void) Ping() {}\n"
        "func inspect(fn F, base func() R, noop func()) {\n"
        "  converted := F(base)\n"
        "  converted.Ping()\n"
        "  wrapped := (F)(base)\n"
        "  wrapped.Ping()\n"
        "  result := fn()\n"
        "  result.Ping()\n"
        "  fn().Ping()\n"
        "  noReturn := Void(noop)\n"
        "  noReturn.Ping()\n"
        "  wrappedVoid := (Void)(noop)\n"
        "  wrappedVoid.Ping()\n"
        "}\n";
    const char *no_params[] = {NULL};
    CBMLSPDef defs[] = {
        {.qualified_name = "test.R", .short_name = "R", .label = "Struct",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.R.Ping", .short_name = "Ping", .label = "Method",
         .def_module_qn = "test", .receiver_type = "test.R",
         .signature_param_types = no_params, .lang = CBM_LANG_GO},
        {.qualified_name = "test.F", .short_name = "F", .label = "Type",
         .def_module_qn = "test", .go_underlying_type = "func() R", .lang = CBM_LANG_GO},
        {.qualified_name = "test.F.Ping", .short_name = "Ping", .label = "Method",
         .def_module_qn = "test", .receiver_type = "test.F",
         .signature_param_types = no_params, .lang = CBM_LANG_GO},
        {.qualified_name = "test.Void", .short_name = "Void", .label = "Type",
         .def_module_qn = "test", .go_underlying_type = "func()", .lang = CBM_LANG_GO},
        {.qualified_name = "test.Void.Ping", .short_name = "Ping", .label = "Method",
         .def_module_qn = "test", .receiver_type = "test.Void",
         .signature_param_types = no_params, .lang = CBM_LANG_GO},
    };
    const char *sites[] = {"converted.Ping()", "wrapped.Ping()", "result.Ping()", "fn().Ping()",
                            "noReturn.Ping()", "wrappedVoid.Ping()"};
    const char *targets[] = {"test.F.Ping", "test.F.Ping", "test.R.Ping", "test.R.Ping",
                              "test.Void.Ping", "test.Void.Ping"};
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    for (int mode = 0; mode < 4; mode++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = r->resolved_calls;
        if (mode) {
            out = (CBMResolvedCallArray){0};
            int def_count = (int)(sizeof(defs) / sizeof(defs[0]));
            if (mode == 1) {
                cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                     defs, def_count, NULL, NULL, 0, NULL, &out);
            } else {
                if (mode == 3)
                    defs[2].go_underlying_type = NULL;
                CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, def_count);
                ASSERT_NOT_NULL(reg);
                cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                                   "main.go", reg, NULL, NULL, 0, NULL, &out);
            }
        }
        for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
            const char *site = strstr(source, sites[i]);
            ASSERT_NOT_NULL(site);
            uint32_t start = (uint32_t)(site - source);
            uint32_t end = start + (uint32_t)strlen(sites[i]);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != start || call->site_end_byte != end)
                    continue;
                ASSERT_EQ(call->kind, CBM_RESOLVED_INVOCATION);
                ASSERT_STR_EQ(call->caller_qn, "test.inspect");
                if (mode == 3 && (i == 2 || i == 3)) {
                    ASSERT_TRUE(call->confidence == 0.0f);
                    ASSERT_STR_EQ(call->reason, "unknown_receiver_type");
                } else {
                    ASSERT_STR_EQ(call->callee_qn, targets[i]);
                    ASSERT_TRUE(call->confidence > 0.0f);
                    ASSERT_NULL(call->reason);
                }
                matches++;
            }
            ASSERT_EQ(matches, 1);
        }
        const char *call_site = source;
        int dynamic_sites = 0;
        while ((call_site = strstr(call_site, "fn()")) != NULL) {
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != (uint32_t)(call_site - source) ||
                    call->site_end_byte != (uint32_t)(call_site - source + strlen("fn()")))
                    continue;
                ASSERT_EQ(call->kind, CBM_RESOLVED_INVOCATION);
                ASSERT_STR_EQ(call->caller_qn, "test.inspect");
                ASSERT_TRUE(call->confidence == 0.0f);
                ASSERT_STR_EQ(call->reason, "lexical_value_not_exact_callable");
                matches++;
            }
            ASSERT_EQ(matches, 1);
            dynamic_sites++;
            call_site += strlen("fn()");
        }
        ASSERT_EQ(dynamic_sites, 2);
        cbm_arena_destroy(&arena);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_imported_function_conversions_preserve_identity_and_shadowing) {
    const char *source =
        "package usage\n"
        "import lib \"example/model\"\n"
        "func inspect(base func() lib.R, fn lib.F, noop func()) {\n"
        "  converted := lib.F(base)\n"
        "  converted.Ping()\n"
        "  wrapped := (lib.F)(base)\n"
        "  wrapped.Ping()\n"
        "  fn().Ping()\n"
        "  void := lib.Void(noop)\n"
        "  void.Ping()\n"
        "}\n"
        "func shadow(base func() lib.R, replacement struct { F func(func() lib.R) lib.R }) {\n"
        "  lib := replacement\n"
        "  value := lib.F(base)\n"
        "  value.Ping()\n"
        "}\n";
    const char *no_params[] = {NULL};
    CBMLSPDef defs[] = {
        {.qualified_name = "test.model.R", .short_name = "R", .label = "Struct",
         .def_module_qn = "test.model", .lang = CBM_LANG_GO},
        {.qualified_name = "test.model.R.Ping", .short_name = "Ping", .label = "Method",
         .def_module_qn = "test.model", .receiver_type = "test.model.R",
         .signature_param_types = no_params, .lang = CBM_LANG_GO},
        {.qualified_name = "test.model.F", .short_name = "F", .label = "Type",
         .def_module_qn = "test.model", .go_underlying_type = "func() R", .lang = CBM_LANG_GO},
        {.qualified_name = "test.model.F.Ping", .short_name = "Ping", .label = "Method",
         .def_module_qn = "test.model", .receiver_type = "test.model.F",
         .signature_param_types = no_params, .lang = CBM_LANG_GO},
        {.qualified_name = "test.model.Void", .short_name = "Void", .label = "Type",
         .def_module_qn = "test.model", .go_underlying_type = "func()", .lang = CBM_LANG_GO},
        {.qualified_name = "test.model.Void.Ping", .short_name = "Ping", .label = "Method",
         .def_module_qn = "test.model", .receiver_type = "test.model.Void",
         .signature_param_types = no_params, .lang = CBM_LANG_GO},
    };
    const char *imports[] = {"lib"}, *packages[] = {"test.model"};
    const char *sites[] = {"converted.Ping()", "wrapped.Ping()", "fn().Ping()", "void.Ping()",
                            "value.Ping()"};
    const char *targets[] = {"test.model.F.Ping", "test.model.F.Ping", "test.model.R.Ping",
                              "test.model.Void.Ping", "test.model.R.Ping"};
    for (int prebuilt = 0; prebuilt < 2; prebuilt++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (prebuilt) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(
                &arena, defs, (int)(sizeof(defs) / sizeof(*defs)));
            ASSERT_NOT_NULL(reg);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.usage",
                                               "usage.go", reg, imports, packages, 1, NULL, &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.usage", "usage.go",
                                 defs, (int)(sizeof(defs) / sizeof(*defs)), imports, packages, 1,
                                 NULL, &out);
        }
        for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); i++) {
            const char *position = strstr(source, sites[i]);
            ASSERT_NOT_NULL(position);
            uint32_t start = (uint32_t)(position - source);
            uint32_t end = start + (uint32_t)strlen(sites[i]);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != start || call->site_end_byte != end)
                    continue;
                ASSERT_EQ(call->kind, CBM_RESOLVED_INVOCATION);
                ASSERT_STR_EQ(call->caller_qn, i == 4 ? "test.usage.shadow" : "test.usage.inspect");
                ASSERT_TRUE(call->confidence > 0.0f);
                ASSERT_STR_EQ(call->callee_qn, targets[i]);
                matches++;
            }
            ASSERT_EQ(matches, 1);
        }
        const char *conversions[] = {"lib.F(base)", "(lib.F)(base)", "lib.Void(noop)"};
        for (size_t i = 0; i < sizeof(conversions) / sizeof(*conversions); i++) {
            const char *position = strstr(source, conversions[i]);
            ASSERT_NOT_NULL(position);
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte == (uint32_t)(position - source) &&
                    call->site_end_byte ==
                        (uint32_t)(position - source + strlen(conversions[i])))
                    ASSERT_FALSE(call->kind == CBM_RESOLVED_INVOCATION &&
                                 call->confidence > 0.0f);
            }
        }
        const char *values[] = {"fn()", "lib.F(base)"};
        for (size_t i = 0; i < sizeof(values) / sizeof(*values); i++) {
            const char *scope = strstr(source, i ? "func shadow" : "func inspect");
            const char *position = strstr(scope, values[i]);
            ASSERT_NOT_NULL(position);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->site_start_byte != (uint32_t)(position - source) ||
                    call->site_end_byte != (uint32_t)(position - source + strlen(values[i])))
                    continue;
                ASSERT_TRUE(call->confidence == 0.0f);
                ASSERT_STR_EQ(call->reason, "lexical_value_not_exact_callable");
                matches++;
            }
            ASSERT_EQ(matches, 1);
        }
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_conversion_shaped_generic_calls_keep_exact_invocations) {
    const char *source =
        "package main\n"
        "type Worker struct{}\n"
        "type Slice[T any] []T\n"
        "func Build[T any](value T) T { return value }\n"
        "func inspect() {\n"
        "  _ = Build[Worker](Worker{})\n"
        "  _ = []Worker([]Worker{})\n"
        "  _ = Slice[Worker]([]Worker{})\n"
        "  type Build[T any] []T\n"
        "  _ = Build[Worker]([]Worker{})\n"
        "}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const char *sites[] = {"Build[Worker](Worker{})", "[]Worker([]Worker{})",
                          "Slice[Worker]([]Worker{})", "Build[Worker]([]Worker{})"};
    ASSERT_EQ(r->calls.count, sizeof(sites) / sizeof(*sites));
    for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); i++) {
        const char *position = strstr(source, sites[i]);
        ASSERT_NOT_NULL(position);
        uint32_t start = (uint32_t)(position - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        int matches = 0;
        for (int j = 0; j < r->calls.count; j++) {
            const CBMCall *call = &r->calls.items[j];
            if (call->site_start_byte != start || call->site_end_byte != end)
                continue;
            ASSERT_STR_EQ(call->enclosing_func_qn, "test.inspect");
            ASSERT_EQ(call->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_TRUE(call->requires_lsp_resolution);
            matches++;
        }
        ASSERT_EQ(matches, 1);
    }
    /* Only semantic function evidence turns an ambiguous generic carrier
     * into a resolved invocation. */
    ASSERT_EQ(r->resolved_calls.count, 1);
    const CBMResolvedCall *row = &r->resolved_calls.items[0];
    const char *position = strstr(source, "Build[Worker](Worker{})");
    ASSERT_NOT_NULL(position);
    ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
    ASSERT_STR_EQ(row->caller_qn, "test.inspect");
    ASSERT_STR_EQ(row->callee_qn, "test.Build");
    ASSERT_STR_EQ(row->strategy, "lsp_direct");
    ASSERT_TRUE(row->confidence > 0.0f);
    ASSERT_EQ(row->site_start_byte, (uint32_t)(position - source));
    ASSERT_EQ(row->site_end_byte, row->site_start_byte + strlen("Build[Worker](Worker{})"));
    cbm_free_result(r);
    PASS();
}

TEST(golsp_conversion_shaped_function_tables_keep_exact_invocations) {
    const char *source =
        "package main\n"
        "type Item struct{}\n"
        "var codexMarks = []func(*Item){func(it *Item) {}}\n"
        "func inspect(m int, it *Item) {\n"
        "  _ = func() {\n"
        "    codexMarks[m](it)\n"
        "    slice := []func(*Item){func(it *Item) {}}\n"
        "    slice[m](it)\n"
        "    mapped := map[int]func(*Item){m: func(it *Item) {}}\n"
        "    mapped[m](it)\n"
        "    array := [1]func(*Item){func(it *Item) {}}\n"
        "    array[m](it)\n"
        "    (codexMarks[m])(it)\n"
        "  }\n"
        "}\n";
    const char *sites[] = {"codexMarks[m](it)", "slice[m](it)", "mapped[m](it)",
                            "array[m](it)", "(codexMarks[m])(it)"};
    const char *callees[] = {"codexMarks[m]", "slice[m]", "mapped[m]",
                              "array[m]", "(codexMarks[m])"};
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    ASSERT_EQ(r->calls.count, 5);
    ASSERT_EQ(r->resolved_calls.count, 5);
    for (int i = 0; i < 5; i++) {
        const char *position = strstr(source, sites[i]);
        ASSERT_NOT_NULL(position);
        uint32_t start = (uint32_t)(position - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        int matches = 0, raw_matches = 0;
        for (int j = 0; j < r->calls.count; j++) {
            const CBMCall *call = &r->calls.items[j];
            if (call->site_start_byte != start || call->site_end_byte != end)
                continue;
            ASSERT_STR_EQ(call->enclosing_func_qn, "test.inspect");
            ASSERT_EQ(call->source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_TRUE(call->requires_lsp_resolution);
            raw_matches++;
        }
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &r->resolved_calls.items[j];
            if (row->site_start_byte != start || row->site_end_byte != end)
                continue;
            ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
            ASSERT_STR_EQ(row->caller_qn, "test.inspect");
            ASSERT_STR_EQ(row->callee_qn, callees[i]);
            ASSERT_STR_EQ(row->strategy, "lsp_unresolved");
            ASSERT_STR_EQ(row->reason, "lexical_value_not_exact_callable");
            ASSERT_TRUE(row->confidence == 0.0f);
            matches++;
        }
        ASSERT_EQ(raw_matches, 1);
        ASSERT_EQ(matches, 1);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_conversion_shaped_function_tables_require_type_evidence) {
    const char *source =
        "package main\n"
        "type Slice[T any] []T\n"
        "type Box[T any] func(T)\n"
        "type Pair[A, B any] []func(A, B)\n"
        "type Mark = func(int)\n"
        "var codexMarks = []func(int){func(it int) {}}\n"
        "func Build[T any](value T) T { return value }\n"
        "func inspect(it int, fn func(int), values []int) {\n"
        "  _ = Build[int](it)\n"
        "  _ = Slice[int](values)\n"
        "  _ = Box[int](fn)\n"
        "  _ = Pair[int, string](nil)\n"
        "  _ = int(it)\n"
        "  _ = []int(values)\n"
        "  aliased := []Mark{fn}\n"
        "  aliased[it](it)\n"
        "  type Build[T any] []T\n"
        "  _ = Build[int](values)\n"
        "  type codexMarks[T any] []func(T)\n"
        "  _ = codexMarks[int](nil)\n"
        "}\n";
    const char *conversions[] = {"Slice[int](values)", "Box[int](fn)",
                                  "Pair[int, string](nil)", "int(it)", "[]int(values)",
                                  "Build[int](values)",
                                  "codexMarks[int](nil)"};
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const char *position = strstr(source, "Build[int](it)");
    ASSERT_NOT_NULL(position);
    uint32_t start = (uint32_t)(position - source);
    uint32_t end = start + (uint32_t)strlen("Build[int](it)");
    const char *dynamic = strstr(source, "aliased[it](it)");
    ASSERT_NOT_NULL(dynamic);
    int functions = 0, dynamic_calls = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *row = &r->resolved_calls.items[i];
        if (row->reason && strcmp(row->reason, "lexical_value_not_exact_callable") == 0) {
            ASSERT_EQ(row->site_start_byte, (uint32_t)(dynamic - source));
            ASSERT_EQ(row->site_end_byte,
                      (uint32_t)(dynamic - source + strlen("aliased[it](it)")));
            ASSERT_TRUE(row->confidence == 0.0f);
            dynamic_calls++;
        }
        if (row->confidence <= 0.0f)
            continue;
        ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
        ASSERT_STR_EQ(row->caller_qn, "test.inspect");
        ASSERT_STR_EQ(row->callee_qn, "test.Build");
        ASSERT_STR_EQ(row->strategy, "lsp_direct");
        ASSERT_EQ(row->site_start_byte, start);
        ASSERT_EQ(row->site_end_byte, end);
        functions++;
    }
    ASSERT_EQ(functions, 1);
    ASSERT_EQ(dynamic_calls, 1);
    for (size_t i = 0; i < sizeof(conversions) / sizeof(conversions[0]); i++) {
        position = strstr(source, conversions[i]);
        ASSERT_NOT_NULL(position);
        start = (uint32_t)(position - source);
        end = start + (uint32_t)strlen(conversions[i]);
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &r->resolved_calls.items[j];
            if (row->site_start_byte == start && row->site_end_byte == end)
                ASSERT_TRUE(row->confidence == 0.0f);
        }
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_named_function_tables_respect_type_shadows) {
    const char *source =
        "package main\n"
        "type Mark func(int)\n"
        "type Alias = Mark\n"
        "type Table []Alias\n"
        "type Array [2]Alias\n"
        "type Dict map[int]Alias\n"
        "type T func(int)\n"
        "type Generic[T any] []T\n"
        "func inspect(xs Table, a Array, m Dict, i int) {\n"
        "  xs[i](i)\n"
        "  a[i](i)\n"
        "  m[i](i)\n"
        "}\n"
        "func shadow(i int) {\n"
        "  type Table []int\n"
        "  var xs Table\n"
        "  _ = xs[i](i)\n"
        "}\n"
        "func generic(xs Generic[int], i int) { _ = xs[i](i) }\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const char *expected[] = {"xs[i](i)", "a[i](i)", "m[i](i)"};
    int matches[3] = {0};
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *row = &r->resolved_calls.items[i];
        if (!row->reason || strcmp(row->reason, "lexical_value_not_exact_callable") != 0)
            continue;
        ASSERT_STR_EQ(row->caller_qn, "test.inspect");
        ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
        ASSERT_TRUE(row->confidence == 0.0f);
        for (int j = 0; j < 3; j++) {
            const char *site = strstr(source, expected[j]);
            if (row->site_start_byte == (uint32_t)(site - source) &&
                row->site_end_byte == (uint32_t)(site - source + strlen(expected[j])))
                matches[j]++;
        }
    }
    for (int i = 0; i < 3; i++)
        ASSERT_EQ(matches[i], 1);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_crossfile_underlying_types_reject_missing_and_malformed_evidence) {
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.Mark", .short_name = "Mark", .label = "Type",
         .def_module_qn = "test.main", .go_underlying_type = "func(int)", .lang = CBM_LANG_GO},
        {.qualified_name = "test.main.Table", .short_name = "Table", .label = "Type",
         .def_module_qn = "test.main", .go_underlying_type = "[]Mark", .lang = CBM_LANG_GO},
        {.qualified_name = "test.main.Broken", .short_name = "Broken", .label = "Type",
         .def_module_qn = "test.main", .go_underlying_type = "[]Mark\nfunc Injected() {}",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.main.LoopA", .short_name = "LoopA", .label = "Type",
         .def_module_qn = "test.main", .go_underlying_type = "LoopB", .lang = CBM_LANG_GO},
        {.qualified_name = "test.main.LoopB", .short_name = "LoopB", .label = "Type",
         .def_module_qn = "test.main", .go_underlying_type = "LoopA", .lang = CBM_LANG_GO},
        {.qualified_name = "test.main.Missing", .short_name = "Missing", .label = "Type",
         .def_module_qn = "test.main", .go_underlying_type = "foreign.Mark", .lang = CBM_LANG_GO},
    };
    const char *source =
        "package main\n"
        "func Inspect(xs Table, bad Broken, loop []LoopA, absent []Missing, i int) {\n"
        "  xs[i](i)\n"
        "  bad[i](i)\n"
        "  loop[i](i)\n"
        "  absent[i](i)\n"
        "}\n";
    const char *import_names[] = {"foreign"};
    const char *import_qns[] = {"test.main"};
    for (int prebuilt = 0; prebuilt < 2; prebuilt++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (prebuilt) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 6);
            ASSERT_NOT_NULL(reg);
            ASSERT_TRUE(reg->read_only);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main",
                                               "main.go", reg, import_names, import_qns, 1,
                                               NULL, &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", "main.go",
                                  defs, 6, import_names, import_qns, 1, NULL, &out);
        }
        int matches = 0;
        for (int i = 0; i < out.count; i++) {
            const CBMResolvedCall *row = &out.items[i];
            ASSERT_TRUE(row->confidence == 0.0f);
            if (row->reason && strcmp(row->reason, "lexical_value_not_exact_callable") == 0) {
                const char *site = strstr(source, "xs[i](i)");
                ASSERT_EQ(row->site_start_byte, (uint32_t)(site - source));
                ASSERT_EQ(row->site_end_byte, (uint32_t)(site - source + strlen("xs[i](i)")));
                matches++;
            }
        }
        ASSERT_EQ(matches, 1);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_underlying_type_parsing_is_depth_bounded) {
    char text[CBM_LSP_MAX_WALK_DEPTH * 4 + 4];
    for (int i = 0; i < CBM_LSP_MAX_WALK_DEPTH * 2; i++) {
        text[i * 2] = '[';
        text[i * 2 + 1] = ']';
    }
    memcpy(text + CBM_LSP_MAX_WALK_DEPTH * 4, "int", 4);
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Deep", .short_name = "Deep", .label = "Type",
         .def_module_qn = "test", .go_underlying_type = text, .lang = CBM_LANG_GO},
        {.qualified_name = "test.Mark", .short_name = "Mark", .label = "Type",
         .def_module_qn = "test", .go_underlying_type = "func(int)", .lang = CBM_LANG_GO},
    };
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 2);
    ASSERT_NOT_NULL(reg);
    const CBMRegisteredType *deep = cbm_registry_lookup_type(reg, "test.Deep");
    const CBMRegisteredType *mark = cbm_registry_lookup_type(reg, "test.Mark");
    ASSERT_NOT_NULL(deep);
    ASSERT_NOT_NULL(mark);
    const CBMType *type = deep->underlying_type;
    int depth = 0;
    while (type && type->kind == CBM_TYPE_SLICE && depth <= CBM_LSP_MAX_WALK_DEPTH) {
        depth++;
        type = type->data.slice.elem;
    }
    ASSERT_EQ(depth, CBM_LSP_MAX_WALK_DEPTH);
    ASSERT_TRUE(cbm_type_is_unknown(type));
    ASSERT_NOT_NULL(mark->underlying_type);
    ASSERT_EQ(mark->underlying_type->kind, CBM_TYPE_FUNC);
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_value_callees_keep_whole_invocations_without_conversion_targets) {
    const char *source =
        "package main\n"
        "import \"sync/atomic\"\n"
        "type Number int\n"
        "type Callback[T any] func(T)\n"
        "type Box[A, B any] struct{}\n"
        "func Target() {}\n"
        "func Factory() func() { return Target }\n"
        "func Build[T any](value T) func() { return Target }\n"
        "func inspect(fn func(int), pointer *func(int), queue chan func(), value any) {\n"
        "  func() {}()\n"
        "  go func() { (Target)() }()\n"
        "  Factory()()\n"
        "  Build[int](1)()\n"
        "  Callback[int](fn)(1)\n"
        "  (fn)(1)\n"
        "  (*pointer)(1)\n"
        "  var storage atomic.Pointer[func(int)]\n"
        "  unknown := storage.Load()\n"
        "  (*unknown)(2)\n"
        "  (<-queue)()\n"
        "  value.(func())()\n"
        "  (value.(func(int)))(1)\n"
        "  _ = (*Number)(nil)\n"
        "  _ = (Number)(1)\n"
        "  _ = Callback[int](fn)\n"
        "  {\n"
        "    type unknown int\n"
        "    _ = (*unknown)(nil)\n"
        "    type Target int\n"
        "    _ = (Target)(1)\n"
        "    _ = Target(1)\n"
        "  }\n"
        "  (*unknown)(3)\n"
        "}\n"
        "func generic[Target, Factory any](one Target, two Factory) {\n"
        "  _ = (Target)(one)\n"
        "  _ = (Factory)(two)\n"
        "  _ = Target(one)\n"
        "}\n"
        "func (box *Box[Target, Factory]) method(methodOne Target, methodTwo Factory) {\n"
        "  _ = (Target)(methodOne)\n"
        "  _ = (Factory)(methodTwo)\n"
        "}\n"
        "func (box Box[Target, Factory]) valueMethod(valueOne Target, valueTwo Factory) {\n"
        "  _ = (Target)(valueOne)\n"
        "  _ = (Factory)(valueTwo)\n"
        "}\n";
    const char *dynamic[] = {"func() {}()",      "func() { (Target)() }()", "Factory()()",
                             "Build[int](1)()",  "Callback[int](fn)(1)",    "(fn)(1)",
                             "(*pointer)(1)",    "(*unknown)(2)",           "(<-queue)()",
                             "value.(func())()", "(value.(func(int)))(1)",  "(*unknown)(3)"};
    const char *conversions[] = {
        "(*Number)(nil)",     "(Number)(1)",         "Callback[int](fn)",    "(*unknown)(nil)",
        "(Target)(1)",        "Target(1)",           "(Target)(one)",        "(Factory)(two)",
        "Target(one)",        "(Target)(methodOne)", "(Factory)(methodTwo)", "(Target)(valueOne)",
        "(Factory)(valueTwo)"};
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const char *next_dynamic = source;
    for (size_t i = 0; i < sizeof(dynamic) / sizeof(*dynamic); i++) {
        const char *position = strstr(next_dynamic, dynamic[i]);
        ASSERT_NOT_NULL(position);
        uint32_t start = (uint32_t)(position - source);
        uint32_t end = start + (uint32_t)strlen(dynamic[i]);
        int matches = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &r->resolved_calls.items[j];
            if (row->site_start_byte != start || row->site_end_byte != end)
                continue;
            ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
            ASSERT_STR_EQ(row->caller_qn, "test.inspect");
            ASSERT_STR_EQ(row->strategy, "lsp_unresolved");
            ASSERT_STR_EQ(row->reason, "lexical_value_not_exact_callable");
            ASSERT_TRUE(row->confidence == 0.0f);
            matches++;
        }
        ASSERT_EQ(matches, 1);
        next_dynamic = position + strlen(dynamic[i]);
    }
    const char *direct = strstr(source, "(Target)()");
    ASSERT_NOT_NULL(direct);
    int direct_matches = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *row = &r->resolved_calls.items[i];
        if (row->site_start_byte == (uint32_t)(direct - source) &&
            row->site_end_byte == (uint32_t)(direct - source + strlen("(Target)()"))) {
            ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
            ASSERT_STR_EQ(row->caller_qn, "test.inspect");
            ASSERT_STR_EQ(row->callee_qn, "test.Target");
            ASSERT_STR_EQ(row->reason, "(Target)");
            ASSERT_TRUE(row->confidence > 0.0f);
            direct_matches++;
        }
    }
    ASSERT_EQ(direct_matches, 1);
    for (size_t i = 0; i < sizeof(conversions) / sizeof(*conversions); i++) {
        const char *position = strstr(strstr(source, "  _ = (*Number)"), conversions[i]);
        ASSERT_NOT_NULL(position);
        uint32_t start = (uint32_t)(position - source);
        uint32_t end = start + (uint32_t)strlen(conversions[i]);
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &r->resolved_calls.items[j];
            if (row->site_start_byte == start && row->site_end_byte == end) {
                ASSERT_TRUE(row->confidence == 0.0f);
                ASSERT_FALSE(row->reason &&
                             strcmp(row->reason, "lexical_value_not_exact_callable") == 0);
            }
        }
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_package_initializers_keep_value_calls_in_package_context) {
    const char *source =
        "package main\n"
        "func Factory() func() { return nil }\n"
        "var First = func() int { return 1 }()\n"
        "var Second = Factory()()\n"
        "var Third = (func() int { return 3 })()\n";
    const char *sites[] = {"func() int { return 1 }()", "Factory()()",
                          "(func() int { return 3 })()"};
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); i++) {
        const char *position = strstr(source, sites[i]);
        ASSERT_NOT_NULL(position);
        uint32_t start = (uint32_t)(position - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        int matches = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *row = &r->resolved_calls.items[j];
            if (row->site_start_byte != start || row->site_end_byte != end)
                continue;
            ASSERT_STR_EQ(row->caller_qn, "test");
            ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
            ASSERT_STR_EQ(row->strategy, "lsp_unresolved");
            ASSERT_STR_EQ(row->reason, "lexical_value_not_exact_callable");
            ASSERT_TRUE(row->confidence == 0.0f);
            matches++;
        }
        ASSERT_EQ(matches, 1);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_builtin_conversions_are_not_missing_functions) {
    CBMFileResult *r =
        extract_go("package main\n"
                   "import \"time\"\n"
                   "type Local int\n"
                   "func known() int { return 1 }\n"
                   "func convert() {\n"
                   "    _ = int(known()); _ = int8(1); _ = int16(1); _ = int32(1); _ = int64(1)\n"
                   "    _ = uint(1); _ = uint8(1); _ = uint16(1); _ = uint32(1); _ = uint64(1)\n"
                   "    _ = uintptr(1); _ = float32(1); _ = float64(1)\n"
                   "    _ = complex64(1); _ = complex128(1); _ = string(65)\n"
                   "    _ = byte(1); _ = rune(65); _ = bool(true); _ = any(1); _ = error(nil)\n"
                   "    _ = Local(1); _ = time.Duration(1)\n"
                   "    missing(1)\n"
                   "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    int diagnostics = 0, conversions = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->strategy && strcmp(rc->strategy, "lsp_unresolved") == 0) {
            diagnostics++;
            ASSERT_STR_EQ(rc->callee_qn, "missing");
            ASSERT_STR_EQ(rc->reason, "function_not_in_registry");
        }
    }
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (strcmp(call->callee_name, "known") == 0 || strcmp(call->callee_name, "missing") == 0) {
            ASSERT_FALSE(call->requires_lsp_resolution);
        } else {
            ASSERT_TRUE(call->requires_lsp_resolution);
            conversions++;
        }
    }
    ASSERT_EQ(diagnostics, 1);
    ASSERT_EQ(conversions, 23);
    int known = require_resolved(r, "convert", "known");
    ASSERT_GTE(known, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[known].callee_qn, "test.known");
    ASSERT_STR_EQ(r->resolved_calls.items[known].strategy, "lsp_direct");
    ASSERT_TRUE(r->resolved_calls.items[known].confidence > 0.0f);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_builtin_names_follow_lexical_and_package_bindings) {
    CBMFileResult *r = extract_go(
        "package main\n"
        "import \"time\"\n"
        "type Worker struct{}\n"
        "func (w *Worker) Run() {}\n"
        "func int() *Worker { return &Worker{} }\n"
        "func len() *Worker { return &Worker{} }\n"
        "func direct() { int().Run(); len().Run() }\n"
        "func callbacks(int func() *Worker, len func() *Worker) {\n"
        "    int()\n"
        "    len()\n"
        "}\n"
        "func shadowImport(time *Worker) { time.Run() }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    int diagnostics = 0, direct_calls = 0, runs = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->strategy && strcmp(rc->strategy, "lsp_unresolved") == 0) {
            diagnostics++;
            ASSERT_STR_EQ(rc->caller_qn, "test.callbacks");
            ASSERT_STR_EQ(rc->reason, "lexical_value_not_exact_callable");
            ASSERT_TRUE(strcmp(rc->callee_qn, "int") == 0 || strcmp(rc->callee_qn, "len") == 0);
        } else if (rc->confidence > 0) {
            direct_calls += strcmp(rc->caller_qn, "test.direct") == 0 &&
                            (strcmp(rc->callee_qn, "test.int") == 0 ||
                             strcmp(rc->callee_qn, "test.len") == 0);
            runs += strcmp(rc->callee_qn, "test.Worker.Run") == 0;
        }
    }
    ASSERT_EQ(diagnostics, 2);
    ASSERT_EQ(direct_calls, 2);
    ASSERT_EQ(runs, 3);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_new_expression_retains_inferred_pointee) {
    const char *source =
        "package main\n"
        "type Worker struct{}\n"
        "func (w *Worker) Run() {}\n"
        "func makeWorker() Worker { return Worker{} }\n"
        "func use() { v := Worker{}; new(Worker).Run(); new(makeWorker()).Run(); new(v).Run() }\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    int runs = 0, factories = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->confidence > 0) {
            runs += strcmp(rc->callee_qn, "test.Worker.Run") == 0;
            factories += strcmp(rc->callee_qn, "test.makeWorker") == 0;
        }
    }
    ASSERT_EQ(runs, 3);
    ASSERT_EQ(factories, 1);
    cbm_free_result(r);

    CBMLSPDef defs[] = {
        {.qualified_name = "test.Worker",
         .short_name = "Worker",
         .label = "Class",
         .def_module_qn = "test"},
        {.qualified_name = "test.Worker.Run",
         .short_name = "Run",
         .label = "Method",
         .def_module_qn = "test",
         .receiver_type = "test.Worker"},
        {.qualified_name = "test.makeWorker",
         .short_name = "makeWorker",
         .label = "Function",
         .def_module_qn = "test",
         .return_types = "Worker"},
    };
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go", defs, 3, NULL,
                         NULL, 0, NULL, &out);
    runs = factories = 0;
    for (int i = 0; i < out.count; i++) {
        if (out.items[i].confidence > 0) {
            runs += strcmp(out.items[i].callee_qn, "test.Worker.Run") == 0;
            factories += strcmp(out.items[i].callee_qn, "test.makeWorker") == 0;
        }
    }
    ASSERT_EQ(runs, 3);
    ASSERT_EQ(factories, 1);
    cbm_arena_destroy(&arena);
    PASS();
}

/* ── Multi-name var ────────────────────────────────────────────── */

TEST(golsp_multi_name_var) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Config struct{}\n\n"
                   "func (c *Config) Get(key string) string { return \"\" }\n\n"
                   "var cfg1, cfg2 *Config\n\n"
                   "func readConfig() {\n\tcfg1.Get(\"port\")\n\tcfg2.Get(\"host\")\n}\n");
    ASSERT_NOT_NULL(r);
    int n = count_resolved(r, "readConfig", "Get");
    ASSERT_GTE(n, 2);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_multi_value_bindings_preserve_types_and_aliases) {
    const char *source =
        "package main\n"
        "type A struct{}\n"
        "type B struct{}\n"
        "func (a *A) Touch() {}\n"
        "func (b *B) Touch() {}\n"
        "func firstTarget() {}\n"
        "func secondTarget() {}\n"
        "func pair() (*A, *B) { return nil, nil }\n"
        "func inspect(dynamic func()) {\n"
        "    a, b := &A{}, &B{}\n"
        "    a.Touch(); b.Touch()\n"
        "    var va, vb = &A{}, &B{}\n"
        "    va.Touch(); vb.Touch()\n"
        "    _, kept := &A{}, &B{}\n"
        "    kept.Touch()\n"
        "    left, right := firstTarget, secondTarget\n"
        "    left(); right()\n"
        "    var vl, vr = firstTarget, secondTarget\n"
        "    vl(); vr()\n"
        "    left, right = right, left\n"
        "    left(); right()\n"
        "    a, another := a, &A{}\n"
        "    a, another = another, a\n"
        "    a.Touch(); another.Touch()\n"
        "    tupleA, tupleB := pair()\n"
        "    tupleA.Touch(); tupleB.Touch()\n"
        "    tupleA, tupleB = pair()\n"
        "    tupleA.Touch(); tupleB.Touch()\n"
        "    var varA, varB = pair()\n"
        "    varA.Touch(); varB.Touch()\n"
        "    _, tupleKept := pair()\n"
        "    tupleKept.Touch()\n"
        "    _, blankAlias := firstTarget, secondTarget\n"
        "    blankAlias()\n"
        "    left, right = dynamic, firstTarget\n"
        "    left(); right()\n"
        "    {\n"
        "        firstTarget, shadow := dynamic, dynamic\n"
        "        firstTarget(); shadow()\n"
        "    }\n"
        "    firstTarget()\n"
        "}\n";
    const char *sites[] = {
        "a.Touch()", "b.Touch()", "va.Touch()", "vb.Touch()", "kept.Touch()",
        "left()", "right()", "vl()", "vr()", "left()", "right()",
        "a.Touch()", "another.Touch()", "tupleA.Touch()", "tupleB.Touch()",
        "tupleA.Touch()", "tupleB.Touch()", "varA.Touch()", "varB.Touch()",
        "tupleKept.Touch()", "blankAlias()", "left()", "right()",
        "firstTarget()", "shadow()", "firstTarget()"
    };
    const char *targets[] = {
        "test.A.Touch", "test.B.Touch", "test.A.Touch", "test.B.Touch", "test.B.Touch",
        "test.firstTarget", "test.secondTarget", "test.firstTarget", "test.secondTarget",
        "test.secondTarget", "test.firstTarget", "test.A.Touch", "test.A.Touch",
        "test.A.Touch", "test.B.Touch", "test.A.Touch", "test.B.Touch",
        "test.A.Touch", "test.B.Touch", "test.B.Touch", "test.secondTarget",
        NULL, "test.firstTarget", NULL, NULL, "test.firstTarget"
    };
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const char *next = strstr(source, "func inspect");
    ASSERT_NOT_NULL(next);
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        const char *site = strstr(next, sites[i]);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        int matches = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *call = &r->resolved_calls.items[j];
            if (call->site_start_byte != start || call->site_end_byte != end)
                continue;
            ASSERT_STR_EQ(call->caller_qn, "test.inspect");
            if (targets[i]) {
                ASSERT_STR_EQ(call->callee_qn, targets[i]);
                ASSERT_TRUE(call->confidence > 0.0f);
                if (i >= 5 && i <= 10)
                    ASSERT_STR_EQ(call->strategy, "lsp_callable_alias");
            } else {
                ASSERT_TRUE(call->confidence == 0.0f);
                ASSERT_STR_EQ(call->strategy, "lsp_unresolved");
                ASSERT_STR_EQ(call->reason, "lexical_value_not_exact_callable");
                int guarded = 0;
                for (int k = 0; k < r->calls.count; k++) {
                    const CBMCall *raw = &r->calls.items[k];
                    if (raw->site_start_byte == start && raw->site_end_byte == end) {
                        ASSERT_TRUE(raw->requires_lsp_resolution);
                        guarded++;
                    }
                }
                ASSERT_EQ(guarded, 1);
            }
            matches++;
        }
        ASSERT_EQ(matches, 1);
        next = site + strlen(sites[i]);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_binding_initializers_resolve_before_publishing) {
    const char *source =
        "package main\n"
        "type A struct{}\n"
        "type B struct{}\n"
        "func (a *A) Next() *B { return nil }\n"
        "func (b *B) Next() *A { return nil }\n"
        "func (a *A) Touch() {}\n"
        "func (b *B) Touch() {}\n"
        "func firstTarget() {}\n"
        "func secondTarget() {}\n"
        "func items() []*A { return nil }\n"
        "func inspect(a *A, b *B) {\n"
        "    {\n"
        "        a, b := a.Next(), b.Next()\n"
        "        a.Touch(); b.Touch()\n"
        "    }\n"
        "    left, right := firstTarget, secondTarget\n"
        "    if left, right := right, left; true { left(); right() }\n"
        "    switchLeft, switchRight := firstTarget, secondTarget\n"
        "    switch switchLeft, switchRight := switchRight, switchLeft; true {\n"
        "    case true: switchLeft(); switchRight()\n"
        "    }\n"
        "    for _, items := range items() { items.Touch() }\n"
        "}\n";
    const char *sites[] = {"a.Next()", "b.Next()", "a.Touch()", "b.Touch()", "left()",
                            "right()", "switchLeft()", "switchRight()", "items()",
                            "items.Touch()"};
    const char *targets[] = {"test.A.Next", "test.B.Next", "test.B.Touch", "test.A.Touch",
                              "test.secondTarget", "test.firstTarget", "test.secondTarget",
                              "test.firstTarget", "test.items", "test.A.Touch"};
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    ASSERT_EQ(r->resolved_calls.count, 10);
    const char *next = strstr(source, "func inspect");
    ASSERT_NOT_NULL(next);
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        const char *site = strstr(next, sites[i]);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        int matches = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *call = &r->resolved_calls.items[j];
            if (call->site_start_byte != start || call->site_end_byte != end)
                continue;
            ASSERT_STR_EQ(call->caller_qn, "test.inspect");
            ASSERT_STR_EQ(call->callee_qn, targets[i]);
            ASSERT_TRUE(call->confidence > 0.0f);
            if (i >= 4 && i <= 7)
                ASSERT_STR_EQ(call->strategy, "lsp_callable_alias");
            matches++;
        }
        ASSERT_EQ(matches, 1);
        next = site + strlen(sites[i]);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_closure_captures_do_not_freeze_mutable_callable_targets) {
    const char *source =
        "package main\n"
        "func firstTarget() {}\n"
        "func secondTarget() {}\n"
        "func inspect(ch chan func()) {\n"
        " f := firstTarget\n"
        " _ = func() { f() /* capture */; alias := f; alias() /* copied */ }\n"
        " f = secondTarget; f() /* reassigned */\n"
        " _ = func() { f = firstTarget; f() /* write */ }\n"
        " f = firstTarget; f() /* after-write */\n"
        " f = firstTarget\n"
        " _ = func(f func()) { f = secondTarget; f() /* parameter */ }\n"
        " _ = func() { f := secondTarget; f() /* shadow */ }\n"
        " f() /* outer */\n"
        " _ = func() { g := firstTarget; g() /* local */; firstTarget() /* named */ }\n"
        " f() /* retained */\n"
        " h := firstTarget\n"
        " if true { h = firstTarget; _ = func() { h = secondTarget } }\n"
        " h = firstTarget; h() /* overlay */\n"
        " k := firstTarget\n"
        " _ = func() { if k := secondTarget; true { k = firstTarget; k() /* guarded-local */ } }\n"
        " k() /* guard-init-shadow */\n"
        " _ = func() { if true { k := secondTarget; k = firstTarget; k() /* block-local */ } }\n"
        " k() /* guard-block-shadow */\n"
        " p := firstTarget\n"
        " _ = func() { _ = func() { p = secondTarget } }\n"
        " p = firstTarget; p() /* nested-write */\n"
        " q := firstTarget\n"
        " _ = func() { _ = func() { q() /* nested-read */ } }\n"
        " q() /* read-only */\n"
        " s := firstTarget\n"
        " _ = func() { select { case s = <-ch: s() /* receive */; default: } }\n"
        " s = firstTarget; s() /* after-select */\n"
        " r := firstTarget\n"
        " _ = func() { for _, r = range []func(){secondTarget} { r() /* range */ } }\n"
        " r = firstTarget; r() /* after-range */\n"
        " u, v := firstTarget, secondTarget\n"
        " _ = func() { u, v = v, u }\n"
        " u = firstTarget; u() /* swapped-left */\n"
        " v = secondTarget; v() /* swapped-right */\n"
        "}\n";
    const struct {
        const char *site, *name, *target;
    } cases[] = {
        {"f() /* capture */", "f", NULL}, {"alias() /* copied */", "alias", NULL},
        {"f() /* reassigned */", "f", "test.secondTarget"},
        {"f() /* write */", "f", NULL}, {"f() /* after-write */", "f", NULL},
        {"f() /* parameter */", "f", "test.secondTarget"},
        {"f() /* shadow */", "f", "test.secondTarget"},
        {"f() /* outer */", "f", NULL},
        {"g() /* local */", "g", "test.firstTarget"},
        {"firstTarget() /* named */", "firstTarget", "test.firstTarget"},
        {"f() /* retained */", "f", NULL}, {"h() /* overlay */", "h", NULL},
        {"k() /* guarded-local */", "k", "test.firstTarget"},
        {"k() /* guard-init-shadow */", "k", "test.firstTarget"},
        {"k() /* block-local */", "k", "test.firstTarget"},
        {"k() /* guard-block-shadow */", "k", "test.firstTarget"},
        {"p() /* nested-write */", "p", NULL}, {"q() /* nested-read */", "q", NULL},
        {"q() /* read-only */", "q", "test.firstTarget"},
        {"s() /* receive */", "s", NULL}, {"s() /* after-select */", "s", NULL},
        {"r() /* range */", "r", NULL}, {"r() /* after-range */", "r", NULL},
        {"u() /* swapped-left */", "u", NULL}, {"v() /* swapped-right */", "v", NULL},
    };
    CBMLSPDef defs[] = {
        {.qualified_name = "test.firstTarget", .short_name = "firstTarget", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.secondTarget", .short_name = "secondTarget", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
    };
    CBMFileResult *result = extract_go(source);
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    for (int mode = 0; mode < 3; mode++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = result->resolved_calls;
        if (mode) {
            out = (CBMResolvedCallArray){0};
            if (mode == 1) {
                cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                     defs, 2, NULL, NULL, 0, NULL, &out);
            } else {
                CBMTypeRegistry *registry = cbm_go_build_cross_registry(&arena, defs, 2);
                ASSERT_NOT_NULL(registry);
                cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                                   "main.go", registry, NULL, NULL, 0, NULL, &out);
            }
        }
        ASSERT_EQ(out.count, sizeof(cases) / sizeof(*cases));
        for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
            const char *site = strstr(source, cases[i].site);
            ASSERT_NOT_NULL(site);
            const CBMResolvedCall *row = &out.items[i];
            ASSERT_STR_EQ(row->caller_qn, "test.inspect");
            ASSERT_EQ(row->site_start_byte, (uint32_t)(site - source));
            ASSERT_EQ(row->site_end_byte, row->site_start_byte + strlen(cases[i].name) + 2);
            if (cases[i].target) {
                ASSERT_STR_EQ(row->callee_qn, cases[i].target);
                ASSERT_TRUE(row->confidence > 0.0f);
            } else {
                ASSERT_STR_EQ(row->callee_qn, cases[i].name);
                ASSERT_STR_EQ(row->strategy, "lsp_unresolved");
                ASSERT_STR_EQ(row->reason, "lexical_value_not_exact_callable");
                ASSERT_TRUE(row->confidence == 0.0f);
            }
        }
        cbm_arena_destroy(&arena);
    }
    cbm_free_result(result);
    PASS();
}

TEST(golsp_assignments_preserve_block_values_and_isolate_guarded_scopes) {
    const char *source =
        "package main\n"
        "func firstTarget() {}\n"
        "func secondTarget() {}\n"
        "func inspect(flag bool, dynamic func(), ch chan func()) {\n"
        "    f := firstTarget\n"
        "    { f = secondTarget; f() }\n"
        "    f()\n"
        "    { { f = firstTarget }; f() }\n"
        "    f()\n"
        "    { f := secondTarget; f() }\n"
        "    f()\n"
        "    { f, other := secondTarget, dynamic; f(); _ = other }\n"
        "    f()\n"
        "    { f = dynamic }; f()\n"
        "    f = firstTarget\n"
        "    if f := firstTarget; flag { { f = secondTarget }; f() } else { f() }\n"
        "    f = firstTarget\n"
        "    if flag { { f = secondTarget }; f() }\n"
        "    f()\n"
        "    f = firstTarget\n"
        "    for flag { { f = secondTarget }; f() }\n"
        "    f()\n"
        "    f = firstTarget\n"
        "    for _, f = range []func(){secondTarget} { f() }\n"
        "    f()\n"
        "    f = firstTarget\n"
        "    _ = func() { { f = secondTarget }; f() }\n"
        "    f()\n"
        "    _ = func() { if flag { f = secondTarget; f() }; f() }\n"
        "    f()\n"
        "    _ = func(f func()) { { f = secondTarget }; f() }\n"
        "    f()\n"
        "    switch f := firstTarget; flag {\n"
        "    case true: { f = secondTarget }; f()\n"
        "    default: f()\n"
        "    }\n"
        "    f = firstTarget\n"
        "    select { case f = <-ch: f(); default: }\n"
        "    f()\n"
        "    switch f := firstTarget; flag {\n"
        "    case true: f = secondTarget; fallthrough // trailing comment\n"
        "    // between cases\n"
        "    default: f()\n"
        "    }\n"
        "}\n";
    const char *targets[] = {
        "test.secondTarget", "test.secondTarget", "test.firstTarget", "test.firstTarget",
        "test.secondTarget", "test.firstTarget", "test.secondTarget", "test.firstTarget",
        NULL, "test.secondTarget", "test.firstTarget", "test.secondTarget", NULL,
        "test.secondTarget", NULL, NULL, NULL, NULL, NULL,
        NULL, NULL, NULL, "test.secondTarget", NULL,
        "test.secondTarget", "test.firstTarget", NULL, NULL, NULL
    };
    CBMLSPDef defs[] = {
        {.qualified_name = "test.firstTarget", .short_name = "firstTarget", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
        {.qualified_name = "test.secondTarget", .short_name = "secondTarget", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO},
    };
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    for (int mode = 0; mode < 3; mode++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = r->resolved_calls;
        if (mode) {
            out = (CBMResolvedCallArray){0};
            if (mode == 1) {
                cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                     defs, 2, NULL, NULL, 0, NULL, &out);
            } else {
                CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 2);
                ASSERT_NOT_NULL(reg);
                cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                                   "main.go", reg, NULL, NULL, 0, NULL, &out);
            }
        }
        ASSERT_EQ(out.count, sizeof(targets) / sizeof(targets[0]));
        const char *next = strstr(source, "func inspect");
        ASSERT_NOT_NULL(next);
        for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
            const char *site = strstr(next, "f()");
            ASSERT_NOT_NULL(site);
            const CBMResolvedCall *call = &out.items[i];
            ASSERT_STR_EQ(call->caller_qn, "test.inspect");
            ASSERT_EQ(call->site_start_byte, (uint32_t)(site - source));
            ASSERT_EQ(call->site_end_byte, call->site_start_byte + strlen("f()"));
            if (targets[i]) {
                ASSERT_STR_EQ(call->callee_qn, targets[i]);
                ASSERT_STR_EQ(call->strategy, "lsp_callable_alias");
                ASSERT_TRUE(call->confidence > 0.0f);
            } else {
                ASSERT_TRUE(call->confidence == 0.0f);
                ASSERT_STR_EQ(call->reason, "lexical_value_not_exact_callable");
                if (mode == 0) {
                    int guarded = 0;
                    for (int j = 0; j < r->calls.count; j++) {
                        const CBMCall *raw = &r->calls.items[j];
                        if (raw->site_start_byte == call->site_start_byte &&
                            raw->site_end_byte == call->site_end_byte) {
                            ASSERT_TRUE(raw->requires_lsp_resolution);
                            guarded++;
                        }
                    }
                    ASSERT_EQ(guarded, 1);
                }
            }
            next = site + strlen("f()");
        }
        cbm_arena_destroy(&arena);
    }
    cbm_free_result(r);
    PASS();
}

/* ── Switch init ───────────────────────────────────────────────── */

TEST(golsp_switch_init) {
    CBMFileResult *r = extract_go("package main\n\n"
                                  "type Validator struct{}\n\n"
                                  "func (v *Validator) Check() bool { return true }\n\n"
                                  "func NewValidator() *Validator { return &Validator{} }\n\n"
                                  "func validate() {\n"
                                  "\tswitch v := NewValidator(); v.Check() {\n"
                                  "\tcase true:\n\t\tv.Check()\n\t}\n}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_GTE(require_resolved(r, "validate", "Check"), 0);
    cbm_free_result(r);
    PASS();
}

/* ── Interface method dispatch (single file) ───────────────────── */

TEST(golsp_interface_method_single_file) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Binder interface {\n\tBind(target any) error\n}\n\n"
                   "type DefaultBinder struct{}\n\n"
                   "func (d *DefaultBinder) Bind(target any) error { return nil }\n\n"
                   "func process(b Binder) {\n\tb.Bind(\"hello\")\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = find_resolved(r, "process", "Bind");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].strategy, "lsp_interface_dispatch");
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence == 0.0f);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].reason, "dynamic_callable_target_unknown");
    cbm_free_result(r);
    PASS();
}

/* ── Interface method dispatch (field chain) ───────────────────── */

TEST(golsp_interface_method_field_chain) {
    CBMFileResult *r =
        extract_go("package main\n\n"
                   "type Binder interface {\n\tBind(target any) error\n}\n\n"
                   "type DefaultBinder struct{}\n"
                   "func (d *DefaultBinder) Bind(target any) error { return nil }\n\n"
                   "type App struct {\n\tBinder Binder\n}\n\n"
                   "type Context struct {\n\tapp *App\n}\n\n"
                   "func (c *Context) process() {\n\tc.app.Binder.Bind(\"hello\")\n}\n");
    ASSERT_NOT_NULL(r);
    int idx = find_resolved(r, "process", "Bind");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].strategy, "lsp_interface_dispatch");
    ASSERT_TRUE(r->resolved_calls.items[idx].confidence == 0.0f);
    ASSERT_STR_EQ(r->resolved_calls.items[idx].reason, "dynamic_callable_target_unknown");
    cbm_free_result(r);
    PASS();
}

/* Parser-backed calls already carry their full call-expression spans. The Go
 * semantic resolver must preserve the same occurrence identity; otherwise two
 * same-leaf calls in one caller both join whichever Render record appears
 * first in resolved_calls. A concrete call resolves and an interface call
 * retains its own dynamic diagnostic at the other occurrence. */
TEST(golsp_ordinary_same_leaf_calls_join_by_exact_site) {
    const char *source = "package main\n\n"
                         "type Renderer interface { Render(label string) }\n\n"
                         "type A struct{}\n"
                         "func (A) Render(label string) {}\n\n"
                         "type B struct{}\n"
                         "func (B) Render(label string) {}\n\n"
                         "func run(a A, r Renderer) {\n"
                         "\ta.Render(\"alpha\")\n"
                         "\tr.Render(\"beta\")\n"
                         "}\n";
    static const char a_text[] = "a.Render(\"alpha\")";
    static const char b_text[] = "r.Render(\"beta\")";

    const char *a_site = strstr(source, a_text);
    const char *b_site = strstr(source, b_text);
    ASSERT_NOT_NULL(a_site);
    ASSERT_NOT_NULL(b_site);
    uint32_t a_start = (uint32_t)(a_site - source);
    uint32_t a_end = a_start + (uint32_t)strlen(a_text);
    uint32_t b_start = (uint32_t)(b_site - source);
    uint32_t b_end = b_start + (uint32_t)strlen(b_text);

    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);

    const CBMCall *a_call = NULL;
    const CBMCall *b_call = NULL;
    int render_carriers = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (!call->enclosing_func_qn || !strstr(call->enclosing_func_qn, "run") ||
            !call->callee_name || !strstr(call->callee_name, "Render")) {
            continue;
        }
        render_carriers++;
        if (strstr(call->callee_name, "a.Render"))
            a_call = call;
        if (strstr(call->callee_name, "r.Render"))
            b_call = call;
    }

    ASSERT_EQ(render_carriers, 2);
    ASSERT_NOT_NULL(a_call);
    ASSERT_NOT_NULL(b_call);
    ASSERT_EQ(a_call->site_start_byte, a_start);
    ASSERT_EQ(a_call->site_end_byte, a_end);
    ASSERT_EQ(b_call->site_start_byte, b_start);
    ASSERT_EQ(b_call->site_end_byte, b_end);
    ASSERT_NEQ(a_call->site_start_byte, b_call->site_start_byte);

    const CBMResolvedCall *a_semantic = NULL;
    const CBMResolvedCall *b_semantic = NULL;
    int render_semantics = 0;
    int zero_span_hijackers = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->kind != CBM_RESOLVED_INVOCATION || !rc->caller_qn ||
            !strstr(rc->caller_qn, "run") || !rc->callee_qn || !strstr(rc->callee_qn, ".Render")) {
            continue;
        }
        render_semantics++;
        if (rc->site_end_byte <= rc->site_start_byte)
            zero_span_hijackers++;
        if (rc->site_start_byte == a_start && rc->site_end_byte == a_end && rc->strategy &&
            strcmp(rc->strategy, "lsp_type_dispatch") == 0) {
            a_semantic = rc;
        }
        if (rc->site_start_byte == b_start && rc->site_end_byte == b_end && rc->strategy &&
            strcmp(rc->strategy, "lsp_interface_dispatch") == 0 &&
            strstr(rc->callee_qn, ".Renderer.Render")) {
            b_semantic = rc;
        }
    }

    ASSERT_EQ(render_semantics, 2);
    ASSERT_EQ(zero_span_hijackers, 0);
    ASSERT_NOT_NULL(a_semantic);
    ASSERT_NOT_NULL(b_semantic);
    ASSERT_TRUE(a_semantic->confidence > 0.0f);
    ASSERT_TRUE(b_semantic->confidence == 0.0f);
    ASSERT_STR_EQ(b_semantic->reason, "dynamic_callable_target_unknown");
    ASSERT_TRUE(b_call->requires_lsp_resolution);
    ASSERT_TRUE(a_semantic != b_semantic);
    ASSERT_NEQ(a_semantic->site_start_byte, b_semantic->site_start_byte);

    const CBMResolvedCall *a_joined =
        cbm_pipeline_find_lsp_resolution(&r->resolved_calls, a_call, false);
    const CBMResolvedCall *b_joined =
        cbm_pipeline_find_lsp_resolution(&r->resolved_calls, b_call, false);
    ASSERT_NOT_NULL(a_joined);
    ASSERT_NULL(b_joined);
    ASSERT_TRUE(a_joined == a_semantic);
    ASSERT_EQ(a_joined->site_start_byte, a_start);
    ASSERT_EQ(a_joined->site_end_byte, a_end);
    ASSERT_EQ(b_semantic->site_start_byte, b_start);
    ASSERT_EQ(b_semantic->site_end_byte, b_end);

    cbm_free_result(r);
    PASS();
}

/* ── Cross-file tests (use cbm_run_go_lsp_cross directly) ──────── */

/* The production Go Tier-3 path promotes per-file unresolved records through
 * registry lookups without another AST walk. That promotion must copy the
 * original occurrence span: with the shared Render leaf, a zero-span promoted
 * record is otherwise eligible for both textual carriers and hijacks one edge. */
TEST(golsp_fast_crossfile_same_leaf_calls_preserve_exact_sites) {
    const char *source = "package main\n\n"
                         "type A struct{}\n"
                         "type B struct{}\n\n"
                         "func run(a A, b B) {\n"
                         "\ta.Render(\"alpha\")\n"
                         "\tb.Render(\"beta\")\n"
                         "}\n";
    static const char a_text[] = "a.Render(\"alpha\")";
    static const char b_text[] = "b.Render(\"beta\")";

    const char *a_site = strstr(source, a_text);
    const char *b_site = strstr(source, b_text);
    ASSERT_NOT_NULL(a_site);
    ASSERT_NOT_NULL(b_site);
    uint32_t a_start = (uint32_t)(a_site - source);
    uint32_t a_end = a_start + (uint32_t)strlen(a_text);
    uint32_t b_start = (uint32_t)(b_site - source);
    uint32_t b_end = b_start + (uint32_t)strlen(b_text);

    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);

    const CBMCall *a_call = NULL;
    const CBMCall *b_call = NULL;
    int render_carriers = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (!call->enclosing_func_qn || !strstr(call->enclosing_func_qn, "run") ||
            !call->callee_name || !strstr(call->callee_name, "Render")) {
            continue;
        }
        render_carriers++;
        if (strstr(call->callee_name, "a.Render"))
            a_call = call;
        if (strstr(call->callee_name, "b.Render"))
            b_call = call;
    }

    ASSERT_EQ(render_carriers, 2);
    ASSERT_NOT_NULL(a_call);
    ASSERT_NOT_NULL(b_call);
    ASSERT_EQ(a_call->site_start_byte, a_start);
    ASSERT_EQ(a_call->site_end_byte, a_end);
    ASSERT_EQ(b_call->site_start_byte, b_start);
    ASSERT_EQ(b_call->site_end_byte, b_end);
    ASSERT_NEQ(a_call->site_start_byte, b_call->site_start_byte);

    int unresolved_render_semantics = 0;
    const char *a_unresolved_qn = NULL;
    const char *b_unresolved_qn = NULL;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->strategy && strcmp(rc->strategy, "lsp_unresolved") == 0 && rc->reason &&
            strcmp(rc->reason, "method_not_found") == 0 && rc->caller_qn &&
            strstr(rc->caller_qn, "run") && rc->callee_qn && strstr(rc->callee_qn, ".Render")) {
            unresolved_render_semantics++;
            if (strstr(rc->callee_qn, ".A.Render"))
                a_unresolved_qn = rc->callee_qn;
            if (strstr(rc->callee_qn, ".B.Render"))
                b_unresolved_qn = rc->callee_qn;
        }
    }
    ASSERT_EQ(unresolved_render_semantics, 2);
    ASSERT_NOT_NULL(a_unresolved_qn);
    ASSERT_NOT_NULL(b_unresolved_qn);

    const char *a_leaf = strrchr(a_unresolved_qn, '.');
    const char *b_leaf = strrchr(b_unresolved_qn, '.');
    ASSERT_NOT_NULL(a_leaf);
    ASSERT_NOT_NULL(b_leaf);
    const char *a_receiver =
        cbm_arena_strndup(&r->arena, a_unresolved_qn, (size_t)(a_leaf - a_unresolved_qn));
    const char *b_receiver =
        cbm_arena_strndup(&r->arena, b_unresolved_qn, (size_t)(b_leaf - b_unresolved_qn));
    ASSERT_NOT_NULL(a_receiver);
    ASSERT_NOT_NULL(b_receiver);

    CBMLSPDef defs[2];
    memset(defs, 0, sizeof(defs));
    defs[0].qualified_name = a_unresolved_qn;
    defs[0].short_name = "Render";
    defs[0].label = "Method";
    defs[0].receiver_type = a_receiver;
    defs[0].def_module_qn = r->module_qn;
    defs[0].lang = CBM_LANG_GO;
    defs[1] = defs[0];
    defs[1].qualified_name = b_unresolved_qn;
    defs[1].receiver_type = b_receiver;

    CBMTypeRegistry *reg = cbm_go_build_cross_registry(&r->arena, defs, 2);
    ASSERT_NOT_NULL(reg);
    ASSERT_EQ(cbm_go_fast_resolve_qualified_calls(r, reg, NULL, NULL, 0), 0);

    const CBMResolvedCall *a_semantic = NULL;
    const CBMResolvedCall *b_semantic = NULL;
    int promoted_render_semantics = 0;
    int zero_span_hijackers = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (!rc->strategy || strcmp(rc->strategy, "lsp_strategy_cross_file") != 0 ||
            rc->kind != CBM_RESOLVED_INVOCATION || !rc->caller_qn ||
            !strstr(rc->caller_qn, "run") || !rc->callee_qn || !strstr(rc->callee_qn, ".Render")) {
            continue;
        }
        promoted_render_semantics++;
        if (rc->site_end_byte <= rc->site_start_byte)
            zero_span_hijackers++;
        if (strcmp(rc->callee_qn, a_unresolved_qn) == 0 && rc->site_start_byte == a_start &&
            rc->site_end_byte == a_end) {
            a_semantic = rc;
        }
        if (strcmp(rc->callee_qn, b_unresolved_qn) == 0 && rc->site_start_byte == b_start &&
            rc->site_end_byte == b_end) {
            b_semantic = rc;
        }
    }

    if (promoted_render_semantics != 2) {
        printf("  fast-cross Render diagnostics (%d records):\n", r->resolved_calls.count);
        for (int i = 0; i < r->resolved_calls.count; i++) {
            const CBMResolvedCall *rc = &r->resolved_calls.items[i];
            printf("    %s -> %s [%s reason=%s site=%u:%u]\n",
                   rc->caller_qn ? rc->caller_qn : "(null)",
                   rc->callee_qn ? rc->callee_qn : "(null)", rc->strategy ? rc->strategy : "(null)",
                   rc->reason ? rc->reason : "(null)", rc->site_start_byte, rc->site_end_byte);
        }
    }

    ASSERT_EQ(promoted_render_semantics, 2);
    ASSERT_EQ(zero_span_hijackers, 0);
    ASSERT_NOT_NULL(a_semantic);
    ASSERT_NOT_NULL(b_semantic);
    ASSERT_TRUE(a_semantic != b_semantic);
    ASSERT_NEQ(a_semantic->site_start_byte, b_semantic->site_start_byte);

    const CBMResolvedCall *a_joined =
        cbm_pipeline_find_lsp_resolution(&r->resolved_calls, a_call, false);
    const CBMResolvedCall *b_joined =
        cbm_pipeline_find_lsp_resolution(&r->resolved_calls, b_call, false);
    ASSERT_NOT_NULL(a_joined);
    ASSERT_NOT_NULL(b_joined);
    ASSERT_STR_EQ(a_joined->callee_qn, a_unresolved_qn);
    ASSERT_STR_EQ(b_joined->callee_qn, b_unresolved_qn);
    ASSERT_EQ(a_joined->site_start_byte, a_start);
    ASSERT_EQ(a_joined->site_end_byte, a_end);
    ASSERT_EQ(b_joined->site_start_byte, b_start);
    ASSERT_EQ(b_joined->site_end_byte, b_end);

    cbm_free_result(r);
    PASS();
}

TEST(golsp_crossfile_method_dispatch) {
    const char *source = "package main\n\n"
                         "import \"myapp/db\"\n\n"
                         "func doQuery() {\n"
                         "\tconn := db.Connect(\"localhost\")\n"
                         "\tconn.Query(\"SELECT 1\")\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.doQuery",
         .short_name = "doQuery",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/db.Connect",
         .short_name = "Connect",
         .label = "Function",
         .def_module_qn = "myapp/db",
         .return_types = "*Conn"},
        {.qualified_name = "myapp/db.Conn",
         .short_name = "Conn",
         .label = "Type",
         .def_module_qn = "myapp/db"},
        {.qualified_name = "myapp/db.Conn.Query",
         .short_name = "Query",
         .label = "Method",
         .def_module_qn = "myapp/db",
         .receiver_type = "myapp/db.Conn"},
    };
    const char *imp_names[] = {"db"};
    const char *imp_qns[] = {"myapp/db"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 4, imp_names,
                         imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr(&out, "doQuery", "Connect"), 0);
    int idx = find_resolved_arr(&out, "doQuery", "Query");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(out.items[idx].strategy, "lsp_type_dispatch");

    cbm_arena_destroy(&arena);
    PASS();
}

static int go_crossfile_source_imports(int prebuilt) {
    const char *source =
        "package main\n"
        "import (\n"
        "    \"path/filepath\"\n"
        "    j \"encoding/json\"\n"
        "    svc \"example.org/project/service\"\n"
        "    remote \"example.org/not-indexed\"\n"
        "    . \"fmt\"\n"
        "    _ \"math\"\n"
        ")\n"
        "import \"os\"\n"
        "type Worker struct{}\n"
        "func (w *Worker) Marshal() {}\n"
        "func use() {\n"
        "    svc.Run()\n"
        "    filepath.Join(\"a\", \"b\")\n"
        "    _ = j.Unmarshal(nil, nil)\n"
        "    f, _ := os.CreateTemp(\"\", \"probe\")\n"
        "    f.Close()\n"
        "}\n"
        "func shadow(j *Worker) { alias := j.Marshal; alias() }\n"
        "func dynamic(j func()) { j() }\n"
        "func unbound() { fmt.Println(); math.Abs(1) }\n"
        "func missing() { remote.Missing(); svc.Missing() }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.Worker",
         .short_name = "Worker",
         .label = "Class",
         .def_module_qn = "test.main",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.main.Worker.Marshal",
         .short_name = "Marshal",
         .label = "Method",
         .def_module_qn = "test.main",
         .receiver_type = "test.main.Worker",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.service.Run",
         .short_name = "Run",
         .label = "Function",
         .def_module_qn = "test.service",
         .lang = CBM_LANG_GO},
        {.qualified_name = "example.org/project/service.Run",
         .short_name = "Run",
         .label = "Function",
         .def_module_qn = "example.org/project/service",
         .lang = CBM_LANG_GO},
    };
    const char *import_names[] = {"svc"};
    const char *import_qns[] = {"test.service"};
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    if (prebuilt) {
        CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 4);
        ASSERT_NOT_NULL(reg);
        cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main",
                                           "main.go", reg, import_names, import_qns, 1, NULL,
                                           &out);
    } else {
        cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", "main.go", defs,
                             4, import_names, import_qns, 1, NULL, &out);
    }
    const char *targets[] = {"path/filepath.Join", "encoding/json.Unmarshal", "os.CreateTemp",
                              "os.File.Close", "test.service.Run"};
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
        int found = find_resolved_arr_confident(&out, "use", targets[i]);
        ASSERT_GTE(found, 0);
        ASSERT_STR_EQ(out.items[found].callee_qn, targets[i]);
    }
    int alias = find_resolved_arr_confident(&out, "shadow", "Worker.Marshal");
    ASSERT_GTE(alias, 0);
    ASSERT_STR_EQ(out.items[alias].strategy, "lsp_callable_alias");
    int dynamic = 0, unbound = 0, missing = 0;
    for (int i = 0; i < out.count; i++) {
        const CBMResolvedCall *rc = &out.items[i];
        if (strcmp(rc->caller_qn, "test.main.shadow") == 0 && rc->confidence > 0)
            ASSERT_STR_EQ(rc->callee_qn, "test.main.Worker.Marshal");
        if (strcmp(rc->caller_qn, "test.main.dynamic") == 0) {
            ASSERT_STR_EQ(rc->reason, "lexical_value_not_exact_callable");
            ASSERT_TRUE(rc->confidence == 0.0f);
            dynamic++;
        }
        if (strcmp(rc->caller_qn, "test.main.unbound") == 0) {
            ASSERT_STR_EQ(rc->reason, "unknown_receiver_type");
            ASSERT_TRUE(rc->confidence == 0.0f);
            unbound++;
        }
        if (strcmp(rc->caller_qn, "test.main.missing") == 0) {
            ASSERT_STR_EQ(rc->reason, "symbol_not_in_registry");
            ASSERT_TRUE(rc->confidence == 0.0f);
            missing++;
        }
    }
    ASSERT_EQ(dynamic, 1);
    ASSERT_EQ(unbound, 2);
    ASSERT_EQ(missing, 2);
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_recovers_source_imports) {
    return go_crossfile_source_imports(0);
}

TEST(golsp_crossfile_prebuilt_recovers_source_imports) {
    return go_crossfile_source_imports(1);
}

TEST(golsp_stdlib_calls_require_exact_semantic_resolution) {
    CBMFileResult *r = extract_go(
        "package main\n"
        "import \"path/filepath\"\n"
        "import j \"encoding/json\"\n"
        "import \"os\"\n"
        "func known() {}\n"
        "func use() {\n"
        "    known()\n"
        "    filepath.Join(\"a\", \"b\")\n"
        "    _ = j.Unmarshal(nil, nil)\n"
        "    f, _ := os.CreateTemp(\"\", \"probe\")\n"
        "    f.Close()\n"
        "    alias := filepath.Join\n"
        "    alias(\"a\", \"b\")\n"
        "}\n");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    int guarded = 0, ordinary = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (strcmp(call->callee_name, "known") == 0) {
            ASSERT_FALSE(call->requires_lsp_resolution);
            ASSERT_FALSE(call->suppress_name_fallback);
            ordinary++;
        } else {
            ASSERT_TRUE(call->suppress_name_fallback);
            ASSERT_FALSE(call->requires_lsp_resolution);
            guarded++;
        }
    }
    ASSERT_EQ(ordinary, 1);
    ASSERT_EQ(guarded, 5);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_stdlib_alias_interfaces_keep_external_declarations) {
    CBMFileResult *r = extract_go(
        "package main\n"
        "import \"os\"\n"
        "type FileInfo struct{}\n"
        "type Decoy struct{}\n"
        "func (d *Decoy) ModTime() {}\n"
        "func inspect(info os.FileInfo, local *FileInfo) { info.ModTime(); local.ModTime() }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    int external = 0, internal = 0, guarded = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *call = &r->resolved_calls.items[i];
        if (strcmp(call->callee_qn, "io/fs.FileInfo.ModTime") == 0) {
            ASSERT_TRUE(call->confidence == 0.0f);
            ASSERT_STR_EQ(call->strategy, "lsp_interface_dispatch");
            ASSERT_STR_EQ(call->reason, "dynamic_callable_target_unknown");
            ASSERT_TRUE(call->site_end_byte > call->site_start_byte);
            external++;
        } else {
            ASSERT_TRUE(call->confidence == 0.0f);
            ASSERT_STR_EQ(call->strategy, "lsp_unresolved");
            ASSERT_STR_EQ(call->callee_qn, "test.FileInfo.ModTime");
            ASSERT_STR_EQ(call->reason, "method_not_found");
            internal++;
        }
    }
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (strcmp(call->callee_name, "info.ModTime") == 0) {
            ASSERT_TRUE(call->requires_lsp_resolution);
            guarded++;
        } else {
            ASSERT_STR_EQ(call->callee_name, "local.ModTime");
            ASSERT_TRUE(call->suppress_name_fallback);
            ASSERT_FALSE(call->requires_lsp_resolution);
        }
    }
    ASSERT_EQ(external, 1);
    ASSERT_EQ(internal, 1);
    ASSERT_EQ(guarded, 1);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_cgo_support_calls_stay_external) {
    const char *source =
        "package main\n"
        "import \"C\"\n"
        "type wrapper struct{}\n"
        "func (wrapper) CString(s string) {}\n"
        "func use() {\n"
        "    C.CString(\"text\")\n"
        "    C . GoBytes(nil, 0)\n"
        "    C.helper()\n"
        "    C.int(0)\n"
        "    C := wrapper{}\n"
        "    C.CString(\"local\")\n"
        "}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const char *sites[] = {"C.CString(\"text\")", "C . GoBytes(nil, 0)", "C.helper()", "C.int(0)",
                            "C.CString(\"local\")"};
    const char *targets[] = {"C.CString", "C.GoBytes", "C.helper", "C.int", "test.wrapper.CString"};
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        uint32_t start = (uint32_t)(strstr(source, sites[i]) - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        int found = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *call = &r->resolved_calls.items[j];
            if (call->site_start_byte != start || call->site_end_byte != end)
                continue;
            ASSERT_STR_EQ(call->callee_qn, targets[i]);
            if (i < 2)
                ASSERT_STR_EQ(call->reason, "external_symbol_not_indexed");
            else
                ASSERT_FALSE(call->reason && strcmp(call->reason, "external_symbol_not_indexed") == 0);
            found++;
        }
        ASSERT_EQ(found, 1);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_stdlib_constructors_and_package_values_resolve_methods) {
    CBMFileResult *r = extract_go(
        "package main\n"
        "import b \"encoding/binary\"\n"
        "import im \"image\"\n"
        "import \"image/color\"\n"
        "type Local struct{}\n"
        "func (Local) AppendUint16([]byte, uint16) []byte { return nil }\n"
        "func use() {\n"
        "    dst := im.NewNRGBA(im.Rect(0, 0, 4, 4))\n"
        "    dst.SetNRGBA(0, 0, color.NRGBA{})\n"
        "    endian := b.LittleEndian\n"
        "    endian.AppendUint16(nil, 1)\n"
        "    b.BigEndian.AppendUint32(nil, 2)\n"
        "}\n"
        "func shadow(b Local) { b.AppendUint16(nil, 3) }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    ASSERT_GTE(require_resolved(r, "use", "image.NRGBA.SetNRGBA"), 0);
    ASSERT_GTE(require_resolved(r, "use", "encoding/binary.littleEndian.AppendUint16"), 0);
    ASSERT_GTE(require_resolved(r, "use", "encoding/binary.bigEndian.AppendUint32"), 0);
    ASSERT_GTE(require_resolved(r, "shadow", "test.Local.AppendUint16"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_stdlib_promotes_exported_methods_from_private_embeds) {
    CBMFileResult *r = extract_go(
        "package main\n"
        "import \"net\"\n"
        "import \"testing\"\n"
        "func closeTCP(c *net.TCPConn) { c.Close() }\n"
        "func closeUnix(c *net.UnixConn) { c.Close() }\n"
        "func use(t *testing.T) { t.Helper() }\n"
        "func privateField(c *net.TCPConn) { c.conn.Close() }\n"
        "func privateType(c *net.conn) { c.Close() }\n");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    ASSERT_GTE(require_resolved(r, "closeTCP", "net.conn.Close"), 0);
    ASSERT_GTE(require_resolved(r, "closeUnix", "net.conn.Close"), 0);
    ASSERT_GTE(require_resolved(r, "use", "testing.common.Helper"), 0);
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *call = &r->resolved_calls.items[i];
        if (call->caller_qn && strstr(call->caller_qn, ".private"))
            ASSERT_TRUE(call->confidence == 0.0f);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_unindexed_packages_keep_canonical_identity_and_exact_guards) {
    const char *source =
        "package main\n"
        "import sl \"slices\"\n"
        "import h \"hash/maphash\"\n"
        "import remote \"example.org/slices\"\n"
        "import lookalike \"slicesx\"\n"
        "type Local struct{}\n"
        "func inspect(hasher *h.Hash, other *remote.Hash, local *Local) {\n"
        "    sl.Clip(nil)\n"
        "    hasher.WriteString(\"x\")\n"
        "    remote.Clip(nil)\n"
        "    other.WriteString(\"x\")\n"
        "    lookalike.Clip(nil)\n"
        "    local.WriteString(\"x\")\n"
        "}\n"
        "func shadow(sl *Local) { sl.Clip(nil) }\n";
    const char *sites[] = {"sl.Clip(nil)", "hasher.WriteString(\"x\")", "remote.Clip(nil)",
                            "other.WriteString(\"x\")", "lookalike.Clip(nil)",
                            "local.WriteString(\"x\")", "sl.Clip(nil)"};
    const char *callees[] = {"slices.Clip", "hash/maphash.Hash.WriteString",
                              "remote.Clip", "example.org/slices.Hash.WriteString",
                              "lookalike.Clip", "test.Local.WriteString", "test.Local.Clip"};
    const char *reasons[] = {"external_symbol_not_indexed", "external_symbol_not_indexed",
                              "symbol_not_in_registry", "imported_type_not_indexed",
                              "symbol_not_in_registry", "method_not_found", "method_not_found"};
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    ASSERT_EQ(r->resolved_calls.count, 7);
    ASSERT_EQ(r->calls.count, 7);
    const char *next = strstr(source, "func inspect");
    for (int i = 0; i < 7; i++) {
        const char *site = strstr(next, sites[i]);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source);
        uint32_t end = start + (uint32_t)strlen(sites[i]);
        int found = 0, raw_found = 0;
        for (int j = 0; j < r->resolved_calls.count; j++) {
            const CBMResolvedCall *rc = &r->resolved_calls.items[j];
            if (rc->site_start_byte != start || rc->site_end_byte != end)
                continue;
            ASSERT_STR_EQ(rc->callee_qn, callees[i]);
            ASSERT_STR_EQ(rc->reason, reasons[i]);
            ASSERT_STR_EQ(rc->strategy, "lsp_unresolved");
            ASSERT_TRUE(rc->confidence == 0.0f);
            ASSERT_EQ(rc->source_origin, CBM_SOURCE_ORIGIN_RAW);
            found++;
        }
        for (int j = 0; j < r->calls.count; j++) {
            const CBMCall *call = &r->calls.items[j];
            if (call->site_start_byte != start || call->site_end_byte != end)
                continue;
            ASSERT_TRUE(call->suppress_name_fallback);
            ASSERT_FALSE(call->requires_lsp_resolution);
            raw_found++;
        }
        ASSERT_EQ(found, 1);
        ASSERT_EQ(raw_found, 1);
        next = site + strlen(sites[i]);
    }
    cbm_free_result(r);
    PASS();
}

TEST(golsp_crossfile_unindexed_packages_preserve_exact_project_targets) {
    const char *source =
        "package main\n"
        "import sl \"slices\"\n"
        "import h \"hash/maphash\"\n"
        "import remote \"example.org/project\"\n"
        "func inspect(hasher *h.Hash) { sl.Clip(nil); hasher.WriteString(\"x\"); remote.Clip() }\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.project.Clip", .short_name = "Clip", .label = "Function",
         .def_module_qn = "test.project", .lang = CBM_LANG_GO},
    };
    const char *import_names[] = {"remote"};
    const char *import_qns[] = {"test.project"};
    for (int prebuilt = 0; prebuilt < 2; prebuilt++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (prebuilt) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 1);
            ASSERT_NOT_NULL(reg);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main",
                                               "main.go", reg, import_names, import_qns, 1, NULL,
                                               &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", "main.go", defs,
                                 1, import_names, import_qns, 1, NULL, &out);
        }
        const char *callees[] = {"slices.Clip", "hash/maphash.Hash.WriteString",
                                  "test.project.Clip"};
        ASSERT_EQ(out.count, 3);
        for (int i = 0; i < 3; i++) {
            int found = find_resolved_arr(&out, "inspect", callees[i]);
            ASSERT_GTE(found, 0);
            ASSERT_STR_EQ(out.items[found].callee_qn, callees[i]);
            if (i < 2)
                ASSERT_STR_EQ(out.items[found].reason, "external_symbol_not_indexed");
            else
                ASSERT_TRUE(out.items[found].confidence > 0.0f);
        }
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_imported_type_gaps_require_exact_resolution) {
    const char *source =
        "package main\n"
        "import dep \"example.org/library\"\n"
        "type Decoy struct{}\n"
        "func (d *Decoy) Do() {}\n"
        "func inspect(client *dep.Client) { client.Do() }\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error || r->parse_incomplete);
    const char *site = strstr(source, "client.Do()");
    ASSERT_NOT_NULL(site);
    uint32_t start = (uint32_t)(site - source);
    uint32_t end = start + (uint32_t)strlen("client.Do()");
    ASSERT_EQ(r->resolved_calls.count, 1);
    const CBMResolvedCall *resolved = &r->resolved_calls.items[0];
    ASSERT_STR_EQ(resolved->caller_qn, "test.inspect");
    ASSERT_STR_EQ(resolved->callee_qn, "example.org/library.Client.Do");
    ASSERT_STR_EQ(resolved->reason, "imported_type_not_indexed");
    ASSERT_STR_EQ(resolved->strategy, "lsp_unresolved");
    ASSERT_TRUE(resolved->confidence == 0.0f);
    ASSERT_EQ(resolved->kind, CBM_RESOLVED_INVOCATION);
    ASSERT_EQ(resolved->source_origin, CBM_SOURCE_ORIGIN_RAW);
    ASSERT_EQ(resolved->site_start_byte, start);
    ASSERT_EQ(resolved->site_end_byte, end);
    ASSERT_EQ(r->calls.count, 1);
    const CBMCall *raw = &r->calls.items[0];
    ASSERT_STR_EQ(raw->callee_name, "client.Do");
    ASSERT_TRUE(raw->suppress_name_fallback);
    ASSERT_FALSE(raw->requires_lsp_resolution);
    ASSERT_EQ(raw->site_start_byte, start);
    ASSERT_EQ(raw->site_end_byte, end);
    cbm_free_result(r);
    PASS();
}

TEST(golsp_crossfile_imported_type_gaps_preserve_internal_targets) {
    const char *source =
        "package main\n"
        "import svc \"example.org/project/service\"\n"
        "func inspect(missing *svc.Missing, known *svc.Client) {\n"
        "    missing.Do()\n"
        "    known.Do()\n"
        "    known.Absent()\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.service.Client",
         .short_name = "Client",
         .label = "Type",
         .def_module_qn = "test.service",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.service.Client.Do",
         .short_name = "Do",
         .label = "Method",
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Client",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.service.Decoy",
         .short_name = "Decoy",
         .label = "Type",
         .def_module_qn = "test.service",
         .lang = CBM_LANG_GO},
        {.qualified_name = "test.service.Decoy.Do",
         .short_name = "Do",
         .label = "Method",
         .def_module_qn = "test.service",
         .receiver_type = "test.service.Decoy",
         .lang = CBM_LANG_GO},
    };
    const char *import_names[] = {"svc"};
    const char *import_qns[] = {"test.service"};
    const char *callees[] = {"test.service.Missing.Do", "test.service.Client.Do",
                              "test.service.Client.Absent"};
    const char *sites[] = {"missing.Do()", "known.Do()", "known.Absent()"};
    for (int prebuilt = 0; prebuilt < 2; prebuilt++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (prebuilt) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 4);
            ASSERT_NOT_NULL(reg);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main",
                                               "main.go", reg, import_names, import_qns, 1, NULL,
                                               &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", "main.go", defs,
                                 4, import_names, import_qns, 1, NULL, &out);
        }
        ASSERT_EQ(out.count, 3);
        for (int i = 0; i < 3; i++) {
            int found = find_resolved_arr(&out, "inspect", callees[i]);
            ASSERT_GTE(found, 0);
            const CBMResolvedCall *resolved = &out.items[found];
            ASSERT_STR_EQ(resolved->callee_qn, callees[i]);
            ASSERT_EQ(resolved->site_start_byte, (uint32_t)(strstr(source, sites[i]) - source));
            ASSERT_EQ(resolved->site_end_byte,
                      resolved->site_start_byte + (uint32_t)strlen(sites[i]));
            if (i == 1) {
                ASSERT_TRUE(resolved->confidence > 0.0f);
                ASSERT_STR_EQ(resolved->strategy, "lsp_type_dispatch");
            } else {
                ASSERT_TRUE(resolved->confidence == 0.0f);
                ASSERT_STR_EQ(resolved->strategy, "lsp_unresolved");
                ASSERT_STR_EQ(resolved->reason,
                              i == 0 ? "imported_type_not_indexed" : "method_not_found");
            }
        }
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_crossfile_return_type_chain) {
    const char *source = "package main\n\n"
                         "import \"myapp/repo\"\n\n"
                         "func showUser() {\n"
                         "\tuser := repo.GetUser(1)\n"
                         "\tuser.Name()\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.showUser",
         .short_name = "showUser",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/repo.GetUser",
         .short_name = "GetUser",
         .label = "Function",
         .def_module_qn = "myapp/repo",
         .return_types = "*User"},
        {.qualified_name = "myapp/repo.User",
         .short_name = "User",
         .label = "Type",
         .def_module_qn = "myapp/repo"},
        {.qualified_name = "myapp/repo.User.Name",
         .short_name = "Name",
         .label = "Method",
         .def_module_qn = "myapp/repo",
         .receiver_type = "myapp/repo.User"},
    };
    const char *imp_names[] = {"repo"};
    const char *imp_qns[] = {"myapp/repo"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 4, imp_names,
                         imp_qns, 1, NULL, &out);

    ASSERT_GTE(find_resolved_arr(&out, "showUser", "Name"), 0);
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_interface_dispatch) {
    const char *source = "package main\n\n"
                         "import \"myapp/svc\"\n\n"
                         "func handler(b svc.Binder) {\n\tb.Bind(\"data\")\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.handler",
         .short_name = "handler",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/svc.Binder",
         .short_name = "Binder",
         .label = "Interface",
         .def_module_qn = "myapp/svc",
         .is_interface = true},
        {.qualified_name = "myapp/svc.DefaultBinder",
         .short_name = "DefaultBinder",
         .label = "Type",
         .def_module_qn = "myapp/svc"},
        {.qualified_name = "myapp/svc.DefaultBinder.Bind",
         .short_name = "Bind",
         .label = "Method",
         .def_module_qn = "myapp/svc",
         .receiver_type = "myapp/svc.DefaultBinder"},
    };
    const char *imp_names[] = {"svc"};
    const char *imp_qns[] = {"myapp/svc"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 4, imp_names,
                         imp_qns, 1, NULL, &out);

    int idx = find_resolved_arr(&out, "handler", "Bind");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(out.items[idx].strategy, "lsp_interface_dispatch");
    ASSERT_STR_EQ(out.items[idx].callee_qn, "myapp/svc.Binder.Bind");
    ASSERT_TRUE(out.items[idx].confidence == 0.0f);
    ASSERT_STR_EQ(out.items[idx].reason, "dynamic_callable_target_unknown");

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_interface_field_chain) {
    const char *source = "package main\n\n"
                         "import \"myapp/echo\"\n\n"
                         "type Context struct {\n\techo *echo.Echo\n}\n\n"
                         "func (c *Context) process() {\n\tc.echo.Binder.Bind(\"hello\")\n}\n";

    /* The walked file's struct carries its fields as the pipeline folds them
     * (pxc_fold_struct_fields): every route reads a struct's fields from its
     * definition. */
    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.Context",
         .short_name = "Context",
         .label = "Type",
         .def_module_qn = "test.main",
         .field_defs = "echo:*echo.Echo"},
        {.qualified_name = "test.main.Context.process",
         .short_name = "process",
         .label = "Method",
         .def_module_qn = "test.main",
         .receiver_type = "test.main.Context"},
        {.qualified_name = "myapp/echo.Echo",
         .short_name = "Echo",
         .label = "Type",
         .def_module_qn = "myapp/echo",
         .field_defs = "Binder:Binder"},
        {.qualified_name = "myapp/echo.Binder",
         .short_name = "Binder",
         .label = "Interface",
         .def_module_qn = "myapp/echo",
         .is_interface = true},
        {.qualified_name = "myapp/echo.DefaultBinder",
         .short_name = "DefaultBinder",
         .label = "Type",
         .def_module_qn = "myapp/echo"},
        {.qualified_name = "myapp/echo.DefaultBinder.Bind",
         .short_name = "Bind",
         .label = "Method",
         .def_module_qn = "myapp/echo",
         .receiver_type = "myapp/echo.DefaultBinder"},
    };
    const char *imp_names[] = {"echo"};
    const char *imp_qns[] = {"myapp/echo"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 6, imp_names,
                         imp_qns, 1, NULL, &out);

    int idx = find_resolved_arr(&out, "process", "Bind");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(out.items[idx].strategy, "lsp_interface_dispatch");
    ASSERT_STR_EQ(out.items[idx].callee_qn, "myapp/echo.Binder.Bind");
    ASSERT_TRUE(out.items[idx].confidence == 0.0f);
    ASSERT_STR_EQ(out.items[idx].reason, "dynamic_callable_target_unknown");

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_map_index) {
    const char *source = "package main\n\n"
                         "import \"myapp/echo\"\n\n"
                         "func dispatch(vhosts map[string]*echo.Echo, host string) {\n"
                         "\tif vh, ok := vhosts[host]; ok {\n"
                         "\t\tvh.ServeHTTP(nil, nil)\n\t}\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.dispatch",
         .short_name = "dispatch",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/echo.Echo",
         .short_name = "Echo",
         .label = "Type",
         .def_module_qn = "myapp/echo"},
        {.qualified_name = "myapp/echo.Echo.ServeHTTP",
         .short_name = "ServeHTTP",
         .label = "Method",
         .def_module_qn = "myapp/echo",
         .receiver_type = "myapp/echo.Echo"},
    };
    const char *imp_names[] = {"echo"};
    const char *imp_qns[] = {"myapp/echo"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 3, imp_names,
                         imp_qns, 1, NULL, &out);

    int idx = find_resolved_arr_confident(&out, "dispatch", "ServeHTTP");
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(out.items[idx].strategy, "lsp_type_dispatch");

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_stdlib_interface) {
    const char *source = "package main\n\n"
                         "import \"context\"\n\n"
                         "func process(ctx context.Context) {\n"
                         "\t<-ctx.Done()\n\tctx.Err()\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.process",
         .short_name = "process",
         .label = "Function",
         .def_module_qn = "test.main"},
    };
    const char *imp_names[] = {"context"};
    const char *imp_qns[] = {"context"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 1, imp_names,
                         imp_qns, 1, NULL, &out);

    ASSERT_EQ(out.count, 2);
    for (int i = 0; i < out.count; i++) {
        ASSERT_STR_EQ(out.items[i].strategy, "lsp_interface_dispatch");
        ASSERT_TRUE(out.items[i].confidence == 0.0f);
        ASSERT_STR_EQ(out.items[i].reason, "dynamic_callable_target_unknown");
    }
    ASSERT_GTE(find_resolved_arr(&out, "process", "context.Context.Done"), 0);
    ASSERT_GTE(find_resolved_arr(&out, "process", "context.Context.Err"), 0);

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_package_variable_requires_unique_package_declarations) {
    const char *declarations = "package gui\ntype updater struct{}\n"
                               "var updates = &updater{}\nfunc (*updater) begin() {}\n";
    CBMFileResult *extracted = extract_go(declarations);
    ASSERT_NOT_NULL(extracted);
    const char *type = NULL;
    for (int i = 0; i < extracted->defs.count; i++) {
        const CBMDefinition *def = &extracted->defs.items[i];
        if (strcmp(def->name, "updates") == 0 && def->type_facts)
            type = def->type_facts->value_type;
    }
    ASSERT_NOT_NULL(type);
    ASSERT_STR_EQ(type, "*updater");

    const CBMLSPDef variable = {
        .qualified_name = "test.gui.updates", .short_name = "updates", .label = "Variable",
        .lang = CBM_LANG_GO, .return_types = type, .go_source_path = "gui/update.go",
        .go_source_package = "gui",
    };
    const CBMLSPDef receiver = {
        .qualified_name = "test.gui.updater", .short_name = "updater", .label = "Struct",
        .lang = CBM_LANG_GO, .go_source_path = "gui/update.go", .go_source_package = "gui",
    };
    const CBMLSPDef method = {
        .qualified_name = "test.gui.updater.begin", .short_name = "begin", .label = "Method",
        .receiver_type = "test.gui.updater", .lang = CBM_LANG_GO,
        .go_source_path = "gui/update.go", .go_source_package = "gui",
    };
    const char *same_package = "package gui\nfunc direct() { updates.begin() }\n"
                               "func shadow(updates any) { updates.begin() }\n";
    const char *foreign_package = "package gui_test\nfunc direct() { updates.begin() }\n";
    for (int mode = 0; mode < 2; mode++) {
        for (int scenario = 0; scenario < 6; scenario++) {
            CBMLSPDef defs[] = {variable, receiver, method, {0}};
            int count = 3;
            const char *source = scenario == 1 ? foreign_package : same_package;
            const char *file = scenario == 2 ? "other/gui/use.go" : "gui/use.go";
            if (scenario == 3) {
                defs[3] = variable;
                defs[3].go_source_path = defs[3].go_source_package = NULL;
                count++;
            } else if (scenario == 4) {
                defs[3] = method;
                defs[3].go_source_path = defs[3].go_source_package = NULL;
                count++;
            } else if (scenario == 5) {
                defs[2].go_source_package = "gui_test";
            }
            CBMArena arena;
            cbm_arena_init(&arena);
            CBMResolvedCallArray out = {0};
            if (mode == 0) {
                cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.gui", file, defs,
                                      count, NULL, NULL, 0, NULL, &out);
            } else {
                CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, count);
                ASSERT_NOT_NULL(reg);
                cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source),
                                                    "test.gui", file, reg, NULL, NULL, 0, NULL,
                                                    &out);
            }
            int direct = find_resolved_arr_confident(&out, "direct", "test.gui.updater.begin");
            ASSERT_EQ(direct >= 0, scenario == 0);
            ASSERT_EQ(find_resolved_arr_confident(&out, "shadow", "test.gui.updater.begin"), -1);
            cbm_arena_destroy(&arena);
        }
    }
    cbm_free_result(extracted);
    PASS();
}

TEST(golsp_crossfile_field_uses_declaring_imports) {
    const char *source = "package main\nfunc inspect(h *Host) {\n"
                         "    h.Mu.Lock()\n    h.Mu.Unlock()\n    h.Locker.Lock()\n}\n";
    const char *decl_names[] = {"lock", NULL};
    const char *decl_packages[] = {"sync", NULL};
    const char *caller_names[] = {"lock"};
    const char *caller_packages[] = {"example.other"};
    CBMLSPDef def = {
        .qualified_name = "test.Host", .short_name = "Host", .label = "Struct",
        .def_module_qn = "test", .lang = CBM_LANG_GO,
        .field_defs = "Mu:*lock.Mutex|Locker:lock.Locker",
        .go_type_import_names = decl_names, .go_type_import_qns = decl_packages,
    };
    const char *targets[] = {"sync.Mutex.Lock", "sync.Mutex.Unlock", "sync.Locker.Lock"};
    for (int prebuilt = 0; prebuilt < 2; prebuilt++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (prebuilt) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, &def, 1);
            ASSERT_NOT_NULL(reg);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                               "use.go", reg, caller_names, caller_packages, 1,
                                               NULL, &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "use.go", &def, 1,
                                 NULL, NULL, 0, NULL, &out);
        }
        ASSERT_EQ(out.count, 3);
        for (int i = 0; i < out.count; i++) {
            ASSERT_STR_EQ(out.items[i].callee_qn, targets[i]);
            ASSERT_STR_EQ(out.items[i].strategy,
                          i < 2 ? "lsp_type_dispatch" : "lsp_interface_dispatch");
            ASSERT_TRUE(i < 2 ? out.items[i].confidence > 0.0f : out.items[i].confidence == 0.0f);
        }
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_crossfile_return_uses_declaring_imports) {
    const char *source = "package main\nfunc inspect() {\n"
                         "    Command().Run()\n"
                         "    cmd, err := Probe()\n"
                         "    cmd.Output()\n}\n";
    const char *decl_names[] = {"system", NULL};
    const char *decl_packages[] = {"os/exec", NULL};
    const char *caller_names[] = {"system"};
    const char *caller_packages[] = {"example.other"};
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Command", .short_name = "Command", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .return_types = "*system.Cmd",
         .go_type_import_names = decl_names, .go_type_import_qns = decl_packages},
        {.qualified_name = "test.Probe", .short_name = "Probe", .label = "Function",
         .def_module_qn = "test", .lang = CBM_LANG_GO, .return_types = "*system.Cmd|error",
         .go_type_import_names = decl_names, .go_type_import_qns = decl_packages},
    };
    for (int prebuilt = 0; prebuilt < 2; prebuilt++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMResolvedCallArray out = {0};
        if (prebuilt) {
            CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 2);
            ASSERT_NOT_NULL(reg);
            cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test",
                                               "use.go", reg, caller_names, caller_packages, 1,
                                               NULL, &out);
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "use.go", defs, 2,
                                 NULL, NULL, 0, NULL, &out);
        }
        ASSERT_TRUE(find_resolved_arr_confident(&out, "inspect", "os/exec.Cmd.Run") >= 0);
        ASSERT_TRUE(find_resolved_arr_confident(&out, "inspect", "os/exec.Cmd.Output") >= 0);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

/* Cross-package receiver-method resolution when struct field type texts are
 * written through import aliases. parse_field_defs_into_type qualifies the
 * text with the defining module ("Svc:svc.Svc" in module test.main becomes
 * "test.main.svc.Svc") — a QN that exists nowhere in the project-wide
 * registry, so the dispatch must re-qualify the alias segment through the
 * calling file's import map and land on the real receiver type. Mirrors a
 * common cross-module shape: a service struct field typed from an sdk module
 * and an interface-typed client field from an api module. */
TEST(golsp_crossfile_aliased_field_requal) {
    const char *source = "package main\n\n"
                         "func callSvc(h *Handler) error {\n"
                         "\th.Svc.Ping()\n\treturn nil\n}\n\n"
                         "func callPb(h *Holder) error {\n"
                         "\th.C.Ping()\n\treturn nil\n}\n";

    CBMLSPDef defs[] = {
        /* myapp/svc — concrete service struct */
        {.qualified_name = "myapp/svc.Svc",
         .short_name = "Svc",
         .label = "Struct",
         .def_module_qn = "myapp/svc"},
        /* test.main — receiver structs; field texts use import aliases, the
         * trigger for the wrong qualification */
        {.qualified_name = "test.main.Handler",
         .short_name = "Handler",
         .label = "Struct",
         .def_module_qn = "test.main",
         .field_defs = "Svc:svc.Svc"},
        {.qualified_name = "test.main.Holder",
         .short_name = "Holder",
         .label = "Struct",
         .def_module_qn = "test.main",
         .field_defs = "C:pb.Client"},
        /* myapp/pb — client interface */
        {.qualified_name = "myapp/pb.Client",
         .short_name = "Client",
         .label = "Interface",
         .def_module_qn = "myapp/pb",
         .is_interface = true,
         .method_names_str = "Ping"},
        /* methods, after their receiver types (extraction order) */
        {.qualified_name = "myapp/svc.Svc.Ping",
         .short_name = "Ping",
         .label = "Method",
         .def_module_qn = "myapp/svc",
         .receiver_type = "myapp/svc.Svc",
         .return_types = "error"},
        {.qualified_name = "myapp/pb.Client.Ping",
         .short_name = "Ping",
         .label = "Method",
         .def_module_qn = "myapp/pb",
         .receiver_type = "myapp/pb.Client",
         .return_types = "error"},
    };
    const char *imp_names[] = {"svc", "pb"};
    const char *imp_qns[] = {"myapp/svc", "myapp/pb"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 6);
    ASSERT_NOT_NULL(reg);

    cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main", NULL, reg,
                                       imp_names, imp_qns, 2, NULL, &out);

    int svc_idx = find_resolved_arr_confident(&out, "callSvc", "Svc.Ping");
    if (svc_idx < 0) {
        printf("  cross-registry diagnostics (%d records):\n", out.count);
        for (int i = 0; i < out.count; i++) {
            const CBMResolvedCall *rc = &out.items[i];
            printf("    %s -> %s [%s %.2f]\n", rc->caller_qn ? rc->caller_qn : "(null)",
                   rc->callee_qn ? rc->callee_qn : "(null)",
                   rc->strategy ? rc->strategy : "(null)", rc->confidence);
        }
    }
    ASSERT_GTE(svc_idx, 0);
    ASSERT_STR_EQ(out.items[svc_idx].callee_qn, "myapp/svc.Svc.Ping");
    ASSERT_STR_EQ(out.items[svc_idx].strategy, "lsp_type_dispatch");
    ASSERT_TRUE(out.items[svc_idx].confidence >= 0.9f);

    int pb_idx = find_resolved_arr(&out, "callPb", "Client.Ping");
    ASSERT_GTE(pb_idx, 0);
    ASSERT_STR_EQ(out.items[pb_idx].callee_qn, "myapp/pb.Client.Ping");
    ASSERT_STR_EQ(out.items[pb_idx].strategy, "lsp_interface_dispatch");
    ASSERT_TRUE(out.items[pb_idx].confidence == 0.0f);
    ASSERT_STR_EQ(out.items[pb_idx].reason, "dynamic_callable_target_unknown");

    cbm_arena_destroy(&arena);
    PASS();
}

/* #2033: an identity alias declared in another file of the same package.
 * `type FeatureSet = bitmap` lives in one file, `bitmap.Set` in a second, the
 * call `reqs.Set` in a third, so none of it is in the calling file's AST and
 * only the defs can carry the alias. A defined type (`type Defined bitmap`)
 * must not inherit bitmap's methods. The decoy `other.Set` keeps a name-only
 * match from passing. Both cross-file registries are checked: the per-file
 * one and the prebuilt one shared by the parallel resolve. */
static CBMLSPDef go_crossfile_alias_defs[] = {
    {.qualified_name = "test.main.bitmap",
     .short_name = "bitmap",
     .label = "Class",
     .def_module_qn = "test.main"},
    {.qualified_name = "test.main.bitmap.Set",
     .short_name = "Set",
     .label = "Method",
     .def_module_qn = "test.main",
     .receiver_type = "test.main.bitmap"},
    {.qualified_name = "test.main.FeatureSet",
     .short_name = "FeatureSet",
     .label = "Type",
     .def_module_qn = "test.main",
     .alias_target = "bitmap"},
    {.qualified_name = "test.main.Defined",
     .short_name = "Defined",
     .label = "Class",
     .def_module_qn = "test.main",
     .go_underlying_type = "bitmap"},
    {.qualified_name = "test.main.Framework",
     .short_name = "Framework",
     .label = "Struct",
     .def_module_qn = "test.main"},
    {.qualified_name = "test.main.Framework.NewFeatureSet",
     .short_name = "NewFeatureSet",
     .label = "Method",
     .def_module_qn = "test.main",
     .receiver_type = "test.main.Framework",
     .return_types = "FeatureSet"},
    {.qualified_name = "test.main.Framework.NewDefined",
     .short_name = "NewDefined",
     .label = "Method",
     .def_module_qn = "test.main",
     .receiver_type = "test.main.Framework",
     .return_types = "Defined"},
    {.qualified_name = "test.main.other",
     .short_name = "other",
     .label = "Struct",
     .def_module_qn = "test.main"},
    {.qualified_name = "test.main.other.Set",
     .short_name = "Set",
     .label = "Method",
     .def_module_qn = "test.main",
     .receiver_type = "test.main.other"},
};

static const char *go_crossfile_alias_source = "package main\n\n"
                                               "func useAlias(f *Framework) {\n"
                                               "\treqs := f.NewFeatureSet()\n"
                                               "\treqs.Set(3)\n}\n\n"
                                               "func useDefined(f *Framework) {\n"
                                               "\td := f.NewDefined()\n"
                                               "\td.Set(3)\n}\n";

static int go_crossfile_alias_check(const CBMResolvedCallArray *out) {
    int idx = find_resolved_arr_confident(out, "useAlias", ".Set");
    if (idx < 0 || strcmp(out->items[idx].callee_qn, "test.main.bitmap.Set") != 0) {
        printf("  resolved calls (%d):\n", out->count);
        for (int i = 0; i < out->count; i++) {
            const CBMResolvedCall *rc = &out->items[i];
            printf("    %s -> %s [%s %.2f]\n", rc->caller_qn ? rc->caller_qn : "(null)",
                   rc->callee_qn ? rc->callee_qn : "(null)", rc->strategy ? rc->strategy : "(null)",
                   rc->confidence);
        }
    }
    ASSERT_GTE(idx, 0);
    ASSERT_STR_EQ(out->items[idx].callee_qn, "test.main.bitmap.Set");
    /* Reached through alias_of, so the emitter reports it the way it reports
     * a same-file alias today (lsp_embed_dispatch): typed, not a name guess. */
    ASSERT_TRUE(strncmp(out->items[idx].strategy, "lsp_", 4) == 0);
    ASSERT_TRUE(strcmp(out->items[idx].strategy, "lsp_unresolved") != 0);
    ASSERT_TRUE(out->items[idx].confidence >= 0.9f);
    /* A defined type has its own (empty) method set. */
    ASSERT_EQ(find_resolved_arr_confident(out, "useDefined", "bitmap.Set"), -1);
    return 0;
}

TEST(golsp_crossfile_type_alias_method) {
    int n = (int)(sizeof(go_crossfile_alias_defs) / sizeof(go_crossfile_alias_defs[0]));
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, go_crossfile_alias_source, (int)strlen(go_crossfile_alias_source),
                         "test.main", NULL, go_crossfile_alias_defs, n, NULL, NULL, 0, NULL, &out);
    if (go_crossfile_alias_check(&out) != 0) {
        cbm_arena_destroy(&arena);
        return 1;
    }

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_type_alias_method_prebuilt) {
    int n = (int)(sizeof(go_crossfile_alias_defs) / sizeof(go_crossfile_alias_defs[0]));
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, go_crossfile_alias_defs, n);
    ASSERT_NOT_NULL(reg);
    cbm_run_go_lsp_cross_with_registry(&arena, go_crossfile_alias_source,
                                       (int)strlen(go_crossfile_alias_source), "test.main", NULL,
                                       reg, NULL, NULL, 0, NULL, &out);
    if (go_crossfile_alias_check(&out) != 0) {
        cbm_arena_destroy(&arena);
        return 1;
    }

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_crossfile_local_interface_single_impl) {
    const char *source =
        "package main\n\n"
        "import \"myapp/svc\"\n\n"
        "func process(s svc.Store) {\n\ts.Get(\"key\")\n\ts.Put(\"key\", \"val\")\n}\n";

    CBMLSPDef defs[] = {
        {.qualified_name = "test.main.process",
         .short_name = "process",
         .label = "Function",
         .def_module_qn = "test.main"},
        {.qualified_name = "myapp/svc.Store",
         .short_name = "Store",
         .label = "Interface",
         .def_module_qn = "myapp/svc",
         .is_interface = true,
         .method_names_str = "Get|Put"},
        {.qualified_name = "myapp/svc.RedisStore",
         .short_name = "RedisStore",
         .label = "Class",
         .def_module_qn = "myapp/svc"},
        {.qualified_name = "myapp/svc.RedisStore.Get",
         .short_name = "Get",
         .label = "Method",
         .def_module_qn = "myapp/svc",
         .receiver_type = "myapp/svc.RedisStore"},
        {.qualified_name = "myapp/svc.RedisStore.Put",
         .short_name = "Put",
         .label = "Method",
         .def_module_qn = "myapp/svc",
         .receiver_type = "myapp/svc.RedisStore"},
    };
    const char *imp_names[] = {"svc"};
    const char *imp_qns[] = {"myapp/svc"};

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};

    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL, defs, 5, imp_names,
                         imp_qns, 1, NULL, &out);

    int idxGet = find_resolved_arr(&out, "process", "Get");
    ASSERT_GTE(idxGet, 0);
    ASSERT_STR_EQ(out.items[idxGet].strategy, "lsp_interface_dispatch");
    ASSERT_STR_EQ(out.items[idxGet].callee_qn, "myapp/svc.Store.Get");
    ASSERT_TRUE(out.items[idxGet].confidence == 0.0f);
    ASSERT_STR_EQ(out.items[idxGet].reason, "dynamic_callable_target_unknown");

    int idxPut = find_resolved_arr(&out, "process", "Put");
    ASSERT_GTE(idxPut, 0);
    ASSERT_STR_EQ(out.items[idxPut].strategy, "lsp_interface_dispatch");
    ASSERT_STR_EQ(out.items[idxPut].callee_qn, "myapp/svc.Store.Put");
    ASSERT_TRUE(out.items[idxPut].confidence == 0.0f);
    ASSERT_STR_EQ(out.items[idxPut].reason, "dynamic_callable_target_unknown");

    cbm_arena_destroy(&arena);
    PASS();
}

/* ── Go init(): per-file caller QN (#1910) ──────────────────────── */

/* Every init() of a package is its own node, pkg.init#<file>:<N>
 * (cbm_go_init_qn). The LSP's enclosing-function QN must be exactly that QN:
 * the pipeline joins LSP rows to textual calls by caller QN, so a flat
 * pkg.init loses every LSP resolution inside an init body. Two inits in one
 * file pin the ordinal; the method name exists on both types, so only the
 * typed receiver tells the targets apart. */
TEST(golsp_init_caller_qn_matches_def) {
    const char *source = "package main\n\n"
                         "type Codec struct{}\n\n"
                         "func (c *Codec) register() {}\n\n"
                         "type Store struct{}\n\n"
                         "func (s *Store) register() {}\n\n"
                         "func init() {\n\tc := &Codec{}\n\tc.register()\n}\n\n"
                         "func init() {\n\ts := &Store{}\n\ts.register()\n}\n";
    CBMFileResult *r = extract_go(source);
    ASSERT_NOT_NULL(r);
    const char *init1 = NULL;
    const char *init2 = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, "init") == 0) {
            if (!init1) {
                init1 = d->qualified_name;
            } else {
                init2 = d->qualified_name;
            }
        }
    }
    ASSERT_NOT_NULL(init1);
    ASSERT_NOT_NULL(init2);
    ASSERT_NOT_NULL(strstr(init1, ".init#main.go:1"));
    ASSERT_NOT_NULL(strstr(init2, ".init#main.go:2"));

    int a = require_resolved(r, "init", "Codec.register");
    ASSERT_GTE(a, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[a].caller_qn, init1);
    int b = require_resolved(r, "init", "Store.register");
    ASSERT_GTE(b, 0);
    ASSERT_STR_EQ(r->resolved_calls.items[b].caller_qn, init2);

    /* The join itself: each textual register() call (raw callee text
     * "c.register" / "s.register") finds its own init's row. */
    int joined = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (!c->callee_name || !strstr(c->callee_name, ".register")) {
            continue;
        }
        const CBMResolvedCall *rc = cbm_pipeline_find_lsp_resolution(&r->resolved_calls, c, false);
        ASSERT_NOT_NULL(rc);
        ASSERT_STR_EQ(rc->caller_qn, c->enclosing_func_qn);
        ASSERT_NOT_NULL(
            strstr(rc->callee_qn, strcmp(c->enclosing_func_qn, init1) == 0 ? "Codec" : "Store"));
        joined++;
    }
    ASSERT_EQ(joined, 2);
    cbm_free_result(r);
    PASS();
}

/* Cross-file twin: both cross entry points (per-file defs, and the shared
 * Tier-2 registry the pipeline uses) name the init caller from rel_path. */
TEST(golsp_crossfile_init_caller_qn_per_file) {
    const char *source = "package reg\n\n"
                         "func init() {\n\tc := NewCodec()\n\tc.Register()\n}\n\n"
                         "func init() {\n\ts := NewStore()\n\ts.Register()\n}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.reg.NewCodec",
         .short_name = "NewCodec",
         .label = "Function",
         .def_module_qn = "test.reg",
         .return_types = "*Codec"},
        {.qualified_name = "test.reg.Codec",
         .short_name = "Codec",
         .label = "Class",
         .def_module_qn = "test.reg"},
        {.qualified_name = "test.reg.Codec.Register",
         .short_name = "Register",
         .label = "Method",
         .def_module_qn = "test.reg",
         .receiver_type = "test.reg.Codec"},
        {.qualified_name = "test.reg.NewStore",
         .short_name = "NewStore",
         .label = "Function",
         .def_module_qn = "test.reg",
         .return_types = "*Store"},
        {.qualified_name = "test.reg.Store",
         .short_name = "Store",
         .label = "Class",
         .def_module_qn = "test.reg"},
        {.qualified_name = "test.reg.Store.Register",
         .short_name = "Register",
         .label = "Method",
         .def_module_qn = "test.reg",
         .receiver_type = "test.reg.Store"},
    };

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMResolvedCallArray out = {0};
    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.reg", "reg/b.go", defs, 6, NULL,
                         NULL, 0, NULL, &out);
    int c1 = find_resolved_arr_confident(&out, "init", "Codec.Register");
    ASSERT_GTE(c1, 0);
    ASSERT_STR_EQ(out.items[c1].caller_qn, "test.reg.init#b.go:1");
    int s1 = find_resolved_arr_confident(&out, "init", "Store.Register");
    ASSERT_GTE(s1, 0);
    ASSERT_STR_EQ(out.items[s1].caller_qn, "test.reg.init#b.go:2");

    CBMResolvedCallArray shared_out = {0};
    CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 6);
    ASSERT_NOT_NULL(reg);
    cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.reg", "reg/b.go",
                                       reg, NULL, NULL, 0, NULL, &shared_out);
    int c2 = find_resolved_arr_confident(&shared_out, "init", "Codec.Register");
    ASSERT_GTE(c2, 0);
    ASSERT_STR_EQ(shared_out.items[c2].caller_qn, "test.reg.init#b.go:1");
    int s2 = find_resolved_arr_confident(&shared_out, "init", "Store.Register");
    ASSERT_GTE(s2, 0);
    ASSERT_STR_EQ(shared_out.items[s2].caller_qn, "test.reg.init#b.go:2");

    cbm_arena_destroy(&arena);
    PASS();
}

/* -- Issue #2032: local variable shadows imported package name -- */

static int count_resolved_arr_confident(const CBMResolvedCallArray *arr, const char *callerSub,
                                        const char *calleeSub) {
    int n = 0;
    for (int i = 0; i < arr->count; i++) {
        const CBMResolvedCall *rc = &arr->items[i];
        if (rc->confidence > 0 && rc->caller_qn && strstr(rc->caller_qn, callerSub) &&
            rc->callee_qn && strstr(rc->callee_qn, calleeSub)) {
            n++;
        }
    }
    return n;
}

static CBMLSPDef go_shadow_import_defs[] = {
    {.qualified_name = "fx/pkg/metav1.Object",
     .short_name = "Object",
     .label = "Interface",
     .def_module_qn = "fx/pkg/metav1",
     .is_interface = true,
     .method_names_str = "SetNamespace",
     .lang = CBM_LANG_GO},
    {.qualified_name = "fx/pkg/metav1.Object.SetNamespace",
     .short_name = "SetNamespace",
     .label = "Method",
     .def_module_qn = "fx/pkg/metav1",
     .receiver_type = "fx/pkg/metav1.Object",
     .lang = CBM_LANG_GO},
    {.qualified_name = "fx/pkg/meta.Accessor",
     .short_name = "Accessor",
     .label = "Function",
     .def_module_qn = "fx/pkg/meta",
     .return_types = "metav1.Object|error",
     .type_scope = "metav1.Object=fx/pkg/metav1.Object",
     .lang = CBM_LANG_GO},
    {.qualified_name = "fx/pkg/metav1.Concrete",
     .short_name = "Concrete",
     .label = "Struct",
     .def_module_qn = "fx/pkg/metav1",
     .lang = CBM_LANG_GO},
    {.qualified_name = "fx/pkg/metav1.Concrete.SetNamespace",
     .short_name = "SetNamespace",
     .label = "Method",
     .def_module_qn = "fx/pkg/metav1",
     .receiver_type = "fx/pkg/metav1.Concrete",
     .lang = CBM_LANG_GO},
    {.qualified_name = "fx/pkg/meta.ConcreteAccessor",
     .short_name = "ConcreteAccessor",
     .label = "Function",
     .def_module_qn = "fx/pkg/meta",
     .return_types = "*metav1.Concrete|error",
     .type_scope = "metav1.Concrete=fx/pkg/metav1.Concrete",
     .lang = CBM_LANG_GO},
    {.qualified_name = "fx/pkg/meta.Other",
     .short_name = "Other",
     .label = "Function",
     .def_module_qn = "fx/pkg/meta",
     .lang = CBM_LANG_GO},
    {.qualified_name = "fx/pkg/meta.Helper",
     .short_name = "Helper",
     .label = "Function",
     .def_module_qn = "fx/pkg/meta",
     .lang = CBM_LANG_GO},
    {.qualified_name = "fx/pkg/meta.Items",
     .short_name = "Items",
     .label = "Function",
     .def_module_qn = "fx/pkg/meta",
     .return_types = "[]metav1.Object",
     .type_scope = "metav1.Object=fx/pkg/metav1.Object",
     .lang = CBM_LANG_GO},
    /* Decoy same-name interface method in pkg/meta (Kubernetes MetadataAccessor shape). */
    {.qualified_name = "fx/pkg/meta.MetadataAccessor",
     .short_name = "MetadataAccessor",
     .label = "Interface",
     .def_module_qn = "fx/pkg/meta",
     .is_interface = true,
     .method_names_str = "SetNamespace",
     .lang = CBM_LANG_GO},
    {.qualified_name = "fx/pkg/meta.MetadataAccessor.SetNamespace",
     .short_name = "SetNamespace",
     .label = "Method",
     .def_module_qn = "fx/pkg/meta",
     .receiver_type = "fx/pkg/meta.MetadataAccessor",
     .lang = CBM_LANG_GO},
    /* Decoy package-level function in imported pkg (for local-struct shadow check). */
    {.qualified_name = "fx/pkg/pkg.Do",
     .short_name = "Do",
     .label = "Function",
     .def_module_qn = "fx/pkg/pkg",
     .lang = CBM_LANG_GO},
    {.qualified_name = "test.main.Other",
     .short_name = "Other",
     .label = "Struct",
     .def_module_qn = "test.main",
     .lang = CBM_LANG_GO},
    {.qualified_name = "test.main.Other.Do",
     .short_name = "Do",
     .label = "Method",
     .def_module_qn = "test.main",
     .receiver_type = "test.main.Other",
     .lang = CBM_LANG_GO},
};

static int go_shadow_interface_dispatch_check(const CBMResolvedCallArray *out, const char *caller) {
    const char *target = "fx/pkg/metav1.Object.SetNamespace";
    int index = find_resolved_arr(out, caller, target);
    ASSERT_GTE(index, 0);
    const CBMResolvedCall *row = &out->items[index];
    ASSERT_STR_EQ(row->callee_qn, target);
    ASSERT_STR_EQ(row->strategy, "lsp_interface_dispatch");
    ASSERT_STR_EQ(row->reason, "dynamic_callable_target_unknown");
    ASSERT_EQ(row->kind, CBM_RESOLVED_INVOCATION);
    ASSERT_TRUE(row->confidence == 0.0f);
    ASSERT_EQ(find_resolved_arr(out, caller, "MetadataAccessor.SetNamespace"), -1);
    ASSERT_EQ(find_resolved_arr_confident(out, caller, ".SetNamespace"), -1);
    return 0;
}

static int go_shadow_import_check(const CBMResolvedCallArray *out) {
    /* Positive 1: meta, err := meta.Accessor(obj); meta.SetNamespace("ns") */
    int acc = find_resolved_arr_confident(out, "setObjectMeta", "fx/pkg/meta.Accessor");
    ASSERT_GTE(acc, 0);
    ASSERT_STR_EQ(out->items[acc].strategy, "lsp_direct");
    ASSERT_EQ(go_shadow_interface_dispatch_check(out, "setObjectMeta"), 0);

    /* Positive 2: if meta, err := meta.Accessor(obj); err == nil { meta.SetNamespace("ns") };
     * meta.Other() */
    int if_acc = find_resolved_arr_confident(out, "ifInitShadow", "fx/pkg/meta.Accessor");
    ASSERT_GTE(if_acc, 0);
    ASSERT_STR_EQ(out->items[if_acc].strategy, "lsp_direct");
    ASSERT_EQ(count_resolved_arr_confident(out, "ifInitShadow", "fx/pkg/meta.Accessor"), 1);
    ASSERT_EQ(go_shadow_interface_dispatch_check(out, "ifInitShadow"), 0);
    int after_other = find_resolved_arr_confident(out, "ifInitShadow", "fx/pkg/meta.Other");
    ASSERT_GTE(after_other, 0);
    ASSERT_STR_EQ(out->items[after_other].strategy, "lsp_direct");

    /* Positive 3a: multi-return reassignment '=' unpacking tuple into `var meta any` */
    int re_acc = find_resolved_arr_confident(out, "reassignTuple", "fx/pkg/meta.Accessor");
    ASSERT_GTE(re_acc, 0);
    ASSERT_EQ(go_shadow_interface_dispatch_check(out, "reassignTuple"), 0);

    /* The interface method value leaves its runtime implementation unknown. */
    int cb_acc = find_resolved_arr_confident(out, "callableRef", "fx/pkg/meta.Accessor");
    ASSERT_GTE(cb_acc, 0);
    int cb_fn = find_resolved_arr(out, "callableRef", "fn");
    ASSERT_GTE(cb_fn, 0);
    ASSERT_STR_EQ(out->items[cb_fn].callee_qn, "fn");
    ASSERT_STR_EQ(out->items[cb_fn].strategy, "lsp_unresolved");
    ASSERT_STR_EQ(out->items[cb_fn].reason, "lexical_value_not_exact_callable");
    ASSERT_TRUE(out->items[cb_fn].confidence == 0.0f);
    ASSERT_EQ(find_resolved_arr_confident(out, "callableRef", ".SetNamespace"), -1);

    /* A concrete method value retains its exact target through the same shadow. */
    ASSERT_GTE(find_resolved_arr_confident(out, "concreteRef", "fx/pkg/meta.ConcreteAccessor"), 0);
    int concrete_fn =
        find_resolved_arr_confident(out, "concreteRef", "fx/pkg/metav1.Concrete.SetNamespace");
    ASSERT_GTE(concrete_fn, 0);
    ASSERT_STR_EQ(out->items[concrete_fn].callee_qn, "fx/pkg/metav1.Concrete.SetNamespace");
    ASSERT_STR_EQ(out->items[concrete_fn].strategy, "lsp_callable_alias");
    ASSERT_EQ(out->items[concrete_fn].kind, CBM_RESOLVED_INVOCATION);
    ASSERT_EQ(find_resolved_arr(out, "concreteRef", "MetadataAccessor.SetNamespace"), -1);

    /* Positive 3c: local struct shadowing imported package with same-name package func decoy */
    int st_do = find_resolved_arr_confident(out, "structShadow", "test.main.Other.Do");
    ASSERT_GTE(st_do, 0);
    ASSERT_STR_EQ(out->items[st_do].strategy, "lsp_type_dispatch");
    ASSERT_EQ(find_resolved_arr_confident(out, "structShadow", "fx/pkg/pkg.Do"), -1);

    /* Positive 4: for-range and switch-init shadowing + scope restoration */
    ASSERT_GTE(find_resolved_arr_confident(out, "rangeShadow", "fx/pkg/meta.Items"), 0);
    ASSERT_EQ(go_shadow_interface_dispatch_check(out, "rangeShadow"), 0);
    ASSERT_GTE(find_resolved_arr_confident(out, "rangeShadow", "fx/pkg/meta.Other"), 0);
    ASSERT_GTE(find_resolved_arr_confident(out, "switchShadow", "fx/pkg/meta.Accessor"), 0);
    ASSERT_EQ(go_shadow_interface_dispatch_check(out, "switchShadow"), 0);
    ASSERT_GTE(find_resolved_arr_confident(out, "switchShadow", "fx/pkg/meta.Other"), 0);
    ASSERT_GTE(find_resolved_arr_confident(out, "typeSwitchShadow", "fx/pkg/meta.Accessor"), 0);
    ASSERT_EQ(go_shadow_interface_dispatch_check(out, "typeSwitchShadow"), 0);
    ASSERT_GTE(find_resolved_arr_confident(out, "typeSwitchShadow", "fx/pkg/meta.Other"), 0);

    /* Negative: local of untyped `any` shadowing import must NOT bind to package func */
    ASSERT_EQ(find_resolved_arr_confident(out, "unknownShadow", "fx/pkg/meta.Helper"), -1);

    /* Negative/control: sibling function without local meta resolves package meta cleanly */
    int ctrl_acc = find_resolved_arr_confident(out, "usePackageMeta", "fx/pkg/meta.Accessor");
    ASSERT_GTE(ctrl_acc, 0);
    ASSERT_STR_EQ(out->items[ctrl_acc].strategy, "lsp_direct");
    int ctrl_help = find_resolved_arr_confident(out, "usePackageMeta", "fx/pkg/meta.Helper");
    ASSERT_GTE(ctrl_help, 0);
    ASSERT_STR_EQ(out->items[ctrl_help].strategy, "lsp_direct");
    return 0;
}

TEST(golsp_local_shadows_import) {
    const char *source = "package main\n\n"
                         "import (\n"
                         "\t\"fx/pkg/meta\"\n"
                         "\tapimeta \"fx/pkg/meta\"\n"
                         "\t\"fx/pkg/metav1\"\n"
                         "\t\"fx/pkg/pkg\"\n"
                         ")\n\n"
                         "type Other struct{}\n"
                         "func (o *Other) Do() {}\n\n"
                         "func setObjectMeta(obj any) {\n"
                         "\tmeta, err := meta.Accessor(obj)\n"
                         "\t_ = err\n"
                         "\tmeta.SetNamespace(\"ns\")\n"
                         "}\n\n"
                         "func ifInitShadow(obj any) {\n"
                         "\tif meta, err := meta.Accessor(obj); err == nil {\n"
                         "\t\tmeta.SetNamespace(\"ns\")\n"
                         "\t}\n"
                         "\tmeta.Other()\n"
                         "}\n\n"
                         "func reassignTuple(obj any) {\n"
                         "\tvar meta any\n"
                         "\tvar err error\n"
                         "\tmeta, err = apimeta.Accessor(obj)\n"
                         "\t_ = err\n"
                         "\tmeta.SetNamespace(\"ns\")\n"
                         "}\n\n"
                         "func callableRef(obj any) {\n"
                         "\tmeta, err := meta.Accessor(obj)\n"
                         "\t_ = err\n"
                         "\tfn := meta.SetNamespace\n"
                         "\tfn(\"ns\")\n"
                         "}\n\n"
                         "func concreteRef(obj any) {\n"
                         "\tmeta, err := meta.ConcreteAccessor(obj)\n"
                         "\t_ = err\n"
                         "\tfn := meta.SetNamespace\n"
                         "\tfn(\"ns\")\n"
                         "}\n\n"
                         "func structShadow() {\n"
                         "\tpkg := &Other{}\n"
                         "\tpkg.Do()\n"
                         "}\n\n"
                         "func rangeShadow() {\n"
                         "\tfor _, meta := range meta.Items() {\n"
                         "\t\tmeta.SetNamespace(\"ns\")\n"
                         "\t}\n"
                         "\tmeta.Other()\n"
                         "}\n\n"
                         "func switchShadow(obj any) {\n"
                         "\tswitch meta, err := meta.Accessor(obj); err == nil {\n"
                         "\tcase true:\n"
                         "\t\tmeta.SetNamespace(\"ns\")\n"
                         "\t}\n"
                         "\tmeta.Other()\n"
                         "}\n\n"
                         "func typeSwitchShadow(obj any) {\n"
                         "\tswitch meta, err := meta.Accessor(obj); v := meta.(type) {\n"
                         "\tcase metav1.Object:\n"
                         "\t\t_ = err\n"
                         "\t\tv.SetNamespace(\"ns\")\n"
                         "\t}\n"
                         "\tmeta.Other()\n"
                         "}\n\n"
                         "func unknownShadow(meta any) {\n"
                         "\tmeta.Helper()\n"
                         "}\n\n"
                         "func usePackageMeta(obj any) {\n"
                         "\t_, _ = meta.Accessor(obj)\n"
                         "\tmeta.Helper()\n"
                         "}\n";

    const char *imp_names[] = {"meta", "apimeta", "metav1", "pkg"};
    const char *imp_qns[] = {"fx/pkg/meta", "fx/pkg/meta", "fx/pkg/metav1", "fx/pkg/pkg"};
    int def_count = (int)(sizeof(go_shadow_import_defs) / sizeof(go_shadow_import_defs[0]));

    CBMArena arena;
    cbm_arena_init(&arena);

    CBMResolvedCallArray out = {0};
    cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test.main", NULL,
                         go_shadow_import_defs, def_count, imp_names, imp_qns, 4, NULL, &out);
    if (go_shadow_import_check(&out) != 0) {
        cbm_arena_destroy(&arena);
        return 1;
    }

    CBMResolvedCallArray prebuilt_out = {0};
    CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, go_shadow_import_defs, def_count);
    ASSERT_NOT_NULL(reg);
    cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test.main", NULL, reg,
                                       imp_names, imp_qns, 4, NULL, &prebuilt_out);
    if (go_shadow_import_check(&prebuilt_out) != 0) {
        cbm_arena_destroy(&arena);
        return 1;
    }

    /* Fast cross-file resolver must NOT bind an unknown_receiver_type entry
     * (emitted when a local shadows an import whose type requires cross-file
     * inference) to the shadowed package's decoy function. */
    CBMFileResult fast_res = {0};
    cbm_arena_init(&fast_res.arena);
    fast_res.module_qn = "test.main";
    CBMResolvedCall unresolved_shadow = {0};
    unresolved_shadow.caller_qn = "test.main.structShadow";
    unresolved_shadow.callee_qn = "pkg.Do";
    unresolved_shadow.strategy = "lsp_unresolved";
    unresolved_shadow.confidence = 0.0f;
    unresolved_shadow.reason = "unknown_receiver_type";
    unresolved_shadow.kind = CBM_RESOLVED_INVOCATION;
    cbm_resolvedcall_push(&fast_res.resolved_calls, &fast_res.arena, unresolved_shadow);
    cbm_go_fast_resolve_qualified_calls(&fast_res, reg, imp_names, imp_qns, 4);
    ASSERT_EQ(
        find_resolved_arr_confident(&fast_res.resolved_calls, "structShadow", "fx/pkg/pkg.Do"), -1);
    cbm_arena_destroy(&fast_res.arena);

    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_compiler_templates_keep_member_instances_and_readonly_registry) {
    const char *source =
        "package main\n"
        "import l \"example.org/left\"\n"
        "import r \"example.org/right\"\n"
        "import m \"example.org/model\"\n"
        "func inspect(fn m.Callback[l.Worker], table m.Table[r.Worker], p m.Pinger[l.Worker]) {\n"
        "  fn().Ping()\n"
        "  table[0].Ping()\n"
        "  var typed m.Box[l.Worker, r.Worker]\n"
        "  typed.Second.Ping()\n"
        "  literal := m.Box[r.Worker, l.Worker]{}\n"
        "  literal.First.Ping()\n"
        "  pointer := new(m.Box[l.Worker, r.Worker])\n"
        "  pointer.Second.Ping()\n"
        "  items := make([]m.Box[l.Worker, r.Worker], 1)\n"
        "  items[0].Second.Ping()\n"
        "  var invalid m.Table[l.Worker, r.Worker]\n"
        "  invalid[0].Ping()\n"
        "  var shortBox m.Box[l.Worker]\n"
        "  shortBox.First.Ping()\n"
        "  shortBox.GetSecond()\n"
        "  invalidMethod := shortBox.GetSecond\n"
        "  invalidMethod()\n"
        "  var longBox m.Box[l.Worker, r.Worker, l.Worker]\n"
        "  longBox.Second.Ping()\n"
        "  var invalidInterface m.Pinger[l.Worker, r.Worker]\n"
        "  invalidInterface.Ping()\n"
        "  invalidInterface.Next().Ping()\n"
        "  p.Next().Ping()\n"
        "  var anonymous struct { m.Box[l.Worker, r.Worker] }\n"
        "  anonymous.GetSecond().Ping()\n"
        "  var alias m.ConcreteAlias\n"
        "  alias.GetSecond().Ping()\n"
        "  aliasMethod := alias.GetSecond\n"
        "  aliasMethod().Ping()\n"
        "  var defined m.ConcreteDefined\n"
        "  defined.GetSecond()\n"
        "  Instantiate[l.Worker, r.Worker]().Second.Ping()\n"
        "  Fixed[l.Worker]().Ping()\n"
        "  explicitFirst, explicitFixed := Mixed[l.Worker](l.Worker{})\n"
        "  explicitFirst.Ping()\n"
        "  explicitFixed.Ping()\n"
        "  importedFirst, importedFixed := l.Mixed[l.Worker](l.Worker{})\n"
        "  importedFirst.Ping()\n"
        "  importedFixed.Ping()\n"
        "  converted := []l.Worker([]l.Worker{})\n"
        "  converted[0].Ping()\n"
        "  implicitFirst, implicitFixed := Mixed(l.Worker{})\n"
        "  implicitFirst.Ping()\n"
        "  implicitFixed.Ping()\n"
        "  Mapped(l.Worker{})[l.Worker{}].Ping()\n"
        "  Left().First.Ping()\n"
        "  Left().Second.Ping()\n"
        "  Right().First.Ping()\n"
        "  Left().Fixed.Ping()\n"
        "  Left().GetSecond().Ping()\n"
        "  Alias().First.Ping()\n"
        "  Left().Invoke().Ping()\n"
        "  Embedded().GetSecond().Ping()\n"
        "  Diamond().GetSecond()\n"
        "  Pinger().Ping()\n"
        "  method := Left().GetSecond\n"
        "  method().Ping()\n"
        "  callback := Pinger().Ping\n"
        "  callback()\n"
        "}\n";
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry registry;
    cbm_registry_init(&registry, &arena);
    const char *concrete_qns[] = {
        "test.left.Worker", "test.right.Worker", "test.other.Alpha", "test.model.Alpha"};
    const char *ping_qns[] = {
        "test.left.Worker.Ping", "test.right.Worker.Ping", "test.other.Alpha.Ping",
        "test.model.Alpha.Ping"};
    const CBMType *concrete[4];
    const CBMType *plain_function = cbm_type_func(&arena, NULL, NULL, NULL);
    const char *ping_names[] = {"Ping", "Next", NULL};
    for (int i = 0; i < 4; i++) {
        concrete[i] = cbm_type_named(&arena, concrete_qns[i]);
        cbm_registry_add_type(&registry, (CBMRegisteredType){
            .qualified_name = concrete_qns[i], .short_name = i < 2 ? "Worker" : "Alpha"});
        cbm_registry_add_func(&registry, (CBMRegisteredFunc){
            .qualified_name = ping_qns[i], .receiver_type = concrete_qns[i],
            .short_name = "Ping", .signature = plain_function});
    }
    const char *params[] = {"Zulu", "Alpha", NULL};
    const CBMType *zulu = cbm_type_type_param(&arena, "Zulu");
    const CBMType *alpha = cbm_type_type_param(&arena, "Alpha");
    const CBMType *shape_returns[] = {zulu, NULL};
    const CBMType *function_shape = cbm_type_func(&arena, NULL, NULL, shape_returns);
    const char *field_names[] = {"Second", "First", "Fixed", "Invoke", NULL};
    const CBMType *field_types[] = {alpha, zulu, concrete[2], function_shape, NULL};
    cbm_registry_add_type(&registry, (CBMRegisteredType){
        .qualified_name = "test.model.Box", .short_name = "Box", .field_names = field_names,
        .field_types = field_types, .type_param_names = params});
    /* Receiver parameters may be renamed independently of the declaration. */
    const char *receiver_params[] = {"X", "Y", NULL};
    const CBMType *method_returns[] = {cbm_type_type_param(&arena, "Y"), NULL};
    const CBMType *method_signature = cbm_type_func(&arena, NULL, NULL, method_returns);
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.model.Box.GetSecond", .receiver_type = "test.model.Box",
        .short_name = "GetSecond", .signature = method_signature,
        .type_param_names = receiver_params});
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.model.Box.Reset", .receiver_type = "test.model.Box",
        .short_name = "Reset", .signature = plain_function});
    const CBMType *generic_args[] = {zulu, alpha, NULL};
    const CBMType *generic_box = cbm_type_template(&arena, "test.model.Box", generic_args, 2);
    const CBMType *generic_returns[] = {generic_box, NULL};
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.Instantiate", .short_name = "Instantiate",
        .type_param_names = params,
        .signature = cbm_type_func(&arena, NULL, NULL, generic_returns)});
    const char *single_params[] = {"Alpha", NULL};
    const CBMType *argument_types[] = {alpha, NULL};
    const CBMType *fixed_returns[] = {concrete[2], NULL};
    const CBMType *mixed_returns[] = {alpha, concrete[2], NULL};
    const CBMType *mapped_returns[] = {cbm_type_map(&arena, alpha, concrete[2]), NULL};
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.Fixed", .short_name = "Fixed",
        .type_param_names = single_params,
        .signature = cbm_type_func(&arena, NULL, NULL, fixed_returns)});
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.Mixed", .short_name = "Mixed",
        .type_param_names = single_params,
        .signature = cbm_type_func(&arena, NULL, argument_types, mixed_returns)});
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.left.Mixed", .short_name = "Mixed",
        .type_param_names = single_params,
        .signature = cbm_type_func(&arena, NULL, argument_types, mixed_returns)});
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.Mapped", .short_name = "Mapped",
        .type_param_names = single_params,
        .signature = cbm_type_func(&arena, NULL, argument_types, mapped_returns)});
    const char *embed_fields[] = {"Box", NULL};
    const char *embed_qns[] = {"test.model.Box", NULL};
    const CBMType *embed_types[] = {generic_box, NULL};
    const char *wrapper_qns[] = {"test.model.One", "test.model.Two"};
    for (int i = 0; i < 2; i++) {
        cbm_registry_add_type(&registry, (CBMRegisteredType){
            .qualified_name = wrapper_qns[i], .short_name = i ? "Two" : "One",
            .field_names = embed_fields, .field_types = embed_types,
            .embedded_types = embed_qns, .type_param_names = params});
    }
    const char *diamond_fields[] = {"One", "Two", NULL};
    const char *diamond_qns[] = {"test.model.One", "test.model.Two", NULL};
    const CBMType *diamond_types[] = {
        cbm_type_template(&arena, wrapper_qns[0], generic_args, 2),
        cbm_type_template(&arena, wrapper_qns[1], generic_args, 2), NULL};
    cbm_registry_add_type(&registry, (CBMRegisteredType){
        .qualified_name = "test.model.Diamond", .short_name = "Diamond",
        .field_names = diamond_fields, .field_types = diamond_types,
        .embedded_types = diamond_qns, .type_param_names = params});
    const char *interface_params[] = {"T", NULL};
    const CBMType *shape_returns_single[] = {cbm_type_type_param(&arena, "T"), NULL};
    cbm_registry_add_type(&registry, (CBMRegisteredType){
        .qualified_name = "test.model.Callback", .short_name = "Callback",
        .type_param_names = interface_params,
        .underlying_type = cbm_type_func(&arena, NULL, NULL, shape_returns_single)});
    cbm_registry_add_type(&registry, (CBMRegisteredType){
        .qualified_name = "test.model.Table", .short_name = "Table",
        .type_param_names = interface_params,
        .underlying_type = cbm_type_slice(&arena, shape_returns_single[0])});
    cbm_registry_add_type(&registry, (CBMRegisteredType){
        .qualified_name = "test.model.Pinger", .short_name = "Pinger",
        .method_names = ping_names, .is_interface = true,
        .type_param_names = interface_params});
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.model.Pinger.Ping", .receiver_type = "test.model.Pinger",
        .short_name = "Ping", .signature = plain_function});
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.model.Pinger.Next", .receiver_type = "test.model.Pinger",
        .short_name = "Next",
        .signature = cbm_type_func(&arena, NULL, NULL, shape_returns_single)});
    const CBMType *left_args[] = {concrete[0], concrete[1], NULL};
    const CBMType *right_args[] = {concrete[1], concrete[0], NULL};
    const CBMType *left_box = cbm_type_template(&arena, "test.model.Box", left_args, 2);
    cbm_registry_add_type(&registry, (CBMRegisteredType){
        .qualified_name = "test.model.ConcreteAlias", .short_name = "ConcreteAlias",
        .alias_of = "test.model.Box", .underlying_type = left_box});
    cbm_registry_add_type(&registry, (CBMRegisteredType){
        .qualified_name = "test.model.ConcreteDefined", .short_name = "ConcreteDefined",
        .underlying_type = left_box});
    const CBMType *interface_args[] = {concrete[0], NULL};
    const CBMType *factory_returns[] = {
        cbm_type_pointer(&arena, left_box),
        cbm_type_template(&arena, "test.model.Box", right_args, 2),
        cbm_type_alias(&arena, "test.model.Alias", cbm_type_pointer(&arena, left_box)),
        cbm_type_template(&arena, wrapper_qns[0], left_args, 2),
        cbm_type_template(&arena, "test.model.Diamond", left_args, 2),
        cbm_type_template(&arena, "test.model.Pinger", interface_args, 1)};
    const char *factory_names[] = {"Left", "Right", "Alias", "Embedded", "Diamond", "Pinger"};
    for (int i = 0; i < 6; i++) {
        const CBMType *returns[] = {factory_returns[i], NULL};
        cbm_registry_add_func(&registry, (CBMRegisteredFunc){
            .qualified_name = cbm_arena_sprintf(&arena, "test.%s", factory_names[i]),
            .short_name = factory_names[i],
            .signature = cbm_type_func(&arena, NULL, NULL, returns)});
    }
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "test.callback", .short_name = "callback", .signature = plain_function});
    cbm_registry_finalize(&registry);
    registry.read_only = true;
    CBMTypeRegistry before = registry;
    CBMRegisteredFunc before_funcs[20];
    CBMRegisteredType before_types[13];
    ASSERT_EQ(registry.func_count, 20);
    ASSERT_EQ(registry.type_count, 13);
    memcpy(before_funcs, registry.funcs, sizeof(before_funcs));
    memcpy(before_types, registry.types, sizeof(before_types));
    const struct {
        const char *site, *target, *strategy, *reason;
    } cases[] = {
        {"fn().Ping()", "test.left.Worker.Ping", "lsp_type_dispatch", NULL},
        {"table[0].Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"typed.Second.Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"literal.First.Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"pointer.Second.Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"items[0].Second.Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"invalid[0].Ping()", NULL, "lsp_unresolved", "unknown_receiver_type"},
        {"shortBox.First.Ping()", NULL, "lsp_unresolved", "unknown_receiver_type"},
        {"shortBox.GetSecond()", NULL, "lsp_unresolved", "method_not_found"},
        {"invalidMethod()", NULL, "lsp_unresolved", "lexical_value_not_exact_callable"},
        {"longBox.Second.Ping()", NULL, "lsp_unresolved", "unknown_receiver_type"},
        {"invalidInterface.Ping()", NULL, "lsp_unresolved", "method_not_found"},
        {"invalidInterface.Next().Ping()", NULL, "lsp_unresolved", "unknown_receiver_type"},
        {"p.Next().Ping()", "test.left.Worker.Ping", "lsp_type_dispatch", NULL},
        {"anonymous.GetSecond().Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"anonymous.GetSecond()", "test.model.Box.GetSecond", "lsp_embed_dispatch", NULL},
        {"alias.GetSecond().Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"aliasMethod().Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"aliasMethod()", "test.model.Box.GetSecond", "lsp_callable_alias", NULL},
        {"defined.GetSecond()", NULL, "lsp_unresolved", "method_not_found"},
        {"Instantiate[l.Worker, r.Worker]().Second.Ping()", "test.right.Worker.Ping",
         "lsp_type_dispatch", NULL},
        {"Fixed[l.Worker]().Ping()", "test.other.Alpha.Ping", "lsp_type_dispatch", NULL},
        {"explicitFirst.Ping()", "test.left.Worker.Ping", "lsp_type_dispatch", NULL},
        {"explicitFixed.Ping()", "test.other.Alpha.Ping", "lsp_type_dispatch", NULL},
        {"Mixed[l.Worker](l.Worker{})", "test.Mixed", "lsp_direct", NULL},
        {"l.Mixed[l.Worker](l.Worker{})", "test.left.Mixed", "lsp_direct", NULL},
        {"importedFirst.Ping()", "test.left.Worker.Ping", "lsp_type_dispatch", NULL},
        {"importedFixed.Ping()", "test.other.Alpha.Ping", "lsp_type_dispatch", NULL},
        {"converted[0].Ping()", "test.left.Worker.Ping", "lsp_type_dispatch", NULL},
        {"implicitFirst.Ping()", "test.left.Worker.Ping", "lsp_type_dispatch", NULL},
        {"implicitFixed.Ping()", "test.other.Alpha.Ping", "lsp_type_dispatch", NULL},
        {"Mapped(l.Worker{})[l.Worker{}].Ping()", "test.other.Alpha.Ping",
         "lsp_type_dispatch", NULL},
        {"Left().First.Ping()", "test.left.Worker.Ping", "lsp_type_dispatch", NULL},
        {"Left().Second.Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"Right().First.Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"Left().Fixed.Ping()", "test.other.Alpha.Ping", "lsp_type_dispatch", NULL},
        {"Left().GetSecond().Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"Alias().First.Ping()", "test.left.Worker.Ping", "lsp_type_dispatch", NULL},
        {"Left().Invoke().Ping()", "test.left.Worker.Ping", "lsp_type_dispatch", NULL},
        {"Embedded().GetSecond().Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"Left().GetSecond()", "test.model.Box.GetSecond", "lsp_type_dispatch", NULL},
        {"Embedded().GetSecond()", "test.model.Box.GetSecond", "lsp_embed_dispatch", NULL},
        {"Pinger().Ping()", "test.model.Pinger.Ping", "lsp_interface_dispatch",
         "dynamic_callable_target_unknown"},
        {"method().Ping()", "test.right.Worker.Ping", "lsp_type_dispatch", NULL},
        {"method()", "test.model.Box.GetSecond", "lsp_callable_alias", NULL},
        {"Left().Invoke()", NULL, "lsp_unresolved", "lexical_value_not_exact_callable"},
        {"Diamond().GetSecond()", NULL, "lsp_unresolved", "method_not_found"},
        {"callback()", NULL, "lsp_unresolved", "lexical_value_not_exact_callable"},
    };
    for (int repeat = 0; repeat < 2; repeat++) {
        CBMArena scratch;
        cbm_arena_init(&scratch);
        CBMResolvedCallArray out = {0};
        const char *imports[] = {"l", "r", "m"};
        const char *packages[] = {"test.left", "test.right", "test.model"};
        cbm_run_go_lsp_cross_with_registry(&scratch, source, (int)strlen(source), "test",
                                           "main.go", &registry, imports, packages, 3, NULL, &out);
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            const char *position = strstr(source, cases[i].site);
            ASSERT_NOT_NULL(position);
            uint32_t start = (uint32_t)(position - source);
            uint32_t end = start + (uint32_t)strlen(cases[i].site);
            const CBMResolvedCall *row = NULL;
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                if (out.items[j].kind == CBM_RESOLVED_INVOCATION &&
                    out.items[j].site_start_byte == start && out.items[j].site_end_byte == end) {
                    row = &out.items[j];
                    matches++;
                }
            }
            if (!row || !row->strategy || strcmp(row->strategy, cases[i].strategy) != 0)
                fprintf(stderr, "  template case: %s\n", cases[i].site);
            ASSERT_EQ(matches, 1);
            ASSERT_STR_EQ(row->caller_qn, "test.inspect");
            ASSERT_STR_EQ(row->strategy, cases[i].strategy);
            if (cases[i].target)
                ASSERT_STR_EQ(row->callee_qn, cases[i].target);
            if (cases[i].reason) {
                ASSERT_TRUE(row->confidence == 0);
                ASSERT_STR_EQ(row->reason, cases[i].reason);
            } else {
                ASSERT_TRUE(row->confidence > 0);
            }
        }
        ASSERT_TRUE(registry.read_only);
        ASSERT_EQ(memcmp(&registry, &before, sizeof(registry)), 0);
        ASSERT_EQ(memcmp(registry.funcs, before_funcs, sizeof(before_funcs)), 0);
        ASSERT_EQ(memcmp(registry.types, before_types, sizeof(before_types)), 0);
        ASSERT_EQ(field_types[0]->kind, CBM_TYPE_TYPE_PARAM);
        ASSERT_STR_EQ(field_types[0]->data.type_param.name, "Alpha");
        ASSERT_STR_EQ(method_signature->data.func.return_types[0]->data.type_param.name, "Y");
        const char *receiver_source =
            "package model\n"
            "type Box[T interface{ Ping() }, U any] struct { First T }\n"
            "type Alpha struct{}\n"
            "func (Alpha) Ping() {}\n"
            "func (b *Box[Alpha, Zulu]) inspectReceiver() { b.First.Ping(); b.Reset() }\n";
        CBMResolvedCallArray receiver_calls = {0};
        cbm_run_go_lsp_cross_with_registry(
            &scratch, receiver_source, (int)strlen(receiver_source), "test.model", "model.go",
            &registry, NULL, NULL, 0, NULL, &receiver_calls);
        ASSERT_EQ(receiver_calls.count, 2);
        ASSERT_STR_EQ(receiver_calls.items[0].strategy, "lsp_unresolved");
        ASSERT_STR_EQ(receiver_calls.items[0].reason, "unknown_receiver_type");
        ASSERT_STR_EQ(receiver_calls.items[1].callee_qn, "test.model.Box.Reset");
        ASSERT_TRUE(receiver_calls.items[1].confidence > 0);
        ASSERT_EQ(memcmp(&registry, &before, sizeof(registry)), 0);
        ASSERT_EQ(memcmp(registry.funcs, before_funcs, sizeof(before_funcs)), 0);
        ASSERT_EQ(memcmp(registry.types, before_types, sizeof(before_types)), 0);
        cbm_arena_destroy(&scratch);
    }
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(golsp_source_generic_embeds_and_aliases_keep_method_identity) {
    const char *source =
        "package main\n"
        "import \"time\"\n"
        "type Box[T any] struct{}\n"
        "func (/* receiver */ b *Box[T /* argument */]) Stamp() []time.Time "
        "/* signature */ { return nil }\n"
        "type Holder struct { *Box[int] }\n"
        "type Alias = Box[int]\n"
        "type AliasChain = Alias\n"
        "type Defined Box[int]\n"
        "func inspect(h Holder, a *AliasChain, d Defined) {\n"
        "  h.Stamp()[0].IsZero()\n"
        "  a.Stamp()[0].IsZero()\n"
        "  d.Stamp()\n"
        "}\n";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.Box", .short_name = "Box", .label = "Struct"},
        {.qualified_name = "test.Box.Stamp", .short_name = "Stamp", .label = "Method",
         .receiver_type = "test.Box", .return_types = "[]time.Time"},
        {.qualified_name = "test.Holder", .short_name = "Holder", .label = "Struct"},
        {.qualified_name = "test.Defined", .short_name = "Defined", .label = "Type"},
    };
    const char *sites[] = {"h.Stamp()[0].IsZero()", "a.Stamp()[0].IsZero()", "d.Stamp()"};
    for (int mode = 0; mode < 2; mode++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMFileResult *local = mode == 0 ? extract_go(source) : NULL;
        CBMResolvedCallArray out = {0};
        if (mode == 0) {
            ASSERT_NOT_NULL(local);
            ASSERT_FALSE(local->has_error || local->parse_incomplete);
            out = local->resolved_calls;
        } else {
            cbm_run_go_lsp_cross(&arena, source, (int)strlen(source), "test", "main.go",
                                 defs, 4, NULL, NULL, 0, NULL, &out);
        }
        for (int i = 0; i < 3; i++) {
            const char *position = strstr(source, sites[i]);
            ASSERT_NOT_NULL(position);
            int matches = 0;
            for (int j = 0; j < out.count; j++) {
                const CBMResolvedCall *call = &out.items[j];
                if (call->kind != CBM_RESOLVED_INVOCATION ||
                    call->site_start_byte != (uint32_t)(position - source) ||
                    call->site_end_byte != (uint32_t)(position - source + strlen(sites[i])))
                    continue;
                matches++;
                ASSERT_STR_EQ(call->caller_qn, "test.inspect");
                if (i < 2) {
                    ASSERT_STR_EQ(call->callee_qn, "time.Time.IsZero");
                    ASSERT_TRUE(call->confidence > 0);
                } else {
                    ASSERT_STR_EQ(call->strategy, "lsp_unresolved");
                    ASSERT_TRUE(call->confidence == 0.0f);
                }
            }
            ASSERT_EQ(matches, 1);
        }
        if (local)
            cbm_free_result(local);
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_shared_generic_declarations_preserve_defining_context) {
    const char *source =
        "package main\n"
        "import l \"left\"\n"
        "import r \"right\"\n"
        "import m \"model\"\n"
        "func inspect(box m.Box[l.Worker, r.Worker], alias m.Alias[l.Worker, r.Worker],\n"
        "             wrap m.Wrapped[r.Worker], fn m.Callback[l.Worker],\n"
        "             table m.Table[r.Worker], getter m.Getter[l.Worker]) {\n"
        "  box.First.Ping()\n"
        "  box.Second.Ping()\n"
        "  box.Fixed.Ping()\n"
        "  box.GetSecond().Ping()\n"
        "  alias.GetSecond().Ping()\n"
        "  wrap.GetSecond().Ping()\n"
        "  fn().Ping()\n"
        "  table[0].Ping()\n"
        "  getter.Get().Ping()\n"
        "  m.Make[l.Worker](l.Worker{}).Ping()\n"
        "  m.Make(r.Worker{}).Ping()\n"
        "  m.Nested[l.Worker]()[\"\"][0].Ping()\n"
        "  var commented m.Box[l.Worker /* first */, r.Worker]\n"
        "  commented.GetSecond().Ping()\n"
        "  var wrong m.Box[l.Worker]\n"
        "  wrong.GetSecond()\n"
        "  wrong.Fixed.Ping()\n"
        "}\n";
    const char *decl_imports[] = {"origin", NULL};
    const char *decl_packages[] = {"test.right", NULL};
    CBMLSPDef defs[] = {
        {.qualified_name = "test.left.Worker", .short_name = "Worker", .label = "Struct"},
        {.qualified_name = "test.left.Worker.Ping", .short_name = "Ping", .label = "Method",
         .receiver_type = "test.left.Worker"},
        {.qualified_name = "test.right.Worker", .short_name = "Worker", .label = "Struct"},
        {.qualified_name = "test.right.Worker.Ping", .short_name = "Ping", .label = "Method",
         .receiver_type = "test.right.Worker"},
        {.qualified_name = "test.model.Box", .short_name = "Box", .label = "Struct",
         .def_module_qn = "test.model",
         .go_generic_declaration =
             "type Box[A, B any] struct { First A; Second B; Fixed origin.Worker }",
         .go_type_import_names = decl_imports, .go_type_import_qns = decl_packages},
        {.qualified_name = "test.model.Box.GetSecond", .short_name = "GetSecond",
         .label = "Method", .receiver_type = "test.model.Box", .def_module_qn = "test.model",
         .go_generic_declaration = "func (/* receiver */ b *Box[X /* first */, Y]) GetSecond() Y"},
        {.qualified_name = "test.model.Alias", .short_name = "Alias", .label = "Type",
         .def_module_qn = "test.model",
         .go_generic_declaration = "type Alias[A, B any] = Box[B, A]"},
        {.qualified_name = "test.model.Wrapped", .short_name = "Wrapped", .label = "Struct",
         .def_module_qn = "test.model",
         .go_generic_declaration = "type Wrapped[T any] struct { *Box[origin.Worker, T] }",
         .go_type_import_names = decl_imports, .go_type_import_qns = decl_packages},
        {.qualified_name = "test.model.Callback", .short_name = "Callback", .label = "Type",
         .def_module_qn = "test.model",
         .go_generic_declaration = "type Callback[T any] func() T"},
        {.qualified_name = "test.model.Table", .short_name = "Table", .label = "Type",
         .def_module_qn = "test.model", .go_generic_declaration = "type Table[T any] []T"},
        {.qualified_name = "test.model.Getter", .short_name = "Getter", .label = "Interface",
         .def_module_qn = "test.model",
         .go_generic_declaration = "type Getter[T any] interface { Get() T }"},
        {.qualified_name = "test.model.Getter.Get", .short_name = "Get", .label = "Method",
         .def_module_qn = "test.model", .receiver_type = "test.model.Getter", .return_types = "T"},
        {.qualified_name = "test.model.Make", .short_name = "Make", .label = "Function",
         .def_module_qn = "test.model",
         .go_generic_declaration = "func Make[T any](x T) T /* signature */  "},
        {.qualified_name = "test.model.Nested", .short_name = "Nested", .label = "Function",
         .def_module_qn = "test.model",
         .go_generic_declaration = "func Nested[T any]() map[string][]T"},
    };
    const struct { const char *site, *target; } cases[] = {
        {"box.First.Ping()", "test.left.Worker.Ping"},
        {"box.Second.Ping()", "test.right.Worker.Ping"},
        {"box.Fixed.Ping()", "test.right.Worker.Ping"},
        {"box.GetSecond().Ping()", "test.right.Worker.Ping"},
        {"alias.GetSecond().Ping()", "test.left.Worker.Ping"},
        {"wrap.GetSecond().Ping()", "test.right.Worker.Ping"},
        {"fn().Ping()", "test.left.Worker.Ping"},
        {"table[0].Ping()", "test.right.Worker.Ping"},
        {"getter.Get().Ping()", "test.left.Worker.Ping"},
        {"m.Make[l.Worker](l.Worker{}).Ping()", "test.left.Worker.Ping"},
        {"m.Make(r.Worker{}).Ping()", "test.right.Worker.Ping"},
        {"m.Nested[l.Worker]()[\"\"][0].Ping()", "test.left.Worker.Ping"},
        {"commented.GetSecond().Ping()", "test.right.Worker.Ping"},
        {"wrong.GetSecond()", NULL},
        {"wrong.Fixed.Ping()", NULL},
    };
    const char *imports[] = {"l", "r", "m"};
    const char *packages[] = {"test.left", "test.right", "test.model"};
    int count = (int)(sizeof(defs) / sizeof(defs[0]));
    for (int order = 0; order < 2; order++) {
        CBMLSPDef ordered[sizeof(defs) / sizeof(defs[0])];
        for (int i = 0; i < count; i++) {
            ordered[i] = defs[order ? count - i - 1 : i];
            ordered[i].lang = CBM_LANG_GO;
        }
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, ordered, count);
        ASSERT_NOT_NULL(reg);
        ASSERT_TRUE(reg->read_only);
        CBMTypeRegistry before = *reg;
        size_t type_bytes = reg->type_count * sizeof(*reg->types);
        size_t func_bytes = reg->func_count * sizeof(*reg->funcs);
        void *types = cbm_arena_alloc(&arena, type_bytes);
        void *funcs = cbm_arena_alloc(&arena, func_bytes);
        ASSERT_NOT_NULL(types);
        ASSERT_NOT_NULL(funcs);
        memcpy(types, reg->types, type_bytes);
        memcpy(funcs, reg->funcs, func_bytes);
        for (int mode = 0; mode < 3; mode++) {
            CBMArena scratch;
            cbm_arena_init(&scratch);
            CBMResolvedCallArray out = {0};
            if (mode == 0)
                cbm_run_go_lsp_cross(&scratch, source, (int)strlen(source), "test", "main.go",
                                     ordered, count, imports, packages, 3, NULL, &out);
            else
                cbm_run_go_lsp_cross_with_registry(
                    &scratch, source, (int)strlen(source), "test", "main.go", reg,
                    imports, packages, 3, NULL, &out);
            for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
                const char *position = strstr(source, cases[i].site);
                ASSERT_NOT_NULL(position);
                int matches = 0;
                for (int j = 0; j < out.count; j++) {
                    const CBMResolvedCall *call = &out.items[j];
                    if (call->kind != CBM_RESOLVED_INVOCATION ||
                        call->site_start_byte != (uint32_t)(position - source) ||
                        call->site_end_byte != (uint32_t)(position - source + strlen(cases[i].site)))
                        continue;
                    matches++;
                    ASSERT_STR_EQ(call->caller_qn, "test.inspect");
                    if (cases[i].target) {
                        ASSERT_STR_EQ(call->callee_qn, cases[i].target);
                        ASSERT_TRUE(call->confidence > 0);
                    } else {
                        ASSERT_STR_EQ(call->strategy, "lsp_unresolved");
                        ASSERT_TRUE(call->confidence == 0);
                    }
                }
                ASSERT_EQ(matches, 1);
            }
            int dynamic = find_resolved_arr(&out, "inspect", "Getter.Get");
            ASSERT_GTE(dynamic, 0);
            ASSERT_STR_EQ(out.items[dynamic].reason, "dynamic_callable_target_unknown");
            ASSERT_TRUE(out.items[dynamic].confidence == 0);
            ASSERT_EQ(memcmp(reg, &before, sizeof(before)), 0);
            ASSERT_EQ(memcmp(reg->types, types, type_bytes), 0);
            ASSERT_EQ(memcmp(reg->funcs, funcs, func_bytes), 0);
            cbm_arena_destroy(&scratch);
        }
        cbm_arena_destroy(&arena);
    }
    PASS();
}

TEST(golsp_shared_generic_declarations_reject_invalid_metadata) {
    const char *source =
        "package main\nimport m \"model\"\n"
        "func inspect(b m.Broken[int]) { b.Fixed(); b.Fixed().Ping(); m.Factory[int]().Ping() }\n";
    const struct { const char *type, *function; } invalid[] = {
        {";", ";"},
        {"type Different[T any] struct{}", "func Different[T any]() Worker"},
        {"type Broken[T any] struct{}; type Extra struct{}", "func Factory[T any]() Worker {}"},
        {"type Broken[T any] struct {", "func Factory[T any]("},
        {"type Broken[T, T any] struct{}", "func Factory[T, T any]() Worker"},
        {"type Broken[A,B,C,D,E,F,G,H,I,J,K,L,M,N,O,P,Q any] struct{}",
         "func Factory[A,B,C,D,E,F,G,H,I,J,K,L,M,N,O,P,Q any]() Worker"},
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        CBMLSPDef defs[] = {
            {.qualified_name = "test.model.Broken", .short_name = "Broken", .label = "Struct",
             .def_module_qn = "test.model", .go_generic_declaration = invalid[i].type,
             .field_defs = "Value:Worker"},
            {.qualified_name = "test.model.Broken.Fixed", .short_name = "Fixed", .label = "Method",
             .receiver_type = "test.model.Broken", .return_types = "Worker",
             .def_module_qn = "test.model"},
            {.qualified_name = "test.model.Factory", .short_name = "Factory", .label = "Function",
             .return_types = "Worker", .def_module_qn = "test.model",
             .go_generic_declaration = invalid[i].function},
            {.qualified_name = "test.model.Worker", .short_name = "Worker", .label = "Struct"},
            {.qualified_name = "test.model.Worker.Ping", .short_name = "Ping", .label = "Method",
             .receiver_type = "test.model.Worker"},
        };
        for (int d = 0; d < 5; d++)
            defs[d].lang = CBM_LANG_GO;
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, defs, 5);
        ASSERT_NOT_NULL(reg);
        const char *imports[] = {"m"};
        const char *packages[] = {"test.model"};
        CBMResolvedCallArray out = {0};
        cbm_run_go_lsp_cross_with_registry(&arena, source, (int)strlen(source), "test", "main.go",
                                           reg, imports, packages, 1, NULL, &out);
        int fixed = find_resolved_arr(&out, "inspect", "Fixed");
        ASSERT_GTE(fixed, 0);
        ASSERT_TRUE(out.items[fixed].confidence == 0);
        ASSERT_EQ(find_resolved_arr_confident(&out, "inspect", "Worker.Ping"), -1);
        cbm_arena_destroy(&arena);
    }
    const char *receivers[] = {
        "func () Fixed() Worker",
        "func (a Broken[T], b Broken[T]) Fixed() Worker",
        "func (a, b Broken[T]) Fixed() Worker",
    };
    for (size_t i = 0; i < sizeof(receivers) / sizeof(receivers[0]); i++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMLSPDef def = {
            .qualified_name = "test.model.Broken.Fixed", .short_name = "Fixed", .label = "Method",
            .receiver_type = "test.model.Broken", .def_module_qn = "test.model",
            .lang = CBM_LANG_GO, .go_generic_declaration = receivers[i], .return_types = "Worker",
        };
        CBMTypeRegistry *reg = cbm_go_build_cross_registry(&arena, &def, 1);
        ASSERT_NOT_NULL(reg);
        const CBMRegisteredFunc *method = cbm_registry_lookup_func(reg, def.qualified_name);
        ASSERT_NOT_NULL(method);
        ASSERT_TRUE(cbm_type_is_unknown(method->signature));
        cbm_arena_destroy(&arena);
    }
    PASS();
}

/* ── Suite ─────────────────────────────────────────────────────── */

SUITE(go_lsp) {
    RUN_TEST(golsp_shared_generic_declarations_preserve_defining_context);
    RUN_TEST(golsp_shared_generic_declarations_reject_invalid_metadata);
    RUN_TEST(golsp_source_generic_embeds_and_aliases_keep_method_identity);
    /* Single-file: param type inference */
    RUN_TEST(golsp_param_type_simple);
    RUN_TEST(golsp_param_type_multi);

    /* Return type propagation */
    RUN_TEST(golsp_return_type);
    RUN_TEST(golsp_return_type_chain);

    /* Method chaining */
    RUN_TEST(golsp_method_chaining);

    /* Multi-return */
    RUN_TEST(golsp_multi_return);

    /* Channel receive */
    RUN_TEST(golsp_channel_receive);

    /* Range variables */
    RUN_TEST(golsp_range_slice);
    RUN_TEST(golsp_range_map);

    /* Type switch */
    RUN_TEST(golsp_type_switch);

    /* Closures */
    RUN_TEST(golsp_closure);
    RUN_TEST(golsp_local_closure_targets_preserve_lexical_callers);
    RUN_TEST(golsp_closure_parameters_isolate_captured_scope);
    RUN_TEST(golsp_crossfile_closure_parameters_shadow_outer_values);

    /* Composite literals */
    RUN_TEST(golsp_composite_literal);
    RUN_TEST(golsp_composite_literal_direct);

    /* Builtins */
    RUN_TEST(golsp_make_slice);

    /* Type assertions */
    RUN_TEST(golsp_type_assertion);

    /* Struct embedding */
    RUN_TEST(golsp_struct_embedding);

    /* Interface dispatch */
    RUN_TEST(golsp_interface_dispatch);

    /* Generics */
    RUN_TEST(golsp_explicit_generics);
    RUN_TEST(golsp_implicit_generics);
    RUN_TEST(golsp_generic_signatures_preserve_nested_and_grouped_results);
    RUN_TEST(golsp_partial_type_arguments_preserve_inferred_return_types);
    RUN_TEST(golsp_generic_callbacks_require_matching_arity);
    RUN_TEST(golsp_repeated_type_parameters_reject_proven_identity_conflicts);
    RUN_TEST(golsp_named_composite_arguments_preserve_inference_boundaries);
    RUN_TEST(golsp_closure_signatures_keep_grouped_variadic_and_long_positions);
    RUN_TEST(golsp_closure_grouped_results_preserve_exact_downstream_calls);
    RUN_TEST(golsp_generic_signatures_keep_canonical_imports_and_type_arguments);
    RUN_TEST(golsp_grouped_type_parameters_keep_the_sixteenth_argument);
    RUN_TEST(golsp_compiler_templates_keep_member_instances_and_readonly_registry);

    /* Return types + param names */
    RUN_TEST(golsp_return_types_extracted);
    RUN_TEST(golsp_param_names_extracted);

    /* Direct calls */
    RUN_TEST(golsp_direct_func_call);

    /* Stdlib */
    RUN_TEST(golsp_stdlib_os_open);
    RUN_TEST(golsp_stdlib_fmt_sprintf);
    RUN_TEST(golsp_stdlib_declarations_keep_signatures_embeds_and_aliases);
    RUN_TEST(golsp_stdlib_field_and_interface_chains_keep_exact_sites);

    /* Select receive */
    RUN_TEST(golsp_select_receive);

    /* Struct field access */
    RUN_TEST(golsp_struct_field_access);
    RUN_TEST(golsp_imported_struct_fields_retain_types_in_closures);
    RUN_TEST(golsp_crossfile_imported_struct_fields_keep_source_and_canonical_imports);
    RUN_TEST(golsp_anonymous_struct_fields_keep_types_and_exact_sites);
    RUN_TEST(golsp_anonymous_embedded_stdlib_methods_keep_exact_sites);
    RUN_TEST(golsp_anonymous_embedded_members_respect_depth_and_ambiguity);
    RUN_TEST(golsp_function_results_keep_container_shapes_and_exact_sites);
    RUN_TEST(golsp_crossfile_embedded_record_fields_keep_metadata_and_ambiguity);
    RUN_TEST(golsp_unresolved_embed_alias_does_not_select_the_root_module);
    RUN_TEST(golsp_function_type_results_propagate_without_exact_callback_targets);

    /* Pointer/value receivers */
    RUN_TEST(golsp_pointer_value_receivers);

    /* Diagnostics */
    RUN_TEST(golsp_diagnostics);

    /* Variadic */
    RUN_TEST(golsp_variadic_args);

    /* Named returns */
    RUN_TEST(golsp_named_returns);

    /* Type alias */
    RUN_TEST(golsp_type_alias);

    /* Interface satisfaction */
    RUN_TEST(golsp_interface_satisfaction);
    RUN_TEST(golsp_interface_method_never_selects_unrelated_concrete_receiver);
    RUN_TEST(golsp_fast_then_full_crossfile_interfaces_keep_dynamic_sites);

    /* Package-level vars */
    RUN_TEST(golsp_package_level_var);
    RUN_TEST(golsp_package_level_const);
    RUN_TEST(golsp_mutable_package_callables_block_unrelated_methods_in_var_groups);

    /* If-init, for-init, switch-init */
    RUN_TEST(golsp_if_init);
    RUN_TEST(golsp_embedded_field_promotion);
    RUN_TEST(golsp_for_init);
    RUN_TEST(golsp_type_conversion);
    RUN_TEST(golsp_named_function_conversions_keep_identity_and_value_results);
    RUN_TEST(golsp_imported_function_conversions_preserve_identity_and_shadowing);
    RUN_TEST(golsp_conversion_shaped_generic_calls_keep_exact_invocations);
    RUN_TEST(golsp_conversion_shaped_function_tables_keep_exact_invocations);
    RUN_TEST(golsp_conversion_shaped_function_tables_require_type_evidence);
    RUN_TEST(golsp_named_function_tables_respect_type_shadows);
    RUN_TEST(golsp_crossfile_underlying_types_reject_missing_and_malformed_evidence);
    RUN_TEST(golsp_underlying_type_parsing_is_depth_bounded);
    RUN_TEST(golsp_value_callees_keep_whole_invocations_without_conversion_targets);
    RUN_TEST(golsp_package_initializers_keep_value_calls_in_package_context);
    RUN_TEST(golsp_builtin_conversions_are_not_missing_functions);
    RUN_TEST(golsp_builtin_names_follow_lexical_and_package_bindings);
    RUN_TEST(golsp_new_expression_retains_inferred_pointee);
    RUN_TEST(golsp_multi_name_var);
    RUN_TEST(golsp_multi_value_bindings_preserve_types_and_aliases);
    RUN_TEST(golsp_binding_initializers_resolve_before_publishing);
    RUN_TEST(golsp_closure_captures_do_not_freeze_mutable_callable_targets);
    RUN_TEST(golsp_assignments_preserve_block_values_and_isolate_guarded_scopes);
    RUN_TEST(golsp_switch_init);

    /* Interface method dispatch variants */
    RUN_TEST(golsp_interface_method_single_file);
    RUN_TEST(golsp_interface_method_field_chain);
    RUN_TEST(golsp_ordinary_same_leaf_calls_join_by_exact_site);

    /* Cross-file */
    RUN_TEST(golsp_fast_crossfile_same_leaf_calls_preserve_exact_sites);
    RUN_TEST(golsp_crossfile_method_dispatch);
    RUN_TEST(golsp_crossfile_recovers_source_imports);
    RUN_TEST(golsp_crossfile_prebuilt_recovers_source_imports);
    RUN_TEST(golsp_stdlib_calls_require_exact_semantic_resolution);
    RUN_TEST(golsp_stdlib_alias_interfaces_keep_external_declarations);
    RUN_TEST(golsp_cgo_support_calls_stay_external);
    RUN_TEST(golsp_stdlib_constructors_and_package_values_resolve_methods);
    RUN_TEST(golsp_stdlib_promotes_exported_methods_from_private_embeds);
    RUN_TEST(golsp_unindexed_packages_keep_canonical_identity_and_exact_guards);
    RUN_TEST(golsp_crossfile_unindexed_packages_preserve_exact_project_targets);
    RUN_TEST(golsp_imported_type_gaps_require_exact_resolution);
    RUN_TEST(golsp_crossfile_imported_type_gaps_preserve_internal_targets);
    RUN_TEST(golsp_crossfile_return_type_chain);
    RUN_TEST(golsp_crossfile_interface_dispatch);
    RUN_TEST(golsp_crossfile_interface_field_chain);
    RUN_TEST(golsp_crossfile_aliased_field_requal);
    RUN_TEST(golsp_crossfile_field_uses_declaring_imports);
    RUN_TEST(golsp_crossfile_return_uses_declaring_imports);
    RUN_TEST(golsp_crossfile_package_variable_requires_unique_package_declarations);
    RUN_TEST(golsp_crossfile_type_alias_method);
    RUN_TEST(golsp_crossfile_type_alias_method_prebuilt);
    RUN_TEST(golsp_crossfile_map_index);
    RUN_TEST(golsp_crossfile_stdlib_interface);
    RUN_TEST(golsp_crossfile_local_interface_single_impl);

    /* Go init(): per-file caller QN (#1910) */
    RUN_TEST(golsp_init_caller_qn_matches_def);
    RUN_TEST(golsp_crossfile_init_caller_qn_per_file);

    /* Local variable shadowing imported package name (#2032) */
    RUN_TEST(golsp_local_shadows_import);
}
