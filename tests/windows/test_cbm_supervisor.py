"""Deadline and stdio recovery regressions for the optional CBM supervisor.

Run with python -B tests/windows/test_cbm_supervisor.py.
"""

import os
from pathlib import Path
import queue
import subprocess
import sys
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
