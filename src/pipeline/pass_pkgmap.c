/*
 * pass_pkgmap.c — Generic package/module manifest resolution.
 *
 * Scans discovered files for manifest files (package.json, go.mod, Cargo.toml,
 * pyproject.toml, composer.json, pubspec.yaml, pom.xml, build.gradle, mix.exs,
 * *.gemspec, Package.swift) and builds a hash table mapping bare package specifiers to resolved
 * module QNs. This enables IMPORTS edges for non-relative imports like
 * "@myorg/pkg", "github.com/foo/bar", "use my_crate::foo".
 *
 * Integration: called from parallel extract workers (per-worker local arrays)
 * and merged sequentially before registry build.
 */
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/include_path.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/rust_scope.h"
#include "discover/discover.h"
#include "cbm.h"
#include "helpers.h" /* cbm_fqn_module_source_lang */
#include "foundation/arena.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/dyn_array.h"
#include "foundation/hash_table.h"
#include "foundation/limits.h"
#include "foundation/log.h"
#include "foundation/mem.h"
#include "foundation/mem_core.h"
#include "foundation/platform.h"
#include "foundation/sha256.h"
#include "foundation/str_util.h"
#include "foundation/yaml.h"

#include <yyjson/yyjson.h>

#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool pkgmap_read_bytes(const char *root, const char *path, char *bytes, size_t size) {
    FILE *file = root ? cbm_fopen_indexed_source(root, path) : cbm_fopen(path, "rb");
    if (!file)
        return false;
    bool read_ok = fread(bytes, 1, size, file) == size && fgetc(file) == EOF && !ferror(file);
    return fclose(file) == 0 && read_ok;
}

static bool js_package_has_headroom(size_t bytes) {
    size_t budget = cbm_mem_budget();
    if (budget == 0)
        return true;
    size_t charged = cbm_mem_charged();
    return charged <= budget && bytes <= budget - charged;
}

static void *js_package_alloc(void *ctx, size_t size) {
    (void)ctx;
    return js_package_has_headroom(size) ? cbm_alloc(CBM_MEM_CLASS_EXTRACT, size) : NULL;
}

static void *js_package_realloc(void *ctx, void *ptr, size_t old_size, size_t size) {
    (void)ctx;
    if (size > old_size && !js_package_has_headroom(size))
        return NULL;
    return cbm_realloc(CBM_MEM_CLASS_EXTRACT, ptr, size);
}

static void js_package_free(void *ctx, void *ptr) {
    (void)ctx;
    cbm_free(CBM_MEM_CLASS_EXTRACT, ptr);
}

static int js_package_parse(char *source, size_t size, yyjson_read_flag flags, yyjson_doc **doc) {
    yyjson_alc allocator = {js_package_alloc, js_package_realloc, js_package_free, NULL};
    yyjson_read_err error;
    *doc = yyjson_read_opts(source, size, flags | YYJSON_READ_ALLOW_BOM, &allocator, &error);
    return !*doc && error.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION
               ? CBM_PIPELINE_ABORT_PRESERVE_DB
               : 0;
}

/* A successful read can still yield no document, for example for invalid JSON.
 * Keep the padded source alive until after the in-place document is freed. */
static int js_package_read(const char *root, const char *path, int64_t file_size,
                           const char *expected_sha, char **source, yyjson_doc **doc) {
    *source = NULL;
    *doc = NULL;
    if (file_size < 0 || file_size > cbm_max_file_bytes() ||
        (uint64_t)file_size > SIZE_MAX - YYJSON_PADDING_SIZE)
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    size_t size = (size_t)file_size;
    char *bytes = js_package_alloc(NULL, size + YYJSON_PADDING_SIZE);
    if (!bytes)
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    bool read_ok = pkgmap_read_bytes(root, path, bytes, size);
    if (read_ok && expected_sha) {
        char sha[CBM_SHA256_HEX_LEN + 1];
        cbm_sha256_hex(bytes, size, sha);
        read_ok = strcmp(sha, expected_sha) == 0;
    }
    int rc = CBM_PIPELINE_ABORT_PRESERVE_DB;
    if (read_ok) {
        memset(bytes + size, 0, YYJSON_PADDING_SIZE);
        rc = js_package_parse(bytes, size, YYJSON_READ_INSITU, doc);
    }
    if (rc || !*doc)
        cbm_free(CBM_MEM_CLASS_EXTRACT, bytes);
    else
        *source = bytes;
    return rc;
}

static CBMJSMode js_package_mode(yyjson_doc *doc) {
    yyjson_val *object = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(object))
        return CBM_JS_INVALID;
    CBMJSMode mode = CBM_JS_UNKNOWN;
    yyjson_obj_iter iter = yyjson_obj_iter_with(object);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&iter)) != NULL) {
        if (!yyjson_equals_str(key, "type"))
            continue;
        yyjson_val *type = yyjson_obj_iter_get_val(key);
        if (!yyjson_is_str(type))
            return CBM_JS_INVALID;
        /* Unknown strings leave the last recognized package type in effect. */
        if (yyjson_equals_str(type, "commonjs"))
            mode = CBM_JS_COMMONJS;
        else if (yyjson_equals_str(type, "module"))
            mode = CBM_JS_MODULE;
    }
    return mode;
}

/* ── Constants ─────────────────────────────────────────────────── */

enum {
    PKGMAP_INIT_CAP = 16,
    PKGMAP_PATH_BUF = 1024,
    PKGMAP_QN_BUF = CBM_SZ_4K + CBM_SZ_256,
    PKGMAP_LINE_BUF = 512,
    PKGMAP_HT_INIT = 64,
    PKGMAP_ITOA_BUF = 16,
    /* String lengths for manifest parsing (avoid magic numbers in memcmp) */
    TOML_NAME_LEN = 4,      /* strlen("name") */
    TOML_NAME_SP = 5,       /* strlen("name ") */
    TOML_NAME_EQ = 5,       /* strlen("name=") */
    XML_PARENT_OPEN = 8,    /* strlen("<parent>") */
    XML_PARENT_CLOSE = 9,   /* strlen("</parent>") */
    XML_GROUP_OPEN = 9,     /* strlen("<groupId>") */
    XML_ARTIFACT_OPEN = 12, /* strlen("<artifactId>") */
};

/* pkgmap.scan formats four counters in one call. */
static const char *pkgmap_itoa(int val) {
    enum { COUNTERS = 4 };
    static _Thread_local char bufs[COUNTERS][PKGMAP_ITOA_BUF];
    static _Thread_local unsigned next;
    char *buf = bufs[next++ % COUNTERS];
    snprintf(buf, PKGMAP_ITOA_BUF, "%d", val);
    return buf;
}

/* Check if src at position p starts with literal str of known length. */
static bool at_prefix(const char *p, const char *end, const char *prefix, int prefix_len) {
    return p + prefix_len <= end && memcmp(p, prefix, (size_t)prefix_len) == 0;
}

/* ── Per-worker collection ─────────────────────────────────────── */

void cbm_pkg_entries_init(cbm_pkg_entries_t *e) {
    *e = (cbm_pkg_entries_t){0};
}

static bool pkg_entries_grow(cbm_pkg_entries_t *e) {
    size_t cap = e->cap == 0 ? PKGMAP_INIT_CAP : (size_t)e->cap * PAIR_LEN;
    if (cap > INT_MAX || cap > SIZE_MAX / sizeof(*e->items))
        return false;
    cbm_pkg_entry_t *items = cbm_realloc(CBM_MEM_CLASS_DYN_ARRAY, e->items, cap * sizeof(*items));
    if (!items)
        return false;
    e->items = items;
    e->cap = (int)cap;
    return true;
}

static bool pkg_entries_push(cbm_pkg_entries_t *e, char *pkg_name, char *entry_rel) {
    if (e->failed || (e->count >= e->cap && !pkg_entries_grow(e))) {
        e->failed = true;
        cbm_free(CBM_MEM_CLASS_OTHER, pkg_name);
        cbm_free(CBM_MEM_CLASS_OTHER, entry_rel);
        return false;
    }
    e->items[e->count].pkg_name = pkg_name;
    e->items[e->count].entry_rel = entry_rel;
    e->items[e->count].manifest_rel = NULL;
    e->items[e->count].source_rel = NULL;
    e->items[e->count].source_seq = 0;
    e->items[e->count].npm_dependency = false;
    e->count++;
    return true;
}

static bool pkg_entries_push_mapping(cbm_pkg_entries_t *e, char *pkg_name, char *entry_rel) {
    if (!pkg_name || !entry_rel)
        e->failed = true;
    return pkg_entries_push(e, pkg_name, entry_rel);
}

/* A registry dependency a package.json declares, recorded by name only:
 * entry_rel stays NULL, so it never becomes an import target. */
static bool pkg_entries_push_npm_dependency(cbm_pkg_entries_t *e, const char *name) {
    char *owned_name = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, name);
    if (!owned_name || !pkg_entries_push(e, owned_name, NULL))
        return false;
    e->items[e->count - SKIP_ONE].npm_dependency = true;
    return true;
}

static void pkg_entries_remove_since(cbm_pkg_entries_t *e, int before) {
    for (int i = before; i < e->count; i++) {
        cbm_free(CBM_MEM_CLASS_OTHER, e->items[i].pkg_name);
        cbm_free(CBM_MEM_CLASS_OTHER, e->items[i].entry_rel);
        cbm_free(CBM_MEM_CLASS_OTHER, e->items[i].manifest_rel);
        cbm_free(CBM_MEM_CLASS_OTHER, e->items[i].source_rel);
    }
    e->count = before;
}

void cbm_pkg_entries_free(cbm_pkg_entries_t *e) {
    pkg_entries_remove_since(e, 0);
    cbm_free(CBM_MEM_CLASS_DYN_ARRAY, e->items);
    cbm_pkg_entries_init(e);
}

/* ── Helpers ───────────────────────────────────────────────────── */

static char *format_import_key(char *local, size_t capacity, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Get the basename from a relative path. Returns pointer into rel_path. */
static const char *path_basename(const char *rel_path) {
    const char *last = strrchr(rel_path, '/');
    return last ? last + SKIP_ONE : rel_path;
}

static char *pkgmap_strndup(const char *start, size_t len) {
    const char *nul = memchr(start, '\0', len);
    if (nul)
        len = (size_t)(nul - start);
    char *copy = cbm_alloc(CBM_MEM_CLASS_OTHER, len + SKIP_ONE);
    if (copy) {
        memcpy(copy, start, len);
        copy[len] = '\0';
    }
    return copy;
}

/* Get the directory part of a relative path (without trailing slash).
 * Returns heap-allocated string. For "foo.json" returns "". */
static char *path_dirname(const char *rel_path) {
    const char *last = strrchr(rel_path, '/');
    return pkgmap_strndup(rel_path, last ? (size_t)(last - rel_path) : 0);
}

/* Strip file extension from a path. Returns heap-allocated string.
 * "src/index.ts" → "src/index", "lib/main" → "lib/main" */
static char *strip_extension(const char *path) {
    size_t len = strlen(path);
    for (size_t i = len; i > 0; i--) {
        if (path[i - SKIP_ONE] == '.') {
            return pkgmap_strndup(path, i - SKIP_ONE);
        }
        if (path[i - SKIP_ONE] == '/') {
            break;
        }
    }
    return cbm_mem_strdup(CBM_MEM_CLASS_OTHER, path);
}

/* Check if a string ends with a suffix. */
static bool ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    if (suflen > slen) {
        return false;
    }
    return strcmp(s + slen - suflen, suffix) == 0;
}

/* Find a line starting with a prefix in source. Returns pointer to first char
 * after prefix, or NULL. Handles leading whitespace. */
static const char *find_line_value(const char *src, int src_len, const char *prefix) {
    size_t plen = strlen(prefix);
    const char *p = src;
    const char *end = src + src_len;
    while (p < end) {
        /* Skip leading whitespace */
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (p + plen <= end && memcmp(p, prefix, plen) == 0) {
            return p + plen;
        }
        /* Skip to next line */
        while (p < end && *p != '\n') {
            p++;
        }
        if (p < end) {
            p++; /* skip \n */
        }
    }
    return NULL;
}

/* Extract a quoted string value, distinguishing absent fields from failures. */
static char *extract_quoted(const char *p, const char *end, cbm_pkg_entries_t *entries) {
    /* Skip whitespace and = sign */
    while (p < end && (*p == ' ' || *p == '\t' || *p == '=')) {
        p++;
    }
    if (p >= end) {
        return NULL;
    }
    char quote = *p;
    if (quote != '"' && quote != '\'') {
        return NULL;
    }
    p++;
    const char *start = p;
    while (p < end && *p != quote && *p != '\n') {
        p++;
    }
    if (p >= end || *p != quote) {
        return NULL;
    }
    char *value = pkgmap_strndup(start, (size_t)(p - start));
    if (!value)
        entries->failed = true;
    return value;
}

/* ── Language-specific manifest parsers ────────────────────────── */

/* Resolve JS/TS entry point from exports["."] object. */
static const char *resolve_exports_dot(yyjson_val *dot) {
    if (yyjson_is_str(dot)) {
        return yyjson_get_str(dot);
    }
    if (!yyjson_is_obj(dot)) {
        return NULL;
    }
    static const char *keys[] = {"import", "default", "require"};
    for (int i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
        yyjson_val *v = yyjson_obj_get(dot, keys[i]);
        if (yyjson_is_str(v)) {
            return yyjson_get_str(v);
        }
    }
    return NULL;
}

/* Resolve JS/TS entry point from package.json root. */
static const char *resolve_pkg_entry(yyjson_val *root) {
    yyjson_val *exports = yyjson_obj_get(root, "exports");
    if (yyjson_is_obj(exports)) {
        const char *e = resolve_exports_dot(yyjson_obj_get(exports, "."));
        if (e) {
            return e;
        }
    }
    static const char *fallback_keys[] = {"main", "module"};
    for (int i = 0; i < (int)(sizeof(fallback_keys) / sizeof(fallback_keys[0])); i++) {
        yyjson_val *v = yyjson_obj_get(root, fallback_keys[i]);
        if (yyjson_is_str(v)) {
            return yyjson_get_str(v);
        }
    }
    return "src/index.ts"; /* last resort default */
}

/* A dependency version that points into the tree (`workspace:*`,
 * `file:../x`, `link:`, `portal:`) names a local package, not a registry one. */
static bool npm_version_is_local(const char *version) {
    static const char *const local[] = {"workspace:", "file:", "link:", "portal:"};
    for (size_t i = 0; i < sizeof(local) / sizeof(local[0]); i++) {
        if (strncmp(version, local[i], strlen(local[i])) == 0) {
            return true;
        }
    }
    return false;
}

/* The registry dependencies of one package.json: every section a module
 * import can resolve from. */
static bool push_npm_dependencies(yyjson_val *root, cbm_pkg_entries_t *entries) {
    static const char *const sections[] = {"dependencies", "devDependencies", "peerDependencies",
                                           "optionalDependencies"};
    for (size_t s = 0; s < sizeof(sections) / sizeof(sections[0]); s++) {
        yyjson_val *deps = yyjson_obj_get(root, sections[s]);
        if (!yyjson_is_obj(deps)) {
            continue;
        }
        size_t idx;
        size_t max;
        yyjson_val *key;
        yyjson_val *val;
        yyjson_obj_foreach(deps, idx, max, key, val) {
            const char *name = yyjson_get_str(key);
            const char *version = yyjson_get_str(val);
            if (name && name[0] && version && !npm_version_is_local(version) &&
                !pkg_entries_push_npm_dependency(entries, name)) {
                return false;
            }
        }
    }
    return true;
}

static bool push_js_package_entry(const char *rel_path, const char *name, const char *entry,
                                  cbm_pkg_entries_t *entries) {
    if (entry[0] == '.' && entry[SKIP_ONE] == '/')
        entry += PAIR_LEN;
    const char *basename = path_basename(rel_path);
    size_t dir_len = (size_t)(basename - rel_path);
    size_t entry_len = strlen(entry);
    char path[CBM_SZ_4K];
    /* No discovered source can have an entry path beyond this limit. */
    if (dir_len >= sizeof(path) || entry_len >= sizeof(path) - dir_len)
        return true;
    memcpy(path, rel_path, dir_len);
    memcpy(path + dir_len, entry, entry_len + 1);
    char *resolved = strip_extension(path);
    if (!resolved)
        return false;
    char *owned_name = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, name);
    return pkg_entries_push_mapping(entries, owned_name, resolved);
}

/* JS/TS: package.json — name + entry point resolution, and the names of its
 * registry dependencies (a manifest without a name still declares those). */
static bool parse_package_json(yyjson_val *root, const char *rel_path, cbm_pkg_entries_t *entries) {
    if (!yyjson_is_obj(root)) {
        return true;
    }

    yyjson_val *name_val = yyjson_obj_get(root, "name");
    const char *name = yyjson_is_str(name_val) ? yyjson_get_str(name_val) : NULL;
    const char *entry = name && name[0] ? resolve_pkg_entry(root) : NULL;
    if (entry && entry[0] && !push_js_package_entry(rel_path, name, entry, entries))
        return false;
    return push_npm_dependencies(root, entries);
}

/* Go: go.mod — module directive */
static void parse_go_mod(const char *source, int source_len, const char *rel_path,
                         cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    const char *val = find_line_value(source, source_len, "module ");
    if (!val) {
        return;
    }
    /* Extract module path (rest of line, trimmed) */
    while (val < end && (*val == ' ' || *val == '\t')) {
        val++;
    }
    const char *start = val;
    while (val < end && *val != '\n' && *val != '\r' && *val != ' ') {
        val++;
    }
    if (val <= start) {
        return;
    }
    char *module_path = pkgmap_strndup(start, (size_t)(val - start));
    char *dir = path_dirname(rel_path);

    /* The module path maps to the directory containing go.mod.
     * For "." dir, use empty string. */
    pkg_entries_push_mapping(entries, module_path, dir);
}

/* Extract "name" value from a TOML section. Scans from section_start until
 * the next [...] header or EOF. Returns heap string or NULL. */
static char *toml_extract_name(const char *section_start, const char *end,
                               cbm_pkg_entries_t *entries) {
    const char *p = section_start;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (p < end && *p == '[') {
            break;
        }
        if (at_prefix(p, end, "name ", TOML_NAME_SP)) {
            return extract_quoted(p + TOML_NAME_SP, end, entries);
        }
        if (at_prefix(p, end, "name=", TOML_NAME_EQ)) {
            return extract_quoted(p + TOML_NAME_EQ, end, entries);
        }
        while (p < end && *p != '\n') {
            p++;
        }
        if (p < end) {
            p++;
        }
    }
    return NULL;
}

/* Build entry path: dir/suffix or just suffix if dir is empty. */
static char *build_entry_path(const char *rel_path, const char *suffix) {
    const char *slash = strrchr(rel_path, '/');
    size_t prefix = slash && slash > rel_path ? (size_t)(slash - rel_path) + SKIP_ONE : 0;
    size_t bytes = strlen(suffix) + SKIP_ONE;
    if (prefix > SIZE_MAX - bytes) {
        return NULL;
    }
    char *path = cbm_alloc(CBM_MEM_CLASS_OTHER, prefix + bytes);
    if (path) {
        memcpy(path, rel_path, prefix);
        memcpy(path + prefix, suffix, bytes);
    }
    return path;
}

/* Rust: Cargo.toml — [package] name */
static void parse_cargo_toml(const char *source, int source_len, const char *rel_path,
                             cbm_pkg_entries_t *entries) {
    const char *section = find_line_value(source, source_len, "[package]");
    if (!section) {
        return;
    }
    char *name = toml_extract_name(section, source + source_len, entries);
    if (!name) {
        return;
    }
    char *entry = build_entry_path(rel_path, "src/lib");
    pkg_entries_push_mapping(entries, name, entry);
}

/* Python: pyproject.toml — [project] name */
/* Normalize Python package name: hyphens → underscores (PEP 503). */
static void py_normalize_name(char *name) {
    for (char *c = name; *c; c++) {
        if (*c == '-') {
            *c = '_';
        }
    }
}

static void parse_pyproject_toml(const char *source, int source_len, const char *rel_path,
                                 cbm_pkg_entries_t *entries) {
    const char *section = find_line_value(source, source_len, "[project]");
    if (!section) {
        return;
    }
    char *name = toml_extract_name(section, source + source_len, entries);
    if (!name) {
        return;
    }
    py_normalize_name(name);

    /* Register src/<name>/__init__ as primary entry */
    char local[PKGMAP_PATH_BUF];
    char *suffix = format_import_key(local, sizeof(local), "src/%s/__init__", name);
    if (!suffix) {
        entries->failed = true;
        cbm_free(CBM_MEM_CLASS_OTHER, name);
        return;
    }
    if (pkg_entries_push_mapping(entries, name, build_entry_path(rel_path, suffix))) {
        /* Also register <name>/__init__ as alternative (no src/ prefix). */
        char *name_copy = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, name);
        char *entry = build_entry_path(rel_path, suffix + strlen("src/"));
        pkg_entries_push_mapping(entries, name_copy, entry);
    }

    cbm_free(CBM_MEM_CLASS_OTHER, suffix == local ? NULL : suffix);
}

/* Extract PSR-4 entries from one composer.json autoload section ("autoload"
 * or "autoload-dev": composer registers both, so test namespaces such as
 * Tests\ map to their directory as well). */
static void extract_psr4(yyjson_val *root, const char *section, const char *rel_path,
                         cbm_pkg_entries_t *entries) {
    yyjson_val *autoload = yyjson_obj_get(root, section);
    if (!yyjson_is_obj(autoload)) {
        return;
    }
    yyjson_val *psr4 = yyjson_obj_get(autoload, "psr-4");
    if (!yyjson_is_obj(psr4)) {
        return;
    }
    yyjson_val *key = NULL;
    yyjson_obj_iter iter = yyjson_obj_iter_with(psr4);
    while (!entries->failed && (key = yyjson_obj_iter_next(&iter)) != NULL) {
        yyjson_val *val = yyjson_obj_iter_get_val(key);
        if (!yyjson_is_str(key) || !yyjson_is_str(val)) {
            continue;
        }
        const char *ns_prefix = yyjson_get_str(key);
        const char *ns_dir = yyjson_get_str(val);
        while (ns_dir[0] == '.' && ns_dir[SKIP_ONE] == '/') {
            ns_dir += PAIR_LEN; /* "./src/" names src/ */
        }
        if (strcmp(ns_dir, ".") == 0) {
            ns_dir = ""; /* "." names the manifest's own directory */
        }
        char *ns_entry = build_entry_path(rel_path, ns_dir);
        if (!ns_entry) {
            entries->failed = true;
            return;
        }
        size_t nelen = strlen(ns_entry);
        if (nelen > 0 && ns_entry[nelen - SKIP_ONE] == '/') {
            ns_entry[nelen - SKIP_ONE] = '\0';
        }
        char *owned_prefix = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, ns_prefix);
        pkg_entries_push_mapping(entries, owned_prefix, ns_entry);
    }
}

/* PHP: composer.json — name + PSR-4 autoload */
static void parse_composer_json(const char *source, int source_len, const char *rel_path,
                                cbm_pkg_entries_t *entries) {
    yyjson_read_err error;
    yyjson_doc *doc = yyjson_read_opts((char *)source, (size_t)source_len, 0, NULL, &error);
    if (!doc) {
        if (error.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION)
            entries->failed = true;
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    /* Register package name → directory */
    yyjson_val *name_val = yyjson_obj_get(root, "name");
    if (yyjson_is_str(name_val)) {
        const char *name = yyjson_get_str(name_val);
        if (name && name[0] != '\0') {
            char *owned_name = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, name);
            pkg_entries_push_mapping(entries, owned_name, path_dirname(rel_path));
        }
    }

    extract_psr4(root, "autoload", rel_path, entries);
    extract_psr4(root, "autoload-dev", rel_path, entries);

    yyjson_doc_free(doc);
}

/* Dart: pubspec.yaml — name */
static void parse_pubspec_yaml(const char *source, int source_len, const char *rel_path,
                               cbm_pkg_entries_t *entries) {
    cbm_yaml_node_t *root = cbm_yaml_parse(source, source_len);
    if (!root) {
        entries->failed = true;
        return;
    }
    const char *name = cbm_yaml_get_str(root, "name");
    if (name && name[0] != '\0') {
        char *owned_name = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, name);
        pkg_entries_push_mapping(entries, owned_name, build_entry_path(rel_path, "lib"));
    }
    cbm_yaml_free(root);
}

/* Extract text content of an XML tag at position p. Returns heap string or NULL.
 * p must point to the char after the opening tag's '>'. */
static char *xml_tag_content(const char *p, const char *end, cbm_pkg_entries_t *entries) {
    const char *s = p;
    while (p < end && *p != '<') {
        p++;
    }
    if (p <= s) {
        return NULL;
    }
    char *value = pkgmap_strndup(s, (size_t)(p - s));
    if (!value)
        entries->failed = true;
    return value;
}

/* Java: pom.xml — <groupId> + <artifactId> */
/* Scan pom.xml for a top-level XML tag (outside <parent>). Returns heap string or NULL. */
static char *pom_find_tag(const char *source, const char *end, const char *tag, int tag_len,
                          cbm_pkg_entries_t *entries) {
    const char *p = source;
    bool in_parent = false;
    while (p < end) {
        if (at_prefix(p, end, "<parent>", XML_PARENT_OPEN)) {
            in_parent = true;
        }
        if (at_prefix(p, end, "</parent>", XML_PARENT_CLOSE)) {
            in_parent = false;
        }
        if (!in_parent && at_prefix(p, end, tag, tag_len)) {
            return xml_tag_content(p + tag_len, end, entries);
        }
        p++;
    }
    return NULL;
}

static void parse_pom_xml(const char *source, int source_len, const char *rel_path,
                          cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    char *group_id = pom_find_tag(source, end, "<groupId>", XML_GROUP_OPEN, entries);
    char *artifact_id = pom_find_tag(source, end, "<artifactId>", XML_ARTIFACT_OPEN, entries);

    if (group_id && artifact_id) {
        /* Map: "com.myorg.myapp" → src/main/java directory */
        char local[PKGMAP_PATH_BUF];
        char *pkg_name = format_import_key(local, sizeof(local), "%s.%s", group_id, artifact_id);
        char *name = pkg_name ? cbm_mem_strdup(CBM_MEM_CLASS_OTHER, pkg_name) : NULL;
        cbm_free(CBM_MEM_CLASS_OTHER, pkg_name == local ? NULL : pkg_name);
        if (pkg_entries_push_mapping(entries, name, build_entry_path(rel_path, "src/main/java"))) {
            /* Also register just the groupId for package-level imports. */
            char *group = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, group_id);
            pkg_entries_push_mapping(entries, group, build_entry_path(rel_path, "src/main/java"));
        }
    }

    cbm_free(CBM_MEM_CLASS_OTHER, group_id);
    cbm_free(CBM_MEM_CLASS_OTHER, artifact_id);
}

/* Gradle: build.gradle / build.gradle.kts — group = '...' */
static void parse_build_gradle(const char *source, int source_len, const char *rel_path,
                               cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    /* Look for group = '...' or group '...' or group = "..." */
    const char *val = find_line_value(source, source_len, "group");
    if (!val) {
        return;
    }
    char *group = extract_quoted(val, end, entries);
    if (!group) {
        return;
    }
    pkg_entries_push_mapping(entries, group, build_entry_path(rel_path, "src/main/java"));
}

static void push_lib_entry(cbm_pkg_entries_t *entries, const char *rel_path, char *name) {
    if (!name) {
        entries->failed = true;
        return;
    }
    char local[PKGMAP_PATH_BUF];
    char *suffix = format_import_key(local, sizeof(local), "lib/%s", name);
    if (!suffix) {
        entries->failed = true;
        cbm_free(CBM_MEM_CLASS_OTHER, name);
        return;
    }
    pkg_entries_push_mapping(entries, name, build_entry_path(rel_path, suffix));
    cbm_free(CBM_MEM_CLASS_OTHER, suffix == local ? NULL : suffix);
}

/* Elixir: mix.exs — app: :name */
static void parse_mix_exs(const char *source, int source_len, const char *rel_path,
                          cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    /* Look for app: :app_name */
    const char *val = find_line_value(source, source_len, "app:");
    if (!val) {
        return;
    }
    while (val < end && (*val == ' ' || *val == '\t')) {
        val++;
    }
    if (val >= end || *val != ':') {
        return;
    }
    val++; /* skip : */
    const char *start = val;
    while (val < end && *val != ',' && *val != '\n' && *val != ' ' && *val != ')') {
        val++;
    }
    if (val <= start) {
        return;
    }
    push_lib_entry(entries, rel_path, pkgmap_strndup(start, (size_t)(val - start)));
}

/* Ruby: *.gemspec — spec.name = '...' */
static void parse_gemspec(const char *source, int source_len, const char *rel_path,
                          cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    /* Try spec.name, s.name, gem.name patterns */
    static const char *patterns[] = {".name", NULL};
    for (int i = 0; patterns[i]; i++) {
        const char *p = source;
        while (p < end) {
            const char *found = strstr(p, patterns[i]);
            if (!found || found >= end) {
                break;
            }
            char *name = extract_quoted(found + strlen(patterns[i]), end, entries);
            if (name) {
                push_lib_entry(entries, rel_path, name);
                return;
            }
            if (entries->failed)
                return;
            p = found + SKIP_ONE;
        }
    }
}

/* Swift: Package.swift — SwiftPM manifest.
 *
 * Package.swift is executable Swift, not declarative, so this is a
 * hand-rolled literal pattern-extractor (same spirit as parse_cargo_toml),
 * not a Swift evaluator: it locates `.target(...)` call expressions via a
 * comment/string-aware token scan and pulls only their quoted-string-literal
 * `name:` / `path:` arguments. Anything computed or concatenated is
 * skipped, not guessed — fail-closed, like every other parser here.
 *
 * Only a manifest's OWN `.target(...)` declarations self-register — never
 * `.library(...)` products (a product name is not generally an importable
 * module: SwiftPM lets it alias multiple targets, or none sharing its
 * name), and never `.package(url:)` / `.package(path:)` dependencies or
 * target-to-target dependency references. A dependency resolves because
 * the DEPENDENCY's own Package.swift registers itself when the repo-wide
 * manifest walk (cbm_pkgmap_scan_repo) reaches it, exactly like a JS
 * workspace sibling's package.json (see repro_issue408.c).
 *
 * Deliberately out of scope (matches the item-1 authorization): evaluating
 * `#if`/`#endif` conditional-compilation blocks. A `.target(...)` inside
 * one is scanned like any other — teaching the extractor which platform
 * conditions are "active" would need a Swift semantic tier, which this PR
 * was explicitly asked not to add. */

/* One step of comment/string-aware scanning, shared by swift_find_code_token
 * and swift_match_paren below. If `*pp` sits inside, or is entering, a `//`
 * line comment, a nesting-aware slash-star block comment (continued across
 * calls via `*block_depth`), or a "..." string literal (escape aware,
 * tracked via `*in_str`), advances `*pp` past that one step and returns
 * true. Otherwise leaves `*pp` untouched and returns false, so the caller
 * handles the "real code" character itself (paren tracking, needle
 * matching, ...). */
static bool swift_skip_comment_or_string(const char **pp, const char *end, int *block_depth,
                                         bool *in_str) {
    const char *p = *pp;
    if (*block_depth > 0) {
        if (p + SKIP_ONE < end && p[0] == '/' && p[SKIP_ONE] == '*') {
            (*block_depth)++;
            *pp = p + PAIR_LEN;
        } else if (p + SKIP_ONE < end && p[0] == '*' && p[SKIP_ONE] == '/') {
            (*block_depth)--;
            *pp = p + PAIR_LEN;
        } else {
            *pp = p + SKIP_ONE;
        }
        return true;
    }
    if (*in_str) {
        if (*p == '\\' && p + SKIP_ONE < end) {
            *pp = p + PAIR_LEN;
        } else {
            if (*p == '"') {
                *in_str = false;
            }
            *pp = p + SKIP_ONE;
        }
        return true;
    }
    if (p + SKIP_ONE < end && p[0] == '/' && p[SKIP_ONE] == '/') {
        while (p < end && *p != '\n') {
            p++;
        }
        *pp = p;
        return true;
    }
    if (p + SKIP_ONE < end && p[0] == '/' && p[SKIP_ONE] == '*') {
        *block_depth = SKIP_ONE;
        *pp = p + PAIR_LEN;
        return true;
    }
    if (*p == '"') {
        *in_str = true;
        *pp = p + SKIP_ONE;
        return true;
    }
    return false;
}

