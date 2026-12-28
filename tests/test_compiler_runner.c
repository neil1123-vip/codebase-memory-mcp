#include "test_framework.h"
#include "test_helpers.h"

#include "foundation/compat_thread.h"
#include "foundation/mem_core.h"
#include "foundation/sha256.h"
#include "foundation/win_utf8.h"
#include "pipeline/compiler_runner.h"
#include "pipeline/pass_lsp_cross.h"
#include "ui/http_server.h"

#ifdef _WIN32
#include <shellapi.h>
#endif

extern char *test_compiler_facts_fixture_json(const char *root, bool go, const char *path,
                                              const char *sha256);
extern char *test_compiler_facts_local_targets_json(const char *json, uint32_t scope_start,
                                                   uint32_t scope_end, uint32_t diagnostic_start,
                                                   uint32_t diagnostic_end);
extern char *test_compiler_facts_ts_chunk_index(const char *json, const char *directory);
extern char *test_compiler_facts_ts_proof_index(const char *json, const char *directory);
extern char *test_compiler_facts_ts_proof_without_target(const char *json, const char *directory);

static const char runner_source[] =
    "// \xe4\xb8\xad\xe6\x96\x87\nfunction Target() {}\nfunction Caller() { Target(); }\n";
static const char *const runner_env[] = {
    "CBM_GO_FACTS_HELPER", "CBM_TS_FACTS_HELPER", "CBM_NODE_COMMAND",
    "CBM_TYPESCRIPT_PATH", "CBM_CACHE_DIR",       "CBM_COMPILER_RUNNER_TEST_MODE",
    "CBM_GO_FACTS_PROFILE", "CBM_TS_FACTS_PROFILE",
    "CBM_TS_FACTS_COVERAGE_ENCODING",
    "TEMP", "TMP", "TMPDIR",
};

typedef struct {
    char *saved[sizeof(runner_env) / sizeof(runner_env[0])];
    char root[4096], transport[4096], a_path[4096], b_path[4096], c_path[4096], marker[4096];
    char hash[65];
    cbm_file_info_t files[4];
    cbm_gbuf_t *graph;
    char self[4096];
    uint32_t call_start;
} RunnerFixture;

static void runner_save_env(RunnerFixture *fixture) {
    for (size_t i = 0; i < sizeof(runner_env) / sizeof(runner_env[0]); i++) {
        fixture->saved[i] = cbm_env_dup(runner_env[i]);
        (void)cbm_unsetenv(runner_env[i]);
    }
}

static void runner_fixture_free(RunnerFixture *fixture) {
    for (size_t i = 0; i < sizeof(runner_env) / sizeof(runner_env[0]); i++) {
        if (fixture->saved[i]) {
            (void)cbm_setenv(runner_env[i], fixture->saved[i], 1);
            cbm_free(CBM_MEM_CLASS_OTHER, fixture->saved[i]);
        } else {
            (void)cbm_unsetenv(runner_env[i]);
        }
    }
    cbm_gbuf_free(fixture->graph);
    if (fixture->root[0]) {
        th_rmtree(fixture->root);
    }
    if (fixture->transport[0]) {
        th_rmtree(fixture->transport);
    }
}

static bool runner_fixture(RunnerFixture *fixture) {
    memset(fixture, 0, sizeof(*fixture));
    runner_save_env(fixture);
    if (!cbm_mkdir_p(".tmp-resolution-tests", 0755)) {
        return false;
    }
    char pattern[] = ".tmp-resolution-tests/compiler-runner-XXXXXX";
    if (!cbm_mkdtemp(pattern) ||
        !cbm_canonical_path(pattern, fixture->root, sizeof(fixture->root))) {
        return false;
    }
    cbm_normalize_path_sep(fixture->root);
    char transport[] = ".tmp-resolution-tests/compiler-runner-transport-\xe4\xb8\xad-XXXXXX";
    if (!cbm_mkdtemp(transport) ||
        !cbm_canonical_path(transport, fixture->transport, sizeof(fixture->transport))) {
        return false;
    }
    cbm_normalize_path_sep(fixture->transport);
#ifdef _WIN32
    if (cbm_setenv("TEMP", fixture->transport, 1) != 0 ||
        cbm_setenv("TMP", fixture->transport, 1) != 0)
        return false;
#else
    if (cbm_setenv("TMPDIR", fixture->transport, 1) != 0)
        return false;
#endif
    snprintf(fixture->a_path, sizeof(fixture->a_path), "%s/a.ts", fixture->root);
    snprintf(fixture->b_path, sizeof(fixture->b_path), "%s/b.js", fixture->root);
    snprintf(fixture->c_path, sizeof(fixture->c_path), "%s/c.tsx", fixture->root);
    snprintf(fixture->marker, sizeof(fixture->marker), "%s/helper-runs.txt", fixture->root);
    if (th_write_file(fixture->a_path, runner_source) != 0 ||
        th_write_file(fixture->b_path, "export const value = 1;\n") != 0 ||
        th_write_file(fixture->c_path, "const View = () => <div/>;\n") != 0) {
        return false;
    }
    fixture->files[0] = (cbm_file_info_t){
        .path = fixture->a_path,
        .rel_path = "a.ts",
        .language = CBM_LANG_TYPESCRIPT,
    };
    fixture->files[1] = (cbm_file_info_t){
        .path = fixture->b_path,
        .rel_path = "b.js",
        .language = CBM_LANG_JAVASCRIPT,
    };
    fixture->files[2] = (cbm_file_info_t){
        .path = fixture->c_path,
        .rel_path = "c.tsx",
        .language = CBM_LANG_TSX,
    };
    fixture->files[3] = (cbm_file_info_t){
        .rel_path = "excluded.c",
        .language = CBM_LANG_C,
    };
    cbm_sha256_hex(runner_source, strlen(runner_source), fixture->hash);
    fixture->call_start = (uint32_t)(strstr(runner_source, "Target();") - runner_source);
    uint32_t name = (uint32_t)(strstr(runner_source, "Target") - runner_source);
    char properties[512];
    snprintf(properties, sizeof(properties),
             "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
             "\"source_sha256\":\"%s\"}",
             name, name + 6, fixture->hash);
    fixture->graph = cbm_gbuf_new("fixture", fixture->root);
    if (!fixture->graph ||
        !cbm_http_server_resolve_binary_path(NULL, fixture->self, sizeof(fixture->self)) ||
        !cbm_gbuf_upsert_node(fixture->graph, "Function", "Target", "fixture.Target", "a.ts", 2, 2,
                              properties)) {
        return false;
    }
    return cbm_setenv("CBM_NODE_COMMAND", fixture->self, 1) == 0 &&
           cbm_setenv("CBM_TS_FACTS_HELPER", "__cbm_compiler_runner_helper", 1) == 0 &&
           cbm_setenv("CBM_CACHE_DIR", fixture->root, 1) == 0;
}

static bool no_runner_temporary(const RunnerFixture *fixture) {
    const char *paths[] = {fixture->root, fixture->transport};
    bool clean = true;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        cbm_dir_t *directory = cbm_opendir(paths[i]);
        if (!directory)
            return false;
        cbm_dirent_t *entry;
        while ((entry = cbm_readdir(directory))) {
            if (strncmp(entry->name, ".tmp-compiler-", 14) == 0)
                clean = false;
        }
        clean = !cbm_dir_failed(directory) && clean;
        cbm_closedir(directory);
    }
    return clean;
}

static bool runner_status_is(const CBMCompilerRun *run, const char *language,
                             const char *expected) {
    const char *status = cbm_compiler_runner_status(run);
    yyjson_doc *doc = status ? yyjson_read(status, strlen(status), 0) : NULL;
    const char *actual = doc ? yyjson_get_str(yyjson_obj_get(
                                   yyjson_obj_get(yyjson_doc_get_root(doc), language), "status"))
                             : NULL;
    bool ok = actual && strcmp(actual, expected) == 0;
    yyjson_doc_free(doc);
    return ok;
}

