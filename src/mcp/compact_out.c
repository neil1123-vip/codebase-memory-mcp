/* compact_out.c — tree-format emission helpers. See compact_out.h for the contract. */
#include "mcp/compact_out.h"
#include "foundation/constants.h"
#include "foundation/mem_core.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson/yyjson.h>

enum { SB_INITIAL_CAP = 1024 };

void cbm_sb_init(cbm_sb_t *sb) {
    sb->buf = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->oom = false;
}

static bool sb_reserve(cbm_sb_t *sb, size_t extra) {
    if (sb->oom) {
        return false;
    }
    if (extra >= SIZE_MAX - sb->len) {
        sb->oom = true;
        return false;
    }
    size_t required = sb->len + extra + 1;
    if (sb->buf && required <= sb->cap) {
        return true;
    }
    size_t ncap = sb->cap ? sb->cap : SB_INITIAL_CAP;
    while (ncap < required) {
        if (ncap > SIZE_MAX / 2) {
            ncap = required;
            break;
        }
        ncap *= 2;
    }
    char *nbuf = (char *)realloc(sb->buf, ncap);
    if (!nbuf) {
        sb->oom = true;
        return false;
    }
    sb->buf = nbuf;
    sb->cap = ncap;
    return true;
}

void cbm_sb_append_n(cbm_sb_t *sb, const char *s, size_t n) {
    if (!s || n == 0 || !sb_reserve(sb, n)) {
        return;
    }
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
}

void cbm_sb_append(cbm_sb_t *sb, const char *s) {
    if (s) {
        cbm_sb_append_n(sb, s, strlen(s));
    }
}

char *cbm_sb_finish(cbm_sb_t *sb) {
    if (sb->oom) {
        free(sb->buf);
        cbm_sb_init(sb);
        return NULL;
    }
    if (!sb->buf) {
        /* Empty but valid: return an owned empty string. */
        char *empty = (char *)calloc(1, 1);
        return empty;
    }
    char *out = sb->buf;
    cbm_sb_init(sb);
    return out;
}

void cbm_sb_free(cbm_sb_t *sb) {
    free(sb->buf);
    cbm_sb_init(sb);
}

/* ── Tree quoting ────────────────────────────────────────────────── */

/* True when `s` parses as an integer or real literal (sign, digits, one dot). */
static bool looks_numeric_n(const char *s, size_t len) {
    if (!s || len == 0) {
        return false;
    }
    size_t offset = 0;
    if (s[offset] == '-' || s[offset] == '+') {
        offset++;
    }
    bool digit = false;
    bool dot = false;
    for (; offset < len; offset++) {
        if (isdigit((unsigned char)s[offset])) {
            digit = true;
        } else if (s[offset] == '.' && !dot) {
            dot = true;
        } else {
            return false;
        }
    }
    return digit;
}

/* UTF-8 sequence length starting at p, validating continuation bytes and the
 * lead-byte ranges (RFC 3629: no overlongs, no surrogates, max U+10FFFF).
 * `remaining` makes truncated multibyte input safe to inspect. */
static size_t utf8_sequence_length(const unsigned char *p, size_t remaining) {
    if (!p || remaining == 0) {
        return 0;
    }
    unsigned char c = p[0];
    if (c < 0x80) {
        return 1;
    }
    if (c < 0xC2) {
        return 0; /* bare continuation byte or overlong lead */
    }
    if (c < 0xE0) {
        return remaining >= 2 && (p[1] & 0xC0) == 0x80 ? 2 : 0;
    }
    if (c < 0xF0) {
        if (remaining < 3) {
            return 0;
        }
        unsigned char lo = c == 0xE0 ? 0xA0 : 0x80;
        unsigned char hi = c == 0xED ? 0x9F : 0xBF;
        if (p[1] < lo || p[1] > hi || (p[2] & 0xC0) != 0x80) {
            return 0;
        }
        return 3;
    }
    if (c < 0xF5) {
        if (remaining < 4) {
            return 0;
        }
        unsigned char lo = c == 0xF0 ? 0x90 : 0x80;
        unsigned char hi = c == 0xF4 ? 0x8F : 0xBF;
        if (p[1] < lo || p[1] > hi || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) {
            return 0;
        }
        return 4;
    }
    return 0;
}

static bool output_has_reserved_prefix(const char *data, size_t len) {
    static const char bytes_prefix[] = "@bytes:";
    static const char utf8_prefix[] = "@utf8:";
    return (len >= sizeof(bytes_prefix) - 1 &&
            memcmp(data, bytes_prefix, sizeof(bytes_prefix) - 1) == 0) ||
           (len >= sizeof(utf8_prefix) - 1 &&
            memcmp(data, utf8_prefix, sizeof(utf8_prefix) - 1) == 0);
}

static bool output_valid_utf8(const char *data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        size_t sequence = utf8_sequence_length((const unsigned char *)data + offset, len - offset);
        if (!sequence) {
            return false;
        }
        offset += sequence;
    }
    return true;
}

static bool output_text_requires_encoding(const char *data, size_t len) {
    return data ? output_has_reserved_prefix(data, len) || !output_valid_utf8(data, len) : len != 0;
}

bool cbm_output_encode_text(const char *data, size_t len, char **encoded, size_t *encoded_len) {
    return cbm_output_encode_text_alloc(data, len, encoded, encoded_len, NULL, NULL);
}

bool cbm_output_encode_text_alloc(const char *data, size_t len, char **encoded, size_t *encoded_len,
                                  void *(*allocate)(void *, size_t), void *context) {
    static const char bytes_prefix[] = "@bytes:";
    static const char utf8_prefix[] = "@utf8:";
    static const char hex[] = "0123456789abcdef";
    if (!encoded || !encoded_len || (!data && len != 0)) {
        return false;
    }
    *encoded = NULL;
    *encoded_len = len;
    bool valid_utf8 = output_valid_utf8(data, len);
    if (valid_utf8 && !output_has_reserved_prefix(data, len)) {
        return true;
    }

    size_t prefix_len = valid_utf8 ? sizeof(utf8_prefix) - 1 : sizeof(bytes_prefix) - 1;
    size_t width = valid_utf8 ? 1 : 2;
    if (len > ((size_t)-1 - prefix_len - 1) / width) {
        return false;
    }
    size_t payload_len = len * width;
    size_t size = prefix_len + payload_len + 1;
    char *out = allocate ? allocate(context, size) : malloc(size);
    if (!out) {
        return false;
    }
    memcpy(out, valid_utf8 ? utf8_prefix : bytes_prefix, prefix_len);
    if (valid_utf8) {
        if (len > 0) {
            memcpy(out + prefix_len, data, len);
        }
    } else {
        for (size_t i = 0; i < len; i++) {
            unsigned char byte = (unsigned char)data[i];
            out[prefix_len + i * 2] = hex[byte >> 4];
            out[prefix_len + i * 2 + 1] = hex[byte & 0x0f];
        }
    }
    *encoded_len = prefix_len + payload_len;
    out[*encoded_len] = '\0';
    *encoded = out;
    return true;
}

bool cbm_output_decode_path(const char *text, size_t len, char *out, size_t cap) {
    static const char digits[] = "0123456789abcdef";
    if (!text || !out || memchr(text, '\0', len))
        return false;
    if (len >= 7 && !memcmp(text, "@bytes:", 7)) {
        text += 7;
        len -= 7;
        if (len % 2 || len / 2 >= cap)
            return false;
        for (size_t i = 0; i < len; i += 2) {
            const char *hi = strchr(digits, text[i]);
            const char *lo = strchr(digits, text[i + 1]);
            if (!hi || !lo || (hi == digits && lo == digits))
                return false;
            out[i / 2] = (char)((hi - digits) * 16 + (lo - digits));
        }
        out[len / 2] = '\0';
        return !output_valid_utf8(out, len / 2);
    }
    if (len >= 6 && !memcmp(text, "@utf8:", 6)) {
        text += 6;
        len -= 6;
        if (!output_has_reserved_prefix(text, len))
            return false;
    }
    if (len >= cap || !output_valid_utf8(text, len))
        return false;
    memcpy(out, text, len);
    out[len] = '\0';
    return true;
}

