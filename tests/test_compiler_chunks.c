#include "test_framework.h"
#include "test_helpers.h"
#include "foundation/mem.h"
#include "foundation/mem_core.h"
#include "foundation/sha256.h"
#include "pipeline/compiler_facts.h"
#include "store/store.h"

#include <zlib.h>

extern char *test_compiler_facts_fixture_json(const char *, bool, const char *, const char *);
extern char *test_compiler_facts_package_index(const char *, const char *);

static yyjson_mut_doc *chunk_mutable(const char *json) {
    yyjson_doc *read = yyjson_read(json, strlen(json), 0);
    yyjson_mut_doc *doc = read ? yyjson_doc_mut_copy(read, NULL) : NULL;
    yyjson_doc_free(read);
    return doc;
}

static void chunk_string(yyjson_mut_doc *doc, yyjson_mut_val *value, const char *key,
                           const char *text) {
    yyjson_mut_obj_remove_key(value, key);
    yyjson_mut_obj_add_strcpy(doc, value, key, text);
}

static void chunk_uint(yyjson_mut_doc *doc, yyjson_mut_val *value, const char *key, uint64_t n) {
    yyjson_mut_obj_remove_key(value, key);
    yyjson_mut_obj_add_uint(doc, value, key, n);
}

static char *chunk_read(const char *path, size_t *length) {
    FILE *file = cbm_fopen(path, "rb");
    if (!file)
        return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long n = ftell(file);
    if (n < 0 || n > 32 * 1024 * 1024 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    char *data = malloc((size_t)n + 1);
    bool ok = data && fread(data, 1, (size_t)n, file) == (size_t)n && !ferror(file);
    fclose(file);
    if (!ok) {
        free(data);
        return NULL;
    }
    data[n] = '\0';
    *length = (size_t)n;
    return data;
}

typedef struct {
    const char *path;
    size_t order;
} ChunkProbeFile;

static int chunk_probe_compare(const void *left, const void *right) {
    const ChunkProbeFile *a = left, *b = right;
    if (a->order != b->order)
        return a->order < b->order ? -1 : 1;
    return strcmp(a->path, b->path);
}

bool test_compiler_load_baseline(cbm_gbuf_t *graph, const char *database, const char *root,
                                  const CBMCompilerInput *inputs, size_t count, size_t *loaded,
                                  char **project, char *error, size_t error_size) {
    cbm_store_t *store = cbm_store_open_path_query(database);
    cbm_project_t *projects = NULL;
    int project_count = 0, selected = -1;
    char canonical[4096], candidate[4096];
    bool ok = store && cbm_canonical_path(root, canonical, sizeof(canonical)) &&
              cbm_store_list_projects(store, &projects, &project_count) == CBM_STORE_OK;
    if (ok) {
        cbm_normalize_path_sep(canonical);
        for (int i = 0; i < project_count; i++) {
            const char *path = projects[i].root_path;
            if (!path || !path[0] || !cbm_canonical_path(path, candidate, sizeof(candidate)))
                continue;
            cbm_normalize_path_sep(candidate);
            if (strcmp(canonical, candidate) == 0) {
                if (selected != -1) {
                    ok = false;
                    break;
                }
                selected = i;
            }
        }
    }
    ok = ok && selected != -1;
    if (!ok)
        snprintf(error, error_size, "read-only baseline has no unique canonical-root project");
    for (size_t i = 0; ok && i < count; i++) {
        cbm_node_t *nodes = NULL;
        int node_count = 0;
        ok = cbm_store_find_nodes_by_file(store, projects[selected].name, inputs[i].path,
                                           &nodes, &node_count) == CBM_STORE_OK;
        if (!ok)
            snprintf(error, error_size, "read-only baseline lookup failed: %s", inputs[i].path);
        for (int j = 0; ok && j < node_count; j++) {
            cbm_node_t *node = &nodes[j];
            ok = cbm_gbuf_upsert_node(graph, node->label, node->name, node->qualified_name,
                                        node->file_path, node->start_line, node->end_line,
                                        node->properties_json) > 0;
            if (ok)
                (*loaded)++;
            else
                snprintf(error, error_size, "baseline declaration allocation failed");
        }
        cbm_store_free_nodes(nodes, node_count);
    }
    if (ok && project) {
        *project = strdup(projects[selected].name);
        ok = *project != NULL;
        if (!ok)
            snprintf(error, error_size, "baseline project allocation failed");
    }
    cbm_store_free_projects(projects, project_count);
    cbm_store_close(store);
    return ok;
}

/* Read-only admission/consumption probe; it never invokes a compiler or target code. */
static int chunk_probe(int argc, char **argv, bool compact) {
    if (argc != 5 && argc != 6) {
        fprintf(stderr, "usage: %s ROOT INDEX CACHE [NATIVE_DB]\n", argv[1]);
        return 71;
    }
    size_t length = 0, count = 0, loaded = 0, consumed = 0, projected = 0;
    size_t exact = 0, external = 0, unknown = 0, without_view = 0;
    char error[512] = {0};
    const char *stage = "index";
    char *json = chunk_read(argv[3], &length);
    yyjson_doc *doc = json ? yyjson_read(json, length, 0) : NULL;
    yyjson_val *files = yyjson_obj_get(yyjson_doc_get_root(doc), "files");
    CBMCompilerInput *inputs = NULL;
    ChunkProbeFile *ordered = NULL;
    cbm_gbuf_t *graph = NULL;
    CBMCompilerFacts *facts = NULL;
    bool ok = yyjson_is_arr(files) && (count = yyjson_arr_size(files)) > 0 && count <= 65536;
    if (!ok)
        goto done;
    inputs = calloc(count, sizeof(*inputs));
    ordered = calloc(count, sizeof(*ordered));
    graph = cbm_gbuf_new("chunk-probe", argv[2]);
    ok = inputs && ordered && graph;
    if (!ok)
        goto done;
    for (size_t i = 0; i < count; i++) {
        yyjson_val *file = yyjson_arr_get(files, i);
        yyjson_val *bytes = yyjson_obj_get(file, "byte_length");
        inputs[i] = (CBMCompilerInput){
            yyjson_get_str(yyjson_obj_get(file, "path")),
            yyjson_get_str(yyjson_obj_get(file, "sha256")), yyjson_get_uint(bytes)};
        if (!inputs[i].path || !inputs[i].sha256 || !yyjson_is_uint(bytes)) {
            ok = false;
            goto done;
        }
    }
    if (argc == 6) {
        stage = "baseline";
        ok = test_compiler_load_baseline(graph, argv[5], argv[2], inputs, count, &loaded,
                                           NULL, error, sizeof(error));
        if (!ok)
            goto done;
    }
    printf("baseline=%s loaded_nodes=%zu files=%zu\n",
           argc == 6 ? "read_only_database" : "empty_capacity_only", loaded, count);
    fflush(stdout);
    stage = "preflight";
    facts = compact
        ? cbm_compiler_facts_parse_compact_chunk_index(
            json, length, argv[2], inputs, count, graph, argv[4], error, sizeof(error))
        : cbm_compiler_facts_parse_chunk_index(
            json, length, argv[2], inputs, count, graph, argv[4], error, sizeof(error));
    ok = facts != NULL;
    if (!ok)
        goto done;
    projected = cbm_compiler_facts_count(facts);
    printf("preflight=ok verified_sites=%zu\n", projected);
    fflush(stdout);
    cbm_gbuf_free(graph);
    graph = NULL;
    for (size_t i = 0; i < count; i++)
        ordered[i] = (ChunkProbeFile){inputs[i].path,
                                      cbm_compiler_facts_file_order(facts, inputs[i].path)};
    qsort(ordered, count, sizeof(*ordered), chunk_probe_compare);
    stage = "consume";
    for (size_t i = 0; i < count; i++) {
        const CBMCompilerFacts *view = NULL;
        ok = cbm_compiler_facts_acquire_file(facts, ordered[i].path, &view,
                                              error, sizeof(error));
        if (!ok) {
            fprintf(stderr, "consume_file=%s order=%zu\n", ordered[i].path, ordered[i].order);
            goto done;
        }
        if (!view)
            without_view++;
        for (size_t j = 0; j < cbm_compiler_facts_count(view); j++) {
            const CBMCompilerSite *site = cbm_compiler_facts_site(view, j);
            if (!site || strcmp(site->path, ordered[i].path) != 0)
                continue;
            consumed++;
            if (site->target_qn)
                exact++;
            else if (site->external_symbol)
                external++;
            else
                unknown++;
        }
        cbm_compiler_facts_release_file(facts);
    }
    printf("consume=ok consumed_sites=%zu exact=%zu external=%zu unknown=%zu files_without_view=%zu\n",
           consumed, exact, external, unknown, without_view);
    fflush(stdout);
    ok = consumed == projected;
    if (!ok) {
        snprintf(error, sizeof(error), "preflight and consumed site counts differ");
        goto done;
    }
    stage = "finish";
    ok = cbm_compiler_facts_finish_files(facts, error, sizeof(error));
    if (ok)
        puts("finish=ok");
done:
    if (!ok)
        fprintf(stderr, "stage=%s failure=%s\n", stage, error[0] ? error : "invalid input or allocation");
    printf("complete=%s target_code_executed=false database_written=false semantic_baseline=%s\n",
           ok ? "true" : "false", argc == 6 ? "true" : "false");
    cbm_compiler_facts_free(facts);
    cbm_gbuf_free(graph);
    free(ordered);
    free(inputs);
    yyjson_doc_free(doc);
    free(json);
    return ok ? 0 : 73;
}

int cbm_test_compiler_chunks_probe(int argc, char **argv) {
    return chunk_probe(argc, argv, false);
}

int cbm_test_compiler_compact_probe(int argc, char **argv) {
    return chunk_probe(argc, argv, true);
}

static bool chunk_write(const char *path, const char *data, size_t length) {
    FILE *file = cbm_fopen(path, "wb");
    if (!file)
        return false;
    bool ok = fwrite(data, 1, length, file) == length;
    return fclose(file) == 0 && ok;
}

static void chunk_ts_ref(bool *types, size_t count, uint64_t id) {
    if (id && id <= count)
        types[id - 1] = true;
}

static void chunk_ts_refs(yyjson_mut_val *row, bool *types, size_t count) {
    const char *scalars[] = {"type", "declared_type", "signature", "receiver",
                            "underlying", "elem", "key"};
    const char *arrays[] = {"params", "returns", "args", "embeds",
                           "signatures", "type_params", "arguments"};
    const char *nested[] = {"fields", "methods", "contextual_params", "parameters"};
    for (size_t i = 0; i < sizeof(scalars) / sizeof(*scalars); i++)
        chunk_ts_ref(types, count, yyjson_mut_get_uint(yyjson_mut_obj_get(row, scalars[i])));
    for (size_t i = 0; i < sizeof(arrays) / sizeof(*arrays); i++) {
        yyjson_mut_val *ids = yyjson_mut_obj_get(row, arrays[i]);
        for (size_t j = 0; j < yyjson_mut_arr_size(ids); j++)
            chunk_ts_ref(types, count, yyjson_mut_get_uint(yyjson_mut_arr_get(ids, j)));
    }
    for (size_t i = 0; i < sizeof(nested) / sizeof(*nested); i++) {
        yyjson_mut_val *items = yyjson_mut_obj_get(row, nested[i]);
        for (size_t j = 0; j < yyjson_mut_arr_size(items); j++)
            chunk_ts_refs(yyjson_mut_arr_get(items, j), types, count);
    }
}

static bool chunk_ts_owned(yyjson_mut_val *row, const char *path) {
    yyjson_mut_val *decl = yyjson_mut_obj_get(row, "declaration");
    const char *owner = yyjson_mut_get_str(yyjson_mut_obj_get(decl, "path"));
    return owner && strcmp(owner, path) == 0 &&
           yyjson_mut_is_false(yyjson_mut_obj_get(decl, "external"));
}

static bool chunk_ts_record(yyjson_mut_doc *doc, yyjson_mut_val *descriptors,
                              yyjson_mut_val *record, FILE *file, size_t *offset) {
    size_t length = 0;
    char *raw = yyjson_mut_val_write(record, 0, &length);
    if (!raw)
        return false;
    raw[length++] = '\n';
    char hash[65];
    cbm_sha256_hex(raw, length, hash);
    bool ok = fwrite(raw, 1, length, file) == length;
    free(raw);
    yyjson_mut_val *descriptor = yyjson_mut_arr_add_obj(doc, descriptors);
    ok = ok && descriptor && yyjson_mut_obj_add_uint(doc, descriptor, "offset", *offset) &&
         yyjson_mut_obj_add_uint(doc, descriptor, "byte_length", length) &&
         yyjson_mut_obj_add_strcpy(doc, descriptor, "sha256", hash);
    *offset += length;
    return ok;
}

/* Shared runner fixture adapter: production still gets its ledger from the real helper. */
char *test_compiler_facts_ts_chunk_index(const char *json, const char *directory) {
    yyjson_mut_doc *doc = chunk_mutable(json);
    if (!doc)
        return NULL;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *files = yyjson_mut_obj_get(root, "files");
    yyjson_mut_val *arrays[] = {yyjson_mut_obj_get(root, "types"),
                               yyjson_mut_obj_get(root, "symbols"),
                               yyjson_mut_obj_get(root, "sites")};
    size_t nt = yyjson_mut_arr_size(arrays[0]), ns = yyjson_mut_arr_size(arrays[1]);
    yyjson_mut_val *projects = yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "projects");
    for (size_t i = 0; i < yyjson_mut_arr_size(projects); i++) {
        yyjson_mut_val *project = yyjson_mut_arr_get(projects, i);
        if (!yyjson_mut_obj_get(project, "id"))
            yyjson_mut_obj_add_str(doc, project, "id", "fixture-context");
        if (!yyjson_mut_obj_get(project, "analyzed_files")) {
            yyjson_mut_val *paths = yyjson_mut_obj_add_arr(doc, project, "analyzed_files");
            for (size_t j = 0; j < yyjson_mut_arr_size(files); j++)
                yyjson_mut_arr_add_strcpy(doc, paths, yyjson_mut_get_str(
                    yyjson_mut_obj_get(yyjson_mut_arr_get(files, j), "path")));
        }
    }
    const char *context = yyjson_mut_get_str(
        yyjson_mut_obj_get(yyjson_mut_arr_get(projects, 0), "id"));
    if (!context) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }
    for (size_t group = 0; group < 3; group++) {
        for (size_t i = 0; i < yyjson_mut_arr_size(arrays[group]); i++) {
            yyjson_mut_val *row = yyjson_mut_arr_get(arrays[group], i);
            if (group == 0 && !yyjson_mut_obj_get(row, "context"))
                yyjson_mut_obj_add_strcpy(doc, row, "context", context);
            if (group && !yyjson_mut_obj_get(row, "contexts")) {
                yyjson_mut_val *ids = yyjson_mut_obj_add_arr(doc, row, "contexts");
                yyjson_mut_arr_add_strcpy(doc, ids, context);
            }
        }
    }
    chunk_uint(doc, root, "schema", 3);
    chunk_string(doc, root, "kind", "typescript_chunk_index");
    chunk_string(doc, root, "profile", "file_index_v1");
    yyjson_mut_val *ledger = yyjson_mut_obj_add_obj(doc, root, "ledger");
    yyjson_mut_obj_add_str(doc, ledger, "file", "facts.jsonl");
    yyjson_mut_val *counts = yyjson_mut_obj_add_obj(doc, root, "counts");
    yyjson_mut_val *chunks = yyjson_mut_obj_add_arr(doc, root, "chunks");
    const char *names[] = {"types", "symbols", "sites"};
    char full[4096];
    int n = snprintf(full, sizeof(full), "%s/facts.jsonl", directory);
    FILE *file = n > 0 && n < (int)sizeof(full) ? cbm_fopen(full, "wb") : NULL;
    bool ok = file != NULL;
    size_t offset = 0;
    for (size_t group = 0; ok && group < 3; group++) {
        yyjson_mut_val *descriptors = yyjson_mut_obj_add_arr(doc, ledger, names[group]);
        yyjson_mut_obj_add_uint(doc, counts, names[group], yyjson_mut_arr_size(arrays[group]));
        for (size_t i = 0; ok && i < yyjson_mut_arr_size(arrays[group]); i++) {
            yyjson_mut_val *row = yyjson_mut_arr_get(arrays[group], i), *record = row;
            if (!group) {
                record = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, record, "domain", "type");
                yyjson_mut_obj_add_uint(doc, record, "depth", 0);
                yyjson_mut_obj_add_val(doc, record, "row", yyjson_mut_val_mut_copy(doc, row));
            }
            ok = chunk_ts_record(doc, descriptors, record, file, &offset);
        }
    }
    if (file && fclose(file) != 0)
        ok = false;
    yyjson_mut_obj_add_uint(doc, counts, "raw_sites", yyjson_mut_arr_size(arrays[2]));
    size_t bytes = 0;
    char *raw = ok ? chunk_read(full, &bytes) : NULL, hash[65];
    ok = ok && raw && bytes == offset;
    if (ok) {
        cbm_sha256_hex(raw, bytes, hash);
        yyjson_mut_obj_add_uint(doc, ledger, "byte_length", bytes);
        yyjson_mut_obj_add_strcpy(doc, ledger, "sha256", hash);
    }
    free(raw);
    for (size_t fi = 0; ok && fi < yyjson_mut_arr_size(files); fi++) {
        const char *path = yyjson_mut_get_str(
            yyjson_mut_obj_get(yyjson_mut_arr_get(files, fi), "path"));
        bool *types = calloc(nt + 1, sizeof(bool)), *symbols = calloc(ns + 1, sizeof(bool));
        bool *visited = calloc(nt + 1, sizeof(bool));
        if (!types || !symbols || !visited) {
            free(types);
            free(symbols);
            free(visited);
            ok = false;
            break;
        }
        yyjson_mut_val *chunk = yyjson_mut_arr_add_obj(doc, chunks);
        yyjson_mut_obj_add_strcpy(doc, chunk, "path", path);
        yyjson_mut_val *contexts = yyjson_mut_obj_add_arr(doc, chunk, "contexts");
        for (size_t i = 0; i < yyjson_mut_arr_size(projects); i++) {
            yyjson_mut_val *project = yyjson_mut_arr_get(projects, i);
            yyjson_mut_val *paths = yyjson_mut_obj_get(project, "analyzed_files");
            for (size_t j = 0; j < yyjson_mut_arr_size(paths); j++) {
                if (strcmp(path, yyjson_mut_get_str(yyjson_mut_arr_get(paths, j))) == 0) {
                    yyjson_mut_arr_add_strcpy(doc, contexts,
                        yyjson_mut_get_str(yyjson_mut_obj_get(project, "id")));
                    break;
                }
            }
        }
        yyjson_mut_val *ids[] = {yyjson_mut_obj_add_arr(doc, chunk, "types"),
                                yyjson_mut_obj_add_arr(doc, chunk, "symbols"),
                                yyjson_mut_obj_add_arr(doc, chunk, "sites")};
        for (size_t i = 0; i < nt; i++)
            types[i] = chunk_ts_owned(yyjson_mut_arr_get(arrays[0], i), path);
        for (size_t i = 0; i < ns; i++)
            symbols[i] = chunk_ts_owned(yyjson_mut_arr_get(arrays[1], i), path);
        for (size_t i = 0; i < yyjson_mut_arr_size(arrays[2]); i++) {
            yyjson_mut_val *site = yyjson_mut_arr_get(arrays[2], i);
            if (strcmp(path, yyjson_mut_get_str(yyjson_mut_obj_get(site, "path"))) != 0)
                continue;
            yyjson_mut_arr_add_uint(doc, ids[2], i + 1);
            uint64_t target = yyjson_mut_get_uint(yyjson_mut_obj_get(site, "target_symbol"));
            if (target && target <= ns)
                symbols[target - 1] = true;
            chunk_ts_refs(site, types, nt);
        }
        for (size_t i = 0; i < ns; i++) {
            if (symbols[i])
                chunk_ts_refs(yyjson_mut_arr_get(arrays[1], i), types, nt);
        }
        bool changed;
        do {
            changed = false;
            for (size_t i = 0; i < nt; i++) {
                if (types[i] && !visited[i]) {
                    visited[i] = changed = true;
                    yyjson_mut_val *type = yyjson_mut_arr_get(arrays[0], i);
                    chunk_ts_refs(type, types, nt);
                    yyjson_mut_val *decl = yyjson_mut_obj_get(type, "declaration");
                    for (size_t j = 0; decl && j < ns; j++) {
                        yyjson_mut_val *symbol = yyjson_mut_arr_get(arrays[1], j);
                        const char *kind = yyjson_mut_get_str(yyjson_mut_obj_get(symbol, "kind"));
                        if (!symbols[j] && kind &&
                            (strcmp(kind, "ClassDeclaration") == 0 ||
                             strcmp(kind, "InterfaceDeclaration") == 0 ||
                             strcmp(kind, "TypeAliasDeclaration") == 0) &&
                            yyjson_mut_equals(decl, yyjson_mut_obj_get(symbol, "declaration"))) {
                            symbols[j] = true;
                            chunk_ts_refs(symbol, types, nt);
                        }
                    }
                }
            }
        } while (changed);
        for (size_t i = 0; i < nt; i++) {
            if (types[i])
                yyjson_mut_arr_add_uint(doc, ids[0], i + 1);
        }
        for (size_t i = 0; i < ns; i++) {
            if (symbols[i])
                yyjson_mut_arr_add_uint(doc, ids[1], i + 1);
        }
        free(types);
        free(symbols);
        free(visited);
    }
    for (size_t group = 0; group < 3; group++) {
        yyjson_mut_obj_remove_key(root, names[group]);
        yyjson_mut_obj_add_arr(doc, root, names[group]);
    }
    char *result = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
    yyjson_mut_doc_free(doc);
    return result;
}

