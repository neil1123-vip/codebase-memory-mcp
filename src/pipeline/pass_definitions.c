/*
 * pass_definitions.c — Extract definitions from source files.
 *
 * For each discovered file:
 *   1. Read source content from disk
 *   2. Call cbm_extract_file() to get defs, calls, imports
 *   3. Create Function/Class/Method/Variable/Module nodes in graph buffer
 *   4. Register callables in the function registry
 *   5. Store import maps and call sites for later passes
 *
 * Depends on: extraction layer (cbm.h), graph_buffer, pipeline internals
 */
#include "foundation/constants.h"

enum { PD_RING = 4, PD_RING_MASK = 3, PD_JSON_MARGIN = 10, PD_ESC_MARGIN = 3, PD_ESC_SPACE = 2 };
/* Fixed bytes around a serialized JSON field: ,"key":"value" / ,"key":[...]
 * -> comma + 2 key quotes + colon + 2 value quotes (resp. brackets). */
enum { PD_JSON_FIELD_OVERHEAD = 6 };
enum { PD_SWIFT_PROPS_MARGIN = 80 };
#include "pipeline/pipeline.h"
#include "discover/discover.h"
#include "discover/userconfig.h"
#include <stdint.h>
#include <ctype.h>
#include "pipeline/pipeline_internal.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/lsp_surface.h"
#include "pipeline/compiler_facts.h"
#include "pipeline/doc_links.h"
#include "pipeline/lsp_resolve.h"
#include "pipeline/site_bind.h"
#include "pipeline/rust_scope.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/log.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/limits.h"
#include "foundation/mem_core.h"
#include "foundation/str_util.h"
#include "foundation/sha256.h"
#include "cbm.h"
#include "helpers.h" /* cbm_is_test_file */
#include "lang_specs.h"
#include "lsp/ts_lsp.h"
#include "arena.h"
#include "result_spill.h"
#include "iris_export_xml.h"
#include "result_spill.h"
#include "simhash/minhash.h"
#include "semantic/ast_profile.h"
#include "yyjson/yyjson.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Read the file into an extract-class buffer. Returns NULL on error.
 * Sets *out_len to byte count. *out_size receives the
 * on-disk size and *out_status the failure reason, so the caller can attribute
 * a skip to the right phase/reason (read vs oversized) instead of a silent
 * drop. Both out params may be NULL. */
static char *read_file(const char *path, int *out_len, long *out_size,
                       cbm_read_status_t *out_status) {
    if (out_size) {
        *out_size = 0;
    }
    if (out_status) {
        *out_status = CBM_READ_OK;
    }
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        if (out_status) {
            *out_status = CBM_READ_OPEN_FAIL;
        }
        return NULL;
    }

    long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (fseek(f, 0, SEEK_SET) != 0) {
        size = -1;
    }
    if (out_size) {
        *out_size = size;
    }

    if (size < 0) {
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_OPEN_FAIL;
        }
        return NULL;
    }
    if (size > cbm_max_file_bytes()) { /* generous, env-configurable cap (B4) */
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_OVERSIZED;
        }
        return NULL;
    }

    /* +16 padding: tree-sitter's lexer peeks a few bytes past the final UTF-8
     * character when computing lookahead, reading beyond the logical end.
     * Over-allocate and zero the tail so that read stays in-bounds (ASan
     * flags it as a heap-buffer-overflow otherwise; harmless but real UB). */
    enum { CBM_TS_LOOKAHEAD_PAD = 16 };
    char *buf = cbm_alloc(CBM_MEM_CLASS_EXTRACT, (size_t)size + CBM_TS_LOOKAHEAD_PAD);
    if (!buf) {
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_OOM;
        }
        return NULL;
    }

    size_t nread = fread(buf, SKIP_ONE, size, f);
    bool complete = nread == (size_t)size && !ferror(f);
    (void)fclose(f);
    if (!complete) {
        cbm_free(CBM_MEM_CLASS_EXTRACT, buf);
        if (out_status) {
            *out_status = CBM_READ_OPEN_FAIL;
        }
        return NULL;
    }
    memset(buf + nread, 0, CBM_TS_LOOKAHEAD_PAD);
    *out_len = (int)nread;
    return buf;
}

/* Format int to string for logging. Thread-safe via TLS. */
static const char *itoa_log(int val) {
    static CBM_TLS char bufs[PD_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & PD_RING_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* Append a JSON-escaped string value to buf at position *pos.
 * Writes: ,"key":"escaped_value"
 * Handles: \, ", \n, \r, \t */
static int def_json_escape_char(char *buf, size_t avail, char ch) {
    char esc = 0;
    switch (ch) {
    case '"':
        esc = '"';
        break;
    case '\\':
        esc = '\\';
        break;
    case '\n':
        esc = 'n';
        break;
    case '\r':
        esc = 'r';
        break;
    case '\t':
        esc = 't';
        break;
    default:
        if (avail >= SKIP_ONE) {
            /* Any other raw control byte (e.g. form feed) is invalid inside a
             * JSON string — degrade to a space. */
            buf[0] = ((unsigned char)ch < 0x20) ? ' ' : ch;
        }
        return SKIP_ONE;
    }
    if (avail >= PD_ESC_SPACE) {
        buf[0] = '\\';
        buf[SKIP_ONE] = esc;
    }
    return PD_ESC_SPACE;
}

/* Escaped length of a string under def_json_escape_char's rules: escaped
 * characters expand to 2 bytes, everything else stays 1. */
static size_t def_json_escaped_len(const char *s) {
    size_t n = 0;
    for (; *s; s++) {
        switch (*s) {
        case '"':
        case '\\':
        case '\n':
        case '\r':
        case '\t':
            n += PD_ESC_SPACE;
            break;
        default:
            n += SKIP_ONE;
        }
    }
    return n;
}

/* Appends are ATOMIC: a field is emitted only if the WHOLE serialized form
 * fits (with PD_ESC_SPACE bytes reserved for the closing '}' + NUL). Cutting a
 * field mid-value produced unterminated strings/arrays — malformed properties
 * JSON that aborts every json_extract()-based consumer downstream (seen on the
 * Linux kernel: 50-param functions truncated at the 2 KB cap). Dropping an
 * oversized optional field whole keeps the JSON valid. */
static void append_json_string(char *buf, size_t bufsize, size_t *pos, const char *key,
                               const char *val) {
    if (!val || val[0] == '\0') {
        return;
    }
    /* ,"key":"<escaped>" — comma + 2 key quotes + colon + 2 value quotes */
    size_t required = strlen(key) + def_json_escaped_len(val) + PD_JSON_FIELD_OVERHEAD;
    if (*pos + required + PD_ESC_SPACE > bufsize) {
        return; /* whole field would not fit — skip it atomically */
    }
    size_t p = *pos;
    int w = snprintf(buf + p, bufsize - p, ",\"%s\":\"", key);
    if (w <= 0 || (size_t)w >= bufsize - p) {
        return;
    }
    p += (size_t)w;
    for (const char *s = val; *s && p < bufsize - PD_ESC_MARGIN; s++) {
        p += (size_t)def_json_escape_char(buf + p, bufsize - p - PD_ESC_SPACE, *s);
    }
    if (p < bufsize - SKIP_ONE) {
        buf[p++] = '"';
    }
    buf[p] = '\0';
    *pos = p;
}

/* Append an already-serialized JSON value verbatim: ,"key":<json>. Atomic like
 * append_json_string. For `variants`, which extraction builds as a JSON array
 * of objects (cbm.h). Twin of pass_parallel.c -- keep both in sync. */
static void append_json_raw(char *buf, size_t bufsize, size_t *pos, const char *key,
                            const char *json) {
    if (!json || json[0] == '\0') {
        return;
    }
    size_t required = strlen(key) + strlen(json) + PD_JSON_FIELD_OVERHEAD;
    if (*pos + required + PD_ESC_SPACE > bufsize) {
        return; /* whole field would not fit — skip it atomically */
    }
    int w = snprintf(buf + *pos, bufsize - *pos, ",\"%s\":%s", key, json);
    if (w > 0 && (size_t)w < bufsize - *pos) {
        *pos += (size_t)w;
    }
}

/* Append a JSON array of strings: ,"key":["a","b","c"]. Atomic like
 * append_json_string: emitted only if the whole array fits. */
static void append_json_str_array(char *buf, size_t bufsize, size_t *pos, const char *key,
                                  const char **arr) {
    if (!arr || !arr[0] || *pos >= bufsize - PD_JSON_MARGIN) {
        return;
    }
    /* ,"key":[ + per item "<escaped>" + separating commas + ] */
    size_t required = strlen(key) + PD_JSON_FIELD_OVERHEAD;
    for (int i = 0; arr[i]; i++) {
        required += def_json_escaped_len(arr[i]) + PD_ESC_SPACE + (i > 0 ? SKIP_ONE : 0);
    }
    if (*pos + required + PD_ESC_SPACE > bufsize) {
        return; /* whole array would not fit — skip it atomically */
    }
    size_t p = *pos;
    int n = snprintf(buf + p, bufsize - p, ",\"%s\":[", key);
    if (n <= 0 || p + (size_t)n >= bufsize - PD_ESC_SPACE) {
        return;
    }
    p += (size_t)n;
    for (int i = 0; arr[i]; i++) {
        if (i > 0 && p < bufsize - SKIP_ONE) {
            buf[p++] = ',';
        }
        if (p < bufsize - SKIP_ONE) {
            buf[p++] = '"';
        }
        /* Full escaping (not just quote/backslash): items like C param types
         * sliced from multi-line declarations carry raw \n/\t bytes, which are
         * invalid inside JSON strings. */
        for (const char *s = arr[i]; *s && p < bufsize - PD_ESC_SPACE; s++) {
            p += (size_t)def_json_escape_char(buf + p, bufsize - p - PD_ESC_SPACE, *s);
        }
        if (p < bufsize - SKIP_ONE) {
            buf[p++] = '"';
        }
    }
    if (p < bufsize - SKIP_ONE) {
        buf[p++] = ']';
    }
    buf[p] = '\0';
    *pos = p;
}

/* Build properties JSON for a definition node. */
static void build_def_props(char *buf, size_t bufsize, const CBMDefinition *def,
                            const char *source_sha256) {
    /* The complexity/loop/recursion metrics are only meaningful for executable
     * units (Function/Method). Emitting them on the millions of Macro/Field/
     * Variable/Class/Enum nodes — where they are always zero — bloats every
     * node's properties (~150 B), inflating RAM, the gbuf merge copy and the
     * dump. Gate the block to functions; other labels keep the lean base. */
    const bool is_fn =
        def->label && (strcmp(def->label, "Function") == 0 || strcmp(def->label, "Method") == 0);
    const char *test_role = def->test_role == CBM_TEST_ROLE_CASE    ? ",\"test_role\":\"case\""
                            : def->test_role == CBM_TEST_ROLE_SUITE ? ",\"test_role\":\"suite\""
                                                                    : "";
    int n;
    if (is_fn) {
        n = snprintf(buf, bufsize,
                     "{\"complexity\":%d,\"cognitive\":%d,\"loop_count\":%d,\"loop_depth\":%d,"
                     "\"self_recursive\":%s,\"param_count\":%d,\"max_access_depth\":%d,"
                     "\"linear_scan_in_loop\":%d,\"alloc_in_loop\":%d,\"recursion_in_loop\":%s,"
                     "\"unguarded_recursion\":%s,"
                     "\"lines\":%d,\"is_exported\":%s,\"is_test\":%s,\"is_entry_point\":%s%s",
                     def->complexity, def->cognitive, def->loop_count, def->loop_depth,
                     def->is_recursive ? "true" : "false", def->param_count, def->max_access_depth,
                     def->linear_scan_in_loop, def->alloc_in_loop,
                     def->recursion_in_loop ? "true" : "false",
                     def->unguarded_recursion ? "true" : "false", def->lines,
                     def->is_exported ? "true" : "false", def->is_test ? "true" : "false",
                     def->is_entry_point ? "true" : "false", test_role);
    } else {
        n = snprintf(buf, bufsize,
                     "{\"complexity\":%d,\"lines\":%d,\"is_exported\":%s,\"is_test\":%s,"
                     "\"is_entry_point\":%s%s",
                     def->complexity, def->lines, def->is_exported ? "true" : "false",
                     def->is_test ? "true" : "false", def->is_entry_point ? "true" : "false",
                     test_role);
    }

    if (n <= 0 || (size_t)n >= bufsize) {
        buf[0] = '\0';
        return;
    }
    size_t pos = (size_t)n;
    if (def->qn_sig_off && bufsize - pos > PD_SWIFT_PROPS_MARGIN) {
        pos += (size_t)snprintf(buf + pos, bufsize - pos,
                                ",\"param_default_mask\":\"%016llx\",\"selector_param_count\":%u",
                                (unsigned long long)def->param_default_mask,
                                (unsigned)def->selector_param_count);
    }
    append_json_string(buf, bufsize, &pos, "call_selector", def->call_selector);
    if (source_sha256 && strlen(source_sha256) == 64 && def->name_end_byte > def->name_start_byte) {
        int w = snprintf(buf + pos, bufsize - pos,
                         ",\"name_start_byte\":%u,\"name_end_byte\":%u,"
                         "\"name_source_origin\":%u,\"source_sha256\":\"%s\"",
                         def->name_start_byte, def->name_end_byte,
                         (unsigned)def->name_source_origin, source_sha256);
        if (w <= 0 || (size_t)w >= bufsize - pos) {
            buf[0] = '\0';
            return;
        }
        pos += (size_t)w;
    }
    append_json_string(buf, bufsize, &pos, "docstring", def->docstring);
    /* The buffer is sized for every field below (pd_props_buf), so none can be
     * squeezed out. */
    append_json_raw(buf, bufsize, &pos, "variants", def->variants);
    append_json_string(buf, bufsize, &pos, "variant_key", def->variant_key);
    append_json_string(buf, bufsize, &pos, "signature", def->signature);
    append_json_string(buf, bufsize, &pos, "return_type", def->return_type);
    append_json_string(buf, bufsize, &pos, "parent_class", def->parent_class);
    append_json_str_array(buf, bufsize, &pos, "decorators", def->decorators);
    append_json_str_array(buf, bufsize, &pos, "base_classes", def->base_classes);
    append_json_str_array(buf, bufsize, &pos, "param_names", def->param_names);
    append_json_str_array(buf, bufsize, &pos, "param_types", def->param_types);
    append_json_string(buf, bufsize, &pos, "route_path", def->route_path);
    append_json_string(buf, bufsize, &pos, "route_method", def->route_method);
    append_json_string(buf, bufsize, &pos, "client_route_path", def->client_route_path);
    append_json_string(buf, bufsize, &pos, "http_client", def->http_client);
    append_json_string(buf, bufsize, &pos, "http_base_url", def->http_base_url);
    /* A document definition's facts (an ADR's id, status, date, ...): key, value pairs. */
    for (const char **kv = def->extra_props; kv && kv[0] && kv[SKIP_ONE]; kv += PAIR_LEN) {
        append_json_string(buf, bufsize, &pos, kv[0], kv[SKIP_ONE]);
    }

    /* MinHash fingerprint — append if present and buffer has room. */
    if (def->fingerprint && def->fingerprint_k > 0 &&
        pos + CBM_MINHASH_HEX_LEN + CBM_MINHASH_JSON_OVERHEAD < bufsize) {
        char fp_hex[CBM_MINHASH_HEX_BUF];
        cbm_minhash_to_hex((const cbm_minhash_t *)def->fingerprint, fp_hex, sizeof(fp_hex));
        append_json_string(buf, bufsize, &pos, "fp", fp_hex);
    }

    /* AST structural profile */
    if (def->structural_profile && pos + CBM_AST_PROFILE_BUF < bufsize) {
        append_json_string(buf, bufsize, &pos, "sp", def->structural_profile);
    }

    /* Body tokens */
    if (def->body_tokens && pos + CBM_SZ_512 < bufsize) {
        append_json_string(buf, bufsize, &pos, "bt", def->body_tokens);
    }

    if (pos < bufsize - SKIP_ONE) {
        buf[pos] = '}';
        buf[pos + SKIP_ONE] = '\0';
    }
}

/* Upper bound of build_def_props' fixed prefix: the Function/Method metrics
 * literal (about 330 B) with nine ints and seven true/false/test_role strings at
 * their widest plus declaration identity stays under 1 KB. */
enum { PD_PROPS_PREFIX_MAX = CBM_SZ_1K };

/* Serialized size of one optional field as append_json_string emits it
 * (0 when the field is absent). */
static size_t pd_str_field_len(const char *key, const char *val) {
    return val && val[0] ? strlen(key) + def_json_escaped_len(val) + PD_JSON_FIELD_OVERHEAD : 0;
}

/* Serialized size of a string array as append_json_str_array emits it. */
static size_t pd_arr_field_len(const char *key, const char **arr) {
    if (!arr || !arr[0]) {
        return 0;
    }
    size_t n = strlen(key) + PD_JSON_FIELD_OVERHEAD;
    for (int i = 0; arr[i]; i++) {
        n += def_json_escaped_len(arr[i]) + PD_ESC_SPACE + (i > 0 ? SKIP_ONE : 0);
    }
    return n;
}

/* A def's properties buffer, sized so EVERY field build_def_props appends fits:
 * the fixed metrics prefix (PD_PROPS_PREFIX_MAX) plus each optional field's
 * whole serialized form. A field that does not fit is dropped whole, so a buffer
 * sized for only some of them let a long signature, decorator list or parameter
 * list squeeze out the MinHash fingerprint ("fp"), structural profile ("sp") and
 * body tokens ("bt") behind them: no SIMILAR_TO edge and fewer
 * SEMANTICALLY_RELATED edges for exactly the widest definitions (jellyfin's
 * ImageController actions, 2026-10-18). fp/sp/bt are appended behind their own
 * room checks, so both the check's reserve and the field are counted.
 * Twin of pass_parallel.c -- keep both in sync. */
static size_t pd_props_size(const CBMDefinition *def) {
    size_t need = PD_PROPS_PREFIX_MAX + pd_str_field_len("docstring", def->docstring);
    need += pd_str_field_len("call_selector", def->call_selector);
    if (def->variants && def->variants[0]) {
        need += strlen("variants") + strlen(def->variants) + PD_JSON_FIELD_OVERHEAD;
    }
    need += pd_str_field_len("variant_key", def->variant_key) +
            pd_str_field_len("signature", def->signature) +
            pd_str_field_len("return_type", def->return_type) +
            pd_str_field_len("parent_class", def->parent_class) +
            pd_arr_field_len("decorators", def->decorators) +
            pd_arr_field_len("base_classes", def->base_classes) +
            pd_arr_field_len("param_names", def->param_names) +
            pd_arr_field_len("param_types", def->param_types) +
            pd_str_field_len("route_path", def->route_path) +
            pd_str_field_len("route_method", def->route_method) +
            pd_str_field_len("client_route_path", def->client_route_path) +
            pd_str_field_len("http_client", def->http_client) +
            pd_str_field_len("http_base_url", def->http_base_url);
    for (const char **kv = def->extra_props; kv && kv[0] && kv[SKIP_ONE]; kv += PAIR_LEN) {
        need += pd_str_field_len(kv[0], kv[SKIP_ONE]);
    }
    if (def->fingerprint && def->fingerprint_k > 0) {
        need += CBM_MINHASH_HEX_LEN + CBM_MINHASH_JSON_OVERHEAD + SKIP_ONE;
    }
    if (def->structural_profile) {
        need += CBM_AST_PROFILE_BUF + pd_str_field_len("sp", def->structural_profile) + SKIP_ONE;
    }
    if (def->body_tokens) {
        need += CBM_SZ_512 + pd_str_field_len("bt", def->body_tokens) + SKIP_ONE;
    }
    return need + PD_ESC_SPACE; /* the closing '}' + NUL */
}

static char *pd_props_buf(const CBMDefinition *def, char *stack, size_t *size) {
    size_t need = pd_props_size(def);
    if (need <= *size) {
        return stack;
    }
    char *buf = cbm_alloc(CBM_MEM_CLASS_GBUF_STRING, need);
    if (!buf) {
        return stack;
    }
    *size = need;
    return buf;
}

/* Both resolvers append file docs after the import map records the package,
 * so the serialized properties are independent of worker count. */
void cbm_pipeline_add_file_doc(cbm_gbuf_t *gb, const cbm_gbuf_node_t *file_node, const char *doc) {
    if (!file_node || !doc || !doc[0]) {
        return;
    }
    const char *old = file_node->properties_json ? file_node->properties_json : "{}";
    size_t olen = strlen(old);
    if (olen < PAIR_LEN || old[olen - SKIP_ONE] != '}') {
        return; /* not a JSON object -- leave it untouched */
    }
    size_t cap = olen + strlen("docstring") + def_json_escaped_len(doc) + PD_JSON_FIELD_OVERHEAD +
                 PD_ESC_SPACE + SKIP_ONE;
    char *neu = cbm_alloc(CBM_MEM_CLASS_GBUF_STRING, cap);
    if (!neu) {
        return;
    }
    size_t pos = olen - SKIP_ONE; /* without the closing brace */
    memcpy(neu, old, pos);
    neu[pos] = '\0';
    append_json_string(neu, cap, &pos, "docstring", doc);
    if (olen == PAIR_LEN && pos > PAIR_LEN) { /* "{}": drop the leading comma */
        memmove(neu + SKIP_ONE, neu + PAIR_LEN, pos - SKIP_ONE);
        pos--;
    }
    neu[pos++] = '}';
    neu[pos] = '\0';
    (void)cbm_gbuf_node_set_properties_json(gb, (cbm_gbuf_node_t *)file_node, neu);
    cbm_free(CBM_MEM_CLASS_GBUF_STRING, neu);
}

/* DEFINES_METHOD from a method's type, and the parent edge of a diagram
 * element. Both look the parent up by QN, so the parent's node must exist. */
const cbm_gbuf_node_t *cbm_pipeline_method_parent(const cbm_pipeline_ctx_t *ctx,
                                                  const CBMDefinition *def,
                                                  const cbm_gbuf_node_t *method, const char *rel,
                                                  CBMLanguage lang) {
    if (!method || !def->parent_class || !def->label || strcmp(def->label, "Method") != 0) {
        return NULL;
    }
    const cbm_gbuf_node_t *parent = cbm_gbuf_find_by_qn(ctx->gbuf, def->parent_class);
    if (!parent || lang != CBM_LANG_GO) {
        return parent;
    }
    const char *def_rel = def->file_path ? def->file_path : rel;
    /* The node selected by a colliding QN may belong to another declaration. */
    if (!def_rel || !method->file_path || strcmp(def_rel, method->file_path) != 0 ||
        !cbm_pipeline_go_method_owned_by(ctx, parent, method)) {
        return NULL;
    }
    bool iface = strcmp(parent->label, "Interface") == 0;
    return iface == (def->receiver == NULL) ? parent : NULL;
}

static void link_def_parents(cbm_pipeline_ctx_t *ctx, const CBMDefinition *def,
                             const cbm_gbuf_node_t *node, const char *rel, CBMLanguage lang) {
    if (!node) {
        return;
    }
    const cbm_gbuf_node_t *parent = cbm_pipeline_method_parent(ctx, def, node, rel, lang);
    if (parent) {
        cbm_gbuf_insert_edge(ctx->gbuf, parent->id, node->id, "DEFINES_METHOD", "{}");
    }
    cbm_pipeline_diagram_parent_edge(ctx, def, node->id);
}

/* Process one definition: create node, register, DEFINES edge.
 * `link_parents` links its DEFINES_METHOD / diagram parent right away; with
 * the result cache the pass links them once every file is registered. */
static void process_def(cbm_pipeline_ctx_t *ctx, const CBMDefinition *def, const char *rel,
                        CBMLanguage lang, size_t module_prefix_len, bool link_parents,
                        const char *source_sha256) {
    if (!def->qualified_name || !def->name) {
        return;
    }
    char stack[CBM_SZ_2K];
    size_t props_size = sizeof(stack);
    char *props = pd_props_buf(def, stack, &props_size);
    const char *def_rel = def->file_path ? def->file_path : rel;
    build_def_props(props, props_size, def, strcmp(def_rel, rel) == 0 ? source_sha256 : NULL);
    char marked[CBM_SZ_4K];
    const char *qn = def->label && strcmp(def->label, "Module") == 0
                         ? cbm_stem_marks_module_qn(ctx->stem_marks, def->qualified_name, def_rel,
                                                    lang, marked, sizeof(marked))
                         : def->qualified_name;
    int64_t node_id =
        cbm_gbuf_upsert_node(ctx->gbuf, def->label ? def->label : "Function", def->name, qn,
                             def_rel, (int)def->start_line, (int)def->end_line, props);
    if (props != stack) {
        cbm_free(CBM_MEM_CLASS_GBUF_STRING, props);
    }
    /* Per definition, like pass_parallel.c: overloads sharing this QN each keep
     * their own route (the merged node properties hold only one of them). */
    if (node_id > 0) {
        cbm_pipeline_emit_def_route(ctx->gbuf, node_id, def, def_rel);
    }
    /* Registry membership is defined ONCE by cbm_label_is_registry_symbol
     * (helpers.c): callables + type-like containers (INHERITS/IMPLEMENTS/method/
     * field resolution), Variable/Field (READS/WRITES resolution), and Table/View
     * (SQL FROM/JOIN lineage). pass_parallel.c and pipeline_incremental.c seed
     * through the same predicate, so the three registries cannot diverge.
     * A generated member is registered by qualified name only, at all three.
     * The registry's test verdict is the extractor's, OR the extractor's own
     * file rule (cbm_is_test_file) on the node's file and language, OR the
     * test-double path rule (cbm_registry_test_double_path), at all three.
     * The file rule is needed because the extractor gives a definition the
     * file's verdict only for functions, methods and the module: a variable,
     * field or class in a test file keeps is_test=false, and ranked as real
     * code it beat production candidates on proximity. Ranking only: the
     * stored is_test property is untouched. */
    if (node_id > 0 && cbm_label_is_registry_symbol(def->label)) {
        if (cbm_def_props_typed_only(def->extra_props)) {
            cbm_registry_add_typed_only(ctx->registry, def->qualified_name, def->label);
        } else if (cbm_def_props_generated(def->extra_props) ||
                   cbm_cgo_preamble_qn(def->qualified_name)) {
            cbm_registry_add_qn_only(ctx->registry, def->qualified_name, def->label);
        } else {
            bool is_test = def->is_test || cbm_is_test_file(def_rel, lang) ||
                           cbm_registry_test_double_path(def_rel);
            cbm_registry_add_lang_in_module(ctx->registry, def->name, def->qualified_name,
                                            def->label, lang, module_prefix_len, is_test);
            cbm_registry_note_stem_owner(ctx->registry, def->qualified_name, ctx->project_name,
                                         def_rel, lang);
        }
        if (def->qn_sig_off) {
            cbm_registry_set_swift_signature(ctx->registry, def->qualified_name,
                                             def->param_default_mask, def->selector_param_count,
                                             def->call_selector);
        }
    }
    char *file_qn = cbm_pipeline_fqn_file(ctx->project_name, rel);
    const cbm_gbuf_node_t *file_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    if (file_node && node_id > 0) {
        cbm_gbuf_insert_edge(ctx->gbuf, file_node->id, node_id, "DEFINES", "{}");
    }
    free(file_qn);
    if (link_parents) {
        link_def_parents(ctx, def, cbm_gbuf_find_by_id(ctx->gbuf, node_id), rel, lang);
    }
}

/* Parent links of the definitions cached in Phase 1, made once EVERY file's
 * nodes exist. A method is often defined in a file the directory walk returns
 * before its type's file (a Go method in another file of its package, an
 * out-of-line C++ method in foo.cpp before foo.h); linking it while files were
 * still being registered found no parent, so the sequential pipeline lost the
 * edge -- and the IMPLEMENTS / OVERRIDE edges derived from it -- that the
 * parallel registry build (pass_parallel.c register_and_link_def) keeps. */
static void link_cached_def_parents(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                    CBMFileResult **cache, int file_count) {
    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            return;
        }
        const CBMFileResult *result = cache[i];
        if (!result) {
            continue;
        }
        for (int d = 0; d < result->defs.count; d++) {
            const CBMDefinition *def = &result->defs.items[d];
            if (!def->parent_class || !def->qualified_name) {
                continue;
            }
            const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(ctx->gbuf, def->qualified_name);
            if (node) {
                link_def_parents(ctx, def, node, files[i].rel_path, files[i].language);
            }
        }
    }
}

