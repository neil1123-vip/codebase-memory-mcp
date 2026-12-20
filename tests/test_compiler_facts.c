#include "test_framework.h"
#include "test_helpers.h"
#include "foundation/mem_core.h"
#include "foundation/sha256.h"
#include "pipeline/compiler_facts.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/lsp_resolve.h"
#include "pipeline/pipeline_internal.h"
#include "store/store.h"
#include "tree_sitter/api.h"
#include <sqlite3.h>

extern const TSLanguage *tree_sitter_javascript(void);
extern bool test_compiler_load_baseline(cbm_gbuf_t *, const char *, const char *,
                                         const CBMCompilerInput *, size_t, size_t *, char **,
                                         char *, size_t);

static const char cf_zero_hash[] =
    "0000000000000000000000000000000000000000000000000000000000000000";

static char *cf_fixture_json_spans(const char *root, bool go, const char *path, const char *sha256,
                                  const char *kind, size_t decl, size_t decl_end, size_t name,
                                  size_t call) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc)
        return NULL;
    yyjson_mut_val *object = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, object);
    yyjson_mut_obj_add_uint(doc, object, "schema", 1);
    yyjson_mut_obj_add_str(doc, object, "language", go ? "go" : "typescript");
    yyjson_mut_obj_add_str(doc, object, "helper_version", go ? "go-package-facts-2" : "1.1.0");
    yyjson_mut_obj_add_str(doc, object, "status", "ok");
    yyjson_mut_obj_add_bool(doc, object, "complete", true);
    yyjson_mut_obj_add_strcpy(doc, object, "root", root);
    yyjson_mut_val *context = yyjson_mut_obj_add_obj(doc, object, "context");
    yyjson_mut_obj_add_str(doc, context, "tool_version", go ? "go1.27.3" : "5.9.3");
    const char *hashes[] = {"manifest_sha256", "config_sha256", "source_sha256",
                            "dependencies_sha256"};
    for (size_t i = 0; i < sizeof(hashes) / sizeof(hashes[0]); i++)
        yyjson_mut_obj_add_str(doc, context, hashes[i], cf_zero_hash);
    if (go) {
        yyjson_mut_obj_add_str(doc, context, "helper_sha256", cf_zero_hash);
        yyjson_mut_obj_add_str(doc, context, "tool_sha256", cf_zero_hash);
        yyjson_mut_obj_add_str(doc, context, "exports_sha256", cf_zero_hash);
        yyjson_mut_obj_add_str(doc, context, "cgo_policy", "disabled-for-pilot");
        yyjson_mut_obj_add_obj(doc, context, "env");
        yyjson_mut_val *patterns = yyjson_mut_obj_add_arr(doc, context, "patterns");
        yyjson_mut_arr_add_str(doc, patterns, "./...");
        yyjson_mut_obj_add_arr(doc, context, "build_flags");
    } else {
        yyjson_mut_obj_add_obj(doc, context, "options");
        yyjson_mut_val *project = yyjson_mut_obj_add_obj(doc, context, "project");
        yyjson_mut_obj_add_str(doc, project, "mode", "inferred");
        yyjson_mut_obj_add_arr(doc, project, "dependencies");
        yyjson_mut_obj_add_arr(doc, project, "probes");
        yyjson_mut_val *projects = yyjson_mut_obj_add_arr(doc, context, "projects");
        yyjson_mut_arr_add_val(projects, yyjson_mut_val_mut_copy(doc, project));
        yyjson_mut_val *discovery = yyjson_mut_obj_add_obj(doc, context, "discovery");
        yyjson_mut_obj_add_str(doc, discovery, "mode", "default");
        yyjson_mut_val *probes = yyjson_mut_obj_add_arr(doc, discovery, "probes");
        yyjson_mut_val *probe = yyjson_mut_arr_add_obj(doc, probes);
        char full[4096];
        snprintf(full, sizeof(full), "%s/tsconfig.json", root);
        yyjson_mut_obj_add_strcpy(doc, probe, "path", full);
        yyjson_mut_obj_add_bool(doc, probe, "exists", cbm_file_exists(full));
    }
    yyjson_mut_val *cache = yyjson_mut_obj_add_obj(doc, object, "cache");
    yyjson_mut_obj_add_str(doc, cache, "key", cf_zero_hash);
    yyjson_mut_obj_add_bool(doc, cache, "hit", false);
    yyjson_mut_val *files = yyjson_mut_obj_add_arr(doc, object, "files");
    yyjson_mut_val *entry = yyjson_mut_arr_add_obj(doc, files);
    yyjson_mut_obj_add_strcpy(doc, entry, "path", path);
    yyjson_mut_obj_add_strcpy(doc, entry, "sha256", sha256);
    const char *package = go ? "example.org/fixture" : "project:fixture";
    if (go) {
        yyjson_mut_val *keys = yyjson_mut_obj_add_obj(doc, cache, "package_keys");
        yyjson_mut_obj_add_str(doc, keys, package, cf_zero_hash);
        yyjson_mut_val *members = yyjson_mut_obj_add_obj(doc, cache, "package_files");
        yyjson_mut_val *paths = yyjson_mut_arr(doc);
        yyjson_mut_obj_add_val(doc, members, package, paths);
        yyjson_mut_arr_add_strcpy(doc, paths, path);
    }
    yyjson_mut_val *packages = yyjson_mut_obj_add_arr(doc, object, "packages");
    entry = yyjson_mut_arr_add_obj(doc, packages);
    yyjson_mut_obj_add_str(doc, entry, "id", package);
    yyjson_mut_obj_add_strcpy(doc, entry, "path", go ? package : root);
    yyjson_mut_obj_add_bool(doc, entry, go ? "ill_typed" : "external", false);
    yyjson_mut_val *types = yyjson_mut_obj_add_arr(doc, object, "types");
    entry = yyjson_mut_arr_add_obj(doc, types);
    yyjson_mut_obj_add_uint(doc, entry, "id", 1);
    yyjson_mut_obj_add_str(doc, entry, "kind", go ? "signature" : "function");
    yyjson_mut_obj_add_arr(doc, entry, "params");
    yyjson_mut_obj_add_arr(doc, entry, "returns");
    yyjson_mut_val *symbols = yyjson_mut_obj_add_arr(doc, object, "symbols");
    entry = yyjson_mut_arr_add_obj(doc, symbols);
    yyjson_mut_obj_add_uint(doc, entry, "id", 1);
    yyjson_mut_obj_add_str(doc, entry, "package_id", package);
    yyjson_mut_obj_add_str(doc, entry, "kind", kind);
    yyjson_mut_obj_add_str(doc, entry, "name", "Target");
    yyjson_mut_obj_add_uint(doc, entry, "type", 1);
    if (go) {
        yyjson_mut_obj_add_str(doc, entry, "package", package);
        yyjson_mut_obj_add_bool(doc, entry, "internal", true);
        yyjson_mut_obj_add_str(doc, entry, "location_status", "exact");
    }
    yyjson_mut_val *location = yyjson_mut_obj_add_obj(doc, entry, "declaration");
    yyjson_mut_obj_add_strcpy(doc, location, "path", path);
    yyjson_mut_obj_add_strcpy(doc, location, "sha256", sha256);
    yyjson_mut_obj_add_uint(doc, location, "start", decl);
    yyjson_mut_obj_add_uint(doc, location, "end", decl_end);
    yyjson_mut_obj_add_uint(doc, location, "name_start", name);
    yyjson_mut_obj_add_uint(doc, location, "name_end", name + 6);
    if (!go) {
        yyjson_mut_obj_add_bool(doc, location, "external", false);
        yyjson_mut_obj_add_bool(doc, location, "excluded", false);
    }
    yyjson_mut_val *sites = yyjson_mut_obj_add_arr(doc, object, "sites");
    entry = yyjson_mut_arr_add_obj(doc, sites);
    yyjson_mut_obj_add_str(doc, entry, "package_id", package);
    yyjson_mut_obj_add_strcpy(doc, entry, "path", path);
    yyjson_mut_obj_add_strcpy(doc, entry, "sha256", sha256);
    yyjson_mut_obj_add_uint(doc, entry, "start", call);
    yyjson_mut_obj_add_uint(doc, entry, "end", call + 8);
    yyjson_mut_obj_add_uint(doc, entry, "callee_start", call);
    yyjson_mut_obj_add_uint(doc, entry, "callee_end", call + 6);
    yyjson_mut_obj_add_str(doc, entry, "dispatch", "static");
    yyjson_mut_obj_add_uint(doc, entry, "target_symbol", 1);
    yyjson_mut_obj_add_str(doc, entry, "target_package", package);
    yyjson_mut_obj_add_uint(doc, entry, "type", 1);
    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return json;
}

/* Shared by native projection tests: the file contains a Target declaration
 * followed by a direct Target() call. The returned JSON is heap-owned. */
char *test_compiler_facts_fixture_json(const char *root, bool go, const char *path,
                                      const char *sha256) {
    char full[4096], source[4096];
    snprintf(full, sizeof(full), "%s/%s", root, path);
    FILE *file = cbm_fopen(full, "rb");
    if (!file)
        return NULL;
    size_t length = fread(source, 1, sizeof(source) - 1, file);
    bool failed = ferror(file) || !feof(file);
    fclose(file);
    if (failed)
        return NULL;
    source[length] = '\0';
    const char *name = strstr(source, "Target"), *call = NULL;
    if (!name)
        return NULL;
    for (const char *next = name + 1; (next = strstr(next, "Target()")); next++)
        call = next;
    const char *decl = strstr(source, go ? "func Target" : "function Target");
    const char *decl_end = decl ? strchr(decl, '}') : NULL;
    if (!call || !decl || !decl_end || decl_end >= call)
        return NULL;
    return cf_fixture_json_spans(root, go, path, sha256, go ? "function" : "FunctionDeclaration",
                                 (size_t)(decl - source), (size_t)(decl_end - source + 1),
                                 (size_t)(name - source), (size_t)(call - source));
}

typedef struct {
    char root[4096];
    const char *path;
    char sha256[65];
    CBMCompilerInput input;
    cbm_gbuf_t *graph;
    char *json;
    uint32_t name_start, name_end, call_start, call_end;
} CFFixture;

static bool cf_fixture(CFFixture *fixture, bool go) {
    memset(fixture, 0, sizeof(*fixture));
    const char *source =
        go ? "package fixture\n// \xe4\xb8\xad\xe6\x96\x87\nfunc Target() {}\nfunc Caller() { "
             "Target() }\n"
           : "// \xe4\xb8\xad\xe6\x96\x87\nfunction Target() {}\nfunction Caller() { Target(); }\n";
    if (!cbm_mkdir_p(".tmp-resolution-tests", 0755))
        return false;
    char pattern[] = ".tmp-resolution-tests/compiler-facts-XXXXXX";
    if (!cbm_mkdtemp(pattern) || !cbm_canonical_path(pattern, fixture->root, sizeof(fixture->root)))
        return false;
    cbm_normalize_path_sep(fixture->root);
    fixture->path = go ? "fixture.go" : "fixture.ts";
    if (th_write_file(TH_PATH(fixture->root, fixture->path), source) != 0)
        return false;
    cbm_sha256_hex(source, strlen(source), fixture->sha256);
    fixture->input = (CBMCompilerInput){fixture->path, fixture->sha256, strlen(source)};
    const char *name = strstr(source, "Target"), *call = name;
    for (const char *next = name + 1; (next = strstr(next, "Target()")); next++)
        call = next;
    fixture->name_start = (uint32_t)(name - source);
    fixture->name_end = fixture->name_start + 6;
    fixture->call_start = (uint32_t)(call - source);
    fixture->call_end = fixture->call_start + 8;
    fixture->graph = cbm_gbuf_new("fixture", fixture->root);
    fixture->json =
        test_compiler_facts_fixture_json(fixture->root, go, fixture->path, fixture->sha256);
    return fixture->graph && fixture->json;
}

static void cf_fixture_free(CFFixture *fixture) {
    cbm_gbuf_free(fixture->graph);
    free(fixture->json);
    if (fixture->root[0])
        th_rmtree(fixture->root);
}

static bool cf_node(CFFixture *fixture, const char *qn, uint32_t start, uint32_t end, int origin,
                    bool ambiguous) {
    char properties[512];
    snprintf(properties, sizeof(properties),
             "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":%d,"
             "\"source_sha256\":\"%s\",\"decl_ambiguous\":%s}",
             start, end, origin, fixture->sha256, ambiguous ? "true" : "false");
    return cbm_gbuf_upsert_node(fixture->graph, "Function", "Target", qn, fixture->path, 1, 1,
                                properties) != 0;
}

static CBMCompilerFacts *cf_parse_fixture(CFFixture *fixture, bool go, const char *json,
                                          char error[128]) {
    return cbm_compiler_facts_parse(json, strlen(json), fixture->root, go ? "go" : "typescript",
                                    &fixture->input, 1, fixture->graph, error, 128);
}

static yyjson_mut_doc *cf_mutable(const char *json) {
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    yyjson_mut_doc *copy = doc ? yyjson_doc_mut_copy(doc, NULL) : NULL;
    yyjson_doc_free(doc);
    return copy;
}

static void cf_set_str(yyjson_mut_doc *doc, yyjson_mut_val *object, const char *key,
                       const char *value) {
    yyjson_mut_obj_remove_key(object, key);
    yyjson_mut_obj_add_strcpy(doc, object, key, value);
}

static void cf_set_uint(yyjson_mut_doc *doc, yyjson_mut_val *object, const char *key,
                        uint64_t value) {
    yyjson_mut_obj_remove_key(object, key);
    yyjson_mut_obj_add_uint(doc, object, key, value);
}

/* The shared fixture has one local Target() call and a Missing type diagnostic. */
char *test_compiler_facts_local_targets_json(const char *snapshot_json, uint32_t scope_start,
                                             uint32_t scope_end, uint32_t diagnostic_start,
                                             uint32_t diagnostic_end) {
    yyjson_mut_doc *doc = cf_mutable(snapshot_json);
    if (!doc)
        return NULL;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *context = yyjson_mut_obj_get(root, "context");
    yyjson_mut_val *project = yyjson_mut_arr_get(yyjson_mut_obj_get(context, "projects"), 0);
    yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
    yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
    const char *directory = yyjson_mut_get_str(yyjson_mut_obj_get(root, "root"));
    const char *path = yyjson_mut_get_str(yyjson_mut_obj_get(site, "path"));
    if (!project || !symbol || !site || !directory || !path) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }
    cf_set_uint(doc, root, "schema", 2);
    cf_set_str(doc, root, "kind", "typescript_local_target_index");
    cf_set_str(doc, root, "profile", "lexical_target_v1");
    cf_set_str(doc, root, "status", "partial");
    yyjson_mut_obj_remove_key(root, "complete");
    yyjson_mut_obj_add_bool(doc, root, "complete", false);
    yyjson_mut_obj_remove_key(root, "types");
    yyjson_mut_obj_add_arr(doc, root, "types");
    yyjson_mut_obj_add_arr(doc, root, "errors");
    yyjson_mut_val *diagnostics = yyjson_mut_obj_add_arr(doc, root, "diagnostics");
    yyjson_mut_val *diagnostic = yyjson_mut_arr_add_obj(doc, diagnostics);
    char full[4096];
    snprintf(full, sizeof(full), "%s/%s", directory, path);
    yyjson_mut_obj_add_uint(doc, diagnostic, "code", 2304);
    yyjson_mut_obj_add_str(doc, diagnostic, "category", "Error");
    yyjson_mut_obj_add_strcpy(doc, diagnostic, "path", full);
    yyjson_mut_obj_add_uint(doc, diagnostic, "start", diagnostic_start);
    yyjson_mut_obj_add_uint(doc, diagnostic, "end", diagnostic_end);
    yyjson_mut_obj_add_str(doc, diagnostic, "context", "context:fixture");
    yyjson_mut_obj_add_str(doc, diagnostic, "message", "Cannot find name 'Missing'.");
    cf_set_str(doc, project, "id", "context:fixture");
    yyjson_mut_val *paths = yyjson_mut_obj_add_arr(doc, project, "analyzed_files");
    yyjson_mut_arr_add_strcpy(doc, paths, path);
    yyjson_mut_obj_add_val(doc, project, "diagnostics",
                           yyjson_mut_val_mut_copy(doc, diagnostics));
    yyjson_mut_val *items[] = {symbol, site};
    for (size_t i = 0; i < sizeof(items) / sizeof(*items); i++) {
        cf_set_uint(doc, items[i], "type", 0);
        yyjson_mut_val *contexts = yyjson_mut_obj_add_arr(doc, items[i], "contexts");
        yyjson_mut_arr_add_str(doc, contexts, "context:fixture");
    }
    cf_set_uint(doc, site, "signature", 0);
    cf_set_uint(doc, site, "receiver", 0);
    yyjson_mut_obj_add_arr(doc, site, "args");
    yyjson_mut_obj_add_arr(doc, site, "arguments");
    yyjson_mut_obj_add_arr(doc, site, "contextual_params");
    yyjson_mut_val *flags = yyjson_mut_obj_add_obj(doc, site, "type_flags");
    yyjson_mut_obj_add_bool(doc, flags, "any", false);
    yyjson_mut_obj_add_bool(doc, flags, "unknown", true);
    yyjson_mut_val *proof = yyjson_mut_obj_add_obj(doc, site, "proof");
    yyjson_mut_obj_add_str(doc, proof, "profile", "lexical_target_v1");
    yyjson_mut_obj_add_uint(doc, proof, "scope_start", scope_start);
    yyjson_mut_obj_add_uint(doc, proof, "scope_end", scope_end);
    yyjson_mut_obj_add_str(doc, proof, "name", "Target");
    yyjson_mut_val *summary = yyjson_mut_obj_add_obj(doc, root, "summary");
    yyjson_mut_obj_add_uint(doc, summary, "observed_calls", 1);
    yyjson_mut_obj_add_uint(doc, summary, "accepted_calls", 1);
    yyjson_mut_obj_add_uint(doc, summary, "diagnostic_count", 1);
    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return json;
}

static yyjson_mut_val *cf_test_fragment(yyjson_mut_doc *index_doc, yyjson_mut_val *package,
                                       yyjson_mut_val *types, yyjson_mut_val *symbols,
                                       yyjson_mut_val *sites, const char *helper, const char *key,
                                       const char *directory) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc)
        return NULL;
    yyjson_mut_val *value = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, value);
    yyjson_mut_obj_add_str(doc, value, "Key", "");
    yyjson_mut_obj_add_str(doc, value, "HelperSHA256", "");
    yyjson_mut_obj_add_str(doc, value, "PayloadSHA256", "");
    yyjson_mut_obj_add_val(doc, value, "Package", yyjson_mut_val_mut_copy(doc, package));
    yyjson_mut_obj_add_val(doc, value, "Types",
                           types ? yyjson_mut_val_mut_copy(doc, types) : yyjson_mut_null(doc));
    yyjson_mut_obj_add_val(doc, value, "Symbols",
                           symbols ? yyjson_mut_val_mut_copy(doc, symbols) : yyjson_mut_null(doc));
    yyjson_mut_obj_add_val(doc, value, "Sites",
                           sites ? yyjson_mut_val_mut_copy(doc, sites) : yyjson_mut_null(doc));
    char *payload = yyjson_mut_write(doc, 0, NULL), digest[65];
    if (!payload) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }
    cbm_sha256_hex(payload, strlen(payload), digest);
    free(payload);
    yyjson_mut_set_str(yyjson_mut_obj_get(value, "Key"), key);
    yyjson_mut_set_str(yyjson_mut_obj_get(value, "HelperSHA256"), helper);
    yyjson_mut_set_str(yyjson_mut_obj_get(value, "PayloadSHA256"), digest);
    size_t length;
    char *json = yyjson_mut_write(doc, 0, &length);
    char basename[96], full[4096];
    snprintf(basename, sizeof(basename), "package-%s.json", key);
    snprintf(full, sizeof(full), "%s/%s", directory, basename);
    bool written = json && cbm_mkdir_p(directory, 0755) && th_write_file(full, json) == 0;
    cbm_sha256_hex(json ? json : "", json ? length : 0, digest);
    free(json);
    yyjson_mut_doc_free(doc);
    if (!written)
        return NULL;
    yyjson_mut_val *descriptor = yyjson_mut_obj(index_doc);
    yyjson_mut_obj_add_strcpy(index_doc, descriptor, "file", basename);
    yyjson_mut_obj_add_strcpy(index_doc, descriptor, "sha256", digest);
    yyjson_mut_obj_add_uint(index_doc, descriptor, "byte_length", length);
    yyjson_mut_obj_add_uint(index_doc, descriptor, "types", yyjson_mut_arr_size(types));
    yyjson_mut_obj_add_uint(index_doc, descriptor, "symbols", yyjson_mut_arr_size(symbols));
    yyjson_mut_obj_add_uint(index_doc, descriptor, "sites", yyjson_mut_arr_size(sites));
    return descriptor;
}

/* Shared with pipeline tests. Only a single-package fixture is converted;
 * independent variants/failure states are added explicitly by each test. */
char *test_compiler_facts_package_index(const char *snapshot_json, const char *fragment_directory) {
    yyjson_mut_doc *doc = cf_mutable(snapshot_json);
    if (!doc)
        return NULL;
    yyjson_mut_val *value = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *packages = yyjson_mut_obj_get(value, "packages");
    yyjson_mut_val *package = yyjson_mut_arr_get(packages, 0);
    yyjson_mut_val *cache = yyjson_mut_obj_get(value, "cache");
    yyjson_mut_val *context = yyjson_mut_obj_get(value, "context");
    const char *root = yyjson_mut_get_str(yyjson_mut_obj_get(value, "root"));
    const char *id = yyjson_mut_get_str(yyjson_mut_obj_get(package, "id"));
    const char *key = id ? yyjson_mut_get_str(
                              yyjson_mut_obj_get(yyjson_mut_obj_get(cache, "package_keys"), id))
                        : NULL;
    const char *helper = yyjson_mut_get_str(yyjson_mut_obj_get(context, "helper_sha256"));
    if (yyjson_mut_arr_size(packages) != 1 || !root || !id || !key || !helper) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }
    if (!yyjson_mut_obj_get(package, "dir"))
        yyjson_mut_obj_add_strcpy(doc, package, "dir", root);
    if (!yyjson_mut_obj_get(package, "name"))
        yyjson_mut_obj_add_str(doc, package, "name", "fixture");
    if (!yyjson_mut_obj_get(package, "for_test"))
        yyjson_mut_obj_add_str(doc, package, "for_test", "");
    yyjson_mut_val *descriptor = cf_test_fragment(
        doc, package, yyjson_mut_obj_get(value, "types"), yyjson_mut_obj_get(value, "symbols"),
        yyjson_mut_obj_get(value, "sites"), helper, key, fragment_directory);
    if (!descriptor) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }
    cf_set_uint(doc, value, "schema", 2);
    cf_set_str(doc, value, "kind", "go_package_index");
    cf_set_str(doc, value, "helper_version", "go-package-facts-3");
    yyjson_mut_obj_add_bool(doc, value, "inventory_complete", true);
    yyjson_mut_obj_add_bool(doc, value, "input_snapshot_stable", true);
    yyjson_mut_obj_remove_key(value, "types");
    yyjson_mut_obj_remove_key(value, "symbols");
    yyjson_mut_obj_remove_key(value, "sites");
    cf_set_str(doc, package, "status", "complete");
    cf_set_str(doc, package, "key", key);
    yyjson_mut_val *paths =
        yyjson_mut_obj_get(yyjson_mut_obj_get(cache, "package_files"), id);
    yyjson_mut_obj_add_val(doc, package, "files", yyjson_mut_val_mut_copy(doc, paths));
    yyjson_mut_obj_add_val(doc, package, "fragment", descriptor);
    yyjson_mut_val *files = yyjson_mut_obj_get(value, "files");
    size_t file_count = yyjson_mut_arr_size(files);
    bool valid = true;
    for (size_t i = 0; i < file_count; i++) {
        yyjson_mut_val *file = yyjson_mut_arr_get(files, i);
        const char *path = yyjson_mut_get_str(yyjson_mut_obj_get(file, "path"));
        char full[4096];
        snprintf(full, sizeof(full), "%s/%s", root, path ? path : "");
        cbm_path_info_t info;
        if (!path || cbm_path_info_utf8(full, &info) != CBM_PATH_INFO_OK ||
            !info.is_regular || info.size < 0) {
            valid = false;
            break;
        }
        cf_set_uint(doc, file, "byte_length", (uint64_t)info.size);
        cf_set_str(doc, file, "selection", "selected");
        yyjson_mut_val *ids = yyjson_mut_obj_add_arr(doc, file, "package_ids");
        yyjson_mut_arr_add_strcpy(doc, ids, id);
    }
    yyjson_mut_val *summary = yyjson_mut_obj_add_obj(doc, value, "summary");
    yyjson_mut_obj_add_uint(doc, summary, "manifest_files", file_count);
    yyjson_mut_obj_add_uint(doc, summary, "selected_files", file_count);
    yyjson_mut_obj_add_uint(doc, summary, "selected_packages", 1);
    yyjson_mut_obj_add_uint(doc, summary, "complete_packages", 1);
    yyjson_mut_obj_add_uint(doc, summary, "authoritative_files", file_count);
    char *json = valid ? yyjson_mut_write(doc, 0, NULL) : NULL;
    yyjson_mut_doc_free(doc);
    return json;
}

static void cf_index_recount(yyjson_mut_doc *doc) {
    yyjson_mut_val *value = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *files = yyjson_mut_obj_get(value, "files");
    yyjson_mut_val *packages = yyjson_mut_obj_get(value, "packages");
    size_t complete = 0, failed = 0, unprocessed = 0, selected = 0, authoritative = 0;
    for (size_t i = 0; i < yyjson_mut_arr_size(packages); i++) {
        const char *status = yyjson_mut_get_str(
            yyjson_mut_obj_get(yyjson_mut_arr_get(packages, i), "status"));
        if (strcmp(status, "complete") == 0)
            complete++;
        else if (strcmp(status, "unprocessed") == 0)
            unprocessed++;
        else
            failed++;
    }
    for (size_t i = 0; i < yyjson_mut_arr_size(files); i++) {
        yyjson_mut_val *file = yyjson_mut_arr_get(files, i);
        yyjson_mut_val *ids = yyjson_mut_obj_get(file, "package_ids");
        bool eligible = yyjson_mut_arr_size(ids) != 0;
        selected += eligible;
        for (size_t j = 0; j < yyjson_mut_arr_size(ids); j++) {
            const char *id = yyjson_mut_get_str(yyjson_mut_arr_get(ids, j));
            bool member_complete = false;
            for (size_t k = 0; k < yyjson_mut_arr_size(packages); k++) {
                yyjson_mut_val *package = yyjson_mut_arr_get(packages, k);
                if (strcmp(yyjson_mut_get_str(yyjson_mut_obj_get(package, "id")), id) == 0)
                    member_complete =
                        strcmp(yyjson_mut_get_str(yyjson_mut_obj_get(package, "status")),
                               "complete") == 0;
            }
            eligible = eligible && member_complete;
        }
        authoritative += eligible;
    }
    yyjson_mut_obj_remove_key(value, "complete");
    yyjson_mut_obj_add_bool(doc, value, "complete", failed + unprocessed == 0);
    cf_set_str(doc, value, "status", failed + unprocessed == 0 ? "ok" : "partial");
    yyjson_mut_obj_remove_key(value, "summary");
    yyjson_mut_val *summary = yyjson_mut_obj_add_obj(doc, value, "summary");
    yyjson_mut_obj_add_uint(doc, summary, "manifest_files", yyjson_mut_arr_size(files));
    yyjson_mut_obj_add_uint(doc, summary, "selected_files", selected);
    yyjson_mut_obj_add_uint(doc, summary, "not_selected_files",
                            yyjson_mut_arr_size(files) - selected);
    yyjson_mut_obj_add_uint(doc, summary, "selected_packages", yyjson_mut_arr_size(packages));
    yyjson_mut_obj_add_uint(doc, summary, "complete_packages", complete);
    yyjson_mut_obj_add_uint(doc, summary, "failed_packages", failed);
    yyjson_mut_obj_add_uint(doc, summary, "unprocessed_packages", unprocessed);
    yyjson_mut_obj_add_uint(doc, summary, "authoritative_files", authoritative);
    yyjson_mut_obj_add_uint(doc, summary, "variant_blocked_files", selected - authoritative);
}

static bool cf_index_variant(CFFixture *fixture, yyjson_mut_doc *index_doc, int mode) {
    yyjson_mut_doc *source = cf_mutable(fixture->json);
    if (!source)
        return false;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(source);
    yyjson_mut_val *package = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "packages"), 0);
    const char *id = "example.org/fixture [example.org/fixture.test]";
    cf_set_str(source, package, "id", id);
    cf_set_str(source, package, "dir", fixture->root);
    cf_set_str(source, package, "name", "fixture");
    cf_set_str(source, package, "for_test", "example.org/fixture");
    yyjson_mut_val *sites = yyjson_mut_obj_get(root, "sites");
    for (size_t i = 0; i < yyjson_mut_arr_size(sites); i++)
        cf_set_str(source, yyjson_mut_arr_get(sites, i), "package_id", id);
    if (mode == 1)
        yyjson_mut_arr_clear(sites);
    else if (mode == 2)
        cf_set_uint(source, yyjson_mut_arr_get(sites, 0), "callee_start",
                     fixture->call_start + 1);
    else if (mode == 3)
        cf_set_str(source, yyjson_mut_arr_get(sites, 0), "dispatch", "function_value");
    else if (mode == 4)
        cf_set_str(source, yyjson_mut_arr_get(yyjson_mut_obj_get(root, "types"), 1), "name",
                    "string");
    yyjson_mut_val *index = yyjson_mut_doc_get_root(index_doc);
    yyjson_mut_val *cache = yyjson_mut_obj_get(index, "cache");
    char key[65];
    cbm_sha256_hex(id, strlen(id), key);
    yyjson_mut_val *descriptor = cf_test_fragment(
        index_doc, package, yyjson_mut_obj_get(root, "types"), yyjson_mut_obj_get(root, "symbols"),
        sites, cf_zero_hash, key, fixture->root);
    if (!descriptor) {
        yyjson_mut_doc_free(source);
        return false;
    }
    yyjson_mut_val *entry = yyjson_mut_val_mut_copy(index_doc, package);
    yyjson_mut_arr_add_val(yyjson_mut_obj_get(index, "packages"), entry);
    cf_set_str(index_doc, entry, "status", "complete");
    cf_set_str(index_doc, entry, "key", key);
    yyjson_mut_obj_add_val(index_doc, entry, "fragment", descriptor);
    yyjson_mut_val *paths = yyjson_mut_obj_add_arr(index_doc, entry, "files");
    yyjson_mut_arr_add_strcpy(index_doc, paths, fixture->path);
    yyjson_mut_obj_add_strcpy(index_doc, yyjson_mut_obj_get(cache, "package_keys"), id, key);
    yyjson_mut_obj_add_val(index_doc, yyjson_mut_obj_get(cache, "package_files"), id,
                           yyjson_mut_val_mut_copy(index_doc, paths));
    yyjson_mut_val *file = yyjson_mut_arr_get(yyjson_mut_obj_get(index, "files"), 0);
    yyjson_mut_arr_add_str(index_doc, yyjson_mut_obj_get(file, "package_ids"), id);
    cf_index_recount(index_doc);
    yyjson_mut_doc_free(source);
    return true;
}

static CBMCompilerFacts *cf_parse_index_fixture(CFFixture *fixture, const char *json,
                                                const CBMCompilerInput *inputs, size_t count,
                                                char error[256]) {
    return cbm_compiler_facts_parse_index(json, strlen(json), fixture->root, inputs, count,
                                           fixture->graph, fixture->root, error, 256);
}

static char *cf_test_index_with_unselected(yyjson_mut_doc *snapshot, const char *root,
                                          const CBMCompilerInput *unselected) {
    char *json = yyjson_mut_write(snapshot, 0, NULL);
    char *index = json ? test_compiler_facts_package_index(json, root) : NULL;
    free(json);
    yyjson_mut_doc *doc = index ? cf_mutable(index) : NULL;
    free(index);
    if (!doc)
        return NULL;
    yyjson_mut_val *value = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *file = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(value, "files"));
    yyjson_mut_obj_add_str(doc, file, "path", unselected->path);
    yyjson_mut_obj_add_str(doc, file, "sha256", unselected->sha256);
    yyjson_mut_obj_add_uint(doc, file, "byte_length", unselected->byte_length);
    yyjson_mut_obj_add_str(doc, file, "selection", "not_selected");
    yyjson_mut_obj_add_str(doc, file, "reason", "not_selected_by_go_list");
    if (strstr(unselected->path, ".go"))
        yyjson_mut_obj_add_bool(doc, file, "selection_verified", true);
    yyjson_mut_obj_add_arr(doc, file, "package_ids");
    cf_index_recount(doc);
    index = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return index;
}

extern char *test_compiler_facts_chunk_index(const char *, const char *);
extern char *test_compiler_facts_compact_chunk_index(const char *, const char *);

TEST(compiler_facts_go_unselected_requires_complete_exact_input) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    const char *path = "unselected.go", *source = "package fixture\n";
    char sha[65], error[256];
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, path), source), 0);
    cbm_sha256_hex(source, strlen(source), sha);
    CBMCompilerInput inputs[] = {fixture.input, {path, sha, strlen(source)}};
    yyjson_mut_doc *snapshot = cf_mutable(fixture.json);
    ASSERT_NOT_NULL(snapshot);
    char *v2 = cf_test_index_with_unselected(snapshot, fixture.root, &inputs[1]);
    yyjson_mut_doc_free(snapshot);
    ASSERT_NOT_NULL(v2);
    char *v3 = test_compiler_facts_chunk_index(v2, fixture.root);
    ASSERT_NOT_NULL(v3);
    char *v4 = test_compiler_facts_compact_chunk_index(v3, fixture.root);
    ASSERT_NOT_NULL(v4);
    char *jsons[] = {v2, v3, v4};
    CBMCompilerFacts *(*const parse[])(const char *, size_t, const char *,
                                      const CBMCompilerInput *, size_t, const cbm_gbuf_t *,
                                      const char *, char *, size_t) = {
        cbm_compiler_facts_parse_index, cbm_compiler_facts_parse_chunk_index,
        cbm_compiler_facts_parse_compact_chunk_index};
    for (size_t i = 0; i < sizeof(jsons) / sizeof(*jsons); i++) {
        CBMCompilerFacts *facts = parse[i](jsons[i], strlen(jsons[i]), fixture.root, inputs, 2,
                                           fixture.graph, fixture.root, error, sizeof(error));
        ASSERT_NOT_NULL(facts);
        ASSERT_TRUE(cbm_compiler_facts_go_file_unselected(facts, path, sha));
        ASSERT_FALSE(cbm_compiler_facts_go_file_unselected(facts, path, cf_zero_hash));
        ASSERT_FALSE(cbm_compiler_facts_go_file_unselected(facts, fixture.path, fixture.sha256));
        ASSERT_FALSE(cbm_compiler_facts_go_file_unselected(facts, "missing.go", sha));
        CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
            facts, fixture.root, inputs, 2, fixture.graph, error, sizeof(error));
        ASSERT_NOT_NULL(rebound);
        ASSERT_TRUE(cbm_compiler_facts_go_file_unselected(rebound, path, sha));
        cbm_compiler_facts_free(rebound);
        cbm_compiler_facts_free(facts);
    }
    yyjson_mut_doc *partial = cf_mutable(v2);
    ASSERT_NOT_NULL(partial);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(partial);
    yyjson_mut_val *unselected =
        yyjson_mut_arr_get(yyjson_mut_obj_get(root, "files"), 1);
    yyjson_mut_obj_remove_key(unselected, "selection_verified");
    char *legacy = yyjson_mut_write(partial, 0, NULL);
    ASSERT_NOT_NULL(legacy);
    CBMCompilerFacts *facts = cf_parse_index_fixture(&fixture, legacy, inputs, 2, error);
    ASSERT_NOT_NULL(facts);
    ASSERT_FALSE(cbm_compiler_facts_go_file_unselected(facts, path, sha));
    cbm_compiler_facts_free(facts);
    free(legacy);
    yyjson_mut_obj_add_bool(partial, unselected, "selection_verified", true);
    yyjson_mut_val *package =
        yyjson_mut_arr_get(yyjson_mut_obj_get(yyjson_mut_doc_get_root(partial), "packages"), 0);
    cf_set_str(partial, package, "status", "unprocessed");
    cf_set_str(partial, package, "reason", "fixture_budget");
    yyjson_mut_obj_remove_key(package, "fragment");
    cf_index_recount(partial);
    char *partial_json = yyjson_mut_write(partial, 0, NULL);
    yyjson_mut_doc_free(partial);
    ASSERT_NOT_NULL(partial_json);
    facts = cf_parse_index_fixture(&fixture, partial_json, inputs, 2, error);
    ASSERT_NOT_NULL(facts);
    ASSERT_FALSE(cbm_compiler_facts_go_file_unselected(facts, path, sha));
    cbm_compiler_facts_free(facts);
    free(partial_json);
    for (size_t i = 0; i < sizeof(jsons) / sizeof(*jsons); i++)
        free(jsons[i]);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_cgo_native_header_binding) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    const char *source = "package fixture\n/* #include \"native.h\" */\nimport \"C\"\n"
                         "func Target() {}\nfunc Caller() { C.Target(); Target(); C.DecoyX() }\n";
    const char *header_path = "native.h";
    const char *header_source = "static inline void Target(void) {}\n";
    char header_sha[65], error[256] = {0};
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, fixture.path), source), 0);
    cbm_sha256_hex(source, strlen(source), fixture.sha256);
    fixture.input.byte_length = strlen(source);
    fixture.call_start = (uint32_t)(strstr(source, "C.Target") - source);
    fixture.call_end = fixture.call_start + (uint32_t)strlen("C.Target()");
    size_t length = strlen(header_source);
    uint32_t name_start = (uint32_t)(strstr(header_source, "Target") - header_source);
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, header_path), header_source), 0);
    cbm_sha256_hex(header_source, length, header_sha);
    CBMCompilerInput inputs[] = {fixture.input, {header_path, header_sha, length}};

    char *source_snapshot = test_compiler_facts_fixture_json(fixture.root, true, fixture.path,
                                                             fixture.sha256);
    ASSERT_NOT_NULL(source_snapshot);
    yyjson_mut_doc *doc = cf_mutable(source_snapshot);
    free(source_snapshot);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *value = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *context = yyjson_mut_obj_get(value, "context");
    yyjson_mut_val *call = yyjson_mut_arr_get(yyjson_mut_obj_get(value, "sites"), 0);
    cf_set_uint(doc, call, "start", fixture.call_start);
    cf_set_uint(doc, call, "end", fixture.call_end);
    cf_set_uint(doc, call, "callee_start", fixture.call_start);
    cf_set_uint(doc, call, "callee_end", fixture.call_end - 2);
    cf_set_str(doc, context, "cgo_policy", "explicit-native");
    yyjson_mut_val *env = yyjson_mut_obj_get(context, "env");
    yyjson_mut_obj_add_str(doc, env, "GOOS", "linux");
    yyjson_mut_obj_add_str(doc, env, "GOHOSTOS", "linux");
    yyjson_mut_obj_add_str(doc, env, "GOARCH", "amd64");
    yyjson_mut_obj_add_str(doc, env, "GOHOSTARCH", "amd64");
    yyjson_mut_obj_add_str(doc, env, "CGO_ENABLED", "1");
    yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(value, "symbols"), 0);
    yyjson_mut_obj_remove_key(symbol, "type");
    cf_set_str(doc, symbol, "location_status", "cgo_native");
    yyjson_mut_val *decl = yyjson_mut_obj_get(symbol, "declaration");
    cf_set_str(doc, decl, "path", header_path);
    cf_set_str(doc, decl, "sha256", header_sha);
    cf_set_uint(doc, decl, "start", 0);
    cf_set_uint(doc, decl, "end", length);
    cf_set_uint(doc, decl, "name_start", name_start);
    cf_set_uint(doc, decl, "name_end", name_start + 6);
    char *index = cf_test_index_with_unselected(doc, fixture.root, &inputs[1]);
    ASSERT_NOT_NULL(index);

    const char *setting = "CBM_GO_FACTS_CGO";
    char *saved = cbm_env_dup(setting);
    bool ok = cbm_setenv(setting, "1", 1) == 0;
#ifdef __linux__
    CBMFileResult *raw =
        cbm_extract_file(header_source, (int)length, CBM_LANG_C, "fixture", header_path, 0,
                         NULL, NULL);
    const CBMDefinition *target = NULL;
    for (int i = 0; raw && i < raw->defs.count; i++) {
        const CBMDefinition *candidate = &raw->defs.items[i];
        if (strcmp(candidate->label, "Function") == 0 && strcmp(candidate->name, "Target") == 0)
            target = candidate;
    }
    CFFixture header_fixture = {.path = header_path, .graph = fixture.graph};
    memcpy(header_fixture.sha256, header_sha, sizeof(header_sha));
    const char *qn = "fixture.native.Target";
    ok = ok && target && target->name_start_byte == name_start &&
         target->name_end_byte == name_start + 6 &&
         target->name_source_origin == CBM_SOURCE_ORIGIN_RAW &&
         cf_node(&header_fixture, qn, target->name_start_byte, target->name_end_byte, 0, false);
    cbm_free_result(raw);
    CBMCompilerFacts *facts = cf_parse_index_fixture(&fixture, index, inputs, 2, error);
    const CBMCompilerSite *site =
        facts ? cbm_compiler_facts_find(facts, fixture.path, fixture.sha256,
                                       fixture.call_start, fixture.call_end) : NULL;
    ok = ok && site && site->target_qn && strcmp(site->target_qn, qn) == 0 &&
         strcmp(site->dispatch, "static") == 0;
    cbm_compiler_facts_free(facts);

    ok = cf_node(&header_fixture, qn, name_start + 1, name_start + 6, 0, false) && ok;
    facts = cf_parse_index_fixture(&fixture, index, inputs, 2, error);
    site = facts ? cbm_compiler_facts_find(facts, fixture.path, fixture.sha256,
                                          fixture.call_start, fixture.call_end) : NULL;
    ok = ok && site && !site->target_qn && site->reason &&
         strcmp(site->reason, "declaration_not_unique") == 0;
    cbm_compiler_facts_free(facts);

    const char *invalid_calls[] = {"Target()", "C.DecoyX()"};
    for (size_t i = 0; i < sizeof(invalid_calls) / sizeof(*invalid_calls); i++) {
        const char *text = strstr(source + fixture.call_end, invalid_calls[i]);
        size_t start = (size_t)(text - source), end = start + strlen(invalid_calls[i]);
        cf_set_uint(doc, call, "start", start);
        cf_set_uint(doc, call, "end", end);
        cf_set_uint(doc, call, "callee_start", start);
        cf_set_uint(doc, call, "callee_end", end - 2);
        char *bad_index = cf_test_index_with_unselected(doc, fixture.root, &inputs[1]);
        facts = bad_index ? cf_parse_index_fixture(&fixture, bad_index, inputs, 2, error) : NULL;
        ok = ok && bad_index && !facts && strstr(error, "invalid cgo native call");
        cbm_compiler_facts_free(facts);
        free(bad_index);
    }
#else
    CBMCompilerFacts *facts = cf_parse_index_fixture(&fixture, index, inputs, 2, error);
    ok = ok && !facts && strstr(error, "unsupported Go context");
    cbm_compiler_facts_free(facts);
#endif
    ok = cbm_unsetenv(setting) == 0 && ok;
    facts = cf_parse_index_fixture(&fixture, index, inputs, 2, error);
    ok = ok && !facts && strstr(error, "unsupported Go context");
    cbm_compiler_facts_free(facts);
    if (saved) {
        ok = cbm_setenv(setting, saved, 1) == 0 && ok;
        cbm_free(CBM_MEM_CLASS_OTHER, saved);
    }
    free(index);
    yyjson_mut_doc_free(doc);
    cf_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_facts_package_index_local_ids_and_lifetime) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
    char *json = test_compiler_facts_package_index(fixture.json, fixture.root), error[256];
    ASSERT_NOT_NULL(json);
    yyjson_mut_doc *doc = cf_mutable(json);
    free(json);
    ASSERT_TRUE(cf_index_variant(&fixture, doc, 0));
    json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    ASSERT_NOT_NULL(json);
    ASSERT_NULL(cf_parse_fixture(&fixture, true, json, error));
    CBMCompilerFacts *facts = cf_parse_index_fixture(&fixture, json, &fixture.input, 1, error);
    ASSERT_NOT_NULL(facts);
    ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
    const CBMCompilerSite *site =
        cbm_compiler_facts_find(facts, fixture.path, fixture.sha256, fixture.call_start,
                                  fixture.call_end);
    ASSERT_NOT_NULL(site);
    ASSERT_STR_EQ(site->target_qn, "fixture.Target");
    ASSERT_STR_EQ(site->dispatch, "static");
    ASSERT_EQ(site->type->kind, CBM_TYPE_FUNC);
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry registry;
    cbm_registry_init(&registry, &arena);
    ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &registry, NULL));
    ASSERT_EQ(registry.func_count, 0);
    cbm_arena_destroy(&arena);
    CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
        facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
    ASSERT_NOT_NULL(rebound);
    cbm_compiler_facts_free(rebound);
    ASSERT_EQ(th_append_file(TH_PATH(fixture.root, fixture.path), "// changed"), 0);
    ASSERT_NULL(cbm_compiler_facts_rebind(facts, fixture.root, &fixture.input, 1, fixture.graph,
                                           error, sizeof(error)));
    ASSERT_TRUE(strstr(error, "source hash") != NULL);
    free(json);
    free(fixture.json);
    fixture.json = NULL;
    cbm_gbuf_free(fixture.graph);
    fixture.graph = NULL;
    ASSERT_STR_EQ(site->target_qn, "fixture.Target");
    ASSERT_EQ(site->type->kind, CBM_TYPE_FUNC);
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_package_index_missing_and_conflicting_variants) {
    for (int mode = 1; mode <= 4; mode++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, true));
        ASSERT_TRUE(
            cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
        if (mode == 4) {
            yyjson_mut_doc *snapshot = cf_mutable(fixture.json);
            yyjson_mut_val *root = yyjson_mut_doc_get_root(snapshot);
            yyjson_mut_val *types = yyjson_mut_obj_get(root, "types");
            yyjson_mut_val *builtin = yyjson_mut_arr_add_obj(snapshot, types);
            yyjson_mut_obj_add_uint(snapshot, builtin, "id", 2);
            yyjson_mut_obj_add_str(snapshot, builtin, "kind", "builtin");
            yyjson_mut_obj_add_str(snapshot, builtin, "name", "int");
            yyjson_mut_arr_add_uint(snapshot,
                                    yyjson_mut_obj_get(yyjson_mut_arr_get(types, 0), "returns"), 2);
            free(fixture.json);
            fixture.json = yyjson_mut_write(snapshot, 0, NULL);
            yyjson_mut_doc_free(snapshot);
        }
        char *json = test_compiler_facts_package_index(fixture.json, fixture.root), error[256];
        ASSERT_NOT_NULL(json);
        yyjson_mut_doc *doc = cf_mutable(json);
        free(json);
        ASSERT_TRUE(cf_index_variant(&fixture, doc, mode));
        json = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        CBMCompilerFacts *facts = cf_parse_index_fixture(&fixture, json, &fixture.input, 1, error);
        ASSERT_NOT_NULL(facts);
        const CBMCompilerSite *site = cbm_compiler_facts_find(
            facts, fixture.path, fixture.sha256, fixture.call_start, fixture.call_end);
        ASSERT_NOT_NULL(site);
        ASSERT_STR_EQ(site->dispatch, "unknown");
        ASSERT_STR_EQ(site->reason, mode == 1 ? "variant_site_missing" : "variant_conflict");
        ASSERT_TRUE(cbm_type_is_unknown(site->type));
        ASSERT_NULL(site->target_qn);
        ASSERT_TRUE(cbm_compiler_facts_find_occurrence(
                        facts, fixture.path, fixture.sha256, fixture.call_start,
                        fixture.call_end) == site);
        ASSERT_TRUE(cbm_compiler_facts_find(facts, fixture.path, fixture.sha256,
                                             fixture.call_start, fixture.call_start + 6) == site);
        if (mode == 2)
            ASSERT_TRUE(cbm_compiler_facts_find(facts, fixture.path, fixture.sha256,
                                                 fixture.call_start + 1,
                                                 fixture.call_start + 6) == site);
        cbm_compiler_facts_free(facts);
        free(json);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_package_index_alias_collision_is_order_independent) {
    static const int orders[][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2},
                                   {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
    for (size_t order = 0; order < sizeof(orders) / sizeof(orders[0]); order++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *sites = yyjson_mut_obj_get(root, "sites");
        yyjson_mut_val *original = yyjson_mut_arr_get(sites, 0);
        yyjson_mut_arr_clear(sites);
        for (size_t i = 0; i < 3; i++) {
            yyjson_mut_val *site = yyjson_mut_val_mut_copy(doc, original);
            cf_set_uint(doc, site, "start", fixture.call_start - (uint32_t)orders[order][i]);
            cf_set_uint(doc, site, "end", fixture.call_end + (uint32_t)orders[order][i]);
            yyjson_mut_arr_add_val(sites, site);
        }
        char *snapshot = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        char *json = test_compiler_facts_package_index(snapshot, fixture.root), error[256];
        free(snapshot);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cf_parse_index_fixture(&fixture, json, &fixture.input, 1, error);
        ASSERT_NOT_NULL(facts);
        ASSERT_EQ(cbm_compiler_facts_count(facts), 3);
        const CBMCompilerSite *alias = cbm_compiler_facts_find(
            facts, fixture.path, fixture.sha256, fixture.call_start, fixture.call_start + 6);
        ASSERT_NOT_NULL(alias);
        ASSERT_STR_EQ(alias->reason, "site_span_conflict");
        ASSERT_NULL(alias->target_qn);
        for (uint32_t i = 0; i < 3; i++) {
            const CBMCompilerSite *site = cbm_compiler_facts_find(
                facts, fixture.path, fixture.sha256, fixture.call_start - i, fixture.call_end + i);
            ASSERT_NOT_NULL(site);
            ASSERT_STR_EQ(site->target_qn, "fixture.Target");
        }
        cbm_compiler_facts_free(facts);
        free(json);
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_package_index_partial_file_authority) {
    for (int scenario = 0; scenario < 4; scenario++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, true));
        ASSERT_TRUE(
            cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
        const char *extra_source = "package fixture\n", *extra_path = "extra.go";
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, extra_path), extra_source), 0);
        char extra_hash[65];
        cbm_sha256_hex(extra_source, strlen(extra_source), extra_hash);
        CBMCompilerInput inputs[] = {fixture.input,
                                     {extra_path, extra_hash, strlen(extra_source)}};
        char *json = test_compiler_facts_package_index(fixture.json, fixture.root), error[256];
        ASSERT_NOT_NULL(json);
        yyjson_mut_doc *doc = cf_mutable(json);
        free(json);
        yyjson_mut_val *value = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *files = yyjson_mut_obj_get(value, "files");
        yyjson_mut_val *extra = yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(files, 0));
        cf_set_str(doc, extra, "path", extra_path);
        cf_set_str(doc, extra, "sha256", extra_hash);
        cf_set_uint(doc, extra, "byte_length", strlen(extra_source));
        cf_set_str(doc, extra, "selection", "not_selected");
        cf_set_str(doc, extra, "reason", "not_selected_by_go_list");
        yyjson_mut_arr_clear(yyjson_mut_obj_get(extra, "package_ids"));
        yyjson_mut_arr_add_val(files, extra);
        bool related = scenario == 1 || scenario == 2;
        yyjson_mut_val *selected = related ? yyjson_mut_arr_get(files, 0) : extra;
        cf_set_str(doc, selected, "selection", "selected");
        const char *id = "example.org/unavailable";
        yyjson_mut_arr_add_str(doc, yyjson_mut_obj_get(selected, "package_ids"), id);
        yyjson_mut_val *packages = yyjson_mut_obj_get(value, "packages");
        yyjson_mut_val *failed = yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(packages, 0));
        cf_set_str(doc, failed, "id", id);
        cf_set_str(doc, failed, "path", id);
        cf_set_str(doc, failed, "status",
                    scenario == 2 ? "unprocessed" : scenario == 3 ? "budget" : "ill_typed");
        yyjson_mut_obj_remove_key(failed, "ill_typed");
        yyjson_mut_obj_add_bool(doc, failed, "ill_typed", scenario < 2);
        cf_set_str(doc, failed, "reason", "fixture dependency or budget");
        yyjson_mut_obj_remove_key(failed, "fragment");
        yyjson_mut_obj_add_null(doc, failed, "fragment");
        yyjson_mut_val *paths = yyjson_mut_obj_get(failed, "files");
        yyjson_mut_arr_clear(paths);
        yyjson_mut_arr_add_strcpy(doc, paths, related ? fixture.path : extra_path);
        char key[65];
        cbm_sha256_hex(id, strlen(id), key);
        cf_set_str(doc, failed, "key", key);
        yyjson_mut_arr_add_val(packages, failed);
        yyjson_mut_val *cache = yyjson_mut_obj_get(value, "cache");
        yyjson_mut_obj_add_strcpy(doc, yyjson_mut_obj_get(cache, "package_keys"), id, key);
        yyjson_mut_obj_add_val(doc, yyjson_mut_obj_get(cache, "package_files"), id,
                               yyjson_mut_val_mut_copy(doc, paths));
        cf_index_recount(doc);
        json = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        CBMCompilerFacts *facts = cf_parse_index_fixture(&fixture, json, inputs, 2, error);
        ASSERT_NOT_NULL(facts);
        const CBMCompilerSite *site = cbm_compiler_facts_find(
            facts, fixture.path, fixture.sha256, fixture.call_start, fixture.call_end);
        if (related) {
            ASSERT_NULL(site);
            ASSERT_EQ(cbm_compiler_facts_count(facts), 0);
        } else {
            ASSERT_NOT_NULL(site);
            ASSERT_STR_EQ(site->target_qn, "fixture.Target");
        }
        ASSERT_TRUE(yyjson_is_false(
            yyjson_obj_get(cbm_compiler_facts_json(facts), "complete")));
        cbm_compiler_facts_free(facts);
        free(json);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_package_index_aggregate_projection_budget) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
    char *original = fixture.json;
    for (int large_projection = 0; large_projection <= 1; large_projection++) {
        yyjson_mut_doc *snapshot = cf_mutable(original);
        yyjson_mut_val *value = yyjson_mut_doc_get_root(snapshot);
        yyjson_mut_val *types = yyjson_mut_obj_get(value, "types");
        size_t type_count = large_projection ? 34 : 70000;
        size_t parameter_count = large_projection ? 131072 : 0;
        for (size_t i = 1; i < type_count; i++) {
            yyjson_mut_val *type = yyjson_mut_arr_add_obj(snapshot, types);
            yyjson_mut_obj_add_uint(snapshot, type, "id", i + 1);
            yyjson_mut_obj_add_str(snapshot, type, "kind",
                                   large_projection ? "signature" : "unknown");
            if (parameter_count) {
                yyjson_mut_val *parameters = yyjson_mut_obj_add_arr(snapshot, type, "params");
                for (size_t j = 0; j < parameter_count; j++)
                    yyjson_mut_arr_add_uint(snapshot, parameters, 0);
            }
        }
        fixture.json = yyjson_mut_write(snapshot, 0, NULL);
        yyjson_mut_doc_free(snapshot);
        ASSERT_NOT_NULL(fixture.json);
        char *json = test_compiler_facts_package_index(fixture.json, fixture.root), error[256];
        ASSERT_NOT_NULL(json);
        yyjson_mut_doc *doc = cf_mutable(json);
        free(json);
        ASSERT_TRUE(cf_index_variant(&fixture, doc, 0));
        json = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cf_parse_index_fixture(&fixture, json, &fixture.input, 1, error);
        if (large_projection) {
            ASSERT_NULL(facts);
            ASSERT_TRUE(strstr(error, "projection budget") != NULL);
        } else {
            ASSERT_NOT_NULL(facts);
            ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
            ASSERT_STR_EQ(cbm_compiler_facts_site(facts, 0)->target_qn, "fixture.Target");
            cbm_compiler_facts_free(facts);
        }
        free(json);
        free(fixture.json);
    }
    fixture.json = original;
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_package_index_rejects_untrusted_fragments_and_coverage) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
    uint32_t caller_name = fixture.call_start - 11;
    char properties[512];
    snprintf(properties, sizeof(properties),
             "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
             "\"source_sha256\":\"%s\"}", caller_name, caller_name + 6, fixture.sha256);
    ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Caller", "fixture.Caller",
                                     fixture.path, 1, 1, properties) != 0);
    for (int scenario = 0; scenario < 14; scenario++) {
        yyjson_mut_doc *source = cf_mutable(fixture.json);
        yyjson_mut_val *snapshot = yyjson_mut_doc_get_root(source);
        if (scenario == 6)
            cf_set_uint(source,
                         yyjson_mut_arr_get(yyjson_mut_obj_get(snapshot, "sites"), 0),
                         "target_symbol", 99);
        else if (scenario == 10) {
            yyjson_mut_val *symbol =
                yyjson_mut_arr_get(yyjson_mut_obj_get(snapshot, "symbols"), 0);
            yyjson_mut_val *declaration = yyjson_mut_obj_get(symbol, "declaration");
            cf_set_uint(source, declaration, "start", caller_name - 5);
            cf_set_uint(source, declaration, "end", fixture.call_end + 2);
            cf_set_uint(source, declaration, "name_start", caller_name);
            cf_set_uint(source, declaration, "name_end", caller_name + 6);
        }
        char *snapshot_json = yyjson_mut_write(source, 0, NULL);
        yyjson_mut_doc_free(source);
        char *json = test_compiler_facts_package_index(snapshot_json, fixture.root), error[256];
        free(snapshot_json);
        ASSERT_NOT_NULL(json);
        yyjson_mut_doc *doc = cf_mutable(json);
        free(json);
        yyjson_mut_val *value = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *package = yyjson_mut_arr_get(yyjson_mut_obj_get(value, "packages"), 0);
        yyjson_mut_val *descriptor = yyjson_mut_obj_get(package, "fragment");
        if (scenario == 0)
            cf_set_str(doc, descriptor, "file", "../outside.json");
        else if (scenario == 1)
            cf_set_str(doc, descriptor, "sha256", cf_zero_hash);
        else if (scenario == 2)
            cf_set_uint(doc, descriptor, "byte_length",
                         yyjson_mut_get_uint(yyjson_mut_obj_get(descriptor, "byte_length")) + 1);
        else if (scenario == 3)
            cf_set_uint(doc, descriptor, "sites", 2);
        else if (scenario == 4)
            cf_set_str(doc, package, "path", "example.org/other");
        else if (scenario == 5) {
            const char *name = yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "file"));
            char full[4096], raw[8192];
            snprintf(full, sizeof(full), "%s/%s", fixture.root, name);
            FILE *file = cbm_fopen(full, "rb");
            ASSERT_NOT_NULL(file);
            size_t length = fread(raw, 1, sizeof(raw) - 1, file);
            ASSERT_FALSE(ferror(file));
            fclose(file);
            raw[length] = '\0';
            yyjson_mut_doc *fragment = cf_mutable(raw);
            ASSERT_NOT_NULL(fragment);
            yyjson_mut_set_str(
                yyjson_mut_obj_get(yyjson_mut_doc_get_root(fragment), "PayloadSHA256"),
                cf_zero_hash);
            char *changed = yyjson_mut_write(fragment, 0, &length), hash[65];
            ASSERT_NOT_NULL(changed);
            ASSERT_EQ(th_write_file(full, changed), 0);
            cbm_sha256_hex(changed, length, hash);
            cf_set_str(doc, descriptor, "sha256", hash);
            cf_set_uint(doc, descriptor, "byte_length", length);
            free(changed);
            yyjson_mut_doc_free(fragment);
        } else if (scenario == 7)
            cf_set_str(doc, yyjson_mut_obj_get(value, "context"), "helper_sha256",
                        "1111111111111111111111111111111111111111111111111111111111111111");
        else if (scenario == 8 || scenario == 9) {
            const char *key = scenario == 8 ? "inventory_complete" : "input_snapshot_stable";
            yyjson_mut_obj_remove_key(value, key);
            yyjson_mut_obj_add_bool(doc, value, key, false);
        } else if (scenario == 11)
            cf_set_uint(doc, yyjson_mut_obj_get(value, "summary"), "authoritative_files", 999);
        else if (scenario == 12)
            cf_set_uint(doc, descriptor, "types", 131073);
        else if (scenario == 13) {
            const char *name = yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "file"));
            char full[4096];
            snprintf(full, sizeof(full), "%s/%s", fixture.root, name);
            ASSERT_EQ(remove(full), 0);
            ASSERT_TRUE(cbm_mkdir_p(full, 0755));
        }
        json = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        CBMCompilerFacts *facts = cf_parse_index_fixture(&fixture, json, &fixture.input, 1, error);
        ASSERT_NULL(facts);
        ASSERT_TRUE(error[0] != '\0');
        if (scenario == 10)
            ASSERT_TRUE(strstr(error, "declaration name") != NULL);
        free(json);
    }
    cf_fixture_free(&fixture);
    PASS();
}

static bool cf_reject_mutation(CFFixture *fixture, bool go, yyjson_mut_doc *doc) {
    char *json = yyjson_mut_write(doc, 0, NULL), error[128];
    CBMCompilerFacts *facts = json ? cf_parse_fixture(fixture, go, json, error) : NULL;
    bool rejected = json && !facts && error[0];
    cbm_compiler_facts_free(facts);
    free(json);
    yyjson_mut_doc_free(doc);
    return rejected;
}

static yyjson_mut_val *cf_resolution_probe(yyjson_mut_doc *doc, const char *method,
                                            const char *argument, yyjson_mut_val *result) {
    yyjson_mut_val *context = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "context");
    yyjson_mut_val *project = yyjson_mut_arr_get(yyjson_mut_obj_get(context, "projects"), 0);
    yyjson_mut_val *probe = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(project, "probes"));
    yyjson_mut_obj_add_strcpy(doc, probe, "method", method);
    yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, probe, "args");
    yyjson_mut_arr_add_strcpy(doc, args, argument);
    yyjson_mut_obj_add_val(doc, probe, "result", result);
    return probe;
}

TEST(compiler_facts_exact_go_and_typescript) {
    for (int go = 0; go <= 1; go++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, go != 0));
        ASSERT_TRUE(
            cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
        char error[128];
        size_t before = cbm_mem_class_live_blocks(CBM_MEM_CLASS_RESOLVE);
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, go != 0, fixture.json, error);
        ASSERT_NOT_NULL(facts);
        ASSERT_GT(cbm_mem_class_live_blocks(CBM_MEM_CLASS_RESOLVE), before);
        ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
        const CBMCompilerSite *site = cbm_compiler_facts_find(facts, fixture.path, fixture.sha256,
                                                              fixture.call_start, fixture.call_end);
        ASSERT_NOT_NULL(site);
        ASSERT_STR_EQ(site->target_qn, "fixture.Target");
        ASSERT_STR_EQ(site->symbol_name, "Target");
        ASSERT_STR_EQ(site->dispatch, "static");
        ASSERT_FALSE(site->external_symbol);
        ASSERT_TRUE(cbm_compiler_facts_find(facts, fixture.path, fixture.sha256, fixture.call_start,
                                            fixture.call_start + 6) == site);
        ASSERT_NULL(cbm_compiler_facts_find(facts, fixture.path, fixture.sha256,
                                            fixture.call_start + 1, fixture.call_end));
        ASSERT_NULL(cbm_compiler_facts_find(facts, fixture.path, cf_zero_hash, fixture.call_start,
                                            fixture.call_end));
        ASSERT_NOT_NULL(yyjson_obj_get(cbm_compiler_facts_json(facts), "types"));
        free(fixture.json);
        fixture.json = NULL;
        cbm_gbuf_free(fixture.graph);
        fixture.graph = NULL;
        ASSERT_STR_EQ(site->target_qn, "fixture.Target");
        cbm_compiler_facts_free(facts);
        ASSERT_EQ(cbm_mem_class_live_blocks(CBM_MEM_CLASS_RESOLVE), before);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_declaration_identity_is_unique_and_raw) {
    for (int scenario = 0; scenario < 6; scenario++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, true));
        if (scenario != 5)
            ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start + (scenario == 4),
                                fixture.name_end, scenario == 0 ? 1 : 0, scenario == 1));
        if (scenario == 2)
            ASSERT_TRUE(
                cf_node(&fixture, "other.Target", fixture.name_start, fixture.name_end, 0, false));
        if (scenario == 3 || scenario == 5) {
            char properties[384];
            snprintf(properties, sizeof(properties),
                     "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
                     "\"source_sha256\":\"%s\"}",
                     fixture.name_start, fixture.name_end, fixture.sha256);
            ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Target", "rebase.Target",
                                             ".TMP-REBASE-OLD/fixture.go", 1, 1, properties) != 0);
        }
        char error[128];
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, true, fixture.json, error);
        ASSERT_NOT_NULL(facts);
        const CBMCompilerSite *site = cbm_compiler_facts_site(facts, 0);
        if (scenario == 3)
            ASSERT_STR_EQ(site->target_qn, "fixture.Target");
        else {
            ASSERT_NULL(site->target_qn);
            ASSERT_STR_EQ(site->dispatch, "unknown");
        }
        cbm_compiler_facts_free(facts);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_typescript_physical_declaration_matches_exact_anchor) {
    static const char *const logical = "fixture.Target";
    static const char *const markers[] = {
        ",\"js_physical_decl\":1",
        ",\"js_physical_decl\":1",
        "",
        ",\"js_physical_decl\":1,\"go_logical_qn\":\"fixture.Target\"",
    };
    for (size_t i = 0; i < sizeof(markers) / sizeof(markers[0]); i++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        CBMArena arena;
        cbm_arena_init(&arena);
        uint32_t offset = i == 1;
        char *physical = cbm_compiler_js_declaration_qn(
            &arena, logical, fixture.path, "Function", fixture.sha256,
            fixture.name_start + offset, fixture.name_end + offset, 0);
        ASSERT_NOT_NULL(physical);
        ASSERT_TRUE(cf_node(&fixture, logical, fixture.name_start, fixture.name_end, 0, true));
        char properties[512];
        snprintf(properties, sizeof(properties),
                 "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
                 "\"source_sha256\":\"%s\",\"js_logical_qn\":\"%s\"%s}",
                 fixture.name_start, fixture.name_end, fixture.sha256, logical, markers[i]);
        ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Target", physical,
                                         fixture.path, 1, 1, properties) != 0);
        char error[128];
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, fixture.json, error);
        ASSERT_NOT_NULL(facts);
        const CBMCompilerSite *site = cbm_compiler_facts_site(facts, 0);
        ASSERT_NOT_NULL(site);
        if (i == 0) {
            ASSERT_STR_EQ(site->target_qn, physical);
            ASSERT_STR_EQ(site->dispatch, "static");
        } else {
            ASSERT_NULL(site->target_qn);
            ASSERT_STR_EQ(site->dispatch, "unknown");
        }
        cbm_compiler_facts_free(facts);
        cbm_arena_destroy(&arena);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_typescript_discovery_is_rechecked_before_projection_and_rebind) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
    char config[4096], error[128];
    snprintf(config, sizeof(config), "%s/tsconfig.json", fixture.root);
    ASSERT_FALSE(cbm_file_exists(config));
    CBMCompilerFacts *absent = cf_parse_fixture(&fixture, false, fixture.json, error);
    ASSERT_NOT_NULL(absent);
    CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
        absent, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
    ASSERT_NOT_NULL(rebound);
    cbm_compiler_facts_free(rebound);

    /* The exported snapshot is already complete before the config appears. */
    ASSERT_EQ(th_write_file(config, "{}\n"), 0);
    ASSERT_NULL(cf_parse_fixture(&fixture, false, fixture.json, error));
    ASSERT_TRUE(strstr(error, "discovery changed") != NULL);
    ASSERT_NULL(cbm_compiler_facts_rebind(
        absent, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)));
    char *present_json = test_compiler_facts_fixture_json(
        fixture.root, false, fixture.path, fixture.sha256);
    ASSERT_NOT_NULL(present_json);
    CBMCompilerFacts *present = cf_parse_fixture(&fixture, false, present_json, error);
    ASSERT_NOT_NULL(present);
    rebound = cbm_compiler_facts_rebind(
        present, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
    ASSERT_NOT_NULL(rebound);
    cbm_compiler_facts_free(rebound);

    ASSERT_EQ(cbm_unlink(config), 0);
    ASSERT_NULL(cf_parse_fixture(&fixture, false, present_json, error));
    ASSERT_TRUE(strstr(error, "discovery changed") != NULL);
    ASSERT_NULL(cbm_compiler_facts_rebind(
        present, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)));
    rebound = cf_parse_fixture(&fixture, false, fixture.json, error);
    ASSERT_NOT_NULL(rebound);
    cbm_compiler_facts_free(rebound);
    cbm_compiler_facts_free(present);
    cbm_compiler_facts_free(absent);
    free(present_json);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_helper_digest_requires_all_files) {
    const char *names[] = {"main.mjs", "local-targets.mjs", "type-rows.mjs", "file-index.mjs",
                           "browser-pages.mjs", "node-resolution.cjs", "session-records.mjs"};
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++)
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, names[i]), names[i]), 0);

    /* Each file contains its basename. The producer hashes the JSON array of [name, SHA] pairs. */
    const char *expected = "aa7c20cfae2073a474d6ea8663f7278e63b28393d1290d67eec113fbf9bd2403";
    char digest[CBM_SHA256_HEX_LEN + 1];
    ASSERT_TRUE(cbm_compiler_facts_ts_helper_sha256(TH_PATH(fixture.root, "main.mjs"), digest));
    ASSERT_TRUE(strcmp(digest, expected) == 0);
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, "node-resolution.cjs"), "Node-resolution.cjs"), 0);
    ASSERT_TRUE(cbm_compiler_facts_ts_helper_sha256(TH_PATH(fixture.root, "main.mjs"), digest));
    ASSERT_TRUE(strcmp(digest, expected) != 0);
    ASSERT_FALSE(cbm_compiler_facts_ts_helper_sha256(TH_PATH(fixture.root, fixture.path), digest));
    ASSERT_EQ(cbm_unlink(TH_PATH(fixture.root, "session-records.mjs")), 0);
    ASSERT_FALSE(cbm_compiler_facts_ts_helper_sha256(TH_PATH(fixture.root, "main.mjs"), digest));
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_dependencies_are_rechecked_before_projection_and_rebind) {
    const char *names[] = {"tsconfig.json", "external.d.ts", "package.json"};
    const char *original[] = {"{}\n", "export const item: number;\n", "{\"type\":\"module\"}\n"};
    const char *changed[] = {"[]\n", "export const item: string;\n", "{\"type\":\"common\"}\n"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
        char path[4096], sha256[65], error[128];
        snprintf(path, sizeof(path), "%s/%s", fixture.root, names[i]);
        ASSERT_EQ(strlen(original[i]), strlen(changed[i]));
        ASSERT_EQ(th_write_file(path, original[i]), 0);
        free(fixture.json);
        fixture.json = test_compiler_facts_fixture_json(
            fixture.root, false, fixture.path, fixture.sha256);
        ASSERT_NOT_NULL(fixture.json);
        cbm_sha256_hex(original[i], strlen(original[i]), sha256);
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *context = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "context");
        yyjson_mut_val *projects = yyjson_mut_obj_get(context, "projects");
        yyjson_mut_val *project = yyjson_mut_arr_get(projects, 0);
        yyjson_mut_val *dependency = yyjson_mut_arr_add_obj(
            doc, yyjson_mut_obj_get(project, "dependencies"));
        yyjson_mut_obj_add_strcpy(doc, dependency, "path", path);
        yyjson_mut_obj_add_strcpy(doc, dependency, "sha256", sha256);
        yyjson_mut_arr_add_val(projects, yyjson_mut_val_mut_copy(doc, project));
        char *json = yyjson_mut_write(doc, 0, NULL);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, json, error);
        ASSERT_NOT_NULL(facts);
        CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
            facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
        ASSERT_NOT_NULL(rebound);
        cbm_compiler_facts_free(rebound);
        ASSERT_EQ(th_write_file(path, changed[i]), 0);
        ASSERT_NULL(cf_parse_fixture(&fixture, false, json, error));
        ASSERT_TRUE(strstr(error, "dependency changed") != NULL);
        ASSERT_NULL(cbm_compiler_facts_rebind(
            facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)));
        ASSERT_TRUE(strstr(error, "dependency changed") != NULL);
        ASSERT_EQ(th_write_file(path, original[i]), 0);
        rebound = cbm_compiler_facts_rebind(
            facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
        ASSERT_NOT_NULL(rebound);
        cbm_compiler_facts_free(rebound);
        ASSERT_EQ(cbm_unlink(path), 0);
        ASSERT_NULL(cf_parse_fixture(&fixture, false, json, error));
        ASSERT_NULL(cbm_compiler_facts_rebind(
            facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)));
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_typescript_resolution_observations_are_rechecked_before_projection_and_rebind) {
    static const char *const methods[] = {
        "exists", "fileExists", "directoryExists", "canonical", "readable",
        "entries", "entries", "entries", "entries", "readable",
    };
    for (size_t scenario = 0; scenario < sizeof(methods) / sizeof(methods[0]); scenario++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        char path[4096], child[4096], sha256[65], error[128];
        snprintf(path, sizeof(path), "%s/lookup", fixture.root);
        snprintf(child, sizeof(child), "%s/member", path);
        if (scenario == 1 || scenario == 4)
            ASSERT_EQ(th_write_file(path, "before"), 0);
        if (scenario == 2 || (scenario >= 5 && scenario <= 7))
            ASSERT_TRUE(cbm_mkdir_p(path, 0755));
        if (scenario == 6 || scenario == 7)
            ASSERT_EQ(th_write_file(child, "member"), 0);
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *result = NULL;
        if (scenario <= 2) {
            result = yyjson_mut_bool(doc, scenario != 0);
        } else if (scenario == 3 || scenario == 8 || scenario == 9) {
            result = yyjson_mut_null(doc);
        } else if (scenario == 4) {
            cbm_sha256_hex("before", 6, sha256);
            result = yyjson_mut_strcpy(doc, sha256);
        } else {
            result = yyjson_mut_obj(doc);
            yyjson_mut_val *files = yyjson_mut_obj_add_arr(doc, result, "files");
            yyjson_mut_obj_add_arr(doc, result, "directories");
            if (scenario == 6 || scenario == 7)
                yyjson_mut_arr_add_str(doc, files, "member");
        }
        cf_resolution_probe(doc, methods[scenario], path, result);
        char *json = yyjson_mut_write(doc, 0, NULL);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, json, error);
        ASSERT_NOT_NULL(facts);
        CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
            facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
        ASSERT_NOT_NULL(rebound);
        cbm_compiler_facts_free(rebound);
        switch (scenario) {
        case 0:
        case 3:
        case 9: ASSERT_EQ(th_write_file(path, "appeared"), 0); break;
        case 1:
            ASSERT_EQ(cbm_unlink(path), 0);
            ASSERT_TRUE(cbm_mkdir_p(path, 0755));
            break;
        case 2:
            ASSERT_EQ(cbm_rmdir(path), 0);
            ASSERT_EQ(th_write_file(path, "changed type"), 0);
            break;
        case 4: ASSERT_EQ(th_write_file(path, "after!"), 0); break;
        case 5: ASSERT_EQ(th_write_file(child, "added"), 0); break;
        case 6: ASSERT_EQ(cbm_unlink(child), 0); break;
        case 7:
            ASSERT_EQ(cbm_unlink(child), 0);
            ASSERT_TRUE(cbm_mkdir_p(child, 0755));
            break;
        case 8: ASSERT_TRUE(cbm_mkdir_p(path, 0755)); break;
        }
        ASSERT_NULL(cf_parse_fixture(&fixture, false, json, error));
        ASSERT_TRUE(error[0]);
        ASSERT_NULL(cbm_compiler_facts_rebind(
            facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)));
        ASSERT_TRUE(error[0]);
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_typescript_environment_observations_are_rechecked) {
    const char *name = "CBM_TEST_COMPILER_RESOLUTION_VALUE";
    char *saved = cbm_env_dup(name);
    CFFixture fixture;
    bool ok = cf_fixture(&fixture, false) && cbm_setenv(name, "before", 1) == 0;
    yyjson_mut_doc *doc = ok ? cf_mutable(fixture.json) : NULL;
    if (doc)
        cf_resolution_probe(doc, "getEnvironmentVariable", name, yyjson_mut_str(doc, "before"));
    char *json = doc ? yyjson_mut_write(doc, 0, NULL) : NULL, error[128] = {0};
    CBMCompilerFacts *facts = json ? cf_parse_fixture(&fixture, false, json, error) : NULL;
    CBMCompilerFacts *rebound = facts ? cbm_compiler_facts_rebind(
        facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)) : NULL;
    ok = ok && facts && rebound;
    cbm_compiler_facts_free(rebound);
    ok = cbm_setenv(name, "after", 1) == 0 && ok;
    CBMCompilerFacts *changed = json ? cf_parse_fixture(&fixture, false, json, error) : NULL;
    rebound = facts ? cbm_compiler_facts_rebind(
        facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)) : NULL;
    ok = ok && !changed && !rebound && error[0];
    cbm_compiler_facts_free(changed);
    cbm_compiler_facts_free(rebound);
    cbm_compiler_facts_free(facts);
    free(json);
    yyjson_mut_doc_free(doc);
    if (saved) {
        ok = cbm_setenv(name, saved, 1) == 0 && ok;
        cbm_free(CBM_MEM_CLASS_OTHER, saved);
    } else {
        ok = cbm_unsetenv(name) == 0 && ok;
    }
    cf_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_facts_typescript_environment_presence_is_rechecked) {
    const char *name = "CBM_TEST_COMPILER_RESOLUTION_PRESENCE";
    char *saved = cbm_env_dup(name);
    CFFixture fixture;
    bool ok = cf_fixture(&fixture, false) && cbm_unsetenv(name) == 0;
    yyjson_mut_doc *doc = ok ? cf_mutable(fixture.json) : NULL;
    if (doc)
        cf_resolution_probe(doc, "environmentVariablePresent", name, yyjson_mut_bool(doc, false));
    char *json = doc ? yyjson_mut_write(doc, 0, NULL) : NULL, error[128] = {0};
    CBMCompilerFacts *facts = json ? cf_parse_fixture(&fixture, false, json, error) : NULL;
    ok = ok && facts;
#ifdef _WIN32
    ok = SetEnvironmentVariableW(L"CBM_TEST_COMPILER_RESOLUTION_PRESENCE", L"") != 0 && ok;
#else
    ok = cbm_setenv(name, "", 1) == 0 && ok;
#endif
    CBMCompilerFacts *changed = json ? cf_parse_fixture(&fixture, false, json, error) : NULL;
    CBMCompilerFacts *rebound = facts ? cbm_compiler_facts_rebind(
        facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)) : NULL;
    ok = ok && !changed && !rebound && strstr(error, "environment changed");
    cbm_compiler_facts_free(changed);
    cbm_compiler_facts_free(rebound);
    ok = cbm_setenv(name, "long-value", 1) == 0 && ok;
    rebound = facts ? cbm_compiler_facts_rebind(
        facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)) : NULL;
    ok = ok && !rebound && strstr(error, "environment changed");
    cbm_compiler_facts_free(rebound);
    cbm_compiler_facts_free(facts);
    free(json);
    yyjson_mut_doc_free(doc);
    if (saved) {
        ok = cbm_setenv(name, saved, 1) == 0 && ok;
        cbm_free(CBM_MEM_CLASS_OTHER, saved);
    } else {
        ok = cbm_unsetenv(name) == 0 && ok;
    }
    cf_fixture_free(&fixture);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(compiler_facts_typescript_alias_observations_reject_retargeting) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    char first[4096], second[4096], alias[4096], canonical[4096], error[128];
    snprintf(first, sizeof(first), "%s/first.d.ts", fixture.root);
    snprintf(second, sizeof(second), "%s/second.d.ts", fixture.root);
    snprintf(alias, sizeof(alias), "%s/alias.d.ts", fixture.root);
    ASSERT_EQ(th_write_file(first, "export const item: number;\n"), 0);
    ASSERT_EQ(th_write_file(second, "export const item: number;\n"), 0);
#ifdef _WIN32
    wchar_t *wide_alias = cbm_utf8_to_wide(alias), *wide_first = cbm_utf8_to_wide(first);
    ASSERT_NOT_NULL(wide_alias);
    ASSERT_NOT_NULL(wide_first);
    cbm_win_path_normalize_wide_separators(wide_alias);
    cbm_win_path_normalize_wide_separators(wide_first);
    bool linked = CreateSymbolicLinkW(wide_alias, wide_first, 2) != 0;
    DWORD link_error = linked ? ERROR_SUCCESS : GetLastError();
    if (!linked && link_error == ERROR_INVALID_PARAMETER) {
        linked = CreateSymbolicLinkW(wide_alias, wide_first, 0) != 0;
        link_error = linked ? ERROR_SUCCESS : GetLastError();
    }
    free(wide_first);
    free(wide_alias);
    if (!linked && (link_error == ERROR_PRIVILEGE_NOT_HELD ||
                    link_error == ERROR_ACCESS_DENIED || link_error == ERROR_NOT_SUPPORTED)) {
        cf_fixture_free(&fixture);
        SKIP_PLATFORM("Windows symlink creation unavailable without additional privileges");
    }
    ASSERT_TRUE(linked);
#else
    ASSERT_EQ(symlink(first, alias), 0);
#endif
    ASSERT_TRUE(cbm_canonical_path(alias, canonical, sizeof(canonical)));
    cbm_normalize_path_sep(canonical);
    const char *methods[] = {"canonical", "realpath"};
    char *snapshots[2] = {0};
    CBMCompilerFacts *facts[2] = {0};
    for (size_t i = 0; i < 2; i++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        ASSERT_NOT_NULL(doc);
        cf_resolution_probe(doc, methods[i], alias, yyjson_mut_strcpy(doc, canonical));
        snapshots[i] = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        ASSERT_NOT_NULL(snapshots[i]);
        facts[i] = cf_parse_fixture(&fixture, false, snapshots[i], error);
        ASSERT_NOT_NULL(facts[i]);
        CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
            facts[i], fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
        ASSERT_NOT_NULL(rebound);
        cbm_compiler_facts_free(rebound);
    }
    ASSERT_EQ(cbm_unlink(alias), 0);
#ifdef _WIN32
    wide_alias = cbm_utf8_to_wide(alias);
    wchar_t *wide_second = cbm_utf8_to_wide(second);
    ASSERT_NOT_NULL(wide_alias);
    ASSERT_NOT_NULL(wide_second);
    cbm_win_path_normalize_wide_separators(wide_alias);
    cbm_win_path_normalize_wide_separators(wide_second);
    linked = CreateSymbolicLinkW(wide_alias, wide_second, 2) != 0;
    if (!linked && GetLastError() == ERROR_INVALID_PARAMETER)
        linked = CreateSymbolicLinkW(wide_alias, wide_second, 0) != 0;
    free(wide_second);
    free(wide_alias);
    ASSERT_TRUE(linked);
#else
    ASSERT_EQ(symlink(second, alias), 0);
#endif
    for (size_t i = 0; i < 2; i++) {
        ASSERT_NULL(cf_parse_fixture(&fixture, false, snapshots[i], error));
        ASSERT_NULL(cbm_compiler_facts_rebind(
            facts[i], fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)));
        cbm_compiler_facts_free(facts[i]);
        free(snapshots[i]);
    }
    ASSERT_EQ(cbm_unlink(alias), 0);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_resolution_observations_accept_fallbacks_roots_and_unicode_sets) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    char directory[4096], missing[4096], root[4], error[128];
    snprintf(directory, sizeof(directory), "%s/entries", fixture.root);
    snprintf(missing, sizeof(missing), "%s/missing", fixture.root);
    snprintf(root, sizeof(root), "%s", "/");
    if (fixture.root[1] == ':')
        snprintf(root, sizeof(root), "%c:/", fixture.root[0]);
    ASSERT_TRUE(cbm_mkdir_p(directory, 0755));
    const char *names[] = {
        "\xf0\x9f\x98\x80", "\xee\x80\x80", "z",
#ifndef _WIN32
        "notes:2026.txt", "back\\slash", "control\001name",
#endif
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        ASSERT_EQ(th_write_file(TH_PATH(directory, names[i]), "entry"), 0);
    ASSERT_TRUE(cbm_mkdir_p(TH_PATH(directory, "\xe4\xb8\xad"), 0755));
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    ASSERT_NOT_NULL(doc);
    cf_resolution_probe(doc, "directoryExists", root, yyjson_mut_true(doc));
    cf_resolution_probe(doc, "realpath", missing, yyjson_mut_strcpy(doc, missing));
    yyjson_mut_val *result = yyjson_mut_obj(doc);
    yyjson_mut_val *files = yyjson_mut_obj_add_arr(doc, result, "files");
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        yyjson_mut_arr_add_str(doc, files, names[i]);
    yyjson_mut_val *directories = yyjson_mut_obj_add_arr(doc, result, "directories");
    yyjson_mut_arr_add_str(doc, directories, "\xe4\xb8\xad");
    cf_resolution_probe(doc, "entries", directory, result);
    char *json = yyjson_mut_write(doc, 0, NULL);
    ASSERT_NOT_NULL(json);
    CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, json, error);
    ASSERT_NOT_NULL(facts);
    CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
        facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
    ASSERT_NOT_NULL(rebound);
    cbm_compiler_facts_free(rebound);
    cbm_compiler_facts_free(facts);
    free(json);
    yyjson_mut_doc_free(doc);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_resolution_observations_reject_malformed_evidence) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    for (int scenario = 0; scenario < 38; scenario++) {
#ifndef _WIN32
        if (scenario == 31 || scenario == 32)
            continue;
#endif
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *context = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "context");
        yyjson_mut_val *project = yyjson_mut_arr_get(yyjson_mut_obj_get(context, "projects"), 0);
        yyjson_mut_val *probes = yyjson_mut_obj_get(project, "probes");
        yyjson_mut_val *probe =
            cf_resolution_probe(doc, "exists", fixture.root, yyjson_mut_true(doc));
        yyjson_mut_val *args = yyjson_mut_obj_get(probe, "args"), *result = NULL;
        if (scenario >= 23 && scenario <= 34) {
            cf_set_str(doc, probe, "method", "entries");
            yyjson_mut_obj_remove_key(probe, "result");
            result = yyjson_mut_obj_add_obj(doc, probe, "result");
            yyjson_mut_obj_add_arr(doc, result, "files");
            yyjson_mut_obj_add_arr(doc, result, "directories");
        }
        switch (scenario) {
        case 0: yyjson_mut_obj_remove_key(project, "probes"); break;
        case 1: cf_set_str(doc, project, "probes", "not an array"); break;
        case 2:
            yyjson_mut_arr_clear(probes);
            yyjson_mut_arr_add_bool(doc, probes, true);
            break;
        case 3: cf_set_str(doc, probe, "method", "futureMethod"); break;
        case 4: yyjson_mut_obj_add_bool(doc, probe, "extra", true); break;
        case 5: yyjson_mut_obj_remove_key(probe, "method"); break;
        case 6: yyjson_mut_obj_remove_key(probe, "args"); break;
        case 7: cf_set_str(doc, probe, "args", fixture.root); break;
        case 8: yyjson_mut_arr_clear(args); break;
        case 9: yyjson_mut_arr_add_str(doc, args, "second"); break;
        case 10:
            yyjson_mut_arr_clear(args);
            yyjson_mut_arr_add_uint(doc, args, 1);
            break;
        case 11:
        case 12:
        case 13:
            yyjson_mut_arr_clear(args);
            if (scenario == 11)
                yyjson_mut_arr_add_str(doc, args, "relative/path");
            else if (scenario == 12)
                yyjson_mut_arr_add_str(doc, args, "C:\\bad\\path");
            else
                yyjson_mut_arr_add_strncpy(doc, args, "/bad\0/path", 10);
            break;
        case 14: yyjson_mut_obj_remove_key(probe, "result"); break;
        case 15: cf_set_str(doc, probe, "result", "true"); break;
        case 16:
            cf_set_str(doc, probe, "method", "canonical");
            cf_set_uint(doc, probe, "result", 1);
            break;
        case 17:
            cf_set_str(doc, probe, "method", "canonical");
            cf_set_str(doc, probe, "result", "relative/path");
            break;
        case 18:
        case 19:
            cf_set_str(doc, probe, "method", "readable");
            cf_set_str(doc, probe, "result", scenario == 18 ? "invalid" :
                "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
            break;
        case 20:
        case 21:
        case 22:
            cf_set_str(doc, probe, "method", "getEnvironmentVariable");
            yyjson_mut_arr_clear(args);
            yyjson_mut_arr_add_str(doc, args, scenario == 20 ? "" :
                                                scenario == 21 ? "BAD=NAME" : "CBM_TEST_VALUE");
            if (scenario != 22)
                cf_set_str(doc, probe, "result", "");
            break;
        case 23: cf_set_uint(doc, probe, "result", 1); break;
        case 24: cf_set_str(doc, result, "files", "not an array"); break;
        case 25:
            yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(result, "directories"), 1);
            break;
        case 26:
            yyjson_mut_arr_add_str(doc, yyjson_mut_obj_get(result, "files"), "same");
            yyjson_mut_arr_add_str(doc, yyjson_mut_obj_get(result, "files"), "same");
            break;
        case 27:
            yyjson_mut_arr_add_str(doc, yyjson_mut_obj_get(result, "files"), "same");
            yyjson_mut_arr_add_str(doc, yyjson_mut_obj_get(result, "directories"), "same");
            break;
        case 28:
        case 29:
        case 30:
        case 31:
        case 32:
        case 33: {
            yyjson_mut_val *files = yyjson_mut_obj_get(result, "files");
            const char *names[] = {".", "..", "bad/name", "bad\\name", "bad\001name"};
            if (scenario == 33)
                yyjson_mut_arr_add_strncpy(doc, files, "bad\0name", 8);
            else
                yyjson_mut_arr_add_str(doc, files, names[scenario - 28]);
            break;
        }
        case 34: yyjson_mut_obj_add_bool(doc, result, "extra", false); break;
        case 35:
            cf_set_str(doc, probe, "method", "realpath");
            yyjson_mut_obj_remove_key(probe, "result");
            yyjson_mut_obj_add_null(doc, probe, "result");
            break;
        case 36:
            yyjson_mut_obj_add_str(doc, probe, "method", "exists");
            break;
        case 37:
            cf_set_str(doc, probe, "method", "getEnvironmentVariable");
            yyjson_mut_arr_clear(args);
            yyjson_mut_arr_add_strncpy(doc, args, "BAD\0NAME", 8);
            cf_set_str(doc, probe, "result", "");
            break;
        }
        ASSERT_TRUE(cf_reject_mutation(&fixture, false, doc));
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_resolution_observation_counts_are_bounded) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    for (int scenario = 0; scenario < 2; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *context = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "context");
        yyjson_mut_val *project = yyjson_mut_arr_get(yyjson_mut_obj_get(context, "projects"), 0);
        yyjson_mut_val *probes = yyjson_mut_obj_get(project, "probes");
        if (!scenario) {
            yyjson_mut_val *probe =
                cf_resolution_probe(doc, "exists", fixture.root, yyjson_mut_true(doc));
            for (size_t i = 1; i <= 200000; i++)
                yyjson_mut_arr_add_val(probes, yyjson_mut_val_mut_copy(doc, probe));
        } else {
            yyjson_mut_val *result = yyjson_mut_obj(doc);
            yyjson_mut_val *files = yyjson_mut_obj_add_arr(doc, result, "files");
            yyjson_mut_obj_add_arr(doc, result, "directories");
            for (size_t i = 0; i <= 200000; i++) {
                char name[32];
                snprintf(name, sizeof(name), "member-%zu", i);
                yyjson_mut_arr_add_strcpy(doc, files, name);
            }
            cf_resolution_probe(doc, "entries", fixture.root, result);
        }
        char *json = yyjson_mut_write(doc, 0, NULL), error[128];
        ASSERT_NOT_NULL(json);
        ASSERT_NULL(cf_parse_fixture(&fixture, false, json, error));
        ASSERT_TRUE(strstr(error, "budget") != NULL);
        free(json);
        yyjson_mut_doc_free(doc);
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_readable_observations_share_source_budget) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    char path[4096], sha256[65], error[128];
    snprintf(path, sizeof(path), "%s/external.d.ts", fixture.root);
    ASSERT_EQ(th_write_file(path, "data"), 0);
    cbm_sha256_hex("data", 4, sha256);
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    ASSERT_NOT_NULL(doc);
    cf_resolution_probe(doc, "readable", path, yyjson_mut_strcpy(doc, sha256));
    char *json = yyjson_mut_write(doc, 0, NULL);
    ASSERT_NOT_NULL(json);
    uint64_t length = fixture.input.byte_length;
    fixture.input.byte_length = 256U * 1024U * 1024U;
    ASSERT_NULL(cf_parse_fixture(&fixture, false, json, error));
    ASSERT_TRUE(strstr(error, "byte budget exceeded") != NULL);
    fixture.input.byte_length = length;
    FILE *file = cbm_fopen(path, "wb");
    ASSERT_NOT_NULL(file);
    ASSERT_EQ(fseek(file, 256L * 1024L * 1024L, SEEK_SET), 0);
    ASSERT_EQ(fputc(0, file), 0);
    ASSERT_EQ(fclose(file), 0);
    ASSERT_NULL(cf_parse_fixture(&fixture, false, json, error));
    ASSERT_TRUE(strstr(error, "byte budget exceeded") != NULL);
    free(json);
    yyjson_mut_doc_free(doc);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_dependencies_reject_invalid_evidence) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    for (int scenario = 0; scenario < 11; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *context = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "context");
        yyjson_mut_val *projects = yyjson_mut_obj_get(context, "projects");
        yyjson_mut_val *project = yyjson_mut_arr_get(projects, 0);
        yyjson_mut_val *dependencies = yyjson_mut_obj_get(project, "dependencies");
        yyjson_mut_val *dependency = yyjson_mut_arr_add_obj(doc, dependencies);
        yyjson_mut_obj_add_strcpy(doc, dependency, "path", TH_PATH(fixture.root, fixture.path));
        yyjson_mut_obj_add_strcpy(doc, dependency, "sha256", fixture.sha256);
        switch (scenario) {
        case 0: yyjson_mut_obj_remove_key(context, "projects"); break;
        case 1: yyjson_mut_arr_clear(projects); break;
        case 2: yyjson_mut_obj_remove_key(project, "dependencies"); break;
        case 3: cf_set_str(doc, project, "dependencies", "invalid"); break;
        case 4: cf_set_str(doc, dependency, "path", fixture.path); break;
        case 5:
            cf_set_str(doc, dependency, "path", TH_PATH(fixture.root, "./fixture.ts"));
            break;
        case 6:
            yyjson_mut_obj_remove_key(dependency, "path");
            yyjson_mut_obj_add_strncpy(doc, dependency, "path", "/bad\0/file", 10);
            break;
        case 7: cf_set_str(doc, dependency, "sha256", "invalid"); break;
        case 8: yyjson_mut_obj_add_bool(doc, dependency, "extra", true); break;
        case 9: {
            yyjson_mut_val *other = yyjson_mut_val_mut_copy(doc, dependency);
            cf_set_str(doc, other, "sha256", cf_zero_hash);
            yyjson_mut_arr_add_val(dependencies, other);
            break;
        }
        case 10:
            for (size_t i = 1; i <= 200000; i++)
                yyjson_mut_arr_add_val(dependencies, yyjson_mut_val_mut_copy(doc, dependency));
            break;
        }
        ASSERT_TRUE(cf_reject_mutation(&fixture, false, doc));
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_dependency_bytes_share_source_budget) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    char path[4096], sha256[65], error[128];
    snprintf(path, sizeof(path), "%s/external.d.ts", fixture.root);
    ASSERT_EQ(th_write_file(path, "data"), 0);
    cbm_sha256_hex("data", 4, sha256);
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *context = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "context");
    yyjson_mut_val *project = yyjson_mut_arr_get(yyjson_mut_obj_get(context, "projects"), 0);
    yyjson_mut_val *dependency = yyjson_mut_arr_add_obj(
        doc, yyjson_mut_obj_get(project, "dependencies"));
    yyjson_mut_obj_add_strcpy(doc, dependency, "path", path);
    yyjson_mut_obj_add_strcpy(doc, dependency, "sha256", sha256);
    char *json = yyjson_mut_write(doc, 0, NULL);
    ASSERT_NOT_NULL(json);
    uint64_t length = fixture.input.byte_length;
    fixture.input.byte_length = 256U * 1024U * 1024U;
    ASSERT_NULL(cf_parse_fixture(&fixture, false, json, error));
    ASSERT_TRUE(strstr(error, "byte budget exceeded") != NULL);
    fixture.input.byte_length = length;
    FILE *file = cbm_fopen(path, "wb");
    ASSERT_NOT_NULL(file);
    ASSERT_EQ(fseek(file, 256L * 1024L * 1024L, SEEK_SET), 0);
    ASSERT_EQ(fputc(0, file), 0);
    ASSERT_EQ(fclose(file), 0);
    ASSERT_NULL(cf_parse_fixture(&fixture, false, json, error));
    ASSERT_TRUE(strstr(error, "byte budget exceeded") != NULL);
    free(json);
    yyjson_mut_doc_free(doc);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_discovery_rejects_malformed_observations) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    for (int scenario = 0; scenario < 13; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *context =
            yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "context");
        yyjson_mut_val *discovery = yyjson_mut_obj_get(context, "discovery");
        yyjson_mut_val *probes = yyjson_mut_obj_get(discovery, "probes");
        yyjson_mut_val *probe = yyjson_mut_arr_get(probes, 0);
        switch (scenario) {
        case 0:
            yyjson_mut_obj_remove_key(context, "discovery");
            break;
        case 1:
            cf_set_str(doc, context, "discovery", "default");
            break;
        case 2:
            cf_set_str(doc, discovery, "mode", "future");
            break;
        case 3:
            yyjson_mut_obj_remove_key(discovery, "probes");
            break;
        case 4:
            cf_set_str(doc, discovery, "probes", "not an array");
            break;
        case 5:
            yyjson_mut_arr_clear(probes);
            break;
        case 6:
            cf_set_str(doc, probe, "path", "tsconfig.json");
            break;
        case 7:
            cf_set_str(doc, probe, "path", "C:\\config\\tsconfig.json");
            break;
        case 8:
            yyjson_mut_obj_remove_key(probe, "path");
            yyjson_mut_obj_add_strncpy(doc, probe, "path", "/cfg\0/tsconfig.json", 19);
            break;
        case 9:
            cf_set_uint(doc, probe, "exists", 0);
            break;
        case 10:
            yyjson_mut_obj_add_bool(doc, probe, "extra", false);
            break;
        case 11:
            yyjson_mut_obj_add_bool(doc, discovery, "extra", false);
            break;
        case 12:
            for (size_t i = 1; i <= 200000; i++)
                yyjson_mut_arr_add_val(probes, yyjson_mut_val_mut_copy(doc, probe));
            break;
        }
        ASSERT_TRUE(cf_reject_mutation(&fixture, false, doc));
    }
    yyjson_mut_doc *explicit_doc = cf_mutable(fixture.json);
    ASSERT_NOT_NULL(explicit_doc);
    yyjson_mut_val *context =
        yyjson_mut_obj_get(yyjson_mut_doc_get_root(explicit_doc), "context");
    yyjson_mut_val *discovery = yyjson_mut_obj_get(context, "discovery");
    cf_set_str(explicit_doc, discovery, "mode", "explicit");
    yyjson_mut_arr_clear(yyjson_mut_obj_get(discovery, "probes"));
    char *json = yyjson_mut_write(explicit_doc, 0, NULL), error[128];
    ASSERT_NOT_NULL(json);
    CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, json, error);
    ASSERT_NOT_NULL(facts);
    cbm_compiler_facts_free(facts);
    free(json);
    yyjson_mut_doc_free(explicit_doc);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_reject_invalid_snapshot_and_paths) {
    for (int go = 0; go <= 1; go++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, go != 0));
        for (int scenario = 0; scenario < 16; scenario++) {
            yyjson_mut_doc *doc = cf_mutable(fixture.json);
            ASSERT_NOT_NULL(doc);
            yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
            yyjson_mut_val *files = yyjson_mut_obj_get(root, "files");
            yyjson_mut_val *file = yyjson_mut_arr_get(files, 0);
            yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
            yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
            yyjson_mut_val *decl = yyjson_mut_obj_get(symbol, "declaration");
            switch (scenario) {
            case 0:
                cf_set_uint(doc, root, "schema", 2);
                break;
            case 1:
                cf_set_str(doc, root, "helper_version", "future");
                break;
            case 2:
                yyjson_mut_obj_remove_key(root, "complete");
                yyjson_mut_obj_add_bool(doc, root, "complete", false);
                break;
            case 3:
                cf_set_str(doc, file, "path", "../fixture.go");
                break;
            case 4:
                cf_set_str(doc, file, "path", ".TMP-REBASE-OLD/fixture.go");
                break;
            case 5:
                cf_set_str(doc, file, "sha256", cf_zero_hash);
                break;
            case 6:
                cf_set_uint(doc, site, "end", fixture.input.byte_length + 1);
                break;
            case 7:
                cf_set_str(doc, decl, "sha256", cf_zero_hash);
                break;
            case 8:
                cf_set_uint(doc, decl, "name_end", fixture.input.byte_length + 1);
                break;
            case 9:
                yyjson_mut_obj_remove_key(
                    yyjson_mut_arr_get(yyjson_mut_obj_get(root, "packages"), 0), "ill_typed");
                yyjson_mut_obj_add_bool(doc,
                                        yyjson_mut_arr_get(yyjson_mut_obj_get(root, "packages"), 0),
                                        "ill_typed", true);
                break;
            case 10:
                yyjson_mut_arr_add_val(files, yyjson_mut_val_mut_copy(doc, file));
                break;
            case 11:
                cf_set_uint(doc, site, "target_symbol", 2);
                break;
            case 12:
                cf_set_str(doc, yyjson_mut_obj_get(root, "cache"), "key", "stale");
                break;
            case 13:
                yyjson_mut_obj_remove_key(yyjson_mut_obj_get(root, "context"), "source_sha256");
                break;
            case 14:
                cf_set_str(doc, decl, "path", ".tmp-rebase-old/fixture.go");
                break;
            case 15:
                cf_set_str(doc, root, "root", "/.TMP-REBASE-ROOT");
                break;
            }
            ASSERT_TRUE(cf_reject_mutation(&fixture, go != 0, doc));
        }
        yyjson_mut_doc *oversized = cf_mutable(fixture.json);
        yyjson_mut_val *signature =
            yyjson_mut_arr_get(yyjson_mut_obj_get(yyjson_mut_doc_get_root(oversized), "types"), 0);
        yyjson_mut_val *parameters = yyjson_mut_obj_get(signature, "params");
        for (size_t i = 0; i <= 131072; i++)
            yyjson_mut_arr_add_uint(oversized, parameters, 0);
        char *large_json = yyjson_mut_write(oversized, 0, NULL), budget_error[128];
        ASSERT_NOT_NULL(large_json);
        ASSERT_NULL(cf_parse_fixture(&fixture, go != 0, large_json, budget_error));
        ASSERT_TRUE(strstr(budget_error, "type projection budget") != NULL);
        free(large_json);
        yyjson_mut_doc_free(oversized);
        ASSERT_EQ(th_append_file(TH_PATH(fixture.root, fixture.path), "// edit"), 0);
        char error[128];
        ASSERT_NULL(cf_parse_fixture(&fixture, go != 0, fixture.json, error));
        ASSERT_TRUE(strstr(error, "changed") != NULL);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_retains_bounded_degradation_reason) {
    const char *prefix = "unsupported or incomplete compiler snapshot";
    for (int go = 0; go <= 1; go++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, go != 0));
        for (int scenario = 0; scenario < 5; scenario++) {
            yyjson_mut_doc *doc = cf_mutable(fixture.json);
            ASSERT_NOT_NULL(doc);
            yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
            cf_set_str(doc, root, "status", go ? "degraded" : "resource_limit");
            yyjson_mut_obj_remove_key(root, "complete");
            yyjson_mut_obj_add_bool(doc, root, "complete", false);
            const char *detail =
                go ? "combined package facts budget exceeded"
                   : "Worker terminated due to reaching memory limit: JS heap out of memory";
            if (go) {
                yyjson_mut_val *errors = yyjson_mut_obj_add_arr(doc, root, "errors");
                yyjson_mut_arr_add_str(doc, errors, detail);
                yyjson_mut_arr_add_str(doc, errors, "second detail must not be retained");
                cf_set_str(doc, root, "message", "less specific Go fallback");
            } else
                cf_set_str(doc, root, "message", detail);
            if (scenario == 1) {
                char long_detail[1024];
                memset(long_detail, 'x', sizeof(long_detail) - 1);
                memcpy(long_detail, "\tfailed\r\n\x1b!", 11);
                for (size_t i = 11; i + 3 < sizeof(long_detail); i += 3)
                    memcpy(long_detail + i, "\xe4\xb8\xad", 3);
                long_detail[sizeof(long_detail) - 1] = '\0';
                cf_set_str(doc, root, "status", "degraded\n\t");
                if (go) {
                    yyjson_mut_obj_remove_key(root, "errors");
                    yyjson_mut_val *errors = yyjson_mut_obj_add_arr(doc, root, "errors");
                    yyjson_mut_arr_add_strcpy(doc, errors, long_detail);
                } else
                    cf_set_str(doc, root, "message", long_detail);
            } else if (scenario == 2)
                cf_set_uint(doc, root, "schema", 2);
            else if (scenario == 3)
                cf_set_str(doc, root, "helper_version", "future");
            else if (scenario == 4)
                cf_set_str(doc, root, "language", go ? "typescript" : "go");
            char *json = yyjson_mut_write(doc, 0, NULL), error[256];
            ASSERT_NOT_NULL(json);
            ASSERT_NULL(cbm_compiler_facts_parse(
                json, strlen(json), fixture.root, go ? "go" : "typescript", &fixture.input, 1,
                fixture.graph, error, sizeof(error)));
            char short_error[128];
            size_t short_limit = strlen(prefix) + 4 + strlen("degraded\n\t") + 11 + 3;
            if (scenario == 1) {
                short_error[short_limit] = '!';
                ASSERT_NULL(cbm_compiler_facts_parse(
                    json, strlen(json), fixture.root, go ? "go" : "typescript", &fixture.input, 1,
                    fixture.graph, short_error, short_limit));
            }
            free(json);
            yyjson_mut_doc_free(doc);
            ASSERT_TRUE(strlen(error) < sizeof(error));
            ASSERT_TRUE(strstr(error, prefix) == error);
            if (scenario == 0) {
                ASSERT_TRUE(strstr(error, go ? "degraded" : "resource_limit") != NULL);
                ASSERT_TRUE(strstr(error, detail) != NULL);
                ASSERT_NULL(strstr(error, "second detail"));
                ASSERT_NULL(strstr(error, "less specific"));
            } else if (scenario == 1) {
                ASSERT_TRUE(strstr(error, "degraded  :  failed   ") != NULL);
                ASSERT_EQ(strlen(short_error), short_limit - 3);
                ASSERT_EQ(short_error[short_limit], '!');
                for (const unsigned char *p = (const unsigned char *)error; *p; p++)
                    ASSERT_TRUE(*p >= 0x20 && *p != 0x7f);
            } else
                ASSERT_STR_EQ(error, prefix);
        }
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_dynamic_and_external_never_join) {
    for (int go = 0; go <= 1; go++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, go != 0));
        ASSERT_TRUE(
            cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
        const char *dispatches[] = {"interface", "function_value", "dynamic", "unknown"};
        for (size_t i = 0; i < sizeof(dispatches) / sizeof(dispatches[0]); i++) {
            yyjson_mut_doc *doc = cf_mutable(fixture.json);
            yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
            cf_set_str(doc, yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0), "dispatch",
                       dispatches[i]);
            char *json = yyjson_mut_write(doc, 0, NULL), error[128];
            CBMCompilerFacts *facts = cf_parse_fixture(&fixture, go != 0, json, error);
            ASSERT_NOT_NULL(facts);
            ASSERT_NULL(cbm_compiler_facts_site(facts, 0)->target_qn);
            cbm_compiler_facts_free(facts);
            free(json);
            yyjson_mut_doc_free(doc);
        }
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
        yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
        if (go) {
            yyjson_mut_obj_remove_key(symbol, "internal");
            yyjson_mut_obj_add_bool(doc, symbol, "internal", false);
            yyjson_mut_obj_remove_key(symbol, "declaration");
            yyjson_mut_obj_remove_key(symbol, "package_id");
            cf_set_str(doc, symbol, "location_status", "export_only");
            cf_set_str(doc, symbol, "package", "example.org/external");
            cf_set_str(doc, site, "target_package", "example.org/external");
        } else {
            yyjson_mut_val *package =
                yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "packages"));
            yyjson_mut_obj_add_str(doc, package, "id", "external:library");
            yyjson_mut_obj_add_str(doc, package, "path", "/external/library");
            yyjson_mut_obj_add_bool(doc, package, "external", true);
            cf_set_str(doc, symbol, "package_id", "external:library");
            cf_set_str(doc, site, "target_package", "external:library");
            cf_set_str(doc, site, "dispatch", "external");
            yyjson_mut_val *decl = yyjson_mut_obj_get(symbol, "declaration");
            cf_set_str(doc, decl, "path", "/external/fixture.ts");
            yyjson_mut_obj_remove_key(decl, "external");
            yyjson_mut_obj_add_bool(doc, decl, "external", true);
        }
        char *json = yyjson_mut_write(doc, 0, NULL), error[128];
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, go != 0, json, error);
        ASSERT_NOT_NULL(facts);
        ASSERT_TRUE(cbm_compiler_facts_site(facts, 0)->external_symbol);
        ASSERT_NULL(cbm_compiler_facts_site(facts, 0)->target_qn);
        ASSERT_STR_EQ(cbm_compiler_facts_site(facts, 0)->symbol_name, "Target");
        ASSERT_STR_EQ(cbm_compiler_facts_site(facts, 0)->target_package,
                      go ? "example.org/external" : "external:library");
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_go_package_membership_is_manifest_bound) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    for (int scenario = 0; scenario < 8; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *cache = yyjson_mut_obj_get(root, "cache");
        yyjson_mut_val *keys = yyjson_mut_obj_get(cache, "package_keys");
        yyjson_mut_val *members = yyjson_mut_obj_get(cache, "package_files");
        yyjson_mut_val *paths = yyjson_mut_obj_get(members, "example.org/fixture");
        if (scenario == 0)
            yyjson_mut_obj_remove_key(cache, "package_files");
        else if (scenario == 1)
            cf_set_str(doc, keys, "example.org/fixture", "invalid");
        else if (scenario == 2)
            yyjson_mut_arr_add_strcpy(doc, paths, fixture.path);
        else if (scenario == 3 || scenario == 4) {
            yyjson_mut_arr_clear(paths);
            yyjson_mut_arr_add_str(doc, paths, scenario == 3 ? "../fixture.go" : "hidden.go");
        } else if (scenario == 5)
            yyjson_mut_obj_remove_key(keys, "example.org/fixture");
        else if (scenario == 6) {
            yyjson_mut_obj_add_str(doc, keys, "missing-package", cf_zero_hash);
            yyjson_mut_val *other = yyjson_mut_obj_add_arr(doc, members, "missing-package");
            yyjson_mut_arr_add_strcpy(doc, other, fixture.path);
        } else {
            for (int i = 0; i < 200000; i++)
                yyjson_mut_arr_add_strcpy(doc, paths, fixture.path);
        }
        ASSERT_TRUE(cf_reject_mutation(&fixture, true, doc));
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_contextual_type_references) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    for (int scenario = 0; scenario < 5; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
        yyjson_mut_val *arguments = yyjson_mut_obj_add_arr(doc, site, "arguments");
        yyjson_mut_arr_add_uint(doc, arguments, 1);
        yyjson_mut_val *contexts = yyjson_mut_obj_add_arr(doc, site, "contextual_params");
        yyjson_mut_val *context = yyjson_mut_arr_add_obj(doc, contexts);
        yyjson_mut_obj_add_uint(doc, context, "argument", scenario == 3 ? 1 : 0);
        yyjson_mut_obj_add_uint(doc, context, "type", scenario == 1 ? 2 : 1);
        yyjson_mut_val *params = yyjson_mut_obj_add_arr(doc, context, "parameters");
        yyjson_mut_val *param = yyjson_mut_arr_add_obj(doc, params);
        yyjson_mut_obj_add_str(doc, param, "name", "value");
        yyjson_mut_obj_add_uint(doc, param, "type", scenario == 2 ? 2 : 1);
        if (scenario == 4)
            yyjson_mut_arr_add_val(contexts, yyjson_mut_val_mut_copy(doc, context));
        if (scenario) {
            ASSERT_TRUE(cf_reject_mutation(&fixture, false, doc));
        } else {
            char *json = yyjson_mut_write(doc, 0, NULL), error[128];
            CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, json, error);
            ASSERT_NOT_NULL(facts);
            cbm_compiler_facts_free(facts);
            free(json);
            yyjson_mut_doc_free(doc);
        }
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_external_method_receiver_identity) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    for (int scenario = 0; scenario < 3; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *symbols = yyjson_mut_obj_get(root, "symbols");
        yyjson_mut_val *symbol = yyjson_mut_arr_get(symbols, 0);
        yyjson_mut_obj_remove_key(symbol, "internal");
        yyjson_mut_obj_add_bool(doc, symbol, "internal", false);
        yyjson_mut_obj_remove_key(symbol, "declaration");
        yyjson_mut_obj_remove_key(symbol, "package_id");
        cf_set_str(doc, symbol, "location_status", "export_only");
        cf_set_str(doc, symbol, "package", "example.org/external");
        cf_set_str(doc, symbol, "kind", "method");
        cf_set_str(doc, symbol, "name", "Close");
        yyjson_mut_val *types = yyjson_mut_obj_get(root, "types");
        for (int receiver = 2; receiver <= 3; receiver++) {
            yyjson_mut_val *type = yyjson_mut_arr_add_obj(doc, types);
            yyjson_mut_obj_add_uint(doc, type, "id", (uint64_t)receiver);
            if (!scenario && receiver == 2) {
                yyjson_mut_obj_add_str(doc, type, "kind", "pointer");
                yyjson_mut_obj_add_uint(doc, type, "elem", 3);
                continue;
            }
            yyjson_mut_obj_add_str(doc, type, "kind", "named");
            yyjson_mut_obj_add_str(doc, type, "package", "example.org/external");
            yyjson_mut_obj_add_str(doc, type, "name",
                                   scenario == 1 && receiver == 3 ? "File" : "Stream");
        }
        if (scenario != 2)
            cf_set_uint(doc, symbol, "receiver", 2);
        yyjson_mut_val *other = yyjson_mut_val_mut_copy(doc, symbol);
        cf_set_uint(doc, other, "id", 2);
        if (scenario != 2)
            cf_set_uint(doc, other, "receiver", 3);
        yyjson_mut_arr_add_val(symbols, other);
        yyjson_mut_val *sites = yyjson_mut_obj_get(root, "sites");
        yyjson_mut_val *site = yyjson_mut_arr_get(sites, 0);
        cf_set_str(doc, site, "target_package", "example.org/external");
        other = yyjson_mut_val_mut_copy(doc, site);
        cf_set_uint(doc, other, "target_symbol", 2);
        yyjson_mut_arr_add_val(sites, other);
        char *json = yyjson_mut_write(doc, 0, NULL), error[128];
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, true, json, error);
        ASSERT_NOT_NULL(facts);
        ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
        const CBMCompilerSite *result = cbm_compiler_facts_site(facts, 0);
        ASSERT_NULL(result->target_qn);
        if (!scenario) {
            ASSERT_TRUE(result->external_symbol);
            ASSERT_STR_EQ(result->symbol_name, "Stream.Close");
        } else {
            ASSERT_FALSE(result->external_symbol);
            ASSERT_STR_EQ(result->dispatch, "unknown");
            ASSERT_STR_EQ(result->reason,
                          scenario == 1 ? "variant_conflict" : "external_receiver_not_admitted");
        }
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_variant_conflicts_and_strict_find) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    ASSERT_TRUE(
        cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
    for (int conflict = 0; conflict < 3; conflict++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *packages = yyjson_mut_obj_get(root, "packages");
        yyjson_mut_val *variant = yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(packages, 0));
        cf_set_str(doc, variant, "id", "example.org/fixture [example.org/fixture.test]");
        yyjson_mut_arr_add_val(packages, variant);
        yyjson_mut_val *cache = yyjson_mut_obj_get(root, "cache");
        yyjson_mut_obj_add_str(doc, yyjson_mut_obj_get(cache, "package_keys"),
                               "example.org/fixture [example.org/fixture.test]", cf_zero_hash);
        yyjson_mut_val *members = yyjson_mut_obj_get(cache, "package_files");
        yyjson_mut_obj_add_val(
            doc, members, "example.org/fixture [example.org/fixture.test]",
            yyjson_mut_val_mut_copy(doc, yyjson_mut_obj_get(members, "example.org/fixture")));
        yyjson_mut_val *sites = yyjson_mut_obj_get(root, "sites");
        variant = yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(sites, 0));
        cf_set_str(doc, variant, "package_id", "example.org/fixture [example.org/fixture.test]");
        if (conflict == 1)
            cf_set_str(doc, variant, "dispatch", "function_value");
        if (conflict == 2)
            cf_set_uint(doc, variant, "callee_end", fixture.call_start + 5);
        yyjson_mut_arr_add_val(sites, variant);
        char *json = yyjson_mut_write(doc, 0, NULL), error[128];
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, true, json, error);
        ASSERT_NOT_NULL(facts);
        ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
        const CBMCompilerSite *site = cbm_compiler_facts_find(facts, fixture.path, fixture.sha256,
                                                              fixture.call_start, fixture.call_end);
        ASSERT_NOT_NULL(site);
        ASSERT_TRUE(cbm_compiler_facts_find_occurrence(
                        facts, fixture.path, fixture.sha256, fixture.call_start,
                        fixture.call_end) == site);
        if (conflict) {
            ASSERT_NULL(site->target_qn);
            ASSERT_STR_EQ(site->reason, "variant_conflict");
            if (conflict == 2) {
                const CBMCompilerSite *alias =
                    cbm_compiler_facts_find(facts, fixture.path, fixture.sha256, fixture.call_start,
                                            fixture.call_start + 5);
                ASSERT_TRUE(alias == site);
            }
        } else {
            ASSERT_STR_EQ(site->target_qn, "fixture.Target");
        }
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_whole_and_callee_collision_is_not_unique) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    ASSERT_TRUE(
        cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *sites = yyjson_mut_obj_get(root, "sites");
    yyjson_mut_val *outer = yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(sites, 0));
    cf_set_uint(doc, outer, "start", fixture.call_start - 1);
    cf_set_uint(doc, outer, "end", fixture.call_end + 1);
    cf_set_uint(doc, outer, "callee_end", fixture.call_end);
    cf_set_uint(doc, outer, "target_symbol", 0);
    cf_set_str(doc, outer, "target_package", "");
    cf_set_str(doc, outer, "dispatch", "function_value");
    yyjson_mut_arr_add_val(sites, outer);
    char *json = yyjson_mut_write(doc, 0, NULL), error[256];
    for (int schema = 1; schema <= 2; schema++) {
        char *index =
            schema == 2 ? test_compiler_facts_package_index(json, fixture.root) : NULL;
        ASSERT_TRUE(schema == 1 || index != NULL);
        CBMCompilerFacts *facts =
            schema == 1 ? cf_parse_fixture(&fixture, true, json, error)
                        : cf_parse_index_fixture(&fixture, index, &fixture.input, 1, error);
        ASSERT_NOT_NULL(facts);
        ASSERT_EQ(cbm_compiler_facts_count(facts), 2);
        const CBMCompilerSite *conflict = cbm_compiler_facts_find(
            facts, fixture.path, fixture.sha256, fixture.call_start, fixture.call_end);
        ASSERT_NOT_NULL(conflict);
        ASSERT_STR_EQ(conflict->dispatch, "unknown");
        ASSERT_STR_EQ(conflict->reason, "site_span_conflict");
        ASSERT_NULL(conflict->target_qn);
        ASSERT_FALSE(conflict->external_symbol);
        ASSERT_EQ(conflict->start_byte, fixture.call_start);
        ASSERT_EQ(conflict->end_byte, fixture.call_end);
        const CBMCompilerSite *inner = cbm_compiler_facts_find(
            facts, fixture.path, fixture.sha256, fixture.call_start, fixture.call_start + 6);
        ASSERT_NOT_NULL(inner);
        ASSERT_STR_EQ(inner->target_qn, "fixture.Target");
        inner = cbm_compiler_facts_find_occurrence(
            facts, fixture.path, fixture.sha256, fixture.call_start, fixture.call_end);
        ASSERT_NOT_NULL(inner);
        ASSERT_STR_EQ(inner->dispatch, "static");
        ASSERT_STR_EQ(inner->target_qn, "fixture.Target");
        const CBMCompilerSite *outer_site = cbm_compiler_facts_find_occurrence(
            facts, fixture.path, fixture.sha256, fixture.call_start - 1, fixture.call_end + 1);
        ASSERT_NOT_NULL(outer_site);
        ASSERT_STR_EQ(outer_site->dispatch, "function_value");
        ASSERT_NULL(outer_site->target_qn);
        ASSERT_NULL(cbm_compiler_facts_find_occurrence(
            facts, fixture.path, fixture.sha256, fixture.call_start, fixture.call_start + 6));
        ASSERT_NULL(cbm_compiler_facts_find_occurrence(
            facts, fixture.path, cf_zero_hash, fixture.call_start, fixture.call_end));
        ASSERT_NULL(cbm_compiler_facts_find_occurrence(
            facts, "missing.go", fixture.sha256, fixture.call_start, fixture.call_end));
        ASSERT_NULL(cbm_compiler_facts_find_occurrence(
            facts, fixture.path, fixture.sha256, fixture.call_end, fixture.call_end));
        cbm_compiler_facts_free(facts);
        free(index);
    }
    free(json);
    yyjson_mut_doc_free(doc);
    cf_fixture_free(&fixture);
    PASS();
}

static yyjson_mut_val *cf_add_type(yyjson_mut_doc *doc, yyjson_mut_val *root, const char *kind) {
    yyjson_mut_val *types = yyjson_mut_obj_get(root, "types");
    uint64_t id = yyjson_mut_arr_size(types) + 1;
    yyjson_mut_val *type = yyjson_mut_arr_add_obj(doc, types);
    yyjson_mut_obj_add_uint(doc, type, "id", id);
    yyjson_mut_obj_add_str(doc, type, "kind", kind);
    return type;
}

static void cf_type_member(yyjson_mut_doc *doc, yyjson_mut_val *fields, const char *name,
                           uint64_t type) {
    yyjson_mut_val *field = yyjson_mut_arr_add_obj(doc, fields);
    yyjson_mut_obj_add_str(doc, field, "name", name);
    yyjson_mut_obj_add_uint(doc, field, "type", type);
}

static CBMCompilerFacts *cf_parse_doc(CFFixture *fixture, bool go, yyjson_mut_doc *doc) {
    char *json = yyjson_mut_write(doc, 0, NULL), error[128];
    CBMCompilerFacts *facts = json ? cf_parse_fixture(fixture, go, json, error) : NULL;
    free(json);
    yyjson_mut_doc_free(doc);
    return facts;
}

TEST(compiler_facts_cycle_views_ignore_type_and_query_order) {
    const unsigned orders[][4] = {{0, 1, 2, 3}, {3, 2, 1, 0}, {2, 0, 3, 1}};
    for (size_t order = 0; order < sizeof(orders) / sizeof(orders[0]); order++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc), *types[4];
        uint64_t ids[4];
        for (size_t slot = 0; slot < 4; slot++) {
            unsigned role = orders[order][slot];
            types[role] = cf_add_type(doc, root, role == 3 ? "tuple" : "object");
            ids[role] = slot + 2;
        }
        const char *names[] = {"a", "b", "back"};
        const unsigned targets[] = {2, 2, 0};
        for (size_t role = 0; role < 3; role++)
            cf_type_member(doc, yyjson_mut_obj_add_arr(doc, types[role], "fields"),
                           names[role], ids[targets[role]]);
        yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, types[3], "args");
        yyjson_mut_arr_add_uint(doc, args, ids[2]);
        yyjson_mut_arr_add_uint(doc, args, ids[2]);
        CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, doc);
        ASSERT_NOT_NULL(facts);
        const CBMType *saved[4] = {0};
        for (unsigned reverse = 0; reverse < 2; reverse++) {
            for (unsigned slot = 0; slot < 4; slot++) {
                unsigned role = reverse ? 3 - slot : slot;
                const CBMType *view = cbm_compiler_facts_type(facts, ids[role]);
                if (reverse)
                    ASSERT_TRUE(view == saved[role]);
                saved[role] = view;
            }
            /* A -> C -> A cuts at A; B -> C -> A cuts one edge later.
             * Building B and replacing C's context must leave A's tree intact. */
            const CBMType *a = saved[0], *b = saved[1], *c = saved[2], *pair = saved[3];
            ASSERT_EQ(a->kind, CBM_TYPE_OBJECT_LIT);
            ASSERT_EQ(b->kind, CBM_TYPE_OBJECT_LIT);
            ASSERT_EQ(c->kind, CBM_TYPE_OBJECT_LIT);
            ASSERT_STR_EQ(a->data.object_lit.prop_names[0], "a");
            const CBMType *a_child = a->data.object_lit.prop_types[0];
            ASSERT_EQ(a_child->kind, CBM_TYPE_OBJECT_LIT);
            ASSERT_TRUE(cbm_type_is_unknown(a_child->data.object_lit.prop_types[0]));
            const CBMType *b_child = b->data.object_lit.prop_types[0];
            ASSERT_EQ(b_child->kind, CBM_TYPE_OBJECT_LIT);
            const CBMType *back = b_child->data.object_lit.prop_types[0];
            ASSERT_EQ(back->kind, CBM_TYPE_OBJECT_LIT);
            ASSERT_STR_EQ(back->data.object_lit.prop_names[0], "a");
            ASSERT_TRUE(cbm_type_is_unknown(back->data.object_lit.prop_types[0]));
            ASSERT_NULL(back->data.object_lit.prop_names[1]);
            ASSERT_NULL(back->data.object_lit.prop_types[1]);
            back = c->data.object_lit.prop_types[0];
            ASSERT_EQ(back->kind, CBM_TYPE_OBJECT_LIT);
            ASSERT_TRUE(cbm_type_is_unknown(back->data.object_lit.prop_types[0]));
            ASSERT_EQ(pair->kind, CBM_TYPE_TUPLE);
            ASSERT_EQ(pair->data.tuple.count, 2);
            ASSERT_TRUE(pair->data.tuple.elems[0] == pair->data.tuple.elems[1]);
            ASSERT_TRUE(cbm_type_is_unknown(a_child->data.object_lit.prop_types[0]));
        }
        cbm_compiler_facts_free(facts);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_depth_views_ignore_type_and_query_order) {
    const unsigned roots[] = {0, 1, 2, 63, 64, 65};
    for (unsigned reverse_ids = 0; reverse_ids < 2; reverse_ids++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc), *types[66];
        uint64_t ids[66];
        for (unsigned slot = 0; slot < 66; slot++) {
            unsigned role = reverse_ids ? 65 - slot : slot;
            types[role] = cf_add_type(doc, root, role == 65 ? "primitive" : "pointer");
            ids[role] = slot + 2;
        }
        for (unsigned role = 0; role < 65; role++)
            yyjson_mut_obj_add_uint(doc, types[role], "elem", ids[role + 1]);
        yyjson_mut_obj_add_str(doc, types[65], "name", "string");
        CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, doc);
        ASSERT_NOT_NULL(facts);
        const CBMType *saved[6] = {0};
        for (unsigned reverse_query = 0; reverse_query < 2; reverse_query++) {
            for (unsigned slot = 0; slot < 6; slot++) {
                unsigned query = reverse_query ? 5 - slot : slot, role = roots[query];
                const CBMType *view = cbm_compiler_facts_type(facts, ids[role]);
                if (reverse_query)
                    ASSERT_TRUE(view == saved[query]);
                saved[query] = view;
                unsigned pointers = 65 - role;
                for (unsigned depth = 0; depth < pointers && depth < 64; depth++) {
                    ASSERT_EQ(view->kind, CBM_TYPE_POINTER);
                    view = view->data.pointer.elem;
                }
                if (pointers >= 64) {
                    ASSERT_TRUE(cbm_type_is_unknown(view));
                } else {
                    ASSERT_EQ(view->kind, CBM_TYPE_BUILTIN);
                    ASSERT_STR_EQ(view->data.builtin.name, "string");
                }
            }
        }
        cbm_compiler_facts_free(facts);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_shared_dag_views_stay_within_projection_budget) {
    for (unsigned deep = 0; deep < 2; deep++) {
        for (unsigned reverse_ids = 0; reverse_ids < 2; reverse_ids++) {
            for (unsigned fragmented = 0; fragmented < 2; fragmented++) {
                CFFixture fixture;
                ASSERT_TRUE(cf_fixture(&fixture, true));
                ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start,
                                    fixture.name_end, 0, false));
                yyjson_mut_doc *doc = cf_mutable(fixture.json);
                yyjson_mut_val *root = yyjson_mut_doc_get_root(doc), *types[91];
                uint64_t ids[91];
                unsigned pointers = deep ? 70 : 0, count = pointers + 21;
                for (unsigned slot = 0; slot < count; slot++) {
                    unsigned role = reverse_ids ? count - 1 - slot : slot;
                    const char *kind = role > pointers ? "tuple"
                                       : role < pointers ? "pointer"
                                       : deep            ? "primitive"
                                                         : "object";
                    types[role] = cf_add_type(doc, root, kind);
                    ids[role] = slot + 2;
                }
                for (unsigned role = 0; role < count; role++) {
                    if (role > pointers) {
                        yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, types[role], "args");
                        unsigned child = role == pointers + 1 ? 0 : role - 1;
                        yyjson_mut_arr_add_uint(doc, args, ids[child]);
                        yyjson_mut_arr_add_uint(doc, args, ids[child]);
                    } else if (role < pointers) {
                        yyjson_mut_obj_add_uint(doc, types[role], "elem", ids[role + 1]);
                    } else if (deep) {
                        yyjson_mut_obj_add_str(doc, types[role], "name", "string");
                    } else {
                        cf_type_member(doc, yyjson_mut_obj_add_arr(doc, types[role], "fields"),
                                       "self", ids[role]);
                    }
                }
                yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
                cf_set_uint(doc, site, "receiver", ids[count - 1]);
                cf_set_uint(doc, site, "type", ids[0]);
                char *snapshot = yyjson_mut_write(doc, 0, NULL), error[256];
                yyjson_mut_doc_free(doc);
                ASSERT_NOT_NULL(snapshot);
                char *index = fragmented
                                  ? test_compiler_facts_package_index(snapshot, fixture.root)
                                  : NULL;
                ASSERT_TRUE(!fragmented || index);
                CBMCompilerFacts *facts =
                    fragmented ? cf_parse_index_fixture(&fixture, index, &fixture.input, 1, error)
                               : cf_parse_fixture(&fixture, true, snapshot, error);
                ASSERT_NOT_NULL(facts);
                const CBMCompilerSite *projected = cbm_compiler_facts_site(facts, 0);
                ASSERT_NOT_NULL(projected);
                const CBMType *view = projected->receiver;
                for (unsigned depth = 0; depth < 20; depth++) {
                    ASSERT_EQ(view->kind, CBM_TYPE_TUPLE);
                    ASSERT_EQ(view->data.tuple.count, 2);
                    ASSERT_TRUE(view->data.tuple.elems[0] == view->data.tuple.elems[1]);
                    ASSERT_NULL(view->data.tuple.elems[2]);
                    view = view->data.tuple.elems[0];
                }
                if (deep) {
                    /* The nested view has 44 levels left; the same raw type's
                     * root view has 64. Reusing either one would change the cut. */
                    for (unsigned depth = 0; depth < 44; depth++) {
                        ASSERT_EQ(view->kind, CBM_TYPE_POINTER);
                        view = view->data.pointer.elem;
                    }
                    ASSERT_TRUE(cbm_type_is_unknown(view));
                    view = projected->type;
                    for (unsigned depth = 0; depth < 64; depth++) {
                        ASSERT_EQ(view->kind, CBM_TYPE_POINTER);
                        view = view->data.pointer.elem;
                    }
                    ASSERT_TRUE(cbm_type_is_unknown(view));
                } else {
                    ASSERT_EQ(view->kind, CBM_TYPE_OBJECT_LIT);
                    ASSERT_STR_EQ(view->data.object_lit.prop_names[0], "self");
                    ASSERT_TRUE(cbm_type_is_unknown(view->data.object_lit.prop_types[0]));
                }
                cbm_compiler_facts_free(facts);
                free(index);
                free(snapshot);
                cf_fixture_free(&fixture);
            }
        }
    }
    PASS();
}

TEST(compiler_facts_projects_unknown_unions_and_contexts_without_narrowing) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *type = cf_add_type(doc, root, "primitive"); /* 2 */
    yyjson_mut_obj_add_str(doc, type, "name", "string");
    (void)cf_add_type(doc, root, "any"); /* 3 */
    for (int unknown = 0; unknown < 2; unknown++) {
        type = cf_add_type(doc, root, "union"); /* 4, 5 */
        yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, type, "args");
        yyjson_mut_arr_add_uint(doc, args, 2);
        yyjson_mut_arr_add_uint(doc, args, unknown ? 3 : 0);
    }
    type = cf_add_type(doc, root, "object"); /* 6: anonymous recursive shape */
    yyjson_mut_val *fields = yyjson_mut_obj_add_arr(doc, type, "fields");
    cf_type_member(doc, fields, "self", 6);
    yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
    cf_set_uint(doc, site, "signature", 1);
    cf_set_uint(doc, site, "receiver", 6);
    yyjson_mut_val *arguments = yyjson_mut_obj_add_arr(doc, site, "arguments");
    yyjson_mut_arr_add_uint(doc, arguments, 1);
    yyjson_mut_val *contexts = yyjson_mut_obj_add_arr(doc, site, "contextual_params");
    yyjson_mut_val *context = yyjson_mut_arr_add_obj(doc, contexts);
    yyjson_mut_obj_add_uint(doc, context, "argument", 0);
    yyjson_mut_obj_add_uint(doc, context, "type", 1);
    yyjson_mut_val *params = yyjson_mut_obj_add_arr(doc, context, "parameters");
    cf_type_member(doc, params, "value", 2);
    CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, doc);
    ASSERT_NOT_NULL(facts);
    ASSERT_TRUE(cbm_type_is_unknown(cbm_compiler_facts_type(facts, 0)));
    ASSERT_TRUE(cbm_type_is_unknown(cbm_compiler_facts_type(facts, 4)));
    ASSERT_TRUE(cbm_type_is_unknown(cbm_compiler_facts_type(facts, 5)));
    const CBMType *recursive = cbm_compiler_facts_type(facts, 6);
    ASSERT_EQ(recursive->kind, CBM_TYPE_OBJECT_LIT);
    ASSERT_TRUE(cbm_type_is_unknown(recursive->data.object_lit.prop_types[0]));
    const CBMCompilerSite *projected = cbm_compiler_facts_site(facts, 0);
    ASSERT_EQ(projected->signature->kind, CBM_TYPE_FUNC);
    ASSERT_TRUE(projected->receiver == recursive);
    ASSERT_EQ(projected->contextual_param_count, 1);
    ASSERT_EQ(projected->contextual_params[0].argument, 0);
    ASSERT_EQ(projected->contextual_params[0].parameter_count, 1);
    ASSERT_STR_EQ(projected->contextual_params[0].param_names[0], "value");
    ASSERT_STR_EQ(projected->contextual_params[0].param_types[0]->data.builtin.name, "string");
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_retains_nested_union_members) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *type = cf_add_type(doc, root, "union"); /* 2 */
    yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, type, "args");
    for (int i = 0; i < 12; i++) {
        char name[24];
        snprintf(name, sizeof(name), "member%d", i);
        yyjson_mut_arr_add_uint(doc, args, (uint64_t)i + 3);
        type = cf_add_type(doc, root, "primitive"); /* 3..14 */
        yyjson_mut_obj_add_strcpy(doc, type, "name", name);
    }
    type = cf_add_type(doc, root, "union"); /* 15 */
    args = yyjson_mut_obj_add_arr(doc, type, "args");
    yyjson_mut_arr_add_uint(doc, args, 2);
    yyjson_mut_arr_add_uint(doc, args, 3);
    CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, doc);
    ASSERT_NOT_NULL(facts);
    const CBMType *projected = cbm_compiler_facts_type(facts, 15);
    ASSERT_EQ(projected->kind, CBM_TYPE_UNION);
    bool tail_found = false;
    for (int i = 0; i < projected->data.union_type.count; i++) {
        const CBMType *member = projected->data.union_type.members[i];
        if (member->kind == CBM_TYPE_UNION) {
            for (int j = 0; j < member->data.union_type.count; j++) {
                const CBMType *leaf = member->data.union_type.members[j];
                tail_found |= leaf->kind == CBM_TYPE_BUILTIN &&
                              strcmp(leaf->data.builtin.name, "member11") == 0;
            }
        } else {
            tail_found |= member->kind == CBM_TYPE_BUILTIN &&
                          strcmp(member->data.builtin.name, "member11") == 0;
        }
    }
    ASSERT_TRUE(tail_found);
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_compares_variant_shapes_and_external_alias_underlying) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    ASSERT_TRUE(
        cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
    for (int scenario = 0; scenario < 3; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *types = yyjson_mut_obj_get(root, "types");
        yyjson_mut_val *signature = yyjson_mut_arr_get(types, 0);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(signature, "returns"), 3);
        yyjson_mut_val *other_signature = yyjson_mut_val_mut_copy(doc, signature);
        cf_set_uint(doc, other_signature, "id", 2);
        if (scenario == 1) {
            yyjson_mut_arr_clear(yyjson_mut_obj_get(other_signature, "returns"));
            yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(other_signature, "returns"), 4);
        }
        yyjson_mut_arr_add_val(types, other_signature);
        yyjson_mut_val *type = cf_add_type(doc, root, "primitive"); /* 3 */
        yyjson_mut_obj_add_str(doc, type, "name", "string");
        type = cf_add_type(doc, root, "primitive"); /* 4 */
        yyjson_mut_obj_add_str(doc, type, "name", "number");
        yyjson_mut_val *symbols = yyjson_mut_obj_get(root, "symbols");
        if (scenario < 2) {
            yyjson_mut_val *symbol = yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(symbols, 0));
            cf_set_uint(doc, symbol, "id", 2);
            cf_set_uint(doc, symbol, "type", 2);
            yyjson_mut_arr_add_val(symbols, symbol);
        } else {
            for (int i = 0; i < 2; i++) {
                type = cf_add_type(doc, root, "object"); /* 5, 6 */
                yyjson_mut_val *decl = yyjson_mut_obj_add_obj(doc, type, "declaration");
                yyjson_mut_obj_add_str(doc, decl, "path", "C:/compiler/external.d.ts");
                yyjson_mut_obj_add_str(doc, decl, "sha256", cf_zero_hash);
                yyjson_mut_obj_add_uint(doc, decl, "start", 0);
                yyjson_mut_obj_add_uint(doc, decl, "end", 6);
                yyjson_mut_obj_add_uint(doc, decl, "name_start", 0);
                yyjson_mut_obj_add_uint(doc, decl, "name_end", 6);
                yyjson_mut_obj_add_bool(doc, decl, "external", true);
                cf_type_member(doc, yyjson_mut_obj_add_arr(doc, type, "fields"), "value",
                               (uint64_t)i + 3);
            }
        }
        yyjson_mut_val *sites = yyjson_mut_obj_get(root, "sites");
        yyjson_mut_val *site = yyjson_mut_arr_get(sites, 0);
        cf_set_uint(doc, site, "signature", 1);
        if (scenario == 2)
            cf_set_uint(doc, site, "type", 5);
        yyjson_mut_val *variant = yyjson_mut_val_mut_copy(doc, site);
        cf_set_uint(doc, variant, "type", scenario == 2 ? 6 : 2);
        if (scenario < 2) {
            cf_set_uint(doc, variant, "signature", 2);
            cf_set_uint(doc, variant, "target_symbol", 2);
        }
        yyjson_mut_arr_add_val(sites, variant);
        CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, doc);
        ASSERT_NOT_NULL(facts);
        const CBMCompilerSite *result = cbm_compiler_facts_site(facts, 0);
        if (!scenario) {
            ASSERT_STR_EQ(result->target_qn, "fixture.Target");
        } else {
            ASSERT_NULL(result->target_qn);
            ASSERT_STR_EQ(result->reason, "variant_conflict");
            ASSERT_TRUE(cbm_type_is_unknown(result->type));
        }
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMTypeRegistry registry;
        cbm_registry_init(&registry, &arena);
        ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &registry, NULL));
        ASSERT_EQ(registry.func_count, scenario == 1 ? 0 : 1);
        cbm_arena_destroy(&arena);
        cbm_compiler_facts_free(facts);
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_go_origin_projects_generic_identity_and_preserves_native_registry) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Box", fixture.name_start, fixture.name_end, 0, false));
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *symbols = yyjson_mut_obj_get(root, "symbols");
    yyjson_mut_val *symbol = yyjson_mut_arr_get(symbols, 0);
    cf_set_str(doc, symbol, "kind", "type");
    cf_set_str(doc, symbol, "name", "Box");
    cf_set_uint(doc, symbol, "type", 2);
    yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
    cf_set_str(doc, site, "dispatch", "conversion");
    yyjson_mut_val *type = cf_add_type(doc, root, "named"); /* 2: declaration */
    yyjson_mut_obj_add_str(doc, type, "name", "Box");
    yyjson_mut_obj_add_str(doc, type, "package", "example.org/fixture");
    yyjson_mut_obj_add_uint(doc, type, "origin_symbol", 1);
    yyjson_mut_obj_add_uint(doc, type, "underlying", 3);
    yyjson_mut_val *parameters = yyjson_mut_obj_add_arr(doc, type, "type_params");
    yyjson_mut_arr_add_uint(doc, parameters, 4);
    type = cf_add_type(doc, root, "struct"); /* 3 */
    yyjson_mut_val *fields = yyjson_mut_obj_add_arr(doc, type, "fields");
    cf_type_member(doc, fields, "value", 4);
    cf_type_member(doc, fields, "unknown", 0);
    type = cf_add_type(doc, root, "type_param"); /* 4 */
    yyjson_mut_obj_add_str(doc, type, "name", "T");
    type = cf_add_type(doc, root, "builtin"); /* 5 */
    yyjson_mut_obj_add_str(doc, type, "name", "string");
    type = cf_add_type(doc, root, "named"); /* 6: instance uses origin, not its type ID */
    yyjson_mut_obj_add_str(doc, type, "name", "Box");
    yyjson_mut_obj_add_str(doc, type, "package", "example.org/fixture");
    yyjson_mut_obj_add_uint(doc, type, "origin_symbol", 1);
    yyjson_mut_obj_add_uint(doc, type, "underlying", 3);
    yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, type, "args");
    yyjson_mut_arr_add_uint(doc, args, 5);
    type = cf_add_type(doc, root, "named"); /* 7: same short name, no admitted origin */
    yyjson_mut_obj_add_str(doc, type, "name", "Box");
    yyjson_mut_obj_add_str(doc, type, "package", "example.org/other");
    yyjson_mut_obj_add_uint(doc, type, "underlying", 3);
    CBMCompilerFacts *facts = cf_parse_doc(&fixture, true, doc);
    ASSERT_NOT_NULL(facts);
    ASSERT_STR_EQ(cbm_compiler_facts_type(facts, 2)->data.named.qualified_name, "fixture.Box");
    const CBMType *instance = cbm_compiler_facts_type(facts, 6);
    ASSERT_EQ(instance->kind, CBM_TYPE_TEMPLATE);
    ASSERT_STR_EQ(instance->data.template_type.template_name, "fixture.Box");
    ASSERT_STR_EQ(instance->data.template_type.template_args[0]->data.builtin.name, "string");
    ASSERT_TRUE(cbm_type_is_unknown(cbm_compiler_facts_type(facts, 7)));
    CBMArena native_arena, overlay_arena;
    cbm_arena_init(&native_arena);
    cbm_arena_init(&overlay_arena);
    CBMTypeRegistry native, overlay;
    cbm_registry_init(&native, &native_arena);
    cbm_registry_init(&overlay, &overlay_arena);
    const char *names[] = {"kept", "unknown", NULL};
    const CBMType *types[] = {cbm_type_builtin(&native_arena, "bool"),
                              cbm_type_builtin(&native_arena, "int"), NULL};
    cbm_registry_add_type(&native, (CBMRegisteredType){.qualified_name = "fixture.Box",
                                                       .short_name = "Box",
                                                       .field_names = names,
                                                       .field_types = types,
                                                       .namespace_qn = "native.metadata"});
    cbm_registry_finalize(&native);
    native.read_only = true;
    overlay.fallback = &native;
    ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &overlay, "other.go"));
    ASSERT_EQ(overlay.type_count, 0);
    ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &overlay, fixture.path));
    const CBMRegisteredType *merged = cbm_registry_lookup_type(&overlay, "fixture.Box");
    ASSERT_NOT_NULL(merged);
    ASSERT_STR_EQ(merged->namespace_qn, "native.metadata");
    ASSERT_STR_EQ(merged->field_names[0], "kept");
    ASSERT_STR_EQ(merged->field_types[1]->data.builtin.name, "int");
    ASSERT_STR_EQ(merged->field_names[2], "value");
    ASSERT_EQ(merged->field_types[2]->kind, CBM_TYPE_TYPE_PARAM);
    ASSERT_STR_EQ(merged->type_param_names[0], "T");
    const CBMType *substituted =
        cbm_type_substitute(&overlay_arena, merged->field_types[2], merged->type_param_names,
                            instance->data.template_type.template_args);
    ASSERT_STR_EQ(substituted->data.builtin.name, "string");
    ASSERT_TRUE(cbm_registry_lookup_type(&native, "fixture.Box")->field_types == types);
    ASSERT_FALSE(cbm_compiler_facts_merge_registry(facts, &native, NULL));
    cbm_arena_destroy(&overlay_arena);
    cbm_arena_destroy(&native_arena);
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_go_method_preserves_renamed_receiver_parameters) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, true));
    ASSERT_TRUE(
        cf_node(&fixture, "fixture.Box.Target", fixture.name_start, fixture.name_end, 0, false));
    ASSERT_TRUE(
        cf_node(&fixture, "fixture.Box", fixture.call_start, fixture.call_start + 6, 0, false));
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *symbols = yyjson_mut_obj_get(root, "symbols");
    yyjson_mut_val *method = yyjson_mut_arr_get(symbols, 0);
    cf_set_str(doc, method, "kind", "method");
    cf_set_uint(doc, method, "receiver", 8);
    yyjson_mut_val *declaration = yyjson_mut_val_mut_copy(doc, method);
    cf_set_uint(doc, declaration, "id", 2);
    cf_set_str(doc, declaration, "kind", "type");
    cf_set_str(doc, declaration, "name", "Box");
    cf_set_uint(doc, declaration, "type", 2);
    yyjson_mut_obj_remove_key(declaration, "receiver");
    yyjson_mut_val *location = yyjson_mut_obj_get(declaration, "declaration");
    cf_set_uint(doc, location, "start", fixture.call_start);
    cf_set_uint(doc, location, "end", fixture.call_end);
    cf_set_uint(doc, location, "name_start", fixture.call_start);
    cf_set_uint(doc, location, "name_end", fixture.call_start + 6);
    yyjson_mut_arr_add_val(symbols, declaration);
    yyjson_mut_val *signature = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "types"), 0);
    yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(signature, "params"), 6);
    yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(signature, "returns"), 7);
    yyjson_mut_val *type = cf_add_type(doc, root, "named"); /* 2 */
    yyjson_mut_obj_add_str(doc, type, "name", "Box");
    yyjson_mut_obj_add_str(doc, type, "package", "example.org/fixture");
    yyjson_mut_obj_add_uint(doc, type, "origin_symbol", 2);
    yyjson_mut_obj_add_uint(doc, type, "underlying", 9);
    yyjson_mut_val *parameters = yyjson_mut_obj_add_arr(doc, type, "type_params");
    yyjson_mut_arr_add_uint(doc, parameters, 3);
    yyjson_mut_arr_add_uint(doc, parameters, 4);
    const char *declaration_names[] = {"Zulu", "Alpha"};
    for (int i = 0; i < 2; i++) {
        type = cf_add_type(doc, root, "type_param"); /* 3, 4 */
        yyjson_mut_obj_add_str(doc, type, "name", declaration_names[i]);
    }
    type = cf_add_type(doc, root, "named"); /* 5 */
    yyjson_mut_obj_add_str(doc, type, "name", "Box");
    yyjson_mut_obj_add_str(doc, type, "package", "example.org/fixture");
    yyjson_mut_obj_add_uint(doc, type, "origin_symbol", 2);
    yyjson_mut_obj_add_uint(doc, type, "underlying", 9);
    yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, type, "args");
    yyjson_mut_arr_add_uint(doc, args, 6);
    yyjson_mut_arr_add_uint(doc, args, 7);
    const char *receiver_names[] = {"X", "Y"};
    for (int i = 0; i < 2; i++) {
        type = cf_add_type(doc, root, "type_param"); /* 6, 7 */
        yyjson_mut_obj_add_str(doc, type, "name", receiver_names[i]);
    }
    type = cf_add_type(doc, root, "pointer"); /* 8 */
    yyjson_mut_obj_add_uint(doc, type, "elem", 5);
    (void)cf_add_type(doc, root, "struct"); /* 9 */
    CBMCompilerFacts *facts = cf_parse_doc(&fixture, true, doc);
    ASSERT_NOT_NULL(facts);
    for (int existing = 0; existing < 2; existing++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMTypeRegistry registry;
        cbm_registry_init(&registry, &arena);
        if (existing)
            cbm_registry_add_func(&registry,
                                  (CBMRegisteredFunc){.qualified_name = "fixture.Box.Target",
                                                      .short_name = "Target",
                                                      .receiver_type = "fixture.Box",
                                                      .min_params = 1});
        ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &registry, NULL));
        const CBMRegisteredFunc *merged =
            cbm_registry_lookup_method(&registry, "fixture.Box", "Target");
        ASSERT_NOT_NULL(merged);
        ASSERT_STR_EQ(merged->type_param_names[0], "X");
        ASSERT_STR_EQ(merged->type_param_names[1], "Y");
        ASSERT_NULL(merged->type_param_names[2]);
        ASSERT_STR_EQ(cbm_registry_lookup_type(&registry, "fixture.Box")->type_param_names[0],
                      "Zulu");
        const CBMType *instance_args[] = {cbm_type_builtin(&arena, "string"),
                                          cbm_type_builtin(&arena, "int"), NULL};
        const CBMType *instantiated =
            cbm_type_substitute(&arena, merged->signature, merged->type_param_names, instance_args);
        ASSERT_STR_EQ(instantiated->data.func.param_types[0]->data.builtin.name, "string");
        ASSERT_STR_EQ(instantiated->data.func.return_types[0]->data.builtin.name, "int");
        cbm_arena_destroy(&arena);
    }
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_ts_declared_instance_does_not_merge_static_fields) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Box", fixture.name_start, fixture.name_end, 0, false));
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
    cf_set_str(doc, symbol, "kind", "ClassDeclaration");
    cf_set_str(doc, symbol, "name", "Box");
    cf_set_uint(doc, symbol, "type", 2);
    cf_set_uint(doc, symbol, "declared_type", 3);
    yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
    cf_set_str(doc, site, "dispatch", "dynamic");
    for (int id = 2; id <= 3; id++) {
        yyjson_mut_val *type = cf_add_type(doc, root, "object");
        yyjson_mut_obj_add_val(
            doc, type, "declaration",
            yyjson_mut_val_mut_copy(doc, yyjson_mut_obj_get(symbol, "declaration")));
        yyjson_mut_val *fields = yyjson_mut_obj_add_arr(doc, type, "fields");
        cf_type_member(doc, fields, id == 2 ? "staticOnly" : "instanceOnly", 4);
        if (id == 3)
            yyjson_mut_obj_add_uint(doc, type, "fields_omitted", 100);
    }
    yyjson_mut_val *type = cf_add_type(doc, root, "primitive"); /* 4 */
    yyjson_mut_obj_add_str(doc, type, "name", "number");
    CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, doc);
    ASSERT_NOT_NULL(facts);
    ASSERT_EQ(cbm_compiler_facts_type(facts, 2)->kind, CBM_TYPE_OBJECT_LIT);
    ASSERT_STR_EQ(cbm_compiler_facts_type(facts, 2)->data.object_lit.prop_names[0], "staticOnly");
    ASSERT_EQ(cbm_compiler_facts_type(facts, 3)->kind, CBM_TYPE_NAMED);
    ASSERT_STR_EQ(cbm_compiler_facts_type(facts, 3)->data.named.qualified_name, "fixture.Box");
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry registry;
    cbm_registry_init(&registry, &arena);
    const char *native_names[] = {"omitted", NULL};
    const CBMType *native_types[] = {cbm_type_builtin(&arena, "string"), NULL};
    cbm_registry_add_type(&registry, (CBMRegisteredType){.qualified_name = "fixture.Box",
                                                         .short_name = "Box",
                                                         .field_names = native_names,
                                                         .field_types = native_types});
    ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &registry, NULL));
    const CBMRegisteredType *merged = cbm_registry_lookup_type(&registry, "fixture.Box");
    ASSERT_STR_EQ(merged->field_names[0], "omitted");
    ASSERT_STR_EQ(merged->field_names[1], "instanceOnly");
    ASSERT_NULL(merged->field_names[2]);
    ASSERT_NULL(cbm_compiler_facts_site(facts, 0)->target_qn);
    cbm_arena_destroy(&arena);
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_ts_merged_value_and_type_use_distinct_declaration_bindings) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    ASSERT_TRUE(
        cf_node(&fixture, "fixture.URLValue", fixture.name_start, fixture.name_end, 0, false));
    ASSERT_TRUE(
        cf_node(&fixture, "fixture.URL", fixture.call_start, fixture.call_start + 6, 0, false));
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *symbols = yyjson_mut_obj_get(root, "symbols");
    yyjson_mut_val *value = yyjson_mut_arr_get(symbols, 0);
    cf_set_str(doc, value, "kind", "VariableDeclaration");
    cf_set_str(doc, value, "name", "URL");
    cf_set_uint(doc, value, "type", 2);
    yyjson_mut_val *declaration = yyjson_mut_val_mut_copy(doc, value);
    cf_set_uint(doc, declaration, "id", 2);
    cf_set_str(doc, declaration, "kind", "InterfaceDeclaration");
    cf_set_uint(doc, declaration, "declared_type", 3);
    yyjson_mut_val *location = yyjson_mut_obj_get(declaration, "declaration");
    cf_set_uint(doc, location, "start", fixture.call_start);
    cf_set_uint(doc, location, "end", fixture.call_end);
    cf_set_uint(doc, location, "name_start", fixture.call_start);
    cf_set_uint(doc, location, "name_end", fixture.call_start + 6);
    yyjson_mut_arr_add_val(symbols, declaration);
    yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
    cf_set_str(doc, site, "dispatch", "dynamic");
    for (int id = 2; id <= 3; id++) {
        yyjson_mut_val *type = cf_add_type(doc, root, "object");
        yyjson_mut_obj_add_val(
            doc, type, "declaration",
            yyjson_mut_val_mut_copy(
                doc, yyjson_mut_obj_get(id == 2 ? value : declaration, "declaration")));
        cf_type_member(doc, yyjson_mut_obj_add_arr(doc, type, "fields"),
                       id == 2 ? "prototype" : "href", 4);
    }
    yyjson_mut_val *primitive = cf_add_type(doc, root, "primitive");
    yyjson_mut_obj_add_str(doc, primitive, "name", "string");
    CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, doc);
    ASSERT_NOT_NULL(facts);
    const CBMType *static_type = cbm_compiler_facts_type(facts, 2);
    const CBMType *instance_type = cbm_compiler_facts_type(facts, 3);
    ASSERT_EQ(static_type->kind, CBM_TYPE_OBJECT_LIT);
    ASSERT_STR_EQ(static_type->data.object_lit.prop_names[0], "prototype");
    ASSERT_EQ(instance_type->kind, CBM_TYPE_NAMED);
    ASSERT_STR_EQ(instance_type->data.named.qualified_name, "fixture.URL");
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry registry;
    cbm_registry_init(&registry, &arena);
    ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &registry, NULL));
    ASSERT_EQ(registry.type_count, 1);
    ASSERT_EQ(registry.func_count, 0);
    const CBMRegisteredType *merged = cbm_registry_lookup_type(&registry, "fixture.URL");
    ASSERT_NOT_NULL(merged);
    ASSERT_STR_EQ(merged->field_names[0], "href");
    ASSERT_NULL(merged->field_names[1]);
    ASSERT_NULL(cbm_registry_lookup_type(&registry, "fixture.URLValue"));
    cbm_arena_destroy(&arena);
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_function_object_signature_merges_slots_without_mutating_base) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    ASSERT_TRUE(
        cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
    cf_set_uint(doc, symbol, "type", 2);
    yyjson_mut_val *type = cf_add_type(doc, root, "object"); /* 2 */
    yyjson_mut_obj_add_val(doc, type, "declaration",
                           yyjson_mut_val_mut_copy(doc, yyjson_mut_obj_get(symbol, "declaration")));
    yyjson_mut_val *signatures = yyjson_mut_obj_add_arr(doc, type, "signatures");
    yyjson_mut_arr_add_uint(doc, signatures, 3);
    type = cf_add_type(doc, root, "function"); /* 3 */
    yyjson_mut_val *params = yyjson_mut_obj_add_arr(doc, type, "params");
    yyjson_mut_arr_add_uint(doc, params, 0);
    yyjson_mut_arr_add_uint(doc, params, 4);
    yyjson_mut_val *names = yyjson_mut_obj_add_arr(doc, type, "param_names");
    yyjson_mut_arr_add_str(doc, names, "");
    yyjson_mut_arr_add_str(doc, names, "second");
    yyjson_mut_val *returns = yyjson_mut_obj_add_arr(doc, type, "returns");
    yyjson_mut_arr_add_uint(doc, returns, 4);
    type = cf_add_type(doc, root, "primitive"); /* 4 */
    yyjson_mut_obj_add_str(doc, type, "name", "string");
    CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, doc);
    ASSERT_NOT_NULL(facts);
    ASSERT_EQ(cbm_compiler_facts_type(facts, 2)->kind, CBM_TYPE_OBJECT_LIT);
    CBMArena native_arena, overlay_arena;
    cbm_arena_init(&native_arena);
    cbm_arena_init(&overlay_arena);
    CBMTypeRegistry native, overlay;
    cbm_registry_init(&native, &native_arena);
    cbm_registry_init(&overlay, &overlay_arena);
    const char *native_names[] = {"first", NULL};
    const CBMType *native_params[] = {cbm_type_builtin(&native_arena, "bool"), NULL};
    const CBMType *signature = cbm_type_func(&native_arena, native_names, native_params, NULL);
    cbm_registry_add_func(&native, (CBMRegisteredFunc){.qualified_name = "fixture.Target",
                                                       .short_name = "Target",
                                                       .signature = signature,
                                                       .min_params = 1,
                                                       .flags = CBM_FUNC_FLAG_ASYNC});
    cbm_registry_finalize(&native);
    native.read_only = true;
    overlay.fallback = &native;
    ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &overlay, NULL));
    const CBMRegisteredFunc *merged = cbm_registry_lookup_func(&overlay, "fixture.Target");
    ASSERT_NOT_NULL(merged);
    ASSERT_EQ(merged->flags, CBM_FUNC_FLAG_ASYNC);
    ASSERT_EQ(merged->min_params, 1);
    ASSERT_STR_EQ(merged->signature->data.func.param_names[0], "first");
    ASSERT_STR_EQ(merged->signature->data.func.param_names[1], "second");
    ASSERT_STR_EQ(merged->signature->data.func.param_types[0]->data.builtin.name, "bool");
    ASSERT_STR_EQ(merged->signature->data.func.param_types[1]->data.builtin.name, "string");
    ASSERT_STR_EQ(merged->signature->data.func.return_types[0]->data.builtin.name, "string");
    ASSERT_TRUE(cbm_registry_lookup_func(&native, "fixture.Target")->signature == signature);
    cbm_arena_destroy(&overlay_arena);
    cbm_arena_destroy(&native_arena);
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

static bool cf_arena_owns(const CBMArena *arena, const void *pointer) {
    for (int i = 0; pointer && i < arena->nblocks; i++) {
        uintptr_t start = (uintptr_t)arena->blocks[i], value = (uintptr_t)pointer;
        if (value >= start && value - start < arena->block_sizes[i])
            return true;
    }
    return false;
}

static bool cf_owned_names(const CBMArena *arena, const char *const *names) {
    if (!names)
        return true;
    if (!cf_arena_owns(arena, names))
        return false;
    for (size_t i = 0; names[i]; i++) {
        if (!cf_arena_owns(arena, names[i]))
            return false;
    }
    return true;
}

static bool cf_owned_type(const CBMArena *arena, const CBMType *type, unsigned depth);

static bool cf_owned_types(const CBMArena *arena, const CBMType *const *types, unsigned depth) {
    if (!types)
        return true;
    if (!cf_arena_owns(arena, types))
        return false;
    for (size_t i = 0; types[i]; i++) {
        if (!cf_owned_type(arena, types[i], depth + 1))
            return false;
    }
    return true;
}

/* Check ownership before freeing facts, so the old implementation fails
 * safely without dereferencing any released storage. */
static bool cf_owned_type(const CBMArena *arena, const CBMType *type, unsigned depth) {
    if (!type || type == cbm_type_unknown())
        return true;
    if (depth > 64 || !cf_arena_owns(arena, type))
        return false;
    switch (type->kind) {
    case CBM_TYPE_NAMED:
        return cf_arena_owns(arena, type->data.named.qualified_name);
    case CBM_TYPE_BUILTIN:
        return cf_arena_owns(arena, type->data.builtin.name);
    case CBM_TYPE_TYPE_PARAM:
        return cf_arena_owns(arena, type->data.type_param.name);
    case CBM_TYPE_POINTER:
    case CBM_TYPE_SLICE:
    case CBM_TYPE_CHANNEL:
        return cf_owned_type(arena, cbm_type_elem(type), depth + 1);
    case CBM_TYPE_MAP:
        return cf_owned_type(arena, type->data.map.key, depth + 1) &&
               cf_owned_type(arena, type->data.map.value, depth + 1);
    case CBM_TYPE_FUNC:
        return cf_owned_names(arena, type->data.func.param_names) &&
               cf_owned_types(arena, type->data.func.param_types, depth) &&
               cf_owned_types(arena, type->data.func.return_types, depth);
    case CBM_TYPE_TUPLE:
        return cf_owned_types(arena, type->data.tuple.elems, depth);
    case CBM_TYPE_UNION:
    case CBM_TYPE_INTERSECTION:
        return cf_owned_types(arena, type->data.union_type.members, depth);
    case CBM_TYPE_TEMPLATE:
        return cf_arena_owns(arena, type->data.template_type.template_name) &&
               cf_owned_types(arena, type->data.template_type.template_args, depth);
    case CBM_TYPE_ALIAS:
        return cf_arena_owns(arena, type->data.alias.alias_qn) &&
               cf_owned_type(arena, type->data.alias.underlying, depth + 1);
    case CBM_TYPE_INTERFACE:
        return cf_owned_names(arena, type->data.interface_type.method_names) &&
               cf_owned_types(arena, type->data.interface_type.method_sigs, depth);
    case CBM_TYPE_STRUCT:
        return cf_owned_names(arena, type->data.struct_type.field_names) &&
               cf_owned_types(arena, type->data.struct_type.field_types, depth) &&
               cf_owned_types(arena, type->data.struct_type.embedded_types, depth);
    case CBM_TYPE_OBJECT_LIT:
        return cf_owned_names(arena, type->data.object_lit.prop_names) &&
               cf_owned_types(arena, type->data.object_lit.prop_types, depth) &&
               cf_owned_type(arena, type->data.object_lit.call_signature, depth + 1) &&
               cf_owned_type(arena, type->data.object_lit.index_value, depth + 1);
    default:
        return false;
    }
}

TEST(compiler_facts_registry_owns_retained_facts_after_release) {
    for (int existing = 0; existing < 4; existing++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, true));
        ASSERT_TRUE(
            cf_node(&fixture, "fixture.Target", fixture.name_start, fixture.name_end, 0, false));
        ASSERT_TRUE(
            cf_node(&fixture, "fixture.Box", fixture.call_start, fixture.call_start + 6, 0, false));
        uint32_t alias_start = fixture.call_start - (uint32_t)strlen("Caller() { ");
        ASSERT_TRUE(cf_node(&fixture, "fixture.Alias", alias_start, alias_start + 6, 0, false));
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *symbols = yyjson_mut_obj_get(root, "symbols");
        yyjson_mut_val *method = yyjson_mut_arr_get(symbols, 0);
        cf_set_str(doc, method, "kind", "method");
        cf_set_uint(doc, method, "receiver", 18);
        for (int i = 0; i < 2; i++) {
            yyjson_mut_val *symbol = yyjson_mut_val_mut_copy(doc, method);
            cf_set_uint(doc, symbol, "id", (uint64_t)i + 2);
            cf_set_str(doc, symbol, "kind", "type");
            cf_set_str(doc, symbol, "name", i ? "Alias" : "Box");
            cf_set_uint(doc, symbol, "type", i ? 16 : 14);
            yyjson_mut_obj_remove_key(symbol, "receiver");
            yyjson_mut_val *location = yyjson_mut_obj_get(symbol, "declaration");
            uint32_t start = i ? alias_start : fixture.call_start;
            cf_set_uint(doc, location, "start", start);
            cf_set_uint(doc, location, "end", start + 6);
            cf_set_uint(doc, location, "name_start", start);
            cf_set_uint(doc, location, "name_end", start + 6);
            yyjson_mut_arr_add_val(symbols, symbol);
        }
        yyjson_mut_val *signature = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "types"), 0);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(signature, "params"), 2);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(signature, "params"), 2);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(signature, "returns"), 3);
        yyjson_mut_val *names = yyjson_mut_obj_add_arr(doc, signature, "param_names");
        yyjson_mut_arr_add_str(doc, names, "callback");
        yyjson_mut_arr_add_str(doc, names, "again");
        yyjson_mut_val *type = cf_add_type(doc, root, "function"); /* 2 */
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, type, "params"), 4);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, type, "returns"), 4);
        yyjson_mut_arr_add_str(doc, yyjson_mut_obj_add_arr(doc, type, "param_names"), "payload");
        type = cf_add_type(doc, root, "object"); /* 3 */
        yyjson_mut_val *fields = yyjson_mut_obj_add_arr(doc, type, "fields");
        const char *field_names[] = {"text",      "slice",    "tuple",   "union",   "intersection",
                                     "interface", "struct",   "pointer", "channel", "map",
                                     "named",     "template", "alias"};
        for (size_t i = 0; i < sizeof(field_names) / sizeof(*field_names); i++)
            cf_type_member(doc, fields, field_names[i], i + 4);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, type, "embeds"), 14);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, type, "signatures"), 2);
        type = cf_add_type(doc, root, "builtin"); /* 4 */
        yyjson_mut_obj_add_str(doc, type, "name", "string");
        type = cf_add_type(doc, root, "slice"); /* 5 */
        yyjson_mut_obj_add_uint(doc, type, "elem", 4);
        const char *aggregates[] = {"tuple", "union", "intersection"};
        for (int i = 0; i < 3; i++) {
            type = cf_add_type(doc, root, aggregates[i]); /* 6, 7, 8 */
            yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, type, "args");
            yyjson_mut_arr_add_uint(doc, args, i == 2 ? 9 : 4);
            yyjson_mut_arr_add_uint(doc, args, i == 2 ? 10 : 5);
        }
        type = cf_add_type(doc, root, "interface"); /* 9 */
        cf_type_member(doc, yyjson_mut_obj_add_arr(doc, type, "methods"), "run", 2);
        type = cf_add_type(doc, root, "struct"); /* 10 */
        cf_type_member(doc, yyjson_mut_obj_add_arr(doc, type, "fields"), "data", 4);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, type, "embeds"), 14);
        type = cf_add_type(doc, root, "pointer"); /* 11 */
        yyjson_mut_obj_add_uint(doc, type, "elem", 4);
        type = cf_add_type(doc, root, "channel"); /* 12 */
        yyjson_mut_obj_add_uint(doc, type, "elem", 4);
        yyjson_mut_obj_add_uint(doc, type, "direction", 2);
        type = cf_add_type(doc, root, "map"); /* 13 */
        yyjson_mut_obj_add_uint(doc, type, "key", 4);
        yyjson_mut_obj_add_uint(doc, type, "elem", 5);
        for (int i = 0; i < 3; i++) {
            type = cf_add_type(doc, root, i == 2 ? "alias" : "named"); /* 14, 15, 16 */
            yyjson_mut_obj_add_str(doc, type, "name", i == 2 ? "Alias" : "Box");
            yyjson_mut_obj_add_str(doc, type, "package", "example.org/fixture");
            yyjson_mut_obj_add_uint(doc, type, "origin_symbol", i == 2 ? 3 : 2);
            yyjson_mut_obj_add_uint(doc, type, "underlying", i == 2 ? 14 : 3);
            if (i < 2)
                yyjson_mut_arr_add_uint(
                    doc, yyjson_mut_obj_add_arr(doc, type, i ? "args" : "type_params"), 17);
        }
        type = cf_add_type(doc, root, "type_param"); /* 17 */
        yyjson_mut_obj_add_str(doc, type, "name", "T");
        yyjson_mut_obj_add_uint(doc, type, "underlying", 4);
        type = cf_add_type(doc, root, "pointer"); /* 18 */
        yyjson_mut_obj_add_uint(doc, type, "elem", 15);
        CBMCompilerFacts *facts = cf_parse_doc(&fixture, true, doc);
        ASSERT_NOT_NULL(facts);
        CBMArena arena, native_arena;
        cbm_arena_init(&arena);
        cbm_arena_init(&native_arena);
        CBMTypeRegistry registry, native;
        cbm_registry_init(&registry, &arena);
        cbm_registry_init(&native, &native_arena);
        const CBMType *native_signature =
            existing == 1 ? cbm_type_unknown() : cbm_type_builtin(&native_arena, "bool");
        if (existing == 3) {
            const CBMType *params[] = {cbm_type_unknown(), NULL};
            native_signature = cbm_type_func(&native_arena, NULL, params, NULL);
        }
        if (existing) {
            cbm_registry_add_func(&native, (CBMRegisteredFunc){.qualified_name = "fixture.Target",
                                                               .short_name = "Target",
                                                               .receiver_type = "fixture.Box",
                                                               .signature = native_signature,
                                                               .min_params = 1,
                                                               .flags = CBM_FUNC_FLAG_ASYNC});
            cbm_registry_finalize(&native);
            native.read_only = true;
            registry.fallback = &native;
        }
        ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &registry, NULL));
        const CBMRegisteredFunc *function = cbm_registry_lookup_func(&registry, "fixture.Target");
        const CBMRegisteredType *box = cbm_registry_lookup_type(&registry, "fixture.Box");
        const CBMRegisteredType *alias = cbm_registry_lookup_type(&registry, "fixture.Alias");
        ASSERT_NOT_NULL(function);
        ASSERT_NOT_NULL(box);
        ASSERT_NOT_NULL(alias);
        ASSERT_TRUE(cf_owned_type(&arena, function->signature, 0));
        ASSERT_TRUE(cf_owned_names(&arena, function->type_param_names));
        ASSERT_TRUE(cf_arena_owns(&arena, box->qualified_name));
        ASSERT_TRUE(cf_arena_owns(&arena, box->short_name));
        ASSERT_TRUE(cf_owned_names(&arena, box->field_names));
        ASSERT_TRUE(cf_owned_types(&arena, box->field_types, 0));
        ASSERT_TRUE(cf_owned_names(&arena, box->embedded_types));
        ASSERT_TRUE(cf_owned_names(&arena, box->type_param_names));
        ASSERT_TRUE(cf_owned_types(&arena, box->type_param_constraints, 0));
        ASSERT_TRUE(cf_arena_owns(&arena, alias->alias_of));
        if (!existing) {
            ASSERT_TRUE(cf_arena_owns(&arena, function->qualified_name));
            ASSERT_TRUE(cf_arena_owns(&arena, function->short_name));
            ASSERT_TRUE(cf_arena_owns(&arena, function->receiver_type));
        } else {
            ASSERT_TRUE(cbm_registry_lookup_func(&native, "fixture.Target")->signature ==
                        native_signature);
            ASSERT_EQ(function->flags, CBM_FUNC_FLAG_ASYNC);
            ASSERT_EQ(function->min_params, 1);
        }
        ASSERT_TRUE(function->signature->data.func.param_types[0] ==
                    function->signature->data.func.param_types[1]);
        cbm_compiler_facts_free(facts);
        ASSERT_STR_EQ(function->signature->data.func.param_names[0], "callback");
        const CBMType *callback = function->signature->data.func.param_types[0];
        ASSERT_STR_EQ(callback->data.func.param_names[0], "payload");
        ASSERT_STR_EQ(callback->data.func.param_types[0]->data.builtin.name, "string");
        ASSERT_EQ(function->signature->data.func.return_types[0]->kind, CBM_TYPE_OBJECT_LIT);
        ASSERT_STR_EQ(box->field_names[0], "alias");
        ASSERT_STR_EQ(box->embedded_types[0], "fixture.Box");
        ASSERT_STR_EQ(box->type_param_names[0], "T");
        ASSERT_STR_EQ(box->type_param_constraints[0]->data.builtin.name, "string");
        ASSERT_STR_EQ(alias->alias_of, "fixture.Box");
        ASSERT_STR_EQ(function->type_param_names[0], "T");
        cbm_arena_destroy(&arena);
        cbm_arena_destroy(&native_arena);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_type_identity_gaps_and_context_conflicts_skip_registry) {
    for (int scenario = 0; scenario < 5; scenario++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        ASSERT_TRUE(cf_node(&fixture, "fixture.Box", fixture.name_start, fixture.name_end,
                            scenario == 0 ? 1 : 0, scenario == 1));
        if (scenario == 2)
            ASSERT_TRUE(
                cf_node(&fixture, "other.Box", fixture.name_start, fixture.name_end, 0, false));
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
        cf_set_str(doc, symbol, "kind", "ClassDeclaration");
        cf_set_uint(doc, symbol, "declared_type", scenario >= 3 ? 0 : 2);
        if (scenario == 4)
            cf_set_uint(doc, symbol, "type", 2);
        if (scenario == 3)
            yyjson_mut_obj_add_bool(doc, symbol, "ambiguous", true);
        yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
        cf_set_str(doc, site, "dispatch", "dynamic");
        yyjson_mut_val *type = cf_add_type(doc, root, "object");
        yyjson_mut_obj_add_val(
            doc, type, "declaration",
            yyjson_mut_val_mut_copy(doc, yyjson_mut_obj_get(symbol, "declaration")));
        CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, doc);
        ASSERT_NOT_NULL(facts);
        ASSERT_EQ(cbm_compiler_facts_type(facts, 2)->kind, CBM_TYPE_OBJECT_LIT);
        CBMArena arena;
        cbm_arena_init(&arena);
        CBMTypeRegistry registry;
        cbm_registry_init(&registry, &arena);
        ASSERT_TRUE(cbm_compiler_facts_merge_registry(facts, &registry, NULL));
        ASSERT_EQ(registry.type_count, 0);
        cbm_arena_destroy(&arena);
        cbm_compiler_facts_free(facts);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_rejects_type_origin_and_declared_type_misuse) {
    for (int scenario = 0; scenario < 4; scenario++) {
        CFFixture fixture;
        bool go = scenario < 3;
        ASSERT_TRUE(cf_fixture(&fixture, go));
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *type = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "types"), 0);
        if (scenario < 3)
            cf_set_uint(doc, type, "origin_symbol", scenario == 0 ? 2 : 1);
        if (scenario == 2) {
            cf_set_str(doc, type, "kind", "named");
            cf_set_str(doc, type, "name", "Other");
            cf_set_str(doc, type, "package", "example.org/fixture");
        }
        if (scenario == 3)
            cf_set_uint(doc, yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0),
                        "declared_type", 1);
        ASSERT_TRUE(cf_reject_mutation(&fixture, go, doc));
        cf_fixture_free(&fixture);
    }
    PASS();
}

static bool cf_local_fixture_path(CFFixture *fixture, const char *source, const char *path,
                                   bool module_scope) {
    if (!cf_fixture(fixture, false))
        return false;
    fixture->path = path;
    fixture->input.path = path;
    if (th_write_file(TH_PATH(fixture->root, fixture->path), source) != 0)
        return false;
    cbm_sha256_hex(source, strlen(source), fixture->sha256);
    fixture->input.byte_length = strlen(source);
    const char *name = strstr(source, "Target"), *call = name;
    const char *scope = module_scope ? source : strchr(source, '{');
    const char *scope_end = module_scope ? source + strlen(source) : strstr(source, "} export");
    const char *diagnostic = strstr(source, "Missing");
    if (!name || !scope || !scope_end || !diagnostic)
        return false;
    for (const char *next = name + 1; (next = strstr(next, "Target()")); next++)
        call = next;
    fixture->name_start = (uint32_t)(name - source);
    fixture->name_end = fixture->name_start + 6;
    fixture->call_start = (uint32_t)(call - source);
    fixture->call_end = fixture->call_start + 8;
    char *snapshot =
        test_compiler_facts_fixture_json(fixture->root, false, fixture->path, fixture->sha256);
    free(fixture->json);
    fixture->json = snapshot ? test_compiler_facts_local_targets_json(
                                  snapshot, (uint32_t)(scope - source),
                                  (uint32_t)(scope_end - source + !module_scope),
                                  (uint32_t)(diagnostic - source),
                                  (uint32_t)(diagnostic - source + 7))
                            : NULL;
    free(snapshot);
    return fixture->json != NULL;
}

static bool cf_local_fixture(CFFixture *fixture, const char *source) {
    return cf_local_fixture_path(fixture, source, "fixture.ts", false);
}

typedef enum {
    CF_TEST_PROOF_LEGACY,
    CF_TEST_PROOF_INDEXED,
    CF_TEST_PROOF_INDEXED_BAD_FILE,
    CF_TEST_PROOF_INDEXED_DUPLICATE_SPAN,
    CF_TEST_PROOF_INDEXED_PACKAGES,
    CF_TEST_PROOF_INDEXED_BAD_CALLER_PACKAGE,
    CF_TEST_PROOF_INDEXED_BAD_TARGET_PACKAGE,
} CFTestProofEncoding;

static char *cf_test_ts_proof_index(const char *snapshot_json, const char *fragment_directory,
                                   const char *target_reason, CFTestProofEncoding encoding,
                                   bool missing_context) {
    yyjson_mut_doc *doc = cf_mutable(snapshot_json);
    if (!doc)
        return NULL;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *files = yyjson_mut_obj_get(root, "files");
    yyjson_mut_val *file = yyjson_mut_arr_get(files, 0);
    const char *path = yyjson_mut_get_str(yyjson_mut_obj_get(file, "path"));
    const char *sha = yyjson_mut_get_str(yyjson_mut_obj_get(file, "sha256"));
    yyjson_mut_val *context = yyjson_mut_obj_get(root, "context");
    yyjson_mut_val *projects = yyjson_mut_obj_get(context, "projects");
    yyjson_mut_val *project = yyjson_mut_arr_get(projects, 0);
    yyjson_mut_val *types = yyjson_mut_obj_get(root, "types");
    yyjson_mut_val *symbols = yyjson_mut_obj_get(root, "symbols");
    yyjson_mut_val *sites = yyjson_mut_obj_get(root, "sites");
    const char *source_root = yyjson_mut_get_str(yyjson_mut_obj_get(root, "root"));
    char full[4096];
    cbm_path_info_t info;
    snprintf(full, sizeof(full), "%s/%s", source_root ? source_root : "", path ? path : "");
    if (!yyjson_mut_arr_size(files) || yyjson_mut_arr_size(projects) != 1 ||
        !path || !sha || !project ||
        cbm_path_info_utf8(full, &info) != CBM_PATH_INFO_OK || info.size < 0) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }
    bool lexical = yyjson_mut_get_uint(yyjson_mut_obj_get(root, "schema")) == 2;
    const char *id = "context:fixture";
    const char *other_id = "context:other";
    cf_set_str(doc, project, "id", id);
    yyjson_mut_obj_remove_key(project, "analyzed_files");
    yyjson_mut_val *paths = yyjson_mut_obj_add_arr(doc, project, "analyzed_files");
    for (size_t i = 0; i < yyjson_mut_arr_size(files); i++) {
        const char *member = yyjson_mut_get_str(
            yyjson_mut_obj_get(yyjson_mut_arr_get(files, i), "path"));
        yyjson_mut_arr_add_strcpy(doc, paths, member);
    }
    if (!yyjson_mut_obj_get(project, "diagnostics"))
        yyjson_mut_obj_add_arr(doc, project, "diagnostics");
    if (missing_context) {
        yyjson_mut_val *other = yyjson_mut_val_mut_copy(doc, project);
        cf_set_str(doc, other, "id", other_id);
        yyjson_mut_arr_append(projects, other);
    }
    if (!yyjson_mut_obj_get(root, "errors"))
        yyjson_mut_obj_add_arr(doc, root, "errors");
    if (!yyjson_mut_obj_get(root, "diagnostics"))
        yyjson_mut_obj_add_arr(doc, root, "diagnostics");
    for (size_t i = 0; i < yyjson_mut_arr_size(types); i++)
        cf_set_str(doc, yyjson_mut_arr_get(types, i), "context", id);
    for (size_t group = 0; group < 2; group++) {
        yyjson_mut_val *rows = group ? sites : symbols;
        for (size_t i = 0; i < yyjson_mut_arr_size(rows); i++) {
            yyjson_mut_val *row = yyjson_mut_arr_get(rows, i);
            yyjson_mut_obj_remove_key(row, "contexts");
            yyjson_mut_arr_add_str(doc, yyjson_mut_obj_add_arr(doc, row, "contexts"), id);
            if (!group)
                cf_set_uint(doc, row, "type", 0);
        }
    }
    for (size_t i = 0; i < yyjson_mut_arr_size(sites); i++) {
        yyjson_mut_val *site = yyjson_mut_arr_get(sites, i);
        yyjson_mut_val *old = yyjson_mut_obj_get(site, "proof");
        yyjson_mut_val *realm = old ? yyjson_mut_obj_remove_key(old, "page_realm") : NULL;
        yyjson_mut_val *commonjs = old ? yyjson_mut_obj_remove_key(old, "commonjs") : NULL;
        bool commonjs_authority = commonjs || strcmp(target_reason, "commonjs_const_target") == 0;
        yyjson_mut_val *lexical_proof = old && !realm && !commonjs_authority
                                          ? yyjson_mut_val_mut_copy(doc, old) : NULL;
        yyjson_mut_obj_remove_key(site, "proof");
        yyjson_mut_val *proof = yyjson_mut_obj_add_obj(doc, site, "proof");
        yyjson_mut_obj_add_str(doc, proof, "profile", "proof_index_v1");
        if (realm)
            yyjson_mut_obj_add_val(doc, proof, "page_realm", realm);
        if (commonjs)
            yyjson_mut_obj_add_val(doc, proof, "commonjs", commonjs);
        if (lexical_proof) {
            yyjson_mut_obj_remove_key(lexical_proof, "profile");
            yyjson_mut_obj_add_val(doc, proof, "lexical", lexical_proof);
        }
        const char *parts[] = {"target", "types"};
        for (size_t p = 0; p < 2; p++) {
            yyjson_mut_val *part = yyjson_mut_obj_add_obj(doc, proof, parts[p]);
            bool target_unavailable = !p && strcmp(target_reason, "proof_not_demanded") == 0;
            yyjson_mut_obj_add_str(doc, part, "status",
                                   target_unavailable || realm || ((lexical || commonjs_authority) && p)
                                       ? "unavailable" : "available");
            yyjson_mut_obj_add_str(doc, part, "reason",
                                   target_unavailable ? target_reason :
                                   realm ? (p ? "proof_not_demanded" : "browser_page_realm") :
                                   commonjs_authority ? (p ? "proof_not_demanded" : target_reason) :
                                   lexical ? (p ? "diagnostic_context" : target_reason)
                                           : "checker_context");
            yyjson_mut_obj_add_str(doc, part, "context", id);
            yyjson_mut_obj_add_uint(doc, part, "start",
                                    yyjson_mut_get_uint(yyjson_mut_obj_get(site, "start")));
            yyjson_mut_obj_add_uint(doc, part, "end",
                                    yyjson_mut_get_uint(yyjson_mut_obj_get(site, "end")));
        }
        if (!yyjson_mut_obj_get(site, "signature"))
            cf_set_uint(doc, site, "signature",
                         yyjson_mut_get_uint(yyjson_mut_obj_get(site, "type")));
        if (!yyjson_mut_obj_get(site, "receiver"))
            cf_set_uint(doc, site, "receiver", 0);
        const char *arrays[] = {"args", "arguments", "contextual_params"};
        for (size_t a = 0; a < 3; a++)
            if (!yyjson_mut_obj_get(site, arrays[a]))
                yyjson_mut_obj_add_arr(doc, site, arrays[a]);
    }
    cf_set_uint(doc, root, "schema", 3);
    cf_set_str(doc, root, "kind", "typescript_chunk_index");
    cf_set_str(doc, root, "profile", "proof_index_v1");
    cf_set_str(doc, root, "status", "partial");
    yyjson_mut_obj_remove_key(root, "complete");
    yyjson_mut_obj_add_bool(doc, root, "complete", false);
    yyjson_mut_val *cache = yyjson_mut_obj_get(root, "cache");
    yyjson_mut_obj_remove_key(cache, "hit");
    yyjson_mut_obj_add_bool(doc, cache, "hit", false);
    yyjson_mut_obj_remove_key(cache, "projects");
    yyjson_mut_val *cached = yyjson_mut_arr_add_obj(doc,
        yyjson_mut_obj_add_arr(doc, cache, "projects"));
    yyjson_mut_obj_add_str(doc, cached, "id", id);
    yyjson_mut_obj_add_bool(doc, cached, "hit", false);
    if (missing_context) {
        yyjson_mut_val *other = yyjson_mut_val_mut_copy(doc, cached);
        cf_set_str(doc, other, "id", other_id);
        yyjson_mut_arr_append(yyjson_mut_obj_get(cache, "projects"), other);
    }
    cf_set_uint(doc, cache, "reused_projects", 0);
    cf_set_uint(doc, cache, "rebuilt_projects", missing_context ? 2 : 1);
    yyjson_mut_val *ledger = yyjson_mut_obj_add_obj(doc, root, "ledger");
    yyjson_mut_obj_add_str(doc, ledger, "file", "facts.jsonl");
    bool indexed_packages = encoding >= CF_TEST_PROOF_INDEXED_PACKAGES;
    if (encoding != CF_TEST_PROOF_LEGACY)
        yyjson_mut_obj_add_str(doc, ledger, "site_encoding",
                               indexed_packages ? "indexed_proof_v2" : "indexed_proof_v1");
    if (indexed_packages) {
        yyjson_mut_val *unused = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, unused, "id", "zz-unused");
        yyjson_mut_obj_add_str(doc, unused, "path", source_root);
        yyjson_mut_obj_add_bool(doc, unused, "external", true);
        yyjson_mut_arr_prepend(yyjson_mut_obj_get(root, "packages"), unused);
    }
    yyjson_mut_val *counts = yyjson_mut_obj_add_obj(doc, root, "counts");
    yyjson_mut_val *chunks = yyjson_mut_obj_add_arr(doc, root, "chunks");
    yyjson_mut_val *chunk = yyjson_mut_arr_add_obj(doc, chunks);
    yyjson_mut_obj_add_strcpy(doc, chunk, "path", path);
    yyjson_mut_arr_add_str(doc, yyjson_mut_obj_add_arr(doc, chunk, "contexts"), id);
    if (missing_context)
        yyjson_mut_arr_add_str(doc, yyjson_mut_obj_get(chunk, "contexts"), other_id);
    yyjson_mut_val *rows[] = {types, symbols, sites};
    const char *names[] = {"types", "symbols", "sites"};
    snprintf(full, sizeof(full), "%s/facts.jsonl", fragment_directory);
    FILE *output = cbm_mkdir_p(fragment_directory, 0755) ? cbm_fopen(full, "w+b") : NULL;
    bool valid = output != NULL;
    size_t total = 0;
    for (size_t g = 0; valid && g < 3; g++) {
        yyjson_mut_val *descriptors = yyjson_mut_obj_add_arr(doc, ledger, names[g]);
        yyjson_mut_val *ids = yyjson_mut_obj_add_arr(doc, chunk, names[g]);
        size_t count = yyjson_mut_arr_size(rows[g]);
        yyjson_mut_obj_add_uint(doc, counts, names[g], count);
        for (size_t i = 0; valid && i < count; i++) {
            yyjson_mut_doc *record = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *row = record ? yyjson_mut_val_mut_copy(
                record, yyjson_mut_arr_get(rows[g], i)) : NULL;
            yyjson_mut_val *entry = row;
            if (row && !g) {
                entry = yyjson_mut_obj(record);
                yyjson_mut_obj_add_str(record, entry, "domain", "type");
                yyjson_mut_obj_add_uint(record, entry, "depth", 0);
                yyjson_mut_obj_add_val(record, entry, "row", row);
            }
            if (row && g == 2 && encoding != CF_TEST_PROOF_LEGACY) {
                yyjson_mut_obj_remove_key(row, "path");
                yyjson_mut_obj_remove_key(row, "sha256");
                if (indexed_packages) {
                    cf_set_uint(record, row, "package_id",
                                encoding == CF_TEST_PROOF_INDEXED_BAD_CALLER_PACKAGE ? 2 : 1);
                    if (encoding == CF_TEST_PROOF_INDEXED_BAD_TARGET_PACKAGE) {
                        yyjson_mut_obj_remove_key(row, "target_package");
                        yyjson_mut_obj_add_null(record, row, "target_package");
                    } else {
                        cf_set_uint(record, row, "target_package", 1);
                    }
                }
                yyjson_mut_val *proof = yyjson_mut_obj_remove_key(row, "proof");
                yyjson_mut_obj_remove_key(proof, "profile");
                const char *const parts[] = {"target", "types"};
                for (size_t p = 0; p < sizeof(parts) / sizeof(parts[0]); p++) {
                    yyjson_mut_val *part = yyjson_mut_obj_get(proof, parts[p]);
                    if (encoding != CF_TEST_PROOF_INDEXED_DUPLICATE_SPAN)
                        yyjson_mut_obj_remove_key(part, "start");
                    yyjson_mut_obj_remove_key(part, "end");
                    yyjson_mut_obj_remove_key(part, "context");
                }
                entry = yyjson_mut_arr(record);
                yyjson_mut_arr_add_uint(record, entry, encoding == CF_TEST_PROOF_INDEXED_BAD_FILE
                                                          ? yyjson_mut_arr_size(files) : 0);
                yyjson_mut_arr_append(entry, row);
                yyjson_mut_arr_append(entry, proof);
            }
            if (record)
                yyjson_mut_doc_set_root(record, entry);
            size_t bytes = 0;
            char *raw = row ? yyjson_mut_write(record, 0, &bytes) : NULL;
            char *line = raw ? malloc(bytes + 1) : NULL, hash[65];
            if (line) {
                memcpy(line, raw, bytes);
                line[bytes++] = '\n';
                cbm_sha256_hex(line, bytes, hash);
            }
            valid = line && fwrite(line, 1, bytes, output) == bytes;
            if (valid) {
                yyjson_mut_val *descriptor = yyjson_mut_arr_add_obj(doc, descriptors);
                yyjson_mut_obj_add_uint(doc, descriptor, "offset", total);
                yyjson_mut_obj_add_uint(doc, descriptor, "byte_length", bytes);
                yyjson_mut_obj_add_strcpy(doc, descriptor, "sha256", hash);
                yyjson_mut_arr_add_uint(doc, ids, i + 1);
                total += bytes;
            }
            free(line);
            free(raw);
            yyjson_mut_doc_free(record);
        }
    }
    char *raw = valid ? malloc(total ? total : 1) : NULL, hash[65];
    valid = valid && raw && fflush(output) == 0 && fseek(output, 0, SEEK_SET) == 0 &&
            fread(raw, 1, total, output) == total;
    if (valid)
        cbm_sha256_hex(raw, total, hash);
    free(raw);
    if (output)
        valid = fclose(output) == 0 && valid;
    yyjson_mut_obj_add_uint(doc, ledger, "byte_length", total);
    yyjson_mut_obj_add_strcpy(doc, ledger, "sha256", valid ? hash : cf_zero_hash);
    size_t calls = yyjson_mut_arr_size(sites);
    yyjson_mut_obj_add_uint(doc, counts, "raw_sites", calls);
    yyjson_mut_obj_add_uint(doc, counts, "observed_calls", calls);
    yyjson_mut_val *coverages = yyjson_mut_obj_add_arr(doc, root, "coverage");
    for (size_t i = 0; i < yyjson_mut_arr_size(files); i++) {
        yyjson_mut_val *member = yyjson_mut_arr_get(files, i);
        const char *member_path = yyjson_mut_get_str(yyjson_mut_obj_get(member, "path"));
        const char *member_sha = yyjson_mut_get_str(yyjson_mut_obj_get(member, "sha256"));
        snprintf(full, sizeof(full), "%s/%s", source_root, member_path);
        valid = cbm_path_info_utf8(full, &info) == CBM_PATH_INFO_OK &&
                info.size >= 0 && valid;
        if (i) {
            yyjson_mut_val *empty = yyjson_mut_arr_add_obj(doc, chunks);
            yyjson_mut_obj_add_strcpy(doc, empty, "path", member_path);
            yyjson_mut_arr_add_str(doc, yyjson_mut_obj_add_arr(doc, empty, "contexts"), id);
            yyjson_mut_obj_add_arr(doc, empty, "types");
            yyjson_mut_obj_add_arr(doc, empty, "sites");
            yyjson_mut_val *owned = yyjson_mut_obj_add_arr(doc, empty, "symbols");
            for (size_t j = 0; j < yyjson_mut_arr_size(symbols); j++) {
                yyjson_mut_val *symbol = yyjson_mut_arr_get(symbols, j);
                yyjson_mut_val *decl = yyjson_mut_obj_get(symbol, "declaration");
                const char *symbol_path = yyjson_mut_get_str(yyjson_mut_obj_get(decl, "path"));
                if (symbol_path && strcmp(member_path, symbol_path) == 0 &&
                    yyjson_mut_is_false(yyjson_mut_obj_get(decl, "external")) &&
                    !yyjson_mut_is_true(yyjson_mut_obj_get(decl, "excluded")))
                    yyjson_mut_arr_add_uint(doc, owned, j + 1);
            }
        }
        yyjson_mut_val *coverage = yyjson_mut_arr_add_obj(doc, coverages);
        yyjson_mut_obj_add_strcpy(doc, coverage, "path", member_path);
        yyjson_mut_obj_add_strcpy(doc, coverage, "sha256", member_sha);
        yyjson_mut_obj_add_str(doc, coverage, "context", id);
        yyjson_mut_obj_add_uint(doc, coverage, "observed_calls", i ? 0 : calls);
        yyjson_mut_obj_add_uint(doc, coverage, "admitted_calls", i ? 0 : calls);
        yyjson_mut_val *unavailable = yyjson_mut_obj_add_obj(doc, coverage, "unavailable");
        yyjson_mut_obj_add_str(doc, unavailable, "reason",
                               lexical ? "diagnostic_context" : "proof_not_demanded");
        yyjson_mut_obj_add_str(doc, unavailable, "context", id);
        yyjson_mut_obj_add_uint(doc, unavailable, "start", 0);
        yyjson_mut_obj_add_uint(doc, unavailable, "end", (uint64_t)info.size);
        if (missing_context) {
            yyjson_mut_val *other = yyjson_mut_val_mut_copy(doc, coverage);
            cf_set_str(doc, other, "context", other_id);
            cf_set_uint(doc, other, "observed_calls", 0);
            cf_set_uint(doc, other, "admitted_calls", 0);
            cf_set_str(doc, yyjson_mut_obj_get(other, "unavailable"), "context", other_id);
            yyjson_mut_arr_append(coverages, other);
        }
    }
    for (size_t g = 0; g < 3; g++) {
        yyjson_mut_obj_remove_key(root, names[g]);
        yyjson_mut_obj_add_arr(doc, root, names[g]);
    }
    char *json = valid ? yyjson_mut_write(doc, 0, NULL) : NULL;
    yyjson_mut_doc_free(doc);
    return json;
}

/* Single-file native fixtures share this wire encoder with runner tests. */
char *test_compiler_facts_ts_proof_index(const char *snapshot_json,
                                        const char *fragment_directory) {
    return cf_test_ts_proof_index(snapshot_json, fragment_directory, "lexical_target",
                                  CF_TEST_PROOF_LEGACY, false);
}

char *test_compiler_facts_ts_proof_without_target(const char *snapshot_json,
                                                 const char *fragment_directory) {
    return cf_test_ts_proof_index(snapshot_json, fragment_directory, "proof_not_demanded",
                                  CF_TEST_PROOF_LEGACY, false);
}

static char *cf_page_realm_fixture(CFFixture *fixture, const char *source, bool bad_span,
                                    bool missing_context, bool target_claim) {
    fixture->path = fixture->input.path = "page.cjs";
    fixture->input.byte_length = strlen(source);
    cbm_sha256_hex(source, fixture->input.byte_length, fixture->sha256);
    const char *call = strstr(source, "Target();"), *evaluate = strstr(source, "page.evaluate(");
    const char *callback = strchr(evaluate, '(') + 1;
    const char *evaluate_end = strstr(evaluate, "});") + 2;
    const char *decl = strstr(source, "function Target(){}"), *name = strchr(decl, ' ') + 1;
    fixture->call_start = (uint32_t)(call - source);
    fixture->call_end = fixture->call_start + 8;
    if (th_write_file(TH_PATH(fixture->root, fixture->path), source) != 0)
        return NULL;
    char *snapshot = cf_fixture_json_spans(fixture->root, false, fixture->path, fixture->sha256,
                                           "FunctionDeclaration", (size_t)(decl - source),
                                           (size_t)(strchr(decl, '}') + 1 - source),
                                           (size_t)(name - source), fixture->call_start);
    yyjson_mut_doc *doc = snapshot ? cf_mutable(snapshot) : NULL;
    free(snapshot);
    if (!doc)
        return NULL;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_obj_remove_key(root, "types");
    yyjson_mut_obj_add_arr(doc, root, "types");
    yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
    if (!target_claim)
        yyjson_mut_obj_remove_key(site, "target_symbol");
    yyjson_mut_obj_remove_key(site, "target_package");
    cf_set_str(doc, site, "dispatch", "unknown");
    cf_set_uint(doc, site, "type", 0);
    yyjson_mut_val *proof = yyjson_mut_obj_add_obj(doc, site, "proof");
    yyjson_mut_val *realm = yyjson_mut_obj_add_obj(doc, proof, "page_realm");
    yyjson_mut_val *span = yyjson_mut_obj_add_arr(doc, realm, "evaluate_span");
    yyjson_mut_arr_add_uint(doc, span, (size_t)(evaluate - source));
    yyjson_mut_arr_add_uint(doc, span, (size_t)(evaluate_end - source));
    span = yyjson_mut_obj_add_arr(doc, realm, "callback_span");
    yyjson_mut_arr_add_uint(doc, span, (size_t)(callback - source) + (bad_span ? 1 : 0));
    yyjson_mut_arr_add_uint(doc, span, (size_t)(evaluate_end - 1 - source));
    char *bare = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    char *json = bare ? cf_test_ts_proof_index(bare, fixture->root, "lexical_target",
                                                CF_TEST_PROOF_INDEXED, missing_context) : NULL;
    free(bare);
    return json;
}

TEST(compiler_facts_ts_page_realm_marks_only_exact_raw_carriers) {
    static const char source[] = "function Target(){} page.evaluate(() => { Target(); }); Target();";
    static const char shadow[] = "function Target(){} page.evaluate(() => { const Target=()=>0; Target(); });";
    for (int scenario = 0; scenario < 5; scenario++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        char *json = cf_page_realm_fixture(&fixture, scenario == 1 ? shadow : source,
                                            scenario == 2, scenario == 3, scenario == 4);
        ASSERT_NOT_NULL(json);
        char error[256] = {0};
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        if (scenario) {
            ASSERT_NULL(facts);
            ASSERT_STR_EQ(error, scenario < 3 ? "invalid TypeScript browser page realm proof"
                                               : "invalid TypeScript site proof authority");
        } else {
            if (!facts)
                fprintf(stderr, "page realm proof fixture: %s\n", error);
            ASSERT_NOT_NULL(facts);
            const CBMCompilerFacts *view = NULL;
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, fixture.path, &view,
                                                       error, sizeof(error)));
            const CBMCompilerSite *site = cbm_compiler_facts_find_occurrence(
                view, fixture.path, fixture.sha256, fixture.call_start, fixture.call_end);
            ASSERT_NOT_NULL(site);
            ASSERT_TRUE(site->page_realm);
            ASSERT_FALSE(site->target_authoritative);
            ASSERT_FALSE(site->types_authoritative);
            ASSERT_NULL(site->target_qn);
            ASSERT_STR_EQ(site->page_callee, "Target");
            for (int evidence = 0; evidence < 11; evidence++) {
                CBMFileResult result = {0};
                cbm_arena_init(&result.arena);
                memcpy(result.raw_source_sha256, evidence == 4 ? cf_zero_hash : fixture.sha256, 65);
                CBMCall call = {.callee_name = "Target", .enclosing_func_qn = "fixture.caller",
                                .site_start_byte = fixture.call_start,
                                .site_end_byte = fixture.call_end, .source_origin = CBM_SOURCE_ORIGIN_RAW};
                if (evidence != 3)
                    cbm_calls_push(&result.calls, &result.arena, call);
                CBMCall control = call;
                control.source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
                cbm_calls_push(&result.calls, &result.arena, control);
                control = call;
                control.site_start_byte = (uint32_t)(strstr(source, "}); Target();") + 4 - source);
                control.site_end_byte = control.site_start_byte + 8;
                cbm_calls_push(&result.calls, &result.arena, control);
                if (evidence == 9) {
                    control = call;
                    control.callee_name = "Other";
                    cbm_calls_push(&result.calls, &result.arena, control);
                }
                CBMResolvedCall row = {.caller_qn = call.enclosing_func_qn, .callee_qn = "Target",
                    .strategy = "lsp_unresolved", .reason = "func_not_in_registry",
                    .kind = CBM_RESOLVED_INVOCATION, .site_start_byte = call.site_start_byte,
                    .site_end_byte = call.site_end_byte, .source_origin = call.source_origin};
                CBMResolvedCall strong = row;
                strong.callee_qn = "fixture.RealName";
                strong.strategy = "lsp_import_alias";
                strong.reason = "Target";
                strong.confidence = 0.95f;
                if (evidence == 1 || evidence == 6)
                    cbm_resolvedcall_push(&result.resolved_calls, &result.arena, strong);
                if (evidence == 7)
                    row.callee_qn = "Other";
                if (evidence == 8)
                    row.caller_qn = "fixture.other";
                if (evidence == 9)
                    row.reason = "lexical_value_not_exact_callable";
                if (evidence != 2)
                    cbm_resolvedcall_push(&result.resolved_calls, &result.arena, row);
                if (evidence == 1) {
                    result.resolved_calls.items[0] = row;
                    result.resolved_calls.items[1] = strong;
                }
                if (evidence == 10) {
                    strong.site_start_byte = control.site_start_byte;
                    strong.site_end_byte = control.site_end_byte;
                    cbm_resolvedcall_push(&result.resolved_calls, &result.arena, strong);
                }
                ASSERT_TRUE(cbm_pxc_apply_compiler_facts(view, &result, evidence == 5 ? "other.cjs"
                                                                                    : fixture.path));
                ASSERT_EQ(result.calls.count, evidence == 3 ? 2 : evidence == 9 ? 4 : 3);
                ASSERT_EQ(result.calls.items[0].requires_lsp_resolution, evidence < 3 || evidence > 5);
                for (int i = 1; i < result.calls.count; i++)
                    ASSERT_FALSE(result.calls.items[i].requires_lsp_resolution);
                bool appended = evidence == 7 || evidence == 8;
                const bool host_call = evidence == 10;
                ASSERT_EQ(result.resolved_calls.count, 1 + host_call + appended);
                const CBMResolvedCall *after = &result.resolved_calls.items[0];
                ASSERT_STR_EQ(after->callee_qn, row.callee_qn);
                ASSERT_STR_EQ(after->strategy, row.strategy);
                const bool page_diagnostic = evidence <= 2 || evidence == 6 || host_call;
                ASSERT_STR_EQ(after->reason, page_diagnostic ? "dynamic_callable_target_unknown"
                                                            : row.reason);
                if (host_call) {
                    const CBMResolvedCall *exact = &result.resolved_calls.items[1];
                    ASSERT_STR_EQ(exact->callee_qn, strong.callee_qn);
                    ASSERT_STR_EQ(exact->reason, strong.reason);
                    ASSERT_TRUE(exact->confidence == strong.confidence);
                    ASSERT_TRUE(cbm_pipeline_find_lsp_resolution_in_graph(
                        &result.resolved_calls, &result.calls.items[2], false, NULL, NULL) == exact);
                }
                if (appended) {
                    const CBMResolvedCall *realm = &result.resolved_calls.items[1];
                    ASSERT_STR_EQ(realm->caller_qn, call.enclosing_func_qn);
                    ASSERT_STR_EQ(realm->callee_qn, call.callee_name);
                    ASSERT_STR_EQ(realm->reason, "dynamic_callable_target_unknown");
                }
                if (evidence == 0) {
                    char db[4096];
                    snprintf(db, sizeof(db), "%s/output.db", fixture.root);
                    cbm_pipeline_t *pipeline = cbm_pipeline_new(fixture.root, db, CBM_MODE_FULL);
                    ASSERT_NOT_NULL(pipeline);
                    cbm_pipeline_record_unresolved_calls(pipeline, NULL, fixture.path, &result,
                                                         NULL, NULL);
                    cbm_coverage_row_t *rows = NULL;
                    int count = 0;
                    cbm_pipeline_get_call_summaries(pipeline, &rows, &count);
                    ASSERT_EQ(count, 1);
                    yyjson_doc *summary = yyjson_read(rows[0].detail, strlen(rows[0].detail), 0);
                    ASSERT_NOT_NULL(summary);
                    yyjson_val *value = yyjson_doc_get_root(summary);
                    ASSERT_EQ(yyjson_get_uint(yyjson_obj_get(value, "dynamic_callable")), 1);
                    ASSERT_EQ(yyjson_get_uint(yyjson_obj_get(value, "unclassified")), 2);
                    yyjson_doc_free(summary);
                    cbm_pipeline_free(pipeline);
                }
                cbm_arena_destroy(&result.arena);
            }
            cbm_compiler_facts_release_file(facts);
        }
        cbm_compiler_facts_free(facts);
        free(json);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_ts_proof_checks_forwarded_callback_bindings) {
    const char *cases[][3] = {
        {"", "", ""},
        {"", "", "const Targe\\u0074 = alternate;"},
        {"", "", "Targe\\u0074 = alternate;"},
        {"", "const answe\\u0072 = alternate;", ""},
        {"", "answe\\u0072 = alternate;", ""},
        {"requi\\u0072e = alternate;", "", ""},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512], error[256] = {0};
        snprintf(source, sizeof(source),
                 "%sconst { /* import */ test }=require(/* module */ 'node:test');"
                 "function serve(/* slot */ answer){return async route=>{const Target=()=>0;%sanswer(/* value */ Target);};}"
                 "test('callback',/* cb */async()=>{await page.route('**/*', /* route */ serve((/* param */ Target)=>{%sTarget();}));"
                 "const unused=Missing;});", cases[i][0], cases[i][1], cases[i][2]);
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        fixture.path = fixture.input.path = "forwarding.cjs";
        fixture.input.byte_length = strlen(source);
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, fixture.path), source), 0);
        cbm_sha256_hex(source, fixture.input.byte_length, fixture.sha256);
        const char *factory = strstr(source, "function serve"), *factory_end = strstr(factory, "test('callback'");
        const char *name = strstr(factory, "Target=()"), *call = strstr(factory_end, "Target()");
        const char *scope = strstr(factory, "=>{const Target") + 2, *scope_end = strstr(scope, ";};}") + 2;
        const char *transfer = strstr(scope, "answer(/* value */ Target)"), *missing = strstr(factory_end, "Missing");
        char *snapshot = cf_fixture_json_spans(fixture.root, false, fixture.path, fixture.sha256, "ConstFunction",
                                               name - source, strchr(name, ';') - source, name - source, call - source);
        ASSERT_NOT_NULL(snapshot);
        char *lexical = test_compiler_facts_local_targets_json(snapshot, scope - source, scope_end - source,
                                                               missing - source, missing - source + 7);
        ASSERT_NOT_NULL(lexical);
        free(snapshot);
        yyjson_mut_doc *doc = cf_mutable(lexical);
        free(lexical);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "sites"), 0);
        yyjson_mut_val *forward = yyjson_mut_obj_add_obj(doc, yyjson_mut_obj_get(site, "proof"), "forwarding");
        ASSERT_NOT_NULL(forward);
        yyjson_mut_obj_add_uint(doc, forward, "factory_start", factory - source);
        yyjson_mut_obj_add_uint(doc, forward, "factory_end", factory_end - source);
        yyjson_mut_obj_add_uint(doc, forward, "transfer_start", transfer - source);
        yyjson_mut_obj_add_uint(doc, forward, "transfer_end", strchr(transfer, ')') - source + 1);
        yyjson_mut_obj_add_uint(doc, forward, "factory_slot", 0);
        yyjson_mut_obj_add_uint(doc, forward, "target_slot", 0);
        char *payload = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        ASSERT_NOT_NULL(payload);
        ASSERT_TRUE(cf_node(&fixture, "fixture.Target", name - source, name - source + 6, 0, false));
        char *json = test_compiler_facts_ts_proof_index(payload, fixture.root);
        free(payload);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph, fixture.root, error, sizeof(error));
        if (i == 0) {
            if (!facts) fprintf(stderr, "forwarded callback proof: %s\n", error);
            ASSERT_NOT_NULL(facts);
        } else {
            ASSERT_NULL(facts);
            ASSERT_TRUE(strstr(error, "invalid TypeScript local target proof") != NULL);
        }
        cbm_compiler_facts_free(facts);
        free(json);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_ts_proof_validates_const_function) {
    const struct {
        const char *source;
        const char *path;
        bool valid, module_scope;
    } cases[] = {
        {"function Outer(){const Target=()=>0; if (true) Target(); const bad=Missing;}",
         "fixture.js", true, false},
        {"function Outer(){const Target=function(){}; Target(); const bad: Missing=0;}",
         "fixture.ts", true, false},
        {"function Outer(){const Target=()=>0; Target(); const bad=Missing;}"
         " const sibling = Target => Target(1);",
         "fixture.js", true, false},
        {"function Outer(){const Target=()=>0; Target(); const bad: Missing=0;}"
         " const sibling = (Target: () => number) => Target();",
         "fixture.ts", true, false},
        {"function Outer(){const Target=()=>0; Target(); const bad=Missing;}"
         " const sibling = () => (0, eval)('Target = Other');",
         "fixture.cjs", true, false},
        {"function Outer(){const Target=()=>0; Target(); const bad: Missing=0;}"
         " const sibling = () => (0 /* zero */, /* eval */ eval) /* call */ ('');",
         "fixture.ts", true, false},
        {"function Outer(){const Target=()=>0; eval(''); Target(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; (0, eval)?.(''); Target(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; (0, 0, eval)(''); Target(); const bad: Missing=0;}",
         "fixture.ts", false, false},
        {"function Outer(){const Target=()=>0; (0, eval)<any>(''); Target(); const bad: Missing=0;}",
         "fixture.ts", false, false},
        {"function Outer(){const Target=()=>0;"
         "{const run=()=>Target(); if(true) return run();} const bad=Missing;}", "fixture.cjs", true, false},
        {"function Outer(){const Target=()=>0;"
         "const run=function(){return Target();}; run(); const bad: Missing=0;}", "fixture.ts", true, false},
        {"function Outer(){const run=()=>Target();const Target=()=>0; run(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; run(); const run=()=>Target(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; function run(){return Target();} run(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0;const run=()=>Target(); run(); page.evaluate(run); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0;const run=()=>Target(); run(); return {run}; const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0;const run=(unused=Target())=>unused; run(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0;const run=()=>Target(); const later=()=>run(); later(); const bad=Missing;}",
         "fixture.js", true, false},
        {"function Outer(){const Target=()=>0; ((async()=>{ await ((()=>Target())()); }))(); const bad=Missing;}",
         "fixture.js", true, false},
        {"function Outer(){const Target=()=>0; (()=>{const run=()=>Target(); run();})(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; const run=()=>(()=>Target())(); run(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; (async()=>{ await (()=>Target())().then(Other); })(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; page.evaluate(()=> (()=>Target())()); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; (()=>Target())?.(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; (()=>Target())`tag`; const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; ((unused=Target())=>unused)(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; ((Target)=>Target())(Other); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0;const run=()=>Target(); const later=()=>page.evaluate(run); later(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0;const run=()=>Target(); const later=(run)=>run(); later(Other); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0;const run=()=>Target(); function later(value=run()){return value;} later(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0;const run=()=>Target(); run?.(); const bad: Missing=0;}",
         "fixture.ts", false, false},
        {"function Outer(){Target(); const Target=()=>0; const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0, other=Target(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; const inner=()=>Target(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; class Box { value=Target(); } const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){let Target=()=>0; Target(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=Other; Target(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; Target=Other; Target(); const bad=Missing;}",
         "fixture.js", false, false},
        {"function Outer(){const Target=()=>0; function nested(Target){} Target(); "
         "const bad=Missing;}", "fixture.js", false, false},
        {"export{}; const Target=()=>0; Target(); const bad=Missing;",
         "fixture.js", false, true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        const char *source = cases[i].source;
        fixture.path = fixture.input.path = cases[i].path;
        fixture.input.byte_length = strlen(source);
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, fixture.path), source), 0);
        cbm_sha256_hex(source, strlen(source), fixture.sha256);
        const char *name = strstr(source, "Target=");
        const char *decl_end = strpbrk(name, ",;");
        const char *call = strstr(source, "Target()");
        const char *missing = strstr(source, "Missing");
        char *snapshot = cf_fixture_json_spans(
            fixture.root, false, fixture.path, fixture.sha256, "ConstFunction",
            (size_t)(name - source), (size_t)(decl_end - source), (size_t)(name - source),
            (size_t)(call - source));
        ASSERT_NOT_NULL(snapshot);
        const char *scope = cases[i].module_scope ? source : strchr(source, '{');
        const char *scope_end = cases[i].module_scope ? source + strlen(source)
                                                     : strrchr(source, '}') + 1;
        char *lexical = test_compiler_facts_local_targets_json(
            snapshot, (uint32_t)(scope - source), (uint32_t)(scope_end - source),
            (uint32_t)(missing - source), (uint32_t)(missing - source + 7));
        ASSERT_NOT_NULL(lexical);
        free(snapshot);
        ASSERT_TRUE(cf_node(&fixture, "fixture.Target", (uint32_t)(name - source),
                             (uint32_t)(name - source + 6), 0, false));
        char *json = test_compiler_facts_ts_proof_index(lexical, fixture.root);
        ASSERT_NOT_NULL(json);
        char error[256] = {0};
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        if (cases[i].valid) {
            if (!facts)
                fprintf(stderr, "const function proof fixture: %s\n", error);
            ASSERT_NOT_NULL(facts);
            const CBMCompilerFacts *view = NULL;
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, fixture.path, &view,
                                                       error, sizeof(error)));
            const CBMCompilerSite *site = cbm_compiler_facts_site(view, 0);
            ASSERT_NOT_NULL(site);
            ASSERT_TRUE(site->target_authoritative);
            ASSERT_FALSE(site->types_authoritative);
            ASSERT_STR_EQ(site->target_qn, "fixture.Target");
            cbm_compiler_facts_release_file(facts);
        } else {
            ASSERT_NULL(facts);
            ASSERT_TRUE(strstr(error, "invalid TypeScript local target proof") != NULL);
        }
        cbm_compiler_facts_free(facts);
        free(json);
        if (i == 0) {
            ASSERT_NULL(cf_parse_fixture(&fixture, false, lexical, error));
            char *forged = cf_test_ts_proof_index(lexical, fixture.root, "checker_context",
                                                CF_TEST_PROOF_LEGACY, false);
            ASSERT_NOT_NULL(forged);
            ASSERT_NULL(cbm_compiler_facts_parse_ts_chunk_index(
                forged, strlen(forged), fixture.root, &fixture.input, 1, fixture.graph,
                fixture.root, error, sizeof(error)));
            ASSERT_TRUE(strstr(error, "invalid TypeScript const function proof authority") != NULL);
            free(forged);
        }
        free(lexical);
        cf_fixture_free(&fixture);
    }
    PASS();
}

static bool cf_commonjs_projection(const CBMCompilerFacts *view, const char *path,
                                   const char *sha, uint32_t start, const char *logical,
                                   const char *physical) {
    CBMFileResult result = {0};
    cbm_arena_init(&result.arena);
    memcpy(result.raw_source_sha256, sha, sizeof(result.raw_source_sha256));
    CBMCall call = {.callee_name = "Target", .enclosing_func_qn = logical,
                    .site_start_byte = start, .site_end_byte = start + sizeof("Target()") - 1,
                    .source_origin = CBM_SOURCE_ORIGIN_RAW, .requires_lsp_resolution = true};
    cbm_calls_push(&result.calls, &result.arena, call);
    CBMResolvedCall row = {.caller_qn = logical, .callee_qn = "Target",
                           .strategy = "lsp_unresolved", .reason = "func_not_in_registry",
                           .kind = CBM_RESOLVED_INVOCATION, .site_start_byte = call.site_start_byte,
                           .site_end_byte = call.site_end_byte, .source_origin = CBM_SOURCE_ORIGIN_RAW};
    cbm_resolvedcall_push(&result.resolved_calls, &result.arena, row);
    const char *expected_caller = physical ? physical : logical;
    const char *expected_strategy = physical ? "lsp_compiler_static" : "lsp_unresolved";
    const char *expected_target = physical ? "fixture.reader.Target" : "Target";
    bool ok = result.calls.count == 1 && result.resolved_calls.count == 1 &&
              cbm_pxc_apply_compiler_facts(view, &result, path) &&
              result.calls.count == 1 && result.resolved_calls.count == 1 &&
              strcmp(result.calls.items[0].enclosing_func_qn, expected_caller) == 0 &&
              strcmp(result.resolved_calls.items[0].caller_qn, expected_caller) == 0 &&
              strcmp(result.resolved_calls.items[0].callee_qn, expected_target) == 0 &&
              strcmp(result.resolved_calls.items[0].strategy, expected_strategy) == 0;
    cbm_arena_destroy(&result.arena);
    return ok;
}

TEST(compiler_facts_ts_proof_checks_commonjs_const_export) {
#define CF_READER_BUILTINS                                                                          \
    "const assert = require('node:assert/strict');\n"                                                \
    "const fs = require('node:fs/promises');\n"                                                      \
    "const path = require('node:path');\n"                                                           \
    "const { test } = require('node:test');\n"
#define CF_READER_IMPORTS                                                                           \
    "const { chromium } = require('playwright');\n"                                                 \
    "const { Target } = require('./reader.cjs');\n"
#define CF_READER_VM(declaration, request)                                                           \
    CF_READER_BUILTINS declaration " = require('" request "');\n" CF_READER_IMPORTS                  \
    "test('reader', () => { Target(); });\n"
    static const char prefix[] = CF_READER_BUILTINS CF_READER_IMPORTS;
    static const char reader[] = "function Other() { return arguments.length; }\n"
                                 "const Target = () => 0;\nmodule.exports = {Target};\n";
    static const char config[] =
        "{\"node_test\":{\"isolation\":\"process\",\"files\":[\"tests/caller.test.cjs\"]}}";
    const char *caller_path = "tests/caller.test.cjs", *reader_path = "tests/reader.cjs";
    const char *config_path = ".codebase-memory.json";
    uint32_t decl = (uint32_t)(strstr(reader, "Target =") - reader);
    uint32_t init = (uint32_t)(strstr(reader, "() => 0") - reader);
    uint32_t end = init + sizeof("() => 0") - 1;
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    ASSERT_TRUE(cbm_mkdir_p(TH_PATH(fixture.root, "tests"), 0755));
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, config_path), config), 0);
    char config_hash[65];
    cbm_sha256_hex(config, sizeof(config) - 1, config_hash);
    fixture.path = reader_path;
    cbm_sha256_hex(reader, sizeof(reader) - 1, fixture.sha256);
    ASSERT_TRUE(cf_node(&fixture, "fixture.reader.Target", decl, decl + 6, 0, false));

#define CF_READER_SUBTEST(body) \
    "test('reader', async (t) => { await t.test('child', async () => { " body " }); });\n"
#define CF_READER_HELPER(body) \
    "test('reader', async () => { const open = async (ctl, q = '') => { Target(); }; " body " });\n"
#define CF_READER_MODULE(parameters, entries) \
    "async function open(" parameters ") { Target(); }\n" entries
#define CF_READER_MODULE_ENTRY(body) \
    "test('reader', async (t) => { " body " });\n"
#define CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const {p,e} = await open(t);")
#define CF_READER_DIRECT(body) \
    "test('reader', async (t) => { t.after(() => 0); " body " });\n"
#define CF_READER_LOAD "const load = async () => { Target(); }; "
#define CF_READER_LOCAL_OPEN "const open = async (input) => { Target(); }; "
#define CF_READER_NESTED_DECL "const open = async (lang, at, web, over) => { Target(); }; "
#define CF_READER_NESTED_CALL(options) "const {p,e} = await open(lang, 'url', true, " options "); "
#define CF_READER_NESTED_ENTRY(body) "await t.test(lang, async () => { " body " }); "
#define CF_READER_PANEL(extra_words)                                                               \
    CF_READER_BUILTINS                                                                             \
    "const { chromium, webkit } = require('playwright');\n"                                        \
    "const { Target } = require('./reader.cjs');\n"                                                \
    "const assets = path.resolve(__dirname, \"../assets\");\n"                                     \
    "const words = { en: 'Source' }" extra_words ";\n"                                             \
    "function controller() {}\n"                                                                   \
    "const langs = Object.keys(words);\n"                                                          \
    "for (const engine of (process.env.BROWSER ? [process.env.BROWSER] : [\"chromium\", "          \
    "\"webkit\"])) {\n"                                                                            \
    "  langs.forEach((lang) => {\n"                                                                \
    "    for (const platform of [\"MacIntel\", \"Win32\"]) {\n"                                    \
    "      const mac = platform === \"MacIntel\";\n"                                               \
    "      test(`${engine} ${lang} ${mac ? \"mac\" : \"windows\"}: the quick panel's shortcut is " \
    "recorded, refused, cleared`,\n"                                                               \
    "        async (t) => {\n"                                                                     \
    "          const browser = await (engine === \"webkit\" ? webkit.launch() : "                  \
    "chromium.launch({ channel: \"chromium\" }));\n"                                               \
    "          t.after(() => 0);\n"                                                                \
    "          const open = async (input, { web = false, width = 900 } = {}) => { Target(); };\n"  \
    "          const {page, posted, errors} = await open({key: mac ? 'meta' : 'ctrl'}, {web: "     \
    "true});\n"                                                                                    \
    "        });\n"                                                                                \
    "    }\n"                                                                                      \
    "  });\n"                                                                                      \
    "}\n"
#define CF_READER_GATEWAY_OPEN "const open = async (lang, options)"
#define CF_READER_GATEWAY(title)                                                        \
    CF_READER_DIRECT(CF_READER_GATEWAY_OPEN                                             \
                     " => { Target(); }; for (const lang of ['en', 'zh']) { "           \
                     "await t.test(" title ", async () => { "                           \
                     "const {page, errors, posts} = await open(lang, {port: '3000'}); " \
                     "}); }")
    const struct {
        const char *reason;
        bool proof, bad_binding;
        const char *error;
        const char *body;
    } cases[] = {
        {"commonjs_const_target", false, false, "invalid TypeScript CommonJS proof authority", NULL},
        {"checker_context", true, false, "invalid TypeScript CommonJS proof authority", NULL},
        {"commonjs_const_target", true, true, "invalid TypeScript CommonJS physical proof", NULL},
        {"commonjs_const_target", true, false, NULL, NULL},
        {"commonjs_const_target", true, false, NULL, CF_READER_VM("const vm", "node:vm")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_VM("const vm", "node:os")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_VM("const other", "node:vm")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_VM("let vm", "node:vm")},
        {"commonjs_const_target", true, false, NULL,
         "test('reader', async (t) => { t.after(() => 0); for (const name of ['child']) { "
         "await t.test(name, async () => { Target(); }); } });\n"},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_SUBTEST("const setup = async () => { Target(); };await setup(); "
                           "for (const n of [0]) { await setup(); }")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_SUBTEST("await setup(); const setup = async () => { Target(); };")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_SUBTEST("const setup = async () => { Target(); }; const alias = setup; await alias();")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_SUBTEST("const setup = async () => { Target(); }; await setup(); "
                           "{ const setup = other; await setup(); }")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_SUBTEST("const setup = async () => { Target(); }; await setup(); "
                           "consume(async () => { await setup(); });")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_SUBTEST("if (condition) { const setup = async () => { Target(); }; await setup(); }")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_SUBTEST("const setup = async () => { Target(); }; await setup(1);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_SUBTEST("const setup = async () => { Target(); }; condition && await setup();")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_SUBTEST("const setup = async () => { await setup(); Target(); }; await setup();")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "test('reader', async () => { const setup = async () => { Target(); }; await setup(); });\n"},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_DIRECT(CF_READER_LOAD "await load(); { await load(); }")},
        {"commonjs_const_target", true, false, NULL,
         "test('reader', async t => { t.after(() => 0); "
         CF_READER_LOAD "await load(); });"},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT("const caf\xC3\xA9 = async () => { Target(); }; await caf\xC3\xA9();")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT("await load(); " CF_READER_LOAD "await load();")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_LOAD "load(); await load();")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_LOAD "await load(0); await load();")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_LOAD "await load(); consume(load);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_LOAD "await load(); { const load = other; }")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_LOAD "await load(); use(async () => { await load(); });")},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_DIRECT(CF_READER_LOCAL_OPEN "const input = {}; const result = await open(input); "
                          "const { page, posted, errors } = await open({});")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_LOCAL_OPEN "const result = await open({ enabled: true });")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_LOCAL_OPEN "const { page: view, posted, errors } = await open({});")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_LOCAL_OPEN "const result = await open({}); consume(open);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "test('reader', async () => { " CF_READER_LOCAL_OPEN "const result = await open({}); });"},
        {"commonjs_const_target", true, false, NULL, CF_READER_PANEL("")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_PANEL(", extra = consume()")},
        {"commonjs_const_target", true, false, NULL, CF_READER_GATEWAY("lang")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_GATEWAY("'en'")},
        {"commonjs_const_target", true, false, NULL,
         "const BRIDGE = 'local';\n"
         CF_READER_DIRECT(CF_READER_NESTED_DECL "for (const lang of ['en', 'zh']) { "
                          CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{enabled: true, host: BRIDGE}")
                                                 "{ " CF_READER_NESTED_CALL("{urls: ['url']}") " }") " }")
         "test('other', async () => { const open = other; });\n"},
        {"commonjs_const_target", true, false, NULL,
         "test('reader', async t => { t.after(() => 0); "
         CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{}")) " });"},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{}")) CF_READER_NESTED_DECL)},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL "void " CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL "await t.test?.(lang, async () => { "
                          CF_READER_NESTED_CALL("{}") " });")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL "t = other; " CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{}"))
                          CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL
                          CF_READER_NESTED_ENTRY(CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{}"))))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL "consume(open); "
                          CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY("let {p,e} = await open(lang, 'url', true, {});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY("await using p = await open(lang, 'url', true, {});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY("const {p: view,e} = await open(lang, 'url', true, {});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{get url() { return 'x'; }}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{[key]: 'url'}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{...options}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{url: lookup()}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(CF_READER_NESTED_CALL("{urls: [, 'url']}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(
             "const {p,e} = await open(undefined, 'url', true, {});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(
             "const {p,e} = await open(caf\xC3\xA9, 'url', true, {});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(
             CF_READER_NESTED_CALL("{host: undefined}")))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_DIRECT(CF_READER_NESTED_DECL CF_READER_NESTED_ENTRY(
             CF_READER_NESTED_CALL("{host: caf\xC3\xA9}")))},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_HELPER("const ctl = {}; { const {page, errors} = await open(ctl); } "
                          "const {page, errors} = await open(ctl, '?tab=1'); window.open = other;")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_SUBTEST("const open = async (ctl, q = '') => { Target(); }; const {p,e} = await open(ctl);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("await open(ctl);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p,e} = await open(makeCtl());")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p,e} = await open(ctl, suffix);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p,e} = await open(...args);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p,e} = await open?.(ctl);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p: page, e} = await open(ctl);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p, ...rest} = await open(ctl);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p, e = sideEffect()} = await open(ctl);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p,e} = await open(ctl), other = 0;")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p,e} = (await open(ctl));")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("for (const {p,e} = await open(ctl); false;) {}")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_HELPER("const {p,e} = await open(ctl); invoke(async () => { const {p,e} = await open(ctl); });")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "test('reader', async () => { const {p,e} = await open(ctl); "
         "const open = async (ctl, q = '') => { Target(); }; });\n"},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "test('reader', async () => { const open = async (ctl, q = suffix) => { Target(); }; "
         "const {p,e} = await open(ctl); });\n"},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "test('reader', async (t) => { void await t.test('child', async () => { Target(); }); });\n"},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "test('reader', async (t) => { { const t = other; await t.test('child', async () => { Target(); }); } });\n"},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "test('reader', async (t) => { consume(t); await t.test('child', async () => { Target(); }); });\n"},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "test('reader', async (t) => { await t?.test('child', async () => { Target(); }); });\n"},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_MODULE("t, engine, lang, width, lead, posts",
                          "for (const engine of engines) { "
                          CF_READER_MODULE_ENTRY("const {p,e} = await open(t, engine, lang, width, undefined, posts);")
                          "}" CF_READER_MODULE_ENTRY("const bad = await open(t, engine, 'en', 900, 2, []);"))},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_MODULE("engine, lang, width, tab, posted, st, t, touch = false",
                          CF_READER_MODULE_ENTRY("const {p,e} = await open(engine, 'en', 900, 'general', [], {}, t);")
                          CF_READER_MODULE_ENTRY("const {p,e} = await open(engine, lang, width, 'general', posted, st, t, true);"))},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_MODULE("engine, width, lang, posts, featuresOff, t, name, where = '?view=masking'",
                          CF_READER_MODULE_ENTRY("const {page, errors} = await open(engine, 900, 'en', [], "
                                                 "['redact'], t, 'mask-off', '?view=settings');"))},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_MODULE("engine, lang, width, masking, model, posts, context = {}",
                          CF_READER_MODULE_ENTRY("const {browser, page, errors} = await open(engine, lang, width, "
                                                 "true, model, [], {locale: 'en-US', timezoneId: 'UTC'});")
                          CF_READER_MODULE_ENTRY("const two = await open(engine, 'en', 1100, true, "
                                                 "{supported: false, size}, []);"))},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_MODULE("engine, lang, width, posted, opts",
                          CF_READER_MODULE_ENTRY("const {browser, page, errors} = await open(engine, lang, width, posted);")
                          CF_READER_MODULE_ENTRY("const {browser, page, errors} = await open(engine, 'en', 1100, [], "
                                                 "{models: []});"))},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_MODULE("engine, lang, width, saved, redact",
                          CF_READER_MODULE_ENTRY("const {browser, page, errors} = await open(engine, 'en', 1100, [], false);"))},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_MODULE("engine, t, lang, saved, opts, width = 1100, all = []",
                          CF_READER_MODULE_ENTRY("const {page} = await open(engine, t, lang, [], "
                                                 "{provider: false, apis: 'off', searcher: 'off'}, 560, all);")
                          CF_READER_MODULE_ENTRY("const {page} = await open(engine, t, lang, [], "
                                                 "{provider: false, searcher: 'off', searchAll: true});"))},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_MODULE("engine, t, lang, saved, counts, searchCount, width",
                          CF_READER_MODULE_ENTRY("const {page, errors} = await open(engine, t, lang, saved, "
                                                 "counts, undefined, width);"))},
        {"commonjs_const_target", true, false, NULL,
         CF_READER_MODULE("t, engine, lang, width, options",
                          CF_READER_MODULE_ENTRY("const { page, errors, saved, row } = await open(t, engine, 'en', 1100, {});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE_VALID CF_READER_MODULE("t", CF_READER_MODULE_VALID)},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "const alias = open;")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "module.exports = {open};")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "open = other;")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "consume(open);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const open = other;"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t, x = make()", CF_READER_MODULE_VALID)},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t = false, x", CF_READER_MODULE_ENTRY("const out = await open(t, false);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t, a = false, b = '', c = []", CF_READER_MODULE_VALID)},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t, a = [,]", CF_READER_MODULE_VALID)},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t, a = {name: 'value'}", CF_READER_MODULE_VALID)},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t, t", CF_READER_MODULE_ENTRY("const out = await open(t, false);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("{t}", CF_READER_MODULE_VALID)},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("...t", CF_READER_MODULE_VALID)},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open?.(t);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open(...args);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open([,]);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open([0,,1]);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open([make()]);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open({[name]: 0});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open({__proto__: {}});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open({...opts});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open({get x() {return 0;}});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open({x: [0]});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open({x: 1n});"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open(make());"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t, b, c", CF_READER_MODULE_VALID)},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_ENTRY("const out = await open();"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open(t, false);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("let out = await open(t);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = open(t);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = (await open(t)).page;"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const out = await open(t), more = 0;"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const {p: page,e} = await open(t);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const {a,b,c,d,e} = await open(t);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("const {a,b,a} = await open(t);"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("for (const out = await open(t); false;) {}"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("nest(async () => { const out = await open(t); });"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "async function open(t) { class Other { field = Target(); } }\n" CF_READER_MODULE_VALID},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "class Other { async entry() { "
                          CF_READER_MODULE_VALID "} }")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "test('other', async function (t) { const out = await open(t); });")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "const route = test; route('other', async (t) => { const out = await open(t); });")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID CF_READER_MODULE_ENTRY("await t.test('nested', async () => { const out = await open(t); });"))},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "const out = open(0);")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         "async function open(t) { const out = await open(t); Target(); }\n" CF_READER_MODULE_VALID},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "Target = other;")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "require = other;")},
        {"commonjs_const_target", true, false, "invalid TypeScript CommonJS physical proof",
         CF_READER_MODULE("t", CF_READER_MODULE_VALID "eval('open');")},
    };
#undef CF_READER_SUBTEST
#undef CF_READER_HELPER
#undef CF_READER_MODULE
#undef CF_READER_MODULE_ENTRY
#undef CF_READER_MODULE_VALID
#undef CF_READER_LOCAL_OPEN
#undef CF_READER_PANEL
#undef CF_READER_GATEWAY
#undef CF_READER_VM
#undef CF_READER_IMPORTS
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        const char *body = cases[i].body ? cases[i].body : "test('reader', () => { Target(); });\n";
        char caller[2048], caller_hash[65];
        bool full_source = strncmp(body, CF_READER_BUILTINS, sizeof(CF_READER_BUILTINS) - 1) == 0;
        int bytes = snprintf(caller, sizeof(caller), "%s%s", full_source ? "" : prefix, body);
        ASSERT_TRUE(bytes > 0 && (size_t)bytes < sizeof(caller));
        const char *binding_at = strstr(caller, "Target }");
        const char *load_at = strstr(caller, "require('./reader.cjs')");
        ASSERT_NOT_NULL(binding_at);
        ASSERT_NOT_NULL(load_at);
        uint32_t binding = (uint32_t)(binding_at - caller);
        uint32_t load = (uint32_t)(load_at - caller);
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, caller_path), caller), 0);
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, reader_path), reader), 0);
        cbm_sha256_hex(caller, (size_t)bytes, caller_hash);
        const CBMCompilerInput inputs[] = {{caller_path, caller_hash, (size_t)bytes},
                                           {reader_path, fixture.sha256, sizeof(reader) - 1}};
        uint32_t call = (uint32_t)(strstr(caller, "Target()") - caller);
        bool checker = strcmp(cases[i].reason, "checker_context") == 0;
        char *snapshot = cf_fixture_json_spans(
            fixture.root, false, caller_path, caller_hash, checker ? "FunctionDeclaration" : "ConstFunction",
            decl, end, decl, call);
        ASSERT_NOT_NULL(snapshot);
        yyjson_mut_doc *doc = cf_mutable(snapshot);
        free(snapshot);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *file = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "files"));
        yyjson_mut_obj_add_str(doc, file, "path", reader_path);
        yyjson_mut_obj_add_strcpy(doc, file, "sha256", fixture.sha256);
        yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
        yyjson_mut_val *declaration = yyjson_mut_obj_get(symbol, "declaration");
        cf_set_str(doc, declaration, "path", reader_path);
        cf_set_str(doc, declaration, "sha256", fixture.sha256);
        yyjson_mut_obj_remove_key(root, "types");
        yyjson_mut_obj_add_arr(doc, root, "types");
        yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
        cf_set_uint(doc, site, "type", 0);
        if (cases[i].proof) {
            yyjson_mut_val *proof = yyjson_mut_obj_add_obj(doc, site, "proof");
            yyjson_mut_val *commonjs = yyjson_mut_obj_add_obj(doc, proof, "commonjs");
            yyjson_mut_obj_add_uint(doc, commonjs, "require_start", load);
            yyjson_mut_obj_add_uint(doc, commonjs, "require_end", load + sizeof("require('./reader.cjs')") - 1);
            yyjson_mut_obj_add_uint(doc, commonjs, "binding_start", binding + cases[i].bad_binding);
            yyjson_mut_obj_add_uint(doc, commonjs, "binding_end", binding + 6);
            yyjson_mut_obj_add_uint(doc, commonjs, "initializer_start", init);
            yyjson_mut_obj_add_uint(doc, commonjs, "initializer_end", end);
        }
        yyjson_mut_val *context = yyjson_mut_obj_get(root, "context");
        yyjson_mut_val *project = yyjson_mut_arr_get(yyjson_mut_obj_get(context, "projects"), 0);
        yyjson_mut_val *dependency = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(project, "dependencies"));
        yyjson_mut_obj_add_strcpy(doc, dependency, "path", TH_PATH(fixture.root, config_path));
        yyjson_mut_obj_add_strcpy(doc, dependency, "sha256", config_hash);
        yyjson_mut_val *runtime = yyjson_mut_obj_add_obj(doc, context, "runtime");
        yyjson_mut_obj_add_arr(doc, runtime, "exec_argv");
        yyjson_mut_obj_add_null(doc, runtime, "node_options");
        yyjson_mut_val *resolution = yyjson_mut_obj_add_obj(doc, context, "node_resolution");
        yyjson_mut_obj_add_uint(doc, resolution, "version", 1);
        yyjson_mut_val *entry = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_add_arr(doc, resolution, "observations"));
        yyjson_mut_obj_add_strcpy(doc, entry, "issuer", TH_PATH(fixture.root, caller_path));
        yyjson_mut_obj_add_str(doc, entry, "request", "./reader.cjs");
        yyjson_mut_obj_add_str(doc, entry, "method", "resolve");
        yyjson_mut_obj_add_strcpy(doc, entry, "outcome", TH_PATH(fixture.root, reader_path));
        snapshot = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        ASSERT_NOT_NULL(snapshot);
        char *json = cf_test_ts_proof_index(snapshot, fixture.root, cases[i].reason,
                                           CF_TEST_PROOF_INDEXED_PACKAGES, false);
        free(snapshot);
        ASSERT_NOT_NULL(json);
        char error[256] = {0};
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, inputs, 2, fixture.graph, fixture.root, error, sizeof(error));
        if (!!facts == !!cases[i].error)
            fprintf(stderr, "CommonJS const proof fixture %zu: %s\n%s\n", i, error, body);
        if (cases[i].error) {
            ASSERT_NULL(facts);
            ASSERT_STR_EQ(error, cases[i].error);
        } else {
            ASSERT_NOT_NULL(facts);
            const CBMCompilerFacts *view = NULL;
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, caller_path, &view, error, sizeof(error)));
            const CBMCompilerSite *resolved = cbm_compiler_facts_site(view, 0);
            ASSERT_NOT_NULL(resolved);
            ASSERT_TRUE(resolved->target_authoritative);
            ASSERT_FALSE(resolved->types_authoritative);
            ASSERT_STR_EQ(resolved->target_qn, "fixture.reader.Target");
            const char *nested_helper = strstr(caller, "const open = async (lang, at, web, over)");
            if (!nested_helper)
                nested_helper = strstr(caller, CF_READER_GATEWAY_OPEN);
            const char *logical = "fixture.caller.open";
            if (nested_helper) {
                ASSERT_STR_EQ(resolved->commonjs_caller_qn, "");
                ASSERT_TRUE(cf_commonjs_projection(view, caller_path, caller_hash, call, logical, NULL));
            } else {
                ASSERT_NULL(resolved->commonjs_caller_qn);
            }
            cbm_compiler_facts_release_file(facts);
            CBMArena arena;
            cbm_arena_init(&arena);
            const char *physical = NULL;
            if (nested_helper) {
                uint32_t start = (uint32_t)(nested_helper - caller) + sizeof("const ") - 1;
                uint32_t end = start + sizeof("open") - 1;
                physical = cbm_compiler_js_declaration_qn(&arena, logical, caller_path, "Function",
                                                          caller_hash, start, end, 0);
                ASSERT_NOT_NULL(physical);
                char properties[512];
                snprintf(properties, sizeof(properties),
                         "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
                         "\"source_sha256\":\"%s\",\"decl_ambiguous\":true}", start, end, caller_hash);
                ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "open", logical,
                                                 caller_path, 1, 1, properties) != 0);
                snprintf(properties, sizeof(properties),
                         "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
                         "\"source_sha256\":\"%s\",\"js_physical_decl\":1,\"js_logical_qn\":\"%s\"}",
                         start, end, caller_hash, logical);
                ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "open", physical,
                                                 caller_path, 1, 1, properties) != 0);
            }
            CBMCompilerFacts *reopened = cbm_compiler_facts_rebind(
                facts, fixture.root, inputs, 2, fixture.graph, error, sizeof(error));
            ASSERT_NOT_NULL(reopened);
            if (physical) {
                ASSERT_TRUE(cbm_compiler_facts_acquire_file(reopened, caller_path, &view,
                                                            error, sizeof(error)));
                resolved = cbm_compiler_facts_site(view, 0);
                ASSERT_NOT_NULL(resolved);
                ASSERT_STR_EQ(resolved->commonjs_caller_qn, physical);
                ASSERT_TRUE(cf_commonjs_projection(view, caller_path, caller_hash, call, logical, physical));
                ASSERT_TRUE(cf_commonjs_projection(view, caller_path, caller_hash, call,
                                                    "fixture.other.open", NULL));
                cbm_compiler_facts_release_file(reopened);
                cbm_compiler_facts_free(reopened);
                reopened = cbm_compiler_facts_rebind(facts, fixture.root, inputs, 2, fixture.graph,
                                                    error, sizeof(error));
                ASSERT_NOT_NULL(reopened);
            }
            cbm_arena_destroy(&arena);
            char altered[sizeof(reader)];
            memcpy(altered, reader, sizeof(reader));
            memcpy(strrchr(altered, '{') + 1, "Absent", 6);
            ASSERT_EQ(th_write_file(TH_PATH(fixture.root, reader_path), altered), 0);
            ASSERT_FALSE(cbm_compiler_facts_acquire_file(reopened, caller_path, &view, error, sizeof(error)));
            ASSERT_NULL(view);
            ASSERT_STR_EQ(error, "invalid TypeScript CommonJS physical proof");
            cbm_compiler_facts_free(reopened);
            cbm_compiler_facts_free(facts);
        }
        free(json);
    }
#undef CF_READER_BUILTINS
#undef CF_READER_GATEWAY_OPEN
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_ts_proof_validates_module_scope) {
    const char *sources[] = {
        "function Target(){} const broken: Missing=1; Target(); export{};",
        "  import './dependency'; function Target(){} const broken: Missing=1; Target()\n",
        "function Target(){} const broken: Missing=1; Target()",
        "function Target(){} const broken: Missing=1; export /* umd */ as namespace Foo; Target()",
        "export function Target(){} const broken: Missing=1; Target()",
        "function Target(){} const broken: Missing=1; export{}; Target=Other; Target()",
        "function Target(){} const broken: Missing=1; export{}; function nested(Target){Target()}",
        "function wrap(){function Target(){} const broken: Missing=1; Target()} export{};",
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(*sources); i++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_local_fixture_path(&fixture, sources[i], "fixture.ts", true));
        ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start,
                             fixture.name_end, 0, false));
        char error[256] = {0};
        CBMCompilerFacts *legacy = cf_parse_fixture(&fixture, false, fixture.json, error);
        ASSERT_NULL(legacy);
        char *json = test_compiler_facts_ts_proof_index(fixture.json, fixture.root);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        if (i < 2) {
            if (!facts)
                fprintf(stderr, "module proof fixture: %s\n", error);
            ASSERT_NOT_NULL(facts);
            const CBMCompilerFacts *view = NULL;
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, fixture.path, &view,
                                                       error, sizeof(error)));
            const CBMCompilerSite *site = cbm_compiler_facts_site(view, 0);
            ASSERT_NOT_NULL(site);
            ASSERT_TRUE(site->target_authoritative);
            ASSERT_FALSE(site->types_authoritative);
            ASSERT_STR_EQ(site->target_qn, "fixture.Target");
            cbm_compiler_facts_release_file(facts);
        } else {
            ASSERT_NULL(facts);
        }
        cbm_compiler_facts_free(facts);
        free(json);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_ts_proof_authority_keeps_diagnostics_and_registry) {
    const CFTestProofEncoding encodings[] = {
        CF_TEST_PROOF_LEGACY, CF_TEST_PROOF_LEGACY, CF_TEST_PROOF_INDEXED, CF_TEST_PROOF_INDEXED,
        CF_TEST_PROOF_INDEXED_BAD_FILE, CF_TEST_PROOF_INDEXED_DUPLICATE_SPAN,
    };
    for (size_t scenario = 0; scenario < sizeof(encodings) / sizeof(encodings[0]); scenario++) {
        bool diagnostic = (scenario & 1) != 0;
        CFFixture fixture;
        ASSERT_TRUE(diagnostic ? cf_local_fixture(&fixture,
            "function Outer(){function Target(){};Target();const broken: Missing=1;} export{};\n")
                               : cf_fixture(&fixture, false));
        ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start,
                             fixture.name_end, 0, false));
        char *json = cf_test_ts_proof_index(fixture.json, fixture.root, "lexical_target",
                                           encodings[scenario], false);
        ASSERT_NOT_NULL(json);
        char error[256] = {0};
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        if (encodings[scenario] > CF_TEST_PROOF_INDEXED) {
            ASSERT_NULL(facts);
            ASSERT_NOT_NULL(strstr(error, "invalid TypeScript ledger record"));
            free(json);
            cf_fixture_free(&fixture);
            continue;
        }
        if (!facts)
            fprintf(stderr, "proof fixture: %s\n", error);
        ASSERT_NOT_NULL(facts);
        ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
        const CBMCompilerFacts *view = NULL;
        ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, fixture.path, &view, error, sizeof(error)));
        ASSERT_NOT_NULL(view);
        const CBMCompilerSite *site = cbm_compiler_facts_site(view, 0);
        ASSERT_NOT_NULL(site);
        ASSERT_TRUE(site->proof_partial);
        ASSERT_TRUE(site->target_authoritative);
        ASSERT_TRUE(site->types_authoritative == !diagnostic);
        ASSERT_STR_EQ(site->target_qn, "fixture.Target");
        ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(cbm_compiler_facts_json(facts), "diagnostics")),
                  diagnostic);
        CBMArena arena;
        CBMTypeRegistry registry;
        cbm_arena_init(&arena);
        cbm_registry_init(&registry, &arena);
        ASSERT_TRUE(cbm_compiler_facts_merge_registry(view, &registry, NULL));
        ASSERT_EQ(registry.func_count, 0);
        ASSERT_EQ(registry.type_count, 0);
        cbm_arena_destroy(&arena);
        cbm_compiler_facts_release_file(facts);
        ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
        CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
            facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
        ASSERT_NOT_NULL(rebound);
        cbm_compiler_facts_free(rebound);
        cbm_compiler_facts_free(facts);
        free(json);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_ts_proof_accepts_positional_ledger_descriptors) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start,
                        fixture.name_end, 0, false));
    char *legacy = test_compiler_facts_ts_proof_index(fixture.json, fixture.root);
    ASSERT_NOT_NULL(legacy);
    const char *groups[] = {"types", "symbols", "sites"};
    const char *fields[] = {"offset", "byte_length", "sha256"};
    for (size_t scenario = 0; scenario < 6; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(legacy);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *ledger = yyjson_mut_obj_get(root, "ledger");
        for (size_t g = 0; g < sizeof(groups) / sizeof(*groups); g++) {
            yyjson_mut_val *descriptors = yyjson_mut_obj_get(ledger, groups[g]);
            for (size_t i = 0; i < yyjson_mut_arr_size(descriptors); i++) {
                yyjson_mut_val *old = yyjson_mut_arr_get(descriptors, i);
                yyjson_mut_val *tuple = yyjson_mut_arr(doc);
                ASSERT_NOT_NULL(tuple);
                for (size_t j = 0; j < sizeof(fields) / sizeof(*fields); j++) {
                    yyjson_mut_val *v = yyjson_mut_obj_get(old, fields[j]);
                    ASSERT_TRUE(yyjson_mut_arr_append(tuple, yyjson_mut_val_mut_copy(doc, v)));
                }
                ASSERT_NOT_NULL(yyjson_mut_arr_replace(descriptors, i, tuple));
            }
        }
        yyjson_mut_val *row = yyjson_mut_arr_get(yyjson_mut_obj_get(ledger, "sites"), 0);
        ASSERT_NOT_NULL(row);
        if (scenario == 1)
            yyjson_mut_arr_add_null(doc, row);
        if (scenario == 2)
            yyjson_mut_arr_replace(row, 0, yyjson_mut_uint(doc, 0));
        if (scenario == 3)
            yyjson_mut_arr_replace(row, 2, yyjson_mut_str(doc, cf_zero_hash));
        if (scenario == 4) {
            cf_set_str(doc, root, "profile", "file_index_v1");
            cf_set_str(doc, root, "status", "ok");
            yyjson_mut_obj_remove_key(root, "complete");
            yyjson_mut_obj_add_bool(doc, root, "complete", true);
            yyjson_mut_obj_remove_key(yyjson_mut_obj_get(root, "counts"), "observed_calls");
        }
        char *json = yyjson_mut_write(doc, 0, NULL), error[256] = {0};
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        if (scenario == 0 || scenario == 5) {
            if (!facts)
                fprintf(stderr, "positional proof fixture: %s\n", error);
            ASSERT_NOT_NULL(facts);
            if (scenario == 5) {
                FILE *output = cbm_fopen(TH_PATH(fixture.root, "facts.jsonl"), "r+b");
                ASSERT_NOT_NULL(output);
                ASSERT_EQ(fputc(' ', output), ' ');
                ASSERT_EQ(fclose(output), 0);
            }
            const CBMCompilerFacts *view = NULL;
            bool acquired = cbm_compiler_facts_acquire_file(facts, fixture.path, &view,
                                                            error, sizeof(error));
            ASSERT_EQ(acquired, scenario == 0);
            if (acquired) {
                const CBMCompilerSite *site = cbm_compiler_facts_site(view, 0);
                ASSERT_NOT_NULL(site);
                ASSERT_STR_EQ(site->target_qn, "fixture.Target");
                cbm_compiler_facts_release_file(facts);
            } else {
                ASSERT_NOT_NULL(strstr(error, "invalid TypeScript ledger record"));
            }
        } else {
            ASSERT_NULL(facts);
            ASSERT_NOT_NULL(strstr(error, scenario == 3 ? "invalid TypeScript ledger record"
                                                        : "invalid TypeScript ledger descriptor"));
        }
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
    }
    free(legacy);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_ts_proof_resolves_package_ordinals_in_envelope_order) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start,
                        fixture.name_end, 0, false));
    const CFTestProofEncoding cases[] = {CF_TEST_PROOF_INDEXED_PACKAGES,
                                        CF_TEST_PROOF_INDEXED_BAD_CALLER_PACKAGE,
                                        CF_TEST_PROOF_INDEXED_BAD_TARGET_PACKAGE};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char error[256] = {0};
        char *json = cf_test_ts_proof_index(fixture.json, fixture.root, "lexical_target", cases[i],
                                           false);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        if (i == 0) {
            if (!facts)
                fprintf(stderr, "indexed package fixture: %s\n", error);
            ASSERT_NOT_NULL(facts);
            const CBMCompilerFacts *view = NULL;
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, fixture.path, &view,
                                                       error, sizeof(error)));
            const CBMCompilerSite *site = cbm_compiler_facts_site(view, 0);
            ASSERT_NOT_NULL(site);
            ASSERT_STR_EQ(site->target_qn, "fixture.Target");
            ASSERT_STR_EQ(site->target_package, "project:fixture");
            cbm_compiler_facts_release_file(facts);
        } else {
            ASSERT_NULL(facts);
            ASSERT_NOT_NULL(strstr(error, "invalid TypeScript ledger record"));
        }
        cbm_compiler_facts_free(facts);
        free(json);
    }
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_ts_proof_accepts_indexed_coverage_in_envelope_order) {
    CFFixture fixture;
    ASSERT_TRUE(cf_local_fixture(&fixture,
        "function Outer(){function Target(){};Target();const broken: Missing=1;} export{};\n"));
    ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start,
                        fixture.name_end, 0, false));
    const char extra_source[] = "export {};\n";
    char extra_hash[65];
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, "a.ts"), extra_source), 0);
    cbm_sha256_hex(extra_source, sizeof(extra_source) - 1, extra_hash);
    const CBMCompilerInput inputs[] = {fixture.input, {"a.ts", extra_hash, sizeof(extra_source) - 1}};
    yyjson_mut_doc *snapshot = cf_mutable(fixture.json);
    ASSERT_NOT_NULL(snapshot);
    yyjson_mut_val *extra = yyjson_mut_arr_add_obj(snapshot,
        yyjson_mut_obj_get(yyjson_mut_doc_get_root(snapshot), "files"));
    ASSERT_TRUE(yyjson_mut_obj_add_str(snapshot, extra, "path", inputs[1].path));
    ASSERT_TRUE(yyjson_mut_obj_add_str(snapshot, extra, "sha256", inputs[1].sha256));
    char *source = yyjson_mut_write(snapshot, 0, NULL);
    ASSERT_NOT_NULL(source);
    char *legacy = test_compiler_facts_ts_proof_index(source, fixture.root);
    ASSERT_NOT_NULL(legacy);
    free(source);
    yyjson_mut_doc_free(snapshot);

    enum { OBJECT, INDEXED, UNMARKED, UNKNOWN_MARKER, NULL_MARKER, NON_PROOF,
           EXTRA_FIELD, WRONG_ORDINAL_TYPE, OUT_OF_RANGE, DUPLICATE_ROW,
           BAD_COUNT, BAD_CONTEXT, BAD_REASON, BAD_END, CASE_COUNT };
    for (int scenario = OBJECT; scenario < CASE_COUNT; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(legacy);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *chunks = yyjson_mut_obj_get(root, "chunks");
        /* The second file is first in the sorted chunks, but last in the envelope files. */
        ASSERT_TRUE(yyjson_mut_arr_prepend(chunks, yyjson_mut_arr_remove(chunks, 1)));
        yyjson_mut_val *coverage = yyjson_mut_obj_get(root, "coverage");
        if (scenario != OBJECT) {
            for (size_t i = 0; i < 2; i++) {
                yyjson_mut_val *row = yyjson_mut_arr_get(coverage, i);
                yyjson_mut_val *missing = yyjson_mut_obj_get(row, "unavailable");
                yyjson_mut_val *tuple = yyjson_mut_arr(doc);
                ASSERT_TRUE(yyjson_mut_arr_add_uint(doc, tuple, i));
                yyjson_mut_val *values[] = {yyjson_mut_obj_get(row, "context"),
                    yyjson_mut_obj_get(row, "observed_calls"),
                    yyjson_mut_obj_get(row, "admitted_calls"),
                    yyjson_mut_obj_get(missing, "reason"), yyjson_mut_obj_get(missing, "end")};
                for (size_t j = 0; j < sizeof(values) / sizeof(*values); j++)
                    ASSERT_TRUE(yyjson_mut_arr_append(tuple, yyjson_mut_val_mut_copy(doc, values[j])));
                ASSERT_NOT_NULL(yyjson_mut_arr_replace(coverage, i, tuple));
            }
            if (scenario == NULL_MARKER)
                ASSERT_TRUE(yyjson_mut_obj_add_null(doc, root, "coverage_encoding"));
            else if (scenario != UNMARKED)
                ASSERT_TRUE(yyjson_mut_obj_add_str(doc, root, "coverage_encoding",
                    scenario == UNKNOWN_MARKER ? "unknown" : "indexed_file_v1"));
        }
        yyjson_mut_val *row = yyjson_mut_arr_get(coverage, 0);
        switch (scenario) {
        case NON_PROOF:
            cf_set_str(doc, root, "profile", "file_index_v1");
            cf_set_str(doc, root, "status", "ok");
            yyjson_mut_obj_remove_key(root, "complete");
            ASSERT_TRUE(yyjson_mut_obj_add_bool(doc, root, "complete", true));
            ASSERT_TRUE(yyjson_mut_arr_clear(yyjson_mut_obj_get(root, "diagnostics")));
            break;
        case EXTRA_FIELD: ASSERT_TRUE(yyjson_mut_arr_add_null(doc, row)); break;
        case WRONG_ORDINAL_TYPE:
            ASSERT_NOT_NULL(yyjson_mut_arr_replace(row, 0, yyjson_mut_str(doc, "0")));
            break;
        case OUT_OF_RANGE:
            ASSERT_NOT_NULL(yyjson_mut_arr_replace(row, 0, yyjson_mut_uint(doc, 2)));
            break;
        case DUPLICATE_ROW: {
            yyjson_mut_val *empty = yyjson_mut_arr_get(coverage, 1);
            ASSERT_NOT_NULL(yyjson_mut_arr_replace(empty, 0, yyjson_mut_uint(doc, 0)));
            ASSERT_NOT_NULL(yyjson_mut_arr_replace(empty, 5, yyjson_mut_uint(doc, inputs[0].byte_length)));
            break;
        }
        case BAD_COUNT: ASSERT_NOT_NULL(yyjson_mut_arr_replace(row, 2, yyjson_mut_uint(doc, 2))); break;
        case BAD_CONTEXT:
            ASSERT_NOT_NULL(yyjson_mut_arr_replace(row, 1, yyjson_mut_str(doc, "context:foreign")));
            break;
        case BAD_REASON:
            ASSERT_NOT_NULL(yyjson_mut_arr_replace(row, 4, yyjson_mut_str(doc, "proof_not_demanded")));
            break;
        case BAD_END: ASSERT_NOT_NULL(yyjson_mut_arr_replace(row, 5, yyjson_mut_uint(doc, 0))); break;
        default: break;
        }
        char *json = yyjson_mut_write(doc, 0, NULL), error[256] = {0};
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, inputs, 2, fixture.graph, fixture.root, error, sizeof(error));
        if (scenario >= UNMARKED) {
            ASSERT_NULL(facts);
            ASSERT_NOT_NULL(strstr(error, scenario == UNKNOWN_MARKER || scenario == NULL_MARKER ||
                scenario == NON_PROOF ? "invalid TypeScript coverage encoding"
                                      : "invalid TypeScript proof coverage row"));
        } else {
            for (size_t round = 0; round < 3; round++) {
                if (!facts)
                    fprintf(stderr, "indexed coverage fixture: %s\n", error);
                ASSERT_NOT_NULL(facts);
                const CBMCompilerFacts *view = NULL;
                ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, fixture.path, &view, error, sizeof(error)));
                const CBMCompilerSite *site = cbm_compiler_facts_site(view, 0);
                ASSERT_NOT_NULL(site);
                ASSERT_TRUE(site->target_authoritative);
                ASSERT_FALSE(site->types_authoritative);
                ASSERT_STR_EQ(site->target_qn, "fixture.Target");
                cbm_compiler_facts_release_file(facts);
                ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
                if (round < 2) {
                    CBMCompilerFacts *bound = cbm_compiler_facts_rebind(
                        facts, fixture.root, inputs, 2, fixture.graph, error, sizeof(error));
                    cbm_compiler_facts_free(facts);
                    facts = bound;
                }
            }
            cbm_compiler_facts_free(facts);
        }
        free(json);
        yyjson_mut_doc_free(doc);
    }
    free(legacy);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_ts_proof_rejects_incomplete_coverage_and_false_authority) {
    CFFixture fixture;
    ASSERT_TRUE(cf_fixture(&fixture, false));
    char *json = test_compiler_facts_ts_proof_index(fixture.json, fixture.root);
    ASSERT_NOT_NULL(json);
    for (size_t scenario = 0; scenario < 13; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *coverage = yyjson_mut_obj_get(root, "coverage");
        yyjson_mut_val *row = yyjson_mut_arr_get(coverage, 0);
        yyjson_mut_val *counts = yyjson_mut_obj_get(root, "counts");
        yyjson_mut_val *cache = yyjson_mut_obj_get(root, "cache");
        if (scenario == 0)
            yyjson_mut_arr_clear(coverage);
        if (scenario == 1)
            yyjson_mut_arr_add_val(coverage, yyjson_mut_val_mut_copy(doc, row));
        if (scenario == 2)
            cf_set_uint(doc, row, "observed_calls", 2);
        if (scenario == 3)
            cf_set_uint(doc, row, "admitted_calls", 0);
        if (scenario == 4)
            cf_set_str(doc, row, "sha256", cf_zero_hash);
        if (scenario == 5)
            cf_set_uint(doc, yyjson_mut_obj_get(row, "unavailable"), "end", 0);
        if (scenario == 6)
            cf_set_uint(doc, counts, "raw_sites", 100001);
        if (scenario == 7)
            cf_set_uint(doc, counts, "observed_calls", UINT64_C(9007199254740992));
        if (scenario == 8) {
            yyjson_mut_obj_remove_key(cache, "hit");
            yyjson_mut_obj_add_bool(doc, cache, "hit", true);
        }
        if (scenario == 9)
            cf_set_str(doc, row, "context", "context:foreign");
        if (scenario == 10)
            cf_set_str(doc, root, "profile", "file_index_v1");
        if (scenario == 11) {
            yyjson_mut_val *project = yyjson_mut_arr_get(
                yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "projects"), 0);
            yyjson_mut_obj_remove_key(project, "diagnostics");
        }
        if (scenario == 12)
            cf_set_uint(doc, cache, "reused_projects", 1);
        char *mutation = yyjson_mut_write(doc, 0, NULL), error[256] = {0};
        ASSERT_NOT_NULL(mutation);
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            mutation, strlen(mutation), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        ASSERT_NULL(facts);
        ASSERT_TRUE(error[0] != '\0');
        free(mutation);
        yyjson_mut_doc_free(doc);
    }
    free(json);
    cf_fixture_free(&fixture);
    for (size_t scenario = 0; scenario < 4; scenario++) {
        ASSERT_TRUE(cf_fixture(&fixture, false));
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *site = yyjson_mut_arr_get(
            yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "sites"), 0);
        if (scenario < 2)
            cf_set_uint(doc, site, scenario ? "signature" : "type", 0);
        if (scenario == 2)
            yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, site, "arguments"), 0);
        if (scenario == 3) {
            yyjson_mut_val *callback = yyjson_mut_arr_add_obj(doc,
                yyjson_mut_obj_add_arr(doc, site, "contextual_params"));
            yyjson_mut_obj_add_uint(doc, callback, "argument", 0);
            yyjson_mut_obj_add_uint(doc, callback, "type", 0);
            yyjson_mut_obj_add_arr(doc, callback, "parameters");
        }
        char *source_json = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        json = test_compiler_facts_ts_proof_index(source_json, fixture.root);
        free(source_json);
        ASSERT_NOT_NULL(json);
        char error[256] = {0};
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        ASSERT_NULL(facts);
        ASSERT_TRUE(error[0] != '\0');
        free(json);
        cf_fixture_free(&fixture);
    }
    for (size_t scenario = 0; scenario < 7; scenario++) {
        ASSERT_TRUE(cf_local_fixture(&fixture,
            "function Outer(){function Target(){};Target();const broken: Missing=1;} export{};\n"));
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *site = yyjson_mut_arr_get(
            yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "sites"), 0);
        yyjson_mut_val *lexical = yyjson_mut_obj_get(site, "proof");
        if (scenario == 0)
            cf_set_str(doc, lexical, "name", "Forged");
        if (scenario == 1)
            cf_set_uint(doc, lexical, "scope_start", 0);
        char *source_json = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        json = test_compiler_facts_ts_proof_index(source_json, fixture.root);
        free(source_json);
        ASSERT_NOT_NULL(json);
        if (scenario >= 2) {
            /* Re-encode the ledger after proof mutations so every digest stays valid. */
            yyjson_mut_doc *payload = cf_mutable(fixture.json);
            yyjson_mut_val *original_site = yyjson_mut_arr_get(
                yyjson_mut_obj_get(yyjson_mut_doc_get_root(payload), "sites"), 0);
            if (scenario == 2)
                cf_set_uint(payload, original_site, "type", 1);
            if (scenario == 3)
                cf_set_str(payload, yyjson_mut_obj_get(original_site, "proof"), "name", "");
            if (scenario == 4)
                cf_set_uint(payload, original_site, "callee_end", fixture.call_end);
            if (scenario == 5)
                cf_set_uint(payload, yyjson_mut_obj_get(original_site, "proof"), "scope_end", 1);
            if (scenario == 6)
                cf_set_str(payload, original_site, "dispatch", "function_value");
            source_json = yyjson_mut_write(payload, 0, NULL);
            yyjson_mut_doc_free(payload);
            free(json);
            json = test_compiler_facts_ts_proof_index(source_json, fixture.root);
            free(source_json);
            ASSERT_NOT_NULL(json);
        }
        char error[256] = {0};
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        ASSERT_NULL(facts);
        ASSERT_TRUE(error[0] != '\0');
        free(json);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_ts_proof_preserves_nominal_and_callable_evidence) {
    const char *source =
        "class Box { run() {} }\ninterface Face { run(): void; }\n"
        "function Target() {}\nfunction Caller() { Target(); }\n";
    for (size_t scenario = 0; scenario < 10; scenario++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_fixture(&fixture, false));
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, fixture.path), source), 0);
        cbm_sha256_hex(source, strlen(source), fixture.sha256);
        fixture.input.byte_length = strlen(source);
        fixture.name_start = (uint32_t)(strstr(source, "Target") - source);
        fixture.name_end = fixture.name_start + 6;
        fixture.call_start = (uint32_t)(strstr(source, "Target();") - source);
        fixture.call_end = fixture.call_start + 8;
        free(fixture.json);
        fixture.json = test_compiler_facts_fixture_json(
            fixture.root, false, fixture.path, fixture.sha256);
        ASSERT_NOT_NULL(fixture.json);
        bool interface = scenario == 9;
        const char *nominal = strstr(source, interface ? "interface Face" : "class Box");
        const char *name = strstr(nominal, interface ? "Face" : "Box");
        uint32_t name_start = (uint32_t)(name - source), name_end = name_start + (interface ? 4 : 3);
        if (scenario == 8) {
            ASSERT_TRUE(cf_node(&fixture, "fixture.Target", fixture.name_start,
                                 fixture.name_end, 0, false));
        } else if (scenario != 2) {
            char properties[256];
            snprintf(properties, sizeof(properties),
                     "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
                     "\"source_sha256\":\"%s\"}", name_start, name_end, fixture.sha256);
            ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, interface ? "Interface" : "Class",
                interface ? "Face" : "Box", interface ? "fixture.Face" : "fixture.Box",
                fixture.path, 1, 1, properties) != 0);
        }
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *signature = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "types"), 0);
        yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(signature, "returns"), 2);
        yyjson_mut_val *object = cf_add_type(doc, root, scenario == 5 ? "unavailable" : "object");
        if (scenario == 5) {
            yyjson_mut_obj_add_str(doc, object, "reason", "depth_limit");
            yyjson_mut_obj_add_uint(doc, object, "start", 0);
            yyjson_mut_obj_add_uint(doc, object, "end", 0);
        } else {
            yyjson_mut_obj_add_str(doc, object, "nominal_role",
                                   scenario == 1 || scenario == 3 || scenario == 7
                                       ? "value" : "instance");
            yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
            yyjson_mut_val *declaration =
                yyjson_mut_val_mut_copy(doc, yyjson_mut_obj_get(symbol, "declaration"));
            yyjson_mut_obj_add_val(doc, object, "declaration", declaration);
            if (scenario != 8) {
                cf_set_uint(doc, declaration, "start", (uint32_t)(nominal - source));
                cf_set_uint(doc, declaration, "end", (uint32_t)(strchr(nominal, '\n') - source));
                cf_set_uint(doc, declaration, "name_start", name_start);
                cf_set_uint(doc, declaration, "name_end", name_end);
            }
            yyjson_mut_obj_add_uint(doc, object, "fields_omitted",
                                   scenario == 1 || scenario == 3 ? 0 : 1);
            yyjson_mut_val *marker = yyjson_mut_arr_add_obj(doc,
                yyjson_mut_obj_add_arr(doc, object, "unavailable"));
            yyjson_mut_obj_add_str(doc, marker, "field", "fields");
            yyjson_mut_obj_add_str(doc, marker, "reason",
                                   scenario == 6 ? "unchecked" : "proof_not_demanded");
            yyjson_mut_obj_add_str(doc, marker, "context", "context:fixture");
            yyjson_mut_obj_add_uint(doc, marker, "start", 0);
            yyjson_mut_obj_add_uint(doc, marker, "end", 0);
            if (scenario == 3 || scenario == 7 || scenario == 8) {
                yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, object, "signatures"), 3);
                yyjson_mut_val *callable = cf_add_type(doc, root, "function");
                yyjson_mut_obj_add_arr(doc, callable, "params");
                yyjson_mut_obj_add_arr(doc, callable, "returns");
            }
            if (scenario == 4)
                cf_set_str(doc, object, "nominal_role", "unverified");
        }
        char *snapshot = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        char *json = test_compiler_facts_ts_proof_index(snapshot, fixture.root);
        free(snapshot);
        ASSERT_NOT_NULL(json);
        char error[256] = {0};
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
            json, strlen(json), fixture.root, &fixture.input, 1, fixture.graph,
            fixture.root, error, sizeof(error));
        if (scenario >= 4 && scenario <= 7) {
            ASSERT_NULL(facts);
            ASSERT_TRUE(error[0] != '\0');
        } else {
            if (!facts)
                fprintf(stderr, "proof nominal fixture: %s\n", error);
            ASSERT_NOT_NULL(facts);
            const CBMCompilerFacts *view = NULL;
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(
                facts, fixture.path, &view, error, sizeof(error)));
            const CBMCompilerSite *site = cbm_compiler_facts_site(view, 0);
            ASSERT_TRUE(site->types_authoritative);
            const CBMType *result = site->signature->data.func.return_types[0];
            ASSERT_NOT_NULL(result);
            if (scenario == 0 || scenario == 9) {
                ASSERT_EQ(result->kind, CBM_TYPE_NAMED);
                ASSERT_STR_EQ(result->data.named.qualified_name,
                              interface ? "fixture.Face" : "fixture.Box");
            } else {
                ASSERT_EQ(result->kind, scenario == 3 ? CBM_TYPE_FUNC : CBM_TYPE_UNKNOWN);
            }
            cbm_compiler_facts_release_file(facts);
            ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
        }
        cbm_compiler_facts_free(facts);
        free(json);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_typescript_local_targets_preserve_diagnostics_and_rebind) {
    const char *source =
        "// \xe4\xb8\xad\xe6\x96\x87\nfunction Outer(){function Target(){};"
        "(()=>Target())();const broken: Missing=1;} export{};\n";
    CFFixture fixture;
    ASSERT_TRUE(cf_local_fixture(&fixture, source));
    char error[128];
    CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, fixture.json, error);
    ASSERT_NOT_NULL(facts);
    ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
    ASSERT_NULL(cbm_compiler_facts_site(facts, 0)->target_qn);
    ASSERT_EQ(cbm_compiler_facts_site(facts, 0)->type->kind, CBM_TYPE_UNKNOWN);
    yyjson_val *json = cbm_compiler_facts_json(facts);
    ASSERT_TRUE(yyjson_is_false(yyjson_obj_get(json, "complete")));
    ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(json, "diagnostics")), 1);
    ASSERT_TRUE(cf_node(&fixture, "fixture.Outer.Target", fixture.name_start, fixture.name_end,
                        0, false));
    CBMCompilerFacts *bound = cbm_compiler_facts_rebind(
        facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
    ASSERT_NOT_NULL(bound);
    ASSERT_STR_EQ(cbm_compiler_facts_site(bound, 0)->target_qn, "fixture.Outer.Target");
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry registry;
    cbm_registry_init(&registry, &arena);
    ASSERT_TRUE(cbm_compiler_facts_merge_registry(bound, &registry, NULL));
    ASSERT_EQ(registry.type_count, 0);
    ASSERT_EQ(registry.func_count, 0);
    cbm_arena_destroy(&arena);
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, fixture.path), "export{};\n"), 0);
    ASSERT_NULL(cbm_compiler_facts_rebind(
        bound, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error)));
    cbm_compiler_facts_free(bound);
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_local_targets_reject_false_proofs) {
    const char *source =
        "function Outer(){function Target(){};Target();const broken: Missing=1;} export{};\n";
    CFFixture fixture;
    ASSERT_TRUE(cf_local_fixture(&fixture, source));
    for (unsigned scenario = 0; scenario < 16; scenario++) {
        yyjson_mut_doc *doc = cf_mutable(fixture.json);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *sites = yyjson_mut_obj_get(root, "sites");
        yyjson_mut_val *site = yyjson_mut_arr_get(sites, 0);
        yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
        yyjson_mut_val *project = yyjson_mut_arr_get(
            yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "projects"), 0);
        yyjson_mut_val *proof = yyjson_mut_obj_get(site, "proof");
        if (scenario == 0) yyjson_mut_obj_remove_key(site, "proof");
        if (scenario == 1) cf_set_uint(doc, proof, "scope_start", 0);
        if (scenario == 2) cf_set_uint(doc, proof, "scope_end", strlen(source));
        if (scenario == 3) cf_set_str(doc, proof, "name", "Wrong");
        if (scenario == 4) yyjson_mut_obj_remove_key(site, "signature");
        if (scenario == 5) cf_set_uint(doc, site, "type", 1);
        if (scenario == 6) yyjson_mut_obj_remove_key(site, "contexts");
        if (scenario == 7) yyjson_mut_obj_remove_key(symbol, "contexts");
        if (scenario == 8)
            yyjson_mut_obj_add_bool(doc, symbol, "ambiguous", true);
        if (scenario == 9)
            cf_set_uint(doc, yyjson_mut_obj_get(root, "summary"), "diagnostic_count", 0);
        if (scenario == 10)
            yyjson_mut_arr_clear(yyjson_mut_obj_get(project, "diagnostics"));
        if (scenario == 11)
            yyjson_mut_arr_clear(yyjson_mut_obj_get(project, "analyzed_files"));
        if (scenario == 12)
            yyjson_mut_arr_add_val(yyjson_mut_obj_get(root, "symbols"),
                                   yyjson_mut_val_mut_copy(doc, symbol));
        if (scenario == 13)
            cf_set_uint(doc, yyjson_mut_obj_get(symbol, "declaration"), "start", 0);
        if (scenario == 14)
            yyjson_mut_arr_add_val(sites, yyjson_mut_val_mut_copy(doc, site));
        if (scenario == 15) {
            yyjson_mut_obj_remove_key(root, "diagnostics");
            yyjson_mut_obj_add_arr(doc, root, "diagnostics");
            yyjson_mut_arr_clear(yyjson_mut_obj_get(project, "diagnostics"));
            cf_set_uint(doc, yyjson_mut_obj_get(root, "summary"), "diagnostic_count", 0);
        }
        ASSERT_TRUE(cf_reject_mutation(&fixture, false, doc));
    }
    yyjson_mut_doc *empty = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(empty);
    yyjson_mut_arr_clear(yyjson_mut_obj_get(root, "sites"));
    yyjson_mut_arr_clear(yyjson_mut_obj_get(root, "symbols"));
    cf_set_uint(empty, yyjson_mut_obj_get(root, "summary"), "accepted_calls", 0);
    CBMCompilerFacts *facts = cf_parse_doc(&fixture, false, empty);
    ASSERT_NOT_NULL(facts);
    ASSERT_EQ(cbm_compiler_facts_count(facts), 0);
    cbm_compiler_facts_free(facts);
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_local_targets_reject_erased_and_parameter_contexts) {
    const char *sources[] = {
        "function Outer(value=(()=>{function Target(){};Target();return 1;})())"
        "{const broken: Missing=1;} export{};\n",
        "function Outer(){function Target(){};interface Hidden{[Target()]:unknown};"
        "const broken: Missing=1;} export{};\n",
        "function Outer(){function Target(){};type Hidden={[Target()]:unknown};"
        "const broken: Missing=1;} export{};\n",
        "function Outer(){function Target(){};enum Hidden{Value=Target()};"
        "const broken: Missing=1;} export{};\n",
        "abstract class Outer{abstract value=(()=>{function Target(){};Target();"
        "const broken: Missing=1;})();} export{};\n",
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(*sources); i++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_local_fixture(&fixture, sources[i]));
        if (i == 0 || i == 4) {
            yyjson_mut_doc *doc = cf_mutable(fixture.json);
            yyjson_mut_val *site = yyjson_mut_arr_get(
                yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "sites"), 0);
            yyjson_mut_val *proof = yyjson_mut_obj_get(site, "proof");
            const char *scope = strstr(sources[i], "{function Target");
            const char *end = i == 0 ? strstr(sources[i], "})())")
                                    : strstr(sources[i], "})();");
            ASSERT_NOT_NULL(scope);
            ASSERT_NOT_NULL(end);
            cf_set_uint(doc, proof, "scope_start", (uint32_t)(scope - sources[i]));
            cf_set_uint(doc, proof, "scope_end", (uint32_t)(end - sources[i] + 1));
            ASSERT_TRUE(cf_reject_mutation(&fixture, false, doc));
        } else {
            char error[128];
            ASSERT_NULL(cf_parse_fixture(&fixture, false, fixture.json, error));
        }
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_typescript_local_targets_recheck_bindings_writes_and_dynamic_scope) {
    const struct {
        const char *body, *imports;
    } rejected[] = {
        {"Target=Other;", ""},
        {"Target+=1;", ""},
        {"Target++;", ""},
        {"({value:Target}=Other);", ""},
        {"for(Target of []){};", ""},
        {"const Target=Other;", ""},
        {"const {value:Target}=Other;", ""},
        {"const [Target]=Other;", ""},
        {"try{}catch(Target){};", ""},
        {"try{}catch({value:Target}){};", ""},
        {"function nested(Target){};", ""},
        {"const nested=Target=>0;", ""},
        {"function nested(...Target){};", ""},
        {"const nested=function Target(){};", ""},
        {"class Target{};", ""},
        {"const nested=class Target{};", ""},
        {"function nested<Target>(){};", ""},
        {"interface Target{};", ""},
        {"type Target=unknown;", ""},
        {"enum Target{};", ""},
        {"namespace Target{};", ""},
        {"for(let Target of []){};", ""},
        {"for(const {value:Target} of []){};", ""},
        {"for(let [Target] of []){};", ""},
        {"const observed=eval;", ""},
        {"with({}){};", ""},
        {"\\u0054arget=Other;", ""},
        {"const \\u006cocal=1;", ""},
        {"", "import Target from 'x';"},
        {"", "import {value as Target} from 'x';"},
        {"", "import {Target} from 'x';"},
        {"", "import * as Target from 'x';"},
        {"", "import Target=require('x');"},
        {"", "import Target=Other.Space;"},
    };
    for (size_t i = 0; i < sizeof(rejected) / sizeof(*rejected); i++) {
        char source[4096], error[128];
        snprintf(source, sizeof(source),
                 "function Outer(){function Target(){};%sTarget();"
                 "const broken: Missing=1;} export{};%s\n",
                 rejected[i].body, rejected[i].imports);
        CFFixture fixture;
        ASSERT_TRUE(cf_local_fixture(&fixture, source));
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, fixture.json, error);
        bool refused = facts == NULL;
        if (!refused)
            fprintf(stderr, "local target proof unexpectedly accepted scenario %zu: %s\n", i,
                    source);
        cbm_compiler_facts_free(facts);
        cf_fixture_free(&fixture);
        ASSERT_TRUE(refused);
    }
    const char *allowed[] = {
        "function Outer(){function Target(){};const {Target:other}=Other;"
        "const value={Target:0};const message='eval';Target();"
        "const broken: Missing=1;} export{};\n",
        "function Outer(){function Target(){};Target();const broken: Missing=1;}"
        " export{};import {Target as Other} from 'x';\n",
    };
    for (size_t i = 0; i < sizeof(allowed) / sizeof(*allowed); i++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_local_fixture(&fixture, allowed[i]));
        char error[128];
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, fixture.json, error);
        ASSERT_NOT_NULL(facts);
        cbm_compiler_facts_free(facts);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_typescript_local_targets_reject_implicit_arguments) {
    const char *template =
        "function Outer(){function Target(){};function nested(){Target();}"
        "const broken: Missing=1;} export{};\n";
    const char *source =
        "function Outer(){function arguments(){};function nested(){arguments();}"
        "const broken: Missing=1;} export{};\n";
    CFFixture fixture;
    ASSERT_TRUE(cf_local_fixture(&fixture, template));
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, fixture.path), source), 0);
    cbm_sha256_hex(source, strlen(source), fixture.sha256);
    fixture.input.byte_length = strlen(source);
    yyjson_mut_doc *doc = cf_mutable(fixture.json);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *file = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "files"), 0);
    yyjson_mut_val *symbol = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "symbols"), 0);
    yyjson_mut_val *decl = yyjson_mut_obj_get(symbol, "declaration");
    yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
    yyjson_mut_val *proof = yyjson_mut_obj_get(site, "proof");
    const char *name = strstr(source, "arguments");
    const char *call = strstr(name + 1, "arguments()");
    cf_set_str(doc, file, "sha256", fixture.sha256);
    cf_set_str(doc, symbol, "name", "arguments");
    cf_set_str(doc, decl, "sha256", fixture.sha256);
    cf_set_uint(doc, decl, "start", (uint32_t)(strstr(source, "function arguments") - source));
    cf_set_uint(doc, decl, "end", (uint32_t)(strchr(name, '}') - source + 1));
    cf_set_uint(doc, decl, "name_start", (uint32_t)(name - source));
    cf_set_uint(doc, decl, "name_end", (uint32_t)(name - source + 9));
    cf_set_str(doc, site, "sha256", fixture.sha256);
    cf_set_uint(doc, site, "start", (uint32_t)(call - source));
    cf_set_uint(doc, site, "end", (uint32_t)(call - source + 11));
    cf_set_uint(doc, site, "callee_start", (uint32_t)(call - source));
    cf_set_uint(doc, site, "callee_end", (uint32_t)(call - source + 9));
    cf_set_str(doc, proof, "name", "arguments");
    cf_set_uint(doc, proof, "scope_end", (uint32_t)(strstr(source, "} export") - source + 1));
    yyjson_mut_val *diagnostics[] = {
        yyjson_mut_obj_get(root, "diagnostics"),
        yyjson_mut_obj_get(yyjson_mut_arr_get(
                               yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "projects"),
                               0),
                           "diagnostics"),
    };
    for (size_t i = 0; i < sizeof(diagnostics) / sizeof(*diagnostics); i++) {
        yyjson_mut_val *diagnostic = yyjson_mut_arr_get(diagnostics[i], 0);
        cf_set_uint(doc, diagnostic, "start", (uint32_t)(strstr(source, "Missing") - source));
        cf_set_uint(doc, diagnostic, "end", (uint32_t)(strstr(source, "Missing") - source + 7));
    }
    ASSERT_TRUE(cf_reject_mutation(&fixture, false, doc));
    cf_fixture_free(&fixture);
    PASS();
}

TEST(compiler_facts_typescript_local_targets_reject_declaration_files) {
    const char *source =
        "function Outer(){function Target(){};Target();const broken: Missing=1;} export{};\n";
    const char *paths[] = {"fixture.d.ts", "fixture.d.mts", "fixture.d.cts", "fixture.D.TS"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); i++) {
        CFFixture fixture;
        ASSERT_TRUE(cf_local_fixture(&fixture, source));
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, paths[i]), source), 0);
        fixture.path = paths[i];
        fixture.input.path = paths[i];
        char *snapshot = test_compiler_facts_fixture_json(fixture.root, false, fixture.path,
                                                          fixture.sha256);
        ASSERT_NOT_NULL(snapshot);
        free(fixture.json);
        fixture.json = test_compiler_facts_local_targets_json(
            snapshot, (uint32_t)(strchr(source, '{') - source),
            (uint32_t)(strstr(source, "} export") - source + 1),
            (uint32_t)(strstr(source, "Missing") - source),
            (uint32_t)(strstr(source, "Missing") - source + 7));
        free(snapshot);
        ASSERT_NOT_NULL(fixture.json);
        char error[128];
        CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, fixture.json, error);
        ASSERT_NULL(facts);
        cbm_compiler_facts_free(facts);
        cf_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_facts_local_targets_use_javascript_grammar_and_keep_binding_guards) {
    const char *paths[] = {"fixture.js", "fixture.mjs", "fixture.cjs"};
    const char *bodies[] = {
        "const using={};using.title=1;for(const item of using.items){};",
        "Target=Other;",
        "function nested(Target){};",
        "function nested({value:Target}){};",
        "function nested(...Target){};",
        "const nested=(Target=0)=>0;",
    };
    for (size_t p = 0; p < sizeof(paths) / sizeof(*paths); p++) {
        for (size_t b = 0; b < sizeof(bodies) / sizeof(*bodies); b++) {
            char source[2048], error[128];
            snprintf(source, sizeof(source),
                     "function Outer(){function Target(){};%sTarget();"
                     "const broken=Missing;} export{};\n",
                     bodies[b]);
            CFFixture fixture;
            ASSERT_TRUE(cf_local_fixture_path(&fixture, source, paths[p], false));
            CBMCompilerFacts *facts = cf_parse_fixture(&fixture, false, fixture.json, error);
            if (b == 0)
                ASSERT_NOT_NULL(facts);
            else
                ASSERT_NULL(facts);
            cbm_compiler_facts_free(facts);
            cf_fixture_free(&fixture);
        }
    }
    PASS();
}

TEST(compiler_facts_javascript_using_keeps_resource_declarations) {
    const char *sources[] = {
        "const using={};using.title=1;using resource=getResource();",
        "using resource=;",
        "using.title=;",
        "const using={};using .title=1;",
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(*sources); i++) {
        TSParser *parser = ts_parser_new();
        ASSERT_NOT_NULL(parser);
        ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_javascript()));
        TSTree *tree = ts_parser_parse_string(parser, NULL, sources[i],
                                             (uint32_t)strlen(sources[i]));
        ASSERT_NOT_NULL(tree);
        TSNode root = ts_tree_root_node(tree);
        ASSERT_EQ(ts_node_has_error(root), i != 0);
        if (i == 0) {
            unsigned declarations = 0;
            TSTreeCursor cursor = ts_tree_cursor_new(root);
            bool finished = false;
            while (!finished) {
                declarations += strcmp(ts_node_type(ts_tree_cursor_current_node(&cursor)),
                                       "using_declaration") == 0;
                if (ts_tree_cursor_goto_first_child(&cursor))
                    continue;
                while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
                    if (!ts_tree_cursor_goto_parent(&cursor)) {
                        finished = true;
                        break;
                    }
                }
            }
            ts_tree_cursor_delete(&cursor);
            ASSERT_EQ(declarations, 1);
        }
        ts_tree_delete(tree);
        ts_parser_delete(parser);
    }
    PASS();
}

static char *cf_ts_probe_read(const char *path, size_t *length) {
    FILE *file = cbm_fopen(path, "rb");
    if (!file)
        return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long size = ftell(file);
    if (size < 0 || size > 32 * 1024 * 1024 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    char *data = malloc((size_t)size + 1);
    bool ok = data && fread(data, 1, (size_t)size, file) == (size_t)size && !ferror(file);
    fclose(file);
    if (!ok) {
        free(data);
        return NULL;
    }
    data[size] = '\0';
    *length = (size_t)size;
    return data;
}

static yyjson_val *cf_ts_probe_named(yyjson_val *types, const char *name) {
    yyjson_val *found = NULL, *type;
    size_t index, count;
    yyjson_arr_foreach(types, index, count, type) {
        if (yyjson_equals_str(yyjson_obj_get(type, "name"), name)) {
            if (found)
                return NULL;
            found = type;
        }
    }
    return found;
}

static const CBMType *cf_ts_probe_property(const CBMType *type, const char *name) {
    type = cbm_type_resolve_alias(type);
    if (type && type->kind == CBM_TYPE_OBJECT_LIT)
        for (size_t i = 0; type->data.object_lit.prop_names &&
                           type->data.object_lit.prop_names[i]; i++)
            if (strcmp(type->data.object_lit.prop_names[i], name) == 0)
                return type->data.object_lit.prop_types[i];
    return cbm_type_unknown();
}

static int cf_ts_probe_check(CBMCompilerFacts *facts, yyjson_val *original,
                              const CBMCompilerInput inputs[2], char *const sources[2]) {
    yyjson_val *root = cbm_compiler_facts_json(facts);
    ASSERT_TRUE(yyjson_equals(root, original));
    ASSERT_EQ(cbm_compiler_facts_count(facts), yyjson_arr_size(yyjson_obj_get(root, "sites")));
    yyjson_val *types = yyjson_obj_get(root, "types");
    yyjson_val *leaf = cf_ts_probe_named(types, "Leaf");
    yyjson_val *same_a = cf_ts_probe_named(types, "SameA");
    yyjson_val *same_b = cf_ts_probe_named(types, "SameB");
    ASSERT_NOT_NULL(leaf);
    ASSERT_NOT_NULL(same_a);
    ASSERT_NOT_NULL(same_b);
    ASSERT_NULL(yyjson_obj_get(leaf, "fields_omitted"));
    uint64_t leaf_id = yyjson_get_uint(yyjson_obj_get(leaf, "id"));
    const CBMType *leaf_value =
        cf_ts_probe_property(cbm_compiler_facts_type(facts, (size_t)leaf_id), "value");
    ASSERT_EQ(leaf_value->kind, CBM_TYPE_BUILTIN);
    ASSERT_STR_EQ(leaf_value->data.builtin.name, "string");
    uint64_t same_a_id = yyjson_get_uint(yyjson_obj_get(same_a, "id"));
    uint64_t same_b_id = yyjson_get_uint(yyjson_obj_get(same_b, "id"));
    ASSERT_TRUE(same_a_id != same_b_id);
    yyjson_val *decl_a = yyjson_obj_get(same_a, "declaration");
    yyjson_val *decl_b = yyjson_obj_get(same_b, "declaration");
    ASSERT_TRUE(yyjson_is_obj(decl_a));
    ASSERT_TRUE(yyjson_is_obj(decl_b));
    ASSERT_FALSE(yyjson_equals(decl_a, decl_b));
    ASSERT_TRUE(yyjson_get_uint(yyjson_obj_get(decl_a, "name_start")) !=
                yyjson_get_uint(yyjson_obj_get(decl_b, "name_start")));
    ASSERT_TRUE(yyjson_equals(yyjson_obj_get(same_a, "fields"),
                              yyjson_obj_get(same_b, "fields")));

    const char *box_calls[] = {"box('string')", "box(123)"};
    const char *box_types[] = {"string", "number"};
    uint64_t box_returns[2] = {0};
    for (size_t i = 0; i < 2; i++) {
        const char *call = strstr(sources[0], box_calls[i]);
        ASSERT_NOT_NULL(call);
        uint32_t start = (uint32_t)(call - sources[0]);
        uint32_t end = start + (uint32_t)strlen(box_calls[i]);
        const CBMCompilerSite *site = cbm_compiler_facts_find_occurrence(
            facts, inputs[0].path, inputs[0].sha256, start, end);
        ASSERT_NOT_NULL(site);
        ASSERT_EQ(site->signature->kind, CBM_TYPE_FUNC);
        ASSERT_NOT_NULL(site->signature->data.func.return_types);
        const CBMType *value =
            cf_ts_probe_property(site->signature->data.func.return_types[0], "value");
        ASSERT_EQ(value->kind, CBM_TYPE_BUILTIN);
        ASSERT_STR_EQ(value->data.builtin.name, box_types[i]);
        yyjson_val *raw_site;
        size_t index, count;
        yyjson_arr_foreach(yyjson_obj_get(root, "sites"), index, count, raw_site) {
            if (!yyjson_equals_str(yyjson_obj_get(raw_site, "path"), inputs[0].path) ||
                yyjson_get_uint(yyjson_obj_get(raw_site, "start")) != start ||
                yyjson_get_uint(yyjson_obj_get(raw_site, "end")) != end)
                continue;
            uint64_t signature = yyjson_get_uint(yyjson_obj_get(raw_site, "signature"));
            yyjson_val *raw_type = signature ? yyjson_arr_get(types, (size_t)signature - 1) : NULL;
            box_returns[i] = yyjson_get_uint(
                yyjson_arr_get(yyjson_obj_get(raw_type, "returns"), 0));
        }
        ASSERT_TRUE(box_returns[i] != 0);
    }
    ASSERT_TRUE(box_returns[0] != box_returns[1]);

    size_t callbacks[2] = {0};
    for (size_t i = 0; i < cbm_compiler_facts_count(facts); i++) {
        const CBMCompilerSite *site = cbm_compiler_facts_site(facts, i);
        ASSERT_NOT_NULL(site);
        if (!site->contextual_param_count)
            continue;
        size_t file = strcmp(site->path, inputs[0].path) == 0 ? 0 : 1;
        ASSERT_STR_EQ(site->path, inputs[file].path);
        ASSERT_TRUE(cbm_compiler_facts_find_occurrence(
            facts, inputs[file].path, inputs[file].sha256,
            site->start_byte, site->end_byte) == site);
        ASSERT_NULL(cbm_compiler_facts_find_occurrence(
            facts, inputs[file].path, cf_zero_hash, site->start_byte, site->end_byte));
        ASSERT_EQ(site->contextual_param_count, 1);
        const CBMCompilerContextParams *parameters = &site->contextual_params[0];
        ASSERT_EQ(parameters->argument, 1);
        ASSERT_EQ(parameters->parameter_count, 1);
        ASSERT_STR_EQ(parameters->param_names[0], "value");
        ASSERT_EQ(parameters->param_types[0]->kind, CBM_TYPE_BUILTIN);
        ASSERT_STR_EQ(parameters->param_types[0]->data.builtin.name, file ? "string" : "number");
        callbacks[file]++;
    }
    ASSERT_EQ(callbacks[0], 1);
    ASSERT_EQ(callbacks[1], 1);
    printf("raw_fields=equal leaf=%llu same_a=%llu same_b=%llu "
           "box_string=%llu box_number=%llu callbacks=number,string\n",
           (unsigned long long)leaf_id, (unsigned long long)same_a_id,
           (unsigned long long)same_b_id, (unsigned long long)box_returns[0],
           (unsigned long long)box_returns[1]);
    return 0;
}

static bool cf_ts_proof_load_callers(cbm_store_t *store, cbm_gbuf_t *graph, sqlite3_stmt *rows,
                                       const char *project, const CBMCompilerInput *inputs,
                                       size_t count, size_t *loaded) {
    for (size_t i = 0; i < count; i++) {
        if (sqlite3_reset(rows) != SQLITE_OK ||
            sqlite3_bind_text(rows, 1, project, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_text(rows, 2, inputs[i].path, -1, SQLITE_STATIC) != SQLITE_OK)
            return false;
        int status;
        while ((status = sqlite3_step(rows)) == SQLITE_ROW) {
            const char *caller = (const char *)sqlite3_column_text(rows, 6);
            if (!caller)
                return false;
            if (cbm_gbuf_find_by_qn(graph, caller))
                continue;
            cbm_node_t node = {0};
            int found = cbm_store_find_node_by_qn(store, project, caller, &node);
            if (found == CBM_STORE_NOT_FOUND)
                continue;
            bool ok = found == CBM_STORE_OK &&
                cbm_gbuf_upsert_node(graph, node.label, node.name, node.qualified_name,
                    node.file_path, node.start_line, node.end_line, node.properties_json) > 0;
            cbm_node_free_fields(&node);
            if (!ok)
                return false;
            (*loaded)++;
        }
        if (status != SQLITE_DONE)
            return false;
    }
    return true;
}

/* Replay persisted occurrence carriers, not the unsaved full native intermediate state. */
static bool cf_ts_proof_project(const CBMCompilerFacts *view, cbm_gbuf_t *graph,
                                  sqlite3_stmt *rows, const char *project,
                                  const CBMCompilerInput *input, size_t file_index, bool emit,
                                  size_t *controls) {
    if (sqlite3_reset(rows) != SQLITE_OK ||
        sqlite3_bind_text(rows, 1, project, -1, SQLITE_STATIC) != SQLITE_OK ||
        sqlite3_bind_text(rows, 2, input->path, -1, SQLITE_STATIC) != SQLITE_OK)
        return false;
    size_t projected = 0;
    int status;
    while ((status = sqlite3_step(rows)) == SQLITE_ROW) {
        const char *text[7];
        for (size_t i = 0; i < 7; i++) {
            text[i] = (const char *)sqlite3_column_text(rows, (int)i + 5);
            if (!text[i])
                return false;
        }
        if (strcmp(text[6], input->sha256) != 0)
            return false;
        uint32_t start = (uint32_t)sqlite3_column_int64(rows, 1);
        uint32_t end = (uint32_t)sqlite3_column_int64(rows, 2);
        int origin = sqlite3_column_int(rows, 3);
        bool reference = sqlite3_column_int(rows, 4) != 0;
        const CBMCompilerSite *site = !reference && origin == CBM_SOURCE_ORIGIN_RAW
            ? cbm_compiler_facts_find_occurrence(view, input->path, input->sha256, start, end)
            : NULL;
        bool realm = site && site->page_realm;
        CBMFileResult result = {0};
        cbm_arena_init(&result.arena);
        memcpy(result.raw_source_sha256, input->sha256, 65);
        CBMCall call = {.callee_name = text[0], .enclosing_func_qn = text[1],
                        .site_start_byte = start, .site_end_byte = end, .source_origin = origin};
        CBMResolvedCall native = {
            .caller_qn = text[1], .callee_qn = text[3][0] ? text[3] : text[0],
            .strategy = text[5], .confidence = strcmp(text[2], "internal_resolved") == 0 ? 1 : 0,
            .reason = text[4], .kind = reference ? CBM_RESOLVED_CALL_REFERENCE : CBM_RESOLVED_INVOCATION,
            .site_start_byte = start, .site_end_byte = end, .source_origin = origin};
        if (!reference)
            cbm_calls_push(&result.calls, &result.arena, call);
        /* A replayed graph_calls row is the old fallback result, not a native
         * LSP target. Let the page proof operate on the original RAW carrier. */
        bool has_native = reference || (text[5][0] &&
                                        !(realm && strcmp(text[5], "graph_calls") == 0));
        if (has_native)
            cbm_resolvedcall_push(&result.resolved_calls, &result.arena, native);
        int native_count = result.resolved_calls.count;
        bool ok = result.calls.count == (reference ? 0 : 1) &&
                  native_count == (has_native ? 1 : 0) &&
                  cbm_pxc_apply_compiler_facts(view, &result, input->path);
        if (ok && (!site || (!site->target_authoritative && !realm))) {
            const CBMCall *after = reference ? NULL : &result.calls.items[0];
            const CBMResolvedCall *retained = native_count ? &result.resolved_calls.items[0] : NULL;
            ok = result.calls.count == (reference ? 0 : 1) &&
                 result.resolved_calls.count == native_count &&
                 (reference || (result.calls.count == 1 &&
                                after->callee_name == call.callee_name &&
                                after->enclosing_func_qn == call.enclosing_func_qn &&
                                after->site_start_byte == start && after->site_end_byte == end &&
                                after->source_origin == origin && !after->requires_lsp_resolution)) &&
                 (!native_count || (retained->caller_qn == native.caller_qn &&
                    retained->callee_qn == native.callee_qn && retained->strategy == native.strategy &&
                    retained->reason == native.reason && retained->confidence == native.confidence &&
                    retained->kind == native.kind && retained->source_origin == native.source_origin &&
                    retained->site_start_byte == start && retained->site_end_byte == end));
            if (ok)
                (*controls)++;
        } else if (ok) {
            bool exact = site->target_qn != NULL;
            const CBMResolvedCall *row = result.resolved_calls.count == 1
                ? &result.resolved_calls.items[0] : NULL;
            ok = result.calls.count == 1 && result.calls.items[0].requires_lsp_resolution &&
                 row && row->kind == CBM_RESOLVED_INVOCATION &&
                 row->source_origin == CBM_SOURCE_ORIGIN_RAW &&
                 row->site_start_byte == start && row->site_end_byte == end &&
                 strcmp(row->caller_qn, text[1]) == 0 &&
                 strcmp(row->callee_qn, exact ? site->target_qn : text[0]) == 0 &&
                 strcmp(row->strategy, exact ? "lsp_compiler_static" : "lsp_unresolved") == 0 &&
                 row->confidence == (exact ? 1.0f : 0.0f) &&
                 strcmp(row->reason, exact ? text[0] : realm ? "dynamic_callable_target_unknown" :
                        site->reason ? site->reason : "compiler_target_unknown") == 0;
            const CBMResolvedCall *joined = ok ? cbm_pipeline_find_lsp_resolution_in_graph(
                &result.resolved_calls, &result.calls.items[0], false, graph, project) : NULL;
            const cbm_gbuf_node_t *target = joined ? cbm_pipeline_lsp_target_node_strict(
                graph, project, joined->callee_qn, false) : NULL;
            ok = ok && (exact ? joined && target &&
                        strcmp(target->qualified_name, site->target_qn) == 0 : !joined);
            if (ok && emit) {
                yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *array = doc ? yyjson_mut_arr(doc) : NULL;
                if (array) {
                    yyjson_mut_doc_set_root(doc, array);
                    yyjson_mut_arr_add_uint(doc, array, file_index);
                    yyjson_mut_arr_add_uint(doc, array, (uint64_t)sqlite3_column_int64(rows, 0));
                    yyjson_mut_arr_add_uint(doc, array, start);
                    yyjson_mut_arr_add_uint(doc, array, end);
                    if (exact)
                        yyjson_mut_arr_add_str(doc, array, row->callee_qn);
                    else
                        yyjson_mut_arr_add_null(doc, array);
                    yyjson_mut_arr_add_str(doc, array, row->reason);
                    yyjson_mut_arr_add_bool(doc, array, target != NULL);
                    yyjson_mut_arr_add_bool(doc, array,
                        cbm_gbuf_find_by_qn(graph, row->caller_qn) != NULL);
                }
                char *line = array ? yyjson_mut_write(doc, 0, NULL) : NULL;
                ok = line && puts(line) >= 0;
                free(line);
                yyjson_mut_doc_free(doc);
            }
        }
        if (ok && site)
            projected++;
        cbm_arena_destroy(&result.arena);
        if (!ok) {
            fprintf(stderr, "projection_file=%s site_index=%lld span=%u:%u\n",
                    input->path, (long long)sqlite3_column_int64(rows, 0), start, end);
            return false;
        }
    }
    return status == SQLITE_DONE && projected == cbm_compiler_facts_count(view);
}

static int cf_ts_proof_probe(int argc, char **argv) {
    if (argc != 6 && argc != 7)
        return 64;
    size_t length = 0, count = 0, checked = 0, loaded = 0, controls = 0;
    char *json = cf_ts_probe_read(argv[4], &length);
    yyjson_doc *doc = json ? yyjson_read(json, length, 0) : NULL;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *files = yyjson_obj_get(root, "files");
    CBMCompilerInput *inputs = NULL;
    char (*hashes)[65] = NULL, error[256] = {0};
    CBMCompilerFacts *facts = NULL;
    cbm_gbuf_t *graph = NULL;
    cbm_store_t *store = NULL;
    sqlite3_stmt *rows = NULL;
    char *project = NULL;
    const char *stage = "proof_manifest";
    bool ok = false;
    if (!yyjson_is_arr(files) || !(count = yyjson_arr_size(files)) || count > 65536)
        goto done;
    inputs = calloc(count, sizeof(*inputs));
    hashes = calloc(count, sizeof(*hashes));
    if (!inputs || !hashes)
        goto done;
    for (size_t i = 0; i < count; i++) {
        inputs[i].path = yyjson_get_str(yyjson_obj_get(yyjson_arr_get(files, i), "path"));
        char path[4096];
        int n = snprintf(path, sizeof(path), "%s/%s", argv[3],
                          inputs[i].path ? inputs[i].path : "");
        size_t bytes = 0;
        char *source = n > 0 && (size_t)n < sizeof(path) ? cf_ts_probe_read(path, &bytes) : NULL;
        if (!source)
            goto done;
        cbm_sha256_hex(source, bytes, hashes[i]);
        inputs[i].sha256 = hashes[i];
        inputs[i].byte_length = bytes;
        free(source);
    }
    graph = cbm_gbuf_new("ts-proof-probe", argv[3]);
    if (argc == 7) {
        stage = "proof_baseline";
        if (!graph || !test_compiler_load_baseline(graph, argv[6], argv[3], inputs, count,
                                                    &loaded, &project, error, sizeof(error)))
            goto done;
        store = cbm_store_open_path_query(argv[6]);
        const char *sql =
            "SELECT s.site_index,s.start_byte,s.end_byte,s.origin,s.is_reference,"
            "s.leaf,s.caller_qn,s.category,s.target_qn,s.reason,s.strategy,f.source_hash "
            "FROM call_sites s JOIN call_site_files f USING(project,rel_path) "
            "WHERE s.project=?1 AND s.rel_path=?2 ORDER BY s.site_index";
        if (!store || sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &rows, NULL) != SQLITE_OK)
            goto done;
        /* Module QNs can be carried by a non-language file (for example a CSS sibling). */
        if (!cf_ts_proof_load_callers(store, graph, rows, project, inputs, count, &loaded))
            goto done;
    }
    stage = "proof_parse";
    facts = graph ? cbm_compiler_facts_parse_ts_chunk_index(
        json, length, argv[3], inputs, count, graph, argv[5], error, sizeof(error)) : NULL;
    if (!facts)
        goto done;
    for (size_t round = 0; round < 2; round++) {
        checked = 0;
        stage = round ? "proof_rebind_views" : "proof_views";
        for (size_t i = 0; i < count; i++) {
            const CBMCompilerFacts *view = NULL;
            if (!cbm_compiler_facts_acquire_file(facts, inputs[i].path, &view, error, sizeof(error)))
                goto done;
            yyjson_val *sites = yyjson_obj_get(cbm_compiler_facts_json(view), "sites");
            yyjson_val *types = yyjson_obj_get(cbm_compiler_facts_json(view), "types");
            for (size_t t = 0; t < yyjson_arr_size(types); t++) {
                yyjson_val *row = yyjson_arr_get(types, t);
                const char *kind = yyjson_get_str(yyjson_obj_get(row, "kind"));
                if (kind && strcmp(kind, "object") == 0 &&
                    yyjson_arr_size(yyjson_obj_get(row, "unavailable"))) {
                    const CBMType *projected = cbm_compiler_facts_type(view, t + 1);
                    if (!projected || projected->kind == CBM_TYPE_OBJECT_LIT ||
                        (yyjson_get_uint(yyjson_obj_get(row, "fields_omitted")) &&
                         projected->kind != CBM_TYPE_UNKNOWN))
                        goto done;
                }
            }
            size_t sites_count = cbm_compiler_facts_count(view);
            if (sites_count != yyjson_arr_size(sites))
                goto done;
            for (size_t s = 0; s < sites_count; s++) {
                const CBMCompilerSite *site = cbm_compiler_facts_site(view, s);
                yyjson_val *original = NULL;
                for (size_t j = 0; j < yyjson_arr_size(sites); j++) {
                    yyjson_val *candidate = yyjson_arr_get(sites, j);
                    if (site && site->start_byte ==
                                    yyjson_get_uint(yyjson_obj_get(candidate, "start")) &&
                        site->end_byte == yyjson_get_uint(yyjson_obj_get(candidate, "end")))
                        original = candidate;
                }
                yyjson_val *proof = yyjson_obj_get(original, "proof");
                const char *target = yyjson_get_str(yyjson_obj_get(
                    yyjson_obj_get(proof, "target"), "status"));
                const char *types = yyjson_get_str(yyjson_obj_get(
                    yyjson_obj_get(proof, "types"), "status"));
                if (!site || !original || !target || !types || !site->proof_partial ||
                    site->target_authoritative != (strcmp(target, "available") == 0) ||
                    site->types_authoritative != (strcmp(types, "available") == 0) ||
                    site->page_realm != (yyjson_obj_get(proof, "page_realm") != NULL) ||
                    (site->page_realm && !site->page_callee))
                    goto done;
                checked++;
            }
            CBMArena arena;
            CBMTypeRegistry registry;
            cbm_arena_init(&arena);
            cbm_registry_init(&registry, &arena);
            bool no_registry = cbm_compiler_facts_merge_registry(view, &registry, NULL) &&
                               registry.func_count == 0 && registry.type_count == 0;
            cbm_arena_destroy(&arena);
            if (!no_registry)
                goto done;
            if (rows) {
                stage = "proof_native_projection";
                if (!cf_ts_proof_project(view, graph, rows, project, &inputs[i], i, !round,
                                            &controls))
                    goto done;
            }
            cbm_compiler_facts_release_file(facts);
        }
        if (checked != cbm_compiler_facts_count(facts) ||
            !cbm_compiler_facts_finish_files(facts, error, sizeof(error)))
            goto done;
        if (!round) {
            stage = "proof_rebind";
            CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
                facts, argv[3], inputs, count, graph, error, sizeof(error));
            if (!rebound)
                goto done;
            cbm_compiler_facts_free(facts);
            facts = rebound;
        }
    }
    ok = cbm_gbuf_node_count(graph) == loaded && cbm_gbuf_edge_count(graph) == 0;
    if (ok && rows)
        printf("proof_projection=accepted files=%zu sites=%zu loaded_nodes=%zu "
               "control_replays=%zu rounds=2 database_written=false edges_emitted=false\n",
               count, checked, loaded, controls);
    else if (ok)
        printf("proof_index_native=accepted files=%zu sites=%zu "
               "authority=checked registry=unchanged finish=checked rebind=checked\n", count, checked);
done:
    if (!ok)
        fprintf(stderr, "stage=%s failure=%s\n", stage, error[0] ? error : "manifest or proof check");
    cbm_compiler_facts_free(facts);
    cbm_gbuf_free(graph);
    sqlite3_finalize(rows);
    cbm_store_close(store);
    free(project);
    yyjson_doc_free(doc);
    free(inputs);
    free(hashes);
    free(json);
    return ok ? 0 : 73;
}

/* Private development role: consumes an existing production payload; never runs a helper. */
int cbm_test_ts_type_rows_probe(int argc, char **argv) {
    if (argc > 2 && strcmp(argv[2], "proof") == 0)
        return cf_ts_proof_probe(argc, argv);
    if (argc != 4)
        return 64;
    char *json = NULL, *sources[2] = {NULL, NULL};
    char hashes[2][65], error[256] = {0};
    size_t length = 0;
    yyjson_doc *original = NULL;
    cbm_gbuf_t *graph = NULL;
    CBMCompilerFacts *facts = NULL;
    CBMCompilerInput inputs[2] = {{.path = "a.ts"}, {.path = "b.ts"}};
    const char *stage = "read";
    bool ok = false;
    json = cf_ts_probe_read(argv[3], &length);
    original = json ? yyjson_read(json, length, 0) : NULL;
    if (!original)
        goto done;
    for (size_t i = 0; i < 2; i++) {
        char path[4096];
        int n = snprintf(path, sizeof(path), "%s/%s", argv[2], inputs[i].path);
        size_t source_length = 0;
        if (n < 0 || (size_t)n >= sizeof(path))
            goto done;
        sources[i] = cf_ts_probe_read(path, &source_length);
        if (!sources[i])
            goto done;
        cbm_sha256_hex(sources[i], source_length, hashes[i]);
        inputs[i].sha256 = hashes[i];
        inputs[i].byte_length = source_length;
        printf("input=%s bytes=%zu sha256=%s\n", inputs[i].path, source_length, hashes[i]);
    }
    graph = cbm_gbuf_new("ts-type-rows-probe", argv[2]);
    if (!graph)
        goto done;
    stage = "native_parse";
    facts = cbm_compiler_facts_parse(json, length, argv[2], "typescript",
                                      inputs, 2, graph, error, sizeof(error));
    if (!facts)
        goto done;
    stage = "field_checks";
    if (cf_ts_probe_check(facts, yyjson_doc_get_root(original), inputs, sources))
        goto done;
    stage = "rejection_checks";
    for (int scenario = 0; scenario < 3; scenario++) {
        CBMCompilerInput changed[2] = {inputs[0], inputs[1]};
        yyjson_mut_doc *copy = NULL;
        char *mutation = NULL;
        const char *payload = json;
        size_t payload_length = length;
        if (!scenario) {
            changed[0].sha256 = cf_zero_hash;
        } else {
            copy = yyjson_doc_mut_copy(original, NULL);
            if (!copy)
                goto done;
            yyjson_mut_val *root = yyjson_mut_doc_get_root(copy);
            if (scenario == 1) {
                yyjson_mut_obj_remove_key(root, "complete");
                yyjson_mut_obj_add_bool(copy, root, "complete", false);
            } else {
                yyjson_mut_obj_remove_key(root, "diagnostics");
                yyjson_mut_arr_add_str(copy, yyjson_mut_obj_add_arr(copy, root, "diagnostics"),
                                       "probe diagnostic");
            }
            mutation = yyjson_mut_write(copy, 0, &payload_length);
            yyjson_mut_doc_free(copy);
            if (!mutation)
                goto done;
            payload = mutation;
        }
        CBMCompilerFacts *rejected = cbm_compiler_facts_parse(
            payload, payload_length, argv[2], "typescript",
            changed, 2, graph, error, sizeof(error));
        free(mutation);
        bool refused = !rejected && error[0] && cbm_gbuf_node_count(graph) == 0 &&
            cbm_gbuf_edge_count(graph) == 0 &&
            yyjson_equals(cbm_compiler_facts_json(facts), yyjson_doc_get_root(original));
        cbm_compiler_facts_free(rejected);
        if (!refused)
            goto done;
    }
    puts("native_parse=accepted rejected=bad_hash,incomplete,diagnostic "
         "published_nodes=0 published_edges=0");
    puts("complete=true target_code_executed=false database_written=false "
         "callback_edge_inference_verified=false");
    ok = true;
done:
    if (!ok)
        fprintf(stderr, "stage=%s failure=%s\n", stage,
                error[0] ? error : "input, allocation or field check failed");
    cbm_compiler_facts_free(facts);
    cbm_gbuf_free(graph);
    yyjson_doc_free(original);
    free(json);
    free(sources[0]);
    free(sources[1]);
    return ok ? 0 : 73;
}

SUITE(compiler_facts) {
    RUN_TEST(compiler_facts_ts_page_realm_marks_only_exact_raw_carriers);
    RUN_TEST(compiler_facts_ts_proof_validates_module_scope);
    RUN_TEST(compiler_facts_ts_proof_validates_const_function);
    RUN_TEST(compiler_facts_ts_proof_checks_commonjs_const_export);
    RUN_TEST(compiler_facts_ts_proof_checks_forwarded_callback_bindings);
    RUN_TEST(compiler_facts_ts_proof_authority_keeps_diagnostics_and_registry);
    RUN_TEST(compiler_facts_ts_proof_accepts_positional_ledger_descriptors);
    RUN_TEST(compiler_facts_ts_proof_resolves_package_ordinals_in_envelope_order);
    RUN_TEST(compiler_facts_ts_proof_accepts_indexed_coverage_in_envelope_order);
    RUN_TEST(compiler_facts_ts_proof_rejects_incomplete_coverage_and_false_authority);
    RUN_TEST(compiler_facts_ts_proof_preserves_nominal_and_callable_evidence);
    RUN_TEST(compiler_facts_typescript_local_targets_preserve_diagnostics_and_rebind);
    RUN_TEST(compiler_facts_typescript_local_targets_reject_false_proofs);
    RUN_TEST(compiler_facts_typescript_local_targets_reject_erased_and_parameter_contexts);
    RUN_TEST(compiler_facts_typescript_local_targets_recheck_bindings_writes_and_dynamic_scope);
    RUN_TEST(compiler_facts_typescript_local_targets_reject_implicit_arguments);
    RUN_TEST(compiler_facts_typescript_local_targets_reject_declaration_files);
    RUN_TEST(compiler_facts_local_targets_use_javascript_grammar_and_keep_binding_guards);
    RUN_TEST(compiler_facts_javascript_using_keeps_resource_declarations);
    RUN_TEST(compiler_facts_cgo_native_header_binding);
    RUN_TEST(compiler_facts_go_unselected_requires_complete_exact_input);
    RUN_TEST(compiler_facts_package_index_local_ids_and_lifetime);
    RUN_TEST(compiler_facts_package_index_missing_and_conflicting_variants);
    RUN_TEST(compiler_facts_package_index_alias_collision_is_order_independent);
    RUN_TEST(compiler_facts_package_index_partial_file_authority);
    RUN_TEST(compiler_facts_package_index_aggregate_projection_budget);
    RUN_TEST(compiler_facts_package_index_rejects_untrusted_fragments_and_coverage);
    RUN_TEST(compiler_facts_exact_go_and_typescript);
    RUN_TEST(compiler_facts_declaration_identity_is_unique_and_raw);
    RUN_TEST(compiler_facts_typescript_physical_declaration_matches_exact_anchor);
    RUN_TEST(compiler_facts_typescript_discovery_is_rechecked_before_projection_and_rebind);
    RUN_TEST(compiler_facts_typescript_helper_digest_requires_all_files);
    RUN_TEST(compiler_facts_typescript_dependencies_are_rechecked_before_projection_and_rebind);
    RUN_TEST(compiler_facts_typescript_resolution_observations_are_rechecked_before_projection_and_rebind);
    RUN_TEST(compiler_facts_typescript_environment_observations_are_rechecked);
    RUN_TEST(compiler_facts_typescript_environment_presence_is_rechecked);
    RUN_TEST(compiler_facts_typescript_alias_observations_reject_retargeting);
    RUN_TEST(compiler_facts_typescript_resolution_observations_accept_fallbacks_roots_and_unicode_sets);
    RUN_TEST(compiler_facts_typescript_resolution_observations_reject_malformed_evidence);
    RUN_TEST(compiler_facts_typescript_resolution_observation_counts_are_bounded);
    RUN_TEST(compiler_facts_typescript_readable_observations_share_source_budget);
    RUN_TEST(compiler_facts_typescript_dependencies_reject_invalid_evidence);
    RUN_TEST(compiler_facts_typescript_dependency_bytes_share_source_budget);
    RUN_TEST(compiler_facts_typescript_discovery_rejects_malformed_observations);
    RUN_TEST(compiler_facts_reject_invalid_snapshot_and_paths);
    RUN_TEST(compiler_facts_retains_bounded_degradation_reason);
    RUN_TEST(compiler_facts_go_package_membership_is_manifest_bound);
    RUN_TEST(compiler_facts_dynamic_and_external_never_join);
    RUN_TEST(compiler_facts_contextual_type_references);
    RUN_TEST(compiler_facts_external_method_receiver_identity);
    RUN_TEST(compiler_facts_variant_conflicts_and_strict_find);
    RUN_TEST(compiler_facts_whole_and_callee_collision_is_not_unique);
    RUN_TEST(compiler_facts_cycle_views_ignore_type_and_query_order);
    RUN_TEST(compiler_facts_depth_views_ignore_type_and_query_order);
    RUN_TEST(compiler_facts_shared_dag_views_stay_within_projection_budget);
    RUN_TEST(compiler_facts_projects_unknown_unions_and_contexts_without_narrowing);
    RUN_TEST(compiler_facts_retains_nested_union_members);
    RUN_TEST(compiler_facts_compares_variant_shapes_and_external_alias_underlying);
    RUN_TEST(compiler_facts_go_origin_projects_generic_identity_and_preserves_native_registry);
    RUN_TEST(compiler_facts_go_method_preserves_renamed_receiver_parameters);
    RUN_TEST(compiler_facts_ts_declared_instance_does_not_merge_static_fields);
    RUN_TEST(compiler_facts_ts_merged_value_and_type_use_distinct_declaration_bindings);
    RUN_TEST(compiler_facts_function_object_signature_merges_slots_without_mutating_base);
    RUN_TEST(compiler_facts_registry_owns_retained_facts_after_release);
    RUN_TEST(compiler_facts_type_identity_gaps_and_context_conflicts_skip_registry);
    RUN_TEST(compiler_facts_rejects_type_origin_and_declared_type_misuse);
}
