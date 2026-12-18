"""Optional MCP stdio supervisor for a colocated CBM executable.

Set CBM_SUPERVISOR_CHILD to use a binary at another path. The supervisor
reinitializes after a disconnect and reports uncertain requests without replay.
"""

import datetime
import json
import os
import queue
import signal
import subprocess
import sys
import threading
import time
from collections import deque


BOOTSTRAP_TIMEOUT = 10.0
RECOVERY_TIMEOUT = 20.0
DRAIN_TIMEOUT = 10.0
MAX_FRAME = 64 * 1024 * 1024


def read_message(stream):
    while True:
        first = stream.readline(MAX_FRAME + 1)
        if not first:
            return None
        if first.strip():
            break
    framed = first.lower().startswith(b"content-length:")
    if framed:
        length = int(first.split(b":", 1)[1].strip())
        if not 0 <= length <= MAX_FRAME:
            raise ValueError("invalid Content-Length")
        while True:
            header = stream.readline(8192)
            if not header:
                raise EOFError("truncated headers")
            if header in (b"\r\n", b"\n"):
                break
            if len(header) == 8192:
                raise ValueError("oversized header")
        body = bytearray()
        while len(body) < length:
            part = stream.read(length - len(body))
            if not part:
                raise EOFError("truncated body")
            body.extend(part)
        raw = body
    else:
        if len(first) > MAX_FRAME:
            raise ValueError("oversized message")
        raw = first
    message = json.loads(raw)
    if not isinstance(message, dict):
        raise ValueError("JSON-RPC message must be an object")
    return message, framed


