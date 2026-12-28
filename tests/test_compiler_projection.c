#include "test_framework.h"
#include "test_helpers.h"
#include "foundation/sha256.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/lsp_resolve.h"
#include "pipeline/pipeline_internal.h"

extern char *test_compiler_facts_fixture_json(const char *root, bool go, const char *path,
                                              const char *sha256);

typedef struct {
    char root[4096], hash[65];
    const char *path;
    uint32_t start, end;
    CBMCompilerInput input;
    cbm_gbuf_t *graph;
    char *json;
    CBMFileResult result;
} ProjectionFixture;

static bool projection_fixture(ProjectionFixture *fixture, bool go) {
    memset(fixture, 0, sizeof(*fixture));
    const char *source = go ? "package fixture\nfunc Target() {}\nfunc Caller() { Target() }\n"
                            : "function Target() {}\nfunction Caller() { Target(); }\n";
    char pattern[] = ".tmp-resolution-tests/compiler-projection-XXXXXX";
    if (!cbm_mkdir_p(".tmp-resolution-tests", 0755) || !cbm_mkdtemp(pattern) ||
        !cbm_canonical_path(pattern, fixture->root, sizeof(fixture->root)))
        return false;
    cbm_normalize_path_sep(fixture->root);
    fixture->path = go ? "fixture.go" : "fixture.ts";
    if (th_write_file(TH_PATH(fixture->root, fixture->path), source) != 0)
        return false;
    cbm_sha256_hex(source, strlen(source), fixture->hash);
    fixture->input = (CBMCompilerInput){fixture->path, fixture->hash, strlen(source)};
    const char *name = strstr(source, "Target");
    const char *call = strstr(name + 6, "Target()");
    fixture->start = (uint32_t)(call - source);
    fixture->end = fixture->start + 8;
    char properties[512];
    snprintf(properties, sizeof(properties),
             "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
             "\"source_sha256\":\"%s\",\"decl_ambiguous\":false}",
             (unsigned)(name - source), (unsigned)(name - source + 6), fixture->hash);
    fixture->graph = cbm_gbuf_new("fixture", fixture->root);
    fixture->json =
        test_compiler_facts_fixture_json(fixture->root, go, fixture->path, fixture->hash);
    if (!fixture->graph || !fixture->json ||
        !cbm_gbuf_upsert_node(fixture->graph, "Function", "Target", "fixture.Target", fixture->path,
                              1, 1, properties))
        return false;
    cbm_arena_init(&fixture->result.arena);
    memcpy(fixture->result.raw_source_sha256, fixture->hash, sizeof(fixture->hash));
    cbm_calls_push(&fixture->result.calls, &fixture->result.arena,
                   (CBMCall){.callee_name = "Alias",
                             .enclosing_func_qn = "fixture.Caller",
                             .site_start_byte = fixture->start,
                             .site_end_byte = fixture->end});
    cbm_resolvedcall_push(&fixture->result.resolved_calls, &fixture->result.arena,
                          (CBMResolvedCall){.caller_qn = "fixture.Caller",
                                            .callee_qn = "fixture.Wrong",
                                            .strategy = "lsp_direct",
                                            .confidence = 1,
                                            .site_start_byte = fixture->start,
                                            .site_end_byte = fixture->end});
    return fixture->result.calls.count == 1 && fixture->result.resolved_calls.count == 1;
}

static void projection_free(ProjectionFixture *fixture) {
    cbm_arena_destroy(&fixture->result.arena);
    cbm_gbuf_free(fixture->graph);
    free(fixture->json);
    if (fixture->root[0])
        th_rmtree(fixture->root);
}

static CBMCompilerFacts *projection_parse(ProjectionFixture *fixture, bool go, const char *json) {
    char error[256];
    return cbm_compiler_facts_parse(json, strlen(json), fixture->root, go ? "go" : "typescript",
                                    &fixture->input, 1, fixture->graph, error, sizeof(error));
}

TEST(compiler_projection_replaces_wrong_evidence_and_joins_alias) {
    for (int run = 0; run < 4; run++) {
        int go = run % 2;
        ProjectionFixture fixture;
        ASSERT_TRUE(projection_fixture(&fixture, go != 0));
        if (run >= 2) {
            cbm_store_t *store = cbm_store_open_path(TH_PATH(fixture.root, "proxy.db"));
            ASSERT_NOT_NULL(store);
            ASSERT_EQ(cbm_gbuf_flush_to_store(fixture.graph, store), 0);
            cbm_gbuf_t *proxy = cbm_gbuf_new("fixture", fixture.root);
            ASSERT_NOT_NULL(proxy);
            ASSERT_TRUE(cbm_delta_preseed(store, "fixture", proxy) > 0);
            cbm_store_close(store);
            cbm_gbuf_free(fixture.graph);
            fixture.graph = proxy;
        }
        CBMCompilerFacts *facts = projection_parse(&fixture, go != 0, fixture.json);
        ASSERT_NOT_NULL(facts);
        CBMResolvedCall reference = fixture.result.resolved_calls.items[0];
        reference.kind = CBM_RESOLVED_CALL_REFERENCE;
        cbm_resolvedcall_push(&fixture.result.resolved_calls, &fixture.result.arena, reference);
        CBMResolvedCall preprocessed = fixture.result.resolved_calls.items[0];
        preprocessed.source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
        cbm_resolvedcall_push(&fixture.result.resolved_calls, &fixture.result.arena, preprocessed);
        ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, &fixture.result, fixture.path));
        ASSERT_EQ(fixture.result.resolved_calls.count, 3);
        ASSERT_EQ(fixture.result.resolved_calls.items[0].kind, CBM_RESOLVED_CALL_REFERENCE);
        ASSERT_EQ(fixture.result.resolved_calls.items[1].source_origin,
                  CBM_SOURCE_ORIGIN_PREPROCESSED);
        CBMCall *call = &fixture.result.calls.items[0];
        ASSERT_TRUE(call->requires_lsp_resolution);
        const CBMResolvedCall *row = cbm_pipeline_find_lsp_resolution_in_graph(
            &fixture.result.resolved_calls, call, false, fixture.graph, "fixture");
        ASSERT_NOT_NULL(row);
        ASSERT_STR_EQ(row->callee_qn, "fixture.Target");
        ASSERT_STR_EQ(row->strategy, "lsp_compiler_static");
        ASSERT_STR_EQ(row->reason, "Alias");
        ASSERT_TRUE(row->confidence == 1.0f);
        ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, &fixture.result, fixture.path));
        ASSERT_EQ(fixture.result.resolved_calls.count, 3);
        cbm_compiler_facts_free(facts);
        projection_free(&fixture);
    }
    PASS();
}

TEST(compiler_projection_known_non_calls_preserve_carriers_without_diagnostics) {
    const char *dispatches[] = {"builtin", "conversion"};
    for (size_t mode = 0; mode < sizeof(dispatches) / sizeof(*dispatches); mode++) {
        ProjectionFixture fixture;
        ASSERT_TRUE(projection_fixture(&fixture, true));
        yyjson_doc *base = yyjson_read(fixture.json, strlen(fixture.json), 0);
        ASSERT_NOT_NULL(base);
        yyjson_mut_doc *doc = yyjson_doc_mut_copy(base, NULL);
        yyjson_doc_free(base);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *site = yyjson_mut_arr_get(
            yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "sites"), 0);
        yyjson_mut_obj_remove_key(site, "dispatch");
        yyjson_mut_obj_add_str(doc, site, "dispatch", dispatches[mode]);
        yyjson_mut_obj_remove_key(site, "target_symbol");
        char *json = yyjson_mut_write(doc, 0, NULL);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = projection_parse(&fixture, true, json);
        ASSERT_NOT_NULL(facts);
        CBMCall original = fixture.result.calls.items[0];
        CBMCall preprocessed_call = original;
        preprocessed_call.source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
        cbm_calls_push(&fixture.result.calls, &fixture.result.arena, preprocessed_call);
        CBMResolvedCall retained[] = {fixture.result.resolved_calls.items[0],
                                      fixture.result.resolved_calls.items[0]};
        retained[0].kind = CBM_RESOLVED_CALL_REFERENCE;
        retained[1].source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
        for (size_t i = 0; i < sizeof(retained) / sizeof(*retained); i++)
            cbm_resolvedcall_push(&fixture.result.resolved_calls, &fixture.result.arena,
                                  retained[i]);
        for (int replay = 0; replay < 2; replay++) {
            ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, &fixture.result, fixture.path));
            ASSERT_EQ(fixture.result.calls.count, 2);
            ASSERT_EQ(fixture.result.resolved_calls.count, 2);
            const CBMCall *call = &fixture.result.calls.items[0];
            ASSERT_TRUE(call->requires_lsp_resolution);
            ASSERT_TRUE(call->callee_name == original.callee_name);
            ASSERT_TRUE(call->enclosing_func_qn == original.enclosing_func_qn);
            ASSERT_EQ(call->site_start_byte, original.site_start_byte);
            ASSERT_EQ(call->site_end_byte, original.site_end_byte);
            ASSERT_EQ(call->source_origin, original.source_origin);
            ASSERT_FALSE(fixture.result.calls.items[1].requires_lsp_resolution);
            ASSERT_EQ(fixture.result.calls.items[1].source_origin,
                      CBM_SOURCE_ORIGIN_PREPROCESSED);
            for (size_t i = 0; i < sizeof(retained) / sizeof(*retained); i++) {
                const CBMResolvedCall *row = &fixture.result.resolved_calls.items[i];
                ASSERT_TRUE(row->caller_qn == retained[i].caller_qn);
                ASSERT_TRUE(row->callee_qn == retained[i].callee_qn);
                ASSERT_TRUE(row->strategy == retained[i].strategy);
                ASSERT_TRUE(row->reason == retained[i].reason);
                ASSERT_TRUE(row->confidence == retained[i].confidence);
                ASSERT_EQ(row->kind, retained[i].kind);
                ASSERT_EQ(row->source_origin, retained[i].source_origin);
                ASSERT_EQ(row->site_start_byte, retained[i].site_start_byte);
                ASSERT_EQ(row->site_end_byte, retained[i].site_end_byte);
            }
            ASSERT_NULL(cbm_pipeline_find_lsp_resolution_in_graph(
                &fixture.result.resolved_calls, call, false, fixture.graph, "fixture"));
        }
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
        projection_free(&fixture);
    }
    PASS();
}

