#!/usr/bin/env python3
"""The release gate's device checks on one machine, in one command.

For each mode ([U], then [G]) it brings the device to the setup menu, starts
the mode over the Debug Probe and runs that mode's checks with
device_check.py; at the end it prints one summary and writes gate.json with
every check's report.

The only thing it asks of you is to reset the ST when it says so (after a
flash, and to go from one mode to the other: the Multi-device restarts from
the probe, and the ST then has to boot again to report in). It does not wait
for a key: it watches for the ST's report, stops the boot countdown over the
probe the moment it comes, and goes on.

Needs: the device on the network, the Debug Probe, a debug build (the
probe's key and countdown commands use the debug mailbox), the test programs
built (tools/dev/check.sh builds them).

Usage:
  tools/dev/device_gate.py                        [U] and [G], the full set
  tools/dev/device_gate.py --modes g --quick      [G] only, one round, no IOSTRESS
  tools/dev/device_gate.py --flash                flash the debug build first

This tool is this app's own (it drives the app through its HTTP API), like
smoke.py and device_check.py: it is not one of the portable probe tools.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
from pathlib import Path

DEV = Path(__file__).resolve().parent
ROOT = DEV.parent.parent
sys.path.insert(0, str(DEV))
import st_programs  # noqa: E402

TEST = ROOT / "target" / "atarist" / "test"
PROGS = {
    "gdtest": TEST / "gemdos-io/dist/GDTEST.TOS",
    "gdmore": TEST / "gemdos-more/dist/GDMORE.TOS",
    "loadtest": TEST / "loader/dist/LOADTEST.TOS",
    "hellodbg": TEST / "hello-debug/dist/HELLODBG.TOS",
    "conterm": TEST / "conterm/dist/CONTERM.TOS",
    "iostress": TEST / "io-stress/dist/IOSTRESS.TOS",
    "holdopen": TEST / "hold-open/dist/HOLDOPEN.TOS",
    "mstespd": TEST / "mste-speed/dist/MSTESPD.TOS",
    "dbgbytes": TEST / "debug-bytes/dist/DBGBYTES.TOS",
}


def swd(*argv: str) -> tuple[int, str]:
    out = subprocess.run([sys.executable, str(DEV / "swd.py"), *argv],
                         capture_output=True, text=True, timeout=120)
    return out.returncode, (out.stdout + out.stderr).strip()


class Gate:
    def __init__(self, args):
        self.args = args
        self.api = st_programs.Api(args.host)
        self.runs = []  # {"mode", "name", "exit", "report"}

    def say(self, text: str):
        print(f"\n>>> {text}", flush=True)

    def machine(self) -> dict:
        status, report = self.api.json("GET", "/api/v1/system/machine")
        return report if status == 200 else {}

    def wait_for_device(self, timeout: float = 120) -> bool:
        end = time.time() + timeout
        while time.time() < end:
            try:
                self.api.get("/api/v1/ping")
                return True
            except (OSError, RuntimeError):
                time.sleep(2)
        return False

    def to_menu(self) -> bool:
        """The setup menu, with the ST checked in and the countdown stopped."""
        runner = self.api.get("/api/v1/runner")
        if runner.get("active"):
            # A mode is running: only a restart of the RP shows the menu again.
            swd("reset")
            time.sleep(3)
            if not self.wait_for_device():
                print("the device did not come back after the reset")
                return False
        if not self.machine().get("checked_in"):
            self.say("RESET THE ST NOW (its reset button). Waiting for it to report in...")
            end = time.time() + self.args.reset_timeout
            while time.time() < end and not self.machine().get("checked_in"):
                time.sleep(0.5)
            if not self.machine().get("checked_in"):
                print(f"the ST did not report in within {self.args.reset_timeout:.0f} s")
                return False
        swd("app", "countdown_stop")
        report = self.machine()
        tos = report.get("tos") or {}
        print(f"the ST reported in: {report.get('machine')}, TOS {tos.get('version')} "
              f"of {tos.get('date')}; countdown stopped")
        return True

    def start_mode(self, mode: str) -> bool:
        rc, out = swd("key", mode)
        if rc != 0:
            print(f"swd.py key {mode}: {out}")
            return False
        end = time.time() + 180
        while time.time() < end:
            try:
                runner = self.api.get("/api/v1/runner")
            except (OSError, RuntimeError):
                time.sleep(2)
                continue
            if runner.get("active") and (mode == "u" or runner.get("accessory")):
                print(f"[{mode.upper()}] is up" + (": DEVOPS.ACC reported in" if mode == "g" else ""))
                return True
            time.sleep(1)
        print(f"[{mode.upper()}] did not come up within 180 s")
        return False

    def setup(self, mode: str) -> bool:
        """--setup "PROG ARGS": run PROG with ARGS through the Runner once the
        mode is up, before its checks (MSTESPD.TOS 8 makes a Mega STE run as
        an STE does: 8 MHz, cache off). A reset undoes it, so it runs again
        for every mode."""
        path, _, cmdline = self.args.setup.partition(" ")
        prog = Path(path)
        name = f"setup: {prog.name} {cmdline}".strip()
        ok = prog.is_file() and self.api.put_file(prog.name, prog.read_bytes()) in (200, 201)
        detail = "uploaded" if ok else f"cannot upload {path}"
        if ok:
            before = self.api.get("/api/v1/runner")
            started = time.time()
            status, reply = self.api.json("POST", "/api/v1/runner/run",
                                          {"path": "/" + prog.name, "cmdline": cmdline})
            result = (st_programs.wait_program(self.api, before, started, 60) if status == 202
                      else {"ok": False, "exit_code": None, "detail": f"run answered {status}"})
            ok = result["ok"] and result["exit_code"] == 0
            detail = result["detail"]
        print(f"[{mode.upper()}] {name}: {'ok' if ok else 'FAILED'} ({detail})")
        self.runs.append({"mode": mode, "name": name, "exit": 0 if ok else 1, "report": None})
        return ok

    def check(self, mode: str, name: str, *argv: str):
        cmd = [sys.executable, str(DEV / "device_check.py"), "--host", self.args.host, *argv]
        print(f"\n--- [{mode.upper()}] {name}", flush=True)
        before = set((DEV / "logs" / "device").glob("*")) if (DEV / "logs" / "device").exists() else set()
        rc = subprocess.run(cmd).returncode
        after = set((DEV / "logs" / "device").glob("*"))
        report = sorted(after - before)
        self.runs.append({"mode": mode, "name": name, "exit": rc,
                          "report": str(report[-1].relative_to(ROOT)) if report else None})

    def mode_checks(self, mode: str):
        rounds = "1" if self.args.quick else "3"
        progs = []
        for key in ("gdtest", "gdmore", "loadtest", "hellodbg", "conterm"):
            progs += ["--run", str(PROGS[key])]
        self.check(mode, "programs", "--rounds", rounds, *progs,
                   "--check", "transfer", "--check", "locked")
        if not self.args.quick:
            self.check(mode, "IOSTRESS beside adv meminfo", "--run", str(PROGS["iostress"]),
                       "--during", "runner adv meminfo", "--run-timeout", "900")
            if mode == "g":
                self.check(mode, "IOSTRESS beside runner meminfo", "--run",
                           str(PROGS["iostress"]), "--during", "runner meminfo",
                           "--run-timeout", "900")
        self.check(mode, "Runner soak", "--check", "soak",
                   "--soak-cycles", "4" if self.args.quick else "20")
        if self.machine().get("machine") == "megaste":
            self.check(mode, "Mega STE cache", "--check", "cache")
        # Last: it resets the ST.
        self.check(mode, "reset, then run", "--check", "reset-run", "--run", str(PROGS["gdtest"]))

    def run(self) -> int:
        missing = [str(p.relative_to(ROOT)) for p in PROGS.values() if not p.is_file()]
        if missing:
            print("build the test programs first (tools/dev/check.sh builds them): "
                  + ", ".join(missing))
            return 1
        if self.args.flash:
            if subprocess.run([str(DEV / "flash.sh"), "debug", "--probe"]).returncode != 0:
                return 1
        if not self.wait_for_device():
            print(f"the device does not answer at {self.args.host}")
            return 1
        health = self.api.get("/api/v1/system/health")
        if not health.get("debug"):
            print("a debug build is needed: the probe's key and countdown commands use its "
                  "mailbox (--flash puts one on)")
            return 1
        started = time.strftime("%Y-%m-%d %H:%M:%S")
        for mode in self.args.modes:
            self.say(f"[{mode.upper()}]")
            if not self.to_menu() or not self.start_mode(mode):
                self.runs.append({"mode": mode, "name": "start", "exit": 1, "report": None})
                continue
            if self.args.setup and not self.setup(mode):
                continue
            self.mode_checks(mode)
        machine = self.machine()
        gate = {"host": self.args.host, "build": health.get("build"), "started": started,
                "finished": time.strftime("%Y-%m-%d %H:%M:%S"), "st": machine, "runs": self.runs}
        out = DEV / "logs" / "device" / f"gate-{time.strftime('%Y%m%d-%H%M%S')}.json"
        out.write_text(json.dumps(gate, indent=2) + "\n")
        failed = [r for r in self.runs if r["exit"] != 0]
        print("\n=== the gate on this machine")
        for r in self.runs:
            print(f"  {'PASS' if r['exit'] == 0 else 'FAIL'}  [{r['mode'].upper()}] "
                  f"{r['name']:32} {r['report'] or ''}")
        print(f"{'PASS' if not failed else 'FAIL'}: {len(self.runs) - len(failed)} of "
              f"{len(self.runs)} passed  ({out.relative_to(ROOT)})")
        return len(failed)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--host", default=os.environ.get("SIDECART_HOST", "sidecart.local"))
    ap.add_argument("--modes", default="ug", help="u, g or ug (default)")
    ap.add_argument("--quick", action="store_true",
                    help="one round of the programs, no IOSTRESS")
    ap.add_argument("--flash", action="store_true", help="flash the debug build first")
    ap.add_argument("--setup", metavar='"PROG ARGS"',
                    help="a program to run with its arguments once each mode is up, before "
                    "the checks, e.g. \"target/atarist/test/mste-speed/dist/MSTESPD.TOS 8\"")
    ap.add_argument("--reset-timeout", type=float, default=600, metavar="SECONDS",
                    help="how long to wait for the ST to report in after a reset")
    args = ap.parse_args()
    args.modes = [m for m in args.modes.lower() if m in "ug"]
    return Gate(args).run()


if __name__ == "__main__":
    sys.exit(main())