static bool runner_status_context_is(const CBMCompilerRun *run, bool complete, bool hit) {
    const char *status = cbm_compiler_runner_status(run);
    yyjson_doc *doc = status ? yyjson_read(status, strlen(status), 0) : NULL;
    yyjson_val *language = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "typescript") : NULL;
    yyjson_val *context = yyjson_obj_get(language, "context");
    yyjson_val *cache = yyjson_obj_get(language, "cache");
    const char *tool = yyjson_get_str(yyjson_obj_get(context, "tool_version"));
    const char *key = yyjson_get_str(yyjson_obj_get(cache, "key"));
    bool ok =
        language &&
        (complete ? tool && strcmp(tool, "5.9.3") == 0 && key && strlen(key) == 64 &&
                        strspn(key, "0") == 64 && yyjson_is_bool(yyjson_obj_get(cache, "hit")) &&
                        yyjson_get_bool(yyjson_obj_get(cache, "hit")) == hit &&
                        !yyjson_obj_get(language, "types") && !yyjson_obj_get(language, "symbols")
                  : !context && !cache);
    yyjson_doc_free(doc);
    return ok;
}

static bool compiler_runner_onclick_site(const char *root, const char *path, yyjson_mut_doc *doc,
                                         bool static_target) {
    if (!path || strcmp(path, "a.js") != 0)
        return false;
    FILE *file = cbm_fopen(TH_PATH(root, path), "rb");
    if (!file)
        return false;
    char source[4096];
    size_t bytes = fread(source, 1, sizeof(source) - 1, file);
    bool valid = feof(file) && !ferror(file);
    fclose(file);
    source[bytes] = '\0';
    const char *marker = "/* new self */ ";
    const char *call = valid ? strstr(source, marker) : NULL;
    yyjson_mut_val *site = yyjson_mut_arr_get(
        yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "sites"), 0);
    if (!call || !site)
        return false;
    call += strlen(marker);
    if (strncmp(call, "draw()", sizeof("draw()") - 1) != 0)
        return false;
    uint64_t start = (uint64_t)(call - source);
    if (!yyjson_mut_set_uint(yyjson_mut_obj_get(site, "start"), start) ||
        !yyjson_mut_set_uint(yyjson_mut_obj_get(site, "end"), start + sizeof("draw()") - 1) ||
        !yyjson_mut_set_uint(yyjson_mut_obj_get(site, "callee_start"), start) ||
        !yyjson_mut_set_uint(yyjson_mut_obj_get(site, "callee_end"), start + sizeof("draw") - 1))
        return false;
    if (!static_target) {
        yyjson_mut_set_str(yyjson_mut_obj_get(site, "dispatch"), "unknown");
        yyjson_mut_obj_remove_key(site, "target_symbol");
        yyjson_mut_obj_remove_key(site, "target_package");
    }
    return true;
}

/* test_main dispatches this role before normal test startup. It is a real child
 * behind the Node argv boundary; no installed Node/TypeScript is needed here. */
int cbm_test_compiler_runner_helper(int argc, char **argv) {
    const char *root = NULL, *manifest = NULL, *chunk_directory = NULL, *profile = NULL;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--root") == 0) {
            root = argv[i + 1];
        } else if (strcmp(argv[i], "--manifest") == 0) {
            manifest = argv[i + 1];
        } else if (strcmp(argv[i], "--chunk-index-dir") == 0) {
            chunk_directory = argv[i + 1];
        } else if (strcmp(argv[i], "--profile") == 0) {
            profile = argv[i + 1];
        }
    }
#ifdef _WIN32
    /* The test runner's narrow CRT main does not preserve UTF-8 path arguments. */
    char root_utf8[4096] = {0}, manifest_utf8[4096] = {0}, chunk_utf8[4096] = {0};
    int wide_argc = 0;
    wchar_t **wide_argv = CommandLineToArgvW(GetCommandLineW(), &wide_argc);
    bool converted = wide_argv != NULL;
    for (int i = 2; converted && i + 1 < wide_argc; i += 2) {
        char *target = wcscmp(wide_argv[i], L"--root") == 0 ? root_utf8 :
                       wcscmp(wide_argv[i], L"--manifest") == 0 ? manifest_utf8 :
                       wcscmp(wide_argv[i], L"--chunk-index-dir") == 0 ? chunk_utf8 : NULL;
        if (!target)
            continue;
        char *value = cbm_wide_to_utf8(wide_argv[i + 1]);
        converted = value && strlen(value) < sizeof(root_utf8);
        if (converted)
            memcpy(target, value, strlen(value) + 1);
        free(value);
    }
    if (wide_argv)
        LocalFree(wide_argv);
    if (!converted || !root_utf8[0] || !manifest_utf8[0])
        return 71;
    root = root_utf8;
    manifest = manifest_utf8;
    chunk_directory = chunk_utf8[0] ? chunk_utf8 : NULL;
#endif
    if (!root || !manifest) {
        return 71;
    }
    const char *mode = getenv("CBM_COMPILER_RUNNER_TEST_MODE");
    bool internal_transport = mode && strcmp(mode, "internal_transport") == 0;
    char temporary_base[4096], expected[4096], actual[4096], prefix[4096];
#ifdef _WIN32
    const char *temporary =
        cbm_native_getenv("TEMP", temporary_base, sizeof(temporary_base), "");
#else
    const char *temporary =
        cbm_native_getenv("TMPDIR", temporary_base, sizeof(temporary_base), "");
