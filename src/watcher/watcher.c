/*
 * watcher.c — Git-based file change watcher.
 *
 * The daemon checks Git project roots for HEAD and worktree changes.
 * Its non-Git watches discover independent Git projects for registration.
 *
 * Per-project state tracks:
 *   - Last git HEAD object ID and branch (detects commits, checkout, pull)
 *   - Dirty-state signature (#937): porcelain entries and file change stamps,
 *     so a persistently dirty tree reindexes once per distinct state instead
 *     of on every poll (write amplification)
 *   - Last poll time + adaptive interval
 *   - Whether the project is a git repo
 *
 * Baselines are committed only after a successful reindex; busy-skips and
 * failed runs leave them untouched so the change is retried, never lost.
 *
 * Adaptive interval: 5s base + 1s per 500 files, capped at 60s.
 * Matches the Go watcher's `pollInterval()` logic.
 */
#include <stdint.h>
#include "watcher/watcher.h"
#include "store/store.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/limits.h"
#include "foundation/mem_core.h"
#include "foundation/hash_table.h"
#include "foundation/compat.h"
#include "foundation/compat_thread.h"
#include "foundation/compat_fs.h"
#include "foundation/platform.h"
#include "foundation/sha256.h"
#include "foundation/str_util.h"
#include "foundation/subprocess.h"
#include "discover/discover.h"
#include "discover/discover_policy_internal.h"
#include "discover/control_files.h"
#include "discover/gitignore_checked.h"
#include "git/git_context.h"
#include "pipeline/artifact.h" /* CBM_ARTIFACT_DIR: the indexer's own output directory */
#ifdef _WIN32
#include "foundation/win_utf8.h"
#include <io.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <errno.h>
#include <limits.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdatomic.h>
#include <sys/stat.h>

/* ── Per-project state ──────────────────────────────────────────── */

#ifdef _WIN32
typedef struct {
    HANDLE directory;
    PTP_WAIT completion;
    OVERLAPPED request;
    DWORD buffer[CBM_SZ_4K / sizeof(DWORD)];
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    bool delay_cancel;
#endif
} watcher_directory_t;

typedef struct {
    watcher_directory_t *directories[3]; /* worktree, external gitdir, external commondir */
    int count;
} watcher_windows_t;
#endif

typedef struct project_state {
    char *project_name;
    char *root_path;
    /* Unique nonzero registration generation assigned under projects_lock.
     * Identical re-watches preserve it; unwatch or replacement retires it. */
    uint64_t generation;
    /* poll_once snapshots retain state pointers after projects_lock is
     * released. Unwatch/replacement tombstones a removed state so a later
     * snapshot entry cannot admit new indexing work and an in-flight callback
     * has its completion rejected. */
    atomic_bool registered;
    struct project_state *next_pending_free; /* protected by projects_lock */
    /* Lifecycle flags serialized by watcher->projects_lock:
     *   in_poll: currently held by a poll_once snapshot (prevents concurrent
     *     polling of the same state and blocks premature pending_free drain).
     *   in_callback: currently executing index_fn on this state.
     *   sync_requested_seq / sync_completed_seq: when a replacement overlaps
     *     an in-flight callback (or a retired callback finishes after the
     *     replacement is installed), sync_requested_seq advances so the
     *     replacement synchronizes even if its working tree is clean. */
    bool in_poll;
    bool in_callback;
    bool poll_requested; /* Claimed at snapshot time, never cleared by a finishing poll. */
    bool completion_ready;
    int64_t index_finished_ns; /* Async completion, guarded by projects_lock. */
    int64_t index_started_ns;  /* First admission, retained across pending callbacks. */
    uint64_t sync_requested_seq;
    uint64_t sync_completed_seq;
    /* Published only while one supervised Git command is active. Access is
     * serialized by watcher->projects_lock; cancellation itself is atomic. */
    cbm_subprocess_t *active_git;
    /* Room for Git's 64-hex SHA-256 object ID plus newline/NUL while reading. */
    char last_head[CBM_SZ_128]; /* git HEAD hash (committed baseline) */
    uint64_t last_branch_sig;
    uint64_t last_remote_sig;    /* 0 means the ref sample was unavailable. */
    bool is_git;                 /* false → discover child Git repositories */
    bool use_legacy_git_status;  /* combined status unsupported or too large */
    bool tree_poll;              /* non-git root polled by tree signature (#1948) */
    bool baseline_done;          /* true after first poll */
    atomic_bool refresh_pending; /* 启动恢复要求的一次强制刷新 */
    bool index_pending;          /* async callback owns the staged observations */
    bool index_refresh;          /* refresh request claimed by that invocation */
    uint64_t index_sync_target;  /* requests covered by the staged sample */
    int missing_root_count;      /* consecutive polls where root was missing (ENOENT/ENOTDIR) */
    uint64_t first_missing_ms;   /* cbm_now_ms() of the streak's first miss (0 = no streak) */
    int last_root_stat_errno;
    int file_count;                   /* approximate, for interval calc */
    int interval_ms;                  /* adaptive poll interval */
    atomic_int_fast64_t next_poll_ns; /* 单调时钟的下次轮询时间（纳秒） */
#ifdef _WIN32
    watcher_windows_t *notifications; /* owned by the poll thread */
    int64_t check_events_after_ns;    /* Zero while indexing, backing off or awaiting a retry. */
    int64_t next_git_reconcile_ns;
    bool have_git_sample; /* the last completed and stable probe used these handles */
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    unsigned git_samples;
#endif
#endif
    /* Dirty-state signature (#937): a persistently dirty worktree must
     * reindex once per DISTINCT dirty state, not on every poll. Baselines
     * are committed only after a SUCCESSFUL reindex (busy-skips and failed
     * runs retry); check_changes stages its observations in the pending_*
     * fields. 0 = clean tree. */
    uint64_t last_dirty_sig;    /* committed dirty-state signature */
    uint64_t pending_dirty_sig; /* observed at check time */
    /* Per-checkout observations. Only last_dirty_sig acknowledges an index. */
    struct watcher_submodule *modules;
    size_t module_start;
    /* Git can miss same-size writes with a restored mtime. Retain the
     * NUL-separated file count input for checking OS change stamps. */
    char *tracked_paths;
    uint64_t tracked_key;
    uint64_t checkout_sig;
    bool tracked_recursive;
    bool sparse_paths;
    bool sparse_leaves;
    uint64_t sparse_dirs;
    bool oversized_stage;
    CBMHashTable *coarse_files;
    struct watcher_coarse_file *coarse_tail;
    size_t coarse_budget; /* Shared by all checkouts of one registered project. */
    int next_content_root;
    uint64_t coarse_poll;
    uint64_t coarse_index_epoch;
    uint64_t coarse_index_stamp;
    bool coarse_changed;
    bool coarse_allow_prune;
    /* Tracked files, or the discovery walk for non-Git trees (#1948).
     * 0 means unknown. Only successful indexing commits a pending sample. */
    uint64_t last_tree_sig;
    uint64_t pending_tree_sig;
    char pending_head[CBM_SZ_128]; /* HEAD observed at check time */
    uint64_t pending_branch_sig;
    uint64_t pending_remote_sig;
    /* Consecutive hard index failures (index_fn < 0). A hard error is
     * usually persistent — a poisoned coordination endpoint, an unreadable
     * DB — so retrying it at the plain poll interval re-forks a worker that
     * fails identically, for as long as the daemon lives. #937 deliberately
     * leaves the baseline uncommitted so the change is never lost; this
     * decays the retry cadence so "never lost" does not also mean "retried
     * forever". Reset to 0 by any successful reindex. */
    atomic_int index_failures;
    bool index_retry_logged; /* 同一轮忙碌重试只记录一次，成功后复位。 */
    /* Repository-relative prefix for porcelain paths and the hop back to .gitmodules. */
    char repo_prefix[CBM_SZ_4K];
    char repo_cdup[CBM_SZ_4K];
    /* 子仓库探测复用外层项目的取消/进程槽；独立 watcher 由发现回调登记。 */
    struct project_state *owner;
    struct project_state **repositories;
    int repository_count;
    int next_registration;
    size_t worktree_relative_offset; /* child root prefix length, including the slash */
    int verified_worktree_count;     /* entries verified by the most recent discovery */
    bool worktree_discovery_incomplete;
    bool repositories_discovered;
    bool repositories_changed;
    bool independent_watch_pending;
    bool independent_watch_retry_logged;
    bool pending_valid;
    int64_t next_discovery_ns;
    atomic_bool rediscover;
    /* Published status for cbm_watcher_project_info (#2167). The poll path
     * writes these while index_status reads them from a session thread, so
     * they are atomics: the diagnostic read is never a data race. */
    atomic_int status_strategy;         /* cbm_watcher_strategy_t */
    atomic_int status_interval_ms;      /* mirrors interval_ms */
    _Atomic int64_t status_last_scan_s; /* wall-clock seconds; 0 = none yet */
} project_state_t;

/* ── Watcher struct ─────────────────────────────────────────────── */

struct cbm_watcher {
    cbm_store_t *store;
    cbm_index_fn index_fn;
    void *user_data;
    CBMHashTable *projects; /* name → project_state_t* */
    cbm_mutex_t projects_lock;
    /* Serializes callback replacement with the entire destructive prune
     * transaction so a borrowed daemon context cannot be freed mid-callback. */
    cbm_mutex_t coordination_lock;
    cbm_watcher_project_mutation_begin_fn mutation_begin;
    cbm_watcher_project_mutation_end_fn mutation_end;
    cbm_watcher_project_pruned_fn project_pruned;
    void *mutation_context;
    cbm_watcher_repository_discovered_fn repository_discovered;
    void *repository_context;
    atomic_int stopped;
    atomic_bool running;
    bool require_git_roots;
    /* Opt-in for embedders (#1948): poll non-Git files by tree signature. */
    atomic_bool poll_non_git;
    /* Removed states stay alive until the current poll snapshot is finished. */
    project_state_t *pending_free;
    /* Monotonic registration generation counter (protected by projects_lock). */
    uint64_t next_generation;
};

/* Thread-local identity of the active index_fn invocation on this thread so
 * cbm_watcher_registration_is_current() can reject ABA re-registrations. */
typedef struct {
    cbm_watcher_t *watcher;
    project_state_t *state;
    uint64_t generation;
} active_callback_t;

static CBM_TLS active_callback_t g_active_callback = {0};

/* ── Constants ─────────────────────────────────────────────────── */

/* Time unit conversions */
#define NS_PER_SEC 1000000000LL
#define US_PER_MS 1000000LL

/* Adaptive poll interval parameters (ms) */
#define POLL_BASE_MS 5000
#define POLL_FILE_STEP 500 /* add 1s per this many files */
#define POLL_MAX_MS 60000
#define GIT_NOTIFICATION_CHECK_MS 60000
#define REPOSITORY_DISCOVERY_MS 60000
#define REPOSITORY_DISCOVERY_BUDGET_MS 5000
#define REPOSITORY_DISCOVERY_LIMIT 1024

/* Hard index-failure backoff. Doubling per consecutive failure, capped, so a
 * persistently failing project costs ~12 attempts/hour instead of ~480 while
 * still recovering on its own within the ceiling once the cause clears. The
 * shift cap keeps the intermediate value well inside int64 for any interval. */
#define INDEX_FAIL_SHIFT_MAX 6
#define INDEX_FAIL_CEILING_MS 300000 /* 5 min */
/* Log a distinct line once the failures are clearly not transient, so the
 * daemon log names the stuck project instead of only repeating the warning. */
#define INDEX_FAIL_SUSTAINED 10

/* Success cooldown (#2835): after a successful re-index the next poll waits
 * INDEX_COOLDOWN_FACTOR x the index's own duration, counted from when the
 * index finished, so short rebuilds spend at most ~1/(K+1) of wall time
 * indexing one project. Sub-second indexes stay at the plain cadence. The
 * cooldown is capped at INDEX_FAIL_CEILING_MS (5 min) so that, under
 * continuous writes, a project never falls more than one rebuild plus five
 * minutes behind. */
#define INDEX_COOLDOWN_FACTOR 3

/* The watcher only unregisters. The daemon verifies worktree ownership separately. */
#define MISSING_ROOT_UNWATCH_AFTER 3
#define PRUNE_GRACE_DEFAULT_S 600 /* 10 min; override: CBM_WATCHER_PRUNE_GRACE_S */

/* Also bounds the delay before noticing async completion and local writes. */
#define SLEEP_CHUNK_MS 500

/* Git is external and repository-controlled configuration may activate slow
 * helpers (for example fsmonitor). Every invocation therefore has both a hard
 * wall-clock deadline and a finite capture budget. */
#define WATCHER_GIT_DEADLINE_MS 30000
#define WATCHER_GIT_OUTPUT_MAX ((size_t)CBM_SZ_64 * CBM_SZ_1K * CBM_SZ_1K)
enum {
    WATCHER_SHA1_HEX = 40,
    WATCHER_SHA256_HEX = 64,
    WATCHER_STATUS_PATH_OFFSET = 3,
    WATCHER_V2_SUB_OFFSET = 5,
    WATCHER_STATUS_TOKEN = 1,
    WATCHER_STATUS_INVALID = -1,
    WATCHER_STATUS_Y = 1,
    WATCHER_NUL_SIZE = 1,
    WATCHER_DIRTY_NONZERO = 1,
};
#define WATCHER_GIT_HEAD_MAX 4096U
#define WATCHER_GIT_USAGE_EXIT 129
#define WATCHER_GIT_POLL_US 10000U

/* ── Time helper ────────────────────────────────────────────────── */

#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
/* Test seam: nonzero freezes the watcher's scheduling clock at this value. */
static int64_t test_clock_ns = 0;
static bool test_coarse_ctime;
static size_t test_coarse_budget;
static size_t test_coarse_opens;
static const char *test_coarse_unreadable;
#endif

static int64_t now_ns(void) {
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    if (test_clock_ns != 0) {
        return test_clock_ns;
    }
#endif
    struct timespec ts;
    cbm_clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((int64_t)ts.tv_sec * NS_PER_SEC) + ts.tv_nsec;
}

/* ── Adaptive interval ──────────────────────────────────────────── */

int cbm_watcher_index_backoff_ms(int interval_ms, int consecutive_failures) {
    if (interval_ms < 0) {
        interval_ms = 0;
    }
    if (consecutive_failures <= 0) {
        return interval_ms;
    }
    int shift =
        consecutive_failures < INDEX_FAIL_SHIFT_MAX ? consecutive_failures : INDEX_FAIL_SHIFT_MAX;
    int64_t delay = (int64_t)interval_ms << shift;
    if (delay > INDEX_FAIL_CEILING_MS) {
        delay = INDEX_FAIL_CEILING_MS;
    }
    /* Backing off must never schedule SOONER than the project's own cadence.
     * Unreachable today (POLL_MAX_MS < the ceiling), but clamping here keeps
     * the function monotonic for every input rather than only for the inputs
     * the current constants can produce — the caller's contract is "a delay
     * that never shrinks as failures accumulate". */
    return (int)(delay < interval_ms ? interval_ms : delay);
}

int cbm_watcher_success_delay_ms(int interval_ms, int64_t index_elapsed_ms) {
    if (interval_ms < 0) {
        interval_ms = 0;
    }
    if (index_elapsed_ms <= 0) {
        return interval_ms;
    }
    /* Divide instead of multiply so a huge elapsed cannot overflow. */
    int64_t cooldown = index_elapsed_ms > INDEX_FAIL_CEILING_MS / INDEX_COOLDOWN_FACTOR
                           ? INDEX_FAIL_CEILING_MS
                           : index_elapsed_ms * INDEX_COOLDOWN_FACTOR;
    return (int)(cooldown > interval_ms ? cooldown : interval_ms);
}

int cbm_watcher_poll_interval_ms(int file_count) {
    int64_t ms = POLL_BASE_MS + (((int64_t)file_count / POLL_FILE_STEP) * CBM_MSEC_PER_SEC);
    if (ms > POLL_MAX_MS) {
        ms = POLL_MAX_MS;
    }
    return (int)ms;
}

/* ── Git helpers ────────────────────────────────────────────────── */

typedef struct {
    char path[CBM_SZ_4K];
#ifdef _WIN32
    int descriptor;
#endif
    size_t size;
    int exit_code;
} watcher_git_output_t;

typedef enum {
    WATCHER_GIT_OK = 0,
    WATCHER_GIT_COMMAND_FAILED,
    WATCHER_GIT_CANCELLED,
    WATCHER_GIT_DEADLINE,
    WATCHER_GIT_OUTPUT_LIMIT,
    WATCHER_GIT_SUPERVISION_FAILED,
} watcher_git_status_t;

static void watcher_git_output_cleanup(watcher_git_output_t *output) {
    if (output && output->path[0]) {
#ifdef _WIN32
        if (output->descriptor >= 0) {
            (void)_close(output->descriptor);
        }
#else
        (void)cbm_unlink(output->path);
#endif
        output->path[0] = '\0';
        output->size = 0;
    }
}

static int64_t watcher_git_output_size(const watcher_git_output_t *output) {
#ifdef _WIN32
    LARGE_INTEGER size;
    HANDLE file = (HANDLE)_get_osfhandle(output->descriptor);
    return GetFileSizeEx(file, &size) ? size.QuadPart : -1;
#else
    return cbm_file_size(output->path);
#endif
}

static FILE *watcher_git_output_reader(watcher_git_output_t *output) {
#ifdef _WIN32
    /* The supervised writer shared this offset. The whole tree has exited. */
    if (_lseeki64(output->descriptor, 0, SEEK_SET) < 0) {
        return NULL;
    }
    FILE *file = _fdopen(output->descriptor, "rb");
    if (file) {
        output->descriptor = -1; /* fclose now owns the last handle */
    }
    return file;
#else
    return cbm_fopen(output->path, "rb");
#endif
}

static bool watcher_git_output_close(FILE *file) {
    bool read_ok = !ferror(file);
    int close_result = fclose(file);
    return read_ok && close_result == 0;
}

static bool watcher_git_output_create(watcher_git_output_t *output) {
    if (!output) {
        return false;
    }
    memset(output, 0, sizeof(*output));
    int written =
        snprintf(output->path, sizeof(output->path), "%s/cbm-watcher-git-XXXXXX", cbm_tmpdir());
    if (written <= 0 || written >= (int)sizeof(output->path)) {
        output->path[0] = '\0';
        return false;
    }
#ifdef _WIN32
    /* Keep one delete-on-close file object across creation, Git and parsing.
     * This also reclaims the capture if the daemon exits without cleanup. */
    output->descriptor = cbm_mkstemp_delete_on_close(output->path);
    if (output->descriptor < 0) {
        output->path[0] = '\0';
        return false;
    }
    return true;
#else
    int descriptor = cbm_mkstemp(output->path);
    if (descriptor < 0) {
        output->path[0] = '\0';
        return false;
    }
    bool closed = close(descriptor) == 0;
    if (!closed) {
        watcher_git_output_cleanup(output);
    }
    return closed;
#endif
}

#ifdef _WIN32
/* CreateProcessW does not search PATH when lpApplicationName is non-NULL.
 * Resolve Git ourselves, and deliberately accept only absolute PATH entries:
 * empty/relative entries would reintroduce Windows' current-directory search. */
static bool watcher_windows_path_absolute(const wchar_t *path) {
    if (!path || wcslen(path) < 3U) {
        return false;
    }
    bool drive = ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
                 path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
    bool unc = (path[0] == L'\\' || path[0] == L'/') && (path[1] == L'\\' || path[1] == L'/') &&
               path[2] != L'\0' && path[2] != L'\\' && path[2] != L'/';
    return drive || unc;
}

static const wchar_t *watcher_trim_git_path(const wchar_t *entry, size_t *length) {
    while (*length > 0U && (entry[0] == L' ' || entry[0] == L'\t')) {
        entry++;
        (*length)--;
    }
    while (*length > 0U && (entry[*length - 1U] == L' ' || entry[*length - 1U] == L'\t')) {
        (*length)--;
    }
    return entry;
}