/* ── C++ functions of a namespace another file opens (#3474) ─────── */

/* A file that opens a namespace path, and the next one that does. */
typedef struct cpp_ns_opener {
    int file;
    struct cpp_ns_opener *next;
} cpp_ns_opener_t;

typedef struct {
    int to;
    int next; /* the source file's next include; 0 ends the list */
} cpp_ns_include_t;

/* Files are numbered from 1: the extracted ones in the order of `files`, then
 * those a stored surface row stands for. 0 is no file. */
typedef struct {
    cbm_pipeline_ctx_t *ctx;
    CBMArena *arena;
    CBMHashTable *file_ids; /* path -> number */
    CBMHashTable *openers;  /* namespace path ("a.b") -> cpp_ns_opener_t list */
    int extracted;          /* the last number of an extracted file */
    int *first;             /* per file: its first entry in `includes` */
    cpp_ns_include_t *includes;
    int include_count;
    int *seen_by; /* per file: the last file whose includes were followed to it */
    int *queue;
    /* The file of the last candidate: a file's definitions follow each other. */
    const char *path;
    int file; /* 0: none of its definitions is a candidate */
    const char *scope;
    int followed;                  /* the file whose includes `seen_by` holds */
    const cbm_gbuf_edge_t **stale; /* DEFINES_METHOD edges into relabelled nodes */
    int stale_count;
    int stale_cap;
    int relabelled;
} cpp_ns_functions_t;

static int cpp_ns_file(const cpp_ns_functions_t *f, const char *path) {
    return path ? (int)(intptr_t)cbm_ht_get(f->file_ids, path) : 0;
}

/* Record that `file` opens each path of `names`: a CBMFileResult.cpp_namespaces
 * or the text of a stored row's (cbm_lsp_surface_cpp_namespaces). */
static bool cpp_ns_add_openers(cpp_ns_functions_t *f, int file, const char *names) {
    for (const char *at = names; at && *at && *at != '"';) {
        size_t len = strcspn(at, " \"");
        char *path = cbm_arena_strndup(f->arena, at, len);
        cpp_ns_opener_t *opener = cbm_arena_alloc(f->arena, sizeof(*opener));
        if (!path || !opener) {
            return false;
        }
        *opener = (cpp_ns_opener_t){file, cbm_ht_get(f->openers, path)};
        cbm_ht_set(f->openers, path, opener);
        at += len + (at[len] == ' ' ? SKIP_ONE : 0);
    }
    return true;
}

static void cpp_ns_add_include(cpp_ns_functions_t *f, int from, int to) {
    if (from && to) {
        f->includes[++f->include_count] = (cpp_ns_include_t){to, f->first[from]};
        f->first[from] = f->include_count;
    }
}

/* Read the include graph: this run's IMPORTS edges, and the stored ones of the
 * files it did not extract. */
static bool cpp_ns_read_includes(cpp_ns_functions_t *f, int files) {
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    (void)cbm_gbuf_find_edges_by_type(f->ctx->gbuf, "IMPORTS", &edges, &count);
    size_t slots = (size_t)files + SKIP_ONE;
    size_t include_slots = (size_t)count + (size_t)f->ctx->stored_include_count + SKIP_ONE;
    f->first = cbm_arena_calloc(f->arena, slots * sizeof(int));
    f->seen_by = cbm_arena_calloc(f->arena, slots * sizeof(int));
    f->queue = cbm_arena_alloc(f->arena, slots * sizeof(int));
    f->includes = cbm_arena_alloc(f->arena, include_slots * sizeof(*f->includes));
    if (!f->first || !f->seen_by || !f->queue || !f->includes) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *from = cbm_gbuf_find_by_id(f->ctx->gbuf, edges[i]->source_id);
        const cbm_gbuf_node_t *to = cbm_gbuf_find_by_id(f->ctx->gbuf, edges[i]->target_id);
        if (from && to) {
            cpp_ns_add_include(f, cpp_ns_file(f, from->file_path), cpp_ns_file(f, to->file_path));
        }
    }
    for (int i = 0; i < f->ctx->stored_include_count; i++) {
        int from = cpp_ns_file(f, f->ctx->stored_includes[i].from);
        if (from > f->extracted) {
            cpp_ns_add_include(f, from, cpp_ns_file(f, f->ctx->stored_includes[i].to));
        }
    }
    return true;
}

/* Whether `file`, or a file it includes directly or through others, is one of
 * `openers`. The includes are followed once per file. */