#endif
    if (!temporary || !*temporary ||
        !cbm_canonical_path(temporary, expected, sizeof(expected)) ||
        !cbm_canonical_path(manifest, actual, sizeof(actual)))
        return 78;
    cbm_normalize_path_sep(expected);
    cbm_normalize_path_sep(actual);
    snprintf(prefix, sizeof(prefix), "%s/.tmp-compiler-", expected);
    if (strncmp(actual, prefix, strlen(prefix)) != 0 ||
        (!internal_transport && strncmp(actual, root, strlen(root)) == 0 &&
         actual[strlen(root)] == '/'))
        return 78;
    char marker[4096];
    snprintf(marker, sizeof(marker), "%s/helper-runs.txt", root);
    FILE *marker_file = cbm_fopen(marker, "ab");
    if (!marker_file) {
        return 72;
    }
    bool marked = fputs("run\n", marker_file) >= 0;
    marked = fclose(marker_file) == 0 && marked;
    if (!marked) {
        return 73;
    }
    bool proof_index = mode && strncmp(mode, "proof_index", 11) == 0;
    if (proof_index && (!profile || strcmp(profile, "proof_index_v1") != 0))
        return 81;
    const char *coverage_encoding = getenv("CBM_TS_FACTS_COVERAGE_ENCODING");
    if (strcmp(coverage_encoding ? coverage_encoding : "",
            profile && strcmp(profile, "proof_index_v1") == 0 ? "indexed_file_v1" : "") != 0)
        return 82;
    bool onclick = mode && (strncmp(mode, "file_index_onclick_", sizeof("file_index_onclick_") - 1) == 0 ||
                            strcmp(mode, "proof_index_onclick_partial") == 0);
    bool file_index = proof_index || onclick || (mode && strcmp(mode, "file_index") == 0);
    if (file_index &&
        (!chunk_directory ||
         th_write_file(TH_PATH(root, "ts-chunk-directory.txt"), chunk_directory) != 0))
        return 80;
    char data[32768];
    FILE *input = cbm_fopen(manifest, "rb");
    size_t length = input ? fread(data, 1, sizeof(data) - 1, input) : 0;
    bool read = input && feof(input) && !ferror(input);
    if (input) {
        fclose(input);
    }
    yyjson_doc *manifest_doc = read ? yyjson_read(data, length, 0) : NULL;
    yyjson_val *files =
        manifest_doc ? yyjson_obj_get(yyjson_doc_get_root(manifest_doc), "files") : NULL;
    if ((!onclick && yyjson_arr_size(files) != 3) || (onclick && yyjson_arr_size(files) != 7)) {
        yyjson_doc_free(manifest_doc);
        return 74;
    }
    if (mode && strcmp(mode, "wait") == 0) {
        for (int i = 0; i < 1000; i++) {
            cbm_usleep(10000);
        }
    }
    if (mode && (strcmp(mode, "ts_worker_timeout") == 0 ||
                 strcmp(mode, "ts_analysis_timeout") == 0 || strcmp(mode, "ts_file_limit") == 0 ||
                 strcmp(mode, "ts_type_limit") == 0 || strcmp(mode, "ts_resource_limit") == 0)) {
        bool resource_limit = strcmp(mode, "ts_resource_limit") == 0;
        const char *message = strcmp(mode, "ts_worker_timeout") == 0
                                  ? "Worker exceeded its time budget"
                              : strcmp(mode, "ts_analysis_timeout") == 0
                                  ? "Project analysis exceeded its time budget"
                              : strcmp(mode, "ts_type_limit") == 0
                                  ? "Type budget exceeded"
                              : resource_limit
                                  ? "Worker terminated due to reaching memory limit: JS heap out of memory"
                                  : "Discovery file count exceeds max-files";
        yyjson_doc_free(manifest_doc);
        return printf("{\"schema\":1,\"language\":\"typescript\",\"complete\":false,"
                      "\"status\":\"%s\",\"message\":\"%s\"}",
                      resource_limit ? "resource_limit" : "budget_exceeded", message) < 0 ? 73 : 0;
    }
    if (mode && strcmp(mode, "malformed") == 0) {
        fputs("{", stdout);
        yyjson_doc_free(manifest_doc);
        return 0;
    }
    if (mode && strcmp(mode, "oversized") == 0) {
        char block[65536];
        memset(block, 'x', sizeof(block));
        for (int i = 0; i <= 512; i++) {
            if (fwrite(block, 1, sizeof(block), stdout) != sizeof(block)) {
                break;
            }
        }
        yyjson_doc_free(manifest_doc);
        return 0;
    }
    yyjson_val *first = yyjson_arr_get_first(files);
    const char *path = yyjson_get_str(yyjson_obj_get(first, "path"));
    const char *hash = yyjson_get_str(yyjson_obj_get(first, "sha256"));
    char *json = path && hash ? test_compiler_facts_fixture_json(root, false, path, hash) : NULL;
    bool local_targets = mode && (strncmp(mode, "local_targets", 13) == 0 ||
                                 strcmp(mode, "proof_index_lexical") == 0);
    if (json && local_targets) {
        static const char local_source[] =
            "function Outer(){function Target(){};Target();const broken: Missing=1;} export{};\n";
        char *partial = test_compiler_facts_local_targets_json(
            json, (uint32_t)(strchr(local_source, '{') - local_source),
            (uint32_t)(strstr(local_source, "} export") - local_source + 1),
            (uint32_t)(strstr(local_source, "Missing") - local_source),
            (uint32_t)(strstr(local_source, "Missing") - local_source + 7));
        free(json);
        json = partial;
    }
    yyjson_doc *base = json ? yyjson_read(json, strlen(json), 0) : NULL;
    yyjson_mut_doc *doc = base ? yyjson_doc_mut_copy(base, NULL) : NULL;
    free(json);
    yyjson_doc_free(base);
    if (!doc) {
        yyjson_doc_free(manifest_doc);
        return 75;
    }
    yyjson_mut_val *object = yyjson_mut_doc_get_root(doc);
    bool short_index =
        mode && (strcmp(mode, "proof_index_short") == 0 || strcmp(mode, "proof_index_timed") == 0);
    if (short_index) {
        const char *rows[] = {"types", "symbols", "sites"};
        for (size_t i = 0; i < sizeof(rows) / sizeof(*rows); i++) {
            yyjson_mut_obj_remove_key(object, rows[i]);
            yyjson_mut_obj_add_arr(doc, object, rows[i]);
        }
    }
    yyjson_mut_obj_remove_key(object, "files");
    yyjson_mut_obj_add_val(doc, object, "files", yyjson_val_mut_copy(doc, files));
    if (onclick && strcmp(mode, "file_index_onclick_nearby") != 0 &&
        !compiler_runner_onclick_site(root, path, doc, strcmp(mode, "file_index_onclick_static") == 0)) {
        yyjson_mut_doc_free(doc);
        yyjson_doc_free(manifest_doc);
        return 75;
    }
    yyjson_mut_val *context = yyjson_mut_obj_get(object, "context");
    yyjson_mut_val *project = yyjson_mut_arr_get(yyjson_mut_obj_get(context, "projects"), 0);
    char dependency[4096], canonical[4096];
    snprintf(dependency, sizeof(dependency), "%s/../proof-dependency.d.ts", root);
    if (proof_index && cbm_canonical_path(dependency, canonical, sizeof(canonical))) {
        char bytes[256], digest[65];
        FILE *file = cbm_fopen(canonical, "rb");
        size_t length = file ? fread(bytes, 1, sizeof(bytes), file) : 0;
        bool valid = file && length && feof(file) && !ferror(file);
        if (file)
            fclose(file);
        if (!valid) {
            yyjson_mut_doc_free(doc);
            yyjson_doc_free(manifest_doc);
            return 79;
        }
        cbm_normalize_path_sep(canonical);
        cbm_sha256_hex(bytes, length, digest);
        yyjson_mut_val *row =
            yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(project, "dependencies"));
        yyjson_mut_obj_add_strcpy(doc, row, "path", canonical);
        yyjson_mut_obj_add_strcpy(doc, row, "sha256", digest);
    }
    if (local_targets && strcmp(mode, "local_targets_diagnostic") == 0) {
        yyjson_mut_val *arrays[] = {yyjson_mut_obj_get(object, "diagnostics"),
                                    yyjson_mut_obj_get(project, "diagnostics")};
        for (size_t i = 0; i < sizeof(arrays) / sizeof(*arrays); i++) {
            yyjson_mut_val *diagnostic = yyjson_mut_arr_get(arrays[i], 0);
            yyjson_mut_obj_remove_key(diagnostic, "message");
            yyjson_mut_obj_add_str(doc, diagnostic, "message", "Changed missing-name diagnostic.");
        }
    }
    if (mode && (strcmp(mode, "local_targets_evidence") == 0 ||
                 strcmp(mode, "proof_index_evidence") == 0 ||
                 strcmp(mode, "proof_index_dependency_changed") == 0)) {
        yyjson_mut_val *package = yyjson_mut_arr_get(yyjson_mut_obj_get(object, "packages"), 0);
        yyjson_mut_obj_remove_key(package, "path");
        yyjson_mut_obj_add_str(doc, package, "path", "changed-package-path");
    }
    yyjson_mut_val *probe = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(project, "probes"));
    yyjson_mut_obj_add_str(doc, probe, "method", "exists");
    yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, probe, "args");
    char probe_path[4096];
    snprintf(probe_path, sizeof(probe_path), "%s/preferred.d.ts", root);
    yyjson_mut_arr_add_strcpy(doc, args, probe_path);
    yyjson_mut_obj_add_bool(doc, probe, "result", cbm_file_exists(probe_path));
    bool observed_manifest = mode && strcmp(mode, "proof_index_transport_present") == 0;
    if (observed_manifest || (mode && strcmp(mode, "proof_index_transport_absent") == 0)) {
        probe = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(project, "probes"));
        yyjson_mut_obj_add_str(doc, probe, "method", "fileExists");
        args = yyjson_mut_obj_add_arr(doc, probe, "args");
        yyjson_mut_arr_add_strcpy(doc, args, actual);
        yyjson_mut_obj_add_bool(doc, probe, "result", observed_manifest);
    }
    probe = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(project, "probes"));
    yyjson_mut_obj_add_str(doc, probe, "method", "entries");
    args = yyjson_mut_obj_add_arr(doc, probe, "args");
    yyjson_mut_arr_add_strcpy(doc, args, root);
    yyjson_mut_val *entries = yyjson_mut_obj_add_obj(doc, probe, "result");
    yyjson_mut_val *root_files = yyjson_mut_obj_add_arr(doc, entries, "files");
    yyjson_mut_val *root_directories = yyjson_mut_obj_add_arr(doc, entries, "directories");
    cbm_dir_t *directory = cbm_opendir(root);
    bool listed = directory != NULL;
    cbm_dirent_t *child;
    while (directory && (child = cbm_readdir(directory))) {
        if (!internal_transport && strncmp(child->name, ".tmp-compiler-", 14) == 0) {
            listed = false;
            break;
        }
        cbm_path_info_t info;
        if (cbm_path_info_utf8(TH_PATH(root, child->name), &info) != CBM_PATH_INFO_OK) {
            listed = false;
            break;
        }
        if (info.is_regular)
            yyjson_mut_arr_add_strcpy(doc, root_files, child->name);
        else if (info.is_directory)
            yyjson_mut_arr_add_strcpy(doc, root_directories, child->name);
    }
    listed = directory && !cbm_dir_failed(directory) && listed;
    if (directory)
        cbm_closedir(directory);
    if (!listed) {
        yyjson_mut_doc_free(doc);
        yyjson_doc_free(manifest_doc);
        return 79;
    }
    if (mode && (strcmp(mode, "cached") == 0 ||
                 strcmp(mode, "local_targets_cached") == 0)) {
        yyjson_mut_val *cache = yyjson_mut_obj_get(object, "cache");
        yyjson_mut_obj_remove_key(cache, "hit");
        yyjson_mut_obj_add_bool(doc, cache, "hit", true);
    }
    if (mode && (strcmp(mode, "dependency_changed") == 0 ||
                 strcmp(mode, "proof_index_dependency_changed") == 0)) {
        yyjson_mut_val *cache = yyjson_mut_obj_get(object, "cache");
        yyjson_mut_obj_remove_key(cache, "key");
        yyjson_mut_obj_add_str(doc, cache, "key",
                               "1111111111111111111111111111111111111111111111111111111111111111");
    }
    if (mode && strcmp(mode, "incomplete") == 0) {
        yyjson_mut_obj_remove_key(object, "complete");
        yyjson_mut_obj_add_bool(doc, object, "complete", false);
    }
    if (mode && strcmp(mode, "changed") == 0) {
        char full[4096];
        snprintf(full, sizeof(full), "%s/a.ts", root);
        if (th_write_file(full, "// changed while helper ran\n") != 0) {
            yyjson_mut_doc_free(doc);
            yyjson_doc_free(manifest_doc);
            return 76;
        }
    }
    json = yyjson_mut_write(doc, 0, NULL);
    if (json && file_index) {
        char *index = NULL;
        if (onclick && proof_index)
            index = test_compiler_facts_ts_proof_without_target(json, chunk_directory);
        else if (proof_index && strcmp(mode, "proof_index_wrong_profile") != 0)
            index = test_compiler_facts_ts_proof_index(json, chunk_directory);
        else
            index = test_compiler_facts_ts_chunk_index(json, chunk_directory);
        free(json);
        json = index;
        if (json && proof_index && strcmp(mode, "proof_index") != 0 &&
            strcmp(mode, "proof_index_wrong_profile") != 0) {
            yyjson_doc *original = yyjson_read(json, strlen(json), 0);
            yyjson_mut_doc *changed = original ? yyjson_doc_mut_copy(original, NULL) : NULL;
            yyjson_doc_free(original);
            yyjson_mut_val *value = yyjson_mut_doc_get_root(changed);
            if (value && strcmp(mode, "proof_index_wrong_schema") == 0) {
                yyjson_mut_obj_remove_key(value, "schema");
                yyjson_mut_obj_add_uint(changed, value, "schema", 2);
            } else if (value && strcmp(mode, "proof_index_wrong_kind") == 0) {
                yyjson_mut_obj_remove_key(value, "kind");
                yyjson_mut_obj_add_str(changed, value, "kind", "go_chunk_index");
            }
            if (value && (strcmp(mode, "proof_index_timed") == 0 ||
                          strcmp(mode, "proof_index_timed_full") == 0))
                yyjson_mut_obj_add_bool(changed, value, "deferred_time_limit", true);
            if (value && short_index) {
                yyjson_mut_val *counts = yyjson_mut_obj_get(value, "counts");
                yyjson_mut_obj_remove_key(counts, "observed_calls");
                yyjson_mut_obj_add_uint(changed, counts, "observed_calls", 1);
                yyjson_mut_val *coverage =
                    yyjson_mut_arr_get(yyjson_mut_obj_get(value, "coverage"), 0);
                yyjson_mut_obj_remove_key(coverage, "observed_calls");
                yyjson_mut_obj_add_uint(changed, coverage, "observed_calls", 1);
            }
            free(json);
            json = value ? yyjson_mut_write(changed, 0, NULL) : NULL;
            yyjson_mut_doc_free(changed);
        }
    }
    bool written = json && fputs(json, stdout) >= 0 && fflush(stdout) == 0;
    if (written && mode && strcmp(mode, "discovery_after_output") == 0) {
        char config[4096];
        snprintf(config, sizeof(config), "%s/tsconfig.json", root);
        written = th_write_file(config, "{}\n") == 0;
    }
    if (written && mode && strcmp(mode, "probe_after_output") == 0)
        written = th_write_file(probe_path, "export const preferred: number;\n") == 0;
    free(json);
    yyjson_mut_doc_free(doc);
    yyjson_doc_free(manifest_doc);
    return !written ? 77 : mode && strcmp(mode, "nonzero") == 0 ? 7 : 0;
}