static char *chunk_gzip(const char *raw, size_t length, size_t *compressed_length) {
    z_stream stream = {0};
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK)
        return NULL;
    size_t capacity = (size_t)deflateBound(&stream, (uLong)length);
    char *data = malloc(capacity);
    stream.next_in = (Bytef *)raw;
    stream.avail_in = (uInt)length;
    stream.next_out = (Bytef *)data;
    stream.avail_out = (uInt)capacity;
    int result = data ? deflate(&stream, Z_FINISH) : Z_MEM_ERROR;
    *compressed_length = (size_t)stream.total_out;
    deflateEnd(&stream);
    if (result != Z_STREAM_END) {
        free(data);
        return NULL;
    }
    return data;
}

static bool chunk_has_path(yyjson_mut_val *paths, const char *path) {
    for (size_t i = 0; i < yyjson_mut_arr_size(paths); i++) {
        if (strcmp(yyjson_mut_get_str(yyjson_mut_arr_get(paths, i)), path) == 0)
            return true;
    }
    return false;
}

/* Convert verified schema-2 fixtures, retaining every file and exact variant.
 * Shared with pipeline tests so helper transport exercises the same wire data. */
char *test_compiler_facts_chunk_index(const char *schema2_json, const char *directory) {
    yyjson_mut_doc *doc = chunk_mutable(schema2_json);
    if (!doc)
        return NULL;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *files = yyjson_mut_obj_get(root, "files");
    yyjson_mut_val *packages = yyjson_mut_obj_get(root, "packages");
    yyjson_mut_val *chunks = yyjson_mut_obj_add_arr(doc, root, "chunks");
    size_t selected = 0, compressed_total = 0, expanded_total = 0;
    bool ok = yyjson_mut_get_uint(yyjson_mut_obj_get(root, "schema")) == 2;
    for (size_t i = 0; ok && i < yyjson_mut_arr_size(files); i++) {
        yyjson_mut_val *file = yyjson_mut_arr_get(files, i);
        yyjson_mut_val *ids = yyjson_mut_obj_get(file, "package_ids");
        if (!yyjson_mut_arr_size(ids))
            continue;
        selected++;
        yyjson_mut_val *group = NULL;
        for (size_t j = 0; j < yyjson_mut_arr_size(chunks); j++) {
            yyjson_mut_val *candidate = yyjson_mut_arr_get(chunks, j);
            if (yyjson_mut_equals(ids, yyjson_mut_obj_get(candidate, "package_ids"))) {
                group = candidate;
                break;
            }
        }
        if (!group) {
            group = yyjson_mut_arr_add_obj(doc, chunks);
            yyjson_mut_obj_add_arr(doc, group, "files");
            yyjson_mut_obj_add_val(doc, group, "package_ids", yyjson_mut_val_mut_copy(doc, ids));
            yyjson_mut_obj_add_str(doc, group, "status", "complete");
            yyjson_mut_obj_add_arr(doc, group, "fragments");
        }
        yyjson_mut_arr_add_strcpy(doc, yyjson_mut_obj_get(group, "files"),
                                  yyjson_mut_get_str(yyjson_mut_obj_get(file, "path")));
    }
    for (size_t i = 0; ok && i < yyjson_mut_arr_size(chunks); i++) {
        yyjson_mut_val *chunk = yyjson_mut_arr_get(chunks, i);
        yyjson_mut_val *paths = yyjson_mut_obj_get(chunk, "files");
        yyjson_mut_val *ids = yyjson_mut_obj_get(chunk, "package_ids");
        char *identity = yyjson_mut_val_write(chunk, 0, NULL);
        char key[65];
        if (!identity) {
            ok = false;
            break;
        }
        cbm_sha256_hex(identity, strlen(identity), key);
        free(identity);
        yyjson_mut_obj_add_strcpy(doc, chunk, "key", key);
        for (size_t j = 0; ok && j < yyjson_mut_arr_size(ids); j++) {
            const char *id = yyjson_mut_get_str(yyjson_mut_arr_get(ids, j));
            yyjson_mut_val *package = NULL;
            for (size_t k = 0; k < yyjson_mut_arr_size(packages); k++) {
                yyjson_mut_val *candidate = yyjson_mut_arr_get(packages, k);
                if (strcmp(id, yyjson_mut_get_str(yyjson_mut_obj_get(candidate, "id"))) == 0) {
                    package = candidate;
                    break;
                }
            }
            yyjson_mut_val *old = package ? yyjson_mut_obj_get(package, "fragment") : NULL;
            const char *old_file = yyjson_mut_get_str(yyjson_mut_obj_get(old, "file"));
            char full[4096];
            snprintf(full, sizeof(full), "%s/%s", directory, old_file ? old_file : "");
            size_t raw_length = 0;
            char *original = old_file ? chunk_read(full, &raw_length) : NULL;
            yyjson_mut_doc *fragment = original ? chunk_mutable(original) : NULL;
            free(original);
            if (!fragment) {
                ok = false;
                break;
            }
            yyjson_mut_val *payload = yyjson_mut_doc_get_root(fragment);
            yyjson_mut_val *sites = yyjson_mut_obj_get(payload, "Sites");
            yyjson_mut_val *selected_sites = yyjson_mut_arr(fragment);
            for (size_t k = 0; k < yyjson_mut_arr_size(sites); k++) {
                yyjson_mut_val *site = yyjson_mut_arr_get(sites, k);
                if (chunk_has_path(paths, yyjson_mut_get_str(yyjson_mut_obj_get(site, "path"))))
                    yyjson_mut_arr_add_val(selected_sites, yyjson_mut_val_mut_copy(fragment, site));
            }
            yyjson_mut_obj_remove_key(payload, "Sites");
            yyjson_mut_obj_add_val(fragment, payload, "Sites", selected_sites);
            const char *package_key = yyjson_mut_get_str(yyjson_mut_obj_get(package, "key"));
            const char *helper = yyjson_mut_get_str(
                yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "helper_sha256"));
            yyjson_mut_set_str(yyjson_mut_obj_get(payload, "Key"), "");
            yyjson_mut_set_str(yyjson_mut_obj_get(payload, "HelperSHA256"), "");
            yyjson_mut_set_str(yyjson_mut_obj_get(payload, "PayloadSHA256"), "");
            char *empty = yyjson_mut_write(fragment, 0, NULL), hash[65];
            if (!empty) {
                yyjson_mut_doc_free(fragment);
                ok = false;
                break;
            }
            cbm_sha256_hex(empty, strlen(empty), hash);
            free(empty);
            yyjson_mut_set_str(yyjson_mut_obj_get(payload, "Key"), package_key);
            yyjson_mut_set_str(yyjson_mut_obj_get(payload, "HelperSHA256"), helper);
            yyjson_mut_set_str(yyjson_mut_obj_get(payload, "PayloadSHA256"), hash);
            char *raw = yyjson_mut_write(fragment, 0, &raw_length);
            size_t compressed_length = 0;
            char *compressed = raw ? chunk_gzip(raw, raw_length, &compressed_length) : NULL;
            char basename[96], combined[130];
            snprintf(combined, sizeof(combined), "%s:%s", key, package_key);
            cbm_sha256_hex(combined, strlen(combined), hash);
            snprintf(basename, sizeof(basename), "chunk-%s.json.gz", hash);
            snprintf(full, sizeof(full), "%s/%s", directory, basename);
            ok = compressed && chunk_write(full, compressed, compressed_length);
            if (ok) {
                yyjson_mut_val *descriptor =
                    yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(chunk, "fragments"));
                yyjson_mut_obj_add_strcpy(doc, descriptor, "package_id", id);
                yyjson_mut_obj_add_strcpy(doc, descriptor, "key", package_key);
                yyjson_mut_obj_add_strcpy(doc, descriptor, "file", basename);
                cbm_sha256_hex(compressed, compressed_length, hash);
                yyjson_mut_obj_add_strcpy(doc, descriptor, "sha256", hash);
                yyjson_mut_obj_add_uint(doc, descriptor, "byte_length", compressed_length);
                cbm_sha256_hex(raw, raw_length, hash);
                yyjson_mut_obj_add_strcpy(doc, descriptor, "raw_sha256", hash);
                yyjson_mut_obj_add_uint(doc, descriptor, "raw_byte_length", raw_length);
                yyjson_mut_obj_add_uint(doc, descriptor, "types",
                    yyjson_mut_arr_size(yyjson_mut_obj_get(payload, "Types")));
                yyjson_mut_obj_add_uint(doc, descriptor, "symbols",
                    yyjson_mut_arr_size(yyjson_mut_obj_get(payload, "Symbols")));
                yyjson_mut_obj_add_uint(doc, descriptor, "sites", yyjson_mut_arr_size(selected_sites));
                compressed_total += compressed_length;
                expanded_total += raw_length;
            }
            free(raw);
            free(compressed);
            yyjson_mut_doc_free(fragment);
        }
    }
    for (size_t i = 0; i < yyjson_mut_arr_size(packages); i++)
        yyjson_mut_obj_remove_key(yyjson_mut_arr_get(packages, i), "fragment");
    chunk_uint(doc, root, "schema", 3);
    chunk_string(doc, root, "kind", "go_chunk_index");
    chunk_string(doc, root, "helper_version", "go-package-facts-4");
    chunk_string(doc, root, "profile", "chunk_index_v1");
    yyjson_mut_val *cache = yyjson_mut_obj_get(root, "cache");
    yyjson_mut_obj_remove_key(cache, "hit");
    yyjson_mut_obj_add_bool(doc, cache, "hit", false);
    yyjson_mut_val *budgets = yyjson_mut_obj_add_obj(doc, root, "budgets");
    yyjson_mut_obj_add_uint(doc, budgets, "max_chunk_raw_bytes", 32U * 1024U * 1024U);
    yyjson_mut_obj_add_uint(doc, budgets, "max_chunk_sites", 100000);
    yyjson_mut_obj_add_uint(doc, budgets, "max_referenced_compressed_bytes", 32U * 1024U * 1024U);
    yyjson_mut_obj_add_uint(doc, budgets, "max_expanded_bytes", 256U * 1024U * 1024U);
    yyjson_mut_obj_add_uint(doc, budgets, "max_encoded_bytes", 512U * 1024U * 1024U);
    yyjson_mut_obj_add_uint(doc, budgets, "max_export_attempts", selected * 2);
    yyjson_mut_obj_add_uint(doc, budgets, "referenced_compressed_bytes", compressed_total);
    yyjson_mut_obj_add_uint(doc, budgets, "expanded_bytes", expanded_total);
    yyjson_mut_obj_add_uint(doc, budgets, "encoded_bytes", expanded_total * 2);
    yyjson_mut_obj_add_uint(doc, budgets, "export_attempts", yyjson_mut_arr_size(chunks));
    char *json = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
    yyjson_mut_doc_free(doc);
    return json;
}

