/*
 * image_probe_roles.c — the roles of the image probe (tests/test_image_probe.h).
 *
 * Linked into the probe (tests/image_probe_main.c) and into the test runner.
 * The runner dispatches only the image holder from here (daemon_runtime's
 * own-image cache test spawns the runner itself); its role table in
 * tests/test_main.c names every other literal too, so that the test-impact
 * engine still maps a change these roles reach to the tests that start them.
 * Every role is called directly from tf_image_probe_dispatch for the same
 * reason: a call edge, not a function-pointer table, links them.
 *
 * Exit codes: 0 success; 24/25 holder failures; 26 the daemon ANSWERED a HELLO
 * and refused it; 27 the HELLO session did not close; 28 the macOS mapping
 * failed; 29 the daemon answered an activation request and refused it; 30/31 a
 * HELLO/activation that got no answer inside the exchange budget (a slow peer
 * hash fails as itself, never as a refusal); 32 bad serve arguments; 33 the
 * served daemon did not start; 34 its teardown failed.
 */
#include "test_image_probe.h"
#include "test_daemon_runtime_contract.h"

#include "daemon/daemon.h"
#include "daemon/ipc.h"
#include "daemon/runtime.h"
#include "foundation/compat.h"
#include "foundation/platform.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <signal.h>
#endif

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#ifdef __APPLE__
#include <fcntl.h>
#include <sys/mman.h>
#endif
#endif

enum {
    /* The in-process daemon_runtime fixture's bounds (RUNTIME_TEST_TIMEOUT_MS,
     * RUNTIME_TEST_CLEANUP_TIMEOUT_MS, RUNTIME_TEST_CLEANUP_FREE_ATTEMPTS):
     * the served daemon behaves exactly like that fixture's. */
    PROBE_TIMEOUT_MS = 2000,
    PROBE_CLEANUP_TIMEOUT_MS = 60000,
    PROBE_CLEANUP_FREE_ATTEMPTS = 3,
    PROBE_PATH_CAP = 1024,
};

static uint64_t probe_process_id(void) {
#ifdef _WIN32
    return (uint64_t)GetCurrentProcessId();
#else
    return (uint64_t)getpid();
#endif
}

static int probe_role_holder(int argc, char **argv) {
#ifdef _WIN32
    if (argc != 3) {
        return -1;
    }
    HANDLE ready = OpenEventA(EVENT_MODIFY_STATE, FALSE, argv[2]);
    bool announced = ready && SetEvent(ready) != 0;
    if (ready) {
        (void)CloseHandle(ready);
    }
    if (!announced) {
        return 24;
    }
    Sleep(INFINITE);
    return 25;
#else
    /* POSIX copied-image holder: block reading stdin until the parent closes
     * the release pipe, exactly like the cat(1) donor this replaced. A system
     * utility cannot serve as the copied image — a multi-call coreutils
     * binary (uutils cat) refuses to execute under the copied name. */
    (void)argv;
    if (argc != 2) {
        return -1;
    }
    char release[16];
    ssize_t count;
    do {
        count = read(STDIN_FILENO, release, sizeof(release));
    } while (count > 0 || (count < 0 && errno == EINTR));
    return count == 0 ? 0 : 25;
#endif
}

/* Real copied-image HELLO probe: the daemon authenticates and fingerprints an
 * ordinary, separately executed process image; no production-only hook. */
static int probe_role_hello(int argc, char **argv) {
    if (argc != 6) {
        return -1;
    }
    cbm_daemon_ipc_endpoint_t *endpoint = cbm_daemon_ipc_endpoint_new(argv[3], argv[2]);
    cbm_daemon_build_identity_t identity = {
        .semantic_version = argv[4],
        .build_fingerprint = argv[5],
    };
    cbm_daemon_runtime_connect_result_t result;
    memset(&result, 0, sizeof(result));
    cbm_daemon_runtime_client_t *client =
        endpoint ? cbm_daemon_runtime_client_connect(endpoint, &identity,
                                                     TF_RUNTIME_IMAGE_EXCHANGE_TIMEOUT_MS, &result)
                 : NULL;
    bool accepted = client && result.status == CBM_DAEMON_RUNTIME_CONNECT_ACCEPTED &&
                    result.hello_status == CBM_DAEMON_HELLO_COMPATIBLE;
    bool closed =
        !client || cbm_daemon_runtime_client_close(client, TF_RUNTIME_IMAGE_EXCHANGE_TIMEOUT_MS);
    cbm_daemon_ipc_endpoint_free(endpoint);
    if (!accepted) {
        /* 26 only when the daemon ANSWERED and refused. No answer inside the
         * exchange budget (the daemon still hashing this copy, or I/O) is 30:
         * a slow peer-image hash must fail loudly as itself, never satisfy a
         * rejection assertion by timing out. */
        return result.status == CBM_DAEMON_RUNTIME_CONNECT_ERROR ? 30 : 26;
    }
    return closed ? 0 : 27;
}

