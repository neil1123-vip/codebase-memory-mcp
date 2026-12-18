/*
 * watcher.h — File change watcher for auto-reindexing.
 *
 * The daemon polls Git projects for HEAD and worktree changes. It watches
 * non-Git directories for independent Git repositories to register.
 * Uses adaptive polling intervals based on project size
 * (5s base + 1s per 500 files, capped at 60s).
 *
 * Depends on: foundation, store (for project metadata), discover
 */
#ifndef CBM_WATCHER_H
#define CBM_WATCHER_H

#include <stdbool.h>
#include <stdint.h>
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
#include <stdio.h>
#endif

/* Forward declarations */
typedef struct cbm_store cbm_store_t;

/* ── Opaque handle ──────────────────────────────────────────────── */

typedef struct cbm_watcher cbm_watcher_t;

/* ── Index callback ─────────────────────────────────────────────── */

enum { CBM_WATCHER_INDEX_PENDING = 2 };

/* Called when file changes are detected. Return 0 on success, negative on
 * error, CBM_WATCHER_INDEX_PENDING when this invocation admitted async work
 * (or that same work is still running), and any other positive value on skip.
 * PENDING freezes the observed baselines until a later callback returns a
 * terminal result; only success commits them. A skipped or failed reindex
 * leaves the committed baseline untouched and the next poll samples again.
 * project_name: project identifier
 * root_path: absolute path to the indexed project root (possibly a container
 * of multiple Git repositories) */
typedef int (*cbm_index_fn)(const char *project_name, const char *root_path, void *user_data);

/* daemon 用于协调 root 缺失后的物理 watcher 卸载。begin 非阻塞失败时保留 watcher 并重试；
 * 成功 begin 必须配对 end。pruned 在物理 watcher 移除后、项目锁释放前调用。 */
typedef bool (*cbm_watcher_project_mutation_begin_fn)(void *context, const char *project);
typedef void (*cbm_watcher_project_mutation_end_fn)(void *context, const char *project);
typedef void (*cbm_watcher_project_pruned_fn)(void *context, const char *project);
/* 发现新的子 Git 仓库时登记独立项目；返回 false 表示稍后重试。 */
typedef bool (*cbm_watcher_repository_discovered_fn)(const char *enclosing_project,
                                                     const char *repository_root, void *context);

/* ── Lifecycle ──────────────────────────────────────────────────── */

/* Create a new watcher. store is used for project metadata lookups.
 * index_fn is called when file changes are detected.
 * user_data is passed to index_fn. */
cbm_watcher_t *cbm_watcher_new(cbm_store_t *store, cbm_index_fn index_fn, void *user_data);

/* Restrict automatic reindexing to Git project roots outside temporary trees.
 * Non-Git directories remain eligible for child repository discovery. Set this
 * before registering projects or starting the poll loop. */
void cbm_watcher_require_git_roots(cbm_watcher_t *w);

/* Free the watcher and all per-project state. NULL-safe.
 * Precondition: cbm_watcher_stop() + thread join must have completed. */
void cbm_watcher_free(cbm_watcher_t *w);

/* Install or clear daemon-owned stale-root coordination. Passing NULL for
 * begin/end clears all callbacks. The setter waits for an in-flight prune
 * callback to finish before returning. */
void cbm_watcher_set_project_mutation_guard(cbm_watcher_t *w,
                                            cbm_watcher_project_mutation_begin_fn begin,
                                            cbm_watcher_project_mutation_end_fn end,
                                            cbm_watcher_project_pruned_fn pruned, void *context);

/* 安装子仓库登记回调；daemon 在 watcher 开始轮询前设置。 */
void cbm_watcher_set_repository_discovered_fn(cbm_watcher_t *w,
                                              cbm_watcher_repository_discovered_fn discovered,
                                              void *context);

/* Opt in to polling ordinary files in non-Git project roots (#1948).
 * Applies only when Git roots are not required. When on, a non-Git root
 * is polled on the same adaptive cadence by a tree signature: the indexer's
 * own discovery walk (same skip lists, .gitignore and .cbmignore rules),
 * folded over each file's (relative
 * path, size, mtime). A changed signature triggers index_fn; the first poll
 * after baseline reindexes once, since nothing records which tree state the
 * index holds. Paths discovery skips — including cbm's own .codebase-memory
 * artifact directory and cache directory — never change the signature.
 * Read at each project's baseline, so set it before registering projects. */
void cbm_watcher_set_poll_non_git(cbm_watcher_t *w, bool enabled);

/* ── Watch list management ──────────────────────────────────────── */

/* Add a project to the watch list. root_path is copied. Returns true only when
 * the physical registration exists (including an identical existing watch).
 * Replacing an existing project with a different root_path retires the old
 * registration generation; if the retired registration still has an index_fn
 * callback in flight, its completion is rejected and the replacement root is
 * synchronized on its next poll. A stopped watcher rejects new registrations. */
