"""Deadline and stdio recovery regressions for the optional CBM supervisor.

Run with python -B tests/windows/test_cbm_supervisor.py.
"""

import os
from pathlib import Path
import queue
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from collections import deque
from unittest.mock import Mock, call, patch


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
import cbm_supervisor as cbm


class ScriptedWaits:
    def __init__(self, test, steps):
        self.test = test
        self.steps = deque(steps)
        self.now = 0.0

    def get(self, *, timeout):
        expected, event = self.steps.popleft()
        if expected is None:
            self.test.assertIsNone(timeout)
        else:
            self.test.assertAlmostEqual(timeout, expected)
        if event is None:
            self.now += timeout
            raise queue.Empty
        return event

    def run(self, supervisor):
        supervisor.events = self
        supervisor.read_input = lambda: None
        stdin = Mock()
        stdin.isatty.return_value = False
        with patch.object(cbm.time, "monotonic", lambda: self.now), \
                patch.object(cbm.sys, "stdin", stdin), patch.object(cbm, "log"):
            self.test.assertEqual(supervisor.run(), 0)
        self.test.assertFalse(self.steps)


class SupervisorDeadlineTests(unittest.TestCase):
    def setUp(self):
        cache = tempfile.TemporaryDirectory()
        self.addCleanup(cache.cleanup)
        env = patch.dict(os.environ, CBM_CACHE_DIR=cache.name, CBM_RUNTIME_DIR=cache.name,
                         CBM_STARTUP_TIMEOUT_MS="")
        env.start()
        self.addCleanup(env.stop)

    def test_bootstrap_budget_tracks_native_startup_with_stdio_margin(self):
        for value, seconds in (("", 125), ("0", 125), ("-1", 125), ("1000ms", 125),
                               ("1", 9), (" +045500", 187), ("9" * 5000, 2405)):
            with self.subTest(value=value[:15]), patch.dict(os.environ, CBM_STARTUP_TIMEOUT_MS=value):
                self.assertEqual(cbm.bootstrap_timeout(), seconds)
        path = Path(os.environ["CBM_CACHE_DIR"]) / "_config.db"
        self.assertFalse(path.exists())
        db = sqlite3.connect(path)
        try:
            db.execute("CREATE TABLE runtime_settings(key TEXT PRIMARY KEY, value TEXT)")
            db.execute("INSERT INTO runtime_settings VALUES ('CBM_STARTUP_TIMEOUT_MS', '60000')")
            db.commit()
            with patch.dict(os.environ, CBM_STARTUP_TIMEOUT_MS="15000"):
                self.assertEqual(cbm.bootstrap_timeout(), 245)
        finally:
            db.close()

    def test_first_handshake_survives_maintenance_before_queued_work(self):
        supervisor = cbm.Supervisor([sys.executable])
        supervisor.output = Mock()
        first, second = Mock(generation=1), Mock(generation=2)
        first.proc.pid, second.proc.pid = 1, 2
        init = {"id": "hello", "method": "initialize"}
        with patch.object(cbm, "Child", side_effect=[first, second]), patch.object(cbm, "log"):
            supervisor.launch()
            supervisor.accept(init, True)
            deadline = supervisor.deadline
            supervisor.accept({"id": 9, "method": "tools/list"}, False)
            supervisor.lost("maintenance")
            supervisor.launch()
            self.assertEqual(supervisor.deadline, deadline)
            supervisor.output.assert_not_called()
            for child in (first, second):
                child.outbox.put.assert_called_once()
                handshake, = child.outbox.put.call_args.args
                self.assertEqual(handshake["method"], "initialize")
            supervisor.receive({"id": handshake["id"], "result": {}})
            supervisor.output.assert_called_once_with({"id": "hello", "result": {}}, True)
            self.assertEqual(second.outbox.put.call_count, 2)
            self.assertEqual(second.outbox.put.call_args.args[0]["method"], "tools/list")

    def test_tool_refresh_only_after_successful_recovery(self):
        supervisor = cbm.Supervisor([])
        supervisor.output = Mock()
        supervisor.child = Mock(generation=1)
        supervisor.child.proc.pid = 1
        supervisor.ready = True
        supervisor.accept({"id": 1, "method": "initialize"}, True)
        caps = {"tools": {"listChanged": False}, "prompts": {"listChanged": False}}
        supervisor.receive({"id": supervisor.initializing, "result": {"capabilities": caps}})
        supervisor.output.assert_called_once_with({"id": 1, "result": {"capabilities": {
            "tools": {"listChanged": True}, "prompts": {"listChanged": False}}}}, True)
        supervisor.output.reset_mock()
        with patch.object(cbm, "Child", return_value=supervisor.child), patch.object(cbm, "log"):
            supervisor.lost("before initialized")
            supervisor.launch()
            supervisor.receive({"id": supervisor.bootstrap, "result": {"capabilities": caps}})
            supervisor.accept({"method": "notifications/initialized"}, True)
            supervisor.lost("restart")
            supervisor.launch()
            supervisor.receive({"id": supervisor.bootstrap, "error": {"code": -32602}})
            supervisor.output.assert_not_called()
            supervisor.launch()
            recovered = {"id": supervisor.bootstrap, "result": {"capabilities": caps}}
            supervisor.receive(recovered)
            supervisor.receive(recovered)
        supervisor.output.assert_called_once_with(
            {"jsonrpc": "2.0", "method": "notifications/tools/list_changed"})

    def test_first_handshake_expires_even_between_launch_attempts(self):
        supervisor = cbm.Supervisor([])
        supervisor.output = Mock()
        supervisor.restart_at = 130.0
        with patch.object(cbm.time, "monotonic", return_value=0):
            supervisor.accept({"id": 4, "method": "initialize"}, True)
            supervisor.accept({"id": 5, "method": "tools/list"}, False)
        ScriptedWaits(self, [(20.0, None), (105.0, None),
                             (0.25, ("eof", None, None))]).run(supervisor)
        errors = {reply["id"]: reply["error"]["data"]["execution"]
                  for (reply, _), _ in supervisor.output.call_args_list}
        self.assertEqual(errors, {4: "not_started", 5: "not_started"})

    def test_interrupted_first_handshake_retries_until_original_deadline(self):
        supervisor = cbm.Supervisor([sys.executable])
        supervisor.output = Mock()
        child = Mock(generation=1)
        child.proc.pid = 1
        with patch.object(cbm, "Child", return_value=child), patch.object(cbm, "log"):
            supervisor.accept({"id": 4, "method": "initialize"}, True)
            supervisor.launch()
            supervisor.receive({"id": supervisor.initializing, "error": {
                "code": -32001, "data": {"execution": "not_started", "replayed": False}}})
            supervisor.output.assert_not_called()
            supervisor.launch()
            with patch.object(cbm.time, "monotonic", return_value=supervisor.deadline):
                supervisor.lost("timeout")
        supervisor.output.assert_called_once()
        self.assertEqual(supervisor.output.call_args.args[0]["error"]["data"],
                         {"execution": "unknown", "replayed": True})

    @unittest.skipUnless(os.name == "nt", "Windows image replacement")
    def test_windows_only_exclusive_maintenance_defers_launch(self):
        import ctypes
        import msvcrt

        root = Path(os.environ["CBM_CACHE_DIR"])
        (root / ".cbm-backup-123-456").touch()
        marker = root / "cbm-daemon-c888acc3ae367a1e" / "cbm-version-cohort-maintenance-v1.lock"
        self.assertFalse(cbm.windows_activation_pending())
        self.assertFalse(marker.exists())
        marker.parent.mkdir()
        supervisor = cbm.Supervisor([str(root / "codebase-memory-mcp.exe")])
        with patch.object(cbm, "Child") as child, patch.object(cbm, "log"):
            child.return_value.proc.pid = 2
            with marker.open("w+b") as owner:
                msvcrt.locking(owner.fileno(), msvcrt.LK_NBLCK, 1)
                os.utime(marker, (1, 1))
                supervisor.launch()
                child.assert_not_called()
                self.assertGreater(supervisor.restart_at, 0)
                previous = Path.cwd()
                try:
                    os.chdir(root.parent)
                    for directory in (root.name, "\\\\?\\" + str(root)):
                        with patch.dict(os.environ, CBM_RUNTIME_DIR=directory):
                            self.assertTrue(cbm.windows_activation_pending())
                finally:
                    os.chdir(previous)
            with marker.open("rb") as reader:
                native = ctypes.c_void_p(msvcrt.get_osfhandle(reader.fileno()))
                overlap = ctypes.create_string_buffer(32)
                self.assertTrue(ctypes.windll.kernel32.LockFileEx(native, 1, 0, 1, 0, overlap))
                self.assertFalse(cbm.windows_activation_pending())
            supervisor.launch()
            child.assert_called_once()

    def test_half_closed_batch_waits_for_recovery_before_draining(self):
        supervisor = cbm.Supervisor([sys.executable])
        supervisor.output = Mock()
        supervisor.initialize = {"id": 1, "method": "initialize"}
        supervisor.initialized = {"method": "notifications/initialized"}
        supervisor.restart_at = 1.0
        child = Mock(generation=1)
        child.proc.pid = 1
        request = {"method": "tools/list", "id": 8}
        waits = ScriptedWaits(self, [
            (1, ("input", None, (request, True))),
            (1, ("eof", None, None)),
            (1, None),
            (9, ("child", child, {"id": "__cbm_bootstrap_1", "result": {}})),
            (9, ("child", child, {"id": "__cbm_1_1", "result": {"tools": []}})),
            (9, ("lost", child, "stdout EOF")),
        ])
        with patch.object(cbm, "Child", return_value=child):
            waits.run(supervisor)
        self.assertEqual(child.outbox.put.call_args_list, [
            call({"id": "__cbm_bootstrap_1", "method": "initialize"}),
            call(supervisor.initialized), call(dict(request, id="__cbm_1_1")), call(None),
        ])
        supervisor.output.assert_called_once_with({"id": 8, "result": {"tools": []}}, True)

    def test_half_closed_batch_expires_while_installation_is_pending(self):
        supervisor = cbm.Supervisor([])
        supervisor.output = Mock()
        supervisor.restart_at = 30
        init = {"id": 1, "method": "initialize"}
        request = {"method": "tools/list", "id": 2}
        ScriptedWaits(self, [
            (30, ("input", None, (init, True))),
            (30, ("input", None, (request, False))),
            (20, ("eof", None, None)),
            (cbm.DRAIN_TIMEOUT, None),
        ]).run(supervisor)
        replies = [args[0] for args, _ in supervisor.output.call_args_list]
        self.assertEqual([(r["id"], r["error"]["data"]["execution"]) for r in replies],
                         [(1, "not_started"), (2, "not_started")])

    def test_explicit_handshake_rejection_does_not_release_queued_work(self):
        supervisor = cbm.Supervisor([])
        supervisor.child = Mock()
        supervisor.ready = True
        supervisor.output = Mock()
        supervisor.accept({"id": 1, "method": "initialize"}, False)
        supervisor.accept({"id": 2, "method": "tools/call"}, True)
        supervisor.receive({"id": supervisor.initializing, "error": {"code": -32602}})
        supervisor.child.outbox.put.assert_called_once()
        rejected, queued = supervisor.output.call_args_list
        self.assertEqual(rejected, call({"id": 1, "error": {"code": -32602}}, False))
        self.assertEqual(queued.args[0]["error"]["data"]["execution"], "not_started")
        self.assertTrue(queued.args[1])

    def test_idle_waits_for_an_event_then_bounds_eof_drain(self):
        supervisor = cbm.Supervisor([])
        supervisor.child = Mock()
        child = supervisor.child
        supervisor.ready = True
        waits = ScriptedWaits(self, [
            (None, ("eof", None, None)),
            (cbm.DRAIN_TIMEOUT, None),
        ])
        waits.run(supervisor)
        child.outbox.put.assert_called_once_with(None)
        child.stop.assert_called_once_with()

    def test_waits_until_queued_expiry_restart_and_init_timeout(self):
        for phase in ("bootstrap", "initializing"):
            with self.subTest(phase=phase):
                supervisor = cbm.Supervisor([])
                supervisor.restart_at = 4.0
                queued = {"method": "tools/call", "id": 33}
                initialize = {"method": "initialize", "id": 42}
                supervisor.waiting.append((queued, True, 2.0))
                supervisor.output = Mock()
                waits = ScriptedWaits(self, [
                    (2.0, None),
                    (2.0, None),
                    (3.0, None),
                    (0.25, ("eof", None, None)),
                ])
                child = Mock(generation=1)
                child.proc.pid = 123

                def launch():
                    self.assertEqual(waits.now, 4.0)
                    supervisor.child = child
                    supervisor.deadline = 7.0
                    setattr(supervisor, phase, "cbm-initializing")
                    if phase == "initializing":
                        supervisor.pending["cbm-initializing"] = (initialize, False)
                        supervisor.init_attempts = 1

                supervisor.launch = launch
                waits.run(supervisor)
                child.stop.assert_called_once_with()
                errors = [args[0]["error"]["data"]["execution"]
                          for args, _ in supervisor.output.call_args_list]
                expected = ["not_started"]
                if phase == "initializing":
                    expected.append("unknown")
                self.assertEqual(errors, expected)

    def test_cancel_before_execution_retains_response_framing(self):
        supervisor = cbm.Supervisor([])
        supervisor.output = Mock()
        request = {"method": "tools/call", "id": "cancel"}
        supervisor.waiting.append((request, True, 2.0))
        supervisor.accept({
            "method": "notifications/cancelled", "params": {"requestId": "cancel"},
        }, False)
        self.assertFalse(supervisor.waiting)
        self.assertEqual(supervisor.output.call_args, call({
            "jsonrpc": "2.0", "id": "cancel",
            "error": {"code": -32800, "message": "Request cancelled before execution"},
        }, True))


