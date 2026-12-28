TEST(c_split_branches_keep_call_spans_and_scope) {
    static const char source[] =
        "void one(void) {\n"
        "#if defined(FEATURE) && FEATURE\n"
        " if (choose()) { fast(); } else\n"
        "#endif\n"
        " { fallback(); }\n"
        "}\n"
        "void two(void) {\r\n"
        "#ifdef FEATURE\r\n"
        " if (ready())\r\n"
        "#endif\r\n"
        " finish();\r\n"
        "}\r\n"
        "void three(void) {\n"
        " if (primary()) { apply(); }\n"
        "#ifndef FEATURE\n"
        " else if (secondary()) { skip(); }\n"
        "#endif\n"
        " done();\n"
        "}";
    static const struct {
        const char *name;
        int line;
    } calls[] = {{"choose", 3}, {"fast", 3}, {"fallback", 5}, {"ready", 9}, {"finish", 11},
                 {"primary", 14}, {"apply", 14}, {"secondary", 16}, {"skip", 16}, {"done", 18}};
    CBMFileResult *result = do_extract(source, CBM_LANG_C, "split.c");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->tree_has_error);
    ASSERT_FALSE(result->parse_incomplete);
    ASSERT_TRUE(has_def(result, "one"));
    ASSERT_TRUE(has_def(result, "two"));
    ASSERT_TRUE(has_def(result, "three"));
    const char *guard = source;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *use = &result->usages.items[i];
        if (use->source_origin != CBM_SOURCE_ORIGIN_RAW || strcmp(use->ref_name, "FEATURE"))
            continue;
        guard = strstr(guard, "FEATURE");
        ASSERT_NOT_NULL(guard);
        ASSERT_EQ(use->site_start_byte, (uint32_t)(guard - source));
        ASSERT_EQ(use->site_end_byte, use->site_start_byte + strlen("FEATURE"));
        const char *owner = guard < strstr(source, "void two") ? ".one" :
                            guard < strstr(source, "void three") ? ".two" : ".three";
        ASSERT_NOT_NULL(use->enclosing_func_qn);
        ASSERT_NOT_NULL(strstr(use->enclosing_func_qn, owner));
        guard += strlen("FEATURE");
    }
    ASSERT_TRUE(strstr(guard, "FEATURE") == NULL);
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        const char *at = strstr(source, calls[i].name);
        ASSERT_NOT_NULL(at);
        int seen = 0;
        for (int j = 0; j < result->calls.count; j++) {
            const CBMCall *call = &result->calls.items[j];
            if (!call->callee_name || strcmp(call->callee_name, calls[i].name) ||
                call->source_origin != CBM_SOURCE_ORIGIN_RAW)
                continue;
            ASSERT_EQ(call->start_line, calls[i].line);
            ASSERT_EQ(call->site_start_byte, (uint32_t)(at - source));
            ASSERT_EQ(call->site_end_byte, (uint32_t)(at - source + strlen(calls[i].name) + 2));
            const char *function = calls[i].line < 7 ? "one" : calls[i].line < 13 ? "two" : "three";
            const char *scope = NULL;
            for (int k = 0; k < result->defs.count; k++) {
                const CBMDefinition *def = &result->defs.items[k];
                if (def->name && !strcmp(def->name, function))
                    scope = def->qualified_name;
            }
            ASSERT_NOT_NULL(scope);
            ASSERT_NOT_NULL(call->enclosing_func_qn);
            ASSERT_STR_EQ(call->enclosing_func_qn, scope);
            seen++;
        }
        ASSERT_EQ(seen, 1);
    }
    cbm_free_result(result);
    PASS();
}

TEST(c_split_branches_preserve_unrelated_and_unproven_errors) {
    const char *array = "const char *items[] = { \"first\",\n"
                        "#ifndef SKIP\n \"second\", \"third\",\n#endif\n};\n";
    CBMFileResult *items = do_extract(array, CBM_LANG_C, "items.c");
    ASSERT_NOT_NULL(items);
    ASSERT_FALSE(items->tree_has_error);
    ASSERT_TRUE(has_def(items, "items"));
    cbm_free_result(items);
    const char *decl = "void f(void) {\n#ifdef F\n int fail = probe();\n"
                       " if (fail) { skip(); } else\n#endif\n { work(); }\n}\n";
    items = do_extract(decl, CBM_LANG_C, "probe.c");
    ASSERT_NOT_NULL(items);
    ASSERT_FALSE(items->tree_has_error);
    cbm_free_result(items);
    const char *mixed = "void f(void) {\n#ifdef F\n if (check())\n#endif\n work();\n}\n"
                        "void damaged(void) { int data = ; }\n";
    CBMFileResult *result = do_extract(mixed, CBM_LANG_C, "split_damage.c");
    ASSERT_NOT_NULL(result);
    ASSERT_TRUE(result->parse_incomplete);
    ASSERT_FALSE(ranges_cover_line(result->error_ranges, 3));
    ASSERT_TRUE(ranges_cover_line(result->error_ranges, 7));
    cbm_free_result(result);

    const char *invalid[] = {
        "const char *a[] = { \"a\",\n#ifdef F\n \"b\",,\n#endif\n \"c\" };\n",
        "void f(void) {\n#ifdef F\n if (check())\n#endif\n}\n",
        "void f(void) {\n#ifdef F\n if (check())\n work();\n}\n",
        "void f(void) {\n#if 0\n if (check())\n#endif\n work();\n}\n",
        "void f(void) {\n#ifdef F\n if (check())\n#else\n if (\n#endif\n work();\n}\n",
    };
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_C)));
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        TSTree *tree = cbm_parse_source(parser, invalid[i], (uint32_t)strlen(invalid[i]),
                                        (TSParseOptions){0});
        ASSERT_NOT_NULL(tree);
        ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(tree)));
        ts_tree_delete(tree);
    }
    ts_parser_delete(parser);
    PASS();
}