/* Real copied-image activation probe. The request identity is supplied by the
 * executing copy so the daemon must authenticate that peer image rather than
 * require the active generation's build fingerprint. */
static int probe_role_activation(int argc, char **argv) {
    if (argc != 7) {
        return -1;
    }
    char *action_end = NULL;
    unsigned long action_value = strtoul(argv[6], &action_end, 10);
    bool action_valid = action_end != argv[6] && *action_end == '\0' &&
                        action_value >= (unsigned long)CBM_DAEMON_RUNTIME_ACTIVATION_INSTALL &&
                        action_value <= (unsigned long)CBM_DAEMON_RUNTIME_ACTIVATION_UNINSTALL;
    cbm_daemon_ipc_endpoint_t *endpoint =
        action_valid ? cbm_daemon_ipc_endpoint_new(argv[3], argv[2]) : NULL;
    cbm_daemon_build_identity_t identity = {
        .semantic_version = argv[4],
        .build_fingerprint = argv[5],
    };
    cbm_daemon_runtime_activation_result_t result;
    memset(&result, 0, sizeof(result));
    bool exchanged =
        endpoint && cbm_daemon_runtime_request_activation_shutdown(
                        endpoint, &identity, (cbm_daemon_runtime_activation_action_t)action_value,
                        TF_RUNTIME_IMAGE_EXCHANGE_TIMEOUT_MS, &result);
    cbm_daemon_ipc_endpoint_free(endpoint);
    if (!exchanged) {
        return 31; /* no answer inside the exchange budget; see the HELLO probe */
    }
    return result.accepted ? 0 : 29;
}

/* macOS adversarial HELLO probe: execute this mode from a foreign process
 * image while mapping the genuine daemon image RX. The daemon must
 * authenticate the main image, not merely find its own vnode in an arbitrary
 * executable map. */