bool cbm_indexed_path_valid(const char *path, bool directory) {
    if (!path || strlen(path) >= CBM_SZ_4K)
        return false;
    if (path[0] == '/' || (path[0] == '\\' && path[1] == '\\') ||
        (isalpha((unsigned char)path[0]) && path[1] == ':'))
        return false;
#ifdef _WIN32
    if (strchr(path, '\\'))
        return false;
#endif
    if (directory && (!path[0] || strcmp(path, ".") == 0))
        return true;
    if (!path[0] || (!directory && path[strlen(path) - 1] == '/'))
        return false;
    for (const char *part = path; *part;) {
        size_t size = strcspn(part, "/");
        if (size == 0 || (size == 1 && part[0] == '.') ||
            (size == 2 && part[0] == '.' && part[1] == '.'))
            return false;
        part += size;
        if (*part == '/')
            part++;
    }
    return true;
}

static bool needs_quotes_n(const char *s, size_t len) {
    if (!s || len == 0) {
        return false; /* empty cells emit as the "-" placeholder, not quotes */
    }
    size_t offset = 0;
    while (offset < len) {
        unsigned char c = (unsigned char)s[offset];
        /* Space-delimited rows: any internal whitespace or quote forces
         * quoting so column positions stay parseable. Control bytes and
         * invalid UTF-8 force the quoted path too, which sanitizes them —
         * one raw byte otherwise makes line-oriented consumers (BSD grep)
         * treat the ENTIRE tool output as unmatchable binary. */
        if (isspace(c) || s[offset] == '"' || s[offset] == '\r' || c < 0x20 || c == 0x7f) {
            return true;
        }
        if (c >= 0x80) {
            size_t sequence = utf8_sequence_length((const unsigned char *)s + offset, len - offset);
            if (!sequence) {
                return true;
            }
            offset += sequence;
        } else {
            offset++;
        }
    }
    if ((len == 4 && memcmp(s, "true", 4) == 0) || (len == 5 && memcmp(s, "false", 5) == 0) ||
        (len == 4 && memcmp(s, "null", 4) == 0) || (len == 1 && s[0] == '-')) {
        return true;
    }
    return looks_numeric_n(s, len);
}

static bool needs_quotes(const char *s) {
    return needs_quotes_n(s, s ? strlen(s) : 0);
}

static void append_quoted_n(cbm_sb_t *sb, const char *s, size_t len) {
    cbm_sb_append_n(sb, "\"", 1);
    size_t offset = 0;
    while (s && offset < len) {
        const char *p = s + offset;
        switch (*p) {
        case '"':
            cbm_sb_append_n(sb, "\\\"", 2);
            break;
        case '\\':
            cbm_sb_append_n(sb, "\\\\", 2);
            break;
        case '\n':
            cbm_sb_append_n(sb, "\\n", 2);
            break;
        case '\r':
            cbm_sb_append_n(sb, "\\r", 2);
            break;
        default: {
            unsigned char c = (unsigned char)*p;
            if (c >= 0x20 && c != 0x7f && c < 0x80) {
                cbm_sb_append_n(sb, p, 1);
            } else if (c < 0x20 || c == 0x7f) {
                /* JSON-style escape: the value stays one printable line. */
                char esc[8];
                snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                cbm_sb_append(sb, esc);
            } else {
                size_t sequence = utf8_sequence_length((const unsigned char *)p, len - offset);
                if (sequence) {
                    cbm_sb_append_n(sb, p, sequence);
                    offset += sequence;
                    continue;
                } else {
                    /* Callers normalize first; retain a defensive printable
                     * escape if an internal caller ever violates that rule. */
                    char esc[8];
                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                    cbm_sb_append(sb, esc);
                }
            }
            break;
        }
        }
        offset++;
    }
    cbm_sb_append_n(sb, "\"", 1);
}

static void append_quoted(cbm_sb_t *sb, const char *s) {
    append_quoted_n(sb, s, s ? strlen(s) : 0);
}

static void append_value_n(cbm_sb_t *sb, const char *s, size_t len) {
    if (!s || len == 0) {
        cbm_sb_append_n(sb, "-", 1); /* stable column positions for empties */
        return;
    }
    char *encoded = NULL;
    size_t encoded_len = 0;
    if (!cbm_output_encode_text(s, len, &encoded, &encoded_len)) {
        sb->oom = true;
        return;
    }
    const char *safe = encoded ? encoded : s;
    size_t safe_len = encoded ? encoded_len : len;
    if (needs_quotes_n(safe, safe_len)) {
        append_quoted_n(sb, safe, safe_len);
    } else {
        cbm_sb_append_n(sb, safe, safe_len);
    }
    free(encoded);
}

static void append_value(cbm_sb_t *sb, const char *s) {
    append_value_n(sb, s, s ? strlen(s) : 0);
}

/* Object keys and table column names share the compact tree's structural
 * line. Keep common identifier-like names bare, but quote anything that can
 * be confused with a delimiter or escape sequence. Unlike a value cell, an
 * empty key must remain the lossless string "" rather than the missing-value
 * placeholder "-". */
static void append_key_n(cbm_sb_t *sb, const char *s, size_t len) {
    const char *raw = s ? s : "";
    char *encoded = NULL;
    size_t encoded_len = 0;
    if (!cbm_output_encode_text(raw, len, &encoded, &encoded_len)) {
        sb->oom = true;
        return;
    }
    const char *safe = encoded ? encoded : raw;
    size_t safe_len = encoded ? encoded_len : len;
    if (safe_len == 0 || needs_quotes_n(safe, safe_len) || memchr(safe, ':', safe_len) ||
        memchr(safe, '(', safe_len) || memchr(safe, ')', safe_len) ||
        memchr(safe, '\\', safe_len)) {
        append_quoted_n(sb, safe, safe_len);
    } else {
        cbm_sb_append_n(sb, safe, safe_len);
    }
    free(encoded);
}

static void append_key(cbm_sb_t *sb, const char *s) {
    append_key_n(sb, s, s ? strlen(s) : 0);
}

/* ── Scalars ────────────────────────────────────────────────────── */

void cbm_tree_scalar_str(cbm_sb_t *sb, const char *key, const char *val) {
    append_key(sb, key);
    cbm_sb_append_n(sb, ": ", 2);
    append_value(sb, val);
    cbm_sb_append_n(sb, "\n", 1);
}

void cbm_tree_scalar_int(cbm_sb_t *sb, const char *key, long long v) {
    char num[32];
    snprintf(num, sizeof(num), "%lld", v);
    append_key(sb, key);
    cbm_sb_append_n(sb, ": ", 2);
    cbm_sb_append(sb, num);
    cbm_sb_append_n(sb, "\n", 1);
}

void cbm_tree_scalar_bool(cbm_sb_t *sb, const char *key, bool v) {
    append_key(sb, key);
    cbm_sb_append_n(sb, ": ", 2);
    cbm_sb_append(sb, v ? "true" : "false");
    cbm_sb_append_n(sb, "\n", 1);
}

/* ── Tables ─────────────────────────────────────────────────────── */