static bool watcher_windows_git_candidate(const wchar_t *entry, size_t entry_length,
                                          char output[CBM_SZ_4K]) {
    entry = watcher_trim_git_path(entry, &entry_length);
    if (entry_length >= 2U && entry[0] == L'"' && entry[entry_length - 1U] == L'"') {
        entry_length -= 2U;
        entry = watcher_trim_git_path(entry + 1, &entry_length);
    }
    if (entry_length == 0U || entry_length >= CBM_SZ_4K) {
        return false;
    }
    wchar_t directory[CBM_SZ_4K];
    memcpy(directory, entry, entry_length * sizeof(*directory));
    directory[entry_length] = L'\0';
    if (!watcher_windows_path_absolute(directory) || wcschr(directory, L'"') != NULL) {
        return false;
    }

    bool separator = directory[entry_length - 1U] == L'\\' || directory[entry_length - 1U] == L'/';
    wchar_t candidate[CBM_SZ_4K];
    int written =
        swprintf(candidate, CBM_SZ_4K, separator ? L"%lsgit.exe" : L"%ls\\git.exe", directory);
    if (written <= 0 || written >= CBM_SZ_4K) {
        return false;
    }
    DWORD required = GetFullPathNameW(candidate, 0U, NULL, NULL);
    wchar_t *normalized =
        required > 0U ? malloc(((size_t)required + 1U) * sizeof(*normalized)) : NULL;
    DWORD normalized_length =
        normalized ? GetFullPathNameW(candidate, required + 1U, normalized, NULL) : 0U;
    if (!normalized || normalized_length == 0U || normalized_length > required ||
        !watcher_windows_path_absolute(normalized)) {
        free(normalized);
        return false;
    }
    HANDLE file = CreateFileW(normalized, GENERIC_READ | FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    BY_HANDLE_FILE_INFORMATION information;
    bool regular = file != INVALID_HANDLE_VALUE && GetFileType(file) == FILE_TYPE_DISK &&
                   GetFileInformationByHandle(file, &information) != 0 &&
                   (information.dwFileAttributes &
                    (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
    if (file != INVALID_HANDLE_VALUE) {
        (void)CloseHandle(file);
    }
    char *utf8 = regular ? cbm_wide_to_utf8(normalized) : NULL;
    size_t utf8_length = utf8 ? strlen(utf8) : 0U;
    bool valid = utf8 && utf8_length > 0U && utf8_length < CBM_SZ_4K;
    if (valid) {
        memcpy(output, utf8, utf8_length + 1U);
    }
    free(utf8);
    free(normalized);
    return valid;
}

static bool watcher_resolve_git_executable(char output[CBM_SZ_4K]) {
    output[0] = '\0';
    DWORD required = GetEnvironmentVariableW(L"PATH", NULL, 0U);
    wchar_t *path = required > 0U ? malloc((size_t)required * sizeof(*path)) : NULL;
    DWORD length = path ? GetEnvironmentVariableW(L"PATH", path, required) : 0U;
    if (!path || length == 0U || length >= required) {
        free(path);
        return false;
    }
    const wchar_t *entry = path;
    for (const wchar_t *cursor = path;; cursor++) {
        if (*cursor != L';' && *cursor != L'\0') {
            continue;
        }
        if (watcher_windows_git_candidate(entry, (size_t)(cursor - entry), output)) {
            free(path);
            return true;
        }
        if (*cursor == L'\0') {
            break;
        }
        entry = cursor + 1;
    }
    free(path);
    return false;
}
#endif

static bool watcher_git_cancelled(cbm_watcher_t *w, project_state_t *state) {
    return atomic_load_explicit(&w->stopped, memory_order_acquire) ||
           !atomic_load_explicit(&state->registered, memory_order_acquire);
}

static watcher_git_status_t watcher_git_limit(cbm_watcher_t *w, project_state_t *state,
                                              size_t output_limit, uint64_t deadline_ms,
                                              watcher_git_output_t *output) {
    if (watcher_git_cancelled(w, state)) {
        return WATCHER_GIT_CANCELLED;
    }
    if (cbm_now_ms() >= deadline_ms) {
        return WATCHER_GIT_DEADLINE;
    }
    if (output && output_limit && watcher_git_output_size(output) > (int64_t)output_limit) {
        return WATCHER_GIT_OUTPUT_LIMIT;
    }
    return WATCHER_GIT_OK;
}

static watcher_git_status_t watcher_git_wait(cbm_watcher_t *w, project_state_t *state,
                                             cbm_subprocess_t *process, size_t output_limit,
                                             uint64_t deadline_ms, watcher_git_output_t *output) {
    cbm_mutex_lock(&w->projects_lock);
    bool conflict = state->active_git != NULL;
    if (!conflict) {
        state->active_git = process;
    }
    cbm_mutex_unlock(&w->projects_lock);

    watcher_git_status_t status = conflict ? WATCHER_GIT_SUPERVISION_FAILED : WATCHER_GIT_OK;
    cbm_proc_result_t result = {0};
    bool cancelled = false;
    for (;;) {
        if (status == WATCHER_GIT_OK) {
            status = watcher_git_limit(w, state, output_limit, deadline_ms, output);
        }
        if (!cancelled && status != WATCHER_GIT_OK) {
            cancelled = cbm_subprocess_request_cancel(process);
        }
        cbm_proc_poll_t polled = cbm_subprocess_poll(process, &result);
        if (polled == CBM_PROC_POLL_TERMINAL) {
            break;
        }
        if (polled == CBM_PROC_POLL_ERROR) {
            /* Keep supervising until the contained tree has stopped. */
            status = WATCHER_GIT_SUPERVISION_FAILED;
        }
        cbm_usleep(WATCHER_GIT_POLL_US);
    }
    cbm_mutex_lock(&w->projects_lock);
    if (state->active_git == process) {
        state->active_git = NULL;
    }
    cbm_mutex_unlock(&w->projects_lock);
    cbm_subprocess_destroy(process);
    if (!result.tree_quiesced || result.supervision_failed) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    if (status != WATCHER_GIT_OK || result.cancellation_requested) {
        return status == WATCHER_GIT_OK ? WATCHER_GIT_CANCELLED : status;
    }
    if (output && result.outcome == CBM_PROC_EXIT_NONZERO) {
        output->exit_code = result.exit_code;
    }
    return result.outcome == CBM_PROC_CLEAN ? WATCHER_GIT_OK : WATCHER_GIT_COMMAND_FAILED;
}

static watcher_git_status_t watcher_git_finish_output(watcher_git_output_t *output, size_t limit) {
    int64_t size = watcher_git_output_size(output);
    if (size < 0) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    if ((uint64_t)size > limit) {
        return WATCHER_GIT_OUTPUT_LIMIT;
    }
    output->size = (size_t)size;
    return WATCHER_GIT_OK;
}

/* Run one literal argv vector in a contained process tree. active_git is
 * published under projects_lock before supervision starts, so stop/unwatch can
 * request cancellation without racing destruction of the handle. */
static watcher_git_status_t watcher_git_run_until(cbm_watcher_t *w, project_state_t *state,
                                                  const char *const *argv, size_t output_limit,
                                                  uint64_t deadline_ms,
                                                  watcher_git_output_t *output) {
    if (!w || !state || !argv || !argv[0]) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    if (state->owner) {
        state = state->owner;
    }
    if (output) {
        memset(output, 0, sizeof(*output));
    }
    if (watcher_git_cancelled(w, state)) {
        return WATCHER_GIT_CANCELLED;
    }
    uint64_t started_at = cbm_now_ms();
    uint64_t command_deadline = started_at + WATCHER_GIT_DEADLINE_MS;
    if (!deadline_ms || deadline_ms > command_deadline) {
        deadline_ms = command_deadline;
    }
    if (deadline_ms <= started_at) {
        return WATCHER_GIT_DEADLINE;
    }
    if (output_limit > 0 && (!output || !watcher_git_output_create(output))) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }

#ifdef _WIN32
    char git_executable[CBM_SZ_4K];
    if (!watcher_resolve_git_executable(git_executable)) {
        watcher_git_output_cleanup(output);
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
#endif

    cbm_proc_opts_t options = {
#ifdef _WIN32
        .bin = git_executable,
#else
        .bin = argv[0],
#endif
        .argv = argv,
    /* Git warnings must not be parsed as porcelain records or HEAD data. */
#ifdef _WIN32
        .windows_stdout_handle = output_limit ? (HANDLE)_get_osfhandle(output->descriptor) : NULL,
#else
        .stdout_file = output_limit > 0 ? output->path : NULL,
#endif
        /* A wall deadline below is authoritative. Binary `status -z` output
         * deliberately has no line-based quiet-timeout semantics. */
        .quiet_timeout_ms = 0,
        .cancel_grace_ms = CBM_SUBPROCESS_DEFAULT_CANCEL_GRACE_MS,
        .delete_log_on_exit = false,
        .strip_git_repo_env = true, /* #2003: an inherited GIT_DIR must not redirect -C */
    };
    cbm_subprocess_t *process = NULL;
    if (cbm_subprocess_spawn(&options, &process) != 0) {
        watcher_git_output_cleanup(output);
        return WATCHER_GIT_SUPERVISION_FAILED;
    }

    watcher_git_status_t status =
        watcher_git_wait(w, state, process, output_limit, deadline_ms, output);

    if (status == WATCHER_GIT_OK && output_limit > 0) {
        status = watcher_git_finish_output(output, output_limit);
    }
    if (status != WATCHER_GIT_OK) {
        watcher_git_output_cleanup(output);
    }
    if (status == WATCHER_GIT_DEADLINE || status == WATCHER_GIT_OUTPUT_LIMIT ||
        status == WATCHER_GIT_SUPERVISION_FAILED) {
        const char *reason = status == WATCHER_GIT_DEADLINE ? "deadline" : "output_limit";
        cbm_log_warn("watcher.git.failed", "project", state->project_name, "reason",
                     status == WATCHER_GIT_SUPERVISION_FAILED ? "supervision" : reason);
    }
    return status;
}

static watcher_git_status_t watcher_git_run(cbm_watcher_t *w, project_state_t *state,
                                            const char *const *argv, size_t output_limit,
                                            watcher_git_output_t *output) {
    return watcher_git_run_until(w, state, argv, output_limit, 0, output);
}

static watcher_git_status_t git_repo_status(cbm_watcher_t *w, project_state_t *state) {
    const char *argv[] = {"git", "-C", state->root_path, "rev-parse", "--git-dir", NULL};
    return watcher_git_run(w, state, argv, 0, NULL);
}

/* True when root_path carries its OWN repository marker: a `.git` directory, or
 * a `.git` file (the gitlink form used by linked worktrees and initialized
 * submodules). Deliberately a filesystem check, not a git invocation — the whole
 * point is to learn something `rev-parse` cannot tell us, because it walks up. */
/* Preserve stat's link-following behavior while inspecting UTF-8 paths. */
static int watcher_path_info(const char *path, cbm_path_info_t *info) {
    int status = cbm_path_info_utf8(path, info);
    if (status == CBM_PATH_INFO_OK && info->is_symlink) {
        char canonical[CBM_SZ_4K];
        if (!cbm_canonical_path(path, canonical, sizeof(canonical))) {
            return CBM_PATH_INFO_UNAVAILABLE;
        }
        status = cbm_path_info_utf8(canonical, info);
    }
    return status;
}

static bool git_has_own_dot_git(const char *root_path) {
    char path[CBM_SZ_4K];
    int written = snprintf(path, sizeof(path), "%s/.git", root_path);
    if (written <= 0 || (size_t)written >= sizeof(path)) {
        return false;
    }
    cbm_path_info_t info;
    return watcher_path_info(path, &info) == CBM_PATH_INFO_OK &&
           (info.is_directory || info.is_regular);
}

/* Does the repository track anything under this literal directory? */
static watcher_git_status_t git_tracks_path(cbm_watcher_t *w, project_state_t *state,
                                            const char *path, bool *tracked_out) {
    *tracked_out = false;
    const char *argv[] = {
        "git", "-C", state->root_path, "--literal-pathspecs", "ls-files", "-z", "--", path, NULL};
    watcher_git_output_t output;
    watcher_git_status_t status = watcher_git_run(w, state, argv, WATCHER_GIT_HEAD_MAX, &output);
    if (status == WATCHER_GIT_OUTPUT_LIMIT) {
        /* More output than the cap is still a non-empty listing (#3420). */
        *tracked_out = true;
        return WATCHER_GIT_OK;
    }
    if (status != WATCHER_GIT_OK) {
        return status;
    }
    *tracked_out = output.size != 0;
    watcher_git_output_cleanup(&output);
    return WATCHER_GIT_OK;
}

/* Git porcelain paths stay repository-relative even with -C and a pathspec. */
static watcher_git_status_t git_repo_paths(cbm_watcher_t *w, project_state_t *state) {
    char paths[2 * CBM_SZ_4K];
    const char *argv[] = {"git",           "-C", state->root_path, "rev-parse", "--show-cdup",
                          "--show-prefix", NULL};
    watcher_git_output_t output;
    watcher_git_status_t status = watcher_git_run(w, state, argv, sizeof(paths), &output);
    if (status != WATCHER_GIT_OK) {
        return status;
    }
    FILE *file = watcher_git_output_reader(&output);
    size_t len = file ? fread(paths, 1, sizeof(paths), file) : 0;
    bool read = file && watcher_git_output_close(file);
    watcher_git_output_cleanup(&output);
    if (!read || len < 2 || paths[len - 1] != '\n' || memchr(paths, '\0', len)) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    char *end = paths + len - 1;
    char *separator = memchr(paths, '\n', len - 1);
    if (!separator) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    const char *prefix = separator + 1;
#ifdef _WIN32
    if (separator > paths && separator[-1] == '\r') {
        separator--;
    }
    if (end > prefix && end[-1] == '\r') {
        end--;
    }
#endif
    size_t cdup_len = (size_t)(separator - paths);
    size_t prefix_len = (size_t)(end - prefix);
    if (cdup_len >= sizeof(state->repo_cdup) || prefix_len >= sizeof(state->repo_prefix) ||
        (prefix_len > 0 && end[-1] != '/')) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    memcpy(state->repo_cdup, paths, cdup_len);
    state->repo_cdup[cdup_len] = '\0';
    memcpy(state->repo_prefix, prefix, prefix_len);
    state->repo_prefix[prefix_len] = '\0';
    return WATCHER_GIT_OK;
}

static watcher_git_status_t git_head(cbm_watcher_t *w, project_state_t *state,
                                     const char *submodule_root, char *out, size_t out_size) {
    if (!out || out_size < 2) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    out[0] = '\0';
    const char *argv[] = {"git", "-C", state->root_path, "rev-parse", "HEAD", NULL};
    const char *submodule_argv[] = {
        "git", "-C", submodule_root, "--git-dir=.git", "--work-tree=.", "rev-parse", "HEAD", NULL,
    };
    watcher_git_output_t output;
    watcher_git_status_t status = watcher_git_run(w, state, submodule_root ? submodule_argv : argv,
                                                  WATCHER_GIT_HEAD_MAX, &output);
    if (status != WATCHER_GIT_OK) {
        return status;
    }
    FILE *file = watcher_git_output_reader(&output);
    bool read = file && fgets(out, (int)out_size, file) != NULL;
    int extra = file ? fgetc(file) : EOF;
    if (file) {
        read = watcher_git_output_close(file) && read;
    }
    watcher_git_output_cleanup(&output);
    if (!read || extra != EOF) {
        out[0] = '\0';
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    size_t len = strlen(out);
    while (len > 0 && (out[len - SKIP_ONE] == '\n' || out[len - SKIP_ONE] == '\r')) {
        out[--len] = '\0';
    }
    return len > 0 ? WATCHER_GIT_OK : WATCHER_GIT_COMMAND_FAILED;
}

/* ── Dirty-state signature (#937) ───────────────────────────────── */

#define SIG_FNV_OFFSET 1469598103934665603ULL
#define SIG_FNV_PRIME 1099511628211ULL

static uint64_t sig_fold(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= SIG_FNV_PRIME;
    }
    return h;
}

enum { BRANCH_DETACHED = 1, BRANCH_NEEDS_CONFIRMATION = 2, BRANCH_SIG_MIN = 3 };

static uint64_t branch_sig_nonzero(uint64_t h) {
    return h >= BRANCH_SIG_MIN ? h : BRANCH_SIG_MIN;
}

static watcher_git_status_t git_branch_signature(cbm_watcher_t *w, project_state_t *state,
                                                 uint64_t *branch) {
    *branch = 0;
    enum { SYMBOLIC_REF_DETACHED_EXIT = 1, ASCII_DEL = 127 };
    const char *argv[] = {"git", "-C", state->root_path, "symbolic-ref", "--quiet", "HEAD", NULL};
    watcher_git_output_t output;
    watcher_git_status_t status = watcher_git_run(w, state, argv, WATCHER_GIT_OUTPUT_MAX, &output);
    if (status == WATCHER_GIT_COMMAND_FAILED && output.exit_code == SYMBOLIC_REF_DETACHED_EXIT) {
        *branch = BRANCH_DETACHED;
        return WATCHER_GIT_OK;
    }
    if (status != WATCHER_GIT_OK) {
        return status;
    }
    FILE *file = watcher_git_output_reader(&output);
    static const char prefix[] = "refs/";
    char ref_prefix[sizeof(prefix) - WATCHER_NUL_SIZE];
    bool parsed = file &&
                  fread(ref_prefix, sizeof(char), sizeof(ref_prefix), file) == sizeof(ref_prefix) &&
                  memcmp(ref_prefix, prefix, sizeof(ref_prefix)) == 0;
    uint64_t h = sig_fold(SIG_FNV_OFFSET, prefix, sizeof(ref_prefix));
    if (parsed) {
        size_t len = 0;
        int c;
        while ((c = fgetc(file)) > ' ' && c != ASCII_DEL) {
            unsigned char byte = (unsigned char)c;
            h = sig_fold(h, &byte, sizeof(byte));
            len++;
        }
        if (c == '\r') {
            c = fgetc(file);
        }
        parsed = len > 0 && c == '\n' && fgetc(file) == EOF;
    }
    if (file) {
        parsed = watcher_git_output_close(file) && parsed;
    }
    watcher_git_output_cleanup(&output);
    if (!parsed) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    *branch = branch_sig_nonzero(h);
    return WATCHER_GIT_OK;
}

static bool git_may_have_remote_refs(const project_state_t *state) {
    char path[CBM_SZ_4K];
    char git_dir[CBM_SZ_4K];
    char common_dir[CBM_SZ_4K];
    int n = snprintf(path, sizeof(path), "%s/%s.", state->root_path, state->repo_cdup);
    if (n <= 0 || (size_t)n >= sizeof(path) ||
        !cbm_git_project_dirs(path, git_dir, common_dir, sizeof(common_dir))) {
        return true;
    }
    /* Git resolves packed refs, symbolic refs and reftable. Skip the child
     * only when the common directory cannot contain any remote refs. */
    const char *paths[] = {"refs/remotes", "packed-refs", "reftable"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); i++) {
        cbm_path_info_t info;
        n = snprintf(path, sizeof(path), "%s/%s", common_dir, paths[i]);
        if (n <= 0 || (size_t)n >= sizeof(path) ||
            cbm_path_info_utf8(path, &info) != CBM_PATH_INFO_ABSENT) {
            return true;
        }
    }
    return false;
}

static uint64_t git_remote_signature(cbm_watcher_t *w, project_state_t *state) {
    if (!git_may_have_remote_refs(state)) {
        return SIG_FNV_OFFSET;
    }
    const char *argv[] = {
        "git",
        "-C",
        state->root_path,
        "for-each-ref",
        "--sort=refname",
        "--format=%(refname)%00%(objectname)%00%(symref)",
        "refs/remotes/",
        NULL,
    };
    watcher_git_output_t output;
    if (watcher_git_run(w, state, argv, WATCHER_GIT_OUTPUT_MAX, &output) != WATCHER_GIT_OK) {
        return 0;
    }
    FILE *file = watcher_git_output_reader(&output);
    char chunk[CBM_SZ_4K];
    uint64_t hash = SIG_FNV_OFFSET;
    size_t remaining = output.size;
    while (file && remaining > 0) {
        size_t size = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
        size_t count = fread(chunk, sizeof(char), size, file);
        if (!count) {
            break;
        }
        hash = sig_fold(hash, chunk, count);
        remaining -= count;
    }
    bool complete = file && watcher_git_output_close(file) && remaining == 0;
    watcher_git_output_cleanup(&output);
    if (!complete) {
        return 0;
    }
    return hash ? hash : WATCHER_DIRTY_NONZERO;
}

typedef struct watcher_coarse_file {
    struct watcher_coarse_file *next;
    uint64_t seen;
    uint64_t stamp;
    uint64_t index_epoch;
    cbm_sha256_ctx *partial;
    uint8_t content[CBM_SHA256_DIGEST_LEN];
    long size;
    long offset;
    bool sampled;
    bool confirm;
    bool stamp_changed;
    bool missing_hash_reported;
    char path[];
} watcher_coarse_file_t;

typedef struct {
    watcher_coarse_file_t *file;
    uint8_t digest[CBM_SHA256_DIGEST_LEN];
    bool sliced;
} watcher_content_sample_t;

#define WATCHER_CONTENT_MAX ((size_t)CBM_SZ_32 * CBM_SZ_1K * CBM_SZ_1K)

static bool watcher_valid_relative_path(const char *path);

/* Each poll appends new paths and resumes from the current head. */
static void watcher_queue_content(project_state_t *s, watcher_coarse_file_t *file) {
    file->next = s->coarse_tail ? s->coarse_tail->next : file;
    if (s->coarse_tail) {
        s->coarse_tail->next = file;
    }
    s->coarse_tail = file;
}

static watcher_coarse_file_t *watcher_pop_content(project_state_t *s) {
    watcher_coarse_file_t *file = s->coarse_tail->next;
    if (file == s->coarse_tail) {
        s->coarse_tail = NULL;
    } else {
        s->coarse_tail->next = file->next;
    }
    return file;
}

static void watcher_free_content(watcher_coarse_file_t *file) {
    cbm_free(CBM_MEM_CLASS_OTHER, file->partial);
    cbm_free(CBM_MEM_CLASS_OTHER, file);
}

static void watcher_note_content(project_state_t *s, const char *rel, int64_t size,
                                 uint64_t stamp) {
    if (size < 0 || size > cbm_max_file_bytes() || !watcher_valid_relative_path(rel)) {
        return;
    }
    if (!s->coarse_files) {
        s->coarse_files = cbm_ht_create(0);
    }
    watcher_coarse_file_t *file = cbm_ht_get(s->coarse_files, rel);
    if (!file) {
        size_t length = strlen(rel) + WATCHER_NUL_SIZE;
        file = cbm_calloc(CBM_MEM_CLASS_OTHER, sizeof(*file) + length);
        if (!file) {
            return;
        }
        file->size = -1;
        memcpy(file->path, rel, length);
        cbm_ht_set(s->coarse_files, file->path, file);
        if (cbm_ht_get(s->coarse_files, file->path) != file) {
            cbm_free(CBM_MEM_CLASS_OTHER, file);
            return;
        }
        watcher_queue_content(s, file);
    }
    file->seen = s->coarse_poll;
    if (file->stamp != stamp || file->size != size) {
        /* An index can read an intermediate edit before the next content scan.
         * Recheck even if the file returns to its previous fingerprint. */
        file->stamp_changed |= file->size >= 0;
        file->stamp = stamp;
        file->size = (long)size;
        file->offset = 0;
        file->confirm = false;
    }
}

static bool watcher_read_content(FILE *input, size_t length, uint64_t deadline_ms, size_t *read,
                                 cbm_sha256_ctx *content) {
    char buffer[CBM_SZ_16K];
    while (*read < length && cbm_now_ms() < deadline_ms) {
        size_t remaining = length - *read;
        size_t count = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        if (fread(buffer, sizeof(char), count, input) != count) {
            return false;
        }
        cbm_sha256_update(content, buffer, count);
        *read += count;
    }
    return true;
}

static bool watcher_sample_content(project_state_t *s, watcher_coarse_file_t *file,
                                   uint64_t deadline_ms, size_t *budget,
                                   watcher_content_sample_t *sample) {
    size_t remaining = (size_t)(file->size - file->offset);
    size_t length = remaining < *budget ? remaining : *budget - sizeof(char);
    size_t charge = length + sizeof(char);
    *budget -= charge < CBM_SZ_4K ? CBM_SZ_4K : charge;
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    if (test_coarse_budget) {
        test_coarse_opens++;
    }
    if (test_coarse_unreadable && strcmp(file->path, test_coarse_unreadable) == 0) {
        return false;
    }
#endif
    FILE *input = cbm_fopen_indexed_source(s->root_path, file->path);
    if (!input) {
        return false;
    }
    (void)setvbuf(input, NULL, _IONBF, 0);
    cbm_sha256_ctx content = {0};
    if (file->offset) {
        content = *file->partial;
    } else {
        cbm_sha256_init(&content);
    }
    size_t read = 0;
    bool ok = fseek(input, file->offset, SEEK_SET) == 0 &&
              watcher_read_content(input, length, deadline_ms, &read, &content);
    bool complete = read == remaining;
    if (complete) {
        ok = ok && fgetc(input) == EOF && !ferror(input);
    }
    if (fclose(input) != 0 || !ok) {
        return false;
    }
    if (complete) {
        sample->file = file;
        sample->sliced = file->offset != 0;
        cbm_sha256_final(&content, sample->digest);
        cbm_free(CBM_MEM_CLASS_OTHER, file->partial);
        file->partial = NULL;
        file->offset = 0;
        return true;
    }
    if (!file->partial && read) {
        file->partial = cbm_alloc(CBM_MEM_CLASS_OTHER, sizeof(*file->partial));
    }
    if (file->partial) {
        *file->partial = content;
        file->offset += (long)read;
    }
    return false;
}

static bool watcher_change_stamp(uint64_t *hash, const char *path, const char *rel,
                                 project_state_t *state);

static uint64_t watcher_content_index_stamp(cbm_watcher_t *w, project_state_t *s,
                                            char path[CBM_SZ_4K]) {
    const char *cache = w->require_git_roots ? cbm_resolve_cache_dir() : NULL;
    const char *direct = w->require_git_roots ? NULL : cbm_store_db_path(w->store);
    int len = CBM_NOT_FOUND;
    if (cache && cbm_validate_project_name(s->project_name)) {
        len = snprintf(path, CBM_SZ_4K, "%s/%s.db", cache, s->project_name);
    } else if (direct) {
        len = snprintf(path, CBM_SZ_4K, "%s", direct);
    }
    cbm_path_info_t info;
    if (len <= 0 || len >= CBM_SZ_4K || cbm_path_info_utf8(path, &info) != CBM_PATH_INFO_OK ||
        !info.is_regular || info.is_symlink) {
        return 0;
    }
    /* Full and delta publications both replace the cache file atomically. */
    uint64_t stamp = sig_fold(SIG_FNV_OFFSET, path, (size_t)len);
    stamp = sig_fold(stamp, &info.mtime_ns, sizeof(info.mtime_ns));
    stamp = sig_fold(stamp, &info.size, sizeof(info.size));
    return watcher_change_stamp(&stamp, path, NULL, NULL) ? stamp : 0;
}

static cbm_store_t *watcher_open_content_index(const project_state_t *s, const char *path) {
    cbm_store_t *store = cbm_store_open_path_query(path);
    if (!store) {
        return NULL;
    }
    cbm_project_t project = {0};
    bool matches = sqlite3_busy_timeout(cbm_store_get_db(store), 0) == SQLITE_OK &&
                   cbm_store_get_project(store, s->project_name, &project) == CBM_STORE_OK &&
                   project.root_path &&
                   strcmp(cbm_normalize_path_sep((char *)project.root_path), s->root_path) == 0;
    cbm_project_free_fields(&project);
    if (!matches) {
        cbm_store_close(store);
        return NULL;
    }
    return store;
}

static int watcher_compare_indexed_content(cbm_store_t *store, const char *project,
                                           const watcher_content_sample_t *sample, bool *verified) {
    cbm_file_hash_t hash = {0};
    int status =
        store ? cbm_store_get_file_hash(store, project, sample->file->path, &hash) : CBM_STORE_ERR;
    *verified = status == CBM_STORE_OK || status == CBM_STORE_NOT_FOUND;
    if (status != CBM_STORE_OK) {
        return CBM_NOT_FOUND;
    }
    static const char hex[] = "0123456789abcdef";
    char actual[CBM_SHA256_HEX_LEN + WATCHER_NUL_SIZE];
    enum { HEX_NIBBLE_BITS = 4, HEX_NIBBLE_MASK = 0xf, HEX_CHARS_PER_BYTE = 2 };
    for (size_t i = 0; i < sizeof(sample->digest); i++) {
        char *pair = actual + (i * HEX_CHARS_PER_BYTE);
        *pair++ = hex[sample->digest[i] >> HEX_NIBBLE_BITS];
        *pair = hex[sample->digest[i] & HEX_NIBBLE_MASK];
    }
    actual[CBM_SHA256_HEX_LEN] = '\0';
    size_t digits = strspn(hash.sha256, hex);
    int result = digits == CBM_SHA256_HEX_LEN && !hash.sha256[digits]
                     ? (strcmp(hash.sha256, actual) != 0)
                     : CBM_NOT_FOUND;
    cbm_store_clear_file_hash(&hash);
    return result;
}

static bool watcher_sample_changed(const watcher_content_sample_t *sample) {
    const watcher_coarse_file_t *file = sample->file;
    return file->sampled && memcmp(file->content, sample->digest, sizeof(file->content)) != 0;
}

/* A tracked path can be intentionally absent from the graph. Only repair
 * a missing fingerprint when the published graph actually owns the file. */
static bool watcher_indexed_file(cbm_store_t *store, const char *project, const char *path,
                                 bool *verified) {
    static const char sql[] =
        "SELECT 1 FROM nodes WHERE project=?1 AND file_path=?2 AND label='File' LIMIT 1";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK && sqlite3_bind_text(stmt, 1, project, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 2, path, -1, SQLITE_STATIC) == SQLITE_OK) {
        rc = sqlite3_step(stmt);
    }
    sqlite3_finalize(stmt);
    *verified = rc == SQLITE_ROW || rc == SQLITE_DONE;
    return rc == SQLITE_ROW;
}

static void watcher_finish_content_sample(project_state_t *s, watcher_content_sample_t *sample,
                                          cbm_store_t *store, bool local_change) {
    watcher_coarse_file_t *file = sample->file;
    bool verified = false;
    int indexed_change = watcher_compare_indexed_content(store, s->project_name, sample, &verified);
    bool changed = indexed_change == CBM_NOT_FOUND ? local_change : indexed_change != 0;
    /* A write can mix old and new slices. Confirm in a pass that starts
     * after the difference before acknowledging the file's new baseline. */
    if (changed && sample->sliced && !file->confirm) {
        file->confirm = true;
        return;
    }
    if (indexed_change != CBM_NOT_FOUND) {
        file->missing_hash_reported = false;
    } else if (verified && !file->missing_hash_reported &&
               watcher_indexed_file(store, s->project_name, file->path, &verified)) {
        /* Keep the request pending through retries, even if the callback
         * cannot publish a fingerprint for this file. */
        file->missing_hash_reported = true;
        s->coarse_changed = true;
    }
    s->coarse_changed |= changed || (indexed_change == CBM_NOT_FOUND && file->stamp_changed);
    memcpy(file->content, sample->digest, sizeof(file->content));
    file->sampled = true;
    file->confirm = false;
    file->stamp_changed = false;
    file->index_epoch = verified ? s->coarse_index_epoch : 0;
}

static void watcher_finish_content_scan(cbm_watcher_t *w, project_state_t *s,
                                        watcher_content_sample_t *samples, size_t count,
                                        uint64_t deadline_ms) {
    if (!count) {
        return;
    }
    char path[CBM_SZ_4K];
    bool can_check = cbm_now_ms() < deadline_ms;
    uint64_t stamp = can_check ? watcher_content_index_stamp(w, s, path) : 0;
    if (can_check && s->coarse_index_stamp != stamp) {
        s->coarse_index_stamp = stamp;
        s->coarse_index_epoch++;
    }
    cbm_store_t *store = NULL;
    bool opened = false;
    for (size_t i = 0; i < count; i++) {
        watcher_coarse_file_t *file = samples[i].file;
        bool changed = watcher_sample_changed(&samples[i]);
        if (file->index_epoch == s->coarse_index_epoch && !changed && !file->stamp_changed) {
            file->confirm = false;
            continue;
        }
        if (!opened && stamp && cbm_now_ms() < deadline_ms) {
            opened = true;
            store = watcher_open_content_index(s, path);
        }
        watcher_finish_content_sample(s, &samples[i], cbm_now_ms() < deadline_ms ? store : NULL,
                                      changed);
    }
    cbm_store_close(store);
}

static size_t watcher_content_budget(void) {
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    if (test_coarse_budget) {
        return test_coarse_budget;
    }
#endif
    return WATCHER_CONTENT_MAX;
}

static void watcher_scan_content(cbm_watcher_t *w, project_state_t *s, uint64_t deadline_ms) {
    project_state_t *owner = s->owner ? s->owner : s;
    uint32_t visits = s->coarse_files ? cbm_ht_count(s->coarse_files) : 0;
    size_t capacity = owner->coarse_budget / CBM_SZ_4K;
    if (visits < capacity) {
        capacity = visits;
    }
    if (!capacity) {
        return;
    }
    watcher_content_sample_t *samples =
        cbm_calloc_array(CBM_MEM_CLASS_OTHER, capacity, sizeof(*samples));
    if (!samples) {
        return;
    }
    size_t count = 0;
    while (s->coarse_tail && visits-- && owner->coarse_budget >= CBM_SZ_4K &&
           cbm_now_ms() < deadline_ms && !atomic_load(&w->stopped) &&
           atomic_load(&owner->registered)) {
        watcher_coarse_file_t *file = watcher_pop_content(s);
        if (file->seen != s->coarse_poll && s->coarse_allow_prune) {
            cbm_ht_delete(s->coarse_files, file->path);
            watcher_free_content(file);
        } else {
            if (file->seen == s->coarse_poll &&
                watcher_sample_content(s, file, deadline_ms, &owner->coarse_budget,
                                       &samples[count])) {
                count++;
            }
            watcher_queue_content(s, file);
        }
    }
    watcher_finish_content_scan(w, s, samples, count, deadline_ms);
    cbm_free(CBM_MEM_CLASS_OTHER, samples);
}

/* Restoring mtime usually changes ctime (Windows ChangeTime). Fold file
 * identity for replacements. Never follow the leaf symlink. */
static bool watcher_change_stamp(uint64_t *hash, const char *path, const char *rel,
                                 project_state_t *state) {
    uint64_t stamp = SIG_FNV_OFFSET;
    int64_t coarse_size = -1;
#ifdef _WIN32
    wchar_t *wide = cbm_path_to_wide_in(CBM_MEM_CLASS_OTHER, path);
    if (!wide) {
        return false;
    }
    HANDLE handle = CreateFileW(
        wide, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    DWORD error = handle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    cbm_free(CBM_MEM_CLASS_OTHER, wide);
    if (handle == INVALID_HANDLE_VALUE) {
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    FILE_BASIC_INFO basic = {0};
    BY_HANDLE_FILE_INFORMATION info;
    bool have_basic = GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic));
    bool ok = GetFileInformationByHandle(handle, &info);
    CloseHandle(handle);
    if (!ok) {
        return false;
    }
    if (!(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        int64_t changed = have_basic ? basic.ChangeTime.QuadPart : 0;
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
        if (state && test_coarse_ctime) {
            changed = 0;
        }
#endif
        stamp = sig_fold(stamp, &changed, sizeof(changed));
        stamp = sig_fold(stamp, &info.nFileIndexHigh, sizeof(info.nFileIndexHigh));
        stamp = sig_fold(stamp, &info.nFileIndexLow, sizeof(info.nFileIndexLow));
        enum { WINDOWS_TICKS_PER_SEC = 10000000, DWORD_BITS = 32 };
        if (changed % WINDOWS_TICKS_PER_SEC == 0) {
            uint64_t size = ((uint64_t)info.nFileSizeHigh << DWORD_BITS) | info.nFileSizeLow;
            stamp = sig_fold(stamp, &info.ftLastWriteTime, sizeof(info.ftLastWriteTime));
            stamp = sig_fold(stamp, &size, sizeof(size));
            if (size <= INT64_MAX) {
                coarse_size = (int64_t)size;
            }
        }
    }
#else
    struct stat info;
    if (lstat(path, &info) != 0) {
        return cbm_watcher_root_missing_errno(errno);
    }
    if (S_ISREG(info.st_mode)) {
        stamp = sig_fold(stamp, &info.st_ino, sizeof(info.st_ino));
#ifdef __APPLE__
        struct timespec changed = info.st_ctimespec;
        const struct timespec *modified = &info.st_mtimespec;
#else
        struct timespec changed = info.st_ctim;
        const struct timespec *modified = &info.st_mtim;
#endif
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
        if (state && test_coarse_ctime) {
            changed = (struct timespec){0};
        }
#endif
        stamp = sig_fold(stamp, &changed.tv_sec, sizeof(changed.tv_sec));
        stamp = sig_fold(stamp, &changed.tv_nsec, sizeof(changed.tv_nsec));
        if (changed.tv_nsec == 0) {
            stamp = sig_fold(stamp, &modified->tv_sec, sizeof(modified->tv_sec));
            stamp = sig_fold(stamp, &modified->tv_nsec, sizeof(modified->tv_nsec));
            stamp = sig_fold(stamp, &info.st_size, sizeof(info.st_size));
            coarse_size = info.st_size;
        }
    }
#endif
    if (stamp != SIG_FNV_OFFSET) {
        *hash = sig_fold(*hash, &stamp, sizeof(stamp));
    }
    if (state && coarse_size >= 0) {
        watcher_note_content(state, rel, coarse_size, stamp);
    }
    return true;
}

static const char *watcher_package_subdir(const char *dir, char *scratch) {
    const char *slash = strchr(dir, '/');
    if (!slash) {
        return NULL;
    }
    size_t length = (size_t)(slash - dir);
    memcpy(scratch, dir, length);
    scratch[length] = '\0';
    return cbm_should_skip_dir(scratch, CBM_MODE_FULL) ? NULL : slash + SKIP_ONE;
}

/* Git omits ignored package.json files, but the semantic manifest reads them.
 * Adjacent JS paths share the probes for their common ancestor directories. */
static bool watcher_js_package_stamps(uint64_t *hash, project_state_t *state, const char *rel,
                                      char previous[CBM_SZ_4K]) {
    if (!cbm_str_ends_with(rel, ".js") || !watcher_valid_relative_path(rel)) {
        return true;
    }
    /* Sparse leaf batches need order-independent contributions per source. */
    bool shared = previous[0] && !state->sparse_leaves;
    size_t common = 0;
    while (shared && previous[common] && previous[common] == rel[common]) {
        common++;
    }
    char path[CBM_SZ_4K];
    int n = snprintf(path, sizeof(path), "%s/", state->root_path);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return false;
    }
    static const char package[] = "package.json";
    for (const char *dir = rel; dir; dir = watcher_package_subdir(dir, previous)) {
        size_t len = (size_t)(dir - rel);
        if ((!shared || len > common) && (size_t)n + len + sizeof(package) <= sizeof(path)) {
            memcpy(path + n, rel, len);
            memcpy(path + n + len, package, sizeof(package));
            uint64_t stamp = SIG_FNV_OFFSET;
            if (!watcher_change_stamp(&stamp, path, path + n, state)) {
                return false;
            }
            if (stamp != SIG_FNV_OFFSET) {
                *hash += sig_fold(stamp, path + n, len + sizeof(package));
            }
        }
    }
    memcpy(previous, rel, strlen(rel) + WATCHER_NUL_SIZE);
    return true;
}

/* Porcelain also lists untracked files and files inside submodules. */
static uint64_t sig_fold_path_stat(uint64_t h, const char *rel, bool *directory,
                                   project_state_t *state) {
    char abs[CBM_SZ_4K];
    int written = snprintf(abs, sizeof(abs), "%s/%s", state->root_path, rel);
    if (written < 0 || (size_t)written >= sizeof(abs)) {
        return h;
    }
    cbm_path_info_t info;
    int rc = cbm_path_info_utf8(abs, &info);
    if (rc != 0) {
        cbm_usleep(1000);
        rc = cbm_path_info_utf8(abs, &info);
    }
    if (rc == 0) {
        *directory = info.is_directory && !info.is_symlink;
        h = sig_fold(h, &info.mtime_ns, sizeof(info.mtime_ns));
        h = sig_fold(h, &info.size, sizeof(info.size));
        if (info.is_regular) {
            state->coarse_allow_prune &= watcher_change_stamp(&h, abs, rel, state);
        }
    }
    return h;
}

#define WATCHER_IGNORE_FILE ".cbmignore"
#define WATCHER_IGNORE_FILE_MAX (1024U * 1024U)

typedef struct {
    cbm_ignore_checked_control_t control;
    cbm_ignore_checked_t *owner;
    const cbm_ignore_program_t *program;
    bool rules_unavailable;
    cbm_watcher_t *watcher;
    project_state_t *project;
#ifdef _WIN32
    const char *root;
    char verified_dir[CBM_SZ_4K];
    size_t verified_dir_len;
#endif
} watcher_ignore_t;

static bool watcher_ignore_cancelled(void *context) {
    watcher_ignore_t *ignore = context;
    return watcher_git_cancelled(ignore->watcher, ignore->project);
}

static FILE *watcher_open_ignore(const char *root, const char *path) {
    FILE *file = cbm_fopen_indexed_source(root, WATCHER_IGNORE_FILE);
#ifdef _WIN32
    char actual[CBM_SZ_4K];
    if (!file && cbm_canonical_path(path, actual, sizeof(actual))) {
        const char *leaf = strrchr(cbm_normalize_path_sep(actual), '/');
        if (leaf && _stricmp(leaf + 1, WATCHER_IGNORE_FILE) == 0) {
            file = cbm_fopen_indexed_source(root, leaf + 1);
        }
    }
#else
    (void)path;
#endif
    return file;
}

/* Rules can be invisible to Git. Fold their presence and bytes independently
 * so a rule change still triggers discovery when porcelain output is unchanged. */
static bool watcher_load_ignore(const char *root, watcher_ignore_t *ignore, uint64_t *hash,
                                bool *any) {
#ifdef _WIN32
    ignore->root = root;
#endif
    char path[CBM_SZ_4K];
    int written = snprintf(path, sizeof(path), "%s/" WATCHER_IGNORE_FILE, root);
    if (written < 0 || (size_t)written >= sizeof(path)) {
        ignore->rules_unavailable = true;
        return true;
    }
    cbm_path_info_t info;
    int rc = cbm_path_info_utf8(path, &info);
    if (rc == CBM_PATH_INFO_ABSENT ||
        (rc == CBM_PATH_INFO_OK && (!info.is_regular || info.is_symlink))) {
        return true;
    }
    bool bounded = rc == CBM_PATH_INFO_OK && info.size >= 0 && info.size <= WATCHER_IGNORE_FILE_MAX;
    size_t size = bounded ? (size_t)info.size : 0;
    char *bytes = bounded ? malloc(size + 1) : NULL;
    FILE *file = bytes ? watcher_open_ignore(root, path) : NULL;
    bool read = file && fread(bytes, 1, size + 1, file) == size && !ferror(file);
    if (file) {
        read = fclose(file) == 0 && read;
    }
    *hash = sig_fold(*hash, WATCHER_IGNORE_FILE, sizeof(WATCHER_IGNORE_FILE));
    *any = true;
    if (!read) {
        ignore->rules_unavailable = true;
        /* A hidden rule file can still change while filtering is unavailable. */
        *hash = sig_fold(*hash, "metadata", sizeof("metadata"));
        if (rc == CBM_PATH_INFO_OK) {
            *hash = sig_fold(*hash, &info.mtime_ns, sizeof(info.mtime_ns));
            *hash = sig_fold(*hash, &info.size, sizeof(info.size));
        }
        free(bytes);
        return true;
    }
    *hash = sig_fold(*hash, bytes, size);
    *hash = sig_fold(*hash, "", 1);
    /* Each path component may submit the whole prefix to the matcher. */
    const cbm_ignore_checked_limits_t limits = {
        .max_bytes = 8ULL * 1024 * 1024 * 1024,
        .max_work = 8ULL * 1024 * 1024 * 1024,
        .max_patterns = 100000,
        .max_arena_bytes = 64U * 1024U * 1024U,
        .max_depth = CBM_IGNORE_CHECKED_DEPTH_MAX,
    };
    cbm_ignore_checked_parse_result_t parsed;
    bool ok = cbm_ignore_checked_open(&limits, &ignore->owner, NULL) == CBM_IGNORE_CHECKED_OK &&
              cbm_ignore_checked_parse(ignore->owner, bytes, size, &ignore->control, &parsed,
                                       NULL) == CBM_IGNORE_CHECKED_OK;
    if (ok) {
        ignore->program = parsed.pattern_count ? parsed.program : NULL;
    }
    ignore->rules_unavailable = !ok;
    free(bytes);
    return !watcher_ignore_cancelled(ignore);
}

static char *project_relative_path(const char *prefix, char *path) {
    size_t len = strlen(prefix);
    return strncmp(prefix, path, len) == 0 && path[len] ? path + len : NULL;
}

#ifdef _WIN32
/* Git uses the index spelling for tracked paths. Confirm an exclusion using
 * the worktree spelling and reuse the last verified ancestor in this sample. */
static bool watcher_verify_ignored_case(watcher_ignore_t *ignore, const char *path, size_t len,
                                        bool is_dir) {
    if (is_dir && len == ignore->verified_dir_len && memcmp(path, ignore->verified_dir, len) == 0) {
        return true;
    }
    char abs[CBM_SZ_4K];
    int written = snprintf(abs, sizeof(abs), "%s/%s", ignore->root, path);
    char canonical[CBM_SZ_4K];
    if (written < 0 || (size_t)written >= sizeof(abs) ||
        !cbm_canonical_path(abs, canonical, sizeof(canonical))) {
        return false;
    }
    size_t canonical_len = strlen(cbm_normalize_path_sep(canonical));
    if (canonical_len <= len || canonical[canonical_len - len - 1] != '/' ||
        memcmp(canonical + canonical_len - len, path, len) != 0) {
        return false;
    }
    if (is_dir) {
        memcpy(ignore->verified_dir, path, len);
        ignore->verified_dir_len = len;
    }
    return true;
}
#endif

typedef enum {
    WATCHER_STATUS_UNTRACKED,
    WATCHER_STATUS_TRACKED,
    WATCHER_STATUS_REMOVED,
    WATCHER_STATUS_DIRECTORY,
} watcher_path_status_t;

static bool watcher_temporary_parent(char *path) {
    char *leaf = path ? strrchr(path, '/') : NULL;
    if (!leaf) {
        return false;
    }
    *leaf = '\0';
    bool temporary = cbm_discover_is_temporary_path(path);
    *leaf = '/';
    return temporary;
}

static bool path_has_prefix(const char *path, const char *prefix, size_t length) {
#ifdef _WIN32
    return _strnicmp(path, prefix, length) == 0;
#else
    return strncmp(path, prefix, length) == 0;
#endif
}

static bool watcher_child_worktree_path(const project_state_t *project, const char *path) {
    for (int i = 0; i < project->verified_worktree_count; i++) {
        const char *child = project->repositories[i]->root_path + project->worktree_relative_offset;
        size_t length = strlen(child);
        if (strncmp(path, child, length) == 0 && (path[length] == '\0' || path[length] == '/')) {
            return true;
        }
    }
    return false;
}

static bool watcher_excluded_path(watcher_ignore_t *ignore, char *path,
                                  watcher_path_status_t path_status) {
    size_t len = strlen(CBM_ARTIFACT_DIR);
    if (strncmp(path, CBM_ARTIFACT_DIR, len) == 0 && (path[len] == '/' || !path[len])) {
        return true;
    }
    return ignore->watcher->require_git_roots &&
           (watcher_temporary_parent(path) || watcher_child_worktree_path(ignore->project, path) ||
            (path_status == WATCHER_STATUS_DIRECTORY && cbm_discover_is_temporary_path(path)));
}

static bool watcher_path_relevance(watcher_ignore_t *ignore, char *path,
                                   watcher_path_status_t path_status, bool *relevant) {
    *relevant = path && !watcher_excluded_path(ignore, path, path_status);
    if (!*relevant || !ignore->program) {
        return true;
    }
#ifdef _WIN32
    /* A removed path's previous worktree spelling cannot be checked. */
    if (path_status == WATCHER_STATUS_REMOVED) {
        return true;
    }
#endif
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    bool control =
        cbm_is_semantic_control_file(name == path, name) || strcmp(name, ".gitmodules") == 0;
    /* A directory exclusion prunes discovery before it can visit the leaf.
     * Check each ancestor, including for deleted paths with no metadata. */
    char *slash = strchr(path, '/');
    for (;;) {
        if (!slash && control) {
            return true;
        }
        if (slash) {
            *slash = '\0';
        }
        size_t len = slash ? (size_t)(slash - path) : strlen(path);
        bool is_dir = slash != NULL || path_status == WATCHER_STATUS_DIRECTORY;
        cbm_ignore_decision_t decision;
        cbm_ignore_checked_status_t status = cbm_ignore_checked_match(
            ignore->owner, ignore->program, path, len, is_dir, &ignore->control, &decision, NULL);
        bool ignored = status == CBM_IGNORE_CHECKED_OK && decision == CBM_IGNORE_IGNORED;
#ifdef _WIN32
        /* Untracked paths in porcelain already have the worktree spelling. */
        ignored = ignored && (path_status == WATCHER_STATUS_UNTRACKED ||
                              watcher_verify_ignored_case(ignore, path, len, is_dir));
#endif
        if (slash) {
            *slash = '/';
        }
        if (status != CBM_IGNORE_CHECKED_OK) {
            return false;
        }
        *relevant = !ignored;
        if (!*relevant || !slash || slash[1] == '\0') {
            return true;
        }
        slash = strchr(slash + 1, '/');
    }
}

#define WATCHER_GIT_OID_HEADER "# branch.oid "
#define WATCHER_GIT_BRANCH_HEADER "# branch.head "
enum {
    WATCHER_OID_HEADER_LEN = sizeof(WATCHER_GIT_OID_HEADER) - WATCHER_NUL_SIZE,
    WATCHER_BRANCH_HEADER_LEN = sizeof(WATCHER_GIT_BRANCH_HEADER) - WATCHER_NUL_SIZE,
    WATCHER_V2_HEADER_SPACE = 1,
    WATCHER_V2_HEADER_STUB_LEN = 2,
};

static uint64_t fold_branch_name(const char *name, size_t len) {
    static const char prefix[] = "refs/heads/";
    return sig_fold(sig_fold(SIG_FNV_OFFSET, prefix, sizeof(prefix) - WATCHER_NUL_SIZE), name, len);
}

/* A ref in a v2 header can be longer than a path. Never truncate OIDs or paths. */
static int read_long_status_header(FILE *file, char *token, size_t len, int c,
                                   uint64_t *long_branch) {
    if (!long_branch || token[0] != '#' || token[WATCHER_V2_HEADER_SPACE] != ' ' ||
        memcmp(token, WATCHER_GIT_OID_HEADER, WATCHER_OID_HEADER_LEN) == 0) {
        return WATCHER_STATUS_INVALID;
    }
    bool is_branch = memcmp(token, WATCHER_GIT_BRANCH_HEADER, WATCHER_BRANCH_HEADER_LEN) == 0;
    uint64_t h = is_branch ? fold_branch_name(token + WATCHER_BRANCH_HEADER_LEN,
                                              len - WATCHER_BRANCH_HEADER_LEN)
                           : 0;
    do {
        if (is_branch) {
            unsigned char byte = (unsigned char)c;
            h = sig_fold(h, &byte, sizeof(byte));
        }
        c = fgetc(file);
    } while (c != EOF && c != '\0');
    if (c != '\0') {
        return WATCHER_STATUS_INVALID;
    }
    if (is_branch) {
        *long_branch = branch_sig_nonzero(h);
    }
    token[WATCHER_V2_HEADER_STUB_LEN] = '\0';
    return WATCHER_STATUS_TOKEN;
}

/* 1: complete token, 0: end of stream, -1: failed or malformed capture. */
static int read_status_token(FILE *file, char *token, size_t capacity, uint64_t *long_branch) {
    size_t len = 0;
    int c;
    if (long_branch) {
        *long_branch = 0;
    }
    while ((c = fgetc(file)) != EOF && c != '\0') {
        if (len + WATCHER_NUL_SIZE == capacity) {
            return read_long_status_header(file, token, len, c, long_branch);
        }
        token[len++] = (char)c;
    }
    token[len] = '\0';
    if (c == EOF) {
        return len == 0 && !ferror(file) ? 0 : WATCHER_STATUS_INVALID;
    }
    return len > 0 ? WATCHER_STATUS_TOKEN : WATCHER_STATUS_INVALID;
}

/* Normalize the v2 record to the v1 status bytes and destination pathname.
 * Skip only delimited metadata, leaving spaces and newlines in paths intact. */
static bool watcher_status_v2_entry(char *entry) {
    int fields;
    switch (entry[0]) {
    case '1':
        fields = 6;
        break;
    case '2':
        fields = 7;
        break;
    case 'u':
        fields = 8;
        break;
    case '?':
        if (entry[1] != ' ' || !entry[2] || strlen(entry + 2) >= CBM_SZ_4K) {
            return false;
        }
        memmove(entry + 3, entry + 2, strlen(entry + 2) + 1);
        entry[1] = '?';
        entry[2] = ' ';
        return true;
    default:
        return false;
    }

    if (strlen(entry) < 5 || entry[1] != ' ' || entry[4] != ' ' || !strchr(".MADRCUT", entry[2]) ||
        !strchr(".MADRCUT", entry[3])) {
        return false;
    }
    bool paired = entry[2] == 'R' || entry[2] == 'C' || entry[3] == 'R' || entry[3] == 'C';
    if (paired != (entry[0] == '2')) {
        return false;
    }
    const char *path = entry + 5;
    for (int i = 0; i < fields; i++) {
        const char *end = strchr(path, ' ');
        if (!end || end == path) {
            return false;
        }
        path = end + 1;
    }
    size_t len = strlen(path);
    if (len == 0 || len >= CBM_SZ_4K) {
        return false;
    }
    entry[0] = entry[2] == '.' ? ' ' : entry[2];
    entry[1] = entry[3] == '.' ? ' ' : entry[3];
    entry[2] = ' ';
    memmove(entry + 3, path, len + 1);
    return true;
}

static bool watcher_fold_branch_header(const char *entry, char *head, bool *have_head,
                                       uint64_t *branch, uint64_t long_branch) {
    if (strncmp(entry, WATCHER_GIT_OID_HEADER, WATCHER_OID_HEADER_LEN) == 0) {
        const char *oid = entry + WATCHER_OID_HEADER_LEN;
        size_t len = strlen(oid);
        if (*have_head) {
            return false;
        }
        if (strcmp(oid, "(initial)") == 0) {
            head[0] = '\0';
        } else if ((len == WATCHER_SHA1_HEX || len == WATCHER_SHA256_HEX) &&
                   strspn(oid, "0123456789abcdef") == len) {
            memcpy(head, oid, len + WATCHER_NUL_SIZE);
        } else {
            return false;
        }
        *have_head = true;
    } else if (long_branch ||
               strncmp(entry, WATCHER_GIT_BRANCH_HEADER, WATCHER_BRANCH_HEADER_LEN) == 0) {
        const char *name = entry + WATCHER_BRANCH_HEADER_LEN;
        if (*branch || (!long_branch && !name[0])) {
            return false;
        }
        if (long_branch) {
            *branch = long_branch;
        } else if (strcmp(name, "(detached)") == 0 || strcmp(name, "(NULL)") == 0) {
            /* A real branch can have the same name as a Git placeholder. */
            *branch = BRANCH_NEEDS_CONFIRMATION;
        } else {
            *branch = branch_sig_nonzero(fold_branch_name(name, strlen(name)));
        }
    }
    return true;
}

typedef struct watcher_submodule {
    struct watcher_submodule *next;
    uint64_t signature;
    size_t parent_len;
    bool registered;
    bool checked_out;
    char index_oid[CBM_SZ_128];
    char path[];
} watcher_submodule_t;

typedef struct {
    project_state_t *state;
    watcher_ignore_t *ignore;
    uint64_t hash;
    uint64_t submodule_sig;
    uint64_t checkouts;
    bool any;
    bool incomplete_gitlinks;
    char previous_js[CBM_SZ_4K];
    watcher_submodule_t *submodules;
    watcher_submodule_t *sampled;
    int64_t admission_ns;
    int admissions;
} watcher_status_scan_t;

static void watcher_free_modules(watcher_submodule_t *list) {
    while (list) {
        watcher_submodule_t *entry = list;
        list = entry->next;
        cbm_free(CBM_MEM_CLASS_OTHER, entry);
    }
}

static bool watcher_prefix_submodule_path(const char *module, char **path, char *full_path) {
    if (module && *path) {
        int n = snprintf(full_path, CBM_SZ_4K, "%s/%s", module, *path);
        if (n <= 0 || (size_t)n >= CBM_SZ_4K) {
            return false;
        }
        *path = full_path;
    }
    return true;
}

static watcher_submodule_t *watcher_find_submodule(watcher_submodule_t *list, const char *path) {
    for (watcher_submodule_t *item = list; item; item = item->next) {
        if (strcmp(item->path, path) == 0) {
            return item;
        }
    }
    return NULL;
}

static bool watcher_queue_submodule(watcher_status_scan_t *scan, const char *module,
                                    const char *path, const char *index_oid) {
    /* A conflicted gitlink can have several adjacent index stages. */
    if (scan->submodules && strcmp(scan->submodules->path, path) == 0) {
        return true;
    }
    size_t len = strlen(path) + WATCHER_NUL_SIZE;
    watcher_submodule_t *item = cbm_alloc(CBM_MEM_CLASS_OTHER, sizeof(*item) + len);
    if (!item) {
        return false;
    }
    item->parent_len = module ? strlen(module) + SKIP_ONE : 0;
    item->signature = 0;
    item->checked_out = false;
    item->registered = false;
    (void)snprintf(item->index_oid, sizeof(item->index_oid), "%s", index_oid);
    memcpy(item->path, path, len);
    item->next = scan->submodules;
    scan->submodules = item;
    return true;
}

static bool watcher_fold_status_entry(watcher_status_scan_t *scan, const char *module, char *entry,
                                      char *origin, bool submodule) {
    const char *repo_prefix = module ? "" : scan->state->repo_prefix;
    char *destination = project_relative_path(repo_prefix, entry + WATCHER_STATUS_PATH_OFFSET);
    char *source = origin ? project_relative_path(repo_prefix, origin) : NULL;
    char full_destination[CBM_SZ_4K];
    char full_source[CBM_SZ_4K];
    if (!watcher_prefix_submodule_path(module, &destination, full_destination) ||
        !watcher_prefix_submodule_path(module, &source, full_source)) {
        return false;
    }
    bool destination_relevant;
    bool source_relevant;
    watcher_path_status_t path_status = WATCHER_STATUS_TRACKED;
    if (entry[0] == '?' && entry[WATCHER_STATUS_Y] == '?') {
        path_status = WATCHER_STATUS_UNTRACKED;
    } else if (entry[0] == 'D' || entry[WATCHER_STATUS_Y] == 'D') {
        path_status = WATCHER_STATUS_REMOVED;
    }
    if (!watcher_path_relevance(scan->ignore, destination, path_status, &destination_relevant) ||
        !watcher_path_relevance(scan->ignore, source, WATCHER_STATUS_REMOVED, &source_relevant)) {
        return false;
    }
    if (!destination_relevant && !source_relevant) {
        return true;
    }
    scan->any = true;
    if (module) {
        scan->hash = sig_fold(scan->hash, module, strlen(module) + WATCHER_NUL_SIZE);
    }
    scan->hash = sig_fold(scan->hash, entry, strlen(entry) + WATCHER_NUL_SIZE);
    bool directory = false;
    if (destination_relevant) {
        scan->hash = sig_fold_path_stat(scan->hash, destination, &directory, scan->state);
        if (path_status == WATCHER_STATUS_UNTRACKED && !directory &&
            !watcher_js_package_stamps(&scan->hash, scan->state, destination, scan->previous_js)) {
            return false;
        }
    }
    if (origin) {
        scan->hash = sig_fold(scan->hash, origin, strlen(origin) + WATCHER_NUL_SIZE);
    }
    return !submodule || !directory || watcher_find_submodule(scan->submodules, destination) ||
           watcher_queue_submodule(scan, module, destination, "");
}

static bool watcher_fold_status_record(FILE *file, watcher_status_scan_t *scan, const char *module,
                                       char *entry, bool v2, bool listed_gitlinks) {
    /* v2 names gitlinks. v1 needs the path metadata to identify directories. */
    bool submodule =
        !listed_gitlinks && entry[0] != '?' &&
        (!v2 || (strlen(entry) > WATCHER_V2_SUB_OFFSET && entry[WATCHER_V2_SUB_OFFSET] == 'S'));
    enum { STATUS_PATH_SEPARATOR = 2 };
    if ((v2 && !watcher_status_v2_entry(entry)) || strlen(entry) <= WATCHER_STATUS_PATH_OFFSET ||
        entry[STATUS_PATH_SEPARATOR] != ' ') {
        return false;
    }
    char origin[CBM_SZ_4K];
    char y = entry[WATCHER_STATUS_Y];
    bool paired = entry[0] == 'R' || entry[0] == 'C' || y == 'R' || y == 'C';
    if (paired && read_status_token(file, origin, sizeof(origin), NULL) != WATCHER_STATUS_TOKEN) {
        return false;
    }
    return watcher_fold_status_entry(scan, module, entry, paired ? origin : NULL, submodule);
}

static bool watcher_fold_status(FILE *file, watcher_status_scan_t *scan, const char *module,
                                bool listed_gitlinks, char *head, uint64_t *branch) {
    /* An unmerged v2 record can include three 64-hex object IDs, plus modes. */
    char entry[CBM_SZ_4K + CBM_SZ_256] = {0};
    bool have_head = false;
    uint64_t branch_sig = 0;
    uint64_t long_branch = 0;
    bool read_entries = false;
    int rc;
    size_t capacity = head ? sizeof(entry) : CBM_SZ_4K + WATCHER_STATUS_PATH_OFFSET;
    while ((rc = read_status_token(file, entry, capacity,
                                   head && !read_entries ? &long_branch : NULL)) > 0) {
        if (watcher_ignore_cancelled(scan->ignore)) {
            return false;
        }
        if (head && entry[0] == '#') {
            if (read_entries || entry[WATCHER_V2_HEADER_SPACE] != ' ' ||
                !watcher_fold_branch_header(entry, head, &have_head, &branch_sig, long_branch)) {
                return false;
            }
            continue;
        }
        read_entries = true;
        if ((head && !have_head) ||
            !watcher_fold_status_record(file, scan, module, entry, head != NULL, listed_gitlinks)) {
            return false;
        }
    }
    if (branch) {
        *branch = branch_sig;
    }
    return rc == 0 && (!head || (have_head && branch_sig));
}

static watcher_git_status_t watcher_capture_status(cbm_watcher_t *w, project_state_t *state,
                                                   const char *root, bool submodule, bool combined,
                                                   uint64_t deadline_ms,
                                                   watcher_git_output_t *output) {
    enum { STATUS_ARGV_CAPACITY = 24 };
    const char *prefix[] = {
        "git", "--no-optional-locks", "-c", "status.showStash=false", "-C", root,
    };
    const char *argv[STATUS_ARGV_CAPACITY];
    memcpy(argv, prefix, sizeof(prefix));
    size_t n = sizeof(prefix) / sizeof(prefix[0]);
    if (submodule) {
        /* Disappearing gitfiles must not make Git silently inspect the parent. */
        argv[n++] = "--git-dir=.git";
        argv[n++] = "--work-tree=.";
    }
    argv[n++] = "status";
    argv[n++] = combined ? "--porcelain=v2" : "--porcelain";
    if (combined) {
        argv[n++] = "--branch";
        argv[n++] = "--no-ahead-behind";
    }
    argv[n++] = "--ignore-submodules=none";
    argv[n++] = "-uall";
    argv[n++] = "-z";
    argv[n++] = "--";
    argv[n++] = ".";
    argv[n++] = ":(exclude)" CBM_ARTIFACT_DIR;
    argv[n] = NULL;
    return watcher_git_run_until(w, state, argv, WATCHER_GIT_OUTPUT_MAX, deadline_ms, output);
}

static bool watcher_status_needs_legacy(watcher_git_status_t status,
                                        const watcher_git_output_t *output) {
    /* A verbose v2 stream can reach the limit before v1 does. */
    return status == WATCHER_GIT_OUTPUT_LIMIT ||
           (status == WATCHER_GIT_COMMAND_FAILED && output->exit_code == WATCHER_GIT_USAGE_EXIT);
}

static const char watcher_gitlink_pathspec_prefix[] = ":(top,literal)";

typedef struct {
    const char *const *entries;
    size_t count;
} watcher_gitlink_paths_t;

static bool watcher_gitlink_in_batch(watcher_gitlink_paths_t batch, const char *path) {
    for (size_t i = 0; i < batch.count; i++) {
        if (strcmp(batch.entries[i] + sizeof(watcher_gitlink_pathspec_prefix) - WATCHER_NUL_SIZE,
                   path) == 0) {
            return true;
        }
    }
    return batch.count == 0;
}

static bool watcher_merge_gitlink(watcher_status_scan_t *scan, const char *module, const char *path,
                                  const char *oid, bool selected) {
    /* The complete listing groups conflicted stages. Fallback may also merge porcelain. */
    watcher_submodule_t *existing =
        selected ? watcher_find_submodule(scan->submodules, path) : NULL;
    if (!existing) {
        return watcher_queue_submodule(scan, module, path, oid);
    }
    if (*oid) {
        (void)snprintf(existing->index_oid, sizeof(existing->index_oid), "%s", oid);
    }
    return true;
}

static bool watcher_read_gitlink(watcher_status_scan_t *scan, const char *module, char *entry,
                                 watcher_gitlink_paths_t batch) {
    static const char mode[] = "160000 ";
    size_t mode_len = sizeof(mode) - WATCHER_NUL_SIZE;
    if (strncmp(entry, mode, mode_len) != 0) {
        return true;
    }
    char *oid = entry + mode_len;
    size_t oid_len = strspn(oid, "0123456789abcdef");
    char *separator = oid + oid_len;
    if ((oid_len != WATCHER_SHA1_HEX && oid_len != WATCHER_SHA256_HEX) || *separator != ' ') {
        return false;
    }
    enum { GITLINK_STAGE = 1, GITLINK_TAB, GITLINK_PATH };
    char stage = separator[GITLINK_STAGE];
    if (stage < '0' || stage > '3' || separator[GITLINK_TAB] != '\t' || !separator[GITLINK_PATH]) {
        return false;
    }
    char *index_path = separator + GITLINK_PATH;
    if (!watcher_gitlink_in_batch(batch, index_path)) {
        return true;
    }
    *separator = '\0';
    const char *repo_prefix = module ? "" : scan->state->repo_prefix;
    char *path = project_relative_path(repo_prefix, index_path);
    char full_path[CBM_SZ_4K];
    bool relevant;
    return watcher_prefix_submodule_path(module, &path, full_path) &&
           watcher_path_relevance(scan->ignore, path, WATCHER_STATUS_DIRECTORY, &relevant) &&
           (!relevant ||
            watcher_merge_gitlink(scan, module, path, stage == '0' ? oid : "", batch.count != 0));
}

static watcher_git_status_t watcher_parse_gitlinks(watcher_status_scan_t *scan, const char *module,
                                                   watcher_git_output_t *output,
                                                   watcher_gitlink_paths_t batch) {
    FILE *file = watcher_git_output_reader(output);
    bool parsed = false;
    if (file) {
        char entry[CBM_SZ_4K + CBM_SZ_128] = {0};
        int rc;
        while ((rc = read_status_token(file, entry, sizeof(entry), NULL)) > 0) {
            if (watcher_ignore_cancelled(scan->ignore) ||
                !watcher_read_gitlink(scan, module, entry, batch)) {
                break;
            }
        }
        parsed = watcher_git_output_close(file) && rc == 0;
    }
    watcher_git_output_cleanup(output);
    return parsed ? WATCHER_GIT_OK : WATCHER_GIT_SUPERVISION_FAILED;
}

static watcher_git_status_t watcher_submodule_root(project_state_t *state, const char *relative,
                                                   char worktree[CBM_SZ_4K]);

static bool watcher_valid_relative_path(const char *path) {
    size_t length = strlen(path);
    if (!length || length >= CBM_SZ_4K) {
        return false;
    }
#ifdef _WIN32
    if (strpbrk(path, "\\:")) {
        return false;
    }
#endif
    do {
        size_t size = strcspn(path, "/");
        if (!size || (size == strlen(".") && *path == '.') ||
            (size == strlen("..") && memcmp(path, "..", size) == 0)) {
            return false;
        }
        path += size;
    } while (*path++);
    return true;
}

enum { WATCHER_GITLINK_BATCH_MAX = 64, WATCHER_GITLINK_STAGE_ARGV = 11 };

static watcher_git_status_t watcher_capture_gitlinks(watcher_status_scan_t *scan, const char *root,
                                                     const char *module,
                                                     watcher_gitlink_paths_t batch,
                                                     watcher_git_output_t *output) {
    const char *argv[WATCHER_GITLINK_STAGE_ARGV + WATCHER_GITLINK_BATCH_MAX];
    size_t n = 0;
    argv[n++] = "git";
    argv[n++] = "-C";
    argv[n++] = root;
    if (module) {
        argv[n++] = "--git-dir=.git";
        argv[n++] = "--work-tree=.";
    }
    argv[n++] = "ls-files";
    argv[n++] = "--stage";
    argv[n++] = "--full-name";
    argv[n++] = "-z";
    argv[n++] = "--";
    for (size_t i = 0; i < batch.count; i++) {
        argv[n++] = batch.entries[i];
    }
    if (!batch.count) {
        argv[n++] = ".";
    }
    argv[n] = NULL;
    return watcher_git_run_until(scan->ignore->watcher, scan->state, argv,
                                 batch.count ? CBM_SZ_64K : WATCHER_GIT_OUTPUT_MAX,
                                 scan->ignore->control.deadline_ms, output);
}

static watcher_git_status_t watcher_read_gitlink_batch(watcher_status_scan_t *scan,
                                                       const char *root, const char *module,
                                                       watcher_gitlink_paths_t batch) {
    watcher_git_output_t output;
    watcher_git_status_t status = watcher_capture_gitlinks(scan, root, module, batch, &output);
    if (status != WATCHER_GIT_OK) {
        return status == WATCHER_GIT_COMMAND_FAILED ? WATCHER_GIT_SUPERVISION_FAILED : status;
    }
    return watcher_parse_gitlinks(scan, module, &output, batch);
}

static watcher_git_status_t watcher_probe_gitlinks(watcher_status_scan_t *scan, const char *root,
                                                   const char *module,
                                                   watcher_gitlink_paths_t batch) {
    if (!batch.count) {
        return WATCHER_GIT_OK;
    }
    watcher_git_status_t status = watcher_read_gitlink_batch(scan, root, module, batch);
    if (status != WATCHER_GIT_OUTPUT_LIMIT) {
        return status;
    }
    /* A configured ordinary directory may exhaust the batch. Isolate each candidate. */
    enum { SINGLE_PATH = 1 };
    if (batch.count == SINGLE_PATH) {
        scan->incomplete_gitlinks = true;
        return WATCHER_GIT_OK;
    }
    for (size_t i = 0; i < batch.count; i++) {
        watcher_gitlink_paths_t one = {.entries = batch.entries + i, .count = SINGLE_PATH};
        status = watcher_read_gitlink_batch(scan, root, module, one);
        if (status == WATCHER_GIT_OUTPUT_LIMIT) {
            scan->incomplete_gitlinks = true;
        } else if (status != WATCHER_GIT_OK) {
            return status;
        }
    }
    return WATCHER_GIT_OK;
}

typedef struct {
    char bytes[CBM_SZ_8K];
    const char *entries[WATCHER_GITLINK_BATCH_MAX];
    size_t used;
    size_t count;
} watcher_gitlink_batch_t;

static watcher_git_status_t watcher_add_gitlink_path(watcher_status_scan_t *scan, const char *root,
                                                     const char *module, char *path,
                                                     watcher_gitlink_batch_t *batch) {
    if (!path || !watcher_valid_relative_path(path)) {
        return WATCHER_GIT_OK;
    }
    char *relative = project_relative_path(module ? "" : scan->state->repo_prefix, path);
    char full_path[CBM_SZ_4K];
    if (!watcher_prefix_submodule_path(module, &relative, full_path) || !relative) {
        return WATCHER_GIT_OK;
    }
    char worktree[CBM_SZ_4K];
    watcher_git_status_t status = watcher_submodule_root(scan->state, relative, worktree);
    if (status != WATCHER_GIT_OK) {
        return status == WATCHER_GIT_COMMAND_FAILED ? WATCHER_GIT_OK : status;
    }

    size_t bytes = sizeof(watcher_gitlink_pathspec_prefix) + strlen(path);
    if (batch->count == WATCHER_GITLINK_BATCH_MAX || bytes > sizeof(batch->bytes) - batch->used) {
        status = watcher_probe_gitlinks(
            scan, root, module,
            (watcher_gitlink_paths_t){.entries = batch->entries, .count = batch->count});
        if (status != WATCHER_GIT_OK) {
            return status;
        }
        batch->used = 0;
        batch->count = 0;
    }
    char *pathspec = batch->bytes + batch->used;
    (void)snprintf(pathspec, bytes, "%s%s", watcher_gitlink_pathspec_prefix, path);
    batch->entries[batch->count++] = pathspec;
    batch->used += bytes;
    return WATCHER_GIT_OK;
}

/* Config is only a source of candidates. Revalidate remembered paths against
 * the current index when the working copy of .gitmodules cannot be read. */
static watcher_git_status_t watcher_retry_gitlinks(watcher_status_scan_t *scan, const char *root,
                                                   const char *module) {
    size_t prefix = module ? strlen(module) + SKIP_ONE : 0;
    watcher_gitlink_batch_t batch = {0};
    for (watcher_submodule_t *item = scan->state->modules; item; item = item->next) {
        if (item->parent_len != prefix ||
            (module && strncmp(module, item->path, prefix - SKIP_ONE) != 0)) {
            continue;
        }
        char path[CBM_SZ_4K];
        int n = snprintf(path, sizeof(path), "%s%s", module ? "" : scan->state->repo_prefix,
                         item->path + prefix);
        if (n <= 0 || (size_t)n >= sizeof(path)) {
            continue;
        }
        watcher_git_status_t status = watcher_add_gitlink_path(scan, root, module, path, &batch);
        if (status != WATCHER_GIT_OK) {
            return status;
        }
    }
    return watcher_probe_gitlinks(
        scan, root, module,
        (watcher_gitlink_paths_t){.entries = batch.entries, .count = batch.count});
}

static watcher_git_status_t watcher_configured_gitlinks(watcher_status_scan_t *scan,
                                                        const char *root, const char *module) {
    /* Git resolves --file after changing directory with -C. */
    char gitmodules[CBM_SZ_4K];
    int n = snprintf(gitmodules, sizeof(gitmodules), "%s.gitmodules",
                     module ? "" : scan->state->repo_cdup);
    if (n <= 0 || (size_t)n >= sizeof(gitmodules)) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    const char *argv[] = {"git",    "-C",     root,       "config",       "--no-includes",
                          "--null", "--file", gitmodules, "--get-regexp", "^submodule\\..*\\.path$",
                          NULL};
    watcher_git_output_t output;
    watcher_git_status_t status =
        watcher_git_run_until(scan->ignore->watcher, scan->state, argv, WATCHER_GIT_OUTPUT_MAX,
                              scan->ignore->control.deadline_ms, &output);
    enum { CONFIG_NO_MATCH = 1, CONFIG_INVALID = 3, CONFIG_FATAL = 128 };
    if (status == WATCHER_GIT_COMMAND_FAILED && output.exit_code == CONFIG_NO_MATCH) {
        return WATCHER_GIT_OK;
    }
    if (status == WATCHER_GIT_OUTPUT_LIMIT ||
        (status == WATCHER_GIT_COMMAND_FAILED &&
         (output.exit_code == CONFIG_INVALID || output.exit_code == CONFIG_FATAL))) {
        scan->incomplete_gitlinks = true;
        return watcher_retry_gitlinks(scan, root, module);
    }
    if (status != WATCHER_GIT_OK) {
        return status == WATCHER_GIT_COMMAND_FAILED ? WATCHER_GIT_SUPERVISION_FAILED : status;
    }
    FILE *file = watcher_git_output_reader(&output);
    if (!file) {
        watcher_git_output_cleanup(&output);
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    watcher_gitlink_batch_t batch = {0};
    char record[CBM_SZ_16K];
    int token = 0;
    while (status == WATCHER_GIT_OK &&
           (token = read_status_token(file, record, sizeof(record), NULL)) > 0) {
        if (watcher_ignore_cancelled(scan->ignore)) {
            status = WATCHER_GIT_CANCELLED;
        } else if (cbm_now_ms() >= scan->ignore->control.deadline_ms) {
            status = WATCHER_GIT_DEADLINE;
        } else {
            char *value = strchr(record, '\n');
            status = watcher_add_gitlink_path(scan, root, module,
                                              value ? value + sizeof(char) : NULL, &batch);
        }
    }
    bool closed = watcher_git_output_close(file);
    watcher_git_output_cleanup(&output);
    if (!closed) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    scan->incomplete_gitlinks |= token < 0;
    return status == WATCHER_GIT_OK
               ? watcher_probe_gitlinks(
                     scan, root, module,
                     (watcher_gitlink_paths_t){.entries = batch.entries, .count = batch.count})
               : status;
}

static watcher_git_status_t watcher_list_submodules(watcher_status_scan_t *scan, const char *root,
                                                    const char *module, bool *listed) {
    *listed = false;
    char gitmodules[CBM_SZ_4K];
    int n = snprintf(gitmodules, sizeof(gitmodules), "%s/%s.gitmodules", root,
                     module ? "" : scan->state->repo_cdup);
    if (n <= 0 || (size_t)n >= sizeof(gitmodules)) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    cbm_path_info_t info;
    int rc = cbm_path_info_utf8(gitmodules, &info);
    if (rc == CBM_PATH_INFO_ABSENT ||
        (rc == CBM_PATH_INFO_OK && (!info.is_regular || info.is_symlink))) {
        return WATCHER_GIT_OK;
    }
    if (rc != CBM_PATH_INFO_OK) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }

    /* A nested checkout's ignore settings can hide it from the parent's porcelain. */
    if (!module && (scan->state->oversized_stage || scan->state->sparse_paths)) {
        return WATCHER_GIT_OUTPUT_LIMIT;
    }
    watcher_git_output_t output;
    watcher_gitlink_paths_t all = {0};
    watcher_git_status_t status = watcher_capture_gitlinks(scan, root, module, all, &output);
    if (status == WATCHER_GIT_OUTPUT_LIMIT && !module) {
        scan->state->oversized_stage = true;
    }
    if (status != WATCHER_GIT_OK) {
        return status == WATCHER_GIT_COMMAND_FAILED ? WATCHER_GIT_SUPERVISION_FAILED : status;
    }
    status = watcher_parse_gitlinks(scan, module, &output, all);
    *listed = status == WATCHER_GIT_OK;
    return status;
}

static watcher_git_status_t watcher_submodule_root(project_state_t *state, const char *relative,
                                                   char worktree[CBM_SZ_4K]) {
    char root[CBM_SZ_4K];
    char actual[CBM_SZ_4K];
    char marker[CBM_SZ_4K];
    if (!cbm_canonical_path(state->root_path, root, sizeof(root))) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
#ifdef _WIN32
    cbm_normalize_path_sep(root);
#endif
    size_t len = strlen(root);
    const char *slash = root[len - sizeof(char)] == '/' ? "" : "/";
    int n = snprintf(worktree, CBM_SZ_4K, "%s%s%s", root, slash, relative);
    if (n <= 0 || (size_t)n >= CBM_SZ_4K) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    cbm_path_info_t info;
    int rc = cbm_path_info_utf8(worktree, &info);
    if (rc == CBM_PATH_INFO_ABSENT ||
        (rc == CBM_PATH_INFO_OK && (!info.is_directory || info.is_symlink))) {
        return WATCHER_GIT_COMMAND_FAILED;
    }
    if (rc != CBM_PATH_INFO_OK || !cbm_canonical_path(worktree, actual, sizeof(actual))) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
#ifdef _WIN32
    cbm_normalize_path_sep(actual);
#endif
    /* Neither the worktree nor an ancestor may redirect the scan. */
    if (!path_has_prefix(actual, worktree, strlen(worktree) + WATCHER_NUL_SIZE)) {
        return WATCHER_GIT_COMMAND_FAILED;
    }
    (void)snprintf(worktree, CBM_SZ_4K, "%s", actual);
    n = snprintf(marker, sizeof(marker), "%s/.git", worktree);
    if (n <= 0 || (size_t)n >= sizeof(marker)) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    rc = cbm_path_info_utf8(marker, &info);
    if (rc == CBM_PATH_INFO_ABSENT ||
        (rc == CBM_PATH_INFO_OK && (info.is_symlink || (!info.is_directory && !info.is_regular)))) {
        return WATCHER_GIT_COMMAND_FAILED;
    }
    return rc == CBM_PATH_INFO_OK ? WATCHER_GIT_OK : WATCHER_GIT_SUPERVISION_FAILED;
}

static bool repository_already_watched(cbm_watcher_t *w, const char *path);

static bool watcher_module_allowed(char *path) {
    if (!watcher_valid_relative_path(path)) {
        return false;
    }
    for (;;) {
        char *slash = strchr(path, '/');
        if (slash) {
            *slash = '\0';
        }
        bool allowed = !cbm_discover_is_safety_core_directory(path);
        if (slash) {
            *slash = '/';
        }
        if (!slash || !allowed) {
            return allowed;
        }
        path = slash + SKIP_ONE;
    }
}

/* Each child applies its own ignore and workspace policies to the next level. */
static void watcher_admit_module(watcher_status_scan_t *scan, watcher_submodule_t *item,
                                 const char *worktree) {
    cbm_watcher_t *w = scan->ignore->watcher;
    if (!w->require_git_roots || item->parent_len || !item->index_oid[0] ||
        scan->ignore->rules_unavailable || scan->admissions >= REPOSITORY_DISCOVERY_LIMIT) {
        return;
    }
    if (scan->admission_ns < REPOSITORY_DISCOVERY_BUDGET_MS * US_PER_MS &&
        watcher_module_allowed(item->path)) {
        cbm_mutex_lock(&w->coordination_lock);
        watcher_submodule_t *old = watcher_find_submodule(scan->state->modules, item->path);
        /* An existing session watch may disappear when its owner disconnects. */
        if ((!old || !old->registered) && !watcher_ignore_cancelled(scan->ignore) &&
            w->repository_discovered && !repository_already_watched(w, worktree) &&
            cbm_git_is_project_root(worktree)) {
            scan->admissions++;
            int64_t start = now_ns();
            item->registered = w->repository_discovered(scan->state->project_name, worktree,
                                                        w->repository_context);
            scan->admission_ns += now_ns() - start;
        }
        cbm_mutex_unlock(&w->coordination_lock);
    }
}

static watcher_git_status_t watcher_complete_gitlinks(watcher_status_scan_t *scan, const char *root,
                                                      const char *module,
                                                      watcher_git_status_t status) {
    if (status == WATCHER_GIT_OUTPUT_LIMIT) {
        status = watcher_configured_gitlinks(scan, root, module);
    } else if (status != WATCHER_GIT_OK && status != WATCHER_GIT_CANCELLED) {
        scan->incomplete_gitlinks = true;
        status = watcher_retry_gitlinks(scan, root, module);
    }
    if (status == WATCHER_GIT_CANCELLED) {
        return status;
    }
    scan->incomplete_gitlinks |= status != WATCHER_GIT_OK;
    return WATCHER_GIT_OK;
}

static watcher_git_status_t watcher_fold_submodule(watcher_status_scan_t *scan,
                                                   watcher_submodule_t *item) {
    char worktree[CBM_SZ_4K];
    watcher_git_status_t status = watcher_submodule_root(scan->state, item->path, worktree);
    if (status != WATCHER_GIT_OK) {
        /* An uninitialized gitlink is already represented by the parent record. */
        return status == WATCHER_GIT_COMMAND_FAILED ? WATCHER_GIT_OK : status;
    }
    item->checked_out = true;
    bool listed_gitlinks;
    watcher_git_status_t links =
        watcher_list_submodules(scan, worktree, item->path, &listed_gitlinks);
    cbm_watcher_t *w = scan->ignore->watcher;
    watcher_git_output_t output;
    bool combined = true;
    uint64_t deadline = scan->ignore->control.deadline_ms;
    status = watcher_capture_status(w, scan->state, worktree, true, combined, deadline, &output);
    if (watcher_status_needs_legacy(status, &output)) {
        combined = false;
        status =
            watcher_capture_status(w, scan->state, worktree, true, combined, deadline, &output);
    }
    if (status != WATCHER_GIT_OK) {
        return status;
    }
    char head[CBM_SZ_128] = {0};
    FILE *file = watcher_git_output_reader(&output);
    bool parsed = file && watcher_fold_status(file, scan, item->path, listed_gitlinks,
                                              combined ? head : NULL, NULL);
    if (file) {
        parsed = watcher_git_output_close(file) && parsed;
    }
    watcher_git_output_cleanup(&output);
    if (!parsed) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    if (!combined) {
        status = git_head(w, scan->state, worktree, head, sizeof(head));
        if (status != WATCHER_GIT_OK && status != WATCHER_GIT_COMMAND_FAILED) {
            return status;
        }
    }
    /* Gitlink records in the parent report the saved OID, not the live one. */
    if (strcmp(item->index_oid, head) != 0) {
        scan->any = true;
        scan->hash = sig_fold(scan->hash, item->path, strlen(item->path) + WATCHER_NUL_SIZE);
        scan->hash = sig_fold(scan->hash, head, strlen(head) + WATCHER_NUL_SIZE);
    }
    watcher_admit_module(scan, item, worktree);
    return watcher_complete_gitlinks(scan, worktree, item->path, links);
}

/* Rotate the first checkout after a budget overrun so a slow prefix cannot
 * permanently starve its siblings. Newly discovered children follow their parent. */
static void watcher_rotate_modules(watcher_status_scan_t *scan) {
    watcher_submodule_t *head = scan->submodules;
    watcher_submodule_t *last = head;
    size_t count = SKIP_ONE;
    while (last->next) {
        last = last->next;
        count++;
    }
    size_t offset = scan->state->module_start % count;
    last->next = head;
    while (offset--) {
        last = last->next;
    }
    scan->submodules = last->next;
    last->next = NULL;
}

static watcher_git_status_t watcher_fold_submodules(watcher_status_scan_t *scan) {
    bool timed_out = false;
    if (scan->state->module_start && scan->submodules) {
        watcher_rotate_modules(scan);
    }
    while (scan->submodules) {
        if (cbm_now_ms() >= scan->ignore->control.deadline_ms) {
            scan->state->module_start++;
            return WATCHER_GIT_DEADLINE;
        }
        watcher_submodule_t *item = scan->submodules;
        scan->submodules = item->next;
        scan->hash = SIG_FNV_OFFSET;
        scan->previous_js[0] = '\0';
        scan->any = false;
        /* Leave time for siblings if this checkout's Git helper stalls. */
        uint64_t deadline = scan->ignore->control.deadline_ms;
        uint64_t slice = cbm_now_ms() + REPOSITORY_DISCOVERY_BUDGET_MS;
        if (scan->submodules && slice < deadline) {
            scan->ignore->control.deadline_ms = slice;
        }
        watcher_git_status_t status = watcher_fold_submodule(scan, item);
        timed_out |=
            status == WATCHER_GIT_DEADLINE || cbm_now_ms() >= scan->ignore->control.deadline_ms;
        scan->ignore->control.deadline_ms = deadline;
        if (status == WATCHER_GIT_OK) {
            item->signature = scan->any ? scan->hash : 0;
        } else if (status != WATCHER_GIT_CANCELLED) {
            watcher_submodule_t *previous =
                watcher_find_submodule(scan->state->modules, item->path);
            scan->incomplete_gitlinks = true;
            item->signature = previous ? previous->signature : 0;
            item->checked_out |= previous && previous->checked_out;
        } else {
            cbm_free(CBM_MEM_CLASS_OTHER, item);
            return status;
        }
        item->next = scan->sampled;
        scan->sampled = item;
    }
    if (timed_out || scan->admission_ns >= REPOSITORY_DISCOVERY_BUDGET_MS * US_PER_MS ||
        scan->admissions >= REPOSITORY_DISCOVERY_LIMIT) {
        scan->state->module_start++;
    } else {
        scan->state->module_start = 0;
    }
    return WATCHER_GIT_OK;
}

/* A failed sibling cannot suppress new observations from healthy checkouts.
 * Key each contribution by path so scan order and retry batches do not matter. */
static uint64_t watcher_merge_modules(watcher_status_scan_t *scan) {
    if (!scan->state->modules && !scan->sampled) {
        return 0;
    }
    cbm_watcher_t *w = scan->ignore->watcher;
    /* Pruning another project can flag a registered child for readmission. */
    cbm_mutex_lock(&w->coordination_lock);
    watcher_submodule_t *old = scan->state->modules;
    while (old) {
        watcher_submodule_t *next = old->next;
        watcher_submodule_t *current = old->registered || scan->incomplete_gitlinks
                                           ? watcher_find_submodule(scan->sampled, old->path)
                                           : NULL;
        if (scan->incomplete_gitlinks && !current) {
            old->next = scan->sampled;
            scan->sampled = old;
        } else {
            if (current) {
                current->registered |= old->registered;
            }
            cbm_free(CBM_MEM_CLASS_OTHER, old);
        }
        old = next;
    }
    scan->state->modules = scan->sampled;
    cbm_mutex_unlock(&w->coordination_lock);
    uint64_t hash = 0;
    for (watcher_submodule_t *item = scan->sampled; item; item = item->next) {
        if (item->checked_out) {
            scan->checkouts ^= sig_fold(SIG_FNV_OFFSET, item->path, strlen(item->path));
        }
        if (item->signature) {
            hash ^= sig_fold(item->signature, item->path, strlen(item->path));
        }
    }
    return hash;
}

static watcher_git_status_t watcher_scan_status(FILE *file, watcher_status_scan_t *scan, char *head,
                                                uint64_t *branch) {
    const char *root = scan->state->root_path;
    bool listed_gitlinks;
    watcher_git_status_t status = watcher_list_submodules(scan, root, NULL, &listed_gitlinks);
    if (!watcher_fold_status(file, scan, NULL, listed_gitlinks, head, branch)) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    uint64_t root_hash = scan->hash;
    bool root_any = scan->any;
    status = watcher_complete_gitlinks(scan, root, NULL, status);
    if (status == WATCHER_GIT_OK) {
        status = watcher_fold_submodules(scan);
    }
    if (status == WATCHER_GIT_DEADLINE) {
        status = WATCHER_GIT_OK;
        scan->incomplete_gitlinks = true;
    }
    scan->hash = root_hash;
    scan->any = root_any;
    return status;
}

/* Signature of the current dirty state: FNV-1a over the entries of
 * `git status --porcelain -uall -z` plus each listed path's metadata.
 * Includes .cbmignore bytes even when Git hides that file. Returns 0 for a
 * clean tree without .cbmignore. Two polls over an untouched tree yield
 * the same value; editing a dirty file, adding/removing one, or reverting
 * the tree to clean each yield a new one. -uall lists files inside
 * untracked directories individually (a nested addition under `?? dir/`
 * would otherwise be invisible); -z gives unquoted NUL-separated paths that
 * hash identically across polls and stat cleanly. */
static watcher_git_status_t git_worktree_signature(cbm_watcher_t *w, project_state_t *state,
                                                   uint64_t *signature_out, char *head,
                                                   uint64_t *branch, bool *retry_legacy) {
    if (!signature_out) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    *signature_out = 0;
    /* `-- .` scopes the report to the watched directory. Without it a project
     * watched at a sub-package of a monorepo reindexes whenever any SIBLING
     * package changes, because git reports the whole repository's dirty state
     * regardless of -C. Paths stay repository-relative either way, which is
     * why the parsed paths are mapped through repo_prefix.
     *
     * `:(exclude).codebase-memory` drops the indexer's OWN output. After every
     * publish the pipeline re-exports <root>/.codebase-memory/ whenever an
     * artifact already lives there (once persisted, or committed by the team
     * and checked out into every worktree). Folding that write into the
     * signature made each successful reindex look like a NEW dirty state on
     * the next poll, and the daemon re-triggered itself forever (#1953: reap
     * clean -> watcher.changed, 100+ times in 15 minutes, index workers
     * pinned). Nothing under that directory is ever an index input (discovery
     * skips it), so a change there can never require a reindex. The pathspec
     * is CWD-relative, so a project watched at a monorepo sub-package excludes
     * its own artifact directory; it is the same pathspec the exporter's
     * clean-tree probe uses, for the same reason. */
    watcher_git_output_t output;
    watcher_git_status_t status =
        watcher_capture_status(w, state, state->root_path, false, head != NULL, 0, &output);
    if (retry_legacy) {
        *retry_legacy = watcher_status_needs_legacy(status, &output);
    }
    if (status != WATCHER_GIT_OK) {
        return status;
    }
    FILE *fp = watcher_git_output_reader(&output);
    if (!fp) {
        watcher_git_output_cleanup(&output);
        return WATCHER_GIT_SUPERVISION_FAILED;
    }

    watcher_ignore_t ignore = {
        .control = {.deadline_ms = cbm_now_ms() + WATCHER_GIT_DEADLINE_MS,
                    .cancelled = watcher_ignore_cancelled,
                    .context = &ignore},
        .watcher = w,
        .project = state->owner ? state->owner : state,
    };
    watcher_status_scan_t scan = {.state = state, .ignore = &ignore, .hash = SIG_FNV_OFFSET};
    status = WATCHER_GIT_SUPERVISION_FAILED;
    if (watcher_load_ignore(state->root_path, &ignore, &scan.hash, &scan.any)) {
        uint64_t rules_hash = scan.hash;
        bool have_rules = scan.any;
        status = watcher_scan_status(fp, &scan, head, branch);
        if (status == WATCHER_GIT_SUPERVISION_FAILED && ignore.program &&
            !watcher_ignore_cancelled(&ignore) && cbm_now_ms() < ignore.control.deadline_ms &&
            !ferror(fp) && fseek(fp, 0, SEEK_SET) == 0) {
            /* An incomplete ignore evaluation cannot hide Git changes. */
            ignore.program = NULL;
            ignore.rules_unavailable = true;
            watcher_free_modules(scan.submodules);
            watcher_free_modules(scan.sampled);
            scan = (watcher_status_scan_t){
                .state = state, .ignore = &ignore, .hash = rules_hash, .any = have_rules};
            status = watcher_scan_status(fp, &scan, head, branch);
        }
    }
    if (!watcher_git_output_close(fp) || watcher_ignore_cancelled(&ignore)) {
        status = WATCHER_GIT_SUPERVISION_FAILED;
    }
    watcher_free_modules(scan.submodules);
    cbm_ignore_checked_free(ignore.owner);
    watcher_git_output_cleanup(&output);
    if (status == WATCHER_GIT_OK && branch && *branch == BRANCH_NEEDS_CONFIRMATION) {
        status = git_branch_signature(w, state, branch);
    }
    if (status != WATCHER_GIT_OK) {
        watcher_free_modules(scan.sampled);
        return status;
    }
    state->coarse_allow_prune &= !scan.incomplete_gitlinks;
    scan.submodule_sig = watcher_merge_modules(&scan);
    if (scan.submodule_sig) {
        scan.hash = sig_fold(scan.hash, &scan.submodule_sig, sizeof(scan.submodule_sig));
        scan.any = true;
    }
    /* Checking out an existing gitlink can leave both HEAD and porcelain unchanged. */
    if (state->checkout_sig != scan.checkouts) {
        state->checkout_sig = scan.checkouts;
        state->tracked_recursive = false;
    }
    if (scan.any) {
        *signature_out = scan.hash ? scan.hash : WATCHER_DIRTY_NONZERO;
    }
    return WATCHER_GIT_OK;
}

/* Keep the existing ls-files probe out of steady-state polls. Exclude
 * artifacts, ignored files and linked worktrees just as porcelain does. */
static bool watcher_filter_tracked(watcher_ignore_t *ignore, const char *root, char *paths,
                                   size_t size, int *count) {
    uint64_t hash = SIG_FNV_OFFSET;
    bool any = false;
    if (!watcher_load_ignore(root, ignore, &hash, &any)) {
        return false;
    }
    char *dest = paths;
    for (char *p = paths; p < paths + size;) {
        bool relevant;
        if (!*p || watcher_ignore_cancelled(ignore) ||
            !watcher_path_relevance(ignore, p, WATCHER_STATUS_TRACKED, &relevant)) {
            return false;
        }
        size_t len = strlen(p) + WATCHER_NUL_SIZE;
        if (relevant) {
            memmove(dest, p, len);
            dest += len;
        }
        (*count)++;
        p += len;
    }
    *dest = '\0';
    return true;
}

typedef struct {
    char *paths;
    size_t size;
    bool complete;
    bool reused;
} watcher_paths_t;

static watcher_git_status_t watcher_append_paths(watcher_paths_t *list,
                                                 watcher_git_output_t *output) {
    FILE *fp = watcher_git_output_reader(output);
    size_t size = output->size;
    char *paths =
        size <= WATCHER_GIT_OUTPUT_MAX - list->size
            ? cbm_realloc(CBM_MEM_CLASS_OTHER, list->paths, list->size + size + WATCHER_NUL_SIZE)
            : NULL;
    if (paths) {
        list->paths = paths;
    }
    bool ok = fp && paths && fread(paths + list->size, sizeof(char), size, fp) == size &&
              (!size || !paths[list->size + size - WATCHER_NUL_SIZE]);
    if (fp) {
        ok = watcher_git_output_close(fp) && ok;
    }
    watcher_git_output_cleanup(output);
    if (!ok) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    list->size += size;
    return WATCHER_GIT_OK;
}

#if defined(_WIN32) || defined(__APPLE__)
static const char sparse_literal[] = ":(icase,literal)";
#else
static const char sparse_literal[] = ":(literal)";
#endif

static watcher_git_status_t git_sparse_batch(cbm_watcher_t *w, project_state_t *state,
                                             watcher_paths_t *list, const char **argv, size_t n,
                                             uint64_t deadline) {
    watcher_git_output_t output;
    argv[n] = NULL;
    watcher_git_status_t status =
        watcher_git_run_until(w, state, argv, WATCHER_GIT_OUTPUT_MAX, deadline, &output);
    return status == WATCHER_GIT_OK ? watcher_append_paths(list, &output) : status;
}

typedef struct {
    cbm_dir_t *stack[CBM_SZ_128];
    size_t lengths[CBM_SZ_128];
    size_t depth;
    char path[CBM_SZ_4K];
} watcher_sparse_walk_t;

static watcher_git_status_t watcher_sparse_step(watcher_sparse_walk_t *walk, bool git_roots,
                                                const char **leaf) {
    cbm_dir_t *dir = walk->stack[walk->depth - SKIP_ONE];
    cbm_dirent_t *entry = cbm_readdir(dir);
    if (!entry) {
        bool failed = cbm_dir_failed(dir);
        cbm_closedir(dir);
        walk->depth--;
        return failed ? WATCHER_GIT_SUPERVISION_FAILED : WATCHER_GIT_OK;
    }
    if (!strcmp(entry->name, ".git") || !strcmp(entry->name, CBM_ARTIFACT_DIR) ||
        (entry->is_dir && (cbm_discover_is_safety_core_directory(entry->name) ||
                           (git_roots && cbm_discover_is_temporary_path(entry->name))))) {
        return WATCHER_GIT_OK;
    }
    size_t len = walk->lengths[walk->depth - SKIP_ONE];
    size_t bytes = strlen(entry->name);
    if (len + bytes + WATCHER_NUL_SIZE >= sizeof(walk->path)) {
        return WATCHER_GIT_OUTPUT_LIMIT;
    }
    memcpy(walk->path + len, entry->name, bytes + WATCHER_NUL_SIZE);
    if (!entry->is_dir) {
        *leaf = walk->path + walk->lengths[0];
        return WATCHER_GIT_OK;
    }
    cbm_path_info_t info;
    if (cbm_path_info_utf8(walk->path, &info) != CBM_PATH_INFO_OK) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    if (info.is_directory && !info.is_symlink) {
        if (walk->depth == CBM_SZ_128) {
            return WATCHER_GIT_SUPERVISION_FAILED;
        }
        walk->stack[walk->depth] = cbm_opendir(walk->path);
        if (!walk->stack[walk->depth]) {
            return WATCHER_GIT_SUPERVISION_FAILED;
        }
        walk->path[len + bytes] = '/';
        walk->lengths[walk->depth++] = len + bytes + SKIP_ONE;
    }
    return WATCHER_GIT_OK;
}

/* A single materialized directory can contain millions of absent entries.
 * If even directory scopes overflow, ask Git about only the leaves on disk. */
static watcher_git_status_t git_sparse_leaves(cbm_watcher_t *w, project_state_t *state,
                                              watcher_paths_t *list, const char *const *prefix,
                                              size_t first, uint64_t deadline) {
    const char *argv[CBM_SZ_256];
    memcpy(argv, prefix, first * sizeof(*argv));
    watcher_sparse_walk_t walk = {.depth = SKIP_ONE};
    int root = snprintf(walk.path, sizeof(walk.path), "%s/", state->root_path);
    if (root <= 0 || (size_t)root >= sizeof(walk.path)) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    walk.stack[0] = cbm_opendir(walk.path);
    if (!walk.stack[0]) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    walk.lengths[0] = (size_t)root;
    size_t n = first;
    char specs[CBM_SZ_8K];
    size_t used = 0;
    watcher_git_status_t status = WATCHER_GIT_OK;
    project_state_t *owner = state->owner ? state->owner : state;
    while (walk.depth && status == WATCHER_GIT_OK) {
        status = watcher_git_limit(w, owner, 0, deadline, NULL);
        if (status != WATCHER_GIT_OK) {
            break;
        }
        const char *leaf = NULL;
        status = watcher_sparse_step(&walk, w->require_git_roots, &leaf);
        if (!leaf) {
            continue;
        }
        size_t bytes = sizeof(sparse_literal) + strlen(leaf);
        if (n >= CBM_SZ_256 - SKIP_ONE || bytes > sizeof(specs) - used) {
            status = git_sparse_batch(w, state, list, argv, n, deadline);
            n = first;
            used = 0;
        }
        argv[n++] = specs + used;
        (void)snprintf(specs + used, bytes, "%s%s", sparse_literal, leaf);
        used += bytes;
    }
    while (walk.depth) {
        cbm_closedir(walk.stack[--walk.depth]);
    }
    return status == WATCHER_GIT_OK && n > first
               ? git_sparse_batch(w, state, list, argv, n, deadline)
               : status;
}

/* First ask for root files and only the top-level directories present on disk. */
static watcher_git_status_t git_sparse_paths(cbm_watcher_t *w, project_state_t *state,
                                             watcher_paths_t *list) {
    const char *prefix[] = {"git",      "-C", state->root_path,       "-c", "submodule.active=.",
                            "ls-files", "-z", "--recurse-submodules", "--", ":(glob)*"};
    size_t n = sizeof(prefix) / sizeof(*prefix);
    const char *argv[CBM_SZ_256];
    memcpy(argv, prefix, sizeof(prefix));
    char paths[CBM_SZ_8K];
    size_t used = 0;
    uint64_t dirs = SIG_FNV_OFFSET;
    cbm_dir_t *dir = cbm_opendir(state->root_path);
    if (!dir) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    cbm_dirent_t *entry;
    uint64_t deadline = cbm_now_ms() + WATCHER_GIT_DEADLINE_MS;
    project_state_t *owner = state->owner ? state->owner : state;
    while ((entry = cbm_readdir(dir)) != NULL) {
        if (watcher_git_cancelled(w, owner) || cbm_now_ms() >= deadline) {
            cbm_closedir(dir);
            return watcher_git_cancelled(w, owner) ? WATCHER_GIT_CANCELLED : WATCHER_GIT_DEADLINE;
        }
        if (!entry->is_dir || strcmp(entry->name, ".git") == 0) {
            continue;
        }
        dirs = sig_fold(dirs, entry->name, strlen(entry->name) + WATCHER_NUL_SIZE);
        size_t bytes = sizeof(sparse_literal) + strlen(entry->name);
        if (n >= CBM_SZ_256 - SKIP_ONE || bytes > sizeof(paths) - used) {
            break;
        }
        argv[n++] = paths + used;
        (void)snprintf(paths + used, bytes, "%s%s", sparse_literal, entry->name);
        used += bytes;
    }
    bool failed = cbm_dir_failed(dir);
    bool full = entry != NULL;
    cbm_closedir(dir);
    if (failed) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    if (!full && !state->sparse_leaves && state->tracked_recursive && state->sparse_dirs == dirs) {
        list->reused = true;
        return WATCHER_GIT_OK;
    }
    bool leaves = full || (state->sparse_leaves && state->sparse_dirs == dirs);
    state->sparse_dirs = dirs;
    watcher_git_status_t status =
        leaves ? WATCHER_GIT_OUTPUT_LIMIT : git_sparse_batch(w, state, list, argv, n, deadline);
    state->sparse_leaves = status == WATCHER_GIT_OUTPUT_LIMIT;
    if (state->sparse_leaves) {
        status = git_sparse_leaves(w, state, list, prefix,
                                   (sizeof(prefix) / sizeof(*prefix)) - SKIP_ONE, deadline);
    }
    return status;
}

static watcher_git_status_t git_capture_paths(cbm_watcher_t *w, project_state_t *state,
                                              watcher_paths_t *list) {
    /* A submodule's porcelain may also be clean after a timestamp restore.
     * Recurse locally without initializing or fetching missing checkouts. */
    const char *recursive[] = {"git",      "-C", state->root_path,       "-c", "submodule.active=.",
                               "ls-files", "-z", "--recurse-submodules", NULL};
    watcher_git_output_t output;
    watcher_git_status_t status =
        state->sparse_paths ? WATCHER_GIT_OUTPUT_LIMIT
                            : watcher_git_run(w, state, recursive, WATCHER_GIT_OUTPUT_MAX, &output);
    list->complete = true;
    if (status == WATCHER_GIT_OUTPUT_LIMIT) {
        state->sparse_paths = true;
        status = git_sparse_paths(w, state, list);
        if (status == WATCHER_GIT_OK || status == WATCHER_GIT_CANCELLED ||
            status == WATCHER_GIT_DEADLINE) {
            return status;
        }
        cbm_free(CBM_MEM_CLASS_OTHER, list->paths);
        *list = (watcher_paths_t){0};
        status = WATCHER_GIT_COMMAND_FAILED;
    }
    if (status == WATCHER_GIT_COMMAND_FAILED) {
        list->complete = false;
        const char *argv[] = {"git", "-C", state->root_path, "ls-files", "-z", NULL};
        status = watcher_git_run(w, state, argv, WATCHER_GIT_OUTPUT_MAX, &output);
    }
    return status == WATCHER_GIT_OK ? watcher_append_paths(list, &output) : status;
}

static watcher_git_status_t git_tracked_paths(cbm_watcher_t *w, project_state_t *state) {
    watcher_paths_t list = {0};
    watcher_git_status_t status = git_capture_paths(w, state, &list);
    if (status != WATCHER_GIT_OK || list.reused) {
        cbm_free(CBM_MEM_CLASS_OTHER, list.paths);
        return status;
    }
    char *paths = list.paths ? list.paths : cbm_alloc(CBM_MEM_CLASS_OTHER, WATCHER_NUL_SIZE);
    int count = 0;
    watcher_ignore_t ignore = {
        .control = {.deadline_ms = cbm_now_ms() + WATCHER_GIT_DEADLINE_MS,
                    .cancelled = watcher_ignore_cancelled,
                    .context = &ignore},
        .watcher = w,
        .project = state->owner ? state->owner : state,
    };
    bool read_ok =
        paths && watcher_filter_tracked(&ignore, state->root_path, paths, list.size, &count);
    cbm_ignore_checked_free(ignore.owner);
    if (!read_ok) {
        cbm_free(CBM_MEM_CLASS_OTHER, paths);
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    cbm_free(CBM_MEM_CLASS_OTHER, state->tracked_paths);
    state->tracked_paths = paths;
    state->tracked_recursive = list.complete;
    state->file_count = count;
    state->interval_ms = state->sparse_paths ? POLL_MAX_MS : cbm_watcher_poll_interval_ms(count);
    return WATCHER_GIT_OK;
}

/* Sparse checkouts can have thousands of consecutive paths under one
 * missing directory. Reuse parent checks only within the current walk. */
typedef struct {
    size_t verified;
    size_t skipped;
} watcher_parent_t;

static bool watcher_tracked_stamp(uint64_t *hash, char *path, size_t root_len, const char *rel,
                                  watcher_parent_t *parent, project_state_t *state) {
    if (parent->skipped && strncmp(path + root_len, rel, parent->skipped) == 0) {
        return true;
    }
    parent->skipped = 0;
    size_t common = 0;
    while (common < parent->verified && path[root_len + common] == rel[common]) {
        common++;
    }
    while (common && rel[common - sizeof(char)] != '/') {
        common--;
    }
    parent->verified = common;
    size_t length = strlen(rel);
    if (root_len + length >= CBM_SZ_4K) {
        return true;
    }
    memcpy(path + root_len, rel, length + WATCHER_NUL_SIZE);
    for (char *next = path + root_len + common; (next = strchr(next, '/')) != NULL;) {
        *next = '\0';
        cbm_path_info_t info;
        int rc = cbm_path_info_utf8(path, &info);
        *next++ = '/';
        if (rc != CBM_PATH_INFO_OK || !info.is_directory || info.is_symlink) {
            parent->skipped = (size_t)(next - path) - root_len;
            return rc != CBM_PATH_INFO_UNAVAILABLE;
        }
        parent->verified = (size_t)(next - path) - root_len;
    }
    return watcher_change_stamp(hash, path, rel, state);
}

static uint64_t git_tracked_signature(cbm_watcher_t *w, project_state_t *s, const char *head,
                                      uint64_t dirty, bool scan_content) {
    uint64_t key = sig_fold(dirty, head, strlen(head));
    /* Sparse directories can reappear without a change to HEAD or porcelain. */
    if (!s->tracked_recursive || s->tracked_key != key || s->sparse_paths) {
        if (strcmp(s->last_head, head) != 0) {
            s->oversized_stage = false;
            s->sparse_paths = false;
            s->sparse_leaves = false;
        }
        if (s->tracked_key != key) {
            s->tracked_recursive = false;
        }
        if (git_tracked_paths(w, s) != WATCHER_GIT_OK) {
            s->tracked_recursive = false;
            return 0;
        }
        s->tracked_key = key;
    }
    const project_state_t *owner = s->owner ? s->owner : s;
    char path[CBM_SZ_4K];
    int n = snprintf(path, sizeof(path), "%s/", s->root_path);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return 0;
    }
    watcher_parent_t parent = {0};
    char previous_js[CBM_SZ_4K] = {0};
    uint64_t deadline_ms = cbm_now_ms() + WATCHER_GIT_DEADLINE_MS;
    uint64_t hash = SIG_FNV_OFFSET;
    for (const char *p = s->tracked_paths; *p; p += strlen(p) + WATCHER_NUL_SIZE) {
        uint64_t stamp = SIG_FNV_OFFSET;
        if (atomic_load(&w->stopped) || !atomic_load(&owner->registered) ||
            cbm_now_ms() >= deadline_ms ||
            !watcher_tracked_stamp(&stamp, path, (size_t)n, p, &parent, s)) {
            return 0;
        }
        /* Git sorts each batch separately. Directory enumeration order can vary. */
        if (stamp != SIG_FNV_OFFSET) {
            hash += sig_fold(stamp, p, strlen(p));
            if (!watcher_js_package_stamps(&hash, s, p, previous_js)) {
                return 0;
            }
        }
    }
    if (scan_content) {
        watcher_scan_content(w, s, deadline_ms);
    }
    return hash ? hash : WATCHER_DIRTY_NONZERO;
}

/* ── Non-git tree signature (#1948) ─────────────────────────────── */

static bool watcher_tree_file_stamp(uint64_t *hash, project_state_t *state, const char *path,
                                    const char *rel_path, int64_t size, int64_t mtime_ns) {
    *hash = sig_fold(*hash, rel_path, strlen(rel_path) + SKIP_ONE);
    *hash = sig_fold(*hash, &size, sizeof(size));
    *hash = sig_fold(*hash, &mtime_ns, sizeof(mtime_ns));
    return watcher_change_stamp(hash, path, rel_path, state);
}

typedef struct {
    project_state_t *state;
    uint64_t hash;
} watcher_tree_controls_t;

static bool watcher_tree_package_control(void *context, const char *path, const char *rel_path,
                                         int64_t size, int64_t mtime_ns) {
    watcher_tree_controls_t *controls = context;
    uint64_t stamp = SIG_FNV_OFFSET;
    if (!watcher_tree_file_stamp(&stamp, controls->state, path, rel_path, size, mtime_ns)) {
        return false;
    }
    /* Each stamp includes its path. Addition makes readdir order irrelevant. */
    controls->hash += stamp;
    return true;
}

/* Fold discovered sources in path order and include control-only package.json
 * files, which can change how the index resolves JavaScript modules. Discovery
 * prunes generated artifacts and the cache, so publishing an index does not
 * trigger another reindex (#1953). A zero signature means "unknown". */
static bool tree_signature(cbm_watcher_t *w, project_state_t *s, uint64_t *sig_out,
                           int *count_out) {
    watcher_tree_controls_t controls = {.state = s};
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL,
                                .observe_package_control = watcher_tree_package_control,
                                .package_control_context = &controls};
    cbm_file_info_t *files = NULL;
    int count = 0;
    if (cbm_discover(s->root_path, &opts, &files, &count) != 0) {
        return false;
    }
    uint64_t h = sig_fold(SIG_FNV_OFFSET, &controls.hash, sizeof(controls.hash));
    uint64_t deadline_ms = cbm_now_ms() + WATCHER_GIT_DEADLINE_MS;
    for (int i = 0; i < count; i++) {
        if (!watcher_tree_file_stamp(&h, s, files[i].path, files[i].rel_path, files[i].size,
                                     files[i].mtime_ns)) {
            cbm_discover_free(files, count);
            return false;
        }
    }
    cbm_discover_free(files, count);
    watcher_scan_content(w, s, deadline_ms);
    *sig_out = h ? h : 1;
    *count_out = count;
    return true;
}