static int probe_role_mapped_hello(int argc, char **argv) {
#ifdef __APPLE__
    if (argc != 7) {
        return -1;
    }
    int image_fd = open(argv[2], O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    void *mapping =
        image_fd >= 0 ? mmap(NULL, 1, PROT_READ | PROT_EXEC, MAP_PRIVATE, image_fd, 0) : MAP_FAILED;
    bool mapped = mapping != MAP_FAILED;
    if (image_fd >= 0 && close(image_fd) != 0) {
        mapped = false;
    }
    if (!mapped) {
        if (mapping != MAP_FAILED) {
            (void)munmap(mapping, 1);
        }
        return 28;
    }

    char *hello_argv[] = {argv[0], "__cbm_runtime_hello_client", argv[3], argv[4], argv[5],
                          argv[6]};
    int result = probe_role_hello(6, hello_argv);
    if (munmap(mapping, 1) != 0) {
        return 28;
    }
    return result >= 0 ? result : 28;
#else
    (void)argc;
    (void)argv;
    return -1;
#endif
}

static void probe_reply(const char *line) {
    (void)fputs(line, stdout);
    (void)fputc('\n', stdout);
    (void)fflush(stdout);
}

/* The daemon of the copied-image tests, running from THIS image:
 *   __cbm_runtime_serve <parent> <key> <version> <owner:0|1>
 * A runtime service starts only with its own image's fingerprint as identity,
 * so a daemon whose peers are copies of this probe must run here, not in the
 * runner. The configuration is the in-process daemon_runtime fixture's
 * (runtime_test_fixture_start, ABIs of runtime_test_identity), and with owner 1
 * a committed session of the active image is held in this process, like that
 * fixture's in-process owner client.
 *
 * One line answers each step on stdout; commands arrive on stdin, one byte:
 *   start  "ready <own fingerprint>" or "failed <stage>"
 *   'i'    "1" when the held owner session was interrupted (its heartbeat
 *          fails), else "0"
 *   'x'    closes the owner session, then "1" when the service has exited by
 *          itself within the fixture's bound, else "0"
 *   EOF    the runner's release: stop what still runs, free it, exit.
 * No step waits on a clock of its own: every bound is the runtime API's, and
 * the runner closing stdin ends the role. */
static int probe_role_serve(int argc, char **argv) {
    if (argc != 6 || (strcmp(argv[5], "0") != 0 && strcmp(argv[5], "1") != 0)) {
        return 32;
    }
#ifdef _WIN32
    /* Exact bytes both ways: no CRLF translation on the protocol pipes. */
    (void)_setmode(_fileno(stdin), _O_BINARY);
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
    bool with_owner = argv[5][0] == '1';
    char build[CBM_DAEMON_BUILD_FINGERPRINT_SIZE] = {0};
    char log_path[PROBE_PATH_CAP];
    int log_written = snprintf(log_path, sizeof(log_path), "%s/conflicts.ndjson", argv[2]);
    cbm_daemon_ipc_endpoint_t *endpoint = cbm_daemon_ipc_endpoint_new(argv[3], argv[2]);
    const char *failed = NULL;
    if (log_written <= 0 || log_written >= (int)sizeof(log_path)) {
        failed = "conflict-log-path";
    } else if (!endpoint) {
        failed = "endpoint";
    } else if (!cbm_daemon_runtime_process_build_fingerprint(probe_process_id(), build)) {
        failed = "own-image-fingerprint";
    }
    cbm_daemon_build_identity_t identity = {
        .semantic_version = argv[4],
        .build_fingerprint = build,
        .protocol_abi = 3,
        .store_abi = 11,
        .feature_abi = 7,
    };
    cbm_daemon_runtime_service_t *service = NULL;
    if (!failed) {
        cbm_daemon_runtime_service_config_t config = {
            .endpoint = endpoint,
            .identity = identity,
            .conflict_log_path = log_path,
            .conflict_log_cap_bytes = 64U * 1024U,
            .max_clients = 8,
            .lease_timeout_ms = 5000,
            .request_timeout_ms = PROBE_TIMEOUT_MS,
            .shutdown_timeout_ms = PROBE_TIMEOUT_MS,
        };
        service = cbm_daemon_runtime_service_start(&config);
        if (!service ||
            cbm_daemon_runtime_service_state(service) != CBM_DAEMON_RUNTIME_SERVICE_RUNNING) {
            failed = "service-start";
        }
    }
    cbm_daemon_runtime_client_t *owner = NULL;
    if (!failed && with_owner) {
        cbm_daemon_runtime_connect_result_t result;
        memset(&result, 0, sizeof(result));
        owner = cbm_daemon_runtime_client_connect(endpoint, &identity, PROBE_TIMEOUT_MS, &result);
        if (!owner || result.status != CBM_DAEMON_RUNTIME_CONNECT_ACCEPTED) {
            failed = "owner-connect";
        }
    }
    char line[CBM_DAEMON_BUILD_FINGERPRINT_SIZE + 16];
    (void)snprintf(line, sizeof(line), "%s %s", failed ? "failed" : "ready",
                   failed ? failed : build);
    probe_reply(line);

    for (int command = failed ? EOF : getchar(); command != EOF; command = getchar()) {
        if (command == 'i') {
            bool interrupted =
                owner && !cbm_daemon_runtime_client_heartbeat(owner, PROBE_TIMEOUT_MS);
            probe_reply(interrupted ? "1" : "0");
        } else if (command == 'x') {
            if (owner) {
                (void)cbm_daemon_runtime_client_close(owner, PROBE_TIMEOUT_MS);
                owner = NULL;
            }
            probe_reply(cbm_daemon_runtime_service_wait_exited(service, PROBE_TIMEOUT_MS) ? "1"
                                                                                           : "0");
        }
    }

    if (owner) {
        (void)cbm_daemon_runtime_client_close(owner, PROBE_TIMEOUT_MS);
    }
    bool freed = service == NULL;
    if (service) {
        /* runtime_test_fixture_finish's teardown, unchanged. */
        bool stopped =
            cbm_daemon_runtime_service_state(service) == CBM_DAEMON_RUNTIME_SERVICE_EXITED ||
            cbm_daemon_runtime_service_stop(service, PROBE_CLEANUP_TIMEOUT_MS);
        for (int attempt = 0; stopped && !freed && attempt < PROBE_CLEANUP_FREE_ATTEMPTS;
             attempt++) {
            freed = cbm_daemon_runtime_service_free(service);
            if (!freed) {
                cbm_usleep(1000);
            }
        }
    }
    cbm_daemon_ipc_endpoint_free(endpoint);
    if (failed) {
        return 33;
    }
    return freed ? 0 : 34;
}

static int probe_role_git_facts_diff_probe(int argc, char **argv) {
    if (argc < 3 || !argv[2]) {
        return 96;
    }
    FILE *file = cbm_fopen(argv[2], "wb");
    if (!file) {
        return 96;
    }
    bool ok = fwrite("invoked\n", 1, 8, file) == 8;
    if (fclose(file) != 0) {
        ok = false;
    }
    return ok ? 0 : 96;
}

int tf_image_probe_dispatch(int argc, char **argv) {
    if (argc < 2 || !argv || !argv[1]) {
        return -1;
    }
    const char *role = argv[1];
    if (strcmp(role, "__cbm_runtime_image_holder") == 0) {
        return probe_role_holder(argc, argv);
    }
    if (strcmp(role, "__cbm_runtime_serve") == 0) {
        return probe_role_serve(argc, argv);
    }
    if (strcmp(role, "__cbm_runtime_hello_client") == 0) {
        return probe_role_hello(argc, argv);
    }
    if (strcmp(role, "__cbm_runtime_activation_client") == 0) {
        return probe_role_activation(argc, argv);
    }
    if (strcmp(role, "__cbm_runtime_mapped_hello_client") == 0) {
        return probe_role_mapped_hello(argc, argv);
    }
    if (strcmp(role, "__cbm_git_facts_diff_probe") == 0) {
        return probe_role_git_facts_diff_probe(argc, argv);
    }
    return -1;
}

/* Only a test image invoked as Git can opt in with this marker. */
#define TF_BLOCKING_GIT_MARKER_ENV "CBM_TEST_RUNTIME_BLOCKING_GIT_PID_FILE"

#ifdef _WIN32
static bool tf_invoked_as_windows_git_module(void) {
    /* CreateProcessW authenticates the executable with lpApplicationName, but
     * the child CRT derives argv[0] from the separately supplied command line.
     * Inspect the actual loaded module so the copied git.exe probe cannot fall
     * through into the ordinary test runner when argv[0] is merely "git". */
    wchar_t image[32768];
    DWORD image_length = GetModuleFileNameW(NULL, image, (DWORD)(sizeof(image) / sizeof(image[0])));
    if (image_length == 0 || image_length >= (DWORD)(sizeof(image) / sizeof(image[0]))) {
        return false;
    }
    const wchar_t *base = image;
    for (const wchar_t *cursor = image; *cursor; cursor++) {
        if (*cursor == L'/' || *cursor == L'\\') {
            base = cursor + 1;
        }
    }
    return CompareStringOrdinal(base, -1, L"git.exe", -1, TRUE) == CSTR_EQUAL;
}

static BOOL WINAPI tf_blocking_git_control_handler(DWORD event) {
    return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT;
}
#endif

static bool tf_invoked_as_blocking_git(const char *argv0) {
    if (!getenv(TF_BLOCKING_GIT_MARKER_ENV)) {
        return false;
    }
#ifdef _WIN32
    (void)argv0;
    return tf_invoked_as_windows_git_module();
#else
    if (!argv0 || !argv0[0]) {
        return false;
    }
    const char *base = argv0;
    for (const char *cursor = argv0; *cursor; cursor++) {
        if (*cursor == '/' || *cursor == '\\') {
            base = cursor + 1;
        }
    }
    return strcmp(base, "git") == 0 || strcmp(base, "git.exe") == 0 || strcmp(base, "GIT.EXE") == 0;
#endif
}

static bool tf_record_watcher_git_probe(const char *root, char probe) {
    char path[PROBE_PATH_CAP];
    int n = root ? snprintf(path, sizeof(path), "%s/.git/watcher-probes", root) : -1;
    FILE *file = n > 0 && (size_t)n < sizeof(path) ? cbm_fopen(path, "ab") : NULL;
    if (!file) {
        return false;
    }
    bool written = fputc(probe, file) != EOF;
    return fclose(file) == 0 && written;
}

#define TF_WATCHER_OID "0123456789012345678901234567890123456789"

static bool tf_watcher_hidden_submodule(const char *mode) {
    return strcmp(mode, "@watcher-large-index-hidden") == 0;
}

static bool tf_watcher_marker(const char *root, const char *name) {
    char path[PROBE_PATH_CAP];
    int n = root ? snprintf(path, sizeof(path), "%s/.git/%s", root, name) : -1;
    return n > 0 && (size_t)n < sizeof(path) && cbm_file_exists(path);
}

static const char *tf_watcher_large_index_path(const char *root) {
    const char *leaf = root ? strrchr(root, '/') : NULL;
    return leaf && strcmp(leaf, "/with space") == 0 ? "nested" : "with space";
}

static bool tf_watcher_relative_gitmodules(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--file") == 0) {
            return strcmp(argv[i + 1], ".gitmodules") == 0;
        }
    }
    return false;
}

