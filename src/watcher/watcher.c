/*
 * watcher.c — Git-based file change watcher.
 *
 * The daemon checks Git project roots for HEAD and worktree changes.
 * Its non-Git watches discover independent Git projects for registration.
 *
 * Per-project state tracks:
 *   - Last git HEAD hash (detects commits, checkout, pull)
 *   - Dirty-state signature (#937): porcelain entries + per-file size/mtime,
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
#include "foundation/mem_core.h"
#include "foundation/hash_table.h"
#include "foundation/compat.h"
#include "foundation/compat_thread.h"
#include "foundation/compat_fs.h"
#include "foundation/platform.h"
#include "foundation/str_util.h"
#include "foundation/subprocess.h"
#include "discover/discover.h"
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
    uint64_t sync_requested_seq;
    uint64_t sync_completed_seq;
    /* Published only while one supervised Git command is active. Access is
     * serialized by watcher->projects_lock; cancellation itself is atomic. */
    cbm_subprocess_t *active_git;
    /* Room for Git's 64-hex SHA-256 object ID plus newline/NUL while reading. */
    char last_head[CBM_SZ_128];  /* git HEAD hash (committed baseline) */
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
    /* Non-git tree signature (#1948), same commit discipline as the dirty
     * signature. 0 = unknown: the baseline never adopts the tree as already
     * indexed, so the first poll reindexes once (at-least-once, like a tree
     * that is already dirty at a git baseline). Signatures are never 0. */
    uint64_t last_tree_sig;
    uint64_t pending_tree_sig;
    char pending_head[CBM_SZ_128]; /* HEAD observed at check time */
    /* Consecutive hard index failures (index_fn < 0). A hard error is
     * usually persistent — a poisoned coordination endpoint, an unreadable
     * DB — so retrying it at the plain poll interval re-forks a worker that
     * fails identically, for as long as the daemon lives. #937 deliberately
     * leaves the baseline uncommitted so the change is never lost; this
     * decays the retry cadence so "never lost" does not also mean "retried
     * forever". Reset to 0 by any successful reindex. */
    int index_failures;
    bool index_retry_logged; /* 同一轮忙碌重试只记录一次，成功后复位。 */
    /* Repository-relative prefix for porcelain paths. The legacy POSIX
     * submodule probe also needs the relative hop back to the repo root. */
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

/* Sleep chunk for responsive shutdown (ms) */
#define SLEEP_CHUNK_MS 500

/* Git is external and repository-controlled configuration may activate slow
 * helpers (for example fsmonitor). Every invocation therefore has both a hard
 * wall-clock deadline and a finite capture budget. */
#define WATCHER_GIT_DEADLINE_MS 30000
#define WATCHER_GIT_OUTPUT_MAX (64U * 1024U * 1024U)
#define WATCHER_GIT_HEAD_MAX 4096U
#define WATCHER_GIT_USAGE_EXIT 129
#define WATCHER_GIT_POLL_US 10000U

/* ── Time helper ────────────────────────────────────────────────── */

#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
/* Test seam: nonzero freezes the watcher's scheduling clock at this value. */
static int64_t test_clock_ns = 0;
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