bool cbm_watcher_watch(cbm_watcher_t *w, const char *project_name, const char *root_path);

/* Remove a project from the watch list. Any not-yet-admitted callback in the
 * current poll snapshot is invalidated before this function returns. */
void cbm_watcher_unwatch(cbm_watcher_t *w, const char *project_name);

/* Check the originating registration while holding the lock that serializes
 * daemon watch admission and removal. Direct calls outside this watcher's
 * index callback are valid. */
bool cbm_watcher_index_callback_is_current(const cbm_watcher_t *w);

/* Reset adaptive backoff and request child repository discovery on next poll. */
void cbm_watcher_touch(cbm_watcher_t *w, const char *project_name);

/* 安排一次不依赖文件变更的后台刷新，通常用于 daemon 重启恢复 watcher。 */
void cbm_watcher_schedule_refresh(cbm_watcher_t *w, const char *project_name);

/* ── Polling ────────────────────────────────────────────────────── */

/* Run a single poll cycle — check each watched project for changes.
 * Returns the number of projects that were reindexed. */
int cbm_watcher_poll_once(cbm_watcher_t *w);

#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
/* Test seam: read one project's committed/pending dirty-state signatures so
 * failing assertions can self-diagnose (see the definition for why). */
int cbm_watcher_test_dirty_sigs(cbm_watcher_t *w, const char *project, uint64_t *last_out,
                                uint64_t *pending_out);
#endif

/* Run the blocking poll loop. Polls every base_interval_ms until
 * cbm_watcher_stop() is called. Returns 0 on clean shutdown. */
int cbm_watcher_run(cbm_watcher_t *w, int base_interval_ms);

/* Request the run loop to stop (thread-safe). */
void cbm_watcher_stop(cbm_watcher_t *w);

/* ── Introspection ─────────────────────────────────────────────── */

typedef struct {
    bool registered; /* this project's physical registration exists */
    bool running;    /* run loop entered and stop has not been requested */
} cbm_watcher_project_status_t;

/* Thread-safe snapshot with a constant-time registry lookup. A NULL watcher
 * reports both fields false; a NULL project reports only the run-loop state.
 * Registrations can remain present after the watcher has stopped. */
cbm_watcher_project_status_t cbm_watcher_project_status(cbm_watcher_t *w, const char *project_name);

/* Return the number of projects in the watch list. */
int cbm_watcher_watch_count(cbm_watcher_t *w);

/* Return the current monotonic registration generation for project_name
 * (nonzero when physically watched, 0 otherwise). Re-watching the identical
 * root_path preserves the generation; unwatching or replacing with a different
 * root_path retires the old generation. Thread-safe. */
uint64_t cbm_watcher_project_generation(cbm_watcher_t *w, const char *project_name);

/* Return true only when project_name is still physically watched at root_path.
 * When called from inside an active index_fn callback on the current thread
 * for the same watcher and project, this also verifies that the callback's own
 * registration generation has not been retired (ABA-safe even if the project
 * was unwatched or switched to another root and back). Thread-safe. */
bool cbm_watcher_registration_is_current(cbm_watcher_t *w, const char *project_name,
                                         const char *root_path);

/* Return a watched project's consecutive hard-index-failure count, or -1 when
 * it is not watched. Exposed so the failure state machine (increment on a
 * hard error, reset on success) can be asserted directly rather than inferred
 * from the poll deadline it feeds.
 *
 * Memory visibility: this reads under projects_lock, but poll_project WRITES
 * the counter outside that lock — it runs against a state snapshot taken
 * while the lock was held, which is the same discipline the other
 * poll-mutated fields here already follow (last_head, last_dirty_sig,
 * interval_ms, next_poll_ns, missing_root_count). It is NOT the discipline of
 * every field: active_git is serialized by projects_lock and registered is an
 * atomic_bool. Reading concurrently with a live poll is therefore formally a
 * data race and may observe a stale value; it is a diagnostic and test
 * accessor, not a synchronisation point.
 * Single-threaded callers (the tests, and any caller between poll cycles)
 * always see the current value. Do not build scheduling decisions on it
 * without first giving the counter atomic accessors. */
int cbm_watcher_index_failure_count(cbm_watcher_t *w, const char *project_name);

#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
/* Test seam: number of unwatched/replaced project states parked on the
 * deferred-free list, read under projects_lock. The drain in poll_once is
 * otherwise unobservable — cbm_watcher_free frees the same list, so a poll
 * that stopped draining would neither crash nor leak. Test builds only. */
int cbm_watcher_test_pending_free_count(cbm_watcher_t *w);

/* Test seam: finish a Git output read and consume its stream. */
bool cbm_watcher_test_close_git_output(FILE *file);

