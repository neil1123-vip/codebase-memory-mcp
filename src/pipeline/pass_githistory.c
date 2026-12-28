/*
 * pass_githistory.c — Analyze git log to find change coupling.
 *
 * Runs `git log --name-only -z --since="1 year ago"` and computes
 * file pairs that change together frequently. Creates FILE_CHANGES_WITH
 * edges between File nodes with coupling_score properties.
 *
 * Skips commits with >20 files (refactoring/merge noise).
 * Requires minimum 3 co-changes for an edge.
 *
 * Depends on: pass_structure having created File nodes
 */
#include "foundation/constants.h"

enum { GH_RING = 4, GH_RING_MASK = 3, GH_MIN_COMMITS = 3, GH_MAX_FILES = 20 };

#define SLEN(s) (sizeof(s) - 1)
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/hash_table.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/str_util.h"
#include "foundation/json_writer.h"

/* Minimum coupling score to create an edge */
#define MIN_COUPLING_SCORE 0.3

#include <yyjson/yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *itoa_log(int val) {
    static CBM_TLS char bufs[GH_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & GH_RING_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

static bool ends_with(const char *s, size_t slen, const char *suffix) {
    size_t sflen = strlen(suffix);
    return slen >= sflen && strcmp(s + slen - sflen, suffix) == 0;
}

bool cbm_is_trackable_file(const char *path) {
    if (!path) {
        return false;
    }
    /* Skip directory prefixes */
#define LEN_NODE_MODULES_SLASH 13 /* strlen("node_modules/") */
    if (strncmp(path, ".git/", SLEN(".git/")) == 0 ||
        strncmp(path, "node_modules/", LEN_NODE_MODULES_SLASH) == 0 ||
        strncmp(path, "vendor/", SLEN("vendor/")) == 0 ||
        strncmp(path, "__pycache__/", SLEN("__pycache__/")) == 0 ||
        strncmp(path, ".cache/", SLEN(".cache/")) == 0) {
        return false;
    }
    /* Skip lock/generated file names */
    const char *base = strrchr(path, '/');
    base = base ? base + SKIP_ONE : path;
    if (strcmp(base, "package-lock.json") == 0 || strcmp(base, "yarn.lock") == 0 ||
        strcmp(base, "pnpm-lock.yaml") == 0 || strcmp(base, "Cargo.lock") == 0 ||
        strcmp(base, "poetry.lock") == 0 || strcmp(base, "composer.lock") == 0 ||
        strcmp(base, "Gemfile.lock") == 0 || strcmp(base, "Pipfile.lock") == 0) {
        return false;
    }
    /* Skip non-source file extensions */
    size_t len = strlen(path);
    if (ends_with(path, len, ".lock") || ends_with(path, len, ".sum") ||
        ends_with(path, len, ".min.js") || ends_with(path, len, ".min.css") ||
        ends_with(path, len, ".map") || ends_with(path, len, ".wasm") ||
        ends_with(path, len, ".png") || ends_with(path, len, ".jpg") ||
        ends_with(path, len, ".gif") || ends_with(path, len, ".ico") ||
        ends_with(path, len, ".svg")) {
        return false;
    }
    return true;
}

/* The supervised Git capture is a seekable file capped at 32 MiB. Keep one
 * copy of the NUL-delimited records so both result arrays can borrow paths. */
static char *read_git_log(const char *repo_path, CBMArena *scratch, size_t *size) {
    if (!cbm_validate_shell_path_arg(repo_path)) {
        return NULL;
    }
#ifdef _WIN32
    const char *null_dev = "NUL";
#else
    const char *null_dev = "/dev/null";
#endif
    char *cmd =
        cbm_arena_sprintf(scratch,
                          "git -C \"%s\" log --name-only -z --format=%%x00%%ct --no-show-signature "
                          "--since=\"1 year ago\" --max-count=10000 2>%s",
                          repo_path, null_dev);
    FILE *fp = cmd ? cbm_popen_git(cmd) : NULL;
    if (!fp) {
        return NULL;
    }
    long len = fseek(fp, 0, SEEK_END) == 0 ? ftell(fp) : -1;
    char *data = len > 0 ? cbm_alloc(CBM_MEM_CLASS_OTHER, (size_t)len) : NULL;
    bool ok = data && fseek(fp, 0, SEEK_SET) == 0 &&
              fread(data, 1, (size_t)len, fp) == (size_t)len && !data[len - 1];
    if (cbm_pclose(fp) != 0 || !ok) {
        cbm_free(CBM_MEM_CLASS_OTHER, data);
        return NULL;
    }
    *size = (size_t)len;
    return data;
}

enum { MAX_COUPLINGS = 8192, MAX_FILE_TEMPORAL = 16384 };

typedef struct {
    cbm_file_temporal_t stats;
    uint32_t id;
} history_file_t;

typedef struct {
    history_file_t *a;
    history_file_t *b;
    int count;
    long long last;
} history_pair_t;

typedef struct {
    CBMArena scratch;
    CBMHashTable *files;
    CBMHashTable *pairs;
} history_t;

static history_file_t *count_file(history_t *h, const char *path, long long timestamp) {
    history_file_t *file = cbm_ht_get(h->files, path);
    if (!file) {
        file = cbm_arena_calloc(&h->scratch, sizeof(*file));
        if (!file) {
            return NULL;
        }
        file->stats.file_path = path;
        file->id = cbm_ht_count(h->files);
        cbm_ht_set(h->files, path, file);
        if (cbm_ht_count(h->files) == file->id) {
            return NULL;
        }
    }
    file->stats.change_count++;
    if (timestamp > file->stats.last_modified) {
        file->stats.last_modified = timestamp;
    }
    return file;
}

static bool count_pair(history_t *h, history_file_t *a, history_file_t *b, long long timestamp) {
    if (strcmp(a->stats.file_path, b->stats.file_path) > 0) {
        history_file_t *tmp = a;
        a = b;
        b = tmp;
    }
    const char *left = a->stats.file_path;
    const char *right = b->stats.file_path;
    char key[CBM_SZ_1K];
    /* Keep legacy hash order for capped results. A leading SOH reserves a
     * disjoint key space for pairs that cannot use the original encoding. */
    if (*left && !strchr(left, '\x01') && !strchr(right, '\x01') &&
        strlen(left) + strlen(right) + 2 <= sizeof(key)) {
        snprintf(key, sizeof(key), "%s\001%s", left, right);
    } else {
        snprintf(key, sizeof(key), "\001%u:%u", a->id, b->id);
    }

    history_pair_t *pair = cbm_ht_get(h->pairs, key);
    if (!pair) {
        char *owned = cbm_arena_strdup(&h->scratch, key);
        pair = cbm_arena_alloc(&h->scratch, sizeof(*pair));
        if (!owned || !pair) {
            return false;
        }
        *pair = (history_pair_t){.a = a, .b = b, .last = timestamp};
        cbm_ht_set(h->pairs, owned, pair);
        if (cbm_ht_get(h->pairs, key) != pair) {
            return false;
        }
    }
    pair->count++;
    if (timestamp > pair->last) {
        pair->last = timestamp;
    }
    return true;
}

static bool count_commit(history_t *h, const cbm_commit_files_t *commit) {
    if (commit->count > GH_MAX_FILES) {
        return true;
    }
    history_file_t *files[GH_MAX_FILES];
    for (int i = 0; i < commit->count; i++) {
        files[i] = count_file(h, commit->files[i], commit->timestamp);
        if (!files[i]) {
            return false;
        }
    }
    for (int i = 0; i < commit->count; i++) {
        for (int j = i + 1; j < commit->count; j++) {
            if (!count_pair(h, files[i], files[j], commit->timestamp)) {
                return false;
            }
        }
    }
    return true;
}

static bool parse_git_log(history_t *h, cbm_githistory_result_t *result, size_t size) {
    char *record = result->log_data;
    char *end = record + size;
    while (record < end) {
        /* Each commit begins with an empty record, then a decimal timestamp. */
        if (*record || ++record == end) {
            return false;
        }
        char *tail;
        long long timestamp = strtoll(record, &tail, 10);
        if (tail == record || *tail) {
            return false;
        }
        record = tail + 1;
        char *paths[GH_MAX_FILES];
        cbm_commit_files_t commit = {.files = paths, .timestamp = timestamp};
        if (record < end && *record == '\n') {
            record++; /* Git adds one LF before the first path. */
        }
        while (record < end && *record) {
            if (commit.count <= GH_MAX_FILES && cbm_is_trackable_file(record)) {
                if (commit.count < GH_MAX_FILES) {
                    paths[commit.count] = record;
                }
                commit.count++;
            }
            record += strlen(record) + 1;
        }
        if (!count_commit(h, &commit)) {
            return false;
        }
        result->commit_count += commit.count > 0;
    }
    return true;
}

typedef struct {
    cbm_change_coupling_t *out;
    int max_out;
    int count;
} coupling_output_t;

/* cbm_ht_iter_fn takes a mutable value even when the visitor only reads it. */
// cppcheck-suppress constParameterCallback
static void collect_coupling_cb(const char *key, void *val, void *ud) {
    (void)key;
    coupling_output_t *out = ud;
    const history_pair_t *pair = val;
    if (pair->count < GH_MIN_COMMITS || out->count >= out->max_out) {
        return;
    }
    const cbm_file_temporal_t *a = &pair->a->stats;
    const cbm_file_temporal_t *b = &pair->b->stats;
    int min_total = a->change_count < b->change_count ? a->change_count : b->change_count;
    double score = (double)pair->count / min_total;
    if (score >= MIN_COUPLING_SCORE) {
        out->out[out->count++] = (cbm_change_coupling_t){.file_a = a->file_path,
                                                         .file_b = b->file_path,
                                                         .co_change_count = pair->count,
                                                         .coupling_score = score,
                                                         .last_co_change = pair->last};
    }
}

/* Same cbm_ht_iter_fn signature as collect_coupling_cb. */
// cppcheck-suppress constParameterCallback
static void collect_file_cb(const char *key, void *val, void *ud) {
    (void)key;
    const history_file_t *file = val;
    if (file->id < MAX_FILE_TEMPORAL) {
        cbm_file_temporal_t *out = ud;
        out[file->id] = file->stats;
    }
}

static void history_init(history_t *h) {
    cbm_arena_init_lazy(&h->scratch, CBM_ARENA_DEFAULT_BLOCK_SIZE);
    h->files = cbm_ht_create(CBM_SZ_1K);
    h->pairs = cbm_ht_create(CBM_SZ_2K);
}

static void history_destroy(history_t *h) {
    cbm_ht_free(h->files);
    cbm_ht_free(h->pairs);
    cbm_arena_destroy(&h->scratch);
}

int cbm_compute_change_coupling(const cbm_commit_files_t *commits, int commit_count,
                                cbm_change_coupling_t *out, int max_out) {
    history_t h;
    history_init(&h);
    bool ok = h.files && h.pairs;
    for (int c = 0; ok && c < commit_count; c++) {
        ok = count_commit(&h, &commits[c]);
    }
    coupling_output_t output = {.out = out, .max_out = max_out};
    if (ok) {
        cbm_ht_foreach(h.pairs, collect_coupling_cb, &output);
    }
    history_destroy(&h);
    return output.count;
}

void cbm_pipeline_githistory_free(cbm_githistory_result_t *result) {
    cbm_free(CBM_MEM_CLASS_OTHER, result->couplings);
    cbm_free(CBM_MEM_CLASS_OTHER, result->file_temporal);
    cbm_free(CBM_MEM_CLASS_OTHER, result->log_data);
    *result = (cbm_githistory_result_t){0};
}

static bool collect_history(history_t *h, cbm_githistory_result_t *result) {
    uint32_t files = cbm_ht_count(h->files);
    uint32_t pairs = cbm_ht_count(h->pairs);
    if (files > MAX_FILE_TEMPORAL) {
        files = MAX_FILE_TEMPORAL;
    }
    if (pairs > MAX_COUPLINGS) {
        pairs = MAX_COUPLINGS;
    }
    if (files) {
        result->file_temporal =
            cbm_alloc(CBM_MEM_CLASS_OTHER, files * sizeof(*result->file_temporal));
        if (!result->file_temporal) {
            return false;
        }
        cbm_ht_foreach(h->files, collect_file_cb, result->file_temporal);
        result->file_temporal_count = (int)files;
    }
    if (pairs) {
        result->couplings = cbm_alloc(CBM_MEM_CLASS_OTHER, pairs * sizeof(*result->couplings));
        if (!result->couplings) {
            return false;
        }
        coupling_output_t output = {.out = result->couplings, .max_out = (int)pairs};
        cbm_ht_foreach(h->pairs, collect_coupling_cb, &output);
        result->count = output.count;
    }
    return true;
}

int cbm_pipeline_githistory_compute(const char *repo_path, cbm_githistory_result_t *result) {
    *result = (cbm_githistory_result_t){0};
    history_t h;
    history_init(&h);
    size_t size = 0;
    if (h.files && h.pairs) {
        result->log_data = read_git_log(repo_path, &h.scratch, &size);
    }
    if (result->log_data && (!parse_git_log(&h, result, size) || !collect_history(&h, result))) {
        cbm_pipeline_githistory_free(result);
    }
    history_destroy(&h);
    return 0;
}

/* Return `props` (a JSON object) with last_modified and change_count set,
 * and extension added when absent; every other key is kept. Caller frees.
 * NULL on allocation failure or invalid JSON. The result is released with
 * cbm_free(CBM_MEM_CLASS_OTHER, ...). */
static char *githistory_merge_file_props(const char *props, const char *ext,
                                         long long last_modified, int change_count) {
    if (!props || !*props) {
        props = "{}";
    }
    yyjson_doc *doc = yyjson_read(props, strlen(props), 0);
    yyjson_mut_doc *mdoc = doc ? yyjson_doc_mut_copy(doc, NULL) : NULL;
    yyjson_doc_free(doc);
    yyjson_mut_val *root = mdoc ? yyjson_mut_doc_get_root(mdoc) : NULL;
    char *out = NULL;
    if (root && yyjson_mut_is_obj(root)) {
        bool ok = true;
        if (!yyjson_mut_obj_get(root, "extension")) {
            ok = yyjson_mut_obj_add_strcpy(mdoc, root, "extension", ext);
        }
        yyjson_mut_obj_remove_key(root, "last_modified");
        yyjson_mut_obj_remove_key(root, "change_count");
        ok = ok && yyjson_mut_obj_add_sint(mdoc, root, "last_modified", last_modified) &&
             yyjson_mut_obj_add_sint(mdoc, root, "change_count", change_count);
        out = ok ? cbm_json_write_text(mdoc, cbm_json_writer_allocator(), NULL) : NULL;
    }
    yyjson_mut_doc_free(mdoc);
    return out;
}

/* A dotted File QN can also name a different path that still exists. */
static const cbm_gbuf_node_t *history_file_node(cbm_pipeline_ctx_t *ctx, const char *path) {
    char *qn = cbm_pipeline_fqn_file(ctx->project_name, path);
    const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(ctx->gbuf, qn);
    free(qn);
    if (!node || !node->file_path || strcmp(node->file_path, path) != 0 || !node->label ||
        strcmp(node->label, "File") != 0) {
        return NULL;
    }
    return node;
}

/* Apply pre-computed couplings to the graph buffer (must be on main thread). */
int cbm_pipeline_githistory_apply(cbm_pipeline_ctx_t *ctx, const cbm_githistory_result_t *result) {
    int edge_count = 0;

    for (int i = 0; i < result->count; i++) {
        const cbm_change_coupling_t *cc = &result->couplings[i];

        const cbm_gbuf_node_t *node_a = history_file_node(ctx, cc->file_a);
        const cbm_gbuf_node_t *node_b = history_file_node(ctx, cc->file_b);

        if (!node_a || !node_b || node_a->id == node_b->id) {
            continue;
        }

        char props[CBM_SZ_128];
        snprintf(props, sizeof(props),
                 "{\"co_changes\":%d,\"coupling_score\":%.2f,\"last_co_change\":%lld}",
                 cc->co_change_count, cc->coupling_score, cc->last_co_change);

        if (cbm_gbuf_insert_edge(ctx->gbuf, node_a->id, node_b->id, "FILE_CHANGES_WITH", props) >
            0) {
            edge_count++;
        }
    }

    /* Apply per-file temporal metadata to existing File nodes so callers
     * can query change_count / last_modified for hotspot analysis. The
     * extension is re-derived and JSON-escaped to keep the props blob
     * well-formed even for paths with quotes or backslashes. */
    for (int i = 0; i < result->file_temporal_count; i++) {
        const cbm_file_temporal_t *ft = &result->file_temporal[i];
        const cbm_gbuf_node_t *node = history_file_node(ctx, ft->file_path);
        if (!node) {
            continue;
        }

        const char *base = strrchr(ft->file_path, '/');
        base = base ? base + SKIP_ONE : ft->file_path;
        const char *ext = strrchr(base, '.');

        /* Merge into the File node's existing properties: earlier passes
         * store `package`, `docstring` and other keys there, and replacing
         * the whole object dropped them for every file with git history. */
        char *merged = githistory_merge_file_props(node->properties_json, ext ? ext : "",
                                                   ft->last_modified, ft->change_count);
        if (merged) {
            (void)cbm_gbuf_node_set_properties_json(ctx->gbuf, (cbm_gbuf_node_t *)node, merged);
            cbm_free(CBM_MEM_CLASS_OTHER, merged);
        }
    }

    return edge_count;
}

/* ── Main pass (original serial interface) ───────────────────────── */

int cbm_pipeline_pass_githistory(cbm_pipeline_ctx_t *ctx) {
    cbm_log_info("pass.start", "pass", "githistory");

    cbm_githistory_result_t result = {0};
    cbm_pipeline_githistory_compute(ctx->repo_path, &result);

    int edge_count = 0;
    if (result.count > 0 || result.file_temporal_count > 0) {
        edge_count = cbm_pipeline_githistory_apply(ctx, &result);
    }

    cbm_log_info("pass.done", "pass", "githistory", "commits", itoa_log(result.commit_count),
                 "edges", itoa_log(edge_count));
    cbm_pipeline_githistory_free(&result);
    return 0;
}