static bool cpp_ns_sees_opener(cpp_ns_functions_t *f, int file, const cpp_ns_opener_t *openers) {
    if (f->followed != file) {
        int tail = 0;
        f->followed = file;
        f->seen_by[file] = file;
        f->queue[tail++] = file;
        for (int head = 0; head < tail; head++) {
            for (int e = f->first[f->queue[head]]; e; e = f->includes[e].next) {
                int to = f->includes[e].to;
                if (f->seen_by[to] != file) {
                    f->seen_by[to] = file;
                    f->queue[tail++] = to;
                }
            }
        }
    }
    for (const cpp_ns_opener_t *o = openers; o; o = o->next) {
        if (f->seen_by[o->file] == file) {
            return true;
        }
    }
    return false;
}

/* Drop `parent_class`: the function has no class, and an extractor that sees
 * the namespace writes none. */
static void cpp_ns_drop_parent_class(const cbm_gbuf_node_t *node) {
    static const char key[] = ",\"parent_class\":\"";
    const char *props = node->properties_json;
    const char *at = props ? strstr(props, key) : NULL;
    if (!at) {
        return;
    }
    const char *end = at + sizeof(key) - SKIP_ONE;
    while (*end && *end != '"') {
        end += end[0] == '\\' && end[1] ? PAIR_LEN : SKIP_ONE;
    }
    size_t head = (size_t)(at - props);
    char *kept = *end ? cbm_mem_strdup(CBM_MEM_CLASS_OTHER, props) : NULL;
    if (kept) {
        memmove(kept + head, kept + (end + SKIP_ONE - props), strlen(end));
        (void)cbm_gbuf_node_set_properties_json_mark_unchanged((cbm_gbuf_node_t *)node, kept);
        cbm_free(CBM_MEM_CLASS_OTHER, kept);
    }
}

bool cbm_pipeline_cpp_owner_path(const char *scope, const char *qn, const char *name, char *out,
                                 size_t cap) {
    size_t scope_len = scope ? strlen(scope) : 0;
    size_t name_len = name ? strlen(name) : 0;
    size_t qn_len = qn ? strlen(qn) : 0;
    if (!scope_len || !name_len || qn_len <= scope_len + name_len + PAIR_LEN ||
        strncmp(qn, scope, scope_len) != 0 || qn[scope_len] != '.' ||
        qn[qn_len - name_len - SKIP_ONE] != '.' || strcmp(qn + qn_len - name_len, name) != 0) {
        return false;
    }
    size_t len = qn_len - scope_len - name_len - PAIR_LEN;
    if (len >= cap) {
        return false;
    }
    memcpy(out, qn + scope_len + SKIP_ONE, len);
    out[len] = '\0';
    return true;
}

/* Whether the Method `node` is a function of a namespace: its QN is
 * `<file scope>.<path>.<name>` with `<path>` the whole dotted path of a
 * namespace its file sees opened, `a.b` for `a::b::g` (or for `b::g` inside
 * `namespace a`), never only its last name: `vendor::b::m` is no function of
 * `a::b`. Updates everything but the node's label. */
static bool cpp_ns_is_function(const cbm_gbuf_node_t *node, void *userdata) {
    cpp_ns_functions_t *f = userdata;
    if (!node->file_path) {
        return false;
    }
    if (!f->path || strcmp(f->path, node->file_path) != 0) {
        CBMLanguage lang = cbm_language_for_filename(node->file_path);
        int file = cpp_ns_file(f, node->file_path);
        /* The other files of a repair keep their labels: the planner extracts
         * every file whose labels may change. */
        bool candidate = (lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA) && file <= f->extracted;
        f->path = node->file_path;
        f->file = candidate ? file : 0;
        f->scope =
            f->file ? cbm_fqn_symbol_scope(f->arena, f->ctx->project_name, node->file_path) : NULL;
    }
    const char *qn = node->qualified_name;
    char path[CBM_SZ_1K];
    if (!f->file || !cbm_pipeline_cpp_owner_path(f->scope, qn, node->name, path, sizeof(path))) {
        return false;
    }
    const cpp_ns_opener_t *openers = cbm_ht_get(f->openers, path);
    bool uncertain =
        node->properties_json && strstr(node->properties_json, "\"" CBM_PROP_PARSE_UNCERTAIN "\"");
    if (!openers || uncertain || !cpp_ns_sees_opener(f, f->file, openers)) {
        return false;
    }
    /* No translation unit has both, but the branches of an `#if` may: the
     * file's own class keeps its methods. */
    char *owner_qn = cbm_arena_sprintf(f->arena, "%s.%s", f->scope, path);
    const cbm_gbuf_node_t *owner = owner_qn ? cbm_gbuf_find_by_qn(f->ctx->gbuf, owner_qn) : NULL;
    if (owner && cbm_label_is_type_like(owner->label) && owner->file_path &&
        strcmp(owner->file_path, node->file_path) == 0) {
        return false;
    }
    cbm_registry_relabel(f->ctx->registry, qn, "Method", "Function");
    cpp_ns_drop_parent_class(node);
    /* `ns::g` in ns.cpp names the owner `<dir>.ns.ns`, which is also the Module
     * of ns/ns.cpp: no class, so no DEFINES_METHOD. */
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    (void)cbm_gbuf_find_edges_by_target_type(f->ctx->gbuf, node->id, "DEFINES_METHOD", &edges,
                                             &count);
    for (int i = 0; i < count; i++) {
        if (f->stale_count == f->stale_cap) {
            int cap = f->stale_cap ? f->stale_cap * PAIR_LEN : CBM_SZ_16;
            const cbm_gbuf_edge_t **grown =
                cbm_realloc(CBM_MEM_CLASS_OTHER, f->stale, (size_t)cap * sizeof(*grown));
            if (!grown) {
                break;
            }
            f->stale = grown;
            f->stale_cap = cap;
        }
        f->stale[f->stale_count++] = edges[i];
    }
    f->relabelled++;
    return true;
}

void cbm_pipeline_label_cpp_namespace_functions(cbm_pipeline_ctx_t *ctx,
                                                const cbm_file_info_t *files, int file_count,
                                                CBMFileResult **cache) {
    CBMArena arena;
    cbm_arena_init_lazy(&arena, CBM_SZ_4K);
    uint32_t paths = (uint32_t)(file_count + ctx->stored_surface_count);
    cpp_ns_functions_t f = {.ctx = ctx,
                            .arena = &arena,
                            .file_ids = cbm_ht_create(paths * PAIR_LEN + CBM_SZ_64),
                            .openers = cbm_ht_create(CBM_SZ_64),
                            .extracted = file_count};
    bool ok = f.file_ids && f.openers;
    int numbered = 0;
    for (int i = 0; ok && i < file_count; i++) {
        numbered++;
        cbm_ht_set(f.file_ids, files[i].rel_path, (void *)(intptr_t)numbered);
        ok = cpp_ns_add_openers(&f, numbered,
                                cache[i] ? cache[i]->cpp_namespaces
                                         : cbm_result_spill_cpp_namespaces(ctx->spill, i));
    }
    /* A deleted file's row does no harm: its includers are extracted again, so
     * no include leads to it. */
    for (int i = 0; ok && i < ctx->stored_surface_count; i++) {
        const cbm_lsp_surface_row_t *row = &ctx->stored_surfaces[i];
        if (!cbm_ht_has(f.file_ids, row->rel_path)) {
            numbered++;
            cbm_ht_set(f.file_ids, row->rel_path, (void *)(intptr_t)numbered);
            ok = cpp_ns_add_openers(&f, numbered, cbm_lsp_surface_cpp_namespaces(row->defs_json));
        }
    }
    if (ok && cbm_ht_count(f.openers) > 0) {
        ok = cpp_ns_read_includes(&f, numbered);
        if (ok) {
            cbm_gbuf_relabel_nodes(ctx->gbuf, "Method", "Function", cpp_ns_is_function, &f);
            (void)cbm_gbuf_delete_edges(ctx->gbuf, f.stale, f.stale_count);
            cbm_log_info("cpp_namespace_functions", "namespaces",
                         itoa_log((int)cbm_ht_count(f.openers)), "relabelled",
                         itoa_log(f.relabelled));
        }
    }
    if (!ok) {
        cbm_log_warn("cpp_namespace_functions.skipped", "reason", "alloc");
    }
    cbm_free(CBM_MEM_CLASS_OTHER, f.stale);
    cbm_ht_free(f.file_ids);
    cbm_ht_free(f.openers);
    cbm_arena_destroy(&arena);
}

static bool pd_callable(const CBMDefinition *def) {
    return def->label && (strcmp(def->label, "Function") == 0 || strcmp(def->label, "Method") == 0);
}

static bool pd_decl_ambiguous(const cbm_gbuf_node_t *node, bool *ambiguous) {
    *ambiguous = false;
    if (!node || !node->properties_json || !strstr(node->properties_json, "\"decl_ambiguous\"")) {
        return true;
    }
    yyjson_doc *doc = yyjson_read(node->properties_json, strlen(node->properties_json), 0);
    if (!doc) {
        return false;
    }
    yyjson_val *value = yyjson_obj_get(yyjson_doc_get_root(doc), "decl_ambiguous");
    bool valid = !value || yyjson_is_bool(value);
    *ambiguous = yyjson_is_true(value);
    yyjson_doc_free(doc);
    return valid;
}

static bool pd_js_language(CBMLanguage lang) {
    return lang == CBM_LANG_JAVASCRIPT || lang == CBM_LANG_TYPESCRIPT || lang == CBM_LANG_TSX;
}

static bool pd_local_const_js(CBMLanguage lang, const char *extension) {
    return lang == CBM_LANG_JAVASCRIPT && extension &&
           (strcmp(extension, ".js") == 0 || strcmp(extension, ".cjs") == 0);
}

typedef struct {
    bool go;
    bool js;
} pd_decl_languages_t;

static void pd_decl_language(const char *path, int start, int end, void *userdata) {
    (void)start;
    (void)end;
    pd_decl_languages_t *languages = userdata;
    CBMLanguage lang = cbm_language_for_filename(path);
    languages->go |= lang == CBM_LANG_GO;
    languages->js |= pd_js_language(lang);
}

bool cbm_pipeline_mixed_declaration(const cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *node) {
    if (!node || !node->file_path || !node->properties_json ||
        !strstr(node->properties_json, "\"decl_ambiguous\"")) {
        return false;
    }
    pd_decl_languages_t languages = {0};
    pd_decl_language(node->file_path, node->start_line, node->end_line, &languages);
    cbm_gbuf_foreach_span(gbuf, node, pd_decl_language, &languages);
    return languages.go && languages.js;
}

bool cbm_pipeline_go_reference_target_allowed(const cbm_gbuf_node_t *node) {
    bool ambiguous = false;
    return pd_decl_ambiguous(node, &ambiguous) && !ambiguous;
}