/* Test seam: freeze the watcher's monotonic scheduling clock at `ns`
 * (nonzero), or restore the real clock (0). Process-global; single-threaded
 * tests only. Lets a test advance time inside index_fn without sleeping. */
void cbm_watcher_test_set_clock_ns(int64_t ns);

/* Test seam: a project's scheduled next poll (monotonic ns), read under
 * projects_lock; -1 when it is not watched. */
int64_t cbm_watcher_test_next_poll_ns(cbm_watcher_t *w, const char *project);
#ifdef _WIN32
bool cbm_watcher_test_delay_notification(cbm_watcher_t *w, const char *project);
unsigned cbm_watcher_test_directory_count(void);
int64_t cbm_watcher_test_notification_deadline(cbm_watcher_t *w, const char *project);
unsigned cbm_watcher_test_git_samples(cbm_watcher_t *w, const char *project);
#endif
#endif

/* Per-project watch status, for index_status (#2167). */
typedef enum {
    CBM_WATCHER_STRATEGY_PENDING = 0, /* registered; first poll not done yet */
    CBM_WATCHER_STRATEGY_GIT = 1,     /* git HEAD + dirty-state polling */
    CBM_WATCHER_STRATEGY_NONE = 2,    /* no file polling; may discover Git children */
    CBM_WATCHER_STRATEGY_TREE = 3,    /* not a git project: file-tree polling (watch_non_git) */
} cbm_watcher_strategy_t;

typedef struct {
    cbm_watcher_strategy_t strategy;
    int poll_interval_ms;     /* current adaptive cadence */
    int64_t last_scan_unix_s; /* wall clock of the last completed scan; 0 = none */
} cbm_watcher_project_info_t;

/* Return true when project_name is physically watched and fill *out with its
 * published status; false (and *out zeroed) otherwise. Safe to call while the
 * poll loop runs: the fields are published atomically by the poll path. */
bool cbm_watcher_project_info(cbm_watcher_t *w, const char *project_name,
                              cbm_watcher_project_info_t *out);

/* Return the adaptive poll interval (ms) for a given file count. */
int cbm_watcher_poll_interval_ms(int file_count);

/* Return the delay (ms) before the next index attempt for a project with
 * `consecutive_failures` consecutive hard index failures. Zero failures
 * yields `interval_ms` unchanged; each further failure doubles the delay, so
 * a permanently failing project stops re-forking a worker at the poll cadence
 * without ever being abandoned.
 *
 * Doubling stops at a fixed shift cap, so the delay plateaus at
 * `interval_ms << INDEX_FAIL_SHIFT_MAX` — which is the ceiling only when
 * `interval_ms` is large enough to reach it (>= 4688 ms for the current cap
 * and ceiling). Below that the plateau sits strictly under the ceiling. Every
 * interval this watcher generates is >= POLL_BASE_MS, so in practice the
 * ceiling is always reached; the distinction is stated because this is an
 * exported function and a caller may pass a smaller interval.
 *
 * The result is clamped at BOTH ends: never above the ceiling, and never
 * below `interval_ms`, so backing off can only ever delay the next attempt,
 * never bring it forward. That lower clamp matters only for an `interval_ms`
 * already above the ceiling, which the current constants cannot produce
 * (POLL_MAX_MS < the ceiling) — it is stated because this is an exported
 * function and the guarantee should hold for any argument a caller passes,
 * not only for the ones today's constants generate.
 *
 * Negative inputs are treated as zero. */
int cbm_watcher_index_backoff_ms(int interval_ms, int consecutive_failures);

/* Return the delay (ms) before the next poll after a SUCCESSFUL re-index that
 * took `index_elapsed_ms`: max(interval_ms, INDEX_COOLDOWN_FACTOR (3) x
 * index_elapsed_ms), with the cooldown term capped at INDEX_FAIL_CEILING_MS
 * (5 min). The caller counts it from when the index finished, so short
 * rebuilds spend at most ~1/4 of wall time indexing a project; sub-second
 * indexes keep `interval_ms`.
 * Never below `interval_ms`; overflow-safe; negative inputs act as zero. */
int cbm_watcher_success_delay_ms(int interval_ms, int64_t index_elapsed_ms);

/* Classify a stat() errno observed on a watched project root: returns true
 * only for values that mean the root itself is gone (ENOENT, ENOTDIR) and
 * may count toward stale-root pruning (#286). Any other failure (EACCES,
 * EIO, transient mounts, macOS TCC revocation) must NOT count — the cached
 * DB holds user-authored data and is unrecoverable once pruned. Exposed
 * for direct unit testing with injected errno values. */
bool cbm_watcher_root_missing_errno(int err);

/* Shared by active watches and roots already absent at daemon startup. */
bool cbm_watcher_root_prune_due(int misses, uint64_t first_ms, uint64_t now_ms);

#endif /* CBM_WATCHER_H */
