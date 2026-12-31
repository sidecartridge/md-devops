"""Run ST test programs through the firmware's HTTP API and judge them.

Shared by device_check.py (a real device) and usable against EmuMD (its
firmware serves the same API on a forwarded port). Everything here goes through
what a device exposes: the Runner's status, the card, the debug channel and the
health report. Nothing reads Hatari's log, so a check proven in EmuMD is the
same check on the device.

A program is judged, in this order, by:
  1. its exit code, from GET /api/v1/runner once the Runner is idle again;
  2. its report file (<STEM>.LOG) fetched from the card, when it writes one:
     the "N failed" line and every "FAIL" line;
  3. the debug channels, kept for the record: they explain a program that
     died before writing its report, and do not decide anything.

This module is this app's own (it uses the app's HTTP API), like smoke.py and
emu_check.py: it is not one of the portable probe tools.
"""
from __future__ import annotations

import json
import re
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path


class Api:
    """The firmware's HTTP API at host[:port]."""

    def __init__(self, host: str, timeout: float = 10.0):
        self.base = "http://" + host
        self.timeout = timeout

    def request(self, method: str, path: str, body: bytes | None = None,
                headers: dict | None = None, timeout: float | None = None):
        """(status, body bytes); an HTTP error is an answer, not an exception.

        The firmware serves two connections at once, and the debug stream
        holds one: a request that arrives while the previous one is still
        closing is turned away ("connection pool full"). That is retried, a
        few times, as any client would; anything else is raised."""
        for attempt in range(4):
            req = urllib.request.Request(self.base + path, data=body, method=method,
                                         headers=headers or {})
            try:
                with urllib.request.urlopen(req, timeout=timeout or self.timeout) as reply:
                    return reply.status, reply.read()
            except urllib.error.HTTPError as err:
                return err.code, err.read()
            except (ConnectionResetError, ConnectionRefusedError,
                    urllib.error.URLError) as err:
                reason = getattr(err, "reason", err)
                if attempt == 3 or not isinstance(
                        reason, (ConnectionResetError, ConnectionRefusedError)):
                    raise
                time.sleep(0.5 * (attempt + 1))

    def json(self, method: str, path: str, obj=None):
        body = None if obj is None else json.dumps(obj).encode()
        headers = {"Content-Type": "application/json"} if obj is not None else {}
        status, data = self.request(method, path, body, headers)
        try:
            return status, json.loads(data.decode(errors="replace") or "{}")
        except ValueError:
            return status, {"raw": data.decode(errors="replace")}

    def get(self, path: str) -> dict:
        status, obj = self.json("GET", path)
        if status != 200:
            raise RuntimeError(f"GET {path} answered {status}: {obj}")
        return obj

    def put_file(self, remote: str, data: bytes) -> int:
        status, _ = self.request(
            "PUT", f"/api/v1/gemdrive/files/{remote}?overwrite=1", data,
            {"Content-Length": str(len(data))},
            # Python counts it for the whole body: allow for 20 KB/s.
            timeout=max(self.timeout, 60, len(data) / 20480))
        return status

    def get_file(self, remote: str) -> bytes | None:
        status, data = self.request("GET", f"/api/v1/gemdrive/files/{remote}",
                                    timeout=max(self.timeout, 60))
        return data if status == 200 else None

    def delete_file(self, remote: str) -> int:
        status, _ = self.request("DELETE", f"/api/v1/gemdrive/files/{remote}")
        return status