static int tf_watcher_config_gitlinks(int argc, char **argv, const char *root, bool hidden) {
    if (!tf_record_watcher_git_probe(root, 'C') || !tf_watcher_relative_gitmodules(argc, argv)) {
        return 32;
    }
    if (!hidden) {
        return 1;
    }
    const char *path = tf_watcher_large_index_path(root);
    if (tf_watcher_marker(root, "config-unavailable")) {
        return 128;
    }
    if (strcmp(path, "with space") == 0) {
        static const char other[] = "submodule.other.path\nanother";
        (void)fwrite(other, 1, sizeof(other), stdout);
    }
    (void)printf("submodule.fixture.path\n%s", path);
    return fputc(0, stdout) == EOF ? 32 : 0;
}

static int tf_watcher_oversized_output(void) {
    /* Cross the capture limit without emitting a full index. */
    return fseek(stdout, 64L * 1024 * 1024, SEEK_SET) != 0 || fputc(0, stdout) == EOF ? 32 : 0;
}

static int tf_watcher_sparse_paths(int argc, char **argv, const char *root) {
    if (!tf_watcher_marker(root, "recursive-ready")) {
        return 1;
    }
    /* Once restored/ appears, only literal leaf queries fit. */
#if defined(_WIN32) || defined(__APPLE__)
    const char prefix[] = ":(icase,literal)";
#else
    const char prefix[] = ":(literal)";
#endif
    bool nested = false;
    bool restored = false;
    bool leaves = false;
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], prefix, strlen(prefix)) != 0) {
            continue;
        }
        nested |= strcmp(argv[i] + strlen(prefix), "with space") == 0;
        restored |= strcmp(argv[i] + strlen(prefix), "restored") == 0;
        leaves |= strcmp(argv[i] + strlen(prefix), "with space/nested/quiet.py") == 0;
    }
    if (!leaves && (!nested || restored)) {
        return tf_watcher_oversized_output();
    }
    static const char paths[] = "app.py\0with space/nested/quiet.py";
    static const char extra[] = "restored/file.py";
    (void)fwrite(paths, 1, sizeof(paths), stdout);
    if (leaves) {
        (void)fwrite(extra, 1, sizeof(extra), stdout);
    }
    return ferror(stdout) ? 32 : 0;
}