/* ── Project state lifecycle ────────────────────────────────────── */

static void state_free(project_state_t *s);

static project_state_t *state_new(const char *name, const char *root_path) {
    project_state_t *s = calloc(CBM_ALLOC_ONE, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->project_name = strdup(name);
    s->root_path = strdup(root_path);
    if (!s->project_name || !s->root_path) {
        state_free(s);
        return NULL;
    }
    atomic_init(&s->registered, true);
    atomic_init(&s->rediscover, true);
    atomic_init(&s->refresh_pending, false);
    atomic_init(&s->index_failures, 0);
    s->coarse_index_epoch = 1;
    s->interval_ms = POLL_BASE_MS;
    atomic_init(&s->next_poll_ns, 0);
    atomic_init(&s->status_strategy, CBM_WATCHER_STRATEGY_PENDING);
    atomic_init(&s->status_interval_ms, POLL_BASE_MS);
    atomic_init(&s->status_last_scan_s, 0);
    return s;
}

#ifdef _WIN32
/* Reserve space before issuing I/O. A stuck filesystem can consume at most
 * this many requests across all watchers, including those already destroyed.
 * Beyond the limit the ordinary Git polling path remains available. */
enum { WATCHER_DIRECTORY_LIMIT = 1024 };
static atomic_uint watcher_directory_count;

static void watcher_directory_release(watcher_directory_t *directory) {
    if (directory->completion)
        CloseThreadpoolWait(directory->completion);
    CloseHandle(directory->directory);
    free(directory);
    atomic_fetch_sub(&watcher_directory_count, 1);
}

static void CALLBACK watcher_directory_completed(PTP_CALLBACK_INSTANCE instance, void *context,
                                                 PTP_WAIT wait, TP_WAIT_RESULT result) {
    (void)instance;
    (void)wait;
    (void)result;
    watcher_directory_release(context);
}

static void watcher_directory_retire(watcher_directory_t *directory) {
    /* Each handle has exactly one outstanding request, so it signals that
     * request's completion. The wait owns no project or watcher pointers. */
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    if (!directory->delay_cancel)
#endif
        (void)CancelIoEx(directory->directory, &directory->request);
    if (WaitForSingleObject(directory->directory, 0) == WAIT_OBJECT_0) {
        watcher_directory_release(directory);
        return;
    }
    /* Never reuse or free the OVERLAPPED until the kernel is done with it.
     * The callback may run before SetThreadpoolWait returns. */
    SetThreadpoolWait(directory->completion, directory->directory, NULL);
}

static void watcher_close_notifications(project_state_t *s) {
    s->check_events_after_ns = 0;
    watcher_windows_t *notifications = s->notifications;
    if (notifications) {
        for (int i = 0; i < notifications->count; i++) {
            watcher_directory_retire(notifications->directories[i]);
        }
        cbm_free(CBM_MEM_CLASS_OTHER, notifications);
        s->notifications = NULL;
    }
    s->have_git_sample = false;
}

static bool watcher_listen_directory(watcher_windows_t *notifications, const char *path) {
    wchar_t *wide = cbm_path_to_wide(path);
    if (!wide) {
        return false;
    }
    /* Remote or unsupported filesystems keep the regular Git polling path. */
    cbm_win_path_normalize_wide_separators(wide);
    const wchar_t *drive = wcsncmp(wide, L"\\\\?\\", 4) == 0 ? wide + 4 : wide;
    HANDLE handle = INVALID_HANDLE_VALUE;
    if (wcslen(drive) >= 3 && drive[1] == L':' && drive[2] == L'\\') {
        wchar_t volume[] = {drive[0], L':', L'\\', L'\0'};
        if (GetDriveTypeW(volume) == DRIVE_FIXED) {
            handle = CreateFileW(
                wide, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                NULL, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT,
                NULL);
        }
    }
    free(wide);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    /* An open reparse point may describe the link rather than the checkout.
     * Keep polling when we cannot confirm the directory being monitored. */
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info) ||
        !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        CloseHandle(handle);
        return false;
    }
    if (atomic_fetch_add(&watcher_directory_count, 1) >= WATCHER_DIRECTORY_LIMIT) {
        atomic_fetch_sub(&watcher_directory_count, 1);
        CloseHandle(handle);
        return false;
    }
    watcher_directory_t *directory = calloc(1, sizeof(*directory));
    if (!directory) {
        atomic_fetch_sub(&watcher_directory_count, 1);
        CloseHandle(handle);
        return false;
    }
    directory->directory = handle;
    directory->completion = CreateThreadpoolWait(watcher_directory_completed, directory, NULL);
    if (!directory->completion) {
        watcher_directory_release(directory);
        return false;
    }
    DWORD filters = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                    FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
                    FILE_NOTIFY_CHANGE_LAST_WRITE;
    if (!ReadDirectoryChangesW(handle, directory->buffer, sizeof(directory->buffer), TRUE, filters,
                               NULL, &directory->request, NULL) &&
        GetLastError() != ERROR_IO_PENDING) {
        watcher_directory_release(directory);
        return false;
    }
    notifications->directories[notifications->count++] = directory;
    return true;
}

