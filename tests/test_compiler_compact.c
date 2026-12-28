#include "test_framework.h"
#include "test_helpers.h"
#include "foundation/mem_core.h"
#include "foundation/sha256.h"
#include "pipeline/compiler_facts.h"

#include <zlib.h>

extern char *test_compiler_facts_fixture_json(const char *, bool, const char *, const char *);
extern char *test_compiler_facts_package_index(const char *, const char *);
extern char *test_compiler_facts_chunk_index(const char *, const char *);

static const char *const compact_fields[7][20] = {
    {"Package", "Types", "Symbols", "Sites"},
    {"id", "path", "dir", "name", "for_test", "ill_typed", "errors"},
    {"id", "kind", "name", "package", "origin_symbol", "underlying", "elem", "key",
     "length", "direction", "receiver", "variadic", "params", "returns", "type_params",
     "args", "fields", "methods", "embeds"},
    {"name", "type", "package", "embedded"},
    {"id", "package_id", "package", "kind", "name", "internal", "type", "receiver",
     "declaration", "location_status"},
    {"path", "sha256", "start", "end", "name_start", "name_end"},
    {"path", "sha256", "package_id", "start", "end", "callee_start", "callee_end",
     "dispatch", "reason", "target_symbol", "target_package", "receiver", "type",
     "args", "arguments"}};

static yyjson_mut_doc *compact_mutable(const char *json, size_t length) {
    yyjson_doc *read = json ? yyjson_read(json, length, 0) : NULL;
    yyjson_mut_doc *doc = read ? yyjson_doc_mut_copy(read, NULL) : NULL;
    yyjson_doc_free(read);
    return doc;
}

static void compact_string(yyjson_mut_doc *doc, yyjson_mut_val *value, const char *key,
                           const char *text) {
    yyjson_mut_obj_remove_key(value, key);
    yyjson_mut_obj_add_strcpy(doc, value, key, text);
}

static void compact_uint(yyjson_mut_doc *doc, yyjson_mut_val *value, const char *key,
                         uint64_t number) {
    yyjson_mut_obj_remove_key(value, key);
    yyjson_mut_obj_add_uint(doc, value, key, number);
}

static bool compact_write(const char *path, const void *data, size_t size) {
    FILE *file = cbm_fopen(path, "wb");
    if (!file)
        return false;
    bool ok = fwrite(data, 1, size, file) == size;
    return fclose(file) == 0 && ok;
}

static char *compact_read(const char *path, size_t *size) {
    FILE *file = cbm_fopen(path, "rb");
    if (!file)
        return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long length = ftell(file);
    if (length <= 0 || length > 32 * 1024 * 1024 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    char *data = malloc((size_t)length + 1);
    bool ok = data && fread(data, 1, (size_t)length, file) == (size_t)length && !ferror(file);
    fclose(file);
    if (!ok) {
        free(data);
        return NULL;
    }
    data[length] = '\0';
    *size = (size_t)length;
    return data;
}

static char *compact_gzip(const char *raw, size_t length, size_t *size) {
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
    *size = (size_t)stream.total_out;
    deflateEnd(&stream);
    if (result != Z_STREAM_END) {
        free(data);
        return NULL;
    }
    return data;
}

static char *compact_inflate(const char *path, size_t expected) {
    size_t size = 0;
    char *compressed = compact_read(path, &size);
    char *raw = expected && expected <= 32U * 1024U * 1024U ? malloc(expected + 1) : NULL;
    z_stream stream = {0};
    bool opened = compressed && raw && inflateInit2(&stream, 16 + MAX_WBITS) == Z_OK;
    if (opened) {
        stream.next_in = (Bytef *)compressed;
        stream.avail_in = (uInt)size;
        stream.next_out = (Bytef *)raw;
        stream.avail_out = (uInt)expected + 1;
    }
    bool ok = opened && inflate(&stream, Z_FINISH) == Z_STREAM_END &&
              stream.total_out == expected && stream.total_in == size;
    if (opened)
        inflateEnd(&stream);
    free(compressed);
    if (!ok) {
        free(raw);
        return NULL;
    }
    raw[expected] = '\0';
    return raw;
}

/* This independent converter is test-only: production reads typed compact values. */
typedef struct {
    yyjson_mut_doc *doc;
    yyjson_mut_val *strings, *schemas;
    bool ok;
} CompactEncoder;

static yyjson_mut_val *compact_encode_record(CompactEncoder *, yyjson_mut_val *, unsigned);

static yyjson_mut_val *compact_encode_text(CompactEncoder *encoder, yyjson_mut_val *value) {
    if (!yyjson_mut_is_str(value)) {
        encoder->ok = false;
        return NULL;
    }
    size_t count = yyjson_mut_arr_size(encoder->strings), index = count;
    for (size_t i = 0; i < count; i++) {
        if (yyjson_mut_equals(value, yyjson_mut_arr_get(encoder->strings, i))) {
            index = i;
            break;
        }
    }
    if (index == count)
        yyjson_mut_arr_add_val(encoder->strings, yyjson_mut_val_mut_copy(encoder->doc, value));
    return yyjson_mut_sint(encoder->doc, -(int64_t)index - 1);
}

/* A nonnegative return selects record arrays; -2 selects text arrays. */
static int compact_array_family(unsigned family, unsigned slot) {
    if (family == 0 && slot >= 1)
        return slot == 1 ? 2 : slot == 2 ? 4 : 6;
    if (family == 1 && slot == 6)
        return -2;
    if (family == 2 && (slot == 16 || slot == 17))
        return 3;
    return -1;
}

static yyjson_mut_val *compact_encode_field(CompactEncoder *encoder, yyjson_mut_val *value,
                                            unsigned family, unsigned slot) {
    if (yyjson_mut_is_str(value))
        return compact_encode_text(encoder, value);
    if (yyjson_mut_is_obj(value))
        return compact_encode_record(encoder, value, family == 0 ? 1 : 5);
    if (yyjson_mut_is_arr(value)) {
        yyjson_mut_val *array = yyjson_mut_arr(encoder->doc);
        yyjson_mut_arr_add_sint(encoder->doc, array, -1);
        int child = compact_array_family(family, slot);
        size_t i, count;
        yyjson_mut_val *item;
        yyjson_mut_arr_foreach(value, i, count, item) {
            yyjson_mut_val *encoded =
                child >= 0 ? compact_encode_record(encoder, item, (unsigned)child)
                : child == -2 ? compact_encode_text(encoder, item)
                              : yyjson_mut_val_mut_copy(encoder->doc, item);
            if (!encoded) {
                encoder->ok = false;
                return NULL;
            }
            yyjson_mut_arr_add_val(array, encoded);
        }
        return array;
    }
    if (yyjson_mut_is_sint(value) && yyjson_mut_get_sint(value) < 0) {
        yyjson_mut_val *array = yyjson_mut_arr(encoder->doc);
        yyjson_mut_arr_add_sint(encoder->doc, array, -2);
        yyjson_mut_arr_add_sint(encoder->doc, array, yyjson_mut_get_sint(value));
        return array;
    }
    return yyjson_mut_val_mut_copy(encoder->doc, value);
}

static yyjson_mut_val *compact_encode_record(CompactEncoder *encoder, yyjson_mut_val *value,
                                             unsigned family) {
    if (!yyjson_mut_is_obj(value) || family >= 7) {
        encoder->ok = false;
        return NULL;
    }
    yyjson_mut_val *signature = yyjson_mut_arr(encoder->doc);
    yyjson_mut_arr_add_uint(encoder->doc, signature, family);
    size_t fields = 0;
    for (unsigned slot = 0; compact_fields[family][slot]; slot++) {
        if (yyjson_mut_obj_get(value, compact_fields[family][slot])) {
            yyjson_mut_arr_add_uint(encoder->doc, signature, slot);
            fields++;
        }
    }
    if (fields != yyjson_mut_obj_size(value)) {
        encoder->ok = false;
        return NULL;
    }
    size_t index = yyjson_mut_arr_size(encoder->schemas);
    for (size_t i = 0; i < index; i++) {
        if (yyjson_mut_equals(signature, yyjson_mut_arr_get(encoder->schemas, i))) {
            index = i;
            break;
        }
    }
    if (index == yyjson_mut_arr_size(encoder->schemas))
        yyjson_mut_arr_add_val(encoder->schemas, signature);
    yyjson_mut_val *record = yyjson_mut_arr(encoder->doc);
    yyjson_mut_arr_add_uint(encoder->doc, record, index);
    for (unsigned slot = 0; compact_fields[family][slot]; slot++) {
        yyjson_mut_val *field = yyjson_mut_obj_get(value, compact_fields[family][slot]);
        if (field) {
            yyjson_mut_val *encoded = compact_encode_field(encoder, field, family, slot);
            if (!encoded) {
                encoder->ok = false;
                return NULL;
            }
            yyjson_mut_arr_add_val(record, encoded);
        }
    }
    return record;
}

static yyjson_mut_doc *compact_encode(yyjson_mut_doc *legacy) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc)
        return NULL;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "Key", "");
    yyjson_mut_obj_add_str(doc, root, "HelperSHA256", "");
    yyjson_mut_obj_add_str(doc, root, "PayloadSHA256", "");
    CompactEncoder encoder = {.doc = doc, .ok = true};
    encoder.strings = yyjson_mut_obj_add_arr(doc, root, "Strings");
    encoder.schemas = yyjson_mut_obj_add_arr(doc, root, "Schemas");
    yyjson_mut_val *body = yyjson_mut_obj(doc);
    for (size_t i = 0; i < 4; i++) {
        yyjson_mut_val *value = yyjson_mut_obj_get(yyjson_mut_doc_get_root(legacy),
                                                 compact_fields[0][i]);
        if (!value) {
            encoder.ok = false;
            break;
        }
        yyjson_mut_obj_add_val(doc, body, compact_fields[0][i],
                               yyjson_mut_val_mut_copy(doc, value));
    }
    yyjson_mut_val *record = encoder.ok ? compact_encode_record(&encoder, body, 0) : NULL;
    if (!record || !encoder.ok) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }
    yyjson_mut_obj_add_val(doc, root, "Root", record);
    return doc;
}