def echo_child():
    initialized = False
    recovered = False
    pending = None
    while (item := cbm.read_message(sys.stdin.buffer)) is not None:
        message, _ = item
        method = message["method"]
        if method == "crash":
            return 7
        if method == "notifications/initialized":
            initialized = True
            continue
        if method == "hold":
            pending = message["id"]
            continue
        if method == "notifications/cancelled":
            if pending is None or message["params"]["requestId"] != pending:
                return 8
            response = {"id": pending, "error": {"code": -32800, "message": "Cancelled"}}
            pending = None
        else:
            if method == "initialize":
                recovered = message["id"].startswith("__cbm_bootstrap_")
            response = {"id": message["id"], "result": {
                "initialized": initialized, "recovered": recovered,
            }}
        cbm.write_message(sys.stdout.buffer, {"jsonrpc": "2.0", **response})
    return 0


class SupervisorStdioTests(unittest.TestCase):
    def test_pipelined_eof_drains_requests_behind_initialize(self):
        messages = [{"method": "initialize", "id": 1},
                    {"method": "notifications/initialized"},
                    {"method": "state", "id": 2}]
        result = subprocess.run(
            [sys.executable, "-B", str(ROOT / "scripts" / "cbm_supervisor.py"),
             "-B", __file__, "--echo-child"],
            env={**os.environ, "CBM_SUPERVISOR_CHILD": sys.executable},
            input=b"".join(cbm.encode(item) for item in messages),
            capture_output=True, timeout=15, check=True)
        replies = [cbm.json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual([reply["id"] for reply in replies], [1, 2])
        self.assertTrue(replies[1]["result"]["initialized"])

    def test_client_output_closed_with_input_still_open(self):
        env = {**os.environ, "CBM_SUPERVISOR_CHILD": sys.executable}
        with subprocess.Popen(
            [sys.executable, "-B", "-u", str(ROOT / "scripts" / "cbm_supervisor.py"),
             "-B", __file__, "--echo-child"],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        ) as process:
            try:
                process.stdout.close()
                cbm.write_message(process.stdin, {"method": "initialize", "id": 1})
                self.assertEqual(process.wait(timeout=6), 0)
                self.assertIn(b"client output closed", process.stderr.read())
            finally:
                if process.poll() is None:
                    process.kill()

    @unittest.skipIf(os.name == "nt", "POSIX session termination")
    def test_sigterm_reaps_isolated_child_while_client_input_is_open(self):
        program = """
import os, time
print('{"method":"ready","pid":%d}' % os.getpid(), flush=True)
time.sleep(10)
"""
        env = {**os.environ, "CBM_SUPERVISOR_CHILD": sys.executable}
        with subprocess.Popen(
            [sys.executable, "-B", "-u", str(ROOT / "scripts" / "cbm_supervisor.py"),
             "-B", "-c", program],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        ) as process:
            try:
                import select
                self.assertTrue(select.select([process.stdout], [], [], 5)[0])
                child_pid = cbm.read_message(process.stdout)[0]["pid"]
                self.assertEqual(os.getsid(child_pid), child_pid)
                process.terminate()
                self.assertEqual(process.wait(timeout=5), 0)
                with self.assertRaises(ProcessLookupError):
                    os.kill(child_pid, 0)
            finally:
                if process.poll() is None:
                    process.kill()

    def test_start_failure_reaps_child_and_closes_both_pipes(self):
        for target in ("read", "write"):
            with self.subTest(target=target):
                supervisor = cbm.Supervisor([sys.executable, "-B", "-c",
                                             "import time; time.sleep(8)"])
                real_start = threading.Thread.start
                observed = []

                def start(thread):
                    if thread._target.__name__ == target:
                        observed.append(thread._target.__self__)
                        raise RuntimeError("thread unavailable")
                    return real_start(thread)

                with patch.object(threading.Thread, "start", start), patch.object(cbm, "log"):
                    supervisor.launch()
                child, = observed
                self.assertIsNone(supervisor.child)
                self.assertEqual(supervisor.failures, 1)
                self.assertIsNotNone(child.proc.returncode)
                self.assertTrue(child.proc.stdin.closed and child.proc.stdout.closed)
                self.assertFalse(child.reader.is_alive() or child.writer.is_alive())

    def test_stop_interrupts_both_pipes_held_by_grandchild(self):
        # The second process neither reads stdin nor closes stdout. Bound its
        # life so the regression also cleans up after a broken supervisor.
        program = """
import subprocess, sys, time
subprocess.Popen([sys.executable, "-B", "-c", "import time; time.sleep(4)"],
                 stdin=sys.stdin, stdout=sys.stdout, stderr=subprocess.DEVNULL)
print('{"ready":true}', flush=True)
time.sleep(8)
"""
        events = queue.Queue()
        child = cbm.Child([sys.executable, "-B", "-c", program], events, 1)
        try:
            self.assertEqual(events.get(timeout=5), ("child", child, {"ready": True}))
            child.outbox.put({"data": "x" * (1024 * 1024)})
            time.sleep(0.1)
            self.assertTrue(child.outbox.empty())
            started = time.monotonic()
            child.stop()
            self.assertLess(time.monotonic() - started, 2)
            self.assertFalse(child.reader.is_alive() or child.writer.is_alive())
            self.assertTrue(child.proc.stdin.closed and child.proc.stdout.closed)
            self.assertIsNotNone(child.proc.returncode)
        finally:
            child.stop()

    def test_crash_reinitializes_and_never_replays_a_submitted_request(self):
        env = {**os.environ, "CBM_SUPERVISOR_CHILD": sys.executable}
        with subprocess.Popen(
            [sys.executable, "-B", str(ROOT / "scripts" / "cbm_supervisor.py"),
             "-B", __file__, "--echo-child"],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        ) as process:
            replies = queue.Queue()

            def read_results():
                try:
                    while (item := cbm.read_message(process.stdout)) is not None:
                        replies.put(item)
                finally:
                    replies.put(None)

            reader = threading.Thread(target=read_results, daemon=True)
            reader.start()

            def send(method, request_id=None, framed=False, params=None):
                message = {"jsonrpc": "2.0", "method": method}
                if request_id is not None:
                    message["id"] = request_id
                if params is not None:
                    message["params"] = params
                cbm.write_message(process.stdin, message, framed)

            def receive(request_id, framed=False):
                item = replies.get(timeout=8)
                self.assertIsNotNone(item)
                message, wire = item
                self.assertEqual(wire, framed)
                self.assertEqual(message["id"], request_id)
                return message

            try:
                send("initialize", 1, framed=True)
                self.assertFalse(receive(1, framed=True)["result"]["recovered"])
                send("notifications/initialized")
                send("hold", "active", framed=True)
                send("notifications/cancelled", params={"requestId": "active"})
                self.assertEqual(receive("active", framed=True)["error"]["code"], -32800)
                send("crash", 2)
                self.assertEqual(receive(2)["error"]["data"], {
                    "execution": "unknown", "replayed": False,
                })
                send("state", 3)
                self.assertEqual(receive(3)["result"], {"initialized": True, "recovered": True})
            finally:
                process.stdin.close()
                try:
                    process.wait(timeout=12)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                    raise
                finally:
                    reader.join(timeout=3)
            self.assertEqual(process.returncode, 0)
            self.assertFalse(reader.is_alive())
            self.assertIsNone(replies.get_nowait())


if __name__ == "__main__":
    if sys.argv[1:] == ["--echo-child"]:
        raise SystemExit(echo_child())
    unittest.main()