bool cbm_pipeline_call_is_self(const cbm_gbuf_node_t *source, const cbm_gbuf_node_t *target,
                               const CBMCall *call, CBMLanguage lang) {
    if (source->id == target->id)
        return true;
    if (lang != CBM_LANG_GO || !call->enclosing_func_qn)
        return false;
    if (strcmp(call->enclosing_func_qn, target->qualified_name) == 0)
        return true;
    if (!source->qualified_name || strcmp(source->qualified_name, call->enclosing_func_qn) != 0 ||
        !source->properties_json || !strstr(source->properties_json, "\"go_physical_decl\""))
        return false;
    /* Uncovered compiler sites retain native logical targets after caller binding. */
    yyjson_doc *doc = yyjson_read(source->properties_json, strlen(source->properties_json), 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *marker = yyjson_obj_get(root, "go_physical_decl");
    yyjson_val *ambiguous = yyjson_obj_get(root, "decl_ambiguous");
    bool self = yyjson_is_uint(marker) && yyjson_get_uint(marker) == 1 &&
                (!ambiguous || yyjson_is_false(ambiguous)) &&
                yyjson_equals_str(yyjson_obj_get(root, "go_logical_qn"), target->qualified_name);
    yyjson_doc_free(doc);
    return self;
}

typedef struct {
    const cbm_gbuf_t *gbuf;
    bool go;
    bool js;
    bool mixed;
    bool valid;
} pd_decl_inventory_t;

static void pd_decl_inventory_node(const cbm_gbuf_node_t *node, void *userdata) {
    pd_decl_inventory_t *state = userdata;
    if (!state->mixed && cbm_pipeline_mixed_declaration(state->gbuf, node))
        state->mixed = true;
    if (!state->go && state->valid && node->file_path && node->label &&
        (strcmp(node->label, "Function") == 0 || strcmp(node->label, "Method") == 0) &&
        cbm_language_for_filename(node->file_path) == CBM_LANG_GO) {
        state->valid = pd_decl_ambiguous(node, &state->go);
    }
    if (!state->js && state->valid && node->file_path && node->label &&
        strcmp(node->label, "Function") == 0 &&
        pd_js_language(cbm_language_for_filename(node->file_path))) {
        state->valid = pd_decl_ambiguous(node, &state->js);
    }
}

static bool pd_alias_matches(const cbm_gbuf_node_t *node, const CBMDefinition *def, const char *rel,
                             const char *sha, bool js) {
    if (!node || !node->label || !node->name || !node->file_path || !node->properties_json ||
        strcmp(node->label, def->label) != 0 || strcmp(node->name, def->name) != 0 ||
        strcmp(node->file_path, rel) != 0) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(node->properties_json, strlen(node->properties_json), 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *start = yyjson_obj_get(root, "name_start_byte");
    yyjson_val *end = yyjson_obj_get(root, "name_end_byte");
    yyjson_val *origin = yyjson_obj_get(root, "name_source_origin");
    yyjson_val *marker = yyjson_obj_get(root, js ? "js_physical_decl" : "go_physical_decl");
    bool matches = doc && yyjson_is_uint(start) && yyjson_is_uint(end) && yyjson_is_uint(origin) &&
                   yyjson_is_uint(marker) && yyjson_get_uint(start) == def->name_start_byte &&
                   yyjson_get_uint(end) == def->name_end_byte &&
                   yyjson_get_uint(origin) == CBM_SOURCE_ORIGIN_RAW &&
                   yyjson_get_uint(marker) == 1 &&
                   yyjson_equals_str(yyjson_obj_get(root, "source_sha256"), sha) &&
                   yyjson_equals_str(yyjson_obj_get(root, js ? "js_logical_qn" : "go_logical_qn"),
                                     def->qualified_name) &&
                   !yyjson_is_true(yyjson_obj_get(root, "decl_ambiguous"));
    yyjson_doc_free(doc);
    return matches;
}

static const cbm_gbuf_node_t *pd_owner_file(const cbm_gbuf_t *gbuf, const char *project,
                                            const char *rel) {
    const cbm_gbuf_node_t *file = cbm_pipeline_file_node(gbuf, project, rel);
    /* Dotted directory names can produce the same qualified name as nested paths. */
    return file && file->label && strcmp(file->label, "File") == 0 && file->file_path &&
                   strcmp(file->file_path, rel) == 0
               ? file
               : NULL;
}

static bool pd_materialize_one(cbm_pipeline_ctx_t *ctx, const CBMDefinition *def, const char *rel,
                               const CBMFileResult *result, const char *alias, bool js) {
    const char *sha = result->raw_source_sha256;
    const cbm_gbuf_node_t *existing = cbm_gbuf_find_by_qn(ctx->gbuf, alias);
    int64_t id = existing ? existing->id : 0;
    if (existing && !pd_alias_matches(existing, def, rel, sha, js)) {
        return false;
    }
    if (!existing) {
        char stack[CBM_SZ_2K];
        size_t size = sizeof(stack);
        char *props = pd_props_buf(def, stack, &size);
        if (size < pd_props_size(def)) {
            return false; /* The legacy buffer fallback must not hide OOM here. */
        }
        build_def_props(props, size, def, sha);
        size_t length = strlen(props);
        const char *build_header = result->go_build_header_sha256;
        bool have_header = !js && strcmp(def->label, "Function") == 0 && build_header[0];
        size_t capacity = length + pd_str_field_len("go_logical_qn", def->qualified_name) + 32;
        if (have_header)
            capacity += pd_str_field_len("go_build_header_sha256", build_header);
        char *physical_props = cbm_alloc(CBM_MEM_CLASS_GBUF_STRING, capacity);
        bool valid = physical_props && length > 1 && props[length - 1] == '}';
        if (valid) {
            size_t pos = length - 1;
            memcpy(physical_props, props, pos);
            append_json_string(physical_props, capacity, &pos,
                               js ? "js_logical_qn" : "go_logical_qn", def->qualified_name);
            if (have_header)
                append_json_string(physical_props, capacity, &pos, "go_build_header_sha256",
                                   build_header);
            int n = snprintf(physical_props + pos, capacity - pos, ",\"%s_physical_decl\":1}",
                             js ? "js" : "go");
            valid = n > 0 && (size_t)n < capacity - pos;
        }
        if (valid) {
            id = cbm_gbuf_upsert_node(ctx->gbuf, def->label, def->name, alias, rel,
                                      (int)def->start_line, (int)def->end_line, physical_props);
        }
        cbm_free(CBM_MEM_CLASS_GBUF_STRING, physical_props);
        if (props != stack) {
            cbm_free(CBM_MEM_CLASS_GBUF_STRING, props);
        }
        if (!valid || id <= 0 ||
            !pd_alias_matches(cbm_gbuf_find_by_qn(ctx->gbuf, alias), def, rel, sha, js)) {
            return false;
        }
    }
    const cbm_gbuf_node_t *file = pd_owner_file(ctx->gbuf, ctx->project_name, rel);
    if (!file || cbm_gbuf_insert_edge(ctx->gbuf, file->id, id, "DEFINES", "{}") <= 0) {
        return false;
    }
    const cbm_gbuf_node_t *method = cbm_gbuf_find_by_id(ctx->gbuf, id);
    const cbm_gbuf_node_t *parent =
        cbm_pipeline_method_parent(ctx, def, method, rel, js ? CBM_LANG_JAVASCRIPT : CBM_LANG_GO);
    return !parent || cbm_gbuf_insert_edge(ctx->gbuf, parent->id, id, "DEFINES_METHOD", "{}") > 0;
}

static bool pd_js_proof_callable(const TSTree *tree, const CBMDefinition *def, const char *source,
                                 bool classic_script, bool local_const_js, unsigned *remaining) {
    TSNode root = ts_tree_root_node(tree);
    TSNode name =
        ts_node_named_descendant_for_byte_range(root, def->name_start_byte, def->name_end_byte);
    if (ts_node_is_null(name) || ts_node_start_byte(name) != def->name_start_byte ||
        ts_node_end_byte(name) != def->name_end_byte)
        return false;
    TSNode decl = ts_node_parent(name);
    if (ts_node_is_null(decl) ||
        !ts_node_eq(name, ts_node_child_by_field_name(decl, TS_FIELD("name"))))
        return false;
    TSNode statement = ts_node_parent(decl);
    if (classic_script && strcmp(ts_node_type(decl), "function_declaration") == 0 &&
        ts_node_eq(statement, root))
        return true;
    if (strcmp(ts_node_type(decl), "variable_declarator") != 0 ||
        strcmp(ts_node_type(statement), "lexical_declaration") != 0)
        return false;
    TSNode kind = ts_node_child_by_field_name(statement, TS_FIELD("kind"));
    TSNode value = ts_node_child_by_field_name(decl, TS_FIELD("value"));
    TSNode body = ts_node_parent(statement);
    TSNode owner = ts_node_parent(body);
    if (ts_node_is_null(kind) || ts_node_is_null(value) || ts_node_is_null(owner) ||
        strcmp(ts_node_type(kind), "const") != 0)
        return false;
    bool arrow = strcmp(ts_node_type(value), "arrow_function") == 0;
    if (local_const_js && arrow) {
        if (cbm_ts_js_const_if_block(body))
            return true;
        if (strcmp(ts_node_type(name), "identifier") == 0 && cbm_ts_js_const_program_block(body))
            return cbm_ts_js_program_arrow_has_direct_call(root, body, name, source, def->name,
                                                           remaining);
    }
    return (arrow || strcmp(ts_node_type(value), "function_expression") == 0) &&
           strcmp(ts_node_type(body), "statement_block") == 0 &&
           ts_node_eq(ts_node_child_by_field_name(owner, TS_FIELD("body")), body) &&
           (strstr(ts_node_type(owner), "function") ||
            strcmp(ts_node_type(owner), "method_definition") == 0);
}

static int pd_prepare_declarations(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                   int file_count, CBMFileResult **cache) {
    if (!ctx || !ctx->gbuf || file_count < 0 || (file_count && !files)) {
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    pd_decl_inventory_t state = {.gbuf = ctx->gbuf, .valid = true};
    cbm_gbuf_foreach_node(ctx->gbuf, pd_decl_inventory_node, &state);
    if (!state.valid)
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    if (!state.go && !state.js && !state.mixed)
        return 0;
    if (ctx->incremental_declarations) {
        /* The other owner may be in a file outside the incremental input. */
        cbm_log_info("incremental.fallback", "reason", "declarations_became_ambiguous");
        return CBM_PIPELINE_FORCE_FULL_REINDEX;
    }
    ctx->mixed_declarations = state.mixed;
    for (int i = 0; i < file_count; i++) {
        bool js = pd_js_language(files[i].language);
        const char *extension = files[i].rel_path ? strrchr(files[i].rel_path, '.') : NULL;
        bool classic_js =
            files[i].language == CBM_LANG_JAVASCRIPT && extension && strcmp(extension, ".js") == 0;
        bool local_const_js = pd_local_const_js(files[i].language, extension);
        if (files[i].language != CBM_LANG_GO && !(js && (state.mixed || state.js))) {
            continue;
        }
        if (!files[i].path || !files[i].rel_path || cbm_pipeline_check_cancel(ctx)) {
            return CBM_PIPELINE_ABORT_PRESERVE_DB;
        }
        if ((!cache || !cache[i]) && (!ctx->spill || !cbm_result_spill_has(ctx->spill, i))) {
            if (!cache)
                return CBM_PIPELINE_ABORT_PRESERVE_DB;
            continue; /* Empty or skipped inputs contributed no declarations. */
        }
        bool loaded = false, valid = true;
        CBMFileResult *result = cbm_pipeline_result_acquire(ctx, cache, i, NULL, &loaded);
        char *source = NULL;
        int source_len = 0;
        TSParser *parser = NULL;
        TSTree *parsed = NULL;
        unsigned program_call_budget = 1048576;
        CBMArena aliases;
        cbm_arena_init_lazy(&aliases, CBM_ARENA_APPEND_BLOCK);
        if (!result || result->defs.count < 0 || (result->defs.count && !result->defs.items)) {
            valid = false;
        }
        for (int d = 0; valid && d < result->defs.count; d++) {
            const CBMDefinition *def = &result->defs.items[d];
            bool callable = pd_callable(def);
            bool go_field = !js && state.mixed && def->label && strcmp(def->label, "Field") == 0;
            if ((!callable && !go_field) || !def->qualified_name) {
                continue;
            }
            const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(ctx->gbuf, def->qualified_name);
            bool ambiguous = false;
            bool proof_target = false;
            if (js || go_field) {
                ambiguous = cbm_pipeline_mixed_declaration(ctx->gbuf, node) &&
                            (js || strcmp(node->file_path, files[i].rel_path) != 0);
                if (!ambiguous && js && state.js && strcmp(def->label, "Function") == 0) {
                    valid = pd_decl_ambiguous(node, &proof_target);
                    ambiguous = proof_target;
                }
            } else {
                valid = pd_decl_ambiguous(node, &ambiguous);
            }
            if (!valid || !ambiguous) {
                continue;
            }
            if (!source) {
                source = read_file(files[i].path, &source_len, NULL, NULL);
                char current_sha[65] = {0};
                if (source) {
                    cbm_sha256_hex(source, (size_t)source_len, current_sha);
                }
                valid = source && strcmp(current_sha, result->raw_source_sha256) == 0;
            }
            if (!valid) {
                break;
            }
            bool raw_name = def->name && def->name_source_origin == CBM_SOURCE_ORIGIN_RAW &&
                            (!def->file_path || strcmp(def->file_path, files[i].rel_path) == 0) &&
                            def->name_end_byte > def->name_start_byte &&
                            def->name_end_byte <= (uint32_t)source_len &&
                            strlen(def->name) == def->name_end_byte - def->name_start_byte &&
                            memcmp(source + def->name_start_byte, def->name,
                                   def->name_end_byte - def->name_start_byte) == 0;
            if (proof_target) {
                if (!raw_name)
                    continue;
                if (!result->cached_tree && !parser) {
                    parser = ts_parser_new();
                    if (parser &&
                        ts_parser_set_language(parser, cbm_ts_language(files[i].language)))
                        parsed = cbm_parse_source(parser, source, (uint32_t)source_len,
                                                  (TSParseOptions){0});
                }
                const TSTree *tree = result->cached_tree ? result->cached_tree : parsed;
                if (!tree || !pd_js_proof_callable(tree, def, source, classic_js, local_const_js,
                                                   &program_call_budget))
                    continue;
            }
            valid = raw_name;
            char *alias =
                valid ? (js ? cbm_compiler_js_declaration_qn : cbm_compiler_go_declaration_qn)(
                            &aliases, def->qualified_name, files[i].rel_path, def->label,
                            result->raw_source_sha256, def->name_start_byte, def->name_end_byte,
                            CBM_SOURCE_ORIGIN_RAW)
                      : NULL;
            valid = alias && pd_materialize_one(ctx, def, files[i].rel_path, result, alias, js);
        }
        if (parsed)
            ts_tree_delete(parsed);
        if (parser)
            ts_parser_delete(parser);
        cbm_free(CBM_MEM_CLASS_EXTRACT, source);
        cbm_arena_destroy(&aliases);
        cbm_pipeline_result_release(result, loaded);
        if (!valid) {
            return CBM_PIPELINE_ABORT_PRESERVE_DB;
        }
    }
    return 0;
}

typedef struct {
    int64_t retained_max_id;
    int status;
} pd_repair_check_t;

static void pd_check_repaired_declaration(const cbm_gbuf_node_t *node, void *userdata) {
    pd_repair_check_t *check = userdata;
    if (node->id <= check->retained_max_id || check->status) {
        return;
    }
    bool ambiguous = false;
    if (!pd_decl_ambiguous(node, &ambiguous)) {
        check->status = CBM_PIPELINE_ABORT_PRESERVE_DB;
    } else if (ambiguous) {
        check->status = CBM_PIPELINE_FORCE_FULL_REINDEX;
    }
}

int cbm_pipeline_prepare_declarations(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                      int file_count, CBMFileResult **cache) {
    int rc;
    if (ctx && ctx->isolated_declarations && ctx->gbuf && ctx->incremental_declarations &&
        ctx->standin_max_id > 0 && file_count > 0 && files) {
        pd_repair_check_t check = {.retained_max_id = ctx->standin_max_id};
        cbm_gbuf_foreach_node(ctx->gbuf, pd_check_repaired_declaration, &check);
        rc = check.status;
    } else {
        rc = pd_prepare_declarations(ctx, files, file_count, cache);
    }
    if (rc == CBM_PIPELINE_ABORT_PRESERVE_DB && ctx)
        cbm_pipeline_mark_unresolved_capture_failed(ctx->pipeline);
    return rc;
}

typedef struct pd_go_owner {
    const CBMDefinition *def;
    const char *alias;
    const struct pd_go_owner *next;
} pd_go_owner_t;

typedef struct {
    const cbm_gbuf_t *gbuf;
    CBMFileResult *result;
    const char *rel;
    const char *project;
    CBMHashTable *map;
    const TSTree *tree;
    const char *file_qn;
    bool duplicates;
} pd_go_owners_t;

static const pd_go_owner_t *pd_go_owner_get(const CBMHashTable *map, const char *qn) {
    return map && qn ? cbm_ht_get(map, qn) : NULL;
}

static bool pd_go_add_owner(pd_go_owners_t *owners, const CBMDefinition *def) {
    CBMFileResult *result = owners->result;
    const char *rel = owners->rel;
    char *alias =
        def->name && def->name_source_origin == CBM_SOURCE_ORIGIN_RAW &&
                (!def->file_path || strcmp(def->file_path, rel) == 0)
            ? cbm_compiler_go_declaration_qn(&result->arena, def->qualified_name, rel, def->label,
                                             result->raw_source_sha256, def->name_start_byte,
                                             def->name_end_byte, CBM_SOURCE_ORIGIN_RAW)
            : NULL;
    if (!alias || !pd_alias_matches(cbm_gbuf_find_by_qn(owners->gbuf, alias), def, rel,
                                    result->raw_source_sha256, false))
        return false;
    const pd_go_owner_t *prior = pd_go_owner_get(owners->map, def->qualified_name);
    if (prior && strcmp(prior->def->name, def->name) != 0)
        return false;
    for (const pd_go_owner_t *owner = prior; owner; owner = owner->next) {
        if (strcmp(owner->alias, alias) == 0)
            return true;
    }
    if (!owners->map)
        owners->map = cbm_ht_create((uint32_t)result->defs.count);
    pd_go_owner_t *owner = owners->map ? cbm_arena_alloc(&result->arena, sizeof(*owner)) : NULL;
    if (!owner)
        return false;
    *owner = (pd_go_owner_t){.def = def, .alias = alias, .next = prior};
    cbm_ht_set(owners->map, def->qualified_name, owner);
    owners->duplicates |= prior != NULL;
    return pd_go_owner_get(owners->map, def->qualified_name) == owner;
}

static bool pd_go_owner_mapping(pd_go_owners_t *owners) {
    for (int d = 0; d < owners->result->defs.count; d++) {
        const CBMDefinition *def = &owners->result->defs.items[d];
        if (!pd_callable(def) || !def->qualified_name) {
            continue;
        }
        bool ambiguous = false;
        if (!pd_decl_ambiguous(cbm_gbuf_find_by_qn(owners->gbuf, def->qualified_name),
                               &ambiguous) ||
            (ambiguous && !pd_go_add_owner(owners, def)))
            return false;
    }
    return true;
}

static TSTree *pd_go_raw_tree(const char *path, const char *expected_sha) {
    int length = 0;
    char *source = read_file(path, &length, NULL, NULL);
    if (!source)
        return NULL;
    char sha[65];
    cbm_sha256_hex(source, (size_t)length, sha);
    TSParser *parser = strcmp(sha, expected_sha) == 0 ? ts_parser_new() : NULL;
    TSTree *tree = parser && ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_GO))
                       ? cbm_parse_source(parser, source, (uint32_t)length, (TSParseOptions){0})
                       : NULL;
    if (parser)
        ts_parser_delete(parser);
    cbm_free(CBM_MEM_CLASS_EXTRACT, source);
    return tree;
}

static const char *pd_go_owner_at(const pd_go_owner_t *owner, const TSTree *tree, uint32_t start,
                                  uint32_t end) {
    if (!tree || end <= start)
        return NULL;
    TSNode root = ts_tree_root_node(tree);
    TSNode site = ts_node_named_descendant_for_byte_range(root, start, end);
    for (TSNode node = site; !ts_node_is_null(node); node = ts_node_parent(node)) {
        const char *kind = ts_node_type(node);
        if (strcmp(kind, "function_declaration") != 0 && strcmp(kind, "method_declaration") != 0 &&
            strcmp(kind, "method_elem") != 0)
            continue;
        TSNode name = ts_node_child_by_field_name(node, TS_FIELD("name"));
        if (ts_node_is_null(name))
            return NULL;
        uint32_t name_start = ts_node_start_byte(name), name_end = ts_node_end_byte(name);
        for (; owner; owner = owner->next) {
            if (owner->def->name_start_byte == name_start && owner->def->name_end_byte == name_end)
                return owner->alias;
        }
        return NULL;
    }
    return NULL;
}

static bool pd_go_bind_file_owner(pd_go_owners_t *owners, const char **caller) {
    if (!owners->file_qn) {
        const cbm_gbuf_node_t *file = pd_owner_file(owners->gbuf, owners->project, owners->rel);
        if (!file)
            return false;
        owners->file_qn = cbm_arena_strdup(&owners->result->arena, file->qualified_name);
        if (!owners->file_qn)
            return false;
    }
    *caller = owners->file_qn;
    return true;
}

static bool pd_go_bind_caller(pd_go_owners_t *owners, const char **caller, uint32_t start,
                              uint32_t end, bool require_owner) {
    if (!*caller)
        return true;
    const pd_go_owner_t *owner = pd_go_owner_get(owners->map, *caller);
    if (owner) {
        const char *bound =
            owner->next ? pd_go_owner_at(owner, owners->tree, start, end) : owner->alias;
        if (!bound)
            return pd_go_bind_file_owner(owners, caller);
        *caller = bound;
        return true;
    }
    const char *module = owners->result->module_qn;
    bool module_scope = module && strcmp(module, *caller) == 0;
    if (!require_owner && !module_scope)
        return true;
    bool ambiguous = false;
    if (!pd_decl_ambiguous(cbm_gbuf_find_by_qn(owners->gbuf, *caller), &ambiguous))
        return false;
    return !ambiguous || (module_scope && pd_go_bind_file_owner(owners, caller));
}

static bool pd_go_unconstrained_name(const char *rel) {
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    const char *dot = strchr(base, '.');
    /* Go checks implicit tags before the first dot. */
    return base[0] != '_' && dot && dot != base && strcmp(dot, ".go") == 0 &&
           !cbm_doclinks_go_name_constrained(rel);
}

static const char *pd_go_build_target(const cbm_gbuf_t *gbuf, const char *rel, size_t stem,
                                      const char *header, const char *name, const char *logical,
                                      const char **strategy) {
    bool ambiguous = false;
    if (!pd_decl_ambiguous(cbm_gbuf_find_by_qn(gbuf, logical), &ambiguous) || !ambiguous)
        return NULL;
    const cbm_gbuf_node_t **nodes = NULL;
    int count = 0;
    cbm_gbuf_find_by_name(gbuf, name, &nodes, &count);
    const char *target = NULL;
    const char *slash = strrchr(rel, '/');
    size_t dir_len = slash ? (size_t)(slash + 1 - rel) : 0;
    bool ordinary_name = pd_go_unconstrained_name(rel);
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *node = nodes[i];
        const char *path = node->file_path;
        if (!path || !node->properties_json || strcmp(node->label, "Function") != 0 ||
            strncmp(path, rel, dir_len) != 0 || strchr(path + dir_len, '/'))
            continue;
        size_t len = strlen(path);
        if (len < 3 || strcmp(path + len - 3, ".go") != 0 ||
            (len >= 8 && strcmp(path + len - 8, "_test.go") == 0))
            continue;
        /* A test/production stem shares implicit tags. Other filenames must
         * add no constraints beyond the byte-identical explicit header. */
        bool same_stem = stem && len == stem + 3 && strncmp(path, rel, stem) == 0;
        if (!same_stem && !(ordinary_name && pd_go_unconstrained_name(path)))
            continue;
        yyjson_doc *doc = yyjson_read(node->properties_json, strlen(node->properties_json), 0);
        yyjson_val *props = yyjson_doc_get_root(doc);
        bool matches = yyjson_get_uint(yyjson_obj_get(props, "go_physical_decl")) == 1 &&
                       yyjson_equals_str(yyjson_obj_get(props, "go_logical_qn"), logical) &&
                       yyjson_equals_str(yyjson_obj_get(props, "go_build_header_sha256"), header);
        yyjson_doc_free(doc);
        if (matches) {
            if (target)
                return NULL;
            target = node->qualified_name;
            *strategy = same_stem ? "lsp_go_test_variant" : "lsp_go_build_variant";
        }
    }
    return target;
}