/* Seal exact raw bytes, including malformed-body vectors, without reparsing them. */
static char *compact_seal(const char *body, const char *key, const char *helper, size_t *size) {
    const char *suffix = strstr(body, ",\"Strings\":");
    if (!suffix)
        suffix = strstr(body, ",\"Package\":");
    if (!suffix)
        return NULL;
    const char *empty = "{\"Key\":\"\",\"HelperSHA256\":\"\",\"PayloadSHA256\":\"\"";
    size_t tail = strlen(suffix), prefix = strlen(empty);
    char *domain = malloc(prefix + tail + 1);
    if (!domain)
        return NULL;
    memcpy(domain, empty, prefix);
    memcpy(domain + prefix, suffix, tail + 1);
    char digest[65];
    cbm_sha256_hex(domain, prefix + tail, digest);
    free(domain);
    size_t capacity = prefix + tail + 193;
    char *raw = malloc(capacity);
    if (!raw)
        return NULL;
    int length = snprintf(raw, capacity,
        "{\"Key\":\"%s\",\"HelperSHA256\":\"%s\",\"PayloadSHA256\":\"%s\"%s",
        key, helper, digest, suffix);
    if (length < 0 || (size_t)length >= capacity) {
        free(raw);
        return NULL;
    }
    *size = (size_t)length;
    return raw;
}

static bool compact_publish(yyjson_mut_doc *index, yyjson_mut_val *descriptor,
                             const char *directory, const char *body) {
    yyjson_mut_val *root = yyjson_mut_doc_get_root(index);
    const char *key = yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "key"));
    const char *helper = yyjson_mut_get_str(
        yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "helper_sha256"));
    size_t raw_size = 0, gzip_size = 0;
    char *raw = compact_seal(body, key, helper, &raw_size);
    char *gzip = raw ? compact_gzip(raw, raw_size, &gzip_size) : NULL;
    const char *name = yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "file"));
    bool ok = gzip && compact_write(TH_PATH(directory, name), gzip, gzip_size);
    if (ok) {
        char digest[65];
        cbm_sha256_hex(raw, raw_size, digest);
        compact_string(index, descriptor, "raw_sha256", digest);
        compact_uint(index, descriptor, "raw_byte_length", raw_size);
        cbm_sha256_hex(gzip, gzip_size, digest);
        compact_string(index, descriptor, "sha256", digest);
        compact_uint(index, descriptor, "byte_length", gzip_size);
    }
    free(raw);
    free(gzip);
    return ok;
}

static void compact_recount(yyjson_mut_doc *doc) {
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *chunks = yyjson_mut_obj_get(root, "chunks");
    uint64_t raw = 0, gzip = 0;
    for (size_t i = 0; i < yyjson_mut_arr_size(chunks); i++) {
        yyjson_mut_val *fragments = yyjson_mut_obj_get(yyjson_mut_arr_get(chunks, i), "fragments");
        for (size_t j = 0; j < yyjson_mut_arr_size(fragments); j++) {
            yyjson_mut_val *fragment = yyjson_mut_arr_get(fragments, j);
            raw += yyjson_mut_get_uint(yyjson_mut_obj_get(fragment, "raw_byte_length"));
            gzip += yyjson_mut_get_uint(yyjson_mut_obj_get(fragment, "byte_length"));
        }
    }
    yyjson_mut_val *budget = yyjson_mut_obj_get(root, "budgets");
    compact_uint(doc, budget, "referenced_compressed_bytes", gzip);
    compact_uint(doc, budget, "expanded_bytes", raw);
    compact_uint(doc, budget, "encoded_bytes", raw * 2);
}

char *test_compiler_facts_compact_chunk_index(const char *json, const char *directory) {
    yyjson_mut_doc *doc = compact_mutable(json, json ? strlen(json) : 0);
    if (!doc)
        return NULL;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *chunks = yyjson_mut_obj_get(root, "chunks");
    bool ok = yyjson_mut_get_uint(yyjson_mut_obj_get(root, "schema")) == 3;
    for (size_t i = 0; ok && i < yyjson_mut_arr_size(chunks); i++) {
        yyjson_mut_val *chunk = yyjson_mut_arr_get(chunks, i);
        const char *old_key = yyjson_mut_get_str(yyjson_mut_obj_get(chunk, "key"));
        char identity[128], key[65];
        snprintf(identity, sizeof(identity), "chunk_index_v2:%s", old_key ? old_key : "");
        cbm_sha256_hex(identity, strlen(identity), key);
        compact_string(doc, chunk, "key", key);
        yyjson_mut_val *fragments = yyjson_mut_obj_get(chunk, "fragments");
        for (size_t j = 0; ok && j < yyjson_mut_arr_size(fragments); j++) {
            yyjson_mut_val *descriptor = yyjson_mut_arr_get(fragments, j);
            const char *file = yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "file"));
            size_t length = (size_t)yyjson_mut_get_uint(
                yyjson_mut_obj_get(descriptor, "raw_byte_length"));
            char *raw = compact_inflate(TH_PATH(directory, file), length);
            yyjson_mut_doc *legacy = raw ? compact_mutable(raw, length) : NULL;
            yyjson_mut_doc *encoded = legacy ? compact_encode(legacy) : NULL;
            char *body = encoded ? yyjson_mut_write(encoded, 0, NULL) : NULL;
            const char *package_key = yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "key"));
            char combined[132], digest[65], name[96];
            snprintf(combined, sizeof(combined), "%s:%s", key, package_key ? package_key : "");
            cbm_sha256_hex(combined, strlen(combined), digest);
            snprintf(name, sizeof(name), "chunk-%s.json.gz", digest);
            compact_string(doc, descriptor, "file", name);
            ok = body && compact_publish(doc, descriptor, directory, body);
            free(body);
            yyjson_mut_doc_free(encoded);
            yyjson_mut_doc_free(legacy);
            free(raw);
        }
    }
    compact_uint(doc, root, "schema", 4);
    compact_string(doc, root, "helper_version", "go-package-facts-5");
    compact_string(doc, root, "profile", "chunk_index_v2");
    compact_recount(doc);
    char *result = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
    yyjson_mut_doc_free(doc);
    return result;
}

