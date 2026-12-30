#include "git/git_context.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/mem_core.h"
#include "foundation/platform.h"
#include "foundation/sha256.h"
#include "foundation/str_util.h"
#ifdef _WIN32
#include "foundation/path_syntax_internal.h"
#include "foundation/win_utf8.h"
#include <aclapi.h>
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <ctype.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    GIT_CMD_MAX = 1024,
    GIT_OUTPUT_MAX = 4096,
};

/* Bounded worktree-status stream constants.
 * STATUS_FIELD_MAX is the largest single NUL-delimited record field we
 * buffer; a field at/over the bound is treated as a malformed stream and the
 * whole snapshot fails closed. PATH components of real repos are far below
 * this even with long paths. */
enum {
    STATUS_HEADER_LEN = 3, /* porcelain-v1 record prefix "XY " */
    STATUS_CHUNK_MAX = CBM_SZ_4K,
    STATUS_FIELD_MAX = CBM_SZ_16K,
};

static char *git_strdup(const char *s) {
    if (!s) {
        s = "";
    }
    size_t n = strlen(s) + 1;
    char *out = (char *)malloc(n);
    if (!out) {
        return NULL;
    }
    memcpy(out, s, n);
    return out;
}

static void trim_newlines(char *s) {
    if (!s) {
        return;
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
        s[--n] = '\0';
    }
}

static bool git_validate_repo_path(const char *repo_path) {
    return cbm_validate_shell_path_arg(repo_path);
}

static bool git_capture_command(const char *repo_path, const char *git_args,
                                char cmd[GIT_CMD_MAX]) {
    if (!repo_path || !git_args || !git_validate_repo_path(repo_path)) {
        return false;
    }

#ifdef _WIN32
    const char *null_dev = "NUL";
#else
    const char *null_dev = "/dev/null";
#endif
    /* Double quotes work for POSIX shells and cmd.exe. cbm_validate_shell_arg()
     * rejects quote/backslash/substitution metacharacters before interpolation. */
    int n = snprintf(cmd, GIT_CMD_MAX, "git -C \"%s\" %s 2>%s", repo_path, git_args, null_dev);
    if (n < 0 || n >= GIT_CMD_MAX) {
        return false;
    }
    cbm_log_debug("git.capture", "stage", "spawn", "args", git_args);
    return true;
}

/* Copy the first output line. Success requires a clean exit and a nonempty line. */
static int git_capture_into(const char *repo_path, const char *git_args, char *buf,
                            size_t buf_size) {
    if (!buf || buf_size == 0) {
        return CBM_NOT_FOUND;
    }
    buf[0] = '\0';
    char cmd[GIT_CMD_MAX];
    if (!git_capture_command(repo_path, git_args, cmd)) {
        return CBM_NOT_FOUND;
    }
    /* Capture isolates inherited Git repository variables and reaps the child. */
    FILE *fp = cbm_popen_git(cmd);
    if (!fp) {
        return CBM_NOT_FOUND;
    }

    cbm_log_debug("git.capture", "stage", "read", "args", git_args);
    if (!fgets(buf, (int)buf_size, fp)) {
        buf[0] = '\0';
        cbm_log_debug("git.capture", "stage", "close", "args", git_args, "output", "none");
        cbm_pclose(fp);
        cbm_log_debug("git.capture", "stage", "done", "args", git_args);
        return CBM_NOT_FOUND;
    }
    trim_newlines(buf);

    cbm_log_debug("git.capture", "stage", "close", "args", git_args);
    int rc = cbm_pclose(fp);
    cbm_log_debug("git.capture", "stage", "done", "args", git_args);
    if (rc != 0 || buf[0] == '\0') {
        buf[0] = '\0';
        return CBM_NOT_FOUND;
    }
    return 0;
}

static int git_capture(const char *repo_path, const char *git_args, char **out) {
    if (!out) {
        return CBM_NOT_FOUND;
    }
    *out = NULL;
    char buf[GIT_OUTPUT_MAX];
    if (git_capture_into(repo_path, git_args, buf, sizeof(buf)) != 0) {
        return CBM_NOT_FOUND;
    }
    *out = git_strdup(buf);
    return *out ? 0 : CBM_NOT_FOUND;
}

/* Regular file, not a directory and not a symlink. Uses the Unicode-safe
 * path probe: stat() follows links and rejects non-ASCII paths on Windows,
 * which upstream removed from this file in the Unicode repository-path fix. */
static bool path_is_regular_file(const char *path) {
    cbm_path_info_t info;
    return cbm_path_info_utf8(path, &info) == CBM_PATH_INFO_OK && info.is_regular;
}

static bool path_is_absolute(const char *path) {
    if (!path || !path[0]) {
        return false;
    }
    if (path[0] == '/') {
        return true;
    }
#ifdef _WIN32
    return path[0] == '\\' || (isalpha((unsigned char)path[0]) && path[1] == ':');
#else
    return false;
#endif
}

static bool read_git_metadata_file(FILE *file, char *out, size_t size) {
    if (!file) {
        return false;
    }
    size_t len = fread(out, 1, size, file);
    bool valid = len > 0 && len < size && !ferror(file) && !memchr(out, '\0', len);
    fclose(file);
    if (!valid) {
        return false;
    }
    out[len] = '\0';
    trim_newlines(out);
    return out[0] != '\0';
}

static FILE *open_git_metadata(const char *path) {
#ifdef _WIN32
    wchar_t *wide = cbm_path_to_wide_in(CBM_MEM_CLASS_OTHER, path);
    if (!wide) {
        return NULL;
    }
    /* HEAD and refs are replaced atomically by Git. Permit replacement while
     * reading the previous complete file through its open handle. */
    HANDLE handle =
        CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    cbm_free(CBM_MEM_CLASS_OTHER, wide);
    if (handle == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        CloseHandle(handle);
        return NULL;
    }
    int fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) {
        CloseHandle(handle);
        return NULL;
    }
    FILE *file = _fdopen(fd, "rb");
    if (!file) {
        _close(fd);
    }
    return file;
#else
    /* A ref can be replaced between inspection and open. Never wait for
     * a pipe writer or follow a newly substituted symlink. */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return NULL;
    struct stat st;
    FILE *file = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? fdopen(fd, "rb") : NULL;
    if (!file)
        close(fd);
    return file;
#endif
}

static bool read_git_metadata(const char *path, char *out, size_t size) {
    return path_is_regular_file(path) && read_git_metadata_file(open_git_metadata(path), out, size);
}

static bool resolve_git_path(const char *root, const char *value, char *out, size_t size) {
    if (!value[0]) {
        return false;
    }
    int n = path_is_absolute(value) ? snprintf(out, size, "%s", value)
                                    : snprintf(out, size, "%s/%s", root, value);
    return n > 0 && (size_t)n < size;
}

/* Read the "gitdir: <path>" pointer out of a gitlink FILE at <path>/.git.
 * Returns false when .git is missing, a directory (ordinary repo), or holds no
 * pointer. A relative pointer is resolved against path. */
static bool read_gitlink_target(const char *path, char *out, size_t out_size) {
    char dot_git[GIT_OUTPUT_MAX];
    int n = snprintf(dot_git, sizeof(dot_git), "%s/.git", path);
    static const char prefix[] = "gitdir: ";
    char line[GIT_OUTPUT_MAX];
    if (n < 0 || (size_t)n >= sizeof(dot_git) || !read_git_metadata(dot_git, line, sizeof(line)) ||
        strncmp(line, prefix, sizeof(prefix) - 1) != 0) {
        return false;
    }
    return resolve_git_path(path, line + sizeof(prefix) - 1, out, out_size);
}

static bool git_oid_text(const char *text) {
    enum { SHA1_HEX_LENGTH = 40, SHA256_HEX_LENGTH = 64 };
    size_t len = strlen(text);
    return (len == SHA1_HEX_LENGTH || len == SHA256_HEX_LENGTH) &&
           strspn(text, "0123456789abcdefABCDEF") == len;
}