/* Scans [start, end) for the next occurrence of `needle` that is not inside
 * a `//` line comment, a nesting-aware slash-star block comment, or a "..."
 * string literal (backslash-escapes honored). This is the single source of
 * truth for "real code" scanning below — a `.target(`, `name:`, or `path:`
 * spelled inside a comment or a string constant must never be mistaken for
 * a live declaration. Returns a pointer to the match, or NULL. */
static const char *swift_find_code_token(const char *start, const char *end, const char *needle) {
    size_t nlen = strlen(needle);
    int block_depth = 0;
    bool in_str = false;
    const char *p = start;
    while (p < end) {
        if (swift_skip_comment_or_string(&p, end, &block_depth, &in_str)) {
            continue;
        }
        if ((size_t)(end - p) >= nlen && memcmp(p, needle, nlen) == 0) {
            return p;
        }
        p++;
    }
    return NULL;
}

/* Find the matching ')' for the '(' at `open`, scanning forward to `end`.
 * Delegates comment/string spans to swift_skip_comment_or_string — matching
 * swift_find_code_token — so a ')', '(', or comment delimiter inside a
 * quoted argument value or a comment never perturbs the depth count.
 * Returns NULL for an unbalanced/unterminated call — the caller treats
 * that span as unparseable and skips it (fail-closed). */
static const char *swift_match_paren(const char *open, const char *end) {
    int depth = 0;
    int block_depth = 0;
    bool in_str = false;
    const char *p = open;
    while (p < end) {
        if (swift_skip_comment_or_string(&p, end, &block_depth, &in_str)) {
            continue;
        }
        if (*p == '(') {
            depth++;
        } else if (*p == ')') {
            depth--;
            if (depth == 0) {
                return p;
            }
        }
        p++;
    }
    return NULL;
}

/* Extract a bare double-quoted string-literal value at `p` (after skipping
 * leading whitespace and honoring backslash-escapes inside the literal),
 * requiring the closing quote be immediately followed by a comma, or by
 * `end` — rejects `name: "Foo" + suffix`-style concatenation, which a plain
 * quote-scan alone cannot tell apart from a true literal. Every caller here
 * passes the enclosing call's own closing ')' position as `end`, so landing
 * exactly on it after the closing quote correctly means "immediately
 * followed by the close-paren", not just "ran off the end of the buffer".
 * Returns a core-owned string, or NULL. */
static char *swift_quoted_literal(const char *p, const char *end, cbm_pkg_entries_t *entries) {
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    if (p >= end || *p != '"') {
        return NULL;
    }
    p++;
    const char *start = p;
    while (p < end && *p != '"' && *p != '\n') {
        if (*p == '\\' && p + SKIP_ONE < end) {
            p += PAIR_LEN;
            continue;
        }
        p++;
    }
    if (p >= end || *p != '"') {
        return NULL;
    }
    size_t size = (size_t)(p - start);
    p++; /* past closing quote */
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    if (p < end && *p != ',')
        return NULL;
    char *value = cbm_alloc(CBM_MEM_CLASS_OTHER, size + SKIP_ONE);
    if (!value) {
        entries->failed = true;
        return NULL;
    }
    memcpy(value, start, size);
    value[size] = '\0';
    return value;
}

/* Search [start, end) for `needle` via swift_find_code_token (skipping
 * comments/strings), then extract the bare quoted-literal argument
 * immediately following it via swift_quoted_literal. Bounded to `end` so a
 * match can never leak past the enclosing call's own argument list into a
 * later, unrelated declaration. When `out_found` is non-NULL, it is set to
 * whether `needle` was located at all — independent of whether its value
 * parsed as a bare literal — so callers can tell "argument absent" (fine,
 * apply a default) apart from "argument present but not a literal"
 * (unknowable, fail closed). Returns a core-owned string or NULL. */
static char *swift_extract_after(const char *start, const char *end, const char *needle,
                                 bool *out_found, cbm_pkg_entries_t *entries) {
    if (out_found) {
        *out_found = false;
    }
    const char *hit = swift_find_code_token(start, end, needle);
    if (!hit) {
        return NULL;
    }
    if (out_found) {
        *out_found = true;
    }
    return swift_quoted_literal(hit + strlen(needle), end, entries);
}

static bool swift_normalize_target_path(const char *suffix, char normalized[PKGMAP_PATH_BUF]) {
    /* Target paths are directories; normalize dot segments without allowing
     * a target to escape the package that declares it. */
    size_t used = 0;
    size_t parents[PKGMAP_PATH_BUF / PAIR_LEN];
    size_t depth = 0;
    if (suffix[0] == '/' || strpbrk(suffix, "\\:")) {
        return false;
    }
    for (const char *part = suffix; *part;) {
        const char *slash = strchr(part, '/');
        size_t len = slash ? (size_t)(slash - part) : strlen(part);
        const char *component = part;
        part = slash ? slash + SKIP_ONE : part + len;
        if (!len || (len == SKIP_ONE && component[0] == '.')) {
            continue;
        }
        if (len == PAIR_LEN && memcmp(component, "..", PAIR_LEN) == 0) {
            if (!depth) {
                return false;
            }
            used = parents[--depth];
            continue;
        }
        if (used + len + PAIR_LEN > PKGMAP_PATH_BUF ||
            depth == sizeof(parents) / sizeof(parents[0])) {
            return false;
        }
        parents[depth++] = used;
        if (used) {
            normalized[used++] = '/';
        }
        memcpy(normalized + used, component, len);
        used += len;
    }
    normalized[used] = '\0';
    return true;
}

static void swift_push_entry(cbm_pkg_entries_t *entries, const char *rel_path,
                             const char *target_name, char *entry) {
    char *name = target_name ? cbm_mem_strdup(CBM_MEM_CLASS_OTHER, target_name) : NULL;
    if (!entry || (target_name && !name))
        entries->failed = true;
    if (!pkg_entries_push(entries, name, entry))
        return;
    cbm_pkg_entry_t *item = &entries->items[entries->count - SKIP_ONE];
    item->manifest_rel = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, rel_path);
    if (!item->manifest_rel)
        entries->failed = true;
}

/* Register `target_name` → its resolved source directory: the literal
 * `path:` argument the target declared, if any, else the conventional
 * `Sources/<target_name>` (fixed-convention, same approach parse_cargo_toml
 * takes for `src/lib`). `literal_path` is borrowed; caller retains
 * ownership. */
static void swift_register_target(const char *rel_path, const char *target_name,
                                  const char *literal_path, const char *source_root,
                                  cbm_pkg_entries_t *entries) {
    if (!target_name || !target_name[0]) {
        return;
    }
    char suffix_buf[PKGMAP_PATH_BUF];
    const char *suffix;
    if (literal_path) {
        suffix = literal_path;
    } else {
        int len = snprintf(suffix_buf, sizeof(suffix_buf), "%s/%s", source_root, target_name);
        if (len < 0 || (size_t)len >= sizeof(suffix_buf)) {
            return;
        }
        suffix = suffix_buf;
    }
    char normalized[PKGMAP_PATH_BUF];
    if (!swift_normalize_target_path(suffix, normalized)) {
        return;
    }
    char *entry = normalized[0] ? build_entry_path(rel_path, normalized) : path_dirname(rel_path);
    swift_push_entry(entries, rel_path, target_name, entry);
}

/* Scan for `.target(name: "Foo", ...)` declarations, skipping any
 * `.target(` spelling that falls inside a comment or string literal.
 * Non-overlapping: the scan resumes AFTER each matched close paren, so a
 * `dependencies: [.target(name: "Bar")]` reference nested inside Foo's own
 * argument list is never re-visited as a second top-level target.
 *
 * A target with a `path:` argument that isn't a bare literal (computed,
 * concatenated, ...) is skipped entirely, even though its `name:` may be a
 * valid literal: SwiftPM would use the computed path, not the
 * `Sources/<name>` convention, and guessing that convention anyway would
 * mint a location that is not just unconfirmed but actively likely wrong. */
static void swift_scan_targets(const char *source, const char *end, const char *rel_path,
                               cbm_pkg_entries_t *entries) {
    static const struct {
        const char *prefix;
        const char *root;
    } targets[] = {
        {".target(", "Sources"}, {".executableTarget(", "Sources"}, {".testTarget(", "Tests"},
        {".macro(", "Sources"},  {".plugin(", "Plugins"},
    };
    const char *cursor = source;
    while (cursor < end && !entries->failed) {
        const char *hit = NULL;
        size_t selected = 0;
        for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
            const char *candidate = swift_find_code_token(cursor, end, targets[i].prefix);
            if (candidate && (!hit || candidate < hit)) {
                hit = candidate;
                selected = i;
            }
        }
        if (!hit) {
            return;
        }
        const char *open = hit + strlen(targets[selected].prefix) - SKIP_ONE;
        const char *close = swift_match_paren(open, end);
        if (!close) {
            return; /* unbalanced — nothing further here is trustworthy */
        }
        char *name = swift_extract_after(open, close, "name:", NULL, entries);
        if (name) {
            bool path_present = false;
            char *literal_path = swift_extract_after(open, close, "path:", &path_present, entries);
            if (literal_path || !path_present) {
                swift_register_target(rel_path, name, literal_path, targets[selected].root,
                                      entries);
            }
            cbm_free(CBM_MEM_CLASS_OTHER, literal_path);
            cbm_free(CBM_MEM_CLASS_OTHER, name);
        }
        cursor = close + SKIP_ONE;
    }
}

/* SwiftPM: Package.swift — targets → Sources/<name> (or their literal
 * `path:`). Products deliberately do not self-register: see the file
 * comment above swift_find_code_token. */
static void parse_package_swift(const char *source, int source_len, const char *rel_path,
                                cbm_pkg_entries_t *entries) {
    const char *end = source + source_len;
    swift_scan_targets(source, end, rel_path, entries);
}

/* ── Public: manifest detection + parsing ──────────────────────── */

static bool pkgmap_parse_by_basename(const char *basename, const char *rel_path, const char *source,
                                     int source_len, cbm_pkg_entries_t *entries) {
    if (strcmp(basename, "go.mod") == 0) {
        parse_go_mod(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "Cargo.toml") == 0) {
        parse_cargo_toml(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "pyproject.toml") == 0) {
        parse_pyproject_toml(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "composer.json") == 0) {
        parse_composer_json(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "pubspec.yaml") == 0) {
        parse_pubspec_yaml(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "pom.xml") == 0) {
        parse_pom_xml(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "build.gradle") == 0 || strcmp(basename, "build.gradle.kts") == 0) {
        parse_build_gradle(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "mix.exs") == 0) {
        parse_mix_exs(source, source_len, rel_path, entries);
        return true;
    }
    if (ends_with(basename, ".gemspec")) {
        parse_gemspec(source, source_len, rel_path, entries);
        return true;
    }
    if (strcmp(basename, "Package.swift") == 0) {
        parse_package_swift(source, source_len, rel_path, entries);
        return true;
    }
    return false;
}

/* Give the merge paths and positions for deterministic manifest ordering. */
static bool pkgmap_stamp_entries(cbm_pkg_entries_t *entries, int before, const char *rel_path) {
    bool complete = true;
    for (int i = before; rel_path && i < entries->count; i++) {
        entries->items[i].source_rel = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, rel_path);
        entries->items[i].source_seq = i - before;
        complete = complete && entries->items[i].source_rel;
    }
    return complete;
}

static bool pkgmap_parse_js_document(yyjson_doc *doc, const char *rel_path,
                                     cbm_pkg_entries_t *entries) {
    int before = entries->count;
    bool complete = parse_package_json(yyjson_doc_get_root(doc), rel_path, entries) &&
                    pkgmap_stamp_entries(entries, before, rel_path);
    if (!complete)
        pkg_entries_remove_since(entries, before);
    return complete;
}