TEST(compiler_projection_preserves_semantic_only_occurrences) {
    for (int mapped = 0; mapped < 2; mapped++) {
        ProjectionFixture fixture;
        ASSERT_TRUE(projection_fixture(&fixture, false));
        fixture.result.calls.count = 0;
        fixture.result.resolved_calls.items[0].strategy = "lsp_import_alias";
        fixture.result.resolved_calls.items[0].reason = "Alias";
        cbm_resolvedcall_push(&fixture.result.resolved_calls, &fixture.result.arena,
                              fixture.result.resolved_calls.items[0]);
        if (!mapped)
            ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Target", "fixture.Target",
                fixture.path, 1, 1, "{\"decl_ambiguous\":true}") != 0);
        CBMCompilerFacts *facts = projection_parse(&fixture, false, fixture.json);
        ASSERT_NOT_NULL(facts);
        for (int replay = 0; replay < 2; replay++) {
            ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, &fixture.result, fixture.path));
            ASSERT_EQ(fixture.result.calls.count, 1);
            ASSERT_EQ(fixture.result.resolved_calls.count, 1);
            const CBMCall *call = &fixture.result.calls.items[0];
            const CBMResolvedCall *row = &fixture.result.resolved_calls.items[0];
            ASSERT_TRUE(call->requires_lsp_resolution);
            ASSERT_STR_EQ(call->callee_name, "Alias");
            ASSERT_STR_EQ(call->enclosing_func_qn, "fixture.Caller");
            ASSERT_EQ(call->site_start_byte, fixture.start);
            ASSERT_EQ(call->site_end_byte, fixture.end);
            ASSERT_STR_EQ(fixture.result.raw_source_sha256, fixture.hash);
            ASSERT_STR_EQ(row->strategy, mapped ? "lsp_compiler_static" : "lsp_unresolved");
            const CBMResolvedCall *joined = cbm_pipeline_find_lsp_resolution_in_graph(
                &fixture.result.resolved_calls, call, false, fixture.graph, "fixture");
            if (mapped) {
                ASSERT_NOT_NULL(joined);
                ASSERT_STR_EQ(joined->callee_qn, "fixture.Target");
                ASSERT_STR_EQ(joined->reason, "Alias");
            } else {
                ASSERT_NULL(joined);
                ASSERT_TRUE(row->confidence == 0);
            }
        }
        cbm_compiler_facts_free(facts);
        projection_free(&fixture);
    }
    PASS();
}

TEST(compiler_projection_rejects_changed_source_and_other_representation) {
    for (int mismatch = 0; mismatch < 3; mismatch++) {
        ProjectionFixture fixture;
        ASSERT_TRUE(projection_fixture(&fixture, false));
        CBMCompilerFacts *facts = projection_parse(&fixture, false, fixture.json);
        ASSERT_NOT_NULL(facts);
        if (mismatch == 0)
            fixture.result.raw_source_sha256[0] = fixture.hash[0] == '0' ? '1' : '0';
        if (mismatch == 1) {
            fixture.result.calls.items[0].source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
            fixture.result.resolved_calls.items[0].source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
        }
        ASSERT_TRUE(cbm_pxc_apply_compiler_facts(
            facts, &fixture.result, mismatch == 2 ? ".tmp-rebase-copy/fixture.ts" : fixture.path));
        ASSERT_FALSE(fixture.result.calls.items[0].requires_lsp_resolution);
        ASSERT_EQ(fixture.result.resolved_calls.count, 1);
        ASSERT_STR_EQ(fixture.result.resolved_calls.items[0].callee_qn, "fixture.Wrong");
        cbm_compiler_facts_free(facts);
        projection_free(&fixture);
    }
    PASS();
}

TEST(compiler_projection_dynamic_and_external_never_use_short_names) {
    for (int mode = 0; mode < 4; mode++) {
        ProjectionFixture fixture;
        ASSERT_TRUE(projection_fixture(&fixture, true));
        yyjson_doc *base = yyjson_read(fixture.json, strlen(fixture.json), 0);
        ASSERT_NOT_NULL(base);
        yyjson_mut_doc *doc = yyjson_doc_mut_copy(base, NULL);
        yyjson_doc_free(base);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
        yyjson_mut_obj_remove_key(site, "dispatch");
        yyjson_mut_obj_add_str(doc, site, "dispatch",
                               mode == 1   ? "static"
                               : mode == 3 ? "unknown"
                                           : "interface");
        if (mode) {
            yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
            yyjson_mut_obj_remove_key(symbol, "internal");
            yyjson_mut_obj_add_bool(doc, symbol, "internal", false);
            yyjson_mut_obj_remove_key(symbol, "declaration");
            yyjson_mut_obj_remove_key(symbol, "package_id");
            yyjson_mut_obj_remove_key(symbol, "package");
            yyjson_mut_obj_add_str(doc, symbol, "package", "example.org/library");
            yyjson_mut_obj_remove_key(symbol, "location_status");
            yyjson_mut_obj_add_str(doc, symbol, "location_status", "export_only");
            yyjson_mut_obj_remove_key(site, "target_package");
            yyjson_mut_obj_add_str(doc, site, "target_package", "example.org/library");
        }
        char *json = yyjson_mut_write(doc, 0, NULL);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = projection_parse(&fixture, true, json);
        ASSERT_NOT_NULL(facts);
        ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, &fixture.result, fixture.path));
        CBMCall *call = &fixture.result.calls.items[0];
        ASSERT_TRUE(call->requires_lsp_resolution);
        ASSERT_EQ(fixture.result.resolved_calls.count, 1);
        const CBMResolvedCall *row = &fixture.result.resolved_calls.items[0];
        ASSERT_TRUE(row->confidence == 0);
        ASSERT_NULL(cbm_pipeline_find_lsp_resolution_in_graph(&fixture.result.resolved_calls, call,
                                                              false, fixture.graph, "fixture"));
        if (mode == 1) {
            ASSERT_STR_EQ(row->strategy, "lsp_compiler_external");
            ASSERT_STR_EQ(row->callee_qn, "example.org/library.Target");
            ASSERT_STR_EQ(row->reason, "Alias");
            ASSERT_TRUE(cbm_pipeline_invocation_leaf_matches(row, call, 2));
        } else {
            ASSERT_STR_EQ(row->strategy, "lsp_unresolved");
            ASSERT_STR_EQ(row->reason, mode == 3 ? "compiler_target_unknown"
                                                 : "dynamic_callable_target_unknown");
        }
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
        projection_free(&fixture);
    }
    PASS();
}

TEST(compiler_projection_unknown_preserves_only_exact_native_dynamic_evidence) {
    enum {
        NATIVE_LEXICAL,
        NATIVE_DYNAMIC,
        OTHER_CALLER,
        OTHER_SPAN,
        OTHER_ORIGIN,
        REFERENCE_ONLY,
        OTHER_STRATEGY,
        OTHER_REASON,
        STATIC_CONFIDENCE,
        PROMOTED_JS,
        PROMOTED_JS_ILL_TYPED,
        PROMOTED_JS_CONFLICT,
        ILL_TYPED,
        VARIANT_CONFLICT,
        OTHER_SOURCE,
        OTHER_PATH,
        MODE_COUNT
    };
    for (int go = 0; go < 2; go++) {
        for (int mode = 0; mode < MODE_COUNT; mode++) {
            ProjectionFixture fixture;
            ASSERT_TRUE(projection_fixture(&fixture, go != 0));
            CBMResolvedCall *native = &fixture.result.resolved_calls.items[0];
            native->callee_qn = "Alias";
            native->strategy = "lsp_unresolved";
            native->reason = mode == NATIVE_DYNAMIC ? "dynamic_callable_target_unknown"
                                                    : "lexical_value_not_exact_callable";
            native->confidence = 0;
            switch (mode) {
            case OTHER_CALLER: native->caller_qn = "fixture.Other"; break;
            case OTHER_SPAN: native->site_end_byte--; break;
            case OTHER_ORIGIN: native->source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED; break;
            case REFERENCE_ONLY: native->kind = CBM_RESOLVED_CALL_REFERENCE; break;
            case OTHER_STRATEGY: native->strategy = "lsp_direct"; break;
            case OTHER_REASON: native->reason = "unknown_receiver"; break;
            case STATIC_CONFIDENCE: native->confidence = 1; break;
            case PROMOTED_JS:
            case PROMOTED_JS_ILL_TYPED:
            case PROMOTED_JS_CONFLICT:
                native->callee_qn = "fixture.Target.@js:physical";
                native->strategy = "lsp_ts_local_const";
                native->reason = "Alias";
                native->confidence = 0.95f;
                break;
            case OTHER_SOURCE:
                fixture.result.raw_source_sha256[0] = fixture.hash[0] == '0' ? '1' : '0';
                break;
            }
            yyjson_doc *base = yyjson_read(fixture.json, strlen(fixture.json), 0);
            ASSERT_NOT_NULL(base);
            yyjson_mut_doc *doc = yyjson_doc_mut_copy(base, NULL);
            yyjson_doc_free(base);
            ASSERT_NOT_NULL(doc);
            yyjson_mut_val *site = yyjson_mut_arr_get(
                yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "sites"), 0);
            yyjson_mut_obj_remove_key(site, "dispatch");
            yyjson_mut_obj_add_str(doc, site, "dispatch", "unknown");
            yyjson_mut_obj_remove_key(site, "target_symbol");
            const char *compiler_reason = mode == ILL_TYPED || mode == PROMOTED_JS_ILL_TYPED
                                              ? "ill_typed_package"
                                          : mode == VARIANT_CONFLICT || mode == PROMOTED_JS_CONFLICT
                                              ? "variant_conflict" : NULL;
            if (compiler_reason)
                yyjson_mut_obj_add_str(doc, site, "reason", compiler_reason);
            char *json = yyjson_mut_write(doc, 0, NULL);
            ASSERT_NOT_NULL(json);
            CBMCompilerFacts *facts = projection_parse(&fixture, go != 0, json);
            ASSERT_NOT_NULL(facts);
            bool bound = mode != OTHER_SOURCE && mode != OTHER_PATH;
            const char *expected = !bound ? "lexical_value_not_exact_callable"
                : mode == NATIVE_LEXICAL || mode == NATIVE_DYNAMIC || mode == PROMOTED_JS
                    ? "dynamic_callable_target_unknown"
                    : compiler_reason ? compiler_reason : "compiler_target_unknown";
            int count = mode == OTHER_SPAN || mode == OTHER_ORIGIN || mode == REFERENCE_ONLY
                            ? 2 : 1;
            for (int replay = 0; replay < 2; replay++) {
                ASSERT_TRUE(cbm_pxc_apply_compiler_facts(
                    facts, &fixture.result, mode == OTHER_PATH ? "other.ts" : fixture.path));
                ASSERT_EQ(fixture.result.resolved_calls.count, count);
                ASSERT_EQ(fixture.result.calls.count, 1);
                const CBMResolvedCall *row = &fixture.result.resolved_calls.items[count - 1];
                ASSERT_STR_EQ(row->strategy, "lsp_unresolved");
                ASSERT_STR_EQ(row->reason, expected);
                ASSERT_STR_EQ(row->callee_qn, "Alias");
                ASSERT_TRUE(row->confidence == 0);
                ASSERT_NULL(cbm_pipeline_find_lsp_resolution_in_graph(
                    &fixture.result.resolved_calls, &fixture.result.calls.items[0],
                    false, fixture.graph, "fixture"));
            }
            cbm_compiler_facts_free(facts);
            free(json);
            yyjson_mut_doc_free(doc);
            projection_free(&fixture);
        }
    }
    PASS();
}