static bool read_valid_git_head(const char *git_dir, char head[GIT_OUTPUT_MAX]) {
    char path[GIT_OUTPUT_MAX];
    int n = snprintf(path, sizeof(path), "%s/HEAD", git_dir);
    if (n < 0 || (size_t)n >= sizeof(path) || !read_git_metadata(path, head, GIT_OUTPUT_MAX)) {
        return false;
    }
    if (strncmp(head, "ref:", 4) == 0) {
        const char *ref = head + 4;
        while (isspace((unsigned char)*ref)) {
            ref++;
        }
        return strncmp(ref, "refs/", 5) == 0 && ref[5] != '\0';
    }
    return git_oid_text(head);
}

static bool git_common_dir(const char *git_dir, char *common_dir, size_t size) {
    char path[GIT_OUTPUT_MAX];
    int n = snprintf(path, sizeof(path), "%s/commondir", git_dir);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        return false;
    }
    /* Linked worktrees keep their own HEAD and share the object and ref stores. */
    cbm_path_info_t info;
    if (cbm_path_info_utf8(path, &info) != CBM_PATH_INFO_ABSENT) {
        char common_value[GIT_OUTPUT_MAX];
        return read_git_metadata(path, common_value, sizeof(common_value)) &&
               resolve_git_path(git_dir, common_value, common_dir, size);
    }
    n = snprintf(common_dir, size, "%s", git_dir);
    return n > 0 && (size_t)n < size;
}

static bool git_dir_has_storage(const char *common_dir) {
    char path[GIT_OUTPUT_MAX];
    int n = snprintf(path, sizeof(path), "%s/objects", common_dir);
    if (n < 0 || (size_t)n >= sizeof(path) || !cbm_is_dir(path)) {
        return false;
    }
    n = snprintf(path, sizeof(path), "%s/refs", common_dir);
    return n > 0 && (size_t)n < sizeof(path) && cbm_is_dir(path);
}

static bool git_project_dirs_with_head(const char *path, char *git_dir, char *common_dir,
                                       size_t size, char head[GIT_OUTPUT_MAX]) {
    if (!path || !path[0] || !git_dir || !common_dir || !size) {
        return false;
    }
    char dot_git[GIT_OUTPUT_MAX];
    int n = snprintf(dot_git, sizeof(dot_git), "%s/.git", path);
    cbm_path_info_t info;
    if (n < 0 || (size_t)n >= sizeof(dot_git) ||
        cbm_path_info_utf8(dot_git, &info) != CBM_PATH_INFO_OK || info.is_symlink) {
        return false;
    }
    if (info.is_directory) {
        if ((size_t)n >= size) {
            return false;
        }
        memcpy(git_dir, dot_git, (size_t)n + 1);
    } else if (!info.is_regular || !read_gitlink_target(path, git_dir, size)) {
        return false;
    }
    return read_valid_git_head(git_dir, head) && git_common_dir(git_dir, common_dir, size) &&
           git_dir_has_storage(common_dir);
}

bool cbm_git_project_dirs(const char *path, char *git_dir, char *common_dir, size_t size) {
    char head[GIT_OUTPUT_MAX];
    return git_project_dirs_with_head(path, git_dir, common_dir, size, head);
}

bool cbm_git_is_project_root(const char *path) {
    char git_dir[GIT_OUTPUT_MAX];
    char common_dir[GIT_OUTPUT_MAX];
    return cbm_git_project_dirs(path, git_dir, common_dir, sizeof(git_dir));
}

/* 1 = linked-worktree gitlink, 0 = a different git anchor (stop walking),
 * -1 = no .git at this directory (keep walking). */
static int linked_worktree_anchor(const char *path) {
    char dot_git[GIT_OUTPUT_MAX];
    int n = snprintf(dot_git, sizeof(dot_git), "%s/.git", path);
    if (n < 0 || n >= (int)sizeof(dot_git)) {
        return 0;
    }
    cbm_path_info_t info;
    if (cbm_path_info_utf8(dot_git, &info) != CBM_PATH_INFO_OK) {
        return -1;
    }
    /* A directory .git is a main checkout. Anything else that is not a
     * regular gitlink file (a symlink, for example) is also an anchor:
     * do not follow it, and do not blame a parent worktree for this tree. */
    if (!info.is_regular) {
        return 0;
    }
    char git_dir[GIT_OUTPUT_MAX];
    if (!read_gitlink_target(path, git_dir, sizeof(git_dir))) {
        return 0;
    }
    /* Only linked worktrees carry <gitdir>/commondir; a submodule gitlink
     * points at <super>/.git/modules/<name>, which does not. */
    char commondir[GIT_OUTPUT_MAX];
    n = snprintf(commondir, sizeof(commondir), "%s/commondir", git_dir);
    if (n < 0 || n >= (int)sizeof(commondir)) {
        return 0;
    }
    return path_is_regular_file(commondir) ? 1 : 0;
}

static bool parent_directory(char *path) {
    size_t n = strlen(path);
    while (n > 1 && (path[n - 1] == '/' || path[n - 1] == '\\')) {
        path[--n] = '\0';
    }
#ifdef _WIN32
    if ((n == 2 && path[1] == ':') ||
        (n == 3 && path[1] == ':' && (path[2] == '/' || path[2] == '\\'))) {
        return false;
    }
#endif
    if (n <= 1) {
        return false;
    }
    char *slash = NULL;
    for (size_t i = 0; i < n; i++) {
        if (path[i] == '/' || path[i] == '\\') {
            slash = path + i;
        }
    }
    if (!slash) {
        return false;
    }
    if (slash == path) {
        path[1] = '\0';
        return true;
    }
    *slash = '\0';
    return true;
}

/* On a linked-worktree hit, optionally copy that anchor directory into root_out. */
static bool walk_linked_worktree_root(const char *path, char *root_out, size_t root_out_size) {
    if (!path || !path[0]) {
        return false;
    }
    char current[GIT_OUTPUT_MAX];
    int n = snprintf(current, sizeof(current), "%s", path);
    if (n < 0 || n >= (int)sizeof(current)) {
        return false;
    }
    size_t len = strlen(current);
    while (len > 1 && (current[len - 1] == '/' || current[len - 1] == '\\')) {
        current[--len] = '\0';
    }
    /* A session cwd or index_repository path is often a subdirectory. Walk
     * ancestors until a git anchor so ignore_worktrees applies to the whole
     * linked checkout, not only its root. */
    /* Bound is the path itself: each step drops one component and stops at
     * the filesystem root. A fixed depth would miss a deep session cwd. */
    for (;;) {
        int kind = linked_worktree_anchor(current);
        if (kind >= 0) {
            if (kind != 1) {
                return false;
            }
            if (root_out && root_out_size > 0U) {
                int written = snprintf(root_out, root_out_size, "%s", current);
                if (written < 0 || (size_t)written >= root_out_size) {
                    return false;
                }
            }
            return true;
        }
        char previous[GIT_OUTPUT_MAX];
        snprintf(previous, sizeof(previous), "%s", current);
        if (!parent_directory(current) || strcmp(previous, current) == 0) {
            return false;
        }
    }
}

bool cbm_git_is_linked_worktree(const char *path) {
    return walk_linked_worktree_root(path, NULL, 0U);
}

bool cbm_git_is_linked_worktree_root(const char *path) {
    return path && path[0] && linked_worktree_anchor(path) == 1;
}

bool cbm_git_linked_worktree_root(const char *path, char *root_out, size_t root_out_size) {
    return root_out && root_out_size > 0U &&
           walk_linked_worktree_root(path, root_out, root_out_size);
}

/* Return the first component after the volume root. */
static char *worktree_path_start(char *path) {
#ifdef _WIN32
    if (path[0] == '/' && path[1] == '/') {
        char *server = path + 2;
        char *share = strchr(server, '/');
        if (!share || cbm_path_windows_component((const unsigned char *)server,
                                                 (size_t)(share - server)) != CBM_PATH_SYNTAX_OK) {
            return NULL;
        }
        share++;
        char *end = share + strcspn(share, "/");
        if (cbm_path_windows_component((const unsigned char *)share, (size_t)(end - share)) !=
            CBM_PATH_SYNTAX_OK) {
            return NULL;
        }
        return *end ? end + 1 : end;
    }
    if (path[0] >= 'A' && path[0] <= 'Z' && path[1] == ':' && path[2] == '/') {
        return path + 3;
    }
    return NULL;
#else
    return path[0] == '/' ? path + 1 : NULL;
#endif
}