class DebugCapture:
    """The debug channel (GET /api/v1/debug/log), copied to a file while it
    runs. The stream shows only what is sent after it opens, so it is opened
    once and read without a timeout: a timeout in the middle of the chunked
    reply broke the reader, and every reconnection lost what was sent while it
    was away. stop() closes the socket under the blocked read."""

    def __init__(self, api: Api, path: Path):
        self.api, self.path = api, path
        self.stop_flag = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.bytes = 0
        self.connections = 0
        self.sock = None

    def start(self):
        self.thread.start()
        time.sleep(1)  # let the stream open before anything is sent on it
        return self

    def _run(self):
        import http.client
        host, _, port = self.api.base[len("http://"):].partition(":")
        with open(self.path, "wb") as out:
            while not self.stop_flag.is_set():
                conn = None
                try:
                    conn = http.client.HTTPConnection(host, int(port or 80), timeout=10)
                    conn.connect()
                    # The reply says "Connection: close", so http.client hands
                    # the socket to the reply: keep it now, for stop().
                    self.sock = conn.sock
                    self.sock.settimeout(None)  # quiet for minutes is normal
                    conn.request("GET", "/api/v1/debug/log")
                    reply = conn.getresponse()
                    self.connections += 1
                    while not self.stop_flag.is_set():
                        chunk = reply.read1(4096)
                        if not chunk:
                            break
                        out.write(chunk)
                        out.flush()
                        self.bytes += len(chunk)
                except (OSError, http.client.HTTPException):
                    pass
                finally:
                    if conn is not None:
                        conn.close()
                if not self.stop_flag.is_set():
                    time.sleep(1)  # the device rebooted or the link dropped

    def stop(self):
        import socket
        self.stop_flag.set()
        if self.sock is not None:
            try:
                self.sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.thread.join(timeout=5)

    def text(self) -> str:
        return self.path.read_text(errors="replace") if self.path.exists() else ""


def health_problems(before: dict, after: dict) -> list[str]:
    """What the health report says went wrong between two readings."""
    problems = []
    if after.get("uptime_s", 0) < before.get("uptime_s", 0):
        reason = (after.get("reset") or {}).get("reason")
        problems.append(f"the RP rebooted ({reason})")
    crashes = lambda h: (h.get("reset") or {}).get("crash_count", 0)  # noqa: E731
    if crashes(after) > crashes(before):
        problems.append(f"crash count {crashes(before)} -> {crashes(after)}")
    if after.get("rom3_overruns", 0) > before.get("rom3_overruns", 0):
        problems.append(f"ROM3 ring overran {after['rom3_overruns'] - before.get('rom3_overruns', 0)}"
                        " times (commands lost)")
    if (after.get("stack") or {}).get("overflow"):
        problems.append("stack overflow")
    return problems


def log_report(text: str) -> tuple[int | None, list[str]]:
    """(the "N failed" count, the FAIL lines) of a test program's report."""
    failed = None
    for match in re.finditer(r"(\d+) failed", text):
        failed = int(match.group(1))
    fails = [line.strip() for line in text.splitlines() if line.strip().startswith("FAIL")]
    return failed, fails


EXECUTE_DONE = re.compile(r"Runner: EXECUTE done, exit_code=(-?\d+)")


def run_program(api: Api, name: str, timeout: float,
                abort=lambda: None, trace=lambda: "") -> dict:
    """Run /NAME through the Runner and wait for it to end.

    Returns {"ok": started and ended with a known exit code, "exit_code",
    "seconds", "detail"}. `abort()` returning a text stops the wait early with
    that as the reason (emu_check uses it for a halted ST).

    The exit code comes from the Runner's status. A foreground Runner command
    sent after the program ended (`--during "runner meminfo"`) replaces it
    there; the program's end then shows as a later command in the status, and
    the exit code is taken from the firmware's own trace, `trace()` (the UART
    console of a debug build): the first "EXECUTE done" after the run."""
    before = api.get("/api/v1/runner")
    if not before.get("active"):
        return {"ok": False, "exit_code": None, "seconds": 0,
                "detail": "the Runner is not active: start [U], or [G] with the GEMDRIVE Runner"}
    if before.get("tsr") and not before.get("accessory"):
        return {"ok": False, "exit_code": None, "seconds": 0,
                "detail": "[G]: DEVOPS.ACC has not reported in yet"}
    traced_before = len(EXECUTE_DONE.findall(trace()))
    started = time.time()
    status, reply = api.json("POST", "/api/v1/runner/run", {"path": "/" + name})
    if status != 202:
        return {"ok": False, "exit_code": None, "seconds": 0,
                "detail": f"run answered {status}: {reply.get('code', reply)}"}
    return wait_program(api, before, started, timeout, abort, trace, traced_before)