static void watcher_open_notifications(project_state_t *s) {
    s->notifications = cbm_calloc(CBM_MEM_CLASS_OTHER, sizeof(*s->notifications));
    if (!s->notifications) {
        return;
    }
    /* Monitor the .git marker before reading its target. */
    if (!watcher_listen_directory(s->notifications, s->root_path)) {
        watcher_close_notifications(s);
        return;
    }
    char normal_git[CBM_SZ_4K], git_dir[CBM_SZ_4K], common_dir[CBM_SZ_4K];
    int n = snprintf(normal_git, sizeof(normal_git), "%s/.git", s->root_path);
    if (n <= 0 || (size_t)n >= sizeof(normal_git) ||
        !cbm_git_project_dirs(s->root_path, git_dir, common_dir, sizeof(git_dir))) {
        watcher_close_notifications(s);
        return;
    }
    /* Arm all directories before Git samples the checkout. The next poll
     * will observe writes made during that sample or the index it triggers. */
    if ((strcmp(git_dir, normal_git) != 0 &&
         !watcher_listen_directory(s->notifications, git_dir)) ||
        (strcmp(common_dir, git_dir) != 0 &&
         !watcher_listen_directory(s->notifications, common_dir))) {
        watcher_close_notifications(s);
    }
}

static bool watcher_notifications_idle(project_state_t *s) {
    if (!s->notifications) {
        return false;
    }
    for (int i = 0; i < s->notifications->count; i++) {
        watcher_directory_t *directory = s->notifications->directories[i];
        DWORD transferred;
        /* Any completed request requires a fresh Git sample, including
         * zero-byte overflow. Errors also make the observation uncertain. */
        if (GetOverlappedResult(directory->directory, &directory->request, &transferred, FALSE) ||
            GetLastError() != ERROR_IO_INCOMPLETE) {
            return false;
        }
    }
    return true;
}
#endif