TEST(compiler_runner_disabled_has_no_side_effects) {
    RunnerFixture fixture = {0};
    runner_save_env(&fixture);
    bool enabled = cbm_compiler_runner_enabled();
    char error[128];
    size_t before_status = cbm_mem_class_live_blocks(CBM_MEM_CLASS_OTHER);
    size_t before_run = cbm_mem_class_live_blocks(CBM_MEM_CLASS_RESOLVE);
    CBMCompilerRun *run = cbm_compiler_runner_prepare("/nonexistent/compiler-runner-root", NULL, 0,
                                                      NULL, NULL, error, sizeof(error));
    bool ok = !enabled && run && !error[0] && runner_status_is(run, "go", "disabled") &&
              runner_status_is(run, "typescript", "disabled") &&
              runner_status_context_is(run, false, false) &&
              cbm_mem_class_live_blocks(CBM_MEM_CLASS_OTHER) > before_status &&
              cbm_mem_class_live_blocks(CBM_MEM_CLASS_RESOLVE) > before_run;
    cbm_compiler_runner_free(run);
    ok = ok && cbm_mem_class_live_blocks(CBM_MEM_CLASS_OTHER) == before_status &&
         cbm_mem_class_live_blocks(CBM_MEM_CLASS_RESOLVE) == before_run;
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_runner_retains_local_target_partial_status_and_rebind) {
    RunnerFixture fixture;
    static const char source[] =
        "function Outer(){function Target(){};Target();const broken: Missing=1;} export{};\n";
    bool ok = runner_fixture(&fixture);
    ok = ok && th_write_file(fixture.a_path, source) == 0;
    cbm_sha256_hex(source, strlen(source), fixture.hash);
    fixture.call_start = (uint32_t)(strstr(source, "Target();") - source);
    cbm_gbuf_free(fixture.graph);
    fixture.graph = cbm_gbuf_new("fixture", fixture.root);
    ok = ok && fixture.graph;
    uint32_t name = (uint32_t)(strstr(source, "Target") - source);
    char properties[512];
    snprintf(properties, sizeof(properties),
             "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
             "\"source_sha256\":\"%s\"}", name, name + 6, fixture.hash);
    ok = ok && cbm_gbuf_upsert_node(fixture.graph, "Function", "Target", "fixture.Target",
                                    "a.ts", 1, 1, properties) &&
         cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "local_targets", 1) == 0;
    char error[256] = {0};
    CBMCompilerRun *run = ok ? cbm_compiler_runner_prepare(
        fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
    const CBMCompilerSite *site = cbm_compiler_runner_find(
        run, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash, fixture.call_start, fixture.call_start + 8);
    const char *status = cbm_compiler_runner_status(run);
    yyjson_doc *doc = status ? yyjson_read(status, strlen(status), 0) : NULL;
    yyjson_val *language = yyjson_obj_get(yyjson_doc_get_root(doc), "typescript");
    const char *kind = yyjson_get_str(yyjson_obj_get(language, "kind"));
    const char *profile = yyjson_get_str(yyjson_obj_get(language, "profile"));
    const char *reason = yyjson_get_str(yyjson_obj_get(language, "reason"));
    yyjson_val *evidence = yyjson_obj_get(language, "evidence");
    const char *digest = yyjson_get_str(yyjson_obj_get(evidence, "sha256"));
    ok = ok && run && !error[0] && runner_status_is(run, "typescript", "partial") &&
         kind && strcmp(kind, "typescript_local_target_index") == 0 &&
         profile && strcmp(profile, "lexical_target_v1") == 0 &&
         reason && strcmp(reason, "project_errors_local_targets_only") == 0 &&
         yyjson_get_uint(yyjson_obj_get(language, "facts_schema")) == 2 &&
         yyjson_get_uint(yyjson_obj_get(evidence, "version")) == 1 &&
         digest && strlen(digest) == 64 && strspn(digest, "0123456789abcdef") == 64 &&
         yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(language, "coverage"), "accepted_calls")) == 1 &&
         site && site->target_qn && strcmp(site->target_qn, "fixture.Target") == 0 &&
         no_runner_temporary(&fixture);
    CBMCompilerRun *rebound = ok ? cbm_compiler_runner_rebind(
        run, fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
    ok = ok && rebound && runner_status_is(rebound, "typescript", "partial");
    ok = cbm_setenv("CBM_TS_FACTS_PROFILE", "file_index_v1", 1) == 0 && ok;
    CBMCompilerRun *requested = ok ? cbm_compiler_runner_prepare(
        fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
    ok = ok && requested && !error[0] &&
         runner_status_is(requested, "typescript", "partial") &&
         !cbm_compiler_runner_has_chunk_index(requested) &&
         cbm_compiler_runner_facts(requested, CBM_LANG_TYPESCRIPT);
    cbm_compiler_runner_free(requested);
    ok = cbm_unsetenv("CBM_TS_FACTS_PROFILE") == 0 && ok;
    const char *rebound_status = cbm_compiler_runner_status(rebound);
    yyjson_doc *rebound_doc = rebound_status
        ? yyjson_read(rebound_status, strlen(rebound_status), 0) : NULL;
    yyjson_val *rebound_language =
        yyjson_obj_get(yyjson_doc_get_root(rebound_doc), "typescript");
    ok = ok && yyjson_equals(evidence, yyjson_obj_get(rebound_language, "evidence"));
    yyjson_doc_free(rebound_doc);
    const char *modes[] = {"local_targets_cached", "local_targets_evidence",
                            "local_targets_diagnostic"};
    for (size_t i = 0; ok && i < sizeof(modes) / sizeof(*modes); i++) {
        ok = cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", modes[i], 1) == 0;
        CBMCompilerRun *next = ok ? cbm_compiler_runner_prepare(
            fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
        const char *next_status = cbm_compiler_runner_status(next);
        yyjson_doc *next_doc = next_status ? yyjson_read(next_status, strlen(next_status), 0) : NULL;
        yyjson_val *next_language = yyjson_obj_get(yyjson_doc_get_root(next_doc), "typescript");
        yyjson_val *next_evidence = yyjson_obj_get(next_language, "evidence");
        ok = ok && next && !error[0] && runner_status_is(next, "typescript", "partial") &&
             yyjson_is_obj(next_evidence) &&
             yyjson_equals(evidence, next_evidence) == (i == 0);
        if (ok && i < 2)
            ok = yyjson_equals(yyjson_obj_get(language, "context"),
                               yyjson_obj_get(next_language, "context")) &&
                 yyjson_equals(yyjson_obj_get(language, "coverage"),
                               yyjson_obj_get(next_language, "coverage"));
        if (ok && i == 0)
            ok = yyjson_is_true(yyjson_obj_get(yyjson_obj_get(next_language, "cache"), "hit"));
        yyjson_doc_free(next_doc);
        cbm_compiler_runner_free(next);
    }
    ok = cbm_setenv("CBM_TS_FACTS_PROFILE", "proof_index_v1", 1) == 0 &&
         cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "proof_index_lexical", 1) == 0 && ok;
    CBMCompilerRun *proof = ok ? cbm_compiler_runner_prepare(
        fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
    const CBMCompilerFacts *view = NULL;
    ok = ok && proof && !error[0] && runner_status_is(proof, "typescript", "partial") &&
         cbm_compiler_runner_has_chunk_index(proof) &&
         cbm_compiler_runner_acquire_file(proof, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash, &view);
    site = ok ? cbm_compiler_facts_find_occurrence(
        view, "a.ts", fixture.hash, fixture.call_start, fixture.call_start + 8) : NULL;
    ok = ok && site && site->proof_partial && site->target_authoritative &&
         !site->types_authoritative && site->target_qn &&
         strcmp(site->target_qn, "fixture.Target") == 0;
    cbm_compiler_runner_release_file(proof, CBM_LANG_TYPESCRIPT);
    status = cbm_compiler_runner_status(proof);
    yyjson_doc *proof_doc = status ? yyjson_read(status, strlen(status), 0) : NULL;
    yyjson_val *proof_item = yyjson_obj_get(yyjson_doc_get_root(proof_doc), "typescript");
    const CBMCompilerFacts *legacy = cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT);
    yyjson_val *diagnostics = yyjson_obj_get(cbm_compiler_facts_json(legacy), "diagnostics");
    ok = ok && yyjson_arr_size(diagnostics) == 1 &&
         yyjson_equals(diagnostics, yyjson_obj_get(proof_item, "diagnostics")) &&
         yyjson_is_false(yyjson_obj_get(proof_item, "complete"));
    yyjson_doc_free(proof_doc);
    cbm_compiler_runner_free(proof);
    ok = no_runner_temporary(&fixture) && ok;
    if (!ok)
        fprintf(stderr, "local target runner: %s; %s\n", error,
                cbm_compiler_runner_status(run) ? cbm_compiler_runner_status(run) : "(null)");
    yyjson_doc_free(doc);
    cbm_compiler_runner_free(run);
    cbm_compiler_runner_free(rebound);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_runner_batches_mixed_ts_inputs_and_cleans_temp) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture);
    ok = ok && cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "cached", 1) == 0;
    char error[256] = {0};
    CBMCompilerRun *run =
        ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, NULL, error,
                                         sizeof(error))
           : NULL;
    const CBMCompilerFacts *facts = cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT);
    const CBMCompilerSite *site = cbm_compiler_runner_find(
        run, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash, fixture.call_start, fixture.call_start + 8);
    FILE *marker = cbm_fopen(fixture.marker, "rb");
    char data[16] = {0};
    size_t length = marker ? fread(data, 1, sizeof(data) - 1, marker) : 0;
    if (marker) {
        fclose(marker);
    }
    ok = ok && run && !error[0] && runner_status_is(run, "typescript", "complete") &&
         runner_status_context_is(run, true, true) && runner_status_is(run, "go", "disabled") &&
         facts && cbm_compiler_facts_count(facts) == 1 &&
         cbm_compiler_runner_facts(run, CBM_LANG_JAVASCRIPT) == facts &&
         cbm_compiler_runner_facts(run, CBM_LANG_TSX) == facts && site && site->target_qn &&
         strcmp(site->target_qn, "fixture.Target") == 0 && length == 4 &&
         strcmp(data, "run\n") == 0 && no_runner_temporary(&fixture) &&
         !cbm_compiler_runner_find(run, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash,
                                   fixture.call_start + 1, fixture.call_start + 8);
    if (!ok && error[0]) {
        fprintf(stderr, "compiler runner: %s\n", error);
    }
    cbm_compiler_runner_free(run);
    run = ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, NULL,
                                           error, sizeof(error))
             : NULL;
    marker = cbm_fopen(fixture.marker, "rb");
    memset(data, 0, sizeof(data));
    length = marker ? fread(data, 1, sizeof(data) - 1, marker) : 0;
    if (marker) {
        fclose(marker);
    }
    ok = ok && run && !error[0] && runner_status_is(run, "typescript", "complete") &&
         runner_status_context_is(run, true, true) &&
         cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT) && length == 8 &&
         strcmp(data, "run\nrun\n") == 0 && no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