typedef struct {
    char root[4096], hash[65];
    CBMCompilerInput input;
    cbm_gbuf_t *graph;
    char *schema2, *v1, *v2;
    uint32_t call, external_call;
} CompactFixture;

static bool compact_fixture(CompactFixture *fixture) {
    memset(fixture, 0, sizeof(*fixture));
    const char *source =
        "package fixture\nfunc Target() {}\nfunc Caller(){Target();reader.Read()}\n";
    if (!cbm_mkdir_p(".tmp-resolution-tests", 0755))
        return false;
    char pattern[] = ".tmp-resolution-tests/compiler-compact-XXXXXX";
    if (!cbm_mkdtemp(pattern) ||
        !cbm_canonical_path(pattern, fixture->root, sizeof(fixture->root)))
        return false;
    cbm_normalize_path_sep(fixture->root);
    if (th_write_file(TH_PATH(fixture->root, "fixture.go"), source) != 0)
        return false;
    cbm_sha256_hex(source, strlen(source), fixture->hash);
    fixture->input = (CBMCompilerInput){"fixture.go", fixture->hash, strlen(source)};
    fixture->call = (uint32_t)(strstr(source, "Target();") - source);
    fixture->external_call = (uint32_t)(strstr(source, "reader.Read()") - source);
    fixture->graph = cbm_gbuf_new("fixture", fixture->root);
    uint32_t name = (uint32_t)(strstr(source, "Target") - source);
    char properties[256];
    snprintf(properties, sizeof(properties),
        "{\"name_start_byte\":%u,\"name_end_byte\":%u,\"name_source_origin\":0,"
        "\"source_sha256\":\"%s\"}", name, name + 6, fixture->hash);
    if (!fixture->graph || !cbm_gbuf_upsert_node(fixture->graph, "Function", "Target",
        "fixture.Target", "fixture.go", 1, 1, properties))
        return false;
    char *json = test_compiler_facts_fixture_json(
        fixture->root, true, "fixture.go", fixture->hash);
    yyjson_mut_doc *doc = compact_mutable(json, json ? strlen(json) : 0);
    free(json);
    if (!doc)
        return false;
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    const char *types_json =
        "[{\"id\":1,\"kind\":\"signature\",\"params\":[2,3],\"returns\":[4,9]},"
        "{\"id\":2,\"kind\":\"pointer\",\"elem\":5},"
        "{\"id\":3,\"kind\":\"pointer\",\"elem\":5},"
        "{\"id\":4,\"kind\":\"struct\",\"fields\":[{\"name\":\"Next\",\"type\":8},"
        "{\"name\":\"Value\",\"type\":5}]},"
        "{\"id\":5,\"kind\":\"builtin\",\"name\":\"string\"},"
        "{\"id\":6,\"kind\":\"named\",\"name\":\"Reader\",\"package\":\"io\"},"
        "{\"id\":7,\"kind\":\"signature\",\"receiver\":6,\"params\":[5],\"returns\":[5]},"
        "{\"id\":8,\"kind\":\"pointer\",\"elem\":4},"
        "{\"id\":9,\"kind\":\"channel\",\"elem\":5,\"direction\":-1}]";
    yyjson_mut_doc *types = compact_mutable(types_json, strlen(types_json));
    yyjson_mut_obj_remove_key(root, "types");
    yyjson_mut_obj_add_val(doc, root, "types",
        yyjson_mut_val_mut_copy(doc, yyjson_mut_doc_get_root(types)));
    yyjson_mut_doc_free(types);
    yyjson_mut_val *symbol = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "symbols"));
    yyjson_mut_obj_add_uint(doc, symbol, "id", 2);
    yyjson_mut_obj_add_str(doc, symbol, "package", "io");
    yyjson_mut_obj_add_str(doc, symbol, "kind", "method");
    yyjson_mut_obj_add_str(doc, symbol, "name", "Read");
    yyjson_mut_obj_add_bool(doc, symbol, "internal", false);
    yyjson_mut_obj_add_uint(doc, symbol, "type", 7);
    yyjson_mut_obj_add_uint(doc, symbol, "receiver", 6);
    yyjson_mut_obj_add_str(doc, symbol, "location_status", "export_only");
    yyjson_mut_val *site = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_get(root, "sites"));
    yyjson_mut_obj_add_str(doc, site, "path", "fixture.go");
    yyjson_mut_obj_add_strcpy(doc, site, "sha256", fixture->hash);
    yyjson_mut_obj_add_str(doc, site, "package_id", "example.org/fixture");
    yyjson_mut_obj_add_uint(doc, site, "start", fixture->external_call);
    yyjson_mut_obj_add_uint(doc, site, "end", fixture->external_call + 13);
    yyjson_mut_obj_add_uint(doc, site, "callee_start", fixture->external_call);
    yyjson_mut_obj_add_uint(doc, site, "callee_end", fixture->external_call + 11);
    yyjson_mut_obj_add_str(doc, site, "dispatch", "static");
    yyjson_mut_obj_add_uint(doc, site, "target_symbol", 2);
    yyjson_mut_obj_add_str(doc, site, "target_package", "io");
    yyjson_mut_obj_add_uint(doc, site, "type", 7);
    yyjson_mut_obj_add_uint(doc, site, "receiver", 6);
    yyjson_mut_val *args = yyjson_mut_obj_add_arr(doc, site, "arguments");
    yyjson_mut_arr_add_uint(doc, args, 5);
    json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    fixture->schema2 = json ? test_compiler_facts_package_index(json, fixture->root) : NULL;
    free(json);
    fixture->v1 = fixture->schema2
        ? test_compiler_facts_chunk_index(fixture->schema2, fixture->root) : NULL;
    fixture->v2 = fixture->v1
        ? test_compiler_facts_compact_chunk_index(fixture->v1, fixture->root) : NULL;
    return fixture->v2 != NULL;
}

static void compact_fixture_free(CompactFixture *fixture) {
    cbm_gbuf_free(fixture->graph);
    free(fixture->schema2);
    free(fixture->v1);
    free(fixture->v2);
    if (fixture->root[0])
        th_rmtree(fixture->root);
}

static CBMCompilerFacts *compact_parse(CompactFixture *fixture, const char *json, bool v2,
                                       char error[256]) {
    if (v2)
        return cbm_compiler_facts_parse_compact_chunk_index(
            json, strlen(json), fixture->root, &fixture->input, 1, fixture->graph,
            fixture->root, error, 256);
    return cbm_compiler_facts_parse_chunk_index(json, strlen(json), fixture->root,
        &fixture->input, 1, fixture->graph, fixture->root, error, 256);
}

static bool compact_same_text(const char *a, const char *b) {
    return a == b || (a && b && strcmp(a, b) == 0);
}

static bool compact_same_type_at(const CBMType *a, const CBMType *b, unsigned depth);