static void pd_go_bind_direct_target(const cbm_gbuf_t *gbuf, const CBMHashTable *mapping,
                                     const char *module_qn, const char *rel, size_t test_stem,
                                     const char *build_header, CBMResolvedCall *call) {
    if ((!mapping && !build_header) || !module_qn || !call->callee_qn || call->reason ||
        call->confidence <= 0.0f || call->kind != CBM_RESOLVED_INVOCATION ||
        call->site_end_byte <= call->site_start_byte || !call->strategy ||
        strcmp(call->strategy, "lsp_direct") != 0)
        return;

    const char *name = strrchr(call->callee_qn, '.');
    if (!name || (size_t)(name - call->callee_qn) != strlen(module_qn) ||
        strncmp(call->callee_qn, module_qn, (size_t)(name - call->callee_qn)) != 0)
        return;

    const pd_go_owner_t *owner = pd_go_owner_get(mapping, call->callee_qn);
    if (owner && owner->next)
        return;
    const char *bound = owner ? owner->alias : NULL;
    const cbm_gbuf_node_t *target = bound ? cbm_gbuf_find_by_qn(gbuf, bound) : NULL;
    /* A build that includes this call also includes this file's package function. */
    const char *strategy = "lsp_go_same_file";
    if (!target || strcmp(target->label, "Function") != 0) {
        if (!build_header)
            return;
        bound = pd_go_build_target(gbuf, rel, test_stem, build_header, name + 1, call->callee_qn,
                                   &strategy);
        if (!bound)
            return;
    }
    call->reason = name + 1;
    call->callee_qn = bound;
    call->strategy = strategy;
}

static bool pd_go_bind_references(pd_go_owners_t *owners) {
    CBMFileResult *result = owners->result;
    for (int i = 0; i < result->usages.count; i++) {
        CBMUsage *usage = &result->usages.items[i];
        if (usage->source_origin == CBM_SOURCE_ORIGIN_RAW &&
            !pd_go_bind_caller(owners, &usage->enclosing_func_qn, usage->site_start_byte,
                               usage->site_end_byte, false))
            return false;
    }
    for (int i = 0; i < result->rw.count; i++) {
        if (!pd_go_bind_caller(owners, &result->rw.items[i].enclosing_func_qn, 0, 0, false))
            return false;
    }
    return true;
}

static bool pd_go_bind_invocations(pd_go_owners_t *owners) {
    CBMFileResult *result = owners->result;
    const char *rel = owners->rel;
    static const char suffix[] = "_test.go";
    size_t rel_len = strlen(rel);
    size_t stem = rel_len >= sizeof(suffix) ? rel_len - (sizeof(suffix) - 1) : 0;
    bool production_pair = stem < sizeof("_test") - 1 || memcmp(rel + stem - (sizeof("_test") - 1),
                                                                "_test", sizeof("_test") - 1) != 0;
    size_t test_stem = stem && strcmp(rel + stem, suffix) == 0 && production_pair ? stem : 0;
    const char *build_header =
        result->go_build_header_sha256[0] ? result->go_build_header_sha256 : NULL;
    for (int i = 0; i < result->calls.count; i++) {
        CBMCall *call = &result->calls.items[i];
        if (call->source_origin == CBM_SOURCE_ORIGIN_RAW &&
            !pd_go_bind_caller(owners, &call->enclosing_func_qn, call->site_start_byte,
                               call->site_end_byte, true))
            return false;
    }
    for (int i = 0; i < result->resolved_calls.count; i++) {
        CBMResolvedCall *call = &result->resolved_calls.items[i];
        if (call->source_origin != CBM_SOURCE_ORIGIN_RAW)
            continue;
        if (!pd_go_bind_caller(owners, &call->caller_qn, call->site_start_byte, call->site_end_byte,
                               true))
            return false;
        if (!result->has_error && !result->parse_incomplete)
            pd_go_bind_direct_target(owners->gbuf, owners->map, result->module_qn, rel, test_stem,
                                     build_header, call);
    }
    return true;
}

bool cbm_pipeline_bind_go_callers(const cbm_gbuf_t *gbuf, CBMFileResult *result,
                                  const cbm_file_info_t *file, const char *project) {
    if (!gbuf || !result || !file || !file->path || !file->rel_path || !project ||
        result->defs.count < 0 || (result->defs.count && !result->defs.items) ||
        result->calls.count < 0 || (result->calls.count && !result->calls.items) ||
        result->resolved_calls.count < 0 ||
        (result->resolved_calls.count && !result->resolved_calls.items) ||
        result->usages.count < 0 || (result->usages.count && !result->usages.items) ||
        result->rw.count < 0 || (result->rw.count && !result->rw.items))
        return false;

    pd_go_owners_t owners = {.gbuf = gbuf,
                             .result = result,
                             .rel = file->rel_path,
                             .project = project,
                             .tree = result->cached_tree};
    bool valid = pd_go_owner_mapping(&owners);
    TSTree *parsed = NULL;
    if (valid && owners.duplicates && !owners.tree) {
        parsed = pd_go_raw_tree(file->path, result->raw_source_sha256);
        owners.tree = parsed;
        valid = parsed != NULL;
    }
    valid = valid && pd_go_bind_references(&owners) && pd_go_bind_invocations(&owners);
    if (parsed)
        ts_tree_delete(parsed);
    cbm_ht_free(owners.map);
    return valid;
}

typedef struct {
    const char *logical;
    const char *physical;
    uint32_t start;
    uint32_t end;
    bool module_function;
} pd_js_owner_t;

static TSNode pd_js_callable(TSNode root, const CBMDefinition *def) {
    TSNode name =
        ts_node_named_descendant_for_byte_range(root, def->name_start_byte, def->name_end_byte);
    if (ts_node_is_null(name) || ts_node_start_byte(name) != def->name_start_byte ||
        ts_node_end_byte(name) != def->name_end_byte)
        return (TSNode){0};
    TSNode parent = ts_node_parent(name);
    if (ts_node_is_null(parent))
        return (TSNode){0};
    const char *kind = ts_node_type(parent);
    if (strcmp(kind, "variable_declarator") == 0 || strcmp(kind, "public_field_definition") == 0 ||
        strcmp(kind, "pair") == 0)
        return ts_node_child_by_field_name(parent, TS_FIELD("value"));
    return parent;
}

static const char *pd_js_site_owner(const cbm_gbuf_t *gbuf, const pd_js_owner_t *owners, int count,
                                    const char *logical, const char *module_qn, uint32_t start,
                                    uint32_t end) {
    if (!logical || (module_qn && strcmp(logical, module_qn) == 0) ||
        !cbm_pipeline_mixed_declaration(gbuf, cbm_gbuf_find_by_qn(gbuf, logical)))
        return logical;
    const pd_js_owner_t *best = NULL;
    for (int i = 0; i < count; i++) {
        const pd_js_owner_t *owner = &owners[i];
        if (end <= start || owner->start > start || owner->end < end ||
            strcmp(owner->logical, logical) != 0)
            continue;
        if (!best || owner->end - owner->start < best->end - best->start)
            best = owner;
    }
    return best ? best->physical : NULL;
}

static bool pd_js_native_dynamic(const CBMResolvedCall *row) {
    return row->kind == CBM_RESOLVED_INVOCATION && row->source_origin == CBM_SOURCE_ORIGIN_RAW &&
           row->site_start_byte < row->site_end_byte && row->caller_qn && row->callee_qn &&
           row->confidence == 0 && row->strategy && strcmp(row->strategy, "lsp_unresolved") == 0 &&
           row->reason && strcmp(row->reason, "dynamic_callable_target_unknown") == 0;
}

static const CBMDefinition *pd_js_raw_function_at(const CBMDefArray *defs, TSNode id,
                                                  const char *source, const char *path) {
    uint32_t start = ts_node_start_byte(id), end = ts_node_end_byte(id);
    const CBMDefinition *match = NULL;
    for (int i = 0; i < defs->count; i++) {
        const CBMDefinition *def = &defs->items[i];
        if (def->name_source_origin != CBM_SOURCE_ORIGIN_RAW || def->name_start_byte != start ||
            def->name_end_byte != end || !def->name || !def->qualified_name || !def->label ||
            strcmp(def->label, "Function") != 0 ||
            (def->file_path && strcmp(def->file_path, path) != 0) ||
            strlen(def->name) != end - start || memcmp(def->name, source + start, end - start) != 0)
            continue;
        if (match)
            return NULL;
        match = def;
    }
    return match;
}

static bool pd_js_exact_caller(const cbm_gbuf_node_t *node, const CBMDefinition *def,
                               const char *path, const char *sha) {
    if (!node || !node->label || !node->name || !node->file_path || !node->properties_json ||
        strcmp(node->label, "Function") != 0 || strcmp(node->name, def->name) != 0 ||
        strcmp(node->file_path, path) != 0)
        return false;
    yyjson_doc *doc = yyjson_read(node->properties_json, strlen(node->properties_json), 0);
    yyjson_val *props = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *ambiguous = yyjson_obj_get(props, "decl_ambiguous");
    yyjson_val *start = yyjson_obj_get(props, "name_start_byte");
    yyjson_val *end = yyjson_obj_get(props, "name_end_byte");
    yyjson_val *origin = yyjson_obj_get(props, "name_source_origin");
    bool exact = (!ambiguous || yyjson_is_false(ambiguous)) && yyjson_is_uint(start) &&
                 yyjson_get_uint(start) == def->name_start_byte && yyjson_is_uint(end) &&
                 yyjson_get_uint(end) == def->name_end_byte && yyjson_is_uint(origin) &&
                 yyjson_get_uint(origin) == CBM_SOURCE_ORIGIN_RAW &&
                 yyjson_equals_str(yyjson_obj_get(props, "source_sha256"), sha);
    yyjson_doc_free(doc);
    return exact;
}

typedef struct {
    uint64_t span;
    int call_index;
} pd_js_raw_call_t;

static uint64_t pd_js_call_span(uint32_t start, uint32_t end) {
    return ((uint64_t)start << 32) | end;
}

static int pd_js_call_span_cmp(const void *left, const void *right) {
    const pd_js_raw_call_t *a = left, *b = right;
    return (a->span > b->span) - (a->span < b->span);
}

static pd_js_raw_call_t *pd_js_raw_calls(const CBMFileResult *result, size_t *count) {
    size_t capacity = (size_t)result->resolved_calls.count + (size_t)result->calls.count;
    // shortcut: skip very large carrier indexes until the pipeline's call inventory can be shared.
    if (capacity == 0 || capacity > 262144)
        return NULL;
    pd_js_raw_call_t *rows = cbm_alloc(CBM_MEM_CLASS_RESOLVE, capacity * sizeof(*rows));
    if (!rows)
        return NULL;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *row = &result->resolved_calls.items[i];
        if (row->kind == CBM_RESOLVED_INVOCATION && row->source_origin == CBM_SOURCE_ORIGIN_RAW &&
            row->site_start_byte < row->site_end_byte)
            rows[(*count)++] =
                (pd_js_raw_call_t){pd_js_call_span(row->site_start_byte, row->site_end_byte), -1};
    }
    for (int i = 0; i < result->calls.count; i++) {
        const CBMCall *call = &result->calls.items[i];
        if (call->source_origin == CBM_SOURCE_ORIGIN_RAW &&
            call->site_start_byte < call->site_end_byte)
            rows[(*count)++] =
                (pd_js_raw_call_t){pd_js_call_span(call->site_start_byte, call->site_end_byte), i};
    }
    qsort(rows, *count, sizeof(*rows), pd_js_call_span_cmp);
    return rows;
}

static CBMCall *pd_js_unique_raw_carrier(CBMFileResult *result, const CBMResolvedCall *row,
                                         const pd_js_raw_call_t *rows, size_t count, bool member) {
    uint64_t span = pd_js_call_span(row->site_start_byte, row->site_end_byte);
    size_t first = 0, last = count;
    while (first < last) {
        size_t middle = first + (last - first) / 2;
        if (rows[middle].span < span)
            first = middle + 1;
        else
            last = middle;
    }
    if (count - first < 2 || rows[first].span != span || rows[first + 1].span != span ||
        (count - first > 2 && rows[first + 2].span == span))
        return NULL;
    int a = rows[first].call_index, b = rows[first + 1].call_index;
    if ((a < 0) == (b < 0))
        return NULL;
    CBMCall *call = &result->calls.items[a < 0 ? b : a];
    if (!call->enclosing_func_qn || !call->callee_name ||
        strcmp(call->enclosing_func_qn, row->caller_qn) != 0)
        return NULL;
    bool matches = member ? cbm_pipeline_invocation_leaf_matches(row, call, 2)
                          : !call->is_method && strcmp(call->callee_name, row->callee_qn) == 0;
    return matches ? call : NULL;
}

static bool pd_js_object_owner(const cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *node,
                               const char *path) {
    bool ambiguous;
    if (!node || !node->label || !node->file_path || strcmp(node->file_path, path) != 0 ||
        !pd_decl_ambiguous(node, &ambiguous) || ambiguous)
        return false;
    if (strcmp(node->label, "Module") != 0)
        return true;

    // Modules lack declaration byte anchors and can share a QN across files.
    const cbm_gbuf_edge_t **owners;
    int count;
    if (cbm_gbuf_find_edges_by_target_type(gbuf, node->id, "DEFINES", &owners, &count) != 0 ||
        count != 1)
        return false;
    const cbm_gbuf_node_t *file = cbm_gbuf_find_by_id(gbuf, owners[0]->source_id);
    return file && file->label && strcmp(file->label, "File") == 0 && file->file_path &&
           strcmp(file->file_path, path) == 0;
}

static void pd_js_bind_local_object_calls(const cbm_gbuf_t *gbuf, CBMFileResult *result,
                                          const char *path) {
    size_t count = 0;
    pd_js_raw_call_t *carriers = NULL;
    bool indexed = false;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        CBMResolvedCall *row = &result->resolved_calls.items[i];
        if (!row->strategy || strcmp(row->strategy, CBM_TS_JS_LOCAL_OBJECT_CANDIDATE) != 0)
            continue;
        if (!indexed) {
            carriers = pd_js_raw_calls(result, &count);
            indexed = true;
        }
        CBMCall *carrier =
            carriers ? pd_js_unique_raw_carrier(result, row, carriers, count, true) : NULL;
        if (carrier)
            carrier->requires_lsp_resolution = true;
        const cbm_gbuf_node_t *caller = cbm_gbuf_find_by_qn(gbuf, row->caller_qn);
        const cbm_gbuf_node_t *target = cbm_gbuf_find_by_qn(gbuf, row->callee_qn);
        bool exact = pd_js_object_owner(gbuf, caller, path) &&
                     pd_js_object_owner(gbuf, target, path) &&
                     strcmp(target->label, "Function") == 0;
        if (carrier && exact) {
            row->strategy = "lsp_ts_local_const";
            row->confidence = 0.95f;
            row->reason = NULL;
        } else {
            row->callee_qn = row->reason ? row->reason : row->callee_qn;
            row->strategy = "lsp_unresolved";
            row->confidence = 0;
            row->reason = exact ? "method_not_in_registry" : "ambiguous_declaration";
        }
    }
    cbm_free(CBM_MEM_CLASS_RESOLVE, carriers);
}