static bool runner_chunk_directory(const RunnerFixture *fixture, char directory[4096]) {
    FILE *file = cbm_fopen(TH_PATH(fixture->root, "ts-chunk-directory.txt"), "rb");
    size_t bytes = file ? fread(directory, 1, 4095, file) : 0;
    bool ok = file && bytes && feof(file) && !ferror(file);
    if (file)
        fclose(file);
    directory[bytes] = '\0';
    return ok;
}

TEST(compiler_runner_ts_file_index_rebind_retains_owner_and_orders_mixed_files) {
    for (int proof = 0; proof < 2; proof++) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture) &&
              cbm_setenv("CBM_TS_FACTS_COVERAGE_ENCODING", "parent-sentinel", 1) == 0 &&
              cbm_setenv("CBM_TS_FACTS_PROFILE",
                         proof ? "proof_index_v1" : "file_index_v1", 1) == 0 &&
              cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE",
                         proof ? "proof_index" : "file_index", 1) == 0;
    cbm_file_info_t files[4] = {
        fixture.files[3], fixture.files[2], fixture.files[1], fixture.files[0]};
    char error[256] = {0}, directory[4096] = {0};
    CBMCompilerRun *original = ok ? cbm_compiler_runner_prepare(
        fixture.root, files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
    int *order = NULL;
    ok = ok && original && !error[0] &&
         strcmp(getenv("CBM_TS_FACTS_COVERAGE_ENCODING"), "parent-sentinel") == 0 &&
         runner_status_is(original, "typescript", proof ? "partial" : "complete") &&
         cbm_compiler_runner_has_chunk_index(original) &&
         cbm_compiler_runner_language_has_chunk_index(original, CBM_LANG_TYPESCRIPT) &&
         cbm_compiler_runner_language_has_chunk_index(original, CBM_LANG_JAVASCRIPT) &&
         cbm_compiler_runner_language_has_chunk_index(original, CBM_LANG_TSX) &&
         !cbm_compiler_runner_language_has_chunk_index(original, CBM_LANG_GO) &&
         !cbm_compiler_runner_facts(original, CBM_LANG_TYPESCRIPT) &&
         cbm_compiler_runner_order_files(original, files, 4, &order) && order &&
         order[0] == 3 && order[1] == 2 && order[2] == 1 && order[3] == 0 &&
         runner_chunk_directory(&fixture, directory) && !no_runner_temporary(&fixture);
    if (ok && proof) {
        const char *status = cbm_compiler_runner_status(original);
        yyjson_doc *metadata = yyjson_read(status, strlen(status), 0);
        yyjson_val *item = yyjson_obj_get(yyjson_doc_get_root(metadata), "typescript");
        ok = yyjson_equals_str(yyjson_obj_get(item, "profile"), "proof_index_v1") &&
             yyjson_is_false(yyjson_obj_get(item, "complete")) &&
             yyjson_is_arr(yyjson_obj_get(item, "diagnostics"));
        yyjson_doc_free(metadata);
    }
    cbm_free(CBM_MEM_CLASS_RESOLVE, order);
    CBMCompilerRun *bound = ok ? cbm_compiler_runner_rebind(
        original, fixture.root, files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
    ok = ok && bound &&
         strcmp(cbm_compiler_runner_status(original), cbm_compiler_runner_status(bound)) == 0;
    cbm_compiler_runner_free(original);
    cbm_gbuf_free(fixture.graph);
    fixture.graph = NULL;
    const CBMCompilerFacts *view = NULL;
    ok = ok && bound && !error[0] && !no_runner_temporary(&fixture) &&
         cbm_compiler_runner_acquire_file(bound, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash, &view);
    const CBMCompilerSite *site = ok && view ? cbm_compiler_facts_find(
        view, "a.ts", fixture.hash, fixture.call_start, fixture.call_start + 8) : NULL;
    ok = ok && site && site->target_qn && strcmp(site->target_qn, "fixture.Target") == 0;
    if (ok && proof)
        ok = site->proof_partial && site->target_authoritative && site->types_authoritative;
    cbm_compiler_runner_release_file(bound, CBM_LANG_TYPESCRIPT);
    ok = cbm_compiler_runner_finish_files(bound) && ok;
    ok = ok && !cbm_compiler_runner_acquire_file(
        bound, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash, &view);
    cbm_compiler_runner_free(bound);
    ok = no_runner_temporary(&fixture) && ok;
    runner_fixture_free(&fixture);
    if (!ok)
        printf("  compiler chunk owner profile=%s: %s\n",
               proof ? "proof_index_v1" : "file_index_v1", error);
    ASSERT_TRUE(ok);
    }
    PASS();
}

