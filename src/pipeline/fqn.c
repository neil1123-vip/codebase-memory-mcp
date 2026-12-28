/*
 * fqn.c — Fully Qualified Name computation for graph nodes.
 *
 * Implements the FQN scheme: project.dir.parts.name
 * Handles Python __init__.py, JS/TS index.{js,ts}, path separators.
 */
#include "pipeline/pipeline.h"
#include "discover/discover.h"
#include "discover/userconfig.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/mem_core.h"
#include "foundation/platform.h"
#include "foundation/str_util.h"

#include <stdbool.h>
#include <stddef.h> // NULL
#include <stdint.h> // uint32_t
#include <stdio.h>
#include <stdlib.h>
#include <string.h> // strdup
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#endif

/* Max bytes for a derived project name. The name becomes a filename component
 * ("<cache>/<name>.db" and sidecars ".db-wal"/".db.corrupt"), so it must stay
 * under the filesystem's 255-byte component limit. 200 leaves headroom for the
 * longest sidecar suffix. #571 hex-encodes each non-ASCII byte to 2 chars, so a
 * deep CJK path can triple past 255 and make the DB file un-openable (#624). */
#define FQN_MAX_NAME_LEN 200

/* ── Internal helpers ─────────────────────────────────────────────── */

/* A container build file named for its variant ("Dockerfile.debug") keeps
 * the suffix: it is no language extension, and dropping it would give the
 * variant the QN of the plain Dockerfile beside it. Mirrors strip_ext_len in
 * internal/cbm/helpers.c -- both must agree. */
static bool fqn_build_file_variant(const char *base) {
    return strncmp(base, "Dockerfile.", strlen("Dockerfile.")) == 0 ||
           strncmp(base, "Containerfile.", strlen("Containerfile.")) == 0;
}

static bool path_separator(char c) {
    return c == '/' || c == '\\';
}

static size_t basename_offset(const char *path, size_t end) {
    while (end && !path_separator(path[end - 1]))
        end--;
    return end;
}

/* Only the basename can lose its extension. A symbol also drops a final
 * index or __init__, while the module and File nodes keep their identities. */
static size_t fqn_stem_length(const char *path, size_t end, bool symbol) {
    size_t base = basename_offset(path, end);
    if (!fqn_build_file_variant(path + base)) {
        const char *dot = strrchr(path + base, '.');
        if (dot)
            end = (size_t)(dot - path);
    }
    if (!symbol)
        return end;
    while (end && path_separator(path[end - 1]))
        end--;
    base = basename_offset(path, end);
    size_t len = end - base;
    if (cbm_fqn_stem_left_out(path + base, len))
        return base;
    return end;
}

typedef enum {
    FQN_DOTTED,
    FQN_SLASH,
    FQN_LITERAL,
    FQN_LITERAL_MODULE,
    FQN_LITERAL_DIR_MODULE,
} FqnPath;

/* Count the separated path or compact it in place, including the leading separator. */
static size_t fqn_path(char *out, const char *path, size_t len, FqnPath form) {
    size_t written = 0;
    char delimiter = form == FQN_SLASH ? '/' : '.';
    bool literal = form == FQN_LITERAL_MODULE || form == FQN_LITERAL_DIR_MODULE;
    bool separator = true;
    for (size_t i = 0; i < len; i++) {
        char c = path[i];
        if (c == '/' || (!literal && c == '\\')) {
            separator = true;
            continue;
        }
        /* The extractor strips a leading dot in file modules only. */
        if (form == FQN_LITERAL_MODULE && separator && c == '.') {
            if (++i == len || path[i] == '/')
                continue;
            c = path[i];
        }
        if (separator) {
            if (out)
                out[written] = delimiter;
            written++;
            separator = false;
        }
        if (out)
            out[written] = c;
        written++;
    }
    return written;
}

/* Check the suffix as an extension (.env is also a special filename).
 * Content-probed suffixes like .m take precedence over Go overrides. */
static bool fqn_go_extension(const char *ext) {
    return cbm_language_for_extension(ext) == CBM_LANG_GO && cbm_language_probe_bytes(ext) == 0;
}