static bool compact_same_types(const CBMType *const *a, const CBMType *const *b,
                                unsigned depth) {
    if (!a || !b)
        return a == b;
    for (size_t i = 0; a[i] || b[i]; i++) {
        if (!compact_same_type_at(a[i], b[i], depth + 1))
            return false;
    }
    return true;
}

static bool compact_same_names(const char *const *a, const char *const *b) {
    if (!a || !b)
        return a == b;
    for (size_t i = 0; a[i] || b[i]; i++) {
        if (!compact_same_text(a[i], b[i]))
            return false;
    }
    return true;
}

/* cbm_type_equal intentionally compares FUNC/STRUCT only by pointer identity. */
static bool compact_same_type_at(const CBMType *a, const CBMType *b, unsigned depth) {
    if (a == b)
        return true;
    if (!a || !b || a->kind != b->kind || depth >= 96)
        return false;
    switch (a->kind) {
    case CBM_TYPE_UNKNOWN:
        return true;
    case CBM_TYPE_BUILTIN:
        return compact_same_text(a->data.builtin.name, b->data.builtin.name);
    case CBM_TYPE_NAMED:
        return compact_same_text(a->data.named.qualified_name, b->data.named.qualified_name);
    case CBM_TYPE_POINTER:
        return compact_same_type_at(a->data.pointer.elem, b->data.pointer.elem, depth + 1);
    case CBM_TYPE_CHANNEL:
        return a->data.channel.direction == b->data.channel.direction &&
               compact_same_type_at(a->data.channel.elem, b->data.channel.elem, depth + 1);
    case CBM_TYPE_FUNC:
        return compact_same_names(a->data.func.param_names, b->data.func.param_names) &&
               compact_same_types(a->data.func.param_types, b->data.func.param_types, depth) &&
               compact_same_types(a->data.func.return_types, b->data.func.return_types, depth);
    case CBM_TYPE_STRUCT:
        return compact_same_names(a->data.struct_type.field_names, b->data.struct_type.field_names) &&
               compact_same_types(a->data.struct_type.field_types, b->data.struct_type.field_types, depth) &&
               compact_same_types(a->data.struct_type.embedded_types,
                                  b->data.struct_type.embedded_types, depth);
    default:
        return false;
    }
}

static bool compact_same_type(const CBMType *a, const CBMType *b) {
    return compact_same_type_at(a, b, 0);
}

static bool compact_same_site(const CBMCompilerSite *a, const CBMCompilerSite *b) {
    if (!a || !b)
        return false;
    if (!compact_same_text(a->path, b->path) || !compact_same_text(a->sha256, b->sha256) ||
        a->start_byte != b->start_byte || a->end_byte != b->end_byte ||
        a->callee_start_byte != b->callee_start_byte || a->callee_end_byte != b->callee_end_byte ||
        !compact_same_text(a->dispatch, b->dispatch) ||
        !compact_same_text(a->target_qn, b->target_qn) ||
        !compact_same_text(a->target_package, b->target_package) ||
        !compact_same_text(a->symbol_name, b->symbol_name) ||
        !compact_same_text(a->reason, b->reason) || a->external_symbol != b->external_symbol ||
        !compact_same_type(a->type, b->type) || !compact_same_type(a->signature, b->signature) ||
        !compact_same_type(a->receiver, b->receiver) ||
        a->contextual_param_count != b->contextual_param_count)
        return false;
    for (size_t i = 0; i < a->contextual_param_count; i++) {
        const CBMCompilerContextParams *x = &a->contextual_params[i], *y = &b->contextual_params[i];
        if (x->argument != y->argument || x->parameter_count != y->parameter_count)
            return false;
        for (size_t j = 0; j < x->parameter_count; j++) {
            if (!compact_same_text(x->param_names[j], y->param_names[j]) ||
                !compact_same_type(x->param_types[j], y->param_types[j]))
                return false;
        }
    }
    return true;
}

static void compact_remap_ref(yyjson_mut_val *value, size_t count) {
    if (value && yyjson_mut_get_uint(value))
        yyjson_mut_set_uint(value, count + 1 - yyjson_mut_get_uint(value));
}

static void compact_remap_types(yyjson_mut_doc *doc, yyjson_mut_val *payload) {
    yyjson_mut_val *types = yyjson_mut_obj_get(payload, "Types");
    size_t count = yyjson_mut_arr_size(types);
    yyjson_mut_val *reordered = yyjson_mut_arr(doc);
    const char *single[] = {"underlying", "elem", "key", "receiver"};
    const char *arrays[] = {"params", "returns", "type_params", "args", "embeds"};
    for (size_t i = count; i > 0; i--) {
        yyjson_mut_val *type = yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(types, i - 1));
        compact_uint(doc, type, "id", count + 1 - i);
        for (size_t j = 0; j < sizeof(single) / sizeof(single[0]); j++)
            compact_remap_ref(yyjson_mut_obj_get(type, single[j]), count);
        for (size_t j = 0; j < sizeof(arrays) / sizeof(arrays[0]); j++) {
            yyjson_mut_val *refs = yyjson_mut_obj_get(type, arrays[j]);
            for (size_t k = 0; k < yyjson_mut_arr_size(refs); k++)
                compact_remap_ref(yyjson_mut_arr_get(refs, k), count);
        }
        const char *members[] = {"fields", "methods"};
        for (size_t j = 0; j < 2; j++) {
            yyjson_mut_val *list = yyjson_mut_obj_get(type, members[j]);
            for (size_t k = 0; k < yyjson_mut_arr_size(list); k++)
                compact_remap_ref(yyjson_mut_obj_get(yyjson_mut_arr_get(list, k), "type"), count);
        }
        yyjson_mut_arr_add_val(reordered, type);
    }
    yyjson_mut_obj_remove_key(payload, "Types");
    yyjson_mut_obj_add_val(doc, payload, "Types", reordered);
    const char *collections[] = {"Symbols", "Sites"};
    for (size_t i = 0; i < 2; i++) {
        yyjson_mut_val *list = yyjson_mut_obj_get(payload, collections[i]);
        for (size_t j = 0; j < yyjson_mut_arr_size(list); j++) {
            yyjson_mut_val *record = yyjson_mut_arr_get(list, j);
            compact_remap_ref(yyjson_mut_obj_get(record, "type"), count);
            compact_remap_ref(yyjson_mut_obj_get(record, "receiver"), count);
            const char *arguments[] = {"args", "arguments"};
            for (size_t k = 0; k < 2; k++) {
                yyjson_mut_val *refs = yyjson_mut_obj_get(record, arguments[k]);
                for (size_t n = 0; n < yyjson_mut_arr_size(refs); n++)
                    compact_remap_ref(yyjson_mut_arr_get(refs, n), count);
            }
        }
    }
}