int cbm_js_package_read_snapshot(const char *root, const cbm_file_hash_t *row, CBMJSMode *mode,
                                 cbm_pkg_entries_t *entries) {
    char *source;
    yyjson_doc *doc;
    int rc = js_package_read(root, row->rel_path, row->size, row->sha256, &source, &doc);
    if (rc != 0) {
        cbm_log_warn("pkgmap.js_package_read_failed", "path", row->rel_path);
        return rc;
    }
    if (mode)
        *mode = js_package_mode(doc);
    if (entries && !pkgmap_parse_js_document(doc, row->rel_path, entries)) {
        cbm_log_warn("pkgmap.js_package_parse_failed", "path", row->rel_path);
        rc = CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    yyjson_doc_free(doc);
    cbm_free(CBM_MEM_CLASS_EXTRACT, source);
    return rc;
}

bool cbm_pkgmap_try_parse(const char *basename, const char *rel_path, const char *source,
                          int source_len, cbm_pkg_entries_t *entries) {
    if (!basename || !source || source_len <= 0 || !entries)
        return false;
    if (strcmp(basename, "package.json") == 0) {
        yyjson_doc *doc;
        int rc = js_package_parse((char *)source, (size_t)source_len, 0, &doc);
        bool complete = rc == 0 && pkgmap_parse_js_document(doc, rel_path, entries);
        yyjson_doc_free(doc);
        return complete;
    }
    int before = entries->count;
    if (!pkgmap_parse_by_basename(basename, rel_path, source, source_len, entries)) {
        return false;
    }
    if (entries->failed || !pkgmap_stamp_entries(entries, before, rel_path)) {
        entries->failed = true;
        pkg_entries_remove_since(entries, before);
        return false;
    }
    return true;
}

static int pkgmap_parse_js_file(const char *root, const char *path, const char *rel_path,
                                int64_t size, cbm_pkg_entries_t *entries) {
    char *source;
    yyjson_doc *doc;
    int rc = js_package_read(root, path, size, NULL, &source, &doc);
    if (rc != 0) {
        cbm_log_warn("pkgmap.js_package_read_failed", "path", rel_path);
        return rc;
    }
    bool complete = pkgmap_parse_js_document(doc, rel_path, entries);
    yyjson_doc_free(doc);
    cbm_free(CBM_MEM_CLASS_EXTRACT, source);
    if (!complete) {
        cbm_log_warn("pkgmap.js_package_parse_failed", "path", rel_path);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    return size > 0;
}

/* ── Merge: per-worker entries → hash table ────────────────────── */

/* A composer.json `autoload.psr-4` key: a namespace prefix ending in '\\'. */
static bool pkgmap_is_psr4_prefix(const char *pkg_name) {
    size_t n = pkg_name ? strlen(pkg_name) : 0;
    return n > 0 && pkg_name[n - SKIP_ONE] == '\\';
}

/* How far below the repository root an entry sits: 0 for the root itself. */
static int pkgmap_entry_depth(const char *entry_rel) {
    if (!entry_rel[0] || strcmp(entry_rel, ".") == 0) {
        return 0;
    }
    int depth = SKIP_ONE;
    for (const char *p = entry_rel; *p; p++) {
        if (*p == '/') {
            depth++;
        }
    }
    return depth;
}

/* Merge order: by package name, then the manifest nearest the repository root,
 * then by manifest path, then the order in which that manifest's parser pushed
 * its entries. Two manifests can declare one package name (a repository's
 * go.mod and a test fixture's copy of it), and which worker parsed which is
 * thread scheduling. Ordering the manifests here makes the winner a property of
 * the repository, not of the run. One manifest's own entries keep their order:
 * its parser puts the preferred candidate first. An entry no manifest stamped
 * is ordered by its own path. */
static int pkgmap_candidate_cmp(const void *lhs, const void *rhs) {
    const cbm_pkg_entry_t *a = *(const cbm_pkg_entry_t *const *)lhs;
    const cbm_pkg_entry_t *b = *(const cbm_pkg_entry_t *const *)rhs;
    int by_name = strcmp(a->pkg_name, b->pkg_name);
    if (by_name != 0) {
        return by_name;
    }
    const char *from_a = a->source_rel ? a->source_rel : a->entry_rel;
    const char *from_b = b->source_rel ? b->source_rel : b->entry_rel;
    int depth_a = pkgmap_entry_depth(from_a);
    int depth_b = pkgmap_entry_depth(from_b);
    if (depth_a != depth_b) {
        return depth_a < depth_b ? -SKIP_ONE : SKIP_ONE;
    }
    int by_source = strcmp(from_a, from_b);
    if (by_source != 0) {
        return by_source;
    }
    if (a->source_seq != b->source_seq) {
        return a->source_seq < b->source_seq ? -SKIP_ONE : SKIP_ONE;
    }
    return strcmp(a->entry_rel, b->entry_rel);
}

/* The package map also records the names of the registry dependencies that
 * package.json files declare, each under this prefix. No module specifier or
 * package name starts with a control byte, so such a key never answers a
 * module lookup; only pkgmap_declares_npm_dependency reads them. The key is
 * owned by the memory core and every such entry shares one static value. */
static const char PKGMAP_NPM_DEPENDENCY_KEY[] = "\x01npm-dependency:";
static char pkgmap_npm_dependency_value[] = "";

/* Record every declared registry dependency once. Returns how many. */
static int pkgmap_add_npm_dependencies(CBMHashTable *map, const cbm_pkg_entries_t *worker_entries,
                                       int worker_count) {
    int added = 0;
    for (int w = 0; w < worker_count; w++) {
        const cbm_pkg_entries_t *we = &worker_entries[w];
        for (int i = 0; i < we->count; i++) {
            const cbm_pkg_entry_t *entry = &we->items[i];
            if (!entry->npm_dependency || !entry->pkg_name) {
                continue;
            }
            size_t len = sizeof(PKGMAP_NPM_DEPENDENCY_KEY) + strlen(entry->pkg_name);
            char *key = cbm_alloc(CBM_MEM_CLASS_OTHER, len);
            if (!key) {
                return CBM_PIPELINE_ABORT_PRESERVE_DB;
            }
            snprintf(key, len, "%s%s", PKGMAP_NPM_DEPENDENCY_KEY, entry->pkg_name);
            if (cbm_ht_has(map, key)) {
                cbm_free(CBM_MEM_CLASS_OTHER, key);
                continue;
            }
            cbm_ht_set(map, key, pkgmap_npm_dependency_value);
            if (cbm_ht_get(map, key) != pkgmap_npm_dependency_value) {
                cbm_free(CBM_MEM_CLASS_OTHER, key);
                return CBM_PIPELINE_ABORT_PRESERVE_DB;
            }
            added++;
        }
    }
    return added;
}

/* True when some package.json of the tree declares `package` as a registry
 * dependency. */
static bool pkgmap_declares_npm_dependency(const CBMHashTable *pkgmap, const char *package) {
    char key[PKGMAP_PATH_BUF];
    int n = snprintf(key, sizeof(key), "%s%s", PKGMAP_NPM_DEPENDENCY_KEY, package);
    return pkgmap && n > 0 && (size_t)n < sizeof(key) && cbm_ht_has(pkgmap, key);
}

static int pkgmap_collect_candidates(const cbm_pkg_entries_t *worker_entries, int worker_count,
                                     const cbm_pkg_entry_t **candidates) {
    int candidate_count = 0;
    for (int w = 0; w < worker_count; w++) {
        const cbm_pkg_entries_t *we = &worker_entries[w];
        for (int i = 0; i < we->count; i++) {
            if (!we->items[i].pkg_name || !we->items[i].entry_rel) {
                continue; /* package-boundary metadata has no import specifier */
            }
            candidates[candidate_count++] = &we->items[i];
        }
    }
    qsort(candidates, (size_t)candidate_count, sizeof(*candidates), pkgmap_candidate_cmp);
    return candidate_count;
}

static int pkgmap_add_candidates(CBMHashTable *map, const cbm_pkg_entry_t **candidates,
                                 int candidate_count, const char *project_name) {
    int merged = 0;

    for (int i = 0; i < candidate_count; i++) {
        const cbm_pkg_entry_t *entry = candidates[i];
        /* Duplicate name: the first in merge order wins. */
        if (cbm_ht_has(map, entry->pkg_name)) {
            continue;
        }
        /* Convert entry_rel to QN: project.dir.parts. A PSR-4 namespace
         * prefix (key ends in '\\') keeps its repo-relative DIRECTORY
         * instead: its readers map `Prefix\Sub\Class` onto a file path
         * (<dir>/Sub/Class.php), which a dotted QN cannot express (#1186). */
        const char *entry_rel = entry->entry_rel;
        char *qn = pkgmap_is_psr4_prefix(entry->pkg_name)
                       ? cbm_strndup(entry_rel, strlen(entry_rel))
                       : cbm_pipeline_fqn_repo_module(project_name, entry_rel, false);
        char *key = qn ? cbm_mem_strdup(CBM_MEM_CLASS_OTHER, entry->pkg_name) : NULL;
        cbm_ht_set(map, key, qn);
        if (!key || cbm_ht_get(map, key) != qn) {
            cbm_free(CBM_MEM_CLASS_OTHER, key);
            free(qn);
            return CBM_PIPELINE_ABORT_PRESERVE_DB;
        }
        merged++;
    }
    return merged;
}

int cbm_pkgmap_build_checked(cbm_pkg_entries_t *worker_entries, int worker_count,
                             const char *project_name, CBMHashTable **out) {
    *out = NULL;
    size_t total = 0;
    for (int w = 0; w < worker_count; w++) {
        total += (size_t)worker_entries[w].count;
        if (worker_entries[w].failed || total > INT_MAX)
            return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    if (total == 0)
        return 0;

    const cbm_pkg_entry_t **candidates =
        cbm_calloc_array(CBM_MEM_CLASS_OTHER, total, sizeof(*candidates));
    if (!candidates)
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    int candidate_count = pkgmap_collect_candidates(worker_entries, worker_count, candidates);
    CBMHashTable *map = cbm_ht_create(PKGMAP_HT_INIT);
    int merged = map ? pkgmap_add_candidates(map, candidates, candidate_count, project_name)
                     : CBM_PIPELINE_ABORT_PRESERVE_DB;
    cbm_free(CBM_MEM_CLASS_OTHER, candidates);

    int declared =
        merged < 0 ? merged : pkgmap_add_npm_dependencies(map, worker_entries, worker_count);
    if (declared < 0) {
        cbm_pkgmap_free(map);
        return declared;
    }
    if (merged == 0 && declared == 0) {
        cbm_ht_free(map);
        return 0;
    }
    cbm_log_info("pkgmap.build", "entries", pkgmap_itoa(merged));
    if (declared > 0) {
        cbm_log_info("pkgmap.build", "npm_dependencies", pkgmap_itoa(declared));
    }
    *out = map;
    return 0;
}

CBMHashTable *cbm_pkgmap_build(cbm_pkg_entries_t *worker_entries, int worker_count,
                               const char *project_name) {
    CBMHashTable *map;
    (void)cbm_pkgmap_build_checked(worker_entries, worker_count, project_name, &map);
    return map;
}

/* Returns true if basename is a package manifest we know how to parse.
 * Used by the filesystem walker; cbm_pkgmap_try_parse is the source of
 * truth for which basenames produce entries. */
static bool is_pkgmap_manifest_basename(const char *basename) {
    return cbm_discover_is_package_manifest(basename); /* one list, shared with discovery */
}

typedef enum {
    PKGMAP_WALK_ALL,
    PKGMAP_WALK_NON_JS,
    PKGMAP_WALK_SWIFT,
} pkgmap_walk_kind_t;

static bool pkgmap_wants_manifest(const char *name, pkgmap_walk_kind_t kind) {
    if (kind == PKGMAP_WALK_SWIFT)
        return strcmp(name, "Package.swift") == 0;
    return (kind != PKGMAP_WALK_NON_JS || strcmp(name, "package.json") != 0) &&
           is_pkgmap_manifest_basename(name);
}

/* Filesystem walker that finds and parses package manifest
 * files independently of the main discovery filter. The main discovery
 * filter intentionally hides package.json / composer.json etc. from
 * code indexing (they're config, not source), but pass_pkgmap still
 * needs to read them to resolve workspace imports. Skips directories
 * matched by the shared cbm_should_skip_dir helper so we don't walk
 * node_modules, .git, build, etc. Returns the number of manifests
 * parsed, accumulated across the whole walk.
 *
 * Cross-platform: uses the portable cbm_opendir/cbm_readdir/cbm_closedir
 * API and cbm_path_info_utf8 to skip file and directory aliases alike. */
static bool pkgmap_dot_entry(const char *name) {
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

static bool pkgmap_walk_skip_dir(const char *name, const char *rel_path, char **excluded_dirs,
                                 int excluded_count) {
    return cbm_should_skip_dir(name, CBM_MODE_FULL) || cbm_discover_config_only_dir(name) ||
           cbm_pipeline_relpath_is_excluded(rel_path, excluded_dirs, excluded_count);
}

static int pkgmap_parse_file(const char *root, const char *path, const char *rel_path, int64_t size,
                             cbm_pkg_entries_t *entries, pkgmap_walk_kind_t kind) {
    const char *name = path_basename(rel_path);
    if (!pkgmap_wants_manifest(name, kind))
        return 0;
    if (cbm_pipeline_is_js_package(rel_path))
        return pkgmap_parse_js_file(root, path, rel_path, size, entries);

    if (size > (int64_t)CBM_SZ_1K * CBM_SZ_1K)
        return 0;
    if (size < 0)
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    char *source = cbm_alloc(CBM_MEM_CLASS_EXTRACT, (size_t)size + SKIP_ONE);
    bool read_ok = source && pkgmap_read_bytes(root, path, source, (size_t)size);
    bool parsed = false;
    if (read_ok) {
        source[size] = '\0';
        parsed = cbm_pkgmap_try_parse(name, rel_path, source, (int)size, entries);
    } else {
        cbm_log_warn("pkgmap.manifest_read_failed", "path", rel_path);
    }
    cbm_free(CBM_MEM_CLASS_EXTRACT, source);
    if (parsed && kind == PKGMAP_WALK_SWIFT)
        swift_push_entry(entries, rel_path, NULL, path_dirname(rel_path));
    return !read_ok || entries->failed ? CBM_PIPELINE_ABORT_PRESERVE_DB : (int)parsed;
}

typedef CBM_DYN_ARRAY(char *) pkgmap_dirs_t;

static bool pkgmap_queue_dir(pkgmap_dirs_t *dirs, const char *path) {
    int before = dirs->count;
    if (before >= INT_MAX / 2)
        return false;
    char *copy = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, path);
    if (!copy)
        return false;
    cbm_da_push(dirs, copy);
    if (dirs->count == before) {
        cbm_free(CBM_MEM_CLASS_OTHER, copy);
        return false;
    }
    return true;
}

#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
static _Thread_local void (*pkgmap_before_child_open)(const char *, void *);
static _Thread_local void *pkgmap_before_child_open_ctx;

void cbm_pkgmap_test_before_child_open_once(void (*hook)(const char *, void *), void *ctx) {
    pkgmap_before_child_open = hook;
    pkgmap_before_child_open_ctx = ctx;
}
#endif

static int pkgmap_walk_dir(const char *root, const char *abs_dir, cbm_pkg_entries_t *entries,
                           pkgmap_dirs_t *dirs, char **excluded_dirs, int excluded_count,
                           pkgmap_walk_kind_t kind) {
    /* Every child starts with the exact root string followed by '/'. */
    size_t rel_offset = strlen(root) + SKIP_ONE;
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    if (abs_dir != root && pkgmap_before_child_open) {
        void (*hook)(const char *, void *) = pkgmap_before_child_open;
        void *ctx = pkgmap_before_child_open_ctx;
        cbm_pkgmap_test_before_child_open_once(NULL, NULL);
        hook(abs_dir, ctx);
    }
#endif
    cbm_dir_t *dir = cbm_opendir(abs_dir);
    if (!dir) {
        cbm_log_warn("pkgmap.directory_open_failed", "path", abs_dir);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    int parsed = 0;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        const char *name = entry->name;
        if (pkgmap_dot_entry(name)) {
            continue;
        }
        char local[PKGMAP_PATH_BUF];
        char *abs_path = format_import_key(local, sizeof(local), "%s/%s", abs_dir, name);
        if (!abs_path) {
            parsed = CBM_PIPELINE_ABORT_PRESERVE_DB;
            break;
        }
        const char *rel_path = abs_path + rel_offset;
        cbm_path_info_t info;
        int rc = 0;
        int status = cbm_path_info_utf8(abs_path, &info);
        if (status != CBM_PATH_INFO_OK) {
            bool required =
                entry->is_dir ? !pkgmap_walk_skip_dir(name, rel_path, excluded_dirs, excluded_count)
                              : pkgmap_wants_manifest(name, kind);
            if (required) {
                cbm_log_warn("pkgmap.entry_stat_failed", "path", rel_path);
                rc = CBM_PIPELINE_ABORT_PRESERVE_DB;
            }
        } else if (!info.is_symlink) {
            if (info.is_regular) {
                rc = pkgmap_parse_file(root, rel_path, rel_path, info.size, entries, kind);
            } else if (info.is_directory &&
                       !pkgmap_walk_skip_dir(name, rel_path, excluded_dirs, excluded_count) &&
                       !pkgmap_queue_dir(dirs, abs_path)) {
                rc = CBM_PIPELINE_ABORT_PRESERVE_DB;
            }
        }
        cbm_free(CBM_MEM_CLASS_OTHER, abs_path == local ? NULL : abs_path);
        if (rc < 0) {
            parsed = rc;
            break;
        }
        parsed += rc;
    }
    if (cbm_dir_failed(dir))
        parsed = CBM_PIPELINE_ABORT_PRESERVE_DB;
    cbm_closedir(dir);
    return parsed;
}

/* Scan a repository for package manifest files via the filesystem
 * walker above. Always-available companion to the parallel path's
 * per-worker manifest parsing, which is bound to whatever `files[]`
 * the discoverer produces and therefore misses ignored manifests like
 * package.json. NULL-safe; returns 0 entries when repo_path is unset.
 *
 * Keep only one directory open. Recheck queued directories before opening
 * them so a symlink or Windows junction cannot redirect pending work. */
static int pkgmap_walk_repo(const char *repo_path, cbm_pkg_entries_t *entries, char **excluded_dirs,
                            int excluded_count, pkgmap_walk_kind_t kind) {
    if (!repo_path || !entries) {
        return 0;
    }
    pkgmap_dirs_t dirs = {0};
    int parsed =
        pkgmap_walk_dir(repo_path, repo_path, entries, &dirs, excluded_dirs, excluded_count, kind);
    while (dirs.count) {
        char *path = cbm_da_pop(&dirs);
        if (parsed >= 0) {
            cbm_path_info_t info;
            if (cbm_path_info_utf8(path, &info) != CBM_PATH_INFO_OK || !info.is_directory ||
                info.is_symlink) {
                cbm_log_warn("pkgmap.directory_stat_failed", "path", path);
                parsed = CBM_PIPELINE_ABORT_PRESERVE_DB;
            } else {
                int n = pkgmap_walk_dir(repo_path, path, entries, &dirs, excluded_dirs,
                                        excluded_count, kind);
                parsed =
                    n < 0 || n > INT_MAX - parsed ? CBM_PIPELINE_ABORT_PRESERVE_DB : parsed + n;
            }
        }
        cbm_free(CBM_MEM_CLASS_OTHER, path);
    }
    cbm_da_free(&dirs);
    cbm_log_info("pkgmap.scan_repo", "manifests", pkgmap_itoa(parsed));
    return parsed;
}

/* POSIX opens every component without following links. Resolve only the
 * caller's chosen root before inspecting any of its descendants. */
static const char *pkgmap_resolve_root(const char *root, char resolved[CBM_SZ_4K]) {
#ifdef _WIN32
    (void)resolved;
    return root;
#else
    return cbm_canonical_path(root, resolved, CBM_SZ_4K) ? resolved : NULL;
#endif
}

static int pkgmap_scan_repo(const char *root, cbm_pkg_entries_t *entries, char **excluded_dirs,
                            int excluded_count, pkgmap_walk_kind_t kind) {
    if (!root || !entries)
        return 0;
    char resolved[CBM_SZ_4K];
    root = pkgmap_resolve_root(root, resolved);
    return root ? pkgmap_walk_repo(root, entries, excluded_dirs, excluded_count, kind)
                : CBM_PIPELINE_ABORT_PRESERVE_DB;
}

int cbm_pkgmap_scan_repo(const char *repo_path, cbm_pkg_entries_t *entries, char **excluded_dirs,
                         int excluded_count) {
    return pkgmap_scan_repo(repo_path, entries, excluded_dirs, excluded_count, PKGMAP_WALK_ALL);
}

int cbm_pkgmap_scan_for_inputs(const cbm_pipeline_ctx_t *ctx, cbm_pkg_entries_t *entries) {
    pkgmap_walk_kind_t kind = ctx->js_package_entries ? PKGMAP_WALK_NON_JS : PKGMAP_WALK_ALL;
    return pkgmap_scan_repo(ctx->repo_path, entries, ctx->excluded_dirs, ctx->excluded_count, kind);
}

int cbm_pkgmap_scan_swift_targets(const char *repo_path, cbm_pkg_entries_t *entries,
                                  char **excluded_dirs, int excluded_count) {
    return pkgmap_scan_repo(repo_path, entries, excluded_dirs, excluded_count, PKGMAP_WALK_SWIFT);
}

static int pkgmap_collect_files(const char *repo_path, const cbm_file_info_t *files, int file_count,
                                cbm_pkg_entries_t *entries, pkgmap_walk_kind_t kind) {
    int from_files = 0;
    for (int i = 0; i < file_count; i++) {
        const char *basename = path_basename(files[i].rel_path);
        if (!pkgmap_wants_manifest(basename, kind)) {
            continue;
        }
        from_files++;
        const char *path = repo_path ? files[i].rel_path : files[i].path;
        int rc =
            pkgmap_parse_file(repo_path, path, files[i].rel_path, files[i].size, entries, kind);
        if (rc < 0)
            return rc;
    }
    return from_files;
}

CBMHashTable *cbm_pkgmap_build_from_files(const cbm_file_info_t *files, int file_count,
                                          const char *project_name) {
    CBMHashTable *map;
    (void)cbm_pkgmap_build_from_repo(NULL, files, file_count, project_name, NULL, 0, &map);
    return map;
}

/* Variant of cbm_pkgmap_build_from_files that ALSO walks the repo
 * filesystem to pick up manifests filtered out by the main discoverer
 * (the canonical case: package.json, which is in IGNORED_JSON_FILES).
 * Falls back to the files[]-only behaviour if repo_path is NULL. */
int cbm_pkgmap_build_from_repo(const char *repo_path, const cbm_file_info_t *files, int file_count,
                               const char *project_name, char **excluded_dirs, int excluded_count,
                               CBMHashTable **out) {
    cbm_pipeline_ctx_t ctx = {
        .repo_path = repo_path,
        .project_name = project_name,
        .excluded_dirs = excluded_dirs,
        .excluded_count = excluded_count,
    };
    return cbm_pkgmap_build_from_inputs(&ctx, files, file_count, out);
}

int cbm_pkgmap_build_from_inputs(const cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                 int file_count, CBMHashTable **out) {
    *out = NULL;
    char resolved[CBM_SZ_4K];
    const char *root = pkgmap_resolve_root(ctx->repo_path, resolved);
    if (ctx->repo_path && !root)
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    cbm_pkg_entries_t entries[2] = {0};
    int entry_lists = 1;
    pkgmap_walk_kind_t kind = PKGMAP_WALK_ALL;
    if (ctx->js_package_entries) {
        entries[entry_lists++] = *ctx->js_package_entries;
        kind = PKGMAP_WALK_NON_JS;
    }

    int from_files = pkgmap_collect_files(root, files, file_count, &entries[0], kind);
    int from_walk = from_files < 0 ? from_files
                                   : pkgmap_walk_repo(root, &entries[0], ctx->excluded_dirs,
                                                      ctx->excluded_count, kind);
    int rc = from_walk;
    if (rc >= 0) {
        cbm_log_info("pkgmap.scan", "manifests_from_files", pkgmap_itoa(from_files),
                     "manifests_from_walk", pkgmap_itoa(from_walk), "entries",
                     pkgmap_itoa(entries[0].count), "snapshot_entries",
                     pkgmap_itoa(entries[1].count));
        rc = cbm_pkgmap_build_checked(entries, entry_lists, ctx->project_name, out);
    }
    cbm_pkg_entries_free(&entries[0]);
    return rc;
}

static void pkgmap_free_entry(const char *key, void *value, void *userdata) {
    (void)userdata;
    cbm_free(CBM_MEM_CLASS_OTHER, (void *)key);
    if (value != pkgmap_npm_dependency_value)
        free(value);
}

void cbm_pkgmap_free(CBMHashTable *pkgmap) {
    if (!pkgmap) {
        return;
    }
    cbm_ht_foreach(pkgmap, pkgmap_free_entry, NULL);
    cbm_ht_free(pkgmap);
}

/* ── Resolver ──────────────────────────────────────────────────── */

/* Try slash-based prefix matching (Go: github.com/foo/bar/pkg/utils).
 * Returns heap QN or NULL. */
static char *resolve_slash_prefix(CBMHashTable *map, const char *module_path) {
    char *buf = strdup(module_path);
    if (!buf) {
        return NULL;
    }
    for (char *slash = buf + strlen(buf) - SKIP_ONE; slash > buf; slash--) {
        if (*slash != '/') {
            continue;
        }
        *slash = '\0';
        const char *base_qn = (const char *)cbm_ht_get(map, buf);
        if (!base_qn) {
            continue;
        }
        const char *subpath = module_path + (size_t)(slash - buf) + SKIP_ONE;
        char result[PKGMAP_QN_BUF];
        int length = snprintf(result, sizeof(result), "%s.%s", base_qn, subpath);
        free(buf);
        if (length < 0 || (size_t)length >= sizeof(result))
            return NULL;
        /* Replace / with . in the appended part */
        for (char *c = result + strlen(base_qn) + SKIP_ONE; *c; c++) {
            if (*c == '/') {
                *c = '.';
            }
        }
        return strdup(result);
    }
    free(buf);
    return NULL;
}

/* Try dot-based prefix matching (Java: com.myorg.pkg.Foo).
 * Returns heap QN or NULL. */
static char *resolve_dot_prefix(CBMHashTable *map, const char *module_path,
                                const char *project_name) {
    char *buf = strdup(module_path);
    if (!buf) {
        return NULL;
    }
    for (char *dot = buf + strlen(buf) - SKIP_ONE; dot > buf; dot--) {
        if (*dot != '.') {
            continue;
        }
        *dot = '\0';
        const char *base_qn = (const char *)cbm_ht_get(map, buf);
        if (!base_qn) {
            continue;
        }
        const char *subpath = module_path + (size_t)(dot - buf) + SKIP_ONE;
        char result[PKGMAP_QN_BUF];
        int length = snprintf(result, sizeof(result), "%s/%s", base_qn, subpath);
        free(buf);
        if (length < 0 || (size_t)length >= sizeof(result))
            return NULL;
        for (char *c = result + strlen(base_qn) + SKIP_ONE; *c; c++) {
            if (*c == '.') {
                *c = '/';
            }
        }
        return cbm_pipeline_fqn_module(project_name, result);
    }
    free(buf);
    return NULL;
}

/* Try backslash-based prefix matching (PHP PSR-4: App\\Controllers\\Foo).
 * The map value of a PSR-4 prefix is its repo-relative directory (see
 * cbm_pkgmap_build). Returns heap QN or NULL. */
static char *resolve_backslash_prefix(CBMHashTable *map, const char *module_path,
                                      const char *project_name) {
    char *buf = strdup(module_path);
    if (!buf) {
        return NULL;
    }
    for (char *bs = buf + strlen(buf) - SKIP_ONE; bs > buf; bs--) {
        if (*bs != '\\') {
            continue;
        }
        bs[SKIP_ONE] = '\0'; /* PSR-4 prefixes include the trailing backslash. */
        const char *base_dir = (const char *)cbm_ht_get(map, buf);
        if (!base_dir) {
            continue;
        }
        const char *subpath = module_path + (size_t)(bs - buf) + SKIP_ONE;
        free(buf);
        char local[PKGMAP_PATH_BUF];
        char *path_result = format_import_key(local, sizeof(local), "%s%s%s", base_dir,
                                              base_dir[0] ? "/" : "", subpath);
        if (!path_result)
            return NULL;
        for (char *c = path_result; *c; c++) {
            if (*c == '\\') {
                *c = '/';
            }
        }
        char *qn = cbm_pipeline_fqn_module(project_name, path_result);
        cbm_free(CBM_MEM_CLASS_OTHER, path_result == local ? NULL : path_result);
        return qn;
    }
    free(buf);
    return NULL;
}

/* End of the file path, before any basename query or fragment. A leading '#'
 * is part of the name; only look for a fragment after the first dot. */
static char *undecorated_path_end(char *path) {
    const char *base = path_basename(path);
    const char *dot = strchr(base, '.');
    const char *query = strchr(base, '?');
    const char *fragment = dot ? strchr(dot, '#') : NULL;
    if (fragment && (!query || fragment < query)) {
        return path + (fragment - path);
    }
    return query ? path + (query - path) : path + strlen(path);
}

static const char *file_module_path(const cbm_gbuf_node_t *node) {
    return node && node->label && strcmp(node->label, "Module") == 0 ? node->file_path : NULL;
}

/* An explicit stylesheet names its file Module, which can carry #ext.
 * The name index is keyed by the file path and excludes typed-only nodes. */
static const cbm_gbuf_node_t *style_module_at(const cbm_pipeline_ctx_t *ctx, const char *path) {
    const cbm_gbuf_node_t **hits = NULL;
    int count = 0;
    cbm_gbuf_find_by_name(ctx->gbuf, path, &hits, &count);
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *n = hits[i];
        if (strcmp(n->label, "Module") == 0 && n->file_path && strcmp(n->file_path, path) == 0) {
            return n;
        }
    }
    return NULL;
}

static bool alias_module_extension(const char *ext) {
    static const char *const module_exts[] = {".ts",  ".tsx", ".js",  ".jsx", ".mjs",
                                              ".cjs", ".mts", ".cts", ".json"};
    if (!ext) {
        return false;
    }
    for (size_t i = 0; i < sizeof(module_exts) / sizeof(module_exts[0]); i++) {
        if (strcmp(ext, module_exts[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Map an alias-resolved path to a Module QN. For an indexed non-script
 * extension, prefer the exact file, then a dotted script at path + extension.
 * Unknown suffixes such as cat.service stay intact. */
static char *alias_module_qn(const cbm_pipeline_ctx_t *ctx, const char *module_path,
                             char *aliased) {
    const char *base = path_basename(aliased);
    char *end = undecorated_path_end(aliased);
    bool decorated = *end != '\0';
    *end = '\0';
    const char *ext = strrchr(base, '.');
    /* Keep the whole stem if the alias resolver removed the spelled script
     * extension: ~/tokens.css.ts names tokens.css.ts, never tokens.css. */
    if (!decorated) {
        const char *spelled = strrchr(module_path, '.');
        if (spelled != module_path && alias_module_extension(spelled) &&
            (!ext || ext == aliased || strcmp(ext, spelled) != 0)) {
            return cbm_pipeline_fqn_repo_module_stem(ctx->project_name, aliased);
        }
    }
    if (alias_module_extension(ext)) {
        return cbm_pipeline_fqn_repo_module(ctx->project_name, aliased, false);
    }
    bool stylesheet = cbm_stem_is_style(cbm_language_for_filename(base));
    if (stylesheet) {
        const cbm_gbuf_node_t *style = style_module_at(ctx, aliased);
        if (style) {
            return cbm_strdup(style->qualified_name);
        }
    }
    char *kept = cbm_pipeline_fqn_repo_module_stem(ctx->project_name, aliased);
    if (!kept || (!stylesheet &&
                  (!ext || ext == base || cbm_language_for_extension(ext) == CBM_LANG_COUNT))) {
        return kept;
    }
    /* A missing stylesheet may have a dotted script beside it (theme.css.ts),
     * but stripping .css would let the other script (theme.ts) steal it. */
    char *stripped =
        stylesheet ? NULL : cbm_pipeline_fqn_repo_module(ctx->project_name, aliased, false);
    const char *exact_path = file_module_path(cbm_gbuf_find_by_qn(ctx->gbuf, stripped));
    if (exact_path && strcmp(exact_path, aliased) == 0) {
        safe_free(kept);
        return stripped;
    }
    const char *dotted_path = file_module_path(cbm_gbuf_find_by_qn(ctx->gbuf, kept));
    size_t len = (size_t)(end - aliased);
    if (dotted_path && strncmp(dotted_path, aliased, len) == 0 &&
        alias_module_extension(dotted_path + len)) {
        safe_free(stripped);
        return kept;
    }
    safe_free(kept);
    return stripped;
}

/* The relative resolver removes explicit JS/TS extensions. Only an unchanged
 * basename can name a style: tokens.css from tokens.css.ts is a script stem. */
static char *relative_module_qn(const cbm_pipeline_ctx_t *ctx, const char *module_path,
                                char *resolved) {
    const char *base = path_basename(resolved);
    const char *original = path_basename(module_path);
    char *end = undecorated_path_end(resolved);
    char saved = *end;
    *end = '\0';
    size_t len = (size_t)(end - base);
    const cbm_gbuf_node_t *style = NULL;
    if (strncmp(base, original, len) == 0 && original[len] == saved &&
        cbm_stem_is_style(cbm_language_for_filename(base))) {
        style = style_module_at(ctx, resolved);
    }
    *end = saved;
    /* Keep dots in the resolved stem, and leave non-style decorations as-is. */
    return style ? cbm_strdup(style->qualified_name)
                 : cbm_pipeline_fqn_repo_module_stem(ctx->project_name, resolved);
}

char *cbm_pipeline_resolve_module(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                  const char *module_path) {
    if (!ctx || !module_path || !module_path[0]) {
        return cbm_pipeline_fqn_module(ctx ? ctx->project_name : NULL, module_path);
    }

    /* 1. Try relative import resolution (existing logic) */
    char *resolved = cbm_pipeline_resolve_relative_import(source_rel, module_path);
    if (resolved) {
        char *qn = relative_module_qn(ctx, module_path, resolved);
        free(resolved);
        return qn;
    }

    /* 1b. Try build-tool path aliases (tsconfig/jsconfig paths today;
     *     other loaders can register here later). Independent of pkgmap. */
    if (ctx->path_aliases && source_rel) {
        const cbm_path_alias_map_t *amap =
            cbm_path_alias_find_for_file(ctx->path_aliases, source_rel);
        if (amap) {
            char *aliased = cbm_path_alias_resolve(amap, module_path);
            if (aliased) {
                char *qn = alias_module_qn(ctx, module_path, aliased);
                free(aliased);
                return qn;
            }
        }
    }

    /* 2. No pkgmap → fall through immediately */
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (!pkgmap) {
        return cbm_pipeline_fqn_module(ctx->project_name, module_path);
    }

    /* 3. Exact lookup */
    const char *mapped_qn = (const char *)cbm_ht_get(pkgmap, module_path);
    if (mapped_qn) {
        return strdup(mapped_qn);
    }

    /* 4. Prefix matching by separator type */
    char *result = resolve_slash_prefix(pkgmap, module_path);
    if (!result) {
        result = resolve_dot_prefix(pkgmap, module_path, ctx->project_name);
    }
    if (!result) {
        result = resolve_backslash_prefix(pkgmap, module_path, ctx->project_name);
    }
    if (result) {
        return result;
    }

    /* 5. Fallthrough to default resolution */
    return cbm_pipeline_fqn_module(ctx->project_name, module_path);
}

/* ── Import-target node resolver ─────────────────────────────────── */

/* Return the last path segment of an import string, recognizing the separators
 * used across languages: '.', '/', '\\', and "::".  Returns a pointer into
 * `path` (no allocation). */
static const char *import_last_segment(const char *path) {
    const char *seg = path;
    for (const char *p = path; *p; p++) {
        if (*p == '.' || *p == '/' || *p == '\\' || *p == ':') {
            seg = p + 1;
        }
    }
    return seg;
}

static char *import_text_copy(const char *text, size_t len, char *local, size_t capacity) {
    char *out = len < capacity ? local : cbm_alloc(CBM_MEM_CLASS_OTHER, len + SKIP_ONE);
    if (out) {
        memcpy(out, text, len);
        out[len] = '\0';
    }
    return out;
}

static const char *import_path_body_end(const char *path) {
    const char *brace = strchr(path, '{');
    const char *alias = strstr(path, " as ");
    if (alias && (!brace || alias < brace)) {
        return alias;
    }
    return brace ? brace : path + strlen(path);
}

/* Derive a representative imported symbol name from a raw module/use path,
 * stripping language decorations so it can be matched against an in-graph node:
 *   - trailing alias " as X"      (Rust/Kotlin)
 *   - trailing glob "::*" / ".*"  (Rust/Kotlin/Java wildcard)
 *   - brace groups "{a, b, ...}"  (Rust grouped use) → first member
 * Returns its span in the original path, or NULL if there is no symbol.
 * For grouped/braced forms the first listed symbol is used as the representative
 * (the tests only require at least one resolved IMPORTS edge per statement). */
static const char *import_candidate_symbol(const char *module_path, size_t *length) {
    if (!module_path) {
        return NULL;
    }

    /* Brace group: `prefix::{a, b}` → take first member `a`. */
    const char *brace = strchr(module_path, '{');
    if (brace) {
        const char *first = brace + SKIP_ONE;
        first += strspn(first, " \t");
        size_t len = strcspn(first, ",}");
        while (len && (first[len - 1] == ' ' || first[len - 1] == '\t')) {
            len--;
        }
        if (len && (len != sizeof("self") - 1 || memcmp(first, "self", len) != 0)) {
            *length = len;
            return first;
        }
    }

    /* `{self, ...}` and decorated paths use the last segment of the base. */
    const char *end = import_path_body_end(module_path);
    while (end > module_path && strchr("*:./\\ ", end[-1])) {
        end--;
    }
    const char *seg = end;
    while (seg > module_path && !strchr(".:/\\", seg[-1])) {
        seg--;
    }
    *length = (size_t)(end - seg);
    return seg < end ? seg : NULL;
}

/* True for node labels that represent an importable definition (so a symbol-name
 * fallback does not link to, e.g., a Variable or Field). */
static bool import_targetable_label(const char *label) {
    if (!label) {
        return false;
    }
    static const char *ok[] = {"Class", "Interface", "Function", "Method", "Module", "Struct",
                               "Enum",  "Trait",     "Type",     "File",   NULL};
    for (const char **l = ok; *l; l++) {
        if (strcmp(*l, label) == 0) {
            return true;
        }
    }
    return false;
}

/* Leading directories the repository paths `a` and `b` share. */
static int import_shared_dirs(const char *a, const char *b) {
    int dirs = 0;
    for (size_t i = 0; a && b && a[i] && a[i] == b[i]; i++) {
        dirs += a[i] == '/';
    }
    return dirs;
}

/* The symbol-name fallback's order between two same-named hits: the smaller
 * qualified name first (stable and route-independent). A VB6 `Implements
 * IFoo` names a class by its bare name, and a project may hold two copies of
 * it (one per build tree): there the hit nearest the importing file (most
 * leading directories shared) comes first, then the smaller name (#2564). */
static bool import_hit_before(CBMLanguage language, const char *source_rel,
                              const cbm_gbuf_node_t *cand, const cbm_gbuf_node_t *best) {
    if (language == CBM_LANG_VB6) {
        int near_cand = import_shared_dirs(source_rel, cand->file_path);
        int near_best = import_shared_dirs(source_rel, best->file_path);
        if (near_cand != near_best) {
            return near_cand > near_best;
        }
    }
    return cand->qualified_name && best->qualified_name &&
           strcmp(cand->qualified_name, best->qualified_name) < 0;
}

/* #2127: a Python import path spells the module chain that owns the imported
 * name (`from unittest.mock import patch` -> unittest, mock). Strategy 3 matches
 * the leaf name alone, so an EXTERNAL import (stdlib / third party: no project
 * module, Strategy 1 misses) bound to any same-named project definition -- a
 * REST view's `patch` handler became the target of every mock.patch call at
 * import_map confidence. For such an external import, accept a symbol hit only
 * when the module segments preceding `name` in the import path occur, in
 * order, among the hit's enclosing QN segments -- a src/ layout or sys.path
 * root the module resolver missed (`from template_tests.utils import setup` ->
 * proj.tests.template_tests.utils.setup) still qualifies. Relative prefixes
 * (leading dots) carry no segment and are skipped. Imports of project modules
 * are never judged by it (they may re-export from anywhere). Python only. */
static const char *python_leaf_start(const char *path, const char *end) {
    while (end > path && end[-1] != '.')
        end--;
    return end;
}

/* Match the ordered module segments before the leaf, skipping sys.path prefixes. */
static bool python_chain_matches(const char *path, const char *leaf, const char *hit_qn) {
    while (path < leaf && *path == '.')
        path++;
    const char *q = hit_qn;
    while (path < leaf) {
        const char *dot = strchr(path, '.');
        size_t len = (size_t)(dot - path);
        for (;;) {
            const char *sep = strchr(q, '.');
            if (!sep)
                return false;
            bool matched = (size_t)(sep - q) == len && !memcmp(q, path, len);
            q = sep + SKIP_ONE;
            if (matched)
                break;
        }
        path = dot + SKIP_ONE;
    }
    return true;
}

bool cbm_python_import_path_matches_qn(const char *module_path, const char *name,
                                       const char *hit_qn) {
    if (!module_path || !name || !hit_qn)
        return true;
    size_t len = strlen(name);
    const char *end = import_path_body_end(module_path);
    /* An enclosing candidate may precede the leaf. Use its last occurrence. */
    while (end > module_path) {
        const char *start = python_leaf_start(module_path, end);
        if ((size_t)(end - start) == len && !memcmp(start, name, len))
            return python_chain_matches(module_path, start, hit_qn);
        if (start == module_path)
            break;
        end = start - SKIP_ONE;
    }
    return true;
}

/* #2127, call side: an imported name binds the file's identifier to that
 * import for the whole module, exactly like a parameter binds it for a body.
 * When the import could not be materialized (external module) the resolver
 * falls through to project-wide short-name strategies and binds `patch(...)`
 * (or `mock.patch(...)`) to whatever project definition shares the leaf. True
 * when the callee's root identifier is bound by this file's Python imports and
 * EVERY such binding's module chain (`unittest.mock` for `from unittest.mock
 * import patch`; the callee's own dotted path for a root `import a.b`) is
 * absent from `resolved_qn`'s enclosing segments AND the binding is external
 * (no IMPORTS edge materialized it: the module is not in the project). An
 * internal binding is never judged here -- a project module can re-export a
 * name from anywhere -- and a chain consistent with the target (src/ layout)
 * keeps the edge. `gbuf` NULL means "no IMPORTS edges" (all external). */
static bool python_import_local_materialized(const cbm_gbuf_t *gbuf, const char *project_name,
                                             const char *rel_path, const char *local_name) {
    if (!gbuf || !rel_path) {
        return false;
    }
    char *file_qn = cbm_pipeline_fqn_file(project_name, rel_path);
    const cbm_gbuf_node_t *file_node = file_qn ? cbm_gbuf_find_by_qn(gbuf, file_qn) : NULL;
    safe_free(file_qn);
    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    if (!file_node || cbm_gbuf_find_edges_by_source_type(gbuf, file_node->id, "IMPORTS", &edges,
                                                         &edge_count) != 0) {
        return false;
    }
    char local[CBM_SZ_256];
    char *needle = format_import_key(local, sizeof(local), "\"local_name\":\"%s\"", local_name);
    if (!needle)
        return false;
    bool found = false;
    for (int i = 0; i < edge_count; i++) {
        if (edges[i]->properties_json && strstr(edges[i]->properties_json, needle)) {
            found = true;
            break;
        }
    }
    cbm_free(CBM_MEM_CLASS_OTHER, needle == local ? NULL : needle);
    return found;
}

static bool python_binding_matches(const CBMImport *imp, const char *callee, size_t root_len,
                                   const char *resolved_qn) {
    const char *path = imp->module_path;
    const char *end = import_path_body_end(path);
    const char *leaf = python_leaf_start(path, end);
    if (!*end && !(leaf != path && strcmp(leaf, imp->local_name) == 0)) {
        if (!strncmp(path, callee, root_len) && (!path[root_len] || path[root_len] == '.')) {
            /* A plain import binds the root. The callee spells its full module chain. */
            path = callee;
            leaf = python_leaf_start(path, path + strlen(path));
        } else if (leaf == path && *path != '.') {
            /* import m as y: y.T names m.T. */
            char local[PKGMAP_PATH_BUF];
            char *full = format_import_key(local, sizeof(local), "%s%s", path, callee + root_len);
            bool ok = full && python_chain_matches(
                                  full, python_leaf_start(full, full + strlen(full)), resolved_qn);
            cbm_free(CBM_MEM_CLASS_OTHER, full == local ? NULL : full);
            return ok;
        }
    }
    /* Members accessed through a from-import need not share its module. */
    return python_chain_matches(path, leaf, resolved_qn);
}

bool cbm_python_import_binding_contradicts(const CBMImportArray *imports, const char *callee_name,
                                           const char *resolved_qn, const cbm_gbuf_t *gbuf,
                                           const char *project_name, const char *rel_path) {
    if (!imports || imports->count <= 0 || !callee_name || !callee_name[0] || !resolved_qn ||
        !resolved_qn[0]) {
        return false;
    }
    const char *root_end = strchr(callee_name, '.');
    size_t root_len = root_end ? (size_t)(root_end - callee_name) : strlen(callee_name);
    bool bound = false;
    for (int i = 0; i < imports->count; i++) {
        const CBMImport *imp = &imports->items[i];
        if (!imp->local_name || !imp->module_path || strlen(imp->local_name) != root_len ||
            strncmp(imp->local_name, callee_name, root_len) != 0) {
            continue;
        }
        if (python_binding_matches(imp, callee_name, root_len, resolved_qn) ||
            python_import_local_materialized(gbuf, project_name, rel_path, imp->local_name)) {
            return false; /* consistent with the target, or a project import */
        }
        bound = true;
    }
    return bound;
}

/* Base-class twin of the #2127 call gate. `class SimpleTestCase(
 * unittest.TestCase)` under `import unittest` names the STDLIB base; the
 * registry's same-module suffix fallback (`unittest.TestCase` -> module's
 * `TestCase`) or a short-name strategy bound it to a same-named PROJECT class
 * (django: an inheritance cycle SimpleTestCase -> TestCase ->
 * TransactionTestCase -> SimpleTestCase, plus fabricated OVERRIDEs). An
 * external import binding (never materialized as an IMPORTS edge) whose
 * module chain the target does not spell can never be that target, whatever
 * the registry strategy. Exact metadata import maps remain valid when the
 * target spells the imported module chain. Every base resolver (sequential
 * + parallel semantic, cross-LSP pxc) calls this ONE
 * gate so the venues cannot diverge. Python only. */
bool cbm_python_external_base_contradicts(CBMLanguage lang, const CBMImportArray *imports,
                                          const char *base_spelling, const char *base_qn,
                                          const cbm_gbuf_t *gbuf, const char *project_name,
                                          const char *rel_path) {
    return lang == CBM_LANG_PYTHON &&
           cbm_python_import_binding_contradicts(imports, base_spelling, base_qn, gbuf,
                                                 project_name, rel_path);
}

/* #2127: whether a Python import's module lives in this project. Relative
 * imports always do; otherwise the module part (the path minus the imported
 * name) must resolve to a graph node. Strategy 1 has already failed on the
 * full path when this is asked. */
static bool python_import_module_in_project(const cbm_pipeline_ctx_t *ctx,
                                            const char *module_path) {
    if (!module_path || module_path[0] == '.')
        return true;
    const char *leaf = python_leaf_start(module_path, import_path_body_end(module_path));
    if (leaf == module_path)
        return false;
    char local[PKGMAP_PATH_BUF];
    char *part =
        import_text_copy(module_path, (size_t)(leaf - module_path) - 1, local, sizeof(local));
    if (!part)
        return false;
    /* A dotted Python module has no file extension to strip. */
    CBMHashTable *map = cbm_pipeline_get_pkgmap();
    const char *mapped = cbm_ht_get(map, part);
    char *qn = !mapped && map ? resolve_dot_prefix(map, part, ctx->project_name) : NULL;
    if (!mapped && !qn)
        qn = cbm_pipeline_fqn_folder(ctx->project_name, part);
    bool found = cbm_gbuf_find_named_by_qn(ctx->gbuf, mapped ? mapped : qn) != NULL;
    safe_free(qn);
    cbm_free(CBM_MEM_CLASS_OTHER, part == local ? NULL : part);
    return found;
}

/* `import a.b` / `import a` (as opposed to `from a import b`): every segment
 * names a module. The extractor binds the ROOT (`a`) for a dotted plain
 * import and the leaf for a from-import; a dot-less path is always a plain
 * import. An aliased form is ambiguous and reads as a from-import. */
static bool python_is_plain_module_import(const CBMImport *imp) {
    const char *p = imp->module_path;
    if (!p || p[0] == '.' || strstr(p, " as ")) {
        return false;
    }
    const char *first_dot = strchr(p, '.');
    if (!first_dot) {
        return true;
    }
    const char *leaf = strrchr(p, '.') + SKIP_ONE;
    size_t root_len = (size_t)(first_dot - p);
    return imp->local_name && strlen(imp->local_name) == root_len &&
           strncmp(imp->local_name, p, root_len) == 0 && strcmp(leaf, imp->local_name) != 0;
}

/* #2127: Strategy 3 hit filter for an EXTERNAL Python import. The hit must
 * spell the import's module chain (a src/ layout the module resolver missed
 * still does), and whatever names a module -- an enclosing path segment, or
 * any segment of a plain `import x` -- can only be a Module/File node (`import
 * copy` must not fall back to a project method called `copy`). */
static bool python_external_hit_rejected(const CBMImport *imp, const char *name,
                                         bool enclosing_segment, const cbm_gbuf_node_t *hit) {
    if (!cbm_python_import_path_matches_qn(imp->module_path, name, hit->qualified_name)) {
        return true;
    }
    bool names_module = enclosing_segment || python_is_plain_module_import(imp);
    return names_module && strcmp(hit->label, "Module") != 0 && strcmp(hit->label, "File") != 0;
}

/* #1934: whether the name-guess import fallbacks — Strategy 1b (sibling file,
 * whose label filter admits symbols) and Strategy 3 (symbol name) — may run
 * for imports from this language. A Go import path names a package — never a
 * function, method
 * or field — and every correct Go import resolves in Strategy 1 (module path
 * → the package's Folder node); when that misses the import is external and
 * the correct result is NO edge. The fallback instead bound the last path
 * segment to an arbitrary same-named project symbol (`import "os/exec"` → a
 * test harness's exec() method, two imports → a Makefile target). Languages
 * whose import genuinely can name a member (Python `from m import f`, Java
 * `import com.example.Foo`, Rust `use crate::ops::helper`) keep it. */
bool cbm_import_symbol_fallback_allowed(CBMLanguage lang) {
    return lang != CBM_LANG_GO;
}

/* A Python package's directory and its last part. */
typedef struct {
    const char *name;
    const char *dir;
} py_package_t;

struct cbm_python_packages {
    py_package_t *items; /* top-level packages, by name, then by directory */
    int count;
    CBMArena strings;
};

static int py_package_cmp_dir(const void *a, const void *b) {
    return strcmp(((const py_package_t *)a)->dir, ((const py_package_t *)b)->dir);
}

static int py_package_cmp(const void *a, const void *b) {
    int r = strcmp(((const py_package_t *)a)->name, ((const py_package_t *)b)->name);
    return r ? r : py_package_cmp_dir(a, b);
}

/* The directory of a package's __init__.py ("" at the repository root), or -1
 * when `rel_path` is another file. */
static int py_package_dir_len(const char *rel_path) {
    static const char init[] = "__init__.py";
    size_t len = rel_path ? strlen(rel_path) : 0;
    size_t init_len = sizeof(init) - 1;
    if (len < init_len || strcmp(rel_path + len - init_len, init) != 0) {
        return CBM_NOT_FOUND;
    }
    size_t dir_len = len - init_len;
    if (dir_len == 0) {
        return 0;
    }
    return rel_path[dir_len - 1] == '/' ? (int)dir_len - 1 : CBM_NOT_FOUND;
}

cbm_python_packages_t *cbm_python_packages_new(const cbm_file_info_t *files, int count) {
    int packages = 0;
    for (int i = 0; i < count; i++) {
        packages += py_package_dir_len(files[i].rel_path) >= 0;
    }
    if (packages == 0) {
        return NULL;
    }
    cbm_python_packages_t *t = cbm_alloc(CBM_MEM_CLASS_OTHER, sizeof(*t));
    py_package_t *all = cbm_alloc(CBM_MEM_CLASS_OTHER, (size_t)packages * sizeof(*all));
    if (!t || !all) {
        cbm_free(CBM_MEM_CLASS_OTHER, t);
        cbm_free(CBM_MEM_CLASS_OTHER, all);
        return NULL;
    }
    *t = (cbm_python_packages_t){.items = all};
    cbm_arena_init(&t->strings);
    int n = 0;
    for (int i = 0; i < count; i++) {
        int len = py_package_dir_len(files[i].rel_path);
        const char *dir =
            len >= 0 ? cbm_arena_strndup(&t->strings, files[i].rel_path, (size_t)len) : NULL;
        if (dir) {
            const char *slash = strrchr(dir, '/');
            all[n++] = (py_package_t){.name = slash ? slash + 1 : dir, .dir = dir};
        }
    }
    qsort(all, (size_t)n, sizeof(*all), py_package_cmp_dir);
    /* Top level: the parent directory is no package. The root itself has no
     * name an import could spell. */
    py_package_t *top = cbm_alloc(CBM_MEM_CLASS_OTHER, (size_t)packages * sizeof(*top));
    for (int i = 0; top && i < n; i++) {
        size_t parent_len = all[i].name == all[i].dir ? 0 : (size_t)(all[i].name - all[i].dir) - 1;
        py_package_t parent = {.dir = cbm_arena_strndup(&t->strings, all[i].dir, parent_len)};
        if (all[i].dir[0] && parent.dir &&
            !bsearch(&parent, all, (size_t)n, sizeof(*all), py_package_cmp_dir)) {
            top[t->count++] = all[i];
        }
    }
    cbm_free(CBM_MEM_CLASS_OTHER, all);
    t->items = top;
    if (t->count > 1) {
        qsort(top, (size_t)t->count, sizeof(*top), py_package_cmp);
    }
    return t;
}

void cbm_python_packages_free(cbm_python_packages_t *t) {
    if (t) {
        cbm_free(CBM_MEM_CLASS_OTHER, t->items);
        cbm_arena_destroy(&t->strings);
        cbm_free(CBM_MEM_CLASS_OTHER, t);
    }
}

/* The first package at or after (`name`, the first `len` bytes of `dir`). */
static int py_package_lower_bound(const cbm_python_packages_t *t, const char *name, const char *dir,
                                  size_t len) {
    int lo = 0;
    int hi = t->count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / PAIR_LEN;
        int r = strcmp(t->items[mid].name, name);
        r = r ? r : strncmp(t->items[mid].dir, dir, len);
        if (r < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* The directory of the top-level package `name` an absolute import of
 * `source_rel` means: a package whose parent directory is no package itself, so
 * that the parent is a source root (the repository root, src/, lib/, a
 * service's own directory). Of several the one nearest to the importing file,
 * which shares the most leading directories with it; NULL when two are equally
 * near. */
static const char *python_top_package(const cbm_python_packages_t *t, const char *source_rel,
                                      const char *name) {
    const char *slash = strrchr(source_rel, '/');
    size_t len = slash ? (size_t)(slash - source_rel) + 1 : 0;
    for (;;) {
        /* the packages of the name below the first `len` bytes of the path */
        int at = py_package_lower_bound(t, name, source_rel, len);
        bool found[PAIR_LEN];
        for (int k = 0; k < PAIR_LEN; k++) {
            found[k] = at + k < t->count && strcmp(t->items[at + k].name, name) == 0 &&
                       strncmp(t->items[at + k].dir, source_rel, len) == 0;
        }
        if (found[0]) {
            return found[1] ? NULL : t->items[at].dir;
        }
        if (len == 0) {
            return NULL;
        }
        len--; /* the slash */
        while (len > 0 && source_rel[len - 1] != '/') {
            len--;
        }
    }
}

char *cbm_pipeline_python_import_qn(const cbm_python_packages_t *packages, const char *project,
                                    const char *source_rel, const char *module_path) {
    char name[PKGMAP_PATH_BUF];
    size_t top_len = module_path ? strcspn(module_path, ". ") : 0;
    if (!packages || !project || !source_rel || top_len == 0 || top_len >= sizeof(name)) {
        return NULL;
    }
    snprintf(name, sizeof(name), "%.*s", (int)top_len, module_path);
    const char *dir = python_top_package(packages, source_rel, name);
    if (!dir) {
        return NULL;
    }
    const char *as = strstr(module_path, " as ");
    size_t rest = (as ? (size_t)(as - module_path) : strlen(module_path)) - top_len;
    char path[PKGMAP_PATH_BUF];
    int n = snprintf(path, sizeof(path), "%s%.*s", dir, (int)rest, module_path + top_len);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        return NULL;
    }
    for (char *c = path + strlen(dir); *c; c++) {
        *c = *c == '.' ? '/' : *c;
    }
    return cbm_pipeline_fqn_folder(project, path);
}

static char *format_import_key(char *local, size_t capacity, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int len = vsnprintf(local, capacity, fmt, args);
    va_end(args);
    if (len < 0) {
        return NULL;
    }
    if ((size_t)len < capacity) {
        return local;
    }
    size_t bytes = (size_t)len + SKIP_ONE;
    char *out = cbm_alloc(CBM_MEM_CLASS_OTHER, bytes);
    if (out) {
        va_start(args, fmt);
        vsnprintf(out, bytes, fmt, args);
        va_end(args);
    }
    return out;
}

/* A Python def or class declared inside a function body -- a closure, a
 * decorator's `wrapper`, a test's local class -- is a local of that function:
 * no import can name it. Its QN extends a Function/Method node's
 * (proj.tests.mock_inputs.inner.wrapper.mock_getpass.getpass), which is how it
 * is recognised; the symbol-name fallback bound `import getpass` to exactly
 * that def. Only an enclosing def of the SAME file counts: a package
 * __init__.py function can share a submodule's QN (poetry: layouts/__init__.py
 * `def layout` vs layouts/layout.py `class Layout`). Mirrors
 * cbm_registry_add_lang_in_module, which keeps the same symbols out of the call
 * resolver's short-name index.
 * A member of a class body (a method, a nested class) is no module attribute
 * either, so no import names it: under a src/ layout the module resolver
 * misses `from pkg import add_resource`, and the fallback bound it to a
 * same-named method of a class in another module of pkg (#3549). */
static bool import_candidate_is_python_local(const cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *cand) {
    const char *qn = cand->qualified_name;
    const char *slash = cand->file_path ? strrchr(cand->file_path, '/') : NULL;
    char local[CBM_SZ_512];
    size_t len = qn ? strlen(qn) : 0;
    if (!cand->file_path || len == 0 ||
        cbm_language_for_filename(slash ? slash + SKIP_ONE : cand->file_path) != CBM_LANG_PYTHON) {
        return false;
    }
    char *scope = import_text_copy(qn, len, local, sizeof(local));
    if (!scope) {
        return true; /* Cannot prove the candidate is importable. */
    }
    bool is_local = false;
    for (char *dot = strrchr(scope, '.'); dot; dot = strrchr(scope, '.')) {
        *dot = '\0';
        const cbm_gbuf_node_t *outer = cbm_gbuf_find_by_qn(gbuf, scope);
        if (outer && outer->label && outer->file_path &&
            strcmp(outer->file_path, cand->file_path) == 0 &&
            (strcmp(outer->label, "Function") == 0 || strcmp(outer->label, "Method") == 0 ||
             strcmp(outer->label, "Class") == 0)) {
            is_local = true;
            break;
        }
    }
    cbm_free(CBM_MEM_CLASS_OTHER, scope == local ? NULL : scope);
    return is_local;
}

static const char *path_leaf(const char *path) {
    const char *leaf = path;
    for (const char *p = path; p && *p; p++) {
        if (*p == '/' || *p == '\\') {
            leaf = p + 1;
        }
    }
    return leaf;
}

static bool node_in_php_file(const cbm_gbuf_node_t *n) {
    return n && n->file_path && cbm_language_for_filename(path_leaf(n->file_path)) == CBM_LANG_PHP;
}

static bool is_c_family_source(const char *source_rel) {
    if (!source_rel || !source_rel[0]) {
        return false;
    }
    static const char *exts[] = {".c", ".cc", ".cpp", ".cxx", ".c++",
                                 ".h", ".hh", ".hpp", ".hxx", NULL};
    for (const char **ext = exts; *ext; ext++) {
        size_t path_len = strlen(source_rel);
        size_t ext_len = strlen(*ext);
        if (path_len > ext_len && strcmp(source_rel + path_len - ext_len, *ext) == 0) {
            return true;
        }
    }
    return false;
}

/* Directory depth of a repo-relative path: how many directories sit above it. */
static int include_path_depth(const char *path) {
    int depth = 0;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            depth++;
        }
    }
    return depth;
}

/* Total order among nodes whose file path ends with the include path. The
 * by-name hits arrive in node-registration order, which under parallel
 * extraction is the workers' merge order and differs run to run; taking the
 * first hit made `#include <linux/device.h>` target include/linux/device.h in
 * one index of the kernel and tools/virtio/linux/device.h in the next (5,821
 * IMPORTS edges moved, and every CALLS edge resolved through those files'
 * import maps moved with them). The include names a file, so a File node
 * outranks a symbol declared in it; among files the least nested path wins
 * (include/ over tools/virtio/), then the smaller path, then the smaller QN
 * — a function of the candidate set alone (O9). */
static bool include_target_outranks(const cbm_gbuf_node_t *cand, const cbm_gbuf_node_t *best) {
    if (!best) {
        return true;
    }
    bool cand_file = strcmp(cand->label, "File") == 0;
    bool best_file = strcmp(best->label, "File") == 0;
    if (cand_file != best_file) {
        return cand_file;
    }
    int cd = include_path_depth(cand->file_path);
    int bd = include_path_depth(best->file_path);
    if (cd != bd) {
        return cd < bd;
    }
    int by_path = strcmp(cand->file_path, best->file_path);
    if (by_path != 0) {
        return by_path < 0;
    }
    return cand->qualified_name && best->qualified_name &&
           strcmp(cand->qualified_name, best->qualified_name) < 0;
}

static const cbm_gbuf_node_t *resolve_exact_file_node(const cbm_pipeline_ctx_t *ctx,
                                                      const char *file_path,
                                                      const char *source_file_qn) {
    if (!ctx || !file_path || !file_path[0]) {
        return NULL;
    }

    const char *leaf = path_leaf(file_path);
    if (!leaf || !leaf[0]) {
        return NULL;
    }

    char stem[PKGMAP_PATH_BUF];
    snprintf(stem, sizeof(stem), "%s", leaf);
    char *last_dot = strrchr(stem, '.');
    if (last_dot && last_dot != stem) {
        *last_dot = '\0';
    }

    const char *names[2] = {stem[0] ? stem : NULL, leaf};
    const cbm_gbuf_node_t *best = NULL;
    for (int ni = 0; ni < 2; ni++) {
        const char *name = names[ni];
        if (!name || !name[0]) {
            continue;
        }

        const cbm_gbuf_node_t **hits = NULL;
        int hit_count = 0;
        if (cbm_gbuf_find_by_name(ctx->gbuf, name, &hits, &hit_count) != 0 || !hits) {
            continue;
        }

        for (int i = 0; i < hit_count; i++) {
            const cbm_gbuf_node_t *cand = hits[i];
            if (!cand || !cand->file_path) {
                continue;
            }

            /* Tie-breaker: Ensure the candidate's actual file_path ends with the
             * specific include path requested (e.g., 'a/util.h' instead of just 'util.h'). */
            if (!ends_with(cand->file_path, file_path)) {
                continue;
            }

            if (!cand->label || !import_targetable_label(cand->label)) {
                continue;
            }
            if (source_file_qn && cand->qualified_name &&
                strcmp(cand->qualified_name, source_file_qn) == 0) {
                continue;
            }
            if (include_target_outranks(cand, best)) {
                best = cand;
            }
        }
    }
    return best;
}

static const cbm_gbuf_node_t *resolve_header_include(const cbm_pipeline_ctx_t *ctx,
                                                     const char *source_rel,
                                                     const char *source_file_qn,
                                                     const char *module_path) {
    if (!is_c_family_source(source_rel)) {
        return NULL;
    }

    const char *base = module_path;
    if (base[0] == '.' && base[1] == '/') {
        base += 2;
    }

    const cbm_gbuf_node_t *exact = resolve_exact_file_node(ctx, base, source_file_qn);
    if (exact) {
        return exact;
    }

    if (strrchr(source_rel, '/')) {
        char *candidate = build_entry_path(source_rel, base);
        exact = resolve_exact_file_node(ctx, candidate, source_file_qn);
        cbm_free(CBM_MEM_CLASS_OTHER, candidate);
    }

    return exact;
}

static bool explicit_relative_path(const char *p) {
    return strncmp(p, "./", PAIR_LEN) == 0 || strncmp(p, "../", PAIR_LEN + SKIP_ONE) == 0;
}

enum { SIBLING_MAX_CANDS = 4 };

/* The paths resolve_sibling_file tries for module_path, relative to the
 * importer's directory `dir`, in priority order. Returns how many it wrote. */
static int sibling_file_candidates(const char *dir, const char *module_path, char *cands,
                                   size_t stride) {
    int ncand = 0;
    const char *sep = dir[0] ? "/" : "";
    const char *base = module_path;
    /* Skip a leading "./". */
    if (strncmp(base, "./", PAIR_LEN) == 0) {
        base += PAIR_LEN;
    }
    const char *slash = strrchr(base, '/');
    /* 1. Direct sibling: dir/<module_path>. */
    snprintf(cands + (size_t)ncand++ * stride, stride, "%s%s%s", dir, sep, base);
    /* 2. SCSS partial: dir/[subdir/]_<basename>.scss (underscore-prefixed). */
    {
        const char *bn = slash ? slash + SKIP_ONE : base;
        if (bn[0] != '_') {
            size_t dir_len = strlen(dir) + strlen(sep);
            size_t subdir_len = slash && slash > base ? (size_t)(bn - base) : 0;
            char *partial = cands + (size_t)ncand++ * stride;
            memcpy(partial, cands, dir_len + subdir_len);
            size_t prefix = dir_len + subdir_len;
            snprintf(partial + prefix, stride - prefix, "_%s.scss", bn);
        }
    }
    /* 3. Meson subdir: dir/<module_path>/meson.build. */
    snprintf(cands + (size_t)ncand++ * stride, stride, "%s%s%s/meson.build", dir, sep, base);
    /* 4. Basename sibling: dir/<basename(module_path)>.  Covers include paths
     *    that carry a non-relative prefix (Hyprlang `source = ~/.config/.../x.conf`,
     *    absolute include paths) but reference a file sitting beside the importer.
     *    An explicit `./` or `../` path names one location, which Strategy 1c
     *    resolves exactly; its basename beside the importer is another file (#2797). */
    if (slash && slash[SKIP_ONE] && !explicit_relative_path(module_path)) {
        snprintf(cands + (size_t)ncand++ * stride, stride, "%s%s%s", dir, sep, slash + SKIP_ONE);
    }
    return ncand;
}

/* Resolve a sibling-file import: a bare path/name (no leading "./") that names
 * a file relative to the importer's directory.  This covers build/markup
 * grammars whose import string is a sibling filename or directory rather than a
 * dotted module path:
 *   - SCSS  `@use 'vars'`              → sibling `_vars.scss` (partial underscore)
 *   - Just  `import 'common.just'`     → sibling `common.just`
 *   - BitBake `require mypackage.inc`  → sibling `mypackage.inc`
 *   - Meson `subdir('lib')`            → `lib/meson.build`
 *   - func  `#include "utils.fc"`      → sibling `utils.fc`
 *   - Pony  `use "util"`               → sibling `util.pony`
 * Builds a path relative to source_rel's directory, then looks up the resulting
 * File/Module-node QN (extension is stripped by fqn_module).  Returns a borrowed
 * node or NULL.  Several filename conventions are tried in turn. */
static const cbm_gbuf_node_t *resolve_sibling_file(const cbm_pipeline_ctx_t *ctx,
                                                   const char *source_rel,
                                                   const char *source_file_qn,
                                                   const char *module_path, bool php_only) {
    if (!module_path || !module_path[0]) {
        return NULL;
    }
    /* Directory of the importing file (empty for repo-root files). */
    char *dir = path_dirname(source_rel ? source_rel : "");
    if (!dir) {
        return NULL;
    }

    size_t dir_len = strlen(dir);
    size_t spec_bytes = strlen(module_path) + sizeof("//meson.build");
    if (dir_len > SIZE_MAX - spec_bytes) {
        cbm_free(CBM_MEM_CLASS_OTHER, dir);
        return NULL;
    }
    size_t stride = dir_len + spec_bytes;
    char local[SIBLING_MAX_CANDS * PKGMAP_PATH_BUF];
    char *cands = stride <= PKGMAP_PATH_BUF
                      ? local
                      : cbm_calloc_array(CBM_MEM_CLASS_OTHER, SIBLING_MAX_CANDS, stride);
    if (!cands) {
        cbm_free(CBM_MEM_CLASS_OTHER, dir);
        return NULL;
    }
    int ncand = sibling_file_candidates(dir, module_path, cands, stride);
    cbm_free(CBM_MEM_CLASS_OTHER, dir);

    const cbm_gbuf_node_t *found = NULL;
    for (int i = 0; i < ncand; i++) {
        char *qn =
            cbm_pipeline_fqn_repo_module(ctx->project_name, cands + (size_t)i * stride, false);
        if (!qn) {
            continue;
        }
        const cbm_gbuf_node_t *n = cbm_gbuf_find_named_by_qn(ctx->gbuf, qn);
        free(qn);
        if (n && (!php_only || node_in_php_file(n)) && import_targetable_label(n->label) &&
            (!source_file_qn || !n->qualified_name ||
             strcmp(n->qualified_name, source_file_qn) != 0)) {
            found = n;
            break;
        }
    }
    cbm_free(CBM_MEM_CLASS_OTHER, cands == local ? NULL : cands);
    return found;
}

/* Join a path from the source file's directory without allocating it. */
static bool join_source_dir(const char *source_rel, const char *path, char *out, size_t cap) {
    char dir[CBM_SZ_4K];
    const char *slash = strrchr(source_rel, '/');
    size_t len = slash ? (size_t)(slash - source_rel) : 0;
    if (len >= sizeof(dir)) {
        return false;
    }
    memcpy(dir, source_rel, len);
    dir[len] = '\0';
    return cbm_repo_rel_join(dir, path, out, cap);
}

static bool relative_import_path(const char *source_rel, const char *module_path, char *out,
                                 size_t cap) {
    return source_rel && module_path && explicit_relative_path(module_path) &&
           join_source_dir(source_rel, module_path, out, cap);
}

/* The File an explicit relative import (`./x`, `../x`) names exactly, for
 * files whose File QN differs from the module QN Strategy 1 tries
 * (`../styles/global.css`, `../layouts/Layout.astro`, #2558). */
static const cbm_gbuf_node_t *resolve_relative_file(const cbm_pipeline_ctx_t *ctx,
                                                    const char *source_rel, const char *module_path,
                                                    bool php_only) {
    char path[CBM_PATH_ALIAS_RESULT_MAX];
    if (!relative_import_path(source_rel, module_path, path, sizeof(path))) {
        return NULL;
    }
    const cbm_gbuf_node_t *file = cbm_pipeline_file_node(ctx->gbuf, ctx->project_name, path);
    return file && (!php_only || node_in_php_file(file)) ? file : NULL;
}

/* Python/TS from-import of a member: module_path is often "pkg.mod.symbol"
 * while module resolution lands on the Module node "pkg.mod". Prefer the
 * member Function/Class when it exists — required for `from M import f as g`
 * so CALLS can import_map to f (local_name g ≠ f). */
static const cbm_gbuf_node_t *prefer_import_member(const cbm_pipeline_ctx_t *ctx,
                                                   const CBMImport *imp,
                                                   const cbm_gbuf_node_t *target, bool php_only) {
    if (!target->label ||
        (strcmp(target->label, "Module") != 0 && strcmp(target->label, "File") != 0)) {
        return target;
    }
    char symbuf[256];
    size_t len;
    const char *spelled = import_candidate_symbol(imp->module_path, &len);
    char *sym = spelled ? import_text_copy(spelled, len, symbuf, sizeof(symbuf)) : NULL;
    const char *mod_tail =
        import_last_segment(target->qualified_name ? target->qualified_name : "");
    const cbm_gbuf_node_t *member = NULL;
    if (sym && strcmp(sym, "*") != 0 && strcmp(mod_tail, sym) != 0) {
        char key[PKGMAP_QN_BUF + sizeof(symbuf)];
        char *qn = format_import_key(key, sizeof(key), "%s.%s", target->qualified_name, sym);
        member = qn ? cbm_gbuf_find_named_by_qn(ctx->gbuf, qn) : NULL;
        cbm_free(CBM_MEM_CLASS_OTHER, qn == key ? NULL : qn);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, sym == symbuf ? NULL : sym);
    if (member && (!php_only || node_in_php_file(member)) &&
        import_targetable_label(member->label) && strcmp(member->label, "Module") != 0 &&
        strcmp(member->label, "File") != 0) {
        return member;
    }
    return target;
}

/* ── ECMAScript import specifiers ─────────────────────────────────── */

/* Importing-file languages whose imports are ECMAScript module specifiers:
 * the script languages and the markup hosts that embed their scripts. */
static bool es_module_importer(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_JAVASCRIPT:
    case CBM_LANG_TYPESCRIPT:
    case CBM_LANG_TSX:
    case CBM_LANG_ARKTS:
    case CBM_LANG_HTML:
    case CBM_LANG_VUE:
    case CBM_LANG_SVELTE:
    case CBM_LANG_ASTRO:
        return true;
    default:
        return false;
    }
}

/* Node's built-in modules and their documented sub-paths, which a bare
 * specifier names without the `node:` scheme. */
bool cbm_pipeline_node_builtin_module(const char *spec) {
    static const char builtins[] =
        "|assert|assert/strict|async_hooks|buffer|child_process|cluster|console|constants|crypto"
        "|dgram|diagnostics_channel|dns|dns/promises|domain|events|fs|fs/promises|http|http2"
        "|https|inspector|inspector/promises|module|net|os|path|path/posix|path/win32|perf_hooks"
        "|process|punycode|querystring|readline|readline/promises|repl|stream|stream/consumers"
        "|stream/promises|stream/web|string_decoder|sys|timers|timers/promises|tls|trace_events"
        "|tty|url|util|util/types|v8|vm|wasi|worker_threads|zlib|";
    char key[CBM_SZ_64];
    int n = snprintf(key, sizeof(key), "|%s|", spec);
    return n > 0 && (size_t)n < sizeof(key) && strstr(builtins, key) != NULL;
}

/* `node:fs`, `npm:x`, `jsr:@std/path`, `https://...`: a URL scheme names no
 * file of the tree. Two characters at least, so a drive letter never counts. */
static bool es_specifier_has_scheme(const char *spec) {
    if (!isalpha((unsigned char)spec[0])) {
        return false;
    }
    size_t i = SKIP_ONE;
    while (isalnum((unsigned char)spec[i]) || spec[i] == '+' || spec[i] == '-' || spec[i] == '.') {
        i++;
    }
    return spec[i] == ':' && i >= PAIR_LEN;
}

/* The package a bare specifier names, `@scope/name` or `name`, without its
 * sub-path. False when the specifier has no package shape. */
static bool es_specifier_package(const char *spec, char *out, size_t cap) {
    if (spec[0] == '\0' || spec[0] == '/' || spec[0] == '.' || spec[0] == '#') {
        return false;
    }
    const char *end = strchr(spec, '/');
    if (spec[0] == '@') {
        if (!end || end[SKIP_ONE] == '\0') {
            return false;
        }
        end = strchr(end + SKIP_ONE, '/');
    }
    size_t len = end ? (size_t)(end - spec) : strlen(spec);
    if (len == 0 || len >= cap) {
        return false;
    }
    memcpy(out, spec, len);
    out[len] = '\0';
    return true;
}

typedef enum {
    ES_SPECIFIER_OTHER = 0, /* a bare specifier without evidence either way */
    ES_SPECIFIER_TREE_PATH, /* one file of the tree */
    ES_SPECIFIER_EXTERNAL,  /* a module outside the tree */
} es_specifier_t;

/* A bundler query on the basename (`./worker.ts?worker`, `~/a.svg?raw`) is
 * no part of the path; a `?` in a folder name is. */
static void cut_basename_query(char *path) {
    char *slash = strrchr(path, '/');
    char *query = strchr(slash ? slash + SKIP_ONE : path, '?');
    if (query) {
        *query = '\0';
    }
}

/* What an ES import specifier names. TREE_PATH: one file of the tree, by an
 * explicit relative path or a tsconfig/jsconfig alias (paths or baseUrl),
 * read as cbm_pipeline_resolve_module reads them; `path` receives that
 * repository path (empty when it has none). EXTERNAL: a module outside the
 * tree, by a URL scheme (checked before the aliases, whose baseUrl rule would
 * read `node:fs/promises` as a path), a Node builtin or a registry dependency
 * some package.json declares, unless a package of the tree has that name.
 * OTHER: a bare specifier without such evidence (a bundler's module
 * directories can still make it a project path). */
static es_specifier_t es_specifier_kind(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                        const char *spec, char *path, size_t cap) {
    path[0] = '\0';
    if (explicit_relative_path(spec) || strcmp(spec, ".") == 0 || strcmp(spec, "..") == 0) {
        if (!relative_import_path(source_rel, spec, path, cap)) {
            path[0] = '\0';
        }
        cut_basename_query(path);
        return ES_SPECIFIER_TREE_PATH;
    }
    if (es_specifier_has_scheme(spec)) {
        return ES_SPECIFIER_EXTERNAL;
    }
    if (ctx->path_aliases && source_rel) {
        const cbm_path_alias_map_t *amap =
            cbm_path_alias_find_for_file(ctx->path_aliases, source_rel);
        if (amap && cbm_path_alias_resolve_into(amap, spec, path, cap)) {
            cut_basename_query(path);
            return ES_SPECIFIER_TREE_PATH;
        }
        path[0] = '\0';
    }
    char package[PKGMAP_PATH_BUF];
    if (!es_specifier_package(spec, package, sizeof(package))) {
        return ES_SPECIFIER_OTHER;
    }
    const CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (pkgmap && cbm_ht_has(pkgmap, package)) {
        return ES_SPECIFIER_OTHER; /* a package of the tree */
    }
    if (cbm_pipeline_node_builtin_module(spec) || pkgmap_declares_npm_dependency(pkgmap, package)) {
        return ES_SPECIFIER_EXTERNAL;
    }
    return ES_SPECIFIER_OTHER;
}

bool cbm_pipeline_es_tree_path(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                               const char *specifier, char *path, size_t cap) {
    return es_specifier_kind(ctx, source_rel, specifier, path, cap) == ES_SPECIFIER_TREE_PATH &&
           path[0] != '\0';
}

/* The Module a module loader finds for `path`: path plus a script
 * extension, then path/index plus one. Looked up by the Module node's name,
 * which is its file path, so a directory whose QN segment is not its name
 * (`.vitepress` keeps its dot in the path, not in the Module QN) resolves
 * too. */
static const cbm_gbuf_node_t *es_module_for_path(const cbm_pipeline_ctx_t *ctx, const char *path) {
    static const char suffixes[] = ".ts|.tsx|.mts|.cts|.js|.jsx|.mjs|.cjs|/index.ts|/index.tsx|/"
                                   "index.js|/index.jsx|/index.mjs";
    char candidate[CBM_PATH_ALIAS_RESULT_MAX];
    for (const char *s = suffixes; *s;) {
        const char *bar = strchr(s, '|');
        int slen = bar ? (int)(bar - s) : (int)strlen(s);
        int w = snprintf(candidate, sizeof(candidate), "%s%.*s", path, slen, s);
        s = bar ? bar + SKIP_ONE : s + slen;
        if (w <= 0 || (size_t)w >= sizeof(candidate)) {
            continue;
        }
        const cbm_gbuf_node_t **hits = NULL;
        int count = 0;
        if (cbm_gbuf_find_by_name(ctx->gbuf, candidate, &hits, &count) != 0 || !hits) {
            continue;
        }
        for (int h = 0; h < count; h++) {
            const cbm_gbuf_node_t *n = hits[h];
            if (n && n->label && strcmp(n->label, "Module") == 0 && n->file_path &&
                strcmp(n->file_path, candidate) == 0) {
                return n;
            }
        }
    }
    return NULL;
}

/* The node of the one file an ES tree-path specifier names at `path`, once
 * Strategy 1 found none: for an explicit relative path, the module of the
 * file at exactly that path (`./App.vue`, whose Module QN drops the
 * extension Strategy 1 keeps) or that file's File node (Strategy 1c); then,
 * for any tree path, the module a loader finds for it by extension or index
 * file. Nothing else. */
static const cbm_gbuf_node_t *resolve_es_tree_file(const cbm_pipeline_ctx_t *ctx,
                                                   const char *source_rel,
                                                   const char *source_file_qn, const CBMImport *imp,
                                                   const char *path) {
    if (!path[0]) {
        return NULL;
    }
    if (explicit_relative_path(imp->module_path)) {
        const cbm_gbuf_node_t *sibling =
            resolve_sibling_file(ctx, source_rel, source_file_qn, imp->module_path, false);
        if (sibling && sibling->file_path && strcmp(sibling->file_path, path) == 0) {
            return sibling;
        }
        const cbm_gbuf_node_t *file =
            resolve_relative_file(ctx, source_rel, imp->module_path, false);
        if (file) {
            return file;
        }
    }
    const cbm_gbuf_node_t *module = es_module_for_path(ctx, path);
    return module ? prefer_import_member(ctx, imp, module, false) : NULL;
}

/* ── PHP PSR-4 class imports (#1186) ──────────────────────────────── */

typedef enum {
    PSR4_NOT_APPLICABLE = 0, /* no composer psr-4 prefix covers the import */
    PSR4_RESOLVED,           /* the class file exists: *out is its File node */
    PSR4_UNRESOLVED,         /* a prefix covers it but no class file exists */
} psr4_outcome_t;

/* The File node at exactly `rel_path`, or NULL. Looked up through the name
 * index (File nodes are named by basename) and matched on the full path, so
 * a same-named file in another directory never qualifies. */
static const cbm_gbuf_node_t *psr4_file_node(const cbm_gbuf_t *gbuf, const char *rel_path) {
    const cbm_gbuf_node_t **hits = NULL;
    int hit_count = 0;
    if (cbm_gbuf_find_by_name(gbuf, path_leaf(rel_path), &hits, &hit_count) != 0 || !hits) {
        return NULL;
    }
    for (int i = 0; i < hit_count; i++) {
        const cbm_gbuf_node_t *n = hits[i];
        if (n && n->label && strcmp(n->label, "File") == 0 && n->file_path &&
            strcmp(n->file_path, rel_path) == 0) {
            return n;
        }
    }
    return NULL;
}

static const cbm_gbuf_node_t *psr4_class_file(const cbm_gbuf_t *gbuf, const char *dir,
                                              const char *suffix, const char *source_file_qn) {
    char local[PKGMAP_PATH_BUF];
    char *rel =
        format_import_key(local, sizeof(local), "%s%s%s.php", dir, dir[0] ? "/" : "", suffix);
    if (!rel) {
        return NULL;
    }
    for (char *p = rel; *p; p++) {
        if (*p == '\\') {
            *p = '/';
        }
    }
    const cbm_gbuf_node_t *file = psr4_file_node(gbuf, rel);
    cbm_free(CBM_MEM_CLASS_OTHER, rel == local ? NULL : rel);
    return file && (!source_file_qn || !file->qualified_name ||
                    strcmp(file->qualified_name, source_file_qn) != 0)
               ? file
               : NULL;
}

/* Resolve a PHP class import `use A\B\C;` the way composer's PSR-4 autoloader
 * does: for every autoload.psr-4 prefix covering the name, longest first, the
 * class lives in exactly <prefix-dir>/<rest>.php with sub-namespaces as
 * subdirectories; the first existing file wins. When a prefix covers the name
 * but no such file exists the import is UNRESOLVED: it must never fall through
 * to the namespace bucket, which binds it to whichever file of the namespace
 * came first. `use function` / `use const` name namespace members, not class
 * files, so they are not applicable. */
static psr4_outcome_t resolve_php_psr4_class(const cbm_gbuf_t *gbuf, const char *source_file_qn,
                                             const CBMImport *imp, const cbm_gbuf_node_t **out) {
    *out = NULL;
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (!pkgmap || imp->kind != CBM_IMPORT_KIND_DEFAULT) {
        return PSR4_NOT_APPLICABLE;
    }
    const char *name = imp->module_path;
    if (name[0] == '\\') {
        name++; /* fully qualified `use \App\X;` */
    }
    if (!strchr(name, '\\')) {
        return PSR4_NOT_APPLICABLE;
    }
    char local[PKGMAP_PATH_BUF];
    size_t name_len = strlen(name);
    char *key = import_text_copy(name, name_len, local, sizeof(local));
    if (!key) {
        return PSR4_UNRESOLVED;
    }
    bool covered = false;
    /* Right to left: each '\' ends a candidate prefix, longest first. */
    for (size_t cut = name_len - SKIP_ONE; cut > 0; cut--) {
        if (name[cut - SKIP_ONE] != '\\') {
            continue;
        }
        key[cut] = '\0';
        const char *dir = (const char *)cbm_ht_get(pkgmap, key);
        key[cut] = name[cut];
        if (!dir) {
            continue;
        }
        covered = true;
        *out = psr4_class_file(gbuf, dir, name + cut, source_file_qn);
        if (*out) {
            break;
        }
    }
    cbm_free(CBM_MEM_CLASS_OTHER, key == local ? NULL : key);
    if (*out) {
        return PSR4_RESOLVED;
    }
    return covered ? PSR4_UNRESOLVED : PSR4_NOT_APPLICABLE;
}

/* ── Scala top-level index ───────────────────────────────────────── */

/* The two File nodes with the lexicographically smallest QNs declaring a
 * package, borrowed from the graph buffer. The smallest is the `import pkg._`
 * target on every platform regardless of directory-walk order; the runner-up
 * serves when the smallest is the importing file itself. */
typedef struct {
    const cbm_gbuf_node_t *first;
    const cbm_gbuf_node_t *second; /* NULL for a single-file package */
} scala_package_files_t;

/* One file that declares a top-level name; a name can have several (a Kotlin
 * `expect` and its `actual`s, two modules of a build). */
typedef struct declaring_file {
    const cbm_gbuf_node_t *file;
    struct declaring_file *next;
} declaring_file_t;

struct cbm_scala_index {
    CBMHashTable *symbols;  /* "pkg.Name" → node, or &scala_toplevel_ambiguous */
    CBMHashTable *packages; /* "pkg" → scala_package_files_t */
    /* "pkg.Name" → declaring_file_t, for Java and Kotlin importers; and
     * ":pkg" → the .proto files whose classes are generated into pkg. Its keys
     * and entries live in `arena` */
    CBMHashTable *declaring;
    CBMArena arena;
};

/* Marker value in the Scala top-level index: two files of a split package
 * declare different top-level symbols under the same name, so an import of
 * that name is ambiguous and must not bind. */
static const cbm_gbuf_node_t scala_toplevel_ambiguous;

static const cbm_gbuf_node_t *scala_toplevel_lookup(const cbm_scala_index_t *scala_index, char *key,
                                                    char *member_dot) {
    if (!scala_index || !scala_index->symbols) {
        return NULL;
    }
    if (member_dot) {
        *member_dot = '\0';
    }
    const cbm_gbuf_node_t *node = cbm_ht_get(scala_index->symbols, key);
    if (member_dot) {
        *member_dot = '.';
    }
    return node == &scala_toplevel_ambiguous ? NULL : node;
}

/* `import pkg._` binds the package itself: its smallest declaring file, or
 * the runner-up when that is the importer. */
static const cbm_gbuf_node_t *scala_package_file(const cbm_scala_index_t *scala_index,
                                                 const char *package, const char *source_file_qn) {
    if (!scala_index || !scala_index->packages) {
        return NULL;
    }
    const scala_package_files_t *pf = cbm_ht_get(scala_index->packages, package);
    if (!pf) {
        return NULL;
    }
    const cbm_gbuf_node_t *pick = pf->first;
    if (source_file_qn && pick && strcmp(pick->qualified_name, source_file_qn) == 0) {
        pick = pf->second;
    }
    return pick;
}

/* Scala source packages are independent of the repository layout. Resolve the
 * longest declared package prefix first, then the imported top-level symbol
 * through the (package, name) index, then an optional member under that
 * owner's QN. Every step fails closed: generic suffix fallback is unsafe for
 * JVM FQNs because common names such as api/get/app occur throughout a
 * monorepo, and a member import that binds the owner instead would turn
 * `member()` into a CALLS edge to the owner class via resolve_import_map. */
static const cbm_gbuf_node_t *scala_import_member(const cbm_gbuf_t *gbuf, const char *owner_qn,
                                                  const char *member) {
    static const char *const scopes[] = {CBM_SCALA_OBJECT_QN_SUFFIX, ""};
    for (size_t i = 0; i < sizeof(scopes) / sizeof(scopes[0]); i++) {
        char local[CBM_SZ_512];
        char *qn = format_import_key(local, sizeof(local), "%s%s.%s", owner_qn, scopes[i], member);
        const cbm_gbuf_node_t *node = qn ? cbm_gbuf_find_named_by_qn(gbuf, qn) : NULL;
        cbm_free(CBM_MEM_CLASS_OTHER, qn == local ? NULL : qn);
        if (node && node->label && import_targetable_label(node->label)) {
            return node;
        }
    }
    return NULL;
}

/* Probe each package prefix as written, restoring the separator for the
 * subsequent top-level symbol lookup. */
static char *scala_import_package_end(char *full, size_t len, const CBMHashTable *namespaces) {
    for (char *end = full + len; end > full;) {
        if (*--end != '.') {
            continue;
        }
        *end = '\0';
        bool declared = cbm_ht_has(namespaces, full);
        *end = '.';
        if (declared) {
            return end;
        }
    }
    return NULL;
}

static const cbm_gbuf_node_t *resolve_scala_import_key(const cbm_gbuf_t *gbuf, char *full,
                                                       size_t len, bool wildcard,
                                                       const char *source_file_qn,
                                                       const CBMHashTable *namespace_map,
                                                       const cbm_scala_index_t *scala_index) {
    if (wildcard && cbm_ht_has(namespace_map, full)) {
        return scala_package_file(scala_index, full, source_file_qn);
    }
    char *package_end = scala_import_package_end(full, len, namespace_map);
    if (!package_end || package_end[1] == '.') {
        return NULL;
    }
    char *member_dot = strchr(package_end + 1, '.');
    const cbm_gbuf_node_t *owner = scala_toplevel_lookup(scala_index, full, member_dot);
    if (!owner || !owner->qualified_name) {
        return NULL;
    }
    if (wildcard || !member_dot) {
        return owner;
    }
    /* The qualified member can live on a companion object. */
    return scala_import_member(gbuf, owner->qualified_name, member_dot + 1);
}

static const cbm_gbuf_node_t *resolve_scala_namespace_import(const cbm_pipeline_ctx_t *ctx,
                                                             const char *source_file_qn,
                                                             const CBMImport *imp,
                                                             const CBMHashTable *namespace_map,
                                                             const cbm_scala_index_t *scala_index) {
    if (!namespace_map || !imp || !imp->module_path || !imp->module_path[0]) {
        return NULL;
    }
    char local[PKGMAP_PATH_BUF];
    size_t len = strlen(imp->module_path);
    char *full = import_text_copy(imp->module_path, len, local, sizeof(local));
    if (!full) {
        return NULL;
    }
    for (char *p = full; *p; p++) {
        if (*p == '\\' || *p == ':' || *p == '/') {
            *p = '.';
        }
    }
    while (len > 0 && (full[len - 1] == '*' || full[len - 1] == '.')) {
        full[--len] = '\0';
    }
    bool wildcard = imp->local_name && strcmp(imp->local_name, "*") == 0;
    const cbm_gbuf_node_t *hit = resolve_scala_import_key(
        ctx->gbuf, full, len, wildcard, source_file_qn, namespace_map, scala_index);
    cbm_free(CBM_MEM_CLASS_OTHER, full == local ? NULL : full);
    return hit;
}

/* Scala `package` clauses are resolved only by the fail-closed resolver above.
 * Letting them feed the generic first-declaring-file walk would bind Java or
 * Kotlin imports of a shared package prefix to an arbitrary Scala file. */
static bool path_is_scala(const char *path) {
    const char *base = path;
    for (const char *p = base; *p; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + SKIP_ONE;
        }
    }
    return cbm_language_for_filename(base) == CBM_LANG_SCALA;
}

static bool declaring_file_is_scala(const cbm_gbuf_node_t *node) {
    return node && node->file_path && path_is_scala(node->file_path);
}

static bool psr4_class_label(const char *label) {
    return label && (strcmp(label, "Class") == 0 || strcmp(label, "Interface") == 0 ||
                     strcmp(label, "Trait") == 0 || strcmp(label, "Enum") == 0);
}

/* The QN of `member` on the class `cls` defined in `file_path`, or NULL when
 * that file defines no such class or the class has no such member. */
static const char *psr4_member_in_file(const cbm_gbuf_t *gbuf, const char *file_path,
                                       const char *cls, const char *member) {
    const cbm_gbuf_node_t **hits = NULL;
    int hit_count = 0;
    if (cbm_gbuf_find_by_name(gbuf, cls, &hits, &hit_count) != 0 || !hits) {
        return NULL;
    }
    for (int i = 0; i < hit_count; i++) {
        const cbm_gbuf_node_t *c = hits[i];
        if (!c || !psr4_class_label(c->label) || !c->qualified_name || !c->file_path ||
            strcmp(c->file_path, file_path) != 0) {
            continue;
        }
        char qn[CBM_SZ_1K];
        int w = snprintf(qn, sizeof(qn), "%s.%s", c->qualified_name, member);
        if (w <= 0 || (size_t)w >= sizeof(qn)) {
            return NULL;
        }
        const cbm_gbuf_node_t *m = cbm_gbuf_find_named_by_qn(gbuf, qn);
        return m ? m->qualified_name : NULL;
    }
    return NULL;
}

cbm_psr4_member_t cbm_pipeline_psr4_member_qn(const cbm_gbuf_t *gbuf, const char *class_fqn,
                                              const char *member, const char **out_qn) {
    *out_qn = NULL;
    if (!gbuf || !class_fqn || !member || !member[0]) {
        return CBM_PSR4_MEMBER_NOT_COVERED;
    }
    const CBMImport imp = {.module_path = class_fqn, .kind = CBM_IMPORT_KIND_DEFAULT};
    const cbm_gbuf_node_t *file = NULL;
    psr4_outcome_t placed = resolve_php_psr4_class(gbuf, NULL, &imp, &file);
    if (placed == PSR4_NOT_APPLICABLE) {
        return CBM_PSR4_MEMBER_NOT_COVERED;
    }
    /* Covered from here on: composer would load this file or none, so a
     * missing file, class or member leaves the member unresolved. */
    if (placed != PSR4_RESOLVED || !file->file_path) {
        return CBM_PSR4_MEMBER_UNRESOLVED;
    }
    const char *cls = strrchr(class_fqn, '\\');
    cls = cls ? cls + SKIP_ONE : class_fqn;
    *out_qn = psr4_member_in_file(gbuf, file->file_path, cls, member);
    return *out_qn ? CBM_PSR4_MEMBER_RESOLVED : CBM_PSR4_MEMBER_UNRESOLVED;
}

/* A kustomization entry naming a remote base -- a URL, a go-getter host path,
 * an ssh remote or a `?ref=` pin -- lies outside the repository. */
static bool kustomize_remote_entry(const char *entry) {
    static const char *const hosts[] = {"github.com/", "gitlab.com/", "bitbucket.org/", "git@",
                                        NULL};
    if (strstr(entry, "://") || strstr(entry, "?ref=") || strstr(entry, ".git/")) {
        return true;
    }
    for (int i = 0; hosts[i]; i++) {
        if (strncmp(entry, hosts[i], strlen(hosts[i])) == 0) {
            return true;
        }
    }
    return false;
}

static bool kustomize_file_label(const char *label) {
    return label && (strcmp(label, "Module") == 0 || strcmp(label, "File") == 0);
}

/* The Folder of a directory entry: plain, or `proj.pkg.base/` when a file
 * beside it shares the stem (cbm_stem_marks_t). */
static const cbm_gbuf_node_t *kustomize_folder(const cbm_pipeline_ctx_t *ctx, const char *path) {
    char *fqn = cbm_pipeline_fqn_repo_folder(ctx->project_name, path);
    if (!fqn) {
        return NULL;
    }
    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(ctx->gbuf, fqn);
    if (!n || !n->label || strcmp(n->label, "Folder") != 0) {
        char marked[PKGMAP_QN_BUF];
        int len = snprintf(marked, sizeof(marked), "%s/", fqn);
        n = len > 0 && (size_t)len < sizeof(marked) ? cbm_gbuf_find_by_qn(ctx->gbuf, marked) : NULL;
    }
    free(fqn);
    return n && n->label && strcmp(n->label, "Folder") == 0 ? n : NULL;
}

/* A kustomization entry is a path relative to the kustomization's own
 * directory -- a manifest file or a directory -- or a remote base; it never
 * names a symbol. Resolve it exactly or not at all: the name-guess strategies
 * bound a remote base's URL segment `deploy` to a shell function, component
 * paths to Go structs, and an entry's basename to a same-named file beside
 * the importer. */
static const cbm_gbuf_node_t *resolve_kustomize_entry(const cbm_pipeline_ctx_t *ctx,
                                                      const char *source_rel, const char *entry) {
    if (!entry[0] || kustomize_remote_entry(entry)) {
        return NULL;
    }
    /* "x.yaml" and "./x.yaml" name the same file; make every entry relative. */
    bool dotted = entry[0] == '.' && (entry[1] == '/' || (entry[1] == '.' && entry[2] == '/'));
    char rel[CBM_SZ_4K + PAIR_LEN];
    int len = snprintf(rel, sizeof(rel), "%s%s", dotted ? "" : "./", entry);
    if (len < 0 || (size_t)len >= sizeof(rel))
        return NULL;
    char *path = cbm_pipeline_resolve_relative_import(source_rel, rel);
    if (!path) {
        return NULL;
    }
    const cbm_gbuf_node_t *found = NULL;
    char *qn = cbm_pipeline_fqn_repo_module(ctx->project_name, path, false);
    const cbm_gbuf_node_t *n = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
    free(qn);
    /* The Module must be the entry's own file: a directory entry `base`
     * beside `base.yaml` shares its module QN but names the directory. */
    if (n && kustomize_file_label(n->label) && n->file_path && strcmp(n->file_path, path) == 0) {
        found = n;
    } else {
        found = kustomize_folder(ctx, path);
    }
    free(path);
    return found;
}

/* The first import-targetable node the module path in `work` names, trying
 * successively shorter parent paths while a cut keeps at least `keep` bytes
 * (Strategy 4 below, and the Rust crate tree). rust_tree: `work` is a
 * repository path inside a Rust crate, naming work.rs or work/mod.rs
 * directly, so no module resolver is involved. */
static const cbm_gbuf_node_t *resolve_module_prefixes(const cbm_pipeline_ctx_t *ctx,
                                                      const char *source_rel,
                                                      const char *source_file_qn, char *work,
                                                      size_t keep, bool rust_tree, bool php_only) {
    for (;;) {
        for (int form = 0; form < (rust_tree ? PAIR_LEN : SKIP_ONE); form++) {
            char mod_rs[PKGMAP_PATH_BUF];
            int len = form ? snprintf(mod_rs, sizeof(mod_rs), "%s/mod", work) : 0;
            if (len < 0 || (size_t)len >= sizeof(mod_rs)) {
                continue;
            }
            const char *path = form ? mod_rs : work;
            char *rqn = rust_tree ? cbm_pipeline_fqn_module(ctx->project_name, path)
                                  : cbm_pipeline_resolve_module(ctx, source_rel, path);
            const cbm_gbuf_node_t *n = rqn ? cbm_gbuf_find_named_by_qn(ctx->gbuf, rqn) : NULL;
            free(rqn);
            if (n && (!php_only || node_in_php_file(n)) && import_targetable_label(n->label) &&
                (!source_file_qn || !n->qualified_name ||
                 strcmp(n->qualified_name, source_file_qn) != 0)) {
                return n;
            }
        }
        char *sl = strrchr(work, '/');
        if (!sl || (size_t)(sl - work) < keep) {
            return NULL;
        }
        *sl = '\0';
    }
}

/* ── Rust `use` paths resolve inside one crate ─────────────────────── */

/* A Rust `use` path names an item of exactly one crate: `crate::` is the
 * importing crate's root module, `self::`/`super::` are relative to the
 * importing file's module, a workspace member's crate name is that member, a
 * child module of the importing module is that module, and anything else
 * (std, core, a dependency) is outside the repository. The generic strategies
 * below instead matched the last segment against every same-named definition
 * in the project and took the smallest QN: in a Cargo workspace,
 * `crate::util::helper` bound a SIBLING crate's util::helper, and
 * `serde_json::json` bound the project's own `json` function. The crate of a
 * file is its nearest Cargo.toml; without one the generic strategies stay. */

enum {
    RUST_USE_MAX_SEGS = 64,
    RUST_USE_CANDS = 8,
    RUST_RS_EXT_LEN = 3,       /* strlen(".rs") */
    RUST_MOD_TAIL_LEN = 4,     /* strlen("/mod") */
    RUST_KEYWORD_LEN = 3,      /* strlen("pub") == strlen("use") */
    RUST_SELF_LEN = 4,         /* strlen("self") */
    RUST_NON_ASCII_MIN = 0x80, /* identifiers admit any byte >= 0x80 */
};

typedef enum {
    RUST_USE_UNSCOPED = 0, /* no crate known for the importer: generic strategies */
    RUST_USE_NO_TARGET,    /* an external crate, or a path above the crate root */
    RUST_USE_SCOPED,       /* resolved inside one crate's module tree */
} rust_use_kind_t;

typedef struct {
    char buf[PKGMAP_PATH_BUF]; /* the segments, NUL-separated */
    const char *seg[RUST_USE_MAX_SEGS];
    int n;
    bool glob;   /* trailing `::*` */
    bool global; /* leading `::`: an extern crate */
} rust_path_t;

typedef struct {
    const char *name; /* a written segment of the path */
    size_t mod_len;   /* bytes of the path naming the modules above it */
    int nmod;         /* segments in those bytes */
} rust_cand_t;

typedef struct {
    rust_path_t p;
    char root[PKGMAP_PATH_BUF]; /* module root of the crate target ("crates/x/src") */
    char path[PKGMAP_PATH_BUF]; /* module path inside root, '/'-joined, written segments last */
    bool has_leaf;              /* cands[0] is the named item (no glob) */
    rust_cand_t cands[RUST_USE_CANDS]; /* the written segments, innermost first */
    int ncands;
} rust_use_t;

static bool rust_ident_byte(unsigned char c) {
    return isalnum(c) || c == '_' || c >= RUST_NON_ASCII_MIN;
}

static const char *rust_skip_ws(const char *p) {
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

/* Skip a `pub`, `pub(crate)`, `pub(in path)` visibility and a `use` keyword
 * that an import's text may still carry. */
static const char *rust_skip_use_prefix(const char *p) {
    p = rust_skip_ws(p);
    if (strncmp(p, "pub", RUST_KEYWORD_LEN) == 0 &&
        !rust_ident_byte((unsigned char)p[RUST_KEYWORD_LEN])) {
        p = rust_skip_ws(p + RUST_KEYWORD_LEN);
        if (*p == '(') {
            const char *close = strchr(p, ')');
            p = close ? rust_skip_ws(close + SKIP_ONE) : p;
        }
    }
    if (strncmp(p, "use", RUST_KEYWORD_LEN) == 0 && isspace((unsigned char)p[RUST_KEYWORD_LEN])) {
        p = rust_skip_ws(p + RUST_KEYWORD_LEN);
    }
    return p;
}

/* The written path of an import as text: a group `a::{B, C}` stands for its
 * first member (as import_candidate_symbol does), ` as alias` is dropped. */
static bool rust_path_text(const char *module_path, char *out, size_t outsz) {
    const char *p = rust_skip_use_prefix(module_path);
    const char *brace = strchr(p, '{');
    int n;
    if (!brace) {
        n = snprintf(out, outsz, "%s", p);
    } else {
        const char *m = rust_skip_ws(brace + SKIP_ONE);
        size_t mlen = strcspn(m, ",}{");
        while (mlen > 0 &&
               (isspace((unsigned char)m[mlen - SKIP_ONE]) || m[mlen - SKIP_ONE] == ':')) {
            mlen--;
        }
        bool self_member = mlen == RUST_SELF_LEN && strncmp(m, "self", RUST_SELF_LEN) == 0;
        if (mlen == 0 || self_member) {
            n = snprintf(out, outsz, "%.*s", (int)(brace - p), p);
        } else {
            n = snprintf(out, outsz, "%.*s%.*s", (int)(brace - p), p, (int)mlen, m);
        }
    }
    if (n < 0 || (size_t)n >= outsz) {
        return false;
    }
    char *as = strstr(out, " as ");
    if (as) {
        *as = '\0';
    }
    return true;
}

typedef enum {
    RUST_PATH_UNPARSED,
    RUST_PATH_OVERFLOW,
    RUST_PATH_PARSED,
} rust_path_status_t;

static size_t rust_trim_path_tail(char *p, size_t len) {
    while (len && (isspace((unsigned char)p[len - 1]) || p[len - 1] == ':'))
        p[--len] = '\0';
    return len;
}

/* Distinguish unsupported syntax from a path that exceeds the parser's capacity. */
static rust_path_status_t rust_path_split(const char *module_path, rust_path_t *out) {
    memset(out, 0, sizeof(*out));
    if (!module_path) {
        return RUST_PATH_UNPARSED;
    }
    if (!rust_path_text(module_path, out->buf, sizeof(out->buf))) {
        return RUST_PATH_OVERFLOW;
    }
    char *p = (char *)rust_skip_ws(out->buf);
    size_t len = rust_trim_path_tail(p, strlen(p));
    if (len > 0 && p[len - SKIP_ONE] == '*') {
        out->glob = true;
        p[--len] = '\0';
        rust_trim_path_tail(p, len);
    }
    if (p[0] == ':' && p[SKIP_ONE] == ':') {
        out->global = true;
        p += PAIR_LEN;
    }
    while (*p) {
        p = (char *)rust_skip_ws(p);
        if (strncmp(p, "r#", PAIR_LEN) == 0) {
            p += PAIR_LEN;
        }
        char *start = p;
        while (rust_ident_byte((unsigned char)*p)) {
            p++;
        }
        char *end = p;
        p = (char *)rust_skip_ws(p);
        if (end == start) {
            return RUST_PATH_UNPARSED;
        }
        if (*p == ':' && p[SKIP_ONE] == ':') {
            p += PAIR_LEN;
        } else if (*p) {
            return RUST_PATH_UNPARSED;
        }
        if (out->n >= RUST_USE_MAX_SEGS) {
            return RUST_PATH_OVERFLOW;
        }
        *end = '\0';
        out->seg[out->n++] = start;
    }
    return out->n > 0 ? RUST_PATH_PARSED : RUST_PATH_UNPARSED;
}

/* Lookup must reach the root even if the importing file exceeds the parser buffer. */
static rust_path_status_t rust_crate_dir(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                         char *out, size_t outsz) {
    char local[PKGMAP_PATH_BUF];
    char *path = format_import_key(local, sizeof(local), "%s/Cargo.toml", source_rel);
    if (!path)
        return RUST_PATH_OVERFLOW;
    size_t len = strlen(source_rel);
    rust_path_status_t status = RUST_PATH_UNPARSED;
    for (;;) {
        while (len && path[len - 1] != '/')
            len--;
        memcpy(path + len, "Cargo.toml", sizeof("Cargo.toml"));
        if (cbm_pipeline_file_node(ctx->gbuf, ctx->project_name, path)) {
            size_t dir_len = len ? len - 1 : 0;
            status = dir_len < outsz ? RUST_PATH_PARSED : RUST_PATH_OVERFLOW;
            if (status == RUST_PATH_PARSED) {
                memcpy(out, path, dir_len);
                out[dir_len] = '\0';
            }
            break;
        }
        if (!len)
            break;
        len--;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, path == local ? NULL : path);
    return status;
}

/* The module root of the crate target holding source_rel in the package at
 * crate_dir: the package's first directory on the way down (src/ for the
 * library and binaries, tests/, benches/, examples/), or crate_dir itself
 * for a file directly in it (build.rs, a crate root: *is_root = true). */
static bool rust_module_root(const char *source_rel, const char *crate_dir, char *out, size_t outsz,
                             bool *is_root) {
    size_t dl = strlen(crate_dir);
    const char *slash = strchr(source_rel + (dl ? dl + SKIP_ONE : 0), '/');
    size_t n = slash ? (size_t)(slash - source_rel) : dl;
    if (n >= outsz) {
        return false;
    }
    memcpy(out, source_rel, n);
    out[n] = '\0';
    *is_root = !slash;
    return true;
}

/* root/rel, or rel when root is the repository root (""). */
static bool rust_join(char *out, size_t outsz, const char *root, const char *rel) {
    int n = snprintf(out, outsz, "%s%s%s", root, root[0] ? "/" : "", rel);
    return n > 0 && (size_t)n < outsz;
}

/* The module path of the Rust file at path inside root, '/'-joined:
 * root/a/b.rs and root/a/b/mod.rs are "a/b", root/lib.rs and root/main.rs
 * are "". False when path is no .rs file under root. */
static bool rust_file_module(const char *path, const char *root, char *out, size_t outsz) {
    size_t rl = strlen(root);
    if (!path || (rl && (strncmp(path, root, rl) != 0 || path[rl] != '/'))) {
        return false;
    }
    const char *rel = path + (rl ? rl + SKIP_ONE : 0);
    size_t n = strlen(rel);
    if (n <= RUST_RS_EXT_LEN || strcmp(rel + n - RUST_RS_EXT_LEN, ".rs") != 0 ||
        n - RUST_RS_EXT_LEN >= outsz) {
        return false;
    }
    n -= RUST_RS_EXT_LEN;
    memcpy(out, rel, n);
    out[n] = '\0';
    if (strcmp(out, "lib") == 0 || strcmp(out, "main") == 0 || strcmp(out, "mod") == 0) {
        out[0] = '\0';
    } else if (n > RUST_MOD_TAIL_LEN && strcmp(out + n - RUST_MOD_TAIL_LEN, "/mod") == 0) {
        out[n - RUST_MOD_TAIL_LEN] = '\0';
    }
    return true;
}

/* The module root of the workspace member whose crate name is `name` (a
 * Cargo package name spells '_' as '-' too). False when no member of that
 * name has a Rust library root in the graph. */
static bool rust_member_root(const cbm_pipeline_ctx_t *ctx, const char *name, char *out,
                             size_t outsz) {
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (!pkgmap) {
        return false;
    }
    const char *qn = (const char *)cbm_ht_get(pkgmap, name);
    char dashed[CBM_SZ_256];
    int dn = qn || !strchr(name, '_') ? -1 : snprintf(dashed, sizeof(dashed), "%s", name);
    if (dn > 0 && (size_t)dn < sizeof(dashed)) {
        for (char *c = dashed; *c; c++) {
            *c = *c == '_' ? '-' : *c;
        }
        qn = (const char *)cbm_ht_get(pkgmap, dashed);
    }
    const cbm_gbuf_node_t *lib = qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
    const char *fp = lib ? lib->file_path : NULL;
    const char *slash = fp ? strrchr(fp, '/') : NULL;
    if (!slash || !ends_with(fp, ".rs") || (size_t)(slash - fp) >= outsz) {
        return false;
    }
    memcpy(out, fp, (size_t)(slash - fp));
    out[slash - fp] = '\0';
    return true;
}

/* Whether `name` is a child module of the module at root/own: a file
 * root/own/name.rs or root/own/name/mod.rs is indexed. */
static bool rust_child_module(const cbm_pipeline_ctx_t *ctx, const char *root, const char *own,
                              const char *name) {
    static const char *const tails[] = {".rs", "/mod.rs"};
    char dir[PKGMAP_PATH_BUF];
    if (!rust_join(dir, sizeof(dir), root, own)) {
        return false;
    }
    for (size_t i = 0; i < sizeof(tails) / sizeof(tails[0]); i++) {
        char rel[PKGMAP_PATH_BUF];
        int n = snprintf(rel, sizeof(rel), "%s%s%s%s", dir, dir[0] ? "/" : "", name, tails[i]);
        if (n > 0 && (size_t)n < sizeof(rel) &&
            cbm_pipeline_file_node(ctx->gbuf, ctx->project_name, rel)) {
            return true;
        }
    }
    return false;
}

/* Append the segments seg[from..n) to u->path and record each one with the
 * module path above it. False when nothing is named. */
static bool rust_use_finish(rust_use_t *u, int from) {
    if (!u->p.glob && from >= u->p.n) {
        return false; /* `use super;`, `use crate::{self}`: no item */
    }
    size_t len = strlen(u->path);
    int nseg = len ? SKIP_ONE : 0;
    for (size_t i = 0; i < len; i++) {
        nseg += u->path[i] == '/';
    }
    rust_cand_t seen[RUST_USE_MAX_SEGS];
    int nseen = 0;
    for (int i = from; i < u->p.n; i++) {
        seen[nseen++] = (rust_cand_t){u->p.seg[i], len, nseg++};
        int n = snprintf(u->path + len, sizeof(u->path) - len, "%s%s", len ? "/" : "", u->p.seg[i]);
        if (n < 0 || (size_t)n >= sizeof(u->path) - len) {
            return false;
        }
        len += (size_t)n;
    }
    u->has_leaf = !u->p.glob;
    u->ncands = 0;
    for (int i = nseen - SKIP_ONE; i >= 0 && u->ncands < RUST_USE_CANDS; i--) {
        u->cands[u->ncands++] = seen[i];
    }
    return true;
}

static rust_use_kind_t rust_scoped_path(const cbm_pipeline_ctx_t *ctx, const char *own,
                                        rust_use_t *u) {
    u->path[0] = '\0';
    u->ncands = 0;
    const char *head = u->p.seg[0];
    int from = SKIP_ONE;
    if (!u->p.global && strcmp(head, "crate") == 0) {
        /* the crate root: path starts empty */
    } else if (!u->p.global && strcmp(head, "self") == 0) {
        snprintf(u->path, sizeof(u->path), "%s", own);
    } else if (!u->p.global && strcmp(head, "super") == 0) {
        snprintf(u->path, sizeof(u->path), "%s", own);
        for (from = 0; from < u->p.n && strcmp(u->p.seg[from], "super") == 0; from++) {
            if (!u->path[0]) {
                return RUST_USE_NO_TARGET; /* above the crate root */
            }
            char *up = strrchr(u->path, '/');
            *(up ? up : u->path) = '\0';
        }
    } else if (!u->p.global && rust_child_module(ctx, u->root, own, head)) {
        snprintf(u->path, sizeof(u->path), "%s", own);
        from = 0;
    } else if (!rust_member_root(ctx, head, u->root, sizeof(u->root))) {
        return RUST_USE_NO_TARGET; /* std, core, a dependency */
    }
    return rust_use_finish(u, from) ? RUST_USE_SCOPED : RUST_USE_NO_TARGET;
}

/* Only a missing crate or unsupported syntax permits generic name lookup. */
static rust_use_kind_t rust_use_scope(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                      const char *module_path, rust_use_t *u) {
    rust_path_status_t path = rust_path_split(module_path, &u->p);
    if (!source_rel || path == RUST_PATH_UNPARSED)
        return RUST_USE_UNSCOPED;
    char crate_dir[PKGMAP_PATH_BUF];
    rust_path_status_t crate = rust_crate_dir(ctx, source_rel, crate_dir, sizeof(crate_dir));
    if (crate == RUST_PATH_UNPARSED)
        return RUST_USE_UNSCOPED;
    char own[PKGMAP_PATH_BUF] = "";
    bool is_root = false;
    if (crate == RUST_PATH_OVERFLOW || path == RUST_PATH_OVERFLOW ||
        !rust_module_root(source_rel, crate_dir, u->root, sizeof(u->root), &is_root) ||
        (!is_root && !rust_file_module(source_rel, u->root, own, sizeof(own))))
        return RUST_USE_NO_TARGET;
    return rust_scoped_path(ctx, own, u);
}

int cbm_pipeline_rust_project_import_names(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                           const CBMImportArray *imports, const char **out,
                                           int cap) {
    int n = 0;
    for (int i = 0; imports && i < imports->count && n < cap; i++) {
        const CBMImport *imp = &imports->items[i];
        rust_use_t use;
        if (imp->local_name && imp->module_path && strcmp(imp->local_name, "*") != 0 &&
            rust_use_scope(ctx, source_rel, imp->module_path, &use) == RUST_USE_SCOPED) {
            out[n++] = imp->local_name;
        }
    }
    return n;
}

/* How well a definition in the module cand_mod fits the module path
 * want[0..want_len): leading segments in common, and segments it adds. */
static void rust_module_fit(const char *cand_mod, const char *want, size_t want_len, int *common,
                            int *extra) {
    *common = 0;
    *extra = 0;
    const char *a = cand_mod;
    size_t bi = 0;
    bool diverged = false;
    while (*a) {
        size_t al = strcspn(a, "/");
        size_t bl = 0;
        while (bi + bl < want_len && want[bi + bl] != '/') {
            bl++;
        }
        if (!diverged && bi < want_len && al == bl && strncmp(a, want + bi, al) == 0) {
            (*common)++;
            bi += bl + (bi + bl < want_len ? SKIP_ONE : 0);
        } else {
            diverged = true;
            (*extra)++;
        }
        a += al + (a[al] ? SKIP_ONE : 0);
    }
}

typedef struct {
    const cbm_gbuf_node_t *node;
    int extra; /* module segments below the named module */
    bool tied; /* another definition of the name fits with the same extra */
} rust_pick_t;

/* The definition named c->name inside the module subtree the path names above
 * it (the module itself or a submodule that re-exports through it): fewest
 * extra segments, then smallest QN; `tied` reports a second definition at
 * the same depth. type_only: a segment before the last names a module or a
 * type, never a function. */
static rust_pick_t rust_use_pick(const cbm_pipeline_ctx_t *ctx, const char *source_file_qn,
                                 const rust_use_t *u, const rust_cand_t *c, bool type_only) {
    rust_pick_t best = {NULL, 0, false};
    const cbm_gbuf_node_t **hits = NULL;
    int n = 0;
    if (cbm_gbuf_find_by_name(ctx->gbuf, c->name, &hits, &n) != 0 || !hits) {
        return best;
    }
    for (int i = 0; i < n; i++) {
        const cbm_gbuf_node_t *cand = hits[i];
        char cand_mod[PKGMAP_PATH_BUF];
        /* A `use` names an item of a module; a method is reached through its
         * type and is never a candidate. Without this a method of the name
         * in the module's own file beat the function: `Project::process`
         * sorts before `process`, and a `Budget::unconstrained` in `mod.rs`
         * sits one level above the submodule's `fn unconstrained`. */
        if (!cand || !cand->qualified_name || !import_targetable_label(cand->label) ||
            strcmp(cand->label, "Method") == 0 ||
            (type_only && !cbm_label_is_type_like(cand->label)) ||
            cbm_node_props_generated(cand->properties_json) ||
            (source_file_qn && strcmp(cand->qualified_name, source_file_qn) == 0) ||
            !rust_file_module(cand->file_path, u->root, cand_mod, sizeof(cand_mod))) {
            continue;
        }
        int common = 0;
        int extra = 0;
        rust_module_fit(cand_mod, u->path, c->mod_len, &common, &extra);
        if (common != c->nmod) {
            continue;
        }
        if (!best.node || extra < best.extra) {
            best = (rust_pick_t){cand, extra, false};
        } else if (extra == best.extra) {
            best.tied = true;
            if (strcmp(cand->qualified_name, best.node->qualified_name) < 0) {
                best.node = cand;
            }
        }
    }
    return best;
}

/* Resolve a SCOPED Rust import inside u->root, never outside it: the item at
 * its module, else the module the full path names (`use crate::a::b;`, a
 * glob), else the item re-exported from a submodule of its module, else the
 * type an associated item or enum variant belongs to. Nothing else: an item
 * the crate re-exports from another crate is no item of this crate.
 *
 * A submodule item is taken only when it is the one definition of the name at
 * its depth. Which of two the module re-exports is written in its `pub use`
 * lines. For a function they were read before this is asked (rust_reexport);
 * for any other item they are not: `sync::Semaphore` can be
 * `sync/semaphore.rs`'s while the smallest QN names a private type of that
 * name in `sync/batch_semaphore.rs`. Two candidates are no target. */
static const cbm_gbuf_node_t *rust_use_resolve(const cbm_pipeline_ctx_t *ctx,
                                               const char *source_rel, const char *source_file_qn,
                                               const rust_use_t *u) {
    rust_pick_t leaf = {NULL, 0, false};
    if (u->has_leaf) {
        leaf = rust_use_pick(ctx, source_file_qn, u, &u->cands[0], false);
        if (leaf.node && leaf.extra == 0) {
            return leaf.node;
        }
        if (leaf.tied) {
            leaf.node = NULL;
        }
    }
    char work[PKGMAP_PATH_BUF];
    if (u->path[0] && rust_join(work, sizeof(work), u->root, u->path)) {
        const cbm_gbuf_node_t *mod = resolve_module_prefixes(ctx, source_rel, source_file_qn, work,
                                                             strlen(work), true, false);
        if (mod) {
            return mod;
        }
    }
    if (leaf.node) {
        return leaf.node;
    }
    for (int i = u->has_leaf ? SKIP_ONE : 0; i < u->ncands; i++) {
        rust_pick_t owner = rust_use_pick(ctx, source_file_qn, u, &u->cands[i], true);
        if (owner.node) {
            return owner.node;
        }
    }
    return NULL;
}

const cbm_gbuf_node_t *cbm_pipeline_resolve_rust_type_import(const cbm_pipeline_ctx_t *ctx,
                                                             const char *source_rel,
                                                             const char *path) {
    rust_use_t use;
    if (rust_use_scope(ctx, source_rel, path, &use) != RUST_USE_SCOPED || !use.has_leaf ||
        use.ncands == 0) {
        return NULL;
    }
    /* Field types require the named item in its exact module. */
    rust_pick_t pick = rust_use_pick(ctx, NULL, &use, &use.cands[0], true);
    return pick.extra == 0 && !pick.tied ? pick.node : NULL;
}

/* Match a local HTML stylesheet URL by its full path relative to the page.
 * A URL starting with one slash can also name a file at the repository root. */
static bool html_stylesheet_decides(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                    const char *spec, const cbm_gbuf_node_t **out) {
    bool root_relative = spec[0] == '/';
    if ((root_relative && spec[SKIP_ONE] == '/') || spec[strcspn(spec, "/:?#")] == ':') {
        return false;
    }
    const char *relative = root_relative ? spec + SKIP_ONE : spec;
    char path[PKGMAP_PATH_BUF];
    size_t len = strcspn(relative, "?#");
    if (len >= sizeof(path)) {
        return false;
    }
    memcpy(path, relative, len);
    path[len] = '\0';
    if (!cbm_stem_is_style(cbm_language_for_filename(path_basename(path)))) {
        return false;
    }

    char root_path[PKGMAP_PATH_BUF];
    *out = NULL;
    if (root_relative && !cbm_repo_rel_join("", path, root_path, sizeof(root_path))) {
        return true;
    }
    char candidate[PKGMAP_PATH_BUF];
    const char *local = root_relative ? root_path : path;
    if (join_source_dir(source_rel, local, candidate, sizeof(candidate))) {
        *out = style_module_at(ctx, candidate);
    }
    if (!*out && root_relative) {
        *out = style_module_at(ctx, root_path);
    }
    return true;
}

/* Strategy 1: an existing named node at the module QN decides the import.
 * Go/Java packages can resolve directly to a Folder; only Strategy 4 filters
 * Folders when retrying with a truncated path (#767). */
static bool direct_module_path_decides(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                       const char *source_file_qn, const CBMImport *imp,
                                       CBMLanguage src_lang, bool php_only,
                                       const cbm_gbuf_node_t **out) {
    if (imp->kind == CBM_IMPORT_KIND_HTML_URL &&
        html_stylesheet_decides(ctx, source_rel, imp->module_path, out)) {
        return true;
    }

    char *target_qn = cbm_pipeline_resolve_module(ctx, source_rel, imp->module_path);
    /* An import names its target: never a node only typed rules reach. */
    const cbm_gbuf_node_t *target = cbm_gbuf_find_named_by_qn(ctx->gbuf, target_qn);
    free(target_qn);
    if (!target || (php_only && !node_in_php_file(target))) {
        return false;
    }

    /* A plain QN can name a stylesheet after its sibling script was removed.
     * ES tree paths must name that stylesheet explicitly to bind to it. */
    const char *file = file_module_path(target);
    if (!php_only && es_module_importer(src_lang) && file &&
        cbm_stem_is_style(cbm_language_for_filename(path_leaf(file)))) {
        char path[CBM_PATH_ALIAS_RESULT_MAX];
        if (es_specifier_kind(ctx, source_rel, imp->module_path, path, sizeof(path)) ==
            ES_SPECIFIER_TREE_PATH) {
            size_t len = (size_t)(undecorated_path_end(path) - path);
            *out = strncmp(path, file, len) == 0 && file[len] == '\0'
                       ? target
                       : resolve_es_tree_file(ctx, source_rel, source_file_qn, imp, path);
            return true;
        }
    }
    *out = prefer_import_member(ctx, imp, target, php_only);
    return true;
}

/* A Rust `use` of a function through another module's `use` item: true when
 * those items decide it, with the function in *out, or NULL when they close
 * the path (rust_scope.h). */
static bool rust_reexport_decides(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                  const CBMImport *imp, const cbm_gbuf_node_t **out) {
    char path[PKGMAP_PATH_BUF];
    if (!ctx->rust_scope || !rust_path_text(imp->module_path, path, sizeof(path))) {
        return false;
    }
    return cbm_rust_scope_import(ctx->rust_scope, ctx->gbuf, source_rel, imp->local_name, path,
                                 out) != CBM_RUST_USE_NONE;
}

/* Language-generic strategies retain their ordering. PHP name imports with
 * no namespace information (and global uses) restrict candidates before any
 * winner is selected, so a non-PHP collision cannot hide a later PHP hit.
 * src_lang is the importing file's language; it gates the name-guess
 * fallbacks (#1934). */
static const cbm_gbuf_node_t *resolve_import_after_path(
    const cbm_pipeline_ctx_t *ctx, const char *source_rel, const char *source_file_qn,
    const CBMImport *imp, CBMHashTable *namespace_map, CBMLanguage src_lang, bool php_only,
    CBMLanguage language, const cbm_scala_index_t *scala_index);

static const cbm_gbuf_node_t *resolve_import_strategies(
    const cbm_pipeline_ctx_t *ctx, const char *source_rel, const char *source_file_qn,
    const CBMImport *imp, CBMHashTable *namespace_map, CBMLanguage src_lang, bool php_only,
    CBMLanguage language, const cbm_scala_index_t *scala_index) {
    /* Strategy 0: a language whose imports name files by path (include_path.h):
     * the path rule decides the target. When it does not, the strategies below
     * propose one, and only a node of the named file is taken (they join a
     * path's segments with dots: `a.b.mk` would reach a/b.mk). */
    const cbm_gbuf_node_t *by_path = NULL;
    if (cbm_include_path_decides(ctx, source_rel, src_lang, imp, &by_path)) {
        return by_path;
    }
    if (src_lang == CBM_LANG_RUST && rust_reexport_decides(ctx, source_rel, imp, &by_path)) {
        return by_path;
    }
    const cbm_gbuf_node_t *t = NULL;
    if (!direct_module_path_decides(ctx, source_rel, source_file_qn, imp, src_lang, php_only, &t)) {
        t = resolve_import_after_path(ctx, source_rel, source_file_qn, imp, namespace_map, src_lang,
                                      php_only, language, scala_index);
    }
    return cbm_include_path_accepts(ctx, source_rel, src_lang, imp, t) ? t : NULL;
}

/* A namespace bucket is a newline-delimited list of declaring file QNs. */
static const cbm_gbuf_node_t *namespace_bucket_node(const cbm_gbuf_t *gbuf, const char **cursor) {
    const char *entry = *cursor;
    const char *eol = strchr(entry, '\n');
    *cursor = eol ? eol + SKIP_ONE : NULL;
    if (!eol) {
        return cbm_gbuf_find_by_qn(gbuf, entry);
    }
    char local[PKGMAP_PATH_BUF];
    char *qn = import_text_copy(entry, (size_t)(eol - entry), local, sizeof(local));
    const cbm_gbuf_node_t *node = qn ? cbm_gbuf_find_by_qn(gbuf, qn) : NULL;
    cbm_free(CBM_MEM_CLASS_OTHER, qn == local ? NULL : qn);
    return node;
}

/* Remove import decorations and collapse separators to match namespace keys. */
static void normalize_import_namespace(char *name) {
    char *brace = strchr(name, '{');
    if (brace) {
        *brace = '\0';
    }
    char *as = strstr(name, " as ");
    if (as) {
        *as = '\0';
    }
    char *end = name;
    for (const char *p = name; *p; p++) {
        char c = *p == '\\' || *p == ':' || *p == '/' ? '.' : *p;
        if (c != '.' || end == name || end[-1] != '.') {
            *end++ = c;
        }
    }
    while (end > name && (end[-1] == '*' || end[-1] == '.' || end[-1] == ' ')) {
        end--;
    }
    *end = '\0';
}

/* Try the full namespace and shorter prefixes, picking the first eligible
 * declaring file in each bucket. */
static const cbm_gbuf_node_t *resolve_declared_namespace(const cbm_gbuf_t *gbuf,
                                                         const CBMHashTable *map,
                                                         const char *module_path,
                                                         const char *source_file_qn,
                                                         bool php_only) {
    char local[PKGMAP_PATH_BUF];
    char *norm = import_text_copy(module_path, strlen(module_path), local, sizeof(local));
    if (!norm) {
        return NULL;
    }
    normalize_import_namespace(norm);
    const cbm_gbuf_node_t *hit = NULL;
    for (;;) {
        const char *cursor = cbm_ht_get(map, norm);
        while (cursor && *cursor) {
            const cbm_gbuf_node_t *node = namespace_bucket_node(gbuf, &cursor);
            if (node && (!source_file_qn || strcmp(node->qualified_name, source_file_qn) != 0) &&
                (!php_only || node_in_php_file(node)) && !declaring_file_is_scala(node)) {
                hit = node;
                goto done;
            }
        }
        char *dot = strrchr(norm, '.');
        if (!dot) {
            break;
        }
        *dot = '\0';
    }
done:
    cbm_free(CBM_MEM_CLASS_OTHER, norm == local ? NULL : norm);
    return hit;
}

/* Resolve one name with a stable winner under parallel node registration. */
static const cbm_gbuf_node_t *find_import_symbol(const cbm_pipeline_ctx_t *ctx,
                                                 const char *source_rel, const char *source_file_qn,
                                                 const CBMImport *imp, const char *name,
                                                 bool enclosing, bool php_only, bool py_external,
                                                 CBMLanguage language) {
    const cbm_gbuf_node_t **hits = NULL;
    int n = 0;
    if (cbm_gbuf_find_by_name(ctx->gbuf, name, &hits, &n) != 0 || !hits) {
        return NULL;
    }
    const cbm_gbuf_node_t *best = NULL;
    /* Deterministic winner: hits[] is in node-registration order,
     * which under parallel extraction varies run to run — taking
     * the FIRST targetable hit made the same import resolve to
     * different same-named nodes across runs (xfs: 360 flickering
     * IMPORTS diff lines between two MT runs). Pick the candidate
     * with the lexicographically smallest qualified name instead:
     * stable, content-derived, identical for ST and MT. */
    for (int i = 0; i < n; i++) {
        const cbm_gbuf_node_t *cand = hits[i];
        if (!cand || (php_only && !node_in_php_file(cand)) ||
            !import_targetable_label(cand->label)) {
            continue;
        }
        /* A Python def-local (#1548) is no importable name. */
        if ((language == CBM_LANG_VB6 && !cbm_label_is_type_like(cand->label)) ||
            import_candidate_is_python_local(ctx->gbuf, cand)) {
            continue;
        }
        /* Nor is a generated member (a Java record's implicit
         * accessor, an instance method no import can name). It is
         * registered by qualified name only, and a package segment
         * that merely spells it (`javax.crypto.spec` -> spec())
         * must not bind the import -- or every use of the
         * imported name -- to it. */
        if (cbm_node_props_generated(cand->properties_json)) {
            continue;
        }
        if (source_file_qn && cand->qualified_name &&
            strcmp(cand->qualified_name, source_file_qn) == 0) {
            continue; /* self */
        }
        if (py_external && python_external_hit_rejected(imp, name, enclosing, cand)) {
            continue; /* #2127: not the external module's symbol */
        }
        if (!best || import_hit_before(language, source_rel, cand, best)) {
            best = cand;
        }
    }
    return best;
}

/* A whole-package import targets the first eligible declaring file. */
static const cbm_gbuf_node_t *first_namespace_file(const cbm_gbuf_t *gbuf, const char *list,
                                                   const char *source_file_qn, bool php_only) {
    while (list && *list) {
        const cbm_gbuf_node_t *node = namespace_bucket_node(gbuf, &list);
        if (node && (!source_file_qn || strcmp(node->qualified_name, source_file_qn) != 0) &&
            (!php_only || node_in_php_file(node)) && !declaring_file_is_scala(node)) {
            return node;
        }
    }
    return NULL;
}

bool cbm_import_names_declaration(CBMLanguage lang) {
    return lang == CBM_LANG_JAVA || lang == CBM_LANG_KOTLIN;
}

/* The file that declares the top-level name `key` ("pkg.Name"): of several the
 * one nearest the importer (most leading directories shared), then the first
 * by path. */
static const cbm_gbuf_node_t *declaring_file(const cbm_scala_index_t *index, const char *source_rel,
                                             const char *key) {
    const cbm_gbuf_node_t *best = NULL;
    int best_shared = 0;
    const declaring_file_t *d =
        index && index->declaring ? cbm_ht_get(index->declaring, key) : NULL;
    for (; d; d = d->next) {
        int shared = import_shared_dirs(source_rel, d->file->file_path);
        if (!best || shared > best_shared ||
            (shared == best_shared && strcmp(d->file->file_path, best->file_path) < 0)) {
            best = d->file;
            best_shared = shared;
        }
    }
    return best;
}

/* An import into a package that no JVM file declares but a .proto generates
 * into (capture_java_package): `rest` is what follows the package. The file
 * with the message of a name in it (`Order`, `OuterProto.Order`); for any other
 * generated name the one .proto of the package; for `package.*` the nearest. */
static const cbm_gbuf_node_t *generated_import(const cbm_scala_index_t *index,
                                               const char *source_rel, const char *package,
                                               const char *rest) {
    char key[PKGMAP_PATH_BUF];
    int n = snprintf(key, sizeof(key), ":%s", package);
    const declaring_file_t *protos = index && index->declaring && n < (int)sizeof(key)
                                         ? cbm_ht_get(index->declaring, key)
                                         : NULL;
    const cbm_gbuf_node_t *nearest = protos ? declaring_file(index, source_rel, key) : NULL;
    for (const char *name = protos ? rest : NULL; name && *name; name = strchr(name, '.')) {
        name += *name == '.';
        n = snprintf(key, sizeof(key), "%s.%.*s", package, (int)strcspn(name, "."), name);
        const cbm_gbuf_node_t *file =
            n < (int)sizeof(key) ? declaring_file(index, source_rel, key) : NULL;
        if (file) {
            return file;
        }
    }
    return nearest && protos->next && *rest ? NULL : nearest;
}

/* A Java or Kotlin import names a declaration by its package, not by a path:
 * the target is the file that declares it, whatever the file is called. A
 * nested type or a member (`pkg.Type.member`) stands in the file of its type,
 * and `pkg.*` for the package. A name its package does not declare (generated
 * by a build) and a package no file of the project declares (a library's) have
 * no target: the project's same-named definitions are others. */
static const cbm_gbuf_node_t *resolve_declared_import(
    const cbm_pipeline_ctx_t *ctx, const char *source_rel, const char *source_file_qn,
    const CBMImport *imp, const CBMHashTable *namespace_map, const cbm_scala_index_t *index) {
    char path[PKGMAP_PATH_BUF];
    const char *alias = strstr(imp->module_path, " as "); /* Kotlin's `pkg.Name as Other` */
    size_t len = alias ? (size_t)(alias - imp->module_path) : strlen(imp->module_path);
    if (len >= sizeof(path)) {
        return NULL;
    }
    memcpy(path, imp->module_path, len);
    path[len] = '\0';
    bool whole = imp->local_name && strcmp(imp->local_name, "*") == 0;
    if (len > PAIR_LEN && strcmp(path + len - PAIR_LEN, ".*") == 0) {
        path[len - PAIR_LEN] = '\0';
        whole = true;
    }
    const char *files = cbm_ht_get(namespace_map, path);
    if (whole && files) {
        return first_namespace_file(ctx->gbuf, files, source_file_qn, false);
    }
    const cbm_gbuf_node_t *generated = whole ? generated_import(index, source_rel, path, "") : NULL;
    const size_t end = strlen(path);
    char full[PKGMAP_PATH_BUF];
    memcpy(full, path, end + SKIP_ONE);
    while (!generated && !cbm_ht_has(namespace_map, path)) {
        const cbm_gbuf_node_t *file = declaring_file(index, source_rel, path);
        if (file) {
            bool self = source_file_qn && strcmp(file->qualified_name, source_file_qn) == 0;
            return self ? NULL : file;
        }
        char *dot = strrchr(path, '.');
        if (!dot) {
            break;
        }
        *dot = '\0';
        if (!cbm_ht_has(namespace_map, path)) {
            generated = generated_import(index, source_rel, path, full + strlen(path) + SKIP_ONE);
        }
    }
    return generated;
}

/* Collect the final path segments, closest to the imported member first.
 * A dotted member import may bind to its enclosing type. */
static size_t import_fallback_segments(char *path, const char **cands, size_t count,
                                       size_t capacity) {
    for (char *p = path; *p; p++) {
        if (*p == '\\' || *p == ':' || *p == '/') {
            *p = '.';
        }
    }
    char *end = path + strlen(path);
    while (end > path && count < capacity) {
        char *seg = end;
        while (seg > path && seg[-1] != '.') {
            seg--;
        }
        if (*seg && strcmp(seg, "*") != 0) {
            bool duplicate = false;
            for (size_t i = 0; i < count; i++) {
                if (strcmp(cands[i], seg) == 0) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                cands[count++] = seg;
            }
        }
        if (seg == path) {
            break;
        }
        end = seg - 1;
        *end = '\0';
    }
    return count;
}

static const cbm_gbuf_node_t *resolve_import_symbol_fallback(
    const cbm_pipeline_ctx_t *ctx, const char *source_rel, const char *source_file_qn,
    const CBMImport *imp, CBMLanguage src_lang, CBMLanguage language, bool php_only) {
    char symbuf[256];
    size_t len;
    const char *spelled = import_candidate_symbol(imp->module_path, &len);
    char *sym = spelled ? import_text_copy(spelled, len, symbuf, sizeof(symbuf)) : NULL;
    /* Use local_name only when the specifier provides no name. It may be an alias. */
    const char *name = spelled ? sym : imp->local_name;
    const char *cands[8];
    size_t count = 0;
    if (name && *name && strcmp(name, "*") != 0) {
        cands[count++] = name;
    }
    char local[PKGMAP_PATH_BUF];
    size_t path_len = (size_t)(import_path_body_end(imp->module_path) - imp->module_path);
    char *path = import_text_copy(imp->module_path, path_len, local, sizeof(local));
    if (path) {
        count = import_fallback_segments(path, cands, count, sizeof(cands) / sizeof(cands[0]));
    }

    /* #2127: an external Python import may only bind to a hit spelling its chain. */
    bool py_external =
        src_lang == CBM_LANG_PYTHON && !python_import_module_in_project(ctx, imp->module_path);
    const cbm_gbuf_node_t *hit = NULL;
    for (size_t i = 0; i < count && !hit; i++) {
        hit = find_import_symbol(ctx, source_rel, source_file_qn, imp, cands[i], i > 0, php_only,
                                 py_external, language);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, path == local ? NULL : path);
    cbm_free(CBM_MEM_CLASS_OTHER, sym == symbuf ? NULL : sym);
    return hit;
}

/* Resolve a glob or a crate-relative module, then try its module prefixes. */
static const cbm_gbuf_node_t *resolve_import_module_fallback(const cbm_pipeline_ctx_t *ctx,
                                                             const char *source_rel,
                                                             const char *source_file_qn,
                                                             const char *module_path,
                                                             bool php_only) {
    char local[PKGMAP_PATH_BUF];
    size_t len = (size_t)(import_path_body_end(module_path) - module_path);
    char *path = import_text_copy(module_path, len, local, sizeof(local));
    if (!path) {
        return NULL;
    }
    /* Collapse Rust's :: to / and remove glob and whitespace decorations. */
    char *end = path;
    for (const char *p = path; *p; p++) {
        if (*p == ':') {
            if (end == path || end[-1] != '/') {
                *end++ = '/';
            }
        } else if (*p != '*' && *p != ' ') {
            *end++ = *p;
        }
    }
    while (end > path && end[-1] == '/') {
        end--;
    }
    *end = '\0';

    char *body = path;
    static const char *prefixes[] = {"crate/", "self/", "super/", NULL};
    for (const char **prefix = prefixes; *prefix; prefix++) {
        size_t length = strlen(*prefix);
        if (strncmp(body, *prefix, length) == 0) {
            body += length;
            break;
        }
    }
    const cbm_gbuf_node_t *hit =
        *body ? resolve_module_prefixes(ctx, source_rel, source_file_qn, body, 0, false, php_only)
              : NULL;
    cbm_free(CBM_MEM_CLASS_OTHER, path == local ? NULL : path);
    return hit;
}

static const cbm_gbuf_node_t *resolve_import_after_path(
    const cbm_pipeline_ctx_t *ctx, const char *source_rel, const char *source_file_qn,
    const CBMImport *imp, CBMHashTable *namespace_map, CBMLanguage src_lang, bool php_only,
    CBMLanguage language, const cbm_scala_index_t *scala_index) {
    if (namespace_map && cbm_import_names_declaration(src_lang)) {
        return resolve_declared_import(ctx, source_rel, source_file_qn, imp, namespace_map,
                                       scala_index);
    }

    /* Rust: a `use` path names an item of one crate, never a same-named
     * definition of another crate (see rust_use_scope). */
    if (src_lang == CBM_LANG_RUST && !php_only) {
        rust_use_t ru;
        switch (rust_use_scope(ctx, source_rel, imp->module_path, &ru)) {
        case RUST_USE_NO_TARGET:
            return NULL;
        case RUST_USE_SCOPED:
            return rust_use_resolve(ctx, source_rel, source_file_qn, &ru);
        case RUST_USE_UNSCOPED:
            break;
        }
    }

    /* ECMAScript: a specifier that names one file of the tree, or a module
     * outside it, has one right target, which Strategy 1 has just missed. The
     * name-guess fallbacks below would bind it to an unrelated definition
     * (`./App.vue` absent -> a test's App, `ws` -> the ws.ts beside the
     * importer, `node:assert/strict` -> a spec's assert), so such an import
     * stays unbound, as a Go import does (#1934). */
    if (!php_only && es_module_importer(src_lang)) {
        char path[CBM_PATH_ALIAS_RESULT_MAX];
        switch (es_specifier_kind(ctx, source_rel, imp->module_path, path, sizeof(path))) {
        case ES_SPECIFIER_EXTERNAL:
            return NULL;
        case ES_SPECIFIER_TREE_PATH:
            return resolve_es_tree_file(ctx, source_rel, source_file_qn, imp, path);
        case ES_SPECIFIER_OTHER:
            break;
        }
    }

    /* Name-guess fallbacks below (Strategy 1b sibling-file, Strategy 3
     * symbol-name) are gated per importing-file language — see
     * cbm_import_symbol_fallback_allowed (#1934). */
    const bool symbol_fallback_allowed = cbm_import_symbol_fallback_allowed(src_lang);

    /* Strategy 1b: sibling-file resolution for build/markup grammars whose
     * import string is a sibling filename or directory (SCSS partials, Just/
     * BitBake/func includes, Meson subdir, Pony use). Its label filter admits
     * symbols too, so for Go it re-creates the Strategy-3 bug one directory
     * closer (`os/exec` → a same-package exec() method) — gated the same. */
    if (symbol_fallback_allowed) {
        const cbm_gbuf_node_t *sib =
            resolve_sibling_file(ctx, source_rel, source_file_qn, imp->module_path, php_only);
        if (sib) {
            return sib;
        }
    }

    /* Strategy 1c: relative non-module files can have a File QN that does not
     * match the module QN above. Resolve the exact file after module and
     * sibling lookup. */
    const cbm_gbuf_node_t *rel_file =
        resolve_relative_file(ctx, source_rel, imp->module_path, php_only);
    if (rel_file) {
        return rel_file;
    }

    if (language == CBM_LANG_SCALA) {
        return resolve_scala_namespace_import(ctx, source_file_qn, imp, namespace_map, scala_index);
    }

    /* Strategy 2: namespace imports independent of the repository layout. */
    if (namespace_map) {
        const cbm_gbuf_node_t *declared = resolve_declared_namespace(
            ctx->gbuf, namespace_map, imp->module_path, source_file_qn, php_only);
        if (declared) {
            return declared;
        }
    }

    /* Strategy 3: match the import's symbol or enclosing type by name. */
    if (symbol_fallback_allowed) {
        const cbm_gbuf_node_t *symbol = resolve_import_symbol_fallback(
            ctx, source_rel, source_file_qn, imp, src_lang, language, php_only);
        if (symbol) {
            return symbol;
        }
    }

    /* Strategy 4: try the normalized module path and its prefixes. */
    return resolve_import_module_fallback(ctx, source_rel, source_file_qn, imp->module_path,
                                          php_only);
}

/* ── PHP `use` of a namespaced name (#1186 follow-up) ─────────────── */

/* The shape of a PHP `use` import. The importing file is PHP and the path is
 * a name: identifier segments, joined by '\' when qualified. require/include
 * paths ("lib/x.php", 'a\b.php') contain '/', '.' or quotes: PHP_USE_NONE. */
typedef enum {
    PHP_USE_NONE = 0,   /* not a PHP `use` (other language, require/include) */
    PHP_USE_GLOBAL,     /* `use Closure;` names the global namespace */
    PHP_USE_NAMESPACED, /* `use A\B\C;` */
} php_use_shape_t;

enum { PHP_NON_ASCII_MIN = 0x80 }; /* PHP identifiers admit any byte >= 0x80 */

static bool php_ident_byte(unsigned char c) {
    return c == '_' || isalnum(c) || c >= PHP_NON_ASCII_MIN;
}

static php_use_shape_t php_use_shape(const char *source_rel, const CBMImport *imp) {
    if (!source_rel || cbm_language_for_filename(path_leaf(source_rel)) != CBM_LANG_PHP) {
        return PHP_USE_NONE;
    }
    const char *p = imp->module_path;
    if (p[0] == '\\') {
        p++;
    }
    if (!p[0]) {
        return PHP_USE_NONE;
    }
    bool qualified = false;
    for (; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\\') {
            qualified = true;
        } else if (!php_ident_byte(c)) {
            return PHP_USE_NONE;
        }
    }
    return qualified ? PHP_USE_NAMESPACED : PHP_USE_GLOBAL;
}

/* The next usable file of a namespace-map bucket (a '\n'-delimited list of
 * __file__ QNs): a PHP File node that is not the importing file. Advances
 * *cursor past the entry. */
static const cbm_gbuf_node_t *php_bucket_next(const cbm_gbuf_t *gbuf, const char **cursor,
                                              const char *source_file_qn) {
    while (*cursor && **cursor) {
        const cbm_gbuf_node_t *n = namespace_bucket_node(gbuf, cursor);
        if (n && n->label && strcmp(n->label, "File") == 0 && node_in_php_file(n) &&
            (!source_file_qn || strcmp(n->qualified_name, source_file_qn) != 0)) {
            return n;
        }
    }
    return NULL;
}

/* The file of `bucket` that defines a symbol named `leaf`, or NULL. Exact:
 * the definition must live in that very file (same file_path). */
static const cbm_gbuf_node_t *php_bucket_declaring(const cbm_gbuf_t *gbuf, const char *bucket,
                                                   const char *source_file_qn, const char *leaf) {
    const cbm_gbuf_node_t **hits = NULL;
    int hit_count = 0;
    if (!bucket || cbm_gbuf_find_by_name(gbuf, leaf, &hits, &hit_count) != 0 || !hits) {
        return NULL;
    }
    const char *cursor = bucket;
    for (const cbm_gbuf_node_t *f = php_bucket_next(gbuf, &cursor, source_file_qn); f;
         f = php_bucket_next(gbuf, &cursor, source_file_qn)) {
        for (int i = 0; i < hit_count; i++) {
            const cbm_gbuf_node_t *h = hits[i];
            if (h && h->label && strcmp(h->label, "File") != 0 && h->file_path && f->file_path &&
                strcmp(h->file_path, f->file_path) == 0) {
                return f;
            }
        }
    }
    return NULL;
}

/* Resolve a PHP namespaced `use` that no psr-4 prefix covers, through the
 * namespaces project files DECLARE. `use A\B\C` names C in namespace A\B (or
 * the namespace A\B\C itself, as an alias): the target is the A\B file that
 * defines C, else a file declaring namespace A\B\C, else the first A\B file.
 * A namespace no project PHP file declares (Illuminate\, Spatie\, ...) is
 * outside the project: the import stays unresolved instead of binding by name
 * to a same-named project symbol, possibly in another language. */
static const cbm_gbuf_node_t *resolve_php_declared_use(const cbm_pipeline_ctx_t *ctx,
                                                       const char *source_file_qn,
                                                       const CBMImport *imp,
                                                       CBMHashTable *namespace_map) {
    const char *name = imp->module_path[0] == '\\' ? imp->module_path + SKIP_ONE : imp->module_path;
    char local[CBM_SZ_1K];
    char *key = import_text_copy(name, strlen(name), local, sizeof(local));
    if (!key) {
        return NULL;
    }
    for (char *p = key; *p; p++) {
        if (*p == '\\') {
            *p = '.';
        }
    }
    const char *full_bucket = (const char *)cbm_ht_get(namespace_map, key);
    char *dot = strrchr(key, '.');
    *dot = '\0'; /* PHP_USE_NAMESPACED guarantees a separator */
    const char *parent_bucket = (const char *)cbm_ht_get(namespace_map, key);
    const char *leaf = dot + SKIP_ONE;

    const cbm_gbuf_node_t *hit =
        php_bucket_declaring(ctx->gbuf, parent_bucket, source_file_qn, leaf);
    if (!hit) {
        const char *cursor = full_bucket;
        hit = php_bucket_next(ctx->gbuf, &cursor, source_file_qn);
    }
    if (!hit) {
        const char *cursor = parent_bucket;
        hit = php_bucket_next(ctx->gbuf, &cursor, source_file_qn);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, key == local ? NULL : key);
    return hit;
}

static bool import_is_node_builtin(CBMLanguage language, const CBMImport *imp) {
    return (language == CBM_LANG_JAVASCRIPT || language == CBM_LANG_TYPESCRIPT ||
            language == CBM_LANG_TSX) &&
           imp->module_path && strncmp(imp->module_path, "node:", sizeof("node:") - 1) == 0;
}

void cbm_pipeline_format_import_edge(char *props, size_t capacity, CBMLanguage language,
                                     const CBMImport *imp) {
    char local_name[CBM_SZ_128];
    cbm_json_escape(local_name, sizeof(local_name), imp->local_name ? imp->local_name : "");
    bool node_builtin = import_is_node_builtin(language, imp);
    /* Keep the binding through existing resolution passes. With the marker appended,
     * equal-key graph dedup prefers the unmarked JSON of any real import ('}' > ','). */
    snprintf(props, capacity, "{\"local_name\":\"%s\"%s}", local_name,
             node_builtin ? ",\"node_builtin_compat\":true" : "");
}

const cbm_gbuf_node_t *cbm_pipeline_resolve_import_node(const cbm_pipeline_ctx_t *ctx,
                                                        const char *source_rel,
                                                        const char *source_file_qn,
                                                        CBMLanguage language, const CBMImport *imp,
                                                        CBMHashTable *namespace_map,
                                                        const cbm_scala_index_t *scala_index) {
    if (!ctx || !imp || !imp->module_path) {
        return NULL;
    }

    /* A tag-dialect .cfc looks like CFScript by filename. The import kind
     * identifies template paths before the header and symbol strategies. */
    if (imp->kind == CBM_IMPORT_KIND_TEMPLATE) {
        const cbm_gbuf_node_t *target = NULL;
        cbm_include_path_decides(ctx, source_rel, CBM_LANG_CFML, imp, &target);
        return target;
    }

    /* The importing file's language gates the strategies below. */
    const char *src_base = source_rel ? source_rel : "";
    for (const char *pb = src_base; *pb; pb++) {
        if (*pb == '/' || *pb == '\\') {
            src_base = pb + SKIP_ONE;
        }
    }
    const CBMLanguage src_lang = cbm_language_for_filename(src_base);
    if (src_lang == CBM_LANG_KUSTOMIZE) {
        return resolve_kustomize_entry(ctx, source_rel, imp->module_path);
    }

    /* Prefer exact header-file nodes for C/C++ includes so same-stem source or
     * module nodes do not steal the edge target. */
    const cbm_gbuf_node_t *header_target =
        resolve_header_include(ctx, source_rel, source_file_qn, imp->module_path);
    if (header_target) {
        return header_target;
    }
    if (is_c_family_source(source_rel)) {
        const cbm_gbuf_node_t *t =
            resolve_import_strategies(ctx, source_rel, source_file_qn, imp, namespace_map, src_lang,
                                      false, language, scala_index);
        return t && t->label && strcmp(t->label, "File") == 0 ? t : NULL;
    }

    /* PHP class imports covered by a composer psr-4 prefix name exactly one
     * file; when it is absent the import stays unresolved (#1186). */
    const cbm_gbuf_node_t *psr4_target = NULL;
    switch (resolve_php_psr4_class(ctx->gbuf, source_file_qn, imp, &psr4_target)) {
    case PSR4_RESOLVED:
        return psr4_target;
    case PSR4_UNRESOLVED:
        return NULL;
    case PSR4_NOT_APPLICABLE:
        break;
    }

    const php_use_shape_t php_use = php_use_shape(source_rel, imp);
    if (php_use == PHP_USE_NONE) {
        return resolve_import_strategies(ctx, source_rel, source_file_qn, imp, namespace_map,
                                         src_lang, false, language, scala_index);
    }
    /* Any other PHP namespaced `use` resolves only through declared namespaces.
     * A global-namespace `use Closure;` and the CALLS import map (which passes
     * no namespace map) keep the generic strategies, but a PHP `use` never
     * binds to a non-PHP file. */
    if (php_use == PHP_USE_NAMESPACED && namespace_map) {
        return resolve_php_declared_use(ctx, source_file_qn, imp, namespace_map);
    }
    return resolve_import_strategies(ctx, source_rel, source_file_qn, imp, namespace_map, src_lang,
                                     true, language, scala_index);
}

/* The properties of an IMPORTS edge into buf, which holds import_props_size
 * bytes, so that no name is cut: a cut name is another name, and a cut text is
 * no JSON. Escaping makes six characters of a control byte, at most two of any
 * other. */
enum { IMPORT_PROPS_KEYS = CBM_SZ_128, JSON_ESCAPE_GROWTH = 6 };

static size_t import_props_size(const char *local, const char *member) {
    return IMPORT_PROPS_KEYS + (JSON_ESCAPE_GROWTH * (strlen(local) + strlen(member)));
}

/* Append `text` to the n bytes in buf; returns the bytes there are then. */
static int import_props_put(char *buf, int cap, int n, const char *text) {
    int len = (int)strlen(text);
    if (len >= cap - n) {
        return n;
    }
    memcpy(buf + n, text, (size_t)len + SKIP_ONE);
    return n + len;
}

static void import_props_write(char *buf, size_t size, const CBMImport *imp, const char *local,
                               const char *member, bool node_builtin) {
    int cap = (int)size;
    int n = import_props_put(buf, cap, 0, "{\"local_name\":\"");
    n += cbm_json_escape(buf + n, cap - n, local);
    if (member[0]) {
        n = import_props_put(buf, cap, n, "\",\"reexport\":\"named\",\"imported\":\"");
        n += cbm_json_escape(buf + n, cap - n, member);
    } else if (imp->reexport == CBM_REEXPORT_STAR) {
        n = import_props_put(buf, cap, n, "\",\"reexport\":\"star");
    } else if (imp->reexport == CBM_REEXPORT_NAMESPACE) {
        n = import_props_put(buf, cap, n, "\",\"reexport\":\"namespace");
    }
    bool stand_in = imp->local_name_synthesized && imp->reexport == CBM_REEXPORT_NONE;
    n = import_props_put(buf, cap, n, "\"");
    if (stand_in) {
        n = import_props_put(buf, cap, n, "," CBM_IMPORT_PROP_STAND_IN);
    }
    if (node_builtin) {
        n = import_props_put(buf, cap, n, ",\"node_builtin_compat\":true");
    }
    (void)import_props_put(buf, cap, n, "}");
}

void cbm_pipeline_insert_import_edge(const cbm_pipeline_ctx_t *ctx, const char *rel,
                                     const CBMImport *imp, const cbm_gbuf_node_t *source,
                                     const cbm_gbuf_node_t *target, struct CBMTsBarrels *barrels) {
    const char *local = imp->local_name ? imp->local_name : "";
    const char *member = imp->reexport == CBM_REEXPORT_NAMED && imp->member ? imp->member : "";
    size_t size = import_props_size(local, member);
    char small[CBM_SZ_1K];
    char *props = size <= sizeof(small) ? small : (char *)cbm_alloc(CBM_MEM_CLASS_OTHER, size);
    if (props) {
        CBMLanguage lang = cbm_language_for_filename(path_leaf(rel));
        import_props_write(props, size, imp, local, member, import_is_node_builtin(lang, imp));
    }
    /* Out of memory: the dependency alone, without its names. */
    cbm_gbuf_insert_edge(ctx->gbuf, source->id, target->id, "IMPORTS", props ? props : "{}");
    if (props != small) {
        cbm_free(CBM_MEM_CLASS_OTHER, props);
    }
    cbm_pxc_ts_barrels_request(barrels, rel, imp, target);
}

static const cbm_gbuf_node_t *php_declared_base_file(const cbm_gbuf_t *gbuf,
                                                     const CBMHashTable *map, const char *name,
                                                     const char *last) {
    char local[CBM_SZ_1K];
    char *key = import_text_copy(name, (size_t)(last - name), local, sizeof(local));
    if (!key) {
        return NULL;
    }
    for (char *p = key; *p; p++) {
        if (*p == '\\') {
            *p = '.';
        }
    }
    const cbm_gbuf_node_t *file =
        php_bucket_declaring(gbuf, cbm_ht_get(map, key), NULL, last + SKIP_ONE);
    cbm_free(CBM_MEM_CLASS_OTHER, key == local ? NULL : key);
    return file;
}

/* PHP (#3124): the project type base `b` of `def` names, read from its fully
 * qualified name (`\A\B\C`, CBMDefTypeFacts.base_fqns: the `use` aliases and
 * the namespace already applied), not its short name. The file is the one
 * the composer psr-4 map assigns, else the file declaring namespace A\B that
 * defines C; the type is the type-like node named C in that file. Returns
 * true when the name is decided: *out is that node, or NULL when no project
 * file declares it (a vendor base, `\Illuminate\...`), which must never
 * bind by short name to a same-named project class. Returns false for a
 * global-namespace name or without a namespace map: the caller keeps its
 * short-name lookup. */
bool cbm_pipeline_php_base_type(const cbm_gbuf_t *gbuf, const CBMDefinition *def, int b,
                                const cbm_gbuf_node_t **out) {
    *out = NULL;
    CBMHashTable *nsmap = cbm_pipeline_get_nsmap();
    const CBMDefTypeFacts *facts = def ? def->type_facts : NULL;
    const char *fqn = facts && facts->base_fqns ? facts->base_fqns[b] : NULL;
    if (!gbuf || !fqn || !nsmap) {
        return false;
    }
    const char *name = fqn[0] == '\\' ? fqn + SKIP_ONE : fqn;
    const char *last = strrchr(name, '\\');
    if (!last || !last[SKIP_ONE]) {
        return false;
    }
    const char *leaf = last + SKIP_ONE;
    CBMImport imp;
    memset(&imp, 0, sizeof(imp));
    imp.module_path = name;
    imp.kind = CBM_IMPORT_KIND_DEFAULT;
    const cbm_gbuf_node_t *file = NULL;
    if (resolve_php_psr4_class(gbuf, NULL, &imp, &file) != PSR4_RESOLVED) {
        file = php_declared_base_file(gbuf, nsmap, name, last);
    }
    if (!file || !file->file_path) {
        return true;
    }
    const cbm_gbuf_node_t **hits = NULL;
    int hit_count = 0;
    if (cbm_gbuf_find_by_name(gbuf, leaf, &hits, &hit_count) != 0 || !hits) {
        return true;
    }
    for (int i = 0; i < hit_count; i++) {
        const cbm_gbuf_node_t *h = hits[i];
        if (h && h->file_path && strcmp(h->file_path, file->file_path) == 0 &&
            cbm_label_is_type_like(h->label)) {
            *out = h;
            break;
        }
    }
    return true;
}

/* Java graph QNs start with the source directory. A single-type import
 * starts with the declared package and keeps every enclosing type (#1233). */
static bool java_import_matches(const cbm_gbuf_t *gbuf, const char *project,
                                const cbm_gbuf_node_t *type, CBMLanguage lang, const char *path) {
    const cbm_gbuf_node_t *file = cbm_pipeline_file_node(gbuf, project, type->file_path);
    if (!file || !file->properties_json) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(file->properties_json, strlen(file->properties_json), 0);
    const char *pkg = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "package"));
    size_t len = pkg ? strlen(pkg) : 0;
    bool matches = false;
    if (len && strncmp(path, pkg, len) == 0 && path[len] == '.') {
        CBMArena arena;
        cbm_arena_init(&arena);
        const char *module = cbm_fqn_module_source_lang(&arena, project, type->file_path, lang);
        const char *qn = module ? cbm_arena_sprintf(&arena, "%s%s", module, path + len) : NULL;
        matches = qn && strcmp(qn, type->qualified_name) == 0;
        cbm_arena_destroy(&arena);
    }
    yyjson_doc_free(doc);
    return matches;
}

bool cbm_pipeline_java_imported_base(const cbm_gbuf_t *gbuf, const char *project,
                                     const CBMImportArray *imports, const char *name,
                                     const cbm_gbuf_node_t **out) {
    *out = NULL;
    const char *path = NULL;
    for (int i = 0; imports && i < imports->count; i++) {
        const CBMImport *imp = &imports->items[i];
        if (imp->local_name && imp->module_path && strcmp(imp->local_name, name) == 0) {
            if (path && strcmp(path, imp->module_path) != 0) {
                return true;
            }
            path = imp->module_path;
        }
    }
    if (!path) {
        return false;
    }
    const cbm_gbuf_node_t **hits = NULL;
    int count = 0;
    if (cbm_gbuf_find_by_name(gbuf, name, &hits, &count) != 0) {
        return true;
    }
    bool jvm_candidate = false;
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *type = hits[i];
        if (!type || !type->file_path || !type->qualified_name ||
            !cbm_label_is_type_like(type->label)) {
            continue;
        }
        CBMLanguage lang = cbm_language_for_filename(path_leaf(type->file_path));
        if (lang != CBM_LANG_JAVA && lang != CBM_LANG_KOTLIN) {
            continue;
        }
        jvm_candidate = true;
        if (java_import_matches(gbuf, project, type, lang, path)) {
            if (*out) {
                *out = NULL;
                return true;
            }
            *out = type;
        }
    }
    return jvm_candidate;
}

/* PHP binding evidence is per File. The first field is canonical so its
 * completion bit can be invalidated without allocating, before a rebuild.
 * Node properties are exclusively owned heap strings; both writers run on
 * the coordinator before resolve workers borrow the graph read-only. */
static const char php_import_complete[] = "{\"php_imports_complete\":1,";

/* A resolver NULL can also mean unsupported input or a failed lookup. Only
 * the bounded namespace-only path and an unaliased global `use` (a class, a
 * function or a constant; php_global_use_known_absent) of a name no PHP node
 * of a label that use could bind carries admit an absence proof. A
 * covered-but-missing PSR-4 file, an aliased global use, a global use of a
 * name such a node carries, or an unavailable namespace map leaves the whole
 * file unknown; already resolved IMPORTS are still written. */
/* Whether a node of this label could be what a global `use` of this kind
 * names: a class-like type for a class use, a function for `use function`; a
 * File or Module of the name for any of them. A `use const` can name nothing
 * else the graph holds: the graph has no node for a PHP constant (a top-level
 * or namespaced `const`, a class constant and `define()` give none; PHP's
 * variable kinds are assignments only), so the proof says only that the
 * graph holds nothing a `use const` names. To revisit when constants get
 * nodes. */
static bool php_global_use_could_bind(const char *label, CBMImportKind kind) {
    if (strcmp(label, "File") == 0 || strcmp(label, "Module") == 0) {
        return true;
    }
    if (kind == CBM_IMPORT_KIND_FUNCTION) {
        return strcmp(label, "Function") == 0;
    }
    if (kind == CBM_IMPORT_KIND_CONST) {
        return false;
    }
    return strcmp(label, "Class") == 0 || strcmp(label, "Interface") == 0 ||
           strcmp(label, "Trait") == 0 || strcmp(label, "Enum") == 0;
}

/* A global-namespace `use Exception;`, `use function sprintf;` or `use const
 * PHP_EOL;` names a project symbol only when a PHP file declares one of that
 * name that such a use can bind (php_global_use_could_bind). With no such node
 * at all (namespaced ones included, so the proof stays conservative), the
 * import is absent from the project: a PHP builtin or a vendor symbol. Without
 * this a single such use left the whole file's evidence unknown, and its
 * project imports reached the PHP LSP as File QNs again.
 * Stated limits: names are compared as written (cbm_gbuf_find_by_name is an
 * exact probe) while PHP compares class and function names in any ASCII case,
 * so a project `function Foo()` does not withhold the proof for `use function
 * foo;` (no version draws that call's edge: measured on main, #3053 and this
 * change); and a function declared inside another function's body has no
 * node, so there is no edge to draw to it either. */
static bool php_global_use_known_absent(const cbm_gbuf_t *gbuf, const CBMImport *imp) {
    if (!gbuf || (imp->kind != CBM_IMPORT_KIND_DEFAULT && imp->kind != CBM_IMPORT_KIND_FUNCTION &&
                  imp->kind != CBM_IMPORT_KIND_CONST)) {
        return false;
    }
    const char *name = imp->module_path[0] == '\\' ? imp->module_path + 1 : imp->module_path;
    if (!name[0] || strcmp(name, imp->local_name) != 0) {
        return false; /* `use X as Y;` keeps the old, unknown verdict */
    }
    const cbm_gbuf_node_t **nodes = NULL;
    int count = 0;
    if (cbm_gbuf_find_by_name(gbuf, name, &nodes, &count) != 0) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *n = nodes[i];
        if (!n || !n->label || !node_in_php_file(n)) {
            continue;
        }
        if (php_global_use_could_bind(n->label, imp->kind)) {
            return false;
        }
    }
    return true;
}

static bool php_import_known_absent(const cbm_gbuf_t *gbuf, const char *rel, const CBMImport *imp,
                                    CBMHashTable *namespace_map) {
    if (!namespace_map || !imp->module_path || !imp->local_name || !imp->local_name[0] ||
        (imp->kind != CBM_IMPORT_KIND_DEFAULT && imp->kind != CBM_IMPORT_KIND_FUNCTION &&
         imp->kind != CBM_IMPORT_KIND_CONST))
        return false;
    php_use_shape_t shape = php_use_shape(rel, imp);
    if (shape == PHP_USE_GLOBAL)
        return php_global_use_known_absent(gbuf, imp);
    if (shape != PHP_USE_NAMESPACED)
        return false;
    const char *name = imp->module_path[0] == '\\' ? imp->module_path + 1 : imp->module_path;
    char key[CBM_SZ_1K];
    size_t length = strlen(name);
    if (length >= sizeof(key) || name[0] == '\\' || name[length - 1] == '\\' ||
        strstr(name, "\\\\"))
        return false;
    CBMHashTable *pkgmap = cbm_pipeline_get_pkgmap();
    if (pkgmap && imp->kind == CBM_IMPORT_KIND_DEFAULT) {
        /* The resolver does not handle Composer's fallback empty prefix.
         * Its presence therefore cannot support a negative proof either. */
        if (cbm_ht_get(pkgmap, ""))
            return false;
        for (size_t cut = length - 1; cut > 0; cut--) {
            if (name[cut - 1] != '\\')
                continue;
            memcpy(key, name, cut);
            key[cut] = '\0';
            if (cbm_ht_get(pkgmap, key))
                return false;
        }
    }
    memcpy(key, name, length + 1);
    for (char *p = key; *p; p++)
        if (*p == '\\')
            *p = '.';
    if (cbm_ht_get(namespace_map, key))
        return false;
    *strrchr(key, '.') = '\0';
    return cbm_ht_get(namespace_map, key) == NULL;
}

static bool php_json_string_eq(yyjson_val *value, const char *text) {
    return text ? yyjson_is_str(value) && yyjson_get_len(value) == strlen(text) &&
                      strcmp(yyjson_get_str(value), text) == 0
                : yyjson_is_null(value);
}

static size_t php_json_key_count(yyjson_val *obj, const char *name) {
    size_t idx, max, count = 0;
    yyjson_val *key, *value;
    yyjson_obj_foreach(obj, idx, max, key, value) {
        (void)value;
        if (php_json_string_eq(key, name))
            count++;
    }
    return count;
}

static bool php_binding_identity(yyjson_val *value, const CBMImport *imp) {
    yyjson_val *kind = yyjson_obj_get(value, "kind");
    yyjson_val *def = yyjson_obj_get(value, "is_default");
    return yyjson_is_obj(value) && yyjson_obj_size(value) == 5 && yyjson_is_int(kind) &&
           yyjson_get_int(kind) == (int)imp->kind && yyjson_is_bool(def) &&
           yyjson_get_bool(def) == imp->is_default &&
           php_json_string_eq(yyjson_obj_get(value, "local_name"), imp->local_name) &&
           php_json_string_eq(yyjson_obj_get(value, "module_path"), imp->module_path);
}

static bool php_json_add_string(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                                const char *text) {
    return text ? yyjson_mut_obj_add_strcpy(doc, obj, key, text)
                : yyjson_mut_obj_add_null(doc, obj, key);
}

static yyjson_mut_val *php_binding_json(yyjson_mut_doc *doc, const CBMImport *imp,
                                        const char *target) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (!obj || !php_json_add_string(doc, obj, "local_name", imp->local_name) ||
        !php_json_add_string(doc, obj, "module_path", imp->module_path) ||
        !yyjson_mut_obj_add_int(doc, obj, "kind", imp->kind) ||
        !yyjson_mut_obj_add_bool(doc, obj, "is_default", imp->is_default) ||
        !php_json_add_string(doc, obj, "target", target)) {
        return NULL;
    }
    return obj;
}