def wait_program(api: Api, before: dict, started: float, timeout: float,
                 abort=lambda: None, trace=lambda: "", traced_before: int = 0,
                 command: str = "EXECUTE") -> dict:
    """Wait for a program started with POST /api/v1/runner/run (command
    "EXECUTE") or /runner/exec ("PEXEC_EXEC") to end. `before` is the
    Runner's status read before it was sent."""
    run_started_ms = None  # last_started_at_ms of this run, once seen
    end = started + timeout
    while time.time() < end:
        reason = abort()
        if reason:
            return {"ok": False, "exit_code": None,
                    "seconds": round(time.time() - started, 1), "detail": reason}
        try:
            st = api.get("/api/v1/runner")
        except (OSError, RuntimeError):
            time.sleep(1)  # a 503 while the Runner restarts, or a dropped link
            continue
        seconds = round(time.time() - started, 1)
        is_ours = (st.get("last_command") == command
                   and st.get("last_started_at_ms") != before.get("last_started_at_ms"))
        if is_ours:
            run_started_ms = st.get("last_started_at_ms")
            if not st.get("busy") and st.get("last_finished_at_ms"):
                return {"ok": True, "exit_code": st.get("last_exit_code"), "seconds": seconds,
                        "detail": f"{st.get('last_path')} exit={st.get('last_exit_code')}"}
        elif (run_started_ms is not None and st.get("last_command") != command
              and (st.get("last_started_at_ms") or 0) > run_started_ms):
            # Ended, and another command has run since: its exit code is in
            # the trace, or nowhere.
            codes = EXECUTE_DONE.findall(trace())[traced_before:]
            if codes:
                return {"ok": True, "exit_code": int(codes[0]), "seconds": seconds,
                        "detail": f"exit={codes[0]} (from the firmware's trace: a later "
                                  f"{st.get('last_command')} replaced it in the status)"}
            return {"ok": False, "exit_code": None, "seconds": seconds,
                    "detail": f"it ended, but a later {st.get('last_command')} replaced its exit "
                              "code in the status, and there is no firmware trace to read it from"}
        time.sleep(0.5)
    return {"ok": False, "exit_code": None, "seconds": round(time.time() - started, 1),
            "detail": f"not finished after {timeout:.0f} s (the ST may have crashed)"}


class SerialCapture:
    """A serial port copied to a file, each line timestamped, while it runs:
    the probe's UART (the firmware's DPRINTF console) or the Multi-device's
    own USB CDC (the cartridge debug channel). When another program holds the
    port (console.py watch opens it exclusively), what that program appends
    to `held_log` during the run is copied instead."""

    def __init__(self, name: str, port: str | None, baud: int, path: Path,
                 held_log: Path | None = None):
        import console  # tools/dev/console.py: port setup and line stamps
        self.console = console
        self.name, self.port, self.baud, self.path = name, port, baud, path
        self.held_log = held_log
        self.status = "not started"
        self.stop_flag = threading.Event()
        self.thread = None
        self.held_from = None

    def start(self):
        if not self.port:
            self.status = "no port found"
            return self
        try:
            fd = self.console.open_port(self.port, self.baud)
        except OSError as err:
            if self.held_log and self.held_log.exists():
                self.held_from = self.held_log.stat().st_size
                self.status = f"{self.port} held by another reader: copied from {self.held_log.name}"
            else:
                self.status = f"{self.port}: {err.strerror or err}"
            return self
        self.status = f"{self.port} at {self.baud} baud"
        self.thread = threading.Thread(target=self._run, args=(fd,), daemon=True)
        self.thread.start()
        return self

    def _run(self, fd: int):
        import os
        import select
        writer = self.console.LogWriter(str(self.path), mirror=False)
        try:
            while not self.stop_flag.is_set():
                ready, _, _ = select.select([fd], [], [], 0.5)
                if not ready:
                    continue
                try:
                    data = os.read(fd, 4096)
                except OSError:
                    break  # the port went away (device unplugged or reset)
                if data:
                    writer.write(data.decode("utf-8", errors="replace"))
        finally:
            os.close(fd)

    def text(self) -> str:
        """What the port has said so far in this run."""
        if self.held_from is not None:
            with open(self.held_log, "rb") as src:
                src.seek(self.held_from)
                return src.read().decode("utf-8", errors="replace")
        return self.path.read_text(errors="replace") if self.path.exists() else ""

    def stop(self):
        self.stop_flag.set()
        if self.thread:
            self.thread.join(timeout=5)
        if self.held_from is not None:
            self.path.write_text(self.text())

    def summary(self) -> dict:
        size = self.path.stat().st_size if self.path.exists() else 0
        return {"channel": self.name, "source": self.status, "file": self.path.name,
                "bytes": size}
