#!/usr/bin/env python3
"""The release gate's device checks on one machine, in one command.

For each mode ([U], then [G]) it brings the device to the setup menu, starts
the mode over the Debug Probe and runs that mode's checks with
device_check.py; at the end it prints one summary and writes gate.json with
every check's report.

It resets the ST itself when that is needed (after a flash, and to go from one
mode to the other): the Multi-device restarts first, and then the probe puts a
reset where the ST, still in the Runner or in the menu, looks for commands. If
the ST does not report in after that, as when it hangs, it asks you to reset
it. It does not wait for a key: it watches for the ST's report, stops the boot
countdown over the probe the moment it comes, and goes on.

On a Falcon and a TT the programs run once more with TOS's "cache inhibit" flag
for the cartridge cleared (NOFLAG.TOS), and on a Falcon SCRMODE.TOS goes
through the screen modes, at the end also with DevOps right under the screen
([R] 2), where TOS has to refuse the changes; [R] goes back to 1 after it.

Needs: the device on the network, the Debug Probe, a debug build (the
probe's key and countdown commands use the debug mailbox), the test programs
built (tools/dev/check.sh builds them).

Usage:
  tools/dev/device_gate.py                        [U] and [G], the full set
  tools/dev/device_gate.py --modes g --quick      [G] only, one round, no IOSTRESS
  tools/dev/device_gate.py --flash                flash the debug build first
  tools/dev/device_gate.py --flash-elf FILE       flash this one, built before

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
    "noflag": TEST / "no-flag/dist/NOFLAG.TOS",
    "scrmode": TEST / "screen-modes/dist/SCRMODE.TOS",
}
# What the ST is running, as the command that resets it from there.
IN_RUNNER, IN_MENU = "RUNNER_ADV_CMD_RESET", "DISPLAY_COMMAND_RESET"
# What a request raises when the device is gone or answers with an error.
NO_ANSWER = (OSError, RuntimeError)
SELF_RESET_S = 90  # an ST of 4 MB, and a Falcon that waits for its drives


def swd(*argv: str) -> tuple[int, str]:
    try:
        out = subprocess.run([sys.executable, str(DEV / "swd.py"), *argv],
                             capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        # Killed, so a command it was giving the ST may not have been cleared.
        return 1, "no answer in 120 s; a command may still be there: restart the RP"
    return out.returncode, (out.stdout + out.stderr).strip()


class Gate:
    def __init__(self, args):
        self.args = args
        self.api = st_programs.Api(args.host)
        self.runs = []  # {"mode", "name", "exit", "report"}
        self.st_in = None  # IN_RUNNER or IN_MENU while the RP restarts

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

    def where_is_the_st(self):
        """Before the RP restarts: what the ST runs then goes on without it."""
        try:
            if self.api.get("/api/v1/runner").get("active"):
                return IN_RUNNER
            return IN_MENU if self.machine().get("checked_in") else None
        except (OSError, RuntimeError):
            return None

    def checked_in(self, timeout: float) -> bool:
        end = time.time() + timeout
        while True:
            try:
                if self.machine().get("checked_in"):
                    return True
            except (OSError, RuntimeError):
                pass
            if time.time() >= end:
                return False
            time.sleep(0.5)

    def reset_st(self):
        """Reset the ST from the cartridge. The RP has restarted and is up, and
        what the ST ran before still reads the command word: the Runner's hook
        from its interrupt, the menu from its loop."""
        # The countdown would put a command of its own there.
        swd("app", "countdown_stop")
        rc, out = swd("sentinel", self.st_in)
        self.st_in = None
        if rc != 0:
            print(f"swd.py sentinel: {out}")
        elif self.checked_in(SELF_RESET_S):
            print("the ST was reset from the cartridge")

    def to_menu(self) -> bool:
        """The setup menu, with the ST checked in and the countdown stopped."""
        runner = self.api.get("/api/v1/runner")
        if runner.get("active"):
            # A mode is running: only a restart of the RP shows the menu again.
            self.st_in = self.where_is_the_st()
            swd("reset")
            time.sleep(3)
            if not self.wait_for_device():
                print("the device did not come back after the reset")
                return False
        if self.st_in and not self.machine().get("checked_in"):
            self.reset_st()
        if not self.machine().get("checked_in"):
            self.say("RESET THE ST NOW (its reset button). Waiting for it to report in...")
            if not self.checked_in(self.args.reset_timeout):
                print(f"the ST did not report in within {self.args.reset_timeout:.0f} s")
                return False
        swd("app", "countdown_stop")
        report = self.machine()
        tos = report.get("tos") or {}
        print(f"the ST reported in: {report.get('machine')}, TOS {tos.get('version')} "
              f"of {tos.get('date')}; countdown stopped")
        return True

    def start_mode(self, mode: str) -> bool:
        time.sleep(self.args.menu_wait)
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

    def second_place(self, modes):
        """A Falcon with DevOps right under the screen: TOS refuses every change
        of mode, and GEMDRIVE works on."""
        for mode in modes:
            self.say(f"[{mode.upper()}], DevOps right under the screen")
            try:
                if not (self.to_menu() and self.place("2") and self.start_mode(mode)):
                    self.runs.append({"mode": mode, "name": "under the screen: start",
                                      "exit": 1, "report": None})
                    continue
                self.check(mode, "screen modes, under the screen", "--run",
                           f"{PROGS['scrmode']}@50", "--run",
                           str(PROGS["gdtest"]))
            finally:
                # It is a setting, and stays after a restart.
                try:
                    back = self.to_menu() and self.place("1")
                except NO_ANSWER as err:
                    print(f"[R] may still be 2: {err}")
                    back = False
                self.runs.append({"mode": mode, "name": "[R] back to 1",
                                  "exit": 0 if back else 1, "report": None})

    def place(self, answer: str) -> bool:
        """[R] on a Falcon, answered at the menu, and the menu line it changes."""
        for key in ("r", answer, "\r"):
            rc, out = swd("key", key)
            if rc != 0:
                print(f"swd.py key: {out}")
                return False
            time.sleep(1)
        rc, text = swd("text")
        line = next((l for l in text.splitlines() if "[R]" in l), "")
        print(f"menu: {line.strip()}")
        return rc == 0 and f"[R]eloc addr: {answer} " in line

    def mode_checks(self, mode: str):
        rounds = "1" if self.args.quick else "3"
        machine = self.machine().get("machine")
        if machine == "falcon":
            self.check(mode, "screen modes", "--run", str(PROGS["scrmode"]))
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
        if machine in ("falcon", "tt"):
            self.check(mode, "TOS's cartridge flag cleared", "--run", str(PROGS["noflag"]),
                       "--run", str(PROGS["loadtest"]), "--run", str(PROGS["gdtest"]))
        # Last: it resets the ST, which also puts TOS's flag back.
        self.check(mode, "reset, then run", "--check", "reset-run", "--run", str(PROGS["gdtest"]))

    def all_modes(self):
        for mode in self.args.modes:
            self.say(f"[{mode.upper()}]")
            if not self.to_menu() or not self.start_mode(mode):
                self.runs.append({"mode": mode, "name": "start", "exit": 1, "report": None})
                continue
            if self.args.setup and not self.setup(mode):
                continue
            self.mode_checks(mode)
        if self.machine().get("machine") == "falcon":
            self.second_place(self.args.modes)

    def run(self) -> int:
        missing = [str(p.relative_to(ROOT)) for p in PROGS.values() if not p.is_file()]
        if missing:
            print("build the test programs first (tools/dev/check.sh builds them): "
                  + ", ".join(missing))
            return 1
        if self.args.flash or self.args.flash_elf:
            self.st_in = self.where_is_the_st()
            cmd = ([sys.executable, str(DEV / "swd.py"), "program", self.args.flash_elf]
                   if self.args.flash_elf else [str(DEV / "flash.sh"), "debug", "--probe"])
            if subprocess.run(cmd).returncode != 0:
                return 1
            time.sleep(3)
        if not self.wait_for_device():
            print(f"the device does not answer at {self.args.host}")
            return 1
        health = self.api.get("/api/v1/system/health")
        if not health.get("debug"):
            print("a debug build is needed: the probe's key and countdown commands use its "
                  "mailbox (--flash puts one on)")
            return 1
        started = time.strftime("%Y-%m-%d %H:%M:%S")
        machine = {}
        try:
            machine = self.machine()
            self.all_modes()
            machine = self.machine() or machine
        except NO_ANSWER as err:
            # What was done so far is still worth its summary and its file.
            print(f"the device stopped answering: {err}")
            self.runs.append({"mode": "-", "name": "the device answers", "exit": 1,
                              "report": None})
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
    ap.add_argument("--flash-elf", metavar="FILE",
                    help="flash this debug build first, without building")
    ap.add_argument("--menu-wait", type=float, default=0, metavar="SECONDS",
                    help="stay at the menu this long before starting a mode (default 0: a "
                    "Falcon's TOS tests its memory if [G] starts soon after a cold reset)")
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