static uint64_t next_generation_locked(cbm_watcher_t *w) {
    w->next_generation++;
    if (w->next_generation == 0) {
        w->next_generation = 1;
    }
    return w->next_generation;
}

/* Caller holds w->projects_lock. True when any retired state for project_name
 * still has an index_fn callback in flight. */
static bool has_in_flight_callback_locked(const cbm_watcher_t *w, const char *project_name) {
    for (const project_state_t *entry = w->pending_free; entry; entry = entry->next_pending_free) {
        if (entry->in_callback && strcmp(entry->project_name, project_name) == 0) {
            return true;
        }
    }
    return false;
}

static bool state_needs_sync(cbm_watcher_t *w, const project_state_t *s) {
    cbm_mutex_lock(&w->projects_lock);
    bool needed = s->sync_completed_seq < s->sync_requested_seq;
    cbm_mutex_unlock(&w->projects_lock);
    return needed;
}

static void state_free(project_state_t *s) {
    if (!s) {
        return;
    }
#ifdef _WIN32
    watcher_close_notifications(s);
#endif
    free(s->project_name);
    free(s->root_path);
    cbm_free(CBM_MEM_CLASS_OTHER, s->tracked_paths);
    cbm_ht_free(s->coarse_files);
    while (s->coarse_tail) {
        watcher_free_content(watcher_pop_content(s));
    }
    watcher_free_modules(s->modules);
    for (int i = 0; i < s->repository_count; i++) {
        state_free(s->repositories[i]);
    }
    free(s->repositories);
    free(s);
}