TEST(compiler_projection_unmapped_declaration_blocks_old_target) {
    ProjectionFixture fixture;
    ASSERT_TRUE(projection_fixture(&fixture, false));
    ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Target", "fixture.Target",
                                     fixture.path, 1, 1, "{\"decl_ambiguous\":true}") != 0);
    CBMCompilerFacts *facts = projection_parse(&fixture, false, fixture.json);
    ASSERT_NOT_NULL(facts);
    ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, &fixture.result, fixture.path));
    ASSERT_EQ(fixture.result.resolved_calls.count, 1);
    ASSERT_TRUE(fixture.result.calls.items[0].requires_lsp_resolution);
    ASSERT_STR_EQ(fixture.result.resolved_calls.items[0].strategy, "lsp_unresolved");
    ASSERT_TRUE(fixture.result.resolved_calls.items[0].confidence == 0);
    cbm_compiler_facts_free(facts);
    projection_free(&fixture);
    PASS();
}

TEST(compiler_projection_go_physical_identity_preserves_conflicts) {
    enum { IDENTITY_CASES = 19 };
    for (int run = 0; run < IDENTITY_CASES * 2; run++) {
        int mode = run % IDENTITY_CASES;
        ProjectionFixture fixture;
        ASSERT_TRUE(projection_fixture(&fixture, true));
        if (mode == 0) {
            CBMCompilerFacts *facts = projection_parse(&fixture, true, fixture.json);
            ASSERT_NOT_NULL(facts);
            CBMArena arena;
            cbm_arena_init(&arena);
            CBMTypeRegistry registry;
            cbm_registry_init(&registry, &arena);
            ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &registry, NULL));
            ASSERT_EQ(registry.func_count, 1);
            ASSERT_NOT_NULL(cbm_registry_lookup_func(&registry, "fixture.Target"));
            cbm_arena_destroy(&arena);
            cbm_compiler_facts_free(facts);
        }
        const cbm_gbuf_node_t *aggregate = cbm_gbuf_find_by_qn(fixture.graph, "fixture.Target");
        ASSERT_NOT_NULL(aggregate);
        yyjson_doc *base = yyjson_read(aggregate->properties_json,
                                        strlen(aggregate->properties_json), 0);
        ASSERT_NOT_NULL(base);
        yyjson_mut_doc *props = yyjson_doc_mut_copy(base, NULL);
        yyjson_doc_free(base);
        ASSERT_NOT_NULL(props);
        yyjson_mut_val *object = yyjson_mut_doc_get_root(props);
        uint32_t start = (uint32_t)yyjson_mut_get_uint(
            yyjson_mut_obj_get(object, "name_start_byte"));
        uint32_t end = (uint32_t)yyjson_mut_get_uint(
            yyjson_mut_obj_get(object, "name_end_byte"));
        yyjson_mut_obj_remove_key(object, "decl_ambiguous");
        yyjson_mut_obj_add_bool(props, object, "decl_ambiguous", true);
        char *json = yyjson_mut_write(props, 0, NULL);
        ASSERT_NOT_NULL(json);
        ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Target", "fixture.Target",
                                         fixture.path, 1, 1, json) != 0);
        free(json);
        yyjson_mut_obj_remove_key(object, "decl_ambiguous");
        yyjson_mut_obj_add_bool(props, object, "decl_ambiguous", mode == 5);
        yyjson_mut_obj_add_uint(props, object, "go_physical_decl", mode == 6 ? 0 : 1);
        yyjson_mut_obj_add_str(props, object, "go_logical_qn", "fixture.Target");
        char *qn = cbm_compiler_go_declaration_qn(
            &fixture.result.arena, "fixture.Target", fixture.path, "Function", fixture.hash,
            start, end, CBM_SOURCE_ORIGIN_RAW);
        ASSERT_NOT_NULL(qn);
        if (mode == 7)
            qn[strlen(qn) - 1] = qn[strlen(qn) - 1] == '0' ? '1' : '0';
        if (mode == 10) {
            yyjson_mut_obj_remove_key(object, "name_source_origin");
            yyjson_mut_obj_add_uint(props, object, "name_source_origin", 1);
        }
        if (mode == 11) {
            yyjson_mut_obj_remove_key(object, "source_sha256");
            yyjson_mut_obj_add_str(props, object, "source_sha256",
                "0000000000000000000000000000000000000000000000000000000000000000");
        }
        if (mode == 12)
            yyjson_mut_obj_remove_key(object, "go_physical_decl");
        if (mode == 13) {
            yyjson_mut_obj_remove_key(object, "go_logical_qn");
            yyjson_mut_obj_add_str(props, object, "go_logical_qn", "fixture.Other");
        }
        if (mode == 15 || mode == 16) {
            yyjson_mut_obj_remove_key(object, "go_physical_decl");
            if (mode == 15)
                yyjson_mut_obj_add_bool(props, object, "go_physical_decl", true);
            else
                yyjson_mut_obj_add_null(props, object, "go_physical_decl");
        }
        if (mode == 17 || mode == 18) {
            yyjson_mut_obj_remove_key(object, "go_logical_qn");
            if (mode == 17)
                yyjson_mut_obj_add_null(props, object, "go_logical_qn");
        }
        if (mode >= 6 && mode <= 13) {
            /* A Folder collision may leave no aggregate anchor at all. */
            ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Folder", "Target", "fixture.Target",
                                             fixture.path, 1, 1, "{}") != 0);
        }
        json = yyjson_mut_write(props, 0, NULL);
        ASSERT_NOT_NULL(json);
        if (mode != 1)
            ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, mode == 8 ? "Class" : "Function",
                mode == 9 ? "Wrong!" : "Target", qn, fixture.path, 1, 1, json) != 0);
        free(json);
        if (mode >= 2 && mode <= 4) {
            yyjson_mut_obj_remove_key(object, "go_physical_decl");
            yyjson_mut_obj_remove_key(object, "go_logical_qn");
            yyjson_mut_obj_remove_key(object, "decl_ambiguous");
            yyjson_mut_obj_add_bool(props, object, "decl_ambiguous", mode == 3);
            const char *other_qn = "fixture.Other";
            if (mode == 4) {
                other_qn = cbm_compiler_go_declaration_qn(
                    &fixture.result.arena, "fixture.Other", fixture.path, "Function",
                    fixture.hash, start, end, CBM_SOURCE_ORIGIN_RAW);
                ASSERT_NOT_NULL(other_qn);
                yyjson_mut_obj_add_uint(props, object, "go_physical_decl", 1);
                yyjson_mut_obj_add_str(props, object, "go_logical_qn", "fixture.Other");
            }
            json = yyjson_mut_write(props, 0, NULL);
            ASSERT_NOT_NULL(json);
            ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Target", other_qn,
                                             fixture.path, 1, 1, json) != 0);
            free(json);
        }
        yyjson_mut_doc_free(props);
        char *snapshot = NULL;
        if (mode == 14) {
            base = yyjson_read(fixture.json, strlen(fixture.json), 0);
            ASSERT_NOT_NULL(base);
            props = yyjson_doc_mut_copy(base, NULL);
            yyjson_doc_free(base);
            ASSERT_NOT_NULL(props);
            yyjson_mut_val *symbol = yyjson_mut_arr_get(
                yyjson_mut_obj_get(yyjson_mut_doc_get_root(props), "symbols"), 0);
            yyjson_mut_obj_remove_key(symbol, "kind");
            yyjson_mut_obj_add_str(props, symbol, "kind", "method");
            snapshot = yyjson_mut_write(props, 0, NULL);
            yyjson_mut_doc_free(props);
            ASSERT_NOT_NULL(snapshot);
        }
        if (run >= IDENTITY_CASES) {
            cbm_store_t *store = cbm_store_open_path(TH_PATH(fixture.root, "proxy.db"));
            ASSERT_NOT_NULL(store);
            ASSERT_EQ(cbm_gbuf_flush_to_store(fixture.graph, store), 0);
            cbm_gbuf_t *proxy = cbm_gbuf_new("fixture", fixture.root);
            ASSERT_NOT_NULL(proxy);
            ASSERT_TRUE(cbm_delta_preseed(store, "fixture", proxy) > 0);
            cbm_store_close(store);
            cbm_gbuf_free(fixture.graph);
            fixture.graph = proxy;
            const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(proxy, qn);
            if (mode != 1) {
                ASSERT_NOT_NULL(node);
                base = yyjson_read(node->properties_json, strlen(node->properties_json), 0);
                ASSERT_NOT_NULL(base);
                yyjson_val *marker = yyjson_obj_get(yyjson_doc_get_root(base), "go_physical_decl");
                yyjson_val *logical = yyjson_obj_get(yyjson_doc_get_root(base), "go_logical_qn");
                if (mode == 12)
                    ASSERT_NULL(marker);
                else if (mode == 15)
                    ASSERT_TRUE(yyjson_is_true(marker));
                else if (mode == 16)
                    ASSERT_TRUE(yyjson_is_null(marker));
                else
                    ASSERT_EQ(yyjson_get_uint(marker), mode == 6 ? 0 : 1);
                if (mode == 18)
                    ASSERT_NULL(logical);
                else if (mode == 17)
                    ASSERT_TRUE(yyjson_is_null(logical));
                else
                    ASSERT_STR_EQ(yyjson_get_str(logical),
                                  mode == 13 ? "fixture.Other" : "fixture.Target");
                yyjson_doc_free(base);
            }
        }
        CBMCompilerFacts *facts = projection_parse(&fixture, true,
                                                    snapshot ? snapshot : fixture.json);
        if (mode == 9 || mode == 14) {
            ASSERT_NULL(facts);
        } else {
            ASSERT_NOT_NULL(facts);
            const CBMCompilerSite *site = cbm_compiler_facts_site(facts, 0);
            ASSERT_NOT_NULL(site);
            if (mode == 0) {
                ASSERT_STR_EQ(site->target_qn, qn);
                ASSERT_EQ(cbm_compiler_facts_type(facts, 1)->kind, CBM_TYPE_FUNC);
                CBMArena arena;
                cbm_arena_init(&arena);
                CBMTypeRegistry registry;
                cbm_registry_init(&registry, &arena);
                ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &registry, NULL));
                ASSERT_EQ(registry.func_count, 0);
                ASSERT_NULL(cbm_registry_lookup_func(&registry, qn));
                cbm_arena_destroy(&arena);
            } else
                ASSERT_NULL(site->target_qn);
            cbm_compiler_facts_free(facts);
        }
        free(snapshot);
        projection_free(&fixture);
    }
    PASS();
}