typedef struct {
    char root[4096], hash[65];
    const char *source;
    CBMCompilerInput input;
    cbm_gbuf_t *graph;
    char *json;
    uint32_t call;
} ChunkFixture;

static bool chunk_fixture(ChunkFixture *fixture) {
    memset(fixture, 0, sizeof(*fixture));
    fixture->source = "package fixture\nfunc Target() {}\nfunc Caller(){Target()}\n";
    if (!cbm_mkdir_p(".tmp-resolution-tests", 0755))
        return false;
    char pattern[] = ".tmp-resolution-tests/compiler-chunks-XXXXXX";
    if (!cbm_mkdtemp(pattern) ||
        !cbm_canonical_path(pattern, fixture->root, sizeof(fixture->root)))
        return false;
    cbm_normalize_path_sep(fixture->root);
    if (th_write_file(TH_PATH(fixture->root, "fixture.go"), fixture->source) != 0)
        return false;
    cbm_sha256_hex(fixture->source, strlen(fixture->source), fixture->hash);
    fixture->input = (CBMCompilerInput){"fixture.go", fixture->hash, strlen(fixture->source)};
    fixture->graph = cbm_gbuf_new("fixture", fixture->root);
    const char *name = strstr(fixture->source, "Target"), *call = strstr(name + 1, "Target()");
    fixture->call = (uint32_t)(call - fixture->source);
    char properties[256];
    snprintf(properties, sizeof(properties),
             "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
             "\"source_sha256\":\"%s\"}", (unsigned)(name - fixture->source),
             (unsigned)(name - fixture->source + 6), fixture->hash);
    if (!fixture->graph ||
        !cbm_gbuf_upsert_node(fixture->graph, "Function", "Target", "fixture.Target",
                              "fixture.go", 1, 1, properties))
        return false;
    char *snapshot = test_compiler_facts_fixture_json(fixture->root, true, "fixture.go", fixture->hash);
    char *index = snapshot ? test_compiler_facts_package_index(snapshot, fixture->root) : NULL;
    fixture->json = index ? test_compiler_facts_chunk_index(index, fixture->root) : NULL;
    free(snapshot);
    free(index);
    return fixture->json != NULL;
}

static char *chunk_three_files(ChunkFixture *fixture, CBMCompilerInput inputs[3], char hashes[3][65]) {
    const char *paths[] = {"fixture.go", "second.go", "third.go"};
    const char *extra = "package fixture\n";
    for (size_t i = 0; i < 3; i++) {
        const char *source = i ? extra : fixture->source;
        cbm_sha256_hex(source, strlen(source), hashes[i]);
        inputs[i] = (CBMCompilerInput){paths[i], hashes[i], strlen(source)};
        if (i && th_write_file(TH_PATH(fixture->root, paths[i]), source) != 0)
            return NULL;
    }
    char *snapshot = test_compiler_facts_fixture_json(
        fixture->root, true, fixture->input.path, fixture->hash);
    char *schema2 = snapshot ? test_compiler_facts_package_index(snapshot, fixture->root) : NULL;
    yyjson_mut_doc *doc = schema2 ? chunk_mutable(schema2) : NULL;
    free(snapshot);
    free(schema2);
    if (!doc)
        return NULL;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *files = yyjson_mut_obj_get(root, "files");
    yyjson_mut_val *packages = yyjson_mut_obj_get(root, "packages");
    yyjson_mut_val *first = yyjson_mut_arr_get(packages, 0);
    yyjson_mut_val *cache = yyjson_mut_obj_get(root, "cache");
    const char *id = yyjson_mut_get_str(yyjson_mut_obj_get(first, "id"));
    yyjson_mut_val *members = yyjson_mut_obj_get(yyjson_mut_obj_get(cache, "package_files"), id);
    yyjson_mut_arr_add_str(doc, yyjson_mut_obj_get(first, "files"), paths[1]);
    yyjson_mut_arr_add_str(doc, members, paths[1]);
    for (size_t i = 1; i < 3; i++) {
        yyjson_mut_val *file = yyjson_mut_arr_add_obj(doc, files);
        yyjson_mut_obj_add_strcpy(doc, file, "path", paths[i]);
        yyjson_mut_obj_add_strcpy(doc, file, "sha256", hashes[i]);
        yyjson_mut_obj_add_uint(doc, file, "byte_length", strlen(extra));
        yyjson_mut_obj_add_str(doc, file, "selection", "selected");
        yyjson_mut_val *ids = yyjson_mut_obj_add_arr(doc, file, "package_ids");
        if (i == 1)
            yyjson_mut_arr_add_strcpy(doc, ids, id);
        else {
            const char *third_id = "example.org/third";
            yyjson_mut_arr_add_str(doc, ids, third_id);
            char key[65];
            cbm_sha256_hex(third_id, strlen(third_id), key);
            yyjson_mut_val *package = yyjson_mut_val_mut_copy(doc, first);
            chunk_string(doc, package, "id", third_id);
            chunk_string(doc, package, "path", third_id);
            chunk_string(doc, package, "key", key);
            yyjson_mut_val *paths_array = yyjson_mut_obj_get(package, "files");
            yyjson_mut_arr_clear(paths_array);
            yyjson_mut_arr_add_str(doc, paths_array, paths[2]);
            yyjson_mut_arr_add_val(packages, package);
            yyjson_mut_obj_add_strcpy(doc, yyjson_mut_obj_get(cache, "package_keys"), third_id, key);
            yyjson_mut_obj_add_val(doc, yyjson_mut_obj_get(cache, "package_files"), third_id,
                                   yyjson_mut_val_mut_copy(doc, paths_array));
            /* The second package has no sites or declarations. */
            char full[4096];
            yyjson_mut_val *descriptor = yyjson_mut_obj_get(package, "fragment");
            snprintf(full, sizeof(full), "%s/%s", fixture->root,
                yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "file")));
            size_t n = 0;
            char *raw = chunk_read(full, &n);
            yyjson_mut_doc *fragment = raw ? chunk_mutable(raw) : NULL;
            free(raw);
            if (!fragment) {
                yyjson_mut_doc_free(doc);
                return NULL;
            }
            yyjson_mut_val *payload = yyjson_mut_doc_get_root(fragment);
            yyjson_mut_val *meta = yyjson_mut_obj_get(payload, "Package");
            chunk_string(fragment, meta, "id", third_id);
            chunk_string(fragment, meta, "path", third_id);
            yyjson_mut_arr_clear(yyjson_mut_obj_get(payload, "Sites"));
            yyjson_mut_arr_clear(yyjson_mut_obj_get(payload, "Symbols"));
            yyjson_mut_arr_clear(yyjson_mut_obj_get(payload, "Types"));
            yyjson_mut_set_str(yyjson_mut_obj_get(payload, "Key"), key);
            char basename[96];
            snprintf(basename, sizeof(basename), "package-%s.json", key);
            snprintf(full, sizeof(full), "%s/%s", fixture->root, basename);
            raw = yyjson_mut_write(fragment, 0, &n);
            bool written = raw && chunk_write(full, raw, n);
            free(raw);
            yyjson_mut_doc_free(fragment);
            if (!written) {
                yyjson_mut_doc_free(doc);
                return NULL;
            }
            chunk_string(doc, descriptor, "file", basename);
        }
    }
    yyjson_mut_val *summary = yyjson_mut_obj_get(root, "summary");
    chunk_uint(doc, summary, "manifest_files", 3);
    chunk_uint(doc, summary, "selected_files", 3);
    chunk_uint(doc, summary, "selected_packages", 2);
    chunk_uint(doc, summary, "complete_packages", 2);
    chunk_uint(doc, summary, "authoritative_files", 3);
    char *grouped = yyjson_mut_write(doc, 0, NULL);
    char *json = grouped ? test_compiler_facts_chunk_index(grouped, fixture->root) : NULL;
    free(grouped);
    yyjson_mut_doc_free(doc);
    return json;
}

static void chunk_fixture_free(ChunkFixture *fixture) {
    cbm_gbuf_free(fixture->graph);
    free(fixture->json);
    if (fixture->root[0])
        th_rmtree(fixture->root);
}

static CBMCompilerFacts *chunk_parse(ChunkFixture *fixture, const char *json, char error[256]) {
    return cbm_compiler_facts_parse_chunk_index(json, strlen(json), fixture->root,
                                                &fixture->input, 1, fixture->graph,
                                                fixture->root, error, 256);
}