/* Called under projects_lock as part of removing or replacing a registration.
 * The snapshot may still hold the state. Linking it in place lets removal
 * invalidate the snapshot entry even under memory pressure. */
static void defer_state_free(cbm_watcher_t *w, project_state_t *s) {
    atomic_store_explicit(&s->registered, false, memory_order_release);
    if (s->active_git) {
        (void)cbm_subprocess_request_cancel(s->active_git);
    }
    s->next_pending_free = w->pending_free;
    w->pending_free = s;
}

/* Detach between poll snapshots or after joining the poller. Directory
 * cancellation and disposal must never run under projects_lock. */
static void drain_pending_free(cbm_watcher_t *w) {
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *pending = NULL;
    project_state_t **link = &w->pending_free;
    while (*link) {
        project_state_t *s = *link;
        if (s->in_poll) {
            link = &s->next_pending_free;
        } else {
            *link = s->next_pending_free;
            s->next_pending_free = pending;
            pending = s;
        }
    }
    cbm_mutex_unlock(&w->projects_lock);
    while (pending) {
        project_state_t *s = pending;
        pending = s->next_pending_free;
        state_free(s);
    }
}

/* ── Stale-root pruning (#286) ──────────────────────────────────── */

bool cbm_watcher_root_missing_errno(int err) {
    /* Only ENOENT/ENOTDIR mean the root itself is gone. Anything else
     * (EACCES, EIO, ELOOP, a transient network mount, macOS TCC permission
     * revocation) is uncertainty: the directory may still exist even though
     * we cannot see it right now — never treat it as a deletion signal.
     * Windows (mingw/UCRT) maps ERROR_FILE_NOT_FOUND / ERROR_PATH_NOT_FOUND
     * to ENOENT, so the same check holds there (same convention as
     * find_deleted_files in pipeline_incremental.c). */
    return err == ENOENT || err == ENOTDIR;
}

typedef enum {
    ROOT_PRESENT = 0, /* stat succeeded and the root is a directory */
    ROOT_MISSING,     /* genuinely gone: ENOENT/ENOTDIR (or replaced by a non-directory) */
    ROOT_UNCERTAIN,   /* any other stat failure — must NOT count toward pruning */
} root_status_t;

static root_status_t root_status(const char *root_path, int *out_errno) {
    *out_errno = 0;
    if (!root_path) {
        return ROOT_UNCERTAIN;
    }
    cbm_path_info_t info;
    int status = watcher_path_info(root_path, &info);
    if (status == CBM_PATH_INFO_OK) {
        return info.is_directory ? ROOT_PRESENT : ROOT_MISSING;
    }
#ifdef _WIN32
    *out_errno = status == CBM_PATH_INFO_ABSENT ? ENOENT : EIO;
#else
    *out_errno = errno;
#endif
    return status == CBM_PATH_INFO_ABSENT ? ROOT_MISSING : ROOT_UNCERTAIN;
}

/* Sustained-absence window (seconds) before a missing root may be pruned.
 * Generous default: 10 minutes. Override with CBM_WATCHER_PRUNE_GRACE_S
 * (>= 0; 0 prunes as soon as the missing-poll streak is reached). Read on
 * each call so tests/operators can adjust via setenv without a restart —
 * same convention as cbm_max_file_bytes in limits.c. */
static long prune_grace_s(void) {
    const char *raw = cbm_runtime_getenv("CBM_WATCHER_PRUNE_GRACE_S");
    if (raw && raw[0]) {
        errno = 0;
        char *end = NULL;
        long v = strtol(raw, &end, 10);
        if (errno == 0 && end != raw && *end == '\0' && v >= 0) {
            return v;
        }
        /* Unparseable / negative → fall through to the safe default. */
    }
    return PRUNE_GRACE_DEFAULT_S;
}

bool cbm_watcher_root_prune_due(int misses, uint64_t first_ms, uint64_t now_ms) {
    return misses >= MISSING_ROOT_UNWATCH_AFTER && first_ms > 0 && now_ms >= first_ms &&
           (now_ms - first_ms) / CBM_MSEC_PER_SEC >= (uint64_t)prune_grace_s();
}

/* Format int to string for logging (poll thread only, one use per call). */
static const char *itoa_buf(int v) {
    static CBM_TLS char buf[CBM_SZ_32];
    snprintf(buf, sizeof(buf), "%d", v);
    return buf;
}

/* Hash table foreach callback to free state entries */
static void defer_state_entry(const char *key, void *val, void *ud) {
    (void)key;
    defer_state_free(ud, val);
}

/* ── Watcher lifecycle ──────────────────────────────────────────── */

cbm_watcher_t *cbm_watcher_new(cbm_store_t *store, cbm_index_fn index_fn, void *user_data) {
    cbm_watcher_t *w = calloc(CBM_ALLOC_ONE, sizeof(*w));
    if (!w) {
        return NULL;
    }
    w->store = store;
    w->index_fn = index_fn;
    w->user_data = user_data;
    w->projects = cbm_ht_create(CBM_SZ_32);
    if (!w->projects) {
        free(w);
        return NULL;
    }
    cbm_mutex_init(&w->projects_lock);
    cbm_mutex_init(&w->coordination_lock);
    atomic_init(&w->stopped, 0);
    atomic_init(&w->running, false);
    atomic_init(&w->poll_non_git, false);
    return w;
}

void cbm_watcher_set_poll_non_git(cbm_watcher_t *w, bool enabled) {
    if (w) {
        atomic_store_explicit(&w->poll_non_git, enabled, memory_order_release);
    }
}

void cbm_watcher_require_git_roots(cbm_watcher_t *w) {
    if (w) {
        w->require_git_roots = true;
    }
}

void cbm_watcher_free(cbm_watcher_t *w) {
    if (!w) {
        return;
    }
    /* Safety net: ensure stopped is set before draining pending_free.
     * In production the caller should cbm_watcher_stop() + join first. */
    atomic_store(&w->stopped, 1);
    cbm_mutex_lock(&w->coordination_lock);
    cbm_mutex_lock(&w->projects_lock);
    cbm_ht_foreach(w->projects, defer_state_entry, w);
    cbm_ht_free(w->projects);
    cbm_mutex_unlock(&w->projects_lock);
    cbm_mutex_unlock(&w->coordination_lock);
    drain_pending_free(w);
    cbm_mutex_destroy(&w->projects_lock);
    cbm_mutex_destroy(&w->coordination_lock);
    free(w);
}

void cbm_watcher_set_project_mutation_guard(cbm_watcher_t *w,
                                            cbm_watcher_project_mutation_begin_fn begin,
                                            cbm_watcher_project_mutation_end_fn end,
                                            cbm_watcher_project_pruned_fn pruned, void *context) {
    if (!w) {
        return;
    }
    cbm_mutex_lock(&w->coordination_lock);
    bool valid = begin && end;
    w->mutation_begin = valid ? begin : NULL;
    w->mutation_end = valid ? end : NULL;
    w->project_pruned = valid ? pruned : NULL;
    w->mutation_context = valid ? context : NULL;
    cbm_mutex_unlock(&w->coordination_lock);
}

void cbm_watcher_set_repository_discovered_fn(cbm_watcher_t *w,
                                              cbm_watcher_repository_discovered_fn discovered,
                                              void *context) {
    if (!w) {
        return;
    }
    cbm_mutex_lock(&w->coordination_lock);
    w->repository_discovered = discovered;
    w->repository_context = discovered ? context : NULL;
    cbm_mutex_unlock(&w->coordination_lock);
}

/* ── Watch list management ──────────────────────────────────────── */

bool cbm_watcher_watch(cbm_watcher_t *w, const char *project_name, const char *root_path) {
    if (!w || !project_name || !project_name[0] || !root_path || !root_path[0] ||
        (w->require_git_roots && cbm_discover_is_temporary_path(root_path)) ||
        atomic_load_explicit(&w->stopped, memory_order_acquire)) {
        return false;
    }

    project_state_t *s = state_new(project_name, root_path);
    if (!s) {
        cbm_log_warn("watcher.watch.oom", "project", project_name, "path", root_path);
        return false;
    }

    cbm_mutex_lock(&w->projects_lock);
    if (atomic_load_explicit(&w->stopped, memory_order_acquire)) {
        cbm_mutex_unlock(&w->projects_lock);
        state_free(s);
        return false;
    }
    project_state_t *old = cbm_ht_get(w->projects, project_name);
    if (old && strcmp(old->root_path, s->root_path) == 0) {
        /* Multiple daemon sessions may subscribe to the same canonical
         * project/root. Re-registering that identical watch must not discard
         * its git baseline, pending dirty signature, or immediate-touch state. */
        cbm_mutex_unlock(&w->projects_lock);
        state_free(s);
        return true;
    }
    /* Update the existing key in place. A poll snapshot may still use the
     * old state, so defer its destruction after replacing the table entry. */
    s->generation = next_generation_locked(w);
    if ((old && old->in_callback) || has_in_flight_callback_locked(w, project_name)) {
        /* Replacing or re-registering while an older callback is still in
         * flight means the replacement root must be synchronized once polled. */
        s->sync_requested_seq = 1;
    }
    cbm_ht_set(w->projects, s->project_name, s);
    bool registered = cbm_ht_get(w->projects, project_name) == s;
    s->poll_requested = registered;
    if (registered && old) {
        defer_state_free(w, old);
    }
    cbm_mutex_unlock(&w->projects_lock);
    if (!registered) {
        state_free(s);
        cbm_log_warn("watcher.watch.failed", "project", project_name, "reason", "registration");
        return false;
    }
    cbm_log_info("watcher.watch", "project", project_name, "path", root_path);
    return true;
}