TEST(compiler_projection_go_target_requires_exact_package_membership) {
    ProjectionFixture fixture;
    ASSERT_TRUE(projection_fixture(&fixture, true));
    const char *other_source = "package fixture\nfunc Target() {}\n";
    char other_hash[65];
    cbm_sha256_hex(other_source, strlen(other_source), other_hash);
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, "other.go"), other_source), 0);
    yyjson_doc *base = yyjson_read(fixture.json, strlen(fixture.json), 0);
    ASSERT_NOT_NULL(base);
    yyjson_mut_doc *doc = yyjson_doc_mut_copy(base, NULL);
    yyjson_doc_free(base);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *file = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "files"));
    yyjson_mut_obj_add_str(doc, file, "path", "other.go");
    yyjson_mut_obj_add_str(doc, file, "sha256", other_hash);
    yyjson_mut_val *cache = yyjson_mut_obj_get(root, "cache");
    yyjson_mut_val *keys = yyjson_mut_obj_get(cache, "package_keys");
    yyjson_mut_obj_add_str(doc, keys, "other-variant",
        "0000000000000000000000000000000000000000000000000000000000000000");
    yyjson_mut_val *paths = yyjson_mut_obj_add_arr(
        doc, yyjson_mut_obj_get(cache, "package_files"), "other-variant");
    yyjson_mut_arr_add_str(doc, paths, "other.go");
    yyjson_mut_val *package = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "packages"));
    yyjson_mut_obj_add_str(doc, package, "id", "other-variant");
    yyjson_mut_obj_add_str(doc, package, "path", "example.org/fixture");
    yyjson_mut_obj_add_bool(doc, package, "ill_typed", false);
    yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
    yyjson_mut_val *decl = yyjson_mut_obj_get(symbol, "declaration");
    yyjson_mut_obj_remove_key(decl, "path");
    yyjson_mut_obj_add_str(doc, decl, "path", "other.go");
    yyjson_mut_obj_remove_key(decl, "sha256");
    yyjson_mut_obj_add_str(doc, decl, "sha256", other_hash);
    CBMCompilerInput inputs[] = {
        fixture.input, {"other.go", other_hash, strlen(other_source)}};
    char error[256];
    char *json = yyjson_mut_write(doc, 0, NULL);
    ASSERT_NOT_NULL(json);
    CBMCompilerFacts *facts = cbm_compiler_facts_parse(
        json, strlen(json), fixture.root, "go", inputs, 2, fixture.graph, error, sizeof(error));
    ASSERT_NULL(facts);
    ASSERT_STR_EQ(error, "symbol declaration package membership differs");
    free(json);
    yyjson_mut_obj_remove_key(symbol, "package_id");
    yyjson_mut_obj_add_str(doc, symbol, "package_id", "other-variant");
    json = yyjson_mut_write(doc, 0, NULL);
    ASSERT_NOT_NULL(json);
    facts = cbm_compiler_facts_parse(json, strlen(json), fixture.root, "go", inputs, 2,
                                      fixture.graph, error, sizeof(error));
    ASSERT_NOT_NULL(facts);
    ASSERT_NULL(cbm_compiler_facts_site(facts, 0)->target_qn);
    cbm_compiler_facts_free(facts);
    free(json);
    yyjson_mut_doc_free(doc);
    projection_free(&fixture);
    PASS();
}

TEST(compiler_projection_go_physical_caller_preserves_self_identity) {
    cbm_gbuf_node_t source = {.id = 1, .qualified_name = "fixture.Target.@go:physical"};
    cbm_gbuf_node_t target = {.id = 2, .qualified_name = "fixture.Target"};
    CBMCall call = {.enclosing_func_qn = source.qualified_name};
    static char *const properties[] = {
        "{\"go_physical_decl\":1,\"go_logical_qn\":\"fixture.Target\"}",
        "{\"go_physical_decl\":1,\"go_logical_qn\":\"fixture.TargetExtra\"}",
        "{\"go_physical_decl\":0,\"go_logical_qn\":\"fixture.Target\"}",
        "{\"go_physical_decl\":true,\"go_logical_qn\":\"fixture.Target\"}",
        "{\"go_logical_qn\":\"fixture.Target\"}",
        "{\"go_physical_decl\":1,\"go_logical_qn\":\"fixture.Target\","
        "\"decl_ambiguous\":true}",
        "{\"go_physical_decl\":1,\"go_logical_qn\":\"fixture.Target\","
        "\"decl_ambiguous\":\"false\"}",
        "{\"go_physical_decl\":1",
        NULL,
    };
    for (size_t i = 0; i < sizeof(properties) / sizeof(*properties); i++) {
        source.properties_json = properties[i];
        ASSERT_EQ(cbm_pipeline_call_is_self(&source, &target, &call, CBM_LANG_GO), i == 0);
        ASSERT_FALSE(cbm_pipeline_call_is_self(&source, &target, &call, CBM_LANG_TYPESCRIPT));
    }
    source.properties_json = properties[0];
    target.qualified_name = "fixture.Target.@go:other-platform";
    ASSERT_FALSE(cbm_pipeline_call_is_self(&source, &target, &call, CBM_LANG_GO));
    target.qualified_name = "fixture.Target";
    call.enclosing_func_qn = "fixture.Other.@go:physical";
    ASSERT_FALSE(cbm_pipeline_call_is_self(&source, &target, &call, CBM_LANG_GO));
    call.enclosing_func_qn = target.qualified_name;
    ASSERT_TRUE(cbm_pipeline_call_is_self(&source, &target, &call, CBM_LANG_GO));
    target.id = source.id;
    ASSERT_TRUE(cbm_pipeline_call_is_self(&source, &target, &call, CBM_LANG_TYPESCRIPT));
    PASS();
}

TEST(compiler_projection_go_package_call_uses_file_owner) {
    ProjectionFixture fixture;
    ASSERT_TRUE(projection_fixture(&fixture, true));
    fixture.result.module_qn = "fixture.Caller";
    fixture.result.calls.items[0].callee_name = "Target";
    fixture.result.resolved_calls.items[0].callee_qn = "fixture.Target";
    ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Caller", "fixture.Caller",
                                     "other.go", 1, 1, "{\"decl_ambiguous\":true}") > 0);
    char *file_qn = cbm_pipeline_fqn_compute("fixture", fixture.path, "__file__");
    ASSERT_NOT_NULL(file_qn);
    ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "File", fixture.path, file_qn, fixture.path, 0,
                                     0, "{}") > 0);
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", fixture.root, fixture.path);
    cbm_file_info_t file = {
        .path = path, .rel_path = (char *)fixture.path, .language = CBM_LANG_GO};
    ASSERT_TRUE(cbm_pipeline_bind_go_callers(fixture.graph, &fixture.result, &file, "fixture"));
    const CBMCall *call = &fixture.result.calls.items[0];
    const CBMResolvedCall *row = &fixture.result.resolved_calls.items[0];
    ASSERT_STR_EQ(call->enclosing_func_qn, file_qn);
    ASSERT_STR_EQ(row->caller_qn, file_qn);
    ASSERT_TRUE(cbm_pipeline_find_lsp_resolution_in_graph(&fixture.result.resolved_calls, call,
                                                          false, fixture.graph, "fixture") == row);

    cbm_pipeline_ctx_t ctx = {.gbuf = fixture.graph, .project_name = "fixture"};
    CBMEnvAccess env = {.env_key = "OWNER_KEY", .enclosing_func_qn = fixture.result.module_qn};
    fixture.result.env_accesses = (CBMEnvAccessArray){.items = &env, .count = 1};
    ASSERT_TRUE(cbm_pipeline_bind_go_declaration_owners(&ctx, &fixture.result, fixture.path));
    ASSERT_STR_EQ(env.enclosing_func_qn, file_qn);

    ASSERT_TRUE(cbm_gbuf_delete_by_file(fixture.graph, fixture.path) >= 0);
    ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "File", fixture.path, file_qn, "other.go", 0, 0,
                                     "{}") > 0);
    env.enclosing_func_qn = fixture.result.module_qn;
    ASSERT_FALSE(cbm_pipeline_bind_go_declaration_owners(&ctx, &fixture.result, fixture.path));
    ASSERT_STR_EQ(env.enclosing_func_qn, fixture.result.module_qn);
    free(file_qn);
    projection_free(&fixture);
    PASS();
}

