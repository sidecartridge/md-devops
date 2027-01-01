#!/usr/bin/env python3
"""
sidecart — Python CLI for the md-devops Remote HTTP Management API.

Single-file, stdlib-only (Python >= 3.10). Talks HTTP to a Pico W
running the md-devops microfirmware. See docs/api.md for the full
endpoint reference.

Usage:
    python3 cli/sidecart.py [--host HOST[:PORT]] [--json] [-q] <verb> [args]

Default host is `sidecart.local` (mDNS); override with `--host` or
the `SIDECART_HOST` env var. `--json` emits the raw response envelope
on stdout instead of human-readable output. `-q/--quiet` silences
normal output; errors always go to stderr.

Subcommands:
    ping                                          GET  /api/v1/ping
    health                                        GET  /api/v1/system/health
    gemdrive volume                               GET  /api/v1/gemdrive/volume
    gemdrive ls [PATH]                            GET  /api/v1/gemdrive/files?path=...
    gemdrive get REMOTE [LOCAL] [-r/--resume]     GET  /api/v1/gemdrive/files/<rel>
    gemdrive put LOCAL [REMOTE] [-f/--force]      PUT  /api/v1/gemdrive/files/<rel>
    gemdrive rm REMOTE                            DEL  /api/v1/gemdrive/files/<rel>
    gemdrive mv FROM TO                           POST /api/v1/gemdrive/files/<from>/rename
    gemdrive mkdir REMOTE                         POST /api/v1/gemdrive/folders/<rel>
    gemdrive rmdir REMOTE                         DEL  /api/v1/gemdrive/folders/<rel>
    gemdrive mvdir FROM TO                        POST /api/v1/gemdrive/folders/<from>/rename
    runner …                                      /api/v1/runner/*    (see docs/api.md)
    debug …                                       /api/v1/debug, /api/v1/debug/log
    rom4 info                                     GET  /api/v1/rom4
    rom4 read [-o FILE]                           GET  /api/v1/rom4/data
    rom4 write OFFSET HEX... | -f FILE            PUT  /api/v1/rom4?offset=N

Exit codes:
    0  success
    1  generic / unexpected
    2  argparse usage error
    3  server returned 404
    4  server returned 409
    5  server returned 400 / 422 / other 4xx
    6  server returned 503 (busy or SD unmounted)
    7  server returned 5xx other than 503
    8  network error: couldn't reach the host, or it dropped the
       connection (a reboot, a panic or a SELECT press all look like this)

Examples:
    python3 cli/sidecart.py ping
    python3 cli/sidecart.py health
    python3 cli/sidecart.py machine
    SIDECART_HOST=192.168.1.42 python3 cli/sidecart.py gemdrive ls /games
    python3 cli/sidecart.py gemdrive get FILE.TOS -r
    python3 cli/sidecart.py gemdrive put LOCAL.PRG -f
    python3 cli/sidecart.py gemdrive mvdir OLDNAME NEWNAME
    python3 cli/sidecart.py runner run /HELLODBG.TOS
    python3 cli/sidecart.py debug status
    python3 cli/sidecart.py rom4 write 0x10 01 02 03
"""

from __future__ import annotations

import argparse
import http.client
import json
import os
import socket
import sys
import urllib.error
import urllib.parse
import urllib.request

DEFAULT_HOST = "sidecart.local"
DEFAULT_PORT = 80
USER_AGENT = "sidecart-cli/0.1"
REQUEST_TIMEOUT_S = 10

# The device dropping a connection is a normal thing to survive -- it reboots
# on a watchdog, a panic or a SELECT press, and the HTTP server closes idle
# connections on purpose. urllib only wraps some of that in URLError; the rest
# escapes as a bare OSError and used to reach the user as a traceback.
# IncompleteRead is in here because a chunked body cut short raises it rather
# than an OSError.
CONNECTION_DROPPED = (
    ConnectionResetError,
    ConnectionAbortedError,
    BrokenPipeError,
    http.client.RemoteDisconnected,
    http.client.IncompleteRead,
    socket.timeout,
    TimeoutError,
)


def _dropped(operation: str, exc: BaseException) -> int:
    """Report a dropped connection as one line and the network exit code."""
    detail = str(exc) or exc.__class__.__name__
    print(f"error: {operation}: connection dropped by the device ({detail})",
          file=sys.stderr)
    return EXIT_NETWORK

# Granular exit-code map, so shell scripts can branch on the category of a
# failure rather than parsing the message.
EXIT_OK = 0
EXIT_GENERIC = 1
EXIT_USAGE = 2
EXIT_NOT_FOUND = 3
EXIT_CONFLICT = 4
EXIT_BAD_REQUEST = 5
EXIT_BUSY = 6
EXIT_SERVER_ERROR = 7
EXIT_NETWORK = 8


def resolve_host(cli_host: str | None) -> str:
    """Pick host:port to talk to.

    Precedence: explicit --host > $SIDECART_HOST > DEFAULT_HOST.
    """
    if cli_host:
        return cli_host
    env = os.environ.get("SIDECART_HOST", "").strip()
    if env:
        return env
    return DEFAULT_HOST


def base_url(host: str) -> str:
    if "://" in host:
        return host.rstrip("/")
    if ":" in host:
        return f"http://{host}"
    return f"http://{host}:{DEFAULT_PORT}"


def status_to_exit_code(status: int) -> int:
    """Map an HTTP status code from the server to a CLI exit code."""
    if 200 <= status < 300:
        return EXIT_OK
    if status == 404:
        return EXIT_NOT_FOUND
    if status == 409:
        return EXIT_CONFLICT
    if status in (400, 422):
        return EXIT_BAD_REQUEST
    if status == 503:
        return EXIT_BUSY
    if 500 <= status < 600:
        return EXIT_SERVER_ERROR
    # 4xx other than the buckets above (e.g. 405, 411, 413, 415, 416).
    return EXIT_BAD_REQUEST