static int tf_watcher_large_index_probe(int argc, char **argv, const char *root, const char *mode) {
    bool config = strcmp(argv[0], "config") == 0;
    bool files = argc >= 2 && strcmp(argv[0], "ls-files") == 0;
    bool stage = files && strcmp(argv[1], "--stage") == 0;
    bool hidden = tf_watcher_hidden_submodule(mode);
    if (hidden && files && !stage && tf_watcher_marker(root, "paths-unavailable")) {
        return 1;
    }
    bool recursive = hidden && files && argc >= 3 && strcmp(argv[2], "--recurse-submodules") == 0;
    bool overflow = hidden && strcmp(argv[0], "status") == 0 && tf_watcher_marker(root, "overflow");
    if (!config && !stage && !recursive && !overflow) {
        return -1;
    }
#ifdef _WIN32
    if (_setmode(_fileno(stdout), _O_BINARY) == -1) {
        return 32;
    }
#endif
    if (overflow) {
        return tf_watcher_oversized_output();
    }
    if (recursive) {
        return tf_watcher_sparse_paths(argc, argv, root);
    }
    if (config) {
        return tf_watcher_config_gitlinks(argc, argv, root, hidden);
    }
    if (stage && !strcmp(argv[argc - 1], ".") && tf_watcher_marker(root, "unavailable")) {
        return 128;
    }
    if (hidden && strcmp(argv[argc - 1], ".") != 0) {
        const char *path = tf_watcher_large_index_path(root);
        char pathspec[PROBE_PATH_CAP];
        (void)snprintf(pathspec, sizeof(pathspec), ":(top,literal)%s", path);
        bool siblings = strcmp(path, "with space") == 0;
        bool batch = !siblings || strcmp(argv[argc - 2], ":(top,literal)another") == 0;
        if (!tf_record_watcher_git_probe(root, 'T') || !batch ||
            strcmp(argv[argc - 1], pathspec) != 0) {
            return 32;
        }
        if (siblings) {
            static const char other[] = "160000 " TF_WATCHER_OID " 0\tanother";
            (void)fwrite(other, 1, sizeof(other), stdout);
        }
        (void)printf("160000 " TF_WATCHER_OID " 0\t%s", path);
        return fputc(0, stdout) == EOF ? 32 : 0;
    }
    return tf_record_watcher_git_probe(root, 'L') ? tf_watcher_oversized_output() : 32;
}