/* Validate the entire snapshot, including bindings that coalesced into one
 * (source, target, local_name) edge. A positive insertion ID alone is not
 * evidence that all properties and secondary indexes were stored. */
static bool php_read_binding_snapshot(const cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *file,
                                      const CBMFileResult *result, const char *json,
                                      cbm_php_vendor_names_t *out) {
    if (!json || strncmp(json, php_import_complete, sizeof(php_import_complete) - 1) != 0)
        return false;
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    if (!doc)
        return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *manifest = yyjson_obj_get(root, "php_import_bindings");
    int count = result->imports.count;
    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    const char **targets = NULL;
    int *seen = NULL;
    bool ok =
        count >= 0 && (count == 0 || result->imports.items) &&
        php_json_key_count(root, "php_imports_complete") == 1 &&
        php_json_key_count(root, "php_import_bindings") == 1 && yyjson_is_arr(manifest) &&
        yyjson_arr_size(manifest) == (size_t)count &&
        cbm_gbuf_find_edges_by_source_type(gbuf, file->id, "IMPORTS", &edges, &edge_count) == 0 &&
        edge_count >= 0 && (edge_count == 0 || edges);
    if (!ok)
        goto done;
    size_t slots = count > 0 ? (size_t)count : 1;
    if (slots > SIZE_MAX / sizeof(*targets) || slots > SIZE_MAX / sizeof(*seen)) {
        ok = false;
        goto done;
    }
    targets = cbm_calloc(CBM_MEM_CLASS_OTHER, slots * sizeof(*targets));
    seen = cbm_calloc(CBM_MEM_CLASS_OTHER, slots * sizeof(*seen));
    if (!targets || !seen) {
        ok = false;
        goto done;
    }
    for (int i = 0; ok && i < count; i++) {
        yyjson_val *entry = yyjson_arr_get(manifest, (size_t)i);
        yyjson_val *target = yyjson_obj_get(entry, "target");
        ok = php_binding_identity(entry, &result->imports.items[i]);
        if (yyjson_is_str(target)) {
            const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(gbuf, yyjson_get_str(target));
            ok = ok && node && node->id != file->id && node->qualified_name &&
                 php_json_string_eq(target, node->qualified_name);
            if (ok)
                targets[i] = node->qualified_name;
        } else if (!yyjson_is_null(target)) {
            ok = false;
        }
    }
    for (int e = 0; ok && e < edge_count; e++) {
        const cbm_gbuf_edge_t *edge = edges[e];
        if (!edge) {
            ok = false;
            break;
        }
        const cbm_gbuf_node_t *target = cbm_gbuf_find_by_id(gbuf, edge->target_id);
        yyjson_doc *edoc = edge->properties_json ? yyjson_read(edge->properties_json,
                                                               strlen(edge->properties_json), 0)
                                                 : NULL;
        yyjson_val *obj = edoc ? yyjson_doc_get_root(edoc) : NULL;
        yyjson_val *local = yyjson_obj_get(obj, "local_name");
        yyjson_val *bindings = yyjson_obj_get(obj, "php_import_bindings");
        ok = target && target->qualified_name && yyjson_is_obj(obj) && yyjson_obj_size(obj) == 2 &&
             yyjson_is_str(local) && yyjson_is_arr(bindings) && yyjson_arr_size(bindings) > 0;
        for (size_t b = 0; ok && b < yyjson_arr_size(bindings); b++) {
            yyjson_val *binding = yyjson_arr_get(bindings, b);
            int match = -1;
            for (int i = 0; i < count; i++) {
                if (targets[i] && strcmp(targets[i], target->qualified_name) == 0 &&
                    php_binding_identity(binding, &result->imports.items[i]) &&
                    php_json_string_eq(local, result->imports.items[i].local_name) &&
                    php_json_string_eq(yyjson_obj_get(binding, "target"), targets[i])) {
                    if (match != -1) {
                        ok = false;
                        break;
                    }
                    match = i;
                }
            }
            if (match < 0 || ++seen[match] != 1)
                ok = false;
        }
        yyjson_doc_free(edoc);
    }
    for (int i = 0; ok && i < count; i++)
        ok = seen[i] == (targets[i] ? 1 : 0);
done:
    if (ok) {
        out->imports = &result->imports;
        out->targets = targets;
        targets = NULL;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, targets);
    cbm_free(CBM_MEM_CLASS_OTHER, seen);
    yyjson_doc_free(doc);
    return ok;
}