typedef struct {
    const char *direct_caller;
    int direct_line;
    CBMTSJSArrowClosure closure;
} pd_js_arrow_binding_t;

static void pd_js_bind_const_arrow_calls(const cbm_gbuf_t *gbuf, CBMFileResult *result,
                                         const cbm_file_info_t *file,
                                         const CBMCompilerFacts *facts) {
    const char *extension = file->rel_path ? strrchr(file->rel_path, '.') : NULL;
    if (!pd_local_const_js(file->language, extension) || result->has_error ||
        result->parse_incomplete || !result->raw_source_sha256[0] || result->defs.count <= 0)
        return;
    int first = 0;
    while (first < result->resolved_calls.count &&
           !pd_js_native_dynamic(&result->resolved_calls.items[first]))
        first++;
    if (first == result->resolved_calls.count)
        return;

    int length = 0;
    char *source = read_file(file->path, &length, NULL, NULL);
    if (!source)
        return;
    char sha[65];
    cbm_sha256_hex(source, (size_t)length, sha);
    TSParser *parser = NULL;
    TSTree *parsed = NULL;
    pd_js_arrow_binding_t *bindings = NULL;
    pd_js_raw_call_t *carriers = NULL;
    if (strcmp(sha, result->raw_source_sha256) != 0)
        goto done;
    const TSTree *tree = result->cached_tree;
    if (!tree) {
        parser = ts_parser_new();
        if (parser && ts_parser_set_language(parser, cbm_ts_language(file->language)))
            parsed = cbm_parse_source(parser, source, (uint32_t)length, (TSParseOptions){0});
        tree = parsed;
    }
    if (!tree)
        goto done;
    TSNode root = ts_tree_root_node(tree);
    if (ts_node_end_byte(root) != (uint32_t)length ||
        !cbm_ts_js_const_arrow_source_safe(root, source))
        goto done;
    bindings =
        cbm_calloc_array(CBM_MEM_CLASS_RESOLVE, (size_t)result->defs.count, sizeof(*bindings));
    size_t carrier_count = 0;
    carriers = bindings ? pd_js_raw_calls(result, &carrier_count) : NULL;
    if (!carriers)
        goto done;
    // shortcut: cap repeated per-file scans until the existing call inventory can be shared.
    enum { DIRECT, NESTED, ONCLICK_SELF, PASS_COUNT };
    for (int pass = DIRECT; pass < PASS_COUNT; pass++) {
        const bool self = pass == ONCLICK_SELF;
        unsigned remaining = 1048576;
        for (int i = first; remaining > 0 && i < result->resolved_calls.count; i++) {
            CBMResolvedCall *row = &result->resolved_calls.items[i];
            if (!pd_js_native_dynamic(row))
                continue;
            TSNode owner_name, target_name;
            bool callback = false;
            bool found =
                pass == DIRECT
                    ? cbm_ts_js_function_body_const_arrow(root, source, row, &owner_name,
                                                          &target_name, &remaining)
                    : cbm_ts_js_nested_const_arrow(root, source, row, &owner_name, &target_name,
                                                   &remaining, &callback, self);
            if (!found)
                continue;
            // Compiler-backed sites retain their original carrier and projection.
            if (self && (!callback || !ts_node_eq(owner_name, target_name) ||
                         cbm_compiler_facts_find_occurrence(
                             facts, file->rel_path, sha, row->site_start_byte, row->site_end_byte)))
                continue;
            bool module_call = ts_node_eq(owner_name, root);
            const cbm_gbuf_node_t *caller = cbm_gbuf_find_by_qn(gbuf, row->caller_qn);
            if (module_call) {
                bool ambiguous;
                if (!result->module_qn || strcmp(result->module_qn, row->caller_qn) != 0 ||
                    !caller || !caller->label || strcmp(caller->label, "Module") != 0 ||
                    !caller->file_path || strcmp(caller->file_path, file->rel_path) != 0 ||
                    !pd_decl_ambiguous(caller, &ambiguous) || ambiguous)
                    continue;
            } else {
                const CBMDefinition *owner =
                    pd_js_raw_function_at(&result->defs, owner_name, source, file->rel_path);
                if (!owner || strcmp(owner->qualified_name, row->caller_qn) != 0 ||
                    (!self && !pd_js_exact_caller(caller, owner, file->rel_path, sha)))
                    continue;
            }
            const CBMDefinition *target =
                pd_js_raw_function_at(&result->defs, target_name, source, file->rel_path);
            if (!target)
                continue;
            pd_js_arrow_binding_t *binding = &bindings[target - result->defs.items];
            if (binding->closure == CBM_TS_JS_ARROW_UNCHECKED) {
                CBMTSJSArrowClosure closure =
                    cbm_ts_js_const_arrow_closure(target_name, source, row->callee_qn, &remaining);
                if (closure != CBM_TS_JS_ARROW_OPEN || remaining > 0)
                    binding->closure = closure;
            }
            if (binding->closure != CBM_TS_JS_ARROW_CLOSED &&
                (pass != DIRECT ||
                 binding->closure != (module_call ? CBM_TS_JS_ARROW_OBSERVER_ARGUMENT
                                                  : CBM_TS_JS_ARROW_DIRECT_ONLY)))
                continue;
            CBMCall *carrier =
                pd_js_unique_raw_carrier(result, row, carriers, carrier_count, false);
            if (!carrier)
                continue;
            // Keep the earlier direct call as the source of the physical edge's properties.
            int line = carrier->start_line;
            if (callback && !self &&
                (!binding->direct_caller || line <= binding->direct_line ||
                 strcmp(binding->direct_caller, row->caller_qn) != 0))
                continue;
            const char *physical = cbm_compiler_js_declaration_qn(
                &result->arena, target->qualified_name, file->rel_path, target->label, sha,
                target->name_start_byte, target->name_end_byte, target->name_source_origin);
            if (!physical || !pd_alias_matches(cbm_gbuf_find_by_qn(gbuf, physical), target,
                                               file->rel_path, sha, true))
                continue;
            if (pass == DIRECT && !module_call && line > 0 &&
                (!binding->direct_line || line < binding->direct_line)) {
                binding->direct_caller = row->caller_qn;
                binding->direct_line = line;
            }
            if (self) {
                carrier->enclosing_func_qn = physical;
                row->caller_qn = physical;
            }
            carrier->requires_lsp_resolution = true;
            row->reason = row->callee_qn;
            row->callee_qn = physical;
            row->strategy = "lsp_ts_local_const";
            row->confidence = 0.95f;
        }
    }
done:
    cbm_free(CBM_MEM_CLASS_RESOLVE, carriers);
    cbm_free(CBM_MEM_CLASS_RESOLVE, bindings);
    if (parsed)
        ts_tree_delete(parsed);
    if (parser)
        ts_parser_delete(parser);
    cbm_free(CBM_MEM_CLASS_EXTRACT, source);
}

bool cbm_pipeline_bind_js_calls(const cbm_pipeline_ctx_t *ctx, CBMFileResult *result,
                                const cbm_file_info_t *file, const CBMCompilerFacts *facts) {
    if (pd_js_language(file->language) && file->rel_path)
        pd_js_bind_local_object_calls(ctx->gbuf, result, file->rel_path);
    pd_js_bind_const_arrow_calls(ctx->gbuf, result, file, facts);
    if (!ctx->mixed_declarations || !pd_js_language(file->language))
        return true;
    const char *module_qn = result->module_qn;
    const cbm_gbuf_node_t *module = module_qn ? cbm_gbuf_find_by_qn(ctx->gbuf, module_qn) : NULL;
    if (module && module->file_path &&
        cbm_language_for_filename(module->file_path) == CBM_LANG_GO) {
        /* A Go declaration can occupy the logical JS module QN. */
        char *qn = cbm_pipeline_fqn_file(ctx->project_name, file->rel_path);
        const cbm_gbuf_node_t *owner = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
        const char *file_qn = owner && owner->label && strcmp(owner->label, "File") == 0 &&
                                      owner->file_path &&
                                      strcmp(owner->file_path, file->rel_path) == 0
                                  ? cbm_arena_strdup(&result->arena, qn)
                                  : NULL;
        free(qn);
        if (!file_qn)
            return false;
        for (int i = 0; i < result->calls.count; i++) {
            CBMCall *call = &result->calls.items[i];
            if (call->enclosing_func_qn && strcmp(call->enclosing_func_qn, module_qn) == 0)
                call->enclosing_func_qn = file_qn;
        }
        for (int i = 0; i < result->resolved_calls.count; i++) {
            CBMResolvedCall *call = &result->resolved_calls.items[i];
            if (call->caller_qn && strcmp(call->caller_qn, module_qn) == 0)
                call->caller_qn = file_qn;
        }
    }
    int count = 0;
    for (int i = 0; i < result->defs.count; i++) {
        const CBMDefinition *def = &result->defs.items[i];
        if (pd_callable(def) && def->qualified_name &&
            cbm_pipeline_mixed_declaration(ctx->gbuf,
                                           cbm_gbuf_find_by_qn(ctx->gbuf, def->qualified_name)))
            count++;
    }
    if (!count)
        return true;

    pd_js_owner_t *owners = cbm_arena_alloc(&result->arena, (size_t)count * sizeof(*owners));
    int length = 0;
    char *source = owners ? read_file(file->path, &length, NULL, NULL) : NULL;
    char hash[65] = {0};
    if (source)
        cbm_sha256_hex(source, (size_t)length, hash);
    bool valid = source && strcmp(hash, result->raw_source_sha256) == 0;
    TSParser *parser = valid && !result->cached_tree ? ts_parser_new() : NULL;
    TSTree *parsed = parser && ts_parser_set_language(parser, cbm_ts_language(file->language))
                         ? cbm_parse_source(parser, source, (uint32_t)length, (TSParseOptions){0})
                         : NULL;
    const TSTree *tree = result->cached_tree ? result->cached_tree : parsed;
    valid = valid && tree;
    int used = 0;
    for (int i = 0; valid && i < result->defs.count; i++) {
        const CBMDefinition *def = &result->defs.items[i];
        if (!pd_callable(def) || !def->qualified_name ||
            !cbm_pipeline_mixed_declaration(ctx->gbuf,
                                            cbm_gbuf_find_by_qn(ctx->gbuf, def->qualified_name)))
            continue;
        const char *physical = cbm_compiler_js_declaration_qn(
            &result->arena, def->qualified_name, file->rel_path, def->label, hash,
            def->name_start_byte, def->name_end_byte, def->name_source_origin);
        TSNode callable = pd_js_callable(ts_tree_root_node(tree), def);
        if (!physical || ts_node_is_null(callable) ||
            !pd_alias_matches(cbm_gbuf_find_by_qn(ctx->gbuf, physical), def, file->rel_path, hash,
                              true)) {
            valid = false;
            break;
        }
        owners[used++] = (pd_js_owner_t){
            .logical = def->qualified_name,
            .physical = physical,
            .start = ts_node_start_byte(callable),
            .end = ts_node_end_byte(callable),
            .module_function = strcmp(ts_node_type(callable), "function_declaration") == 0 &&
                               ts_node_eq(ts_node_parent(callable), ts_tree_root_node(tree)),
        };
    }
    if (parser)
        ts_parser_delete(parser);
    if (parsed)
        ts_tree_delete(parsed);
    cbm_free(CBM_MEM_CLASS_EXTRACT, source);
    if (!valid)
        return false;

    for (int i = 0; i < result->calls.count; i++) {
        CBMCall *call = &result->calls.items[i];
        if (call->source_origin == CBM_SOURCE_ORIGIN_RAW)
            call->enclosing_func_qn =
                pd_js_site_owner(ctx->gbuf, owners, used, call->enclosing_func_qn, module_qn,
                                 call->site_start_byte, call->site_end_byte);
    }
    for (int i = 0; i < result->resolved_calls.count; i++) {
        CBMResolvedCall *call = &result->resolved_calls.items[i];
        if (call->source_origin != CBM_SOURCE_ORIGIN_RAW)
            continue;
        call->caller_qn = pd_js_site_owner(ctx->gbuf, owners, used, call->caller_qn, module_qn,
                                           call->site_start_byte, call->site_end_byte);
        if (call->kind != CBM_RESOLVED_INVOCATION || call->site_end_byte <= call->site_start_byte ||
            !call->callee_qn || !call->strategy || strcmp(call->strategy, "lsp_ts_local") != 0)
            continue;
        /* Native module lookup is sufficient only for one same-file declaration. */
        const pd_js_owner_t *target = NULL;
        for (int j = 0; j < used; j++) {
            if (strcmp(owners[j].logical, call->callee_qn) != 0)
                continue;
            if (target) {
                target = NULL;
                break;
            }
            target = &owners[j];
        }
        if (target && target->module_function) {
            call->reason = call->callee_qn;
            call->callee_qn = target->physical;
        }
    }
    return true;
}

bool cbm_pipeline_bind_go_declaration_owners(const cbm_pipeline_ctx_t *ctx, CBMFileResult *result,
                                             const char *rel) {
    if (!ctx || !ctx->gbuf || !ctx->project_name || !result || !rel || result->defs.count < 0 ||
        (result->defs.count && !result->defs.items) || result->env_accesses.count < 0 ||
        (result->env_accesses.count && !result->env_accesses.items) || result->channels.count < 0 ||
        (result->channels.count && !result->channels.items)) {
        return false;
    }
    if (!result->env_accesses.count && !result->channels.count)
        return true;
    pd_go_owners_t owners = {
        .gbuf = ctx->gbuf, .result = result, .rel = rel, .project = ctx->project_name};
    bool valid = pd_go_owner_mapping(&owners);
    for (int i = 0; valid && i < result->env_accesses.count; i++)
        valid = pd_go_bind_caller(&owners, &result->env_accesses.items[i].enclosing_func_qn, 0, 0,
                                  true);
    for (int i = 0; valid && i < result->channels.count; i++)
        valid =
            pd_go_bind_caller(&owners, &result->channels.items[i].enclosing_func_qn, 0, 0, true);
    cbm_ht_free(owners.map);
    return valid;
}

/* Create Channel nodes + EMITS / LISTENS_ON edges for one file's channels.
 * Mirrors the parallel path in cbm_build_registry_from_cache — keep in sync. */
/* Find the source node for a channel edge: enclosing function or file node. */
static const cbm_gbuf_node_t *find_channel_source(cbm_pipeline_ctx_t *ctx, const CBMChannel *ch,
                                                  const char *rel) {
    const cbm_gbuf_node_t *node = NULL;
    if (ch->enclosing_func_qn && ch->enclosing_func_qn[0]) {
        node = cbm_gbuf_find_by_qn(ctx->gbuf, ch->enclosing_func_qn);
    }
    if (!node) {
        char *file_qn = cbm_pipeline_fqn_file(ctx->project_name, rel);
        node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
        free(file_qn);
    }
    return node;
}

static void create_channel_edges_for_file(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                          const char *rel) {
    for (int j = 0; j < result->channels.count; j++) {
        const CBMChannel *ch = &result->channels.items[j];
        if (!ch->channel_name || !ch->channel_name[0]) {
            continue;
        }
        char channel_qn[CBM_SZ_512];
        snprintf(channel_qn, sizeof(channel_qn), "__channel__%s__%s",
                 ch->transport ? ch->transport : "unknown", ch->channel_name);
        char channel_props[CBM_SZ_512];
        snprintf(channel_props, sizeof(channel_props), "{\"transport\":\"%s\",\"name\":\"%s\"}",
                 ch->transport ? ch->transport : "unknown", ch->channel_name);
        int64_t channel_id = cbm_gbuf_upsert_node(ctx->gbuf, "Channel", ch->channel_name,
                                                  channel_qn, "", 0, 0, channel_props);

        const cbm_gbuf_node_t *src_node = find_channel_source(ctx, ch, rel);
        if (src_node && channel_id > 0) {
            const char *edge_type = ch->direction == CBM_CHANNEL_EMIT ? "EMITS" : "LISTENS_ON";
            char edge_props[CBM_SZ_128];
            snprintf(edge_props, sizeof(edge_props), "{\"transport\":\"%s\"}",
                     ch->transport ? ch->transport : "unknown");
            cbm_gbuf_insert_edge(ctx->gbuf, src_node->id, channel_id, edge_type, edge_props);
        }
    }
}