static bool chunk_ts_fixture(ChunkFixture *fixture) {
    memset(fixture, 0, sizeof(*fixture));
    fixture->source = "function Target() {}\nfunction Caller(){Target()}\n";
    char pattern[] = ".tmp-resolution-tests/compiler-ts-chunks-XXXXXX";
    if (!cbm_mkdir_p(".tmp-resolution-tests", 0755) || !cbm_mkdtemp(pattern) ||
        !cbm_canonical_path(pattern, fixture->root, sizeof(fixture->root)))
        return false;
    cbm_normalize_path_sep(fixture->root);
    if (th_write_file(TH_PATH(fixture->root, "fixture.ts"), fixture->source) != 0)
        return false;
    cbm_sha256_hex(fixture->source, strlen(fixture->source), fixture->hash);
    fixture->input = (CBMCompilerInput){"fixture.ts", fixture->hash, strlen(fixture->source)};
    fixture->graph = cbm_gbuf_new("fixture", fixture->root);
    const char *name = strstr(fixture->source, "Target");
    fixture->call = (uint32_t)(strstr(name + 1, "Target()") - fixture->source);
    char properties[256];
    snprintf(properties, sizeof(properties),
        "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
        "\"source_sha256\":\"%s\"}", (unsigned)(name - fixture->source),
        (unsigned)(name - fixture->source + 6), fixture->hash);
    if (!fixture->graph || !cbm_gbuf_upsert_node(fixture->graph, "Function", "Target",
            "fixture.Target", fixture->input.path, 1, 1, properties))
        return false;
    char *snapshot = test_compiler_facts_fixture_json(
        fixture->root, false, fixture->input.path, fixture->hash);
    yyjson_mut_doc *doc = snapshot ? chunk_mutable(snapshot) : NULL;
    free(snapshot);
    if (!doc)
        return false;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *types = yyjson_mut_obj_get(root, "types");
    yyjson_mut_val *orphan = yyjson_mut_arr_add_obj(doc, types);
    yyjson_mut_obj_add_uint(doc, orphan, "id", 2);
    yyjson_mut_obj_add_str(doc, orphan, "kind", "primitive");
    yyjson_mut_obj_add_str(doc, orphan, "name", "number");
    yyjson_mut_val *number = yyjson_mut_val_mut_copy(doc, orphan);
    chunk_uint(doc, number, "id", 3);
    yyjson_mut_arr_add_val(types, number);
    yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(yyjson_mut_arr_get(types, 0), "returns"), 3);
    char *rich = yyjson_mut_write(doc, 0, NULL);
    fixture->json = rich ? test_compiler_facts_ts_chunk_index(rich, fixture->root) : NULL;
    free(rich);
    yyjson_mut_doc_free(doc);
    return fixture->json != NULL;
}

static CBMCompilerFacts *chunk_ts_parse(ChunkFixture *fixture, const char *json, char error[256]) {
    return cbm_compiler_facts_parse_ts_chunk_index(
        json, strlen(json), fixture->root, &fixture->input, 1, fixture->graph,
        fixture->root, error, 256);
}

static yyjson_mut_doc *chunk_original_payload(ChunkFixture *fixture, yyjson_mut_doc *index) {
    yyjson_mut_val *package = yyjson_mut_arr_get(
        yyjson_mut_obj_get(yyjson_mut_doc_get_root(index), "packages"), 0);
    const char *key = yyjson_mut_get_str(yyjson_mut_obj_get(package, "key"));
    char full[4096];
    snprintf(full, sizeof(full), "%s/package-%s.json", fixture->root, key ? key : "");
    size_t length = 0;
    char *raw = chunk_read(full, &length);
    yyjson_mut_doc *payload = raw ? chunk_mutable(raw) : NULL;
    free(raw);
    return payload;
}

/* Rebind every digest and count, so malformed facts reach the semantic checks. */
static char *chunk_reseal_fixture(ChunkFixture *fixture, yyjson_mut_doc *index,
                                   yyjson_mut_doc *fragment) {
    yyjson_mut_val *root = yyjson_mut_doc_get_root(index);
    yyjson_mut_val *chunk = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "chunks"), 0);
    yyjson_mut_val *descriptor = yyjson_mut_arr_get(yyjson_mut_obj_get(chunk, "fragments"), 0);
    yyjson_mut_val *payload = yyjson_mut_doc_get_root(fragment);
    const char *key = yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "key"));
    const char *helper = yyjson_mut_get_str(
        yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "helper_sha256"));
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "Key"), "");
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "HelperSHA256"), "");
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "PayloadSHA256"), "");
    char *empty = yyjson_mut_write(fragment, 0, NULL), hash[65];
    if (!empty)
        return NULL;
    cbm_sha256_hex(empty, strlen(empty), hash);
    free(empty);
    yyjson_mut_val *digest = yyjson_mut_strcpy(fragment, hash);
    if (!digest)
        return NULL;
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "Key"), key);
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "HelperSHA256"), helper);
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "PayloadSHA256"), yyjson_mut_get_str(digest));
    size_t raw_length = 0, compressed_length = 0;
    char *raw = yyjson_mut_write(fragment, 0, &raw_length);
    char *compressed = raw ? chunk_gzip(raw, raw_length, &compressed_length) : NULL;
    char full[4096];
    snprintf(full, sizeof(full), "%s/%s", fixture->root,
             yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "file")));
    bool ok = compressed && chunk_write(full, compressed, compressed_length);
    if (ok) {
        cbm_sha256_hex(raw, raw_length, hash);
        chunk_string(index, descriptor, "raw_sha256", hash);
        chunk_uint(index, descriptor, "raw_byte_length", raw_length);
        cbm_sha256_hex(compressed, compressed_length, hash);
        chunk_string(index, descriptor, "sha256", hash);
        chunk_uint(index, descriptor, "byte_length", compressed_length);
        const char *collections[] = {"Types", "Symbols", "Sites"};
        const char *counts[] = {"types", "symbols", "sites"};
        for (size_t i = 0; i < 3; i++)
            chunk_uint(index, descriptor, counts[i],
                yyjson_mut_arr_size(yyjson_mut_obj_get(payload, collections[i])));
        yyjson_mut_val *budgets = yyjson_mut_obj_get(root, "budgets");
        chunk_uint(index, budgets, "referenced_compressed_bytes", compressed_length);
        chunk_uint(index, budgets, "expanded_bytes", raw_length);
        chunk_uint(index, budgets, "encoded_bytes", raw_length * 2);
    }
    free(compressed);
    free(raw);
    return ok ? yyjson_mut_write(index, 0, NULL) : NULL;
}

static bool chunk_variant(ChunkFixture *fixture, yyjson_mut_doc *doc, unsigned mode) {
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *packages = yyjson_mut_obj_get(root, "packages");
    yyjson_mut_val *first = yyjson_mut_arr_get(packages, 0);
    yyjson_mut_val *old = yyjson_mut_obj_get(first, "fragment");
    char full[4096];
    snprintf(full, sizeof(full), "%s/%s", fixture->root,
             yyjson_mut_get_str(yyjson_mut_obj_get(old, "file")));
    size_t length = 0;
    char *raw = chunk_read(full, &length);
    yyjson_mut_doc *fragment = raw ? chunk_mutable(raw) : NULL;
    free(raw);
    if (!fragment)
        return false;
    yyjson_mut_val *payload = yyjson_mut_doc_get_root(fragment);
    const char *id = "example.org/fixture [example.org/fixture.test]";
    char key[65], hash[65];
    cbm_sha256_hex(id, strlen(id), key);
    yyjson_mut_val *meta = yyjson_mut_obj_get(payload, "Package");
    chunk_string(fragment, meta, "id", id);
    chunk_string(fragment, meta, "for_test", "example.org/fixture");
    yyjson_mut_val *sites = yyjson_mut_obj_get(payload, "Sites");
    for (size_t i = 0; i < yyjson_mut_arr_size(sites); i++)
        chunk_string(fragment, yyjson_mut_arr_get(sites, i), "package_id", id);
    if (mode == 1)
        yyjson_mut_arr_clear(sites);
    else if (mode == 2)
        chunk_string(fragment, yyjson_mut_arr_get(sites, 0), "dispatch", "function_value");
    else if (mode == 3) {
        yyjson_mut_val *types = yyjson_mut_obj_get(payload, "Types");
        yyjson_mut_val *type = yyjson_mut_arr_add_obj(fragment, types);
        yyjson_mut_obj_add_uint(fragment, type, "id", 2);
        yyjson_mut_obj_add_str(fragment, type, "kind", "basic");
        yyjson_mut_obj_add_str(fragment, type, "name", "string");
        chunk_uint(fragment, yyjson_mut_arr_get(sites, 0), "type", 2);
    } else if (mode == 4) {
        chunk_uint(fragment, yyjson_mut_arr_get(sites, 0), "callee_start", fixture->call + 1);
    }
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "Key"), "");
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "HelperSHA256"), "");
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "PayloadSHA256"), "");
    char *empty = yyjson_mut_write(fragment, 0, NULL);
    if (!empty) {
        yyjson_mut_doc_free(fragment);
        return false;
    }
    cbm_sha256_hex(empty, strlen(empty), hash);
    free(empty);
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "Key"), key);
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "HelperSHA256"),
        yyjson_mut_get_str(yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "helper_sha256")));
    yyjson_mut_set_str(yyjson_mut_obj_get(payload, "PayloadSHA256"), hash);
    raw = yyjson_mut_write(fragment, 0, &length);
    char basename[96];
    snprintf(basename, sizeof(basename), "package-%s.json", key);
    snprintf(full, sizeof(full), "%s/%s", fixture->root, basename);
    bool ok = raw && chunk_write(full, raw, length);
    if (ok) {
        yyjson_mut_val *package = yyjson_mut_val_mut_copy(doc, first);
        chunk_string(doc, package, "id", id);
        chunk_string(doc, package, "for_test", "example.org/fixture");
        chunk_string(doc, package, "key", key);
        yyjson_mut_obj_remove_key(package, "fragment");
        yyjson_mut_val *descriptor = yyjson_mut_obj_add_obj(doc, package, "fragment");
        yyjson_mut_obj_add_strcpy(doc, descriptor, "file", basename);
        cbm_sha256_hex(raw, length, hash);
        yyjson_mut_obj_add_strcpy(doc, descriptor, "sha256", hash);
        yyjson_mut_obj_add_uint(doc, descriptor, "byte_length", length);
        yyjson_mut_obj_add_uint(doc, descriptor, "types",
            yyjson_mut_arr_size(yyjson_mut_obj_get(payload, "Types")));
        yyjson_mut_obj_add_uint(doc, descriptor, "symbols",
            yyjson_mut_arr_size(yyjson_mut_obj_get(payload, "Symbols")));
        yyjson_mut_obj_add_uint(doc, descriptor, "sites", yyjson_mut_arr_size(sites));
        yyjson_mut_arr_add_val(packages, package);
        yyjson_mut_val *cache = yyjson_mut_obj_get(root, "cache");
        yyjson_mut_obj_add_strcpy(doc, yyjson_mut_obj_get(cache, "package_keys"), id, key);
        yyjson_mut_obj_add_val(doc, yyjson_mut_obj_get(cache, "package_files"), id,
            yyjson_mut_val_mut_copy(doc, yyjson_mut_obj_get(package, "files")));
        yyjson_mut_val *file = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "files"), 0);
        yyjson_mut_arr_add_str(doc, yyjson_mut_obj_get(file, "package_ids"), id);
        yyjson_mut_val *summary = yyjson_mut_obj_get(root, "summary");
        chunk_uint(doc, summary, "selected_packages", 2);
        chunk_uint(doc, summary, "complete_packages", 2);
    }
    free(raw);
    yyjson_mut_doc_free(fragment);
    return ok;
}