TEST(compiler_projection_go_raw_inventory_and_caller_binding_fail_closed) {
    const char *source = "package fixture\nfunc Target() {}\nfunc Caller() { Target() }\n";
    const char *names[] = {"Target", "Caller"};
    for (int mode = 0; mode < 10; mode++) {
        ProjectionFixture fixture;
        ASSERT_TRUE(projection_fixture(&fixture, true));
        CBMDefinition defs[2] = {0};
        for (int i = 0; i < 2; i++) {
            const char *position = strstr(source, names[i]);
            defs[i] = (CBMDefinition){
                .qualified_name = i || mode == 7 ? "fixture.Caller" : "fixture.Target",
                .name = names[i], .label = "Function", .file_path = fixture.path,
                .name_start_byte = (uint32_t)(position - source),
                .name_end_byte = (uint32_t)(position - source + 6),
                .name_source_origin = CBM_SOURCE_ORIGIN_RAW};
            ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", names[i],
                defs[i].qualified_name, fixture.path, 1, 1, "{\"decl_ambiguous\":true}") != 0);
        }
        fixture.result.defs.items = defs;
        fixture.result.defs.count = 2;
        char *file_qn = cbm_pipeline_fqn_compute("fixture", fixture.path, "__file__");
        ASSERT_NOT_NULL(file_qn);
        ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "File", fixture.path, file_qn,
                                         fixture.path, 0, 0, "{}") != 0);
        free(file_qn);
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s", fixture.root, fixture.path);
        cbm_file_info_t input = {.path = path, .rel_path = (char *)fixture.path,
                                 .language = CBM_LANG_GO};
        CBMFileResult *cache[] = {&fixture.result};
        atomic_int cancelled = 0;
        cbm_pipeline_ctx_t ctx = {.gbuf = fixture.graph, .project_name = "fixture",
                                  .cancelled = &cancelled};
        if (mode == 1)
            fixture.result.raw_source_sha256[0] =
                fixture.hash[0] == '0' ? '1' : '0';
        if (mode == 2)
            defs[0].name_start_byte++;
        if (mode == 3)
            defs[0].name_source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
        if (mode == 4)
            defs[0].file_path = "other.go";
        if (mode == 6) {
            char *forged = cbm_compiler_go_declaration_qn(
                &fixture.result.arena, defs[0].qualified_name, fixture.path, "Function",
                fixture.hash, defs[0].name_start_byte, defs[0].name_end_byte, 0);
            ASSERT_NOT_NULL(forged);
            ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Target", forged,
                                             fixture.path, 1, 1, "{}") != 0);
        }
        bool materialized = cbm_pipeline_prepare_declarations(
            &ctx, &input, 1, mode == 5 ? NULL : cache) == 0;
        if (mode > 0 && mode < 7) {
            ASSERT_FALSE(materialized);
        } else {
            ASSERT_TRUE(materialized);
            if (mode == 8) {
                cbm_gbuf_free(fixture.graph);
                fixture.graph = cbm_gbuf_new("fixture", fixture.root);
                ASSERT_NOT_NULL(fixture.graph);
                ctx.gbuf = fixture.graph;
                ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Caller",
                    "fixture.Caller", fixture.path, 1, 1, "{\"decl_ambiguous\":true}") != 0);
            }
            if (mode == 9)
                fixture.result.defs.count = 0;
            CBMResolvedCall preprocessed = fixture.result.resolved_calls.items[0];
            preprocessed.source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
            cbm_resolvedcall_push(&fixture.result.resolved_calls, &fixture.result.arena,
                                  preprocessed);
            CBMEnvAccess env = {.env_key = "OWNER_KEY", .enclosing_func_qn = "fixture.Caller"};
            CBMChannel channel = {.channel_name = "fixture.Caller",
                                  .enclosing_func_qn = "fixture.Caller"};
            fixture.result.env_accesses = (CBMEnvAccessArray){.items = &env, .count = 1};
            fixture.result.channels = (CBMChannelArray){.items = &channel, .count = 1};
            bool owners_bound =
                cbm_pipeline_bind_go_declaration_owners(&ctx, &fixture.result, fixture.path);
            ASSERT_STR_EQ(fixture.result.calls.items[0].enclosing_func_qn, "fixture.Caller");
            bool bound =
                cbm_pipeline_bind_go_callers(fixture.graph, &fixture.result, &input, "fixture");
            ASSERT_TRUE(owners_bound == bound);
            if (mode >= 7) {
                ASSERT_FALSE(bound);
                ASSERT_STR_EQ(fixture.result.calls.items[0].enclosing_func_qn, "fixture.Caller");
                ASSERT_STR_EQ(env.enclosing_func_qn, "fixture.Caller");
                ASSERT_STR_EQ(channel.enclosing_func_qn, "fixture.Caller");
            } else {
                ASSERT_TRUE(bound);
                const char *caller = fixture.result.calls.items[0].enclosing_func_qn;
                ASSERT_TRUE(strstr(caller, "fixture.Caller.@go:") == caller);
                ASSERT_STR_EQ(env.enclosing_func_qn, caller);
                ASSERT_STR_EQ(channel.enclosing_func_qn, caller);
                ASSERT_STR_EQ(channel.channel_name, "fixture.Caller");
                ASSERT_TRUE(
                    cbm_pipeline_bind_go_declaration_owners(&ctx, &fixture.result, fixture.path));
                CBMFileResult malformed = fixture.result;
                malformed.env_accesses.count = -1;
                ASSERT_FALSE(
                    cbm_pipeline_bind_go_declaration_owners(&ctx, &malformed, fixture.path));
                malformed = fixture.result;
                malformed.env_accesses.items = NULL;
                ASSERT_FALSE(
                    cbm_pipeline_bind_go_declaration_owners(&ctx, &malformed, fixture.path));
                malformed = fixture.result;
                malformed.channels.count = -1;
                ASSERT_FALSE(
                    cbm_pipeline_bind_go_declaration_owners(&ctx, &malformed, fixture.path));
                malformed = fixture.result;
                malformed.channels.items = NULL;
                ASSERT_FALSE(
                    cbm_pipeline_bind_go_declaration_owners(&ctx, &malformed, fixture.path));
                ASSERT_STR_EQ(fixture.result.resolved_calls.items[0].caller_qn, caller);
                ASSERT_STR_EQ(fixture.result.resolved_calls.items[1].caller_qn, "fixture.Caller");
                const cbm_gbuf_node_t *physical = cbm_gbuf_find_by_qn(fixture.graph, caller);
                ASSERT_NOT_NULL(physical);
                ASSERT_STR_EQ(physical->file_path, fixture.path);
            }
            fixture.result.env_accesses = (CBMEnvAccessArray){0};
            fixture.result.channels = (CBMChannelArray){0};
        }
        fixture.result.defs.items = NULL;
        fixture.result.defs.count = 0;
        projection_free(&fixture);
    }
    PASS();
}

static yyjson_mut_val *projection_type(yyjson_mut_doc *doc, yyjson_mut_val *types,
                                       const char *kind) {
    size_t id = yyjson_mut_arr_size(types) + 1;
    yyjson_mut_val *type = yyjson_mut_arr_add_obj(doc, types);
    if (type) {
        yyjson_mut_obj_add_uint(doc, type, "id", id);
        yyjson_mut_obj_add_str(doc, type, "kind", kind);
    }
    return type;
}

static bool projection_declaration(cbm_gbuf_t *graph, yyjson_mut_doc *doc,
                                    yyjson_mut_val *location, const char *path,
                                    const char *hash, const char *source, const char *name,
                                    const char *qn, const char *label) {
    const char *position = strstr(source, name);
    if (!position)
        return false;
    uint32_t start = (uint32_t)(position - source), end = start + (uint32_t)strlen(name);
    char properties[512];
    snprintf(properties, sizeof(properties),
             "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
             "\"source_sha256\":\"%s\",\"decl_ambiguous\":false}", start, end, hash);
    if (!cbm_gbuf_upsert_node(graph, label, name, qn, path, 1, 1, properties))
        return false;
    if (location) {
        yyjson_mut_obj_add_strcpy(doc, location, "path", path);
        yyjson_mut_obj_add_strcpy(doc, location, "sha256", hash);
        yyjson_mut_obj_add_uint(doc, location, "start", 0);
        yyjson_mut_obj_add_uint(doc, location, "end", strlen(source));
        yyjson_mut_obj_add_uint(doc, location, "name_start", start);
        yyjson_mut_obj_add_uint(doc, location, "name_end", end);
        yyjson_mut_obj_add_bool(doc, location, "external", false);
        yyjson_mut_obj_add_bool(doc, location, "excluded", false);
    }
    return true;
}