/* Create CONFIGURES edges for one file's env accesses.  extract_env_accesses.c
 * records every os.Getenv / process.env / Environment.GetEnvironmentVariable
 * style access into result->env_accesses.  We materialize one EnvVar node per
 * env key and link the enclosing function (or the file node) CONFIGURES-> it,
 * so environment-driven configuration is visible even when the accessor is a
 * stdlib symbol that never resolves to an in-graph callee. */
int cbm_pipeline_create_env_configures_for_file(cbm_pipeline_ctx_t *ctx,
                                                const CBMFileResult *result, const char *rel) {
    int count = 0;
    char *file_qn = NULL;
    const cbm_gbuf_node_t *file_node = NULL;
    for (int j = 0; j < result->env_accesses.count; j++) {
        const CBMEnvAccess *ea = &result->env_accesses.items[j];
        if (!ea->env_key || !ea->env_key[0]) {
            continue;
        }
        char env_qn[CBM_SZ_512];
        snprintf(env_qn, sizeof(env_qn), "__env__%s", ea->env_key);
        char env_props[CBM_SZ_512];
        snprintf(env_props, sizeof(env_props), "{\"env_key\":\"%s\"}", ea->env_key);
        int64_t env_id =
            cbm_gbuf_upsert_node(ctx->gbuf, "EnvVar", ea->env_key, env_qn, "", 0, 0, env_props);
        if (env_id <= 0) {
            continue;
        }
        const cbm_gbuf_node_t *src = NULL;
        if (ea->enclosing_func_qn && ea->enclosing_func_qn[0]) {
            src = cbm_gbuf_find_by_qn(ctx->gbuf, ea->enclosing_func_qn);
            /* A class-level env access in a directory-module language carries
             * the DIRECTORY module QN, which hits the shared Folder/Project
             * node — attribute to this file's File node instead (#787, #842).
             * An index file's access can carry a sibling's module QN (the
             * same-stem index.html's, or app.py's for index.html's `app`):
             * not its source either. */
            if (cbm_pipeline_node_is_dir_container(src) ||
                cbm_pipeline_node_is_foreign_module(src, rel)) {
                src = NULL;
            }
        }
        if (!src) {
            if (!file_qn) {
                file_qn = cbm_pipeline_fqn_file(ctx->project_name, rel);
                file_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
            }
            src = file_node;
        }
        if (src && src->id != env_id) {
            cbm_gbuf_insert_edge(ctx->gbuf, src->id, env_id, "CONFIGURES",
                                 "{\"strategy\":\"env_access\"}");
            count++;
        }
    }
    free(file_qn);
    return count;
}

/* Create IMPORTS edges for one file's imports, recording each JS/TS named
 * import's barrel request in `barrels` (nullable).  Mirrors the resolution
 * logic in pass_parallel.c register_and_link_def — keep the two in sync. */
static int create_import_edges_for_file(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                        const char *rel, CBMLanguage language,
                                        CBMHashTable *namespace_map,
                                        const cbm_scala_index_t *scala_index,
                                        CBMTsBarrels *barrels) {
    int count = 0;
    char *file_qn = cbm_pipeline_fqn_file(ctx->project_name, rel);
    const cbm_gbuf_node_t *source_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    if (!source_node) {
        free(file_qn);
        return 0;
    }
    if (result->defs.count > 0) {
        cbm_pipeline_add_file_doc(ctx->gbuf, source_node, result->module_doc);
    }
    if (language == CBM_LANG_PHP) {
        count = cbm_pipeline_php_create_import_edges(ctx, result, rel, file_qn, source_node,
                                                     namespace_map);
    } else {
        for (int j = 0; j < result->imports.count; j++) {
            const CBMImport *imp = &result->imports.items[j];
            if (!imp->module_path) {
                continue;
            }
            const cbm_gbuf_node_t *target = cbm_pipeline_resolve_import_node(
                ctx, rel, file_qn, language, imp, namespace_map, scala_index);
            if (target && target->id != source_node->id) {
                cbm_pipeline_insert_import_edge(ctx, rel, imp, source_node, target, barrels);
                count++;
            }
        }
    }
    free(file_qn);
    return count;
}

static bool objectscript_export_append_strings(CBMArena *arena, const char ***dst,
                                               const char *const *src) {
    if (!src) {
        return true;
    }
    int old_count = 0;
    int add_count = 0;
    while (*dst && (*dst)[old_count]) {
        old_count++;
    }
    while (src[add_count]) {
        add_count++;
    }
    const char **items = (const char **)cbm_arena_alloc(arena, (size_t)(old_count + add_count + 1) *
                                                                   sizeof(const char *));
    if (!items) {
        return false;
    }
    for (int i = 0; i < old_count; i++) {
        items[i] = (*dst)[i];
    }
    for (int i = 0; i < add_count; i++) {
        items[old_count + i] = src[i];
    }
    items[old_count + add_count] = NULL;
    *dst = items;
    return true;
}

#define OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, field, push_fn)                   \
    do {                                                                                    \
        int expected_count = (aggregate)->field.count + (part)->field.count;                \
        for (int item_i = 0; item_i < (part)->field.count; item_i++) {                      \
            push_fn(&(aggregate)->field, &(aggregate)->arena, (part)->field.items[item_i]); \
        }                                                                                   \
        if ((aggregate)->field.count != expected_count) {                                   \
            return false;                                                                   \
        }                                                                                   \
    } while (0)

static bool objectscript_export_append_primary_arrays(CBMFileResult *aggregate,
                                                      const CBMFileResult *part) {
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, defs, cbm_defs_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, calls, cbm_calls_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, imports, cbm_imports_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, usages, cbm_usages_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, throws, cbm_throws_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, rw, cbm_rw_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, type_refs, cbm_typerefs_push);
    return true;
}

static bool objectscript_export_append_secondary_arrays(CBMFileResult *aggregate,
                                                        const CBMFileResult *part) {
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, env_accesses, cbm_envaccess_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, type_assigns, cbm_typeassign_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, impl_traits, cbm_impltrait_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, resolved_calls, cbm_resolvedcall_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, string_refs, cbm_stringref_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, infra_bindings, cbm_infrabinding_push);
    OBJECTSCRIPT_EXPORT_APPEND_ARRAY(aggregate, part, channels, cbm_channels_push);
    return true;
}

/* Preserve every generated class's parse diagnostics. The generated UDL
 * snippets all map back to one physical Studio Export file, so their compact
 * range lists can be concatenated using the ordinary comma separator. */
/* Read the trailing ",+<N>" truncation marker off a range string. Returns the
 * number of dropped ranges the marker reports, or 0 when there is no marker,
 * and writes the length of the part before the marker to `body_len`. */
static int objectscript_export_split_range_marker(const char *ranges, size_t *body_len) {
    size_t len = ranges ? strlen(ranges) : 0;
    *body_len = len;
    if (len == 0) {
        return 0;
    }
    size_t i = len;
    while (i > 0 && isdigit((unsigned char)ranges[i - 1])) {
        i--;
    }
    if (i == len || i == 0 || ranges[i - 1] != '+') {
        return 0;
    }
    size_t marker = i - 1; /* index of '+' */
    if (marker > 0 && ranges[marker - 1] == ',') {
        marker--; /* drop the separator too */
    }
    *body_len = marker;
    return atoi(ranges + i);
}

/* Join one Studio Export part's ranges onto the aggregate.
 *
 * One export file can hold several <Class> elements, each parsed separately,
 * so their range strings get concatenated. A ",+<N>" truncation marker must
 * end up ONCE, at the very end: every reader stops at the first token that is
 * not a range, so a marker left in the middle would silently hide every range
 * after it. Strip the marker off both sides, join the plain ranges, then add
 * one marker back carrying the summed count. */
static bool objectscript_export_append_error_ranges(CBMFileResult *aggregate,
                                                    const CBMFileResult *part) {
    aggregate->parse_incomplete = aggregate->parse_incomplete || part->parse_incomplete;
    aggregate->parse_unusable = aggregate->parse_unusable || part->parse_unusable;
    aggregate->error_region_count += part->error_region_count;
    if (!part->error_ranges || !part->error_ranges[0]) {
        return true;
    }

    size_t agg_len = 0;
    size_t part_len = 0;
    int dropped = 0;
    const char *agg_body = aggregate->error_ranges;
    if (agg_body && agg_body[0]) {
        dropped += objectscript_export_split_range_marker(agg_body, &agg_len);
    } else {
        agg_body = NULL;
    }
    dropped += objectscript_export_split_range_marker(part->error_ranges, &part_len);

    const char *combined = NULL;
    if (agg_body && agg_len > 0 && part_len > 0) {
        combined = cbm_arena_sprintf(&aggregate->arena, "%.*s,%.*s", (int)agg_len, agg_body,
                                     (int)part_len, part->error_ranges);
    } else if (agg_body && agg_len > 0) {
        combined = cbm_arena_sprintf(&aggregate->arena, "%.*s", (int)agg_len, agg_body);
    } else if (part_len > 0) {
        combined = cbm_arena_sprintf(&aggregate->arena, "%.*s", (int)part_len, part->error_ranges);
    } else {
        combined = cbm_arena_strdup(&aggregate->arena, "");
    }
    if (!combined) {
        return false;
    }
    if (dropped > 0) {
        combined = cbm_arena_sprintf(&aggregate->arena, "%s%s+%d", combined, combined[0] ? "," : "",
                                     dropped);
        if (!combined) {
            return false;
        }
    }
    aggregate->error_ranges = combined;
    return true;
}

#if defined(CBM_COVERAGE_MARKER_TEST_API) && CBM_COVERAGE_MARKER_TEST_API
/* Test seam. This join only fires for a Studio Export file holding several
 * <Class> elements where a class overruns the 256-region cap — hard to reach
 * through the pipeline, easy to get wrong, and a wrong result hides ranges
 * without saying so. Expose the join so the marker rules can be pinned. */
bool cbm_pipeline_coverage_marker_test_join(CBMFileResult *aggregate, const CBMFileResult *part) {
    return objectscript_export_append_error_ranges(aggregate, part);
}
#endif

/* Studio Export files may contain multiple <Class> elements, while the
 * pipeline cache has one slot per physical file. Extract each generated UDL
 * class independently (preserving the upstream parser behavior), then compose
 * every extracted carrier into one result for the normal registry/call/usage/
 * semantic passes. */
static CBM_TLS cbm_objectscript_export_extractor_t objectscript_export_test_extractor;

void cbm_pipeline_set_objectscript_export_extractor_for_tests(
    cbm_objectscript_export_extractor_t extractor) {
    objectscript_export_test_extractor = extractor;
}

CBMFileResult *cbm_pipeline_extract_objectscript_export_with_timeout(
    const char *source, int source_len, const char *project_name, const char *rel_path,
    const CBMMacroTable *macro_table, const CBMReturnTypeTable *return_type_table,
    int64_t timeout_micros) {
    if (source && source_len == 0) {
        return cbm_extract_file_ex(source, 0, CBM_LANG_OBJECTSCRIPT_UDL, project_name, rel_path,
                                   timeout_micros, NULL, NULL, macro_table, return_type_table);
    }
    CBMArena export_arena;
    cbm_arena_init(&export_arena);
    int class_count = 0;
    char **udl_strings = cbm_iris_export_to_udl(&export_arena, source, source_len, &class_count);
    if (!udl_strings || class_count <= 0) {
        cbm_arena_destroy(&export_arena);
        return NULL;
    }

    CBMFileResult *aggregate = cbm_result_alloc();
    if (!aggregate) {
        cbm_arena_destroy(&export_arena);
        return NULL;
    }
    cbm_arena_init(&aggregate->arena);
    if (aggregate->arena.nblocks == 0) {
        cbm_free_result(aggregate);
        cbm_arena_destroy(&export_arena);
        return NULL;
    }
    aggregate->owned_results = cbm_calloc_array(CBM_MEM_CLASS_EXTRACT, (size_t)class_count,
                                                sizeof(*aggregate->owned_results));
    if (!aggregate->owned_results) {
        cbm_free_result(aggregate);
        cbm_arena_destroy(&export_arena);
        return NULL;
    }
    aggregate->cached_lang = CBM_LANG_OBJECTSCRIPT_UDL;
    cbm_sha256_hex(source, (size_t)source_len, aggregate->raw_source_sha256);

    cbm_objectscript_export_extractor_t extract = objectscript_export_test_extractor
                                                      ? objectscript_export_test_extractor
                                                      : cbm_extract_file_ex;
    for (int ci = 0; ci < class_count; ci++) {
        CBMFileResult *part = extract(udl_strings[ci], (int)strlen(udl_strings[ci]),
                                      CBM_LANG_OBJECTSCRIPT_UDL, project_name, rel_path,
                                      timeout_micros, NULL, NULL, macro_table, return_type_table);
        if (!part) {
            aggregate->parse_incomplete = true;
            continue;
        }

        /* Generated UDL offsets do not identify occurrences in the physical XML. */
        for (int i = 0; i < part->defs.count; i++) {
            part->defs.items[i].name_start_byte = part->defs.items[i].name_end_byte = 0;
            part->defs.items[i].name_source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
        }
        for (int i = 0; i < part->calls.count; i++) {
            part->calls.items[i].site_start_byte = part->calls.items[i].site_end_byte = 0;
            part->calls.items[i].source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
        }
        for (int i = 0; i < part->usages.count; i++) {
            part->usages.items[i].site_start_byte = part->usages.items[i].site_end_byte = 0;
            part->usages.items[i].source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
        }
        for (int i = 0; i < part->resolved_calls.count; i++) {
            part->resolved_calls.items[i].site_start_byte =
                part->resolved_calls.items[i].site_end_byte = 0;
            part->resolved_calls.items[i].source_origin = CBM_SOURCE_ORIGIN_PREPROCESSED;
        }

        /* The aggregate has no single parse tree. Later ObjectScript Export
         * passes consume extracted carriers, not a raw-XML tree. */
        cbm_free_tree(part);
        if (!objectscript_export_append_primary_arrays(aggregate, part) ||
            !objectscript_export_append_secondary_arrays(aggregate, part) ||
            !objectscript_export_append_strings(&aggregate->arena, &aggregate->exports,
                                                part->exports) ||
            !objectscript_export_append_strings(&aggregate->arena, &aggregate->constants,
                                                part->constants) ||
            !objectscript_export_append_strings(&aggregate->arena, &aggregate->global_vars,
                                                part->global_vars) ||
            !objectscript_export_append_strings(&aggregate->arena, &aggregate->macros,
                                                part->macros) ||
            !objectscript_export_append_error_ranges(aggregate, part)) {
            goto merge_failed;
        }

        if (!aggregate->module_qn) {
            aggregate->module_qn = part->module_qn;
        }
        if (!aggregate->namespace_name) {
            aggregate->namespace_name = part->namespace_name;
        }
        if (part->has_error) {
            aggregate->has_error = true;
            if (!aggregate->error_msg) {
                aggregate->error_msg = part->error_msg;
            }
        }
        aggregate->is_test_file = aggregate->is_test_file || part->is_test_file;
        aggregate->owned_results[aggregate->owned_result_count++] = part;
        continue;

    merge_failed:
        cbm_free_result(part);
        cbm_free_result(aggregate);
        cbm_arena_destroy(&export_arena);
        return NULL;
    }

    aggregate->imports_count = aggregate->imports.count;
    cbm_arena_destroy(&export_arena);
    return aggregate;
}

CBMFileResult *cbm_pipeline_extract_objectscript_export(
    const char *source, int source_len, const char *project_name, const char *rel_path,
    const CBMMacroTable *macro_table, const CBMReturnTypeTable *return_type_table) {
    return cbm_pipeline_extract_objectscript_export_with_timeout(
        source, source_len, project_name, rel_path, macro_table, return_type_table,
        CBM_EXTRACT_BUDGET);
}

#undef OBJECTSCRIPT_EXPORT_APPEND_ARRAY

static void pd_free_local_cache(CBMFileResult **cache, int count) {
    if (!cache) {
        return;
    }
    for (int i = 0; i < count; i++)
        cbm_free_result(cache[i]);
    cbm_free(CBM_MEM_CLASS_EXTRACT, cache);
}