TEST(compiler_runner_ts_proof_profile_rejects_other_transport_identity) {
    const char *modes[] = {"proof_index_wrong_profile", "proof_index_wrong_schema",
                           "proof_index_wrong_kind"};
    for (size_t i = 0; i < sizeof(modes) / sizeof(*modes); i++) {
        RunnerFixture fixture;
        bool ok = runner_fixture(&fixture) &&
                  cbm_setenv("CBM_TS_FACTS_PROFILE", "proof_index_v1", 1) == 0 &&
                  cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", modes[i], 1) == 0;
        char error[256] = {0};
        CBMCompilerRun *run = ok ? cbm_compiler_runner_prepare(
            fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
        ok = ok && run && runner_status_is(run, "typescript", "degraded") &&
             strstr(error, "requested compiler chunk profile missing") &&
             !cbm_compiler_runner_has_chunk_index(run) && no_runner_temporary(&fixture);
        cbm_compiler_runner_free(run);
        runner_fixture_free(&fixture);
        ASSERT_TRUE(ok);
    }
    PASS();
}

TEST(compiler_runner_ts_chunk_rejects_transport_probe_before_and_after_cleanup) {
    const char *const modes[] = {"proof_index_transport_present", "proof_index_transport_absent"};
    for (size_t i = 0; i < sizeof(modes) / sizeof(*modes); i++) {
        RunnerFixture fixture;
        bool ok = runner_fixture(&fixture) &&
                  cbm_setenv("CBM_TS_FACTS_PROFILE", "proof_index_v1", 1) == 0 &&
                  cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", modes[i], 1) == 0;
        char error[256] = {0};
        CBMCompilerRun *run = ok ? cbm_compiler_runner_prepare(
            fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
        ok = ok && run && strstr(error, "TypeScript resolution existence changed") &&
             runner_status_is(run, "typescript", "degraded") &&
             runner_status_context_is(run, false, false) &&
             !cbm_compiler_runner_has_chunk_index(run) &&
             cbm_file_exists(fixture.marker) && no_runner_temporary(&fixture);
        cbm_compiler_runner_free(run);
        runner_fixture_free(&fixture);
        if (!ok)
            fprintf(stderr, "TypeScript transport probe %s: %s\n", modes[i], error);
        ASSERT_TRUE(ok);
    }
    PASS();
}

TEST(compiler_runner_ts_file_index_late_changes_fail_closed_and_clean_owner) {
    for (unsigned change = 0; change < 3; change++) {
        RunnerFixture fixture;
        bool ok = runner_fixture(&fixture) &&
                  cbm_setenv("CBM_TS_FACTS_PROFILE", "file_index_v1", 1) == 0 &&
                  cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "file_index", 1) == 0;
        char error[256] = {0}, directory[4096] = {0};
        CBMCompilerRun *run = ok ? cbm_compiler_runner_prepare(
            fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
        const CBMCompilerFacts *view = NULL;
        ok = ok && run && !error[0] && runner_chunk_directory(&fixture, directory) &&
             cbm_compiler_runner_acquire_file(run, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash,
                                               &view) && view;
        cbm_compiler_runner_release_file(run, CBM_LANG_TYPESCRIPT);
        if (change == 0)
            ok = th_append_file(fixture.a_path, "// changed\n") == 0 && ok;
        else if (change == 1)
            ok = th_append_file(TH_PATH(directory, "facts.jsonl"), "x") == 0 && ok;
        else
            ok = th_write_file(TH_PATH(fixture.root, "preferred.d.ts"),
                                 "export const preferred: number;\n") == 0 && ok;
        ok = ok && !cbm_compiler_runner_finish_files(run) &&
             !cbm_compiler_runner_finish_files(run) &&
             !cbm_compiler_runner_acquire_file(run, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash,
                                                &view);
        cbm_compiler_runner_free(run);
        ok = no_runner_temporary(&fixture) && ok;
        runner_fixture_free(&fixture);
        ASSERT_TRUE(ok);
    }
    PASS();
}

TEST(compiler_runner_ts_file_profile_rejects_legacy_and_invalid_profiles) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture) &&
              cbm_setenv("CBM_TS_FACTS_PROFILE", "file_index_v1", 1) == 0;
    char error[256] = {0};
    CBMCompilerRun *run = ok ? cbm_compiler_runner_prepare(
        fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
    ok = ok && run && runner_status_is(run, "typescript", "degraded") &&
         strstr(error, "requested compiler chunk profile missing") &&
         !cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT) && no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    ok = cbm_setenv("CBM_TS_FACTS_PROFILE", "chunk_index_v1", 1) == 0 && ok;
    run = ok ? cbm_compiler_runner_prepare(
        fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
    ok = ok && run && runner_status_is(run, "typescript", "degraded") &&
         strstr(error, "helper_profile_invalid") && no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_runner_reports_ts_helper_budgets) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture) &&
              cbm_setenv("CBM_TS_FACTS_PROFILE", "proof_index_v1", 1) == 0;
    const struct { const char *mode; const char *reason; } cases[] = {
        {"ts_worker_timeout", "helper_timeout"},
        {"ts_analysis_timeout", "helper_timeout"},
        {"ts_file_limit", "helper_budget_exceeded"},
        {"ts_type_limit", "helper_type_budget"},
        {"ts_resource_limit", "helper_resource_limit"},
    };
    for (size_t i = 0; ok && i < sizeof(cases) / sizeof(*cases); i++) {
        char error[256] = {0};
        ok = cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", cases[i].mode, 1) == 0;
        CBMCompilerRun *run = ok ? cbm_compiler_runner_prepare(
            fixture.root, fixture.files, 4, fixture.graph, NULL, error, sizeof(error)) : NULL;
        ok = ok && run && runner_status_is(run, "typescript", "degraded") &&
             strstr(error, cases[i].reason) &&
             !cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT) && no_runner_temporary(&fixture);
        cbm_compiler_runner_free(run);
    }
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_runner_registry_failure_reports_degraded_and_keeps_exact_sites) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture);
    char error[256] = {0};
    CBMCompilerRun *run =
        ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, NULL, error,
                                         sizeof(error))
           : NULL;
    const CBMCompilerSite *before = cbm_compiler_runner_find(
        run, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash, fixture.call_start, fixture.call_start + 8);
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMCrossLspRegistries registries = {0};
    cbm_pxc_merge_compiler_registries(&registries, &arena, run);
    const char *status = cbm_compiler_runner_status(run);
    yyjson_doc *doc = status ? yyjson_read(status, strlen(status), 0) : NULL;
    yyjson_val *entry = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "typescript") : NULL;
    const char *reason = yyjson_get_str(yyjson_obj_get(entry, "reason"));
    ok = ok && before && before->target_qn &&
         runner_status_is(run, "typescript", "degraded") &&
         runner_status_is(run, "go", "disabled") && reason &&
         strcmp(reason, "registry_merge_failed") == 0 &&
         yyjson_get_uint(yyjson_obj_get(entry, "files")) == 3 &&
         yyjson_get_uint(yyjson_obj_get(entry, "sites")) == 1 &&
         before == cbm_compiler_runner_find(run, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash,
                                            fixture.call_start, fixture.call_start + 8);
    yyjson_doc_free(doc);
    cbm_arena_destroy(&arena);
    cbm_compiler_runner_free(run);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_runner_rebind_rechecks_manifest_source_and_fresh_declarations_without_child) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture);
    cbm_gbuf_t *empty = ok ? cbm_gbuf_new("fixture", fixture.root) : NULL;
    cbm_gbuf_t *fresh = ok ? cbm_gbuf_new("fixture", fixture.root) : NULL;
    char error[256] = {0}, properties[512];
    uint32_t name = (uint32_t)(strstr(runner_source, "Target") - runner_source);
    snprintf(properties, sizeof(properties),
             "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
             "\"source_sha256\":\"%s\"}",
             name, name + 6, fixture.hash);
    ok = ok && empty && fresh &&
         cbm_gbuf_upsert_node(fresh, "Function", "Target", "fixture.FreshTarget", "a.ts", 2, 2,
                              properties) != 0;
    CBMCompilerRun *preflight =
        ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, empty, NULL, error,
                                         sizeof(error))
           : NULL;
    const CBMCompilerSite *before = cbm_compiler_runner_find(
        preflight, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash, fixture.call_start,
        fixture.call_start + 8);
    CBMCompilerRun *bound =
        preflight ? cbm_compiler_runner_rebind(preflight, fixture.root, fixture.files, 4, fresh,
                                                NULL, error, sizeof(error))
                  : NULL;
    const CBMCompilerSite *after = cbm_compiler_runner_find(
        bound, CBM_LANG_TYPESCRIPT, "a.ts", fixture.hash, fixture.call_start,
        fixture.call_start + 8);
    ok = ok && before && !before->target_qn && after && after->target_qn &&
         strcmp(after->target_qn, "fixture.FreshTarget") == 0 && !error[0] &&
         runner_status_is(bound, "typescript", "complete");
    cbm_compiler_runner_free(bound);
    bound = cbm_compiler_runner_rebind(preflight, fixture.root, fixture.files, 2, fresh, NULL,
                                        error, sizeof(error));
    ok = ok && !bound && strstr(error, "manifest");
    cbm_compiler_runner_free(bound);
    atomic_int cancel;
    atomic_init(&cancel, 1);
    bound = cbm_compiler_runner_rebind(preflight, fixture.root, fixture.files, 4, fresh, &cancel,
                                        error, sizeof(error));
    ok = ok && !bound && strstr(error, "cancelled");
    cbm_compiler_runner_free(bound);
    char config[4096];
    snprintf(config, sizeof(config), "%s/tsconfig.json", fixture.root);
    ok = th_write_file(config, "{}\n") == 0 && ok;
    bound = cbm_compiler_runner_rebind(preflight, fixture.root, fixture.files, 4, fresh, NULL,
                                        error, sizeof(error));
    ok = ok && !bound && strstr(error, "discovery");
    cbm_compiler_runner_free(bound);
    ok = cbm_unlink(config) == 0 && ok;
    char preferred[4096];
    snprintf(preferred, sizeof(preferred), "%s/preferred.d.ts", fixture.root);
    ok = th_write_file(preferred, "export const preferred: number;\n") == 0 && ok;
    bound = cbm_compiler_runner_rebind(preflight, fixture.root, fixture.files, 4, fresh, NULL,
                                        error, sizeof(error));
    ok = ok && !bound && strstr(error, "resolution");
    cbm_compiler_runner_free(bound);
    ok = cbm_unlink(preferred) == 0 && ok;
    bound = cbm_compiler_runner_rebind(preflight, fixture.root, fixture.files, 4, fresh, NULL,
                                        error, sizeof(error));
    ok = ok && bound && !error[0];
    cbm_compiler_runner_free(bound);
    ok = th_append_file(fixture.a_path, "// changed\n") == 0 && ok;
    bound = cbm_compiler_runner_rebind(preflight, fixture.root, fixture.files, 4, fresh, NULL,
                                        error, sizeof(error));
    ok = ok && !bound && error[0];
    cbm_compiler_runner_free(bound);
    FILE *marker = cbm_fopen(fixture.marker, "rb");
    char data[16] = {0};
    size_t length = marker ? fread(data, 1, sizeof(data) - 1, marker) : 0;
    if (marker)
        fclose(marker);
    ok = ok && length == 4 && strcmp(data, "run\n") == 0 && no_runner_temporary(&fixture);
    cbm_compiler_runner_free(preflight);
    cbm_gbuf_free(empty);
    cbm_gbuf_free(fresh);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_runner_rejects_failed_incomplete_and_changed_outputs) {
    static const char *const modes[] = {"malformed", "incomplete", "nonzero", "changed",
                                        "oversized", "discovery_after_output", "probe_after_output"};
    static const char *const reasons[] = {
        "unsupported or incomplete", "unsupported or incomplete", "exit_nonzero",
        "manifest_source_changed",   "helper_output_budget",     "discovery", "resolution",
    };
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture);
    for (size_t i = 0; ok && i < sizeof(modes) / sizeof(modes[0]); i++) {
        ok = th_write_file(fixture.a_path, runner_source) == 0 &&
             cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", modes[i], 1) == 0;
        char error[256];
        CBMCompilerRun *run =
            ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, NULL,
                                             error, sizeof(error))
               : NULL;
        ok = ok && run && error[0] && runner_status_is(run, "typescript", "degraded") &&
             runner_status_context_is(run, false, false) &&
             !cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT) &&
             no_runner_temporary(&fixture) && cbm_file_exists(fixture.marker) &&
             (!reasons[i] || strstr(error, reasons[i]));
        cbm_compiler_runner_free(run);
    }
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_runner_rejects_transport_observations_changed_by_own_cleanup) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture);
#ifdef _WIN32
    ok = ok && cbm_setenv("TEMP", fixture.root, 1) == 0 &&
         cbm_setenv("TMP", fixture.root, 1) == 0;