static yyjson_mut_val *projection_type_site(yyjson_mut_doc *doc, yyjson_mut_val *sites,
                                            const ProjectionFixture *fixture,
                                            const char *source, const char *position,
                                            size_t length, size_t callee_length) {
    yyjson_mut_val *site = yyjson_mut_arr_add_obj(doc, sites);
    uint32_t start = (uint32_t)(position - source);
    yyjson_mut_obj_add_str(doc, site, "package_id", "project:fixture");
    yyjson_mut_obj_add_str(doc, site, "path", fixture->path);
    yyjson_mut_obj_add_str(doc, site, "sha256", fixture->hash);
    yyjson_mut_obj_add_uint(doc, site, "start", start);
    yyjson_mut_obj_add_uint(doc, site, "end", start + length);
    yyjson_mut_obj_add_uint(doc, site, "callee_start", start);
    yyjson_mut_obj_add_uint(doc, site, "callee_end", start + callee_length);
    yyjson_mut_obj_add_str(doc, site, "dispatch", "function_value");
    return site;
}

static const CBMResolvedCall *projection_native_site(const CBMResolvedCallArray *out,
                                                      const char *source,
                                                      const char *position, size_t length) {
    uint32_t start = (uint32_t)(position - source);
    for (int i = 0; i < out->count; i++) {
        const CBMResolvedCall *row = &out->items[i];
        if (row->kind == CBM_RESOLVED_INVOCATION && row->site_start_byte == start &&
            row->site_end_byte == start + length)
            return row;
    }
    return NULL;
}

TEST(compiler_projection_nested_occurrences_keep_distinct_dispatch) {
    for (int go = 0; go < 2; go++) {
        const char *source =
            go ? "package fixture\nfunc Target() func() { return func() {} }\n"
                 "func Caller() { Target()() }\n"
               : "function Target() { return () => {}; }\n"
                 "function Caller() { Target()(); }\n";
        ProjectionFixture fixture;
        ASSERT_TRUE(projection_fixture(&fixture, go != 0));
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, fixture.path), source), 0);
        cbm_sha256_hex(source, strlen(source), fixture.hash);
        fixture.input = (CBMCompilerInput){fixture.path, fixture.hash, strlen(source)};
        memcpy(fixture.result.raw_source_sha256, fixture.hash, sizeof(fixture.hash));
        cbm_gbuf_free(fixture.graph);
        fixture.graph = cbm_gbuf_new("fixture", fixture.root);
        ASSERT_NOT_NULL(fixture.graph);
        ASSERT_TRUE(projection_declaration(fixture.graph, NULL, NULL, fixture.path, fixture.hash,
                                           source, "Target", "fixture.Target", "Function"));
        const char *position = strstr(strstr(source, "Caller"), "Target()()");
        ASSERT_NOT_NULL(position);
        fixture.start = (uint32_t)(position - source);
        fixture.end = fixture.start + 8;
        free(fixture.json);
        fixture.json = test_compiler_facts_fixture_json(fixture.root, go != 0, fixture.path,
                                                        fixture.hash);
        ASSERT_NOT_NULL(fixture.json);
        yyjson_doc *base = yyjson_read(fixture.json, strlen(fixture.json), 0);
        yyjson_mut_doc *doc = base ? yyjson_doc_mut_copy(base, NULL) : NULL;
        yyjson_doc_free(base);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *sites =
            yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "sites");
        yyjson_mut_val *outer =
            yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(sites, 0));
        ASSERT_NOT_NULL(outer);
        yyjson_mut_obj_remove_key(outer, "end");
        yyjson_mut_obj_add_uint(doc, outer, "end", fixture.end + 2);
        yyjson_mut_obj_remove_key(outer, "callee_end");
        yyjson_mut_obj_add_uint(doc, outer, "callee_end", fixture.end);
        yyjson_mut_obj_remove_key(outer, "dispatch");
        yyjson_mut_obj_add_str(doc, outer, "dispatch", "function_value");
        yyjson_mut_obj_remove_key(outer, "target_symbol");
        yyjson_mut_arr_add_val(sites, outer);
        char *json = yyjson_mut_write(doc, 0, NULL);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = projection_parse(&fixture, go != 0, json);
        ASSERT_NOT_NULL(facts);
        const CBMCompilerSite *alias = cbm_compiler_facts_find(
            facts, fixture.path, fixture.hash, fixture.start, fixture.end);
        ASSERT_NOT_NULL(alias);
        ASSERT_STR_EQ(alias->dispatch, "unknown");
        for (int i = 0; i < 2; i++) {
            CBMCall call = {.callee_name = "Alias",
                           .enclosing_func_qn = "fixture.Caller",
                           .site_start_byte = fixture.start,
                           .site_end_byte = fixture.end + (uint32_t)(i * 2)};
            if (i == 0) {
                fixture.result.calls.items[0] = call;
                fixture.result.resolved_calls.items[0].site_start_byte = call.site_start_byte;
                fixture.result.resolved_calls.items[0].site_end_byte = call.site_end_byte;
            } else {
                cbm_calls_push(&fixture.result.calls, &fixture.result.arena, call);
                CBMResolvedCall stale = fixture.result.resolved_calls.items[0];
                stale.site_end_byte = call.site_end_byte;
                cbm_resolvedcall_push(&fixture.result.resolved_calls, &fixture.result.arena,
                                      stale);
            }
        }
        ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, &fixture.result, fixture.path));
        ASSERT_EQ(fixture.result.resolved_calls.count, 2);
        const CBMResolvedCall *inner =
            projection_native_site(&fixture.result.resolved_calls, source, position, 8);
        const CBMResolvedCall *dynamic =
            projection_native_site(&fixture.result.resolved_calls, source, position, 10);
        ASSERT_NOT_NULL(inner);
        ASSERT_NOT_NULL(dynamic);
        ASSERT_STR_EQ(inner->callee_qn, "fixture.Target");
        ASSERT_STR_EQ(inner->strategy, "lsp_compiler_static");
        ASSERT_STR_EQ(dynamic->strategy, "lsp_unresolved");
        ASSERT_STR_EQ(dynamic->reason, "dynamic_callable_target_unknown");
        ASSERT_TRUE(dynamic->confidence == 0);
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
        projection_free(&fixture);
    }
    PASS();
}