TEST(compiler_chunks_owned_catalogue_and_scoped_lifetime) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_fixture(&fixture));
    char error[256];
    CBMCompilerFacts *facts = chunk_parse(&fixture, fixture.json, error);
    ASSERT_NOT_NULL(facts);
    ASSERT_TRUE(cbm_compiler_facts_is_chunk_index(facts));
    ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
    ASSERT_NULL(cbm_compiler_facts_site(facts, 0));
    ASSERT_TRUE(cbm_compiler_facts_file_matches(facts, "fixture.go", fixture.hash));
    ASSERT_EQ(cbm_compiler_facts_file_order(facts, "fixture.go"), 0);
    cbm_gbuf_free(fixture.graph);
    fixture.graph = NULL;
    const CBMCompilerFacts *view = NULL;
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, "fixture.go", &view, error, sizeof(error)));
    ASSERT_NOT_NULL(view);
    const CBMCompilerSite *site = cbm_compiler_facts_find_occurrence(
        view, "fixture.go", fixture.hash, fixture.call, fixture.call + 8);
    ASSERT_NOT_NULL(site);
    ASSERT_STR_EQ(site->target_qn, "fixture.Target");
    ASSERT_NOT_NULL(cbm_compiler_facts_find(
        view, "fixture.go", fixture.hash, fixture.call, fixture.call + 6));
    cbm_compiler_facts_release_file(facts);
    const CBMCompilerFacts *same = NULL;
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, "fixture.go", &same, error, sizeof(error)));
    ASSERT_TRUE(same == view);
    cbm_compiler_facts_release_file(facts);
    ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
    ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
    ASSERT_FALSE(cbm_compiler_facts_acquire_file(facts, "fixture.go", &view, error, sizeof(error)));
    cbm_compiler_facts_free(facts);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_chunks_probe_selects_unique_root_project) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_fixture(&fixture));
    char database[4096], error[256];
    snprintf(database, sizeof(database), "%s/baseline.sqlite", fixture.root);
    cbm_store_t *store = cbm_store_open_path(database);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_upsert_project(store, "fixture", fixture.root), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_project(store, "fixture::missed", ""), CBM_STORE_OK);
    const cbm_gbuf_node_t *target = cbm_gbuf_find_by_qn(fixture.graph, "fixture.Target");
    ASSERT_NOT_NULL(target);
    cbm_node_t node = {.project = "fixture", .label = target->label, .name = target->name,
                       .qualified_name = target->qualified_name, .file_path = target->file_path,
                       .start_line = target->start_line, .end_line = target->end_line,
                       .properties_json = target->properties_json};
    ASSERT_TRUE(cbm_store_upsert_node(store, &node) > 0);
    cbm_store_close(store);
    cbm_gbuf_t *graph = cbm_gbuf_new("probe", fixture.root);
    ASSERT_NOT_NULL(graph);
    size_t loaded = 0;
    char *project = NULL;
    ASSERT_TRUE(test_compiler_load_baseline(graph, database, fixture.root, &fixture.input, 1,
                                              &loaded, &project, error, sizeof(error)));
    ASSERT_STR_EQ(project, "fixture");
    free(project);
    ASSERT_EQ(loaded, 1);
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(graph, "fixture.Target"));
    store = cbm_store_open_path_existing(database);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_upsert_project(store, "duplicate", fixture.root), CBM_STORE_OK);
    cbm_store_close(store);
    ASSERT_FALSE(test_compiler_load_baseline(graph, database, fixture.root, &fixture.input, 1,
                                               &loaded, NULL, error, sizeof(error)));
    ASSERT_TRUE(strstr(error, "no unique canonical-root project") != NULL);
    cbm_gbuf_free(graph);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_chunks_reject_ledger_membership_and_gzip_changes) {
    const char *cases[] = {"budget", "total", "membership", "count", "basename", "raw_hash",
                           "truncated", "trailing", "second_member"};
    for (size_t mode = 0; mode < sizeof(cases) / sizeof(*cases); mode++) {
        ChunkFixture fixture;
        ASSERT_TRUE(chunk_fixture(&fixture));
        yyjson_mut_doc *doc = chunk_mutable(fixture.json);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *chunk = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "chunks"), 0);
        yyjson_mut_val *descriptor =
            yyjson_mut_arr_get(yyjson_mut_obj_get(chunk, "fragments"), 0);
        yyjson_mut_val *budgets = yyjson_mut_obj_get(root, "budgets");
        if (mode == 0)
            chunk_uint(doc, budgets, "max_expanded_bytes", 512U * 1024U * 1024U);
        else if (mode == 1)
            chunk_uint(doc, budgets, "expanded_bytes", 0);
        else if (mode == 2)
            yyjson_mut_arr_clear(yyjson_mut_obj_get(chunk, "package_ids"));
        else if (mode == 3)
            chunk_uint(doc, descriptor, "sites", 2);
        else if (mode == 4)
            chunk_string(doc, descriptor, "file", "../escape.gz");
        else if (mode == 5)
            chunk_string(doc, descriptor, "raw_sha256",
                "0000000000000000000000000000000000000000000000000000000000000000");
        else {
            char full[4096];
            snprintf(full, sizeof(full), "%s/%s", fixture.root,
                yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "file")));
            size_t length = 0;
            char *compressed = chunk_read(full, &length);
            ASSERT_NOT_NULL(compressed);
            size_t changed_length = mode == 6 ? length - 1 : mode == 7 ? length + 1 : length * 2;
            char *changed = malloc(changed_length);
            ASSERT_NOT_NULL(changed);
            memcpy(changed, compressed, mode == 6 ? changed_length : length);
            if (mode == 7)
                changed[length] = 'x';
            else if (mode == 8)
                memcpy(changed + length, compressed, length);
            ASSERT_TRUE(chunk_write(full, changed, changed_length));
            char hash[65];
            cbm_sha256_hex(changed, changed_length, hash);
            chunk_string(doc, descriptor, "sha256", hash);
            chunk_uint(doc, descriptor, "byte_length", changed_length);
            chunk_uint(doc, budgets, "referenced_compressed_bytes", changed_length);
            free(changed);
            free(compressed);
        }
        char *json = yyjson_mut_write(doc, 0, NULL), error[256];
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = chunk_parse(&fixture, json, error);
        ASSERT_NULL(facts);
        ASSERT_TRUE(error[0] != '\0');
        free(json);
        yyjson_mut_doc_free(doc);
        chunk_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_chunks_reject_rehashed_local_references_and_metadata) {
    const char *reasons[] = {"invalid type reference", "invalid type references",
                             "invalid symbol identity", "invalid call site or reference",
                             "invalid chunk fragment identity or payload"};
    for (size_t mode = 0; mode < sizeof(reasons) / sizeof(*reasons); mode++) {
        ChunkFixture fixture;
        ASSERT_TRUE(chunk_fixture(&fixture));
        yyjson_mut_doc *index = chunk_mutable(fixture.json);
        ASSERT_NOT_NULL(index);
        yyjson_mut_doc *fragment = chunk_original_payload(&fixture, index);
        ASSERT_NOT_NULL(fragment);
        yyjson_mut_val *payload = yyjson_mut_doc_get_root(fragment);
        yyjson_mut_val *type = yyjson_mut_arr_get(yyjson_mut_obj_get(payload, "Types"), 0);
        if (mode == 0) {
            chunk_string(fragment, type, "kind", "pointer");
            chunk_uint(fragment, type, "elem", 2);
        } else if (mode == 1) {
            yyjson_mut_obj_remove_key(type, "params");
            yyjson_mut_val *params = yyjson_mut_obj_add_arr(fragment, type, "params");
            yyjson_mut_arr_add_uint(fragment, params, 2);
        } else if (mode == 2) {
            chunk_uint(fragment, yyjson_mut_arr_get(yyjson_mut_obj_get(payload, "Symbols"), 0),
                         "type", 2);
        } else if (mode == 3) {
            chunk_uint(fragment, yyjson_mut_arr_get(yyjson_mut_obj_get(payload, "Sites"), 0),
                         "target_symbol", 2);
        } else {
            chunk_uint(fragment, yyjson_mut_obj_get(payload, "Package"), "for_test", 123);
        }
        char *json = chunk_reseal_fixture(&fixture, index, fragment), error[256];
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = chunk_parse(&fixture, json, error);
        ASSERT_NULL(facts);
        ASSERT_STR_EQ(error, reasons[mode]);
        free(json);
        yyjson_mut_doc_free(fragment);
        yyjson_mut_doc_free(index);
        chunk_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_chunks_raw_compliance_does_not_override_projection_budget) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_fixture(&fixture));
    yyjson_mut_doc *index = chunk_mutable(fixture.json);
    ASSERT_NOT_NULL(index);
    yyjson_mut_doc *fragment = chunk_original_payload(&fixture, index);
    ASSERT_NOT_NULL(fragment);
    yyjson_mut_val *types = yyjson_mut_obj_get(yyjson_mut_doc_get_root(fragment), "Types");
    size_t count = 131072, vector_length = count * 2 + 1;
    char *vector = malloc(vector_length + 1);
    ASSERT_NOT_NULL(vector);
    vector[0] = '[';
    for (size_t i = 0; i < count; i++) {
        vector[1 + i * 2] = '0';
        vector[2 + i * 2] = i + 1 == count ? ']' : ',';
    }
    vector[vector_length] = '\0';
    for (size_t tuples = 0, phase = 0; phase < 2; phase++) {
        size_t target = phase ? 64 : 4;
        for (; tuples < target; tuples++) {
            yyjson_mut_val *type = yyjson_mut_arr_add_obj(fragment, types);
            yyjson_mut_obj_add_uint(fragment, type, "id", tuples + 2);
            yyjson_mut_obj_add_str(fragment, type, "kind", "tuple");
            /* Raw literals keep fixture construction smaller than its parsed wire data. */
            yyjson_mut_obj_add_val(fragment, type, "args", yyjson_mut_raw(fragment, vector));
        }
        char *json = chunk_reseal_fixture(&fixture, index, fragment), error[256];
        ASSERT_NOT_NULL(json);
        yyjson_mut_val *budget = yyjson_mut_obj_get(yyjson_mut_doc_get_root(index), "budgets");
        ASSERT_TRUE(yyjson_mut_get_uint(yyjson_mut_obj_get(budget, "expanded_bytes")) <
                    32U * 1024U * 1024U);
        ASSERT_EQ(yyjson_mut_arr_size(types), target + 1);
        CBMCompilerFacts *facts = chunk_parse(&fixture, json, error);
        if (phase) {
            ASSERT_NULL(facts);
            ASSERT_TRUE(strstr(error, "type projection budget") != NULL);
        } else {
            ASSERT_NOT_NULL(facts);
            ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
            cbm_compiler_facts_free(facts);
        }
        free(json);
    }
    free(vector);
    yyjson_mut_doc_free(fragment);
    yyjson_mut_doc_free(index);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_chunks_only_actual_alias_conflicts_consume_projection_budget) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_fixture(&fixture));
    yyjson_mut_doc *index = chunk_mutable(fixture.json);
    ASSERT_NOT_NULL(index);
    yyjson_mut_doc *fragment = chunk_original_payload(&fixture, index);
    ASSERT_NOT_NULL(fragment);
    ASSERT_TRUE(sizeof(void *) == 4 || sizeof(void *) == 8);
    const size_t budget = 64U * 1024U * 1024U, refs = 131072;
    /* Calibrate the boundary to the arena's current doubling policy. The last
     * tuple opens a block without requiring another large allocation after it.
     * Both supported pointer widths exercise the unchanged 64 MiB limit. */
    size_t tuples = sizeof(void *) == 8 ? 28 : 59;
    size_t blocks = sizeof(void *) == 8 ? 63 : 127;
    size_t arena_bytes = blocks * (refs + 1) * sizeof(const CBMType *) +
                         CBM_ARENA_DEFAULT_BLOCK_SIZE;
    size_t qn_length = CBM_ARENA_DEFAULT_BLOCK_SIZE;
    char *target_qn = malloc(qn_length + 1);
    ASSERT_NOT_NULL(target_qn);
    memset(target_qn, 'p', qn_length);
    memcpy(target_qn + qn_length - 7, ".Target", 8);
    /* A long QN fills the old opening block before its name is copied.
     * Include the child's owned target copy and leave 32 KiB for tables. */
    size_t catalogue_strings = ((qn_length + 8) & ~(size_t)7) + 8;
    size_t owned_strings = catalogue_strings + qn_length + 1;
    size_t site_bytes = 2 * (sizeof(CBMCompilerSite) + sizeof(void *)) +
                        2 * (3 * sizeof(void *) + 2 * sizeof(uint32_t));
    ASSERT_TRUE(arena_bytes + owned_strings + 32768 < budget);
    size_t sites_count =
        ((budget - arena_bytes - owned_strings - 32768) / site_bytes) & ~(size_t)1;
    ASSERT_TRUE(sites_count > 100 && sites_count <= 100000);

    size_t prefix = strlen(fixture.source), length = prefix + 2 + sites_count * 2 + 3;
    char *source = malloc(length + 1);
    ASSERT_NOT_NULL(source);
    memcpy(source, fixture.source, prefix);
    memcpy(source + prefix, "/*", 2);
    memset(source + prefix + 2, 'x', sites_count * 2);
    memcpy(source + length - 3, "*/\n", 4);
    ASSERT_TRUE(chunk_write(TH_PATH(fixture.root, "fixture.go"), source, length));
    cbm_sha256_hex(source, length, fixture.hash);
    fixture.input.byte_length = length;
    uint32_t name = (uint32_t)(strstr(source, "Target") - source);
    char properties[256];
    snprintf(properties, sizeof(properties),
        "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
        "\"source_sha256\":\"%s\"}", name, name + 6, fixture.hash);
    cbm_gbuf_free(fixture.graph);
    fixture.graph = cbm_gbuf_new("fixture", fixture.root);
    ASSERT_NOT_NULL(fixture.graph);
    ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Function", "Target", target_qn,
                                      "fixture.go", 1, 1, properties) > 0);
    yyjson_mut_val *file = yyjson_mut_arr_get(
        yyjson_mut_obj_get(yyjson_mut_doc_get_root(index), "files"), 0);
    chunk_string(index, file, "sha256", fixture.hash);
    chunk_uint(index, file, "byte_length", length);
    yyjson_mut_val *payload = yyjson_mut_doc_get_root(fragment);
    yyjson_mut_val *declaration = yyjson_mut_obj_get(
        yyjson_mut_arr_get(yyjson_mut_obj_get(payload, "Symbols"), 0), "declaration");
    chunk_string(fragment, declaration, "sha256", fixture.hash);

    size_t vector_length = refs * 2 + 1;
    char *vector = malloc(vector_length + 1);
    ASSERT_NOT_NULL(vector);
    vector[0] = '[';
    for (size_t i = 0; i < refs; i++) {
        vector[1 + i * 2] = '0';
        vector[2 + i * 2] = i + 1 == refs ? ']' : ',';
    }
    vector[vector_length] = '\0';
    yyjson_mut_val *types = yyjson_mut_obj_get(payload, "Types");
    for (size_t i = 0; i < tuples; i++) {
        yyjson_mut_val *type = yyjson_mut_arr_add_obj(fragment, types);
        yyjson_mut_obj_add_uint(fragment, type, "id", i + 2);
        yyjson_mut_obj_add_str(fragment, type, "kind", "tuple");
        yyjson_mut_obj_add_val(fragment, type, "args", yyjson_mut_raw(fragment, vector));
    }
    yyjson_mut_val *sites = yyjson_mut_obj_get(payload, "Sites");
    yyjson_mut_val *prototype = yyjson_mut_val_mut_copy(fragment, yyjson_mut_arr_get(sites, 0));
    ASSERT_NOT_NULL(prototype);
    chunk_string(fragment, prototype, "sha256", fixture.hash);
    yyjson_mut_arr_clear(sites);
    for (size_t i = 0; i < sites_count; i++) {
        yyjson_mut_val *site = yyjson_mut_val_mut_copy(fragment, prototype);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(prefix + 2 + (i / 2) * 4 + i % 2);
        chunk_uint(fragment, site, "start", start);
        chunk_uint(fragment, site, "end", (uint32_t)(prefix + 2 + (i / 2) * 4 + 3));
        chunk_uint(fragment, site, "callee_start", start);
        chunk_uint(fragment, site, "callee_end", start + 1);
        yyjson_mut_arr_add_val(sites, site);
    }
    for (unsigned conflict = 0; conflict < 2; conflict++) {
        if (conflict) {
            for (size_t i = 0; i < sites_count; i += 2) {
                yyjson_mut_val *site = yyjson_mut_arr_get(sites, i);
                uint32_t alias = (uint32_t)(prefix + 2 + (i / 2) * 4 + 1);
                chunk_uint(fragment, site, "callee_start", alias);
                chunk_uint(fragment, site, "callee_end", alias + 1);
            }
        }
        char *json = chunk_reseal_fixture(&fixture, index, fragment), error[256];
        ASSERT_NOT_NULL(json);
        yyjson_mut_val *budgets = yyjson_mut_obj_get(yyjson_mut_doc_get_root(index), "budgets");
        ASSERT_TRUE(yyjson_mut_get_uint(yyjson_mut_obj_get(budgets, "expanded_bytes")) <
                    32U * 1024U * 1024U);
        CBMCompilerFacts *facts = chunk_parse(&fixture, json, error);
        if (conflict) {
            ASSERT_NULL(facts);
            ASSERT_STR_EQ(error, "chunk conflict projection budget exceeded");
        } else {
            if (!facts)
                fprintf(stderr, "no-conflict projection rejected: %s\n", error);
            ASSERT_NOT_NULL(facts);
            ASSERT_EQ(cbm_compiler_facts_count(facts), sites_count);
            const CBMCompilerFacts *view = NULL;
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(
                facts, "fixture.go", &view, error, sizeof(error)));
            const CBMCompilerSite *site = cbm_compiler_facts_find(
                view, "fixture.go", fixture.hash, (uint32_t)prefix + 2, (uint32_t)prefix + 3);
            ASSERT_NOT_NULL(site);
            ASSERT_STR_EQ(site->target_qn, target_qn);
            cbm_compiler_facts_release_file(facts);
            ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
            cbm_compiler_facts_free(facts);
        }
        free(json);
    }
    free(vector);
    free(source);
    free(target_qn);
    yyjson_mut_doc_free(fragment);
    yyjson_mut_doc_free(index);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_chunks_late_source_and_chunk_changes_fail_closed) {
    for (unsigned mode = 0; mode < 4; mode++) {
        ChunkFixture fixture;
        ASSERT_TRUE(chunk_fixture(&fixture));
        char error[256];
        CBMCompilerFacts *facts = chunk_parse(&fixture, fixture.json, error);
        ASSERT_NOT_NULL(facts);
        const CBMCompilerFacts *view = NULL;
        if (mode >= 2) {
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(
                facts, "fixture.go", &view, error, sizeof(error)));
            cbm_compiler_facts_release_file(facts);
        }
        if (mode % 2 == 0) {
            ASSERT_EQ(th_write_file(TH_PATH(fixture.root, "fixture.go"), "package changed\n"), 0);
        } else {
            yyjson_doc *doc = yyjson_read(fixture.json, strlen(fixture.json), 0);
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *chunk = yyjson_arr_get(yyjson_obj_get(root, "chunks"), 0);
            const char *name = yyjson_get_str(yyjson_obj_get(
                yyjson_arr_get(yyjson_obj_get(chunk, "fragments"), 0), "file"));
            ASSERT_TRUE(chunk_write(TH_PATH(fixture.root, name), "changed", 7));
            yyjson_doc_free(doc);
        }
        if (mode < 2)
            ASSERT_FALSE(cbm_compiler_facts_acquire_file(
                facts, "fixture.go", &view, error, sizeof(error)));
        else
            ASSERT_FALSE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
        ASSERT_TRUE(error[0] != '\0');
        ASSERT_FALSE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
        cbm_compiler_facts_free(facts);
        chunk_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_chunks_preserve_variant_consensus_and_aliases) {
    for (unsigned mode = 0; mode < 5; mode++) {
        ChunkFixture fixture;
        ASSERT_TRUE(chunk_fixture(&fixture));
        char *snapshot = test_compiler_facts_fixture_json(
            fixture.root, true, "fixture.go", fixture.hash);
        char *schema2 = snapshot ? test_compiler_facts_package_index(snapshot, fixture.root) : NULL;
        ASSERT_NOT_NULL(schema2);
        yyjson_mut_doc *doc = chunk_mutable(schema2);
        ASSERT_NOT_NULL(doc);
        ASSERT_TRUE(chunk_variant(&fixture, doc, mode));
        char *variants = yyjson_mut_write(doc, 0, NULL);
        char *json = variants ? test_compiler_facts_chunk_index(variants, fixture.root) : NULL;
        ASSERT_NOT_NULL(json);
        char error[256];
        CBMCompilerFacts *facts = chunk_parse(&fixture, json, error);
        ASSERT_NOT_NULL(facts);
        ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
        const CBMCompilerFacts *view = NULL;
        ASSERT_TRUE(cbm_compiler_facts_acquire_file(
            facts, "fixture.go", &view, error, sizeof(error)));
        const CBMCompilerSite *site = cbm_compiler_facts_find_occurrence(
            view, "fixture.go", fixture.hash, fixture.call, fixture.call + 8);
        ASSERT_NOT_NULL(site);
        if (mode == 0) {
            ASSERT_STR_EQ(site->target_qn, "fixture.Target");
        } else if (mode == 1) {
            ASSERT_STR_EQ(site->reason, "variant_site_missing");
            ASSERT_NULL(site->target_qn);
        } else {
            ASSERT_STR_EQ(site->reason, "variant_conflict");
            ASSERT_NULL(site->target_qn);
        }
        ASSERT_NOT_NULL(cbm_compiler_facts_find(
            view, "fixture.go", fixture.hash, fixture.call, fixture.call + 6));
        if (mode == 4)
            ASSERT_NOT_NULL(cbm_compiler_facts_find(
                view, "fixture.go", fixture.hash, fixture.call + 1, fixture.call + 6));
        cbm_compiler_facts_release_file(facts);
        ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
        cbm_compiler_facts_free(facts);
        free(json);
        free(variants);
        yyjson_mut_doc_free(doc);
        free(schema2);
        free(snapshot);
        chunk_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_chunks_monotonic_groups_and_skips) {
    for (unsigned skip = 0; skip < 2; skip++) {
        ChunkFixture fixture;
        ASSERT_TRUE(chunk_fixture(&fixture));
        CBMCompilerInput inputs[3];
        char hashes[3][65];
        char *json = chunk_three_files(&fixture, inputs, hashes), error[256];
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = cbm_compiler_facts_parse_chunk_index(
            json, strlen(json), fixture.root, inputs, 3, fixture.graph, fixture.root,
            error, sizeof(error));
        ASSERT_NOT_NULL(facts);
        ASSERT_EQ(cbm_compiler_facts_file_order(facts, "fixture.go"), 0);
        ASSERT_EQ(cbm_compiler_facts_file_order(facts, "second.go"), 0);
        ASSERT_EQ(cbm_compiler_facts_file_order(facts, "third.go"), 1);
        const CBMCompilerFacts *view = NULL, *same = NULL;
        if (!skip) {
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(
                facts, "fixture.go", &view, error, sizeof(error)));
            cbm_compiler_facts_release_file(facts);
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(
                facts, "second.go", &same, error, sizeof(error)));
            ASSERT_TRUE(same == view);
            cbm_compiler_facts_release_file(facts);
        }
        ASSERT_TRUE(cbm_compiler_facts_acquire_file(
            facts, "third.go", &view, error, sizeof(error)));
        ASSERT_NOT_NULL(view);
        cbm_compiler_facts_release_file(facts);
        if (skip) {
            ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
        } else {
            ASSERT_FALSE(cbm_compiler_facts_acquire_file(
                facts, "fixture.go", &view, error, sizeof(error)));
            ASSERT_TRUE(strstr(error, "backwards") != NULL);
        }
        cbm_compiler_facts_free(facts);
        free(json);
        chunk_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_chunks_parallel_admission_matches_serial_and_rejects_damage) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_fixture(&fixture));
    CBMCompilerInput inputs[3];
    char hashes[3][65], error[256];
    char *json = chunk_three_files(&fixture, inputs, hashes);
    ASSERT_NOT_NULL(json);
    size_t length = strlen(json), saved_budget = cbm_mem_budget();
    cbm_mem_set_budget_for_tests(512U * 1024U * 1024U);
    cbm_mem_set_charged_for_tests(1);
    CBMCompilerFacts *parallel = cbm_compiler_facts_parse_go_chunks(
        json, length, fixture.root, inputs, 3, fixture.graph, fixture.root, error, sizeof(error),
        false, 2, NULL);
    cbm_mem_set_budget_for_tests(1);
    CBMCompilerFacts *fallback = cbm_compiler_facts_parse_go_chunks(
        json, length, fixture.root, inputs, 3, fixture.graph, fixture.root, error, sizeof(error),
        false, 2, NULL);
    cbm_mem_set_budget_for_tests(saved_budget);
    cbm_mem_set_charged_for_tests(0);
    ASSERT_NOT_NULL(parallel);
    ASSERT_NOT_NULL(fallback);
    ASSERT_EQ(cbm_compiler_facts_count(parallel), 1);
    ASSERT_EQ(cbm_compiler_facts_count(fallback), cbm_compiler_facts_count(parallel));
    cbm_compiler_facts_free(parallel);
    cbm_compiler_facts_free(fallback);

    yyjson_doc *doc = yyjson_read(json, length, 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *chunks = yyjson_obj_get(yyjson_doc_get_root(doc), "chunks");
    yyjson_val *fragments = yyjson_obj_get(yyjson_arr_get(chunks, 1), "fragments");
    const char *file = yyjson_get_str(yyjson_obj_get(yyjson_arr_get(fragments, 0), "file"));
    ASSERT_NOT_NULL(file);
    ASSERT_TRUE(chunk_write(TH_PATH(fixture.root, file), "damaged", 7));
    cbm_mem_set_budget_for_tests(512U * 1024U * 1024U);
    cbm_mem_set_charged_for_tests(1);
    parallel = cbm_compiler_facts_parse_go_chunks(
        json, length, fixture.root, inputs, 3, fixture.graph, fixture.root, error, sizeof(error),
        false, 2, NULL);
    cbm_mem_set_budget_for_tests(saved_budget);
    cbm_mem_set_charged_for_tests(0);
    ASSERT_NULL(parallel);
    ASSERT_TRUE(strstr(error, "gzip length or digest differs") != NULL);
    yyjson_doc_free(doc);
    free(json);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_ts_chunks_dense_support_and_owned_catalogue) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_ts_fixture(&fixture));
    char error[256];
    CBMCompilerFacts *facts = chunk_ts_parse(&fixture, fixture.json, error);
    ASSERT_NOT_NULL(facts);
    ASSERT_TRUE(cbm_compiler_facts_is_chunk_index(facts));
    ASSERT_EQ(cbm_compiler_facts_count(facts), 1);
    ASSERT_EQ(cbm_compiler_facts_file_order(facts, "fixture.ts"), 0);
    CBMCompilerFacts *rebound = cbm_compiler_facts_rebind(
        facts, fixture.root, &fixture.input, 1, fixture.graph, error, sizeof(error));
    ASSERT_NOT_NULL(rebound);
    cbm_compiler_facts_free(facts);
    cbm_gbuf_free(fixture.graph);
    fixture.graph = NULL;
    free(fixture.json);
    fixture.json = NULL;
    const CBMCompilerFacts *view = NULL, *same = NULL;
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(
        rebound, "fixture.ts", &view, error, sizeof(error)));
    ASSERT_NOT_NULL(view);
    ASSERT_EQ(cbm_compiler_facts_count(view), 1);
    const CBMCompilerSite *site = cbm_compiler_facts_site(view, 0);
    ASSERT_NOT_NULL(site);
    ASSERT_STR_EQ(site->target_qn, "fixture.Target");
    ASSERT_EQ(site->start_byte, fixture.call);
    ASSERT_EQ(site->type->kind, CBM_TYPE_FUNC);
    ASSERT_NOT_NULL(site->type->data.func.return_types);
    ASSERT_STR_EQ(site->type->data.func.return_types[0]->data.builtin.name, "number");
    ASSERT_EQ(cbm_compiler_facts_type(view, 2)->kind, CBM_TYPE_BUILTIN);
    ASSERT_EQ(cbm_compiler_facts_type(view, 3)->kind, CBM_TYPE_UNKNOWN);
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMTypeRegistry registry;
    cbm_registry_init(&registry, &arena);
    cbm_registry_add_func(&registry, (CBMRegisteredFunc){
        .qualified_name = "fixture.Target", .short_name = "Target"});
    ASSERT_TRUE(cbm_compiler_facts_merge_registry(view, &registry, "fixture.ts"));
    cbm_compiler_facts_release_file(rebound);
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(
        rebound, "fixture.ts", &same, error, sizeof(error)));
    ASSERT_TRUE(view == same);
    cbm_compiler_facts_release_file(rebound);
    ASSERT_TRUE(cbm_compiler_facts_finish_files(rebound, error, sizeof(error)));
    cbm_compiler_facts_free(rebound);
    const CBMRegisteredFunc *function = cbm_registry_lookup_func(&registry, "fixture.Target");
    ASSERT_NOT_NULL(function);
    ASSERT_NOT_NULL(function->signature);
    ASSERT_STR_EQ(function->signature->data.func.return_types[0]->data.builtin.name, "number");
    cbm_arena_destroy(&arena);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_ts_chunks_contextual_callbacks_project_only_in_file_view) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_ts_fixture(&fixture));
    char *rich = test_compiler_facts_fixture_json(
        fixture.root, false, fixture.input.path, fixture.hash);
    yyjson_mut_doc *doc = rich ? chunk_mutable(rich) : NULL;
    free(rich);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *number = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "types"));
    yyjson_mut_obj_add_uint(doc, number, "id", 2);
    yyjson_mut_obj_add_str(doc, number, "kind", "primitive");
    yyjson_mut_obj_add_str(doc, number, "name", "number");
    yyjson_mut_val *site = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "sites"), 0);
    yyjson_mut_obj_remove_key(site, "arguments");
    yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_add_arr(doc, site, "arguments"), 1);
    yyjson_mut_obj_remove_key(site, "contextual_params");
    yyjson_mut_val *contexts = yyjson_mut_obj_add_arr(doc, site, "contextual_params");
    yyjson_mut_val *context = yyjson_mut_arr_add_obj(doc, contexts);
    yyjson_mut_obj_add_uint(doc, context, "argument", 0);
    yyjson_mut_obj_add_uint(doc, context, "type", 1);
    yyjson_mut_val *parameters = yyjson_mut_obj_add_arr(doc, context, "parameters");
    yyjson_mut_val *parameter = yyjson_mut_arr_add_obj(doc, parameters);
    yyjson_mut_obj_add_str(doc, parameter, "name", "value");
    yyjson_mut_obj_add_uint(doc, parameter, "type", 2);
    rich = yyjson_mut_write(doc, 0, NULL);
    char *index = rich ? test_compiler_facts_ts_chunk_index(rich, fixture.root) : NULL;
    ASSERT_NOT_NULL(index);
    char error[256];
    CBMCompilerFacts *facts = chunk_ts_parse(&fixture, index, error);
    ASSERT_NOT_NULL(facts);
    const CBMCompilerFacts *view = NULL;
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(
        facts, "fixture.ts", &view, error, sizeof(error)));
    ASSERT_NOT_NULL(view);
    const CBMCompilerSite *projected = cbm_compiler_facts_site(view, 0);
    ASSERT_NOT_NULL(projected);
    ASSERT_EQ(projected->contextual_param_count, 1);
    const CBMCompilerContextParams *callback = &projected->contextual_params[0];
    ASSERT_EQ(callback->argument, 0);
    ASSERT_EQ(callback->parameter_count, 1);
    ASSERT_STR_EQ(callback->param_names[0], "value");
    ASSERT_EQ(callback->param_types[0]->kind, CBM_TYPE_BUILTIN);
    ASSERT_STR_EQ(callback->param_types[0]->data.builtin.name, "number");
    cbm_compiler_facts_release_file(facts);
    ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
    cbm_compiler_facts_free(facts);
    free(index);
    free(rich);
    yyjson_mut_doc_free(doc);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_ts_chunks_reject_unclosed_global_rows_and_late_changes) {
    for (unsigned mode = 0; mode < 9; mode++) {
        ChunkFixture fixture;
        ASSERT_TRUE(chunk_ts_fixture(&fixture));
        char error[256];
        yyjson_mut_doc *doc = chunk_mutable(fixture.json);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
        yyjson_mut_val *chunk = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "chunks"), 0);
        if (mode == 0)
            yyjson_mut_arr_remove(yyjson_mut_obj_get(chunk, "types"), 1);
        else if (mode == 1)
            yyjson_mut_arr_remove(yyjson_mut_obj_get(chunk, "sites"), 0);
        else if (mode == 2)
            chunk_uint(doc, yyjson_mut_arr_get(yyjson_mut_obj_get(
                yyjson_mut_obj_get(root, "ledger"), "types"), 0), "offset", 1);
        else if (mode == 3)
            chunk_uint(doc, yyjson_mut_obj_get(root, "counts"), "raw_sites", 100001);
        else if (mode < 7) {
            const char *names[] = {"types", "symbols", "sites"};
            yyjson_mut_obj_remove_key(root, names[mode - 4]);
        }
        char *json = yyjson_mut_write(doc, 0, NULL);
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = chunk_ts_parse(&fixture, json, error);
        if (mode < 7) {
            ASSERT_NULL(facts);
            ASSERT_TRUE(error[0] != '\0');
        } else {
            ASSERT_NOT_NULL(facts);
            const CBMCompilerFacts *view = NULL;
            ASSERT_TRUE(cbm_compiler_facts_acquire_file(
                facts, "fixture.ts", &view, error, sizeof(error)));
            cbm_compiler_facts_release_file(facts);
            ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
            if (mode == 7) {
                char path[4096];
                snprintf(path, sizeof(path), "%s/facts.jsonl", fixture.root);
                size_t length;
                char *raw = chunk_read(path, &length);
                ASSERT_NOT_NULL(raw);
                raw[length - 1] = ' ';
                ASSERT_TRUE(chunk_write(path, raw, length));
                free(raw);
            } else {
                ASSERT_EQ(th_write_file(TH_PATH(fixture.root, "tsconfig.json"), "{}"), 0);
            }
            ASSERT_FALSE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
            ASSERT_FALSE(cbm_compiler_facts_acquire_file(
                facts, "fixture.ts", &view, error, sizeof(error)));
            ASSERT_NULL(view);
        }
        cbm_compiler_facts_free(facts);
        free(json);
        yyjson_mut_doc_free(doc);
        chunk_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_ts_chunks_context_identity_order_is_not_lexical) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_ts_fixture(&fixture));
    char *rich = test_compiler_facts_fixture_json(
        fixture.root, false, fixture.input.path, fixture.hash);
    yyjson_mut_doc *doc = rich ? chunk_mutable(rich) : NULL;
    free(rich);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *projects = yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "projects");
    yyjson_mut_val *first = yyjson_mut_arr_get(projects, 0);
    chunk_string(doc, first, "id", "config:zz");
    yyjson_mut_val *second = yyjson_mut_val_mut_copy(doc, first);
    chunk_string(doc, second, "id", "config:aa");
    yyjson_mut_arr_add_val(projects, second);
    for (size_t group = 0; group < 2; group++) {
        yyjson_mut_val *row = yyjson_mut_arr_get(
            yyjson_mut_obj_get(root, group ? "sites" : "symbols"), 0);
        yyjson_mut_val *contexts = yyjson_mut_obj_add_arr(doc, row, "contexts");
        yyjson_mut_arr_add_str(doc, contexts, "config:zz");
        yyjson_mut_arr_add_str(doc, contexts, "config:aa");
    }
    rich = yyjson_mut_write(doc, 0, NULL);
    char *index = rich ? test_compiler_facts_ts_chunk_index(rich, fixture.root) : NULL;
    ASSERT_NOT_NULL(index);
    char error[256];
    CBMCompilerFacts *facts = chunk_ts_parse(&fixture, index, error);
    ASSERT_NOT_NULL(facts);
    const CBMCompilerFacts *view = NULL;
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(
        facts, "fixture.ts", &view, error, sizeof(error)));
    ASSERT_NOT_NULL(view);
    cbm_compiler_facts_release_file(facts);
    ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
    cbm_compiler_facts_free(facts);
    free(index);
    free(rich);
    yyjson_mut_doc_free(doc);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_ts_chunks_rehashed_orphan_references_are_preflighted) {
    for (unsigned mode = 0; mode < 4; mode++) {
        ChunkFixture fixture;
        ASSERT_TRUE(chunk_ts_fixture(&fixture));
        char *rich = test_compiler_facts_fixture_json(
            fixture.root, false, fixture.input.path, fixture.hash);
        yyjson_mut_doc *doc = rich ? chunk_mutable(rich) : NULL;
        free(rich);
        ASSERT_NOT_NULL(doc);
        yyjson_mut_val *types = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "types");
        yyjson_mut_val *orphan = yyjson_mut_arr_add_obj(doc, types);
        yyjson_mut_obj_add_uint(doc, orphan, "id", 2);
        yyjson_mut_obj_add_str(doc, orphan, "kind", "unknown");
        yyjson_mut_val *row = mode == 1 ? yyjson_mut_arr_get(types, 0) : orphan;
        if (mode == 1 || mode == 2)
            yyjson_mut_obj_add_str(doc, row, "signature", "bad");
        else if (mode == 3) {
            yyjson_mut_val *callbacks = yyjson_mut_obj_add_arr(doc, row, "contextual_params");
            yyjson_mut_val *callback = yyjson_mut_arr_add_obj(doc, callbacks);
            yyjson_mut_val *parameters = yyjson_mut_obj_add_arr(doc, callback, "parameters");
            yyjson_mut_val *parameter = yyjson_mut_arr_add_obj(doc, parameters);
            yyjson_mut_obj_add_uint(doc, parameter, "type", 99999);
        }
        rich = yyjson_mut_write(doc, 0, NULL);
        char *index = rich ? test_compiler_facts_ts_chunk_index(rich, fixture.root) : NULL;
        ASSERT_NOT_NULL(index);
        char error[256];
        CBMCompilerFacts *facts = chunk_ts_parse(&fixture, index, error);
        if (mode) {
            ASSERT_NULL(facts);
            ASSERT_STR_EQ(error, "invalid TypeScript ledger reference");
        } else {
            ASSERT_NOT_NULL(facts);
            ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
        }
        cbm_compiler_facts_free(facts);
        free(index);
        free(rich);
        yyjson_mut_doc_free(doc);
        chunk_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_ts_chunks_analyzed_paths_preserve_javascript_order) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_ts_fixture(&fixture));
    const char *paths[] = {"fixture.ts", "\xee\x80\x80.ts", "\xf0\x90\x80\x80.ts"};
    char empty_hash[65];
    cbm_sha256_hex("", 0, empty_hash);
    char *rich = test_compiler_facts_fixture_json(
        fixture.root, false, fixture.input.path, fixture.hash);
    yyjson_mut_doc *doc = rich ? chunk_mutable(rich) : NULL;
    free(rich);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *files = yyjson_mut_obj_get(root, "files");
    CBMCompilerInput inputs[] = {fixture.input, {paths[1], empty_hash, 0},
                                {paths[2], empty_hash, 0}};
    for (size_t i = 1; i < 3; i++) {
        ASSERT_EQ(th_write_file(TH_PATH(fixture.root, paths[i]), ""), 0);
        yyjson_mut_val *file = yyjson_mut_arr_add_obj(doc, files);
        yyjson_mut_obj_add_strcpy(doc, file, "path", paths[i]);
        yyjson_mut_obj_add_strcpy(doc, file, "sha256", empty_hash);
    }
    yyjson_mut_val *project = yyjson_mut_arr_get(yyjson_mut_obj_get(
        yyjson_mut_obj_get(root, "context"), "projects"), 0);
    yyjson_mut_val *analyzed = yyjson_mut_obj_add_arr(doc, project, "analyzed_files");
    yyjson_mut_arr_add_str(doc, analyzed, paths[0]);
    /* JS UTF-16 order differs from the catalogue's UTF-8 byte order. */
    yyjson_mut_arr_add_str(doc, analyzed, paths[2]);
    yyjson_mut_arr_add_str(doc, analyzed, paths[1]);
    rich = yyjson_mut_write(doc, 0, NULL);
    char *index = rich ? test_compiler_facts_ts_chunk_index(rich, fixture.root) : NULL;
    ASSERT_NOT_NULL(index);
    char error[256];
    CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
        index, strlen(index), fixture.root, inputs, 3, fixture.graph, fixture.root,
        error, sizeof(error));
    ASSERT_NOT_NULL(facts);
    for (size_t i = 0; i < 3; i++) {
        const CBMCompilerFacts *view = NULL;
        ASSERT_EQ(cbm_compiler_facts_file_order(facts, paths[i]), i);
        ASSERT_TRUE(cbm_compiler_facts_acquire_file(
            facts, paths[i], &view, error, sizeof(error)));
        ASSERT_NOT_NULL(view);
        cbm_compiler_facts_release_file(facts);
    }
    ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
    cbm_compiler_facts_free(facts);
    yyjson_mut_doc *bad = chunk_mutable(index);
    ASSERT_NOT_NULL(bad);
    yyjson_mut_val *bad_context = yyjson_mut_obj_get(yyjson_mut_doc_get_root(bad), "context");
    yyjson_mut_val *bad_project = yyjson_mut_arr_get(yyjson_mut_obj_get(bad_context, "projects"), 0);
    yyjson_mut_val *bad_paths = yyjson_mut_obj_get(bad_project, "analyzed_files");
    const char *invalid_paths[][4] = {
        {paths[2], paths[2], "missing.ts", paths[0]},
        {paths[2], "missing.ts", paths[2], paths[0]},
        {paths[0], paths[2], paths[1], paths[0]},
    };
    const char *expected_errors[] = {"duplicate TypeScript context file",
                                     "TypeScript context file is outside discovery",
                                     "duplicate TypeScript context file"};
    for (size_t i = 0; i < 3; i++) {
        ASSERT_TRUE(yyjson_mut_arr_clear(bad_paths));
        for (size_t j = 0; j < 4; j++)
            ASSERT_TRUE(yyjson_mut_arr_add_str(bad, bad_paths, invalid_paths[i][j]));
        char *invalid = yyjson_mut_write(bad, 0, NULL);
        ASSERT_NOT_NULL(invalid);
        facts = cbm_compiler_facts_parse_ts_chunk_index(
            invalid, strlen(invalid), fixture.root, inputs, 3, fixture.graph, fixture.root,
            error, sizeof(error));
        ASSERT_NULL(facts);
        ASSERT_STR_EQ(error, expected_errors[i]);
        free(invalid);
    }
    yyjson_mut_doc_free(bad);
    free(index);
    free(rich);
    yyjson_mut_doc_free(doc);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_ts_chunks_cross_file_nominal_support_is_retained) {
    ChunkFixture fixture;
    ASSERT_TRUE(chunk_ts_fixture(&fixture));
    const char *second = "interface Item { value: number }\n";
    char second_hash[65];
    cbm_sha256_hex(second, strlen(second), second_hash);
    ASSERT_EQ(th_write_file(TH_PATH(fixture.root, "second.ts"), second), 0);
    char *rich = test_compiler_facts_fixture_json(
        fixture.root, false, fixture.input.path, fixture.hash);
    yyjson_mut_doc *doc = rich ? chunk_mutable(rich) : NULL;
    free(rich);
    ASSERT_NOT_NULL(doc);
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *file = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "files"));
    yyjson_mut_obj_add_str(doc, file, "path", "second.ts");
    yyjson_mut_obj_add_strcpy(doc, file, "sha256", second_hash);
    yyjson_mut_obj_add_uint(doc, file, "byte_length", strlen(second));
    yyjson_mut_val *types = yyjson_mut_obj_get(root, "types");
    yyjson_mut_val *number = yyjson_mut_arr_add_obj(doc, types);
    yyjson_mut_obj_add_uint(doc, number, "id", 2);
    yyjson_mut_obj_add_str(doc, number, "kind", "primitive");
    yyjson_mut_obj_add_str(doc, number, "name", "number");
    yyjson_mut_val *item = yyjson_mut_arr_add_obj(doc, types);
    yyjson_mut_obj_add_uint(doc, item, "id", 3);
    yyjson_mut_obj_add_str(doc, item, "kind", "object");
    yyjson_mut_obj_add_str(doc, item, "name", "Item");
    yyjson_mut_obj_add_str(doc, item, "package", "project:fixture");
    yyjson_mut_val *fields = yyjson_mut_obj_add_arr(doc, item, "fields");
    yyjson_mut_val *field = yyjson_mut_arr_add_obj(doc, fields);
    yyjson_mut_obj_add_str(doc, field, "name", "value");
    yyjson_mut_obj_add_uint(doc, field, "type", 2);
    yyjson_mut_val *decl = yyjson_mut_obj_add_obj(doc, item, "declaration");
    yyjson_mut_obj_add_str(doc, decl, "path", "second.ts");
    yyjson_mut_obj_add_strcpy(doc, decl, "sha256", second_hash);
    yyjson_mut_obj_add_uint(doc, decl, "start", 0);
    yyjson_mut_obj_add_uint(doc, decl, "end", strlen(second) - 1);
    yyjson_mut_obj_add_uint(doc, decl, "name_start", 10);
    yyjson_mut_obj_add_uint(doc, decl, "name_end", 14);
    yyjson_mut_obj_add_bool(doc, decl, "external", false);
    yyjson_mut_obj_add_bool(doc, decl, "excluded", false);
    yyjson_mut_val *symbol = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "symbols"));
    yyjson_mut_obj_add_uint(doc, symbol, "id", 2);
    yyjson_mut_obj_add_str(doc, symbol, "package_id", "project:fixture");
    yyjson_mut_obj_add_str(doc, symbol, "kind", "InterfaceDeclaration");
    yyjson_mut_obj_add_str(doc, symbol, "name", "Item");
    yyjson_mut_obj_add_uint(doc, symbol, "type", 0);
    yyjson_mut_obj_add_uint(doc, symbol, "declared_type", 3);
    yyjson_mut_obj_add_val(doc, symbol, "declaration", yyjson_mut_val_mut_copy(doc, decl));
    yyjson_mut_arr_add_uint(doc, yyjson_mut_obj_get(yyjson_mut_arr_get(types, 0), "returns"), 3);
    char properties[256];
    snprintf(properties, sizeof(properties),
        "{\"name_start_byte\":10,\"name_end_byte\":14,\"name_source_origin\":0,"
        "\"source_sha256\":\"%s\"}", second_hash);
    ASSERT_TRUE(cbm_gbuf_upsert_node(fixture.graph, "Interface", "Item", "fixture.Item",
                                      "second.ts", 1, 1, properties) > 0);
    rich = yyjson_mut_write(doc, 0, NULL);
    char *index = rich ? test_compiler_facts_ts_chunk_index(rich, fixture.root) : NULL;
    ASSERT_NOT_NULL(index);
    CBMCompilerInput inputs[] = {fixture.input, {"second.ts", second_hash, strlen(second)}};
    char error[256];
    CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
        index, strlen(index), fixture.root, inputs, 2, fixture.graph, fixture.root,
        error, sizeof(error));
    ASSERT_NOT_NULL(facts);
    cbm_gbuf_free(fixture.graph);
    fixture.graph = NULL;
    const CBMCompilerFacts *view = NULL;
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(
        facts, "fixture.ts", &view, error, sizeof(error)));
    const CBMCompilerSite *site = cbm_compiler_facts_site(view, 0);
    ASSERT_NOT_NULL(site);
    const CBMType *result = site->type->data.func.return_types[0];
    ASSERT_EQ(result->kind, CBM_TYPE_NAMED);
    ASSERT_STR_EQ(result->data.named.qualified_name, "fixture.Item");
    cbm_compiler_facts_release_file(facts);
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(
        facts, "second.ts", &view, error, sizeof(error)));
    ASSERT_EQ(cbm_compiler_facts_count(view), 0);
    cbm_compiler_facts_release_file(facts);
    ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
    cbm_compiler_facts_free(facts);
    free(index);
    free(rich);
    yyjson_mut_doc_free(doc);
    chunk_fixture_free(&fixture);
    PASS();
}

