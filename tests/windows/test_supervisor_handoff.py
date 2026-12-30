"""Verify recovery of two MCP sessions across a private executable replacement.

Run with python -B tests/windows/test_supervisor_handoff.py BINARY [NEW_BINARY].
CI replaces the current build with a fresh copy. Two inputs test a build change.
The installed executable, user configuration, and live indexes are not used.
"""

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

from mcp_stdio import McpError, McpServer
from test_daemon_stability import (
    cli_env, out_text, pid_from, run_cli, section_dirs, wait_status_not_running,
)


SUPERVISOR = Path(__file__).resolve().parents[2] / "scripts" / "cbm_supervisor.py"
PROJECT = "supervisor-handoff"


def require(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def fingerprint(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()[:12]


def wait_for(check, description, timeout=15):
    deadline = time.monotonic() + timeout
    while True:
        result = check()
        if result:
            return result
        require(time.monotonic() < deadline, description)
        time.sleep(0.1)


def lock_maintenance(marker):
    try:
        if os.name == "nt":
            import msvcrt
            msvcrt.locking(marker.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(marker, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return True
    except (PermissionError, BlockingIOError):
        return False


def frontend_generation(server):
    started = re.findall(r"started generation=(\d+) pid=(\d+)", server.stderr_text())
    require(started, f"Missing frontend PID: {server.stderr_text()[-1600:]}")
    return int(started[-1][0])


def retire_frontends(sessions, active, retired):
    # Drive the native maintenance observer in our private runtime only.
    runtime = Path(sessions[0][0].env["CBM_RUNTIME_DIR"])
    markers = list(runtime.glob("cbm-daemon-*/cbm-version-cohort-maintenance-v1.lock"))
    require(len(markers) == 1, markers)
    with markers[0].open("r+b") as marker:
        wait_for(lambda: lock_maintenance(marker), "Could not hold private maintenance lock")
        active.rename(retired)
        for server, generation in sessions:
            wait_for(lambda: f"disconnected generation={generation} " in server.stderr_text(),
                     f"Frontend {server.proc.pid} did not retire during maintenance")


def tool_json(reply, tool):
    body, error = McpServer.tool_text(reply)
    require(not error and not reply["result"].get("isError"), f"{tool} failed: {error or body}")
    return json.loads(body)


def assert_daemon(binary, cache, fingerprint_prefix, clients):
    deadline = time.monotonic() + 15
    while True:
        status = run_cli(binary, cache, ["daemon", "status"], timeout=15)
        output = out_text(status)
        pid = pid_from(output)
        require(status.returncode == 0 and pid and f"({fingerprint_prefix}...)" in output, output)
        if f"  committed clients: {clients}" in output.splitlines():
            return pid
        require(time.monotonic() < deadline, output)
        time.sleep(0.1)


def assert_hook(binary, cache, repo):
    payload = json.dumps({"hook_event_name": "SubagentStart", "cwd": str(repo)}).encode()
    result = run_cli(binary, cache, ["hook-augment"], stdin=payload, timeout=15)
    require(result.returncode == 0 and result.stdout, out_text(result))
    parsed = json.loads(result.stdout)
    context = parsed.get("hookSpecificOutput", {}).get("additionalContext", "")
    require(f'graph project "{PROJECT}"' in context, out_text(result))


def queue_during_handoff(server, request_id):
    for pending_id in (request_id, "queued-probe"):
        server._send({"jsonrpc": "2.0", "id": pending_id, "method": "tools/list"})
    # A cancellation response proves the supervisor consumed both requests
    # while the replacement was still unavailable.
    server.notify("notifications/cancelled", {"requestId": "queued-probe"})
    cancelled = server._read_message(timeout=5)
    require(cancelled.get("id") == "queued-probe" and
            cancelled.get("error", {}).get("code") == -32800, cancelled)


def read_recovered_tools(server, request_id):
    notification = server._read_message(timeout=25)
    require(notification == {"jsonrpc": "2.0", "method": "notifications/tools/list_changed"},
            notification)
    reply = server._read_message(timeout=10)
    require(reply.get("id") == request_id and "result" in reply, reply)
    return reply["result"]["tools"]


def require_index(server, store_generation):
    status_args = {"project": PROJECT, "compact": True, "format": "json"}
    # Read the next frame directly so a duplicate reply cannot be skipped.
    server._send({"jsonrpc": "2.0", "id": "index-probe", "method": "tools/call",
                  "params": {"name": "index_status", "arguments": status_args}})
    reply = server._read_message(timeout=30)
    require(reply.get("id") == "index-probe", reply)
    status = tool_json(reply, "index_status")
    require(status.get("status") == "ready" and status.get("store_generation"), status)
    if store_generation is not None:
        require(status["store_generation"] == store_generation, status)
    return status["store_generation"]


def exercise(old, new, work):
    cache = section_dirs(work, "handoff")
    repo = work / "repo"
    repo.mkdir()
    (repo / "sample.py").write_text("def example():\n    return 17\n", encoding="utf-8")
    active = work / "codebase-memory-mcp.exe"
    retired = work / "retired.exe"
    candidate = work / "candidate.exe"
    shutil.copy(old, active)
    shutil.copy(new or old, candidate)
    old_fingerprint, new_fingerprint = fingerprint(active), fingerprint(candidate)
    if new:
        require(old_fingerprint != new_fingerprint, "The two inputs must have distinct fingerprints")
    env = cli_env(cache)
    env["CBM_SUPERVISOR_CHILD"] = str(active)
    env["CBM_ALLOWED_ROOT"] = str(repo)
    setting = run_cli(active, cache, ["config", "set", "watcher_enabled", "false"], timeout=15)
    require(setting.returncode == 0, out_text(setting))
    server = McpServer(
        sys.executable, extra_env=env, cwd=repo,
        args=("-B", "-u", str(SUPERVISOR)),
    )
    peer = McpServer(sys.executable, extra_env=env, cwd=repo, args=server.args)
    try:
        with server:
            hello = server.initialize(timeout=20)
            require(hello["result"]["capabilities"]["tools"]["listChanged"] is True, hello)
            before = server.tools_list(timeout=10)
            before_tools = {item["name"] for item in before}
            index = server.call_tool("index_repository", {
                "repo_path": str(repo), "name": PROJECT, "mode": "fast", "format": "json",
            }, timeout=30)
            require(tool_json(index, "index_repository")["status"] == "indexed",
                    "Initial indexing failed")
            store_generation = require_index(server, None)
            with peer:
                hello = peer.initialize(timeout=20)
                require(hello["result"]["capabilities"]["tools"]["listChanged"] is True, hello)
                require({item["name"] for item in peer.tools_list(timeout=10)} == before_tools,
                        "Parallel session received different tools")
                require_index(peer, store_generation)
                assert_daemon(active, cache, old_fingerprint, 2)

                sessions = [(session, frontend_generation(session)) for session in (server, peer)]
                retire_frontends(sessions, active, retired)
                for session, _ in sessions:
                    wait_for(lambda: "launch failed:" in session.stderr_text(),
                             f"Supervisor {session.proc.pid} did not retry while unavailable")
                require(wait_status_not_running(retired, cache, 15),
                        "The private daemon did not retire after both frontends exited")

                for session, _ in sessions:
                    queue_during_handoff(session, f"during-upgrade-{session.proc.pid}")
                os.replace(candidate, active)
                recovered_tools = []
                for session, generation in sessions:
                    after_tools = read_recovered_tools(session, f"during-upgrade-{session.proc.pid}")
                    recovered_tools.append(after_tools)
                    require(before_tools == {item["name"] for item in after_tools},
                            "Tool names changed after reconnect")
                    require_index(session, store_generation)
                    require(any(
                        int(recovered) > generation for recovered in re.findall(
                            r"recovered generation=(\d+)", session.stderr_text())
                    ), f"Supervisor did not recover: {session.stderr_text()[-1600:]}")
                daemon_pid = assert_daemon(active, cache, new_fingerprint, 2)
                recovered_generation = frontend_generation(server)
            require(peer.proc.returncode == 0 and not peer.proc.stdout.read(),
                    "Parallel supervisor failed to exit cleanly or sent an unsolicited response")
            require_index(server, store_generation)
            search = tool_json(server.call_tool("search_graph", {
                "project": PROJECT, "label": "Function", "name_pattern": "^example$",
                "format": "json",
            }, timeout=30), "search_graph")
            require(search.get("total") == 1 and any(
                group.get("file") == "sample.py" and row[:2] == ["example", "Function"]
                for group in search.get("groups", []) for row in group["rows"]
            ), search)
            require(assert_daemon(active, cache, new_fingerprint, 1) == daemon_pid and
                    frontend_generation(server) == recovered_generation,
                    "Closing the parallel session restarted the surviving frontend or daemon")
            assert_hook(active, cache, repo)
            setting = run_cli(active, cache, ["config", "get", "watcher_enabled"], timeout=15)
            require(setting.returncode == 0 and setting.stdout.strip() == b"false",
                    out_text(setting))
        require(server.proc.returncode == 0 and not server.proc.stdout.read(),
                "Supervisor failed to exit cleanly or sent an unsolicited response")
        # A closed pipe needs a new client handshake, not another retry on the old pipe.
        with McpServer(sys.executable, extra_env=env, cwd=repo, args=server.args) as fresh:
            fresh.initialize(timeout=20)
            current = fresh.tools_list(timeout=10)
            require(all(tools == current for tools in recovered_tools),
                    "Recovered tool descriptions or schemas differ from a fresh session")
            require_index(fresh, store_generation)
        require(fresh.proc.returncode == 0, "New session failed to exit cleanly")
    except (McpError, OSError, RuntimeError, subprocess.SubprocessError, ValueError) as exc:
        raise RuntimeError(f"{exc}\nFirst supervisor:\n{server.stderr_text()[-2400:]}\n"
                           f"Second supervisor:\n{peer.stderr_text()[-2400:]}") from exc
    finally:
        binary = active if active.is_file() else retired
        stopped = run_cli(binary, cache, ["daemon", "stop"], timeout=15)
        require(stopped.returncode == 0, out_text(stopped))
        require(wait_status_not_running(binary, cache, 15), "Private daemon cleanup timed out")
    print(f"PASS: two MCP sessions recovered from {old_fingerprint} to {new_fingerprint}")
    print(f"PASS: tool list notifications, queued requests, {len(before_tools)} tools "
          f"(catalog changed: {before != current}), "
          f"index generation {store_generation}, "
          "query after peer EOF, config, Hook, and new session after final EOF")


def main():
    # Test-seam builds prefer this override even for daemon stop.
    os.environ.pop("CBM_TEST_DAEMON_RUNTIME_PARENT", None)
    if len(sys.argv) not in (2, 3):
        print("Usage: python -B test_supervisor_handoff.py BINARY [NEW_BINARY]")
        return 2
    try:
        binaries = [Path(arg).resolve(strict=True) for arg in sys.argv[1:]]
        if not all(path.is_file() for path in binaries):
            raise ValueError("Inputs must be files")
        # Keep the POSIX rendezvous below the Unix socket path limit.
        parent = None if os.name == "nt" else "/tmp"
        with tempfile.TemporaryDirectory(prefix="cbm-ho-", dir=parent) as directory:
            exercise(binaries[0], binaries[1] if len(binaries) == 2 else None,
                     Path(directory).resolve())
        return 0
    except (McpError, OSError, RuntimeError, subprocess.SubprocessError, ValueError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