/* Normalize Git's path string without requiring the target to exist. */
static bool normalize_worktree_path(char *path) {
#ifdef _WIN32
    cbm_normalize_path_sep(path);
    wchar_t *wide = cbm_utf8_to_wide_in(CBM_MEM_CLASS_OTHER, path);
    if (!wide) {
        return false;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, wide);
#endif
    char *start = worktree_path_start(path);
    if (!start || strpbrk(path, "\r\n")) {
        return false;
    }
    char *write = start;
    for (char *read = start; *read;) {
        read += strspn(read, "/");
        size_t length = strcspn(read, "/");
        if (length == 0 || (length == 1 && read[0] == '.')) {
            read += length;
            continue;
        }
        if (length == 2 && read[0] == '.' && read[1] == '.') {
            if (write == start) {
                return false;
            }
            do {
                write--;
            } while (write > start && write[-1] != '/');
            if (write > start) {
                write--;
            }
        } else {
#ifdef _WIN32
            if (cbm_path_windows_component((const unsigned char *)read, length) !=
                CBM_PATH_SYNTAX_OK) {
                return false;
            }
#endif
            if (write[-1] != '/') {
                *write++ = '/';
            }
            memmove(write, read, length);
            write += length;
        }
        read += length;
    }
    *write = '\0';
    return true;
}

/* Strip the Git file component from a normalized absolute path. */
static bool worktree_checkout_from_gitfile(char *path) {
    char *volume = worktree_path_start(path);
    char *leaf = strrchr(volume, '/');
    if (strcmp(leaf ? leaf + 1 : volume, ".git") != 0) {
        return false;
    }
    *(leaf ? leaf : volume) = '\0';
    return true;
}

static bool real_directory(const char *path) {
    cbm_path_info_t info;
    return cbm_path_info_utf8(path, &info) == CBM_PATH_INFO_OK && info.is_directory &&
           !info.is_symlink;
}

static bool worktree_paths_may_match(const char *left, const char *right) {
#ifdef _WIN32
    return cbm_win_paths_equal_nocase(left, right);
#else
    return strcmp(left, right) == 0;
#endif
}

typedef struct {
    char root[GIT_OUTPUT_MAX];
    char git_dir[GIT_OUTPUT_MAX];
    char worktrees[GIT_OUTPUT_MAX];
} worktree_registry_t;

static bool worktree_registry_open(const char *main_root, worktree_registry_t *registry) {
    if (!cbm_canonical_path(main_root, registry->root, sizeof(registry->root)) ||
        !normalize_worktree_path(registry->root)) {
        return false;
    }
    int length = snprintf(registry->git_dir, sizeof(registry->git_dir), "%s/.git", registry->root);
    if (length <= 0 || (size_t)length >= sizeof(registry->git_dir) ||
        !normalize_worktree_path(registry->git_dir) || !real_directory(registry->git_dir)) {
        return false;
    }
    /* The common store must belong to this checkout. */
    char common[GIT_OUTPUT_MAX];
    cbm_path_info_t info;
    length = snprintf(common, sizeof(common), "%s/commondir", registry->git_dir);
    if (length <= 0 || (size_t)length >= sizeof(common) ||
        cbm_path_info_utf8(common, &info) != CBM_PATH_INFO_ABSENT ||
        !cbm_git_is_project_root(registry->root)) {
        return false;
    }
    length = snprintf(registry->worktrees, sizeof(registry->worktrees), "%s/worktrees",
                      registry->git_dir);
    return length > 0 && (size_t)length < sizeof(registry->worktrees);
}

static bool registered_worktree_path(const worktree_registry_t *registry, const char *entry,
                                     char root[GIT_OUTPUT_MAX]) {
    if (!entry[0] || !strcmp(entry, ".") || !strcmp(entry, "..") || strpbrk(entry, "/\\\r\n")) {
        return false;
    }
#ifdef _WIN32
    if (cbm_path_windows_component((const unsigned char *)entry, strlen(entry)) !=
        CBM_PATH_SYNTAX_OK) {
        return false;
    }
#endif
    char relative[GIT_OUTPUT_MAX];
    char admin[GIT_OUTPUT_MAX];
    int length = snprintf(admin, sizeof(admin), "%s/%s", registry->worktrees, entry);
    if (length <= 0 || (size_t)length >= sizeof(admin) || !real_directory(admin)) {
        return false;
    }
    char value[GIT_OUTPUT_MAX];
    char common[GIT_OUTPUT_MAX];
    length = snprintf(relative, sizeof(relative), ".git/worktrees/%s/commondir", entry);
    if (length <= 0 || (size_t)length >= sizeof(relative) ||
        !read_git_metadata_file(cbm_fopen_indexed_source(registry->root, relative), value,
                                sizeof(value)) ||
        !resolve_git_path(admin, value, common, sizeof(common)) ||
        !normalize_worktree_path(common) || strcmp(common, registry->git_dir) != 0) {
        return false;
    }
    length = snprintf(relative, sizeof(relative), ".git/worktrees/%s/gitdir", entry);
    if (length <= 0 || (size_t)length >= sizeof(relative) ||
        !read_git_metadata_file(cbm_fopen_indexed_source(registry->root, relative), value,
                                sizeof(value))) {
        return false;
    }
#ifdef _WIN32
    cbm_normalize_path_sep(value);
#endif
    return resolve_git_path(admin, value, root, GIT_OUTPUT_MAX) && normalize_worktree_path(root) &&
           worktree_checkout_from_gitfile(root);
}

bool cbm_git_visit_linked_worktrees(const char *main_root, bool (*visit)(const char *, void *),
                                    void *ctx) {
    worktree_registry_t registry;
    if (!visit || !worktree_registry_open(main_root, &registry)) {
        return false;
    }
    cbm_path_info_t before;
    int status = cbm_path_info_utf8(registry.worktrees, &before);
    if (status == CBM_PATH_INFO_ABSENT) {
        return true;
    }
    if (status != CBM_PATH_INFO_OK || !before.is_directory || before.is_symlink) {
        return false;
    }
    cbm_dir_t *dir = cbm_opendir(registry.worktrees);
    if (!dir) {
        return false;
    }
    bool ok = true;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL && !cbm_dir_failed(dir)) {
        char root[GIT_OUTPUT_MAX];
        if (!registered_worktree_path(&registry, entry->name, root)) {
            ok = false;
        } else if (!visit(root, ctx)) {
            ok = false;
            break;
        }
    }
    ok = ok && !cbm_dir_failed(dir);
    cbm_closedir(dir);
    cbm_path_info_t after;
    return ok && cbm_path_info_utf8(registry.worktrees, &after) == CBM_PATH_INFO_OK &&
           after.is_directory && !after.is_symlink && before.mtime_ns == after.mtime_ns;
}

bool cbm_git_linked_worktree_belongs_to(const char *root, const char *main_root) {
    worktree_registry_t registry;
    char worktree[GIT_OUTPUT_MAX];
    char target[GIT_OUTPUT_MAX];
    if (!cbm_canonical_path(root, worktree, sizeof(worktree)) ||
        !normalize_worktree_path(worktree) || !worktree_registry_open(main_root, &registry) ||
        !read_gitlink_target(worktree, target, sizeof(target)) ||
        !normalize_worktree_path(target)) {
        return false;
    }
    size_t length = strlen(registry.worktrees);
    if (strncmp(target, registry.worktrees, length) != 0 || target[length] != '/' ||
        !real_directory(registry.worktrees)) {
        return false;
    }
    const char *entry = target + length + 1;
    char registered[GIT_OUTPUT_MAX];
    char resolved[GIT_OUTPUT_MAX];
    return registered_worktree_path(&registry, entry, registered) &&
           worktree_paths_may_match(worktree, registered) &&
           cbm_canonical_path(registered, resolved, sizeof(resolved)) &&
           normalize_worktree_path(resolved) && strcmp(worktree, resolved) == 0;
}

