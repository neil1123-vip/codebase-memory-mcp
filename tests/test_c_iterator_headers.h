#ifndef TEST_C_ITERATOR_HEADERS_H
#define TEST_C_ITERATOR_HEADERS_H

#include "test_helpers.h"

static const char iterator_bridge[] = "#ifndef ITERATOR_BRIDGE_H\n"
                                      "#define ITERATOR_BRIDGE_H\n"
                                      "#include <yyjson/yyjson.h>\n"
                                      "#endif\n";
static const char *const iterator_paths[] = {"src/mod/bridge.h", NULL};
static const char *const iterator_shadow_paths[] = {
    "src/mod/bridge.h", "src/mod/mod/bridge.h", NULL};
static const char *const iterator_unindexed_paths[] = {NULL};
static const char *const iterator_chain[] = {"src/mod/bridge.h", "src/mod/json.h", NULL};
static const char *const iterator_override_paths[] = {
    "src/mod/bridge.h", "src/mod/override.h", NULL};

static bool iterator_indexed(const void *data, const char *path) {
    const char *const *paths = data;
    for (; *paths; ++paths) {
        if (!strcmp(*paths, path))
            return true;
    }
    return false;
}

static CBMFileResult *iterator_extract_with_bridge(const char *source, const char *bridge,
                                                  const char *const *indexed,
                                                  const char **defines) {
    char *root = th_mktempdir("cbm-iterator-headers");
    if (!root)
        return NULL;
    CBMFileResult *r = NULL;
    if (th_write_file(TH_PATH(root, "src/mod/bridge.h"), bridge) == 0 &&
        (indexed != iterator_chain ||
         th_write_file(TH_PATH(root, "src/mod/json.h"), iterator_bridge) == 0) &&
        (indexed != iterator_override_paths ||
         th_write_file(TH_PATH(root, "src/mod/override.h"),
                       "#undef yyjson_arr_foreach\n"
                       "#define yyjson_arr_foreach(a,i,n,v) if (0)\n") == 0) &&
        (indexed != iterator_shadow_paths ||
         th_write_file(TH_PATH(root, "src/mod/mod/bridge.h"), "typedef int unrelated;\n") == 0)) {
        const CBMIncludeScope scope = {
            .root = root, .is_indexed = iterator_indexed, .userdata = indexed};
        r = cbm_extract_file_ex_with_tests(source, (int)strlen(source), CBM_LANG_C, "covproj",
                                           "src/mod/main.c", 0, defines, NULL, NULL, NULL, NULL,
                                           &scope);
    }
    th_cleanup(root);
    return r;
}

static bool iterator_includes(const CBMFileResult *r, const char *path) {
    for (const char **p = r->included_files; p && *p; ++p) {
        if (!strcmp(*p, path))
            return true;
    }
    return false;
}

TEST(c_foreach_macro_follows_indexed_wrapper) {
    const char *headers[] = {"mod/bridge.h", "bridge.h", "mod/bridge.h", "bridge.h"};
    const struct {
        const char *source;
        const char *callee;
        int line;
        int depth;
    } calls[] = {
        {"yyjson_arr_foreach(get_array(), i, n, v)", "yyjson_arr_foreach", 3, 0},
        {"get_array()", "get_array", 3, 0},
        {"work_block(v)", "work_block", 3, 1},
        {"yyjson_arr_foreach(a, i, n, v)", "yyjson_arr_foreach", 4, 0},
        {"work_single(v)", "work_single", 4, 1},
        {"yyjson_arr_foreach(b, i, n, v)", "yyjson_arr_foreach", 5, 0},
        {"should_stop(v)", "should_stop", 5, 1},
        {"report(v)", "report", 5, 1},
        {"yyjson_arr_foreach(c, i, n, v)", "yyjson_arr_foreach", 6, 0},
        {"measure(v)", "measure", 6, 1},
        {"item(v)", "item", 7, 1},
        {"finish()", "finish", 8, 0},
    };
    for (size_t h = 0; h < sizeof(headers) / sizeof(headers[0]); ++h) {
        const char *prefix = h == 3 ? "#if 0\n#include \"bridge.h\"\n#endif\n" : "";
        char source[512];
        int bytes = snprintf(source, sizeof(source),
                             "%s#include \"%s\"\n"
                             "void f(void) {\n"
                             "  yyjson_arr_foreach(get_array(), i, n, v) { work_block(v); }\n"
                             "  yyjson_arr_foreach(a, i, n, v) work_single(v);\n"
                             "  yyjson_arr_foreach(b, i, n, v) if (should_stop(v)) report(v);\n"
                             "  yyjson_arr_foreach(c, i, n, v) total += measure(v);\n"
                             "  yyjson_arr_foreach(d, i, n, v) out->values[i] = item(v);\n"
                             "  finish();\n"
                             "}\n",
                             prefix, headers[h]);
        ASSERT_TRUE(bytes > 0 && (size_t)bytes < sizeof(source));
        CBMFileResult *r = h == 2
            ? iterator_extract_with_bridge(source, "#include \"mod/json.h\"\n", iterator_chain, NULL)
            : iterator_extract_with_bridge(source, iterator_bridge, iterator_paths, NULL);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_FALSE(r->parse_incomplete);
        ASSERT_TRUE(iterator_includes(r, "src/mod/bridge.h"));
        if (h == 2)
            ASSERT_TRUE(iterator_includes(r, "src/mod/json.h"));
        for (size_t j = 0; j < sizeof(calls) / sizeof(calls[0]); ++j) {
            const char *pos = strstr(source, calls[j].source);
            ASSERT_NOT_NULL(pos);
            uint32_t start = (uint32_t)(pos - source);
            int found = 0;
            for (int i = 0; i < r->calls.count; ++i) {
                const CBMCall *call = &r->calls.items[i];
                if (call->source_origin != CBM_SOURCE_ORIGIN_RAW || call->site_start_byte != start)
                    continue;
                ASSERT_STR_EQ(call->callee_name, calls[j].callee);
                ASSERT_EQ(call->start_line, calls[j].line + (h == 3 ? 3 : 0));
                ASSERT_EQ(call->site_end_byte, start + strlen(calls[j].source));
                ASSERT_EQ(call->loop_depth, calls[j].depth);
                found++;
            }
            ASSERT_EQ(found, 1);
        }
        cbm_free_result(r);
    }
    PASS();
}