static void tf_watcher_hidden_submodule_status(const char *root) {
    static const char headers[] = "# branch.oid " TF_WATCHER_OID "\0# branch.head main";
    (void)fwrite(headers, 1, sizeof(headers), stdout);
    char path[PROBE_PATH_CAP];
    int n = root ? snprintf(path, sizeof(path), "%s/nested.py", root) : -1;
    if (n > 0 && (size_t)n < sizeof(path) && cbm_file_exists(path)) {
        static const char dirty[] =
            "1 .M N... 100644 100644 100644 " TF_WATCHER_OID " " TF_WATCHER_OID " nested.py";
        (void)fwrite(dirty, 1, sizeof(dirty), stdout);
    }
}

static int tf_run_git_warning_probe(int argc, char **argv, const char *mode) {
    (void)fputs("warning: simulated Git directory warning\n", stderr);
    const char *root = NULL;
    bool porcelain_v2 = false;
    bool no_stash = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-C") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (strcmp(argv[i], "--porcelain=v2") == 0) {
            porcelain_v2 = true;
        } else if (strcmp(argv[i], "status.showStash=false") == 0 && i > 1 &&
                   strcmp(argv[i - 1], "-c") == 0) {
            no_stash = true;
        }
    }
    for (int i = 1; i < argc; i++) {
        if (tf_watcher_hidden_submodule(mode) || strcmp(mode, "@watcher-large-index") == 0) {
            int result = tf_watcher_large_index_probe(argc - i, argv + i, root, mode);
            if (result >= 0) {
                return result;
            }
        }
        if (strcmp(argv[i], "--show-cdup") == 0) {
            (void)puts("\n");
            return 0;
        }
        if (strcmp(argv[i], "--git-dir") == 0) {
            (void)puts(".git");
            return 0;
        }
        if (strcmp(argv[i], "symbolic-ref") == 0) {
            if (!tf_record_watcher_git_probe(root, 'S')) {
                return 32;
            }
            char path[PROBE_PATH_CAP];
            int n = root ? snprintf(path, sizeof(path), "%s/.git/branch-changed", root) : -1;
            bool switched = n > 0 && (size_t)n < sizeof(path) && cbm_file_exists(path);
            (void)puts(switched ? "refs/heads/topic" : "refs/heads/main");
            return 0;
        }
        if (strcmp(argv[i], "HEAD") == 0) {
            if (!tf_record_watcher_git_probe(root, 'H')) {
                return 32;
            }
            (void)puts(TF_WATCHER_OID);
            return 0;
        }
        if (strcmp(argv[i], "ls-files") == 0) {
            (void)fwrite("app.py", 1, sizeof("app.py"), stdout);
            return 0;
        }
        if (strcmp(argv[i], "status") == 0) {
            if (!tf_record_watcher_git_probe(root, porcelain_v2 ? '2' : '1')) {
                return 32;
            }
#ifdef _WIN32
            if (_setmode(_fileno(stdout), _O_BINARY) == -1) {
                return 32;
            }
#endif
            bool branch_only = strcmp(mode, "@watcher-legacy-branch") == 0;
            if (!porcelain_v2 && !branch_only) {
                (void)fwrite(" M app space.py", 1, sizeof(" M app space.py"), stdout);
            } else if (!porcelain_v2) {
                return 0;
            } else if (!no_stash) {
                return 32;
            } else if (branch_only || strcmp(mode, "@watcher-legacy") == 0) {
                return 129;
            } else if (tf_watcher_hidden_submodule(mode)) {
                tf_watcher_hidden_submodule_status(root);
            } else if (strcmp(mode, "@watcher-truncated") == 0) {
                static const char partial[] = "# branch.oid " TF_WATCHER_OID "\0? app space.py";
                (void)fwrite(partial, 1, sizeof(partial) - 1, stdout);
            } else if (strcmp(mode, "@watcher-long-ref") == 0 ||
                       strcmp(mode, "@watcher-cut-ref") == 0) {
                static const char prefix[] = "# branch.oid " TF_WATCHER_OID "\0# branch.head topic";
                (void)fwrite(prefix, 1, sizeof(prefix) - 1, stdout);
                for (int j = 0; j < 900; j++) {
                    (void)fputs("/name", stdout);
                }
                if (strcmp(mode, "@watcher-long-ref") == 0) {
                    static const char tail[] = "\0? app space.py";
                    (void)fwrite(tail, 1, sizeof(tail), stdout);
                }
            } else if (strcmp(mode, "@watcher-empty") != 0) {
                static const char snapshot[] =
                    "# branch.oid " TF_WATCHER_OID "\0"
                    "# branch.head main\0"
                    "# branch.ab +? -?\0"
                    "1 .M N... 100644 100644 100644 " TF_WATCHER_OID " " TF_WATCHER_OID
                    " app space.py\0"
                    "2 R. N... 100644 100644 100644 " TF_WATCHER_OID " " TF_WATCHER_OID
                    " R100 new.py\0old.py\0"
                    "u UU N... 100644 100644 100644 100644 " TF_WATCHER_OID " " TF_WATCHER_OID
                    " " TF_WATCHER_OID " conflict.py\0? file\nname.py";
                (void)fwrite(snapshot, 1, sizeof(snapshot), stdout);
            }
            return 0;
        }
    }
    return 0;
}