TEST(compiler_projection_native_types_drive_chains_and_contextual_callbacks) {
    static const char source[] =
        "function Target() {}\n"
        "function Caller() {\n"
        "  make('left').run();\n"
        "  make('right').run();\n"
        "  each((value: Same, cb: () => void) => { value.run(); cb(); });\n"
        "  each((value: Same, cb: () => void) => { value.run(); cb(); });\n"
        "}\nTarget();\n";
    static const char model_source[] = "class Same { run() {} }\n";
    static const char callback[] =
        "each((value: Same, cb: () => void) => { value.run(); cb(); })";
    const char *model_paths[] = {"left.ts", "right.ts"};
    const char *type_qns[] = {"fixture.left.Same", "fixture.right.Same", "fixture.Same"};
    const char *method_qns[] = {"fixture.left.Same.run", "fixture.right.Same.run",
                                "fixture.Same.run"};
    ProjectionFixture fixture;
    ASSERT_TRUE(projection_fixture(&fixture, false));
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, fixture.path), source), 0);
    cbm_sha256_hex(source, strlen(source), fixture.hash);
    fixture.input = (CBMCompilerInput){fixture.path, fixture.hash, strlen(source)};
    ASSERT_TRUE(projection_declaration(fixture.graph, NULL, NULL, fixture.path, fixture.hash,
                                       source, "Target", "fixture.Target", "Function"));
    free(fixture.json);
    fixture.json = test_compiler_facts_fixture_json(fixture.root, false, fixture.path,
                                                   fixture.hash);
    ASSERT_NOT_NULL(fixture.json);
    yyjson_doc *seed = yyjson_read(fixture.json, strlen(fixture.json), 0);
    ASSERT_NOT_NULL(seed);
    yyjson_mut_doc *doc = yyjson_doc_mut_copy(seed, NULL);
    yyjson_doc_free(seed);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *files = yyjson_mut_obj_get(root, "files");
    yyjson_mut_val *types = yyjson_mut_obj_get(root, "types");
    yyjson_mut_val *symbols = yyjson_mut_obj_get(root, "symbols");
    CBMCompilerInput inputs[3] = {fixture.input};
    char model_hashes[2][65];
    for (size_t i = 0; i < 2; i++) {
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, model_paths[i]), model_source), 0);
        cbm_sha256_hex(model_source, strlen(model_source), model_hashes[i]);
        inputs[i + 1] = (CBMCompilerInput){model_paths[i], model_hashes[i],
                                           strlen(model_source)};
        yyjson_mut_val *file = yyjson_mut_arr_add_obj(doc, files);
        yyjson_mut_obj_add_str(doc, file, "path", model_paths[i]);
        yyjson_mut_obj_add_str(doc, file, "sha256", model_hashes[i]);
        yyjson_mut_val *type = projection_type(doc, types, "object"); /* IDs 2, 3 */
        yyjson_mut_obj_add_str(doc, type, "name", "Same");
        yyjson_mut_obj_add_str(doc, type, "package", "project:fixture");
        ASSERT_TRUE(projection_declaration(fixture.graph, doc,
            yyjson_mut_obj_add_obj(doc, type, "declaration"), model_paths[i], model_hashes[i],
            model_source, "Same", type_qns[i], "Class"));
        yyjson_mut_val *symbol = yyjson_mut_arr_add_obj(doc, symbols);
        yyjson_mut_obj_add_uint(doc, symbol, "id", i + 2);
        yyjson_mut_obj_add_str(doc, symbol, "package_id", "project:fixture");
        yyjson_mut_obj_add_str(doc, symbol, "kind", "ClassDeclaration");
        yyjson_mut_obj_add_str(doc, symbol, "name", "Same");
        yyjson_mut_obj_add_uint(doc, symbol, "type", 0);
        yyjson_mut_obj_add_uint(doc, symbol, "declared_type", i + 2);
        yyjson_mut_obj_add_val(doc, symbol, "declaration",
            yyjson_mut_val_mut_copy(doc, yyjson_mut_obj_get(type, "declaration")));
    }
    for (size_t i = 0; i < 2; i++) {
        yyjson_mut_val *type = projection_type(doc, types, "function"); /* IDs 4, 5 */
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, type, "params"), 6);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, type, "returns"), i + 2);
    }
    yyjson_mut_val *primitive = projection_type(doc, types, "primitive"); /* ID 6 */
    yyjson_mut_obj_add_str(doc, primitive, "name", "string");
    (void)projection_type(doc, types, "function"); /* ID 7: a shape, no callable identity */
    for (size_t i = 0; i < 2; i++) {
        yyjson_mut_val *type = projection_type(doc, types, "function"); /* IDs 8, 9 */
        yyjson_mut_val *params = yyjson_mut_obj_add_arr(doc, type, "params");
        yyjson_mut_arr_add_uint(doc, params, i + 2);
        yyjson_mut_arr_add_uint(doc, params, 7);
    }
    yyjson_mut_obj_remove_key(root, "sites");
    yyjson_mut_val *sites = yyjson_mut_obj_add_arr(doc, root, "sites");
    const char *chain_sites[] = {strstr(source, "make('left')"), strstr(source, "make('right')")};
    const char *callback_sites[] = {strstr(source, callback), NULL};
    ASSERT_NOT_NULL(callback_sites[0]);
    callback_sites[1] = strstr(callback_sites[0] + strlen(callback), callback);
    ASSERT_NOT_NULL(callback_sites[1]);
    for (size_t i = 0; i < 2; i++) {
        ASSERT_NOT_NULL(chain_sites[i]);
        yyjson_mut_val *site = projection_type_site(doc, sites, &fixture, source, chain_sites[i],
                                                    strlen(i ? "make('right')" : "make('left')"), 4);
        yyjson_mut_obj_add_uint(doc, site, "signature", i + 4);
        site = projection_type_site(doc, sites, &fixture, source, callback_sites[i],
                                     strlen(callback), 4);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, site, "arguments"), 0);
        yyjson_mut_val *context = yyjson_mut_arr_add_obj(
            doc, yyjson_mut_obj_add_arr(doc, site, "contextual_params"));
        yyjson_mut_obj_add_uint(doc, context, "argument", 0);
        yyjson_mut_obj_add_uint(doc, context, "type", i + 8);
        yyjson_mut_val *params = yyjson_mut_obj_add_arr(doc, context, "parameters");
        const char *names[] = {"value", "cb"};
        for (size_t p = 0; p < 2; p++) {
            yyjson_mut_val *param = yyjson_mut_arr_add_obj(doc, params);
            yyjson_mut_obj_add_str(doc, param, "name", names[p]);
            yyjson_mut_obj_add_uint(doc, param, "type", p ? 7 : i + 2);
        }
    }
    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    ASSERT_NOT_NULL(json);
    char error[256];
    CBMCompilerFacts *facts = cbm_compiler_facts_parse(json, strlen(json), fixture.root,
        "typescript", inputs, 3, fixture.graph, error, sizeof(error));
    if (!facts)
        printf("  type consumption fixture rejected: %s\n", error);
    ASSERT_NOT_NULL(facts);
    free(json);
    for (size_t i = 0; i < 2; i++) {
        const CBMType *type = cbm_compiler_facts_type(facts, i + 2);
        ASSERT_NOT_NULL(type);
        ASSERT_EQ(type->kind, CBM_TYPE_NAMED);
        ASSERT_STR_EQ(type->data.named.qualified_name, type_qns[i]);
    }

    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry registry;
    cbm_registry_init(&registry, &arena);
    const CBMType *void_type = cbm_type_builtin(&arena, "void");
    const CBMType *returns_void[] = {void_type, NULL};
    const CBMType *plain_function = cbm_type_func(&arena, NULL, NULL, returns_void);
    for (size_t i = 0; i < 3; i++) {
        cbm_registry_add_type(&registry, (CBMRegisteredType){
            .qualified_name = type_qns[i], .short_name = "Same"});
        cbm_registry_add_func(&registry, (CBMRegisteredFunc){
            .qualified_name = method_qns[i], .receiver_type = type_qns[i],
            .short_name = "run", .signature = plain_function, .min_params = 0});
    }
    const CBMType *wrong = cbm_type_named(&arena, type_qns[2]);
    const CBMType *native_returns[] = {wrong, NULL};
    const CBMType *make_params[] = {cbm_type_builtin(&arena, "string"), NULL};
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "fixture.make", .short_name = "make", .min_params = 1,
        .signature = cbm_type_func(&arena, NULL, make_params, native_returns)});
    const CBMType *callback_params[] = {wrong, plain_function, NULL};
    const CBMType *each_params[] = {
        cbm_type_func(&arena, NULL, callback_params, returns_void), NULL};
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "fixture.each", .short_name = "each", .min_params = 1,
        .signature = cbm_type_func(&arena, NULL, each_params, returns_void)});
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "fixture.cb", .short_name = "cb", .signature = plain_function,
        .min_params = 0});
    cbm_registry_finalize(&registry);
    registry.read_only = true;
    CBMTypeRegistry before = registry;
    CBMRegisteredFunc before_funcs[6];
    CBMRegisteredType before_types[3];
    ASSERT_EQ(registry.func_count, 6);
    ASSERT_EQ(registry.type_count, 3);
    memcpy(before_funcs, registry.funcs, sizeof(before_funcs));
    memcpy(before_types, registry.types, sizeof(before_types));
    char wrong_hash[65];
    memcpy(wrong_hash, fixture.hash, sizeof(wrong_hash));
    wrong_hash[0] = wrong_hash[0] == '0' ? '1' : '0';
    for (int mode = 0; mode < 3; mode++) {
        CBMArena scratch;
        cbm_arena_init(&scratch);
        CBMResolvedCallArray out = {0};
        cbm_run_ts_lsp_cross_with_compiler(&scratch, source, (int)strlen(source), "fixture",
            false, false, false, &registry, NULL, 0, NULL, NULL, 0, NULL, &out,
            mode == 0 ? NULL : facts, fixture.path, mode == 2 ? wrong_hash : fixture.hash, NULL);
        for (size_t i = 0; i < 2; i++) {
            const char *positions[] = {chain_sites[i], strstr(callback_sites[i], "value.run()")};
            size_t lengths[] = {strlen(i ? "make('right').run()" : "make('left').run()"),
                                 strlen("value.run()")};
            for (size_t p = 0; p < 2; p++) {
                ASSERT_NULL(cbm_compiler_facts_find(facts, fixture.path, fixture.hash,
                    (uint32_t)(positions[p] - source),
                    (uint32_t)(positions[p] - source + lengths[p])));
                const CBMResolvedCall *row = projection_native_site(
                    &out, source, positions[p], lengths[p]);
                ASSERT_NOT_NULL(row);
                ASSERT_TRUE(row->confidence > 0);
                ASSERT_STR_EQ(row->callee_qn, method_qns[mode == 1 ? i : 2]);
                ASSERT_STR_EQ(row->strategy, "lsp_ts_method");
            }
            const CBMResolvedCall *dynamic = projection_native_site(
                &out, source, strstr(callback_sites[i], "cb()"), strlen("cb()"));
            ASSERT_NOT_NULL(dynamic);
            ASSERT_TRUE(dynamic->confidence == 0);
            ASSERT_STR_EQ(dynamic->reason, "dynamic_callable_target_unknown");
        }
        ASSERT_TRUE(registry.read_only);
        ASSERT_EQ(memcmp(&registry, &before, sizeof(registry)), 0);
        ASSERT_EQ(memcmp(registry.funcs, before_funcs, sizeof(before_funcs)), 0);
        ASSERT_EQ(memcmp(registry.types, before_types, sizeof(before_types)), 0);
        cbm_arena_destroy(&scratch);
    }
    cbm_arena_destroy(&arena);
    cbm_compiler_facts_free(facts);
    projection_free(&fixture);
    PASS();
}

TEST(compiler_projection_external_architecture_requires_exact_raw_identity) {
    ProjectionFixture fixture;
    ASSERT_TRUE(projection_fixture(&fixture, true));
    int64_t caller = cbm_gbuf_upsert_node(fixture.graph, "Function", "Caller", "fixture.Caller",
                                          fixture.path, 1, 1, "{}");
    ASSERT_TRUE(caller > 0);
    const cbm_gbuf_node_t *source = cbm_gbuf_find_by_id(fixture.graph, caller);
    CBMCall original = fixture.result.calls.items[0];
    original.requires_lsp_resolution = true;
    original.first_string_arg = "git";
    CBMResolvedCall original_row = fixture.result.resolved_calls.items[0];
    original_row.callee_qn = "os/exec.Command";
    original_row.strategy = "lsp_compiler_external";
    original_row.reason = original.callee_name;
    original_row.confidence = 0;
    for (int mode = 0; mode < 9; mode++) {
        CBMCall call = original;
        CBMResolvedCall rows[2] = {original_row, original_row};
        CBMResolvedCallArray resolved = {.items = rows, .count = mode == 8 ? 2 : 1};
        switch (mode) {
        case 0: call.requires_lsp_resolution = false; break;
        case 1: call.source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED; break;
        case 2: rows[0].site_start_byte = rows[0].site_end_byte = 0; break;
        case 3: rows[0].source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED; break;
        case 4: rows[0].strategy = "lsp_unresolved"; break;
        case 5: rows[0].reason = "Other"; break;
        case 6: rows[0].caller_qn = "fixture.Other"; break;
        case 7: rows[0].kind = CBM_RESOLVED_CALL_REFERENCE; break;
        case 8: rows[1].callee_qn = "example.org/library.Command"; break;
        }
        CBMCallEvidence evidence = {0};
        ASSERT_FALSE(cbm_pipeline_emit_compiler_external(
            fixture.graph, source, &call, &resolved, "fixture", NULL, fixture.graph,
            NULL, NULL, 0, "", CBM_LANG_GO, &evidence));
        ASSERT_NULL(cbm_gbuf_find_by_qn(fixture.graph, "__process__git"));
        ASSERT_FALSE(evidence.calls_emitted);
    }
    projection_free(&fixture);
    PASS();
}