TEST(c_foreach_macro_rejects_unproven_wrapper) {
    const char *source = "#include \"mod/bridge.h\"\n"
                         "void f(void) {\n"
                         "  yyjson_arr_foreach(a, i, n, v) { work(v); }\n"
                         "}\n";
    const char *bridge_disabled[] = {"ITERATOR_BRIDGE_H=1", NULL};
    const char *yyjson_disabled[] = {"YYJSON_H=1", NULL};
    const struct {
        const char *bridge;
        const char *const *indexed;
        const char **defines;
    } cases[] = {
        {"#if 0\n#include <yyjson/yyjson.h>\n#endif\n", iterator_paths, NULL},
        {"#ifndef G\n#define G\n#else\n#define G\n#include <yyjson.h>\n#endif\n",
         iterator_paths, NULL},
        {"#include \"yyjson.h\"\n", iterator_paths, NULL},
        {"#if 0\n#include \"mod/json.h\"\n#endif\n", iterator_chain, NULL},
        {"#define ITERATOR_BRIDGE_H\n#include \"mod/json.h\"\n", iterator_chain, NULL},
        {"#include <yyjson/yyjson.h>\n"
         "#undef yyjson_arr_foreach\n"
         "#define yyjson_arr_foreach(a,i,n,v) other(a,i,n,v)\n", iterator_paths, NULL},
        {"#include <yyjson/yyjson.h>\n#if 1\n#include \"mod/override.h\"\n#endif\n",
         iterator_override_paths, NULL},
        {"#include <yyjson/yyjson.h>\n#define PATCH \"override.h\"\n#include PATCH\n",
         iterator_override_paths, NULL},
        {iterator_bridge, iterator_shadow_paths, NULL},
        {iterator_bridge, iterator_unindexed_paths, NULL},
        {iterator_bridge, iterator_paths, bridge_disabled},
        {iterator_bridge, iterator_paths, yyjson_disabled},
    };
    for (size_t j = 0; j < sizeof(cases) / sizeof(cases[0]); ++j) {
        CBMFileResult *r = iterator_extract_with_bridge(source, cases[j].bridge, cases[j].indexed,
                                                      cases[j].defines);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_TRUE(r->parse_incomplete);
        ASSERT_TRUE(ranges_cover_line(r->error_ranges, 3));
        if (cases[j].indexed == iterator_shadow_paths) {
            ASSERT_TRUE(iterator_includes(r, "src/mod/mod/bridge.h"));
            ASSERT_FALSE(iterator_includes(r, "src/mod/bridge.h"));
        }
        if (cases[j].indexed == iterator_unindexed_paths)
            ASSERT_FALSE(iterator_includes(r, "src/mod/bridge.h"));
        if (cases[j].indexed == iterator_override_paths && strstr(cases[j].bridge, "#if 1"))
            ASSERT_TRUE(iterator_includes(r, "src/mod/override.h"));
        int found = 0;
        for (int i = 0; i < r->calls.count; ++i) {
            const CBMCall *call = &r->calls.items[i];
            if (call->source_origin == CBM_SOURCE_ORIGIN_RAW && call->callee_name &&
                !strcmp(call->callee_name, "work")) {
                ASSERT_EQ(call->loop_depth, 0);
                found++;
            }
        }
        ASSERT_EQ(found, 1);
        cbm_free_result(r);
    }
    PASS();
}

#endif