static bool compact_variant(CompactFixture *fixture, unsigned mode) {
    yyjson_mut_doc *doc = compact_mutable(fixture->schema2, strlen(fixture->schema2));
    yyjson_mut_val *root = doc ? yyjson_mut_doc_get_root(doc) : NULL;
    yyjson_mut_val *packages = yyjson_mut_obj_get(root, "packages");
    yyjson_mut_val *first = yyjson_mut_arr_get(packages, 0);
    yyjson_mut_val *old = yyjson_mut_obj_get(first, "fragment");
    const char *old_name = yyjson_mut_get_str(yyjson_mut_obj_get(old, "file"));
    size_t length = 0;
    char *raw = old_name ? compact_read(TH_PATH(fixture->root, old_name), &length) : NULL;
    yyjson_mut_doc *fragment = raw ? compact_mutable(raw, length) : NULL;
    free(raw);
    if (!fragment) {
        yyjson_mut_doc_free(doc);
        return false;
    }
    yyjson_mut_val *payload = yyjson_mut_doc_get_root(fragment);
    const char *id = "example.org/fixture [example.org/fixture.test]";
    char key[65], hash[65], name[96];
    cbm_sha256_hex(id, strlen(id), key);
    yyjson_mut_val *meta = yyjson_mut_obj_get(payload, "Package");
    compact_string(fragment, meta, "id", id);
    compact_string(fragment, meta, "for_test", "example.org/fixture");
    compact_remap_types(fragment, payload);
    yyjson_mut_val *sites = yyjson_mut_obj_get(payload, "Sites");
    for (size_t i = 0; i < yyjson_mut_arr_size(sites); i++)
        compact_string(fragment, yyjson_mut_arr_get(sites, i), "package_id", id);
    yyjson_mut_val *symbols = yyjson_mut_obj_get(payload, "Symbols");
    for (size_t i = 0; i < yyjson_mut_arr_size(symbols); i++) {
        yyjson_mut_val *symbol = yyjson_mut_arr_get(symbols, i);
        if (yyjson_mut_obj_get(symbol, "package_id"))
            compact_string(fragment, symbol, "package_id", id);
    }
    if (mode == 1)
        yyjson_mut_arr_remove_first(sites);
    else if (mode == 2)
        compact_string(fragment, yyjson_mut_arr_get(sites, 0), "dispatch", "function_value");
    else if (mode == 3)
        compact_uint(fragment, yyjson_mut_arr_get(sites, 0), "callee_start", fixture->call + 1);
    else if (mode == 4)
        compact_uint(fragment, yyjson_mut_arr_get(sites, 0), "type", 4);
    char *body = yyjson_mut_write(fragment, 0, NULL);
    const char *helper = yyjson_mut_get_str(
        yyjson_mut_obj_get(yyjson_mut_obj_get(root, "context"), "helper_sha256"));
    raw = body ? compact_seal(body, key, helper, &length) : NULL;
    free(body);
    snprintf(name, sizeof(name), "package-%s.json", key);
    bool ok = raw && compact_write(TH_PATH(fixture->root, name), raw, length);
    if (ok) {
        yyjson_mut_val *package = yyjson_mut_val_mut_copy(doc, first);
        compact_string(doc, package, "id", id);
        compact_string(doc, package, "for_test", "example.org/fixture");
        compact_string(doc, package, "key", key);
        yyjson_mut_obj_remove_key(package, "fragment");
        yyjson_mut_val *descriptor = yyjson_mut_obj_add_obj(doc, package, "fragment");
        yyjson_mut_obj_add_strcpy(doc, descriptor, "file", name);
        cbm_sha256_hex(raw, length, hash);
        yyjson_mut_obj_add_strcpy(doc, descriptor, "sha256", hash);
        yyjson_mut_obj_add_uint(doc, descriptor, "byte_length", length);
        yyjson_mut_obj_add_uint(doc, descriptor, "types", yyjson_mut_arr_size(
            yyjson_mut_obj_get(payload, "Types")));
        yyjson_mut_obj_add_uint(doc, descriptor, "symbols", yyjson_mut_arr_size(symbols));
        yyjson_mut_obj_add_uint(doc, descriptor, "sites", yyjson_mut_arr_size(sites));
        yyjson_mut_arr_add_val(packages, package);
        yyjson_mut_val *cache = yyjson_mut_obj_get(root, "cache");
        yyjson_mut_obj_add_strcpy(doc, yyjson_mut_obj_get(cache, "package_keys"), id, key);
        yyjson_mut_obj_add_val(doc, yyjson_mut_obj_get(cache, "package_files"), id,
            yyjson_mut_val_mut_copy(doc, yyjson_mut_obj_get(package, "files")));
        yyjson_mut_val *file = yyjson_mut_arr_get(yyjson_mut_obj_get(root, "files"), 0);
        yyjson_mut_arr_add_str(doc, yyjson_mut_obj_get(file, "package_ids"), id);
        yyjson_mut_val *summary = yyjson_mut_obj_get(root, "summary");
        compact_uint(doc, summary, "selected_packages", 2);
        compact_uint(doc, summary, "complete_packages", 2);
        char *schema2 = yyjson_mut_write(doc, 0, NULL);
        char *v1 = schema2 ? test_compiler_facts_chunk_index(schema2, fixture->root) : NULL;
        char *v2 = v1 ? test_compiler_facts_compact_chunk_index(v1, fixture->root) : NULL;
        ok = v2 != NULL;
        if (ok) {
            free(fixture->v1);
            free(fixture->v2);
            fixture->v1 = v1;
            fixture->v2 = v2;
        } else {
            free(v1);
            free(v2);
        }
        free(schema2);
    }
    free(raw);
    yyjson_mut_doc_free(fragment);
    yyjson_mut_doc_free(doc);
    return ok;
}

static yyjson_mut_val *compact_first_descriptor(yyjson_mut_doc *doc) {
    yyjson_mut_val *chunk = yyjson_mut_arr_get(
        yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "chunks"), 0);
    return yyjson_mut_arr_get(yyjson_mut_obj_get(chunk, "fragments"), 0);
}

static yyjson_mut_doc *compact_fragment(CompactFixture *fixture, yyjson_mut_val *descriptor) {
    const char *name = yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "file"));
    size_t length = (size_t)yyjson_mut_get_uint(yyjson_mut_obj_get(descriptor, "raw_byte_length"));
    char *raw = compact_inflate(TH_PATH(fixture->root, name), length);
    yyjson_mut_doc *doc = raw ? compact_mutable(raw, length) : NULL;
    free(raw);
    return doc;
}

static yyjson_mut_val *compact_slot(yyjson_mut_doc *doc, yyjson_mut_val *record, unsigned slot) {
    yyjson_mut_val *schemas = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "Schemas");
    yyjson_mut_val *schema = yyjson_mut_arr_get(schemas,
        (size_t)yyjson_mut_get_uint(yyjson_mut_arr_get(record, 0)));
    for (size_t i = 1; i < yyjson_mut_arr_size(schema); i++) {
        if (yyjson_mut_get_uint(yyjson_mut_arr_get(schema, i)) == slot)
            return yyjson_mut_arr_get(record, i);
    }
    return NULL;
}