bool cbm_git_same_linked_worktree(const char *a, const char *b) {
    char root_a[GIT_OUTPUT_MAX];
    char root_b[GIT_OUTPUT_MAX];
    if (!walk_linked_worktree_root(a, root_a, sizeof(root_a)) ||
        !walk_linked_worktree_root(b, root_b, sizeof(root_b))) {
        return false;
    }
    /* The gitdir file is unique per linked worktree. Comparing those pointers
     * keeps a nested worktree from matching its parent even when both are
     * linked checkouts. */
    char git_a[GIT_OUTPUT_MAX];
    char git_b[GIT_OUTPUT_MAX];
    if (!read_gitlink_target(root_a, git_a, sizeof(git_a)) ||
        !read_gitlink_target(root_b, git_b, sizeof(git_b))) {
        return false;
    }
    /* A relative gitdir is joined onto the walked path. Canonicalize both so
     * a symlink spelling of the cwd still matches the real project root.
     * Fall back to the raw string when the gitdir does not exist. */
    char norm_a[GIT_OUTPUT_MAX];
    char norm_b[GIT_OUTPUT_MAX];
    const char *left = cbm_canonical_path(git_a, norm_a, sizeof(norm_a)) ? norm_a : git_a;
    const char *right = cbm_canonical_path(git_b, norm_b, sizeof(norm_b)) ? norm_b : git_b;
    return strcmp(left, right) == 0;
}

static char *join_root_relative(const char *root, const char *rel) {
    if (!root || !root[0]) {
        return git_strdup(rel);
    }
    int n = snprintf(NULL, 0, "%s/%s", root, rel);
    if (n < 0) {
        return NULL;
    }
    char *out = (char *)malloc((size_t)n + 1);
    if (!out) {
        return NULL;
    }
    snprintf(out, (size_t)n + 1, "%s/%s", root, rel);
    return out;
}

/* Derive the canonical repo root.
 *
 * Preferred (git 2.31+): abs_common_dir is `git rev-parse --path-format=absolute
 * --git-common-dir` — git's OWN absolute, canonical common-dir. Because a main
 * repo and its linked worktree both ask the same git binary, they resolve to the
 * IDENTICAL path, so canonical_root is consistent across worktrees AND platforms
 * with no manual join or realpath/_fullpath — which diverged under msys vs native
 * path representations (#659 root cause, and the worktree==main-root breakage in
 * test_pipeline.c git_context_linked_worktree). git also resolves the relative
 * ".." internally, so the subdirectory case (#659) is fixed here too.
 *
 * Fallback (git < 2.31, no --path-format → abs_common_dir empty): the relative
 * --git-common-dir is relative to input_path (the -C dir), so join against it and
 * realpath-normalize the "..". Unix only — on Windows git emits an absolute
 * common-dir so this branch isn't reached in practice, and _fullpath there
 * reintroduces the msys divergence. */
static char *derive_canonical_root(const char *input_path, const char *worktree_root,
                                   const char *common_dir, const char *abs_common_dir) {
    char *root = NULL;
    if (abs_common_dir && abs_common_dir[0] && path_is_absolute(abs_common_dir)) {
        root = git_strdup(abs_common_dir);
        if (!root) {
            return NULL;
        }
    } else {
        const char *src = common_dir && common_dir[0] ? common_dir : worktree_root;
        if (!src) {
            return git_strdup("");
        }
#ifndef _WIN32
        root = path_is_absolute(src) ? git_strdup(src) : join_root_relative(input_path, src);
        if (!root) {
            return NULL;
        }
        {
            char resolved[4096];
            if (realpath(root, resolved) != NULL) {
                free(root);
                root = git_strdup(resolved);
                if (!root) {
                    return NULL;
                }
            }
        }
#else
        (void)input_path;
        root = path_is_absolute(src) ? git_strdup(src) : join_root_relative(worktree_root, src);
        if (!root) {
            return NULL;
        }
#endif
    }

    size_t len = strlen(root);
    while (len > 1 && (root[len - 1] == '/' || root[len - 1] == '\\')) {
        root[--len] = '\0';
    }

    if (len >= 5 && strcmp(root + len - 5, "/.git") == 0) {
        root[len - 5] = '\0';
    }
#ifdef _WIN32
    else if (len >= 5 && strcmp(root + len - 5, "\\.git") == 0) {
        root[len - 5] = '\0';
    }
#endif

    return root;
}

static char *slug_from_branch(const char *branch, bool detached) {
    const char *fallback = detached ? "detached" : "working-tree";
    const char *src = detached ? fallback : (branch && branch[0] ? branch : fallback);
    size_t len = strlen(src);
    char *slug = (char *)malloc(len + 1);
    if (!slug) {
        return NULL;
    }

    size_t j = 0;
    bool in_dash = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.') {
            if (j == 0 && c == '-') {
                in_dash = true;
                continue;
            }
            slug[j++] = (char)c;
            in_dash = false;
        } else if (j > 0 && !in_dash) {
            slug[j++] = '-';
            in_dash = true;
        }
    }
    while (j > 0 && slug[j - 1] == '-') {
        j--;
    }
    slug[j] = '\0';

    if (slug[0] == '\0') {
        free(slug);
        return git_strdup(fallback);
    }
    return slug;
}

void cbm_git_context_free(cbm_git_context_t *ctx) {
    if (!ctx) {
        return;
    }
    free(ctx->input_path);
    free(ctx->worktree_root);
    free(ctx->git_dir);
    free(ctx->git_common_dir);
    free(ctx->canonical_root);
    free(ctx->branch);
    free(ctx->branch_slug);
    free(ctx->head_sha);
    free(ctx->base_sha);
    memset(ctx, 0, sizeof(*ctx));
}

int cbm_git_snapshot_read(const char *path, cbm_git_snapshot_t *out) {
    if (!out) {
        return CBM_NOT_FOUND;
    }
    memset(out, 0, sizeof(*out));
    char head_buf[GIT_OUTPUT_MAX];
    int status = git_capture_into(path, "rev-parse --verify HEAD", head_buf, sizeof(head_buf));
    if (status != 0 || !head_buf[0]) {
        return status == 0 ? CBM_NOT_FOUND : status;
    }
    /* The same bounded status probe index_status uses: it spawns through
     * cbm_popen_git(), so an inherited GIT_DIR/GIT_WORK_TREE cannot point it
     * at another repository. Counts only, no samples. */
    cbm_worktree_status_t tree = {0};
    if (cbm_git_worktree_status(path, 0, &tree) != 0 || !tree.available) {
        cbm_git_worktree_status_free(&tree);
        return CBM_NOT_FOUND;
    }
    bool dirty = tree.tracked_count > 0 || tree.untracked_count > 0;
    cbm_git_worktree_status_free(&tree);
    out->head_sha = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, head_buf);
    if (!out->head_sha) {
        return CBM_NOT_FOUND;
    }
    out->available = true;
    out->dirty = dirty;
    return 0;
}

void cbm_git_snapshot_free(cbm_git_snapshot_t *snapshot) {
    if (!snapshot) {
        return;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, snapshot->head_sha);
    memset(snapshot, 0, sizeof(*snapshot));
}

static bool git_capture_fields(const char *path, const char *args, char fields[][GIT_OUTPUT_MAX],
                               int field_count) {
    char cmd[GIT_CMD_MAX];
    if (!git_capture_command(path, args, cmd)) {
        return false;
    }
    FILE *fp = cbm_popen_git(cmd);
    if (!fp) {
        return false;
    }

    int count = 0;
    while (count < field_count && fgets(fields[count], GIT_OUTPUT_MAX, fp)) {
        const size_t length = strlen(fields[count]);
        if (length == 0 || fields[count][length - SKIP_ONE] != '\n') {
            break;
        }
        trim_newlines(fields[count]);
        if (!fields[count][0]) {
            break;
        }
        count++;
    }
    bool extra = fgetc(fp) != EOF;
    bool read_error = ferror(fp) != 0;
    int rc = cbm_pclose(fp);
    return !read_error && rc == 0 && count == field_count && !extra;
}