int tf_maybe_run_blocking_git_probe(int argc, char **argv) {
#ifdef _WIN32
    bool windows_git_module = tf_invoked_as_windows_git_module();
    if (windows_git_module && !getenv(TF_BLOCKING_GIT_MARKER_ENV)) {
        (void)puts("TF_BLOCKING_GIT_DIAGNOSTIC marker_environment_missing");
        (void)fflush(stdout);
        return 32;
    }
#endif
    if (!argv || !tf_invoked_as_blocking_git(argv[0])) {
        return -1;
    }
    const char *marker_path = getenv(TF_BLOCKING_GIT_MARKER_ENV);
    if (strncmp(marker_path, "@watcher-", sizeof("@watcher-") - 1) == 0) {
        return tf_run_git_warning_probe(argc, argv, marker_path);
    }
    errno = 0;
#ifdef _WIN32
    SetLastError(ERROR_SUCCESS);
#endif
    FILE *marker = cbm_fopen(marker_path, "wbx");
    if (!marker) {
        /* The first invocation already owns the blocking role. detect_changes
         * runs two more git commands after it terminates; those must not block. */
#ifdef _WIN32
        int marker_errno = errno;
        DWORD marker_error = GetLastError();
        bool marker_exists = cbm_file_exists(marker_path);
        (void)printf("TF_BLOCKING_GIT_DIAGNOSTIC marker_open_failed errno=%d win_error=%lu "
                     "exists=%d\n",
                     marker_errno, (unsigned long)marker_error, marker_exists ? 1 : 0);
        (void)fflush(stdout);
        return marker_exists ? 0 : 30;
#else
        return cbm_file_exists(marker_path) ? 0 : 30;
#endif
    }
#ifdef _WIN32
    unsigned long long process_id = (unsigned long long)GetCurrentProcessId();
#else
    unsigned long long process_id = (unsigned long long)getpid();
#endif
    bool published =
        fprintf(marker, "%llu\n", process_id) > 0 && fflush(marker) == 0 && fclose(marker) == 0;
    if (!published) {
        return 31;
    }
#ifdef _WIN32
    (void)SetConsoleCtrlHandler(tf_blocking_git_control_handler, TRUE);
#else
    (void)signal(SIGTERM, SIG_IGN);
    (void)signal(SIGINT, SIG_IGN);
#endif
    for (;;) {
        cbm_usleep(100000);
    }
}