/* Shared by the sequential and parallel PHP IMPORTS writers. Other languages
 * retain their original writer and property layout. */
int cbm_pipeline_php_create_import_edges(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                         const char *rel, const char *file_qn,
                                         const cbm_gbuf_node_t *file, CBMHashTable *namespace_map) {
    char *old_json = file->properties_json;
    if (old_json && strncmp(old_json, php_import_complete, sizeof(php_import_complete) - 1) == 0)
        old_json[sizeof(php_import_complete) - 3] = '0';

    int count = result->imports.count;
    if (count < 0 || (count > 0 && !result->imports.items))
        return 0;
    size_t slots = count > 0 ? (size_t)count : 1;
    if (slots > SIZE_MAX / sizeof(const cbm_gbuf_node_t *))
        return 0;
    const cbm_gbuf_node_t **targets = cbm_calloc(CBM_MEM_CLASS_OTHER, slots * sizeof(*targets));
    yyjson_doc *old = old_json ? yyjson_read(old_json, strlen(old_json), 0) : NULL;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
    yyjson_mut_val *manifest = doc ? yyjson_mut_arr(doc) : NULL;
    bool ok = targets && root && manifest &&
              (!old_json || (old && yyjson_is_obj(yyjson_doc_get_root(old)))) &&
              yyjson_mut_obj_add_int(doc, root, "php_imports_complete", 1) &&
              yyjson_mut_obj_add_val(doc, root, "php_import_bindings", manifest);
    int written = 0;
    bool complete = true;
    if (!ok)
        goto done;
    yyjson_mut_doc_set_root(doc, root);
    if (old) {
        size_t idx, max;
        yyjson_val *key, *value;
        yyjson_obj_foreach(yyjson_doc_get_root(old), idx, max, key, value) {
            const char *name = yyjson_get_str(key);
            if (strcmp(name, "php_imports_complete") == 0 ||
                strcmp(name, "php_import_bindings") == 0)
                continue;
            yyjson_mut_val *copy = yyjson_val_mut_copy(doc, value);
            if (!copy || !yyjson_mut_obj_add_val(doc, root, name, copy)) {
                goto done;
            }
        }
    }
    for (int i = 0; i < count; i++) {
        const CBMImport *imp = &result->imports.items[i];
        targets[i] = imp->module_path
                         ? cbm_pipeline_resolve_import_node(ctx, rel, file_qn, CBM_LANG_PHP, imp,
                                                            namespace_map, NULL)
                         : NULL;
        if (targets[i] && targets[i]->id == file->id)
            targets[i] = NULL;
        if (!targets[i] && !php_import_known_absent(ctx->gbuf, rel, imp, namespace_map))
            complete = false;
        yyjson_mut_val *entry =
            php_binding_json(doc, imp, targets[i] ? targets[i]->qualified_name : NULL);
        if (!entry || !yyjson_mut_arr_add_val(manifest, entry)) {
            goto done;
        }
    }
    for (int i = 0; ok && i < count; i++) {
        if (!targets[i])
            continue;
        const char *local = result->imports.items[i].local_name;
        if (!local || !local[0]) {
            ok = false;
            break;
        }
        bool prior = false;
        for (int j = 0; j < i; j++)
            if (targets[j] && targets[j]->id == targets[i]->id &&
                result->imports.items[j].local_name &&
                strcmp(local, result->imports.items[j].local_name) == 0)
                prior = true;
        if (prior)
            continue;
        yyjson_mut_val *edge = yyjson_mut_obj(doc);
        yyjson_mut_val *bindings = yyjson_mut_arr(doc);
        ok = edge && bindings && yyjson_mut_obj_add_strcpy(doc, edge, "local_name", local) &&
             yyjson_mut_obj_add_val(doc, edge, "php_import_bindings", bindings);
        for (int j = i; ok && j < count; j++) {
            if (!targets[j] || targets[j]->id != targets[i]->id ||
                !result->imports.items[j].local_name ||
                strcmp(local, result->imports.items[j].local_name) != 0)
                continue;
            yyjson_mut_val *entry =
                php_binding_json(doc, &result->imports.items[j], targets[j]->qualified_name);
            ok = entry && yyjson_mut_arr_add_val(bindings, entry);
        }
        char *props = ok ? yyjson_mut_val_write(edge, 0, NULL) : NULL;
        ok = props &&
             cbm_gbuf_insert_edge(ctx->gbuf, file->id, targets[i]->id, "IMPORTS", props) > 0;
        free(props);
        if (ok)
            written++;
    }
    if (ok && complete) {
        char *props = yyjson_mut_write(doc, 0, NULL);
        cbm_php_vendor_names_t check = {0};
        if (props && php_read_binding_snapshot(ctx->gbuf, file, result, props, &check)) {
            /* Failure leaves the earlier completion bit disabled. */
            (void)cbm_gbuf_node_set_properties_json(ctx->gbuf, (cbm_gbuf_node_t *)file, props);
        }
        cbm_pipeline_php_vendor_names_free(&check);
        free(props);
    }
done:
    yyjson_doc_free(old);
    yyjson_mut_doc_free(doc);
    cbm_free(CBM_MEM_CLASS_OTHER, targets);
    return written;
}