static bool watcher_windows_git_candidate(const wchar_t *entry, size_t entry_length,
                                          char output[CBM_SZ_4K]) {
    while (entry_length > 0U && (entry[0] == L' ' || entry[0] == L'\t')) {
        entry++;
        entry_length--;
    }
    while (entry_length > 0U &&
           (entry[entry_length - 1U] == L' ' || entry[entry_length - 1U] == L'\t')) {
        entry_length--;
    }
    if (entry_length >= 2U && entry[0] == L'"' && entry[entry_length - 1U] == L'"') {
        entry++;
        entry_length -= 2U;
    }
    while (entry_length > 0U && (entry[0] == L' ' || entry[0] == L'\t')) {
        entry++;
        entry_length--;
    }
    while (entry_length > 0U &&
           (entry[entry_length - 1U] == L' ' || entry[entry_length - 1U] == L'\t')) {
        entry_length--;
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

/* Run one literal argv vector in a contained process tree. active_git is
 * published under projects_lock before supervision starts, so stop/unwatch can
 * request cancellation without racing destruction of the handle. */
static watcher_git_status_t watcher_git_run(cbm_watcher_t *w, project_state_t *state,
                                            const char *const *argv, size_t output_limit,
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
    if (atomic_load_explicit(&w->stopped, memory_order_acquire) ||
        !atomic_load_explicit(&state->registered, memory_order_acquire)) {
        return WATCHER_GIT_CANCELLED;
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

    bool cancelled = false;
    bool deadline_expired = false;
    bool output_exceeded = false;
    bool publication_conflict = false;
    cbm_mutex_lock(&w->projects_lock);
    if (state->active_git) {
        publication_conflict = true;
        cancelled = cbm_subprocess_request_cancel(process);
    } else {
        state->active_git = process;
    }
    if (!cancelled && (atomic_load_explicit(&w->stopped, memory_order_acquire) ||
                       !atomic_load_explicit(&state->registered, memory_order_acquire))) {
        cancelled = cbm_subprocess_request_cancel(process);
    }
    cbm_mutex_unlock(&w->projects_lock);

    uint64_t started_at = cbm_now_ms();
    cbm_proc_result_t result = {0};
    for (;;) {
        uint64_t now = cbm_now_ms();
        if (!cancelled && (atomic_load_explicit(&w->stopped, memory_order_acquire) ||
                           !atomic_load_explicit(&state->registered, memory_order_acquire))) {
            cancelled = cbm_subprocess_request_cancel(process);
        }
        if (!cancelled && now - started_at >= WATCHER_GIT_DEADLINE_MS) {
            deadline_expired = true;
            cancelled = cbm_subprocess_request_cancel(process);
        }
        if (!cancelled && output_limit > 0) {
            int64_t observed_size = watcher_git_output_size(output);
            if (observed_size > 0 && (uint64_t)observed_size > output_limit) {
                output_exceeded = true;
                cancelled = cbm_subprocess_request_cancel(process);
            }
        }
        cbm_proc_poll_t polled = cbm_subprocess_poll(process, &result);
        if (polled == CBM_PROC_POLL_TERMINAL) {
            break;
        }
        if (polled == CBM_PROC_POLL_ERROR) {
            /* Valid owned handles have no ERROR transition. Fail closed, but
             * continue polling so the contained tree is never abandoned. */
            cancelled = cbm_subprocess_request_cancel(process) || cancelled;
        }
        cbm_usleep(WATCHER_GIT_POLL_US);
    }

    cbm_mutex_lock(&w->projects_lock);
    if (state->active_git == process) {
        state->active_git = NULL;
    }
    cbm_mutex_unlock(&w->projects_lock);
    cbm_subprocess_destroy(process);

    watcher_git_status_t status = WATCHER_GIT_OK;
    if (publication_conflict || !result.tree_quiesced || result.supervision_failed) {
        status = WATCHER_GIT_SUPERVISION_FAILED;
    } else if (output_exceeded) {
        status = WATCHER_GIT_OUTPUT_LIMIT;
    } else if (deadline_expired) {
        status = WATCHER_GIT_DEADLINE;
    } else if (result.cancellation_requested || cancelled) {
        status = WATCHER_GIT_CANCELLED;
    } else if (result.outcome != CBM_PROC_CLEAN) {
        if (output && result.outcome == CBM_PROC_EXIT_NONZERO) {
            output->exit_code = result.exit_code;
        }
        status = WATCHER_GIT_COMMAND_FAILED;
    }

    if (status == WATCHER_GIT_OK && output_limit > 0) {
        int64_t final_size = watcher_git_output_size(output);
        if (final_size < 0) {
            status = WATCHER_GIT_SUPERVISION_FAILED;
        } else if ((uint64_t)final_size > output_limit) {
            status = WATCHER_GIT_OUTPUT_LIMIT;
        } else {
            output->size = (size_t)final_size;
        }
    }
    if (status != WATCHER_GIT_OK) {
        watcher_git_output_cleanup(output);
    }
    if (status == WATCHER_GIT_DEADLINE || status == WATCHER_GIT_OUTPUT_LIMIT ||
        status == WATCHER_GIT_SUPERVISION_FAILED) {
        cbm_log_warn("watcher.git.failed", "project", state->project_name, "reason",
                     status == WATCHER_GIT_DEADLINE
                         ? "deadline"
                         : (status == WATCHER_GIT_OUTPUT_LIMIT ? "output_limit" : "supervision"));
    }
    return status;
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

static watcher_git_status_t git_head(cbm_watcher_t *w, project_state_t *state, char *out,
                                     size_t out_size) {
    if (!out || out_size < 2) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    out[0] = '\0';
    const char *argv[] = {"git", "-C", state->root_path, "rev-parse", "HEAD", NULL};
    watcher_git_output_t output;
    watcher_git_status_t status = watcher_git_run(w, state, argv, WATCHER_GIT_HEAD_MAX, &output);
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

/* Fold a listed path's (size, mtime) into the signature so an in-place edit
 * of an already-dirty file still produces a new signature. A failed stat
 * (deleted file, quoting artifact) degrades to the entry text alone — the
 * deletion itself is represented by the porcelain status.
 *
 * cbm_path_info_utf8 rather than raw stat(): on Windows, stat()'s st_mtime
 * is SECOND-granularity, so two edits inside one second with an unchanged
 * size produced the same signature — a missed reindex the Windows leg
 * caught as test_watcher:2045. The path-info helper reads FILETIME (100ns
 * ticks) and handles non-ASCII paths. A transiently unreadable file (AV
 * real-time scan holding a just-written file) gets ONE short retry so the
 * degradation stays for genuinely-gone files only. */
static uint64_t sig_fold_path_stat(uint64_t h, const char *root_path, const char *cdup,
                                   const char *rel) {
    char abs[CBM_SZ_4K];
    int written = snprintf(abs, sizeof(abs), "%s/%s%s", root_path, cdup ? cdup : "", rel);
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
        h = sig_fold(h, &info.mtime_ns, sizeof(info.mtime_ns));
        h = sig_fold(h, &info.size, sizeof(info.size));
    }
    return h;
}

#define WATCHER_IGNORE_FILE ".cbmignore"
#define WATCHER_IGNORE_FILE_MAX (1024U * 1024U)

typedef struct {
    cbm_ignore_checked_control_t control;
    cbm_ignore_checked_t *owner;
    const cbm_ignore_program_t *program;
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
    return atomic_load_explicit(&ignore->watcher->stopped, memory_order_acquire) ||
           !atomic_load_explicit(&ignore->project->registered, memory_order_acquire);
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

static bool watcher_path_relevance(watcher_ignore_t *ignore, char *path,
                                   watcher_path_status_t path_status, bool *relevant) {
    *relevant = path != NULL;
    if (path && strncmp(path, CBM_ARTIFACT_DIR, sizeof(CBM_ARTIFACT_DIR) - 1) == 0 &&
        (path[sizeof(CBM_ARTIFACT_DIR) - 1] == '/' || path[sizeof(CBM_ARTIFACT_DIR) - 1] == '\0')) {
        *relevant = false;
        return true;
    }
    if (path && ignore->watcher->require_git_roots &&
        (watcher_temporary_parent(path) || watcher_child_worktree_path(ignore->project, path))) {
        *relevant = false;
        return true;
    }
    if (!path || !ignore->program) {
        return true;
    }
#ifdef _WIN32
    /* A removed path's previous worktree spelling cannot be checked. */
    if (path_status == WATCHER_STATUS_REMOVED) {
        return true;
    }
#else
    (void)path_status;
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
        cbm_ignore_decision_t decision;
        cbm_ignore_checked_status_t status =
            cbm_ignore_checked_match(ignore->owner, ignore->program, path, len, slash != NULL,
                                     &ignore->control, &decision, NULL);
        bool ignored = status == CBM_IGNORE_CHECKED_OK && decision == CBM_IGNORE_IGNORED;
#ifdef _WIN32
        /* Untracked paths in porcelain already have the worktree spelling. */
        if (ignored && path_status == WATCHER_STATUS_TRACKED &&
            !watcher_verify_ignored_case(ignore, path, len, slash != NULL)) {
            ignored = false;
        }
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

/* 1: complete token, 0: end of stream, -1: failed or malformed capture. */
static int read_status_token(FILE *file, char *token, size_t capacity, bool allow_header) {
    size_t len = 0;
    int c;
    while ((c = fgetc(file)) != EOF && c != '\0') {
        if (len + 1 == capacity) {
            /* A ref in an unused v2 header can be longer than a path.
             * Still require its NUL terminator. Never truncate OIDs or paths. */
            if (allow_header && len >= sizeof(WATCHER_GIT_OID_HEADER) - 1 && token[0] == '#' &&
                token[1] == ' ' &&
                memcmp(token, WATCHER_GIT_OID_HEADER, sizeof(WATCHER_GIT_OID_HEADER) - 1) != 0) {
                do {
                    c = fgetc(file);
                } while (c != EOF && c != '\0');
                token[2] = '\0';
                return c == '\0' ? 1 : -1;
            }
            return -1;
        }
        token[len++] = (char)c;
    }
    token[len] = '\0';
    if (c == EOF) {
        return len == 0 && !ferror(file) ? 0 : -1;
    }
    return len > 0 ? 1 : -1;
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

static bool watcher_fold_status(FILE *file, project_state_t *state, watcher_ignore_t *ignore,
                                uint64_t *hash, bool *any, char *head) {
    /* An unmerged v2 record can include three 64-hex object IDs, plus modes. */
    char entry[CBM_SZ_4K + CBM_SZ_256];
    char origin[CBM_SZ_4K];
    bool have_head = false;
    bool read_entries = false;
    int rc;
    size_t capacity = head ? sizeof(entry) : CBM_SZ_4K + 3;
    while ((rc = read_status_token(file, entry, capacity, head && !read_entries)) > 0) {
        if (watcher_ignore_cancelled(ignore)) {
            return false;
        }
        if (head && entry[0] == '#') {
            if (read_entries || entry[1] != ' ') {
                return false;
            }
            if (strncmp(entry, WATCHER_GIT_OID_HEADER, sizeof(WATCHER_GIT_OID_HEADER) - 1) == 0) {
                const char *oid = entry + sizeof(WATCHER_GIT_OID_HEADER) - 1;
                size_t len = strlen(oid);
                if (have_head) {
                    return false;
                }
                if (strcmp(oid, "(initial)") == 0) {
                    head[0] = '\0';
                } else if ((len == 40 || len == 64) && strspn(oid, "0123456789abcdef") == len) {
                    memcpy(head, oid, len + 1);
                } else {
                    return false;
                }
                have_head = true;
            }
            continue;
        }
        read_entries = true;
        if ((head && (!have_head || !watcher_status_v2_entry(entry))) || strlen(entry) <= 3 ||
            entry[2] != ' ') {
            return false;
        }
        bool paired = entry[0] == 'R' || entry[0] == 'C' || entry[1] == 'R' || entry[1] == 'C';
        if (paired && read_status_token(file, origin, sizeof(origin), false) != 1) {
            return false;
        }
        char *destination = project_relative_path(state->repo_prefix, entry + 3);
        char *source = paired ? project_relative_path(state->repo_prefix, origin) : NULL;
        bool destination_relevant;
        bool source_relevant;
        watcher_path_status_t path_status = WATCHER_STATUS_TRACKED;
        if (entry[0] == '?' && entry[1] == '?') {
            path_status = WATCHER_STATUS_UNTRACKED;
        } else if (entry[0] == 'D' || entry[1] == 'D') {
            path_status = WATCHER_STATUS_REMOVED;
        }
        if (!watcher_path_relevance(ignore, destination, path_status, &destination_relevant) ||
            !watcher_path_relevance(ignore, source, WATCHER_STATUS_REMOVED, &source_relevant)) {
            return false;
        }
        if (!destination_relevant && !source_relevant) {
            continue;
        }
        *any = true;
        *hash = sig_fold(*hash, entry, strlen(entry) + 1);
        if (destination_relevant) {
            *hash = sig_fold_path_stat(*hash, state->root_path, NULL, destination);
        }
        if (paired) {
            *hash = sig_fold(*hash, origin, strlen(origin) + 1);
        }
    }
    return rc == 0 && (!head || have_head);
}

/* Signature of the current dirty state: FNV-1a over the entries of
 * `git status --porcelain -uall -z` plus each listed path's (size, mtime).
 * Includes .cbmignore bytes even when Git hides that file. Returns 0 for a
 * clean tree without .cbmignore. Two polls over an untouched tree yield
 * the same value; editing a dirty file, adding/removing one, or reverting
 * the tree to clean each yield a new one. -uall lists files inside
 * untracked directories individually (a nested addition under `?? dir/`
 * would otherwise be invisible); -z gives unquoted NUL-separated paths that
 * hash identically across polls and stat cleanly. */
static watcher_git_status_t git_worktree_signature(cbm_watcher_t *w, project_state_t *state,
                                                   uint64_t *signature_out, char *head,
                                                   bool *retry_legacy) {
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
    /* Request the OID without walking the upstream's commit history. */
    const char *combined_argv[] = {"git",
                                   "--no-optional-locks",
                                   "-c",
                                   "status.showStash=false",
                                   "-C",
                                   state->root_path,
                                   "status",
                                   "--porcelain=v2",
                                   "--branch",
                                   "--no-ahead-behind",
                                   "-uall",
                                   "-z",
                                   "--",
                                   ".",
                                   ":(exclude)" CBM_ARTIFACT_DIR,
                                   NULL};
    const char *legacy_argv[] = {"git",
                                 "--no-optional-locks",
                                 "-C",
                                 state->root_path,
                                 "status",
                                 "--porcelain",
                                 "-uall",
                                 "-z",
                                 "--",
                                 ".",
                                 ":(exclude)" CBM_ARTIFACT_DIR,
                                 NULL};
    watcher_git_output_t output;
    watcher_git_status_t status = watcher_git_run(w, state, head ? combined_argv : legacy_argv,
                                                  WATCHER_GIT_OUTPUT_MAX, &output);
    if (retry_legacy) {
        /* Older Git rejects the combined flags with a usage error. The more
         * verbose v2 output may also reach the cap before v1 would. */
        *retry_legacy =
            status == WATCHER_GIT_OUTPUT_LIMIT ||
            (status == WATCHER_GIT_COMMAND_FAILED && output.exit_code == WATCHER_GIT_USAGE_EXIT);
    }
    if (status != WATCHER_GIT_OK) {
        return status;
    }
    FILE *fp = watcher_git_output_reader(&output);
    if (!fp) {
        watcher_git_output_cleanup(&output);
        return WATCHER_GIT_SUPERVISION_FAILED;
    }

    uint64_t h = SIG_FNV_OFFSET;
    bool any = false;
    watcher_ignore_t ignore = {
        .control = {.deadline_ms = cbm_now_ms() + WATCHER_GIT_DEADLINE_MS,
                    .cancelled = watcher_ignore_cancelled,
                    .context = &ignore},
        .watcher = w,
        .project = state->owner ? state->owner : state,
    };
    bool parsed = watcher_load_ignore(state->root_path, &ignore, &h, &any);
    if (parsed) {
        uint64_t rules_hash = h;
        bool have_rules = any;
        parsed = watcher_fold_status(fp, state, &ignore, &h, &any, head);
        if (!parsed && ignore.program && !watcher_ignore_cancelled(&ignore) && !ferror(fp) &&
            fseek(fp, 0, SEEK_SET) == 0) {
            /* An incomplete ignore evaluation cannot hide Git changes. */
            ignore.program = NULL;
            h = rules_hash;
            any = have_rules;
            parsed = watcher_fold_status(fp, state, &ignore, &h, &any, head);
        }
    }
    parsed = !watcher_ignore_cancelled(&ignore) && parsed;
    parsed = watcher_git_output_close(fp) && parsed;
    cbm_ignore_checked_free(ignore.owner);
    watcher_git_output_cleanup(&output);
    if (!parsed) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }

#if !defined(_WIN32)
    /* `submodule foreach` necessarily evaluates its final fixed argument in
     * Git's documented POSIX-shell environment. No repository/user text is
     * interpolated into that argument; the outer process is still argv-spawned
     * and its complete descendant tree remains supervised. */
    const char *submodule_argv[] = {
        "git",
        "--no-optional-locks",
        "-C",
        state->root_path,
        "submodule",
        "foreach",
        "--quiet",
        "--recursive",
        "git status --porcelain -uall 2>/dev/null | sed -e \"s@^\\(..\\) @\\1 $displaypath/@\"",
        NULL,
    };
    watcher_git_status_t submodule_status =
        watcher_git_run(w, state, submodule_argv, WATCHER_GIT_OUTPUT_MAX, &output);
    if (submodule_status == WATCHER_GIT_OK) {
        fp = watcher_git_output_reader(&output);
        if (!fp) {
            watcher_git_output_cleanup(&output);
            return WATCHER_GIT_SUPERVISION_FAILED;
        }
        char line[CBM_SZ_4K];
        while (fgets(line, sizeof(line), fp)) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - SKIP_ONE] == '\n' || line[len - SKIP_ONE] == '\r')) {
                line[--len] = '\0';
            }
            if (len == 0 || (w->require_git_roots && len > 3 && line[2] == ' ' &&
                             (watcher_temporary_parent(line + 3) ||
                              watcher_child_worktree_path(state, line + 3)))) {
                continue;
            }
            any = true;
            h = sig_fold(h, line, len);
            h = sig_fold(h, "", 1);
            if (len > 3 && line[2] == ' ') {
                h = sig_fold_path_stat(h, state->root_path, state->repo_cdup, line + 3);
            }
        }
        parsed = watcher_git_output_close(fp);
        watcher_git_output_cleanup(&output);
        if (!parsed) {
            return WATCHER_GIT_SUPERVISION_FAILED;
        }
    } else if (submodule_status != WATCHER_GIT_COMMAND_FAILED) {
        return submodule_status;
    }
#endif

    *signature_out = any ? (h ? h : 1) : 0; /* reserve 0 for "clean" */
    return WATCHER_GIT_OK;
}

/* Count tracked files via git ls-files */
static watcher_git_status_t git_file_count(cbm_watcher_t *w, project_state_t *state,
                                           int *count_out) {
    if (!count_out) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    *count_out = 0;
    const char *argv[] = {"git", "-C", state->root_path, "ls-files", "-z", NULL};
    watcher_git_output_t output;
    watcher_git_status_t status = watcher_git_run(w, state, argv, WATCHER_GIT_OUTPUT_MAX, &output);
    if (status != WATCHER_GIT_OK) {
        return status;
    }
    FILE *fp = watcher_git_output_reader(&output);
    if (!fp) {
        watcher_git_output_cleanup(&output);
        return WATCHER_GIT_SUPERVISION_FAILED;
    }

    /* NUL mode is unambiguous even for tracked filenames containing newlines. */
    int count = 0;
    char buf[CBM_SZ_1K];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        for (size_t i = 0; i < n; i++) {
            if (buf[i] == '\0' && count < INT_MAX) {
                count++;
            }
        }
    }
    bool read_ok = watcher_git_output_close(fp);
    watcher_git_output_cleanup(&output);
    if (!read_ok) {
        return WATCHER_GIT_SUPERVISION_FAILED;
    }
    *count_out = count;
    return WATCHER_GIT_OK;
}

/* ── Non-git tree signature (#1948) ─────────────────────────────── */

static int tree_entry_cmp(const void *a, const void *b) {
    const cbm_file_info_t *fa = a;
    const cbm_file_info_t *fb = b;
    return strcmp(fa->rel_path, fb->rel_path);
}

/* Signature of a non-git tree: FNV-1a over every file the INDEXER would
 * discover (cbm_discover, full mode — the same skip lists, .gitignore stack
 * and .cbmignore), folding each (relative path, size, mtime) in path order so
 * readdir order cannot change the value. Adding, deleting, renaming or editing
 * an indexable file yields a new signature; touching anything discovery skips
 * does not. That includes everything cbm writes itself: the .codebase-memory
 * artifact directory is a built-in skip and the cache directory is pruned by
 * absolute path, so a successful reindex can never look like a new change
 * (the runaway history in init_baseline and #1953). Never returns 0 in
 * *sig_out, which stays reserved for "unknown". */
static bool tree_signature(const char *root_path, uint64_t *sig_out, int *count_out) {
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    if (cbm_discover(root_path, &opts, &files, &count) != 0) {
        return false;
    }
    if (count > 1) {
        qsort(files, (size_t)count, sizeof(*files), tree_entry_cmp);
    }
    uint64_t h = SIG_FNV_OFFSET;
    for (int i = 0; i < count; i++) {
        h = sig_fold(h, files[i].rel_path, strlen(files[i].rel_path) + SKIP_ONE);
        h = sig_fold(h, &files[i].size, sizeof(files[i].size));
        h = sig_fold(h, &files[i].mtime_ns, sizeof(files[i].mtime_ns));
    }
    cbm_discover_free(files, count);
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

void cbm_watcher_touch(cbm_watcher_t *w, const char *project_name) {
    if (!w || !project_name) {
        return;
    }
    cbm_mutex_lock(&w->projects_lock);
    project_state_t *s = cbm_ht_get(w->projects, project_name);
    if (s) {
        /* Reset backoff — poll immediately on next cycle */
        atomic_store_explicit(&s->next_poll_ns, 0, memory_order_release);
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
        atomic_store_explicit(&s->next_poll_ns, 0, memory_order_release);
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

/* Init baseline for a project: check if git, get HEAD, count files */
static bool init_baseline(cbm_watcher_t *w, project_state_t *s) {
    cbm_path_info_t info;
    if (watcher_path_info(s->root_path, &info) != CBM_PATH_INFO_OK || !info.is_directory) {
        cbm_log_warn("watcher.root_gone", "project", s->project_name, "path", s->root_path);
        s->baseline_done = true;
        s->is_git = false;
        publish_status(s, false);
        return true;
    }

    if (!w->require_git_roots) {
        watcher_git_status_t repository_status = git_repo_status(w, s);
        if (repository_status != WATCHER_GIT_OK &&
            repository_status != WATCHER_GIT_COMMAND_FAILED) {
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
    }

    s->baseline_done = true;

    if (s->is_git) {
        if (git_repo_paths(w, s) != WATCHER_GIT_OK || (w->require_git_roots && s->repo_prefix[0])) {
            s->baseline_done = false;
            return false;
        }
        watcher_git_status_t head_status = git_head(w, s, s->last_head, sizeof(s->last_head));
        if (head_status != WATCHER_GIT_OK && head_status != WATCHER_GIT_COMMAND_FAILED) {
            s->baseline_done = false;
            return false;
        }
        /* last_dirty_sig stays 0 ("clean known"): a tree that is ALREADY
         * dirty at baseline reindexes once on the first poll — the watcher
         * cannot know whether that state made it into the DB (e.g. server
         * restart with a stale artifact). At-least-once, then the signature
         * gates further polls (#937). */
        int file_count = 0;
        watcher_git_status_t file_count_status = git_file_count(w, s, &file_count);
        if (file_count_status != WATCHER_GIT_OK &&
            file_count_status != WATCHER_GIT_COMMAND_FAILED) {
            s->baseline_done = false;
            return false;
        }
        s->file_count = file_count;
        s->interval_ms = cbm_watcher_poll_interval_ms(s->file_count);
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

    atomic_store_explicit(&s->next_poll_ns, now_ns() + ((int64_t)s->interval_ms * US_PER_MS),
                          memory_order_release);
    publish_status(s, true);
    return true;
}

/* Check if a project has changes. Returns true if reindex needed.
 * Must NOT mutate the committed baselines (last_head, last_dirty_sig):
 * poll_project commits them only after a SUCCESSFUL reindex so that
 * busy-skips and failed runs retry instead of silently losing the change
 * (#937). Observations are staged in the pending_* fields. */
/* Non-git leg of check_changes (#1948). A failed walk reports "no verdict"
 * (false) so the committed baseline is kept and a later poll retries. */
static bool check_tree_changes(project_state_t *s, bool *changed_out) {
    uint64_t sig = 0;
    int file_count = 0;
    if (!tree_signature(s->root_path, &sig, &file_count)) {
        cbm_log_warn("watcher.tree_walk_failed", "project", s->project_name, "path", s->root_path);
        /* Retry at the regular cadence, not on every run-loop tick. */
        atomic_store_explicit(&s->next_poll_ns, now_ns() + ((int64_t)s->interval_ms * US_PER_MS),
                              memory_order_release);
        return false;
    }
    s->pending_tree_sig = sig;
    s->file_count = file_count;
    s->interval_ms = cbm_watcher_poll_interval_ms(file_count);
    *changed_out = sig != s->last_tree_sig;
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
        return s->tree_poll ? check_tree_changes(s, changed_out) : true;
    }
#if defined(_WIN32) && defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    s->git_samples++;
#endif

    bool changed = false;

    s->pending_head[0] = '\0';
    char head[CBM_SZ_128] = {0};
    uint64_t sig = 0;
    bool use_legacy = s->use_legacy_git_status;
    watcher_git_status_t signature_status = WATCHER_GIT_COMMAND_FAILED;
    if (!use_legacy) {
        signature_status = git_worktree_signature(w, s, &sig, head, &use_legacy);
    }
    if (use_legacy) {
        watcher_git_status_t head_status = git_head(w, s, head, sizeof(head));
        if (head_status != WATCHER_GIT_OK && head_status != WATCHER_GIT_COMMAND_FAILED) {
            return false;
        }
        signature_status = git_worktree_signature(w, s, &sig, NULL, NULL);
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

    /* Check HEAD movement (commit, checkout, pull). */
    if (head[0]) {
        if (s->last_head[0] == '\0') {
            if (s->owner || w->require_git_roots) {
                /* Treat the first commit in an unborn repository as a change. */
                changed = true;
            } else {
                snprintf(s->last_head, sizeof(s->last_head), "%s", head);
            }
        } else if (strcmp(head, s->last_head) != 0) {
            changed = true;
        }
        snprintf(s->pending_head, sizeof(s->pending_head), "%s", head);
    }

    /* Working tree: reindex only when the DIRTY STATE ITSELF changed —
     * a persistently dirty tree polled while idle must not re-trigger
     * full reindex/write cycles (#937 write amplification). */
    if (sig != s->last_dirty_sig) {
        changed = true;
    }
    s->pending_dirty_sig = sig;

    *changed_out = changed;
    if (observed) {
        *observed = true;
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
    const char *root;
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

static bool discover_nested_worktrees(worktree_scan_t *scan, char root[CBM_SZ_4K]) {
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
    scan->root = root;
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

/* Only a complete discovery replaces the root set. Keep successful
 * registrations and, for legacy embedders, child baselines. */
static bool refresh_repositories(cbm_watcher_t *w, project_state_t *s) {
    repository_scan_t scan = {.watcher = w, .project = s};
    cbm_discover_opts_t options = {.mode = CBM_MODE_FULL};
    uint64_t deadline = cbm_now_ms() + REPOSITORY_DISCOVERY_BUDGET_MS;
    int64_t admission_deadline = now_ns() + (int64_t)REPOSITORY_DISCOVERY_BUDGET_MS * US_PER_MS;
    char **roots = NULL;
    int count = 0;
    bool worktrees = w->require_git_roots && s->is_git;
    bool worktrees_complete = true;
    worktree_scan_t worktree_scan = {.scan = &scan, .deadline = deadline};
    cbm_discover_status_t status = CBM_DISCOVER_OK;
    if (worktrees) {
        char main_root[CBM_SZ_4K];
        cbm_mutex_lock(&w->coordination_lock);
        bool enabled = w->repository_discovered != NULL;
        cbm_mutex_unlock(&w->coordination_lock);
        if (enabled && !discover_nested_worktrees(&worktree_scan, main_root)) {
            worktrees_complete = false;
            if (!s->worktree_discovery_incomplete) {
                cbm_log_warn("watcher.discovery.incomplete", "project", s->project_name, "source",
                             "linked_worktrees");
            }
            status = repository_scan_cancelled(&scan) ? CBM_DISCOVER_ERROR : CBM_DISCOVER_OK;
        }
        s->worktree_discovery_incomplete = !worktrees_complete;
        roots = worktree_scan.roots;
        count = worktree_scan.count;
    } else {
        status = cbm_discover_git_roots(s->root_path, &options, deadline, repository_scan_cancelled,
                                        &scan, &roots, &count);
    }
    if (status != CBM_DISCOVER_OK) {
        free_discovery_roots(roots, count, worktrees);
        cbm_log_warn("watcher.discovery.failed", "project", s->project_name, "reason",
                     status == CBM_DISCOVER_LIMIT_EXCEEDED ? "repository_limit" : "incomplete");
        return false;
    }
    /* Keep prior registrations if worktree metadata changed during the scan.
     * New roots have independently passed the reciprocal Git checks. */
    bool keep_worktrees = !worktrees_complete && s->worktree_relative_offset &&
                          s->worktree_relative_offset == worktree_scan.relative_offset;
    size_t capacity = (size_t)count + (keep_worktrees ? (size_t)s->repository_count : 0U);
    project_state_t **next = capacity > 0 ? calloc(capacity, sizeof(*next)) : NULL;
    if (capacity > 0 && !next) {
        free_discovery_roots(roots, count, worktrees);
        return false;
    }
    bool complete = true;
    bool changed = false;
    int next_count = 0;
    int file_count = 0;
    for (int i = 0; next && i < count; i++) {
        project_state_t *repository =
            find_repository(s->repositories, s->repository_count, roots[i]);
        if (!repository) {
            repository = state_new(s->project_name, roots[i]);
            if (repository) {
                repository->owner = s;
            }
            if (!repository || (!w->require_git_roots && !init_baseline(w, repository))) {
                state_free(repository);
                complete = false;
                break;
            }
            if (!w->require_git_roots && !repository->is_git) {
                /* A marker alone does not prove a Git repository exists. */
                state_free(repository);
                continue;
            }
            repository->independent_watch_pending = true;
            changed = true;
            if (worktrees) {
                refresh_tracked_boundary(w, s, roots[i] + worktree_scan.relative_offset, deadline);
            }
        }
        next[next_count++] = repository;
        if (repository_scan_cancelled(&scan)) {
            complete = false;
            break;
        }
        if (repository->file_count > INT_MAX - file_count) {
            file_count = INT_MAX;
        } else {
            file_count += repository->file_count;
        }
    }
    free_discovery_roots(roots, count, worktrees);
    if (!complete) {
        for (int i = 0; i < next_count; i++) {
            if (next[i] &&
                !find_repository(s->repositories, s->repository_count, next[i]->root_path)) {
                state_free(next[i]);
            }
        }
        free(next);
        return false;
    }
    for (int i = 0; i < s->repository_count; i++) {
        if (!find_repository(next, next_count, s->repositories[i]->root_path)) {
            if (next && keep_worktrees && next_count < REPOSITORY_DISCOVERY_LIMIT) {
                next[next_count++] = s->repositories[i];
            } else {
                if (worktrees && s->worktree_relative_offset) {
                    refresh_tracked_boundary(
                        w, s, s->repositories[i]->root_path + s->worktree_relative_offset,
                        deadline);
                }
                state_free(s->repositories[i]);
            }
        }
    }
    free(s->repositories);
    changed |= next_count != s->repository_count;
    s->repositories = next;
    s->repository_count = next_count;
    s->worktree_relative_offset = worktree_scan.relative_offset;
    s->verified_worktree_count = worktrees ? count : 0;
    if (!w->require_git_roots) {
        s->repositories_changed |= changed;
    }
    if (!worktrees) {
        s->file_count = file_count;
        s->interval_ms = cbm_watcher_poll_interval_ms(file_count);
    }
    int start = s->next_registration;
    s->next_registration = 0;
    for (int offset = 0; offset < s->repository_count; offset++) {
        int i = (start + offset) % s->repository_count;
        project_state_t *repository = s->repositories[i];
        if (!repository->owner || !repository->independent_watch_pending) {
            continue;
        }
        if (keep_worktrees && i >= count) {
            continue; /* Only admit roots verified in this pass. */
        }
        /* A slow, repeatedly deferred checkout must not starve its siblings. */
        if (w->require_git_roots && now_ns() >= admission_deadline) {
            s->next_registration = i;
            break;
        }
        char confirmed[CBM_SZ_4K];
        if (worktrees &&
            (!verify_nested_worktree(&worktree_scan, repository->root_path, confirmed) ||
             strcmp(confirmed, repository->root_path) != 0)) {
            continue;
        }
        cbm_mutex_lock(&w->coordination_lock);
        cbm_watcher_repository_discovered_fn discovered = w->repository_discovered;
        void *context = w->repository_context;
        bool registered = !repository_scan_cancelled(&scan) && discovered &&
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
    if (changed || (!s->repositories_discovered && (!worktrees || next_count > 0))) {
        const char *mode = next_count > 0 ? "git_children" : "disabled_no_git";
        cbm_log_info("watcher.repositories", "project", s->project_name, "count",
                     itoa_buf(next_count), "auto_refresh", worktrees ? "linked_worktrees" : mode);
    }
    s->repositories_discovered = !worktrees || next_count > 0;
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
    for (int i = 0; i < s->repository_count; i++) {
        if (repository_scan_cancelled(&scan)) {
            return false;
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
    if (s->pending_head[0] != '\0') {
        snprintf(s->last_head, sizeof(s->last_head), "%s", s->pending_head);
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
    /* Refresh file count for interval */
    int file_count = 0;
    if (git_file_count(w, s, &file_count) == WATCHER_GIT_OK) {
        s->file_count = file_count;
        s->interval_ms = cbm_watcher_poll_interval_ms(s->file_count);
        publish_status(s, false);
    }
}

static void poll_project(const char *key, void *val, void *ud) {
    (void)key;
    poll_ctx_t *ctx = ud;
    project_state_t *s = val;
    if (!s || !atomic_load_explicit(&s->registered, memory_order_acquire)) {
        return;
    }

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
        return;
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
        return;
    }
    if (s->missing_root_count > 0) {
        cbm_log_info("watcher.root_restored", "project", s->project_name, "path", s->root_path);
        s->missing_root_count = 0;
        s->first_missing_ms = 0;
    }

    int_fast64_t next_poll_ns = atomic_load_explicit(&s->next_poll_ns, memory_order_acquire);
#ifdef _WIN32
    bool notifications_idle = false;
    bool reconcile_git = ctx->now >= s->next_git_reconcile_ns;
#endif
    if (ctx->w->require_git_roots) {
        if (ctx->now < next_poll_ns) {
            return;
        }
#ifdef _WIN32
        notifications_idle = watcher_notifications_idle(s);
        /* An adaptive poll interval need not divide the reconciliation period. */
        int64_t next_idle = ctx->now + (int64_t)s->interval_ms * US_PER_MS;
        if (next_idle > s->next_git_reconcile_ns) {
            next_idle = s->next_git_reconcile_ns;
        }
        if (notifications_idle && !reconcile_git && s->have_git_sample && !s->index_pending &&
            next_poll_ns != 0 && !atomic_load_explicit(&s->refresh_pending, memory_order_acquire) &&
            !atomic_load_explicit(&s->rediscover, memory_order_acquire) &&
            ctx->now < s->next_discovery_ns && !state_needs_sync(ctx->w, s) &&
            atomic_compare_exchange_strong(&s->next_poll_ns, &next_poll_ns, next_idle)) {
            return;
        }
#endif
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
            atomic_store_explicit(&s->next_poll_ns,
                                  ctx->now + ((int64_t)s->interval_ms * US_PER_MS),
                                  memory_order_release);
            return;
        }
        s->is_git = true;
        refresh_repositories_if_due(ctx->w, s);
    }
    bool refresh_pending = atomic_load_explicit(&s->refresh_pending, memory_order_acquire);
    bool force_refresh = refresh_pending && ctx->now >= next_poll_ns;
    bool baseline_refresh = refresh_pending && !s->baseline_done;

    /* Initialize baseline on first poll */
    if (!s->baseline_done) {
        if (!init_baseline(ctx->w, s)) {
            return;
        }
        force_refresh |= baseline_refresh;
        if (!force_refresh && !state_needs_sync(ctx->w, s)) {
            return;
        }
        /* Restores and overlapping replacements must refresh without delay. */
        atomic_store_explicit(&s->next_poll_ns, 0, memory_order_release);
    }

    /* Respect adaptive interval */
    if (!force_refresh && ctx->now < atomic_load_explicit(&s->next_poll_ns, memory_order_acquire)) {
        return;
    }

    /* Async completion must acknowledge its original sample, including children. */
    bool changed = s->index_pending;
    bool checked = true;
    if (!s->index_pending) {
        bool observed = false;
#ifdef _WIN32
        if (ctx->w->require_git_roots && s->is_git &&
            (reconcile_git || (s->notifications && !notifications_idle))) {
            watcher_close_notifications(s);
            watcher_open_notifications(s);
            if (reconcile_git) {
                s->next_git_reconcile_ns =
                    ctx->now + (int64_t)GIT_NOTIFICATION_CHECK_MS * US_PER_MS;
            }
        }
#endif
        checked = s->is_git ? check_changes(ctx->w, s, &changed, &observed)
                            : check_repository_changes(ctx->w, s, &changed);
        if (checked && s->tree_poll) {
            bool tree_changed = false;
            checked = check_tree_changes(s, &tree_changed);
            changed |= tree_changed;
        }
#ifdef _WIN32
        s->have_git_sample = observed && !changed && !force_refresh;
#endif
    }
    if (force_refresh) {
        changed = true;
    }
    if (!checked) {
        atomic_store_explicit(&s->next_poll_ns, ctx->now + ((int64_t)s->interval_ms * US_PER_MS),
                              memory_order_release);
        return;
    }
    if (!s->index_pending) {
        publish_status(s, true);
    }
    if (!changed && !state_needs_sync(ctx->w, s)) {
        s->index_retry_logged = false;
        atomic_store_explicit(&s->next_poll_ns, ctx->now + ((int64_t)s->interval_ms * US_PER_MS),
                              memory_order_release);
        return;
    }

    if (ctx->w->require_git_roots && !cbm_git_is_project_root(s->root_path)) {
        return;
    }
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
        }
        s->in_callback = true;
    }
    cbm_mutex_unlock(&ctx->w->projects_lock);
    if (!admitted) {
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
    int delay_ms = -1;            /* < 0: use the failure-backoff cadence below */
    int64_t anchor_ns = ctx->now; /* success re-anchors to when the index finished */
    if (ctx->w->index_fn) {
        if (!s->index_pending) {
            s->index_refresh =
                atomic_exchange_explicit(&s->refresh_pending, false, memory_order_acq_rel);
        }
        int64_t index_start = now_ns();
        active_callback_t prev_cb = g_active_callback;
        g_active_callback = (active_callback_t){
            .watcher = ctx->w,
            .state = s,
            .generation = s->generation,
        };
        int rc = ctx->w->index_fn(s->project_name, s->root_path, ctx->w->user_data);
        g_active_callback = prev_cb;

        /* Re-check registration generation under projects_lock before
         * accepting the callback result. A registration retired mid-callback
         * must never commit baselines or count as published, and any live
         * replacement must be synchronized on the next poll. */
        bool still_current = false;
        bool more_sync_pending = false;
        cbm_mutex_lock(&ctx->w->projects_lock);
        s->in_callback = false;
        project_state_t *current = cbm_ht_get(ctx->w->projects, s->project_name);
        still_current = current == s && atomic_load_explicit(&s->registered, memory_order_acquire);
        if (!still_current) {
            if (current != NULL) {
                current->sync_requested_seq++;
                atomic_store_explicit(&current->next_poll_ns, 0, memory_order_release);
            }
        } else if (rc == 0) {
            s->sync_completed_seq = s->index_sync_target;
            more_sync_pending = s->sync_completed_seq < s->sync_requested_seq;
        }
        cbm_mutex_unlock(&ctx->w->projects_lock);

        if (!still_current) {
            cbm_log_info("watcher.index.retired", "project", s->project_name, "path", s->root_path);
            return;
        }

        s->index_pending = rc == CBM_WATCHER_INDEX_PENDING;
        if (!s->index_pending) {
            if (rc != 0 && s->index_refresh) {
                atomic_store_explicit(&s->refresh_pending, true, memory_order_release);
            }
            s->index_refresh = false;
        }
        if (rc == 0) {
            ctx->reindexed++;
            s->index_failures = 0;
            s->index_retry_logged = false;
            commit_baselines(ctx->w, s);
            anchor_ns = now_ns();
            delay_ms =
                cbm_watcher_success_delay_ms(s->interval_ms, (anchor_ns - index_start) / US_PER_MS);
            if (delay_ms > s->interval_ms) {
                cbm_log_info("watcher.cooldown", "project", s->project_name, "delay_ms",
                             itoa_buf(delay_ms));
            }
            if (more_sync_pending) {
                atomic_store_explicit(&s->next_poll_ns, 0, memory_order_release);
                return;
            }
        } else if (rc > 0) {
            /* Pending keeps its sample; busy-skips resample on the next poll. */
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
            snprintf(rc_text, sizeof(rc_text), "%d", rc);
            snprintf(streak_text, sizeof(streak_text), "%d", s->index_failures);
            cbm_log_warn("watcher.index.err", "project", s->project_name, "rc", rc_text,
                         "consecutive", streak_text);
            if (s->index_failures == INDEX_FAIL_SUSTAINED) {
                cbm_log_warn("watcher.index.sustained_failure", "project", s->project_name,
                             "consecutive", streak_text);
            }
        }
    }

    /* Success pays back the index's cost; failures back off; busy-skip keeps
     * the adaptive cadence. */
    if (delay_ms < 0) {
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
} snapshot_ctx_t;

static void snapshot_project(const char *key, void *val, void *ud) {
    (void)key;
    snapshot_ctx_t *sc = ud;
    project_state_t *s = val;
    if (s && !s->in_poll && sc->count < sc->cap) {
        s->in_poll = true;
        sc->items[sc->count++] = s;
    }
}

int cbm_watcher_poll_once(cbm_watcher_t *w) {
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
    project_state_t **snap = malloc(n * sizeof(project_state_t *));
    if (!snap) {
        cbm_mutex_unlock(&w->projects_lock);
        return 0;
    }
    snapshot_ctx_t sc = {.items = snap, .count = 0, .cap = n};
    cbm_ht_foreach(w->projects, snapshot_project, &sc);
    cbm_mutex_unlock(&w->projects_lock);

    poll_ctx_t ctx = {
        .w = w,
        .now = now_ns(),
        .reindexed = 0,
    };
    for (int i = 0; i < sc.count; i++) {
        poll_project(NULL, snap[i], &ctx);
    }
    if (sc.count > 0) {
        cbm_mutex_lock(&w->projects_lock);
        for (int i = 0; i < sc.count; i++) {
            snap[i]->in_poll = false;
        }
        cbm_mutex_unlock(&w->projects_lock);
    }
    free(snap);
    return ctx.reindexed;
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

    while (!atomic_load(&w->stopped)) {
        cbm_watcher_poll_once(w);

        /* Sleep in small increments to allow responsive shutdown */
        int slept = 0;
        while (slept < base_interval_ms && !atomic_load(&w->stopped)) {
            int chunk = base_interval_ms - slept;
            if (chunk > SLEEP_CHUNK_MS) {
                chunk = SLEEP_CHUNK_MS;
            }
            cbm_usleep((unsigned)chunk * CBM_MSEC_PER_SEC);
            slept += chunk;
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
