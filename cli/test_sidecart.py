"""
Unit tests for cli/sidecart.py.

Spin up an in-process http.server-based fake on 127.0.0.1:0 that
records the incoming verb / path / headers / body and serves canned
responses, then exercise the CLI by calling sidecart.main(argv) and
asserting on stdout / stderr / exit code.

Run:
    python3 -m unittest cli/test_sidecart.py
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import socket
import struct
import sys
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer

sys.path.insert(0, os.path.dirname(__file__))
import sidecart  # noqa: E402


class _FakeServerState:
    """Captures the last request and the canned response to serve."""

    def __init__(self) -> None:
        self.last_method: str | None = None
        self.last_path: str | None = None
        self.last_headers: dict[str, str] = {}
        self.last_body: bytes = b""
        # Canned response: (status, body_bytes, headers_dict)
        self.next_status = 200
        self.next_body = b""
        self.next_headers: dict[str, str] = {"Content-Type": "application/json"}


class _FakeHandler(BaseHTTPRequestHandler):
    """Records what the CLI sent and replies with whatever the test set up."""

    state: _FakeServerState  # injected per-test

    def log_message(self, format: str, *args) -> None:  # noqa: A002
        # Silence the default stderr access log so test output stays clean.
        return

    def _capture(self, method: str) -> None:
        s = self.state
        s.last_method = method
        s.last_path = self.path
        s.last_headers = dict(self.headers.items())
        length = int(self.headers.get("Content-Length", "0") or "0")
        s.last_body = self.rfile.read(length) if length > 0 else b""

    def _reply(self) -> None:
        s = self.state
        self.send_response(s.next_status)
        for name, value in s.next_headers.items():
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(s.next_body)))
        self.send_header("Connection", "close")
        self.end_headers()
        if s.next_body:
            self.wfile.write(s.next_body)

    def do_GET(self) -> None:
        self._capture("GET")
        self._reply()

    def do_HEAD(self) -> None:
        self._capture("HEAD")
        s = self.state
        self.send_response(s.next_status)
        for name, value in s.next_headers.items():
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(s.next_body)))
        self.send_header("Connection", "close")
        self.end_headers()

    def do_POST(self) -> None:
        self._capture("POST")
        self._reply()

    def do_PUT(self) -> None:
        self._capture("PUT")
        self._reply()

    def do_DELETE(self) -> None:
        self._capture("DELETE")
        self._reply()


class _FakeServer:
    """Owns an HTTPServer running on its own thread, scoped to one test."""

    def __init__(self) -> None:
        self.state = _FakeServerState()
        # Bind a fresh handler subclass per server so the state injection
        # is per-instance rather than shared global mutable state.
        handler_cls = type(
            "BoundFakeHandler", (_FakeHandler,), {"state": self.state})
        self.httpd = HTTPServer(("127.0.0.1", 0), handler_cls)
        self.thread = threading.Thread(
            target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    @property
    def host(self) -> str:
        host, port = self.httpd.server_address
        return f"{host}:{port}"

    def close(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()
        self.thread.join(timeout=2)


def _run_cli(argv: list[str]) -> tuple[int, str, str]:
    """Invoke sidecart.main with patched stdout/stderr; return code+output."""
    out = io.StringIO()
    err = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        try:
            code = sidecart.main(argv)
        except SystemExit as exc:
            code = int(exc.code) if exc.code is not None else 0
    return code, out.getvalue(), err.getvalue()


class PingTests(unittest.TestCase):
    """End-to-end coverage of `sidecart ping` via the in-process fake."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict | None) -> None:
        body = json.dumps(payload).encode("utf-8") if payload is not None else b""
        self.server.state.next_status = status
        self.server.state.next_body = body

    def test_ping_human_success(self) -> None:
        self._set_response(200, {"ok": True, "version": "v1.2.3", "uptime_s": 42})
        code, out, err = _run_cli(["--host", self.server.host, "ping"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("v1.2.3", out)
        self.assertIn("42s", out)
        self.assertEqual(err, "")
        self.assertEqual(self.server.state.last_method, "GET")
        self.assertEqual(self.server.state.last_path, "/api/v1/ping")
        self.assertIn("User-Agent", self.server.state.last_headers)

    def test_ping_json_success(self) -> None:
        self._set_response(200, {"ok": True, "version": "v9.9", "uptime_s": 1})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "--json", "ping"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(json.loads(out)["version"], "v9.9")

    def test_ping_quiet_success(self) -> None:
        self._set_response(200, {"ok": True, "version": "v0", "uptime_s": 0})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "-q", "ping"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(out, "")

    def test_ping_404_maps_to_exit_3(self) -> None:
        self._set_response(404, {"ok": False, "code": "not_found",
                                 "message": "Route not found"})
        code, out, err = _run_cli(["--host", self.server.host, "ping"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertEqual(out, "")
        self.assertIn("not_found", err)
        self.assertIn("404", err)

    def test_ping_503_maps_to_exit_6(self) -> None:
        self._set_response(503, {"ok": False, "code": "busy",
                                 "message": "SD not mounted"})
        code, _out, err = _run_cli(["--host", self.server.host, "ping"])
        self.assertEqual(code, sidecart.EXIT_BUSY)
        self.assertIn("busy", err)

    def test_ping_500_maps_to_exit_7(self) -> None:
        self._set_response(500, {"ok": False, "code": "internal_error",
                                 "message": "boom"})
        code, _out, err = _run_cli(["--host", self.server.host, "ping"])
        self.assertEqual(code, sidecart.EXIT_SERVER_ERROR)
        self.assertIn("internal_error", err)

    def test_ping_unreachable_maps_to_exit_8(self) -> None:
        # Use a port we know isn't listening (the server's port + 1 is
        # unlikely to be free but might be; safer to pick 1, which is
        # almost always closed).
        code, _out, err = _run_cli(
            ["--host", "127.0.0.1:1", "ping"])
        self.assertEqual(code, sidecart.EXIT_NETWORK)
        self.assertIn("cannot reach", err)


def _health_payload(**overrides: object) -> dict:
    payload = {
        "ok": True,
        "version": "v1.1.0",
        "build": "b9b53cc-dirty.1a2b3c4",
        "debug": True,
        "uptime_s": 42,
        "heap": {"total": 180000, "free": 120000, "min_free": 90000,
                 "sbrk_high_water": 70000},
        "stack": {"reserved": 2048, "high_water": 5120, "painted": 8192,
                  "overflow": False},
        "code_in_ram": 65536,
        "reset": {"reason": "power_on", "phase": None, "pc": None,
                  "lr": None, "sp": None, "crash_count": 0,
                  "crash_loop": False},
        "watchdog": True,
        "rom3_overruns": 3,
        "debugcap_dropped": 0,
        "usbcdc_dropped": 17,
    }
    payload.update(overrides)
    return payload


class MachineTests(unittest.TestCase):
    """`sidecart machine` — GET /api/v1/system/machine."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        self.server.state.next_status = status
        self.server.state.next_body = json.dumps(payload).encode("utf-8")
        self.server.state.next_headers = {"Content-Type": "application/json"}

    def test_machine_with_tos(self) -> None:
        self._set_response(200, {
            "ok": True, "checked_in": True, "mch": "0x00000000", "machine": "st",
            "tos": {"version": "1.04", "date": "1989-04-06", "country": 3, "pal": True},
            "phystop": 1048576, "ram_kb": 1024, "phystop_mismatch": False,
            "screen_base": 1015808})
        code, out, err = _run_cli(["--host", self.server.host, "machine"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(err, "")
        self.assertEqual(self.server.state.last_path, "/api/v1/system/machine")
        for text in ("st (_MCH 0x00000000)", "1.04 of 1989-04-06, country 3, PAL",
                     "0x100000, 1024 KB in the banks", "0x0F8000"):
            self.assertIn(text, out)
        self.assertNotIn("(!)", out)

    def test_machine_without_banks(self) -> None:
        for machine in ("tt", "falcon"):
            self._set_response(200, {
                "ok": True, "checked_in": True, "mch": "0x00030000", "machine": machine,
                "tos": None, "phystop": 4194304, "ram_kb": 4096, "phystop_mismatch": False,
                "screen_base": 4161536})
            code, out, _err = _run_cli(["--host", self.server.host, "machine"])
            self.assertEqual(code, sidecart.EXIT_OK)
            self.assertIn("0x400000, 4096 KB of ST RAM", out)

    def test_machine_not_checked_in(self) -> None:
        self._set_response(200, {
            "ok": True, "checked_in": False, "mch": None, "machine": None, "tos": None,
            "phystop": None, "ram_kb": None, "phystop_mismatch": None, "screen_base": None})
        code, out, _err = _run_cli(["--host", self.server.host, "machine"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("reset the ST", out)

    def test_machine_unknown_cookie_no_tos_and_mismatch(self) -> None:
        self._set_response(200, {
            "ok": True, "checked_in": True, "mch": "0x00050000", "machine": None,
            "tos": None, "phystop": 4194304, "ram_kb": 1024, "phystop_mismatch": True,
            "screen_base": 4161536})
        code, out, _err = _run_cli(["--host", self.server.host, "machine"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("unknown (_MCH 0x00050000)", out)
        self.assertIn("TOS             : not reported", out)
        self.assertIn("(!)", out)

    def test_machine_json(self) -> None:
        payload = {"ok": True, "checked_in": False, "mch": None, "machine": None,
                   "tos": None, "phystop": None, "ram_kb": None,
                   "phystop_mismatch": None, "screen_base": None}
        self._set_response(200, payload)
        code, out, _err = _run_cli(["--host", self.server.host, "--json", "machine"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(json.loads(out), payload)


class HealthTests(unittest.TestCase):
    """`sidecart health` — GET /api/v1/system/health."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        self.server.state.next_status = status
        self.server.state.next_body = json.dumps(payload).encode("utf-8")
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_health_human_prints_every_field(self) -> None:
        self._set_response(200, _health_payload())
        code, out, err = _run_cli(["--host", self.server.host, "health"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(err, "")
        self.assertEqual(self.server.state.last_method, "GET")
        self.assertEqual(self.server.state.last_path, "/api/v1/system/health")
        for text in ("v1.1.0", "b9b53cc-dirty.1a2b3c4 (debug)", "42 s", "120000 / 180000", "90000", "70000",
                     "5120 bytes, 2048 reserved, 8192 measured", "65536",
                     "power_on", "watchdog        : on",
                     "rom3 overruns   : 3", "usbcdc dropped  : 17"):
            self.assertIn(text, out)
        self.assertNotIn("OVERFLOW", out)
        self.assertNotIn("lwip", out)

    def test_health_panic_shows_pc_and_sp(self) -> None:
        self._set_response(200, _health_payload(
            reset={"reason": "panic", "phase": None, "pc": "0x10001234",
                   "lr": None, "sp": "0x20041f00", "crash_count": 3,
                   "crash_loop": True}))
        code, out, _err = _run_cli(["--host", self.server.host, "health"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("panic at 0x10001234", out)
        self.assertIn("sp=0x20041f00", out)
        self.assertIn("crash loop", out)

    def test_health_hardfault_shows_lr(self) -> None:
        self._set_response(200, _health_payload(
            reset={"reason": "hardfault", "phase": None, "pc": "0x10002000",
                   "lr": "0x10003001", "sp": "0x20041e00", "crash_count": 1,
                   "crash_loop": False}))
        code, out, _err = _run_cli(["--host", self.server.host, "health"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("hardfault at 0x10002000  lr=0x10003001", out)

    def test_health_hang_shows_phase(self) -> None:
        self._set_response(200, _health_payload(
            reset={"reason": "hang", "phase": "http_wait", "pc": None,
                   "lr": None, "sp": None, "crash_count": 1,
                   "crash_loop": False}))
        code, out, _err = _run_cli(["--host", self.server.host, "health"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("hang in http_wait", out)

    def test_health_stack_overflow_flagged(self) -> None:
        self._set_response(200, _health_payload(
            stack={"reserved": 2048, "high_water": 8192, "painted": 8192,
                   "overflow": True}))
        code, out, _err = _run_cli(["--host", self.server.host, "health"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("OVERFLOW", out)

    def test_health_lwip_counters(self) -> None:
        self._set_response(200, _health_payload(
            lwip={"mem": [100, 2000, 0], "pbuf_pool": [2, 12, 5]}))
        code, out, _err = _run_cli(["--host", self.server.host, "health"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("lwip pbuf_pool  : used 2  max 12  err 5", out)

    def test_health_json(self) -> None:
        self._set_response(200, _health_payload())
        code, out, _err = _run_cli(
            ["--host", self.server.host, "--json", "health"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(json.loads(out)["heap"]["min_free"], 90000)

    def test_health_quiet(self) -> None:
        self._set_response(200, _health_payload())
        code, out, _err = _run_cli(
            ["--host", self.server.host, "-q", "health"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(out, "")

    def test_health_404_on_older_firmware(self) -> None:
        self._set_response(404, {"ok": False, "code": "not_found",
                                 "message": "Route not found"})
        code, _out, err = _run_cli(["--host", self.server.host, "health"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("not_found", err)

    def test_health_unreachable(self) -> None:
        code, _out, err = _run_cli(["--host", "127.0.0.1:1", "health"])
        self.assertEqual(code, sidecart.EXIT_NETWORK)
        self.assertIn("cannot reach", err)


class VolumeTests(unittest.TestCase):

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict | None) -> None:
        body = json.dumps(payload).encode("utf-8") if payload is not None else b""
        self.server.state.next_status = status
        self.server.state.next_body = body

    def test_volume_human(self) -> None:
        self._set_response(200, {
            "ok": True,
            "total_b": 8 * 1024 * 1024 * 1024,
            "free_b": 1 * 1024 * 1024 * 1024,
            "fs_type": "FAT32",
        })
        code, out, _err = _run_cli(["--host", self.server.host, "gemdrive", "volume"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("FAT32", out)
        self.assertIn("GB", out)
        self.assertEqual(self.server.state.last_path, "/api/v1/gemdrive/volume")
        self.assertEqual(self.server.state.last_method, "GET")

    def test_volume_json(self) -> None:
        self._set_response(200, {"ok": True, "total_b": 1, "free_b": 1,
                                 "fs_type": "FAT16"})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "--json", "gemdrive", "volume"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(json.loads(out)["fs_type"], "FAT16")

    def test_volume_503_busy(self) -> None:
        self._set_response(503, {"ok": False, "code": "busy",
                                 "message": "SD not mounted"})
        code, _out, err = _run_cli(["--host", self.server.host, "gemdrive", "volume"])
        self.assertEqual(code, sidecart.EXIT_BUSY)
        self.assertIn("busy", err)


class LsTests(unittest.TestCase):

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict | None) -> None:
        body = json.dumps(payload).encode("utf-8") if payload is not None else b""
        self.server.state.next_status = status
        self.server.state.next_body = body

    def test_ls_default_root(self) -> None:
        self._set_response(200, {
            "ok": True, "path": "/",
            "entries": [
                {"name": "FOO.TXT", "size": 1234, "is_dir": False,
                 "mtime": "2026-04-30T12:34:56"},
                {"name": "SUB", "size": 0, "is_dir": True,
                 "mtime": "2026-04-29T08:00:00"},
            ],
            "truncated": False,
        })
        code, out, _err = _run_cli(["--host", self.server.host, "gemdrive", "ls"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("FOO.TXT", out)
        self.assertIn("SUB", out)
        self.assertIn("file", out)
        self.assertIn("dir", out)
        # Default path resolves to /api/v1/gemdrive/files?path=%2F or /api/v1/gemdrive/files?path=/.
        self.assertTrue(self.server.state.last_path.startswith("/api/v1/gemdrive/files"))
        self.assertIn("path=", self.server.state.last_path)

    def test_ls_explicit_path(self) -> None:
        self._set_response(200, {"ok": True, "path": "/sub",
                                 "entries": [], "truncated": False})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "gemdrive", "ls", "/sub/foo bar"])
        self.assertEqual(code, sidecart.EXIT_OK)
        # Spaces must be URL-encoded.
        self.assertIn("foo%20bar", self.server.state.last_path)

    def test_ls_truncated_flag_shown(self) -> None:
        self._set_response(200, {
            "ok": True, "path": "/",
            "entries": [{"name": "A", "size": 0, "is_dir": False,
                         "mtime": None}],
            "truncated": True,
        })
        code, out, _err = _run_cli(["--host", self.server.host, "gemdrive", "ls"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("truncated", out)

    def test_ls_404_maps_to_exit_3(self) -> None:
        self._set_response(404, {"ok": False, "code": "not_found",
                                 "message": "Path not found"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "ls", "/missing"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("not_found", err)

    def test_ls_listing_a_file_returns_422(self) -> None:
        self._set_response(422, {"ok": False, "code": "is_file",
                                 "message": "Path is a file"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "ls", "/foo.txt"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("is_file", err)


class FolderMutationTests(unittest.TestCase):
    """Folder create / delete / rename via mkdir / rmdir / mvdir."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict | None) -> None:
        body = json.dumps(payload).encode("utf-8") if payload is not None else b""
        self.server.state.next_status = status
        self.server.state.next_body = body

    # mkdir ----------------------------------------------------------

    def test_mkdir_201(self) -> None:
        self._set_response(201, {"ok": True, "path": "/sub"})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "gemdrive", "mkdir", "/sub"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path, "/api/v1/gemdrive/folders/sub")
        self.assertIn("/sub", out)

    def test_mkdir_409_conflict(self) -> None:
        self._set_response(409, {"ok": False, "code": "conflict",
                                 "message": "Folder already exists"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "mkdir", "/sub"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("conflict", err)

    def test_mkdir_400_name_too_long(self) -> None:
        self._set_response(400, {"ok": False, "code": "name_too_long",
                                 "message": "Stem > 8 chars"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "mkdir", "/longerthan8"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("name_too_long", err)

    # rmdir ----------------------------------------------------------

    def test_rmdir_204(self) -> None:
        # 204 No Content — empty body, no JSON.
        self._set_response(204, None)
        code, out, _err = _run_cli(
            ["--host", self.server.host, "gemdrive", "rmdir", "/sub"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "DELETE")
        self.assertEqual(self.server.state.last_path, "/api/v1/gemdrive/folders/sub")
        self.assertIn("ok", out)

    def test_rmdir_409_not_empty(self) -> None:
        self._set_response(409, {"ok": False, "code": "conflict",
                                 "message": "Folder is not empty"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "rmdir", "/sub"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("not empty", err)

    def test_rmdir_404_is_file(self) -> None:
        self._set_response(404, {"ok": False, "code": "is_file",
                                 "message": "Path is a file"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "rmdir", "/foo.txt"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("is_file", err)

    # mvdir ----------------------------------------------------------

    def test_mvdir_200(self) -> None:
        self._set_response(200, {"ok": True, "from": "/old", "to": "/new"})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "gemdrive", "mvdir", "/old", "/new"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/gemdrive/folders/old/rename")
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body, {"to": "/new"})
        self.assertEqual(
            self.server.state.last_headers.get("Content-Type"),
            "application/json")
        self.assertIn("/old -> /new", out)

    def test_mvdir_422_cycle(self) -> None:
        self._set_response(422, {"ok": False, "code": "unprocessable",
                                 "message": "Cannot rename into descendant"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "mvdir", "/foo", "/foo/bar"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("unprocessable", err)


class FileMutationTests(unittest.TestCase):
    """File delete / rename via rm / mv."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict | None) -> None:
        body = json.dumps(payload).encode("utf-8") if payload is not None else b""
        self.server.state.next_status = status
        self.server.state.next_body = body

    # rm -------------------------------------------------------------

    def test_rm_204(self) -> None:
        self._set_response(204, None)
        code, out, _err = _run_cli(
            ["--host", self.server.host, "gemdrive", "rm", "/foo.txt"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "DELETE")
        self.assertEqual(self.server.state.last_path, "/api/v1/gemdrive/files/foo.txt")
        self.assertIn("ok", out)

    def test_rm_404_is_directory(self) -> None:
        self._set_response(404, {"ok": False, "code": "is_directory",
                                 "message": "Path is a directory"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "rm", "/sub"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("is_directory", err)

    def test_rm_404_not_found(self) -> None:
        self._set_response(404, {"ok": False, "code": "not_found",
                                 "message": "File not found"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "rm", "/missing"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("not_found", err)

    # mv -------------------------------------------------------------

    def test_mv_200(self) -> None:
        self._set_response(200, {"ok": True, "from": "/old.txt",
                                 "to": "/new.txt"})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "gemdrive", "mv", "/old.txt", "/new.txt"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/gemdrive/files/old.txt/rename")
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body, {"to": "/new.txt"})
        self.assertEqual(
            self.server.state.last_headers.get("Content-Type"),
            "application/json")
        self.assertIn("/old.txt -> /new.txt", out)

    def test_mv_409_conflict(self) -> None:
        self._set_response(409, {"ok": False, "code": "conflict",
                                 "message": "Target already exists"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "mv", "/a.txt", "/b.txt"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("conflict", err)

    def test_mv_404_is_directory(self) -> None:
        self._set_response(404, {"ok": False, "code": "is_directory",
                                 "message": "Path is a directory"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "mv", "/sub", "/sub2"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("is_directory", err)


class GetTests(unittest.TestCase):
    """File download via the `get` subcommand."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)
        # Each test uses its own working directory under tmp.
        import tempfile
        self.tmp = tempfile.mkdtemp(prefix="sidecart-get-")
        self.cwd = os.getcwd()
        os.chdir(self.tmp)
        self.addCleanup(self._cleanup)

    def _cleanup(self) -> None:
        os.chdir(self.cwd)
        import shutil
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _set_octets(self, status: int, body: bytes,
                    extra_headers: dict[str, str] | None = None) -> None:
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/octet-stream"}
        if extra_headers:
            self.server.state.next_headers.update(extra_headers)

    def _set_json_error(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_get_full_download(self) -> None:
        payload = b"A" * 5000
        self._set_octets(200, payload)
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "-q", "gemdrive", "get", "/foo.bin"])
        self.assertEqual(code, sidecart.EXIT_OK)
        with open("foo.bin", "rb") as f:
            self.assertEqual(f.read(), payload)
        self.assertEqual(self.server.state.last_method, "GET")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/gemdrive/files/foo.bin")

    def test_get_local_override(self) -> None:
        self._set_octets(200, b"hello")
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "-q", "gemdrive", "get", "/foo.bin", "out.bin"])
        self.assertEqual(code, sidecart.EXIT_OK)
        with open("out.bin", "rb") as f:
            self.assertEqual(f.read(), b"hello")

    def test_get_resume_sends_range(self) -> None:
        # Partial file already on disk: 100 bytes.
        with open("foo.bin", "wb") as f:
            f.write(b"X" * 100)
        # Server responds 206 with the trailing slice.
        slice_data = b"Y" * 50
        self._set_octets(206, slice_data, {
            "Content-Range": "bytes 100-149/150"})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "-q", "gemdrive", "get", "/foo.bin", "-r"])
        self.assertEqual(code, sidecart.EXIT_OK)
        # The CLI must have sent Range: bytes=100-.
        self.assertEqual(
            self.server.state.last_headers.get("Range"), "bytes=100-")
        # Combined file: 100 X's + 50 Y's.
        with open("foo.bin", "rb") as f:
            self.assertEqual(f.read(), b"X" * 100 + b"Y" * 50)

    def test_get_404(self) -> None:
        self._set_json_error(404, {"ok": False, "code": "not_found",
                                   "message": "File not found"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "-q", "gemdrive", "get", "/missing"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("not_found", err)

    def test_get_416_range_invalid(self) -> None:
        # Resume request, but server says range is invalid.
        with open("foo.bin", "wb") as f:
            f.write(b"X" * 200)
        self._set_json_error(416, {"ok": False, "code": "range_invalid",
                                   "message": "Range outside file"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "-q", "gemdrive", "get", "/foo.bin", "-r"])
        # 416 falls into the "other 4xx" bucket = EXIT_BAD_REQUEST.
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("range_invalid", err)


class PutTests(unittest.TestCase):
    """File upload via the `put` subcommand."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)
        import tempfile
        self.tmp = tempfile.mkdtemp(prefix="sidecart-put-")
        self.cwd = os.getcwd()
        os.chdir(self.tmp)
        self.addCleanup(self._cleanup)

    def _cleanup(self) -> None:
        os.chdir(self.cwd)
        import shutil
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _set_response(self, status: int, payload: dict | None) -> None:
        body = json.dumps(payload).encode("utf-8") if payload is not None else b""
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def _write_local(self, name: str, data: bytes) -> None:
        with open(name, "wb") as f:
            f.write(data)

    def test_put_201_create(self) -> None:
        payload = b"\x01\x02\x03" * 1000  # 3 KB
        self._write_local("up.bin", payload)
        self._set_response(201, {"ok": True, "path": "/up.bin",
                                 "size": len(payload)})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "-q", "gemdrive", "put", "up.bin"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "PUT")
        self.assertEqual(self.server.state.last_path, "/api/v1/gemdrive/files/up.bin")
        self.assertEqual(
            self.server.state.last_headers.get("Content-Type"),
            "application/octet-stream")
        self.assertEqual(
            int(self.server.state.last_headers.get("Content-Length", "0")),
            len(payload))
        self.assertEqual(self.server.state.last_body, payload)

    def test_put_force_adds_overwrite_query(self) -> None:
        self._write_local("a.txt", b"hello")
        self._set_response(200, {"ok": True, "path": "/a.txt", "size": 5})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "-q", "gemdrive", "put", "a.txt", "/a.txt", "-f"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("overwrite=1", self.server.state.last_path)
        self.assertEqual(self.server.state.last_body, b"hello")

    def test_put_409_conflict_no_force(self) -> None:
        self._write_local("a.txt", b"hello")
        self._set_response(409, {"ok": False, "code": "conflict",
                                 "message": "File exists"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "-q", "gemdrive", "put", "a.txt"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("conflict", err)
        # No overwrite query when --force is absent.
        self.assertNotIn("overwrite=", self.server.state.last_path)

    def test_put_503_busy(self) -> None:
        self._write_local("a.txt", b"hello")
        self._set_response(503, {"ok": False, "code": "busy",
                                 "message": "Another upload in progress"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "-q", "gemdrive", "put", "a.txt", "/a.txt", "-f"])
        self.assertEqual(code, sidecart.EXIT_BUSY)
        self.assertIn("busy", err)


class RunnerStatusTests(unittest.TestCase):
    """`sidecart runner status`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_status_inactive(self) -> None:
        self._set_response(200, {
            "ok": True, "active": False, "busy": False, "cwd": "",
            "last_command": None, "last_path": None,
            "last_exit_code": None, "last_started_at_ms": None,
            "last_finished_at_ms": None,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "GET")
        self.assertEqual(self.server.state.last_path, "/api/v1/runner")
        self.assertIn("not active", out)

    def test_runner_status_active(self) -> None:
        self._set_response(200, {
            "ok": True, "active": True, "busy": False, "cwd": "/games",
            "last_command": "EXECUTE", "last_path": "/games/prog.tos",
            "last_exit_code": 0, "last_started_at_ms": 1,
            "last_finished_at_ms": 2,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("active   : true", out)
        self.assertIn("busy     : no", out)
        self.assertIn("/games", out)
        self.assertIn("EXECUTE", out)

    def test_runner_status_json(self) -> None:
        payload = {"ok": True, "active": True, "busy": False, "cwd": "",
                   "last_command": None, "last_path": None,
                   "last_exit_code": None, "last_started_at_ms": None,
                   "last_finished_at_ms": None}
        self._set_response(200, payload)
        code, out, _err = _run_cli(
            ["--host", self.server.host, "--json", "runner", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(json.loads(out)["active"], True)


class RunnerResetTests(unittest.TestCase):
    """`sidecart runner reset`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_reset_202(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "reset"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path, "/api/v1/runner/reset")
        self.assertIn("RESET sent", out)

    def test_runner_reset_409_runner_inactive(self) -> None:
        self._set_response(409, {"ok": False, "code": "runner_inactive",
                                 "message": "Runner mode is not active"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "reset"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("runner_inactive", err)


class RunnerRunTests(unittest.TestCase):
    """`sidecart runner run`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_run_202_no_cmdline(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "run", "/PROG.TOS"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/runner/run")
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body["path"], "/PROG.TOS")
        self.assertEqual(body["cmdline"], "")
        self.assertIn("EXECUTE", out)

    def test_runner_run_202_with_cmdline(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "runner", "run",
             "/PROG.TOS", "-v", "--file", "foo.txt"])
        self.assertEqual(code, sidecart.EXIT_OK)
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body["cmdline"], "-v --file foo.txt")

    def test_runner_run_503_busy(self) -> None:
        self._set_response(503, {"ok": False, "code": "busy",
                                 "message": "Runner busy"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "run", "/PROG.TOS"])
        self.assertEqual(code, sidecart.EXIT_BUSY)
        self.assertIn("busy", err)

    def test_runner_run_404_not_found(self) -> None:
        self._set_response(404, {"ok": False, "code": "not_found",
                                 "message": "Program file not found"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "run", "/MISSING.TOS"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("not_found", err)


class RunnerLoadTests(unittest.TestCase):
    """`sidecart runner load`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_load_200_returns_basepage(self) -> None:
        self._set_response(200, {
            "ok": True, "loaded": True, "basepage": 0x800000})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "load", "/PROG.TOS"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/runner/load")
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body["path"], "/PROG.TOS")
        self.assertEqual(body["cmdline"], "")
        self.assertIn("LOAD", out)
        self.assertIn("0x00800000", out)

    def test_runner_load_with_cmdline(self) -> None:
        self._set_response(200, {
            "ok": True, "loaded": True, "basepage": 0x123456})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "runner", "load",
             "/PROG.TOS", "-v", "--file", "foo.txt"])
        self.assertEqual(code, sidecart.EXIT_OK)
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body["cmdline"], "-v --file foo.txt")

    def test_runner_load_409_already_loaded(self) -> None:
        self._set_response(
            409, {"ok": False, "code": "program_already_loaded",
                  "message": "A program is already loaded"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "load", "/PROG.TOS"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("program_already_loaded", err)

    def test_runner_load_409_runner_inactive(self) -> None:
        self._set_response(
            409, {"ok": False, "code": "runner_inactive",
                  "message": "Runner mode not active"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "load", "/PROG.TOS"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("runner_inactive", err)

    def test_runner_load_503_busy(self) -> None:
        self._set_response(503, {"ok": False, "code": "busy",
                                 "message": "Runner busy"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "load", "/PROG.TOS"])
        self.assertEqual(code, sidecart.EXIT_BUSY)
        self.assertIn("busy", err)

    def test_runner_load_422_pexec_failed(self) -> None:
        # Pexec(3) returned a GEMDOS errno; surface it as a 422.
        self._set_response(
            422, {"ok": False, "code": "pexec_failed",
                  "gemdos_errno": -33,
                  "message": "GEMDOS Pexec(3) returned -33"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "load", "/PROG.TOS"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("pexec_failed", err)


class RunnerExecTests(unittest.TestCase):
    """`sidecart runner exec`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_exec_202_no_args(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "exec"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/runner/exec")
        # Empty body — exec takes no parameters; basepage is server-side state.
        self.assertEqual(self.server.state.last_body, b"")
        self.assertIn("EXEC", out)

    def test_runner_exec_409_no_program_loaded(self) -> None:
        self._set_response(
            409, {"ok": False, "code": "no_program_loaded",
                  "message": "No program is loaded"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "exec"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("no_program_loaded", err)

    def test_runner_exec_409_runner_inactive(self) -> None:
        self._set_response(
            409, {"ok": False, "code": "runner_inactive",
                  "message": "Runner mode not active"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "exec"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("runner_inactive", err)

    def test_runner_exec_503_busy(self) -> None:
        self._set_response(503, {"ok": False, "code": "busy",
                                 "message": "Runner busy"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "exec"])
        self.assertEqual(code, sidecart.EXIT_BUSY)
        self.assertIn("busy", err)


class RunnerUnloadTests(unittest.TestCase):
    """`sidecart runner unload`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_unload_200_ok(self) -> None:
        self._set_response(200, {
            "ok": True, "unloaded": True, "basepage": 0xAC1E})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "unload"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/runner/unload")
        self.assertEqual(self.server.state.last_body, b"")
        self.assertIn("UNLOAD", out)
        self.assertIn("0x0000AC1E", out)

    def test_runner_unload_409_no_program_loaded(self) -> None:
        self._set_response(
            409, {"ok": False, "code": "no_program_loaded",
                  "message": "Nothing to unload"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "unload"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("no_program_loaded", err)

    def test_runner_unload_409_runner_inactive(self) -> None:
        self._set_response(
            409, {"ok": False, "code": "runner_inactive",
                  "message": "Runner mode not active"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "unload"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("runner_inactive", err)

    def test_runner_unload_422_mfree_failed(self) -> None:
        self._set_response(
            422, {"ok": False, "code": "mfree_failed",
                  "gemdos_errno": -40,
                  "message": "GEMDOS Mfree returned -40"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "unload"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("mfree_failed", err)


class RunnerCdTests(unittest.TestCase):
    """`sidecart runner cd`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_cd_202(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "cd", "/GAMES"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/runner/cd")
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body["path"], "/GAMES")
        self.assertNotIn("cmdline", body)
        self.assertIn("CD", out)

    def test_runner_cd_404_not_found(self) -> None:
        self._set_response(404, {"ok": False, "code": "not_found",
                                 "message": "Directory not found"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "cd", "/NOPE"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("not_found", err)

    def test_runner_cd_400_not_a_directory(self) -> None:
        self._set_response(400, {"ok": False, "code": "bad_path",
                                 "message": "Path is not a directory"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "cd", "/PROG.TOS"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("bad_path", err)

    def test_runner_cd_409_runner_inactive(self) -> None:
        self._set_response(409, {"ok": False, "code": "runner_inactive",
                                 "message": "Runner not active"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "cd", "/GAMES"])
        self.assertIn("runner_inactive", err)


class RunnerResTests(unittest.TestCase):
    """`sidecart runner res`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_res_low_202(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "res", "low"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path, "/api/v1/runner/res")
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body, {"rez": "low"})
        self.assertIn("RES", out)

    def test_runner_res_med_202(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "runner", "res", "med"])
        self.assertEqual(code, sidecart.EXIT_OK)
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body, {"rez": "med"})

    def test_runner_res_rejects_unknown_rez(self) -> None:
        # argparse `choices` rejects before the request leaves the CLI.
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "res", "high"])
        self.assertNotEqual(code, sidecart.EXIT_OK)
        self.assertIn("invalid choice", err)

    def test_runner_res_409_runner_inactive(self) -> None:
        self._set_response(409, {"ok": False, "code": "runner_inactive",
                                 "message": "Runner not active"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "res", "low"])
        self.assertIn("runner_inactive", err)


class RunnerMeminfoTests(unittest.TestCase):
    """`sidecart runner meminfo`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_meminfo_human(self) -> None:
        self._set_response(200, {
            "ok": True,
            "membottom": 0x000900,
            "memtop": 0x100000,
            "phystop": 0x100000,
            "screenmem": 0x0F8000,
            "basepage": 0x000C00,
            "bank0_kb": 512,
            "bank1_kb": 512,
            "decoded": True,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "meminfo"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "GET")
        self.assertEqual(self.server.state.last_path, "/api/v1/runner/meminfo")
        self.assertIn("0x00100000", out)
        self.assertIn("512 KB", out)
        self.assertIn("total RAM         : 1024 KB", out)
        self.assertIn("[$432]", out)
        self.assertIn("[$FF8001 nibble]", out)

    def test_runner_meminfo_unknown_mmu(self) -> None:
        self._set_response(200, {
            "ok": True,
            "membottom": 0, "memtop": 0, "phystop": 0x400000,
            "screenmem": 0, "basepage": 0,
            "bank0_kb": 0, "bank1_kb": 0,
            "decoded": False,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "meminfo"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("not known", out)
        self.assertIn("ST RAM            : 4096 KB", out)

    def test_runner_meminfo_json(self) -> None:
        self._set_response(200, {
            "ok": True, "membottom": 0x900, "memtop": 0x100000,
            "phystop": 0x100000, "screenmem": 0xF8000, "basepage": 0xC00,
            "bank0_kb": 512, "bank1_kb": 512, "decoded": True,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "--json", "runner", "meminfo"])
        self.assertEqual(code, sidecart.EXIT_OK)
        parsed = json.loads(out)
        self.assertEqual(parsed["bank0_kb"], 512)

    def test_runner_meminfo_504_timeout(self) -> None:
        self._set_response(504, {"ok": False, "code": "gateway_timeout",
                                 "message": "Runner did not respond"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "meminfo"])
        self.assertNotEqual(code, sidecart.EXIT_OK)
        self.assertIn("gateway_timeout", err)

    def test_runner_meminfo_409_runner_inactive(self) -> None:
        self._set_response(409, {"ok": False, "code": "runner_inactive",
                                 "message": "Runner not active"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "meminfo"])
        self.assertIn("runner_inactive", err)


class RunnerAdvStatusTests(unittest.TestCase):
    """`sidecart runner adv status`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_adv_status_installed_etv(self) -> None:
        self._set_response(200, {
            "ok": True, "active": True, "installed": True,
            "hook_vector": "etv_timer",
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "GET")
        self.assertEqual(self.server.state.last_path, "/api/v1/runner/adv")
        self.assertIn("hook vector   : installed (etv_timer @ $400)", out)
        self.assertIn("runner active : yes", out)

    def test_runner_adv_status_installed_vbl(self) -> None:
        self._set_response(200, {
            "ok": True, "active": True, "installed": True,
            "hook_vector": "vbl",
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("hook vector   : installed (vbl @ $70)", out)

    def test_runner_adv_status_inactive(self) -> None:
        self._set_response(200, {
            "ok": True, "active": False, "installed": False,
            "hook_vector": "unknown",
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("hook vector   : not installed", out)
        self.assertIn("runner active : no", out)

    def test_runner_adv_status_json(self) -> None:
        self._set_response(200, {
            "ok": True, "active": True, "installed": True,
            "hook_vector": "etv_timer",
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "--json",
             "runner", "adv", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        parsed = json.loads(out)
        self.assertTrue(parsed["installed"])
        self.assertEqual(parsed["hook_vector"], "etv_timer")


class RunnerAdvMeminfoTests(unittest.TestCase):
    """`sidecart runner adv meminfo`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_adv_meminfo_human(self) -> None:
        self._set_response(200, {
            "ok": True,
            "membottom": 0x000900,
            "memtop": 0x100000,
            "phystop": 0x100000,
            "screenmem": 0x0F8000,
            "basepage": 0x000C00,
            "bank0_kb": 512,
            "bank1_kb": 512,
            "decoded": True,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "meminfo"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/runner/adv/meminfo")
        self.assertIn("0x00100000", out)
        self.assertIn("total RAM         : 1024 KB", out)
        self.assertIn("[$432]", out)

    def test_runner_adv_meminfo_504_timeout(self) -> None:
        self._set_response(504, {"ok": False, "code": "gateway_timeout",
                                 "message": "Runner did not respond"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "meminfo"])
        self.assertNotEqual(code, sidecart.EXIT_OK)
        self.assertIn("gateway_timeout", err)

    def test_runner_adv_meminfo_409_runner_inactive(self) -> None:
        self._set_response(409, {"ok": False, "code": "runner_inactive",
                                 "message": "Runner not active"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "meminfo"])
        self.assertIn("runner_inactive", err)


class RunnerAdvJumpTests(unittest.TestCase):
    """`sidecart runner adv jump`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_adv_jump_decimal(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "jump",
             "16384"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertEqual(self.server.state.last_path,
                         "/api/v1/runner/adv/jump")
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        # CLI normalises to 0x-hex regardless of input form.
        self.assertEqual(body["address"], "0x4000")
        self.assertIn("ADV JUMP 0x004000", out)

    def test_runner_adv_jump_legacy_hex(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "jump",
             "$FA1C00"])
        self.assertEqual(code, sidecart.EXIT_OK)
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body["address"], "0xFA1C00")

    def test_runner_adv_jump_modern_hex(self) -> None:
        self._set_response(202, {"ok": True, "accepted": True})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "jump",
             "0xfa1c00"])
        self.assertEqual(code, sidecart.EXIT_OK)
        body = json.loads(self.server.state.last_body.decode("utf-8"))
        self.assertEqual(body["address"], "0xFA1C00")

    def test_runner_adv_jump_rejects_odd(self) -> None:
        # Should not even reach the server — CLI validates first.
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "jump",
             "0x12345"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("odd", err)
        self.assertIsNone(self.server.state.last_method)

    def test_runner_adv_jump_rejects_out_of_range(self) -> None:
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "jump",
             "0x10000000"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("24-bit", err)
        self.assertIsNone(self.server.state.last_method)

    def test_runner_adv_jump_409_wrong_hook(self) -> None:
        self._set_response(409, {"ok": False, "code": "wrong_hook",
                                 "message": "VBL hook required"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "jump",
             "0xFA1C00"])
        self.assertIn("wrong_hook", err)

    def test_runner_adv_jump_409_runner_inactive(self) -> None:
        self._set_response(409, {"ok": False, "code": "runner_inactive",
                                 "message": "Runner not active"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "jump",
             "0xFA1C00"])
        self.assertIn("runner_inactive", err)


class RunnerAdvLoadTests(unittest.TestCase):
    """`sidecart runner adv load`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)
        # Workstation-side blob the CLI streams into the fake server.
        self.tmp = tempfile.NamedTemporaryFile(delete=False)
        self.tmp.write(b"\xDE\xAD\xBE\xEF" * 64)  # 256 B
        self.tmp.flush()
        self.tmp.close()
        self.addCleanup(lambda: os.unlink(self.tmp.name))

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_runner_adv_load_decimal_address(self) -> None:
        self._set_response(200, {"ok": True, "loaded": True,
                                 "address": 491520, "bytes": 256})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "load",
             self.tmp.name, "491520"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "POST")
        self.assertTrue(self.server.state.last_path.startswith(
            "/api/v1/runner/adv/load"))
        self.assertIn("address=0x78000", self.server.state.last_path)
        self.assertEqual(self.server.state.last_body,
                         b"\xDE\xAD\xBE\xEF" * 64)
        self.assertIn("ADV LOAD", out)

    def test_runner_adv_load_legacy_hex(self) -> None:
        self._set_response(200, {"ok": True, "loaded": True,
                                 "address": 0x78000, "bytes": 256})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "load",
             self.tmp.name, "$78000"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("address=0x78000", self.server.state.last_path)

    def test_runner_adv_load_with_size_truncates(self) -> None:
        self._set_response(200, {"ok": True, "loaded": True,
                                 "address": 0x78000, "bytes": 64})
        code, _out, _err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "load",
             self.tmp.name, "0x78000", "64"])
        self.assertEqual(code, sidecart.EXIT_OK)
        # CLI cap-and-truncates client-side too — the body sent over
        # the wire is exactly the 64 B prefix, regardless of the
        # workstation file's full size.
        self.assertEqual(len(self.server.state.last_body), 64)
        self.assertIn("size=64", self.server.state.last_path)

    def test_runner_adv_load_rejects_odd_address(self) -> None:
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "load",
             self.tmp.name, "0x78001"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("odd", err)
        self.assertIsNone(self.server.state.last_method)

    def test_runner_adv_load_rejects_missing_file(self) -> None:
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "load",
             "/nonexistent/path/here.bin", "0x78000"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("cannot read", err)
        self.assertIsNone(self.server.state.last_method)

    def test_runner_adv_load_409_wrong_hook(self) -> None:
        self._set_response(409, {"ok": False, "code": "wrong_hook",
                                 "message": "VBL hook required"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "adv", "load",
             self.tmp.name, "0x78000"])
        self.assertIn("wrong_hook", err)


class Rom4Tests(unittest.TestCase):
    """`sidecart rom4 info|read|write`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_json(self, status: int, payload: dict) -> None:
        self.server.state.next_status = status
        self.server.state.next_body = json.dumps(payload).encode("utf-8")
        self.server.state.next_headers = {"Content-Type": "application/json"}

    def test_info(self) -> None:
        self._set_json(200, {"ok": True, "address": 0xFA8B00, "size": 1024,
                             "magic": 0x524F4D34})
        code, out, _err = _run_cli(["--host", self.server.host, "rom4", "info"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "GET")
        self.assertEqual(self.server.state.last_path, "/api/v1/rom4")
        self.assertIn("$FA8B00", out)
        self.assertIn("1024 bytes", out)
        self.assertIn("'ROM4'", out)

    def test_read_dump(self) -> None:
        self.server.state.next_status = 200
        self.server.state.next_body = b"HELLO" + bytes(27)
        self.server.state.next_headers = {
            "Content-Type": "application/octet-stream"}
        code, out, _err = _run_cli(["--host", self.server.host, "rom4", "read"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_path, "/api/v1/rom4/data")
        self.assertIn("0000  48 45 4C 4C 4F", out)
        self.assertIn("HELLO", out)
        self.assertIn("0010  ", out)

    def test_read_to_file(self) -> None:
        self.server.state.next_status = 200
        self.server.state.next_body = bytes(range(16))
        self.server.state.next_headers = {
            "Content-Type": "application/octet-stream"}
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "rom4.bin")
            code, out, _err = _run_cli(
                ["--host", self.server.host, "rom4", "read", "-o", path])
            self.assertEqual(code, sidecart.EXIT_OK)
            with open(path, "rb") as f:
                self.assertEqual(f.read(), bytes(range(16)))
        self.assertIn("16 bytes", out)

    def test_write_hex(self) -> None:
        self._set_json(200, {"ok": True, "writes": 1})
        code, out, _err = _run_cli(
            ["--host", self.server.host, "rom4", "write", "0x18", "01", "0A0B"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "PUT")
        self.assertEqual(self.server.state.last_path, "/api/v1/rom4?offset=24")
        self.assertEqual(self.server.state.last_body, b"\x01\x0a\x0b")
        self.assertIn("3 bytes at offset 24", out)

    def test_write_file(self) -> None:
        self._set_json(200, {"ok": True, "writes": 1})
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "data.bin")
            with open(path, "wb") as f:
                f.write(b"ABCD")
            code, _out, _err = _run_cli(
                ["--host", self.server.host, "rom4", "write", "0", "-f", path])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_body, b"ABCD")

    def test_write_needs_data(self) -> None:
        code, _out, err = _run_cli(
            ["--host", self.server.host, "rom4", "write", "0"])
        self.assertEqual(code, sidecart.EXIT_USAGE)
        self.assertIn("HEX bytes or -f FILE", err)
        self.assertIsNone(self.server.state.last_method)

    def test_write_bad_hex(self) -> None:
        code, _out, err = _run_cli(
            ["--host", self.server.host, "rom4", "write", "0", "0G"])
        self.assertEqual(code, sidecart.EXIT_USAGE)
        self.assertIn("pairs of hex digits", err)
        self.assertIsNone(self.server.state.last_method)

    def test_write_out_of_range(self) -> None:
        self._set_json(400, {"ok": False, "code": "out_of_range",
                             "message": "offset + body length is past the "
                                        "end of the area"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "rom4", "write", "1023", "01", "02"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertIn("out_of_range", err)


class RunnerAccessoryTests(unittest.TestCase):
    """The GEMDRIVE Runner's answers: DEVOPS.ACC serves the foreground
    commands once GEM has started it."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_json(self, status: int, payload: dict) -> None:
        self.server.state.next_status = status
        self.server.state.next_body = json.dumps(payload).encode("utf-8")
        self.server.state.next_headers = {"Content-Type": "application/json"}

    def _status(self, accessory: bool) -> str:
        self._set_json(200, {
            "ok": True, "active": True, "busy": False, "cwd": "",
            "tsr": True, "accessory": accessory,
            "last_command": None, "last_path": None, "last_exit_code": None,
            "last_started_at_ms": None, "last_finished_at_ms": None,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "runner", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        return out

    def test_status_accessory_loaded(self) -> None:
        self.assertIn("GEMDRIVE Runner (DEVOPS.ACC loaded)", self._status(True))

    def test_status_accessory_not_loaded(self) -> None:
        self.assertIn("DEVOPS.ACC not loaded yet", self._status(False))

    def test_run_before_the_accessory(self) -> None:
        self._set_json(409, {"ok": False, "code": "accessory_not_loaded",
                             "message": "GEMDRIVE Runner: DEVOPS.ACC has not "
                                        "reported in yet"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "run", "GAME.TOS"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("accessory_not_loaded", err)

    def test_res_under_gem(self) -> None:
        self._set_json(409, {"ok": False, "code": "unsupported_in_tsr",
                             "message": "GEMDRIVE Runner: changing resolution "
                                        "under GEM is not supported"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "res", "low"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("unsupported_in_tsr", err)

    def test_restarting_after_reset(self) -> None:
        self._set_json(503, {"ok": False, "code": "busy",
                             "message": "Runner is restarting after a reset"})
        code, _out, err = _run_cli(
            ["--host", self.server.host, "runner", "run", "GAME.TOS"])
        self.assertEqual(code, sidecart.EXIT_BUSY)
        self.assertIn("restarting", err)


class DebugStatusTests(unittest.TestCase):
    """`sidecart debug status`."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def _set_response(self, status: int, payload: dict) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.server.state.next_status = status
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}

    def test_debug_status_human(self) -> None:
        self._set_response(200, {
            "ok": True,
            "firmware_mode": False,
            "ring_used": 0,
            "ring_capacity": 8192,
            "bytes_dropped": 0,
            "usbcdc_attached": False,
            "usbcdc_dropped": 0,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "debug", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertEqual(self.server.state.last_method, "GET")
        self.assertEqual(self.server.state.last_path, "/api/v1/debug")
        self.assertIn("firmware_mode", out)
        self.assertIn("8192", out)
        self.assertIn("usbcdc_attached", out)

    def test_debug_status_firmware_mode_yes(self) -> None:
        self._set_response(200, {
            "ok": True,
            "firmware_mode": True,
            "ring_used": 42,
            "ring_capacity": 8192,
            "bytes_dropped": 0,
            "usbcdc_attached": True,
            "usbcdc_dropped": 7,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "debug", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        self.assertIn("yes", out)
        self.assertIn("42 / 8192", out)
        # usbcdc_attached: yes, usbcdc_dropped: 7
        self.assertRegex(out, r"usbcdc_attached\s*:\s*yes")
        self.assertRegex(out, r"usbcdc_dropped\s*:\s*7")

    def test_debug_status_json(self) -> None:
        self._set_response(200, {
            "ok": True,
            "firmware_mode": False,
            "ring_used": 0,
            "ring_capacity": 8192,
            "bytes_dropped": 0,
            "usbcdc_attached": False,
            "usbcdc_dropped": 0,
        })
        code, out, _err = _run_cli(
            ["--host", self.server.host, "--json", "debug", "status"])
        self.assertEqual(code, sidecart.EXIT_OK)
        parsed = json.loads(out.strip())
        self.assertEqual(parsed["ring_capacity"], 8192)
        self.assertIn("usbcdc_attached", parsed)
        self.assertIn("usbcdc_dropped", parsed)


class DebugTailTests(unittest.TestCase):
    """`sidecart debug tail`.

    Byte-level streaming of the response body is exercised on
    hardware (urllib + chunked transfer-encoding is stdlib
    behaviour); these tests cover URL hit + error-envelope
    rendering at the CLI layer.
    """

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def test_debug_tail_404_renders_error(self) -> None:
        body = json.dumps({
            "ok": False,
            "code": "not_found",
            "message": "Route not found",
        }).encode("utf-8")
        self.server.state.next_status = 404
        self.server.state.next_body = body
        self.server.state.next_headers = {
            "Content-Type": "application/json"}
        code, _out, err = _run_cli(
            ["--host", self.server.host, "debug", "tail"])
        self.assertEqual(code, sidecart.EXIT_NOT_FOUND)
        self.assertIn("not_found", err)
        self.assertEqual(self.server.state.last_method, "GET")
        self.assertEqual(self.server.state.last_path, "/api/v1/debug/log")


class HostResolutionTests(unittest.TestCase):

    def test_explicit_host_wins_over_env(self) -> None:
        os.environ["SIDECART_HOST"] = "envhost"
        try:
            self.assertEqual(sidecart.resolve_host("clihost"), "clihost")
        finally:
            del os.environ["SIDECART_HOST"]

    def test_env_used_when_no_cli(self) -> None:
        os.environ["SIDECART_HOST"] = "envhost"
        try:
            self.assertEqual(sidecart.resolve_host(None), "envhost")
        finally:
            del os.environ["SIDECART_HOST"]

    def test_default_when_neither(self) -> None:
        os.environ.pop("SIDECART_HOST", None)
        self.assertEqual(sidecart.resolve_host(None), sidecart.DEFAULT_HOST)


class BaseUrlTests(unittest.TestCase):

    def test_bare_hostname_gets_default_port(self) -> None:
        self.assertEqual(sidecart.base_url("foo.local"),
                         "http://foo.local:80")

    def test_host_with_port_kept(self) -> None:
        self.assertEqual(sidecart.base_url("foo.local:8080"),
                         "http://foo.local:8080")

    def test_full_url_kept(self) -> None:
        self.assertEqual(sidecart.base_url("http://foo.local"),
                         "http://foo.local")
        self.assertEqual(sidecart.base_url("http://foo.local/"),
                         "http://foo.local")


class StatusMappingTests(unittest.TestCase):

    def test_known_codes(self) -> None:
        self.assertEqual(sidecart.status_to_exit_code(200), sidecart.EXIT_OK)
        self.assertEqual(sidecart.status_to_exit_code(204), sidecart.EXIT_OK)
        self.assertEqual(sidecart.status_to_exit_code(206), sidecart.EXIT_OK)
        self.assertEqual(sidecart.status_to_exit_code(404),
                         sidecart.EXIT_NOT_FOUND)
        self.assertEqual(sidecart.status_to_exit_code(409),
                         sidecart.EXIT_CONFLICT)
        self.assertEqual(sidecart.status_to_exit_code(400),
                         sidecart.EXIT_BAD_REQUEST)
        self.assertEqual(sidecart.status_to_exit_code(422),
                         sidecart.EXIT_BAD_REQUEST)
        self.assertEqual(sidecart.status_to_exit_code(503), sidecart.EXIT_BUSY)
        self.assertEqual(sidecart.status_to_exit_code(500),
                         sidecart.EXIT_SERVER_ERROR)
        # Other 4xx falls through to bad_request.
        self.assertEqual(sidecart.status_to_exit_code(411),
                         sidecart.EXIT_BAD_REQUEST)


if __name__ == "__main__":
    unittest.main()


class _ResettingServer:
    """A server that accepts a connection and then drops it mid-response.

    Covers what the device does when it reboots under a command: a watchdog,
    a panic or a SELECT press all cut the socket without a reply, and urllib
    surfaces that as ConnectionResetError or RemoteDisconnected rather than
    URLError.
    """

    def __init__(self, mode: str = "immediate") -> None:
        self.mode = mode
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.port = self.sock.getsockname()[1]
        self.host = f"127.0.0.1:{self.port}"
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.running = True
        self.thread.start()

    def _serve(self) -> None:
        while self.running:
            try:
                conn, _addr = self.sock.accept()
            except OSError:
                return
            try:
                conn.recv(65536)
                if self.mode == "partial":
                    # Headers promising a body, then the socket dies: this is
                    # what a reboot mid-download looks like.
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                        b"Content-Length: 1000\r\n\r\n" + b"x" * 10)
                # Reset rather than a clean close, so the client sees ECONNRESET.
                conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                struct.pack("ii", 1, 0))
            except OSError:
                pass
            finally:
                with contextlib.suppress(OSError):
                    conn.close()

    def close(self) -> None:
        self.running = False
        with contextlib.suppress(OSError):
            self.sock.close()
        self.thread.join(timeout=2)


class DroppedConnectionTests(unittest.TestCase):
    """A device that drops the connection must never print a traceback."""

    def _assert_clean_network_error(self, code: int, out: str, err: str) -> None:
        self.assertEqual(code, sidecart.EXIT_NETWORK)
        self.assertNotIn("Traceback", err)
        self.assertNotIn("Traceback", out)
        # Exactly one line, and it is an error line.
        lines = [ln for ln in err.strip().splitlines() if ln.strip()]
        self.assertEqual(len(lines), 1, f"expected one line, got: {lines!r}")
        self.assertTrue(lines[0].startswith("error:"), lines[0])

    def test_reset_before_reply(self) -> None:
        server = _ResettingServer("immediate")
        self.addCleanup(server.close)
        code, out, err = _run_cli(["--host", server.host, "ping"])
        self._assert_clean_network_error(code, out, err)

    def test_reset_on_json_command(self) -> None:
        server = _ResettingServer("immediate")
        self.addCleanup(server.close)
        code, out, err = _run_cli(
            ["--host", server.host, "gemdrive", "ls", "/"])
        self._assert_clean_network_error(code, out, err)

    def test_reset_mid_download(self) -> None:
        server = _ResettingServer("partial")
        self.addCleanup(server.close)
        with tempfile.TemporaryDirectory() as tmp:
            dest = os.path.join(tmp, "out.bin")
            code, out, err = _run_cli(
                ["--host", server.host, "-q", "gemdrive", "get", "/A.BIN",
                 dest])
        self._assert_clean_network_error(code, out, err)

    def test_reset_on_health(self) -> None:
        server = _ResettingServer("immediate")
        self.addCleanup(server.close)
        code, out, err = _run_cli(["--host", server.host, "health"])
        self._assert_clean_network_error(code, out, err)


class _EarlyReplyServer:
    """A server that answers as soon as it has the request headers.

    The device does this for an upload it refuses (409 exists, 503 busy, 404
    parent, 400, 413): it replies and closes without reading the body, so the
    client's next send fails with a broken pipe or a reset while the reply is
    already waiting in its receive buffer. With `reply` None it closes without
    answering at all.
    """

    def __init__(self, reply: bytes | None) -> None:
        self.reply = reply
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.host = f"127.0.0.1:{self.sock.getsockname()[1]}"
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self) -> None:
        try:
            conn, _addr = self.sock.accept()
        except OSError:
            return
        try:
            head = b""
            while b"\r\n\r\n" not in head:
                data = conn.recv(4096)
                if not data:
                    break
                head += data
            if self.reply is not None:
                conn.sendall(self.reply)
            else:
                conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                struct.pack("ii", 1, 0))
        except OSError:
            pass
        finally:
            with contextlib.suppress(OSError):
                conn.close()

    def close(self) -> None:
        with contextlib.suppress(OSError):
            self.sock.close()
        self.thread.join(timeout=2)


def _json_reply(status: int, reason: str, payload: dict) -> bytes:
    body = json.dumps(payload).encode("utf-8")
    return (f"HTTP/1.1 {status} {reason}\r\n"
            f"Content-Type: application/json\r\n"
            f"Content-Length: {len(body)}\r\n"
            f"Connection: close\r\n\r\n").encode("ascii") + body


class UploadRefusedEarlyTests(unittest.TestCase):
    """An upload the device refuses before reading the body reports the
    device's answer, not a network error."""

    # Far more than the loopback socket buffers hold, so the client is still
    # sending when the server closes.
    BIG = 8 * 1024 * 1024

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.local = os.path.join(self.tmp.name, "BIG.BIN")
        with open(self.local, "wb") as f:
            f.write(b"\x00" * self.BIG)

    def _serve(self, reply: bytes | None) -> _EarlyReplyServer:
        server = _EarlyReplyServer(reply)
        self.addCleanup(server.close)
        return server

    def test_put_409_before_body_is_read(self) -> None:
        server = self._serve(_json_reply(
            409, "Conflict",
            {"ok": False, "code": "conflict", "message": "File exists"}))
        code, _out, err = _run_cli(
            ["--host", server.host, "-q", "gemdrive", "put", self.local,
             "/BIG.BIN"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("conflict", err)
        self.assertNotIn("cannot reach", err)

    def test_put_503_before_body_is_read(self) -> None:
        server = self._serve(_json_reply(
            503, "Service Unavailable",
            {"ok": False, "code": "busy", "message": "Upload in progress"}))
        code, _out, err = _run_cli(
            ["--host", server.host, "-q", "gemdrive", "put", self.local,
             "/BIG.BIN"])
        self.assertEqual(code, sidecart.EXIT_BUSY)
        self.assertIn("busy", err)

    def test_put_without_reply_is_network_error(self) -> None:
        server = self._serve(None)
        code, _out, err = _run_cli(
            ["--host", server.host, "-q", "gemdrive", "put", self.local,
             "/BIG.BIN"])
        self.assertEqual(code, sidecart.EXIT_NETWORK)
        self.assertNotIn("Traceback", err)

    def test_adv_load_409_before_body_is_read(self) -> None:
        server = self._serve(_json_reply(
            409, "Conflict",
            {"ok": False, "code": "wrong_hook",
             "message": "VBL hook required"}))
        code, _out, err = _run_cli(
            ["--host", server.host, "runner", "adv", "load", self.local,
             "0x78000"])
        self.assertEqual(code, sidecart.EXIT_CONFLICT)
        self.assertIn("wrong_hook", err)
        self.assertNotIn("cannot reach", err)


class UnexpectedReplyBodyTests(unittest.TestCase):
    """A 200 whose body is not JSON is an error; stray bytes in names are not."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)

    def test_200_with_non_json_body_exits_generic(self) -> None:
        self.server.state.next_status = 200
        self.server.state.next_body = b"<html>captive portal</html>"
        self.server.state.next_headers = {"Content-Type": "text/html"}
        code, out, err = _run_cli(["--host", self.server.host, "ping"])
        self.assertEqual(code, sidecart.EXIT_GENERIC)
        self.assertEqual(out, "")
        self.assertIn("captive portal", err)

    def test_ls_with_cp437_byte_in_name(self) -> None:
        # The firmware sends FAT names as raw CP437 bytes, so 0x82 ('é')
        # arrives as a lone byte that is not valid UTF-8.
        self.server.state.next_status = 200
        self.server.state.next_body = (
            b'{"ok":true,"path":"/","entries":[{"name":"CAF\x82.TXT",'
            b'"size":12,"is_dir":false,"mtime":null}],"truncated":false}')
        code, out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "ls", "/"])
        self.assertEqual(code, sidecart.EXIT_OK, err)
        self.assertIn("CAF", out)
        self.assertIn(".TXT", out)


class GetResumeCompleteTests(unittest.TestCase):
    """`gemdrive get -r` against a local file that is already whole."""

    def setUp(self) -> None:
        self.server = _FakeServer()
        self.addCleanup(self.server.close)
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.local = os.path.join(self.tmp.name, "foo.bin")

    def _set_416(self, remote_size: int) -> None:
        self.server.state.next_status = 416
        self.server.state.next_body = json.dumps({
            "ok": False, "code": "range_invalid",
            "message": "Range outside file bounds"}).encode("utf-8")
        self.server.state.next_headers = {
            "Content-Type": "application/json",
            "Content-Range": f"bytes */{remote_size}"}

    def _write_local(self, size: int) -> None:
        with open(self.local, "wb") as f:
            f.write(b"X" * size)

    def test_resume_on_complete_file_is_ok(self) -> None:
        self._write_local(200)
        self._set_416(200)
        code, out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "get", "/foo.bin",
             self.local, "-r"])
        self.assertEqual(code, sidecart.EXIT_OK, err)
        self.assertIn("already complete", out)
        self.assertEqual(
            self.server.state.last_headers.get("Range"), "bytes=200-")
        self.assertEqual(os.path.getsize(self.local), 200)

    def test_resume_on_larger_local_file_is_refused(self) -> None:
        self._write_local(300)
        self._set_416(200)
        code, out, err = _run_cli(
            ["--host", self.server.host, "gemdrive", "get", "/foo.bin",
             self.local, "-r"])
        self.assertEqual(code, sidecart.EXIT_BAD_REQUEST)
        self.assertEqual(out, "")
        self.assertIn("larger", err)
        # Nothing is truncated: the local file keeps all of its bytes.
        self.assertEqual(os.path.getsize(self.local), 300)


class _ChunkedTailServer:
    """Serves /api/v1/debug/log as one short chunk, then holds the stream
    open until the client has shown it (or a few seconds pass) before
    sending the terminating chunk."""

    def __init__(self, shown: threading.Event) -> None:
        self.shown = shown
        self.shown_before_end = False
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.host = f"127.0.0.1:{self.sock.getsockname()[1]}"
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self) -> None:
        try:
            conn, _addr = self.sock.accept()
        except OSError:
            return
        try:
            conn.recv(65536)
            conn.sendall(b"HTTP/1.1 200 OK\r\n"
                         b"Content-Type: application/octet-stream\r\n"
                         b"Transfer-Encoding: chunked\r\n\r\n"
                         b"5\r\nhello\r\n")
            self.shown_before_end = self.shown.wait(timeout=3)
            conn.sendall(b"0\r\n\r\n")
        except OSError:
            pass
        finally:
            with contextlib.suppress(OSError):
                conn.close()

    def close(self) -> None:
        with contextlib.suppress(OSError):
            self.sock.close()
        self.thread.join(timeout=5)


class _ByteSink:
    """Stands in for sys.stdout.buffer; flags when `expect` has arrived."""

    def __init__(self, expect: bytes, seen: threading.Event) -> None:
        self.data = b""
        self.expect = expect
        self.seen = seen

    def write(self, data: bytes) -> int:
        self.data += data
        if self.expect in self.data:
            self.seen.set()
        return len(data)

    def flush(self) -> None:
        return


class DebugTailStreamingTests(unittest.TestCase):
    """`debug tail` shows bytes as they arrive, not once 256 have piled up."""

    def test_short_chunk_shown_before_stream_ends(self) -> None:
        shown = threading.Event()
        server = _ChunkedTailServer(shown)
        self.addCleanup(server.close)
        sink = _ByteSink(b"hello", shown)
        stdout = type("Stdout", (), {"buffer": sink})()
        err = io.StringIO()
        with contextlib.redirect_stdout(stdout), \
                contextlib.redirect_stderr(err):
            code = sidecart.main(["--host", server.host, "debug", "tail"])
        server.thread.join(timeout=5)
        self.assertEqual(code, sidecart.EXIT_OK, err.getvalue())
        self.assertEqual(sink.data, b"hello")
        self.assertTrue(server.shown_before_end,
                        "the chunk was only shown after the stream ended")