#else
    ok = ok && cbm_setenv("TMPDIR", fixture.root, 1) == 0;
#endif
    ok = ok && cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "internal_transport", 1) == 0;
    char error[256] = {0};
    CBMCompilerRun *run =
        ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, NULL,
                                         error, sizeof(error))
           : NULL;
    ok = ok && run && strstr(error, "resolution") &&
         runner_status_is(run, "typescript", "degraded") &&
         !cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT) &&
         cbm_gbuf_node_count(fixture.graph) == 1 &&
         cbm_gbuf_find_by_qn(fixture.graph, "fixture.Target") &&
         cbm_file_exists(fixture.marker) && no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_runner_rejects_duplicate_manifest_and_missing_helper) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture);
    fixture.files[1] = fixture.files[0];
    char error[256];
    CBMCompilerRun *run =
        ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, NULL, error,
                                         sizeof(error))
           : NULL;
    ok = ok && run && error[0] && runner_status_is(run, "typescript", "degraded") &&
         strstr(error, "manifest_duplicate_path") && !cbm_file_exists(fixture.marker) &&
         no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    static char *const invalid_paths[] = {"../a.ts", ".tmp-rebase-shadow/a.ts", "/a.ts", "a//b.ts"};
    for (size_t i = 0; ok && i < sizeof(invalid_paths) / sizeof(invalid_paths[0]); i++) {
        fixture.files[1].rel_path = invalid_paths[i];
        run = cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, NULL,
                                          error, sizeof(error));
        ok = run && strstr(error, "manifest_source_invalid") &&
             !cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT) &&
             !cbm_file_exists(fixture.marker) && no_runner_temporary(&fixture);
        cbm_compiler_runner_free(run);
    }
    fixture.files[1] = (cbm_file_info_t){
        .path = fixture.b_path,
        .rel_path = "b.js",
        .language = CBM_LANG_JAVASCRIPT,
    };
    char missing[4096];
    snprintf(missing, sizeof(missing), "%s/absent-helper", fixture.root);
    (void)cbm_setenv("CBM_NODE_COMMAND", missing, 1);
    run = ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, NULL,
                                           error, sizeof(error))
             : NULL;
    ok = ok && run && error[0] && runner_status_is(run, "typescript", "degraded") &&
         !cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT) && no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_runner_empty_and_cancelled_inputs_do_not_spawn) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture);
    char error[256];
    CBMCompilerRun *run = ok ? cbm_compiler_runner_prepare(fixture.root, NULL, 0, fixture.graph,
                                                           NULL, error, sizeof(error))
                             : NULL;
    ok = ok && run && !error[0] && runner_status_is(run, "typescript", "no_files") &&
         !cbm_file_exists(fixture.marker) && no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    atomic_int cancel;
    atomic_init(&cancel, 1);
    run = ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, &cancel,
                                           error, sizeof(error))
             : NULL;
    ok = ok && run && strstr(error, "cancelled") && !cbm_file_exists(fixture.marker) &&
         no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