static bool git_context_capture(const char *path, cbm_git_context_t *out, char **abs_common_dir) {
    static const char args[] = "rev-parse --git-dir --git-common-dir "
                               "--path-format=absolute --git-common-dir --verify HEAD";
    enum { GIT_DIR, COMMON_DIR, ABS_COMMON_DIR, HEAD, FIELD_COUNT };
    char fields[FIELD_COUNT][GIT_OUTPUT_MAX];
    /* An unborn HEAD or unsupported option can make the combined probe fail. */
    if (!git_capture_fields(path, args, fields, FIELD_COUNT) ||
        !path_is_absolute(fields[ABS_COMMON_DIR]) || !git_oid_text(fields[HEAD])) {
        return false;
    }

    out->git_dir = git_strdup(fields[GIT_DIR]);
    out->git_common_dir = git_strdup(fields[COMMON_DIR]);
    *abs_common_dir = git_strdup(fields[ABS_COMMON_DIR]);
    out->head_sha = git_strdup(fields[HEAD]);
    return true;
}

static void git_context_capture_separate(const char *path, cbm_git_context_t *out,
                                         char **abs_common_dir) {
    if (git_capture(path, "rev-parse --git-dir", &out->git_dir) != 0) {
        out->git_dir = git_strdup("");
    }
    if (git_capture(path, "rev-parse --git-common-dir", &out->git_common_dir) != 0) {
        out->git_common_dir = git_strdup("");
    }
    if (git_capture(path, "rev-parse --verify HEAD", &out->head_sha) != 0) {
        out->head_sha = git_strdup("");
    }
    (void)git_capture(path, "rev-parse --path-format=absolute --git-common-dir", abs_common_dir);
}

/* Git discovery can start at a .git file/directory or at a bare repository's HEAD.
 * Leave aliases and uncertain probes to Git. Recheck on each manifest snapshot. */
static bool git_anchors_absent(const char *path) {
    char dir[GIT_OUTPUT_MAX + sizeof("/.git")];
    if (!cbm_canonical_path(path, dir, GIT_OUTPUT_MAX)) {
        return false;
    }
#ifdef _WIN32
    char input[GIT_OUTPUT_MAX];
    size_t len = strlen(path);
    if (len >= sizeof(input)) {
        return false;
    }
    memcpy(input, path, len + SKIP_ONE);
    path = cbm_normalize_path_sep(input);
    cbm_normalize_path_sep(dir);
#endif
    char *start = worktree_path_start(dir);
    if (!start || strcmp(dir, path) != 0) {
        return false;
    }
    char *end = dir + strlen(dir);
    for (;;) {
        if (end[-SKIP_ONE] == '/') {
            end--;
        }
        cbm_path_info_t info;
        memcpy(end, "/.git", sizeof("/.git"));
        if (cbm_path_info_utf8(dir, &info) != CBM_PATH_INFO_ABSENT) {
            return false;
        }
        memcpy(end, "/HEAD", sizeof("/HEAD"));
        if (cbm_path_info_utf8(dir, &info) != CBM_PATH_INFO_ABSENT) {
            return false;
        }
        if (end <= start) {
            return true;
        }
        while (end > start && end[-SKIP_ONE] != '/') {
            end--;
        }
    }
}

/* In a main checkout's subdirectory Git can report /repo/.git and ../../.git. */
static bool git_dirs_differ(const cbm_git_context_t *ctx, const char *abs_common_dir) {
    if (!ctx->git_dir || !ctx->git_common_dir || !strcmp(ctx->git_dir, ctx->git_common_dir)) {
        return false;
    }
    if (path_is_absolute(ctx->git_dir) && path_is_absolute(abs_common_dir)) {
        return strcmp(ctx->git_dir, abs_common_dir) != 0;
    }
    char git_dir[GIT_OUTPUT_MAX];
    char common[GIT_OUTPUT_MAX];
    char left[GIT_OUTPUT_MAX];
    char right[GIT_OUTPUT_MAX];
    return !resolve_git_path(ctx->input_path, ctx->git_dir, git_dir, sizeof(git_dir)) ||
           !resolve_git_path(ctx->input_path, ctx->git_common_dir, common, sizeof(common)) ||
           !cbm_canonical_path(git_dir, left, sizeof(left)) ||
           !cbm_canonical_path(common, right, sizeof(right)) || strcmp(left, right) != 0;
}

#ifdef _WIN32
/* MSYS Git can report /c/... for a native checkout. Verify the live Git
 * registration before persisting a drive path that may later be reclaimed. */
static void git_native_worktree_root(cbm_git_context_t *ctx) {
    char *top = ctx->worktree_root;
    if (!ctx->is_worktree || top[0] != '/' || top[1] == '/' || !ctx->canonical_root) {
        return;
    }
    const char *drive = strncmp(top, "/cygdrive/", 10) == 0 ? top + 9 : top;
    char root[GIT_OUTPUT_MAX];
    if (drive[1] && drive[2] == '/' && cbm_canonical_path(ctx->input_path, root, sizeof(root)) &&
        normalize_worktree_path(root) && root[1] == ':' &&
        toupper((unsigned char)drive[1]) == root[0] && strcmp(drive + 2, root + 2) == 0 &&
        cbm_git_linked_worktree_belongs_to(root, ctx->canonical_root)) {
        memcpy(top, root, strlen(root) + 1);
    }
}
#endif

int cbm_git_context_resolve(const char *path, cbm_git_context_t *out) {
    if (!out) {
        return CBM_NOT_FOUND;
    }

    memset(out, 0, sizeof(*out));
    if (!path || !path[0]) {
        return CBM_NOT_FOUND;
    }

    out->input_path = git_strdup(path);
    if (!out->input_path) {
        return CBM_NOT_FOUND;
    }

    out->root_exists = cbm_is_dir(path);
    if (!out->root_exists || git_anchors_absent(path)) {
        return 0;
    }

    if (git_capture(path, "rev-parse --show-toplevel", &out->worktree_root) != 0) {
        return 0;
    }
    out->is_git = true;

    char *abs_common_dir = NULL;
    if (!git_context_capture(path, out, &abs_common_dir)) {
        git_context_capture_separate(path, out, &abs_common_dir);
    }

    if (git_capture(path, "symbolic-ref --quiet --short HEAD", &out->branch) != 0) {
        out->branch = git_strdup("DETACHED");
        out->is_detached = true;
    }

    out->is_worktree = git_dirs_differ(out, abs_common_dir);
    out->canonical_root =
        derive_canonical_root(path, out->worktree_root, out->git_common_dir, abs_common_dir);
    free(abs_common_dir);
#ifdef _WIN32
    git_native_worktree_root(out);
#endif
    out->branch_slug = slug_from_branch(out->branch, out->is_detached);
    if (git_capture(path, "merge-base HEAD @{upstream}", &out->base_sha) != 0) {
        out->base_sha = git_strdup("");
    }

    if (!out->git_dir || !out->git_common_dir || !out->head_sha || !out->branch ||
        !out->canonical_root || !out->branch_slug || !out->base_sha) {
        cbm_git_context_free(out);
        return CBM_NOT_FOUND;
    }

    return 0;
}

enum {
    GIT_BRANCH_CACHE_SIZE = 64,
    GIT_BRANCH_CACHE_MS = 60 * 1000,
    /* Packs of long-lived repositories commonly exceed 64 KiB. Bound
     * verification I/O separately from the fixed-size streaming buffer. */
    GIT_BRANCH_PACK_MAX_BYTES = 1024 * 1024,
};

typedef struct {
    uint8_t digest[CBM_SHA256_DIGEST_LEN];
    uint64_t valid_until;
} git_branch_verification_t;

/* Remember only Git's confirmation and the inputs that supported it. Each
 * request derives the expected branch from current metadata. The lock only
 * covers this bounded table, and contention can use the normal Git path. */
static git_branch_verification_t branch_verifications[GIT_BRANCH_CACHE_SIZE];
static unsigned next_branch_verification;
static atomic_flag branch_verification_lock = ATOMIC_FLAG_INIT;

static bool git_branch_is_verified(const uint8_t digest[CBM_SHA256_DIGEST_LEN]) {
    uint64_t now = cbm_now_ms();
    if (atomic_flag_test_and_set_explicit(&branch_verification_lock, memory_order_acquire)) {
        return false;
    }
    bool found = false;
    for (size_t i = 0; i < GIT_BRANCH_CACHE_SIZE; i++) {
        const git_branch_verification_t *entry = &branch_verifications[i];
        if (entry->valid_until > now && memcmp(entry->digest, digest, sizeof(entry->digest)) == 0) {
            found = true;
            break;
        }
    }
    atomic_flag_clear_explicit(&branch_verification_lock, memory_order_release);
    return found;
}