def request_json(method: str, url: str, *, body: bytes | None = None,
                 headers: dict[str, str] | None = None,
                 timeout: float = REQUEST_TIMEOUT_S
                 ) -> tuple[int, dict | None, bytes]:
    """GET/HEAD/POST/PUT/DELETE the URL and return (status, parsed_json, raw).

    parsed_json is None when the response body isn't valid JSON or when
    the body is empty. The raw bytes are always returned so callers
    that want to handle non-JSON responses (file downloads in S5) can.

    HTTP error responses (4xx, 5xx) are NOT raised — they're returned
    with their status code so the caller can render the JSON error
    envelope. urllib.error.URLError (DNS / connection refused) is the
    only thing that aborts with EXIT_NETWORK.
    """
    req_headers = {"User-Agent": USER_AGENT, "Accept": "application/json"}
    if headers:
        req_headers.update(headers)
    req = urllib.request.Request(url, data=body, headers=req_headers,
                                 method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read()
            status = resp.status
    except CONNECTION_DROPPED as exc:
        # Re-raised as URLError so the callers' existing handling applies;
        # the reason carries what actually happened.
        detail = str(exc) or exc.__class__.__name__
        raise urllib.error.URLError(
            f"connection dropped by the device ({detail})") from exc
    except urllib.error.HTTPError as exc:
        # Server returned >= 400 — read its body so we can render the
        # error envelope, then close the response handle to silence
        # ResourceWarning under Python 3.14+.
        try:
            raw = exc.read() if exc.fp is not None else b""
        finally:
            exc.close()
        status = exc.code
    return status, _parse_json(raw), raw


def _parse_json(raw: bytes) -> dict | None:
    """Parse a reply body; None when it is empty or not JSON.

    Decoded with errors="replace": file names in a listing are raw CP437
    bytes the firmware does not escape, and one byte >= 0x80 must not make
    the whole reply unreadable.
    """
    if not raw:
        return None
    try:
        return json.loads(raw.decode("utf-8", errors="replace"))
    except json.JSONDecodeError:
        return None


def render_error(parsed: dict | None, raw: bytes, status: int,
                 stream=None) -> None:
    """Render an error envelope on stderr in human form.

    `stream` resolves at call time (default sys.stderr) so callers that
    redirect sys.stderr (e.g. unittest harnesses) capture our output.
    """
    if stream is None:
        stream = sys.stderr
    if parsed and parsed.get("ok") is False:
        code = parsed.get("code", "unknown")
        msg = parsed.get("message", "")
        print(f"error ({status} {code}): {msg}", file=stream)
    else:
        body_preview = raw.decode("utf-8", errors="replace").strip()
        print(f"error ({status}): {body_preview}", file=stream)


def _reply_error(parsed: dict | None, raw: bytes, status: int) -> int:
    """Render an error reply and return the exit code for it.

    A 2xx only gets here when its body is not the reply the command
    expects (not JSON, or no "ok": true). That is an unexpected reply, not
    a success, so it exits EXIT_GENERIC rather than 0.
    """
    render_error(parsed, raw, status)
    code = status_to_exit_code(status)
    return EXIT_GENERIC if code == EXIT_OK else code


def cmd_ping(args: argparse.Namespace) -> int:
    """GET /api/v1/ping → print version + uptime, or JSON with --json."""
    url = base_url(args.host) + "/api/v1/ping"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        # Re-emit with stable formatting.
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
    elif not args.quiet:
        version = parsed.get("version", "?")
        uptime_s = parsed.get("uptime_s", 0)
        print(f"ok  version={version}  uptime={uptime_s}s")
    return EXIT_OK


def _describe_reset(reset: dict) -> str:
    """One line for the `reset` object of the health report."""
    reason = reset.get("reason", "?")
    if reason == "hang":
        return f"hang in {reset.get('phase') or '?'}"
    if reason in ("panic", "hardfault"):
        line = f"{reason} at {reset.get('pc') or '?'}"
        if reset.get("lr"):
            line += f"  lr={reset['lr']}"
        return line + f"  sp={reset.get('sp') or '?'}"
    return reason


def cmd_machine(args: argparse.Namespace) -> int:
    """GET /api/v1/system/machine — the Atari the cartridge is in, and its TOS."""
    url = base_url(args.host) + "/api/v1/system/machine"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK
    if args.quiet:
        return EXIT_OK

    if not parsed.get("checked_in"):
        print("the ST has not checked in since the device started: reset the ST")
        return EXIT_OK
    machine = parsed.get("machine") or "unknown"
    print(f"machine         : {machine} (_MCH {parsed.get('mch', '?')})")
    tos = parsed.get("tos")
    if tos:
        tv = "PAL" if tos.get("pal") else "NTSC"
        print(f"TOS             : {tos.get('version', '?')} of {tos.get('date', '?')}, "
              f"country {tos.get('country', '?')}, {tv}")
    else:
        print("TOS             : not reported")
    ram = parsed.get("ram_kb")
    mismatch = "  (!) TOS and the MMU disagree" if parsed.get("phystop_mismatch") else ""
    where = "of ST RAM" if parsed.get("machine") in ("tt", "falcon") else "in the banks"
    print(f"phystop         : 0x{parsed.get('phystop', 0):06X}"
          f"{f', {ram} KB {where}' if ram else ''}{mismatch}")
    print(f"screen          : 0x{parsed.get('screen_base', 0):06X}")
    return EXIT_OK


def cmd_health(args: argparse.Namespace) -> int:
    """GET /api/v1/system/health — heap, stack, reset reason, drops."""
    url = base_url(args.host) + "/api/v1/system/health"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK
    if args.quiet:
        return EXIT_OK

    heap = parsed.get("heap", {})
    stack = parsed.get("stack", {})
    reset = parsed.get("reset", {})
    print(f"version         : {parsed.get('version', '?')}")
    build_type = "debug" if parsed.get("debug") else "release"
    print(f"build           : {parsed.get('build', '?')} ({build_type})")
    print(f"uptime          : {parsed.get('uptime_s', 0)} s")
    print(f"heap free       : {heap.get('free', 0)} / {heap.get('total', 0)} bytes")
    print(f"heap min free   : {heap.get('min_free', 0)} bytes")
    print(f"sbrk high-water : {heap.get('sbrk_high_water', 0)} bytes")
    overflow = "  OVERFLOW" if stack.get("overflow") else ""
    print(f"stack high-water: {stack.get('high_water', 0)} bytes, "
          f"{stack.get('reserved', 0)} reserved, "
          f"{stack.get('painted', 0)} measured{overflow}")
    print(f"code in RAM     : {parsed.get('code_in_ram', 0)} bytes")
    print(f"last reset      : {_describe_reset(reset)}")
    loop = "  crash loop: countdown stopped" if reset.get("crash_loop") else ""
    print(f"crash count     : {reset.get('crash_count', 0)}{loop}")
    print(f"watchdog        : {'on' if parsed.get('watchdog') else 'off'}")
    print(f"rom3 overruns   : {parsed.get('rom3_overruns', 0)}")
    print(f"debugcap dropped: {parsed.get('debugcap_dropped', 0)}")
    print(f"usbcdc dropped  : {parsed.get('usbcdc_dropped', 0)}")
    lwip = parsed.get("lwip")
    if isinstance(lwip, dict):
        for name, counters in lwip.items():
            used, peak, err = (list(counters) + [0, 0, 0])[:3]
            print(f"lwip {name:<11}: used {used}  max {peak}  err {err}")
    return EXIT_OK


def _format_bytes(n: int) -> str:
    """Render a byte count as a short human-readable string."""
    units = ("B", "KB", "MB", "GB", "TB")
    size = float(n)
    for unit in units:
        if size < 1024.0 or unit == units[-1]:
            return f"{size:.1f} {unit}" if unit != "B" else f"{int(size)} {unit}"
        size /= 1024.0
    return f"{n} B"  # unreachable


def cmd_volume(args: argparse.Namespace) -> int:
    """GET /api/v1/gemdrive/volume → print free / total / fs_type."""
    url = base_url(args.host) + "/api/v1/gemdrive/volume"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
    elif not args.quiet:
        total_b = int(parsed.get("total_b", 0))
        free_b = int(parsed.get("free_b", 0))
        fs_type = parsed.get("fs_type", "?")
        print(f"free {_format_bytes(free_b)} / "
              f"total {_format_bytes(total_b)}  ({fs_type})")
    return EXIT_OK


def _folders_url(host: str, remote: str) -> str:
    """Build /api/v1/gemdrive/folders/<remote>, URL-encoding everything except '/'."""
    encoded = urllib.parse.quote(remote.lstrip("/"), safe="/")
    return base_url(host) + "/api/v1/gemdrive/folders/" + encoded


def _files_url(host: str, remote: str) -> str:
    """Build /api/v1/gemdrive/files/<remote>, URL-encoding everything except '/'."""
    encoded = urllib.parse.quote(remote.lstrip("/"), safe="/")
    return base_url(host) + "/api/v1/gemdrive/files/" + encoded


def _do_mutation(args: argparse.Namespace, method: str, url: str,
                 body: bytes | None,
                 headers: dict[str, str] | None) -> int:
    """Shared scaffolding for write subcommands: send the request, map
    response to exit code, render JSON or human output."""
    try:
        status, parsed, raw = request_json(method, url, body=body,
                                           headers=headers)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    # Successful no-content responses (204 delete) return empty raw.
    success = (200 <= status < 300)
    if not success:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
        else:
            sys.stdout.write("{}\n")
    elif not args.quiet:
        if parsed and "path" in parsed:
            print(f"ok  {parsed['path']}")
        elif parsed and "from" in parsed and "to" in parsed:
            print(f"ok  {parsed['from']} -> {parsed['to']}")
        else:
            print("ok")
    return EXIT_OK


def cmd_mkdir(args: argparse.Namespace) -> int:
    """POST /api/v1/gemdrive/folders/<remote>."""
    url = _folders_url(args.host, args.remote)
    return _do_mutation(args, "POST", url, body=None, headers=None)


def cmd_rmdir(args: argparse.Namespace) -> int:
    """DELETE /api/v1/gemdrive/folders/<remote>."""
    url = _folders_url(args.host, args.remote)
    return _do_mutation(args, "DELETE", url, body=None, headers=None)


def cmd_mvdir(args: argparse.Namespace) -> int:
    """POST /api/v1/gemdrive/folders/<from>/rename body {'to': '<to>'}."""
    url = _folders_url(args.host, args.from_) + "/rename"
    body = json.dumps({"to": args.to}, separators=(",", ":")).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    return _do_mutation(args, "POST", url, body=body, headers=headers)


def cmd_rm(args: argparse.Namespace) -> int:
    """DELETE /api/v1/gemdrive/files/<remote>."""
    url = _files_url(args.host, args.remote)
    return _do_mutation(args, "DELETE", url, body=None, headers=None)


def cmd_mv(args: argparse.Namespace) -> int:
    """POST /api/v1/gemdrive/files/<from>/rename body {'to': '<to>'}."""
    url = _files_url(args.host, args.from_) + "/rename"
    body = json.dumps({"to": args.to}, separators=(",", ":")).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    return _do_mutation(args, "POST", url, body=body, headers=headers)


def _format_progress(done: int, total: int) -> str:
    if total > 0:
        return f"{done // 1024} KB / {total // 1024} KB"
    return f"{done // 1024} KB"


def cmd_get(args: argparse.Namespace) -> int:
    """GET /api/v1/gemdrive/files/<remote> → stream raw bytes to LOCAL."""
    url = _files_url(args.host, args.remote)
    local_path = args.local or os.path.basename(args.remote.rstrip("/"))
    if not local_path:
        print("error: cannot derive local filename from remote path",
              file=sys.stderr)
        return EXIT_USAGE

    resume_offset = 0
    if args.resume and os.path.exists(local_path):
        resume_offset = os.path.getsize(local_path)

    headers = {"User-Agent": USER_AGENT, "Accept": "application/octet-stream"}
    if resume_offset > 0:
        headers["Range"] = f"bytes={resume_offset}-"

    req = urllib.request.Request(url, headers=headers, method="GET")
    try:
        resp = urllib.request.urlopen(req, timeout=REQUEST_TIMEOUT_S)
    except CONNECTION_DROPPED as exc:
        return _dropped(f"downloading {url}", exc)
    except urllib.error.HTTPError as exc:
        try:
            raw = exc.read() if exc.fp is not None else b""
        finally:
            exc.close()
        if exc.code == 416 and resume_offset > 0:
            # A Range starting at or past the end of the file is a 416 that
            # carries the file's size as Content-Range: bytes */<size>.
            cr = exc.headers.get("Content-Range", "")
            remote_size = -1
            if cr.startswith("bytes */"):
                try:
                    remote_size = int(cr[len("bytes */"):])
                except ValueError:
                    remote_size = -1
            if remote_size == resume_offset:
                if args.json:
                    json.dump({"ok": True, "path": args.remote,
                               "local": local_path, "size": resume_offset},
                              sys.stdout, separators=(",", ":"))
                    sys.stdout.write("\n")
                elif not args.quiet:
                    print(f"ok  {local_path} is already complete "
                          f"({resume_offset} bytes)")
                return EXIT_OK
            if 0 <= remote_size < resume_offset:
                # Left untouched: it may not be a copy of this file at all.
                print(f"error: {local_path} ({resume_offset} bytes) is larger "
                      f"than {args.remote} ({remote_size} bytes); "
                      f"not resuming", file=sys.stderr)
                return status_to_exit_code(exc.code)
        parsed = _parse_json(raw)
        render_error(parsed, raw, exc.code)
        return status_to_exit_code(exc.code)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    try:
        # Total size for progress: prefer Content-Range (Range responses)
        # else Content-Length.
        total = 0
        cr = resp.headers.get("Content-Range")
        if cr and "/" in cr:
            try:
                total = int(cr.rsplit("/", 1)[1])
            except ValueError:
                total = 0
        if not total:
            try:
                total = int(resp.headers.get("Content-Length", "0"))
                if resume_offset > 0:
                    total += resume_offset
            except ValueError:
                total = 0

        mode = "ab" if resume_offset > 0 and resp.status == 206 else "wb"
        # If we asked to resume but the server returned 200 (no Range
        # support / range ignored), restart from scratch.
        if mode == "ab" and resp.status != 206:
            mode = "wb"
            resume_offset = 0

        done = resume_offset
        chunk_size = 8192
        with open(local_path, mode) as out:
            while True:
                chunk = resp.read(chunk_size)
                if not chunk:
                    break
                out.write(chunk)
                done += len(chunk)
                if not args.quiet:
                    sys.stderr.write(f"\r{_format_progress(done, total)}")
                    sys.stderr.flush()
        if not args.quiet:
            # Newline after the progress line.
            sys.stderr.write("\n")
            sys.stderr.flush()
    except CONNECTION_DROPPED as exc:
        # Mid-transfer: the partial file is left in place so --resume can pick
        # it up, which is the whole reason that option exists.
        if not args.quiet:
            sys.stderr.write("\n")
            sys.stderr.flush()
        return _dropped(f"downloading {url}", exc)
    finally:
        resp.close()

    if args.json:
        json.dump({"ok": True, "path": args.remote, "local": local_path,
                   "size": done},
                  sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
    elif not args.quiet:
        print(f"ok  {args.remote} -> {local_path}  ({done} bytes)")
    return EXIT_OK


def _split_host(host: str) -> tuple[str, int]:
    """Parse host[:port] or http://host[:port]/. Default port = 80."""
    if "://" in host:
        host = host.split("://", 1)[1]
    host = host.rstrip("/")
    if ":" in host:
        h, p = host.rsplit(":", 1)
        try:
            return h, int(p)
        except ValueError:
            return host, DEFAULT_PORT
    return host, DEFAULT_PORT


def cmd_runner_run(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/run — fire-and-forget Pexec."""
    cmdline = " ".join(args.cmdline) if args.cmdline else ""
    body_json = {"path": args.remote, "cmdline": cmdline}
    body = json.dumps(body_json, separators=(",", ":")).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    url = base_url(args.host) + "/api/v1/runner/run"
    try:
        status, parsed, raw = request_json(
            "POST", url, body=body, headers=headers)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 202:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
    elif not args.quiet:
        print(f"ok  EXECUTE {args.remote} sent")
    return EXIT_OK


def cmd_runner_load(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/load — synchronous Pexec(3) load-only.

    Returns the basepage pointer on success. The program is then in
    m68k RAM, ready for `runner exec`. Use `runner status` to inspect
    the loaded state at any time.
    """
    cmdline = " ".join(args.cmdline) if args.cmdline else ""
    body_json = {"path": args.remote, "cmdline": cmdline}
    body = json.dumps(body_json, separators=(",", ":")).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    url = base_url(args.host) + "/api/v1/runner/load"
    try:
        # Synchronous on the server side (spin-waits up to 10 s); use
        # a slightly longer client timeout so we never give up before
        # the device does.
        status, parsed, raw = request_json(
            "POST", url, body=body, headers=headers, timeout=15)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
    elif not args.quiet:
        bp = parsed.get("basepage", 0) if parsed else 0
        print(f"ok  LOAD {args.remote} → basepage 0x{bp:08X}")
    return EXIT_OK


def cmd_runner_exec(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/exec — fire-and-forget Pexec(4).

    Executes the program previously loaded via `runner load`. No
    arguments — the basepage pointer is held server-side as state.
    Re-exec on the same loaded program is supported (Pexec(4) does
    not free the basepage); use `runner unload` to release the
    memory when you're done.
    """
    headers = {"Content-Type": "application/json"}
    url = base_url(args.host) + "/api/v1/runner/exec"
    try:
        status, parsed, raw = request_json(
            "POST", url, body=b"", headers=headers)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 202:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
    elif not args.quiet:
        print("ok  EXEC sent")
    return EXIT_OK


def cmd_runner_unload(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/unload — synchronous GEMDOS Mfree.

    Releases the basepage of the program previously loaded via
    `runner load`. Pairs with the Pexec(4)-based `runner exec`
    (which deliberately doesn't auto-free, so re-exec works).
    """
    headers = {"Content-Type": "application/json"}
    url = base_url(args.host) + "/api/v1/runner/unload"
    try:
        # Server spin-waits up to 5 s; client allows a bit more.
        status, parsed, raw = request_json(
            "POST", url, body=b"", headers=headers, timeout=10)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
    elif not args.quiet:
        bp = parsed.get("basepage", 0) if parsed else 0
        print(f"ok  UNLOAD basepage 0x{int(bp):08X}")
    return EXIT_OK


def _parse_number(raw: str) -> int:
    """Parse decimal, $hex or 0xhex. Raises ValueError.

    Shell gotcha: bash/zsh expand `$78000` as a variable reference, so
    `$hex` arguments must be single-quoted: `'$78000'`. The `0x78000`
    form needs no quoting.
    """
    s = raw.strip()
    if s.startswith("$"):
        return int(s[1:], 16)
    if s.startswith(("0x", "0X")):
        return int(s, 16)
    return int(s, 10)


def _parse_adv_jump_address(raw: str) -> int:
    """Parse a jump-target address from CLI input.

    Accepts: decimal (e.g. "65536"), legacy hex with `$` prefix
    (e.g. "$FA1C00"), modern hex with `0x` prefix (e.g. "0xFA1C00").
    Raises ValueError on parse failure or out-of-range / odd values.

    Shell gotcha: bash/zsh expand `$78000` as a variable reference
    (unset variable → empty string → dropped from argv entirely),
    so `$hex` arguments MUST be single-quoted on the command line:
    `'$78000'`. Use the `0x78000` form to avoid quoting altogether.
    """
    if not raw.strip():
        raise ValueError("address is empty")
    value = _parse_number(raw)
    if value < 0 or value > 0xFFFFFF:
        raise ValueError(
            f"address 0x{value:X} out of 24-bit range ($0..$FFFFFF)")
    if value & 1:
        raise ValueError(
            f"address 0x{value:X} is odd; m68k 68000 instructions "
            f"must be even-aligned")
    return value


def cmd_runner_adv_jump(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/adv/jump — VBL ISR rte to user address."""
    try:
        addr = _parse_adv_jump_address(args.address)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return EXIT_BAD_REQUEST

    body_json = {"address": f"0x{addr:X}"}
    body = json.dumps(body_json, separators=(",", ":")).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    url = base_url(args.host) + "/api/v1/runner/adv/jump"
    try:
        status, parsed, raw = request_json(
            "POST", url, body=body, headers=headers)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 202:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
    elif not args.quiet:
        print(f"ok  ADV JUMP 0x{addr:06X} sent (VBL ISR rte)")
    return EXIT_OK


def cmd_runner_adv_load(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/adv/load — stream a workstation file into m68k RAM."""
    try:
        addr = _parse_adv_jump_address(args.address)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return EXIT_BAD_REQUEST

    cap: int | None = None
    if args.size is not None:
        try:
            cap = _parse_number(args.size)
        except ValueError:
            print(f"error: cannot parse size: {args.size!r}",
                  file=sys.stderr)
            return EXIT_BAD_REQUEST
        if cap <= 0:
            print(f"error: size must be > 0", file=sys.stderr)
            return EXIT_BAD_REQUEST

    try:
        with open(args.local, "rb") as f:
            blob = f.read()
    except OSError as exc:
        print(f"error: cannot read {args.local}: {exc}", file=sys.stderr)
        return EXIT_BAD_REQUEST

    if cap is not None and cap < len(blob):
        blob = blob[:cap]

    if not blob:
        print(f"error: nothing to upload (empty file or size=0)",
              file=sys.stderr)
        return EXIT_BAD_REQUEST

    query = f"address=0x{addr:X}"
    if cap is not None:
        query += f"&size={cap}"
    path = "/api/v1/runner/adv/load?" + query
    url = base_url(args.host) + path
    headers = {"Content-Type": "application/octet-stream",
               "Accept": "application/json"}
    try:
        status, raw = _send_body(args.host, "POST", path, headers,
                                 len(blob), [blob])
    except (OSError, http.client.HTTPException) as exc:
        print(f"error: cannot reach {url}: {exc}", file=sys.stderr)
        return EXIT_NETWORK
    parsed = _parse_json(raw)

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
    elif not args.quiet:
        bytes_sent = parsed.get("bytes", len(blob))
        print(f"ok  ADV LOAD {args.local} → 0x{addr:06X} "
              f"({bytes_sent} bytes)")
    return EXIT_OK


def _print_meminfo(parsed: dict) -> None:
    """The meminfo snapshot, with the ST sysvar each field is read from."""
    print(f"membottom [$432]  : 0x{parsed.get('membottom', 0):08X}")
    print(f"memtop    [$436]  : 0x{parsed.get('memtop', 0):08X}")
    print(f"phystop   [$42E]  : 0x{parsed.get('phystop', 0):08X}")
    print(f"screenmem [$44E]  : 0x{parsed.get('screenmem', 0):08X}")
    bp = parsed.get('basepage', 0)
    if bp:
        print(f"basepage  [_run]  : 0x{bp:08X}")
    else:
        print(f"basepage  [_run]  : 0 (unset)")
    b0 = parsed.get('bank0_kb', 0)
    b1 = parsed.get('bank1_kb', 0)
    if parsed.get('decoded'):
        print(f"bank 0    [$FF8001 nibble] : {b0} KB")
        print(f"bank 1    [$FF8001 nibble] : {b1} KB")
        print(f"total RAM         : {b0 + b1} KB")
    else:
        print("banks     [$FF8001 nibble] : not known (none on a TT and a Falcon)")
        print(f"ST RAM            : {parsed.get('phystop', 0) >> 10} KB, up to phystop")


def cmd_runner_adv_meminfo(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/adv/meminfo — meminfo from inside the VBL ISR."""
    url = base_url(args.host) + "/api/v1/runner/adv/meminfo"
    try:
        status, parsed, raw = request_json("POST", url, body=b"")
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK
    if args.quiet:
        return EXIT_OK

    _print_meminfo(parsed)
    return EXIT_OK


def cmd_runner_adv_status(args: argparse.Namespace) -> int:
    """GET /api/v1/runner/adv — Advanced Runner VBL hook state."""
    url = base_url(args.host) + "/api/v1/runner/adv"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK
    if args.quiet:
        return EXIT_OK

    active = parsed.get("active", False)
    installed = parsed.get("installed", False)
    hook_vec = parsed.get("hook_vector", "unknown")
    print(f"runner active : {'yes' if active else 'no'}")
    if installed:
        if hook_vec == "vbl":
            print(f"hook vector   : installed (vbl @ $70)")
        elif hook_vec == "etv_timer":
            print(f"hook vector   : installed (etv_timer @ $400)")
        else:
            print(f"hook vector   : installed ({hook_vec})")
    else:
        print(f"hook vector   : not installed")
    return EXIT_OK


def cmd_debug_tail(args: argparse.Namespace) -> int:
    """GET /api/v1/debug/log — stream debug bytes until interrupted.

    Connects to the chunked-transfer-encoding endpoint and writes
    raw response bytes to stdout (the m68k's debug bytes show up
    on the workstation as if they came off a serial port). The
    connection stays open until the user kills it with Ctrl-C, the
    server closes (e.g., device reboot), or the network drops.
    """
    url = base_url(args.host) + "/api/v1/debug/log"
    req = urllib.request.Request(
        url, method="GET",
        headers={"User-Agent": USER_AGENT, "Accept": "application/octet-stream"})
    try:
        # No timeout — we deliberately want to block forever.
        resp = urllib.request.urlopen(req, timeout=None)
    except CONNECTION_DROPPED as exc:
        return _dropped(f"tailing {url}", exc)
    except urllib.error.HTTPError as exc:
        # Non-200 from the server — render the error envelope if any.
        try:
            raw = exc.read() if exc.fp is not None else b""
        finally:
            exc.close()
        parsed = _parse_json(raw)
        render_error(parsed, raw, exc.code)
        return status_to_exit_code(exc.code)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    try:
        # read1 returns whatever has arrived (up to N bytes) so the bytes
        # appear on the workstation as soon as the device sends them.
        # read(N) on a chunked body waits until N bytes have arrived, so
        # the tail end of a program's output would never be shown.
        out = sys.stdout.buffer
        while True:
            chunk = resp.read1(256)
            if not chunk:
                break  # server closed
            out.write(chunk)
            out.flush()
    except KeyboardInterrupt:
        return EXIT_OK
    except CONNECTION_DROPPED as exc:
        # A tail is long-lived by design, so the device rebooting under it is
        # the expected way for this to end, not an anomaly.
        return _dropped(f"tailing {url}", exc)
    finally:
        resp.close()
    return EXIT_OK


def cmd_debug_status(args: argparse.Namespace) -> int:
    """GET /api/v1/debug — fast-debug-traces diagnostics."""
    url = base_url(args.host) + "/api/v1/debug"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK
    if args.quiet:
        return EXIT_OK

    fw = parsed.get("firmware_mode", False)
    used = parsed.get("ring_used", 0)
    cap = parsed.get("ring_capacity", 0)
    dropped = parsed.get("bytes_dropped", 0)
    usbcdc_attached = parsed.get("usbcdc_attached", False)
    usbcdc_dropped = parsed.get("usbcdc_dropped", 0)
    print(f"firmware_mode  : {'yes' if fw else 'no'}")
    print(f"ring           : {used} / {cap} bytes")
    print(f"bytes_dropped  : {dropped}")
    print(f"usbcdc_attached: {'yes' if usbcdc_attached else 'no'}")
    print(f"usbcdc_dropped : {usbcdc_dropped}")
    return EXIT_OK


def cmd_rom4_info(args: argparse.Namespace) -> int:
    """GET /api/v1/rom4 — where the rom4 area is and how to find it."""
    url = base_url(args.host) + "/api/v1/rom4"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK
    if args.quiet:
        return EXIT_OK

    magic = parsed.get("magic", 0)
    text = magic.to_bytes(4, "big").decode("ascii", errors="replace")
    print(f"address: ${parsed.get('address', 0):06X}")
    print(f"size   : {parsed.get('size', 0)} bytes")
    print(f"magic  : ${magic:08X} ('{text}')")
    return EXIT_OK


def cmd_rom4_read(args: argparse.Namespace) -> int:
    """GET /api/v1/rom4/data — the whole area as a hex dump or to a file."""
    url = base_url(args.host) + "/api/v1/rom4/data"
    try:
        status, parsed, raw = request_json(
            "GET", url, headers={"Accept": "application/octet-stream"})
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200:
        return _reply_error(parsed, raw, status)

    if args.output:
        try:
            with open(args.output, "wb") as out:
                out.write(raw)
        except OSError as exc:
            print(f"error: cannot write {args.output}: {exc}",
                  file=sys.stderr)
            return EXIT_GENERIC
        if args.json:
            json.dump({"ok": True, "local": args.output, "size": len(raw)},
                      sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
        elif not args.quiet:
            print(f"ok  rom4 -> {args.output}  ({len(raw)} bytes)")
        return EXIT_OK

    if args.json:
        json.dump({"ok": True, "size": len(raw), "hex": raw.hex()},
                  sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK
    if args.quiet:
        return EXIT_OK
    for off in range(0, len(raw), 16):
        row = raw[off:off + 16]
        text = "".join(chr(b) if 32 <= b < 127 else "." for b in row)
        print(f"{off:04X}  {row.hex(' ').upper():<47}  {text}")
    return EXIT_OK


def cmd_rom4_write(args: argparse.Namespace) -> int:
    """PUT /api/v1/rom4?offset=N — write bytes into the area."""
    try:
        offset = _parse_number(args.offset)
    except ValueError:
        print(f"error: cannot parse offset: {args.offset!r}", file=sys.stderr)
        return EXIT_USAGE

    if args.file is not None:
        if args.hex:
            print("error: give HEX bytes or -f FILE, not both",
                  file=sys.stderr)
            return EXIT_USAGE
        try:
            with open(args.file, "rb") as f:
                data = f.read()
        except OSError as exc:
            print(f"error: cannot read {args.file}: {exc}", file=sys.stderr)
            return EXIT_BAD_REQUEST
    else:
        if not args.hex:
            print("error: give HEX bytes or -f FILE", file=sys.stderr)
            return EXIT_USAGE
        try:
            data = bytes.fromhex(" ".join(args.hex))
        except ValueError:
            print("error: HEX must be pairs of hex digits, e.g. 01 02 0A0B",
                  file=sys.stderr)
            return EXIT_USAGE

    url = base_url(args.host) + f"/api/v1/rom4?offset={offset}"
    headers = {"Content-Type": "application/octet-stream"}
    try:
        status, parsed, raw = request_json(
            "PUT", url, body=data, headers=headers)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
    elif not args.quiet:
        print(f"ok  {len(data)} bytes at offset {offset} (${offset:03X})")
    return EXIT_OK


def cmd_runner_meminfo(args: argparse.Namespace) -> int:
    """GET /api/v1/runner/meminfo — synchronous system memory snapshot."""
    url = base_url(args.host) + "/api/v1/runner/meminfo"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK
    if args.quiet:
        return EXIT_OK

    _print_meminfo(parsed)
    return EXIT_OK


def cmd_runner_res(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/res — fire-and-forget XBIOS Setscreen."""
    body_json = {"rez": args.rez}
    body = json.dumps(body_json, separators=(",", ":")).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    url = base_url(args.host) + "/api/v1/runner/res"
    try:
        status, parsed, raw = request_json(
            "POST", url, body=body, headers=headers)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 202:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
    elif not args.quiet:
        print(f"ok  RES {args.rez} sent")
    return EXIT_OK


def cmd_runner_cd(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/cd — fire-and-forget GEMDOS Dsetpath."""
    body_json = {"path": args.remote}
    body = json.dumps(body_json, separators=(",", ":")).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    url = base_url(args.host) + "/api/v1/runner/cd"
    try:
        status, parsed, raw = request_json(
            "POST", url, body=body, headers=headers)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 202:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
    elif not args.quiet:
        print(f"ok  CD {args.remote} sent")
    return EXIT_OK


def cmd_runner_reset(args: argparse.Namespace) -> int:
    """POST /api/v1/runner/reset — fire-and-forget cold reset."""
    url = base_url(args.host) + "/api/v1/runner/reset"
    try:
        status, parsed, raw = request_json("POST", url, body=b"")
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 202:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
    elif not args.quiet:
        print("ok  RESET sent")
    return EXIT_OK


def cmd_runner_status(args: argparse.Namespace) -> int:
    """GET /api/v1/runner — Runner state."""
    url = base_url(args.host) + "/api/v1/runner"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK
    if args.quiet:
        return EXIT_OK

    active = parsed.get("active", False)
    if not active:
        print("Runner is not active. Boot via [U], or [G] with the GEMDRIVE "
              "Runner on.")
        return EXIT_OK

    busy = parsed.get("busy", False)
    cwd = parsed.get("cwd", "") or "(unset)"
    last_cmd = parsed.get("last_command")
    last_path = parsed.get("last_path")
    last_exit = parsed.get("last_exit_code")
    last_cd_errno = parsed.get("last_cd_errno")
    print(f"active   : true")
    if parsed.get("tsr", False):
        accessory = "loaded" if parsed.get("accessory", False) else "not loaded yet"
        print(f"mode     : GEMDRIVE Runner (DEVOPS.ACC {accessory})")
    print(f"busy     : {'yes' if busy else 'no'}")
    print(f"cwd      : {cwd}")
    last_res_errno = parsed.get("last_res_errno")
    if last_cmd is None:
        print(f"last     : (no command run yet)")
    elif last_cmd == "CD":
        target = last_path if last_path is not None else "?"
        print(f"last     : CD {target} (errno={last_cd_errno})")
    elif last_cmd == "RES":
        print(f"last     : RES (errno={last_res_errno})")
    elif last_path is None:
        print(f"last     : {last_cmd} (exit={last_exit})")
    else:
        print(f"last     : {last_cmd} {last_path} (exit={last_exit})")

    # Pexec load+exec split state. Print only
    # when there's a basepage pending or a load error to report,
    # so a fresh-boot status stays uncluttered.
    loaded_basepage = parsed.get("loaded_basepage")
    last_load_errno = parsed.get("last_load_errno")
    if loaded_basepage is not None:
        print(f"loaded   : basepage 0x{int(loaded_basepage):08X}")
    elif last_load_errno is not None:
        print(f"loaded   : (last load failed, GEMDOS errno {last_load_errno})")
    return EXIT_OK


def _reply_after_send_error(conn: http.client.HTTPConnection,
                            exc: OSError) -> tuple[int, bytes]:
    """Read the reply the server sent before it stopped taking the body.

    The device answers an upload it refuses (409 exists, 503 busy, 404
    parent, 400, 413) as soon as it has the headers and closes without
    reading the body, so the next send fails with a broken pipe or a reset
    while the reply is already in the receive buffer. If there is no reply,
    or it claims success, the send error stands.
    """
    try:
        resp = conn.getresponse()
        try:
            raw = resp.read()
        finally:
            resp.close()
    except (OSError, http.client.HTTPException):
        raise exc from None
    if 200 <= resp.status < 300:
        raise exc
    return resp.status, raw


def _send_body(host_arg: str, method: str, path: str,
               headers: dict[str, str], size: int, chunks,
               on_sent=None) -> tuple[int, bytes]:
    """Stream a request body chunk by chunk and return (status, raw).

    http.client rather than urllib: urllib turns a failed send into a
    URLError and drops the reply the server already sent. Raises OSError or
    http.client.HTTPException when there is no reply to report.
    """
    host, port = _split_host(host_arg)
    conn = http.client.HTTPConnection(host, port, timeout=REQUEST_TIMEOUT_S)
    try:
        conn.putrequest(method, path, skip_host=True,
                        skip_accept_encoding=True)
        conn.putheader("Host", f"{host}:{port}")
        conn.putheader("User-Agent", USER_AGENT)
        for name, value in headers.items():
            conn.putheader(name, value)
        conn.putheader("Content-Length", str(size))
        conn.endheaders()

        for chunk in chunks:
            try:
                conn.send(chunk)
            except OSError as exc:
                return _reply_after_send_error(conn, exc)
            if on_sent is not None:
                on_sent(len(chunk))

        resp = conn.getresponse()
        try:
            return resp.status, resp.read()
        finally:
            resp.close()
    finally:
        conn.close()


def cmd_put(args: argparse.Namespace) -> int:
    """PUT /api/v1/gemdrive/files/<remote>?overwrite=0|1 — stream LOCAL up.

    Uses http.client.HTTPConnection so we can interleave a progress
    counter with each chunk send (urllib.request would buffer up the
    whole body before reading the response).
    """
    local = args.local
    if not os.path.isfile(local):
        print(f"error: local file not found: {local}", file=sys.stderr)
        return EXIT_USAGE
    remote = args.remote or os.path.basename(local)
    if not remote:
        print("error: cannot derive remote filename from local path",
              file=sys.stderr)
        return EXIT_USAGE

    size = os.path.getsize(local)
    encoded = urllib.parse.quote(remote.lstrip("/"), safe="/")
    path = "/api/v1/gemdrive/files/" + encoded
    if args.force:
        path += "?overwrite=1"

    host, port = _split_host(args.host)
    sent = 0

    def chunks():
        with open(local, "rb") as f:
            while True:
                chunk = f.read(8192)
                if not chunk:
                    return
                yield chunk

    def on_sent(n: int) -> None:
        nonlocal sent
        sent += n
        if not args.quiet:
            sys.stderr.write(f"\r{_format_progress(sent, size)}")
            sys.stderr.flush()

    try:
        status, raw = _send_body(
            args.host, "PUT", path,
            {"Content-Type": "application/octet-stream"}, size, chunks(),
            on_sent)
    except (OSError, http.client.HTTPException) as exc:
        if sent and not args.quiet:
            sys.stderr.write("\n")
        print(f"error: cannot reach {host}:{port}: {exc}", file=sys.stderr)
        return EXIT_NETWORK
    if not args.quiet:
        sys.stderr.write("\n")
        sys.stderr.flush()

    parsed = _parse_json(raw)

    success = (200 <= status < 300)
    if not success:
        return _reply_error(parsed, raw, status)

    if args.json:
        if parsed is not None:
            json.dump(parsed, sys.stdout, separators=(",", ":"))
            sys.stdout.write("\n")
    elif not args.quiet:
        target = parsed.get("path") if parsed else remote
        print(f"ok  {local} -> {target}  ({sent} bytes)")
    return EXIT_OK


def cmd_ls(args: argparse.Namespace) -> int:
    """GET /api/v1/gemdrive/files?path=PATH → print entries."""
    path = args.path or "/"
    encoded = urllib.parse.quote(path, safe="/")
    url = base_url(args.host) + f"/api/v1/gemdrive/files?path={encoded}"
    try:
        status, parsed, raw = request_json("GET", url)
    except urllib.error.URLError as exc:
        print(f"error: cannot reach {url}: {exc.reason}", file=sys.stderr)
        return EXIT_NETWORK

    if status != 200 or parsed is None or parsed.get("ok") is not True:
        return _reply_error(parsed, raw, status)

    if args.json:
        json.dump(parsed, sys.stdout, separators=(",", ":"))
        sys.stdout.write("\n")
        return EXIT_OK

    if args.quiet:
        return EXIT_OK

    entries = parsed.get("entries") or []
    # Column widths: name padded so dirs and sizes align.
    name_width = max((len(e.get("name", "")) for e in entries), default=4)
    name_width = max(name_width, 4)
    print(f"{'name'.ljust(name_width)}  {'size':>10}  type  mtime")
    for entry in entries:
        name = entry.get("name", "")
        size = entry.get("size", 0)
        is_dir = entry.get("is_dir", False)
        mtime = entry.get("mtime") or "-"
        kind = "dir" if is_dir else "file"
        print(f"{name.ljust(name_width)}  {size:>10}  {kind:<4}  {mtime}")
    if parsed.get("truncated"):
        print(f"({len(entries)} entries shown — listing truncated)")
    return EXIT_OK


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="sidecart",
        description="CLI for the md-devops Remote HTTP Management API.",
    )
    p.add_argument(
        "--host",
        default=None,
        help="Server host[:port] (default: $SIDECART_HOST or "
             f"{DEFAULT_HOST}).",
    )
    p.add_argument(
        "--json",
        action="store_true",
        help="Emit raw JSON instead of human-readable output.",
    )
    p.add_argument(
        "-q",
        "--quiet",
        action="store_true",
        help="Suppress normal output (errors still go to stderr).",
    )

    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("ping", help="Health check; show version and uptime.")
    sub.add_parser(
        "health",
        help="Device health: heap, stack, last reset reason, drops.")
    sub.add_parser(
        "machine",
        help="The Atari the cartridge is in: machine, TOS version, RAM.")

    # File/folder management verbs grouped under
    # `gemdrive` so they nest at the same depth as `runner` and
    # `debug` instead of polluting the top level. The HTTP API
    # (/api/v1/gemdrive/files/*, /api/v1/gemdrive/folders/*, /api/v1/gemdrive/volume) is
    # unchanged — purely a CLI-surface reorganization.
    gd = sub.add_parser(
        "gemdrive",
        help="Manage files / folders on the GEMDRIVE-emulated drive.")
    gd_sub = gd.add_subparsers(dest="gemdrive_cmd", required=True)
    gd_sub.add_parser("volume", help="Show SD card total / free space.")
    ls = gd_sub.add_parser("ls", help="List a folder on the SD card.")
    ls.add_argument("path", nargs="?", default="/",
                    help="Folder path (default: /).")
    mkdir = gd_sub.add_parser("mkdir", help="Create a folder.")
    mkdir.add_argument("remote", help="Folder path on the SD card.")
    rmdir = gd_sub.add_parser("rmdir", help="Delete an empty folder.")
    rmdir.add_argument("remote", help="Folder path on the SD card.")
    mvdir = gd_sub.add_parser("mvdir", help="Rename or move a folder.")
    mvdir.add_argument("from_", metavar="FROM",
                       help="Source folder path.")
    mvdir.add_argument("to", help="Destination folder path.")
    rm = gd_sub.add_parser("rm", help="Delete a file.")
    rm.add_argument("remote", help="File path on the SD card.")
    mv = gd_sub.add_parser("mv", help="Rename or move a file.")
    mv.add_argument("from_", metavar="FROM", help="Source file path.")
    mv.add_argument("to", help="Destination file path.")
    get = gd_sub.add_parser("get", help="Download a file.")
    get.add_argument("remote", help="File path on the SD card.")
    get.add_argument("local", nargs="?", default=None,
                     help="Local destination (default: basename of REMOTE).")
    get.add_argument("-r", "--resume", action="store_true",
                     help="Resume partial download via Range:.")
    put = gd_sub.add_parser("put", help="Upload a file.")
    put.add_argument("local", help="Local file to upload.")
    put.add_argument("remote", nargs="?", default=None,
                     help="Remote destination (default: basename of LOCAL).")
    put.add_argument("-f", "--force", action="store_true",
                     help="Overwrite if the remote file exists.")

    runner = sub.add_parser("runner", help="Runner mode.")
    runner_sub = runner.add_subparsers(dest="runner_cmd", required=True)
    runner_sub.add_parser("status", help="Show Runner state and last completion.")
    runner_sub.add_parser("reset", help="Cold-reset the Atari ST.")
    cd_p = runner_sub.add_parser(
        "cd", help="GEMDOS Dsetpath — change the Runner's cwd.")
    cd_p.add_argument(
        "remote", help="Directory (relative to GEMDRIVE_FOLDER).")
    res_p = runner_sub.add_parser(
        "res", help="XBIOS Setscreen — change ST screen rez (colour only).")
    res_p.add_argument(
        "rez", choices=["low", "med"],
        help="Target rez. Ignored on monochrome monitors.")
    runner_sub.add_parser(
        "meminfo",
        help="System memory snapshot from the live ST (synchronous).")
    adv_p = runner_sub.add_parser(
        "adv", help="Advanced Runner — VBL hook diagnostics.")
    adv_sub = adv_p.add_subparsers(dest="adv_cmd", required=True)
    adv_sub.add_parser(
        "status",
        help="Show whether the Advanced Runner VBL hook is installed "
             "and which vector ($70 or $400) it landed on.")
    adv_sub.add_parser(
        "meminfo",
        help="System memory snapshot — same fields as `runner meminfo` "
             "but read from inside the VBL ISR, so it works against "
             "wedged programs the foreground meminfo can't reach.")
    jump_p = adv_sub.add_parser(
        "jump",
        help="Patch the VBL ISR's saved PC so the rte resumes at the "
             "given address. Fire-and-forget. Requires the VBL hook "
             "(\\$70). Address: decimal, $hex, or 0xhex; 24-bit; even. "
             "Shell gotcha: single-quote `$hex` ('$FA1C00') or your "
             "shell will expand it as a variable; or use 0xhex.")
    jump_p.add_argument(
        "address",
        help="Target address: decimal, $hex (legacy — single-quote "
             "in the shell: '$FA1C00'), or 0xhex (no quoting needed).")
    load_p = adv_sub.add_parser(
        "load",
        help="Stream a workstation file into m68k RAM through the VBL "
             "ISR. Synchronous — chunked through APP_FREE 8 KB at a "
             "time. Requires the VBL hook ($70). Target must be even, "
             "fit inside RAM (above 0x800, below phystop). Shell "
             "gotcha: single-quote `$hex` ('$78000') or your shell "
             "will expand it as a variable; or use 0xhex.")
    load_p.add_argument(
        "local",
        help="Workstation file to upload (raw bytes, no envelope).")
    load_p.add_argument(
        "address",
        help="Target start address: decimal, $hex (legacy — single-"
             "quote in the shell: '$78000'), or 0xhex. Even; 24-bit; "
             ">= 0x800.")
    load_p.add_argument(
        "size", nargs="?", default=None,
        help="Optional cap on bytes to upload (decimal, $hex, or "
             "0xhex; same shell-quoting rule as `address`). If smaller "
             "than the file, the trailing bytes are dropped "
             "(cap-and-truncate).")
    run_p = runner_sub.add_parser(
        "run", help="Run a .TOS / .PRG on the Atari ST.")
    run_p.add_argument("remote", help="Path to the program (relative to GEMDRIVE_FOLDER).")
    run_p.add_argument("cmdline", nargs=argparse.REMAINDER,
                       help="Command-line arguments (joined with spaces, ≤127 chars). "
                            "Everything after REMOTE is captured verbatim, including "
                            "leading dashes — no need for --.")
    load_p = runner_sub.add_parser(
        "load",
        help="Load a .TOS / .PRG into m68k RAM (Pexec mode 3) "
             "without executing it. Pair with `runner exec`.")
    load_p.add_argument("remote", help="Path to the program (relative to GEMDRIVE_FOLDER).")
    load_p.add_argument("cmdline", nargs=argparse.REMAINDER,
                        help="Command-line arguments stored in the basepage at load "
                             "time. Same quoting rule as `runner run`.")
    runner_sub.add_parser(
        "exec",
        help="Execute the program previously loaded via `runner load` "
             "(Pexec mode 4). No arguments — the basepage is held "
             "server-side as state. Re-exec is supported; use "
             "`runner unload` to free the memory.")
    runner_sub.add_parser(
        "unload",
        help="Free the basepage previously loaded via `runner load` "
             "(GEMDOS Mfree). Pairs with `runner exec` to give "
             "Pexec(0)-equivalent lifecycle without the auto-free.")

    debug = sub.add_parser(
        "debug",
        help="Fast-debug-traces diagnostics + transports.")
    debug_sub = debug.add_subparsers(dest="debug_cmd", required=True)
    debug_sub.add_parser(
        "status",
        help="Show whether firmware mode has committed and the "
             "current debug-byte ring occupancy / drop count.")
    debug_sub.add_parser(
        "tail",
        help="Stream debug bytes as the device emits them. "
             "Like `tail -f` for the m68k debug output. Runs "
             "until Ctrl-C, server close, or network drop.")

    rom4 = sub.add_parser(
        "rom4",
        help="The rom4 area: 1 KB of the cartridge window that ST "
             "programs read and the workstation writes.")
    rom4_sub = rom4.add_subparsers(dest="rom4_cmd", required=True)
    rom4_sub.add_parser(
        "info", help="Show the area's ST address, size and magic.")
    rom4_read = rom4_sub.add_parser(
        "read", help="Hex-dump the whole area, or save it raw with -o.")
    rom4_read.add_argument("-o", "--output", default=None,
                           help="Write the raw 1024 bytes to this file.")
    rom4_write = rom4_sub.add_parser(
        "write",
        help="Write bytes at an offset into the area. Offset: decimal, "
             "0xhex, or $hex (single-quote it in the shell).")
    rom4_write.add_argument("offset", help="Offset into the area (0-1023).")
    rom4_write.add_argument("hex", nargs="*",
                            help="Bytes as hex, e.g. 01 02 03 or 010203.")
    rom4_write.add_argument("-f", "--file", default=None,
                            help="Write this file's bytes instead.")
    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    args.host = resolve_host(args.host)

    handlers = {
        "ping": cmd_ping,
        "health": cmd_health,
        "machine": cmd_machine,
    }
    if args.cmd == "gemdrive":
        # File/folder verbs grouped under
        # `gemdrive` so the CLI's nesting depth matches the
        # other subcommand families (runner, debug). HTTP API
        # endpoints are unchanged.
        gd_handlers = {
            "volume": cmd_volume,
            "ls": cmd_ls,
            "mkdir": cmd_mkdir,
            "rmdir": cmd_rmdir,
            "mvdir": cmd_mvdir,
            "rm": cmd_rm,
            "mv": cmd_mv,
            "get": cmd_get,
            "put": cmd_put,
        }
        handler = gd_handlers.get(args.gemdrive_cmd)
        if handler is None:
            parser.error(f"unknown gemdrive subcommand: {args.gemdrive_cmd}")
            return EXIT_USAGE
        return handler(args)
    if args.cmd == "runner":
        runner_handlers = {
            "status": cmd_runner_status,
            "reset": cmd_runner_reset,
            "run": cmd_runner_run,
            "load": cmd_runner_load,
            "exec": cmd_runner_exec,
            "unload": cmd_runner_unload,
            "cd": cmd_runner_cd,
            "res": cmd_runner_res,
            "meminfo": cmd_runner_meminfo,
        }
        if args.runner_cmd == "adv":
            adv_handlers = {
                "status": cmd_runner_adv_status,
                "meminfo": cmd_runner_adv_meminfo,
                "jump": cmd_runner_adv_jump,
                "load": cmd_runner_adv_load,
            }
            handler = adv_handlers.get(args.adv_cmd)
            if handler is None:
                parser.error(f"unknown runner adv subcommand: {args.adv_cmd}")
                return EXIT_USAGE
            return handler(args)
        handler = runner_handlers.get(args.runner_cmd)
        if handler is None:
            parser.error(f"unknown runner subcommand: {args.runner_cmd}")
            return EXIT_USAGE
        return handler(args)
    if args.cmd == "debug":
        debug_handlers = {
            "status": cmd_debug_status,
            "tail": cmd_debug_tail,
        }
        handler = debug_handlers.get(args.debug_cmd)
        if handler is None:
            parser.error(f"unknown debug subcommand: {args.debug_cmd}")
            return EXIT_USAGE
        return handler(args)
    if args.cmd == "rom4":
        rom4_handlers = {
            "info": cmd_rom4_info,
            "read": cmd_rom4_read,
            "write": cmd_rom4_write,
        }
        handler = rom4_handlers.get(args.rom4_cmd)
        if handler is None:
            parser.error(f"unknown rom4 subcommand: {args.rom4_cmd}")
            return EXIT_USAGE
        return handler(args)
    handler = handlers.get(args.cmd)
    if handler is None:
        parser.error(f"unknown subcommand: {args.cmd}")
        return EXIT_USAGE
    return handler(args)


if __name__ == "__main__":
    sys.exit(main())