/* The File node of the path `rel`, or NULL. */
static const cbm_gbuf_node_t *file_node_of(const cbm_gbuf_t *gbuf, const char *project_name,
                                           const char *rel) {
    char *qn = cbm_pipeline_fqn_file(project_name, rel);
    const cbm_gbuf_node_t *file = qn ? cbm_gbuf_find_by_qn(gbuf, qn) : NULL;
    free(qn);
    return file;
}

void cbm_pipeline_php_vendor_names_build(const cbm_gbuf_t *gbuf, const char *project_name,
                                         const char *rel, const CBMFileResult *result,
                                         cbm_php_vendor_names_t *out) {
    memset(out, 0, sizeof(*out));
    if (!gbuf || !result || !rel || cbm_language_for_filename(path_leaf(rel)) != CBM_LANG_PHP)
        return;
    const cbm_gbuf_node_t *file = file_node_of(gbuf, project_name, rel);
    if (file)
        (void)php_read_binding_snapshot(gbuf, file, result, file->properties_json, out);
}

void cbm_pipeline_php_vendor_names_free(cbm_php_vendor_names_t *value) {
    if (value) {
        cbm_free(CBM_MEM_CLASS_OTHER, value->targets);
        memset(value, 0, sizeof(*value));
    }
}

static bool php_vendor_kind(const cbm_php_vendor_names_t *value, const char *name, int kind) {
    if (!value || !value->targets || !value->imports || !name || name[0] == '\\')
        return false;
    size_t length = 0;
    while (php_ident_byte((unsigned char)name[length]))
        length++;
    if (length == 0)
        return false;
    for (int i = 0; i < value->imports->count; i++) {
        const CBMImport *imp = &value->imports->items[i];
        if (!imp->local_name || !imp->module_path || value->targets[i] ||
            (kind >= 0 && (int)imp->kind != kind))
            continue;
        if (strlen(imp->local_name) == length && strncmp(imp->local_name, name, length) == 0)
            return true;
    }
    return false;
}