TEST(compiler_compact_matches_v1_projection_and_keeps_local_ids) {
    CompactFixture fixture;
    ASSERT_TRUE(compact_fixture(&fixture));
    char error[256];
    CBMCompilerFacts *v1 = compact_parse(&fixture, fixture.v1, false, error);
    CBMCompilerFacts *v2 = compact_parse(&fixture, fixture.v2, true, error);
    ASSERT_NOT_NULL(v1);
    ASSERT_NOT_NULL(v2);
    ASSERT_EQ(cbm_compiler_facts_count(v1), 2);
    ASSERT_EQ(cbm_compiler_facts_count(v2), 2);
    const CBMCompilerFacts *old = NULL, *current = NULL;
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(v1, "fixture.go", &old, error, sizeof(error)));
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(v2, "fixture.go", &current, error, sizeof(error)));
    for (size_t i = 0; i < 2; i++)
        ASSERT_TRUE(compact_same_site(cbm_compiler_facts_site(old, i),
                                      cbm_compiler_facts_site(current, i)));
    const CBMCompilerFacts *views[] = {old, current};
    for (size_t i = 0; i < 2; i++) {
        const CBMCompilerSite *site = cbm_compiler_facts_find_occurrence(
            views[i], "fixture.go", fixture.hash, fixture.call, fixture.call + 8);
        ASSERT_NOT_NULL(site);
        ASSERT_STR_EQ(site->target_qn, "fixture.Target");
        ASSERT_EQ(site->type->kind, CBM_TYPE_FUNC);
        ASSERT_TRUE(cbm_type_is_unknown(site->signature));
        ASSERT_TRUE(cbm_type_is_unknown(site->receiver));
        ASSERT_NOT_NULL(site->type->data.func.param_types);
        ASSERT_NOT_NULL(site->type->data.func.param_types[0]);
        ASSERT_NOT_NULL(site->type->data.func.param_types[1]);
        ASSERT_NULL(site->type->data.func.param_types[2]);
        ASSERT_TRUE(site->type->data.func.param_types[0] !=
                    site->type->data.func.param_types[1]);
        ASSERT_TRUE(cbm_type_equal(site->type->data.func.param_types[0],
                                  site->type->data.func.param_types[1]));
        ASSERT_NOT_NULL(site->type->data.func.return_types);
        ASSERT_NOT_NULL(site->type->data.func.return_types[0]);
        ASSERT_NOT_NULL(site->type->data.func.return_types[1]);
        ASSERT_NULL(site->type->data.func.return_types[2]);
        ASSERT_EQ(site->type->data.func.return_types[1]->kind, CBM_TYPE_CHANNEL);
        ASSERT_EQ(site->type->data.func.return_types[1]->data.channel.direction, -1);
        ASSERT_NOT_NULL(cbm_compiler_facts_find(
            views[i], "fixture.go", fixture.hash, fixture.call, fixture.call + 6));
        site = cbm_compiler_facts_find_occurrence(views[i], "fixture.go", fixture.hash,
            fixture.external_call, fixture.external_call + 13);
        ASSERT_NOT_NULL(site);
        ASSERT_TRUE(site->external_symbol);
        ASSERT_STR_EQ(site->symbol_name, "Reader.Read");
        ASSERT_STR_EQ(site->target_package, "io");
        ASSERT_STR_EQ(site->dispatch, "static");
        ASSERT_NULL(site->target_qn);
        ASSERT_NULL(site->reason);
        ASSERT_EQ(site->type->kind, CBM_TYPE_FUNC);
        ASSERT_TRUE(cbm_type_is_unknown(site->signature));
        /* The external named receiver has neither a verified QN nor an underlying type. */
        ASSERT_TRUE(cbm_type_is_unknown(site->receiver));
        ASSERT_EQ(site->type->data.func.param_types[0]->kind, CBM_TYPE_BUILTIN);
        ASSERT_STR_EQ(site->type->data.func.param_types[0]->data.builtin.name, "string");
        ASSERT_NULL(site->type->data.func.param_types[1]);
        ASSERT_EQ(site->type->data.func.return_types[0]->kind, CBM_TYPE_BUILTIN);
        ASSERT_STR_EQ(site->type->data.func.return_types[0]->data.builtin.name, "string");
        ASSERT_NULL(site->type->data.func.return_types[1]);
        ASSERT_EQ(site->contextual_param_count, 0);
    }
    cbm_compiler_facts_release_file(v1);
    cbm_compiler_facts_release_file(v2);
    ASSERT_TRUE(cbm_compiler_facts_finish_files(v1, error, sizeof(error)));
    ASSERT_TRUE(cbm_compiler_facts_finish_files(v2, error, sizeof(error)));
    cbm_compiler_facts_free(v1);
    cbm_compiler_facts_free(v2);
    compact_fixture_free(&fixture);
    PASS();
}

TEST(compiler_compact_explicit_profile_and_owned_rebind) {
    CompactFixture fixture;
    ASSERT_TRUE(compact_fixture(&fixture));
    char error[256];
    ASSERT_NULL(compact_parse(&fixture, fixture.v2, false, error));
    ASSERT_NULL(compact_parse(&fixture, fixture.v1, true, error));
    ASSERT_NULL(cbm_compiler_facts_parse(fixture.v2, strlen(fixture.v2), fixture.root, "go",
        &fixture.input, 1, fixture.graph, error, sizeof(error)));
    ASSERT_NULL(cbm_compiler_facts_parse_index(fixture.v2, strlen(fixture.v2), fixture.root,
        &fixture.input, 1, fixture.graph, fixture.root, error, sizeof(error)));
    CBMCompilerFacts *original = compact_parse(&fixture, fixture.v2, true, error);
    ASSERT_NOT_NULL(original);
    CBMCompilerFacts *facts = cbm_compiler_facts_rebind(original, fixture.root, &fixture.input,
        1, fixture.graph, error, sizeof(error));
    ASSERT_NOT_NULL(facts);
    cbm_compiler_facts_free(original);
    cbm_gbuf_free(fixture.graph);
    fixture.graph = NULL;
    free(fixture.v2);
    fixture.v2 = NULL;
    const CBMCompilerFacts *view = NULL, *again = NULL;
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, "fixture.go", &view, error, sizeof(error)));
    const CBMCompilerSite *site = cbm_compiler_facts_find_occurrence(
        view, "fixture.go", fixture.hash, fixture.call, fixture.call + 8);
    ASSERT_NOT_NULL(site);
    ASSERT_STR_EQ(site->target_qn, "fixture.Target");
    ASSERT_EQ(site->type->kind, CBM_TYPE_FUNC);
    cbm_compiler_facts_release_file(facts);
    ASSERT_STR_EQ(site->target_qn, "fixture.Target");
    ASSERT_TRUE(cbm_compiler_facts_acquire_file(facts, "fixture.go", &again, error, sizeof(error)));
    ASSERT_TRUE(again == view);
    ASSERT_TRUE(site == cbm_compiler_facts_find_occurrence(
        again, "fixture.go", fixture.hash, fixture.call, fixture.call + 8));
    cbm_compiler_facts_release_file(facts);
    ASSERT_TRUE(cbm_compiler_facts_finish_files(facts, error, sizeof(error)));
    cbm_compiler_facts_free(facts);
    compact_fixture_free(&fixture);
    PASS();
}

