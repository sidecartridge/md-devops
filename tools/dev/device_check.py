#!/usr/bin/env python3
"""Run ST test programs on the device and let them judge themselves.

The device's own HTTP API runs each program through the Runner, and the result
comes from what the device reports, never from someone watching the ST:

  - each program's exit code (the test programs exit with their number of
    failed checks), from the Runner's status;
  - its report file (<STEM>.LOG), fetched from the card: its "N failed" line
    and FAIL lines;
  - the health report before and after each program: a reboot, a crash or an
    overrun of the ROM3 command ring fails the step;
  - the debug channel, recorded for the record (debug.txt).

With the Debug Probe it also reads which machine the cartridge is in (the
_MCH cookie the ST publishes in shared variable 0); without it, give
--machine. Everything is written to tools/dev/logs/device/<time>-<machine>/
(report.json, the program reports, debug.txt), and the exit code is the number
of failed steps. A step that was not run is reported as skipped, never as a
pass.

Before: the device on the network, the ST on, the Runner started ([U], or [G]
with the GEMDRIVE Runner, once DEVOPS.ACC has reported in).

Usage:
  tools/dev/device_check.py --run target/atarist/test/gemdos-io/dist/GDTEST.TOS
  tools/dev/device_check.py --host 192.168.1.50 --rounds 3 \\
      --run target/atarist/test/gemdos-io/dist/GDTEST.TOS \\
      --run target/atarist/test/loader/dist/LOADTEST.TOS
  tools/dev/device_check.py --run target/atarist/test/io-stress/dist/IOSTRESS.TOS \\
      --during "runner adv meminfo"
  tools/dev/device_check.py --host 127.0.0.1:8080 --no-swd --machine emumd ...
                                                  (an EmuMD session: emu_check.py --keep)

This tool is this app's own (it uses the app's HTTP API), like smoke.py and
emu_check.py: it is not one of the portable probe tools.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import subprocess
import sys
import threading
import time
from pathlib import Path

DEV = Path(__file__).resolve().parent
ROOT = DEV.parent.parent
sys.path.insert(0, str(DEV))
import st_programs  # noqa: E402

SIDECART = [sys.executable, str(ROOT / "cli" / "sidecart.py")]
# The _MCH cookie's high word (TOS 1.0x has no cookie jar: 0, an ST).
MACHINES = {0: "st", 1: "ste", 2: "tt", 3: "falcon"}


def probe_machine() -> str | None:
    """Which machine the cartridge is in, from shared variable 0 over SWD."""
    try:
        out = subprocess.run([sys.executable, str(DEV / "swd.py"), "shared"],
                             capture_output=True, text=True, timeout=60).stdout
    except (OSError, subprocess.TimeoutExpired):
        return None
    match = re.search(r"\[\s*0\][^\n]*?0x([0-9a-f]{8})", out)
    if not match:
        return None
    mch = int(match.group(1), 16)
    name = MACHINES.get(mch >> 16, f"mch-{mch:08x}")
    if mch == 0x00010010:
        name = "megaste"
    return name


class Check:
    def __init__(self, args):
        self.args = args
        self.api = st_programs.Api(args.host, timeout=args.http_timeout)
        self.steps = []  # {"name", "result": pass|fail|skipped, "detail", ...}

    def step(self, name: str, result: str, detail: str = "", **extra):
        self.steps.append({"name": name, "result": result, "detail": detail, **extra})
        print(f"  {result.upper():7} {name}  {detail}", flush=True)
        return result == "pass"

    def programs(self):
        out = []
        for arg in self.args.run or []:
            path, _, code = arg.partition("@")
            out.append((Path(path), int(code) if code else 0))
        return out

    def during(self):
        """--during: a sidecart command, over and over, while a program runs.
        Its answers are counted, not judged: the program's exit code is."""
        if not self.args.during:
            return None, None, None
        stop, argv, calls = threading.Event(), shlex.split(self.args.during), [0, 0]

        def loop():
            while not stop.is_set():
                out = subprocess.run(SIDECART + ["--host", self.args.host] + argv,
                                     capture_output=True, text=True, timeout=60)
                calls[0] += 1
                calls[1] += out.returncode == 0

        thread = threading.Thread(target=loop, daemon=True)
        thread.start()
        return stop, thread, calls

    def run(self) -> int:
        try:
            ping = self.api.get("/api/v1/ping")
            health = self.api.get("/api/v1/system/health")
        except (OSError, RuntimeError) as err:
            print(f"the device does not answer at {self.args.host}: {err}")
            return 1
        machine = self.args.machine or (None if self.args.no_swd else probe_machine())
        self.machine = machine or "unknown"
        self.build = health.get("build")
        self.work = DEV / "logs" / "device" / f"{time.strftime('%Y%m%d-%H%M%S')}-{self.machine}"
        self.work.mkdir(parents=True)
        print(f"device {self.args.host}: {ping.get('version')} build {self.build}"
              f" ({'debug' if health.get('debug') else 'release'}), machine {self.machine}"
              f"{'' if machine else ' (give --machine, or connect the probe)'}")
        print(f"report: {self.work.relative_to(ROOT)}")

        runner = self.api.get("/api/v1/runner")
        if not runner.get("active"):
            self.step("runner", "fail", "the Runner is not active: start [U], or [G] "
                      "with the GEMDRIVE Runner")
        else:
            mode = "[G], DEVOPS.ACC" if runner.get("tsr") else "[U]"
            self.step("runner", "pass", mode)
            self.run_programs(health)
        return self.finish()

    def run_programs(self, health):
        capture = st_programs.DebugCapture(self.api, self.work / "debug.txt").start()
        try:
            for prog, _ in self.programs():
                status = self.api.put_file(prog.name, prog.read_bytes())
                if not self.step(f"upload {prog.name}", "pass" if status in (200, 201) else "fail",
                                 f"{prog.stat().st_size} bytes, HTTP {status}"):
                    return
            for rnd in range(1, self.args.rounds + 1):
                for prog, expect in self.programs():
                    health = self.run_one(prog, expect, rnd, health)
                    if health is None:
                        return
        finally:
            time.sleep(1)
            capture.stop()

    def run_one(self, prog: Path, expect: int, rnd: int, health_before: dict):
        name = f"run {prog.name}" + (f" #{rnd}" if self.args.rounds > 1 else "")
        stop, thread, calls = self.during()
        result = st_programs.run_program(self.api, prog.name, self.args.run_timeout)
        if stop:
            stop.set()
            thread.join(timeout=70)
        extra = {"exit_code": result["exit_code"], "seconds": result["seconds"]}
        if calls:
            extra["during"] = {"command": self.args.during, "calls": calls[0], "ok": calls[1]}
        problems = []
        if result["ok"] and result["exit_code"] != expect:
            problems.append(f"exit code {result['exit_code']}, expected {expect}")
        report = self.api.get_file(prog.stem.upper() + ".LOG") if result["ok"] else None
        if report is not None:
            text = report.decode(errors="replace")
            (self.work / f"{prog.stem.upper()}-{rnd}.LOG").write_text(text)
            failed, fails = st_programs.log_report(text)
            extra["report"] = {"failed": failed, "fail_lines": fails}
            if expect == 0 and (fails or failed):
                problems.append(f"its report: {failed} failed; " + "; ".join(fails[:3]))
        try:
            health_after = self.api.get("/api/v1/system/health")
            problems += st_programs.health_problems(health_before, health_after)
        except (OSError, RuntimeError) as err:
            health_after = None
            problems.append(f"no health report after it: {err}")
        if not result["ok"]:
            problems.insert(0, result["detail"])
        detail = "; ".join(problems) or f"exit {result['exit_code']} in {result['seconds']} s"
        if calls:
            detail += f" (during: {calls[0]} calls, {calls[1]} ok)"
        self.step(name, "fail" if problems else "pass", detail, **extra)
        if not result["ok"] or health_after is None:
            return None  # the Runner or the device is gone: nothing after it means anything
        return health_after

    def finish(self) -> int:
        for prog, _ in self.programs():
            if not any(s["name"].startswith(f"run {prog.name}") for s in self.steps):
                self.step(f"run {prog.name}", "skipped", "not reached")
        failed = sum(s["result"] == "fail" for s in self.steps)
        skipped = sum(s["result"] == "skipped" for s in self.steps)
        report = {"host": self.args.host, "machine": self.machine, "build": self.build,
                  "time": time.strftime("%Y-%m-%d %H:%M:%S"), "steps": self.steps,
                  "failed": failed, "skipped": skipped}
        (self.work / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        verdict = "PASS" if failed == 0 and skipped == 0 else "FAIL" if failed else "INCOMPLETE"
        print(f"\n{verdict}  {self.machine}: {len(self.steps)} steps, {failed} failed, "
              f"{skipped} skipped  ({self.work.relative_to(ROOT)})")
        return failed + skipped


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--host", default=os.environ.get("SIDECART_HOST", "sidecart.local"),
                    help="the device, host[:port] (default: $SIDECART_HOST or sidecart.local)")
    ap.add_argument("--run", action="append", metavar="PROG",
                    help="a .TOS/.PRG to upload and run through the Runner, PROG@N to "
                    "expect exit code N (repeatable)")
    ap.add_argument("--rounds", type=int, default=1,
                    help="run the --run programs this many times in a row (default 1)")
    ap.add_argument("--run-timeout", type=float, default=300, metavar="SECONDS",
                    help="how long each program may take (default 300)")
    ap.add_argument("--during", metavar="COMMAND",
                    help='a sidecart command to repeat while each program runs, '
                    'e.g. "runner adv meminfo"')
    ap.add_argument("--machine", help="name the machine (default: read over the probe)")
    ap.add_argument("--no-swd", action="store_true", help="do not use the Debug Probe")
    ap.add_argument("--http-timeout", type=float, default=10, metavar="SECONDS")
    args = ap.parse_args()
    if not args.run:
        ap.error("give at least one --run PROG")
    for prog, _ in ((Path(a.partition("@")[0]), 0) for a in args.run):
        if not prog.is_file():
            ap.error(f"{prog}: no such file (build the test programs first)")
    return Check(args).run()


if __name__ == "__main__":
    sys.exit(main())