/* Tree-syntax table header: `key: N  (cols: a b c)` — count first (agents
 * read scale before rows), column names once, rows indented beneath. */
void cbm_tree_table_header(cbm_sb_t *sb, const char *key, int n, const char *const *cols,
                           int ncols) {
    char num[32];
    snprintf(num, sizeof(num), ": %d  (cols:", n);
    append_key(sb, key);
    cbm_sb_append(sb, num);
    for (int i = 0; i < ncols; i++) {
        cbm_sb_append_n(sb, " ", 1);
        append_key(sb, cols[i]);
    }
    cbm_sb_append_n(sb, ")\n", 2);
}

void cbm_tree_row_begin(cbm_sb_t *sb) {
    cbm_sb_append_n(sb, "  ", 2);
}

void cbm_tree_cell_str(cbm_sb_t *sb, const char *val, bool first) {
    if (!first) {
        cbm_sb_append_n(sb, " ", 1);
    }
    append_value(sb, val ? val : "");
}

void cbm_tree_cell_int(cbm_sb_t *sb, long long v, bool first) {
    char num[32];
    snprintf(num, sizeof(num), "%lld", v);
    if (!first) {
        cbm_sb_append_n(sb, " ", 1);
    }
    cbm_sb_append(sb, num);
}

void cbm_tree_cell_real(cbm_sb_t *sb, double v, bool first) {
    char num[48];
    snprintf(num, sizeof(num), "%.4g", v);
    if (!first) {
        cbm_sb_append_n(sb, " ", 1);
    }
    cbm_sb_append(sb, num);
}

void cbm_tree_cell_bool(cbm_sb_t *sb, bool v, bool first) {
    if (!first) {
        cbm_sb_append_n(sb, " ", 1);
    }
    cbm_sb_append(sb, v ? "true" : "false");
}

void cbm_tree_row_end(cbm_sb_t *sb) {
    cbm_sb_append_n(sb, "\n", 1);
}

/* ── Response-local prefix directories ─────────────────────────── */

enum {
    TREE_PREFIX_MIN_LEN = 12,
    TREE_PREFIX_MIN_USES = 3,
    TREE_PREFIX_MAX_CELLS = 8192,
    TREE_PREFIX_MIN_SAVING = 64,
    TREE_PREFIX_MIN_PERCENT = 15,
    TREE_PREFIX_MIN_TOKEN_SHAPE_PERCENT = 1,
    TREE_PREFIX_MAX_REFS = 16,
    TREE_PREFIX_MAX_SEEDS = 1024,
    TREE_PREFIX_MAX_CANDIDATES = 512,
    TREE_PREFIX_MAX_LEN = 16 * 1024,
};

typedef struct {
    char *text;
    size_t len;
    size_t uses;
    size_t score;
    int id;
    bool active;
} tree_prefix_candidate_t;

/* A dependency-free lower-resolution proxy for modern tokenizer pre-splits.
 * It deliberately undercounts words (camelCase and Unicode stay whole), while
 * counting punctuation, whitespace runs, and the common <=3-digit chunks.
 * Comparing complete renders catches byte wins such as `establishment.` ->
 * `@0+` that increase real cl100k/o200k tokens despite shorter text. */
static size_t tree_token_shape_units(const char *text) {
    const unsigned char *p = (const unsigned char *)text;
    size_t units = 0;
    while (p && *p) {
        if (isdigit(*p)) {
            size_t digits = 0;
            while (isdigit(*p)) {
                digits++;
                p++;
            }
            units += (digits + 2U) / 3U;
            continue;
        }
        if (isalpha(*p) || *p >= 0x80U) {
            do {
                p++;
            } while (*p && (isalpha(*p) || *p >= 0x80U));
            units++;
            continue;
        }
        if (isspace(*p)) {
            do {
                p++;
            } while (*p && isspace(*p));
            units++;
            continue;
        }

        p++;
        units++;
    }
    return units;
}

static bool tree_column_is_string(const bool *string_cols, int col) {
    return !string_cols || string_cols[col];
}

static bool tree_column_is_prefixable(const bool *string_cols, const bool *prefix_cols, int col) {
    return prefix_cols && prefix_cols[col] && tree_column_is_string(string_cols, col);
}

static void tree_render_table_direct(cbm_sb_t *sb, const char *key, int nrows,
                                     const char *const *cols, int ncols, const char *const *cells,
                                     const bool *string_cols) {
    cbm_tree_table_header(sb, key, nrows, cols, ncols);
    for (int row = 0; row < nrows; row++) {
        cbm_tree_row_begin(sb);
        for (int col = 0; col < ncols; col++) {
            const char *value = cells[(size_t)row * (size_t)ncols + (size_t)col];
            if (tree_column_is_string(string_cols, col)) {
                cbm_tree_cell_str(sb, value, col == 0);
            } else {
                if (col > 0) {
                    cbm_sb_append_n(sb, " ", 1);
                }
                cbm_sb_append(sb, value ? value : "null");
            }
        }
        cbm_tree_row_end(sb);
    }
}

static int tree_string_ptr_compare(const void *left, const void *right) {
    const char *const *a = (const char *const *)left;
    const char *const *b = (const char *const *)right;
    return strcmp(*a, *b);
}

static int tree_prefix_score_compare(const void *left, const void *right) {
    const tree_prefix_candidate_t *a = (const tree_prefix_candidate_t *)left;
    const tree_prefix_candidate_t *b = (const tree_prefix_candidate_t *)right;
    if (a->score != b->score) {
        return a->score > b->score ? -1 : 1;
    }
    if (a->len != b->len) {
        return a->len > b->len ? -1 : 1;
    }
    return strcmp(a->text, b->text);
}

static bool tree_prefix_candidate_add(tree_prefix_candidate_t *candidates, int *count,
                                      const char *text, size_t len) {
    if (len < TREE_PREFIX_MIN_LEN || len > TREE_PREFIX_MAX_LEN) {
        return true;
    }
    for (int i = 0; i < *count; i++) {
        if (candidates[i].len == len && memcmp(candidates[i].text, text, len) == 0) {
            return true;
        }
    }
    if (*count >= TREE_PREFIX_MAX_CANDIDATES) {
        return true;
    }
    char *copy = (char *)malloc(len + 1);
    if (!copy) {
        return false;
    }
    memcpy(copy, text, len);
    copy[len] = '\0';
    candidates[*count].text = copy;
    candidates[*count].len = len;
    (*count)++;
    return true;
}

static size_t tree_semantic_prefix_boundary(const char *text, size_t shared) {
    size_t boundary = 0;
    for (size_t i = 0; i < shared; i++) {
        if (text[i] == '/' || text[i] == '\\' || text[i] == '.') {
            boundary = i + 1;
        } else if (text[i] == ':' && i + 1 < shared && text[i + 1] == ':') {
            boundary = i + 2;
            i++;
        }
    }
    return boundary;
}

/* Values are sorted once before candidate scoring.  Binary-searching the
 * contiguous range that shares a prefix avoids rescanning every cell for
 * every candidate (up to 512 * 8192 comparisons in the bounded worst case). */