TEST(compiler_compact_fragment_local_variants_match_v1) {
    for (unsigned mode = 0; mode < 5; mode++) {
        CompactFixture fixture;
        ASSERT_TRUE(compact_fixture(&fixture));
        ASSERT_TRUE(compact_variant(&fixture, mode));
        yyjson_mut_doc *index = compact_mutable(fixture.v2, strlen(fixture.v2));
        ASSERT_NOT_NULL(index);
        yyjson_mut_val *chunk = yyjson_mut_arr_get(
            yyjson_mut_obj_get(yyjson_mut_doc_get_root(index), "chunks"), 0);
        yyjson_mut_val *fragments = yyjson_mut_obj_get(chunk, "fragments");
        ASSERT_EQ(yyjson_mut_arr_size(fragments), 2);
        yyjson_mut_doc *first = compact_fragment(&fixture, yyjson_mut_arr_get(fragments, 0));
        yyjson_mut_doc *second = compact_fragment(&fixture, yyjson_mut_arr_get(fragments, 1));
        ASSERT_NOT_NULL(first);
        ASSERT_NOT_NULL(second);
        yyjson_mut_val *a = yyjson_mut_arr_get(yyjson_mut_obj_get(
            yyjson_mut_doc_get_root(first), "Strings"), 0);
        yyjson_mut_val *b = yyjson_mut_arr_get(yyjson_mut_obj_get(
            yyjson_mut_doc_get_root(second), "Strings"), 0);
        ASSERT_STR_EQ(yyjson_mut_get_str(a), "example.org/fixture");
        ASSERT_STR_EQ(yyjson_mut_get_str(b),
            "example.org/fixture [example.org/fixture.test]");
        yyjson_mut_val *a_types = compact_slot(first,
            yyjson_mut_obj_get(yyjson_mut_doc_get_root(first), "Root"), 1);
        yyjson_mut_val *b_types = compact_slot(second,
            yyjson_mut_obj_get(yyjson_mut_doc_get_root(second), "Root"), 1);
        ASSERT_EQ(yyjson_mut_get_uint(compact_slot(first,
            yyjson_mut_arr_get(a_types, 1), 0)), 1);
        size_t count = yyjson_mut_arr_size(a_types) - 1;
        ASSERT_EQ(yyjson_mut_get_uint(compact_slot(second,
            yyjson_mut_arr_get(b_types, count), 0)), count);
        yyjson_mut_doc_free(first);
        yyjson_mut_doc_free(second);
        yyjson_mut_doc_free(index);
        char error[256];
        CBMCompilerFacts *v1 = compact_parse(&fixture, fixture.v1, false, error);
        CBMCompilerFacts *v2 = compact_parse(&fixture, fixture.v2, true, error);
        ASSERT_NOT_NULL(v1);
        ASSERT_NOT_NULL(v2);
        ASSERT_EQ(cbm_compiler_facts_count(v1), 2);
        ASSERT_EQ(cbm_compiler_facts_count(v2), 2);
        const CBMCompilerFacts *old = NULL, *current = NULL;
        ASSERT_TRUE(cbm_compiler_facts_acquire_file(v1, "fixture.go", &old, error, sizeof(error)));
        ASSERT_TRUE(cbm_compiler_facts_acquire_file(v2, "fixture.go", &current, error, sizeof(error)));
        for (size_t i = 0; i < 2; i++)
            ASSERT_TRUE(compact_same_site(cbm_compiler_facts_site(old, i),
                                          cbm_compiler_facts_site(current, i)));
        const CBMCompilerFacts *views[] = {old, current};
        for (size_t i = 0; i < 2; i++) {
            const CBMCompilerSite *site = cbm_compiler_facts_find_occurrence(
                views[i], "fixture.go", fixture.hash, fixture.call, fixture.call + 8);
            ASSERT_NOT_NULL(site);
            ASSERT_TRUE(cbm_type_is_unknown(site->signature));
            ASSERT_TRUE(cbm_type_is_unknown(site->receiver));
            if (mode == 0) {
                ASSERT_STR_EQ(site->target_qn, "fixture.Target");
                ASSERT_NOT_NULL(site->type);
                ASSERT_EQ(site->type->kind, CBM_TYPE_FUNC);
                ASSERT_NOT_NULL(site->type->data.func.param_types);
                ASSERT_NOT_NULL(site->type->data.func.param_types[0]);
                ASSERT_NOT_NULL(site->type->data.func.param_types[1]);
                ASSERT_NULL(site->type->data.func.param_types[2]);
                ASSERT_TRUE(site->type->data.func.param_types[0] !=
                            site->type->data.func.param_types[1]);
                ASSERT_TRUE(cbm_type_equal(site->type->data.func.param_types[0],
                                          site->type->data.func.param_types[1]));
                ASSERT_EQ(site->type->data.func.return_types[1]->kind, CBM_TYPE_CHANNEL);
                ASSERT_EQ(site->type->data.func.return_types[1]->data.channel.direction, -1);
            } else {
                ASSERT_NULL(site->target_qn);
                ASSERT_TRUE(cbm_type_is_unknown(site->type));
                ASSERT_STR_EQ(site->reason, mode == 1 ? "variant_site_missing" : "variant_conflict");
            }
            ASSERT_NOT_NULL(cbm_compiler_facts_find(
                views[i], "fixture.go", fixture.hash, fixture.call, fixture.call + 6));
            if (mode == 3)
                ASSERT_NOT_NULL(cbm_compiler_facts_find(
                    views[i], "fixture.go", fixture.hash, fixture.call + 1, fixture.call + 6));
            site = cbm_compiler_facts_find_occurrence(views[i], "fixture.go", fixture.hash,
                fixture.external_call, fixture.external_call + 13);
            ASSERT_NOT_NULL(site);
            ASSERT_TRUE(site->external_symbol);
            ASSERT_STR_EQ(site->symbol_name, "Reader.Read");
            ASSERT_STR_EQ(site->target_package, "io");
            ASSERT_STR_EQ(site->dispatch, "static");
            ASSERT_NULL(site->target_qn);
            ASSERT_NULL(site->reason);
            ASSERT_EQ(site->type->kind, CBM_TYPE_FUNC);
            ASSERT_TRUE(cbm_type_is_unknown(site->signature));
            ASSERT_TRUE(cbm_type_is_unknown(site->receiver));
            ASSERT_EQ(site->type->data.func.param_types[0]->kind, CBM_TYPE_BUILTIN);
            ASSERT_STR_EQ(site->type->data.func.param_types[0]->data.builtin.name, "string");
            ASSERT_NULL(site->type->data.func.param_types[1]);
            ASSERT_EQ(site->type->data.func.return_types[0]->kind, CBM_TYPE_BUILTIN);
            ASSERT_STR_EQ(site->type->data.func.return_types[0]->data.builtin.name, "string");
            ASSERT_NULL(site->type->data.func.return_types[1]);
            ASSERT_EQ(site->contextual_param_count, 0);
        }
        cbm_compiler_facts_release_file(v1);
        cbm_compiler_facts_release_file(v2);
        ASSERT_TRUE(cbm_compiler_facts_finish_files(v1, error, sizeof(error)));
        ASSERT_TRUE(cbm_compiler_facts_finish_files(v2, error, sizeof(error)));
        cbm_compiler_facts_free(v1);
        cbm_compiler_facts_free(v2);
        compact_fixture_free(&fixture);
    }
    PASS();
}

static char *compact_replace(const char *text, const char *before, const char *after) {
    const char *where = strstr(text, before);
    if (!where)
        return NULL;
    size_t prefix = (size_t)(where - text), old = strlen(before), replacement = strlen(after);
    size_t length = strlen(text) - old + replacement;
    char *result = malloc(length + 1);
    if (result) {
        memcpy(result, text, prefix);
        memcpy(result + prefix, after, replacement);
        memcpy(result + prefix + replacement, where + old, strlen(where + old) + 1);
    }
    return result;
}

