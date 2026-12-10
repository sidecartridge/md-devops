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
  3. the debug channel, kept for the record: it can lose bytes, so it only
     explains a program that died before writing its report.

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
        """(status, body bytes); an HTTP error is an answer, not an exception."""
        req = urllib.request.Request(self.base + path, data=body, method=method,
                                     headers=headers or {})
        try:
            with urllib.request.urlopen(req, timeout=timeout or self.timeout) as reply:
                return reply.status, reply.read()
        except urllib.error.HTTPError as err:
            return err.code, err.read()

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
            {"Content-Length": str(len(data))}, timeout=max(self.timeout, 60))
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
    runs. The stream shows only what is sent after it opens."""

    def __init__(self, api: Api, path: Path):
        self.api, self.path = api, path
        self.stop_flag = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.bytes = 0

    def start(self):
        self.thread.start()
        time.sleep(1)  # let the stream open before anything is sent on it
        return self

    def _run(self):
        with open(self.path, "wb") as out:
            while not self.stop_flag.is_set():
                try:
                    req = urllib.request.Request(self.api.base + "/api/v1/debug/log")
                    with urllib.request.urlopen(req, timeout=2) as reply:
                        while not self.stop_flag.is_set():
                            try:
                                chunk = reply.read1(4096)
                            except TimeoutError:
                                continue
                            if not chunk:
                                break
                            out.write(chunk)
                            out.flush()
                            self.bytes += len(chunk)
                except (OSError, urllib.error.URLError):
                    time.sleep(1)  # the device rebooted or the link dropped

    def stop(self):
        self.stop_flag.set()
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


def run_program(api: Api, name: str, timeout: float,
                abort=lambda: None) -> dict:
    """Run /NAME through the Runner and wait for it to end.

    Returns {"ok": started and ended, "exit_code", "seconds", "detail"}.
    `abort()` returning a text stops the wait early with that as the reason
    (emu_check uses it for a halted ST)."""
    before = api.get("/api/v1/runner")
    if not before.get("active"):
        return {"ok": False, "exit_code": None, "seconds": 0,
                "detail": "the Runner is not active: start [U], or [G] with the GEMDRIVE Runner"}
    if before.get("tsr") and not before.get("accessory"):
        return {"ok": False, "exit_code": None, "seconds": 0,
                "detail": "[G]: DEVOPS.ACC has not reported in yet"}
    started = time.time()
    status, reply = api.json("POST", "/api/v1/runner/run", {"path": "/" + name})
    if status != 202:
        return {"ok": False, "exit_code": None, "seconds": 0,
                "detail": f"run answered {status}: {reply.get('code', reply)}"}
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
        if (not st.get("busy") and st.get("last_command") == "EXECUTE"
                and st.get("last_started_at_ms") != before.get("last_started_at_ms")
                and st.get("last_finished_at_ms")):
            return {"ok": True, "exit_code": st.get("last_exit_code"),
                    "seconds": round(time.time() - started, 1),
                    "detail": f"{st.get('last_path')} exit={st.get('last_exit_code')}"}
        time.sleep(0.5)
    return {"ok": False, "exit_code": None, "seconds": round(time.time() - started, 1),
            "detail": f"not finished after {timeout:.0f} s (the ST may have crashed)"}