TEST(compiler_ts_chunks_production_ledger_matches_schema1) {
    const char *root = getenv("CBM_TEST_TS_FILE_INDEX_ROOT");
    const char *schema_path = getenv("CBM_TEST_TS_FILE_INDEX_SCHEMA1");
    const char *index_path = getenv("CBM_TEST_TS_FILE_INDEX_JSON");
    const char *directory = getenv("CBM_TEST_TS_FILE_INDEX_DIR");
    if (!root && !schema_path && !index_path && !directory)
        PASS();
    ASSERT_NOT_NULL(root);
    ASSERT_NOT_NULL(schema_path);
    ASSERT_NOT_NULL(index_path);
    ASSERT_NOT_NULL(directory);
    size_t schema_length = 0, index_length = 0;
    char *schema_json = chunk_read(schema_path, &schema_length);
    char *index_json = chunk_read(index_path, &index_length);
    ASSERT_NOT_NULL(schema_json);
    ASSERT_NOT_NULL(index_json);
    yyjson_doc *schema = yyjson_read(schema_json, schema_length, 0);
    yyjson_doc *index = yyjson_read(index_json, index_length, 0);
    yyjson_val *sroot = yyjson_doc_get_root(schema), *iroot = yyjson_doc_get_root(index);
    yyjson_val *files = yyjson_obj_get(iroot, "files");
    size_t count = yyjson_arr_size(files);
    ASSERT_TRUE(count > 0);
    CBMCompilerInput *inputs = calloc(count, sizeof(*inputs));
    ASSERT_NOT_NULL(inputs);
    for (size_t i = 0; i < count; i++) {
        yyjson_val *file = yyjson_arr_get(files, i);
        const char *relative = yyjson_get_str(yyjson_obj_get(file, "path"));
        ASSERT_NOT_NULL(relative);
        char source_path[4096], hash[65];
        snprintf(source_path, sizeof(source_path), "%s/%s", root, relative);
        size_t source_length = 0;
        char *source = chunk_read(source_path, &source_length);
        ASSERT_NOT_NULL(source);
        cbm_sha256_hex(source, source_length, hash);
        free(source);
        ASSERT_STR_EQ(hash, yyjson_get_str(yyjson_obj_get(file, "sha256")));
        inputs[i] = (CBMCompilerInput){yyjson_get_str(yyjson_obj_get(file, "path")),
            yyjson_get_str(yyjson_obj_get(file, "sha256")),
            source_length};
    }
    char path[4096];
    snprintf(path, sizeof(path), "%s/facts.jsonl", directory);
    size_t ledger_length = 0;
    char *ledger = chunk_read(path, &ledger_length);
    ASSERT_NOT_NULL(ledger);
    const char *names[] = {"types", "symbols", "sites"};
    size_t offset = 0;
    for (size_t group = 0; group < 3; group++) {
        yyjson_val *rows = yyjson_obj_get(sroot, names[group]);
        yyjson_val *descriptors = yyjson_obj_get(yyjson_obj_get(iroot, "ledger"), names[group]);
        ASSERT_EQ(yyjson_arr_size(rows), yyjson_arr_size(descriptors));
        for (size_t i = 0; i < yyjson_arr_size(rows); i++) {
            yyjson_val *descriptor = yyjson_arr_get(descriptors, i);
            size_t bytes = (size_t)yyjson_get_uint(yyjson_obj_get(descriptor, "byte_length"));
            ASSERT_EQ(yyjson_get_uint(yyjson_obj_get(descriptor, "offset")), offset);
            ASSERT_TRUE(bytes > 0 && offset + bytes <= ledger_length);
            yyjson_doc *record = yyjson_read(ledger + offset, bytes, 0);
            ASSERT_NOT_NULL(record);
            yyjson_val *row = yyjson_doc_get_root(record);
            if (!group)
                row = yyjson_obj_get(row, "row");
            ASSERT_TRUE(yyjson_equals(yyjson_arr_get(rows, i), row));
            yyjson_doc_free(record);
            offset += bytes;
        }
    }
    ASSERT_EQ(offset, ledger_length);
    cbm_gbuf_t *graph = cbm_gbuf_new("controlled-ts-file-index", root);
    ASSERT_NOT_NULL(graph);
    char error[256];
    CBMCompilerFacts *baseline = cbm_compiler_facts_parse(
        schema_json, schema_length, root, "typescript", inputs, count, graph, error, sizeof(error));
    ASSERT_NOT_NULL(baseline);
    CBMCompilerFacts *facts = cbm_compiler_facts_parse_ts_chunk_index(
        index_json, index_length, root, inputs, count, graph, directory, error, sizeof(error));
    if (!facts)
        fprintf(stderr, "production TypeScript file index rejected: %s\n", error);
    ASSERT_NOT_NULL(facts);
    ASSERT_EQ(cbm_compiler_facts_count(facts), cbm_compiler_facts_count(baseline));
    size_t consumed = 0;
    cbm_gbuf_free(graph);
    for (size_t i = 0; i < count; i++) {
        const CBMCompilerFacts *view = NULL;
        ASSERT_EQ(cbm_compiler_facts_file_order(facts, inputs[i].path), i);
        ASSERT_TRUE(cbm_compiler_facts_acquire_file(
            facts, inputs[i].path, &view, error, sizeof(error)));
        ASSERT_NOT_NULL(view);
        consumed += cbm_compiler_facts_count(view);
        for (size_t j = 0; j < cbm_compiler_facts_count(view); j++) {
            const CBMCompilerSite *site = cbm_compiler_facts_site(view, j);
            const CBMCompilerSite *original = cbm_compiler_facts_find_occurrence(
                baseline, site->path, site->sha256, site->start_byte, site->end_byte);
            ASSERT_NOT_NULL(original);
            ASSERT_STR_EQ(site->dispatch, original->dispatch);
            ASSERT_EQ(site->type->kind, original->type->kind);
            ASSERT_EQ(site->signature->kind, original->signature->kind);
        }
        cbm_compiler_facts_release_file(facts);
    }
    ASSERT_EQ(consumed, cbm_compiler_facts_count(baseline));
    ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
    cbm_compiler_facts_free(facts);
    cbm_compiler_facts_free(baseline);
    free(inputs);
    free(ledger);
    free(schema_json);
    free(index_json);
    yyjson_doc_free(schema);
    yyjson_doc_free(index);
    PASS();
}