static void git_branch_remember_verification(const uint8_t digest[CBM_SHA256_DIGEST_LEN]) {
    uint64_t until = cbm_now_ms() + GIT_BRANCH_CACHE_MS;
    if (!atomic_flag_test_and_set_explicit(&branch_verification_lock, memory_order_acquire)) {
        git_branch_verification_t *entry = &branch_verifications[next_branch_verification];
        memcpy(entry->digest, digest, sizeof(entry->digest));
        entry->valid_until = until;
        next_branch_verification = (next_branch_verification + 1) % GIT_BRANCH_CACHE_SIZE;
        atomic_flag_clear_explicit(&branch_verification_lock, memory_order_release);
    }
}

#ifdef _WIN32
static bool git_branch_path_owned(const char *path, PSID user) {
    wchar_t *wide = cbm_path_to_wide_in(CBM_MEM_CLASS_OTHER, path);
    if (!wide) {
        return false;
    }
    PSID owner = NULL;
    PSECURITY_DESCRIPTOR descriptor = NULL;
    DWORD status = GetNamedSecurityInfoW(wide, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
                                         NULL, NULL, NULL, &descriptor);
    bool matches = status == ERROR_SUCCESS && owner && EqualSid(user, owner);
    LocalFree(descriptor);
    cbm_free(CBM_MEM_CLASS_OTHER, wide);
    return matches;
}

static bool git_branch_paths_owned(const char *path, const char *gitfile, const char *git_dir,
                                   const char *common_dir) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    union {
        TOKEN_USER user;
        BYTE storage[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } info;
    DWORD needed = 0;
    bool got_user = GetTokenInformation(token, TokenUser, &info, sizeof(info), &needed) != 0;
    CloseHandle(token);
    return got_user && git_branch_path_owned(path, info.user.User.Sid) &&
           git_branch_path_owned(gitfile, info.user.User.Sid) &&
           (strcmp(gitfile, git_dir) == 0 || git_branch_path_owned(git_dir, info.user.User.Sid)) &&
           (strcmp(git_dir, common_dir) == 0 ||
            git_branch_path_owned(common_dir, info.user.User.Sid));
}
#else
static bool git_branch_path_owned(const char *path) {
    struct stat status;
    return lstat(path, &status) == 0 && !S_ISLNK(status.st_mode) && status.st_uid == geteuid();
}

static bool git_branch_paths_owned(const char *path, const char *gitfile, const char *git_dir,
                                   const char *common_dir) {
    return git_branch_path_owned(path) && git_branch_path_owned(gitfile) &&
           (strcmp(gitfile, git_dir) == 0 || git_branch_path_owned(git_dir)) &&
           (strcmp(git_dir, common_dir) == 0 || git_branch_path_owned(common_dir));
}
#endif

/* Loose refs that could make refs/heads/<branch> ambiguous when shortened. */
static const char *const branch_alias_formats[] = {
    "%s", "refs/%s", "refs/tags/%s", "refs/remotes/%s", "refs/remotes/%s/HEAD",
};

static bool git_direct_branch_name(const char *ref) {
    if (!*ref || strstr(ref, "..") || strstr(ref, "@{") || strpbrk(ref, " ~^:?*[\\") ||
        ref[strlen(ref) - 1] == '.') {
        return false;
    }
    for (const char *component = ref;;) {
        const char *slash = strchr(component, '/');
        size_t len = slash ? (size_t)(slash - component) : strlen(component);
        if (len == 0 || *component == '.' ||
            (len >= sizeof(".lock") - 1 &&
             memcmp(component + len - (sizeof(".lock") - 1), ".lock", sizeof(".lock") - 1) == 0)) {
            return false;
        }
#ifdef _WIN32
        if (cbm_path_windows_component((const unsigned char *)component, len) !=
            CBM_PATH_SYNTAX_OK) {
            return false;
        }
#endif
        for (size_t i = 0; i < len; i++) {
            if ((unsigned char)component[i] < ' ' || component[i] == 127) {
                return false;
            }
        }
        if (!slash) {
            return true;
        }
        component = slash + 1;
    }
}

static bool git_branch_loose_ref_supported(const char *dir, const char *ref, bool selected) {
    char file[GIT_OUTPUT_MAX];
    int n = snprintf(file, sizeof(file), "%s/%s", dir, ref);
    if (n <= 0 || (size_t)n >= sizeof(file)) {
        return false;
    }
    cbm_path_info_t info;
    int status = cbm_path_info_utf8(file, &info);
    if (status == CBM_PATH_INFO_ABSENT) {
        return true;
    }
    if (status != CBM_PATH_INFO_OK || info.is_symlink) {
        return false;
    }
    if (!selected) {
        return info.is_directory;
    }
    char oid[CBM_SZ_128];
    return info.is_regular && read_git_metadata_file(open_git_metadata(file), oid, sizeof(oid)) &&
           git_oid_text(oid);
}

static bool git_branch_read_input(const char *dir, const char *name, char *buf, size_t size,
                                  cbm_sha256_ctx *digest) {
    char path[GIT_OUTPUT_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return false;
    }
    cbm_path_info_t info;
    int status = cbm_path_info_utf8(path, &info);
    size_t len = 0;
    if (status != CBM_PATH_INFO_ABSENT) {
        if (status != CBM_PATH_INFO_OK || !info.is_regular || info.size < 0 ||
            (uint64_t)info.size >= size) {
            return false;
        }
        FILE *file = open_git_metadata(path);
        if (!file) {
            return false;
        }
        len = fread(buf, 1, size, file);
        bool ok = len < size && !ferror(file) && !memchr(buf, '\0', len);
        fclose(file);
        if (!ok) {
            return false;
        }
    }
    buf[len] = '\0';
    cbm_sha256_update(digest, &status, sizeof(status));
    cbm_sha256_update(digest, buf, len + 1);
    return true;
}

/* Git decides how packed aliases affect symbolic-ref. Bind its verification
 * to every byte of the pack rather than implementing a second ref parser. */
static bool git_branch_hash_pack(const char *dir, cbm_sha256_ctx *digest) {
    char path[GIT_OUTPUT_MAX];
    int n = snprintf(path, sizeof(path), "%s/packed-refs", dir);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return false;
    }
    cbm_path_info_t info;
    int status = cbm_path_info_utf8(path, &info);
    cbm_sha256_update(digest, &status, sizeof(status));
    if (status == CBM_PATH_INFO_ABSENT) {
        return true;
    }
    if (status != CBM_PATH_INFO_OK || !info.is_regular || info.size < 0 ||
        info.size > GIT_BRANCH_PACK_MAX_BYTES) {
        return false;
    }
    FILE *file = open_git_metadata(path);
    if (!file) {
        return false;
    }
    char chunk[CBM_SZ_4K];
    size_t bytes = 0;
    size_t length;
    while (bytes <= GIT_BRANCH_PACK_MAX_BYTES &&
           (length = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        bytes += length;
        cbm_sha256_update(digest, chunk, length);
    }
    bool ok = !ferror(file) && bytes == (size_t)info.size;
    fclose(file);
    return ok;
}