static size_t tree_sorted_prefix_count(const char *const *values, size_t count,
                                       const tree_prefix_candidate_t *candidate) {
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (strncmp(values[mid], candidate->text, candidate->len) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    size_t first = lo;
    hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (strncmp(values[mid], candidate->text, candidate->len) <= 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo - first;
}

static int tree_prefix_match(const char *value, size_t value_len,
                             const tree_prefix_candidate_t *candidates, int selected_count,
                             bool active_only) {
    int choice = CBM_NOT_FOUND;
    size_t longest = 0;
    for (int i = 0; i < selected_count; i++) {
        if ((active_only && !candidates[i].active) || value_len < candidates[i].len ||
            memcmp(value, candidates[i].text, candidates[i].len) != 0) {
            continue;
        }
        if (candidates[i].len > longest) {
            choice = i;
            longest = candidates[i].len;
        }
    }
    return choice;
}

static int tree_prefix_choice(const char *value, const tree_prefix_candidate_t *candidates,
                              int selected_count, bool active_only) {
    size_t len = value ? strlen(value) : 0;
    if (!len || output_text_requires_encoding(value, len) || needs_quotes_n(value, len)) {
        return CBM_NOT_FOUND;
    }
    return tree_prefix_match(value, len, candidates, selected_count, active_only);
}

/* Unquoted @N+suffix is reserved for a directory reference whenever a table
 * has a sibling <key>_refs table. Quote matching literals so a decoder can
 * always distinguish data from an encoded reference. */
static bool tree_looks_like_prefix_ref(const char *value) {
    if (!value || value[0] != '@' || !isdigit((unsigned char)value[SKIP_ONE])) {
        return false;
    }
    const char *p = value + PAIR_LEN;
    while (isdigit((unsigned char)*p)) {
        p++;
    }
    return *p == '+';
}

static void tree_append_unambiguous_literal(cbm_sb_t *sb, const char *value) {
    if (tree_looks_like_prefix_ref(value)) {
        append_quoted(sb, value);
    } else {
        append_value(sb, value);
    }
}

static void tree_prefix_candidates_free(tree_prefix_candidate_t *candidates, int count) {
    for (int i = 0; i < count; i++) {
        free(candidates[i].text);
    }
}

static int tree_prefix_discover(tree_prefix_candidate_t *candidates, const char **seeds,
                                int seed_count) {
    qsort(seeds, (size_t)seed_count, sizeof(*seeds), tree_string_ptr_compare);

    int candidate_count = 0;
    bool candidate_oom = false;
    for (int i = SKIP_ONE; i < seed_count && !candidate_oom; i++) {
        const char *left = seeds[i - SKIP_ONE];
        const char *right = seeds[i];
        size_t shared = 0;
        while (left[shared] && right[shared] && left[shared] == right[shared] &&
               shared < TREE_PREFIX_MAX_LEN) {
            shared++;
        }
        if (left[shared] == '\0' && right[shared] == '\0') {
            candidate_oom = !tree_prefix_candidate_add(candidates, &candidate_count, left, shared);
        }
        size_t boundary = tree_semantic_prefix_boundary(left, shared);
        if (!candidate_oom && boundary >= TREE_PREFIX_MIN_LEN) {
            candidate_oom =
                !tree_prefix_candidate_add(candidates, &candidate_count, left, boundary);
        }
    }
    if (candidate_oom) {
        tree_prefix_candidates_free(candidates, candidate_count);
        return 0;
    }
    return candidate_count;
}

static int tree_prefix_rank(tree_prefix_candidate_t *candidates, int candidate_count,
                            const char *const *eligible_values, size_t eligible_count) {
    enum { REF_COST = 5, ENTRY_COST = 12 };
    /* Score candidates independently first. The final byte-for-byte render
     * comparison below accounts for overlap and directory overhead exactly. */
    for (int i = 0; i < candidate_count; i++) {
        candidates[i].uses =
            tree_sorted_prefix_count(eligible_values, eligible_count, &candidates[i]);
        if (candidates[i].uses >= TREE_PREFIX_MIN_USES && candidates[i].len > REF_COST) {
            size_t gross = candidates[i].uses * (candidates[i].len - REF_COST);
            size_t entry_cost = candidates[i].len + ENTRY_COST;
            candidates[i].score = gross > entry_cost ? gross - entry_cost : 0;
        }
    }
    qsort(candidates, (size_t)candidate_count, sizeof(*candidates), tree_prefix_score_compare);

    int selected_count = 0;
    while (selected_count < candidate_count && selected_count < TREE_PREFIX_MAX_REFS &&
           candidates[selected_count].score > 0) {
        selected_count++;
    }
    return selected_count;
}

static void tree_write_directory(cbm_sb_t *sb, const char *refs_key, const char *rule_key,
                                 const tree_prefix_candidate_t *candidates, int count,
                                 int active_count) {
    const char *ref_cols[] = {"id", "prefix"};
    cbm_tree_table_header(sb, refs_key, active_count, ref_cols, PAIR_LEN);
    for (int i = 0; i < count; i++) {
        if (!candidates[i].active) {
            continue;
        }
        cbm_tree_row_begin(sb);
        cbm_tree_cell_int(sb, candidates[i].id, true);
        cbm_sb_append_n(sb, " ", SKIP_ONE);
        /* A ref-looking directory entry is a declaration, never a nested reference. */
        tree_append_unambiguous_literal(sb, candidates[i].text);
        cbm_tree_row_end(sb);
    }
    cbm_tree_scalar_str(sb, rule_key, "@N+suffix=prefix+suffix");
}

static void tree_write_ref(cbm_sb_t *sb, const tree_prefix_candidate_t *entry, const char *value) {
    char ref[CBM_SZ_32];
    (void)snprintf(ref, sizeof(ref), "@%d+", entry->id);
    cbm_sb_append(sb, ref);
    cbm_sb_append(sb, value + entry->len);
}

typedef struct {
    size_t bytes;
    size_t units;
} tree_size_t;

static bool tree_compact_saves(tree_size_t plain, tree_size_t compact) {
    enum { PERCENT = 100 };
    size_t saving = plain.bytes > compact.bytes ? plain.bytes - compact.bytes : 0;
    size_t units = plain.units > compact.units ? plain.units - compact.units : 0;
    return saving >= TREE_PREFIX_MIN_SAVING &&
           (uint64_t)saving * PERCENT >= (uint64_t)plain.bytes * TREE_PREFIX_MIN_PERCENT &&
           (uint64_t)units * PERCENT >= (uint64_t)plain.units * TREE_PREFIX_MIN_TOKEN_SHAPE_PERCENT;
}

/* Select one dictionary per page. Each prefix becomes usable on its third
 * occurrence; never charge or disclose a prefix used only by later rows. */
typedef struct {
    tree_prefix_candidate_t refs[TREE_PREFIX_MAX_REFS];
    int count;
    bool *prefix_cols;
    const char *key;
    const char *refs_key;
    const char *rule_key;
    cbm_sb_t scratch;
    tree_size_t header;
    tree_size_t direct;
    tree_size_t literals;
    tree_size_t replaced[TREE_PREFIX_MAX_REFS];
    tree_size_t references[TREE_PREFIX_MAX_REFS];
    tree_size_t directory;
    unsigned mask;
} tree_page_plan_t;

typedef struct {
    size_t bytes;
    unsigned mask;
} tree_page_cost_t;

static void tree_page_select_batch(tree_page_plan_t *plan, const char **seeds, int count) {
    if (count < TREE_PREFIX_MIN_USES) {
        return;
    }
    tree_prefix_candidate_t *candidates =
        cbm_calloc_array(CBM_MEM_CLASS_OTHER, TREE_PREFIX_MAX_CANDIDATES, sizeof(*candidates));
    if (!candidates) {
        return;
    }
    int found = tree_prefix_discover(candidates, seeds, count);
    int selected = tree_prefix_rank(candidates, found, seeds, (size_t)count);
    int moved = 0;
    while (moved < selected && plan->count < TREE_PREFIX_MAX_REFS) {
        candidates[moved].uses = 0;
        candidates[moved].id = plan->count;
        plan->refs[plan->count++] = candidates[moved++];
    }
    tree_prefix_candidates_free(candidates + moved, found - moved);
    cbm_free(CBM_MEM_CLASS_OTHER, candidates);
}

static bool tree_page_seed(const tree_page_plan_t *plan, int col, const char *s, size_t len,
                           size_t *bytes) {
    if (!plan->prefix_cols[col] || len < TREE_PREFIX_MIN_LEN) {
        *bytes += len;
        return false;
    }
    int id = tree_prefix_match(s, len, plan->refs, plan->count, false);
    if (id >= 0) {
        *bytes += len - plan->refs[id].len + SKIP_ONE;
        return false;
    }
    if (needs_quotes_n(s, len) || output_has_reserved_prefix(s, len)) {
        *bytes += len;
        return false;
    }
    return true;
}

/* Allow interleaved columns to reach three uses before ranking their prefixes.
 * Later batches can fill unused slots without evicting earlier matches. */
static void tree_page_select(const cbm_tree_page_t *page, tree_page_plan_t *plan) {
    const char *seeds[TREE_PREFIX_MAX_SEEDS];
    int count = 0;
    size_t bytes = 0;
    size_t pending = 0;
    for (int r = 0; r < page->nrows && bytes <= page->budget; r++) {
        bytes += (size_t)page->ncols + PAIR_LEN;
        for (int c = 0; c < page->ncols && count < TREE_PREFIX_MAX_SEEDS; c++) {
            const char *s = page->rows[r][c];
            size_t len = s ? strlen(s) : 0;
            if (!tree_page_seed(plan, c, s, len, &bytes)) {
                continue;
            }
            seeds[count++] = s;
            pending += len;
        }
        /* Keep each projection together, including the last use in a wide row. */
        if (page->ncols > TREE_PREFIX_MAX_SEEDS - count ||
            bytes + (pending / TREE_PREFIX_MIN_USES) >= page->budget) {
            int before = plan->count;
            tree_page_select_batch(plan, seeds, count);
            if (plan->count == TREE_PREFIX_MAX_REFS) {
                return;
            }
            bytes += before == plan->count ? pending : (size_t)count;
            count = 0;
            pending = 0;
        }
    }
    tree_page_select_batch(plan, seeds, count);
}

static tree_size_t tree_page_measure(cbm_sb_t *scratch) {
    tree_size_t size = {scratch->len, tree_token_shape_units(scratch->buf)};
    scratch->len = 0;
    return size;
}

static void tree_page_add(tree_size_t *sum, tree_size_t size) {
    sum->bytes += size.bytes;
    sum->units += size.units;
}

static void tree_page_cell(tree_page_plan_t *plan, const char *value, bool string_cell, int id) {
    cbm_sb_t *scratch = &plan->scratch;
    if (string_cell) {
        append_value(scratch, value);
    } else {
        cbm_sb_append(scratch, value ? value : "null");
    }
    tree_size_t literal = tree_page_measure(scratch);
    tree_page_add(&plan->direct, literal);
    if (!plan->count) {
        return;
    }
    if (string_cell && tree_looks_like_prefix_ref(value)) {
        tree_append_unambiguous_literal(scratch, value);
        literal = tree_page_measure(scratch);
    }
    tree_page_add(&plan->literals, literal);
    if (id >= 0) {
        plan->refs[id].uses++;
        tree_page_add(&plan->replaced[id], literal);
        tree_write_ref(scratch, &plan->refs[id], value);
        tree_page_add(&plan->references[id], tree_page_measure(scratch));
    }
}

static int tree_page_activate(tree_page_plan_t *plan, unsigned mask) {
    int count = 0;
    for (int i = 0; i < plan->count; i++) {
        plan->refs[i].active = (mask & ((unsigned)SKIP_ONE << (unsigned)i)) != 0;
        count += plan->refs[i].active;
    }
    return count;
}

static tree_page_cost_t tree_page_cost(tree_page_plan_t *plan) {
    tree_size_t plain = plan->direct;
    tree_page_add(&plain, plan->header);
    tree_size_t compact = plan->literals;
    unsigned mask = 0;
    for (int i = 0; i < plan->count; i++) {
        if (plan->refs[i].uses >= TREE_PREFIX_MIN_USES) {
            mask |= (unsigned)SKIP_ONE << (unsigned)i;
            compact.bytes -= plan->replaced[i].bytes;
            compact.units -= plan->replaced[i].units;
            tree_page_add(&compact, plan->references[i]);
        }
    }
    if (mask != plan->mask) {
        int active = tree_page_activate(plan, mask);
        tree_write_directory(&plan->scratch, plan->refs_key, plan->rule_key, plan->refs,
                             plan->count, active);
        plan->directory = tree_page_measure(&plan->scratch);
        plan->mask = mask;
    }
    tree_page_add(&compact, plan->header);
    tree_page_add(&compact, plan->directory);
    if (mask && tree_compact_saves(plain, compact)) {
        return (tree_page_cost_t){compact.bytes, mask};
    }
    return (tree_page_cost_t){plain.bytes, 0};
}

static int tree_page_choice(const tree_page_plan_t *plan, const char *value, int col) {
    return plan->count && plan->prefix_cols[col]
               ? tree_prefix_choice(value, plan->refs, plan->count, false)
               : CBM_NOT_FOUND;
}

static int tree_page_measure_rows(const cbm_tree_page_t *page, tree_page_plan_t *plan,
                                  tree_page_cost_t *cost) {
    int next_width = SKIP_ONE;
    size_t lower_bound = 0;
    for (int r = 0; r < page->nrows; r++) {
        int count = r + SKIP_ONE;
        if (count == next_width) {
            cbm_tree_table_header(&plan->scratch, plan->key, count, page->columns, page->ncols);
            plan->header = tree_page_measure(&plan->scratch);
            next_width *= CBM_DECIMAL_BASE;
        }
        /* Newline and the next indentation form one whitespace token. */
        tree_size_t framing = {(size_t)page->ncols + PAIR_LEN, (size_t)page->ncols};
        lower_bound += framing.bytes;
        tree_page_add(&plan->direct, framing);
        tree_page_add(&plan->literals, framing);
        for (int c = 0; c < page->ncols; c++) {
            const char *value = page->rows[r][c];
            size_t len = value ? strlen(value) : 0;
            int id = tree_page_choice(plan, value, c);
            size_t removable = id >= 0 ? plan->refs[id].len : 0;
            lower_bound += len > removable ? len - removable : SKIP_ONE;
            if (lower_bound > page->budget) {
                return r;
            }
            tree_page_cell(plan, value, tree_column_is_string(page->string_cols, c), id);
        }
        cost[r] = tree_page_cost(plan);
        if (plan->scratch.oom) {
            return CBM_NOT_FOUND;
        }
        if (!plan->count && cost[r].bytes > page->budget) {
            return r;
        }
    }
    return page->nrows;
}

static void tree_page_render(cbm_sb_t *sb, const cbm_tree_page_t *page, tree_page_plan_t *plan,
                             int count, unsigned mask) {
    if (mask) {
        int active = tree_page_activate(plan, mask);
        tree_write_directory(sb, plan->refs_key, plan->rule_key, plan->refs, plan->count, active);
    }
    cbm_tree_table_header(sb, plan->key, count, page->columns, page->ncols);
    for (int r = 0; r < count; r++) {
        cbm_tree_row_begin(sb);
        for (int c = 0; c < page->ncols; c++) {
            const char *value = page->rows[r][c];
            if (c) {
                cbm_sb_append_n(sb, " ", SKIP_ONE);
            }
            if (!tree_column_is_string(page->string_cols, c)) {
                cbm_sb_append(sb, value ? value : "null");
                continue;
            }
            if (!mask) {
                append_value(sb, value);
                continue;
            }
            int choice = tree_page_choice(plan, value, c);
            if (choice >= 0 && plan->refs[choice].active) {
                tree_write_ref(sb, &plan->refs[choice], value);
            } else {
                tree_append_unambiguous_literal(sb, value);
            }
        }
        cbm_tree_row_end(sb);
    }
}

int cbm_tree_page_rows(cbm_sb_t *sb, const cbm_tree_page_t *page) {
    const char *key = page->key ? page->key : "rows";
    if (page->nrows == 0) {
        cbm_tree_table_header(sb, key, 0, page->columns, page->ncols);
        return 0;
    }
    tree_page_plan_t plan = {.key = key, .refs_key = "rows_refs", .rule_key = "rows_ref_rule"};
    tree_page_cost_t *cost =
        cbm_calloc_array(CBM_MEM_CLASS_OTHER, (size_t)page->nrows, sizeof(*cost));
    if (!cost) {
        return CBM_NOT_FOUND;
    }
    plan.prefix_cols = cbm_calloc_array(CBM_MEM_CLASS_OTHER, (size_t)page->ncols, sizeof(bool));
    if (plan.prefix_cols) {
        bool eligible = false;
        for (int c = 0; c < page->ncols; c++) {
            plan.prefix_cols[c] =
                tree_column_is_string(page->string_cols, c) && page->prefixable(page->columns[c]);
            eligible |= plan.prefix_cols[c];
        }
        if (eligible) {
            tree_page_select(page, &plan);
        }
    }
    char *custom_keys = NULL;
    int count = CBM_NOT_FOUND;
    if (page->key && plan.count) {
        size_t key_len = strlen(page->key);
        size_t cap = key_len + sizeof("_ref_rule");
        custom_keys = cbm_calloc_array(CBM_MEM_CLASS_OTHER, PAIR_LEN, cap);
        if (!custom_keys) {
            goto done;
        }
        (void)snprintf(custom_keys, cap, "%s_refs", page->key);
        (void)snprintf(custom_keys + cap, cap, "%s_ref_rule", page->key);
        plan.refs_key = custom_keys;
        plan.rule_key = custom_keys + cap;
    }
    count = tree_page_measure_rows(page, &plan, cost);
    /* The final page can omit a cursor. Activation can shorten any partial page. */
    while (count > 0) {
        tree_page_cost_t candidate = cost[count - SKIP_ONE];
        if (candidate.bytes <= page->budget && page->fits(page->ctx, count, candidate.bytes)) {
            break;
        }
        count--;
    }
    if (count >= 0) {
        if (count > SKIP_ONE && page->row_compare) {
            qsort(page->rows, (size_t)count, sizeof(*page->rows), page->row_compare);
        }
        tree_page_render(sb, page, &plan, count, count ? cost[count - SKIP_ONE].mask : 0);
    }
done:
    cbm_free(CBM_MEM_CLASS_OTHER, custom_keys);
    tree_prefix_candidates_free(plan.refs, plan.count);
    cbm_free(CBM_MEM_CLASS_OTHER, plan.prefix_cols);
    cbm_free(CBM_MEM_CLASS_OTHER, cost);
    cbm_sb_free(&plan.scratch);
    return count;
}

static int tree_table_select(tree_prefix_candidate_t *candidates, size_t cell_count, int ncols,
                             const char *const *cells, const bool *string_cols,
                             const bool *prefix_cols) {
    const char *seeds[TREE_PREFIX_MAX_SEEDS];
    int seed_count = 0;
    for (size_t i = 0; i < cell_count && seed_count < TREE_PREFIX_MAX_SEEDS; i++) {
        int col = (int)(i % (size_t)ncols);
        if (!tree_column_is_prefixable(string_cols, prefix_cols, col)) {
            continue;
        }
        const char *value = cells[i];
        if (value && strlen(value) >= TREE_PREFIX_MIN_LEN && !needs_quotes(value)) {
            seeds[seed_count++] = value;
        }
    }
    if (seed_count < TREE_PREFIX_MIN_USES) {
        return 0;
    }
    int candidate_count = tree_prefix_discover(candidates, seeds, seed_count);
    if (!candidate_count) {
        return 0;
    }
    const char **eligible_values =
        cbm_calloc_array(CBM_MEM_CLASS_OTHER, cell_count, sizeof(*eligible_values));
    if (!eligible_values) {
        tree_prefix_candidates_free(candidates, candidate_count);
        return 0;
    }
    size_t eligible_count = 0;
    for (size_t cell = 0; cell < cell_count; cell++) {
        int col = (int)(cell % (size_t)ncols);
        const char *value = cells[cell];
        if (tree_column_is_prefixable(string_cols, prefix_cols, col) && value &&
            strlen(value) >= TREE_PREFIX_MIN_LEN && !needs_quotes(value) &&
            !output_text_requires_encoding(value, strlen(value))) {
            eligible_values[eligible_count++] = value;
        }
    }
    qsort(eligible_values, eligible_count, sizeof(*eligible_values), tree_string_ptr_compare);

    int selected_count =
        tree_prefix_rank(candidates, candidate_count, eligible_values, eligible_count);
    cbm_free(CBM_MEM_CLASS_OTHER, eligible_values);
    tree_prefix_candidates_free(candidates + selected_count, candidate_count - selected_count);
    return selected_count;
}

static int tree_table_activate(tree_prefix_candidate_t *candidates, int selected_count,
                               size_t cell_count, int ncols, const char *const *cells,
                               const bool *string_cols, const bool *prefix_cols) {
    size_t exclusive_uses[TREE_PREFIX_MAX_REFS] = {0};
    for (size_t cell = 0; cell < cell_count; cell++) {
        int col = (int)(cell % (size_t)ncols);
        if (!tree_column_is_prefixable(string_cols, prefix_cols, col)) {
            continue;
        }
        int choice = tree_prefix_choice(cells[cell], candidates, selected_count, false);
        if (choice >= 0) {
            exclusive_uses[choice]++;
        }
    }

    int active_count = 0;
    for (int i = 0; i < selected_count; i++) {
        candidates[i].active = exclusive_uses[i] >= TREE_PREFIX_MIN_USES;
        if (candidates[i].active) {
            candidates[i].id = active_count++;
        }
    }
    return active_count;
}

static char *tree_table_compact(const char *key, int nrows, const char *const *cols, int ncols,
                                const char *const *cells, const bool *string_cols,
                                const bool *prefix_cols, const tree_prefix_candidate_t *candidates,
                                int selected_count, int active_count) {
    size_t key_len = strlen(key);
    char *refs_key = (char *)malloc(key_len + sizeof("_refs"));
    char *rule_key = (char *)malloc(key_len + sizeof("_ref_rule"));
    if (!refs_key || !rule_key) {
        free(refs_key);
        free(rule_key);
        return NULL;
    }
    (void)snprintf(refs_key, key_len + sizeof("_refs"), "%s_refs", key);
    (void)snprintf(rule_key, key_len + sizeof("_ref_rule"), "%s_ref_rule", key);

    cbm_sb_t compact;
    cbm_sb_init(&compact);
    tree_write_directory(&compact, refs_key, rule_key, candidates, selected_count, active_count);
    cbm_tree_table_header(&compact, key, nrows, cols, ncols);
    for (int row = 0; row < nrows; row++) {
        cbm_tree_row_begin(&compact);
        for (int col = 0; col < ncols; col++) {
            if (col > 0) {
                cbm_sb_append_n(&compact, " ", SKIP_ONE);
            }
            const char *value = cells[((size_t)row * (size_t)ncols) + (size_t)col];
            bool string_cell = tree_column_is_string(string_cols, col);
            int choice = tree_column_is_prefixable(string_cols, prefix_cols, col)
                             ? tree_prefix_choice(value, candidates, selected_count, true)
                             : CBM_NOT_FOUND;
            if (choice >= 0) {
                tree_write_ref(&compact, &candidates[choice], value);
            } else if (string_cell) {
                tree_append_unambiguous_literal(&compact, value);
            } else {
                cbm_sb_append(&compact, value ? value : "null");
            }
        }
        cbm_tree_row_end(&compact);
    }
    free(refs_key);
    free(rule_key);
    return cbm_sb_finish(&compact);
}

static void tree_table_rows_impl(cbm_sb_t *sb, const char *key, int nrows, const char *const *cols,
                                 int ncols, const char *const *cells, const bool *string_cols,
                                 const bool *prefix_cols) {
    if (!sb || !key || !cols || !cells || nrows < TREE_PREFIX_MIN_USES || ncols < SKIP_ONE ||
        !prefix_cols || (size_t)nrows > SIZE_MAX / (size_t)ncols) {
        if (sb && key && cols && cells && nrows >= 0 && ncols >= 0) {
            tree_render_table_direct(sb, key, nrows, cols, ncols, cells, string_cols);
        }
        return;
    }

    size_t cell_count = (size_t)nrows * (size_t)ncols;
    if (cell_count > TREE_PREFIX_MAX_CELLS) {
        tree_render_table_direct(sb, key, nrows, cols, ncols, cells, string_cols);
        return;
    }

    tree_prefix_candidate_t *candidates =
        cbm_calloc_array(CBM_MEM_CLASS_OTHER, TREE_PREFIX_MAX_CANDIDATES, sizeof(*candidates));
    int selected = candidates ? tree_table_select(candidates, cell_count, ncols, cells, string_cols,
                                                  prefix_cols)
                              : 0;
    int active = selected ? tree_table_activate(candidates, selected, cell_count, ncols, cells,
                                                string_cols, prefix_cols)
                          : 0;
    char *compact_text = active ? tree_table_compact(key, nrows, cols, ncols, cells, string_cols,
                                                     prefix_cols, candidates, selected, active)
                                : NULL;
    tree_prefix_candidates_free(candidates, selected);
    cbm_free(CBM_MEM_CLASS_OTHER, candidates);
    if (!compact_text) {
        tree_render_table_direct(sb, key, nrows, cols, ncols, cells, string_cols);
        return;
    }

    cbm_sb_t plain;
    cbm_sb_init(&plain);
    tree_render_table_direct(&plain, key, nrows, cols, ncols, cells, string_cols);
    char *plain_text = cbm_sb_finish(&plain);

    bool use_compact =
        plain_text &&
        tree_compact_saves(
            (tree_size_t){strlen(plain_text), tree_token_shape_units(plain_text)},
            (tree_size_t){strlen(compact_text), tree_token_shape_units(compact_text)});
    if (use_compact) {
        cbm_sb_append(sb, compact_text);
    } else if (plain_text) {
        cbm_sb_append(sb, plain_text);
    } else {
        tree_render_table_direct(sb, key, nrows, cols, ncols, cells, string_cols);
    }

    free(plain_text);
    free(compact_text);
}

void cbm_tree_table_rows_typed(cbm_sb_t *sb, const char *key, int nrows, const char *const *cols,
                               int ncols, const char *const *cells, const bool *string_cols) {
    tree_table_rows_impl(sb, key, nrows, cols, ncols, cells, string_cols, NULL);
}

void cbm_tree_table_rows(cbm_sb_t *sb, const char *key, int nrows, const char *const *cols,
                         int ncols, const char *const *cells) {
    tree_table_rows_impl(sb, key, nrows, cols, ncols, cells, NULL, NULL);
}

void cbm_tree_table_rows_profiled(cbm_sb_t *sb, const char *key, int nrows, const char *const *cols,
                                  int ncols, const char *const *cells, const bool *string_cols,
                                  const bool *prefix_cols) {
    tree_table_rows_impl(sb, key, nrows, cols, ncols, cells, string_cols, prefix_cols);
}

/* ── Generic JSON projection ────────────────────────────────────── */

enum { JSON_TREE_MAX_DEPTH = 32 };

static void json_tree_indent(cbm_sb_t *sb, int depth) {
    for (int i = 0; i < depth; i++) {
        cbm_sb_append_n(sb, "  ", 2);
    }
}

/* Source and Markdown lose substantial model utility when every newline is
 * escaped into one long quoted scalar. Use the familiar YAML block markers:
 * `|-` means no trailing newline, `|` means one, and `|+` preserves several.
 * The content remains readable/copyable and valid UTF-8. */
static void json_tree_block_string(cbm_sb_t *sb, const char *text, size_t len, int depth) {
    size_t trailing_newlines = 0;
    while (trailing_newlines < len && text[len - trailing_newlines - 1] == '\n') {
        trailing_newlines++;
    }
    cbm_sb_append(sb, trailing_newlines == 0 ? "|-\n" : trailing_newlines == 1 ? "|\n" : "|+\n");

    size_t line_offset = 0;
    for (;;) {
        const char *line = text + line_offset;
        const char *newline = memchr(line, '\n', len - line_offset);
        const char *end = newline ? newline : text + len;
        json_tree_indent(sb, depth + 1);
        for (const char *p = line; p < end; p++) {
            unsigned char c = (unsigned char)*p;
            if (c == '\t' || (c >= 0x20 && c != 0x7f && c < 0x80)) {
                cbm_sb_append_n(sb, p, 1);
            } else if (c >= 0x80) {
                size_t sequence = utf8_sequence_length((const unsigned char *)p, (size_t)(end - p));
                if (sequence && p + sequence <= end) {
                    cbm_sb_append_n(sb, p, sequence);
                    p += sequence - 1;
                } else {
                    cbm_sb_append_n(sb, "\xEF\xBF\xBD", 3);
                }
            } else {
                char escaped[8];
                snprintf(escaped, sizeof(escaped), "\\u%04x", (unsigned)c);
                cbm_sb_append(sb, escaped);
            }
        }
        cbm_sb_append_n(sb, "\n", 1);
        if (!newline) {
            break;
        }
        line_offset = (size_t)(newline - text) + 1;
        if (line_offset == len) {
            break;
        }
    }
}

static void json_tree_scalar(cbm_sb_t *sb, yyjson_val *value) {
    if (yyjson_is_str(value)) {
        append_value_n(sb, yyjson_get_str(value), yyjson_get_len(value));
    } else if (yyjson_is_bool(value)) {
        cbm_sb_append(sb, yyjson_get_bool(value) ? "true" : "false");
    } else if (yyjson_is_null(value)) {
        cbm_sb_append(sb, "null");
    } else if (yyjson_is_num(value)) {
        char *encoded = yyjson_val_write(value, 0, NULL);
        cbm_sb_append(sb, encoded ? encoded : "null");
        free(encoded);
    } else {
        char *encoded = yyjson_val_write(value, 0, NULL);
        append_value(sb, encoded ? encoded : "null");
        free(encoded);
    }
}

static bool json_tree_array_is_object_table(yyjson_val *array, yyjson_val **first_out) {
    if (!array || !first_out) {
        return false;
    }
    size_t count = yyjson_arr_size(array);
    if (count == 0) {
        return false;
    }
    yyjson_val *first = yyjson_arr_get_first(array);
    if (!first || !yyjson_is_obj(first) || yyjson_obj_size(first) == 0) {
        return false;
    }
    size_t expected = yyjson_obj_size(first);
    bool has_scalar = false;
    size_t index;
    size_t maximum;
    yyjson_val *item;
    yyjson_arr_foreach(array, index, maximum, item) {
        if (!yyjson_is_obj(item) || yyjson_obj_size(item) != expected) {
            return false;
        }
        size_t key_index;
        size_t key_maximum;
        yyjson_val *key;
        yyjson_val *first_cell;
        yyjson_obj_foreach(first, key_index, key_maximum, key, first_cell) {
            yyjson_val *cell = yyjson_obj_getn(item, yyjson_get_str(key), yyjson_get_len(key));
            if (!cell || yyjson_is_ctn(cell) != yyjson_is_ctn(first_cell)) {
                return false;
            }
            has_scalar |= !yyjson_is_ctn(cell);
        }
    }
    *first_out = first;
    return has_scalar;
}

static void json_tree_value(cbm_sb_t *sb, const char *key_name, size_t key_len, yyjson_val *value,
                            int depth);

static void json_tree_object_table(cbm_sb_t *sb, const char *key_name, size_t key_len,
                                   yyjson_val *array, yyjson_val *first, int depth) {
    if (!sb || !key_name || !array || !first) {
        return;
    }
    json_tree_indent(sb, depth);
    append_key_n(sb, key_name, key_len);
    char count[48];
    snprintf(count, sizeof(count), ": %zu  (cols:", yyjson_arr_size(array));
    cbm_sb_append(sb, count);

    size_t key_index;
    size_t key_maximum;
    yyjson_val *column;
    yyjson_val *first_value;
    yyjson_obj_foreach(first, key_index, key_maximum, column, first_value) {
        if (yyjson_is_ctn(first_value)) {
            continue;
        }
        cbm_sb_append_n(sb, " ", 1);
        append_key_n(sb, yyjson_get_str(column), yyjson_get_len(column));
    }
    cbm_sb_append_n(sb, ")\n", 2);

    size_t row_index;
    size_t row_maximum;
    yyjson_val *row;
    yyjson_arr_foreach(array, row_index, row_maximum, row) {
        json_tree_indent(sb, depth + 1);
        bool first_cell = true;
        yyjson_obj_foreach(first, key_index, key_maximum, column, first_value) {
            if (yyjson_is_ctn(first_value)) {
                continue;
            }
            if (!first_cell) {
                cbm_sb_append_n(sb, " ", 1);
            }
            yyjson_val *cell = yyjson_obj_getn(row, yyjson_get_str(column), yyjson_get_len(column));
            json_tree_scalar(sb, cell);
            first_cell = false;
        }
        cbm_sb_append_n(sb, "\n", 1);
        /* Child fields stay under their owning row instead of becoming JSON strings. */
        yyjson_obj_foreach(first, key_index, key_maximum, column, first_value) {
            if (yyjson_is_ctn(first_value)) {
                yyjson_val *cell =
                    yyjson_obj_getn(row, yyjson_get_str(column), yyjson_get_len(column));
                json_tree_value(sb, yyjson_get_str(column), yyjson_get_len(column), cell,
                                depth + 2);
            }
        }
    }
}

static void json_tree_array(cbm_sb_t *sb, const char *key_name, size_t key_len, yyjson_val *array,
                            int depth) {
    yyjson_val *first = NULL;
    if (json_tree_array_is_object_table(array, &first)) {
        json_tree_object_table(sb, key_name, key_len, array, first, depth);
        return;
    }

    json_tree_indent(sb, depth);
    append_key_n(sb, key_name, key_len);
    char count[48];
    snprintf(count, sizeof(count), ": %zu\n", yyjson_arr_size(array));
    cbm_sb_append(sb, count);
    size_t index;
    size_t maximum;
    yyjson_val *item;
    yyjson_arr_foreach(array, index, maximum, item) {
        if (yyjson_is_obj(item)) {
            json_tree_indent(sb, depth + 1);
            cbm_sb_append(sb, "-\n");
            size_t field_index;
            size_t field_maximum;
            yyjson_val *field;
            yyjson_val *field_value;
            yyjson_obj_foreach(item, field_index, field_maximum, field, field_value) {
                json_tree_value(sb, yyjson_get_str(field), yyjson_get_len(field), field_value,
                                depth + 2);
            }
        } else if (yyjson_is_arr(item)) {
            json_tree_value(sb, "-", 1, item, depth + 1);
        } else {
            json_tree_indent(sb, depth + 1);
            cbm_sb_append(sb, "- ");
            json_tree_scalar(sb, item);
            cbm_sb_append_n(sb, "\n", 1);
        }
    }
}

static void json_tree_value(cbm_sb_t *sb, const char *key_name, size_t key_len, yyjson_val *value,
                            int depth) {
    if (depth >= JSON_TREE_MAX_DEPTH) {
        json_tree_indent(sb, depth);
        append_key_n(sb, key_name, key_len);
        cbm_sb_append(sb, ": ");
        char *encoded = yyjson_val_write(value, 0, NULL);
        append_value(sb, encoded ? encoded : "null");
        free(encoded);
        cbm_sb_append_n(sb, "\n", 1);
        return;
    }
    if (yyjson_is_obj(value)) {
        json_tree_indent(sb, depth);
        append_key_n(sb, key_name, key_len);
        cbm_sb_append(sb, ":\n");
        size_t index;
        size_t maximum;
        yyjson_val *key;
        yyjson_val *child;
        yyjson_obj_foreach(value, index, maximum, key, child) {
            json_tree_value(sb, yyjson_get_str(key), yyjson_get_len(key), child, depth + 1);
        }
    } else if (yyjson_is_arr(value)) {
        json_tree_array(sb, key_name, key_len, value, depth);
    } else if (yyjson_is_str(value) &&
               !memchr(yyjson_get_str(value), '\0', yyjson_get_len(value)) &&
               (memchr(yyjson_get_str(value), '\n', yyjson_get_len(value)) ||
                memchr(yyjson_get_str(value), '\r', yyjson_get_len(value)))) {
        json_tree_indent(sb, depth);
        append_key_n(sb, key_name, key_len);
        cbm_sb_append(sb, ": ");
        json_tree_block_string(sb, yyjson_get_str(value), yyjson_get_len(value), depth);
    } else {
        json_tree_indent(sb, depth);
        append_key_n(sb, key_name, key_len);
        cbm_sb_append(sb, ": ");
        json_tree_scalar(sb, value);
        cbm_sb_append_n(sb, "\n", 1);
    }
}

char *cbm_json_to_tree(const char *json) {
    if (!json) {
        return NULL;
    }
    yyjson_doc *document = yyjson_read(json, strlen(json), 0);
    if (!document) {
        return NULL;
    }
    yyjson_val *root = yyjson_doc_get_root(document);
    cbm_sb_t sb;
    cbm_sb_init(&sb);
    if (yyjson_is_obj(root)) {
        size_t index;
        size_t maximum;
        yyjson_val *key;
        yyjson_val *value;
        yyjson_obj_foreach(root, index, maximum, key, value) {
            json_tree_value(&sb, yyjson_get_str(key), yyjson_get_len(key), value, 0);
        }
    } else if (yyjson_is_arr(root)) {
        json_tree_array(&sb, "items", sizeof("items") - 1, root, 0);
    } else {
        cbm_sb_append(&sb, "value: ");
        json_tree_scalar(&sb, root);
        cbm_sb_append_n(&sb, "\n", 1);
    }
    yyjson_doc_free(document);
    return cbm_sb_finish(&sb);
}