/* Every vector is sealed again, so rejection cannot be attributed to stale hashes. */
static char *compact_defect(yyjson_mut_doc *doc, unsigned mode) {
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *strings = yyjson_mut_obj_get(root, "Strings");
    yyjson_mut_val *schemas = yyjson_mut_obj_get(root, "Schemas");
    yyjson_mut_val *record = yyjson_mut_obj_get(root, "Root");
    yyjson_mut_val *package = compact_slot(doc, record, 0);
    yyjson_mut_val *types = compact_slot(doc, record, 1);
    yyjson_mut_val *sites = compact_slot(doc, record, 3);
    yyjson_mut_val *type = yyjson_mut_arr_get(types, 2);
    yyjson_mut_val *site = yyjson_mut_arr_get(sites, 1);
    yyjson_mut_val *package_schema = yyjson_mut_arr_get(schemas,
        (size_t)yyjson_mut_get_uint(yyjson_mut_arr_get(package, 0)));
    switch (mode) {
    case 0:
        yyjson_mut_arr_add_val(strings,
            yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(strings, 0)));
        break;
    case 1:
        yyjson_mut_arr_add_str(doc, strings, "unused dictionary value");
        break;
    case 2:
        yyjson_mut_set_sint(compact_slot(doc, package, 0), -2);
        break;
    case 3:
        yyjson_mut_set_sint(compact_slot(doc, package, 0), -999999);
        break;
    case 4:
        yyjson_mut_arr_add_val(schemas,
            yyjson_mut_val_mut_copy(doc, yyjson_mut_arr_get(schemas, 0)));
        break;
    case 5: {
        yyjson_mut_val *unused = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_uint(doc, unused, 2);
        yyjson_mut_arr_add_uint(doc, unused, 0);
        yyjson_mut_arr_add_uint(doc, unused, 1);
        yyjson_mut_arr_add_uint(doc, unused, 8);
        yyjson_mut_arr_add_val(schemas, unused);
        break;
    }
    case 6:
        yyjson_mut_set_uint(yyjson_mut_arr_get(yyjson_mut_arr_get(schemas, 0), 2), 0);
        break;
    case 7:
        yyjson_mut_set_uint(yyjson_mut_arr_get(yyjson_mut_arr_get(schemas, 0), 2), 2);
        yyjson_mut_set_uint(yyjson_mut_arr_get(yyjson_mut_arr_get(schemas, 0), 3), 1);
        break;
    case 8:
        yyjson_mut_set_uint(yyjson_mut_arr_get(package_schema, 0), 99);
        break;
    case 9:
        yyjson_mut_set_uint(yyjson_mut_arr_get(package_schema,
            yyjson_mut_arr_size(package_schema) - 1), 99);
        break;
    case 10:
        yyjson_mut_arr_add_bool(doc, record, true);
        break;
    case 11:
        yyjson_mut_set_uint(yyjson_mut_arr_get(package, 0), 0);
        break;
    case 12:
        yyjson_mut_set_uint(compact_slot(doc, type, 6), 9999);
        break;
    case 13:
        yyjson_mut_set_uint(compact_slot(doc, site, 9), 9999);
        break;
    case 14:
        yyjson_mut_set_uint(compact_slot(doc, package, 0), 0);
        break;
    case 15:
        yyjson_mut_set_sint(compact_slot(doc, type, 0), -1);
        break;
    case 16:
        yyjson_mut_set_null(compact_slot(doc, yyjson_mut_arr_get(types, 5), 2));
        break;
    case 17:
        yyjson_mut_set_uint(compact_slot(doc, package, 5), 0);
        break;
    case 18:
        yyjson_mut_set_uint(yyjson_mut_arr_get(
            compact_slot(doc, yyjson_mut_arr_get(types, 1), 12), 0), 0);
        break;
    case 19:
        yyjson_mut_set_bool(compact_slot(doc, site, 3), false);
        break;
    case 20:
        yyjson_mut_arr_clear(compact_slot(doc, yyjson_mut_arr_get(types, 1), 12));
        break;
    case 21:
        yyjson_mut_set_uint(yyjson_mut_arr_get(record, 0), 9999);
        break;
    default:
        break;
    }
    char *body = yyjson_mut_write(doc, 0, NULL), *changed = NULL;
    if (!body)
        return NULL;
    if (mode == 22)
        changed = compact_replace(body, "\"Schemas\":[[0,", "\"Schemas\":[[-0,");
    else if (mode == 23)
        changed = compact_replace(body, "\"Schemas\":[[0,", "\"Schemas\":[[0.0,");
    else if (mode == 24)
        changed = compact_replace(body, "\"Schemas\":[[0,", "\"Schemas\":[[0e0,");
    else if (mode == 25) {
        changed = compact_replace(body, "\"Strings\":[\"example", "\"Strings\":[\"\xc0\xaf" "ample");
    } else if (mode == 26) {
        changed = compact_replace(body, "\"Strings\":[\"example",
            "\"Strings\":[\"\\u0000example");
    } else if (mode == 27)
        changed = compact_replace(body, "\"Schemas\":", "\"Unknown\":");
    else
        return body;
    free(body);
    return changed;
}

TEST(compiler_compact_resealed_codec_defects_admit_nothing) {
    static const char *const cases[] = {
        "duplicate dictionary", "unused dictionary", "first encounter gap", "text ref range",
        "duplicate schema", "unused schema", "duplicate slot", "slot order", "unknown family",
        "unknown slot", "row arity", "wrong family", "type ref range", "symbol ref range",
        "numeric text", "text uint", "null optional text", "numeric boolean", "array tag",
        "boolean uint", "empty encoded array", "schema ref range", "negative zero",
        "fraction integer", "exponent integer", "invalid UTF8", "embedded NUL", "extra key"};
    for (unsigned mode = 0; mode < sizeof(cases) / sizeof(cases[0]); mode++) {
        CompactFixture fixture;
        ASSERT_TRUE(compact_fixture(&fixture));
        yyjson_mut_doc *index = compact_mutable(fixture.v2, strlen(fixture.v2));
        ASSERT_NOT_NULL(index);
        yyjson_mut_val *descriptor = compact_first_descriptor(index);
        yyjson_mut_doc *fragment = compact_fragment(&fixture, descriptor);
        ASSERT_NOT_NULL(fragment);
        char *body = compact_defect(fragment, mode);
        ASSERT_NOT_NULL(body);
        ASSERT_TRUE(compact_publish(index, descriptor, fixture.root, body));
        compact_recount(index);
        char *json = yyjson_mut_write(index, 0, NULL), error[256] = {0};
        ASSERT_NOT_NULL(json);
        CBMCompilerFacts *facts = compact_parse(&fixture, json, true, error);
        if (facts)
            fprintf(stderr, "compact malformed vector admitted: %s\n", cases[mode]);
        ASSERT_NULL(facts);
        ASSERT_TRUE(error[0] != '\0');
        free(json);
        free(body);
        yyjson_mut_doc_free(fragment);
        yyjson_mut_doc_free(index);
        compact_fixture_free(&fixture);
    }
    PASS();
}

TEST(compiler_compact_rejects_mixed_fragment_and_profile) {
    CompactFixture fixture;
    ASSERT_TRUE(compact_fixture(&fixture));
    char error[256];
    for (unsigned mode = 0; mode < 2; mode++) {
        yyjson_mut_doc *index = compact_mutable(fixture.v2, strlen(fixture.v2));
        yyjson_mut_val *root = yyjson_mut_doc_get_root(index);
        compact_string(index, root, mode ? "profile" : "helper_version",
            mode ? "chunk_index_v1" : "go-package-facts-4");
        char *json = yyjson_mut_write(index, 0, NULL);
        ASSERT_NOT_NULL(json);
        ASSERT_NULL(compact_parse(&fixture, json, true, error));
        ASSERT_TRUE(error[0] != '\0');
        free(json);
        yyjson_mut_doc_free(index);
    }
    yyjson_mut_doc *old = compact_mutable(fixture.v1, strlen(fixture.v1));
    yyjson_mut_doc *index = compact_mutable(fixture.v2, strlen(fixture.v2));
    ASSERT_NOT_NULL(old);
    ASSERT_NOT_NULL(index);
    yyjson_mut_val *descriptor = compact_first_descriptor(old);
    size_t length = (size_t)yyjson_mut_get_uint(
        yyjson_mut_obj_get(descriptor, "raw_byte_length"));
    char *body = compact_inflate(TH_PATH(fixture.root,
        yyjson_mut_get_str(yyjson_mut_obj_get(descriptor, "file"))), length);
    ASSERT_NOT_NULL(body);
    ASSERT_TRUE(compact_publish(index, compact_first_descriptor(index), fixture.root, body));
    compact_recount(index);
    char *json = yyjson_mut_write(index, 0, NULL);
    ASSERT_NOT_NULL(json);
    ASSERT_NULL(compact_parse(&fixture, json, true, error));
    ASSERT_TRUE(error[0] != '\0');
    free(json);
    free(body);
    yyjson_mut_doc_free(index);
    yyjson_mut_doc_free(old);
    compact_fixture_free(&fixture);
    PASS();
}

SUITE(compiler_compact) {
    RUN_TEST(compiler_compact_matches_v1_projection_and_keeps_local_ids);
    RUN_TEST(compiler_compact_explicit_profile_and_owned_rebind);
    RUN_TEST(compiler_compact_fragment_local_variants_match_v1);
    RUN_TEST(compiler_compact_resealed_codec_defects_admit_nothing);
    RUN_TEST(compiler_compact_rejects_mixed_fragment_and_profile);
}