static bool git_branch_snapshot(const char *path, char branch[CBM_GIT_BRANCH_MAX],
                                uint8_t digest[CBM_SHA256_DIGEST_LEN]) {
    /* Explicit config files can be replaced independently of the checkout.
     * Let Git interpret those paths and any include directives each time. */
    if (getenv("GIT_CONFIG_GLOBAL") || getenv("GIT_CONFIG_SYSTEM")) {
        return false;
    }
#ifdef _WIN32
    if (cbm_path_windows_absolute(path, strlen(path)) != CBM_PATH_SYNTAX_OK)
        return false;
#endif
    char gitfile[GIT_OUTPUT_MAX];
    int n = snprintf(gitfile, sizeof(gitfile), "%s/.git", path);
    char git_dir[GIT_OUTPUT_MAX], common[GIT_OUTPUT_MAX], head[GIT_OUTPUT_MAX];
    if (n <= 0 || (size_t)n >= sizeof(gitfile) || !path_is_absolute(path) ||
        getenv("GIT_TEST_ASSUME_DIFFERENT_OWNER") || !real_directory(path) ||
        !git_project_dirs_with_head(path, git_dir, common, sizeof(git_dir), head) ||
        !real_directory(git_dir) || (strcmp(git_dir, common) && !real_directory(common)) ||
        !git_branch_paths_owned(path, gitfile, git_dir, common)) {
        return false;
    }

    cbm_sha256_ctx inputs;
    cbm_sha256_init(&inputs);
    cbm_sha256_update(&inputs, path, strlen(path) + 1);
    cbm_sha256_update(&inputs, git_dir, strlen(git_dir) + 1);
    cbm_sha256_update(&inputs, common, strlen(common) + 1);
    cbm_sha256_update(&inputs, head, strlen(head) + 1);

    /* A repository can pull discovery behavior from other config files.
     * Reftable resolution also requires Git. Restrict hot reuse to bounded,
     * self-contained local config and ordinary files/packed-refs. */
    char metadata[GIT_OUTPUT_MAX];
    if (!git_branch_read_input(common, "config", metadata, sizeof(metadata), &inputs) ||
        cbm_strcasestr(metadata, "include") || cbm_strcasestr(metadata, "reftable") ||
        !git_branch_read_input(git_dir, "config.worktree", metadata, sizeof(metadata), &inputs) ||
        cbm_strcasestr(metadata, "include") || cbm_strcasestr(metadata, "reftable")) {
        return false;
    }

    static const char symref[] = "ref: refs/heads/";
    if (git_oid_text(head)) {
        memcpy(branch, "DETACHED", sizeof("DETACHED"));
    } else if (strncmp(head, symref, sizeof(symref) - 1) == 0 &&
               git_direct_branch_name(head + sizeof(symref) - 1)) {
        const char *short_name = head + sizeof(symref) - 1;
        const char *full_ref = head + sizeof("ref: ") - 1;
        bool shared = strcmp(git_dir, common) != 0;
        if (!git_branch_loose_ref_supported(common, full_ref, true) ||
            (shared && !git_branch_loose_ref_supported(git_dir, full_ref, true)) ||
            !git_branch_hash_pack(common, &inputs)) {
            return false;
        }
        for (size_t i = 0; i < sizeof(branch_alias_formats) / sizeof(branch_alias_formats[0]);
             i++) {
            char alias[GIT_OUTPUT_MAX];
            n = snprintf(alias, sizeof(alias), branch_alias_formats[i], short_name);
            if (n <= 0 || (size_t)n >= sizeof(alias) ||
                !git_branch_loose_ref_supported(common, alias, false) ||
                (shared && !git_branch_loose_ref_supported(git_dir, alias, false))) {
                return false;
            }
        }
        memcpy(branch, short_name, strlen(short_name) + 1);
    } else {
        return false;
    }
    cbm_sha256_final(&inputs, digest);
    return true;
}

/* Only accept a strict abbreviation matching a direct branch read from HEAD.
 * Aliases and unborn branches still need symbolic-ref's shortening rules. */
static bool git_branch_confirm(const char *path, const char *expected) {
    enum { TOPLEVEL, ABBREV, FIELD_COUNT };
    char fields[FIELD_COUNT][GIT_OUTPUT_MAX];
    return strcmp(expected, "DETACHED") != 0 && strcmp(expected, "HEAD") != 0 &&
           git_capture_fields(path, "rev-parse --show-toplevel --abbrev-ref=strict --verify HEAD",
                              fields, FIELD_COUNT) &&
           path_is_absolute(fields[TOPLEVEL]) && strcmp(fields[ABBREV], expected) == 0;
}

int cbm_git_branch_resolve(const char *path, bool *is_git, char *branch, size_t branch_size) {
    if (!is_git || !branch || branch_size == 0) {
        return CBM_NOT_FOUND;
    }
    *is_git = false;
    branch[0] = '\0';
    if (!path || !path[0]) {
        return CBM_NOT_FOUND;
    }
    if (!cbm_is_dir(path) || !git_validate_repo_path(path)) {
        return 0;
    }
    char expected[CBM_GIT_BRANCH_MAX];
    uint8_t digest[CBM_SHA256_DIGEST_LEN];
    bool cacheable = git_branch_snapshot(path, expected, digest);
    if (!cacheable && git_anchors_absent(path)) {
        return 0;
    }
    bool verified = cacheable && git_branch_is_verified(digest);
    if (verified || (cacheable && git_branch_confirm(path, expected))) {
        (void)snprintf(branch, branch_size, "%s", expected);
    } else {
        char worktree_root[GIT_OUTPUT_MAX];
        if (git_capture_into(path, "rev-parse --show-toplevel", worktree_root,
                             sizeof(worktree_root)) != 0) {
            return 0;
        }
        if (git_capture_into(path, "symbolic-ref --quiet --short HEAD", branch, branch_size) != 0) {
            (void)snprintf(branch, branch_size, "%s", "DETACHED");
        }
    }
    *is_git = true;
    if (cacheable && !verified && strcmp(expected, branch) == 0) {
        uint8_t after[CBM_SHA256_DIGEST_LEN];
        if (git_branch_snapshot(path, expected, after) &&
            memcmp(digest, after, sizeof(digest)) == 0) {
            git_branch_remember_verification(digest);
        }
    }
    return 0;
}

char *cbm_git_context_branch_qn(const char *project_name, const cbm_git_context_t *ctx) {
    const char *project = project_name && project_name[0] ? project_name : "project";
    const char *slug = "working-tree";
    if (ctx) {
        if (ctx->is_detached) {
            slug = "detached";
        } else if (ctx->is_git && ctx->branch_slug && ctx->branch_slug[0]) {
            slug = ctx->branch_slug;
        }
    }

    int n = snprintf(NULL, 0, "%s.__branch__.%s", project, slug);
    if (n < 0) {
        return NULL;
    }
    char *out = (char *)malloc((size_t)n + 1);
    if (!out) {
        return NULL;
    }
    snprintf(out, (size_t)n + 1, "%s.__branch__.%s", project, slug);
    return out;
}

static bool append_fmt_checked(char *buf, int buf_size, int *off, const char *fmt, ...) {
    if (!buf || !off || buf_size <= 0 || *off < 0 || *off >= buf_size) {
        return false;
    }

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, (size_t)(buf_size - *off), fmt, ap);
    va_end(ap);
    if (n < 0 || n >= buf_size - *off) {
        buf[buf_size - 1] = '\0';
        return false;
    }
    *off += n;
    return true;
}

static int json_escaped_len(const char *src) {
    if (!src) {
        return 0;
    }
    int len = 0;
    for (int i = 0; src[i]; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\' || c == '\n' || c == '\r' || c == '\t') {
            len += 2;
        } else if (c < 0x20) {
            len += 6; /* \u00XX */
        } else {
            len++;
        }
    }
    return len;
}

static bool json_append_bool(char *buf, int buf_size, int *off, const char *name, bool value,
                             bool comma) {
    return append_fmt_checked(buf, buf_size, off, "\"%s\":%s%s", name, value ? "true" : "false",
                              comma ? "," : "");
}

static bool json_append_string(char *buf, int buf_size, int *off, const char *name,
                               const char *value, bool comma) {
    int needed = json_escaped_len(value ? value : "");
    char *escaped = malloc((size_t)needed + 1);
    if (!escaped) {
        return false;
    }
    int actual = cbm_json_escape(escaped, needed + 1, value ? value : "");
    bool ok = actual == needed && append_fmt_checked(buf, buf_size, off, "\"%s\":\"%s\"%s", name,
                                                     escaped, comma ? "," : "");
    free(escaped);
    return ok;
}