bool cbm_pipeline_php_vendor_bound(const cbm_php_vendor_names_t *value, const char *name) {
    return php_vendor_kind(value, name, CBM_IMPORT_KIND_DEFAULT);
}

/* Existing occurrence metadata can identify a constructor or a type without
 * adding serialized fields. If its tree/source was not retained, -1 preserves
 * uncertainty: only an unresolved matching import can veto a guessed edge. */
static int php_import_kind_at_site(const CBMFileResult *result, uint32_t start, uint32_t end,
                                   CBMSourceOrigin origin, bool call) {
    if (!result || origin != CBM_SOURCE_ORIGIN_RAW || end <= start)
        return -1;
    if (result->cached_tree) {
        TSNode node = ts_node_descendant_for_byte_range(ts_tree_root_node(result->cached_tree),
                                                        start, end - 1);
        for (int depth = 0; !ts_node_is_null(node) && depth < 16; depth++) {
            const char *type = ts_node_type(node);
            if (strcmp(type, "named_type") == 0 || strcmp(type, "base_clause") == 0 ||
                strcmp(type, "class_interface_clause") == 0)
                return CBM_IMPORT_KIND_DEFAULT;
            if (strcmp(type, "object_creation_expression") == 0 ||
                strcmp(type, "scoped_call_expression") == 0 ||
                strcmp(type, "class_constant_access_expression") == 0) {
                TSNode scope = ts_node_named_child(node, 0);
                if (call || (!ts_node_is_null(scope) && ts_node_start_byte(scope) <= start &&
                             ts_node_end_byte(scope) >= end))
                    return CBM_IMPORT_KIND_DEFAULT;
                break;
            }
            if (strcmp(type, "function_call_expression") == 0) {
                TSNode function = ts_node_child_by_field_name(node, "function", 8);
                if (call || (!ts_node_is_null(function) && ts_node_start_byte(function) <= start &&
                             ts_node_end_byte(function) >= end))
                    return CBM_IMPORT_KIND_FUNCTION;
                break;
            }
            if (strcmp(type, "namespace_use_declaration") == 0 ||
                strcmp(type, "method_declaration") == 0 || strcmp(type, "function_definition") == 0)
                break;
            node = ts_node_parent(node);
        }
    }
    if (call && result->source && end <= (uint32_t)result->source_len && end - start > 3 &&
        memcmp(result->source + start, "new", 3) == 0 &&
        isspace((unsigned char)result->source[start + 3]))
        return CBM_IMPORT_KIND_DEFAULT;
    return -1;
}