TEST(compiler_projection_go_route_handles_only_exact_callback) {
    const char *source =
        "package fixture\nimport \"net/http\"\n"
        "func Target(http.ResponseWriter, *http.Request) {}\n"
        "func Caller() { http.HandleFunc(\"POST /exact/{token}\", Target) }\n"
        "func Shadowed() {\n"
        "  Target := func(http.ResponseWriter, *http.Request) {}\n"
        "  http.HandleFunc(\"POST /exact/{token}\", Target)\n"
        "}\n// Target()\n";
    const char *callee = "http.HandleFunc", *pattern = "POST /exact/{token}";
    for (int mode = 0; mode < 5; mode++) {
        ProjectionFixture fixture;
        ASSERT_TRUE(projection_fixture(&fixture, true));
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, fixture.path), source), 0);
        cbm_sha256_hex(source, strlen(source), fixture.hash);
        fixture.input = (CBMCompilerInput){fixture.path, fixture.hash, strlen(source)};
        memcpy(fixture.result.raw_source_sha256, fixture.hash, sizeof(fixture.hash));
        cbm_gbuf_free(fixture.graph);
        fixture.graph = cbm_gbuf_new("fixture", fixture.root);
        ASSERT_NOT_NULL(fixture.graph);
        ASSERT_TRUE(projection_declaration(fixture.graph, NULL, NULL, fixture.path, fixture.hash,
                                           source, "Target", "fixture.Target",
                                           mode == 4 ? "Class" : "Function"));

        free(fixture.json);
        fixture.json = test_compiler_facts_fixture_json(fixture.root, true, fixture.path,
                                                        fixture.hash);
        ASSERT_NOT_NULL(fixture.json);
        yyjson_doc *seed = yyjson_read(fixture.json, strlen(fixture.json), 0);
        ASSERT_NOT_NULL(seed);
        yyjson_mut_doc *doc = yyjson_doc_mut_copy(seed, NULL);
        yyjson_doc_free(seed);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *api = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "symbols"));
        yyjson_mut_obj_add_uint(doc, api, "id", 2);
        yyjson_mut_obj_add_str(doc, api, "package", "net/http");
        yyjson_mut_obj_add_str(doc, api, "kind", "function");
        yyjson_mut_obj_add_str(doc, api, "name", "HandleFunc");
        yyjson_mut_obj_add_bool(doc, api, "internal", false);
        yyjson_mut_obj_add_uint(doc, api, "type", 1);
        yyjson_mut_obj_add_str(doc, api, "location_status", "export_only");
        const char *spelling = strstr(source, callee);
        if (mode == 1)
            spelling = strstr(spelling + strlen(callee), callee);
        ASSERT_NOT_NULL(spelling);
        uint32_t start = (uint32_t)(spelling - source);
        uint32_t end = (uint32_t)(strchr(spelling, ')') - source + 1);
        yyjson_mut_val *sites = yyjson_mut_obj_get(root, "sites");
        yyjson_mut_val *site = yyjson_mut_arr_get(sites, 0);
        const char *keys[] = {"start", "end", "callee_start", "callee_end", "target_symbol"};
        uint64_t values[] = {start, end, start, start + strlen(callee), 2};
        for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) {
            yyjson_mut_obj_remove_key(site, keys[i]);
            yyjson_mut_obj_add_uint(doc, site, keys[i], values[i]);
        }
        yyjson_mut_obj_remove_key(site, "target_package");
        yyjson_mut_obj_add_str(doc, site, "target_package", "net/http");
        if (mode == 3)
            yyjson_mut_arr_add_val(sites, yyjson_mut_val_mut_copy(doc, site));
        if (mode != 1)
            yyjson_mut_obj_add_uint(doc, site, "handler_symbol", mode == 2 ? 3 : 1);
        char *json = yyjson_mut_write(doc, 0, NULL);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = projection_parse(&fixture, true, json);
        if (mode == 2) {
            ASSERT_NULL(facts);
        } else {
            ASSERT_NOT_NULL(facts);
            const char *caller_qn = mode == 1 ? "fixture.Shadowed" : "fixture.Caller";
            int64_t caller = cbm_gbuf_upsert_node(fixture.graph, "Function",
                mode == 1 ? "Shadowed" : "Caller", caller_qn, fixture.path, 4, 4, "{}");
            ASSERT_TRUE(caller > 0);
            CBMCallArg args[] = {{.index = 0, .value = pattern}, {.index = 1, .expr = "Target"}};
            CBMCall *call = &fixture.result.calls.items[0];
            *call = (CBMCall){.callee_name = callee, .enclosing_func_qn = caller_qn, .args = args,
                              .arg_count = 2, .second_arg_name = "Target",
                              .site_start_byte = start, .site_end_byte = end};
            fixture.result.resolved_calls.count = 0;
            ASSERT_TRUE(cbm_pxc_apply_compiler_facts(facts, &fixture.result, fixture.path));
            cbm_compiler_facts_free(facts);
            cbm_registry_t *registry = cbm_registry_new();
            ASSERT_NOT_NULL(registry);
            cbm_registry_add(registry, "Target", "fixture.Target", "Function", false);
            CBMCallEvidence evidence = {0};
            ASSERT_TRUE(cbm_pipeline_emit_compiler_external(
                fixture.graph, cbm_gbuf_find_by_id(fixture.graph, caller), call,
                &fixture.result.resolved_calls, "fixture", registry, fixture.graph,
                NULL, NULL, 0, "", CBM_LANG_GO, &evidence));
            cbm_registry_free(registry);
            ASSERT_TRUE(evidence.calls_emitted);
            const cbm_gbuf_node_t *route =
                cbm_gbuf_find_by_qn(fixture.graph, "__route__POST__/exact/{}");
            ASSERT_NOT_NULL(route);
            const cbm_gbuf_edge_t **edges = NULL;
            int count = 0;
            cbm_gbuf_find_edges_by_target_type(fixture.graph, route->id, "HANDLES", &edges, &count);
            ASSERT_EQ(count, mode == 0 ? 1 : 0);
            if (count) {
                ASSERT_EQ(edges[0]->source_id, cbm_gbuf_find_by_qn(fixture.graph, "fixture.Target")->id);
                ASSERT_STR_EQ(edges[0]->properties_json, "{\"handler\":\"fixture.Target\"}");
            }
        }
        free(json);
        yyjson_mut_doc_free(doc);
        projection_free(&fixture);
    }
    PASS();
}

TEST(compiler_projection_preseed_keeps_go_resolver_properties) {
    static const struct {
        const char *label;
        const char *qn;
        const char *property;
    } nodes[] = {
        {"Interface", "fixture.Client", "\"" CBM_PROP_GRPC_SERVICE "\":\"Fixture\""},
        {"Struct", "fixture.Server", "\"" CBM_PROP_GRPC_SERVES "\":[\"Fixture\"]"},
        {"Struct", "fixture.Custom", "\"base_classes\":[\"Embedded\"]"},
        {"Field", "fixture.Server.Handler", "\"return_type\":\"http.Handler\""},
    };
    const char *declaration = "\"name_start_byte\":9,\"name_end_byte\":15,\"name_source_origin\":0,"
                              "\"source_sha256\":\"fixture-hash\",\"decl_ambiguous\":false";
    cbm_gbuf_t *graph = cbm_gbuf_new("fixture", "/tmp");
    ASSERT_NOT_NULL(graph);
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        char props[256];
        int len = snprintf(props, sizeof(props), "{%s,%s}", declaration, nodes[i].property);
        ASSERT_TRUE(len > 0 && (size_t)len < sizeof(props));
        ASSERT_GT(cbm_gbuf_upsert_node(graph, nodes[i].label, nodes[i].qn, nodes[i].qn,
                                       "fixture.go", 1, 1, props),
                  0);
    }
    cbm_store_t *store = cbm_store_open_memory();
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_gbuf_flush_to_store(graph, store), 0);
    cbm_gbuf_t *proxy = cbm_gbuf_new("fixture", "/tmp");
    ASSERT_NOT_NULL(proxy);
    ASSERT_GT(cbm_delta_preseed(store, "fixture", proxy), 0);
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(proxy, nodes[i].qn);
        ASSERT_NOT_NULL(node);
        ASSERT_NOT_NULL(strstr(node->properties_json, "\"name_start_byte\":9"));
        ASSERT_NOT_NULL(strstr(node->properties_json, "\"source_sha256\":\"fixture-hash\""));
        ASSERT_NOT_NULL(strstr(node->properties_json, nodes[i].property));
    }
    cbm_gbuf_free(proxy);
    cbm_store_close(store);
    cbm_gbuf_free(graph);
    PASS();
}

SUITE(compiler_projection) {
    RUN_TEST(compiler_projection_replaces_wrong_evidence_and_joins_alias);
    RUN_TEST(compiler_projection_known_non_calls_preserve_carriers_without_diagnostics);
    RUN_TEST(compiler_projection_preserves_semantic_only_occurrences);
    RUN_TEST(compiler_projection_rejects_changed_source_and_other_representation);
    RUN_TEST(compiler_projection_dynamic_and_external_never_use_short_names);
    RUN_TEST(compiler_projection_unknown_preserves_only_exact_native_dynamic_evidence);
    RUN_TEST(compiler_projection_unmapped_declaration_blocks_old_target);
    RUN_TEST(compiler_projection_go_physical_identity_preserves_conflicts);
    RUN_TEST(compiler_projection_go_target_requires_exact_package_membership);
    RUN_TEST(compiler_projection_go_physical_caller_preserves_self_identity);
    RUN_TEST(compiler_projection_go_package_call_uses_file_owner);
    RUN_TEST(compiler_projection_go_raw_inventory_and_caller_binding_fail_closed);
    RUN_TEST(compiler_projection_nested_occurrences_keep_distinct_dispatch);
    RUN_TEST(compiler_projection_native_types_drive_chains_and_contextual_callbacks);
    RUN_TEST(compiler_projection_external_architecture_requires_exact_raw_identity);
    RUN_TEST(compiler_projection_go_route_handles_only_exact_callback);
    RUN_TEST(compiler_projection_preseed_keeps_go_resolver_properties);
}