SUITE(compiler_chunks) {
    RUN_TEST(compiler_chunks_owned_catalogue_and_scoped_lifetime);
    RUN_TEST(compiler_chunks_probe_selects_unique_root_project);
    RUN_TEST(compiler_chunks_reject_ledger_membership_and_gzip_changes);
    RUN_TEST(compiler_chunks_reject_rehashed_local_references_and_metadata);
    RUN_TEST(compiler_chunks_raw_compliance_does_not_override_projection_budget);
    RUN_TEST(compiler_chunks_only_actual_alias_conflicts_consume_projection_budget);
    RUN_TEST(compiler_chunks_late_source_and_chunk_changes_fail_closed);
    RUN_TEST(compiler_chunks_preserve_variant_consensus_and_aliases);
    RUN_TEST(compiler_chunks_monotonic_groups_and_skips);
    RUN_TEST(compiler_chunks_parallel_admission_matches_serial_and_rejects_damage);
    RUN_TEST(compiler_ts_chunks_dense_support_and_owned_catalogue);
    RUN_TEST(compiler_ts_chunks_contextual_callbacks_project_only_in_file_view);
    RUN_TEST(compiler_ts_chunks_reject_unclosed_global_rows_and_late_changes);
    RUN_TEST(compiler_ts_chunks_context_identity_order_is_not_lexical);
    RUN_TEST(compiler_ts_chunks_rehashed_orphan_references_are_preflighted);
    RUN_TEST(compiler_ts_chunks_analyzed_paths_preserve_javascript_order);
    RUN_TEST(compiler_ts_chunks_cross_file_nominal_support_is_retained);
    RUN_TEST(compiler_ts_chunks_production_ledger_matches_schema1);
}