bool cbm_pipeline_php_vendor_call(const cbm_php_vendor_names_t *value, const CBMFileResult *result,
                                  const CBMCall *call) {
    if (!call || !call->callee_name)
        return false;
    int kind = strstr(call->callee_name, "::")
                   ? CBM_IMPORT_KIND_DEFAULT
                   : php_import_kind_at_site(result, call->site_start_byte, call->site_end_byte,
                                             call->source_origin, true);
    return php_vendor_kind(value, call->callee_name, kind);
}

bool cbm_pipeline_php_vendor_usage(const cbm_php_vendor_names_t *value, const CBMFileResult *result,
                                   const CBMUsage *usage) {
    if (!usage)
        return false;
    int kind = php_import_kind_at_site(result, usage->site_start_byte, usage->site_end_byte,
                                       usage->source_origin, false);
    return php_vendor_kind(value, usage->ref_name, kind);
}

/* ── File node package property ──────────────────────────────────── */

/* Persist a file's package clause on its File node so an incremental run
 * can rebuild the namespace map and the Scala index for the files it does
 * not re-extract (see incr_load_stored_namespaces). */
static bool file_node_set_package(const cbm_pipeline_ctx_t *ctx, const char *file_qn,
                                  const char *rel, const char *namespace_name) {
    cbm_gbuf_node_t *node = (cbm_gbuf_node_t *)cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    if (!node || !node->label || strcmp(node->label, "File") != 0 || !node->file_path ||
        strcmp(node->file_path, rel) != 0) {
        return true;
    }
    /* Append to the existing object ({"extension":".scala"}); the previous
     * generation's value is gone with the purge of a changed file, so a
     * `package` key already present means this pass set it, or the file is
     * one the pass does not re-extract. */
    const char *props = node->properties_json ? node->properties_json : "{}";
    if (strstr(props, "\"package\":")) {
        return true;
    }
    size_t props_len = strlen(props);
    if (props_len < 2 || props[props_len - 1] != '}') {
        return false;
    }
    /* cbm_json_escape can emit six bytes per control character. A shortened
     * value would change the namespace key when the next run reads it back. */
    static const char field[] = ",\"package\":\"";
    size_t len = strlen(namespace_name);
    if (len > (INT_MAX - 1) / 6)
        return false;
    int escape_cap = (int)(len * 6 + 1);
    size_t extra = sizeof(field) + (size_t)escape_cap + 2;
    if (props_len > SIZE_MAX - extra)
        return false;
    char local[PKGMAP_PATH_BUF * 2];
    size_t cap = props_len + extra;
    char *json = cap <= sizeof(local) ? local : cbm_alloc(CBM_MEM_CLASS_OTHER, cap);
    if (!json)
        return false;
    size_t pos = props_len - 1;
    memcpy(json, props, pos);
    size_t start = props_len == 2 ? 1 : 0;
    memcpy(json + pos, field + start, sizeof(field) - 1 - start);
    pos += sizeof(field) - 1 - start;
    pos += (size_t)cbm_json_escape(json + pos, escape_cap, namespace_name);
    memcpy(json + pos, "\"}", sizeof("\"}"));
    bool ok = cbm_gbuf_node_set_properties_json(ctx->gbuf, node, json) == 0;
    if (json != local)
        cbm_free(CBM_MEM_CLASS_OTHER, json);
    return ok;
}

/* ── Namespace map ───────────────────────────────────────────────── */

/* Go has no content probe. Reuse discovery's classifier so extension
 * overrides and suffixes that belong to other probes keep their precedence. */
static bool is_go_package_file(const char *rel) {
    return cbm_language_classify(path_leaf(rel), NULL, 0, false, false) == CBM_LANG_GO;
}

/* Clear *file_qn if the map takes ownership. */
static bool namespace_map_put(CBMHashTable *map, const char *namespace_name, char **file_qn) {
    char *key = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, namespace_name);
    if (!key)
        return false;
    for (char *p = key; *p; p++) {
        if (*p == '\\' || *p == ':' || *p == '/')
            *p = '.';
    }
    /* Insertion and allocation failure both return NULL. Verify which
     * pointers the table adopted before releasing the others. */
    const char *stored = cbm_ht_get_key(map, key);
    if (!stored) {
        cbm_ht_set(map, key, *file_qn);
        bool took_key = cbm_ht_get_key(map, key) == key;
        bool took_value = cbm_ht_get(map, key) == *file_qn;
        if (!took_key)
            cbm_free(CBM_MEM_CLASS_OTHER, key);
        if (took_value)
            *file_qn = NULL;
        return took_key && took_value;
    }
    /* Keep the borrowed key stable when appending a sibling. */
    cbm_free(CBM_MEM_CLASS_OTHER, key);
    const char *cur = cbm_ht_get(map, stored);
    size_t cur_len = cur ? strlen(cur) : 0, file_len = strlen(*file_qn);
    if (!cur || file_len > SIZE_MAX - 2 || cur_len > SIZE_MAX - file_len - 2)
        return false;
    size_t need = cur_len + 1 + file_len + 1;
    char *combined = malloc(need);
    if (!combined)
        return false;
    snprintf(combined, need, "%s\n%s", cur, *file_qn);
    cbm_ht_set(map, stored, combined);
    if (cbm_ht_get(map, stored) != combined) {
        free(combined);
        return false;
    }
    free((void *)cur);
    return true;
}

/* The namespace names themselves, so a caller that has parked some results on
 * disk can still contribute their namespaces (see
 * cbm_result_spill_namespace). A file missing from this map does not fail to
 * resolve -- it resolves DIFFERENTLY, through the looser fallback, which is why
 * an incomplete map changed edge counts in both directions rather than only
 * losing edges. */
static CBMHashTable *namespace_map_build(const cbm_pipeline_ctx_t *ctx, const char *project_name,
                                         const char *const *namespaces, const char *const *rels,
                                         int count) {
    /* NULL means no namespace information (e.g. the CALLS import map), while
     * an empty map means no project file declares a namespace. A partial map
     * cannot prove a PHP import absent, so every construction failure returns
     * NULL after releasing the accumulated entries. */
    if (count < 0 || (count > 0 && (!namespaces || !rels)))
        return NULL;
    CBMHashTable *map = cbm_ht_create(CBM_SZ_64);
    if (!map) {
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        const char *namespace_name = namespaces[i];
        if (!namespace_name || !namespace_name[0]) {
            continue;
        }
        char *file_qn = rels[i] ? cbm_pipeline_fqn_file(project_name, rels[i]) : NULL;
        bool ok = file_qn && (!ctx || file_node_set_package(ctx, file_qn, rels[i], namespace_name));
        /* A Go package name identifies siblings, never a global import path. */
        if (ok) {
            if (is_go_package_file(rels[i]))
                ok = !ctx || cbm_gbuf_note_package(ctx->gbuf, rels[i], namespace_name);
            else
                ok = namespace_map_put(map, namespace_name, &file_qn);
        }
        free(file_qn);
        if (!ok) {
            cbm_pipeline_namespace_map_free(map);
            return NULL;
        }
    }
    return map;
}

CBMHashTable *cbm_pipeline_namespace_map_build_names(const char *project_name,
                                                     const char *const *namespaces,
                                                     const char *const *rels, int count) {
    return namespace_map_build(NULL, project_name, namespaces, rels, count);
}

/* Convenience for callers whose results are all in memory (the sequential
 * definitions pass). A caller that can SPILL must use the _names variant and
 * fill the parked slots from cbm_result_spill_namespace, or its map silently
 * loses those files. */
CBMHashTable *cbm_pipeline_namespace_map_build(const char *project_name,
                                               CBMFileResult *const *results,
                                               const char *const *rels, int count) {
    if (count < 0 || (count > 0 && (!results || !rels)) ||
        (size_t)count > SIZE_MAX / sizeof(char *))
        return NULL;
    if (count == 0)
        return cbm_pipeline_namespace_map_build_names(project_name, NULL, rels, 0);
    const char **names = cbm_calloc(CBM_MEM_CLASS_OTHER, (size_t)count * sizeof(char *));
    if (!names) {
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        names[i] = results[i] ? results[i]->namespace_name : NULL;
    }
    CBMHashTable *map = cbm_pipeline_namespace_map_build_names(project_name, names, rels, count);
    cbm_free(CBM_MEM_CLASS_OTHER, names);
    return map;
}

static void ns_map_free_entry(const char *key, void *value, void *ud) {
    (void)ud;
    cbm_free(CBM_MEM_CLASS_OTHER, (void *)key);
    free(value);
}

void cbm_pipeline_namespace_map_free(CBMHashTable *map) {
    if (!map) {
        return;
    }
    cbm_ht_foreach(map, ns_map_free_entry, NULL);
    cbm_ht_free(map);
}

/* ── Scala top-level index ───────────────────────────────────────── */

typedef struct {
    char *namespace_name; /* dot-normalized package clause */
    char *module_qn;      /* language-aware module QN of the declaring file (qn_arena) */
    bool declares_only;   /* a .proto or Groovy file: only `declaring` knows its names */
} scala_file_entry_t;

/* A .proto, for the classes generated from it, and Groovy. The namespace map
 * and the Scala index leave them out: there an import of another language would
 * take the first file of the package for the class it names. */
bool cbm_package_for_jvm_only(CBMLanguage lang) {
    return lang == CBM_LANG_PROTOBUF || lang == CBM_LANG_GROOVY;
}

typedef struct {
    CBMHashTable *files; /* rel path -> scala_file_entry_t (build-time only) */
    cbm_scala_index_t *index;
    const cbm_pipeline_ctx_t *ctx;
    bool symbols; /* a Scala importer reads `symbols` and `packages` */
    bool failed;
    bool test_fail_symbol;
} scala_index_build_t;

/* The language whose module QN a file's top-level symbols hang off.
 * Directory-module languages (Java, Go) put `class Outer` in Outer.java at
 * <dir>.Outer, so <dir> is the module and Outer's methods and nested types
 * sit two segments below it; stem-module languages (Scala `object Foo` in
 * Foo.scala is Foo.Foo) use the file stem. The module QN itself comes from
 * cbm_fqn_module_source_lang, the helper the extractor's definition QNs are
 * built with, so both sides apply the same rule. */
static CBMLanguage pkgmap_file_language(const char *rel) {
    const char *base = rel;
    for (const char *p = rel; *p; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + SKIP_ONE;
        }
    }
    return cbm_language_for_filename(base);
}

/* Keep the two smallest File nodes of a package (see scala_package_files_t). */
static bool scala_index_note_package_file(cbm_scala_index_t *index, const char *package,
                                          const cbm_gbuf_node_t *file_node) {
    if (!index->packages) {
        index->packages = cbm_ht_create(CBM_SZ_64);
        if (!index->packages) {
            return false;
        }
    }
    scala_package_files_t *pf = cbm_ht_get(index->packages, package);
    if (!pf) {
        pf = cbm_calloc(CBM_MEM_CLASS_OTHER, sizeof(*pf));
        char *key = pf ? cbm_mem_strdup(CBM_MEM_CLASS_OTHER, package) : NULL;
        if (key) {
            pf->first = file_node;
            cbm_ht_set(index->packages, key, pf);
            if (cbm_ht_get(index->packages, key) == pf) {
                return true; /* index owns key and pf */
            }
        }
        cbm_free(CBM_MEM_CLASS_OTHER, key);
        cbm_free(CBM_MEM_CLASS_OTHER, pf);
        return false;
    }
    int c = strcmp(file_node->qualified_name, pf->first->qualified_name);
    if (c < 0) {
        pf->second = pf->first;
        pf->first = file_node;
    } else if (c > 0 &&
               (!pf->second || strcmp(file_node->qualified_name, pf->second->qualified_name) < 0)) {
        pf->second = file_node;
    }
    return true;
}

static bool scala_index_note_symbol(cbm_scala_index_t *index, const char *package, const char *tail,
                                    const cbm_gbuf_node_t *node, bool fail_key) {
    if (!index->symbols) {
        index->symbols = cbm_ht_create(CBM_SZ_256);
        if (!index->symbols) {
            return false;
        }
    }
    char local[PKGMAP_PATH_BUF];
    char *key = fail_key ? NULL : format_import_key(local, sizeof(local), "%s.%s", package, tail);
    if (!key) {
        return false;
    }
    const char *stored_key = cbm_ht_get_key(index->symbols, key);
    if (stored_key) {
        if (key != local) {
            cbm_free(CBM_MEM_CLASS_OTHER, key);
        }
        const cbm_gbuf_node_t *previous = cbm_ht_get(index->symbols, stored_key);
        if (previous == node || previous == &scala_toplevel_ambiguous) {
            return true;
        }
        cbm_ht_set(index->symbols, stored_key, (void *)&scala_toplevel_ambiguous);
        return cbm_ht_get(index->symbols, stored_key) == &scala_toplevel_ambiguous;
    }
    char *owned = key == local ? cbm_mem_strdup(CBM_MEM_CLASS_OTHER, key) : key;
    if (!owned) {
        return false;
    }
    cbm_ht_set(index->symbols, owned, (void *)node);
    if (cbm_ht_get_key(index->symbols, owned) == owned) {
        return true; /* index owns key */
    }
    cbm_free(CBM_MEM_CLASS_OTHER, owned);
    return false;
}

/* Note the file `rel` as declaring `key`. */
static void note_declaring_file(scala_index_build_t *b, const char *key, const char *rel) {
    const cbm_gbuf_node_t *file = file_node_of(b->ctx->gbuf, b->ctx->project_name, rel);
    cbm_scala_index_t *index = b->index;
    if (!file || !index->declaring) {
        return;
    }
    declaring_file_t *first = cbm_ht_get(index->declaring, key);
    if (first && first->file == file) {
        return; /* overloads of one file; a second entry of a file is harmless */
    }
    const char *stored =
        first ? cbm_ht_get_key(index->declaring, key) : cbm_arena_strdup(&index->arena, key);
    declaring_file_t *entry = cbm_arena_alloc(&index->arena, sizeof(*entry));
    if (!stored || !entry) {
        b->failed = true;
        return;
    }
    *entry = (declaring_file_t){.file = file, .next = first};
    cbm_ht_set(index->declaring, stored, entry);
    b->failed = cbm_ht_get(index->declaring, stored) != entry;
}

/* The names a file declares without a node: the class a Kotlin file's
 * top-level functions stand in for Java (`Names.kt` is NamesKt), and the
 * package a .proto generates its classes into. */
static void note_file_names(scala_index_build_t *b, const char *rel, const scala_file_entry_t *fe,
                            CBMLanguage lang) {
    const char *base = strrchr(rel, '/');
    base = base ? base + SKIP_ONE : rel;
    char key[PKGMAP_PATH_BUF];
    int n = 0;
    if (lang == CBM_LANG_PROTOBUF) {
        n = snprintf(key, sizeof(key), ":%s", fe->namespace_name);
    } else if (lang == CBM_LANG_KOTLIN) {
        n = snprintf(key, sizeof(key), "%s.%c%.*sKt", fe->namespace_name,
                     toupper((unsigned char)base[0]), (int)strcspn(base + SKIP_ONE, "."),
                     base + SKIP_ONE);
    }
    if (n > 0 && n < (int)sizeof(key)) {
        note_declaring_file(b, key, rel);
    }
}

/* Note `node`'s file as declaring it when the node is top-level in it: its QN is
 * <module QN>.<Name>. A Kotlin `val` counts too. */
static void scala_index_note_declaration(scala_index_build_t *b, const cbm_gbuf_node_t *node,
                                         const scala_file_entry_t *fe) {
    if (!import_targetable_label(node->label) && strcmp(node->label, "Variable") != 0) {
        return;
    }
    size_t mod_len = strlen(fe->module_qn);
    const char *qn = node->qualified_name;
    if (strncmp(qn, fe->module_qn, mod_len) != 0 || qn[mod_len] != '.') {
        return;
    }
    const char *tail = qn + mod_len + SKIP_ONE;
    char key[PKGMAP_PATH_BUF];
    int n = snprintf(key, sizeof(key), "%s.%s", fe->namespace_name, node->name);
    if (strchr(tail, '.') || n < 0 || (size_t)n >= sizeof(key)) {
        return;
    }
    note_declaring_file(b, key, node->file_path);
}

/* A node is top-level when its QN is exactly <module QN>.<Name>, one segment
 * below the declaring file's module. Nested classes and methods carry deeper
 * QNs. Module and File nodes share those QN shapes but declare nothing
 * importable; a File node of a declaring file is instead a candidate for the
 * package's `import pkg._` target. */
static void scala_index_visit_node(const cbm_gbuf_node_t *node, void *ud) {
    scala_index_build_t *b = ud;
    if (b->failed || !node || !node->label || !node->qualified_name || !node->file_path ||
        !node->name || strcmp(node->label, "Module") == 0 ||
        !cbm_gbuf_node_name_lookup(node)) { /* imports name it: never a typed-only node */
        return;
    }
    const scala_file_entry_t *fe =
        (const scala_file_entry_t *)cbm_ht_get(b->files, node->file_path);
    if (!fe) {
        return;
    }
    if (b->index->declaring && strcmp(node->label, "File") != 0) {
        scala_index_note_declaration(b, node, fe);
    }
    if (b->failed || !b->symbols || fe->declares_only || !import_targetable_label(node->label)) {
        return;
    }
    if (strcmp(node->label, "File") == 0) {
        b->failed = !scala_index_note_package_file(b->index, fe->namespace_name, node);
        return;
    }
    size_t mod_len = strlen(fe->module_qn);
    const char *qn = node->qualified_name;
    if (strncmp(qn, fe->module_qn, mod_len) != 0 || qn[mod_len] != '.' || !qn[mod_len + 1] ||
        strchr(qn + mod_len + 1, '.')) {
        return;
    }
    bool fail_key = b->test_fail_symbol && b->index->symbols;
    b->failed =
        !scala_index_note_symbol(b->index, fe->namespace_name, qn + mod_len + 1, node, fail_key);
}

static void scala_index_free_file_entry(const char *key, void *value, void *ud) {
    (void)key; /* borrowed from the caller's rels array */
    (void)ud;
    scala_file_entry_t *fe = value;
    cbm_free(CBM_MEM_CLASS_OTHER, fe->namespace_name); /* module_qn lives in qn_arena */
    cbm_free(CBM_MEM_CLASS_OTHER, fe);
}

static void scala_index_free_symbol(const char *key, void *value, void *ud) {
    (void)value; /* borrowed gbuf node or the ambiguity marker */
    (void)ud;
    cbm_free(CBM_MEM_CLASS_OTHER, (void *)key);
}

static void scala_index_free_package(const char *key, void *value, void *ud) {
    (void)ud;
    cbm_free(CBM_MEM_CLASS_OTHER, value); /* File nodes are borrowed */
    cbm_free(CBM_MEM_CLASS_OTHER, (void *)key);
}

static void scala_index_free(cbm_scala_index_t *index) {
    if (!index) {
        return;
    }
    if (index->declaring) {
        cbm_ht_free(index->declaring);
        cbm_arena_destroy(&index->arena);
    }
    if (index->symbols) {
        cbm_ht_foreach(index->symbols, scala_index_free_symbol, NULL);
        cbm_ht_free(index->symbols);
    }
    if (index->packages) {
        cbm_ht_foreach(index->packages, scala_index_free_package, NULL);
        cbm_ht_free(index->packages);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, index);
}

static bool scala_index_add_file(scala_index_build_t *build, CBMArena *qn_arena,
                                 const char *project, const char *rel, const char *namespace_name) {
    if (!build->files) {
        build->files = cbm_ht_create(CBM_SZ_64);
        if (!build->files) {
            return false;
        }
    }
    scala_file_entry_t *fe = cbm_calloc(CBM_MEM_CLASS_OTHER, sizeof(*fe));
    if (!fe) {
        return false;
    }
    fe->namespace_name = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, namespace_name);
    CBMLanguage lang = pkgmap_file_language(rel);
    fe->declares_only = cbm_package_for_jvm_only(lang);
    fe->module_qn = cbm_fqn_module_source_lang(qn_arena, project, rel, lang);
    if (!fe->namespace_name || !fe->module_qn) {
        scala_index_free_file_entry(rel, fe, NULL);
        return false;
    }
    for (char *p = fe->namespace_name; *p; p++) {
        if (*p == '\\' || *p == ':' || *p == '/') {
            *p = '.';
        }
    }
    void *prev = cbm_ht_set(build->files, rel, fe);
    if (prev) {
        scala_index_free_file_entry(rel, prev, NULL);
    }
    if (cbm_ht_get(build->files, rel) == fe) {
        return true;
    }
    scala_index_free_file_entry(rel, fe, NULL);
    return false;
}

/* Every file declaring a namespace contributes, not only Scala ones: a Scala
 * import routinely names a Java class of the same (mixed) package. */
static cbm_scala_index_t *scala_index_build(const cbm_pipeline_ctx_t *ctx,
                                            const char *const *namespaces, const char *const *rels,
                                            int count, bool for_scala, bool for_declarations) {
    scala_index_build_t b = {.ctx = ctx, .symbols = for_scala};
    b.index = cbm_calloc(CBM_MEM_CLASS_OTHER, sizeof(*b.index));
    if (!b.index) {
        return NULL;
    }
    if (for_declarations) {
        b.index->declaring = cbm_ht_create(CBM_SZ_1K);
        if (!b.index->declaring) {
            scala_index_free(b.index);
            return NULL;
        }
        cbm_arena_init(&b.index->arena);
    }
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    b.test_fail_symbol = (ctx->test_fault_mask & CBM_PIPELINE_TEST_FAULT_SCALA_SYMBOL_NULL) != 0;
#endif
    CBMArena qn_arena; /* the declaring files' module QNs, build-time only */
    cbm_arena_init_lazy(&qn_arena, CBM_ARENA_DEFAULT_BLOCK_SIZE);
    for (int i = 0; i < count; i++) {
        if (!namespaces[i] || !namespaces[i][0] || !rels[i] || is_go_package_file(rels[i])) {
            continue;
        }
        if (!scala_index_add_file(&b, &qn_arena, ctx->project_name, rels[i], namespaces[i])) {
            b.failed = true;
            break;
        }
        const scala_file_entry_t *fe = cbm_ht_get(b.files, rels[i]);
        if (for_declarations) {
            note_file_names(&b, rels[i], fe, pkgmap_file_language(rels[i]));
            if (b.failed) {
                break;
            }
        }
    }
    if (b.files) {
        if (!b.failed) {
            cbm_gbuf_foreach_node(ctx->gbuf, scala_index_visit_node, &b);
        }
        cbm_ht_foreach(b.files, scala_index_free_file_entry, NULL);
        cbm_ht_free(b.files);
    }
    cbm_arena_destroy(&qn_arena);
    if (b.failed) {
        scala_index_free(b.index);
        return NULL;
    }
    return b.index;
}

/* ── Import maps ─────────────────────────────────────────────────── */

static int file_namespace_cmp(const void *left, const void *right) {
    const cbm_file_namespace_t *a = left;
    const cbm_file_namespace_t *b = right;
    return strcmp(a->rel_path, b->rel_path);
}

void cbm_pipeline_import_maps_build(const cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                    int file_count, const char *const *namespaces,
                                    CBMHashTable **namespace_map, cbm_scala_index_t **scala_index) {
    *namespace_map = NULL;
    *scala_index = NULL;
    if (!ctx || !ctx->gbuf || file_count < 0 || (file_count && (!files || !namespaces))) {
        return;
    }
    /* The fresh files and the previous generation's clauses for the files this
     * pass does not re-extract (incremental routes only; the caller guarantees
     * the two sets are disjoint), by path as a full index lists them: an
     * import of a package takes the first of its files. */
    int stored = ctx->stored_namespaces ? ctx->stored_namespace_count : 0;
    if (stored < 0 || file_count > INT_MAX - stored)
        return;
    size_t total = (size_t)file_count + (size_t)stored;
    cbm_file_namespace_t *all =
        cbm_calloc(CBM_MEM_CLASS_OTHER, (total ? total : SKIP_ONE) * sizeof(*all));
    const char **all_ns = cbm_calloc(CBM_MEM_CLASS_OTHER, (total ? total : 1) * sizeof(char *));
    const char **all_rels = cbm_calloc(CBM_MEM_CLASS_OTHER, (total ? total : 1) * sizeof(char *));
    if (!all || !all_ns || !all_rels) {
        cbm_free(CBM_MEM_CLASS_OTHER, all);
        cbm_free(CBM_MEM_CLASS_OTHER, all_ns);
        cbm_free(CBM_MEM_CLASS_OTHER, all_rels);
        return;
    }
    bool scala_importer = false;
    bool declaration_importer = false;
    for (int i = 0; i < file_count; i++) {
        all[i].namespace_name = (char *)namespaces[i];
        all[i].rel_path = files[i].rel_path;
        scala_importer = scala_importer || files[i].language == CBM_LANG_SCALA;
        declaration_importer =
            declaration_importer || cbm_import_names_declaration(files[i].language);
    }
    if (stored > 0) {
        memcpy(all + file_count, ctx->stored_namespaces, (size_t)stored * sizeof(*all));
        qsort(all, total, sizeof(*all), file_namespace_cmp);
    }
    for (size_t i = 0; i < total; i++) {
        all_ns[i] = all[i].namespace_name;
        all_rels[i] = all[i].rel_path;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, all);
    /* Only Scala, Java and Kotlin imports read the index; a corpus without
     * such an importer pays nothing for it. */
    if (scala_importer || declaration_importer) {
        *scala_index = scala_index_build(ctx, all_ns, all_rels, (int)total, scala_importer,
                                         declaration_importer);
    }
    /* Not for the namespace map, but their File nodes keep the package for the
     * next update. */
    bool stored_packages = true;
    for (size_t i = 0; i < total; i++) {
        if (all_ns[i] && all_rels[i] &&
            cbm_package_for_jvm_only(pkgmap_file_language(all_rels[i]))) {
            const cbm_gbuf_node_t *file = file_node_of(ctx->gbuf, ctx->project_name, all_rels[i]);
            if (file && !file_node_set_package(ctx, file->qualified_name, all_rels[i], all_ns[i])) {
                stored_packages = false;
                break;
            }
            all_ns[i] = NULL;
        }
    }
    if (stored_packages && (*scala_index || (!scala_importer && !declaration_importer))) {
        *namespace_map = namespace_map_build(ctx, ctx->project_name, all_ns, all_rels, (int)total);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, all_ns);
    cbm_free(CBM_MEM_CLASS_OTHER, all_rels);
}

void cbm_pipeline_import_maps_free(CBMHashTable *namespace_map, cbm_scala_index_t *scala_index) {
    scala_index_free(scala_index);
    cbm_pipeline_namespace_map_free(namespace_map);
}