int cbm_git_context_props_json(const cbm_git_context_t *ctx, char *buf, int buf_size) {
    if (!ctx || !buf || buf_size <= 0) {
        return 0;
    }

    int off = 0;
    bool ok =
        append_fmt_checked(buf, buf_size, &off, "{") &&
        json_append_bool(buf, buf_size, &off, "is_git", ctx->is_git, true) &&
        json_append_bool(buf, buf_size, &off, "is_worktree", ctx->is_worktree, true) &&
        json_append_bool(buf, buf_size, &off, "is_detached", ctx->is_detached, true) &&
        json_append_bool(buf, buf_size, &off, "root_exists", ctx->root_exists, true) &&
        json_append_string(buf, buf_size, &off, "canonical_root", ctx->canonical_root, true) &&
        json_append_string(buf, buf_size, &off, "worktree_root", ctx->worktree_root, true) &&
        json_append_string(buf, buf_size, &off, "git_common_dir", ctx->git_common_dir, true) &&
        json_append_string(buf, buf_size, &off, "branch", ctx->branch, true) &&
        json_append_string(buf, buf_size, &off, "head_sha", ctx->head_sha, true) &&
        json_append_string(buf, buf_size, &off, "base_sha", ctx->base_sha, false) &&
        append_fmt_checked(buf, buf_size, &off, "}");
    if (!ok) {
        buf[0] = '\0';
        return 0;
    }
    return off;
}

/* ── Bounded worktree status ──────────────────────────────────────────────
 * git status --porcelain=v1 -z --untracked-files=all is parsed record by
 * record, NUL-delimited, over a bounded chunk buffer. The full stream is
 * counted but only max_samples paths per class (tracked / untracked) are
 * ever retained, so a huge dirty tree cannot grow memory. Rename/copy
 * records carry a second NUL-terminated path (the source); it is consumed
 * without being counted so one rename counts once. */

typedef struct {
    cbm_worktree_status_t *out;
    int max_samples;
    bool expecting_source; /* next field is the source path of an R/C record */
    bool parse_ok;
    char partial[STATUS_FIELD_MAX];
    size_t partial_len;
} status_parser_t;

/* porcelain-v1 status columns (X/Y): documented codes plus the lowercase
 * submodule variants and type-change 'T'. Anything else is not a record
 * header, so a malformed stream fails closed instead of being misread. */
static bool status_code_ok(char c) {
    switch (c) {
    case ' ':
    case 'M':
    case 'A':
    case 'D':
    case 'R':
    case 'C':
    case 'U':
    case '?':
    case '!':
    case 'T':
    case 'm':
    case 'a':
    case 'd':
    case 'r':
    case 'c':
    case 'u':
    case 't':
        return true;
    default:
        return false;
    }
}

/* Retain one bounded sample; the running total always advances so the caller
 * sees the true stream count even when samples are capped or OOM. */
static void status_add_sample(int *total, char ***samples, int *sample_count, bool *truncated,
                              int max_samples, const char *path, size_t path_len) {
    (*total)++;
    if (*sample_count >= max_samples) {
        *truncated = true;
        return;
    }
    char *copy = (char *)cbm_alloc(CBM_MEM_CLASS_OTHER, path_len + 1);
    if (!copy) {
        *truncated = true;
        return;
    }
    memcpy(copy, path, path_len);
    copy[path_len] = '\0';
    char **grown = (char **)cbm_realloc(CBM_MEM_CLASS_OTHER, *samples,
                                        (size_t)(*sample_count + 1) * sizeof(char *));
    if (!grown) {
        cbm_free(CBM_MEM_CLASS_OTHER, copy);
        *truncated = true;
        return;
    }
    *samples = grown;
    (*samples)[*sample_count] = copy;
    (*sample_count)++;
}

/* Parse one complete NUL-delimited field. Returns false on malformed input,
 * which fails the whole snapshot closed. */
static bool status_parse_record(cbm_worktree_status_t *out, status_parser_t *parser,
                                const char *field, size_t field_len) {
    if (parser->expecting_source) {
        parser->expecting_source = false;
        return true; /* second path of a rename/copy record — not counted */
    }
    if (field_len < STATUS_HEADER_LEN || field[2] != ' ' || !status_code_ok(field[0]) ||
        !status_code_ok(field[1])) {
        return false;
    }
    const char *path = field + STATUS_HEADER_LEN;
    size_t path_len = field_len - STATUS_HEADER_LEN;
    if (field[0] == '?' && field[1] == '?') {
        status_add_sample(&out->untracked_count, &out->untracked_paths,
                          &out->untracked_sample_count, &out->untracked_truncated,
                          parser->max_samples, path, path_len);
        return true;
    }
    if (field[0] == 'R' || field[0] == 'C' || field[1] == 'R' || field[1] == 'C') {
        parser->expecting_source = true;
    }
    status_add_sample(&out->tracked_count, &out->tracked_paths, &out->tracked_sample_count,
                      &out->tracked_truncated, parser->max_samples, path, path_len);
    return true;
}

/* Feed a chunk of the NUL-delimited stream through the bounded record parser. */
static void status_feed(status_parser_t *parser, const char *data, size_t data_len) {
    size_t i = 0;
    while (i < data_len) {
        if (parser->partial_len >= STATUS_FIELD_MAX) {
            parser->parse_ok = false; /* field exceeded the bound: malformed */
            return;
        }
        size_t j = i;
        while (j < data_len && data[j] != '\0' &&
               parser->partial_len + (j - i) < STATUS_FIELD_MAX) {
            j++;
        }
        size_t take = j - i;
        memcpy(parser->partial + parser->partial_len, data + i, take);
        parser->partial_len += take;
        i += take;
        if (i < data_len && data[i] == '\0') {
            if (!status_parse_record(parser->out, parser, parser->partial, parser->partial_len)) {
                parser->parse_ok = false;
                return;
            }
            parser->partial_len = 0;
            i++; /* consume the record terminator */
        } else if (i >= data_len) {
            return; /* chunk exhausted mid-record */
        }
    }
}

int cbm_git_worktree_status(const char *validated_root, int max_samples,
                            cbm_worktree_status_t *out) {
    if (!out) {
        return CBM_NOT_FOUND;
    }
    memset(out, 0, sizeof(*out));
    if (!validated_root || !validated_root[0] || max_samples < 0) {
        return CBM_NOT_FOUND;
    }
    if (!git_validate_repo_path(validated_root)) {
        return CBM_NOT_FOUND;
    }

    char cmd[GIT_CMD_MAX];
#ifdef _WIN32
    const char *null_dev = "NUL";
#else
    const char *null_dev = "/dev/null";
#endif
    /* --no-optional-locks: a status probe is a read. Plain `git status`
     * refreshes stale stat data and writes the index back whenever it can
     * take .git/index.lock, so a user's own git command running at that
     * moment fails on our lock. The refresh still happens in memory, so the
     * answer is the same; only the write-back is skipped. */
    int n = snprintf(
        cmd, sizeof(cmd),
        "git --no-optional-locks -C \"%s\" status --porcelain=v1 -z --untracked-files=all 2>%s",
        validated_root, null_dev);
    if (n < 0 || n >= (int)sizeof(cmd)) {
        return CBM_NOT_FOUND;
    }

    /* An inherited GIT_DIR/GIT_WORK_TREE (a git hook, an editor) overrides
     * `git -C`, which would report another repository's worktree here. */
    FILE *fp = cbm_popen_git(cmd);
    if (!fp) {
        return 0; /* out is zeroed: available=false */
    }

    status_parser_t parser;
    memset(&parser, 0, sizeof(parser));
    parser.out = out;
    parser.max_samples = max_samples;
    parser.parse_ok = true;

    char chunk[STATUS_CHUNK_MAX];
    size_t got;
    bool io_error = false;
    while (parser.parse_ok && (got = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
        status_feed(&parser, chunk, got);
    }
    if (ferror(fp)) {
        io_error = true;
    }
    int rc = cbm_pclose(fp);

    if (rc != 0 || !parser.parse_ok || io_error || parser.partial_len > 0) {
        /* Fail closed: any deviation from a clean, complete status stream is a
         * machine-readable "unavailable", never a clean worktree. */
        cbm_git_worktree_status_free(out);
        return 0;
    }

    out->available = true;
    return 0;
}

void cbm_git_worktree_status_free(cbm_worktree_status_t *st) {
    if (!st) {
        return;
    }
    for (int i = 0; i < st->tracked_sample_count; i++) {
        cbm_free(CBM_MEM_CLASS_OTHER, st->tracked_paths[i]);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, st->tracked_paths);
    for (int i = 0; i < st->untracked_sample_count; i++) {
        cbm_free(CBM_MEM_CLASS_OTHER, st->untracked_paths[i]);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, st->untracked_paths);
    memset(st, 0, sizeof(*st));
}