typedef struct {
    const char *marker;
    atomic_int *cancel;
} RunnerCancel;

static void *runner_cancel_child(void *data) {
    RunnerCancel *request = data;
    for (int i = 0; i < 500 && !cbm_file_exists(request->marker); i++) {
        cbm_usleep(10000);
    }
    atomic_store_explicit(request->cancel, 1, memory_order_relaxed);
    return NULL;
}

TEST(compiler_runner_cancellation_reaps_child_and_cleans_temp) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture);
    (void)cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "wait", 1);
    atomic_int cancel;
    atomic_init(&cancel, 0);
    RunnerCancel request = {fixture.marker, &cancel};
    cbm_thread_t thread;
    bool started = ok && cbm_thread_create(&thread, 0, runner_cancel_child, &request) == 0;
    char error[256];
    CBMCompilerRun *run =
        started ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph,
                                              &cancel, error, sizeof(error))
                : NULL;
    if (started) {
        ok = cbm_thread_join(&thread) == 0 && ok;
    }
    ok = ok && started && run && strstr(error, "cancelled") && cbm_file_exists(fixture.marker) &&
         runner_status_is(run, "typescript", "degraded") &&
         !cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT) && no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

#ifdef CBM_ENABLE_TEST_SEAMS
TEST(compiler_runner_timeout_reaps_child_and_cleans_temp) {
    RunnerFixture fixture;
    bool ok = runner_fixture(&fixture);
    (void)cbm_setenv("CBM_COMPILER_RUNNER_TEST_MODE", "wait", 1);
    cbm_compiler_runner_test_timeout_ms(200);
    char error[256];
    CBMCompilerRun *run =
        ok ? cbm_compiler_runner_prepare(fixture.root, fixture.files, 4, fixture.graph, NULL, error,
                                         sizeof(error))
           : NULL;
    cbm_compiler_runner_test_timeout_ms(0);
    ok = ok && run && strstr(error, "helper_timeout") &&
         runner_status_is(run, "typescript", "degraded") &&
         !cbm_compiler_runner_facts(run, CBM_LANG_TYPESCRIPT) && no_runner_temporary(&fixture);
    cbm_compiler_runner_free(run);
    runner_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}
#endif

SUITE(compiler_runner) {
    RUN_TEST(compiler_runner_disabled_has_no_side_effects);
    RUN_TEST(compiler_runner_retains_local_target_partial_status_and_rebind);
    RUN_TEST(compiler_runner_batches_mixed_ts_inputs_and_cleans_temp);
    RUN_TEST(compiler_runner_ts_file_index_rebind_retains_owner_and_orders_mixed_files);
    RUN_TEST(compiler_runner_ts_file_index_late_changes_fail_closed_and_clean_owner);
    RUN_TEST(compiler_runner_ts_file_profile_rejects_legacy_and_invalid_profiles);
    RUN_TEST(compiler_runner_reports_ts_helper_budgets);
    RUN_TEST(compiler_runner_ts_proof_profile_rejects_other_transport_identity);
    RUN_TEST(compiler_runner_ts_chunk_rejects_transport_probe_before_and_after_cleanup);
    RUN_TEST(compiler_runner_rebind_rechecks_manifest_source_and_fresh_declarations_without_child);
    RUN_TEST(compiler_runner_registry_failure_reports_degraded_and_keeps_exact_sites);
    RUN_TEST(compiler_runner_rejects_failed_incomplete_and_changed_outputs);
    RUN_TEST(compiler_runner_rejects_transport_observations_changed_by_own_cleanup);
    RUN_TEST(compiler_runner_rejects_duplicate_manifest_and_missing_helper);
    RUN_TEST(compiler_runner_empty_and_cancelled_inputs_do_not_spawn);
    RUN_TEST(compiler_runner_cancellation_reaps_child_and_cleans_temp);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(compiler_runner_timeout_reaps_child_and_cleans_temp);
#endif
}