def encode(message, framed=False):
    body = json.dumps(message, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if framed:
        return b"Content-Length: %d\r\n\r\n" % len(body) + body
    return body + b"\n"


def write_message(stream, message, framed=False):
    data = memoryview(encode(message, framed))
    while data:
        written = stream.write(data)
        if not written:
            raise BrokenPipeError("short pipe write")
        data = data[written:]
    stream.flush()


def log(message):
    stamp = datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")
    print("%s [cbm-supervisor] %s" % (stamp, message), file=sys.stderr, flush=True)


def join_io(thread):
    if thread.ident is None:
        return
    thread.join(timeout=0.05)
    if not thread.is_alive():
        return
    if os.name != "nt":
        thread.join(timeout=1)
        return

    # A custom child can leave either end of its pipes in another process.
    # Cancel only this supervisor thread's synchronous I/O. Neither killing
    # descendants nor closing a BufferedReader under its lock is safe here.
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenThread.restype = wintypes.HANDLE
    kernel.OpenThread.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    kernel.CancelSynchronousIo.argtypes = (wintypes.HANDLE,)
    kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
    handle = kernel.OpenThread(0x0001, False, thread.native_id)  # THREAD_TERMINATE
    if not handle:
        if thread.is_alive():
            log("cannot open pipe thread: %s" % ctypes.WinError(ctypes.get_last_error()))
        return
    try:
        # Pin the thread identity before checking liveness again. The thread
        # may still be between two reads/writes when cancellation starts.
        until = time.monotonic() + 1
        while thread.is_alive() and time.monotonic() < until:
            if not kernel.CancelSynchronousIo(handle):
                error = ctypes.get_last_error()
                if error != 1168:  # ERROR_NOT_FOUND: no pending operation
                    log("cannot cancel pipe I/O: %s" % ctypes.WinError(error))
                    break
            thread.join(timeout=0.02)
    finally:
        kernel.CloseHandle(handle)


class Child:
    def __init__(self, command, events, generation):
        self.generation = generation
        self.events = events
        self.outbox = queue.Queue()
        self.stopping = threading.Event()
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.writer = threading.Thread(target=self.write, daemon=True)
        self.proc = subprocess.Popen(
            command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=None,
            start_new_session=os.name != "nt",
        )
        try:
            self.reader.start()
            self.writer.start()
        except BaseException:
            # Supervisor.child isn't assigned until construction succeeds.
            self.stop()
            raise

    def read(self):
        reason = "stdout EOF"
        try:
            while not self.stopping.is_set():
                item = read_message(self.proc.stdout)
                if item is None:
                    break
                self.events.put(("child", self, item[0]))
        except (OSError, ValueError, EOFError) as exc:
            reason = "invalid/closed stdout: %s" % exc
        finally:
            self.proc.stdout.close()
            if not self.stopping.is_set():
                self.events.put(("lost", self, reason))

    def write(self):
        try:
            while not self.stopping.is_set():
                message = self.outbox.get()
                if message is None or self.stopping.is_set():
                    return
                write_message(self.proc.stdin, message)
        except (OSError, ValueError) as exc:
            if not self.stopping.is_set():
                self.events.put(("lost", self, "closed stdin: %s" % exc))
        finally:
            try:
                self.proc.stdin.close()
            except OSError:
                pass  # A broken pipe can also fail the final flush.

    def stop(self):
        self.stopping.set()
        self.outbox.put(None)
        if self.proc.returncode is None:
            if os.name == "nt":
                self.proc.kill()
            else:
                # Do this before wait/poll can release the group leader PID.
                # The shared daemon starts its own detached session.
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            self.proc.wait()
        for thread, pipe in ((self.writer, self.proc.stdin), (self.reader, self.proc.stdout)):
            if thread.ident is None:
                pipe.close()
            else:
                join_io(thread)
                if thread.is_alive():
                    log("pipe thread still retiring after child exit")


class Supervisor:
    def __init__(self, command):
        self.command = command
        # SIGTERM must wake an idle supervisor without interrupting Popen or
        # Child.stop. CPython's SimpleQueue.put is reentrant in a signal handler.
        self.events = queue.SimpleQueue()
        self.child = None
        self.generation = 0
        self.serial = 0
        self.pending = {}
        self.waiting = deque()
        self.initialize = None
        self.initialized = None
        self.ready = False
        self.bootstrap = None
        self.initializing = None
        self.deadline = 0.0
        self.restart_at = 0.0
        self.failures = 0
        self.closing = False
        self.wire_framed = False

    def read_input(self):
        try:
            # The client can close its output or terminate us with stdin still
            # open. Never leave a daemon reader holding sys.stdin's buffer lock
            # during interpreter shutdown.
            with os.fdopen(os.dup(sys.stdin.fileno()), "rb") as stream:
                while True:
                    item = read_message(stream)
                    if item is None:
                        break
                    self.events.put(("input", None, item))
        except (OSError, ValueError, EOFError) as exc:
            log("invalid/closed client input: %s" % exc)
        finally:
            self.events.put(("eof", None, None))

    def output(self, message, framed=None):
        write_message(sys.stdout.buffer, message,
                      self.wire_framed if framed is None else framed)

    def fail(self, request, framed, unknown):
        if "id" not in request:
            return
        self.output({
            "jsonrpc": "2.0", "id": request["id"],
            "error": {
                "code": -32001,
                "message": ("CBM connection lost; execution outcome unknown; "
                            "request was not replayed" if unknown else
                            "CBM is recovering; request was not executed"),
                "data": {"execution": "unknown" if unknown else "not_started",
                         "replayed": False},
            },
        }, framed)

    def send(self, request, framed):
        outgoing = dict(request)
        if "method" in request and "id" in request:
            self.serial += 1
            rid = "__cbm_%d_%d" % (self.generation, self.serial)
            outgoing["id"] = rid
            self.pending[rid] = (request, framed)
            if request["method"] == "initialize":
                self.initializing = rid
                self.deadline = time.monotonic() + BOOTSTRAP_TIMEOUT
        self.child.outbox.put(outgoing)

    def launch(self):
        self.generation += 1
        try:
            self.child = Child(self.command, self.events, self.generation)
        except (OSError, RuntimeError) as exc:
            self.lost("launch failed: %s" % exc)
            return
        log("started generation=%d pid=%d" % (self.generation, self.child.proc.pid))
        if self.initialize is None:
            self.ready = True
            self.flush_waiting()
            return
        self.bootstrap = "__cbm_bootstrap_%d" % self.generation
        request = dict(self.initialize)
        request["id"] = self.bootstrap
        self.child.outbox.put(request)
        self.deadline = time.monotonic() + BOOTSTRAP_TIMEOUT

    def lost(self, reason):
        self.ready = False
        self.bootstrap = None
        self.initializing = None
        if self.child is not None:
            child = self.child
            self.child = None
            code = child.proc.returncode
            child.stop()
            log("disconnected generation=%d pid=%d observed_exit=%s final_exit=%s reason=%s" %
                (child.generation, child.proc.pid, code, child.proc.returncode, reason))
        else:
            log(reason)
        for request, framed in self.pending.values():
            self.fail(request, framed, unknown=True)
        self.pending.clear()
        self.failures += 1
        self.restart_at = time.monotonic() + min(2.0, 0.25 * self.failures)

    def flush_waiting(self):
        while self.ready and self.waiting:
            request, framed, deadline = self.waiting.popleft()
            if time.monotonic() >= deadline:
                self.fail(request, framed, unknown=False)
            else:
                self.send(request, framed)

    def accept(self, request, framed):
        self.wire_framed = framed
        method = request.get("method")
        if method == "notifications/cancelled":
            params = request.get("params") or {}
            cancelled = params.get("requestId")
            for item in list(self.waiting):
                queued, wire, _ = item
                if queued.get("id") == cancelled:
                    self.waiting.remove(item)
                    self.output({"jsonrpc": "2.0", "id": cancelled,
                                 "error": {"code": -32800,
                                           "message": "Request cancelled before execution"}}, wire)
                    return
            for rid, (pending, _) in self.pending.items():
                if pending.get("id") == cancelled and self.ready:
                    outgoing = dict(request)
                    outgoing["params"] = dict(params, requestId=rid)
                    self.child.outbox.put(outgoing)
                    return
        elif method == "notifications/initialized":
            self.initialized = request
            if self.ready:
                self.send(request, framed)
        elif self.ready:
            self.send(request, framed)
        elif method is not None and "id" in request:
            self.waiting.append((request, framed, time.monotonic() + RECOVERY_TIMEOUT))
        # Other notifications/responses belong to the lost child, not its successor.

    def receive(self, message):
        rid = message.get("id")
        if self.bootstrap is not None and rid == self.bootstrap and "method" not in message:
            if "error" in message or not isinstance(message.get("result"), dict):
                self.lost("initialize failed during recovery")
                return
            if self.initialized is not None:
                self.child.outbox.put(self.initialized)
            self.bootstrap = None
            self.ready = True
            self.failures = 0
            log("recovered generation=%d pid=%d" %
                (self.generation, self.child.proc.pid))
            self.flush_waiting()
        elif "method" in message:
            self.output(message)
        elif rid in self.pending:
            request, framed = self.pending.pop(rid)
            if rid == self.initializing:
                self.initializing = None
            if (request.get("method") == "initialize" and "error" not in message
                    and isinstance(message.get("result"), dict)):
                self.initialize = request
                self.failures = 0
            response = dict(message)
            response["id"] = request["id"]
            self.output(response, framed)
        # Late/duplicate responses from an old request must not reach the client.

    def next_deadline(self):
        if self.closing:
            return self.deadline
        deadline = self.waiting[0][2] if self.waiting else None
        if self.child is None:
            process_deadline = self.restart_at
        elif self.bootstrap is not None or self.initializing is not None:
            process_deadline = self.deadline
        else:
            return deadline
        return process_deadline if deadline is None else min(deadline, process_deadline)

    def run(self):
        reader = threading.Thread(target=self.read_input, daemon=True)
        reader.start()
        # Older Windows Python cannot interrupt an indefinite Queue.get with
        # Ctrl+C at a real console. MCP runs over pipes and needs no such timer.
        windows_console = (
            os.name == "nt" and sys.version_info < (3, 14) and sys.stdin.isatty()
        )
        try:
            while True:
                now = time.monotonic()
                if not self.closing:
                    while self.waiting and now >= self.waiting[0][2]:
                        request, framed, _ = self.waiting.popleft()
                        self.fail(request, framed, unknown=False)
                    if self.child is None and now >= self.restart_at:
                        self.launch()
                    elif ((self.bootstrap is not None or self.initializing is not None)
                          and now >= self.deadline):
                        self.lost("initialize timed out")
                elif self.child is None or now >= self.deadline:
                    break
                deadline = self.next_deadline()
                timeout = None if deadline is None else max(0.0, deadline - time.monotonic())
                if windows_console:
                    timeout = 1.0 if timeout is None else min(timeout, 1.0)
                try:
                    kind, child, value = self.events.get(timeout=timeout)
                except queue.Empty:
                    continue
                if kind == "terminate":
                    # No client response can be required during termination.
                    self.pending.clear()
                    break
                if kind == "input":
                    self.accept(*value)
                elif kind == "eof":
                    self.closing = True
                    self.deadline = time.monotonic() + DRAIN_TIMEOUT
                    while self.waiting:
                        request, framed, _ = self.waiting.popleft()
                        self.fail(request, framed, unknown=False)
                    if self.child is not None:
                        self.child.outbox.put(None)
                elif child is self.child:
                    if kind == "child":
                        self.receive(value)
                    elif kind == "lost":
                        self.lost(value)
        except (BrokenPipeError, OSError) as exc:
            log("client output closed: %s" % exc)
        finally:
            if self.child is not None:
                self.child.stop()
            if os.name == "nt":
                join_io(reader)
            for request, framed in self.pending.values():
                try:
                    self.fail(request, framed, unknown=True)
                except OSError:
                    break
        return 0


def main():
    executable = os.environ.get("CBM_SUPERVISOR_CHILD")
    if executable is None:
        name = "codebase-memory-mcp.exe" if os.name == "nt" else "codebase-memory-mcp"
        executable = os.path.join(os.path.dirname(os.path.abspath(__file__)), name)
    supervisor = Supervisor([executable, *sys.argv[1:]])
    if os.name != "nt":
        signal.signal(signal.SIGTERM, lambda *_: supervisor.events.put(("terminate", None, None)))
    return supervisor.run()


if __name__ == "__main__":
    raise SystemExit(main())