/* A literal dot in a Go path can flatten to the same File QN as a directory separator. */
static bool fqn_go_file_path(const char *path, size_t len) {
    static const char extension[] = ".go";
    size_t suffix = sizeof(extension) - 1;
    if (len >= suffix && strcmp(path + len - suffix, extension) == 0)
        return memchr(path, '.', len - suffix) != NULL;
    /* A nested extensionless "go" can also collide with a plain .go file. */
    if (len > suffix && path_separator(path[len - suffix]) &&
        strcmp(path + len - suffix + 1, extension + 1) == 0)
        return true;
    const cbm_userconfig_t *config = cbm_get_user_lang_config();
    if (!config || !config->count)
        return false;
    const char *leaf = path + basename_offset(path, len);
    const char *dot = strrchr(leaf, '.');
    /* A compound override can give a.b.ext a different language from a/b.ext. */
    if (dot)
        return memchr(path, '.', (size_t)(dot - path)) &&
               (fqn_go_extension(dot) ||
                cbm_language_classify(leaf, NULL, 0, false, false) == CBM_LANG_GO);
    for (int i = 0; leaf != path && i < config->count; i++) {
        const cbm_userext_t *entry = &config->entries[i];
        if (entry->lang == CBM_LANG_GO && entry->ext && entry->ext[0] == '.' &&
            !strcmp(leaf, entry->ext + 1))
            return fqn_go_extension(entry->ext);
    }
    return false;
}

static char *fqn_join(const char *project, const char *path, size_t len, const char *name,
                      FqnPath form) {
    if (!project)
        return strdup("");
    size_t proj_len = strlen(project);
    size_t name_len = name ? strlen(name) : 0;
    size_t overhead = form == FQN_DOTTED ? 3 : 4;
    if (proj_len > SIZE_MAX - overhead || len > SIZE_MAX - overhead - proj_len ||
        name_len > SIZE_MAX - overhead - proj_len - len)
        return NULL;
    char *qn = malloc(proj_len + len + name_len + overhead);
    if (!qn)
        return NULL;
    memcpy(qn, project, proj_len);
    char *out = qn + proj_len;
    if (form == FQN_LITERAL_MODULE || form == FQN_LITERAL_DIR_MODULE) {
        out[fqn_path(out, path, len, form)] = '\0';
        return qn;
    }
    if (form != FQN_DOTTED)
        *out++ = '.';
    memcpy(out + 1, path, len);
    out[len + 1] = '\0';
    if (form == FQN_LITERAL) {
        *out = '/';
        out += len + 1;
        if (!name)
            *out++ = '/';
    } else {
        /* Removing an extension must not turn a POSIX filename like a:.py into a drive. */
        if (len != 2 || path[len] != '.')
            cbm_normalize_path_sep(out + 1);
        out += fqn_path(out, out + 1, len, form);
    }
    if (name_len) {
        *out++ = '.';
        memcpy(out, name, name_len);
        out += name_len;
    }
    *out = '\0';
    return qn;
}

char *cbm_pipeline_fqn_compute(const char *project, const char *rel_path, const char *name) {
    const char *path = rel_path ? rel_path : "";
    size_t len = strlen(path);
    /* #1077/#964: File nodes retain .env variants and same-stem C/C++ siblings. */
    bool file = name && strcmp(name, "__file__") == 0;
    if (!file)
        len = fqn_stem_length(path, len, name && name[0]);
    FqnPath form = file && fqn_go_file_path(path, len) ? FQN_SLASH : FQN_DOTTED;
    return fqn_join(project, path, len, name, form);
}

/* Discovery already separates components with '/'. POSIX backslashes are filename bytes. */
char *cbm_pipeline_fqn_file(const char *project, const char *path) {
#ifndef _WIN32
    if (path && strchr(path, '\\'))
        return fqn_join(project, path, strlen(path), "__file__", FQN_LITERAL);
#endif
    return cbm_pipeline_fqn_compute(project, path, "__file__");
}

char *cbm_pipeline_fqn_repo_folder(const char *project, const char *path) {
#ifndef _WIN32
    if (path && strchr(path, '\\'))
        return fqn_join(project, path, strlen(path), NULL, FQN_LITERAL);
#endif
    return cbm_pipeline_fqn_folder(project, path);
}

char *cbm_pipeline_fqn_module(const char *project, const char *rel_path) {
    return cbm_pipeline_fqn_compute(project, rel_path, NULL);
}

char *cbm_pipeline_fqn_repo_module(const char *project, const char *path, bool module_is_dir) {
#ifndef _WIN32
    if (path && strchr(path, '\\')) {
        const char *slash = strrchr(path, '/');
        if (module_is_dir)
            return fqn_join(project, path, slash ? (size_t)(slash - path) : 0, NULL,
                            FQN_LITERAL_DIR_MODULE);
        const char *base = slash ? slash + 1 : path;
        const char *dot = strrchr(base, '.');
        size_t len = dot && dot != base && !fqn_build_file_variant(base) ? (size_t)(dot - path)
                                                                         : strlen(path);
        return fqn_join(project, path, len, NULL, FQN_LITERAL_MODULE);
    }
#endif
    return cbm_pipeline_fqn_module_dir(project, path, module_is_dir);
}

char *cbm_pipeline_fqn_repo_module_stem(const char *project, const char *path) {
#ifndef _WIN32
    if (path && strchr(path, '\\'))
        return fqn_join(project, path, strlen(path), NULL, FQN_LITERAL_MODULE);
#endif
    return cbm_pipeline_fqn_folder(project, path);
}