void cbm_watcher_unwatch(cbm_watcher_t *w, const char *project_name) {
    if (!w || !project_name) {
        return;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *s = cbm_ht_get(w->projects, project_name);
    bool removed = s != NULL;
    if (removed) {
        defer_state_free(w, s);
        cbm_ht_delete(w->projects, project_name);
    }
    cbm_mutex_unlock(&w->projects_lock);
    if (removed) {
        cbm_log_info("watcher.unwatch", "project", project_name);
    }
}

bool cbm_watcher_index_callback_is_current(const cbm_watcher_t *w) {
    return !g_active_callback.state || g_active_callback.watcher != w ||
           atomic_load_explicit(&g_active_callback.state->registered, memory_order_acquire);
}

void cbm_watcher_index_finished(cbm_watcher_t *w, const char *project_name, uint64_t generation) {
    if (!w || !project_name || !generation) {
        return;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *s = cbm_ht_get(w->projects, project_name);
    if (s && s->generation == generation) {
        s->index_finished_ns = now_ns();
        s->completion_ready = true;
    }
    cbm_mutex_unlock(&w->projects_lock);
}

void cbm_watcher_touch(cbm_watcher_t *w, const char *project_name) {
    if (!w || !project_name) {
        return;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *s = cbm_ht_get(w->projects, project_name);
    if (s) {
        /* Reset backoff — poll immediately on next cycle */
        s->poll_requested = true;
        atomic_store_explicit(&s->rediscover, true, memory_order_release);
    }
    cbm_mutex_unlock(&w->projects_lock);
}

void cbm_watcher_schedule_refresh(cbm_watcher_t *w, const char *project_name) {
    if (!w || !project_name) {
        return;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *s = cbm_ht_get(w->projects, project_name);
    if (s) {
        /* 首次 poll 先建立基线，再执行一次强制刷新，避免 clean commit 被基线吞掉。 */
        atomic_store_explicit(&s->refresh_pending, true, memory_order_release);
        if (w->require_git_roots) {
            atomic_store_explicit(&s->rediscover, true, memory_order_release);
        }
        s->poll_requested = true;
    }
    cbm_mutex_unlock(&w->projects_lock);
}

cbm_watcher_project_status_t cbm_watcher_project_status(cbm_watcher_t *w,
                                                        const char *project_name) {
    cbm_watcher_project_status_t status = {0};
    if (!w) {
        return status;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *project = project_name ? cbm_ht_get(w->projects, project_name) : NULL;
    status.registered = project && atomic_load_explicit(&project->registered, memory_order_acquire);
    status.running = atomic_load_explicit(&w->running, memory_order_acquire) &&
                     !atomic_load_explicit(&w->stopped, memory_order_acquire);
    cbm_mutex_unlock(&w->projects_lock);
    return status;
}

int cbm_watcher_index_failure_count(cbm_watcher_t *w, const char *project_name) {
    if (!w || !project_name) {
        return -1;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *s = cbm_ht_get(w->projects, project_name);
    int failures = s ? s->index_failures : -1;
    cbm_mutex_unlock(&w->projects_lock);
    return failures;
}

bool cbm_watcher_project_info(cbm_watcher_t *w, const char *project_name,
                              cbm_watcher_project_info_t *out) {
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (!w || !project_name || !out) {
        return false;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *s = cbm_ht_get(w->projects, project_name);
    if (s) {
        out->strategy = (cbm_watcher_strategy_t)atomic_load(&s->status_strategy);
        out->poll_interval_ms = atomic_load(&s->status_interval_ms);
        out->last_scan_unix_s = atomic_load(&s->status_last_scan_s);
    }
    cbm_mutex_unlock(&w->projects_lock);
    return s != NULL;
}

int cbm_watcher_watch_count(cbm_watcher_t *w) {
    if (!w) {
        return 0;
    }
    cbm_mutex_lock(&w->projects_lock);
    int count = (int)cbm_ht_count(w->projects);
    cbm_mutex_unlock(&w->projects_lock);
    return count;
}

uint64_t cbm_watcher_project_generation(cbm_watcher_t *w, const char *project_name) {
    if (!w || !project_name || !project_name[0]) {
        return 0;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *s = cbm_ht_get(w->projects, project_name);
    uint64_t generation =
        (s && atomic_load_explicit(&s->registered, memory_order_acquire)) ? s->generation : 0;
    cbm_mutex_unlock(&w->projects_lock);
    return generation;
}

bool cbm_watcher_registration_is_current(cbm_watcher_t *w, const char *project_name,
                                         const char *root_path) {
    if (!w || !project_name || !project_name[0] || !root_path || !root_path[0]) {
        return false;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *current = cbm_ht_get(w->projects, project_name);
    bool match = current != NULL &&
                 atomic_load_explicit(&current->registered, memory_order_acquire) &&
                 strcmp(current->root_path, root_path) == 0;
    if (match && g_active_callback.watcher == w && g_active_callback.state != NULL &&
        strcmp(g_active_callback.state->project_name, project_name) == 0) {
        match = (current == g_active_callback.state &&
                 current->generation == g_active_callback.generation);
    }
    cbm_mutex_unlock(&w->projects_lock);
    return match;
}

/* ── Single poll cycle ──────────────────────────────────────────── */

/* Publish what index_status reports: the strategy, the current cadence and,
 * when a check just completed, the wall-clock time of that scan. A non-git
 * root is "tree" when watch_non_git polls it (#1948), else "none". */
static void publish_status(project_state_t *s, bool scanned) {
    cbm_watcher_strategy_t strategy = CBM_WATCHER_STRATEGY_NONE;
    if (s->is_git) {
        strategy = CBM_WATCHER_STRATEGY_GIT;
    } else if (s->tree_poll) {
        strategy = CBM_WATCHER_STRATEGY_TREE;
    }
    atomic_store(&s->status_strategy, strategy);
    atomic_store(&s->status_interval_ms, s->interval_ms);
    if (scanned) {
        atomic_store(&s->status_last_scan_s, (int64_t)time(NULL));
    }
}

static void schedule_next_poll(project_state_t *s) {
    atomic_store(&s->next_poll_ns, now_ns() + ((int64_t)s->interval_ms * US_PER_MS));
}

static bool detect_git_repository(cbm_watcher_t *w, project_state_t *s) {
    watcher_git_status_t repository_status = git_repo_status(w, s);
    if (repository_status != WATCHER_GIT_OK && repository_status != WATCHER_GIT_COMMAND_FAILED) {
        return false;
    }
    s->is_git = repository_status == WATCHER_GIT_OK;
    /* `rev-parse` walks up. Embedders can watch a monorepo subpackage
     * only when the enclosing Git repository tracks files within it. */
    if (s->is_git && !git_has_own_dot_git(s->root_path)) {
        bool tracked = false;
        watcher_git_status_t status = git_tracks_path(w, s, ".", &tracked);
        if (status != WATCHER_GIT_OK && status != WATCHER_GIT_COMMAND_FAILED) {
            return false;
        }
        if (!tracked) {
            s->is_git = false;
            cbm_log_info("watcher.nested_non_git", "project", s->project_name, "path",
                         s->root_path);
        }
    }
    return true;
}

/* Init baseline for a project: check if git, get HEAD, count files */
static bool init_baseline(cbm_watcher_t *w, project_state_t *s, bool scan_content) {
    cbm_path_info_t info;
    if (watcher_path_info(s->root_path, &info) != CBM_PATH_INFO_OK || !info.is_directory) {
        cbm_log_warn("watcher.root_gone", "project", s->project_name, "path", s->root_path);
        s->baseline_done = true;
        s->is_git = false;
        publish_status(s, false);
        return true;
    }

    if (!w->require_git_roots && !detect_git_repository(w, s)) {
        return false;
    }

    s->baseline_done = true;

    if (s->is_git) {
        if (git_repo_paths(w, s) != WATCHER_GIT_OK || (w->require_git_roots && s->repo_prefix[0])) {
            s->baseline_done = false;
            return false;
        }
        watcher_git_status_t head_status = git_head(w, s, NULL, s->last_head, sizeof(s->last_head));
        if (head_status != WATCHER_GIT_OK && head_status != WATCHER_GIT_COMMAND_FAILED) {
            s->baseline_done = false;
            return false;
        }
        watcher_git_status_t branch_status = git_branch_signature(w, s, &s->last_branch_sig);
        if (branch_status != WATCHER_GIT_OK && branch_status != WATCHER_GIT_COMMAND_FAILED) {
            s->baseline_done = false;
            return false;
        }
        s->last_remote_sig = git_remote_signature(w, s);
        /* last_dirty_sig stays 0 ("clean known"): a tree that is ALREADY
         * dirty at baseline reindexes once on the first poll — the watcher
         * cannot know whether that state made it into the DB (e.g. server
         * restart with a stale artifact). At-least-once, then the signature
         * gates further polls (#937). */
        s->coarse_poll++;
        s->coarse_allow_prune = false;
        s->last_tree_sig = git_tracked_signature(w, s, s->last_head, 0, scan_content);
        cbm_log_info("watcher.baseline", "project", s->project_name, "strategy", "git", "files",
                     s->file_count > 0 ? "yes" : "0");
    } else if (atomic_load_explicit(&w->poll_non_git, memory_order_acquire)) {
        /* #1948 opt-in. last_tree_sig stays 0 ("unknown"): nothing records
         * which tree state the DB holds (edits made while the daemon was down
         * are exactly the silent-staleness case), so the first poll reindexes
         * once and the signature gates every poll after it. The interval is
         * sized from the file count of each signature walk. */
        s->tree_poll = true;
        cbm_log_info("watcher.baseline", "project", s->project_name, "strategy", "tree");
    } else {
        cbm_log_info("watcher.baseline", "project", s->project_name, "strategy", "git_children",
                     "status", "discovering");
    }

    publish_status(s, true);
    return true;
}

/* Check if a project has changes. Returns true if reindex needed.
 * Must NOT mutate the committed branch and dirty baselines:
 * poll_project commits them only after a SUCCESSFUL reindex so that
 * busy-skips and failed runs retry instead of silently losing the change
 * (#937). Observations are staged in the pending_* fields. */
/* Non-git leg of check_changes (#1948). A failed walk reports "no verdict"
 * (false) so the committed baseline is kept and a later poll retries. */
static bool check_tree_changes(cbm_watcher_t *w, project_state_t *s, bool *changed_out) {
    uint64_t sig = 0;
    int file_count = 0;
    s->coarse_poll++;
    s->coarse_allow_prune = true;
    if (!tree_signature(w, s, &sig, &file_count)) {
        cbm_log_warn("watcher.tree_walk_failed", "project", s->project_name, "path", s->root_path);
        return false;
    }
    s->pending_tree_sig = sig;
    s->file_count = file_count;
    s->interval_ms = cbm_watcher_poll_interval_ms(file_count);
    *changed_out = sig != s->last_tree_sig || s->coarse_changed;
    return true;
}

static bool check_changes(cbm_watcher_t *w, project_state_t *s, bool *changed_out, bool *observed) {
    if (!changed_out) {
        return false;
    }
    if (observed) {
        *observed = false;
    }
    *changed_out = false;
    if (!s->is_git) {
        return s->tree_poll ? check_tree_changes(w, s, changed_out) : true;
    }
#if defined(_WIN32) && defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    s->git_samples++;
#endif

    s->pending_head[0] = '\0';
    s->pending_branch_sig = 0;
    s->pending_remote_sig = 0;
    s->pending_tree_sig = 0;
    s->coarse_poll++;
    s->coarse_allow_prune = true;
    char head[CBM_SZ_128] = {0};
    uint64_t branch = 0;
    uint64_t sig = 0;
    bool use_legacy = s->use_legacy_git_status;
    watcher_git_status_t signature_status = WATCHER_GIT_COMMAND_FAILED;
    if (!use_legacy) {
        signature_status = git_worktree_signature(w, s, &sig, head, &branch, &use_legacy);
    }
    if (use_legacy) {
        watcher_git_status_t head_status = git_head(w, s, NULL, head, sizeof(head));
        if (head_status != WATCHER_GIT_OK && head_status != WATCHER_GIT_COMMAND_FAILED) {
            return false;
        }
        signature_status = git_branch_signature(w, s, &branch);
        if (signature_status == WATCHER_GIT_OK) {
            signature_status = git_worktree_signature(w, s, &sig, NULL, NULL, NULL);
        }
        if (signature_status == WATCHER_GIT_OK) {
            s->use_legacy_git_status = true;
        }
    }
    if (signature_status == WATCHER_GIT_COMMAND_FAILED) {
        /* The repository may have been removed between baseline and poll.
         * Preserve committed observations and wait for a later clean probe. */
        return s->owner == NULL;
    }
    if (signature_status != WATCHER_GIT_OK) {
        return false;
    }

    /* A branch switch can leave the same object and clean worktree. */
    bool changed = branch != s->last_branch_sig;
    s->pending_branch_sig = branch;
    s->pending_tree_sig = git_tracked_signature(w, s, head, sig, true);
    if (strcmp(head, s->last_head) != 0) {
        if (!s->last_head[0] && !s->owner && !w->require_git_roots && !changed) {
            /* Preserve the legacy embedder's baseline for the first commit. */
            memcpy(s->last_head, head, sizeof(head));
            s->last_tree_sig = s->pending_tree_sig;
        } else {
            changed = true;
        }
    }
    memcpy(s->pending_head, head, sizeof(head));

    /* Working tree: reindex only when the DIRTY STATE ITSELF changed —
     * a persistently dirty tree polled while idle must not re-trigger
     * full reindex/write cycles (#937 write amplification). */
    changed |= sig != s->last_dirty_sig;
    s->pending_dirty_sig = sig;
    changed |= s->pending_tree_sig && s->pending_tree_sig != s->last_tree_sig;
    changed |= s->coarse_changed;

    /* An incomplete ref sample leaves its own baseline intact while still
     * allowing ordinary edits to reindex. */
    s->pending_remote_sig = git_remote_signature(w, s);
    bool remote_observed = s->pending_remote_sig != 0;
    changed |= remote_observed && s->pending_remote_sig != s->last_remote_sig;
    *changed_out = changed;
    if (observed) {
        *observed = remote_observed && s->pending_tree_sig;
    }
    return true;
}

typedef struct {
    cbm_watcher_t *watcher;
    project_state_t *project;
} repository_scan_t;

static bool repository_scan_cancelled(void *context) {
    repository_scan_t *scan = context;
    return atomic_load_explicit(&scan->watcher->stopped, memory_order_acquire) ||
           !atomic_load_explicit(&scan->project->registered, memory_order_acquire);
}

static project_state_t *find_repository(project_state_t **items, int count, const char *path) {
    /* ponytail: at most 1024 roots from discovery; use a map if large workspaces
     * make this once-per-minute reconciliation measurable. */
    for (int i = 0; i < count; i++) {
        if (strcmp(items[i]->root_path, path) == 0) {
            return items[i];
        }
    }
    return NULL;
}

typedef struct {
    repository_scan_t *scan;
    char root[CBM_SZ_4K];
    size_t relative_offset;
    uint64_t deadline;
    char **roots;
    int count;
    int capacity;
} worktree_scan_t;

/* Check directory components without following links. A lexical child can
 * otherwise send a canonicalization request through a link to another drive. */
static bool local_worktree_child(const worktree_scan_t *scan, const char *path, char *candidate,
                                 size_t candidate_size) {
    size_t length = strlen(path);
    if (length <= scan->relative_offset || length >= candidate_size) {
        return false;
    }
    memcpy(candidate, path, length + 1U);
#ifdef _WIN32
    cbm_normalize_path_sep(candidate);
#endif
    if (!path_has_prefix(candidate, scan->root, scan->relative_offset) ||
        cbm_discover_is_temporary_path(candidate)) {
        return false;
    }
    char *part = candidate + scan->relative_offset;
    for (;;) {
        char *slash = strchr(part, '/');
        if (slash) {
            *slash = '\0';
        }
        cbm_path_info_t info;
        bool ok = part[0] && strcmp(part, ".") != 0 && strcmp(part, "..") != 0 &&
                  cbm_path_info_utf8(candidate, &info) == CBM_PATH_INFO_OK && info.is_directory &&
                  !info.is_symlink;
        if (slash) {
            *slash = '/';
        }
        if (!ok || !slash) {
            return ok;
        }
        part = slash + 1;
    }
}

static bool verify_nested_worktree(const worktree_scan_t *scan, const char *path,
                                   char canonical[CBM_SZ_4K]) {
    char candidate[CBM_SZ_4K];
    if (!local_worktree_child(scan, path, candidate, sizeof(candidate)) ||
        !cbm_canonical_path(candidate, canonical, CBM_SZ_4K)) {
        return false;
    }
#ifdef _WIN32
    cbm_normalize_path_sep(canonical);
#endif
    return strlen(canonical) > scan->relative_offset &&
           strncmp(canonical, scan->root, scan->relative_offset) == 0 &&
           !cbm_discover_is_temporary_path(canonical) &&
           cbm_git_linked_worktree_belongs_to(canonical, scan->root);
}

static bool collect_nested_worktree(const char *path, void *opaque) {
    worktree_scan_t *scan = opaque;
    if (repository_scan_cancelled(scan->scan) || cbm_now_ms() >= scan->deadline) {
        return false;
    }
    char canonical[CBM_SZ_4K];
    if (!verify_nested_worktree(scan, path, canonical)) {
        return true;
    }
    for (int i = 0; i < scan->count; i++) {
        if (strcmp(scan->roots[i], canonical) == 0) {
            return true;
        }
    }
    if (scan->count == REPOSITORY_DISCOVERY_LIMIT) {
        return false;
    }
    if (scan->count == scan->capacity) {
        int capacity = scan->capacity ? scan->capacity * 2 : 8;
        char **roots =
            cbm_realloc(CBM_MEM_CLASS_OTHER, scan->roots, (size_t)capacity * sizeof(*roots));
        if (!roots) {
            return false;
        }
        scan->roots = roots;
        scan->capacity = capacity;
    }
    char *copy = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, canonical);
    if (!copy) {
        return false;
    }
    scan->roots[scan->count++] = copy;
    return true;
}

static bool discover_nested_worktrees(worktree_scan_t *scan) {
    char *root = scan->root;
    if (!cbm_canonical_path(scan->scan->project->root_path, root, CBM_SZ_4K)) {
        return false;
    }
#ifdef _WIN32
    cbm_normalize_path_sep(root);
#endif
    char dot_git[CBM_SZ_4K];
    int written = snprintf(dot_git, sizeof(dot_git), "%s/.git", root);
    cbm_path_info_t info;
    if (written < 0 || (size_t)written >= sizeof(dot_git) ||
        cbm_path_info_utf8(dot_git, &info) != CBM_PATH_INFO_OK || info.is_symlink) {
        return false;
    }
    /* A linked worktree or submodule keeps a .git file. Only a main checkout
     * enumerates its own registrations. */
    if (!info.is_directory) {
        return true;
    }
    size_t length = strlen(root);
    if (length == 0U || length + 1U >= CBM_SZ_4K) {
        return false;
    }
    if (root[length - 1U] != '/') {
        root[length++] = '/';
        root[length] = '\0';
    }
    scan->relative_offset = length;
    return cbm_git_visit_linked_worktrees(root, collect_nested_worktree, scan);
}

typedef struct {
    const char *root;
    bool found;
} live_watch_match_t;

static bool repository_root_equal(const char *path, const char *native) {
    size_t i = 0;
    while (path[i] && native[i]) {
        char character = native[i];
#ifdef _WIN32
        character = character == '\\' ? '/' : character;
#endif
        if (path[i] != character) {
            return false;
        }
        i++;
    }
    return !path[i] && !native[i];
}

// cbm_ht_foreach requires void * for the value and callback context.
// cppcheck-suppress constParameterCallback
static void find_live_repository_watch(const char *name, void *value, void *opaque) {
    (void)name;
    const project_state_t *state = value;
    live_watch_match_t *match = opaque;
    match->found |= repository_root_equal(match->root, state->root_path);
}

/* Poll-thread only. A missing child can be recreated at the very same
 * path between two discovery passes. Explicit unwatch never comes here. */
// cppcheck-suppress constParameterCallback
static void retry_pruned_child(const char *name, void *value, void *opaque) {
    (void)name;
    project_state_t *parent = value;
    for (watcher_submodule_t *item = parent->modules; item; item = item->next) {
        char path[CBM_SZ_4K];
        int n = snprintf(path, sizeof(path), "%s/%s", parent->root_path, item->path);
        if (item->registered && n > 0 && (size_t)n < sizeof(path) &&
            repository_root_equal(cbm_normalize_path_sep(path), opaque)) {
            item->registered = false;
        }
    }
    for (int i = 0; i < parent->repository_count; i++) {
        project_state_t *child = parent->repositories[i];
        if (repository_root_equal(child->root_path, opaque)) {
            child->independent_watch_pending = true;
            atomic_store_explicit(&parent->rediscover, true, memory_order_release);
        }
    }
}

static bool repository_already_watched(cbm_watcher_t *w, const char *path) {
    live_watch_match_t match = {.root = path};
    cbm_mutex_lock(&w->projects_lock);
    cbm_ht_foreach(w->projects, find_live_repository_watch, &match);
    cbm_mutex_unlock(&w->projects_lock);
    return match.found;
}

static void free_discovery_roots(char **roots, int count, bool worktrees) {
    if (!worktrees) {
        cbm_discover_free_excluded(roots, count);
        return;
    }
    for (int i = 0; i < count; i++) {
        cbm_free(CBM_MEM_CLASS_OTHER, roots[i]);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, roots);
}

/* A new boundary may hide files already present in the parent's graph.
 * Ordinary untracked worktree creation must not reindex the parent. */
static void refresh_tracked_boundary(cbm_watcher_t *w, project_state_t *parent, const char *rel,
                                     uint64_t deadline) {
    if (!parent->baseline_done || atomic_load(&parent->refresh_pending)) {
        return;
    }
    bool tracked = false;
    if (cbm_now_ms() >= deadline || git_tracks_path(w, parent, rel, &tracked) != WATCHER_GIT_OK ||
        tracked) {
        atomic_store(&parent->refresh_pending, true);
    }
}

static cbm_discover_status_t scan_repository_roots(worktree_scan_t *roots, bool worktrees) {
    repository_scan_t *scan = roots->scan;
    cbm_watcher_t *w = scan->watcher;
    project_state_t *s = scan->project;
    if (!worktrees) {
        cbm_discover_opts_t options = {.mode = CBM_MODE_FULL};
        return cbm_discover_git_roots(s->root_path, &options, roots->deadline,
                                      repository_scan_cancelled, scan, &roots->roots,
                                      &roots->count);
    }
    cbm_mutex_lock(&w->coordination_lock);
    bool enabled = w->repository_discovered != NULL;
    cbm_mutex_unlock(&w->coordination_lock);
    bool incomplete = enabled && !discover_nested_worktrees(roots);
    if (incomplete && !s->worktree_discovery_incomplete) {
        cbm_log_warn("watcher.discovery.incomplete", "project", s->project_name, "source",
                     "linked_worktrees");
    }
    bool cancelled = incomplete && repository_scan_cancelled(scan);
    s->worktree_discovery_incomplete = incomplete;
    return cancelled ? CBM_DISCOVER_ERROR : CBM_DISCOVER_OK;
}

typedef struct {
    project_state_t **items;
    int count;
    int file_count;
    bool changed;
} discovered_repositories_t;

static bool collect_repository_states(const worktree_scan_t *roots, bool worktrees,
                                      discovered_repositories_t *next) {
    cbm_watcher_t *w = roots->scan->watcher;
    project_state_t *s = roots->scan->project;
    for (int i = 0; i < roots->count; i++) {
        const char *root = roots->roots[i];
        project_state_t *repository = find_repository(s->repositories, s->repository_count, root);
        if (!repository) {
            repository = state_new(s->project_name, root);
            if (!repository) {
                return false;
            }
            repository->owner = s;
            if (!w->require_git_roots && !init_baseline(w, repository, false)) {
                state_free(repository);
                return false;
            }
            if (!w->require_git_roots && !repository->is_git) {
                /* A marker alone does not prove a Git repository exists. */
                state_free(repository);
                continue;
            }
            repository->independent_watch_pending = true;
            next->changed = true;
            if (worktrees) {
                refresh_tracked_boundary(w, s, root + roots->relative_offset, roots->deadline);
            }
        }
        next->items[next->count++] = repository;
        if (repository_scan_cancelled(roots->scan)) {
            return false;
        }
        next->file_count = repository->file_count > INT_MAX - next->file_count
                               ? INT_MAX
                               : next->file_count + repository->file_count;
    }
    return true;
}

static void discard_repository_states(const project_state_t *s, discovered_repositories_t *next) {
    for (int i = 0; i < next->count; i++) {
        project_state_t *repository = next->items[i];
        if (!find_repository(s->repositories, s->repository_count, repository->root_path)) {
            state_free(repository);
        }
    }
    free(next->items);
}

static void replace_repository_states(const worktree_scan_t *roots, bool worktrees,
                                      bool keep_worktrees, discovered_repositories_t *next) {
    cbm_watcher_t *w = roots->scan->watcher;
    project_state_t *s = roots->scan->project;
    for (int i = 0; i < s->repository_count; i++) {
        project_state_t *repository = s->repositories[i];
        if (find_repository(next->items, next->count, repository->root_path)) {
            continue;
        }
        if (next->items && keep_worktrees && next->count < REPOSITORY_DISCOVERY_LIMIT) {
            next->items[next->count++] = repository;
            continue;
        }
        if (worktrees && s->worktree_relative_offset) {
            refresh_tracked_boundary(w, s, repository->root_path + s->worktree_relative_offset,
                                     roots->deadline);
        }
        state_free(repository);
    }
    free(s->repositories);
    next->changed |= next->count != s->repository_count;
    s->repositories = next->items;
    s->repository_count = next->count;
    s->worktree_relative_offset = roots->relative_offset;
    s->verified_worktree_count = worktrees ? roots->count : 0;
    if (!w->require_git_roots) {
        s->repositories_changed |= next->changed;
    }
    if (!worktrees) {
        s->file_count = next->file_count;
        s->interval_ms = cbm_watcher_poll_interval_ms(next->file_count);
    }
}

static void admit_discovered_repository(const worktree_scan_t *roots, project_state_t *repository,
                                        bool worktrees) {
    cbm_watcher_t *w = roots->scan->watcher;
    project_state_t *s = roots->scan->project;
    cbm_mutex_lock(&w->coordination_lock);
    cbm_watcher_repository_discovered_fn discovered = w->repository_discovered;
    void *context = w->repository_context;
    bool registered = !repository_scan_cancelled(roots->scan) && discovered &&
                      ((worktrees && repository_already_watched(w, repository->root_path)) ||
                       discovered(s->project_name, repository->root_path, context));
    cbm_mutex_unlock(&w->coordination_lock);
    if (registered) {
        repository->independent_watch_pending = false;
        repository->independent_watch_retry_logged = false;
    } else if (discovered && !repository->independent_watch_retry_logged) {
        cbm_log_info("watcher.repository.deferred", "project", s->project_name, "path",
                     repository->root_path, "action", "retry");
        repository->independent_watch_retry_logged = true;
    }
}

static void register_discovered_repositories(const worktree_scan_t *roots, bool worktrees,
                                             bool keep_worktrees, int64_t admission_deadline) {
    project_state_t *s = roots->scan->project;
    int start = s->next_registration;
    s->next_registration = 0;
    for (int offset = 0; offset < s->repository_count; offset++) {
        int i = (start + offset) % s->repository_count;
        project_state_t *repository = s->repositories[i];
        if (!repository->owner || !repository->independent_watch_pending) {
            continue;
        }
        if (keep_worktrees && i >= roots->count) {
            continue; /* Only admit roots verified in this pass. */
        }
        /* A slow, repeatedly deferred checkout must not starve its siblings. */
        if (roots->scan->watcher->require_git_roots && now_ns() >= admission_deadline) {
            s->next_registration = i;
            break;
        }
        char confirmed[CBM_SZ_4K];
        if (worktrees && (!verify_nested_worktree(roots, repository->root_path, confirmed) ||
                          strcmp(confirmed, repository->root_path) != 0)) {
            continue;
        }
        admit_discovered_repository(roots, repository, worktrees);
    }
}

/* Only a complete discovery replaces the root set. Keep successful
 * registrations and, for legacy embedders, child baselines. */
static bool refresh_repositories(cbm_watcher_t *w, project_state_t *s) {
    repository_scan_t scan = {.watcher = w, .project = s};
    uint64_t deadline = cbm_now_ms() + REPOSITORY_DISCOVERY_BUDGET_MS;
    int64_t admission_deadline = now_ns() + (int64_t)REPOSITORY_DISCOVERY_BUDGET_MS * US_PER_MS;
    bool worktrees = w->require_git_roots && s->is_git;
    worktree_scan_t roots = {.scan = &scan, .deadline = deadline};
    cbm_discover_status_t status = scan_repository_roots(&roots, worktrees);
    if (status != CBM_DISCOVER_OK) {
        free_discovery_roots(roots.roots, roots.count, worktrees);
        cbm_log_warn("watcher.discovery.failed", "project", s->project_name, "reason",
                     status == CBM_DISCOVER_LIMIT_EXCEEDED ? "repository_limit" : "incomplete");
        return false;
    }
    /* Keep prior registrations if worktree metadata changed during the scan.
     * New roots have independently passed the reciprocal Git checks. */
    bool keep_worktrees = worktrees && s->worktree_discovery_incomplete &&
                          s->worktree_relative_offset &&
                          s->worktree_relative_offset == roots.relative_offset;
    size_t capacity = (size_t)roots.count + (keep_worktrees ? (size_t)s->repository_count : 0U);
    discovered_repositories_t next = {0};
    if (capacity) {
        next.items = calloc(capacity, sizeof(*next.items));
    }
    bool complete =
        !capacity || (next.items && collect_repository_states(&roots, worktrees, &next));
    free_discovery_roots(roots.roots, roots.count, worktrees);
    if (!complete) {
        discard_repository_states(s, &next);
        return false;
    }
    replace_repository_states(&roots, worktrees, keep_worktrees, &next);
    register_discovered_repositories(&roots, worktrees, keep_worktrees, admission_deadline);
    if (next.changed || (!s->repositories_discovered && (!worktrees || next.count > 0))) {
        const char *mode = next.count > 0 ? "git_children" : "disabled_no_git";
        cbm_log_info("watcher.repositories", "project", s->project_name, "count",
                     itoa_buf(next.count), "auto_refresh", worktrees ? "linked_worktrees" : mode);
    }
    s->repositories_discovered = !worktrees || next.count > 0;
    s->next_discovery_ns = now_ns() + ((int64_t)REPOSITORY_DISCOVERY_MS * US_PER_MS);
    return true;
}

static void refresh_repositories_if_due(cbm_watcher_t *w, project_state_t *s) {
    bool rediscover = atomic_exchange_explicit(&s->rediscover, false, memory_order_acq_rel);
    if (rediscover || now_ns() >= s->next_discovery_ns) {
        if (!refresh_repositories(w, s)) {
            atomic_store_explicit(&s->rediscover, true, memory_order_release);
        }
    }
}

static bool check_repository_changes(cbm_watcher_t *w, project_state_t *s, bool *changed) {
    repository_scan_t scan = {.watcher = w, .project = s};
    refresh_repositories_if_due(w, s);
    /* Failed discovery leaves known siblings available to check. */
    *changed = s->repositories_changed;
    /* Rotate first access to the shared budget, including the optional parent tree. */
    int roots = s->repository_count + (s->tree_poll ? 1 : 0);
    int start = s->next_content_root < roots ? s->next_content_root : 0;
    s->next_content_root = start + 1;
    for (int offset = 0; offset < roots; offset++) {
        if (repository_scan_cancelled(&scan)) {
            return false;
        }
        int i = (start + offset) % roots;
        if (i == s->repository_count) {
            bool tree_changed = false;
            if (!check_tree_changes(w, s, &tree_changed)) {
                return false;
            }
            *changed |= tree_changed;
            continue;
        }
        project_state_t *repository = s->repositories[i];
        repository->pending_valid = false;
        /* A removed marker must not make Git silently inherit an ancestor's
         * repository. A complete rediscovery will remove this child. */
        bool child_changed = false;
        if (!git_has_own_dot_git(repository->root_path) ||
            !check_changes(w, repository, &child_changed, NULL)) {
            atomic_store_explicit(&s->rediscover, true, memory_order_release);
            continue;
        }
        repository->pending_valid = true;
        *changed |= child_changed;
    }
    return true;
}

static void commit_git_baseline(project_state_t *s) {
    s->coarse_changed = false;
    /* Files can change after polling and before their indexed read. */
    s->coarse_index_epoch++;
    if (s->pending_branch_sig) {
        snprintf(s->last_head, sizeof(s->last_head), "%s", s->pending_head);
        s->last_branch_sig = s->pending_branch_sig;
    }
    if (s->pending_remote_sig) {
        s->last_remote_sig = s->pending_remote_sig;
    }
    if (s->pending_tree_sig) {
        s->last_tree_sig = s->pending_tree_sig;
    }
    s->last_dirty_sig = s->pending_dirty_sig;
}

/* Context for poll_once foreach callback */
typedef struct {
    cbm_watcher_t *w;
    int64_t now;
    int reindexed;
} poll_ctx_t;

static void prune_missing_project(cbm_watcher_t *w, project_state_t *s) {
    if (!w || !s || !s->project_name) {
        return;
    }

    char *project_name = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, s->project_name);
    char *root_path = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, s->root_path);
    if (!project_name || !root_path) {
        cbm_free(CBM_MEM_CLASS_OTHER, project_name);
        cbm_free(CBM_MEM_CLASS_OTHER, root_path);
        return;
    }

    bool removed = false;
    cbm_mutex_lock(&w->coordination_lock);
    bool mutation_acquired =
        !w->mutation_begin || w->mutation_begin(w->mutation_context, project_name);
    if (!mutation_acquired) {
        cbm_mutex_unlock(&w->coordination_lock);
        cbm_free(CBM_MEM_CLASS_OTHER, project_name);
        cbm_free(CBM_MEM_CLASS_OTHER, root_path);
        return;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *current = cbm_ht_get(w->projects, project_name);
    /* Deferred free (same discipline as cbm_watcher_unwatch): this state
     * is referenced by the poll_once snapshot iterating us. Re-stat
     * under the mutation lease so a root restored after the poll snapshot is
     * never pruned. */
    int stat_errno = 0;
    uint64_t now_ms = cbm_now_ms();
    bool still_eligible = current == s && strcmp(current->root_path, root_path) == 0 &&
                          cbm_watcher_root_prune_due(current->missing_root_count,
                                                     current->first_missing_ms, now_ms) &&
                          root_status(root_path, &stat_errno) == ROOT_MISSING;
    if (still_eligible) {
        defer_state_free(w, s);
        cbm_ht_delete(w->projects, project_name);
        if (w->require_git_roots) {
            cbm_ht_foreach(w->projects, retry_pruned_child, root_path);
        }
        removed = true;
    }
    cbm_mutex_unlock(&w->projects_lock);

    if (removed && w->project_pruned) {
        w->project_pruned(w->mutation_context, project_name);
    }
    if (w->mutation_begin) {
        w->mutation_end(w->mutation_context, project_name);
    }
    cbm_mutex_unlock(&w->coordination_lock);

    if (removed) {
        cbm_log_info("watcher.root_unwatched", "project", project_name, "reason", "root_missing");
    }
    cbm_free(CBM_MEM_CLASS_OTHER, project_name);
    cbm_free(CBM_MEM_CLASS_OTHER, root_path);
}

/* After a SUCCESSFUL reindex, commit the baselines OBSERVED AT CHECK TIME —
 * the state whose reindex just succeeded. A commit/edit landing during the
 * reindex is deliberately not absorbed: the next poll sees it as a new delta
 * (at-least-once, never lost). */
static void commit_baselines(cbm_watcher_t *w, project_state_t *s) {
    if (!s->is_git) {
        /* Tree strategy (#1948): the walk already refreshed the file count. */
        if (s->tree_poll) {
            s->last_tree_sig = s->pending_tree_sig;
            s->coarse_changed = false;
            s->coarse_index_epoch++;
        }
        for (int i = 0; i < s->repository_count; i++) {
            if (s->repositories[i]->pending_valid) {
                commit_git_baseline(s->repositories[i]);
            }
        }
        s->repositories_changed = false;
        return;
    }
    commit_git_baseline(s);
}

static bool poll_root_present(poll_ctx_t *ctx, project_state_t *s) {
    /* 先于基线、Git 类型和退避检查根目录，确保非 Git 项目也能及时解除失效 watcher。 */
    int stat_errno = 0;
    root_status_t rs = root_status(s->root_path, &stat_errno);
#ifdef _WIN32
    if (rs != ROOT_PRESENT && s->notifications) {
        watcher_close_notifications(s);
        s->next_git_reconcile_ns = 0;
    }
#endif
    if (rs == ROOT_UNCERTAIN) {
        /* 权限、I/O 或挂载错误不能证明目录已删除；清空缺失计数，并按错误码抑制重复日志。 */
        if (s->missing_root_count > 0) {
            s->missing_root_count = 0;
            s->first_missing_ms = 0;
        }
        if (s->last_root_stat_errno != stat_errno) {
            cbm_log_warn("watcher.root_stat_error", "project", s->project_name, "path",
                         s->root_path, "errno", itoa_buf(stat_errno));
            s->last_root_stat_errno = stat_errno;
        }
        return false;
    }
    s->last_root_stat_errno = 0;
    if (rs == ROOT_MISSING) {
        uint64_t now_ms = cbm_now_ms();
        if (s->missing_root_count == 0) {
            s->first_missing_ms = now_ms;
            cbm_log_warn("watcher.root_missing", "project", s->project_name, "path", s->root_path,
                         "polls", "1");
        }
        s->missing_root_count++;
        if (cbm_watcher_root_prune_due(s->missing_root_count, s->first_missing_ms, now_ms)) {
            prune_missing_project(ctx->w, s);
        }
        return false;
    }
    if (s->missing_root_count > 0) {
        cbm_log_info("watcher.root_restored", "project", s->project_name, "path", s->root_path);
        s->missing_root_count = 0;
        s->first_missing_ms = 0;
    }
    return true;
}

static bool poll_git_root(poll_ctx_t *ctx, project_state_t *s) {
    if (!cbm_git_is_project_root(s->root_path)) {
#ifdef _WIN32
        watcher_close_notifications(s);
        s->next_git_reconcile_ns = 0;
#endif
        if (s->is_git) {
            atomic_store_explicit(&s->rediscover, true, memory_order_release);
        }
        /* A manual graph may predate the checkout. Keep a refresh pending
         * until the root itself becomes Git, even on a clean first HEAD. */
        atomic_store_explicit(&s->refresh_pending, true, memory_order_release);
        s->is_git = false;
        s->baseline_done = false;
        refresh_repositories_if_due(ctx->w, s);
        publish_status(s, true);
        schedule_next_poll(s);
        return false;
    }
    s->is_git = true;
    refresh_repositories_if_due(ctx->w, s);
    return true;
}

static bool poll_baseline(poll_ctx_t *ctx, project_state_t *s, bool force_refresh) {
    /* An immediate check will sample the same files with the current dirty state. */
    bool check_now = force_refresh || state_needs_sync(ctx->w, s);
    if (!init_baseline(ctx->w, s, !check_now)) {
        schedule_next_poll(s);
        return false;
    }
    if (!check_now) {
#ifdef _WIN32
        if (ctx->w->require_git_roots && s->is_git) {
            watcher_open_notifications(s);
            s->check_events_after_ns = now_ns();
        }
#endif
        schedule_next_poll(s);
        return false;
    }
    return true;
}

#ifdef _WIN32
static bool defer_idle_checkout(poll_ctx_t *ctx, project_state_t *s, int_fast64_t next_poll_ns) {
    if (ctx->now >= s->next_git_reconcile_ns || !s->have_git_sample || s->index_pending ||
        next_poll_ns == 0 || atomic_load_explicit(&s->refresh_pending, memory_order_acquire) ||
        atomic_load_explicit(&s->rediscover, memory_order_acquire) ||
        ctx->now >= s->next_discovery_ns || state_needs_sync(ctx->w, s)) {
        return false;
    }
    /* An adaptive poll interval need not divide the reconciliation period. */
    int64_t next_idle = ctx->now + ((int64_t)s->interval_ms * US_PER_MS);
    if (next_idle > s->next_git_reconcile_ns) {
        next_idle = s->next_git_reconcile_ns;
    }
    atomic_store(&s->next_poll_ns, next_idle);
    return true;
}

static void refresh_git_notifications(poll_ctx_t *ctx, project_state_t *s, bool idle) {
    bool reconcile = ctx->now >= s->next_git_reconcile_ns;
    if (ctx->w->require_git_roots && s->is_git && (reconcile || (s->notifications && !idle))) {
        watcher_close_notifications(s);
        watcher_open_notifications(s);
        if (reconcile) {
            s->next_git_reconcile_ns = ctx->now + ((int64_t)GIT_NOTIFICATION_CHECK_MS * US_PER_MS);
        }
    }
}
#endif

static bool poll_needs_index(poll_ctx_t *ctx, project_state_t *s) {
    int_fast64_t next_poll_ns = atomic_load_explicit(&s->next_poll_ns, memory_order_acquire);
    if (ctx->now < next_poll_ns) {
        return false;
    }
#ifdef _WIN32
    bool notifications_idle = false;
#endif
    if (ctx->w->require_git_roots) {
#ifdef _WIN32
        notifications_idle = watcher_notifications_idle(s);
        if (notifications_idle && defer_idle_checkout(ctx, s, next_poll_ns)) {
            return false;
        }
        s->check_events_after_ns = 0;
#endif
        if (!poll_git_root(ctx, s)) {
            return false;
        }
    }
    bool force_refresh = atomic_load_explicit(&s->refresh_pending, memory_order_acquire);

    s->coarse_budget = watcher_content_budget();
    if (!s->baseline_done && !poll_baseline(ctx, s, force_refresh)) {
        return false;
    }

    /* Async completion must acknowledge its original sample, including children. */
    bool changed = s->index_pending;
    bool checked = true;
    if (!s->index_pending) {
        bool observed = false;
#ifdef _WIN32
        refresh_git_notifications(ctx, s, notifications_idle);
#endif
        checked = s->is_git ? check_changes(ctx->w, s, &changed, &observed)
                            : check_repository_changes(ctx->w, s, &changed);
#ifdef _WIN32
        s->have_git_sample = observed && !changed && !force_refresh;
#endif
    }
    if (force_refresh) {
        changed = true;
    }
    if (!checked) {
        schedule_next_poll(s);
        return false;
    }
    if (!s->index_pending) {
        publish_status(s, true);
    }
    if (!changed && !state_needs_sync(ctx->w, s)) {
        s->index_retry_logged = false;
#ifdef _WIN32
        if (s->have_git_sample) {
            s->check_events_after_ns = now_ns() + (SLEEP_CHUNK_MS * US_PER_MS);
        }
#endif
        schedule_next_poll(s);
        return false;
    }

    if (ctx->w->require_git_roots && !cbm_git_is_project_root(s->root_path)) {
        schedule_next_poll(s);
        return false;
    }
    return true;
}

static bool admit_index(poll_ctx_t *ctx, project_state_t *s) {
    /* Trigger reindex: admit under projects_lock so unwatch/replacement and
     * callback entry are strictly ordered. */
    cbm_mutex_lock(&ctx->w->projects_lock);
    bool admitted = atomic_load_explicit(&s->registered, memory_order_acquire) &&
                    !atomic_load_explicit(&ctx->w->stopped, memory_order_acquire) &&
                    cbm_ht_get(ctx->w->projects, s->project_name) == s;
    if (admitted && ctx->w->index_fn) {
        /* A pending result can acknowledge only the requests that preceded
         * its submission. A retired callback may request another sync later. */
        if (!s->index_pending) {
            s->index_sync_target = s->sync_requested_seq;
            s->index_finished_ns = 0;
            s->completion_ready = false;
        }
        s->in_callback = true;
    }
    cbm_mutex_unlock(&ctx->w->projects_lock);
    return admitted;
}

static bool finish_index(poll_ctx_t *ctx, project_state_t *s, int rc, int64_t *anchor_ns) {
    /* Re-check registration generation under projects_lock before
     * accepting the callback result. A registration retired mid-callback
     * must never commit baselines or count as published, and any live
     * replacement must be synchronized on the next poll. */
    cbm_mutex_lock(&ctx->w->projects_lock);
    s->in_callback = false;
    int64_t finished_ns = s->index_finished_ns;
    if (rc != CBM_WATCHER_INDEX_PENDING) {
        s->completion_ready = false;
    }
    project_state_t *current = cbm_ht_get(ctx->w->projects, s->project_name);
    bool still_current = current == s && atomic_load_explicit(&s->registered, memory_order_acquire);
    if (!still_current) {
        if (current != NULL) {
            current->sync_requested_seq++;
            current->poll_requested = true;
        }
    } else if (rc == 0) {
        s->sync_completed_seq = s->index_sync_target;
        if (s->sync_completed_seq < s->sync_requested_seq || atomic_load(&s->refresh_pending)) {
            s->poll_requested = true;
        }
    }
    cbm_mutex_unlock(&ctx->w->projects_lock);

    if (!still_current) {
        cbm_log_info("watcher.index.retired", "project", s->project_name, "path", s->root_path);
        return false;
    }
    s->index_pending = rc == CBM_WATCHER_INDEX_PENDING;
    *anchor_ns = finished_ns && !s->index_pending ? finished_ns : now_ns();
    if (!s->index_pending) {
        if (rc != 0 && s->index_refresh) {
            atomic_store_explicit(&s->refresh_pending, true, memory_order_release);
        }
        s->index_refresh = false;
    }
    return true;
}

static int index_delay_ms(poll_ctx_t *ctx, project_state_t *s, int rc, int64_t anchor_ns) {
    if (rc == 0) {
        ctx->reindexed++;
        s->index_failures = 0;
        s->index_retry_logged = false;
        commit_baselines(ctx->w, s);
        int64_t elapsed_ms = (anchor_ns - s->index_started_ns) / US_PER_MS;
        int delay_ms = cbm_watcher_success_delay_ms(s->interval_ms, elapsed_ms);
#ifdef _WIN32
        s->check_events_after_ns =
            anchor_ns + (cbm_watcher_success_delay_ms(SLEEP_CHUNK_MS, elapsed_ms) * US_PER_MS);
#endif
        if (delay_ms > s->interval_ms) {
            cbm_log_info("watcher.cooldown", "project", s->project_name, "delay_ms",
                         itoa_buf(delay_ms));
        }
        return delay_ms;
    }
    if (s->index_pending) {
        /* A prior failure must not defer collection of an admitted job. */
        return s->interval_ms;
    }
    if (rc > 0) {
        if (!s->index_retry_logged) {
            cbm_log_info("watcher.index.retry", "project", s->project_name);
            s->index_retry_logged = true;
        }
    } else {
        s->index_retry_logged = false;
        /* itoa_buf returns one shared per-thread buffer, so two of them
         * in one call would print the same value twice. */
        char rc_text[CBM_SZ_32];
        char streak_text[CBM_SZ_32];
        if (s->index_failures < INT_MAX) {
            s->index_failures++;
        }
        (void)snprintf(rc_text, sizeof(rc_text), "%d", rc);
        (void)snprintf(streak_text, sizeof(streak_text), "%d", s->index_failures);
        cbm_log_warn("watcher.index.err", "project", s->project_name, "rc", rc_text, "consecutive",
                     streak_text);
        if (s->index_failures == INDEX_FAIL_SUSTAINED) {
            cbm_log_warn("watcher.index.sustained_failure", "project", s->project_name,
                         "consecutive", streak_text);
        }
    }
    return cbm_watcher_index_backoff_ms(s->interval_ms, s->index_failures);
}

static void poll_project(poll_ctx_t *ctx, project_state_t *s) {
    if (!s || !atomic_load_explicit(&s->registered, memory_order_acquire) ||
        !poll_root_present(ctx, s) || !poll_needs_index(ctx, s)) {
        return;
    }
    if (!admit_index(ctx, s)) {
        /* Git inspection can take long enough for the final owning daemon
         * session to disconnect or replace the root. Unwatch/replacement
         * tombstones the snapshot state; do not admit an index callback
         * after that ownership boundary. */
        return;
    }
    if (!s->index_pending) {
        cbm_log_info("watcher.changed", "project", s->project_name, "strategy",
                     s->is_git ? "git" : (s->tree_poll ? "tree" : "git_children"));
    }
    int delay_ms;
    int64_t anchor_ns = now_ns();
    if (ctx->w->index_fn) {
        if (!s->index_pending) {
            s->index_refresh =
                atomic_exchange_explicit(&s->refresh_pending, false, memory_order_acq_rel);
            s->index_started_ns = now_ns();
        }
        active_callback_t prev_cb = g_active_callback;
        g_active_callback = (active_callback_t){
            .watcher = ctx->w,
            .state = s,
            .generation = s->generation,
        };
        int rc = ctx->w->index_fn(s->project_name, s->root_path, ctx->w->user_data);
        g_active_callback = prev_cb;

        if (!finish_index(ctx, s, rc, &anchor_ns)) {
            return;
        }
        delay_ms = index_delay_ms(ctx, s, rc, anchor_ns);
    } else {
        delay_ms = cbm_watcher_index_backoff_ms(s->interval_ms, s->index_failures);
    }
    atomic_store_explicit(&s->next_poll_ns, anchor_ns + ((int64_t)delay_ms * US_PER_MS),
                          memory_order_release);
}

/* Callback to snapshot project state pointers into an array. */
typedef struct {
    project_state_t **items;
    int count;
    int cap;
    bool early;
    int64_t now;
} snapshot_ctx_t;

static void snapshot_project(const char *key, void *val, void *ud) {
    (void)key;
    snapshot_ctx_t *sc = ud;
    project_state_t *s = val;
    if (!s || s->in_poll || sc->count >= sc->cap) {
        return;
    }
    bool requested = s->poll_requested || (s->index_pending && s->completion_ready);
#ifdef _WIN32
    /* A nonblocking handle check is safe here only while no poll owns the state. */
    if (!requested && s->notifications && s->check_events_after_ns &&
        sc->now >= s->check_events_after_ns && !watcher_notifications_idle(s)) {
        requested = true;
    }
#endif
    if (!requested && sc->early) {
        /* Don't round a project deadline up to the following full pass.
         * Missing roots still get one observation per full pass. */
        int64_t due = atomic_load(&s->next_poll_ns);
        if (!due || due > sc->now || s->missing_root_count || s->last_root_stat_errno) {
            return;
        }
    }
    if (!sc->items) {
        sc->items = malloc((size_t)sc->cap * sizeof(*sc->items));
        if (!sc->items) {
            sc->cap = 0;
            return;
        }
    }
    if (requested) {
        s->poll_requested = false;
        s->completion_ready = false;
        atomic_store(&s->next_poll_ns, 0);
    }
    s->in_poll = true;
    sc->items[sc->count++] = s;
}

static int watcher_poll(cbm_watcher_t *w, bool early) {
    if (!w) {
        return 0;
    }

    /* Snapshot project pointers under lock, then poll without holding it.
     * This keeps the critical section small — poll_project does git I/O
     * and may invoke index_fn which runs the full pipeline. */
    drain_pending_free(w);

    cbm_mutex_lock(&w->projects_lock);
    int n = cbm_ht_count(w->projects);
    if (n == 0) {
        cbm_mutex_unlock(&w->projects_lock);
        return 0;
    }
    snapshot_ctx_t sc = {.cap = n, .early = early, .now = now_ns()};
    cbm_ht_foreach(w->projects, snapshot_project, &sc);
    cbm_mutex_unlock(&w->projects_lock);

    poll_ctx_t ctx = {.w = w};
    for (int i = 0; i < sc.count; i++) {
        ctx.now = now_ns();
        poll_project(&ctx, sc.items[i]);
    }
    if (sc.count > 0) {
        cbm_mutex_lock(&w->projects_lock);
        for (int i = 0; i < sc.count; i++) {
            sc.items[i]->in_poll = false;
        }
        cbm_mutex_unlock(&w->projects_lock);
    }
    free(sc.items);
    return ctx.reindexed;
}

int cbm_watcher_poll_once(cbm_watcher_t *w) {
    return watcher_poll(w, false);
}

/* ── Blocking run loop ──────────────────────────────────────────── */

static void cancel_active_git_entry(const char *key, void *value, void *user_data) {
    (void)key;
    (void)user_data;
    project_state_t *state = value;
    if (state && state->active_git) {
        (void)cbm_subprocess_request_cancel(state->active_git);
    }
}

void cbm_watcher_stop(cbm_watcher_t *w) {
    if (w) {
        atomic_store_explicit(&w->stopped, 1, memory_order_release);
        cbm_mutex_lock(&w->projects_lock);
        cbm_ht_foreach(w->projects, cancel_active_git_entry, NULL);
        for (project_state_t *state = w->pending_free; state; state = state->next_pending_free) {
            if (state->active_git) {
                (void)cbm_subprocess_request_cancel(state->active_git);
            }
        }
        cbm_mutex_unlock(&w->projects_lock);
    }
}

int cbm_watcher_run(cbm_watcher_t *w, int base_interval_ms) {
    if (!w) {
        return CBM_NOT_FOUND;
    }
    if (base_interval_ms <= 0) {
        base_interval_ms = POLL_BASE_MS;
    }

    atomic_store_explicit(&w->running, true, memory_order_release);
    cbm_log_info("watcher.start", "interval_ms", base_interval_ms > 999 ? "multi-sec" : "fast");

    uint64_t next_full_ms = 0;
    while (!atomic_load(&w->stopped)) {
        bool early = cbm_now_ms() < next_full_ms;
        watcher_poll(w, early);
        if (!early) {
            next_full_ms = cbm_now_ms() + (uint64_t)base_interval_ms;
        }
        uint64_t now = cbm_now_ms();
        if (now < next_full_ms && !atomic_load(&w->stopped)) {
            uint64_t wait = next_full_ms - now;
            cbm_usleep((unsigned)(wait < SLEEP_CHUNK_MS ? wait : SLEEP_CHUNK_MS) *
                       CBM_MSEC_PER_SEC);
        }
    }

    atomic_store_explicit(&w->running, false, memory_order_release);
    cbm_log_info("watcher.stop");
    return 0;
}

#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
/* Test seam: expose one project's dirty-state signatures so a failing
 * watcher assertion can print WHY. The watcher-poll flake family blocked
 * two releases precisely because a bare count assert cannot distinguish
 * "the poll saw an unchanged signature" (sigs equal — a detection miss)
 * from "the reindex path itself misbehaved" (sigs differ). Returns 0 and
 * fills the committed and pending signatures, or nonzero when the project
 * is not watched. */
int cbm_watcher_test_dirty_sigs(cbm_watcher_t *w, const char *project, uint64_t *last_out,
                                uint64_t *pending_out) {
    if (!w || !project) {
        return -1;
    }
    project_state_t *s = cbm_ht_get(w->projects, project);
    if (!s) {
        return -1;
    }
    if (last_out) {
        *last_out = s->last_dirty_sig;
    }
    if (pending_out) {
        *pending_out = s->pending_dirty_sig;
    }
    return 0;
}

int cbm_watcher_test_pending_free_count(cbm_watcher_t *w) {
    if (!w) {
        return -1;
    }
    cbm_mutex_lock(&w->projects_lock);
    int count = 0;
    for (project_state_t *state = w->pending_free; state; state = state->next_pending_free) {
        count++;
    }
    cbm_mutex_unlock(&w->projects_lock);
    return count;
}

bool cbm_watcher_test_close_git_output(FILE *file) {
    return watcher_git_output_close(file);
}

void cbm_watcher_test_set_clock_ns(int64_t ns) {
    test_clock_ns = ns;
}

void cbm_watcher_test_force_coarse_ctime(bool enabled) {
    test_coarse_ctime = enabled;
}

size_t cbm_watcher_test_content_scan(size_t budget, const char *unreadable) {
    size_t opens = test_coarse_opens;
    test_coarse_opens = 0;
    test_coarse_budget = budget;
    test_coarse_unreadable = unreadable;
    return opens;
}

int64_t cbm_watcher_test_next_poll_ns(cbm_watcher_t *w, const char *project) {
    if (!w || !project) {
        return -1;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *s = cbm_ht_get(w->projects, project);
    int64_t next = s ? atomic_load_explicit(&s->next_poll_ns, memory_order_acquire) : -1;
    cbm_mutex_unlock(&w->projects_lock);
    return next;
}

#ifdef _WIN32
/* Leave a live request outstanding until the test writes to its directory. */
bool cbm_watcher_test_delay_notification(cbm_watcher_t *w, const char *project) {
    project_state_t *s = cbm_ht_get(w->projects, project);
    if (!s || s->notifications)
        return false;
    s->notifications = cbm_calloc(CBM_MEM_CLASS_OTHER, sizeof(*s->notifications));
    if (!s->notifications || !watcher_listen_directory(s->notifications, s->root_path)) {
        watcher_close_notifications(s);
        return false;
    }
    s->notifications->directories[0]->delay_cancel = true;
    return true;
}

unsigned cbm_watcher_test_directory_count(void) {
    return atomic_load(&watcher_directory_count);
}

/* Test-only observation of a single-threaded poll. */
int64_t cbm_watcher_test_notification_deadline(cbm_watcher_t *w, const char *project) {
    project_state_t *s = cbm_ht_get(w->projects, project);
    return s && s->notifications ? s->next_git_reconcile_ns : 0;
}

unsigned cbm_watcher_test_git_samples(cbm_watcher_t *w, const char *project) {
    project_state_t *s = cbm_ht_get(w->projects, project);
    return s ? s->git_samples : 0;
}
#endif
#endif