static bool pd_extract_one(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *file,
                           CBMFileResult **out, int *errors) {
    *out = NULL;
    const char *path = file->path;
    const char *rel = file->rel_path;
    CBMLanguage lang = file->language;

    /* Crash-quarantine skip (Stage 3c): the supervisor's single-threaded
     * recovery re-run always lands on THIS sequential path (worker_count
     * forced to 1). This first sequential pass REPORTS a crasher as a
     * phase="crash" skip (surfacing it in skipped[]) and continues; later
     * sequential passes (calls/usages/semantic) re-extract on a cache miss
     * but hit the hard guard inside cbm_extract_file, so they no-op without
     * re-crashing and without duplicating the skip. No-op unless
     * CBM_INDEX_QUARANTINE_FILE is set. */
    if (cbm_index_is_quarantined(rel)) {
        cbm_pipeline_mark_unresolved_capture_failed(ctx->pipeline);
        const char *phase = cbm_index_quarantine_phase(rel);
        if (!phase) {
            phase = "crash";
        }
        const char *reason = (strcmp(phase, "hang") == 0)    ? "quarantined after hang"
                             : (strcmp(phase, "error") == 0) ? "quarantined after error"
                                                             : "quarantined after crash";
        cbm_pipeline_add_file_error(ctx->pipeline, rel, reason, phase);
        (*errors)++;
        return cbm_pipeline_test_extraction_ok(ctx, lang, NULL);
    }

    /* Read source file */
    int source_len = 0;
    long file_size = 0;
    cbm_read_status_t rst = CBM_READ_OK;
    char *source = read_file(path, &source_len, &file_size, &rst);
    if (!source) {
        cbm_pipeline_mark_unresolved_capture_failed(ctx->pipeline);
        (*errors)++;
        if (rst == CBM_READ_OVERSIZED) {
            /* Never a silent drop: record the oversized skip + WARN so the
             * file surfaces in the response/logfile with its sizes. */
            long cap = cbm_max_file_bytes();
            char reason[96];
            snprintf(reason, sizeof(reason), "oversized (%lld MB > %lld MB)",
                     (long long)(file_size / (CBM_SZ_1K * CBM_SZ_1K)),
                     (long long)(cap / (CBM_SZ_1K * CBM_SZ_1K)));
            cbm_pipeline_add_file_error(ctx->pipeline, rel, reason, "oversized");
            cbm_log_warn("index.file_oversized", "path", rel, "size_mb",
                         itoa_log((int)(file_size / (CBM_SZ_1K * CBM_SZ_1K))), "cap_mb",
                         itoa_log((int)(cap / (CBM_SZ_1K * CBM_SZ_1K))));
        } else if (rst == CBM_READ_OPEN_FAIL || rst == CBM_READ_OOM) {
            cbm_pipeline_add_file_error(ctx->pipeline, rel, "read failed", "read");
        }
        /* Proven empty files contain no invocation; other missing source
         * cannot certify an active configured-definition mapping. */
        return rst == CBM_READ_EMPTY || cbm_pipeline_test_extraction_ok(ctx, lang, NULL);
    }

    /* Studio Export XML is transformed to one cacheable aggregate so later
     * passes see the same calls/usages/semantic carriers as native UDL. */
    CBMIncludeScope include_scope = cbm_pipeline_include_scope(ctx);
    CBMFileResult *result =
        cbm_pipeline_test_force_extract_null(ctx, lang) ? NULL
        : lang == CBM_LANG_OBJECTSCRIPT_EXPORT
            ? cbm_pipeline_extract_objectscript_export(source, source_len, ctx->project_name, rel,
                                                       ctx->macro_table, NULL)
            : cbm_extract_file_ex_with_tests(
                  source, source_len, lang, ctx->project_name, rel, CBM_EXTRACT_BUDGET, NULL,
                  NULL /* no extra defines or include paths */, ctx->macro_table, NULL,
                  ctx->test_declarations, &include_scope);
    cbm_free(CBM_MEM_CLASS_EXTRACT, source);

    if (!cbm_pipeline_test_extraction_ok(ctx, lang, result)) {
        cbm_free_result(result);
        return false;
    }
    if (!result) {
        cbm_pipeline_mark_unresolved_capture_failed(ctx->pipeline);
        (*errors)++;
        cbm_pipeline_add_file_error(ctx->pipeline, rel, "extract failed", "extract");
        return true;
    }
    *out = result;
    return true;
}

static bool pd_checked_result(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *file,
                              CBMFileResult **out, int *errors) {
    const char *rel = file->rel_path;
    if (!pd_extract_one(ctx, file, out, errors)) {
        return false;
    }
    CBMFileResult *result = *out;
    if (!result) {
        return true;
    }
    if (result->has_test_definition_owners && result->lsp_skipped) {
        cbm_pipeline_test_owner_error(result);
        cbm_test_declarations_degrade(result);
    }
    if (!cbm_pipeline_test_result_ok(ctx, result)) {
        cbm_free_result(result);
        *out = NULL;
        return false;
    }
    /* Consume the previously-ignored has_error flag: a parse timeout /
     * parse failure / unsupported-grammar result carries no defs but must
     * still be reported (phase "extract", reason = the extractor's message).
     * The empty result flows through unchanged (the defs loop is a no-op). */
    if (result->has_error) {
        cbm_pipeline_add_file_error(ctx->pipeline, rel,
                                    result->error_msg ? result->error_msg : "extract failed",
                                    "extract");
        (*errors)++;
    } else if (result->parse_incomplete) {
        /* Best-effort parse-coverage signal (#963): indexed, but with
         * ERROR/MISSING regions — see pass_parallel.c (keep in sync). */
        cbm_pipeline_add_file_error(ctx->pipeline, rel,
                                    result->error_ranges ? result->error_ranges : "unknown",
                                    result->parse_unusable ? "parse_unusable" : "parse_partial");
    }
    if (result->test_declarations_degraded) {
        /* Keep the file diagnostic even if independent tests kept their roles. */
        cbm_pipeline_add_file_error(
            ctx->pipeline, rel,
            cbm_test_extract_status_message(result->test_declarations_degraded_status),
            "test_declarations");
    }

    return true;
}

static void pd_compact_result(CBMFileResult *result, CBMLanguage lang) {
    /* The cache lives through every later pass: hold the result as the
     * parallel extract does (pass_parallel.c), without its tree (the
     * cross-file LSP re-parses) and compacted. A PHP result keeps its
     * tree: the vendor-import check reads each call and usage site's
     * syntax from it (php_import_kind_at_site, pass_pkgmap.c), and this
     * route keeps no source to fall back on. */
    if (lang != CBM_LANG_PHP) {
        cbm_free_tree(result);
    }
    cbm_result_compact(result);
}

/* A name shared by several languages can select a grammar that rejects the
 * entire file. Parse these first, but register definitions in ledger order. */
static int pd_prefetch_probed(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int count,
                              CBMFileResult **cache, int *errors) {
    const cbm_userconfig_t *config = cbm_pipeline_frozen_config(ctx->pipeline);
    for (int i = 0; i < count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            return CBM_NOT_FOUND;
        }
        const char *rel = files[i].rel_path;
        const char *slash = strrchr(rel, '/');
        if (!cbm_language_probe_bytes_with(config, slash ? slash + SKIP_ONE : rel)) {
            continue;
        }
        if (!pd_checked_result(ctx, &files[i], &cache[i], errors) ||
            cbm_pipeline_frozen_abort_on_diagnostics(ctx->pipeline)) {
            return CBM_PIPELINE_ABORT_PRESERVE_DB;
        }
        if (cache[i]) {
            pd_compact_result(cache[i], files[i].language);
        }
    }
    return 0;
}

int cbm_pipeline_pass_definitions(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                  int file_count) {
    cbm_log_info("pass.start", "pass", "definitions", "files", itoa_log(file_count));

    /* Ensure extraction library is initialized */
    cbm_init();

    /* Defensive: a prior pipeline run may have left a thread-local parser whose
     * lexer holds pointers into a slab that has since been reclaimed. Drop it
     * here so the first cbm_extract_file below recreates a fresh parser. */
    cbm_destroy_thread_parser();

    int total_defs = 0;
    int total_calls = 0;
    int total_imports = 0;
    int errors = 0;

    /* Sequential pass must extract all defs (which create Module/Function/...
     * nodes) BEFORE resolving imports — otherwise a workspace import in the
     * first file processed can't find the target Module node, because the
     * target file's defs haven't been extracted yet. Result cache is
     * required for this two-phase ordering. */
    CBMFileResult **local_cache = ctx->result_cache;
    CBMFileResult **owned_cache = NULL;
    int failure = CBM_PIPELINE_ABORT_PRESERVE_DB;
    if (!local_cache) {
        local_cache = (CBMFileResult **)cbm_calloc(CBM_MEM_CLASS_EXTRACT,
                                                   (size_t)file_count * sizeof(CBMFileResult *));
        owned_cache = local_cache;
    }

    bool prefetch = local_cache && cbm_pipeline_frozen_has_file_list(ctx->pipeline);
    if (prefetch) {
        int rc = pd_prefetch_probed(ctx, files, file_count, local_cache, &errors);
        if (rc) {
            failure = rc;
            goto configured_failure;
        }
    }

    /* Phase 1: extract every file and create def-derived nodes (Modules,
     * Functions, ...) so any file's IMPORTS can resolve against the
     * complete in-memory graph in Phase 2. */
    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            failure = CBM_NOT_FOUND;
            goto configured_failure;
        }
        if (cbm_pipeline_frozen_abort_on_diagnostics(ctx->pipeline)) {
            goto configured_failure;
        }

        const char *rel = files[i].rel_path;
        CBMLanguage lang = files[i].language;
        CBMFileResult *result = prefetch ? local_cache[i] : NULL;
        bool cached = result != NULL;
        if (!cached && !pd_checked_result(ctx, &files[i], &result, &errors)) {
            goto configured_failure;
        }
        if (!result) {
            continue;
        }

        /* Create nodes for each definition. A Python file's module QN bounds
         * the registry's function-local detection to this file. */
        size_t symbol_prefix_len = cbm_pipeline_fqn_symbol_prefix_len(ctx->project_name, rel);
        for (int d = 0; d < result->defs.count; d++) {
            process_def(ctx, &result->defs.items[d], rel, lang, symbol_prefix_len, !local_cache,
                        result->raw_source_sha256);
            total_defs++;
        }

        /* Store calls for pass_calls (we save them in the extraction results
         * for now — a future optimization would batch these) */
        total_calls += result->calls.count;

        if (local_cache) {
            if (!cached) {
                pd_compact_result(result, lang);
            }
            local_cache[i] = result;
        } else {
            /* Cache unavailable: imports for this file can still only
             * resolve to defs already in the graph, but the file's
             * own defs are now persisted before the lookup. No namespace
             * map is available without the cache (single-file scope). */
            total_imports +=
                create_import_edges_for_file(ctx, result, rel, files[i].language, NULL, NULL, NULL);
            create_channel_edges_for_file(ctx, result, rel);
            cbm_pipeline_diagram_arrows(ctx, result);
            cbm_pipeline_create_env_configures_for_file(ctx, result, rel);
            cbm_free_result(result);
        }
    }
    if (cbm_pipeline_frozen_abort_on_diagnostics(ctx->pipeline)) {
        goto configured_failure;
    }
    cbm_work_arena_release(); /* the working arena compaction kept between files */

    CBMHashTable *namespace_map = NULL;
    cbm_scala_index_t *scala_index = NULL;
    if (local_cache) {
        /* Go owner links need the package clauses stored while building the import maps. */
        const char **namespaces =
            cbm_calloc(CBM_MEM_CLASS_OTHER, (size_t)file_count * sizeof(char *));
        if (namespaces) {
            for (int i = 0; i < file_count; i++) {
                namespaces[i] = local_cache[i] ? local_cache[i]->namespace_name : NULL;
            }
            cbm_pipeline_import_maps_build(ctx, files, file_count, namespaces, &namespace_map,
                                           &scala_index);
            cbm_free(CBM_MEM_CLASS_OTHER, namespaces);
        }
        /* freed with site_scope below, by the route that runs the resolvers */
        cbm_rust_scope_begin(ctx, files, file_count, local_cache);
        if (!namespace_map) {
            cbm_pipeline_import_maps_free(NULL, scala_index);
            cbm_log_error("pipeline.err", "phase", "namespace_map_build");
            goto configured_failure;
        }
        link_cached_def_parents(ctx, files, local_cache, file_count);
    }

    int decl_rc = cbm_pipeline_prepare_declarations(ctx, files, file_count, local_cache);
    if (decl_rc != 0) {
        cbm_pipeline_import_maps_free(namespace_map, scala_index);
        pd_free_local_cache(owned_cache, file_count);
        return decl_rc;
    }

    /* Phase 2: resolve imports and channel edges against the full graph. */
    if (local_cache) {
        /* JS/TS barrel requests, answered once every IMPORTS edge exists. */
        CBMTsBarrels *barrels = cbm_pxc_ts_barrels_new();
        for (int i = 0; i < file_count; i++) {
            if (cbm_pipeline_check_cancel(ctx)) {
                break;
            }
            CBMFileResult *result = local_cache[i];
            if (!result) {
                continue;
            }
            if (files[i].language == CBM_LANG_GO &&
                !cbm_pipeline_bind_go_declaration_owners(ctx, result, files[i].rel_path)) {
                cbm_pxc_ts_barrels_free(barrels);
                cbm_pipeline_import_maps_free(namespace_map, scala_index);
                cbm_pipeline_mark_unresolved_capture_failed(ctx->pipeline);
                goto configured_failure;
            }
            total_imports +=
                create_import_edges_for_file(ctx, result, files[i].rel_path, files[i].language,
                                             namespace_map, scala_index, barrels);
            cbm_pxc_ts_barrels_scope(barrels, files[i].rel_path, result->doc_scope);
            create_channel_edges_for_file(ctx, result, files[i].rel_path);
            cbm_pipeline_diagram_arrows(ctx, result);
            cbm_pipeline_create_env_configures_for_file(ctx, result, files[i].rel_path);
        }
        cbm_pipeline_label_cpp_namespace_functions(ctx, files, file_count, local_cache);
        /* The shared layer's scope (site_bind.h): every file is extracted and
         * its IMPORTS made; built once, before any resolver. The route that
         * runs the resolvers frees it. Mirrors pipeline.c's parallel route. */
        if (!ctx->site_scope) {
            struct timespec st;
            cbm_clock_gettime(CLOCK_MONOTONIC, &st);
            ctx->site_scope = cbm_pipeline_site_scope_build(ctx, files, file_count, local_cache,
                                                            NULL, 0, NULL, 0);
            if (ctx->site_scope) {
                struct timespec now;
                cbm_clock_gettime(CLOCK_MONOTONIC, &now);
                long ms = (long)((now.tv_sec - st.tv_sec) * CBM_MSEC_PER_SEC +
                                 (now.tv_nsec - st.tv_nsec) / CBM_NSEC_PER_MSEC);
                char ms_buf[CBM_SZ_32];
                snprintf(ms_buf, sizeof(ms_buf), "%ld", ms);
                cbm_log_info("pass.timing", "pass", "site_scope", "elapsed_ms", ms_buf);
            }
        }
        /* Publish instead of free — see the twin in pass_parallel.c (#1355).
         * Only the Scala index is pass-local. */
        cbm_pipeline_import_maps_free(NULL, scala_index);
        cbm_pipeline_namespace_map_free(cbm_pipeline_get_nsmap());
        cbm_pipeline_set_nsmap(namespace_map);
        /* Every IMPORTS edge exists: answer each barrel request once; the
         * later passes only read the answers. */
        cbm_pxc_ts_barrels_resolve(barrels, ctx);
        cbm_pxc_ts_barrels_publish(barrels);
        pd_free_local_cache(owned_cache, file_count);
    } else if (!ctx->site_scope) {
        /* No result cache (its allocation failed): no scope of the shared
         * layer either, so every site keeps main's answer, as for a language
         * without a row (never a wrong answer; the parallel route, which always
         * has its cache, answers). Logged so a run that degraded shows it. */
        cbm_log_warn("site_bind.scope_skipped", "reason", "no_result_cache", "effect",
                     "main_decides_every_site");
    }

    int swift_rc = cbm_registry_build_swift_owners(ctx->registry, ctx->gbuf, ctx->repo_path,
                                                   ctx->excluded_dirs, ctx->excluded_count);
    if (swift_rc != 0)
        return swift_rc;
    cbm_registry_build_vb_base_closures(ctx->registry, ctx->gbuf);

    cbm_log_info("pass.done", "pass", "definitions", "defs", itoa_log(total_defs), "calls",
                 itoa_log(total_calls), "imports", itoa_log(total_imports), "errors",
                 itoa_log(errors));
    return 0;

configured_failure:
    pd_free_local_cache(owned_cache, file_count);
    cbm_work_arena_release(); /* compaction keeps it between files: release on every exit */
    return failure;
}