char *cbm_pipeline_fqn_module_dir(const char *project, const char *rel_path, bool module_is_dir) {
    if (!module_is_dir) {
        /* Filename-stem module (default for all but Java/Go). */
        return cbm_pipeline_fqn_module(project, rel_path);
    }
    const char *path = rel_path ? rel_path : "";
    size_t base = basename_offset(path, strlen(path));
    return fqn_join(project, path, base, NULL, FQN_DOTTED);
}

static size_t parent_length(const char *path, size_t len) {
#ifdef _WIN32
    size_t base = basename_offset(path, len);
#else
    size_t base = len;
    while (base && path[base - 1] != '/')
        base--;
#endif
    return base ? base - 1 : 0;
}

/* Strip an explicit JS/TS module file extension while preserving dots that are
 * part of an extensionless basename (e.g. "featureX.engine"). */
static size_t strip_js_module_ext(const char *seg_start, size_t seg_len) {
    static const char *const extensions[] = {
        ".js", ".jsx", ".mjs", ".cjs", ".ts", ".tsx", ".mts", ".cts", ".json",
    };
    for (size_t i = 0; i < sizeof(extensions) / sizeof(extensions[0]); i++) {
        size_t ext_len = strlen(extensions[i]);
        if (seg_len > ext_len &&
            memcmp(seg_start + seg_len - ext_len, extensions[i], ext_len) == 0) {
            return seg_len - ext_len;
        }
    }
    return seg_len;
}

static bool append_relative_import(char *path, size_t used, const char *p, bool js) {
    const char *sep = js ? "/" : ".";
    while (*p) {
        const char *part = p;
        size_t len = strcspn(p, sep);
        p += len;
        if (*p)
            p++;
        if (!len || (len == 1 && *part == '.'))
            continue;
        if (len == 2 && !memcmp(part, "..", 2)) {
            if (!used)
                return false;
            used = parent_length(path, used);
            continue;
        }
        if (js && !part[len])
            len = strip_js_module_ext(part, len);
        if (used)
            path[used++] = '/';
        memcpy(path + used, part, len);
        used += len;
    }
    path[used] = '\0';
    return true;
}

char *cbm_pipeline_resolve_relative_import(const char *source_rel, const char *module_path) {
    if (!module_path || *module_path != '.')
        return NULL;
    const char *source = source_rel ? source_rel : "";
    size_t used = parent_length(source, strlen(source));
    bool js = strchr(module_path, '/') != NULL;
    if (!js) {
        /* Python's first dot names the current package. */
        module_path++;
        while (*module_path == '.') {
            used = parent_length(source, used);
            module_path++;
        }
    }

    /* At most one new separator: all others replace input separators. */
    size_t len = strlen(module_path);
    if (used > SIZE_MAX - 2 || len > SIZE_MAX - used - 2)
        return NULL;
    char *path = malloc(used + len + 2);
    if (!path)
        return NULL;
#ifdef _WIN32
    for (size_t i = 0; i < used; i++)
        path[i] = source[i] == '\\' ? '/' : source[i];
#else
    memcpy(path, source, used);
#endif
    if (!append_relative_import(path, used, module_path, js)) {
        free(path);
        return NULL;
    }
    return path;
}

size_t cbm_pipeline_fqn_symbol_prefix_len(const char *project, const char *rel_path) {
    if (!project)
        return 0;
    const char *path = rel_path ? rel_path : "";
    size_t len = fqn_stem_length(path, strlen(path), true);
    return strlen(project) + fqn_path(NULL, path, len, FQN_DOTTED);
}

char *cbm_pipeline_fqn_folder(const char *project, const char *rel_dir) {
    const char *path = rel_dir ? rel_dir : "";
    return fqn_join(project, path, strlen(path), NULL, FQN_DOTTED);
}

/* Bound a derived project name to FQN_MAX_NAME_LEN bytes so "<cache>/<name>.db"
 * stays within the filesystem's 255-byte filename-component limit (#624). Names
 * within the cap are returned UNCHANGED (no drift). Longer names keep their first
 * (CAP-9) bytes and get a "-XXXXXXXX" FNV-1a hash of the FULL name appended, so
 * two long paths that share a prefix but differ later still map to distinct
 * names. The suffix ends in a hex digit, so the result stays validator-safe. */
static char *fqn_bound_name_len(char *name) {
    if (!name) {
        return name;
    }
    size_t n = strlen(name);
    if (n <= FQN_MAX_NAME_LEN) {
        return name; /* within cap → unchanged, no drift */
    }
    uint32_t h = 2166136261u; /* FNV-1a offset basis over the FULL name */
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)name[i];
        h *= 16777619u;
    }
    /* Keep first (CAP-9) bytes + "-" + 8 hex = CAP total. The buffer holds n+1
     * bytes and n > CAP, so writing 9 chars + NUL at offset (CAP-9) fits. */
    snprintf(name + (FQN_MAX_NAME_LEN - 9), 10, "-%08x", h);
    return name;
}

static bool path_is_root_syntax(const char *path) {
    if (!path || !path[0]) {
        return false;
    }
    for (const char *p = path; *p; p++) {
        if (*p != '/' && *p != '\\' && *p != ':') {
            return false;
        }
    }
    return true;
}

char *cbm_project_name_from_path(const char *abs_path) {
    if (!abs_path || !abs_path[0]) {
        return strdup("root");
    }
    if (path_is_root_syntax(abs_path)) {
        return strdup("root");
    }

    char real[CBM_SZ_4K];
    const char *name_path = abs_path;
    /* Wide-path canonicalization — the ANSI _access/_fullpath pair corrupted
     * CJK paths on CJK-locale Windows (#973). */
    if (cbm_canonical_path(abs_path, real, sizeof(real))) {
        cbm_normalize_path_sep(real);
        name_path = real;
    }
    return cbm_project_name_sanitize(name_path);
}

char *cbm_project_name_for_index(const char *repo_path, const char *name_override) {
    char *key = name_override && name_override[0] ? cbm_project_name_sanitize(name_override)
                                                  : cbm_project_name_from_path(repo_path);
    if (!cbm_validate_project_name(key)) {
        cbm_project_name_free(key);
        return NULL;
    }
    return key;
}

void cbm_project_name_free(char *name) {
    free(name);
}

char *cbm_project_name_sanitize(const char *name_path) {
    /* Work on mutable copy. NULL and "" map to "" and fall through to the
     * empty-after-trim "root" return below. */
    char *path = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, name_path ? name_path : "");
    if (!path) {
        return NULL;
    }
    size_t len = strlen(path);

    /* Normalize path separators */
    cbm_normalize_path_sep(path);

    /* Map every character that is unsafe for portable project DB names. We
     * keep derived names in [A-Za-z0-9._-], so anything else — path
     * separators, ':', spaces, '@', '+', … — must be normalized here.
     * Otherwise a repo like
     * "/home/u/my project" yields the name "home-u-my project": indexing
     * creates the DB and it shows in list_projects, but resolve_store rejects
     * the space and reports project-not-found (#349).
     *
     * Non-ASCII bytes (UTF-8 of CJK and other scripts, all >= 0x80) are NOT
     * dropped to '-' — that silently erased whole path segments and produced
     * unrecognizable / colliding names (#571). Instead each non-ASCII byte is
     * transliterated to its two lowercase hex digits, which use only [0-9a-f]
     * and therefore stay validator-safe while preserving the segment. */
    static const char hex_digits[] = "0123456789abcdef";
    char *mapped = malloc(len * 2 + 1); /* worst case: every byte → 2 hex chars */
    if (!mapped) {
        cbm_free(CBM_MEM_CLASS_OTHER, path);
        return strdup("root");
    }
    size_t mlen = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)path[i];
        bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-';
        if (safe) {
            mapped[mlen++] = (char)c;
        } else if (c >= 0x80) {
            mapped[mlen++] = hex_digits[(c >> 4) & 0xF];
            mapped[mlen++] = hex_digits[c & 0xF];
        } else {
            mapped[mlen++] = '-';
        }
    }
    mapped[mlen] = '\0';
    cbm_free(CBM_MEM_CLASS_OTHER, path);
    path = mapped;
    len = mlen;

    /* Collapse repeated dashes and dots, preserving the hash separator of a
     * capped key whose retained prefix already ends in a dash. */
    const size_t separator = FQN_MAX_NAME_LEN - CBM_SZ_8 - SKIP_ONE;
    bool capped = len == FQN_MAX_NAME_LEN && path[separator] == '-' &&
                  strspn(path + separator + SKIP_ONE, hex_digits) == CBM_SZ_8;
    char *dst = path;
    char prev = 0;
    for (size_t i = 0; i < len; i++) {
        if ((path[i] == '-' && prev == '-' && !(capped && i == separator)) ||
            (path[i] == '.' && prev == '.')) {
            continue;
        }
        *dst++ = path[i];
        prev = path[i];
    }
    *dst = '\0';

    /* Trim leading dashes and dots (the validator rejects a leading dot). */
    char *start = path;
    while (*start == '-' || *start == '.') {
        start++;
    }

    /* Trim trailing dashes */
    size_t slen = strlen(start);
    while (slen > 0 && start[slen - SKIP_ONE] == '-') {
        start[--slen] = '\0';
    }

    if (*start == '\0') {
        free(path);
        return strdup("root");
    }

    char *result = strdup(start);
    free(path);
    if (result) {
        result = fqn_bound_name_len(result); /* #624: cap filename-component length */
    }
    return result;
}
